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
//

#include <gtest/gtest.h>

#include "yb/client/client.h"

#include "yb/client/table_creator.h"

#include "yb/gutil/dynamic_annotations.h"

#include "yb/integration-tests/external_mini_cluster.h"
#include "yb/integration-tests/mini_cluster.h"
#include "yb/integration-tests/yb_table_test_base.h"

#include "yb/consensus/consensus.h"
#include "yb/consensus/raft_consensus.h"

#include "yb/master/async_rpc_tasks.h"
#include "yb/master/catalog_manager_if.h"
#include "yb/master/cluster_balance.h"
#include "yb/master/master.h"
#include "yb/master/mini_master.h"
#include "yb/master/ts_manager.h"

#include "yb/rocksdb/util/multi_drive_test_env.h"

#include "yb/tools/yb-admin_client.h"

#include "yb/tablet/tablet_peer.h"

#include "yb/tserver/mini_tablet_server.h"
#include "yb/tserver/tablet_server.h"
#include "yb/tserver/tablet_server_options.h"

#include "yb/util/backoff_waiter.h"
#include "yb/util/logging_test_util.h"
#include "yb/util/metrics.h"
#include "yb/util/monotime.h"
#include "yb/util/multi_drive_test_env.h"
#include "yb/util/status_format.h"

METRIC_DECLARE_gauge_uint32(blacklisted_leaders);
METRIC_DECLARE_event_stats(catalog_manager_bg_task_duration);
METRIC_DECLARE_event_stats(load_balancer_duration);
METRIC_DECLARE_gauge_uint32(tablets_in_wrong_placement);
METRIC_DECLARE_gauge_uint32(total_table_load_difference);

DECLARE_bool(TEST_fail_async_delete_replica_task);
DECLARE_bool(TEST_tserver_disable_heartbeat);
DECLARE_bool(enable_load_balancing);
DECLARE_bool(load_balancer_drive_aware);
DECLARE_bool(tserver_heartbeat_metrics_add_drive_data);
DECLARE_int32(TEST_load_balancer_wait_after_count_pending_tasks_ms);
DECLARE_int32(TEST_load_balancer_wait_ms);
DECLARE_int32(TEST_slowdown_master_async_rpc_tasks_by_ms);
DECLARE_int32(catalog_manager_bg_task_wait_ms);
DECLARE_int32(load_balancer_max_concurrent_moves);
DECLARE_int32(min_leader_stepdown_retry_interval_ms);
DECLARE_int32(replication_factor);
DECLARE_int32(tserver_heartbeat_metrics_interval_ms);
DECLARE_string(instance_uuid_override);

using namespace std::literals;

namespace yb {
namespace integration_tests {

namespace {

const auto kDefaultTimeout = 30000ms;

class StatEmuEnv : public EnvWrapper {
 public:
  StatEmuEnv() : EnvWrapper(Env::Default()) { }

  virtual Result<FilesystemStats> GetFilesystemStatsBytes(const std::string& f) override {
    std::lock_guard lock(data_mutex_);
    auto i = stats_.find(f);
    if (i == stats_.end()) {
      return target()->GetFilesystemStatsBytes(f);
    }
    return i->second;
  }

  void AddPathStats(const std::string& path, const Env::FilesystemStats& stats) {
    std::lock_guard lock(data_mutex_);
    ASSERT_TRUE(stats_.emplace(path, stats).second);
  }

 private:
  std::unordered_map<std::string, Env::FilesystemStats> stats_ GUARDED_BY(data_mutex_);
  std::mutex data_mutex_;
};

void WaitForReplicaOnTS(yb::MiniCluster* mini_cluster,
                        const yb::client::YBTableName& table_name,
                        const std::string& ts_uuid,
                        int min_expected_count = 1) {

  ASSERT_OK(WaitFor([&]() -> Result<bool> {
    auto leader_mini_master = mini_cluster->GetLeaderMiniMaster();
    if (!leader_mini_master.ok()) {
      return false;
    }
    scoped_refptr<master::TableInfo> tbl_info =
      (*leader_mini_master)->catalog_manager().
          GetTableInfoFromNamespaceNameAndTableName(table_name.namespace_type(),
                                                    table_name.namespace_name(),
                                                    table_name.table_name());
    int count = min_expected_count;
    for (const auto& tablet : VERIFY_RESULT(tbl_info->GetTablets())) {
      auto replica_map = tablet->GetReplicaLocations();
      count -= replica_map->count(ts_uuid);
      if (count <= 0) {
        return true;
      }
    }
    return false;
  }, kDefaultTimeout, "WaitForAddTaskToBeProcessed"));
}

void WaitLoadBalancerActive(
    client::YBClient* client, const std::string& msg = "IsLoadBalancerActive",
    const std::chrono::milliseconds timeout = kDefaultTimeout) {
  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        bool is_idle = VERIFY_RESULT(client->IsLoadBalancerIdle());
        return !is_idle;
      },
      timeout * kTimeMultiplier, msg));
}

void WaitLoadBalancerIdle(
    client::YBClient* client, const std::string& msg = "IsLoadBalancerIdle",
    const std::chrono::milliseconds timeout = kDefaultTimeout) {
  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> { return client->IsLoadBalancerIdle(); }, timeout * kTimeMultiplier,
      msg));
}

struct TSDriveStats {
  std::unordered_map<std::string, std::vector<TabletId>> dir_tablets;
  int num_leaders = 0;
};

using DriveStats = std::unordered_map<TabletServerId, TSDriveStats>;

