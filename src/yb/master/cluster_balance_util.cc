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

#include "yb/master/cluster_balance_util.h"

#include <algorithm>

#include "yb/gutil/map-util.h"

#include "yb/common/common_net.h"
#include "yb/master/catalog_entity_info.h"
#include "yb/master/catalog_manager_util.h"
#include "yb/master/master_cluster.pb.h"

#include "yb/util/atomic.h"
#include "yb/util/format.h"
#include "yb/util/status_format.h"
#include "yb/util/strongly_typed_bool.h"

using std::string;
using std::vector;

DECLARE_int32(min_leader_stepdown_retry_interval_ms);

DECLARE_int32(leader_balance_threshold);

DECLARE_int32(leader_balance_unresponsive_timeout_ms);

DECLARE_int32(replication_factor);

DECLARE_bool(allow_leader_balancing_dead_node);

DECLARE_bool(enable_tiered_storage);

namespace yb {
namespace master {

namespace {
Result<bool> IsReplicaConsensusReady(
    const std::string& ts_uuid, const TabletId& tablet_id, const TabletReplica& replica) {
  switch (replica.state) {
    case tablet::NOT_STARTED: FALLTHROUGH_INTENDED;
    case tablet::BOOTSTRAPPING: FALLTHROUGH_INTENDED;
    case tablet::FAILED: FALLTHROUGH_INTENDED;
    case tablet::QUIESCING: FALLTHROUGH_INTENDED;
    case tablet::SHUTDOWN:
      return false;
    case tablet::UNKNOWN: FALLTHROUGH_INTENDED;
    case tablet::RUNNING: FALLTHROUGH_INTENDED;
    default:
      break;
  }
  VLOG(3) << "Replica " << replica.ToString() << " has " << RaftGroupStatePB_Name(replica.state)
          << " state. Using consensus state (" << PeerMemberType_Name(replica.member_type)
          << ") to determine if it is consensus ready";
  // When a new peer is undergoing remote bootstrap, it fetches data from the rbs source and then
  // opens the table locally (undergoes local bootstrap, starts consensus, switches state from
  // BOOTSTRAPPING to RUNNING). After this point, the leader notices a peer in PRE_VOTER and
  // promotes it to VOTER only if the leader has the required WAL records to catch the peer up.
  //
  // Hence, a peer with state RUNNING but with PRE_VOTER type is still treated and not consensus
  // ready and contributes to ongoing remote boostraps.
  switch (replica.member_type) {
    case consensus::OBSERVER: FALLTHROUGH_INTENDED;
    case consensus::VOTER:
      return true;
    case consensus::PRE_OBSERVER: FALLTHROUGH_INTENDED;
    case consensus::PRE_VOTER:
      return false;
    default:
      return STATUS_FORMAT(
          IllegalState, "Unexpected member type $0 for peer $1 of tablet $2", replica.member_type,
          ts_uuid, tablet_id);
  }
}
}  // namespace

bool CBTabletMetadata::CanAddTSToMissingPlacements(
    const std::shared_ptr<TSDescriptor> ts_descriptor) const {
  for (const auto& under_replicated_ci : under_replicated_placements) {
    VLOG(3) << "Checking if ts " << ts_descriptor->ToString()
            << " is in missing placement " << under_replicated_ci.ShortDebugString();
    // A prefix.
    if (ts_descriptor->MatchesCloudInfo(under_replicated_ci)) {
      VLOG(3) << "TS " << ts_descriptor->permanent_uuid() << " matches";
      return true;
    }
  }
  return false;
}

std::string CBTabletMetadata::ToString() const {
  return YB_STRUCT_TO_STRING(
      running, starting, is_under_replicated, under_replicated_placements,
      is_over_replicated, is_split_parent, over_replicated_tablet_servers, over_max_placements,
      wrong_placement_tablet_servers, removal_pending_tablet_servers, blacklisted_tablet_servers,
      leader_blacklisted_tablet_servers, leader_uuid, leader_stepdown_failures, size);
}

PerRunState::PerRunState(const TabletInfoMap& tablet_map) : tablet_map_(tablet_map) {}

int GlobalLoadState::GetGlobalLoad(const TabletServerId& ts_uuid) const {
  const auto& ts_meta = per_ts_global_meta_.at(ts_uuid);
  return ts_meta.starting_tablets_count + ts_meta.running_tablets_count -
         ts_meta.split_parents_count;
}

int GlobalLoadState::GetGlobalLeaderLoad(const TabletServerId& ts_uuid) const {
  const auto& ts_meta = per_ts_global_meta_.at(ts_uuid);
  return ts_meta.leaders_count;
}

uint64_t GlobalLoadState::GetEstimatedDiskUsedBytes(const TabletServerId& ts_uuid) const {
  const auto it = per_ts_global_meta_.find(ts_uuid);
  if (it == per_ts_global_meta_.end()) {
    return 0;
  }
  return it->second.disk_used_bytes + it->second.starting_tablets_size;
}

bool GlobalLoadState::HasFreeDiskSpaceFor(
    const TabletServerId& ts_uuid, uint64_t additional_bytes) const {
  const uint64_t min_free_pct =
      std::min<uint64_t>(FLAGS_load_balancer_min_free_disk_space_pct, 100);
  if (min_free_pct == 0) {
    return true;
  }
  const auto it = per_ts_global_meta_.find(ts_uuid);
  if (it == per_ts_global_meta_.end() || it->second.disk_capacity_bytes == 0) {
    return true;
  }
  const auto capacity = it->second.disk_capacity_bytes;
  const auto max_used_bytes = capacity - capacity * min_free_pct / 100;
  const auto estimated_used_bytes = it->second.disk_used_bytes + it->second.starting_tablets_size;
  return estimated_used_bytes + additional_bytes <= max_used_bytes;
}

std::vector<std::string> GlobalLoadState::DescribeTabletServersLowOnDiskSpace() const {
  std::vector<std::string> descriptions;
  for (const auto& [ts_uuid, ts_meta] : per_ts_global_meta_) {
    if (HasFreeDiskSpaceFor(ts_uuid, 0 /* additional_bytes */)) {
      continue;
    }
    descriptions.push_back(Format("$0 ($1 of $2 bytes in use)", ts_uuid,
        GetEstimatedDiskUsedBytes(ts_uuid), ts_meta.disk_capacity_bytes));
  }
  return descriptions;
}

PerTableLoadState::PerTableLoadState(GlobalLoadState* global_state)
    : leader_balance_threshold_(FLAGS_leader_balance_threshold),
      current_time_(MonoTime::Now()),
      global_state_(global_state) {}

PerTableLoadState::~PerTableLoadState() {}

bool PerTableLoadState::LeaderLoadComparator::operator()(
    const TabletServerId& a, const TabletServerId& b) {
  // Primary criteria: whether tserver is leader blacklisted.
  auto a_leader_blacklisted =
      global_state_->leader_blacklisted_servers_.find(a) !=
          global_state_->leader_blacklisted_servers_.end();
  auto b_leader_blacklisted =
      global_state_->leader_blacklisted_servers_.find(b) !=
          global_state_->leader_blacklisted_servers_.end();
  if (a_leader_blacklisted != b_leader_blacklisted) {
    return !a_leader_blacklisted;
  }

  // Use global leader load as tie-breaker.
  auto a_load = state_->GetLeaderLoad(a);
  auto b_load = state_->GetLeaderLoad(b);
  if (a_load == b_load) {
    a_load = state_->global_state_->GetGlobalLeaderLoad(a);
    b_load = state_->global_state_->GetGlobalLeaderLoad(b);
    if (a_load == b_load) {
      return a < b;
    }
  }
  // Secondary criteria: tserver leader load.
  return a_load < b_load;
}

bool PerTableLoadState::CompareLoad(
    const TabletServerId& a, const TabletServerId& b, optional_ref<const TabletId> tablet_id) {
  auto load_a = GetLoad(a);
  auto load_b = GetLoad(b);
  if (load_a != load_b) {
    return load_a < load_b;
  }
  // Use global load as a heuristic to help break ties.
  load_a = global_state_->GetGlobalLoad(a);
  load_b = global_state_->GetGlobalLoad(b);
  if (load_a != load_b) {
    return load_a < load_b;
  }
  if (tablet_id) {
    load_a = GetTabletDriveLoad(a, *tablet_id);
    load_b = GetTabletDriveLoad(b, *tablet_id);
    if (load_a != load_b) {
      return load_a < load_b;
    }
  }
  return a < b;
}

size_t PerTableLoadState::GetLoad(const TabletServerId& ts_uuid) const {
  const auto& ts_meta = per_ts_meta_.at(ts_uuid);
  // split_parent_tablets is a subset of the other two sets, so this does not wrap.
  return ts_meta.starting_tablets.size() + ts_meta.running_tablets.size() -
         ts_meta.split_parent_tablets.size();
}

size_t PerTableLoadState::GetPossiblyTransientLoad(const TabletServerId& ts_uuid) const {
  return std::ranges::count_if(
      per_ts_meta_.at(ts_uuid).running_tablets, [this](const auto& tablet_id) {
        const auto& tablet_meta = per_tablet_meta_.at(tablet_id);
        // A split parent is already left out of GetLoad, so it is not discounted again here.
        return tablet_meta.is_over_replicated && !tablet_meta.is_split_parent;
      });
}

size_t PerTableLoadState::GetTabletDriveLoad(
    const TabletServerId& ts_uuid, const TabletId& tablet_id) const {
  const auto& ts_meta = per_ts_meta_.at(ts_uuid);
  for (const auto& [_, tablets] : ts_meta.path_to_tablets) {
    if (tablets.contains(tablet_id)) {
      return tablets.size();
    }
  }
  LOG(DFATAL) << "Did not find tablet " << tablet_id << " on tserver " << ts_uuid;
  return 0;
}

size_t PerTableLoadState::GetLeaderLoad(const TabletServerId& ts_uuid) const {
  return per_ts_meta_.at(ts_uuid).leaders.size();
}

bool PerTableLoadState::ShouldSkipReplica(const TabletReplica& replica) {
  auto desc = replica.ts_desc.lock();
  return !desc || !IsTsInRunPlacement(desc);
}

size_t PerTableLoadState::GetReplicaCount(std::shared_ptr<const TabletReplicaMap> replica_map) {
  size_t replica_size = 0;
  for (const auto& replica_it : *replica_map) {
    if (ShouldSkipReplica(replica_it.second)) {
      continue;
    }
    replica_size++;
  }
  return replica_size;
}

Status PerTableLoadState::UpdateTablet(TabletInfo *tablet) {
  VLOG(3) << "Updating per table state for tablet " << tablet->tablet_id();
  const auto& tablet_id = tablet->id();
  // Set the per-tablet entry to empty default and get the reference for filling up information.
  auto& tablet_meta = per_tablet_meta_[tablet_id];

  // Get replicas for this tablet.
  auto replica_map = tablet->GetReplicaLocations();

  // Get the number of relevant replicas in the replica map.
  size_t replica_count = GetReplicaCount(replica_map);

  // Set state information for both the tablet and the tablet server replicas.
  for (const auto& [ts_uuid, replica] : *replica_map) {
    // Fill out leader info even if we are skipping this replica. Useful for under-replication to
    // know if we have any leader for this tablet, even if outside of our cluster.
    if (replica.role == PeerRole::LEADER) {
      tablet_meta.leader_uuid = ts_uuid;
    }

    tablet_meta.size = std::max(tablet_meta.size, replica.drive_info.total_size);

    if (ShouldSkipReplica(replica)) {
      continue;
    }

    VLOG(3) << "Obtained replica " << replica.ToString() << " for tablet " << tablet_id;
    if (per_ts_meta_.find(ts_uuid) == per_ts_meta_.end()) {
      return STATUS_FORMAT(
        IllegalState, "TServer $0 has a replica of tablet $1 but is not in the master's tserver "
        "list (replaced, or registered after this load-balancer run started)", ts_uuid, tablet_id);
    }
    auto& meta_ts = per_ts_meta_[ts_uuid];

    // Tiered storage: a replica the tserver is moving toward its target (IN_PROGRESS) counts
    // against the migration caps until the tserver reports it on the target tier, converged (DONE)
    // or gave up (FAILED). NONE is a replica not open yet (still bootstrapping, or a FAILED peer)
    // or one no pass has scanned since its tserver started, so nothing is moving it; DONE with
    // another current tier is a replica on a tserver with no disk on its target, which runs on
    // its home disk and never moves. Neither, like a replica on a dead tserver, may hold a slot.
    // The Raft state is not consulted: a follower is UNKNOWN here for a heartbeat after every term
    // or config change, and its migration does not pause for that.
    if (!replica.target_storage_tier.empty() &&
        replica.current_storage_tier != replica.target_storage_tier &&
        replica.tier_migration_state == tserver::TierMigrationStatusPB::IN_PROGRESS &&
        meta_ts.descriptor->HasStorageTier(replica.target_storage_tier) &&
        (!check_ts_liveness_ || meta_ts.descriptor->IsLiveAndHasReported())) {
      global_state_->AddTierMigrationInFlight(tablet_id, ts_uuid);
      global_state_->activity_info_.has_ongoing_tier_migrations_ = true;
    }

    // If the TS of this replica is deemed DEAD then perform LBing only if it is blacklisted.
    if (check_ts_liveness_ && !meta_ts.descriptor->IsLiveAndHasReported()) {
      if (!global_state_->blacklisted_servers_.count(ts_uuid)) {
        if (FLAGS_allow_leader_balancing_dead_node) {
          allow_only_leader_balancing_ = true;
          YB_LOG_EVERY_N_SECS_OR_VLOG(INFO, 30, 3)
              << Format("Master leader not received heartbeat from ts $0. "
                        "Only performing leader balancing for tables with replicas"
                        " in this TS.", ts_uuid);
        } else {
          return STATUS_FORMAT(LeaderNotReadyToServe, "Master leader has not yet received "
              "heartbeat from ts $0. Aborting load balancing.", ts_uuid);
        }
      } else {
        YB_LOG_EVERY_N_SECS_OR_VLOG(INFO, 30, 3)
            << Format("Master leader not received heartbeat from ts $0 but it is "
                      "blacklisted. Continuing LB operations for tables with replicas"
                      " in this TS.", ts_uuid);
      }
    }

    // Fill leader info.
    if (replica.role == PeerRole::LEADER) {
      RETURN_NOT_OK(AddLeaderTablet(tablet_id, ts_uuid, replica.fs_data_dir));
    }

    bool is_replica_running_and_consensus_ready =
        VERIFY_RESULT(IsReplicaConsensusReady(ts_uuid, tablet_id, replica));
    VLOG(3) << "Tablet " << tablet_id << " for table " << table_id_ << " is in state "
            << RaftGroupStatePB_Name(replica.state) << " on peer " << ts_uuid;

    if (is_replica_running_and_consensus_ready) {
      RETURN_NOT_OK(AddRunningTablet(tablet_id, ts_uuid, replica.fs_data_dir));
    } else {
      // Usually an in-progress remote bootstrap, but SHUTDOWN / QUIESCING peers land here too and
      // are counted as starting.
      RETURN_NOT_OK(AddStartingTablet(tablet_id, ts_uuid));
      ++meta_ts.path_to_starting_tablets_count[replica.fs_data_dir];
      // If there are any starting tablets, there are ongoing remote bootstraps, so the cluster
      // balancer is not idle.
      global_state_->activity_info_.has_ongoing_remote_bootstraps_ = true;
    }

    if (replica.should_disable_lb_move) {
      RETURN_NOT_OK(AddDisabledByTSTablet(tablet_id, ts_uuid));
      VLOG(3) << "Replica was disabled by TS: " << replica.ToString();
    }

    // If this replica is blacklisted, we want to keep track of these specially, so we can
    // prioritize accordingly.
    if (global_state_->blacklisted_servers_.count(ts_uuid)) {
      VLOG(3) << "Replica " << ts_uuid << " is blacklisted, so need to move it out";
      if (tablet_meta.blacklisted_tablet_servers.insert(ts_uuid).second &&
          !global_state_->faulty_drive_servers_.contains(ts_uuid)) {
        ++num_blacklisted_replicas_;
      }
    }

    // If this replica has blacklisted leader, we want to keep track of these specially, so we can
    // prioritize accordingly.
    if (replica.role == PeerRole::LEADER &&
      global_state_->leader_blacklisted_servers_.count(ts_uuid)) {
      VLOG(3) << "Replica " << ts_uuid << " is leader blacklisted, so need to move it out";
      tablet_meta.leader_blacklisted_tablet_servers.insert(ts_uuid);
    }
  }

  tablet_meta.is_over_replicated = placement_.num_replicas() < static_cast<int32_t>(replica_count);
  tablet_meta.is_under_replicated = placement_.num_replicas() > static_cast<int32_t>(replica_count);
  if (VLOG_IS_ON(3)) {
    if (tablet_meta.is_over_replicated) {
      VLOG(3) << "Tablet " << tablet->tablet_id() << " is over-replicated";
    } else if (tablet_meta.is_under_replicated) {
      VLOG(3) << "Tablet " << tablet->tablet_id() << " is under-replicated";
    }
  }

  // If no placement information, we will have already set the over and under replication flags.
  // For under-replication, we cannot use any placement_id, so we just leave the set empty and
  // use that as a marker that we are in this situation.
  //
  // For over-replication, we just add all the ts_uuids as candidates.
  if (placement_.placement_blocks().empty()) {
    VLOG(3) << "Tablet " << tablet->tablet_id() << " does not have custom placement";
    if (tablet_meta.is_over_replicated) {
      for (auto& replica_entry : *replica_map) {
        if (ShouldSkipReplica(replica_entry.second)) {
          continue;
        }
        VLOG(3) << "Adding " << replica_entry.first << " to over-replicated servers list";
        tablet_meta.over_replicated_tablet_servers.insert(replica_entry.first);
      }
    }
  } else {
    // If we do have placement information, figure out how the load is distributed based on
    // placement blocks, for this tablet.
    std::unordered_map<
        CloudInfoPB, vector<std::pair<TabletServerId, const TabletReplica*>>, cloud_hash,
        cloud_equal_to>
        placement_to_replicas;
    std::unordered_map<CloudInfoPB, int, cloud_hash, cloud_equal_to> placement_to_min_replicas;
    // Preset the min_replicas, so we know if we're missing replicas somewhere as well.
    for (const auto& pb : placement_.placement_blocks()) {
      // Default empty vector.
      placement_to_replicas[pb.cloud_info()];
      placement_to_min_replicas[pb.cloud_info()] = pb.min_num_replicas();
    }
    // Now actually fill the structures with matching TSs.
    for (const auto& [ts_uuid, replica] : *replica_map) {
      if (ShouldSkipReplica(replica)) {
        continue;
      }

      auto ci = GetValidPlacement(ts_uuid);
      if (ci.has_value()) {
        placement_to_replicas[*ci].emplace_back(ts_uuid, &replica);
      } else {
        // If placement does not match, we likely changed the config or the schema and this
        // tablet should no longer live on this tablet server.
        VLOG(3) << "Replica " << ts_uuid << " is in wrong placement";
        tablet_meta.wrong_placement_tablet_servers.insert(ts_uuid);
      }
    }

    for (const auto& [cloud_info, replicas] : placement_to_replicas) {
      tablet_meta.placement_replica_counts[cloud_info] = replicas.size();
    }

    if (VLOG_IS_ON(3)) {
      std::stringstream out;
      out << "Dumping placement to replica map for tablet " << tablet_id;
      for (const auto& [cloud_info, replicas] : placement_to_replicas) {
        out << cloud_info.ShortDebugString() << ": {";
        for (const auto& [_, replica] : replicas) {
          out << "  " << replica->ToString();
        }
        out << "}";
      }
      out << "Dumping placement to min replica map for tablet " << tablet_id;
      for (const auto& p_to_minr : placement_to_min_replicas) {
        out << p_to_minr.first.ShortDebugString() << ": " << p_to_minr.second;
      }
      VLOG(3) << out.str();
    }

    // Loop over the data and populate missing replica and maximum-violation information.
    for (const auto& [cloud_info, replicas] : placement_to_replicas) {
      const size_t min_num_replicas = placement_to_min_replicas[cloud_info];
      if (min_num_replicas > replicas.size()) {
        VLOG(3) << "Placement " << cloud_info.ShortDebugString() << " is under-replicated by"
                << " " << min_num_replicas - replicas.size() << " count";
        // Placements that are under-replicated should be handled ASAP.
        tablet_meta.under_replicated_placements.insert(cloud_info);
      } else if (const size_t max_num_replicas = PlacementBlockMaxReplicas(cloud_info);
                 replicas.size() > max_num_replicas) {
        VLOG(3) << "Placement " << cloud_info.ShortDebugString() << " exceeds its maximum by "
                << replicas.size() - max_num_replicas << " replicas";
        tablet_meta.over_max_placements.insert(cloud_info);
      }
    }

    // If this tablet is over-replicated, choose the removal candidates. If any placement exceeds
    // its maximum, only its replicas are candidates, so the remove fixes the maximum violation.
    // Otherwise, consider all the placements that have more than the minimum number of replicas
    // (as that means there is at least one of them we can remove, and still respect the minimum).
    if (tablet_meta.is_over_replicated) {
      for (const auto& [cloud_info, replicas] : placement_to_replicas) {
        const bool is_candidate = tablet_meta.has_over_max_placements()
            ? tablet_meta.over_max_placements.contains(cloud_info)
            : replicas.size() > implicit_cast<size_t>(placement_to_min_replicas[cloud_info]);
        if (!is_candidate) {
          continue;
        }
        VLOG(3) << "Placement " << cloud_info.ShortDebugString()
                << " is a removal candidate for over-replicated tablet";
        for (const auto& [ts_uuid, _] : replicas) {
          tablet_meta.over_replicated_tablet_servers.insert(ts_uuid);
        }
      }
    }
  }
  tablet->GetLeaderStepDownFailureTimes(
      current_time_ - MonoDelta::FromMilliseconds(FLAGS_min_leader_stepdown_retry_interval_ms),
      &tablet_meta.leader_stepdown_failures);

  // Prepare placement related sets for tablets that have placement info.
  if (tablet_meta.is_missing_replicas()) {
    tablets_missing_replicas_.insert(tablet_id);
  }
  if (tablet_meta.is_over_replicated) {
    tablets_over_replicated_.insert(tablet_id);
  }
  // A maximum violation is only repaired by an add-before-remove move if nothing else owns the
  // tablet: missing replicas are added first (ProcessUnderReplicatedTablets), and an
  // over-replicated tablet has its removal steered to the offending block instead.
  if (tablet_meta.has_over_max_placements() && !tablet_meta.is_over_replicated &&
      !tablet_meta.is_missing_replicas()) {
    tablets_over_max_placements_.insert(tablet_id);
  }
  if (tablet_meta.has_wrong_placements()) {
    tablets_wrong_placement_.insert(tablet_id);
  }
  if (tablet_meta.has_badly_placed_leader()) {
    tablets_with_badly_placed_leaders_.insert(tablet_id);
  }

  return Status::OK();
}

void PerTableLoadState::UpdateTabletServer(std::shared_ptr<TSDescriptor> ts_desc) {
  VLOG(3) << "Processing tablet server " << ts_desc->ToString();
  const auto& ts_uuid = ts_desc->permanent_uuid();
  // Set and get, so we can use this for both tablet servers we've added data to, as well as
  // tablet servers that happen to not be serving any tablets, so were not in the map yet.
  auto& ts_meta = per_ts_meta_[ts_uuid];
  ts_meta.descriptor = ts_desc;

  // Also insert into per_ts_global_meta_ if we have yet to.
  auto [global_meta_it, inserted] =
      global_state_->per_ts_global_meta_.emplace(ts_uuid, CBTabletServerGlobalMetadata());
  if (inserted) {
    for (const auto& [_, path_metrics] : ts_desc->path_metrics()) {
      global_meta_it->second.disk_used_bytes += path_metrics.used_space;
      global_meta_it->second.disk_capacity_bytes += path_metrics.total_space;
    }
  }

  // Set as blacklisted if it matches.
  bool is_blacklisted = (global_state_->blacklisted_servers_.count(ts_uuid) != 0);
  bool is_leader_blacklisted = (global_state_->leader_blacklisted_servers_.count(ts_uuid) != 0);

  // // If the TS is perceived as DEAD then ignore it.
  if (check_ts_liveness_ && !ts_desc->IsLiveAndHasReported()) {
    VLOG(3) << "TS " << ts_uuid << " is DEAD";
    return;
  }

  bool ts_in_live_placement = IsTsInLivePlacement(ts_desc);
  switch (options_->type) {
    case ReplicaType::kLive: {
      if (!ts_in_live_placement) {
        VLOG(3) << "TS " << ts_uuid << " is in read-only placement but this is a live "
                << "run.";
        return;
      }
      break;
    }
    case ReplicaType::kReadOnly: {
      if (ts_in_live_placement) {
        VLOG(3) << "TS " << ts_uuid << " is in live placement but this is a read only "
                << "run.";
        return;
      }

      string placement_uuid = ts_desc->placement_uuid();
      if (placement_uuid == "") {
        LOG(WARNING) << "Read only ts " << ts_uuid << " has empty placement uuid";
      } else if (placement_uuid != options_->placement_uuid) {
        VLOG(3) << "TS " << ts_uuid << " does not match this read-only run's placement "
                << "uuid of " << options_->placement_uuid;
        return;
      }
      break;
    }
  }
  sorted_load_.push_back(ts_uuid);
  if (options_->type == ReplicaType::kReadOnly) {
    return;
  }

  // Add this tablet server for leader load-balancing only if it is part of the live cluster, is
  // not blacklisted and it has heartbeated recently enough to be considered responsive for leader
  // balancing. Also, don't add it if isn't live or hasn't reported all its tablets.
  if (options_->type == ReplicaType::kLive &&
      !is_blacklisted &&
      ts_desc->TimeSinceHeartbeat().ToMilliseconds() <
          FLAGS_leader_balance_unresponsive_timeout_ms) {
    size_t priority = 0;
    if (is_leader_blacklisted) {
      // Consider as non affinitized
      priority = affinitized_zones_.size();
    } else {
      priority = CatalogManagerUtil::GetLeaderAffinityPriority(*ts_desc, affinitized_zones_);
    }

    if (sorted_leader_load_.size() <= priority) {
      sorted_leader_load_.resize(priority + 1);
    }

    sorted_leader_load_[priority].push_back(ts_desc->permanent_uuid());
  }
}

Result<bool> PerTableLoadState::CanAddTabletToTabletServer(
    const TabletId& tablet_id, const TabletServerId& to_ts, const TabletServerId& from_ts) {
  return VERIFY_RESULT(CanHostTabletOnTabletServer(tablet_id, to_ts, from_ts)) &&
         HasInboundRemoteBootstrapCapacity(tablet_id, to_ts);
}

bool PerTableLoadState::HasInboundRemoteBootstrapCapacity(
    const TabletId& tablet_id, const TabletServerId& to_ts) {
  const auto& ts_global_meta = global_state_->per_ts_global_meta_.at(to_ts);
  if (ts_global_meta.starting_tablets_count >= options_->kMaxInboundRemoteBootstrapsPerTs) {
    VLOG(4) << "TS " << to_ts << " already has " << ts_global_meta.starting_tablets_count
            << " starting tablets. Not allowing it to host another tablet.";
    return false;
  }

  // If this tablet server already has enough starting tablets to satisfy the desired parallelism
  // and enough pending data to keep it busy until the next cluster balancer run, do not add more
  // starting tablets.
  const auto& tablet_meta = per_tablet_meta_.at(tablet_id);
  if (ts_global_meta.starting_tablets_count >= options_->kMinInboundRemoteBootstrapsPerTs &&
      tablet_meta.GetSizeOrDefault() + ts_global_meta.starting_tablets_size >
          options_->kMaxInboundBytesPerTs) {
    VLOG(4) << Format("TS $0 already has $1 bytes of inbound data scheduled. Not allowing it to "
                      "host tablet $2 with size $3 bytes. Max inbound bytes per ts: $4",
                      to_ts, ts_global_meta.starting_tablets_size, tablet_id,
                      tablet_meta.GetSizeOrDefault(), options_->kMaxInboundBytesPerTs);
    return false;
  }
  return true;
}

Result<bool> PerTableLoadState::CanHostTabletOnTabletServer(
    const TabletId& tablet_id, const TabletServerId& to_ts, const TabletServerId& from_ts) {
  return VERIFY_RESULT(CheckHostTabletOnTabletServer(tablet_id, to_ts, from_ts)) ==
         HostCheck::kYes;
}

Result<HostCheck> PerTableLoadState::CheckHostTabletOnTabletServer(
    const TabletId& tablet_id, const TabletServerId& to_ts, const TabletServerId& from_ts) {
  const auto& ts_meta = per_ts_meta_[to_ts];

  // If this server is deemed DEAD then don't add it.
  if (check_ts_liveness_ && !ts_meta.descriptor->IsLiveAndHasReported()) {
    VLOG(4) << "TS " << to_ts << " is DEAD so cannot add tablet " << tablet_id;
    return HostCheck::kNo;
  }

  // A pending remove or delete of the tablet's replica on to_ts, or an add of the tablet already
  // made this run, clears on its own, so the caller may wait for it rather than pick a worse
  // destination.
  bool later = false;

  // If this tablet has already been added to a new tablet server, don't add it again.
  if (tablets_added_.count(tablet_id)) {
    VLOG(4) << "Tablet " << tablet_id << " has already been added once skipping another ADD";
    later = true;
  }

  // We do not add load to blacklisted servers.
  if (global_state_->blacklisted_servers_.count(to_ts)) {
    VLOG(4) << "TS " << to_ts << " is blacklisted, so cannot add tablet " << tablet_id;
    return HostCheck::kNo;
  }

  // We cannot add a tablet to a tablet server if it is already serving it.
  if (ts_meta.running_tablets.count(tablet_id) || ts_meta.starting_tablets.count(tablet_id)) {
    VLOG(4) << "TS " << to_ts << " already has one replica either starting or running of tablet "
            << tablet_id;
    return HostCheck::kNo;
  }

  if (per_tablet_meta_.at(tablet_id).removal_pending_tablet_servers.count(to_ts)) {
    VLOG(4) << "TS " << to_ts << " has a pending remove of tablet " << tablet_id
            << ", so cannot add a replica back to it yet";
    later = true;
  }

  // If we ask to use placement information, check against it.
  const auto to_placement = GetValidPlacement(to_ts);
  if (placement_.placement_blocks_size() > 0 && !to_placement.has_value()) {
    YB_LOG_EVERY_N_SECS_OR_VLOG(INFO, 30, 4) << "tablet server " << to_ts << " has placement info "
        << "incompatible with tablet " << tablet_id << ". Not allowing it to host this tablet.";
    return HostCheck::kNo;
  }

  // A placement that names a storage tier only gets load on servers with a disk on it, while
  // another server that could take the replica has one (IsStorageTierEnforced, per block). Two
  // exemptions keep repair and drains unblocked: a server whose tiers are unknown (registered
  // none: an older binary, --enable_tiered_storage off, or not re-registered yet) is accepted,
  // and so is any server when no eligible one in its block has the tier. Create-time placement
  // stays strict in CatalogManager::GetTsDescsFromPlacementInfo.
  if (IsStorageTierEnforced(to_placement)) {
    const auto tiers = ts_meta.descriptor->GetStorageTiers();
    if (!tiers.empty() && !tiers.contains(placement_.storage_tier())) {
      VLOG(4) << "TS " << to_ts << " has no " << placement_.storage_tier()
              << " disk, so cannot add tablet " << tablet_id;
      return HostCheck::kNo;
    }
  }

  if (to_placement) {
    const auto& tablet_meta = per_tablet_meta_.at(tablet_id);
    auto projected_count =
        FindWithDefault(tablet_meta.placement_replica_counts, *to_placement, 0uz);
    // The source is only removed once the add makes the tablet over-replicated, which an
    // under-replicated tablet never reaches.
    if (!from_ts.empty() && !tablet_meta.is_under_replicated) {
      const auto from_placement = GetValidPlacement(from_ts);
      if (from_placement && cloud_equal_to()(*from_placement, *to_placement)) {
        DCHECK_GT(projected_count, 0);
        --projected_count;
      }
    }
    if (projected_count >= PlacementBlockMaxReplicas(*to_placement)) {
      VLOG(4) << "Placement " << to_placement->ShortDebugString()
              << " is at its maximum for tablet " << tablet_id;
      return HostCheck::kNo;
    }
  }

  const auto& ts_global_meta = global_state_->per_ts_global_meta_.at(to_ts);
  const auto& tablet_meta = per_tablet_meta_.at(tablet_id);

  // Skip tservers that are (or would be) too full.
  if (!global_state_->HasFreeDiskSpaceFor(to_ts, tablet_meta.GetSizeOrDefault())) {
    YB_LOG_EVERY_N_SECS_OR_VLOG(INFO, 300, 4) << Format(
        "tablet server $0 has an estimated $1 of $2 bytes of disk in use. Not allowing it to host "
        "tablet $3 with size $4 bytes, which would leave less than $5% of its capacity free.",
        to_ts, global_state_->GetEstimatedDiskUsedBytes(to_ts), ts_global_meta.disk_capacity_bytes,
        tablet_id, tablet_meta.GetSizeOrDefault(), FLAGS_load_balancer_min_free_disk_space_pct);
    return HostCheck::kNo;
  }

  // If this server has a pending tablet delete for this tablet, don't use it yet.
  auto ts_it = global_state_->pending_deletes_.find(to_ts);
  if (ts_it != global_state_->pending_deletes_.end() && ts_it->second.contains(tablet_id)) {
    YB_LOG_EVERY_N_SECS(INFO, 20) << "tablet server " << to_ts
                                  << " has a pending delete for tablet " << tablet_id
                                  << ". Not allowing it to take another replica.";
    later = true;
  }
  return later ? HostCheck::kLater : HostCheck::kYes;
}

void PerTableLoadState::CachePlacementBlockMaxReplicas() {
  placement_block_max_replicas_.clear();
  for (const auto& pb : placement_.placement_blocks()) {
    placement_block_max_replicas_[pb.cloud_info()] =
        GetEffectiveMaxNumReplicas(pb, placement_.num_replicas());
  }
}

size_t PerTableLoadState::PlacementBlockMaxReplicas(const CloudInfoPB& cloud_info) const {
  // No matching block (e.g. no placement policy, where GetValidPlacement returns the tserver's
  // own cloud info): only the replication factor bounds the placement.
  return FindWithDefault(
      placement_block_max_replicas_, cloud_info, implicit_cast<size_t>(placement_.num_replicas()));
}

bool PerTableLoadState::IsStorageTierEnforced(const std::optional<CloudInfoPB>& to_block) {
  const auto& tier = placement_.storage_tier();
  if (!FLAGS_enable_tiered_storage || tier.empty()) {
    return false;
  }
  const bool by_block = !placement_.placement_blocks().empty();
  if (by_block) {
    if (!to_block) {
      return false;  // Outside every block: CanAddTabletToTabletServer refuses it anyway.
    }
    auto it = storage_tier_enforced_by_block_.find(*to_block);
    if (it != storage_tier_enforced_by_block_.end()) {
      return it->second;
    }
  } else if (storage_tier_enforced_.has_value()) {
    return *storage_tier_enforced_;
  }
  bool enforced = false;
  for (const auto& [ts_uuid, ts_meta] : per_ts_meta_) {
    if (!ts_meta.descriptor || global_state_->blacklisted_servers_.count(ts_uuid) ||
        !IsTsInRunPlacement(ts_meta.descriptor) ||
        (by_block && !ts_meta.descriptor->MatchesCloudInfo(*to_block)) ||
        !ts_meta.descriptor->HasStorageTier(tier)) {
      continue;
    }
    enforced = true;
    break;
  }
  if (by_block) {
    storage_tier_enforced_by_block_[*to_block] = enforced;
  } else {
    storage_tier_enforced_ = enforced;
  }
  return enforced;
}

std::optional<CloudInfoPB> PerTableLoadState::GetValidPlacement(const TabletServerId& ts_uuid) {
  if (!placement_.placement_blocks().empty()) {
    for (const auto& pb : placement_.placement_blocks()) {
      if (per_ts_meta_[ts_uuid].descriptor->MatchesCloudInfo(pb.cloud_info())) {
        VLOG(4) << "Found matching placement for ts " << ts_uuid
                << ", placement: " << pb.cloud_info().ShortDebugString();
        return pb.cloud_info();
      }
    }
    VLOG(4) << "Found no matching placement for ts " << ts_uuid;
    return std::nullopt;
  }
  // Return the cloudInfoPB of TS if no placement policy is specified
  VLOG(4) << "No placement policy is specified so returning default cloud info of ts"
          << " uuid: " << ts_uuid << ", info: "
          << per_ts_meta_[ts_uuid].descriptor->GetCloudInfo().ShortDebugString();
  return per_ts_meta_[ts_uuid].descriptor->GetCloudInfo();
}

namespace {

YB_STRONGLY_TYPED_BOOL(WithinBound);
YB_STRONGLY_TYPED_BOOL(HasCapacity);

// The per-table load of the tservers in each placement block that can take a replica moved off a
// blacklisted or wrongly placed tserver: not blacklisted and, when liveness is checked, alive.
// Load counts in-flight adds, so placement is balanced when a move is scheduled, not when its
// remote bootstrap finishes.
class DrainLoadBound {
 public:
  explicit DrainLoadBound(PerTableLoadState& state) : state_(state) {}

