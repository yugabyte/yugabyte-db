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

#include <limits>
#include <map>
#include <set>

#include <gflags/gflags_declare.h>
#include <gtest/gtest.h>
#include "yb/common/common_types.pb.h"
#include "yb/common/entity_ids_types.h"
#include "yb/consensus/metadata.pb.h"
#include "yb/gutil/dynamic_annotations.h"
#include "yb/master/load_balancer_mocked-test_base.h"
#include "yb/tablet/tablet_types.pb.h"
#include "yb/tserver/tserver_types.pb.h"

DECLARE_bool(enable_tiered_storage);

namespace yb {
namespace master {

class LoadBalancerMockedTest : public LoadBalancerMockedBase {
 protected:
  void SetTabletReplicaSizes(const TabletInfoPtr& tablet, int tablet_size) {
    auto replica_map = std::make_shared<TabletReplicaMap>(*tablet->GetReplicaLocations());
    for (auto& [ts_uuid, replica] : *replica_map) {
      // The total size is the only field we should use for cluster balancing.
      // The SST and WAL sizes are more up-to-date but do not include snapshots.
      replica.drive_info.total_size = tablet_size;
    }
    tablet->SetReplicaLocations(replica_map);
  }

  // Report disk usage for a tserver as if it came from a heartbeat.
  void SetTsDiskUsage(
      const std::shared_ptr<TSDescriptor>& ts_desc, uint64_t used_space, uint64_t total_space) {
    TServerMetricsPB metrics;
    auto* path_metrics = metrics.add_path_metrics();
    path_metrics->set_path_id("/data");
    path_metrics->set_used_space(used_space);
    path_metrics->set_total_space(total_space);
    ts_desc->UpdateMetrics(metrics);
  }
};

TEST_F(LoadBalancerMockedTest, TestStartingTablet) {
  PrepareTestStateSingleAz();

  // Set one tablet to starting.
  auto replica_map = std::make_shared<TabletReplicaMap>(*tablets_[0]->GetReplicaLocations());
  replica_map->begin()->second.role = PeerRole::NON_PARTICIPANT;
  replica_map->begin()->second.state = tablet::RaftGroupStatePB::BOOTSTRAPPING;
  tablets_[0]->SetReplicaLocations(replica_map);

  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());

  ASSERT_EQ(GetTotalOverreplication(), 0);
  ASSERT_EQ(GetTotalStartingTablets(), 1);
  ASSERT_EQ(GetTotalRunningTablets(), total_num_tablets_ - 1);
}

TEST_F(LoadBalancerMockedTest, TestPendingStepdown) {
  PrepareTestStateSingleAz();

  // Find a leader and follower to use for stepdown.
  auto tablet_id = tablets_[0]->id();
  TabletServerId old_leader_ts, new_leader_ts;
  for (const auto& replica : *tablets_[0]->GetReplicaLocations()) {
    if (replica.second.role == PeerRole::LEADER) {
      old_leader_ts = replica.first;
    } else {
      new_leader_ts = replica.first;
    }
  }

  // Add a pending stepdown for one of the tablets.
  pending_stepdown_leader_tasks_[tablet_id] = new_leader_ts;

  auto pending_tasks = ASSERT_RESULT(ResetLoadBalancerAndAnalyzeTablets());
  ASSERT_EQ(pending_tasks.stepdowns, 1);
  const auto* table_state = cb_.GetTableState(kTableId);
  const auto& tablet_meta = table_state->per_tablet_meta_.at(tablet_id);
  ASSERT_EQ(tablet_meta.leader_uuid, new_leader_ts);

  ASSERT_FALSE(table_state->per_ts_meta_.at(old_leader_ts).leaders.contains(tablet_id));
  ASSERT_TRUE(table_state->per_ts_meta_.at(new_leader_ts).leaders.contains(tablet_id));
}

TEST_F(LoadBalancerMockedTest, TestNoPlacement) {
  LOG(INFO) << "Testing with no placement information";
  PrepareTestStateMultiAz();
  PlacementInfoPB* cluster_placement = replication_info_.mutable_live_replicas();
  cluster_placement->set_num_replicas(kDefaultNumReplicas);
  // Analyze the tablets into the internal state.
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());

  // Check some base expectations for balanced cluster.
  ASSERT_EQ(0, GetTotalOverreplication());
  ASSERT_EQ(0, GetTotalStartingTablets());
  ASSERT_EQ(total_num_tablets_, GetTotalRunningTablets());

  // Add the fourth TS in there, set it in the same az as ts0.
  ts_descs_.push_back(SetupTS("3333", "a"));

  // Reset the load state and recompute.
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());

  std::string placeholder;
  // Lowest load should be the last, empty TS.
  std::string expected_to_ts = ts_descs_[3]->permanent_uuid();
  // Equal load across the first three TSs. Picking the one with largest ID in string compare.
  std::string expected_from_ts = ts_descs_[2]->permanent_uuid();
  ASSERT_OK(TestAddLoad(placeholder, expected_from_ts, expected_to_ts));

  // Perform another round on the updated in-memory load. The move should have made ts2 less
  // loaded, so next tablet should come from ts1 to ts3.
  expected_from_ts = ts_descs_[1]->permanent_uuid();
  ASSERT_OK(TestAddLoad(placeholder, expected_from_ts, expected_to_ts));

  // One more round, finally expecting to move from ts0 to ts3.
  expected_from_ts = ts_descs_[0]->permanent_uuid();
  ASSERT_OK(TestAddLoad(placeholder, expected_from_ts, expected_to_ts));

  // Final check on in-memory state after in-memory moves.
  ASSERT_EQ(total_num_tablets_ - 3, GetTotalRunningTablets());
  ASSERT_EQ(3, GetTotalStartingTablets());
  ASSERT_EQ(0, GetTotalOverreplication());
}

TEST_F(LoadBalancerMockedTest, TestWithPlacement) {
  LOG(INFO) << "Testing with placement information";
  PrepareTestStateMultiAz();
  // Setup cluster level placement to the same 3 AZs as our tablet servers.
  SetupClusterConfig({"a", "b", "c"}, &replication_info_);

  // Add three TSs, one in wrong AZ, two in right AZs.
  ts_descs_.push_back(SetupTS("3333", "WRONG"));
  ts_descs_.push_back(SetupTS("4444", "a"));
  ts_descs_.push_back(SetupTS("5555", "a"));

  // Analyze the tablets into the internal state.
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());

  // Check some base expectations for balanced cluster.
  ASSERT_EQ(0, GetTotalOverreplication());
  ASSERT_EQ(0, GetTotalStartingTablets());
  ASSERT_EQ(total_num_tablets_, GetTotalRunningTablets());

  // Equal load across the first three TSs, but placement dictates we can only move from ts0 to
  // ts4 or ts5. We should pick the lowest uuid one, which is ts4.
  std::string placeholder;
  std::string expected_from_ts = ts_descs_[0]->permanent_uuid();
  std::string expected_to_ts = ts_descs_[4]->permanent_uuid();
  ASSERT_OK(TestAddLoad(placeholder, expected_from_ts, expected_to_ts));

  // Recompute and expect to move to next least loaded TS, which matches placement, which should
  // be ts5 now. Load should still move from the only TS in the correct placement, which is ts0.
  expected_from_ts = ts_descs_[0]->permanent_uuid();
  expected_to_ts = ts_descs_[5]->permanent_uuid();
  ASSERT_OK(TestAddLoad(placeholder, expected_from_ts, expected_to_ts));
}

TEST_F(LoadBalancerMockedTest, TestWithMissingPlacement) {
  LOG(INFO) << "Testing with tablet servers missing placement information";
  PrepareTestStateMultiAz();
  // Setup cluster level placement to multiple AZs.
  SetupClusterConfig({"a", "b", "c"}, &replication_info_);

  // Remove the only tablet peer from AZ "c".
  for (const auto& tablet : tablets_) {
    RemoveReplica(tablet.get(), ts_descs_[2]);
    MoveTabletLeader(tablet.get(), ts_descs_[0]);
  }
  // Remove the tablet server from the list.
  ts_descs_.pop_back();

  // Add some more servers in that same AZ, so we get to pick among them.
  ts_descs_.push_back(SetupTS("2new", "c"));
  ts_descs_.push_back(SetupTS("3new", "c"));

  // Load up data.
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());

  // First we'll fill up the missing placements for all 4 tablets.
  std::string placeholder;
  std::string expected_to_ts, expected_from_ts;
  expected_to_ts = ts_descs_[2]->permanent_uuid();
  ASSERT_OK(TestAddLoad(placeholder, placeholder, expected_to_ts));
  expected_to_ts = ts_descs_[3]->permanent_uuid();
  ASSERT_OK(TestAddLoad(placeholder, placeholder, expected_to_ts));
  expected_to_ts = ts_descs_[2]->permanent_uuid();
  ASSERT_OK(TestAddLoad(placeholder, placeholder, expected_to_ts));
  expected_to_ts = ts_descs_[3]->permanent_uuid();
  ASSERT_OK(TestAddLoad(placeholder, placeholder, expected_to_ts));
  // Now registered load should be 4,4,2,2. However, we cannot move load from AZ "a" and "b" to
  // the servers in AZ "c", under normal load conditions, so we should fail the call.
  ASSERT_NOK(TestAddLoad(placeholder, placeholder, placeholder));
}

TEST_F(LoadBalancerMockedTest, TestOverReplication) {
  LOG(INFO) << "Testing with tablet servers with over-replication";
  PrepareTestStateMultiAz();
  // Setup cluster config.
  SetupClusterConfig({"a"}, &replication_info_);

  // Remove the 2 tablet peers that are wrongly placed.
  for (const auto& tablet : tablets_) {
    auto replica_map = std::make_shared<TabletReplicaMap>(*tablet->GetReplicaLocations());
    replica_map->erase(ts_descs_[1]->permanent_uuid());
    replica_map->erase(ts_descs_[2]->permanent_uuid());
    tablet->SetReplicaLocations(replica_map);
  }
  // Remove the two wrong tablet servers from the list.
  ts_descs_.pop_back();
  ts_descs_.pop_back();
  // Add a tablet server with proper placement and a tablet peer for all tablets. Now all tablets
  // should have 2 peers.
  // Using empty ts_uuid here since our mocked PendingTasksUnlocked only returns empty ts_uuids.
  ts_descs_.push_back(SetupTS("1111", "a"));
  for (auto tablet : tablets_) {
    AddRunningReplica(tablet.get(), ts_descs_[1]);
  }

  // Setup some new tablet servers and replicas in both the same and wrong AZs and confirm that
  // the algorithms work as expected.
  ts_descs_.push_back(SetupTS("2222", "WRONG"));
  ts_descs_.push_back(SetupTS("3333", "a"));
  ts_descs_.push_back(SetupTS("4444", "a"));
  // We'll keep this as empty, for use as a sink for tablets.
  ts_descs_.push_back(SetupTS("5555", "a"));

  // Over-replicate a tablet, with a wrongly placed replica.
  AddRunningReplica(tablets_[0].get(), ts_descs_[2]);
  AddRunningReplica(tablets_[0].get(), ts_descs_[3]);

  // Over-replicate a tablet, with properly placed replicas.
  AddRunningReplica(tablets_[1].get(), ts_descs_[3]);
  AddRunningReplica(tablets_[1].get(), ts_descs_[4]);

  // Bring a tablet to proper replication, but with a wrongly placed replica.
  AddRunningReplica(tablets_[2].get(), ts_descs_[2]);

  // Bring a tablet to proper replication, with all replicas in the correct placement.
  AddRunningReplica(tablets_[3].get(), ts_descs_[4]);

  // Add all tablets to the list of tablets with a pending add operation and verify that calling
  // HandleAddReplicas fails because all the tablets have a pending add operation.
  pending_add_replica_tasks_.clear();
  for (const auto& tablet : tablets_) {
    pending_add_replica_tasks_[tablet->id()] = "1111";
  }

  auto pending_tasks = ASSERT_RESULT(ResetLoadBalancerAndAnalyzeTablets());
  ASSERT_EQ(pending_tasks.adds, pending_add_replica_tasks_.size());

  std::string placeholder, tablet_id;
  ASSERT_NOK(TestAddLoad(tablet_id, placeholder, placeholder));

  // Clear pending_add_replica_tasks_ and reset the state of ClusterLoadBalancer.
  pending_add_replica_tasks_.clear();
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());

  // Check that if adding replicas, we'll notice the wrong placement and adjust it.
  std::string expected_tablet_id, expected_from_ts, expected_to_ts;
  expected_tablet_id = tablets_[2]->tablet_id();
  expected_from_ts = ts_descs_[2]->permanent_uuid();
  expected_to_ts = ts_descs_[5]->permanent_uuid();
  ASSERT_OK(TestAddLoad(expected_tablet_id, expected_from_ts, expected_to_ts));

  // Add all tablets to the list of tablets with a pending remove operation and verify that
  // calling HandleRemoveReplicas fails because all the tablets have a pending remove operation.
  pending_remove_replica_tasks_.clear();
  for (const auto& tablet : tablets_) {
    pending_remove_replica_tasks_[tablet->id()] = "1111";
  }
  pending_tasks = ASSERT_RESULT(ResetLoadBalancerAndAnalyzeTablets());
  ASSERT_EQ(pending_tasks.removes, pending_remove_replica_tasks_.size());
  ASSERT_FALSE(ASSERT_RESULT(HandleRemoveReplicas(&tablet_id, &placeholder)));

  // Clear pending_remove_replica_tasks_ and reset the state of ClusterLoadBalancer.
  pending_remove_replica_tasks_.clear();
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());

  // Check that removing replicas, we take out the wrong placement one first.
  expected_tablet_id = tablets_[0]->tablet_id();
  expected_from_ts = ts_descs_[2]->permanent_uuid();
  TestRemoveLoad(expected_tablet_id, expected_from_ts);
  // Check that trying to remove another replica, will take out one from the
  // last over-replicated set. Both ts0 and ts1 are on the same load,
  // so we'll pick the highest uuid one to remove.
  expected_tablet_id = tablets_[1]->tablet_id();
  expected_from_ts = ts_descs_[1]->permanent_uuid();
  TestRemoveLoad(expected_tablet_id, expected_from_ts);
  // Check that trying to remove another replica will fail, as we have no more over-replication.
  ASSERT_FALSE(ASSERT_RESULT(HandleRemoveReplicas(&placeholder, &placeholder)));
}

TEST_F(LoadBalancerMockedTest, TestWithBlacklist) {
  LOG(INFO) << "Testing with tablet servers with blacklist";
  PrepareTestStateMultiAz();
  // Setup cluster config.
  SetupClusterConfig({"a", "b", "c"}, &replication_info_);

  // Blacklist the first host in AZ "a".
  blacklist_.add_hosts()->set_host(ts_descs_[0]->permanent_uuid());

  // Add two tablet servers in AZ "a" and one in AZ "b".
  ts_descs_.push_back(SetupTS("3333", "b"));
  ts_descs_.push_back(SetupTS("4444", "a"));
  ts_descs_.push_back(SetupTS("5555", "a"));

  // Blacklist the first new tablet server in AZ "a" so we show it isn't picked.
  blacklist_.add_hosts()->set_host(ts_descs_[4]->permanent_uuid());

  // Prepare the data.
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());

  std::string placeholder, expected_from_ts, expected_to_ts;
  // Expecting that we move load from ts0 which is blacklisted, to ts5. This is because ts4 is
  // also blacklisted and ts0 has a valid placement, so we try to find a server in the same
  // placement.
  expected_from_ts = ts_descs_[0]->permanent_uuid();
  expected_to_ts = ts_descs_[5]->permanent_uuid();
  for (const auto& tablet : tablets_) {
    ASSERT_OK(TestAddLoad(tablet->tablet_id(), expected_from_ts, expected_to_ts));
  }

  // There is some opportunity to equalize load across the remaining servers also. However,
  // we cannot do so until the next run since all tablets have just been moved once.
  ASSERT_NOK(TestAddLoad(placeholder, placeholder, placeholder));

  // Move tablets off ts0 to ts5.
  for (const auto& tablet : tablets_) {
    RemoveReplica(tablet.get(), ts_descs_[0]);
    AddRunningReplica(tablet.get(), ts_descs_[5]);
  }

  // Reset the load state and recompute.
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());

  // Now that we have reinitialized for the next run, we can try to equalize load across the
  // remaining servers. Our load on non-blacklisted servers is: ts1:4, ts2:4, ts3:0, ts5:4. Of
  // this, we can only balance from ts1 to ts3, as they are in the same AZ.
  expected_from_ts = ts_descs_[1]->permanent_uuid();
  expected_to_ts = ts_descs_[3]->permanent_uuid();
  ASSERT_OK(TestAddLoad(placeholder, expected_from_ts, expected_to_ts));
  ASSERT_OK(TestAddLoad(placeholder, expected_from_ts, expected_to_ts));
  // Now we should have no more tablets we are able to move.
  ASSERT_NOK(TestAddLoad(placeholder, placeholder, placeholder));
}

TEST_F(LoadBalancerMockedTest, DrainWaitsForSlotInSamePlacement) {
  PrepareTestStateMultiAz();
  SetupClusterConfig({"a", "b", "c"}, &replication_info_);
  const auto ts0 = ts_descs_[0]->permanent_uuid();
  blacklist_.add_hosts()->set_host(ts0);
  ts_descs_.push_back(SetupTS("3333", "b"));
  ts_descs_.push_back(SetupTS("4444", "a"));
  GetOptions()->kMaxInboundRemoteBootstrapsPerTs = 1;
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());

  // ts4 is the only other tserver in zone a, and its one slot goes to the first replica.
  ASSERT_OK(TestAddLoad("", ts0, ts_descs_[4]->permanent_uuid()));

  // ts3 in zone b has a free slot and room under zone b's maximum, but moving a replica there
  // would leave zone a without one. The rest wait for ts4.
  std::string tablet_id, from_ts, to_ts;
  ASSERT_FALSE(ASSERT_RESULT(HandleAddReplicas(&tablet_id, &from_ts, &to_ts)));
}