Result<DriveStats> GetTabletsDriveStats(
    MiniCluster* mini_cluster, const client::YBTableName& table_name) {
  DriveStats result;
  scoped_refptr<master::TableInfo> tbl_info =
    VERIFY_RESULT(mini_cluster->GetLeaderMiniMaster())->catalog_manager().
      GetTableInfoFromNamespaceNameAndTableName(table_name.namespace_type(),
                                                table_name.namespace_name(),
                                                table_name.table_name());
  for (const auto& tablet : VERIFY_RESULT(tbl_info->GetTablets())) {
    auto replica_map = tablet->GetReplicaLocations();
    for (const auto& [ts_uuid, replica] : *replica_map) {
      auto& ts = result[ts_uuid];
      if (replica.role == PeerRole::LEADER) {
        ++ts.num_leaders;
      }
      if (!replica.fs_data_dir.empty()) {
        ts.dir_tablets[replica.fs_data_dir].push_back(tablet->id());
      }
    }
  }
  return result;
}

} // namespace


class LoadBalancerMiniClusterTestBase : public YBTableTestBase {
 protected:
  bool use_yb_admin_client() override { return true; }

  bool use_external_mini_cluster() override { return false; }

  bool enable_ysql() override {
    // Do not create the transaction status table.
    return false;
  }
};

class LoadBalancerMiniClusterTestWithoutData : public LoadBalancerMiniClusterTestBase {
 protected:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_tserver_heartbeat_metrics_add_drive_data) = false;
    YBTableTestBase::SetUp();
  }
};

class LoadBalancerMiniClusterTest : public LoadBalancerMiniClusterTestBase {
 protected:
  int num_drives() override {
    return 3;
  }

  int num_tablets() override {
    return 4;
  }

  Status AddTserverToBlacklist(size_t idx, bool leader_blacklist) {
    HostPort ts_hostport(mini_cluster()->mini_tablet_server(idx)->bound_rpc_addr());
    RETURN_NOT_OK(
        yb_admin_client_->ChangeBlacklist({ts_hostport}, true /* add */, leader_blacklist));
    return Status::OK();
  }

  Status RemoveTserverFromBlacklist(size_t idx, bool leader_blacklist) {
    HostPort ts_hostport(mini_cluster()->mini_tablet_server(idx)->bound_rpc_addr());
    RETURN_NOT_OK(
        yb_admin_client_->ChangeBlacklist({ts_hostport}, false /* add */, leader_blacklist));
    return Status::OK();
  }

  Status WaitForNoPendingDeletes() {
    auto ts_descriptors = VERIFY_RESULT(
        mini_cluster()->GetLeaderMiniMaster())->master()->ts_manager()->GetAllDescriptors();
    return WaitFor([&]() -> Result<bool> {
      for (const auto& ts : ts_descriptors) {
        if (ts->HasTabletDeletePending()) {
          return false;
        }
      }
      return true;
    }, kDefaultTimeout, "WaitForNoPendingDeletes");
  }

  void DeleteTableAsync() {
    if (table_exists_) {
      ASSERT_OK(client_->DeleteTable(table_name(), false /* wait */));
      table_exists_ = false;
    }
  }
};

class LoadBalancerMiniClusterRf3Test : public LoadBalancerMiniClusterTest {
 protected:
  size_t num_masters() override {
    return 3;
  }

  size_t num_tablet_servers() override {
    return 3;
  }
};

TEST_F(LoadBalancerMiniClusterRf3Test, DurationMetric) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_load_balancer_wait_ms) = 5;
  auto* mini_master = ASSERT_RESULT(mini_cluster()->GetLeaderMiniMaster());
  auto master_metric_entity = mini_master->master()->metric_entity();
  auto stats = master_metric_entity->FindOrCreateMetric<EventStats>(
      &METRIC_load_balancer_duration);
  auto bg_task_stats = master_metric_entity->FindOrCreateMetric<EventStats>(
      &METRIC_catalog_manager_bg_task_duration);
  // The metric should get a value.
  ASSERT_OK(WaitFor([&] {
    return stats->MeanValue() > 0;
  }, 10s, "load_balancer_duration gets a value"));
  // A pass can take less than 1 ms, so check that passes are recorded, not their duration.
  ASSERT_OK(WaitFor([&] {
    return bg_task_stats->underlying()->CurrentCount() > 0;
  }, 10s, "catalog_manager_bg_task_duration records passes"));

  ASSERT_OK(mini_cluster()->StepDownMasterLeader());

  // The metric quantiles should be reset by the stepdown.
  stats = master_metric_entity->FindOrCreateMetric<EventStats>(&METRIC_load_balancer_duration);
  ASSERT_OK(WaitFor([&] {
    return stats->MeanValue() == 0;
  }, 10s, "load_balancer_duration value resets"));
  ASSERT_OK(WaitFor([&] {
    return bg_task_stats->underlying()->CurrentCount() == 0;
  }, 10s, "catalog_manager_bg_task_duration resets"));
}