  // Whether adding a replica keeps ts_uuid within kMaxDrainLoadAboveAverage of the average load of
  // its placement block.
  WithinBound IsWithinBound(const TabletServerId& ts_uuid) {
    const auto block = state_.GetValidPlacement(ts_uuid);
    if (!block) {
      return WithinBound::kTrue;
    }
    const auto& [sum, count] = BlockLoad(*block);
    if (count == 0) {
      return WithinBound::kTrue;
    }
    // load + 1 <= sum / count + delta, kept in integers.
    return WithinBound(
        count * (state_.GetLoad(ts_uuid) + 1) <=
        sum + count * state_.options_->kMaxDrainLoadAboveAverage);
  }

 private:
  const std::pair<uint64_t, uint64_t>& BlockLoad(const CloudInfoPB& block) {
    auto it = block_loads_.find(block);
    if (it != block_loads_.end()) {
      return it->second;
    }
    uint64_t sum = 0;
    uint64_t count = 0;
    for (const auto& ts_uuid : state_.sorted_load_) {
      if (state_.global_state_->blacklisted_servers_.contains(ts_uuid)) {
        continue;
      }
      const auto& descriptor = state_.per_ts_meta_.at(ts_uuid).descriptor;
      if (state_.check_ts_liveness_ && !descriptor->IsLiveAndHasReported()) {
        continue;
      }
      const auto ts_block = state_.GetValidPlacement(ts_uuid);
      if (!ts_block || !cloud_equal_to()(*ts_block, block)) {
        continue;
      }
      sum += state_.GetLoad(ts_uuid);
      ++count;
    }
    return block_loads_.emplace(block, std::make_pair(sum, count)).first->second;
  }

