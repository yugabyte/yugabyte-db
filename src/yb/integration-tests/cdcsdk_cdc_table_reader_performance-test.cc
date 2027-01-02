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

// Layer 14 of the CDC table: reader performance. The walsender's output batching, its skip of
// object locks and what it keeps between commit groups and batches leave what it streams the same.

#include "yb/integration-tests/cdcsdk_cdc_table_system_test_base.h"

namespace yb::cdc {

class CDCSDKCdcTableReaderPerformanceTest : public CDCSDKCdcTableSystemTest {
 public:
  inline static const std::vector<std::string> kRecvlogicalArgs{
      "--option=include-xids=0", "--option=skip-empty-xacts=1"};
  inline static const std::string kFirst =
      "BEGIN\n"
      "table public.t1: INSERT: id[integer]:1 v[text]:'a'\n"
      "COMMIT\n";

  // How long an ACCESS EXCLUSIVE lock on pg_yb_cdc_changes takes: at least as long as another
  // session holds a lock on the table.
  static Result<CoarseMonoClock::Duration> TimeToLockCdcTable(pgwrapper::PGConn& conn) {
    const auto start = CoarseMonoClock::now();
    RETURN_NOT_OK(conn.Execute("BEGIN"));
    RETURN_NOT_OK(conn.ExecuteFormat(
        "LOCK TABLE $0 IN ACCESS EXCLUSIVE MODE", master::kPgYbCdcChangesTableName));
    RETURN_NOT_OK(conn.Execute("COMMIT"));
    return CoarseMonoClock::now() - start;
  }

  // The reader's query of pg_yb_cdc_changes holds, between its planning and its execution, the
  // locks that planning takes. yb_test_sleep_before_executor_start_ms stretches that to kHold, so
  // a lock on the table waits for a reader that takes object locks, as it does for an ordinary
  // session's query. The reader keeps reading windows of commit times, each held that long, so
  // once it has streamed a change it is always inside one.
  void CheckReaderHoldsNoObjectLocks(pgwrapper::PGConn& conn, const std::string& pg_options) {
    const auto kHold = 5s * kTimeMultiplier;
    const auto hold_ms = ToMilliseconds(kHold);

    TestThreadHolder thread_holder;
    thread_holder.AddThreadFunctor([this, hold_ms] {
      auto session = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
      ASSERT_OK(session.ExecuteFormat("SET yb_test_sleep_before_executor_start_ms = $0", hold_ms));
      ASSERT_OK(session.FetchFormat("SELECT count(*) FROM $0", master::kPgYbCdcChangesTableName));
    });
    ASSERT_OK(LoggedWaitFor(
        [&conn]() -> Result<bool> {
          return conn.FetchRow<bool>(Format(
              "SELECT EXISTS (SELECT 1 FROM pg_stat_activity WHERE state = 'active' AND "
              "query = 'SELECT count(*) FROM $0')", master::kPgYbCdcChangesTableName));
        },
        kTimeout, "Wait for the other session's query"));
    // The query is planned, and has its locks, well within this.
    SleepFor(1s * kTimeMultiplier);
    ASSERT_GT(ASSERT_RESULT(TimeToLockCdcTable(conn)), kHold / 2);
    thread_holder.JoinAll();

    const auto out_file = GetTestPath("walsender_held.out");
    auto recvlogical = ASSERT_RESULT(StartRecvlogicalWithArgs(
        "slot2", out_file, kRecvlogicalArgs, "" /* database */,
        Format("$0 -c yb_test_sleep_before_executor_start_ms=$1", pg_options, hold_ms)));
    ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out_file, kFirst)), kFirst);
    // The walsender's next query of the table is planned well within this.
    SleepFor(1s * kTimeMultiplier);
    ASSERT_LT(ASSERT_RESULT(TimeToLockCdcTable(conn)), kHold / 2);
    ASSERT_OK(StopRecvlogical(*recvlogical));
    // The walsender exits once its query wakes up.
    ASSERT_OK(WaitForSlotInactive("slot2"));
  }

  // A walsender that reads the CDC table takes no object locks, so it holds back no DDL while it
  // streams, and streams the changes around the DDLs. pg_options is the walsender's PGOPTIONS.
  void TestStreamsWithoutObjectLocks(pgwrapper::PGConn& conn, const std::string& pg_options) {
    ASSERT_OK(CreateTextSlot(conn, "slot2"));
    ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (1, 'a')"));
    ASSERT_NO_FATALS(CheckReaderHoldsNoObjectLocks(conn, pg_options));

    const auto out_file = GetTestPath("walsender.out");
    auto recvlogical = ASSERT_RESULT(StartRecvlogicalWithArgs(
        "slot1", out_file, kRecvlogicalArgs, "" /* database */, pg_options));
    ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out_file, kFirst)), kFirst);

    const auto ddl_start = CoarseMonoClock::now();
    ASSERT_OK(conn.Execute("ALTER TABLE t1 ADD COLUMN c INT"));
    ASSERT_LT(CoarseMonoClock::now() - ddl_start, 10s * kTimeMultiplier);
    ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (2, 'b', 2)"));
    ASSERT_OK(conn.Execute("BEGIN"));
    ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (3, 'c', 3)"));
    ASSERT_OK(conn.Execute("ALTER TABLE t1 DROP COLUMN c"));
    ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (4, 'd')"));
    ASSERT_OK(conn.Execute("COMMIT"));
    // The CDC table has the value of c that row 3 was inserted with, which the walsender decodes
    // with the catalog from before the column was dropped.
    const auto t1_filter = ASSERT_RESULT(TableFilter("t1"));
    ASSERT_OK(WaitForChanges(conn, 4, t1_filter));
    ASSERT_EQ(
        ASSERT_RESULT(conn.FetchAllAsString(Format(
            "SELECT COALESCE(($0)::text, 'null') FROM $1 WHERE $2 AND ($3)::int = 3",
            Int32Value("after", 3 /* c */), master::kPgYbCdcChangesTableName, t1_filter,
            Int32Value("after", kIdAttnum)))),
        "3");
    const std::string kAll =
        kFirst +
        "BEGIN\n"
        "table public.t1: INSERT: id[integer]:2 v[text]:'b' c[integer]:2\n"
        "COMMIT\n"
        "BEGIN\n"
        "table public.t1: INSERT: id[integer]:3 v[text]:'c' c[integer]:3\n"
        "table public.t1: INSERT: id[integer]:4 v[text]:'d'\n"
        "COMMIT\n";
    ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out_file, kAll)), kAll);
    ASSERT_NO_FATALS(ExpectNoMoreOutput(out_file, kAll));

    ASSERT_OK(StopRecvlogical(*recvlogical));
  }
};

