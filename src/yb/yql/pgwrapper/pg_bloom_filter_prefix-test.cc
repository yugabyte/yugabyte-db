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
//

// Tests of the yb_bloom_filter_prefix_columns storage parameter and the bloom filters it asks for.

#include <optional>
#include <set>
#include <string>
#include <vector>

#include "yb/client/table_info.h"

#include "yb/common/pgsql_error.h"

#include "yb/consensus/log.h"

#include "yb/gutil/strings/join.h"

#include "yb/integration-tests/external_mini_cluster.h"
#include "yb/integration-tests/mini_cluster.h"

#include "yb/master/master_client.pb.h"
#include "yb/master/master_ddl.pb.h"

#include "yb/rocksdb/db.h"
#include "yb/rocksdb/statistics.h"
#include "yb/rocksdb/util/testutil.h"

#include "yb/tablet/tablet.h"
#include "yb/tablet/tablet_metadata.h"
#include "yb/tablet/tablet_peer.h"

#include "yb/tserver/mini_tablet_server.h"
#include "yb/tserver/tablet_server.h"

#include "yb/util/flags.h"
#include "yb/util/string_util.h"
#include "yb/util/test_macros.h"
#include "yb/util/backoff_waiter.h"
#include "yb/util/yb_pg_errcodes.h"

#include "yb/yql/pgwrapper/libpq_test_base.h"
#include "yb/yql/pgwrapper/pg_bloom_filter_prefix_test_util.h"
#include "yb/yql/pgwrapper/pg_mini_test_base.h"
#include "yb/yql/pgwrapper/pg_tablet_split_test_base.h"
#include "yb/yql/pgwrapper/pg_test_utils.h"
#include "yb/yql/pgwrapper/libpq_utils.h"
#include "yb/yql/pgwrapper/pg_wrapper.h"

using namespace std::literals;

DECLARE_bool(ysql_yb_enable_prefix_columns_bloom_filter);
DECLARE_bool(use_docdb_aware_bloom_filter);
DECLARE_int32(rocksdb_level0_file_num_compaction_trigger);
DECLARE_bool(enable_scan_choices_variable_bloom_filter);
DECLARE_bool(TEST_skip_post_split_compaction);
DECLARE_bool(enable_automatic_tablet_splitting);
DECLARE_bool(ysql_enable_packed_row);

namespace yb::pgwrapper {

namespace {

constexpr auto kFlag = "ysql_yb_enable_prefix_columns_bloom_filter";
constexpr auto kSetting = "yb_enable_prefix_columns_bloom_filter";

} // namespace

class PgBloomFilterPrefixFlagTest : public LibPqTestBase {
 protected:
  Status WaitForSetting(PGConn* conn, const std::string& expected) {
    return WaitFor(
        [conn, &expected]() -> Result<bool> {
          return VERIFY_RESULT(conn->FetchRow<std::string>(Format("SHOW $0", kSetting))) ==
                 expected;
        },
        30s * kTimeMultiplier, Format("$0 = $1", kSetting, expected));
  }
};

// The preview flag, its YSQL setting and the preview list.
TEST_F(PgBloomFilterPrefixFlagTest, FlagAndSetting) {
  auto conn = ASSERT_RESULT(Connect());

  // Off by default.
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<std::string>(Format("SHOW $0", kSetting))), "off");

  // A session can't change it: the setting follows the tserver flag alone.
  ASSERT_NOK(conn.ExecuteFormat("SET $0 = on", kSetting));
  ASSERT_NOK(conn.ExecuteFormat("SET $0 = off", kSetting));

  // A preview flag: turning it on fails until it is listed in allowed_preview_flags_csv.
  ASSERT_NOK_STR_CONTAINS(cluster_->SetFlagOnTServers(kFlag, "true"), "allowed_preview_flags_csv");
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<std::string>(Format("SHOW $0", kSetting))), "off");

  // Setting it to its default succeeds whether listed or not.
  ASSERT_OK(cluster_->SetFlagOnTServers(kFlag, "false"));

  ASSERT_OK(cluster_->SetFlagOnTServers("allowed_preview_flags_csv", kFlag));
  ASSERT_OK(cluster_->SetFlagOnTServers(kFlag, "true"));
  ASSERT_OK(WaitForSetting(&conn, "on"));

  ASSERT_OK(cluster_->SetFlagOnTServers(kFlag, "false"));
  ASSERT_OK(WaitForSetting(&conn, "off"));
}

// The flag's description, a standing record, says what the flag does.
TEST(PgBloomFilterPrefixFlagDescriptionTest, Description) {
  google::CommandLineFlagInfo info;
  ASSERT_TRUE(google::GetCommandLineFlagInfo(kFlag, &info));
  ASSERT_EQ(info.default_value, "false");
  ASSERT_STR_CONTAINS(info.description, "yb_bloom_filter_prefix_columns");
  ASSERT_STR_CONTAINS(info.description, "YSQL");
  ASSERT_STR_CONTAINS(info.description, "tservers");
}

// ------------------------------------------------------------------------------------------------
// The bloom filter a new regular DB SST file gets, on a mini cluster.
// ------------------------------------------------------------------------------------------------

namespace {

constexpr int kRowsPerFile = 100;
const std::string kNoFilter = "";

// "<filter_policy_name> [<fixedsizefilter entries>] <block or no block>".
std::string Describe(const rocksdb::test::SstFilterInfo& info) {
  return Format("$0 $1 $2", info.filter_policy_name, info.fixed_size_filter_entries,
                info.has_filter_block ? "block" : "no block");
}

// What an SST file with the given bloom filter, or with none (kNoFilter), shows.
std::string Expected(const std::string& filter) {
  if (filter.empty()) {
    return Describe(rocksdb::test::SstFilterInfo{});
  }
  return Describe(rocksdb::test::SstFilterInfo{
      .filter_policy_name = filter, .fixed_size_filter_entries = {filter},
      .has_filter_block = true});
}

} // namespace

class PgBloomFilterPrefixTest : public PgMiniTestBase {
 protected:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_yb_enable_prefix_columns_bloom_filter) = true;
    // SST files are written only by the test's flushes and compactions: no automatic compactions.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_level0_file_num_compaction_trigger) = -1;
    PgMiniTestBase::SetUp();
    conn_ = std::make_unique<PGConn>(ASSERT_RESULT(Connect()));
  }

  size_t NumTabletServers() override { return 1; }

  // Only for tservers: YSQL still accepts the parameter, because its setting doesn't change.
  void SetFlag(bool value) {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_yb_enable_prefix_columns_bloom_filter) = value;
  }

  // The table has 4 key columns, 2 of them are hash columns if hash is set.
  Status CreateTable(
      const std::string& name, std::optional<int> value = std::nullopt, bool hash = false) {
    return conn_->ExecuteFormat(
        "CREATE TABLE $0 (k1 INT, k2 INT, k3 INT, k4 INT, v INT, PRIMARY KEY ($1) $2) $3", name,
        hash ? "(k1, k2) HASH, k3 ASC, k4 ASC" : "k1 ASC, k2 ASC, k3 ASC, k4 ASC",
        value ? Format("WITH (yb_bloom_filter_prefix_columns = $0)", *value) : "",
        hash ? "SPLIT INTO 1 TABLETS" : "");
  }

  // Writes kRowsPerFile new rows, starting at batch * kRowsPerFile.
  Status Insert(const std::string& table, int batch) {
    return conn_->ExecuteFormat(
        "INSERT INTO $0 SELECT i / 1000, i / 100 % 10, i % 100, i, i "
        "FROM generate_series($1, $2) i",
        table, batch * kRowsPerFile, (batch + 1) * kRowsPerFile - 1);
  }

  Result<std::vector<tablet::TabletPeerPtr>> Peers(const std::string& table) {
    auto table_id = VERIFY_RESULT(GetTableIDFromTableName(table));
    auto peers = ListTableTabletPeers(cluster_.get(), table_id);
    SCHECK(!peers.empty(), IllegalState, Format("No tablet peers of $0", table));
    return peers;
  }

  // The bloom filters of the table's regular DB SST files, sorted.
  Result<std::vector<std::string>> Files(const std::string& table) {
    std::vector<std::string> result;
    for (const auto& info : VERIFY_RESULT(RegularDBFileFilters(
             cluster_.get(), VERIFY_RESULT(GetTableIDFromTableName(table))))) {
      result.push_back(Describe(info));
    }
    std::sort(result.begin(), result.end());
    return result;
  }

  // Flushes after the committed rows have left the intents DB, so the regular DB has them.
  Status Flush() {
    RETURN_NOT_OK(WaitForAllIntentsApplied(cluster_.get(), 30s * kTimeMultiplier));
    return cluster_->FlushTablets();
  }

  Status Compact() {
    RETURN_NOT_OK(WaitForAllIntentsApplied(cluster_.get(), 30s * kTimeMultiplier));
    return cluster_->CompactTablets();
  }

  // Writes one SST file of new rows into the table.
  Status WriteFile(const std::string& table, int batch) {
    RETURN_NOT_OK(Insert(table, batch));
    return Flush();
  }

  Result<std::pair<uint64_t, uint64_t>> CheckedAndUseful(const std::string& table) {
    return BloomFilterCheckedAndUseful(
        cluster_.get(), VERIFY_RESULT(GetTableIDFromTableName(table)));
  }

  std::unique_ptr<PGConn> conn_;
};

// A table with a value N writes DocKeyPrefixFilter.N SST files.
TEST_F(PgBloomFilterPrefixTest, PrefixFilter) {
  ASSERT_OK(CreateTable("range_t", 3));
  ASSERT_OK(CreateTable("hash_t", 2, /* hash= */ true));
  ASSERT_OK(WriteFile("range_t", 0));
  ASSERT_OK(WriteFile("hash_t", 0));
  ASSERT_EQ(ASSERT_RESULT(Files("range_t")),
            std::vector<std::string>{Expected("DocKeyPrefixFilter.3")});
  ASSERT_EQ(ASSERT_RESULT(Files("hash_t")),
            std::vector<std::string>{Expected("DocKeyPrefixFilter.2")});
  ASSERT_OK(Compact());
  ASSERT_EQ(ASSERT_RESULT(Files("range_t")),
            std::vector<std::string>{Expected("DocKeyPrefixFilter.3")});
  ASSERT_EQ(ASSERT_RESULT(Files("hash_t")),
            std::vector<std::string>{Expected("DocKeyPrefixFilter.2")});
}

// The tablet should not lose the value when it reloads its metadata or gets another table.
TEST_F(PgBloomFilterPrefixTest, AfterRestartAndVectorIndex) {
  ASSERT_OK(conn_->Execute("CREATE EXTENSION vector"));
  ASSERT_OK(conn_->Execute(
      "CREATE TABLE t (k1 INT, k2 INT, k3 INT, k4 INT, v INT, emb vector(3), "
      "PRIMARY KEY (k1 ASC, k2 ASC, k3 ASC, k4 ASC) WITH (yb_bloom_filter_prefix_columns = 3))"));
  ASSERT_OK(RestartCluster());
  conn_ = std::make_unique<PGConn>(ASSERT_RESULT(Connect()));
  ASSERT_OK(WriteFile("t", 0));
  ASSERT_EQ(ASSERT_RESULT(Files("t")), std::vector<std::string>{Expected("DocKeyPrefixFilter.3")});

  ASSERT_OK(conn_->Execute("CREATE INDEX ON t USING ybhnsw (emb vector_l2_ops)"));
  ASSERT_OK(WriteFile("t", 1));
  ASSERT_OK(Compact());
  ASSERT_EQ(ASSERT_RESULT(Files("t")), std::vector<std::string>{Expected("DocKeyPrefixFilter.3")});
  ASSERT_OK(WriteFile("t", 2));
  const auto before = ASSERT_RESULT(CheckedAndUseful("t"));
  for (int i = 0; i != 20; ++i) {
    ASSERT_EQ(ASSERT_RESULT(conn_->FetchRow<PGUint64>(Format(
                  "SELECT COUNT(*) FROM t WHERE k1 = 0 AND k2 = $0 AND k3 = $1 AND k4 = 1",
                  i % 2, 150 + i))), 0);
  }
  ASSERT_EQ(ASSERT_RESULT(conn_->FetchRow<PGUint64>(
                "SELECT COUNT(*) FROM t WHERE k1 = 0 AND k2 = 1 AND k3 = 2")), 1);
  ASSERT_EQ(ASSERT_RESULT(conn_->FetchRow<PGUint64>("SELECT COUNT(*) FROM t")),
            3 * kRowsPerFile);
  const auto after = ASSERT_RESULT(CheckedAndUseful("t"));
  ASSERT_GT(after.second, before.second);
}

// With use_docdb_aware_bloom_filter off, no SST file gets a bloom filter, whatever the value.
TEST_F(PgBloomFilterPrefixTest, BloomFiltersOff) {
  ASSERT_OK(CreateTable("n3", 3));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_use_docdb_aware_bloom_filter) = false;
  // The flag isn't runtime: it takes effect when the tablet opens its regular DB.
  ASSERT_OK(RestartCluster());
  conn_ = std::make_unique<PGConn>(ASSERT_RESULT(Connect()));
  ASSERT_OK(WriteFile("n3", 0));
  ASSERT_EQ(ASSERT_RESULT(Files("n3")), std::vector<std::string>{Expected(kNoFilter)});
}

// The flag should apply to new SST files without a restart.
TEST_F(PgBloomFilterPrefixTest, FlagChangedAtRunTime) {
  ASSERT_OK(CreateTable("n3", 3));
  ASSERT_OK(CreateTable("none"));

  SetFlag(false);
  for (const auto& table : {"n3", "none"}) {
    ASSERT_OK(WriteFile(table, 0));
    ASSERT_EQ(ASSERT_RESULT(Files(table)), std::vector<std::string>{Expected("DocKeyV3Filter")});
  }

  // With the flag on, reads should also check the SST files written before.
  SetFlag(true);
  auto before_n3 = ASSERT_RESULT(CheckedAndUseful("n3"));
  auto before_none = ASSERT_RESULT(CheckedAndUseful("none"));
  for (int i = 0; i != 50; ++i) {
    for (const auto& table : {"n3", "none"}) {
      ASSERT_OK(conn_->FetchFormat(
          "SELECT * FROM $0 WHERE k1 = $1 AND k2 = 0 AND k3 = 0 AND k4 = 0", table, 100 + i));
    }
  }
  auto after_n3 = ASSERT_RESULT(CheckedAndUseful("n3"));
  auto after_none = ASSERT_RESULT(CheckedAndUseful("none"));
  ASSERT_GT(after_none.first - before_none.first, 0);
  ASSERT_EQ(after_n3.first - before_n3.first, after_none.first - before_none.first);
  ASSERT_EQ(after_n3.second - before_n3.second, after_none.second - before_none.second);

  // The next flush follows the flag, the old SST file keeps its bloom filter.
  ASSERT_OK(WriteFile("n3", 1));
  ASSERT_OK(WriteFile("none", 1));
  ASSERT_EQ(ASSERT_RESULT(Files("n3")),
            (std::vector<std::string>{
                Expected("DocKeyPrefixFilter.3"), Expected("DocKeyV3Filter")}));
  ASSERT_EQ(ASSERT_RESULT(Files("none")),
            std::vector<std::string>(2, Expected("DocKeyV3Filter")));

  // The next compaction rewrites them.
  ASSERT_OK(Compact());
  ASSERT_EQ(ASSERT_RESULT(Files("n3")), std::vector<std::string>{Expected("DocKeyPrefixFilter.3")});
  ASSERT_EQ(ASSERT_RESULT(Files("none")), std::vector<std::string>{Expected("DocKeyV3Filter")});

  // And back off.
  SetFlag(false);
  ASSERT_OK(WriteFile("n3", 2));
  ASSERT_EQ(ASSERT_RESULT(Files("n3")),
            (std::vector<std::string>{
                Expected("DocKeyPrefixFilter.3"), Expected("DocKeyV3Filter")}));
  ASSERT_OK(Compact());
  ASSERT_EQ(ASSERT_RESULT(Files("n3")), std::vector<std::string>{Expected("DocKeyV3Filter")});
}

// ------------------------------------------------------------------------------------------------
// The bloom filter key and mode a read uses, on a mini cluster.
// ------------------------------------------------------------------------------------------------

class PgBloomFilterPrefixReadTest : public PgBloomFilterPrefixTest {
 protected:
  // Each SST file has one (k1, k2) prefix.
  Status WriteFiles(const std::string& table, int num_files, int first_batch = 0) {
    for (int b = first_batch; b != first_batch + num_files; ++b) {
      RETURN_NOT_OK(WriteFile(table, b));
    }
    return Status::OK();
  }

  // An odd k3 is absent, but it is within key ranges of all SST files, so only bloom filters can
  // exclude them.
  Status WriteOverlappingFile(const std::string& table, int file) {
    RETURN_NOT_OK(conn_->ExecuteFormat(
        "INSERT INTO $0 SELECT 0, 1, 2 * i, $1 * 1000 + i, i FROM generate_series(0, 99) i",
        table, file));
    return Flush();
  }

  // The (checked, useful) counter deltas of the table's tablets over the statements.
  Result<std::pair<uint64_t, uint64_t>> Counters(
      const std::string& table, const std::vector<std::string>& statements) {
    auto before = VERIFY_RESULT(CheckedAndUseful(table));
    for (const auto& statement : statements) {
      RETURN_NOT_OK(conn_->Fetch(statement));
    }
    auto after = VERIFY_RESULT(CheckedAndUseful(table));
    return std::make_pair(after.first - before.first, after.second - before.second);
  }

  // Point lookups of rows absent from every SST file whose first 2 key columns are in every SST
  // file.
  std::vector<std::string> AbsentPointLookups(const std::string& table, int batch = 1) {
    std::vector<std::string> result;
    for (int i = 0; i != 20; ++i) {
      result.push_back(Format(
          "SELECT * FROM $0 WHERE k1 = 0 AND k2 = $1 AND k3 = $2 AND k4 = 0", table, batch,
          200 + i));
    }
    return result;
  }

  // The rows the query gives on table, with "$0" standing for the table, and on the reference.
  Status ExpectSameRows(const std::string& query, const std::string& table,
                        const std::string& reference) {
    auto rows = VERIFY_RESULT(conn_->FetchAllAsString(Format(query, table)));
    auto expected = VERIFY_RESULT(conn_->FetchAllAsString(Format(query, reference)));
    SCHECK_EQ(rows, expected, IllegalState, Format("Query: $0", Format(query, table)));
    SCHECK(!expected.empty() || query.find("150") != std::string::npos, IllegalState,
           Format("Query returns no rows: $0", query));
    return Status::OK();
  }
};

