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

// Layer 3 of the CDC table: scope and catalog polling. The polled tables follow the
// publications, new tables, rewrites, drops and replica identity changes, and the sys catalog
// poller moves off a tserver that leaves.

#include <algorithm>
#include <atomic>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "yb/cdc/cdc_service.proxy.h"
#include "yb/cdc/cdc_state_table.h"

#include "yb/client/table_handle.h"

#include "yb/common/ddl_mode-test-util.h"
#include "yb/common/xcluster_util.h"

#include "yb/gutil/dynamic_annotations.h"

#include "yb/integration-tests/cdc_test_util.h"
#include "yb/integration-tests/cdcsdk_cdc_table_scope_test_base.h"

#include "yb/master/master_defaults.h"
#include "yb/master/sys_catalog_constants.h"

#include "yb/rpc/rpc_controller.h"

#include "yb/tserver/tablet_server_options.h"

#include "yb/util/backoff_waiter.h"
#include "yb/util/flags.h"
#include "yb/util/monotime.h"
#include "yb/util/scope_exit.h"
#include "yb/util/sync_point.h"
#include "yb/util/test_thread_holder.h"
#include "yb/util/tsan_util.h"

DECLARE_int32(catalog_manager_cdc_bg_task_wait_ms);
DECLARE_int32(cdcsdk_table_processing_limit_per_run);
DECLARE_string(instance_uuid_override);
DECLARE_bool(TEST_cdc_table_poller_retain_sys_catalog_at_slot_restart);
DECLARE_bool(TEST_enable_sync_points);
DECLARE_bool(TEST_xcluster_block_first_poll);
DECLARE_int32(tserver_unresponsive_timeout_ms);
DECLARE_bool(xcluster_safe_time_table_include_stream_id);

namespace yb::cdc {

// A DDL statement runs either on its own, or as part of the transaction that it is in and with
// table locks, which is the default in release builds. These tests run both ways.
class CDCSDKCdcTableDdlModeTest : public CDCSDKCdcTableScopeTest,
                                  public testing::WithParamInterface<bool> {
 public:
  void SetUp() override {
    CDCSDKCdcTableScopeTest::SetUp();
    ToggleDDLMode(/* use_legacy= */ !transactional_ddl());
  }

  bool transactional_ddl() const { return GetParam(); }
};

INSTANTIATE_TEST_CASE_P(
    DdlMode, CDCSDKCdcTableDdlModeTest, ::testing::Bool(),
    [](const testing::TestParamInfo<bool>& info) {
      return info.param ? "Transactional" : "Legacy";
    });

// For what only happens when a DDL statement is part of the transaction that it is in.
class CDCSDKCdcTableTransactionalDdlTest : public CDCSDKCdcTableScopeTest {
 public:
  void SetUp() override {
    CDCSDKCdcTableScopeTest::SetUp();
    ToggleDDLMode(/* use_legacy= */ false);
  }
};

// Tablets are split while rows are inserted. The master deletes a split tablet once the
// stream has polled both its children.
TEST_F(CDCSDKCdcTableScopeTest, SplitTabletsAreDeletedOnceRead) {
  SetTabletSplitTestFlags();
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  ASSERT_RESULT(CreateSlot());
  ASSERT_OK(WaitForCdcSafeTimeOnAllTservers(database_oid));
  const auto tablet_ids = ASSERT_RESULT(TabletIds("t1"));
  ASSERT_EQ(tablet_ids.size(), 3);

  std::map<HybridTime, int64_t> changes_up_to;
  TestThreadHolder thread_holder;
  StartInserts(&thread_holder, "t1");
  StartSafeTimeSampling(&thread_holder, database_oid, &changes_up_to);
  ASSERT_OK(WaitForChanges(conn, 100));

  SplitTablet("t1", tablet_ids[0], 4);
  SplitTablet("t1", tablet_ids[1], 5);
  ASSERT_OK(WaitForPollersOfCurrentTablets("t1"));
  SleepFor(5s * kTimeMultiplier);

  thread_holder.Stop();
  VerifyInsertsAndSampledSafeTimes(conn, database_oid, "t1", changes_up_to);
  ASSERT_GT(changes_up_to.size(), 2);

  // The master deletes a split tablet once the stream has polled both its children.
  auto& catalog_manager = test_cluster()->mini_master()->catalog_manager_impl();
  for (const auto& tablet_id : {tablet_ids[0], tablet_ids[1]}) {
    ASSERT_OK(LoggedWaitFor(
        [&]() -> Result<bool> {
          auto tablet = catalog_manager.GetTabletInfo(tablet_id);
          return !tablet.ok() || (*tablet)->LockForRead()->is_deleted();
        },
        kTimeout, Format("Wait for the split tablet $0 to be deleted", tablet_id)));
  }
}

// Without transactional DDL, a reader moves its catalog at the changes to pg_attribute, pg_type
// and pg_enum, for column names, types and enum labels that changed without a DocDB schema change.
// They are in the CDC table.
TEST_F(CDCSDKCdcTableScopeTest, ColumnAndTypeCatalogChanges) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_yb_enable_replication_slot_transactional_ddl) = false;
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  ASSERT_RESULT(CreateSlot());

  ASSERT_OK(conn.Execute("CREATE TYPE color AS ENUM ('red')"));
  ASSERT_OK(conn.Execute("ALTER TYPE color ADD VALUE 'green'"));
  ASSERT_OK(conn.Execute("ALTER TABLE t1 ADD COLUMN c color"));
  ASSERT_OK(conn.Execute("ALTER TABLE t1 RENAME COLUMN c TO c2"));

  for (const auto table_oid : {kPgAttributeTableOid, kPgTypeTableOid, kPgEnumTableOid}) {
    ASSERT_OK(WaitForChanges(conn, 1, Format("relfilenode = $0", table_oid)));
  }
}

// A table that is added to a publication is polled for the changes that commit after that, and
// the CDC safe time does not get past them before they are in the CDC table.
TEST_F(CDCSDKCdcTableScopeTest, PublicationAddTable) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(CreateTestTable(conn, "t2"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  stream_id_ = ASSERT_RESULT(CreateSlotOfInternalStream());
  ASSERT_OK(WaitForCdcSafeTimeOnAllTservers(database_oid));
  const auto t1 = ASSERT_RESULT(GetTestTable("t1"));
  const auto t2 = ASSERT_RESULT(GetTestTable("t2"));

  std::map<HybridTime, int64_t> changes_up_to;
  TestThreadHolder thread_holder;
  StartSafeTimeSampling(&thread_holder, database_oid, &changes_up_to);

  ASSERT_OK(InsertRows(conn, "t1", 1, 10));
  ASSERT_OK(InsertRows(conn, "t2", 1, 10));
  ASSERT_OK(WaitForChanges(conn, 10, t1.filter));
  ASSERT_OK(WaitForPolling(t1, true /* polled */));
  ASSERT_OK(WaitForPolling(t2, false /* polled */));

  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub ADD TABLE t2"));
  ASSERT_OK(InsertRows(conn, "t1", 11, 20));
  ASSERT_OK(InsertRows(conn, "t2", 11, 20));

  const auto safe_time = ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  ASSERT_OK(WaitForPolling(t2, true /* polled */));
  thread_holder.Stop();

  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t1.filter)), 20);
  // Only what committed after the table was published.
  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, t2.filter, 11, 20)), 10);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t2.filter)), 10);
  ASSERT_EQ(
      ASSERT_RESULT(CountChanges(
          conn, Format("$0 AND commit_time <= $1", t2.filter, safe_time.ToUint64()))),
      10);
  VerifySampledSafeTimes(conn, changes_up_to);
}

// The poller of an added table's tablet does nothing for a while. The CDC safe time must wait
// for it, at a time before the table was published. The master only gets to compute the polled
// tablets in the background long after the change: they have to be in place by the time the
// poller of the sys catalog tablet has the change.
TEST_F(CDCSDKCdcTableScopeTest, SafeTimeHeldUntilAddedTableIsPolled) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_NO_FATALS(SetUpTwoTables(conn, "TABLE t1"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  const auto t1 = ASSERT_RESULT(GetTestTable("t1"));
  const auto t2 = ASSERT_RESULT(GetTestTable("t2"));

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_catalog_manager_cdc_bg_task_wait_ms) = 15000 * kTimeMultiplier;
  // For a pass of the background task that is under way.
  SleepFor(2s * kTimeMultiplier);
  PausePollersOf(t2.tablet_ids);

  const auto before_publishing = Now();
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub ADD TABLE t2"));
  const auto after_publishing = Now();
  ASSERT_OK(InsertRows(conn, "t2", 1, 10));
  ASSERT_OK(InsertRows(conn, "t1", 1, 10));
  ASSERT_OK(WaitForChanges(conn, 10, t1.filter));

  const auto deadline = CoarseMonoClock::Now() + 10s * kTimeMultiplier;
  while (CoarseMonoClock::Now() < deadline) {
    for (size_t i = 0; i < test_cluster()->num_tablet_servers(); ++i) {
      const auto safe_time = ASSERT_RESULT(CdcSafeTime(i, database_oid));
      ASSERT_TRUE(safe_time.is_valid());
      ASSERT_LT(safe_time, after_publishing);
    }
    SleepFor(200ms);
  }
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t2.filter)), 0);

  ResumePollers();
  const auto safe_time = ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  ASSERT_GT(safe_time, before_publishing);
  ASSERT_EQ(
      ASSERT_RESULT(CountChanges(
          conn, Format("$0 AND commit_time <= $1", t2.filter, safe_time.ToUint64()))),
      10);
}

// Every database with a slot has an internal stream that polls the sys catalog tablet. With
// xcluster_safe_time_table_include_stream_id off, as on a cluster upgraded from a release without
// it until its AutoFlags are promoted, the streams of two databases still keep a row each for that
// tablet in the safe time table, and the CDC safe time of each database waits for its own sys
// catalog poller, not for the one of the other database.
TEST_F(CDCSDKCdcTableScopeTest, SysCatalogSafeTimePerDatabaseWithoutStreamIdFlag) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_xcluster_safe_time_table_include_stream_id) = false;
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  // Before any slot exists: creating a database writes its whole catalog to the sys catalog
  // tablet, which the poller of that tablet takes long to get past.
  ASSERT_OK(conn.Execute("CREATE DATABASE db2"));
  auto conn2 = ASSERT_RESULT(test_cluster_.ConnectToDB("db2"));
  ASSERT_OK(CreateTestTable(conn2, "u1", 1 /* num_tablets */));
  const auto database2_oid = ASSERT_RESULT(DatabaseOid(conn2));

  ASSERT_NO_FATALS(SetUpTwoTables(conn, "TABLE t1"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  ASSERT_RESULT(conn2.Fetch(
      "SELECT * FROM pg_create_logical_replication_slot('db2_slot', 'pgoutput', false)"));
  const auto stream2_id = ASSERT_RESULT(InternalStream("db2"))->StreamId();
  ASSERT_NE(stream2_id, stream_id_);
  ASSERT_OK(WaitForCdcSafeTimeOnAllTservers(database2_oid));

  // The streams of the rows of the sys catalog tablet in the safe time table.
  const auto sys_catalog_row_streams = [this]() -> Result<std::set<xrepl::StreamId>> {
    client::TableHandle table;
    RETURN_NOT_OK(table.Open(
        client::YBTableName(
            YQL_DATABASE_CQL, master::kSystemNamespaceName, master::kXClusterSafeTimeTableName),
        test_client()));
    Status scan_status;
    client::TableIteratorOptions options;
    options.error_handler = [&scan_status](const Status& status) { scan_status = status; };
    std::set<xrepl::StreamId> result;
    for (const auto& row : client::TableRange(table, options)) {
      const auto key = VERIFY_RESULT(xcluster::SafeTimeTablePK::FromSafeTimeTableRow(
          xcluster::ReplicationGroupId(row.column(master::kXCReplicationGroupIdIdx).string_value()),
          row.column(master::kXCProducerTabletIdIdx).string_value()));
      if (key.replication_group_id() == xcluster::kCdcTableReplicationGroupId &&
          key.tablet_id() == master::kSysCatalogTabletId) {
        result.insert(key.stream_id());
      }
    }
    RETURN_NOT_OK(scan_status);
    return result;
  };
  const std::set<xrepl::StreamId> both_streams{stream_id_, stream2_id};
  std::set<xrepl::StreamId> row_streams;
  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> {
        row_streams = VERIFY_RESULT(sys_catalog_row_streams());
        return row_streams == both_streams;
      },
      kTimeout, "Wait for a sys catalog safe time row per stream"));

  // The safe time of the sys catalog poller of the stream, wherever it runs.
  const auto sys_catalog_poller_safe_time =
      [this](const xrepl::StreamId& stream_id) -> Result<HybridTime> {
    for (size_t i = 0; i < test_cluster()->num_tablet_servers(); ++i) {
      auto* consumer = test_cluster()->mini_tablet_server(i)->server()->GetXClusterConsumer();
      if (!consumer) {
        continue;
      }
      for (const auto& poller : consumer->TEST_ListPollers()) {
        const auto& info = poller->GetProducerTabletInfo();
        if (info.tablet_id == master::kSysCatalogTabletId && info.stream_id == stream_id) {
          return poller->GetSafeTime();
        }
      }
    }
    return STATUS_FORMAT(NotFound, "No sys catalog poller of stream $0", stream_id);
  };

  // The rows above are what keeps the CDC safe time of each database below its own sys catalog
  // poller; this checks it while both pollers move on, which a shared row could only break while
  // the two are apart.
  const std::vector<std::pair<PgOid, xrepl::StreamId>> databases{
      {database_oid, stream_id_}, {database2_oid, stream2_id}};
  for (int i = 0; i < 20; ++i) {
    ASSERT_OK(conn.ExecuteFormat("COMMENT ON TABLE t1 IS 'a$0'", i));
    ASSERT_OK(conn2.ExecuteFormat("COMMENT ON TABLE u1 IS 'b$0'", i));
    for (const auto& [oid, stream_id] : databases) {
      // Taken first: the poller's safe time only moves forward.
      const auto cdc_safe_time = ASSERT_RESULT(CdcSafeTime(test_cluster_.pg_ts_idx_, oid));
      const auto poller_safe_time = ASSERT_RESULT(sys_catalog_poller_safe_time(stream_id));
      ASSERT_TRUE(cdc_safe_time.is_valid());
      ASSERT_LE(cdc_safe_time, poller_safe_time) << "Database " << oid;
    }
    SleepFor(200ms);
  }
  ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  ASSERT_RESULT(WaitForCdcSafeTime(0, database2_oid, Now()));
  ASSERT_EQ(ASSERT_RESULT(sys_catalog_row_streams()), both_streams);
}

// A table leaves the publication and comes back after its pollers have stopped, while the row of
// its tablet in the safe time table from the poller before may still be there. The tablet's new
// poller does nothing for a while, and the CDC safe time must not get past the changes it has to
// write. The row from before is below the time the table came back: a poller that could still
// move it on would be on a tserver whose heartbeats do not get through, and the master sends the
// catalog safe times past a registry only with that registry.
TEST_F(CDCSDKCdcTableScopeTest, SafeTimeOfTableThatComesBackIntoPublication) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_NO_FATALS(SetUpTwoTables(conn, "TABLE t1, t2"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  const auto t1 = ASSERT_RESULT(GetTestTable("t1"));
  const auto t2 = ASSERT_RESULT(GetTestTable("t2"));

  std::map<HybridTime, int64_t> changes_up_to;
  TestThreadHolder thread_holder;
  StartSafeTimeSampling(&thread_holder, database_oid, &changes_up_to);

  ASSERT_OK(InsertRows(conn, "t2", 1, 10));
  ASSERT_OK(WaitForChanges(conn, 10, t2.filter));
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub DROP TABLE t2"));
  // Only once the pollers have stopped: until then they also write what commits after the drop.
  ASSERT_OK(WaitForPolling(t2, false /* polled */));
  ASSERT_OK(InsertRows(conn, "t2", 11, 20));

  PausePollersOf(t2.tablet_ids);
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub ADD TABLE t2"));
  const auto after_publishing = Now();
  ASSERT_OK(InsertRows(conn, "t2", 21, 30));
  ASSERT_OK(InsertRows(conn, "t1", 1, 10));
  ASSERT_OK(WaitForChanges(conn, 10, t1.filter));
  ASSERT_OK(WaitForPollers(t2.tablet_ids, true /* polled */));

  // The tablet's new poller writes nothing, and the CDC safe time stays below the rows written
  // since the table was published again.
  ASSERT_NO_FATALS(CheckCdcSafeTimeFor(
      10s * kTimeMultiplier, database_oid, [after_publishing](size_t, HybridTime safe_time) {
        ASSERT_LT(safe_time, after_publishing);
      }));
  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, t2.filter, 21, 30)), 0);

  ResumePollers();
  const auto safe_time = ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  thread_holder.Stop();
  ASSERT_EQ(
      ASSERT_RESULT(CountChanges(
          conn, Format("$0 AND commit_time <= $1", t2.filter, safe_time.ToUint64()))),
      20);
  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, t2.filter, 1, 10)), 10);
  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, t2.filter, 11, 20)), 0);
  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, t2.filter, 21, 30)), 10);
  ASSERT_NO_FATALS(VerifySampledSafeTimes(conn, changes_up_to));
}

// A table that is removed from its publication is polled until the changes from before that are
// in the CDC table, however far behind its pollers are, and not after.
TEST_F(CDCSDKCdcTableScopeTest, PublicationDropTable) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_NO_FATALS(SetUpTwoTables(conn, "TABLE t1, t2"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  const auto t1 = ASSERT_RESULT(GetTestTable("t1"));
  const auto t2 = ASSERT_RESULT(GetTestTable("t2"));

  ASSERT_OK(InsertRows(conn, "t2", 1, 10));
  ASSERT_OK(WaitForChanges(conn, 10, t2.filter));

  std::map<HybridTime, int64_t> changes_up_to;
  TestThreadHolder thread_holder;
  StartSafeTimeSampling(&thread_holder, database_oid, &changes_up_to);

  // Written while the table is published, and not read before it no longer is.
  PausePollersOf(t2.tablet_ids);
  ASSERT_OK(InsertRows(conn, "t2", 11, 30));
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub DROP TABLE t2"));
  const auto after_unpublishing = Now();
  ASSERT_OK(InsertRows(conn, "t1", 1, 10));

  // The table stays polled, and holds the safe time back.
  SleepFor(5s * kTimeMultiplier);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t2.filter)), 10);
  ASSERT_LT(ASSERT_RESULT(CdcSafeTime(0, database_oid)), after_unpublishing);
  ASSERT_OK(WaitForPolling(t2, true /* polled */));

  ResumePollers();
  ASSERT_OK(WaitForPolling(t2, false /* polled */));
  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, t2.filter, 1, 30)), 30);

  ASSERT_OK(InsertRows(conn, "t2", 31, 40));
  ASSERT_OK(InsertRows(conn, "t1", 11, 20));
  ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  thread_holder.Stop();
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t2.filter)), 30);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t1.filter)), 20);
  VerifySampledSafeTimes(conn, changes_up_to);
}

// A table goes in and out of the publication. What is written to it while it is in is in the CDC
// table. What is written while it is out, and not polled, is not: when the table comes back in,
// its pollers read from where they stopped, and leave those changes out.
TEST_F(CDCSDKCdcTableScopeTest, PublicationDropAndAddTableRepeatedly) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_NO_FATALS(SetUpTwoTables(conn, "TABLE t1, t2"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  const auto t2 = ASSERT_RESULT(GetTestTable("t2"));

  std::map<HybridTime, int64_t> changes_up_to;
  TestThreadHolder thread_holder;
  StartSafeTimeSampling(&thread_holder, database_oid, &changes_up_to);

  constexpr int kNumRounds = 3;
  for (int round = 0; round < kNumRounds; ++round) {
    const int first_id = 100 * round;
    ASSERT_OK(WaitForPolling(t2, true /* polled */));
    ASSERT_OK(InsertRows(conn, "t2", first_id + 1, first_id + 10));
    ASSERT_OK(conn.Execute("ALTER PUBLICATION pub DROP TABLE t2"));
    ASSERT_OK(WaitForPolling(t2, false /* polled */));
    ASSERT_OK(InsertRows(conn, "t2", first_id + 11, first_id + 20));
    ASSERT_OK(conn.Execute("ALTER PUBLICATION pub ADD TABLE t2"));
  }
  ASSERT_OK(InsertRows(conn, "t2", 100 * kNumRounds + 1, 100 * kNumRounds + 10));

  ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  ASSERT_OK(WaitForPolling(t2, true /* polled */));
  thread_holder.Stop();

  for (int round = 0; round < kNumRounds; ++round) {
    const int first_id = 100 * round;
    ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, t2.filter, first_id + 1, first_id + 10)), 10)
        << "Round " << round;
    ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, t2.filter, first_id + 11, first_id + 20)), 0)
        << "Round " << round;
  }
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t2.filter)), 10 * (kNumRounds + 1));
  VerifySampledSafeTimes(conn, changes_up_to);
}

// The master gets to see several changes to the publication at once, some time after they
// committed. The table is not published any more by then, and the changes from the times it was
// are still wanted: each change to the publication counts as of the time it committed.
TEST_F(CDCSDKCdcTableScopeTest, PublicationChangesSeenLate) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_NO_FATALS(SetUpTwoTables(conn, "TABLE t1"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  const auto t2 = ASSERT_RESULT(GetTestTable("t2"));

  std::map<HybridTime, int64_t> changes_up_to;
  TestThreadHolder thread_holder;
  StartSafeTimeSampling(&thread_holder, database_oid, &changes_up_to);

  PausePollerOf(master::kSysCatalogTabletId);
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub ADD TABLE t2"));
  ASSERT_OK(InsertRows(conn, "t2", 1, 10));
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub DROP TABLE t2"));
  ASSERT_OK(InsertRows(conn, "t2", 11, 20));
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub ADD TABLE t2"));
  ASSERT_OK(InsertRows(conn, "t2", 21, 30));
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub DROP TABLE t2"));
  const auto after_changes = Now();
  ASSERT_OK(InsertRows(conn, "t2", 31, 40));
  ASSERT_OK(InsertRows(conn, "t1", 1, 10));

  // The poller of the sys catalog tablet has not read the changes to the publication. The CDC
  // safe time waits for it.
  SleepFor(5s * kTimeMultiplier);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t2.filter)), 0);
  ASSERT_LT(ASSERT_RESULT(CdcSafeTime(0, database_oid)), after_changes);
  ASSERT_FALSE(ASSERT_RESULT(IsTablePolled(t2.table_id)));

  ResumePollers();
  ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  ASSERT_OK(WaitForPolling(t2, false /* polled */));
  thread_holder.Stop();

  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, t2.filter, 1, 10)), 10);
  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, t2.filter, 21, 30)), 10);
  // The rest was written while the table was not published. Its pollers may have read some of it
  // before they stopped.
  VerifySampledSafeTimes(conn, changes_up_to);
}

// Publications and the slots that are bound to them are created and dropped. A table is polled
// while it is in a publication that some slot is bound to.
TEST_F(CDCSDKCdcTableScopeTest, CreateAndDropPublications) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_NO_FATALS(SetUpTwoTables(conn, "TABLE t1"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  const auto t1 = ASSERT_RESULT(GetTestTable("t1"));
  const auto t2 = ASSERT_RESULT(GetTestTable("t2"));

  // A publication that no slot is bound to brings nothing into the tables that are polled.
  ASSERT_OK(InsertRows(conn, "t2", 1, 10));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub2 FOR TABLE t2"));
  ASSERT_OK(InsertRows(conn, "t2", 11, 20));
  ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  ASSERT_FALSE(ASSERT_RESULT(IsTablePolled(t2.table_id)));
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t2.filter)), 0);

  // A slot that is bound to it does, from the time the slot starts from.
  ASSERT_RESULT(CreateSlot("pub2", "slot2"));
  ASSERT_OK(InsertRows(conn, "t2", 21, 30));
  ASSERT_OK(WaitForChanges(conn, 10, t2.filter));

  // In the scope of two slots, then only of the one for all tables.
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub3 FOR ALL TABLES"));
  ASSERT_RESULT(CreateSlot("pub3", "slot3"));
  ASSERT_OK(DropSlot("slot2"));
  ASSERT_OK(conn.Execute("DROP PUBLICATION pub2"));
  ASSERT_OK(InsertRows(conn, "t2", 31, 40));
  ASSERT_OK(WaitForChanges(conn, 20, t2.filter));
  ASSERT_OK(WaitForPolling(t2, true /* polled */));

  ASSERT_OK(DropSlot("slot3"));
  ASSERT_OK(WaitForPolling(t2, false /* polled */));
  ASSERT_OK(conn.Execute("DROP PUBLICATION pub3"));
  ASSERT_OK(InsertRows(conn, "t2", 41, 50));
  ASSERT_OK(InsertRows(conn, "t1", 1, 10));

  ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, t2.filter, 21, 40)), 20);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t2.filter)), 20);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t1.filter)), 10);
  ASSERT_OK(WaitForPolling(t1, true /* polled */));
}

// With a publication for all tables, a table is polled from the time it is created.
TEST_F(CDCSDKCdcTableScopeTest, AllTablesPublicationCreateTable) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1", 1 /* num_tablets */));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR ALL TABLES"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  stream_id_ = ASSERT_RESULT(CreateSlotOfInternalStream());
  ASSERT_OK(WaitForCdcSafeTimeOnAllTservers(database_oid));

  std::map<HybridTime, int64_t> changes_up_to;
  TestThreadHolder thread_holder;
  StartSafeTimeSampling(&thread_holder, database_oid, &changes_up_to);

  ASSERT_OK(conn.Execute("CREATE TABLE t3 (id INT PRIMARY KEY, v TEXT) SPLIT INTO 3 TABLETS"));
  ASSERT_OK(InsertRows(conn, "t3", 1, 30));
  ASSERT_OK(InsertRows(conn, "t1", 1, 10));

  const auto safe_time = ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  thread_holder.Stop();
  const auto t3 = ASSERT_RESULT(GetTestTable("t3"));
  ASSERT_EQ(
      ASSERT_RESULT(CountChanges(
          conn, Format("$0 AND commit_time <= $1", t3.filter, safe_time.ToUint64()))),
      30);
  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, t3.filter, 1, 30)), 30);
  ASSERT_OK(WaitForPolling(t3, true /* polled */));
  // The CDC table is a table of the database too, and is not polled.
  ASSERT_FALSE(ASSERT_RESULT(IsTablePolled(
      ASSERT_RESULT(GetTestTable(master::kPgYbCdcChangesTableName)).table_id)));
  VerifySampledSafeTimes(conn, changes_up_to);
}

