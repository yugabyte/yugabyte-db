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
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "yb/gutil/casts.h"

#include "yb/common/replica_type.h"

#include "yb/master/catalog_entity_info.pb.h"
#include "yb/master/cluster_balance_activity_info.h"
#include "yb/master/ts_descriptor.h"

#include "yb/util/size_literals.h"

DECLARE_int32(leader_balance_threshold);
DECLARE_bool(load_balancer_allow_normal_balancing_during_drain);
DECLARE_uint32(load_balancer_drain_max_load_above_average);
DECLARE_int32(load_balancer_max_concurrent_tablet_remote_bootstraps);
DECLARE_int32(load_balancer_max_concurrent_tablet_remote_bootstraps_per_table);
DECLARE_int32(load_balancer_max_inbound_remote_bootstraps_per_tserver);
DECLARE_int32(load_balancer_max_over_replicated_tablets);
DECLARE_int32(load_balancer_max_concurrent_adds);
DECLARE_int32(load_balancer_max_concurrent_removals);
DECLARE_int32(load_balancer_max_concurrent_moves);
DECLARE_int32(load_balancer_max_concurrent_moves_per_table);
DECLARE_int32(load_balancer_max_concurrent_tier_migrations);
DECLARE_int32(load_balancer_max_concurrent_tier_migrations_per_tserver);
DECLARE_int32(load_balancer_min_inbound_remote_bootstraps_per_tserver);
DECLARE_int64(remote_bootstrap_rate_limit_bytes_per_sec);
DECLARE_uint32(load_balancer_min_free_disk_space_pct);

namespace yb {
namespace master {

using ::yb::ReplicaType;

struct CBTabletMetadata {
  bool is_missing_replicas() { return is_under_replicated || !under_replicated_placements.empty(); }

  bool has_wrong_placements() {
    return !wrong_placement_tablet_servers.empty() || !blacklisted_tablet_servers.empty();
  }

  bool has_badly_placed_leader() {
    return !leader_blacklisted_tablet_servers.empty();
  }

  bool has_over_max_placements() { return !over_max_placements.empty(); }

  // Can the TS be added to any of the placements that lack a replica for this tablet.
  bool CanAddTSToMissingPlacements(const std::shared_ptr<TSDescriptor> ts_descriptor) const;

  // Number of running replicas for this tablet.
  int running = 0;

  // Number of starting replicas for this tablet.
  int starting = 0;

  int NumReplicas() const { return running + starting; }

  // If this tablet has fewer replicas than the configured number in the PlacementInfoPB.
  bool is_under_replicated = false;

  // Set of placement ids that have less replicas available than the configured minimums.
  std::unordered_set<CloudInfoPB, cloud_hash, cloud_equal_to> under_replicated_placements;

  // Set of placement ids that have more replicas than the configured maximums. This is
  // independent of over-replication: a tablet with exactly num_replicas replicas can still have a
  // placement block above its maximum (e.g. after the placement policy is changed).
  std::unordered_set<CloudInfoPB, cloud_hash, cloud_equal_to> over_max_placements;

  // Current running and starting replica counts per placement block.
  std::unordered_map<CloudInfoPB, size_t, cloud_hash, cloud_equal_to> placement_replica_counts;

  // If this tablet has more replicas than the configured number in the PlacementInfoPB.
  bool is_over_replicated;

  // A split parent with at least one running child, so it is about to be deleted. Its replicas
  // are not counted as load (see PerTableLoadState::GetLoad) and are never moved, but they are
  // still tracked for under-replication, placement and blacklist handling. Not set for a hidden
  // parent (PITR, xCluster or CDC retains it, so it is not about to be deleted) or before any
  // child runs (nothing is counted in the parent's place yet).
  bool is_split_parent = false;

  // Set of tablet server ids that can be candidates for removal, due to tablet being
  // over-replicated. For tablets with placement information, this will be all tablet servers
  // that are housing replicas of this tablet, in a placement with strictly more replicas than the
  // configured minimum (as that means there is at least one of them we can remove, and still
  // respect the minimum).
  //
  // For tablets with no placement information, this will be all the tablet servers currently
  // serving this tablet, as we can downsize with no restrictions in this case.
  std::set<TabletServerId> over_replicated_tablet_servers;

  // Set of tablet server ids whose placement information does not match that listed in the
  // table's PlacementInfoPB. This will happen when we change the configuration for the table or
  // the cluster.
  std::set<TabletServerId> wrong_placement_tablet_servers;

  // Set of tablet server ids with a remove of this tablet's replica still in flight. They are
  // dropped from the load state by RemoveReplica but still host the replica until the remove task
  // completes, so they must not be picked as a destination for this tablet.
  std::set<TabletServerId> removal_pending_tablet_servers;

