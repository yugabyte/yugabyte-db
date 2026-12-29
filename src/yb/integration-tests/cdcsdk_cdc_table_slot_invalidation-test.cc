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

// Invalidation of the replication slots of a CDC table: which slots it takes, what an invalidated
// slot can still do, and that nothing reads for it by the time its changes are garbage collected.

#include <algorithm>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "yb/common/hybrid_time.h"

#include "yb/integration-tests/cdcsdk_cdc_table_reader_test_base.h"

#include "yb/master/catalog_manager_if.h"
#include "yb/master/cdcsdk_manager.h"
#include "yb/master/scoped_leader_shared_lock.h"

DECLARE_bool(TEST_tserver_disable_heartbeat);
DECLARE_bool(enable_cdc_table_slot_invalidation);
DECLARE_uint64(cdc_table_gc_interval_ms);
DECLARE_uint64(cdc_table_gc_retention_ms);
DECLARE_uint64(cdc_table_max_slot_retention_secs);
DECLARE_uint32(cdc_table_slot_invalidation_fence_ms);
DECLARE_uint32(cdc_table_unread_scan_interval_ms);
DECLARE_uint32(ysql_yb_cdc_table_slot_stats_report_interval_ms);

namespace yb::cdc {

class CDCSDKCdcTableSlotInvalidationTest : public CDCSDKCdcTableReaderTest {
 public:
  void SetUp() override {
    CDCSDKCdcTableReaderTest::SetUp();
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdc_table_gc_retention_ms) = 0;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdc_table_gc_interval_ms) = 100;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdc_table_unread_scan_interval_ms) = 500;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdc_table_slot_invalidation_fence_ms) =
        10000 * kTimeMultiplier;
    // The tests that are about it set it once their slots are where they should be.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdc_table_max_slot_retention_secs) = 0;
  }

  // What the master does to the slots of the test database, or to one of them.
  Status InvalidateSlots(const std::optional<xrepl::StreamId>& slot_id, const std::string& reason) {
    auto* catalog_manager = VERIFY_RESULT(LeaderCatalogManager());
    std::optional<master::LeaderEpoch> epoch;
    {
      SCOPED_LEADER_SHARED_LOCK(l, catalog_manager);
      RETURN_NOT_OK(l.first_failed_status());
      epoch = l.epoch();
    }
    return catalog_manager->GetCdcsdkManagerImpl().InvalidateSlots(
        VERIFY_RESULT(InternalStream())->namespace_id(), slot_id, reason,
        CoarseMonoClock::now() + kTimeout, *epoch);
  }

  Result<std::string> WalStatus(pgwrapper::PGConn& conn, const std::string& slot_name) {
    return conn.FetchRow<std::string>(Format(
        "SELECT wal_status FROM pg_replication_slots WHERE slot_name = '$0'", slot_name));
  }

  Status WaitForSlotLost(pgwrapper::PGConn& conn, const std::string& slot_name) {
    return LoggedWaitFor(
        [&]() -> Result<bool> { return VERIFY_RESULT(WalStatus(conn, slot_name)) == "lost"; },
        kTimeout, Format("Wait for slot $0 to be invalidated", slot_name));
  }

  // No replica has a bound above the time.
  Result<bool> NoReplicaBoundAbove(HybridTime time) {
    for (const auto& held : VERIFY_RESULT(ReplicaBounds())) {
      if (held.is_valid() && held > time) {
        return false;
      }
    }
    return true;
  }

  // What the client printed to stderr by the time it exited, which it has to do without a signal.
  Result<std::string> WaitForClientError(Subprocess& client, int stderr_fd) {
    int rc = 0;
    RETURN_NOT_OK(LoggedWaitFor(
        [&] { return client.WaitNoBlock(&rc).ok(); }, kTimeout, "Wait for the client to exit"));
    std::string error;
    char buf[4096];
    for (;;) {
      const auto n = read(stderr_fd, buf, sizeof(buf));
      if (n <= 0) {
        break;
      }
      error.append(buf, n);
    }
    LOG(INFO) << "The client exited with " << rc << ": " << error;
    SCHECK_NE(rc, 0, IllegalState, Format("The client exited with 0: $0", error));
    return error;
  }

  // Table t1 with rows 1 to 100, and two slots of its publication. The slow slot has confirmed
  // none of them, the fast one all.
  Status SetUpSlowAndFastSlots(pgwrapper::PGConn& conn) {
    RETURN_NOT_OK(CreateTestTable(conn, "t1"));
    RETURN_NOT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
    slow_ = VERIFY_RESULT(CreateHybridTimeSlot("pub", "slow"));
    fast_ = VERIFY_RESULT(CreateHybridTimeSlot("pub", "fast"));
    internal_stream_ = VERIFY_RESULT(InternalStream())->StreamId();
    t1_filter_ = VERIFY_RESULT(TableFilter("t1"));
    RETURN_NOT_OK(InsertRows(conn, "t1", 1, 100));
    RETURN_NOT_OK(WaitForChanges(conn, 100, t1_filter_));
    fast_acked_ = ClusterNow();
    return AckSlot(fast_, fast_acked_);
  }

  xrepl::StreamId slow_ = xrepl::StreamId::Nil();
  xrepl::StreamId fast_ = xrepl::StreamId::Nil();
  xrepl::StreamId internal_stream_ = xrepl::StreamId::Nil();
  HybridTime fast_acked_;
  std::string t1_filter_;
};

