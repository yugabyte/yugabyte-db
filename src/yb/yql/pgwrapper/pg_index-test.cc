// Copyright (c) YugabyteDB, Inc.
//
// Licensed under the Apache License, Version 2.0 (the "License"); you may not use this file except
// in compliance with the License.  You may obtain a copy of the License at
//
// http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software distributed under the License
// is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express
// or implied.  See the License for the specific language governing permissions and limitations
// under the License.

#include <algorithm>
#include <string>

#include "yb/client/client.h"
#include "yb/client/client-test-util.h"
#include "yb/client/table_info.h"
#include "yb/client/yb_table_name.h"

#include "yb/gutil/bind_internal.h"

#include "yb/integration-tests/mini_cluster_base.h"

#include "yb/util/async_util.h"
#include "yb/util/random_util.h"
#include "yb/util/test_macros.h"

#include "yb/yql/pgwrapper/libpq_utils.h"
#include "yb/yql/pgwrapper/pg_mini_test_base.h"

using std::string;

namespace yb {
namespace pgwrapper {

namespace {

constexpr auto kDatabaseName = "yugabyte";
constexpr auto kIndexName = "ginidx";
constexpr auto kTableName = "gintab";

} // namespace

class PgIndexTest : public PgMiniTestBase {
 public:
  void SetUp() override {
    PgMiniTestBase::SetUp();

    conn_ = std::make_unique<PGConn>(ASSERT_RESULT(ConnectToDB(kDatabaseName)));
  }

