// Licensed to the Apache Software Foundation (ASF) under one
// or more contributor license agreements.  See the NOTICE file
// distributed with this work for additional information
// regarding copyright ownership.  The ASF licenses this file
// to you under the Apache License, Version 2.0 (the
// "License"); you may not use this file except in compliance
// with the License.  You may obtain a copy of the License at
//
//   http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing,
// software distributed under the License is distributed on an
// "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY
// KIND, either express or implied.  See the License for the
// specific language governing permissions and limitations
// under the License.
//
// The following only applies to changes made to this file as part of YugabyteDB development.
//
// Portions Copyright (c) YugabyteDB, Inc.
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
//

#include <sys/stat.h>

#include <chrono>
#include <cmath>
#include <memory>
#include <vector>

#include <gmock/gmock.h>

#include <google/protobuf/util/message_differencer.h>

#include "yb/client/client.h"
#include "yb/client/schema.h"
#include "yb/client/snapshot_test_util.h"
#include "yb/client/table_creator.h"
#include "yb/client/table_info.h"
#include "yb/client/transaction_manager.h"
#include "yb/client/yb_table_name.h"

#include "yb/common/common_flags.h"
#include "yb/common/common_types.pb.h"
#include "yb/common/ddl_mode-test-util.h"
#include "yb/common/wire_protocol.h"

#include "yb/docdb/consensus_frontier.h"

#include "yb/integration-tests/mini_cluster.h"
#include "yb/integration-tests/postgres-minicluster.h"
#include "yb/integration-tests/yb_mini_cluster_test_base.h"

#include "yb/master/catalog_manager.h"
#include "yb/master/catalog_manager_if.h"
#include "yb/master/leader_epoch.h"
#include "yb/master/master-test-util.h"
#include "yb/master/master.h"
#include "yb/master/master_admin.proxy.h"
#include "yb/master/master_backup.proxy.h"
#include "yb/master/master_types.pb.h"
#include "yb/master/mini_master.h"
#include "yb/master/sys_catalog.h"
#include "yb/master/tablet_creation_limits.h"
#include "yb/master/ts_manager.h"

#include "yb/rocksdb/db.h"

#include "yb/rpc/messenger.h"
#include "yb/rpc/proxy.h"
#include "yb/rpc/rpc_context.h"

#include "yb/tablet/tablet.h"
#include "yb/tablet/tablet_peer.h"

#include "yb/tools/admin-test-base.h"

#include "yb/tserver/mini_tablet_server.h"
#include "yb/tserver/tablet_server.h"
#include "yb/tserver/ts_data_size_metrics.h"
#include "yb/tserver/ts_tablet_manager.h"

#include "yb/util/backoff_waiter.h"
#include "yb/util/status_format.h"

#include "yb/util/sync_point.h"
#include "yb/util/test_macros.h"
#include "yb/util/test_thread_holder.h"
#include "yb/yql/pgwrapper/libpq_utils.h"
#include "yb/yql/pgwrapper/pg_wrapper.h"
#include "yb/yql/pgwrapper/pg_mini_test_base.h"

DECLARE_int32(cleanup_split_tablets_interval_sec);
DECLARE_int32(data_size_metric_updater_interval_sec);
DECLARE_int32(timestamp_history_retention_interval_sec);
DECLARE_bool(enable_load_balancing);
DECLARE_bool(enforce_tablet_replica_limits);
DECLARE_int32(ht_lease_duration_ms);
DECLARE_double(leader_failure_max_missed_heartbeat_periods);
DECLARE_int32(leader_lease_duration_ms);
DECLARE_int32(load_balancer_initial_delay_secs);
DECLARE_bool(master_auto_run_initdb);
DECLARE_bool(master_enable_deleted_tablet_cleanup);
DECLARE_int32(metrics_snapshotter_interval_ms);
DECLARE_int32(num_cpus);
DECLARE_int32(num_reactor_threads);
DECLARE_int32(priority_thread_pool_size);
DECLARE_int32(rocksdb_level0_file_num_compaction_trigger);
DECLARE_int32(pgsql_proxy_webserver_port);
DECLARE_uint64(snapshot_coordinator_poll_interval_ms);
DECLARE_int32(tserver_heartbeat_metrics_interval_ms);
DECLARE_int32(yb_client_admin_operation_timeout_sec);
DECLARE_bool(ysql_enable_auto_analyze);
DECLARE_bool(ysql_enable_auto_analyze_infra);
DECLARE_string(ysql_hba_conf_csv);
DECLARE_int32(ysql_sequence_cache_minval);
DECLARE_int32(ysql_clone_pg_schema_rpc_timeout_ms);
DECLARE_uint32(TEST_clone_pg_schema_delay_ms);
DECLARE_int32(ysql_tablespace_info_refresh_secs);
DECLARE_bool(TEST_fail_clone_pg_schema);
DECLARE_bool(TEST_fail_clone_tablets);
DECLARE_bool(TEST_pause_before_enabling_db_connections);
DECLARE_string(TEST_mini_cluster_pg_host_port);
DECLARE_bool(TEST_skip_deleting_split_tablets);
DECLARE_uint64(TEST_sleep_before_hybrid_time_filter_compaction_ms);
DECLARE_bool(yb_enable_read_committed_isolation);
DECLARE_bool(ysql_enable_write_pipelining);
DECLARE_bool(ysql_enable_concurrent_ddl);
DECLARE_bool(enable_object_locking_for_table_locks);
DECLARE_bool(ysql_yb_ddl_transaction_block_enabled);

namespace yb {
namespace tserver {
METRIC_DECLARE_gauge_uint64(ts_data_size);
METRIC_DECLARE_gauge_uint64(ts_active_data_size);
}
namespace master {

constexpr auto kInterval = 20s;
constexpr auto kRetention = RegularBuildVsDebugVsSanitizers(10min, 18min, 10min);

YB_DEFINE_ENUM(YsqlColocationConfig, (kNotColocated)(kDBColocated));

using namespace std::chrono_literals;

Result<TxnSnapshotRestorationId> RestoreSnapshotSchedule(
    MasterBackupProxy* proxy, const SnapshotScheduleId& schedule_id, const HybridTime& ht,
    MonoDelta timeout) {
  rpc::RpcController controller;
  controller.set_timeout(timeout);
  master::RestoreSnapshotScheduleRequestPB req;
  master::RestoreSnapshotScheduleResponsePB resp;
  req.set_snapshot_schedule_id(schedule_id.data(), schedule_id.size());
  req.set_restore_ht(ht.ToUint64());
  RETURN_NOT_OK(proxy->RestoreSnapshotSchedule(req, &resp, &controller));
  if (resp.has_error()) {
    return StatusFromPB(resp.error().status());
  }
  return FullyDecodeTxnSnapshotRestorationId(resp.restoration_id());
}

Result<google::protobuf::RepeatedPtrField<RestorationInfoPB>> ListSnapshotRestorations(
    MasterBackupProxy* proxy, const TxnSnapshotRestorationId& restoration_id, MonoDelta timeout) {
  rpc::RpcController controller;
  controller.set_timeout(timeout);
  master::ListSnapshotRestorationsRequestPB req;
  master::ListSnapshotRestorationsResponsePB resp;
  if (restoration_id) {
    req.set_restoration_id(restoration_id.data(), restoration_id.size());
  }
  RETURN_NOT_OK(proxy->ListSnapshotRestorations(req, &resp, &controller));
  if (resp.has_status()) {
    return StatusFromPB(resp.status());
  }
  return resp.restorations();
}

Result<SnapshotScheduleId> CreateSnapshotSchedule(
    MasterBackupProxy* proxy,
    YQLDatabase namespace_type,
    std::string_view namespace_name,
    MonoDelta interval,
    MonoDelta retention_duration,
    MonoDelta timeout) {
  rpc::RpcController controller;
  master::CreateSnapshotScheduleRequestPB req;
  master::CreateSnapshotScheduleResponsePB resp;
  controller.set_timeout(MonoDelta::FromSeconds(10));
  client::YBTableName keyspace;
  master::NamespaceIdentifierPB namespace_id;
  namespace_id.set_database_type(namespace_type);
  namespace_id.set_name(std::string{namespace_name});
  keyspace.GetFromNamespaceIdentifierPB(namespace_id);
  auto* options = req.mutable_options();
  auto* filter_tables = options->mutable_filter()->mutable_tables()->mutable_tables();
  keyspace.SetIntoTableIdentifierPB(filter_tables->Add());
  options->set_interval_sec(std::llround(interval.ToSeconds()));
  options->set_retention_duration_sec(std::llround(retention_duration.ToSeconds()));
  RETURN_NOT_OK(proxy->CreateSnapshotSchedule(req, &resp, &controller));
  return FullyDecodeSnapshotScheduleId(resp.snapshot_schedule_id());
}

Result<SnapshotScheduleInfoPB> GetSnapshotSchedule(
    MasterBackupProxy* proxy, const SnapshotScheduleId& id) {
  rpc::RpcController controller;
  ListSnapshotSchedulesRequestPB req;
  ListSnapshotSchedulesResponsePB resp;
  req.set_snapshot_schedule_id(id.data(), id.size());
  controller.set_timeout(10s);
  RETURN_NOT_OK(proxy->ListSnapshotSchedules(req, &resp, &controller));
  SCHECK_EQ(resp.schedules_size(), 1, NotFound, "Wrong number of schedules");
  return resp.schedules().Get(0);
}

Status DeleteSnapshotSchedule(MasterBackupProxy* proxy, const SnapshotScheduleId& id) {
  rpc::RpcController controller;
  master::DeleteSnapshotScheduleRequestPB req;
  master::DeleteSnapshotScheduleResponsePB resp;
  controller.set_timeout(MonoDelta::FromSeconds(10));
  req.set_snapshot_schedule_id(id.data(), id.size());
  return proxy->DeleteSnapshotSchedule(req, &resp, &controller);
}

Result<TxnSnapshotId> WaitNewSnapshot(MasterBackupProxy* proxy, const SnapshotScheduleId& id) {
  LOG(INFO) << "WaitNewSnapshot, schedule id: " << id;
  TxnSnapshotId last_snapshot_id;
  TxnSnapshotId new_snapshot_id;
  RETURN_NOT_OK(WaitFor(
      [&proxy, &id, &last_snapshot_id, &new_snapshot_id]() -> Result<bool> {
        // If there's a master leader failover then we should wait for the next cycle.
        auto schedule_info = VERIFY_RESULT(GetSnapshotSchedule(proxy, id));
        auto& snapshots = schedule_info.snapshots();
        if (snapshots.empty()) {
          return false;
        }
        auto snapshot_id = VERIFY_RESULT(FullyDecodeTxnSnapshotId(
            snapshots[snapshots.size() - 1].id()));
        LOG(INFO) << "WaitNewSnapshot, last snapshot id: " << snapshot_id;
        if (last_snapshot_id.IsNil()) {
          last_snapshot_id = snapshot_id;
          return false;
        }
        if (last_snapshot_id != snapshot_id) {
          new_snapshot_id = snapshot_id;
          return true;
        } else {
          return false;
        }
      },
      kInterval * 5, "Wait new schedule snapshot"));
  return new_snapshot_id;
}

Status WaitForRestoration(
    MasterBackupProxy* proxy, const TxnSnapshotRestorationId& restoration_id, MonoDelta timeout) {
  auto condition = [proxy, &restoration_id, timeout]() -> Result<bool> {
    auto restorations_status = ListSnapshotRestorations(proxy, restoration_id, timeout);
    RETURN_NOT_OK_RET(ResultToStatus(restorations_status), false);
    google::protobuf::RepeatedPtrField<RestorationInfoPB> restorations = *restorations_status;
    for (const auto& restoration : restorations) {
      if (!(VERIFY_RESULT(FullyDecodeTxnSnapshotRestorationId(restoration.id())) ==
            restoration_id)) {
        continue;
      }
      return restoration.entry().state() == SysSnapshotEntryPB::RESTORED;
    }
    return false;
  };
  return WaitFor(condition, timeout, "Waiting for restoration to complete");
}

Status WaitForSnapshotComplete(
    MasterBackupProxy* proxy, const TxnSnapshotId& snapshot_id, bool check_deleted = false) {
  return WaitFor(
      [&]() -> Result<bool> {
        master::ListSnapshotsRequestPB req;
        master::ListSnapshotsResponsePB resp;
        rpc::RpcController rpc;
        rpc.set_timeout(30s * kTimeMultiplier);
        req.set_snapshot_id(snapshot_id.data(), snapshot_id.size());
        Status s = proxy->ListSnapshots(req, &resp, &rpc);
        // If snapshot is cleaned up and we are waiting for a delete
        // then succeed this call.
        if (check_deleted && !s.ok() && s.IsNotFound()) {
          return true;
        }
        if (resp.has_error()) {
          Status s = StatusFromPB(resp.error().status());
          if (check_deleted && s.IsNotFound()) {
            return true;
          }
          return s;
        }
        if (resp.snapshots_size() != 1) {
          return STATUS(
              IllegalState, Format("There should be exactly one snapshot of id $0", snapshot_id));
        }
        if (check_deleted) {
          return resp.snapshots(0).entry().state() == master::SysSnapshotEntryPB::DELETED;
        }
        return resp.snapshots(0).entry().state() == master::SysSnapshotEntryPB::COMPLETE;
      },
      30s * kTimeMultiplier, "Waiting for snapshot to complete");
}

Result<SnapshotInfoPB> WaitScheduleSnapshot(
    MasterBackupProxy* proxy, const SnapshotScheduleId& id, MonoDelta duration,
    uint32_t num_snapshots = 1) {
  SnapshotInfoPB snapshot;
  RETURN_NOT_OK(WaitFor(
      [proxy, id, num_snapshots, &snapshot]() -> Result<bool> {
        // If there's a master leader failover then we should wait for the next cycle.
        auto schedule = VERIFY_RESULT(GetSnapshotSchedule(proxy, id));
        if ((uint32_t)schedule.snapshots_size() < num_snapshots) {
          return false;
        }
        snapshot = schedule.snapshots()[schedule.snapshots_size() - 1];
        return true;
      },
      duration, Format("Wait for schedule to have $0 snapshots", num_snapshots)));

  // Wait for the present time to become at-least the time chosen by the snapshot.
  auto snapshot_time_string = snapshot.entry().snapshot_hybrid_time();
  HybridTime snapshot_ht = HybridTime::FromPB(snapshot_time_string);

  RETURN_NOT_OK(WaitFor(
      [&snapshot_ht]() -> Result<bool> {
        Timestamp current_time(VERIFY_RESULT(WallClock()->Now()).time_point);
        HybridTime current_ht = HybridTime::FromMicros(current_time.ToInt64());
        return snapshot_ht <= current_ht;
      },
      duration, "Wait Snapshot Time Elapses"));
  return snapshot;
}

Result<master::SnapshotInfoPB> ExportSnapshot(
    MasterBackupProxy* proxy, const TxnSnapshotId& snapshot_id, bool prepare_for_backup = true) {
  master::ListSnapshotsRequestPB req;
  master::ListSnapshotsResponsePB resp;
  rpc::RpcController rpc;
  rpc.set_timeout(30s * kTimeMultiplier);
  req.set_snapshot_id(snapshot_id.data(), snapshot_id.size());
  req.set_prepare_for_backup(prepare_for_backup);
  Status s = proxy->ListSnapshots(req, &resp, &rpc);
  LOG(INFO) << Format("ExportSnapshot response is: $0", resp.ShortDebugString());
  if (!s.ok()) {
    return s;
  }
  if (resp.snapshots_size() != 1) {
    return STATUS(
        IllegalState, Format("There should be exactly one snapshot of id $0", snapshot_id));
  }
  return resp.snapshots(0);
}

class MasterSnapshotTest : public YBMiniClusterTestBase<MiniCluster> {
 public:
  void SetUp() override {
    YBMiniClusterTestBase::SetUp();
    MiniClusterOptions opts;
    opts.num_tablet_servers = 1;
    cluster_ = std::make_unique<MiniCluster>(opts);
    ASSERT_OK(cluster_->Start());
    client_ =
        ASSERT_RESULT(client::YBClientBuilder()
                          .add_master_server_addr(cluster_->mini_master()->bound_rpc_addr_str())
                          .Build());
    messenger_ = ASSERT_RESULT(rpc::MessengerBuilder("test-msgr").set_num_reactors(1).Build());
    proxy_cache_ = std::make_unique<rpc::ProxyCache>(messenger_.get());
    backup_proxy_ = std::make_unique<MasterBackupProxy>(
        proxy_cache_.get(), cluster_->mini_master()->bound_rpc_addr());
  }

  Result<client::YBSchema> CreateTestSchema() {
    client::YBSchemaBuilder b;
    b.AddColumn("key")->Type(DataType::INT32)->NotNull()->HashPrimaryKey();
    b.AddColumn("v1")->Type(DataType::INT64)->NotNull();
    b.AddColumn("v2")->Type(DataType::STRING)->NotNull();
    client::YBSchema schema;
    RETURN_NOT_OK(b.Build(&schema));
    return schema;
  }

  LeaderEpoch CurrentLeaderEpoch() {
    return LeaderEpoch(
        cluster_->mini_master()->catalog_manager().leader_ready_term(),
        cluster_->mini_master()->sys_catalog().pitr_count());
  }

 protected:
  void DoTearDown() override {
    messenger_->Shutdown();
    YBMiniClusterTestBase::DoTearDown();
  }

  std::unique_ptr<client::YBClient> client_;
  std::unique_ptr<MasterBackupProxy> backup_proxy_;