// A table that a publication for all tables publishes is dropped, with changes that its poller
// has not read. They still get to the CDC table, and the table does not hold the CDC safe time
// back after that.
TEST_F(CDCSDKCdcTableScopeTest, DropTableOfAllTablesPublication) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_NO_FATALS(SetUpTwoTables(conn, "ALL TABLES"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  const auto t1 = ASSERT_RESULT(GetTestTable("t1"));
  const auto t2 = ASSERT_RESULT(GetTestTable("t2"));

  ASSERT_OK(InsertRows(conn, "t2", 1, 10));
  ASSERT_OK(WaitForChanges(conn, 10, t2.filter));

  PausePollersOf(t2.tablet_ids);
  ASSERT_OK(InsertRows(conn, "t2", 11, 30));
  ASSERT_OK(conn.Execute("DROP TABLE t2"));
  ASSERT_OK(InsertRows(conn, "t1", 1, 10));
  // Nothing to wait on: the check is that the dropped table stays polled, and that nothing
  // else writes the rows its paused pollers have yet to read.
  SleepFor(3s * kTimeMultiplier);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t2.filter)), 10);
  ASSERT_TRUE(ASSERT_RESULT(IsTablePolled(t2.table_id)));

  ResumePollers();
  ASSERT_OK(WaitForChanges(conn, 30, t2.filter));
  ASSERT_OK(WaitForPolling(t2, false /* polled */));
  ASSERT_OK(InsertRows(conn, "t1", 11, 20));
  const auto safe_time = ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, t2.filter, 1, 30)), 30);
  ASSERT_EQ(
      ASSERT_RESULT(CountChanges(
          conn, Format("$0 AND commit_time <= $1", t1.filter, safe_time.ToUint64()))),
      20);
}

// A table of a publication cannot be dropped before it is removed from the publication. It is
// removed and dropped here before its poller has read its last changes.
TEST_F(CDCSDKCdcTableScopeTest, DropTableRemovedFromPublication) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_NO_FATALS(SetUpTwoTables(conn, "TABLE t1, t2"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  const auto t2 = ASSERT_RESULT(GetTestTable("t2"));

  ASSERT_OK(InsertRows(conn, "t2", 1, 10));
  ASSERT_OK(WaitForChanges(conn, 10, t2.filter));

  PausePollersOf(t2.tablet_ids);
  ASSERT_OK(InsertRows(conn, "t2", 11, 30));
  ASSERT_NOK(conn.Execute("DROP TABLE t2"));
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub DROP TABLE t2"));
  ASSERT_OK(conn.Execute("DROP TABLE t2"));
  // Nothing to wait on: the check is that nothing else writes the rows that the paused pollers
  // have yet to read.
  SleepFor(3s * kTimeMultiplier);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t2.filter)), 10);

  ResumePollers();
  ASSERT_OK(WaitForChanges(conn, 30, t2.filter));
  ASSERT_OK(WaitForPolling(t2, false /* polled */));
  ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, t2.filter, 1, 30)), 30);
}

// A partitioned table is a member of a publication by its own relation only, and a slot of the
// publication is given its leaf partitions. The master reads the tables in scope from the catalog
// in the first pass after the slot is created, and whenever pg_class changes. The leaf partitions,
// also one that is two levels down, stay polled through both.
TEST_F(CDCSDKCdcTableScopeTest, PublicationOfPartitionedTable) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(conn.Execute("CREATE TABLE p (id INT PRIMARY KEY, v TEXT) PARTITION BY RANGE (id)"));
  ASSERT_OK(conn.Execute("CREATE TABLE p1 PARTITION OF p FOR VALUES FROM (1) TO (100)"));
  ASSERT_OK(conn.Execute(
      "CREATE TABLE p2 PARTITION OF p FOR VALUES FROM (100) TO (200) PARTITION BY RANGE (id)"));
  ASSERT_OK(conn.Execute("CREATE TABLE p2a PARTITION OF p2 FOR VALUES FROM (100) TO (200)"));
  ASSERT_OK(CreateTestTable(conn, "t1", 1 /* num_tablets */));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE p"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  stream_id_ = ASSERT_RESULT(CreateSlotOfInternalStream());
  ASSERT_OK(WaitForCdcSafeTimeOnAllTservers(database_oid));
  const auto p1 = ASSERT_RESULT(GetTestTable("p1"));
  const auto p2a = ASSERT_RESULT(GetTestTable("p2a"));
  const auto t1 = ASSERT_RESULT(GetTestTable("t1"));
  ASSERT_OK(WaitForPolling(p1, true /* polled */));
  ASSERT_OK(WaitForPolling(p2a, true /* polled */));

  // Past the pass of the CDC bg task that brings the polled tables in line with the slots.
  SleepFor(3s * kTimeMultiplier);
  ASSERT_OK(InsertRows(conn, "p", 1, 10));
  ASSERT_OK(InsertRows(conn, "p", 101, 110));
  ASSERT_OK(InsertRows(conn, "t1", 1, 10));
  ASSERT_OK(WaitForChanges(conn, 10, p1.filter));
  ASSERT_OK(WaitForChanges(conn, 10, p2a.filter));

  // A change to pg_class that has nothing to do with the publication.
  ASSERT_OK(CreateTestTable(conn, "t2", 1 /* num_tablets */));
  ASSERT_OK(InsertRows(conn, "p", 11, 20));
  ASSERT_OK(InsertRows(conn, "p", 111, 120));

  ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  ASSERT_TRUE(ASSERT_RESULT(IsTablePolled(p1.table_id)));
  ASSERT_TRUE(ASSERT_RESULT(IsTablePolled(p2a.table_id)));
  ASSERT_FALSE(ASSERT_RESULT(IsTablePolled(t1.table_id)));
  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, p1.filter, 1, 20)), 20);
  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, p2a.filter, 101, 120)), 20);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t1.filter)), 0);
}

// A partition that is created after the slot is in the scope of the slot from when the statement
// commits, and one that is detached is in it up to then.
TEST_F(CDCSDKCdcTableScopeTest, PartitionCreatedAndDetached) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(conn.Execute("CREATE TABLE p (id INT PRIMARY KEY, v TEXT) PARTITION BY RANGE (id)"));
  ASSERT_OK(conn.Execute("CREATE TABLE p1 PARTITION OF p FOR VALUES FROM (1) TO (100)"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE p"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  stream_id_ = ASSERT_RESULT(CreateSlotOfInternalStream());
  ASSERT_OK(WaitForCdcSafeTimeOnAllTservers(database_oid));
  const auto p1 = ASSERT_RESULT(GetTestTable("p1"));
  ASSERT_OK(InsertRows(conn, "p", 1, 10));

  ASSERT_OK(conn.Execute("CREATE TABLE p2 PARTITION OF p FOR VALUES FROM (100) TO (200)"));
  const auto p2 = ASSERT_RESULT(GetTestTable("p2"));
  // The partition gets its retention barriers when the master applies the change to the catalog,
  // and not before the statement commits, as a table that is added to a publication does. What
  // is written to it in between is not polled, so the rows are inserted after.
  ASSERT_OK(WaitForPolling(p2, true /* polled */));
  ASSERT_OK(InsertRows(conn, "p", 101, 110));

  ASSERT_OK(conn.Execute("ALTER TABLE p DETACH PARTITION p1"));
  ASSERT_OK(WaitForPolling(p1, false /* polled */));
  ASSERT_OK(InsertRows(conn, "p1", 11, 20));
  ASSERT_OK(InsertRows(conn, "p", 111, 120));

  ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, p1.filter, 1, 10)), 10);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, p1.filter)), 10);
  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, p2.filter, 101, 120)), 20);
}

// Rows written to a partition right after it is created or attached, without waiting for it to
// be polled, arrive in the CDC table.
//
// Disabled: they are lost. Neither DDL tells the master before it commits, as ALTER PUBLICATION
// ... ADD TABLE does, and the internal stream of a database whose slots are all bound to table
// lists does not take a new table when its tablets are created. The partition gets its retention
// barriers, and its rows in cdc_state, only when the master applies the change to pg_class, and
// its pollers start after what was written before then. Master has the same gap for a slot bound
// to such a publication, where the partition never joins the stream, so it is to be fixed there
// first.
TEST_F(CDCSDKCdcTableScopeTest, DISABLED_RowsWrittenRightAfterPartitionIsCreatedOrAttached) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(conn.Execute("CREATE TABLE p (id INT PRIMARY KEY, v TEXT) PARTITION BY RANGE (id)"));
  ASSERT_OK(conn.Execute("CREATE TABLE p1 PARTITION OF p FOR VALUES FROM (1) TO (100)"));
  ASSERT_OK(conn.Execute("CREATE TABLE p3 (id INT PRIMARY KEY, v TEXT)"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE p"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  stream_id_ = ASSERT_RESULT(CreateSlotOfInternalStream());
  ASSERT_OK(WaitForCdcSafeTimeOnAllTservers(database_oid));

  ASSERT_OK(conn.Execute("CREATE TABLE p2 PARTITION OF p FOR VALUES FROM (100) TO (200)"));
  ASSERT_OK(InsertRows(conn, "p", 101, 110));
  ASSERT_OK(conn.Execute("ALTER TABLE p ATTACH PARTITION p3 FOR VALUES FROM (200) TO (300)"));
  ASSERT_OK(InsertRows(conn, "p", 201, 210));

  const auto p2 = ASSERT_RESULT(GetTestTable("p2"));
  const auto p3 = ASSERT_RESULT(GetTestTable("p3"));
  ASSERT_OK(WaitForPolling(p2, true /* polled */));
  ASSERT_OK(WaitForPolling(p3, true /* polled */));
  ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, p2.filter, 101, 110)), 10);
  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, p3.filter, 201, 210)), 10);
}

// The tables that are polled, and the times that go with them, survive a master restart: a table
// that was added stays, and one that was removed is still polled for its unread changes.
TEST_F(CDCSDKCdcTableScopeTest, PublicationChangesAcrossMasterRestart) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_NO_FATALS(SetUpTwoTables(conn, "TABLE t1"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  const auto t1 = ASSERT_RESULT(GetTestTable("t1"));
  const auto t2 = ASSERT_RESULT(GetTestTable("t2"));

  ASSERT_OK(InsertRows(conn, "t2", 1, 10));
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub ADD TABLE t2"));
  ASSERT_OK(InsertRows(conn, "t2", 11, 20));
  ASSERT_OK(WaitForChanges(conn, 10, t2.filter));

  std::map<HybridTime, int64_t> changes_up_to;
  TestThreadHolder thread_holder;
  StartSafeTimeSampling(&thread_holder, database_oid, &changes_up_to);

  ASSERT_OK(test_cluster()->mini_master()->Restart());
  ASSERT_OK(test_cluster()->WaitForAllTabletServers());
  ASSERT_OK(InsertRows(conn, "t2", 21, 30));
  ASSERT_OK(WaitForChanges(conn, 20, t2.filter));

  // Removed, with changes from before that not read yet.
  PausePollersOf(t2.tablet_ids);
  ASSERT_OK(InsertRows(conn, "t2", 31, 50));
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub DROP TABLE t2"));
  ASSERT_OK(InsertRows(conn, "t1", 1, 10));
  // For the master to get to see the change.
  ASSERT_OK(WaitForChanges(conn, 10, t1.filter));
  // Nothing to wait on: the check is that no more changes of t2 are written while its pollers
  // are paused, before the restart and after it.
  SleepFor(3s * kTimeMultiplier);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t2.filter)), 20);

  ASSERT_OK(test_cluster()->mini_master()->Restart());
  ASSERT_OK(test_cluster()->WaitForAllTabletServers());
  SleepFor(3s * kTimeMultiplier);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t2.filter)), 20);
  ASSERT_OK(WaitForPolling(t2, true /* polled */));

  ResumePollers();
  ASSERT_OK(WaitForPolling(t2, false /* polled */));
  ASSERT_OK(InsertRows(conn, "t2", 51, 60));
  ASSERT_OK(InsertRows(conn, "t1", 11, 20));
  ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  thread_holder.Stop();

  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, t2.filter, 11, 50)), 40);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t2.filter)), 40);
  VerifySampledSafeTimes(conn, changes_up_to);
}

// The tablet of a table that was added to the publication is split before it is polled. Its
// children are polled for the changes that their parent was to be polled for: those from after
// the table was published.
TEST_F(CDCSDKCdcTableScopeTest, PublicationAddTableThenSplit) {
  SetTabletSplitTestFlags();
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_NO_FATALS(SetUpTwoTables(conn, "TABLE t1"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  const auto t2 = ASSERT_RESULT(GetTestTable("t2"));
  ASSERT_EQ(t2.tablet_ids.size(), 1);

  std::map<HybridTime, int64_t> changes_up_to;
  TestThreadHolder thread_holder;
  StartSafeTimeSampling(&thread_holder, database_oid, &changes_up_to);

  ASSERT_OK(InsertRows(conn, "t2", 1, 20));
  PausePollersOf(t2.tablet_ids);
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub ADD TABLE t2"));
  ASSERT_OK(InsertRows(conn, "t2", 21, 50));
  SplitTablet("t2", t2.tablet_ids[0], 2);
  ASSERT_OK(InsertRows(conn, "t2", 51, 80));
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t2.filter)), 0);

  ResumePollers();
  ASSERT_OK(WaitForPollers(ASSERT_RESULT(TabletIds("t2")), true /* polled */));
  ASSERT_OK(WaitForPollers(t2.tablet_ids, false /* polled */));
  ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  thread_holder.Stop();

  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, t2.filter, 21, 80)), 60);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t2.filter)), 60);
  VerifySampledSafeTimes(conn, changes_up_to);
}

// The master is restarted after a table is added, before the pollers of the table have done
// anything. They still leave out the changes from before the table was published.
TEST_F(CDCSDKCdcTableScopeTest, PublicationAddTableAcrossMasterRestart) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_NO_FATALS(SetUpTwoTables(conn, "TABLE t1"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  const auto t2 = ASSERT_RESULT(GetTestTable("t2"));

  std::map<HybridTime, int64_t> changes_up_to;
  TestThreadHolder thread_holder;
  StartSafeTimeSampling(&thread_holder, database_oid, &changes_up_to);

  ASSERT_OK(InsertRows(conn, "t2", 1, 20));
  PausePollersOf(t2.tablet_ids);
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub ADD TABLE t2"));
  ASSERT_OK(InsertRows(conn, "t2", 21, 40));
  ASSERT_OK(WaitForPolling(t2, true /* polled */));

  ASSERT_OK(test_cluster()->mini_master()->Restart());
  ASSERT_OK(test_cluster()->WaitForAllTabletServers());
  ASSERT_OK(InsertRows(conn, "t2", 41, 60));
  // Nothing to wait on: the check is that no change of t2 is written while its pollers are
  // paused.
  SleepFor(3s * kTimeMultiplier);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t2.filter)), 0);

  ResumePollers();
  ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  ASSERT_OK(WaitForPolling(t2, true /* polled */));
  thread_holder.Stop();

  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, t2.filter, 21, 60)), 40);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t2.filter)), 40);
  VerifySampledSafeTimes(conn, changes_up_to);
}

// The leader of an added table's tablet changes before its poller has done anything. The poller
// on the new leader starts from the same place: after the table was published.
TEST_F(CDCSDKCdcTableScopeTest, PublicationAddTableThenLeaderChange) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_NO_FATALS(SetUpTwoTables(conn, "TABLE t1"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  const auto t2 = ASSERT_RESULT(GetTestTable("t2"));

  std::map<HybridTime, int64_t> changes_up_to;
  TestThreadHolder thread_holder;
  StartSafeTimeSampling(&thread_holder, database_oid, &changes_up_to);

  ASSERT_OK(InsertRows(conn, "t2", 1, 20));
  PausePollersOf(t2.tablet_ids);
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub ADD TABLE t2"));
  ASSERT_OK(InsertRows(conn, "t2", 21, 40));
  ASSERT_OK(WaitForPolling(t2, true /* polled */));

  auto table = ASSERT_RESULT(GetTable(&test_cluster_, test_namespace_name, "t2"));
  google::protobuf::RepeatedPtrField<master::TabletLocationsPB> tablets;
  ASSERT_OK(test_client()->GetTablets(table, 0, &tablets, nullptr));
  ASSERT_EQ(tablets.size(), 1);
  size_t leader_index = 0;
  size_t follower_index = 0;
  GetTabletLeaderAndAnyFollowerIndex(tablets, &leader_index, &follower_index);
  StartYbAdminClient();
  ASSERT_OK(StepDownLeader(follower_index, tablets[0].tablet_id()));
  ASSERT_OK(InsertRows(conn, "t2", 41, 60));
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t2.filter)), 0);

  ResumePollers();
  ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  thread_holder.Stop();

  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, t2.filter, 21, 60)), 40);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t2.filter)), 40);
  VerifySampledSafeTimes(conn, changes_up_to);
}

// A publication is changed in a transaction that also writes to the table, and by replacing its
// list of tables.
TEST_P(CDCSDKCdcTableDdlModeTest, PublicationChangeInTransactionAndSetTable) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_NO_FATALS(SetUpTwoTables(conn, "TABLE t1"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  const auto t1 = ASSERT_RESULT(GetTestTable("t1"));
  const auto t2 = ASSERT_RESULT(GetTestTable("t2"));

  std::map<HybridTime, int64_t> changes_up_to;
  TestThreadHolder thread_holder;
  StartSafeTimeSampling(&thread_holder, database_oid, &changes_up_to);

  // The table is written to in the transaction that publishes it. Whether the change to the
  // publication commits with the transaction or on its own, these rows commit no earlier.
  ASSERT_OK(InsertRows(conn, "t2", 1, 10));
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub ADD TABLE t2"));
  ASSERT_OK(InsertRows(conn, "t2", 11, 20));
  ASSERT_OK(conn.Execute("COMMIT"));
  ASSERT_OK(InsertRows(conn, "t2", 21, 30));
  ASSERT_OK(WaitForPolling(t2, true /* polled */));

  // And in the transaction that removes it from the publication.
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(InsertRows(conn, "t2", 31, 40));
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub DROP TABLE t2"));
  ASSERT_OK(conn.Execute("COMMIT"));
  ASSERT_OK(WaitForPolling(t2, false /* polled */));
  ASSERT_OK(InsertRows(conn, "t2", 41, 50));

  // One table replaces the other in the publication.
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub SET TABLE t2"));
  ASSERT_OK(InsertRows(conn, "t2", 51, 60));
  ASSERT_OK(WaitForPolling(t1, false /* polled */));
  ASSERT_OK(WaitForPolling(t2, true /* polled */));
  ASSERT_OK(InsertRows(conn, "t1", 1, 10));
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub SET TABLE t1, t2"));
  ASSERT_OK(InsertRows(conn, "t1", 11, 20));
  ASSERT_OK(InsertRows(conn, "t2", 61, 70));

  ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  ASSERT_OK(WaitForPolling(t1, true /* polled */));
  thread_holder.Stop();

  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, t2.filter, 1, 10)), 0);
  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, t2.filter, 11, 30)), 20);
  if (transactional_ddl()) {
    // The rows commit with the change to the publication, and were written before it.
    ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, t2.filter, 31, 40)), 10);
  }
  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, t2.filter, 41, 50)), 0);
  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, t2.filter, 51, 70)), 20);
  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, t1.filter, 1, 10)), 0);
  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, t1.filter, 11, 20)), 10);
  VerifySampledSafeTimes(conn, changes_up_to);
}

// Rows are inserted into two tables all along, while one of them goes in and out of the
// publication. The rows that were inserted while it was in are in the CDC table.
TEST_F(CDCSDKCdcTableScopeTest, PublicationChangesUnderLoad) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(CreateTestTable(conn, "t2"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  stream_id_ = ASSERT_RESULT(CreateSlotOfInternalStream());
  ASSERT_OK(WaitForCdcSafeTimeOnAllTservers(database_oid));
  const auto t1 = ASSERT_RESULT(GetTestTable("t1"));
  const auto t2 = ASSERT_RESULT(GetTestTable("t2"));

  std::map<HybridTime, int64_t> changes_up_to;
  TestThreadHolder sampling_thread;
  StartSafeTimeSampling(&sampling_thread, database_oid, &changes_up_to);
  TestThreadHolder insert_threads;
  StartInserts(&insert_threads, "t1");
  StartInserts(&insert_threads, "t2");

  const auto max_id = [&conn]() {
    return conn.FetchRow<int32_t>("SELECT coalesce(max(id), 0) FROM t2");
  };
  // The ids between which every row was inserted while the table was published: after the
  // statement that added it returned, and before the one that removed it was sent.
  std::vector<std::pair<int, int>> published_ids;
  constexpr int kNumRounds = 4;
  for (int round = 0; round < kNumRounds; ++round) {
    ASSERT_OK(conn.Execute("ALTER PUBLICATION pub ADD TABLE t2"));
    const auto first_id = ASSERT_RESULT(max_id()) + 1;
    SleepFor(2s * kTimeMultiplier);
    const auto last_id = ASSERT_RESULT(max_id());
    // The last round leaves the table published.
    if (round < kNumRounds - 1) {
      ASSERT_OK(conn.Execute("ALTER PUBLICATION pub DROP TABLE t2"));
      // In some rounds the table is added again while it is still polled.
      SleepFor((round % 2 == 0 ? 100ms : 4000ms) * kTimeMultiplier);
    }
    published_ids.emplace_back(first_id, last_id);
  }
  insert_threads.Stop();
  published_ids.back().second = ASSERT_RESULT(max_id());

  const auto safe_time = ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  ASSERT_OK(WaitForPolling(t2, true /* polled */));
  sampling_thread.Stop();

  for (const auto& [first_id, last_id] : published_ids) {
    const auto num_rows = ASSERT_RESULT(conn.FetchRow<int64_t>(
        Format("SELECT count(*) FROM t2 WHERE id BETWEEN $0 AND $1", first_id, last_id)));
    ASSERT_GT(num_rows, 0);
    ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, t2.filter, first_id, last_id)), num_rows)
        << "Rows " << first_id << " to " << last_id;
  }
  ASSERT_EQ(
      ASSERT_RESULT(CountChanges(
          conn, Format("$0 AND commit_time <= $1", t1.filter, safe_time.ToUint64()))),
      ASSERT_RESULT(conn.FetchRow<int64_t>("SELECT count(*) FROM t1")));
  VerifySampledSafeTimes(conn, changes_up_to);
}

// A statement that rewrites a published table moves it to another DocDB table. The changes of
// the old one from before the statement committed, the rows that the statement copied, and the
// changes of the new one are all in the CDC table.
TEST_P(CDCSDKCdcTableDdlModeTest, TableRewrite) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  stream_id_ = ASSERT_RESULT(CreateSlotOfInternalStream());
  ASSERT_OK(WaitForCdcSafeTimeOnAllTservers(database_oid));
  const auto old_table = ASSERT_RESULT(GetCurrentTestTable(conn, "t1"));

  std::map<HybridTime, int64_t> changes_up_to;
  TestThreadHolder thread_holder;
  StartSafeTimeSampling(&thread_holder, database_oid, &changes_up_to);

  ASSERT_OK(InsertRows(conn, "t1", 1, 10));
  const auto before_rewrite = Now();
  ASSERT_OK(conn.Execute("ALTER TABLE t1 ADD COLUMN c INT DEFAULT random()"));
  const auto after_rewrite = Now();
  const auto new_table = ASSERT_RESULT(GetCurrentTestTable(conn, "t1"));
  ASSERT_NE(new_table.table_id, old_table.table_id);
  ASSERT_OK(InsertRows(conn, "t1", 11, 20));

  const auto safe_time = ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  ASSERT_OK(WaitForPolling(old_table, false /* polled */));
  ASSERT_OK(WaitForPolling(new_table, true /* polled */));
  ASSERT_EQ(ASSERT_RESULT(NumPolledTables()), 1);
  thread_holder.Stop();

  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, old_table.filter, 1, 10)), 10);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, old_table.filter)), 10);
  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, new_table.filter, 1, 10)), 10);
  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, new_table.filter, 11, 20)), 10);
  ASSERT_EQ(
      ASSERT_RESULT(CountChanges(
          conn, Format("$0 AND commit_time <= $1", new_table.filter, safe_time.ToUint64()))),
      20);

  // The rows that the statement copied commit with its change to pg_class, which is the time
  // from which the new table is polled.
  const auto copied_rows = Format(
      "$0 AND ($1)::int BETWEEN 1 AND 10", new_table.filter, Int32Value("after", kIdAttnum));
  const auto relfilenode_attnum = ASSERT_RESULT(conn.FetchRow<int32_t>(
      "SELECT attnum::int FROM pg_attribute "
      "WHERE attrelid = 'pg_class'::regclass AND attname = 'relfilenode'"));
  const HybridTime rewrite_time(static_cast<uint64_t>(ASSERT_RESULT(conn.FetchRow<int64_t>(Format(
      "SELECT min(commit_time) FROM $0 WHERE relfilenode = $1 AND ($2)::bigint = $3",
      master::kPgYbCdcChangesTableName, kPgClassTableOid,
      Uint32Value("after", relfilenode_attnum),
      ASSERT_RESULT(GetPgsqlTableOid(new_table.table_id)))))));
  ASSERT_GT(rewrite_time, before_rewrite);
  ASSERT_LT(rewrite_time, after_rewrite);
  ASSERT_EQ(
      ASSERT_RESULT(CountChanges(
          conn, Format("$0 AND commit_time = $1", copied_rows, rewrite_time.ToUint64()))),
      10);
  // So a reader that looks up the relation's table as of the commit time of a change finds the
  // table that the change is in: the old one before the rewrite, and the new one from it on.
  ASSERT_EQ(
      ASSERT_RESULT(CountChanges(
          conn, Format("$0 AND commit_time >= $1", old_table.filter, rewrite_time.ToUint64()))),
      0);
  ASSERT_EQ(
      ASSERT_RESULT(CountChanges(
          conn, Format("$0 AND commit_time < $1", new_table.filter, rewrite_time.ToUint64()))),
      0);
  VerifySampledSafeTimes(conn, changes_up_to);
}

