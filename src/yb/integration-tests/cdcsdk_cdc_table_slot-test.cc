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

// Layer 6 of the CDC table: slots, acks and retention. The position of a slot persists and
// never goes back, and the sys catalog history is kept from the slowest slot.

#include <atomic>
#include <tuple>

#include "yb/cdc/cdc_state_table.h"

#include "yb/common/constants.h"
#include "yb/common/opid.h"

#include "yb/integration-tests/cdc_test_util.h"
#include "yb/integration-tests/cdcsdk_cdc_table_slot_test_base.h"

#include "yb/master/sys_catalog_constants.h"

#include "yb/util/sync_point.h"

DECLARE_int32(cdc_table_poller_slot_restart_time_read_interval_ms);

namespace yb::cdc {

// Until every slot confirms a DDL, the sys catalog keeps its intents and the history from before
// it: a walsender reads both to decode a transaction that mixes DDL and DML, also again after a
// reconnect. The pollers have long written the DDL's catalog rows by then.
TEST_F(CDCSDKCdcTableSlotTest, SysCatalogRetainedUntilSlotAck) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_update_min_cdc_indices_master_interval_secs) = 1;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdcsdk_retention_barrier_no_revision_interval_secs) = 0;
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  ASSERT_RESULT(CreateHybridTimeSlot());
  const auto internal_stream = ASSERT_RESULT(InternalStream())->StreamId();
  const auto t1_filter = ASSERT_RESULT(TableFilter("t1"));

  auto sys_catalog = test_cluster()->mini_master()->tablet_peer();
  ASSERT_OK(LoggedWaitFor(
      [&] {
        return sys_catalog->get_cdc_sdk_safe_time().is_valid() &&
               sys_catalog->cdc_sdk_min_checkpoint_op_id() != OpId::Max();
      },
      kTimeout, "Wait for the master to set the sys catalog barriers"));

  const auto before_ddl = ASSERT_RESULT(sys_catalog->GetRaftConsensus())->GetLastCommittedOpId();
  const auto ddl_start = ClusterNow();
  ASSERT_OK(conn.Execute("ALTER TABLE t1 ADD COLUMN c INT"));
  const auto after_ddl = ASSERT_RESULT(sys_catalog->GetRaftConsensus())->GetLastCommittedOpId();
  const auto ddl_commit = ASSERT_RESULT(FirstCommitAfter(sys_catalog, before_ddl));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (1, 'a', 2)"));
  ASSERT_OK(WaitForChanges(conn, 1, t1_filter));

  ASSERT_LT(ASSERT_RESULT(WaitForSysCatalogRowPast(internal_stream, ddl_start)), ddl_commit);
  ASSERT_OK(WaitForMasterPasses(2 /* restart_time_passes */, 2 /* barrier_passes */));
  ASSERT_LT(sys_catalog->cdc_sdk_min_checkpoint_op_id(), ddl_commit);
  ASSERT_LE(sys_catalog->get_cdc_sdk_safe_time(), ddl_start);
  const auto intents = ASSERT_RESULT(
      ASSERT_RESULT(sys_catalog->shared_tablet())->transaction_participant()->TEST_CountIntents());
  ASSERT_GT(intents.num_intents, 0);

  // Once the slot confirms the insert, the barriers pass the DDL.
  ASSERT_OK(AckSlot(slot_id_, ClusterNow()));
  ASSERT_OK(LoggedWaitFor(
      [&] {
        return sys_catalog->cdc_sdk_min_checkpoint_op_id() >= after_ddl &&
               sys_catalog->cdc_sdk_min_checkpoint_op_id() != OpId::Max() &&
               sys_catalog->get_cdc_sdk_safe_time() > ddl_start;
      },
      kTimeout, "Wait for the sys catalog barriers to pass the DDL"));
}