 private:
  std::unique_ptr<rpc::Messenger> messenger_;
  std::unique_ptr<rpc::ProxyCache> proxy_cache_;
};

TEST_F(MasterSnapshotTest, FailSysCatalogWriteWithStaleTable) {
  auto first_epoch = CurrentLeaderEpoch();
  const auto timeout = MonoDelta::FromSeconds(20);
  client::YBTableName table_name(YQL_DATABASE_CQL, "my_keyspace", "test_table");
  ASSERT_OK(client_->CreateNamespaceIfNotExists(
      table_name.namespace_name(), table_name.namespace_type()));
  SnapshotScheduleId schedule_id = ASSERT_RESULT(CreateSnapshotSchedule(
      backup_proxy_.get(), table_name.namespace_type(), table_name.namespace_name(),
      MonoDelta::FromSeconds(60), MonoDelta::FromSeconds(600), timeout));
  ASSERT_OK(WaitScheduleSnapshot(backup_proxy_.get(), schedule_id, timeout));

  auto table_creator = client_->NewTableCreator();
  auto schema = ASSERT_RESULT(CreateTestSchema());
  ASSERT_OK(
      table_creator->table_name(table_name).schema(&schema).num_tablets(1).wait(true).Create());

  auto yb_table_info = ASSERT_RESULT(client_->GetYBTableInfo(table_name));
  LOG(INFO) << "Getting table info,";
  auto table_info =
      cluster_->mini_master()->catalog_manager_impl().GetTableInfo(yb_table_info.table_id);
  ASSERT_TRUE(table_info != nullptr);
  Timestamp time(ASSERT_RESULT(WallClock()->Now()).time_point);
  HybridTime ht = ASSERT_RESULT(HybridTime::ParseHybridTime(time.ToString()));
  LOG(INFO) << "Performing restoration.";
  auto restoration_id =
      ASSERT_RESULT(RestoreSnapshotSchedule(backup_proxy_.get(), schedule_id, ht, timeout));
  LOG(INFO) << "Waiting for restoration.";
  ASSERT_OK(WaitForRestoration(backup_proxy_.get(), restoration_id, timeout));

  LOG(INFO) << "Restoration finished.";
  {
    auto table_lock = table_info->LockForWrite();
    table_lock.mutable_data()->pb.set_parent_table_id("fnord");
    LOG(INFO) << Format(
        "Writing with stale epoch: $0, $1", first_epoch.leader_term, first_epoch.pitr_count);
    ASSERT_NOK(cluster_->mini_master()->sys_catalog().Upsert(first_epoch, table_info));
    auto post_restore_epoch = CurrentLeaderEpoch();
    LOG(INFO) << Format(
        "Writing with fresh epoch: $0, $1", post_restore_epoch.leader_term,
        post_restore_epoch.pitr_count);
    ASSERT_OK(cluster_->mini_master()->sys_catalog().Upsert(post_restore_epoch, table_info));
  }
}

TEST_F(MasterSnapshotTest, ListSnapshotSchedulesHasNoSnapshotDetails) {
  const auto timeout = MonoDelta::FromSeconds(20);
  client::YBTableName table_name(YQL_DATABASE_CQL, "my_keyspace", "test_table");
  ASSERT_OK(client_->CreateNamespaceIfNotExists(
      table_name.namespace_name(), table_name.namespace_type()));

  auto table_creator = client_->NewTableCreator();
  auto schema = ASSERT_RESULT(CreateTestSchema());
  ASSERT_OK(
      table_creator->table_name(table_name).schema(&schema).num_tablets(1).wait(true).Create());

  SnapshotScheduleId schedule_id = ASSERT_RESULT(CreateSnapshotSchedule(
      backup_proxy_.get(), table_name.namespace_type(), table_name.namespace_name(),
      MonoDelta::FromSeconds(1), MonoDelta::FromSeconds(60), timeout));
  LOG(INFO) << "Created schedule: " << schedule_id;

  auto snapshot = ASSERT_RESULT(WaitScheduleSnapshot(backup_proxy_.get(), schedule_id, timeout));
  auto& sys_snapshot_entry = snapshot.entry();
  EXPECT_THAT(sys_snapshot_entry.entries(), testing::IsEmpty()) << Format(
      "Schedule $0 has a snapshot $1 containing sys row entries: $2", schedule_id, snapshot.id(),
      snapshot.DebugString());
  EXPECT_THAT(snapshot.backup_entries(), testing::IsEmpty())
      << Format("Snapshot $0 includes backup details: $1", snapshot.id(), snapshot.DebugString());
}

class PostgresMiniClusterTest : public pgwrapper::PgMiniTestBase {
 public:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_snapshot_coordinator_poll_interval_ms) = 250;
    pgwrapper::PgMiniTestBase::SetUp();
  }

  MiniCluster* mini_cluster() { return cluster_.get(); }

  Result<TableInfoPtr> GetTable(const std::string& table_name, const std::string& db_name) {
    auto leader_master = VERIFY_RESULT(cluster_->GetLeaderMiniMaster());
    for (const auto& table : leader_master->catalog_manager_impl().GetTables(GetTablesMode::kAll)) {
      if (table->name() == table_name && table->namespace_name() == db_name) {
        return table;
      }
    }
    return STATUS_FORMAT(NotFound, "Table $0 not found", table_name);
  }

  Status CreateDatabase(
      std::string_view namespace_name,
      master::YsqlColocationConfig colocated = master::YsqlColocationConfig::kNotColocated) {
    auto conn = VERIFY_RESULT(Connect());
    RETURN_NOT_OK(conn.ExecuteFormat(
        "CREATE DATABASE $0$1", namespace_name,
        colocated == master::YsqlColocationConfig::kDBColocated ? " with colocation = true" : ""));
    return Status::OK();
  }

  Result<Timestamp> GetCurrentTime() {
    // IMPORTANT NOTE: THE SLEEP IS TEMPORARY AND
    // SHOULD BE REMOVED ONCE GH#12796 IS FIXED.
    SleepFor(MonoDelta::FromSeconds(4 * kTimeMultiplier));
    auto time = Timestamp(VERIFY_RESULT(WallClock()->Now()).time_point);
    LOG(INFO) << "Time to restore: " << time.ToHumanReadableTime();
    return time;
  }
};

class MasterExportSnapshotTest
    : public PostgresMiniClusterTest,
      public ::testing::WithParamInterface<master::YsqlColocationConfig> {
 public:
  void SetUp() override {
    // The snapshot generated as of a time reflects the tablet consensus state at that time, while
    // the ground truth export reflects the current one. A load balancer leader move in between
    // makes them differ, so keep tablet leadership stable.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_load_balancing) = false;
    PostgresMiniClusterTest::SetUp();
    messenger_ = ASSERT_RESULT(rpc::MessengerBuilder("test-msgr").set_num_reactors(1).Build());
    proxy_cache_ = std::make_unique<rpc::ProxyCache>(messenger_.get());
    backup_proxy = std::make_unique<master::MasterBackupProxy>(
        proxy_cache_.get(), mini_cluster()->mini_master()->bound_rpc_addr());
    admin_proxy = std::make_unique<master::MasterAdminProxy>(
        proxy_cache_.get(), mini_cluster()->mini_master()->bound_rpc_addr());
    client_ =
        ASSERT_RESULT(client::YBClientBuilder()
                          .add_master_server_addr(cluster_->mini_master()->bound_rpc_addr_str())
                          .Build());
    ASSERT_OK(CreateDatabaseWithSnapshotSchedule(GetParam()));
  }

  Status CreateDatabaseWithSnapshotSchedule(
      master::YsqlColocationConfig colocated = master::YsqlColocationConfig::kNotColocated) {
    RETURN_NOT_OK(CreateDatabase(kNamespaceName, colocated));
    LOG(INFO) << "Database created.";
    schedule_id = VERIFY_RESULT(CreateSnapshotSchedule(
        backup_proxy.get(), YQL_DATABASE_PGSQL, kNamespaceName, kInterval, kRetention, timeout));
    RETURN_NOT_OK(WaitScheduleSnapshot(backup_proxy.get(), schedule_id, timeout));
    return Status::OK();
  }

 protected:
  const std::string kNamespaceName = "testdb";
  const MonoDelta timeout = MonoDelta::FromSeconds(30);
  SnapshotScheduleId schedule_id = SnapshotScheduleId::Nil();
  std::unique_ptr<rpc::Messenger> messenger_;
  std::unique_ptr<rpc::ProxyCache> proxy_cache_;
  std::unique_ptr<master::MasterBackupProxy> backup_proxy;
  std::unique_ptr<master::MasterAdminProxy> admin_proxy;
  std::unique_ptr<client::YBClient> client_;
};

INSTANTIATE_TEST_CASE_P(
    Colocation, MasterExportSnapshotTest,
    ::testing::Values(
        master::YsqlColocationConfig::kNotColocated, master::YsqlColocationConfig::kDBColocated));

// Test that export_snapshot_from_schedule as of time generates correct SnapshotInfoPB.
// 1. Create some tables.
// 2. Mark time t and wait for a new snapshot to be created as part of the snapshot schedule.
// 3. export_snapshot to generate the SnapshotInfoPB as of current time. It is the traditional
// export_snapshot command (not the new command) to serve as ground truth.
// 4. Create more tables.
// 5. Generate snapshotInfo from schedule using the time t.
// 6. Assert the output of 5 and 3 are the same (after removing PITR related fields from 3).
TEST_P(MasterExportSnapshotTest, ExportSnapshotAsOfTime) {
  auto conn = ASSERT_RESULT(ConnectToDB(kNamespaceName));
  // 1.
  LOG(INFO) << Format("Create tables t1,t2");
  ASSERT_OK(conn.Execute("CREATE TABLE t1 (key INT PRIMARY KEY, value INT)"));
  ASSERT_OK(conn.Execute("CREATE TABLE t2 (key INT PRIMARY KEY, c1 TEXT, c2 TEXT)"));
  // 2.
  Timestamp time = ASSERT_RESULT(GetCurrentTime());
  LOG(INFO) << Format("current timestamp is: {$0}", time);

  // 3.
  auto decoded_snapshot_id = ASSERT_RESULT(WaitNewSnapshot(backup_proxy.get(), schedule_id));
  ASSERT_OK(WaitForSnapshotComplete(backup_proxy.get(), decoded_snapshot_id));
  master::SnapshotInfoPB ground_truth =
      ASSERT_RESULT(ExportSnapshot(backup_proxy.get(), decoded_snapshot_id));
  // 4.
  ASSERT_OK(conn.Execute("CREATE TABLE t3 (key INT PRIMARY KEY, c1 INT, c2 TEXT, c3 TEXT)"));
  ASSERT_OK(conn.Execute("ALTER TABLE t2 ADD COLUMN new_col TEXT"));
  // 5.
  LOG(INFO) << Format(
      "Exporting snapshot from snapshot schedule: $0, Hybrid time = $1", schedule_id, time);
  auto deadline = CoarseMonoClock::Now() + timeout;
  auto [snapshot_info_as_of_time, not_snapshotted_tablets, _] = ASSERT_RESULT(
      mini_cluster()
          ->mini_master()
          ->catalog_manager_impl()
          .GenerateSnapshotInfoFromScheduleForClone(
              schedule_id, HybridTime::FromMicros(static_cast<uint64>(time.ToInt64())), deadline));
  // 6.
  // Clear PITR related fields from ground_truth as these fields are cleared when generating
  // snapshotInfo as of time.
  ground_truth.mutable_entry()->clear_schedule_id();
  ground_truth.mutable_entry()->clear_previous_snapshot_hybrid_time();
  LOG(INFO) << Format("SnapshotInfoPB ground_truth: $0", ground_truth.ShortDebugString());
  LOG(INFO) << Format(
      "SnapshotInfoPB as of time=$0 :$1", time, snapshot_info_as_of_time.ShortDebugString());
  std::string diff;
  ASSERT_TRUE(
      pb_util::ArePBsEqual(std::move(ground_truth), std::move(snapshot_info_as_of_time), &diff))
      << diff;
  messenger_->Shutdown();
}

// Test that export_snapshot_from_schedule as of time doesn't include hidden tables in
// SnapshotInfoPB.
TEST_P(MasterExportSnapshotTest, ExportSnapshotAsOfTimeWithHiddenTables) {
  auto conn = ASSERT_RESULT(ConnectToDB(kNamespaceName));
  // 1. Create table t1, then delete it to mark it as hidden and then recreate table t1.
  LOG(INFO) << Format("Create tables t1");
  ASSERT_OK(conn.Execute("CREATE TABLE t1 (key INT PRIMARY KEY, value INT)"));
  ASSERT_OK(conn.Execute("DROP TABLE t1"));
  ASSERT_OK(conn.Execute("CREATE TABLE t1 (key INT PRIMARY KEY, value INT)"));

  // 2. Mark time t and wait for a new snapshot to be created as part of the snapshot schedule.
  Timestamp time = ASSERT_RESULT(GetCurrentTime());
  LOG(INFO) << Format("current timestamp is: {$0}", time);

  // 3. export_snapshot to generate the SnapshotInfoPB as of current time. It is the traditional
  // export_snapshot command (not the new command) to serve as ground truth.
  auto decoded_snapshot_id = ASSERT_RESULT(WaitNewSnapshot(backup_proxy.get(), schedule_id));
  ASSERT_OK(WaitForSnapshotComplete(backup_proxy.get(), decoded_snapshot_id));
  master::SnapshotInfoPB ground_truth =
      ASSERT_RESULT(ExportSnapshot(backup_proxy.get(), decoded_snapshot_id));
  // 4. Create another table that shouldn't be included in generate snapshot as of time
  ASSERT_OK(conn.Execute("CREATE TABLE t2 (key INT PRIMARY KEY, c1 TEXT, c2 TEXT)"));
  // 5. Generate snapshotInfo from schedule using the time t.
  LOG(INFO) << Format(
      "Exporting snapshot from snapshot schedule: $0, Hybrid time = $1", schedule_id, time);
  auto deadline = CoarseMonoClock::Now() + timeout;
  auto [snapshot_info_as_of_time, not_snapshotted_tablets, _] = ASSERT_RESULT(
      mini_cluster()
          ->mini_master()
          ->catalog_manager_impl()
          .GenerateSnapshotInfoFromScheduleForClone(
              schedule_id, HybridTime::FromMicros(static_cast<uint64>(time.ToInt64())), deadline));
  // 6. Assert the output of 5 and 3 are the same (after removing PITR related fields from 3).
  ground_truth.mutable_entry()->clear_schedule_id();
  ground_truth.mutable_entry()->clear_previous_snapshot_hybrid_time();
  LOG(INFO) << Format("SnapshotInfoPB ground_truth: $0", ground_truth.ShortDebugString());
  LOG(INFO) << Format(
      "SnapshotInfoPB as of time=$0 :$1", time, snapshot_info_as_of_time.ShortDebugString());
  std::string diff;
  ASSERT_TRUE(
      pb_util::ArePBsEqual(std::move(ground_truth), std::move(snapshot_info_as_of_time), &diff))
      << diff;
  messenger_->Shutdown();
}

class PgCloneInitiallyEmptyDBTest : public PostgresMiniClusterTest {
 protected:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_load_balancer_initial_delay_secs) = 0;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_tablespace_info_refresh_secs) = 1;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_cleanup_split_tablets_interval_sec) = 1;
    PostgresMiniClusterTest::SetUp();
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_mini_cluster_pg_host_port) = pg_host_port().ToString();
    ASSERT_OK(CreateProxies());
    ASSERT_OK(CreateSourceDbAndSnapshotSchedule(ColocateDatabase()));
  }

  virtual Status CreateProxies() {
    messenger_ = VERIFY_RESULT(rpc::MessengerBuilder("test-msgr").set_num_reactors(1).Build());
    proxy_cache_ = std::make_unique<rpc::ProxyCache>(messenger_.get());
    auto* master = VERIFY_RESULT(mini_cluster()->GetLeaderMiniMaster());
    master_admin_proxy_ = std::make_unique<MasterAdminProxy>(
        proxy_cache_.get(), master->bound_rpc_addr());
    master_backup_proxy_ = std::make_shared<MasterBackupProxy>(
        proxy_cache_.get(), master->bound_rpc_addr());
    return Status::OK();
  }

  Status CreateSourceDbAndSnapshotSchedule(master::YsqlColocationConfig colocated) {
    RETURN_NOT_OK(CreateDatabase(kSourceNamespaceName, colocated));
    source_conn_ = std::make_unique<pgwrapper::PGConn>(
        VERIFY_RESULT(ConnectToDB(std::string{kSourceNamespaceName})));
    schedule_id_ = VERIFY_RESULT(CreateSnapshotSchedule(
        master_backup_proxy_.get(), YQL_DATABASE_PGSQL, kSourceNamespaceName,
        snapshot_schedule_interval(), kRetention, kTimeout));
    RETURN_NOT_OK(WaitScheduleSnapshot(master_backup_proxy_.get(), schedule_id_, kTimeout));
    return Status::OK();
  }

  void DoTearDown() override {
    messenger_->Shutdown();
    PostgresMiniClusterTest::DoTearDown();
  }

  Status SplitTablet(const TabletId& tablet_id) {
    SplitTabletRequestPB req;
    SplitTabletResponsePB resp;
    rpc::RpcController controller;
    controller.set_timeout(30s);
    req.set_tablet_id(tablet_id);
    RETURN_NOT_OK(master_admin_proxy_->SplitTablet(req, &resp, &controller));
    SCHECK_FORMAT(
        !resp.has_error(), InternalError, "SplitTablet RPC failed. Error: $0",
        resp.error().ShortDebugString());
    return Status::OK();
  }

  virtual master::YsqlColocationConfig ColocateDatabase() {
    return master::YsqlColocationConfig::kNotColocated;
  }

  virtual std::chrono::seconds snapshot_schedule_interval() {
    return kInterval;
  }

  std::unique_ptr<rpc::Messenger> messenger_;
  std::unique_ptr<rpc::ProxyCache> proxy_cache_;
  std::shared_ptr<MasterAdminProxy> master_admin_proxy_;
  std::shared_ptr<MasterBackupProxy> master_backup_proxy_;
  std::unique_ptr<pgwrapper::PGConn> source_conn_;
  SnapshotScheduleId schedule_id_ = SnapshotScheduleId::Nil();

  const std::string kSourceNamespaceName = "testdb";
  const std::string kSourceTableName = "t1";
  const std::string kTargetNamespaceName1 = "testdb_clone1";
  const std::string kTargetNamespaceName2 = "testdb_clone2";
  const MonoDelta kTimeout = MonoDelta::FromSeconds(30);
};

class PgCloneTest : public PgCloneInitiallyEmptyDBTest {
 protected:
  void SetUp() override {
    PgCloneInitiallyEmptyDBTest::SetUp();
    ASSERT_OK(source_conn_->ExecuteFormat(
        "CREATE TABLE $0 (key INT PRIMARY KEY, value INT)", kSourceTableName));
  }

