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

#include <algorithm>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>

#include <gtest/gtest.h>

#include "yb/client/client.h"
#include "yb/client/table.h"
#include "yb/client/table_creator.h"
#include "yb/client/table_handle.h"
#include "yb/client/yb_table_name.h"

#include "yb/common/common_net.h"
#include "yb/common/common_types.pb.h"
#include "yb/common/wire_protocol.h"

#include "yb/consensus/raft_consensus.h"

#include "yb/gutil/casts.h"

#include "yb/integration-tests/cluster_itest_util.h"
#include "yb/integration-tests/external_mini_cluster.h"
#include "yb/integration-tests/yb_mini_cluster_test_base.h"
#include "yb/integration-tests/yb_table_test_base.h"

#include "yb/master/catalog_entity_info.h"
#include "yb/master/catalog_manager.h"
#include "yb/master/catalog_manager_if.h"
#include "yb/master/master-test-util.h"
#include "yb/master/master.h"
#include "yb/master/master_backup.proxy.h"
#include "yb/master/master_cluster.proxy.h"
#include "yb/master/master_cluster_client.h"
#include "yb/master/master_heartbeat.proxy.h"
#include "yb/master/master_types.pb.h"
#include "yb/master/scoped_leader_shared_lock.h"
#include "yb/master/ts_descriptor.h"
#include "yb/master/ts_manager.h"

#include "yb/rpc/messenger.h"
#include "yb/rpc/proxy.h"
#include "yb/rpc/rpc_controller.h"
#include "yb/tablet/tablet.h"
#include "yb/tablet/tablet_peer.h"

#include "yb/tserver/mini_tablet_server.h"
#include "yb/tserver/tablet_server.h"
#include "yb/tserver/ts_tablet_manager.h"
#include "yb/tserver/tserver_types.pb.h"
#include "yb/tserver/tserver_service.proxy.h"

#include "yb/util/backoff_waiter.h"
#include "yb/util/logging_test_util.h"
#include "yb/util/metrics.h"
#include "yb/util/storage_tier.h"
#include "yb/util/tostring.h"

#include "yb/yql/pgwrapper/libpq_utils.h"

using namespace std::literals;

DECLARE_bool(wait_for_full_tablet_reports_on_blacklist_completion);

DECLARE_uint64(TEST_delay_sys_catalog_reload_secs);
DECLARE_int32(blacklist_progress_initial_delay_secs);
DECLARE_int32(catalog_manager_bg_task_wait_ms);
DECLARE_uint32(drained_blacklisted_tservers_refresh_interval_ms);
DECLARE_uint64(TEST_delay_sys_catalog_reload_secs);
DECLARE_bool(enable_load_balancing);
DECLARE_bool(send_blacklisted_tservers_on_heartbeat);
DECLARE_int32(heartbeat_interval_ms);
DECLARE_int32(raft_heartbeat_interval_ms);
DECLARE_bool(TEST_pause_before_remote_bootstrap);
DECLARE_bool(TEST_skip_election_when_fail_detected);
DECLARE_bool(TEST_tserver_disable_heartbeat);
DECLARE_int32(committed_config_change_role_timeout_sec);
DECLARE_string(TEST_master_universe_uuid);
DECLARE_int32(TEST_mini_cluster_registration_wait_time_sec);
DECLARE_int32(tserver_unresponsive_timeout_ms);
DECLARE_bool(persist_tserver_registry);
DECLARE_bool(enable_tiered_storage);
DECLARE_uint32(xcluster_guarded_lease_duration_ms);
DECLARE_uint64(max_clock_skew_usec);
DECLARE_bool(master_enable_universe_uuid_heartbeat_check);
DECLARE_int32(data_size_metric_updater_interval_sec);
DECLARE_double(heartbeat_safe_deadline_ratio);
DECLARE_int32(heartbeat_rpc_timeout_ms);
DECLARE_int32(tserver_heartbeat_metrics_interval_ms);
DECLARE_int32(tablet_report_limit);
DECLARE_int32(replication_factor);
DECLARE_uint64(TEST_inject_latency_during_tablet_report_ms);
DECLARE_bool(enable_tiered_storage);
DECLARE_int32(tier_migration_reconcile_interval_sec);
DECLARE_bool(master_enable_deleted_tablet_cleanup);
DECLARE_int32(tablet_creation_timeout_ms);
DECLARE_bool(TEST_do_not_start_election_test_only);

METRIC_DECLARE_histogram(handler_latency_yb_master_MasterHeartbeat_TSHeartbeat);

namespace yb::integration_tests {

class MasterHeartbeatITest : public YBTableTestBase {
 public:
  void SetUp() override {
    YBTableTestBase::SetUp();
    proxy_cache_ = std::make_unique<rpc::ProxyCache>(client_->messenger());
  }
 protected:
  std::unique_ptr<rpc::ProxyCache> proxy_cache_;
};

master::TSToMasterCommonPB MakeTSToMasterCommonPB(
    const master::TSDescriptor& ts, std::optional<int64_t> seqno) {
  master::TSToMasterCommonPB common;
  common.mutable_ts_instance()->set_permanent_uuid(ts.permanent_uuid());
  common.mutable_ts_instance()->set_instance_seqno(seqno ? *seqno : ts.latest_seqno());
  return common;
}

master::TabletReportPB MakeTabletReportPBWithNewLeader(
    master::TSDescriptor* ts, master::TabletInfo* tablet, bool incremental,
    int32_t report_seqno) {
  master::TabletReportPB report;
  report.set_is_incremental(incremental);
  report.set_sequence_number(report_seqno);
  auto* tablet_report = report.add_updated_tablets();
  tablet_report->set_tablet_id(tablet->id());
  auto* committed_state = tablet_report->mutable_committed_consensus_state();
  *committed_state = tablet->LockForRead()->pb.committed_consensus_state();
  const auto prev_term = committed_state->current_term();
  committed_state->set_leader_uuid(ts->permanent_uuid());
  committed_state->set_current_term(prev_term + 1);

  auto& raft_config = *committed_state->mutable_config();
  auto* new_peer = raft_config.add_peers();
  raft_config.set_committed_op_index(raft_config.committed_op_index() + 1);
  new_peer->set_permanent_uuid(ts->permanent_uuid());
  new_peer->set_member_type(consensus::PeerMemberType::VOTER);
  auto ts_info = ts->GetTSInformationPB();
  *new_peer->mutable_last_known_private_addr() =
      ts_info.registration().common().private_rpc_addresses();
  *new_peer->mutable_last_known_broadcast_addr() =
      ts_info.registration().common().broadcast_addresses();
  *new_peer->mutable_cloud_info() = ts_info.registration().common().cloud_info();
  tablet_report->set_state(tablet::RaftGroupStatePB::RUNNING);
  tablet_report->set_tablet_data_state(tablet::TabletDataState::TABLET_DATA_READY);
  return report;
}

// With as_config_change the report advances the committed config index, so the master persists
// the new config instead of only patching its in-memory replica map.
master::TabletReportPB MakeTabletReportPBWithNewPeer(
    const std::string& uuid_to_add, const master::TSInformationPB& ts_info_to_add,
    master::TabletInfo* tablet, bool incremental, int32_t report_seqno,
    bool as_config_change = false) {
  master::TabletReportPB report;
  report.set_is_incremental(incremental);
  report.set_sequence_number(report_seqno);
  auto* tablet_report = report.add_updated_tablets();
  tablet_report->set_tablet_id(tablet->id());
  auto* consensus = tablet_report->mutable_committed_consensus_state();
  *consensus = tablet->LockForRead()->pb.committed_consensus_state();
  if (as_config_change) {
    consensus->mutable_config()->set_committed_op_index(
        consensus->config().committed_op_index() + 1);
  }
  auto* new_peer = consensus->mutable_config()->add_peers();
  new_peer->set_permanent_uuid(uuid_to_add);
  new_peer->set_member_type(consensus::PeerMemberType::VOTER);
  *new_peer->mutable_last_known_private_addr() =
      ts_info_to_add.registration().common().private_rpc_addresses();
  *new_peer->mutable_last_known_broadcast_addr() =
      ts_info_to_add.registration().common().broadcast_addresses();
  *new_peer->mutable_cloud_info() = ts_info_to_add.registration().common().cloud_info();
  tablet_report->set_state(tablet::RaftGroupStatePB::RUNNING);
  tablet_report->set_tablet_data_state(tablet::TabletDataState::TABLET_DATA_READY);
  return report;
}

// Reports a committed config change that evicts uuid_to_remove, with reporter_uuid as the leader
// of a new term so the master accepts the new leader alongside the new config index.
master::TabletReportPB MakeTabletReportPBWithoutPeer(
    const std::string& uuid_to_remove, const std::string& reporter_uuid,
    master::TabletInfo* tablet, bool incremental, int32_t report_seqno) {
  master::TabletReportPB report;
  report.set_is_incremental(incremental);
  report.set_sequence_number(report_seqno);
  auto* tablet_report = report.add_updated_tablets();
  tablet_report->set_tablet_id(tablet->id());
  auto* consensus = tablet_report->mutable_committed_consensus_state();
  *consensus = tablet->LockForRead()->pb.committed_consensus_state();
  consensus->set_leader_uuid(reporter_uuid);
  consensus->set_current_term(consensus->current_term() + 1);
  auto& raft_config = *consensus->mutable_config();
  raft_config.set_committed_op_index(raft_config.committed_op_index() + 1);
  auto* peers = raft_config.mutable_peers();
  for (int i = 0; i < peers->size(); ++i) {
    if (peers->Get(i).permanent_uuid() == uuid_to_remove) {
      peers->DeleteSubrange(i, 1);
      break;
    }
  }
  tablet_report->set_state(tablet::RaftGroupStatePB::RUNNING);
  tablet_report->set_tablet_data_state(tablet::TabletDataState::TABLET_DATA_READY);
  return report;
}

TEST_F(MasterHeartbeatITest, PreventHeartbeatWrongCluster) {
  // First ensure that if a tserver heartbeats to a different cluster, heartbeats fail and
  // eventually, master marks servers as dead. Mock a different cluster by setting the flag
  // TEST_master_universe_uuid.
  const auto unresponsive_log_waiter_timeout = 20s * kTimeMultiplier;
  StringWaiterLogSink unresponsive_log_waiter("as UNRESPONSIVE: no heartbeat received for");
  ASSERT_OK(SET_FLAG(TEST_master_universe_uuid, Uuid::Generate().ToString()));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tserver_unresponsive_timeout_ms) = 10 * 1000;
  ASSERT_OK(mini_cluster_->WaitForTabletServerCount(0, true /* live_only */));
  ASSERT_OK(unresponsive_log_waiter.WaitFor(unresponsive_log_waiter_timeout));

  // When the flag is unset, ensure that master leader can register tservers.
  ASSERT_OK(SET_FLAG(TEST_master_universe_uuid, ""));
  ASSERT_OK(mini_cluster_->WaitForTabletServerCount(3, true /* live_only */));

  // Ensure that state for universe_uuid is persisted across restarts.
  ASSERT_OK(SET_FLAG(TEST_master_universe_uuid, Uuid::Generate().ToString()));
  for (int i = 0; i < 3; i++) {
    ASSERT_OK(mini_cluster_->mini_tablet_server(i)->Restart());
  }
  ASSERT_OK(mini_cluster_->WaitForTabletServerCount(0, true /* live_only */));
}


TEST_F(MasterHeartbeatITest, IgnorePeerNotInConfig) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_load_balancing) = false;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_before_remote_bootstrap) = true;
  // Don't wait too long for PRE-OBSERVER -> OBSERVER config change to succeed, since it will fail
  // anyways in this test. This makes the TearDown complete in a reasonable amount of time.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_committed_config_change_role_timeout_sec) = 1 * kTimeMultiplier;

  const auto timeout = 10s;

  ASSERT_OK(mini_cluster_->AddTabletServer());
  ASSERT_OK(mini_cluster_->WaitForTabletServerCount(4));

  auto& catalog_mgr = ASSERT_RESULT(mini_cluster_->GetLeaderMiniMaster())->catalog_manager();
  auto table_info = catalog_mgr.GetTableInfo(table_->id());
  auto tablet = ASSERT_RESULT(table_info->GetTablets())[0];

  master::MasterClusterProxy master_proxy(
      proxy_cache_.get(), mini_cluster_->mini_master()->bound_rpc_addr());
  auto ts_map = ASSERT_RESULT(itest::CreateTabletServerMap(master_proxy, proxy_cache_.get()));

  auto new_ts_uuid = mini_cluster_->mini_tablet_server(3)->server()->permanent_uuid();
  auto* new_ts = ts_map[new_ts_uuid].get();
  itest::TServerDetails* leader_ts;
  ASSERT_OK(itest::FindTabletLeader(ts_map, tablet->id(), timeout, &leader_ts));

  // Add the tablet to the new tserver to start the RBS (it will get stuck before starting).
  ASSERT_OK(itest::AddServer(
      leader_ts, tablet->id(), new_ts, consensus::PeerMemberType::PRE_OBSERVER, std::nullopt,
      timeout));
  ASSERT_OK(itest::WaitForTabletConfigChange(tablet, new_ts_uuid, consensus::ADD_SERVER));

  // Remove the tablet from the new tserver and let the remote bootstrap proceed.
  ASSERT_OK(itest::RemoveServer(leader_ts, tablet->id(), new_ts, std::nullopt, timeout));
  ASSERT_OK(itest::WaitForTabletConfigChange(tablet, new_ts_uuid, consensus::REMOVE_SERVER));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_before_remote_bootstrap) = false;

  ASSERT_OK(WaitFor(
      [&]() {
        auto replica_locations = tablet->GetReplicaLocations();
        int leaders = 0, followers = 0;
        LOG(INFO) << Format(
            "Replica locations after new tserver heartbeat: $0", *replica_locations);
        if (replica_locations->size() != 3) {
          return false;
        }
        for (auto& p : *replica_locations) {
          if (p.first == new_ts_uuid || p.second.state != tablet::RaftGroupStatePB::RUNNING ||
              p.second.member_type != consensus::VOTER) {
            return false;
          }
          if (p.second.role == LEADER) {
            ++leaders;
          } else if (p.second.role == FOLLOWER) {
            ++followers;
          }
        }
        if (leaders != 1 || followers != 2) {
          return false;
        }
        return true;
      },
      FLAGS_heartbeat_interval_ms * 5ms, "Wait for proper replica locations."));
}

