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

#include <mutex>
#include <optional>
#include <shared_mutex>
#include <unordered_map>

#include "yb/common/common_types.pb.h"  // gcc needs for std::unordered_map XClusterNamespaceInfoPB
#include "yb/common/entity_ids_types.h"
#include "yb/common/pg_types.h"
#include "yb/gutil/stl_util.h"
#include "yb/tserver/tserver_xcluster_context_if.h"
#include "yb/tserver/xcluster_safe_time_map.h"
#include "yb/util/monotime.h"
#include "yb/util/status_fwd.h"

namespace yb {
class HybridTime;
class XClusterSafeTimeMap;

namespace master {
class CdcTableSlotInvalidationPB;
}

namespace tserver {

class TserverXClusterContext : public TserverXClusterContextIf {
 public:
  TserverXClusterContext() {}

  Result<std::optional<HybridTime>> GetSafeTime(NamespaceIdView namespace_id) const override;

  HybridTime GetCdcSafeTime(NamespaceIdView namespace_id) const override;

  Status CheckCdcTableSlotNotInvalidated(const std::string& stream_id) const override
      EXCLUDES(cdc_table_slots_mutex_);
  Status CheckCdcTableReadAllowed(const std::string& stream_id) const override
      EXCLUDES(cdc_table_slots_mutex_);

  XClusterNamespaceInfoPB_XClusterRole GetXClusterRole(
      NamespaceIdView namespace_id) const override EXCLUDES(mutex_);

  Result<uint32_t> GetOidCacheInvalidationsCount() const override EXCLUDES(mutex_);

  // Only ever raises the count.
  void UpdateOidCacheInvalidationsCount(uint32_t oid_cache_invalidations_count) EXCLUDES(mutex_);

  Result<std::optional<HybridTime>> GetPersistenceBlockedThrough(
      uint32_t database_oid) const override EXCLUDES(mutex_);

  Result<std::shared_ptr<const PersistenceBlockMapPB>> TEST_GetPersistenceBlockMap() const override
      EXCLUDES(mutex_);

  void UpdatePersistenceBlockMap(const PersistenceBlockMapPB& persistence_block_map)
      EXCLUDES(mutex_);

  bool IsReadOnlyMode(NamespaceIdView namespace_id) const override;
  bool IsTargetAndInAutomaticMode(const NamespaceId& namespace_id) const override EXCLUDES(mutex_);

  bool SafeTimeComputationRequired() const override;
  bool SafeTimeComputationRequired(const NamespaceId& namespace_id) const override;

  void UpdateSafeTimeMap(const XClusterNamespaceToSafeTimePBMap& safe_time_map);

  // Never moves the CDC safe time of a database back, and keeps it when safe_time_map has 0 for the
  // database. One that is not in safe_time_map is dropped.
  void UpdateCdcSafeTimeMap(const XClusterNamespaceToSafeTimePBMap& safe_time_map)
      EXCLUDES(cdc_safe_times_mutex_);

  XClusterNamespaceToSafeTimePBMap GetCdcSafeTimes() const EXCLUDES(cdc_safe_times_mutex_);

  // Replaces the invalidated slots, and allows reads of CDC tables until read_lease_expiration.
  void UpdateCdcTableSlotInvalidation(
      const master::CdcTableSlotInvalidationPB& invalidation, MonoTime read_lease_expiration)
      EXCLUDES(cdc_table_slots_mutex_);

  void UpdateXClusterGuardedLease(MonoTime lease_expiration_time);

  // See tserver_xcluster_context_if.h for specification.
  bool HasXClusterGuardedInfoLease() const override EXCLUDES(mutex_);

  // Pure check if we have an xCluster-guarded information lease; ignores
  // enforce_xcluster_guarded_lease.
  bool HasUnexpiredXClusterGuardedInfoLease() const EXCLUDES(mutex_);

