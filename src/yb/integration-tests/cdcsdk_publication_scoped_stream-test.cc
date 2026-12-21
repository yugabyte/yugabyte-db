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

#include "yb/common/ddl_mode-test-util.h"
#include "yb/common/pgsql_error.h"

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
DECLARE_bool(TEST_cdcsdk_fail_publication_ddl_catalog_check);
DECLARE_int32(TEST_cdcsdk_publication_ddl_delay_before_awaiting_commit_ms);
DECLARE_bool(TEST_hang_on_namespace_transition);
DECLARE_uint32(cdcsdk_publication_dropped_tables_cleanup_interval_secs);
DECLARE_uint32(cdcsdk_slot_active_time_update_interval_secs);
DECLARE_bool(report_ysql_ddl_txn_status_to_master);
DECLARE_int32(ysql_transaction_bg_task_wait_ms);

namespace yb {
namespace cdc {

void CDCSDKYsqlTest::TestPublicationsBoundStreamsAcrossMasterRestart(
    bool bind_to_all_tables_pub, const std::string& output_plugin_name) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdcsdk_enable_publication_scoped_replication_slots) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_catalog_manager_cdc_bg_task_wait_ms) = 100;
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
      test_namespace_name, output_plugin_name, publication_name));
  // Only logical replication streams poll the catalog tables.
  const bool include_catalog_tables = output_plugin_name != kYbGrpcStreamIndicator;

  std::unordered_set<std::string> expected_table_ids = {table1.table_id()};
  if (bind_to_all_tables_pub) {
    expected_table_ids.insert(table2.table_id());
  }

  auto verify_stream_metadata = [&]() {
    VerifyTablesInStreamMetadata(
        bound_stream_id, expected_table_ids,
        "The bound stream must contain only the publication's member tables", std::nullopt,
        include_catalog_tables);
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
      expected_tablets, test_client(), bound_stream_id, {},
      "cdc_state rows for the bound stream don't match", include_catalog_tables);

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
  TestPublicationsBoundStreamsAcrossMasterRestart(true /* bind_to_all_tables_pub */, "pgoutput");
}

TEST_F(CDCSDKYsqlTest, TestTargetedPublicationBoundStreamsAcrossMasterRestart) {
  TestPublicationsBoundStreamsAcrossMasterRestart(false /* bind_to_all_tables_pub */, "pgoutput");
}

TEST_F(CDCSDKYsqlTest, TestAllTablesPublicationBoundGrpcStreamsAcrossMasterRestart) {
  TestPublicationsBoundStreamsAcrossMasterRestart(
      true /* bind_to_all_tables_pub */, kYbGrpcStreamIndicator);
}

TEST_F(CDCSDKYsqlTest, TestTargetedPublicationBoundGrpcStreamsAcrossMasterRestart) {
  TestPublicationsBoundStreamsAcrossMasterRestart(
      false /* bind_to_all_tables_pub */, kYbGrpcStreamIndicator);
}

TEST_F(CDCSDKYsqlTest, TestSlotWithoutPublicationInDatabaseWithoutPublications) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdcsdk_enable_publication_scoped_replication_slots) = true;
  ASSERT_OK(SetUpWithParams(1 /* replication_factor */, 1 /* num_masters */));

  auto table = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test1"));

  auto stream_id = ASSERT_RESULT(CreateConsistentSnapshotStreamWithReplicationSlot("rs_no_pub"));

  auto stream_info = ASSERT_RESULT(
      test_cluster()->mini_master()->catalog_manager_impl().GetXReplStreamInfo(stream_id));
  ASSERT_FALSE(stream_info->IsCdcsdkYsqlPublicationsBoundStream());
  ASSERT_TRUE(stream_info->GetCdcsdkYsqlBoundPublicationName().empty());

  VerifyTablesInStreamMetadata(
      stream_id, {table.table_id()}, "The stream must contain test1", std::nullopt,
      true /* include_catalog_tables */);

  auto expected_tablets = ListTabletIdsForTable(test_cluster(), table.table_id());
  expected_tablets.insert(kCDCSDKSlotEntryTabletId);
  CheckTabletsInCDCStateTable(
      expected_tablets, test_client(), stream_id, {}, "cdc_state rows for the stream don't match",
      true /* include_catalog_tables */);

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
      "The stream must contain every table of the database", std::nullopt,
      true /* include_catalog_tables */);

  std::unordered_set<TabletId> expected_tablets = {kCDCSDKSlotEntryTabletId};
  for (const auto& table : {table1, table2, table3}) {
    expected_tablets.merge(ListTabletIdsForTable(test_cluster(), table.table_id()));
  }
  CheckTabletsInCDCStateTable(
      expected_tablets, test_client(), stream_id, {}, "cdc_state rows for the stream don't match",
      true /* include_catalog_tables */);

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
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_catalog_manager_cdc_bg_task_wait_ms) = 100;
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
        test_namespace_name, "pgoutput", "pub_all");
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
      "The stream bound to the ALL TABLES publication must contain test1 and test2", std::nullopt,
      true /* include_catalog_tables */);
}

TEST_F(CDCSDKYsqlTest, TestTargetedPublicationBoundStreamWithRewrittenTables) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdcsdk_enable_publication_scoped_replication_slots) = true;
  ASSERT_OK(SetUpWithParams(1 /* replication_factor */, 1 /* num_masters */));

  ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test1"));
  ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test2"));
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub1 FOR TABLE test1"));
  auto stream_id = ASSERT_RESULT(CreateConsistentSnapshotStreamWithReplicationSlot(
      "rs_bound", CDCSDKSnapshotOption::EXPORT_SNAPSHOT, false /* verify_snapshot_name */,
      test_namespace_name, "pgoutput", "pub1"));

  // Returns the id of the new DocDB table the rewrite creates.
  auto rewrite_table = [&](const std::string& table_name,
                           const std::string& type) -> Result<TableId> {
    RETURN_NOT_OK(conn.ExecuteFormat(
        "ALTER TABLE $0 ALTER COLUMN $1 TYPE $2", table_name, kValueColumnName, type));
    return VERIFY_RESULT(GetTable(&test_cluster_, test_namespace_name, table_name)).table_id();
  };
  // A dropped table stays in the stream until the stream is consumed past the drop, so only the new
  // tables are checked.
  auto stream_has_table = [&](const TableId& table_id) -> Result<bool> {
    auto stream_info = VERIFY_RESULT(GetDBStreamInfo(stream_id));
    for (const auto& table_info : stream_info.table_info()) {
      if (table_info.table_id() == table_id) {
        return true;
      }
    }
    return false;
  };

  // The rewrite of the member table test1 joins the stream, the rewrite of test2 does not.
  auto test1_table_id = ASSERT_RESULT(rewrite_table("test1", "bigint"));
  auto test2_table_id = ASSERT_RESULT(rewrite_table("test2", "bigint"));
  ASSERT_OK(WaitFor(
      [&]() { return stream_has_table(test1_table_id); }, MonoDelta::FromSeconds(60),
      "The rewritten test1 did not join the stream"));
  SleepFor(MonoDelta::FromSeconds(2 * kTimeMultiplier));
  ASSERT_FALSE(ASSERT_RESULT(stream_has_table(test2_table_id)));

  // The retention barriers and cdc_state entries set when the new tables' tablets are created
  // follow the same rule.
  auto cdc_state_table = MakeCDCStateTable(test_client());
  auto verify_retention = [&](const TableId& table_id, bool expected) {
    auto tablet_ids = ListTabletIdsForTable(test_cluster(), table_id);
    ASSERT_EQ(tablet_ids.size(), 1U);
    auto entry = ASSERT_RESULT(cdc_state_table.TryFetchEntry(
        {*tablet_ids.begin(), stream_id}, CDCStateTableEntrySelector().IncludeCheckpoint()));
    ASSERT_EQ(entry.has_value(), expected);
    ASSERT_NO_FATALS(VerifyCDCSDKRetentionBarriers(table_id, expected));
  };
  ASSERT_NO_FATALS(verify_retention(test1_table_id, true /* expected */));
  ASSERT_NO_FATALS(verify_retention(test2_table_id, false /* expected */));

  // Rewrite test1 again with the dynamic-table background task paused and the old table kept in the
  // stream. After a master restart, the stream loader must find the new table.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdcsdk_skip_processing_dynamic_table_addition) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdcsdk_disable_drop_table_cleanup) = true;
  test1_table_id = ASSERT_RESULT(rewrite_table("test1", "int"));
  ASSERT_OK(test_cluster()->mini_master()->Restart());
  ASSERT_OK(test_cluster()->WaitForAllTabletServers());
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdcsdk_skip_processing_dynamic_table_addition) = false;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdcsdk_disable_drop_table_cleanup) = false;
  ASSERT_OK(WaitFor(
      [&]() { return stream_has_table(test1_table_id); }, MonoDelta::FromSeconds(60),
      "The rewritten test1 did not join the stream after the master restart"));
}

