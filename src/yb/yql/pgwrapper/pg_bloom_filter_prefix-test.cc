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

// Tests of reads and of the bloom filters that the yb_bloom_filter_prefix_columns storage parameter
// asks for. See pg_bloom_filter_prefix_ddl-test.cc for the statements that set it.

#include <optional>
#include <set>
#include <string>
#include <vector>

#include "yb/consensus/consensus.h"

#include "yb/gutil/strings/join.h"

#include "yb/integration-tests/mini_cluster.h"

#include "yb/rocksdb/db.h"
#include "yb/rocksdb/statistics.h"
#include "yb/rocksdb/util/testutil.h"

#include "yb/tablet/tablet.h"
#include "yb/tablet/tablet_peer.h"

#include "yb/tserver/mini_tablet_server.h"

#include "yb/util/flags.h"
#include "yb/util/logging_test_util.h"
#include "yb/util/scope_exit.h"
#include "yb/util/strongly_typed_bool.h"
#include "yb/util/test_macros.h"
#include "yb/util/tsan_util.h"
#include "yb/util/backoff_waiter.h"

#include "yb/yql/pgwrapper/pg_bloom_filter_prefix_test_util.h"
#include "yb/yql/pgwrapper/pg_tablet_split_test_base.h"
#include "yb/yql/pgwrapper/pg_test_utils.h"
#include "yb/yql/pgwrapper/libpq_utils.h"

using namespace std::literals;

DECLARE_bool(use_docdb_aware_bloom_filter);
DECLARE_bool(TEST_skip_post_split_compaction);
DECLARE_bool(enable_automatic_tablet_splitting);
DECLARE_bool(ysql_enable_packed_row);

namespace yb::pgwrapper {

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

// ------------------------------------------------------------------------------------------------
// The bloom filter key and mode a read uses, on a mini cluster.
// ------------------------------------------------------------------------------------------------

YB_STRONGLY_TYPED_BOOL(FlushFiles);
YB_STRONGLY_TYPED_BOOL(SameAsFlagOff);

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
};

// With the flag off, reads don't check bloom filters of DocKeyPrefixFilter.<k> SST files.
TEST_F(PgBloomFilterPrefixReadTest, FlagOff) {
  ASSERT_OK(CreateTable("n3", kRangeKey, 3));
  ASSERT_OK(WriteFiles("n3", 4));
  SetFlag(false);
  auto n3 = ASSERT_RESULT(Counters("n3", AbsentPointLookups("n3")));
  ASSERT_EQ(n3.first, 0);
  ASSERT_EQ(ASSERT_RESULT(conn_->FetchRow<PGUint64>(
                "SELECT COUNT(*) FROM n3 WHERE k1 = 0 AND k2 IN (1, 2) AND k3 = 5")), 2);

  // Turned on again at run time, without a restart.
  SetFlag(true);
  ASSERT_GT(ASSERT_RESULT(Counters("n3", AbsentPointLookups("n3"))).second, 0);
}

// The scan only fixes 2 columns, so it can check DocKeyPrefixFilter.2, but not
// DocKeyPrefixFilter.3.
TEST_F(PgBloomFilterPrefixReadTest, MixedFilesScan) {
  ASSERT_OK(CreateTable("n2", kRangeKey, 2));
  ASSERT_OK(CreateTable("n3", kRangeKey, 3));
  ASSERT_OK(CreateTable("ref", kRangeKey, std::nullopt));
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
    const auto rows = "SELECT * FROM $0 WHERE k1 = 0 AND k2 = 1 ORDER BY k3, k4";
    ASSERT_EQ(ASSERT_RESULT(conn_->FetchAllAsString(Format(rows, table))),
              ASSERT_RESULT(conn_->FetchAllAsString(Format(rows, "ref"))));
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
      const std::string& table, const std::string& key, std::optional<int> value,
      FlushFiles flush) -> Status {
    RETURN_NOT_OK(CreateTable(table, key, value));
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

  ASSERT_OK(create_and_load("s_none", kRangeKey, std::nullopt, FlushFiles::kTrue));
  ASSERT_OK(create_and_load("s2", kRangeKey, 2, FlushFiles::kTrue));
  ASSERT_OK(create_and_load("s3", kRangeKey, 3, FlushFiles::kTrue));
  // The SST files were written while the flag was off, so they have DocKeyV3Filter.
  SetFlag(false);
  ASSERT_OK(create_and_load("s3_flag_off", kRangeKey, 3, FlushFiles::kTrue));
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

  ASSERT_OK(create_and_load("h_none", kHashKey, std::nullopt, FlushFiles::kTrue));
  ASSERT_OK(create_and_load("h2", kHashKey, 2, FlushFiles::kTrue));
  ASSERT_OK(create_and_load("h3", kHashKey, 3, FlushFiles::kTrue));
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
  ASSERT_OK(create_and_load("s_memtable", kRangeKey, 3, FlushFiles::kFalse));
  ASSERT_NO_FATALS(check(
      "s_memtable", "k1 IN (0, 1) AND k2 IN (0, 1) AND k3 IN ($0)", 0, SameAsFlagOff::kFalse));
}