// This test verifies the master doesn't corrupt its tablet metadata when receiving out-of-order
// heartbeats from a tserver. When a tserver is RBS'ing a tablet replica it doesn't send the
// consensus metadata for the tablet in its reports, so the master cannot rely on the consensus
// metadata to disregard stale reports.
TEST_F(MasterHeartbeatITest, IgnoreEarlierHeartbeatFromSameTSProcess) {
  // Disable load balancer so the tserver we add doesn't get any tablet replicas.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_load_balancing) = false;
  CreateTable();
  ASSERT_OK(mini_cluster_->AddTabletServer());
  ASSERT_OK(mini_cluster_->WaitForTabletServerCount(4));
  // Now stop all tservers so real heartbeats don't interfere with our fake ones.
  ShutdownAllTServers(mini_cluster_.get());
  auto table = table_name();
  auto& catalog_mgr = ASSERT_RESULT(mini_cluster_->GetLeaderMiniMaster())->catalog_manager();
  auto table_info = catalog_mgr.GetTableInfoFromNamespaceNameAndTableName(
      table.namespace_type(), table.namespace_name(), table.table_name());
  auto tablet = ASSERT_RESULT(table_info->GetTablets())[0];
  std::set<std::string> tservers_hosting_tablet;
  for (const auto& [ts, replica] : *tablet->GetReplicaLocations()) {
    tservers_hosting_tablet.insert(ts);
  }
  master::TSDescriptorVector ts_descs = catalog_mgr.GetAllLiveNotBlacklistedTServers();
  auto extra_ts_id_it = std::find_if(
      ts_descs.cbegin(), ts_descs.cend(),
      [&tservers_hosting_tablet](const master::TSDescriptorPtr& ts) {
        return !tservers_hosting_tablet.contains(ts->permanent_uuid());
      });
  ASSERT_TRUE(extra_ts_id_it != ts_descs.cend());
  auto ts = *extra_ts_id_it;
  // Send fake heartbeats to show this tserver bootstrapping the tablet and becoming leader, but out
  // of order.
  master::MasterHeartbeatProxy master_proxy(
      proxy_cache_.get(), mini_cluster_->mini_master()->bound_rpc_addr());
  auto cluster_config = ASSERT_RESULT(catalog_mgr.GetClusterConfig());
  master::TSHeartbeatRequestPB req;
  *req.mutable_common() = MakeTSToMasterCommonPB(*ts, ts->latest_seqno());
  req.set_universe_uuid(cluster_config.universe_uuid());
  const auto original_latest_report_seqno = ts->latest_report_seqno();
  *req.mutable_tablet_report() = MakeTabletReportPBWithNewLeader(
      ts.get(), tablet.get(), true, original_latest_report_seqno + 2);
  req.set_num_live_tablets(1);
  master::TSHeartbeatResponsePB resp;
  auto rpc = rpc::RpcController();
  auto status = master_proxy.TSHeartbeat(req, &resp, &rpc);
  ASSERT_OK(status);
  ASSERT_FALSE(resp.has_error());
  // now let's sanity check the new ts is considered the leader by the master.
  auto replica_locations = tablet->GetReplicaLocations();
  auto ts_replica_it = std::find_if(
      replica_locations->cbegin(), replica_locations->cend(),
      [ts](const std::pair<TabletServerId, master::TabletReplica>& entry) {
        return entry.first == ts->permanent_uuid();
      });
  ASSERT_NE(ts_replica_it, replica_locations->cend());
  ASSERT_EQ(ts_replica_it->second.role, PeerRole::LEADER);
  ASSERT_EQ(ts->num_live_replicas(), 1);

  {
    // Now we send another heartbeat, but in this one the new TS was bootstrapping the tablet.
    master::TSHeartbeatRequestPB second_req;
    second_req.set_universe_uuid(cluster_config.universe_uuid());
    *second_req.mutable_common() = req.common();
    second_req.set_num_live_tablets(0);
    auto* bootstrapping_report = second_req.mutable_tablet_report();
    bootstrapping_report->set_is_incremental(true);
    bootstrapping_report->set_sequence_number(original_latest_report_seqno + 1);
    auto* rbs_tablet = bootstrapping_report->add_updated_tablets();
    rbs_tablet->set_tablet_id(tablet->id());
    rbs_tablet->set_state(tablet::RaftGroupStatePB::BOOTSTRAPPING);
    rbs_tablet->set_tablet_data_state(tablet::TabletDataState::TABLET_DATA_COPYING);
    master::TSHeartbeatResponsePB resp;
    auto rpc = rpc::RpcController();
    auto status = master_proxy.TSHeartbeat(second_req, &resp, &rpc);
    ASSERT_NOK(status);
    ASSERT_STR_CONTAINS(status.message().ToBuffer(), "Stale tablet report");
    // Verify the new TS is still considered tablet leader by the master.
    auto replica_locations = tablet->GetReplicaLocations();
    auto ts_replica_it = std::find_if(
        replica_locations->cbegin(), replica_locations->cend(),
        [ts](const std::pair<TabletServerId, master::TabletReplica>& entry) {
          return entry.first == ts->permanent_uuid();
        });
    ASSERT_NE(ts_replica_it, replica_locations->cend());
    ASSERT_EQ(ts_replica_it->second.role, PeerRole::LEADER);
    // Sanity check we didn't overwrite the TSDescriptor state with the data from the stale
    // heartbeat.
    ASSERT_EQ(ts->num_live_replicas(), 1);
  }
}

// A report with a Raft config change rebuilds every replica of the tablet from the sender's report.
// should_disable_lb_move must still only change for the sender's replica.
TEST_F(MasterHeartbeatITest, ConfigChangePreservesOtherReplicasShouldDisableLbMove) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_load_balancing) = false;
  CreateTable();
  ASSERT_OK(mini_cluster_->AddTabletServer());
  ASSERT_OK(mini_cluster_->WaitForTabletServerCount(4));
  // Stop all tservers so real heartbeats don't overwrite the replica map.
  ShutdownAllTServers(mini_cluster_.get());

  auto table = table_name();
  auto& catalog_mgr = ASSERT_RESULT(mini_cluster_->GetLeaderMiniMaster())->catalog_manager();
  auto table_info = catalog_mgr.GetTableInfoFromNamespaceNameAndTableName(
      table.namespace_type(), table.namespace_name(), table.table_name());
  auto tablet = ASSERT_RESULT(table_info->GetTablets())[0];

  // The existing replicas have finished post-split compaction.
  auto replicas = std::make_shared<master::TabletReplicaMap>(*tablet->GetReplicaLocations());
  for (auto& [ts_uuid, replica] : *replicas) {
    replica.should_disable_lb_move = false;
  }
  tablet->SetReplicaLocations(replicas);

  master::TSDescriptorVector ts_descs = catalog_mgr.GetAllLiveNotBlacklistedTServers();
  auto extra_ts_it = std::find_if(
      ts_descs.cbegin(), ts_descs.cend(), [&replicas](const master::TSDescriptorPtr& ts) {
        return !replicas->contains(ts->permanent_uuid());
      });
  ASSERT_TRUE(extra_ts_it != ts_descs.cend());
  auto ts = *extra_ts_it;

  // The extra tserver reports a config change that adds it as leader, with compaction pending.
  master::MasterHeartbeatProxy master_proxy(
      proxy_cache_.get(), mini_cluster_->mini_master()->bound_rpc_addr());
  auto cluster_config = ASSERT_RESULT(catalog_mgr.GetClusterConfig());
  master::TSHeartbeatRequestPB req;
  *req.mutable_common() = MakeTSToMasterCommonPB(*ts, ts->latest_seqno());
  req.set_universe_uuid(cluster_config.universe_uuid());
  *req.mutable_tablet_report() = MakeTabletReportPBWithNewLeader(
      ts.get(), tablet.get(), true, ts->latest_report_seqno() + 1);
  req.mutable_tablet_report()->mutable_updated_tablets(0)->set_should_disable_lb_move(true);
  req.set_num_live_tablets(1);
  master::TSHeartbeatResponsePB resp;
  rpc::RpcController controller;
  ASSERT_OK(master_proxy.TSHeartbeat(req, &resp, &controller));
  ASSERT_FALSE(resp.has_error());

  auto replica_locations = tablet->GetReplicaLocations();
  ASSERT_TRUE(replica_locations->contains(ts->permanent_uuid()));
  for (const auto& [ts_uuid, replica] : *replica_locations) {
    if (ts_uuid == ts->permanent_uuid()) {
      ASSERT_TRUE(replica.should_disable_lb_move);
    } else {
      ASSERT_FALSE(replica.should_disable_lb_move) << "Overwritten for replica on " << ts_uuid;
    }
  }
}

TEST_F(MasterHeartbeatITest, BlacklistCompletionWaitsForTabletReports) {
  ASSERT_FALSE(FLAGS_wait_for_full_tablet_reports_on_blacklist_completion);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_persist_tserver_registry) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_load_balancing) = false;
  CreateTable();
  auto* mini_master = ASSERT_RESULT(mini_cluster_->GetLeaderMiniMaster());
  auto& catalog_mgr = mini_master->catalog_manager_impl();
  const auto table = table_name();
  auto table_info = catalog_mgr.GetTableInfoFromNamespaceNameAndTableName(
      table.namespace_type(), table.namespace_name(), table.table_name());
  auto tablet = ASSERT_RESULT(table_info->GetTablets())[0];
  ASSERT_OK(WaitFor([&] {
    return tablet->GetReplicaLocations()->size() == 3 && catalog_mgr.AreTabletReportsComplete();
  }, 30s * kTimeMultiplier, "Full tablet reports received"));
  const auto hosting_uuid = tablet->GetReplicaLocations()->begin()->first;
  auto hosting_desc = ASSERT_RESULT(mini_master->ts_manager().LookupTSByUUID(hosting_uuid));
  master::MasterClusterClient cluster_client(master::MasterClusterProxy(
      proxy_cache_.get(), mini_master->bound_rpc_addr()));
  ASSERT_OK(cluster_client.BlacklistHost(
      HostPortPB(hosting_desc->GetRegistration().private_rpc_addresses(0))));
  ASSERT_OK(WaitFor([&] {
    const auto descs = mini_master->ts_manager().GetAllDescriptors();
    return std::all_of(descs.begin(), descs.end(), [](const auto& desc) {
      return desc->LockForRead()->pb.persisted();
    });
  }, 30s * kTimeMultiplier, "Tserver registry persisted"));

  // Consume the election grace period during catalog load, before tservers can send reports.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_tserver_disable_heartbeat) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_blacklist_progress_initial_delay_secs) = 1;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_delay_sys_catalog_reload_secs) = 3;
  ShutdownAllMasters(mini_cluster_.get());
  ASSERT_OK(StartAllMasters(mini_cluster_.get()));
  mini_master = ASSERT_RESULT(mini_cluster_->GetLeaderMiniMaster());
  ASSERT_OK(mini_master->master()->WaitUntilCatalogManagerIsLeaderAndReadyForTests());
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_delay_sys_catalog_reload_secs) = 0;
  auto& reloaded_catalog = mini_master->catalog_manager_impl();
  ASSERT_EQ(mini_master->ts_manager().GetAllDescriptors().size(), 3);
  ASSERT_FALSE(reloaded_catalog.AreTabletReportsComplete());
  ASSERT_GT(reloaded_catalog.TimeSinceElectedLeader(),
            MonoDelta::FromSeconds(FLAGS_blacklist_progress_initial_delay_secs));

  auto completion = [&]() -> Result<double> {
    master::MasterClusterProxy proxy(proxy_cache_.get(), mini_master->bound_rpc_addr());
    master::GetLoadMovePercentRequestPB req;
    master::GetLoadMovePercentResponsePB resp;
    rpc::RpcController rpc;
    rpc.set_timeout(30s * kTimeMultiplier);
    RETURN_NOT_OK(proxy.GetLoadMoveCompletion(req, &resp, &rpc));
    if (resp.has_error()) {
      return StatusFromPB(resp.error().status());
    }
    return resp.percent();
  };
  ASSERT_EQ(ASSERT_RESULT(completion()), 100);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_wait_for_full_tablet_reports_on_blacklist_completion) = true;
  ASSERT_EQ(ASSERT_RESULT(completion()), 0);
  // The runtime escape hatch must also work while a live tserver has not reported.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_wait_for_full_tablet_reports_on_blacklist_completion) = false;
  ASSERT_EQ(ASSERT_RESULT(completion()), 100);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_wait_for_full_tablet_reports_on_blacklist_completion) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_tserver_disable_heartbeat) = false;
  ASSERT_OK(WaitFor([&] { return reloaded_catalog.AreTabletReportsComplete(); },
                    60s * kTimeMultiplier, "Full tablet reports after failover"));
  auto reloaded_tablet =
      ASSERT_RESULT(reloaded_catalog.GetTableInfo(table_info->id())->GetTablets())[0];
  ASSERT_TRUE(reloaded_tablet->GetReplicaLocations()->contains(hosting_uuid));
  ASSERT_LT(ASSERT_RESULT(completion()), 100);

  // Re-registration clears this bit, but does not discard the reconstructed replica maps.
  hosting_desc = ASSERT_RESULT(mini_master->ts_manager().LookupTSByUUID(hosting_uuid));
  hosting_desc->set_has_tablet_report(false);
  ASSERT_TRUE(reloaded_catalog.AreTabletReportsComplete());
}