TEST_F(CDCSDKYsqlTest, TestDynamicTableAdditionOnPublicationBoundStreams) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdcsdk_enable_publication_scoped_replication_slots) = true;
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
      test_namespace_name, "pgoutput", "pub1"));
  auto table2 = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test2"));
  ASSERT_NO_FATALS(VerifyCDCSDKRetentionBarriers(table1.table_id(), true /* expected */));
  ASSERT_NO_FATALS(VerifyCDCSDKRetentionBarriers(table2.table_id(), false /* expected */));

  // A regular stream and the stream bound to the FOR ALL TABLES publication take test3.
  auto regular_stream_id =
      ASSERT_RESULT(CreateConsistentSnapshotStreamWithReplicationSlot("rs_regular"));
  auto all_tables_stream_id = ASSERT_RESULT(CreateConsistentSnapshotStreamWithReplicationSlot(
      "rs_pub_all", CDCSDKSnapshotOption::EXPORT_SNAPSHOT, false /* verify_snapshot_name */,
      test_namespace_name, "pgoutput", "pub_all"));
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
        "test3 not added to the stream", std::nullopt, true /* include_catalog_tables */);
    CheckTabletsInCDCStateTable(
        all_tablets, test_client(), stream_id, {}, "cdc_state rows for the stream don't match",
        true /* include_catalog_tables */);
  }

  // The stream bound to pub1 takes neither test2 nor test3. The background task pass that added
  // test3 to the other streams has evaluated this stream too.
  VerifyTablesInStreamMetadata(
      targeted_stream_id, {table1.table_id()},
      "test2 or test3 wrongly added to the stream bound to pub1", std::nullopt,
      true /* include_catalog_tables */);
  CheckTabletsInCDCStateTable(
      test1_tablets, test_client(), targeted_stream_id, {},
      "cdc_state rows for the stream bound to pub1 don't match", true /* include_catalog_tables */);
}

// The master leader changes while the master RPC is paused at a sync point. If the record is not
// AWAITING_COMMIT yet, the DDL fails and the new leader undoes what the RPC did, but only once the
// DDL's transaction has ended: through the tserver's abort report or, with the report off, through
// the verification task. If the record is AWAITING_COMMIT, the DDL commits and the new leader keeps
// the RPC's work.
TEST_F(CDCSDKYsqlTest, TestAlterPublicationAddTableDuringMasterLeaderChange) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdcsdk_enable_publication_scoped_replication_slots) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_catalog_manager_bg_task_wait_ms) = 100;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_catalog_manager_cdc_bg_task_wait_ms) = 100;
  ASSERT_OK(SetUpWithParams(1 /* replication_factor */, 3 /* num_masters */, false));

  auto table1 = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test1"));
  auto table2 = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test2"));
  auto table3 = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test3"));
  auto table4 = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test4"));

  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub1 FOR TABLE test1"));
  auto stream_id = ASSERT_RESULT(CreateConsistentSnapshotStreamWithReplicationSlot(
      "rs1", CDCSDKSnapshotOption::EXPORT_SNAPSHOT, false /* verify_snapshot_name */,
      test_namespace_name, "pgoutput", "pub1"));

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
        cdc_state_tablets(table_ids_with_new_table), test_client(), stream_id, {},
        Format("$0 was not added to the stream before the DDL committed",
               test_case.table.table_name()),
        /* include_catalog_tables */ true);
    ASSERT_OK(test_cluster_.mini_cluster_->StepDownMasterLeader());

    // The DDL's transaction is still open, because PG waits on the paused RPC. Give the new leader
    // time to load and run the CDC background task: it must not undo the DDL yet.
    auto* new_leader = ASSERT_RESULT(test_cluster_.mini_cluster_->GetLeaderMiniMaster());
    ASSERT_OK(new_leader->master()->WaitUntilCatalogManagerIsLeaderAndReadyForTests());
    SleepFor(MonoDelta::FromSeconds(1 * kTimeMultiplier));
    CheckTabletsInCDCStateTable(
        cdc_state_tablets(table_ids_with_new_table), test_client(), stream_id, {},
        Format("$0 was removed from the stream before the DDL's transaction ended",
               test_case.table.table_name()),
        /* include_catalog_tables */ true);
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
        cdc_state_tablets(expected_table_ids), test_client(), stream_id, {},
        "cdc_state rows don't match " + context, /* include_catalog_tables */ true);
    VerifyTablesInStreamMetadata(
        stream_id, expected_table_ids, "Stream tables don't match " + context, std::nullopt,
        /* include_catalog_tables */ true);
  }
}

// PG gives up on a slow master RPC and aborts the DDL. With the tserver's abort report on, the
// abort reaches the master while the RPC still owns the record, so the abort mark makes the RPC
// fail. With the report off, the RPC answers OK to nobody and the poller finds the abort. Either
// way the added table is removed again before PG's abort returns, and the publication is unlocked.
TEST_F(CDCSDKYsqlTest, TestAlterPublicationAddTableTimedOut) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdcsdk_enable_publication_scoped_replication_slots) = true;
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
      test_namespace_name, "pgoutput", "pub1"));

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
        stream_id, {table1.table_id()}, "Stream tables don't match " + context, std::nullopt,
        /* include_catalog_tables */ true);
    CheckTabletsInCDCStateTable(
        test1_tablets, test_client(), stream_id, {}, "cdc_state rows don't match " + context,
        /* include_catalog_tables */ true);
  }

  // The undo unlocked pub1, so it takes the next DDL straight away.
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub1 ADD TABLE test4"));
  VerifyTablesInStreamMetadata(
      stream_id, {table1.table_id(), table4.table_id()},
      "The stream does not hold exactly test1 and test4", std::nullopt,
      /* include_catalog_tables */ true);
  auto expected_tablets = test1_tablets;
  expected_tablets.merge(ListTabletIdsForTable(test_cluster(), table4.table_id()));
  CheckTabletsInCDCStateTable(
      expected_tablets, test_client(), stream_id, {}, "cdc_state rows do not match test1 and test4",
      /* include_catalog_tables */ true);
}