TEST_F(LoadBalancerMiniClusterTest, TaskTracker) {
  auto load_balancer = ASSERT_RESULT(
      mini_cluster()->GetLeaderMiniMaster())->master()->catalog_manager()->cluster_balancer();

  const auto& activity_buffer = load_balancer->TEST_activity_buffer();

  // Wait for load_balancer_num_idle_runs consecutive idle runs rather than one: a single idle run
  // can occur mid-move, and the move's follow-up tasks would then land in the next phase. Checking
  // every buffered run, not just the latest, catches a task type that shows up in only one run.
  auto wait_for_task_then_idle = [&](server::MonitoredTaskType type, const std::string& phase) {
    ASSERT_OK(WaitFor(
        [&] { return activity_buffer.AnyRunHasOnlyTasksOfType(type); },
        kDefaultTimeout * kTimeMultiplier, Format("Wait for $0 task to start", phase)));
    WaitLoadBalancerIdle(client_.get(), Format("Wait for $0 task to complete", phase));
  };

  // A partially filled buffer reports idle after fewer than load_balancer_num_idle_runs runs.
  ASSERT_OK(WaitFor([&] { return activity_buffer.IsFull(); }, kDefaultTimeout * kTimeMultiplier,
                    "Wait for activity buffer to fill"));
  ASSERT_NO_FATALS(
      WaitLoadBalancerIdle(client_.get(), "Wait for initial load balancing to complete"));

  // Add a tablet server. The load balancer should start an add server task.
  auto new_ts_index = mini_cluster()->num_tablet_servers();
  ASSERT_OK(mini_cluster()->AddTabletServer());
  ASSERT_NO_FATALS(wait_for_task_then_idle(server::MonitoredTaskType::kAddServer, "add server"));

  // Leader blacklist the new tablet server. The load balancer should start a stepdown task.
  ASSERT_OK(mini_cluster()->AddTServerToLeaderBlacklist(new_ts_index));
  ASSERT_NO_FATALS(wait_for_task_then_idle(server::MonitoredTaskType::kTryStepDown, "stepdown"));

  // Blacklist the new tablet server. The load balancer should start a remove server task.
  ASSERT_OK(mini_cluster()->AddTServerToBlacklist(new_ts_index));
  ASSERT_NO_FATALS(
      wait_for_task_then_idle(server::MonitoredTaskType::kRemoveServer, "remove server"));
}

TEST_F(LoadBalancerMiniClusterTest, TabletsInWrongPlacementMetric) {
  const int ts_idx = 0;
  auto* mini_master = ASSERT_RESULT(mini_cluster()->GetLeaderMiniMaster());
  auto cluster_metric_entity = mini_master->master()->metric_entity_cluster();
  auto tablets_in_wrong_placement =
      cluster_metric_entity->FindOrNull<AtomicGauge<uint32_t>>(METRIC_tablets_in_wrong_placement);
  ASSERT_EQ(tablets_in_wrong_placement->value(), 0);

  // Prevent moves so we can reliably read the metric and get a non-zero value.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_load_balancer_max_concurrent_adds) = 0;

  unsigned int peers_on_ts = 0;
  auto ts_uuid = mini_cluster_->mini_tablet_server(ts_idx)->server()->permanent_uuid();
  for (const auto& peer : ListTabletPeers(mini_cluster(), ListPeersFilter::kAll)) {
    if (peer->permanent_uuid() == ts_uuid) {
      ++peers_on_ts;
    }
  }
  ASSERT_GT(peers_on_ts, 0);

  ASSERT_EQ(tablets_in_wrong_placement->value(), 0);

  // Blacklist first tserver.
  ASSERT_OK(AddTserverToBlacklist(ts_idx, false /* leader_blacklist */));
  SleepFor(FLAGS_catalog_manager_bg_task_wait_ms * 2ms);
  ASSERT_EQ(tablets_in_wrong_placement->value(), peers_on_ts);

  // Change placement info to make first tserver invalid.
  // The invalid and blacklisted tablets should not be double-counted.
  ASSERT_OK(
      yb_admin_client_->ModifyPlacementInfo("cloud1.region2.zone,cloud2.region3.zone", 3, ""));
  SleepFor(FLAGS_catalog_manager_bg_task_wait_ms * 2ms);
  ASSERT_EQ(tablets_in_wrong_placement->value(), peers_on_ts);

  // Unblacklist first tserver.
  // The tablets are still invalid, so the metric should not change.
  ASSERT_OK(RemoveTserverFromBlacklist(ts_idx, false /* leader_blacklist */));
  SleepFor(FLAGS_catalog_manager_bg_task_wait_ms * 2ms);
  ASSERT_EQ(tablets_in_wrong_placement->value(), peers_on_ts);

  // Change placement info to make first tserver valid again.
  ASSERT_OK(yb_admin_client_->ModifyPlacementInfo(
      "cloud1.region1.zone,cloud1.region2.zone,cloud2.region3.zone", 3, ""));
  ASSERT_OK(WaitFor([&] {
    return tablets_in_wrong_placement->value() == 0;
  }, 5s, "Wait for tablets_in_wrong_placement to be 0"));
}

TEST_F(LoadBalancerMiniClusterTest, BlacklistedLeadersMetric) {
  auto* mini_master = ASSERT_RESULT(mini_cluster()->GetLeaderMiniMaster());
  auto cluster_metric_entity = mini_master->master()->metric_entity_cluster();
  auto blacklisted_leaders =
      cluster_metric_entity->FindOrNull<AtomicGauge<uint32_t>>(METRIC_blacklisted_leaders);
  ASSERT_EQ(blacklisted_leaders->value(), 0);

  // Prevent leader moves so we can reliably read the metric and get a non-zero value.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_load_balancer_max_concurrent_moves) = 0;

  // Leader blacklist first tserver.
  ASSERT_OK(AddTserverToBlacklist(0 /* idx */, true /* leader_blacklist */));
  ASSERT_OK(WaitFor([&] {
    return blacklisted_leaders->value() > 0;
  }, 5s, "Wait for blacklisted_leaders to reflect blacklisted leader"));
}