namespace {

const std::vector<std::string> kRangeQueries = {
  "SELECT * FROM $0 WHERE k1 = 0 AND k2 = 2 AND k3 BETWEEN 5 AND 10 ORDER BY k1, k2, k3, k4",
  "SELECT * FROM $0 WHERE k1 = 0 AND k2 = 2 AND k3 BETWEEN 5 AND 10 "
      "ORDER BY k1 DESC, k2 DESC, k3 DESC, k4 DESC",
  "SELECT * FROM $0 WHERE k1 = 0 AND k2 IN (1, 2) AND k3 IN (5, 6) ORDER BY k1, k2, k3, k4",
  "SELECT * FROM $0 WHERE k1 = 0 AND k2 IN (1, 2) AND k3 IN (5, 6) "
      "ORDER BY k1 DESC, k2 DESC, k3 DESC, k4 DESC",
  "SELECT * FROM $0 WHERE k1 = 0 AND k2 IN (1, 2) AND k3 IN (5, 150) AND k4 IN (105, 205, 206) "
      "ORDER BY k1, k2, k3, k4",
  "SELECT * FROM $0 WHERE k1 = 0 AND (k2, k3) IN ((1, 5), (2, 6), (3, 7)) "
      "ORDER BY k1, k2, k3, k4",
  "SELECT * FROM $0 WHERE k1 = 0 AND (k2, k3) IN ((1, 5), (2, 6), (3, 7)) "
      "ORDER BY k1 DESC, k2 DESC, k3 DESC, k4 DESC",
  "SELECT * FROM $0 WHERE k1 = 0 AND k2 = 1 AND k3 = 5",
  "SELECT * FROM $0 WHERE k1 = 0 AND k2 >= 1 AND k2 <= 2 AND k3 = 5 ORDER BY k1, k2, k3, k4",
  "SELECT DISTINCT k1, k2 FROM $0 WHERE k1 = 0 ORDER BY k1, k2",
  "SELECT DISTINCT k1, k2, k3 FROM $0 WHERE k1 = 0 AND k2 IN (1, 2) AND k3 < 3 "
      "ORDER BY k1, k2, k3",
  "SELECT * FROM $0 WHERE k1 = 0 AND k2 IN (1, 2) AND k3 IN (150, 151)",
};

// The same on a table whose hash columns are k1 and k2.
const std::vector<std::string> kHashQueries = {
  "SELECT * FROM $0 WHERE k1 = 0 AND k2 = 2 AND k3 >= 0 AND k3 < 50 ORDER BY k3, k4",
  "SELECT * FROM $0 WHERE k1 = 0 AND k2 = 2 AND k3 IN (5, 6) ORDER BY k3, k4",
  "SELECT * FROM $0 WHERE k1 = 0 AND k2 IN (1, 2) AND k3 = 5 ORDER BY k2, k4",
  "SELECT * FROM $0 WHERE (k1, k2) IN ((0, 1), (0, 2)) AND k3 IN (5, 6) ORDER BY k2, k3, k4",
  "SELECT * FROM $0 WHERE k1 = 0 AND k2 = 2 AND k3 = 5",
};

} // namespace

TEST_F(PgBloomFilterPrefixReadTest, ScansReturnEveryRow) {
  ASSERT_OK(CreateTable("r3", 3));
  ASSERT_OK(CreateTable("r2", 2));
  ASSERT_OK(CreateTable("ref_r"));
  ASSERT_OK(CreateTable("h3", 3, /* hash= */ true));
  ASSERT_OK(CreateTable("h2", 2, /* hash= */ true));
  ASSERT_OK(CreateTable("ref_h", std::nullopt, /* hash= */ true));
  for (const auto& table : {"r3", "r2", "ref_r", "h3", "h2", "ref_h"}) {
    ASSERT_OK(WriteFiles(table, 4));
  }
  for (int pass = 0; pass != 2; ++pass) {
    for (const auto& query : kRangeQueries) {
      ASSERT_OK(ExpectSameRows(query, "r3", "ref_r"));
      ASSERT_OK(ExpectSameRows(query, "r2", "ref_r"));
    }
    for (const auto& query : kHashQueries) {
      ASSERT_OK(ExpectSameRows(query, "h3", "ref_h"));
      ASSERT_OK(ExpectSameRows(query, "h2", "ref_h"));
    }
    ASSERT_OK(RestartCluster());
    conn_ = std::make_unique<PGConn>(ASSERT_RESULT(Connect()));
  }
}

TEST_F(PgBloomFilterPrefixReadTest, PointLookups) {
  ASSERT_OK(CreateTable("n3", 3));
  ASSERT_OK(CreateTable("none"));
  ASSERT_OK(WriteFiles("n3", 4));
  ASSERT_OK(WriteFiles("none", 4));
  auto n3 = ASSERT_RESULT(Counters("n3", AbsentPointLookups("n3")));
  auto none = ASSERT_RESULT(Counters("none", AbsentPointLookups("none")));
  ASSERT_GT(n3.second, 0);
  ASSERT_GE(n3.second * 100, n3.first * 90) << "useful share";
  ASSERT_EQ(none.second, 0);
  ASSERT_OK(ExpectSameRows(
      "SELECT * FROM $0 WHERE k1 = 0 AND k2 = 1 AND k3 = 5 AND k4 = 105", "n3", "none"));
  // An insert that hits an existing row is a read of one key.
  ASSERT_NOK(conn_->Execute("INSERT INTO n3 VALUES (0, 1, 5, 105, 0)"));
}

TEST_F(PgBloomFilterPrefixReadTest, ScansSkipFiles) {
  ASSERT_OK(CreateTable("n3", 3));
  // SST files over the same key range, so the absent prefixes below lie inside each SST file.
  for (int file = 0; file != 4; ++file) {
    ASSERT_OK(WriteOverlappingFile("n3", file));
  }
  for (int pass = 0; pass != 2; ++pass) {
    auto fixed = ASSERT_RESULT(Counters("n3", {
        "SELECT * FROM n3 WHERE k1 = 0 AND k2 = 1 AND k3 = 151",
        "SELECT * FROM n3 WHERE k1 = 0 AND k2 = 1 AND k3 = 151 ORDER BY k1 DESC, k2 DESC, "
            "k3 DESC, k4 DESC"}));
    ASSERT_GT(fixed.second, 0) << "pass " << pass;
    // An equality on k1 would be in the scan bounds and not in the scan options.
    auto in_list = ASSERT_RESULT(Counters("n3", {
        "SELECT * FROM n3 WHERE k1 IN (0, 5) AND k2 IN (1, 2) AND k3 IN (151, 153)"}));
    ASSERT_GT(in_list.second, 0) << "pass " << pass;
    ASSERT_LE(in_list.first, 4 * 8) << "pass " << pass;
    ASSERT_OK(RestartCluster());
    conn_ = std::make_unique<PGConn>(ASSERT_RESULT(Connect()));
  }
}

// If N = 3, the bloom filter needs one more column than the scan fixes, so we can't check it.
TEST_F(PgBloomFilterPrefixReadTest, HashColumnsAndPrefix) {
  ASSERT_OK(CreateTable("h3", 3, /* hash= */ true));
  ASSERT_OK(CreateTable("h2", 2, /* hash= */ true));
  ASSERT_OK(WriteFiles("h3", 4));
  ASSERT_OK(WriteFiles("h2", 4));
  auto h3 = ASSERT_RESULT(Counters("h3", {
      "SELECT * FROM h3 WHERE k1 = 0 AND k2 = 2 AND k3 >= 0 AND k3 < 50"}));
  ASSERT_EQ(h3.first, 0);
  ASSERT_EQ(ASSERT_RESULT(conn_->FetchRow<PGUint64>(
                "SELECT COUNT(*) FROM h3 WHERE k1 = 0 AND k2 = 2 AND k3 >= 0 AND k3 < 50")),
            50);
  auto h2 = ASSERT_RESULT(Counters("h2", {
      "SELECT * FROM h2 WHERE k1 = 0 AND k2 IN (7, 8) AND k3 = 5"}));
  ASSERT_GT(h2.second, 0);
  ASSERT_LE(h2.first, 4 * 2);
}

// With the flag off, reads don't check bloom filters of DocKeyPrefixFilter.<k> SST files.
TEST_F(PgBloomFilterPrefixReadTest, FlagOff) {
  ASSERT_OK(CreateTable("n3", 3));
  ASSERT_OK(WriteFiles("n3", 4));
  SetFlag(false);
  auto n3 = ASSERT_RESULT(Counters("n3", AbsentPointLookups("n3")));
  ASSERT_EQ(n3.first, 0);
  ASSERT_OK(ExpectSameRows("SELECT COUNT(*) FROM $0 WHERE k1 = 0 AND k2 = 1 AND k3 = 5", "n3",
                           "n3"));
  ASSERT_EQ(ASSERT_RESULT(conn_->FetchRow<PGUint64>(
                "SELECT COUNT(*) FROM n3 WHERE k1 = 0 AND k2 IN (1, 2) AND k3 = 5")), 2);
}

// If rows share fewer than N columns, we should check the key of each row.
TEST_F(PgBloomFilterPrefixReadTest, BatchedFetchByKey) {
  ASSERT_OK(CreateTable("n3", 3));
  ASSERT_OK(CreateTable("none"));
  ASSERT_OK(conn_->Execute("CREATE INDEX n3_v ON n3 (v)"));
  ASSERT_OK(conn_->Execute("CREATE INDEX none_v ON none (v)"));
  ASSERT_OK(WriteFiles("n3", 4));
  ASSERT_OK(WriteFiles("none", 4));
  ASSERT_OK(conn_->Execute("SET enable_seqscan = off"));
  // Rows in 4 SST files, sharing only k1.
  const auto across = "SELECT * FROM $0 WHERE v IN (5, 105, 205, 305) ORDER BY v";
  ASSERT_OK(ExpectSameRows(across, "n3", "none"));
  auto n3 = ASSERT_RESULT(Counters("n3", {Format(across, "n3")}));
  ASSERT_GT(n3.second, 0);
  // Rows sharing 3 key columns, and one row.
  ASSERT_OK(ExpectSameRows("SELECT * FROM $0 WHERE v IN (105, 106) ORDER BY v", "n3", "none"));
  ASSERT_OK(ExpectSameRows("SELECT * FROM $0 WHERE v = 105", "n3", "none"));
}

// The scan only fixes 2 columns, so it can check DocKeyPrefixFilter.2, but not
// DocKeyPrefixFilter.3.
TEST_F(PgBloomFilterPrefixReadTest, MixedFilesScan) {
  ASSERT_OK(CreateTable("n2", 2));
  ASSERT_OK(CreateTable("n3", 3));
  ASSERT_OK(CreateTable("ref"));
  // SST files over the same key range, so the scan below reaches each of them.
  for (const auto& table : {"n2", "n3", "ref"}) {
    SetFlag(false);
    ASSERT_OK(WriteOverlappingFile(table, 0));
    SetFlag(true);
    ASSERT_OK(WriteOverlappingFile(table, 1));
  }
  for (const auto& [table, checked] : {std::pair{"n2", 2}, {"n3", 1}}) {
    ASSERT_EQ(ASSERT_RESULT(Files(table)),
              (std::vector<std::string>{Expected(Format("DocKeyPrefixFilter.$0", table + 1)),
                                        Expected("DocKeyV3Filter")}));
    ASSERT_OK(ExpectSameRows(
        "SELECT * FROM $0 WHERE k1 = 0 AND k2 = 1 ORDER BY k3, k4", table, "ref"));
    ASSERT_EQ(ASSERT_RESULT(Counters(
                  table, {Format("SELECT * FROM $0 WHERE k1 = 0 AND k2 = 1", table)})).first,
              checked) << table;
  }
}

TEST_F(PgBloomFilterPrefixReadTest, WithoutVariableMode) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_scan_choices_variable_bloom_filter) = false;
  ASSERT_OK(CreateTable("n3", 3));
  ASSERT_OK(CreateTable("ref"));
  ASSERT_OK(WriteFiles("n3", 4));
  ASSERT_OK(WriteFiles("ref", 4));
  for (const auto& query : kRangeQueries) {
    ASSERT_OK(ExpectSameRows(query, "n3", "ref"));
  }
}

// With use_docdb_aware_bloom_filter off, no read checks a bloom filter.
TEST_F(PgBloomFilterPrefixReadTest, BloomFiltersOff) {
  ASSERT_OK(CreateTable("n3", 3));
  ASSERT_OK(WriteFiles("n3", 3));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_use_docdb_aware_bloom_filter) = false;
  ASSERT_OK(RestartCluster());
  conn_ = std::make_unique<PGConn>(ASSERT_RESULT(Connect()));
  auto counters = ASSERT_RESULT(Counters("n3", AbsentPointLookups("n3")));
  ASSERT_EQ(counters.first, 0);
}

// The flag should not affect reads of tables without the parameter.
TEST_F(PgBloomFilterPrefixReadTest, CountersUnchangedWithoutParameter) {
  ASSERT_OK(CreateTable("t"));
  ASSERT_OK(CreateTable("h", std::nullopt, /* hash= */ true));
  ASSERT_OK(conn_->Execute("CREATE INDEX t_v ON t (v)"));
  ASSERT_OK(WriteFiles("t", 3));
  ASSERT_OK(WriteFiles("h", 3));
  ASSERT_OK(conn_->Execute("SET enable_seqscan = off"));
  const std::vector<std::pair<std::string, std::vector<std::string>>> reads = {
    {"t", AbsentPointLookups("t")},
    {"t", {"SELECT * FROM t WHERE k1 = 0 AND k2 = 1 AND k3 = 150",
           "SELECT * FROM t WHERE k1 = 0 AND k2 = 1 AND k3 BETWEEN 5 AND 10 "
               "ORDER BY k1 DESC, k2 DESC, k3 DESC, k4 DESC"}},
    {"t", {"SELECT * FROM t WHERE k1 IN (0, 1) AND k2 IN (1, 2) AND k3 IN (150, 151)"}},
    {"t", {"SELECT * FROM t WHERE v IN (5, 105, 205)"}},
    {"h", {"SELECT * FROM h WHERE k1 = 0 AND k2 = 1 AND k3 = 150 AND k4 = 0",
           "SELECT * FROM h WHERE k1 = 0 AND k2 IN (1, 7) AND k3 = 5",
           "SELECT * FROM h WHERE k1 = 0 AND k2 = 1 AND k3 >= 0 AND k3 < 50"}},
  };
  uint64_t total_checked = 0;
  for (const auto& [table, statements] : reads) {
    SetFlag(false);
    const auto flag_off = ASSERT_RESULT(Counters(table, statements));
    SetFlag(true);
    ASSERT_EQ(ASSERT_RESULT(Counters(table, statements)), flag_off) << statements.front();
    total_checked += flag_off.first;
  }
  ASSERT_GT(total_checked, 0);
}

// ------------------------------------------------------------------------------------------------
// An equality before the IN lists.
// ------------------------------------------------------------------------------------------------

namespace {

// Range-sharded tables: key (k1, k2, k3, k4); with a value, N = 3.
const std::vector<std::string> kInListRangeConditions = {
  "k1 = 2 AND k2 IN (1, 3, 4) AND k3 IN (2, 3, 6)",
  "k1 = 2 AND k2 IN (1, 3) AND k3 IN (1, 3, 5)",
  "k1 = 2 AND k2 IN (7, 8) AND k3 IN (2, 4)",
  "k1 = 2 AND k2 = 3 AND k3 IN (0, 4, 5, 10)",
  "k1 = 2 AND k2 IN (1, 3)",
  "k1 = 2 AND k2 > 1 AND k2 < 4 AND k3 IN (2, 4)",
  "k1 = 2 AND k2 <= 2 AND k3 IN (0, 3, 4)",
  "k1 = 2 AND (k2, k3) IN ((1, 2), (3, 4), (3, 5), (4, 0), (9, 9))",
  "k1 = 2 AND k2 IN (1, 1, 3, 3) AND k3 IN (2, 2, 4)",
  "k1 = 2 AND k2 IN (1, NULL, 3) AND k3 IN (NULL, 2, 4)",
  "k1 = 2 AND k1 > 1 AND k2 IN (1, 3) AND k3 IN (2, 4)",
  "k1 = 2 AND k1 > 3 AND k2 IN (1, 3) AND k3 IN (2, 4)",
  "k1 = 2 AND k1 < 3 AND k2 IN (1, 3) AND k3 IN (2, 4)",
  "k1 = 2 AND k2 IN (1, 3) AND k3 IN (2, 4) AND k4 > 11 AND k4 < 31",
  "k1 = 2 AND k2 IN (1, 3) AND k3 IN (2, 4) AND k4 >= 11 AND k4 <= 30",
  "k1 = 2 AND k2 IN (1, 3) AND k3 IN (2, 4) AND k4 IN (1, 11, 12, 99)",
  "k1 IN (1, 2) AND k2 IN (1, 3) AND k3 IN (2, 3)",
  "k1 = 4 AND k2 IN (5, 6) AND k3 IN (10, 11)",
  "k1 = 0 AND k2 IN (0) AND k3 IN (0, 1)",
  "k1 = 9 AND k2 IN (1, 3) AND k3 IN (2, 4)",
  "k1 = 2 AND k2 = 3 AND k3 = 4 AND k4 IN (1, 11, 13)",
  "k1 = 2 AND k3 IN (2, 4)",
  "k1 = 2 AND (k2, k3) IN ((1, 2), (3, 4)) AND k4 IN (1, 11)",
  "k1 = 2 AND k2 IN (1, 3) AND (k3, k4) IN ((2, 1), (4, 11), (5, 1))",
  "k1 >= 2 AND k1 <= 2 AND k2 IN (1, 3) AND k3 IN (2, 4)",
};

const std::vector<std::string> kInListRangeDistinct = {
  "SELECT DISTINCT k2 FROM $0 WHERE k1 = 2",
  "SELECT DISTINCT k2, k3 FROM $0 WHERE k1 = 2",
  "SELECT DISTINCT k2 FROM $0 WHERE k1 = 2 AND k2 IN (1, 3, 7) AND k3 IN (2, 3, 4)",
  "SELECT DISTINCT k2, k3 FROM $0 WHERE k1 = 2 AND k2 IN (1, 3, 7) AND k3 IN (2, 3, 4)",
  "SELECT DISTINCT k2, k3 FROM $0 WHERE k1 = 2 AND k2 IN (1, 3)",
  "SELECT DISTINCT k1, k2, k3 FROM $0 WHERE k1 = 2 AND k2 IN (1, 3, 7) AND k3 IN (2, 3, 4)",
};

// h3: hash column k1, range columns k2, k3, k4, N = 3.
const std::vector<std::string> kInListHash3Conditions = {
  "k1 = 2 AND k2 = 3 AND k3 IN (2, 3, 4, 11)",
  "k1 = 2 AND k2 = 3 AND k3 IN (1, 3)",
  "k1 = 2 AND k2 IN (1, 3) AND k3 IN (2, 3)",
  "k1 IN (1, 2) AND k2 = 3 AND k3 IN (2, 3)",
  "k1 = 2 AND k2 = 3 AND k3 IN (2, 4) AND k4 > 11",
  "k1 = 2 AND k2 = 3",
  "k1 = 2 AND k2 = 3 AND (k3, k4) IN ((2, 1), (4, 11), (5, 1))",
};

// h4: hash columns k1 and k2, range columns k3, k4, N = 4, the hash columns plus 2.
const std::vector<std::string> kInListHash4Conditions = {
  "k1 = 2 AND k2 = 3 AND k3 = 4 AND k4 IN (1, 11, 13, 14)",
  "k1 = 2 AND k2 = 3 AND k3 IN (2, 4) AND k4 IN (1, 11, 13)",
  "k1 = 2 AND k2 IN (1, 3) AND k3 = 4 AND k4 IN (1, 11, 13)",
  "k1 = 2 AND k2 = 3 AND k3 = 4",
};

constexpr int kInListFiles = 4;

} // namespace