// Every kind of statement that rewrites a table, one after the other. For each of them, the CDC
// table has what the table held before in the changes of its old DocDB table, the rows that the
// statement copied as the first changes of the new one, and in the end the rows of the table in
// the changes of its last one.
TEST_P(CDCSDKCdcTableDdlModeTest, TableRewriteStatements) {
  // A rewrite gives the new DocDB table the default replica identity, whatever the relation has,
  // and the stream goes by the table. With the default one, the updates and deletes of the
  // table that is left without a primary key here would not tell which row they are for.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_yb_default_replica_identity) = "FULL";
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR ALL TABLES"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  stream_id_ = ASSERT_RESULT(CreateSlotOfInternalStream());
  ASSERT_OK(WaitForCdcSafeTimeOnAllTservers(database_oid));

  std::map<HybridTime, int64_t> changes_up_to;
  TestThreadHolder thread_holder;
  StartSafeTimeSampling(&thread_holder, database_oid, &changes_up_to);

  // The statements, and whether they copy the rows to the new table.
  const std::vector<std::pair<std::string, bool>> statements = {
      {"ALTER TABLE t1 ADD COLUMN c1 INT DEFAULT random()", true},
      {"ALTER TABLE t1 ADD COLUMN c2 SERIAL", true},
      {"ALTER TABLE t1 ALTER COLUMN c1 TYPE DOUBLE PRECISION", true},
      {"ALTER TABLE t1 ALTER COLUMN c1 TYPE INT USING (c2 * 100)::INT", true},
      {"ALTER TABLE t1 DROP CONSTRAINT t1_pkey", true},
      {"ALTER TABLE t1 ADD PRIMARY KEY (id)", true},
      {"TRUNCATE TABLE t1", false},
      {"ALTER TABLE t1 ALTER COLUMN c1 TYPE BIGINT", true},
  };
  struct Rewrite {
    std::string statement;
    bool copies_rows;
    TestTable old_table;
    // What the table held when the statement was sent.
    std::string rows;
    HybridTime before;
    HybridTime after;
  };
  std::vector<Rewrite> rewrites;
  int first_id = 1;
  for (const auto& [statement, copies_rows] : statements) {
    ASSERT_OK(ChangeRows(conn, "t1", first_id));
    first_id += 100;
    Rewrite rewrite;
    rewrite.statement = statement;
    rewrite.copies_rows = copies_rows;
    rewrite.old_table = ASSERT_RESULT(GetCurrentTestTable(conn, "t1"));
    rewrite.rows = ASSERT_RESULT(TableRows(conn, "t1"));
    ASSERT_FALSE(rewrite.rows.empty());
    rewrite.before = Now();
    ASSERT_OK(conn.Execute(statement));
    rewrite.after = Now();
    rewrites.push_back(std::move(rewrite));
  }
  ASSERT_OK(ChangeRows(conn, "t1", first_id));
  const auto last_table = ASSERT_RESULT(GetCurrentTestTable(conn, "t1"));

  ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  ASSERT_OK(WaitForPolling(last_table, true /* polled */));
  thread_holder.Stop();

  for (size_t i = 0; i < rewrites.size(); ++i) {
    const auto& rewrite = rewrites[i];
    SCOPED_TRACE(rewrite.statement);
    const auto& new_table = i + 1 < rewrites.size() ? rewrites[i + 1].old_table : last_table;
    ASSERT_NE(new_table.table_id, rewrite.old_table.table_id);
    ASSERT_OK(WaitForPolling(rewrite.old_table, false /* polled */));

    ASSERT_EQ(ASSERT_RESULT(ReplayChanges(conn, rewrite.old_table.filter)), rewrite.rows);
    ASSERT_EQ(
        ASSERT_RESULT(CountChanges(
            conn, Format(
                      "$0 AND commit_time >= $1", rewrite.old_table.filter,
                      rewrite.before.ToUint64()))),
        0);

    // The changes of the new table from before anything else was done to it.
    const auto copied_rows =
        Format("$0 AND commit_time <= $1", new_table.filter, rewrite.after.ToUint64());
    ASSERT_EQ(
        ASSERT_RESULT(ReplayChanges(conn, copied_rows)), rewrite.copies_rows ? rewrite.rows : "");
    ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, Format("$0 AND op <> 'I'", copied_rows))), 0);
    ASSERT_EQ(
        ASSERT_RESULT(conn.FetchRow<int64_t>(Format(
            "SELECT count(DISTINCT commit_time) FROM $0 WHERE $1 AND commit_time > $2",
            master::kPgYbCdcChangesTableName, copied_rows, rewrite.before.ToUint64()))),
        rewrite.copies_rows ? 1 : 0);
    ASSERT_EQ(
        ASSERT_RESULT(CountChanges(
            conn, Format("$0 AND commit_time <= $1", copied_rows, rewrite.before.ToUint64()))),
        0);
  }
  ASSERT_EQ(
      ASSERT_RESULT(ReplayChanges(conn, last_table.filter)), ASSERT_RESULT(TableRows(conn, "t1")));
  ASSERT_EQ(ASSERT_RESULT(NumPolledTables()), 1);
  VerifySampledSafeTimes(conn, changes_up_to);
}

// The pollers of a table are behind when the table is rewritten. Its old tablets are polled
// until the changes from before that are in the CDC table, and the CDC safe time waits for them:
// a reader does not get the rows that the statement copied before those changes.
TEST_P(CDCSDKCdcTableDdlModeTest, TableRewriteWithUnreadChanges) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_NO_FATALS(SetUpTwoTables(conn, "TABLE t1, t2"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  const auto old_table = ASSERT_RESULT(GetCurrentTestTable(conn, "t1"));
  const auto t2 = ASSERT_RESULT(GetTestTable("t2"));

  std::map<HybridTime, int64_t> changes_up_to;
  TestThreadHolder thread_holder;
  StartSafeTimeSampling(&thread_holder, database_oid, &changes_up_to);

  ASSERT_OK(InsertRows(conn, "t1", 1, 10));
  ASSERT_OK(WaitForChanges(conn, 10, old_table.filter));

  PausePollersOf(old_table.tablet_ids);
  ASSERT_OK(InsertRows(conn, "t1", 11, 30));
  const auto before_rewrite = Now();
  ASSERT_OK(conn.Execute("ALTER TABLE t1 ADD COLUMN c INT DEFAULT random()"));
  const auto new_table = ASSERT_RESULT(GetCurrentTestTable(conn, "t1"));
  ASSERT_OK(InsertRows(conn, "t1", 31, 40));
  ASSERT_OK(InsertRows(conn, "t2", 1, 10));

  // The pollers of the new tablets are not held up.
  ASSERT_OK(WaitForChanges(conn, 40, new_table.filter));
  ASSERT_OK(WaitForChanges(conn, 10, t2.filter));
  // Nothing to wait on: the check is that the old table stays polled and gets no more changes.
  SleepFor(3s * kTimeMultiplier);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, old_table.filter)), 10);
  ASSERT_TRUE(ASSERT_RESULT(IsTablePolled(old_table.table_id)));
  for (size_t i = 0; i < test_cluster()->num_tablet_servers(); ++i) {
    const auto safe_time = ASSERT_RESULT(CdcSafeTime(i, database_oid));
    ASSERT_TRUE(safe_time.is_valid());
    ASSERT_LT(safe_time, before_rewrite);
  }

  ResumePollers();
  ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  ASSERT_OK(WaitForPolling(old_table, false /* polled */));
  ASSERT_OK(WaitForPolling(new_table, true /* polled */));
  thread_holder.Stop();

  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, old_table.filter, 1, 30)), 30);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, old_table.filter)), 30);
  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, new_table.filter, 1, 40)), 40);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, new_table.filter)), 40);
  VerifySampledSafeTimes(conn, changes_up_to);
}

// The pollers of the tablets that a rewrite gave the table do nothing for a while. The CDC safe
// time must wait for them, at a time before the rewrite, although every other poller has got
// past it. The master only gets to compute the polled tablets in the background long after the
// rewrite: they have to be in place by the time the poller of the sys catalog tablet has it.
TEST_P(CDCSDKCdcTableDdlModeTest, SafeTimeHeldUntilRewrittenTableIsPolled) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_NO_FATALS(SetUpTwoTables(conn, "TABLE t1, t2"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  const auto old_table = ASSERT_RESULT(GetCurrentTestTable(conn, "t1"));
  const auto t2 = ASSERT_RESULT(GetTestTable("t2"));

  ASSERT_OK(InsertRows(conn, "t1", 1, 10));
  ASSERT_OK(WaitForChanges(conn, 10, old_table.filter));

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_catalog_manager_cdc_bg_task_wait_ms) = 15000 * kTimeMultiplier;
  // For a pass of the background task that is under way.
  SleepFor(2s * kTimeMultiplier);
  // A poller that is created from now on does not poll. Those of the new tablets are the only
  // ones.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_block_first_poll) = true;

  const auto before_rewrite = Now();
  ASSERT_OK(conn.Execute("ALTER TABLE t1 ADD COLUMN c INT DEFAULT random()"));
  const auto after_rewrite = Now();
  const auto new_table = ASSERT_RESULT(GetCurrentTestTable(conn, "t1"));
  ASSERT_OK(InsertRows(conn, "t1", 11, 20));
  ASSERT_OK(InsertRows(conn, "t2", 1, 10));
  ASSERT_OK(WaitForChanges(conn, 10, t2.filter));

  const auto deadline = CoarseMonoClock::Now() + 10s * kTimeMultiplier;
  while (CoarseMonoClock::Now() < deadline) {
    for (size_t i = 0; i < test_cluster()->num_tablet_servers(); ++i) {
      const auto safe_time = ASSERT_RESULT(CdcSafeTime(i, database_oid));
      ASSERT_TRUE(safe_time.is_valid());
      ASSERT_LT(safe_time, after_rewrite);
    }
    SleepFor(200ms);
  }
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, new_table.filter)), 0);
  ASSERT_TRUE(ASSERT_RESULT(IsTablePolled(new_table.table_id)));

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_block_first_poll) = false;
  const auto safe_time = ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  ASSERT_GT(safe_time, before_rewrite);
  ASSERT_EQ(
      ASSERT_RESULT(CountChanges(
          conn, Format("$0 AND commit_time <= $1", new_table.filter, safe_time.ToUint64()))),
      20);
  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, new_table.filter, 1, 20)), 20);
  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, old_table.filter, 1, 10)), 10);
}

// The master is restarted after a table is rewritten, while the pollers of the old tablets are
// behind. The old table is dropped by then, and its tablets are still polled to the end.
TEST_P(CDCSDKCdcTableDdlModeTest, TableRewriteAcrossMasterRestart) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  stream_id_ = ASSERT_RESULT(CreateSlotOfInternalStream());
  ASSERT_OK(WaitForCdcSafeTimeOnAllTservers(database_oid));
  const auto old_table = ASSERT_RESULT(GetCurrentTestTable(conn, "t1"));

  std::map<HybridTime, int64_t> changes_up_to;
  TestThreadHolder thread_holder;
  StartSafeTimeSampling(&thread_holder, database_oid, &changes_up_to);

  ASSERT_OK(InsertRows(conn, "t1", 1, 10));
  ASSERT_OK(WaitForChanges(conn, 10, old_table.filter));

  PausePollersOf(old_table.tablet_ids);
  ASSERT_OK(InsertRows(conn, "t1", 11, 30));
  ASSERT_OK(conn.Execute("ALTER TABLE t1 ADD COLUMN c INT DEFAULT random()"));
  const auto new_table = ASSERT_RESULT(GetCurrentTestTable(conn, "t1"));
  ASSERT_OK(InsertRows(conn, "t1", 31, 40));
  // The master has seen the rewrite.
  ASSERT_OK(WaitForChanges(conn, 40, new_table.filter));

  ASSERT_OK(test_cluster()->mini_master()->Restart());
  ASSERT_OK(test_cluster()->WaitForAllTabletServers());
  ASSERT_OK(InsertRows(conn, "t1", 41, 50));
  ASSERT_OK(WaitForChanges(conn, 50, new_table.filter));
  // Nothing to wait on: the check is that the old table gets no more changes after the restart.
  SleepFor(3s * kTimeMultiplier);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, old_table.filter)), 10);
  ASSERT_OK(WaitForPolling(old_table, true /* polled */));

  ResumePollers();
  ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  ASSERT_OK(WaitForPolling(old_table, false /* polled */));
  ASSERT_OK(WaitForPolling(new_table, true /* polled */));
  thread_holder.Stop();

  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, old_table.filter, 1, 30)), 30);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, old_table.filter)), 30);
  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, new_table.filter, 1, 50)), 50);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, new_table.filter)), 50);
  VerifySampledSafeTimes(conn, changes_up_to);
}

// A table is rewritten twice before the poller of the sys catalog tablet reads the first
// rewrite. The table that the relation had in between is dropped by then. It is still polled,
// for the time that it was the relation's table.
TEST_P(CDCSDKCdcTableDdlModeTest, TableRewritesSeenLate) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  stream_id_ = ASSERT_RESULT(CreateSlotOfInternalStream());
  ASSERT_OK(WaitForCdcSafeTimeOnAllTservers(database_oid));
  const auto first_table = ASSERT_RESULT(GetCurrentTestTable(conn, "t1"));

  std::map<HybridTime, int64_t> changes_up_to;
  TestThreadHolder thread_holder;
  StartSafeTimeSampling(&thread_holder, database_oid, &changes_up_to);

  ASSERT_OK(InsertRows(conn, "t1", 1, 10));
  ASSERT_OK(WaitForChanges(conn, 10, first_table.filter));

  PausePollerOf(master::kSysCatalogTabletId);
  ASSERT_OK(InsertRows(conn, "t1", 11, 20));
  ASSERT_OK(conn.Execute("ALTER TABLE t1 ADD COLUMN c INT DEFAULT random()"));
  const auto second_table = ASSERT_RESULT(GetCurrentTestTable(conn, "t1"));
  ASSERT_OK(InsertRows(conn, "t1", 21, 30));
  ASSERT_OK(conn.Execute("ALTER TABLE t1 ALTER COLUMN c TYPE BIGINT"));
  const auto after_rewrites = Now();
  const auto third_table = ASSERT_RESULT(GetCurrentTestTable(conn, "t1"));
  ASSERT_OK(InsertRows(conn, "t1", 31, 40));

  // Nothing to wait on: the check is that the master does not act on the rewrites, and no
  // change of the later tables is written, while the sys catalog poller is paused.
  SleepFor(5s * kTimeMultiplier);
  ASSERT_TRUE(ASSERT_RESULT(IsTablePolled(first_table.table_id)));
  ASSERT_FALSE(ASSERT_RESULT(IsTablePolled(second_table.table_id)));
  ASSERT_FALSE(ASSERT_RESULT(IsTablePolled(third_table.table_id)));
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, second_table.filter)), 0);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, third_table.filter)), 0);
  ASSERT_LT(ASSERT_RESULT(CdcSafeTime(0, database_oid)), after_rewrites);

  ResumePollers();
  ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  ASSERT_OK(WaitForPolling(first_table, false /* polled */));
  ASSERT_OK(WaitForPolling(second_table, false /* polled */));
  ASSERT_OK(WaitForPolling(third_table, true /* polled */));
  thread_holder.Stop();

  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, first_table.filter, 1, 20)), 20);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, first_table.filter)), 20);
  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, second_table.filter, 1, 30)), 30);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, second_table.filter)), 30);
  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, third_table.filter, 1, 40)), 40);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, third_table.filter)), 40);
  VerifySampledSafeTimes(conn, changes_up_to);
}

// A table is rewritten in a transaction that changes it before and after. All of that commits
// at one time: the old table is polled up to that time, and the new one from that time on. A
// rewrite that is rolled back changes nothing.
TEST_F(CDCSDKCdcTableTransactionalDdlTest, TableRewriteInTransaction) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  stream_id_ = ASSERT_RESULT(CreateSlotOfInternalStream());
  ASSERT_OK(WaitForCdcSafeTimeOnAllTservers(database_oid));
  const auto old_table = ASSERT_RESULT(GetCurrentTestTable(conn, "t1"));

  std::map<HybridTime, int64_t> changes_up_to;
  TestThreadHolder thread_holder;
  StartSafeTimeSampling(&thread_holder, database_oid, &changes_up_to);

  ASSERT_OK(InsertRows(conn, "t1", 1, 10));
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(InsertRows(conn, "t1", 11, 20));
  ASSERT_OK(conn.Execute("ALTER TABLE t1 ADD COLUMN c INT DEFAULT random()"));
  ASSERT_OK(InsertRows(conn, "t1", 21, 30));
  ASSERT_OK(conn.Execute("COMMIT"));
  const auto new_table = ASSERT_RESULT(GetCurrentTestTable(conn, "t1"));
  ASSERT_NE(new_table.table_id, old_table.table_id);

  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("ALTER TABLE t1 ALTER COLUMN c TYPE BIGINT"));
  ASSERT_OK(InsertRows(conn, "t1", 31, 40));
  ASSERT_OK(conn.Execute("ROLLBACK"));
  ASSERT_EQ(ASSERT_RESULT(GetCurrentTestTable(conn, "t1")).table_id, new_table.table_id);
  ASSERT_OK(InsertRows(conn, "t1", 41, 50));

  ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  ASSERT_OK(WaitForPolling(old_table, false /* polled */));
  ASSERT_OK(WaitForPolling(new_table, true /* polled */));
  ASSERT_EQ(ASSERT_RESULT(NumPolledTables()), 1);
  thread_holder.Stop();

  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, old_table.filter, 1, 20)), 20);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, old_table.filter)), 20);
  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, new_table.filter, 1, 30)), 30);
  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, new_table.filter, 41, 50)), 10);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, new_table.filter)), 40);
  // Nothing of the transaction that was rolled back, in any table.
  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, "true", 31, 40)), 0);
  // What the transaction with the rewrite did commits at one time, in both tables.
  ASSERT_EQ(
      ASSERT_RESULT(conn.FetchRow<int64_t>(Format(
          "SELECT count(DISTINCT commit_time) FROM $0 WHERE "
          "($1 AND ($3)::int BETWEEN 11 AND 20) OR ($2 AND ($3)::int BETWEEN 1 AND 30)",
          master::kPgYbCdcChangesTableName, old_table.filter, new_table.filter,
          Int32Value("after", kIdAttnum)))),
      1);
  VerifySampledSafeTimes(conn, changes_up_to);
}

// The rewrite of a table that no publication has changes nothing. When the table is published
// later, the DocDB table that it has by then is polled.
TEST_P(CDCSDKCdcTableDdlModeTest, TableRewriteOfUnpublishedTable) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_NO_FATALS(SetUpTwoTables(conn, "TABLE t1"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  const auto t1 = ASSERT_RESULT(GetTestTable("t1"));
  const auto old_table = ASSERT_RESULT(GetCurrentTestTable(conn, "t2"));

  ASSERT_OK(InsertRows(conn, "t2", 1, 10));
  ASSERT_OK(conn.Execute("ALTER TABLE t2 ADD COLUMN c INT DEFAULT random()"));
  const auto new_table = ASSERT_RESULT(GetCurrentTestTable(conn, "t2"));
  ASSERT_NE(new_table.table_id, old_table.table_id);
  ASSERT_OK(InsertRows(conn, "t2", 11, 20));
  ASSERT_OK(InsertRows(conn, "t1", 1, 10));
  ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  ASSERT_FALSE(ASSERT_RESULT(IsTablePolled(old_table.table_id)));
  ASSERT_FALSE(ASSERT_RESULT(IsTablePolled(new_table.table_id)));
  ASSERT_EQ(ASSERT_RESULT(NumPolledTables()), 1);

  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub ADD TABLE t2"));
  ASSERT_OK(InsertRows(conn, "t2", 21, 30));
  ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  ASSERT_OK(WaitForPolling(new_table, true /* polled */));
  ASSERT_EQ(ASSERT_RESULT(NumPolledTables()), 2);

  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, old_table.filter)), 0);
  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, new_table.filter, 21, 30)), 10);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, new_table.filter)), 10);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t1.filter)), 10);
}

// The tablet of a table is split and the table is rewritten, all before the poller of the tablet
// has read its last changes or has been told about the split. A master that has just started
// finds the children as the tablets of a dropped table, and has them polled to the end. All the
// tablets of the dropped table are deleted after that.
TEST_P(CDCSDKCdcTableDdlModeTest, TableRewriteOfSplitTable) {
  SetTabletSplitTestFlags();
  SetHiddenTabletDeletionTestFlags();
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_NO_FATALS(SetUpTwoTables(conn, "TABLE t1"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  const auto old_table = ASSERT_RESULT(GetCurrentTestTable(conn, "t1"));
  ASSERT_EQ(old_table.tablet_ids.size(), 1);
  const auto parent = old_table.tablet_ids[0];

  std::map<HybridTime, int64_t> changes_up_to;
  TestThreadHolder thread_holder;
  StartSafeTimeSampling(&thread_holder, database_oid, &changes_up_to);

  ASSERT_OK(InsertRows(conn, "t1", 1, 30));
  ASSERT_OK(WaitForChanges(conn, 30, old_table.filter));

  PausePollerOf(parent);
  ASSERT_OK(InsertRows(conn, "t1", 31, 45));
  SplitTablet("t1", parent, 2);
  const auto children = ASSERT_RESULT(TabletIds("t1"));
  std::vector<TabletId> old_tablets = children;
  old_tablets.push_back(parent);
  PausePollersOf(old_tablets);
  ASSERT_OK(InsertRows(conn, "t1", 46, 60));
  ASSERT_OK(conn.Execute("ALTER TABLE t1 ADD COLUMN c INT DEFAULT random()"));
  const auto new_table = ASSERT_RESULT(GetCurrentTestTable(conn, "t1"));
  ASSERT_OK(InsertRows(conn, "t1", 61, 90));
  ASSERT_OK(WaitForChanges(conn, 90, new_table.filter));
  // The poller of the parent has not been told about the split.
  ASSERT_OK(WaitForPollers({parent}, true /* polled */));
  ASSERT_OK(WaitForPollers(children, false /* polled */));

  ASSERT_OK(test_cluster()->mini_master()->Restart());
  ASSERT_OK(test_cluster()->WaitForAllTabletServers());
  ASSERT_OK(WaitForPollers(children, true /* polled */));
  // Nothing to wait on: the check is that the old table stays polled and gets no more changes.
  SleepFor(3s * kTimeMultiplier);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, old_table.filter)), 30);
  ASSERT_TRUE(ASSERT_RESULT(IsTablePolled(old_table.table_id)));

  ResumePollers();
  ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  ASSERT_OK(WaitForPollers(old_tablets, false /* polled */));
  ASSERT_OK(WaitForPolling(new_table, true /* polled */));
  ASSERT_OK(WaitForTabletsDeleted(old_tablets));
  thread_holder.Stop();

  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, old_table.filter, 1, 60)), 60);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, old_table.filter)), 60);
  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, new_table.filter, 1, 90)), 90);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, new_table.filter)), 90);
  VerifySampledSafeTimes(conn, changes_up_to);
}