// The tserver that polls the sys catalog tablet restarts while a slot has not confirmed a DDL. The
// poller that starts after it holds the history of the sys catalog from the slot's restart time
// again, rather than from where it starts polling, and the slot's position is as it was.
TEST_F(CDCSDKCdcTableSlotTest, SysCatalogRetainedAcrossPollerRestart) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_update_min_cdc_indices_master_interval_secs) = 1;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdcsdk_retention_barrier_no_revision_interval_secs) = 0;
  // So that every poll writes the sys catalog row in cdc_state.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdc_state_checkpoint_update_interval_ms) = 0;
  ASSERT_OK(SetUpCluster());
  ASSERT_NO_FATALS(StartYbAdminClient());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  const auto slot = ASSERT_RESULT(CreateHybridTimeSlot());
  const auto internal_stream = ASSERT_RESULT(InternalStream())->StreamId();
  // So that the restart leaves the connection of the test alone.
  const auto poller_index =
      ASSERT_RESULT(TserverIndex(ASSERT_RESULT(MoveSysCatalogPollerOffPgTserver())));

  auto sys_catalog = test_cluster()->mini_master()->tablet_peer();
  ASSERT_OK(LoggedWaitFor(
      [&] {
        return sys_catalog->get_cdc_sdk_safe_time().is_valid() &&
               sys_catalog->cdc_sdk_min_checkpoint_op_id() != OpId::Max();
      },
      kTimeout, "Wait for the master to set the sys catalog barriers"));
  const auto before_ddl = ASSERT_RESULT(sys_catalog->GetRaftConsensus())->GetLastCommittedOpId();
  const auto ddl_start = ClusterNow();
  ASSERT_OK(conn.Execute("ALTER TABLE t1 ADD COLUMN c INT"));
  const auto after_ddl = ASSERT_RESULT(sys_catalog->GetRaftConsensus())->GetLastCommittedOpId();
  const auto ddl_commit = ASSERT_RESULT(FirstCommitAfter(sys_catalog, before_ddl));
  const auto position = ASSERT_RESULT(Position(slot));

  StopTserver(poller_index);
  ASSERT_OK(StartTserver(poller_index));
  // The poller that starts, on whichever tserver the master names now, retains all it polls until
  // its first read of the slot's restart time is done, and reads it again every interval. A poll
  // two intervals on has the restart time it read.
  const auto restarted = ClusterNow();
  ASSERT_LT(
      ASSERT_RESULT(WaitForSysCatalogRowPast(
          internal_stream,
          restarted.AddMilliseconds(
              2 * FLAGS_cdc_table_poller_slot_restart_time_read_interval_ms))),
      ddl_commit);
  ASSERT_OK(WaitForMasterPasses(2 /* restart_time_passes */, 2 /* barrier_passes */));
  ASSERT_LT(sys_catalog->cdc_sdk_min_checkpoint_op_id(), ddl_commit);
  ASSERT_LE(sys_catalog->get_cdc_sdk_safe_time(), ddl_start);
  ASSERT_EQ(ASSERT_RESULT(Position(slot)), position);

  ASSERT_OK(AckSlot(slot, ClusterNow()));
  ASSERT_OK(LoggedWaitFor(
      [&] {
        return sys_catalog->cdc_sdk_min_checkpoint_op_id() >= after_ddl &&
               sys_catalog->cdc_sdk_min_checkpoint_op_id() != OpId::Max() &&
               sys_catalog->get_cdc_sdk_safe_time() > ddl_start;
      },
      kTimeout, "Wait for the sys catalog barriers to pass the DDL"));
}

// The master leader changes while a slot has not confirmed a DDL. The new leader keeps the restart
// time of the internal stream, which the slot has moved since it was created, and the history of
// the sys catalog tablet from before the DDL. It moves both on as the slot confirms.
TEST_F(CDCSDKCdcTableSlotTest, RestartTimeKeptAcrossMasterFailover) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_update_min_cdc_indices_master_interval_secs) = 1;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdcsdk_retention_barrier_no_revision_interval_secs) = 0;
  ASSERT_OK(SetUpCluster(3 /* num_masters */));
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  const auto slot = ASSERT_RESULT(CreateHybridTimeSlot());
  const auto internal_stream = ASSERT_RESULT(InternalStream())->StreamId();
  const auto start = ASSERT_RESULT(RestartTime(slot)).ToUint64();
  ASSERT_OK(AckSlot(slot, HybridTime(start + 10)));
  const HybridTime acked(start + 9);
  ASSERT_OK(WaitForRestartTime(internal_stream, acked));

  const auto ddl_start = ClusterNow();
  ASSERT_OK(conn.Execute("ALTER TABLE t1 ADD COLUMN c INT"));
  ASSERT_OK(WaitForSysCatalogPolledPast(ddl_start));
  ASSERT_OK(test_cluster()->StepDownMasterLeaderAndWaitForNewLeader());
  LOG(INFO) << "Master " << test_cluster()->LeaderMasterIdx() << " leads";
  auto sys_catalog = ASSERT_RESULT(test_cluster()->GetLeaderMiniMaster())->tablet_peer();
  ASSERT_OK(LoggedWaitFor(
      [&] {
        return sys_catalog->get_cdc_sdk_safe_time().is_valid() &&
               sys_catalog->cdc_sdk_min_checkpoint_op_id() != OpId::Max();
      },
      kTimeout, "Wait for the new master leader to set the sys catalog barriers"));
  ASSERT_OK(WaitForMasterPasses(2 /* restart_time_passes */, 2 /* barrier_passes */));
  ASSERT_EQ(ASSERT_RESULT(RestartTime(internal_stream)), acked);
  ASSERT_LE(sys_catalog->get_cdc_sdk_safe_time(), ddl_start);

  const auto ack = ClusterNow();
  ASSERT_OK(AckSlot(slot, ack));
  ASSERT_OK(WaitForRestartTime(internal_stream, ack.Decremented()));
  ASSERT_OK(LoggedWaitFor(
      [&] { return sys_catalog->get_cdc_sdk_safe_time() > ddl_start; }, kTimeout,
      "Wait for the history barrier of the sys catalog tablet to pass the DDL"));
}