// This tests the scenario where the AlterTable replies of an ALTER PUBLICATION ... ADD TABLE arrive
// after PG gave up on the DDL and its rollback deleted the added table's cdc_state rows. The
// replies must not write those rows again.
TEST_F(CDCSDKYsqlTest, TestAlterPublicationAddTableLateAlterTableReply) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdcsdk_enable_publication_scoped_replication_slots) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_ddl_rpc_timeout_sec) = 30 * kTimeMultiplier;
  ASSERT_OK(SetUpWithParams(1 /* replication_factor */, 1 /* num_masters */, false));

  auto table1 = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test1"));

  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub1"));
  auto stream_id = ASSERT_RESULT(CreateConsistentSnapshotStreamWithReplicationSlot(
      "rs1", CDCSDKSnapshotOption::EXPORT_SNAPSHOT, false /* verify_snapshot_name */,
      test_namespace_name, "pgoutput", "pub1"));
  const std::unordered_set<TabletId> slot_rows = {kCDCSDKSlotEntryTabletId};

  // Hold test1's AlterTable replies until the rollback has deleted test1's cdc_state rows.
  const auto test1_tablets = ListTabletIdsForTable(test_cluster(), table1.table_id());
  std::atomic<bool> hold_replies{true};
  SyncPoint::GetInstance()->SetCallBack("AsyncAlterTable::CDCSDKCreateStream", [&](void* arg) {
    if (!test1_tablets.contains(*static_cast<TabletId*>(arg))) {
      return;
    }
    while (hold_replies) {
      SleepFor(MonoDelta::FromMilliseconds(100));
    }
  });
  SyncPoint::GetInstance()->EnableProcessing();
  auto release_replies = ScopeExit([&]() {
    hold_replies = false;
    SyncPoint::GetInstance()->DisableProcessing();
    SyncPoint::GetInstance()->ClearAllCallBacks();
  });
  ASSERT_NOK(conn.Execute("ALTER PUBLICATION pub1 ADD TABLE test1"));
  CheckTabletsInCDCStateTable(
      slot_rows, test_client(), stream_id, {}, "The rollback did not delete test1's cdc_state rows",
      /* include_catalog_tables */ true);

  hold_replies = false;
  auto table1_info =
      test_cluster()->mini_master()->catalog_manager_impl().GetTableInfo(table1.table_id());
  ASSERT_OK(WaitFor(
      [&]() { return !table1_info->HasTasks(server::MonitoredTaskType::kAlterTable); },
      MonoDelta::FromSeconds(30 * kTimeMultiplier), "test1's AlterTable replies did not finish"));
  CheckTabletsInCDCStateTable(
      slot_rows, test_client(), stream_id, {},
      "A late AlterTable reply wrote test1's cdc_state rows again",
      /* include_catalog_tables */ true);
}

// With the tserver's commit report off, only the master's poll of the transaction can resolve the
// DDL: it must find the commit, keep the added table and unlock the publication. A failing catalog
// check must not end the poll: it is retried until it succeeds.
TEST_F(CDCSDKYsqlTest, TestAlterPublicationAddTableCommitFoundByPoller) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdcsdk_enable_publication_scoped_replication_slots) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_catalog_manager_bg_task_wait_ms) = 100;
  ASSERT_OK(SetUpWithParams(1 /* replication_factor */, 1 /* num_masters */, false));

  auto table1 = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test1"));
  auto table2 = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test2"));
  auto table3 = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test3"));

  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub1 FOR TABLE test1"));
  auto stream_id = ASSERT_RESULT(CreateConsistentSnapshotStreamWithReplicationSlot(
      "rs1", CDCSDKSnapshotOption::EXPORT_SNAPSHOT, false /* verify_snapshot_name */,
      test_namespace_name, "pgoutput", "pub1"));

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
      "The committed tables are not all in the stream", std::nullopt,
      /* include_catalog_tables */ true);
  auto expected_tablets = ListTabletIdsForTable(test_cluster(), table1.table_id());
  expected_tablets.merge(ListTabletIdsForTable(test_cluster(), table2.table_id()));
  expected_tablets.merge(ListTabletIdsForTable(test_cluster(), table3.table_id()));
  expected_tablets.insert(kCDCSDKSlotEntryTabletId);
  CheckTabletsInCDCStateTable(
      expected_tablets, test_client(), stream_id, {},
      "cdc_state rows of the committed tables are missing", /* include_catalog_tables */ true);
}

// The poller must find a committed DDL even when an added table was rewritten before it looked: a
// rewrite gives the table a new DocDB id but keeps its relation oid.
TEST_F(CDCSDKYsqlTest, TestAlterPublicationAddTableCommitFoundByPollerAfterRewrite) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdcsdk_enable_publication_scoped_replication_slots) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_catalog_manager_bg_task_wait_ms) = 100;
  // Use the legacy DDL mode, which has no table locks. With table locks, the ALTER PUBLICATION
  // below keeps its lock on test2 until the master is done with the DDL, i.e. until the poller
  // decides. The rewrite of test2 would then wait for that lock, so it could never happen before
  // the poller looks at the catalog, which is the order this test needs.
  ToggleDDLMode(/* use_legacy = */ true);
  ASSERT_OK(SetUpWithParams(1 /* replication_factor */, 1 /* num_masters */, false));

  ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test1"));
  auto table2 = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test2"));
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub1 FOR TABLE test1"));
  auto stream_id = ASSERT_RESULT(CreateConsistentSnapshotStreamWithReplicationSlot(
      "rs1", CDCSDKSnapshotOption::EXPORT_SNAPSHOT, false /* verify_snapshot_name */,
      test_namespace_name, "pgoutput", "pub1"));

  // Only the poller resolves the DDL below, and its first step is delayed so that test2 is
  // rewritten before it reads the catalog. The delay is read when the poller starts. PG's COMMIT
  // of the DDL waits until the master is done with it, i.e. until the poller decides, so the DDL
  // runs on its own connection and test2 is rewritten from this one meanwhile.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_report_ysql_ddl_txn_status_to_master) = false;
  StringWaiterLogSink poller_decided("according to the catalog");
  StringWaiterLogSink poller_found_commit("committed according to the catalog");
  const auto default_poller_delay_ms = FLAGS_ysql_transaction_bg_task_wait_ms;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_transaction_bg_task_wait_ms) = 20000 * kTimeMultiplier;
  TestThreadHolder thread_holder;
  thread_holder.AddThreadFunctor([this] {
    auto ddl_conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
    ASSERT_OK(ddl_conn.Execute("ALTER PUBLICATION pub1 ADD TABLE test2"));
  });
  ASSERT_OK(WaitFor(
      [&conn]() -> Result<bool> {
        return VERIFY_RESULT(conn.FetchRow<int64_t>(
                   "SELECT COUNT(*) FROM pg_publication_tables "
                   "WHERE pubname = 'pub1' AND tablename = 'test2'")) == 1;
      },
      MonoDelta::FromSeconds(30 * kTimeMultiplier), "The DDL adding test2 did not commit"));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_transaction_bg_task_wait_ms) = default_poller_delay_ms;

  // The DDL bumped the catalog version, which this connection may not have seen yet.
  ASSERT_OK(WaitFor(
      [&conn]() -> Result<bool> {
        auto s = conn.ExecuteFormat(
            "ALTER TABLE test2 ALTER COLUMN $0 TYPE bigint", kValueColumnName);
        if (!s.ok() &&
            s.ToString().find("catalog snapshot used for this transaction has been invalidated") !=
                std::string::npos) {
          return false;
        }
        RETURN_NOT_OK(s);
        return true;
      },
      MonoDelta::FromSeconds(30 * kTimeMultiplier), "Rewriting test2"));
  const auto rewritten_table2_id =
      ASSERT_RESULT(GetTable(&test_cluster_, test_namespace_name, "test2")).table_id();
  ASSERT_NE(rewritten_table2_id, table2.table_id());
  ASSERT_FALSE(poller_decided.IsEventOccurred()) << "The poller decided before the rewrite";
  ASSERT_OK(poller_found_commit.WaitFor(MonoDelta::FromSeconds(60 * kTimeMultiplier)));
  thread_holder.JoinAll();

  // The DDL was not undone, so test2 stayed one of the stream's tables and its rewrite joins it.
  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        auto stream_info = VERIFY_RESULT(GetDBStreamInfo(stream_id));
        for (const auto& table_info : stream_info.table_info()) {
          if (table_info.table_id() == rewritten_table2_id) {
            return true;
          }
        }
        return false;
      },
      MonoDelta::FromSeconds(60), "The rewritten test2 did not join the stream"));
}