  // Set of tablet server ids that have been blacklisted and as such, should not get any more load
  // assigned to them and should be prioritized for removing load.
  std::set<TabletServerId> blacklisted_tablet_servers;
  std::set<TabletServerId> leader_blacklisted_tablet_servers;

  // The tablet server id of the leader in this tablet's peer group.
  TabletServerId leader_uuid;

  // Leader stepdown failures. We use this to prevent retrying the same leader stepdown too soon.
  LeaderStepDownFailureTimes leader_stepdown_failures;

  // The size of the largest replica of this tablet, in bytes.
  uint64_t size = 0;

  std::string ToString() const;

  // If the size is 0, conservatively assume it is very big.
  size_t GetSizeOrDefault() const {
    return size == 0 ? 1_GB : size;
  }
};

using PathToTablets = std::unordered_map<std::string, std::set<TabletId>>;

struct CBTabletServerMetadata {
  std::string ToString() const {
    std::stringstream out;
    out << Format("Descriptor: $0, ", descriptor->ToString());
    out << Format("running_tablets: $0, ", running_tablets);
    out << Format("starting_tablets: $0, ", starting_tablets);
    out << Format("split_parent_tablets: $0, ", split_parent_tablets);
    out << Format("leaders: $0, ", leaders);
    out << Format("disabled_by_ts_tablets: $0, ", disabled_by_ts_tablets);
    out << Format("sorted_path_load: $0, ", sorted_path_load_by_tablets_count);
    out << Format("path_to_tablets: $0, ", path_to_tablets);
    return out.str();
  }
  // The TSDescriptor for this tablet server.
  std::shared_ptr<TSDescriptor> descriptor = nullptr;

  // Map from path to the set of tablet ids that this tablet server is currently running
  // on the path.
  PathToTablets path_to_tablets;

  // Map from path to the number of replicas that this tablet server is currently starting
  // on the path.
  std::unordered_map<std::string, int> path_to_starting_tablets_count;

  // Set of paths sorted descending by tablets count.
  std::vector<std::string> sorted_path_load_by_tablets_count;

  // Set of paths sorted ascending by tablet leaders count.
  std::vector<std::string> sorted_path_load_by_leader_count;

  // The set of tablet ids that this tablet server is currently running.
  std::set<TabletId> running_tablets;

  // The set of tablet ids that this tablet server is currently starting.
  std::set<TabletId> starting_tablets;

  // The subset of running_tablets and starting_tablets that are split parents about to be
  // deleted (CBTabletMetadata::is_split_parent). Not counted in this tablet server's load.
  std::set<TabletId> split_parent_tablets;

  // The set of tablet leader ids that this tablet server is currently running.
  std::set<TabletId> leaders;

  // Map from path to the set of tablet leader ids that this tablet server is currently running
  // on the path.
  PathToTablets path_to_leaders;

  // The set of tablet ids that this tablet server disabled (ex. after split).
  std::set<TabletId> disabled_by_ts_tablets;
};

struct CBTabletServerGlobalMetadata {
  std::string ToString() {
    return YB_STRUCT_TO_STRING(
        running_tablets_count, starting_tablets_count, split_parents_count, leaders_count,
        starting_tablets_size, disk_used_bytes, disk_capacity_bytes);
  }
  // Stores global load counts for a tablet server.
  // See definitions of these counts in CBTabletServerMetadata.
  int running_tablets_count = 0;
  int starting_tablets_count = 0;
  // Replicas of split parents about to be deleted. Included in the two counts above but not in
  // the global load.
  int split_parents_count = 0;
  int leaders_count = 0;
  // Size of all starting tablets on this TS, in bytes.
  size_t starting_tablets_size = 0;
  // Disk usage and capacity summed over the data paths this TS reported in its last heartbeat.
  uint64_t disk_used_bytes = 0;
  uint64_t disk_capacity_bytes = 0;
};

struct Options {
  Options() {
    if (kMaxConcurrentLeaderMovesPerTable == -1) {
      kMaxConcurrentLeaderMovesPerTable = kMaxConcurrentLeaderMoves;
    }
    if (kMaxTabletRemoteBootstraps < 0) {
      kMaxTabletRemoteBootstraps = std::numeric_limits<int>::max();
    }
    if (kMaxOverReplicatedTabletsPerTable < 0) {
      kMaxOverReplicatedTabletsPerTable = std::numeric_limits<int>::max();
    }
    if (kMaxTabletRemoteBootstrapsPerTable < 0) {
      kMaxTabletRemoteBootstrapsPerTable = std::numeric_limits<int>::max();
    }
    if (kMaxInboundRemoteBootstrapsPerTs < 0) {
      kMaxInboundRemoteBootstrapsPerTs = std::numeric_limits<int>::max();
    }
    if (kMaxConcurrentTierMigrations < 0) {
      kMaxConcurrentTierMigrations = std::numeric_limits<int>::max();
    }
    if (kMaxConcurrentTierMigrationsPerTs < 0) {
      kMaxConcurrentTierMigrationsPerTs = std::numeric_limits<int>::max();
    }
  }
  virtual ~Options() {}