// A walsender that streams a slot from the CDC table confirms its position with a table based
// UpdateAndPersistLSN. The master keeps the restart time of the internal stream, which the sys
// catalog tablet keeps its history from, at the slowest slot's, and never moves it back.
TEST_F(CDCSDKCdcTableSlotTest, SlotAcksMoveRestartTime) {
  SetHistoryRetentionTestFlags();
  // The master moves the barriers of the sys catalog tablet on its own interval, 5 minutes by
  // default.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_update_min_cdc_indices_master_interval_secs) = 1;
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1", 1 /* num_tablets */));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  const auto slot1 = ASSERT_RESULT(CreateHybridTimeSlot("pub", "test_slot_1"));
  stream_id_ = ASSERT_RESULT(InternalStream())->StreamId();
  ASSERT_OK(WaitForCdcSafeTimeOnAllTservers(ASSERT_RESULT(DatabaseOid(conn))));
  const auto slot2 = ASSERT_RESULT(CreateHybridTimeSlot("pub", "test_slot_2"));
  const auto slot1_start = ASSERT_RESULT(RestartTime(slot1));
  const auto slot2_start = ASSERT_RESULT(RestartTime(slot2));
  ASSERT_LT(slot1_start, slot2_start);
  ASSERT_EQ(ASSERT_RESULT(RestartTime(stream_id_)), slot1_start);

  // The slowest slot is now the second one.
  ASSERT_OK(InsertRows(conn, "t1", 1, 10));
  const auto ack1 = ClusterNow();
  ASSERT_OK(AckSlot(slot1, ack1));
  ASSERT_EQ(ASSERT_RESULT(RestartTime(slot1)), ack1.Decremented());
  ASSERT_OK(WaitForRestartTime(stream_id_, slot2_start));

  ASSERT_OK(InsertRows(conn, "t1", 11, 20));
  ASSERT_OK(AckSlot(slot2, ClusterNow()));
  ASSERT_OK(WaitForRestartTime(stream_id_, ack1.Decremented()));
  ASSERT_OK(LoggedWaitFor(
      [&] {
        const auto barrier = test_cluster()->mini_master()->tablet_peer()->get_cdc_sdk_safe_time();
        return barrier.is_valid() && barrier > slot1_start;
      },
      kTimeout, "Wait for the history barrier of the sys catalog tablet to move"));
}

// The master never moves the restart time of the internal stream back, also when the entry of a
// slot goes back, which an ack never does (StaleAckDoesNotMoveSlotBack): the history of the sys
// catalog tablet from before that time can be gone.
TEST_F(CDCSDKCdcTableSlotTest, InternalRestartTimeNeverMovesBack) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  const auto slot = ASSERT_RESULT(CreateHybridTimeSlot());
  const auto internal_stream = ASSERT_RESULT(InternalStream())->StreamId();
  const auto start = ASSERT_RESULT(RestartTime(slot)).ToUint64();
  ASSERT_OK(AckSlot(slot, HybridTime(start + 20)));
  const HybridTime acked(start + 19);
  ASSERT_OK(WaitForRestartTime(internal_stream, acked));

  CDCStateTableEntry lowered({kCDCSDKSlotEntryTabletId, slot});
  lowered.record_id_commit_time = start + 9;
  lowered.restart_lsn = start + 10;
  ASSERT_OK(MakeCDCStateTable(test_client()).UpdateEntries({lowered}));
  ASSERT_EQ(ASSERT_RESULT(RestartTime(slot)), HybridTime(start + 9));
  ASSERT_OK(WaitForMasterPasses(2 /* restart_time_passes */, 0 /* barrier_passes */));
  ASSERT_EQ(ASSERT_RESULT(RestartTime(internal_stream)), acked);

  // The master still follows the slot forward.
  ASSERT_OK(AckSlot(slot, HybridTime(start + 30)));
  ASSERT_OK(WaitForRestartTime(internal_stream, HybridTime(start + 29)));
}

