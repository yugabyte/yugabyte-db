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

// Layer 2 of the CDC table: the CDC safe time. Every change that commits at or below the CDC
// safe time that a tserver hands out is in pg_yb_cdc_changes by then.

#include "yb/client/yb_table_name.h"

#include "yb/integration-tests/cdcsdk_cdc_table_safe_time_test_base.h"

#include "yb/master/catalog_entity_info.h"
#include "yb/master/catalog_manager.h"

DECLARE_uint64(cdc_max_stream_intent_records);
DECLARE_bool(TEST_cdcsdk_skip_cdc_table_registry_refresh);
DECLARE_int32(cdc_table_safe_time_persist_interval_secs);

namespace yb::cdc {

// A reader that gets the CDC safe time and then reads the changes that committed up to it must
// have all of them: none may show up in the CDC table later.
TEST_F(CDCSDKCdcTableSafeTimeTest, SafeTime) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(CreateTestTable(conn, "t2"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR ALL TABLES"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));

  // Without a replication slot nothing is polled.
  ASSERT_FALSE(ASSERT_RESULT(CdcSafeTime(0, database_oid)).is_valid());
  ASSERT_FALSE(ASSERT_RESULT(MasterCdcSafeTime(database_oid)).is_valid());

  ASSERT_RESULT(CreateSlot());
  ASSERT_OK(WaitForCdcSafeTimeOnAllTservers(database_oid));

  // Transactions that span the tablets of both tables.
  TestThreadHolder thread_holder;
  thread_holder.AddThreadFunctor([this, &stop = thread_holder.stop_flag()] {
    auto writer = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
    for (int i = 0; !stop.load(std::memory_order_acquire); ++i) {
      // A leader change below can fail a transaction. What matters is what got committed.
      auto status = writer.Execute("BEGIN");
      if (status.ok()) {
        status = writer.ExecuteFormat(
            "INSERT INTO t1 SELECT i, 'a' FROM generate_series($0, $1) i", 3 * i + 1, 3 * i + 3);
      }
      if (status.ok()) {
        status = writer.ExecuteFormat("INSERT INTO t2 VALUES ($0, 'x')", i);
      }
      if (status.ok()) {
        status = writer.Execute("COMMIT");
      }
      if (!status.ok()) {
        LOG(INFO) << "Transaction " << i << " failed: " << status;
        ASSERT_OK(writer.Execute("ROLLBACK"));
      }
    }
  });
  std::map<HybridTime, int64_t> changes_up_to;
  StartSafeTimeSampling(&thread_holder, database_oid, &changes_up_to);
  SleepFor(7s * kTimeMultiplier);

  // The new leader's poller starts from an older checkpoint, with an older safe time.
  const auto tablets = ASSERT_RESULT(TabletLocations("t1"));
  size_t leader_index = 0;
  size_t follower_index = 0;
  GetTabletLeaderAndAnyFollowerIndex(tablets, &leader_index, &follower_index);
  StartYbAdminClient();
  ASSERT_OK(StepDownLeader(follower_index, tablets[0].tablet_id()));
  SleepFor(7s * kTimeMultiplier);
  thread_holder.Stop();

  // Every row of the tables was inserted once.
  const auto total_changes =
      ASSERT_RESULT(conn.FetchRow<int64_t>("SELECT count(*) FROM t1")) +
      ASSERT_RESULT(conn.FetchRow<int64_t>("SELECT count(*) FROM t2"));
  ASSERT_GT(total_changes, 0);

  // The safe time moves on without further changes, and once it is past the last commit all the
  // changes are there, with no need to wait for them.
  const auto safe_time = ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  ASSERT_EQ(ASSERT_RESULT(CountChangesUpTo(conn, safe_time)), total_changes);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn)), total_changes);

  // The safe time was read while changes were arriving.
  ASSERT_GT(changes_up_to.size(), 2);
  ASSERT_LT(changes_up_to.begin()->second, total_changes);
  ASSERT_NO_FATALS(VerifySampledSafeTimes(conn, changes_up_to));
}