// The slot that has not read a change for too long is invalidated, and the garbage collection goes
// on from the other one, which stays valid.
TEST_F(CDCSDKCdcTableSlotInvalidationTest, SlotInvalidatedWhenBehind) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(SetUpSlowAndFastSlots(conn));
  // Not invalidated with cdc_table_max_slot_retention_secs = 0.
  ASSERT_OK(WaitForMasterPasses(3 /* restart_time_passes */, 0 /* barrier_passes */));
  ASSERT_NE(ASSERT_RESULT(WalStatus(conn, "slow")), "lost");
  ASSERT_LT(ASSERT_RESULT(RestartTime(internal_stream_)), fast_acked_.Decremented());

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdc_table_max_slot_retention_secs) = 5;
  ASSERT_OK(WaitForSlotLost(conn, "slow"));
  // The restart time of the fast slot is as old by now.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdc_table_max_slot_retention_secs) = 0;
  ASSERT_NE(ASSERT_RESULT(WalStatus(conn, "fast")), "lost");

  ASSERT_OK(WaitForRestartTime(internal_stream_, fast_acked_.Decremented()));
  ASSERT_OK(WaitForReplicaBoundsAtLeast(fast_acked_.Decremented()));
  ASSERT_OK(FlushAndCompact());
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t1_filter_)), 0);
  ASSERT_OK(AckSlot(fast_, ClusterNow()));
}

// A slot that has read everything is as far behind now as the last change is old, and that is no
// reason to invalidate it.
TEST_F(CDCSDKCdcTableSlotInvalidationTest, IdleSlotNotInvalidated) {
  // More than the 10 seconds between the acks of the changes that no table of the slot has.
  constexpr int kRetentionSecs = 25;
  // A walsender moves the slot of a client that has confirmed everything when it reports the
  // slot's statistics, and a slot that moves is not idle.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_yb_cdc_table_slot_stats_report_interval_ms) = 3600 * 1000;
  auto conn = ASSERT_RESULT(SetUpStreamedTable());
  const auto out_file = GetTestPath("slot1.out");
  auto client = ASSERT_RESULT(StartRecvlogical("slot1", out_file, kAckOften));
  ASSERT_OK(InsertRows(conn, "t1", 1, 10));
  ASSERT_OK(WaitForTransactions(out_file, 1));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdc_table_max_slot_retention_secs) = kRetentionSecs;

  const auto idle_since = ClusterNow();
  SleepFor(MonoDelta::FromSeconds(2 * kRetentionSecs));
  const auto restart_time = ASSERT_RESULT(RestartTime(stream_id_));
  LOG(INFO) << "Idle since " << idle_since << ", restart time " << restart_time;
  ASSERT_GT(
      ClusterNow().PhysicalDiff(restart_time), MonoDelta::FromSeconds(kRetentionSecs))
      << "The restart time moves without changes, so the test does not test an idle slot";
  ASSERT_NE(ASSERT_RESULT(WalStatus(conn, "slot1")), "lost");

  // The slot still streams.
  ASSERT_OK(InsertRows(conn, "t1", 11, 20));
  ASSERT_OK(WaitForTransactions(out_file, 2));
  ASSERT_OK(StopRecvlogical(*client));

  // Once it does not, the same time without reading a change is too long.
  ASSERT_OK(InsertRows(conn, "t1", 21, 30));
  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> { return VERIFY_RESULT(WalStatus(conn, "slot1")) == "lost"; },
      MonoDelta::FromSeconds(2 * kRetentionSecs) + kTimeout, "Wait for the slot to be lost"));
}