TEST_F(LoadBalancerMockedTest, RemoveReplacedBlacklistedReplica) {
  PrepareTestStateMultiAz();
  SetupClusterConfig({"a", "b", "c"}, &replication_info_);
  // Every tablet has a replica on ts1 (zone b) and ts2 (zone c), and both are blacklisted.
  blacklist_.add_hosts()->set_host(ts_descs_[1]->permanent_uuid());
  blacklist_.add_hosts()->set_host(ts_descs_[2]->permanent_uuid());
  ts_descs_.push_back(SetupTS("3333", "c"));
  // The zone c replica of tablet 0 has been replaced on ts3.
  AddRunningReplica(tablets_[0].get(), ts_descs_[3]);
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());

  // Removing ts1 would leave zone b without a replica. ts2 is the one ts3 replaced.
  TestRemoveLoad(tablets_[0]->tablet_id(), ts_descs_[2]->permanent_uuid());
}

TEST_F(LoadBalancerMockedTest, DrainWaitsForPendingDeleteInSamePlacement) {
  PrepareTestStateMultiAz();
  SetupClusterConfig({"a", "b", "c"}, &replication_info_);
  const auto ts0 = ts_descs_[0]->permanent_uuid();
  blacklist_.add_hosts()->set_host(ts0);
  ts_descs_.push_back(SetupTS("3333", "b"));
  ts_descs_.push_back(SetupTS("4444", "a"));
  // ts4, the only other tserver in zone a, still has a delete of tablet 0 pending.
  ts_descs_[4]->AddPendingTabletDelete(tablets_[0]->tablet_id());
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());

  // The other tablets move to ts4. Tablet 0 waits for the delete to clear rather than leave zone a
  // for ts3 in zone b.
  std::string tablet_id, from_ts, to_ts;
  for (size_t i = 1; i < tablets_.size(); ++i) {
    ASSERT_TRUE(ASSERT_RESULT(HandleAddReplicas(&tablet_id, &from_ts, &to_ts)));
    ASSERT_NE(tablet_id, tablets_[0]->tablet_id());
    ASSERT_EQ(to_ts, ts_descs_[4]->permanent_uuid());
  }
  ASSERT_FALSE(ASSERT_RESULT(HandleAddReplicas(&tablet_id, &from_ts, &to_ts)));
}

TEST_F(LoadBalancerMockedTest, DrainCrossesZonesWithoutPlacementPolicy) {
  // No placement policy: the balancer gives the table a wildcard placement block matching every
  // tserver, so zones carry no minimum and drained replicas can go to any zone.
  PrepareTestStateMultiAz();
  const auto ts0 = ts_descs_[0]->permanent_uuid();
  blacklist_.add_hosts()->set_host(ts0);
  ts_descs_.push_back(SetupTS("3333", "a"));
  ts_descs_.push_back(SetupTS("4444", "b"));
  GetOptions()->kMaxInboundRemoteBootstrapsPerTs = 1;
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());

  // Once ts3 has no free slot, the drain goes to ts4 in zone b instead of waiting for ts3.
  ASSERT_OK(TestAddLoad("", ts0, ts_descs_[3]->permanent_uuid()));
  ASSERT_OK(TestAddLoad("", ts0, ts_descs_[4]->permanent_uuid()));
}

TEST_F(LoadBalancerMockedTest, TestAddReplicaToTSWithPendingDelete) {
  PrepareTestStateSingleAz();
  auto underreplicated_tablet = tablets_[0];
  auto pending_delete_tablet = tablets_[1];
  auto destination_ts = ts_descs_[2];

  RemoveReplica(underreplicated_tablet.get(), destination_ts);
  MoveTabletLeader(underreplicated_tablet.get(), ts_descs_[0]);
  destination_ts->AddPendingTabletDelete(pending_delete_tablet->id());
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  std::string tablet_id, out_ts, to_ts;
  // We should still be able to add a replica to the TS with the pending delete.
  ASSERT_OK(TestAddLoad(underreplicated_tablet->id(), "", destination_ts->permanent_uuid()));
}

// It's not clear how realistic this scenario is. The load balancer has checks in the addition
// validation code for adding another tablet replica to a TS that already has that tablet in the
// RUNNING, UNKNOWN, NOT_STARTED, or BOOTSTRAPPING states.
TEST_F(LoadBalancerMockedTest, TestAddReplicaToTSWithPendingDeleteForSameTablet) {
  PrepareTestStateSingleAz();
  auto tablet = tablets_[0];
  auto destination_ts = ts_descs_[2];

  RemoveReplica(tablet.get(), destination_ts);
  destination_ts->AddPendingTabletDelete(tablet->id());
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  std::string tablet_id, out_ts, to_ts;
  auto replica_added = ASSERT_RESULT(HandleAddReplicas(&tablet_id, &out_ts, &to_ts));
  EXPECT_FALSE(replica_added);
  EXPECT_EQ(tablet_id, "");
  EXPECT_EQ(out_ts, "");
  EXPECT_EQ(to_ts, "");
}

class LoadBalancerMockedCloudInfoSimilarityTest : public LoadBalancerMockedTest,
                                                  public testing::WithParamInterface<bool> {};
INSTANTIATE_TEST_SUITE_P(, LoadBalancerMockedCloudInfoSimilarityTest, ::testing::Bool());

TEST_P(LoadBalancerMockedCloudInfoSimilarityTest, TestChooseTabletInSameZone) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_load_balancer_ignore_cloud_info_similarity) = GetParam();
  LOG(INFO) << Format("Testing that (if possible) we move a tablet whose leader is in the same "
                      "zone/region as the new tserver with "
                      "FLAGS_load_balancer_ignore_cloud_info_similarity=$0.",
                      FLAGS_load_balancer_ignore_cloud_info_similarity);
  PrepareTestStateMultiAz();
  // Setup cluster config. Do not set placement info for the table, so its tablets can be moved
  // freely from ts0 to the new tserver.
  PlacementInfoPB* placement_info = replication_info_.mutable_live_replicas();
  placement_info->set_num_replicas(kDefaultNumReplicas);

  // Add three more tablet servers
  ts_descs_.push_back(SetupTS("3333", "a"));
  ts_descs_.push_back(SetupTS("4444", "b"));
  ts_descs_.push_back(SetupTS("5555", "c"));

  // Move 2 tablets from ts1 and ts2 each to ts3 and ts4, leaving ts0 with 4 tablets, ts1..4
  // with 2 tablets and ts5 with none.
  RemoveReplica(tablets_[0].get(), ts_descs_[1]);
  AddRunningReplica(tablets_[0].get(), ts_descs_[3]);
  RemoveReplica(tablets_[1].get(), ts_descs_[1]);
  AddRunningReplica(tablets_[1].get(), ts_descs_[3]);
  RemoveReplica(tablets_[0].get(), ts_descs_[2]);
  AddRunningReplica(tablets_[0].get(), ts_descs_[4]);
  RemoveReplica(tablets_[1].get(), ts_descs_[2]);
  AddRunningReplica(tablets_[1].get(), ts_descs_[4]);

  // Tablet leaders are as follows: Tablet 0: ts0, tablet 1: unassigned (because of the move
  // above), tablet 2: ts2, tablet 3: ts0. Assign tablet 1's leader to be to ts4 now.
  MoveTabletLeader(tablets_[1].get(), ts_descs_[4]);
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());

  std::string placeholder, expected_from_ts, expected_to_ts, actual_tablet_id;
  expected_from_ts = ts_descs_[0]->permanent_uuid();
  expected_to_ts = ts_descs_[5]->permanent_uuid();
  ASSERT_OK(TestAddLoad(placeholder, expected_from_ts, expected_to_ts, &actual_tablet_id));

  auto moved_tablet_leader = ASSERT_RESULT(tablet_map_[actual_tablet_id]->GetLeader());
  // If ignoring cloud info, we should move a tablet whose leader is not in zone c (by the order
  // of the tablets, the first non-leader tablet we encounter is tablet 1 and we do not expect
  // to replace it). Otherwise, we should pick the tablet whose leader IS in zone c.
  if (FLAGS_load_balancer_ignore_cloud_info_similarity) {
    ASSERT_NE(moved_tablet_leader->GetCloudInfo().placement_zone(), "c");
  } else {
    ASSERT_EQ(moved_tablet_leader->GetCloudInfo().placement_zone(), "c");
  }
}

TEST_F(LoadBalancerMockedTest, TestMovingMultipleTabletsFromSameServer) {
  LOG(INFO) << "Testing moving multiple tablets from the same tablet server";
  PrepareTestStateMultiAz();
  PlacementInfoPB *cluster_placement = replication_info_.mutable_live_replicas();
  cluster_placement->set_num_replicas(kDefaultNumReplicas);

  // Add three more tablet servers
  ts_descs_.push_back(SetupTS("3333", "a"));
  ts_descs_.push_back(SetupTS("4444", "a"));
  ts_descs_.push_back(SetupTS("5555", "a"));

  // Move 2 tablets from ts1 and ts2 each to ts3 and ts4, leaving ts0 with 4 tablets, ts1..4
  // with 2 tablets and ts5 with none.
  RemoveReplica(tablets_[0].get(), ts_descs_[1]);
  AddRunningReplica(tablets_[0].get(), ts_descs_[3]);
  RemoveReplica(tablets_[1].get(), ts_descs_[1]);
  AddRunningReplica(tablets_[1].get(), ts_descs_[3]);
  RemoveReplica(tablets_[0].get(), ts_descs_[2]);
  AddRunningReplica(tablets_[0].get(), ts_descs_[4]);
  RemoveReplica(tablets_[1].get(), ts_descs_[2]);
  AddRunningReplica(tablets_[1].get(), ts_descs_[4]);

  // Tablet leaders are as follows: Tablet 0: ts0, tablet 1: unassigned (because of the move
  // above), tablet 2: ts2, tablet 3: ts0. Assign tablet 1's leader to be ts4.
  MoveTabletLeader(tablets_[1].get(), ts_descs_[4]);
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());

  // Since tablet 0 on ts0 is the leader, it won't be moved.
  std::string placeholder, expected_from_ts, expected_to_ts, actual_tablet_id1, actual_tablet_id2;
  expected_from_ts = ts_descs_[0]->permanent_uuid();
  expected_to_ts = ts_descs_[5]->permanent_uuid();
  ASSERT_OK(TestAddLoad(placeholder, expected_from_ts, expected_to_ts, &actual_tablet_id1));
  ASSERT_OK(TestAddLoad(placeholder, expected_from_ts, expected_to_ts, &actual_tablet_id2));
  ASSERT_NE(actual_tablet_id1, actual_tablet_id2);
  ASSERT_EQ(ts_descs_[0]->permanent_uuid(),
            ASSERT_RESULT(tablets_[0]->GetLeader())->permanent_uuid());
  ASSERT_EQ(tablets_[0]->GetReplicaLocations()->count(ts_descs_[0]->permanent_uuid()), 1);
}

TEST_F(LoadBalancerMockedTest, TestWithMissingPlacementAndLoadImbalance) {
  LOG(INFO) << "Testing with tablet servers missing placement and load imbalance";
  PrepareTestStateMultiAz();
  // Setup cluster level placement to multiple AZs.
  SetupClusterConfig({"a", "b", "c"}, &replication_info_);

  // Remove the only tablet peer from AZ "c".
  for (const auto& tablet : tablets_) {
    RemoveReplica(tablet.get(), ts_descs_[2]);
    MoveTabletLeader(tablet.get(), ts_descs_[0]);
  }
  // Remove the tablet server from the list.
  ts_descs_.pop_back();

  // Add back 1 new server in that same AZ. So we should add missing placements to this new TS.
  ts_descs_.push_back(SetupTS("1new", "c"));

  // Load up data.
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());

  // First we'll fill up the missing placements for all 4 tablets.
  std::string placeholder;
  std::string expected_to_ts;
  expected_to_ts = ts_descs_[2]->permanent_uuid();
  ASSERT_OK(TestAddLoad(placeholder, placeholder, expected_to_ts));
  ASSERT_OK(TestAddLoad(placeholder, placeholder, expected_to_ts));
  ASSERT_OK(TestAddLoad(placeholder, placeholder, expected_to_ts));
  ASSERT_OK(TestAddLoad(placeholder, placeholder, expected_to_ts));

  // Add yet 1 more server in that same AZ for some load-balancing.
  ts_descs_.push_back(SetupTS("2new", "c"));

  // Add the missing placements to the first new TS.
  AddRunningReplica(tablets_[0].get(), ts_descs_[2]);
  AddRunningReplica(tablets_[1].get(), ts_descs_[2]);
  AddRunningReplica(tablets_[2].get(), ts_descs_[2]);
  AddRunningReplica(tablets_[3].get(), ts_descs_[2]);

  // Reset the load state and recompute.
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());

  // Now we should be able to move 2 tablets to the second new TS.
  expected_to_ts = ts_descs_[3]->permanent_uuid();
  ASSERT_OK(TestAddLoad(placeholder, placeholder, expected_to_ts));
  ASSERT_OK(TestAddLoad(placeholder, placeholder, expected_to_ts));

  // And the load should now be balanced so no more move is expected.
  ASSERT_NOK(TestAddLoad(placeholder, placeholder, placeholder));
}

TEST_F(LoadBalancerMockedTest, TestBalancingLeaders) {
  LOG(INFO) << "Testing moving overloaded leaders";
  PrepareTestStateMultiAz();
  // Move all leaders to ts0.
  for (const auto& tablet : tablets_) {
    MoveTabletLeader(tablet.get(), ts_descs_[0]);
  }
  LOG(INFO) << "Leader distribution: 4 0 0";

  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());

  // Only 2 leaders should be moved off from ts0, 1 to ts2 and then another to ts1.
  std::string placeholder, tablet_id_1, tablet_id_2, expected_tablet_id,
      expected_from_ts, expected_to_ts;
  expected_from_ts = ts_descs_[0]->permanent_uuid();
  expected_to_ts = ts_descs_[1]->permanent_uuid();
  TestMoveLeader(&tablet_id_1, expected_from_ts, expected_to_ts);
  expected_to_ts = ts_descs_[2]->permanent_uuid();
  TestMoveLeader(&tablet_id_2, expected_from_ts, expected_to_ts);
  // Ideally, we want to assert the leaders expected to be moved. However, since the tablets
  // are stored in an unordered_map in catalog manager and all leaders have same load gap, the
  // leaders being moved are not deterministic. So just make sure we are not moving the same
  // leader twice.
  ASSERT_NE(tablet_id_1, tablet_id_2);
  ASSERT_FALSE(ASSERT_RESULT(HandleLeaderMoves(&placeholder, &placeholder, &placeholder)));

  // Move 1 leader to ts1.
  MoveTabletLeader(tablets_[0].get(), ts_descs_[1]);
  LOG(INFO) << "Leader distribution: 3 1 0";

  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());

  // Only 1 leader should be moved off from ts0 to ts2.
  expected_from_ts = ts_descs_[0]->permanent_uuid();
  expected_to_ts = ts_descs_[2]->permanent_uuid();
  TestMoveLeader(&placeholder, expected_from_ts, expected_to_ts);
  ASSERT_FALSE(ASSERT_RESULT(HandleLeaderMoves(&placeholder, &placeholder, &placeholder)));

  // Move 1 more leader to ts1 and blacklist ts0
  MoveTabletLeader(tablets_[1].get(), ts_descs_[1]);
  blacklist_.add_hosts()->set_host(ts_descs_[0]->permanent_uuid());
  LOG(INFO) << "Leader distribution: 2 2 0. Blacklist: ts0";

  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());

  // With ts0 blacklisted, the 2 leaders on ts0 should be moved to some undetermined servers.
  // ts1 still has 2 leaders and ts2 has 0 so 1 leader should be moved to ts2.
  ASSERT_NOK(TestAddLoad(placeholder, placeholder, placeholder));
  ASSERT_FALSE(ASSERT_RESULT(HandleRemoveReplicas(&placeholder, &placeholder)));
  expected_from_ts = ts_descs_[1]->permanent_uuid();
  expected_to_ts = ts_descs_[2]->permanent_uuid();
  TestMoveLeader(&placeholder, expected_from_ts, expected_to_ts);
  ASSERT_FALSE(ASSERT_RESULT(HandleLeaderMoves(&placeholder, &placeholder, &placeholder)));

  // Clear the blacklist.
  blacklist_.Clear();
  LOG(INFO) << "Leader distribution: 2 2 0. Blacklist cleared.";

  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());

  // Only 1 tablets should be moved off from ts1 to ts2.
  expected_from_ts = ts_descs_[1]->permanent_uuid();
  expected_to_ts = ts_descs_[2]->permanent_uuid();
  TestMoveLeader(&placeholder, expected_from_ts, expected_to_ts);
  ASSERT_FALSE(ASSERT_RESULT(HandleLeaderMoves(&placeholder, &placeholder, &placeholder)));

  // Move 1 leader from ts1 to ts2.
  MoveTabletLeader(tablets_[1].get(), ts_descs_[2]);
  LOG(INFO) << "Leader distribution: 2 1 1";

  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());

  // The distribution is as balanced as it can be so there shouldn't be any move.
  ASSERT_FALSE(ASSERT_RESULT(HandleLeaderMoves(&placeholder, &placeholder, &placeholder)));
}

