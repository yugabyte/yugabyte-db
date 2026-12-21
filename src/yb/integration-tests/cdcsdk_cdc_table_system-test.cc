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

// Layer 11 of the CDC table: system tests. The guarantees of the layers below hold together
// through failures, DDL, packed rows, idleness and scale, end to end through a walsender.

#include "yb/integration-tests/cdcsdk_cdc_table_system_test_base.h"
#include "yb/integration-tests/mini_cluster.h"
#include "yb/tablet/tablet.h"
#include "yb/tablet/tablet_metadata.h"
#include "yb/tablet/tablet_metrics.h"
#include "yb/tablet/tablet_peer.h"

DECLARE_int32(catalog_manager_cdc_bg_task_wait_ms);
DECLARE_bool(TEST_cdc_table_poller_retain_sys_catalog_at_slot_restart);
DECLARE_int32(cdc_table_poller_slot_restart_time_read_interval_ms);
DECLARE_double(TEST_inject_read_restart_with_probability);
DECLARE_int32(tserver_unresponsive_timeout_ms);
DECLARE_string(ysql_pg_conf_csv);

namespace yb::cdc {

using CDCSDKCdcTableWalsenderTest = CDCSDKCdcTableSystemTest;

// The sys catalog poller's flags of layer 6. With one of them, or both, at its other value, the
// pollers still write every change once with an honest safe time, and a walsender streams every
// row exactly once, through a DDL, a split, a tserver restart and a stretch of idleness.
class CDCSDKCdcTablePollerFlagTest : public CDCSDKCdcTableSystemTest,
                                     public testing::WithParamInterface<std::string> {
 public:
  void SetUp() override {
    CDCSDKCdcTableSystemTest::SetUp();
    const auto flip = [](const std::string& flag) {
      return GetParam() == flag || GetParam() == "all";
    };
    if (flip("retain_sys_catalog_at_slot_restart")) {
      ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdc_table_poller_retain_sys_catalog_at_slot_restart) =
          false;
    }
    if (flip("slot_restart_time_read_interval_ms")) {
      ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdc_table_poller_slot_restart_time_read_interval_ms) =
          10000;
    }
  }
};

INSTANTIATE_TEST_CASE_P(
    Flag, CDCSDKCdcTablePollerFlagTest,
    ::testing::Values(
        "retain_sys_catalog_at_slot_restart", "slot_restart_time_read_interval_ms", "all"),
    [](const testing::TestParamInfo<std::string>& info) { return info.param; });

// Updates of a part of a row and of all its non-key columns, which writes a packed row, before and
// after a split and a rewrite, with each plugin and the replica identities it streams. The
// parameter is (pgoutput, replica identity).
class CDCSDKCdcTablePackedRowTest
    : public CDCSDKCdcTableWalsenderTest,
      public testing::WithParamInterface<std::pair<bool, std::string>> {};

INSTANTIATE_TEST_CASE_P(
    Plugin, CDCSDKCdcTablePackedRowTest,
    ::testing::Values(
        std::make_pair(false, std::string("CHANGE")), std::make_pair(false, std::string("DEFAULT")),
        std::make_pair(true, std::string("DEFAULT")), std::make_pair(true, std::string("FULL"))),
    [](const testing::TestParamInfo<std::pair<bool, std::string>>& info) {
      return (info.param.first ? "Pgoutput" : "TestDecoding") + info.param.second;
    });

// The poller of the sys catalog tablet moves three times while the walsender streams. Its tserver
// is blacklisted, then the one that takes over is leader blacklisted, and each time the poller
// moves to a tserver on neither list. With the blacklists cleared, the tserver that then polls
// stops: the master moves the poller once the tserver has gone without heartbeats for
// cdc_table_sys_catalog_poller_heartbeat_timeout_ms, long before it takes the tserver for
// unresponsive, and the tserver does not take the poller back when it comes back. After each move,
// the walsender streams a table added to the publication, which only the sys catalog poller can
// report, and the changes made after the move.
TEST_F(CDCSDKCdcTableWalsenderTest, SysCatalogPollerLeavesBlacklistedAndSilentTservers) {
  // Only the heartbeats can move the poller off the stopped tserver within the test.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tserver_unresponsive_timeout_ms) = 600 * 1000;
  ASSERT_OK(SetUpCluster());
  ASSERT_NO_FATALS(StartYbAdminClient());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  ASSERT_OK(CreateTextSlot(conn, "slot1"));

  const auto out_file = GetTestPath("walsender.out");
  auto recvlogical = ASSERT_RESULT(StartRecvlogical("slot1", out_file));
  std::string expected;
  int id = 0;
  auto add_table_and_stream = [&]() -> Status {
    ++id;
    const auto table_name = Format("t1_$0", id);
    RETURN_NOT_OK(CreateTestTable(conn, table_name));
    RETURN_NOT_OK(conn.ExecuteFormat("ALTER PUBLICATION pub ADD TABLE $0", table_name));
    for (const auto& table : {table_name, std::string("t1")}) {
      RETURN_NOT_OK(conn.ExecuteFormat("INSERT INTO $0 VALUES ($1, 'a')", table, id));
      expected += Format(
          "BEGIN\ntable public.$0: INSERT: id[integer]:$1 v[text]:'a'\nCOMMIT\n", table, id);
    }
    const auto output = VERIFY_RESULT(WaitForOutput(out_file, expected));
    SCHECK_EQ(output, expected, IllegalState, "Unexpected walsender output");
    return Status::OK();
  };
  const auto wait_for_poller_on = [this](size_t index, const std::string& description) {
    return LoggedWaitFor(
        [this, index] { return SysCatalogPollingTservers() == std::vector<size_t>{index}; },
        kTimeout, description);
  };
  ASSERT_OK(add_table_and_stream());

  std::set<std::string> blacklisted;
  for (const bool leader_blacklist : {false, true}) {
    const auto poller_uuid = ASSERT_RESULT(SysCatalogPollerUuid());
    ASSERT_FALSE(blacklisted.contains(poller_uuid));
    const auto poller_index = ASSERT_RESULT(TserverIndex(poller_uuid));
    ASSERT_OK(wait_for_poller_on(
        poller_index, "Wait for the sys catalog poller to run on the tserver the master names"));

    LOG(INFO) << (leader_blacklist ? "Leader blacklisting" : "Blacklisting") << " tserver "
              << poller_index << ", which polls the sys catalog tablet";
    ASSERT_OK(yb_admin_client_->ChangeBlacklist(
        {TserverAddress(poller_index)}, true /* add */, leader_blacklist));
    blacklisted.insert(poller_uuid);

    std::string new_poller_uuid;
    ASSERT_OK(LoggedWaitFor(
        [&]() -> Result<bool> {
          new_poller_uuid = VERIFY_RESULT(SysCatalogPollerUuid());
          return !blacklisted.contains(new_poller_uuid);
        },
        kTimeout, "Wait for the master to name another sys catalog poller"));
    ASSERT_OK(wait_for_poller_on(
        ASSERT_RESULT(TserverIndex(new_poller_uuid)), "Wait for the sys catalog poller to move"));
    ASSERT_OK(add_table_and_stream());
  }
  std::vector<HostPort> blacklisted_addresses;
  for (const auto& uuid : blacklisted) {
    blacklisted_addresses.push_back(TserverAddress(ASSERT_RESULT(TserverIndex(uuid))));
  }
  for (const bool leader_blacklist : {false, true}) {
    ASSERT_OK(yb_admin_client_->ChangeBlacklist(
        blacklisted_addresses, false /* add */, leader_blacklist));
  }

  // The test stops the tserver that polls the sys catalog tablet, which must not be the one that
  // runs postgres. The poller stays where it is when the blacklists are cleared.
  const auto poller_uuid = ASSERT_RESULT(MoveSysCatalogPollerOffPgTserver());
  const auto poller_index = ASSERT_RESULT(TserverIndex(poller_uuid));
  // The tables created while a tserver was blacklisted have their tablets on the other two.
  // Stopping one of those before the load balancer adds the third voter would leave the tablets
  // without a leader, and the CDC safe time would stop.
  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> {
        for (int i = 0; i <= id; ++i) {
          const auto table = VERIFY_RESULT(GetTable(
              &test_cluster_, test_namespace_name, i == 0 ? "t1" : Format("t1_$0", i)));
          google::protobuf::RepeatedPtrField<master::TabletLocationsPB> tablets;
          RETURN_NOT_OK(test_client()->GetTablets(table, 0, &tablets, nullptr));
          for (const auto& tablet : tablets) {
            const auto voters = std::count_if(
                tablet.replicas().begin(), tablet.replicas().end(), [](const auto& replica) {
                  return replica.member_type() == consensus::PeerMemberType::VOTER;
                });
            if (voters < 3) {
              return false;
            }
          }
        }
        return true;
      },
      kTimeout, "Wait for every tablet of the test's tables to have 3 voters"));
  StopTserver(poller_index);
  const auto stopped_at = MonoTime::Now();
  std::string new_poller_uuid;
  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> {
        new_poller_uuid = VERIFY_RESULT(SysCatalogPollerUuid());
        return new_poller_uuid != poller_uuid;
      },
      kTimeout, "Wait for the master to name another sys catalog poller"));
  LOG(INFO) << "The sys catalog poller moved " << MonoTime::Now().GetDeltaSince(stopped_at)
            << " after its tserver stopped";
  // Moved by the heartbeats, not because the master gave up on the tserver.
  const auto stopped_tserver = ASSERT_RESULT(
      ASSERT_RESULT(test_cluster()->GetLeaderMiniMaster())
          ->master()->ts_manager()->LookupTSByUUID(poller_uuid));
  ASSERT_TRUE(stopped_tserver->IsLive());
  ASSERT_OK(wait_for_poller_on(
      ASSERT_RESULT(TserverIndex(new_poller_uuid)), "Wait for the sys catalog poller to move"));
  ASSERT_OK(add_table_and_stream());

  // Back, the tserver does not take the poller back.
  ASSERT_OK(StartTserver(poller_index));
  ASSERT_OK(add_table_and_stream());
  ASSERT_EQ(ASSERT_RESULT(SysCatalogPollerUuid()), new_poller_uuid);

  ASSERT_OK(StopRecvlogical(*recvlogical));
}

