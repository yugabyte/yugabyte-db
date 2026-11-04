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
#include <string>
#include <unordered_map>
#include <utility>

#include <gtest/gtest.h>

#include "yb/client/client.h"
#include "yb/client/snapshot_test_util.h"
#include "yb/client/table.h"
#include "yb/client/table_creator.h"
#include "yb/client/table_handle.h"
#include "yb/client/yb_table_name.h"

#include "yb/common/common_consensus_util.h"
#include "yb/common/common_net.h"
#include "yb/common/common_types.pb.h"

#include "yb/consensus/raft_consensus.h"

#include "yb/gutil/casts.h"

#include "yb/integration-tests/cluster_itest_util.h"
#include "yb/integration-tests/external_mini_cluster.h"
#include "yb/integration-tests/yb_mini_cluster_test_base.h"
#include "yb/integration-tests/yb_table_test_base.h"

#include "yb/master/catalog_entity_info.h"
#include "yb/master/catalog_loading_state.h"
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

#include "yb/server/clock.h"

#include "yb/tserver/heartbeater.h"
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

DECLARE_bool(enable_load_balancing);
DECLARE_int32(heartbeat_interval_ms);
DECLARE_int32(raft_heartbeat_interval_ms);
DECLARE_bool(TEST_pause_before_remote_bootstrap);
DECLARE_bool(TEST_skip_election_when_fail_detected);
DECLARE_bool(TEST_skip_processing_tablet_metadata);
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
DECLARE_uint32(maximum_tablet_leader_lease_expired_secs);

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

master::TabletReportPB MakeTabletReportPBWithNewPeer(
    const std::string& uuid_to_add, const master::TSInformationPB& ts_info_to_add,
    master::TabletInfo* tablet, bool incremental, int32_t report_seqno) {
  master::TabletReportPB report;
  report.set_is_incremental(incremental);
  report.set_sequence_number(report_seqno);
  auto* tablet_report = report.add_updated_tablets();
  tablet_report->set_tablet_id(tablet->id());
  auto* consensus = tablet_report->mutable_committed_consensus_state();
  *consensus = tablet->LockForRead()->pb.committed_consensus_state();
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

// Incremental reports carry at most tablet_report_limit tablets while storage metadata covers
// every running one, so metadata for a tablet not yet reported finds no replica entry.
class HeartbeatStorageMetadataCatchUpTest : public MasterHeartbeatITest {
 public:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_load_balancing) = false;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_report_limit) = 1;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_tserver_heartbeat_metrics_interval_ms) = 1;
    MasterHeartbeatITest::SetUp();
  }

 protected:
  int num_tablets() override { return 3; }

  // Holds heartbeats until every tserver runs all tablets, so the first report carries one tablet
  // while the storage metadata covers all of them.
  void CreateTable() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_tserver_disable_heartbeat) = true;
    const auto tn = table_name();
    ASSERT_OK(client_->CreateNamespaceIfNotExists(tn.namespace_name(), tn.namespace_type()));
    client::YBSchemaBuilder b;
    b.AddColumn("k")->Type(DataType::BINARY)->NotNull()->HashPrimaryKey();
    b.AddColumn("v")->Type(DataType::BINARY)->NotNull();
    ASSERT_OK(b.Build(&schema_));
    ASSERT_OK(NewTableCreator()->table_name(tn).schema(&schema_).wait(false).Create());
    table_exists_ = true;
    const auto table_id = ASSERT_RESULT(client::GetTableId(client_.get(), tn));
    ASSERT_OK(WaitFor([this, &table_id]() {
      for (const auto& ts : mini_cluster_->mini_tablet_servers()) {
        size_t running = 0;
        for (const auto& peer : ts->server()->tablet_manager()->GetTabletPeersWithTableId(
                 table_id)) {
          running += peer->state() == tablet::RaftGroupStatePB::RUNNING;
        }
        if (running < static_cast<size_t>(num_tablets())) {
          return false;
        }
      }
      return true;
    }, 30s, "Waiting for every tserver to run all tablets of the table"));
    num_unconfirmed_before_ = NumUnconfirmed();
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_tserver_disable_heartbeat) = false;
  }

  std::optional<bool> LastConfirmed(size_t ts_idx) {
    return mini_cluster_->mini_tablet_server(ts_idx)->server()->heartbeater()
        ->TEST_last_tablet_metadata_processed();
  }

  // Responses, over all tservers, that did not confirm the storage metadata.
  size_t NumUnconfirmed() {
    size_t result = 0;
    for (size_t i = 0; i < num_tablet_servers(); ++i) {
      result += mini_cluster_->mini_tablet_server(i)->server()->heartbeater()
          ->TEST_num_tablet_metadata_unprocessed();
    }
    return result;
  }

  size_t num_unconfirmed_before_ = 0;
};

TEST_F(HeartbeatStorageMetadataCatchUpTest, ConfirmedOnlyOnceAllReplicasKnown) {
  auto& catalog_mgr = ASSERT_RESULT(mini_cluster_->GetLeaderMiniMaster())->catalog_manager();
  auto tablets = ASSERT_RESULT(catalog_mgr.GetTableInfo(table_->id())->GetTablets());
  ASSERT_EQ(tablets.size(), static_cast<size_t>(num_tablets()));

  auto status = WaitFor([&]() {
    for (const auto& tablet : tablets) {
      auto replicas = tablet->GetReplicaLocations();
      if (replicas->size() < num_tablet_servers()) {
        return false;
      }
      for (const auto& [uuid, replica] : *replicas) {
        if (replica.drive_info.wal_files_size == 0) {
          return false;
        }
      }
    }
    return true;
  }, 30s, "Waiting for the master to hold drive info for every replica", 10ms, 1.0);
  std::string drive_infos;
  for (const auto& tablet : tablets) {
    for (const auto& [uuid, replica] : *tablet->GetReplicaLocations()) {
      drive_infos += Format("\nT $0 P $1: $2", tablet->id(), uuid, replica.drive_info.ToString());
    }
  }
  ASSERT_TRUE(status.ok()) << status << drive_infos;
  // Responses sent while the master still lacked replica entries must not confirm the metadata,
  // or the tserver never resends it.
  ASSERT_GT(NumUnconfirmed(), num_unconfirmed_before_);

  // Caught up, so the responses confirm again and the tservers stop resending.
  ASSERT_OK(WaitFor([&]() {
    for (size_t i = 0; i < num_tablet_servers(); ++i) {
      if (LastConfirmed(i) != true) {
        return false;
      }
    }
    return true;
  }, 10s, "Waiting for every tserver's storage metadata to be confirmed"));
}

