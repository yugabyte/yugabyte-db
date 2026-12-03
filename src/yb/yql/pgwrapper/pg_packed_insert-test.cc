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

#include "yb/util/logging_test_util.h"
#include "yb/util/scope_exit.h"
#include "yb/util/test_thread_holder.h"
#include "yb/util/tsan_util.h"

#include "yb/yql/pgwrapper/pg_tablet_split_test_base.h"

DECLARE_bool(TEST_pause_perform_with_packed_rows);
DECLARE_bool(ysql_enable_packed_row);
DECLARE_bool(ysql_pack_inserted_value);
DECLARE_uint64(ysql_packed_row_size_limit);
DECLARE_bool(ysql_use_packed_row_v2);

using namespace std::literals;

namespace yb::pgwrapper {

// kNone and kNoneV2 disable packed rows in DocDB, so the tserver writes the columns of the rows
// that pggate packed with V1 and V2 respectively.
YB_DEFINE_ENUM(PackingMode, (kNone)(kNoneV2)(kV1)(kV2));

class PgPackedInsertTest : public PgTabletSplitTestBase,
                           public testing::WithParamInterface<PackingMode>  {
 protected:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_pack_inserted_value) = true;
    auto param = GetParam();
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_packed_row) =
        param == PackingMode::kV1 || param == PackingMode::kV2;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_use_packed_row_v2) =
        param == PackingMode::kNoneV2 || param == PackingMode::kV2;
    PgTabletSplitTestBase::SetUp();
  }

  // Checks that t holds keys [1, num_rows] with value -key. Point lookups find a row only in the
  // tablet its key belongs to.
  static void CheckRows(PGConn& conn, int num_rows) {
    ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int64_t>("SELECT COUNT(*) FROM t")), num_rows);
    for (int key = 1; key <= num_rows; ++key) {
      ASSERT_EQ(
          ASSERT_RESULT(conn.FetchRow<int32_t>(Format("SELECT value FROM t WHERE key = $0", key))),
          -key);
    }
  }
};

TEST_P(PgPackedInsertTest, Simple) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute(
      "CREATE TABLE t (key INT PRIMARY KEY, ivalue INT, tvalue TEXT) SPLIT INTO 1 TABLETS"));

  ASSERT_OK(conn.Execute(
      "INSERT INTO t VALUES (1, -1, 'one'), (2, -2, NULL), (3, -3, 'three')"));

  auto rows = ASSERT_RESULT(conn.FetchAllAsString("SELECT * FROM t ORDER BY key"));
  ASSERT_EQ(rows, "1, -1, one; 2, -2, NULL; 3, -3, three");
}

TEST_P(PgPackedInsertTest, Types) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute(
      "CREATE TABLE t (key INT PRIMARY KEY, i2 SMALLINT, i8 BIGINT, f4 REAL, f8 DOUBLE PRECISION, "
      "b BOOL, n NUMERIC, ts TIMESTAMP, ba BYTEA, t TEXT) SPLIT INTO 1 TABLETS"));
  ASSERT_OK(conn.Execute(
      "INSERT INTO t VALUES "
      "(1, -2, 3000000000, 1.5, -2.25, true, 12.345, '2026-01-02 03:04:05', '\\x0102', 'one'), "
      "(2, NULL, NULL, NULL, NULL, false, NULL, NULL, NULL, NULL)"));
  ASSERT_EQ(
      ASSERT_RESULT(conn.FetchAllAsString(
          "SELECT key, i2, i8, f4, f8, b::TEXT, n::TEXT, ts::TEXT, ba::TEXT, t "
          "FROM t ORDER BY key")),
      "1, -2, 3000000000, 1.5, -2.25, true, 12.345, 2026-01-02 03:04:05, \\x0102, one; "
      "2, NULL, NULL, NULL, NULL, false, NULL, NULL, NULL, NULL");
}

// A row over the packed row size limit is written partly or fully column by column.
TEST_P(PgPackedInsertTest, LargeRow) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_packed_row_size_limit) = 64;
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute(
      "CREATE TABLE t (key INT PRIMARY KEY, ivalue INT, tvalue TEXT) SPLIT INTO 1 TABLETS"));
  ASSERT_OK(conn.Execute(
      "INSERT INTO t VALUES (1, -1, repeat('a', 100)), (2, NULL, repeat('b', 10))"));
  ASSERT_EQ(
      ASSERT_RESULT(conn.FetchAllAsString(
          "SELECT key, ivalue, length(tvalue), left(tvalue, 1) FROM t ORDER BY key")),
      "1, -1, 100, a; 2, NULL, 10, b");
}

