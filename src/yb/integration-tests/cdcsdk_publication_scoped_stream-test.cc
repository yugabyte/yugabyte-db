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

#include <atomic>
#include <optional>

#include <gtest/gtest.h>

#include "yb/cdc/cdc_state_table.h"

#include "yb/gutil/dynamic_annotations.h"
#include "yb/integration-tests/cdcsdk_ysql_test_base.h"

#include "yb/master/catalog_manager.h"
#include "yb/master/master.h"

#include "yb/tablet/tablet_peer.h"

#include "yb/util/countdown_latch.h"
#include "yb/util/logging_test_util.h"
#include "yb/util/scope_exit.h"
#include "yb/util/sync_point.h"
#include "yb/util/test_macros.h"
#include "yb/util/test_thread_holder.h"

DECLARE_bool(TEST_cdcsdk_enable_publication_scoped_replication_slots);
DECLARE_bool(enable_object_locking_for_table_locks);
DECLARE_bool(ysql_enable_concurrent_ddl);
DECLARE_bool(ysql_yb_ddl_transaction_block_enabled);
DECLARE_bool(TEST_cdcsdk_fail_publication_ddl_catalog_check);
DECLARE_int32(TEST_cdcsdk_publication_ddl_delay_before_awaiting_commit_ms);
DECLARE_int32(cdcsdk_publication_ddl_catalog_check_retry_interval_ms);
DECLARE_uint32(cdcsdk_publication_dropped_tables_cleanup_interval_secs);
DECLARE_bool(report_ysql_ddl_txn_status_to_master);

namespace yb {
namespace cdc {

void CDCSDKYsqlTest::TestPublicationsBoundStreamsAcrossMasterRestart(
    bool bind_to_all_tables_pub) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdcsdk_enable_publication_scoped_replication_slots) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_yb_enable_cdc_consistent_snapshot_streams) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_catalog_manager_bg_task_wait_ms) = 100;
  ASSERT_OK(SetUpWithParams(1 /* replication_factor */, 1 /* num_masters */));

  auto table1 = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test1"));
  auto table2 = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test2"));

  const std::string publication_name = bind_to_all_tables_pub ? "pub_all" : "pub1";
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(conn.Execute(
      bind_to_all_tables_pub ? "CREATE PUBLICATION pub_all FOR ALL TABLES"
                             : "CREATE PUBLICATION pub1 FOR TABLE test1"));

  auto bound_stream_id = ASSERT_RESULT(CreateConsistentSnapshotStreamWithReplicationSlot(
      "rs_bound", CDCSDKSnapshotOption::EXPORT_SNAPSHOT, false /* verify_snapshot_name */,
      test_namespace_name, publication_name));

  std::unordered_set<std::string> expected_table_ids = {table1.table_id()};
  if (bind_to_all_tables_pub) {
    expected_table_ids.insert(table2.table_id());
  }

  auto verify_stream_metadata = [&]() {
    VerifyTablesInStreamMetadata(
        bound_stream_id, expected_table_ids,
        "The bound stream must contain only the publication's member tables");
  };
  auto verify_bindings = [&]() {
    auto& cm = test_cluster()->mini_master()->catalog_manager_impl();
    auto bound_info = ASSERT_RESULT(cm.GetXReplStreamInfo(bound_stream_id));
    ASSERT_TRUE(bound_info->IsCdcsdkYsqlPublicationsBoundStream());
    ASSERT_EQ(bound_info->GetCdcsdkYsqlBoundPublicationName(), publication_name);
    ASSERT_EQ(bound_info->CdcsdkYsqlIncludesNewTables(), bind_to_all_tables_pub);
  };
  verify_stream_metadata();
  verify_bindings();

  // cdc_state entries follow the same restriction.
  google::protobuf::RepeatedPtrField<master::TabletLocationsPB> tablets;
  ASSERT_OK(test_client()->GetTablets(table1, 0, &tablets, /* partition_list_version */ nullptr));
  std::unordered_set<TabletId> expected_tablets = {kCDCSDKSlotEntryTabletId};
  for (const auto& tablet : tablets) {
    expected_tablets.insert(tablet.tablet_id());
  }
  if (bind_to_all_tables_pub) {
    ASSERT_OK(test_client()->GetTablets(table2, 0, &tablets, /* partition_list_version */ nullptr));
    for (const auto& tablet : tablets) {
      expected_tablets.insert(tablet.tablet_id());
    }
  }
  CheckTabletsInCDCStateTable(
      expected_tablets, test_client(), bound_stream_id,
      "cdc_state rows for the bound stream don't match");

  // Retention barriers are set on the member tables' tablets only.
  auto tablet_has_retention_barriers = [&](const client::YBTableName& table) -> Result<bool> {
    google::protobuf::RepeatedPtrField<master::TabletLocationsPB> table_tablets;
    RETURN_NOT_OK(
        test_client()->GetTablets(table, 0, &table_tablets, /* partition_list_version */ nullptr));
    SCHECK_EQ(table_tablets.size(), 1, IllegalState, "expected 1 tablet");
    for (const auto& peer : test_cluster()->GetTabletPeers(0)) {
      if (peer->tablet_id() == table_tablets[0].tablet_id()) {
        return peer->cdc_sdk_min_checkpoint_op_id() != OpId::Invalid();
      }
    }
    return STATUS(NotFound, "tablet peer not found");
  };
  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> { return tablet_has_retention_barriers(table1); },
      MonoDelta::FromSeconds(60), "Retention barriers not set on test1"));
  if (bind_to_all_tables_pub) {
    ASSERT_OK(WaitFor(
        [&]() -> Result<bool> { return tablet_has_retention_barriers(table2); },
        MonoDelta::FromSeconds(60), "Retention barriers not set on test2"));
  } else {
    // test2 is not a member of the publication, so no stream retains it.
    ASSERT_FALSE(ASSERT_RESULT(tablet_has_retention_barriers(table2)));
  }

  // Restart the master and give the stream loader's scans and the dynamic-table bg task a few
  // cycles: they must not add test2 to a stream bound to a publication that test2 is not in.
  ASSERT_OK(test_cluster()->mini_master()->Restart());
  ASSERT_OK(test_cluster()->WaitForAllTabletServers());
  SleepFor(MonoDelta::FromSeconds(5 * kTimeMultiplier));

  verify_stream_metadata();
  verify_bindings();
}

TEST_F(CDCSDKYsqlTest, TestAllTablesPublicationBoundStreamsAcrossMasterRestart) {
  TestPublicationsBoundStreamsAcrossMasterRestart(true /* bind_to_all_tables_pub */);
}

TEST_F(CDCSDKYsqlTest, TestTargetedPublicationBoundStreamsAcrossMasterRestart) {
  TestPublicationsBoundStreamsAcrossMasterRestart(false /* bind_to_all_tables_pub */);
}