  // Creates a table with a vector index and inserts even ids, then odd ids, returning the time
  // between the two batches.
  // Each clone replays hundreds of pgvector DDLs, which takes minutes in sanitizer builds, so the
  // vector index tests do one clone each to fit the test timeout.
  Result<Timestamp> SetUpVectorIndexTable() {
    RETURN_NOT_OK(source_conn_->Execute("CREATE EXTENSION vector"));
    RETURN_NOT_OK(source_conn_->Execute(
        "CREATE TABLE test (id bigserial PRIMARY KEY, embedding vector(1))"));
    RETURN_NOT_OK(source_conn_->Execute(
        "CREATE INDEX test_vi ON test USING ybhnsw (embedding vector_l2_ops)"));
    for (int i = 0; i <= 10; i += 2) {
      RETURN_NOT_OK(source_conn_->ExecuteFormat("INSERT INTO test VALUES ($0, '[$0]')", i));
    }
    auto timestamp = VERIFY_RESULT(GetCurrentTime());
    for (int i = 1; i <= 10; i += 2) {
      RETURN_NOT_OK(source_conn_->ExecuteFormat("INSERT INTO test VALUES ($0, '[$0]')", i));
    }
    return timestamp;
  }
};

class PgCloneTestWithColocatedDBParam
    : public PgCloneTest,
      public ::testing::WithParamInterface<master::YsqlColocationConfig> {
 public:
  virtual void SetUp() override { PgCloneTest::SetUp(); }

  master::YsqlColocationConfig ColocateDatabase() override { return GetParam(); }
};

INSTANTIATE_TEST_CASE_P(
    Colocation, PgCloneTestWithColocatedDBParam,
    ::testing::Values(
        master::YsqlColocationConfig::kNotColocated, master::YsqlColocationConfig::kDBColocated));

TEST_P(PgCloneTestWithColocatedDBParam, CloneYsqlSyntax) {
  // Basic clone test for PG using the YSQL TEMPLATE syntax.
  // Writes some data before time t and some data after t, and verifies that the cloning as of t
  // creates a clone with only the first set of rows, and cloning after t creates a clone with both
  // sets of rows.

  // Write a row.
  const std::vector<std::tuple<int32_t, int32_t>> kRows = {{1, 10}, {2, 20}};
  ASSERT_OK(source_conn_->ExecuteFormat(
      "INSERT INTO t1 VALUES ($0, $1)", std::get<0>(kRows[0]), std::get<1>(kRows[0])));
  // Write a second row after recording the hybrid time.
  auto timestamp = ASSERT_RESULT(GetCurrentTime());
  ASSERT_OK(source_conn_->ExecuteFormat(
      "INSERT INTO t1 VALUES ($0, $1)", std::get<0>(kRows[1]), std::get<1>(kRows[1])));

  // Clone to ht and verify clone only has the first row.
  ASSERT_OK(source_conn_->ExecuteFormat(
      "CREATE DATABASE $0 TEMPLATE $1 AS OF $2", kTargetNamespaceName1, kSourceNamespaceName,
      timestamp.ToInt64()));
  // Use a scope here and below so we can drop the cloned databases after.
  {
    auto target_conn1 = ASSERT_RESULT(ConnectToDB(kTargetNamespaceName1));
    auto row = ASSERT_RESULT((target_conn1.FetchRow<int32_t, int32_t>("SELECT * FROM t1")));
    ASSERT_EQ(row, kRows[0]);
  }
  ASSERT_OK(source_conn_->ExecuteFormat("DROP DATABASE $0", kTargetNamespaceName1));

  // Clone using the current timestamp (AS OF is not specified) and check that it has both rows.
  ASSERT_OK(source_conn_->ExecuteFormat(
      "CREATE DATABASE $0 TEMPLATE $1", kTargetNamespaceName2, kSourceNamespaceName));
  {
    auto target_conn2 = ASSERT_RESULT(ConnectToDB(kTargetNamespaceName2));
    auto rows = ASSERT_RESULT((target_conn2.FetchRows<int32_t, int32_t>("SELECT * FROM t1")));
    ASSERT_VECTORS_EQ(rows, kRows);
  }
  ASSERT_OK(source_conn_->ExecuteFormat("DROP DATABASE $0", kTargetNamespaceName2));

  // Clone using a timestamp in PG's timestamptz format. It should only have the first row.
  const auto kTargetNamespaceName3 = "testdb_clone3";
  ASSERT_OK(source_conn_->ExecuteFormat(
      "CREATE DATABASE $0 TEMPLATE $1 AS OF '$2'", kTargetNamespaceName3, kSourceNamespaceName,
      timestamp.ToHumanReadableTime()));
  {
    auto target_conn3 = ASSERT_RESULT(ConnectToDB(kTargetNamespaceName3));
    auto row = ASSERT_RESULT((target_conn3.FetchRow<int32_t, int32_t>("SELECT * FROM t1")));
    ASSERT_EQ(row, kRows[0]);
  }
  ASSERT_OK(source_conn_->ExecuteFormat("DROP DATABASE $0", kTargetNamespaceName3));

  // Cloning using a timestamp in Unix seconds should not work.
  const auto kTargetNamespaceName4 = "testdb_clone4";
  auto status = source_conn_->ExecuteFormat(
      "CREATE DATABASE $0 TEMPLATE $1 AS OF $2", kTargetNamespaceName4, kSourceNamespaceName,
      timestamp.ToInt64() / 1000000);
  ASSERT_NOK(status);
  ASSERT_STR_CONTAINS(status.message().ToBuffer(), "invalid clone time type");

  // Verify source rows are unchanged.
  auto rows = ASSERT_RESULT((source_conn_->FetchRows<int32_t, int32_t>("SELECT * FROM t1")));
  ASSERT_VECTORS_EQ(rows, kRows);
}

TEST_F_EX(PgCloneTest, TestOidsAdvancedAfterClone, PgCloneInitiallyEmptyDBTest) {
  ASSERT_OK(source_conn_->Execute("CREATE TABLE my_table (a INT, b INT)"));
  auto timestamp = ASSERT_RESULT(GetCurrentTime());

  ASSERT_OK(source_conn_->ExecuteFormat(
      "CREATE DATABASE $0 TEMPLATE $1 AS OF $2", kTargetNamespaceName1, kSourceNamespaceName,
      timestamp.ToInt64()));

  // Ensure that the DROP below will only hide the table, not delete it.
  SnapshotScheduleId schedule_id = ASSERT_RESULT(CreateSnapshotSchedule(
      master_backup_proxy_.get(), YQL_DATABASE_PGSQL, kTargetNamespaceName1, kInterval, kRetention,
      kTimeout));
  ASSERT_OK(WaitScheduleSnapshot(master_backup_proxy_.get(), schedule_id, kTimeout));

  auto target_conn = ASSERT_RESULT(ConnectToDB(kTargetNamespaceName1));
  ASSERT_OK(target_conn.Execute("DROP TABLE my_table"));

  // At this point, if we have not advanced the normal space OID counter, then we will be attempting
  // to create a table with the same OID as the one we just dropped.  That would fail.
  ASSERT_OK(target_conn.Execute("CREATE TABLE my_table (a INT, b INT)"));
}

TEST_F(PgCloneTest, CloneVectorIndex) {
  auto timestamp = ASSERT_RESULT(SetUpVectorIndexTable());

  LOG(INFO) << "Create clone";
  ASSERT_OK(source_conn_->ExecuteFormat(
      "CREATE DATABASE $0 TEMPLATE $1 AS OF $2", kTargetNamespaceName1, kSourceNamespaceName,
      timestamp.ToInt64()));

  LOG(INFO) << "Read clone";
  {
    auto target_conn = ASSERT_RESULT(ConnectToDB(kTargetNamespaceName1));
    auto row = ASSERT_RESULT((target_conn.FetchAllAsString(
        "SELECT id FROM test ORDER BY embedding <-> '[3.9]' LIMIT 3")));
    ASSERT_EQ(row, "4; 2; 6");
  }
  LOG(INFO) << "Drop clone";
  ASSERT_OK(source_conn_->ExecuteFormat("DROP DATABASE $0", kTargetNamespaceName1));
}

TEST_F(PgCloneTest, CloneVectorIndexLatest) {
  ASSERT_OK(ResultToStatus(SetUpVectorIndexTable()));

  LOG(INFO) << "Create clone";
  ASSERT_OK(source_conn_->ExecuteFormat(
      "CREATE DATABASE $0 TEMPLATE $1", kTargetNamespaceName2, kSourceNamespaceName));

  LOG(INFO) << "Read clone";
  {
    auto target_conn = ASSERT_RESULT(ConnectToDB(kTargetNamespaceName2));
    auto row = ASSERT_RESULT((target_conn.FetchAllAsString(
        "SELECT id FROM test ORDER BY embedding <-> '[3.9]' LIMIT 3")));
    ASSERT_EQ(row, "4; 3; 5");
  }
  LOG(INFO) << "Drop clone";
  ASSERT_OK(source_conn_->ExecuteFormat("DROP DATABASE $0", kTargetNamespaceName2));
}

// Test fixture that enables object locking for table locks. This is required to reproduce GH-27309
// because DROP TABLE only routes through the master's global object lock manager when object
// locking is enabled.
class PgCloneObjectLocksTest : public PgCloneInitiallyEmptyDBTest {
 protected:
  void SetUp() override {
    ToggleDDLMode(/* use_legacy = */ false);
    PgCloneInitiallyEmptyDBTest::SetUp();
  }
};

TEST_F(PgCloneObjectLocksTest, DropTableInCloneWithVectorIndex) {
  ASSERT_OK(source_conn_->Execute("CREATE EXTENSION vector"));
  ASSERT_OK(source_conn_->Execute(
      "CREATE TABLE test (id bigserial PRIMARY KEY, embedding vector(2))"));
  ASSERT_OK(source_conn_->Execute(
      "CREATE INDEX test_vi ON test USING ybhnsw (embedding vector_l2_ops)"));
  for (int i = 0; i < 10; ++i) {
    ASSERT_OK(source_conn_->ExecuteFormat("INSERT INTO test VALUES ($0, '[$0, $0]')", i));
  }

  LOG(INFO) << "Creating clone of source database";
  ASSERT_OK(source_conn_->ExecuteFormat(
      "CREATE DATABASE $0 TEMPLATE $1", kTargetNamespaceName1, kSourceNamespaceName));

  LOG(INFO) << "Verifying the clone can read via the vector index";
  {
    auto target_conn = ASSERT_RESULT(ConnectToDB(kTargetNamespaceName1));
    auto row = ASSERT_RESULT(target_conn.FetchAllAsString(
        "SELECT id FROM test ORDER BY embedding <-> '[3.9, 3.9]' LIMIT 3"));
    ASSERT_EQ(row, "4; 3; 5");
  }

  // The actual reproduction: dropping the table in the clone. Without the fix this hangs until the
  // shared-memory exchange deadline (multiple minutes). Bound the wait via statement_timeout so a
  // regression fails fast instead of stalling the test runner.
  LOG(INFO) << "Dropping the table from the clone";
  {
    auto target_conn = ASSERT_RESULT(ConnectToDB(kTargetNamespaceName1));
    ASSERT_OK(target_conn.Execute("SET statement_timeout = '60s'"));
    ASSERT_OK(target_conn.Execute("DROP TABLE test"));
  }

  // Confirm the namespace itself can be cleaned up afterwards.
  LOG(INFO) << "Dropping the clone database";
  ASSERT_OK(source_conn_->ExecuteFormat("DROP DATABASE $0", kTargetNamespaceName1));

  // Source data should remain intact.
  auto rows = ASSERT_RESULT(source_conn_->FetchRow<int64_t>("SELECT COUNT(*) FROM test"));
  ASSERT_EQ(rows, 10);
}

TEST_F(PgCloneTest, CloneWithAlterDatabaseSet) {
  // Ensure cloning succeeds even when the source database has a ALTER DATABASE.
  ASSERT_OK(source_conn_->ExecuteFormat(
      R"(ALTER DATABASE $0 SET "TimeZone" TO 'US/Central')", kSourceNamespaceName));
  ASSERT_OK(source_conn_->ExecuteFormat(
      "CREATE DATABASE $0 TEMPLATE $1", kTargetNamespaceName1, kSourceNamespaceName));
}

TEST_F(PgCloneTest, CloneWithPgStatistics) {
  ASSERT_OK(source_conn_->Execute("CREATE TABLE my_table (k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(source_conn_->Execute(
      "INSERT INTO my_table SELECT i, i % 3 FROM generate_series(1, 1000) AS i"));
  ASSERT_OK(source_conn_->Execute("ANALYZE my_table"));

  const auto stats_query =
      "SELECT null_frac, avg_width, n_distinct "
      "FROM pg_stats WHERE tablename = 'my_table' ORDER BY attname";
  auto source_stats = ASSERT_RESULT(source_conn_->FetchAllAsString(stats_query));
  LOG(INFO) << "Source stats: " << source_stats;
  ASSERT_FALSE(source_stats.empty());

  ASSERT_OK(source_conn_->ExecuteFormat(
      "CREATE DATABASE $0 TEMPLATE $1", kTargetNamespaceName1, kSourceNamespaceName));

  auto target_conn = ASSERT_RESULT(ConnectToDB(kTargetNamespaceName1));
  auto target_stats = ASSERT_RESULT(target_conn.FetchAllAsString(stats_query));
  LOG(INFO) << "Target stats: " << target_stats;

  ASSERT_EQ(source_stats, target_stats);
}

// A PITR keeps the SST files written after the restore time behind a hybrid time filter, in the
// restored tablets and, for the database's catalog, in the master's sys catalog. Until a
// compaction drops the filtered out entries, a lookup of a key with a filtered out version steps
// over them to the end of the file, so e.g. an UPDATE of every row slows down with the square of
// the rows. The restore triggers that compaction for both.
TEST_F(PgCloneTest, PitrCompactsFilteredFiles) {
  // The sys catalog flushes at each snapshot, so a background compaction would soon drop its
  // filtered files without the trigger. The restore reopens the storages with these options.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_level0_file_num_compaction_trigger) = -1;
  constexpr int64_t kNumRows = 1000;
  ASSERT_OK(source_conn_->ExecuteFormat(
      "INSERT INTO $0 SELECT i, i FROM generate_series(1, $1) i", kSourceTableName, kNumRows));
  auto restore_time = ASSERT_RESULT(GetCurrentTime());
  // Newer versions of every row, and new catalog entries of the database.
  ASSERT_OK(source_conn_->ExecuteFormat("UPDATE $0 SET value = value + 1", kSourceTableName));
  ASSERT_OK(source_conn_->ExecuteFormat("ALTER TABLE $0 ADD COLUMN extra INT", kSourceTableName));
  ASSERT_OK(mini_cluster()->FlushTablets());

  auto restoration_id = ASSERT_RESULT(RestoreSnapshotSchedule(
      master_backup_proxy_.get(), schedule_id_,
      ASSERT_RESULT(HybridTime::ParseHybridTime(restore_time.ToString())), kTimeout));
  ASSERT_OK(WaitForRestoration(master_backup_proxy_.get(), restoration_id, kTimeout));
  auto conn = ASSERT_RESULT(ConnectToDB(kSourceNamespaceName));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int64_t>(Format(
      "SELECT COUNT(*) FROM $0 WHERE value = key", kSourceTableName))), kNumRows);

  auto table = ASSERT_RESULT(GetTable(kSourceTableName, kSourceNamespaceName));
  std::vector<tablet::TabletPtr> tablets;
  for (const auto& peer : ListTableActiveTabletLeadersPeers(mini_cluster(), table->id())) {
    tablets.push_back(ASSERT_RESULT(peer->shared_tablet()));
  }
  ASSERT_FALSE(tablets.empty());
  tablets.push_back(ASSERT_RESULT(
      mini_cluster()->mini_master()->sys_catalog().tablet_peer()->shared_tablet()));
  for (const auto& tablet : tablets) {
    ASSERT_OK(WaitFor([&tablet]() -> Result<bool> {
      for (const auto& file : tablet->regular_db()->GetLiveFilesMetaData()) {
        if (file.largest.user_frontier &&
            down_cast<docdb::ConsensusFrontier&>(*file.largest.user_frontier).HasFilter()) {
          return false;
        }
      }
      return true;
    }, 30s * kTimeMultiplier, Format("Compaction of the filtered files of $0",
                                     tablet->tablet_id())));
  }
}

// A restart while the compaction of the filtered files runs completes, and the tablets and the
// sys catalog compact them when they open again.
TEST_F(PgCloneTest, PitrCompactsFilteredFilesAfterRestart) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_level0_file_num_compaction_trigger) = -1;
  constexpr int64_t kNumRows = 1000;
  ASSERT_OK(source_conn_->ExecuteFormat(
      "INSERT INTO $0 SELECT i, i FROM generate_series(1, $1) i", kSourceTableName, kNumRows));
  auto restore_time = ASSERT_RESULT(GetCurrentTime());
  // Newer versions of every row, and new catalog entries of the database.
  ASSERT_OK(source_conn_->ExecuteFormat("UPDATE $0 SET value = value + 1", kSourceTableName));
  ASSERT_OK(source_conn_->ExecuteFormat("ALTER TABLE $0 ADD COLUMN extra INT", kSourceTableName));
  ASSERT_OK(mini_cluster()->FlushTablets());

  // The restore starts the compactions, which sleep until the shutdown waits for them.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_sleep_before_hybrid_time_filter_compaction_ms) =
      15000 * kTimeMultiplier;
  auto restoration_id = ASSERT_RESULT(RestoreSnapshotSchedule(
      master_backup_proxy_.get(), schedule_id_,
      ASSERT_RESULT(HybridTime::ParseHybridTime(restore_time.ToString())), kTimeout));
  ASSERT_OK(WaitForRestoration(master_backup_proxy_.get(), restoration_id, kTimeout));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_sleep_before_hybrid_time_filter_compaction_ms) = 0;
  source_conn_.reset();
  // The cluster restart stops the tablet servers first, and each waits for its compactions, so the
  // master's would finish before the master stops.
  ASSERT_OK(mini_cluster()->mini_master()->Restart());
  ASSERT_OK(mini_cluster()->RestartSync());

  auto table = ASSERT_RESULT(GetTable(kSourceTableName, kSourceNamespaceName));
  ASSERT_OK(WaitFor([this, &table]() -> Result<bool> {
    auto peers = ListTableActiveTabletLeadersPeers(mini_cluster(), table->id());
    if (peers.empty()) {
      return false;
    }
    std::vector<tablet::TabletPtr> tablets;
    for (const auto& peer : peers) {
      tablets.push_back(VERIFY_RESULT(peer->shared_tablet()));
    }
    tablets.push_back(VERIFY_RESULT(
        mini_cluster()->mini_master()->sys_catalog().tablet_peer()->shared_tablet()));
    for (const auto& tablet : tablets) {
      for (const auto& file : tablet->regular_db()->GetLiveFilesMetaData()) {
        if (file.largest.user_frontier &&
            down_cast<docdb::ConsensusFrontier&>(*file.largest.user_frontier).HasFilter()) {
          return false;
        }
      }
    }
    return true;
  }, 60s * kTimeMultiplier, "Compaction of the filtered files after the restart"));
  auto conn = ASSERT_RESULT(ConnectToDB(kSourceNamespaceName));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int64_t>(Format(
      "SELECT COUNT(*) FROM $0 WHERE value = key", kSourceTableName))), kNumRows);
}