TEST_F(LoadBalancerMiniClusterTest, TableLoadDifferenceMetric) {
  const auto kNumTablets = static_cast<uint32_t>(num_tablets());
  auto* mini_master = ASSERT_RESULT(mini_cluster()->GetLeaderMiniMaster());
  auto cluster_metric_entity = mini_master->master()->metric_entity_cluster();
  auto load_difference_metric = cluster_metric_entity->FindOrNull<AtomicGauge<uint32_t>>(
      METRIC_total_table_load_difference);

  ASSERT_EQ(load_difference_metric->value(), 0);

  // Prevent moves temporarily so we can reliably read the metric and get a non-zero value.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_load_balancer_max_concurrent_adds) = 0;

  // Add a new node and wait for load difference to equal num_tablets * RF / num_tservers (we need
  // to move at least that many replicas onto the new node to balance the load).
  auto new_ts_index = mini_cluster()->num_tablet_servers();
  ASSERT_OK(mini_cluster()->AddTabletServer());
  ASSERT_OK(mini_cluster()->WaitForTabletServerCount(new_ts_index + 1));
  const auto expected_load_difference = (kNumTablets * 3) / mini_cluster_->num_tablet_servers();
  ASSERT_OK(WaitFor([&] {
    return load_difference_metric->value() == expected_load_difference;
  }, 5s, Format("load_difference should be $0", expected_load_difference)));

  // Enable moves and verify that load_difference monotonically decreases to 0.
  auto load_difference_low_water_mark = load_difference_metric->value();
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_load_balancer_max_concurrent_adds) = 1;
  ASSERT_OK(WaitFor([&]() -> Result<bool> {
    auto load_difference = load_difference_metric->value();
    if (load_difference > load_difference_low_water_mark) {
      return STATUS_FORMAT(
          IllegalState, "load_difference unexpectedly increased from $0 to $1",
          load_difference_low_water_mark, load_difference);
    }
    load_difference_low_water_mark = load_difference;
    return load_difference == 0 && VERIFY_RESULT(client_->IsLoadBalancerIdle());
  }, 30s, "Wait for tablet moves after adding ts-3"));
}

// See issue #6278. This test tests the segfault that used to occur during a rare race condition,
// where we would have an uninitialized TSDescriptor that we try to access.
// To trigger the race condition, we need a pending add task that gets completed after
// CountPendingTasksUnlocked, and for the tserver that the add is going to needs to be marked as
// not live before hitting AnalyzeTablets.
TEST_F(LoadBalancerMiniClusterTest, UninitializedTSDescriptorOnPendingAddTest) {
  const int test_bg_task_wait_ms = 5000;
  const int test_short_delay_ms = 100;
  // See MiniTabletServer::MiniTabletServer for default placement info.
  ASSERT_OK(yb_admin_client_->
    ModifyPlacementInfo("cloud1.region1.zone,cloud1.region2.zone,cloud2.region3.zone", 3, ""));

  // Disable load balancing.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_load_balancing) = false;

  // Increase the time between LB runs so we can better time things.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_catalog_manager_bg_task_wait_ms) = test_bg_task_wait_ms;
  // Set this to delay the add task so that we can have a pending add.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_slowdown_master_async_rpc_tasks_by_ms) =
      test_bg_task_wait_ms + test_short_delay_ms;
  // Insert a pause after finding pending tasks so that the race condition can be hit.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_load_balancer_wait_after_count_pending_tasks_ms) = 4000;
    // Don't allow for leader moves, only want add tasks.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_load_balancer_max_concurrent_moves) = 0;

  // Add new tserver in to force load balancer moves.
  tserver::TabletServerOptions extra_opts =
      ASSERT_RESULT(tserver::TabletServerOptions::CreateTabletServerOptions());
  // Important to set to cloud2 (see TEST_SetupConnectivity, we group servers in groups of two).
  extra_opts.SetPlacement("cloud2", "region3", "zone");
  ASSERT_OK(mini_cluster()->AddTabletServer(extra_opts));
  ASSERT_OK(mini_cluster()->WaitForTabletServerCount(num_tablet_servers() + 1));
  const auto ts3_uuid = mini_cluster_->mini_tablet_server(3)->server()->permanent_uuid();

  // Re-enable the load balancer.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_load_balancing) = true;

  // LB RUN #1 : Start an add server task.

  // LB RUN #2 : Count the pending add task, and then pause for
  //             FLAGS_TEST_load_balancer_wait_after_count_pending_tasks_ms.

  // Wait for the add task to be processed (at least one replica reporting on the new tserver).
  ASSERT_OK(WaitFor([&]() -> Result<bool> {
    auto leader_mini_master = mini_cluster()->GetLeaderMiniMaster();
    if (!leader_mini_master.ok()) {
      return false;
    }
    scoped_refptr<master::TableInfo> tbl_info =
      (*leader_mini_master)->catalog_manager().
          GetTableInfoFromNamespaceNameAndTableName(table_name().namespace_type(),
                                                    table_name().namespace_name(),
                                                    table_name().table_name());
    for (const auto& tablet : VERIFY_RESULT(tbl_info->GetTablets())) {
      auto replica_map = tablet->GetReplicaLocations();
      if (replica_map->find(ts3_uuid) != replica_map->end()) {
        return true;
      }
    }
    return false;
  }, kDefaultTimeout, "WaitForAddTaskToBeProcessed"));

  // Modify GetAllReportedDescriptors so that it does not report the new tserver
  // (this could happen normally from a late heartbeat).
  master::TSDescriptorVector ts_descs;
  ASSERT_RESULT(mini_cluster_->GetLeaderMiniMaster())
      ->ts_manager().GetAllReportedDescriptors(&ts_descs);
  auto ts3_it = std::find_if(
      ts_descs.cbegin(), ts_descs.cend(),
      [&ts3_uuid](const auto& ts_desc) -> bool {
        return ts_desc->id() == ts3_uuid; });
  ASSERT_NE(ts3_it, ts_descs.cend());
  {
    master::TSDescriptorPtr ts3_desc = *ts3_it;
    auto l = ts3_desc->LockForWrite();
    l.mutable_data()->pb.set_state(master::SysTabletServerEntryPB::REPLACED);
    l.Commit();
  }

  // LB run #2 will now continue, with GetAllReportedDescriptors not reporting this tserver, but
  // with GetReplicaLocations reporting it.

  ASSERT_OK(WaitFor([&]() -> Result<bool> {
    bool is_idle = VERIFY_RESULT(client_->IsLoadBalancerIdle());
    return !is_idle;
  },  kDefaultTimeout * 2, "IsLoadBalancerActive"));

  // If the seg fault occurs, it will occur in the first 2 runs.
  SleepFor(MonoDelta::FromMilliseconds(3 * test_bg_task_wait_ms));

  // If it has yet to happen, bring back the tserver so that load balancing can complete.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_catalog_manager_bg_task_wait_ms) = 1000;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_slowdown_master_async_rpc_tasks_by_ms) = 0;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_load_balancer_wait_after_count_pending_tasks_ms) = 0;

  ASSERT_OK(WaitFor([&]() -> Result<bool> {
    return client_->IsLoadBalancerIdle();
  },  kDefaultTimeout * 2, "IsLoadBalancerIdle"));
}