TEST_F(CDCSDKYsqlTest, TestSlotWithoutPublicationInDatabaseWithoutPublications) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdcsdk_enable_publication_scoped_replication_slots) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_yb_enable_cdc_consistent_snapshot_streams) = true;
  ASSERT_OK(SetUpWithParams(1 /* replication_factor */, 1 /* num_masters */));

  auto table = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test1"));

  auto stream_id = ASSERT_RESULT(CreateConsistentSnapshotStreamWithReplicationSlot("rs_no_pub"));

  auto stream_info = ASSERT_RESULT(
      test_cluster()->mini_master()->catalog_manager_impl().GetXReplStreamInfo(stream_id));
  ASSERT_FALSE(stream_info->IsCdcsdkYsqlPublicationsBoundStream());
  ASSERT_TRUE(stream_info->GetCdcsdkYsqlBoundPublicationName().empty());

  VerifyTablesInStreamMetadata(
      stream_id, {table.table_id()}, "The stream must contain test1");

  auto expected_tablets = ListTabletIdsForTable(test_cluster(), table.table_id());
  expected_tablets.insert(kCDCSDKSlotEntryTabletId);
  CheckTabletsInCDCStateTable(
      expected_tablets, test_client(), stream_id, "cdc_state rows for the stream don't match");

  google::protobuf::RepeatedPtrField<master::TabletLocationsPB> tablets;
  ASSERT_OK(test_client()->GetTablets(table, 0, &tablets, /* partition_list_version */ nullptr));
  ASSERT_EQ(tablets.size(), 1);
  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        for (const auto& peer : test_cluster()->GetTabletPeers(0)) {
          if (peer->tablet_id() == tablets[0].tablet_id()) {
            return peer->cdc_sdk_min_checkpoint_op_id() != OpId::Invalid();
          }
        }
        return false;
      },
      MonoDelta::FromSeconds(60), "Retention barriers not set on test1"));
}

TEST_F(CDCSDKYsqlTest, TestSlotWithoutPublicationIgnoresPublications) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdcsdk_enable_publication_scoped_replication_slots) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_yb_enable_cdc_consistent_snapshot_streams) = true;
  ASSERT_OK(SetUpWithParams(1 /* replication_factor */, 1 /* num_masters */));

  auto table1 = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test1"));
  auto table2 = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test2"));
  auto table3 = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test3"));

  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub1 FOR TABLE test1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub2 FOR TABLE test2"));

  auto stream_id = ASSERT_RESULT(CreateConsistentSnapshotStreamWithReplicationSlot("rs_no_pub"));

  auto stream_info = ASSERT_RESULT(
      test_cluster()->mini_master()->catalog_manager_impl().GetXReplStreamInfo(stream_id));
  ASSERT_FALSE(stream_info->IsCdcsdkYsqlPublicationsBoundStream());
  ASSERT_TRUE(stream_info->GetCdcsdkYsqlBoundPublicationName().empty());

  VerifyTablesInStreamMetadata(
      stream_id, {table1.table_id(), table2.table_id(), table3.table_id()},
      "The stream must contain every table of the database");

  std::unordered_set<TabletId> expected_tablets = {kCDCSDKSlotEntryTabletId};
  for (const auto& table : {table1, table2, table3}) {
    expected_tablets.merge(ListTabletIdsForTable(test_cluster(), table.table_id()));
  }
  CheckTabletsInCDCStateTable(
      expected_tablets, test_client(), stream_id, "cdc_state rows for the stream don't match");

  auto tablet_has_retention_barriers = [&](const client::YBTableName& table) -> Result<bool> {
    google::protobuf::RepeatedPtrField<master::TabletLocationsPB> table_tablets;
    RETURN_NOT_OK(
        test_client()->GetTablets(table, 0, &table_tablets, /* partition_list_version */ nullptr));
    SCHECK_EQ(table_tablets.size(), 1, IllegalState, "expected 1 tablet");
    for (const auto& peer : test_cluster()->GetTabletPeers(0)) {
      if (peer->tablet_id() == table_tablets[0].tablet_id()) {
        return peer->cdc_sdk_min_checkpoint_op_id() != OpId::Invalid();
      }
    }
    return STATUS(NotFound, "tablet peer not found");
  };
  for (const auto& table : {table1, table2, table3}) {
    ASSERT_OK(WaitFor(
        [&]() -> Result<bool> { return tablet_has_retention_barriers(table); },
        MonoDelta::FromSeconds(60),
        Format("Retention barriers not set on $0", table.table_name())));
  }
}

TEST_F(CDCSDKYsqlTest, TestAllTablesPublicationBoundStreamWithTableCreatedDuringSlotCreation) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdcsdk_enable_publication_scoped_replication_slots) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_yb_enable_cdc_consistent_snapshot_streams) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_catalog_manager_bg_task_wait_ms) = 100;
  ASSERT_OK(SetUpWithParams(1 /* replication_factor */, 1 /* num_masters */));

  auto table1 = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test1"));
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub_all FOR ALL TABLES"));

  // Pause the slot creation in the master after PG has resolved pub_all, and meanwhile create test2
  // and let the dynamic-table background task handle it before the stream exists.
  std::atomic<bool> stream_creation_paused{false};
  std::atomic<bool> resume_stream_creation{false};
  SyncPoint::GetInstance()->SetCallBack("CreateNewCDCStreamForNamespace::Start", [&](void*) {
    stream_creation_paused = true;
    while (!resume_stream_creation) {
      SleepFor(MonoDelta::FromMilliseconds(10));
    }
  });
  SyncPoint::GetInstance()->EnableProcessing();

  std::optional<Result<xrepl::StreamId>> stream_id_result;
  std::thread slot_creator([&]() {
    stream_id_result = CreateConsistentSnapshotStreamWithReplicationSlot(
        "rs_bound", CDCSDKSnapshotOption::EXPORT_SNAPSHOT, false /* verify_snapshot_name */,
        test_namespace_name, "pub_all");
  });
  auto cleanup = ScopeExit([&]() {
    resume_stream_creation = true;
    if (slot_creator.joinable()) {
      slot_creator.join();
    }
    SyncPoint::GetInstance()->DisableProcessing();
    SyncPoint::GetInstance()->ClearAllCallBacks();
  });
  ASSERT_OK(WaitFor(
      [&]() { return stream_creation_paused.load(); }, MonoDelta::FromSeconds(30),
      "Slot creation did not reach the master"));

  auto table2 = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test2"));
  SleepFor(MonoDelta::FromSeconds(2 * kTimeMultiplier));
  resume_stream_creation = true;
  slot_creator.join();
  auto stream_id = ASSERT_RESULT(std::move(*stream_id_result));

  // Like a regular stream, the stream starts with every eligible table.
  VerifyTablesInStreamMetadata(
      stream_id, {table1.table_id(), table2.table_id()},
      "The stream bound to the ALL TABLES publication must contain test1 and test2");
}