// The heartbeat response names blacklisted tservers that, as far as the master's replica maps know,
// host no replica of any live tablet, so other tservers can mark their cached replicas failed
// before the node is taken down. The hint must follow the master's current view (blacklist and
// replica-map membership, not the tserver's own last reported tablet count), persist while the
// tserver is unresponsive, and stop once the tserver is removed from the registry.
TEST_F(MasterHeartbeatITest, BlacklistedTServersWithNoTabletsHint) {
  // Disable load balancer so the tserver we add doesn't get any tablet replicas.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_load_balancing) = false;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tserver_unresponsive_timeout_ms) = 2000;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_xcluster_guarded_lease_duration_ms) = 2000;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_send_blacklisted_tservers_on_heartbeat) = true;
  // The master was just elected; do not sit out the post-failover grace period, and recompute the
  // drained set on every background tick so the hint tracks the replica maps closely.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_blacklist_progress_initial_delay_secs) = 0;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_drained_blacklisted_tservers_refresh_interval_ms) = 0;
  CreateTable();
  ASSERT_OK(mini_cluster_->AddTabletServer());
  ASSERT_OK(mini_cluster_->WaitForTabletServerCount(4));
  auto& catalog_mgr = ASSERT_RESULT(mini_cluster_->GetLeaderMiniMaster())->catalog_manager();
  auto table = table_name();
  auto table_info = catalog_mgr.GetTableInfoFromNamespaceNameAndTableName(
      table.namespace_type(), table.namespace_name(), table.table_name());
  auto tablet = ASSERT_RESULT(table_info->GetTablets())[0];
  std::set<std::string> tservers_hosting_tablet;
  for (const auto& [ts, replica] : *tablet->GetReplicaLocations()) {
    tservers_hosting_tablet.insert(ts);
  }
  master::TSDescriptorVector ts_descs = catalog_mgr.GetAllLiveNotBlacklistedTServers();
  ASSERT_EQ(ts_descs.size(), 4);
  // hosting_ts stays "alive" through fake heartbeats and reports the config changes below; dead_ts
  // hosts replicas, stops heartbeating, and is later evicted from its tablets without ever
  // reporting a lower tablet count; drained_ts hosts nothing.
  master::TSDescriptorPtr drained_ts;
  master::TSDescriptorPtr hosting_ts;
  master::TSDescriptorPtr dead_ts;
  for (const auto& ts : ts_descs) {
    if (!tservers_hosting_tablet.contains(ts->permanent_uuid())) {
      drained_ts = ts;
    } else if (!hosting_ts) {
      hosting_ts = ts;
    } else if (!dead_ts) {
      dead_ts = ts;
    }
  }
  ASSERT_NE(drained_ts, nullptr);
  ASSERT_NE(hosting_ts, nullptr);
  ASSERT_NE(dead_ts, nullptr);
  ASSERT_GT(dead_ts->num_live_replicas(), 0);

  // Also register a descriptor from a Raft config that never heartbeats. It is a member of the
  // tablet's config, so it hosts a replica as far as the master knows.
  const std::string kRaftOnlyUUID = "raft_only_uuid";
  const auto kRaftOnlyAddr = MakeHostPortPB("localhost", 1000);
  {
    master::TSInformationPB ts_info;
    *ts_info.mutable_registration()->mutable_common()->add_private_rpc_addresses() = kRaftOnlyAddr;
    *ts_info.mutable_registration()->mutable_common()->add_broadcast_addresses() = kRaftOnlyAddr;
    *ts_info.mutable_registration()->mutable_common()->mutable_cloud_info() =
        MakeCloudInfoPB("clouda", "regiona", "zonea");
    master::TSHeartbeatRequestPB req;
    *req.mutable_common() = MakeTSToMasterCommonPB(*hosting_ts, hosting_ts->latest_seqno());
    req.set_universe_uuid(ASSERT_RESULT(catalog_mgr.GetClusterConfig()).universe_uuid());
    *req.mutable_tablet_report() = MakeTabletReportPBWithNewPeer(
        kRaftOnlyUUID, ts_info, tablet.get(), /* incremental */ true,
        hosting_ts->latest_report_seqno() + 1, /* as_config_change */ true);
    master::TSHeartbeatResponsePB resp;
    rpc::RpcController rpc;
    master::MasterHeartbeatProxy master_proxy(
        proxy_cache_.get(), mini_cluster_->mini_master()->bound_rpc_addr());
    ASSERT_OK(master_proxy.TSHeartbeat(req, &resp, &rpc));
    ASSERT_FALSE(resp.has_error());
    auto raft_only_desc = ASSERT_RESULT(
        mini_cluster_->mini_master()->master()->ts_manager()->LookupTSByUUID(kRaftOnlyUUID));
    ASSERT_FALSE(raft_only_desc->LastHeartbeatTime());
    ASSERT_TRUE(tablet->GetReplicaLocations()->contains(kRaftOnlyUUID));
  }

  // Now stop all tservers so real heartbeats don't interfere with our fake ones.
  ShutdownAllTServers(mini_cluster_.get());

  master::MasterHeartbeatProxy master_proxy(
      proxy_cache_.get(), mini_cluster_->mini_master()->bound_rpc_addr());
  const auto universe_uuid = ASSERT_RESULT(catalog_mgr.GetClusterConfig()).universe_uuid();
  // Heartbeat on behalf of the hosting tserver, optionally carrying a tablet report, and return
  // the hint from the response.
  auto heartbeat = [&](std::optional<master::TabletReportPB> report = std::nullopt)
      -> Result<std::set<std::string>> {
    master::TSHeartbeatRequestPB req;
    *req.mutable_common() = MakeTSToMasterCommonPB(*hosting_ts, hosting_ts->latest_seqno());
    req.set_universe_uuid(universe_uuid);
    req.set_num_live_tablets(1);
    if (report) {
      *req.mutable_tablet_report() = std::move(*report);
    }
    master::TSHeartbeatResponsePB resp;
    rpc::RpcController rpc;
    RETURN_NOT_OK(master_proxy.TSHeartbeat(req, &resp, &rpc));
    SCHECK(!resp.has_error(), IllegalState, "Heartbeat failed: $0", resp.error().DebugString());
    return std::set<std::string>(
        resp.blacklisted_tservers_with_no_tablets().begin(),
        resp.blacklisted_tservers_with_no_tablets().end());
  };
  // The hint lags the replica maps by one background-task tick.
  auto wait_for_hint = [&](const std::set<std::string>& expected) -> Status {
    return LoggedWaitFor([&]() -> Result<bool> {
      return VERIFY_RESULT(heartbeat()) == expected;
    }, 10s * kTimeMultiplier, Format("Hint becomes $0", expected));
  };
  // Evicts uuid from every tablet whose replica map lists it, as the load balancer does once it
  // has placed replacements elsewhere.
  auto evict_from_all_tablets = [&](const std::string& uuid) -> Status {
    for (const auto& table : catalog_mgr.GetTables(master::GetTablesMode::kAll)) {
      for (const auto& tablet_info : VERIFY_RESULT(table->GetTablets())) {
        if (!tablet_info->GetReplicaLocations()->contains(uuid)) {
          continue;
        }
        RETURN_NOT_OK(heartbeat(MakeTabletReportPBWithoutPeer(
            uuid, hosting_ts->permanent_uuid(), tablet_info.get(), /* incremental */ true,
            hosting_ts->latest_report_seqno() + 1)));
        SCHECK(!tablet_info->GetReplicaLocations()->contains(uuid), IllegalState,
               "$0 still listed for tablet $1", uuid, tablet_info->id());
      }
    }
    return Status::OK();
  };

  // Nothing is blacklisted yet.
  ASSERT_TRUE(ASSERT_RESULT(heartbeat()).empty());

  master::MasterClusterClient cluster_client(master::MasterClusterProxy(
      proxy_cache_.get(), mini_cluster_->mini_master()->bound_rpc_addr()));
  ASSERT_OK(cluster_client.BlacklistHost(
      HostPortPB(drained_ts->GetRegistration().private_rpc_addresses(0))));
  ASSERT_OK(cluster_client.BlacklistHost(HostPortPB(kRaftOnlyAddr)));

  // Blacklisted with no replicas: named. The Raft-only descriptor is blacklisted too but is a
  // member of the tablet's config, so it is not.
  const std::set<std::string> drained_only{drained_ts->permanent_uuid()};
  ASSERT_OK(wait_for_hint(drained_only));
  // Sent again on the next heartbeat, not just once.
  ASSERT_EQ(ASSERT_RESULT(heartbeat()), drained_only);

  // Hosting a replica again (e.g. taken off the blacklist and re-added, then blacklisted again):
  // not named until the replica maps drop it again.
  ASSERT_OK(heartbeat(MakeTabletReportPBWithNewPeer(
      drained_ts->permanent_uuid(), drained_ts->GetTSInformationPB(), tablet.get(),
      /* incremental */ true, hosting_ts->latest_report_seqno() + 1,
      /* as_config_change */ true)));
  ASSERT_TRUE(tablet->GetReplicaLocations()->contains(drained_ts->permanent_uuid()));
  ASSERT_OK(wait_for_hint({}));
  ASSERT_OK(evict_from_all_tablets(drained_ts->permanent_uuid()));
  ASSERT_OK(wait_for_hint(drained_only));

  // The flag turns it off: the hint stops at once, and the background task drops the cached set
  // instead of refreshing it. Turning it back on recomputes the set.
  auto& catalog_mgr_impl = mini_cluster_->mini_master()->catalog_manager_impl();
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_send_blacklisted_tservers_on_heartbeat) = false;
  ASSERT_TRUE(ASSERT_RESULT(heartbeat()).empty());
  ASSERT_OK(WaitFor(
      [&catalog_mgr_impl] { return catalog_mgr_impl.GetDrainedBlacklistedTServers().empty(); },
      10s * kTimeMultiplier, "Cached drained set dropped while the hint is disabled"));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_send_blacklisted_tservers_on_heartbeat) = true;
  ASSERT_OK(wait_for_hint(drained_only));

  // Still named after the drained tserver stops heartbeating and becomes unresponsive: this is the
  // window in which its address may already black-hole traffic.
  ASSERT_OK(WaitFor(
      [&] { return !drained_ts->IsLive() && !drained_ts->MaybeHasXClusterGuardedLease(); },
      30s * kTimeMultiplier, "Drained tserver is unresponsive with no guarded lease"));
  ASSERT_EQ(ASSERT_RESULT(heartbeat()), drained_only);

  // A tserver that dies mid-drain never reports a lower tablet count. It is named once the
  // replica maps no longer list it, which is what the load balancer achieves by moving its
  // replicas elsewhere.
  ASSERT_OK(WaitFor([&] { return !dead_ts->IsLive(); }, 30s * kTimeMultiplier,
                    "Dead tserver is unresponsive"));
  ASSERT_GT(dead_ts->num_live_replicas(), 0);
  ASSERT_OK(cluster_client.BlacklistHost(
      HostPortPB(dead_ts->GetRegistration().private_rpc_addresses(0))));
  SleepFor(MonoDelta::FromMilliseconds(2 * FLAGS_catalog_manager_bg_task_wait_ms));
  ASSERT_EQ(ASSERT_RESULT(heartbeat()), drained_only);
  ASSERT_OK(evict_from_all_tablets(dead_ts->permanent_uuid()));
  ASSERT_OK(wait_for_hint({drained_ts->permanent_uuid(), dead_ts->permanent_uuid()}));

  // Removal takes a tserver out of the registry, and out of the hint.
  ASSERT_OK(cluster_client.RemoveTabletServer(std::string(drained_ts->permanent_uuid())));
  ASSERT_OK(wait_for_hint({dead_ts->permanent_uuid()}));
}

// After an election the tablet replica maps are empty until tservers send full reports, and the
// grace period meant to cover that starts at election, before the sys catalog is loaded. If the
// load outlasts the grace period, the first background tick would see empty maps and name every
// blacklisted tserver, including ones that still host replicas, and get_load_move_completion would
// report 100%. Both must instead wait until every live tserver has completed a full report.
TEST_F(MasterHeartbeatITest, BlacklistedTServersWithNoTabletsHintWaitsForTabletReports) {
  // The hint must be on, or the drained set is empty for the wrong reason.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_send_blacklisted_tservers_on_heartbeat) = true;
  // Descriptors must survive the master restart; otherwise there is nothing to misjudge.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_persist_tserver_registry) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_load_balancing) = false;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_drained_blacklisted_tservers_refresh_interval_ms) = 0;
  CreateTable();
  auto* mini_master = ASSERT_RESULT(mini_cluster_->GetLeaderMiniMaster());
  auto& catalog_mgr = mini_master->catalog_manager();
  auto table = table_name();
  auto table_info = catalog_mgr.GetTableInfoFromNamespaceNameAndTableName(
      table.namespace_type(), table.namespace_name(), table.table_name());
  auto tablet = ASSERT_RESULT(table_info->GetTablets())[0];
  ASSERT_OK(WaitFor(
      [&tablet]() -> Result<bool> { return tablet->GetReplicaLocations()->size() == 3; },
      30s * kTimeMultiplier, "Tablet replicas reported"));
  const auto hosting_uuid = tablet->GetReplicaLocations()->begin()->first;
  auto hosting_desc = ASSERT_RESULT(mini_master->ts_manager().LookupTSByUUID(hosting_uuid));

  master::MasterClusterClient cluster_client(master::MasterClusterProxy(
      proxy_cache_.get(), mini_master->bound_rpc_addr()));
  ASSERT_OK(cluster_client.BlacklistHost(
      HostPortPB(hosting_desc->GetRegistration().private_rpc_addresses(0))));
  // Wait for the registry to be persisted. Use the persisted bit as a proxy.
  ASSERT_OK(WaitFor(
      [mini_master]() -> Result<bool> {
        auto descs = mini_master->ts_manager().GetAllDescriptors();
        return std::all_of(descs.begin(), descs.end(), [](const auto& desc) {
          return desc->LockForRead()->pb.persisted();
        });
      },
      30s * kTimeMultiplier, "Not all tservers persisted yet."));

  // Restart the master with a sys catalog load that outlasts the grace period, while no tserver
  // can report: the loaded registry says every tserver is live, and every replica map is empty.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_tserver_disable_heartbeat) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_blacklist_progress_initial_delay_secs) = 1;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_delay_sys_catalog_reload_secs) = 3;
  ShutdownAllMasters(mini_cluster_.get());
  ASSERT_OK(StartAllMasters(mini_cluster_.get()));
  mini_master = ASSERT_RESULT(mini_cluster_->GetLeaderMiniMaster());
  ASSERT_OK(mini_master->master()->WaitUntilCatalogManagerIsLeaderAndReadyForTests());
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_delay_sys_catalog_reload_secs) = 0;
  auto& new_catalog_mgr = mini_master->catalog_manager_impl();
  ASSERT_EQ(mini_master->ts_manager().GetAllDescriptors().size(), 3);
  ASSERT_GT(
      new_catalog_mgr.TimeSinceElectedLeader(),
      MonoDelta::FromSeconds(FLAGS_blacklist_progress_initial_delay_secs));
  // Give the background task a few ticks on the empty maps.
  SleepFor(MonoDelta::FromMilliseconds(3 * FLAGS_catalog_manager_bg_task_wait_ms));
  ASSERT_FALSE(new_catalog_mgr.ReplicaMapsTrusted());
  ASSERT_TRUE(new_catalog_mgr.GetDrainedBlacklistedTServers().empty());
  {
    master::MasterClusterProxy proxy(proxy_cache_.get(), mini_master->bound_rpc_addr());
    master::GetLoadMovePercentRequestPB req;
    master::GetLoadMovePercentResponsePB resp;
    rpc::RpcController rpc;
    rpc.set_timeout(30s * kTimeMultiplier);
    ASSERT_OK(proxy.GetLoadMoveCompletion(req, &resp, &rpc));
    ASSERT_FALSE(resp.has_error()) << resp.error().DebugString();
    ASSERT_EQ(resp.percent(), 0);
  }

  // Once the tservers report again, the maps are trusted and show that the blacklisted tserver
  // still hosts a replica, so it is still not named.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_tserver_disable_heartbeat) = false;
  ASSERT_OK(WaitFor(
      [&new_catalog_mgr] { return new_catalog_mgr.ReplicaMapsTrusted(); },
      60s * kTimeMultiplier, "Replica maps trusted after all tservers reported"));
  auto reloaded_tablet = ASSERT_RESULT(
      new_catalog_mgr.GetTableInfo(table_info->id())->GetTablets())[0];
  ASSERT_TRUE(reloaded_tablet->GetReplicaLocations()->contains(hosting_uuid));
  SleepFor(MonoDelta::FromMilliseconds(3 * FLAGS_catalog_manager_bg_task_wait_ms));
  ASSERT_TRUE(new_catalog_mgr.GetDrainedBlacklistedTServers().empty());
}