// The CDC safe time is the minimum over the polled tablets. While one of them is not polled, a
// transaction that also wrote to it is only partly in the CDC table, and the safe time must stay
// below its commit time.
TEST_F(CDCSDKCdcTableSafeTimeTest, SafeTimeHeldByLaggingTablet) {
  auto conn = ASSERT_RESULT(SetUpPublishedTable());
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  ASSERT_OK(WaitForCdcSafeTimeOnAllTservers(database_oid));
  const auto tablet_ids = ASSERT_RESULT(TabletIds("t1"));
  ASSERT_EQ(tablet_ids.size(), 3);

  PausePollerOf(tablet_ids[0]);

  // One transaction, with rows in every tablet.
  constexpr int kNumRows = 30;
  ASSERT_OK(conn.ExecuteFormat(
      "INSERT INTO t1 SELECT i, 'a' FROM generate_series(1, $0) i", kNumRows));
  ASSERT_OK(WaitForChanges(conn, 1));
  const HybridTime commit_time(ASSERT_RESULT(conn.FetchRow<int64_t>(
      Format("SELECT max(commit_time) FROM $0", master::kPgYbCdcChangesTableName))));

  // Long enough for a safe time that ignored the tablet to get past the commit time.
  ASSERT_NO_FATALS(CheckCdcSafeTimeFor(
      10s * kTimeMultiplier, database_oid,
      [commit_time](size_t, HybridTime safe_time) { ASSERT_LT(safe_time, commit_time); }));
  const auto changes = ASSERT_RESULT(CountChanges(conn));
  ASSERT_GT(changes, 0);
  ASSERT_LT(changes, kNumRows);

  ResumePollers();
  const auto safe_time = ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, commit_time));
  ASSERT_EQ(ASSERT_RESULT(CountChangesUpTo(conn, safe_time)), kNumRows);
}

// The CDC service returns a large transaction of a tablet over several GetChanges calls. The
// tablet's safe time must stay below the transaction's commit time until its last part is in the
// CDC table.
TEST_F(CDCSDKCdcTableSafeTimeTest, SafeTimeHeldByTransactionReturnedInParts) {
  auto conn = ASSERT_RESULT(SetUpPublishedTable());
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  ASSERT_OK(WaitForCdcSafeTimeOnAllTservers(database_oid));

  std::map<HybridTime, int64_t> changes_up_to;
  TestThreadHolder thread_holder;
  StartSafeTimeSampling(&thread_holder, database_oid, &changes_up_to);

  // A tablet gets about 100 rows of each transaction below, so five or more calls for each.
  // Every poller waits between its calls, so that the parts of a transaction arrive over a time
  // in which the safe time is published and sampled.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdc_max_stream_intent_records) = 20;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_simulated_lag_ms) = 250;
  constexpr int kNumTransactions = 8;
  constexpr int kRowsPerTransaction = 300;
  for (int i = 0; i < kNumTransactions; ++i) {
    ASSERT_OK(conn.ExecuteFormat(
        "INSERT INTO t1 SELECT i, 'a' FROM generate_series($0, $1) i",
        i * kRowsPerTransaction + 1, (i + 1) * kRowsPerTransaction));
    SleepFor(1s * kTimeMultiplier);
  }
  ASSERT_OK(WaitForChanges(conn, kNumTransactions * kRowsPerTransaction));
  ResumePollers();

  thread_holder.Stop();
  ASSERT_NO_FATALS(VerifyInsertsAndSampledSafeTimes(conn, database_oid, "t1", changes_up_to));
  ASSERT_GT(changes_up_to.size(), 2);
}