TEST_F(CDCSDKYsqlTest, TestDynamicTableAdditionOnPublicationBoundStreams) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdcsdk_enable_publication_scoped_replication_slots) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_yb_enable_cdc_consistent_snapshot_streams) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_catalog_manager_bg_task_wait_ms) = 100;
  ASSERT_OK(SetUpWithParams(1 /* replication_factor */, 1 /* num_masters */));

  auto table1 = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test1"));
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub1 FOR TABLE test1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub_all FOR ALL TABLES"));

  // A tablet's retention barriers serve all the streams of the namespace. To see that the stream
  // bound to pub1 sets none on test2, which is not a member of pub1, it must be the only stream
  // when test2 is created.
  auto targeted_stream_id = ASSERT_RESULT(CreateConsistentSnapshotStreamWithReplicationSlot(
      "rs_pub1", CDCSDKSnapshotOption::EXPORT_SNAPSHOT, false /* verify_snapshot_name */,
      test_namespace_name, "pub1"));
  auto table2 = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test2"));
  ASSERT_NO_FATALS(VerifyCDCSDKRetentionBarriers(table1.table_id(), true /* expected */));
  ASSERT_NO_FATALS(VerifyCDCSDKRetentionBarriers(table2.table_id(), false /* expected */));

  // A regular stream and the stream bound to the FOR ALL TABLES publication take test3.
  auto regular_stream_id =
      ASSERT_RESULT(CreateConsistentSnapshotStreamWithReplicationSlot("rs_regular"));
  auto all_tables_stream_id = ASSERT_RESULT(CreateConsistentSnapshotStreamWithReplicationSlot(
      "rs_pub_all", CDCSDKSnapshotOption::EXPORT_SNAPSHOT, false /* verify_snapshot_name */,
      test_namespace_name, "pub_all"));
  auto table3 = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test3"));
  ASSERT_NO_FATALS(VerifyCDCSDKRetentionBarriers(table3.table_id(), true /* expected */));

  auto test1_tablets = ListTabletIdsForTable(test_cluster(), table1.table_id());
  test1_tablets.insert(kCDCSDKSlotEntryTabletId);
  auto all_tablets = test1_tablets;
  all_tablets.merge(ListTabletIdsForTable(test_cluster(), table2.table_id()));
  all_tablets.merge(ListTabletIdsForTable(test_cluster(), table3.table_id()));
  for (const auto& stream_id : {regular_stream_id, all_tables_stream_id}) {
    VerifyTablesInStreamMetadata(
        stream_id, {table1.table_id(), table2.table_id(), table3.table_id()},
        "test3 not added to the stream");
    CheckTabletsInCDCStateTable(
        all_tablets, test_client(), stream_id, "cdc_state rows for the stream don't match");
  }

  // The stream bound to pub1 takes neither test2 nor test3. The background task pass that added
  // test3 to the other streams has evaluated this stream too.
  VerifyTablesInStreamMetadata(
      targeted_stream_id, {table1.table_id()},
      "test2 or test3 wrongly added to the stream bound to pub1");
  CheckTabletsInCDCStateTable(
      test1_tablets, test_client(), targeted_stream_id,
      "cdc_state rows for the stream bound to pub1 don't match");
}

// The master leader changes while the master RPC is paused at a sync point. If the record is not
// AWAITING_COMMIT yet, the DDL fails and the new leader undoes what the RPC did, but only once the
// DDL's transaction has ended: through the tserver's abort report or, with the report off, through
// the verification task. If the record is AWAITING_COMMIT, the DDL commits and the new leader keeps
// the RPC's work.
TEST_F(CDCSDKYsqlTest, TestAlterPublicationAddTableDuringMasterLeaderChange) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdcsdk_enable_publication_scoped_replication_slots) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_yb_enable_cdc_consistent_snapshot_streams) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_catalog_manager_bg_task_wait_ms) = 100;
  ASSERT_OK(SetUpWithParams(1 /* replication_factor */, 3 /* num_masters */, false));

  auto table1 = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test1"));
  auto table2 = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test2"));
  auto table3 = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test3"));
  auto table4 = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test4"));

  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub1 FOR TABLE test1"));
  auto stream_id = ASSERT_RESULT(CreateConsistentSnapshotStreamWithReplicationSlot(
      "rs1", CDCSDKSnapshotOption::EXPORT_SNAPSHOT, false /* verify_snapshot_name */,
      test_namespace_name, "pub1"));

  auto cdc_state_tablets = [this](const std::unordered_set<TableId>& table_ids) {
    std::unordered_set<TabletId> tablet_ids = {kCDCSDKSlotEntryTabletId};
    for (const auto& table_id : table_ids) {
      tablet_ids.merge(ListTabletIdsForTable(test_cluster(), table_id));
    }
    return tablet_ids;
  };

  struct LeaderChangeCase {
    std::string sync_point;
    client::YBTableName table;
    bool ddl_commits;
    bool report_txn_status;
    // A master log line that only the expected path writes. Empty if both paths can.
    std::string evidence;
  };
  const std::vector<LeaderChangeCase> cases = {
      {"AlterPublicationModifyTables::BeforeAwaitingCommit", table2, false /* ddl_commits */,
       true /* report_txn_status */, ""},
      {"AlterPublicationModifyTables::AfterAwaitingCommit", table3, true /* ddl_commits */,
       true /* report_txn_status */, ""},
      {"AlterPublicationModifyTables::BeforeAwaitingCommit", table4, false /* ddl_commits */,
       false /* report_txn_status */, "aborted according to the catalog"}};

  std::unordered_set<TableId> expected_table_ids = {table1.table_id()};
  for (const auto& test_case : cases) {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_report_ysql_ddl_txn_status_to_master) =
        test_case.report_txn_status;
    std::optional<StringWaiterLogSink> expected_path;
    if (!test_case.evidence.empty()) {
      expected_path.emplace(test_case.evidence);
    }

    // Hold the RPC at the sync point until the master leader has changed.
    CountDownLatch rpc_paused(1);
    CountDownLatch leader_changed(1);
    SyncPoint::GetInstance()->SetCallBack(
        test_case.sync_point, [&rpc_paused, &leader_changed](void*) {
          rpc_paused.CountDown();
          leader_changed.Wait();
        });
    SyncPoint::GetInstance()->EnableProcessing();

    Status ddl_status;
    std::thread ddl_thread([this, &ddl_status, &test_case] {
      ddl_status = [this, &test_case]() -> Status {
        auto ddl_conn = VERIFY_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
        return ddl_conn.ExecuteFormat(
            "ALTER PUBLICATION pub1 ADD TABLE $0", test_case.table.table_name());
      }();
    });

    ASSERT_TRUE(rpc_paused.WaitFor(MonoDelta::FromSeconds(60 * kTimeMultiplier)));
    auto table_ids_with_new_table = expected_table_ids;
    table_ids_with_new_table.insert(test_case.table.table_id());
    CheckTabletsInCDCStateTable(
        cdc_state_tablets(table_ids_with_new_table), test_client(), stream_id,
        Format("$0 was not added to the stream before the DDL committed",
               test_case.table.table_name()));
    ASSERT_OK(test_cluster_.mini_cluster_->StepDownMasterLeader());

    // The DDL's transaction is still open, because PG waits on the paused RPC. Give the new leader
    // time to load and run the CDC background task: it must not undo the DDL yet.
    auto* new_leader = ASSERT_RESULT(test_cluster_.mini_cluster_->GetLeaderMiniMaster());
    ASSERT_OK(new_leader->master()->WaitUntilCatalogManagerIsLeaderAndReadyForTests());
    SleepFor(MonoDelta::FromSeconds(1 * kTimeMultiplier));
    CheckTabletsInCDCStateTable(
        cdc_state_tablets(table_ids_with_new_table), test_client(), stream_id,
        Format("$0 was removed from the stream before the DDL's transaction ended",
               test_case.table.table_name()));
    leader_changed.CountDown();

    ddl_thread.join();
    SyncPoint::GetInstance()->DisableProcessing();
    SyncPoint::GetInstance()->ClearAllCallBacks();
    if (test_case.ddl_commits) {
      ASSERT_OK(ddl_status);
      expected_table_ids.insert(test_case.table.table_id());
    } else {
      ASSERT_NOK(ddl_status);
    }
    if (expected_path) {
      ASSERT_OK(expected_path->WaitFor(MonoDelta::FromSeconds(30 * kTimeMultiplier)));
    }

    const auto context = Format(
        "after the master leader changed at $0 while adding $1", test_case.sync_point,
        test_case.table.table_name());
    CheckTabletsInCDCStateTable(
        cdc_state_tablets(expected_table_ids), test_client(), stream_id,
        "cdc_state rows don't match " + context);
    VerifyTablesInStreamMetadata(
        stream_id, expected_table_ids, "Stream tables don't match " + context);
  }
}

