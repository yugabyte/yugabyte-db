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

// Garbage collection of the CDC table: the master's bound reaches every replica of the table's
// tablets, and their compactions drop the rows below it and no others.

#include <string>
#include <vector>

#include "yb/common/hybrid_time.h"

#include "yb/integration-tests/cdcsdk_cdc_table_slot_test_base.h"

#include "yb/master/catalog_entity_info.h"
#include "yb/master/catalog_manager.h"
#include "yb/master/master_defaults.h"

#include "yb/tablet/tablet.h"
#include "yb/tablet/tablet_metadata.h"
#include "yb/tablet/tablet_peer.h"

#include "yb/tserver/mini_tablet_server.h"
#include "yb/tserver/tablet_server.h"
#include "yb/tserver/ts_tablet_manager.h"

DECLARE_bool(cdc_table_gc_enabled);
DECLARE_uint64(cdc_table_gc_interval_ms);
DECLARE_uint64(cdc_table_gc_retention_ms);
DECLARE_int32(rocksdb_level0_file_num_compaction_trigger);
DECLARE_int64(TEST_cdc_table_gc_bound_offset_ms);

namespace yb::cdc {

class CDCSDKCdcTableGcTest : public CDCSDKCdcTableSlotTest {
 public:
  void SetUp() override {
    CDCSDKCdcTableSlotTest::SetUp();
    // The tests count rows, so nothing below the bound is kept for inspection.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdc_table_gc_retention_ms) = 0;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdc_table_gc_interval_ms) = 100;
  }

  Result<TableId> CdcTableId() {
    const auto table = VERIFY_RESULT(LeaderCatalogManager())
        ->GetTableInfoFromNamespaceNameAndTableName(
            YQL_DATABASE_PGSQL, test_namespace_name, master::kPgYbCdcChangesTableName, "public");
    SCHECK(table, NotFound, "No CDC table");
    return table->id();
  }

  // The bound that each replica of each tablet of the CDC table holds, invalid for none.
  Result<std::vector<HybridTime>> ReplicaBounds() {
    const auto table_id = VERIFY_RESULT(CdcTableId());
    std::vector<HybridTime> result;
    for (size_t i = 0; i != test_cluster()->num_tablet_servers(); ++i) {
      auto* server = test_cluster()->mini_tablet_server(i)->server();
      for (const auto& peer : server->tablet_manager()->GetTabletPeersWithTableId(table_id)) {
        auto tablet = peer->shared_tablet_maybe_null();
        result.push_back(tablet ? tablet->metadata()->cdc_table_gc_bound() : HybridTime());
      }
    }
    SCHECK(!result.empty(), IllegalState, "No replica of the CDC table");
    return result;
  }

  Status WaitForReplicaBoundsAtLeast(HybridTime bound) {
    return LoggedWaitFor(
        [&]() -> Result<bool> {
          for (const auto& held : VERIFY_RESULT(ReplicaBounds())) {
            if (!held.is_valid() || held < bound) {
              return false;
            }
          }
          return true;
        },
        kTimeout, Format("Wait for every replica of the CDC table to hold a bound >= $0", bound));
  }

  Status FlushAndCompact() {
    RETURN_NOT_OK(test_cluster()->FlushTablets());
    return test_cluster()->CompactTablets();
  }

  static std::string Below(HybridTime time) {
    return Format("commit_time < $0", time.ToUint64());
  }

  static std::string AtOrAbove(HybridTime time) {
    return Format("commit_time >= $0", time.ToUint64());
  }