// Sends crafted TSHeartbeat requests from one registered tserver with the real tservers stopped,
// so only the fields set here reach the master.
class HeartbeatMetadataTest : public MasterHeartbeatITest {
 public:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_load_balancing) = false;
    MasterHeartbeatITest::SetUp();
    auto& catalog_mgr = ASSERT_RESULT(mini_cluster_->GetLeaderMiniMaster())->catalog_manager();
    tablets_ = ASSERT_RESULT(catalog_mgr.GetTableInfo(table_->id())->GetTablets());
    ASSERT_GE(tablets_.size(), 2);
    // Every tserver hosts every tablet at RF3 with 3 tservers.
    auto replicas = tablets_[0]->GetReplicaLocations();
    ASSERT_FALSE(replicas->empty());
    ts_uuid_ = replicas->begin()->first;
    ASSERT_TRUE(tablets_[1]->GetReplicaLocations()->contains(ts_uuid_));
    for (const auto& ts : catalog_mgr.GetAllLiveNotBlacklistedTServers()) {
      if (ts->permanent_uuid() == ts_uuid_) {
        ts_ = ts;
      }
    }
    ASSERT_TRUE(ts_);
    universe_uuid_ = ASSERT_RESULT(catalog_mgr.GetClusterConfig()).universe_uuid();
    ShutdownAllTServers(mini_cluster_.get());
    master_proxy_ = std::make_unique<master::MasterHeartbeatProxy>(
        proxy_cache_.get(), mini_cluster_->mini_master()->bound_rpc_addr());
  }

 protected:
  Result<master::TSHeartbeatResponsePB> SendHeartbeatForResponse(
      master::TSHeartbeatRequestPB* req) {
    *req->mutable_common() = MakeTSToMasterCommonPB(*ts_, ts_->latest_seqno());
    req->set_universe_uuid(universe_uuid_);
    master::TSHeartbeatResponsePB resp;
    rpc::RpcController rpc;
    RETURN_NOT_OK(master_proxy_->TSHeartbeat(*req, &resp, &rpc));
    SCHECK(!resp.has_error(), IllegalState, resp.error().ShortDebugString());
    return resp;
  }

  Status SendHeartbeat(master::TSHeartbeatRequestPB* req) {
    return ResultToStatus(SendHeartbeatForResponse(req));
  }

  void AddStorageMetadata(
      master::TSHeartbeatRequestPB* req, const TabletId& tablet_id, uint64_t sst_files_size) {
    auto* metadata = req->add_storage_metadata();
    metadata->set_tablet_id(tablet_id);
    metadata->set_sst_file_size(sst_files_size);
  }

  void AddFullCompactionStatus(
      master::TSHeartbeatRequestPB* req, const TabletId& tablet_id, uint64_t compaction_time) {
    auto* status = req->add_full_compaction_statuses();
    status->set_tablet_id(tablet_id);
    status->set_full_compaction_state(tablet::IDLE);
    status->set_last_full_compaction_time(compaction_time);
  }

  master::TabletReplica Replica(const master::TabletInfoPtr& tablet) {
    return tablet->GetReplicaLocations()->at(ts_uuid_);
  }

  static std::vector<TabletId> NotApplied(const master::TSHeartbeatResponsePB& resp) {
    return {resp.tablet_metadata_not_applied().begin(), resp.tablet_metadata_not_applied().end()};
  }

  master::TabletInfos tablets_;
  master::TSDescriptorPtr ts_;
  TabletServerId ts_uuid_;
  std::string universe_uuid_;
  std::unique_ptr<master::MasterHeartbeatProxy> master_proxy_;
};

// leader_info entries are applied on their own, not joined onto storage_metadata. The fixture
// makes the sending tserver the leader of led_ and a follower of followed_.
class HeartbeatLeaderInfoTest : public HeartbeatMetadataTest {
 public:
  void SetUp() override {
    HeartbeatMetadataTest::SetUp();
    led_ = tablets_[0];
    followed_ = tablets_[1];
    SetRole(led_, PeerRole::LEADER);
    SetRole(followed_, PeerRole::FOLLOWER);
    for (const auto& tablet : {led_, followed_}) {
      tablet->TEST_set_last_time_with_valid_leader(kLongAgo);
    }
  }

 protected:
  static constexpr MonoTime kLongAgo = MonoTime::kMin;
  static constexpr MicrosTime kMinuteMicros = 60 * 1000000ULL;

  void SetRole(const master::TabletInfoPtr& tablet, PeerRole role) {
    auto replicas = std::make_shared<master::TabletReplicaMap>(*tablet->GetReplicaLocations());
    for (auto& [uuid, replica] : *replicas) {
      replica.role = uuid == ts_uuid_ ? role : PeerRole::FOLLOWER;
    }
    tablet->SetReplicaLocations(replicas);
  }

  void AddLeaderInfo(
      master::TSHeartbeatRequestPB* req, const TabletId& tablet_id,
      consensus::LeaderLeaseStatus status, MicrosTime ht_lease_exp = 0) {
    auto* info = req->add_leader_info();
    info->set_tablet_id(tablet_id);
    info->set_leader_lease_status(status);
    if (ht_lease_exp != 0) {
      info->set_ht_lease_expiration(ht_lease_exp);
    }
  }

  MicrosTime NowMicros() {
    return CHECK_RESULT(mini_cluster_->GetLeaderMiniMaster())
        ->master()->clock()->Now().GetPhysicalValueMicros();
  }

  master::TabletLeaderLeaseInfo Lease(const master::TabletInfoPtr& tablet) {
    return Replica(tablet).leader_lease_info;
  }

  void AddTabletReport(
      master::TSHeartbeatRequestPB* req, const master::TabletInfoPtr& tablet,
      const consensus::ConsensusStatePB& cstate) {
    auto* report = req->mutable_tablet_report();
    report->set_is_incremental(true);
    report->set_sequence_number(ts_->latest_report_seqno() + 1);
    auto* updated = report->add_updated_tablets();
    updated->set_tablet_id(tablet->id());
    *updated->mutable_committed_consensus_state() = cstate;
    updated->set_state(tablet::RaftGroupStatePB::RUNNING);
    updated->set_tablet_data_state(tablet::TabletDataState::TABLET_DATA_READY);
  }

  // Reports a new term with the given leader, which makes the master rebuild the replica map.
  Status ReportNewTerm(const master::TabletInfoPtr& tablet, const std::string& leader_uuid) {
    auto cstate = tablet->LockForRead()->pb.committed_consensus_state();
    cstate.set_leader_uuid(leader_uuid);
    cstate.set_current_term(cstate.current_term() + 1);
    master::TSHeartbeatRequestPB req;
    AddTabletReport(&req, tablet, cstate);
    return SendHeartbeat(&req);
  }

  std::string OtherPeer(const master::TabletInfoPtr& tablet) {
    const auto cstate = tablet->LockForRead()->pb.committed_consensus_state();
    for (const auto& peer : cstate.config().peers()) {
      if (peer.permanent_uuid() != ts_uuid_) {
        return peer.permanent_uuid();
      }
    }
    return std::string();
  }

  master::TabletInfoPtr led_;
  master::TabletInfoPtr followed_;
};

// The master looks up the tablet report's tablets and the three metadata lists in one batch; each
// list indexes into that batch after the one before it. Unknown tablet ids are skipped without
// failing the heartbeat.
TEST_F(HeartbeatLeaderInfoTest, MetadataAppliedToItsOwnTablet) {
  const uint64_t kSstFilesSize = 12345;
  const uint64_t kCompactionTime = 0x1234567;
  const auto lease_exp = NowMicros() + kMinuteMicros;

  master::TSHeartbeatRequestPB req;
  AddTabletReport(&req, followed_, followed_->LockForRead()->pb.committed_consensus_state());
  AddStorageMetadata(&req, "unknown-tablet-1", kSstFilesSize);
  AddStorageMetadata(&req, followed_->id(), kSstFilesSize);
  AddLeaderInfo(&req, "unknown-tablet-2", consensus::LeaderLeaseStatus::HAS_LEASE, lease_exp);
  AddLeaderInfo(&req, led_->id(), consensus::LeaderLeaseStatus::HAS_LEASE, lease_exp);
  AddFullCompactionStatus(&req, led_->id(), kCompactionTime);
  AddFullCompactionStatus(&req, "unknown-tablet-3", kCompactionTime);
  ASSERT_OK(SendHeartbeat(&req));

  ASSERT_EQ(Replica(followed_).drive_info.sst_files_size, kSstFilesSize);
  ASSERT_NE(Replica(led_).drive_info.sst_files_size, kSstFilesSize);
  ASSERT_EQ(Lease(led_).ht_lease_expiration, lease_exp);
  ASSERT_EQ(Lease(followed_), master::TabletLeaderLeaseInfo{});
  ASSERT_EQ(
      Replica(led_).full_compaction_status.last_full_compaction_time.ToUint64(), kCompactionTime);
  ASSERT_NE(
      Replica(followed_).full_compaction_status.last_full_compaction_time.ToUint64(),
      kCompactionTime);
}