// PG gives up on a slow master RPC and aborts the DDL. With the tserver's abort report on, the
// abort reaches the master while the RPC still owns the record, so the abort mark makes the RPC
// fail. With the report off, the RPC answers OK to nobody and the poller finds the abort. Either
// way the added table is removed again before PG's abort returns, and the publication is unlocked.
TEST_F(CDCSDKYsqlTest, TestAlterPublicationAddTableTimedOut) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdcsdk_enable_publication_scoped_replication_slots) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_yb_enable_cdc_consistent_snapshot_streams) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_catalog_manager_bg_task_wait_ms) = 100;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_ddl_rpc_timeout_sec) = 30 * kTimeMultiplier;
  ASSERT_OK(SetUpWithParams(1 /* replication_factor */, 1 /* num_masters */, false));

  auto table1 = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test1"));
  auto table2 = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test2"));
  auto table3 = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test3"));
  auto table4 = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test4"));

  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub1 FOR TABLE test1"));
  auto stream_id = ASSERT_RESULT(CreateConsistentSnapshotStreamWithReplicationSlot(
      "rs1", CDCSDKSnapshotOption::EXPORT_SNAPSHOT, false /* verify_snapshot_name */,
      test_namespace_name, "pub1"));

  auto test1_tablets = ListTabletIdsForTable(test_cluster(), table1.table_id());
  test1_tablets.insert(kCDCSDKSlotEntryTabletId);

  struct TimeoutCase {
    bool report_txn_status;
    client::YBTableName table;
    // A master log line that only the expected path writes.
    std::string evidence;
  };
  const std::vector<TimeoutCase> cases = {
      {true /* report_txn_status */, table2, "was aborted while the DDL was being applied"},
      {false /* report_txn_status */, table3, "aborted according to the catalog"}};

  for (const auto& test_case : cases) {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_report_ysql_ddl_txn_status_to_master) =
        test_case.report_txn_status;
    StringWaiterLogSink expected_path(test_case.evidence);

    // Outlast PG's deadline by enough for the abort to arrive while the RPC is still asleep.
    ANNOTATE_UNPROTECTED_WRITE(
        FLAGS_TEST_cdcsdk_publication_ddl_delay_before_awaiting_commit_ms) =
        (FLAGS_ysql_ddl_rpc_timeout_sec + 10) * 1000;
    ASSERT_NOK(conn.ExecuteFormat(
        "ALTER PUBLICATION pub1 ADD TABLE $0", test_case.table.table_name()));
    ANNOTATE_UNPROTECTED_WRITE(
        FLAGS_TEST_cdcsdk_publication_ddl_delay_before_awaiting_commit_ms) = 0;

    const auto context = Format(
        "after adding $0 timed out with report_ysql_ddl_txn_status_to_master=$1",
        test_case.table.table_name(), test_case.report_txn_status);
    ASSERT_OK(expected_path.WaitFor(MonoDelta::FromSeconds(30 * kTimeMultiplier)));
    VerifyTablesInStreamMetadata(
        stream_id, {table1.table_id()}, "Stream tables don't match " + context);
    CheckTabletsInCDCStateTable(
        test1_tablets, test_client(), stream_id, "cdc_state rows don't match " + context);
  }

  // The undo unlocked pub1, so it takes the next DDL straight away.
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub1 ADD TABLE test4"));
  VerifyTablesInStreamMetadata(
      stream_id, {table1.table_id(), table4.table_id()},
      "The stream does not hold exactly test1 and test4");
  auto expected_tablets = test1_tablets;
  expected_tablets.merge(ListTabletIdsForTable(test_cluster(), table4.table_id()));
  CheckTabletsInCDCStateTable(
      expected_tablets, test_client(), stream_id, "cdc_state rows do not match test1 and test4");
}

// With the tserver's commit report off, only the master's poll of the transaction can resolve the
// DDL: it must find the commit, keep the added table and unlock the publication. A failing catalog
// check must not end the poll: it is retried until it succeeds.
TEST_F(CDCSDKYsqlTest, TestAlterPublicationAddTableCommitFoundByPoller) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdcsdk_enable_publication_scoped_replication_slots) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_yb_enable_cdc_consistent_snapshot_streams) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_catalog_manager_bg_task_wait_ms) = 100;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdcsdk_publication_ddl_catalog_check_retry_interval_ms) = 500;
  ASSERT_OK(SetUpWithParams(1 /* replication_factor */, 1 /* num_masters */, false));

  auto table1 = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test1"));
  auto table2 = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test2"));
  auto table3 = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test3"));

  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub1 FOR TABLE test1"));
  auto stream_id = ASSERT_RESULT(CreateConsistentSnapshotStreamWithReplicationSlot(
      "rs1", CDCSDKSnapshotOption::EXPORT_SNAPSHOT, false /* verify_snapshot_name */,
      test_namespace_name, "pub1"));

  // From here on only the poller can resolve a publication DDL, and only it logs this line. Its
  // catalog check fails until the thread below lets it succeed.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_report_ysql_ddl_txn_status_to_master) = false;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdcsdk_fail_publication_ddl_catalog_check) = true;
  StringWaiterLogSink check_failed("Catalog check of publication DDL");
  StringWaiterLogSink poller_found_commit("committed according to the catalog");
  TestThreadHolder thread_holder;
  thread_holder.AddThreadFunctor([&check_failed] {
    ASSERT_OK(check_failed.WaitFor(MonoDelta::FromSeconds(30 * kTimeMultiplier)));
    // Let a few more checks fail.
    SleepFor(MonoDelta::FromSeconds(3));
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdcsdk_fail_publication_ddl_catalog_check) = false;
  });
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub1 ADD TABLE test2"));
  thread_holder.JoinAll();
  ASSERT_OK(poller_found_commit.WaitFor(MonoDelta::FromSeconds(30 * kTimeMultiplier)));

  // A DDL that only drops a table is found committed by the table being gone from the publication.
  StringWaiterLogSink poller_found_drop_commit("committed according to the catalog");
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub1 DROP TABLE test1"));
  ASSERT_OK(poller_found_drop_commit.WaitFor(MonoDelta::FromSeconds(30 * kTimeMultiplier)));
  ASSERT_TRUE(
      ASSERT_RESULT(GetPendingCleanupTimeOfPublicationDroppedTable(stream_id, table1)).is_valid());

  // The poller's resolution deleted the record, so pub1 takes the next DDL.
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub1 ADD TABLE test3"));
  // It saved the time test2 was added to pub1 before deleting the record.
  ASSERT_TRUE(ASSERT_RESULT(GetTimeTableLastAddedToPublication(table2, "pub1")).is_valid());

  VerifyTablesInStreamMetadata(
      stream_id, {table1.table_id(), table2.table_id(), table3.table_id()},
      "The committed tables are not all in the stream");
  auto expected_tablets = ListTabletIdsForTable(test_cluster(), table1.table_id());
  expected_tablets.merge(ListTabletIdsForTable(test_cluster(), table2.table_id()));
  expected_tablets.merge(ListTabletIdsForTable(test_cluster(), table3.table_id()));
  expected_tablets.insert(kCDCSDKSlotEntryTabletId);
  CheckTabletsInCDCStateTable(
      expected_tablets, test_client(), stream_id,
      "cdc_state rows of the committed tables are missing");
}