// The heartbeats of the tserver that polls the sys catalog tablet fail while it keeps running.
// The master names another poller, and until its heartbeats get through again, the tserver does
// not know and keeps its own: two tservers poll the sys catalog tablet on the same stream. A table
// is added to the publication meanwhile. The CDC safe time never goes back, no change shows up
// below one that was handed out, and the walsender streams every change once.
TEST_F(CDCSDKCdcTableWalsenderTest, OverlappingSysCatalogPollers) {
  // Only the heartbeats can move the poller within the test.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tserver_unresponsive_timeout_ms) = 600 * 1000;
  ASSERT_OK(SetUpCluster());
  ASSERT_NO_FATALS(StartYbAdminClient());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  ASSERT_OK(CreateTextSlot(conn, "slot1"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  ASSERT_OK(WaitForCdcSafeTimeOnAllTservers(database_oid));

  // The heartbeats that fail must not be those of the tserver that runs postgres, whose catalog
  // lease they keep. The poller stays where the blacklist moves it once the blacklist is cleared.
  auto poller_uuid = ASSERT_RESULT(SysCatalogPollerUuid());
  if (ASSERT_RESULT(TserverIndex(poller_uuid)) == test_cluster_.pg_ts_idx_) {
    const auto pg_tserver = TserverAddress(test_cluster_.pg_ts_idx_);
    ASSERT_OK(yb_admin_client_->ChangeBlacklist(
        {pg_tserver}, true /* add */, false /* blacklist_leader */));
    ASSERT_OK(LoggedWaitFor(
        [&]() -> Result<bool> { return VERIFY_RESULT(SysCatalogPollerUuid()) != poller_uuid; },
        kTimeout, "Wait for the sys catalog poller to leave the tserver that runs postgres"));
    ASSERT_OK(yb_admin_client_->ChangeBlacklist(
        {pg_tserver}, false /* add */, false /* blacklist_leader */));
    poller_uuid = ASSERT_RESULT(SysCatalogPollerUuid());
  }
  const auto old_poller_index = ASSERT_RESULT(TserverIndex(poller_uuid));
  ASSERT_NE(old_poller_index, test_cluster_.pg_ts_idx_);
  ASSERT_OK(LoggedWaitFor(
      [&] { return SysCatalogPollingTservers() == std::vector<size_t>{old_poller_index}; },
      kTimeout, "Wait for the sys catalog poller to run on the tserver the master names"));

  const auto out_file = GetTestPath("walsender.out");
  auto recvlogical = ASSERT_RESULT(StartRecvlogical("slot1", out_file));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (1, 'a')"));
  std::string expected =
      "BEGIN\n"
      "table public.t1: INSERT: id[integer]:1 v[text]:'a'\n"
      "COMMIT\n";
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out_file, expected)), expected);

  std::map<HybridTime, int64_t> changes_up_to;
  TestThreadHolder sampling_thread;
  StartSafeTimeSampling(
      &sampling_thread, database_oid, &changes_up_to, true /* servers_restart */);

  auto* old_poller = test_cluster()->mini_tablet_server(old_poller_index)->server();
  LOG(INFO) << "Failing the heartbeats of tserver " << old_poller_index
            << ", which polls the sys catalog tablet";
  old_poller->set_fail_heartbeats_for_tests(true);
  std::string new_poller_uuid;
  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> {
        new_poller_uuid = VERIFY_RESULT(SysCatalogPollerUuid());
        return new_poller_uuid != poller_uuid;
      },
      kTimeout, "Wait for the master to name another sys catalog poller"));
  const auto new_poller_index = ASSERT_RESULT(TserverIndex(new_poller_uuid));
  auto both_pollers = std::vector<size_t>{old_poller_index, new_poller_index};
  std::sort(both_pollers.begin(), both_pollers.end());
  ASSERT_OK(LoggedWaitFor(
      [&] { return SysCatalogPollingTservers() == both_pollers; }, kTimeout,
      "Wait for both tservers to poll the sys catalog tablet"));

  // Changes to the catalog that both pollers read.
  const auto old_poller_safe_time = ASSERT_RESULT(SysCatalogPollerSafeTime(old_poller_index));
  ASSERT_OK(CreateTestTable(conn, "t2"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (2, 'b')"));
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub ADD TABLE t2"));
  ASSERT_OK(conn.Execute("INSERT INTO t2 VALUES (1, 'x')"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (3, 'c')"));
  SleepFor(5s * kTimeMultiplier);
  ASSERT_EQ(SysCatalogPollingTservers(), both_pollers);
  // The old poller kept polling.
  ASSERT_GT(ASSERT_RESULT(SysCatalogPollerSafeTime(old_poller_index)), old_poller_safe_time);

  LOG(INFO) << "Letting the heartbeats of tserver " << old_poller_index << " through again";
  old_poller->set_fail_heartbeats_for_tests(false);
  ASSERT_OK(LoggedWaitFor(
      [&] { return SysCatalogPollingTservers() == std::vector<size_t>{new_poller_index}; },
      kTimeout, "Wait for the old sys catalog poller to stop"));
  ASSERT_OK(conn.Execute("INSERT INTO t2 VALUES (2, 'y')"));

  expected +=
      "BEGIN\n"
      "table public.t1: INSERT: id[integer]:2 v[text]:'b'\n"
      "COMMIT\n"
      "BEGIN\n"
      "table public.t2: INSERT: id[integer]:1 v[text]:'x'\n"
      "COMMIT\n"
      "BEGIN\n"
      "table public.t1: INSERT: id[integer]:3 v[text]:'c'\n"
      "COMMIT\n"
      "BEGIN\n"
      "table public.t2: INSERT: id[integer]:2 v[text]:'y'\n"
      "COMMIT\n";
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out_file, expected)), expected);
  // Nothing else follows.
  ASSERT_NO_FATALS(ExpectNoMoreOutput(out_file, expected));

  ASSERT_RESULT(WaitForCdcSafeTime(test_cluster_.pg_ts_idx_, database_oid, Now()));
  sampling_thread.Stop();
  VerifySampledSafeTimes(conn, changes_up_to);

  ASSERT_OK(StopRecvlogical(*recvlogical));
}