// Tests that load balancer shouldn't run for deleted/deleting tables.
TEST_F(LoadBalancerMiniClusterTest, NoLBOnDeletedTables) {
  // Delete the table.
  DeleteTable();

  LOG(INFO) << "Successfully sent Delete RPC.";
  // Wait for the table to be removed.
  ASSERT_OK(WaitFor([&]() -> Result<bool> {
    // 1) Should not list it in ListTables.
    const auto tables = VERIFY_RESULT(client_->ListTables(/* filter */ "",
                                                /* exclude_ysql */ true));
    if (master::kNumSystemTables != tables.size()) {
      return false;
    }

    // 2) Should respond to GetTableSchema with a NotFound error.
    client::YBSchema schema;
    dockv::PartitionSchema partition_schema;
    Status s = client_->GetTableSchema(
        client::YBTableName(YQL_DATABASE_CQL,
                            table_name().namespace_name(),
                            table_name().table_name()),
        &schema, &partition_schema);
    if (!s.IsNotFound()) {
      return false;
    }

    return true;
  }, kDefaultTimeout, "HasTableBeenDeleted"));

  LOG(INFO) << "Table deleted successfully.";

  // We should be able to find the deleted table in the list of skipped tables now.
  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        auto leader_mini_master = mini_cluster()->GetLeaderMiniMaster();
        if (!leader_mini_master.ok()) {
          return false;
        }
        const auto tables = (*leader_mini_master)
                                ->catalog_manager()
                                .cluster_balancer()
                                ->GetAllTablesClusterBalancerSkipped();
        for (const auto& table : tables) {
          if (table->name() == table_name().table_name() &&
              table->namespace_name() == table_name().namespace_name()) {
            return true;
          }
        }
        return false;
      },
      kDefaultTimeout,
      "IsLBSkippingDeletedTables"));
}

// Check flow tablet size data from tserver to master
TEST_F(LoadBalancerMiniClusterTest, CheckTabletSizeData) {
  auto num_peers = ListTabletPeers(mini_cluster(), ListPeersFilter::kAll).size();

  auto& catalog_manager =
      ASSERT_RESULT(mini_cluster()->GetLeaderMiniMaster())->catalog_manager();

  scoped_refptr<master::TableInfo> tbl_info = catalog_manager.
        GetTableInfoFromNamespaceNameAndTableName(table_name().namespace_type(),
                                                  table_name().namespace_name(),
                                                  table_name().table_name());
  int updated = 0;
  for (const auto& tablet : ASSERT_RESULT(tbl_info->GetTablets())) {
    auto replica_map = tablet->GetReplicaLocations();
    for (const auto& replica : *replica_map.get()) {
      if (!replica.second.fs_data_dir.empty()) {
        ++updated;
      }
    }
  }
  ASSERT_EQ(updated, num_peers);
}

TEST_F(LoadBalancerMiniClusterTest, CheckLoadBalanceDisabledDriveAware) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_load_balancer_drive_aware) = false;

  // Add new tserver to force load balancer moves.
  auto new_ts_index = mini_cluster()->num_tablet_servers();
  ASSERT_OK(mini_cluster()->AddTabletServer());
  ASSERT_OK(mini_cluster()->WaitForTabletServerCount(new_ts_index + 1));
  auto new_ts_uuid = mini_cluster()->mini_tablet_server(new_ts_index)->server()->permanent_uuid();

  // Wait for the add task to be processed (at least one replica reporting on the new tserver).
  WaitForReplicaOnTS(mini_cluster(), table_name(), new_ts_uuid);
}