// With transactional DDL blocks, one block can add tables to several publications, one statement
// per publication, and the slots get them at COMMIT. A second statement adding tables to the same
// publication fails, and the rollback takes the first statement's tables back out.
TEST_F(CDCSDKYsqlTest, TestAlterPublicationAddTableInTransactionBlock) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdcsdk_enable_publication_scoped_replication_slots) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_yb_enable_cdc_consistent_snapshot_streams) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_yb_ddl_transaction_block_enabled) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_object_locking_for_table_locks) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_concurrent_ddl) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_catalog_manager_bg_task_wait_ms) = 100;
  ASSERT_OK(SetUpWithParams(1 /* replication_factor */, 1 /* num_masters */, false));

  auto table1 = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test1"));
  auto table2 = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test2"));
  auto table3 = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test3"));
  auto table4 = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test4"));
  ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test5"));
  ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test6"));

  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub1 FOR TABLE test1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub2 FOR TABLE test2"));
  auto stream_id1 = ASSERT_RESULT(CreateConsistentSnapshotStreamWithReplicationSlot(
      "rs1", CDCSDKSnapshotOption::EXPORT_SNAPSHOT, false /* verify_snapshot_name */,
      test_namespace_name, "pub1"));
  auto stream_id2 = ASSERT_RESULT(CreateConsistentSnapshotStreamWithReplicationSlot(
      "rs2", CDCSDKSnapshotOption::EXPORT_SNAPSHOT, false /* verify_snapshot_name */,
      test_namespace_name, "pub2"));

  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub1 ADD TABLE test3"));
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub2 ADD TABLE test4"));
  ASSERT_OK(conn.Execute("COMMIT"));

  auto stream1_tablets = ListTabletIdsForTable(test_cluster(), table1.table_id());
  stream1_tablets.merge(ListTabletIdsForTable(test_cluster(), table3.table_id()));
  stream1_tablets.insert(kCDCSDKSlotEntryTabletId);
  auto stream2_tablets = ListTabletIdsForTable(test_cluster(), table2.table_id());
  stream2_tablets.merge(ListTabletIdsForTable(test_cluster(), table4.table_id()));
  stream2_tablets.insert(kCDCSDKSlotEntryTabletId);
  VerifyTablesInStreamMetadata(
      stream_id1, {table1.table_id(), table3.table_id()}, "test3 is not in the stream of pub1");
  VerifyTablesInStreamMetadata(
      stream_id2, {table2.table_id(), table4.table_id()}, "test4 is not in the stream of pub2");
  CheckTabletsInCDCStateTable(
      stream1_tablets, test_client(), stream_id1, "cdc_state rows of pub1's stream");
  CheckTabletsInCDCStateTable(
      stream2_tablets, test_client(), stream_id2, "cdc_state rows of pub2's stream");

  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub1 ADD TABLE test5"));
  auto status = conn.Execute("ALTER PUBLICATION pub1 ADD TABLE test6");
  ASSERT_NOK(status);
  ASSERT_STR_CONTAINS(status.ToString(), "can be changed only once per transaction");
  ASSERT_OK(conn.Execute("ROLLBACK"));

  VerifyTablesInStreamMetadata(
      stream_id1, {table1.table_id(), table3.table_id()},
      "The rolled back test5 is still in the stream of pub1");
  CheckTabletsInCDCStateTable(
      stream1_tablets, test_client(), stream_id1,
      "cdc_state rows of the rolled back test5 are still there");

  // A later DROP is refused too, although it adds no table.
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub1 ADD TABLE test5"));
  status = conn.Execute("ALTER PUBLICATION pub1 DROP TABLE test5");
  ASSERT_NOK(status);
  ASSERT_STR_CONTAINS(status.ToString(), "can be changed only once per transaction");
  ASSERT_OK(conn.Execute("ROLLBACK"));
}

// A committed ALTER PUBLICATION ... ADD TABLE saves on every table the time it was added to the
// publication, and a committed ALTER PUBLICATION ... DROP TABLE saves a pending cleanup of the
// table in the bound slot's stream. An aborted one, or one on a publication with no bound slot,
// saves none.
TEST_F(CDCSDKYsqlTest, TestAlterPublicationSavesTableAddAndDropTimes) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdcsdk_enable_publication_scoped_replication_slots) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_yb_enable_cdc_consistent_snapshot_streams) = true;
  ASSERT_OK(SetUpWithParams(1 /* replication_factor */, 1 /* num_masters */, false));

  auto table1 = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test1"));
  auto table2 = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test2"));
  auto table3 = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test3"));

  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub1 FOR TABLE test1"));
  auto stream_id = ASSERT_RESULT(CreateConsistentSnapshotStreamWithReplicationSlot(
      "rs1", CDCSDKSnapshotOption::EXPORT_SNAPSHOT, false /* verify_snapshot_name */,
      test_namespace_name, "pub1"));

  auto* clock = test_cluster()->mini_master()->master()->clock();
  // A table that was in the publication when the slot was created has no time saved.
  ASSERT_FALSE(ASSERT_RESULT(GetTimeTableLastAddedToPublication(table1, "pub1")).is_valid());

  const auto before_add = clock->Now();
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub1 ADD TABLE test2"));
  const auto first_added_time = ASSERT_RESULT(GetTimeTableLastAddedToPublication(table2, "pub1"));
  ASSERT_GT(first_added_time, before_add);
  ASSERT_LT(first_added_time, clock->Now());

  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub1 DROP TABLE test2"));
  const auto drop_time =
      ASSERT_RESULT(GetPendingCleanupTimeOfPublicationDroppedTable(stream_id, table2));
  ASSERT_GT(drop_time, first_added_time);
  ASSERT_LT(drop_time, clock->Now());

  // Nothing cleans up test2 from the slot yet, so adding it back has nothing to set up, but it must
  // still save a time later than the drop's.
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub1 ADD TABLE test2"));
  VerifyTablesInStreamMetadata(
      stream_id, {table1.table_id(), table2.table_id()},
      "The stream does not hold exactly test1 and test2");
  ASSERT_GT(ASSERT_RESULT(GetTimeTableLastAddedToPublication(table2, "pub1")), drop_time);

  // No slot is bound to pub2, so adding a table to it saves no time.
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub2"));
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub2 ADD TABLE test3"));
  ASSERT_FALSE(ASSERT_RESULT(GetTimeTableLastAddedToPublication(table3, "pub2")).is_valid());

  // 2025.2 runs each DDL in its own transaction by default. It commits when the statement ends, so
  // it stays, and its time is saved, even if the main transaction is rolled back or aborted.
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub1 ADD TABLE test3"));
  ASSERT_OK(conn.Execute("ROLLBACK"));
  const auto test3_added_time = ASSERT_RESULT(GetTimeTableLastAddedToPublication(table3, "pub1"));
  ASSERT_GT(test3_added_time, drop_time);
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub1 DROP TABLE test1"));
  ASSERT_OK(conn.Execute("ROLLBACK"));
  ASSERT_GT(
      ASSERT_RESULT(GetPendingCleanupTimeOfPublicationDroppedTable(stream_id, table1)),
      test3_added_time);

  // A DDL that fails before its own transaction commits saves no time.
  ASSERT_OK(conn.Execute("SET yb_test_fail_next_ddl = 1"));
  auto status = conn.Execute("ALTER PUBLICATION pub1 ADD TABLE test1");
  ASSERT_NOK(status);
  ASSERT_STR_CONTAINS(status.ToString(), "Failed DDL operation as requested");
  ASSERT_FALSE(ASSERT_RESULT(GetTimeTableLastAddedToPublication(table1, "pub1")).is_valid());
  ASSERT_OK(conn.Execute("SET yb_test_fail_next_ddl = 1"));
  status = conn.Execute("ALTER PUBLICATION pub1 DROP TABLE test3");
  ASSERT_NOK(status);
  ASSERT_STR_CONTAINS(status.ToString(), "Failed DDL operation as requested");
  ASSERT_FALSE(
      ASSERT_RESULT(GetPendingCleanupTimeOfPublicationDroppedTable(stream_id, table3)).is_valid());

  // SET TABLE adds test1 and drops test3 in one DDL.
  const auto before_set = clock->Now();
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub1 SET TABLE test1, test2"));
  ASSERT_GT(ASSERT_RESULT(GetTimeTableLastAddedToPublication(table1, "pub1")), before_set);
  ASSERT_GT(
      ASSERT_RESULT(GetPendingCleanupTimeOfPublicationDroppedTable(stream_id, table3)), before_set);
}