TEST_F(CDCSDKCdcTableWalsenderTest, DrainOfTableDroppedFromPublicationSurvivesMasterFailover) {
  TestDrainAcrossMasterFailover(
      "CREATE PUBLICATION pub FOR TABLE t1, t2", "ALTER PUBLICATION pub DROP TABLE t2");
}

// YSQL drops only a table that no table-list publication names.
TEST_F(CDCSDKCdcTableWalsenderTest, DrainOfDroppedTableSurvivesMasterFailover) {
  TestDrainAcrossMasterFailover("CREATE PUBLICATION pub FOR ALL TABLES", "DROP TABLE t2");
}

// CDCSDKTestBase packs the row of an UPDATE that sets every non-key column. With
// ysql_mark_update_packed_row, the CDC service reports it as an update, with its before image.
TEST_F(CDCSDKCdcTableWalsenderTest, UpdatesOfPackedRow) {
  TestUpdatesOfPackedRow(
      "I - 1,1; U 1,1 2,1; U 2,1 3,3",
      "BEGIN\n"
      "table public.t1: INSERT: id[integer]:1 a[integer]:1 b[integer]:1\n"
      "COMMIT\n"
      "BEGIN\n"
      "table public.t1: UPDATE: old-key: id[integer]:1 a[integer]:1 b[integer]:1 "
      "new-tuple: id[integer]:1 a[integer]:2 b[integer]:1\n"
      "COMMIT\n"
      "BEGIN\n"
      "table public.t1: UPDATE: old-key: id[integer]:1 a[integer]:2 b[integer]:1 "
      "new-tuple: id[integer]:1 a[integer]:3 b[integer]:3\n"
      "COMMIT\n");
}

// Without ysql_mark_update_packed_row, only the UPDATE of all non-key columns, which writes a
// packed row, comes as an insert.
TEST_F(CDCSDKCdcTableWalsenderTest, UpdatesOfPackedRowUnmarked) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_mark_update_packed_row) = false;
  TestUpdatesOfPackedRow(
      "I - 1,1; U 1,1 2,1; I - 3,3",
      "BEGIN\n"
      "table public.t1: INSERT: id[integer]:1 a[integer]:1 b[integer]:1\n"
      "COMMIT\n"
      "BEGIN\n"
      "table public.t1: UPDATE: old-key: id[integer]:1 a[integer]:1 b[integer]:1 "
      "new-tuple: id[integer]:1 a[integer]:2 b[integer]:1\n"
      "COMMIT\n"
      "BEGIN\n"
      "table public.t1: INSERT: id[integer]:1 a[integer]:3 b[integer]:3\n"
      "COMMIT\n");
}

// The client is killed at random times while rows are inserted, and connects again each time.
TEST_F(CDCSDKCdcTableWalsenderTest, WalsenderExactlyOnceAcrossClientKills) {
  constexpr int kNumKills = 10;
  auto conn = ASSERT_RESULT(SetUpStreamedTable());

  ASSERT_NO_FATALS(RunExactlyOnce(conn, [&](Client* client) {
    for (int i = 0; i < kNumKills; ++i) {
      SleepFor(MonoDelta::FromMilliseconds(RandomUniformInt(500, 3000)) * kTimeMultiplier);
      KillClient(client, SIGKILL);
      ASSERT_OK(StartClient(client));
    }
  }));
}

// The tservers that do not run postgres restart while rows are inserted and streamed.
TEST_F(CDCSDKCdcTableWalsenderTest, WalsenderExactlyOnceAcrossTserverRestarts) {
  auto conn = ASSERT_RESULT(SetUpStreamedTable());

  ASSERT_NO_FATALS(RunExactlyOnce(conn, [&](Client* client) {
    for (int round = 0; round < 2; ++round) {
      for (const auto tserver_index : RestartableTservers()) {
        SleepFor(3s * kTimeMultiplier);
        StopTserver(tserver_index);
        // In one round for longer than a row in cdc_state goes without being written.
        SleepFor((round == 1 ? 20s : 2s) * kTimeMultiplier);
        ASSERT_OK(StartTserver(tserver_index));
        ASSERT_OK(EnsureClientRunning(client));
      }
    }
    SleepFor(3s * kTimeMultiplier);
  }, 180s * kTimeMultiplier));
}

// The CDC table's own tablet splits, and then the leader of each of its tablets moves, while rows
// are inserted and a walsender streams. The pollers write to the children and the new leaders, the
// walsender reads from them, and every row is streamed once.
TEST_F(CDCSDKCdcTableWalsenderTest, WalsenderExactlyOnceAcrossCdcTableSplitAndLeaderChange) {
  SetTabletSplitTestFlags();
  // One master: SplitTablet works with one only.
  auto conn = ASSERT_RESULT(SetUpStreamedTable());
  ASSERT_NO_FATALS(StartYbAdminClient());

  ASSERT_NO_FATALS(RunExactlyOnce(conn, [&](Client* client) {
    SleepFor(3s * kTimeMultiplier);

    const std::string cdc_table = master::kPgYbCdcChangesTableName;
    const auto cdc_tablet_ids = ASSERT_RESULT(TabletIds(cdc_table));
    ASSERT_NO_FATALS(SplitTablet(
        cdc_table, cdc_tablet_ids[0], static_cast<int>(cdc_tablet_ids.size()) + 1));
    ASSERT_OK(EnsureClientRunning(client));
    SleepFor(3s * kTimeMultiplier);

    for (const auto& tablet : ASSERT_RESULT(TabletLocations(cdc_table))) {
      google::protobuf::RepeatedPtrField<master::TabletLocationsPB> one_tablet;
      *one_tablet.Add() = tablet;
      size_t leader_index = 0;
      size_t follower_index = 0;
      GetTabletLeaderAndAnyFollowerIndex(one_tablet, &leader_index, &follower_index);
      ASSERT_OK(StepDownLeader(follower_index, tablet.tablet_id()));
      ASSERT_OK(EnsureClientRunning(client));
    }
    SleepFor(3s * kTimeMultiplier);
  }));
}

