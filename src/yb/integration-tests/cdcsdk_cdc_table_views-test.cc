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

// What postgres shows of a slot that is streamed from the CDC table: pg_replication_slots,
// pg_stat_replication, pg_stat_replication_slots and yb_cdc_safe_time().

#include "yb/integration-tests/cdcsdk_cdc_table_system_test_base.h"

DECLARE_uint32(ysql_yb_cdc_table_slot_stats_report_interval_ms);

namespace yb::cdc {

class CDCSDKCdcTableViewsTest : public CDCSDKCdcTableSystemTest {
 public:
  void SetUp() override {
    CDCSDKCdcTableSystemTest::SetUp();
    // 15 s by default. Short, so that what the walsender reports follows what a test does.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_yb_cdc_table_slot_stats_report_interval_ms) = 1000;
  }

  // Far above the lag of a client that keeps up, and far below what a test waits for a lag to
  // grow to.
  static inline const MonoDelta kSmallLag = 10s * kTimeMultiplier;

  // A column of the slot's row of the view, as text. NULL as "NULL".
  Result<std::string> SlotColumn(
      pgwrapper::PGConn& conn, const std::string& view, const std::string& column,
      const std::string& slot_name = "slot1") {
    return conn.FetchRow<std::string>(Format(
        "SELECT COALESCE(($0)::text, 'NULL') FROM $1 WHERE slot_name = '$2'", column, view,
        slot_name));
  }

  Status WaitForSlotActive(pgwrapper::PGConn& conn, bool active) {
    return LoggedWaitFor(
        [&]() -> Result<bool> {
          return VERIFY_RESULT(SlotColumn(conn, "pg_replication_slots", "active")) ==
                 (active ? "true" : "false");
        },
        kTimeout, Format("Wait for the slot to be $0", active ? "active" : "inactive"));
  }

  // A numeric expression over the only row of pg_stat_replication.
  Result<double> StatReplication(pgwrapper::PGConn& conn, const std::string& expression) {
    return conn.FetchRow<double>(
        Format("SELECT ($0)::float8 FROM pg_stat_replication", expression));
  }

  Result<int64_t> TotalTxns(pgwrapper::PGConn& conn) {
    return conn.FetchRow<int64_t>(
        "SELECT total_txns FROM pg_stat_replication_slots WHERE slot_name = 'slot1'");
  }