TEST_F(HeartbeatLeaderInfoTest, SkipProcessingTabletMetadataCoversAllLists) {
  const uint64_t kSstFilesSize = 12345;
  const uint64_t kCompactionTime = 0x1234567;

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_skip_processing_tablet_metadata) = true;
  master::TSHeartbeatRequestPB req;
  AddStorageMetadata(&req, led_->id(), kSstFilesSize);
  AddLeaderInfo(
      &req, led_->id(), consensus::LeaderLeaseStatus::HAS_LEASE, NowMicros() + kMinuteMicros);
  AddFullCompactionStatus(&req, led_->id(), kCompactionTime);
  ASSERT_OK(SendHeartbeat(&req));
  ASSERT_NE(Replica(led_).drive_info.sst_files_size, kSstFilesSize);
  ASSERT_EQ(Lease(led_), master::TabletLeaderLeaseInfo{});
  ASSERT_NE(
      Replica(led_).full_compaction_status.last_full_compaction_time.ToUint64(), kCompactionTime);

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_skip_processing_tablet_metadata) = false;
  ASSERT_OK(SendHeartbeat(&req));
  ASSERT_EQ(Replica(led_).drive_info.sst_files_size, kSstFilesSize);
  ASSERT_TRUE(Lease(led_).initialized);
  ASSERT_EQ(
      Replica(led_).full_compaction_status.last_full_compaction_time.ToUint64(), kCompactionTime);
}

// The tserver stops resending a tablet's storage metadata once a response confirms it was
// processed, so the bit must follow whether the master actually processed it.
TEST_F(HeartbeatLeaderInfoTest, TabletMetadataProcessedOnlyWhenProcessed) {
  const uint64_t kSstFilesSize = 12345;
  master::TSHeartbeatRequestPB req;
  AddStorageMetadata(&req, led_->id(), kSstFilesSize);

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_skip_processing_tablet_metadata) = true;
  ASSERT_FALSE(ASSERT_RESULT(SendHeartbeatForResponse(&req)).tablet_metadata_processed());
  ASSERT_NE(Replica(led_).drive_info.sst_files_size, kSstFilesSize);

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_skip_processing_tablet_metadata) = false;
  ASSERT_TRUE(ASSERT_RESULT(SendHeartbeatForResponse(&req)).tablet_metadata_processed());
  ASSERT_EQ(Replica(led_).drive_info.sst_files_size, kSstFilesSize);
}

// Storage metadata for a tablet the master holds no replica entry for yet (the tablet report that
// adds it has not arrived) is dropped, so the response must name that tablet as not applied.
TEST_F(HeartbeatLeaderInfoTest, TabletMetadataNotConfirmedWhenReplicaUnknown) {
  const uint64_t kSstFilesSize = 12345;
  auto replicas_with_ts = followed_->GetReplicaLocations();
  auto replicas_without_ts = std::make_shared<master::TabletReplicaMap>(*replicas_with_ts);
  ASSERT_EQ(replicas_without_ts->erase(ts_uuid_), 1);
  followed_->SetReplicaLocations(replicas_without_ts);

  master::TSHeartbeatRequestPB req;
  AddStorageMetadata(&req, led_->id(), kSstFilesSize);
  AddStorageMetadata(&req, followed_->id(), kSstFilesSize);
  auto resp = ASSERT_RESULT(SendHeartbeatForResponse(&req));
  ASSERT_TRUE(resp.tablet_metadata_processed());
  ASSERT_EQ(NotApplied(resp), std::vector<TabletId>{followed_->id()});
  ASSERT_EQ(Replica(led_).drive_info.sst_files_size, kSstFilesSize);
  ASSERT_FALSE(followed_->GetReplicaLocations()->contains(ts_uuid_));

  followed_->SetReplicaLocations(std::make_shared<master::TabletReplicaMap>(*replicas_with_ts));
  resp = ASSERT_RESULT(SendHeartbeatForResponse(&req));
  ASSERT_TRUE(resp.tablet_metadata_processed());
  ASSERT_TRUE(NotApplied(resp).empty());
  ASSERT_EQ(Replica(followed_).drive_info.sst_files_size, kSstFilesSize);
}

// Same for full_compaction_statuses, which the tserver sends on change too.
TEST_F(HeartbeatLeaderInfoTest, FullCompactionStatusNotConfirmedWhenReplicaUnknown) {
  const uint64_t kCompactionTime = 0x1234567;
  auto replicas_with_ts = followed_->GetReplicaLocations();
  auto replicas_without_ts = std::make_shared<master::TabletReplicaMap>(*replicas_with_ts);
  ASSERT_EQ(replicas_without_ts->erase(ts_uuid_), 1);
  followed_->SetReplicaLocations(replicas_without_ts);

  master::TSHeartbeatRequestPB req;
  AddFullCompactionStatus(&req, led_->id(), kCompactionTime);
  AddFullCompactionStatus(&req, followed_->id(), kCompactionTime);
  auto resp = ASSERT_RESULT(SendHeartbeatForResponse(&req));
  ASSERT_TRUE(resp.tablet_metadata_processed());
  ASSERT_EQ(NotApplied(resp), std::vector<TabletId>{followed_->id()});
  ASSERT_EQ(
      Replica(led_).full_compaction_status.last_full_compaction_time.ToUint64(), kCompactionTime);
  ASSERT_FALSE(followed_->GetReplicaLocations()->contains(ts_uuid_));

  followed_->SetReplicaLocations(std::make_shared<master::TabletReplicaMap>(*replicas_with_ts));
  resp = ASSERT_RESULT(SendHeartbeatForResponse(&req));
  ASSERT_TRUE(resp.tablet_metadata_processed());
  ASSERT_TRUE(NotApplied(resp).empty());
  ASSERT_EQ(
      Replica(followed_).full_compaction_status.last_full_compaction_time.ToUint64(),
      kCompactionTime);
}

// A tserver from before the on-change protocol sends every entry in every heartbeat and does not
// read tablet_metadata_processed or tablet_metadata_not_applied. The master keeps no state about
// what it confirmed, so it applies each heartbeat as it comes.
TEST_F(HeartbeatLeaderInfoTest, TabletMetadataAppliedWhenResponseIgnored) {
  auto replicas_with_ts = followed_->GetReplicaLocations();
  auto replicas_without_ts = std::make_shared<master::TabletReplicaMap>(*replicas_with_ts);
  ASSERT_EQ(replicas_without_ts->erase(ts_uuid_), 1);
  followed_->SetReplicaLocations(replicas_without_ts);

  // Same entries each time, with new values; nothing depends on the earlier responses.
  for (uint64_t value : {1000, 2000, 3000}) {
    if (value == 2000) {
      followed_->SetReplicaLocations(
          std::make_shared<master::TabletReplicaMap>(*replicas_with_ts));
    }
    master::TSHeartbeatRequestPB req;
    AddStorageMetadata(&req, led_->id(), value);
    AddStorageMetadata(&req, followed_->id(), value);
    AddFullCompactionStatus(&req, led_->id(), value);
    AddFullCompactionStatus(&req, followed_->id(), value);
    ASSERT_OK(SendHeartbeat(&req));

    ASSERT_EQ(Replica(led_).drive_info.sst_files_size, value);
    ASSERT_EQ(Replica(led_).full_compaction_status.last_full_compaction_time.ToUint64(), value);
    if (value >= 2000) {
      ASSERT_EQ(Replica(followed_).drive_info.sst_files_size, value);
      ASSERT_EQ(
          Replica(followed_).full_compaction_status.last_full_compaction_time.ToUint64(), value);
    }
  }
}