// A slot whose tables are quiet keeps up with the changes to the other tables, which its walsender
// reads and drops.
TEST_F(CDCSDKCdcTableSlotInvalidationTest, QuietSlotOfBusyDatabaseKeepsUp) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "quiet"));
  ASSERT_OK(CreateTestTable(conn, "busy"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub_quiet FOR TABLE quiet"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub_busy FOR TABLE busy"));
  const auto quiet_slot = ASSERT_RESULT(CreateHybridTimeSlot("pub_quiet", "quiet_slot"));
  ASSERT_RESULT(CreateHybridTimeSlot("pub_busy", "busy_slot"));
  const auto busy_filter = ASSERT_RESULT(TableFilter("busy"));

  const auto out_file = GetTestPath("quiet_slot.out");
  auto client = ASSERT_RESULT(StartRecvlogicalWithArgs(
      "quiet_slot", out_file,
      {"--status-interval=1", "--option=proto_version=1",
       "--option=publication_names=pub_quiet"}));
  for (int i = 0; i != 2; ++i) {
    ASSERT_OK(InsertRows(conn, "busy", 100 * i + 1, 100 * (i + 1)));
    ASSERT_OK(WaitForChanges(conn, 100 * (i + 1), busy_filter));
    const HybridTime last_commit(ASSERT_RESULT(conn.FetchRow<int64_t>(Format(
        "SELECT max(commit_time) FROM $0 WHERE $1", master::kPgYbCdcChangesTableName,
        busy_filter))));
    ASSERT_OK(LoggedWaitFor(
        [&]() -> Result<bool> { return VERIFY_RESULT(RestartTime(quiet_slot)) >= last_commit; },
        kTimeout, "Wait for the quiet slot to pass the changes of the busy table"));
  }

  // Not past a change of its own that the client has yet to confirm: it gets the row.
  ASSERT_OK(InsertRows(conn, "quiet", 1, 1));
  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> {
        return VERIFY_RESULT(ReadOutput(out_file)).find("quiet") != std::string::npos;
      },
      kTimeout, "Wait for the change of the quiet table"));
  ASSERT_OK(StopRecvlogical(*client));
}