// Rows are inserted all along while one of two tables is rewritten again and again. Every row
// that a rewrite found in the table is in the changes of the table's DocDB table from before,
// and every row of the table is in the changes of its last one.
TEST_P(CDCSDKCdcTableDdlModeTest, TableRewritesUnderLoad) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(CreateTestTable(conn, "t2"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1, t2"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  stream_id_ = ASSERT_RESULT(CreateSlotOfInternalStream());
  ASSERT_OK(WaitForCdcSafeTimeOnAllTservers(database_oid));
  const auto t2 = ASSERT_RESULT(GetTestTable("t2"));

  std::map<HybridTime, int64_t> changes_up_to;
  TestThreadHolder sampling_thread;
  StartSafeTimeSampling(&sampling_thread, database_oid, &changes_up_to);
  TestThreadHolder insert_threads;
  StartInserts(&insert_threads, "t1");
  StartInserts(&insert_threads, "t2");

  // The DocDB tables that t1 has had, in order.
  std::vector<TestTable> tables = {ASSERT_RESULT(GetCurrentTestTable(conn, "t1"))};
  const std::vector<std::string> statements = {
      "ALTER TABLE t1 ADD COLUMN c1 INT DEFAULT random()",
      "ALTER TABLE t1 ADD COLUMN c2 SERIAL",
      "ALTER TABLE t1 ALTER COLUMN c1 TYPE BIGINT",
      "ALTER TABLE t1 ALTER COLUMN c1 TYPE INT USING (c2 % 1000)::INT",
  };
  for (const auto& statement : statements) {
    SleepFor(2s * kTimeMultiplier);
    // Without table locks, a statement that copies a table fails when a row is inserted while
    // it runs. The inserts go on until right before the statement, and from right after it.
    pause_inserts_ = !transactional_ddl();
    ASSERT_OK(LoggedWaitFor(
        [&]() -> Result<bool> {
          auto status = conn.Execute(statement);
          WARN_NOT_OK(status, Format("Failed to execute $0", statement));
          return status.ok();
        },
        kTimeout, Format("Execute $0", statement)));
    pause_inserts_ = false;
    tables.push_back(ASSERT_RESULT(GetCurrentTestTable(conn, "t1")));
    ASSERT_NE(tables.back().table_id, tables[tables.size() - 2].table_id);
  }
  SleepFor(2s * kTimeMultiplier);
  insert_threads.Stop();

  const auto safe_time = ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  ASSERT_OK(WaitForPolling(tables.back(), true /* polled */));
  sampling_thread.Stop();

  const auto ids_of = [](const std::string& filter) {
    return Format(
        "SELECT ($0)::int FROM $1 WHERE $2 AND op = 'I'", Int32Value("after", kIdAttnum),
        master::kPgYbCdcChangesTableName, filter);
  };
  for (size_t i = 0; i + 1 < tables.size(); ++i) {
    SCOPED_TRACE(statements[i]);
    ASSERT_OK(WaitForPolling(tables[i], false /* polled */));
    // The rows that the statement copied are the first changes of the new table.
    const auto copied_rows = Format(
        "$0 AND commit_time = (SELECT min(commit_time) FROM $1 WHERE $0)", tables[i + 1].filter,
        master::kPgYbCdcChangesTableName);
    ASSERT_GT(ASSERT_RESULT(CountChanges(conn, copied_rows)), 0);
    ASSERT_EQ(
        ASSERT_RESULT(CountChanges(
            conn,
            Format(
                "$0 AND ($1)::int NOT IN ($2)", copied_rows, Int32Value("after", kIdAttnum),
                ids_of(tables[i].filter)))),
        0);
  }
  ASSERT_EQ(
      ASSERT_RESULT(conn.FetchRow<int64_t>(Format(
          "SELECT count(*) FROM t1 WHERE id NOT IN ($0)",
          ids_of(Format(
              "$0 AND commit_time <= $1", tables.back().filter, safe_time.ToUint64()))))),
      0);
  ASSERT_GT(ASSERT_RESULT(conn.FetchRow<int64_t>("SELECT count(*) FROM t1")), 0);
  ASSERT_EQ(
      ASSERT_RESULT(CountChanges(
          conn, Format("$0 AND commit_time <= $1", t2.filter, safe_time.ToUint64()))),
      ASSERT_RESULT(conn.FetchRow<int64_t>("SELECT count(*) FROM t2")));
  VerifySampledSafeTimes(conn, changes_up_to);
}

// A table is rewritten again right after a rewrite, before the background task of the master
// has added the table that the first one made to the stream. That table is still kept when it is
// dropped, and polled for the time that it was the relation's table.
TEST_P(CDCSDKCdcTableDdlModeTest, TableRewrittenAgainAtOnce) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  stream_id_ = ASSERT_RESULT(CreateSlotOfInternalStream());
  ASSERT_OK(WaitForCdcSafeTimeOnAllTservers(database_oid));
  const auto first_table = ASSERT_RESULT(GetCurrentTestTable(conn, "t1"));

  std::map<HybridTime, int64_t> changes_up_to;
  TestThreadHolder thread_holder;
  StartSafeTimeSampling(&thread_holder, database_oid, &changes_up_to);

  ASSERT_OK(InsertRows(conn, "t1", 1, 10));
  ASSERT_OK(WaitForChanges(conn, 10, first_table.filter));

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_catalog_manager_cdc_bg_task_wait_ms) = 15000 * kTimeMultiplier;
  // For a pass of the background task that is under way.
  SleepFor(2s * kTimeMultiplier);
  ASSERT_OK(conn.Execute("ALTER TABLE t1 ADD COLUMN c INT DEFAULT random()"));
  const auto second_table = ASSERT_RESULT(GetCurrentTestTable(conn, "t1"));
  ASSERT_OK(InsertRows(conn, "t1", 11, 20));
  ASSERT_OK(conn.Execute("ALTER TABLE t1 ALTER COLUMN c TYPE BIGINT"));
  const auto third_table = ASSERT_RESULT(GetCurrentTestTable(conn, "t1"));
  ASSERT_OK(InsertRows(conn, "t1", 21, 30));

  ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  ASSERT_OK(WaitForPolling(first_table, false /* polled */));
  ASSERT_OK(WaitForPolling(second_table, false /* polled */));
  ASSERT_OK(WaitForPolling(third_table, true /* polled */));
  thread_holder.Stop();

  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, first_table.filter, 1, 10)), 10);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, first_table.filter)), 10);
  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, second_table.filter, 1, 20)), 20);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, second_table.filter)), 20);
  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, third_table.filter, 1, 30)), 30);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, third_table.filter)), 30);
  VerifySampledSafeTimes(conn, changes_up_to);
}

// The tablets of a dropped table are kept, hidden, until the CDC table has the changes of the
// table, and are deleted then. They don't wait for the slot, which nothing acks in this test, to
// confirm the drop: see CdcsdkManager::GetTimeDoneWithHiddenTable.
TEST_P(CDCSDKCdcTableDdlModeTest, DroppedTableIsDeletedOnceRead) {
  SetHiddenTabletDeletionTestFlags();
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_NO_FATALS(SetUpTwoTables(conn, "ALL TABLES"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  const auto t1 = ASSERT_RESULT(GetTestTable("t1"));
  const auto t2 = ASSERT_RESULT(GetTestTable("t2"));

  std::map<HybridTime, int64_t> changes_up_to;
  TestThreadHolder thread_holder;
  StartSafeTimeSampling(&thread_holder, database_oid, &changes_up_to);

  ASSERT_OK(InsertRows(conn, "t2", 1, 10));
  ASSERT_OK(WaitForChanges(conn, 10, t2.filter));

  PausePollersOf(t2.tablet_ids);
  ASSERT_OK(InsertRows(conn, "t2", 11, 30));
  const auto before_drop = Now();
  ASSERT_OK(conn.Execute("DROP TABLE t2"));
  ASSERT_OK(InsertRows(conn, "t1", 1, 10));
  ASSERT_OK(WaitForChanges(conn, 10, t1.filter));

  // Its pollers have not read the table to the end.
  ASSERT_NO_FATALS(VerifyTabletsStayRetained(t2.tablet_ids));
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t2.filter)), 10);
  ASSERT_TRUE(ASSERT_RESULT(IsTablePolled(t2.table_id)));
  ASSERT_LT(ASSERT_RESULT(CdcSafeTime(0, database_oid)), before_drop);

  ResumePollers();
  ASSERT_OK(WaitForChanges(conn, 30, t2.filter));
  ASSERT_OK(WaitForPolling(t2, false /* polled */));
  ASSERT_OK(WaitForTabletsDeleted(t2.tablet_ids));

  ASSERT_OK(InsertRows(conn, "t1", 11, 20));
  const auto safe_time = ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  thread_holder.Stop();

  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, t2.filter, 1, 30)), 30);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t2.filter)), 30);
  ASSERT_EQ(
      ASSERT_RESULT(CountChanges(
          conn, Format("$0 AND commit_time <= $1", t1.filter, safe_time.ToUint64()))),
      20);
  VerifySampledSafeTimes(conn, changes_up_to);
}

// A table is rewritten twice while the pollers of its first tablets are behind. The tablets of
// both tables that it had before are kept until the CDC table has their changes: those of the
// second one too, although its pollers have read it to the end, since the CDC safe time waits
// for the first. All of them are deleted once it has moved on.
TEST_P(CDCSDKCdcTableDdlModeTest, RewrittenTablesAreDeletedOnceRead) {
  SetHiddenTabletDeletionTestFlags();
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_NO_FATALS(SetUpTwoTables(conn, "TABLE t1, t2"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  const auto first_table = ASSERT_RESULT(GetCurrentTestTable(conn, "t1"));
  const auto t2 = ASSERT_RESULT(GetTestTable("t2"));

  std::map<HybridTime, int64_t> changes_up_to;
  TestThreadHolder thread_holder;
  StartSafeTimeSampling(&thread_holder, database_oid, &changes_up_to);

  ASSERT_OK(InsertRows(conn, "t1", 1, 10));
  ASSERT_OK(WaitForChanges(conn, 10, first_table.filter));

  PausePollersOf(first_table.tablet_ids);
  ASSERT_OK(InsertRows(conn, "t1", 11, 20));
  const auto before_rewrites = Now();
  ASSERT_OK(conn.Execute("ALTER TABLE t1 ADD COLUMN c INT DEFAULT random()"));
  const auto second_table = ASSERT_RESULT(GetCurrentTestTable(conn, "t1"));
  ASSERT_OK(InsertRows(conn, "t1", 21, 30));
  ASSERT_OK(conn.Execute("ALTER TABLE t1 ALTER COLUMN c TYPE BIGINT"));
  const auto third_table = ASSERT_RESULT(GetCurrentTestTable(conn, "t1"));
  ASSERT_OK(InsertRows(conn, "t1", 31, 40));
  ASSERT_OK(InsertRows(conn, "t2", 1, 10));
  ASSERT_OK(WaitForChanges(conn, 30, second_table.filter));
  ASSERT_OK(WaitForChanges(conn, 40, third_table.filter));
  ASSERT_OK(WaitForChanges(conn, 10, t2.filter));

  auto old_tablets = first_table.tablet_ids;
  old_tablets.insert(
      old_tablets.end(), second_table.tablet_ids.begin(), second_table.tablet_ids.end());
  ASSERT_NO_FATALS(VerifyTabletsStayRetained(old_tablets));
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, first_table.filter)), 10);
  ASSERT_TRUE(ASSERT_RESULT(IsTablePolled(first_table.table_id)));
  ASSERT_TRUE(ASSERT_RESULT(IsTablePolled(second_table.table_id)));
  ASSERT_LT(ASSERT_RESULT(CdcSafeTime(0, database_oid)), before_rewrites);

  ResumePollers();
  ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  ASSERT_OK(WaitForPolling(first_table, false /* polled */));
  ASSERT_OK(WaitForPolling(second_table, false /* polled */));
  ASSERT_OK(WaitForPolling(third_table, true /* polled */));
  ASSERT_OK(WaitForTabletsDeleted(old_tablets));

  // The pollers of the tables that are left are not disturbed by that.
  ASSERT_OK(InsertRows(conn, "t1", 41, 50));
  ASSERT_OK(InsertRows(conn, "t2", 11, 20));
  ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  thread_holder.Stop();

  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, first_table.filter, 1, 20)), 20);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, first_table.filter)), 20);
  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, second_table.filter, 1, 30)), 30);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, second_table.filter)), 30);
  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, third_table.filter, 1, 50)), 50);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, third_table.filter)), 50);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t2.filter)), 20);
  VerifySampledSafeTimes(conn, changes_up_to);
}

// A table is published, written to, and dropped, all before the poller of the sys catalog tablet
// reads the first of that. The master does not have the table polled when it is dropped. Its
// tablets are kept nonetheless: the CDC safe time has not got to the time that they were hidden
// at. When the master gets to see what happened, it finds them, and has them polled for the time
// that the table was published.
TEST_P(CDCSDKCdcTableDdlModeTest, DroppedTableSeenLate) {
  SetHiddenTabletDeletionTestFlags();
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_NO_FATALS(SetUpTwoTables(conn, "TABLE t1"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  const auto t1 = ASSERT_RESULT(GetTestTable("t1"));
  const auto t2 = ASSERT_RESULT(GetTestTable("t2"));

  std::map<HybridTime, int64_t> changes_up_to;
  TestThreadHolder thread_holder;
  StartSafeTimeSampling(&thread_holder, database_oid, &changes_up_to);

  PausePollerOf(master::kSysCatalogTabletId);
  ASSERT_OK(InsertRows(conn, "t2", 1, 10));
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub ADD TABLE t2"));
  ASSERT_OK(InsertRows(conn, "t2", 11, 20));
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub DROP TABLE t2"));
  ASSERT_OK(conn.Execute("DROP TABLE t2"));
  const auto after_drop = Now();
  ASSERT_OK(InsertRows(conn, "t1", 1, 10));

  ASSERT_NO_FATALS(VerifyTabletsStayRetained(t2.tablet_ids));
  ASSERT_FALSE(ASSERT_RESULT(IsTablePolled(t2.table_id)));
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t2.filter)), 0);
  // The rows of t1 committed after the last catalog change that was read, so they wait as well.
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t1.filter)), 0);
  ASSERT_LT(ASSERT_RESULT(CdcSafeTime(0, database_oid)), after_drop);

  ResumePollers();
  ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  ASSERT_OK(WaitForPolling(t2, false /* polled */));
  ASSERT_OK(WaitForTabletsDeleted(t2.tablet_ids));
  thread_holder.Stop();

  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t1.filter)), 10);
  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, t2.filter, 11, 20)), 10);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t2.filter)), 10);
  VerifySampledSafeTimes(conn, changes_up_to);
}

// The same for a table of a publication for all tables that is created, written to and dropped
// before the poller of the sys catalog tablet reads that it was created.
TEST_P(CDCSDKCdcTableDdlModeTest, TableCreatedAndDroppedSeenLate) {
  SetHiddenTabletDeletionTestFlags();
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_NO_FATALS(SetUpTwoTables(conn, "ALL TABLES"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  const auto t1 = ASSERT_RESULT(GetTestTable("t1"));

  std::map<HybridTime, int64_t> changes_up_to;
  TestThreadHolder thread_holder;
  StartSafeTimeSampling(&thread_holder, database_oid, &changes_up_to);

  PausePollerOf(master::kSysCatalogTabletId);
  ASSERT_OK(CreateTestTable(conn, "t3", 1 /* num_tablets */));
  const auto t3 = ASSERT_RESULT(GetTestTable("t3"));
  ASSERT_OK(ChangeRows(conn, "t3", 1));
  const auto rows = ASSERT_RESULT(TableRows(conn, "t3"));
  ASSERT_FALSE(rows.empty());
  ASSERT_OK(conn.Execute("DROP TABLE t3"));
  const auto after_drop = Now();
  ASSERT_OK(InsertRows(conn, "t1", 1, 10));

  ASSERT_NO_FATALS(VerifyTabletsStayRetained(t3.tablet_ids));
  ASSERT_FALSE(ASSERT_RESULT(IsTablePolled(t3.table_id)));
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t3.filter)), 0);
  // The rows of t1 committed after the last catalog change that was read, so they wait as well.
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t1.filter)), 0);
  ASSERT_LT(ASSERT_RESULT(CdcSafeTime(0, database_oid)), after_drop);

  ResumePollers();
  ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  ASSERT_OK(WaitForPolling(t3, false /* polled */));
  ASSERT_OK(WaitForTabletsDeleted(t3.tablet_ids));
  thread_holder.Stop();

  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t1.filter)), 10);
  ASSERT_EQ(ASSERT_RESULT(ReplayChanges(conn, t3.filter)), rows);
  VerifySampledSafeTimes(conn, changes_up_to);
}

// The master restarts after a table is dropped, while the pollers of the table are behind. The
// tablets are still kept, and polled to the end, and deleted after that.
TEST_F(CDCSDKCdcTableScopeTest, DroppedTableAcrossMasterRestart) {
  SetHiddenTabletDeletionTestFlags();
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_NO_FATALS(SetUpTwoTables(conn, "ALL TABLES"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  const auto t1 = ASSERT_RESULT(GetTestTable("t1"));
  const auto t2 = ASSERT_RESULT(GetTestTable("t2"));

  std::map<HybridTime, int64_t> changes_up_to;
  TestThreadHolder thread_holder;
  StartSafeTimeSampling(&thread_holder, database_oid, &changes_up_to);

  ASSERT_OK(InsertRows(conn, "t2", 1, 10));
  ASSERT_OK(WaitForChanges(conn, 10, t2.filter));

  PausePollersOf(t2.tablet_ids);
  ASSERT_OK(InsertRows(conn, "t2", 11, 30));
  ASSERT_OK(conn.Execute("DROP TABLE t2"));
  ASSERT_OK(InsertRows(conn, "t1", 1, 10));
  // The master has seen the drop.
  ASSERT_OK(WaitForChanges(conn, 10, t1.filter));

  ASSERT_OK(test_cluster()->mini_master()->Restart());
  ASSERT_OK(test_cluster()->WaitForAllTabletServers());
  ASSERT_OK(InsertRows(conn, "t1", 11, 20));
  ASSERT_OK(WaitForChanges(conn, 20, t1.filter));
  ASSERT_NO_FATALS(VerifyTabletsStayRetained(t2.tablet_ids));
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t2.filter)), 10);
  ASSERT_OK(WaitForPolling(t2, true /* polled */));

  ResumePollers();
  ASSERT_OK(WaitForChanges(conn, 30, t2.filter));
  ASSERT_OK(WaitForPolling(t2, false /* polled */));
  ASSERT_OK(WaitForTabletsDeleted(t2.tablet_ids));
  ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  thread_holder.Stop();

  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, t2.filter, 1, 30)), 30);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t2.filter)), 30);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t1.filter)), 20);
  VerifySampledSafeTimes(conn, changes_up_to);
}

// A table is created and dropped under a slot of every table, and the master restarts while the
// pollers of the table are behind. The table had not been added to the tables of the internal
// stream: until the CDC bg task does that, the master has it for the stream in memory only. The
// master that takes over knows it from the polled tables, where it has the time it was dropped
// at. Its tablets are kept, polled to the end, and deleted after that.
TEST_F(CDCSDKCdcTableScopeTest, TableCreatedAndDroppedAcrossMasterRestart) {
  SetHiddenTabletDeletionTestFlags();
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_NO_FATALS(SetUpTwoTables(conn, "ALL TABLES"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  const auto t1 = ASSERT_RESULT(GetTestTable("t1"));

  // The CDC bg task never gets to add the new table to the tables of the stream.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdcsdk_skip_processing_dynamic_table_addition) = true;
  ASSERT_OK(CreateTestTable(conn, "t3", 1 /* num_tablets */));
  const auto t3 = ASSERT_RESULT(GetTestTable("t3"));
  ASSERT_OK(WaitForPolling(t3, true /* polled */));
  ASSERT_FALSE(ASSERT_RESULT(InternalStreamTables()).contains(t3.table_id));
  ASSERT_OK(InsertRows(conn, "t3", 1, 10));
  ASSERT_OK(WaitForChanges(conn, 10, t3.filter));

  PausePollersOf(t3.tablet_ids);
  ASSERT_OK(InsertRows(conn, "t3", 11, 30));
  ASSERT_OK(conn.Execute("DROP TABLE t3"));
  ASSERT_OK(InsertRows(conn, "t1", 1, 10));
  // The master has seen the drop.
  ASSERT_OK(WaitForChanges(conn, 10, t1.filter));

  ASSERT_OK(test_cluster()->mini_master()->Restart());
  ASSERT_OK(test_cluster()->WaitForAllTabletServers());
  ASSERT_OK(InsertRows(conn, "t1", 11, 20));
  ASSERT_OK(WaitForChanges(conn, 20, t1.filter));
  ASSERT_NO_FATALS(VerifyTabletsStayRetained(t3.tablet_ids));
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t3.filter)), 10);

  ResumePollers();
  ASSERT_OK(WaitForChanges(conn, 30, t3.filter));
  ASSERT_OK(WaitForPolling(t3, false /* polled */));
  // The master keeps the tablets of a dropped table until the CDC bg task has processed the table.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdcsdk_skip_processing_dynamic_table_addition) = false;
  ASSERT_OK(WaitForTabletsDeleted(t3.tablet_ids));
  ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));

  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, t3.filter, 1, 30)), 30);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t3.filter)), 30);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t1.filter)), 20);
}

// A table that is in the scope of no slot is dropped. It is not in the internal stream, so nothing
// keeps its tablets, wherever the CDC safe time is. A table that entered a scope before it was
// dropped is in the stream by then, and is kept: see DroppedTableSeenLate.
TEST_F(CDCSDKCdcTableScopeTest, DropOfTableThatIsNotPolled) {
  SetHiddenTabletDeletionTestFlags();
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_NO_FATALS(SetUpTwoTables(conn, "TABLE t1"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  const auto t1 = ASSERT_RESULT(GetTestTable("t1"));
  const auto t2 = ASSERT_RESULT(GetTestTable("t2"));

  ASSERT_OK(InsertRows(conn, "t2", 1, 10));
  // Holds the CDC safe time back.
  PausePollersOf(t1.tablet_ids);
  ASSERT_OK(InsertRows(conn, "t1", 1, 10));
  ASSERT_OK(conn.Execute("DROP TABLE t2"));
  const auto after_drop = Now();

  ASSERT_OK(WaitForTabletsDeleted(t2.tablet_ids));
  ASSERT_FALSE(ASSERT_RESULT(IsTablePolled(t2.table_id)));
  ASSERT_LT(ASSERT_RESULT(CdcSafeTime(0, database_oid)), after_drop);

  ResumePollers();
  ASSERT_OK(InsertRows(conn, "t1", 11, 20));
  ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t2.filter)), 0);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t1.filter)), 20);
}

// The tablet of a table is split and the table is dropped, all before the poller of the tablet
// has read its last changes or has been told about the split. The split tablet and its children
// are kept until the children have been polled to the end, and all three are deleted then.
TEST_F(CDCSDKCdcTableScopeTest, DroppedSplitTableIsDeletedOnceRead) {
  SetTabletSplitTestFlags();
  SetHiddenTabletDeletionTestFlags();
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_NO_FATALS(SetUpTwoTables(conn, "ALL TABLES"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  const auto t1 = ASSERT_RESULT(GetTestTable("t1"));
  const auto t2 = ASSERT_RESULT(GetTestTable("t2"));
  ASSERT_EQ(t2.tablet_ids.size(), 1);
  const auto parent = t2.tablet_ids[0];

  std::map<HybridTime, int64_t> changes_up_to;
  TestThreadHolder thread_holder;
  StartSafeTimeSampling(&thread_holder, database_oid, &changes_up_to);

  ASSERT_OK(InsertRows(conn, "t2", 1, 30));
  ASSERT_OK(WaitForChanges(conn, 30, t2.filter));

  PausePollerOf(parent);
  ASSERT_OK(InsertRows(conn, "t2", 31, 45));
  SplitTablet("t2", parent, 2);
  auto old_tablets = ASSERT_RESULT(TabletIds("t2"));
  ASSERT_EQ(old_tablets.size(), 2);
  old_tablets.push_back(parent);
  ASSERT_OK(InsertRows(conn, "t2", 46, 60));
  ASSERT_OK(conn.Execute("DROP TABLE t2"));
  ASSERT_OK(InsertRows(conn, "t1", 1, 10));
  ASSERT_OK(WaitForChanges(conn, 10, t1.filter));

  ASSERT_NO_FATALS(VerifyTabletsStayRetained(old_tablets));
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t2.filter)), 30);

  ResumePollers();
  ASSERT_OK(WaitForChanges(conn, 60, t2.filter));
  ASSERT_OK(WaitForTabletsDeleted(old_tablets));
  ASSERT_FALSE(ASSERT_RESULT(IsTablePolled(t2.table_id)));
  ASSERT_OK(InsertRows(conn, "t1", 11, 20));
  ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  thread_holder.Stop();

  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, t2.filter, 1, 60)), 60);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t2.filter)), 60);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t1.filter)), 20);
  VerifySampledSafeTimes(conn, changes_up_to);
}

// A table of a tablegroup is dropped while the poller of the tablet that it shares with the other
// tables of the group is behind. The table is kept, hidden, in the tablet until the CDC table has
// its changes, and is removed from the tablet then. The tablet stays polled for the tables that
// are left.
//
// A tablegroup, since a slot cannot be created in a colocated database: the CDC table is hash
// partitioned, which a table of a colocated database cannot be.
TEST_F(CDCSDKCdcTableScopeTest, DroppedColocatedTableIsDeletedOnceRead) {
  SetHiddenTabletDeletionTestFlags();
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(conn.Execute("CREATE TABLEGROUP tg"));
  // The table that is dropped below comes first. The master takes the tablet up for the first of
  // its polled tables, and must not let go of it when that one leaves.
  for (const auto* table_name : {"t2", "t1"}) {
    ASSERT_OK(conn.ExecuteFormat(
        "CREATE TABLE $0 (id INT PRIMARY KEY, v TEXT) TABLEGROUP tg", table_name));
    ASSERT_OK(conn.ExecuteFormat("ALTER TABLE $0 REPLICA IDENTITY FULL", table_name));
  }
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR ALL TABLES"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  stream_id_ = ASSERT_RESULT(CreateSlotOfInternalStream());
  ASSERT_OK(WaitForCdcSafeTimeOnAllTservers(database_oid));
  const auto t1 = ASSERT_RESULT(GetTestTable("t1"));
  const auto t2 = ASSERT_RESULT(GetTestTable("t2"));
  ASSERT_EQ(t1.tablet_ids, t2.tablet_ids);
  ASSERT_EQ(t1.tablet_ids.size(), 1);
  ASSERT_LT(t2.table_id, t1.table_id);
  auto& catalog_manager = test_cluster()->mini_master()->catalog_manager_impl();
  const auto is_deleted = [&catalog_manager](const TableId& table_id) {
    auto table = catalog_manager.GetTableInfo(table_id);
    return !table || table->is_deleted();
  };

  std::map<HybridTime, int64_t> changes_up_to;
  TestThreadHolder thread_holder;
  StartSafeTimeSampling(&thread_holder, database_oid, &changes_up_to);

  ASSERT_OK(InsertRows(conn, "t1", 1, 10));
  ASSERT_OK(InsertRows(conn, "t2", 1, 10));
  ASSERT_OK(WaitForChanges(conn, 10, t1.filter));
  ASSERT_OK(WaitForChanges(conn, 10, t2.filter));

  PausePollersOf(t2.tablet_ids);
  ASSERT_OK(InsertRows(conn, "t2", 11, 30));
  ASSERT_OK(conn.Execute("DROP TABLE t2"));
  // For the master to get to see the drop, and for several passes of the task that lets go of
  // the hidden tables that no stream needs.
  SleepFor(8s * kTimeMultiplier);
  ASSERT_FALSE(is_deleted(t2.table_id));
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t2.filter)), 10);

  ResumePollers();
  ASSERT_OK(WaitForChanges(conn, 30, t2.filter));
  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> { return !VERIFY_RESULT(IsTablePolled(t2.table_id)); }, kTimeout,
      "Wait for the dropped table to be no longer polled"));
  ASSERT_OK(LoggedWaitFor(
      [&] { return is_deleted(t2.table_id); }, kTimeout, "Wait for the dropped table to go"));

  ASSERT_OK(InsertRows(conn, "t1", 11, 20));
  ASSERT_OK(WaitForChanges(conn, 20, t1.filter));
  ASSERT_OK(WaitForPollers(t1.tablet_ids, true /* polled */));
  ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  thread_holder.Stop();

  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, t2.filter, 1, 30)), 30);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t2.filter)), 30);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t1.filter)), 20);
  VerifySampledSafeTimes(conn, changes_up_to);
}