// A value column with a non-C collation is stored without a collation sort key, as is.
TEST_P(PgPackedInsertTest, NonCCollation) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute(
      "CREATE TABLE t (key INT PRIMARY KEY, value TEXT COLLATE \"en-US-x-icu\") "
      "SPLIT INTO 1 TABLETS"));
  ASSERT_OK(conn.Execute("INSERT INTO t VALUES (1, 'b'), (2, 'A'), (3, 'a')"));
  ASSERT_EQ(
      ASSERT_RESULT(conn.FetchAllAsString("SELECT key, value FROM t ORDER BY value, key")),
      "3, a; 2, A; 1, b");
}

TEST_P(PgPackedInsertTest, HashTablets) {
  constexpr int kNumRows = 500;
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t (key INT PRIMARY KEY, value INT) SPLIT INTO 4 TABLETS"));
  ASSERT_OK(conn.ExecuteFormat(
      "INSERT INTO t SELECT i, -i FROM generate_series(1, $0) AS i", kNumRows));
  ASSERT_NO_FATALS(CheckRows(conn, kNumRows));
}

TEST_P(PgPackedInsertTest, RangeTablets) {
  constexpr int kNumRows = 300;
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute(
      "CREATE TABLE t (key INT, value INT, PRIMARY KEY (key ASC)) "
      "SPLIT AT VALUES ((100), (200))"));
  ASSERT_OK(conn.ExecuteFormat(
      "INSERT INTO t SELECT i, -i FROM generate_series(1, $0) AS i", kNumRows));
  ASSERT_NO_FATALS(CheckRows(conn, kNumRows));
}

// A part of a split insert that fails in one tablet fails the whole statement.
TEST_P(PgPackedInsertTest, DuplicateKeyInOneTablet) {
  constexpr int kNumRows = 500;
  constexpr int kExistingKey = 400;
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute(
      "CREATE TABLE t (key INT, value INT, PRIMARY KEY (key ASC)) SPLIT AT VALUES ((200))"));
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO t VALUES ($0, $1)", kExistingKey, -kExistingKey));
  auto status = conn.ExecuteFormat(
      "INSERT INTO t SELECT i, -i FROM generate_series(1, $0) AS i", kNumRows);
  ASSERT_NOK(status);
  ASSERT_STR_CONTAINS(status.ToString(), "duplicate key value violates unique constraint");
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int64_t>("SELECT COUNT(*) FROM t")), 1);
}

// The tablet is split after pggate sent the rows, but before the tserver routed them.
TEST_P(PgPackedInsertTest, SplitDuringInsert) {
  constexpr int kNumRows = 500;
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t (key INT PRIMARY KEY, value INT) SPLIT INTO 1 TABLETS"));
  const auto table_id = ASSERT_RESULT(GetTableIDFromTableName("t"));
  // Data to split the tablet by.
  ASSERT_OK(conn.ExecuteFormat(
      "INSERT INTO t SELECT i, -i FROM generate_series($0, $1) AS i", kNumRows + 1, 2 * kNumRows));
  ASSERT_OK(cluster_->FlushTablets());

  {
    auto insert_conn = ASSERT_RESULT(Connect());
    StringWaiterLogSink pause_waiter("Pausing due to flag TEST_pause_perform_with_packed_rows");
    TestThreadHolder threads;
    // Declared after threads, so the insert is resumed before they are joined.
    auto resume_on_exit = ScopeExit([] {
      ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_perform_with_packed_rows) = false;
    });
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_perform_with_packed_rows) = true;
    threads.AddThreadFunctor([&insert_conn, num_rows = kNumRows] {
      ASSERT_OK(insert_conn.ExecuteFormat(
          "INSERT INTO t SELECT i, -i FROM generate_series(1, $0) AS i", num_rows));
    });
    ASSERT_OK(pause_waiter.WaitFor(60s * kTimeMultiplier));
    ASSERT_OK(SplitSingleTabletAndWaitForActiveChildTablets(table_id));
  }

  ASSERT_NO_FATALS(CheckRows(conn, 2 * kNumRows));
}

std::string PackingModeToString(const testing::TestParamInfo<PackingMode>& param_info) {
  return AsString(param_info.param);
}

INSTANTIATE_TEST_SUITE_P(
    PackingMode, PgPackedInsertTest, ::testing::ValuesIn(kPackingModeArray),
    PackingModeToString);

}  // namespace yb::pgwrapper