TEST_F(HeartbeatLeaderInfoTest, LeaderInfoAppliedWithoutStorageMetadata) {
  const auto lease_exp = NowMicros() + kMinuteMicros;
  master::TSHeartbeatRequestPB req;
  AddLeaderInfo(&req, "unknown-tablet", consensus::LeaderLeaseStatus::HAS_LEASE, lease_exp);
  AddLeaderInfo(&req, led_->id(), consensus::LeaderLeaseStatus::HAS_LEASE, lease_exp);
  AddLeaderInfo(&req, followed_->id(), consensus::LeaderLeaseStatus::HAS_LEASE, lease_exp);
  ASSERT_OK(SendHeartbeat(&req));

  auto lease = Lease(led_);
  ASSERT_TRUE(lease.initialized);
  ASSERT_EQ(lease.leader_lease_status, consensus::LeaderLeaseStatus::HAS_LEASE);
  ASSERT_EQ(lease.ht_lease_expiration, lease_exp);
  ASSERT_GT(led_->last_time_with_valid_leader(), kLongAgo);

  // The entry from a follower leaves its replica and the tablet's leader time untouched.
  ASSERT_EQ(Lease(followed_), master::TabletLeaderLeaseInfo{});
  ASSERT_EQ(followed_->last_time_with_valid_leader(), kLongAgo);

  // An entry from a tserver that is not a replica of the tablet is ignored.
  auto replicas = std::make_shared<master::TabletReplicaMap>(*followed_->GetReplicaLocations());
  replicas->erase(ts_uuid_);
  followed_->SetReplicaLocations(replicas);
  req.Clear();
  AddLeaderInfo(&req, followed_->id(), consensus::LeaderLeaseStatus::HAS_LEASE, lease_exp);
  ASSERT_OK(SendHeartbeat(&req));
  ASSERT_EQ(followed_->GetReplicaLocations(), replicas);
}

TEST_F(HeartbeatLeaderInfoTest, HeartbeatsWithoutLeaseAreCounted) {
  master::TSHeartbeatRequestPB req;
  AddLeaderInfo(&req, led_->id(), consensus::LeaderLeaseStatus::NO_MAJORITY_REPLICATED_LEASE);
  ASSERT_OK(SendHeartbeat(&req));
  ASSERT_OK(SendHeartbeat(&req));

  auto lease = Lease(led_);
  ASSERT_TRUE(lease.initialized);
  ASSERT_EQ(lease.leader_lease_status, consensus::LeaderLeaseStatus::NO_MAJORITY_REPLICATED_LEASE);
  ASSERT_EQ(lease.heartbeats_without_leader_lease, 2u);
  ASSERT_EQ(lease.ht_lease_expiration, 0u);
  ASSERT_EQ(led_->last_time_with_valid_leader(), kLongAgo);

  req.Clear();
  AddLeaderInfo(&req, led_->id(), consensus::LeaderLeaseStatus::HAS_LEASE, NowMicros());
  ASSERT_OK(SendHeartbeat(&req));
  ASSERT_EQ(Lease(led_).heartbeats_without_leader_lease, 0u);
}

TEST_F(HeartbeatLeaderInfoTest, LeaseExpirationRules) {
  // Expired for longer than the flag allows: reported, but not a valid leader.
  const auto too_old =
      NowMicros() - FLAGS_maximum_tablet_leader_lease_expired_secs * 1000000ULL - kMinuteMicros;
  master::TSHeartbeatRequestPB req;
  AddLeaderInfo(&req, led_->id(), consensus::LeaderLeaseStatus::HAS_LEASE, too_old);
  ASSERT_OK(SendHeartbeat(&req));
  ASSERT_EQ(Lease(led_).leader_lease_status, consensus::LeaderLeaseStatus::HAS_LEASE);
  ASSERT_EQ(Lease(led_).ht_lease_expiration, 0u);
  ASSERT_EQ(led_->last_time_with_valid_leader(), kLongAgo);

  // A lease expiring earlier than the one already recorded does not move anything.
  const auto lease_exp = NowMicros() + kMinuteMicros;
  req.Clear();
  AddLeaderInfo(&req, led_->id(), consensus::LeaderLeaseStatus::HAS_LEASE, lease_exp);
  ASSERT_OK(SendHeartbeat(&req));
  ASSERT_EQ(Lease(led_).ht_lease_expiration, lease_exp);
  led_->TEST_set_last_time_with_valid_leader(kLongAgo);
  req.Clear();
  AddLeaderInfo(&req, led_->id(), consensus::LeaderLeaseStatus::HAS_LEASE, lease_exp - 1);
  ASSERT_OK(SendHeartbeat(&req));
  ASSERT_EQ(Lease(led_).ht_lease_expiration, lease_exp);
  ASSERT_EQ(led_->last_time_with_valid_leader(), kLongAgo);

  // An RF1 leader reports an infinite lease; once the tablet grows past RF1 the first finite
  // lease is lower than that and is still accepted.
  req.Clear();
  AddLeaderInfo(
      &req, led_->id(), consensus::LeaderLeaseStatus::HAS_LEASE,
      consensus::kInfiniteHybridTimeLeaseExpiration);
  ASSERT_OK(SendHeartbeat(&req));
  ASSERT_EQ(Lease(led_).ht_lease_expiration, consensus::kInfiniteHybridTimeLeaseExpiration);
  led_->TEST_set_last_time_with_valid_leader(kLongAgo);
  req.Clear();
  AddLeaderInfo(&req, led_->id(), consensus::LeaderLeaseStatus::HAS_LEASE, lease_exp);
  ASSERT_OK(SendHeartbeat(&req));
  ASSERT_EQ(Lease(led_).ht_lease_expiration, lease_exp);
  ASSERT_GT(led_->last_time_with_valid_leader(), kLongAgo);
}

// The replica map is copied only when an entry actually changes, so a repeated heartbeat
// leaves the same map in place.
TEST_F(HeartbeatLeaderInfoTest, ReplicaMapCopiedOnlyOnChange) {
  master::TSHeartbeatRequestPB req;
  AddStorageMetadata(&req, led_->id(), 12345);
  AddLeaderInfo(
      &req, led_->id(), consensus::LeaderLeaseStatus::HAS_LEASE, NowMicros() + kMinuteMicros);
  AddFullCompactionStatus(&req, led_->id(), 0x1234567);
  const auto before = led_->GetReplicaLocations();
  ASSERT_OK(SendHeartbeat(&req));
  const auto after_first = led_->GetReplicaLocations();
  ASSERT_NE(after_first, before);
  ASSERT_OK(SendHeartbeat(&req));
  ASSERT_EQ(led_->GetReplicaLocations(), after_first);

  // The same holds for a heartbeat carrying only an unchanged leader_info entry.
  master::TSHeartbeatRequestPB leader_only;
  *leader_only.add_leader_info() = req.leader_info(0);
  ASSERT_OK(SendHeartbeat(&leader_only));
  ASSERT_EQ(led_->GetReplicaLocations(), after_first);
}

// A consensus-state change that keeps the leader rebuilds the replica map without losing its
// lease state.
TEST_F(HeartbeatLeaderInfoTest, LeaseKeptWhenLeaderStaysAcrossRebuild) {
  const auto lease_exp = NowMicros() + kMinuteMicros;
  master::TSHeartbeatRequestPB req;
  AddLeaderInfo(&req, led_->id(), consensus::LeaderLeaseStatus::HAS_LEASE, lease_exp);
  ASSERT_OK(SendHeartbeat(&req));
  const auto lease = Lease(led_);
  ASSERT_EQ(lease.ht_lease_expiration, lease_exp);

  const auto before = led_->GetReplicaLocations();
  ASSERT_OK(ReportNewTerm(led_, ts_uuid_));
  ASSERT_NE(led_->GetReplicaLocations(), before);
  ASSERT_EQ(Replica(led_).role, PeerRole::LEADER);
  ASSERT_EQ(Lease(led_), lease);
}

