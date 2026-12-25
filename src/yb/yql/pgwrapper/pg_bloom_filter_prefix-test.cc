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

#include <boost/algorithm/string/replace.hpp>

#include "yb/client/table_info.h"

#include "yb/common/pgsql_error.h"

#include "yb/consensus/consensus.h"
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
#include "yb/util/logging_test_util.h"
#include "yb/util/scope_exit.h"
#include "yb/util/string_util.h"
#include "yb/util/strongly_typed_bool.h"
#include "yb/util/test_macros.h"
#include "yb/util/tsan_util.h"
#include "yb/util/backoff_waiter.h"
#include "yb/util/yb_pg_errcodes.h"

#include "yb/yql/pgwrapper/libpq_test_base.h"
#include "yb/yql/pgwrapper/pg_bloom_filter_prefix_test_util.h"
#include "yb/yql/pgwrapper/pg_mini_test_base.h"
#include "yb/yql/pgwrapper/pg_tablet_split_test_base.h"
#include "yb/yql/pgwrapper/pg_test_utils.h"
#include "yb/yql/pgwrapper/libpq_utils.h"

using namespace std::literals;

DECLARE_bool(ysql_yb_enable_prefix_columns_bloom_filter);
DECLARE_bool(use_docdb_aware_bloom_filter);
DECLARE_int32(log_cache_size_limit_mb);
DECLARE_int32(log_min_seconds_to_retain);
DECLARE_int32(log_min_segments_to_retain);
DECLARE_int32(retryable_request_timeout_secs);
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

// ------------------------------------------------------------------------------------------------
// The bloom filter a new regular DB SST file gets, on a mini cluster.
// ------------------------------------------------------------------------------------------------

namespace {

constexpr int kRowsPerFile = 100;

// "<filter_policy_name> [<fixedsizefilter entries>] <block or no block>".
std::string Describe(const rocksdb::test::SstFilterInfo& info) {
  return Format("$0 $1 $2", info.filter_policy_name, info.fixed_size_filter_entries,
                info.has_filter_block ? "block" : "no block");
}

// What an SST file with the given bloom filter shows.
std::string Expected(const std::string& filter) {
  return Describe(rocksdb::test::SstFilterInfo{
      .filter_policy_name = filter, .fixed_size_filter_entries = {filter},
      .has_filter_block = true});
}

} // namespace

YB_STRONGLY_TYPED_BOOL(FlagForUpdate);
YB_STRONGLY_TYPED_BOOL(FlushFiles);
YB_STRONGLY_TYPED_BOOL(HashSharded);
YB_STRONGLY_TYPED_BOOL(SameAsFlagOff);
YB_STRONGLY_TYPED_BOOL(WithVersions);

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
      const std::string& name, std::optional<int> value, HashSharded hash) {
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
  const auto after_lookups = ASSERT_RESULT(CheckedAndUseful("t"));
  ASSERT_GT(after_lookups.second, before.second);
  ASSERT_EQ(ASSERT_RESULT(conn_->FetchRow<PGUint64>(
                "SELECT COUNT(*) FROM t WHERE k1 = 0 AND k2 = 1 AND k3 = 2")), 1);
  ASSERT_EQ(ASSERT_RESULT(conn_->FetchRow<PGUint64>("SELECT COUNT(*) FROM t")),
            3 * kRowsPerFile);
  // The scan with 3 fixed columns, because a full scan checks no bloom filter.
  ASSERT_GT(ASSERT_RESULT(CheckedAndUseful("t")).first, after_lookups.first);
}