  PerTableLoadState& state_;
  std::unordered_map<CloudInfoPB, std::pair<uint64_t, uint64_t>, cloud_hash, cloud_equal_to>
      block_loads_;
};

// Collects the tservers that can host a moved replica, offered in order of preference (ascending
// per-table load), and picks its destination. A tserver past the DrainLoadBound is used only when
// no tserver within it can host the replica, now or once a pending remove or delete clears:
// waiting would not bring the table closer to balance.
class DrainDestination {
 public:
  void Offer(const TabletServerId& ts_uuid, WithinBound within_bound, HasCapacity has_capacity) {
    can_host_ = true;
    if (within_bound) {
      any_within_bound_ = true;
      if (has_capacity && within_bound_.empty()) {
        within_bound_ = ts_uuid;
      }
    } else if (has_capacity && over_bound_.empty()) {
      over_bound_ = ts_uuid;
    }
  }

  // A tserver that can host the replica once a pending remove or delete of it clears.
  void OfferLater(WithinBound within_bound) {
    can_host_ = true;
    if (within_bound) {
      any_within_bound_ = true;
    }
  }

  // Empty if the replica has no destination this run.
  const TabletServerId& Get() const { return any_within_bound_ ? within_bound_ : over_bound_; }

  // Whether any offered tserver can host the replica, now or in a later run.
  bool CanHost() const { return can_host_; }