// Followers no longer send leader_info, so the lease state of a replica that stops being the
// leader is reset when the replica map is rebuilt from a consensus state change.
TEST_F(HeartbeatLeaderInfoTest, LeaseResetWhenLeadershipMoves) {
  master::TSHeartbeatRequestPB req;
  AddLeaderInfo(
      &req, led_->id(), consensus::LeaderLeaseStatus::HAS_LEASE, NowMicros() + kMinuteMicros);
  ASSERT_OK(SendHeartbeat(&req));
  ASSERT_TRUE(Lease(led_).initialized);

  const auto new_leader = OtherPeer(led_);
  ASSERT_FALSE(new_leader.empty());
  ASSERT_OK(ReportNewTerm(led_, new_leader));

  ASSERT_EQ(Replica(led_).role, PeerRole::FOLLOWER);
  ASSERT_EQ(Lease(led_), master::TabletLeaderLeaseInfo{});
  ASSERT_EQ(led_->GetReplicaLocations()->at(new_leader).role, PeerRole::LEADER);
}

// A tablet report that changes only the role does not rebuild the replica map. The lease state
// of a replica that stops being the leader is reset on that path too.
TEST_F(HeartbeatLeaderInfoTest, LeaseResetWhenLeaderStepsDown) {
  master::TSHeartbeatRequestPB req;
  AddLeaderInfo(
      &req, led_->id(), consensus::LeaderLeaseStatus::HAS_LEASE, NowMicros() + kMinuteMicros);
  ASSERT_OK(SendHeartbeat(&req));
  ASSERT_TRUE(Lease(led_).initialized);

  // The next term, with no leader yet.
  auto cstate = led_->LockForRead()->pb.committed_consensus_state();
  cstate.clear_leader_uuid();
  cstate.set_current_term(cstate.current_term() + 1);
  master::TSHeartbeatRequestPB report_req;
  AddTabletReport(&report_req, led_, cstate);
  ASSERT_OK(SendHeartbeat(&report_req));

  ASSERT_EQ(Replica(led_).role, PeerRole::FOLLOWER);
  ASSERT_EQ(Lease(led_), master::TabletLeaderLeaseInfo{});
}

// The tserver sends a full compaction status only when it changes, so the master must keep the
// stored status across a tablet report that changes only the role.
TEST_F(HeartbeatLeaderInfoTest, FullCompactionStatusKeptAcrossRoleChange) {
  const uint64_t kCompactionTime = 0x1234567;
  master::TSHeartbeatRequestPB req;
  AddFullCompactionStatus(&req, led_->id(), kCompactionTime);
  ASSERT_OK(SendHeartbeat(&req));
  const auto status = Replica(led_).full_compaction_status;
  ASSERT_EQ(status.full_compaction_state, tablet::IDLE);

  // The next term, with no leader yet.
  auto cstate = led_->LockForRead()->pb.committed_consensus_state();
  cstate.clear_leader_uuid();
  cstate.set_current_term(cstate.current_term() + 1);
  master::TSHeartbeatRequestPB report_req;
  AddTabletReport(&report_req, led_, cstate);
  ASSERT_OK(SendHeartbeat(&report_req));

  ASSERT_EQ(Replica(led_).role, PeerRole::FOLLOWER);
  ASSERT_EQ(Replica(led_).full_compaction_status, status);
}

// Same for a tablet report that rebuilds the replica map.
TEST_F(HeartbeatLeaderInfoTest, FullCompactionStatusKeptAcrossRebuild) {
  const uint64_t kCompactionTime = 0x1234567;
  master::TSHeartbeatRequestPB req;
  AddFullCompactionStatus(&req, led_->id(), kCompactionTime);
  ASSERT_OK(SendHeartbeat(&req));
  const auto status = Replica(led_).full_compaction_status;
  ASSERT_EQ(status.full_compaction_state, tablet::IDLE);

  const auto before = led_->GetReplicaLocations();
  ASSERT_OK(ReportNewTerm(led_, ts_uuid_));
  ASSERT_NE(led_->GetReplicaLocations(), before);
  ASSERT_EQ(Replica(led_).full_compaction_status, status);
}

// Live tservers: leader_info travels in real heartbeats and the master's lease state follows a
// real leadership move. Five tservers at RF3, so no tserver hosts every tablet.
class HeartbeatLeaderInfoLiveTest : public MasterHeartbeatITest {
 public:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_load_balancing) = false;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_tserver_heartbeat_metrics_interval_ms) = 500;
    MasterHeartbeatITest::SetUp();
  }

  size_t num_tablet_servers() override { return 5; }

 protected:
  // One leader holding an initialized HAS_LEASE entry, every other replica at the default.
  static bool LeaseStateConsistent(const master::TabletInfoPtr& tablet) {
    size_t leaders = 0;
    for (const auto& [uuid, replica] : *tablet->GetReplicaLocations()) {
      const auto& lease = replica.leader_lease_info;
      if (replica.role == PeerRole::LEADER) {
        ++leaders;
        if (!lease.initialized ||
            lease.leader_lease_status != consensus::LeaderLeaseStatus::HAS_LEASE ||
            lease.ht_lease_expiration == 0 || lease.heartbeats_without_leader_lease != 0) {
          return false;
        }
      } else if (lease != master::TabletLeaderLeaseInfo{}) {
        return false;
      }
    }
    return leaders == 1;
  }

  static bool AllLeaseStatesConsistent(const master::TabletInfos& tablets) {
    return std::all_of(tablets.begin(), tablets.end(), LeaseStateConsistent);
  }
};

TEST_F(HeartbeatLeaderInfoLiveTest, LeaseFollowsLeadership) {
  const auto kTimeout = MonoDelta::FromSeconds(60 * kTimeMultiplier);
  auto& catalog_mgr = ASSERT_RESULT(mini_cluster_->GetLeaderMiniMaster())->catalog_manager();
  auto tablets = ASSERT_RESULT(catalog_mgr.GetTableInfo(table_->id())->GetTablets());
  ASSERT_OK(WaitFor(
      [&] { return AllLeaseStatesConsistent(tablets); }, kTimeout,
      "Every leader reports a lease, no follower holds one"));

  auto tablet = tablets[0];
  TabletServerId old_leader, new_leader;
  for (const auto& [uuid, replica] : *tablet->GetReplicaLocations()) {
    if (replica.role == PeerRole::LEADER) {
      old_leader = uuid;
    } else if (new_leader.empty()) {
      new_leader = uuid;
    }
  }
  ASSERT_FALSE(old_leader.empty());
  ASSERT_FALSE(new_leader.empty());
  // The master logs the fields that changed, not the whole consensus state.
  RegexWaiterLogSink change_logged(Format(
      ".*Tablet $0 consensus state change from \\S+: .*leader \\S+ -> $1.*", tablet->id(),
      new_leader));
  ASSERT_OK(TransferLeadership(mini_cluster_.get(), tablet->id(), new_leader, kTimeout));

  ASSERT_OK(WaitFor(
      [&] {
        auto replicas = tablet->GetReplicaLocations();
        return replicas->at(old_leader).role == PeerRole::FOLLOWER &&
               replicas->at(new_leader).role == PeerRole::LEADER &&
               AllLeaseStatesConsistent(tablets);
      },
      kTimeout, "Lease moved from the old leader to the new one"));
  ASSERT_OK(change_logged.WaitFor(kTimeout));
}