TEST_F(LoadBalancerMockedTest, TestMissingPlacementSingleAz) {
  LOG(INFO) << "Testing single az deployment where min_num_replicas different from num_replicas";
  PrepareTestStateSingleAz();
  // Setup cluster level placement to single AZ.
  SetupClusterConfig({"a"}, &replication_info_);

  // Under-replicate tablets 0, 1, 2.
  for (int i = 0; i < 3; i++) {
    RemoveReplica(tablets_[i].get(), ts_descs_[i]);
    // Ensure the tablet has a leader.
    MoveTabletLeader(tablets_[i].get(), ts_descs_[(i + 1) % 3]);
  }

  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());

  std::string placeholder, expected_tablet_id, expected_from_ts, expected_to_ts;

  // Make sure a replica is added for tablet 0 to ts 0.
  expected_tablet_id = tablets_[0]->tablet_id();
  expected_to_ts = ts_descs_[0]->permanent_uuid();

  ASSERT_OK(TestAddLoad(expected_tablet_id, placeholder, expected_to_ts));

  // Make sure a replica is added for tablet 1 to ts 1.
  expected_tablet_id = tablets_[1]->tablet_id();
  expected_to_ts = ts_descs_[1]->permanent_uuid();

  ASSERT_OK(TestAddLoad(expected_tablet_id, placeholder, expected_to_ts));

  // Make sure a replica is added for tablet 2 to ts 2.
  expected_tablet_id = tablets_[2]->tablet_id();
  expected_to_ts = ts_descs_[2]->permanent_uuid();

  ASSERT_OK(TestAddLoad(expected_tablet_id, placeholder, expected_to_ts));

  // Everything is normal now, load balancer shouldn't do anything.
  ASSERT_NOK(TestAddLoad(placeholder, placeholder, placeholder));
}

TEST_F(LoadBalancerMockedTest, TestBalancingLeadersWithThreshold) {
  LOG(INFO) << "Testing moving overloaded leaders with threshold = 2";
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_leader_balance_threshold) = 2;
  PrepareTestStateMultiAz();
  // Move all leaders to ts0.
  for (const auto& tablet : tablets_) {
    MoveTabletLeader(tablet.get(), ts_descs_[0]);
  }
  LOG(INFO) << "Leader distribution: 4 0 0";

  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());

  // Only 2 leaders should be moved off from ts0 to ts1 and ts2 each.
  std::string placeholder, tablet_id_1, tablet_id_2, expected_tablet_id,
      expected_from_ts, expected_to_ts;
  expected_from_ts = ts_descs_[0]->permanent_uuid();
  expected_to_ts = ts_descs_[1]->permanent_uuid();
  TestMoveLeader(&tablet_id_1, expected_from_ts, expected_to_ts);
  expected_to_ts = ts_descs_[2]->permanent_uuid();
  TestMoveLeader(&tablet_id_2, expected_from_ts, expected_to_ts);
  // Ideally, we want to assert the leaders expected to be moved. However, since the tablets
  // are stored in an unordered_map in catalog manager and all leaders have same load gap, the
  // leaders being moved are not deterministic. So just make sure we are not moving the same
  // leader twice.
  ASSERT_NE(tablet_id_1, tablet_id_2);
  ASSERT_FALSE(ASSERT_RESULT(HandleLeaderMoves(&placeholder, &placeholder, &placeholder)));

  // Move 1 leader to ts1.
  MoveTabletLeader(tablets_[0].get(), ts_descs_[1]);
  LOG(INFO) << "Leader distribution: 3 1 0";

  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());

  // Only 1 leader should be moved off from ts0 to ts2.
  expected_from_ts = ts_descs_[0]->permanent_uuid();
  expected_to_ts = ts_descs_[2]->permanent_uuid();
  TestMoveLeader(&placeholder, expected_from_ts, expected_to_ts);
  ASSERT_FALSE(ASSERT_RESULT(HandleLeaderMoves(&placeholder, &placeholder, &placeholder)));

  // Move 1 more leader to ts1 and blacklist ts0
  MoveTabletLeader(tablets_[1].get(), ts_descs_[1]);
  blacklist_.add_hosts()->set_host(ts_descs_[0]->permanent_uuid());
  LOG(INFO) << "Leader distribution: 2 2 0. Blacklist: ts0";

  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());

  ASSERT_FALSE(ASSERT_RESULT(HandleLeaderMoves(&placeholder, &placeholder, &placeholder)));

  // Clear the blacklist.
  blacklist_.Clear();
  LOG(INFO) << "Leader distribution: 2 2 0. Blacklist cleared.";

  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());

  // Again all tablet servers have leaders below threshold so no move is expected.
  ASSERT_FALSE(ASSERT_RESULT(HandleLeaderMoves(&placeholder, &placeholder, &placeholder)));

  // Move 1 leader from ts1 to ts2.
  MoveTabletLeader(tablets_[1].get(), ts_descs_[2]);
  LOG(INFO) << "Leader distribution: 2 1 1";

  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());

  // The distribution is as balanced as it can be so there shouldn't be any move.
  ASSERT_FALSE(ASSERT_RESULT(HandleLeaderMoves(&placeholder, &placeholder, &placeholder)));
}

TEST_F(LoadBalancerMockedTest, TestLeaderOverReplication) {
  LOG(INFO) << "Skip leader TS being picked with over-replication.";
  PrepareTestStateMultiAz();
  replication_info_.mutable_live_replicas()->set_num_replicas(kDefaultNumReplicas);

  // Create one more TS.
  ts_descs_.push_back(SetupTS("3333", "a"));

  const auto& tablet = tablets_[0].get();
  // Over-replicate first tablet, with one extra replica.
  AddRunningReplica(tablet, ts_descs_[3]);

  // Move leader to first replica in the list (and will be most-loaded).
  MoveTabletLeader(tablet, ts_descs_[2]);

  // Load up data.
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());

  // Ensure the tablet is picked.
  TestRemoveLoad(tablets_[0]->tablet_id(), "");
}

TEST_F(LoadBalancerMockedTest, LimitRbsPerTserver) {
  GetOptions()->kMaxInboundRemoteBootstrapsPerTs = 1;
  PrepareTestStateMultiAz();
  // Remove all replicas from ts2.
  for (const auto& tablet : tablets_) {
    RemoveReplica(tablet.get(), ts_descs_[2]);
  }

  // Add another tserver in zone c.
  ts_descs_.push_back(SetupTS("3333", "c"));

  // Load balancer should add a replica to ts2, then ts3, then stop because of the inbound RBS
  // limit.
  std::string tablet_id, from_ts, to_ts;
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  ASSERT_OK(TestAddLoad("", "", ts_descs_[2]->permanent_uuid()));
  ASSERT_OK(TestAddLoad("", "", ts_descs_[3]->permanent_uuid()));
  ASSERT_EQ(ASSERT_RESULT(HandleAddReplicas(&tablet_id, &from_ts, &to_ts)), false);
}

TEST_F(LoadBalancerMockedTest, OverReplicationLimitDoesNotBlockUnderReplicationRepair) {
  GetOptions()->kAllowLimitOverReplicatedTablets = true;
  GetOptions()->kMaxOverReplicatedTabletsPerTable = 1;
  PrepareTestStateMultiAz();
  SetupClusterConfig({"a", "b", "c"}, &replication_info_);
  auto extra_a_ts = SetupTS("3333", "a");
  auto extra_c_ts = SetupTS("4444", "c");
  ts_descs_.push_back(extra_a_ts);
  ts_descs_.push_back(extra_c_ts);
  // Over-replicate one tablet, which puts the table at its over-replication limit.
  AddRunningReplica(tablets_[0].get(), extra_c_ts);
  // Under-replicate another tablet.
  RemoveReplica(tablets_[1].get(), ts_descs_[2]);
  // Keep a third tablet at RF, but with its zone c replica moved to zone a, so zone c is below its
  // minimum.
  RemoveReplica(tablets_[2].get(), ts_descs_[2]);
  AddRunningReplica(tablets_[2].get(), extra_a_ts);
  MoveTabletLeader(tablets_[2].get(), ts_descs_[0]);

  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  ASSERT_EQ(GetTotalOverreplication(), 1);

  // The add for the under-replicated tablet restores RF, so the limit does not block it.
  std::string tablet_id, from_ts, to_ts;
  ASSERT_TRUE(ASSERT_RESULT(HandleAddIfMissingPlacement(tablets_[1]->tablet_id(), &to_ts)));
  ASSERT_EQ(GetTotalOverreplication(), 1);

  // The add for the tablet at RF with a placement below its minimum would over-replicate it, so
  // the limit blocks it, as it blocks a move.
  auto result = HandleAddIfMissingPlacement(tablets_[2]->tablet_id(), &to_ts);
  ASSERT_NOK(result);
  ASSERT_TRUE(result.status().IsTryAgain()) << result.status();
  result = HandleAddReplicas(&tablet_id, &from_ts, &to_ts);
  ASSERT_NOK(result);
  ASSERT_TRUE(result.status().IsTryAgain()) << result.status();
}

TEST_F(LoadBalancerMockedTest, ExcludeOverreplicationInSourceLoad) {
  PrepareTestStateMultiAz();
  // Add another tserver in zone c.
  const auto& new_ts = ts_descs_.emplace_back(SetupTS("3333", "c"));
  for (int i = 0; i < 2; ++i) {
    AddRunningReplica(tablets_[i].get(), new_ts);
  }

  // Should not find a replica to move because, after accounting for over-replicated replicas we
  // might remove, we have only 2 tablets on ts2 (and 2 on ts3).
  std::string tablet_id, from_ts, to_ts;
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  ASSERT_EQ(ASSERT_RESULT(HandleAddReplicas(&tablet_id, &from_ts, &to_ts)), false);
}

// Like ExcludeOverreplicationInSourceLoad, but the source has more over-replicated tablets than
// its load variance to the destination, so the difference is negative.
TEST_F(LoadBalancerMockedTest, ExcludeOverreplicationLargerThanLoadVariance) {
  PrepareTestStateSingleAz();
  // Over-replicate tablets 0 and 1 onto ts3, and tablet 2 onto ts4. ts0-ts2 each have 4 tablets,
  // 3 of them over-replicated. ts3 has 2 and ts4 has 1, and neither has tablet 3.
  ts_descs_.push_back(SetupTS("3333", "a"));
  ts_descs_.push_back(SetupTS("4444", "a"));
  AddRunningReplica(tablets_[0].get(), ts_descs_[3]);
  AddRunningReplica(tablets_[1].get(), ts_descs_[3]);
  AddRunningReplica(tablets_[2].get(), ts_descs_[4]);

  // Should not find a replica to move. The check assumes a source could lose all its
  // over-replicated replicas, which would leave ts0, ts1 or ts2 with only tablet 3: fewer tablets
  // than ts3 and as many as ts4. For ts3 the load variance (2) minus the over-replicated tablets
  // (3) is negative.
  std::string tablet_id, from_ts, to_ts;
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  ASSERT_FALSE(ASSERT_RESULT(HandleAddReplicas(&tablet_id, &from_ts, &to_ts)))
      << Format("Moved tablet $0 from $1 to $2", tablet_id, from_ts, to_ts);
}

// A split parent whose children are running is deleted as soon as the tservers finish the split,
// so its replicas are not counted in the load of their tservers.
TEST_F(LoadBalancerMockedTest, ExcludeSplitParentFromLoad) {
  PrepareTestStateSingleAz();
  const auto& parent = tablets_[1];
  ASSERT_RESULT(SplitTablet(parent));

  // A new tserver takes one replica each of tablets 0, 2 and 3 from ts0, ts1 and ts2. Every
  // original tserver now has 5 replicas, one of them the parent, and the new one has 3.
  auto new_ts = ts_descs_.emplace_back(SetupTS("3333", "a"));
  MoveReplica(tablets_[0].get(), ts_descs_[0], new_ts);
  MoveReplica(tablets_[2].get(), ts_descs_[1], new_ts);
  MoveReplica(tablets_[3].get(), ts_descs_[2], new_ts);

  // Without the parent an original tserver has a load of 4, so the variance of 1 with the new
  // tserver is below the minimum and nothing should move.
  const auto& ts0_uuid = ts_descs_[0]->permanent_uuid();
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  ASSERT_TRUE(IsSplitParent(parent->id()));
  ASSERT_EQ(GetLoad(ts0_uuid), 4);
  ASSERT_EQ(GetGlobalLoad(ts0_uuid), 4);
  // The parent is left out of the load itself, not discounted again as transient load.
  ASSERT_EQ(GetPossiblyTransientLoad(ts0_uuid), 0);
  // The load difference estimate follows the same view, so it reports nothing to do.
  ASSERT_EQ(ASSERT_RESULT(EstimateTableLoadDifference()), 0);
  std::string tablet_id, from_ts, to_ts;
  ASSERT_FALSE(ASSERT_RESULT(HandleAddReplicas(&tablet_id, &from_ts, &to_ts)));

  // A hidden parent is retained for PITR or CDC, so it is regular load again.
  HideTablet(parent);
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  ASSERT_FALSE(IsSplitParent(parent->id()));
  ASSERT_EQ(GetLoad(ts0_uuid), 5);
  ASSERT_EQ(GetGlobalLoad(ts0_uuid), 5);
  ASSERT_EQ(ASSERT_RESULT(EstimateTableLoadDifference()), 1);
  ASSERT_TRUE(ASSERT_RESULT(HandleAddReplicas(&tablet_id, &from_ts, &to_ts)));
  ASSERT_EQ(to_ts, new_ts->permanent_uuid());
}

// Until one of a split parent's children is running nothing is counted in the parent's place, so
// the parent stays regular load rather than being excluded.
TEST_F(LoadBalancerMockedTest, SplitParentCountsUntilAChildRuns) {
  PrepareTestStateSingleAz();
  const auto& parent = tablets_[1];
  const auto children = ASSERT_RESULT(SplitTablet(parent));
  const auto& ts_uuid = ts_descs_[0]->permanent_uuid();

  // Neither child is running, so the parent is the only one of the three that is counted.
  for (const auto& child : children) {
    SetTabletState(child, SysTabletsEntryPB::CREATING);
  }
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  ASSERT_FALSE(IsSplitParent(parent->id()));
  ASSERT_EQ(GetLoad(ts_uuid), 4);

  // One child is running and is counted in the parent's place, so the load is unchanged.
  SetTabletState(children[1], SysTabletsEntryPB::RUNNING);
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  ASSERT_TRUE(IsSplitParent(parent->id()));
  ASSERT_EQ(GetLoad(ts_uuid), 4);
}

// A split parent that is about to be deleted is never the tablet chosen for a move.
TEST_F(LoadBalancerMockedTest, DoNotMoveSplitParent) {
  PrepareTestStateSingleAz();
  // Candidates are tried in tablet id order and tablets_[0] sorts first, so it would be picked.
  const auto& parent = tablets_[0];
  ASSERT_RESULT(SplitTablet(parent));

  // A new empty tserver has to get replicas, but not one of the parent.
  auto new_ts = ts_descs_.emplace_back(SetupTS("3333", "a"));
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  std::string tablet_id, from_ts, to_ts;
  ASSERT_TRUE(ASSERT_RESULT(HandleAddReplicas(&tablet_id, &from_ts, &to_ts)));
  ASSERT_EQ(to_ts, new_ts->permanent_uuid());
  ASSERT_NE(tablet_id, parent->id());

  // Once hidden the parent is regular load again, so as the first candidate in tablet id order it
  // is the one chosen.
  HideTablet(parent);
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  ASSERT_TRUE(ASSERT_RESULT(HandleAddReplicas(&tablet_id, &from_ts, &to_ts)));
  ASSERT_EQ(tablet_id, parent->id());
}

// The exclusion follows the parent's replicas as the balancer adds and removes them within a run.
TEST_F(LoadBalancerMockedTest, SplitParentStaysExcludedAcrossReplicaChanges) {
  PrepareTestStateSingleAz();
  const auto& parent = tablets_[1];
  ASSERT_RESULT(SplitTablet(parent));
  auto new_ts = ts_descs_.emplace_back(SetupTS("3333", "a"));
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  const auto& ts0_uuid = ts_descs_[0]->permanent_uuid();
  const auto& new_ts_uuid = new_ts->permanent_uuid();
  // ts0 hosts the 4 original tablets and the 2 children, which is a load of 5 without the parent.
  ASSERT_EQ(GetLoad(ts0_uuid), 5);
  ASSERT_EQ(GetLoad(new_ts_uuid), 0);

  // A starting replica of the parent is not counted on its new tserver.
  ASSERT_OK(AddReplicaInState(parent->id(), new_ts_uuid));
  ASSERT_EQ(GetLoad(new_ts_uuid), 0);
  ASSERT_EQ(GetGlobalLoad(new_ts_uuid), 0);
  // The parent is now over-replicated, but it is already left out of the load, so it is not
  // discounted again as transient load.
  ASSERT_EQ(GetTotalOverreplication(), 1);
  ASSERT_EQ(GetPossiblyTransientLoad(ts0_uuid), 0);

  // Removing the parent's replica from a tserver does not change that tserver's load.
  ASSERT_OK(RemoveReplicaInState(parent->id(), ts0_uuid));
  ASSERT_EQ(GetLoad(ts0_uuid), 5);
  ASSERT_EQ(GetGlobalLoad(ts0_uuid), 5);
}