// A tserver blacklisted after it already hosts nothing, e.g. one that died and was evicted from
// its tablets before the operator got to it, has no initial load, so the move is complete at once.
// Completion is the operator's cue to remove the tserver, which also takes it out of the hint, so
// the hint must have been derived and delivered before completion is reported.
TEST_F(MasterHeartbeatITest, LoadMoveCompletionWithNoInitialLoadWaitsForHint) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_load_balancing) = false;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_send_blacklisted_tservers_on_heartbeat) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_blacklist_progress_initial_delay_secs) = 0;
  // The scan that names the tserver runs on the next background tick, so a completion request
  // sent right after blacklisting precedes it.
  CreateTable();
  ASSERT_OK(mini_cluster_->AddTabletServer());
  ASSERT_OK(mini_cluster_->WaitForTabletServerCount(4));
  auto* mini_master = ASSERT_RESULT(mini_cluster_->GetLeaderMiniMaster());
  auto& catalog_mgr = mini_master->catalog_manager_impl();
  auto table = table_name();
  auto table_info = catalog_mgr.GetTableInfoFromNamespaceNameAndTableName(
      table.namespace_type(), table.namespace_name(), table.table_name());
  auto tablet = ASSERT_RESULT(table_info->GetTablets())[0];
  master::TSDescriptorPtr drained_ts;
  for (const auto& ts : mini_master->catalog_manager().GetAllLiveNotBlacklistedTServers()) {
    if (!tablet->GetReplicaLocations()->contains(ts->permanent_uuid())) {
      drained_ts = ts;
    }
  }
  ASSERT_NE(drained_ts, nullptr);
  ASSERT_OK(WaitFor(
      [&catalog_mgr] { return catalog_mgr.ReplicaMapsTrusted(); }, 30s * kTimeMultiplier,
      "Replica maps trusted"));

  master::MasterClusterClient cluster_client(master::MasterClusterProxy(
      proxy_cache_.get(), mini_master->bound_rpc_addr()));
  ASSERT_OK(cluster_client.BlacklistHost(
      HostPortPB(drained_ts->GetRegistration().private_rpc_addresses(0))));
  master::MasterClusterProxy proxy(proxy_cache_.get(), mini_master->bound_rpc_addr());
  master::GetLoadMovePercentRequestPB req;
  master::GetLoadMovePercentResponsePB resp;
  rpc::RpcController rpc;
  rpc.set_timeout(30s * kTimeMultiplier);
  ASSERT_OK(proxy.GetLoadMoveCompletion(req, &resp, &rpc));
  ASSERT_FALSE(resp.has_error()) << resp.error().DebugString();
  ASSERT_EQ(resp.percent(), 100);
  ASSERT_EQ(
      catalog_mgr.GetDrainedBlacklistedTServers(),
      std::vector<std::string>{drained_ts->permanent_uuid()});
}

// Verifies the timed-lock heartbeat path (ProcessTabletReportBatch, #10304). When the master cannot
// acquire a tablet's write lock within the heartbeat's deadline, it returns TryAgain without
// applying the report. The test verifies that the tserver retries this heartbeat and it is
// eventually applied.
TEST_F(MasterHeartbeatITest, TimedLockTimeoutRetriesAndConverges) {
  // TSAN does not support TryLock as we don't use a timed_mutex there.
  YB_SKIP_TEST_IN_TSAN();
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_load_balancing) = false;
  CreateTable();

  // Set FLAGS_heartbeat_safe_deadline_ratio higher
  // so that lock acquisition times out sooner.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_heartbeat_rpc_timeout_ms) =
      static_cast<int32_t>(MonoDelta::FromSeconds(3 * kTimeMultiplier).ToMilliseconds());
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_heartbeat_safe_deadline_ratio) = 0.8;
  // A lock timeout routes through the normal (paced) retry, so poll frequently to keep the test
  // brisk.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_heartbeat_interval_ms) = 100;

  const auto kTimeout = MonoDelta::FromSeconds(60 * kTimeMultiplier);
  auto table = table_name();
  auto* mini_master = ASSERT_RESULT(mini_cluster_->GetLeaderMiniMaster());
  auto& catalog_mgr = mini_master->catalog_manager();
  auto table_info = catalog_mgr.GetTableInfoFromNamespaceNameAndTableName(
      table.namespace_type(), table.namespace_name(), table.table_name());
  auto tablet = ASSERT_RESULT(table_info->GetTablets())[0];

  // Find the current tablet leader and pick a follower to promote, so the leader change is
  // deterministic.
  auto ts_map = ASSERT_RESULT(itest::CreateTabletServerMap(mini_cluster_.get()));
  itest::TServerDetails* old_leader = nullptr;
  ASSERT_OK(itest::FindTabletLeader(ts_map, tablet->id(), kTimeout, &old_leader));
  itest::TServerDetails* new_leader = nullptr;
  for (const auto& [uuid, ts] : ts_map) {
    if (uuid != old_leader->uuid()) {
      new_leader = ts.get();
      break;
    }
  }
  ASSERT_TRUE(new_leader != nullptr);

  // Wait for all replicas to catch up so the graceful stepdown to new_leader below is accepted
  // (a just-created follower may not yet be caught up enough to take over leadership).
  std::vector<itest::TServerDetails*> replicas;
  for (const auto& [uuid, ts] : ts_map) {
    replicas.push_back(ts.get());
  }
  ASSERT_OK(itest::WaitForAllPeersToCatchup(tablet->id(), replicas, kTimeout));

  // The master's view of the tablet leader, learned only via tablet reports (heartbeats).
  auto master_leader_uuid = [&tablet]() -> Result<std::string> {
    return VERIFY_RESULT(tablet->GetLeader())->permanent_uuid();
  };
  ASSERT_EQ(ASSERT_RESULT(master_leader_uuid()), old_leader->uuid());

  auto heartbeats = METRIC_handler_latency_yb_master_MasterHeartbeat_TSHeartbeat.Instantiate(
      mini_master->master()->metric_entity());

  {
    // Hold the tablet's write lock on the master (as a concurrent catalog operation would), so
    // heartbeats reporting the leader change cannot be applied.
    auto contending_lock = tablet->LockForWrite();

    // Trigger a leader change
    ASSERT_OK(itest::LeaderStepDown(old_leader, tablet->id(), new_leader, kTimeout));
    ASSERT_OK(itest::WaitUntilLeader(new_leader, tablet->id(), kTimeout));

    // The master keeps completing heartbeats (returning TimedOut) instead of blocking on the held
    // lock: its heartbeat handler count keeps climbing even though it cannot apply the report.
    const auto heartbeats_before = heartbeats->TotalCount();
    ASSERT_OK(WaitFor(
        [&]() { return heartbeats->TotalCount() >= heartbeats_before + 5; }, kTimeout,
        "Master keeps processing (and rejecting) heartbeats under lock contention"));
    // Because it cannot acquire the lock, the master has not applied the change.
    ASSERT_EQ(ASSERT_RESULT(master_leader_uuid()), old_leader->uuid());
  }

  // With the contention gone, the tserver's retried heartbeat is applied and the master converges
  // to the new leader.
  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        auto leader = tablet->GetLeader();
        return leader.ok() && (*leader)->permanent_uuid() == new_leader->uuid();
      },
      kTimeout, "Master observes the new tablet leader"));
}

// This test verifies the master resets the tracked report sequence number when re-registering a
// tablet server.
TEST_F(MasterHeartbeatITest, ProcessHeartbeatAfterTSRestart) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_load_balancing) = false;
  CreateTable();
  ASSERT_OK(mini_cluster_->AddTabletServer());
  ASSERT_OK(mini_cluster_->WaitForTabletServerCount(4));
  // Stop all tservers so real heartbeats don't interfere with our fake ones.
  ShutdownAllTServers(mini_cluster_.get());
  auto table = table_name();
  auto& catalog_mgr = ASSERT_RESULT(mini_cluster_->GetLeaderMiniMaster())->catalog_manager();
  auto table_info = catalog_mgr.GetTableInfoFromNamespaceNameAndTableName(
      table.namespace_type(), table.namespace_name(), table.table_name());
  auto tablet = ASSERT_RESULT(table_info->GetTablets())[0];
  std::set<std::string> tss_hosting_tablet;
  for (const auto& [ts, replica] : *tablet->GetReplicaLocations()) {
    tss_hosting_tablet.insert(ts);
  }
  master::TSDescriptorVector ts_descs = catalog_mgr.GetAllLiveNotBlacklistedTServers();
  auto extra_ts_it = std::find_if(
      ts_descs.cbegin(), ts_descs.cend(), [&tss_hosting_tablet](const master::TSDescriptorPtr& ts) {
        return !tss_hosting_tablet.contains(ts->permanent_uuid());
      });
  ASSERT_TRUE(extra_ts_it != ts_descs.cend());
  auto ts = *extra_ts_it;
  master::MasterHeartbeatProxy master_proxy(
      proxy_cache_.get(), mini_cluster_->mini_master()->bound_rpc_addr());
  auto cluster_config = ASSERT_RESULT(catalog_mgr.GetClusterConfig());
  master::TSHeartbeatRequestPB req;
  ASSERT_GT(ts->latest_report_seqno(), 0);
  // Use a later sequence number to simulate the tserver restarting.
  *req.mutable_common() = MakeTSToMasterCommonPB(*ts, ts->latest_seqno() + 10);
  req.set_universe_uuid(cluster_config.universe_uuid());
  *req.mutable_registration() = ts->GetTSRegistrationPB();
  *req.mutable_tablet_report() = MakeTabletReportPBWithNewLeader(
      ts.get(), tablet.get(), /* incremental */ false, /* report_seqno */ 0);
  master::TSHeartbeatResponsePB resp;
  auto rpc = rpc::RpcController();
  auto status = master_proxy.TSHeartbeat(req, &resp, &rpc);
  ASSERT_OK(status);
  ASSERT_FALSE(resp.has_error());
  // Sanity check the new ts is considered the leader by the master.
  auto replica_locations = tablet->GetReplicaLocations();
  auto ts_replica_it = std::find_if(
      replica_locations->cbegin(), replica_locations->cend(),
      [ts](const std::pair<TabletServerId, master::TabletReplica>& entry) {
        return entry.first == ts->permanent_uuid();
      });
  ASSERT_NE(ts_replica_it, replica_locations->cend());
  ASSERT_EQ(ts_replica_it->second.role, PeerRole::LEADER);
  ASSERT_EQ(ts->latest_report_seqno(), 0);
}