// The master leader changes three times while rows are inserted and a walsender streams. Each new
// leader takes over the assignment of the pollers, and the sys catalog tablet's poller moves with
// its leader. Every row is streamed once.
TEST_F(CDCSDKCdcTableWalsenderTest, WalsenderExactlyOnceAcrossMasterFailoversUnderLoad) {
  ASSERT_OK(SetUpCluster(3 /* num_masters */));
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  ASSERT_OK(CreateTextSlot(conn, "slot1"));

  ASSERT_NO_FATALS(RunExactlyOnce(conn, [&](Client* client) {
    for (int i = 0; i < 3; ++i) {
      SleepFor(3s * kTimeMultiplier);
      ASSERT_OK(test_cluster()->StepDownMasterLeaderAndWaitForNewLeader());
      ASSERT_OK(EnsureClientRunning(client));
    }
    SleepFor(3s * kTimeMultiplier);
  }));
}

// t2 is dropped from the publication and added back while both tables are written and a walsender
// streams a slot bound to the publication. t1 is streamed exactly once throughout. Of t2, a row
// written while it is out of the publication is not streamed, and one written after it is back is.
TEST_F(CDCSDKCdcTableWalsenderTest, WalsenderExactlyOnceAcrossPublicationChangeUnderLoad) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(CreateTestTable(conn, "t2"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1, t2"));
  // Bound to the publication, so that its pollers follow the publication's tables, and pgoutput,
  // the plugin that filters by publication. A slot of pg_create_logical_replication_slot has every
  // table.
  ASSERT_OK(CreatePublicationSlot("pub", "slot1"));
  // Can fail on a conflict with the inserts.
  const auto execute_until_done = [&conn](const std::string& statement) {
    return LoggedWaitFor(
        [&] {
          const auto status = conn.Execute(statement);
          WARN_NOT_OK(status, statement);
          return status.ok();
        },
        kTimeout, statement);
  };

  Client client{"slot1", "pub"};
  ASSERT_OK(StartClient(&client));
  TestThreadHolder insert_threads;
  StartInserts(&insert_threads, "t1");
  StartInserts(&insert_threads, "t2");
  SleepFor(3s * kTimeMultiplier);
  ASSERT_OK(execute_until_done("ALTER PUBLICATION pub DROP TABLE t2"));
  // StartInserts writes positive ids only.
  ASSERT_OK(conn.Execute("INSERT INTO t2 VALUES (-1, 'out')"));
  SleepFor(3s * kTimeMultiplier);
  ASSERT_OK(EnsureClientRunning(&client));
  ASSERT_OK(execute_until_done("ALTER PUBLICATION pub ADD TABLE t2"));
  ASSERT_OK(conn.Execute("INSERT INTO t2 VALUES (0, 'back')"));
  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> {
        RETURN_NOT_OK(EnsureClientRunning(&client));
        return VERIFY_RESULT(StreamedIds(client, "t2")).contains(0);
      },
      kTimeout, "Wait for the row of t2 written after it was added back"));
  SleepFor(3s * kTimeMultiplier);
  insert_threads.Stop();

  ASSERT_OK(WaitForAllStreamed(conn, "t1", &client, 120s * kTimeMultiplier));
  KillClient(&client, SIGINT);
  ASSERT_FALSE(ASSERT_RESULT(StreamedIds(client, "t2")).contains(-1));
  ASSERT_NO_FATALS(VerifyExactlyOnce(conn, "t1", client.sessions));
}

// A tserver joins the cluster, and later a tserver is blacklisted and stopped, while rows are
// inserted and a walsender streams. Tablets, and their pollers, move to the new tserver and off the
// blacklisted one, and every row is streamed once.
TEST_F(CDCSDKCdcTableWalsenderTest, WalsenderExactlyOnceAcrossTserverAddAndRemove) {
  auto conn = ASSERT_RESULT(SetUpStreamedTable());
  ASSERT_NO_FATALS(StartYbAdminClient());

  ASSERT_NO_FATALS(RunExactlyOnce(conn, [&](Client* client) {
    SleepFor(3s * kTimeMultiplier);

    const auto removed_index = RestartableTservers()[0];
    ASSERT_OK(test_cluster()->AddTabletServer());
    ASSERT_OK(test_cluster()->WaitForAllTabletServers());
    const auto added_index = test_cluster()->num_tablet_servers() - 1;
    const auto added_uuid =
        test_cluster()->mini_tablet_server(added_index)->server()->permanent_uuid();
    // A poller runs on the leader of its tablet. The load balancer gives the new tserver replicas
    // of the polled tablets, but need not make it the leader of one, so the test does.
    bool leader_moved = false;
    ASSERT_OK(LoggedWaitFor(
        [&] {
          if (PolledTabletsByTserver().contains(added_index)) {
            return true;
          }
          // Fails until the new tserver is a voter of the tablet.
          for (const auto& tablet_id : PolledTablets()) {
            if (!leader_moved) {
              leader_moved =
                  yb_admin_client_->LeaderStepDownWithNewLeader(tablet_id, added_uuid).ok();
            }
          }
          return false;
        },
        120s * kTimeMultiplier, "Wait for a polled tablet's leader to move to the new tserver"));
    ASSERT_OK(EnsureClientRunning(client));
    SleepFor(3s * kTimeMultiplier);

    ASSERT_OK(yb_admin_client_->ChangeBlacklist(
        {TserverAddress(removed_index)}, true /* add */, false /* blacklist_leader */));
    ASSERT_OK(LoggedWaitFor(
        [&] {
          return !PolledTabletsByTserver().contains(removed_index) &&
                 !std::ranges::contains(SysCatalogPollingTservers(), removed_index);
        },
        120s * kTimeMultiplier, "Wait for the pollers to leave the blacklisted tserver"));
    StopTserver(removed_index);
    ASSERT_OK(EnsureClientRunning(client));
    SleepFor(3s * kTimeMultiplier);
  }));
}

// The tserver that runs postgres restarts right after changes that the client has not confirmed
// yet, which ends its walsender. The client connects again and resumes from what the slot
// confirmed.
TEST_F(CDCSDKCdcTableWalsenderTest, WalsenderResumesAcrossPostgresTserverRestart) {
  auto conn = ASSERT_RESULT(SetUpStreamedTable());

  Client client{"slot1"};
  ASSERT_OK(StartClient(&client));
  for (int round = 0; round < 3; ++round) {
    // Rows on their own and in transactions over several tablets.
    const int base = round * 1000;
    for (int i = 0; i < 20; ++i) {
      ASSERT_OK(conn.ExecuteFormat("INSERT INTO t1 VALUES ($0, 'a')", base + 5 * i + 1));
      ASSERT_OK(InsertRows(conn, "t1", base + 5 * i + 2, base + 5 * i + 5));
    }
    if (round == 2) {
      break;
    }
    StopTserver(test_cluster_.pg_ts_idx_);
    ASSERT_OK(StartTserver(test_cluster_.pg_ts_idx_));
    conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
    ASSERT_OK(EnsureClientRunning(&client));
  }

  ASSERT_OK(WaitForAllStreamed(conn, "t1", &client, 120s * kTimeMultiplier));
  KillClient(&client, SIGINT);
  LOG(INFO) << "The client connected " << client.sessions.size() << " times";
  ASSERT_NO_FATALS(VerifyExactlyOnce(conn, "t1", client.sessions));
}