// The walsender of a slot that gets invalidated ends with an error before the changes it reads go,
// having sent a prefix of the changes without a gap.
TEST_F(CDCSDKCdcTableSlotInvalidationTest, StreamingSlotStopsBeforeGc) {
  auto conn = ASSERT_RESULT(SetUpStreamedTable());
  const auto slot = ASSERT_RESULT(StreamOfSlot("slot1"));
  const auto internal_stream = stream_id_;
  const auto out_file = GetTestPath("slot1.out");
  auto args = kTestDecodingArgs;
  args.push_back("--no-loop");
  // It confirms nothing before it ends.
  args.push_back("--status-interval=0");
  args.push_back("--fsync-interval=0");
  auto client = MakeRecvlogical("slot1", out_file, args);
  client->PipeParentStderr();
  ASSERT_OK(client->Start());
  const int stderr_fd = client->ReleaseChildStderrFd();
  auto close_stderr = ScopeExit([stderr_fd] { close(stderr_fd); });

  std::atomic<int> last_id{0};
  TestThreadHolder threads;
  threads.AddThreadFunctor([this, &last_id, &stop = threads.stop_flag()] {
    auto insert_conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
    while (!stop.load()) {
      const auto id = last_id + 1;
      ASSERT_OK(insert_conn.ExecuteFormat("INSERT INTO t1 VALUES ($0, 'a')", id));
      last_id = id;
    }
  });
  ASSERT_OK(WaitForTransactions(out_file, 20));
  const auto restart_time = ASSERT_RESULT(RestartTime(internal_stream));

  ASSERT_OK(InvalidateSlots(slot, "for the test"));
  const auto error = ASSERT_RESULT(WaitForClientError(*client, stderr_fd));
  ASSERT_TRUE(ASSERT_RESULT(NoReplicaBoundAbove(restart_time)));
  ASSERT_STR_CONTAINS(error, "The replication slot has been invalidated: for the test");
  threads.Stop();

  const auto ids = InsertedIds(ASSERT_RESULT(ReadOutput(out_file)), "t1");
  ASSERT_GE(ids.size(), 20);
  for (size_t i = 0; i != ids.size(); ++i) {
    ASSERT_EQ(ids[i], i + 1);
  }

  // Without another slot, the bound becomes the time at which the slot is counted out.
  const HybridTime last_commit(ASSERT_RESULT(conn.FetchRow<int64_t>(Format(
      "SELECT max(commit_time) FROM $0", master::kPgYbCdcChangesTableName))));
  ASSERT_OK(WaitForReplicaBoundsAtLeast(last_commit.Incremented()));
  ASSERT_OK(FlushAndCompact());
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, ASSERT_RESULT(TableFilter("t1")))), 0);
}

// A tserver that does not hear from the master leader cannot know that a slot is still valid, so
// its walsenders stop. The slot can be streamed again after that.
TEST_F(CDCSDKCdcTableSlotInvalidationTest, ReadsStopWithoutHeartbeats) {
  auto conn = ASSERT_RESULT(SetUpStreamedTable());
  const auto out_file = GetTestPath("slot1.out");
  auto args = kTestDecodingArgs;
  args.push_back("--no-loop");
  auto client = MakeRecvlogical("slot1", out_file, args);
  client->PipeParentStderr();
  ASSERT_OK(client->Start());
  const int stderr_fd = client->ReleaseChildStderrFd();
  auto close_stderr = ScopeExit([stderr_fd] { close(stderr_fd); });
  ASSERT_OK(InsertRows(conn, "t1", 1, 10));
  ASSERT_OK(WaitForTransactions(out_file, 1));

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_tserver_disable_heartbeat) = true;
  const auto start = MonoTime::Now();
  const auto error = WaitForClientError(*client, stderr_fd);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_tserver_disable_heartbeat) = false;
  ASSERT_OK(error);
  ASSERT_STR_CONTAINS(*error, "has not heard from the master leader");
  LOG(INFO) << "The walsender stopped after " << MonoTime::Now() - start;

  ASSERT_OK(WaitForSlotInactive("slot1"));
  ASSERT_OK(InsertRows(conn, "t1", 11, 20));
  const auto out_file2 = GetTestPath("slot1_again.out");
  auto client2 = ASSERT_RESULT(StartRecvlogical("slot1", out_file2));
  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> {
        const auto ids = InsertedIds(VERIFY_RESULT(ReadOutput(out_file2)), "t1");
        return std::ranges::find(ids, 20) != ids.end();
      },
      kTimeout, "Wait for the slot to stream again"));
  ASSERT_NE(ASSERT_RESULT(WalStatus(conn, "slot1")), "lost");
  ASSERT_OK(StopRecvlogical(*client2));
}

