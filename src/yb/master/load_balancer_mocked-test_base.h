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

#pragma once

#include <memory>
#include <set>

#include <gtest/gtest.h>

#include "yb/master/catalog_manager-test_base.h"
#include "yb/master/cluster_balance.h"
#include "yb/master/cluster_balance_mocked.h"
#include "yb/master/cluster_balance_util.h"
#include "yb/master/ts_descriptor.h"

#include "yb/util/atomic.h"
#include "yb/util/status_log.h"
#include "yb/util/test_util.h"

DECLARE_bool(load_balancer_ignore_cloud_info_similarity);

namespace yb {
namespace master {

// This class allows for testing the behavior of single tablet moves (adding / removing tablets and
// leaders) without having to deal with the asynchronous nature of an actual cluster.
class LoadBalancerMockedBase : public YBTest {
 public:
  LoadBalancerMockedBase()
      : kTableId("my_table_id"),
        cb_(kTableId),
        blacklist_(cb_.blacklist_),
        leader_blacklist_(cb_.leader_blacklist_),
        ts_descs_(cb_.ts_descs_),
        affinitized_zones_(cb_.affinitized_zones_),
        tablet_map_(cb_.tablet_map_),
        tables_(cb_.tables_),
        replication_info_(cb_.replication_info_),
        pending_add_replica_tasks_(cb_.pending_add_replica_tasks_),
        pending_remove_replica_tasks_(cb_.pending_remove_replica_tasks_),
        pending_stepdown_leader_tasks_(cb_.pending_stepdown_leader_tasks_) {}

  void SetUp() override {
    YBTest::SetUp();
    scoped_refptr<TableInfo> table(new TableInfo(kTableId, /* colocated */ false));
    std::vector<TabletInfoPtr> tablets;

    std::vector<std::string> splits;
    for (int i = 0; i < NumTablets() - 1; ++i) {
      splits.push_back(std::to_string(i));
    }
    const int num_replicas = NumReplicas();
    total_num_tablets_ = narrow_cast<int>(num_replicas * (splits.size() + 1));
    ASSERT_OK(CreateTable(splits, num_replicas, false, table.get(), &tablets));

    tablets_ = std::move(tablets);
    cur_table_uuid_ = kTableId;
    tables_.AddOrReplace(table);
  }

 protected:
  virtual int NumReplicas() const { return 3; }
  virtual int NumTablets() const { return 4; }

  struct PendingTasks {
    int adds, removes, stepdowns;
  };

  // Don't need locks for mock class.
  Result<PendingTasks> ResetLoadBalancerAndAnalyzeTablets() NO_THREAD_SAFETY_ANALYSIS  {
    ResetLoadBalancerState();

    cb_.GetAllDescriptors(&cb_.global_state_->ts_descs_);
    cb_.SetBlacklistAndPendingDeleteTS();

    const auto& table = tables_.FindTableOrNull(cur_table_uuid_);
    const auto replication_info = cb_.GetTableReplicationInfo(table);
    RETURN_NOT_OK(cb_.PopulateReplicationInfo(table, replication_info));

    cb_.InitializeTSDescriptors();

    int adds = 0;
    int removes = 0;
    int stepdowns = 0;
    RETURN_NOT_OK(cb_.CountPendingTasks(table, &adds, &removes, &stepdowns));

    RETURN_NOT_OK(cb_.AnalyzeTablets(table));
    return PendingTasks { adds, removes, stepdowns };
  }

  void ResetLoadBalancerState() {
    cb_.global_state_ = std::make_unique<GlobalLoadState>();
    cb_.ResetTableStatePtr(cur_table_uuid_, nullptr);
  }

  // Analyzes `table` into the same global state as the current table, so the global load and
  // leader counts cover both, then points the balancer back at the current table.
  Status AnalyzeAdditionalTable(const TableInfoPtr& table) NO_THREAD_SAFETY_ANALYSIS {
    cb_.ResetTableStatePtr(table->id(), nullptr);
    RETURN_NOT_OK(cb_.PopulateReplicationInfo(table, cb_.GetTableReplicationInfo(table)));
    cb_.InitializeTSDescriptors();
    int adds = 0, removes = 0, stepdowns = 0;
    RETURN_NOT_OK(cb_.CountPendingTasks(table, &adds, &removes, &stepdowns));
    RETURN_NOT_OK(cb_.AnalyzeTablets(table));
    cb_.state_ = cb_.per_table_states_[cur_table_uuid_].get();
    return Status::OK();
  }