// A table is created in a FOR ALL TABLES publication, and the master leader changes before its
// background task has stored that the internal stream has the table. Its rows are still streamed,
// also when it is dropped after the change: the new leader must not delete its tablets before they
// are polled.
void CDCSDKCdcTableSystemTest::TestTableCreatedBeforeMasterFailover(bool drop) {
  ASSERT_OK(SetUpCluster(3 /* num_masters */));
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR ALL TABLES"));
  ASSERT_OK(CreateTextSlot(conn, "slot1"));

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_catalog_manager_cdc_bg_task_wait_ms) = 15000 * kTimeMultiplier;
  // For a pass of the background task that is under way.
  SleepFor(2s * kTimeMultiplier);
  ASSERT_OK(CreateTestTable(conn, "t3"));
  ASSERT_OK(InsertRows(conn, "t3", 1, 10));
  // Otherwise the failover comes after the background task, and the test covers nothing.
  ASSERT_FALSE(ASSERT_RESULT(InternalStreamTables())
                   .contains(ASSERT_RESULT(GetTestTable("t3")).table_id));
  ASSERT_OK(test_cluster()->StepDownMasterLeaderAndWaitForNewLeader());
  if (drop) {
    ASSERT_OK(conn.Execute("DROP TABLE t3"));
  }
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (1, 'a')"));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_catalog_manager_cdc_bg_task_wait_ms) = 1000;

  const auto out_file = GetTestPath("walsender.out");
  auto recvlogical = ASSERT_RESULT(StartRecvlogical("slot1", out_file));
  std::string output;
  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> {
        output = VERIFY_RESULT(ReadOutput(out_file));
        return !InsertedIds(output, "t1").empty();
      },
      kTimeout, "Wait for the insert into t1 to be streamed"));
  ASSERT_EQ(
      SortedTransactions(output, "t3"), (std::vector<std::vector<int>>{IdRange(1, 10), {}}))
      << output;

  ASSERT_OK(StopRecvlogical(*recvlogical));
}

TEST_F(CDCSDKCdcTableWalsenderTest, TableCreatedBeforeMasterFailover) {
  TestTableCreatedBeforeMasterFailover(false /* drop */);
}

TEST_F(CDCSDKCdcTableWalsenderTest, TableCreatedBeforeMasterFailoverAndDroppedAfter) {
  TestTableCreatedBeforeMasterFailover(true /* drop */);
}

// While rows are inserted and streamed, at random: a tserver that does not run postgres restarts,
// the master restarts, a tablet splits, a column is added, or the client is killed. Every
// row is streamed by PostgreSQL's contract for a slot. The kinds of event come in a shuffled
// order, each once per round. Runs for YB_CDC_TABLE_CHAOS_SECS seconds, 60 by default; a soak run
// sets it higher.
TEST_F(CDCSDKCdcTableWalsenderTest, WalsenderExactlyOnceUnderChaos) {
  const char* secs = std::getenv("YB_CDC_TABLE_CHAOS_SECS");
  const auto duration = MonoDelta::FromSeconds(secs ? std::atoi(secs) : 60);
  constexpr size_t kMaxTablets = 6;
  SetTabletSplitTestFlags();
  // One master: SplitTablet works with one only.
  auto conn = ASSERT_RESULT(SetUpStreamedTable());

  ASSERT_NO_FATALS(RunExactlyOnce(conn, [&](Client* client) {
    const auto tservers = RestartableTservers();
    int num_columns = 0;
    std::vector<int> kinds{0, 1, 2, 3, 4};
    size_t next_kind = kinds.size();
    const auto deadline = CoarseMonoClock::now() + duration;
    while (CoarseMonoClock::now() < deadline) {
      SleepFor(MonoDelta::FromMilliseconds(RandomUniformInt(2000, 4000)) * kTimeMultiplier);
      if (next_kind == kinds.size()) {
        std::shuffle(kinds.begin(), kinds.end(), ThreadLocalRandom());
        next_kind = 0;
      }
      switch (kinds[next_kind++]) {
        case 0: {
          const auto tserver_index = tservers[RandomUniformInt<size_t>(0, tservers.size() - 1)];
          StopTserver(tserver_index);
          SleepFor(MonoDelta::FromSeconds(RandomUniformInt(1, 5)) * kTimeMultiplier);
          ASSERT_OK(StartTserver(tserver_index));
          break;
        }
        case 1:
          ASSERT_OK(
              StopAndStartMaster(MonoDelta::FromSeconds(RandomUniformInt(1, 3)) * kTimeMultiplier));
          ASSERT_OK(test_cluster()->WaitForAllTabletServers());
          break;
        case 2: {
          const auto tablet_ids = ASSERT_RESULT(TabletIds("t1"));
          if (tablet_ids.size() < kMaxTablets) {
            LOG(INFO) << "Splitting a tablet of t1";
            ASSERT_NO_FATALS(SplitTablet(
                "t1", tablet_ids[RandomUniformInt<size_t>(0, tablet_ids.size() - 1)],
                static_cast<int>(tablet_ids.size()) + 1));
          }
          break;
        }
        case 3: {
          ++num_columns;
          LOG(INFO) << "Adding column c" << num_columns;
          // Retried, since it can fail on a conflict with the inserts, so that every DDL of the run
          // lands. IF NOT EXISTS covers a try that failed after it committed.
          ASSERT_OK(LoggedWaitFor(
              [&]() -> Result<bool> {
                const auto status = conn.ExecuteFormat(
                    "ALTER TABLE t1 ADD COLUMN IF NOT EXISTS c$0 INT", num_columns);
                WARN_NOT_OK(status, "Adding a column");
                return status.ok();
              },
              kTimeout, Format("Add column c$0", num_columns)));
          break;
        }
        case 4:
          LOG(INFO) << "Killing the client";
          KillClient(client, SIGKILL);
          break;
      }
      ASSERT_OK(EnsureClientRunning(client));
    }
  }, 300s * kTimeMultiplier));
}

INSTANTIATE_TEST_CASE_P(
    Plugin, CDCSDKCdcTableDdlInTransactionTest, ::testing::Bool(),
    [](const testing::TestParamInfo<bool>& info) {
      return info.param ? "Pgoutput" : "TestDecoding";
    });