// With transactional DDL blocks, one block can add tables to several publications, one statement
// per publication, and the slots get them at COMMIT. A second statement adding tables to the same
// publication fails, and the rollback takes the first statement's tables back out.
TEST_F(CDCSDKYsqlTest, TestAlterPublicationAddTableInTransactionBlock) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdcsdk_enable_publication_scoped_replication_slots) = true;
  ToggleDDLMode(/* use_legacy = */ false);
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
      test_namespace_name, "pgoutput", "pub1"));
  auto stream_id2 = ASSERT_RESULT(CreateConsistentSnapshotStreamWithReplicationSlot(
      "rs2", CDCSDKSnapshotOption::EXPORT_SNAPSHOT, false /* verify_snapshot_name */,
      test_namespace_name, "pgoutput", "pub2"));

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
      stream_id1, {table1.table_id(), table3.table_id()}, "test3 is not in the stream of pub1",
      std::nullopt, /* include_catalog_tables */ true);
  VerifyTablesInStreamMetadata(
      stream_id2, {table2.table_id(), table4.table_id()}, "test4 is not in the stream of pub2",
      std::nullopt, /* include_catalog_tables */ true);
  CheckTabletsInCDCStateTable(
      stream1_tablets, test_client(), stream_id1, {}, "cdc_state rows of pub1's stream",
      /* include_catalog_tables */ true);
  CheckTabletsInCDCStateTable(
      stream2_tablets, test_client(), stream_id2, {}, "cdc_state rows of pub2's stream",
      /* include_catalog_tables */ true);

  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub1 ADD TABLE test5"));
  auto status = conn.Execute("ALTER PUBLICATION pub1 ADD TABLE test6");
  ASSERT_NOK(status);
  ASSERT_STR_CONTAINS(status.ToString(), "can be changed only once per transaction");
  ASSERT_OK(conn.Execute("ROLLBACK"));

  VerifyTablesInStreamMetadata(
      stream_id1, {table1.table_id(), table3.table_id()},
      "The rolled back test5 is still in the stream of pub1", std::nullopt,
      /* include_catalog_tables */ true);
  CheckTabletsInCDCStateTable(
      stream1_tablets, test_client(), stream_id1, {},
      "cdc_state rows of the rolled back test5 are still there", /* include_catalog_tables */ true);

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
  ToggleDDLMode(/* use_legacy = */ false);
  ASSERT_OK(SetUpWithParams(1 /* replication_factor */, 1 /* num_masters */, false));

  auto table1 = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test1"));
  auto table2 = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test2"));
  auto table3 = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test3"));

  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub1 FOR TABLE test1"));
  auto stream_id = ASSERT_RESULT(CreateConsistentSnapshotStreamWithReplicationSlot(
      "rs1", CDCSDKSnapshotOption::EXPORT_SNAPSHOT, false /* verify_snapshot_name */,
      test_namespace_name, "pgoutput", "pub1"));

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
      "The stream does not hold exactly test1 and test2", std::nullopt,
      /* include_catalog_tables */ true);
  ASSERT_GT(ASSERT_RESULT(GetTimeTableLastAddedToPublication(table2, "pub1")), drop_time);

  // No slot is bound to pub2, so adding a table to it saves no time.
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub2"));
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub2 ADD TABLE test3"));
  ASSERT_FALSE(ASSERT_RESULT(GetTimeTableLastAddedToPublication(table3, "pub2")).is_valid());

  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub1 ADD TABLE test3"));
  ASSERT_OK(conn.Execute("ROLLBACK"));
  ASSERT_FALSE(ASSERT_RESULT(GetTimeTableLastAddedToPublication(table3, "pub1")).is_valid());
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub1 DROP TABLE test1"));
  ASSERT_OK(conn.Execute("ROLLBACK"));
  ASSERT_FALSE(
      ASSERT_RESULT(GetPendingCleanupTimeOfPublicationDroppedTable(stream_id, table1)).is_valid());

  // SET TABLE adds test3 and drops test1 in one DDL.
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub1 SET TABLE test2, test3"));
  ASSERT_TRUE(ASSERT_RESULT(GetTimeTableLastAddedToPublication(table3, "pub1")).is_valid());
  ASSERT_TRUE(
      ASSERT_RESULT(GetPendingCleanupTimeOfPublicationDroppedTable(stream_id, table1)).is_valid());
}

// A table dropped from the publication is cleaned up from the slot once the slot is past the drop,
// unless it was added back since. A cleaned up table that is added back is set up again.
TEST_F(CDCSDKYsqlTest, TestCleanupOfPublicationDroppedTables) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdcsdk_enable_publication_scoped_replication_slots) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdcsdk_publication_dropped_tables_cleanup_interval_secs) = 1;
  ToggleDDLMode(/* use_legacy = */ false);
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
      test_namespace_name, "pgoutput", "pub1"));

  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub1 DROP TABLE test2, test3"));
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub1 ADD TABLE test3"));

  // The slot has not read past the drop yet, so test2 stays in it.
  SleepFor(MonoDelta::FromSeconds(3 * kTimeMultiplier));
  ASSERT_TRUE(
      ASSERT_RESULT(GetPendingCleanupTimeOfPublicationDroppedTable(stream_id, table2)).is_valid());
  VerifyTablesInStreamMetadata(
      stream_id, {table1.table_id(), table2.table_id(), table3.table_id()},
      "A table was cleaned up before the slot read past its drop", std::nullopt,
      /* include_catalog_tables */ true);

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
      stream_id, {table1.table_id(), table3.table_id()}, "Stream tables after the cleanup",
      std::nullopt, /* include_catalog_tables */ true);
  auto expected_tablets = ListTabletIdsForTable(test_cluster(), table1.table_id());
  expected_tablets.merge(ListTabletIdsForTable(test_cluster(), table3.table_id()));
  expected_tablets.insert(kCDCSDKSlotEntryTabletId);
  CheckTabletsInCDCStateTable(
      expected_tablets, test_client(), stream_id, {}, "cdc_state rows after the cleanup",
      /* include_catalog_tables */ true);

  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub1 ADD TABLE test2"));
  VerifyTablesInStreamMetadata(
      stream_id, {table1.table_id(), table2.table_id(), table3.table_id()},
      "test2 is not set up again", std::nullopt, /* include_catalog_tables */ true);
}

// When a table is dropped from a publication, a bound slot stops reading it but keeps it, in case
// the table is added back. This test checks that:
// - while the slot is still read, the table doesn't expire after cdc_intent_retention_ms or after
//   the not-of-interest timeout, and the slot can read the table again
// - once the whole slot goes unread for cdc_intent_retention_ms, all its tables expire, catalog
//   tables included, and leave both of its table lists, so the publication's DDLs don't wait on it
// - adding a table to the publication doesn't count as reading the slot. The unread slot stays
//   expired, so the new table leaves it well before cdc_intent_retention_ms.
TEST_F(CDCSDKYsqlTest, TestUnreadTableOfBoundSlotIsKeptTillSlotIsRead) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdcsdk_enable_publication_scoped_replication_slots) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_catalog_manager_cdc_bg_task_wait_ms) = 100;
  // The master's pass expires the catalog tables.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_update_min_cdc_indices_master_interval_secs) = 1;
  const auto retention = MonoDelta::FromSeconds(15 * kTimeMultiplier);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdc_intent_retention_ms) = retention.ToMilliseconds();
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdcsdk_tablet_not_of_interest_timeout_secs) =
      5 * kTimeMultiplier;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_update_min_cdc_indices_interval_secs) = 1;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdc_state_checkpoint_update_interval_ms) = 0;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdcsdk_slot_active_time_update_interval_secs) = 1;
  ToggleDDLMode(/* use_legacy = */ false);
  ASSERT_OK(SetUpWithParams(
      1 /* replication_factor */, 1 /* num_masters */, false /* colocated */,
      true /* cdc_populate_safepoint_record */));

  auto table1 = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test1"));
  auto table2 = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test2"));

  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub1 FOR TABLE test1, test2"));
  auto stream_id = ASSERT_RESULT(CreateConsistentSnapshotStreamWithReplicationSlot(
      "rs1", CDCSDKSnapshotOption::EXPORT_SNAPSHOT, false /* verify_snapshot_name */,
      test_namespace_name, "pgoutput", "pub1"));
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("INSERT INTO test2 VALUES (1, 1), (2, 2)"));
  ASSERT_OK(conn.Execute("COMMIT"));

  // Read only test1, as if test2 was dropped from the publication. Do it for longer than both
  // timeouts. test2 must stay in the slot.
  ASSERT_OK(InitVirtualWAL(stream_id, {table1.table_id()}));
  const auto deadline = CoarseMonoClock::Now() + retention * 2;
  for (int key = 1; CoarseMonoClock::Now() < deadline; ++key) {
    ASSERT_OK(conn.ExecuteFormat("INSERT INTO test1 VALUES ($0, $0)", key));
    ASSERT_RESULT(GetConsistentChangesFromCDC(stream_id));
    SleepFor(MonoDelta::FromMilliseconds(500));
  }
  VerifyTablesInStreamMetadata(
      stream_id, {table1.table_id(), table2.table_id()},
      "test2 expired from the slot while the slot was read", std::nullopt,
      /* include_catalog_tables */ true);

  // Read test2 again, as if it was added back to the publication. Its changes must arrive.
  ASSERT_OK(DestroyVirtualWAL());
  ASSERT_OK(InitVirtualWAL(stream_id, {table1.table_id(), table2.table_id()}));
  int test2_inserts = 0;
  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        auto resp = VERIFY_RESULT(GetConsistentChangesFromCDC(stream_id));
        for (const auto& record : resp.cdc_sdk_proto_records()) {
          if (record.row_message().op() == RowMessage::INSERT &&
              record.row_message().table() == "test2") {
            ++test2_inserts;
          }
        }
        return test2_inserts == 2;
      },
      MonoDelta::FromSeconds(60 * kTimeMultiplier), "Waiting for test2's rows"));

  // Stop reading the slot. Once the whole slot goes unread for cdc_intent_retention_ms, all its
  // tables expire, catalog tables included. They leave both of its table lists, and their
  // cdc_state rows are deleted.
  ASSERT_OK(DestroyVirtualWAL());
  VerifyTablesInStreamMetadata(
      stream_id, {}, "The tables of the unread slot are still in one of its table lists",
      std::unordered_set<std::string>{} /* expected_unqualified_table_ids */);
  CheckTabletsInCDCStateTable(
      {kCDCSDKSlotEntryTabletId}, test_client(), stream_id, {},
      "cdc_state rows of the unread slot's tables are still there");

  // The unqualified list is empty, so the publication's DDLs don't get TryAgain.
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub1 DROP TABLE test2"));
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub1 ADD TABLE test2"));

  // test2's new rows count as never read. So the slot stays expired, and test2 leaves it long
  // before cdc_intent_retention_ms.
  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        auto resp = VERIFY_RESULT(GetDBStreamInfo(stream_id));
        return !resp.has_error() && resp.table_info_size() == 0;
      },
      retention / 2, "test2 kept the unread slot from expiring"));
}