// The tserver sends leader_info only for the tablets that it leads. That is correct only while
// the master ignores leader_info from a tserver that it does not hold as the tablet's leader.
TEST_F(HeartbeatMetadataTest, LeaderInfoFromNonLeaderIgnored) {
  const auto& tablet = tablets_[0];
  const auto leader_uuid = ASSERT_RESULT(tablet->GetLeader())->permanent_uuid();
  // Send as a tserver that the master does not hold as the leader of the tablet.
  for (const auto& [uuid, replica] : *tablet->GetReplicaLocations()) {
    if (uuid != leader_uuid) {
      ts_uuid_ = uuid;
      ts_ = replica.ts_desc.lock();
      break;
    }
  }
  ASSERT_NE(ts_uuid_, leader_uuid);
  ASSERT_TRUE(ts_);

  master::TSHeartbeatRequestPB with_leader_info;
  AddStorageMetadata(&with_leader_info, tablet->id(), 1);
  auto* leader_info = with_leader_info.add_leader_info();
  leader_info->set_tablet_id(tablet->id());
  leader_info->set_leader_lease_status(consensus::LeaderLeaseStatus::NO_MAJORITY_REPLICATED_LEASE);
  ASSERT_OK(SendHeartbeat(&with_leader_info));
  ASSERT_EQ(Replica(tablet).drive_info.sst_files_size, 1ULL);
  const auto lease_info = Replica(tablet).leader_lease_info;

  master::TSHeartbeatRequestPB without_leader_info;
  AddStorageMetadata(&without_leader_info, tablet->id(), 2);
  ASSERT_OK(SendHeartbeat(&without_leader_info));
  ASSERT_EQ(Replica(tablet).drive_info.sst_files_size, 2ULL);
  ASSERT_EQ(Replica(tablet).leader_lease_info.ToString(), lease_info.ToString());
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

namespace {

std::vector<std::string> SortedUuids(const master::TServerListUpdatePB& update) {
  std::vector<std::string> uuids;
  for (const auto& entry : update.tservers()) {
    uuids.push_back(entry.instance().permanent_uuid());
  }
  std::ranges::sort(uuids);
  return uuids;
}

std::vector<std::string> SortedUuids(const std::vector<master::TSInformationPB>& infos) {
  std::vector<std::string> uuids;
  for (const auto& info : infos) {
    uuids.push_back(info.tserver_instance().permanent_uuid());
  }
  std::ranges::sort(uuids);
  return uuids;
}

std::vector<std::string> RunningTServerUuids(MiniCluster& cluster) {
  std::vector<std::string> uuids;
  for (const auto& ts : cluster.mini_tablet_servers()) {
    if (ts->is_started()) {
      uuids.push_back(ts->server()->permanent_uuid());
    }
  }
  std::ranges::sort(uuids);
  return uuids;
}

// Waits until every running tserver has applied the master's tserver list at 'version' or later.
Status WaitForTServerListVersion(MiniCluster& cluster, uint64_t version) {
  return WaitFor(
      [&]() -> Result<bool> {
        for (const auto& ts : cluster.mini_tablet_servers()) {
          if (ts->is_started() && ts->server()->tserver_list_version() < version) {
            return false;
          }
        }
        return true;
      },
      10s * kTimeMultiplier, Format("Wait for tservers to reach tserver list version $0", version));
}

void CheckLiveTServers(MiniCluster& cluster, const std::vector<std::string>& expected_uuids) {
  for (const auto& ts : cluster.mini_tablet_servers()) {
    if (!ts->is_started()) {
      continue;
    }
    std::vector<master::TSInformationPB> live;
    ASSERT_OK(ts->server()->GetLiveTServers(&live));
    ASSERT_EQ(SortedUuids(live), expected_uuids) << ts->server()->permanent_uuid();
  }
}

}  // namespace

TEST_F(MasterHeartbeatITest, TServerListFullAndEmptyDelta) {
  auto& ts_manager = ASSERT_RESULT(mini_cluster_->GetLeaderMiniMaster())->ts_manager();

  master::TServerListUpdatePB full;
  ts_manager.FillTServerListUpdate(/*since_version=*/0, &full);
  ASSERT_TRUE(full.full());
  ASSERT_NE(full.version(), 0);
  ASSERT_EQ(SortedUuids(full), RunningTServerUuids(*mini_cluster_));
  ASSERT_EQ(full.removed_size(), 0);
  for (const auto& entry : full.tservers()) {
    ASSERT_TRUE(entry.alive());
    ASSERT_TRUE(entry.has_registration());
    ASSERT_GT(entry.registration().common().private_rpc_addresses_size(), 0);
  }

  master::TServerListUpdatePB delta;
  ts_manager.FillTServerListUpdate(full.version(), &delta);
  ASSERT_FALSE(delta.full());
  ASSERT_EQ(delta.version(), full.version());
  ASSERT_EQ(delta.tservers_size(), 0);
  ASSERT_EQ(delta.removed_size(), 0);

  ASSERT_OK(WaitForTServerListVersion(*mini_cluster_, full.version()));
  ASSERT_NO_FATALS(CheckLiveTServers(*mini_cluster_, RunningTServerUuids(*mini_cluster_)));
}

TEST_F(MasterHeartbeatITest, TServerListDeltaOnAdd) {
  auto& ts_manager = ASSERT_RESULT(mini_cluster_->GetLeaderMiniMaster())->ts_manager();
  master::TServerListUpdatePB before;
  ts_manager.FillTServerListUpdate(/*since_version=*/0, &before);

  ASSERT_OK(mini_cluster_->AddTabletServer());
  ASSERT_OK(mini_cluster_->WaitForTabletServerCount(4));
  const auto new_uuid = mini_cluster_->mini_tablet_server(3)->server()->permanent_uuid();

  master::TServerListUpdatePB delta;
  ts_manager.FillTServerListUpdate(before.version(), &delta);
  ASSERT_FALSE(delta.full());
  ASSERT_GT(delta.version(), before.version());
  ASSERT_EQ(SortedUuids(delta), std::vector<std::string>{new_uuid});
  ASSERT_TRUE(delta.tservers(0).alive());
  ASSERT_EQ(delta.removed_size(), 0);

  ASSERT_OK(WaitForTServerListVersion(*mini_cluster_, delta.version()));
  ASSERT_NO_FATALS(CheckLiveTServers(*mini_cluster_, RunningTServerUuids(*mini_cluster_)));

  // A re-provisioned node registers on the same address with a new uuid and a higher sequence
  // number, replacing the old descriptor.
  auto* new_ts = mini_cluster_->mini_tablet_server(3);
  const auto old_instance = new_ts->server()->instance_pb();
  master::TSHeartbeatRequestPB req;
  ASSERT_OK(new_ts->server()->GetRegistration(req.mutable_registration()->mutable_common()));
  new_ts->Shutdown();
  const std::string replacement_uuid = "replacement_uuid";
  req.mutable_common()->mutable_ts_instance()->set_permanent_uuid(replacement_uuid);
  req.mutable_common()->mutable_ts_instance()->set_instance_seqno(
      old_instance.instance_seqno() + 1);
  auto* leader = ASSERT_RESULT(mini_cluster_->GetLeaderMiniMaster());
  req.set_universe_uuid(
      ASSERT_RESULT(leader->catalog_manager().GetClusterConfig()).universe_uuid());
  master::TSHeartbeatResponsePB resp;
  rpc::RpcController rpc;
  master::MasterHeartbeatProxy master_proxy(proxy_cache_.get(), leader->bound_rpc_addr());
  ASSERT_OK(master_proxy.TSHeartbeat(req, &resp, &rpc));
  ASSERT_FALSE(resp.has_error()) << resp.ShortDebugString();

  master::TServerListUpdatePB replaced;
  ts_manager.FillTServerListUpdate(delta.version(), &replaced);
  ASSERT_FALSE(replaced.full());
  ASSERT_GT(replaced.version(), delta.version());
  ASSERT_EQ(SortedUuids(replaced), std::vector<std::string>{replacement_uuid});
  ASSERT_TRUE(replaced.tservers(0).alive());
  ASSERT_EQ(replaced.removed_size(), 1);
  ASSERT_EQ(replaced.removed(0), new_uuid);

  ASSERT_OK(WaitForTServerListVersion(*mini_cluster_, replaced.version()));
  auto expected = RunningTServerUuids(*mini_cluster_);
  expected.push_back(replacement_uuid);
  std::ranges::sort(expected);
  ASSERT_NO_FATALS(CheckLiveTServers(*mini_cluster_, expected));
}

TEST_F(MasterHeartbeatITest, TServerListDeltaAfterSameTermReload) {
  auto* leader = ASSERT_RESULT(mini_cluster_->GetLeaderMiniMaster());
  auto& ts_manager = leader->ts_manager();
  master::TServerListUpdatePB before;
  ts_manager.FillTServerListUpdate(/*since_version=*/0, &before);
  ASSERT_OK(WaitForTServerListVersion(*mini_cluster_, before.version()));

  // Reload the tserver registry under the unchanged leader term, as restoring the initial sys
  // catalog snapshot does.
  master::SysCatalogLoadingState state(
      leader->master()->catalog_manager()->GetLeaderEpochInternal());
  ASSERT_OK(ts_manager.RunLoader(
      leader->master()->MakeCloudInfoPB(), &leader->master()->proxy_cache(), state));
  // Every tserver takes its one full list after the reload before anything else changes.
  master::TServerListUpdatePB reloaded;
  ts_manager.FillTServerListUpdate(/*since_version=*/0, &reloaded);
  ASSERT_OK(WaitForTServerListVersion(*mini_cluster_, reloaded.version()));

  ASSERT_OK(mini_cluster_->AddTabletServer());
  ASSERT_OK(mini_cluster_->WaitForTabletServerCount(4));
  const auto new_uuid = mini_cluster_->mini_tablet_server(3)->server()->permanent_uuid();

  master::TServerListUpdatePB delta;
  ts_manager.FillTServerListUpdate(reloaded.version(), &delta);
  ASSERT_FALSE(delta.full());
  ASSERT_GT(delta.version(), reloaded.version());
  ASSERT_EQ(SortedUuids(delta), std::vector<std::string>{new_uuid});
  ASSERT_EQ(delta.removed_size(), 0);

  ASSERT_OK(WaitForTServerListVersion(*mini_cluster_, delta.version()));
  ASSERT_NO_FATALS(CheckLiveTServers(*mini_cluster_, RunningTServerUuids(*mini_cluster_)));
}

// A PITR restore reloads the tserver registry under the same leader term; a tserver cut off
// across the restore must still get a full list afterwards.
TEST_F(MasterHeartbeatITest, TServerListAfterPitrRestore) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_load_balancing) = false;
  auto& ts_manager = ASSERT_RESULT(mini_cluster_->GetLeaderMiniMaster())->ts_manager();
  client::SnapshotTestUtil snapshot_util(*mini_cluster_, client_->proxy_cache());
  const auto schedule_id = ASSERT_RESULT(snapshot_util.CreateSchedule(
      table_, table_name().namespace_type(), table_name().namespace_name(),
      client::WaitSnapshot::kFalse));
  const auto snapshot = ASSERT_RESULT(snapshot_util.WaitScheduleSnapshot(schedule_id));

  // The version held by a tserver that loses contact with the master here.
  master::TServerListUpdatePB before;
  ts_manager.FillTServerListUpdate(/*since_version=*/0, &before);
  ASSERT_OK(WaitForTServerListVersion(*mini_cluster_, before.version()));
  const auto counter_before = static_cast<uint32_t>(before.version());
  const auto counter = [&ts_manager]() {
    master::TServerListUpdatePB current;
    ts_manager.FillTServerListUpdate(/*since_version=*/0, &current);
    return static_cast<uint32_t>(current.version());
  };

  ASSERT_OK(snapshot_util.RestoreSnapshotSchedule(
      schedule_id, HybridTime(snapshot.entry().snapshot_hybrid_time())));
  ASSERT_OK(WaitFor(
      [&]() { return counter() != counter_before; }, 30s * kTimeMultiplier,
      "Wait for the restore to reload the tserver registry"));

  // Tservers registering after the restore move the counter past the cut-off version.
  std::vector<std::string> added;
  do {
    ASSERT_OK(mini_cluster_->AddTabletServer());
    added.push_back(mini_cluster_->mini_tablet_servers().back()->server()->permanent_uuid());
    ASSERT_OK(mini_cluster_->WaitForTabletServerCount(3 + added.size()));
  } while (counter() <= counter_before);

  // The cut-off tserver reconnects with its pre-restore version: a delta from the reloaded
  // registry would skip the tservers added since, so it must get the full list.
  master::TServerListUpdatePB after;
  ts_manager.FillTServerListUpdate(before.version(), &after);
  ASSERT_TRUE(after.full()) << after.ShortDebugString();
  const auto listed = SortedUuids(after);
  for (const auto& uuid : added) {
    ASSERT_TRUE(std::ranges::binary_search(listed, uuid))
        << uuid << " missing from " << after.ShortDebugString();
  }
}