// The client gets a transaction with DDL and is killed before it confirms it. Long after, when
// neither the pollers nor cdc_state hold the transaction's catalog intents any more, the next
// client gets the transaction again, whole and decoded the same: the sys catalog keeps them for
// the slot.
TEST_P(CDCSDKCdcTableDdlInTransactionTest, ResendsUnconfirmedTransactionWithDdl) {
  // So that a sys catalog barrier that is not held moves within the test's wait.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_update_min_cdc_indices_master_interval_secs) = 1;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdcsdk_retention_barrier_no_revision_interval_secs) = 0;
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  ASSERT_OK(CreateSlotOfPlugin(conn));
  const auto t1_filter = ASSERT_RESULT(TableFilter("t1"));
  Result<std::string> (*decode)(const std::string&) =
      pgoutput() ? &DecodePgoutputWithRelations : nullptr;
  const auto start = [&](const std::string& out_file, const std::vector<std::string>& args) {
    return pgoutput() ? StartPgoutputRecvlogical("slot1", "pub", out_file, args)
                      : StartRecvlogical("slot1", out_file, args);
  };

  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (1, 'a')"));
  const auto out1 = GetTestPath("walsender1.out");
  auto recvlogical = ASSERT_RESULT(start(out1, kAckOften));
  const auto first = Expected(
      "BEGIN\n"
      "table public.t1: INSERT: id[integer]:1 v[text]:'a'\n"
      "COMMIT\n",
      "BEGIN\n"
      "t1 RELATION id:23 v:25\n"
      "t1 INSERT id=1 v=a\n"
      "COMMIT\n");
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out1, first, decode)), first);
  const auto commit_time_1 = ASSERT_RESULT(CommitTimeOfInsert(conn, t1_filter, 1));
  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> {
        return VERIFY_RESULT(ConfirmedFlush(conn, "slot1")) >= commit_time_1;
      },
      kTimeout, "Wait for the slot to confirm the first transaction"));
  ASSERT_OK(StopRecvlogical(*recvlogical));
  const auto confirmed = ASSERT_RESULT(ConfirmedFlush(conn, "slot1"));

  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (2, 'b')"));
  ASSERT_OK(conn.Execute("ALTER TABLE t1 ADD COLUMN c INT"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (3, 'c', 3)"));
  ASSERT_OK(conn.Execute("ALTER TABLE t1 RENAME COLUMN v TO w"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (4, 'd', 4)"));
  ASSERT_OK(conn.Execute("COMMIT"));
  ASSERT_OK(WaitForChanges(conn, 4, t1_filter));
  const auto second = Expected(
      "BEGIN\n"
      "table public.t1: INSERT: id[integer]:2 v[text]:'b'\n"
      "table public.t1: INSERT: id[integer]:3 v[text]:'c' c[integer]:3\n"
      "table public.t1: INSERT: id[integer]:4 w[text]:'d' c[integer]:4\n"
      "COMMIT\n",
      "BEGIN\n"
      "t1 RELATION id:23 v:25\n"
      "t1 INSERT id=2 v=b\n"
      "t1 RELATION id:23 v:25 c:23\n"
      "t1 INSERT id=3 v=c c=3\n"
      "t1 RELATION id:23 w:25 c:23\n"
      "t1 INSERT id=4 w=d c=4\n"
      "COMMIT\n");

  // A client that confirms nothing for an hour.
  const auto out2 = GetTestPath("walsender2.out");
  recvlogical = ASSERT_RESULT(start(out2, {"--fsync-interval=3600", "--status-interval=3600"}));
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out2, second, decode)), second);
  ASSERT_OK(recvlogical->Kill(SIGKILL));
  ASSERT_NOK(recvlogical->Wait());
  ASSERT_OK(WaitForSlotInactive("slot1"));
  ASSERT_EQ(ASSERT_RESULT(ConfirmedFlush(conn, "slot1")), confirmed);
  // The sys catalog would have released the intents by now, were they not held for the slot.
  ASSERT_NO_FATALS(WaitForSysCatalogBarrierUpdate());

  const auto out3 = GetTestPath("walsender3.out");
  recvlogical = ASSERT_RESULT(start(out3, kAckOften));
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out3, second, decode)), second);
  ASSERT_NO_FATALS(ExpectNoMoreOutput(out3, second, decode));
  ASSERT_OK(StopRecvlogical(*recvlogical));
}

// The client is killed and connects again right as a tablet splits and its children's pollers
// start, and is killed again once they run. Every row is streamed by PostgreSQL's contract for a
// slot.
TEST_F(CDCSDKCdcTableWalsenderTest, WalsenderExactlyOnceAcrossSplitAndClientRestart) {
  SetTabletSplitTestFlags();
  // One master: SplitTablet works with one only.
  auto conn = ASSERT_RESULT(SetUpStreamedTable(1 /* num_tablets */));

  ASSERT_NO_FATALS(RunExactlyOnce(conn, [&](Client* client) {
    for (int round = 0; round < 2; ++round) {
      SleepFor(3s * kTimeMultiplier);
      const auto tablet_ids = ASSERT_RESULT(TabletIds("t1"));
      KillClient(client, SIGKILL);
      ASSERT_NO_FATALS(
          SplitTablet("t1", tablet_ids[0], static_cast<int>(tablet_ids.size()) + 1));
      ASSERT_OK(StartClient(client));
      ASSERT_OK(WaitForPollersOfCurrentTablets("t1"));
      SleepFor(2s * kTimeMultiplier);
      KillClient(client, SIGKILL);
      ASSERT_OK(StartClient(client));
    }
    SleepFor(3s * kTimeMultiplier);
  }));
}

// Reads of the CDC table fail at random with a read restart, which the reader retries by reading
// the window again. The walsender streams on, with no gap and nothing twice.
// Disabled: no restart reaches the reader, so the test fails its own check that one did. The reads
// of pg_yb_cdc_changes are non-transactional and the tablet picks their read time with no
// uncertainty window (read == global_limit), which neither a real restart nor
// TEST_inject_read_restart_with_probability can hit, with or without object locks.
TEST_F(CDCSDKCdcTableWalsenderTest, DISABLED_WalsenderReadsAgainOnReadRestart) {
  auto conn = ASSERT_RESULT(SetUpStreamedTable());
  // The read restarts that tablets of the CDC table have sent back to a reader. Only the walsender
  // reads the CDC table while the restarts are injected.
  const auto cdc_table_read_restarts = [this] {
    uint64_t result = 0;
    for (const auto& peer : ListTabletPeers(
             test_cluster(), ListPeersFilter::kAll, UserTabletsOnly::kFalse)) {
      const auto tablet = peer->shared_tablet_maybe_null();
      if (tablet && tablet->metrics() &&
          tablet->metadata()->table_name() == master::kPgYbCdcChangesTableName) {
        result += tablet->metrics()->Get(tablet::TabletCounters::kRestartReadRequests);
      }
    }
    return result;
  };

  Client client{"slot1"};
  ASSERT_OK(StartClient(&client));
  TestThreadHolder insert_threads;
  StartInserts(&insert_threads, "t1");
  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> { return !VERIFY_RESULT(StreamedIds(client, "t1")).empty(); },
      kTimeout, "Wait for the client to stream"));
  const auto restarts_before = cdc_table_read_restarts();
  // Only a read whose time has an uncertainty window, as that of a transaction that the reader
  // begins, gets one.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_inject_read_restart_with_probability) = 0.2;
  SleepFor(20s * kTimeMultiplier);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_inject_read_restart_with_probability) = 0;
  // Without restarts sent to the reader, the test would pass without retrying a read.
  ASSERT_GT(cdc_table_read_restarts(), restarts_before);
  SleepFor(2s * kTimeMultiplier);
  insert_threads.Stop();

  ASSERT_OK(WaitForAllStreamed(conn, "t1", &client, 120s * kTimeMultiplier));
  KillClient(&client, SIGINT);
  // The walsender never failed.
  ASSERT_EQ(client.sessions.size(), 1);
  ASSERT_NO_FATALS(VerifyExactlyOnce(conn, "t1", client.sessions));
}