TEST_F(MasterHeartbeatITest, PopulateHeartbeatResponseWhenRegistrationRequired) {
  master::MasterBackupProxy backup_proxy(
      proxy_cache_.get(), mini_cluster_->mini_master()->bound_rpc_addr());
  ASSERT_OK(client_->CreateNamespaceIfNotExists("yugabyte", YQL_DATABASE_CQL));

  // Create a snapshot schedule. Heartbeat responses should always include information on
  // snapshot schedules so long as the call is successful and the response's error object is not
  // set.
  master::CreateSnapshotScheduleRequestPB req;
  master::CreateSnapshotScheduleResponsePB resp;
  rpc::RpcController rpc;
  auto* namespace_filter =
      req.mutable_options()->mutable_filter()->mutable_tables()->add_tables()->mutable_namespace_();
  *namespace_filter->mutable_name() = "yugabyte";
  namespace_filter->set_database_type(YQL_DATABASE_CQL);
  req.mutable_options()->set_interval_sec(60);
  req.mutable_options()->set_retention_duration_sec(5 * 60);
  ASSERT_OK(backup_proxy.CreateSnapshotSchedule(req, &resp, &rpc));
  ASSERT_FALSE(resp.has_error()) << resp.DebugString();

  // Fabricate a dummy heartbeat request from a new tserver. The master leader should ask us to
  // register.
  master::TSHeartbeatRequestPB hb_req;
  hb_req.mutable_common()->mutable_ts_instance()->set_permanent_uuid("fake-uuid");
  hb_req.mutable_common()->mutable_ts_instance()->set_instance_seqno(0);
  auto& catalog_mgr = ASSERT_RESULT(mini_cluster_->GetLeaderMiniMaster())->catalog_manager();
  hb_req.set_universe_uuid(ASSERT_RESULT(catalog_mgr.GetClusterConfig()).universe_uuid());
  master::TSHeartbeatResponsePB hb_resp;
  rpc.Reset();
  master::MasterHeartbeatProxy heartbeat_proxy(
      proxy_cache_.get(), mini_cluster_->mini_master()->bound_rpc_addr());
  // The heartbeat response should ask us to re-register but it should also include metadata that
  // piggy-backs on heartbeats such as the list of snapshot schedules.
  ASSERT_OK(heartbeat_proxy.TSHeartbeat(hb_req, &hb_resp, &rpc));
  ASSERT_FALSE(hb_resp.has_error()) << StatusFromPB(hb_resp.error().status());
  ASSERT_TRUE(hb_resp.needs_reregister());
  ASSERT_TRUE(hb_resp.needs_full_tablet_report());
  ASSERT_GT(hb_resp.snapshots_info().schedules_size(), 0);
  ASSERT_EQ(hb_resp.snapshots_info().schedules(0).id(), resp.snapshot_schedule_id());
  ASSERT_FALSE(hb_resp.has_xcluster_guarded_info());
  ASSERT_FALSE(hb_resp.has_xcluster_guarded_lease_duration_ms());
  ASSERT_FALSE(hb_resp.has_tablet_report_limit());
  ASSERT_FALSE(hb_resp.has_deprecated_oid_cache_invalidations_count());
  ASSERT_EQ(hb_resp.tservers_size(), 0);
}

class MasterHeartbeatITestOneTServer : public YBMiniClusterTestBase<MiniCluster> {
  void SetUp() override;
};

// This test verifies that re-registering a tserver (via UpdateRegistration) resets
// receiving_full_report_seq_no_ so that continuations of a new full tablet report are not
// incorrectly rejected. This is a regression test for #GH30169.
TEST_F(MasterHeartbeatITestOneTServer, FullReportContinutation) {
  // Shut down the tserver so it won't interfere with our fake heartbeats.
  verify_cluster_before_next_tear_down_ = false;
  ShutdownAllTServers(cluster_.get());
  auto& catalog_mgr = ASSERT_RESULT(cluster_->GetLeaderMiniMaster())->catalog_manager();
  auto cluster_config = ASSERT_RESULT(catalog_mgr.GetClusterConfig());
  master::TSDescriptorVector ts_descs = catalog_mgr.GetAllLiveNotBlacklistedTServers();
  ASSERT_EQ(ts_descs.size(), 1);
  auto ts = ts_descs[0];
  master::MasterHeartbeatProxy master_proxy(
      &cluster_->proxy_cache(), cluster_->mini_master()->bound_rpc_addr());
  // Step 1: Send the first chunk of a multi-chunk full report. This sets
  // receiving_full_report_seq_no_ on the TSDescriptor.
  constexpr int32_t kFirstFullReportSeqNo = 500;
  {
    master::TSHeartbeatRequestPB req;
    *req.mutable_common() = MakeTSToMasterCommonPB(*ts, ts->latest_seqno());
    req.set_universe_uuid(cluster_config.universe_uuid());
    auto* report = req.mutable_tablet_report();
    report->set_is_incremental(false);
    report->set_sequence_number(kFirstFullReportSeqNo);
    report->set_full_report_seq_no(kFirstFullReportSeqNo);
    // remaining_tablet_count > 0 indicates more chunks are coming.
    report->set_remaining_tablet_count(1);
    master::TSHeartbeatResponsePB resp;
    rpc::RpcController rpc;
    ASSERT_OK(master_proxy.TSHeartbeat(req, &resp, &rpc));
    ASSERT_FALSE(resp.has_error()) << resp.error().DebugString();
    // receiving_full_report_seq_no_ should now be set.
    ASSERT_EQ(ts->receiving_full_report_seq_no(), kFirstFullReportSeqNo);
  }

  // Step 2: Re-register the tserver (simulates the tserver restarting with a new instance seqno).
  // This calls UpdateRegistration which resets has_tablet_report_ but (before the fix) did not
  // reset receiving_full_report_seq_no_.
  {
    master::TSHeartbeatRequestPB req;
    *req.mutable_common() = MakeTSToMasterCommonPB(*ts, ts->latest_seqno() + 1);
    req.set_universe_uuid(cluster_config.universe_uuid());
    *req.mutable_registration() = ts->GetTSRegistrationPB();
    // Send an empty full report (0 tablets) to complete re-registration.
    auto* report = req.mutable_tablet_report();
    report->set_is_incremental(true);
    report->set_sequence_number(0);
    report->set_remaining_tablet_count(0);
    master::TSHeartbeatResponsePB resp;
    rpc::RpcController rpc;
    ASSERT_OK(master_proxy.TSHeartbeat(req, &resp, &rpc));
    ASSERT_FALSE(resp.has_error()) << resp.error().DebugString();
    // The master should request a full tablet report from the restarted tserver.
    ASSERT_TRUE(resp.needs_full_tablet_report());
    // Verify the fix: receiving_full_report_seq_no_ should be reset.
    ASSERT_EQ(ts->receiving_full_report_seq_no(), std::nullopt);
  }

  // Step 3: Send the first chunk of a *new* full report with a new sequence number.
  constexpr int32_t kSecondFullReportSeqNo = 10;
  {
    master::TSHeartbeatRequestPB req;
    *req.mutable_common() = MakeTSToMasterCommonPB(*ts, std::nullopt);
    req.set_universe_uuid(cluster_config.universe_uuid());
    auto* report = req.mutable_tablet_report();
    report->set_is_incremental(false);
    report->set_sequence_number(kSecondFullReportSeqNo);
    report->set_full_report_seq_no(kSecondFullReportSeqNo);
    report->set_remaining_tablet_count(3);
    master::TSHeartbeatResponsePB resp;
    rpc::RpcController rpc;
    ASSERT_OK(master_proxy.TSHeartbeat(req, &resp, &rpc));
    ASSERT_FALSE(resp.has_error()) << resp.error().DebugString();
    // Now receiving_full_report_seq_no_ should be updated to the new report.
    ASSERT_EQ(ts->receiving_full_report_seq_no(), kSecondFullReportSeqNo);
    ASSERT_FALSE(resp.needs_full_tablet_report());
  }

  // Step 4: Send a continuation chunk of the new full report. Before the fix, this would be
  // rejected because receiving_full_report_seq_no_ was stuck at the old value
  // (kFirstFullReportSeqNo) and didn't match kSecondFullReportSeqNo.
  {
    master::TSHeartbeatRequestPB req;
    *req.mutable_common() = MakeTSToMasterCommonPB(*ts, std::nullopt);
    req.set_universe_uuid(cluster_config.universe_uuid());
    auto* report = req.mutable_tablet_report();
    report->set_is_incremental(false);
    report->set_sequence_number(kSecondFullReportSeqNo + 1);
    report->set_full_report_seq_no(kSecondFullReportSeqNo);
    report->set_remaining_tablet_count(0);
    master::TSHeartbeatResponsePB resp;
    rpc::RpcController rpc;
    ASSERT_OK(master_proxy.TSHeartbeat(req, &resp, &rpc));
    ASSERT_FALSE(resp.has_error()) << resp.error().DebugString();
    // The continuation should succeed and the full report should be complete.
    ASSERT_FALSE(resp.needs_full_tablet_report());
  }
}

class MasterHeartbeatITestThreeMasters : public YBMiniClusterTestBase<MiniCluster> {
  void SetUp() override {
    YBMiniClusterTestBase<MiniCluster>::SetUp();
    MiniClusterOptions opts;
    opts.num_tablet_servers = 1;
    opts.num_masters = 3;
    cluster_ = std::make_unique<MiniCluster>(opts);
    ASSERT_OK(cluster_->Start());
  }
};

// CheckLeaderRoleAndReadyTerm passes on the leader, and fails on a master that loses leadership
// while it holds the leader lock.
TEST_F(MasterHeartbeatITestThreeMasters, LeaderRoleAndReadyTermFollowsLeadership) {
  // The test's leader is master 0: the mini cluster's simulated network does not let the TServer
  // reach the third master, and the cluster check at teardown hangs if that one is the leader.
  ASSERT_OK(cluster_->StepDownMasterLeaderAndWaitForNewLeader(
      cluster_->mini_master(0)->permanent_uuid()));

  // No master starts an election on its own, so the leader changes only when the test does it.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_skip_election_when_fail_detected) = true;

  auto check_all_masters = [this](master::MiniMaster* leader) {
    ASSERT_OK(leader->master()->WaitUntilCatalogManagerIsLeaderAndReadyForTests());
    for (size_t i = 0; i < cluster_->num_masters(); ++i) {
      auto* mini_master = cluster_->mini_master(i);
      SCOPED_LEADER_SHARED_LOCK(l, &mini_master->catalog_manager_impl());
      if (mini_master != leader) {
        // A follower's lock is not held, so the check must not be called.
        ASSERT_FALSE(l.IsInitializedAndIsLeader());
        continue;
      }
      ASSERT_TRUE(l.IsInitializedAndIsLeader());
      ASSERT_OK(mini_master->catalog_manager_impl().CheckLeaderRoleAndReadyTerm());
      ASSERT_OK(mini_master->catalog_manager().CheckIsLeaderAndReady());
    }
  };

  auto* leader = ASSERT_RESULT(cluster_->GetLeaderMiniMaster());
  ASSERT_NO_FATALS(check_all_masters(leader));

  {
    // Held across the step-down, like a heartbeat that started while this master was the leader.
    SCOPED_LEADER_SHARED_LOCK(l, &leader->catalog_manager_impl());
    ASSERT_TRUE(l.IsInitializedAndIsLeader());
    // No successor: the cluster has no leader until the test starts an election below.
    consensus::LeaderStepDownRequestPB req;
    req.set_tablet_id(leader->tablet_peer()->tablet_id());
    req.set_force_step_down(true);
    req.set_disable_graceful_transition(true);
    consensus::LeaderStepDownResponsePB resp;
    ASSERT_OK(ASSERT_RESULT(leader->tablet_peer()->GetConsensus())->StepDown(&req, &resp));
    ASSERT_FALSE(resp.has_error()) << resp.ShortDebugString();
    ASSERT_OK(WaitFor([leader]() -> Result<bool> {
      return !leader->catalog_manager().CheckIsLeaderAndReady().ok();
    }, 10s, "old leader fails CheckIsLeaderAndReady"));
    auto s = leader->catalog_manager_impl().CheckLeaderRoleAndReadyTerm();
    ASSERT_TRUE(s.IsIllegalState()) << s;
    ASSERT_STR_CONTAINS(s.message().ToBuffer(), "Not the leader");
    ASSERT_STR_CONTAINS(s.message().ToBuffer(), "Role: FOLLOWER");
  }

  // The same master becomes the leader again, in a new term: it has the full log, so it can win,
  // and it can reach the TServer. An election can still lose a vote, so repeat it.
  ASSERT_OK(WaitFor([leader]() -> Result<bool> {
    if (leader->catalog_manager().CheckIsLeaderAndReady().ok()) {
      return true;
    }
    RETURN_NOT_OK(VERIFY_RESULT(leader->tablet_peer()->GetRaftConsensus())->StartElection(
        consensus::LeaderElectionData{
            .mode = consensus::ElectionMode::ELECT_EVEN_IF_LEADER_IS_ALIVE,
            .must_be_committed_opid = {}}));
    return false;
  }, 30s, "old leader becomes the leader again"));
  ASSERT_NO_FATALS(check_all_masters(leader));
}

class MasterHeartbeatITestSixTablets : public MasterHeartbeatITest {
 protected:
  int num_tablets() override { return 6; }
};

// A tserver abandons a full report whenever the heartbeat RPC carrying the first chunk times out,
// even if the master went on to process that RPC, and starts a new full report. The master must
// accept the continuations of the new report. Here the master is slow enough that the first full
// report chunk times out on the tserver but is still processed by the master.
TEST_F(MasterHeartbeatITestSixTablets, FullReportCompletesAfterHeartbeatTimeout) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_load_balancing) = false;
  auto& catalog_mgr = ASSERT_RESULT(mini_cluster_->GetLeaderMiniMaster())->catalog_manager();
  // Each full report chunk carries 2 tablets, so the master processes it in 2 batches and sleeps
  // between them. Every tserver hosts a replica of each of the 6 tablets, so a full report has
  // several chunks.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_report_limit) = 2;
  const auto heartbeat_rpc_timeout = MonoDelta::FromSeconds(2 * kTimeMultiplier);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_heartbeat_rpc_timeout_ms) =
      narrow_cast<int32_t>(heartbeat_rpc_timeout.ToMilliseconds());

  auto ts = catalog_mgr.GetAllLiveNotBlacklistedTServers()[0];
  ASSERT_TRUE(ts->has_tablet_report());

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_inject_latency_during_tablet_report_ms) =
      (heartbeat_rpc_timeout + 1s).ToMilliseconds();
  // Same effect as a master leader change: the next heartbeat gets needs_full_tablet_report.
  ts->set_has_tablet_report(false);
  // Wait until the master has stored the id of a full report whose first chunk timed out on the
  // tserver, and the tserver has started a newer report.
  ASSERT_OK(WaitFor(
      [&ts] { return ts->receiving_full_report_seq_no().has_value(); },
      30s * kTimeMultiplier, "Master stores the full report id"));
  const auto stored_report = *ts->receiving_full_report_seq_no();
  ASSERT_OK(WaitFor(
      [&ts, stored_report] { return ts->latest_report_seqno() > stored_report; },
      30s * kTimeMultiplier, "TServer starts a new report"));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_inject_latency_during_tablet_report_ms) = 0;

  ASSERT_OK(WaitFor(
      [&ts] { return ts->has_tablet_report(); }, 30s * kTimeMultiplier,
      "Master receives a complete full report"));
}