 protected:
  std::unique_ptr<PGConn> conn_;
};

// Test creating a ybgin index on an array whose element type is unsupported for primary key.
TEST_F(PgIndexTest, UnsupportedArrayElementType) {
  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (a tsvector[])", kTableName));
  auto status = conn_->ExecuteFormat("CREATE INDEX $0 ON $1 USING ybgin (a)",
                                     kIndexName, kTableName);

  // Make sure that the index isn't created on PG side.
  ASSERT_NOK(status);
  auto msg = status.message().ToBuffer();
  ASSERT_TRUE(msg.find("INDEX on column of type 'TSVECTOR' not yet supported") != std::string::npos)
      << status;

  // Make sure that the index isn't created on YB side.
  // First, check the table to make sure schema version isn't incremented.
  auto client = ASSERT_RESULT(cluster_->CreateClient());
  auto table_id = ASSERT_RESULT(GetTableIdByTableName(client.get(), kDatabaseName, kTableName));
  auto table_info = std::make_shared<client::YBTableInfo>();
  Synchronizer sync;
  ASSERT_OK(client->GetTableSchemaById(table_id, table_info, sync.AsStatusCallback()));
  ASSERT_OK(sync.Wait());
  ASSERT_EQ(table_info->schema.version(), 0);
  // Second, check that the index doesn't exist.
  auto result = GetTableIdByTableName(client.get(), kDatabaseName, kIndexName);
  ASSERT_NOK(result);
}

// Test SPLIT option.
TEST_F(PgIndexTest, SplitOption) {
  ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (v tsvector)", kTableName));
  ASSERT_OK(conn_->ExecuteFormat("INSERT INTO $0 VALUES ('ab bc'), ('cd ef gh')", kTableName));

  // Hash splitting shouldn't work since the default partitioning scheme is range.
  auto status = conn_->ExecuteFormat("CREATE INDEX ON $0 USING ybgin (v) SPLIT INTO 4 TABLETS",
                                     kTableName);
  ASSERT_NOK(status);
  auto msg = status.message().ToBuffer();
  ASSERT_TRUE(msg.find("HASH columns must be present to split by number of tablets")
              != std::string::npos) << status;

  // Range splitting should work.
  ASSERT_OK(conn_->ExecuteFormat("CREATE INDEX $0 ON $1 USING ybgin (v)"
                                 " SPLIT AT VALUES (('bar'), ('foo'))",
                                 kIndexName, kTableName));
  // Check that partitions were actually created.
  auto client = ASSERT_RESULT(cluster_->CreateClient());
  auto index_id = ASSERT_RESULT(GetTableIdByTableName(client.get(), kDatabaseName, kIndexName));
  auto index_info = std::make_shared<client::YBTableInfo>();
  Synchronizer sync;
  ASSERT_OK(client->GetTableSchemaById(index_id, index_info, sync.AsStatusCallback()));
  ASSERT_OK(sync.Wait());
  PartitionSchemaPB pb;
  index_info->partition_schema.ToPB(&pb);
  LOG(INFO) << "Index partition schema: " << pb.DebugString();
  ASSERT_EQ(pb.range_schema().splits_size(), 2);
  // Check SELECT.
  {
    auto query = Format("SELECT count(*) FROM $0 where v @@ 'bc'", kTableName);
    ASSERT_TRUE(ASSERT_RESULT(conn_->HasIndexScan(query)));
    auto value = ASSERT_RESULT(conn_->FetchRow<PGUint64>(query));
    ASSERT_EQ(value, 1);
  }
  {
    const auto query = Format("SELECT unnest.lexeme FROM $0, LATERAL unnest(v) where v @@ 'bc'",
                              kTableName);
    ASSERT_TRUE(ASSERT_RESULT(conn_->HasIndexScan(query)));
    const auto values = ASSERT_RESULT(conn_->FetchRows<std::string>(query));
    ASSERT_EQ(values, (decltype(values){"ab", "bc"}));
  }

  // Hash partitioning is currently not possible, so we can't test hash splitting.
}

TEST_F(PgIndexTest, NullKey) {
  ASSERT_OK(conn_->Execute("CREATE TABLE usc_asc(k int, v int)"));
  ASSERT_OK(conn_->Execute("CREATE UNIQUE INDEX ON usc_asc(v ASC NULLS FIRST)"));
  ASSERT_OK(conn_->Execute(
      "INSERT INTO usc_asc VALUES (44, NULL),(22, 20),(33, 30),(11, 10),(44, NULL)"));
  auto rows = ASSERT_RESULT((conn_->FetchRows<int32_t, std::optional<int32_t>>(
      "SELECT * FROM usc_asc ORDER BY v DESC NULLS LAST")));
  ASSERT_EQ(rows,
            (decltype(rows){{33, 30}, {22, 20}, {11, 10}, {44, std::nullopt}, {44, std::nullopt}}));
}

// Same as NullKey, but read after a restart, which rebuilds the index tablet's metadata from disk.
TEST_F(PgIndexTest, NullKeyAfterRestart) {
  ASSERT_OK(conn_->Execute("CREATE TABLE usc_asc(k int, v int)"));
  ASSERT_OK(conn_->Execute("CREATE UNIQUE INDEX ON usc_asc(v ASC NULLS FIRST)"));
  ASSERT_OK(conn_->Execute(
      "INSERT INTO usc_asc VALUES (44, NULL),(22, 20),(33, 30),(11, 10),(55, NULL)"));
  ASSERT_OK(RestartCluster());
  conn_ = std::make_unique<PGConn>(ASSERT_RESULT(ConnectToDB(kDatabaseName)));
  ASSERT_OK(conn_->Execute("SET enable_seqscan = off"));
  const auto query = "SELECT * FROM usc_asc ORDER BY v DESC NULLS LAST";
  ASSERT_TRUE(ASSERT_RESULT(conn_->HasIndexScan(query)));
  auto rows = ASSERT_RESULT((conn_->FetchRows<int32_t, std::optional<int32_t>>(query)));
  // The two NULL rows come back in ybctid order.
  if (rows.size() > 3) {
    std::sort(rows.begin() + 3, rows.end());
  }
  ASSERT_EQ(rows,
            (decltype(rows){{33, 30}, {22, 20}, {11, 10}, {44, std::nullopt}, {55, std::nullopt}}));
}

// yb_hash_code-prefixed row comparisons should be planned as index conditions.
TEST_F(PgIndexTest, YbHashCodeRowComparePlanner) {
  ASSERT_OK(conn_->Execute(
      "CREATE TABLE yb_hc_rc ("
      "  h int, r1 int, r2 int, v text,"
      "  PRIMARY KEY(h HASH, r1 ASC, r2 ASC))"));
  ASSERT_OK(conn_->Execute(
      "INSERT INTO yb_hc_rc"
      " SELECT i % 5, i, i * 10, 'v' || i FROM generate_series(1, 50) i"));

  auto explain = ASSERT_RESULT(conn_->FetchAllAsString(
      "EXPLAIN (COSTS OFF)"
      " SELECT * FROM yb_hc_rc"
      " WHERE (yb_hash_code(h), h, r1, r2) > (yb_hash_code(1), 1, 10, 100)",
      "\n"));
  ASSERT_STR_CONTAINS(explain, "Index Cond:");
  ASSERT_STR_CONTAINS(explain, "ROW(yb_hash_code(h), h, r1, r2)");

  explain = ASSERT_RESULT(conn_->FetchAllAsString(
      "EXPLAIN (COSTS OFF)"
      " SELECT * FROM yb_hc_rc"
      " WHERE (yb_hash_code(h), h, r1) > (yb_hash_code(1), 1, 10)",
      "\n"));
  ASSERT_STR_CONTAINS(explain, "Index Cond:");
  ASSERT_STR_CONTAINS(explain, "ROW(yb_hash_code(h), h, r1)");

  explain = ASSERT_RESULT(conn_->FetchAllAsString(
      "EXPLAIN (COSTS OFF)"
      " SELECT * FROM yb_hc_rc"
      " WHERE (yb_hash_code(3), 3, 30, 300) > (yb_hash_code(h), h, r1, r2)",
      "\n"));
  ASSERT_STR_CONTAINS(explain, "Index Cond:");
  ASSERT_STR_CONTAINS(explain, "ROW(yb_hash_code(h), h, r1, r2)");
}

// Invalid row comparison shapes should remain filters, not index conditions.
TEST_F(PgIndexTest, YbHashCodeRowComparePlannerRejectsInvalidShapes) {
  ASSERT_OK(conn_->Execute(
      "CREATE TABLE yb_hc_invalid ("
      "  h1 int, h2 int, r int, v text,"
      "  PRIMARY KEY((h1, h2) HASH, r ASC))"));

  auto explain = ASSERT_RESULT(conn_->FetchAllAsString(
      "EXPLAIN (COSTS OFF)"
      " SELECT * FROM yb_hc_invalid"
      " WHERE (h1, h2, r) > (1, 2, 7)",
      "\n"));
  ASSERT_STR_CONTAINS(explain, "Filter:");

  explain = ASSERT_RESULT(conn_->FetchAllAsString(
      "EXPLAIN (COSTS OFF)"
      " SELECT * FROM yb_hc_invalid"
      " WHERE (yb_hash_code(h1), h1, h2, r) > (yb_hash_code(1), 1, 2, 7)",
      "\n"));
  ASSERT_STR_CONTAINS(explain, "Filter:");

  explain = ASSERT_RESULT(conn_->FetchAllAsString(
      "EXPLAIN (COSTS OFF)"
      " SELECT * FROM yb_hc_invalid"
      " WHERE (yb_hash_code(h1, h2), h1, r) > (yb_hash_code(1, 2), 1, 7)",
      "\n"));
  ASSERT_STR_CONTAINS(explain, "Filter:");
}

// Verify execution and planner paths that depend on yb_hash_code index clause shape.
TEST_F(PgIndexTest, YbHashCodeRowCompareExecutionAndPlannerInvariants) {
  ASSERT_OK(conn_->Execute(
      "CREATE TABLE yb_hc_exec ("
      "  h int, r int, v int,"
      "  PRIMARY KEY(h HASH, r ASC))"));
  ASSERT_OK(conn_->Execute(
      "INSERT INTO yb_hc_exec"
      " SELECT i % 4, i, i FROM generate_series(1, 40) i"));

  auto rows = ASSERT_RESULT((conn_->FetchRows<int32_t, int32_t>(
      "SELECT h, r FROM yb_hc_exec"
      " WHERE yb_hash_code(h) = yb_hash_code(1)"
      " AND (yb_hash_code(h), h, r) > (yb_hash_code(1), 1, 9)"
      " ORDER BY h, r")));
  ASSERT_EQ(rows, (decltype(rows){{1, 13}, {1, 17}, {1, 21}, {1, 25},
                                  {1, 29}, {1, 33}, {1, 37}}));

  ASSERT_OK(conn_->Execute("SET yb_lock_pk_single_rpc = on"));

  ASSERT_OK(conn_->FetchRows<std::string>(
      "EXPLAIN (COSTS OFF)"
      " SELECT * FROM yb_hc_exec WHERE yb_hash_code(h) >= 0 FOR UPDATE"));

  ASSERT_OK(conn_->FetchRows<std::string>(
      "EXPLAIN (COSTS OFF)"
      " UPDATE yb_hc_exec SET v = 30"
      " WHERE yb_hash_code(h) = yb_hash_code(1)"));
}

// Given that the "variable bloom filter" tries to dynamically adjust the SSTable files selected for
// each ybctid being looked up during an index-scan, this test tries to make sure that even when
// test data set is smaller, we force creation of multiple SSTable files (governed by kNumChunks)
// and then perform some SQL operations that trigger index scans
TEST_F(PgIndexTest, RandomIndexScan) {
  constexpr size_t kNumChunks = 10;
  constexpr size_t kRowsPerChunk = 100;
  constexpr size_t kNumReads = 100;
  constexpr int64_t kMaxValue = 100;
  std::mt19937_64 rng(42);

  ASSERT_OK(conn_->Execute("CREATE TABLE test(k BIGINT PRIMARY KEY, v BIGINT, t BIGINT)"));
  ASSERT_OK(conn_->Execute("CREATE INDEX ON test(v ASC)"));
  std::vector<std::pair<int64_t, int64_t>> rows(kNumChunks * kRowsPerChunk);
  std::generate(
      rows.begin(), rows.end(),
      [&rng, n = 0]() mutable {
        return std::pair<int64_t, int64_t>(n++, RandomUniformInt<int64_t>(1, kMaxValue, &rng));
      });
  std::shuffle(rows.begin(), rows.end(), rng);
  for (size_t i = 0; i != kNumChunks; ++i) {
    ASSERT_OK(conn_->CopyFromStdin(
        "test",
        [&rows, i](PGConn::RowMaker<int64_t, int64_t, int64_t>& row) {
          for (size_t j = 0; j != kRowsPerChunk; ++j) {
            const auto& [key, value] = rows[i * kRowsPerChunk + j];
            row(key, value, -key);
          }
        }));
    ASSERT_OK(WaitForAllIntentsApplied(cluster_.get()));
    ASSERT_OK(cluster_->FlushTablets());
  }
  std::sort(rows.begin(), rows.end(), [](const auto& lhs, const auto& rhs) {
    return lhs.second < rhs.second || (lhs.second == rhs.second && lhs.first < rhs.first);
  });
  for (size_t i = 0; i != kNumReads; ++i) {
    auto limit = RandomUniformInt<int64_t>(1, kMaxValue, &rng) + 1;
    SCOPED_TRACE(Format("Limit: $0", limit));
    auto result = ASSERT_RESULT(conn_->FetchRows<int64_t>(Format(
        "SELECT t FROM test WHERE v < $0 ORDER BY v, k", limit)));
    auto it = std::lower_bound(
        rows.begin(), rows.end(), limit, [](const auto& lhs, auto rhs) {
      return lhs.second < rhs;
    });
    ASSERT_EQ(result.size(), it - rows.begin());
    for (size_t j = 0; j != result.size(); ++j) {
      ASSERT_EQ(result[j], -rows[j].first);
    }
  }
}

} // namespace pgwrapper
} // namespace yb