// The history that the tablets of a polled table keep for before images follows the positions of
// their pollers in cdc_state, not the restart time of the slot, which nothing acks in this test.
// A table that is in the scope of no slot has no row in cdc_state and keeps no history, and the
// sys catalog keeps it from the restart time.
TEST_F(CDCSDKCdcTableScopeTest, HistoryRetentionFollowsPollers) {
  SetHistoryRetentionTestFlags();
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdc_state_checkpoint_update_interval_ms) = 0;
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_NO_FATALS(SetUpTwoTables(conn, "TABLE t1"));
  const auto t1 = ASSERT_RESULT(GetTestTable("t1"));
  const auto t2 = ASSERT_RESULT(GetTestTable("t2"));
  const auto restart_time =
      ASSERT_RESULT(ReadSlotEntryFromStateTable(slot_id_))->record_id_commit_time;
  ASSERT_TRUE(restart_time.is_valid());
  // What ReadFromCdcStateTable returns for a tablet without a row.
  ASSERT_EQ(ASSERT_RESULT(ReadFromCdcStateTable(stream_id_, t2.tablet_ids[0])).op_id, OpId::Max());

  ASSERT_OK(ChangeRows(conn, "t1", 1));
  ASSERT_OK(ChangeRows(conn, "t2", 1));
  const auto after_changes = Now();
  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> {
        return std::ranges::all_of(
            VERIFY_RESULT(HistoryBarriers(t1.tablet_ids[0])),
            [&](const auto& barrier) { return barrier.is_valid() && barrier > after_changes; });
      },
      kTimeout, "Wait for the history barrier of the polled tablet to pass the changes"));

  // Never ahead of the row, which only moves forward.
  const auto barriers = ASSERT_RESULT(HistoryBarriers(t1.tablet_ids[0]));
  const auto t1_row = ASSERT_RESULT(ReadFromCdcStateTable(stream_id_, t1.tablet_ids[0]));
  for (const auto& barrier : barriers) {
    ASSERT_LE(barrier, t1_row.cdc_sdk_safe_time);
  }

  ASSERT_EQ(
      ASSERT_RESULT(ReadSlotEntryFromStateTable(slot_id_))->record_id_commit_time, restart_time);
  ASSERT_EQ(ASSERT_RESULT(ReadFromCdcStateTable(stream_id_, t2.tablet_ids[0])).op_id, OpId::Max());
  for (const auto& barrier : ASSERT_RESULT(HistoryBarriers(t2.tablet_ids[0]))) {
    ASSERT_FALSE(barrier.is_valid());
  }
  const auto sys_catalog_barrier =
      test_cluster()->mini_master()->tablet_peer()->get_cdc_sdk_safe_time();
  ASSERT_TRUE(sys_catalog_barrier.is_valid());
  ASSERT_LE(sys_catalog_barrier, restart_time);
}

// The leader of a tablet moves while the position of the tablet in cdc_state is far behind its
// poller, and so behind the CDC safe time. The poller on the new leader reads the changes after
// that position again, and has to find their before images: the tablet keeps its history from
// that position on, not from the CDC safe time, whatever is compacted.
TEST_F(CDCSDKCdcTableScopeTest, BeforeImagesAfterLeaderChangeAndCompaction) {
  SetHistoryRetentionTestFlags();
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1", 1 /* num_tablets */));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  stream_id_ = ASSERT_RESULT(CreateSlotOfInternalStream());
  ASSERT_OK(WaitForCdcSafeTimeOnAllTservers(database_oid));

  auto table = ASSERT_RESULT(GetTable(&test_cluster_, test_namespace_name, "t1"));
  google::protobuf::RepeatedPtrField<master::TabletLocationsPB> tablets;
  ASSERT_OK(test_client()->GetTablets(table, 0, &tablets, nullptr));
  ASSERT_EQ(tablets.size(), 1);
  const auto tablet_id = tablets[0].tablet_id();

  ASSERT_OK(InsertRows(conn, "t1", 1, 10));
  ASSERT_OK(WaitForChanges(conn, 10));

  // From here on the position of the tablet in cdc_state stays where it is.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdc_state_checkpoint_update_interval_ms) = 3600 * 1000;
  // For a GetChanges that was already under way.
  SleepFor(2s * kTimeMultiplier);
  const auto row = ASSERT_RESULT(ReadFromCdcStateTable(stream_id_, tablet_id));
  ASSERT_TRUE(row.cdc_sdk_safe_time.is_valid());

  ASSERT_OK(conn.Execute("UPDATE t1 SET v = 'b'"));
  ASSERT_OK(conn.Execute("UPDATE t1 SET v = 'c' WHERE id <= 5"));
  ASSERT_OK(conn.Execute("DELETE FROM t1 WHERE id > 8"));
  const auto expected_changes = "D, b, -, 2; I, -, a, 10; U, a, b, 10; U, b, c, 5";
  ASSERT_OK(WaitForChanges(conn, 27));
  ASSERT_EQ(ASSERT_RESULT(ChangesByValues(conn)), expected_changes);
  const auto safe_time = ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  ASSERT_EQ(ASSERT_RESULT(ReadFromCdcStateTable(stream_id_, tablet_id)).op_id, row.op_id);
  ASSERT_LT(row.cdc_sdk_safe_time, safe_time);

  // Every replica keeps its history from that position on, and what is older goes.
  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> {
        return std::ranges::all_of(
            VERIFY_RESULT(HistoryBarriers(tablet_id)),
            [&](const auto& barrier) { return barrier == row.cdc_sdk_safe_time; });
      },
      kTimeout, "Wait for the history barrier to be at the position in cdc_state"));
  ASSERT_OK(test_cluster()->CompactTablets());

  // What the poller wrote for the changes after the position is removed, so that what is found
  // in the end is what the next poller writes.
  ASSERT_OK(conn.ExecuteFormat("DELETE FROM $0 WHERE op <> 'I'", master::kPgYbCdcChangesTableName));
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn)), 10);

  size_t leader_index = 0;
  size_t follower_index = 0;
  GetTabletLeaderAndAnyFollowerIndex(tablets, &leader_index, &follower_index);
  StartYbAdminClient();
  ASSERT_OK(StepDownLeader(follower_index, tablet_id));

  ASSERT_OK(WaitForChanges(conn, 27));
  ASSERT_EQ(ASSERT_RESULT(ChangesByValues(conn)), expected_changes);

  // The new poller goes on from there.
  ASSERT_OK(conn.Execute("UPDATE t1 SET v = 'd' WHERE id = 1"));
  ASSERT_OK(WaitForChanges(conn, 28));
  ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  ASSERT_EQ(
      ASSERT_RESULT(ChangesByValues(conn)),
      "D, b, -, 2; I, -, a, 10; U, a, b, 10; U, b, c, 5; U, c, d, 1");
}

// A tablet is polled on, and compacted, between the time that its split is registered and the
// time that it is applied. The rows of its children in cdc_state are copies of its row from when
// the split was registered, and the children got its history as it was when the split was
// applied: without what the changes in between need for their before images. The pollers of the
// children must not start from the children's own rows: they would read those changes again, and
// write them without their before images.
//
// With restart_master, the master restarts before it has handed the tablet over to its children,
// and no longer knows where the poller of the tablet stopped. The pollers of the children then
// start from the row of the split tablet.
void CDCSDKCdcTableScopeTest::TestBeforeImagesOfSplitTablet(bool restart_master) {
  SetTabletSplitTestFlags();
  SetHistoryRetentionTestFlags();
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_enable_sync_points) = true;
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1", 1 /* num_tablets */));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  stream_id_ = ASSERT_RESULT(CreateSlotOfInternalStream());
  ASSERT_OK(WaitForCdcSafeTimeOnAllTservers(database_oid));
  const auto parent = ASSERT_RESULT(TabletIds("t1"))[0];

  ASSERT_OK(InsertRows(conn, "t1", 1, 20));
  ASSERT_OK(WaitForChanges(conn, 20));

  // The split stops right after the master has given the children their rows in cdc_state.
  std::atomic<bool> split_registered{false};
  std::atomic<bool> continue_split{false};
  SyncPointScope sync_point;
  sync_point->SetCallBack("Tabletsplit::AddedChildrenTabletStateTableEntries", [&](void*) {
    split_registered = true;
    while (!continue_split) {
      SleepFor(10ms);
    }
  });
  sync_point->EnableProcessing();
  TestThreadHolder split_thread;
  // Before the thread is joined, also when the test fails halfway.
  auto continue_split_at_exit = ScopeExit([&continue_split] { continue_split = true; });
  split_thread.AddThreadFunctor([this, &parent] { SplitTablet("t1", parent, 2); });
  ASSERT_OK(LoggedWaitFor(
      [&] { return split_registered.load(); }, kTimeout, "Wait for the split to be registered"));

  std::vector<TabletId> children;
  {
    auto parent_info = ASSERT_RESULT(
        test_cluster()->mini_master()->catalog_manager_impl().GetTabletInfo(parent));
    const auto& split_tablet_ids = parent_info->LockForRead()->pb.split_tablet_ids();
    children.assign(split_tablet_ids.begin(), split_tablet_ids.end());
  }
  ASSERT_EQ(children.size(), 2);
  const auto child_row = ASSERT_RESULT(ReadFromCdcStateTable(stream_id_, children[0]));
  ASSERT_NE(child_row.op_id, OpId::Max());

  // The tablet is polled on, and its row and its history barrier follow.
  ASSERT_OK(conn.Execute("UPDATE t1 SET v = 'b'"));
  ASSERT_OK(WaitForChanges(conn, 40));
  const auto after_updates = Now();
  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> {
        return std::ranges::all_of(
            VERIFY_RESULT(HistoryBarriers(parent)),
            [&](const auto& barrier) { return barrier.is_valid() && barrier > after_updates; });
      },
      kTimeout, "Wait for the history barrier of the tablet to pass the updates"));
  ASSERT_GT(
      ASSERT_RESULT(ReadFromCdcStateTable(stream_id_, parent)).op_id, child_row.op_id);
  // What the rows held before the updates goes.
  ASSERT_OK(test_cluster()->CompactTablets());

  if (restart_master) {
    // This master does not get to hand over to the children.
    PausePollerOf(parent);
  }
  continue_split = true;
  split_thread.JoinAll();
  ASSERT_EQ(ASSERT_RESULT(TabletIds("t1")).size(), 2);
  ASSERT_OK(conn.Execute("UPDATE t1 SET v = 'c' WHERE id <= 10"));
  if (restart_master) {
    ASSERT_EQ(ASSERT_RESULT(CountChanges(conn)), 40);
    ASSERT_OK(WaitForPollers(children, false /* polled */));
    ASSERT_OK(test_cluster()->mini_master()->Restart());
    ASSERT_OK(test_cluster()->WaitForAllTabletServers());
  }

  ASSERT_OK(WaitForPollersOfCurrentTablets("t1"));
  ASSERT_OK(WaitForChanges(conn, 50));
  ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  // Not read again by the children, whose own rows are from before the first updates.
  SleepFor(3s * kTimeMultiplier);
  ASSERT_EQ(ASSERT_RESULT(ChangesByValues(conn)), "I, -, a, 20; U, a, b, 20; U, b, c, 10");
}

TEST_F(CDCSDKCdcTableScopeTest, YB_DEBUG_ONLY_TEST(BeforeImagesOfSplitTablet)) {
  ASSERT_NO_FATALS(TestBeforeImagesOfSplitTablet(false /* restart_master */));
}

TEST_F(CDCSDKCdcTableScopeTest, YB_DEBUG_ONLY_TEST(BeforeImagesOfSplitTabletAcrossMasterRestart)) {
  ASSERT_NO_FATALS(TestBeforeImagesOfSplitTablet(true /* restart_master */));
}

// Tservers are stopped and started again in turn while rows are inserted. The tablets that a
// stopped tserver led get leaders on the others, whose pollers start from the tablets' rows in
// cdc_state and write again what was written since those rows were. No change is left out, and
// none shows up below a CDC safe time that a tserver has handed out.
TEST_F(CDCSDKCdcTableScopeTest, TserverRestartsUnderLoad) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  ASSERT_RESULT(CreateSlot());
  ASSERT_OK(WaitForCdcSafeTimeOnAllTservers(database_oid));

  std::map<HybridTime, int64_t> changes_up_to;
  TestThreadHolder sampling_thread;
  StartSafeTimeSampling(
      &sampling_thread, database_oid, &changes_up_to, true /* servers_restart */);
  TestThreadHolder insert_threads;
  StartInserts(&insert_threads, "t1");

  constexpr int kNumRounds = 3;
  for (int round = 0; round < kNumRounds; ++round) {
    for (const auto tserver_index : RestartableTservers()) {
      SleepFor(3s * kTimeMultiplier);
      StopTserver(tserver_index);
      // In one round for longer than a row in cdc_state goes without being written.
      SleepFor((round == 1 ? 20s : 1s) * kTimeMultiplier);
      ASSERT_OK(StartTserver(tserver_index));
    }
  }
  SleepFor(3s * kTimeMultiplier);
  insert_threads.Stop();
  sampling_thread.Stop();

  // The tserver that runs postgres, right after changes that its pollers have not written to
  // cdc_state yet.
  constexpr int kFirstLateId = 10000001;
  ASSERT_OK(InsertRows(conn, "t1", kFirstLateId, kFirstLateId + 49));
  StopTserver(test_cluster_.pg_ts_idx_);
  ASSERT_OK(StartTserver(test_cluster_.pg_ts_idx_));
  conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(InsertRows(conn, "t1", kFirstLateId + 50, kFirstLateId + 99));

  VerifyInsertsAndSampledSafeTimes(conn, database_oid, "t1", changes_up_to);
}

// A tserver is down for longer than the master takes to give up on it, and a table is added to
// the publication meanwhile. Where it was the tserver that polls the sys catalog tablet, nobody
// reads that change until the master names another one. The CDC safe time waits, and the changes
// of the table from the time it was added are all polled.
TEST_F(CDCSDKCdcTableScopeTest, PublicationAddTableWhileTserverIsDown) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tserver_unresponsive_timeout_ms) = 5000 * kTimeMultiplier;
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(CreateTestTable(conn, "t2"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  stream_id_ = ASSERT_RESULT(CreateSlotOfInternalStream());
  ASSERT_OK(WaitForCdcSafeTimeOnAllTservers(database_oid));
  const auto t1 = ASSERT_RESULT(GetTestTable("t1"));
  const auto t2 = ASSERT_RESULT(GetTestTable("t2"));

  // The one that polls the sys catalog tablet, unless that is the one that runs postgres.
  const auto sys_catalog_poller = ASSERT_RESULT(test_cluster()
                                                    ->mini_master()
                                                    ->catalog_manager_impl()
                                                    .GetCdcsdkManagerImpl()
                                                    .GetCdcTableRegistry())
                                      .sys_catalog_poller_ts_uuid();
  auto tserver_index = RestartableTservers().front();
  bool polls_sys_catalog = false;
  for (const auto index : RestartableTservers()) {
    if (test_cluster()->mini_tablet_server(index)->server()->permanent_uuid() ==
        sys_catalog_poller) {
      tserver_index = index;
      polls_sys_catalog = true;
    }
  }
  LOG(INFO) << "Tserver " << tserver_index << " is stopped. It "
            << (polls_sys_catalog ? "polls" : "does not poll") << " the sys catalog tablet";

  std::map<HybridTime, int64_t> changes_up_to;
  TestThreadHolder sampling_thread;
  StartSafeTimeSampling(
      &sampling_thread, database_oid, &changes_up_to, true /* servers_restart */);
  TestThreadHolder insert_threads;
  StartInserts(&insert_threads, "t1");
  StartInserts(&insert_threads, "t2");
  SleepFor(2s * kTimeMultiplier);

  StopTserver(tserver_index);
  SleepFor(1s * kTimeMultiplier);
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub ADD TABLE t2"));
  const auto first_id = ASSERT_RESULT(conn.FetchRow<int32_t>("SELECT max(id) FROM t2")) + 1;
  // With the tserver still down.
  ASSERT_OK(WaitForPolling(t2, true /* polled */));
  SleepFor(5s * kTimeMultiplier);
  ASSERT_OK(StartTserver(tserver_index));
  SleepFor(5s * kTimeMultiplier);
  insert_threads.Stop();

  const auto safe_time = ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  sampling_thread.Stop();
  ASSERT_NO_FATALS(VerifyInsertsFrom(conn, "t2", t2.filter, first_id));
  ASSERT_EQ(
      ASSERT_RESULT(CountChanges(
          conn, Format("$0 AND commit_time <= $1", t1.filter, safe_time.ToUint64()))),
      ASSERT_RESULT(conn.FetchRow<int64_t>("SELECT count(*) FROM t1")));
  VerifySampledSafeTimes(conn, changes_up_to);
}

// The tserver that polls the sys catalog tablet is blacklisted, and then the one that takes over is
// leader blacklisted. Each time, the poller moves to a tserver on neither list. The changes made
// after each move, a table added to the publication among them, still arrive in the CDC table,
// and the CDC safe time moves past them.
TEST_F(CDCSDKCdcTableScopeTest, SysCatalogPollerLeavesBlacklistedTserver) {
  ASSERT_OK(SetUpCluster());
  ASSERT_NO_FATALS(StartYbAdminClient());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  ASSERT_RESULT(CreateSlot());

  int id = 0;
  auto insert_and_check = [&] { return AddPublishedTableAndCheck(conn, ++id); };
  ASSERT_OK(insert_and_check());

  std::set<std::string> blacklisted;
  for (const bool leader_blacklist : {false, true}) {
    const auto poller_uuid = ASSERT_RESULT(SysCatalogPollerUuid());
    ASSERT_FALSE(blacklisted.contains(poller_uuid));
    const auto poller_index = ASSERT_RESULT(TserverIndex(poller_uuid));
    ASSERT_OK(LoggedWaitFor(
        [&] { return SysCatalogPollingTservers() == std::vector<size_t>{poller_index}; },
        kTimeout, "Wait for the sys catalog poller to run on the tserver the master names"));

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
    const auto new_poller_index = ASSERT_RESULT(TserverIndex(new_poller_uuid));
    ASSERT_OK(LoggedWaitFor(
        [&] { return SysCatalogPollingTservers() == std::vector<size_t>{new_poller_index}; },
        kTimeout, "Wait for the sys catalog poller to move"));
    ASSERT_OK(insert_and_check());
  }
}

// The tserver that polls the sys catalog tablet stops. The master moves that poller once the
// tserver has gone without heartbeats for cdc_table_sys_catalog_poller_heartbeat_timeout_ms, long
// before it takes the tserver for unresponsive. The changes made after still arrive in the CDC
// table, and the CDC safe time moves past them.
TEST_F(CDCSDKCdcTableScopeTest, SysCatalogPollerLeavesTserverWithoutHeartbeats) {
  // Only the heartbeats can move the poller within the test.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tserver_unresponsive_timeout_ms) = 600 * 1000;
  ASSERT_OK(SetUpCluster());
  ASSERT_NO_FATALS(StartYbAdminClient());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  ASSERT_RESULT(CreateSlot());

  // The test stops the tserver that polls the sys catalog tablet, which must not be the one that
  // runs postgres.
  const auto poller_uuid = ASSERT_RESULT(MoveSysCatalogPollerOffPgTserver());
  const auto poller_index = ASSERT_RESULT(TserverIndex(poller_uuid));

  int id = 0;
  auto insert_and_check = [&] { return AddPublishedTableAndCheck(conn, ++id); };
  ASSERT_OK(insert_and_check());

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

  const auto new_poller_index = ASSERT_RESULT(TserverIndex(new_poller_uuid));
  ASSERT_OK(LoggedWaitFor(
      [&] { return SysCatalogPollingTservers() == std::vector<size_t>{new_poller_index}; },
      kTimeout, "Wait for the sys catalog poller to move"));
  ASSERT_OK(insert_and_check());

  // Back, the tserver does not take the poller back.
  ASSERT_OK(StartTserver(poller_index));
  ASSERT_OK(insert_and_check());
  ASSERT_EQ(ASSERT_RESULT(SysCatalogPollerUuid()), new_poller_uuid);
}

// The heartbeats of the tserver that polls the sys catalog tablet fail while it keeps running.
// The master names another poller, and until its heartbeats get through again, the tserver does
// not know and keeps its own: two tservers poll the sys catalog tablet on the same stream. A table
// is added to the publication meanwhile. The CDC safe time never goes back, no change shows up
// below one that was handed out, and every change is in the CDC table once.
TEST_F(CDCSDKCdcTableScopeTest, OverlappingSysCatalogPollers) {
  // Only the heartbeats can move the poller within the test.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tserver_unresponsive_timeout_ms) = 600 * 1000;
  ASSERT_OK(SetUpCluster());
  ASSERT_NO_FATALS(StartYbAdminClient());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  ASSERT_RESULT(CreateSlot());
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  ASSERT_OK(WaitForCdcSafeTimeOnAllTservers(database_oid));

  // The heartbeats that fail must not be those of the tserver that runs postgres, whose catalog
  // lease they keep.
  const auto poller_uuid = ASSERT_RESULT(MoveSysCatalogPollerOffPgTserver());
  const auto old_poller_index = ASSERT_RESULT(TserverIndex(poller_uuid));

  const auto t1_filter = ASSERT_RESULT(TableFilter("t1"));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (1, 'a')"));
  ASSERT_OK(WaitForChanges(conn, 1, t1_filter));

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

  // Every change is in the CDC table once.
  const auto t2_filter = ASSERT_RESULT(TableFilter("t2"));
  ASSERT_OK(WaitForChanges(conn, 3, t1_filter));
  ASSERT_OK(WaitForChanges(conn, 2, t2_filter));
  SleepFor(3s * kTimeMultiplier);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t1_filter)), 3);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t2_filter)), 2);

  ASSERT_RESULT(WaitForCdcSafeTime(test_cluster_.pg_ts_idx_, database_oid, Now()));
  sampling_thread.Stop();
  VerifySampledSafeTimes(conn, changes_up_to);
}

// A poller of the sys catalog tablet that is behind, such as one that the master has replaced and
// that has not heard of it yet, asks for an older checkpoint and safe time to be written than the
// ones in cdc_state. The row keeps its checkpoint, safe time and last replication time, and only
// its active time moves. OverlappingSysCatalogPollers runs two real pollers, but which of them
// writes last is up to timing; this sends the stale write itself.
TEST_F(CDCSDKCdcTableScopeTest, SysCatalogCheckpointDoesNotGoBack) {
  // The checkpoint follows the poller rather than the restart time of the slot, which nothing acks
  // here, and is written on each poll, not only on the first.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdc_table_poller_retain_sys_catalog_at_slot_restart) =
      false;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdc_state_checkpoint_update_interval_ms) = 0;
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  stream_id_ = ASSERT_RESULT(CreateSlotOfInternalStream());

  auto cdc_state_table = MakeCDCStateTable(test_client());
  const auto read_row = [&]() -> Result<cdc::CDCStateTableEntry> {
    auto entry = VERIFY_RESULT(cdc_state_table.TryFetchEntry(
        {master::kSysCatalogTabletId, stream_id_},
        cdc::CDCStateTableEntrySelector()
            .IncludeCheckpoint()
            .IncludeCDCSDKSafeTime()
            .IncludeActiveTime()
            .IncludeLastReplicationTime()));
    SCHECK(
        entry && entry->checkpoint && entry->cdc_sdk_safe_time && entry->active_time &&
            entry->last_replication_time,
        NotFound, "No sys catalog row in cdc_state");
    return std::move(*entry);
  };
  const auto stale = ASSERT_RESULT(read_row());
  const auto stale_checkpoint = *stale.checkpoint;

  // Changes to the catalog move the poller, and the row with it.
  for (const auto& table_name : {"t2", "t3"}) {
    ASSERT_OK(CreateTestTable(conn, table_name));
  }
  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> { return *VERIFY_RESULT(read_row()).checkpoint > stale_checkpoint; },
      kTimeout, "Wait for the sys catalog checkpoint to move"));
  // Nothing but the call below writes the row from here on.
  PausePollerOf(master::kSysCatalogTabletId);
  const auto row = ASSERT_RESULT(read_row());
  ASSERT_GT(*row.checkpoint, stale_checkpoint);
  ASSERT_GT(*row.cdc_sdk_safe_time, *stale.cdc_sdk_safe_time);

  // What a poller sends, see CdcTablePoller::PrepareGetChangesRequest.
  cdc::GetChangesRequestPB req;
  req.set_stream_id(stream_id_.ToString());
  req.set_tablet_id(master::kSysCatalogTabletId);
  req.set_cdcsdk_request_source(cdc::CDCSDKRequestSource::WALSENDER);
  auto* from = req.mutable_from_cdc_sdk_checkpoint();
  from->set_term(row.checkpoint->term);
  from->set_index(row.checkpoint->index);
  from->set_key("");
  from->set_write_id(0);
  req.set_safe_hybrid_time(*row.cdc_sdk_safe_time);
  auto* explicit_checkpoint = req.mutable_explicit_cdc_sdk_checkpoint();
  explicit_checkpoint->set_term(stale_checkpoint.term);
  explicit_checkpoint->set_index(stale_checkpoint.index);
  explicit_checkpoint->set_snapshot_time(*stale.cdc_sdk_safe_time);
  req.set_force_update_cdc_state_checkpoint(true);
  req.mutable_cdc_table_options();
  cdc::GetChangesResponsePB resp;
  rpc::RpcController controller;
  controller.set_timeout(kTimeout);
  cdc::CDCServiceProxy master_cdc_proxy(
      &test_client()->proxy_cache(), test_cluster()->mini_master()->bound_rpc_addr());
  ASSERT_OK(master_cdc_proxy.GetChanges(req, &resp, &controller));
  ASSERT_FALSE(resp.has_error()) << resp.error().ShortDebugString();

  const auto after = ASSERT_RESULT(read_row());
  ResumePollers();
  ASSERT_EQ(*after.checkpoint, *row.checkpoint);
  ASSERT_EQ(*after.cdc_sdk_safe_time, *row.cdc_sdk_safe_time);
  ASSERT_EQ(*after.last_replication_time, *row.last_replication_time);
  ASSERT_GT(*after.active_time, *row.active_time);
}