// A table dropped from the publication is cleaned up from the slot once the slot is past the drop,
// unless it was added back since. A cleaned up table that is added back is set up again.
TEST_F(CDCSDKYsqlTest, TestCleanupOfPublicationDroppedTables) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdcsdk_enable_publication_scoped_replication_slots) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_yb_enable_cdc_consistent_snapshot_streams) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdcsdk_publication_dropped_tables_cleanup_interval_secs) = 1;
  // 2025.2 finds publication changes by refreshing the publication periodically, so the slot is
  // past the drop only once a refresh after it is acknowledged.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdcsdk_publication_list_refresh_interval_secs) = 1;
  ASSERT_OK(SetUpWithParams(
      1 /* replication_factor */, 1 /* num_masters */, false /* colocated */,
      true /* cdc_populate_safepoint_record */));

  auto table1 = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test1"));
  auto table2 = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test2"));
  auto table3 = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test3"));

  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub1 FOR TABLE test1, test2, test3"));
  auto stream_id = ASSERT_RESULT(CreateConsistentSnapshotStreamWithReplicationSlot(
      "rs1", CDCSDKSnapshotOption::EXPORT_SNAPSHOT, false /* verify_snapshot_name */,
      test_namespace_name, "pub1"));

  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub1 DROP TABLE test2, test3"));
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub1 ADD TABLE test3"));

  // The slot has not read past the drop yet, so test2 stays in it.
  SleepFor(MonoDelta::FromSeconds(3 * kTimeMultiplier));
  ASSERT_TRUE(
      ASSERT_RESULT(GetPendingCleanupTimeOfPublicationDroppedTable(stream_id, table2)).is_valid());
  VerifyTablesInStreamMetadata(
      stream_id, {table1.table_id(), table2.table_id(), table3.table_id()},
      "A table was cleaned up before the slot read past its drop");

  // Acknowledging a row written after the drop moves the slot past it. Like a walsender, the
  // virtual WAL starts with the publication as of the slot's restart time.
  ASSERT_OK(conn.Execute("INSERT INTO test1 VALUES (1, 1)"));
  auto change_resp = ASSERT_RESULT(GetAllPendingTxnsFromVirtualWAL(
      stream_id, {table1.table_id(), table2.table_id(), table3.table_id()},
      1 /* expected_dml_records */, true /* init_virtual_wal */, kVWALSessionId1,
      false /* allow_sending_feedback */));
  const auto restart_lsn = change_resp.records.back().row_message().pg_lsn() + 1;
  ASSERT_OK(UpdateAndPersistLSN(stream_id, restart_lsn, restart_lsn));

  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        return !VERIFY_RESULT(GetPendingCleanupTimeOfPublicationDroppedTable(stream_id, table2))
                    .is_valid() &&
               !VERIFY_RESULT(GetPendingCleanupTimeOfPublicationDroppedTable(stream_id, table3))
                    .is_valid();
      },
      MonoDelta::FromSeconds(30 * kTimeMultiplier), "Waiting for the pending cleanups to go"));
  // test3 was added back after its drop, so only test2 is cleaned up.
  VerifyTablesInStreamMetadata(
      stream_id, {table1.table_id(), table3.table_id()}, "Stream tables after the cleanup");
  auto expected_tablets = ListTabletIdsForTable(test_cluster(), table1.table_id());
  expected_tablets.merge(ListTabletIdsForTable(test_cluster(), table3.table_id()));
  expected_tablets.insert(kCDCSDKSlotEntryTabletId);
  CheckTabletsInCDCStateTable(
      expected_tablets, test_client(), stream_id, "cdc_state rows after the cleanup");
  auto stream_resp = ASSERT_RESULT(GetCDCStream(stream_id));
  ASSERT_FALSE(stream_resp.stream().replica_identity_map().contains(table2.table_id()));

  ASSERT_OK(conn.Execute("ALTER TABLE test2 REPLICA IDENTITY FULL"));
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub1 ADD TABLE test2"));
  VerifyTablesInStreamMetadata(
      stream_id, {table1.table_id(), table2.table_id(), table3.table_id()},
      "test2 is not set up again");
  stream_resp = ASSERT_RESULT(GetCDCStream(stream_id));
  const auto& replica_identities = stream_resp.stream().replica_identity_map();
  ASSERT_TRUE(replica_identities.contains(table2.table_id()));
  ASSERT_EQ(replica_identities.at(table2.table_id()), PgReplicaIdentity::FULL);
}

// A slot bound to a publication cannot be created while a DDL on that publication is in flight: it
// would read the publication without the DDL's tables, and the DDL would not add them to it.
// Once the DDL is done, the slot is created with them.
TEST_F(CDCSDKYsqlTest, TestSlotCreationWaitsForPublicationDdl) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdcsdk_enable_publication_scoped_replication_slots) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_yb_enable_cdc_consistent_snapshot_streams) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_catalog_manager_bg_task_wait_ms) = 100;
  ASSERT_OK(SetUpWithParams(1 /* replication_factor */, 1 /* num_masters */, false));

  auto table1 = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test1"));
  auto table2 = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test2"));

  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub1 FOR TABLE test1"));

  // Hold the DDL's master RPC open long enough to try creating the slot meanwhile.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdcsdk_publication_ddl_delay_before_awaiting_commit_ms) =
      10000 * kTimeMultiplier;
  Status ddl_status;
  std::thread ddl_thread([this, &ddl_status] {
    ddl_status = [this]() -> Status {
      auto ddl_conn = VERIFY_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
      return ddl_conn.Execute("ALTER PUBLICATION pub1 ADD TABLE test2");
    }();
  });
  SleepFor(MonoDelta::FromSeconds(3 * kTimeMultiplier));

  auto refused = CreateConsistentSnapshotStreamWithReplicationSlot(
      "rs1", CDCSDKSnapshotOption::EXPORT_SNAPSHOT, false /* verify_snapshot_name */,
      test_namespace_name, "pub1");
  ASSERT_NOK(refused);
  ASSERT_STR_CONTAINS(
      refused.status().ToString(), "A DDL on publication pub1 is still being applied");

  ddl_thread.join();
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdcsdk_publication_ddl_delay_before_awaiting_commit_ms) = 0;
  ASSERT_OK(ddl_status);

  auto stream_id = ASSERT_RESULT(CreateConsistentSnapshotStreamWithReplicationSlot(
      "rs1", CDCSDKSnapshotOption::EXPORT_SNAPSHOT, false /* verify_snapshot_name */,
      test_namespace_name, "pub1"));
  VerifyTablesInStreamMetadata(
      stream_id, {table1.table_id(), table2.table_id()},
      "The slot created after the DDL does not have the DDL's table");
  auto expected_tablets = ListTabletIdsForTable(test_cluster(), table1.table_id());
  expected_tablets.merge(ListTabletIdsForTable(test_cluster(), table2.table_id()));
  expected_tablets.insert(kCDCSDKSlotEntryTabletId);
  CheckTabletsInCDCStateTable(
      expected_tablets, test_client(), stream_id,
      "cdc_state rows of the slot created after the DDL don't match");
}