// Dropping the slowest slot releases what it retained: the restart time of the internal stream
// moves to the slot that is left, and the history barrier of the sys catalog tablet with it.
TEST_F(CDCSDKCdcTableSlotTest, DroppingSlowestSlotReleasesRetention) {
  SetHistoryRetentionTestFlags();
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_update_min_cdc_indices_master_interval_secs) = 1;
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1", 1 /* num_tablets */));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  const auto slot1 = ASSERT_RESULT(CreateHybridTimeSlot("pub", "test_slot_1"));
  const auto internal_stream = ASSERT_RESULT(InternalStream())->StreamId();
  ASSERT_OK(WaitForCdcSafeTimeOnAllTservers(ASSERT_RESULT(DatabaseOid(conn))));
  const auto slot2 = ASSERT_RESULT(CreateHybridTimeSlot("pub", "test_slot_2"));
  const auto slot1_start = ASSERT_RESULT(RestartTime(slot1));
  const auto slot2_start = ASSERT_RESULT(RestartTime(slot2));
  ASSERT_LT(slot1_start, slot2_start);
  ASSERT_EQ(ASSERT_RESULT(RestartTime(internal_stream)), slot1_start);

  ASSERT_OK(DropSlot("test_slot_1"));
  ASSERT_OK(WaitForRestartTime(internal_stream, slot2_start));
  ASSERT_OK(LoggedWaitFor(
      [&] {
        const auto barrier = test_cluster()->mini_master()->tablet_peer()->get_cdc_sdk_safe_time();
        return barrier.is_valid() && barrier > slot1_start;
      },
      kTimeout, "Wait for the history barrier of the sys catalog tablet to move"));
}

// An ack that lands after a later one, such as one from a walsender of the slot that is gone,
// leaves the slot's entry as it is. The master never moves the restart time of the internal stream
// back, so a slot that went back would resume below it.
TEST_F(CDCSDKCdcTableSlotTest, StaleAckDoesNotMoveSlotBack) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  ASSERT_RESULT(CreateHybridTimeSlot());
  const auto slot = slot_id_;

  const auto older = ASSERT_RESULT(RestartTime(slot)).AddMicroseconds(10);
  const auto acked = older.AddMicroseconds(10);
  ASSERT_OK(AckSlot(slot, acked));
  SlotPosition expected{acked.ToUint64(), acked.ToUint64(), acked.Decremented()};
  ASSERT_EQ(ASSERT_RESULT(Position(slot)), expected);

  // An older restart time, and an older confirmed flush with the same restart time.
  ASSERT_OK(AckSlot(slot, older));
  ASSERT_EQ(ASSERT_RESULT(Position(slot)), expected);
  ASSERT_OK(AckSlot(slot, acked, acked.ToUint64() - 1));
  ASSERT_EQ(ASSERT_RESULT(Position(slot)), expected);

  // The confirmed flush moves on with the restart time where it is, as when the client confirms
  // part of a transaction.
  ASSERT_OK(AckSlot(slot, acked, acked.ToUint64() + 5));
  expected = SlotPosition{acked.ToUint64(), acked.ToUint64() + 5, acked.Decremented()};
  ASSERT_EQ(ASSERT_RESULT(Position(slot)), expected);

  const auto later = acked.AddMicroseconds(10);
  ASSERT_OK(AckSlot(slot, later));
  expected = SlotPosition{later.ToUint64(), later.ToUint64(), later.Decremented()};
  ASSERT_EQ(ASSERT_RESULT(Position(slot)), expected);
}