TEST_F(MasterHeartbeatITest, TestRegistrationThroughRaftPersisted) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_persist_tserver_registry) = true;
  CreateTable();
  // Stop all tservers so real heartbeats don't interfere with our fake ones.
  ShutdownAllTServers(mini_cluster_.get());
  auto table = table_name();
  auto& catalog_mgr = ASSERT_RESULT(mini_cluster_->GetLeaderMiniMaster())->catalog_manager();
  auto table_info = catalog_mgr.GetTableInfoFromNamespaceNameAndTableName(
      table.namespace_type(), table.namespace_name(), table.table_name());
  auto tablet = ASSERT_RESULT(table_info->GetTablets())[0];
  auto reporting_ts = ASSERT_RESULT(tablet->GetLeader());

  const std::string kNewUUID = "new_uuid";
  const auto new_report_seqno = reporting_ts->latest_report_seqno() + 1;
  master::TSInformationPB ts_info;
  *ts_info.mutable_registration()->mutable_common()->add_private_rpc_addresses() =
      MakeHostPortPB("localhost", 1000);
  *ts_info.mutable_registration()->mutable_common()->add_broadcast_addresses() =
      MakeHostPortPB("localhost", 2000);
  *ts_info.mutable_registration()->mutable_common()->mutable_cloud_info() =
      MakeCloudInfoPB("clouda", "regiona", "zonea");

  auto cluster_config = ASSERT_RESULT(catalog_mgr.GetClusterConfig());
  master::TSHeartbeatRequestPB req;
  *req.mutable_common() = MakeTSToMasterCommonPB(*reporting_ts, reporting_ts->latest_seqno());
  req.set_universe_uuid(cluster_config.universe_uuid());

  *req.mutable_tablet_report() = MakeTabletReportPBWithNewPeer(
      kNewUUID, ts_info, tablet.get(),
      /* incremental */ true, new_report_seqno);
  master::TSHeartbeatResponsePB resp;
  auto rpc = rpc::RpcController();
  master::MasterHeartbeatProxy master_proxy(
      proxy_cache_.get(), mini_cluster_->mini_master()->bound_rpc_addr());
  ASSERT_OK(master_proxy.TSHeartbeat(req, &resp, &rpc));
  ASSERT_FALSE(resp.has_error());

  ShutdownAllMasters(mini_cluster_.get());
  ASSERT_OK(StartAllMasters(mini_cluster_.get()));

  master::MasterClusterClient cluster_client(master::MasterClusterProxy(
      proxy_cache_.get(), ASSERT_RESULT(mini_cluster_->GetLeaderMiniMaster())->bound_rpc_addr()));
  auto all_tservers_resp = ASSERT_RESULT(cluster_client.ListTabletServers());
  auto ts_it = std::find_if(
      all_tservers_resp.servers().begin(), all_tservers_resp.servers().end(),
      [&kNewUUID](const auto& server_entry) {
        return server_entry.instance_id().permanent_uuid() == kNewUUID;
      });
  ASSERT_FALSE(ts_it == all_tservers_resp.servers().end())
      << "Couldn't find ts registered through raft config after restart";

  auto live_tservers_resp = ASSERT_RESULT(cluster_client.ListLiveTabletServers());
  auto live_ts_it = std::find_if(
      live_tservers_resp.servers().begin(), live_tservers_resp.servers().end(),
      [&kNewUUID](const auto& server_entry) {
        return server_entry.instance_id().permanent_uuid() == kNewUUID;
      });
  ASSERT_TRUE(live_ts_it == live_tservers_resp.servers().end())
      << "TS registered through raft config should be unresponsive, not live";
}

class MasterHeartbeatITestPersistedRegistry : public MasterHeartbeatITest {
 public:
  void SetUp() override {
    // Must be on before the tservers register, or their entries never reach the sys catalog.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_persist_tserver_registry) = true;
    MasterHeartbeatITest::SetUp();
  }

  std::vector<std::string> TServerUuids() {
    std::vector<std::string> uuids;
    for (size_t i = 0; i < mini_cluster_->num_tablet_servers(); ++i) {
      uuids.push_back(mini_cluster_->mini_tablet_server(i)->server()->permanent_uuid());
    }
    return uuids;
  }
};

// With tiered storage off a tserver registers no tiers, so the master treats them as unknown and
// persists none.
TEST_F(MasterHeartbeatITestPersistedRegistry, RegistrationCarriesNoStorageTiersWhenDisabled) {
  ASSERT_FALSE(FLAGS_enable_tiered_storage);
  auto* ts_manager = ASSERT_RESULT(mini_cluster_->GetLeaderMiniMaster())->master()->ts_manager();
  for (const auto& uuid : TServerUuids()) {
    auto ts_desc = ASSERT_RESULT(ts_manager->LookupTSByUUID(uuid));
    ASSERT_TRUE(ts_desc->GetRegistration().storage_tiers().empty()) << uuid;
    ASSERT_TRUE(ts_desc->GetStorageTiers().empty()) << uuid;
    ASSERT_FALSE(ts_desc->HasStorageTier(kDefaultStorageTier)) << uuid;
  }
}

class MasterHeartbeatITestTieredStorage : public MasterHeartbeatITestPersistedRegistry {
 public:
  void SetUp() override {
    // Must be on before the tservers register, or they register no tiers.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_tiered_storage) = true;
    MasterHeartbeatITestPersistedRegistry::SetUp();
  }

  void TearDown() override {
    MasterHeartbeatITestPersistedRegistry::TearDown();
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_tiered_storage) = false;
  }

  // A default cluster has unlabeled data dirs, so each tserver registers kDefaultStorageTier alone
  // and the master answers tier questions from that registration.
  Status CheckRegisteredStorageTiers(const std::vector<std::string>& uuids) {
    auto* ts_manager =
        VERIFY_RESULT(mini_cluster_->GetLeaderMiniMaster())->master()->ts_manager();
    for (const auto& uuid : uuids) {
      auto ts_desc = VERIFY_RESULT(ts_manager->LookupTSByUUID(uuid));
      const auto registration = ts_desc->GetRegistration();
      const auto& registered = registration.storage_tiers();
      SCHECK_EQ(registered.size(), 1, IllegalState, Format("Tiers registered by $0", uuid));
      SCHECK_EQ(registered.Get(0), kDefaultStorageTier, IllegalState,
                Format("Tier registered by $0", uuid));
      SCHECK(ts_desc->HasStorageTier(kDefaultStorageTier), IllegalState,
             Format("$0 should have the default tier", uuid));
      SCHECK(!ts_desc->HasStorageTier("hdd"), IllegalState,
             Format("$0 should not have an hdd tier", uuid));
    }
    return Status::OK();
  }
};

TEST_F(MasterHeartbeatITestTieredStorage, RegistrationCarriesStorageTiers) {
  const auto uuids = TServerUuids();
  ASSERT_OK(CheckRegisteredStorageTiers(uuids));

  // With no tserver running, a restarted master rebuilds the descriptors from the persisted
  // registry, so the tiers are known before any heartbeat arrives.
  ShutdownAllTServers(mini_cluster_.get());
  ShutdownAllMasters(mini_cluster_.get());
  ASSERT_OK(StartAllMasters(mini_cluster_.get()));
  Status last_check;
  auto waited = WaitFor(
      [&]() -> Result<bool> {
        last_check = CheckRegisteredStorageTiers(uuids);
        return last_check.ok();
      },
      30s, "Waiting for the persisted tserver registry to load");
  ASSERT_OK(last_check);
  ASSERT_OK(waited);

  ASSERT_OK(StartAllTServers(mini_cluster_.get()));
}

class TierStateHeartbeatTest : public MasterHeartbeatITest {
 public:
  void SetUp() override {
    // Both are read when the tservers start: the tier fields are reported only with the preview
    // flag on, and the reconciler's verdict is what moves a replica to DONE.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_tiered_storage) = true;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_tier_migration_reconcile_interval_sec) = 1;
    MasterHeartbeatITest::SetUp();
  }
};

// A replica's tier, target and migration state reach the master through the tablet report: at
// creation, when AlterTabletTier records a target, and when the reconciler's verdict follows.
TEST_F(TierStateHeartbeatTest, TierStateReachesMaster) {
  CreateTable();
  auto& catalog_mgr = ASSERT_RESULT(mini_cluster_->GetLeaderMiniMaster())->catalog_manager();
  auto table_info = catalog_mgr.GetTableInfoFromNamespaceNameAndTableName(
      table_name().namespace_type(), table_name().namespace_name(), table_name().table_name());
  auto tablets = ASSERT_RESULT(table_info->GetTablets());
  ASSERT_FALSE(tablets.empty());

  // A default cluster has unlabeled data dirs, so every replica is born on kDefaultStorageTier
  // with no target, and nothing has looked at it.
  const auto num_replicas = mini_cluster_->num_tablet_servers();
  ASSERT_OK(WaitFor([&]() -> Result<bool> {
    for (const auto& tablet : tablets) {
      auto replicas = tablet->GetReplicaLocations();
      if (replicas->size() != num_replicas) {
        return false;
      }
      for (const auto& [ts_uuid, replica] : *replicas) {
        if (replica.current_storage_tier != kDefaultStorageTier ||
            !replica.target_storage_tier.empty() ||
            replica.tier_migration_state != tserver::TierMigrationStatusPB::NONE) {
          return false;
        }
      }
    }
    return true;
  }, 30s, "every replica to report its tier"));

  // Record a target on one replica. The only tier here is the home one, so the replica is on its
  // target already and the reconciler declares it DONE on its next pass.
  const auto& tablet = tablets.front();
  auto* mini_ts = mini_cluster_->mini_tablet_server(0);
  auto peer = ASSERT_RESULT(mini_ts->server()->tablet_manager()->GetTablet(tablet->tablet_id()));
  auto ts_tablet = ASSERT_RESULT(peer->shared_tablet());
  ASSERT_RESULT(ts_tablet->AlterTabletTier(kDefaultStorageTier, /* target_path_id= */ 0));
  const auto ts_uuid = mini_ts->server()->permanent_uuid();
  ASSERT_OK(WaitFor([&]() -> Result<bool> {
    auto replicas = tablet->GetReplicaLocations();
    auto it = replicas->find(ts_uuid);
    if (it == replicas->end()) {
      return false;
    }
    const auto& replica = it->second;
    return replica.target_storage_tier == kDefaultStorageTier &&
           replica.current_storage_tier == kDefaultStorageTier &&
           replica.tier_migration_state == tserver::TierMigrationStatusPB::DONE;
  }, 30s, "the master to see the target and the reconciler's verdict"));
  for (const auto& [uuid, replica] : *tablet->GetReplicaLocations()) {
    if (uuid != ts_uuid) {
      ASSERT_TRUE(replica.target_storage_tier.empty()) << replica.ToString();
    }
  }

  // A report with a new term, as a leader election produces, makes the master rebuild every
  // replica's entry from that one report. Send one from the migrated replica: its tier fields
  // describe that replica only, so the others must keep what they last reported.
  auto* mini_master = ASSERT_RESULT(mini_cluster_->GetLeaderMiniMaster());
  auto ts_desc = ASSERT_RESULT(mini_master->ts_manager().LookupTSByUUID(ts_uuid));
  master::MasterHeartbeatProxy master_proxy(proxy_cache_.get(), mini_master->bound_rpc_addr());
  master::TSHeartbeatRequestPB req;
  req.set_universe_uuid(ASSERT_RESULT(catalog_mgr.GetClusterConfig()).universe_uuid());
  *req.mutable_common() = MakeTSToMasterCommonPB(*ts_desc, ts_desc->latest_seqno());
  auto* report = req.mutable_tablet_report();
  report->set_is_incremental(true);
  report->set_sequence_number(ts_desc->latest_report_seqno() + 1);
  auto* reported = report->add_updated_tablets();
  reported->set_tablet_id(tablet->tablet_id());
  reported->set_state(tablet::RaftGroupStatePB::RUNNING);
  reported->set_tablet_data_state(tablet::TabletDataState::TABLET_DATA_READY);
  auto* cstate = reported->mutable_committed_consensus_state();
  *cstate = tablet->LockForRead()->pb.committed_consensus_state();
  cstate->set_leader_uuid(ts_uuid);
  cstate->set_current_term(cstate->current_term() + 1);
  reported->set_current_storage_tier(kDefaultStorageTier);
  reported->set_target_storage_tier(kDefaultStorageTier);
  reported->set_tier_migration_state(tserver::TierMigrationStatusPB::DONE);
  master::TSHeartbeatResponsePB resp;
  rpc::RpcController rpc;
  ASSERT_OK(master_proxy.TSHeartbeat(req, &resp, &rpc));
  ASSERT_FALSE(resp.has_error()) << resp.ShortDebugString();
  for (const auto& [uuid, replica] : *tablet->GetReplicaLocations()) {
    if (uuid == ts_uuid) {
      ASSERT_EQ(replica.target_storage_tier, kDefaultStorageTier) << replica.ToString();
      ASSERT_EQ(replica.tier_migration_state, tserver::TierMigrationStatusPB::DONE)
          << replica.ToString();
      continue;
    }
    ASSERT_EQ(replica.current_storage_tier, kDefaultStorageTier) << replica.ToString();
    ASSERT_TRUE(replica.target_storage_tier.empty()) << replica.ToString();
    ASSERT_EQ(replica.tier_migration_state, tserver::TierMigrationStatusPB::NONE)
        << replica.ToString();
  }
}