TEST_F(LoadBalancerMockedTest, TestLeaderBlacklist) {
  LOG(INFO) << "Testing moving overloaded leaders";
  PrepareTestStateMultiAz();
  // Move leaders of tablet i to ts i%3.
  int i = 0;
  for (const auto& tablet : tablets_) {
    MoveTabletLeader(tablet.get(), ts_descs_[i%3]);
    i++;
  }
  LOG(INFO) << "Leader distribution: 2 1 1";

  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());

  // Leader blacklist ts2
  AddLeaderBlacklist(ts_descs_[2]->permanent_uuid());
  LOG(INFO) << "Leader distribution: 2 1 1. Leader Blacklist: ts2";

  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());

  std::string placeholder, tablet_id_1, tablet_id_2, expected_tablet_id,
      expected_from_ts, expected_to_ts;

  // With ts2 leader blacklisted, the leader on ts2 should be moved to ts1.
  expected_from_ts = ts_descs_[2]->permanent_uuid();
  expected_to_ts = ts_descs_[1]->permanent_uuid();
  TestMoveLeader(&tablet_id_1, expected_from_ts, expected_to_ts);
  ASSERT_EQ(tablet_id_1, tablets_[2].get()->id());
  ASSERT_FALSE(ASSERT_RESULT(HandleLeaderMoves(&placeholder, &placeholder, &placeholder)));

  // Move 1 leader to ts1.
  MoveTabletLeader(tablets_[2].get(), ts_descs_[1]);
  LOG(INFO) << "Leader distribution: 2 2 0";

  // Clear leader blacklist.
  ClearLeaderBlacklist();
  LOG(INFO) << "Leader distribution: 2 2 0. Leader Blacklist cleared.";

  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());

  // With ts2 no more leader blacklisted, a leader on ts0 or ts1 should be moved to ts2.
  expected_from_ts = "";
  expected_to_ts = ts_descs_[2]->permanent_uuid();
  TestMoveLeader(&placeholder, expected_from_ts, expected_to_ts);
  ASSERT_FALSE(ASSERT_RESULT(HandleLeaderMoves(&placeholder, &placeholder, &placeholder)));

  // Move 1 leader to ts2.
  for (const auto& tablet : tablets_) {
    if (tablet.get()->id() == placeholder) {
      MoveTabletLeader(tablet.get(), ts_descs_[2]);
      break;
    }
  }
  LOG(INFO) << "Leader distribution: 2 1 1 -OR- 1 2 1";
}

// Global leader balancing moves a leader when the per-table leader variance is below the minimum
// but the global one is not. Tablets of tables the run skipped are missing from the global counts,
// but unlike for tablet moves they do not widen the global minimum, as a leader move is cheap to
// reverse.
TEST_F(LoadBalancerMockedTest, GlobalLeaderBalancingNotWidenedBySkippedTablets) {
  PrepareTestStateMultiAz();
  // The main table's leaders are on ts0, ts1, ts2, ts0: per-table leader loads 2 1 1.
  // The extra table's 4 leaders are all on ts0: global leader loads 6 1 1.
  const auto extra = ASSERT_RESULT(CreateExtraTable("extra_table", 4, ts_descs_[0]));
  const auto analyze = [&]() -> Status {
    RETURN_NOT_OK(ResetLoadBalancerAndAnalyzeTablets());
    return AnalyzeAdditionalTable(extra.table);
  };
  const auto& ts0 = ts_descs_[0]->permanent_uuid();
  std::string tablet_id, from_ts, to_ts;

  // The per-table variance of 1 is below the minimum, and global balancing is not allowed yet.
  ASSERT_OK(analyze());
  ASSERT_FALSE(ASSERT_RESULT(HandleLeaderMoves(&tablet_id, &from_ts, &to_ts)));

  // Once allowed, the global variance of 5 moves a leader off ts0.
  SetCanPerformGlobalOperations(true);
  TestMoveLeader(&tablet_id, ts0, "" /* expected_to_ts */);

  // Skipped tablets do not widen the minimum: a widened bar of 2 + 4 = 6 would exceed the
  // variance, but the leader still moves.
  ASSERT_OK(analyze());
  SetNumTabletsInSkippedTables(4);
  TestMoveLeader(&tablet_id, ts0, "" /* expected_to_ts */);
}

class LoadBalancerMockedTestFiveTablets : public LoadBalancerMockedTest {
 protected:
  int NumTablets() const override { return 5; }
};

// The same for tablet moves. With 5 tablets at RF3 on 4 tservers the per-table load is 3 4 4 4,
// so no per-table move is possible. An extra table that avoids ts0 makes the global load 3 6 6 6.
TEST_F(LoadBalancerMockedTestFiveTablets, GlobalLoadBalancingWidenedBySkippedTablets) {
  std::vector<std::shared_ptr<TSDescriptor>> ts_descs;
  for (int i = 0; i < 4; ++i) {
    ts_descs.push_back(SetupTS(std::string(4, '0' + i), "a"));
  }
  PrepareTestState(ts_descs);
  replication_info_.mutable_live_replicas()->set_num_replicas(kDefaultNumReplicas);
  // PrepareTestState put a replica of every tablet on every tserver and the leader of tablet i on
  // ts i % 4. Drop that replica, so tablets 0 and 4 avoid ts0 and tablets 1, 2, 3 avoid ts1, ts2,
  // ts3, and lead each tablet from a tserver it is still on.
  for (size_t i = 0; i < tablets_.size(); ++i) {
    RemoveReplica(tablets_[i].get(), ts_descs_[i % 4]);
    MoveTabletLeader(tablets_[i].get(), ts_descs_[(i + 1) % 4]);
  }
  const auto extra = ASSERT_RESULT(CreateExtraTable("extra_table", 2, ts_descs_[1]));
  for (const auto& tablet : extra.tablets) {
    RemoveReplica(tablet.get(), ts_descs_[0]);
  }
  const auto analyze = [&]() -> Status {
    RETURN_NOT_OK(ResetLoadBalancerAndAnalyzeTablets());
    return AnalyzeAdditionalTable(extra.table);
  };
  const auto& ts0 = ts_descs_[0]->permanent_uuid();
  std::string tablet_id, from_ts, to_ts;

  // The per-table variance of 1 is below the minimum, and global balancing is not allowed yet.
  ASSERT_OK(analyze());
  ASSERT_FALSE(ASSERT_RESULT(HandleAddReplicas(&tablet_id, &from_ts, &to_ts)));

  // Once allowed, the global variance of 3 moves a tablet to ts0.
  SetCanPerformGlobalOperations(true);
  ASSERT_TRUE(ASSERT_RESULT(HandleAddReplicas(&tablet_id, &from_ts, &to_ts)));
  ASSERT_EQ(to_ts, ts0);

  // Skipped tablets widen the minimum: 2 + 2 = 4 exceeds the variance, 2 + 1 = 3 does not.
  ASSERT_OK(analyze());
  SetNumTabletsInSkippedTables(2);
  ASSERT_FALSE(ASSERT_RESULT(HandleAddReplicas(&tablet_id, &from_ts, &to_ts)));
  SetNumTabletsInSkippedTables(1);
  ASSERT_TRUE(ASSERT_RESULT(HandleAddReplicas(&tablet_id, &from_ts, &to_ts)));
  ASSERT_EQ(to_ts, ts0);
}

class LoadBalancerMockedTestManyTablets : public LoadBalancerMockedTest {
 protected:
  int NumTablets() const override { return 40; }
};

TEST_F(LoadBalancerMockedTestManyTablets, SizeAwareBalancing) {
  google::SetVLOGLevel("cluster_balance", 4);
  google::SetVLOGLevel("cluster_balance_util", 4);
  PrepareTestStateSingleAz();
  auto new_ts = ts_descs_.emplace_back(SetupTS("3333", "a"));

  // We should schedule two tablet moves because we want 100 MB of tablet movement and each tablet
  // is 40 MB. The minimum number of remote bootstraps is set to 1 so that we are constrained by
  // the data limit.
  GetOptions()->kMaxInboundBytesPerTs = 100_MB;
  GetOptions()->kMinInboundRemoteBootstrapsPerTs = 1;
  for (auto& tablet : tablets_) {
    SetTabletReplicaSizes(tablet, 40_MB);
  }
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  std::string tablet_id, from_ts, to_ts;

  // Should be able to schedule exactly two moves.
  ASSERT_TRUE(ASSERT_RESULT(HandleAddReplicas(&tablet_id, &from_ts, &to_ts)));
  ASSERT_EQ(to_ts, new_ts->permanent_uuid());
  ASSERT_TRUE(ASSERT_RESULT(HandleAddReplicas(&tablet_id, &from_ts, &to_ts)));
  ASSERT_EQ(to_ts, new_ts->permanent_uuid());
  ASSERT_FALSE(ASSERT_RESULT(HandleAddReplicas(&tablet_id, &from_ts, &to_ts)));

  // If we bump the data limit to 120 MB, we should be able to add one more tablet.
  GetOptions()->kMaxInboundBytesPerTs = 120_MB;
  ASSERT_TRUE(ASSERT_RESULT(HandleAddReplicas(&tablet_id, &from_ts, &to_ts)));
  ASSERT_EQ(to_ts, new_ts->permanent_uuid());
  ASSERT_FALSE(ASSERT_RESULT(HandleAddReplicas(&tablet_id, &from_ts, &to_ts)));
}

TEST_F(LoadBalancerMockedTestManyTablets, SizeAwareBalancingMinRbs) {
  PrepareTestStateSingleAz();
  auto new_ts = ts_descs_.emplace_back(SetupTS("3333", "a"));
  for (auto& tablet : tablets_) {
    SetTabletReplicaSizes(tablet, 101_MB);
  }
  GetOptions()->kMaxInboundBytesPerTs = 100_MB;
  GetOptions()->kMinInboundRemoteBootstrapsPerTs = 2;
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());

  // Even though each tablet is larger than the inbound bytes limit, we should still add replicas
  // until we have the minimum number of remote bootstraps.
  std::string tablet_id, from_ts, to_ts;
  ASSERT_TRUE(ASSERT_RESULT(HandleAddReplicas(&tablet_id, &from_ts, &to_ts)));
  ASSERT_EQ(to_ts, new_ts->permanent_uuid());
  ASSERT_TRUE(ASSERT_RESULT(HandleAddReplicas(&tablet_id, &from_ts, &to_ts)));
  ASSERT_EQ(to_ts, new_ts->permanent_uuid());
  ASSERT_FALSE(ASSERT_RESULT(HandleAddReplicas(&tablet_id, &from_ts, &to_ts)));
}

TEST_F(LoadBalancerMockedTestManyTablets, SizeAwareBalancingNoSizeData) {
  PrepareTestStateSingleAz();
  auto new_ts = ts_descs_.emplace_back(SetupTS("3333", "a"));
  GetOptions()->kMaxInboundBytesPerTs = 100_MB;
  GetOptions()->kMinInboundRemoteBootstrapsPerTs = 1;
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());

  // Should only schedule the minimum number of moves because we conservatively estimate the size of
  // a tablet with no data to be 1 GB.
  std::string tablet_id, from_ts, to_ts;
  ASSERT_TRUE(ASSERT_RESULT(HandleAddReplicas(&tablet_id, &from_ts, &to_ts)));
  ASSERT_EQ(to_ts, new_ts->permanent_uuid());
  ASSERT_FALSE(ASSERT_RESULT(HandleAddReplicas(&tablet_id, &from_ts, &to_ts)));
}

TEST_F(LoadBalancerMockedTestManyTablets, DiskFullAccountsForStartingReplicas) {
  PrepareTestStateSingleAz();
  auto new_ts = ts_descs_.emplace_back(SetupTS("3333", "a"));
  for (auto& tablet : tablets_) {
    SetTabletReplicaSizes(tablet, 10_MB);
  }
  // Isolate the disk check from the inbound bytes limit.
  GetOptions()->kMaxInboundBytesPerTs = 10_GB;
  // Empty tserver, 95 MB usable (5% min free of 100 MB). Starting replicas are not in reported
  // usage yet, but still count toward capacity, so only nine 10 MB adds fit.
  SetTsDiskUsage(new_ts, 0, 100_MB);
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());

  std::string tablet_id, from_ts, to_ts;
  for (int i = 0; i < 9; ++i) {
    ASSERT_TRUE(ASSERT_RESULT(HandleAddReplicas(&tablet_id, &from_ts, &to_ts)));
    ASSERT_EQ(to_ts, new_ts->permanent_uuid());
  }
  ASSERT_FALSE(ASSERT_RESULT(HandleAddReplicas(&tablet_id, &from_ts, &to_ts)));
}

TEST_F(LoadBalancerMockedTestManyTablets, SizeAwareBalancingManyTablets) {
  PrepareTestStateSingleAz();
  auto new_ts = ts_descs_.emplace_back(SetupTS("3333", "a"));
  for (auto& tablet : tablets_) {
    SetTabletReplicaSizes(tablet, 1_MB);
  }
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());

  // With default flags and small tablet sizes, we should be able to move 20 tablets in the first
  // run. At the 21st tablet, the accounting for over-replication will prevent further moves
  // because we account for the over-replication on all tservers since we don't know which we will
  // remove from: 40 tablets - 20 over-replicated tablets = 20 tablets of load on the source.
  std::string tablet_id, from_ts, to_ts;
  for (int i = 0; i < 20; ++i) {
    ASSERT_TRUE(ASSERT_RESULT(HandleAddReplicas(&tablet_id, &from_ts, &to_ts)));
    ASSERT_EQ(to_ts, new_ts->permanent_uuid());
  }
  // If we start tracking over-replication on just one tserver, we should remove the following line
  // and assert that we can move all 30 tablets in one run.
  ASSERT_FALSE(ASSERT_RESULT(HandleAddReplicas(&tablet_id, &from_ts, &to_ts)));
}

TEST_F(LoadBalancerMockedTest, DiskFullTserverRejectedAsDestination) {
  PrepareTestStateSingleAz();
  auto new_ts = ts_descs_.emplace_back(SetupTS("3333", "a"));
  for (auto& tablet : tablets_) {
    SetTabletReplicaSizes(tablet, 10_MB);
  }
  // 4% free, below the 5% min.
  SetTsDiskUsage(new_ts, 96_MB, 100_MB);
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());

  // The new tserver is the only tserver with fewer tablets than the others, so if it is rejected
  // there is nowhere left to move a replica to.
  std::string tablet_id, from_ts, to_ts;
  ASSERT_FALSE(ASSERT_RESULT(HandleAddReplicas(&tablet_id, &from_ts, &to_ts)));
}

TEST_F(LoadBalancerMockedTest, DiskFullTserverAcceptedWhenCheckDisabled) {
  google::FlagSaver flag_saver;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_load_balancer_min_free_disk_space_pct) = 0;

  PrepareTestStateSingleAz();
  auto new_ts = ts_descs_.emplace_back(SetupTS("3333", "a"));
  for (auto& tablet : tablets_) {
    SetTabletReplicaSizes(tablet, 10_MB);
  }
  SetTsDiskUsage(new_ts, 96_MB, 100_MB);
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());

  std::string tablet_id, from_ts, to_ts;
  ASSERT_TRUE(ASSERT_RESULT(HandleAddReplicas(&tablet_id, &from_ts, &to_ts)));
  ASSERT_EQ(to_ts, new_ts->permanent_uuid());
}

TEST_F(LoadBalancerMockedTest, UnknownDiskCapacityTserverAcceptedAsDestination) {
  PrepareTestStateSingleAz();
  auto new_ts = ts_descs_.emplace_back(SetupTS("3333", "a"));
  for (auto& tablet : tablets_) {
    SetTabletReplicaSizes(tablet, 10_MB);
  }
  // Unknown capacity (no path metrics) must not block adds.
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());

  std::string tablet_id, from_ts, to_ts;
  ASSERT_TRUE(ASSERT_RESULT(HandleAddReplicas(&tablet_id, &from_ts, &to_ts)));
  ASSERT_EQ(to_ts, new_ts->permanent_uuid());
}

TEST_F(LoadBalancerMockedTest, DiskFullTserverDoesNotStopBalancing) {
  PrepareTestStateSingleAz();
  // Two under-loaded tservers: one full, one with space. Give the one with space a single replica
  // so that the full one sorts first on load alone and is the first destination tried, rather
  // than leaving the order to the uuid tie-break. The replica is shifted off 2222 instead of
  // added as a fourth copy so tablet 0 stays at RF and out of the over-replicated set.
  auto full_ts = ts_descs_.emplace_back(SetupTS("3333", "a"));
  auto spacious_ts = ts_descs_.emplace_back(SetupTS("4444", "a"));
  RemoveReplica(tablets_[0].get(), ts_descs_[2]);
  AddRunningReplica(tablets_[0].get(), spacious_ts);
  for (auto& tablet : tablets_) {
    SetTabletReplicaSizes(tablet, 10_MB);
  }
  // 4% free, below the 5% min.
  SetTsDiskUsage(full_ts, 96_MB, 100_MB);
  SetTsDiskUsage(spacious_ts, 0, 100_MB);
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());

  // Premise: by the balancer's own check the full tserver can take no tablet and the other can.
  // The check is given a source, as on the move path: without one it counts a fourth replica
  // against the single placement block's maximum of RF and rejects before looking at disk.
  for (const auto& tablet : tablets_) {
    ASSERT_FALSE(ASSERT_RESULT(CanAddTabletToTabletServer(
        tablet->tablet_id(), full_ts->permanent_uuid(), "1111" /* from_ts */)));
  }
  ASSERT_TRUE(ASSERT_RESULT(CanAddTabletToTabletServer(
      tablets_[1]->tablet_id(), spacious_ts->permanent_uuid(), "1111" /* from_ts */)));

  // Sorted load is 3333 (0), 4444 (1), 2222 (3), 0000 (4), 1111 (4). Every source is tried
  // against 3333 and rejected. The balancer must then go on to 4444 instead of giving up.
  std::string tablet_id, from_ts, to_ts;
  size_t moves = 0;
  while (ASSERT_RESULT(HandleAddReplicas(&tablet_id, &from_ts, &to_ts))) {
    ASSERT_LT(moves++, tablets_.size());
    ASSERT_EQ(to_ts, spacious_ts->permanent_uuid());
    // From one of the busiest tservers.
    ASSERT_TRUE(from_ts == "0000" || from_ts == "1111") << from_ts;
  }
  ASSERT_GE(moves, 1);
}

