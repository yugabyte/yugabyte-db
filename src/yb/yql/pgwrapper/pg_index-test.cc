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

#include "yb/integration-tests/backfill-test-util.h"
#include "yb/integration-tests/mini_cluster.h"
#include "yb/integration-tests/mini_cluster_base.h"

#include "yb/master/master_ddl.proxy.h"

#include "yb/rocksdb/db.h"

#include "yb/tablet/tablet.h"
#include "yb/tablet/tablet_metadata.h"
#include "yb/tablet/tablet_peer.h"
#include "yb/tablet/transaction_participant.h"

#include "yb/util/async_util.h"
#include "yb/util/backoff_waiter.h"
#include "yb/util/random_util.h"
#include "yb/util/scope_exit.h"
#include "yb/util/test_macros.h"
#include "yb/util/test_thread_holder.h"

#include "yb/yql/pgwrapper/libpq_utils.h"
#include "yb/yql/pgwrapper/pg_mini_test_base.h"

DECLARE_bool(TEST_block_do_backfill);
DECLARE_bool(ysql_disable_index_backfill);
DECLARE_bool(ysql_enable_auto_analyze);
DECLARE_int32(rocksdb_level0_file_num_compaction_trigger);
DECLARE_int32(timestamp_history_retention_interval_sec);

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

// A compaction drops a delete marker when nothing outside its input files can be older than the
// marker. It takes the oldest time in each file it leaves out from that file's frontier. A backfill
// write stores the backfill read time in its index key, so its frontiers must cover that time and
// not only the time at which the index tablet applied it.
//
// Sequence:
//   1. The backfill picks read time T_r and is blocked before it writes.
//   2. A DELETE at T_d > T_r writes a delete marker for the row's index entry. A flush puts it in
//      file F1.
//   3. The backfill writes the entry at T_r, and it is applied after T_d. A flush puts it in file
//      F2.
//   4. Index reads see marker@T_d over entry@T_r, so the deleted row is not in the index.
//   5. After the backfill, a compaction of F1 alone must keep the marker. Before #39904, F2's
//      frontier held only the apply time (> T_d), so the marker was dropped and the entry for the
//      deleted row was visible again.
class PgIndexBackfillDeleteMarkerTest : public PgIndexTest {
 protected:
  void OverrideMiniClusterOptions(MiniClusterOptions* options) override {
    PgIndexTest::OverrideMiniClusterOptions(options);
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_auto_analyze) = false;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_disable_index_backfill) = false;
    // CompactFiles fails if a background compaction holds one of its input files.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_level0_file_num_compaction_trigger) = -1;
  }

  size_t NumTabletServers() override {
    return 1;
  }
};

TEST_F(PgIndexBackfillDeleteMarkerTest, DeletedRowStaysOutOfIndexAfterPartialCompaction) {
  const std::string kTable = "test";
  const std::string kIndex = "test_idx";
  auto& conn = *conn_;
  ASSERT_OK(conn.ExecuteFormat(
      "CREATE TABLE $0 (i INT PRIMARY KEY, j INT) SPLIT INTO 1 TABLETS", kTable));
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 VALUES (1, 10), (2, 20)", kTable));

  // Declared before the unblocker, so that a failed assertion unblocks the backfill before the
  // holder joins the CREATE INDEX thread.
  TestThreadHolder thread_holder;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_block_do_backfill) = true;
  auto unblock_backfill = ScopeExit([] {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_block_do_backfill) = false;
  });
  thread_holder.AddThreadFunctor([this, &kTable, &kIndex] {
    auto create_conn = ASSERT_RESULT(ConnectToDB(kDatabaseName));
    ASSERT_OK(create_conn.ExecuteFormat(
        "CREATE INDEX $0 ON $1 (j ASC)", kIndex, kTable));
  });

  // On this cluster, a backfill job lookup by table name never finds the job; one by id does.
  auto client = ASSERT_RESULT(cluster_->CreateClient());
  const auto table_id =
      ASSERT_RESULT(GetTableIdByTableName(client.get(), kDatabaseName, kTable));
  auto master_proxy = ASSERT_RESULT(cluster_->GetLeaderMasterProxy<master::MasterDdlProxy>());
  ASSERT_OK(WaitForBackfillSafeTimeOn(master_proxy, table_id));

  ASSERT_OK(conn.ExecuteFormat("DELETE FROM $0 WHERE i = 1", kTable));

  auto index_peers = ASSERT_RESULT(
      ListTabletPeersForTableName(cluster_.get(), kIndex, ListPeersFilter::kLeaders));
  ASSERT_EQ(index_peers.size(), 1);
  auto index_tablet = ASSERT_RESULT(index_peers.front()->shared_tablet());
  // The delete marker reaches the regular DB when the DELETE's transaction is applied. It must be
  // there before the flush, so that it lands in the older file.
  ASSERT_OK(WaitFor(
      [&index_tablet] {
        auto* participant = index_tablet->transaction_participant();
        return !participant || participant->MinRunningHybridTime() == HybridTime::kMax;
      },
      30s * kTimeMultiplier, "DELETE applied on the index tablet"));
  ASSERT_OK(index_tablet->Flush(
      tablet::FlushMode::kSync, tablet::FlushFlags::kRegular, rocksdb::FlushReason::kTestOnly));
  const auto marker_dump = index_tablet->TEST_DocDBDumpStr(docdb::IncludeIntents::kFalse);
  LOG(INFO) << "Index DocDB before backfill:\n" << marker_dump;
  ASSERT_STR_CONTAINS(marker_dump, "DEL");

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_block_do_backfill) = false;
  thread_holder.JoinAll();

  // The index tablet keeps every delete marker until it learns that the backfill is done.
  ASSERT_OK(WaitFor(
      [&index_tablet] {
        return !index_tablet->metadata()->schema()->table_properties().retain_delete_markers();
      },
      30s * kTimeMultiplier, "Index tablet stops retaining delete markers"));
  ASSERT_OK(index_tablet->Flush(
      tablet::FlushMode::kSync, tablet::FlushFlags::kRegular, rocksdb::FlushReason::kTestOnly));
  // The backfill read the indexed table at T_r, so history was kept until it finished. From here
  // on the history cutoff is the current time, which is past T_d.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_timestamp_history_retention_interval_sec) = 0;

  ASSERT_OK(conn.Execute("SET enable_seqscan = off"));
  ASSERT_OK(conn.Execute("SET enable_indexscan = off"));
  ASSERT_OK(conn.Execute("SET enable_bitmapscan = off"));
  const auto query = Format("SELECT COUNT(*) FROM $0 WHERE j = 10", kTable);
  ASSERT_TRUE(ASSERT_RESULT(conn.HasScanType(query, "Index Only")));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<PGUint64>(query)), 0)
      << "Test setup invalid: the delete marker must hide the backfilled entry";

  auto* db = index_tablet->doc_db().regular;
  auto files = db->GetLiveFilesMetaData();
  std::ranges::sort(files, {}, [](const auto& file) { return file.smallest.seqno; });
  for (const auto& file : files) {
    LOG(INFO) << "Index SST file before compaction: " << file.ToString();
  }
  ASSERT_GE(files.size(), 2);
  ASSERT_OK(db->CompactFiles(
      rocksdb::CompactionOptions(), {files[0].Name()}, /* output_level= */ 0));
  LOG(INFO) << "Index DocDB after compaction:\n"
            << index_tablet->TEST_DocDBDumpStr(docdb::IncludeIntents::kFalse);

  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<PGUint64>(query)), 0)
      << "The index has an entry for the deleted row again";
}

} // namespace pgwrapper
} // namespace yb