class PgBloomFilterPrefixEqualityInListTest : public PgBloomFilterPrefixReadTest {
 protected:
  Status Reconnect() {
    conn_ = std::make_unique<PGConn>(VERIFY_RESULT(Connect()));
    RETURN_NOT_OK(conn_->Execute("SET enable_bitmapscan = off"));
    return conn_->Execute("SET enable_seqscan = off");
  }

  // A table with key columns k1..k4 in the key order given, with the key's value or none.
  Status CreateKeyed(const std::string& name, const std::string& key, std::optional<int> value,
                     const std::string& split = "") {
    return conn_->ExecuteFormat(
        "CREATE TABLE $0 (k1 INT, k2 INT, k3 INT, k4 INT, v INT, PRIMARY KEY ($1) $2) $3",
        name, key, value ? Format("WITH (yb_bloom_filter_prefix_columns = $0)", *value) : "",
        split);
  }

  // An odd k3 is absent, but it is within key ranges of all SST files, so only bloom filters can
  // exclude them.
  Status LoadEvery(const std::vector<std::string>& tables) {
    for (int f = 0; f != kInListFiles; ++f) {
      for (const auto& table : tables) {
        RETURN_NOT_OK(conn_->ExecuteFormat(
            "INSERT INTO $0 SELECT a, b, 2 * c, $1 * 10 + j, a * 1000 + b * 100 + c * 10 + j "
            "FROM generate_series(0, 4) a, generate_series(0, 5) b, generate_series(0, 5) c, "
            "generate_series(0, 2) j", table, f));
      }
      RETURN_NOT_OK(Flush());
    }
    return Status::OK();
  }

  // Each SST file has one value of k1, but its key range covers all combinations.
  Status LoadSplit(const std::vector<std::string>& tables) {
    for (int f = 0; f != kInListFiles; ++f) {
      for (const auto& table : tables) {
        RETURN_NOT_OK(conn_->ExecuteFormat(
            "INSERT INTO $0 SELECT $1, b, 2 * c, j, 0 "
            "FROM generate_series(0, 5) b, generate_series(0, 5) c, generate_series(0, 11) j",
            table, f));
        RETURN_NOT_OK(conn_->ExecuteFormat(
            "INSERT INTO $0 VALUES (-1, 0, 0, $1, 0), (100, 0, 0, $1, 0)", table, f));
      }
      RETURN_NOT_OK(Flush());
    }
    return Status::OK();
  }

  Status CheckUseful(const std::string& table, const std::string& condition, int combinations) {
    const auto statement = Format("SELECT * FROM $0 WHERE $1", table, condition);
    const auto [checked, useful] = VERIFY_RESULT(Counters(table, {statement}));
    LOG(INFO) << "scan " << statement << ": checked " << checked << ", useful " << useful;
    SCHECK_GT(checked, 0U, IllegalState, statement);
    SCHECK_LE(checked, static_cast<uint64_t>(kInListFiles * combinations), IllegalState,
              statement);
    SCHECK_GE(useful * 100, checked * 95, IllegalState, statement);
    return Status::OK();
  }

  // The scan checks no bloom filter of the table, whose SST files all have DocKeyPrefixFilter.3.
  Status CheckNone(const std::string& table, const std::string& condition) {
    const auto statement = Format("SELECT * FROM $0 WHERE $1", table, condition);
    const auto [checked, useful] = VERIFY_RESULT(Counters(table, {statement}));
    LOG(INFO) << "scan " << statement << ": checked " << checked << ", useful " << useful;
    SCHECK_EQ(checked, 0U, IllegalState, statement);
    return Status::OK();
  }
};

// The equality on k1 is only in the scan bounds, but the bloom filter key should also include k1.
TEST_F(PgBloomFilterPrefixEqualityInListTest, EqualityBeforeInListsChecksLongerFilter) {
  ASSERT_OK(Reconnect());
  const std::string key = "k1 ASC, k2 ASC, k3 ASC, k4 ASC";
  ASSERT_OK(CreateKeyed("e3", key, 3));
  ASSERT_OK(CreateKeyed("e_none", key, std::nullopt));
  ASSERT_OK(CreateKeyed("s3", key, 3));
  ASSERT_OK(CreateKeyed("s_none", key, std::nullopt));
  ASSERT_OK(LoadEvery({"e3", "e_none"}));
  ASSERT_OK(LoadSplit({"s3", "s_none"}));
  ASSERT_EQ(ASSERT_RESULT(Files("e3")),
            std::vector<std::string>(kInListFiles, Expected("DocKeyPrefixFilter.3")));
  // DocKeyV3Filter can exclude SST files without k1 = 2.
  const auto split_without =
      ASSERT_RESULT(Counters("s_none", {"SELECT * FROM s_none WHERE k1 = 2 AND k2 IN (1, 3) "
                                        "AND k3 IN (1, 3, 5)"}));
  ASSERT_GT(split_without.second, 0);
  for (const auto& table : {"e3", "s3"}) {
    ASSERT_OK(CheckUseful(table, "k1 = 2 AND k2 IN (1, 3) AND k3 IN (1, 3, 5)", 6));
    ASSERT_OK(CheckUseful(table, "k1 = 2 AND k2 = 3 AND k3 IN (1, 3, 5)", 3));
  }
}

// In these scans the bloom filter key can't include all N columns or can't change for each
// combination.
TEST_F(PgBloomFilterPrefixEqualityInListTest, ScansOutsideREUnchanged) {
  ASSERT_OK(Reconnect());
  ASSERT_OK(CreateKeyed("e3", "k1 ASC, k2 ASC, k3 ASC, k4 ASC", 3));
  ASSERT_OK(LoadEvery({"e3"}));
  ASSERT_OK(CheckNone("e3", "k1 = 2 AND k2 IN (1, 3)"));
  ASSERT_OK(CheckNone("e3", "k1 = 2 AND k2 > 1 AND k2 < 4 AND k3 IN (1, 3, 5)"));
  ASSERT_OK(CheckNone(
      "e3", "k1 = 2 AND k2 IN (1, 3) AND k3 IN (1, 3, 5) ORDER BY k1 DESC, k2 DESC, k3 DESC"));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_scan_choices_variable_bloom_filter) = false;
  ASSERT_OK(CheckNone("e3", "k1 = 2 AND k2 IN (1, 3) AND k3 IN (1, 3, 5)"));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_scan_choices_variable_bloom_filter) = true;
}

// Same for a hash-sharded table.
TEST_F(PgBloomFilterPrefixEqualityInListTest, HashColumnsThenEqualityThenInList) {
  ASSERT_OK(Reconnect());
  ASSERT_OK(CreateKeyed("h4", "(k1, k2) HASH, k3 ASC, k4 ASC", 4, "SPLIT INTO 1 TABLETS"));
  ASSERT_OK(LoadEvery({"h4"}));
  for (const auto& batch : {"on", "off"}) {
    ASSERT_OK(conn_->ExecuteFormat("SET yb_enable_hash_batch_in = $0", batch));
    ASSERT_OK(CheckUseful("h4", "k1 = 2 AND k2 = 3 AND k3 = 4 AND k4 IN (13, 15, 17)", 3));
  }
}

// Results should be the same as without bloom filters. Small pages stop the scan inside and between
// combinations.
TEST_F(PgBloomFilterPrefixEqualityInListTest, RowsSameAsWithFiltersOff) {
  ASSERT_OK(Reconnect());
  ASSERT_OK(CreateKeyed("r3", "k1 ASC, k2 ASC, k3 ASC, k4 ASC", 3));
  ASSERT_OK(CreateKeyed(
      "r3s", "k1 ASC, k2 ASC, k3 ASC, k4 ASC", 3,
      "SPLIT AT VALUES ((1), (2, 1, 2, 5), (2, 2, 4), (2, 3, 2, 15), (2, 3, 5), (3, 1))"));
  ASSERT_OK(CreateKeyed("dk2", "k1 ASC, k2 DESC, k3 ASC, k4 ASC", 3));
  ASSERT_OK(CreateKeyed("dk13", "k1 DESC, k2 ASC, k3 DESC, k4 DESC", 3));
  ASSERT_OK(CreateKeyed("h3", "(k1) HASH, k2 ASC, k3 ASC, k4 ASC", 3, "SPLIT INTO 3 TABLETS"));
  ASSERT_OK(CreateKeyed("h4", "(k1, k2) HASH, k3 ASC, k4 ASC", 4, "SPLIT INTO 2 TABLETS"));
  ASSERT_OK(LoadEvery({"r3", "r3s", "dk2", "dk13", "h3", "h4"}));

  struct Table {
    std::string name;
    std::string forward;
    std::string backward;
  };
  const std::vector<Table> range_tables = {
    {"r3", "ORDER BY k1, k2, k3, k4", "ORDER BY k1 DESC, k2 DESC, k3 DESC, k4 DESC"},
    {"r3s", "ORDER BY k1, k2, k3, k4", "ORDER BY k1 DESC, k2 DESC, k3 DESC, k4 DESC"},
    {"dk2", "ORDER BY k1, k2 DESC, k3, k4", "ORDER BY k1 DESC, k2, k3 DESC, k4 DESC"},
    {"dk13", "ORDER BY k1 DESC, k2, k3 DESC, k4 DESC", "ORDER BY k1, k2 DESC, k3, k4"},
  };
  std::vector<std::pair<std::string, std::string>> statements;  // Setting, statement.
  for (const auto& table : range_tables) {
    for (const auto& condition : kInListRangeConditions) {
      for (const auto& order : {std::string(), table.forward, table.backward}) {
        statements.emplace_back(
            "", Format("SELECT * FROM $0 WHERE $1 $2", table.name, condition, order));
      }
    }
    // These comparisons reach DocDB as options for a group of columns.
    for (const auto& order : {std::string(), table.forward, table.backward}) {
      for (const auto& values : {"(1, 2), (3, 4), (3, 5), (4, 0), (9, 9)", "(1, 2), (1, 4)"}) {
        statements.emplace_back("", Format(
            "/*+ Leading((v $0)) YbBatchedNL(v $0) */ SELECT $0.* FROM (VALUES $1) AS v(a, b), "
            "$0 WHERE k1 = 2 AND k2 = v.a AND k3 = v.b $2", table.name, values, order));
        statements.emplace_back("", Format(
            "/*+ Leading((v $0)) YbBatchedNL(v $0) */ SELECT $0.* FROM (VALUES $1) AS v(a, b), "
            "$0 WHERE k1 = 2 AND k2 = 3 AND k3 = v.a AND k4 = v.b $2", table.name, values,
            order));
      }
      statements.emplace_back("", Format(
          "SELECT * FROM $0 WHERE k1 = 2 AND ROW(k2, k3) = ANY (ARRAY[ROW(1, 2), ROW(3, 4), "
          "ROW(3, 5), ROW(9, 9)]) $1", table.name, order));
    }
    for (const auto& distinct : kInListRangeDistinct) {
      statements.emplace_back("", Format(distinct, table.name));
      statements.emplace_back("", Format(distinct, table.name) + " ORDER BY k2 DESC");
    }
  }
  for (const auto& batch : {"on", "off"}) {
    const auto setting = Format("SET yb_enable_hash_batch_in = $0", batch);
    for (const auto& [table, conditions] : std::vector<std::pair<std::string,
             std::vector<std::string>>>{{"h3", kInListHash3Conditions},
                                        {"h4", kInListHash4Conditions}}) {
      for (const auto& condition : conditions) {
        for (const auto& order : {"", "ORDER BY k1, k2, k3, k4",
                                  "ORDER BY k1 DESC, k2 DESC, k3 DESC, k4 DESC"}) {
          statements.emplace_back(
              setting, Format("SELECT * FROM $0 WHERE $1 $2", table, condition, order));
        }
      }
    }
    statements.emplace_back(setting, "SELECT DISTINCT k3 FROM h3 WHERE k1 = 2 AND k2 = 3");
    statements.emplace_back(
        setting, "SELECT DISTINCT k2, k3 FROM h3 WHERE k1 = 2 AND k2 = 3 AND k3 IN (2, 3, 4)");
  }

  // Pages end inside a combination (1, 5) or between two (12, because each combination has 12
  // rows).
  auto run_all = [&]() -> Result<std::vector<std::string>> {
    RETURN_NOT_OK(Reconnect());
    std::vector<std::string> result;
    for (int limit : {1024, 1, 5, 12}) {
      RETURN_NOT_OK(conn_->ExecuteFormat("SET yb_fetch_row_limit = $0", limit));
      for (const auto& [setting, statement] : statements) {
        if (!setting.empty()) {
          RETURN_NOT_OK(conn_->Execute(setting));
        }
        auto rows = conn_->FetchAllAsString(statement);
        result.push_back(Format("limit $0, $1, $2 -> $3", limit, setting, statement,
                                rows.ok() ? *rows : "ERROR " + rows.status().ToString()));
      }
    }
    return result;
  };
  const auto with_filters = ASSERT_RESULT(run_all());
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_use_docdb_aware_bloom_filter) = false;
  ASSERT_OK(RestartCluster());
  const auto filters_off = ASSERT_RESULT(run_all());
  ASSERT_EQ(with_filters.size(), filters_off.size());
  size_t differ = 0, with_rows = 0;
  for (size_t i = 0; i != with_filters.size(); ++i) {
    with_rows += with_filters[i].find(" -> ") + 4 < with_filters[i].size();
    if (with_filters[i] != filters_off[i]) {
      ++differ;
      LOG(INFO) << "rows differ: " << with_filters[i] << "\n  filters off: " << filters_off[i];
    }
  }
  LOG(INFO) << "statements: " << with_filters.size() << ", with rows: " << with_rows;
  ASSERT_EQ(differ, 0);
}

// ------------------------------------------------------------------------------------------------
// How many bloom filters IN lists and joins check.
// ------------------------------------------------------------------------------------------------

class PgBloomFilterPrefixCostTest : public PgBloomFilterPrefixReadTest {
 protected:
  // An odd k3 is absent, but it is within key ranges of all SST files, so only bloom filters can
  // exclude them.
  static constexpr int kCostFiles = 4;

  Status Load(const std::vector<std::string>& tables) {
    for (int f = 0; f != kCostFiles; ++f) {
      for (const auto& table : tables) {
        RETURN_NOT_OK(conn_->ExecuteFormat(
            "INSERT INTO $0 SELECT a, b, 2 * c, $1 * 10 + j, a * 1000 + b * 100 + c * 10 + j "
            "FROM generate_series(0, 4) a, generate_series(0, 5) b, generate_series(0, 5) c, "
            "generate_series(0, 2) j", table, f));
      }
      RETURN_NOT_OK(Flush());
    }
    return Status::OK();
  }

  Status Create(const std::string& name, const std::string& key, std::optional<int> value,
                const std::string& split = "") {
    return conn_->ExecuteFormat(
        "CREATE TABLE $0 (k1 INT, k2 INT, k3 INT, k4 INT, v INT, PRIMARY KEY ($1) $2) $3",
        name, key, value ? Format("WITH (yb_bloom_filter_prefix_columns = $0)", *value) : "",
        split);
  }
};

TEST_F(PgBloomFilterPrefixCostTest, HashInListSameChecksAsWithoutParameter) {
  ASSERT_OK(conn_->Execute("SET enable_seqscan = off"));
  ASSERT_OK(Create("h2", "(k1, k2) HASH, k3 ASC, k4 ASC", 2, "SPLIT INTO 1 TABLETS"));
  ASSERT_OK(Create("hn", "(k1, k2) HASH, k3 ASC, k4 ASC", std::nullopt, "SPLIT INTO 1 TABLETS"));
  ASSERT_OK(Load({"h2", "hn"}));
  for (const auto& batch : {"on", "off"}) {
    ASSERT_OK(conn_->ExecuteFormat("SET yb_enable_hash_batch_in = $0", batch));
    const auto statement = "SELECT * FROM $0 WHERE k1 IN (1, 2, 9) AND k2 IN (3, 4, 8)";
    auto with_value = ASSERT_RESULT(Counters("h2", {Format(statement, "h2")}));
    auto without = ASSERT_RESULT(Counters("hn", {Format(statement, "hn")}));
    LOG(INFO) << "hash IN list, batch " << batch << ": N = hash columns " << AsString(with_value)
              << ", without the parameter " << AsString(without);
    ASSERT_GT(with_value.first, 0) << batch;
    ASSERT_EQ(with_value.first, without.first) << batch;
  }
}

// Each combination should check an SST file at most once.
TEST_F(PgBloomFilterPrefixCostTest, InListAndBatchedNestedLoopCost) {
  ASSERT_OK(conn_->Execute("SET enable_seqscan = off"));
  ASSERT_OK(Create("r3", "k1 ASC, k2 ASC, k3 ASC, k4 ASC", 3));
  ASSERT_OK(Load({"r3"}));
  struct Case {
    std::string name;
    std::string condition;
    int combinations;
  };
  const std::vector<Case> cases = {
    {"present", "k1 IN (1, 2) AND k2 IN (3, 4) AND k3 IN (2, 4)", 8},
    {"misses between keys", "k1 IN (1, 2) AND k2 IN (3, 4) AND k3 IN (1, 3)", 8},
    {"misses past the upper bound", "k1 IN (1, 2) AND k2 IN (3, 4) AND k3 IN (21, 23)", 8},
  };
  for (const auto& c : cases) {
    auto [checked, useful] = ASSERT_RESULT(Counters(
        "r3", {Format("SELECT * FROM r3 WHERE $0", c.condition)}));
    LOG(INFO) << "cost, IN list, " << c.name << ": checked " << checked << ", useful "
              << useful << ", per combination " << 1.0 * checked / c.combinations;
    ASSERT_LE(checked, static_cast<uint64_t>(kCostFiles * c.combinations)) << c.name;
  }
  for (const auto& [name, values] : std::vector<std::pair<std::string, std::string>>{
           {"present", "(1, 3, 2), (1, 4, 4), (2, 3, 6), (2, 4, 8)"},
           {"misses between keys", "(1, 3, 1), (1, 4, 3), (2, 3, 5), (2, 4, 7)"},
           {"misses past the upper bound", "(1, 3, 21), (1, 4, 23), (2, 3, 25), (2, 4, 27)"}}) {
    auto [checked, useful] = ASSERT_RESULT(Counters("r3", {Format(
        "/*+ Leading((v r3)) YbBatchedNL(v r3) */ SELECT r3.* FROM (VALUES $0) AS v(a, b, c), r3 "
        "WHERE k1 = v.a AND k2 = v.b AND k3 = v.c", values)}));
    LOG(INFO) << "cost, batched nested loop, " << name << ": checked " << checked
              << ", useful " << useful << ", per combination " << checked / 4.0;
    ASSERT_LE(checked, static_cast<uint64_t>(kCostFiles * 4)) << name;
  }
}