// While the tables dropped from a publication are cleaned up from its bound slot, ALTER PUBLICATION
// and the creation of a slot bound to the publication get TryAgain. Otherwise an ALTER PUBLICATION
// ... ADD TABLE could find a table still in the slot and skip setting it up, and the cleanup would
// then take the table out of the slot.
TEST_F(CDCSDKYsqlTest, TestPublicationDdlWaitsForCleanupOfPublicationDroppedTables) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdcsdk_enable_publication_scoped_replication_slots) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_yb_enable_cdc_consistent_snapshot_streams) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdcsdk_publication_dropped_tables_cleanup_interval_secs) = 1;
  // 2025.2 finds publication changes by refreshing the publication periodically, so the slot is
  // past the drop only once a refresh after it is acknowledged.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdcsdk_publication_list_refresh_interval_secs) = 1;
  ASSERT_OK(SetUpWithParams(
      1 /* replication_factor */, 1 /* num_masters */, false /* colocated */,
      true /* cdc_populate_safepoint_record */));

  auto table1 = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test1"));
  auto table2 = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test2"));
  auto table3 = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test3"));

  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub1 FOR TABLE test1, test2"));
  auto stream_id = ASSERT_RESULT(CreateConsistentSnapshotStreamWithReplicationSlot(
      "rs1", CDCSDKSnapshotOption::EXPORT_SNAPSHOT, false /* verify_snapshot_name */,
      test_namespace_name, "pub1"));

  // Hold the cleanup once it has locked pub1.
  std::atomic<bool> cleanup_paused{false};
  std::atomic<bool> resume_cleanup{false};
  SyncPoint::GetInstance()->SetCallBack(
      "CleanUpPublicationDroppedTables::PublicationLocked", [&](void*) {
        cleanup_paused = true;
        while (!resume_cleanup) {
          SleepFor(MonoDelta::FromMilliseconds(10));
        }
      });
  SyncPoint::GetInstance()->EnableProcessing();
  auto se_sync_point = ScopeExit([&resume_cleanup] {
    resume_cleanup = true;
    SyncPoint::GetInstance()->DisableProcessing();
    SyncPoint::GetInstance()->ClearAllCallBacks();
  });

  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub1 DROP TABLE test2"));
  // Let the time of a publication refresh pass between the drop and the row.
  SleepFor(MonoDelta::FromSeconds(2));
  // Acknowledging a row written after the drop moves the slot past it.
  ASSERT_OK(conn.Execute("INSERT INTO test1 VALUES (1, 1)"));
  auto change_resp = ASSERT_RESULT(GetAllPendingTxnsFromVirtualWAL(
      stream_id, {table1.table_id(), table2.table_id()}, 1 /* expected_dml_records */,
      true /* init_virtual_wal */, kVWALSessionId1, false /* allow_sending_feedback */));
  const auto restart_lsn = change_resp.records.back().row_message().pg_lsn() + 1;
  ASSERT_OK(UpdateAndPersistLSN(stream_id, restart_lsn, restart_lsn));
  ASSERT_OK(WaitFor(
      [&cleanup_paused] { return cleanup_paused.load(); },
      MonoDelta::FromSeconds(30 * kTimeMultiplier), "The cleanup did not lock pub1"));

  for (const auto* ddl :
       {"ALTER PUBLICATION pub1 ADD TABLE test3", "ALTER PUBLICATION pub1 DROP TABLE test1"}) {
    const auto status = conn.Execute(ddl);
    ASSERT_NOK(status);
    ASSERT_STR_CONTAINS(
        status.ToString(), "Tables dropped from publication pub1 are being cleaned up");
  }
  auto refused = CreateConsistentSnapshotStreamWithReplicationSlot(
      "rs2", CDCSDKSnapshotOption::EXPORT_SNAPSHOT, false /* verify_snapshot_name */,
      test_namespace_name, "pub1");
  ASSERT_NOK(refused);
  ASSERT_STR_CONTAINS(
      refused.status().ToString(), "Tables dropped from publication pub1 are being cleaned up");

  resume_cleanup = true;
  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        return !VERIFY_RESULT(GetPendingCleanupTimeOfPublicationDroppedTable(stream_id, table2))
                    .is_valid();
      },
      MonoDelta::FromSeconds(30 * kTimeMultiplier), "Waiting for the cleanup of test2"));
  VerifyTablesInStreamMetadata(
      stream_id, {table1.table_id()}, "test2 is not cleaned up from the slot");

  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub1 ADD TABLE test3"));
  VerifyTablesInStreamMetadata(
      stream_id, {table1.table_id(), table3.table_id()}, "test3 is not added to the slot");
}