// The CDC table's test flag puts the walsender on the reader with yb_use_table_based_cdc off.
TEST_F(CDCSDKCdcTableReaderPerformanceTest, WalsenderStreamsWithoutObjectLocks) {
  auto conn = ASSERT_RESULT(SetUpStreamedTable());
  ASSERT_NO_FATALS(TestStreamsWithoutObjectLocks(conn, "" /* pg_options */));
}

// A walsender that reads the CDC table because the session sets yb_use_table_based_cdc.
TEST_F(CDCSDKCdcTableReaderPerformanceTest, WalsenderStreamsWithUseTableBasedCdc) {
  auto conn = ASSERT_RESULT(SetUpStreamedTable());
  // PGOPTIONS reaches the walsender's backend.
  ASSERT_STR_CONTAINS(
      ASSERT_RESULT(
          RecvlogicalError("slot1", kRecvlogicalArgs, "-c yb_use_table_based_cdc=bogus")),
      "yb_use_table_based_cdc");
  ASSERT_NO_FATALS(TestStreamsWithoutObjectLocks(conn, "-c yb_use_table_based_cdc=on"));
}

// The walsender sends the records of a batch before it flushes, by default and with
// yb_walsender_records_per_flush above 1. The output is the same as with a flush after each record.
// Each insert is its own commit group, so a batch holds many of them.
TEST_F(CDCSDKCdcTableReaderPerformanceTest, WalsenderBatchesOutput) {
  auto conn = ASSERT_RESULT(SetUpStreamedTable());
  ASSERT_OK(CreateTextSlot(conn, "slot2"));
  ASSERT_OK(CreateTextSlot(conn, "slot3"));
  constexpr int kRows = 500;
  std::string expected;
  for (int i = 1; i <= kRows; ++i) {
    ASSERT_OK(conn.ExecuteFormat("INSERT INTO t1 VALUES ($0, 'a')", i));
    expected += Format(
        "BEGIN\ntable public.t1: INSERT: id[integer]:$0 v[text]:'a'\nCOMMIT\n", i);
  }
  ASSERT_OK(WaitForChanges(conn, kRows, ASSERT_RESULT(TableFilter("t1"))));

  const std::pair<std::string, std::string> kSlotOptions[] = {
      {"slot1", ""},
      {"slot2", "-c yb_walsender_records_per_flush=1"},
      {"slot3", "-c yb_walsender_records_per_flush=100"}};
  for (const auto& [slot, pg_options] : kSlotOptions) {
    SCOPED_TRACE(slot + " " + pg_options);
    const auto out_file = GetTestPath(slot + ".out");
    auto recvlogical = ASSERT_RESULT(StartRecvlogicalWithArgs(
        slot, out_file, kRecvlogicalArgs, "" /* database */, pg_options));
    ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out_file, expected)), expected);
    ASSERT_NO_FATALS(ExpectNoMoreOutput(out_file, expected));
    ASSERT_OK(StopRecvlogical(*recvlogical));
  }
}