  // Inserts each row in a transaction of its own.
  Status InsertRowsOneByOne(pgwrapper::PGConn& conn, int first_id, int last_id) {
    for (int id = first_id; id <= last_id; ++id) {
      RETURN_NOT_OK(conn.ExecuteFormat("INSERT INTO t1 VALUES ($0, 'a')", id));
    }
    return Status::OK();
  }
};

// pg_replication_slots says whether a walsender has the slot from the slot's lock, and shows the
// internal stream that is polled for the slot.
TEST_F(CDCSDKCdcTableViewsTest, ReplicationSlots) {
  auto conn = ASSERT_RESULT(SetUpStreamedTable());
  const auto view = "pg_replication_slots";
  const auto internal_stream_id = ASSERT_RESULT(InternalStream())->StreamId().ToString();
  ASSERT_NE(internal_stream_id, ASSERT_RESULT(StreamOfSlot("slot1")).ToString());

  ASSERT_EQ(ASSERT_RESULT(SlotColumn(conn, view, "active")), "false");
  ASSERT_EQ(ASSERT_RESULT(SlotColumn(conn, view, "active_pid")), "NULL");
  ASSERT_EQ(ASSERT_RESULT(SlotColumn(conn, view, "wal_status")), "reserved");
  ASSERT_EQ(ASSERT_RESULT(SlotColumn(conn, view, "yb_stream_id")), internal_stream_id);
  ASSERT_EQ(ASSERT_RESULT(SlotColumn(conn, view, "yb_lsn_type")), "HYBRID_TIME");
  ASSERT_EQ(ASSERT_RESULT(SlotColumn(conn, view, "plugin")), "test_decoding");
  ASSERT_EQ(ASSERT_RESULT(SlotColumn(conn, view, "slot_type")), "logical");

  Client client{"slot1"};
  ASSERT_OK(StartClient(&client));
  ASSERT_OK(WaitForSlotActive(conn, true));
  // The pid is that of the walsender, once it has reported.
  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> {
        const auto pid = VERIFY_RESULT(SlotColumn(conn, view, "active_pid"));
        return pid != "NULL" &&
               pid == VERIFY_RESULT(conn.FetchRow<std::string>(
                          "SELECT pid::text FROM pg_stat_replication"));
      },
      kTimeout, "Wait for the pid of the walsender"));

  // The position follows what the client confirms.
  const auto restart_lsn_before = ASSERT_RESULT(ConfirmedFlush(conn, "slot1"));
  ASSERT_OK(InsertRows(conn, "t1", 1, 10));
  ASSERT_OK(WaitForAllStreamed(conn, "t1", &client, kTimeout));
  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> {
        return VERIFY_RESULT(ConfirmedFlush(conn, "slot1")) > restart_lsn_before;
      },
      kTimeout, "Wait for the confirmed position to move"));
  ASSERT_EQ(ASSERT_RESULT(SlotColumn(conn, view, "yb_stream_id")), internal_stream_id);

  KillClient(&client, SIGINT);
  ASSERT_OK(WaitForSlotActive(conn, false));
  ASSERT_EQ(ASSERT_RESULT(SlotColumn(conn, view, "active_pid")), "NULL");

  // A walsender that is killed lets go of the lock too.
  ASSERT_OK(StartClient(&client));
  ASSERT_OK(WaitForSlotActive(conn, true));
  KillClient(&client, SIGKILL);
  ASSERT_OK(WaitForSlotActive(conn, false));
  ASSERT_EQ(ASSERT_RESULT(SlotColumn(conn, view, "active_pid")), "NULL");
}

// A slot that nothing streams does not become lost after cdc_intent_retention_ms, as a slot of
// the virtual WAL does: the changes it has not read stay in the CDC table.
TEST_F(CDCSDKCdcTableViewsTest, WalStatusOfSlotNotStreamed) {
  auto conn = ASSERT_RESULT(SetUpStreamedTable());
  ASSERT_OK(InsertRows(conn, "t1", 1, 10));
  // Lowered only now that the pollers poll, and to more than the time between two polls: the
  // internal stream expires for good on a tablet that is not polled for this long.
  constexpr auto kRetention = 5s;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdc_intent_retention_ms) = ToMilliseconds(kRetention);
  SleepFor(3 * kRetention);
  ASSERT_EQ(ASSERT_RESULT(SlotColumn(conn, "pg_replication_slots", "wal_status")), "reserved");

  // And is still streamed from where it was.
  Client client{"slot1"};
  ASSERT_OK(StartClient(&client));
  ASSERT_OK(WaitForAllStreamed(conn, "t1", &client, kTimeout));
  KillClient(&client, SIGINT);
  ASSERT_NO_FATALS(VerifyExactlyOnce(conn, "t1", client.sessions));
}