// While a table is being removed from a bound slot, ALTER PUBLICATION on the slot's publication
// gets TryAgain. Otherwise it could skip a table that the removal then takes out of the slot.
TEST_F(CDCSDKYsqlTest, TestPublicationDdlWaitsForTableRemovalFromBoundSlot) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdcsdk_enable_publication_scoped_replication_slots) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_catalog_manager_cdc_bg_task_wait_ms) = 100;
  ToggleDDLMode(/* use_legacy = */ false);
  ASSERT_OK(SetUpWithParams(1 /* replication_factor */, 1 /* num_masters */, false));

  auto table1 = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test1"));
  auto table2 = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test2"));
  auto table3 = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test3"));

  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub1 FOR TABLE test1, test2"));
  auto stream_id = ASSERT_RESULT(CreateConsistentSnapshotStreamWithReplicationSlot(
      "rs1", CDCSDKSnapshotOption::EXPORT_SNAPSHOT, false /* verify_snapshot_name */,
      test_namespace_name, "pgoutput", "pub1"));

  // Keep the removal of test2 pending.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdcsdk_skip_processing_unqualified_tables) = true;
  ASSERT_OK(RemoveUserTableFromCDCSDKStream(stream_id, table2.table_id()));
  for (const auto* ddl :
       {"ALTER PUBLICATION pub1 ADD TABLE test3", "ALTER PUBLICATION pub1 DROP TABLE test1"}) {
    const auto status = conn.Execute(ddl);
    ASSERT_NOK(status);
    ASSERT_STR_CONTAINS(
        status.ToString(),
        "Tables are being removed from replication slot rs1 of publication pub1");
  }

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdcsdk_skip_processing_unqualified_tables) = false;
  VerifyTablesInStreamMetadata(
      stream_id, {table1.table_id()}, "test2 is not removed from the slot",
      std::unordered_set<std::string>{} /* expected_unqualified_table_ids */,
      /* include_catalog_tables */ true);
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub1 ADD TABLE test3"));
  VerifyTablesInStreamMetadata(
      stream_id, {table1.table_id(), table3.table_id()}, "test3 is not added to the slot",
      std::nullopt, /* include_catalog_tables */ true);
}

// While a DDL on a bound slot's publication is in flight, a request to remove a table from the
// slot gets TryAgain. Otherwise the removal could delete what the DDL just set up.
TEST_F(CDCSDKYsqlTest, TestTableRemovalFromBoundSlotWaitsForPublicationDdl) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdcsdk_enable_publication_scoped_replication_slots) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_catalog_manager_cdc_bg_task_wait_ms) = 100;
  ToggleDDLMode(/* use_legacy = */ false);
  ASSERT_OK(SetUpWithParams(1 /* replication_factor */, 1 /* num_masters */, false));

  auto table1 = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test1"));
  auto table2 = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test2"));
  auto table3 = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test3"));

  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub1 FOR TABLE test1, test2"));
  auto stream_id = ASSERT_RESULT(CreateConsistentSnapshotStreamWithReplicationSlot(
      "rs1", CDCSDKSnapshotOption::EXPORT_SNAPSHOT, false /* verify_snapshot_name */,
      test_namespace_name, "pgoutput", "pub1"));

  // The DDL's record stays until its transaction ends.
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub1 ADD TABLE test3"));
  const auto status = RemoveUserTableFromCDCSDKStream(stream_id, table2.table_id());
  ASSERT_NOK(status);
  ASSERT_STR_CONTAINS(status.ToString(), "A DDL on publication pub1 is still being applied");
  ASSERT_OK(conn.Execute("COMMIT"));

  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        return RemoveUserTableFromCDCSDKStream(stream_id, table2.table_id()).ok();
      },
      MonoDelta::FromSeconds(30 * kTimeMultiplier), "Waiting for the removal to be accepted"));
  VerifyTablesInStreamMetadata(
      stream_id, {table1.table_id(), table3.table_id()}, "test2 is not removed from the slot",
      std::unordered_set<std::string>{} /* expected_unqualified_table_ids */,
      /* include_catalog_tables */ true);
}

// A slot bound to a publication cannot be created while a DDL on that publication is in flight: it
// would read the publication without the DDL's tables, and the DDL would not add them to it.
// Once the DDL is done, the slot is created with them.
TEST_F(CDCSDKYsqlTest, TestSlotCreationWaitsForPublicationDdl) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdcsdk_enable_publication_scoped_replication_slots) = true;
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
      test_namespace_name, "pgoutput", "pub1");
  ASSERT_NOK(refused);
  ASSERT_STR_CONTAINS(
      refused.status().ToString(), "A DDL on publication pub1 is still being applied");

  ddl_thread.join();
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdcsdk_publication_ddl_delay_before_awaiting_commit_ms) = 0;
  ASSERT_OK(ddl_status);

  auto stream_id = ASSERT_RESULT(CreateConsistentSnapshotStreamWithReplicationSlot(
      "rs1", CDCSDKSnapshotOption::EXPORT_SNAPSHOT, false /* verify_snapshot_name */,
      test_namespace_name, "pgoutput", "pub1"));
  VerifyTablesInStreamMetadata(
      stream_id, {table1.table_id(), table2.table_id()},
      "The slot created after the DDL does not have the DDL's table", std::nullopt,
      /* include_catalog_tables */ true);
  auto expected_tablets = ListTabletIdsForTable(test_cluster(), table1.table_id());
  expected_tablets.merge(ListTabletIdsForTable(test_cluster(), table2.table_id()));
  expected_tablets.insert(kCDCSDKSlotEntryTabletId);
  CheckTabletsInCDCStateTable(
      expected_tablets, test_client(), stream_id, {},
      "cdc_state rows of the slot created after the DDL don't match",
      /* include_catalog_tables */ true);
}