  // The map arrives via a master heartbeat response or an ApplyXClusterGuardedInfoIfNewer RPC.
  // Sequence-cache epochs for namespaces that left AUTOMATIC_TARGET are advanced under mutex_
  // before GetXClusterRole can observe the new roles. mutex_ is a non-recursive shared_mutex
  // and GetXClusterRole locks it shared, so the callback must not call back into another method
  // of this context that locks mutex_ again: the same thread would deadlock on itself.
  // Also, it must not block, because it runs on the heartbeat thread or the admin RPC thread.
  void UpdateXClusterInfoPerNamespace(
      const ::google::protobuf::Map<std::string, XClusterNamespaceInfoPB>&
          automatic_mode_replication_state_per_namespace,
      const std::function<void(NamespaceIdView)>& bump_sequence_cache_epoch_fn) EXCLUDES(mutex_);

  void UpdateTargetNamespacesInAutomaticModeSet(
      const std::unordered_set<NamespaceId>& target_namespaces_in_automatic_mode) override
      EXCLUDES(mutex_);

  Status SetSourceTableInfoMappingForCreateTable(
      const YsqlFullTableName& table_name, const PgObjectId& source_table_id,
      ColocationId colocation_id, const HybridTime& backfill_time) override
      EXCLUDES(table_map_mutex_);
  void ClearSourceTableInfoMappingForCreateTable(const YsqlFullTableName& table_name) override
      EXCLUDES(table_map_mutex_);

  void PrepareCreateTableHelper(
      const PgCreateTableRequestPB& req, PgCreateTable& helper) const override;

 private:
  // Whether xCluster-guarded information may be given out.
  bool HasXClusterGuardedInfoUnlocked() const REQUIRES_SHARED(mutex_);

  bool HasUnexpiredLeaseUnlocked() const REQUIRES_SHARED(mutex_);

  XClusterSafeTimeMap safe_time_map_;

  // Kept apart from safe_time_map_, whose databases are xCluster targets: read only, and read at
  // their safe time.
  XClusterSafeTimeMap cdc_safe_time_map_;
  // What cdc_safe_time_map_ was last updated with.
  mutable std::mutex cdc_safe_times_mutex_;
  XClusterNamespaceToSafeTimePBMap cdc_safe_times_ GUARDED_BY(cdc_safe_times_mutex_);

  Status CheckCdcTableSlotNotInvalidatedUnlocked(const std::string& stream_id) const
      REQUIRES_SHARED(cdc_table_slots_mutex_);

  mutable std::shared_mutex cdc_table_slots_mutex_;
  // By stream id, why the slot was invalidated.
  std::unordered_map<std::string, std::string> cdc_table_invalidated_slots_
      GUARDED_BY(cdc_table_slots_mutex_);
  MonoTime cdc_table_read_lease_expiration_ GUARDED_BY(cdc_table_slots_mutex_);

  mutable std::shared_mutex mutex_;

  // Set to true after the first heartbeat response containing xCluster info is processed.
  // Used as a fallback when enforce_xcluster_guarded_lease is false.
  bool have_received_a_heartbeat_ GUARDED_BY(mutex_) = false;

  // The set of namespaces that for this universe are targets of xCluster automatic mode
  // replication.
  std::unordered_set<NamespaceId> target_namespaces_in_automatic_mode_ GUARDED_BY(mutex_);

  // Expiration time of the xCluster-guarded information lease granted by the master.
  // Updated from heartbeat responses.
  MonoTime xcluster_guarded_lease_expiration_ GUARDED_BY(mutex_);

  UnorderedStringMap<NamespaceId, XClusterNamespaceInfoPB> xcluster_info_per_namespace_
      GUARDED_BY(mutex_);

  uint32_t oid_cache_invalidations_count_ GUARDED_BY(mutex_) = 0;

  // Replaced, never modified, so readers can use a snapshot without holding mutex_.
  std::shared_ptr<const PersistenceBlockMapPB> persistence_block_map_ GUARDED_BY(mutex_) =
      std::make_shared<const PersistenceBlockMapPB>();

  struct CreateTableInfo {
    PgObjectId source_table_id;
    ColocationId colocation_id;
    HybridTime backfill_time_opt;  // Only set for colocated index creations.

    std::string ToString() const {
      return YB_STRUCT_TO_STRING(source_table_id, colocation_id, backfill_time_opt);
    }
  };

  mutable rw_spinlock table_map_mutex_;
  std::unordered_map<YsqlFullTableName, CreateTableInfo, YsqlFullTableNameHash>
      create_table_info_map_ GUARDED_BY(table_map_mutex_);
};

}  // namespace tserver
}  // namespace yb