// ------------------------------------------------------------------------------------------------
// Conflict checks against the regular DB.
// ------------------------------------------------------------------------------------------------

class PgBloomFilterPrefixConflictTest : public PgBloomFilterPrefixTest {
 protected:
  // The update is flushed with the given flag value, into an SST file that is newer than the read
  // time of the transaction with the locking read. Otherwise the conflict check would skip this SST
  // file before checking its bloom filter.
  // Returns "conflict" for a serialization error, otherwise the value from the locking read.
  Result<std::string> LockAfterConcurrentUpdate(
      const std::string& table, const std::string& update, const std::string& lock,
      bool flag_for_update) {
    auto conn1 = VERIFY_RESULT(Connect());
    auto conn2 = VERIFY_RESULT(Connect());
    RETURN_NOT_OK(conn1.Execute("SET yb_lock_pk_single_rpc = on"));
    RETURN_NOT_OK(conn1.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
    RETURN_NOT_OK(conn1.FetchRow<PGUint64>(Format("SELECT COUNT(*) FROM $0", table)));
    SetFlag(flag_for_update);
    RETURN_NOT_OK(conn2.Execute(update));
    RETURN_NOT_OK(Flush());
    SetFlag(true);
    auto result = conn1.FetchRow<int32_t>(lock);
    RETURN_NOT_OK(conn1.RollbackTransaction());
    if (!result.ok()) {
      SCHECK(IsSerializeAccessError(result.status()), IllegalState,
             Format("Unexpected error: $0", result.status()));
      return std::string("conflict");
    }
    return std::to_string(*result);
  }
};

// We still miss the conflict in SST files with DocKeyV3Filter, same as without the parameter. This
// is only possible if yb_lock_pk_single_rpc is on.
TEST_F(PgBloomFilterPrefixConflictTest, RootKeyIntentFindsConflictInPrefixFilterFile) {
  ASSERT_OK(conn_->Execute(
      "CREATE TABLE r (k REAL, v INT, PRIMARY KEY (k ASC) "
      "WITH (yb_bloom_filter_prefix_columns = 1))"));
  ASSERT_OK(conn_->Execute("INSERT INTO r SELECT i + 0.5, i FROM generate_series(1, 3000) i"));
  ASSERT_OK(Flush());
  // YSQL can't bind a float8 value to a real column, so DocDB locks the root key of the table.
  ASSERT_EQ(ASSERT_RESULT(LockAfterConcurrentUpdate(
                "r", "UPDATE r SET v = v + 1000 WHERE k = 1500.5::real",
                "SELECT v FROM r WHERE k = 1500.5::float8 FOR UPDATE",
                /* flag_for_update= */ true)),
            "conflict");
}

TEST_F(PgBloomFilterPrefixConflictTest, WholeKeyIntentFindsConflictInEachFileKind) {
  ASSERT_OK(conn_->Execute(
      "CREATE TABLE t (a INT, b INT, c INT, v INT, PRIMARY KEY (a ASC, b ASC, c ASC) "
      "WITH (yb_bloom_filter_prefix_columns = 2))"));
  ASSERT_OK(conn_->Execute(
      "INSERT INTO t SELECT i / 100, i / 10 % 10, i % 10, i FROM generate_series(0, 999) i"));
  ASSERT_OK(Flush());
  int row = 100;
  for (bool flag : {false, true}) {
    row += 111;
    const auto key = Format("a = $0 AND b = $1 AND c = $2", row / 100, row / 10 % 10, row % 10);
    const auto update = Format("UPDATE t SET v = v + 1000 WHERE $0", key);
    ASSERT_EQ(ASSERT_RESULT(LockAfterConcurrentUpdate(
                  "t", update, Format("SELECT v FROM t WHERE $0 FOR UPDATE", key), flag)),
              "conflict") << flag;
    // Another row doesn't have a conflict.
    ASSERT_EQ(ASSERT_RESULT(LockAfterConcurrentUpdate(
                  "t", update, "SELECT v FROM t WHERE a = 9 AND b = 8 AND c = 7 FOR UPDATE", flag)),
              "987") << flag;
  }
  const auto files = ASSERT_RESULT(Files("t"));
  ASSERT_EQ(std::set<std::string>(files.begin(), files.end()),
            (std::set<std::string>{Expected("DocKeyPrefixFilter.2"), Expected("DocKeyV3Filter")}));
}

// The vector index doesn't have a value, so we should use the value of the primary table.
TEST_F(PgBloomFilterPrefixConflictTest, ConflictCheckPolicyGroupsFromPrimaryTable) {
  const docdb::BloomFilterPolicyGroups kUpToV3 = docdb::BloomFilterPolicyGroup::kUpToV3;
  const auto kAll =
      docdb::BloomFilterPolicyGroup::kUpToV3 | docdb::BloomFilterPolicyGroup::kPrefixColumns;
  auto check = [this](const std::string& table, docdb::BloomFilterPolicyGroups expected) -> Status {
    for (const auto& peer : VERIFY_RESULT(Peers(table))) {
      auto tablet = VERIFY_RESULT(peer->shared_tablet());
      SCHECK_EQ(tablet->TEST_GetConflictCheckBloomFilterPolicyGroups(), expected, IllegalState,
                table);
    }
    return Status::OK();
  };
  ASSERT_OK(conn_->Execute("CREATE EXTENSION vector"));
  ASSERT_OK(conn_->Execute(
      "CREATE TABLE t (k1 INT, k2 INT, emb vector(3), "
      "PRIMARY KEY (k1 ASC, k2 ASC) WITH (yb_bloom_filter_prefix_columns = 2))"));
  ASSERT_OK(conn_->Execute("CREATE INDEX ON t USING ybhnsw (emb vector_l2_ops)"));
  ASSERT_OK(CreateTable("none"));
  ASSERT_OK(check("t", kAll));
  ASSERT_OK(check("none", kUpToV3));
  SetFlag(false);
  ASSERT_OK(check("t", kUpToV3));
  SetFlag(true);

  ASSERT_OK(conn_->Execute("CREATE DATABASE colo WITH colocation = true"));
  auto colo_conn = ASSERT_RESULT(ConnectToDB("colo"));
  ASSERT_OK(colo_conn.Execute("CREATE TABLE c (k INT, v INT, PRIMARY KEY (k ASC))"));
  ASSERT_OK(check("c", kUpToV3));
}

// ------------------------------------------------------------------------------------------------
// CREATE TABLE with the primary key's WITH.
// ------------------------------------------------------------------------------------------------

namespace {

constexpr auto kParam = "yb_bloom_filter_prefix_columns";

// Excludes the text of the statement, because it can have the same names as the error.
std::string ErrorText(const Status& s) {
  auto text = s.ToString();
  static const std::string kMessage = "message: ";
  auto pos = text.find(kMessage);
  if (pos != std::string::npos) {
    text = text.substr(pos + kMessage.size());
  }
  pos = text.find(" (aux msg ");
  if (pos != std::string::npos) {
    text = text.substr(0, pos);
  }
  std::string result;
  bool skip_caret = false;
  for (const auto& line : StringSplit(text, '\n')) {
    if (line.starts_with("LINE ")) {
      skip_caret = true;
      continue;
    }
    if (skip_caret) {
      skip_caret = false;
      continue;
    }
    result += line;
    result += '\n';
  }
  return result;
}

} // namespace

class PgBloomFilterPrefixCreateTableTest : public PgBloomFilterPrefixTest {
 protected:
  void SetUp() override {
    PgBloomFilterPrefixTest::SetUp();
    conn_->SetNoticeProcessor(
        [](void* arg, const char* message) {
          static_cast<std::vector<std::string>*>(arg)->push_back(message);
        },
        &notices_);
  }

  // The key index's pg_class.reloptions, or "none" for a table without a key or without options.
  Result<std::string> KeyReloptions(PGConn* conn, const std::string& table) {
    auto rows = VERIFY_RESULT(conn->FetchRows<std::string>(Format(
        "SELECT COALESCE(c.reloptions::text, 'none') FROM pg_index i "
        "JOIN pg_class c ON c.oid = i.indexrelid "
        "WHERE i.indrelid = '$0'::regclass AND i.indisprimary", table)));
    return rows.empty() ? std::string("none") : rows.front();
  }

  Result<std::string> KeyReloptions(const std::string& table) {
    return KeyReloptions(conn_.get(), table);
  }

  Result<std::string> TableReloptions(const std::string& table) {
    return conn_->FetchRow<std::string>(Format(
        "SELECT COALESCE(reloptions::text, 'none') FROM pg_class WHERE oid = '$0'::regclass",
        table));
  }

  // The value in the schema of each of the table's tablets, "none" where it has none.
  Result<std::set<std::string>> TabletValues(const std::string& table) {
    std::set<std::string> result;
    for (const auto& peer : VERIFY_RESULT(Peers(table))) {
      const auto& value =
          peer->tablet_metadata()->schema()->table_properties().bloom_filter_prefix_columns();
      result.insert(value ? std::to_string(*value) : "none");
    }
    return result;
  }

  Status CheckValue(const std::string& table, std::optional<int> value) {
    const auto expected_key = value ? Format("{$0=$1}", kParam, *value) : "none";
    SCHECK_EQ(VERIFY_RESULT(KeyReloptions(table)), expected_key, IllegalState, table);
    const auto table_options = VERIFY_RESULT(TableReloptions(table));
    SCHECK(table_options.find(kParam) == std::string::npos, IllegalState,
           Format("$0: table options $1", table, table_options));
    SCHECK_EQ(VERIFY_RESULT(TabletValues(table)),
              (std::set<std::string>{value ? std::to_string(*value) : "none"}),
              IllegalState, table);
    return Status::OK();
  }

  // Whether a notice names the parameter, and the table when given.
  bool Noticed(const std::string& table = "") const {
    for (const auto& notice : notices_) {
      if (notice.find(kParam) != std::string::npos &&
          (table.empty() || notice.find(table) != std::string::npos)) {
        return true;
      }
    }
    return false;
  }

  // An error with the SQLSTATE given, naming the parameter, and holding contains.
  static Status CheckError(
      const Status& s, YBPgErrorCode code, const std::string& contains = "") {
    SCHECK(!s.ok(), IllegalState, "Expected an error");
    SCHECK(PgsqlError(s) == code, IllegalState, ErrorText(s));
    SCHECK(ErrorText(s).find(kParam) != std::string::npos, IllegalState, ErrorText(s));
    SCHECK(contains.empty() || ErrorText(s).find(contains) != std::string::npos, IllegalState,
           Format("$0 lacks $1", ErrorText(s), contains));
    return Status::OK();
  }

  Result<bool> TableExists(const std::string& table) {
    return VERIFY_RESULT(conn_->FetchRow<PGUint64>(Format(
        "SELECT COUNT(*) FROM pg_class WHERE relname = '$0'", table))) > 0;
  }

  // The number of DocDB tables whose name is table.
  Result<size_t> DocDBTables(const std::string& table) {
    size_t result = 0;
    for (const auto& name : VERIFY_RESULT(client_->ListTables(table, /* exclude_ysql= */ false))) {
      if (name.table_name() == table) {
        ++result;
      }
    }
    return result;
  }

  // A rejected CREATE TABLE leaves no catalog row and no DocDB table.
  Status CheckNothingLeft(const std::string& table) {
    SCHECK(!VERIFY_RESULT(TableExists(table)), IllegalState, table);
    SCHECK_EQ(VERIFY_RESULT(DocDBTables(table)), 0, IllegalState, table);
    return Status::OK();
  }

  // Also waits until conn sees the new value.
  Status SetSetting(bool on, PGConn* conn = nullptr) {
    RETURN_NOT_OK(SET_FLAG(ysql_yb_enable_prefix_columns_bloom_filter, on));
    conn = conn ? conn : conn_.get();
    const std::string expected = on ? "on" : "off";
    return WaitFor(
        [conn, &expected]() -> Result<bool> {
          return VERIFY_RESULT(conn->FetchRow<std::string>(Format("SHOW $0", kSetting))) ==
                 expected;
        },
        30s * kTimeMultiplier, Format("$0 = $1", kSetting, expected));
  }

  // Writes rows into a table whose first two columns are its int key columns, and flushes.
  Status WriteKeyRows(const std::string& table, int batch = 0) {
    RETURN_NOT_OK(conn_->ExecuteFormat(
        "INSERT INTO $0 (k1, k2) SELECT i, i FROM generate_series($1, $2) i", table,
        batch * kRowsPerFile, (batch + 1) * kRowsPerFile - 1));
    return Flush();
  }

