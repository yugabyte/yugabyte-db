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

#include "yb/master/catalog_manager_util.h"

#include <algorithm>
#include <numeric>

#include "yb/common/common_net.h"
#include "yb/common/schema_pbutil.h"
#include "yb/common/wire_protocol.h"

#include "yb/dockv/partition.h"

#include "yb/gutil/strings/numbers.h"

#include "yb/master/catalog_entity_info.h"
#include "yb/master/catalog_manager_if.h"
#include "yb/master/master_cluster.pb.h"
#include "yb/master/master_ddl.pb.h"
#include "yb/master/master_util.h"
#include "yb/master/ysql_tablespace_manager.h"

#include "yb/tserver/tserver_service.pb.h"
#include "yb/tserver/tserver_service.proxy.h"

#include "yb/util/flags.h"
#include "yb/util/format.h"
#include "yb/util/math_util.h"
#include "yb/util/status_format.h"
#include "yb/util/string_util.h"
#include "yb/util/trace.h"

using std::string;
using std::vector;

DEFINE_UNKNOWN_double(balancer_load_max_standard_deviation, 2.0,
    "The standard deviation among the tserver load, above which that distribution "
    "is considered not balanced.");
TAG_FLAG(balancer_load_max_standard_deviation, advanced);

DECLARE_bool(transaction_tables_use_preferred_zones);

DECLARE_int32(replication_factor);