 private:
  TabletServerId within_bound_;
  TabletServerId over_bound_;
  bool any_within_bound_ = false;
  bool can_host_ = false;
};

} // namespace

Result<WrongPlacementMove> PerTableLoadState::CanSelectWrongPlacementReplicaToMove(
    const TabletId& tablet_id, TabletServerId* out_from_ts, TabletServerId* out_to_ts) {
  // We consider both invalid placements (potentially due to config or schema changes) and
  // blacklisted servers as wrong placement.
  const auto& tablet_meta = per_tablet_meta_[tablet_id];
  DrainLoadBound bound(*this);
  const auto offer = [&](DrainDestination& destination, const TabletServerId& to_uuid,
                         const TabletServerId& from_uuid) -> Status {
    switch (VERIFY_RESULT(CheckHostTabletOnTabletServer(tablet_id, to_uuid, from_uuid))) {
      case HostCheck::kNo:
        break;
      case HostCheck::kLater:
        destination.OfferLater(bound.IsWithinBound(to_uuid));
        break;
      case HostCheck::kYes:
        destination.Offer(
            to_uuid, bound.IsWithinBound(to_uuid),
            HasCapacity(HasInboundRemoteBootstrapCapacity(tablet_id, to_uuid)));
        break;
    }
    return Status::OK();
  };
  bool waiting = false;
  // Prioritize taking away load from blacklisted servers, then from wrong placements.
  // Use these to do a fallback move, if placement id is the only thing that does not match.
  TabletServerId fallback_to_uuid;
  TabletServerId fallback_from_uuid;
  for (const auto& from_uuid : tablet_meta.blacklisted_tablet_servers) {
    bool invalid_placement = tablet_meta.wrong_placement_tablet_servers.count(from_uuid);
    VLOG(3) << "Attempting to move replica of tablet " << tablet_id << " because TS "
            << from_uuid << " is blacklisted";
    // TODO(bogdan): this could be made smarter if we kept track of per-placement numbers and
    // allowed to remove one from one placement, as long as it is still above the minimum.
    //
    // If this is a blacklisted server, we should aim to still respect placement and for now,
    // just try to move the load to the same placement. However, if the from_uuid was
    // previously invalidly placed, then we should ignore its placement.
    //
    // If we have placement information, we want to only pick the tablet if it's moving
    // to the same placement, so we guarantee we're keeping the same type of distribution.
    // Since we allow prefixes as well, we can still respect the placement of this tablet
    // even if their placement ids aren't the same. An e.g.
    // placement info of tablet: C.R1.*
    // placement info of from_ts: C.R1.Z1
    // placement info of to_ts: C.R2.Z2
    // Note that we've assumed that for every TS there is a unique placement block
    // to which it can be mapped (see the validation rules in yb_admin-client).
    // If there is no unique placement block then it is simply the C.R.Z of the TS itself.
    const auto ci_from_ts = GetValidPlacement(from_uuid);
    const auto in_same_placement = [&](const TabletServerId& to_uuid) {
      const auto ci_to_ts = GetValidPlacement(to_uuid);
      return invalid_placement ||
             (ci_to_ts.has_value() && ci_from_ts.has_value() &&
              TSDescriptor::generate_placement_id(*ci_from_ts) ==
                  TSDescriptor::generate_placement_id(*ci_to_ts));
    };
    DrainDestination same_placement;
    DrainDestination other_placement;
    for (const auto& to_uuid : sorted_load_) {
      // ENG-500 : Placement does not match, but we can still use this combo as a fallback.
      RETURN_NOT_OK(offer(
          in_same_placement(to_uuid) ? same_placement : other_placement, to_uuid, from_uuid));
    }
    if (const auto& to_uuid = same_placement.Get(); !to_uuid.empty()) {
      VLOG(3) << "Found destination " << to_uuid << " where replica of tablet " << tablet_id
              << " from blacklisted tserver " << from_uuid << " can be added";
      *out_from_ts = from_uuid;
      *out_to_ts = to_uuid;
      return WrongPlacementMove::kSelected;
    }
    // Fall back to another placement only when none of the source's placement can host the
    // replica, now or once a pending remove or delete clears. A replica that waits for a slot in
    // its own placement must not leave it, since that can break the placement's minimum and cost
    // more moves to repair.
    if (const auto& to_uuid = other_placement.Get();
        !to_uuid.empty() && !same_placement.CanHost()) {
      VLOG(3) << "Destination tserver " << to_uuid << " is a fallback";
      fallback_to_uuid = to_uuid;
      fallback_from_uuid = from_uuid;
    } else if (same_placement.CanHost() || other_placement.CanHost()) {
      waiting = true;
      VLOG(3) << Format(
          "Replica of tablet $0 on blacklisted tablet server $1 waits for a destination with room "
          "for another remote bootstrap within the drain load bound, or for a pending remove or "
          "delete of the tablet to clear", tablet_id, from_uuid);
    } else if (fallback_to_uuid.empty()) {
      const auto from_placement = GetValidPlacement(from_uuid);
      const bool blocked_by_max = tablet_meta.is_under_replicated && from_placement &&
          FindWithDefault(tablet_meta.placement_replica_counts, *from_placement, 0uz) >=
              PlacementBlockMaxReplicas(*from_placement);
      YB_LOG_EVERY_N_SECS(INFO, 10) << Format(
          "Cannot move tablet $0 from blacklisted tablet server $1: no eligible destination tablet "
          "servers$2", tablet_id, from_uuid,
          blocked_by_max
              ? Format(". Placement $0 is at its max_num_replicas and the tablet is "
                       "under-replicated; add tservers where its missing replicas can go",
                       from_placement->ShortDebugString())
              : std::string());
    }
  }

  if (!fallback_to_uuid.empty()) {
    *out_from_ts = fallback_from_uuid;
    *out_to_ts = fallback_to_uuid;
    return WrongPlacementMove::kSelected;
  }

  // TODO(bogdan): sort and pick the highest load as source.
  //
  // If we didn't have or find any blacklisted server to move load from, move to the wrong
  // placement tablet servers. We can pick any of them as the source for now.
  if (!tablet_meta.wrong_placement_tablet_servers.empty()) {
    if (VLOG_IS_ON(3)) {
      std::ostringstream out;
      out << "Tablet " << tablet_id << " has replicas in tservers whose placements do not match"
          << "tablet placement. Attempting to find tservers in the correct placements.";
      out << " Incorrect placement tservers: [";
      for (auto& wrong_placement_ts : tablet_meta.wrong_placement_tablet_servers) {
        out << wrong_placement_ts << ", ";
      }
      out << "]";
      VLOG(3) << out.str();
    }
    const auto& from_uuid = *tablet_meta.wrong_placement_tablet_servers.begin();
    DrainDestination destination;
    for (const auto& to_uuid : sorted_load_) {
      RETURN_NOT_OK(offer(destination, to_uuid, from_uuid));
    }
    if (const auto& to_uuid = destination.Get(); !to_uuid.empty()) {
      *out_from_ts = from_uuid;
      *out_to_ts = to_uuid;
      VLOG(3) << "Found " << to_uuid << " for tablet " << tablet_id << " source " << *out_from_ts;
      return WrongPlacementMove::kSelected;
    }
    waiting = waiting || destination.CanHost();
  }

  return waiting ? WrongPlacementMove::kWaiting : WrongPlacementMove::kNoDestination;
}

Result<TabletServerId> PerTableLoadState::BlacklistedReplicaToRemove(const TabletId& tablet_id) {
  const auto& tablet_meta = per_tablet_meta_.at(tablet_id);
  for (const auto& ts_uuid : tablet_meta.blacklisted_tablet_servers) {
    if (tablet_meta.wrong_placement_tablet_servers.contains(ts_uuid) ||
        tablet_meta.over_replicated_tablet_servers.contains(ts_uuid)) {
      return ts_uuid;
    }
  }
  // The drain's fallback never pushes a block over its maximum, so with a block over its maximum
  // the surplus is not a blacklisted replica's replacement: let the generic remove take it there.
  if (!tablet_meta.over_max_placements.empty()) {
    return TabletServerId();
  }
  // A replica whose block has no other tserver that can host the tablet, now or later, is taken to
  // have been replaced in another block: that is when CanSelectWrongPlacementReplicaToMove falls
  // back to one, within its maximum. Removing it is the only way to drain it, even though its block
  // drops below its minimum; keeping it would make the fallback add again on every run. This is
  // judged from the current state, as the add path judged it, so it can be wrong if a tserver of
  // the block became unavailable (the replica is removed anyway) or available again (the other
  // block's replica is removed and the drain moves it once more) between the add and the remove.
  for (const auto& ts_uuid : tablet_meta.blacklisted_tablet_servers) {
    const auto block = GetValidPlacement(ts_uuid);
    bool replaceable_in_block = false;
    for (const auto& to_uuid : sorted_load_) {
      const auto to_block = GetValidPlacement(to_uuid);
      if (!block || !to_block || !cloud_equal_to()(*block, *to_block)) {
        continue;
      }
      if (VERIFY_RESULT(CheckHostTabletOnTabletServer(tablet_id, to_uuid, ts_uuid)) !=
          HostCheck::kNo) {
        replaceable_in_block = true;
        break;
      }
    }
    if (!replaceable_in_block) {
      return ts_uuid;
    }
  }
  return TabletServerId();
}

Status PerTableLoadState::AddReplica(const TabletId& tablet_id, const TabletServerId& to_ts) {
  SCHECK_FORMAT(initialized_, IllegalState,
      "PerTableLoadState not initialized before calling $0 for tablet $1", __func__, tablet_id);

  RETURN_NOT_OK(AddStartingTablet(tablet_id, to_ts));
  tablets_added_.insert(tablet_id);
  SortLoad();
  return Status::OK();
}

Status PerTableLoadState::RemoveReplica(const TabletId& tablet_id, const TabletServerId& from_ts) {
  SCHECK_FORMAT(initialized_, IllegalState,
      "PerTableLoadState not initialized before calling $0 for tablet $1", __func__, tablet_id);

  RETURN_NOT_OK(RemoveRunningTablet(tablet_id, from_ts));
  if (per_ts_meta_[from_ts].starting_tablets.count(tablet_id)) {
    LOG(DFATAL) << "Invalid request: remove starting tablet " << tablet_id
                << " from ts " << from_ts;
  }
  per_tablet_meta_[tablet_id].removal_pending_tablet_servers.insert(from_ts);
  if (per_tablet_meta_[tablet_id].leader_uuid == from_ts) {
    RETURN_NOT_OK(MoveLeader(tablet_id, from_ts));
  }
  // Create a copy of tablet_id because tablet_id could be a const reference from
  // tablets_wrong_placement_ (if the requests comes from HandleRemoveIfWrongPlacement) or a const
  // reference from tablets_over_replicated_ (if the request comes from HandleRemoveReplicas).
  TabletId tablet_id_key(tablet_id);
  // It's possible that the tablet is over-replicated multiple times, but we won't remove multiple
  // replicas in one run anyways because we only iterate over the over-replicated tablets once.
  tablets_over_replicated_.erase(tablet_id_key);
  per_tablet_meta_[tablet_id].is_over_replicated = false;
  tablets_wrong_placement_.erase(tablet_id_key);
  SortLoad();
  return Status::OK();
}

void PerTableLoadState::SortLoad() {
  sort(sorted_load_.begin(), sorted_load_.end(), LoadComparator(this, std::nullopt));

  if (global_state_->drive_aware_) {
    SortDriveLoad();
  }
}

void PerTableLoadState::SortDriveLoad() {
  // Sort drives on each ts by the tablets count.
  for (const auto& ts : sorted_load_) {
    auto& ts_meta = per_ts_meta_[ts];
    vector<std::pair<string, uint64>> drive_loads;
    bool empty_path_found = false;
    for (const auto& [path, running_tablets] : ts_meta.path_to_tablets) {
      if (path.empty()) {
        // TS reported tablet without path (rolling restart case).
        empty_path_found = true;
        continue;
      }
      int num_starting_tablets = FindWithDefault(ts_meta.path_to_starting_tablets_count, path, 0);
      drive_loads.emplace_back(path, running_tablets.size() + num_starting_tablets);
    }

    // Sort by decreasing load.
    sort(drive_loads.begin(), drive_loads.end(),
        [](const std::pair<string, uint64>& l, const std::pair<string, uint64>& r) {
           return l.second > r.second;
        });

    // Clear because we call SortDriveLoad multiple times in an LB run.
    ts_meta.sorted_path_load_by_tablets_count.clear();
    for (auto& drive_load : drive_loads) {
      ts_meta.sorted_path_load_by_tablets_count.push_back(drive_load.first);
    }

    if (empty_path_found) {
      // Empty path was found at path_to_tablets, so add the empty path to the
      // end so that it has the lowest priority.
      ts_meta.sorted_path_load_by_tablets_count.push_back(std::string());
    }
  }
}

Status PerTableLoadState::MoveLeader(const TabletId& tablet_id,
                                     const TabletServerId& from_ts,
                                     const TabletServerId& to_ts,
                                     const TabletServerId& to_ts_path) {
  SCHECK_FORMAT(initialized_, IllegalState,
      "PerTableLoadState not initialized before calling $0 for tablet $1", __func__, tablet_id);

  SCHECK_NE(&per_tablet_meta_[tablet_id].leader_uuid, &from_ts, InvalidArgument,
      "from_ts should not be a reference to the leader_uuid in per_tablet_meta_");
  if (per_tablet_meta_[tablet_id].leader_uuid != from_ts) {
    return STATUS_FORMAT(IllegalState, "Tablet $0 has leader $1, but $2 expected.",
                          tablet_id, per_tablet_meta_[tablet_id].leader_uuid, from_ts);
  }
  per_tablet_meta_[tablet_id].leader_uuid = to_ts;
  RETURN_NOT_OK(RemoveLeaderTablet(tablet_id, from_ts));
  if (!to_ts.empty()) {
    RETURN_NOT_OK(AddLeaderTablet(tablet_id, to_ts, to_ts_path));
  }
  SortLeaderLoad();
  return Status::OK();
}

void PerTableLoadState::SortLeaderLoad() {
  for (auto& leader_set : sorted_leader_load_) {
    sort(leader_set.begin(), leader_set.end(), LeaderLoadComparator(this, global_state_));
  }

  if (global_state_->drive_aware_) {
    SortDriveLeaderLoad();
  }
}

void PerTableLoadState::SortDriveLeaderLoad() {
  // Sort drives on each ts by the tablet leaders count.
  for (const auto& leader_set : sorted_leader_load_) {
    for (const auto& ts : leader_set) {
      auto& ts_meta = per_ts_meta_[ts];
      vector<std::pair<string, uint64>> drive_leader_loads;
      bool empty_path_found = false;

      // Add drives with leaders.
      for (const auto& [path, leaders] : ts_meta.path_to_leaders) {
        if (path.empty()) {
          empty_path_found = true;
          continue;
        }
        drive_leader_loads.emplace_back(path, leaders.size());
      }

      // Add drives without leaders, but with tablets.
      for (const auto& [path, tablets] : ts_meta.path_to_tablets) {
        if (path.empty()) {
          continue;
        }
        if (!ts_meta.path_to_leaders.contains(path)) {
          drive_leader_loads.emplace_back(path, 0);
        }
      }

      // Sort drives by ascending leader load.
      sort(drive_leader_loads.begin(), drive_leader_loads.end(),
          [](const std::pair<string, uint64>& l, const std::pair<string, uint64>& r) {
            return l.second < r.second;
          });

      // Clear because we call SortDriveLeaderLoad multiple times in an LB run.
      ts_meta.sorted_path_load_by_leader_count.clear();

      bool add_empty_path = empty_path_found || ts_meta.path_to_leaders.empty();
      if (add_empty_path) {
        // Empty path was found at path_to_leaders or no leaders on TS, so add the empty path.
        ts_meta.sorted_path_load_by_leader_count.push_back(std::string());
      }

      for (auto& drive_leader_load : drive_leader_loads) {
        ts_meta.sorted_path_load_by_leader_count.push_back(drive_leader_load.first);
      }
    }
  }
}

int PerTableLoadState::AdjustLeaderBalanceThreshold(int zone_set_size) {
  int adjusted_leader_balance_threshold = leader_balance_threshold_;
  if (adjusted_leader_balance_threshold != 0) {
    int min_threshold = zone_set_size <= 0
                            ? 0
                            : static_cast<int>(std::ceil(
                                  static_cast<double>(per_tablet_meta_.size()) / zone_set_size));
    if (adjusted_leader_balance_threshold < min_threshold) {
      LOG(WARNING) << Format(
          "leader_balance_threshold flag is set to $0 but is too low for the current "
          "configuration. Adjusting it to $1.",
          adjusted_leader_balance_threshold, min_threshold);
      adjusted_leader_balance_threshold = min_threshold;
    }
  }
  return adjusted_leader_balance_threshold;
}

void PerTableLoadState::MarkAsSplitParent(const TabletId& tablet_id) {
  auto& tablet_meta = per_tablet_meta_[tablet_id];
  if (tablet_meta.is_split_parent) {
    return;
  }
  tablet_meta.is_split_parent = true;
  ++num_split_parents_;
  for (auto& [ts_uuid, ts_meta] : per_ts_meta_) {
    if (!ts_meta.running_tablets.contains(tablet_id) &&
        !ts_meta.starting_tablets.contains(tablet_id)) {
      continue;
    }
    if (ts_meta.split_parent_tablets.insert(tablet_id).second) {
      ++global_state_->per_ts_global_meta_[ts_uuid].split_parents_count;
    }
  }
}

Status PerTableLoadState::AddRunningTablet(const TabletId& tablet_id,
                                           const TabletServerId& ts_uuid,
                                           const std::string& path) {
  SCHECK(per_ts_meta_.find(ts_uuid) != per_ts_meta_.end(), IllegalState,
         Format(uninitialized_ts_meta_format_msg_, ts_uuid, table_id_));

  // Check not initialized since we don't add to the over-replicated set here.
  SCHECK_FORMAT(!initialized_, IllegalState,
      "$0 called after PerTableLoadState initialized for tablet $1", __func__, tablet_id);

  // Set::Insert returns a pair where the second value is whether or not an item was inserted.
  auto& meta_ts = per_ts_meta_.at(ts_uuid);
  auto ret = meta_ts.running_tablets.insert(tablet_id);
  if (ret.second) {
    VLOG(3) << "Adding running tablet " << tablet_id << " to " << ts_uuid;
    ++global_state_->per_ts_global_meta_[ts_uuid].running_tablets_count;
    ++total_running_;
    ++per_tablet_meta_[tablet_id].running;
  }
  meta_ts.path_to_tablets[path].insert(tablet_id);
  return Status::OK();
}

Status PerTableLoadState::RemoveRunningTablet(
    const TabletId& tablet_id, const TabletServerId& ts_uuid) {
  SCHECK(per_ts_meta_.find(ts_uuid) != per_ts_meta_.end(), IllegalState,
         Format(uninitialized_ts_meta_format_msg_, ts_uuid, table_id_));

  SCHECK_FORMAT(initialized_, IllegalState,
      "PerTableLoadState not initialized before calling $0 for tablet $1", __func__, tablet_id);

  auto& meta_ts = per_ts_meta_.at(ts_uuid);
  auto num_erased = meta_ts.running_tablets.erase(tablet_id);
  if (num_erased == 0) {
    return STATUS_FORMAT(
      IllegalState,
      "Could not find running tablet to remove: ts_uuid: $0, tablet_id: $1",
      ts_uuid, tablet_id);
  }
  VLOG(3) << "Removing running tablet " << tablet_id << " from " << ts_uuid;
  global_state_->per_ts_global_meta_[ts_uuid].running_tablets_count -= num_erased;
  total_running_ -= num_erased;
  per_tablet_meta_[tablet_id].running -= num_erased;
  if (meta_ts.split_parent_tablets.erase(tablet_id) > 0) {
    --global_state_->per_ts_global_meta_[ts_uuid].split_parents_count;
  }
  bool found = false;
  for (auto &path : meta_ts.path_to_tablets) {
    if (path.second.erase(tablet_id) == 0) {
      found = true;
      break;
    }
  }
  VLOG_IF(3, !found) << "Updated replica wasn't found, tablet id: " << tablet_id;
  return Status::OK();
}

Status PerTableLoadState::AddStartingTablet(
    const TabletId& tablet_id, const TabletServerId& ts_uuid) {
  SCHECK(per_ts_meta_.find(ts_uuid) != per_ts_meta_.end(), IllegalState,
         Format(uninitialized_ts_meta_format_msg_, ts_uuid, table_id_));
  auto ret = per_ts_meta_.at(ts_uuid).starting_tablets.insert(tablet_id);
  if (ret.second) {
    ++global_state_->per_ts_global_meta_[ts_uuid].starting_tablets_count;
    global_state_->per_ts_global_meta_[ts_uuid].starting_tablets_size +=
        per_tablet_meta_[tablet_id].GetSizeOrDefault();
    ++total_starting_;
    ++global_state_->total_starting_tablets_;
    ++per_tablet_meta_[tablet_id].starting;
    if (per_tablet_meta_[tablet_id].is_split_parent &&
        per_ts_meta_.at(ts_uuid).split_parent_tablets.insert(tablet_id).second) {
      ++global_state_->per_ts_global_meta_[ts_uuid].split_parents_count;
    }
    // If we are initializing, tablets_missing_replicas_ is not initialized yet, but
    // state_->UpdateTablet will add the tablet to the over-replicated map if required.
    // If we have already initialized and the tablet wasn't over replicated before the
    // add, it's over replicated now.
    if (initialized_ && tablets_missing_replicas_.count(tablet_id) == 0) {
      per_tablet_meta_[tablet_id].is_over_replicated = true;
      tablets_over_replicated_.insert(tablet_id);
    }
    VLOG(3) << "Increased total_starting to "
            << total_starting_ << " for tablet " << tablet_id << " and table " << table_id_;
  }
  return Status::OK();
}

Status PerTableLoadState::AddLeaderTablet(
    const TabletId& tablet_id, const TabletServerId& ts_uuid, const std::string& ts_path) {
  SCHECK(per_ts_meta_.find(ts_uuid) != per_ts_meta_.end(), IllegalState,
         Format(uninitialized_ts_meta_format_msg_, ts_uuid, table_id_));

  auto& meta_ts = per_ts_meta_.at(ts_uuid);
  auto ret = meta_ts.leaders.insert(tablet_id);
  if (ret.second) {
    VLOG(3) << "Added leader tablet " << tablet_id << " to " << ts_uuid;
    ++global_state_->per_ts_global_meta_[ts_uuid].leaders_count;
  }
  meta_ts.path_to_leaders[ts_path].insert(tablet_id);
  return Status::OK();
}

Status PerTableLoadState::RemoveLeaderTablet(
    const TabletId& tablet_id, const TabletServerId& ts_uuid) {
  SCHECK(per_ts_meta_.find(ts_uuid) != per_ts_meta_.end(), IllegalState,
         Format(uninitialized_ts_meta_format_msg_, ts_uuid, table_id_));

  SCHECK_FORMAT(initialized_, IllegalState,
      "PerTableLoadState not initialized before calling $0 for tablet $1", __func__, tablet_id);

  VLOG(3) << "Removing leader tablet " << tablet_id << " from " << ts_uuid;
  auto num_erased = per_ts_meta_.at(ts_uuid).leaders.erase(tablet_id);
  global_state_->per_ts_global_meta_[ts_uuid].leaders_count -= num_erased;
  return Status::OK();
}

Status PerTableLoadState::AddDisabledByTSTablet(
    const TabletId& tablet_id, const TabletServerId& ts_uuid) {
  SCHECK(per_ts_meta_.find(ts_uuid) != per_ts_meta_.end(), IllegalState,
          Format(uninitialized_ts_meta_format_msg_, ts_uuid, table_id_));
  per_ts_meta_.at(ts_uuid).disabled_by_ts_tablets.insert(tablet_id);
  return Status::OK();
}

using TServerAndLoad = std::pair<TabletServerId, size_t>;
using TServerAndLoadVector = std::vector<TServerAndLoad>;

// Distributes n replicas across the tservers (in place), with extra replicas on the more loaded
// tservers.
void DistributeReplicas(
    const TsTableLoadMap& current_loads, TServerAndLoadVector& optimal_load_distribution,
    size_t start_idx, size_t end_idx, size_t num_replicas) {
  // Sort tservers by decreasing current load.
  std::sort(optimal_load_distribution.begin() + start_idx,
      optimal_load_distribution.begin() + end_idx, [&current_loads](const auto& a, const auto& b) {
      return FindWithDefault(current_loads, a.first, 0) >
             FindWithDefault(current_loads, b.first, 0);
  });

  // Distribute the replicas across the tservers, with extra replicas on the already more loaded
  // tservers (at the beginning).
  size_t num_tservers = end_idx - start_idx;
  if (num_tservers == 0) {
    return;
  }
  auto replicas_per_tserver = num_replicas / num_tservers;
  auto extra = num_replicas % num_tservers;
  for (size_t i = 0; i < num_tservers; ++i) {
    optimal_load_distribution[start_idx + i].second = replicas_per_tserver + (i < extra ? 1 : 0);
  }
}

Result<TsTableLoadMap> CalculateOptimalLoadDistribution(
    const TSDescriptorVector& valid_tservers, const PlacementInfoPB& placement_info,
    const std::unordered_map<TabletServerId, size_t>& current_loads, size_t num_tablets) {
  if (static_cast<int32_t>(valid_tservers.size()) < placement_info.num_replicas()) {
    return STATUS_FORMAT(InvalidArgument,
        "Not enough tservers to host the required number of replicas (have $0, need $1)",
        valid_tservers.size(), placement_info.num_replicas());
  }

  // Find the (unique) placement block that each tserver belongs to.
  TServerAndLoadVector optimal_load_distribution;
  size_t slack = placement_info.num_replicas() * num_tablets;
  for (auto& block : placement_info.placement_blocks()) {
    auto block_replicas = block.min_num_replicas() * num_tablets;
    slack -= block_replicas;
    auto start_idx = optimal_load_distribution.size();
    for (const auto& ts : valid_tservers) {
      if (ts->MatchesCloudInfo(block.cloud_info())) {
        optimal_load_distribution.emplace_back(ts->permanent_uuid(), 0);
      }
    }
    auto end_idx = optimal_load_distribution.size();
    if (end_idx - start_idx < static_cast<size_t>(block.min_num_replicas())) {
      // If we don't have enough tservers to host the minimum number of replicas in the placement
      // block, the algorithm below would return a distribution with more replicas on a tserver than
      // there are distinct tablets (which implies a duplicate replica on that tserver).
      return STATUS_FORMAT(InvalidArgument,
          "Not enough tservers to host the minimum number of replicas in placement block '$0' "
          "(have $1, need $2)",
          block.ShortDebugString(), end_idx - start_idx, block.min_num_replicas());
    }
    DistributeReplicas(
        current_loads, optimal_load_distribution, start_idx, end_idx, block_replicas);
  }

  // If there is slack, spread it across the least loaded tservers.
  if (slack > 0) {
    // Sort tservers by increasing load.
    std::sort(optimal_load_distribution.begin(), optimal_load_distribution.end(),
        [](const auto& a, const auto& b) { return a.second < b.second; });

    // For some geometric intuition, picture the sorted tablet load of the tservers as a bar graph:
    //          *
    //    *  *  *
    // *  *  *  *
    // T0 T1 T2 T3
    //
    // The slack we want to add is like water: it should be added to the least loaded tservers.
    // The slack will always be distributed on a prefix of the sorted list because the tablet loads
    // are sorted. Computationally, we want to iterate from left to right and increase the load of
    // all tservers seen so far until we have either:
    //  1. Added all the slack OR
    //  2. Increased the load of all tservers seen so far to the load of the current tserver.
    //
    // The above computation is equivalent to the following calculation:
    //  i * load = the area of the rectangle from the tserver 0 to tserver i-1. It is the total load
    //             those tservers could be assigned without exceeding the load on tserver i.
    //  prefix_load = the ACTUAL sum of the load of tservers 0 to i-1.
    //
    // If i * load > prefix_load + slack, then we can put both the existing load of tservers 0 to
    // i-1 PLUS all the slack into this rectangle.
    // In the above chart, if 2 <= slack <= 4 then the algorithm halts at i == 3 because we can add
    // the slack to T0, T1, and T2 without their load exceeding T3's load of 3.
    // However if slack is 5 or greater than we cannot fit these 5 additional tablet replicas into
    // this rectangle, which means we cannot evenly distribute slack across T0, T1, and T2 without
    // their load exceeding that of T3's. So the loop iterates past i == 3.
    size_t prefix_load = 0, i = 0;
    for (; i < optimal_load_distribution.size(); ++i) {
      auto& [_, load] = optimal_load_distribution[i];
      if (i * load >= prefix_load + slack) {
        // If the tservers in the prefix [0,i-1] can take all the slack without exceeding the load
        // on the tserver i, we can stop.
        break;
      }
      prefix_load += load;
    }
    // The load of each tserver in the prefix after distributing slack is at least the load on
    // tserver i-1. Otherwise, we would have stopped earlier. So the minimum loads are still
    // respected.
    DistributeReplicas(current_loads, optimal_load_distribution, 0, i, prefix_load + slack);
  }

  TsTableLoadMap result;
  for (auto& [ts_uuid, load] : optimal_load_distribution) {
    result[ts_uuid] = load;
  }
  return result;
}

size_t CalculateTableLoadDifference(
    const TsTableLoadMap& current_loads, const TsTableLoadMap& goal_loads) {
  size_t adds = 0;
  for (auto& [ts_uuid, goal_load] : goal_loads) {
    auto current_load = FindWithDefault(current_loads, ts_uuid, 0);
    if (goal_load > current_load) {
      adds += goal_load - current_load;
    }
  }
  return adds;
}

} // namespace master
} // namespace yb