  std::string ToString() {
    std::vector<std::pair<std::string, int>> lb_params = {
      {"AllowLimitStartingTablets", kAllowLimitStartingTablets},
      {"MaxTabletRemoteBootstraps", kMaxTabletRemoteBootstraps},
      {"MaxTabletRemoteBootstrapsPerTable", kMaxTabletRemoteBootstrapsPerTable},
      {"MaxInboundRemoteBootstrapsPerTs", kMaxInboundRemoteBootstrapsPerTs},
      {"AllowLimitOverReplicatedTablets", kAllowLimitOverReplicatedTablets},
      {"MaxOverReplicatedTablets", kMaxOverReplicatedTabletsPerTable},
      {"MaxConcurrentRemovals", kMaxConcurrentRemovals},
      {"MaxConcurrentAdds", kMaxConcurrentAdds},
      {"MaxConcurrentLeaderMoves", kMaxConcurrentLeaderMoves},
      {"MaxConcurrentLeaderMovesPerTable", kMaxConcurrentLeaderMovesPerTable}};

    std::stringstream out;
    for (const auto& param : lb_params) {
      out << Format("$0: $1, ", param.first, param.second);
    }
    out << Format("ReplicaType: $0, ", type);
    out << Format("LivePlacementUUID: $0, ", live_placement_uuid);
    out << Format("Read Replica Placement UUID: $0", placement_uuid);
    return out.str();
  }

  // If variance between load on TS goes past this number, we should try to balance.
  // Don't balance load variance lower than this else we will repeatedly bounce the same peer back
  // and forth.
  double kMinLoadVarianceToBalance = 2.0;

  // Whether to limit the number of tablets being spun up on the cluster at any given time.
  bool kAllowLimitStartingTablets = true;

  // Max number of tablets being remote bootstrapped across the cluster, if we enable limiting
  // this.
  int kMaxTabletRemoteBootstraps = FLAGS_load_balancer_max_concurrent_tablet_remote_bootstraps;

  // Max number of tablets being remote bootstrapped for a specific table, if we enable limiting
  // this.
  int kMaxTabletRemoteBootstrapsPerTable =
      FLAGS_load_balancer_max_concurrent_tablet_remote_bootstraps_per_table;

  // Max bootstrapping tablets per tablet server.
  int kMaxInboundRemoteBootstrapsPerTs =
      FLAGS_load_balancer_max_inbound_remote_bootstraps_per_tserver;

  int kMinInboundRemoteBootstrapsPerTs =
      FLAGS_load_balancer_min_inbound_remote_bootstraps_per_tserver;

  size_t kMaxInboundBytesPerTs =
      FLAGS_remote_bootstrap_rate_limit_bytes_per_sec * FLAGS_catalog_manager_bg_task_wait_ms
      / 1000;

  // Whether to limit the number of tablets that have more peers than configured at any given
  // time.
  bool kAllowLimitOverReplicatedTablets = true;

  // Max number of running tablet replicas that are over the configured limit.
  int kMaxOverReplicatedTabletsPerTable = FLAGS_load_balancer_max_over_replicated_tablets;

  // Whether normal (per-table and global) tablet moves run while replicas remain on blacklisted
  // tservers.
  bool kAllowNormalBalancingDuringDrain = FLAGS_load_balancer_allow_normal_balancing_during_drain;

  // How far above the average per-table load of its placement block a tserver may get from
  // replicas moved off blacklisted or wrongly placed tservers.
  uint32_t kMaxDrainLoadAboveAverage = FLAGS_load_balancer_drain_max_load_above_average;

  // Max number of over-replicated tablet peer removals to do in any one run of the load balancer.
  int kMaxConcurrentRemovals = FLAGS_load_balancer_max_concurrent_removals;

  // Max number of tablet peer replicas to add in any one run of the load balancer.
  int kMaxConcurrentAdds = FLAGS_load_balancer_max_concurrent_adds;

  // Max number of tablet leaders on tablet servers (across the cluster) to move in any one run of
  // the load balancer.
  int kMaxConcurrentLeaderMoves = FLAGS_load_balancer_max_concurrent_moves;

  // Max number of tablet leaders per table to move in any one run of the load balancer.
  int kMaxConcurrentLeaderMovesPerTable = FLAGS_load_balancer_max_concurrent_moves_per_table;