// pg_stat_replication has the walsender, with lags that are how far behind now the client has
// confirmed. They stay small while nothing commits: the walsender tells the client how far it
// has read.
TEST_F(CDCSDKCdcTableViewsTest, StatReplication) {
  auto conn = ASSERT_RESULT(SetUpStreamedTable());
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int64_t>("SELECT count(*) FROM pg_stat_replication")), 0);

  Client client{"slot1"};
  ASSERT_OK(StartClient(&client));
  ASSERT_OK(InsertRowsOneByOne(conn, 1, 20));
  ASSERT_OK(WaitForAllStreamed(conn, "t1", &client, kTimeout));

  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> {
        return VERIFY_RESULT(conn.FetchRow<int64_t>(
                   "SELECT count(*) FROM pg_stat_replication WHERE state = 'streaming' AND "
                   "sent_lsn IS NOT NULL AND write_lsn IS NOT NULL AND flush_lsn IS NOT NULL AND "
                   "write_lag IS NOT NULL AND flush_lag IS NOT NULL")) == 1;
      },
      kTimeout, "Wait for the walsender in pg_stat_replication"));
  const auto last_commit_time = ASSERT_RESULT(conn.FetchRow<int64_t>(Format(
      "SELECT max(commit_time) FROM $0 WHERE $1", master::kPgYbCdcChangesTableName,
      ASSERT_RESULT(TableFilter("t1")))));

  // No write from here on. Longer than the lag that is asserted on, which the lags would exceed
  // if they were measured from the last transaction.
  const auto idle_end = MonoTime::Now() + kSmallLag * 2;
  while (MonoTime::Now() < idle_end) {
    SleepFor(1s);
    if (MonoTime::Now() + kSmallLag < idle_end) {
      continue;
    }
    for (const auto& lag : {"write_lag", "flush_lag"}) {
      const auto seconds =
          ASSERT_RESULT(StatReplication(conn, Format("EXTRACT(EPOCH FROM $0)", lag)));
      ASSERT_GE(seconds, 0) << lag;
      ASSERT_LT(seconds, kSmallLag.ToSeconds()) << lag;
    }
  }
  // The positions are past the last transaction.
  for (const auto& lsn : {"sent_lsn", "write_lsn", "flush_lsn"}) {
    ASSERT_GT(
        ASSERT_RESULT(StatReplication(conn, Format("$0 - '0/0'::pg_lsn", lsn))),
        static_cast<double>(last_commit_time))
        << lsn;
  }

  // A client that stops confirming falls behind.
  ASSERT_OK(client.process->Kill(SIGSTOP));
  ASSERT_OK(InsertRowsOneByOne(conn, 21, 30));
  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> {
        return VERIFY_RESULT(StatReplication(conn, "EXTRACT(EPOCH FROM flush_lag)")) >
               (kSmallLag * 2).ToSeconds();
      },
      kTimeout, "Wait for the lag of the client that stopped"));
  ASSERT_OK(client.process->Kill(SIGCONT));
  ASSERT_OK(WaitForAllStreamed(conn, "t1", &client, kTimeout));
  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> {
        return VERIFY_RESULT(StatReplication(conn, "EXTRACT(EPOCH FROM flush_lag)")) <
               kSmallLag.ToSeconds();
      },
      kTimeout, "Wait for the lag to go once the client confirms again"));

  KillClient(&client, SIGINT);
  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> {
        return VERIFY_RESULT(conn.FetchRow<int64_t>("SELECT count(*) FROM pg_stat_replication")) ==
               0;
      },
      kTimeout, "Wait for the walsender to go from pg_stat_replication"));
}