// A new master leader must not compute the CDC safe time before it knows which tablets are polled:
// it would find them all covered by no report at all. Until then it hands out none, and the
// tservers keep the ones they have.
TEST_F(CDCSDKCdcTableSafeTimeTest, SafeTimeAcrossMasterRestart) {
  auto conn = ASSERT_RESULT(SetUpPublishedTable());
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));

  ASSERT_OK(conn.Execute("INSERT INTO t1 SELECT i, 'a' FROM generate_series(1, 10) i"));
  const auto safe_time_before = ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  ASSERT_EQ(ASSERT_RESULT(CountChangesUpTo(conn, safe_time_before)), 10);

  // The new leader takes the reports of the tservers while it has not computed the tablets that
  // are polled.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdcsdk_skip_cdc_table_registry_refresh) = true;
  ASSERT_OK(test_cluster()->mini_master()->Restart());
  ASSERT_OK(test_cluster()->WaitForAllTabletServers());

  ASSERT_NO_FATALS(CheckCdcSafeTimeFor(
      10s * kTimeMultiplier, database_oid, [&](size_t tserver_index, HybridTime safe_time) {
        if (tserver_index == 0) {
          ASSERT_GE(safe_time, safe_time_before);
        }
        ASSERT_FALSE(ASSERT_RESULT(MasterCdcSafeTime(database_oid)).is_valid());
      }));

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdcsdk_skip_cdc_table_registry_refresh) = false;
  ASSERT_OK(conn.Execute("INSERT INTO t1 SELECT i, 'b' FROM generate_series(11, 20) i"));
  const auto safe_time_after = ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  ASSERT_EQ(ASSERT_RESULT(CountChangesUpTo(conn, safe_time_after)), 20);
  ASSERT_GE(ASSERT_RESULT(MasterCdcSafeTime(database_oid)), safe_time_before);
}

// The master leader persists the CDC safe time of the database with the internal stream, and a new
// leader starts from it. The pollers send their safe times in the heartbeat, so a universe without
// xCluster has no xCluster safe time table.
TEST_F(CDCSDKCdcTableSafeTimeTest, PersistedSafeTime) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdc_table_safe_time_persist_interval_secs) = 1;
  auto conn = ASSERT_RESULT(SetUpPublishedTable());
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  ASSERT_OK(conn.Execute("INSERT INTO t1 SELECT i, 'a' FROM generate_series(1, 10) i"));
  const auto safe_time = ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));

  // Of the internal stream of the database. Every database has one.
  const auto persisted_safe_time = [this, database_oid]() -> Result<HybridTime> {
    auto& catalog_manager = *VERIFY_RESULT(LeaderCatalogManager());
    for (const auto& stream_id : catalog_manager.GetAllXReplStreamIds()) {
      const auto stream = VERIFY_RESULT(catalog_manager.GetXReplStreamInfo(stream_id));
      auto l = stream->LockForRead();
      if (l->pb.cdc_table_internal_stream() && !l->started_deleting() &&
          l->namespace_id() == GetPgsqlNamespaceId(database_oid)) {
        return HybridTime(l->pb.cdc_table_safe_time());
      }
    }
    return STATUS(NotFound, "No internal stream");
  };
  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> { return VERIFY_RESULT(persisted_safe_time()) >= safe_time; },
      kTimeout, "Wait for the CDC safe time to be persisted"));

  // The persisted time is what the new leader starts from: it only computes a later one once it
  // has the tablets of every tserver.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdc_table_safe_time_persist_interval_secs) = 3600;
  ASSERT_OK(test_cluster()->mini_master()->Restart());
  ASSERT_OK(test_cluster()->WaitForAllTabletServers());
  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> {
        return VERIFY_RESULT(MasterCdcSafeTime(database_oid)).is_valid();
      },
      kTimeout, "Wait for the new master leader to hand out a CDC safe time"));
  ASSERT_GE(ASSERT_RESULT(MasterCdcSafeTime(database_oid)), safe_time);

  ASSERT_FALSE(ASSERT_RESULT(test_client()->TableExists(client::YBTableName(
      YQL_DATABASE_CQL, master::kSystemNamespaceName, master::kXClusterSafeTimeTableName))));
}