TEST_P(CDCSDKCdcTablePollerFlagTest, ExactlyOnceThroughDdlSplitAndRestart) {
  ASSERT_NO_FATALS(StreamExactlyOnceThroughDdlSplitAndRestart());
}

// A published table that nobody writes does not hold the CDC safe time back while another one is
// written, nor does a database where nothing is written. A change after a long idle stretch comes
// out promptly. The lags depend on the host, so they are only logged: a held safe time never
// reaches the time of the check, and a poll delay that grew with idleness would come close to the
// idle stretch.
TEST_F(CDCSDKCdcTableWalsenderTest, IdleTablesDoNotHoldTheSafeTime) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1", 1 /* num_tablets */));
  ASSERT_OK(CreateTestTable(conn, "t2", 1 /* num_tablets */));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1, t2"));
  ASSERT_OK(CreateTextSlot(conn, "slot1"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  ASSERT_OK(WaitForCdcSafeTimeOnAllTservers(database_oid));

  Client client{"slot1"};
  ASSERT_OK(StartClient(&client));
  ASSERT_OK(conn.Execute("INSERT INTO t2 VALUES (1, 'x')"));
  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> { return VERIFY_RESULT(StreamedIds(client, "t2")).contains(1); },
      kTimeout, "Wait for the first row of t2"));

  // t2 idle while t1 is written.
  auto max_lag = MonoDelta::kZero;
  for (int i = 1; i <= 40; ++i) {
    ASSERT_OK(conn.ExecuteFormat("INSERT INTO t1 VALUES ($0, 'a')", i));
    SleepFor(500ms);
    if (i > 6) {
      max_lag = std::max(max_lag, ASSERT_RESULT(CdcSafeTimeLag(database_oid)));
    }
  }
  LOG(INFO) << "The CDC safe time lagged by at most " << max_lag << " while only t1 was written";
  ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));

  // Nothing written for a while.
  const MonoDelta kIdle = 30s * kTimeMultiplier;
  SleepFor(kIdle);
  const auto idle_lag = ASSERT_RESULT(CdcSafeTimeLag(database_oid));
  LOG(INFO) << "The CDC safe time lags by " << idle_lag << " after " << kIdle << " of no writes";
  ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));

  const auto idle_end = CoarseMonoClock::now();
  ASSERT_OK(conn.Execute("INSERT INTO t2 VALUES (2, 'y')"));
  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> { return VERIFY_RESULT(StreamedIds(client, "t2")).contains(2); },
      kTimeout, "Wait for the row of t2 inserted after idleness"));
  const MonoDelta latency(CoarseMonoClock::now() - idle_end);
  LOG(INFO) << "The row inserted after idleness was streamed after " << latency;
  ASSERT_LT(latency, kIdle / 2);
  KillClient(&client, SIGINT);
}

TEST_P(CDCSDKCdcTablePackedRowTest, UpdatesAcrossSplitAndRewrite) {
  const auto [pgoutput, replica_identity] = GetParam();
  SetTabletSplitTestFlags();
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(conn.Execute(
      "CREATE TABLE t1 (id INT PRIMARY KEY, a INT, b INT) SPLIT INTO 1 TABLETS"));
  ASSERT_OK(conn.ExecuteFormat("ALTER TABLE t1 REPLICA IDENTITY $0", replica_identity));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  ASSERT_OK(pgoutput ? CreatePgoutputSlot(conn, "slot1") : CreateTextSlot(conn, "slot1"));

  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (1, 1, 1)"));
  // Rows for the split to divide.
  ASSERT_OK(conn.Execute("INSERT INTO t1 SELECT i, i, i FROM generate_series(100, 149) i"));
  ASSERT_OK(conn.Execute("UPDATE t1 SET a = 2 WHERE id = 1"));
  ASSERT_OK(conn.Execute("UPDATE t1 SET a = 3, b = 3 WHERE id = 1"));
  ASSERT_NO_FATALS(SplitTablet("t1", ASSERT_RESULT(TabletIds("t1"))[0], 2));
  ASSERT_OK(conn.Execute("UPDATE t1 SET a = 4, b = 4 WHERE id = 1"));
  ASSERT_OK(conn.Execute("ALTER TABLE t1 ALTER COLUMN b TYPE BIGINT"));
  ASSERT_OK(conn.Execute("UPDATE t1 SET a = 5, b = 5 WHERE id = 1"));

  std::string expected;
  if (pgoutput && replica_identity == "FULL") {
    expected =
        "t1 UPDATE id=1 a=1 b=1 -> id=1 a=2 b=1\n"
        "t1 UPDATE id=1 a=2 b=1 -> id=1 a=3 b=3\n"
        "t1 UPDATE id=1 a=3 b=3 -> id=1 a=4 b=4\n"
        "t1 UPDATE id=1 a=4 b=4 -> id=1 a=5 b=5\n";
  } else if (pgoutput) {
    expected =
        "t1 UPDATE id=1 a=2 b=1\n"
        "t1 UPDATE id=1 a=3 b=3\n"
        "t1 UPDATE id=1 a=4 b=4\n"
        "t1 UPDATE id=1 a=5 b=5\n";
  } else {
    expected = Format(
        "table public.t1: UPDATE: id[integer]:1 a[integer]:2 b[integer]:$0\n"
        "table public.t1: UPDATE: id[integer]:1 a[integer]:3 b[integer]:3\n"
        "table public.t1: UPDATE: id[integer]:1 a[integer]:4 b[integer]:4\n"
        "table public.t1: UPDATE: id[integer]:1 a[integer]:5 b[bigint]:5\n",
        replica_identity == "CHANGE" ? "unchanged-toast-datum" : "1");
  }

  const auto out_file = GetTestPath("walsender.out");
  auto recvlogical = ASSERT_RESULT(
      pgoutput ? StartPgoutputRecvlogical("slot1", "pub", out_file)
               : StartRecvlogical("slot1", out_file));
  std::string updates;
  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> {
        auto output = VERIFY_RESULT(ReadOutput(out_file));
        if (pgoutput) {
          output = VERIFY_RESULT(DecodePgoutput(output));
        }
        updates = LinesWith(output, "UPDATE");
        return std::ranges::count(updates, '\n') >= 4;
      },
      kTimeout, "Wait for the four updates"));
  ASSERT_EQ(updates, expected);

  ASSERT_OK(StopRecvlogical(*recvlogical));
}