// While the tables dropped from a publication are cleaned up from its bound slot, ALTER PUBLICATION
// and the creation of a slot bound to the publication get TryAgain. Otherwise an ALTER PUBLICATION
// ... ADD TABLE could find a table still in the slot and skip setting it up, and the cleanup would
// then take the table out of the slot.
TEST_F(CDCSDKYsqlTest, TestPublicationDdlWaitsForCleanupOfPublicationDroppedTables) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdcsdk_enable_publication_scoped_replication_slots) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdcsdk_publication_dropped_tables_cleanup_interval_secs) = 1;
  ToggleDDLMode(/* use_legacy = */ false);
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
      test_namespace_name, "pgoutput", "pub1"));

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
      test_namespace_name, "pgoutput", "pub1");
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
      stream_id, {table1.table_id()}, "test2 is not cleaned up from the slot", std::nullopt,
      /* include_catalog_tables */ true);

  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub1 ADD TABLE test3"));
  VerifyTablesInStreamMetadata(
      stream_id, {table1.table_id(), table3.table_id()}, "test3 is not added to the slot",
      std::nullopt, /* include_catalog_tables */ true);
}

// The commit report and the verification task can both resolve a committed ALTER PUBLICATION ...
// DROP TABLE, and both must save the same drop time. A later time saved by the slower one could be
// after the time the table was added back meanwhile, and the cleanup would then take the table out
// of the slot although it is in the publication again.
TEST_F(CDCSDKYsqlTest, TestPublicationDropResolvedTwiceSavesOneDropTime) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdcsdk_enable_publication_scoped_replication_slots) = true;
  // No cleanup until the end of the test.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdcsdk_publication_dropped_tables_cleanup_interval_secs) = 3600;
  ToggleDDLMode(/* use_legacy = */ false);
  ASSERT_OK(SetUpWithParams(1 /* replication_factor */, 1 /* num_masters */, false));

  auto table1 = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test1"));
  auto table2 = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test2"));

  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub1 FOR TABLE test1, test2"));
  auto stream_id = ASSERT_RESULT(CreateConsistentSnapshotStreamWithReplicationSlot(
      "rs1", CDCSDKSnapshotOption::EXPORT_SNAPSHOT, false /* verify_snapshot_name */,
      test_namespace_name, "pgoutput", "pub1"));

  // Make both the poller and the commit report do the post-commit work of the DROP, the poller
  // first. The poller picks the drop time and is paused before it saves anything. The commit report
  // is held until the poller is paused. Then the commit report saves the pending cleanup of test2
  // and deletes the DROP's record, and the DROP statement returns. The poller is resumed after
  // test2 is added back.
  std::atomic<bool> poller_paused{false};
  std::atomic<bool> resume_poller{false};
  std::atomic<bool> report_held{false};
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

  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub1 DROP TABLE test2"));
  ASSERT_TRUE(poller_paused);
  const auto drop_time =
      ASSERT_RESULT(GetPendingCleanupTimeOfPublicationDroppedTable(stream_id, table2));
  ASSERT_TRUE(drop_time.is_valid());

  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub1 ADD TABLE test2"));
  ASSERT_GT(ASSERT_RESULT(GetTimeTableLastAddedToPublication(table2, "pub1")), drop_time);

  resume_poller = true;
  // Nothing signals when the poller is done, so give it time to save the drop time.
  SleepFor(MonoDelta::FromSeconds(2 * kTimeMultiplier));
  ASSERT_EQ(
      ASSERT_RESULT(GetPendingCleanupTimeOfPublicationDroppedTable(stream_id, table2)), drop_time);

  // test2 was added back after its drop, so the cleanup drops its pending cleanup and keeps it.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdcsdk_publication_dropped_tables_cleanup_interval_secs) = 1;
  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        return !VERIFY_RESULT(GetPendingCleanupTimeOfPublicationDroppedTable(stream_id, table2))
                    .is_valid();
      },
      MonoDelta::FromSeconds(30 * kTimeMultiplier), "Waiting for the pending cleanup of test2"));
  VerifyTablesInStreamMetadata(
      stream_id, {table1.table_id(), table2.table_id()}, "test2 is not kept in the slot",
      std::nullopt, /* include_catalog_tables */ true);
}

// A table that ALTER PUBLICATION added to a bound stream is one of the stream's own tables: it
// stays across a master restart, and a rewrite of it joins the stream.
TEST_F(CDCSDKYsqlTest, TestRewriteOfTableAddedByAlterPublication) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdcsdk_enable_publication_scoped_replication_slots) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_catalog_manager_bg_task_wait_ms) = 100;
  ASSERT_OK(SetUpWithParams(1 /* replication_factor */, 1 /* num_masters */));

  auto table1 = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test1"));
  auto table2 = ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test2"));
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub1 FOR TABLE test1"));
  auto stream_id = ASSERT_RESULT(CreateConsistentSnapshotStreamWithReplicationSlot(
      "rs1", CDCSDKSnapshotOption::EXPORT_SNAPSHOT, false /* verify_snapshot_name */,
      test_namespace_name, "pgoutput", "pub1"));
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub1 ADD TABLE test2"));

  ASSERT_OK(test_cluster()->mini_master()->Restart());
  ASSERT_OK(test_cluster()->WaitForAllTabletServers());
  VerifyTablesInStreamMetadata(
      stream_id, {table1.table_id(), table2.table_id()},
      "test2 is not in the stream after the master restart", std::nullopt,
      /* include_catalog_tables */ true);

  // A dropped table stays in the stream until the stream is consumed past the drop, so only the
  // new table is checked.
  ASSERT_OK(conn.ExecuteFormat("ALTER TABLE test2 ALTER COLUMN $0 TYPE bigint", kValueColumnName));
  const auto rewritten_table2_id =
      ASSERT_RESULT(GetTable(&test_cluster_, test_namespace_name, "test2")).table_id();
  ASSERT_NE(rewritten_table2_id, table2.table_id());
  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        auto stream_info = VERIFY_RESULT(GetDBStreamInfo(stream_id));
        for (const auto& table_info : stream_info.table_info()) {
          if (table_info.table_id() == rewritten_table2_id) {
            return true;
          }
        }
        return false;
      },
      MonoDelta::FromSeconds(60), "The rewritten test2 did not join the stream"));
}

TEST_F(CDCSDKYsqlTest, TestAlterPublicationAddColocatedTableOnTabletInStream) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdcsdk_enable_publication_scoped_replication_slots) = true;
  // Keeps the UpdatePeersAndMetrics thread from moving the barriers this test reads.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdcsdk_retention_barrier_no_revision_interval_secs) = 120;
  ToggleDDLMode(/* use_legacy = */ false);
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
      test_namespace_name, "pgoutput", "pub1"));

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
      stream_id, {table1.table_id(), table2.table_id()}, "t2 is not in the stream", std::nullopt,
      /* include_catalog_tables */ true);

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