// A clone starts with its SST files hard linked to the source's snapshot. The compaction of the
// files a clone as of a time leaves behind a hybrid time filter takes only the run of files from
// the oldest filtered one, so the older files stay shared, and a table without writes after the
// clone time keeps all of its files shared.
TEST_F(PgCloneTest, CloneAsOfTimeKeepsOlderFilesShared) {
  // A background compaction would merge the older files with the newer ones. The tables are
  // created after, so that their tablets open with it off.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_level0_file_num_compaction_trigger) = -1;
  constexpr int64_t kNumRows = 1000;
  const std::string kUpdatedTableName = "t_updated";
  const std::string kUntouchedTableName = "t_untouched";
  for (const auto& table : {kUpdatedTableName, kUntouchedTableName}) {
    ASSERT_OK(source_conn_->ExecuteFormat(
        "CREATE TABLE $0 (key INT PRIMARY KEY, value INT)", table));
  }
  for (const auto& table : {kUpdatedTableName, kUntouchedTableName}) {
    ASSERT_OK(source_conn_->ExecuteFormat(
        "INSERT INTO $0 SELECT i, i FROM generate_series(1, $1) i", table, kNumRows));
  }
  ASSERT_OK(mini_cluster()->FlushTablets());
  auto clone_time = ASSERT_RESULT(GetCurrentTime());
  ASSERT_OK(source_conn_->ExecuteFormat(
      "UPDATE $0 SET value = value + 1 WHERE key <= $1", kUpdatedTableName, kNumRows / 2));
  ASSERT_OK(mini_cluster()->FlushTablets());

  auto admin_conn = ASSERT_RESULT(Connect());
  ASSERT_OK(admin_conn.ExecuteFormat(
      "CREATE DATABASE $0 TEMPLATE $1 AS OF $2", kTargetNamespaceName1, kSourceNamespaceName,
      clone_time.ToInt64()));
  auto clone_conn = ASSERT_RESULT(ConnectToDB(kTargetNamespaceName1));
  ASSERT_EQ(ASSERT_RESULT(clone_conn.FetchRow<int64_t>(Format(
      "SELECT COUNT(*) FROM $0 WHERE value = key", kUpdatedTableName))), kNumRows);

  // Returns the bytes of the table's SST files in the clone, and the bytes that no longer have a
  // hard link to the source.
  auto clone_bytes = [this](const std::string& table_name) -> Result<std::pair<size_t, size_t>> {
    auto table = VERIFY_RESULT(GetTable(table_name, kTargetNamespaceName1));
    auto peers = ListTableActiveTabletLeadersPeers(mini_cluster(), table->id());
    SCHECK(!peers.empty(), IllegalState, "No clone tablets");
    size_t total = 0;
    size_t unshared = 0;
    for (const auto& peer : peers) {
      auto tablet = VERIFY_RESULT(peer->shared_tablet());
      RETURN_NOT_OK(WaitFor([&tablet]() -> Result<bool> {
        for (const auto& file : tablet->regular_db()->GetLiveFilesMetaData()) {
          if (file.largest.user_frontier &&
              down_cast<docdb::ConsensusFrontier&>(*file.largest.user_frontier).HasFilter()) {
            return false;
          }
        }
        return true;
      }, 30s * kTimeMultiplier, "Compaction of the filtered files"));
      for (const auto& file : tablet->regular_db()->GetLiveFilesMetaData()) {
        struct stat file_stat;
        SCHECK_EQ(stat(file.BaseFilePath().c_str(), &file_stat), 0, IOError, file.BaseFilePath());
        total += file.total_size;
        if (file_stat.st_nlink == 1) {
          unshared += file.total_size;
        }
      }
    }
    return std::make_pair(total, unshared);
  };

  auto [untouched_total, untouched_unshared] = ASSERT_RESULT(clone_bytes(kUntouchedTableName));
  LOG(INFO) << "Untouched table: " << untouched_total << " bytes, unshared "
            << untouched_unshared;
  ASSERT_GT(untouched_total, 0);
  ASSERT_EQ(untouched_unshared, 0);
  auto [updated_total, updated_unshared] = ASSERT_RESULT(clone_bytes(kUpdatedTableName));
  LOG(INFO) << "Updated table: " << updated_total << " bytes, unshared " << updated_unshared;
  // The compaction drops the rows updated after the clone time, so only a small file can remain.
  // A compaction of every file would rewrite the rows written before it too.
  ASSERT_GT(updated_total, 0);
  ASSERT_LT(updated_unshared, updated_total / 4);
}

class TabletDataSizeMetricsTest : public PostgresMiniClusterTest {
 protected:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_data_size_metric_updater_interval_sec) = 1;
    PostgresMiniClusterTest::SetUp();
    messenger_ = ASSERT_RESULT(rpc::MessengerBuilder("test-msgr").set_num_reactors(1).Build());
    proxy_cache_ = std::make_unique<rpc::ProxyCache>(messenger_.get());
    snapshot_util_ = std::make_unique<client::SnapshotTestUtil>();
    snapshot_util_->SetProxy(&client_->proxy_cache());
    snapshot_util_->SetCluster(cluster_.get());
  }

  void DoTearDown() override {
    messenger_->Shutdown();
    PostgresMiniClusterTest::DoTearDown();
  }

  std::unique_ptr<client::SnapshotTestUtil> snapshot_util_;
  std::unique_ptr<rpc::Messenger> messenger_;
  std::unique_ptr<rpc::ProxyCache> proxy_cache_;
};

TEST_F(TabletDataSizeMetricsTest, TotalOnDiskSizeIncludesSnapshots) {
  ASSERT_OK(CreateDatabase("testdb"));
  auto conn = ASSERT_RESULT(ConnectToDB("testdb"));
  ASSERT_OK(conn.Execute(
      "CREATE TABLE t1 (key INT PRIMARY KEY, value INT) SPLIT INTO 1 TABLETS"));
  auto table = ASSERT_RESULT(GetTable("t1", "testdb"));
  auto tablet_id = ASSERT_RESULT(table->GetTablets())[0]->tablet_id();
  auto tablet_peer = ASSERT_RESULT(
      cluster_->mini_tablet_server(0)->server()->tablet_peer_lookup()->GetServingTablet(tablet_id));
  LOG(INFO) << "Tablet id: " << tablet_id;

  // Write some data and create a snapshot (this should create an SST file).
  ASSERT_OK(conn.Execute(
      "INSERT INTO t1 VALUES (generate_series(1,1000), generate_series(1,1000))"));
  ASSERT_RESULT(snapshot_util_->CreateSnapshot(table->id()));

  // Get the on-disk size of the tablet.
  tablet::TabletOnDiskSizeInfo size_before;
  ASSERT_OK(WaitFor([&]() {
    size_before = tablet_peer->GetOnDiskSizeInfo();
    return size_before.sst_files_disk_size > 0 &&
           size_before.total_on_disk_size > size_before.sst_files_disk_size;
  }, 30s, "Wait for on-disk size to include the SST"));

  // Delete the data in the tablet and re-compact. The SST file size should drop to 0.
  ASSERT_OK(conn.Execute("DELETE FROM t1"));
  ASSERT_OK(WaitFor([&]() {
    // Retrigger compactions until this peer has no SST files. This is required because if the
    // delete has only applied on the other two peers, the compaction would not do anything on this
    // peer.
    FlushAndCompactTablets();
    return tablet_peer->GetOnDiskSizeInfo().sst_files_disk_size == 0;
  }, 30s, "Wait for on-disk size to drop after delete"));

  // Once the on-disk size metric updater has run, check that the total on-disk size has not
  // decrease by a significant portion of the size of the SST we deleted.
  SleepFor(FLAGS_data_size_metric_updater_interval_sec * 2s);
  auto size_after = tablet_peer->GetOnDiskSizeInfo();
  auto size_diff = size_before.total_on_disk_size - size_after.total_on_disk_size;
  ASSERT_LT(size_diff, size_before.sst_files_disk_size * 0.9);
}

class TsDataSizeMetricsTest : public PgCloneTest {
 public:
  uint64_t GetTsDataSize() {
    const auto& metric_entity = recorded_tserver_->metric_entity();
    const auto metric =
        metric_entity.FindOrNull<AtomicGauge<uint64_t>>(tserver::METRIC_ts_data_size);
    CHECK_NOTNULL(metric.get());
    return metric->value();
  }

  uint64_t GetTsActiveDataSize() {
    const auto& metric_entity = recorded_tserver_->metric_entity();
    const auto metric =
        metric_entity.FindOrNull<AtomicGauge<uint64_t>>(tserver::METRIC_ts_active_data_size);
    CHECK_NOTNULL(metric.get());
    return metric->value();
  }

 protected:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_data_size_metric_updater_interval_sec) = 1;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_metrics_snapshotter_interval_ms) = 1000;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_tserver_heartbeat_metrics_interval_ms) = 1000;
    PgCloneTest::SetUp();
    recorded_tserver_ = cluster_->mini_tablet_server(0);
  }

  tserver::MiniTabletServer* recorded_tserver_;
};

TEST_F(TsDataSizeMetricsTest, TestSnapshotSchedule) {
  ASSERT_OK(source_conn_->Execute("INSERT INTO t1 VALUES (1, 10)"));
  ASSERT_OK(WaitFor([&]() -> Result<bool> {
    auto ts_data_size = GetTsDataSize();
    auto ts_active_data_size = GetTsActiveDataSize();
    return ts_data_size > 0 && ts_data_size == ts_active_data_size;
  }, 30s, "Wait for both data sizes to be equal and non-zero"));

  // Active data size should be less than total data size after dropping a table which is retained
  // by a snapshot schedule.
  ASSERT_OK(source_conn_->Execute("DROP TABLE t1"));
  ASSERT_OK(WaitFor([&]() -> Result<bool> {
    return GetTsDataSize() > GetTsActiveDataSize();
  }, 30s, "Wait for active data size to be less than total data size"));

  ASSERT_OK(DeleteSnapshotSchedule(master_backup_proxy_.get(), schedule_id_));
  ASSERT_OK(WaitFor([&]() -> Result<bool> {
    return GetTsDataSize() == GetTsActiveDataSize();
  }, 30s, "Wait for both data sizes to be equal"));
}

// Test that hard links are not double-counted by the data size metric updater.
TEST_F(TsDataSizeMetricsTest, Hardlinks) {
  // Drop the table to get the size of just the transaction table.
  ASSERT_OK(source_conn_->ExecuteFormat("DROP TABLE $0", kSourceTableName));
  SleepFor(FLAGS_data_size_metric_updater_interval_sec * 2s);
  auto baseline_size = GetTsActiveDataSize();
  ASSERT_LT(baseline_size, GetTsDataSize());

  // Recreate the table, insert some data, and measure its size.
  ASSERT_OK(source_conn_->ExecuteFormat(
      "CREATE TABLE $0 (key INT PRIMARY KEY, value INT)", kSourceTableName));
  ASSERT_OK(source_conn_->ExecuteFormat(
      "INSERT INTO $0 VALUES (generate_series(1,1000),generate_series(1,1000))", kSourceTableName));
  FlushAndCompactTablets();
  SleepFor(FLAGS_data_size_metric_updater_interval_sec * 2s);
  auto table_size = GetTsActiveDataSize() - baseline_size;
  ASSERT_GE(table_size, 0);

  // Clone the database. The size should not increase by the table size.
  ASSERT_OK(source_conn_->ExecuteFormat(
      "CREATE DATABASE $0 TEMPLATE $1", kTargetNamespaceName1, kSourceNamespaceName));
  SleepFor(FLAGS_data_size_metric_updater_interval_sec * 2s);
  auto size_after_clone = GetTsActiveDataSize();
  ASSERT_LT(size_after_clone - baseline_size, 2 * table_size);
}

TEST_P(PgCloneTestWithColocatedDBParam, CloneWithAlterTableSchema) {
  // Clone to a time before a schema change happened.
  // Writes some data before time t and alter the table schema after t and add some data according
  // to the new schema. Verifies that the cloning as of t creates a clone with the correct schema
  // and only the first row.
  const std::tuple<int32_t, int32_t> kRow = {1, 10};
  const std::tuple<int32_t, int32_t, int32_t> kRowNewSchema = {2, 20, 200};
  ASSERT_OK(source_conn_->ExecuteFormat(
      "INSERT INTO t1 VALUES ($0, $1)", std::get<0>(kRow), std::get<1>(kRow)));

  // Write a second row after recording the hybrid time.
  auto ht = ASSERT_RESULT(GetCurrentTime()).ToInt64();

  ASSERT_OK(source_conn_->ExecuteFormat("ALTER TABLE t1 ADD COLUMN c1 INT"));
  ASSERT_OK(source_conn_->ExecuteFormat(
      "INSERT INTO t1 VALUES ($0, $1, $2)", std::get<0>(kRowNewSchema), std::get<1>(kRowNewSchema),
      std::get<2>(kRowNewSchema)));

  ASSERT_OK(source_conn_->ExecuteFormat(
      "CREATE DATABASE $0 TEMPLATE $1 AS OF $2", kTargetNamespaceName1, kSourceNamespaceName, ht));

  // Verify clone only has the first row.
  auto target_conn = ASSERT_RESULT(ConnectToDB(kTargetNamespaceName1));
  auto rows = ASSERT_RESULT((target_conn.FetchRows<int32_t, int32_t>("SELECT * FROM t1")));
  ASSERT_EQ(rows.size(), 1);
  ASSERT_EQ(rows[0], kRow);
}

// Lowers the admin operation timeout cluster-wide (the in-process master and tservers read the
// flag directly; postgres backends inherit it through their environment), so the delay that
// CloneYsqlDbTimeout injects to exceed it can be 30 s instead of the default 120 s.
class PgCloneTimeoutTest : public PgCloneTest {
 protected:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_yb_client_admin_operation_timeout_sec) =
        30 * kTimeMultiplier;
    PgCloneTest::SetUp();
  }
};

TEST_F_EX(PgCloneTest, CloneYsqlDbTimeout, PgCloneTimeoutTest) {
  // Inject an artificial delay that would make CREATE DATABASE timeout in case clone is using
  // a timeout other than ysql_clone_pg_schema_rpc_timeout_ms.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_clone_pg_schema_delay_ms) =
      FLAGS_yb_client_admin_operation_timeout_sec * 1000;
  auto status = source_conn_->ExecuteFormat(
      "CREATE DATABASE $0 TEMPLATE $1", kTargetNamespaceName1, kSourceNamespaceName);
  ASSERT_OK(status);
}

TEST_F(PgCloneTest, AbortMessage) {
  // Assert that we propagate the error message from the clone operation to the user.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_fail_clone_pg_schema) = true;
  auto status = source_conn_->ExecuteFormat(
      "CREATE DATABASE $0 TEMPLATE $1", kTargetNamespaceName1, kSourceNamespaceName);
  ASSERT_NOK(status);
  ASSERT_STR_CONTAINS(status.message().ToBuffer(), "fail_clone_pg_schema");
}

TEST_F(PgCloneTest, CloneTimeoutExceeded) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_clone_pg_schema_delay_ms) = 10000;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_clone_pg_schema_rpc_timeout_ms) = 1000;
  auto status = source_conn_->ExecuteFormat(
      "CREATE DATABASE $0 TEMPLATE $1", kTargetNamespaceName1, kSourceNamespaceName);
  ASSERT_NOK(status);

  // We have to wait here because the client uses FLAGS_ysql_clone_pg_schema_rpc_timeout_ms as its
  // timeout too, so if it times out before the clone does, the clone will not be in the ABORTED
  // state when we check.
  ASSERT_OK(WaitFor([&]() -> Result<bool> {
    auto row = VERIFY_RESULT(source_conn_->FetchRowAsString(
        "SELECT db_name, parent_db_name, state FROM yb_database_clones()"));
    return row == Format("$0, $1, ABORTED", kTargetNamespaceName1, kSourceNamespaceName);
  }, 10s, "Wait for clone to be aborted"));
  auto error_msg = ASSERT_RESULT((source_conn_->FetchRowAsString(
      "SELECT failure_reason FROM yb_database_clones()")));
  ASSERT_STR_CONTAINS(error_msg, "timed out");
}

TEST_P(PgCloneTestWithColocatedDBParam, CloneAfterDropTable) {
  // Clone to a time before a drop table and check that the table exists with correct data.
  // 1. Create a table and load some data.
  // 2. Mark time t.
  // 3. Drop table.
  // 4. Clone the database as of time t.
  // 5. Check the table exists in the clone with the correct data.
  const std::vector<std::tuple<int32_t, int32_t>> kRows = {{1, 10}};

  ASSERT_OK(source_conn_->ExecuteFormat(
      "INSERT INTO t1 VALUES ($0, $1)", std::get<0>(kRows[0]), std::get<1>(kRows[0])));

  auto clone_to_time = ASSERT_RESULT(GetCurrentTime()).ToInt64();
  // Drop table t1
  ASSERT_OK(source_conn_->ExecuteFormat("DROP TABLE t1"));

  // Perform the clone operation to ht
  ASSERT_OK(source_conn_->ExecuteFormat(
      "CREATE DATABASE $0 TEMPLATE $1 AS OF $2", kTargetNamespaceName1, kSourceNamespaceName,
      clone_to_time));

  // Verify table t1 exists in the clone database and rows are as of ht1.
  auto target_conn = ASSERT_RESULT(ConnectToDB(kTargetNamespaceName1));
  auto row = ASSERT_RESULT((target_conn.FetchRow<int32_t, int32_t>("SELECT * FROM t1")));
  ASSERT_EQ(row, kRows[0]);
}