class DriveInfoTest : public MasterHeartbeatITest {
 public:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_data_size_metric_updater_interval_sec) = 1;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_tserver_heartbeat_metrics_interval_ms) = 1000;
    MasterHeartbeatITest::SetUp();
  }
};

TEST_F(DriveInfoTest, DriveInfo) {
  CreateTable();
  auto table = table_name();
  auto& catalog_mgr = ASSERT_RESULT(mini_cluster_->GetLeaderMiniMaster())->catalog_manager();
  auto table_info = catalog_mgr.GetTableInfoFromNamespaceNameAndTableName(
      table.namespace_type(), table.namespace_name(), table.table_name());
  auto tablets = ASSERT_RESULT(table_info->GetTablets());

  // Insert 1000 rows and flush to an SST.
  for (int i = 0; i < 1000; ++i) {
    PutKeyValue(Format("k$0", i), Format("v$0", i));
  }
  ASSERT_OK(mini_cluster_->CompactTablets());
  ASSERT_OK(WaitFor([&]() {
    for (const auto& tablet : tablets) {
      for (auto& replica : *tablet->GetReplicaLocations()) {
        if (replica.second.drive_info.sst_files_size == 0) return false;
        if (replica.second.drive_info.wal_files_size == 0) return false;
        if (replica.second.drive_info.uncompressed_sst_file_size == 0) return false;
        if (replica.second.drive_info.total_size == 0) return false;
      }
    }
    return true;
  }, 30s, "Waiting for drive info to be populated for all tablets"));
}

class PersistTabletServerRegistryUpgradeTest : public MasterHeartbeatITest {
 public:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_persist_tserver_registry) = false;
    MasterHeartbeatITest::SetUp();
  }
};

TEST_F(PersistTabletServerRegistryUpgradeTest, FlagFlip) {
  // Ensure all tservers are registered.
  ASSERT_OK(mini_cluster_->WaitForTabletServerCount(3, true));
  auto* mini_master = ASSERT_RESULT(mini_cluster_->GetLeaderMiniMaster());
  // Sanity check the tserver entries haven't been written. Use the persisted bit as a proxy.
  for (const auto& desc : mini_master->ts_manager().GetAllDescriptors()) {
    ASSERT_FALSE(desc->LockForRead()->pb.persisted());
  }
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_persist_tserver_registry) = true;
  // Wait for the tserver entries to be persisted. Use the persisted bit as a proxy.
  ASSERT_OK(WaitFor(
      [mini_master]() -> Result<bool> {
        auto descs = mini_master->ts_manager().GetAllDescriptors();
        return std::all_of(descs.begin(), descs.end(), [](const auto& desc) {
          return desc->LockForRead()->pb.persisted();
        });
      },
      30s, "Not all tservers persisted yet."));
  // Shutdown every tserver and restart the master. Verify the registry is populated.
  // This is the blackbox validation that the tserver entries were persisted above.
  ShutdownAllTServers(mini_cluster_.get());
  ShutdownAllMasters(mini_cluster_.get());
  ASSERT_OK(StartAllMasters(mini_cluster_.get()));
  ASSERT_EQ(
      ASSERT_RESULT(mini_cluster_->GetLeaderMiniMaster())->ts_manager().GetAllDescriptors().size(),
      3);
}

class MasterHeartbeatITestWithUpgrade : public YBTableTestBase {
 public:
  void SetUp() override {
    // Start the cluster without the universe_uuid generation FLAG to test upgrade.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_master_enable_universe_uuid_heartbeat_check) = false;
    YBTableTestBase::SetUp();
    proxy_cache_ = std::make_unique<rpc::ProxyCache>(client_->messenger());
  }

  Result<master::SysClusterConfigEntryPB> GetClusterConfig() {
    const auto* master = VERIFY_RESULT(mini_cluster_->GetLeaderMiniMaster());
    return master->catalog_manager().GetClusterConfig();
  }

  Status ClearUniverseUuid() {
    for (auto& ts : mini_cluster_->mini_tablet_servers()) {
      RETURN_NOT_OK(ts->server()->ClearUniverseUuid());
    }
    return Status::OK();
  }

 protected:
  std::unique_ptr<rpc::ProxyCache> proxy_cache_;
};

TEST_F(MasterHeartbeatITestWithUpgrade, ClearUniverseUuidToRecoverUniverse) {
  auto cluster_config = ASSERT_RESULT(GetClusterConfig());
  auto cluster_config_version = cluster_config.version();
  LOG(INFO) << "Cluster Config version : " << cluster_config_version;

  // Attempt to clear universe uuid. Should fail when it is not set.
  ASSERT_NOK(ClearUniverseUuid());

  // Enable the flag and wait for heartbeat to propagate the universe_uuid.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_master_enable_universe_uuid_heartbeat_check) = true;

  // Wait for ClusterConfig version to increase.
  ASSERT_OK(LoggedWaitFor([&]() {
    auto config_result = GetClusterConfig();
    if (!config_result.ok()) {
      return false;
    }
    auto& config = *config_result;

    if (!config.has_universe_uuid()) {
      return false;
    }
    cluster_config = std::move(config);

    return true;
  }, 60s, "Waiting for new universe uuid to be generated"));

  ASSERT_GE(cluster_config.version(), cluster_config_version);
  LOG(INFO) << "Updated cluster config version:" << cluster_config.version();
  LOG(INFO) << "Universe UUID:" << cluster_config.universe_uuid();

  // Wait for propagation of universe_uuid.
  ASSERT_OK(LoggedWaitFor([&]() {
    for (auto& ts : mini_cluster_->mini_tablet_servers()) {
      auto uuid_str = ts->server()->fs_manager()->GetUniverseUuidFromTserverInstanceMetadata();
      if (!uuid_str.ok() || uuid_str.get() != cluster_config.universe_uuid()) {
        return false;
      }
    }

    return true;
  }, 60s, "Waiting for tservers to pick up new universe uuid"));

  // Verify servers are heartbeating correctly.
  ASSERT_OK(mini_cluster_->WaitForTabletServerCount(3, true /* live_only */));

  // Artificially generate a fake universe uuid and propagate that by clearing the universe_uuid.
  ASSERT_OK(SET_FLAG(TEST_master_universe_uuid, Uuid::Generate().ToString()));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tserver_unresponsive_timeout_ms) = 10 * 1000;

  // Heartbeats should first fail due to universe_uuid mismatch.
  ASSERT_OK(mini_cluster_->WaitForTabletServerCount(0, true /* live_only */));

  // Once t-server instance metadata is cleared, heartbeats should succeed again.
  ASSERT_OK(ClearUniverseUuid());
  ASSERT_OK(mini_cluster_->WaitForTabletServerCount(3, true /* live_only */));
}


class MasterHeartbeatITestWithExternal : public MasterHeartbeatITest {
 public:
  bool use_external_mini_cluster() override { return true; }
  // The tservers are killed moments after they register. With YSQL on, a kill that lands while
  // postgres is still starting can orphan the postmaster, which stalls the next restart.
  bool enable_ysql() override { return false; }

  Status RestartAndWipeWithFlags(
      std::vector<ExternalTabletServer*> tservers,
      std::vector<std::vector<std::pair<std::string, std::string>>> extra_flags = {}) {
    for (const auto& tserver : tservers) {
      tserver->Shutdown();
    }
    for (const auto& tserver : tservers) {
      for (const auto& data_dir : tserver->GetDataDirs()) {
        RETURN_NOT_OK(Env::Default()->DeleteRecursively(data_dir));
      }
    }
    for (size_t i = 0; i < tservers.size(); ++i) {
      auto extra_flags_for_tserver = extra_flags.size() > i
                                         ? extra_flags[i]
                                         : std::vector<std::pair<std::string, std::string>>();
      RETURN_NOT_OK(tservers[i]->Restart(
          ExternalMiniClusterOptions::kDefaultStartCqlProxy, extra_flags_for_tserver));
    }
    return Status::OK();
  }

  Status WaitForRegisteredTserverSet(
      const std::set<std::string>& uuids, MonoDelta timeout, const std::string& message) {
    master::MasterClusterProxy master_proxy(
        proxy_cache_.get(), external_mini_cluster()->master()->bound_rpc_addr());
    std::set<std::string> current_uuids;
    return WaitFor(
        [&]() -> Result<bool> {
          master::ListTabletServersResponsePB resp;
          master::ListTabletServersRequestPB req;
          rpc::RpcController rpc;
          RETURN_NOT_OK(master_proxy.ListTabletServers(req, &resp, &rpc));
          current_uuids.clear();
          for (const auto& server : resp.servers()) {
            current_uuids.insert(server.instance_id().permanent_uuid());
          }
          return current_uuids == uuids;
        },
        timeout, Format("$0: current tserver uuids: $1", message, current_uuids));
  }
};

TEST_F(MasterHeartbeatITestWithExternal, ReRegisterRemovedPeers) {
  auto cluster = external_mini_cluster();
  ASSERT_EQ(cluster->tserver_daemons().size(), 3);
  LOG(INFO) << "Create a user table.";
  CreateTable();
  constexpr int kNumRows = 1000;
  for (int i = 0; i < kNumRows; ++i) {
    PutKeyValue(Format("k$0", i), Format("v$0", i));
  }
  std::map<std::string, ExternalTabletServer*> wiped_tservers;
  wiped_tservers[cluster->tablet_server(1)->uuid()] = cluster->tablet_server(1);
  wiped_tservers[cluster->tablet_server(2)->uuid()] = cluster->tablet_server(2);
  LOG(INFO) << Format(
      "Wipe a majority of the quorum to simulate majority disk failures, tservers: $0, $1",
      cluster->tablet_server(1)->uuid(), cluster->tablet_server(2)->uuid());
  ASSERT_OK(RestartAndWipeWithFlags({cluster->tablet_server(1), cluster->tablet_server(2)}));
  std::set<std::string> original_uuids;
  std::set<std::string> new_uuids;
  original_uuids.insert(cluster->tablet_server(0)->uuid());
  new_uuids.insert(cluster->tablet_server(0)->uuid());
  for (const auto& [original_uuid, wiped_tserver] : wiped_tservers) {
    ASSERT_NE(original_uuid, wiped_tserver->uuid())
        << "Original tserver uuid should not be equal to the restarted tserver uuid";
    original_uuids.insert(original_uuid);
    new_uuids.insert(wiped_tserver->uuid());
  }
  ASSERT_EQ(original_uuids.size(), 3);
  ASSERT_EQ(new_uuids.size(), 3);
  ASSERT_OK(
      WaitForRegisteredTserverSet(new_uuids, 60s, "Waiting for master to register new uuids"));
  const std::string override_flag_name = "instance_uuid_override";
  std::vector<std::vector<std::pair<std::string, std::string>>> extra_flags;
  std::vector<ExternalTabletServer*> just_tservers;
  for (const auto& [original_uuid, wiped_tserver] : wiped_tservers) {
    extra_flags.push_back({{override_flag_name, original_uuid}});
    just_tservers.push_back(wiped_tserver);
  }
  ASSERT_OK(RestartAndWipeWithFlags(just_tservers, extra_flags));
  for (const auto& [original_uuid, wiped_tserver] : wiped_tservers) {
    ASSERT_EQ(original_uuid, wiped_tserver->uuid())
        << "After overriding uuid, new tserver uuid should be equal to original tserver uuid";
  }

  ASSERT_OK(WaitForRegisteredTserverSet(
      original_uuids, 60s, "Wait for master to register original uuids"));
}

// This test class sets up a cluster in an inconsistent state.  The tservers have a placement uuid
// set but the masters do not have the placement uuid in the cluster config. This prevents the
// master leader from creating the global transaction status table after registering the tservers
// which is required for a test case.
class GlobalTransactionTableCreationTest : public YBTest {
 public:
  void SetUp() override;

  void TearDown() override;

  std::unique_ptr<ExternalMiniCluster> cluster_;
  std::string placement_uuid_;
};

TEST_F(GlobalTransactionTableCreationTest, CreateGlobalTransactionTableAfterFailover) {
  // In this test we validate the global transaction table is created by the callback scheduled by
  // the ts manager at catalog load time when it detects there are enough tservers in the registry.
  // Normally the master leader that first registers enough tservers will execute the
  // callback. However because this test's setup sets a placement uuid for the tservers without
  // setting it in the master's cluster config, the master leader will fail to create the global
  // transaction table. After failover we fix the cluster config which unblocks the attempt to
  // create the global transaction able.
  ASSERT_OK(cluster_->StepDownMasterLeaderAndWaitForNewLeader());
  // Sanity check that YSQL is not ready yet - without system.transactions, postgres backend
  // startup FATALs in YbInitPostgres and the libpq connect fails.
  ASSERT_NOK(cluster_->ConnectToDB("yugabyte"));
  master::MasterClusterClient cluster_client(
      cluster_->GetLeaderMasterProxy<master::MasterClusterProxy>());
  auto config = ASSERT_RESULT(cluster_client.GetMasterClusterConfig());
  config.mutable_replication_info()->mutable_live_replicas()->set_placement_uuid(placement_uuid_);
  ASSERT_OK(cluster_client.ChangeMasterClusterConfig(std::move(config)));

  // Now that the cluster config carries the live placement UUID, the catalog manager's retry
  // loop can create system.transactions and YSQL backends can come up.
  ASSERT_OK(cluster_->WaitForTabletServersToAcceptYSQLConnection(
      MonoTime::Now() + 60s * kTimeMultiplier));
  auto pgconn = ASSERT_RESULT(cluster_->ConnectToDB("yugabyte"));
  ASSERT_OK(pgconn.Execute("CREATE TABLE test_table (k INT PRIMARY KEY, v INT)"));
}