// The commit groups of a batch are decoded in one transaction, and the images of a batch are parsed
// into the protobufs of the one before. The output is the same when a group's columns and the
// length of its values differ from the last one's, when a DDL or the size of the values ends the
// transaction within a batch, and when the backlog takes many batches.
TEST_F(CDCSDKCdcTableReaderPerformanceTest, WalsenderReusesTransactionAndImages) {
  auto conn = ASSERT_RESULT(SetUpStreamedTable());
  ASSERT_OK(CreateTextSlot(conn, "slot2"));
  constexpr int kRows = 240;
  constexpr int kFirstRowWithC = 120;
  // 80 of these are several times the memory that the decoder's transaction may hold.
  const std::string wide(50000, 'w');
  std::string expected;
  for (int i = 1; i <= kRows; ++i) {
    if (i == kFirstRowWithC) {
      ASSERT_OK(conn.Execute("ALTER TABLE t1 ADD COLUMN c INT"));
    }
    const auto value = i % 3 == 0 ? "null" : Format("'$0'", i % 3 == 1 ? wide : "a");
    const bool has_c = i >= kFirstRowWithC;
    ASSERT_OK(conn.ExecuteFormat(
        "INSERT INTO t1 VALUES ($0, $1$2)", i, value, has_c ? Format(", $0", i) : ""));
    expected += Format(
        "BEGIN\ntable public.t1: INSERT: id[integer]:$0 v[text]:$1$2\nCOMMIT\n", i, value,
        has_c ? Format(" c[integer]:$0", i) : "");
  }
  ASSERT_OK(WaitForChanges(conn, kRows, ASSERT_RESULT(TableFilter("t1"))));

  const std::pair<std::string, std::string> kSlotOptions[] = {
      {"slot1", ""},
      {"slot2", "-c yb_test_cdc_table_reader_batch_rows=7"}};
  for (const auto& [slot, pg_options] : kSlotOptions) {
    SCOPED_TRACE(slot + " " + pg_options);
    const auto out_file = GetTestPath(slot + ".out");
    auto recvlogical = ASSERT_RESULT(StartRecvlogicalWithArgs(
        slot, out_file, kRecvlogicalArgs, "" /* database */, pg_options));
    // Not ASSERT_EQ, which would print megabytes.
    ASSERT_TRUE(ASSERT_RESULT(WaitForOutput(out_file, expected)) == expected);
    SleepFor(3s * kTimeMultiplier);
    ASSERT_TRUE(ASSERT_RESULT(ReadOutput(out_file)) == expected);
    ASSERT_OK(StopRecvlogical(*recvlogical));
  }
}

// A walsender that is behind skips periods of more than a second without changes, which it does not
// read in windows of the usual length, and streams every change around them in order.
TEST_F(CDCSDKCdcTableReaderPerformanceTest, WalsenderSkipsQuietPeriods) {
  auto conn = ASSERT_RESULT(SetUpStreamedTable());
  std::string expected;
  int id = 0;
  for (const auto quiet : {0ms, 2500ms, 4000ms, 9000ms, 17000ms, 1200ms}) {
    SleepFor(quiet);
    for (int i = 0; i < 3; ++i) {
      ASSERT_OK(conn.ExecuteFormat("INSERT INTO t1 VALUES ($0, 'a')", ++id));
      expected += Format(
          "BEGIN\ntable public.t1: INSERT: id[integer]:$0 v[text]:'a'\nCOMMIT\n", id);
    }
  }
  // The walsender starts behind a quiet period too, up to the safe time.
  SleepFor(5s);
  ASSERT_OK(WaitForChanges(conn, id, ASSERT_RESULT(TableFilter("t1"))));

  const auto out_file = GetTestPath("walsender.out");
  auto recvlogical = ASSERT_RESULT(StartRecvlogicalWithArgs(
      "slot1", out_file, kRecvlogicalArgs, "" /* database */, "" /* pg_options */));
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out_file, expected)), expected);

  ASSERT_OK(conn.ExecuteFormat("INSERT INTO t1 VALUES ($0, 'a')", ++id));
  expected += Format(
      "BEGIN\ntable public.t1: INSERT: id[integer]:$0 v[text]:'a'\nCOMMIT\n", id);
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out_file, expected)), expected);
  ASSERT_NO_FATALS(ExpectNoMoreOutput(out_file, expected));
  ASSERT_OK(StopRecvlogical(*recvlogical));
}

}  // namespace yb::cdc