  std::vector<std::string> notices_;
};

TEST_F(PgBloomFilterPrefixCreateTableTest, CreateTableCarriesValue) {
  ASSERT_OK(conn_->ExecuteFormat(
      "CREATE TABLE range_t (k1 INT, k2 INT, k3 INT, k4 INT, v INT, "
      "PRIMARY KEY (k1 ASC, k2 ASC, k3 ASC, k4 ASC) WITH ($0 = 3))", kParam));
  ASSERT_OK(conn_->ExecuteFormat(
      "CREATE TABLE hash_t (k1 INT, k2 INT, k3 INT, v INT, "
      "PRIMARY KEY ((k1, k2) HASH, k3) WITH ($0 = 2))", kParam));
  ASSERT_OK(conn_->ExecuteFormat(
      "CREATE TABLE column_t (k INT PRIMARY KEY WITH ($0 = 1), v INT)", kParam));
  ASSERT_OK(conn_->Execute(
      "CREATE TABLE none_t (k1 INT, k2 INT, v INT, PRIMARY KEY (k1 ASC, k2 ASC))"));
  ASSERT_EQ(notices_, std::vector<std::string>()) << "A valid value gives no warning";
  ASSERT_OK(CheckValue("range_t", 3));
  ASSERT_OK(CheckValue("hash_t", 2));
  ASSERT_OK(CheckValue("column_t", 1));
  ASSERT_OK(CheckValue("none_t", std::nullopt));
  // The tablets write the bloom filter the key gives them.
  ASSERT_OK(WriteFile("range_t", 0));
  ASSERT_EQ(ASSERT_RESULT(Files("range_t")),
            std::vector<std::string>{Expected("DocKeyPrefixFilter.3")});
}

TEST_F(PgBloomFilterPrefixCreateTableTest, RoutesCarryKeyValue) {
  auto create = [this](const std::string& table) {
    return conn_->ExecuteFormat(
        "CREATE TABLE $0 (k1 INT, k2 INT, k3 INT, v INT, g INT GENERATED ALWAYS AS (k3 + 1) STORED,"
        " PRIMARY KEY (k1 ASC, k2 ASC) WITH ($1 = 2))", table, kParam);
  };
  // Kept by a rewrite.
  for (const auto& [table, statement] : std::vector<std::pair<std::string, std::string>>{
           {"tr", "TRUNCATE tr"},
           {"ac", "ALTER TABLE ac ADD COLUMN w FLOAT DEFAULT random()"},
           {"nt", "ALTER TABLE nt ALTER COLUMN v TYPE BIGINT"},
           {"kt", "ALTER TABLE kt ALTER COLUMN k2 TYPE BIGINT"}}) {
    ASSERT_OK(create(table));
    ASSERT_OK(conn_->Execute(statement));
    ASSERT_OK_PREPEND(CheckValue(table, 2), statement);
  }
  // None once the key is dropped, with no message about the parameter.
  for (const auto& [table, statement] : std::vector<std::pair<std::string, std::string>>{
           {"dc", "ALTER TABLE dc DROP CONSTRAINT dc_pkey"},
           {"dk", "ALTER TABLE dk DROP COLUMN k2"}}) {
    ASSERT_OK(create(table));
    ASSERT_OK(conn_->Execute(statement));
    ASSERT_OK_PREPEND(CheckValue(table, std::nullopt), statement);
  }
  ASSERT_OK(conn_->ExecuteFormat(
      "CREATE TABLE dg (k1 INT, k2 INT GENERATED ALWAYS AS (k1 * 2) STORED, v INT, "
      "PRIMARY KEY (k1 ASC, k2 ASC) WITH ($0 = 2))", kParam));
  ASSERT_OK(conn_->Execute("ALTER TABLE dg DROP COLUMN k1 CASCADE"));
  ASSERT_OK(CheckValue("dg", std::nullopt));
  // A key added without WITH to a table without one: none.
  ASSERT_OK(conn_->Execute("CREATE TABLE ak (k1 INT NOT NULL, v INT)"));
  ASSERT_OK(conn_->Execute("ALTER TABLE ak ADD PRIMARY KEY (k1 ASC)"));
  ASSERT_OK(CheckValue("ak", std::nullopt));
  ASSERT_FALSE(Noticed()) << AsString(notices_);

  // Partitions should keep their own values when the parent gets a primary key.
  ASSERT_OK(conn_->Execute("CREATE TABLE p (k1 INT NOT NULL, k2 INT NOT NULL, v INT) "
                           "PARTITION BY RANGE (k1)"));
  ASSERT_OK(conn_->ExecuteFormat(
      "CREATE TABLE p1 PARTITION OF p (PRIMARY KEY (k1 ASC, k2 ASC) WITH ($0 = 2)) "
      "FOR VALUES FROM (0) TO (10)", kParam));
  ASSERT_OK(conn_->ExecuteFormat(
      "CREATE TABLE p2 PARTITION OF p (PRIMARY KEY (k1 ASC, k2 ASC) WITH ($0 = 1)) "
      "FOR VALUES FROM (10) TO (20)", kParam));
  ASSERT_OK(conn_->Execute("CREATE TABLE p3 PARTITION OF p FOR VALUES FROM (20) TO (30)"));
  ASSERT_OK(CheckValue("p1", 2));
  ASSERT_OK(CheckValue("p2", 1));
  ASSERT_OK(conn_->Execute("ALTER TABLE ONLY p ADD PRIMARY KEY (k1 ASC, k2 ASC)"));
  ASSERT_OK(CheckValue("p1", 2));
  ASSERT_OK(CheckValue("p2", 1));
  auto p3_key = conn_->Execute("ALTER TABLE p3 ADD PRIMARY KEY (k1 ASC, k2 ASC)");
  LOG(INFO) << "Partition without a key after the parent's ONLY key: " << p3_key;
  ASSERT_OK(CheckValue("p3", std::nullopt));

  // The parent's key doesn't have a value, so its rebuild removes the value of the partition.
  ASSERT_OK(conn_->Execute("CREATE TABLE q (k1 INT, k2 INT, v INT, PRIMARY KEY (k1 ASC, k2 ASC)) "
                           "PARTITION BY RANGE (k1)"));
  ASSERT_OK(conn_->ExecuteFormat(
      "CREATE TABLE q1 (k1 INT, k2 INT, v INT, PRIMARY KEY (k1 ASC, k2 ASC) WITH ($0 = 2))",
      kParam));
  ASSERT_OK(conn_->Execute("ALTER TABLE q ATTACH PARTITION q1 FOR VALUES FROM (0) TO (10)"));
  ASSERT_OK(CheckValue("q1", 2));
  ASSERT_OK(conn_->Execute("ALTER TABLE q ALTER COLUMN k2 TYPE BIGINT"));
  ASSERT_OK(CheckValue("q1", std::nullopt));
}

// A rejected statement should not leave anything behind.
TEST_F(PgBloomFilterPrefixCreateTableTest, KeyValueChecked) {
  int n = 0;
  auto range_create = [this, &n](const std::string& value) {
    return conn_->ExecuteFormat(
        "CREATE TABLE r$0 (k1 INT, k2 INT, k3 INT, v INT, "
        "PRIMARY KEY (k1 ASC, k2 ASC, k3 ASC) INCLUDE (v) WITH ($1 = $2))", ++n, kParam, value);
  };
  for (const auto& value : {"3", "'3'"}) {
    ASSERT_OK_PREPEND(range_create(value), value);
  }
  ASSERT_OK(CheckValue(Format("r$0", n - 1), 3));
  ASSERT_OK(CheckValue(Format("r$0", n), 3));
  for (const auto& value : {"0", "'0'", "2.6", "-1", "'abc'", "''", "2147483648", "3.0", "7e0",
                            "'00'", "'010'", "'0x3'", "'+3'", "' 3'", "4", "5"}) {
    ASSERT_OK_PREPEND(
        CheckError(range_create(value), YBPgErrorCode::YB_PG_INVALID_PARAMETER_VALUE, "1 to 3"),
        value);
    ASSERT_OK_PREPEND(CheckNothingLeft(Format("r$0", n)), value);
  }
  auto s = conn_->ExecuteFormat(
      "CREATE TABLE rn (k INT, PRIMARY KEY (k ASC) WITH ($0))", kParam);
  ASSERT_OK(CheckError(s, YBPgErrorCode::YB_PG_INVALID_PARAMETER_VALUE));

  // A hash-sharded key: from the hash columns to the key columns.
  auto hash_create = [this, &n](const std::string& value) {
    return conn_->ExecuteFormat(
        "CREATE TABLE h$0 (k1 INT, k2 INT, k3 INT, v INT, PRIMARY KEY ((k1, k2) HASH, k3) "
        "WITH ($1 = $2))", ++n, kParam, value);
  };
  for (int value : {2, 3}) {
    ASSERT_OK(hash_create(std::to_string(value)));
    ASSERT_OK(CheckValue(Format("h$0", n), value));
    ASSERT_OK(conn_->ExecuteFormat(
        "INSERT INTO h$0 SELECT i, i, i, i FROM generate_series(1, 100) i", n));
    ASSERT_OK(Flush());
    ASSERT_EQ(ASSERT_RESULT(Files(Format("h$0", n))),
              std::vector<std::string>{Expected(Format("DocKeyPrefixFilter.$0", value))});
  }
  for (const auto& value : {"0", "1", "4", "-1"}) {
    ASSERT_OK_PREPEND(
        CheckError(hash_create(value), YBPgErrorCode::YB_PG_INVALID_PARAMETER_VALUE, "2 to 3"),
        value);
    ASSERT_OK(CheckNothingLeft(Format("h$0", n)));
  }
  // A key with only one valid value.
  s = conn_->ExecuteFormat(
      "CREATE TABLE h_one (k1 INT, k2 INT, PRIMARY KEY ((k1, k2) HASH) WITH ($0 = 1))", kParam);
  ASSERT_OK(CheckError(
      s, YBPgErrorCode::YB_PG_INVALID_PARAMETER_VALUE, "The only valid value is 2"));

  // A temporary table: rejected, 0A000, without saying colocated relations.
  s = conn_->ExecuteFormat(
      "CREATE TEMP TABLE tt (k INT, PRIMARY KEY (k ASC) WITH ($0 = 1))", kParam);
  ASSERT_OK(CheckError(s, YBPgErrorCode::YB_PG_FEATURE_NOT_SUPPORTED));
  ASSERT_STR_NOT_CONTAINS(ErrorText(s), "colocated");
  ASSERT_FALSE(ASSERT_RESULT(TableExists("tt")));

  // toast.yb_bloom_filter_prefix_columns is another option: it sets nothing.
  s = conn_->ExecuteFormat(
      "CREATE TABLE toast_t (k INT, PRIMARY KEY (k ASC) WITH (toast.$0 = 1))", kParam);
  LOG(INFO) << "toast option in the key's WITH: " << s;
  if (s.ok()) {
    ASSERT_OK(CheckValue("toast_t", std::nullopt));
  }
  notices_.clear();
  s = conn_->ExecuteFormat(
      "CREATE TABLE toast_u (k INT PRIMARY KEY, v INT) WITH (toast.$0 = 1)", kParam);
  LOG(INFO) << "toast option in the table's WITH: " << s << ", notices: " << AsString(notices_);
  if (ASSERT_RESULT(TableExists("toast_u"))) {
    ASSERT_EQ(ASSERT_RESULT(TabletValues("toast_u")), std::set<std::string>{"none"});
  }
}

// A rejected statement should not leave an implicit tablegroup.
TEST_F(PgBloomFilterPrefixCreateTableTest, ColocatedRejected) {
  ASSERT_OK(conn_->Execute("CREATE DATABASE colo WITH colocation = true"));
  auto colo = ASSERT_RESULT(ConnectToDB("colo"));
  auto tablegroups = [&colo]() {
    return colo.FetchRow<PGUint64>("SELECT COUNT(*) FROM pg_yb_tablegroup");
  };
  ASSERT_EQ(ASSERT_RESULT(tablegroups()), 0);
  auto s = colo.ExecuteFormat(
      "CREATE TABLE c1 (k INT, PRIMARY KEY (k ASC) WITH ($0 = 1))", kParam);
  ASSERT_OK(CheckError(s, YBPgErrorCode::YB_PG_FEATURE_NOT_SUPPORTED, "colocated"));
  ASSERT_EQ(ASSERT_RESULT(tablegroups()), 0);
  s = colo.ExecuteFormat(
      "CREATE TABLE c2 (k INT, PRIMARY KEY (k ASC) WITH ($0 = 1)) WITH (colocation = true)",
      kParam);
  ASSERT_OK(CheckError(s, YBPgErrorCode::YB_PG_FEATURE_NOT_SUPPORTED, "colocated"));
  ASSERT_OK(colo.ExecuteFormat(
      "CREATE TABLE c3 (k1 INT, k2 INT, PRIMARY KEY (k1 ASC, k2 ASC) WITH ($0 = 2)) "
      "WITH (colocation = false)", kParam));
  ASSERT_EQ(ASSERT_RESULT(KeyReloptions(&colo, "c3")), Format("{$0=2}", kParam));

  ASSERT_OK(conn_->Execute("CREATE TABLEGROUP tg"));
  s = conn_->ExecuteFormat(
      "CREATE TABLE g1 (k INT, PRIMARY KEY (k ASC) WITH ($0 = 1)) TABLEGROUP tg", kParam);
  ASSERT_OK(CheckError(s, YBPgErrorCode::YB_PG_FEATURE_NOT_SUPPORTED, "colocated"));
  ASSERT_OK(CheckNothingLeft("g1"));
}

// If the new table is colocated or temporary, LIKE drops the value with a NOTICE. If it is
// partitioned, the statement fails.
TEST_F(PgBloomFilterPrefixCreateTableTest, LikeCopiesKeyValue) {
  ASSERT_OK(conn_->ExecuteFormat(
      "CREATE TABLE src (k1 INT, k2 INT, v INT, PRIMARY KEY (k1 ASC, k2 ASC) WITH ($0 = 2))",
      kParam));
  ASSERT_OK(conn_->ExecuteFormat(
      "CREATE TABLE hsrc (k1 INT, k2 INT, v INT, PRIMARY KEY (k1 HASH, k2 ASC) WITH ($0 = 1))",
      kParam));
  ASSERT_OK(conn_->Execute(
      "CREATE TABLE hsrc0 (k1 INT, k2 INT, v INT, PRIMARY KEY (k1 HASH, k2 ASC))"));
  notices_.clear();
  ASSERT_OK(conn_->Execute("CREATE TABLE l1 (LIKE src INCLUDING ALL)"));
  ASSERT_OK(CheckValue("l1", 2));
  ASSERT_OK(conn_->Execute("CREATE TABLE l2 (LIKE src INCLUDING INDEXES)"));
  ASSERT_OK(CheckValue("l2", 2));
  ASSERT_FALSE(Noticed()) << AsString(notices_);
  ASSERT_OK(conn_->Execute("CREATE TABLE l3 (LIKE src)"));
  ASSERT_OK(CheckValue("l3", std::nullopt));

  for (bool flag : {true, false}) {
    SetFlag(flag);
    const auto suffix = flag ? "on" : "off";
    ASSERT_OK(conn_->Execute("CREATE TABLEGROUP " + Format("tg_$0", suffix)));
    for (const auto& clause : {"INCLUDING INDEXES", "INCLUDING ALL"}) {
      const auto table = Format("lg_$0_$1", suffix, clause[10] == 'I' ? "i" : "a");
      notices_.clear();
      ASSERT_OK(conn_->ExecuteFormat(
          "CREATE TABLE $0 (LIKE src $1) TABLEGROUP tg_$2", table, clause, suffix));
      ASSERT_OK(CheckValue(table, std::nullopt));
      ASSERT_TRUE(Noticed(table)) << AsString(notices_);
      size_t count = 0;
      for (const auto& notice : notices_) {
        count += notice.find(kParam) != std::string::npos;
      }
      ASSERT_EQ(count, 1) << AsString(notices_);
    }
    // Results should be the same as for a key without a value.
    auto with_value = conn_->ExecuteFormat(
        "CREATE TABLE lgh_$0 (LIKE hsrc INCLUDING INDEXES) TABLEGROUP tg_$0", suffix);
    auto without = conn_->ExecuteFormat(
        "CREATE TABLE lgh0_$0 (LIKE hsrc0 INCLUDING INDEXES) TABLEGROUP tg_$0", suffix);
    ASSERT_EQ(with_value.ok(), without.ok()) << with_value << " vs " << without;
    with_value = conn_->ExecuteFormat("CREATE TEMP TABLE ltt_$0 (LIKE src INCLUDING ALL)", suffix);
    ASSERT_OK(conn_->Execute(
        "CREATE TABLE src0_" + std::string(suffix) +
        " (k1 INT, k2 INT, v INT, PRIMARY KEY (k1 ASC, k2 ASC))"));
    without = conn_->ExecuteFormat(
        "CREATE TEMP TABLE ltt0_$0 (LIKE src0_$0 INCLUDING ALL)", suffix);
    LOG(INFO) << "Copy into a temporary table, flag " << suffix << ": " << with_value
              << " vs without a value: " << without;
    ASSERT_EQ(with_value.ok(), without.ok()) << with_value << " vs " << without;
  }
  SetFlag(true);

  ASSERT_OK(conn_->Execute("CREATE DATABASE colo2 WITH colocation = true"));
  auto colo = ASSERT_RESULT(ConnectToDB("colo2"));
  ASSERT_OK(colo.ExecuteFormat(
      "CREATE TABLE src (k1 INT, k2 INT, v INT, PRIMARY KEY (k1 ASC, k2 ASC) WITH ($0 = 2)) "
      "WITH (colocation = false)", kParam));
  std::vector<std::string> colo_notices;
  colo.SetNoticeProcessor(
      [](void* arg, const char* message) {
        static_cast<std::vector<std::string>*>(arg)->push_back(message);
      },
      &colo_notices);
  ASSERT_OK(colo.Execute("CREATE TABLE lc (LIKE src INCLUDING ALL)"));
  ASSERT_EQ(ASSERT_RESULT(KeyReloptions(&colo, "lc")), "none");
  ASSERT_EQ(colo_notices.size(), 1) << AsString(colo_notices);
  ASSERT_STR_CONTAINS(colo_notices.front(), kParam);
  ASSERT_STR_CONTAINS(colo_notices.front(), "lc");

  auto s = conn_->Execute("CREATE TABLE lp (LIKE src INCLUDING INDEXES) PARTITION BY RANGE (k1)");
  ASSERT_OK(CheckError(s, YBPgErrorCode::YB_PG_FEATURE_NOT_SUPPORTED));
}

TEST_F(PgBloomFilterPrefixCreateTableTest, KeyTextForRebuild) {
  ASSERT_OK(conn_->ExecuteFormat(
      "CREATE TABLE kv (k1 INT, k2 INT, v INT, PRIMARY KEY (k1 ASC, k2 ASC) WITH ($0 = 2))",
      kParam));
  ASSERT_OK(conn_->Execute(
      "CREATE TABLE kn (k1 INT, k2 INT, v INT, PRIMARY KEY (k1 ASC, k2 ASC))"));
  const auto before = ASSERT_RESULT(conn_->FetchRow<std::string>(
      "SELECT pg_get_constraintdef(oid) FROM pg_constraint WHERE conname = 'kn_pkey'"));
  for (const auto& table : {"kv", "kn"}) {
    ASSERT_OK(conn_->ExecuteFormat("ALTER TABLE $0 ALTER COLUMN k1 TYPE BIGINT", table));
  }
  ASSERT_OK(CheckValue("kv", 2));
  ASSERT_OK(CheckValue("kn", std::nullopt));
  // The text should not change for a table without the parameter.
  ASSERT_EQ(ASSERT_RESULT(conn_->FetchRow<std::string>(
                "SELECT pg_get_constraintdef(oid) FROM pg_constraint WHERE conname = 'kn_pkey'")),
            before);
  ASSERT_STR_NOT_CONTAINS(before, "WITH");
}

// An upgrade should not fail because of a value that the new version rejects. We start postgres
// with -b, same as master does during a YSQL major version upgrade.
class PgBloomFilterPrefixBinaryUpgradeTest : public PgBloomFilterPrefixCreateTableTest {
 protected:
  size_t NumTabletServers() override { return 2; }

  void DoTearDown() override {
    if (upgrade_postgres_) {
      upgrade_postgres_->Shutdown();
    }
    PgBloomFilterPrefixCreateTableTest::DoTearDown();
  }

  Result<PGConn> StartBinaryUpgradePostgres() {
    auto* ts = cluster_->mini_tablet_server(1);
    auto port = ts->server()->pgsql_proxy_bind_address().port();
    auto conf = VERIFY_RESULT(PgProcessConf::CreateValidateAndRunInitDb(
        AsString(Endpoint(ts->bound_rpc_addr().address(), port)),
        ts->options()->fs_opts.data_paths.front() + "/pg_upgrade_data"));
    conf.master_addresses = ts->options()->master_addresses_flag;
    conf.force_disable_log_file = true;
    conf.run_in_binary_upgrade = true;
    // A PgWrapper, not a second PgSupervisor, whose flag callbacks would clash with the first's.
    upgrade_postgres_ = std::make_shared<PgWrapper>(conf);
    RETURN_NOT_OK(upgrade_postgres_->PreflightCheck());
    upgrade_postgres_->PrepareSharedMemoryNegotiation(ts->server());
    RETURN_NOT_OK(upgrade_postgres_->Start());
    return PGConnBuilder({
        .host = conf.listen_addresses,
        .port = conf.pg_port,
        .dbname = "yugabyte",
        .user = "yugabyte",
        .connect_timeout = 60,
    }).Connect();
  }

  // Sets the OIDs a CREATE TABLE of a table with a primary key needs in binary-upgrade mode.
  static Status SetNextOids(PGConn* conn, int base) {
    for (const auto& [function, offset] : std::vector<std::pair<std::string, int>>{
            {"binary_upgrade_set_next_pg_type_oid", 0},
            {"binary_upgrade_set_next_array_pg_type_oid", 1},
            {"binary_upgrade_set_next_heap_pg_class_oid", 2},
            {"binary_upgrade_set_next_heap_relfilenode", 2},
            {"binary_upgrade_set_next_index_pg_class_oid", 3},
            {"binary_upgrade_set_next_index_relfilenode", 3}}) {
      RETURN_NOT_OK(conn->FetchFormat("SELECT pg_catalog.$0('$1'::pg_catalog.oid)", function,
                                      base + offset));
    }
    return Status::OK();
  }