  struct ExtraTable {
    TableInfoPtr table;
    std::vector<TabletInfoPtr> tablets;
  };

  // Creates a table of `num_tablets` tablets, each with a running replica on every tserver and
  // its leader on `leader_ts`, registered with the balancer's table and tablet maps.
  Result<ExtraTable> CreateExtraTable(
      const TableId& table_id, int num_tablets, const std::shared_ptr<TSDescriptor>& leader_ts) {
    ExtraTable extra;
    extra.table = new TableInfo(table_id, /* colocated */ false);
    std::vector<std::string> splits;
    for (int i = 0; i < num_tablets - 1; ++i) {
      splits.push_back(Format("$0-$1", table_id, i));
    }
    RETURN_NOT_OK(CreateTable(splits, NumReplicas(), false, extra.table.get(), &extra.tablets));
    for (const auto& tablet : extra.tablets) {
      auto replica_map = std::make_shared<TabletReplicaMap>();
      for (const auto& ts_desc : ts_descs_) {
        TabletReplica replica;
        NewReplica(
            ts_desc, tablet::RUNNING, ts_desc == leader_ts ? PeerRole::LEADER : PeerRole::FOLLOWER,
            consensus::PeerMemberType::VOTER, &replica);
        InsertOrDie(replica_map.get(), ts_desc->permanent_uuid(), replica);
      }
      tablet->SetReplicaLocations(replica_map);
      tablet_map_[tablet->tablet_id()] = tablet;
    }
    tables_.AddOrReplace(extra.table);
    return extra;
  }

  void SetCanPerformGlobalOperations(bool can_perform) {
    cb_.can_perform_global_operations_ = can_perform;
  }

  bool CanPerformGlobalOperations() const { return cb_.can_perform_global_operations_; }

  size_t NumBlacklistedReplicas() const { return cb_.global_state_->num_blacklisted_replicas_; }

  void UpdateNormalBalancingPause() NO_THREAD_SAFETY_ANALYSIS /* disabling for controlled test */ {
    cb_.UpdateNormalBalancingPause(*cb_.state_->options_);
  }

  // Table states created after this treat tservers without recent heartbeats as dead.
  void SetCheckTsLiveness(bool check_ts_liveness) { cb_.check_ts_liveness_ = check_ts_liveness; }

  void MarkTabletAddedForTest(const TabletId& tablet_id) {
    cb_.state_->tablets_added_.insert(tablet_id);
  }

  void SetNumTabletsInSkippedTables(size_t num_tablets) {
    cb_.global_state_->num_tablets_in_skipped_tables_ = num_tablets;
  }

  void StopTsHeartbeat(std::shared_ptr<TSDescriptor> ts_desc) {
    std::lock_guard l(ts_desc->mutex_);
    ts_desc->last_heartbeat_ = MonoTime();
  }

  void ResumeTsHeartbeat(std::shared_ptr<TSDescriptor> ts_desc) {
    std::lock_guard l(ts_desc->mutex_);
    ts_desc->last_heartbeat_ = MonoTime::Now();
  }

  void SetFaultyDrive(const TSDescriptorPtr& ts_desc) {
    std::lock_guard l(ts_desc->mutex_);
    ts_desc->has_faulty_drive_ = true;
  }

  void AddLeaderBlacklist(const ::std::string& host_uuid) {
    leader_blacklist_.add_hosts()->set_host(host_uuid);
  }

  void ClearLeaderBlacklist() {
    leader_blacklist_.Clear();
    cb_.global_state_->leader_blacklisted_servers_.clear();
  }

  size_t GetTotalOverreplication() {
    return cb_.get_total_over_replication();
  }