// The flag should not affect reads of tables without the parameter.
TEST_F(PgBloomFilterPrefixReadTest, CountersUnchangedWithoutParameter) {
  ASSERT_OK(CreateTable("t", kRangeKey, std::nullopt));
  ASSERT_OK(CreateTable("h", kHashKey, std::nullopt));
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

  // The read should check each SST file at most once for each key, and exclude almost all of them.
  // Without keys, it should not check any.
  Status CheckUseful(const std::string& table, const std::string& condition, int keys) {
    const auto statement = Format("SELECT * FROM $0 WHERE $1", table, condition);
    const auto [checked, useful] = VERIFY_RESULT(Counters(table, {statement}));
    LOG(INFO) << "scan " << statement << ": checked " << checked << ", useful " << useful;
    SCHECK_EQ(checked > 0, keys > 0, IllegalState, statement);
    SCHECK_LE(checked, static_cast<uint64_t>(kInListFiles * keys), IllegalState, statement);
    SCHECK_GE(useful * 100, checked * 95, IllegalState, statement);
    return Status::OK();
  }
};

// Which reads can check a bloom filter over the first 3 columns, or 2 and 4 for two of the tables.
TEST_F(PgBloomFilterPrefixEqualityInListTest, ReadsSkipFiles) {
  ASSERT_OK(Reconnect());
  ASSERT_OK(CreateTable("r3", kRangeKey, 3));
  ASSERT_OK(CreateTable("s3", kRangeKey, 3));
  ASSERT_OK(CreateTable("s_none", kRangeKey, std::nullopt));
  ASSERT_OK(CreateTable("h2", kHashKey, 2));
  ASSERT_OK(CreateTable("h3", kHashKey, 3));
  ASSERT_OK(CreateTable("h4", kHashKey, 4));
  ASSERT_OK(LoadEvery({"r3", "h2", "h3", "h4"}));
  ASSERT_OK(LoadSplit({"s3", "s_none"}));
  ASSERT_EQ(ASSERT_RESULT(Files("r3")),
            std::vector<std::string>(kInListFiles, Expected("DocKeyPrefixFilter.3")));
  struct Case {
    std::string table;
    std::string condition;
    // How many bloom filter keys the read uses.
    int keys;
  };
  for (const auto& c : std::vector<Case>{
           {"r3", "k1 = 2 AND k2 = 3 AND k3 = 5 AND k4 = 1", 1},
           // The equality on k1 is only in the scan bounds, but the key should also include k1.
           {"r3", "k1 = 2 AND k2 IN (1, 3) AND k3 IN (1, 3, 5)", 6},
           {"r3", "k1 = 2 AND k2 = 3 AND k3 IN (1, 3, 5)", 3},
           {"s3", "k1 = 2 AND k2 IN (1, 3) AND k3 IN (1, 3, 5)", 6},
           {"s3", "k1 = 2 AND k2 = 3 AND k3 IN (1, 3, 5)", 3},
           // The scan fixes one column less than the bloom filter covers.
           {"h3", "k1 = 2 AND k2 = 3 AND k3 >= 0 AND k3 < 5", 0},
           {"h2", "k1 = 2 AND k2 IN (7, 8) AND k3 = 4", 2}}) {
    ASSERT_OK(CheckUseful(c.table, c.condition, c.keys));
  }
  for (const auto& batch : {"on", "off"}) {
    ASSERT_OK(conn_->ExecuteFormat("SET yb_enable_hash_batch_in = $0", batch));
    ASSERT_OK(CheckUseful("h4", "k1 = 2 AND k2 = 3 AND k3 = 4 AND k4 IN (13, 15, 17)", 3));
  }
  // DocKeyV3Filter can exclude SST files without k1 = 2.
  ASSERT_GT(ASSERT_RESULT(Counters("s_none", {
      "SELECT * FROM s_none WHERE k1 = 2 AND k2 IN (1, 3) AND k3 IN (1, 3, 5)"})).second, 0);
}