TEST_F(MasterHeartbeatITest, TServerListCounterRestart) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_load_balancing) = false;
  auto& ts_manager = ASSERT_RESULT(mini_cluster_->GetLeaderMiniMaster())->ts_manager();
  // Past the restart point, so the next stamp restarts the counter instead of wrapping it.
  ts_manager.TEST_SetTServerListCounter(std::numeric_limits<uint32_t>::max() - 1);
  master::TServerListUpdatePB before;
  ts_manager.FillTServerListUpdate(/*since_version=*/0, &before);
  ASSERT_OK(WaitForTServerListVersion(*mini_cluster_, before.version()));

  ASSERT_OK(mini_cluster_->AddTabletServer());
  ASSERT_OK(mini_cluster_->WaitForTabletServerCount(4));

  // A version from before the restart is ahead of the master's and gets the full list under the
  // same term.
  master::TServerListUpdatePB after;
  ts_manager.FillTServerListUpdate(before.version(), &after);
  ASSERT_TRUE(after.full()) << after.ShortDebugString();
  ASSERT_EQ(after.version() >> 32, before.version() >> 32);
  ASSERT_LT(static_cast<uint32_t>(after.version()), static_cast<uint32_t>(before.version()));
  ASSERT_EQ(SortedUuids(after), RunningTServerUuids(*mini_cluster_));

  // From the restarted version on, deltas resume and nothing stale is re-sent.
  master::TServerListUpdatePB delta;
  ts_manager.FillTServerListUpdate(after.version(), &delta);
  ASSERT_FALSE(delta.full()) << delta.ShortDebugString();
  ASSERT_EQ(delta.tservers_size(), 0) << delta.ShortDebugString();
  ASSERT_EQ(delta.removed_size(), 0) << delta.ShortDebugString();

  const auto expected = RunningTServerUuids(*mini_cluster_);
  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        for (const auto& ts : mini_cluster_->mini_tablet_servers()) {
          std::vector<master::TSInformationPB> live;
          RETURN_NOT_OK(ts->server()->GetLiveTServers(&live));
          if (SortedUuids(live) != expected) {
            return false;
          }
        }
        return true;
      },
      10s * kTimeMultiplier, "Wait for tservers to take the list across the counter restart"));
}