// The restart time and the confirmed flush of a slot each only move forward. A walsender that
// resumed from an older position acks a later restart time with a lower confirmed flush when the
// client of the walsender before it confirmed more of the next transaction. The response has the
// restart LSN of the slot after the ack, also when the ack is stale.
TEST_F(CDCSDKCdcTableSlotTest, ConfirmedFlushNeverMovesBack) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  const auto slot = ASSERT_RESULT(CreateHybridTimeSlot());

  // After the time of the slot's consistent snapshot, whatever the clocks.
  const auto first = ASSERT_RESULT(RestartTime(slot)).ToUint64() + 10;
  uint64_t restart_lsn = 0;
  ASSERT_OK(AckSlot(slot, HybridTime(first), first + 100, nullptr, &restart_lsn));
  ASSERT_EQ(restart_lsn, first);

  // A later restart time, with a confirmed flush below the stored one.
  ASSERT_OK(AckSlot(slot, HybridTime(first + 50), first + 60, nullptr, &restart_lsn));
  ASSERT_EQ(restart_lsn, first + 50);
  const SlotPosition expected{first + 50, first + 100, HybridTime(first + 49)};
  ASSERT_EQ(ASSERT_RESULT(Position(slot)), expected);

  // A stale ack is answered with the restart LSN the slot has.
  ASSERT_OK(AckSlot(slot, HybridTime(first), first + 10, nullptr, &restart_lsn));
  ASSERT_EQ(restart_lsn, first + 50);
  ASSERT_EQ(ASSERT_RESULT(Position(slot)), expected);
}

// A table based ack writes commit times as the slot's LSNs, so it is refused for any stream but a
// slot with HYBRID_TIME LSNs, whose entry stays as it was: a slot with SEQUENCE LSNs, which it
// would corrupt, and the internal stream, whose restart time it would move past the slots that
// have not confirmed up to it. So is an ack with no commit time before its restart LSN.
TEST_F(CDCSDKCdcTableSlotTest, TableBasedAckOfOtherStreamRefused) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  const auto sequence_slot = ASSERT_RESULT(CreateSlot("pub", "sequence_slot"));
  const auto slot = ASSERT_RESULT(CreateHybridTimeSlot("pub", "hybrid_time_slot"));
  const auto internal_stream = ASSERT_RESULT(InternalStream())->StreamId();

  for (const auto& stream_id : {sequence_slot, internal_stream}) {
    const auto before = ASSERT_RESULT(Position(stream_id));
    const auto status = AckSlot(stream_id, ClusterNow());
    ASSERT_TRUE(status.IsInvalidArgument()) << stream_id << ": " << status;
    ASSERT_EQ(ASSERT_RESULT(Position(stream_id)), before) << stream_id;
  }

  const auto status = AckSlot(slot, HybridTime::FromMicros(0));
  ASSERT_TRUE(status.IsInvalidArgument()) << status;
  ASSERT_OK(AckSlot(slot, ClusterNow()));
}

// Another walsender of the slot, possibly on another tserver, acks between the read and the
// conditional write of an ack. The write is refused, and the ack reads the entry again and takes
// each field that moves forward from there.
TEST_F(CDCSDKCdcTableSlotTest, AckRetriedWhenEntryChanges) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  const auto slot = ASSERT_RESULT(CreateHybridTimeSlot());
  // After the time of the slot's consistent snapshot, whatever the clocks.
  const auto start = ASSERT_RESULT(RestartTime(slot)).ToUint64();

  auto cdc_state_table = MakeCDCStateTable(test_client());
  std::atomic<int> writes{0};
  Status other_ack;
  SyncPointScope sync_point;
  sync_point->SetCallBack("CDCStateTable::AdvanceSlotPosition::BeforeWrite", [&](void*) {
    // The other ack, which goes through here too, lands before the first write of this one.
    if (writes.fetch_add(1) == 0) {
      other_ack = ResultToStatus(cdc_state_table.AdvanceSlotPosition(slot, start + 20, start + 20));
    }
  });
  sync_point->EnableProcessing();

  // A lower restart time than the other ack's, and a higher confirmed flush.
  uint64_t restart_lsn = 0;
  ASSERT_OK(AckSlot(slot, HybridTime(start + 10), start + 30, nullptr, &restart_lsn));
  sync_point->DisableProcessing();
  ASSERT_OK(other_ack);
  // The first write of this ack, the other ack's write, and this ack's write after it read again.
  ASSERT_EQ(writes.load(), 3);
  ASSERT_EQ(restart_lsn, start + 20);
  const SlotPosition expected{start + 20, start + 30, HybridTime(start + 19)};
  ASSERT_EQ(ASSERT_RESULT(Position(slot)), expected);
}

}  // namespace yb::cdc