// A read replica tserver does not poll the sys catalog tablet, though its uuid sorts first.
TEST_F(CDCSDKCdcTableScopeTest, SysCatalogPollerNotOnReadReplica) {
  ASSERT_OK(SetUpCluster());
  constexpr auto kReadReplicaUuid = "00000000000000000000000000000001";
  {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_instance_uuid_override) = kReadReplicaUuid;
    auto reset_uuid = ScopeExit(
        [] { ANNOTATE_UNPROTECTED_WRITE(FLAGS_instance_uuid_override) = ""; });
    auto options = ASSERT_RESULT(tserver::TabletServerOptions::CreateTabletServerOptions());
    options.placement_uuid = "read_replica";
    ASSERT_OK(test_cluster()->AddTabletServer(options));
  }
  const auto read_replica_index = ASSERT_RESULT(TserverIndex(kReadReplicaUuid));

  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  stream_id_ = ASSERT_RESULT(CreateSlotOfInternalStream());

  const auto poller_uuid = ASSERT_RESULT(SysCatalogPollerUuid());
  ASSERT_NE(poller_uuid, kReadReplicaUuid);
  const auto poller_index = ASSERT_RESULT(TserverIndex(poller_uuid));
  ASSERT_OK(LoggedWaitFor(
      [&] { return SysCatalogPollingTservers() == std::vector<size_t>{poller_index}; },
      kTimeout, "Wait for the sys catalog poller to run on the tserver the master names"));
  ASSERT_NE(poller_index, read_replica_index);

  ASSERT_OK(conn.Execute("INSERT INTO t1 SELECT i, 'a' FROM generate_series(1, 10) i"));
  const auto inserted_by = Now();
  ASSERT_OK(WaitForChanges(conn, 10, ASSERT_RESULT(TableFilter("t1"))));
  ASSERT_RESULT(WaitForCdcSafeTime(test_cluster_.pg_ts_idx_, database_oid, inserted_by));
}

// The master and the tservers are stopped and started again in turn while rows are inserted, the
// master also while a tserver is down, and for some time. A table is added to the publication in
// between.
TEST_F(CDCSDKCdcTableScopeTest, MasterAndTserverRestartsUnderLoad) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(CreateTestTable(conn, "t2"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  stream_id_ = ASSERT_RESULT(CreateSlotOfInternalStream());
  ASSERT_OK(WaitForCdcSafeTimeOnAllTservers(database_oid));
  const auto t1 = ASSERT_RESULT(GetTestTable("t1"));
  const auto t2 = ASSERT_RESULT(GetTestTable("t2"));

  std::map<HybridTime, int64_t> changes_up_to;
  TestThreadHolder sampling_thread;
  StartSafeTimeSampling(
      &sampling_thread, database_oid, &changes_up_to, true /* servers_restart */);
  TestThreadHolder insert_threads;
  StartInserts(&insert_threads, "t1");
  StartInserts(&insert_threads, "t2");

  const auto tservers = RestartableTservers();
  int first_id = 0;
  constexpr int kNumRounds = 2;
  for (int round = 0; round < kNumRounds; ++round) {
    SleepFor(3s * kTimeMultiplier);
    ASSERT_OK(StopAndStartMaster(0s));
    ASSERT_OK(test_cluster()->WaitForAllTabletServers());

    SleepFor(3s * kTimeMultiplier);
    StopTserver(tservers[0]);
    SleepFor(1s * kTimeMultiplier);
    ASSERT_OK(StartTserver(tservers[0]));

    SleepFor(3s * kTimeMultiplier);
    StopTserver(tservers[1]);
    ASSERT_OK(StopAndStartMaster(10s * kTimeMultiplier));
    ASSERT_OK(StartTserver(tservers[1]));

    if (round == 0) {
      ASSERT_OK(conn.Execute("ALTER PUBLICATION pub ADD TABLE t2"));
      first_id = ASSERT_RESULT(conn.FetchRow<int32_t>("SELECT max(id) FROM t2")) + 1;
    }
  }
  SleepFor(3s * kTimeMultiplier);
  insert_threads.Stop();

  const auto safe_time = ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  sampling_thread.Stop();
  ASSERT_NO_FATALS(VerifyInsertsFrom(conn, "t2", t2.filter, first_id));
  ASSERT_EQ(
      ASSERT_RESULT(CountChanges(
          conn, Format("$0 AND commit_time <= $1", t1.filter, safe_time.ToUint64()))),
      ASSERT_RESULT(conn.FetchRow<int64_t>("SELECT count(*) FROM t1")));
  VerifySampledSafeTimes(conn, changes_up_to);
}

// The tserver whose poller has yet to find out that its tablet was split goes down before the
// poller does. The poller on the tablet's next leader starts from the tablet's row in cdc_state,
// is the one to report the split, and the children read what neither poller had.
TEST_F(CDCSDKCdcTableScopeTest, TabletSplitThenTserverRestart) {
  // Where the stopped tserver is the one that polls the sys catalog tablet, what commits after it
  // stops is not polled until the master gives up on it and names another one.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tserver_unresponsive_timeout_ms) = 5000 * kTimeMultiplier;
  SetTabletSplitTestFlags();
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1", 1 /* num_tablets */));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  ASSERT_RESULT(CreateSlot());
  auto table = ASSERT_RESULT(GetTable(&test_cluster_, test_namespace_name, "t1"));
  google::protobuf::RepeatedPtrField<master::TabletLocationsPB> tablets;
  ASSERT_OK(test_client()->GetTablets(table, 0, &tablets, nullptr));
  ASSERT_EQ(tablets.size(), 1);
  const auto tablet_id = tablets[0].tablet_id();

  // The tablet is led by a tserver that the test can stop.
  size_t leader_index = 0;
  size_t follower_index = 0;
  GetTabletLeaderAndAnyFollowerIndex(tablets, &leader_index, &follower_index);
  if (leader_index == test_cluster_.pg_ts_idx_) {
    leader_index = RestartableTservers().front();
    StartYbAdminClient();
    ASSERT_OK(StepDownLeader(leader_index, tablet_id));
  }

  ASSERT_OK(conn.Execute("INSERT INTO t1 SELECT i, 'a' FROM generate_series(1, 20) i"));
  ASSERT_OK(WaitForChanges(conn, 20));
  ASSERT_OK(WaitForCdcSafeTimeOnAllTservers(database_oid));

  std::map<HybridTime, int64_t> changes_up_to;
  TestThreadHolder thread_holder;
  StartSafeTimeSampling(&thread_holder, database_oid, &changes_up_to, true /* servers_restart */);

  PausePollerOf(tablet_id);
  ASSERT_OK(conn.Execute("INSERT INTO t1 SELECT i, 'a' FROM generate_series(21, 50) i"));
  SplitTablet("t1", tablet_id, 2);
  ASSERT_OK(conn.Execute("INSERT INTO t1 SELECT i, 'a' FROM generate_series(51, 80) i"));
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn)), 20);

  StopTserver(leader_index);
  ResumePollers();
  ASSERT_OK(conn.Execute("INSERT INTO t1 SELECT i, 'a' FROM generate_series(81, 110) i"));
  // With the tserver still down.
  ASSERT_OK(WaitForChanges(conn, 110));
  ASSERT_OK(StartTserver(leader_index));
  ASSERT_OK(conn.Execute("INSERT INTO t1 SELECT i, 'a' FROM generate_series(111, 140) i"));

  ASSERT_OK(WaitForPollersOfCurrentTablets("t1"));
  thread_holder.Stop();
  VerifyInsertsAndSampledSafeTimes(conn, database_oid, "t1", changes_up_to);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn)), 140);
}

// With three masters, the leader changes several times while rows are inserted, and goes back to
// masters that have led before and still have what they knew then in memory. A table is added
// to the publication in between.
TEST_F(CDCSDKCdcTableScopeTest, MasterLeaderChangesUnderLoad) {
  ASSERT_OK(SetUpCluster(3 /* num_masters */));
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(CreateTestTable(conn, "t2"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  ASSERT_RESULT(CreateSlot());
  ASSERT_OK(WaitForCdcSafeTimeOnAllTservers(database_oid));
  const auto t1_filter = ASSERT_RESULT(TableFilter("t1"));
  const auto t2_filter = ASSERT_RESULT(TableFilter("t2"));

  std::map<HybridTime, int64_t> changes_up_to;
  TestThreadHolder sampling_thread;
  StartSafeTimeSampling(
      &sampling_thread, database_oid, &changes_up_to, true /* servers_restart */);
  TestThreadHolder insert_threads;
  StartInserts(&insert_threads, "t1");
  StartInserts(&insert_threads, "t2");

  int first_id = 0;
  constexpr int kNumLeaderChanges = 7;
  for (int i = 0; i < kNumLeaderChanges; ++i) {
    SleepFor(4s * kTimeMultiplier);
    ASSERT_OK(test_cluster()->StepDownMasterLeaderAndWaitForNewLeader());
    LOG(INFO) << "Master " << test_cluster()->LeaderMasterIdx() << " leads";
    if (i == 2) {
      ASSERT_OK(conn.Execute("ALTER PUBLICATION pub ADD TABLE t2"));
      first_id = ASSERT_RESULT(conn.FetchRow<int32_t>("SELECT max(id) FROM t2")) + 1;
    }
  }
  SleepFor(4s * kTimeMultiplier);
  insert_threads.Stop();

  const auto safe_time = ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  sampling_thread.Stop();
  ASSERT_NO_FATALS(VerifyInsertsFrom(conn, "t2", t2_filter, first_id));
  ASSERT_EQ(
      ASSERT_RESULT(CountChanges(
          conn, Format("$0 AND commit_time <= $1", t1_filter, safe_time.ToUint64()))),
      ASSERT_RESULT(conn.FetchRow<int64_t>("SELECT count(*) FROM t1")));
  VerifySampledSafeTimes(conn, changes_up_to);
}

// The slots of a database have no tables of their own. The internal stream of the database has
// the tables in their scopes, and with them the rows in cdc_state and the retention barriers.

// A database has its internal stream without any slot. It has nothing in it then, and goes with
// its database.
TEST_F(CDCSDKCdcTableScopeTest, InternalStreamWithoutSlots) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  ASSERT_OK(InsertRows(conn, "t1", 1, 10));

  ASSERT_OK(LoggedWaitFor(
      [&] { return InternalStream().ok(); }, kTimeout, "Wait for the internal stream"));
  const auto stream = ASSERT_RESULT(InternalStream());
  {
    auto l = stream->LockForRead();
    ASSERT_EQ(l->table_id().size(), 0);
    ASSERT_FALSE(l->pb.has_cdc_table_polled_tables());
    ASSERT_FALSE(l->pb.has_cdcsdk_ysql_replication_slot_name());
  }
  ASSERT_TRUE(ASSERT_RESULT(CdcStateTablets(stream->StreamId())).empty());
  ASSERT_EQ(NumPollers(), 0);
  const auto t1 = ASSERT_RESULT(GetTestTable("t1"));
  ASSERT_NO_FATALS(VerifyCDCSDKRetentionBarriers(t1.table_id, false /* expected */));
  // It is not a replication slot.
  ASSERT_EQ(ASSERT_RESULT(NumSlots(conn)), 0);

  ASSERT_OK(conn.Execute("CREATE DATABASE db2"));
  ASSERT_OK(LoggedWaitFor(
      [&] { return InternalStream("db2").ok(); }, kTimeout,
      "Wait for the internal stream of the new database"));
  ASSERT_NE(ASSERT_RESULT(InternalStream("db2"))->StreamId(), stream->StreamId());
  const auto db2_stream_id = ASSERT_RESULT(InternalStream("db2"))->StreamId();
  ASSERT_OK(conn.Execute("DROP DATABASE db2"));
  auto& catalog_manager = test_cluster()->mini_master()->catalog_manager_impl();
  ASSERT_OK(LoggedWaitFor(
      [&] { return !catalog_manager.GetXReplStreamInfo(db2_stream_id).ok(); }, kTimeout,
      "Wait for the internal stream of the dropped database to go"));
  ASSERT_OK(InternalStream());
}

TEST_F(CDCSDKCdcTableScopeTest, ReplicationSlotHasOnlyItsSlotEntry) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_NO_FATALS(SetUpTwoTables(conn, "TABLE t1"));
  const auto t1 = ASSERT_RESULT(GetTestTable("t1"));
  const auto t2 = ASSERT_RESULT(GetTestTable("t2"));

  // The slot: no tables, and nothing in cdc_state but its entry.
  ASSERT_EQ(ASSERT_RESULT(GetCDCStream(slot_id_)).stream().table_id_size(), 0);
  ASSERT_EQ(
      ASSERT_RESULT(CdcStateTablets(slot_id_)), std::set<TabletId>{kCDCSDKSlotEntryTabletId});
  ASSERT_EQ(ASSERT_RESULT(NumSlots(conn)), 1);

  // The internal stream: the table in the scope of the slot, and the sys catalog tablet. Its own
  // slot entry is what the sys catalog tablet keeps its history from.
  ASSERT_EQ(ASSERT_RESULT(InternalStreamTables()), std::set<TableId>{t1.table_id});
  ASSERT_OK(WaitForCdcStateTablets(
      stream_id_,
      {t1.tablet_ids[0], master::kSysCatalogTabletId, kCDCSDKSlotEntryTabletId}));
  ASSERT_NO_FATALS(VerifyCDCSDKRetentionBarriers(t1.table_id, true /* expected */));
  ASSERT_NO_FATALS(VerifyCDCSDKRetentionBarriers(t2.table_id, false /* expected */));
  ASSERT_EQ(
      ASSERT_RESULT(ReadSlotEntryFromStateTable(stream_id_))->record_id_commit_time,
      ASSERT_RESULT(ReadSlotEntryFromStateTable(slot_id_))->record_id_commit_time);

  ASSERT_OK(InsertRows(conn, "t1", 1, 10));
  ASSERT_OK(InsertRows(conn, "t2", 1, 10));
  ASSERT_OK(WaitForChanges(conn, 10, t1.filter));
  ASSERT_RESULT(WaitForCdcSafeTime(0, ASSERT_RESULT(DatabaseOid(conn)), Now()));
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t2.filter)), 0);
  ASSERT_EQ(PolledTablets(), std::set<TabletId>{t1.tablet_ids[0]});
}

// A slot that is bound to no publication has every table in its scope, whatever the publications
// have: tables that exist, and tables that are created later.
TEST_F(CDCSDKCdcTableScopeTest, SlotWithoutPublication) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1", 1 /* num_tablets */));
  ASSERT_OK(CreateTestTable(conn, "t2", 1 /* num_tablets */));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  ASSERT_OK(InsertRows(conn, "t1", 1, 10));
  ASSERT_OK(InsertRows(conn, "t2", 1, 10));

  stream_id_ = ASSERT_RESULT(CreateSlotOfInternalStream("" /* publication_name */));
  const auto t1 = ASSERT_RESULT(GetTestTable("t1"));
  const auto t2 = ASSERT_RESULT(GetTestTable("t2"));
  ASSERT_EQ(ASSERT_RESULT(InternalStreamTables()), (std::set<TableId>{t1.table_id, t2.table_id}));
  ASSERT_EQ(ASSERT_RESULT(GetCDCStream(slot_id_)).stream().table_id_size(), 0);
  ASSERT_OK(WaitForPolling(t1, true /* polled */));
  ASSERT_OK(WaitForPolling(t2, true /* polled */));

  ASSERT_OK(InsertRows(conn, "t1", 11, 20));
  ASSERT_OK(InsertRows(conn, "t2", 11, 20));

  ASSERT_OK(CreateTestTable(conn, "t3", 1 /* num_tablets */));
  ASSERT_OK(InsertRows(conn, "t3", 1, 10));
  const auto t3 = ASSERT_RESULT(GetTestTable("t3"));
  ASSERT_OK(WaitForPolling(t3, true /* polled */));

  // The publications change, and the scope of the slot does not.
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub DROP TABLE t1"));
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub ADD TABLE t2"));
  ASSERT_OK(InsertRows(conn, "t1", 21, 30));
  ASSERT_OK(conn.Execute("DROP PUBLICATION pub"));
  ASSERT_OK(InsertRows(conn, "t2", 21, 30));
  ASSERT_OK(InsertRows(conn, "t3", 11, 20));

  ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  for (const auto& table : {t1, t2}) {
    ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, table.filter, 11, 30)), 20);
    ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, table.filter)), 20);
    ASSERT_TRUE(ASSERT_RESULT(IsTablePolled(table.table_id)));
  }
  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, t3.filter, 1, 20)), 20);
  ASSERT_OK(WaitForInternalStreamTables({t1.table_id, t2.table_id, t3.table_id}));
}

// A slot of a database with a CDC table keeps no tables, so the master could only take one that
// is bound to a list of tables for a slot of every table. PG does not ask for such a slot. A
// client that does is refused.
TEST_F(CDCSDKCdcTableScopeTest, SlotBoundToTableIdsIsRefused) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1", 1 /* num_tablets */));
  ASSERT_OK(CreateTestTable(conn, "t2", 1 /* num_tablets */));
  const auto t1 = ASSERT_RESULT(GetTestTable("t1"));

  const std::unordered_map<std::string, std::string> options = {
      {cdc::kIdType, cdc::kNamespaceId},
      {cdc::kRecordFormat, CDCRecordFormat_Name(cdc::CDCRecordFormat::PROTO)},
      {cdc::kSourceType, CDCRequestSource_Name(cdc::CDCRequestSource::CDCSDK)},
      {cdc::kCheckpointType, CDCCheckpointType_Name(cdc::CDCCheckpointType::EXPLICIT)}};
  const auto result = test_client()->CreateCDCSDKStreamForNamespace(
      ASSERT_RESULT(GetNamespaceId(test_namespace_name)), options,
      /* populate_namespace_id_as_table_id= */ false, ReplicationSlotName("test_slot_1"),
      /* replication_slot_plugin_name= */ std::string("pgoutput"),
      CDCSDKSnapshotOption::NOEXPORT_SNAPSHOT,
      CoarseMonoClock::Now() + MonoDelta::FromSeconds(kRpcTimeout),
      CDCSDKDynamicTablesOption::DYNAMIC_TABLES_ENABLED,
      /* consistent_snapshot_time_out= */ nullptr, /* lsn_type= */ std::nullopt,
      /* ordering_mode= */ std::nullopt, /* bound_table_ids= */ {t1.table_id});
  ASSERT_NOK(result);
  // CreateCDCStream refuses a slot bound to tables before the CDC table is looked at.
  ASSERT_STR_CONTAINS(
      result.status().ToString(),
      "CDC streams bound to specific tables cannot be created with a replication slot");
  ASSERT_EQ(ASSERT_RESULT(NumSlots(conn)), 0);
}

// Two slots, each bound to a publication of its own. The tables that are polled are those of both,
// and a table is polled from when the first slot that has it in its scope starts.
TEST_F(CDCSDKCdcTableScopeTest, SlotsOfTwoPublications) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_NO_FATALS(SetUpTwoTables(conn, "TABLE t1"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  const auto t1 = ASSERT_RESULT(GetTestTable("t1"));
  const auto t2 = ASSERT_RESULT(GetTestTable("t2"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub2 FOR TABLE t2"));

  ASSERT_OK(InsertRows(conn, "t1", 1, 10));
  ASSERT_OK(InsertRows(conn, "t2", 1, 10));
  ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  ASSERT_EQ(ASSERT_RESULT(InternalStreamTables()), std::set<TableId>{t1.table_id});
  ASSERT_NO_FATALS(VerifyCDCSDKRetentionBarriers(t2.table_id, false /* expected */));

  ASSERT_RESULT(CreateSlot("pub2", "slot2"));
  ASSERT_EQ(ASSERT_RESULT(InternalStreamTables()), (std::set<TableId>{t1.table_id, t2.table_id}));
  ASSERT_NO_FATALS(VerifyCDCSDKRetentionBarriers(t2.table_id, true /* expected */));
  ASSERT_OK(InsertRows(conn, "t1", 11, 20));
  ASSERT_OK(InsertRows(conn, "t2", 11, 20));

  ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, t1.filter, 1, 20)), 20);
  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, t2.filter, 11, 20)), 10);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t2.filter)), 10);
  // The second slot has nothing in cdc_state but its entry either.
  ASSERT_EQ(
      ASSERT_RESULT(CdcStateTablets(slot_id_)), std::set<TabletId>{kCDCSDKSlotEntryTabletId});
  ASSERT_EQ(ASSERT_RESULT(NumSlots(conn)), 2);
}

// A table is in two publications, each with a slot bound to it. Taking it out of one of them
// changes nothing for its pollers: the other slot still has it in its scope. Taking it out of the
// other one too is what makes it leave.
TEST_F(CDCSDKCdcTableScopeTest, TableInTwoPublications) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_NO_FATALS(SetUpTwoTables(conn, "TABLE t1, t2"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  const auto t1 = ASSERT_RESULT(GetTestTable("t1"));
  const auto t2 = ASSERT_RESULT(GetTestTable("t2"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub2 FOR TABLE t2"));
  ASSERT_RESULT(CreateSlot("pub2", "slot2"));

  std::map<HybridTime, int64_t> changes_up_to;
  TestThreadHolder sampling_thread;
  StartSafeTimeSampling(&sampling_thread, database_oid, &changes_up_to);
  TestThreadHolder insert_threads;
  StartInserts(&insert_threads, "t2");
  SleepFor(2s * kTimeMultiplier);

  const auto pollers_of_t2 = [&]() -> std::vector<tserver::XClusterPoller*> {
    std::vector<tserver::XClusterPoller*> result;
    for (size_t i = 0; i < test_cluster()->num_tablet_servers(); ++i) {
      auto* consumer = test_cluster()->mini_tablet_server(i)->server()->GetXClusterConsumer();
      for (const auto& poller : consumer->TEST_ListPollers()) {
        if (poller->GetProducerTabletInfo().tablet_id == t2.tablet_ids[0]) {
          result.push_back(poller.get());
        }
      }
    }
    return result;
  };
  const auto pollers_before = pollers_of_t2();
  ASSERT_EQ(pollers_before.size(), 1);

  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub DROP TABLE t2"));
  // Long enough for the master to have applied the change, and for the table to have left if it
  // were going to.
  ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  SleepFor(5s * kTimeMultiplier);
  ASSERT_TRUE(ASSERT_RESULT(IsTablePolled(t2.table_id)));
  {
    auto l = ASSERT_RESULT(InternalStream())->LockForRead();
    for (const auto& table : l->pb.cdc_table_polled_tables().tables()) {
      ASSERT_FALSE(table.has_stop_time()) << table.ShortDebugString();
    }
  }
  // The very same poller: it was never stopped.
  ASSERT_EQ(pollers_of_t2(), pollers_before);
  ASSERT_EQ(ASSERT_RESULT(InternalStreamTables()), (std::set<TableId>{t1.table_id, t2.table_id}));

  SleepFor(2s * kTimeMultiplier);
  insert_threads.Stop();
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub2 DROP TABLE t2"));
  ASSERT_OK(WaitForPolling(t2, false /* polled */));
  sampling_thread.Stop();
  ASSERT_NO_FATALS(VerifyInsertsFrom(conn, "t2", t2.filter, std::numeric_limits<int32_t>::min()));
  ASSERT_EQ(
      ASSERT_RESULT(CountChanges(conn, t2.filter)),
      ASSERT_RESULT(conn.FetchRow<int64_t>("SELECT count(*) FROM t2")));
  VerifySampledSafeTimes(conn, changes_up_to);

  // In no scope, so it leaves the internal stream too, and what is written to it is not polled.
  ASSERT_OK(WaitForInternalStreamTables({t1.table_id}));
  ASSERT_OK(WaitForCdcStateTablets(
      stream_id_, {t1.tablet_ids[0], master::kSysCatalogTabletId, kCDCSDKSlotEntryTabletId}));
  const auto num_changes = ASSERT_RESULT(CountChanges(conn, t2.filter));
  ASSERT_OK(conn.Execute("INSERT INTO t2 VALUES (-1, 'a')"));
  ASSERT_OK(InsertRows(conn, "t1", 1, 10));
  ASSERT_OK(WaitForChanges(conn, 10, t1.filter));
  ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t2.filter)), num_changes);
}