  // Tiered storage: tier migrations in flight at once (AlterTabletTier tasks pending, plus
  // replicas a tserver is still moving), within the placement this run balances and per tablet
  // server. The live replicas and each read replica placement run separately, each with its own
  // count.
  int kMaxConcurrentTierMigrations = FLAGS_load_balancer_max_concurrent_tier_migrations;
  int kMaxConcurrentTierMigrationsPerTs =
      FLAGS_load_balancer_max_concurrent_tier_migrations_per_tserver;

  // Either a live replica or a read.
  ReplicaType type;

  std::string placement_uuid;
  std::string live_placement_uuid;

  // TODO(bogdan): add state for leaders starting remote bootstraps, to limit on that end too.
};

// State for the cluster balancer that is not cleared between processing each placement (between
// the live and read-only placements).
class PerRunState {
 public:
  explicit PerRunState(const TabletInfoMap& tablet_map);
  uint32_t tablets_in_wrong_placement_ = 0;
  uint32_t blacklisted_leaders_ = 0;
  uint32_t total_table_load_difference_ = 0;
  uint64_t estimated_data_to_balance_bytes_ = 0;
  const TabletInfoMap& tablet_map_;
};

// Placement-wide state and metrics. This is cleared between processing each placement (between the
// live and read-only placements).
class GlobalLoadState {
 public:
  // Get the global load for a certain TS.
  int GetGlobalLoad(const TabletServerId& ts_uuid) const;

  // Get global leader load for a certain TS.
  int GetGlobalLeaderLoad(const TabletServerId& ts_uuid) const;

  // Heartbeat-reported usage plus the size of the starting replicas.
  uint64_t GetEstimatedDiskUsedBytes(const TabletServerId& ts_uuid) const;

  // Whether the TS can take additional_bytes and still leave
  // FLAGS_load_balancer_min_free_disk_space_pct of its capacity free.
  bool HasFreeDiskSpaceFor(const TabletServerId& ts_uuid, uint64_t additional_bytes) const;

  // For logging: TSs already below FLAGS_load_balancer_min_free_disk_space_pct.
  std::vector<std::string> DescribeTabletServersLowOnDiskSpace() const;

  std::string ToString() {
    std::string out = "{ drive_aware: " + std::to_string(drive_aware_) + ", ts_info: {[";
    for (const auto& ts_info : ts_descs_) {
      out += " ts_descriptor_info: " + ts_info->ToString();
      if (per_ts_global_meta_.find(ts_info->permanent_uuid()) != per_ts_global_meta_.end()) {
        out += ", global_load_count: " + per_ts_global_meta_[ts_info->permanent_uuid()].ToString();
      }
    }
    out += "]}, total_starting_tablets: " + std::to_string(total_starting_tablets_) +
           ", num_tablets_in_skipped_tables: " + std::to_string(num_tablets_in_skipped_tables_) +
           " }";
    return out;
  }

  // Used to determine how many tablets are being remote bootstrapped across the cluster.
  int total_starting_tablets_ = 0;

  // Number of tablets in tables this run skipped with a kSkipTableLoadBalancing warning. They are
  // not in per_ts_global_meta_, so a tserver's global load or leader count can be low by up to
  // this many. Widens the minimum variance for global tablet moves only.
  size_t num_tablets_in_skipped_tables_ = 0;

  TSDescriptorVector ts_descs_;

  bool drive_aware_ = true;

  // The list of tablet server ids that match the blacklist.
  std::set<TabletServerId> blacklisted_servers_;
  std::set<TabletServerId> leader_blacklisted_servers_;

  // The subset of blacklisted_servers_ that is there only because of a faulty drive, not because
  // an operator blacklisted it.
  std::set<TabletServerId> faulty_drive_servers_;

  // Replicas on explicitly blacklisted tservers across the tables this run analyzed, including
  // those whose replacement is still bootstrapping or whose removal is pending. Faulty-drive
  // tservers are drained too but not counted: a drive failure should not pause normal balancing.
  size_t num_blacklisted_replicas_ = 0;

  // List of tablet server ids that have pending deletes.
  std::unordered_map<TabletServerId, std::set<TabletId>> pending_deletes_;

  // Tiered storage: the replicas, by tablet server, with a migration in flight. Fed from three
  // sources that can all describe the same replica: its tablet report (still moving toward its
  // target), an AlterTabletTier task still pending, and the balancer's record of an
  // AlterTabletTier it sent whose report has not arrived yet, plus every one sent this run. Keyed
  // so a replica counts once whichever of them cover it. total_tier_migrations_in_flight_ is the
  // number of keys, for the placement's cap.
  std::unordered_map<TabletServerId, std::unordered_set<TabletId>> tier_migrations_in_flight_;
  int total_tier_migrations_in_flight_ = 0;