  std::shared_ptr<PgWrapper> upgrade_postgres_;
};

TEST_F(PgBloomFilterPrefixBinaryUpgradeTest, NewTableValueKeptUnchecked) {
  auto conn = ASSERT_RESULT(StartBinaryUpgradePostgres());
  std::vector<std::string> warnings;
  conn.SetNoticeProcessor(
      [](void* arg, const char* message) {
        static_cast<std::vector<std::string>*>(arg)->push_back(message);
      },
      &warnings);
  ASSERT_OK(SetNextOids(&conn, 50000));
  ASSERT_OK(conn.ExecuteFormat(
      "CREATE TABLE above (k1 INT, k2 INT, v INT, PRIMARY KEY (k1 ASC, k2 ASC) WITH ($0 = 5))",
      kParam));
  ASSERT_OK(SetNextOids(&conn, 50010));
  ASSERT_OK(conn.ExecuteFormat(
      "CREATE TABLE text_v (k1 INT, k2 INT, v INT, PRIMARY KEY (k1 ASC, k2 ASC) "
      "WITH ($0 = 'abc'))", kParam));
  bool warned = false;
  for (const auto& warning : warnings) {
    warned = warned || (warning.find("WARNING") != std::string::npos &&
                        warning.find("text_v") != std::string::npos);
  }
  ASSERT_TRUE(warned) << AsString(warnings);
  ASSERT_EQ(ASSERT_RESULT(TabletValues("above")), std::set<std::string>{"5"});
  ASSERT_EQ(ASSERT_RESULT(TabletValues("text_v")), std::set<std::string>{"none"});
  for (const auto& table : {"above", "text_v"}) {
    ASSERT_OK(WriteKeyRows(table));
    for (const auto& file : ASSERT_RESULT(Files(table))) {
      ASSERT_EQ(file, Expected("DocKeyV3Filter")) << table;
    }
  }
}

// ------------------------------------------------------------------------------------------------
// The statement check.
// ------------------------------------------------------------------------------------------------

namespace {

// kFr13 - the feature is disabled.
// kS9 - this statement can't have the parameter.
// kPg - an error from another check, same as without this feature.
// kLater - the statement check doesn't reject the statement.
enum class Outcome { kOk, kFr13, kS9, kPg, kLater };

struct StatementCase {
  std::string statement;
  Outcome off;
  Outcome on;
  // For kPg: a substring of the error.
  std::string pg_error = "";
  // Run after the statement whatever it gave, for a statement that may create something.
  std::string cleanup = "";
};

std::string OutcomeName(Outcome outcome) {
  switch (outcome) {
    case Outcome::kOk: return "success";
    case Outcome::kFr13: return "the disabled feature's error";
    case Outcome::kS9: return "the unsupported form's error";
    case Outcome::kPg: return "an error from another check";
    case Outcome::kLater: return "neither of the statement check's errors";
  }
  return "?";
}

bool NamesSettingOrFlag(const std::string& text) {
  return text.find(kSetting) != std::string::npos || text.find(kFlag) != std::string::npos;
}

// The error should have the flag name, so users know how to enable the feature.
bool IsFr13Error(const Status& s) {
  return !s.ok() && PgsqlError(s) == YBPgErrorCode::YB_PG_FEATURE_NOT_SUPPORTED &&
         ErrorText(s).find(kParam) != std::string::npos &&
         ErrorText(s).find("disabled") != std::string::npos &&
         ErrorText(s).find(kFlag) != std::string::npos;
}

// The error should not mention the flag, because turning it on doesn't help.
bool IsS9Error(const Status& s) {
  return !s.ok() && PgsqlError(s) == YBPgErrorCode::YB_PG_FEATURE_NOT_SUPPORTED &&
         ErrorText(s).find(kParam) != std::string::npos &&
         ErrorText(s).find("disabled") == std::string::npos && !NamesSettingOrFlag(ErrorText(s));
}

Status CheckOutcome(const Status& s, Outcome expected, const std::string& pg_error,
                    const std::string& what) {
  bool matches = false;
  switch (expected) {
    case Outcome::kOk:
      matches = s.ok();
      break;
    case Outcome::kFr13:
      matches = IsFr13Error(s);
      break;
    case Outcome::kS9:
      matches = IsS9Error(s);
      break;
    case Outcome::kPg:
      matches = !s.ok() && !IsFr13Error(s) && !IsS9Error(s) &&
                ErrorText(s).find(pg_error) != std::string::npos;
      break;
    case Outcome::kLater:
      matches = !IsFr13Error(s) && !IsS9Error(s) && (s.ok() || !NamesSettingOrFlag(ErrorText(s)));
      break;
  }
  SCHECK(matches, IllegalState,
         Format("$0: expected $1$2, got $3", what, OutcomeName(expected),
                expected == Outcome::kPg ? " (" + pg_error + ")" : "", s));
  return Status::OK();
}

} // namespace

class PgBloomFilterPrefixStatementTest : public PgBloomFilterPrefixCreateTableTest {
 protected:
  // We use this to check that a rejected statement doesn't change anything.
  Result<std::string> State(PGConn* conn = nullptr, const std::string& db = "yugabyte") {
    conn = conn ? conn : conn_.get();
    auto pg = VERIFY_RESULT(conn->FetchRow<std::string>(
        "SELECT COALESCE(string_agg(c.relname || ' ' || c.relkind::text || ' ' || "
        "COALESCE(c.reloptions::text, '-') || ' ' || COALESCE((SELECT string_agg(attname, ',' "
        "ORDER BY attnum) FROM pg_attribute WHERE attrelid = c.oid AND attnum > 0 AND NOT "
        "attisdropped), ''), E'\n' ORDER BY c.relname), '') FROM pg_class c "
        "WHERE c.relnamespace = 'public'::regnamespace"));
    auto invalid = VERIFY_RESULT(conn->FetchRow<int64_t>(
        "SELECT count(*) FROM pg_index WHERE NOT indisvalid"));
    auto tablegroups = VERIFY_RESULT(conn->FetchRow<int64_t>(
        "SELECT count(*) FROM pg_yb_tablegroup"));
    std::vector<std::string> docdb;
    auto tables = VERIFY_RESULT(client_->ListTables("" /* filter */, db));
    for (const auto& table : tables.tables()) {
      if (table.relation_type() == master::SYSTEM_TABLE_RELATION || table.hidden() ||
          table.state() != master::SysTablesEntryPB::RUNNING) {
        continue;
      }
      auto info = VERIFY_RESULT(client_->GetYBTableInfoById(table.id(), false));
      const auto& value = info.schema.table_properties().bloom_filter_prefix_columns();
      docdb.push_back(Format("$0 v$1 $2", table.name(), info.schema.version(),
                             value ? std::to_string(*value) : "-"));
    }
    std::sort(docdb.begin(), docdb.end());
    return Format("$0\ninvalid indexes: $1\ntablegroups: $2\n$3", pg, invalid, tablegroups,
                  JoinStrings(docdb, "\n"));
  }

  void RunCases(const std::vector<StatementCase>& cases, PGConn* conn = nullptr,
                const std::string& db = "yugabyte") {
    conn = conn ? conn : conn_.get();
    std::vector<std::string> mismatches;
    for (bool on : {false, true}) {
      ASSERT_OK(SetSetting(on, conn));
      for (const auto& c : cases) {
        auto expected = on ? c.on : c.off;
        auto what = Format("$0, setting $1", c.statement, on ? "on" : "off");
        auto before = ASSERT_RESULT(State(conn, db));
        // A statement that returns rows (EXPLAIN, SELECT) needs Fetch.
        auto s = c.statement.starts_with("EXPLAIN") || c.statement.starts_with("SELECT")
            ? ResultToStatus(conn->Fetch(c.statement)) : conn->Execute(c.statement);
        auto check = CheckOutcome(s, expected, c.pg_error, what);
        if (!check.ok()) {
          mismatches.push_back(check.ToString());
        }
        if (!s.ok() && (expected == Outcome::kFr13 || expected == Outcome::kS9)) {
          auto after = ASSERT_RESULT(State(conn, db));
          if (after != before) {
            mismatches.push_back(Format("$0: state changed from\n$1\nto\n$2", what, before,
                                        after));
          }
        }
        if (!c.cleanup.empty()) {
          ASSERT_OK_PREPEND(conn->Execute(c.cleanup), what);
        }
      }
    }
    ASSERT_TRUE(mismatches.empty()) << JoinStrings(mismatches, "\n");
  }

  // The objects the cases name.
  Status CreateObjects() {
    for (const auto& statement : std::vector<std::string>{
        Format("CREATE TABLE tv (k INT, v INT, PRIMARY KEY (k ASC) WITH ($0 = 1))", kParam),
        "CREATE TABLE tn (k INT, v INT, PRIMARY KEY (k ASC))",
        "CREATE TABLE tnk (a INT, b INT)",
        "CREATE INDEX tn_v ON tn (v)",
        "CREATE MATERIALIZED VIEW mv AS SELECT * FROM tn",
        "CREATE VIEW vw AS SELECT * FROM tn",
        "CREATE SEQUENCE sq",
        "CREATE TABLE pt (k INT, v INT, PRIMARY KEY (k ASC)) PARTITION BY RANGE (k)",
        "CREATE TABLE ptn (k INT, v INT) PARTITION BY RANGE (k)",
        "CREATE INDEX pt_v ON pt (v)",
        "CREATE FOREIGN DATA WRAPPER fdw",
        "CREATE SERVER srv FOREIGN DATA WRAPPER fdw",
        "CREATE FOREIGN TABLE ft (a INT) SERVER srv",
        "CREATE TYPE ct AS (a INT)",
        Format("CREATE FUNCTION sql_key() RETURNS void LANGUAGE sql AS "
               "$$$$ CREATE TABLE fn_k (k INT, PRIMARY KEY (k ASC) WITH ($0 = 1)) $$$$", kParam),
        Format("CREATE FUNCTION sql_own() RETURNS void LANGUAGE sql AS "
               "$$$$ CREATE TABLE fn_o (k INT PRIMARY KEY) WITH ($0 = 1) $$$$", kParam),
    }) {
      RETURN_NOT_OK(conn_->Execute(statement));
    }
    return Status::OK();
  }
};

// Has a case for each rule in gram.y that takes storage options (OptWith, opt_reloptions,
// opt_definition, reloptions), except for subscriptions, because they need a publisher.
TEST_F(PgBloomFilterPrefixStatementTest, StatementCheck) {
  ASSERT_OK(CreateObjects());
  const std::string P = kParam;
  using O = Outcome;
  std::vector<StatementCase> cases = {
      // CreateStmt's own WITH (OptWith), a partitioned parent's and a partition's included.
      {Format("CREATE TABLE c1 (k INT PRIMARY KEY) WITH ($0 = 1)", P), O::kFr13, O::kS9, "",
       "DROP TABLE IF EXISTS c1"},
      {Format("CREATE TABLE c1 (k INT PRIMARY KEY) WITH ($0 = 'abc')", P), O::kFr13, O::kS9, "",
       "DROP TABLE IF EXISTS c1"},
      {Format("CREATE TABLE c1 (k INT) WITH ($0 = 1)", P), O::kFr13, O::kS9, "",
       "DROP TABLE IF EXISTS c1"},
      {Format("CREATE TABLE IF NOT EXISTS c1 (k INT PRIMARY KEY) WITH ($0 = 1)", P), O::kFr13,
       O::kS9, "", "DROP TABLE IF EXISTS c1"},
      {Format("CREATE TABLE c2 (k INT, PRIMARY KEY (k ASC)) PARTITION BY RANGE (k) WITH ($0 = 1)",
              P), O::kFr13, O::kS9, "", "DROP TABLE IF EXISTS c2"},
      {Format("CREATE TABLE c3 PARTITION OF pt FOR VALUES FROM (0) TO (10) WITH ($0 = 1)", P),
       O::kFr13, O::kS9, "", "DROP TABLE IF EXISTS c3"},
      // The only form that we allow.
      {Format("CREATE TABLE c7 (k INT PRIMARY KEY WITH ($0 = 1))", P), O::kFr13, O::kOk, "",
       "DROP TABLE IF EXISTS c7"},
      {Format("CREATE TABLE c7 (k INT, PRIMARY KEY (k ASC) WITH ($0 = 1))", P), O::kFr13, O::kOk,
       "", "DROP TABLE IF EXISTS c7"},
      {Format("CREATE TABLE c3 PARTITION OF ptn (PRIMARY KEY (k ASC) WITH ($0 = 1)) "
              "FOR VALUES FROM (0) TO (10)", P), O::kFr13, O::kOk, "", "DROP TABLE IF EXISTS c3"},
      {Format("CREATE TABLE c4 OF ct (PRIMARY KEY (a) WITH ($0 = 1))", P), O::kFr13, O::kOk, "",
       "DROP TABLE IF EXISTS c4"},
      // A partitioned parent's key, not supported yet.
      {Format("CREATE TABLE c2 (k INT, PRIMARY KEY (k ASC) WITH ($0 = 1)) PARTITION BY RANGE (k)",
              P), O::kFr13, O::kS9, "", "DROP TABLE IF EXISTS c2"},
      // create_as_target (OptWith) and create_mv_target (opt_reloptions).
      {Format("CREATE TABLE c5 WITH ($0 = 1) AS SELECT * FROM tn", P), O::kFr13, O::kS9, "",
       "DROP TABLE IF EXISTS c5"},
      {Format("CREATE MATERIALIZED VIEW c6 WITH ($0 = 1) AS SELECT * FROM tn", P), O::kFr13,
       O::kS9, "", "DROP MATERIALIZED VIEW IF EXISTS c6"},
      // The ALTER TABLE forms that add a key, not supported yet.
      {Format("ALTER TABLE tnk ADD COLUMN c INT PRIMARY KEY WITH ($0 = 1)", P), O::kFr13, O::kS9,
       "", "ALTER TABLE tnk DROP COLUMN IF EXISTS c"},
      {Format("ALTER TABLE tnk ADD CONSTRAINT tnk_pk PRIMARY KEY (a) WITH ($0 = 1)", P), O::kFr13,
       O::kS9, "", "ALTER TABLE tnk DROP CONSTRAINT IF EXISTS tnk_pk"},
      // PostgreSQL rejects any primary key on a foreign table.
      {Format("CREATE FOREIGN TABLE c8 (a INT PRIMARY KEY WITH ($0 = 1)) SERVER srv", P), O::kPg,
       O::kPg, "", "DROP FOREIGN TABLE IF EXISTS c8"},
      // UNIQUE (opt_definition) and IndexStmt (opt_reloptions), not supported yet.
      {Format("CREATE TABLE c9 (k INT UNIQUE WITH ($0 = 1))", P), O::kFr13, O::kS9, "",
       "DROP TABLE IF EXISTS c9"},
      {Format("CREATE TABLE c9 (k INT, UNIQUE (k) WITH ($0 = 1))", P), O::kFr13, O::kS9, "",
       "DROP TABLE IF EXISTS c9"},
      {Format("ALTER TABLE tn ADD CONSTRAINT c9 UNIQUE (v) WITH ($0 = 1)", P), O::kFr13, O::kS9,
       "", "ALTER TABLE tn DROP CONSTRAINT IF EXISTS c9"},
      {Format("CREATE INDEX c10 ON tn (v) WITH ($0 = 1)", P), O::kFr13, O::kS9, "",
       "DROP INDEX IF EXISTS c10"},
      {Format("CREATE INDEX CONCURRENTLY c10 ON tn (v) WITH ($0 = 1)", P), O::kFr13, O::kS9, "",
       "DROP INDEX IF EXISTS c10"},
      {Format("CREATE INDEX IF NOT EXISTS c10 ON tn (v) WITH ($0 = 1)", P), O::kFr13, O::kS9, "",
       "DROP INDEX IF EXISTS c10"},
      // EXCLUDE (opt_definition): rejected in the grammar either way.
      {Format("CREATE TABLE c11 (k INT, EXCLUDE USING lsm (k WITH =) WITH ($0 = 1))", P), O::kPg,
       O::kPg, "EXCLUDE constraint not supported yet"},
      // A temporal key (opt_without_overlaps) on a YB table: YSQL's error.
      {Format("CREATE TABLE c21 (k INT, r INT4RANGE, PRIMARY KEY (k, r WITHOUT OVERLAPS) "
              "WITH ($0 = 1))", P), O::kFr13, O::kLater, "", "DROP TABLE IF EXISTS c21"},
      // alter_table_cmd SET and RESET (reloptions), judged after the relation's lookup.
      {Format("ALTER TABLE tv SET ($0 = 1)", P), O::kFr13, O::kS9},
      {Format("ALTER TABLE tv RESET ($0)", P), O::kFr13, O::kS9},
      {Format("ALTER TABLE tn SET ($0 = 1)", P), O::kFr13, O::kS9},
      {Format("ALTER TABLE tn RESET ($0)", P), O::kFr13, O::kS9},
      {Format("ALTER TABLE tn SET ($0)", P), O::kFr13, O::kS9},
      {Format("ALTER TABLE pt SET ($0 = 1)", P), O::kFr13, O::kS9},
      {Format("ALTER INDEX tv_pkey SET ($0 = 2)", P), O::kFr13, O::kS9},
      {Format("ALTER INDEX tv_pkey RESET ($0)", P), O::kFr13, O::kS9},
      {Format("ALTER INDEX tn_pkey SET ($0 = 1)", P), O::kFr13, O::kS9},
      {Format("ALTER INDEX tn_v SET ($0 = 1)", P), O::kFr13, O::kS9},
      {Format("ALTER INDEX tn_v RESET ($0)", P), O::kFr13, O::kS9},
      {Format("ALTER MATERIALIZED VIEW mv SET ($0 = 1)", P), O::kFr13, O::kS9},
      {Format("ALTER MATERIALIZED VIEW mv RESET ($0)", P), O::kFr13, O::kS9},
      // A command of an ALTER TABLE before the SET doesn't reach DocDB.
      {Format("ALTER TABLE tn ADD COLUMN c INT, SET ($0 = 1)", P), O::kFr13, O::kS9, "",
       "ALTER TABLE tn DROP COLUMN IF EXISTS c"},
      // A RESET on a view would otherwise succeed.
      {Format("ALTER VIEW vw RESET ($0)", P), O::kFr13, O::kS9},
      {Format("ALTER TABLE vw RESET ($0)", P), O::kFr13, O::kS9},
      // A relation that doesn't exist: PostgreSQL's error, or its notice with IF EXISTS.
      {Format("ALTER TABLE nx SET ($0 = 1)", P), O::kPg, O::kPg, "does not exist"},
      {Format("ALTER TABLE nx RESET ($0)", P), O::kPg, O::kPg, "does not exist"},
      {Format("ALTER TABLE IF EXISTS nx SET ($0 = 1)", P), O::kOk, O::kOk},
      {Format("ALTER TABLE IF EXISTS nx RESET ($0)", P), O::kOk, O::kOk},
      // Forms PostgreSQL rejects for every storage parameter keep its error.
      {Format("CREATE VIEW c12 WITH ($0 = 1) AS SELECT 1", P), O::kPg, O::kPg,
       "unrecognized parameter", "DROP VIEW IF EXISTS c12"},
      {Format("ALTER VIEW vw SET ($0 = 1)", P), O::kPg, O::kPg, "unrecognized parameter"},
      {Format("ALTER TABLE sq SET ($0 = 1)", P), O::kPg, O::kPg, "sq"},
      {Format("ALTER TABLE ft SET ($0 = 1)", P), O::kPg, O::kPg, "ft"},
      {Format("ALTER INDEX pt_v SET ($0 = 1)", P), O::kPg, O::kPg, "pt_v"},
      {Format("ALTER TABLE ct SET ($0 = 1)", P), O::kPg, O::kPg, "composite type"},
      {Format("ALTER INDEX tn SET ($0 = 1)", P), O::kPg, O::kPg, "tn"},
      {Format("ALTER MATERIALIZED VIEW tn SET ($0 = 1)", P), O::kPg, O::kPg, "tn"},
      {Format("ALTER VIEW tn SET ($0 = 1)", P), O::kPg, O::kPg, "tn"},
      // Options outside pg_class.reloptions.
      {Format("CREATE TABLE c13 (k INT PRIMARY KEY) WITH (toast.$0 = 1)", P), O::kLater,
       O::kLater, "", "DROP TABLE IF EXISTS c13"},
      {Format("ALTER TABLE tn ALTER COLUMN v SET ($0 = 1)", P), O::kPg, O::kPg, ""},
      {Format("ALTER TABLE tn ALTER COLUMN v RESET ($0)", P), O::kPg, O::kPg, ""},
      {Format("CREATE TABLESPACE c14 WITH ($0 = 1)", P), O::kLater, O::kLater, "",
       "DROP TABLESPACE IF EXISTS c14"},
      {Format("ALTER TABLESPACE pg_default SET ($0 = 1)", P), O::kLater, O::kLater, "",
       Format("ALTER TABLESPACE pg_default RESET ($0)", P)},
      {Format("CREATE TABLEGROUP c15 WITH ($0 = 1)", P), O::kLater, O::kLater, "",
       "DROP TABLEGROUP IF EXISTS c15"},
      {Format("CREATE INDEX c16 ON tn (v int4_ops ($0 = 1))", P), O::kLater, O::kLater, "",
       "DROP INDEX IF EXISTS c16"},
      {Format("CREATE PUBLICATION c17 FOR TABLE tn WITH ($0 = 1)", P), O::kPg, O::kPg,
       "unrecognized", "DROP PUBLICATION IF EXISTS c17"},
      // See StatementCheckSchemaElements for CREATE SCHEMA with elements.
      {Format("CREATE SCHEMA c18 CREATE TABLE c18t (k INT PRIMARY KEY) WITH ($0 = 1)", P),
       O::kPg, O::kPg, "CREATE SCHEMA with elements not supported yet",
       "DROP SCHEMA IF EXISTS c18 CASCADE"},
      {Format("EXPLAIN CREATE TABLE c19 WITH ($0 = 1) AS SELECT * FROM tn", P), O::kFr13, O::kS9},
      {Format("EXPLAIN ANALYZE CREATE TABLE c19 WITH ($0 = 1) AS SELECT * FROM tn", P), O::kFr13,
       O::kS9, "", "DROP TABLE IF EXISTS c19"},
      {Format("DO $$$$ BEGIN EXECUTE 'CREATE TABLE c20 (k INT PRIMARY KEY) WITH ($0 = 1)'; "
              "END $$$$", P), O::kFr13, O::kS9, "", "DROP TABLE IF EXISTS c20"},
      {Format("DO $$$$ BEGIN EXECUTE 'CREATE TABLE c20 (k INT, PRIMARY KEY (k ASC) WITH ($0 = 1))'"
              "; END $$$$", P), O::kFr13, O::kOk, "", "DROP TABLE IF EXISTS c20"},
      // A SQL function's statements come with the context PROCESS_UTILITY_QUERY.
      {"SELECT sql_own()", O::kFr13, O::kS9, "", "DROP TABLE IF EXISTS fn_o"},
      {"SELECT sql_key()", O::kFr13, O::kOk, "", "DROP TABLE IF EXISTS fn_k"},
  };
  ASSERT_NO_FATALS(RunCases(cases));
}

// The grammar only accepts CREATE SCHEMA with elements if ysql_suppress_unsupported_error is on.
class PgBloomFilterPrefixSchemaElementsTest : public PgBloomFilterPrefixStatementTest {
 protected:
  // PostgreSQL reads the flag from its environment, which it inherits from this process.
  void BeforePgProcessStart() override {
    setenv("FLAGS_ysql_suppress_unsupported_error", "true", /* overwrite= */ 1);
  }