TEST_F(CDCSDKCdcTableSlotInvalidationTest, InvalidatedSlotCanOnlyBeDropped) {
  auto conn = ASSERT_RESULT(SetUpStreamedTable());
  const auto slot = ASSERT_RESULT(StreamOfSlot("slot1"));
  ASSERT_OK(InsertRows(conn, "t1", 1, 10));
  const auto position = ASSERT_RESULT(Position(slot));
  ASSERT_OK(InvalidateSlots(slot, "for the test"));

  // Before every tserver has heard of it too.
  const auto error = ASSERT_RESULT(RecvlogicalError("slot1"));
  ASSERT_STR_CONTAINS(error, "can no longer access replication slot \"slot1\"");
  ASSERT_STR_CONTAINS(
      error, "This replication slot has been invalidated due to \"wal_removed\": for the test.");
  ASSERT_EQ(ASSERT_RESULT(WalStatus(conn, "slot1")), "lost");
  ASSERT_EQ(
      ASSERT_RESULT(conn.FetchRow<std::string>(
          "SELECT invalidation_reason FROM pg_replication_slots")),
      "wal_removed");

  // The tserver refuses acks from its next heartbeat on. Not with AckSlot, which retries on this
  // error.
  const auto ack = [&](HybridTime time) -> Status {
    cdc::UpdateAndPersistLSNRequestPB req;
    req.set_session_id(kVWALSessionId1);
    req.set_stream_id(slot.ToString());
    req.set_restart_lsn(time.ToUint64());
    req.set_confirmed_flush_lsn(time.ToUint64());
    req.set_table_based(true);
    cdc::UpdateAndPersistLSNResponsePB resp;
    rpc::RpcController rpc;
    RETURN_NOT_OK(cdc_proxy_->UpdateAndPersistLSN(req, &resp, &rpc));
    return resp.has_error() ? StatusFromPB(resp.error().status()) : Status::OK();
  };
  const std::string kAckError = "The replication slot has been invalidated: for the test";
  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> {
        // At the restart time of the slot, so that one that is still accepted leaves that as it is.
        const auto status = ack(std::get<2>(position));
        if (status.ok()) {
          return false;
        }
        SCHECK_STR_CONTAINS(status.ToString(), kAckError);
        return true;
      },
      kTimeout, "Wait for the ack to fail"));
  const auto last_position = ASSERT_RESULT(Position(slot));
  ASSERT_EQ(std::get<2>(last_position), std::get<2>(position));
  ASSERT_STR_CONTAINS(ack(ClusterNow()).ToString(), kAckError);
  ASSERT_EQ(ASSERT_RESULT(Position(slot)), last_position);

  // Also once it is counted out. It is not used again when the database gets a slot.
  ASSERT_OK(WaitForReplicaBoundsAtLeast(std::get<2>(position).Incremented()));
  ASSERT_STR_CONTAINS(ASSERT_RESULT(RecvlogicalError("slot1")), "can no longer access");
  ASSERT_NOK(CreateTextSlot(conn, "slot1"));
  ASSERT_OK(CreateTextSlot(conn, "slot2"));
  ASSERT_EQ(ASSERT_RESULT(WalStatus(conn, "slot1")), "lost");
  ASSERT_NE(ASSERT_RESULT(WalStatus(conn, "slot2")), "lost");

  ASSERT_OK(DropSlot("slot1"));
  ASSERT_EQ(ASSERT_RESULT(NumSlots(conn)), 1);
  ASSERT_OK(CreateTextSlot(conn, "slot1"));
  ASSERT_NE(ASSERT_RESULT(WalStatus(conn, "slot1")), "lost");
}