TEST_P(PgCloneTestWithColocatedDBParam, CloneAfterDropIndex) {
  // (Auto-Analyze #28427)
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_auto_analyze) = false;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_auto_analyze_infra) = false;
  // Clone to a time before a drop index and check that the index exists with correct data.
  // 1. Create a table and load some data.
  // 2. Create an index on the table.
  // 3. Mark time t.
  // 4. Drop index.
  // 5. Clone the database as of time t.
  // 6. Check the index exists in the clone with the correct data.
  const std::vector<std::tuple<int32_t, int32_t>> kRows = {{1, 10}};
  const std::string kIndexName = "t1_v_idx";

  ASSERT_OK(source_conn_->ExecuteFormat(
      "INSERT INTO t1 VALUES ($0, $1)", std::get<0>(kRows[0]), std::get<1>(kRows[0])));

  ASSERT_OK(source_conn_->ExecuteFormat("CREATE INDEX $0 ON t1(value)", kIndexName));

  // Scans should use the index now.
  auto is_index_scan = ASSERT_RESULT(
      source_conn_->HasIndexScan(Format("SELECT * FROM t1 where value=$0", std::get<1>(kRows[0]))));
  LOG(INFO) << "Scans uses index scan " << is_index_scan;
  ASSERT_TRUE(is_index_scan);

  auto clone_to_time = ASSERT_RESULT(GetCurrentTime()).ToInt64();
  ASSERT_OK(source_conn_->ExecuteFormat("DROP INDEX $0", kIndexName));

  ASSERT_OK(source_conn_->ExecuteFormat(
      "CREATE DATABASE $0 TEMPLATE $1 AS OF $2", kTargetNamespaceName1, kSourceNamespaceName,
      clone_to_time));

  // Verify table t1 exists in the clone database and that the index is used to fetch the data.
  auto target_conn = ASSERT_RESULT(ConnectToDB(kTargetNamespaceName1));
  is_index_scan = ASSERT_RESULT(
      target_conn.HasIndexScan(Format("SELECT * FROM t1 WHERE value=$0", std::get<1>(kRows[0]))));
  ASSERT_TRUE(is_index_scan);
  auto row = ASSERT_RESULT((target_conn.FetchRow<int32_t, int32_t>(
      Format("SELECT * FROM t1 WHERE value=$0", std::get<1>(kRows[0])))));
  ASSERT_EQ(row, kRows[0]);
}

TEST_P(PgCloneTestWithColocatedDBParam, CloneWithSequences) {
  int kIncrement = 5;
  // First 3 rows will be inserted into source database while the 4th row will be inserted in the
  // clone. The 4th row takes into account that the first "FLAGS_ysql_sequence_cache_minval" values
  // are allocated to the source DB cache.
  const std::vector<std::tuple<int32_t, int32_t>> kRows = {
      {1, 1}, {2, 6}, {3, 11}, {4, kIncrement * FLAGS_ysql_sequence_cache_minval + 1}};
  // Create a sequence and attach it to the column value.
  ASSERT_OK(source_conn_->ExecuteFormat(
      "CREATE SEQUENCE value_data INCREMENT $0 OWNED BY t1.value", kIncrement));
  ASSERT_OK(source_conn_->ExecuteFormat(
      "ALTER TABLE t1 ALTER COLUMN value SET DEFAULT nextval('value_data')"));
  ASSERT_OK(source_conn_->ExecuteFormat("INSERT INTO t1 (key) VALUES ($0)", std::get<0>(kRows[0])));
  auto clone_to_time = ASSERT_RESULT(GetCurrentTime()).ToInt64();
  ASSERT_OK(source_conn_->ExecuteFormat("INSERT INTO t1 (key) VALUES ($0)", std::get<0>(kRows[1])));
  ASSERT_OK(source_conn_->ExecuteFormat(
      "CREATE DATABASE $0 TEMPLATE $1 AS OF $2", kTargetNamespaceName1, kSourceNamespaceName,
      clone_to_time));
  // Verify table t1 exists in the clone database and rows are as of ht1.
  auto target_conn = ASSERT_RESULT(ConnectToDB(kTargetNamespaceName1));
  auto row = ASSERT_RESULT((target_conn.FetchRow<int32_t, int32_t>("SELECT * FROM t1")));
  ASSERT_EQ(row, kRows[0]);
  // Insert a row on both source and clone. Check the sequence behavior in both.
  auto key = std::get<0>(kRows[2]);
  ASSERT_OK(source_conn_->ExecuteFormat("INSERT INTO t1 (key) VALUES ($0)", key));
  row = ASSERT_RESULT(
      (source_conn_->FetchRow<int32_t, int32_t>(Format("SELECT * FROM t1 WHERE key=$0", key))));
  ASSERT_EQ(row, kRows[2]);
  key = std::get<0>(kRows[3]);
  ASSERT_OK(target_conn.ExecuteFormat("INSERT INTO t1 (key) VALUES ($0)", key));
  row = ASSERT_RESULT(
      (target_conn.FetchRow<int32_t, int32_t>(Format("SELECT * FROM t1 WHERE key=$0", key))));
  ASSERT_EQ(row, kRows[3]);
}

// Uses a short snapshot interval so we don't need to sleep 40s waiting for a snapshot to advance
// last_snapshot_ht_. The sequences_data table is never colocated, so there is no need to
// parameterize over colocation.
class PgCloneSequencesRetentionTest : public PgCloneInitiallyEmptyDBTest {
 protected:
  static constexpr auto kShortInterval = 2s;

  std::chrono::seconds snapshot_schedule_interval() override {
    return kShortInterval;
  }
};

// Clone should succeed even when the sequences_data tablet's history has been compacted past the
// clone's restore time. The ysql_dump subprocess reads sequence values at the restore time, and
// PITR's retention_duration_sec must protect the history on tservers (not just on the master).
TEST_F(PgCloneSequencesRetentionTest, CloneWithSequencesAfterCompaction) {
  // With retention_interval=0, the only thing protecting history from compaction is the snapshot
  // schedule's retention_duration_sec propagated via heartbeats.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_timestamp_history_retention_interval_sec) = 0;

  // Create a table with a SERIAL column (cache=1 ensures every INSERT writes to sequences_data).
  ASSERT_OK(source_conn_->Execute("CREATE SEQUENCE seq_test_id_seq CACHE 1"));
  ASSERT_OK(source_conn_->Execute(
      "CREATE TABLE seq_test (id INT DEFAULT nextval('seq_test_id_seq') PRIMARY KEY, data TEXT)"));
  ASSERT_OK(source_conn_->Execute("INSERT INTO seq_test (data) VALUES ('before_clone_point')"));

  auto clone_to_time = ASSERT_RESULT(GetCurrentTime()).ToInt64();

  // Generate writes to create MVCC history that compaction can GC.
  // Flush between batches to create multiple SST files.
  for (int batch = 0; batch < 3; batch++) {
    for (int i = 0; i < 10; i++) {
      ASSERT_OK(source_conn_->Execute("INSERT INTO seq_test (data) VALUES ('filler')"));
    }
    ASSERT_OK(cluster_->FlushTablets(tablet::FlushMode::kSync));
  }

  // Wait for at least one scheduled snapshot after clone_to_time to be reflected on every tserver
  // via heartbeat.
  const auto clone_to_ht = HybridTime::FromMicros(static_cast<uint64_t>(clone_to_time));
  ASSERT_OK(WaitFor(
      [this, &clone_to_ht]() -> Result<bool> {
        for (size_t i = 0; i < cluster_->num_tablet_servers(); ++i) {
          auto last_snapshot_ht = cluster_->mini_tablet_server(i)
                                      ->server()
                                      ->tablet_manager()
                                      ->TEST_LastSnapshotHybridTime(schedule_id_);
          if (last_snapshot_ht <= clone_to_ht) {
            return false;
          }
        }
        return true;
      },
      kTimeout,
      "Wait for snapshot schedule's last_snapshot_ht to advance past clone_to_time on all "
      "tservers"));

  // Compact with retention=0 to aggressively GC historical versions.
  ASSERT_OK(cluster_->CompactTablets());

  // Clone at the old timestamp. The PITR schedule's retention should keep sequences_data history
  // available for the clone's ysql_dump read, even after compaction.
  ASSERT_OK(source_conn_->ExecuteFormat(
      "CREATE DATABASE cloned_db TEMPLATE $0 AS OF $1", kSourceNamespaceName, clone_to_time));

  // Verify the cloned database has the correct data from before the clone point.
  auto target_conn = ASSERT_RESULT(ConnectToDB("cloned_db"));
  auto rows =
      ASSERT_RESULT((target_conn.FetchRows<int32_t, std::string>("SELECT id, data FROM seq_test")));
  ASSERT_EQ(rows.size(), 1);
  ASSERT_EQ(std::get<0>(rows[0]), 1);
  ASSERT_EQ(std::get<1>(rows[0]), "before_clone_point");
}

TEST_P(PgCloneTestWithColocatedDBParam, CloneWithSequencesAndDdl) {
  auto seq_table_name = "table_with_sequence";
  ASSERT_OK(
      source_conn_->ExecuteFormat("CREATE TABLE $0 (id INT, i2 SERIAL, c1 INT)", seq_table_name));
  ASSERT_OK(source_conn_->ExecuteFormat("INSERT INTO $0 (id,c1) VALUES (11,22)", seq_table_name));
  auto clone_to_time = ASSERT_RESULT(GetCurrentTime()).ToInt64();
  // Run a DDL that increments the last_breaking_version of pg_yb_catalog.
  ASSERT_OK(source_conn_->ExecuteFormat("ALTER TABLE $0 RENAME COLUMN c1 TO c2", seq_table_name));
  ASSERT_OK(source_conn_->ExecuteFormat(
      "CREATE DATABASE $0 TEMPLATE $1 AS OF $2", kTargetNamespaceName1, kSourceNamespaceName,
      clone_to_time));
  auto target_conn = ASSERT_RESULT(ConnectToDB(kTargetNamespaceName1));
  auto row = ASSERT_RESULT(
      (target_conn.FetchRow<int64_t>(Format("SELECT count(*) FROM $0", seq_table_name))));
  ASSERT_EQ(row, 1);
}

// Test yb_database_clones (ysql function to list clones)
TEST_F(PgCloneTest, YsqlListClonesAPI) {
  std::string list_clones_query =
      "SELECT db_oid, db_name, parent_db_oid, parent_db_name, state, failure_reason FROM "
      "yb_database_clones()";
  auto row = ASSERT_RESULT((source_conn_->FetchAllAsString(list_clones_query)));
  ASSERT_TRUE(row.empty());
  ASSERT_OK(source_conn_->ExecuteFormat(
      "CREATE DATABASE $0 TEMPLATE $1", kTargetNamespaceName1, kSourceNamespaceName));
  auto kExpectedCloneRow =
      Format("16386, $0, 16384, $1, COMPLETE, NULL", kTargetNamespaceName1, kSourceNamespaceName);
  row = ASSERT_RESULT((source_conn_->FetchRowAsString(list_clones_query)));
  ASSERT_EQ(row, kExpectedCloneRow);
}

TEST_F(PgCloneTest, TabletSplitting) {
  const int kNumRows = 1000;

  // Test that we are able to clone to:
  // 1. Before the split occurs on the master (when the children are upserted into the sys catalog).
  // 2. After the split occurs on the master server but before the parent is hidden.
  // 3. After the split parent is hidden.
  auto clone_and_validate = [&]
      (const std::string& target_namespace, int64_t timestamp, int expected_num_tablets) -> Status {
    RETURN_NOT_OK(source_conn_->ExecuteFormat(
        "CREATE DATABASE $0 TEMPLATE $1 AS OF $2", target_namespace, kSourceNamespaceName,
        timestamp));
    auto target_conn = VERIFY_RESULT(ConnectToDB(target_namespace));
    auto rows = VERIFY_RESULT((target_conn.FetchRows<int32_t, int32_t>("SELECT * FROM t1")));
    SCHECK_EQ(rows.size(), kNumRows, IllegalState, "Number of rows mismatch");
    auto table = VERIFY_RESULT(GetTable("t1", target_namespace));
    SCHECK_EQ(
        VERIFY_RESULT(table->GetTablets()).size(), expected_num_tablets, IllegalState,
        "Number of tablets mismatch");
    return Status::OK();
  };

  // Do not clean up split tablets for now.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_skip_deleting_split_tablets) = true;

  // Write enough data for a middle key so tablet splitting succeeds.
  ASSERT_OK(source_conn_->ExecuteFormat(
      "INSERT INTO t1 VALUES (generate_series(1, $0), generate_series(1, $0))", kNumRows));
  ASSERT_OK(cluster_->FlushTablets());

  TableInfoPtr source_table = ASSERT_RESULT(GetTable("t1", kSourceNamespaceName));
  auto tablets = ASSERT_RESULT(source_table->GetTablets());
  ASSERT_EQ(tablets.size(), 3);
  auto before_split_timestamp = ASSERT_RESULT(GetCurrentTime()).ToInt64();

  auto split_tablet_id = tablets[0]->tablet_id();
  ASSERT_OK(SplitTablet(split_tablet_id));

  // Wait for the split to complete on master.
  // The parent should still be running because we have cleanup is still disabled.
  ASSERT_OK(WaitFor([&]() -> Result<bool> {
    return VERIFY_RESULT(source_table->GetTabletsIncludeInactive()).size() == 5;
  }, 30s, "Wait for master split."));
  auto after_master_split_timestamp = ASSERT_RESULT(GetCurrentTime()).ToInt64();

  // We should have 3 tablets before the master side split, and 4 after.
  ASSERT_OK(clone_and_validate(kTargetNamespaceName1, before_split_timestamp, 3));
  ASSERT_OK(clone_and_validate(kTargetNamespaceName2, after_master_split_timestamp, 4));

  // Enable cleanup of split parents and wait for the split parent to be deleted.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_skip_deleting_split_tablets) = false;
  ASSERT_OK(WaitFor([&]() -> Result<bool> {
    auto tablets = VERIFY_RESULT(source_table->GetTabletsIncludeInactive());
    for (auto& tablet : tablets) {
      if (tablet->id() == split_tablet_id) {
        return tablet->LockForRead()->is_hidden();
      }
    }
    return STATUS_FORMAT(NotFound, "Split parent tablet $0 not found", split_tablet_id);
  }, 30s, "Wait for split parent to be hidden."));
  auto parent_hidden_timestamp = ASSERT_RESULT(GetCurrentTime()).ToInt64();

  // Clone to after the split parent was hidden. We should have 4 child tablets.
  ASSERT_OK(clone_and_validate("testdb_clone3", parent_hidden_timestamp, 4));
}

TEST_F(PgCloneTest, TabletSplittingWithIndex) {
  // Test that we can clone after splitting an index.
  // Write enough data for a middle key so tablet splitting succeeds.
  const int kNumRows = 1000;
  ASSERT_OK(source_conn_->Execute("CREATE INDEX i1 ON t1(value)"));
  ASSERT_OK(source_conn_->ExecuteFormat(
      "INSERT INTO t1 VALUES (generate_series(1, $0), generate_series(1, $0))", kNumRows));
  ASSERT_OK(cluster_->FlushTablets());

  // Split an index tablet.
  TableInfoPtr source_index = ASSERT_RESULT(GetTable("i1", kSourceNamespaceName));
  auto tablets = ASSERT_RESULT(source_index->GetTablets());
  ASSERT_EQ(tablets.size(), 3);
  auto split_tablet_id = tablets[0]->tablet_id();
  ASSERT_OK(SplitTablet(split_tablet_id));

  // Wait for split to complete.
  ASSERT_OK(WaitFor([&]() -> Result<bool> {
    return VERIFY_RESULT(source_index->GetTablets()).size() == 4;
  }, 30s, "Wait for split to complete."));

  // Clone.
  ASSERT_OK(source_conn_->ExecuteFormat(
      "CREATE DATABASE $0 TEMPLATE $1", kTargetNamespaceName1, kSourceNamespaceName));
  ASSERT_RESULT(GetTable("i1", kTargetNamespaceName1));
}

TEST_F(PgCloneTest, UserIsSet) {
  // Test that the user is set to the user running the clone operation.
  ASSERT_OK(source_conn_->Execute("CREATE ROLE test_user WITH LOGIN PASSWORD 'test'"));
  ASSERT_OK(source_conn_->Execute("ALTER ROLE test_user SUPERUSER"));
  ASSERT_OK(source_conn_->Execute("SET ROLE test_user"));
  ASSERT_OK(source_conn_->ExecuteFormat(
      "CREATE DATABASE $0 TEMPLATE $1", kTargetNamespaceName1, kSourceNamespaceName));

  auto owner_query = Format(
      "SELECT pg_get_userbyid(datdba) FROM pg_database WHERE datname = '$0'",
      kTargetNamespaceName1);
  auto owner = ASSERT_RESULT(source_conn_->FetchRows<std::string>(owner_query));
  ASSERT_EQ(owner.size(), 1);
  ASSERT_EQ(owner[0], "test_user");
}

TEST_F(PgCloneTest, PreventConnectionsUntilCloneSuccessful) {
  // Test that we prevent connections to the target DB until the clone operation is successful.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_fail_clone_tablets) = true;
  auto status = source_conn_->ExecuteFormat(
      "CREATE DATABASE $0 TEMPLATE $1", kTargetNamespaceName1, kSourceNamespaceName);
  ASSERT_NOK(status);
  ASSERT_STR_CONTAINS(status.message().ToBuffer(), "fail_clone_tablets");

  auto result = ConnectToDB(kTargetNamespaceName1, 3 /* connection timeout */);
  ASSERT_NOK(result);
  ASSERT_STR_CONTAINS(
      result.status().message().ToBuffer(),
      Format("database \"$0\" is not currently accepting connections", kTargetNamespaceName1));
}