TEST_F(MasterHeartbeatITest, TServerListNoDeltaOnLeaseLoss) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_load_balancing) = false;
  auto& ts_manager = ASSERT_RESULT(mini_cluster_->GetLeaderMiniMaster())->ts_manager();
  const auto version = [&ts_manager]() {
    master::TServerListUpdatePB update;
    ts_manager.FillTServerListUpdate(/*since_version=*/0, &update);
    return update.version();
  };

  // Losing the lease changes nothing tservers see, so it must not bump the version, whichever
  // of the two timeouts fires first.
  for (const bool lease_first : {true, false}) {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_tserver_unresponsive_timeout_ms) =
        lease_first ? 8000 : 3000;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_xcluster_guarded_lease_duration_ms) =
        lease_first ? 3000 : 8000;
    ASSERT_OK(mini_cluster_->AddTabletServer());
    auto* new_ts = mini_cluster_->mini_tablet_server(mini_cluster_->num_tablet_servers() - 1);
    // WaitForTabletServerCount walks every mini tserver, including the one shut down last round.
    master::TSDescriptorPtr new_desc;
    ASSERT_OK(WaitFor(
        [&]() -> Result<bool> {
          auto desc = ts_manager.LookupTS(new_ts->server()->instance_pb());
          if (!desc.ok()) {
            return false;
          }
          new_desc = *desc;
          return new_desc->IsLive();
        },
        30s * kTimeMultiplier, "Wait for the added tserver to register"));
    const auto before = version();

    new_ts->Shutdown();
    if (lease_first) {
      ASSERT_OK(WaitFor(
          [&]() -> Result<bool> { return !new_desc->MaybeHasXClusterGuardedLease(); },
          30s * kTimeMultiplier, "Wait for tserver to lose its lease"));
      ASSERT_EQ(version(), before);
      ASSERT_OK(WaitFor(
          [&]() -> Result<bool> { return !new_desc->IsLive(); }, 30s * kTimeMultiplier,
          "Wait for tserver to become unresponsive"));
      ASSERT_GT(version(), before);
    } else {
      ASSERT_OK(WaitFor(
          [&]() -> Result<bool> { return !new_desc->IsLive(); }, 30s * kTimeMultiplier,
          "Wait for tserver to become unresponsive"));
      const auto unresponsive = version();
      ASSERT_GT(unresponsive, before);
      ASSERT_OK(WaitFor(
          [&]() -> Result<bool> { return !new_desc->MaybeHasXClusterGuardedLease(); },
          30s * kTimeMultiplier, "Wait for tserver to lose its lease"));
      ASSERT_EQ(version(), unresponsive);
    }
  }
}

TEST_F(MasterHeartbeatITest, TServerListDeltaOnUnresponsiveAndRemove) {
  // The added tserver must host no tablets and lose its xCluster-guarded lease to be removable.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_load_balancing) = false;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tserver_unresponsive_timeout_ms) = 3000;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_xcluster_guarded_lease_duration_ms) = 3000;

  // Two tservers go down together, so one unresponsive pass flips both.
  ASSERT_OK(mini_cluster_->AddTabletServer());
  ASSERT_OK(mini_cluster_->AddTabletServer());
  ASSERT_OK(mini_cluster_->WaitForTabletServerCount(5));
  std::vector<tserver::MiniTabletServer*> new_tss = {
      mini_cluster_->mini_tablet_server(3), mini_cluster_->mini_tablet_server(4)};
  std::vector<std::string> new_uuids;
  std::vector<HostPort> new_hps;
  for (auto* ts : new_tss) {
    new_uuids.push_back(ts->server()->permanent_uuid());
    new_hps.push_back(HostPort(ts->bound_rpc_addr()));
  }
  std::ranges::sort(new_uuids);

  auto* leader = ASSERT_RESULT(mini_cluster_->GetLeaderMiniMaster());
  auto& ts_manager = leader->ts_manager();
  std::vector<master::TSDescriptorPtr> new_descs;
  for (auto* ts : new_tss) {
    new_descs.push_back(ASSERT_RESULT(ts_manager.LookupTS(ts->server()->instance_pb())));
  }
  master::TServerListUpdatePB before;
  ts_manager.FillTServerListUpdate(/*since_version=*/0, &before);
  ASSERT_OK(WaitForTServerListVersion(*mini_cluster_, before.version()));

  for (auto* ts : new_tss) {
    ts->Shutdown();
  }
  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        return std::ranges::none_of(new_descs, [](const auto& desc) { return desc->IsLive(); });
      },
      30s * kTimeMultiplier, "Wait for tservers to become unresponsive"));

  master::TServerListUpdatePB unresponsive;
  ts_manager.FillTServerListUpdate(before.version(), &unresponsive);
  ASSERT_FALSE(unresponsive.full());
  ASSERT_GT(unresponsive.version(), before.version());
  ASSERT_EQ(SortedUuids(unresponsive), new_uuids);
  for (const auto& entry : unresponsive.tservers()) {
    ASSERT_FALSE(entry.alive()) << entry.ShortDebugString();
  }
  ASSERT_EQ(unresponsive.removed_size(), 0);

  ASSERT_OK(WaitForTServerListVersion(*mini_cluster_, unresponsive.version()));
  ASSERT_NO_FATALS(CheckLiveTServers(*mini_cluster_, RunningTServerUuids(*mini_cluster_)));

  master::MasterClusterClient cluster_client(
      master::MasterClusterProxy(proxy_cache_.get(), leader->bound_rpc_addr()));
  for (size_t i = 0; i < new_tss.size(); ++i) {
    ASSERT_OK(cluster_client.BlacklistHost(new_hps[i].ToPB<HostPortPB>()));
    // Removal is refused until the master has seen the lease lapse.
    ASSERT_OK(WaitFor(
        [&]() -> Result<bool> {
          auto s = cluster_client.RemoveTabletServer(std::string(new_descs[i]->permanent_uuid()));
          if (s.ok() || s.IsInvalidArgument()) {
            return s.ok();
          }
          return s;
        },
        30s * kTimeMultiplier, "Wait for tserver removal"));
  }

  const auto sorted_removed = [](const master::TServerListUpdatePB& update) {
    std::vector<std::string> uuids(update.removed().begin(), update.removed().end());
    std::ranges::sort(uuids);
    return uuids;
  };
  master::TServerListUpdatePB removed;
  ts_manager.FillTServerListUpdate(unresponsive.version(), &removed);
  ASSERT_FALSE(removed.full());
  ASSERT_GT(removed.version(), unresponsive.version());
  ASSERT_EQ(removed.tservers_size(), 0);
  ASSERT_EQ(sorted_removed(removed), new_uuids);

  // A tserver still holding the pre-shutdown version sees only the removals.
  master::TServerListUpdatePB since_before;
  ts_manager.FillTServerListUpdate(before.version(), &since_before);
  ASSERT_FALSE(since_before.full());
  ASSERT_EQ(since_before.tservers_size(), 0);
  ASSERT_EQ(sorted_removed(since_before), new_uuids);

  ASSERT_OK(WaitForTServerListVersion(*mini_cluster_, removed.version()));
  ASSERT_NO_FATALS(CheckLiveTServers(*mini_cluster_, RunningTServerUuids(*mini_cluster_)));
  for (const auto& ts : mini_cluster_->mini_tablet_servers()) {
    if (!ts->is_started()) {
      continue;
    }
    for (const auto& known : ts->server()->GetKnownTServers()) {
      ASSERT_FALSE(std::ranges::binary_search(
          new_uuids, known.info.tserver_instance().permanent_uuid()));
    }
  }

  // The removed node comes back with its old uuid and registers as a new descriptor.
  const std::string restarted_uuid(new_descs[0]->permanent_uuid());
  ASSERT_OK(new_tss[0]->RestartStoppedServer());
  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        auto desc = ts_manager.LookupTS(new_tss[0]->server()->instance_pb());
        return desc.ok() && (*desc)->IsLive();
      },
      30s * kTimeMultiplier, "Wait for the restarted tserver to register"));

  // A tserver at the pre-shutdown version sees it once, alive, and the other one removed.
  master::TServerListUpdatePB restarted;
  ts_manager.FillTServerListUpdate(before.version(), &restarted);
  ASSERT_FALSE(restarted.full());
  ASSERT_EQ(restarted.tservers_size(), 1) << restarted.ShortDebugString();
  ASSERT_EQ(restarted.tservers(0).instance().permanent_uuid(), restarted_uuid);
  ASSERT_TRUE(restarted.tservers(0).alive());
  ASSERT_EQ(restarted.removed_size(), 1) << restarted.ShortDebugString();
  ASSERT_NE(restarted.removed(0), restarted_uuid);
}

}  // namespace yb::integration_tests