  size_t GetTotalStartingTablets() {
    return cb_.get_total_starting_tablets();
  }

  size_t GetTotalRunningTablets() {
    return cb_.get_total_running_tablets();
  }

  Result<bool> HandleOneAddIfMissingPlacement(TabletId& out_tablet_id, TabletServerId& out_to_ts)
      NO_THREAD_SAFETY_ANALYSIS /* disabling for controlled test */ {
    // Only do one add at most. If we do an add then we'll call AddReplica which will update state.
    int remaining_adds = 1;
    bool task_added = false;
    cb_.ProcessUnderReplicatedTablets(remaining_adds, task_added, out_tablet_id, out_to_ts);

    SCHECK(cb_.global_state_->activity_info_.GetWarningsSummary().empty(), IllegalState,
        "ProcessUnderReplicatedTablets hit an error");
    SCHECK_NE(remaining_adds, task_added, IllegalState, "task_added and remaining_adds mismatch");
    return task_added;
  }

  // cb_.HandleAddIfMissingPlacement modifies state to account for the corresponding add.
  Result<bool> HandleAddIfMissingPlacement(const TabletId& tablet_id, TabletServerId* out_to_ts)
      NO_THREAD_SAFETY_ANALYSIS /* disabling for controlled test */ {
    return cb_.HandleAddIfMissingPlacement(tablet_id, out_to_ts);
  }

  // cb_.HandleAddReplicas modifies state to account for the corresponding add.
  Result<bool> HandleAddReplicas(
      TabletId* out_tablet_id, TabletServerId* out_from_ts, TabletServerId* out_to_ts)
      NO_THREAD_SAFETY_ANALYSIS /* disabling for controlled test */ {
    return cb_.HandleAddReplicas(out_tablet_id, out_from_ts, out_to_ts);
  }

  // cb_.HandleRemoveReplicas modifies state to account for the corresponding remove.
  Result<bool> HandleRemoveReplicas(TabletId* out_tablet_id, TabletServerId* out_from_ts)
      NO_THREAD_SAFETY_ANALYSIS /* disabling for controlled test */ {
    return cb_.HandleRemoveReplicas(out_tablet_id, out_from_ts);
  }

  Result<bool> CanAddTabletToTabletServer(
      const TabletId& tablet_id, const TabletServerId& to_ts,
      const TabletServerId& from_ts = "") NO_THREAD_SAFETY_ANALYSIS {
    return cb_.state_->CanAddTabletToTabletServer(tablet_id, to_ts, from_ts);
  }

  Result<bool> HandleTierMigrations(TabletId* out_tablet_id, TabletServerId* out_ts_uuid)
      NO_THREAD_SAFETY_ANALYSIS /* disabling for controlled test */ {
    return cb_.HandleTierMigrations(out_tablet_id, out_ts_uuid);
  }

  int TotalTierMigrationsInFlight() const {
    return cb_.global_state_->total_tier_migrations_in_flight_;
  }

  int TierMigrationsAwaitingReport() const {
    return narrow_cast<int>(cb_.tier_migrations_awaiting_report_.size());
  }

  // What RunClusterBalancer does around the per-table steps.
  void BeginTierMigrationRun() { ++cb_.tier_migration_run_; }
  void PruneTierMigrationsAwaitingReport() { cb_.PruneTierMigrationsAwaitingReport(); }

  bool ActivityInfoIsIdle() const { return cb_.global_state_->activity_info_.IsIdle(); }

  Result<bool> HandleLeaderMoves(
      TabletId* out_tablet_id, TabletServerId* out_from_ts, TabletServerId* out_to_ts)
      NO_THREAD_SAFETY_ANALYSIS /* disabling for controlled test */ {
    return cb_.HandleLeaderMoves(out_tablet_id, out_from_ts, out_to_ts);
  }

  void PrepareTestStateSingleAz() {
    std::vector<std::shared_ptr<TSDescriptor>> ts_descs;
    for (int i = 0; i < NumReplicas(); ++i) {
      // create TS with uuid 0000, 1111, etc and AZ a.
      ts_descs.push_back(SetupTS(std::string(4, '0' + i), "a"));
    }
    PrepareTestState(ts_descs);
  }

