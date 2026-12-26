// Copyright (c) YugabyteDB, Inc.

#pragma once

#include "yb/master/cluster_balance.h"
#include "yb/master/cluster_balance_util.h"
#include "yb/master/master_fwd.h"
#include "yb/master/ts_manager.h"

namespace yb::master {

class ClusterLoadBalancerMocked : public ClusterLoadBalancer {
 public:
  explicit ClusterLoadBalancerMocked(const TableId& table_id) : ClusterLoadBalancer(nullptr)  {
    const int kHighNumber = 100;
    options_.kMaxConcurrentAdds = kHighNumber;
    options_.kMaxConcurrentRemovals = kHighNumber;
    options_.kAllowLimitStartingTablets = false;
    options_.kAllowLimitOverReplicatedTablets = false;

    auto table_state = std::make_unique<PerTableLoadState>(global_state_.get());
    table_state->options_ = &options_;
    state_ = table_state.get();
    per_table_states_[table_id] = std::move(table_state);
    ResetOptions();

    InitTablespaceManager();
  }

  // Overrides for base class functionality to bypass calling CatalogManager.
  void GetAllDescriptors(TSDescriptorVector* ts_descs) const override {
    *ts_descs = ts_descs_;
  }

  void GetAllAffinitizedZones(
      const ReplicationInfoPB& replication_info,
      std::vector<AffinitizedZonesSet>* affinitized_zones) const override {
    *affinitized_zones = affinitized_zones_;
  }

  std::optional<std::reference_wrapper<const TabletInfoPtr>> GetTabletInfo(
      const TabletId& id) const override {
    auto it = tablet_map_.find(id);
    if (it == tablet_map_.end()) {
      return std::nullopt;
    }
    return std::cref(it->second);
  }

  ReplicationInfoPB GetTableReplicationInfo(const TableInfoPtr& table) const override {
    return replication_info_;
  }

  ReplicationInfoPB GetClusterReplicationInfo() const override {
    return replication_info_;
  }

  const PerTableLoadState* GetTableState(const TableId& table_id) {
    return per_table_states_[table_id].get();
  }

  void SetBlacklistAndPendingDeleteTS() override {
    for (const auto& ts_desc : global_state_->ts_descs_) {
      AddTSIfBlacklisted(ts_desc, blacklist_, false);
      AddTSIfBlacklisted(ts_desc, leader_blacklist_, true);
      global_state_->pending_deletes_[ts_desc->permanent_uuid()] =
          ts_desc->TabletsPendingDeletion();
    }
  }

  Status SendAddReplica(
      const TabletInfoPtr& tablet, const TabletServerId& ts_uuid, const std::string& reason)
      override {
    return Status::OK();
  }
  Status SendRemoveReplica(
      const TabletInfoPtr& tablet, const TabletServerId& ts_uuid, const std::string& reason)
      override {
    return Status::OK();
  }
  Status SendMoveLeader(
      const TabletInfoPtr& tablet, const TabletServerId& ts_uuid,
      bool also_remove_replica, const std::string& reason,
      const TabletServerId& new_leader_ts_uuid) override {
    return Status::OK();
  }

  void GetPendingTasks(const TableInfoPtr& table,
                       TabletToTabletServerMap* pending_add_replica_tasks,
                       TabletToTabletServerMap* pending_remove_replica_tasks,
                       TabletToTabletServerMap* pending_stepdown_leader_tasks,
                       TabletToTabletServersMap* pending_tier_migration_tasks) override {
    *pending_add_replica_tasks = pending_add_replica_tasks_;
    *pending_remove_replica_tasks = pending_remove_replica_tasks_;
    *pending_stepdown_leader_tasks = pending_stepdown_leader_tasks_;
    *pending_tier_migration_tasks = pending_tier_migration_tasks_;
  }

  struct TierMigrationSent {
    TabletId tablet_id;
    TabletServerId ts_uuid;
    std::string target_tier;
  };
  Status SendAlterTabletTier(
      const TabletInfoPtr& tablet, const TabletServerId& ts_uuid, const std::string& target_tier,
      const std::string& reason) override {
    tier_migrations_sent_.push_back({tablet->tablet_id(), ts_uuid, target_tier});
    return Status::OK();
  }

  void ResetTableStatePtr(const TableId& table_id, Options* options) override {
    if (state_) {
      options = state_->options_;
    }
    auto table_state = std::make_unique<PerTableLoadState>(global_state_.get());
    table_state->options_ = options;
    table_state->check_ts_liveness_ = false;
    state_ = table_state.get();

    per_table_states_[table_id] = std::move(table_state);
  }

  void InitTablespaceManager() override {
    tablespace_manager_ = std::make_shared<YsqlTablespaceManager>(nullptr, nullptr);
  }

  void SetOptions(ReplicaType type, const std::string& placement_uuid) {
    state_->options_->type = type;
    state_->options_->placement_uuid = placement_uuid;
  }

  void ResetOptions() { SetOptions(ReplicaType::kLive, ""); }

  Options options_;
  TSDescriptorVector ts_descs_;
  std::vector<AffinitizedZonesSet> affinitized_zones_;
  TabletInfoMap tablet_map_;
  TableIndex tables_;
  ReplicationInfoPB replication_info_;
  BlacklistPB blacklist_;
  BlacklistPB leader_blacklist_;
  TabletToTabletServerMap pending_add_replica_tasks_;
  TabletToTabletServerMap pending_remove_replica_tasks_;
  TabletToTabletServerMap pending_stepdown_leader_tasks_;
  TabletToTabletServersMap pending_tier_migration_tasks_;
  std::vector<TierMigrationSent> tier_migrations_sent_;

  friend class TestLoadBalancerEnterprise;
};

} // namespace yb::master