// DROP DATABASE deletes the database's publication DDL records. Without the stream drop, as on a
// version that didn't drop streams, the drop leaves the record to its poller, which deletes it once
// the DDL's transaction ends and the poller finds the database dropped.
TEST_F(CDCSDKYsqlTest, TestDropDatabaseDeletesPublicationDdlRecords) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdcsdk_enable_publication_scoped_replication_slots) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_catalog_manager_bg_task_wait_ms) = 100;
  // So that a DDL in a transaction block keeps its record until the block ends.
  ToggleDDLMode(/* use_legacy = */ false);
  ASSERT_OK(SetUpWithParams(1 /* replication_factor */, 1 /* num_masters */, false));

  // In each database, keep the record of pub_<db> with a transaction that stays open.
  std::vector<pgwrapper::PGConn> conns;
  for (const auto* db : {"db1", "db2"}) {
    ASSERT_OK(CreateDatabase(&test_cluster_, db));
    ASSERT_RESULT(CreateTable(&test_cluster_, db, "test1"));
    ASSERT_RESULT(CreateTable(&test_cluster_, db, "test2"));
    auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(db));
    ASSERT_OK(conn.ExecuteFormat("CREATE PUBLICATION pub_$0 FOR TABLE test1", db));
    ASSERT_RESULT(CreateConsistentSnapshotStreamWithReplicationSlot(
        Format("rs_$0", db), CDCSDKSnapshotOption::EXPORT_SNAPSHOT,
        false /* verify_snapshot_name */, db, "pgoutput", Format("pub_$0", db)));
    ASSERT_OK(conn.Execute("BEGIN"));
    ASSERT_OK(conn.ExecuteFormat("ALTER PUBLICATION pub_$0 ADD TABLE test2", db));
    conns.push_back(std::move(conn));
  }
  // PG refuses DROP DATABASE while these sessions use the databases, so call the master directly.

  // The drop deletes db1's record after it drops db1's streams.
  StringWaiterLogSink db1_record_deleted("pub_db1 of the dropped database");
  ASSERT_OK(test_client()->DeleteNamespace("db1", YQL_DATABASE_PGSQL));
  ASSERT_TRUE(db1_record_deleted.IsEventOccurred());

  // Without the stream drop, the drop skips db2's record. With the commit report off and the
  // catalog check failing, only the poller's check of the database can delete it.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdcsdk_disable_stream_drop_during_db_drop) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_report_ysql_ddl_txn_status_to_master) = false;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdcsdk_fail_publication_ddl_catalog_check) = true;
  StringWaiterLogSink db2_record_deleted_by_drop("pub_db2 of the dropped database");
  StringWaiterLogSink db2_found_dropped_by_poller("pub_db2 is dropped");
  ASSERT_OK(test_client()->DeleteNamespace("db2", YQL_DATABASE_PGSQL));
  ASSERT_FALSE(db2_record_deleted_by_drop.IsEventOccurred());
  // Closing the sessions aborts the DDLs' transactions, which lets the poller check the catalog.
  conns.clear();
  ASSERT_OK(db2_found_dropped_by_poller.WaitFor(MonoDelta::FromSeconds(30 * kTimeMultiplier)));
  // The poller logs before its callback deletes the record.
  SleepFor(MonoDelta::FromSeconds(1 * kTimeMultiplier));

  StringWaiterLogSink record_loaded("Loaded publication DDL record");
  ASSERT_OK(test_cluster()->mini_master()->Restart());
  ASSERT_OK(
      test_cluster()->mini_master()->master()->WaitUntilCatalogManagerIsLeaderAndReadyForTests());
  ASSERT_FALSE(record_loaded.IsEventOccurred());
}

// A publication DDL that runs while its database is dropped. One that reaches the master after the
// database is marked DELETING is refused. One whose RPC added its record before that fails once the
// drop has deleted the record, and doesn't save the record again.
TEST_F(CDCSDKYsqlTest, TestPublicationDdlDuringDropDatabase) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdcsdk_enable_publication_scoped_replication_slots) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_catalog_manager_bg_task_wait_ms) = 100;
  ASSERT_OK(SetUpWithParams(1 /* replication_factor */, 1 /* num_masters */, false));

  const std::string db = "db1";
  ASSERT_OK(CreateDatabase(&test_cluster_, db));
  for (const auto* table : {"test1", "test2", "test3"}) {
    ASSERT_RESULT(CreateTable(&test_cluster_, db, table));
  }
  auto conn1 = ASSERT_RESULT(test_cluster_.ConnectToDB(db));
  auto conn2 = ASSERT_RESULT(test_cluster_.ConnectToDB(db));
  ASSERT_OK(conn1.Execute("CREATE PUBLICATION pub1 FOR TABLE test1"));
  ASSERT_OK(conn1.Execute("CREATE PUBLICATION pub2 FOR TABLE test1"));
  ASSERT_RESULT(CreateConsistentSnapshotStreamWithReplicationSlot(
      "rs1", CDCSDKSnapshotOption::EXPORT_SNAPSHOT, false /* verify_snapshot_name */, db,
      "pgoutput", "pub1"));

  // Hold pub1's ALTER in its master RPC, after the RPC saved its record, until db1 is dropped.
  CountDownLatch rpc_paused(1);
  CountDownLatch db_dropped(1);
  SyncPoint::GetInstance()->SetCallBack(
      "AlterPublicationModifyTables::BeforeAwaitingCommit", [&rpc_paused, &db_dropped](void*) {
        rpc_paused.CountDown();
        db_dropped.Wait();
      });
  SyncPoint::GetInstance()->EnableProcessing();
  TestThreadHolder thread_holder;
  // Declared after thread_holder, so that on an early return it releases the threads before they
  // are joined.
  auto release = ScopeExit([&db_dropped] {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_hang_on_namespace_transition) = false;
    db_dropped.CountDown();
    SyncPoint::GetInstance()->DisableProcessing();
    SyncPoint::GetInstance()->ClearAllCallBacks();
  });
  Status alter_status;
  thread_holder.AddThreadFunctor([&conn1, &alter_status] {
    alter_status = conn1.Execute("ALTER PUBLICATION pub1 ADD TABLE test2");
  });
  ASSERT_TRUE(rpc_paused.WaitFor(MonoDelta::FromSeconds(60 * kTimeMultiplier)));

  // Mark db1 DELETING and hold the drop before it deletes anything. PG refuses DROP DATABASE while
  // other sessions use the database, so call the master directly.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_hang_on_namespace_transition) = true;
  StringWaiterLogSink drop_paused("Pausing due to flag TEST_hang_on_namespace_transition");
  Status drop_status;
  CountDownLatch drop_done(1);
  thread_holder.AddThreadFunctor([this, &db, &drop_status, &drop_done] {
    drop_status = test_client()->DeleteNamespace(db, YQL_DATABASE_PGSQL);
    drop_done.CountDown();
  });
  ASSERT_OK(drop_paused.WaitFor(MonoDelta::FromSeconds(30 * kTimeMultiplier)));

  const auto refused = conn2.Execute("ALTER PUBLICATION pub2 ADD TABLE test3");
  ASSERT_NOK(refused);
  ASSERT_STR_CONTAINS(refused.ToString(), "is not running (state: DELETING)");

  // The drop deletes pub1's record, which the held RPC added before db1 was marked DELETING.
  StringWaiterLogSink record_deleted("pub1 of the dropped database");
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_hang_on_namespace_transition) = false;
  ASSERT_TRUE(drop_done.WaitFor(MonoDelta::FromSeconds(60 * kTimeMultiplier)));
  ASSERT_OK(drop_status);
  ASSERT_TRUE(record_deleted.IsEventOccurred());

  // The held RPC fails at its next save instead of saving the record again.
  db_dropped.CountDown();
  thread_holder.JoinAll();
  ASSERT_NOK(alter_status);
  ASSERT_STR_CONTAINS(alter_status.ToString(), "probably because its database is being dropped");

  StringWaiterLogSink record_loaded("Loaded publication DDL record");
  ASSERT_OK(test_cluster()->mini_master()->Restart());
  ASSERT_OK(
      test_cluster()->mini_master()->master()->WaitUntilCatalogManagerIsLeaderAndReadyForTests());
  ASSERT_FALSE(record_loaded.IsEventOccurred());
}

// DROP PUBLICATION and ALTER PUBLICATION ... RENAME TO are refused while a replication slot is
// bound to the publication, because the slot finds its publication by name. Without a bound slot,
// the DDL works.
// If 'is_rename' is false, the DDL is DROP PUBLICATION.
void CDCSDKYsqlTest::TestDropOrRenamePublicationRefusedWhileSlotBound(bool is_rename) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdcsdk_enable_publication_scoped_replication_slots) = true;
  // A slot counts as active for this long after it is created, and PG refuses to drop an active
  // slot. Set to 0 so that the test can drop a slot right after creating it.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_cdc_active_replication_slot_window_ms) = 0;
  ASSERT_OK(SetUpWithParams(1 /* replication_factor */, 1 /* num_masters */, false));
  const std::string ddl =
      is_rename ? "ALTER PUBLICATION pub1 RENAME TO pub2" : "DROP PUBLICATION pub1";

  ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test1"));
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub1 FOR TABLE test1"));
  ASSERT_RESULT(CreateConsistentSnapshotStreamWithReplicationSlot(
      "rs1", CDCSDKSnapshotOption::EXPORT_SNAPSHOT, false /* verify_snapshot_name */,
      test_namespace_name, "pgoutput", "pub1"));

  const auto ddl_status = conn.Execute(ddl);
  ASSERT_NOK(ddl_status);
  ASSERT_STR_CONTAINS(ddl_status.ToString(), "Publication pub1 is used by replication slot rs1");
  ASSERT_EQ(PgsqlError::ValueFromStatus(ddl_status), YBPgErrorCode::YB_PG_OBJECT_IN_USE)
      << ddl_status;

  ASSERT_RESULT(conn.Fetch("SELECT pg_drop_replication_slot('rs1')"));
  ASSERT_OK(conn.Execute(ddl));
}