  void DoTearDown() override {
    PgBloomFilterPrefixStatementTest::DoTearDown();
    unsetenv("FLAGS_ysql_suppress_unsupported_error");
  }
};

TEST_F(PgBloomFilterPrefixSchemaElementsTest, StatementCheckSchemaElements) {
  const std::string P = kParam;
  ASSERT_NO_FATALS(RunCases({
      {Format("CREATE SCHEMA c18 CREATE TABLE c18t (k INT PRIMARY KEY) WITH ($0 = 1)", P),
       Outcome::kFr13, Outcome::kS9, "", "DROP SCHEMA IF EXISTS c18 CASCADE"},
  }));
}

// The error about the disabled feature should come before other errors.
TEST_F(PgBloomFilterPrefixStatementTest, SettingOffComesFirst) {
  ASSERT_OK(conn_->Execute("CREATE DATABASE cdb WITH colocation = true"));
  auto conn = ASSERT_RESULT(ConnectToDB("cdb"));
  ASSERT_OK(SetSetting(false, &conn));
  auto before = ASSERT_RESULT(State(&conn, "cdb"));
  auto s = conn.ExecuteFormat("CREATE TABLE c (k INT, PRIMARY KEY (k ASC) WITH ($0 = 1))", kParam);
  ASSERT_OK(CheckOutcome(s, Outcome::kFr13, "", "colocated CREATE TABLE"));
  ASSERT_EQ(ASSERT_RESULT(State(&conn, "cdb")), before);
  ASSERT_OK(SetSetting(false));
  s = conn_->ExecuteFormat("CREATE TABLE c (k INT, PRIMARY KEY (k ASC) WITH ($0 = 'abc'))",
                           kParam);
  ASSERT_OK(CheckOutcome(s, Outcome::kFr13, "", "invalid value with the setting off"));
  // A backup restore's session is not a binary upgrade.
  ASSERT_OK(conn_->Execute("SET yb_binary_restore = true"));
  s = conn_->ExecuteFormat("CREATE TABLE c (k INT, PRIMARY KEY (k ASC) WITH ($0 = 1))", kParam);
  ASSERT_OK(CheckOutcome(s, Outcome::kFr13, "", "yb_binary_restore"));
}

// Existing tables should not lose the value when the setting is off.
TEST_F(PgBloomFilterPrefixStatementTest, SettingOffKeepsValue) {
  ASSERT_OK(conn_->ExecuteFormat(
      "CREATE TABLE tv (k1 INT, k2 INT, v INT, PRIMARY KEY (k1 ASC, k2 ASC) WITH ($0 = 1))",
      kParam));
  ASSERT_OK(conn_->Execute("INSERT INTO tv VALUES (1, 1, 1)"));
  ASSERT_OK(SetSetting(false));
  for (const auto* statement : {
      "ALTER TABLE tv ADD COLUMN w FLOAT DEFAULT random()",
      "TRUNCATE tv",
      "ALTER TABLE tv ALTER COLUMN v TYPE BIGINT",
      "ALTER TABLE tv ALTER COLUMN k2 TYPE BIGINT",
      "ALTER TABLE tv SET (yb_auto_analyze_threshold = 100)",
      "ALTER TABLE tv RESET (yb_auto_analyze_threshold)",
  }) {
    ASSERT_OK(conn_->Execute(statement));
    ASSERT_OK_PREPEND(CheckValue("tv", 1), statement);
  }
  ASSERT_OK(conn_->Execute("CREATE TABLE tl (LIKE tv INCLUDING INDEXES)"));
  ASSERT_OK(CheckValue("tl", 1));

  const auto create =
      Format("CREATE TABLE r$0 (k INT, PRIMARY KEY (k ASC) WITH ($1 = 1))", "$0", kParam);
  ASSERT_OK(CheckOutcome(conn_->ExecuteFormat(create, 1), Outcome::kFr13, "", "off"));
  ASSERT_OK(SetSetting(true));
  ASSERT_OK(conn_->ExecuteFormat(create, 2));
  ASSERT_OK(SetSetting(false));
  ASSERT_OK(CheckOutcome(conn_->ExecuteFormat(create, 3), Outcome::kFr13, "", "off again"));
  ASSERT_OK(SetSetting(true));
  ASSERT_OK(conn_->ExecuteFormat(create, 4));
}

// A binary upgrade replays the old catalog, so it should keep the value even if the setting is off.
TEST_F(PgBloomFilterPrefixBinaryUpgradeTest, SettingOffSkipsOnlyFr13Error) {
  ASSERT_OK(SetSetting(false));
  auto conn = ASSERT_RESULT(StartBinaryUpgradePostgres());
  ASSERT_OK(WaitFor(
      [&conn]() -> Result<bool> {
        return VERIFY_RESULT(conn.FetchRow<std::string>(Format("SHOW $0", kSetting))) == "off";
      },
      30s * kTimeMultiplier, "setting off in the binary-upgrade postgres"));
  ASSERT_OK(SetNextOids(&conn, 50000));
  ASSERT_OK(conn.ExecuteFormat(
      "CREATE TABLE bu (k1 INT, k2 INT, v INT, PRIMARY KEY (k1 ASC, k2 ASC) WITH ($0 = 2))",
      kParam));
  ASSERT_EQ(ASSERT_RESULT(KeyReloptions(&conn, "bu")), Format("{$0=2}", kParam));
  auto s = conn.ExecuteFormat("ALTER INDEX bu_pkey SET ($0 = 1)", kParam);
  ASSERT_OK(CheckOutcome(s, Outcome::kS9, "", "SET in binary-upgrade mode"));
}

// ------------------------------------------------------------------------------------------------
// No wrong results, end to end, on a three-tserver mini cluster.
// ------------------------------------------------------------------------------------------------

namespace {

// A 9-column key: the first column has 6 values, and the last two are DESC.
std::string RangeRow(int i) {
  return Format("($0, $1, $2, $3, $4, $5, $6, $7, $8, $6)",
                i % 6, i / 6 % 7, i / 42 % 5, i % 11, i % 13, i % 3, i, i % 17, i % 19);
}

// A row of the table with two hash columns.
std::string HashRow(int i) {
  return Format("($0, $1, $2, $3, $4, $3)", i % 6, i % 7, i % 10, i, i % 5);
}

std::string RangeKeyEqualities(int i, int num_columns, std::optional<int> k7 = std::nullopt) {
  const int values[] = {i % 6, i / 6 % 7, i / 42 % 5, i % 11, i % 13, i % 3, k7.value_or(i),
                        i % 17, i % 19};
  std::vector<std::string> equalities;
  for (int c = 0; c != num_columns; ++c) {
    equalities.push_back(Format("k$0 = $1", c + 1, values[c]));
  }
  return JoinStrings(equalities, " AND ");
}

// The equalities that fix every key column of the hash-sharded table's row i.
std::string HashKeyEqualities(int i) {
  return Format("k1 = $0 AND k2 = $1 AND k3 = $2 AND k4 = $3 AND k5 = $4",
                i % 6, i % 7, i % 10, i, i % 5);
}

std::string Rows(int first, int count, std::string (*row)(int)) {
  std::vector<std::string> rows;
  for (int i = first; i != first + count; ++i) {
    rows.push_back(row(i));
  }
  return JoinStrings(rows, ", ");
}

constexpr int kRowsPerBatch = 600;

} // namespace

class PgBloomFilterPrefixCorrectnessTest : public PgTabletSplitTestBase {
 protected:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_yb_enable_prefix_columns_bloom_filter) = true;
    // Automatic compactions would change the mix of bloom filters.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_level0_file_num_compaction_trigger) = -1;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_skip_post_split_compaction) = true;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_automatic_tablet_splitting) = false;
    PgTabletSplitTestBase::SetUp();
  }

  size_t NumTabletServers() override { return 3; }

  void SetFlag(bool value) {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_yb_enable_prefix_columns_bloom_filter) = value;
  }

  // With flag_by_tserver, replicas of a tablet have different bloom filters.
  Status Flush(const std::vector<bool>& flag_by_tserver = {}) {
    RETURN_NOT_OK(WaitForAllIntentsApplied(cluster_.get(), 30s * kTimeMultiplier));
    if (flag_by_tserver.empty()) {
      return cluster_->FlushTablets();
    }
    const bool flag = FLAGS_ysql_yb_enable_prefix_columns_bloom_filter;
    for (size_t i = 0; i != cluster_->num_tablet_servers(); ++i) {
      SetFlag(flag_by_tserver[i]);
      RETURN_NOT_OK(cluster_->mini_tablet_server(i)->FlushTablets());
    }
    SetFlag(flag);
    return Status::OK();
  }

  // The distinct bloom filters of the table's regular DB SST files, over all its replicas.
  Result<std::set<std::string>> FilterNames(const std::string& table) {
    std::set<std::string> result;
    auto table_id = VERIFY_RESULT(GetTableIDFromTableName(table));
    for (const auto& peer : ListTableActiveTabletPeers(cluster_.get(), table_id)) {
      auto tablet = VERIFY_RESULT(peer->shared_tablet());
      for (const auto& file : tablet->regular_db()->GetLiveFilesMetaData()) {
        auto info = VERIFY_RESULT(
            rocksdb::test::ReadSstFilterInfo(rocksdb::Env::Default(), file.BaseFilePath()));
        result.insert(info.filter_policy_name.empty() ? "none" : info.filter_policy_name);
      }
    }
    return result;
  }

  // One batch of each table: new rows, updates and deletes of the previous batch's rows.
  Status WriteBatch(PGConn* conn, int batch) {
    const int first = batch * kRowsPerBatch;
    RETURN_NOT_OK(conn->ExecuteFormat(
        "INSERT INTO rm VALUES $0", Rows(first, kRowsPerBatch, &RangeRow)));
    RETURN_NOT_OK(conn->ExecuteFormat(
        "INSERT INTO rn VALUES $0", Rows(first, kRowsPerBatch, &RangeRow)));
    RETURN_NOT_OK(conn->ExecuteFormat(
        "INSERT INTO hm VALUES $0", Rows(first, kRowsPerBatch, &HashRow)));
    RETURN_NOT_OK(conn->ExecuteFormat(
        "INSERT INTO vm SELECT i % 6, i % 7, i, ('[' || i % 7 || ',' || i % 5 || ',' || i % 3 || "
        "']')::vector FROM generate_series($0, $1) i", first, first + 49));
    if (batch > 0) {
      const int prev = first - kRowsPerBatch;
      RETURN_NOT_OK(conn->ExecuteFormat(
          "UPDATE rm SET v = v + 100000 WHERE k7 >= $0 AND k7 < $1 AND k7 % 7 = 0",
          prev, prev + kRowsPerBatch));
      RETURN_NOT_OK(conn->ExecuteFormat(
          "DELETE FROM rm WHERE k7 >= $0 AND k7 < $1 AND k7 % 31 = 0", prev, prev + kRowsPerBatch));
      RETURN_NOT_OK(conn->ExecuteFormat(
          "UPDATE rn SET v = v + 100000 WHERE k7 >= $0 AND k7 < $1 AND k7 % 7 = 0",
          prev, prev + kRowsPerBatch));
      RETURN_NOT_OK(conn->ExecuteFormat(
          "DELETE FROM rn WHERE k7 >= $0 AND k7 < $1 AND k7 % 31 = 0", prev, prev + kRowsPerBatch));
      RETURN_NOT_OK(conn->ExecuteFormat(
          "UPDATE hm SET v = v + 100000 WHERE k4 >= $0 AND k4 < $1 AND k4 % 7 = 0",
          prev, prev + kRowsPerBatch));
      RETURN_NOT_OK(conn->ExecuteFormat(
          "DELETE FROM hm WHERE k4 >= $0 AND k4 < $1 AND k4 % 31 = 0", prev, prev + kRowsPerBatch));
    }
    return Status::OK();
  }

  // Each tablet has SST files with both kinds of bloom filters.
  void Build() {
    ASSERT_OK(conn_->Execute(
        "CREATE TABLE rm (k1 INT, k2 INT, k3 INT, k4 INT, k5 INT, k6 INT, k7 INT, k8 INT, k9 INT, "
        "v INT, PRIMARY KEY (k1 ASC, k2 ASC, k3 ASC, k4 ASC, k5 ASC, k6 ASC, k7 ASC, k8 DESC, "
        "k9 DESC) WITH (yb_bloom_filter_prefix_columns = 7))"));
    ASSERT_OK(conn_->Execute(
        "CREATE TABLE hm (k1 INT, k2 INT, k3 INT, k4 INT, k5 INT, v INT, "
        "PRIMARY KEY ((k1, k2) HASH, k3 ASC, k4 ASC, k5 ASC) "
        "WITH (yb_bloom_filter_prefix_columns = 3)) SPLIT INTO 1 TABLETS"));
    ASSERT_OK(conn_->Execute("CREATE INDEX rm_v ON rm (v)"));
    // The same table without the parameter.
    ASSERT_OK(conn_->Execute(
        "CREATE TABLE rn (k1 INT, k2 INT, k3 INT, k4 INT, k5 INT, k6 INT, k7 INT, k8 INT, k9 INT, "
        "v INT, PRIMARY KEY (k1 ASC, k2 ASC, k3 ASC, k4 ASC, k5 ASC, k6 ASC, k7 ASC, k8 DESC, "
        "k9 DESC))"));
    // A table with the value and a vector index, whose search fetches rows by key.
    ASSERT_OK(conn_->Execute("CREATE EXTENSION IF NOT EXISTS vector"));
    ASSERT_OK(conn_->Execute(
        "CREATE TABLE vm (k1 INT, k2 INT, k3 INT, emb vector(3), "
        "PRIMARY KEY (k1 ASC, k2 ASC, k3 ASC) WITH (yb_bloom_filter_prefix_columns = 3))"));
    ASSERT_OK(conn_->Execute("CREATE INDEX vm_emb ON vm USING ybhnsw (emb vector_l2_ops)"));
    // A table whose foreign key's check fetches hm's rows by key.
    ASSERT_OK(conn_->Execute(
        "CREATE TABLE fk (id INT PRIMARY KEY, a INT, b INT, c INT, d INT, e INT, "
        "FOREIGN KEY (a, b, c, d, e) REFERENCES hm (k1, k2, k3, k4, k5))"));
    int batch = 0;
    auto write = [&]() -> Status {
      return WriteBatch(conn_.get(), batch++);
    };
    // DocKeyV3Filter, the second SST file with unpacked rows.
    SetFlag(false);
    for (bool packed_row : {true, false}) {
      ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_packed_row) = packed_row;
      ASSERT_OK(write());
      ASSERT_OK(Flush());
    }
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_packed_row) = true;
    SetFlag(true);
    // DocKeyPrefixFilter.<k>, with one tserver's replicas flushed with the flag off.
    ASSERT_OK(write());
    ASSERT_OK(Flush({false, true, true}));
    ASSERT_OK(write());
    ASSERT_OK(Flush());
    next_batch_ = batch;
    ASSERT_EQ(ASSERT_RESULT(FilterNames("rm")),
              (std::set<std::string>{"DocKeyPrefixFilter.7", "DocKeyV3Filter"}));
    ASSERT_EQ(ASSERT_RESULT(FilterNames("hm")),
              (std::set<std::string>{"DocKeyPrefixFilter.3", "DocKeyV3Filter"}));
  }

  // Every read the test compares, with its result.
  Result<std::vector<std::string>> RunReads() {
    auto conn = VERIFY_RESULT(Connect());
    std::vector<std::string> statements;
    // Point lookups, present and absent, on rows of every batch.
    for (int batch = 0; batch != next_batch_; ++batch) {
      for (int j : {1, 7, 31, 100, 599}) {
        const int i = batch * kRowsPerBatch + j;
        statements.push_back(Format("SELECT * FROM rm WHERE $0", RangeKeyEqualities(i, 9)));
        statements.push_back(Format(
            "SELECT * FROM rm WHERE $0", RangeKeyEqualities(i, 7, i + 1000000)));
        statements.push_back(Format(
            "SELECT * FROM hm WHERE k1 = $0 AND k2 = $1 AND k3 = $2 AND k4 = $3 AND k5 = $4",
            i % 6, i % 7, i % 10, i, i % 5));
      }
    }
    for (const auto& order : {"", " DESC"}) {
      const auto by = Format("ORDER BY k1$0, k2$0, k3$0, k4$0, k5$0, k6$0, k7$0", order);
      // Prefix scans and scans by bounds.
      statements.push_back(Format("SELECT * FROM rm WHERE k1 = 1 AND k2 = 2 AND k3 = 0 $0", by));
      statements.push_back(Format(
          "SELECT * FROM rm WHERE k1 = 1 AND k2 = 2 AND k3 BETWEEN 0 AND 1 AND k4 < 5 $0", by));
      statements.push_back(Format(
          "SELECT * FROM rm WHERE k1 = 3 AND k2 = 1 AND k3 = 2 AND k4 = 7 AND k5 > 3 $0", by));
      // IN lists, after an equality and on every leading column, and tuple IN lists.
      statements.push_back(Format(
          "SELECT * FROM rm WHERE k1 = 2 AND k2 IN (0, 3) AND k3 IN (1, 2) $0", by));
      statements.push_back(Format(
          "SELECT * FROM rm WHERE k1 IN (1, 4) AND k2 IN (2, 5) AND k3 IN (0, 3) AND "
          "k4 IN (1, 2, 8) AND k5 IN (0, 1, 2, 3, 4, 5, 6) AND k6 IN (0, 1, 2) $0", by));
      statements.push_back(Format(
          "SELECT * FROM rm WHERE (k1, k2) IN ((1, 0), (2, 3), (5, 6)) AND k3 = 1 $0", by));
      // Distinct prefixes and a full scan.
      statements.push_back(Format(
          "SELECT DISTINCT k1, k2, k3 FROM rm WHERE k1 IN (1, 2) ORDER BY k1$0, k2$0, k3$0",
          order));
      statements.push_back(Format(
          "SELECT * FROM hm WHERE k1 = 1 AND k2 = 2 AND k3 IN (3, 5) ORDER BY k3$0, k4$0", order));
      statements.push_back(Format(
          "SELECT * FROM hm WHERE (k1, k2) IN ((1, 1), (2, 2)) AND k3 < 4 ORDER BY k1, k2, k3$0, "
          "k4$0", order));
    }
    // An equality before IN lists, with the IN lists ending before, at and after N's last column.
    for (const auto& order : {"", " ORDER BY k1 DESC, k2 DESC, k3 DESC"}) {
      statements.push_back(Format(
          "SELECT * FROM rm WHERE k1 = 2 AND k2 = 3 AND k3 IN (0, 2, 4) AND k4 IN (1, 5, 8)$0",
          order));
      statements.push_back(Format(
          "SELECT * FROM rm WHERE k1 = 1 AND k2 IN (2, 5) AND k3 = 0 AND k4 IN (2, 8) AND "
          "k5 IN (0, 3, 9) AND k6 IN (0, 1) AND k7 IN (8, 211, 400, 1000001)$0", order));
    }
    statements.push_back("SELECT COUNT(*), SUM(v) FROM rm");
    statements.push_back("SELECT COUNT(*), SUM(v) FROM hm");
    // The same reads on the table without the parameter.
    const auto num_statements = statements.size();
    for (size_t i = 0; i != num_statements; ++i) {
      if (statements[i].find(" FROM rm ") != std::string::npos ||
          statements[i].ends_with(" FROM rm")) {
        auto copy = statements[i];
        copy.replace(copy.find(" FROM rm"), 8, " FROM rn");
        statements.push_back(std::move(copy));
      }
    }
    std::vector<std::string> result;
    for (const auto& statement : statements) {
      result.push_back(statement + " -> " + VERIFY_RESULT(conn.FetchAllAsString(statement)));
    }
    // The same reads in pages, ending inside an IN-list combination and between two.
    for (int limit : {1, 7}) {
      RETURN_NOT_OK(conn.ExecuteFormat("SET yb_fetch_row_limit = $0", limit));
      for (const auto& statement : statements) {
        if (statement.find(" IN (") != std::string::npos) {
          result.push_back(Format("limit $0: $1 -> $2", limit, statement,
                                  VERIFY_RESULT(conn.FetchAllAsString(statement))));
        }
      }
    }
    RETURN_NOT_OK(conn.Execute("SET yb_fetch_row_limit = 1024"));
    // Batched fetches by key, through the index.
    RETURN_NOT_OK(conn.Execute("SET enable_seqscan = off"));
    std::vector<std::string> values;
    for (int batch = 0; batch != next_batch_; ++batch) {
      for (int j : {2, 8, 300}) {
        values.push_back(std::to_string(batch * kRowsPerBatch + j));
      }
    }
    const auto fetch = Format(
        "SELECT * FROM rm WHERE v IN ($0) ORDER BY v", JoinStrings(values, ", "));
    result.push_back(fetch + " -> " + VERIFY_RESULT(conn.FetchAllAsString(fetch)));
    // An insert that hits an existing row.
    auto insert = conn.ExecuteFormat("INSERT INTO rm VALUES $0", RangeRow(kRowsPerBatch + 1));
    result.push_back(Format("insert existing row -> $0", insert.ok() ? "OK" : "error"));
    // The transaction is rolled back, so the data doesn't change.
    for (int deleted : {0, 1}) {
      RETURN_NOT_OK(conn.Execute("BEGIN"));
      std::vector<std::string> rows;
      for (int j : {3, 9, 100, 250, 401}) {
        const int i = kRowsPerBatch + j;
        rows.push_back(Format("($0, $1, $2, $3, $4, $5)", j, i % 6, i % 7, i % 10, i, i % 5));
      }
      if (deleted) {
        const int i = 31 * 20;  // Batch 1's rows with k4 % 31 = 0 are deleted by batch 2.
        rows.push_back(Format("(9999, $0, $1, $2, $3, $4)", i % 6, i % 7, i % 10, i, i % 5));
      }
      auto s = conn.ExecuteFormat("INSERT INTO fk VALUES $0", JoinStrings(rows, ", "));
      result.push_back(Format("foreign key check, deleted $0 -> $1", deleted,
                              s.ok() ? "OK" : "error"));
      RETURN_NOT_OK(conn.Execute("ROLLBACK"));
    }
    // A vector search, which fetches the rows it finds by key.
    const auto search = "SELECT k1, k2, k3 FROM vm ORDER BY emb <-> '[3,2,1]' LIMIT 20";
    result.push_back(Format("$0 -> $1", search, VERIFY_RESULT(conn.FetchAllAsString(search))));
    for (const auto& [table, conflict, other] : std::vector<
             std::tuple<std::string, std::string, std::string>>{
             {"rm", RangeKeyEqualities(kRowsPerBatch + 5, 9),
              RangeKeyEqualities(kRowsPerBatch + 6, 9)},
             {"rn", RangeKeyEqualities(kRowsPerBatch + 5, 9),
              RangeKeyEqualities(kRowsPerBatch + 6, 9)},
             {"hm", HashKeyEqualities(kRowsPerBatch + 5),
              HashKeyEqualities(kRowsPerBatch + 6)}}) {
      result.push_back(Format("conflict check on $0 -> $1", table,
                              VERIFY_RESULT(ConflictOutcome(table, conflict, other))));
    }
    return result;
  }

  // The concurrent update keeps the same values, so it doesn't affect other reads. Returns
  // "conflict" for a serialization error.
  Result<std::string> ConflictOutcome(
      const std::string& table, const std::string& conflict, const std::string& other) {
    auto conn1 = VERIFY_RESULT(Connect());
    auto conn2 = VERIFY_RESULT(Connect());
    RETURN_NOT_OK(conn1.Execute("SET yb_lock_pk_single_rpc = on"));
    std::string result;
    for (const auto& [lock_on, update] : {std::pair{other, conflict}, {conflict, conflict}}) {
      RETURN_NOT_OK(conn1.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
      RETURN_NOT_OK(conn1.FetchRow<PGUint64>(Format("SELECT COUNT(*) FROM $0", table)));
      RETURN_NOT_OK(conn2.ExecuteFormat("UPDATE $0 SET v = v WHERE $1", table, update));
      auto rows = conn1.FetchAllAsString(
          Format("SELECT * FROM $0 WHERE $1 FOR UPDATE", table, lock_on));
      RETURN_NOT_OK(conn1.RollbackTransaction());
      if (!rows.ok()) {
        SCHECK(IsSerializeAccessError(rows.status()), IllegalState,
               Format("Unexpected error: $0", rows.status()));
        result += "conflict; ";
      } else {
        result += *rows + "; ";
      }
    }
    return result;
  }

  // The result only depends on the data, so we can reuse it until the data changes.
  Result<std::vector<std::string>> ReadsWithFiltersOff(bool restart_back) {
    RETURN_NOT_OK(Flush());
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_use_docdb_aware_bloom_filter) = false;
    RETURN_NOT_OK(RestartCluster());
    auto result = VERIFY_RESULT(RunReads());
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_use_docdb_aware_bloom_filter) = true;
    if (restart_back) {
      RETURN_NOT_OK(RestartCluster());
      conn_ = std::make_unique<PGConn>(VERIFY_RESULT(Connect()));
    }
    return result;
  }

  // Each phase's reads, with bloom filters on, against the reads with bloom filters off on the same
  // data.
  using PhaseReads = std::vector<std::pair<std::string, std::vector<std::string>>>;

  static void ExpectSame(const PhaseReads& phases, const std::vector<std::string>& filters_off) {
    for (const auto& [phase, reads] : phases) {
      ASSERT_EQ(reads.size(), filters_off.size()) << phase;
      for (size_t i = 0; i != reads.size(); ++i) {
        ASSERT_EQ(reads[i], filters_off[i]) << phase;
      }
    }
  }

  // Moves the leaders of the table's tablets to the tserver.
  Status MoveLeaders(const std::string& table, size_t tserver) {
    auto table_id = VERIFY_RESULT(GetTableIDFromTableName(table));
    const auto uuid = cluster_->mini_tablet_server(tserver)->fs_manager().uuid();
    return WaitFor([this, &table_id, &uuid]() -> Result<bool> {
      bool done = true;
      for (const auto& peer : ListTableActiveTabletLeadersPeers(cluster_.get(), table_id)) {
        if (peer->permanent_uuid() != uuid) {
          done = false;
          WARN_NOT_OK(StepDown(peer, uuid, ForceStepDown::kTrue), "StepDown failed");
        }
      }
      return done;
    }, 60s * kTimeMultiplier, "Leaders moved");
  }

  void SetUpConn() {
    conn_ = std::make_unique<PGConn>(ASSERT_RESULT(Connect()));
  }

  std::unique_ptr<PGConn> conn_;
  int next_batch_ = 0;
};