TEST_F(LoadBalancerMockedTest, DiskCheckSkipsOversizedTabletOnSameSource) {
  PrepareTestStateSingleAz();
  auto new_ts = ts_descs_.emplace_back(SetupTS("3333", "a"));
  const auto& big_tablet = tablets_[0];
  SetTabletReplicaSizes(big_tablet, 50_MB);
  for (size_t i = 1; i < tablets_.size(); ++i) {
    SetTabletReplicaSizes(tablets_[i], 10_MB);
  }
  // 95 MB usable with 60 MB in use: the 50 MB tablet is rejected, a 10 MB one fits.
  SetTsDiskUsage(new_ts, 60_MB, 100_MB);
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  // The source keeps the per-block maximum out of the way, see DiskFullTserverDoesNotStopBalancing.
  ASSERT_FALSE(ASSERT_RESULT(CanAddTabletToTabletServer(
      big_tablet->tablet_id(), new_ts->permanent_uuid(), "2222" /* from_ts */)));
  ASSERT_TRUE(ASSERT_RESULT(CanAddTabletToTabletServer(
      tablets_[1]->tablet_id(), new_ts->permanent_uuid(), "2222" /* from_ts */)));

  // Every source holds the big tablet. Rejecting it must not end the scan of that source's other
  // tablets.
  std::string tablet_id, from_ts, to_ts;
  size_t moves = 0;
  while (ASSERT_RESULT(HandleAddReplicas(&tablet_id, &from_ts, &to_ts))) {
    ASSERT_LT(moves++, tablets_.size());
    ASSERT_EQ(to_ts, new_ts->permanent_uuid());
    ASSERT_NE(tablet_id, big_tablet->tablet_id());
  }
  ASSERT_GE(moves, 1);
}

TEST_F(LoadBalancerMockedTestFiveTablets, DiskCheckTriesNextSourceForSameDestination) {
  // Tablet layout, with tserver 0000 holding every big tablet and nothing else:
  //   t0 (50 MB): 0000, 1111, 2222
  //   t1 (50 MB): 0000, 1111, 3333
  //   t2 (50 MB): 0000, 2222, 4444
  //   t3 (50 MB): 0000, 3333, 4444
  //   t4 (10 MB): 1111, 2222, 4444
  // Loads: 0000=4, 1111=3, 2222=3, 3333=2, 4444=3. Each tablet keeps its leader (tserver i for
  // tablet i).
  TSDescriptorVector tservers = {
      SetupTS("0000", "a"), SetupTS("1111", "a"), SetupTS("2222", "a"), SetupTS("3333", "a"),
      SetupTS("4444", "a")};
  PrepareTestState(tservers);
  const std::vector<std::set<TabletServerId>> layouts = {
      {"0000", "1111", "2222"},
      {"0000", "1111", "3333"},
      {"0000", "2222", "4444"},
      {"0000", "3333", "4444"},
      {"1111", "2222", "4444"}};
  ASSERT_EQ(layouts.size(), tablets_.size());
  for (size_t i = 0; i < layouts.size(); ++i) {
    KeepOnlyReplicasOn(tablets_[i].get(), layouts[i]);
  }
  const auto& small_tablet = tablets_[4];
  for (size_t i = 0; i < 4; ++i) {
    SetTabletReplicaSizes(tablets_[i], 50_MB);
  }
  SetTabletReplicaSizes(small_tablet, 10_MB);

  // Destination with room for a small tablet only: 95 MB usable, 60 MB in use.
  auto new_ts = ts_descs_.emplace_back(SetupTS("5555", "a"));
  SetTsDiskUsage(new_ts, 60_MB, 100_MB);
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  // The source keeps the per-block maximum out of the way, see DiskFullTserverDoesNotStopBalancing.
  ASSERT_FALSE(ASSERT_RESULT(CanAddTabletToTabletServer(
      tablets_[0]->tablet_id(), new_ts->permanent_uuid(), "0000" /* from_ts */)));
  ASSERT_TRUE(ASSERT_RESULT(CanAddTabletToTabletServer(
      small_tablet->tablet_id(), new_ts->permanent_uuid(), "4444" /* from_ts */)));

  // The busiest source, 0000, is tried first and has nothing that fits. The balancer must go on
  // to the next source for the same destination rather than give up on it.
  std::string tablet_id, from_ts, to_ts;
  ASSERT_TRUE(ASSERT_RESULT(HandleAddReplicas(&tablet_id, &from_ts, &to_ts)));
  ASSERT_EQ(tablet_id, small_tablet->tablet_id());
  ASSERT_EQ(to_ts, new_ts->permanent_uuid());
  ASSERT_NE(from_ts, "0000");
}

class LoadBalancerRF5MockedTest : public LoadBalancerMockedTest {
  int NumReplicas() const override { return 5; }
};

class LoadBalancerRF5MaxReplicasMockedTest : public LoadBalancerRF5MockedTest {
  int NumTablets() const override { return 1; }
};

TEST_F(LoadBalancerRF5MaxReplicasMockedTest, RepairPlacementAboveMaximum) {
  TSDescriptorVector tservers = {
      SetupTS("a000", "a"), SetupTS("a001", "a"), SetupTS("a002", "a"), SetupTS("a003", "a"),
      SetupTS("b000", "b"), SetupTS("b001", "b"),
      SetupTS("c000", "c"), SetupTS("c001", "c")};
  PrepareTestState(tservers);
  SetupClusterConfig({"a", "b", "c"}, &replication_info_, /* num_replicas */ 5);
  for (auto& block : *replication_info_.mutable_live_replicas()->mutable_placement_blocks()) {
    block.set_max_num_replicas(2);
  }

  // Shape the tablet to a(3), b(1), c(1): at its replication factor, but above the maximum in a.
  KeepOnlyReplicasOn(tablets_[0].get(), {"a000", "a001", "a002", "b000", "c000"});
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());

  std::string tablet_id, from_ts, to_ts;
  // The tablet is at its target replication factor, so nothing is over-replicated. The maximum
  // violation must be repaired add-before-remove: a bare remove would under-replicate the tablet.
  ASSERT_FALSE(ASSERT_RESULT(HandleRemoveReplicas(&tablet_id, &from_ts)));
  ASSERT_FALSE(ASSERT_RESULT(CanAddTabletToTabletServer(tablets_[0]->tablet_id(), "a003")));
  ASSERT_TRUE(ASSERT_RESULT(HandleAddReplicas(&tablet_id, &from_ts, &to_ts)));
  ASSERT_EQ(tablets_[0]->tablet_id(), tablet_id);
  ASSERT_TRUE(from_ts == "a000" || from_ts == "a001" || from_ts == "a002");
  ASSERT_TRUE(to_ts == "b001" || to_ts == "c001");

  auto find_tserver = [&tservers](const TabletServerId& uuid) {
    return *std::find_if(tservers.begin(), tservers.end(), [&uuid](const auto& ts) {
      return ts->permanent_uuid() == uuid;
    });
  };
  AddRunningReplica(tablets_[0].get(), find_tserver(to_ts));
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());

  ASSERT_TRUE(ASSERT_RESULT(HandleRemoveReplicas(&tablet_id, &from_ts)));
  ASSERT_TRUE(from_ts == "a000" || from_ts == "a001" || from_ts == "a002");
  RemoveReplica(tablets_[0].get(), find_tserver(from_ts));
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());

  const auto remaining_source = from_ts == "a000" ? "a001" : "a000";
  ASSERT_FALSE(ASSERT_RESULT(CanAddTabletToTabletServer(tablets_[0]->tablet_id(), "a003")));
  ASSERT_TRUE(ASSERT_RESULT(
      CanAddTabletToTabletServer(tablets_[0]->tablet_id(), "a003", remaining_source)));
}

TEST_F(LoadBalancerRF5MaxReplicasMockedTest, UnderReplicationPrioritizedOverMaxPlacement) {
  // A tablet that is both under-replicated (a placement is missing replicas) and above a
  // placement maximum must have its under-replication fixed first.
  TSDescriptorVector tservers = {
      SetupTS("a000", "a"), SetupTS("a001", "a"), SetupTS("a002", "a"),
      SetupTS("b000", "b"),
      SetupTS("c000", "c"), SetupTS("c001", "c")};
  PrepareTestState(tservers);
  SetupClusterConfig({"a", "b", "c"}, &replication_info_, /* num_replicas */ 5);
  for (auto& block : *replication_info_.mutable_live_replicas()->mutable_placement_blocks()) {
    block.set_max_num_replicas(2);
  }

  // Shape the tablet to a(3), b(1), c(0): 4 replicas, under-replicated in c and above the
  // maximum in a.
  KeepOnlyReplicasOn(tablets_[0].get(), {"a000", "a001", "a002", "b000"});
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());

  // The over-max repair path (part of HandleAddReplicas) must not act on a tablet that is
  // missing replicas: the first action is the add into the under-replicated placement c.
  std::string tablet_id, from_ts, to_ts;
  ASSERT_FALSE(ASSERT_RESULT(HandleAddReplicas(&tablet_id, &from_ts, &to_ts)));
  ASSERT_TRUE(ASSERT_RESULT(HandleOneAddIfMissingPlacement(tablet_id, to_ts)));
  ASSERT_EQ(tablets_[0]->tablet_id(), tablet_id);
  ASSERT_TRUE(to_ts == "c000" || to_ts == "c001");

  auto find_tserver = [&tservers](const TabletServerId& uuid) {
    return *std::find_if(tservers.begin(), tservers.end(), [&uuid](const auto& ts) {
      return ts->permanent_uuid() == uuid;
    });
  };

  // Once the under-replication is repaired, the balancer moves a replica out of the over-max
  // placement a (add first, to the remaining tserver in c).
  AddRunningReplica(tablets_[0].get(), find_tserver(to_ts));
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  const auto remaining_c_ts = to_ts == "c000" ? "c001" : "c000";
  ASSERT_TRUE(ASSERT_RESULT(HandleAddReplicas(&tablet_id, &from_ts, &to_ts)));
  ASSERT_EQ(tablets_[0]->tablet_id(), tablet_id);
  ASSERT_TRUE(from_ts == "a000" || from_ts == "a001" || from_ts == "a002");
  ASSERT_EQ(to_ts, remaining_c_ts);

  // And once that add completes, the now over-replicated tablet drops a replica from a.
  AddRunningReplica(tablets_[0].get(), find_tserver(to_ts));
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  ASSERT_TRUE(ASSERT_RESULT(HandleRemoveReplicas(&tablet_id, &from_ts)));
  ASSERT_TRUE(from_ts == "a000" || from_ts == "a001" || from_ts == "a002");
}

class LoadBalancerMaxReplicasBlacklistMockedTest : public LoadBalancerMockedTest {
  int NumTablets() const override { return 1; }
};

TEST_F(LoadBalancerMaxReplicasBlacklistMockedTest, BlacklistedMoveAllowedAtMaxPlacement) {
  // Draining a blacklisted tserver must not be blocked by max_num_replicas: a same-block move
  // temporarily exceeds the maximum (add-before-remove) and completes.
  TSDescriptorVector tservers = {
      SetupTS("a000", "a"), SetupTS("a001", "a"),
      SetupTS("b000", "b"),
      SetupTS("c000", "c")};
  PrepareTestState(tservers);
  SetupClusterConfig({"a", "b", "c"}, &replication_info_, /* num_replicas */ 3);
  for (auto& block : *replication_info_.mutable_live_replicas()->mutable_placement_blocks()) {
    block.set_max_num_replicas(1);
  }
  // Shape the tablet to a000, b000, c000 and blacklist a000.
  KeepOnlyReplicasOn(tablets_[0].get(), {"a000", "b000", "c000"});
  blacklist_.add_hosts()->set_host("a000");
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());

  // A regular add to a001 is rejected: placement a is at its maximum.
  ASSERT_FALSE(ASSERT_RESULT(CanAddTabletToTabletServer(tablets_[0]->tablet_id(), "a001")));
  // But the blacklist-driven move from a000 is allowed through, because the remove that follows
  // restores the placement to its maximum.
  ASSERT_TRUE(ASSERT_RESULT(
      CanAddTabletToTabletServer(tablets_[0]->tablet_id(), "a001", "a000")));
  std::string tablet_id, from_ts, to_ts;
  ASSERT_TRUE(ASSERT_RESULT(HandleAddReplicas(&tablet_id, &from_ts, &to_ts)));
  ASSERT_EQ(tablets_[0]->tablet_id(), tablet_id);
  ASSERT_EQ(from_ts, "a000");
  ASSERT_EQ(to_ts, "a001");

  // Once the add completes, the blacklisted replica is removed.
  AddRunningReplica(tablets_[0].get(), tservers[1]);
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  ASSERT_TRUE(ASSERT_RESULT(HandleRemoveReplicas(&tablet_id, &from_ts)));
  ASSERT_EQ(tablets_[0]->tablet_id(), tablet_id);
  ASSERT_EQ(from_ts, "a000");
}

TEST_F(LoadBalancerMaxReplicasBlacklistMockedTest, RemoveBlacklistedReplicaFromBlockOverMaximum) {
  TSDescriptorVector tservers = {
      SetupTS("p000", "a"), SetupTS("p001", "a"),
      SetupTS("b000", "b"), SetupTS("b001", "b"),
      SetupTS("c000", "c")};
  PrepareTestState(tservers);
  SetupClusterConfig({"a", "b", "c"}, &replication_info_, /* num_replicas */ 3);
  replication_info_.mutable_live_replicas()->mutable_placement_blocks(0)->set_max_num_replicas(1);
  // Zone a is over its maximum of 1, zone b is above its minimum, and each has a blacklisted
  // replica. b000 sorts first, but removing it would leave zone a over its maximum.
  blacklist_.add_hosts()->set_host("p000");
  blacklist_.add_hosts()->set_host("b000");
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  TestRemoveLoad(tablets_[0]->tablet_id(), "p000");
}

TEST_F(LoadBalancerMaxReplicasBlacklistMockedTest, KeepBlacklistedReplicaAtBlockMinimum) {
  TSDescriptorVector tservers = {
      SetupTS("a000", "a"), SetupTS("a001", "a"), SetupTS("b000", "b"), SetupTS("b001", "b"),
      SetupTS("c000", "c")};
  PrepareTestState(tservers);
  SetupClusterConfig({"a", "b", "c"}, &replication_info_, /* num_replicas */ 3);
  // The tablet is over-replicated in zone b, e.g. by a move that was in flight when a000 was
  // blacklisted. a000 is zone a's only replica and a001 can replace it, so the remove comes from
  // zone b.
  KeepOnlyReplicasOn(tablets_[0].get(), {"a000", "b000", "b001", "c000"});
  blacklist_.add_hosts()->set_host("a000");
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  std::string tablet_id, from_ts;
  ASSERT_TRUE(ASSERT_RESULT(HandleRemoveReplicas(&tablet_id, &from_ts)));
  ASSERT_EQ(tablet_id, tablets_[0]->tablet_id());
  ASSERT_TRUE(from_ts == "b000" || from_ts == "b001") << from_ts;
}

TEST_F(LoadBalancerMaxReplicasBlacklistMockedTest, KeepBlacklistedReplicaWhileTabletIsAdded) {
  TSDescriptorVector tservers = {
      SetupTS("a000", "a"), SetupTS("a001", "a"), SetupTS("b000", "b"), SetupTS("b001", "b"),
      SetupTS("c000", "c")};
  PrepareTestState(tservers);
  SetupClusterConfig({"a", "b", "c"}, &replication_info_, /* num_replicas */ 3);
  KeepOnlyReplicasOn(tablets_[0].get(), {"a000", "b000", "b001", "c000"});
  blacklist_.add_hosts()->set_host("a000");
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  // An add of the tablet already made this run does not mean a001 cannot replace a000, so the
  // surplus zone b replica is the one removed.
  MarkTabletAddedForTest(tablets_[0]->tablet_id());
  std::string tablet_id, from_ts;
  ASSERT_TRUE(ASSERT_RESULT(HandleRemoveReplicas(&tablet_id, &from_ts)));
  ASSERT_TRUE(from_ts == "b000" || from_ts == "b001") << from_ts;
}