namespace yb {
namespace master {


Status CatalogManagerUtil::IsLoadBalanced(const master::TSDescriptorVector& ts_descs) {
  ZoneToDescMap zone_to_ts;
  RETURN_NOT_OK(GetPerZoneTSDesc(ts_descs, &zone_to_ts));

  for (const auto& zone : zone_to_ts) {
    if (zone.second.size() <= 1) {
      continue;
    }

    // Map from placement uuid to tserver load vector.
    std::map<string, vector<double>> load;
    for (const auto &ts_desc : zone.second) {
      (load[ts_desc->placement_uuid()]).push_back(ts_desc->num_live_replicas());
    }

    for (const auto& entry : load) {
      double std_dev = yb::standard_deviation(entry.second);
      LOG(INFO) << "Load standard deviation is " << std_dev << " for "
                << entry.second.size() << " tservers in placement " << zone.first
                << " for placement uuid " << entry.first;

      if (std_dev >= FLAGS_balancer_load_max_standard_deviation) {
        return STATUS(IllegalState, Format("Load not balanced: deviation=$0 in $1 for "
                                           "placement uuid $2.",
                                           SimpleDtoa(std_dev), zone.first, entry.first));
      }
    }
  }
  return Status::OK();
}

Result<ReplicationInfoPB> CatalogManagerUtil::GetTableReplicationInfo(
    const scoped_refptr<const TableInfo>& table,
    const std::shared_ptr<const YsqlTablespaceManager>
        tablespace_manager,
    const ReplicationInfoPB& cluster_replication_info) {
  {
    auto table_lock = table->LockForRead();
    // Check that the replication info is present and is valid (could be set to invalid null value
    // due to restore issue, see #15698).
    auto replication_info = table_lock->pb.replication_info();
    if (IsReplicationInfoSet(replication_info)) {
      VLOG(3) << "Returning table replication info obtained from SysTablesEntryPB: "
              << replication_info.ShortDebugString() << " for table " << table->id();
      return replication_info;
    }
  }

  // For non-system tables, return table-level replication info if available.
  if (!table->is_system() && tablespace_manager) {
    auto repl_info_opt = VERIFY_RESULT(tablespace_manager->GetTableReplicationInfo(table));
    if (repl_info_opt) {
      VLOG(3) << "Returning table replication info obtained from pg_tablespace: "
              << repl_info_opt->ShortDebugString() << " for table " << table->id();
      return *repl_info_opt;
    }
  }

  VLOG(3) << "Returning table replication info obtained from cluster config: "
          << cluster_replication_info.ShortDebugString() << " for table " << table->id();
  return cluster_replication_info;
}

Status CatalogManagerUtil::AreLeadersOnPreferredOnly(
    const TSDescriptorVector& ts_descs,
    const ReplicationInfoPB& cluster_replication_info,
    const std::shared_ptr<const YsqlTablespaceManager>
        tablespace_manager,
    const vector<scoped_refptr<TableInfo>>& tables) {
  const auto find_tservers_accepting_load =
      [](std::unordered_set<std::string>& accepting_leader_load,
         const TSDescriptorVector& ts_descs,
         const ReplicationInfoPB& replication_info) {
        for (const auto& ts_desc : ts_descs) {
          if (ts_desc->IsAcceptingLeaderLoad(replication_info)) {
            accepting_leader_load.insert(ts_desc->id());
          }
        }
      };

  for (const auto& table : tables) {
    auto table_lock = table->LockForRead();

    if (table_lock->table_type() == TRANSACTION_STATUS_TABLE_TYPE &&
        !FLAGS_transaction_tables_use_preferred_zones) {
      continue;
    }

    const auto replication_info =
        VERIFY_RESULT(GetTableReplicationInfo(table, tablespace_manager, cluster_replication_info));

    std::unordered_set<std::string> accepting_leader_load;

    find_tservers_accepting_load(accepting_leader_load,
        ts_descs,
        replication_info);

    for (const auto& tablet : VERIFY_RESULT(table->GetTablets())) {
      auto tablet_lock = tablet->LockForRead();
      const auto replication_locations = tablet->GetReplicaLocations();
      for (const auto& replica : *replication_locations) {
        if (replica.second.role != PeerRole::LEADER) {
          continue;
        }

        if (!accepting_leader_load.contains(replica.first)) {
          return STATUS(
              IllegalState,
              Format("Tserver $0 not expected to have leader of tablet $1",
                  replica.first, tablet->id()));
        }
      }
    }
  }

  return Status::OK();
}

Status CatalogManagerUtil::GetPerZoneTSDesc(const TSDescriptorVector& ts_descs,
                                            ZoneToDescMap* zone_to_ts) {
  if (zone_to_ts == nullptr) {
    return STATUS(InvalidArgument, "Need a non-null zone to tsdesc map that will be filled in.");
  }
  zone_to_ts->clear();
  for (const auto& ts_desc : ts_descs) {
    string placement_id = ts_desc->placement_id();
    auto iter = zone_to_ts->find(placement_id);
    if (iter == zone_to_ts->end()) {
      (*zone_to_ts)[placement_id] = {ts_desc};
    } else {
      iter->second.push_back(ts_desc);
    }
  }
  return Status::OK();
}

Result<std::string> CatalogManagerUtil::GetPlacementUuidFromRaftPeer(
    const ReplicationInfoPB& replication_info, const consensus::RaftPeerPB& peer) {
  switch (peer.member_type()) {
    case consensus::PeerMemberType::PRE_VOTER:
    case consensus::PeerMemberType::VOTER: {
      // This peer is a live replica.
      return replication_info.live_replicas().placement_uuid();
    }
    case consensus::PeerMemberType::PRE_OBSERVER:
    case consensus::PeerMemberType::OBSERVER: {
      // This peer is a read replica.
      std::vector<std::string> placement_uuid_matches;
      for (const auto& placement_info : replication_info.read_replicas()) {
        if (PlacementInfoContainsCloudInfo(placement_info, peer.cloud_info())) {
          placement_uuid_matches.push_back(placement_info.placement_uuid());
        }
      }

      if (placement_uuid_matches.size() != 1) {
        return STATUS(IllegalState, Format("Expect 1 placement match for peer $0, found $1: $2",
                                           peer.ShortDebugString(), placement_uuid_matches.size(),
                                           VectorToString(placement_uuid_matches)));
      }

      return placement_uuid_matches.front();
    }
    case consensus::PeerMemberType::UNKNOWN_MEMBER_TYPE: {
      return STATUS(IllegalState, Format("Member type unknown for peer $0",
                                         peer.ShortDebugString()));
    }
    default:
      return STATUS(IllegalState, "Unhandled raft state for peer $0", peer.ShortDebugString());
  }
}

const PlacementInfoPB* CatalogManagerUtil::FindReadReplicaPlacement(
    const ReplicationInfoPB& replication_info, const std::string& placement_uuid) {
  if (replication_info.read_replicas().empty()) {
    return nullptr;
  }
  for (const auto& placement : replication_info.read_replicas()) {
    if (placement.placement_uuid() == placement_uuid) {
      return &placement;
    }
  }
  LOG(WARNING) << "Could not find read only cluster with placement uuid: " << placement_uuid
               << "; using the first read replica placement until the next tablespace refresh";
  return &replication_info.read_replicas(0);
}

Status CatalogManagerUtil::CheckIfCanDeleteSingleTablet(
    const TabletInfoPtr& tablet) {
  static const auto stringify_partition_key = [](const Slice& key) {
    return key.empty() ? "{empty}" : key.ToDebugString();
  };
  const auto& tablet_id = tablet->tablet_id();

  const auto tablet_lock = tablet->LockForRead();
  const auto tablet_pb = tablet_lock.data().pb;
  if (tablet_pb.state() == SysTabletsEntryPB::DELETED) {
    return STATUS_FORMAT(NotFound, "Tablet $0 has been already deleted", tablet_id);
  }
  const auto partition = tablet_pb.partition();

  VLOG(3) << "Tablet " << tablet_id << " " << AsString(partition);
  TabletInfos tablets_in_range = VERIFY_RESULT(tablet->table()->GetTabletsInRange(
      partition.partition_key_start(), partition.partition_key_end()));

  std::string partition_key = partition.partition_key_start();
  for (const auto& inner_tablet : tablets_in_range) {
    if (inner_tablet->tablet_id() == tablet_id) {
      continue;
    }
    PartitionPB inner_partition;
    SysTabletsEntryPB::State inner_tablet_state;
    {
      const auto inner_tablet_lock = inner_tablet->LockForRead();
      const auto& pb = inner_tablet_lock.data().pb;
      inner_partition = pb.partition();
      inner_tablet_state = pb.state();
    }
    VLOG(3) << "Inner tablet " << inner_tablet->tablet_id()
            << " partition: " << AsString(inner_partition)
            << " state: " << SysTabletsEntryPB_State_Name(inner_tablet_state);
    if (inner_tablet_state != SysTabletsEntryPB::RUNNING) {
      continue;
    }
    if (partition_key != inner_partition.partition_key_start()) {
      return STATUS_FORMAT(
          IllegalState,
          "Can't delete tablet $0 not covered by child tablets. Partition gap: $1 ... $2",
          tablet_id,
          stringify_partition_key(partition_key),
          stringify_partition_key(inner_partition.partition_key_start()));
    }
    partition_key = inner_partition.partition_key_end();
    if (!partition.partition_key_end().empty() && partition_key >= partition.partition_key_end()) {
      break;
    }
  }
  if (partition_key != partition.partition_key_end()) {
    return STATUS_FORMAT(
        IllegalState,
        "Can't delete tablet $0 not covered by child tablets. Partition gap: $1 ... $2",
        tablet_id,
        stringify_partition_key(partition_key),
        stringify_partition_key(partition.partition_key_end()));
  }
  return Status::OK();
}

CatalogManagerUtil::CloudInfoSimilarity CatalogManagerUtil::ComputeCloudInfoSimilarity(
    const CloudInfoPB& ci1, const CloudInfoPB& ci2) {
  if (ci1.has_placement_cloud() &&
      ci2.has_placement_cloud() &&
      ci1.placement_cloud() != ci2.placement_cloud()) {
      return NO_MATCH;
  }

  if (ci1.has_placement_region() &&
      ci2.has_placement_region() &&
      ci1.placement_region() != ci2.placement_region()) {
      return CLOUD_MATCH;
  }

  if (ci1.has_placement_zone() &&
      ci2.has_placement_zone() &&
      ci1.placement_zone() != ci2.placement_zone()) {
      return REGION_MATCH;
  }
  return ZONE_MATCH;
}

bool CatalogManagerUtil::IsCloudInfoPrefix(const CloudInfoPB& ci1, const CloudInfoPB& ci2) {
  return ComputeCloudInfoSimilarity(ci1, ci2) == ZONE_MATCH;
}

Status CatalogManagerUtil::IsPlacementInfoValid(const PlacementInfoPB& placement_info) {
  // Check for duplicates.
  std::unordered_set<string> cloud_info_string;

  for (int i = 0; i < placement_info.placement_blocks_size(); i++) {
    if (!placement_info.placement_blocks(i).has_cloud_info()) {
      continue;
    }

    const CloudInfoPB& ci = placement_info.placement_blocks(i).cloud_info();
    string ci_string = TSDescriptor::generate_placement_id(ci);

    if (!cloud_info_string.count(ci_string)) {
      cloud_info_string.insert(ci_string);
    } else {
      return STATUS(IllegalState,
                    Format("Placement information specified should not contain duplicates. "
                    "Given placement block: $0 is a duplicate", ci.ShortDebugString()));
    }
  }

  // Validate the placement blocks to be prefixes.
  for (int i = 0; i < placement_info.placement_blocks_size(); i++) {
    if (!placement_info.placement_blocks(i).has_cloud_info()) {
      continue;
    }

    const CloudInfoPB& pb = placement_info.placement_blocks(i).cloud_info();

    // Four cases for pb to be a prefix.
    bool contains_cloud = pb.has_placement_cloud();
    bool contains_region = pb.has_placement_region();
    bool contains_zone = pb.has_placement_zone();
    // *.*.*
    bool star_star_star = !contains_cloud && !contains_region && !contains_zone;
    // C.*.*
    bool c_star_star = contains_cloud && !contains_region && !contains_zone;
    // C.R.*
    bool c_r_star = contains_cloud && contains_region && !contains_zone;
    // C.R.Z
    bool c_r_z = contains_cloud && contains_region && contains_zone;

    if (!star_star_star && !c_star_star && !c_r_star && !c_r_z) {
      return STATUS(IllegalState,
                        Format("Placement information specified should be prefixes."
                        "Given placement block: $0 isn't a prefix", pb.ShortDebugString()));
    }
  }

  // No two prefixes should overlap.
  for (int i = 0; i < placement_info.placement_blocks_size(); i++) {
    for (int j = 0; j < placement_info.placement_blocks_size(); j++) {
      if (i == j) {
        continue;
      } else {
        if (!placement_info.placement_blocks(i).has_cloud_info() ||
            !placement_info.placement_blocks(j).has_cloud_info()) {
          continue;
        }

        const CloudInfoPB& pb1 = placement_info.placement_blocks(i).cloud_info();
        const CloudInfoPB& pb2 = placement_info.placement_blocks(j).cloud_info();
        // pb1 shouldn't be prefix of pb2.
        if (CatalogManagerUtil::IsCloudInfoPrefix(pb1, pb2)) {
          return STATUS(IllegalState,
                        Format("Placement information specified should not overlap. $0 and"
                        " $1 overlap. For instance, c1.r1.z1,c1.r1 is invalid while "
                        "c1.r1.z1,c1.r1.z2 is valid. Also note that c1.r1,c1.r1 is valid.",
                        pb1.ShortDebugString(), pb2.ShortDebugString()));
        }
      }
    }
  }

  int64_t total_min_replica_count = 0;
  for (const auto& placement_block : placement_info.placement_blocks()) {
    total_min_replica_count += placement_block.min_num_replicas();
  }
  if (total_min_replica_count > placement_info.num_replicas()) {
    return STATUS_FORMAT(IllegalState, "num_replicas ($0) should be greater than or equal to the "
        "total of replica counts specified in placement_info ($1).", placement_info.num_replicas(),
        total_min_replica_count);
  }

  RETURN_NOT_OK(ValidateMaxNumReplicasFields(placement_info));

  return Status::OK();
}

Status CatalogManagerUtil::ValidateMaxNumReplicasFields(const PlacementInfoPB& placement_info) {
  if (!PlacementInfoHasMaxNumReplicas(placement_info)) {
    return Status::OK();
  }

  // Enforcing per-block maximums requires unambiguously attributing every tserver to a single
  // placement block. Wildcard (partially-specified) blocks can overlap fully-qualified ones, so
  // when any block has an explicit maximum, every block in the placement must be fully qualified
  // and no block may be duplicated. Otherwise a tserver in a capped block could be attributed to
  // an overlapping wildcard block, bypassing the cap.
  int64_t total_max_replica_count = 0;
  std::unordered_set<std::string> placement_ids;
  for (const auto& placement_block : placement_info.placement_blocks()) {
    const auto& cloud_info = placement_block.cloud_info();
    if (IsWildcardCloudInfo(cloud_info)) {
      return STATUS_FORMAT(
          IllegalState,
          "max_num_replicas is not supported in combination with wildcard placement blocks: $0",
          placement_block.ShortDebugString());
    }
    if (!placement_ids.insert(TSDescriptor::generate_placement_id(cloud_info)).second) {
      return STATUS_FORMAT(
          IllegalState,
          "max_num_replicas is not supported in combination with duplicate placement blocks: $0",
          placement_block.ShortDebugString());
    }
    if (placement_block.has_max_num_replicas()) {
      if (placement_block.max_num_replicas() < 1) {
        return STATUS_FORMAT(
            IllegalState, "max_num_replicas ($0) must be greater than or equal to 1",
            placement_block.max_num_replicas());
      }
      if (placement_block.max_num_replicas() < placement_block.min_num_replicas()) {
        return STATUS_FORMAT(
            IllegalState,
            "max_num_replicas ($0) must be greater than or equal to min_num_replicas ($1)",
            placement_block.max_num_replicas(), placement_block.min_num_replicas());
      }
    }
    total_max_replica_count += placement_block.has_max_num_replicas()
        ? placement_block.max_num_replicas()
        : placement_info.num_replicas();
  }
  if (total_max_replica_count < placement_info.num_replicas()) {
    return STATUS_FORMAT(
        IllegalState,
        "num_replicas ($0) should be less than or equal to the total maximum replica count ($1).",
        placement_info.num_replicas(), total_max_replica_count);
  }

  return Status::OK();
}

Status ValidateAndAddPreferredZone(
    const PlacementInfoPB& placement_info, const CloudInfoPB& cloud_info,
    std::set<string>* visited_zones, CloudInfoListPB* zone_set) {
  auto cloud_info_str = TSDescriptor::generate_placement_id(cloud_info);

  if (visited_zones->find(cloud_info_str) != visited_zones->end()) {
    return STATUS_FORMAT(
        InvalidArgument, "Invalid argument for preferred zone $0, values should not repeat",
        cloud_info_str);
  }

  if (!CloudInfoMatchesPlacementInfo(cloud_info, placement_info)) {
    return STATUS_FORMAT(
        InvalidArgument, "Preferred zone '$0' not found in Placement info '$1'", cloud_info_str,
        placement_info);
  }

  if (zone_set) {
    *zone_set->add_zones() = cloud_info;
  }

  visited_zones->emplace(cloud_info_str);

  return Status::OK();
}

Status CatalogManagerUtil::SetPreferredZones(
    const SetPreferredZonesRequestPB* req, ReplicationInfoPB* replication_info) {
  replication_info->clear_affinitized_leaders();
  replication_info->clear_multi_affinitized_leaders();
  const auto& placement_info = replication_info->live_replicas();

  std::set<string> visited_zones;
  if (req->multi_preferred_zones_size()) {
    for (const auto& alternate_zones : req->multi_preferred_zones()) {
      if (!alternate_zones.zones_size()) {
        return STATUS(InvalidArgument, "Preferred zones list cannot be empty");
      }

      auto new_zone_set = replication_info->add_multi_affinitized_leaders();
      for (const auto& cloud_info : alternate_zones.zones()) {
        RETURN_NOT_OK(
            ValidateAndAddPreferredZone(placement_info, cloud_info, &visited_zones, new_zone_set));
      }
    }
  } else if (req->preferred_zones_size()) {
    // Handle old clients
    auto new_zone_set = replication_info->add_multi_affinitized_leaders();
    for (const auto& cloud_info : req->preferred_zones()) {
      RETURN_NOT_OK(
          ValidateAndAddPreferredZone(placement_info, cloud_info, &visited_zones, new_zone_set));
    }
  }

  return Status::OK();
}

void CatalogManagerUtil::GetAllAffinitizedZones(
    const ReplicationInfoPB& replication_info, vector<AffinitizedZonesSet>* affinitized_zones) {
  if (replication_info.multi_affinitized_leaders_size()) {
    // New persisted version
    for (auto& zone_set : replication_info.multi_affinitized_leaders()) {
      AffinitizedZonesSet new_zone_set;
      for (auto& ci : zone_set.zones()) {
        new_zone_set.insert(ci);
      }
      if (!new_zone_set.empty()) {
        affinitized_zones->push_back(new_zone_set);
      }
    }
  } else {
    // Old persisted version
    AffinitizedZonesSet new_zone_set;
    for (auto& ci : replication_info.affinitized_leaders()) {
      new_zone_set.insert(ci);
    }
    if (!new_zone_set.empty()) {
      affinitized_zones->push_back(new_zone_set);
    }
  }
}

Status CatalogManagerUtil::CheckValidLeaderAffinity(const ReplicationInfoPB& replication_info) {
  auto& placement_info = replication_info.live_replicas();
  if (!placement_info.placement_blocks().empty()) {
    vector<AffinitizedZonesSet> affinitized_zones;
    GetAllAffinitizedZones(replication_info, &affinitized_zones);

    std::set<string> visited_zones;
    for (const auto& zone_set : affinitized_zones) {
      for (const auto& cloud_info : zone_set) {
        RETURN_NOT_OK(
            ValidateAndAddPreferredZone(placement_info, cloud_info, &visited_zones, nullptr));
      }
    }
  }

  return Status::OK();
}

Result<bool> CatalogManagerUtil::GetIsTruncateTableDone(
    const TableInfoPtr& table, IsTruncateTableDoneResponsePB* resp) {
  LOG(INFO) << "Run IsTruncateTableDone for table id " << table->id();
  TRACE("Locking table");
  RETURN_NOT_OK(CheckIfTableDeletedOrNotVisibleToClient(table->LockForRead(),
                                                        DCHECK_NOTNULL(resp)));
  return !table->HasTasks(server::MonitoredTaskType::kTruncateTablet);
}

void CatalogManagerUtil::FillTableInfoPB(
    const TableId& table_id, const std::string& table_name, const TableType& table_type,
    const Schema& schema, uint32_t schema_version, const dockv::PartitionSchema& partition_schema,
    tablet::TableInfoPB* pb) {
  SchemaPB schema_pb;
  SchemaToPB(schema, &schema_pb);
  PartitionSchemaPB partition_schema_pb;
  partition_schema.ToPB(&partition_schema_pb);
  FillTableInfoPB(
      table_id, table_name, table_type, schema_pb, schema_version, partition_schema_pb, pb);
}

void CatalogManagerUtil::FillTableInfoPB(
    const TableId& table_id, const std::string& table_name, const TableType& table_type,
    const SchemaPB& schema, uint32_t schema_version, const PartitionSchemaPB& partition_schema,
    tablet::TableInfoPB* pb) {
  pb->set_table_id(table_id);
  pb->set_table_name(table_name);
  pb->set_table_type(table_type);
  pb->mutable_schema()->CopyFrom(schema);
  pb->set_schema_version(schema_version);
  pb->mutable_partition_schema()->CopyFrom(partition_schema);
}

size_t CatalogManagerUtil::GetReplicationFactor(const ReplicationInfoPB& replication_info) {
  if (replication_info.has_live_replicas()) {
    return GetNumReplicasOrGlobalReplicationFactor(replication_info.live_replicas());
  }
  return FLAGS_replication_factor;
}

Status CMPerTableLoadState::Init(
    const TSDescriptorVector& ts_descs,
    const std::unordered_map<TabletServerId, uint32_t>& table_load) {
  const size_t n = ts_descs.size();
  uuids_.reserve(n);
  table_load_.reserve(n);
  global_load_.reserve(n);
  for (const auto& ts : ts_descs) {
    const auto& uuid = ts->permanent_uuid();
    auto it = table_load.find(uuid);
    SCHECK(it != table_load.end(), IllegalState,
           Format("table_load does not contain $0", uuid));
    uuids_.push_back(uuid);
    table_load_.push_back(it->second);
    global_load_.push_back(VERIFY_RESULT(global_load_state_->GetGlobalReplicaLoad(uuid)));
  }
  sorted_.resize(n);
  std::iota(sorted_.begin(), sorted_.end(), 0);
  std::sort(sorted_.begin(), sorted_.end(),
            [this](size_t a, size_t b) { return LessLoaded(a, b); });
  pos_.resize(n);
  for (size_t p = 0; p < n; ++p) {
    pos_[sorted_[p]] = p;
  }
  return Status::OK();
}

bool CMPerTableLoadState::LessLoaded(size_t a, size_t b) const {
  if (table_load_[a] != table_load_[b]) {
    return table_load_[a] < table_load_[b];
  }
  if (global_load_[a] != global_load_[b]) {
    return global_load_[a] < global_load_[b];
  }
  return uuids_[a] < uuids_[b];
}

void CMPerTableLoadState::AddReplica(size_t idx) {
  DCHECK_LT(idx, uuids_.size());
  ++table_load_[idx];
  ++global_load_[idx];
  ++global_load_state_->per_ts_replica_load_[uuids_[idx]];
  // The key only grew, so the entry can only move towards the loaded end.
  size_t p = pos_[idx];
  while (p + 1 < sorted_.size() && LessLoaded(sorted_[p + 1], idx)) {
    sorted_[p] = sorted_[p + 1];
    pos_[sorted_[p]] = p;
    ++p;
  }
  sorted_[p] = idx;
  pos_[idx] = p;
}

int32_t GetNumReplicasOrGlobalReplicationFactor(const PlacementInfoPB& placement_info) {
  return placement_info.num_replicas() > 0 ? placement_info.num_replicas()
                                           : FLAGS_replication_factor;
}

const BlacklistPB& GetBlacklist(const SysClusterConfigEntryPB& pb, bool blacklist_leader) {
  return blacklist_leader ? pb.leader_blacklist() : pb.server_blacklist();
}

Status ExecutePgsqlStatements(
    const std::string& database_name, const std::vector<std::string>& statements,
    CatalogManagerIf& catalog_manager, CoarseTimePoint deadline, StdStatusCallback callback,
    std::string_view yb_internal_conn_kind) {
  SCHECK(!database_name.empty(), InvalidArgument, "Database name is empty");
  if (statements.empty()) {
    return Status::OK();
  }

  auto closest_tserver = VERIFY_RESULT(catalog_manager.GetClosestLiveTserver());
  std::shared_ptr<tserver::TabletServerServiceProxy> proxy;
  RETURN_NOT_OK(closest_tserver->GetProxy(&proxy));

  tserver::AdminExecutePgsqlRequestPB req;
  req.set_database_name(database_name);
  for (const auto& statement : statements) {
    req.add_pgsql_statements(statement);
  }
  if (!yb_internal_conn_kind.empty()) {
    req.set_yb_internal_conn_kind(std::string(yb_internal_conn_kind));
  }

  auto resp = std::make_shared<tserver::AdminExecutePgsqlResponsePB>();
  auto controller = std::make_shared<rpc::RpcController>();
  controller->set_deadline(deadline);

  proxy->AdminExecutePgsqlAsync(
      req, resp.get(), controller.get(), [controller, resp, cb = std::move(callback)]() {
        Status status = controller->status();
        if (status.ok() && resp->has_error()) {
          // Underlying error code could be NetworkError from libpq. Convert it to IllegalState.
          status = STATUS_FORMAT(
              IllegalState, "Error executing pgsql statements: $0",
              resp->error().status().message());
        }
        cb(status);
      });

  return Status::OK();
}

bool UseRelfilenodeForTableMatch(const SnapshotInfoPB& snapshot_pb) {
  return snapshot_pb.format_version() == kUseRelfilenodeFormatVersion;
}

Status CatalogManagerUtil::FillTableLoadState(
    const scoped_refptr<TableInfo>& table_info,
    std::unordered_map<TabletServerId, uint32_t>* per_ts_replica_load) {
  auto tablets = VERIFY_RESULT(table_info->GetTabletsIncludeInactive());

  for (const auto& tablet : tablets) {
    // Ignore if tablet is not running.
    {
      auto tablet_lock = tablet->LockForRead();
      if (!tablet_lock->is_running()) {
        continue;
      }
    }
    auto replica_locs = tablet->GetReplicaLocations();

    for (const auto& loc : *replica_locs) {
      // Ignore replica if not present in the tserver list passed.
      auto it = per_ts_replica_load->find(loc.first);
      if (it == per_ts_replica_load->end()) {
        continue;
      }
      // Account for this load.
      ++it->second;
    }
  }
  return Status::OK();
}

bool ScrubBackfillJobSecrets(SysTablesEntryPB* table) {
  bool scrubbed = false;
  for (auto& job : *table->mutable_backfill_jobs()) {
    if (job.has_verification_fingerprint_key()) {
      job.clear_verification_fingerprint_key();
      scrubbed = true;
    }
  }
  return scrubbed;
}

SysTablesEntryPB ScrubbedForOutput(const SysTablesEntryPB& table) {
  SysTablesEntryPB copy = table;
  ScrubBackfillJobSecrets(&copy);
  return copy;
}

Status ValidateVectorIndexBackend(const TableId& table_id, const SysTablesEntryPB& table) {
  if (!table.has_index_info() || !table.index_info().has_vector_idx_options() ||
      table.index_info().vector_idx_options().idx_type() != PgVectorIndexType::HNSW) {
    return Status::OK();
  }
  const auto backend = table.index_info().vector_idx_options().hnsw().backend();
  if (backend == HnswBackend::YB_HNSW_USEARCH || backend == HnswBackend::YB_HNSW_HNSWLIB) {
    return Status::OK();
  }
  return STATUS(
      NotSupported,
      Format("Vector index $0 ($1) uses backend $2, which is no longer supported",
             table.name(), table_id, HnswBackend_Name(backend)),
      MasterError(MasterErrorPB::SNAPSHOT_FAILED));
}

} // namespace master
} // namespace yb