  void PrepareTestStateMultiAz() {
    std::vector<std::shared_ptr<TSDescriptor>> ts_descs;
    for (int i = 0; i < NumReplicas(); ++i) {
      // create TS with uuid 0000, 1111, etc and AZ a, b, etc.
      ts_descs.push_back(SetupTS(std::string(4, '0' + i), std::string(1, 'a' + i)));
    }
    PrepareTestState(ts_descs);
  }

  // Methods to prepare the state of the current test.
  void PrepareTestState(const TSDescriptorVector& ts_descs) {
    // Clear old state.
    ResetLoadBalancerState();
    replication_info_.Clear();
    blacklist_.Clear();
    ClearLeaderBlacklist();
    tablet_map_.clear();
    TSDescriptorVector old_ts_descs;
    old_ts_descs.swap(ts_descs_);
    affinitized_zones_.clear();

    // Set TS desc.
    ts_descs_ = ts_descs;

    // Reset the tablet map tablets.
    for (const auto& tablet : tablets_) {
      tablet_map_[tablet->tablet_id()] = tablet;
    }

    // Prepare the replicas.
    tablet::RaftGroupStatePB state = tablet::RUNNING;
    for (size_t i = 0; i < tablets_.size(); ++i) {
      auto replica_map = std::make_shared<TabletReplicaMap>();
      for (size_t j = 0; j < ts_descs_.size(); ++j) {
        TabletReplica replica;
        auto ts_desc = ts_descs_[j];
        bool is_leader = i % ts_descs_.size() == j;
        PeerRole role = is_leader ? PeerRole::LEADER : PeerRole::FOLLOWER;
        NewReplica(ts_desc, state, role, consensus::PeerMemberType::VOTER, &replica);
        replica.member_type = consensus::PeerMemberType::VOTER;
        InsertOrDie(replica_map.get(), ts_desc->permanent_uuid(), replica);
      }
      // Set the replica locations directly into the tablet map.
      tablet_map_[tablets_[i]->tablet_id()]->SetReplicaLocations(replica_map);
    }
  }

  // Tester methods that actually do the calls and asserts.
  void TestRemoveLoad(const std::string& expected_tablet_id, const std::string& expected_from_ts)
    NO_THREAD_SAFETY_ANALYSIS /* disabling for controlled test */ {
    std::string tablet_id, from_ts;
    ASSERT_TRUE(ASSERT_RESULT(cb_.HandleRemoveReplicas(&tablet_id, &from_ts)));
    if (!expected_tablet_id.empty()) {
      ASSERT_EQ(expected_tablet_id, tablet_id);
    }
    if (!expected_from_ts.empty()) {
      ASSERT_EQ(expected_from_ts, from_ts);
    }
  }

  Status TestAddLoad(const std::string& expected_tablet_id,
                    const std::string& expected_from_ts,
                    const std::string& expected_to_ts,
                    std::string* actual_tablet_id = nullptr,
                    std::string* actual_from_ts = nullptr,
                    std::string* actual_to_ts = nullptr) NO_THREAD_SAFETY_ANALYSIS {
    std::string tablet_id, from_ts, to_ts;
    auto over_replication_at_start = cb_.get_total_over_replication();
    // First try to handle missing placement, otherwise handle regular adds.
    if (!VERIFY_RESULT(HandleOneAddIfMissingPlacement(tablet_id, to_ts))) {
      SCHECK_EQ(VERIFY_RESULT(HandleAddReplicas(&tablet_id, &from_ts, &to_ts)), true, IllegalState,
                "Failed to add replica");
    }
    if (actual_tablet_id) {
      *actual_tablet_id = tablet_id;
    }
    if (actual_from_ts) {
      *actual_from_ts = from_ts;
    }
    if (actual_to_ts) {
      *actual_to_ts = to_ts;
    }

    if (!expected_tablet_id.empty()) {
      SCHECK_EQ(expected_tablet_id, tablet_id, IllegalState, "Tablet id mismatch");
    }
    if (!expected_from_ts.empty()) {
      SCHECK_EQ(expected_from_ts, from_ts, IllegalState, "From ts mismatch");
    }
    if (!expected_to_ts.empty()) {
      SCHECK_EQ(expected_to_ts, to_ts, IllegalState, "To ts mismatch");
    }

    if (!from_ts.empty()) {
      SCHECK_EQ(1, cb_.get_total_over_replication() - over_replication_at_start, IllegalState,
                "Overreplication count mismatch");
      RETURN_NOT_OK(cb_.RemoveReplica(tablet_id, from_ts, "Remove replica for move"));
    }
    return Status::OK();
  }