// The commit report and the verification task can both apply the outcome of a publication DDL.
// The one that gets there first applies it, and the other does nothing. Otherwise the other one
// could act after the publication DDL record is deleted, e.g. delete the publication DDL record of
// the next DDL on the publication, which has the same id.
TEST_F(CDCSDKYsqlTest, TestPublicationDdlOutcomeAppliedOnce) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdcsdk_enable_publication_scoped_replication_slots) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_yb_enable_cdc_consistent_snapshot_streams) = true;
  // Keeps the pending cleanup of test2 until the test checks it.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdcsdk_publication_dropped_tables_cleanup_interval_secs) = 3600;
  ASSERT_OK(SetUpWithParams(1 /* replication_factor */, 1 /* num_masters */, false));

  ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test1"));
  auto table2 = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test2"));

  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub1 FOR TABLE test1, test2"));
  auto stream_id = ASSERT_RESULT(CreateConsistentSnapshotStreamWithReplicationSlot(
      "rs1", CDCSDKSnapshotOption::EXPORT_SNAPSHOT, false /* verify_snapshot_name */,
      test_namespace_name, "pub1"));

  // After the commit, PG waits for the publication DDL record to be deleted, so the DROP below runs
  // on its own thread. Declared before se_sync_point, which resumes the poller, so that the thread
  // is joined only after that.
  std::atomic<bool> drop_done{false};
  TestThreadHolder thread_holder;

  // The poller gets to the DROP's outcome first and is paused before it changes anything. The
  // commit report is held until then, so it comes second and must give up.
  std::atomic<bool> poller_paused{false};
  std::atomic<bool> resume_poller{false};
  std::atomic<bool> report_held{false};
  std::atomic<bool> report_gave_up{false};
  SyncPoint::GetInstance()->SetCallBack(
      "ResolvePublicationDdlState::AfterOutcomeCheck", [&](void*) {
        if (poller_paused.exchange(true)) {
          return;
        }
        while (!resume_poller) {
          SleepFor(MonoDelta::FromMilliseconds(10));
        }
      });
  SyncPoint::GetInstance()->SetCallBack(
      "ResolvePublicationDdlState::OutcomeBeingApplied", [&](void*) { report_gave_up = true; });
  SyncPoint::GetInstance()->SetCallBack(
      "PgClientSession::DdlAtomicityFinishTransaction:BeforeReportYsqlDdlTxnStatus", [&](void*) {
        if (report_held.exchange(true)) {
          return;
        }
        // Bounded, so that the test fails instead of hanging if the poller is never paused.
        WARN_NOT_OK(
            WaitFor(
                [&poller_paused] { return poller_paused.load(); },
                MonoDelta::FromSeconds(30 * kTimeMultiplier),
                "The poller was not paused"),
            "Sending the commit report anyway");
      });
  SyncPoint::GetInstance()->EnableProcessing();
  auto se_sync_point = ScopeExit([&resume_poller] {
    resume_poller = true;
    SyncPoint::GetInstance()->DisableProcessing();
    SyncPoint::GetInstance()->ClearAllCallBacks();
  });

  thread_holder.AddThreadFunctor([&conn, &drop_done] {
    ASSERT_OK(conn.Execute("ALTER PUBLICATION pub1 DROP TABLE test2"));
    drop_done = true;
  });
  ASSERT_OK(WaitFor(
      [&report_gave_up] { return report_gave_up.load(); },
      MonoDelta::FromSeconds(30 * kTimeMultiplier), "The commit report did not give up"));
  // The report has given up. It must not have saved the pending cleanup of test2 or deleted the
  // publication DDL record. PG learns that the record is deleted by polling the master, so give the
  // DROP time to return if it was.
  SleepFor(MonoDelta::FromSeconds(2 * kTimeMultiplier));
  ASSERT_FALSE(drop_done);
  ASSERT_FALSE(
      ASSERT_RESULT(GetPendingCleanupTimeOfPublicationDroppedTable(stream_id, table2)).is_valid());

  resume_poller = true;
  thread_holder.JoinAll();
  ASSERT_TRUE(drop_done);
  ASSERT_TRUE(
      ASSERT_RESULT(GetPendingCleanupTimeOfPublicationDroppedTable(stream_id, table2)).is_valid());
}

TEST_F(CDCSDKYsqlTest, TestAlterPublicationAddColocatedTableOnTabletInStream) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdcsdk_enable_publication_scoped_replication_slots) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_yb_enable_cdc_consistent_snapshot_streams) = true;
  // Keeps the UpdatePeersAndMetrics thread from moving the barriers this test reads.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdcsdk_retention_barrier_no_revision_interval_secs) = 120;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_yb_ddl_transaction_block_enabled) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_object_locking_for_table_locks) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_concurrent_ddl) = true;
  ASSERT_OK(SetUpWithParams(
      1 /* replication_factor */, 1 /* num_masters */, true /* colocated */,
      true /* cdc_populate_safepoint_record */));

  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(conn.Execute("CREATE TABLE t1 (id int PRIMARY KEY, value int)"));
  ASSERT_OK(conn.Execute("CREATE TABLE t2 (id int PRIMARY KEY, value int)"));
  ASSERT_OK(conn.Execute("ALTER TABLE t2 REPLICA IDENTITY FULL"));
  ASSERT_OK(conn.Execute("CREATE TABLE t3 (id int PRIMARY KEY, value int)"));
  auto table1 = ASSERT_RESULT(GetTable(&test_cluster_, test_namespace_name, "t1"));
  auto table2 = ASSERT_RESULT(GetTable(&test_cluster_, test_namespace_name, "t2"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub1 FOR TABLE t1"));
  // With no snapshot to export, the slot sets no history barrier for t1, whose replica identity is
  // CHANGE.
  auto stream_id = ASSERT_RESULT(CreateConsistentSnapshotStreamWithReplicationSlot(
      "rs1", CDCSDKSnapshotOption::NOEXPORT_SNAPSHOT, false /* verify_snapshot_name */,
      test_namespace_name, "pub1"));

  const auto tablet_ids = ListTabletIdsForTable(test_cluster(), table1.table_id());
  ASSERT_EQ(tablet_ids.size(), 1);
  const auto& tablet_id = *tablet_ids.begin();
  auto tablet_peer = ASSERT_RESULT(GetLeaderPeerForTablet(test_cluster(), tablet_id));
  ASSERT_EQ(tablet_peer->get_cdc_sdk_safe_time(), HybridTime::kInvalid);

  // Not streamed until the end of the test.
  constexpr int kNumT1Rows = 3;
  for (int i = 1; i <= kNumT1Rows; ++i) {
    ASSERT_OK(conn.ExecuteFormat("INSERT INTO t1 VALUES ($0, $0)", i));
  }
  const auto row_before_ddl = ASSERT_RESULT(ReadFromCdcStateTable(stream_id, tablet_id));
  auto check_row_kept = [&](const std::string& context) {
    auto row = ASSERT_RESULT(ReadFromCdcStateTable(stream_id, tablet_id));
    ASSERT_EQ(row.op_id, row_before_ddl.op_id) << context;
    ASSERT_EQ(row.cdc_sdk_safe_time, row_before_ddl.cdc_sdk_safe_time) << context;
  };

  // Undoing t3's addition keeps the tablet's cdc_state row, as t1 is still in the stream. t3 needs
  // no before images, so the DDL sets no history barrier.
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub1 ADD TABLE t3"));
  ASSERT_OK(conn.Execute("ROLLBACK"));
  ASSERT_NO_FATALS(check_row_kept("after adding t3 was rolled back"));
  ASSERT_EQ(tablet_peer->get_cdc_sdk_safe_time(), HybridTime::kInvalid);

  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub1 ADD TABLE t2"));
  ASSERT_NO_FATALS(check_row_kept("after adding t2"));
  ASSERT_NE(tablet_peer->get_cdc_sdk_safe_time(), HybridTime::kInvalid);
  VerifyTablesInStreamMetadata(
      stream_id, {table1.table_id(), table2.table_id()}, "t2 is not in the stream");

  // The slot is consumed only now, as by a walsender that starts after the DDL.
  ASSERT_OK(conn.Execute("INSERT INTO t2 VALUES (1, 1)"));
  ASSERT_OK(InitVirtualWAL(stream_id, {table1.table_id(), table2.table_id()}));
  // t2's row is written after t1's rows, so they have been read once it arrives.
  std::unordered_map<std::string, int> inserts_per_table;
  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        auto resp = VERIFY_RESULT(GetConsistentChangesFromCDC(stream_id));
        for (const auto& record : resp.cdc_sdk_proto_records()) {
          if (record.row_message().op() == RowMessage::INSERT) {
            ++inserts_per_table[record.row_message().table()];
          }
        }
        return inserts_per_table["t2"] > 0;
      },
      MonoDelta::FromSeconds(60 * kTimeMultiplier), "Waiting for t2's row"));
  ASSERT_EQ(inserts_per_table["t1"], kNumT1Rows);
  ASSERT_EQ(inserts_per_table["t2"], 1);
}

}  // namespace cdc
}  // namespace yb