  // Records the replica as in flight; false when it already was.
  bool AddTierMigrationInFlight(const TabletId& tablet_id, const TabletServerId& ts_uuid) {
    if (!tier_migrations_in_flight_[ts_uuid].insert(tablet_id).second) {
      return false;
    }
    ++total_tier_migrations_in_flight_;
    return true;
  }

  int TierMigrationsInFlightOn(const TabletServerId& ts_uuid) const {
    auto it = tier_migrations_in_flight_.find(ts_uuid);
    return it == tier_migrations_in_flight_.end() ? 0 : narrow_cast<int>(it->second.size());
  }

  ClusterBalancerActivityInfo activity_info_;

 private:
  // Map from tablet server ids to the global metadata we store for each.
  std::unordered_map<TabletServerId, CBTabletServerGlobalMetadata> per_ts_global_meta_;

  friend class PerTableLoadState;
};

// Whether a tserver can host a replica of a tablet. kLater: it could, once a pending remove or
// delete of the tablet's replica on it clears, or once this run's add of the tablet completes.
enum class HostCheck { kNo, kLater, kYes };

// Outcome of looking for a destination for a replica on a blacklisted or wrongly placed tserver.
// kWaiting: a tserver can host it, but none can take it this run without exceeding its inbound
// remote bootstrap limits or the drain load bound, or before a pending remove or delete of the
// tablet on it clears.
enum class WrongPlacementMove { kSelected, kWaiting, kNoDestination };

class PerTableLoadState {
 public:
  TableId table_id_;
  explicit PerTableLoadState(GlobalLoadState* global_state);

  virtual ~PerTableLoadState();

  // Comparators used for sorting by load.
  bool CompareLoad(
      const TabletServerId& a, const TabletServerId& b,
      optional_ref<const TabletId> tablet_id);

  // Comparator functor to be able to wrap around the public but non-static compare methods that
  // end up using internal state of the class.
  struct LoadComparator {
    LoadComparator(
        PerTableLoadState* state, optional_ref<const TabletId> tablet_id)
        : state_(state), tablet_id_(tablet_id) {}

    bool operator()(const TabletServerId& a, const TabletServerId& b) const {
      return state_->CompareLoad(a, b, tablet_id_);
    }

    PerTableLoadState* state_;
    optional_ref<const TabletId> tablet_id_;
  };

  // Comparator to sort tablet servers' leader load.
  struct LeaderLoadComparator {
    explicit LeaderLoadComparator(PerTableLoadState* state, GlobalLoadState* global_state)
      : state_(state), global_state_(global_state) {}
    bool operator()(const TabletServerId& a, const TabletServerId& b);

    PerTableLoadState* state_;
    GlobalLoadState* global_state_;
  };

  // Get the load for a certain TS: its running and starting replicas, minus the split parents
  // about to be deleted.
  size_t GetLoad(const TabletServerId& ts_uuid) const;
  size_t GetTabletDriveLoad(const TabletServerId& ts_uuid, const TabletId& tablet_id) const;
  size_t GetPossiblyTransientLoad(const TabletServerId& ts_uuid) const;

  // Get the load for a certain TS.
  size_t GetLeaderLoad(const TabletServerId& ts_uuid) const;

  bool IsTsInLivePlacement(const TSDescriptorPtr& ts_desc) {
    return ts_desc->placement_uuid() == options_->live_placement_uuid;
  }

  // Whether the tserver belongs to the placement this run balances: the live placement for a
  // live run, the run's read replica placement otherwise.
  bool IsTsInRunPlacement(const TSDescriptorPtr& ts_desc) {
    if (options_->type == ReplicaType::kLive) {
      return IsTsInLivePlacement(ts_desc);
    }
    return !IsTsInLivePlacement(ts_desc) && ts_desc->placement_uuid() == options_->placement_uuid;
  }

  // Whether the replica is outside the placement this run balances (or its tserver is gone).
  bool ShouldSkipReplica(const TabletReplica& replica);

  // Method called when initially analyzing tablets, to build up load and usage information.
  // Returns an OK status if the method succeeded or an error if there are transient errors in
  // updating the internal state.
  Status UpdateTablet(TabletInfo* tablet);

  // Flags the tablet as a split parent about to be deleted (CBTabletMetadata::is_split_parent)
  // and stops counting its replicas in the per tablet server and global load.
  void MarkAsSplitParent(const TabletId& tablet_id);

  virtual void UpdateTabletServer(std::shared_ptr<TSDescriptor> ts_desc);

  void SetInitialized() {
    DCHECK(!initialized_);
    initialized_ = true;
  }