TEST_F(LoadBalancerMaxReplicasBlacklistMockedTest, RemoveFromBlockOverMaximumFirst) {
  TSDescriptorVector tservers = {
      SetupTS("a000", "a"), SetupTS("a001", "a"), SetupTS("b000", "b"), SetupTS("c000", "c")};
  PrepareTestState(tservers);
  SetupClusterConfig({"a", "b", "c"}, &replication_info_, /* num_replicas */ 3);
  replication_info_.mutable_live_replicas()->mutable_placement_blocks(0)->set_max_num_replicas(1);
  // Zone a is over its maximum. b000 is blacklisted and nothing in zone b can replace it, but it
  // was not replaced in another block either, so a zone a replica goes first.
  blacklist_.add_hosts()->set_host("b000");
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  std::string tablet_id, from_ts;
  ASSERT_TRUE(ASSERT_RESULT(HandleRemoveReplicas(&tablet_id, &from_ts)));
  ASSERT_TRUE(from_ts == "a000" || from_ts == "a001") << from_ts;
}

TEST_F(LoadBalancerMaxReplicasBlacklistMockedTest, DrainFallsBackToAnotherBlockWithinMaximum) {
  TSDescriptorVector tservers = {
      SetupTS("a000", "a"), SetupTS("b000", "b"), SetupTS("b001", "b"), SetupTS("c000", "c")};
  PrepareTestState(tservers);
  SetupClusterConfig({"a", "b", "c"}, &replication_info_, /* num_replicas */ 3);
  KeepOnlyReplicasOn(tablets_[0].get(), {"a000", "b000", "c000"});
  blacklist_.add_hosts()->set_host("a000");
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());

  // Zone a has no other tserver, and zone b is under its maximum, so the replica moves to zone b.
  std::string tablet_id, from_ts, to_ts;
  ASSERT_TRUE(ASSERT_RESULT(HandleAddReplicas(&tablet_id, &from_ts, &to_ts)));
  ASSERT_EQ(from_ts, "a000");
  ASSERT_EQ(to_ts, "b001");

  // Once the add completes, a000 is removed although zone a drops below its minimum: nothing in
  // zone a could replace it, and removing a zone b replica would only repeat the move.
  AddRunningReplica(tablets_[0].get(), tservers[2]);
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  TestRemoveLoad(tablets_[0]->tablet_id(), "a000");

  // With zone b capped at one replica, the fallback is not allowed, and a000 keeps its replica.
  RemoveReplica(tablets_[0].get(), tservers[2]);
  for (auto& block : *replication_info_.mutable_live_replicas()->mutable_placement_blocks()) {
    block.set_max_num_replicas(1);
  }
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  ASSERT_FALSE(ASSERT_RESULT(HandleAddReplicas(&tablet_id, &from_ts, &to_ts)));
}

class LoadBalancerRF5MaxReplicasManyTabletsMockedTest : public LoadBalancerRF5MockedTest {
  int NumTablets() const override { return 4; }
};

TEST_F(LoadBalancerRF5MaxReplicasManyTabletsMockedTest, BalancedLoadStillRepairsOverMaxPlacement) {
  // Construct a layout where every tserver hosts exactly two replicas of this table (so plain
  // load balancing sees nothing to do), yet every tablet individually has three replicas in
  // zone a, above the maximum of two. Only max_num_replicas enforcement can repair this.
  TSDescriptorVector tservers = {
      SetupTS("a000", "a"), SetupTS("a001", "a"), SetupTS("a002", "a"),
      SetupTS("a003", "a"), SetupTS("a004", "a"), SetupTS("a005", "a"),
      SetupTS("b000", "b"), SetupTS("b001", "b"),
      SetupTS("c000", "c"), SetupTS("c001", "c")};
  PrepareTestState(tservers);
  SetupClusterConfig({"a", "b", "c"}, &replication_info_, /* num_replicas */ 5);

  // Tablet layouts (each keeps 3 replicas in a, 1 in b, 1 in c; every tserver ends up with
  // exactly 2 replicas of this table):
  //   t0: a000, a001, a002, b000, c000
  //   t1: a003, a004, a005, b000, c000
  //   t2: a000, a001, a002, b001, c001
  //   t3: a003, a004, a005, b001, c001
  const std::vector<std::set<TabletServerId>> layouts = {
      {"a000", "a001", "a002", "b000", "c000"},
      {"a003", "a004", "a005", "b000", "c000"},
      {"a000", "a001", "a002", "b001", "c001"},
      {"a003", "a004", "a005", "b001", "c001"}};
  ASSERT_EQ(layouts.size(), tablets_.size());
  for (size_t i = 0; i < layouts.size(); ++i) {
    KeepOnlyReplicasOn(tablets_[i].get(), layouts[i]);
  }

  // Without explicit maximums the load balancer considers this layout final: per-tserver load is
  // perfectly balanced and every placement has its minimum.
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  std::string tablet_id, from_ts, to_ts;
  ASSERT_FALSE(ASSERT_RESULT(HandleAddReplicas(&tablet_id, &from_ts, &to_ts)));
  ASSERT_FALSE(ASSERT_RESULT(HandleRemoveReplicas(&tablet_id, &from_ts)));

  // With maximums of two per block, the balancer starts moving replicas out of zone a for every
  // tablet, even though the load looks balanced.
  for (auto& block : *replication_info_.mutable_live_replicas()->mutable_placement_blocks()) {
    block.set_max_num_replicas(2);
  }
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  ASSERT_FALSE(ASSERT_RESULT(HandleRemoveReplicas(&tablet_id, &from_ts)));
  for (size_t i = 0; i < tablets_.size(); ++i) {
    ASSERT_TRUE(ASSERT_RESULT(HandleAddReplicas(&tablet_id, &from_ts, &to_ts)));
    ASSERT_EQ(from_ts[0], 'a');
    ASSERT_TRUE(to_ts[0] == 'b' || to_ts[0] == 'c');
  }
  // Each tablet can only be handled once per run.
  ASSERT_FALSE(ASSERT_RESULT(HandleAddReplicas(&tablet_id, &from_ts, &to_ts)));
}

TEST_F(LoadBalancerRF5MockedTest, TestUnderReplicatedPriority) {
  // Test that we prioritize more under-replicated tablets when adding replicas.
  PrepareTestStateMultiAz();
  // Setup cluster level placement to multiple AZs.
  SetupClusterConfig({"a", "b", "c", "d", "e"}, &replication_info_, /*rf*/ 5);

  auto leader_ts = ts_descs_[0];
  auto underreplicated_by_1_tablet = tablets_[0];
  auto underreplicated_by_2_tablet = tablets_[1];
  auto az_d_ts = ts_descs_[3];
  auto az_e_ts = ts_descs_[4];

  // Remove one replica from e for the first tablet.
  RemoveReplica(underreplicated_by_1_tablet.get(), az_e_ts);
  // Remove 2 replicas from e and d for the second tablet.
  RemoveReplica(underreplicated_by_2_tablet.get(), az_d_ts);
  RemoveReplica(underreplicated_by_2_tablet.get(), az_e_ts);

  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());

  std::string placeholder;
  std::string expected_tablet, expected_to_ts;
  // First should move the handle the most underreplicated tablet.
  // Will move to the e node since it has the least load and is underreplicated.
  expected_tablet = underreplicated_by_2_tablet->tablet_id();
  expected_to_ts = az_e_ts->permanent_uuid();
  ASSERT_OK(TestAddLoad(expected_tablet, placeholder, expected_to_ts));

  // Next we move the next most underreplicated tablet.
  // Will move to the e node since it is underreplicated.
  expected_tablet = underreplicated_by_1_tablet->tablet_id();
  expected_to_ts = az_e_ts->permanent_uuid();
  ASSERT_OK(TestAddLoad(expected_tablet, placeholder, expected_to_ts));

  // Shouldn't perform any more moves (can't move a tablet multiple times in one run).
  ASSERT_FALSE(ASSERT_RESULT(HandleOneAddIfMissingPlacement(placeholder, placeholder)));
  ASSERT_NOK(TestAddLoad(placeholder, placeholder, placeholder));
}

class OptimalLoadDistributionTest : public YBTest {
 protected:
  Status AssertLoadDistribution(
      const std::vector<std::shared_ptr<TSDescriptor>>& ts_descs,
      const TsTableLoadMap& load_map, const std::vector<int>& expected_load) {
    if (expected_load.size() != ts_descs.size()) {
      return STATUS(InvalidArgument, "Expected load size doesn't match ts_descs_ size");
    }
    for (size_t i = 0; i < ts_descs.size(); i++) {
      SCHECK_EQ(load_map.at(ts_descs[i]->permanent_uuid()),
                expected_load[i], IllegalState,
                Format("Load for TS $0 does not match", ts_descs[i]->permanent_uuid()));
    }
    return Status::OK();
  }

  std::vector<std::shared_ptr<TSDescriptor>> SetupTservers(int rf) {
    std::vector<std::shared_ptr<TSDescriptor>> ts_descs;
    for (int i = 0; i < rf; ++i) {
      // Create TS with uuid 0000, 1111, etc and AZ a, b, etc.
      ts_descs.push_back(SetupTS(std::string(4, '0' + i), std::string(1, 'a' + i)));
    }
    return ts_descs;
  }

  ReplicationInfoPB GetReplicationInfo(std::vector<std::string> azs) {
    ReplicationInfoPB replication_info;
    SetupClusterConfig(azs, &replication_info);
    return replication_info;
  }
};

TEST_F(OptimalLoadDistributionTest, EvenDistribution) {
  auto ts_descs = SetupTservers(3);
  auto replication_info = GetReplicationInfo({"a", "b", "c"});
  TsTableLoadMap current_load = {};
  auto map = ASSERT_RESULT(CalculateOptimalLoadDistribution(
      ts_descs, replication_info.live_replicas(), current_load, 1));
  ASSERT_OK(AssertLoadDistribution(ts_descs, map, {1, 1, 1}));
  // Same test with more tablets.
  map = ASSERT_RESULT(CalculateOptimalLoadDistribution(
      ts_descs, replication_info.live_replicas(), current_load, 3));
  ASSERT_OK(AssertLoadDistribution(ts_descs, map, {3, 3, 3}));
}

TEST_F(OptimalLoadDistributionTest, UnevenTserverCount) {
  auto ts_descs = SetupTservers(3);
  auto replication_info = GetReplicationInfo({"a", "b", "c"});
  TsTableLoadMap current_load = {};
  // Add a new TS in AZ "c" and check the optimal load distribution.
  ts_descs.push_back(SetupTS("3333", "c"));
  auto map = ASSERT_RESULT(CalculateOptimalLoadDistribution(
      ts_descs, replication_info.live_replicas(), current_load, 2 /* num_tablets */));
  ASSERT_OK(AssertLoadDistribution(ts_descs, map, {2, 2, 1, 1}));
}

TEST_F(OptimalLoadDistributionTest, BreakTiesByCurrentLoad) {
  // With 3 tablets in each zone and two tservers in zone c, we should prefer to put the extra
  // tablet in zone c on the TS that already has more replicas.
  auto ts_descs = SetupTservers(3);
  ts_descs.push_back(SetupTS("3333", "c"));
  auto replication_info = GetReplicationInfo({"a", "b", "c"});
  TsTableLoadMap current_load = {};

  // Give the second tserver in zone c an extra replica to start.
  current_load[ts_descs[2]->permanent_uuid()] = 1;
  current_load[ts_descs[3]->permanent_uuid()] = 2;
  auto map = ASSERT_RESULT(CalculateOptimalLoadDistribution(
      ts_descs, replication_info.live_replicas(), current_load, 3 /* num_tablets */));
  ASSERT_OK(AssertLoadDistribution(ts_descs, map, {3, 3, 1, 2}));

  // Give the first tserver in zone c more load and the optimal distribution should change (to
  // minimize moves).
  current_load[ts_descs[2]->permanent_uuid()] = 2;
  current_load[ts_descs[3]->permanent_uuid()] = 1;
  map = ASSERT_RESULT(CalculateOptimalLoadDistribution(
      ts_descs, replication_info.live_replicas(), current_load, 3 /* num_tablets */));
  ASSERT_OK(AssertLoadDistribution(ts_descs, map, {3, 3, 2, 1}));
}

TEST_F(OptimalLoadDistributionTest, NotEnoughTservers) {
  auto ts_descs = SetupTservers(3);
  auto replication_info = GetReplicationInfo({"a", "b", "c"});
  TsTableLoadMap current_load = {};

  // No tservers to host the tablet.
  auto status = CalculateOptimalLoadDistribution(
      {}, replication_info.live_replicas(), current_load, 1);
  ASSERT_NOK(status);
  ASSERT_STR_CONTAINS(
      status.ToString(), "Not enough tservers to host the required number of replicas "
      "(have 0, need 3)");

  // There are enough tservers globally, but not enough in zone c.
  ts_descs.push_back(SetupTS("3333", "a"));
  status = CalculateOptimalLoadDistribution(
      {ts_descs[0], ts_descs[1], ts_descs[3]}, replication_info.live_replicas(), current_load,
      1);
  ASSERT_NOK(status);
  ASSERT_STR_CONTAINS(
      status.ToString(),
      "Not enough tservers to host the minimum number of replicas in placement block");
}

TEST_F(OptimalLoadDistributionTest, Slack) {
  // Set up replication state with slack.
  auto ts_descs = SetupTservers(3);
  auto replication_info = GetReplicationInfo({"a", "b", "c"});
  replication_info.mutable_live_replicas()->mutable_placement_blocks(0)->set_min_num_replicas(0);

  // Zone a should take all the slack load.
  TsTableLoadMap current_load = {};
  auto map = ASSERT_RESULT(CalculateOptimalLoadDistribution(
      ts_descs, replication_info.live_replicas(), current_load, 5));
  ASSERT_OK(AssertLoadDistribution(ts_descs, map, {5, 5, 5}));

  // With more tservers in zone b, zones a and b should share the slack load.
  ts_descs.push_back(SetupTS("3333", "b"));
  map = ASSERT_RESULT(CalculateOptimalLoadDistribution(
      ts_descs, replication_info.live_replicas(), current_load, 6));
  ASSERT_OK(AssertLoadDistribution(ts_descs, map, {4, 4, 6, 4}));
}

TEST_F(OptimalLoadDistributionTest, SlackManyTservers) {
  // Create a replication info with min_num_replicas = 1 in 2 zones, leaving one slack replica.
  auto replication_info = GetReplicationInfo({"a", "b"});
  replication_info.mutable_live_replicas()->set_num_replicas(3);

  // Create 5 tservers in zone a and 2 in zone b. Placing the slack replica in either zone should
  // still be optimal even though adding to zone a results in lower average load (0.4 and 0.5
  // tablets per tserver vs 0.2 and 1).
  std::vector<std::shared_ptr<TSDescriptor>> ts_descs;
  for (int i = 0; i < 5; i++) {
    ts_descs.push_back(SetupTS(Format("zone_a_ts$0", i), "a"));
  }
  // Add two tservers to zone b so zone b can host the slack replica too.
  ts_descs.push_back(SetupTS("zone_b_ts0", "b"));
  ts_descs.push_back(SetupTS("zone_b_ts1", "b"));

  // Place the slack replica in zone a. This should be optimal.
  TsTableLoadMap current_load = {
    {ts_descs[0]->permanent_uuid(), 1},
    {ts_descs[1]->permanent_uuid(), 1},
    {ts_descs[5]->permanent_uuid(), 1},
  };
  auto map = ASSERT_RESULT(CalculateOptimalLoadDistribution(
      ts_descs, replication_info.live_replicas(), current_load, 1));
  ASSERT_OK(AssertLoadDistribution(ts_descs, map, {1, 1, 0, 0, 0, 1, 0}));

  // Placing the slack replica in zone b should also be optimal.
  current_load = {
    {ts_descs[0]->permanent_uuid(), 1},
    {ts_descs[5]->permanent_uuid(), 1},
    {ts_descs[6]->permanent_uuid(), 1},
  };
  map = ASSERT_RESULT(CalculateOptimalLoadDistribution(
      ts_descs, replication_info.live_replicas(), current_load, 1));
  ASSERT_OK(AssertLoadDistribution(ts_descs, map, {1, 0, 0, 0, 0, 1, 1}));
}

TEST_F(OptimalLoadDistributionTest, SlackRf5) {
  // RF5 placement with 1 replica in zone a and b, 2 in zone c, and 1 slack replica.
  auto replication_info = GetReplicationInfo({"a", "b", "c"});
  replication_info.mutable_live_replicas()->set_num_replicas(5);
  replication_info.mutable_live_replicas()->mutable_placement_blocks(0)->set_min_num_replicas(1);
  replication_info.mutable_live_replicas()->mutable_placement_blocks(1)->set_min_num_replicas(1);
  replication_info.mutable_live_replicas()->mutable_placement_blocks(2)->set_min_num_replicas(2);

  // 5 tservers in each zone.
  std::vector<std::shared_ptr<TSDescriptor>> ts_descs;
  for (int i = 0; i < 5; i++) { ts_descs.push_back(SetupTS(Format("zone_a_ts$0", i), "a")); }
  for (int i = 0; i < 5; i++) { ts_descs.push_back(SetupTS(Format("zone_b_ts$0", i), "b")); }
  for (int i = 0; i < 5; i++) { ts_descs.push_back(SetupTS(Format("zone_c_ts$0", i), "c")); }

  // The slack should get spread across zones a and b.
  TsTableLoadMap current_load = {};
  auto map = ASSERT_RESULT(CalculateOptimalLoadDistribution(
      ts_descs, replication_info.live_replicas(), current_load, 30));
  for (int i = 0; i < 10; i++) { ASSERT_EQ(map.at(ts_descs[i]->permanent_uuid()), 9); }
  for (int i = 10; i < 15; i++) { ASSERT_EQ(map.at(ts_descs[i]->permanent_uuid()), 12); }
}