  void TestMoveLeader(std::string* tablet_id,
                      const std::string& expected_from_ts,
                      const std::string& expected_to_ts) {
    std::string from_ts, to_ts;
    ASSERT_TRUE(ASSERT_RESULT(HandleLeaderMoves(tablet_id, &from_ts, &to_ts)));
    if (!expected_from_ts.empty()) {
      ASSERT_EQ(expected_from_ts, from_ts);
    }
    if (!expected_to_ts.empty()) {
      ASSERT_EQ(expected_to_ts, to_ts);
    }
  }
  void AddRunningReplica(TabletInfo* tablet, const std::shared_ptr<TSDescriptor>& ts_desc,
                         bool is_live = true) {
    std::shared_ptr<TabletReplicaMap> replicas =
      std::const_pointer_cast<TabletReplicaMap>(tablet->GetReplicaLocations());

    TabletReplica replica;
    NewReplica(
        ts_desc, tablet::RaftGroupStatePB::RUNNING, PeerRole::FOLLOWER,
        consensus::PeerMemberType::VOTER, &replica);
    InsertOrDie(replicas.get(), ts_desc->permanent_uuid(), replica);
    tablet->SetReplicaLocations(replicas);
  }

  void RemoveReplica(TabletInfo* tablet, std::shared_ptr<TSDescriptor> ts_desc) {
    std::shared_ptr<TabletReplicaMap> replicas =
      std::const_pointer_cast<TabletReplicaMap>(tablet->GetReplicaLocations());
    ASSERT_TRUE(replicas->erase(ts_desc->permanent_uuid()));
    tablet->SetReplicaLocations(replicas);
  }

  // Removes every replica of the tablet except those on the given tservers, so a test can
  // declare a tablet's layout by tserver uuid after PrepareTestState placed a replica everywhere.
  void KeepOnlyReplicasOn(TabletInfo* tablet, const std::set<TabletServerId>& keep_ts_uuids) {
    for (const auto& ts_desc : ts_descs_) {
      if (!keep_ts_uuids.contains(ts_desc->permanent_uuid())) {
        RemoveReplica(tablet, ts_desc);
      }
    }
  }

  // Moves the tablet's replica from one tserver to another, keeping the replication factor.
  void MoveReplica(
      TabletInfo* tablet, const std::shared_ptr<TSDescriptor>& from_ts,
      const std::shared_ptr<TSDescriptor>& to_ts) {
    RemoveReplica(tablet, from_ts);
    AddRunningReplica(tablet, to_ts);
  }

  // Fakes a completed split as the master sees it once the children report running: two running
  // children with the parent's replicas, recorded on the parent, which stays running until the
  // tservers request its deletion. Returns the children.
  Result<std::vector<TabletInfoPtr>> SplitTablet(const TabletInfoPtr& parent) {
    std::string start_key, end_key;
    uint64_t split_depth;
    {
      auto parent_lock = parent->LockForRead();
      const auto& partition = parent_lock->pb.partition();
      start_key = partition.partition_key_start();
      end_key = partition.partition_key_end();
      split_depth = parent_lock->pb.split_depth();
    }
    // The balancer does not look at partition ranges, so any key splits the parent.
    const auto split_key = start_key + "m";
    const auto& table = tables_.FindTableOrNull(cur_table_uuid_);
    std::vector<TabletInfoPtr> children;
    for (int i = 0; i < 2; ++i) {
      auto child = VERIFY_RESULT(CreateTablet(
          table, Format("$0-child-$1", parent->id(), i), i == 0 ? start_key : split_key,
          i == 0 ? split_key : end_key, split_depth + 1));
      child->SetReplicaLocations(
          std::make_shared<TabletReplicaMap>(*parent->GetReplicaLocations()));
      tablet_map_[child->id()] = child;
      children.push_back(child);
    }
    auto parent_lock = parent->LockForWrite();
    for (const auto& child : children) {
      parent_lock.mutable_data()->pb.add_split_tablet_ids(child->id());
    }
    parent_lock.Commit();
    return children;
  }