void GlobalTransactionTableCreationTest::SetUp() {
  placement_uuid_ = Uuid::Generate().ToString();
  auto opts = ExternalMiniClusterOptions();
  opts.num_masters = 3;
  opts.num_tablet_servers = 3;
  opts.enable_ysql = true;
  // The cluster is intentionally brought up in an inconsistent state - tservers carry a
  // --placement_uuid that the master's cluster config doesn't yet have. This blocks
  // system.transactions creation, which in turn makes postgres backend startup fail in
  // YbInitPostgres. Defer the in-Start YSQL-ready wait so the cluster comes up; the test fixes
  // the cluster config and then waits for YSQL explicitly.
  opts.wait_for_tservers_to_accept_ysql_connections = false;
  opts.extra_tserver_flags = {
      Format("--placement_uuid=$0", placement_uuid_),
      // Force object locking on so the postgres backend FATALs in YbInitPostgres when
      // system.transactions is missing. The default for this flag is build-mode dependent
      // (true in release, false in debug/fastdebug per common_flags.cc), which would make the
      // ConnectToDB sanity check below pass in release but spuriously succeed in debug.
      // enable_object_locking_for_table_locks requires ysql_yb_ddl_transaction_block_enabled.
      "--ysql_yb_ddl_transaction_block_enabled=true",
      "--enable_object_locking_for_table_locks=true",
      "--ysql_enable_concurrent_ddl=true",
  };
  cluster_ = std::make_unique<ExternalMiniCluster>(opts);
  ASSERT_OK(cluster_->Start());
}

void GlobalTransactionTableCreationTest::TearDown() {
  cluster_->Shutdown();
}

TEST_F(MasterHeartbeatITest, Connectivity) {
  using tserver::ServerType;
  auto start_time = ASSERT_RESULT(WallClock()->Now()).time_point;
  using NodeId = std::pair<ServerType, std::string>;
  std::vector<NodeId> expected_nodes;
  expected_nodes.emplace_back(
      ServerType::MASTER, mini_cluster_->mini_master()->master()->permanent_uuid());
  for (const auto& tserver : mini_cluster_->mini_tablet_servers()) {
    expected_nodes.emplace_back(
        ServerType::TABLET_SERVER, tserver->server()->permanent_uuid());
  }
  std::ranges::sort(expected_nodes);
  for (const auto& tserver : mini_cluster_->mini_tablet_servers()) {
    LOG(INFO) << AsString(tserver);
    for (int i = 0;; ++i) {
      tserver::TabletServerServiceProxy proxy(
          proxy_cache_.get(), HostPort(tserver->bound_rpc_addr()));
      tserver::ConnectivityStateRequestPB req;
      tserver::ConnectivityStateResponsePB resp;
      rpc::RpcController controller;
      controller.set_timeout(10s);
      ASSERT_OK(proxy.ConnectivityState(req, &resp, &controller));
      LOG(INFO) << "Response: " << AsString(resp);
      std::vector<NodeId> found_nodes;
      found_nodes.emplace_back(ServerType::TABLET_SERVER, tserver->server()->permanent_uuid());
      for (const auto& entry : resp.entries()) {
        found_nodes.emplace_back(entry.server_type(), entry.uuid());
        ASSERT_TRUE(entry.alive());
        ASSERT_GE(entry.last_seen_us_since_epoch(), start_time);
        ASSERT_GT(entry.ping_us(), 0);
      }
      if (found_nodes.size() >= expected_nodes.size()) {
        std::ranges::sort(found_nodes);
        ASSERT_EQ(found_nodes, expected_nodes);
        break;
      }
      ASSERT_LT(i, 20) << "Timed out waiting for complete connectivity report";
      std::this_thread::sleep_for(1s);
    }
  }
}

void MasterHeartbeatITestOneTServer::SetUp() {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_report_limit) = 1;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_replication_factor) = 1;
  MiniClusterOptions opts;
  opts.num_tablet_servers = 1;
  opts.num_masters = 1;
  cluster_ = std::make_unique<MiniCluster>(opts);
  ASSERT_OK(cluster_->Start());
}

class MasterHeartbeatITestRF1 : public MasterHeartbeatITest {
 public:
  size_t num_tablet_servers() override { return 1; }
};

TEST_F_EX(MasterHeartbeatITest, MaybeHasXClusterGuardedLease, MasterHeartbeatITestRF1) {
  const auto kLeaseDuration = 30s;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_xcluster_guarded_lease_duration_ms) =
      narrow_cast<uint32_t>(MonoDelta(kLeaseDuration).ToMilliseconds());

  auto tserver_descs =
      ASSERT_RESULT(mini_cluster_->WaitForTabletServerCount(1, /*live_only=*/true));
  auto tserver_desc = tserver_descs[0];

  // TServer should have a lease because it's been heartbeating.
  ASSERT_TRUE(tserver_desc->MaybeHasXClusterGuardedLease());

  // Stop heartbeats.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_tserver_disable_heartbeat) = true;

  // Wait for lease to expire.  MaybeUpdateLiveness (called periodically) will transition the state
  // once the lease duration plus clock drift slack has passed since the last heartbeat; allow for
  // the heartbeat and background task intervals on top of that.
  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> { return !tserver_desc->MaybeHasXClusterGuardedLease(); },
      MonoDelta(kLeaseDuration) + MonoDelta::FromMicroseconds(2 * FLAGS_max_clock_skew_usec) +
          MonoDelta(3s * kTimeMultiplier),
      "Wait for xCluster-guarded information lease to expire"));

  // When we resume heartbeats, the lease should be re-acquired.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_tserver_disable_heartbeat) = false;
  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> { return tserver_desc->MaybeHasXClusterGuardedLease(); },
      3s * kTimeMultiplier, "Wait for xCluster-guarded information lease to be re-acquired"));
}

class MasterHeartbeatITestMultiMaster : public MasterHeartbeatITest {
 public:
  void SetUp() override {
    // A restarted replica reports no leader until the tablet leader's next raft heartbeat reaches
    // it. Report to the master much more often than that, so the master sees that report.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_heartbeat_interval_ms) = 100;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_raft_heartbeat_interval_ms) = 2000 * kTimeMultiplier;
    MasterHeartbeatITest::SetUp();
  }

  bool enable_ysql() override { return false; }
  size_t num_masters() override { return 3; }
  int num_tablets() override { return 1; }
};

// The hinted leader election is meant for the first election of a new tablet. A restarted follower
// of a tablet with a live leader must not trigger one, even on a master leader that has not sent a
// hint for the tablet yet (e.g. after a master leader change).
TEST_F_EX(MasterHeartbeatITest, NoHintedElectionOnTServerRestart,
          MasterHeartbeatITestMultiMaster) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_load_balancing) = false;
  CreateTable();
  const auto kTimeout = MonoDelta::FromSeconds(60 * kTimeMultiplier);

  ASSERT_RESULT(mini_cluster_->StepDownMasterLeader());
  auto& catalog_mgr = ASSERT_RESULT(mini_cluster_->GetLeaderMiniMaster())->catalog_manager();
  auto table = table_name();
  auto table_info = catalog_mgr.GetTableInfoFromNamespaceNameAndTableName(
      table.namespace_type(), table.namespace_name(), table.table_name());
  ASSERT_NE(table_info, nullptr);
  auto tablet = ASSERT_RESULT(table_info->GetTablets())[0];

  // Wait for the new master leader to learn the tablet leader and all running replicas from tablet
  // reports.
  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        if (!tablet->GetLeader().ok()) {
          return false;
        }
        auto replicas = tablet->GetReplicaLocations();
        return replicas->size() == num_tablet_servers() &&
               std::ranges::all_of(*replicas, [](const auto& entry) {
                 return entry.second.state == tablet::RaftGroupStatePB::RUNNING;
               });
      },
      kTimeout, "New master leader learns tablet leader and replicas"));
  const auto leader_uuid = ASSERT_RESULT(tablet->GetLeader())->permanent_uuid();

  tserver::MiniTabletServer* follower = nullptr;
  for (size_t i = 0; i < mini_cluster_->num_tablet_servers(); ++i) {
    auto* ts = mini_cluster_->mini_tablet_server(i);
    if (ts->server()->permanent_uuid() != leader_uuid) {
      follower = ts;
      break;
    }
  }
  ASSERT_NE(follower, nullptr);

  google::SetVLOGLevel("master_heartbeat_service*", 1);
  StringWaiterLogSink hinted_election_log("Starting election at " + tablet->tablet_id());
  StringWaiterLogSink skipped_election_log(Format(
      "Skipping hinted leader election for existing tablet $0 reported by $1",
      tablet->tablet_id(), follower->server()->permanent_uuid()));
  ASSERT_OK(follower->Restart());
  ASSERT_OK(skipped_election_log.WaitFor(kTimeout));
  ASSERT_FALSE(hinted_election_log.IsEventOccurred());
}

int64_t TotalReplicaLoad(master::MiniMaster* master) {
  int64_t total = 0;
  for (const auto& desc : master->ts_manager().GetAllDescriptors()) {
    total += desc->replica_load();
  }
  return total;
}

class ReplicaLoadITest : public MasterHeartbeatITest {
 public:
  bool enable_ysql() override { return false; }
  size_t num_masters() override { return 3; }
  size_t num_tablet_servers() override { return 4; }

 protected:
  static constexpr auto kTimeout = 120s * kTimeMultiplier;

  int64_t TableReplicaLoad(master::MiniMaster* master) {
    const auto& name = table_name();
    auto table = master->catalog_manager().GetTableInfoFromNamespaceNameAndTableName(
        name.namespace_type(), name.namespace_name(), name.table_name());
    CHECK_NOTNULL(table.get());
    int64_t total = 0;
    for (const auto& tablet : CHECK_RESULT(table->GetTablets())) {
      total += tablet->GetReplicaLocations()->size();
    }
    return total;
  }

  static Status WaitForTotal(master::MiniMaster* master, int64_t total, const std::string& what) {
    return WaitFor(
        [master, total]() -> Result<bool> {
          return TotalReplicaLoad(master) == total && master::ReplicaLoadMatchesReplicaMaps(master);
        },
        kTimeout, what);
  }
};

TEST_F_EX(MasterHeartbeatITest, ReplicaLoadFollowsReplicaMaps, ReplicaLoadITest) {
  auto* master = ASSERT_RESULT(mini_cluster_->GetLeaderMiniMaster());
  ASSERT_OK(WaitFor(
      [master]() -> Result<bool> { return master::ReplicaLoadMatchesReplicaMaps(master); },
      kTimeout, "Counters match the maps after table creation"));
  const int64_t table_load = TableReplicaLoad(master);
  ASSERT_GT(table_load, 0);
  const int64_t total = TotalReplicaLoad(master);
  ASSERT_GE(total, table_load);

  // Draining a blacklisted tserver changes the maps through tablet reports only.
  ASSERT_OK(mini_cluster_->AddTServerToBlacklist(0));
  const auto blacklisted_uuid = mini_cluster_->mini_tablet_server(0)->server()->permanent_uuid();
  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        for (const auto& desc : master->ts_manager().GetAllDescriptors()) {
          if (desc->permanent_uuid() == blacklisted_uuid && desc->replica_load() != 0) {
            return false;
          }
        }
        return TotalReplicaLoad(master) == total && master::ReplicaLoadMatchesReplicaMaps(master);
      },
      kTimeout, "Blacklisted tserver drained"));

  DeleteTable();
  ASSERT_OK(WaitForTotal(master, total - table_load, "Deleted table left the count"));
  CreateTable();
  ASSERT_OK(WaitForTotal(master, total, "Re-created table entered the count"));

  // A new master leader builds the counters from scratch out of the tablet reports it receives.
  ASSERT_RESULT(mini_cluster_->StepDownMasterLeader());
  auto* new_master = ASSERT_RESULT(mini_cluster_->GetLeaderMiniMaster());
  ASSERT_NE(new_master, master);
  ASSERT_OK(WaitForTotal(new_master, total, "New master leader counts the same replicas"));
}

// Deleted tablets normally leave the maps on the next background pass and their destructor
// corrects the count; with the cleanup off, a tablet that was not stopped keeps counting for good.
class ReplacedTabletReplicaLoadITest : public ReplicaLoadITest {
 public:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_master_enable_deleted_tablet_cleanup) = false;
    ReplicaLoadITest::SetUp();
  }
};

TEST_F_EX(MasterHeartbeatITest, ReplacedTabletLeavesReplicaLoad, ReplacedTabletReplicaLoadITest) {
  auto* master = ASSERT_RESULT(mini_cluster_->GetLeaderMiniMaster());
  ASSERT_OK(WaitFor(
      [master]() -> Result<bool> { return master::ReplicaLoadMatchesReplicaMaps(master); },
      kTimeout, "Counters match the maps after table creation"));

  // Without a leader the tablet stays CREATING while its reported replicas fill the map.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_do_not_start_election_test_only) = true;
  const client::YBTableName name(
      YQL_DATABASE_CQL, table_name().namespace_name(), "replaced_tablet_table");
  ASSERT_OK(NewTableCreator()->table_name(name).schema(&schema_).num_tablets(1).wait(false)
                .Create());
  master::TabletInfoPtr tablet;
  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        auto table = master->catalog_manager().GetTableInfoFromNamespaceNameAndTableName(
            name.namespace_type(), name.namespace_name(), name.table_name());
        if (!table) {
          return false;
        }
        auto tablets = VERIFY_RESULT(table->GetTablets());
        if (tablets.size() != 1) {
          return false;
        }
        tablet = tablets.front();
        return tablet->GetReplicaLocations()->size() ==
               static_cast<size_t>(FLAGS_replication_factor);
      },
      kTimeout, "Replicas of the creating tablet reported"));
  ASSERT_EQ(tablet->LockForRead()->pb.state(), master::SysTabletsEntryPB::CREATING);

  const auto creation_timeout_ms = FLAGS_tablet_creation_timeout_ms;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_creation_timeout_ms) = 1000;
  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        return tablet->LockForRead()->pb.state() == master::SysTabletsEntryPB::REPLACED;
      },
      kTimeout, "Tablet replaced"));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_creation_timeout_ms) = creation_timeout_ms;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_do_not_start_election_test_only) = false;

  ASSERT_FALSE(tablet->GetReplicaLocations()->empty());
  ASSERT_OK(WaitFor(
      [master]() -> Result<bool> { return master::ReplicaLoadMatchesReplicaMaps(master); },
      kTimeout, "Replaced tablet left the count"));
}

}  // namespace yb::integration_tests