TEST_F(CDCSDKYsqlTest, TestDropPublicationRefusedWhileSlotBound) {
  TestDropOrRenamePublicationRefusedWhileSlotBound(false /* is_rename */);
}

TEST_F(CDCSDKYsqlTest, TestRenamePublicationRefusedWhileSlotBound) {
  TestDropOrRenamePublicationRefusedWhileSlotBound(true /* is_rename */);
}

// While the transaction of a DROP PUBLICATION or an ALTER PUBLICATION ... RENAME TO is open,
// creating a slot bound to the publication gets TryAgain. Otherwise the slot could be bound to a
// name that the DDL then takes away. When the transaction ends, the DDL's record is deleted.
// If 'is_rename' is false, the DDL is DROP PUBLICATION.
void CDCSDKYsqlTest::TestSlotCreationWaitsForDropOrRenamePublication(bool is_rename) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdcsdk_enable_publication_scoped_replication_slots) = true;
  // A slot counts as active for this long after it is created, and PG refuses to drop an active
  // slot. Set to 0 so that the test can drop a slot right after creating it.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_cdc_active_replication_slot_window_ms) = 0;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_catalog_manager_bg_task_wait_ms) = 100;
  // Run DDLs in the transaction block, so that the DDL's transaction stays open until COMMIT or
  // ROLLBACK. In the legacy mode, a DDL commits on its own right away.
  ToggleDDLMode(/* use_legacy = */ false);
  ASSERT_OK(SetUpWithParams(1 /* replication_factor */, 1 /* num_masters */, false));
  const std::string ddl =
      is_rename ? "ALTER PUBLICATION pub1 RENAME TO pub2" : "DROP PUBLICATION pub1";
  const std::string record_type = is_rename ? "RENAME_PUBLICATION" : "DROP_PUBLICATION";

  ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test1"));
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub1 FOR TABLE test1"));
  const auto create_slot = [this](const std::string& slot_name) {
    return CreateConsistentSnapshotStreamWithReplicationSlot(
        slot_name, CDCSDKSnapshotOption::EXPORT_SNAPSHOT, false /* verify_snapshot_name */,
        test_namespace_name, "pgoutput", "pub1");
  };
  const auto assert_slot_creation_waits = [&create_slot](const std::string& slot_name) {
    const auto slot_creation_result = create_slot(slot_name);
    ASSERT_NOK(slot_creation_result);
    ASSERT_STR_CONTAINS(
        slot_creation_result.status().ToString(),
        "A DDL on publication pub1 is still being applied");
  };

  // Aborted DDL: once ROLLBACK returns, the slot can be created.
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute(ddl));
  ASSERT_NO_FATALS(assert_slot_creation_waits("rs1"));
  ASSERT_OK(conn.Execute("ROLLBACK"));
  ASSERT_RESULT(create_slot("rs1"));
  ASSERT_RESULT(conn.Fetch("SELECT pg_drop_replication_slot('rs1')"));

  // Committed DDL, with the commit report lost and the master restarted while the transaction is
  // open. The new leader loads the record, and its poller deletes it once the transaction ends.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_report_ysql_ddl_txn_status_to_master) = false;
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute(ddl));
  StringWaiterLogSink record_loaded("Loaded publication DDL record");
  ASSERT_OK(test_cluster()->mini_master()->Restart());
  ASSERT_OK(
      test_cluster()->mini_master()->master()->WaitUntilCatalogManagerIsLeaderAndReadyForTests());
  ASSERT_TRUE(record_loaded.IsEventOccurred());
  ASSERT_NO_FATALS(assert_slot_creation_waits("rs2"));

  StringWaiterLogSink poller_saw_transaction_end(Format("($0) has finished", record_type));
  // COMMIT returns once the master has deleted the record.
  ASSERT_OK(conn.Execute("COMMIT"));
  ASSERT_TRUE(poller_saw_transaction_end.IsEventOccurred());
  const auto slot_creation_result = create_slot("rs2");
  ASSERT_NOK(slot_creation_result);
  ASSERT_STR_CONTAINS(
      slot_creation_result.status().ToString(), "publication \"pub1\" does not exist");
}

TEST_F(CDCSDKYsqlTest, TestSlotCreationWaitsForDropPublication) {
  TestSlotCreationWaitsForDropOrRenamePublication(false /* is_rename */);
}

TEST_F(CDCSDKYsqlTest, TestSlotCreationWaitsForRenamePublication) {
  TestSlotCreationWaitsForDropOrRenamePublication(true /* is_rename */);
}

// An ALTER PUBLICATION that waits for the lock held by a rename of the same publication goes on
// with the publication's new name once the rename commits. It must tell the master that new name,
// not the old name typed in the statement, so that creating a slot bound to the new name waits for
// the ALTER.
TEST_F(CDCSDKYsqlTest, TestAlterPublicationAfterConcurrentRenameUsesNewName) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_cdcsdk_enable_publication_scoped_replication_slots) = true;
  // Run DDLs in the transaction block and take object locks, so that the ALTER waits for the
  // rename's lock on the publication.
  ToggleDDLMode(/* use_legacy = */ false);
  ASSERT_OK(SetUpWithParams(1 /* replication_factor */, 1 /* num_masters */, false));

  ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test1"));
  ASSERT_RESULT(CreateTable(&test_cluster_, test_namespace_name, "test2"));
  auto rename_conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  auto alter_conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(rename_conn.Execute("CREATE PUBLICATION pub1 FOR TABLE test1"));

  ASSERT_OK(rename_conn.Execute("BEGIN"));
  ASSERT_OK(rename_conn.Execute("ALTER PUBLICATION pub1 RENAME TO pub2"));
  ASSERT_OK(alter_conn.Execute("BEGIN"));
  std::atomic<bool> alter_done{false};
  TestThreadHolder thread_holder;
  thread_holder.AddThreadFunctor([&alter_conn, &alter_done] {
    ASSERT_OK(alter_conn.Execute("ALTER PUBLICATION pub1 ADD TABLE test2"));
    alter_done = true;
  });
  // Give the ALTER time to find pub1 and start waiting for the rename's lock.
  SleepFor(MonoDelta::FromSeconds(2 * kTimeMultiplier));
  const bool alter_done_before_rename_commit = alter_done;
  ASSERT_OK(rename_conn.Execute("COMMIT"));
  thread_holder.JoinAll();
  ASSERT_FALSE(alter_done_before_rename_commit);
  ASSERT_TRUE(alter_done);

  // The ALTER's transaction is still open, and its record is under the new name pub2.
  const auto create_slot = [this](const std::string& slot_name) {
    return CreateConsistentSnapshotStreamWithReplicationSlot(
        slot_name, CDCSDKSnapshotOption::EXPORT_SNAPSHOT, false /* verify_snapshot_name */,
        test_namespace_name, "pgoutput", "pub2");
  };
  const auto slot_creation_result = create_slot("rs1");
  ASSERT_NOK(slot_creation_result);
  ASSERT_STR_CONTAINS(
      slot_creation_result.status().ToString(), "A DDL on publication pub2 is still being applied");

  ASSERT_OK(alter_conn.Execute("COMMIT"));
  ASSERT_RESULT(create_slot("rs1"));
}

}  // namespace cdc
}  // namespace yb