  // Checks whether a replica of tablet_id can be added to to_ts. from_ts is the tserver the
  // replica is moving from, or empty if this add has no source. Placement block maximums are
  // enforced here, with one exemption: if from_ts is in the same placement block as to_ts, the
  // move is allowed even if the block is at its maximum, since the remove that follows restores
  // the block to its cap (this keeps e.g. blacklist-driven same-block moves from deadlocking).
  // The exemption does not apply to under-replicated tablets, as no remove follows the add.
  // Callers must pass from_ts explicitly (empty if none) to make that decision conscious.
  Result<bool> CanAddTabletToTabletServer(
      const TabletId& tablet_id, const TabletServerId& to_ts, const TabletServerId& from_ts);

  // CanAddTabletToTabletServer without the inbound remote bootstrap limits: whether to_ts could
  // host the replica once it has room for another remote bootstrap.
  Result<bool> CanHostTabletOnTabletServer(
      const TabletId& tablet_id, const TabletServerId& to_ts, const TabletServerId& from_ts);
  Result<HostCheck> CheckHostTabletOnTabletServer(
      const TabletId& tablet_id, const TabletServerId& to_ts, const TabletServerId& from_ts);

  // The inbound remote bootstrap limits of CanAddTabletToTabletServer.
  bool HasInboundRemoteBootstrapCapacity(const TabletId& tablet_id, const TabletServerId& to_ts);

  // Whether a candidate in 'to_block' (its placement block from GetValidPlacement; ignored when
  // placement_ has no blocks) must have placement_'s storage tier: true with tiered storage on
  // when some non-blacklisted tserver of this run's placement that can serve that block has
  // registered the tier. Otherwise the tier is not enforced there, so it never blocks repair
  // into a block without it or a drain of the last tservers that had it. Liveness is ignored on
  // purpose: a tier tserver missing a few heartbeats must not let replicas land on the wrong
  // disk. Computed once per block (or once per placement) per run.
  bool IsStorageTierEnforced(const std::optional<CloudInfoPB>& to_block);

  // Caches the per-block effective maximums from placement_. Must be called once placement_ is
  // final for the run (see ClusterLoadBalancer::PopulateReplicationInfo).
  void CachePlacementBlockMaxReplicas();

  // Effective maximum number of replicas for the placement block matching cloud_info (as returned
  // by GetValidPlacement). Blocks without an explicit maximum are bounded by num_replicas.
  size_t PlacementBlockMaxReplicas(const CloudInfoPB& cloud_info) const;

  // For a TS specified by ts_uuid, this function checks if there is a placement
  // block in placement_info where this TS can be placed. If there doesn't exist
  // any, it returns std::nullopt. On the other hand if there is a placement block
  // that satisfies the criteria then it returns the cloud info of that block.
  // If there wasn't any placement information passed in placement_info then
  // it returns the cloud info of the TS itself.
  std::optional<CloudInfoPB> GetValidPlacement(const TabletServerId& ts_uuid);

  Result<WrongPlacementMove> CanSelectWrongPlacementReplicaToMove(
    const TabletId& tablet_id, TabletServerId* out_from_ts, TabletServerId* out_to_ts);

  // Which of an over-replicated tablet's replicas on blacklisted tservers to remove, or empty if
  // none should go. Prefers a removal candidate (over_replicated_tablet_servers, or wrongly
  // placed): a tablet can have several blacklisted replicas, e.g. when a tserver is blacklisted in
  // each zone and only one of them has been replaced, and removing the wrong one would leave its
  // placement block below its minimum or another block above its maximum. Otherwise picks one no
  // other tserver of its block can replace, presumed replaced in another block.
  Result<TabletServerId> BlacklistedReplicaToRemove(const TabletId& tablet_id);

  Status AddReplica(const TabletId& tablet_id, const TabletServerId& to_ts);

  Status RemoveReplica(const TabletId& tablet_id, const TabletServerId& from_ts);

  void SortLoad();

  void SortDriveLoad();

  Status MoveLeader(const TabletId& tablet_id,
                    const TabletServerId& from_ts,
                    const TabletServerId& to_ts = "",
                    const TabletServerId& to_ts_path = "");

  void SortLeaderLoad();

  void SortDriveLeaderLoad();

  int AdjustLeaderBalanceThreshold(int zone_set_size);

  Status AddRunningTablet(const TabletId& tablet_id,
                          const TabletServerId& ts_uuid,
                          const std::string& path);

  Status RemoveRunningTablet(const TabletId& tablet_id, const TabletServerId& ts_uuid);

  Status AddStartingTablet(const TabletId& tablet_id, const TabletServerId& ts_uuid);

  // Note: this does not call SortLeaderLoad.
  Status AddLeaderTablet(const TabletId& tablet_id,
                         const TabletServerId& ts_uuid,
                         const std::string& ts_path);