// The statistics of pg_stat_replication_slots are those of the slot, not of the node's memory:
// they are still there without a walsender and after the node restarts, and the next walsender
// adds to them.
TEST_F(CDCSDKCdcTableViewsTest, StatReplicationSlots) {
  auto conn = ASSERT_RESULT(SetUpStreamedTable());
  ASSERT_EQ(ASSERT_RESULT(TotalTxns(conn)), 0);

  Client client{"slot1"};
  ASSERT_OK(StartClient(&client));
  constexpr int kNumTxns = 20;
  ASSERT_OK(InsertRowsOneByOne(conn, 1, kNumTxns));
  ASSERT_OK(WaitForAllStreamed(conn, "t1", &client, kTimeout));
  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> { return VERIFY_RESULT(TotalTxns(conn)) >= kNumTxns; }, kTimeout,
      "Wait for the statistics of the slot"));
  ASSERT_GT(
      ASSERT_RESULT(conn.FetchRow<int64_t>(
          "SELECT total_bytes FROM pg_stat_replication_slots WHERE slot_name = 'slot1'")),
      0);

  // Kept with the slot, as the walsender reports them.
  const auto slot_stream_id = ASSERT_RESULT(StreamOfSlot("slot1"));
  auto cdc_state_table = MakeCDCStateTable(test_client());
  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> {
        const auto entry = VERIFY_RESULT(cdc_state_table.TryFetchEntry(
            {kCDCSDKSlotEntryTabletId, slot_stream_id},
            CDCStateTableEntrySelector().IncludeData()));
        return entry && entry->slot_pg_stats.has_value();
      },
      kTimeout, "Wait for the statistics to be kept with the slot"));
  KillClient(&client, SIGINT);
  ASSERT_OK(WaitForSlotInactive("slot1"));
  const auto txns_at_stop = ASSERT_RESULT(TotalTxns(conn));
  ASSERT_GE(txns_at_stop, kNumTxns);

  // The node forgets its own statistics of the slot. What it shows is what is kept with the slot.
  StopTserver(test_cluster_.pg_ts_idx_);
  ASSERT_OK(StartTserver(test_cluster_.pg_ts_idx_));
  conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_EQ(ASSERT_RESULT(TotalTxns(conn)), txns_at_stop);

  // The next walsender carries on from them.
  ASSERT_OK(InsertRowsOneByOne(conn, kNumTxns + 1, 2 * kNumTxns));
  ASSERT_OK(StartClient(&client));
  ASSERT_OK(WaitForAllStreamed(conn, "t1", &client, 120s * kTimeMultiplier));
  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> {
        return VERIFY_RESULT(TotalTxns(conn)) >= txns_at_stop + kNumTxns;
      },
      kTimeout, "Wait for the statistics of the slot to grow from where they were"));
  KillClient(&client, SIGINT);
  ASSERT_OK(WaitForSlotInactive("slot1"));
  ASSERT_GE(ASSERT_RESULT(TotalTxns(conn)), txns_at_stop + kNumTxns);
}

// yb_cdc_safe_time() is the CDC safe time of the database it runs in.
TEST_F(CDCSDKCdcTableViewsTest, CdcSafeTimeFunction) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  const auto is_null = [](pgwrapper::PGConn& connection) {
    return connection.FetchRow<bool>("SELECT yb_cdc_safe_time() IS NULL");
  };
  // No slot yet, so nothing is polled into a CDC table.
  ASSERT_TRUE(ASSERT_RESULT(is_null(conn)));

  ASSERT_OK(CreateTextSlot(conn, "slot1"));
  ASSERT_OK(InsertRows(conn, "t1", 1, 10));
  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> { return !VERIFY_RESULT(is_null(conn)); }, kTimeout,
      "Wait for the CDC safe time"));

  // Close behind now, and what the tserver that postgres runs on has for the database.
  const auto lag_seconds = [&]() {
    return conn.FetchRow<double>(
        "SELECT EXTRACT(EPOCH FROM clock_timestamp() - yb_cdc_safe_time())::float8");
  };
  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> {
        const auto lag = VERIFY_RESULT(lag_seconds());
        return lag >= 0 && lag < kSmallLag.ToSeconds();
      },
      kTimeout, "Wait for the CDC safe time to be close to now"));
  const auto micros = [&]() {
    return conn.FetchRow<int64_t>(
        "SELECT (EXTRACT(EPOCH FROM yb_cdc_safe_time()) * 1000000)::bigint");
  };
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  const auto before =
      ASSERT_RESULT(CdcSafeTime(test_cluster_.pg_ts_idx_, database_oid)).GetPhysicalValueMicros();
  const auto from_sql = ASSERT_RESULT(micros());
  const auto after =
      ASSERT_RESULT(CdcSafeTime(test_cluster_.pg_ts_idx_, database_oid)).GetPhysicalValueMicros();
  ASSERT_GE(from_sql, static_cast<int64_t>(before));
  ASSERT_LE(from_sql, static_cast<int64_t>(after));

  // It only moves forward.
  const auto first = ASSERT_RESULT(micros());
  SleepFor(3s * kTimeMultiplier);
  ASSERT_GT(ASSERT_RESULT(micros()), first);

  // A database without a slot has none.
  auto other_conn = ASSERT_RESULT(test_cluster_.ConnectToDB("yugabyte"));
  ASSERT_TRUE(ASSERT_RESULT(is_null(other_conn)));
}

}  // namespace yb::cdc