// A tserver that restarts has no CDC safe time until the master sends it one, and the pollers that
// it ran start again, there or on another tserver, from where cdc_state says they were.
TEST_F(CDCSDKCdcTableSafeTimeTest, SafeTimeAcrossTserverRestart) {
  auto conn = ASSERT_RESULT(SetUpPublishedTable());
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  ASSERT_OK(WaitForCdcSafeTimeOnAllTservers(database_oid));

  std::map<HybridTime, int64_t> changes_up_to;
  TestThreadHolder thread_holder;
  StartInserts(&thread_holder, "t1");
  StartSafeTimeSampling(&thread_holder, database_oid, &changes_up_to, true /* servers_restart */);
  ASSERT_OK(WaitForChanges(conn, 100));

  // Not the tserver that the connections of the test go through.
  const auto tserver_index =
      (test_cluster_.pg_ts_idx_ + 1) % test_cluster()->num_tablet_servers();
  auto* tserver = test_cluster()->mini_tablet_server(tserver_index);
  tserver->Shutdown();
  SleepFor(5s * kTimeMultiplier);
  ASSERT_OK(tserver->Start());
  ASSERT_OK(tserver->WaitStarted());
  ASSERT_OK(test_cluster()->WaitForAllTabletServers());
  ASSERT_OK(WaitForPollersOfCurrentTablets("t1"));
  SleepFor(5s * kTimeMultiplier);

  thread_holder.Stop();
  ASSERT_OK(WaitForCdcSafeTimeOnAllTservers(database_oid));
  ASSERT_NO_FATALS(VerifyInsertsAndSampledSafeTimes(conn, database_oid, "t1", changes_up_to));
  ASSERT_GT(changes_up_to.size(), 2);
}

// The tserver that polls the sys catalog tablet restarts with catalog changes that it has not read.
// The CDC safe time waits for the sys catalog tablet all along, and the poller, there or on a
// tserver that the master names while it is down, reads the changes again from cdc_state. It may
// be the tserver that postgres runs on, whose restart restarts postgres.
TEST_F(CDCSDKCdcTableSafeTimeTest, SafeTimeAcrossSysCatalogPollerRestart) {
  auto conn = ASSERT_RESULT(SetUpPublishedTable());
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  ASSERT_OK(WaitForCdcSafeTimeOnAllTservers(database_oid));
  std::vector<size_t> pollers;
  ASSERT_OK(LoggedWaitFor(
      [&] {
        pollers = SysCatalogPollers();
        return !pollers.empty();
      },
      kTimeout, "Wait for a tserver to poll the sys catalog tablet"));
  ASSERT_EQ(pollers.size(), 1);
  const auto poller_index = pollers[0];

  std::map<HybridTime, int64_t> changes_up_to;
  TestThreadHolder thread_holder;
  StartSafeTimeSampling(&thread_holder, database_oid, &changes_up_to, true /* servers_restart */);

  PausePollerOf(master::kSysCatalogTabletId);
  // Creating a table changes pg_class, which is one of the catalog tables of the stream.
  ASSERT_OK(conn.Execute("CREATE TABLE t3 (id INT PRIMARY KEY)"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 SELECT i, 'a' FROM generate_series(1, 10) i"));
  const auto after_catalog_changes = Now();
  ASSERT_NO_FATALS(CheckCdcSafeTimeFor(
      5s * kTimeMultiplier, database_oid, [after_catalog_changes](size_t, HybridTime safe_time) {
        ASSERT_LT(safe_time, after_catalog_changes);
      }));

  LOG(INFO) << "Restarting tserver " << poller_index << ", which polls the sys catalog tablet";
  auto* tserver = test_cluster()->mini_tablet_server(poller_index);
  tserver->Shutdown();
  SleepFor(5s * kTimeMultiplier);
  ASSERT_OK(tserver->Start());
  ASSERT_OK(tserver->WaitStarted());
  ASSERT_OK(test_cluster()->WaitForAllTabletServers());
  ASSERT_OK(LoggedWaitFor(
      [&] { return SysCatalogPollers().size() == 1; }, kTimeout,
      "Wait for one tserver to poll the sys catalog tablet"));
  // The connection is gone if postgres restarted with the tserver.
  conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  // The poller does not start from a position past the changes that were not read.
  ASSERT_OK(WaitForCdcSafeTimeOnAllTservers(database_oid));
  ASSERT_NO_FATALS(CheckCdcSafeTimeFor(
      3s * kTimeMultiplier, database_oid, [after_catalog_changes](size_t, HybridTime safe_time) {
        ASSERT_LT(safe_time, after_catalog_changes);
      }));

  ResumePollers();
  const auto safe_time = ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  thread_holder.Stop();
  // The changes are there once the safe time covers them, with no wait for them.
  const auto relname_attnum = ASSERT_RESULT(conn.FetchRow<int32_t>(
      "SELECT attnum::int FROM pg_attribute "
      "WHERE attrelid = 'pg_class'::regclass AND attname = 'relname'"));
  const auto up_to_safe_time = Format("commit_time <= $0", safe_time.ToUint64());
  // CREATE TABLE inserts the pg_class row of t3 and then updates it, when building the primary
  // key index sets relhasindex. A change that is read again lands on the same key of the CDC
  // table, so the restart cannot add a row: only the insert is counted.
  ASSERT_EQ(
      ASSERT_RESULT(CountChanges(
          conn, Format(
                    "relfilenode = $0 AND op = 'I' AND $1 = 't3' AND $2", kPgClassTableOid,
                    StringValue("after", relname_attnum), up_to_safe_time))),
      1);
  ASSERT_EQ(
      ASSERT_RESULT(CountChanges(
          conn, Format("$0 AND $1", ASSERT_RESULT(TableFilter("t1")), up_to_safe_time))),
      10);
  ASSERT_NO_FATALS(VerifySampledSafeTimes(conn, changes_up_to));
}

// Once the last slot of a database is dropped nothing is polled into its CDC table, and a safe
// time that stayed would cover changes that are not there.
TEST_F(CDCSDKCdcTableSafeTimeTest, NoSafeTimeWithoutSlot) {
  auto conn = ASSERT_RESULT(SetUpPublishedTable());
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  ASSERT_OK(conn.Execute("INSERT INTO t1 SELECT i, 'a' FROM generate_series(1, 10) i"));
  const auto safe_time = ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  ASSERT_EQ(ASSERT_RESULT(CountChangesUpTo(conn, safe_time)), 10);
  ASSERT_TRUE(ASSERT_RESULT(MasterCdcSafeTime(database_oid)).is_valid());

  // A slot whose stream was used within this window counts as active and cannot be dropped.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_cdc_active_replication_slot_window_ms) = 1000;
  ASSERT_OK(DropInactiveSlot(conn, "test_slot_1"));
  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> {
        if (VERIFY_RESULT(MasterCdcSafeTime(database_oid)).is_valid()) {
          return false;
        }
        for (size_t i = 0; i < test_cluster()->num_tablet_servers(); ++i) {
          if (VERIFY_RESULT(CdcSafeTime(i, database_oid)).is_valid()) {
            return false;
          }
        }
        return true;
      },
      kTimeout, "Wait for the CDC safe time of the database to go away"));

  // The database stays writable: its safe time was never an xCluster safe time.
  ASSERT_OK(conn.Execute("INSERT INTO t1 SELECT i, 'a' FROM generate_series(11, 20) i"));
}