TEST_F(PgCloneTest, ConnectAfterCloneWithStaleDisallowConnCache) {
  // Regression test where connecting to a target database while a clone is happening could lead to
  // a stale tserver catalog cache entry with datallowconn=false and thus fails connecting to a
  // successful clone. Test steps:
  //   1. Pause the clone right before it re-enables connections (target still disabled, but all
  //      schema DDLs and the restore are already done, so the catalog version is final).
  //   2. Attempt a connection to the target through the test's tserver. This fails (as expected
  //      while disabled) but poisons that tserver's catalog cache with datallowconn = false at the
  //      final catalog version.
  //   3. Let the clone finish (connections re-enabled). This should invalidate the cache by
  //      increasing the catalog version.
  //   4. Assert that connecting to the (now fully cloned) target succeeds. Before the fix, the
  //      stale cache entry causes this connection to be rejected.

  // Disable auto-analyze so the only reader that touches the target's datallowconn cache is our
  // controlled connection attempt below. Otherwise the auto-analyze background worker could either
  // seed the stale entry non-deterministically or bump the catalog version and mask the bug.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_auto_analyze) = false;

  // Pause the clone right before it re-enables connections to the target.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_before_enabling_db_connections) = true;

  // Run the clone in the background. CREATE DATABASE ... TEMPLATE blocks until the clone is
  // COMPLETE, which will not happen until we clear the pause flag below.
  TestThreadHolder threads;
  Status clone_status;
  threads.AddThreadFunctor([this, &clone_status]() {
    auto conn_result = ConnectToDB(kSourceNamespaceName);
    if (!conn_result.ok()) {
      clone_status = conn_result.status();
      return;
    }
    auto conn = std::move(*conn_result);
    clone_status = conn.ExecuteFormat(
        "CREATE DATABASE $0 TEMPLATE $1", kTargetNamespaceName1, kSourceNamespaceName);
  });

  // Wait until the clone reaches the RESTORED state. At this point the target's schema is fully
  // created and the restore is done (so the catalog version is final), but connections have not yet
  // been re-enabled (we are paused right before EnableDbConnections).
  const auto kCloneRestoredTimeout = RegularBuildVsDebugVsSanitizers(150s, 300s, 450s);
  auto wait_status = WaitFor(
      [this]() -> Result<bool> {
        auto state = VERIFY_RESULT(source_conn_->FetchRows<std::string>(Format(
            "SELECT state FROM yb_database_clones() WHERE db_name = '$0'", kTargetNamespaceName1)));
        return state.size() == 1 && state[0] == "RESTORED";
      },
      kCloneRestoredTimeout, "Wait for clone to reach RESTORED state");

  // Poison the tserver's catalog cache: attempt to connect to the target while connections to it
  // are still disabled. This must fail, and in doing so caches datallowconn = false at the final
  // catalog version on the tserver we connect through. We capture (rather than immediately assert)
  // the result so we can always release the pause below before joining the clone thread.
  Status poison_status;
  if (wait_status.ok()) {
    poison_status = ResultToStatus(ConnectToDB(kTargetNamespaceName1, 3 /* connection timeout */));
  }

  // Release the pause; the clone re-enables connections and completes. This must
  // happen unconditionally (even if the waits/asserts above failed) so the background clone thread
  // is not left blocked forever in the paused EnableDbConnections, which would hang test teardown.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_before_enabling_db_connections) = false;
  threads.JoinAll();

  ASSERT_OK(wait_status);
  ASSERT_OK(clone_status);

  // The poison connection attempt must have failed while the target was disabled.
  ASSERT_NOK(poison_status);
  ASSERT_STR_CONTAINS(
      poison_status.message().ToBuffer(),
      Format("database \"$0\" is not currently accepting connections", kTargetNamespaceName1));

  // Sanity check: pg_database.datallowconn is now persisted as true for the target.
  auto datallowconn = ASSERT_RESULT(source_conn_->FetchRow<bool>(
      Format("SELECT datallowconn FROM pg_database WHERE datname = '$0'", kTargetNamespaceName1)));
  ASSERT_TRUE(datallowconn);

  // Since the clone completed and datallowconn is true, connecting to the target must succeed.
  // Before the fix, the stale datallowconn = false cached during the disabled window is never
  // invalidated (the re-enable is a non-DDL update), so this connection is wrongly rejected.
  ASSERT_RESULT(ConnectToDB(kTargetNamespaceName1));
}

TEST_F(PgCloneTest, Tablespaces) {
  const auto kTablespaceName = "test_tablespace";
  // With (index_ + 1) / FLAGS_TEST_nodes_per_cloud formula, ts-0 (index_=1) is in cloud1.region1
  ASSERT_OK(source_conn_->ExecuteFormat(
      "CREATE TABLESPACE $0 WITH (replica_placement='{\"num_replicas\": 1, \"placement_blocks\": "
      "[{\"cloud\":\"cloud1\",\"region\":\"region1\",\"zone\":\"zone\","
      "\"min_num_replicas\":1}]}')", kTablespaceName));
  auto* catalog_mgr = cluster_->mini_master()->master()->catalog_manager();

  // Wait for n running replicas of each tablet of table t1 in the given namespace.
  auto wait_for_n_replicas = [&](const std::string& namespace_name, int n) {
    return WaitFor([&]() -> Result<bool> {
      GetTableLocationsRequestPB req;
      req.mutable_table()->set_table_id(VERIFY_RESULT(GetTable("t1", namespace_name))->id());
      GetTableLocationsResponsePB resp;
      RETURN_NOT_OK(catalog_mgr->GetTableLocations(&req, &resp));
      SCHECK(!resp.tablet_locations().empty(), IllegalState, "No tablets found");
      for (const auto& tablet_locs : resp.tablet_locations()) {
        if (tablet_locs.replicas_size() != n) return false;
        for (const auto& replica : tablet_locs.replicas()) {
          if (replica.state() != tablet::RaftGroupStatePB::RUNNING) return false;
        }
      }
      return true;
    }, 30s, Format("Wait for $0 replicas", n));
  };
  auto before_tablespace_timestamp = ASSERT_RESULT(GetCurrentTime()).ToInt64();

  // Attach the tablespace and wait for there to only be 1 tablet replica for t1.
  ASSERT_OK(source_conn_->ExecuteFormat("ALTER TABLE t1 SET TABLESPACE $0", kTablespaceName));
  ASSERT_OK(wait_for_n_replicas(kSourceNamespaceName, 1));

  // Clone before and after the table was added to the tablespace.
  ASSERT_OK(source_conn_->ExecuteFormat(
      "CREATE DATABASE $0 TEMPLATE $1 AS OF $2", kTargetNamespaceName1, kSourceNamespaceName,
      before_tablespace_timestamp));
  ASSERT_OK(source_conn_->ExecuteFormat(
      "CREATE DATABASE $0 TEMPLATE $1", kTargetNamespaceName2, kSourceNamespaceName));

  // Wait for the table in the first DB to have 3 replicas (since it was created before the
  // tablespace was added). The table in the second DB should have the tablespace and thus only 1
  // replica.
  ASSERT_OK(wait_for_n_replicas(kTargetNamespaceName1, 3));
  ASSERT_OK(wait_for_n_replicas(kTargetNamespaceName2, 1));
}

class PgCloneMultiMaster : public PgCloneTest {
  virtual void OverrideMiniClusterOptions(MiniClusterOptions* options) override {
    options->num_masters = 3;
  }
};

TEST_F(PgCloneMultiMaster, CloneAfterMasterChange) {
  const std::tuple<int32_t, int32_t> kRow = {1, 10};
  ASSERT_OK(source_conn_->ExecuteFormat(
      "INSERT INTO t1 VALUES ($0, $1)", std::get<0>(kRow), std::get<1>(kRow)));
  auto clone_to_time = ASSERT_RESULT(GetCurrentTime()).ToInt64();
  ASSERT_OK(source_conn_->ExecuteFormat("INSERT INTO t1 VALUES (2, 2)"));
  ASSERT_OK(source_conn_->ExecuteFormat("DROP TABLE t1"));

  ASSERT_OK(cluster_->StepDownMasterLeader());
  ASSERT_OK(source_conn_->ExecuteFormat(
      "CREATE DATABASE $0 TEMPLATE $1 AS OF $2", kTargetNamespaceName1, kSourceNamespaceName,
      clone_to_time));

  auto target_conn = ASSERT_RESULT(ConnectToDB(kTargetNamespaceName1));
  auto row = ASSERT_RESULT((target_conn.FetchRow<int32_t, int32_t>("SELECT * FROM t1")));
  ASSERT_EQ(row, kRow);
}

class PgCloneColocationTest : public PgCloneTest {
  virtual void OverrideMiniClusterOptions(MiniClusterOptions* options) override {
    options->num_masters = 3;
  }

  virtual Status CreateProxies() override {
    messenger_ = VERIFY_RESULT(rpc::MessengerBuilder("test-msgr").set_num_reactors(1).Build());
    proxy_cache_ = std::make_unique<rpc::ProxyCache>(messenger_.get());
    master_admin_proxy_ = std::make_unique<MasterAdminProxy>(
        proxy_cache_.get(), VERIFY_RESULT(mini_cluster()->GetLeaderMiniMaster())->bound_rpc_addr());
    master_backup_proxy_ = std::make_shared<MasterBackupProxy>(
        proxy_cache_.get(), VERIFY_RESULT(mini_cluster()->GetLeaderMiniMaster())->bound_rpc_addr());
    return Status::OK();
  }

  virtual master::YsqlColocationConfig ColocateDatabase() override {
    return master::YsqlColocationConfig::kDBColocated;
  }
};

class PgCloneTestWithColocatedDBTabletLimitsCheck : public PgCloneTestWithColocatedDBParam {
 public:
  void SetUp() override {
    // Simulate a single core cluster.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_num_cpus) = 1;
    PgCloneTestWithColocatedDBParam::SetUp();
  }
};

INSTANTIATE_TEST_CASE_P(
  Colocation, PgCloneTestWithColocatedDBTabletLimitsCheck,
  ::testing::Values(
      master::YsqlColocationConfig::kNotColocated, master::YsqlColocationConfig::kDBColocated));

TEST_P(PgCloneTestWithColocatedDBTabletLimitsCheck, TabletLimitsCheck) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_replicas_per_core_limit) = 1;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enforce_tablet_replica_limits) = true;
  ASSERT_NOK_STR_CONTAINS(source_conn_->ExecuteFormat(
      "CREATE DATABASE $0 TEMPLATE $1", kTargetNamespaceName1, kSourceNamespaceName),
      "to exceed the safe system maximum");

  // If we don't hit a limit, the clone should succeed.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_replicas_per_core_limit) = 1000;
  ASSERT_OK(source_conn_->ExecuteFormat(
      "CREATE DATABASE $0 TEMPLATE $1", kTargetNamespaceName1, kSourceNamespaceName));
}

class PgCloneColocationTestWithTabletLimitsCheck : public PgCloneColocationTest {
 public:
  void SetUp() override {
    // num_cpus is only meant to affect the tablet replica limit computation. Keep it from also
    // sizing the process wide rocksdb priority thread pool and the RPC reactors for one core,
    // which serializes the sys catalog snapshot flushes of all three masters.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_priority_thread_pool_size) = 4;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_num_reactor_threads) = 4;
    // Cloning writes ~200k sys catalog entries, so the snapshot creation flush stalls each master
    // for seconds. Relax the consensus timeouts so the leader keeps its lease and the followers do
    // not start an election, which would abort the in-progress clone.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_leader_lease_duration_ms) = 15000;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ht_lease_duration_ms) = 15000;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_leader_failure_max_missed_heartbeat_periods) = 30;
    // Simulate a single core cluster.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_num_cpus) = 1;
    PgCloneColocationTest::SetUp();
  }
};

TEST_F(PgCloneColocationTestWithTabletLimitsCheck, TabletLimitsColocated) {
  // We should only count physical tables when checking the tablet limits.
  auto leader_master = ASSERT_RESULT(cluster_->GetLeaderMiniMaster());
  auto cluster_info = ComputeAggregatedClusterInfo(
      leader_master->catalog_manager().GetAllLiveNotBlacklistedTServers(), BlacklistSet(), "");
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enforce_tablet_replica_limits) = true;
  // Allow no extra tablet replicas initially.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_replicas_per_core_limit) =
      static_cast<uint32_t>(cluster_info.total_live_replicas) / NumTabletServers();

  // Create some more colocated tables. These should use the existing tablet created in the test
  // setup.
  for (int i = 0; i < 10; i++) {
    ASSERT_OK(source_conn_->ExecuteFormat("CREATE TABLE table_$0 (id INT)", i));
  }

  // The clone should fail because we are at the limit.
  ASSERT_NOK_STR_CONTAINS(source_conn_->ExecuteFormat(
      "CREATE DATABASE $0 TEMPLATE $1", kTargetNamespaceName1, kSourceNamespaceName),
      "to exceed the safe system maximum");
  // Allow for NumTabletServers() more tablet replicas so the clone of the one colocated tablet
  // succeeds.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_replicas_per_core_limit) =
      static_cast<uint32_t>(cluster_info.total_live_replicas + NumTabletServers());
  ASSERT_OK(source_conn_->ExecuteFormat(
      "CREATE DATABASE $0 TEMPLATE $1", kTargetNamespaceName1, kSourceNamespaceName));
}

// Verify that after a successful clone, the target database is readable even after performing
// master leader failover. This is a sanity check on the persisted tables and tablet sys catalog
// entities in case of cloning a colocated database.
TEST_F(
    PgCloneColocationTest, ReadClonedDatabaseAfterMasterFailover) {
  const std::tuple<int32_t, int32_t> kRowT1 = {1, 10};
  const std::tuple<int32_t, int32_t, int32_t> kRowT2 = {2, 20, 200};
  ASSERT_OK(source_conn_->ExecuteFormat(
      "INSERT INTO t1 VALUES ($0, $1)", std::get<0>(kRowT1), std::get<1>(kRowT1)));
  ASSERT_OK(source_conn_->ExecuteFormat("CREATE TABLE t2 ( k int, v1 int, v2 int)"));
  ASSERT_OK(source_conn_->ExecuteFormat(
      "INSERT INTO t2 VALUES ($0, $1, $2)", std::get<0>(kRowT2), std::get<1>(kRowT2),
      std::get<2>(kRowT2)));
  ASSERT_OK(source_conn_->ExecuteFormat(
      "CREATE DATABASE $0 TEMPLATE $1", kTargetNamespaceName1, kSourceNamespaceName));
  // Verify t1 can be read from the cloned database.
  auto target_conn = ASSERT_RESULT(ConnectToDB(kTargetNamespaceName1));
  auto rows = ASSERT_RESULT((target_conn.FetchRows<int32_t, int32_t>("SELECT * FROM t1")));
  ASSERT_EQ(rows.size(), 1);
  ASSERT_EQ(rows[0], kRowT1);
  // Perform a master leader failover.
  LOG(INFO) << Format(
      "Stepping down master leader with permanent UUID: $0",
      ASSERT_RESULT(mini_cluster()->GetLeaderMiniMaster())->permanent_uuid());
  auto new_master_leader = ASSERT_RESULT(mini_cluster()->StepDownMasterLeader());
  LOG(INFO) << Format("The new master leader permanent UUID: $0", new_master_leader);
  // Verify both tables t1 and t2 can be read from the cloned database.
  target_conn = ASSERT_RESULT(ConnectToDB(kTargetNamespaceName1));
  rows = ASSERT_RESULT((target_conn.FetchRows<int32_t, int32_t>("SELECT * FROM t1")));
  ASSERT_EQ(rows.size(), 1);
  ASSERT_EQ(rows[0], kRowT1);
  auto rows_t2 =
      ASSERT_RESULT((target_conn.FetchRows<int32_t, int32_t, int32_t>("SELECT * FROM t2")));
  ASSERT_EQ(rows_t2.size(), 1);
  ASSERT_EQ(rows_t2[0], kRowT2);
}

TEST_P(PgCloneTestWithColocatedDBParam, CreateTableAfterClone) {
  ASSERT_OK(source_conn_->ExecuteFormat("INSERT INTO t1 VALUES (1, 1)"));

  auto clone_time = ASSERT_RESULT(GetCurrentTime()).ToInt64();
  ASSERT_OK(source_conn_->Execute("CREATE TABLE t2 (k int, value int)"));
  ASSERT_OK(source_conn_->Execute("CREATE INDEX i2 on t2(value)"));

  // Clone before t2 and i2 were created.
  ASSERT_OK(source_conn_->ExecuteFormat(
      "CREATE DATABASE $0 TEMPLATE $1 AS OF $2", kTargetNamespaceName1, kSourceNamespaceName,
      clone_time));
  auto target_conn = ASSERT_RESULT(ConnectToDB(kTargetNamespaceName1));

  // Test that we can recreate dropped tables and create brand new tables, with indexes.
  ASSERT_OK(target_conn.Execute("CREATE TABLE t2 (k int, value int)"));
  ASSERT_OK(target_conn.Execute("CREATE TABLE t3 (k int, value int)"));
  ASSERT_OK(target_conn.Execute("CREATE INDEX i1 on t1(value)"));
  ASSERT_OK(target_conn.Execute("CREATE INDEX i2 on t2(value)"));
  ASSERT_OK(target_conn.Execute("CREATE INDEX i3 on t3(value)"));

  // Test that we can insert into all tables.
  ASSERT_OK(target_conn.Execute("INSERT INTO t1 VALUES (2, 2)"));
  ASSERT_OK(target_conn.Execute("INSERT INTO t2 VALUES (1, 1)"));
  ASSERT_OK(target_conn.Execute("INSERT INTO t3 VALUES (1, 1)"));
}

TEST_P(PgCloneTestWithColocatedDBParam, CloneOfClone) {
  ASSERT_OK(source_conn_->ExecuteFormat(
      "CREATE DATABASE $0 TEMPLATE $1", kTargetNamespaceName1, kSourceNamespaceName));
  SnapshotScheduleId schedule_id = ASSERT_RESULT(CreateSnapshotSchedule(
      master_backup_proxy_.get(), YQL_DATABASE_PGSQL, kTargetNamespaceName1, kInterval, kRetention,
      kTimeout));
  ASSERT_OK(WaitScheduleSnapshot(master_backup_proxy_.get(), schedule_id, kTimeout));

  auto target_conn = ASSERT_RESULT(ConnectToDB(kTargetNamespaceName1));
  ASSERT_OK(target_conn.Execute("CREATE TABLE t2 (k int, v1 int)"));
  ASSERT_OK(target_conn.ExecuteFormat(
      "CREATE DATABASE $0 TEMPLATE $1", kTargetNamespaceName2, kTargetNamespaceName1));
  ASSERT_RESULT(ConnectToDB(kTargetNamespaceName2));
}