TEST_F_EX(LoadBalancerMiniClusterTest, CheckLoadBalanceWithoutDriveData,
          LoadBalancerMiniClusterTestWithoutData) {
  // Add new tserver to force load balancer moves.
  auto new_ts_index = mini_cluster()->num_tablet_servers();
  ASSERT_OK(mini_cluster()->AddTabletServer());
  ASSERT_OK(mini_cluster()->WaitForTabletServerCount(new_ts_index + 1));
  auto new_ts_uuid = mini_cluster()->mini_tablet_server(new_ts_index)->server()->permanent_uuid();

  // Wait for the add task to be processed (at least one replica reporting on the new tserver).
  WaitForReplicaOnTS(mini_cluster(), table_name(), new_ts_uuid);

  // Drive data should be empty
  scoped_refptr<master::TableInfo> tbl_info =
    ASSERT_RESULT(mini_cluster()->GetLeaderMiniMaster())->catalog_manager().
        GetTableInfoFromNamespaceNameAndTableName(table_name().namespace_type(),
                                                  table_name().namespace_name(),
                                                  table_name().table_name());
  for (const auto& tablet : ASSERT_RESULT(tbl_info->GetTablets())) {
    auto replica_map = tablet->GetReplicaLocations();
    for (const auto& replica : *replica_map.get()) {
      ASSERT_EQ(replica.second.drive_info.sst_files_size, 0);
      ASSERT_EQ(replica.second.drive_info.wal_files_size, 0);
    }
  }
}

TEST_F(LoadBalancerMiniClusterTest, CheckLoadBalanceDriveAware) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_min_leader_stepdown_retry_interval_ms) = 0;

  // Wait LB to move leaders
  SleepFor(MonoDelta::FromMilliseconds(FLAGS_catalog_manager_bg_task_wait_ms * 2));
  WaitLoadBalancerIdle(client_.get());

  auto before = ASSERT_RESULT(GetTabletsDriveStats(mini_cluster(), table_name()));

  // Add new tserver to force load balancer moves.
  auto new_ts_index = mini_cluster()->num_tablet_servers();
  ASSERT_OK(mini_cluster()->AddTabletServer());
  ASSERT_OK(mini_cluster()->WaitForTabletServerCount(new_ts_index + 1));
  auto new_ts_uuid = mini_cluster()->mini_tablet_server(new_ts_index)->server()->permanent_uuid();

  // Wait LB to move tablets to new ts
  WaitLoadBalancerActive(client_.get());
  WaitLoadBalancerIdle(client_.get());

  auto after = ASSERT_RESULT(GetTabletsDriveStats(mini_cluster(), table_name()));

  int balanced_servers = 0;
  for (size_t ts_index = 0; ts_index < new_ts_index; ++ts_index) {
    const auto ts_uuid = mini_cluster()->mini_tablet_server(ts_index)->server()->permanent_uuid();
    std::vector<std::string> drives;
    auto& ts_before = before[ts_uuid];
    auto& ts_after = after[ts_uuid];
    for (const auto& drive : ts_before.dir_tablets) {
      drives.emplace_back(drive.first);
    }
    ASSERT_FALSE(drives.empty());
    std::sort(drives.begin(), drives.end());
    LOG(INFO) << "P " << ts_uuid;
    LOG(INFO) << "Leaders before: " << ts_before.num_leaders << " after: " << ts_after.num_leaders;

    size_t tablets = ts_after.dir_tablets[drives.front()].size();
    bool drives_balanced = true;
    for (const auto& drive : drives) {
      LOG(INFO) << drive << " before: " << AsString(ts_before.dir_tablets[drive]) <<
                   " after: " << AsString(ts_after.dir_tablets[drive]);
      if (ts_after.dir_tablets[drive].size() != tablets) {
        drives_balanced = false;
      }
    }
    if (drives_balanced) {
      ++balanced_servers;
    }
  }

  // There are 4 tablets in this test and each tserver has 3 disks.
  // The goal of the test is to get 1 tablet on each disk after adding a new tablet server.
  // Before adding a tserver we have 2 tablets on some disk for all tservers, and 1 tablet on the
  // other disks. It could happen that the same two tablets share a disk on all tservers.
  // In this case we cannot guarantee even disk load, but at least 2 original tservers should have
  // a balanced disks after load balancing.
  ASSERT_GE(balanced_servers, 2);
}

TEST_F(LoadBalancerMiniClusterTest, ClearPendingDeletesOnFailure) {
  // Make sure that deleting tablet task is failed/times out.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_fail_async_delete_replica_task) = true;
  // Delete the table, async. The sync call will fail since the table will not get deleted.
  DeleteTableAsync();
  // This sleep currently functions to wait until all DeleteTablet RPCs have been sent out and have
  // failed. Need a better condition here.
  ASSERT_OK(WaitFor([&]() -> Result<bool> {
    auto& catalog_manager =
        VERIFY_RESULT(mini_cluster()->GetLeaderMiniMaster())->catalog_manager();
    auto recent_tasks = catalog_manager.GetRecentTasks();
    auto num_delete_tasks = 0;
    // Make sure that all deleted tasks triggered have failed and at least 1 delete has been
    // triggered.
    for (const auto& task : recent_tasks) {
      if (task->type() == server::MonitoredTaskType::kDeleteReplica) {
        if (task->state() != server::MonitoredTaskState::kFailed) {
          return false;
        }
        num_delete_tasks++;
      }
    }
    return num_delete_tasks > 0;
  }, kDefaultTimeout, "deleted tasks failed"));
  ASSERT_OK(WaitForNoPendingDeletes());
}