  // Table t1, a publication of it, two slots, and two batches of 100 rows, the first committed
  // before the returned time and the second after. The slow slot has confirmed nothing after the
  // first batch, the fast one everything.
  Result<HybridTime> SetUpSlowAndFastSlots(pgwrapper::PGConn& conn) {
    RETURN_NOT_OK(CreateTestTable(conn, "t1"));
    RETURN_NOT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
    const auto slow = VERIFY_RESULT(CreateHybridTimeSlot("pub", "slow"));
    const auto fast = VERIFY_RESULT(CreateHybridTimeSlot("pub", "fast"));
    const auto internal_stream = VERIFY_RESULT(InternalStream())->StreamId();
    t1_filter_ = VERIFY_RESULT(TableFilter("t1"));

    RETURN_NOT_OK(InsertRows(conn, "t1", 1, 100));
    RETURN_NOT_OK(WaitForChanges(conn, 100, t1_filter_));
    const auto mid = ClusterNow();
    RETURN_NOT_OK(InsertRows(conn, "t1", 101, 200));
    RETURN_NOT_OK(WaitForChanges(conn, 200, t1_filter_));

    RETURN_NOT_OK(AckSlot(fast, ClusterNow()));
    RETURN_NOT_OK(AckSlot(slow, mid));
    RETURN_NOT_OK(WaitForRestartTime(internal_stream, mid.Decremented()));
    return mid.Decremented();
  }

  std::string t1_filter_;
};

// The negative test: the rows below the slowest slot's restart time go, and every row that slot
// can still read stays, also the rows that the other slot has confirmed.
TEST_F(CDCSDKCdcTableGcTest, GcKeepsRowsOfSlowestSlot) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  const auto bound = ASSERT_RESULT(SetUpSlowAndFastSlots(conn));
  const auto readable = ASSERT_RESULT(CountChanges(conn, AtOrAbove(bound)));
  ASSERT_GE(readable, 100);

  ASSERT_OK(WaitForReplicaBoundsAtLeast(bound));
  ASSERT_OK(FlushAndCompact());
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, Below(bound))), 0);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, AtOrAbove(bound))), readable);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t1_filter_)), 100);
}

// What GcKeepsRowsOfSlowestSlot checks catches a bound above the slowest slot: rows that slot can
// still read are gone.
TEST_F(CDCSDKCdcTableGcTest, BoundTooHighDeletesRowsASlotNeeds) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  const auto bound = ASSERT_RESULT(SetUpSlowAndFastSlots(conn));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdc_table_gc_bound_offset_ms) = 60 * 60 * 1000;

  ASSERT_OK(WaitForReplicaBoundsAtLeast(bound.AddSeconds(60 * 60)));
  ASSERT_OK(FlushAndCompact());
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t1_filter_)), 0);
}

// A user table with the name and key of the CDC table is not garbage collected, though its rows are
// all below the bound: only the tablets of the CDC table get one.
TEST_F(CDCSDKCdcTableGcTest, UserTableOfTheSameNameKept) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(conn.Execute("CREATE SCHEMA other"));
  ASSERT_OK(conn.ExecuteFormat(
      "CREATE TABLE other.$0 (bucket_id INT, commit_time BIGINT, v TEXT, "
      "PRIMARY KEY ((bucket_id) HASH, commit_time ASC)) SPLIT INTO 1 TABLETS",
      master::kPgYbCdcChangesTableName));
  ASSERT_OK(conn.ExecuteFormat(
      "INSERT INTO other.$0 SELECT i, 1, 'a' FROM generate_series(1, 100) i",
      master::kPgYbCdcChangesTableName));
  const auto bound = ASSERT_RESULT(SetUpSlowAndFastSlots(conn));

  ASSERT_OK(WaitForReplicaBoundsAtLeast(bound));
  ASSERT_OK(FlushAndCompact());
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, Below(bound))), 0);
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int64_t>(
      Format("SELECT count(*) FROM other.$0", master::kPgYbCdcChangesTableName))), 100);
}

// Each replica persists its bound, and compacts with it without being told again.
TEST_F(CDCSDKCdcTableGcTest, GcBoundSurvivesRestart) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  const auto bound = ASSERT_RESULT(SetUpSlowAndFastSlots(conn));
  ASSERT_OK(WaitForReplicaBoundsAtLeast(bound));

  // The master sends no bound after the restart, so the bounds are the ones the replicas persisted.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdc_table_gc_interval_ms) = 60 * 60 * 1000;
  for (size_t i = 0; i != test_cluster()->num_tablet_servers(); ++i) {
    ASSERT_OK(test_cluster()->mini_tablet_server(i)->Restart(
        tserver::WaitTabletsBootstrapped::kTrue));
  }
  ASSERT_OK(test_cluster()->WaitForAllTabletServers());
  ASSERT_OK(WaitForReplicaBoundsAtLeast(bound));
  conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  // The pollers resume from the checkpoints in cdc_state, which can be older than the bound, and
  // write those rows again. They have all been written once the CDC safe time passes the restart.
  ASSERT_RESULT(WaitForCdcSafeTime(0, ASSERT_RESULT(DatabaseOid(conn)), Now()));
  ASSERT_OK(FlushAndCompact());
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, Below(bound))), 0);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t1_filter_)), 100);
}