TEST_F(OptimalLoadDistributionTest, CalculateTableLoadDifference) {
  // Test with no difference.
  TsTableLoadMap current_load = {{"ts0", 1}, {"ts1", 1}, {"ts2", 1}};
  TsTableLoadMap goal_load =    {{"ts0", 1}, {"ts1", 1}, {"ts2", 1}};
  ASSERT_EQ(CalculateTableLoadDifference(current_load, goal_load), 0);

  // Test with some removes and adds. Only the adds should be reported.
  current_load = {{"ts0", 1}, {"ts1", 2}, {"ts2", 1}};
  goal_load =    {{"ts0", 1}, {"ts1", 1}, {"ts2", 2}};
  ASSERT_EQ(CalculateTableLoadDifference(current_load, goal_load), 1);

  // Missing tservers in either map should count as 0 load.
  current_load = {{"ts0", 1}, {"ts1", 1}};
  goal_load =    {{"ts1", 1}, {"ts2", 1}};
  ASSERT_EQ(CalculateTableLoadDifference(current_load, goal_load), 1);
}


// ---------------------------------------------------------------------------
// Tiered storage: the balancer tells replicas off their placement's tier to migrate.
// ---------------------------------------------------------------------------
class LoadBalancerTierMigrationTest : public LoadBalancerMockedTest {
 protected:
  // PrepareTieredState turns tiered storage on; restore it for the tests that follow.
  google::FlagSaver flag_saver_;

  // Re-registers a tserver with the given storage tiers, as its registration heartbeat would.
  void SetTsStorageTiers(
      const std::shared_ptr<TSDescriptor>& ts_desc, const std::vector<std::string>& tiers) {
    auto registration = ts_desc->GetTSRegistrationPB();
    registration.mutable_common()->clear_storage_tiers();
    for (const auto& tier : tiers) {
      registration.mutable_common()->add_storage_tiers(tier);
    }
    auto lock = ASSERT_RESULT(ts_desc->UpdateRegistration(
        ts_desc->GetNodeInstancePB(), registration, RegisteredThroughHeartbeat::kTrue));
    lock.Commit();
  }

  // What the tserver last reported for one replica.
  void SetReplicaTier(
      TabletInfo* tablet, const TabletServerId& ts_uuid, const std::string& current_tier,
      const std::string& target_tier,
      tserver::TierMigrationStatusPB::State state = tserver::TierMigrationStatusPB::NONE) {
    auto replicas = std::const_pointer_cast<TabletReplicaMap>(tablet->GetReplicaLocations());
    auto& replica = replicas->at(ts_uuid);
    replica.current_storage_tier = current_tier;
    replica.target_storage_tier = target_tier;
    replica.tier_migration_state = state;
    tablet->SetReplicaLocations(replicas);
  }

  // Three tservers with ssd and hdd disks, four tablets with a replica on each, every replica
  // born on ssd with no target, and a placement that asks for hdd.
  void PrepareTieredState() {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_tiered_storage) = true;
    PrepareTestStateSingleAz();
    for (const auto& ts_desc : ts_descs_) {
      SetTsStorageTiers(ts_desc, {"ssd", "hdd"});
      for (const auto& tablet : tablets_) {
        SetReplicaTier(tablet.get(), ts_desc->permanent_uuid(), "ssd", "");
      }
    }
    replication_info_.mutable_live_replicas()->set_storage_tier("hdd");
    cb_.options_.kMaxConcurrentTierMigrations = 100;
    cb_.options_.kMaxConcurrentTierMigrationsPerTs = 100;
  }

  // One run's worth of the step: until it sends nothing more, then the end-of-run prune.
  // Returns how many AlterTabletTier it sent.
  Result<int> RunTierMigrations() {
    BeginTierMigrationRun();
    int sent = 0;
    TabletId tablet_id;
    TabletServerId ts_uuid;
    while (VERIFY_RESULT(HandleTierMigrations(&tablet_id, &ts_uuid))) {
      ++sent;
    }
    PruneTierMigrationsAwaitingReport();
    return sent;
  }

  // Drops the replica on 'ts_uuid' from the tablet, as a remove or a move away would.
  void RemoveReplica(TabletInfo* tablet, const TabletServerId& ts_uuid) {
    auto replicas = std::const_pointer_cast<TabletReplicaMap>(tablet->GetReplicaLocations());
    replicas->erase(ts_uuid);
    tablet->SetReplicaLocations(replicas);
  }

  std::map<TabletServerId, int> SentPerTs() const {
    std::map<TabletServerId, int> counts;
    for (const auto& sent : cb_.tier_migrations_sent_) {
      ++counts[sent.ts_uuid];
    }
    return counts;
  }
};

// Every replica that does not target its placement's tier is told to, once.
TEST_F(LoadBalancerTierMigrationTest, SendsToEveryReplicaOffItsTier) {
  PrepareTieredState();
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  ASSERT_EQ(ASSERT_RESULT(RunTierMigrations()), total_num_tablets_);
  for (const auto& sent : cb_.tier_migrations_sent_) {
    ASSERT_EQ(sent.target_tier, "hdd");
  }
  // The ones just sent are pending, so another pass in the same run sends nothing.
  ASSERT_EQ(ASSERT_RESULT(RunTierMigrations()), 0);
}

// A placement without a tier never migrates anything.
TEST_F(LoadBalancerTierMigrationTest, UntieredPlacementSendsNothing) {
  PrepareTieredState();
  replication_info_.mutable_live_replicas()->clear_storage_tier();
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  ASSERT_EQ(ASSERT_RESULT(RunTierMigrations()), 0);
}

// Replicas already targeting the tier are left alone, and the ones still moving count against the
// in-flight caps.
TEST_F(LoadBalancerTierMigrationTest, ReplicasTargetingTheTierAreLeftAlone) {
  PrepareTieredState();
  // Tablet 0: one replica converged, one still moving, one that straddles both tiers.
  const auto& tablet = tablets_[0];
  SetReplicaTier(tablet.get(), ts_descs_[0]->permanent_uuid(), "hdd", "hdd",
                 tserver::TierMigrationStatusPB::DONE);
  SetReplicaTier(tablet.get(), ts_descs_[1]->permanent_uuid(), "ssd", "hdd",
                 tserver::TierMigrationStatusPB::IN_PROGRESS);
  SetReplicaTier(tablet.get(), ts_descs_[2]->permanent_uuid(), "", "hdd",
                 tserver::TierMigrationStatusPB::IN_PROGRESS);
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  ASSERT_EQ(TotalTierMigrationsInFlight(), 2);
  ASSERT_EQ(ASSERT_RESULT(RunTierMigrations()), total_num_tablets_ - 3);
  for (const auto& sent : cb_.tier_migrations_sent_) {
    ASSERT_NE(sent.tablet_id, tablet->tablet_id());
  }

  // With the cluster cap at what is already in flight, nothing more is sent.
  cb_.tier_migrations_sent_.clear();
  cb_.options_.kMaxConcurrentTierMigrations = 2;
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  ASSERT_EQ(ASSERT_RESULT(RunTierMigrations()), 0);
}

// The cluster and per-tserver caps bound what one run adds to what is in flight.
TEST_F(LoadBalancerTierMigrationTest, CapsBoundWhatIsSent) {
  PrepareTieredState();
  cb_.options_.kMaxConcurrentTierMigrations = 5;
  cb_.options_.kMaxConcurrentTierMigrationsPerTs = 2;
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  ASSERT_EQ(ASSERT_RESULT(RunTierMigrations()), 5);
  for (const auto& [ts_uuid, count] : SentPerTs()) {
    ASSERT_LE(count, 2) << ts_uuid;
  }
}

// An AlterTabletTier task still pending from an earlier run is a migration in flight: its replica
// is not told again and it counts against the caps.
TEST_F(LoadBalancerTierMigrationTest, PendingTaskCountsAsInFlight) {
  PrepareTieredState();
  const auto& tablet_id = tablets_[0]->tablet_id();
  const auto& ts_uuid = ts_descs_[0]->permanent_uuid();
  cb_.pending_tier_migration_tasks_[tablet_id].insert(ts_uuid);
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  ASSERT_EQ(TotalTierMigrationsInFlight(), 1);
  ASSERT_EQ(ASSERT_RESULT(RunTierMigrations()), total_num_tablets_ - 1);
  for (const auto& sent : cb_.tier_migrations_sent_) {
    ASSERT_FALSE(sent.tablet_id == tablet_id && sent.ts_uuid == ts_uuid);
  }
}

// An AlterTabletTier task completes on the tserver's reply, and the replica reports the new
// intent a heartbeat later. In between the send is remembered: the replica is not told again, it
// counts against the caps, and it counts once however many of the pending task, the record and
// the report cover it. A record older than the task's deadline has no report coming.
TEST_F(LoadBalancerTierMigrationTest, SentReplicaWaitsForItsReport) {
  PrepareTieredState();
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  ASSERT_EQ(ASSERT_RESULT(RunTierMigrations()), total_num_tablets_);
  ASSERT_EQ(TierMigrationsAwaitingReport(), total_num_tablets_);

  // Every task completed and no replica has reported: nothing is told again, all still count.
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  ASSERT_EQ(TotalTierMigrationsInFlight(), total_num_tablets_);
  ASSERT_EQ(ASSERT_RESULT(RunTierMigrations()), 0);
  ASSERT_EQ(TierMigrationsAwaitingReport(), total_num_tablets_);

  // One replica reports the intent while its task is still pending: it counts once, and its
  // record is dropped.
  const auto& tablet_id = tablets_[0]->tablet_id();
  const auto& ts_uuid = ts_descs_[0]->permanent_uuid();
  SetReplicaTier(tablets_[0].get(), ts_uuid, "ssd", "hdd",
                 tserver::TierMigrationStatusPB::IN_PROGRESS);
  cb_.pending_tier_migration_tasks_[tablet_id].insert(ts_uuid);
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  ASSERT_EQ(TotalTierMigrationsInFlight(), total_num_tablets_);
  ASSERT_EQ(ASSERT_RESULT(RunTierMigrations()), 0);
  ASSERT_EQ(TierMigrationsAwaitingReport(), total_num_tablets_ - 1);

  // The other records outlive the task deadline: their replicas are told again.
  cb_.pending_tier_migration_tasks_.clear();
  cb_.TEST_ExpireTierMigrationsAwaitingReport();
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  ASSERT_EQ(ASSERT_RESULT(RunTierMigrations()), total_num_tablets_ - 1);
  ASSERT_EQ(TierMigrationsAwaitingReport(), total_num_tablets_ - 1);
}

// A replica whose tserver gave up (FAILED) is left where it is: not told again, not counted as in
// flight, and not holding the balancer busy. Retrying or surfacing it is later work. A FAILED
// report that carries the sent target settles the awaiting-report record too, since the passes
// can fail before the next heartbeat, so such a replica does not keep a cap slot until the
// record expires.
TEST_F(LoadBalancerTierMigrationTest, FailedReplicaIsLeftAlone) {
  PrepareTieredState();
  for (const auto& tablet : tablets_) {
    for (const auto& ts_desc : ts_descs_) {
      SetReplicaTier(tablet.get(), ts_desc->permanent_uuid(), "hdd", "hdd",
                     tserver::TierMigrationStatusPB::DONE);
    }
  }
  const auto& tablet = tablets_[0];
  const auto& ts_uuid = ts_descs_[0]->permanent_uuid();
  SetReplicaTier(tablet.get(), ts_uuid, "ssd", "hdd", tserver::TierMigrationStatusPB::FAILED);
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  ASSERT_EQ(TotalTierMigrationsInFlight(), 0);
  ASSERT_TRUE(ActivityInfoIsIdle());
  ASSERT_EQ(ASSERT_RESULT(RunTierMigrations()), 0);

  // Off its tier again and told, then the passes fail before the replica reports IN_PROGRESS.
  SetReplicaTier(tablet.get(), ts_uuid, "ssd", "ssd", tserver::TierMigrationStatusPB::DONE);
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  ASSERT_EQ(ASSERT_RESULT(RunTierMigrations()), 1);
  ASSERT_EQ(TierMigrationsAwaitingReport(), 1);
  SetReplicaTier(tablet.get(), ts_uuid, "ssd", "hdd", tserver::TierMigrationStatusPB::FAILED);
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  ASSERT_EQ(ASSERT_RESULT(RunTierMigrations()), 0);
  ASSERT_EQ(TierMigrationsAwaitingReport(), 0);
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  ASSERT_EQ(TotalTierMigrationsInFlight(), 0);
}

// A record whose replica the step no longer visits is dropped at the end of the run. Visiting
// still happens with the cap full, so records behind it stay alive, and a replica that is briefly
// not RUNNING (every follower is UNKNOWN right after a term or config change) is still visited,
// so its record is not lost to an election.
TEST_F(LoadBalancerTierMigrationTest, AwaitingReportEntryFollowsTheReplica) {
  PrepareTieredState();
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  ASSERT_EQ(ASSERT_RESULT(RunTierMigrations()), total_num_tablets_);
  const auto& tablet = tablets_[0];
  const std::string ts_uuid = ts_descs_[0]->permanent_uuid();

  // The cap is full: nothing is sent, but the records are visited and kept.
  cb_.options_.kMaxConcurrentTierMigrations = 0;
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  ASSERT_EQ(ASSERT_RESULT(RunTierMigrations()), 0);
  ASSERT_EQ(TierMigrationsAwaitingReport(), total_num_tablets_);
  cb_.options_.kMaxConcurrentTierMigrations = 100;

  {
    auto replicas = std::const_pointer_cast<TabletReplicaMap>(tablet->GetReplicaLocations());
    replicas->at(ts_uuid).state = tablet::RaftGroupStatePB::UNKNOWN;
    tablet->SetReplicaLocations(replicas);
  }
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  ASSERT_EQ(ASSERT_RESULT(RunTierMigrations()), 0);
  ASSERT_EQ(TierMigrationsAwaitingReport(), total_num_tablets_);

  RemoveReplica(tablet.get(), ts_uuid);
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  ASSERT_EQ(ASSERT_RESULT(RunTierMigrations()), 0);
  ASSERT_EQ(TierMigrationsAwaitingReport(), total_num_tablets_ - 1);
}

// A split parent is about to be deleted, so its SSTs are not rewritten and it holds no cap slot:
// the tier step skips it as the move path does. Its children, which inherit the target at
// creation, and every other tablet are still told.
TEST_F(LoadBalancerTierMigrationTest, SplitParentIsNotMigrated) {
  PrepareTieredState();
  const auto& parent = tablets_[0];
  const int parent_replicas = narrow_cast<int>(parent->GetReplicaLocations()->size());
  ASSERT_RESULT(SplitTablet(parent));
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  ASSERT_TRUE(IsSplitParent(parent->id()));

  // The two children carry the parent's replicas, so the sends are the parent's replaced twice.
  ASSERT_EQ(ASSERT_RESULT(RunTierMigrations()), total_num_tablets_ + parent_replicas);
  for (const auto& sent : cb_.tier_migrations_sent_) {
    ASSERT_NE(sent.tablet_id, parent->id());
  }
}

// A tserver with no disk on the tier cannot migrate there: its replicas are skipped rather than
// told every run, and the others are still told.
TEST_F(LoadBalancerTierMigrationTest, TserverWithoutTheTierIsSkipped) {
  PrepareTieredState();
  SetTsStorageTiers(ts_descs_[0], {"ssd"});
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  ASSERT_EQ(ASSERT_RESULT(RunTierMigrations()), total_num_tablets_ - NumTablets());
  ASSERT_EQ(SentPerTs().count(ts_descs_[0]->permanent_uuid()), 0u);
}

// A replica that remote bootstrap put on a tserver without the tier reports the tier as its
// target and converges on its home disk (DONE). It is neither told to migrate nor counted as in
// flight, so it cannot hold the caps.
TEST_F(LoadBalancerTierMigrationTest, ReplicaStuckOffItsTierHoldsNoSlot) {
  PrepareTieredState();
  SetTsStorageTiers(ts_descs_[0], {"ssd"});
  for (const auto& tablet : tablets_) {
    for (const auto& ts_desc : ts_descs_) {
      SetReplicaTier(tablet.get(), ts_desc->permanent_uuid(), "hdd", "hdd",
                     tserver::TierMigrationStatusPB::DONE);
    }
    SetReplicaTier(tablet.get(), ts_descs_[0]->permanent_uuid(), "ssd", "hdd",
                   tserver::TierMigrationStatusPB::DONE);
  }
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  ASSERT_EQ(TotalTierMigrationsInFlight(), 0);
  ASSERT_EQ(ASSERT_RESULT(RunTierMigrations()), 0);
}

// A replica with a target that is not open yet (still bootstrapping, or a FAILED peer) reports
// the target alone, with no current tier and state NONE. Nothing is moving it, so it is neither
// counted as in flight nor told again, and cannot hold a slot for good.
TEST_F(LoadBalancerTierMigrationTest, UnopenedReplicaHoldsNoSlot) {
  PrepareTieredState();
  for (const auto& tablet : tablets_) {
    for (const auto& ts_desc : ts_descs_) {
      SetReplicaTier(tablet.get(), ts_desc->permanent_uuid(), "hdd", "hdd",
                     tserver::TierMigrationStatusPB::DONE);
    }
  }
  SetReplicaTier(tablets_[0].get(), ts_descs_[0]->permanent_uuid(), "", "hdd",
                 tserver::TierMigrationStatusPB::NONE);
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  ASSERT_EQ(TotalTierMigrationsInFlight(), 0);
  ASSERT_TRUE(ActivityInfoIsIdle());
  ASSERT_EQ(ASSERT_RESULT(RunTierMigrations()), 0);
}