// A table is in two publications, and only one of them has a slot bound to it. The other one does
// not keep the table polled.
TEST_F(CDCSDKCdcTableScopeTest, TableInPublicationWithoutSlot) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_NO_FATALS(SetUpTwoTables(conn, "TABLE t1, t2"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  const auto t1 = ASSERT_RESULT(GetTestTable("t1"));
  const auto t2 = ASSERT_RESULT(GetTestTable("t2"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub2 FOR TABLE t2"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub3 FOR ALL TABLES"));

  ASSERT_OK(InsertRows(conn, "t2", 1, 10));
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub DROP TABLE t2"));
  ASSERT_OK(WaitForPolling(t2, false /* polled */));
  ASSERT_OK(InsertRows(conn, "t2", 11, 20));
  ASSERT_OK(InsertRows(conn, "t1", 1, 10));

  ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, t2.filter, 1, 10)), 10);
  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, t2.filter, 11, 20)), 0);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t1.filter)), 10);
  ASSERT_OK(WaitForInternalStreamTables({t1.table_id}));
  ASSERT_OK(WaitForCdcStateTablets(
      stream_id_, {t1.tablet_ids[0], master::kSysCatalogTabletId, kCDCSDKSlotEntryTabletId}));
}

// A slot bound to a publication and a slot bound to none. While the latter exists, every table is
// polled, whatever the publication has. Once it is dropped, the publication decides again.
TEST_F(CDCSDKCdcTableScopeTest, SlotsWithAndWithoutPublication) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_NO_FATALS(SetUpTwoTables(conn, "TABLE t1"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  const auto t1 = ASSERT_RESULT(GetTestTable("t1"));
  const auto t2 = ASSERT_RESULT(GetTestTable("t2"));

  ASSERT_OK(InsertRows(conn, "t1", 1, 10));
  ASSERT_OK(InsertRows(conn, "t2", 1, 10));
  ASSERT_RESULT(CreateSlot("" /* publication_name */, "slot_all"));
  ASSERT_OK(WaitForPolling(t2, true /* polled */));
  ASSERT_OK(InsertRows(conn, "t1", 11, 20));
  ASSERT_OK(InsertRows(conn, "t2", 11, 20));

  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub DROP TABLE t1"));
  ASSERT_OK(InsertRows(conn, "t1", 21, 30));
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub ADD TABLE t2"));
  ASSERT_OK(InsertRows(conn, "t2", 21, 30));
  ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  ASSERT_TRUE(ASSERT_RESULT(IsTablePolled(t1.table_id)));
  ASSERT_TRUE(ASSERT_RESULT(IsTablePolled(t2.table_id)));
  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, t1.filter, 1, 30)), 30);
  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, t2.filter, 11, 30)), 20);

  // The publication has t2 only now.
  ASSERT_OK(DropSlot("slot_all"));
  ASSERT_OK(WaitForPolling(t1, false /* polled */));
  ASSERT_OK(WaitForInternalStreamTables({t2.table_id}));
  ASSERT_OK(InsertRows(conn, "t1", 31, 40));
  ASSERT_OK(InsertRows(conn, "t2", 31, 40));
  ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t1.filter)), 30);
  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, t2.filter, 11, 40)), 30);

  // Back into the publication, after it left the internal stream: it starts afresh.
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub ADD TABLE t1"));
  ASSERT_OK(InsertRows(conn, "t1", 41, 50));
  ASSERT_OK(WaitForPolling(t1, true /* polled */));
  ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, t1.filter, 41, 50)), 10);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t1.filter)), 40);
}

// A slot that is bound to a publication without tables brings nothing in until the publication gets
// one. A slot that is bound to a publication for all tables has every table in its scope, the ones
// that are created later too, and keeps a table polled that the other publication no longer has.
TEST_F(CDCSDKCdcTableScopeTest, SlotsOfEmptyAndAllTablesPublications) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1", 1 /* num_tablets */));
  ASSERT_OK(CreateTestTable(conn, "t2", 1 /* num_tablets */));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  stream_id_ = ASSERT_RESULT(CreateSlotOfInternalStream());
  const auto t1 = ASSERT_RESULT(GetTestTable("t1"));
  const auto t2 = ASSERT_RESULT(GetTestTable("t2"));

  // Only the sys catalog tablet is polled, and the database has a CDC safe time all the same.
  ASSERT_OK(WaitForCdcSafeTimeOnAllTservers(database_oid));
  ASSERT_TRUE(ASSERT_RESULT(InternalStreamTables()).empty());
  ASSERT_TRUE(PolledTablets().empty());
  ASSERT_EQ(NumPollers(), 1);

  ASSERT_OK(InsertRows(conn, "t1", 1, 10));
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub ADD TABLE t1"));
  ASSERT_OK(InsertRows(conn, "t1", 11, 20));
  ASSERT_OK(WaitForPolling(t1, true /* polled */));
  ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, t1.filter, 11, 20)), 10);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t1.filter)), 10);

  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub_all FOR ALL TABLES"));
  ASSERT_RESULT(CreateSlot("pub_all", "slot_all"));
  ASSERT_OK(WaitForPolling(t2, true /* polled */));
  ASSERT_OK(InsertRows(conn, "t2", 1, 10));
  ASSERT_OK(CreateTestTable(conn, "t3", 1 /* num_tablets */));
  ASSERT_OK(InsertRows(conn, "t3", 1, 10));
  const auto t3 = ASSERT_RESULT(GetTestTable("t3"));
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub DROP TABLE t1"));
  ASSERT_OK(InsertRows(conn, "t1", 21, 30));

  ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, t1.filter, 11, 30)), 20);
  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, t2.filter, 1, 10)), 10);
  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, t3.filter, 1, 10)), 10);
  ASSERT_OK(WaitForInternalStreamTables({t1.table_id, t2.table_id, t3.table_id}));

  // Without the slot for all tables, the publication that is left has no table.
  ASSERT_OK(DropSlot("slot_all"));
  for (const auto& table : {t1, t2, t3}) {
    ASSERT_OK(WaitForPolling(table, false /* polled */));
  }
  ASSERT_OK(WaitForInternalStreamTables({}));
  ASSERT_OK(WaitForCdcStateTablets(
      stream_id_, {master::kSysCatalogTabletId, kCDCSDKSlotEntryTabletId}));

  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub ADD TABLE t2"));
  ASSERT_OK(InsertRows(conn, "t2", 11, 20));
  ASSERT_OK(WaitForPolling(t2, true /* polled */));
  ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, t2.filter, 11, 20)), 10);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t2.filter)), 20);
}

// Slots are dropped. The tables that only the dropped slot had in its scope leave, and once no
// slot is left nothing of the database is polled. A slot that is created after that starts
// everything again.
TEST_F(CDCSDKCdcTableScopeTest, DropSlots) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_NO_FATALS(SetUpTwoTables(conn, "TABLE t1"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  const auto t1 = ASSERT_RESULT(GetTestTable("t1"));
  const auto t2 = ASSERT_RESULT(GetTestTable("t2"));
  const auto slot1_id = slot_id_;
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub2 FOR TABLE t2"));
  ASSERT_RESULT(CreateSlot("pub2", "slot2"));
  const auto slot2_id = slot_id_;
  ASSERT_OK(InsertRows(conn, "t1", 1, 10));
  ASSERT_OK(InsertRows(conn, "t2", 1, 10));
  ASSERT_OK(WaitForChanges(conn, 10, t2.filter));

  ASSERT_OK(DropSlot("slot2"));
  ASSERT_OK(WaitForPolling(t2, false /* polled */));
  ASSERT_OK(WaitForInternalStreamTables({t1.table_id}));
  ASSERT_OK(WaitForCdcStateTablets(slot2_id, {}));
  ASSERT_OK(WaitForCdcStateTablets(
      stream_id_, {t1.tablet_ids[0], master::kSysCatalogTabletId, kCDCSDKSlotEntryTabletId}));
  ASSERT_OK(InsertRows(conn, "t1", 11, 20));
  ASSERT_OK(InsertRows(conn, "t2", 11, 20));
  ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, t1.filter, 1, 20)), 20);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t2.filter)), 10);
  ASSERT_OK(WaitForPolling(t1, true /* polled */));

  // The last slot.
  ASSERT_OK(DropSlot("test_slot_1"));
  ASSERT_OK(WaitForPolling(t1, false /* polled */));
  ASSERT_OK(LoggedWaitFor([&] { return NumPollers() == 0; }, kTimeout, "Wait for no pollers"));
  ASSERT_OK(WaitForInternalStreamTables({}));
  ASSERT_OK(WaitForCdcStateTablets(stream_id_, {}));
  ASSERT_OK(WaitForCdcStateTablets(slot1_id, {}));
  {
    auto l = ASSERT_RESULT(InternalStream())->LockForRead();
    ASSERT_FALSE(l->pb.has_cdc_table_polled_tables());
    ASSERT_EQ(l->table_id().size(), 0);
  }
  ASSERT_OK(InsertRows(conn, "t1", 21, 30));
  // Nothing to wait on: the check is that the rows written while there is no slot are not
  // polled.
  SleepFor(3s * kTimeMultiplier);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t1.filter)), 20);

  // A slot again, bound to the publication for the other table as well this time.
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub ADD TABLE t2"));
  ASSERT_EQ(ASSERT_RESULT(CreateSlotOfInternalStream("pub", "slot3")), stream_id_);
  ASSERT_OK(WaitForPolling(t1, true /* polled */));
  ASSERT_OK(WaitForPolling(t2, true /* polled */));
  ASSERT_OK(InsertRows(conn, "t1", 31, 40));
  ASSERT_OK(InsertRows(conn, "t2", 21, 30));
  ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, t1.filter, 31, 40)), 10);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t1.filter)), 30);
  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, t2.filter, 21, 30)), 10);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t2.filter)), 20);
}

// The last slot is dropped before the background task of the master has added a new table to the
// internal stream. The table gives up its rows in cdc_state like the others, so that the next slot
// starts it afresh and not from where it was created.
TEST_F(CDCSDKCdcTableScopeTest, DropLastSlotBeforeNewTableIsAddedToStream) {
  // The background task adds no table.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdcsdk_table_processing_limit_per_run) = 0;
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1", 1 /* num_tablets */));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  stream_id_ = ASSERT_RESULT(CreateSlotOfInternalStream("" /* publication_name */));
  const auto t1 = ASSERT_RESULT(GetTestTable("t1"));
  ASSERT_OK(CreateTestTable(conn, "t2", 1 /* num_tablets */));
  const auto t2 = ASSERT_RESULT(GetTestTable("t2"));
  ASSERT_OK(WaitForPolling(t2, true /* polled */));
  ASSERT_EQ(ASSERT_RESULT(InternalStreamTables()), (std::set<TableId>{t1.table_id}));

  ASSERT_OK(DropSlot("test_slot_1"));
  ASSERT_OK(WaitForPolling(t2, false /* polled */));
  ASSERT_OK(WaitForCdcStateTablets(stream_id_, {}));

  ASSERT_EQ(
      ASSERT_RESULT(CreateSlotOfInternalStream("" /* publication_name */, "slot2")), stream_id_);
  ASSERT_OK(WaitForInternalStreamTables({t1.table_id, t2.table_id}));
  ASSERT_OK(WaitForPolling(t2, true /* polled */));
  ASSERT_OK(InsertRows(conn, "t2", 1, 10));
  ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, t2.filter, 1, 10)), 10);
}

// A slot is created while rows are inserted into a table that only it has in its scope, and
// while a CDC safe time is handed out for the database. No row that commits after the time the
// slot starts from may be missing, and none may arrive after a safe time that covers it.
TEST_F(CDCSDKCdcTableScopeTest, SlotCreationUnderLoad) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(CreateTestTable(conn, "t2"));
  ASSERT_OK(CreateTestTable(conn, "t3"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub2 FOR TABLE t2"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  stream_id_ = ASSERT_RESULT(CreateSlotOfInternalStream());
  ASSERT_OK(WaitForCdcSafeTimeOnAllTservers(database_oid));
  const auto t1_filter = ASSERT_RESULT(TableFilter("t1"));
  const auto t2_filter = ASSERT_RESULT(TableFilter("t2"));
  const auto t3_filter = ASSERT_RESULT(TableFilter("t3"));

  std::map<HybridTime, int64_t> changes_up_to;
  TestThreadHolder sampling_thread;
  StartSafeTimeSampling(&sampling_thread, database_oid, &changes_up_to);
  TestThreadHolder insert_threads;
  StartInserts(&insert_threads, "t1");
  OrderedInserts t2_inserts;
  StartOrderedInserts(&insert_threads, "t2", &t2_inserts);
  OrderedInserts t3_inserts;
  StartOrderedInserts(&insert_threads, "t3", &t3_inserts);

  SleepFor(3s * kTimeMultiplier);
  ASSERT_RESULT(CreateSlot("pub2", "slot2"));
  const auto slot2_start = ASSERT_RESULT(SlotStartTime(slot_id_));
  SleepFor(3s * kTimeMultiplier);
  ASSERT_RESULT(CreateSlot("" /* publication_name */, "slot_all"));
  const auto slot_all_start = ASSERT_RESULT(SlotStartTime(slot_id_));
  SleepFor(4s * kTimeMultiplier);
  insert_threads.Stop();

  const auto safe_time = ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  sampling_thread.Stop();
  ASSERT_EQ(
      ASSERT_RESULT(CountChanges(
          conn, Format("$0 AND commit_time <= $1", t1_filter, safe_time.ToUint64()))),
      ASSERT_RESULT(conn.FetchRow<int64_t>("SELECT count(*) FROM t1")));
  ASSERT_NO_FATALS(VerifyOrderedInsertsFrom(conn, "t2", t2_filter, &t2_inserts, slot2_start));
  ASSERT_NO_FATALS(VerifyOrderedInsertsFrom(conn, "t3", t3_filter, &t3_inserts, slot_all_start));
  VerifySampledSafeTimes(conn, changes_up_to);
}

// The poller of a tablet that the creation of a slot brought in does nothing for a while. The CDC
// safe time must wait for it below the time the slot starts from: a reader of the slot takes the
// changes up to the safe time to be all there.
TEST_F(CDCSDKCdcTableScopeTest, SafeTimeHeldUntilTablesOfNewSlotArePolled) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_NO_FATALS(SetUpTwoTables(conn, "TABLE t1"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  const auto t1 = ASSERT_RESULT(GetTestTable("t1"));
  const auto t2 = ASSERT_RESULT(GetTestTable("t2"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub2 FOR TABLE t2"));
  PausePollersOf(t2.tablet_ids);

  ASSERT_RESULT(CreateSlot("pub2", "slot2"));
  const auto slot_start = ASSERT_RESULT(SlotStartTime(slot_id_));
  ASSERT_OK(InsertRows(conn, "t2", 1, 10));
  ASSERT_OK(InsertRows(conn, "t1", 1, 10));
  ASSERT_OK(WaitForChanges(conn, 10, t1.filter));

  const auto deadline = CoarseMonoClock::Now() + 10s * kTimeMultiplier;
  while (CoarseMonoClock::Now() < deadline) {
    for (size_t i = 0; i < test_cluster()->num_tablet_servers(); ++i) {
      const auto safe_time = ASSERT_RESULT(CdcSafeTime(i, database_oid));
      ASSERT_TRUE(safe_time.is_valid());
      ASSERT_LT(safe_time, slot_start);
    }
    SleepFor(200ms);
  }
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t2.filter)), 0);

  ResumePollers();
  const auto safe_time = ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  ASSERT_GT(safe_time, slot_start);
  ASSERT_EQ(
      ASSERT_RESULT(CountChanges(
          conn, Format("$0 AND commit_time <= $1", t2.filter, safe_time.ToUint64()))),
      10);
}

// Slots are counted against max_replication_slots. Internal streams are not: every database has
// one.
TEST_F(CDCSDKCdcTableScopeTest, InternalStreamsAreNotCountedAsSlots) {
  ASSERT_OK(SetUpCluster());
  // The test base sets the flag when the cluster is set up. Room for two more slots than there
  // are, with five databases that have an internal stream each.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_max_replication_slots) =
      narrow_cast<uint32_t>(ASSERT_RESULT(test_client()->ListCDCSDKStreams()).size() + 2);
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_NO_FATALS(SetUpTwoTables(conn, "TABLE t1"));
  ASSERT_RESULT(CreateSlot("" /* publication_name */, "slot2"));
  const auto third = CreateSlot("" /* publication_name */, "slot3");
  ASSERT_NOK(third);
  ASSERT_STR_CONTAINS(third.status().ToString(), "all replication slots are in use");
  ASSERT_OK(DropSlot("slot2"));
  ASSERT_OK(LoggedWaitFor(
      [&] { return CreateSlot("" /* publication_name */, "slot3").ok(); }, kTimeout,
      "Wait for a slot to be free"));
}

// Two databases with a slot each. Each has its own internal stream and CDC table, and its own
// poller of the sys catalog tablet.
TEST_F(CDCSDKCdcTableScopeTest, SlotsInTwoDatabases) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  // Before any slot exists: creating a database writes its whole catalog to the sys catalog
  // tablet, which the poller of that tablet takes long to get past.
  ASSERT_OK(conn.Execute("CREATE DATABASE db2"));
  auto conn2 = ASSERT_RESULT(test_cluster_.ConnectToDB("db2"));
  ASSERT_OK(CreateTestTable(conn2, "u1", 1 /* num_tablets */));
  const auto database2_oid = ASSERT_RESULT(DatabaseOid(conn2));

  ASSERT_NO_FATALS(SetUpTwoTables(conn, "TABLE t1"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  const auto t1 = ASSERT_RESULT(GetTestTable("t1"));
  ASSERT_RESULT(conn2.Fetch(
      "SELECT * FROM pg_create_logical_replication_slot('db2_slot', 'pgoutput', false)"));
  ASSERT_NE(ASSERT_RESULT(InternalStream("db2"))->StreamId(), stream_id_);

  ASSERT_OK(InsertRows(conn, "t1", 1, 10));
  ASSERT_OK(InsertRows(conn2, "u1", 1, 20));
  ASSERT_OK(WaitForChanges(conn, 10));
  ASSERT_OK(WaitForChanges(conn2, 20));
  ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  ASSERT_RESULT(WaitForCdcSafeTime(0, database2_oid, Now()));
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t1.filter)), 10);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn)), 10);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn2)), 20);

  // The publication of the first database changes, and the other database is left alone.
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub ADD TABLE t2"));
  ASSERT_OK(InsertRows(conn, "t2", 1, 10));
  ASSERT_OK(InsertRows(conn2, "u1", 21, 30));
  ASSERT_OK(WaitForChanges(conn, 10, ASSERT_RESULT(TableFilter("t2"))));
  ASSERT_OK(WaitForChanges(conn2, 30));
  ASSERT_RESULT(WaitForCdcSafeTime(0, database2_oid, Now()));
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn2)), 30);

  // Without its slot, the first database is no longer polled. The second one is.
  ASSERT_OK(DropSlot("test_slot_1"));
  ASSERT_OK(WaitForPolling(t1, false /* polled */));
  ASSERT_OK(WaitForCdcStateTablets(stream_id_, {}));
  ASSERT_OK(InsertRows(conn, "t1", 11, 20));
  ASSERT_OK(InsertRows(conn2, "u1", 31, 40));
  ASSERT_OK(WaitForChanges(conn2, 40));
  ASSERT_RESULT(WaitForCdcSafeTime(0, database2_oid, Now()));
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t1.filter)), 10);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn2)), 40);
}

// A DDL that adds a table to the publication of a slot puts the table into the internal stream
// before it commits. If it rolls back, the table is never polled and leaves the stream again.
// Adding it for good afterwards works as if nothing had happened.
TEST_F(CDCSDKCdcTableTransactionalDdlTest, PublicationDdlThatRollsBack) {
  // The poller of the sys catalog tablet does not get past the DDL until its intents have been
  // cleaned up, and the master only takes the table out of the stream once it has.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_aborted_intent_cleanup_ms) = 1000;
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_NO_FATALS(SetUpTwoTables(conn, "TABLE t1"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  const auto t1 = ASSERT_RESULT(GetTestTable("t1"));
  const auto t2 = ASSERT_RESULT(GetTestTable("t2"));

  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub ADD TABLE t2"));
  // In the stream with its barriers while the DDL has not committed, and not polled.
  ASSERT_EQ(ASSERT_RESULT(InternalStreamTables()), (std::set<TableId>{t1.table_id, t2.table_id}));
  ASSERT_NO_FATALS(VerifyCDCSDKRetentionBarriers(t2.table_id, true /* expected */));
  SleepFor(3s * kTimeMultiplier);
  ASSERT_FALSE(ASSERT_RESULT(IsTablePolled(t2.table_id)));
  ASSERT_EQ(ASSERT_RESULT(InternalStreamTables()), (std::set<TableId>{t1.table_id, t2.table_id}));
  ASSERT_OK(conn.Execute("ROLLBACK"));

  ASSERT_OK(InsertRows(conn, "t2", 1, 10));
  ASSERT_OK(InsertRows(conn, "t1", 1, 10));
  ASSERT_OK(WaitForInternalStreamTables({t1.table_id}));
  ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  ASSERT_FALSE(ASSERT_RESULT(IsTablePolled(t2.table_id)));
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t2.filter)), 0);

  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub ADD TABLE t2"));
  ASSERT_OK(InsertRows(conn, "t2", 11, 20));
  ASSERT_OK(WaitForPolling(t2, true /* polled */));
  ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, t2.filter, 11, 20)), 10);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t2.filter)), 10);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t1.filter)), 10);
}

// A table that is in the scope of a slot bound to no publication is rewritten. The table that the
// rewrite makes is polled in its place, with the rows that the rewrite copied.
TEST_P(CDCSDKCdcTableDdlModeTest, TableRewriteWithSlotWithoutPublication) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1", 1 /* num_tablets */));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  stream_id_ = ASSERT_RESULT(CreateSlotOfInternalStream("" /* publication_name */));
  ASSERT_OK(WaitForCdcSafeTimeOnAllTservers(database_oid));

  ASSERT_OK(ChangeRows(conn, "t1", 1));
  const auto old_table = ASSERT_RESULT(GetCurrentTestTable(conn, "t1"));
  ASSERT_OK(conn.Execute("ALTER TABLE t1 ADD COLUMN c SERIAL"));
  const auto new_table = ASSERT_RESULT(GetCurrentTestTable(conn, "t1"));
  ASSERT_NE(new_table.table_id, old_table.table_id);
  ASSERT_OK(ChangeRows(conn, "t1", 101));

  ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  ASSERT_OK(WaitForPolling(new_table, true /* polled */));
  ASSERT_OK(WaitForPolling(old_table, false /* polled */));
  ASSERT_EQ(
      ASSERT_RESULT(ReplayChanges(conn, new_table.filter)), ASSERT_RESULT(TableRows(conn, "t1")));
}