class RemoveSteppedDownLeaderTest : public LoadBalancerMiniClusterTest {
 protected:
  void SetUp() override {
    LoadBalancerMiniClusterTest::SetUp();
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_load_balancing) = false;
    auto& catalog_manager = ASSERT_RESULT(mini_cluster()->GetLeaderMiniMaster())->catalog_manager();
    auto table = catalog_manager.GetTableInfoFromNamespaceNameAndTableName(
        table_name().namespace_type(), table_name().namespace_name(), table_name().table_name());
    ASSERT_NE(table, nullptr);
    tablet_ = ASSERT_RESULT(table->GetTablets()).front();
    old_leader_ = ASSERT_RESULT(tablet_->GetLeader())->id();
  }

  void TearDown() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_tserver_disable_heartbeat) = false;
    LoadBalancerMiniClusterTest::TearDown();
  }

  // Steps down the leader in favor of new_leader (the leader's own pick if empty) and removes it,
  // with tserver heartbeats paused so that the master keeps the stepped-down peer as leader.
  Status StepDownAndRemoveLeader(const TabletServerId& new_leader = "") {
    auto* mini_master = VERIFY_RESULT(mini_cluster()->GetLeaderMiniMaster());
    auto& catalog_manager = mini_master->catalog_manager();
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_tserver_disable_heartbeat) = true;
    auto task = std::make_shared<master::AsyncTryStepDown>(
        mini_master->master(), catalog_manager.AsyncTaskPool(), tablet_,
        tablet_->LockForRead()->pb.committed_consensus_state(), old_leader_,
        /* also_remove_replica = */ true, catalog_manager.GetLeaderEpochInternal(), "test",
        new_leader);
    tablet_->table()->AddTask(task);
    return task->Run();
  }

  Status WaitForOldLeaderRemoved() {
    return WaitFor([&]() -> Result<bool> {
      for (const auto& peer : VERIFY_RESULT(ListTabletPeers(mini_cluster(), tablet_->id()))) {
        auto consensus = VERIFY_RESULT(peer->GetConsensus());
        if (consensus->GetLeaderStatus() == consensus::LeaderStatus::NOT_LEADER) {
          continue;
        }
        return std::ranges::none_of(
            consensus->CommittedConfig().peers(), [&](const consensus::RaftPeerPB& config_peer) {
              return config_peer.permanent_uuid() == old_leader_;
            });
      }
      return false;
    }, kDefaultTimeout, "Old leader removed from the config");
  }

  master::TabletInfoPtr tablet_;
  TabletServerId old_leader_;
};

// The master learns of a new leader only from tablet reports, so the remove that follows a leader
// stepdown reaches the old leader first. It must still remove the replica (#32364).
TEST_F(RemoveSteppedDownLeaderTest, BeforeNewLeaderIsReported) {
  StringWaiterLogSink remove_failed_on_old_leader(
      Format("ChangeConfig() failed on leader $0 due to error NOT_THE_LEADER", old_leader_));
  ASSERT_OK(StepDownAndRemoveLeader());
  ASSERT_OK(remove_failed_on_old_leader.WaitFor(kDefaultTimeout));
  ASSERT_EQ(ASSERT_RESULT(tablet_->GetLeader())->id(), old_leader_);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_tserver_disable_heartbeat) = false;
  ASSERT_OK(WaitForOldLeaderRemoved());
}

// With a nominated new leader, the remove goes to the nominee and does not wait for the master to
// learn of the new leader.
TEST_F(RemoveSteppedDownLeaderTest, AtNominatedLeader) {
  TabletServerId nominee;
  for (const auto& peer : tablet_->LockForRead()->pb.committed_consensus_state().config().peers()) {
    if (peer.permanent_uuid() != old_leader_) {
      nominee = peer.permanent_uuid();
      break;
    }
  }
  ASSERT_FALSE(nominee.empty());
  // The leader refuses to step down to a nominee it has not seen catch up. Wait for the leader to
  // be ready, so that its majority-replicated op no longer moves.
  ASSERT_OK(WaitFor([&]() -> Result<bool> {
    for (const auto& peer : VERIFY_RESULT(ListTabletPeers(mini_cluster(), tablet_->id()))) {
      if (peer->permanent_uuid() == old_leader_) {
        auto consensus = VERIFY_RESULT(peer->GetRaftConsensus());
        return consensus->GetLeaderStatus() == consensus::LeaderStatus::LEADER_AND_READY &&
               consensus->TEST_CanPeerBecomeLeader(nominee);
      }
    }
    return false;
  }, kDefaultTimeout * kTimeMultiplier, "Leader sees the nominee caught up"));
  ASSERT_OK(StepDownAndRemoveLeader(nominee));
  ASSERT_OK(WaitForOldLeaderRemoved());
  ASSERT_EQ(ASSERT_RESULT(tablet_->GetLeader())->id(), old_leader_);
}