  void SetTabletState(const TabletInfoPtr& tablet, SysTabletsEntryPB::State state) {
    auto l = tablet->LockForWrite();
    l.mutable_data()->pb.set_state(state);
    l.Commit();
  }

  // Hides the tablet, which is what the master does instead of deleting it when a snapshot
  // schedule or a CDC stream retains it.
  void HideTablet(const TabletInfoPtr& tablet) {
    auto l = tablet->LockForWrite();
    l.mutable_data()->pb.set_hide_hybrid_time(HybridTime::FromMicros(1).ToUint64());
    l.Commit();
  }

  size_t GetLoad(const TabletServerId& ts_uuid) {
    return cb_.state_->GetLoad(ts_uuid);
  }

  int GetGlobalLoad(const TabletServerId& ts_uuid) {
    return cb_.global_state_->GetGlobalLoad(ts_uuid);
  }

  size_t GetPossiblyTransientLoad(const TabletServerId& ts_uuid) {
    return cb_.state_->GetPossiblyTransientLoad(ts_uuid);
  }

  bool IsSplitParent(const TabletId& tablet_id) {
    return cb_.state_->per_tablet_meta_.at(tablet_id).is_split_parent;
  }

  Result<size_t> EstimateTableLoadDifference() {
    return cb_.EstimateTableLoadDifference();
  }

  // Update the balancer's in-memory state as an add or a remove of a replica would, without
  // going through the balancing decisions.
  Status AddReplicaInState(const TabletId& tablet_id, const TabletServerId& to_ts) {
    return cb_.AddOrMoveReplica(tablet_id, "" /* from_ts */, to_ts, "test add");
  }

  Status RemoveReplicaInState(const TabletId& tablet_id, const TabletServerId& from_ts) {
    return cb_.RemoveReplica(tablet_id, from_ts, "test remove");
  }

  void MoveTabletLeader(TabletInfo* tablet, std::shared_ptr<TSDescriptor> ts_desc) {
    std::shared_ptr<TabletReplicaMap> replicas =
      std::const_pointer_cast<TabletReplicaMap>(tablet->GetReplicaLocations());
    for (auto& [ts_uuid, replica] : *replicas) {
      if (ts_uuid == ts_desc->permanent_uuid()) {
        replica.role = PeerRole::LEADER;
      } else {
        replica.role = PeerRole::FOLLOWER;
      }
    }
    tablet->SetReplicaLocations(replicas);
  }

  // Clear the tablets_added_ field from the state, used for testing.
  void ClearTabletsAddedForTest() {
    cb_.state_->tablets_added_.clear();
  }

  Options* GetOptions() {
    return cb_.state_->options_;
  }

  const TableId kTableId;
  ClusterLoadBalancerMocked cb_;

  int total_num_tablets_;
  std::vector<TabletInfoPtr> tablets_;
  BlacklistPB& blacklist_;
  BlacklistPB& leader_blacklist_;
  TableId cur_table_uuid_;
  TSDescriptorVector& ts_descs_;
  std::vector<AffinitizedZonesSet>& affinitized_zones_;
  TabletInfoMap& tablet_map_;
  TableIndex& tables_;
  ReplicationInfoPB& replication_info_;
  TabletToTabletServerMap& pending_add_replica_tasks_;
  TabletToTabletServerMap& pending_remove_replica_tasks_;
  TabletToTabletServerMap& pending_stepdown_leader_tasks_;
};

} // namespace master
} // namespace yb