// Without slots, the bound is when the last one was dropped: every row goes, and a slot created
// later keeps its own.
TEST_F(CDCSDKCdcTableGcTest, GcAfterLastSlotDropped) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  ASSERT_RESULT(CreateHybridTimeSlot("pub", "slot1"));
  t1_filter_ = ASSERT_RESULT(TableFilter("t1"));
  ASSERT_OK(InsertRows(conn, "t1", 1, 100));
  ASSERT_OK(WaitForChanges(conn, 100, t1_filter_));
  const auto last_commit = HybridTime(ASSERT_RESULT(conn.FetchRow<int64_t>(
      Format("SELECT max(commit_time) FROM $0", master::kPgYbCdcChangesTableName))));

  ASSERT_OK(DropSlot("slot1"));
  ASSERT_OK(WaitForReplicaBoundsAtLeast(last_commit.Incremented()));
  ASSERT_OK(FlushAndCompact());
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t1_filter_)), 0);

  const auto slot2 = ASSERT_RESULT(CreateHybridTimeSlot("pub", "slot2"));
  ASSERT_OK(InsertRows(conn, "t1", 101, 150));
  ASSERT_OK(WaitForChanges(conn, 50, t1_filter_));
  // The master has moved on to the new slot's bound. It is sent only once it has risen by the
  // interval, so the replicas can be that far behind it.
  ASSERT_OK(WaitForReplicaBoundsAtLeast(ASSERT_RESULT(RestartTime(slot2)).AddMilliseconds(
      -static_cast<int64_t>(FLAGS_cdc_table_gc_interval_ms))));
  ASSERT_OK(FlushAndCompact());
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t1_filter_)), 50);
}

// Without a compaction of its own: the next compaction that a tablet picks deletes first the files
// whose rows are all below the bound, however few files the tablet has.
TEST_F(CDCSDKCdcTableGcTest, FilesBelowBoundGoAtNextCompaction) {
  // Two files make a compaction.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_level0_file_num_compaction_trigger) = 2;
  // A file goes whole only below the history cutoff too.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_timestamp_history_retention_interval_sec) = 0;
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  const auto slot = ASSERT_RESULT(CreateHybridTimeSlot("pub", "slot1"));
  t1_filter_ = ASSERT_RESULT(TableFilter("t1"));
  ASSERT_OK(InsertRows(conn, "t1", 1, 100));
  ASSERT_OK(WaitForChanges(conn, 100, t1_filter_));
  ASSERT_OK(test_cluster()->FlushTablets());
  // A file goes whole only once it is a clock skew below the bound.
  SleepFor(MonoDelta::FromMilliseconds(1500));
  const auto mid = ClusterNow();
  ASSERT_OK(InsertRows(conn, "t1", 101, 200));
  ASSERT_OK(WaitForChanges(conn, 200, t1_filter_));

  ASSERT_OK(AckSlot(slot, mid));
  ASSERT_OK(WaitForReplicaBoundsAtLeast(mid.Decremented()));
  // The second file, which makes the compaction.
  ASSERT_OK(test_cluster()->FlushTablets());
  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> { return VERIFY_RESULT(CountChanges(conn, t1_filter_)) == 100; },
      kTimeout, "Wait for the first batch to be deleted"));
}

TEST_F(CDCSDKCdcTableGcTest, GcDisabled) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdc_table_gc_enabled) = false;
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_RESULT(SetUpSlowAndFastSlots(conn));
  SleepFor(MonoDelta::FromMilliseconds(10 * FLAGS_cdc_table_gc_interval_ms));
  for (const auto& held : ASSERT_RESULT(ReplicaBounds())) {
    ASSERT_FALSE(held.is_valid());
  }
  ASSERT_OK(FlushAndCompact());
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t1_filter_)), 200);
}

}  // namespace yb::cdc