// Tablets are split while rows are inserted. The CDC safe time keeps moving across the
// hand-over from the poller of a split tablet to the pollers of its children, and no change
// shows up below a safe time that was handed out.
TEST_F(CDCSDKCdcTableSafeTimeTest, SafeTimeAcrossTabletSplit) {
  std::map<HybridTime, int64_t> changes_up_to;
  ASSERT_NO_FATALS(TestTabletSplits(false /* split_children */, SafeTimeHooks(&changes_up_to)));
  ASSERT_GT(changes_up_to.size(), 2);
}

// The CDC service tells a poller about the split of its tablet wherever the poller is in the
// tablet's WAL. The changes it has not read by then come from the children, and the CDC safe time
// must not pass them before they do.
TEST_F(CDCSDKCdcTableSafeTimeTest, SafeTimeHeldBySplitTabletWithUnreadChanges) {
  std::map<HybridTime, int64_t> changes_up_to;
  TestTabletSplitWithUnreadChanges(false /* restart_master */, SafeTimeHooks(&changes_up_to));
}

// The master restarts between the split of a tablet and the hand-over to its children. The new
// master does not know where the poller of the split tablet stopped, and has the children polled
// from their own rows in cdc_state, or from the row of the split tablet where that is ahead.
TEST_F(CDCSDKCdcTableSafeTimeTest, SafeTimeAcrossTabletSplitAndMasterRestart) {
  std::map<HybridTime, int64_t> changes_up_to;
  TestTabletSplitWithUnreadChanges(true /* restart_master */, SafeTimeHooks(&changes_up_to));
}

}  // namespace yb::cdc