TEST_F(PgCloneColocationTest, NoColocatedChildTables) {
  ASSERT_OK(source_conn_->Execute("CREATE TABLE t2(k int, v1 int) WITH (COLOCATION = false)"));
  ASSERT_OK(source_conn_->Execute("DROP TABLE t1"));
  auto no_child_tables_time = ASSERT_RESULT(GetCurrentTime()).ToInt64();
  ASSERT_OK(source_conn_->Execute("DROP TABLE t2"));

  // Clone to a time when there are no colocated child tables.
  ASSERT_OK(source_conn_->ExecuteFormat(
      "CREATE DATABASE $0 TEMPLATE $1 AS OF $2", kTargetNamespaceName1, kSourceNamespaceName,
      no_child_tables_time));
  ASSERT_RESULT(ConnectToDB(kTargetNamespaceName1));

  // Clone to a time when there are no tables.
  ASSERT_OK(source_conn_->ExecuteFormat(
      "CREATE DATABASE $0 TEMPLATE $1", kTargetNamespaceName2, kSourceNamespaceName));
  ASSERT_RESULT(ConnectToDB(kTargetNamespaceName2));
}

TEST_F_EX(PgCloneTest, ClonePartitionedTableOidCollision, PgCloneInitiallyEmptyDBTest) {
  // Regression test for GitHub issue #29335.
  // Create a partitioned table with many partitions, an index, and CHECK constraints
  // in the source DB.  ysql_dump's binary_upgrade mode sets OIDs for pg_class and pg_type entries,
  // but CHECK constraint OIDs in pg_constraint are always dynamically allocated via
  // GetNewObjectId.  This forces the tserver to call ReservePgsqlOids during the clone's
  // DDL replay, populating its OID cache with a stale range.  This should be invalidated after
  // the clone so if any objects are dropped and recreated, they will get a new OID instead of
  // colliding with the hidden objects.  The partitions and constraints make the cached range
  // overlap enough explicit OIDs that the recreated relations hit hidden ones.
  auto create_partitioned_table = [&](pgwrapper::PGConn& conn) -> Status {
    RETURN_NOT_OK(conn.Execute(
        "CREATE TABLE t (key INT, value INT, CHECK (key >= 0), CHECK (value >= 0)) "
        "PARTITION BY RANGE (key)"));
    for (int i = 0; i < 10; i++) {
      RETURN_NOT_OK(conn.ExecuteFormat(
          "CREATE TABLE t_partition_$0 PARTITION OF t FOR VALUES FROM ($1) TO ($2)",
          i, i * 100, (i + 1) * 100));
    }
    RETURN_NOT_OK(conn.Execute("CREATE INDEX t_idx ON t (value)"));
    return Status::OK();
  };

  ASSERT_OK(create_partitioned_table(*source_conn_));
  ASSERT_OK(source_conn_->ExecuteFormat(
      "CREATE DATABASE $0 TEMPLATE $1", kTargetNamespaceName1, kSourceNamespaceName));

  // Create a snapshot schedule on the cloned DB so DROP will HIDE tables.
  ASSERT_OK(CreateSnapshotSchedule(
      master_backup_proxy_.get(), YQL_DATABASE_PGSQL, kTargetNamespaceName1,
      kInterval, kRetention, kTimeout));
  auto target_conn = ASSERT_RESULT(ConnectToDB(kTargetNamespaceName1));
  ASSERT_OK(target_conn.Execute("DROP TABLE t CASCADE"));

  // Recreate the table.
  ASSERT_OK(create_partitioned_table(target_conn));
}

TEST_F(PgCloneTest, CloneWithSpecialCharsInDbName) {
  const std::string kInjectionDbName = "a';alter database template0 rename to rdb;--";
  auto status = source_conn_->ExecuteFormat(
      "CREATE DATABASE $0 TEMPLATE $1", pgwrapper::PqEscapeIdentifier(kInjectionDbName),
      kSourceNamespaceName);
  ASSERT_OK(status);

  // Verify template0 was not renamed by SQL injection.
  auto template0_count = ASSERT_RESULT(source_conn_->FetchRow<int64_t>(
      "SELECT count(*) FROM pg_database WHERE datname = 'template0'"));
  ASSERT_EQ(template0_count, 1);

  // Verify the cloned database is accessible and has the expected schema.
  auto clone_conn = ASSERT_RESULT(ConnectToDB(kInjectionDbName));
  auto count = ASSERT_RESULT(clone_conn.FetchRow<int64_t>("SELECT count(*) FROM t1"));
  ASSERT_EQ(count, 0);
}

TEST_F(PgCloneTest, CloneWithBackslashInDbName) {
  // Test that target database name containing a backslash should clone successfully.
  const std::string kBackslashDbName = "post\\gres";
  ASSERT_OK(source_conn_->ExecuteFormat(
      "CREATE DATABASE $0 TEMPLATE $1", pgwrapper::PqEscapeIdentifier(kBackslashDbName),
      kSourceNamespaceName));

  // Verify the database is registered under the expected name.
  auto db_count = ASSERT_RESULT(source_conn_->FetchRow<int64_t>(
      Format("SELECT count(*) FROM pg_database WHERE datname = '$0'", kBackslashDbName)));
  ASSERT_EQ(db_count, 1);

  // Verify the cloned database is accessible and inherits the source schema.
  auto clone_conn = ASSERT_RESULT(ConnectToDB(kBackslashDbName));
  auto count = ASSERT_RESULT(clone_conn.FetchRow<int64_t>("SELECT count(*) FROM t1"));
  ASSERT_EQ(count, 0);
}

// Clones from source databases whose names contain characters that need quoting when passed to
// ysql_dump.
class PgCloneOddSourceDbNameTest : public PgCloneTest {
 protected:
  // Creates `source_db_name` with its own snapshot schedule and a table only it has, clones it
  // into kTargetNamespaceName1 and checks the clone has that table but not the fixture source's
  // kSourceTableName.
  void TestCloneFromSourceDbNamed(const std::string& source_db_name) {
    const std::string kOddSourceTableName = "odd_source_t";
    ASSERT_OK(CreateDatabase(pgwrapper::PqEscapeIdentifier(source_db_name)));
    auto schedule_id = ASSERT_RESULT(CreateSnapshotSchedule(
        master_backup_proxy_.get(), YQL_DATABASE_PGSQL, source_db_name,
        snapshot_schedule_interval(), kRetention, kTimeout));
    ASSERT_OK(WaitScheduleSnapshot(master_backup_proxy_.get(), schedule_id, kTimeout));
    auto odd_source_conn = ASSERT_RESULT(ConnectToDB(source_db_name));
    ASSERT_OK(odd_source_conn.ExecuteFormat(
        "CREATE TABLE $0 (key INT PRIMARY KEY, value INT)", kOddSourceTableName));
    ASSERT_OK(odd_source_conn.ExecuteFormat("INSERT INTO $0 VALUES (1, 10)", kOddSourceTableName));

    ASSERT_OK(odd_source_conn.ExecuteFormat(
        "CREATE DATABASE $0 TEMPLATE $1", kTargetNamespaceName1,
        pgwrapper::PqEscapeIdentifier(source_db_name)));

    auto clone_conn = ASSERT_RESULT(ConnectToDB(kTargetNamespaceName1));
    auto value = ASSERT_RESULT(clone_conn.FetchRow<int32_t>(
        Format("SELECT value FROM $0 WHERE key = 1", kOddSourceTableName)));
    ASSERT_EQ(value, 10);
    auto fixture_table_count = ASSERT_RESULT(clone_conn.FetchRow<int64_t>(Format(
        "SELECT count(*) FROM pg_class WHERE relname = $0 AND relkind = 'r'",
        pgwrapper::PqEscapeLiteral(kSourceTableName))));
    ASSERT_EQ(fixture_table_count, 0);
  }
};

TEST_F(PgCloneOddSourceDbNameTest, EqualsSign) {
  TestCloneFromSourceDbNamed("src=db");
}

TEST_F(PgCloneOddSourceDbNameTest, LeadingDash) {
  TestCloneFromSourceDbNamed("-d" + kSourceNamespaceName);
}

TEST_F(PgCloneOddSourceDbNameTest, ConnStrSpecialChars) {
  TestCloneFromSourceDbNamed("-d src='db' = \\ x");
}

TEST_F(PgCloneTest, CloneWithQuotedSourceOwner) {
  const std::string kSourceOwner = "src-owner";
  const std::string kTargetOwner = "clone_owner";

  ASSERT_OK(source_conn_->ExecuteFormat(
      "CREATE ROLE $0 LOGIN", pgwrapper::PqEscapeIdentifier(kSourceOwner)));
  ASSERT_OK(source_conn_->ExecuteFormat("CREATE ROLE $0 LOGIN", kTargetOwner));
  ASSERT_OK(source_conn_->ExecuteFormat(
      "ALTER DATABASE $0 OWNER TO $1", kSourceNamespaceName,
      pgwrapper::PqEscapeIdentifier(kSourceOwner)));

  ASSERT_OK(source_conn_->ExecuteFormat(
      "CREATE DATABASE $0 TEMPLATE $1 OWNER $2", kTargetNamespaceName1, kSourceNamespaceName,
      kTargetOwner));

  auto owner = ASSERT_RESULT(source_conn_->FetchRows<std::string>(Format(
      "SELECT pg_get_userbyid(datdba) FROM pg_database WHERE datname = $0",
      pgwrapper::PqEscapeLiteral(kTargetNamespaceName1))));
  ASSERT_EQ(owner.size(), 1);
  ASSERT_EQ(owner[0], kTargetOwner);
}

TEST_F(PgCloneTest, CloneWithSpecialCharsInOwner) {
  const std::string kSourceOwner = "r1";
  const std::string kInjectedRole = "pwned_via_clone";
  const std::string kTargetOwner = Format("$0; CREATE ROLE $1; --", kSourceOwner, kInjectedRole);

  ASSERT_OK(source_conn_->ExecuteFormat("CREATE ROLE $0 LOGIN", kSourceOwner));
  ASSERT_OK(source_conn_->ExecuteFormat(
      "CREATE ROLE $0 LOGIN", pgwrapper::PqEscapeIdentifier(kTargetOwner)));
  ASSERT_OK(source_conn_->ExecuteFormat(
      "ALTER DATABASE $0 OWNER TO $1", kSourceNamespaceName, kSourceOwner));

  ASSERT_OK(source_conn_->ExecuteFormat(
      "CREATE DATABASE $0 TEMPLATE $1 OWNER $2", kTargetNamespaceName1, kSourceNamespaceName,
      pgwrapper::PqEscapeIdentifier(kTargetOwner)));

  auto injected_role_count_query = Format(
      "SELECT COUNT(*) FROM pg_roles WHERE rolname = $0",
      pgwrapper::PqEscapeLiteral(kInjectedRole));
  auto injected_role_count =
      ASSERT_RESULT(source_conn_->FetchRow<int64_t>(injected_role_count_query));
  ASSERT_EQ(injected_role_count, 0);

  auto owner_query = Format(
      "SELECT pg_get_userbyid(datdba) FROM pg_database WHERE datname = $0",
      pgwrapper::PqEscapeLiteral(kTargetNamespaceName1));
  auto owner = ASSERT_RESULT(source_conn_->FetchRow<std::string>(owner_query));
  ASSERT_EQ(owner, kTargetOwner);
}

TEST_F(PgCloneTest, CloneRewritesOwnersOfSourceOwnedObjects) {
  // ysql_dump's --rename-owner machinery must rewrite "OWNER TO X" to "OWNER TO Y" only when X
  // equals the source database owner (read from pg_database.datdba); other owners must be
  // emitted unchanged. This test exercises that selectivity across tables, materialized views,
  // sequences, and functions: for each kind we create one object owned by the source DB owner
  // (must be rewritten on clone) and one owned by an unrelated role (must be preserved). The
  // test fixture's pre-existing `t1` table, owned by the default connection user, gives a
  // third witness that survives the clone unchanged.
  const std::string kSourceOwner = "src_owner";
  const std::string kOtherOwner = "other_owner";
  const std::string kTargetOwner = "tgt_owner";

  ASSERT_OK(source_conn_->ExecuteFormat("CREATE ROLE $0", kSourceOwner));
  ASSERT_OK(source_conn_->ExecuteFormat("CREATE ROLE $0", kOtherOwner));
  ASSERT_OK(source_conn_->ExecuteFormat("CREATE ROLE $0", kTargetOwner));

  // Make src_owner the source DB owner so its objects become candidates for the rewrite.
  ASSERT_OK(source_conn_->ExecuteFormat(
      "ALTER DATABASE $0 OWNER TO $1", kSourceNamespaceName, kSourceOwner));

  ASSERT_OK(source_conn_->Execute("CREATE TABLE src_table (k INT PRIMARY KEY)"));
  ASSERT_OK(source_conn_->Execute("CREATE TABLE other_table (k INT PRIMARY KEY)"));
  ASSERT_OK(source_conn_->Execute("CREATE SEQUENCE src_seq"));
  ASSERT_OK(source_conn_->Execute("CREATE SEQUENCE other_seq"));
  ASSERT_OK(source_conn_->Execute(
      "CREATE MATERIALIZED VIEW src_mv AS SELECT 1 AS x"));
  ASSERT_OK(source_conn_->Execute(
      "CREATE MATERIALIZED VIEW other_mv AS SELECT 1 AS x"));
  ASSERT_OK(source_conn_->Execute(
      "CREATE FUNCTION src_fn() RETURNS INT LANGUAGE SQL AS 'SELECT 1'"));
  ASSERT_OK(source_conn_->Execute(
      "CREATE FUNCTION other_fn() RETURNS INT LANGUAGE SQL AS 'SELECT 1'"));

  ASSERT_OK(source_conn_->ExecuteFormat("ALTER TABLE src_table OWNER TO $0", kSourceOwner));
  ASSERT_OK(source_conn_->ExecuteFormat("ALTER TABLE other_table OWNER TO $0", kOtherOwner));
  ASSERT_OK(source_conn_->ExecuteFormat("ALTER SEQUENCE src_seq OWNER TO $0", kSourceOwner));
  ASSERT_OK(source_conn_->ExecuteFormat("ALTER SEQUENCE other_seq OWNER TO $0", kOtherOwner));
  ASSERT_OK(source_conn_->ExecuteFormat(
      "ALTER MATERIALIZED VIEW src_mv OWNER TO $0", kSourceOwner));
  ASSERT_OK(source_conn_->ExecuteFormat(
      "ALTER MATERIALIZED VIEW other_mv OWNER TO $0", kOtherOwner));
  ASSERT_OK(source_conn_->ExecuteFormat("ALTER FUNCTION src_fn() OWNER TO $0", kSourceOwner));
  ASSERT_OK(source_conn_->ExecuteFormat("ALTER FUNCTION other_fn() OWNER TO $0", kOtherOwner));

  ASSERT_OK(source_conn_->ExecuteFormat(
      "CREATE DATABASE $0 TEMPLATE $1 OWNER $2",
      kTargetNamespaceName1, kSourceNamespaceName, kTargetOwner));

  auto target_conn = ASSERT_RESULT(ConnectToDB(kTargetNamespaceName1));

  // Sanity: the cloned database itself is owned by tgt_owner.
  auto db_owner = ASSERT_RESULT(target_conn.FetchRow<std::string>(Format(
      "SELECT pg_get_userbyid(datdba) FROM pg_database WHERE datname = $0",
      pgwrapper::PqEscapeLiteral(kTargetNamespaceName1))));
  ASSERT_EQ(db_owner, kTargetOwner);

  auto fetch_relation_owner = [&target_conn](const std::string& name) -> Result<std::string> {
    return target_conn.FetchRow<std::string>(Format(
        "SELECT pg_get_userbyid(relowner) FROM pg_class WHERE relname = $0",
        pgwrapper::PqEscapeLiteral(name)));
  };
  auto fetch_function_owner = [&target_conn](const std::string& name) -> Result<std::string> {
    return target_conn.FetchRow<std::string>(Format(
        "SELECT pg_get_userbyid(proowner) FROM pg_proc WHERE proname = $0",
        pgwrapper::PqEscapeLiteral(name)));
  };

  // src_* objects: owner must be rewritten src_owner -> tgt_owner.
  for (const auto& rel : {"src_table", "src_seq", "src_mv"}) {
    auto actual_owner = ASSERT_RESULT(fetch_relation_owner(rel));
    EXPECT_EQ(actual_owner, kTargetOwner) << Format(
        "Expected owner $0 for relation $1, instead got $2", kTargetOwner, rel, actual_owner);
  }
  EXPECT_EQ(ASSERT_RESULT(fetch_function_owner("src_fn")), kTargetOwner);

  // other_* objects: owner must survive the clone unchanged.
  for (const auto& rel : {"other_table", "other_seq", "other_mv"}) {
    auto actual_owner = ASSERT_RESULT(fetch_relation_owner(rel));
    EXPECT_EQ(actual_owner, kOtherOwner) << Format(
        "Expected owner $0 for relation $1, instead got $2", kOtherOwner, rel, actual_owner);
  }
  EXPECT_EQ(ASSERT_RESULT(fetch_function_owner("other_fn")), kOtherOwner);

  // Witness from the fixture: t1 was created in SetUp by the default connection user (neither
  // src_owner nor other_owner), so its owner must not match tgt_owner after the clone.
  EXPECT_NE(ASSERT_RESULT(fetch_relation_owner(kSourceTableName)), kTargetOwner);
}