// A replica still moving keeps the balancer non-idle, like an ongoing remote bootstrap: with the
// cap full it sends nothing, and an idle verdict would say the table is done when most of its
// replicas were never told. A replica that can never get there does not.
TEST_F(LoadBalancerTierMigrationTest, InFlightMigrationKeepsBalancerBusy) {
  PrepareTieredState();
  for (const auto& tablet : tablets_) {
    for (const auto& ts_desc : ts_descs_) {
      SetReplicaTier(tablet.get(), ts_desc->permanent_uuid(), "hdd", "hdd",
                     tserver::TierMigrationStatusPB::DONE);
    }
  }
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  ASSERT_TRUE(ActivityInfoIsIdle());

  SetReplicaTier(tablets_[0].get(), ts_descs_[0]->permanent_uuid(), "ssd", "hdd",
                 tserver::TierMigrationStatusPB::IN_PROGRESS);
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  ASSERT_FALSE(ActivityInfoIsIdle());

  // Stuck on a tserver without the tier: not in flight, so not holding the balancer busy either.
  SetTsStorageTiers(ts_descs_[0], {"ssd"});
  SetReplicaTier(tablets_[0].get(), ts_descs_[0]->permanent_uuid(), "ssd", "hdd",
                 tserver::TierMigrationStatusPB::DONE);
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  ASSERT_TRUE(ActivityInfoIsIdle());
}

// A replica with a pending removal is deleted soon, so it is not told to rewrite its SSTs first,
// whether the removal was decided this run or is a task from an earlier one.
TEST_F(LoadBalancerTierMigrationTest, ReplicaPendingRemovalIsNotMigrated) {
  PrepareTieredState();
  const auto& tablet_id = tablets_[0]->tablet_id();
  const auto& ts_uuid = ts_descs_[0]->permanent_uuid();
  cb_.pending_remove_replica_tasks_[tablet_id] = ts_uuid;
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  ASSERT_EQ(ASSERT_RESULT(RunTierMigrations()), total_num_tablets_ - 1);
  for (const auto& sent : cb_.tier_migrations_sent_) {
    ASSERT_FALSE(sent.tablet_id == tablet_id && sent.ts_uuid == ts_uuid);
  }
}

// The tier is enforced per placement block and blacklisted tservers do not count: a candidate
// without the tier is refused only while another eligible tserver in its block has it, so a block
// that lost its tier tservers, or is draining them, is still repairable whatever the other blocks
// have.
TEST_F(LoadBalancerTierMigrationTest, TierIsEnforcedPerPlacementBlock) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_tiered_storage) = true;
  PrepareTestStateMultiAz();  // 0000 in a, 1111 in b, 2222 in c
  SetupClusterConfig({"a", "b", "c"}, &replication_info_);
  replication_info_.mutable_live_replicas()->set_storage_tier("hdd");
  for (const auto& ts_desc : ts_descs_) {
    SetTsStorageTiers(ts_desc, {"ssd", "hdd"});
  }
  ts_descs_.push_back(SetupTS("3333", "b"));
  const auto& candidate = ts_descs_[3];
  SetTsStorageTiers(candidate, {"ssd"});
  const auto& tablet_id = tablets_[0]->tablet_id();
  // A move within zone b, so the block maximum does not refuse it.
  const auto from_ts = ts_descs_[1]->permanent_uuid();
  const auto can_add = [&]() -> Result<bool> {
    return CanAddTabletToTabletServer(tablet_id, candidate->permanent_uuid(), from_ts);
  };

  // Zone b has a tserver with the tier: the candidate is refused.
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  ASSERT_FALSE(ASSERT_RESULT(can_add()));

  // That tserver is being drained: it no longer counts, so the drain can land on the candidate.
  blacklist_.add_hosts()->set_host(from_ts);
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  ASSERT_TRUE(ASSERT_RESULT(can_add()));
  blacklist_.Clear();

  // Zone b has no tier tserver at all while zones a and c still do: not enforced in b.
  SetTsStorageTiers(ts_descs_[1], {"ssd"});
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  ASSERT_TRUE(ASSERT_RESULT(can_add()));

  // Zone a still has one, so a candidate there is refused.
  ts_descs_.push_back(SetupTS("4444", "a"));
  SetTsStorageTiers(ts_descs_[4], {"ssd"});
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  ASSERT_FALSE(ASSERT_RESULT(CanAddTabletToTabletServer(
      tablet_id, ts_descs_[4]->permanent_uuid(), ts_descs_[0]->permanent_uuid())));
}

// The balancer does not add a replica of a tiered table to a tserver without a disk on the tier,
// unless no live tserver has the tier or the candidate's tiers are unknown.
TEST_F(LoadBalancerTierMigrationTest, NoNewReplicaOnTserverWithoutTheTier) {
  PrepareTieredState();
  ts_descs_.push_back(SetupTS("3333", "a"));
  const auto& new_ts = ts_descs_[3];
  const auto& new_ts_uuid = new_ts->permanent_uuid();
  const auto& tablet_id = tablets_[0]->tablet_id();
  // A move from a tserver in the same zone, so the zone's replica maximum does not refuse it.
  const auto from_ts = ts_descs_[1]->permanent_uuid();

  SetTsStorageTiers(new_ts, {"ssd"});
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  ASSERT_FALSE(ASSERT_RESULT(CanAddTabletToTabletServer(tablet_id, new_ts_uuid, from_ts)));

  SetTsStorageTiers(new_ts, {"ssd", "hdd"});
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  ASSERT_TRUE(ASSERT_RESULT(CanAddTabletToTabletServer(tablet_id, new_ts_uuid, from_ts)));

  // Unknown tiers (none registered) are accepted.
  SetTsStorageTiers(new_ts, {});
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  ASSERT_TRUE(ASSERT_RESULT(CanAddTabletToTabletServer(tablet_id, new_ts_uuid, from_ts)));

  // A tier no live tserver has is not enforced, so repair is never blocked.
  for (const auto& ts_desc : ts_descs_) {
    SetTsStorageTiers(ts_desc, {"ssd"});
  }
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  ASSERT_TRUE(ASSERT_RESULT(CanAddTabletToTabletServer(tablet_id, new_ts_uuid, from_ts)));

  // With tiered storage off, the tier is not enforced either.
  SetTsStorageTiers(new_ts, {"ssd"});
  SetTsStorageTiers(ts_descs_[0], {"ssd", "hdd"});
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_tiered_storage) = false;
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  ASSERT_TRUE(ASSERT_RESULT(CanAddTabletToTabletServer(tablet_id, new_ts_uuid, from_ts)));
}

// RF1 tables drained from one tserver, as in a scale-in: every move of a blacklisted replica is
// a full remote bootstrap with no other replica to take its place.
class LoadBalancerRF1DrainMockedTest : public LoadBalancerMockedTest {
 protected:
  int NumReplicas() const override { return 1; }
  int NumTablets() const override { return 16; }

  // ts0 holds every tablet and is blacklisted; ts1, ts2 and ts3 join its zone empty.
  void PrepareDrain() {
    PrepareTestStateSingleAz();
    SetupClusterConfig({"a"}, &replication_info_, /* num_replicas */ 1);
    for (const auto* uuid : {"1111", "2222", "3333"}) {
      ts_descs_.push_back(SetupTS(uuid, "a"));
    }
    blacklist_.add_hosts()->set_host(ts_descs_[0]->permanent_uuid());
  }

  void MoveTablets(size_t begin, size_t end, size_t to_ts) {
    for (auto i = begin; i < end; ++i) {
      MoveReplica(tablets_[i].get(), ts_descs_[0], ts_descs_[to_ts]);
    }
  }

  // Remote bootstraps of the tablets' replicas from ts0 to to_ts, still in flight.
  void AddStartingReplicas(size_t begin, size_t end, size_t to_ts) {
    for (auto i = begin; i < end; ++i) {
      auto replicas = std::make_shared<TabletReplicaMap>(*tablets_[i]->GetReplicaLocations());
      TabletReplica replica;
      NewReplica(
          ts_descs_[to_ts], tablet::RaftGroupStatePB::BOOTSTRAPPING, PeerRole::NON_PARTICIPANT,
          consensus::PeerMemberType::PRE_VOTER, &replica);
      InsertOrDie(replicas.get(), ts_descs_[to_ts]->permanent_uuid(), replica);
      tablets_[i]->SetReplicaLocations(replicas);
    }
  }

  // ts1 has finished 6 bootstraps, while ts2 and ts3 each have 3 in flight, which fills their
  // inbound slots. 4 replicas are still waiting on ts0. Per-table loads: ts1 6, ts2 3, ts3 3.
  void PrepareUnevenBootstrapSpeeds() {
    PrepareDrain();
    GetOptions()->kMaxInboundRemoteBootstrapsPerTs = 3;
    MoveTablets(0, 6, 1);
    AddStartingReplicas(6, 9, 2);
    AddStartingReplicas(9, 12, 3);
  }
};

TEST_F(LoadBalancerRF1DrainMockedTest, NoNormalMovesWhileDraining) {
  PrepareDrain();
  // ts0 keeps only tablet 0. Per-table loads: ts1 10, ts2 5, ts3 0.
  MoveTablets(1, 11, 1);
  MoveTablets(11, 16, 2);
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  const auto& ts1 = ts_descs_[1]->permanent_uuid();
  const auto& ts3 = ts_descs_[3]->permanent_uuid();

  ASSERT_OK(TestAddLoad(tablets_[0]->tablet_id(), ts_descs_[0]->permanent_uuid(), ts3));

  // ts1 is far above ts3, but normal balancing waits while ts0 still holds a replica, even one
  // whose replacement is already bootstrapping.
  std::string tablet_id, from_ts, to_ts;
  ASSERT_FALSE(ASSERT_RESULT(HandleAddReplicas(&tablet_id, &from_ts, &to_ts)));

  GetOptions()->kAllowNormalBalancingDuringDrain = true;
  ASSERT_TRUE(ASSERT_RESULT(HandleAddReplicas(&tablet_id, &from_ts, &to_ts)));
  ASSERT_EQ(from_ts, ts1);
  GetOptions()->kAllowNormalBalancingDuringDrain = false;

  // Once ts0 is empty, normal balancing resumes although ts0 is still blacklisted.
  MoveTablets(0, 1, 3);
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  ASSERT_TRUE(ASSERT_RESULT(HandleAddReplicas(&tablet_id, &from_ts, &to_ts)));
  ASSERT_EQ(from_ts, ts1);
  ASSERT_EQ(to_ts, ts3);
}

TEST_F(LoadBalancerRF1DrainMockedTest, FaultyDriveDoesNotPauseNormalMoves) {
  PrepareDrain();
  blacklist_.Clear();
  SetFaultyDrive(ts_descs_[0]);
  // ts0 keeps only tablet 0. Per-table loads: ts1 10, ts2 5, ts3 0.
  MoveTablets(1, 11, 1);
  MoveTablets(11, 16, 2);
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  const auto& ts3 = ts_descs_[3]->permanent_uuid();

  // ts0 is drained as if blacklisted, and normal moves run alongside.
  ASSERT_OK(TestAddLoad(tablets_[0]->tablet_id(), ts_descs_[0]->permanent_uuid(), ts3));
  ASSERT_OK(TestAddLoad("", ts_descs_[1]->permanent_uuid(), ts3));
}

TEST_F(LoadBalancerRF1DrainMockedTest, SplitParentOnBlacklistedTserverIsDrained) {
  PrepareDrain();
  // Both children of tablet 0 run on ts0, so tablet 0 is a split parent left out of the load.
  ASSERT_EQ(ASSERT_RESULT(SplitTablet(tablets_[0])).size(), 2);
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  ASSERT_TRUE(IsSplitParent(tablets_[0]->tablet_id()));

  // Normal moves skip split parents, but the drain moves it like any other replica, so it cannot
  // keep normal balancing paused.
  std::set<TabletId> drained;
  std::string tablet_id, from_ts, to_ts;
  while (ASSERT_RESULT(HandleAddReplicas(&tablet_id, &from_ts, &to_ts))) {
    ASSERT_EQ(from_ts, ts_descs_[0]->permanent_uuid());
    drained.insert(tablet_id);
  }
  ASSERT_TRUE(drained.contains(tablets_[0]->tablet_id()));
}

TEST_F(LoadBalancerRF1DrainMockedTest, SkippedTableDoesNotPauseNormalBalancing) {
  PrepareDrain();
  // A replica on a tserver the master does not know fails the table's analysis, after its other
  // tablets' replicas on ts0 have been looked at.
  auto unknown_ts = SetupTS("9999", "a");
  AddRunningReplica(tablets_.back().get(), unknown_ts);
  ASSERT_NOK(ResetLoadBalancerAndAnalyzeTablets());
  ASSERT_EQ(NumBlacklistedReplicas(), 0);
}

TEST_F(LoadBalancerRF1DrainMockedTest, LeaderOnlyTableDoesNotPauseNormalBalancing) {
  PrepareDrain();
  MoveTablets(0, 1, 1);
  // ts1, which is not blacklisted, has not reported, so it counts as dead: the table only gets
  // leader moves this run and its replicas on ts0 cannot drain.
  SetCheckTsLiveness(true);
  for (const auto& ts_desc : ts_descs_) {
    ts_desc->set_has_tablet_report(ts_desc != ts_descs_[1]);
  }
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  ASSERT_EQ(NumBlacklistedReplicas(), 0);

  // Once ts1 is back, they count again.
  ts_descs_[1]->set_has_tablet_report(true);
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  ASSERT_EQ(NumBlacklistedReplicas(), 15);
}

TEST_F(LoadBalancerRF1DrainMockedTest, GlobalMovesWaitForPerTableMovesAfterPause) {
  PrepareDrain();
  MoveTablets(1, 11, 1);
  MoveTablets(11, 16, 2);
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());

  // A paused run with nothing in flight can allow global moves while tables are unbalanced.
  SetCanPerformGlobalOperations(true);
  UpdateNormalBalancingPause();
  ASSERT_TRUE(CanPerformGlobalOperations());

  // Once the pause ends, global moves wait until per-table moves are done again.
  MoveTablets(0, 1, 3);
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  UpdateNormalBalancingPause();
  ASSERT_FALSE(CanPerformGlobalOperations());

  // Runs after that leave the flag to the usual rules.
  SetCanPerformGlobalOperations(true);
  UpdateNormalBalancingPause();
  ASSERT_TRUE(CanPerformGlobalOperations());
}

TEST_F(LoadBalancerRF1DrainMockedTest, ReadReplicaRunsLeaveGlobalMovesFlag) {
  PrepareDrain();
  MoveTablets(1, 16, 1);
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  // The live placement is paused.
  UpdateNormalBalancingPause();

  // A read replica run that is not paused neither resets the flag nor ends the live pause.
  MoveTablets(0, 1, 2);
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  SetCanPerformGlobalOperations(true);
  GetOptions()->type = ReplicaType::kReadOnly;
  UpdateNormalBalancingPause();
  GetOptions()->type = ReplicaType::kLive;
  ASSERT_TRUE(CanPerformGlobalOperations());

  // The next live run sees its pause end.
  UpdateNormalBalancingPause();
  ASSERT_FALSE(CanPerformGlobalOperations());
}

TEST_F(LoadBalancerRF1DrainMockedTest, DrainWaitsRatherThanUnbalanceTable) {
  PrepareUnevenBootstrapSpeeds();
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  const auto& ts1 = ts_descs_[1]->permanent_uuid();
  std::string tablet_id, from_ts, to_ts;

  // The average is 4. ts1 has free slots, but a 7th replica would put it 3 above the average, so
  // the waiting replicas stay on ts0 until ts2 or ts3 has room.
  ASSERT_FALSE(ASSERT_RESULT(HandleAddReplicas(&tablet_id, &from_ts, &to_ts)));

  // With a bound of 3, ts1 takes one more. The average is then 13 / 3, and an 8th would put ts1
  // more than 3 above it.
  GetOptions()->kMaxDrainLoadAboveAverage = 3;
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  ASSERT_OK(TestAddLoad("", ts_descs_[0]->permanent_uuid(), ts1));
  ASSERT_FALSE(ASSERT_RESULT(HandleAddReplicas(&tablet_id, &from_ts, &to_ts)));

  // Without a bound, ts1 takes replicas until its inbound slots are full.
  GetOptions()->kMaxDrainLoadAboveAverage = std::numeric_limits<uint32_t>::max();
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  for (int i = 0; i < 3; ++i) {
    ASSERT_OK(TestAddLoad("", ts_descs_[0]->permanent_uuid(), ts1));
  }
  ASSERT_FALSE(ASSERT_RESULT(HandleAddReplicas(&tablet_id, &from_ts, &to_ts)));
}

TEST_F(LoadBalancerRF1DrainMockedTest, DrainUsesTserverAboveBoundWhenNoOtherCanHost) {
  PrepareUnevenBootstrapSpeeds();
  for (const auto& tablet : tablets_) {
    SetTabletReplicaSizes(tablet, 10_MB);
  }
  // ts2 and ts3 are too full to host another replica, so waiting for their slots would never
  // place the replicas on ts0. ts1 takes them although it is above the bound.
  SetTsDiskUsage(ts_descs_[2], 96_MB, 100_MB);
  SetTsDiskUsage(ts_descs_[3], 96_MB, 100_MB);
  ASSERT_OK(ResetLoadBalancerAndAnalyzeTablets());
  ASSERT_OK(TestAddLoad("", ts_descs_[0]->permanent_uuid(), ts_descs_[1]->permanent_uuid()));
}

} // namespace master
} // namespace yb