TEST_F(LoadBalancerMiniClusterTest, LeaderMovesWithGeopartitionedTables) {
  ASSERT_OK(yb_admin_client_->ModifyPlacementInfo(
      "cloud1.region1.zone,cloud1.region2.zone,cloud2.region3.zone", 3, ""));

  // Add new set of tservers.
  for (const auto& [cloud, region, uuid] : {
           std::tuple("cloud2", "region4", "fffffffffffffffffffffffffffffffc"),
           std::tuple("cloud3", "region5", "fffffffffffffffffffffffffffffffd"),
           std::tuple("cloud3", "region6", "fffffffffffffffffffffffffffffffe"),
       }) {
    // Set large instance uuids to make sure these tservers are sorted last when breaking ties.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_instance_uuid_override) = uuid;
    tserver::TabletServerOptions extra_opts =
        ASSERT_RESULT(tserver::TabletServerOptions::CreateTabletServerOptions());
    extra_opts.SetPlacement(cloud, region, "zone");
    ASSERT_OK(mini_cluster()->AddTabletServer(extra_opts));
  }
  ASSERT_OK(mini_cluster()->WaitForTabletServerCount(num_tablet_servers() + 3));

  // Create two new tables.
  for (int i = 2; i <= 3; ++i) {
    client::YBTableName tn(
        YQL_DATABASE_CQL, table_name().namespace_name(), "kv-table-test-" + std::to_string(i));
    client::YBSchemaBuilder b;
    b.AddColumn("k")->Type(DataType::BINARY)->NotNull()->HashPrimaryKey();
    b.AddColumn("v")->Type(DataType::BINARY)->NotNull();
    ASSERT_OK(b.Build(&schema_));

    ASSERT_OK(NewTableCreator()->table_name(tn).schema(&schema_).Create());
  }

  // Get the same order of tables as the load balancer processes them in.
  auto& catalog_manager = ASSERT_RESULT(mini_cluster()->GetLeaderMiniMaster())->catalog_manager();
  auto all_tables =
      catalog_manager.GetTables(master::GetTablesMode::kAll, master::PrimaryTablesOnly::kTrue);

  // Select the first table to be processed by the load balancer, and move it to the other region.
  client::YBTableName first_table_name(
      YQLDatabase::YQL_DATABASE_CQL, all_tables[0]->namespace_name(), all_tables[0]->name());
  ASSERT_OK(yb_admin_client_->ModifyTablePlacementInfo(
      first_table_name, "cloud2.region4.zone,cloud3.region5.zone,cloud3.region6.zone", 3, ""));

  // Wait for the load balancer to finish.
  WaitLoadBalancerActive(
      client_.get(), "Waiting for LB to begin after changing placement of first table");
  // Full move of a table may take a bit longer, so wait longer for idle.
  WaitLoadBalancerIdle(
      client_.get(), "Waiting for load to settle after changing placement of first table",
      kDefaultTimeout * 2);

  auto leader_counts = ASSERT_RESULT(yb_admin_client_->GetLeaderCounts(first_table_name));
  LOG(INFO) << "Leader counts before blacklist: " << ToString(leader_counts);

  // Now leader blacklist one of the new tservers. Ensure that the load balancer is able to move
  // leaders off of it.
  ASSERT_OK(AddTserverToBlacklist(4, true /* leader_blacklist */));
  WaitLoadBalancerActive(client_.get(), "Waiting for LB to begin after blacklisting tserver");
  WaitLoadBalancerIdle(client_.get(), "Waiting for load to settle after blacklisting tserver");

  // Assert that the leaders have been moved off of the leader blacklisted tserver.
  leader_counts = ASSERT_RESULT(yb_admin_client_->GetLeaderCounts(first_table_name));
  LOG(INFO) << "Leader counts after blacklist: " << ToString(leader_counts);
  ASSERT_EQ(leader_counts.at(mini_cluster_->mini_tablet_server(4)->server()->permanent_uuid()), 0);

  // Finally, remove the tserver from the blacklist.
  ASSERT_OK(RemoveTserverFromBlacklist(4, true /* leader_blacklist */));
  WaitLoadBalancerActive(client_.get(), "Waiting for LB to begin after unblacklisting tserver");
  WaitLoadBalancerIdle(client_.get(), "Waiting for load to settle after unblacklisting tserver");

  // Ensure that even though we picked the first table to move, the load balancer is able to move
  // leaders based on the correct overall global load, and not just the global load at the time of
  // AnalyzeTablets.
  leader_counts = ASSERT_RESULT(yb_admin_client_->GetLeaderCounts(first_table_name));
  LOG(INFO) << "Leader counts after unblacklist: " << ToString(leader_counts);
  ASSERT_GT(leader_counts.at(mini_cluster_->mini_tablet_server(4)->server()->permanent_uuid()), 0);
}

class LoadBalancerFailedDrive : public LoadBalancerMiniClusterTestBase {
 protected:
  void SetUp() override {
    ts_env_.reset(new MultiDriveTestEnv());
    ts_rocksdb_env_.reset(new rocksdb::MultiDriveTestEnv());
    YBTableTestBase::SetUp();
  }

  void BeforeStartCluster() override {
    auto ts1_drive0 = mini_cluster()->GetTabletServerDrive(0, 0);
    dynamic_cast<MultiDriveTestEnv*>(ts_env_.get())->AddFailedPath(ts1_drive0);
    dynamic_cast<rocksdb::MultiDriveTestEnv*>(ts_rocksdb_env_.get())->AddFailedPath(ts1_drive0);
  }

  int num_drives() override {
    return 3;
  }

  int num_tablets() override {
    return 4;
  }

  size_t num_tablet_servers() override {
    return 4;
  }
};

TEST_F(LoadBalancerFailedDrive, CheckTabletSizeData) {
  WaitLoadBalancerActive(client_.get());
  WaitLoadBalancerIdle(client_.get());

  auto& catalog_manager =
      ASSERT_RESULT(mini_cluster()->GetLeaderMiniMaster())->catalog_manager();

  scoped_refptr<master::TableInfo> tbl_info = catalog_manager.
      GetTableInfoFromNamespaceNameAndTableName(table_name().namespace_type(),
                                                table_name().namespace_name(),
                                                table_name().table_name());
  const auto ts1_uuid = mini_cluster_->mini_tablet_server(0)->server()->permanent_uuid();
  for (const auto& tablet : ASSERT_RESULT(tbl_info->GetTablets())) {
    auto replica_map = tablet->GetReplicaLocations();
    for (const auto& replica : *replica_map.get()) {
      EXPECT_NE(ts1_uuid, replica.first);
    }
  }
}

} // namespace integration_tests
} // namespace yb