// Results should be the same as without bloom filters.
TEST_F(PgBloomFilterPrefixCorrectnessTest, NoWrongResults) {
  ASSERT_NO_FATALS(SetUpConn());
  ASSERT_NO_FATALS(Build());
  PhaseReads phases;
  phases.emplace_back("built", ASSERT_RESULT(RunReads()));

  // The preview flag off at run time.
  SetFlag(false);
  phases.emplace_back("flag off at run time", ASSERT_RESULT(RunReads()));
  SetFlag(true);

  // Leaders on each tserver, whose replicas hold different SST files.
  for (size_t tserver = 0; tserver != NumTabletServers(); ++tserver) {
    ASSERT_OK(MoveLeaders("rm", tserver));
    ASSERT_OK(MoveLeaders("hm", tserver));
    phases.emplace_back(Format("leaders on tserver $0", tserver), ASSERT_RESULT(RunReads()));
  }

  // A split: the children keep the parent's SST files until they compact.
  for (const auto& table : {"rm", "hm"}) {
    ASSERT_OK(SplitSingleTabletAndWaitForActiveChildTablets(
        ASSERT_RESULT(GetTableIDFromTableName(table))));
  }
  ASSERT_EQ(ASSERT_RESULT(FilterNames("rm")).size(), 2);
  phases.emplace_back("split", ASSERT_RESULT(RunReads()));
  ASSERT_OK(cluster_->CompactTablets());
  ASSERT_EQ(ASSERT_RESULT(FilterNames("rm")), std::set<std::string>{"DocKeyPrefixFilter.7"});
  ASSERT_EQ(ASSERT_RESULT(FilterNames("hm")), std::set<std::string>{"DocKeyPrefixFilter.3"});
  phases.emplace_back("split children compacted", ASSERT_RESULT(RunReads()));
  ASSERT_NO_FATALS(ExpectSame(phases, ASSERT_RESULT(ReadsWithFiltersOff(true))));
  phases.clear();

  // This changes the data, so later phases need a new result without bloom filters.
  auto* bootstrapped = cluster_->mini_tablet_server(2);
  bootstrapped->Shutdown();
  ASSERT_OK(WriteBatch(conn_.get(), next_batch_++));
  ASSERT_OK(Flush());
  for (const auto& table : {"rm", "hm"}) {
    auto table_id = ASSERT_RESULT(GetTableIDFromTableName(table));
    for (const auto& peer : ListTableActiveTabletPeers(cluster_.get(), table_id)) {
      ASSERT_OK(peer->log()->AllocateSegmentAndRollOver());
    }
  }
  ASSERT_OK(WriteBatch(conn_.get(), next_batch_++));
  ASSERT_OK(Flush());
  ASSERT_OK(cluster_->CleanTabletLogs());
  ASSERT_OK(bootstrapped->Start());
  ASSERT_OK(MoveLeaders("rm", 2));
  ASSERT_OK(MoveLeaders("hm", 2));
  phases.emplace_back("remote bootstrap", ASSERT_RESULT(RunReads()));

  // A tserver restart, and a compaction.
  ASSERT_OK(cluster_->mini_tablet_server(1)->Restart());
  ASSERT_OK(cluster_->WaitForAllTabletServers());
  phases.emplace_back("tserver restart", ASSERT_RESULT(RunReads()));
  ASSERT_OK(cluster_->CompactTablets());
  phases.emplace_back("compacted", ASSERT_RESULT(RunReads()));
  ASSERT_NO_FATALS(ExpectSame(phases, ASSERT_RESULT(ReadsWithFiltersOff(false))));
}

// DocKeyV3Filter can't exclude any SST files here, because each SST file has all values of the
// first column.
TEST_F(PgBloomFilterPrefixCorrectnessTest, PrefixFilterSkipsFiles) {
  ASSERT_NO_FATALS(SetUpConn());
  ASSERT_OK(conn_->Execute(
      "CREATE TABLE r7 (k1 INT, k2 INT, k3 INT, k4 INT, k5 INT, k6 INT, k7 INT, k8 INT, k9 INT, "
      "v INT, PRIMARY KEY (k1 ASC, k2 ASC, k3 ASC, k4 ASC, k5 ASC, k6 ASC, k7 ASC, k8 DESC, "
      "k9 DESC) WITH (yb_bloom_filter_prefix_columns = 7))"));
  for (int n : {2, 3}) {
    ASSERT_OK(conn_->ExecuteFormat(
        "CREATE TABLE h$0 (k1 INT, k2 INT, k3 INT, k4 INT, k5 INT, v INT, "
        "PRIMARY KEY ((k1, k2) HASH, k3 ASC, k4 ASC, k5 ASC) "
        "WITH (yb_bloom_filter_prefix_columns = $0)) SPLIT INTO 1 TABLETS", n));
  }
  constexpr int kFiles = 5;
  for (int file = 0; file != kFiles; ++file) {
    const int first = file * kRowsPerBatch;
    ASSERT_OK(conn_->ExecuteFormat(
        "INSERT INTO r7 VALUES $0", Rows(first, kRowsPerBatch, &RangeRow)));
    for (int n : {2, 3}) {
      ASSERT_OK(conn_->ExecuteFormat(
          "INSERT INTO h$0 VALUES $1", n, Rows(first, kRowsPerBatch, &HashRow)));
    }
    ASSERT_OK(Flush());
  }
  auto counters = [this](const std::string& table, const std::vector<std::string>& lookups)
      -> Result<std::pair<uint64_t, uint64_t>> {
    auto table_id = VERIFY_RESULT(GetTableIDFromTableName(table));
    auto sum = [&]() -> Result<std::pair<uint64_t, uint64_t>> {
      uint64_t checked = 0, useful = 0;
      for (const auto& peer : ListTableActiveTabletPeers(cluster_.get(), table_id)) {
        const auto& stats = VERIFY_RESULT(peer->shared_tablet())->regulardb_statistics();
        checked += stats->getTickerCount(rocksdb::BLOOM_FILTER_CHECKED);
        useful += stats->getTickerCount(rocksdb::BLOOM_FILTER_USEFUL);
      }
      return std::make_pair(checked, useful);
    };
    auto before = VERIFY_RESULT(sum());
    for (const auto& lookup : lookups) {
      RETURN_NOT_OK(conn_->Fetch(lookup));
    }
    auto after = VERIFY_RESULT(sum());
    return std::make_pair(after.first - before.first, after.second - before.second);
  };
  constexpr int kLookups = 200;
  std::vector<std::string> r7, h3, h2;
  for (int j = 0; j != kLookups; ++j) {
    // Don't use a lookup that only fixes 7 columns: RocksDB would exclude all SST files by scan
    // bounds before it checks bloom filters.
    const int i = j * 13;
    r7.push_back(Format("SELECT * FROM r7 WHERE $0", RangeKeyEqualities(i, 9, 1000000 + j)));
    // The hash columns of existing rows, a k3 no row has.
    h3.push_back(Format(
        "SELECT * FROM h3 WHERE k1 = $0 AND k2 = $1 AND k3 = $2 AND k4 = 0 AND k5 = 0",
        j % 6, j % 7, 100 + j));
    // Hash columns no row has.
    h2.push_back(Format(
        "SELECT * FROM h2 WHERE k1 = $0 AND k2 = $1 AND k3 = 0 AND k4 = 0 AND k5 = 0",
        100 + j, j));
  }
  for (auto [table, lookups] : {std::pair{"r7", &r7}, {"h3", &h3}, {"h2", &h2}}) {
    auto [checked, useful] = ASSERT_RESULT(counters(table, *lookups));
    LOG(INFO) << table << ": checked " << checked << ", useful " << useful;
    ASSERT_GE(checked, kLookups * kFiles / 2) << table;
    ASSERT_GE(useful * 100, checked * 95) << table;
  }
}

TEST_F(PgBloomFilterPrefixCorrectnessTest, NoWrongResultsWithoutVariableMode) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_scan_choices_variable_bloom_filter) = false;
  ASSERT_NO_FATALS(SetUpConn());
  ASSERT_NO_FATALS(Build());
  PhaseReads phases;
  phases.emplace_back("built, variable mode off", ASSERT_RESULT(RunReads()));
  ASSERT_NO_FATALS(ExpectSame(phases, ASSERT_RESULT(ReadsWithFiltersOff(false))));
}

} // namespace yb::pgwrapper