// A table that joins the tablet of a tablegroup whose tables are already polled. Its changes come
// out like those of any new table of the publication.
// Disabled: the joining table's rows are dropped (colocation is future work).
TEST_F(CDCSDKCdcTableWalsenderTest, DISABLED_WalsenderStreamsTableJoiningPolledColocatedTablet) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(conn.Execute("CREATE TABLEGROUP tg"));
  ASSERT_OK(conn.Execute("CREATE TABLE t1 (id INT PRIMARY KEY, v TEXT) TABLEGROUP tg"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR ALL TABLES"));
  ASSERT_OK(CreateTextSlot(conn, "slot1"));

  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (1, 'a')"));
  ASSERT_OK(WaitForChanges(conn, 1, ASSERT_RESULT(TableFilter("t1"))));
  const auto out_file = GetTestPath("walsender.out");
  auto recvlogical = ASSERT_RESULT(StartRecvlogical("slot1", out_file));
  const std::string kFirst =
      "BEGIN\n"
      "table public.t1: INSERT: id[integer]:1 v[text]:'a'\n"
      "COMMIT\n";
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out_file, kFirst)), kFirst);

  ASSERT_OK(conn.Execute("CREATE TABLE t2 (id INT PRIMARY KEY, v TEXT) TABLEGROUP tg"));
  ASSERT_OK(conn.Execute("INSERT INTO t2 VALUES (1, 'x')"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (2, 'b')"));
  const std::string kAll =
      kFirst +
      "BEGIN\n"
      "table public.t2: INSERT: id[integer]:1 v[text]:'x'\n"
      "COMMIT\n"
      "BEGIN\n"
      "table public.t1: INSERT: id[integer]:2 v[text]:'b'\n"
      "COMMIT\n";
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out_file, kAll)), kAll);

  ASSERT_OK(StopRecvlogical(*recvlogical));
}

// Twelve slots of one publication stream under a steady write load, each exactly once.
TEST_F(CDCSDKCdcTableWalsenderTest, ManySlotsStreamUnderLoad) {
  constexpr int kNumSlots = 12;
  // The clients all connect to one tserver, whose walsenders are capped at 10 by default.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_pg_conf_csv) = Format("max_wal_senders=$0", 2 * kNumSlots);
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  std::vector<Client> clients(kNumSlots);
  for (int i = 0; i < kNumSlots; ++i) {
    clients[i].slot_name = Format("slot$0", i + 1);
    ASSERT_OK(CreateTextSlot(conn, clients[i].slot_name));
  }
  for (auto& client : clients) {
    ASSERT_OK(StartClient(&client));
  }
  TestThreadHolder insert_threads;
  StartInserts(&insert_threads, "t1");
  SleepFor(20s * kTimeMultiplier);
  insert_threads.Stop();

  for (auto& client : clients) {
    ASSERT_OK(WaitForAllStreamed(conn, "t1", &client, 120s * kTimeMultiplier));
  }
  for (auto& client : clients) {
    KillClient(&client, SIGINT);
    ASSERT_EQ(client.sessions.size(), 1) << client.slot_name;
    ASSERT_NO_FATALS(VerifyExactlyOnce(conn, "t1", client.sessions)) << client.slot_name;
  }
}

// 100 tables created one after the other in a FOR ALL TABLES publication, each written right after
// it is created, while the walsender streams. Every row comes out. How far the CDC safe time lags
// while the new tables are set up for polling is logged: it is a performance target, and is above
// 60 s today.
TEST_F(CDCSDKCdcTableWalsenderTest, ManyTablesCreatedQuickly) {
  constexpr int kNumTables = 100;
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t0", 1 /* num_tablets */));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR ALL TABLES"));
  ASSERT_OK(CreateTextSlot(conn, "slot1"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  ASSERT_OK(WaitForCdcSafeTimeOnAllTservers(database_oid));
  const auto out_file = GetTestPath("walsender.out");
  auto recvlogical = ASSERT_RESULT(StartRecvlogical("slot1", out_file));

  std::atomic<int64_t> max_lag_micros{0};
  TestThreadHolder sampling_thread;
  sampling_thread.AddThreadFunctor(
      [this, database_oid, &max_lag_micros, &stop = sampling_thread.stop_flag()] {
        while (!stop.load(std::memory_order_acquire)) {
          const auto lag_delta = CdcSafeTimeLag(database_oid);
          if (lag_delta.ok()) {
            const auto lag = lag_delta->ToMicroseconds();
            auto current = max_lag_micros.load();
            while (lag > current && !max_lag_micros.compare_exchange_weak(current, lag)) {
            }
          }
          SleepFor(500ms);
        }
      });

  const auto start = CoarseMonoClock::now();
  for (int i = 1; i <= kNumTables; ++i) {
    ASSERT_OK(conn.ExecuteFormat(
        "CREATE TABLE t$0 (id INT PRIMARY KEY, v TEXT) SPLIT INTO 1 TABLETS", i));
    ASSERT_OK(conn.ExecuteFormat("INSERT INTO t$0 VALUES ($0, 'a')", i));
  }
  ASSERT_OK(conn.Execute("INSERT INTO t0 VALUES (0, 'last')"));
  LOG(INFO) << "Created " << kNumTables << " tables in "
            << MonoDelta(CoarseMonoClock::now() - start);

  std::string output;
  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> {
        output = VERIFY_RESULT(ReadOutput(out_file));
        return std::ranges::count(LinesWith(output, ": INSERT: "), '\n') >= kNumTables + 1;
      },
      180s * kTimeMultiplier, "Wait for the rows of every table"));
  LOG(INFO) << "All rows streamed " << MonoDelta(CoarseMonoClock::now() - start)
            << " after the first table was created";
  sampling_thread.Stop();
  const auto max_lag = MonoDelta::FromMicroseconds(max_lag_micros.load());
  LOG(INFO) << "The CDC safe time lagged by at most " << max_lag;
  for (int i = 1; i <= kNumTables; ++i) {
    ASSERT_EQ(InsertedIds(output, Format("t$0", i)), std::vector<int>{i}) << output;
  }
  ASSERT_TRUE(output.ends_with(
      "BEGIN\ntable public.t0: INSERT: id[integer]:0 v[text]:'last'\nCOMMIT\n"))
      << output;

  ASSERT_OK(StopRecvlogical(*recvlogical));
}

// A slot in a colocated database, whose tables share one tablet. The CDC table is not colocated.
// Disabled: it failed when the slot could not be created, before the CDC table was created outside
// the colocation tablet. It has not been run since (colocation is future work).
TEST_F(CDCSDKCdcTableWalsenderTest, DISABLED_SlotInColocatedDatabase) {
  ASSERT_OK(SetUpCluster());
  const std::string kDatabase = "cdb";
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(conn.ExecuteFormat("CREATE DATABASE $0 WITH colocation = true", kDatabase));
  auto cdb = ASSERT_RESULT(test_cluster_.ConnectToDB(kDatabase));
  ASSERT_OK(cdb.Execute("CREATE TABLE t1 (id INT PRIMARY KEY, v TEXT)"));
  ASSERT_OK(cdb.Execute("ALTER TABLE t1 REPLICA IDENTITY FULL"));
  ASSERT_OK(cdb.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  ASSERT_OK(CreateTextSlot(cdb, "slot1"));

  ASSERT_OK(cdb.Execute("INSERT INTO t1 VALUES (1, 'a')"));
  ASSERT_OK(cdb.Execute("UPDATE t1 SET v = 'b' WHERE id = 1"));
  const auto out_file = GetTestPath("walsender.out");
  auto recvlogical = ASSERT_RESULT(StartRecvlogical("slot1", out_file, {}, kDatabase));
  const std::string kExpected =
      "BEGIN\n"
      "table public.t1: INSERT: id[integer]:1 v[text]:'a'\n"
      "COMMIT\n"
      "BEGIN\n"
      "table public.t1: UPDATE: old-key: id[integer]:1 v[text]:'a' "
      "new-tuple: id[integer]:1 v[text]:'b'\n"
      "COMMIT\n";
  ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out_file, kExpected)), kExpected);

  ASSERT_OK(StopRecvlogical(*recvlogical));
}

}  // namespace yb::cdc