// The master leader changes between the invalidation of a slot and the end of its fence, and again
// after it. The first new leader keeps the changes for the whole fence and then counts the slot
// out, the second one does not bring it back.
TEST_F(CDCSDKCdcTableSlotInvalidationTest, InvalidationAcrossMasterFailover) {
  ASSERT_OK(SetUpCluster(3 /* num_masters */));
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(SetUpSlowAndFastSlots(conn));
  ASSERT_OK(WaitForMasterPasses(2 /* restart_time_passes */, 0 /* barrier_passes */));
  const auto slow_restart_time = ASSERT_RESULT(RestartTime(slow_));
  ASSERT_EQ(ASSERT_RESULT(RestartTime(internal_stream_)), slow_restart_time);

  ASSERT_OK(InvalidateSlots(slow_, "for the test"));
  const auto before_failover = MonoTime::Now();
  ASSERT_OK(test_cluster()->StepDownMasterLeaderAndWaitForNewLeader());
  ASSERT_OK(WaitForMasterPasses(2 /* restart_time_passes */, 0 /* barrier_passes */));
  ASSERT_EQ(ASSERT_RESULT(WalStatus(conn, "slow")), "lost");
  ASSERT_NE(ASSERT_RESULT(WalStatus(conn, "fast")), "lost");

  ASSERT_OK(WaitForRestartTime(internal_stream_, fast_acked_.Decremented()));
  // The slot was counted out no earlier than a fence after the new leader took over.
  ASSERT_GE(
      MonoTime::Now() - before_failover,
      MonoDelta::FromMilliseconds(FLAGS_cdc_table_slot_invalidation_fence_ms));
  ASSERT_OK(WaitForReplicaBoundsAtLeast(fast_acked_.Decremented()));

  ASSERT_OK(test_cluster()->StepDownMasterLeaderAndWaitForNewLeader());
  const auto acked = ClusterNow();
  ASSERT_OK(AckSlot(fast_, acked));
  ASSERT_OK(WaitForRestartTime(internal_stream_, acked.Decremented()));
  ASSERT_EQ(ASSERT_RESULT(WalStatus(conn, "slow")), "lost");
  ASSERT_OK(WaitForReplicaBoundsAtLeast(acked.Decremented()));
}

// Invalidating every slot of a database leaves it as if they were all dropped, and a new slot
// streams.
TEST_F(CDCSDKCdcTableSlotInvalidationTest, AllSlotsOfDatabaseInvalidated) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(SetUpSlowAndFastSlots(conn));

  // Until every node knows of invalidated slots.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_cdc_table_slot_invalidation) = false;
  auto status = InvalidateSlots(std::nullopt, "first");
  ASSERT_TRUE(status.IsIllegalState()) << status;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_cdc_table_slot_invalidation) = true;
  // The internal stream is not a slot.
  status = InvalidateSlots(internal_stream_, "first");
  ASSERT_TRUE(status.IsNotFound()) << status;
  ASSERT_NE(ASSERT_RESULT(WalStatus(conn, "slow")), "lost");

  // A repeated call finishes an earlier one: the slot it had come to keeps its reason.
  ASSERT_OK(InvalidateSlots(slow_, "first"));
  ASSERT_OK(InvalidateSlots(std::nullopt, "second"));
  ASSERT_OK(InvalidateSlots(std::nullopt, "third"));
  for (const auto& [slot_name, reason] :
       {std::pair("slow", "first"), std::pair("fast", "second")}) {
    ASSERT_EQ(ASSERT_RESULT(WalStatus(conn, slot_name)), "lost");
    ASSERT_STR_CONTAINS(
        ASSERT_RESULT(RecvlogicalError(slot_name)), Format("\"wal_removed\": $0.", reason));
  }

  ASSERT_OK(WaitForReplicaBoundsAtLeast(fast_acked_));
  ASSERT_OK(LoggedWaitFor(
      [&] { return PolledTablets().empty(); }, kTimeout, "Wait for the pollers to stop"));
  ASSERT_OK(FlushAndCompact());
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t1_filter_)), 0);

  ASSERT_OK(CreateTextSlot(conn, "slot1"));
  const auto out_file = GetTestPath("slot1.out");
  auto client = ASSERT_RESULT(StartRecvlogical("slot1", out_file));
  ASSERT_OK(InsertRows(conn, "t1", 101, 110));
  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> {
        return InsertedIds(VERIFY_RESULT(ReadOutput(out_file)), "t1").size() == 10;
      },
      kTimeout, "Wait for the new slot to stream"));
  ASSERT_OK(StopRecvlogical(*client));
}

}  // namespace yb::cdc