// If the rows of a batched fetch share fewer columns than the bloom filter covers, we should check
// the key of each row.
TEST_F(PgBloomFilterPrefixEqualityInListTest, BatchedFetchByKey) {
  ASSERT_OK(Reconnect());
  ASSERT_OK(CreateTable("n3", kRangeKey, 3));
  ASSERT_OK(conn_->Execute("CREATE INDEX n3_v ON n3 (v)"));
  ASSERT_OK(WriteFiles("n3", 4));
  // These rows are in 4 SST files and only share k1.
  const auto statement = "SELECT * FROM n3 WHERE v IN (5, 105, 205, 305)";
  ASSERT_GT(ASSERT_RESULT(Counters("n3", {statement})).second, 0);
  ASSERT_EQ(ASSERT_RESULT(conn_->FetchAllAsString(Format("$0 ORDER BY v", statement))),
            "0, 0, 5, 5, 5; 0, 1, 5, 105, 105; 0, 2, 5, 205, 205; 0, 3, 5, 305, 305");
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
  ASSERT_OK(CreateTable("r3", kRangeKey, 3));
  ASSERT_OK(CreateSplitTable(
      "r3s", kRangeKey, 3,
      "SPLIT AT VALUES ((1), (2, 1, 2, 5), (2, 2, 4), (2, 3, 2, 15), (2, 3, 5), (3, 1))"));
  ASSERT_OK(CreateTable("dk2", "k1 ASC, k2 DESC, k3 ASC, k4 ASC", 3));
  ASSERT_OK(CreateTable("dk13", "k1 DESC, k2 ASC, k3 DESC, k4 DESC", 3));
  ASSERT_OK(CreateSplitTable("h3", "(k1) HASH, k2 ASC, k3 ASC, k4 ASC", 3, "SPLIT INTO 3 TABLETS"));
  ASSERT_OK(CreateSplitTable("h4", "(k1, k2) HASH, k3 ASC, k4 ASC", 4, "SPLIT INTO 2 TABLETS"));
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

YB_STRONGLY_TYPED_BOOL(FlagForUpdate);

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
  ASSERT_OK(CreateTable("t", "k1 ASC, k2 ASC, k3 ASC", 2));
  ASSERT_OK(conn_->Execute(
      "INSERT INTO t SELECT i / 100, i / 10 % 10, i % 10, 0, i FROM generate_series(0, 999) i"));
  ASSERT_OK(Flush());
  int row = 100;
  auto expected_files = ASSERT_RESULT(Files("t"));
  for (bool flag : {false, true}) {
    row += 111;
    const auto key = Format("k1 = $0 AND k2 = $1 AND k3 = $2", row / 100, row / 10 % 10, row % 10);
    const auto update = Format("UPDATE t SET v = v + 1000 WHERE $0", key);
    ASSERT_EQ(ASSERT_RESULT(LockAfterConcurrentUpdate(
                  "t", update, Format("SELECT v FROM t WHERE $0 FOR UPDATE", key),
                  FlagForUpdate(flag))),
              "conflict") << flag;
    // Another row doesn't have a conflict.
    ASSERT_EQ(ASSERT_RESULT(LockAfterConcurrentUpdate(
                  "t", update, "SELECT v FROM t WHERE k1 = 9 AND k2 = 8 AND k3 = 7 FOR UPDATE",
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
  ASSERT_OK(CreateTable("none", kRangeKey, std::nullopt));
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

} // namespace yb::pgwrapper