// The flag should apply to new SST files without a restart.
TEST_F(PgBloomFilterPrefixTest, FlagChangedAtRunTime) {
  ASSERT_OK(CreateTable("n3", 3, HashSharded::kFalse));
  ASSERT_OK(CreateTable("none", std::nullopt, HashSharded::kFalse));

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
  Status WriteFiles(const std::string& table, int num_files) {
    for (int b = 0; b != num_files; ++b) {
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
  std::vector<std::string> AbsentPointLookups(const std::string& table) {
    std::vector<std::string> result;
    for (int i = 0; i != 20; ++i) {
      result.push_back(Format(
          "SELECT * FROM $0 WHERE k1 = 0 AND k2 = 1 AND k3 = $1 AND k4 = 0", table, 200 + i));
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

TEST_F(PgBloomFilterPrefixReadTest, PointLookups) {
  ASSERT_OK(CreateTable("n3", 3, HashSharded::kFalse));
  ASSERT_OK(CreateTable("none", std::nullopt, HashSharded::kFalse));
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

// If N = 3, the bloom filter needs one more column than the scan fixes, so we can't check it.
TEST_F(PgBloomFilterPrefixReadTest, HashColumnsAndPrefix) {
  ASSERT_OK(CreateTable("h3", 3, HashSharded::kTrue));
  ASSERT_OK(CreateTable("h2", 2, HashSharded::kTrue));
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
  ASSERT_OK(CreateTable("n3", 3, HashSharded::kFalse));
  ASSERT_OK(WriteFiles("n3", 4));
  SetFlag(false);
  auto n3 = ASSERT_RESULT(Counters("n3", AbsentPointLookups("n3")));
  ASSERT_EQ(n3.first, 0);
  ASSERT_OK(ExpectSameRows("SELECT COUNT(*) FROM $0 WHERE k1 = 0 AND k2 = 1 AND k3 = 5", "n3",
                           "n3"));
  ASSERT_EQ(ASSERT_RESULT(conn_->FetchRow<PGUint64>(
                "SELECT COUNT(*) FROM n3 WHERE k1 = 0 AND k2 IN (1, 2) AND k3 = 5")), 2);

  // Turned on again at run time, without a restart.
  SetFlag(true);
  ASSERT_GT(ASSERT_RESULT(Counters("n3", AbsentPointLookups("n3"))).second, 0);
}

// If rows share fewer than N columns, we should check the key of each row.
TEST_F(PgBloomFilterPrefixReadTest, BatchedFetchByKey) {
  ASSERT_OK(CreateTable("n3", 3, HashSharded::kFalse));
  ASSERT_OK(CreateTable("none", std::nullopt, HashSharded::kFalse));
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
  ASSERT_OK(CreateTable("n2", 2, HashSharded::kFalse));
  ASSERT_OK(CreateTable("n3", 3, HashSharded::kFalse));
  ASSERT_OK(CreateTable("ref", std::nullopt, HashSharded::kFalse));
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

// An IN list on a column that no SST file's bloom filter can use should not make the scan stop at
// each value: it should jump over all absent values at once, same as with the flag off.
TEST_F(PgBloomFilterPrefixReadTest, StopsOnlyForColumnsThatBloomFiltersCover) {
  constexpr int kValues = 200;
  ASSERT_OK(conn_->Execute("SET enable_seqscan = off"));
  std::string list;
  for (int i = 0; i != kValues; ++i) {
    list += Format("$0$1", i ? ", " : "", 10 * i);
  }
  const auto create_and_load = [this](
      const std::string& table, HashSharded hash, std::optional<int> value,
      FlushFiles flush) -> Status {
    RETURN_NOT_OK(CreateTable(table, value, hash));
    for (int file = 0; file != 2; ++file) {
      RETURN_NOT_OK(conn_->ExecuteFormat(
          "INSERT INTO $0 SELECT a, b, 400 * c, $1, 0 FROM generate_series(0, 3) a, "
          "generate_series(0, 3) b, generate_series(0, 4) c", table, file));
      if (flush) {
        RETURN_NOT_OK(Flush());
      }
    }
    return Status::OK();
  };
  const auto stops_and_rows = [this](const std::string& statement)
      -> Result<std::pair<int64_t, std::string>> {
    const auto old_level = google::SetVLOGLevel("hybrid_scan_choices", 4);
    auto restore_level = ScopeExit([old_level] {
      google::SetVLOGLevel("hybrid_scan_choices", old_level);
    });
    StringWaiterLogSink log_sink("need update: 1");
    auto rows = VERIFY_RESULT(conn_->FetchAllAsString(statement));
    return std::make_pair(log_sink.GetEventCount(), rows);
  };
  // same_as_off: the table has no DocKeyPrefixFilter.<k>, so the flag should not change the count.
  const auto check = [&](const std::string& table, const std::string& condition, int64_t expected,
                         SameAsFlagOff same_as_off) {
    const auto statement = Format(
        "SELECT * FROM $0 WHERE $1 ORDER BY k1, k2, k3, k4", table, Format(condition, list));
    SetFlag(false);
    const auto flag_off = ASSERT_RESULT(stops_and_rows(statement));
    SetFlag(true);
    const auto flag_on = ASSERT_RESULT(stops_and_rows(statement));
    EXPECT_EQ(flag_on.first, expected) << table << ": " << condition;
    EXPECT_FALSE(flag_on.second.empty()) << table << ": " << condition;
    EXPECT_EQ(flag_on.second, flag_off.second) << table << ": " << condition;
    if (same_as_off) {
      EXPECT_EQ(flag_on.first, flag_off.first) << table << ": " << condition;
    }
  };

  ASSERT_OK(create_and_load("s_none", HashSharded::kFalse, std::nullopt, FlushFiles::kTrue));
  ASSERT_OK(create_and_load("s2", HashSharded::kFalse, 2, FlushFiles::kTrue));
  ASSERT_OK(create_and_load("s3", HashSharded::kFalse, 3, FlushFiles::kTrue));
  // The SST files were written while the flag was off, so they have DocKeyV3Filter.
  SetFlag(false);
  ASSERT_OK(create_and_load("s3_flag_off", HashSharded::kFalse, 3, FlushFiles::kTrue));
  SetFlag(true);
  struct RangeCase {
    std::string condition;
    // With DocKeyV3Filter, DocKeyPrefixFilter.2 and .3.
    int64_t none, n2, n3;
  };
  const std::vector<RangeCase> range_cases = {
    {"k1 IN ($0)", kValues, 0, 0},
    {"k1 IN (0, 1) AND k2 IN ($0)", 2, 2 * kValues, 0},
    {"k1 IN (0, 1) AND k2 IN (0, 1) AND k3 IN ($0)", 2, 4, 4 * kValues},
    {"k1 = 0 AND k2 IN (0, 1) AND k3 IN ($0)", 0, 2, 2 * kValues},
    {"k1 = 0 AND k2 = 1 AND k3 IN ($0)", 0, 0, kValues},
    {"k1 = 0 AND k2 IN ($0)", 0, kValues, 0},
  };
  for (const bool compacted : {false, true}) {
    if (compacted) {
      ASSERT_OK(Compact());
    }
    for (const auto& c : range_cases) {
      SCOPED_TRACE(Format("compacted: $0", compacted));
      ASSERT_NO_FATALS(check("s_none", c.condition, c.none, SameAsFlagOff::kTrue));
      if (!compacted) {  // Compaction writes DocKeyPrefixFilter.3.
        ASSERT_NO_FATALS(check("s3_flag_off", c.condition, c.none, SameAsFlagOff::kTrue));
      }
      ASSERT_NO_FATALS(check("s2", c.condition, c.n2, SameAsFlagOff::kFalse));
      ASSERT_NO_FATALS(check("s3", c.condition, c.n3, SameAsFlagOff::kFalse));
    }
  }

  ASSERT_OK(create_and_load("h_none", HashSharded::kTrue, std::nullopt, FlushFiles::kTrue));
  ASSERT_OK(create_and_load("h2", HashSharded::kTrue, 2, FlushFiles::kTrue));
  ASSERT_OK(create_and_load("h3", HashSharded::kTrue, 3, FlushFiles::kTrue));
  struct HashCase {
    std::string condition;
    // With DocKeyV3Filter, DocKeyPrefixFilter.2 and .3.
    int64_t none, n2, n3;
  };
  for (const auto& c : std::vector<HashCase>{
           {"k1 = 0 AND k2 IN (0, 1) AND k3 IN ($0)", 2, 2, 2 * kValues},
           {"k1 = 0 AND k2 = 1 AND k3 IN ($0)", 0, 0, kValues}}) {
    ASSERT_NO_FATALS(check("h_none", c.condition, c.none, SameAsFlagOff::kTrue));
    ASSERT_NO_FATALS(check("h2", c.condition, c.n2, SameAsFlagOff::kFalse));
    ASSERT_NO_FATALS(check("h3", c.condition, c.n3, SameAsFlagOff::kFalse));
  }

  // No SST files.
  ASSERT_OK(create_and_load("s_memtable", HashSharded::kFalse, 3, FlushFiles::kFalse));
  ASSERT_NO_FATALS(check(
      "s_memtable", "k1 IN (0, 1) AND k2 IN (0, 1) AND k3 IN ($0)", 0, SameAsFlagOff::kFalse));
}

// The flag should not affect reads of tables without the parameter.
TEST_F(PgBloomFilterPrefixReadTest, CountersUnchangedWithoutParameter) {
  ASSERT_OK(CreateTable("t", std::nullopt, HashSharded::kFalse));
  ASSERT_OK(CreateTable("h", std::nullopt, HashSharded::kTrue));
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
    // Batched nested loop joins send DocDB options for groups of columns, but the planner prefers
    // other joins to them. Row comparisons with constants become filters and not options.
    for (const auto& method : {"bitmapscan", "seqscan", "hashjoin", "mergejoin", "nestloop"}) {
      RETURN_NOT_OK(conn_->ExecuteFormat("SET enable_$0 = off", method));
    }
    return Status::OK();
  }

  // A table with key columns k1..k4 in the key order given, with the key's value or none.
  Status CreateKeyed(const std::string& name, const std::string& key, std::optional<int> value,
                     const std::string& split) {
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
};

// The equality on k1 is only in the scan bounds, but the bloom filter key should also include k1.
TEST_F(PgBloomFilterPrefixEqualityInListTest, EqualityBeforeInListsChecksLongerFilter) {
  ASSERT_OK(Reconnect());
  const std::string key = "k1 ASC, k2 ASC, k3 ASC, k4 ASC";
  ASSERT_OK(CreateKeyed("e3", key, 3, /* split= */ ""));
  ASSERT_OK(CreateKeyed("e_none", key, std::nullopt, /* split= */ ""));
  ASSERT_OK(CreateKeyed("s3", key, 3, /* split= */ ""));
  ASSERT_OK(CreateKeyed("s_none", key, std::nullopt, /* split= */ ""));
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

// The lower bound of a row comparison can end before a column that has an IN list.
TEST_F(PgBloomFilterPrefixEqualityInListTest, RowComparisonBeforeInList) {
  ASSERT_OK(Reconnect());
  for (const auto& [table, with] : {
           std::pair{"rc2", "WITH (yb_bloom_filter_prefix_columns = 2)"},
           {"rc5", "WITH (yb_bloom_filter_prefix_columns = 5)"}, {"rcn", ""}}) {
    ASSERT_OK(conn_->ExecuteFormat(
        "CREATE TABLE $0 (a INT, b INT, c INT, d INT, e INT, "
        "PRIMARY KEY (a ASC, b ASC, c ASC, d ASC, e ASC) $1)", table, with));
    for (int file = 0; file != 2; ++file) {
      ASSERT_OK(conn_->ExecuteFormat(
          "INSERT INTO $0 SELECT a, b, c, d, e FROM generate_series(0, 2) a, "
          "generate_series(10, 20, 5) b, generate_series(0, 2) c, generate_series(0, 1) d, "
          "generate_series(4, 7) e WHERE (c + d + e) % 2 = $1", table, file));
      ASSERT_OK(Flush());
    }
  }
  const std::vector<std::string> kComparisons = {
      "(a, b) > (1, 10)", "(a, b) >= (1, 10)", "(a, b) > (1, 15)", "(a, b) > (1, 20)",
      "(a, b, c) > (1, 10, 1)", "(a, b, c) >= (1, 20, 2)", "(a, b) < (1, 20)",
      "(a, b) > (1, 10) AND (a, b, c) < (1, 20, 1)"};
  int64_t variable_scans = 0;
  for (const bool flag : {true, false}) {
    SetFlag(flag);
    for (const auto& table : {"rc2", "rc5", "rcn"}) {
      for (const auto& first : {"= 1", "IN (1, 2)"}) {
        for (const auto& comparison : kComparisons) {
          for (const auto& last : {"e IN (5, 6)", "e = 5", "d IN (0, 1) AND e IN (5, 6)"}) {
            for (const auto& order : {"a, b, c, d, e",
                                      "a DESC, b DESC, c DESC, d DESC, e DESC"}) {
              const auto statement = Format(
                  "SELECT * FROM $0 WHERE a $1 AND b IN (10, 20) AND $2 AND $3 ORDER BY $4", table,
                  first, last, comparison, order);
              // DocDB gets the comparison as a bound only if it is an index condition.
              const auto plan = ASSERT_RESULT(conn_->FetchAllAsString("EXPLAIN " + statement));
              const auto index_cond = plan.find("Index Cond:");
              ASSERT_NE(index_cond, std::string::npos) << plan;
              ASSERT_LT(plan.find("ROW(", index_cond), plan.find('\n', index_cond)) << plan;
              // DocDB gets no bounds and no options from the materialized rows.
              const auto expected = Format(
                  "WITH t AS MATERIALIZED (SELECT * FROM $0) SELECT * FROM t WHERE a $1 AND "
                  "b IN (10, 20) AND $2 AND $3 ORDER BY $4", table, first, last, comparison, order);
              ScanModeCounter modes;
              const auto rows = conn_->FetchAllAsString(statement);
              if (flag && table != std::string("rcn") && order[1] == ',') {
                variable_scans += modes.variable();
              }
              ASSERT_TRUE(rows.ok())
                  << "flag " << flag << ": " << statement << ": " << rows.status();
              ASSERT_EQ(*rows, ASSERT_RESULT(conn_->FetchAllAsString(expected)))
                  << "flag " << flag << ": " << statement;
            }
          }
        }
      }
    }
  }
  // Only in variable mode does the scan decode the bound.
  ASSERT_GT(variable_scans, 0);
}

// Results should be the same as without bloom filters. Small pages stop the scan inside and between
// combinations.
TEST_F(PgBloomFilterPrefixEqualityInListTest, RowsSameAsWithFiltersOff) {
  ASSERT_OK(Reconnect());
  ASSERT_OK(CreateKeyed("r3", "k1 ASC, k2 ASC, k3 ASC, k4 ASC", 3, /* split= */ ""));
  ASSERT_OK(CreateKeyed(
      "r3s", "k1 ASC, k2 ASC, k3 ASC, k4 ASC", 3,
      "SPLIT AT VALUES ((1), (2, 1, 2, 5), (2, 2, 4), (2, 3, 2, 15), (2, 3, 5), (3, 1))"));
  ASSERT_OK(CreateKeyed("dk2", "k1 ASC, k2 DESC, k3 ASC, k4 ASC", 3, /* split= */ ""));
  ASSERT_OK(CreateKeyed("dk13", "k1 DESC, k2 ASC, k3 DESC, k4 DESC", 3, /* split= */ ""));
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

  for (const auto& [setting, statement] : statements) {
    if (statement.find("YbBatchedNL") != std::string::npos) {
      const auto plan = ASSERT_RESULT(conn_->FetchAllAsString("EXPLAIN " + statement));
      ASSERT_STR_CONTAINS(plan, "YB Batched Nested Loop Join");
      ASSERT_STR_CONTAINS(plan, "= ANY (ARRAY[ROW(");
    }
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
        // An error would be the same without bloom filters, so don't compare it.
        const auto rows = VERIFY_RESULT_PREPEND(conn_->FetchAllAsString(statement), statement);
        result.push_back(Format("limit $0, $1, $2 -> $3", limit, setting, statement, rows));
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
      FlagForUpdate flag_for_update) {
    auto conn1 = VERIFY_RESULT(Connect());
    auto conn2 = VERIFY_RESULT(Connect());
    RETURN_NOT_OK(conn1.Execute("SET yb_lock_pk_single_rpc = on"));
    RETURN_NOT_OK(conn1.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
    RETURN_NOT_OK(conn1.FetchRow<PGUint64>(Format("SELECT COUNT(*) FROM $0", table)));
    SetFlag(flag_for_update.get());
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

TEST_F(PgBloomFilterPrefixConflictTest, WholeKeyIntentFindsConflictInEachFileKind) {
  ASSERT_OK(conn_->Execute(
      "CREATE TABLE t (a INT, b INT, c INT, v INT, PRIMARY KEY (a ASC, b ASC, c ASC) "
      "WITH (yb_bloom_filter_prefix_columns = 2))"));
  ASSERT_OK(conn_->Execute(
      "INSERT INTO t SELECT i / 100, i / 10 % 10, i % 10, i FROM generate_series(0, 999) i"));
  ASSERT_OK(Flush());
  int row = 100;
  auto expected_files = ASSERT_RESULT(Files("t"));
  for (bool flag : {false, true}) {
    row += 111;
    const auto key = Format("a = $0 AND b = $1 AND c = $2", row / 100, row / 10 % 10, row % 10);
    const auto update = Format("UPDATE t SET v = v + 1000 WHERE $0", key);
    ASSERT_EQ(ASSERT_RESULT(LockAfterConcurrentUpdate(
                  "t", update, Format("SELECT v FROM t WHERE $0 FOR UPDATE", key),
                  FlagForUpdate(flag))),
              "conflict") << flag;
    // Another row doesn't have a conflict.
    ASSERT_EQ(ASSERT_RESULT(LockAfterConcurrentUpdate(
                  "t", update, "SELECT v FROM t WHERE a = 9 AND b = 8 AND c = 7 FOR UPDATE",
                  FlagForUpdate(flag))),
              "987") << flag;
    // Each of the two updates wrote one SST file.
    expected_files.insert(
        expected_files.end(), 2, Expected(flag ? "DocKeyPrefixFilter.2" : "DocKeyV3Filter"));
    std::sort(expected_files.begin(), expected_files.end());
    ASSERT_EQ(ASSERT_RESULT(Files("t")), expected_files) << flag;
  }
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
  ASSERT_OK(CreateTable("none", std::nullopt, HashSharded::kFalse));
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
  bool Noticed(const std::string& table) const {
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
      const Status& s, YBPgErrorCode code, const std::string& contains) {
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
  Status SetSetting(bool on, PGConn* conn) {
    RETURN_NOT_OK(SET_FLAG(ysql_yb_enable_prefix_columns_bloom_filter, on));
    const std::string expected = on ? "on" : "off";
    return WaitFor(
        [conn, &expected]() -> Result<bool> {
          return VERIFY_RESULT(conn->FetchRow<std::string>(Format("SHOW $0", kSetting))) ==
                 expected;
        },
        30s * kTimeMultiplier, Format("$0 = $1", kSetting, expected));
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
  ASSERT_FALSE(Noticed(/* table= */ "")) << AsString(notices_);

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
  ASSERT_OK(CheckError(s, YBPgErrorCode::YB_PG_INVALID_PARAMETER_VALUE, /* contains= */ ""));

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
  ASSERT_OK(CheckError(s, YBPgErrorCode::YB_PG_FEATURE_NOT_SUPPORTED, /* contains= */ ""));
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
  ASSERT_FALSE(Noticed(/* table= */ "")) << AsString(notices_);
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
    // Results should be the same as for a key without a value, errors included.
    const auto check_same = [](const Status& with_value, const std::string& name,
                               const Status& without, const std::string& name_without) {
      ASSERT_EQ(with_value.ok(), without.ok()) << with_value << " vs " << without;
      if (with_value.ok()) {
        return;
      }
      const auto error = [](const Status& status, const std::string& table) {
        auto text = status.ToString();
        text.erase(0, text.find("ERROR:"));
        boost::replace_all(text, table, "<table>");
        return text;
      };
      ASSERT_STR_CONTAINS(with_value.ToString(), "ERROR:");
      ASSERT_EQ(error(with_value, name), error(without, name_without));
    };
    auto with_value = conn_->ExecuteFormat(
        "CREATE TABLE lgh_$0 (LIKE hsrc INCLUDING INDEXES) TABLEGROUP tg_$0", suffix);
    auto without = conn_->ExecuteFormat(
        "CREATE TABLE lgh0_$0 (LIKE hsrc0 INCLUDING INDEXES) TABLEGROUP tg_$0", suffix);
    ASSERT_NO_FATALS(check_same(
        with_value, Format("lgh_$0", suffix), without, Format("lgh0_$0", suffix)));
    with_value = conn_->ExecuteFormat("CREATE TEMP TABLE ltt_$0 (LIKE src INCLUDING ALL)", suffix);
    ASSERT_OK(conn_->Execute(
        "CREATE TABLE src0_" + std::string(suffix) +
        " (k1 INT, k2 INT, v INT, PRIMARY KEY (k1 ASC, k2 ASC))"));
    without = conn_->ExecuteFormat(
        "CREATE TEMP TABLE ltt0_$0 (LIKE src0_$0 INCLUDING ALL)", suffix);
    LOG(INFO) << "Copy into a temporary table, flag " << suffix << ": " << with_value
              << " vs without a value: " << without;
    ASSERT_NO_FATALS(check_same(
        with_value, Format("ltt_$0", suffix), without, Format("ltt0_$0", suffix)));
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
  for (bool flag : {true, false}) {
    ASSERT_OK(SetSetting(flag, &colo));
    for (const auto& clause : {"INDEXES", "ALL"}) {
      const auto table = Format("lc_$0_$1", flag ? "on" : "off", clause[0] == 'I' ? "i" : "a");
      colo_notices.clear();
      ASSERT_OK(colo.ExecuteFormat("CREATE TABLE $0 (LIKE src INCLUDING $1)", table, clause));
      ASSERT_EQ(ASSERT_RESULT(KeyReloptions(&colo, table)), "none");
      ASSERT_EQ(colo_notices.size(), 1) << AsString(colo_notices);
      ASSERT_STR_CONTAINS(colo_notices.front(), kParam);
      ASSERT_STR_CONTAINS(colo_notices.front(), table);
    }
  }
  ASSERT_OK(SetSetting(true, conn_.get()));

  auto s = conn_->Execute("CREATE TABLE lp (LIKE src INCLUDING INDEXES) PARTITION BY RANGE (k1)");
  ASSERT_OK(CheckError(s, YBPgErrorCode::YB_PG_FEATURE_NOT_SUPPORTED, /* contains= */ ""));
}

// The other ways to write the key's WITH, and a value that covers all key columns.
TEST_F(PgBloomFilterPrefixCreateTableTest, KeyFormsWriteFilter) {
  ASSERT_OK(conn_->ExecuteFormat(
      "CREATE TABLE cc (k1 INT PRIMARY KEY WITH ($0 = 1), k2 INT)", kParam));
  ASSERT_OK(conn_->ExecuteFormat(
      "CREATE TABLE all_columns (k1 INT, k2 INT, v INT, PRIMARY KEY (k1 ASC, k2 ASC) "
      "WITH ($0 = 2))", kParam));
  ASSERT_OK(conn_->Execute(
      "CREATE TABLE parent (k1 INT NOT NULL, k2 INT NOT NULL, v INT) PARTITION BY RANGE (k1)"));
  ASSERT_OK(conn_->ExecuteFormat(
      "CREATE TABLE part PARTITION OF parent (PRIMARY KEY (k1 ASC, k2 ASC) WITH ($0 = 2)) "
      "FOR VALUES FROM (0) TO (1000)", kParam));
  for (const auto& [table, filter] : {
           std::pair{"cc", "DocKeyPrefixFilter.1"}, {"all_columns", "DocKeyPrefixFilter.2"},
           {"part", "DocKeyPrefixFilter.2"}}) {
    ASSERT_OK(conn_->ExecuteFormat(
        "INSERT INTO $0 (k1, k2) SELECT i, i FROM generate_series(0, $1) i", table,
        kRowsPerFile - 1));
    ASSERT_OK(Flush());
    const auto files = ASSERT_RESULT(Files(table));
    ASSERT_FALSE(files.empty()) << table;
    for (const auto& file : files) {
      ASSERT_EQ(file, Expected(filter)) << table;
    }
  }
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

// ------------------------------------------------------------------------------------------------
// The statement check.
// ------------------------------------------------------------------------------------------------

namespace {

// kFeatureDisabled - the feature is disabled.
// kUnsupportedForm - this statement can't have the parameter.
// kPg - an error from another check, same as without this feature.
// kLater - the statement check doesn't reject the statement.
enum class Outcome { kOk, kFeatureDisabled, kUnsupportedForm, kPg, kLater };

struct StatementCase {
  std::string statement;
  Outcome off;
  Outcome on;
  // For kPg: a substring of the error.
  std::string pg_error = "";
  // Run after the statement whatever it gave, for a statement that may create something.
  std::string cleanup = "";
  // Whether a rejected statement can leave a higher DocDB schema version. The check on ADD COLUMN
  // runs after earlier commands of the statement, and the rollback of these gives a new version.
  bool version_can_change = false;
};

std::string OutcomeName(Outcome outcome) {
  switch (outcome) {
    case Outcome::kOk: return "success";
    case Outcome::kFeatureDisabled: return "the disabled feature's error";
    case Outcome::kUnsupportedForm: return "the unsupported form's error";
    case Outcome::kPg: return "an error from another check";
    case Outcome::kLater: return "neither of the statement check's errors";
  }
  return "?";
}

bool NamesSettingOrFlag(const std::string& text) {
  return text.find(kSetting) != std::string::npos || text.find(kFlag) != std::string::npos;
}

// The error should have the flag name, so users know how to enable the feature.
bool IsFeatureDisabledError(const Status& s) {
  return !s.ok() && PgsqlError(s) == YBPgErrorCode::YB_PG_FEATURE_NOT_SUPPORTED &&
         ErrorText(s).find(kParam) != std::string::npos &&
         ErrorText(s).find("disabled") != std::string::npos &&
         ErrorText(s).find(kFlag) != std::string::npos;
}

// The error should not mention the flag, because turning it on doesn't help.
bool IsUnsupportedFormError(const Status& s) {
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
    case Outcome::kFeatureDisabled:
      matches = IsFeatureDisabledError(s);
      break;
    case Outcome::kUnsupportedForm:
      matches = IsUnsupportedFormError(s);
      break;
    case Outcome::kPg:
      matches = !s.ok() && !IsFeatureDisabledError(s) && !IsUnsupportedFormError(s) &&
                ErrorText(s).find(pg_error) != std::string::npos;
      break;
    case Outcome::kLater:
      matches = !IsFeatureDisabledError(s) && !IsUnsupportedFormError(s) &&
                (s.ok() || !NamesSettingOrFlag(ErrorText(s)));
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
  Result<std::string> State(PGConn* conn, const std::string& db, WithVersions with_versions) {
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
      std::vector<std::string> columns;
      for (const auto& column : info.schema.columns()) {
        columns.push_back(column.name());
      }
      docdb.push_back(Format("$0 v$1 $2 $3", table.name(),
                             with_versions ? std::to_string(info.schema.version()) : "",
                             value ? std::to_string(*value) : "-", JoinStrings(columns, ",")));
    }
    std::sort(docdb.begin(), docdb.end());
    return Format("$0\ninvalid indexes: $1\ntablegroups: $2\n$3", pg, invalid, tablegroups,
                  JoinStrings(docdb, "\n"));
  }

  void RunCases(const std::vector<StatementCase>& cases, PGConn* conn,
                const std::string& db) {
    std::vector<std::string> mismatches;
    for (bool on : {false, true}) {
      ASSERT_OK(SetSetting(on, conn));
      for (const auto& c : cases) {
        auto expected = on ? c.on : c.off;
        auto what = Format("$0, setting $1", c.statement, on ? "on" : "off");
        auto before = ASSERT_RESULT(State(conn, db, WithVersions(!c.version_can_change)));
        // A statement that returns rows (EXPLAIN, SELECT) needs Fetch.
        auto s = c.statement.starts_with("EXPLAIN") || c.statement.starts_with("SELECT")
            ? ResultToStatus(conn->Fetch(c.statement)) : conn->Execute(c.statement);
        auto check = CheckOutcome(s, expected, c.pg_error, what);
        if (!check.ok()) {
          mismatches.push_back(check.ToString());
        }
        if (!s.ok() &&
            (expected == Outcome::kFeatureDisabled || expected == Outcome::kUnsupportedForm)) {
          auto after = ASSERT_RESULT(State(conn, db, WithVersions(!c.version_can_change)));
          if (c.version_can_change) {
            // DocDB can roll the DDL back after the statement has failed.
            WARN_NOT_OK(WaitFor([&]() -> Result<bool> {
              after = VERIFY_RESULT(State(conn, db, WithVersions::kFalse));
              return after == before;
            }, 30s * kTimeMultiplier, "DDL rolled back"), what);
          }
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
      {Format("CREATE TABLE c1 (k INT PRIMARY KEY) WITH ($0 = 1)", P),
       O::kFeatureDisabled, O::kUnsupportedForm, "",
       "DROP TABLE IF EXISTS c1"},
      {Format("CREATE TABLE c1 (k INT PRIMARY KEY) WITH ($0 = 'abc')", P),
       O::kFeatureDisabled, O::kUnsupportedForm, "",
       "DROP TABLE IF EXISTS c1"},
      {Format("CREATE TABLE c1 (k INT) WITH ($0 = 1)", P),
       O::kFeatureDisabled, O::kUnsupportedForm, "",
       "DROP TABLE IF EXISTS c1"},
      {Format("CREATE TABLE IF NOT EXISTS c1 (k INT PRIMARY KEY) WITH ($0 = 1)", P),
       O::kFeatureDisabled, O::kUnsupportedForm, "", "DROP TABLE IF EXISTS c1"},
      {Format("CREATE TABLE c2 (k INT, PRIMARY KEY (k ASC)) PARTITION BY RANGE (k) WITH ($0 = 1)",
              P), O::kFeatureDisabled, O::kUnsupportedForm, "", "DROP TABLE IF EXISTS c2"},
      {Format("CREATE TABLE c3 PARTITION OF pt FOR VALUES FROM (0) TO (10) WITH ($0 = 1)", P),
       O::kFeatureDisabled, O::kUnsupportedForm, "", "DROP TABLE IF EXISTS c3"},
      // The only form that we allow.
      {Format("CREATE TABLE c7 (k INT PRIMARY KEY WITH ($0 = 1))", P),
       O::kFeatureDisabled, O::kOk, "",
       "DROP TABLE IF EXISTS c7"},
      {Format("CREATE TABLE c7 (k INT, PRIMARY KEY (k ASC) WITH ($0 = 1))", P),
       O::kFeatureDisabled, O::kOk,
       "", "DROP TABLE IF EXISTS c7"},
      {Format("CREATE TABLE c3 PARTITION OF ptn (PRIMARY KEY (k ASC) WITH ($0 = 1)) "
              "FOR VALUES FROM (0) TO (10)", P),
       O::kFeatureDisabled, O::kOk, "", "DROP TABLE IF EXISTS c3"},
      {Format("CREATE TABLE c4 OF ct (PRIMARY KEY (a) WITH ($0 = 1))", P),
       O::kFeatureDisabled, O::kOk, "",
       "DROP TABLE IF EXISTS c4"},
      // A partitioned parent's key, not supported yet.
      {Format("CREATE TABLE c2 (k INT, PRIMARY KEY (k ASC) WITH ($0 = 1)) PARTITION BY RANGE (k)",
              P), O::kFeatureDisabled, O::kUnsupportedForm, "", "DROP TABLE IF EXISTS c2"},
      // create_as_target (OptWith) and create_mv_target (opt_reloptions).
      {Format("CREATE TABLE c5 WITH ($0 = 1) AS SELECT * FROM tn", P),
       O::kFeatureDisabled, O::kUnsupportedForm, "",
       "DROP TABLE IF EXISTS c5"},
      {Format("CREATE MATERIALIZED VIEW c6 WITH ($0 = 1) AS SELECT * FROM tn", P),
       O::kFeatureDisabled, O::kUnsupportedForm, "", "DROP MATERIALIZED VIEW IF EXISTS c6"},
      // The ALTER TABLE forms that add a key, not supported yet.
      {Format("ALTER TABLE tnk ADD COLUMN c INT PRIMARY KEY WITH ($0 = 1)", P),
       O::kFeatureDisabled, O::kUnsupportedForm,
       "", "ALTER TABLE tnk DROP COLUMN IF EXISTS c", /* version_can_change= */ true},
      {Format("ALTER TABLE tnk ADD CONSTRAINT tnk_pk PRIMARY KEY (a) WITH ($0 = 1)", P),
       O::kFeatureDisabled,
       O::kUnsupportedForm, "", "ALTER TABLE tnk DROP CONSTRAINT IF EXISTS tnk_pk"},
      // PostgreSQL rejects any primary key on a foreign table.
      {Format("CREATE FOREIGN TABLE c8 (a INT PRIMARY KEY WITH ($0 = 1)) SERVER srv", P), O::kPg,
       O::kPg, "", "DROP FOREIGN TABLE IF EXISTS c8"},
      // UNIQUE (opt_definition) and IndexStmt (opt_reloptions), not supported yet.
      {Format("CREATE TABLE c9 (k INT UNIQUE WITH ($0 = 1))", P),
       O::kFeatureDisabled, O::kUnsupportedForm, "",
       "DROP TABLE IF EXISTS c9"},
      {Format("CREATE TABLE c9 (k INT, UNIQUE (k) WITH ($0 = 1))", P),
       O::kFeatureDisabled, O::kUnsupportedForm, "",
       "DROP TABLE IF EXISTS c9"},
      {Format("ALTER TABLE tn ADD CONSTRAINT c9 UNIQUE (v) WITH ($0 = 1)", P),
       O::kFeatureDisabled, O::kUnsupportedForm,
       "", "ALTER TABLE tn DROP CONSTRAINT IF EXISTS c9"},
      {Format("CREATE INDEX c10 ON tn (v) WITH ($0 = 1)", P),
       O::kFeatureDisabled, O::kUnsupportedForm, "",
       "DROP INDEX IF EXISTS c10"},
      {Format("CREATE INDEX CONCURRENTLY c10 ON tn (v) WITH ($0 = 1)", P),
       O::kFeatureDisabled, O::kUnsupportedForm, "",
       "DROP INDEX IF EXISTS c10"},
      {Format("CREATE INDEX IF NOT EXISTS c10 ON tn (v) WITH ($0 = 1)", P),
       O::kFeatureDisabled, O::kUnsupportedForm, "",
       "DROP INDEX IF EXISTS c10"},
      // EXCLUDE (opt_definition): rejected in the grammar either way.
      {Format("CREATE TABLE c11 (k INT, EXCLUDE USING lsm (k WITH =) WITH ($0 = 1))", P), O::kPg,
       O::kPg, "EXCLUDE constraint not supported yet"},
      // A temporal key (opt_without_overlaps) on a YB table: YSQL's error.
      {Format("CREATE TABLE c21 (k INT, r INT4RANGE, PRIMARY KEY (k, r WITHOUT OVERLAPS) "
              "WITH ($0 = 1))", P), O::kFeatureDisabled, O::kLater, "", "DROP TABLE IF EXISTS c21"},
      // alter_table_cmd SET and RESET (reloptions), judged after the relation's lookup.
      {Format("ALTER TABLE tv SET ($0 = 1)", P), O::kFeatureDisabled, O::kUnsupportedForm},
      {Format("ALTER TABLE tv RESET ($0)", P), O::kFeatureDisabled, O::kUnsupportedForm},
      {Format("ALTER TABLE tn SET ($0 = 1)", P), O::kFeatureDisabled, O::kUnsupportedForm},
      {Format("ALTER TABLE tn RESET ($0)", P), O::kFeatureDisabled, O::kUnsupportedForm},
      {Format("ALTER TABLE tn SET ($0)", P), O::kFeatureDisabled, O::kUnsupportedForm},
      {Format("ALTER TABLE pt SET ($0 = 1)", P), O::kFeatureDisabled, O::kUnsupportedForm},
      {Format("ALTER INDEX tv_pkey SET ($0 = 2)", P), O::kFeatureDisabled, O::kUnsupportedForm},
      {Format("ALTER INDEX tv_pkey RESET ($0)", P), O::kFeatureDisabled, O::kUnsupportedForm},
      {Format("ALTER INDEX tn_pkey SET ($0 = 1)", P), O::kFeatureDisabled, O::kUnsupportedForm},
      {Format("ALTER INDEX tn_pkey RESET ($0)", P), O::kFeatureDisabled, O::kUnsupportedForm},
      {Format("ALTER INDEX tn_v SET ($0 = 1)", P), O::kFeatureDisabled, O::kUnsupportedForm},
      {Format("ALTER INDEX tn_v RESET ($0)", P), O::kFeatureDisabled, O::kUnsupportedForm},
      {Format("ALTER MATERIALIZED VIEW mv SET ($0 = 1)", P),
       O::kFeatureDisabled, O::kUnsupportedForm},
      {Format("ALTER MATERIALIZED VIEW mv RESET ($0)", P),
       O::kFeatureDisabled, O::kUnsupportedForm},
      // A command of an ALTER TABLE before the SET doesn't reach DocDB.
      {Format("ALTER TABLE tn ADD COLUMN c INT, SET ($0 = 1)", P),
       O::kFeatureDisabled, O::kUnsupportedForm, "",
       "ALTER TABLE tn DROP COLUMN IF EXISTS c"},
      // A RESET on a view would otherwise succeed.
      {Format("ALTER VIEW vw RESET ($0)", P), O::kFeatureDisabled, O::kUnsupportedForm},
      {Format("ALTER TABLE vw RESET ($0)", P), O::kFeatureDisabled, O::kUnsupportedForm},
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
      {Format("CREATE SCHEMA c18 CREATE TABLE c18t (k INT PRIMARY KEY) WITH ($0 = 1)", P),
       O::kPg, O::kPg, "CREATE SCHEMA with elements not supported yet",
       "DROP SCHEMA IF EXISTS c18 CASCADE"},
      {Format("EXPLAIN CREATE TABLE c19 WITH ($0 = 1) AS SELECT * FROM tn", P),
       O::kFeatureDisabled, O::kUnsupportedForm},
      {Format("EXPLAIN ANALYZE CREATE TABLE c19 WITH ($0 = 1) AS SELECT * FROM tn", P),
       O::kFeatureDisabled, O::kUnsupportedForm, "", "DROP TABLE IF EXISTS c19"},
      {Format("DO $$$$ BEGIN EXECUTE 'CREATE TABLE c20 (k INT PRIMARY KEY) WITH ($0 = 1)'; "
              "END $$$$", P),
       O::kFeatureDisabled, O::kUnsupportedForm, "", "DROP TABLE IF EXISTS c20"},
      {Format("DO $$$$ BEGIN EXECUTE 'CREATE TABLE c20 (k INT, PRIMARY KEY (k ASC) WITH ($0 = 1))'"
              "; END $$$$", P), O::kFeatureDisabled, O::kOk, "", "DROP TABLE IF EXISTS c20"},
      // A SQL function's statements come with the context PROCESS_UTILITY_QUERY.
      {"SELECT sql_own()",
       O::kFeatureDisabled, O::kUnsupportedForm, "", "DROP TABLE IF EXISTS fn_o"},
      {"SELECT sql_key()", O::kFeatureDisabled, O::kOk, "", "DROP TABLE IF EXISTS fn_k"},
  };
  ASSERT_NO_FATALS(RunCases(cases, conn_.get(), "yugabyte"));
}

// A statement that does nothing because of its IF EXISTS or IF NOT EXISTS should still do nothing.
TEST_F(PgBloomFilterPrefixStatementTest, StatementsThatDoNothing) {
  ASSERT_OK(CreateObjects());
  const std::string P = kParam;
  std::vector<std::string> statements;
  for (const auto& kind : {"TABLE", "INDEX", "MATERIALIZED VIEW"}) {
    for (const auto& action : {Format("SET ($0 = 1)", P), Format("SET ($0 = 'abc')", P),
                               Format("RESET ($0)", P)}) {
      statements.push_back(Format("ALTER $0 IF EXISTS nx $1", kind, action));
    }
  }
  for (const auto& value : {"1", "'abc'"}) {
    for (const auto& statement : {
             "ALTER TABLE IF EXISTS nx ADD PRIMARY KEY (k) WITH ($0 = $1)",
             "ALTER TABLE IF EXISTS nx ADD UNIQUE (k) WITH ($0 = $1)",
             "ALTER TABLE IF EXISTS nx ADD COLUMN c INT UNIQUE WITH ($0 = $1)",
             "CREATE TABLE IF NOT EXISTS tn (k INT, PRIMARY KEY (k ASC) WITH ($0 = $1))",
             "CREATE TABLE IF NOT EXISTS tn (k INT PRIMARY KEY WITH ($0 = $1))",
             "CREATE TABLE IF NOT EXISTS tn (k INT PRIMARY KEY) WITH ($0 = $1)",
             "CREATE TABLE IF NOT EXISTS tn WITH ($0 = $1) AS SELECT 1 AS k",
             "EXPLAIN CREATE TABLE IF NOT EXISTS tn WITH ($0 = $1) AS SELECT 1 AS k",
             "EXPLAIN ANALYZE CREATE TABLE IF NOT EXISTS tn WITH ($0 = $1) AS SELECT 1 AS k",
             "CREATE MATERIALIZED VIEW IF NOT EXISTS mv WITH ($0 = $1) AS SELECT 1 AS k",
             "ALTER TABLE tn ADD COLUMN IF NOT EXISTS v INT UNIQUE WITH ($0 = $1)",
             "ALTER TABLE IF EXISTS tn ADD COLUMN IF NOT EXISTS v INT UNIQUE WITH ($0 = $1)"}) {
      statements.push_back(Format(statement, P, value));
    }
  }
  ASSERT_OK(conn_->Execute("CREATE DATABASE cdb WITH colocation = true"));
  auto colo = ASSERT_RESULT(ConnectToDB("cdb"));
  ASSERT_OK(colo.Execute("CREATE TABLE ct (k INT, v INT, PRIMARY KEY (k ASC))"));

  std::vector<std::string> mismatches;
  auto run = [&](PGConn* conn, const std::string& db, const std::string& statement) {
    std::vector<std::string> notices;
    conn->SetNoticeProcessor(
        [](void* arg, const char* message) {
          static_cast<std::vector<std::string>*>(arg)->push_back(message);
        },
        &notices);
    const auto before = ASSERT_RESULT(State(conn, db, WithVersions::kTrue));
    const auto s = statement.starts_with("EXPLAIN")
        ? ResultToStatus(conn->Fetch(statement)) : conn->Execute(statement);
    const bool skipped = std::any_of(notices.begin(), notices.end(), [](const auto& notice) {
      return notice.starts_with("NOTICE") && notice.find("skipping") != std::string::npos;
    });
    if (!s.ok() || !skipped) {
      mismatches.push_back(Format("$0: $1, notices: $2", statement, s, notices));
    }
    const auto after = ASSERT_RESULT(State(conn, db, WithVersions::kTrue));
    if (after != before) {
      mismatches.push_back(Format("$0: state changed from\n$1\nto\n$2", statement, before, after));
    }
    conn->SetNoticeProcessor([](void*, const char*) {}, nullptr);
  };
  for (bool on : {false, true}) {
    ASSERT_OK(SetSetting(on, conn_.get()));
    ASSERT_OK(SetSetting(on, &colo));
    for (const auto& statement : statements) {
      ASSERT_NO_FATALS(run(conn_.get(), "yugabyte", statement));
    }
    ASSERT_NO_FATALS(run(&colo, "cdb", Format(
        "ALTER TABLE ct ADD COLUMN IF NOT EXISTS v INT UNIQUE WITH ($0 = 1)", P)));
  }
  ASSERT_TRUE(mismatches.empty()) << JoinStrings(mismatches, "\n");
}

// If such a statement does something, the outcome is the same as without its IF.
TEST_F(PgBloomFilterPrefixStatementTest, StatementsWithIfThatDoSomething) {
  ASSERT_OK(CreateObjects());
  const std::string P = kParam;
  using O = Outcome;
  std::vector<StatementCase> cases = {
      {Format("CREATE TABLE IF NOT EXISTS c1 (k INT, PRIMARY KEY (k ASC) WITH ($0 = 1))", P),
       O::kFeatureDisabled, O::kOk, "", "DROP TABLE IF EXISTS c1"},
      {Format("CREATE TABLE IF NOT EXISTS c1 (k INT PRIMARY KEY WITH ($0 = 1))", P),
       O::kFeatureDisabled, O::kOk, "", "DROP TABLE IF EXISTS c1"},
      {Format("CREATE TABLE IF NOT EXISTS c1 (k INT, PRIMARY KEY (k ASC) WITH ($0 = 'abc'))", P),
       O::kFeatureDisabled, O::kPg, "The only valid value is 1", "DROP TABLE IF EXISTS c1"},
      {Format("CREATE TABLE IF NOT EXISTS c1 (k INT UNIQUE WITH ($0 = 1))", P),
       O::kFeatureDisabled, O::kUnsupportedForm,
       "", "DROP TABLE IF EXISTS c1"},
      {Format("CREATE TABLE IF NOT EXISTS c2 (k INT, PRIMARY KEY (k ASC) WITH ($0 = 1)) "
              "PARTITION BY RANGE (k)", P),
       O::kFeatureDisabled, O::kUnsupportedForm, "", "DROP TABLE IF EXISTS c2"},
      {Format("CREATE TABLE IF NOT EXISTS c5 WITH ($0 = 1) AS SELECT * FROM tn", P),
       O::kFeatureDisabled, O::kUnsupportedForm, "", "DROP TABLE IF EXISTS c5"},
      {Format("CREATE MATERIALIZED VIEW IF NOT EXISTS c6 WITH ($0 = 1) AS SELECT * FROM tn", P),
       O::kFeatureDisabled, O::kUnsupportedForm, "", "DROP MATERIALIZED VIEW IF EXISTS c6"},
      {Format("EXPLAIN CREATE TABLE IF NOT EXISTS c5 WITH ($0 = 1) AS SELECT * FROM tn", P),
       O::kFeatureDisabled, O::kUnsupportedForm},
      {Format("EXPLAIN ANALYZE CREATE TABLE IF NOT EXISTS c5 WITH ($0 = 1) AS SELECT * FROM tn", P),
       O::kFeatureDisabled, O::kUnsupportedForm, "", "DROP TABLE IF EXISTS c5"},
      {Format("EXPLAIN CREATE MATERIALIZED VIEW IF NOT EXISTS c6 WITH ($0 = 1) AS "
              "SELECT * FROM tn", P), O::kFeatureDisabled, O::kUnsupportedForm},
      {Format("ALTER TABLE IF EXISTS tn SET ($0 = 1)", P),
       O::kFeatureDisabled, O::kUnsupportedForm},
      {Format("ALTER TABLE IF EXISTS tn RESET ($0)", P), O::kFeatureDisabled, O::kUnsupportedForm},
      {Format("ALTER INDEX IF EXISTS tn_v SET ($0 = 1)", P),
       O::kFeatureDisabled, O::kUnsupportedForm},
      {Format("ALTER MATERIALIZED VIEW IF EXISTS mv SET ($0 = 1)", P),
       O::kFeatureDisabled, O::kUnsupportedForm},
      {Format("ALTER TABLE IF EXISTS tnk ADD PRIMARY KEY (a) WITH ($0 = 1)", P),
       O::kFeatureDisabled, O::kUnsupportedForm,
       "", "ALTER TABLE tnk DROP CONSTRAINT IF EXISTS tnk_pkey"},
      {Format("ALTER TABLE IF EXISTS tnk ADD CONSTRAINT tnk_u UNIQUE (a) WITH ($0 = 1)", P),

       O::kFeatureDisabled, O::kUnsupportedForm, "",
       "ALTER TABLE tnk DROP CONSTRAINT IF EXISTS tnk_u"},
      {Format("ALTER TABLE tn ADD COLUMN IF NOT EXISTS c INT UNIQUE WITH ($0 = 1)", P),
       O::kFeatureDisabled,

       O::kUnsupportedForm, "",
       "ALTER TABLE tn DROP COLUMN IF EXISTS c", /* version_can_change= */ true},
      {Format("ALTER TABLE IF EXISTS tn ADD COLUMN c INT UNIQUE WITH ($0 = 1)", P),
       O::kFeatureDisabled,

       O::kUnsupportedForm, "",
       "ALTER TABLE tn DROP COLUMN IF EXISTS c", /* version_can_change= */ true},
      // PostgreSQL checks the storage parameters of an index before it looks for the index.
      {Format("CREATE INDEX IF NOT EXISTS tn_v ON tn (v) WITH ($0 = 1)", P),
       O::kFeatureDisabled, O::kUnsupportedForm},
  };
  ASSERT_NO_FATALS(RunCases(cases, conn_.get(), "yugabyte"));
  // The accepted form stores the value.
  ASSERT_OK(conn_->ExecuteFormat(
      "CREATE TABLE IF NOT EXISTS c1 (k INT, PRIMARY KEY (k ASC) WITH ($0 = 1))", P));
  ASSERT_OK(CheckValue("c1", 1));
}

// PostgreSQL rejects these statements whatever the storage parameter is.
TEST_F(PgBloomFilterPrefixStatementTest, PostgresErrorsComeFirst) {
  ASSERT_OK(CreateObjects());
  ASSERT_OK(conn_->Execute("CREATE TABLE typed OF ct"));
  ASSERT_OK(conn_->Execute("CREATE TABLE ptn1 PARTITION OF ptn FOR VALUES FROM (0) TO (10)"));
  const std::string P = kParam;
  using O = Outcome;
  std::vector<StatementCase> cases = {
      {Format("CREATE FOREIGN TABLE IF NOT EXISTS c8 (a INT PRIMARY KEY WITH ($0 = 1)) SERVER srv",
              P), O::kPg, O::kPg, "not supported on foreign tables"},
      {Format("ALTER TABLE ft ADD COLUMN c INT UNIQUE WITH ($0 = 1)", P), O::kPg, O::kPg,
       "not supported on foreign tables"},
      {Format("ALTER TABLE typed ADD COLUMN c INT UNIQUE WITH ($0 = 1)", P), O::kPg, O::kPg,
       "cannot add column to typed table"},
      {Format("ALTER TABLE ptn1 ADD COLUMN c INT UNIQUE WITH ($0 = 1)", P), O::kPg, O::kPg,
       "cannot add column to a partition"},
      {Format("ALTER TABLE tn ADD COLUMN v INT UNIQUE WITH ($0 = 1)", P), O::kPg, O::kPg,
       "already exists"},
  };
  for (const auto& [table, error] : {std::pair{"ft", "not supported on foreign tables"},
                                     {"vw", "cannot be performed on relation"},
                                     {"nx", "does not exist"}}) {
    for (const auto& constraint : {"PRIMARY KEY", "UNIQUE"}) {
      cases.push_back({Format("ALTER TABLE $0 ADD $1 (a) WITH ($2 = 1)", table, constraint, P),
                       O::kPg, O::kPg, error});
    }
  }
  ASSERT_NO_FATALS(RunCases(cases, conn_.get(), "yugabyte"));
}

// The error about the disabled feature should come before other errors.
TEST_F(PgBloomFilterPrefixStatementTest, SettingOffComesFirst) {
  ASSERT_OK(conn_->Execute("CREATE DATABASE cdb WITH colocation = true"));
  auto conn = ASSERT_RESULT(ConnectToDB("cdb"));
  ASSERT_OK(SetSetting(false, &conn));
  auto before = ASSERT_RESULT(State(&conn, "cdb", WithVersions::kTrue));
  auto s = conn.ExecuteFormat("CREATE TABLE c (k INT, PRIMARY KEY (k ASC) WITH ($0 = 1))", kParam);
  ASSERT_OK(CheckOutcome(s, Outcome::kFeatureDisabled, "", "colocated CREATE TABLE"));
  ASSERT_EQ(ASSERT_RESULT(State(&conn, "cdb", WithVersions::kTrue)), before);
  ASSERT_OK(SetSetting(false, conn_.get()));
  s = conn_->ExecuteFormat("CREATE TABLE c (k INT, PRIMARY KEY (k ASC) WITH ($0 = 'abc'))",
                           kParam);
  ASSERT_OK(CheckOutcome(s, Outcome::kFeatureDisabled, "", "invalid value with the setting off"));
  // A backup restore's session is not a binary upgrade.
  ASSERT_OK(conn_->Execute("SET yb_binary_restore = true"));
  s = conn_->ExecuteFormat("CREATE TABLE c (k INT, PRIMARY KEY (k ASC) WITH ($0 = 1))", kParam);
  ASSERT_OK(CheckOutcome(s, Outcome::kFeatureDisabled, "", "yb_binary_restore"));
}

// Existing tables should not lose the value when the setting is off.
TEST_F(PgBloomFilterPrefixStatementTest, SettingOffKeepsValue) {
  ASSERT_OK(conn_->ExecuteFormat(
      "CREATE TABLE tv (k1 INT, k2 INT, v INT, PRIMARY KEY (k1 ASC, k2 ASC) WITH ($0 = 1))",
      kParam));
  ASSERT_OK(conn_->Execute("INSERT INTO tv VALUES (1, 1, 1)"));
  ASSERT_OK(SetSetting(false, conn_.get()));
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
  ASSERT_OK(CheckOutcome(conn_->ExecuteFormat(create, 1), Outcome::kFeatureDisabled, "", "off"));
  ASSERT_OK(SetSetting(true, conn_.get()));
  ASSERT_OK(conn_->ExecuteFormat(create, 2));
  ASSERT_OK(SetSetting(false, conn_.get()));
  ASSERT_OK(CheckOutcome(conn_->ExecuteFormat(create, 3),
  Outcome::kFeatureDisabled, "", "off again"));
  ASSERT_OK(SetSetting(true, conn_.get()));
  ASSERT_OK(conn_->ExecuteFormat(create, 4));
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

std::string RangeKeyEqualities(int i, int num_columns, std::optional<int> k7) {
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

  Status Flush() {
    RETURN_NOT_OK(WaitForAllIntentsApplied(cluster_.get(), 30s * kTimeMultiplier));
    return cluster_->FlushTablets();
  }

  // Flushes each tserver with its own flag value, so replicas of a tablet have different bloom
  // filters.
  Status FlushWithFlags(const std::vector<bool>& flag_by_tserver) {
    RETURN_NOT_OK(WaitForAllIntentsApplied(cluster_.get(), 30s * kTimeMultiplier));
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
    for (const auto& info : VERIFY_RESULT(RegularDBFileFilters(cluster_.get(), table_id))) {
      result.insert(info.filter_policy_name.empty() ? "none" : info.filter_policy_name);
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
    ASSERT_OK(FlushWithFlags({false, true, true}));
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
        statements.push_back(Format(
            "SELECT * FROM rm WHERE $0", RangeKeyEqualities(i, 9, /* k7= */ std::nullopt)));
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
      if (limit == 1 && IsTsan()) {
        continue;  // Too many requests for the test time limit.
      }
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
    SCHECK(!insert.ok(), IllegalState, "Inserted an existing row");
    SCHECK_STR_CONTAINS(insert.ToString(), "duplicate key value violates unique constraint");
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
      SCHECK_EQ(s.ok(), !deleted, IllegalState, Format("Foreign key check: $0", s));
      if (deleted) {
        SCHECK_STR_CONTAINS(s.ToString(), "violates foreign key constraint");
      }
      RETURN_NOT_OK(conn.Execute("ROLLBACK"));
    }
    // A vector search, which fetches the rows it finds by key.
    const auto search = "SELECT k1, k2, k3 FROM vm ORDER BY emb <-> '[3,2,1]' LIMIT 20";
    result.push_back(Format("$0 -> $1", search, VERIFY_RESULT(conn.FetchAllAsString(search))));
    for (const auto& [table, conflict, other] : std::vector<
             std::tuple<std::string, std::string, std::string>>{
             {"rm", RangeKeyEqualities(kRowsPerBatch + 5, 9, /* k7= */ std::nullopt),
              RangeKeyEqualities(kRowsPerBatch + 6, 9, /* k7= */ std::nullopt)},
             {"rn", RangeKeyEqualities(kRowsPerBatch + 5, 9, /* k7= */ std::nullopt),
              RangeKeyEqualities(kRowsPerBatch + 6, 9, /* k7= */ std::nullopt)},
             {"hm", HashKeyEqualities(kRowsPerBatch + 5),
              HashKeyEqualities(kRowsPerBatch + 6)}}) {
      const auto outcome = VERIFY_RESULT(ConflictOutcome(table, conflict, other));
      SCHECK(outcome.ends_with("; conflict; ") && !outcome.starts_with("conflict"), IllegalState,
             Format("Conflict check on $0: $1", table, outcome));
      result.push_back(Format("conflict check on $0 -> $1", table, outcome));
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
      // Only SST files have bloom filters. Intents of transactions rolled back earlier can stay on
      // a follower for long, but only leaders check conflicts.
      RETURN_NOT_OK(WaitFor([this] {
        return CountIntents(cluster_.get(), [](const auto& peer) {
          return peer->LeaderStatus() != consensus::LeaderStatus::NOT_LEADER;
        }) == 0;
      }, 30s * kTimeMultiplier, "Intents of leaders applied"));
      RETURN_NOT_OK(cluster_->FlushTablets());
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
  Result<std::vector<std::string>> ReadsWithFiltersOff() {
    RETURN_NOT_OK(Flush());
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_use_docdb_aware_bloom_filter) = false;
    RETURN_NOT_OK(RestartCluster());
    auto result = VERIFY_RESULT(RunReads());
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_use_docdb_aware_bloom_filter) = true;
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
      // A tablet has no leader for a while after its leader steps down.
      std::set<TabletId> tablets;
      for (const auto& peer : ListTableActiveTabletPeers(cluster_.get(), table_id)) {
        tablets.insert(peer->tablet_id());
      }
      const auto leaders = ListTableActiveTabletLeadersPeers(cluster_.get(), table_id);
      bool done = leaders.size() == tablets.size();
      for (const auto& peer : leaders) {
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
  ASSERT_NO_FATALS(ExpectSame(phases, ASSERT_RESULT(ReadsWithFiltersOff())));
}

TEST_F(PgBloomFilterPrefixCorrectnessTest, NoWrongResultsOnEachTserver) {
  ASSERT_NO_FATALS(SetUpConn());
  ASSERT_NO_FATALS(Build());
  PhaseReads phases;
  // Leaders on each tserver, whose replicas hold different SST files.
  for (size_t tserver = 0; tserver != NumTabletServers(); ++tserver) {
    ASSERT_OK(MoveLeaders("rm", tserver));
    ASSERT_OK(MoveLeaders("hm", tserver));
    phases.emplace_back(Format("leaders on tserver $0", tserver), ASSERT_RESULT(RunReads()));
  }

  ASSERT_NO_FATALS(ExpectSame(phases, ASSERT_RESULT(ReadsWithFiltersOff())));
}

// The children keep the parent's SST files until they compact.
TEST_F(PgBloomFilterPrefixCorrectnessTest, NoWrongResultsAfterSplit) {
  ASSERT_NO_FATALS(SetUpConn());
  ASSERT_NO_FATALS(Build());
  PhaseReads phases;
  for (const auto& table : {"rm", "hm"}) {
    ASSERT_OK(SplitSingleTabletAndWaitForActiveChildTablets(
        ASSERT_RESULT(GetTableIDFromTableName(table))));
  }
  ASSERT_EQ(ASSERT_RESULT(FilterNames("rm")).size(), 2);
  phases.emplace_back("split", ASSERT_RESULT(RunReads()));
  SetFlag(false);
  phases.emplace_back("split, flag off", ASSERT_RESULT(RunReads()));
  SetFlag(true);
  ASSERT_OK(cluster_->CompactTablets());
  ASSERT_EQ(ASSERT_RESULT(FilterNames("rm")), std::set<std::string>{"DocKeyPrefixFilter.7"});
  ASSERT_EQ(ASSERT_RESULT(FilterNames("hm")), std::set<std::string>{"DocKeyPrefixFilter.3"});
  phases.emplace_back("split children compacted", ASSERT_RESULT(RunReads()));
  ASSERT_NO_FATALS(ExpectSame(phases, ASSERT_RESULT(ReadsWithFiltersOff())));
}

class PgBloomFilterPrefixBootstrapTest : public PgBloomFilterPrefixCorrectnessTest {
 protected:
  void SetUp() override {
    // Otherwise a restarted tserver would get the missing rows from the leader's log or its cache,
    // without a remote bootstrap.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_log_cache_size_limit_mb) = 0;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_log_min_segments_to_retain) = 1;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_log_min_seconds_to_retain) = 0;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_retryable_request_timeout_secs) = 0;
    PgBloomFilterPrefixCorrectnessTest::SetUp();
  }
};

TEST_F(PgBloomFilterPrefixBootstrapTest, NoWrongResultsAfterRemoteBootstrap) {
  ASSERT_NO_FATALS(SetUpConn());
  ASSERT_NO_FATALS(Build());
  PhaseReads phases;
  auto* bootstrapped = cluster_->mini_tablet_server(2);
  const auto bootstrapped_uuid = bootstrapped->fs_manager().uuid();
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
  std::vector<std::unique_ptr<StringWaiterLogSink>> bootstrap_waiters;
  for (const auto& table : {"rm", "hm"}) {
    std::set<TabletId> tablet_ids;
    for (const auto& peer : ListTableActiveTabletPeers(
             cluster_.get(), ASSERT_RESULT(GetTableIDFromTableName(table)))) {
      tablet_ids.insert(peer->tablet_id());
    }
    for (const auto& tablet_id : tablet_ids) {
      bootstrap_waiters.push_back(std::make_unique<StringWaiterLogSink>(
          Format("T $0 P $1: Remote bootstrap for tablet ended successfully", tablet_id,
                 bootstrapped_uuid)));
    }
  }
  ASSERT_OK(bootstrapped->Start());
  for (const auto& waiter : bootstrap_waiters) {
    ASSERT_OK(waiter->WaitFor(60s * kTimeMultiplier));
  }
  ASSERT_OK(MoveLeaders("rm", 2));
  ASSERT_OK(MoveLeaders("hm", 2));
  phases.emplace_back("remote bootstrap", ASSERT_RESULT(RunReads()));
  SetFlag(false);
  phases.emplace_back("remote bootstrap, flag off", ASSERT_RESULT(RunReads()));
  SetFlag(true);

  // A tserver restart, and a compaction.
  ASSERT_OK(cluster_->mini_tablet_server(1)->Restart());
  ASSERT_OK(cluster_->WaitForAllTabletServers());
  ASSERT_OK(MoveLeaders("rm", 1));
  ASSERT_OK(MoveLeaders("hm", 1));
  phases.emplace_back("tserver restart", ASSERT_RESULT(RunReads()));
  ASSERT_OK(cluster_->CompactTablets());
  phases.emplace_back("compacted", ASSERT_RESULT(RunReads()));
  ASSERT_NO_FATALS(ExpectSame(phases, ASSERT_RESULT(ReadsWithFiltersOff())));
}

TEST_F(PgBloomFilterPrefixCorrectnessTest, NoWrongResultsWithoutVariableMode) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_scan_choices_variable_bloom_filter) = false;
  ASSERT_NO_FATALS(SetUpConn());
  ASSERT_NO_FATALS(Build());
  PhaseReads phases;
  phases.emplace_back("built, variable mode off", ASSERT_RESULT(RunReads()));
  ASSERT_NO_FATALS(ExpectSame(phases, ASSERT_RESULT(ReadsWithFiltersOff())));
}

} // namespace yb::pgwrapper
