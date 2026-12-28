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

#include "yb/tserver/tserver_xcluster_context.h"

#include "yb/common/pg_types.h"
#include "yb/common/pgsql_error.h"
#include "yb/gutil/map-util.h"

#include "yb/master/master_heartbeat.pb.h"

#include "yb/tserver/pg_client.pb.h"
#include "yb/tserver/pg_create_table.h"
#include "yb/tserver/xcluster_safe_time_map.h"

#include "yb/util/flags.h"
#include "yb/util/logging.h"
#include "yb/util/pb_util.h"
#include "yb/util/result.h"
#include "yb/util/shared_lock.h"
#include "yb/util/status_format.h"
#include "yb/util/yb_pg_errcodes.h"

DECLARE_bool(enforce_xcluster_guarded_lease);

namespace yb::tserver {

Result<std::optional<HybridTime>> TserverXClusterContext::GetSafeTime(
    NamespaceIdView namespace_id) const {
  return safe_time_map_.GetSafeTime(namespace_id);
}

HybridTime TserverXClusterContext::GetCdcSafeTime(NamespaceIdView namespace_id) const {
  auto safe_time = cdc_safe_time_map_.GetSafeTime(namespace_id);
  return safe_time.ok() && *safe_time ? **safe_time : HybridTime::kInvalid;
}

Status TserverXClusterContext::CheckCdcTableSlotNotInvalidated(
    const std::string& stream_id) const {
  SharedLock lock(cdc_table_slots_mutex_);
  return CheckCdcTableSlotNotInvalidatedUnlocked(stream_id);
}

Status TserverXClusterContext::CheckCdcTableReadAllowed(const std::string& stream_id) const {
  SharedLock lock(cdc_table_slots_mutex_);
  RETURN_NOT_OK(CheckCdcTableSlotNotInvalidatedUnlocked(stream_id));
  if (!cdc_table_read_lease_expiration_ || MonoTime::Now() >= cdc_table_read_lease_expiration_) {
    return STATUS(
        ServiceUnavailable,
        "The CDC table cannot be read: this node has not heard from the master leader for too long "
        "to know whether the replication slot is still valid");
  }
  return Status::OK();
}

Status TserverXClusterContext::CheckCdcTableSlotNotInvalidatedUnlocked(
    const std::string& stream_id) const {
  if (const auto* reason = FindOrNull(cdc_table_invalidated_slots_, stream_id)) {
    return STATUS_FORMAT(IllegalState, "The replication slot has been invalidated: $0", *reason)
        .CloneAndAddErrorCode(
            PgsqlError(YBPgErrorCode::YB_PG_OBJECT_NOT_IN_PREREQUISITE_STATE));
  }
  return Status::OK();
}

void TserverXClusterContext::UpdateCdcTableSlotInvalidation(
    const master::CdcTableSlotInvalidationPB& invalidation, MonoTime read_lease_expiration) {
  std::unordered_map<std::string, std::string> invalidated_slots;
  for (const auto& slot : invalidation.invalidated_slots()) {
    invalidated_slots.emplace(slot.stream_id(), slot.reason());
  }
  // Together: a read that the new lease allows must see the slots that came with it.
  std::lock_guard lock(cdc_table_slots_mutex_);
  cdc_table_invalidated_slots_ = std::move(invalidated_slots);
  cdc_table_read_lease_expiration_ = read_lease_expiration;
}

XClusterNamespaceInfoPB_XClusterRole TserverXClusterContext::GetXClusterRole(
    NamespaceIdView namespace_id) const {
  SharedLock lock(mutex_);
  if (!HasXClusterGuardedInfoUnlocked()) {
    return XClusterNamespaceInfoPB_XClusterRole_UNAVAILABLE;
  }
  if (auto* xcluster_info_per_namespace = FindOrNull(xcluster_info_per_namespace_, namespace_id)) {
    return xcluster_info_per_namespace->role();
  } else {
    return XClusterNamespaceInfoPB_XClusterRole_NOT_AUTOMATIC_MODE;
  }
}

Result<uint32_t> TserverXClusterContext::GetOidCacheInvalidationsCount() const {
  SharedLock lock(mutex_);
  SCHECK(
      HasXClusterGuardedInfoUnlocked(), IllegalState,
      "The OID cache invalidation count is unavailable because this TServer does not hold a "
      "current xCluster-guarded information lease; retry later");
  return oid_cache_invalidations_count_;
}

void TserverXClusterContext::UpdateOidCacheInvalidationsCount(
    uint32_t oid_cache_invalidations_count) {
  std::lock_guard lock(mutex_);
  if (oid_cache_invalidations_count > oid_cache_invalidations_count_) {
    LOG(INFO) << "Received higher oid_cache_invalidations_count value ("
              << oid_cache_invalidations_count << " > " << oid_cache_invalidations_count_ << ")";
    oid_cache_invalidations_count_ = oid_cache_invalidations_count;
  }
}

Result<std::optional<HybridTime>> TserverXClusterContext::GetPersistenceBlockedThrough(
    uint32_t database_oid) const {
  SharedLock lock(mutex_);
  SCHECK(
      HasXClusterGuardedInfoUnlocked(), IllegalState,
      "The persistence block map is unavailable because this TServer does not hold a current "
      "xCluster-guarded information lease; retry later");
  const auto& blocked_through_ht = persistence_block_map_->blocked_through_ht();
  const auto it = blocked_through_ht.find(database_oid);
  if (it == blocked_through_ht.end()) {
    return std::nullopt;
  }
  return HybridTime::FromPB(it->second);
}

Result<std::shared_ptr<const PersistenceBlockMapPB>>
TserverXClusterContext::TEST_GetPersistenceBlockMap() const {
  SharedLock lock(mutex_);
  SCHECK(
      HasXClusterGuardedInfoUnlocked(), IllegalState,
      "The persistence block map is unavailable because this TServer does not hold a current "
      "xCluster-guarded information lease; retry later");
  return persistence_block_map_;
}

void TserverXClusterContext::UpdatePersistenceBlockMap(
    const PersistenceBlockMapPB& persistence_block_map) {
  auto new_map = std::make_shared<const PersistenceBlockMapPB>(persistence_block_map);
  std::lock_guard lock(mutex_);
  if (!pb_util::ArePBsEqual(*persistence_block_map_, *new_map, /*diff_str=*/nullptr)) {
    LOG(DETAIL) << "Received persistence block map " << new_map->ShortDebugString();
  }
  persistence_block_map_ = std::move(new_map);
}

bool TserverXClusterContext::HasXClusterGuardedInfoLease() const {
  SharedLock lock(mutex_);
  return HasXClusterGuardedInfoUnlocked();
}

bool TserverXClusterContext::HasUnexpiredXClusterGuardedInfoLease() const {
  SharedLock lock(mutex_);
  return HasUnexpiredLeaseUnlocked();
}

bool TserverXClusterContext::HasXClusterGuardedInfoUnlocked() const {
  if (FLAGS_enforce_xcluster_guarded_lease) {
    return HasUnexpiredLeaseUnlocked();
  }
  return have_received_a_heartbeat_;
}

bool TserverXClusterContext::HasUnexpiredLeaseUnlocked() const {
  return xcluster_guarded_lease_expiration_ &&
         MonoTime::Now() < xcluster_guarded_lease_expiration_;
}

bool TserverXClusterContext::IsReadOnlyMode(NamespaceIdView namespace_id) const {
  // Namespaces that are part of the safe time belong to an inbound transactional xCluster
  // replication.
  return safe_time_map_.HasNamespace(namespace_id);
}

bool TserverXClusterContext::IsTargetAndInAutomaticMode(const NamespaceId& namespace_id) const {
  SharedLock lock(mutex_);
  return target_namespaces_in_automatic_mode_.contains(namespace_id);
}

void TserverXClusterContext::UpdateSafeTimeMap(
    const XClusterNamespaceToSafeTimePBMap& safe_time_map) {
  safe_time_map_.Update(safe_time_map);
}

void TserverXClusterContext::UpdateCdcSafeTimeMap(
    const XClusterNamespaceToSafeTimePBMap& safe_time_map) {
  std::lock_guard l(cdc_safe_times_mutex_);
  // A new master leader starts from the CDC safe times it persisted, which can be behind the ones
  // handed out before. Those are still CDC safe times: what is in the CDC table stays there.
  // 0 is a database the master has not computed a CDC safe time for yet.
  XClusterNamespaceToSafeTimePBMap safe_times;
  for (const auto& [namespace_id, safe_time] : safe_time_map) {
    const auto it = cdc_safe_times_.find(namespace_id);
    const auto value = it != cdc_safe_times_.end() ? std::max(safe_time, it->second) : safe_time;
    if (value != 0) {
      safe_times[namespace_id] = value;
    }
  }
  cdc_safe_times_ = safe_times;
  cdc_safe_time_map_.Update(safe_times);
}

XClusterNamespaceToSafeTimePBMap TserverXClusterContext::GetCdcSafeTimes() const {
  std::lock_guard l(cdc_safe_times_mutex_);
  return cdc_safe_times_;
}

void TserverXClusterContext::UpdateXClusterGuardedLease(MonoTime lease_expiration_time) {
  std::lock_guard lock(mutex_);
  xcluster_guarded_lease_expiration_ = lease_expiration_time;
}

void TserverXClusterContext::UpdateXClusterInfoPerNamespace(
    const ::google::protobuf::Map<std::string, XClusterNamespaceInfoPB>&
        xcluster_info_per_namespace,
    const std::function<void(NamespaceIdView)>& bump_sequence_cache_epoch_fn) {
  std::lock_guard lock(mutex_);
  have_received_a_heartbeat_ = true;

  // Bump epochs of namespaces that leave AUTOMATIC_TARGET (e.g., switchover or failover back to
  // primary) before storing the new role; mutex_ is held for both. FetchSequenceTuple() calls
  // GetXClusterRole(), which takes this mutex, and reads the sequence cache only after that call
  // returns. A nextval() allowed by the new role therefore sees the bumped epoch.
  for (const auto& [namespace_id, old_info] : xcluster_info_per_namespace_) {
    if (old_info.role() == XClusterNamespaceInfoPB_XClusterRole_AUTOMATIC_TARGET) {
      auto it = xcluster_info_per_namespace.find(namespace_id);
      const auto new_role = it == xcluster_info_per_namespace.end()
                                ? XClusterNamespaceInfoPB_XClusterRole_NOT_AUTOMATIC_MODE
                                : it->second.role();
      if (new_role != XClusterNamespaceInfoPB_XClusterRole_AUTOMATIC_TARGET) {
        bump_sequence_cache_epoch_fn(namespace_id);
      }
    }
  }

  xcluster_info_per_namespace_.clear();
  for (const auto& [namespace_id, info] : xcluster_info_per_namespace) {
    xcluster_info_per_namespace_[namespace_id] = info;
  }
}

void TserverXClusterContext::UpdateTargetNamespacesInAutomaticModeSet(
    const std::unordered_set<NamespaceId>& target_namespaces_in_automatic_mode) {
  std::lock_guard lock(mutex_);
  target_namespaces_in_automatic_mode_ = target_namespaces_in_automatic_mode;
}

bool TserverXClusterContext::SafeTimeComputationRequired() const {
  // If we have any namespaces with safe times, then we need to compute safe time.
  return !safe_time_map_.empty();
}

bool TserverXClusterContext::SafeTimeComputationRequired(const NamespaceId& namespace_id) const {
  return safe_time_map_.HasNamespace(namespace_id);
}

Status TserverXClusterContext::SetSourceTableInfoMappingForCreateTable(
    const YsqlFullTableName& table_name, const PgObjectId& source_table_id,
    ColocationId colocation_id, const HybridTime& backfill_time_opt) {
  CreateTableInfo new_create_table_info{
      .source_table_id = source_table_id,
      .colocation_id = colocation_id,
      .backfill_time_opt = backfill_time_opt};

  std::lock_guard l(table_map_mutex_);
  SCHECK(
      !create_table_info_map_.contains(table_name), IllegalState,
      "Table $0 already has entry in mapping, existing entry: $1, new entry: $2", table_name,
      create_table_info_map_[table_name].ToString(), new_create_table_info.ToString());

  create_table_info_map_[table_name] = std::move(new_create_table_info);

  return Status::OK();
}

void TserverXClusterContext::ClearSourceTableInfoMappingForCreateTable(
    const YsqlFullTableName& table_name) {
  std::lock_guard l(table_map_mutex_);
  create_table_info_map_.erase(table_name);
}

void TserverXClusterContext::PrepareCreateTableHelper(
    const PgCreateTableRequestPB& req, PgCreateTable& helper) const {
  SharedLock l(table_map_mutex_);
  auto create_table_info = FindOrNull(
      create_table_info_map_,
      YsqlFullTableName{req.database_name(), req.schema_name(), req.table_name()});
  if (!create_table_info) {
    return;
  }

  // Force the same colocation id as on the source.
  if (create_table_info->colocation_id != kColocationIdNotSet) {
    helper.OverwriteColocationId(create_table_info->colocation_id);
  }

  // Set the matching source table id. Also marks the table as an automatic mode xCluster table.
  if (create_table_info->source_table_id.IsValid()) {
    helper.SetXClusterSourceTableId(create_table_info->source_table_id);
  }

  if (create_table_info->backfill_time_opt.is_valid()) {
    auto indexed_table = PgObjectId::FromPB(req.base_table_id());
    if (indexed_table.IsValid()) {
      helper.SetXClusterBackfillHybridTime(create_table_info->backfill_time_opt.ToUint64());
    } else {
      LOG(DFATAL) << "XCluster backfill time is set for non-index create DDL "
                  << req.ShortDebugString();
    }
  }
}

}  // namespace yb::tserver