// Tservers are stopped and started again while slots are created and dropped and rows are
// inserted.
TEST_F(CDCSDKCdcTableScopeTest, SlotsWithTserverRestarts) {
  // To create a slot the master has the postgres of a tserver create the CDC table, and it can
  // pick a stopped tserver until it gives up on that tserver.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tserver_unresponsive_timeout_ms) = 5000 * kTimeMultiplier;
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(CreateTestTable(conn, "t2"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub2 FOR TABLE t2"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  stream_id_ = ASSERT_RESULT(CreateSlotOfInternalStream());
  ASSERT_OK(WaitForCdcSafeTimeOnAllTservers(database_oid));
  const auto t1 = ASSERT_RESULT(GetTestTable("t1"));
  const auto t2 = ASSERT_RESULT(GetTestTable("t2"));

  std::map<HybridTime, int64_t> changes_up_to;
  TestThreadHolder sampling_thread;
  StartSafeTimeSampling(
      &sampling_thread, database_oid, &changes_up_to, true /* servers_restart */);
  TestThreadHolder insert_threads;
  StartInserts(&insert_threads, "t1");
  OrderedInserts t2_inserts;
  StartOrderedInserts(&insert_threads, "t2", &t2_inserts);

  const auto tservers = RestartableTservers();
  SleepFor(2s * kTimeMultiplier);
  // The slot is created while a tserver is down: the barriers of its table are set on the
  // replicas that are there.
  StopTserver(tservers[0]);
  ASSERT_RESULT(CreateSlot("pub2", "slot2"));
  const auto slot2_start = ASSERT_RESULT(SlotStartTime(slot_id_));
  SleepFor(3s * kTimeMultiplier);
  ASSERT_OK(StartTserver(tservers[0]));
  SleepFor(3s * kTimeMultiplier);
  StopTserver(tservers[1]);
  SleepFor(3s * kTimeMultiplier);
  ASSERT_OK(StartTserver(tservers[1]));
  SleepFor(3s * kTimeMultiplier);
  insert_threads.Stop();

  const auto safe_time = ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  sampling_thread.Stop();
  ASSERT_EQ(
      ASSERT_RESULT(CountChanges(
          conn, Format("$0 AND commit_time <= $1", t1.filter, safe_time.ToUint64()))),
      ASSERT_RESULT(conn.FetchRow<int64_t>("SELECT count(*) FROM t1")));
  ASSERT_NO_FATALS(VerifyOrderedInsertsFrom(conn, "t2", t2.filter, &t2_inserts, slot2_start));
  VerifySampledSafeTimes(conn, changes_up_to);

  // A slot is dropped while a tserver is down.
  StopTserver(tservers[0]);
  ASSERT_OK(DropSlot("slot2"));
  ASSERT_OK(WaitForPolling(t2, false /* polled */));
  ASSERT_OK(StartTserver(tservers[0]));
  ASSERT_OK(WaitForInternalStreamTables({t1.table_id}));
  ASSERT_OK(InsertRows(conn, "t1", -10, -1));
  ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  ASSERT_EQ(ASSERT_RESULT(CountInserts(conn, t1.filter, -10, -1)), 10);
}

// With three masters, the leader changes while slots are created and dropped and rows are
// inserted, and goes back to masters that have led before. What is polled follows from what is
// persisted: the slots and the tables that are polled for the internal stream.
TEST_F(CDCSDKCdcTableScopeTest, SlotsAcrossMasterLeaderChanges) {
  ASSERT_OK(SetUpCluster(3 /* num_masters */));
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(CreateTestTable(conn, "t2"));
  ASSERT_OK(CreateTestTable(conn, "t3"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub2 FOR TABLE t2"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  stream_id_ = ASSERT_RESULT(CreateSlotOfInternalStream());
  ASSERT_OK(WaitForCdcSafeTimeOnAllTservers(database_oid));
  const auto t1 = ASSERT_RESULT(GetTestTable("t1"));
  const auto t2 = ASSERT_RESULT(GetTestTable("t2"));
  const auto t3 = ASSERT_RESULT(GetTestTable("t3"));

  std::map<HybridTime, int64_t> changes_up_to;
  TestThreadHolder sampling_thread;
  StartSafeTimeSampling(
      &sampling_thread, database_oid, &changes_up_to, true /* servers_restart */);
  TestThreadHolder insert_threads;
  StartInserts(&insert_threads, "t1");
  OrderedInserts t2_inserts;
  StartOrderedInserts(&insert_threads, "t2", &t2_inserts);
  OrderedInserts t3_inserts;
  StartOrderedInserts(&insert_threads, "t3", &t3_inserts);

  const auto change_leader = [&] {
    SleepFor(3s * kTimeMultiplier);
    ASSERT_OK(test_cluster()->StepDownMasterLeaderAndWaitForNewLeader());
    LOG(INFO) << "Master " << test_cluster()->LeaderMasterIdx() << " leads";
  };

  ASSERT_NO_FATALS(change_leader());
  ASSERT_RESULT(CreateSlot("pub2", "slot2"));
  const auto slot2_start = ASSERT_RESULT(SlotStartTime(slot_id_));
  ASSERT_NO_FATALS(change_leader());
  ASSERT_OK(WaitForPolling(t2, true /* polled */));
  ASSERT_NO_FATALS(change_leader());
  ASSERT_RESULT(CreateSlot("" /* publication_name */, "slot_all"));
  const auto slot_all_start = ASSERT_RESULT(SlotStartTime(slot_id_));
  ASSERT_NO_FATALS(change_leader());
  ASSERT_OK(WaitForPolling(t3, true /* polled */));
  ASSERT_OK(DropSlot("test_slot_1"));
  ASSERT_NO_FATALS(change_leader());
  ASSERT_NO_FATALS(change_leader());
  ASSERT_OK(WaitForPolling(t1, true /* polled */));
  SleepFor(3s * kTimeMultiplier);
  // Stopped before the slot that keeps t1 and t3 polled goes, so that every row of them has to be
  // there.
  insert_threads.Stop();

  const auto safe_time = ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  sampling_thread.Stop();
  // The slot without a publication kept t1 polled when the slot of its publication was dropped.
  ASSERT_EQ(
      ASSERT_RESULT(CountChanges(
          conn, Format("$0 AND commit_time <= $1", t1.filter, safe_time.ToUint64()))),
      ASSERT_RESULT(conn.FetchRow<int64_t>("SELECT count(*) FROM t1")));
  ASSERT_NO_FATALS(VerifyOrderedInsertsFrom(conn, "t2", t2.filter, &t2_inserts, slot2_start));
  ASSERT_NO_FATALS(VerifyOrderedInsertsFrom(conn, "t3", t3.filter, &t3_inserts, slot_all_start));
  VerifySampledSafeTimes(conn, changes_up_to);

  ASSERT_OK(DropSlot("slot_all"));
  ASSERT_OK(WaitForPolling(t1, false /* polled */));
  ASSERT_OK(WaitForPolling(t3, false /* polled */));
  ASSERT_NO_FATALS(change_leader());
  ASSERT_OK(WaitForInternalStreamTables({t2.table_id}));
  ASSERT_TRUE(ASSERT_RESULT(IsTablePolled(t2.table_id)));
  ASSERT_FALSE(ASSERT_RESULT(IsTablePolled(t1.table_id)));
  ASSERT_FALSE(ASSERT_RESULT(IsTablePolled(t3.table_id)));
}

// A change is written with the replica identity that its table has as of the time it commits,
// whatever the table had when it entered the stream, and however soon after an ALTER TABLE the
// change is made: its poller does not read it before the ALTER TABLE has been applied.
TEST_F(CDCSDKCdcTableScopeTest, ReplicaIdentityChanges) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  const auto t1 = ASSERT_RESULT(SetUpThreeColumnTable(conn));

  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (1, 'a', 'x')"));
  ASSERT_OK(conn.Execute("UPDATE t1 SET v = 'b' WHERE id = 1"));
  ASSERT_OK(conn.Execute("ALTER TABLE t1 REPLICA IDENTITY FULL"));
  ASSERT_OK(conn.Execute("UPDATE t1 SET v = 'c' WHERE id = 1"));
  ASSERT_OK(conn.Execute("ALTER TABLE t1 REPLICA IDENTITY DEFAULT"));
  ASSERT_OK(conn.Execute("UPDATE t1 SET v = 'd' WHERE id = 1"));
  ASSERT_OK(conn.Execute("ALTER TABLE t1 REPLICA IDENTITY CHANGE"));
  ASSERT_OK(conn.Execute("UPDATE t1 SET v = 'e' WHERE id = 1"));
  ASSERT_OK(conn.Execute("ALTER TABLE t1 REPLICA IDENTITY FULL"));
  ASSERT_OK(conn.Execute("DELETE FROM t1 WHERE id = 1"));

  ASSERT_OK(WaitForChanges(conn, 6, t1.filter));
  ASSERT_EQ(
      ASSERT_RESULT(ImagesInOrder(conn, t1.filter)),
      "I -/- a/x; U -/- b/-; U b/x c/x; U -/- d/x; U -/- e/-; D e/x -/-");
}

// The changes that a transaction makes after it has altered the replica identity are written
// with the new one, and with the old one if the transaction rolls back.
TEST_F(CDCSDKCdcTableTransactionalDdlTest, ReplicaIdentityChangeInTransaction) {
  SetHistoryReleaseTestFlags();
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_aborted_intent_cleanup_ms) = 1000;
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  const auto t1 = ASSERT_RESULT(SetUpThreeColumnTable(conn));
  const auto& tablet_id = t1.tablet_ids[0];

  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (1, 'a', 'x')"));
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("ALTER TABLE t1 REPLICA IDENTITY FULL"));
  ASSERT_OK(conn.Execute("UPDATE t1 SET v = 'b' WHERE id = 1"));
  ASSERT_OK(conn.Execute("COMMIT"));

  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("ALTER TABLE t1 REPLICA IDENTITY CHANGE"));
  ASSERT_OK(conn.Execute("UPDATE t1 SET v = 'c' WHERE id = 1"));
  ASSERT_OK(conn.Execute("ROLLBACK"));
  ASSERT_OK(conn.Execute("UPDATE t1 SET v = 'd' WHERE id = 1"));
  ASSERT_OK(WaitForChanges(conn, 3, t1.filter));
  ASSERT_NO_FATALS(VerifyHistoryStaysKept(tablet_id));

  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("ALTER TABLE t1 REPLICA IDENTITY CHANGE"));
  ASSERT_OK(conn.Execute("UPDATE t1 SET v = 'e' WHERE id = 1"));
  ASSERT_OK(conn.Execute("COMMIT"));

  ASSERT_OK(WaitForChanges(conn, 4, t1.filter));
  ASSERT_EQ(
      ASSERT_RESULT(ImagesInOrder(conn, t1.filter)),
      "I -/- a/x; U a/x b/x; U b/x d/x; U -/- e/-");
  ASSERT_OK(WaitForHistoryKept(tablet_id, false));
}

// An ALTER TABLE to a replica identity that takes before images has the tablets keep their
// history before it commits. If it rolls back, they stop once the master is done with it.
TEST_F(CDCSDKCdcTableTransactionalDdlTest, ReplicaIdentityChangeThatRollsBack) {
  SetHistoryReleaseTestFlags();
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_aborted_intent_cleanup_ms) = 1000;
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  const auto t1 = ASSERT_RESULT(SetUpThreeColumnTable(conn));
  const auto& tablet_id = t1.tablet_ids[0];
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (1, 'a', 'x')"));
  ASSERT_OK(WaitForHistoryKept(tablet_id, false));

  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("ALTER TABLE t1 REPLICA IDENTITY FULL"));
  // For as long as the transaction is open.
  ASSERT_NO_FATALS(VerifyHistoryStaysKept(tablet_id));
  ASSERT_OK(conn.Execute("ROLLBACK"));
  ASSERT_OK(WaitForHistoryKept(tablet_id, false));

  ASSERT_OK(conn.Execute("UPDATE t1 SET v = 'b' WHERE id = 1"));
  ASSERT_OK(WaitForChanges(conn, 2, t1.filter));
  ASSERT_EQ(ASSERT_RESULT(ImagesInOrder(conn, t1.filter)), "I -/- a/x; U -/- b/-");
}

// The tablets of a table keep their history from before a replica identity that takes before
// images commits, until the changes from before one that takes none are polled. Neither what
// moves the history barrier of a tablet nor a compaction takes it away in between, also when the
// replica identity goes from FULL to CHANGE and back to FULL while the poller is behind.
TEST_F(CDCSDKCdcTableScopeTest, HistoryKeptForReplicaIdentity) {
  SetHistoryReleaseTestFlags();
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  const auto t1 = ASSERT_RESULT(SetUpThreeColumnTable(conn));
  const auto& tablet_id = t1.tablet_ids[0];
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (1, 'a', 'x')"));
  ASSERT_OK(WaitForChanges(conn, 1, t1.filter));
  ASSERT_OK(WaitForHistoryKept(tablet_id, false));

  ASSERT_OK(conn.Execute("ALTER TABLE t1 REPLICA IDENTITY FULL"));
  ASSERT_NO_FATALS(VerifyHistoryStaysKept(tablet_id));

  PausePollerOf(tablet_id);
  ASSERT_OK(conn.Execute("UPDATE t1 SET v = 'b' WHERE id = 1"));
  ASSERT_OK(conn.Execute("ALTER TABLE t1 REPLICA IDENTITY CHANGE"));
  ASSERT_OK(conn.Execute("UPDATE t1 SET v = 'c' WHERE id = 1"));
  ASSERT_OK(conn.Execute("ALTER TABLE t1 REPLICA IDENTITY FULL"));
  ASSERT_OK(conn.Execute("UPDATE t1 SET v = 'd' WHERE id = 1"));
  ASSERT_OK(conn.Execute("ALTER TABLE t1 REPLICA IDENTITY CHANGE"));
  // The replica identity takes no before images now, but the changes from when it did are yet to
  // be polled.
  ASSERT_NO_FATALS(VerifyHistoryStaysKept(tablet_id));
  ASSERT_OK(test_cluster()->CompactTablets());
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t1.filter)), 1);

  ResumePollers();
  ASSERT_OK(WaitForChanges(conn, 4, t1.filter));
  ASSERT_EQ(
      ASSERT_RESULT(ImagesInOrder(conn, t1.filter)),
      "I -/- a/x; U a/x b/x; U -/- c/-; U c/x d/x");
  ASSERT_OK(WaitForHistoryKept(tablet_id, false));

  ASSERT_OK(conn.Execute("UPDATE t1 SET v = 'e' WHERE id = 1"));
  ASSERT_OK(WaitForChanges(conn, 5, t1.filter));
  ASSERT_EQ(
      ASSERT_RESULT(ImagesInOrder(conn, t1.filter)),
      "I -/- a/x; U a/x b/x; U -/- c/-; U c/x d/x; U -/- e/-");
}

// A table whose replica identity is altered while it is not polled has its history kept by the
// time it is: one that is altered before it is added to a publication, and one that is altered by
// the transaction that adds it.
TEST_F(CDCSDKCdcTableTransactionalDdlTest, ReplicaIdentityOfTableAddedToPublication) {
  SetHistoryReleaseTestFlags();
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  const auto t1 = ASSERT_RESULT(SetUpThreeColumnTable(conn));
  ASSERT_OK(CreateThreeColumnTable(conn, "t2"));
  ASSERT_OK(CreateThreeColumnTable(conn, "t3"));
  const auto t2 = ASSERT_RESULT(GetTestTable("t2"));
  const auto t3 = ASSERT_RESULT(GetTestTable("t3"));

  ASSERT_OK(conn.Execute("ALTER TABLE t2 REPLICA IDENTITY FULL"));
  for (const auto kept : ASSERT_RESULT(HistoryKept(t2.tablet_ids[0]))) {
    ASSERT_FALSE(kept);
  }
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub ADD TABLE t2"));
  ASSERT_OK(conn.Execute("INSERT INTO t2 VALUES (1, 'a', 'x')"));
  ASSERT_OK(conn.Execute("UPDATE t2 SET v = 'b' WHERE id = 1"));
  ASSERT_OK(WaitForChanges(conn, 2, t2.filter));
  ASSERT_EQ(ASSERT_RESULT(ImagesInOrder(conn, t2.filter)), "I -/- a/x; U a/x b/x");
  ASSERT_NO_FATALS(VerifyHistoryStaysKept(t2.tablet_ids[0]));

  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub ADD TABLE t3"));
  ASSERT_OK(conn.Execute("ALTER TABLE t3 REPLICA IDENTITY FULL"));
  ASSERT_OK(conn.Execute("INSERT INTO t3 VALUES (1, 'a', 'x')"));
  ASSERT_OK(conn.Execute("COMMIT"));
  ASSERT_OK(conn.Execute("UPDATE t3 SET v = 'b' WHERE id = 1"));
  ASSERT_OK(WaitForChanges(conn, 2, t3.filter));
  ASSERT_EQ(ASSERT_RESULT(ImagesInOrder(conn, t3.filter)), "I -/- a/x; U a/x b/x");
  ASSERT_NO_FATALS(VerifyHistoryStaysKept(t3.tablet_ids[0]));
}

// With NOTHING, an update is written with the columns that it left as they were, which are read
// from the row before it. So the history is kept for it too.
TEST_F(CDCSDKCdcTableScopeTest, ReplicaIdentityNothing) {
  SetHistoryReleaseTestFlags();
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateThreeColumnTable(conn, "t1"));
  // In no publication, or the table could not be updated.
  stream_id_ = ASSERT_RESULT(CreateSlotOfInternalStream(/* publication_name= */ ""));
  const auto t1 = ASSERT_RESULT(GetTestTable("t1"));
  const auto& tablet_id = t1.tablet_ids[0];

  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (1, 'a', 'x')"));
  ASSERT_OK(WaitForChanges(conn, 1, t1.filter));
  ASSERT_OK(WaitForHistoryKept(tablet_id, false));
  ASSERT_OK(conn.Execute("ALTER TABLE t1 REPLICA IDENTITY NOTHING"));
  ASSERT_NO_FATALS(VerifyHistoryStaysKept(tablet_id));

  PausePollerOf(tablet_id);
  ASSERT_OK(conn.Execute("UPDATE t1 SET v = 'b' WHERE id = 1"));
  ASSERT_OK(conn.Execute("UPDATE t1 SET v = 'c' WHERE id = 1"));
  ASSERT_OK(test_cluster()->CompactTablets());
  ResumePollers();
  ASSERT_OK(WaitForChanges(conn, 3, t1.filter));
  ASSERT_EQ(ASSERT_RESULT(ImagesInOrder(conn, t1.filter)), "I -/- a/x; U -/- b/x; U -/- c/x");
}

// The replica identities of the polled tables, and which tables keep their history, are with a
// master that takes over.
TEST_F(CDCSDKCdcTableScopeTest, ReplicaIdentityChangesAcrossMasterRestart) {
  SetHistoryReleaseTestFlags();
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  const auto t1 = ASSERT_RESULT(SetUpThreeColumnTable(conn));
  const auto& tablet_id = t1.tablet_ids[0];

  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (1, 'a', 'x')"));
  ASSERT_OK(conn.Execute("ALTER TABLE t1 REPLICA IDENTITY FULL"));
  ASSERT_OK(StopAndStartMaster(2s * kTimeMultiplier));
  ASSERT_OK(conn.Execute("UPDATE t1 SET v = 'b' WHERE id = 1"));
  ASSERT_OK(WaitForChanges(conn, 2, t1.filter));
  ASSERT_NO_FATALS(VerifyHistoryStaysKept(tablet_id));

  PausePollerOf(tablet_id);
  ASSERT_OK(conn.Execute("UPDATE t1 SET v = 'c' WHERE id = 1"));
  ASSERT_OK(conn.Execute("ALTER TABLE t1 REPLICA IDENTITY CHANGE"));
  ASSERT_OK(conn.Execute("UPDATE t1 SET v = 'd' WHERE id = 1"));
  ASSERT_OK(StopAndStartMaster(2s * kTimeMultiplier));
  // The update from before the ALTER TABLE is yet to be polled.
  ASSERT_NO_FATALS(VerifyHistoryStaysKept(tablet_id));
  ASSERT_OK(test_cluster()->CompactTablets());

  ResumePollers();
  ASSERT_OK(WaitForChanges(conn, 4, t1.filter));
  ASSERT_EQ(
      ASSERT_RESULT(ImagesInOrder(conn, t1.filter)),
      "I -/- a/x; U a/x b/x; U b/x c/x; U -/- d/-");
  ASSERT_OK(WaitForHistoryKept(tablet_id, false));
}

// A poller of a table does not read the changes that commit after the time that the changes to
// the catalog have been applied up to: until then, it is not known which replica identity they
// have to be read with.
TEST_F(CDCSDKCdcTableScopeTest, ChangesAreNotPolledPastCatalogChanges) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  const auto t1 = ASSERT_RESULT(SetUpThreeColumnTable(conn));
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (1, 'a', 'x')"));
  ASSERT_OK(WaitForChanges(conn, 1, t1.filter));

  PausePollerOf(master::kSysCatalogTabletId);
  // What the tservers have been told by now is from before this.
  SleepFor(3s * kTimeMultiplier);
  ASSERT_OK(conn.Execute("ALTER TABLE t1 REPLICA IDENTITY FULL"));
  ASSERT_OK(conn.Execute("UPDATE t1 SET v = 'b' WHERE id = 1"));
  // Nothing to wait on: the poller's safe time is held at the sys catalog poller's, and it has
  // no count of its polls, so the check is that the update is not written for a while.
  SleepFor(5s * kTimeMultiplier);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t1.filter)), 1);

  ResumePollers();
  ASSERT_OK(WaitForChanges(conn, 2, t1.filter));
  ASSERT_EQ(ASSERT_RESULT(ImagesInOrder(conn, t1.filter)), "I -/- a/x; U a/x b/x");
}

// A pass of the CDC bg task holds the lock on the internal streams for as long as it takes, sys
// catalog writes and RPCs to tablets included. While the catalog does not change, the poller of
// the sys catalog tablet is not held up by it: the changes keep getting to the CDC table, and the
// CDC safe time keeps moving.
TEST_F(CDCSDKCdcTableScopeTest, CatalogSafeTimeMovesDuringBgTaskPass) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_enable_sync_points) = true;
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_NO_FATALS(SetUpTwoTables(conn, "TABLE t1"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  const auto t1 = ASSERT_RESULT(GetTestTable("t1"));
  ASSERT_OK(InsertRows(conn, "t1", 1, 10));
  ASSERT_OK(WaitForChanges(conn, 10, t1.filter));

  std::atomic<bool> pass_held{false};
  std::atomic<bool> continue_pass{false};
  SyncPointScope sync_point;
  sync_point->SetCallBack("CdcsdkManager::RefreshCdcTableRegistry::Locked", [&](void*) {
    pass_held = true;
    while (!continue_pass) {
      SleepFor(10ms);
    }
  });
  sync_point->EnableProcessing();
  // Before the callbacks are cleared, which waits for the one that is running.
  auto continue_pass_at_exit = ScopeExit([&continue_pass] { continue_pass = true; });
  ASSERT_OK(LoggedWaitFor(
      [&] { return pass_held.load(); }, kTimeout, "Wait for a pass of the CDC bg task"));

  ASSERT_OK(InsertRows(conn, "t1", 11, 20));
  ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t1.filter)), 20);
}

// Pollers read changes again, from a cdc_state that is behind them, after leaders move off a
// tserver that stops, and after a tablet splits. They write each change under the key it had, with
// the same images: the CDC table ends up with the same rows.
TEST_F(CDCSDKCdcTableScopeTest, ChangesReadAgainKeepTheirKeys) {
  SetTabletSplitTestFlags();
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  stream_id_ = ASSERT_RESULT(CreateSlotOfInternalStream());
  ASSERT_OK(WaitForCdcSafeTimeOnAllTservers(database_oid));
  const auto t1 = ASSERT_RESULT(GetTestTable("t1"));

  // cdc_state keeps the position from before the changes, so a poller that starts over reads them
  // again.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdc_state_checkpoint_update_interval_ms) = 3600 * 1000;
  SleepFor(2s * kTimeMultiplier);
  ASSERT_OK(ChangeRows(conn, "t1", 1));
  ASSERT_OK(ChangeRows(conn, "t1", 101));
  const auto table_rows = ASSERT_RESULT(TableRows(conn, "t1"));
  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> { return VERIFY_RESULT(ReplayChanges(conn, t1.filter)) == table_rows; },
      kTimeout, "Wait for all the changes in the CDC table"));
  ASSERT_OK(WaitForCdcSafeTime(0, database_oid, Now()));
  const auto rows = ASSERT_RESULT(CdcTableRows(conn, t1.filter));

  const auto tserver_index = RestartableTservers()[0];
  StopTserver(tserver_index);
  SleepFor(5s * kTimeMultiplier);
  ASSERT_OK(StartTserver(tserver_index));
  ASSERT_OK(WaitForPollersOfCurrentTablets("t1"));
  ASSERT_OK(WaitForCdcSafeTime(0, database_oid, Now()));
  ASSERT_EQ(ASSERT_RESULT(CdcTableRows(conn, t1.filter)), rows);

  ASSERT_NO_FATALS(SplitTablet("t1", t1.tablet_ids[0], 4));
  ASSERT_OK(WaitForPollersOfCurrentTablets("t1"));
  ASSERT_OK(WaitForCdcSafeTime(0, database_oid, Now()));
  ASSERT_EQ(ASSERT_RESULT(CdcTableRows(conn, t1.filter)), rows);
}

// A GetChanges of a poller that a leader change superseded can write its older position to the
// tablet's row in cdc_state after the new poller has moved it on (not handled). The test writes
// such a position, from before some updates, back to cdc_state once the tablet has compacted away
// the history from before them, and moves the leader so that a new poller starts from it. The
// poller reads the updates again: the CDC table must end up with the same rows, before images
// included.
// Disabled: a superseded position is not handled, and the tablet stalls.
TEST_F(CDCSDKCdcTableScopeTest, DISABLED_ChangesReadAgainFromSupersededPosition) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_load_balancing) = false;
  SetHistoryReleaseTestFlags();
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1", 1 /* num_tablets */));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  stream_id_ = ASSERT_RESULT(CreateSlotOfInternalStream());
  ASSERT_OK(WaitForCdcSafeTimeOnAllTservers(database_oid));
  const auto t1 = ASSERT_RESULT(GetTestTable("t1"));
  const auto& tablet_id = t1.tablet_ids[0];
  auto cdc_state_table = MakeCDCStateTable(test_client());

  ASSERT_OK(InsertRows(conn, "t1", 1, 10));
  ASSERT_OK(WaitForChanges(conn, 10, t1.filter));
  ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  const auto superseded = ASSERT_RESULT(cdc_state_table.TryFetchEntry(
      {tablet_id, stream_id_},
      CDCStateTableEntrySelector().IncludeCheckpoint().IncludeCDCSDKSafeTime()));
  ASSERT_TRUE(superseded.has_value());
  LOG(INFO) << "Position to go back to: " << superseded->ToString();

  ASSERT_OK(conn.Execute("UPDATE t1 SET v = 'b'"));
  ASSERT_OK(conn.Execute("UPDATE t1 SET v = 'c' WHERE id <= 5"));
  ASSERT_OK(conn.Execute("DELETE FROM t1 WHERE id > 8"));
  const auto after_changes = Now();
  ASSERT_OK(WaitForChanges(conn, 27, t1.filter));
  ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  const auto rows_filter = Format("$0 AND commit_time <= $1", t1.filter, after_changes.ToUint64());
  const auto rows = ASSERT_RESULT(CdcTableRows(conn, rows_filter));
  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> {
        return std::ranges::all_of(
            VERIFY_RESULT(HistoryBarriers(tablet_id)),
            [&](const auto& barrier) { return barrier.is_valid() && barrier > after_changes; });
      },
      kTimeout, "Wait for the history barriers to pass the changes"));
  ASSERT_OK(test_cluster()->CompactTablets());

  // The superseded write. The poller would write over it before the leader moves.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdc_state_checkpoint_update_interval_ms) = 3600 * 1000;
  SleepFor(2s * kTimeMultiplier);
  ASSERT_OK(cdc_state_table.UpdateEntries({*superseded}));
  google::protobuf::RepeatedPtrField<master::TabletLocationsPB> tablets;
  ASSERT_OK(test_client()->GetTablets(
      ASSERT_RESULT(GetTable(&test_cluster_, test_namespace_name, "t1")), 0, &tablets, nullptr));
  size_t leader_index = 0;
  size_t follower_index = 0;
  GetTabletLeaderAndAnyFollowerIndex(tablets, &leader_index, &follower_index);
  ASSERT_NO_FATALS(StartYbAdminClient());
  ASSERT_OK(StepDownLeader(follower_index, tablet_id));

  // The new poller has read the changes again once it has gone past them.
  ASSERT_OK(conn.Execute("UPDATE t1 SET v = 'd' WHERE id = 1"));
  ASSERT_OK(WaitForChanges(conn, 28, t1.filter));
  ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  ASSERT_EQ(ASSERT_RESULT(CdcTableRows(conn, rows_filter)), rows);
  ASSERT_EQ(
      ASSERT_RESULT(ChangesByValues(conn, t1.filter)),
      "D, b, -, 2; I, -, a, 10; U, a, b, 10; U, b, c, 5; U, c, d, 1");
}

}  // namespace yb::cdc