  // Note: this does not call SortLeaderLoad.
  Status RemoveLeaderTablet(const TabletId& tablet_id, const TabletServerId& ts_uuid);

  Status AddDisabledByTSTablet(const TabletId& tablet_id, const TabletServerId& ts_uuid);

  std::string ToString() const {
    std::stringstream out;
    out << "{ ";
    if (VLOG_IS_ON(3)) {
      out << "per_tablet_meta: [";
      for (const auto& tablet_meta : per_tablet_meta_) {
        out << " " + tablet_meta.first + ": " + tablet_meta.second.ToString();
      }
      out << "], ";
    }
    out << "per_ts_meta: [";
    for (const auto& ts_meta : per_ts_meta_) {
      out << " " + ts_meta.first + ": " + ts_meta.second.ToString();
    }
    out << " ], ";

    out << Format("placement: $0, ", placement_.ShortDebugString());
    out << Format("total_running: $0, ", total_running_);
    out << Format("total_starting: $0, ", total_starting_);
    out << Format("sorted_load: $0, ", sorted_load_);
    out << Format("tablets_missing_replicas: $0, ", tablets_missing_replicas_);
    out << Format("tablets_over_replicated: $0, ", tablets_over_replicated_);
    out << Format("tablets_wrong_placement: $0, ", tablets_wrong_placement_);
    out << Format("tablets_with_badly_placed_leaders: $0, ", tablets_with_badly_placed_leaders_);
    out << Format("tablets_added: $0, ", tablets_added_);
    out << Format("leader_balance_threshold: $0, ", leader_balance_threshold_);
    out << Format("sorted_leader_load: $0, ", sorted_leader_load_);
    out << Format("use_preferred_zones: $0, ", use_preferred_zones_);
    out << Format("check_ts_liveness_: $0, ", check_ts_liveness_);
    out << Format("allow_only_leader_balancing: $0, ", allow_only_leader_balancing_);

    out << "affinitized_zones: [";
    for (size_t i = 0; i < affinitized_zones_.size(); ++i) {
      out << "priority " << i << ": [";
      for (const auto& zone : affinitized_zones_[i]) {
        out << zone.ShortDebugString() << ", ";
      }
      out << "], ";
    }
    out << " ] }";
    out << ", num_running_tablets: " << num_running_tablets_;
    out << ", num_split_parents: " << num_split_parents_;
    out << ", average_tablet_size: " << average_tablet_size_;
    return out.str();
  }

  // PerTableLoadState member fields

  // Map from tablet ids to the metadata we store for each.
  std::unordered_map<TabletId, CBTabletMetadata> per_tablet_meta_;

  // Map from tablet server ids to the metadata we store for each.
  std::unordered_map<TabletServerId, CBTabletServerMetadata> per_ts_meta_;

  // Placement information for this table. This will be used for both
  // determining over-replication, by checking num_replicas, but also for az awareness, by keeping
  // track of the placement block policies between cluster and table level.
  PlacementInfoPB placement_;

  // Caches for IsStorageTierEnforced: the whole placement when it has no blocks, else per block.
  std::optional<bool> storage_tier_enforced_;
  std::unordered_map<CloudInfoPB, bool, cloud_hash, cloud_equal_to> storage_tier_enforced_by_block_;

  // Effective maximum replicas per placement block of placement_, see
  // CachePlacementBlockMaxReplicas.
  std::unordered_map<CloudInfoPB, size_t, cloud_hash, cloud_equal_to>
      placement_block_max_replicas_;

  // Total number of running tablet replicas in the cluster.
  int total_running_ = 0;

  // Total number of tablet replicas being started across the cluster.
  int total_starting_ = 0;

  // Set of ts_uuid sorted ascending by load. This is the actual raw data of TS load.
  std::vector<TabletServerId> sorted_load_;

  // Set of tablet ids that have been determined to have missing replicas. This can mean they are
  // generically under-replicated (2 replicas active, but 3 configured), or missing replicas in
  // certain placements (3 replicas active out of 3 configured, but no replicas in one of the AZs
  // listed in the placement blocks).
  std::set<TabletId> tablets_missing_replicas_;

  // Set of tablet ids that have been temporarily over-replicated. This is used to pick tablets
  // to potentially bring back down to their proper configured size, if there are more running than
  // expected.
  std::set<TabletId> tablets_over_replicated_;

  // Tablets with a placement block above its maximum that, at analysis time, are neither missing
  // replicas nor over-replicated, so the maximum violation is repaired by an add-before-remove
  // move (HandleAddIfOverMaxPlacement). Missing replicas and over-replication are handled first by
  // their own paths, and the removal path steers over-replicated removals to the offending block.
  // Membership is not updated as adds happen within a run; tablets_added_ guards re-handling.
  std::set<TabletId> tablets_over_max_placements_;