TEST_F(PgCloneTest, CloneAfterSuccessiveRenames) {
  const std::string kRenamedNamespaceName = "testdb_renamed";

  ASSERT_OK(source_conn_->ExecuteFormat(
      "INSERT INTO t1 VALUES (1, 10)"));

  // Rename requires disconnecting from the source DB first.
  source_conn_.reset();
  auto default_conn = ASSERT_RESULT(Connect());
  ASSERT_OK(default_conn.ExecuteFormat(
      "ALTER DATABASE $0 RENAME TO $1", kSourceNamespaceName, kRenamedNamespaceName));

  auto timestamp = ASSERT_RESULT(GetCurrentTime());

  // Clone using the renamed DB name. This should succeed.
  ASSERT_OK(default_conn.ExecuteFormat(
      "CREATE DATABASE $0 TEMPLATE $1 AS OF $2", kTargetNamespaceName1, kRenamedNamespaceName,
      timestamp.ToInt64()));
  {
    auto target_conn = ASSERT_RESULT(ConnectToDB(kTargetNamespaceName1));
    auto row = ASSERT_RESULT((target_conn.FetchRow<int32_t, int32_t>("SELECT * FROM t1")));
    ASSERT_EQ(row, (std::tuple<int32_t, int32_t>{1, 10}));
  }
  ASSERT_OK(default_conn.ExecuteFormat("DROP DATABASE $0", kTargetNamespaceName1));

  // Rename the DB back to the original name.
  ASSERT_OK(default_conn.ExecuteFormat(
      "ALTER DATABASE $0 RENAME TO $1", kRenamedNamespaceName, kSourceNamespaceName));

  // Clone using the current (original) name.
  ASSERT_OK(default_conn.ExecuteFormat(
      "CREATE DATABASE $0 TEMPLATE $1 AS OF $2", kTargetNamespaceName1, kSourceNamespaceName,
      timestamp.ToInt64()));
  {
    auto target_conn = ASSERT_RESULT(ConnectToDB(kTargetNamespaceName1));
    auto row = ASSERT_RESULT((target_conn.FetchRow<int32_t, int32_t>("SELECT * FROM t1")));
    ASSERT_EQ(row, (std::tuple<int32_t, int32_t>{1, 10}));
  }
  ASSERT_OK(default_conn.ExecuteFormat("DROP DATABASE $0", kTargetNamespaceName1));

  // Clone using the old renamed name.
  auto status = default_conn.ExecuteFormat(
      "CREATE DATABASE $0 TEMPLATE $1 AS OF $2", kTargetNamespaceName2, kRenamedNamespaceName,
      timestamp.ToInt64());
  // The renamed name no longer exists, so this should fail.
  ASSERT_NOK(status);
}

// ALTER SCHEMA RENAME does not update the schema name stored with the DocDB table (#26196). The
// clone must still give each table the rows of the source table that had the same
// schema-qualified name as of the clone time.
TEST_P(PgCloneTestWithColocatedDBParam, CloneAfterSchemaRename) {
  for (const auto* schema : {"a", "b"}) {
    ASSERT_OK(source_conn_->ExecuteFormat("CREATE SCHEMA $0", schema));
    ASSERT_OK(source_conn_->ExecuteFormat(
        "CREATE TABLE $0.t (key INT PRIMARY KEY, value TEXT)", schema));
    ASSERT_OK(source_conn_->ExecuteFormat("CREATE INDEX t_value_idx ON $0.t (value)", schema));
    ASSERT_OK(source_conn_->ExecuteFormat("INSERT INTO $0.t VALUES (1, '$0')", schema));
  }

  // Checks that each <schema>.t holds the single row (1, <value>), in the table and in its index.
  auto verify_db = [this](
      const std::string& db_name,
      const std::vector<std::pair<std::string, std::string>>& schemas_and_values) {
    auto conn = ASSERT_RESULT(ConnectToDB(db_name));
    for (const auto& [schema, value] : schemas_and_values) {
      SCOPED_TRACE(Format("Database $0, schema $1", db_name, schema));
      ASSERT_EQ(
          ASSERT_RESULT(conn.FetchRow<std::string>(Format("SELECT value FROM $0.t", schema))),
          value);
      const auto index_query = Format(
          "/*+ IndexOnlyScan(t t_value_idx) */ SELECT value FROM $0.t WHERE value = '$1'",
          schema, value);
      ASSERT_TRUE(ASSERT_RESULT(conn.HasScanType(index_query, "Index Only")));
      ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<std::string>(index_query)), value);
    }
  };

  auto before_swap = ASSERT_RESULT(GetCurrentTime()).ToInt64();
  ASSERT_OK(source_conn_->Execute("ALTER SCHEMA a RENAME TO tmp"));
  ASSERT_OK(source_conn_->Execute("ALTER SCHEMA b RENAME TO a"));
  ASSERT_OK(source_conn_->Execute("ALTER SCHEMA tmp RENAME TO b"));
  ASSERT_NO_FATALS(verify_db(kSourceNamespaceName, {{"a", "b"}, {"b", "a"}}));

  ASSERT_OK(source_conn_->ExecuteFormat(
      "CREATE DATABASE $0 TEMPLATE $1", kTargetNamespaceName1, kSourceNamespaceName));
  ASSERT_NO_FATALS(verify_db(kTargetNamespaceName1, {{"a", "b"}, {"b", "a"}}));

  ASSERT_OK(source_conn_->ExecuteFormat(
      "CREATE DATABASE $0 TEMPLATE $1 AS OF $2", kTargetNamespaceName2, kSourceNamespaceName,
      before_swap));
  ASSERT_NO_FATALS(verify_db(kTargetNamespaceName2, {{"a", "a"}, {"b", "b"}}));

  // A rename to a name that no schema had before.
  ASSERT_OK(source_conn_->Execute("ALTER SCHEMA a RENAME TO c"));
  const auto kTargetNamespaceName3 = "testdb_clone3";
  ASSERT_OK(source_conn_->ExecuteFormat(
      "CREATE DATABASE $0 TEMPLATE $1", kTargetNamespaceName3, kSourceNamespaceName));
  ASSERT_NO_FATALS(verify_db(kTargetNamespaceName3, {{"c", "b"}, {"b", "a"}}));
}

// With ysql_enable_concurrent_ddl off (#34673), CREATE DATABASE ... TEMPLATE <db> runs in a session
// that holds its database's DDL lock while it waits for the master to clone. The clone replays the
// schema through ysqlsh, which connects to the same database and runs CREATE DATABASE, a DDL that
// asks for the same lock. Before the fix the clone hung until ysql_clone_pg_schema_rpc_timeout_ms
// and failed with "Timed out waiting for Create Database".
class PgCloneTestConcurrentDdlDisabled : public PgCloneTest {
 protected:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_yb_ddl_transaction_block_enabled) = true;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_object_locking_for_table_locks) = true;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_concurrent_ddl) = false;
    // A hung clone fails in one minute instead of ten. Sanitizer builds need longer: ysql_dump
    // alone can take most of a minute there.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_clone_pg_schema_rpc_timeout_ms) =
        60 * 1000 * kTimeMultiplier;
    PgCloneTest::SetUp();
  }
};

TEST_F(PgCloneTestConcurrentDdlDisabled, Clone) {
  ASSERT_OK(source_conn_->Execute("INSERT INTO t1 VALUES (1, 10)"));
  auto default_conn = ASSERT_RESULT(Connect());
  ASSERT_OK(default_conn.ExecuteFormat(
      "CREATE DATABASE $0 TEMPLATE $1", kTargetNamespaceName1, kSourceNamespaceName));
  auto target_conn = ASSERT_RESULT(ConnectToDB(kTargetNamespaceName1));
  auto row = ASSERT_RESULT((target_conn.FetchRow<int32_t, int32_t>("SELECT * FROM t1")));
  ASSERT_EQ(row, (std::tuple<int32_t, int32_t>{1, 10}));
}

TEST_F(PgCloneTest, DisallowCloneIntoForwardRestoreGap) {
  // Regression test for GH#30794.
  // After a PITR to time t1, cloning to a time t2 where t1 < t2 < PITR_completion_time
  // should fail because data in that range was rolled back by the PITR.
  //
  // 1. Insert row (1, 10).
  // 2. Record time t1.
  // 3. Insert row (2, 20).
  // 4. Record time t2.
  // 5. PITR to t1.
  // 6. Clone to t2 should fail.
  ASSERT_OK(source_conn_->ExecuteFormat("INSERT INTO t1 VALUES (1, 10)"));
  auto t1 = ASSERT_RESULT(GetCurrentTime());
  ASSERT_OK(source_conn_->ExecuteFormat("INSERT INTO t1 VALUES (2, 20)"));
  auto t2 = ASSERT_RESULT(GetCurrentTime());

  LOG(INFO) << "Restoring to t1: " << t1;
  auto restoration_id = ASSERT_RESULT(
      RestoreSnapshotSchedule(master_backup_proxy_.get(), schedule_id_,
          HybridTime::FromMicros(static_cast<uint64>(t1.ToInt64())), kTimeout));
  ASSERT_OK(WaitForRestoration(master_backup_proxy_.get(), restoration_id, kTimeout));
  LOG(INFO) << "Restoration complete.";

  // Reconnect since PITR may invalidate the PG connection.
  source_conn_ = std::make_unique<pgwrapper::PGConn>(
      ASSERT_RESULT(ConnectToDB(kSourceNamespaceName)));

  // Cloning to t2, which is after the PITR's restore_at but before the PITR's completion time,
  // should be disallowed.
  auto status = source_conn_->ExecuteFormat(
      "CREATE DATABASE $0 TEMPLATE $1 AS OF $2", kTargetNamespaceName1, kSourceNamespaceName,
      t2.ToInt64());
  ASSERT_NOK(status);
  ASSERT_STR_CONTAINS(status.message().ToBuffer(), "Cannot perform a forward restore");
}

TEST_F(PgCloneTest, CloneAfterPitrRemovedTableFromSnapshot) {
  // When PITR rolls back the catalog to a time before some non-colocated table existed, PITR's
  // PrepareTabletCleanup writes that table's tablets straight to DELETED. Once the tablets are
  // DELETED, AreAllTabletsDeleted() is true and the CleanupHiddenTables / CleanUpDeletedTables bg
  // tasks fully erase the table from the live catalog (tables_).
  //
  // The snapshot used to perform the PITR still references that table in its sys_row entries, and
  // could be used for a subsequent clone operation. This test verifies the clone flow can still use
  // that snapshot, despite the missing table it references.
  const std::string kExtraTableName = "extra_table";

  auto t_clone = ASSERT_RESULT(GetCurrentTime());
  auto t_pitr = ASSERT_RESULT(GetCurrentTime());
  ASSERT_LT(t_clone.ToInt64(), t_pitr.ToInt64());

  ASSERT_OK(source_conn_->ExecuteFormat(
      "CREATE TABLE $0 (key INT PRIMARY KEY, value INT)", kExtraTableName));
  ASSERT_OK(source_conn_->ExecuteFormat("INSERT INTO $0 VALUES (1, 10)", kExtraTableName));

  // PITR back to t_pitr (before extra_table existed). The master creates a schedule snapshot
  // on demand whose range covers both t_pitr and t_clone, and which references extra_table.
  LOG(INFO) << "Restoring to t_pitr: " << t_pitr;
  auto restoration_id = ASSERT_RESULT(RestoreSnapshotSchedule(
      master_backup_proxy_.get(), schedule_id_,
      HybridTime::FromMicros(static_cast<uint64>(t_pitr.ToInt64())), kTimeout));
  ASSERT_OK(WaitForRestoration(master_backup_proxy_.get(), restoration_id, kTimeout));
  LOG(INFO) << "Restoration complete.";

  // Reconnect since PITR may invalidate the PG connection.
  source_conn_ = std::make_unique<pgwrapper::PGConn>(
      ASSERT_RESULT(ConnectToDB(kSourceNamespaceName)));

  // Wait until extra_table has been fully removed from tables_. Sequence after PITR is:
  // PITR sets hide_state=HIDING and tablets directly to DELETED -> bg task transitions
  // HIDING -> HIDDEN -> CleanupHiddenTables sees AreAllTabletsDeleted() and marks state=DELETED
  // -> CleanUpDeletedTables erases the table from tables_.
  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        auto table = GetTable(kExtraTableName, kSourceNamespaceName);
        if (table.ok()) {
          return false;
        }
        if (table.status().IsNotFound()) {
          return true;
        }
        return table.status();
      },
      MonoDelta::FromSeconds(60),
      "Wait for extra_table to be removed from tables_"));

  // Clone source DB as of t_clone. The clone logic should handle the missing extra_table referenced
  // by the snapshot.
  ASSERT_OK(source_conn_->ExecuteFormat(
      "CREATE DATABASE $0 TEMPLATE $1 AS OF $2", kTargetNamespaceName1, kSourceNamespaceName,
      t_clone.ToInt64()));

  // Sanity checks: t1 (created during SetUp before t_clone was captured) should exist in the
  // clone; extra_table (created after t_clone) should not.
  auto target_conn = ASSERT_RESULT(ConnectToDB(kTargetNamespaceName1));
  auto extra_count = ASSERT_RESULT(target_conn.FetchRow<int64_t>(Format(
      "SELECT count(*) FROM pg_class WHERE relname = '$0'", kExtraTableName)));
  ASSERT_EQ(extra_count, 0);
  auto t1_count = ASSERT_RESULT(
      target_conn.FetchRow<int64_t>("SELECT count(*) FROM t1"));
  ASSERT_EQ(t1_count, 0);
}

class SysCatalogRestoreWithWritePipeliningTest : public PgCloneInitiallyEmptyDBTest {
 protected:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_write_pipelining) = true;
    // Run both DDLs in one multi-statement transaction so its writes span the restore.
    ToggleDDLMode(/* use_legacy = */ false);
    PgCloneInitiallyEmptyDBTest::SetUp();
  }
};

// Run a DDL with write pipelining across a restore. Since write pipelining attaches metadata to its
// writes, we need to ensure that writes after the restore don't try to recreate the txn, and
// abort instead.
TEST_F(SysCatalogRestoreWithWritePipeliningTest, YB_DEBUG_ONLY_TEST(DdlTransactionAcrossRestore)) {
  // Snapshot isolation would cause the post-restore write to conflict with the restore's catalog
  // version write, so use read committed.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_yb_enable_read_committed_isolation) = true;

  // Hold the first async write confirmation until after the restore. This causes the next write to
  // also include metadata (which previously would cause a recreated txn + fatal).
  auto* sync_point = yb::SyncPoint::GetInstance();
  sync_point->LoadDependency(
      {{"DdlTransactionAcrossRestore::ReleaseAsyncWrites",
        "TabletServiceImpl::WaitForAsyncWrite::BeforeRegister"}});
  sync_point->EnableProcessing();

  Timestamp restore_time(ASSERT_RESULT(WallClock()->Now()).time_point);
  HybridTime restore_ht = ASSERT_RESULT(HybridTime::ParseHybridTime(restore_time.ToString()));
  // Sleep a bit before we start the txn.
  SleepFor(500ms);

  ASSERT_OK(source_conn_->Execute("BEGIN ISOLATION LEVEL READ COMMITTED"));
  // Not CREATE TABLE: an uncommitted table would be under DDL verification and block the restore.
  ASSERT_OK(source_conn_->Execute("CREATE VIEW view1 AS SELECT 1"));

  auto restoration_id = ASSERT_RESULT(
      RestoreSnapshotSchedule(master_backup_proxy_.get(), schedule_id_, restore_ht, kTimeout));
  ASSERT_OK(WaitForRestoration(master_backup_proxy_.get(), restoration_id, kTimeout));

  auto ddl_after_restore = source_conn_->Execute("CREATE TABLE table2 (i int)");

  // Unblock the writes. The txn should abort and roll back cleanly.
  TEST_SYNC_POINT("DdlTransactionAcrossRestore::ReleaseAsyncWrites");
  ASSERT_OK(source_conn_->Execute("COMMIT"));

  ASSERT_FALSE(ddl_after_restore.ok())
      << "post-restore DDL write across a sys-catalog restore unexpectedly succeeded";

  // Ensure that the txn was rolled back.
  auto table2_exists =
      ASSERT_RESULT(source_conn_->FetchRow<bool>("SELECT to_regclass('table2') IS NOT NULL"));
  ASSERT_FALSE(table2_exists) << "table2 from the aborted transaction unexpectedly persisted";
}

class RepartitionReplicaLoadTest : public PostgresMiniClusterTest {
 protected:
  static constexpr auto kTimeout = 120s * kTimeMultiplier;

  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_master_enable_deleted_tablet_cleanup) = false;
    PostgresMiniClusterTest::SetUp();
  }

  Result<TableId> TableIdOf(const std::string& table_name) {
    auto tables = VERIFY_RESULT(client_->ListTables(
        table_name, /* exclude_ysql */ false, /* ysql_db_filter */ "", client::SkipHidden::kTrue));
    SCHECK_EQ(tables.size(), 1u, IllegalState, Format("Expected one table named $0", table_name));
    return tables.front().table_id();
  }
};

// Importing a two-tablet snapshot into a one-tablet table repartitions it: the one tablet is
// marked DELETED and dropped from the table on the spot. With the deleted-tablet cleanup off,
// nothing else takes its replicas out of the load count.
TEST_F(RepartitionReplicaLoadTest, RepartitionedTabletLeavesReplicaLoad) {
  auto* master = ASSERT_RESULT(cluster_->GetLeaderMiniMaster());
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE repartitioned (k INT PRIMARY KEY) SPLIT INTO 2 TABLETS"));
  client::SnapshotTestUtil snapshot_util;
  snapshot_util.SetProxy(&client_->proxy_cache());
  snapshot_util.SetCluster(cluster_.get());
  const auto first_table_id = ASSERT_RESULT(TableIdOf("repartitioned"));
  const auto snapshot_id = ASSERT_RESULT(snapshot_util.CreateSnapshot(first_table_id));
  const auto snapshots = ASSERT_RESULT(snapshot_util.ListSnapshots(
      snapshot_id, client::ListDeleted::kFalse, client::PrepareForBackup::kTrue));
  ASSERT_EQ(snapshots.size(), 1);

  ASSERT_OK(conn.Execute("DROP TABLE repartitioned"));
  ASSERT_OK(conn.Execute("CREATE TABLE repartitioned (k INT PRIMARY KEY) SPLIT INTO 1 TABLETS"));
  const auto table_id = ASSERT_RESULT(TableIdOf("repartitioned"));
  auto table = master->catalog_manager().GetTableInfo(table_id);
  ASSERT_NE(table.get(), nullptr);
  const auto old_tablets = ASSERT_RESULT(table->GetTablets());
  ASSERT_EQ(old_tablets.size(), 1u);
  ASSERT_OK(WaitFor(
      [master]() -> Result<bool> { return ReplicaLoadMatchesReplicaMaps(master); }, kTimeout,
      "Counters match the maps before the import"));

  ASSERT_RESULT(snapshot_util.StartImportSnapshot(snapshots[0]));
  const auto& old_tablet = old_tablets.front();
  ASSERT_TRUE(old_tablet->LockForRead()->is_deleted());
  ASSERT_FALSE(old_tablet->GetReplicaLocations()->empty());
  ASSERT_OK(WaitFor(
      [master]() -> Result<bool> { return ReplicaLoadMatchesReplicaMaps(master); }, kTimeout,
      "Repartitioned tablet left the count"));
}

}  // namespace master
}  // namespace yb