  // Set of tablet ids that have been determined to have replicas in incorrect placements.
  std::set<TabletId> tablets_wrong_placement_;

  // Set of tablet ids that have leaders in leader blacklisted placements.
  std::set<TabletId> tablets_with_badly_placed_leaders_;

  // List of tablet ids that have been added to a new tablet server.
  std::set<TabletId> tablets_added_;

  // Number of leaders per each tablet server to balance below.
  const int leader_balance_threshold_ = 0;

  // Table server ids that are eligible for leader placement.
  // The outer list is sorted by descending priority (value 1 is highest priority).
  // The inner list servers are sorted by ascending leader load.
  // Blacklisted servers are considered to have least priority and maximum load.
  // Ex: Say we have the following servers:
  // A: 3 leaders, priority 1
  // B: 2 leaders, priority 1
  // C: 5 leaders, priority 2
  // D: 4 leaders, No priority
  // E: 3 leaders, No priority
  // F: 1 leaders, No priority, leader blacklist
  // We will populate in the following manner:
  // [[B,A] [C],[E,D,F]]
  // And if B was also leader blacklisted:
  // [[A] [C],[E,D,B,F]]
  // If affinitized leaders is not enabled, all servers are treated as priority 1.
  std::vector<std::vector<TabletServerId>> sorted_leader_load_;

  std::unordered_map<TableId, TabletToTabletServerMap> pending_add_replica_tasks_;
  std::unordered_map<TableId, TabletToTabletServerMap> pending_remove_replica_tasks_;
  std::unordered_map<TableId, TabletToTabletServerMap> pending_stepdown_leader_tasks_;
  // Tiered storage: AlterTabletTier tasks of this table still pending, plus the ones sent this
  // run, so a replica is told once. A task completes on the tserver's reply; from then until the
  // replica's next report the balancer's own record of the send
  // (ClusterLoadBalancer::tier_migrations_awaiting_report_) stands in for it.
  TabletToTabletServersMap pending_tier_migration_tasks_;

  // Time at which we started the current round of load balancing.
  MonoTime current_time_;

  // The knobs we use for tweaking the flow of the algorithm.
  Options* options_;

  // Pointer to the cluster global state so that it can be updated when operations like add or
  // remove are executed.
  GlobalLoadState* global_state_;

  // Boolean whether tablets for this table should respect the affinitized zones.
  bool use_preferred_zones_ = true;

  // check_ts_liveness_ is used to indicate if the TS descriptors
  // need to be checked if they are live and considered for Load balancing.
  // In most scenarios, this would be true, except when we use the cluster_balance_mocked.h
  // for triggering LB scenarios.
  bool check_ts_liveness_ = true;
  // Allow only leader balancing for this table.
  bool allow_only_leader_balancing_ = false;

  // List of availability zones for affinitized leaders.
  std::vector<AffinitizedZonesSet> affinitized_zones_;

  int num_running_tablets_ = 0;

  // Running split parents about to be deleted, which are left out of the load (see
  // MarkAsSplitParent). Included in num_running_tablets_.
  int num_split_parents_ = 0;

  // This table's part of GlobalLoadState::num_blacklisted_replicas_, added to it only once the
  // table's analysis succeeds, so a table the run skips does not pause normal balancing.
  size_t num_blacklisted_replicas_ = 0;

  // Average size of a running tablet in the table.
  uint64_t average_tablet_size_ = 0;

 private:
  // Whether the fields above are all initialized correctly
  // State-modifying functions that expect to only be called before / after initialization
  // can SCHECK initialized_ is false / true respectively.
  bool initialized_ = false;

  size_t GetReplicaCount(std::shared_ptr<const TabletReplicaMap> replica_map);
  const std::string uninitialized_ts_meta_format_msg_ =
      "Found uninitialized ts_meta: ts_uuid: $0, table_uuid: $1";

  DISALLOW_COPY_AND_ASSIGN(PerTableLoadState);
}; // PerTableLoadState

// Valid tservers should not include blacklisted tservers. Disk space is not considered, so the
// distribution returned here is not necessarily one the cluster balancer is able to reach.
using TsTableLoadMap = std::unordered_map<TabletServerId, size_t>;
Result<TsTableLoadMap> CalculateOptimalLoadDistribution(
    const TSDescriptorVector& valid_tservers, const PlacementInfoPB& placement_info,
    const TsTableLoadMap& current_loads, size_t num_tablets);
size_t CalculateTableLoadDifference(
    const TsTableLoadMap& current_loads, const TsTableLoadMap& goal_loads);

} // namespace master
} // namespace yb
