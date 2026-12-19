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

#include "yb/master/cdcsdk_manager.h"

#include <algorithm>
#include <array>
#include <list>
#include <set>
#include <unordered_set>
#include <vector>

#include "yb/cdc/cdc_service.pb.h"
#include "yb/cdc/cdc_state_table.h"

#include "yb/common/common_flags.h"
#include "yb/common/constants.h"
#include "yb/common/entity_ids.h"
#include "yb/common/pg_types.h"
#include "yb/common/read_hybrid_time.h"

#include "yb/gutil/map-util.h"
#include "yb/gutil/walltime.h"

#include "yb/master/alter_table_batch_tracker.h"
#include "yb/master/catalog_entity_info.h"
#include "yb/master/async_rpc_tasks.h"
#include "yb/master/catalog_manager.h"
#include "yb/master/master.h"
#include "yb/master/master_defaults.h"
#include "yb/master/master_heartbeat.pb.h"
#include "yb/master/scoped_leader_shared_lock.h"
#include "yb/master/sys_catalog.h"
#include "yb/master/ts_descriptor.h"
#include "yb/master/ts_manager.h"
#include "yb/master/xcluster/xcluster_consumer_metrics.h"

#include "yb/rpc/rpc_context.h"

#include "yb/util/flags/flag_tags.h"
#include "yb/util/logging.h"
#include "yb/util/metrics.h"
#include "yb/util/result.h"
#include "yb/util/status_format.h"
#include "yb/util/status_log.h"
#include "yb/util/sync_point.h"

#include "yb/yql/pggate/ybc_pg_typedefs.h"

DEFINE_test_flag(bool, cdcsdk_skip_processing_dynamic_table_addition, false,
    "Skip finding unprocessed tables for cdcsdk streams");

DEFINE_test_flag(bool, cdcsdk_skip_processing_unqualified_tables, false,
    "Skip the bg task that finds and removes unprocessed unqualified tables from "
    "cdcsdk streams.");

DEFINE_test_flag(bool, cdcsdk_skip_cdc_table_registry_refresh, false,
    "Skip computing the CDC table poller registry, as a master leader that has not got to it yet.");

DEFINE_test_flag(uint32, cdcsdk_fail_cdc_table_refresh_of_database, 0,
    "The OID of a database whose entry in the CDC table poller registry fails to be refreshed.");

DECLARE_bool(cdcsdk_enable_dynamic_table_addition_with_table_cleanup);

DEFINE_RUNTIME_uint64(cdc_table_gc_retention_ms, 900000,
    "How far below the garbage collection bound of a CDC table the master leader sends the bound "
    "to its tablets. The bound is a time that no replication slot of the database reads a change "
    "from before, so this only keeps changes in case the bound is wrong.");

DEFINE_RUNTIME_uint64(cdc_table_gc_interval_ms, 120000,
    "How far the garbage collection bound of a CDC table rises before the master leader sends it "
    "to the table's tablets again. Each send is a Raft op on each tablet.");

DEFINE_test_flag(int64, cdc_table_gc_bound_offset_ms, 0,
    "Added to the garbage collection bound of a CDC table that the master leader sends to its "
    "tablets, after cdc_table_gc_retention_ms is taken off.");

DECLARE_bool(cdc_table_gc_enabled);
DECLARE_int32(master_rpc_timeout_ms);

DEFINE_RUNTIME_int32(cdc_table_safe_time_persist_interval_secs, 30,
    "How often the master leader persists the CDC safe time of each database whose changes are "
    "polled into its CDC table. A new master leader starts from the persisted times, so the CDC "
    "safe time can go back by up to this much across a master leader change.");

DEFINE_RUNTIME_uint64(cdc_table_max_slot_retention_secs, 604800,
    "Invalidate a replication slot that is streamed from the CDC table of its database once it has "
    "had a change to read for longer than this. An invalidated slot can only be dropped, and the "
    "changes that only it needs are garbage collected. 0 to never invalidate a slot for this: one "
    "that is not read then keeps the CDC table and the history of the catalog growing.");

DEFINE_RUNTIME_uint32(cdc_table_slot_invalidation_fence_ms, 60000,
    "How long the master leader keeps the changes of a replication slot after it has invalidated "
    "it, for the walsenders on every tserver to stop reading them. A tserver that has not heard "
    "from the master leader for half of this stops every read of a CDC table by a walsender.");

DEFINE_RUNTIME_AUTO_bool(enable_cdc_table_slot_invalidation, kLocalPersisted, false, true,
    "Allow replication slots that are streamed from a CDC table to be invalidated. An older "
    "master would take an invalidated slot for a valid one, and an older tserver would keep "
    "reading for it.");

METRIC_DEFINE_counter(cluster, cdc_table_registry_refresh_failures,
    "CDC Table Registry Refresh Failures", yb::MetricUnit::kUnits,
    "Number of times that the master leader failed to bring the CDC table poller registry entry of "
    "a database up to date. The database keeps its last entry until a refresh works.");

METRIC_DEFINE_gauge_uint64(cluster, cdc_table_gc_bound_lag_ms,
    "CDC table garbage collection lag", yb::MetricUnit::kMilliseconds,
    "Time since the restart time of the slowest replication slot of the database, from which its "
    "CDC table keeps changes. Also grows while the database has no changes.");

METRIC_DEFINE_gauge_uint64(cluster, cdc_table_oldest_unread_change_age_ms,
    "Age of the oldest unread change in the CDC table", yb::MetricUnit::kMilliseconds,
    "Age of a change in the CDC table that some replication slot of the database has yet to read, "
    "once it is past cdc_table_max_slot_retention_secs. 0 otherwise.");

METRIC_DEFINE_counter(cluster, cdc_table_slots_invalidated,
    "Replication slots invalidated", yb::MetricUnit::kUnits,
    "Number of replication slots of the database that this master has invalidated.");

METRIC_DECLARE_entity(cluster);

using namespace std::literals;

namespace yb::master {

using TableStreamIdsMap = std::unordered_map<TableId, std::list<CDCStreamInfoPtr>>;

namespace {

// How often the heartbeats compute the CDC safe times, at most: each run goes over every tablet of
// the registry.
constexpr std::chrono::milliseconds kCdcSafeTimeHeartbeatComputeInterval{500};

// How often the garbage collection bound of a CDC table is sent again while it does not rise, as
// after the last slot is dropped, for the tablets that missed it.
constexpr std::chrono::hours kCdcTableGcResendInterval{1};

// How long a master leader has to have found a slot to be past cdc_table_max_slot_retention_secs
// before it invalidates it, unless that is shorter. After an outage of the whole universe, every
// slot with unread changes is past it before its client can have connected again.
constexpr std::chrono::hours kFarBehindSlotGracePeriod{1};

PgReplicaIdentity ReplicaIdentityFromPgClass(char relreplident) {
  switch (relreplident) {
    case YBC_REPLICA_IDENTITY_FULL:
      return PgReplicaIdentity::FULL;
    case YBC_REPLICA_IDENTITY_NOTHING:
      return PgReplicaIdentity::NOTHING;
    case YBC_YB_REPLICA_IDENTITY_CHANGE:
      return PgReplicaIdentity::CHANGE;
    default:
      // YBC_REPLICA_IDENTITY_DEFAULT, and YBC_REPLICA_IDENTITY_INDEX, which YSQL does not let a
      // table be set to.
      return PgReplicaIdentity::DEFAULT;
  }
}

// Whether the CDC service reads the row from before a change to return the change. It does for
// every replica identity but CHANGE: with NOTHING, as with DEFAULT, an update is returned with
// the columns that it left as they were, which are read from the old row.
bool TakesBeforeImages(PgReplicaIdentity replica_identity) {
  return replica_identity != PgReplicaIdentity::CHANGE;
}

bool AnyTakesBeforeImages(const CdcTablePolledTablePB& polled_table) {
  return std::ranges::any_of(polled_table.replica_identities(), [](const auto& entry) {
    return TakesBeforeImages(entry.replica_identity());
  });
}

// The live tservers, for CdcTableSysCatalogPollers.
std::vector<CdcTableSysCatalogPollers::Candidate> GetSysCatalogPollerCandidates(
    const CatalogManager& catalog_manager, const TSManager& ts_manager) {
  std::unordered_set<std::string> eligible_ts_uuids;
  auto placement_uuid = catalog_manager.placement_uuid();
  auto blacklist = catalog_manager.BlacklistSetFromPB();
  auto leader_blacklist = catalog_manager.BlacklistSetFromPB(/* leader_blacklist= */ true);
  if (placement_uuid.ok() && blacklist.ok() && leader_blacklist.ok()) {
    TSDescriptorVector eligible;
    ts_manager.GetAllLiveDescriptorsInCluster(
        &eligible, *placement_uuid, *blacklist, /* primary_cluster= */ true);
    for (const auto& tserver : eligible) {
      if (!tserver->IsBlacklisted(*leader_blacklist)) {
        eligible_ts_uuids.insert(tserver->permanent_uuid());
      }
    }
  }
  TSDescriptorVector live;
  ts_manager.GetAllLiveDescriptors(&live);
  std::vector<CdcTableSysCatalogPollers::Candidate> result;
  for (const auto& tserver : live) {
    result.push_back(CdcTableSysCatalogPollers::Candidate{
        .ts_uuid = tserver->permanent_uuid(),
        .time_since_heartbeat = tserver->TimeSinceHeartbeat(),
        .is_eligible = eligible_ts_uuids.contains(tserver->permanent_uuid())});
  }
  return result;
}

CoarseTimePoint GetDeadline(const rpc::RpcContext* rpc) {
  return rpc ? rpc->GetClientDeadline()
             : CoarseMonoClock::now() + FLAGS_master_rpc_timeout_ms * 1ms;
}

uint64_t AgeMs(HybridTime time, HybridTime now) {
  return now > time ? now.PhysicalDiff(time).ToMilliseconds() : 0;
}

}  // namespace

struct CdcsdkManager::DatabaseMetrics {
  explicit DatabaseMetrics(const scoped_refptr<MetricEntity>& entity)
      : gc_bound_lag_ms(METRIC_cdc_table_gc_bound_lag_ms.Instantiate(entity, 0)),
        oldest_unread_change_age_ms(
            METRIC_cdc_table_oldest_unread_change_age_ms.Instantiate(entity, 0)),
        slots_invalidated(METRIC_cdc_table_slots_invalidated.Instantiate(entity)) {}

  scoped_refptr<AtomicGauge<uint64_t>> gc_bound_lag_ms;
  scoped_refptr<AtomicGauge<uint64_t>> oldest_unread_change_age_ms;
  scoped_refptr<Counter> slots_invalidated;
};

CdcsdkManager::CdcTableLock& CdcsdkManager::CdcTableLock::operator=(CdcTableLock&& other) noexcept {
  // What this one held is released with 'other', in the order that the destructor has it.
  std::swap(namespace_id_, other.namespace_id_);
  std::swap(database_, other.database_);
  std::swap(lock_, other.lock_);
  return *this;
}

CdcsdkManager::DatabaseState& CdcsdkManager::CdcTableLock::state() const {
  DCHECK(owns_lock());
  return database_->state;
}

CdcsdkManager::CdcsdkManager(
    Master& master, CatalogManager& catalog_manager, SysCatalogTable& sys_catalog)
    : master_(master),
      catalog_manager_(catalog_manager),
      sys_catalog_(sys_catalog),
      metric_refresh_failures_(METRIC_cdc_table_registry_refresh_failures.Instantiate(
          master.metric_entity_cluster())) {}

CdcsdkManager::~CdcsdkManager() = default;

void CdcsdkManager::FillHeartbeatResponse(
    const TSHeartbeatRequestPB& req, TSHeartbeatResponsePB* resp) {
  if (!FLAGS_TEST_cdcsdk_enable_cdc_table) {
    return;
  }
  const auto leader_term = catalog_manager_.GetLeaderEpochInternal().leader_term;
  std::lock_guard l(cdc_table_registry_mutex_);
  // Taken before this leader has computed the registry too, so that it has the tablets of every
  // tserver by then.
  if (req.has_cdc_table_safe_time_report()) {
    if (cdc_table_safe_time_tracker_leader_term_ != leader_term) {
      // A report acked in an earlier leader term of this master can be out of date: another
      // master may have acked a later one since. The tservers send their tablets again.
      cdc_table_safe_time_tracker_.Clear();
      cdc_table_safe_time_tracker_leader_term_ = leader_term;
    }
    const auto& instance = req.common().ts_instance();
    const auto acked_cover_seqno = cdc_table_safe_time_tracker_.ProcessReport(
        instance.permanent_uuid(), instance.instance_seqno(), req.cdc_table_safe_time_report());
    if (acked_cover_seqno) {
      resp->set_cdc_table_safe_time_acked_cover_seqno(*acked_cover_seqno);
    }
    auto& unread_times = cdc_table_oldest_unread_times_[instance.permanent_uuid()];
    unread_times.clear();
    for (const auto& [cdc_table_id, commit_time] : req.cdc_table_oldest_unread_times()) {
      unread_times.emplace(cdc_table_id, HybridTime(commit_time));
    }
  }
  // Until this leader has computed the registry, the tservers keep polling what they have, and
  // keep the CDC safe times they have.
  if (cdc_table_registry_leader_term_ != leader_term) {
    return;
  }
  FillSlotInvalidation(resp->mutable_cdc_table_slot_invalidation());
  // Inequality is enough: no two registries get the same version, see
  // cdc_table_registry_last_version_.
  if (req.cdc_table_registry_version() != cdc_table_registry_.version()) {
    *resp->mutable_cdc_table_registry() = cdc_table_registry_;
  }
  // The tserver has the registry that these times hold for, or gets it with this response.
  if (!cdc_table_catalog_safe_times_.empty()) {
    auto* safe_times = resp->mutable_cdc_table_catalog_safe_times();
    safe_times->set_registry_version(cdc_table_registry_.version());
    for (const auto& [stream_id, safe_time] : cdc_table_catalog_safe_times_) {
      auto* entry = safe_times->add_safe_times();
      entry->set_stream_id(stream_id.ToString());
      entry->set_safe_time(safe_time.ToUint64());
    }
  }
  for (const auto& report : req.cdc_table_split_reports()) {
    auto stream_id = xrepl::StreamId::FromString(report.stream_id());
    if (!stream_id.ok()) {
      LOG(DFATAL) << "Invalid stream id in CDC table split report: " << report.ShortDebugString();
      continue;
    }
    // The first report of a tablet is used. A later one, from the poller on a new leader of the
    // tablet, is as good: both positions have been applied.
    cdc_table_split_reports_[*stream_id].emplace(report.tablet_id(), report.position());
  }
  if (!cdc_safe_times_computed_at_ || MonoTime::Now() - cdc_safe_times_computed_at_ >=
                                          MonoDelta(kCdcSafeTimeHeartbeatComputeInterval)) {
    UpdateCdcSafeTimesUnlocked(leader_term);
  }
  // Until then the tservers keep the CDC safe times they have.
  if (cdc_safe_times_sent_leader_term_ != leader_term) {
    return;
  }
  resp->set_cdc_namespace_to_safe_time_complete(true);
  for (const auto& [stream_id, namespace_id] : cdc_table_polled_streams_) {
    // 0 for a database without one yet: the tserver keeps what it has, and drops only a database
    // that is not sent.
    const auto it = cdc_safe_times_.find(stream_id);
    (*resp->mutable_cdc_namespace_to_safe_time())[namespace_id] =
        it != cdc_safe_times_.end() ? it->second.ToUint64() : 0;
  }
}

std::unordered_map<NamespaceId, HybridTime> CdcsdkManager::GetCdcSafeTimes() const {
  const auto leader_term = catalog_manager_.GetLeaderEpochInternal().leader_term;
  std::unordered_map<NamespaceId, HybridTime> result;
  std::lock_guard l(cdc_table_registry_mutex_);
  if (cdc_table_registry_leader_term_ != leader_term) {
    return result;
  }
  for (const auto& [stream_id, namespace_id] : cdc_table_polled_streams_) {
    const auto it = cdc_safe_times_.find(stream_id);
    if (it != cdc_safe_times_.end()) {
      result[namespace_id] = it->second;
    }
  }
  return result;
}

std::unordered_map<NamespaceId, CdcTableDatabaseStatus>
CdcsdkManager::GetCdcTableDatabaseStatuses() const {
  const auto leader_term = catalog_manager_.GetLeaderEpochInternal().leader_term;
  std::unordered_map<NamespaceId, CdcTableDatabaseStatus> result;
  std::lock_guard l(cdc_table_registry_mutex_);
  if (cdc_table_registry_leader_term_ != leader_term) {
    return result;
  }
  for (const auto& [stream_id, namespace_id] : cdc_table_polled_streams_) {
    result[namespace_id].health = FindRegistryEntryUnlocked(stream_id)
                                      ? CdcTableDatabaseHealth::kOk
                                      : CdcTableDatabaseHealth::kUnloaded;
  }
  for (const auto& [stream_id, failure] : cdc_table_refresh_failures_) {
    result[failure.namespace_id] = CdcTableDatabaseStatus{
        .health = failure.cdc_table_is_wrong             ? CdcTableDatabaseHealth::kHeld
                  : FindRegistryEntryUnlocked(stream_id) ? CdcTableDatabaseHealth::kStale
                                                         : CdcTableDatabaseHealth::kUnloaded,
        .error = failure.error,
        .failing_since = failure.since,
        .failures_in_a_row = failure.failures_in_a_row,
    };
  }
  return result;
}

std::unordered_map<xrepl::StreamId, std::vector<TabletId>>
CdcsdkManager::TEST_CdcTableCoveredTablets() const {
  std::lock_guard l(cdc_table_registry_mutex_);
  return cdc_table_safe_time_tracker_.TEST_CoveredTablets();
}

Result<cdc::CdcTablePollerRegistryPB> CdcsdkManager::GetCdcTableRegistry() const {
  const auto leader_term = catalog_manager_.GetLeaderEpochInternal().leader_term;
  std::lock_guard l(cdc_table_registry_mutex_);
  SCHECK(
      cdc_table_registry_leader_term_ && *cdc_table_registry_leader_term_ == leader_term, TryAgain,
      "The CDC table poller registry has not been computed in leader term $0 yet", leader_term);
  return cdc_table_registry_;
}

CdcsdkManager::CdcTableStatus CdcsdkManager::GetCdcTableStatus() const {
  CdcTableStatus status;
  if (!FLAGS_TEST_cdcsdk_enable_cdc_table) {
    return status;
  }
  status.enabled = true;

  const auto leader_term = catalog_manager_.GetLeaderEpochInternal().leader_term;
  cdc::CdcTablePollerRegistryPB registry;
  std::unordered_map<xrepl::StreamId, HybridTime> catalog_safe_times;
  {
    std::lock_guard l(cdc_table_registry_mutex_);
    // What an earlier leader term of this master left is not what is polled now.
    if (cdc_table_registry_leader_term_ == leader_term) {
      status.registry_computed = true;
      registry = cdc_table_registry_;
      catalog_safe_times = cdc_table_catalog_safe_times_;
    }
  }
  status.registry_version = registry.version();
  std::unordered_map<std::string, const cdc::CdcTableStreamEntryPB*> registry_entries;
  for (const auto& entry : registry.streams()) {
    registry_entries.emplace(entry.stream_id(), &entry);
  }

  for (const auto& stream : GetInternalStreams()) {
    std::optional<CdcTablePolledTablesPB> polled_tables;
    {
      auto l = stream->LockForRead();
      if (l->pb.has_cdc_table_polled_tables()) {
        polled_tables = l->pb.cdc_table_polled_tables();
      }
    }
    const auto registry_entry_it = registry_entries.find(stream->id());
    const auto* registry_entry =
        registry_entry_it != registry_entries.end() ? registry_entry_it->second : nullptr;
    if (!polled_tables && !registry_entry) {
      continue;
    }

    auto& stream_status = status.streams.emplace_back();
    stream_status.namespace_id = stream->namespace_id();
    if (auto ns = catalog_manager_.FindNamespaceById(stream->namespace_id()); ns.ok()) {
      stream_status.namespace_name = (*ns)->name();
    }
    stream_status.stream_id = stream->id();
    for (const auto& slot : GetSlots(stream->namespace_id())) {
      stream_status.slots.push_back(CdcTableStatus::Slot{
          .slot_id = slot.slot_id.ToString(),
          .slot_name = slot.slot_name,
          .publication_name = slot.publication_name,
          .takes_new_tables = slot.takes_new_tables,
          .start_time = slot.start_time});
    }

    std::unordered_map<TableId, size_t> num_tablets_by_table;
    if (registry_entry) {
      stream_status.in_registry = true;
      stream_status.cdc_table_id = registry_entry->cdc_table_id();
      stream_status.num_polled_tablets = registry_entry->tablet_ids_size();
      stream_status.poll_sys_catalog = registry_entry->poll_sys_catalog();
      stream_status.sys_catalog_poller_ts_uuid = registry_entry->sys_catalog_poller_ts_uuid();
      for (const auto& polled_table : registry_entry->polled_tables()) {
        num_tablets_by_table[polled_table.table_id()] = polled_table.tablet_ids_size();
      }
    }
    if (polled_tables) {
      for (const auto& polled_table : polled_tables->tables()) {
        auto& table_status = stream_status.polled_tables.emplace_back();
        table_status.table_id = polled_table.table_id();
        if (const auto table = catalog_manager_.GetTableInfo(polled_table.table_id())) {
          table_status.table_name = table->name();
        }
        if (polled_table.has_start_time()) {
          table_status.start_time = HybridTime(polled_table.start_time());
        }
        if (polled_table.has_stop_time()) {
          table_status.stop_time = HybridTime(polled_table.stop_time());
        }
        if (const auto it = num_tablets_by_table.find(polled_table.table_id());
            it != num_tablets_by_table.end()) {
          table_status.num_tablets = it->second;
        }
      }
    }

    stream_status.cdc_safe_time = CdcSafeTime(stream->StreamId());
    if (const auto it = catalog_safe_times.find(stream->StreamId());
        it != catalog_safe_times.end()) {
      stream_status.catalog_safe_time = it->second;
    }
  }
  return status;
}

std::shared_ptr<CdcsdkManager::Database> CdcsdkManager::GetDatabase(
    const NamespaceId& namespace_id) {
  std::lock_guard l(cdc_table_databases_mutex_);
  auto& database = cdc_table_databases_[namespace_id];
  if (!database) {
    database = std::make_shared<Database>();
  }
  return database;
}

CdcsdkManager::CdcTableLock CdcsdkManager::MakeLock(
    const NamespaceId& namespace_id, std::shared_ptr<Database> database,
    std::unique_lock<std::timed_mutex> lock, const LeaderEpoch& epoch) {
  CdcTableLock result;
  result.namespace_id_ = namespace_id;
  result.database_ = std::move(database);
  result.lock_ = std::move(lock);
  auto& state = result.state();
  if (state.leader_term != epoch.leader_term) {
    state = DatabaseState();
    state.leader_term = epoch.leader_term;
  }
  return result;
}

Result<CdcsdkManager::CdcTableLock> CdcsdkManager::LockDatabase(
    const NamespaceId& namespace_id, CoarseTimePoint deadline, const LeaderEpoch& epoch) {
  if (!FLAGS_TEST_cdcsdk_enable_cdc_table) {
    return CdcTableLock();
  }
  auto database = GetDatabase(namespace_id);
  std::unique_lock lock(database->mutex, std::defer_lock);
  // Bounded, since a request without a deadline has CoarseTimePoint::max().
  const auto timeout = std::min<CoarseMonoClock::Duration>(deadline - CoarseMonoClock::now(), 1h);
  SCHECK_FORMAT(
      lock.try_lock_for(timeout), TimedOut,
      "Timed out waiting for another change to the CDC table polling of database $0",
      namespace_id);
  return MakeLock(namespace_id, std::move(database), std::move(lock), epoch);
}

std::optional<CdcsdkManager::CdcTableLock> CdcsdkManager::TryLockDatabase(
    const NamespaceId& namespace_id, const LeaderEpoch& epoch) {
  auto database = GetDatabase(namespace_id);
  std::unique_lock lock(database->mutex, std::try_to_lock);
  if (!lock.owns_lock()) {
    return std::nullopt;
  }
  return MakeLock(namespace_id, std::move(database), std::move(lock), epoch);
}

CDCStreamInfoPtr CdcsdkManager::FindInternalStream(const CdcTableLock& lock) {
  CDCStreamInfoPtr stream;
  {
    CatalogManager::SharedLock l(catalog_manager_.mutex_);
    stream = catalog_manager_.FindCdcTableInternalStreamUnlocked(lock.namespace_id());
  }
  auto& state = lock.state();
  if (stream && state.stream_id != stream->StreamId()) {
    const auto leader_term = state.leader_term;
    state = DatabaseState();
    state.leader_term = leader_term;
    state.stream_id = stream->StreamId();
  }
  return stream;
}

void CdcsdkManager::PublicationDdlFinished(const NamespaceId& namespace_id) {
  if (!FLAGS_TEST_cdcsdk_enable_cdc_table) {
    return;
  }
  const auto now = master_.clock()->MaxGlobalNow();
  std::lock_guard l(publication_ddl_times_mutex_);
  // Not operator[] and max: a HybridTime starts out invalid, which is above every time.
  auto [it, inserted] = last_publication_ddl_times_.try_emplace(namespace_id, now);
  if (!inserted) {
    it->second = std::max(it->second, now);
  }
}

std::vector<CDCStreamInfoPtr> CdcsdkManager::GetInternalStreams() const {
  std::vector<CDCStreamInfoPtr> result;
  {
    CatalogManager::SharedLock lock(catalog_manager_.mutex_);
    for (const auto& [_, stream] : catalog_manager_.cdc_stream_map_) {
      auto l = stream->LockForRead();
      if (l->pb.cdc_table_internal_stream() && !l->started_deleting()) {
        result.push_back(stream);
      }
    }
  }
  std::ranges::sort(result, {}, [](const auto& stream) { return stream->StreamId(); });
  return result;
}

std::vector<CdcsdkManager::SlotScope> CdcsdkManager::GetSlots(
    const NamespaceId& namespace_id) const {
  std::vector<SlotScope> result;
  CatalogManager::SharedLock lock(catalog_manager_.mutex_);
  for (const auto& [stream_id, stream] : catalog_manager_.cdc_stream_map_) {
    auto l = stream->LockForRead();
    // A slot that is INITIATED is being created, or is what is left of a creation that failed and
    // is yet to be rolled back. Either way its tables stay.
    if (!l->pb.cdc_table_user_slot() || l->namespace_id() != namespace_id ||
        l->pb.cdc_table_invalidation_fenced() ||
        (l->pb.state() != SysCDCStreamEntryPB::ACTIVE &&
         l->pb.state() != SysCDCStreamEntryPB::INITIATED)) {
      continue;
    }
    const auto& metadata = l->pb.cdcsdk_stream_metadata();
    const bool is_bound = l->pb.cdcsdk_ysql_publications_bound_stream();
    result.push_back(SlotScope{
        .slot_id = stream_id,
        .publication_name = is_bound ? l->pb.cdcsdk_ysql_bound_publication_name() : std::string(),
        .takes_new_tables = !is_bound || l->pb.cdcsdk_ysql_include_new_tables(),
        .start_time = l->pb.state() == SysCDCStreamEntryPB::ACTIVE && metadata.has_snapshot_time()
                          ? HybridTime(metadata.snapshot_time())
                          : HybridTime::kMin,
        .slot_name = l->pb.cdcsdk_ysql_replication_slot_name()});
  }
  return result;
}

Result<TableId> CdcsdkManager::FindCdcTableId(const CDCStreamInfo& stream) {
  const auto namespace_name =
      VERIFY_RESULT(catalog_manager_.FindNamespaceById(stream.namespace_id()))->name();
  auto cdc_table = catalog_manager_.GetTableInfoFromNamespaceNameAndTableName(
      YQL_DATABASE_PGSQL, namespace_name, kPgYbCdcChangesTableName, "public");
  SCHECK_FORMAT(
      cdc_table, NotFound, "Table $0 not found in database $1", kPgYbCdcChangesTableName,
      namespace_name);
  return cdc_table->id();
}

Status CdcsdkManager::CheckCdcTable(const TableId& cdc_table_id) {
  const auto table = catalog_manager_.GetTableInfo(cdc_table_id);
  SCHECK_FORMAT(table, NotFound, "CDC table $0 does not exist", cdc_table_id);
  auto l = table->LockForRead();
  SCHECK_FORMAT(
      l->visible_to_client(), NotFound, "CDC table $0 was dropped or rewritten", cdc_table_id);
  SCHECK_FORMAT(
      l->name() == kPgYbCdcChangesTableName, IllegalState, "CDC table $0 was renamed to $1",
      cdc_table_id, l->name());
  return Status::OK();
}

Result<const PgOidToRelfilenodeAndReplidentMap*> CdcsdkManager::ReadPgClass(
    PgOid database_oid, HybridTime read_ht, PgClassByReadTime* pg_class) {
  auto it = pg_class->find(read_ht);
  if (it == pg_class->end()) {
    it = pg_class->emplace(
        read_ht, VERIFY_RESULT(sys_catalog_.ReadPgClassRelfilenodesAndReplidents(
                     database_oid, ReadHybridTime::SingleTime(read_ht)))).first;
  }
  return &it->second;
}

Result<std::set<TableId>> CdcsdkManager::ReadTablesInScope(
    const CDCStreamInfo& stream, const std::vector<SlotScope>& slots, HybridTime time,
    PgClassByReadTime* pg_class) {
  PgClassByReadTime own_pg_class;
  if (!pg_class) {
    pg_class = &own_pg_class;
  }
  std::set<TableId> result;
  if (slots.empty()) {
    return result;
  }
  const auto database_oid = VERIFY_RESULT(GetPgsqlDatabaseOid(stream.namespace_id()));
  const bool allow_tables_without_primary_key = stream.IsTablesWithoutPrimaryKeyAllowed();
  // A slot is given the time it starts from as of the master's clock plus the clock skew, so that
  // time can be ahead of what can be read now. Nothing has committed in between: a commit time is
  // never ahead of the clock of the master, which is where the catalog is written.
  const auto now = master_.clock()->Now();

  std::map<HybridTime, std::vector<const SlotScope*>> slots_by_read_time;
  for (const auto& slot : slots) {
    slots_by_read_time[std::min(std::max(time, slot.start_time), now)].push_back(&slot);
  }

  for (const auto& [read_ht, slots_at_time] : slots_by_read_time) {
    const auto read_time = ReadHybridTime::SingleTime(read_ht);
    const auto& relations = *VERIFY_RESULT(ReadPgClass(database_oid, read_ht, pg_class));
    auto add_if_eligible = [&](PgOid relfilenode) {
      if (relfilenode == kPgInvalidOid) {
        return;
      }
      // A relation without a table of its own, such as a view, is not found. Nor is a table that
      // has been dropped since and is gone: there is nothing left to poll.
      auto table = catalog_manager_.GetTableInfo(GetPgsqlTableId(database_oid, relfilenode));
      if (table && catalog_manager_.IsTableEligibleForCDCSDKStream(
                       table, table->LockForRead(), /* check_schema= */ true,
                       allow_tables_without_primary_key,
                       /* allow_cdc_used_syscatalog_tables= */ false)) {
        result.insert(table->id());
      }
    };

    bool all_tables = false;
    std::set<std::string> publication_names;
    for (const auto* slot : slots_at_time) {
      if (slot->publication_name.empty()) {
        all_tables = true;
      } else {
        publication_names.insert(slot->publication_name);
      }
    }

    std::set<PgOid> rel_oids;
    if (!all_tables) {
      // A slot is bound to a publication by name. A publication of that name that is not the one
      // the slot was created for counts all the same.
      const auto publications =
          VERIFY_RESULT(sys_catalog_.ReadPgPublicationInfo(database_oid, read_time));
      std::set<PgOid> publication_oids;
      for (const auto& [oid, publication] : publications) {
        if (!publication_names.contains(publication.pub_name)) {
          continue;
        }
        all_tables |= publication.all_tables_pub;
        publication_oids.insert(oid);
      }
      if (!all_tables && !publication_oids.empty()) {
        const auto members =
            VERIFY_RESULT(sys_catalog_.ReadPgPublicationRelInfo(database_oid, read_time));
        for (const auto oid : publication_oids) {
          if (const auto it = members.find(oid); it != members.end()) {
            rel_oids.insert(it->second.begin(), it->second.end());
          }
        }
        // A partitioned table is a member by its own relation only, while the changes are in its
        // leaf partitions, at any depth. Those are what a slot is given for the publication when
        // it is created, see yb_pg_get_publications_tables. A partition is a child in
        // pg_inherits, as is a child by INHERITS: such a child of a member that is not a member
        // itself is polled without being wanted, which does no harm.
        const auto children =
            VERIFY_RESULT(sys_catalog_.ReadPgInheritsInfo(database_oid, read_time));
        std::vector<PgOid> parents(rel_oids.begin(), rel_oids.end());
        while (!parents.empty()) {
          const auto parent = parents.back();
          parents.pop_back();
          if (const auto it = children.find(parent); it != children.end()) {
            for (const auto child : it->second) {
              if (rel_oids.insert(child).second) {
                parents.push_back(child);
              }
            }
          }
        }
      }
    }

    if (all_tables) {
      for (const auto& [_, relation] : relations) {
        add_if_eligible(relation.relfilenode);
      }
    } else {
      for (const auto rel_oid : rel_oids) {
        if (const auto it = relations.find(rel_oid); it != relations.end()) {
          add_if_eligible(it->second.relfilenode);
        }
      }
    }
  }
  return result;
}

std::optional<PgOid> CdcsdkManager::RelationOid(const TableId& table_id) const {
  auto table = catalog_manager_.GetTableInfo(table_id);
  if (!table) {
    return std::nullopt;
  }
  auto relation_oid = table->GetPgTableOid();
  return relation_oid.ok() ? std::optional<PgOid>(*relation_oid) : std::nullopt;
}

std::vector<TabletId> CdcsdkManager::SplitAncestors(const TabletId& tablet_id) const {
  std::vector<TabletId> result;
  auto tablet = catalog_manager_.GetTabletInfo(tablet_id);
  while (tablet.ok()) {
    const auto parent_id = (*tablet)->LockForRead()->pb.split_parent_tablet_id();
    if (parent_id.empty()) {
      break;
    }
    tablet = catalog_manager_.GetTabletInfo(parent_id);
    // A split tablet is deleted before its children are, so nothing above it is left either.
    if (!tablet.ok() || (*tablet)->LockForRead()->is_deleted()) {
      break;
    }
    result.push_back(parent_id);
  }
  return result;
}

std::optional<HybridTime> CdcsdkManager::CdcSafeTime(const xrepl::StreamId& stream_id) const {
  const auto leader_term = catalog_manager_.GetLeaderEpochInternal().leader_term;
  std::lock_guard l(cdc_table_registry_mutex_);
  if (cdc_table_registry_leader_term_ != leader_term) {
    return std::nullopt;
  }
  const auto it = cdc_safe_times_.find(stream_id);
  if (it == cdc_safe_times_.end() || it->second.is_special()) {
    return std::nullopt;
  }
  return it->second;
}

std::optional<HybridTime> CdcsdkManager::GetTimeDoneWithHiddenTable(
    const CDCStreamInfo& stream, const TableId& table_id) const {
  if (!FLAGS_TEST_cdcsdk_enable_cdc_table) {
    return std::nullopt;
  }
  {
    auto l = stream.LockForRead();
    if (!l->pb.cdc_table_internal_stream()) {
      return std::nullopt;
    }
    // No slot is left in the database, so nothing is polled, and nothing is going to be read.
    if (!l->pb.has_cdc_table_polled_tables()) {
      return HybridTime::kMax;
    }
  }

  // Read before the polled tables. A table that is found not to be polled after the safe time
  // has passed its hide time has left for good. The other way around, it could be a table whose
  // pollers have read it to the end and whose tablets are still in the registry.
  const auto safe_time = CdcSafeTime(stream.StreamId()).value_or(HybridTime::kMin);

  auto l = stream.LockForRead();
  if (!l->pb.has_cdc_table_polled_tables()) {
    return HybridTime::kMax;
  }
  const bool is_polled = std::ranges::any_of(
      l->pb.cdc_table_polled_tables().tables(),
      [&table_id](const auto& table) { return table.table_id() == table_id; });
  return is_polled ? HybridTime::kMin : safe_time;
}

Status CdcsdkManager::EnsureTablesInInternalStream(
    const CDCStreamInfoPtr& stream, const std::vector<TableId>& table_ids, bool expected_in_stream,
    rpc::RpcContext* rpc, const LeaderEpoch& epoch) {
  const auto& stream_id = stream->StreamId();
  std::vector<TableId> tables_to_adopt;
  std::vector<TableId> tables_to_set_up;
  for (const auto& table_id : table_ids) {
    {
      CatalogManager::SharedLock lock(catalog_manager_.mutex_);
      if (catalog_manager_.GetCDCSDKStreamsForTable(table_id).contains(stream_id)) {
        continue;
      }
    }
    auto table = catalog_manager_.GetTableInfo(table_id);
    if (!table) {
      continue;
    }
    // The tablets of a table that was created while the stream took new tables got their rows in
    // cdc_state, and their barriers, as they were created. A master leader that took over since
    // does not know of that until the CDC bg task has added the table to the stream. Setting the
    // table up again would move its rows to where its tablets are now.
    // Rows that have not been moved for so long that the stream has expired for the tablet no
    // longer hold its barriers. Those are set afresh.
    bool has_rows = true;
    for (const auto& tablet : VERIFY_RESULT(table->GetTablets())) {
      const auto entry = VERIFY_RESULT(catalog_manager_.cdc_state_table_->TryFetchEntry(
          {tablet->id(), stream_id},
          cdc::CDCStateTableEntrySelector().IncludeCheckpoint().IncludeActiveTime()));
      if (!entry || !entry->checkpoint || *entry->checkpoint == OpId::Invalid() ||
          *entry->checkpoint == OpId::Max() || !entry->active_time ||
          catalog_manager_.IsCDCSDKTabletExpiredOrNotOfInterest(
              HybridTime::FromMicros(*entry->active_time), /* stream_info= */ {})) {
        has_rows = false;
        break;
      }
    }
    (has_rows ? tables_to_adopt : tables_to_set_up).push_back(table_id);
  }

  if (!tables_to_adopt.empty()) {
    LOG(INFO) << "Tables " << AsString(tables_to_adopt) << " have their rows in cdc_state for "
              << "internal stream " << stream_id << ", adding them to it";
    {
      auto l = stream->LockForWrite();
      auto& pb = l.mutable_data()->pb;
      for (const auto& table_id : tables_to_adopt) {
        if (std::ranges::find(pb.table_id(), table_id) == pb.table_id().end()) {
          pb.add_table_id(table_id);
        }
        // Its tablets may keep their history: they were created with it kept if the table was
        // created with a replica identity that takes before images, and an ALTER TABLE since can
        // have asked for it. An entry without a decision time stands for that:
        // ReconcileHistoryRetention has the history given up if nothing needs it, and asks for it
        // if something does.
        if (std::ranges::none_of(pb.cdc_table_history_retention(), [&table_id](const auto& entry) {
              return entry.table_id() == table_id;
            })) {
          auto* entry = pb.add_cdc_table_history_retention();
          entry->set_table_id(table_id);
          entry->set_state(CdcTableHistoryRetentionPB::REQUIRED);
          entry->set_decision_time(0);
        }
      }
      RETURN_NOT_OK(sys_catalog_.Upsert(epoch, stream));
      l.Commit();
    }
    CatalogManager::LockGuard lock(catalog_manager_.mutex_);
    for (const auto& table_id : tables_to_adopt) {
      catalog_manager_.cdcsdk_tables_to_stream_map_[table_id].insert(stream_id);
    }
  }

  if (tables_to_set_up.empty()) {
    return Status::OK();
  }
  if (expected_in_stream) {
    LOG(ERROR) << "Tables " << AsString(tables_to_set_up) << " are in the scope of a replication "
               << "slot and were not in internal stream " << stream_id << ". Their changes from "
               << "before the retention barriers that are set now are not in the CDC table";
  } else {
    LOG(INFO) << "Adding tables " << AsString(tables_to_set_up) << " to internal stream "
              << stream_id;
  }
  // Not throttled: this can be part of the creation of a slot, which has a deadline.
  return DoAddTablesToInternalStream(
      stream, tables_to_set_up, rpc, epoch, UseAlterTableThrottler::kFalse);
}

Status CdcsdkManager::AddTablesToInternalStream(
    const CdcTableLock& lock, const CDCStreamInfoPtr& stream, const std::vector<TableId>& table_ids,
    rpc::RpcContext* rpc, const LeaderEpoch& epoch, UseAlterTableThrottler use_throttler) {
  SCHECK(
      lock.owns_lock() && lock.namespace_id() == stream->namespace_id(), IllegalState,
      "The database of the internal stream is not locked");
  return DoAddTablesToInternalStream(stream, table_ids, rpc, epoch, use_throttler);
}

Status CdcsdkManager::DoAddTablesToInternalStream(
    const CDCStreamInfoPtr& stream, const std::vector<TableId>& table_ids, rpc::RpcContext* rpc,
    const LeaderEpoch& epoch, UseAlterTableThrottler use_throttler) {
  if (table_ids.empty()) {
    return Status::OK();
  }
  // By the DocDB schema, which an ALTER TABLE changes when it is run: pg_class does not show the
  // replica identity of one that is yet to commit, and ReplicaIdentityAltered did nothing for it
  // if the table was not in the stream then. A table that the DocDB schema has a weaker replica
  // identity for than pg_class is dealt with by ReconcileHistoryRetention.
  std::vector<TableId> requiring_history;
  std::vector<TableId> others;
  for (const auto& table_id : table_ids) {
    const auto table = catalog_manager_.GetTableInfo(table_id);
    bool takes_before_images = false;
    if (table) {
      const auto schema = VERIFY_RESULT(table->GetSchema());
      const auto& table_properties = schema.table_properties();
      takes_before_images = table_properties.HasReplicaIdentity() &&
                            TakesBeforeImages(table_properties.replica_identity());
    }
    (takes_before_images ? requiring_history : others).push_back(table_id);
  }
  // The others are told that theirs is not kept: a tablet can remember that it was, from when
  // the table was in the stream before.
  CdcTableHistoryDecision decision;
  decision.time = VERIFY_RESULT(PersistHistoryDecision(stream, requiring_history, others, epoch));
  decision.tables_requiring_history.insert(requiring_history.begin(), requiring_history.end());
  RETURN_NOT_OK(catalog_manager_.SetupTablesAdditionInPublication(
      stream, table_ids, rpc, epoch, use_throttler, &decision));
  return FinishHistoryDecision(stream, requiring_history, others, epoch);
}

Result<bool> CdcsdkManager::UpdatePolledTablesAsOf(
    const CDCStreamInfoPtr& stream, const std::vector<SlotScope>& slots, HybridTime time,
    const LeaderEpoch& epoch, CdcTablePolledTablesPB* polled_tables) {
  // Read once for the tables in scope and for their replica identities, where both are as of
  // the same time.
  PgClassByReadTime pg_class;
  const auto in_scope = VERIFY_RESULT(ReadTablesInScope(*stream, slots, time, &pg_class));
  bool changed = false;
  std::set<TableId> polled;
  for (auto& table : *polled_tables->mutable_tables()) {
    polled.insert(table.table_id());
    const bool is_in_scope = in_scope.contains(table.table_id());
    if (is_in_scope && table.has_stop_time()) {
      // In a scope again before it left. Its pollers never stopped, so nothing is to be done for
      // the changes from now on. Those from in between are in the CDC table without being wanted,
      // like the ones a poller writes before it gets to know that its table is in no scope any
      // more: a reader has to go by the publications as of the commit time of a change.
      LOG(INFO) << "Table " << table.table_id() << " of internal stream " << stream->id()
                << " is in the scope of a slot again as of " << time << ", and stays polled";
      table.clear_stop_time();
      changed = true;
    } else if (!is_in_scope && !table.has_stop_time()) {
      // Its pollers may not have read the changes up to now yet. The table stays until they have,
      // see RemoveStoppedTables.
      LOG(INFO) << "Table " << table.table_id() << " of internal stream " << stream->id()
                << " is in the scope of no slot as of " << time
                << ". It is polled until the CDC safe time reaches that";
      table.set_stop_time(time.ToUint64());
      changed = true;
    }
  }

  std::vector<TableId> tables_to_add;
  for (const auto& table_id : in_scope) {
    if (!polled.contains(table_id)) {
      tables_to_add.push_back(table_id);
    }
  }
  if (!tables_to_add.empty()) {
    RETURN_NOT_OK(EnsureTablesInInternalStream(
        stream, tables_to_add, /* expected_in_stream= */ true, /* rpc= */ nullptr, epoch));
  }
  for (const auto& table_id : tables_to_add) {
    // One tick before, so that the changes that commit at this very time are polled: a
    // transaction can bring a table into a scope and then write to it. A poller asks for the
    // changes that commit after its safe time.
    const auto start_time = time.ToUint64() - 1;
    // A statement that rewrites a table moves its relation to another DocDB table, by a change to
    // the relation's row in pg_class. As of the commit time of that change the relation's old
    // table is in no scope and its new one is, so nothing but the two cases of this function is
    // needed: the old table is polled until the CDC table has its changes up to this time, and
    // the new one from this time on. That includes the rows that the statement copied from the
    // old table, which commit with the change to pg_class. The virtual WAL sends them too.
    LOG(INFO) << "Table " << table_id << " of internal stream " << stream->id()
              << " is in the scope of a slot as of " << time
              << ", and is polled for the changes that commit after " << start_time;
    auto* table = polled_tables->add_tables();
    table->set_table_id(table_id);
    table->set_start_time(start_time);
    changed = true;
  }
  // The same change to pg_class that brings a table into a scope, or none at all, can be one to
  // a replica identity.
  changed |= VERIFY_RESULT(UpdateReplicaIdentitiesAsOf(
      *stream, time, polled_tables, /* only_tables_without_any= */ false, &pg_class));
  return changed;
}

Result<bool> CdcsdkManager::UpdateReplicaIdentitiesAsOf(
    const CDCStreamInfo& stream, HybridTime time, CdcTablePolledTablesPB* polled_tables,
    bool only_tables_without_any, PgClassByReadTime* pg_class) {
  PgClassByReadTime own_pg_class;
  if (!pg_class) {
    pg_class = &own_pg_class;
  }
  const bool any_to_update = std::ranges::any_of(
      polled_tables->tables(), [only_tables_without_any](const auto& table) {
        return !only_tables_without_any || table.replica_identities().empty();
      });
  if (!any_to_update) {
    return false;
  }
  const auto database_oid = VERIFY_RESULT(GetPgsqlDatabaseOid(stream.namespace_id()));
  // The time can be ahead of what can be read now, see ReadTablesInScope.
  const auto read_ht = std::min(time, master_.clock()->Now());
  const auto& by_relation = *VERIFY_RESULT(ReadPgClass(database_oid, read_ht, pg_class));

  bool changed = false;
  for (auto& polled_table : *polled_tables->mutable_tables()) {
    const auto& table_id = polled_table.table_id();
    std::optional<PgReplicaIdentity> replica_identity;
    if (const auto relation_oid = RelationOid(table_id)) {
      if (const auto it = by_relation.find(*relation_oid); it != by_relation.end()) {
        replica_identity = ReplicaIdentityFromPgClass(it->second.relreplident);
      }
    }
    if (polled_table.replica_identities().empty()) {
      if (!replica_identity) {
        // Its relation is not in pg_class as of this time: the table is being created, and has
        // no changes from before the time that brings its row.
        replica_identity = PgReplicaIdentity::CHANGE;
      }
      LOG(INFO) << "Table " << table_id << " of internal stream " << stream.id()
                << " is polled with replica identity " << PgReplicaIdentity_Name(*replica_identity)
                << ", going by pg_class as of " << read_ht;
      auto* entry = polled_table.add_replica_identities();
      entry->set_from_time(0);
      entry->set_replica_identity(*replica_identity);
      changed = true;
    } else if (!only_tables_without_any && replica_identity &&
               polled_table.replica_identities().rbegin()->replica_identity() !=
                   *replica_identity &&
               polled_table.replica_identities().rbegin()->from_time() < time.ToUint64()) {
      // A table that was dropped keeps what it had.
      LOG(INFO) << "Table " << table_id << " of internal stream " << stream.id()
                << " is polled with replica identity " << PgReplicaIdentity_Name(*replica_identity)
                << " for the changes that commit from " << time << " on";
      auto* entry = polled_table.add_replica_identities();
      entry->set_from_time(time.ToUint64());
      entry->set_replica_identity(*replica_identity);
      changed = true;
    }
  }
  return changed;
}

bool CdcsdkManager::RemoveStoppedTables(
    const CDCStreamInfo& stream, CdcTablePolledTablesPB* polled_tables) {
  if (std::ranges::none_of(
          polled_tables->tables(), [](const auto& table) { return table.has_stop_time(); })) {
    return false;
  }
  // The safe time of the database is the minimum over the tablets in the registry, and the
  // tablets of these tables have been in it all along. Once it is at stop_time, their pollers
  // have written every change up to stop_time to the CDC table.
  const auto cdc_safe_time = CdcSafeTime(stream.StreamId());
  if (!cdc_safe_time) {
    return false;
  }
  const auto safe_time = cdc_safe_time->ToUint64();

  bool changed = false;
  auto* tables = polled_tables->mutable_tables();
  for (auto table_it = tables->begin(); table_it != tables->end();) {
    if (table_it->has_stop_time() && table_it->stop_time() <= safe_time) {
      LOG(INFO) << "Table " << table_it->table_id() << " of internal stream " << stream.id()
                << " is no longer polled: the CDC safe time " << *cdc_safe_time
                << " has reached the time it left its last scope, " << table_it->stop_time();
      table_it = tables->erase(table_it);
      changed = true;
    } else {
      ++table_it;
    }
  }
  return changed;
}

Status CdcsdkManager::PersistPolledTables(
    const CDCStreamInfoPtr& stream, const CdcTablePolledTablesPB& polled_tables,
    const LeaderEpoch& epoch, const std::optional<TableId>& cdc_table_id) {
  auto l = stream->LockForWrite();
  SCHECK_FORMAT(
      l->pb.state() == SysCDCStreamEntryPB::ACTIVE, IllegalState, "Stream $0 is not active",
      stream->id());
  *l.mutable_data()->pb.mutable_cdc_table_polled_tables() = polled_tables;
  if (cdc_table_id) {
    l.mutable_data()->pb.set_cdc_table_id(*cdc_table_id);
  }
  RETURN_NOT_OK_PREPEND(
      sys_catalog_.Upsert(epoch, stream),
      Format("Failed to persist the polled tables of stream $0", stream->id()));
  l.Commit();
  return Status::OK();
}

Status CdcsdkManager::SetIncludeNewTables(
    const CDCStreamInfoPtr& stream, bool include_new_tables, const LeaderEpoch& epoch) {
  auto l = stream->LockForWrite();
  if (l->pb.cdcsdk_ysql_include_new_tables() == include_new_tables) {
    return Status::OK();
  }
  LOG(INFO) << "Internal stream " << stream->id()
            << (include_new_tables ? " takes" : " no longer takes") << " every new table";
  l.mutable_data()->pb.set_cdcsdk_ysql_include_new_tables(include_new_tables);
  RETURN_NOT_OK(sys_catalog_.Upsert(epoch, stream));
  l.Commit();
  return Status::OK();
}

Status CdcsdkManager::ActivateInternalStream(
    const CDCStreamInfoPtr& stream, DatabaseState& state, const LeaderEpoch& epoch) {
  // Kept from here on: a table that takes the name later is not the one that the changes are in.
  const auto cdc_table_id = VERIFY_RESULT(FindCdcTableId(*stream));
  RETURN_NOT_OK(CheckCdcTable(cdc_table_id));
  // Before the barrier on the sys catalog tablet is set. The poller of that tablet starts from the
  // barrier, so the changes to the catalog that commit after this time get to
  // ProcessSysCatalogChanges. The ones before it are in what the first slot, which is what makes
  // the stream active, reads from the catalog when it is created.
  auto catalog_time = master_.clock()->Now();
  {
    // The CDC table of the database can have been garbage collected up to cdc_table_gc_time,
    // which the first slot has to start after. Now() is past it unless it was set by a master
    // leader whose clock was ahead, which the replication of the stream's record makes unlikely.
    auto l = stream->LockForRead();
    if (l->pb.has_cdc_table_gc_time()) {
      catalog_time =
          std::max(catalog_time, HybridTime(l->pb.cdc_table_gc_time()).Incremented());
    }
  }
  state.slot_entry_deleted = false;
  // Before the barrier: the history of the sys catalog tablet is kept from the restart time of
  // this entry, which the first slot is going to start after.
  RETURN_NOT_OK(catalog_manager_.UpdateCdcTableInternalSlotEntry(
      stream->StreamId(), /* slot_ids= */ {}, catalog_time));
  RETURN_NOT_OK(catalog_manager_.AddCatalogTablesToCdcTableInternalStream(stream, epoch));

  CdcTablePolledTablesPB polled_tables;
  polled_tables.set_catalog_time(catalog_time.ToUint64());
  LOG(INFO) << "Internal stream " << stream->id() << " of namespace " << stream->namespace_id()
            << " is polled from here on into CDC table " << cdc_table_id
            << ", with the catalog as of " << catalog_time;
  return PersistPolledTables(stream, polled_tables, epoch, cdc_table_id);
}

Status CdcsdkManager::DeactivateInternalStream(
    const CDCStreamInfoPtr& stream, DatabaseState& state, const LeaderEpoch& epoch) {
  const auto& stream_id = stream->StreamId();
  {
    auto l = stream->LockForRead();
    // The slot entry is checked for once per leader term: it is left behind by a master leader that
    // fails after the stream has given up the rest.
    if (!l->pb.has_cdc_table_polled_tables() && !l->pb.cdcsdk_ysql_include_new_tables() &&
        l->table_id().empty() && l->pb.cdc_table_history_retention().empty() &&
        state.slot_entry_deleted) {
      return Status::OK();
    }
  }
  bool was_polled;
  {
    auto l = stream->LockForWrite();
    was_polled = l->pb.has_cdc_table_polled_tables();
    if (was_polled || l->pb.cdcsdk_ysql_include_new_tables() ||
        !l->pb.cdc_table_history_retention().empty()) {
      // First, so that the registry is without the stream before its tables lose their rows in
      // cdc_state.
      l.mutable_data()->pb.clear_cdc_table_polled_tables();
      l.mutable_data()->pb.clear_cdc_table_id();
      l.mutable_data()->pb.set_cdcsdk_ysql_include_new_tables(false);
      // Without their rows, nothing keeps the history of the tablets. What they remember of it
      // is overridden when their table is added to the stream again.
      l.mutable_data()->pb.clear_cdc_table_history_retention();
      RETURN_NOT_OK(sys_catalog_.Upsert(epoch, stream));
      l.Commit();
    }
  }
  RemoveRegistryEntry(stream_id, epoch);
  state.slot_ids.reset();
  state.release_candidates.clear();
  state.history_release_candidates.clear();
  state.polled_tablets = {};

  const auto stream_table_ids = stream->table_id();
  std::set<TableId> table_ids(stream_table_ids.begin(), stream_table_ids.end());
  {
    // A table that was created while the stream took new tables has had its rows in cdc_state since
    // then, and is in the stream only once the CDC bg task has added it. If it kept them, the next
    // slot would have it polled from where it was created, which may have expired by then.
    CatalogManager::SharedLock lock(catalog_manager_.mutex_);
    for (const auto& [table_id, stream_ids] : catalog_manager_.cdcsdk_tables_to_stream_map_) {
      if (stream_ids.contains(stream_id)) {
        table_ids.insert(table_id);
      }
    }
  }
  // A table that was dropped is left to what cleans up the tables of a stream that are hidden,
  // see GetTimeDoneWithHiddenTable.
  std::vector<TableId> user_table_ids;
  bool has_catalog_tables = false;
  for (const auto& table_id : table_ids) {
    const auto table = catalog_manager_.GetTableInfo(table_id);
    if (!table) {
      continue;
    }
    if (table->is_system()) {
      has_catalog_tables = true;
    } else if (table->LockForRead()->visible_to_client()) {
      user_table_ids.push_back(table_id);
    }
  }
  if (was_polled || !user_table_ids.empty() || has_catalog_tables) {
    LOG(INFO) << "No replication slot is left for internal stream " << stream_id
              << " of namespace " << stream->namespace_id() << ". It gives up its tables: "
              << AsString(user_table_ids);
  }
  if (!user_table_ids.empty()) {
    RETURN_NOT_OK(
        catalog_manager_.RollbackTablesAdditionInPublication(stream, user_table_ids, epoch));
  }
  if (has_catalog_tables) {
    RETURN_NOT_OK(catalog_manager_.RemoveCatalogTablesFromCdcTableInternalStream(stream, epoch));
  }

  const auto slot_entry = VERIFY_RESULT(catalog_manager_.cdc_state_table_->TryFetchEntry(
      {kCDCSDKSlotEntryTabletId, stream_id},
      cdc::CDCStateTableEntrySelector().IncludeRecordIdCommitTime()));
  // Only while the slot entry is there, not on every pass for a database without slots: each
  // raise is a write to the sys catalog.
  if (slot_entry) {
    // No slot is left to read a change from before now, and the next one starts after it. Before
    // the slot entry goes: a master leader that fails in between leaves the entry, and the next
    // pass gets here again.
    HybridTime gc_time;
    {
      auto l = stream->LockForWrite();
      // The entry's restart time too: slots start at MaxGlobalNow(), so it can be ahead of Now(),
      // and the bound sent while it was there must not be followed by a lower one.
      gc_time = std::max(HybridTime(l->pb.cdc_table_gc_time()), master_.clock()->Now());
      if (slot_entry->record_id_commit_time) {
        gc_time.MakeAtLeast(HybridTime(*slot_entry->record_id_commit_time));
      }
      l.mutable_data()->pb.set_cdc_table_gc_time(gc_time.ToUint64());
      RETURN_NOT_OK(sys_catalog_.Upsert(epoch, stream));
      l.Commit();
    }
    LOG(INFO) << "CDC table garbage collection time of internal stream " << stream_id << ": "
              << gc_time;
    RETURN_NOT_OK(
        catalog_manager_.UpdateCdcTableInternalSlotEntry(stream_id, /* slot_ids= */ {}));
  }
  state.slot_entry_deleted = true;
  return Status::OK();
}

Status CdcsdkManager::ReleaseUnneededTables(
    const CDCStreamInfoPtr& stream, const std::vector<SlotScope>& slots,
    const CdcTablePolledTablesPB& polled_tables, DatabaseState& state, const LeaderEpoch& epoch) {
  std::set<TableId> polled;
  for (const auto& table : polled_tables.tables()) {
    polled.insert(table.table_id());
  }
  std::vector<TableId> not_polled;
  for (const auto& table_id : stream->table_id()) {
    if (polled.contains(table_id)) {
      continue;
    }
    // A table that was dropped is left to what cleans up the tables of a stream that are hidden,
    // see GetTimeDoneWithHiddenTable.
    const auto table = catalog_manager_.GetTableInfo(table_id);
    if (table && !table->is_system() && table->LockForRead()->visible_to_client()) {
      not_polled.push_back(table_id);
    }
  }
  std::erase_if(state.release_candidates, [&not_polled](const auto& candidate) {
    return std::ranges::find(not_polled, candidate.first) == not_polled.end();
  });
  if (not_polled.empty()) {
    return Status::OK();
  }

  // A table of the stream that is not polled is one of these:
  // 1. A table that a DDL is adding to a publication. The DDL has not committed, or the change it
  //    made to the catalog has not been applied to the polled tables yet.
  // 2. A table that was in a scope up to a time that the CDC table has its changes up to. If the
  //    catalog has changed since, it can be in a scope again as of a time that the changes to the
  //    catalog have not been applied up to yet.
  // 3. A table that a DDL was adding to a publication when it failed.
  // The pollers of a table of the first two kinds are going to start from its rows in cdc_state,
  // so it has to keep them. A table is taken to be of neither kind once it is found to be in no
  // scope, with no DDL adding it to a publication, and it is still so after every change to the
  // catalog that can have committed by then has been applied to the polled tables. What can have
  // committed is bounded by the clock skew, and by when the last such DDL was done with: the
  // catalog as of now does not show a change that committed on a clock ahead of this one.
  const auto in_scope = VERIFY_RESULT(ReadTablesInScope(*stream, slots, master_.clock()->Now()));
  const auto now = master_.clock()->MaxGlobalNow();
  HybridTime last_ddl_time;
  {
    std::lock_guard l(publication_ddl_times_mutex_);
    last_ddl_time = FindWithDefault(
        last_publication_ddl_times_, stream->namespace_id(), HybridTime::kMin);
  }
  std::set<TableId> tables_of_ddls;
  for (const auto& ddl_state : catalog_manager_.GetAllPublicationDdlStates()) {
    auto l = ddl_state->LockForRead();
    if (l->pb.namespace_id() == stream->namespace_id()) {
      tables_of_ddls.insert(l->pb.table_id_to_add().begin(), l->pb.table_id_to_add().end());
    }
  }

  const auto catalog_safe_time = CatalogSafeTime(stream->StreamId(), epoch);
  std::vector<TableId> tables_to_release;
  for (const auto& table_id : not_polled) {
    if (in_scope.contains(table_id) || tables_of_ddls.contains(table_id)) {
      state.release_candidates.erase(table_id);
      continue;
    }
    const auto [it, inserted] = state.release_candidates.try_emplace(table_id, now);
    if (!inserted && catalog_safe_time >= std::max(it->second, last_ddl_time)) {
      tables_to_release.push_back(table_id);
    }
  }
  if (tables_to_release.empty()) {
    return Status::OK();
  }

  LOG(INFO) << "Tables " << AsString(tables_to_release) << " are in the scope of no replication "
            << "slot, and leave internal stream " << stream->id();
  RETURN_NOT_OK(
      catalog_manager_.RollbackTablesAdditionInPublication(stream, tables_to_release, epoch));
  RETURN_NOT_OK(FinishHistoryDecision(stream, {}, tables_to_release, epoch));
  for (const auto& table_id : tables_to_release) {
    state.release_candidates.erase(table_id);
  }
  return Status::OK();
}

Status CdcsdkManager::ReplicaIdentityAltered(
    const TableInfoPtr& table, PgReplicaIdentity replica_identity, rpc::RpcContext* rpc,
    const LeaderEpoch& epoch) {
  if (!FLAGS_TEST_cdcsdk_enable_cdc_table || !TakesBeforeImages(replica_identity) ||
      table->is_system()) {
    return Status::OK();
  }
  const auto lock =
      VERIFY_RESULT(LockDatabase(table->namespace_id(), GetDeadline(rpc), epoch));
  const auto stream = FindInternalStream(lock);
  if (!stream) {
    return Status::OK();
  }
  {
    auto stream_lock = stream->LockForRead();
    // Not polled: the database has no slot. Its tables are set up when one is created.
    if (!stream_lock->pb.has_cdc_table_polled_tables()) {
      return Status::OK();
    }
    // Every table of the stream, polled or not: one that a DDL is adding to a publication is
    // polled from where its rows in cdc_state are once that DDL commits, and one that is yet to
    // be adopted (see EnsureTablesInInternalStream) has its rows since its tablets were created.
    // Any other table gets its history kept by what adds it to the stream, going by the DocDB
    // schema that has the new replica identity by now.
    const bool in_stream =
        std::ranges::find(stream_lock->table_id(), table->id()) != stream_lock->table_id().end();
    if (!in_stream &&
        !(stream_lock->pb.cdcsdk_ysql_include_new_tables() &&
          catalog_manager_.IsTableEligibleForCDCSDKStream(
              table, table->LockForRead(), /* check_schema= */ true,
              stream_lock->pb.allow_tables_without_primary_key(),
              /* allow_cdc_used_syscatalog_tables= */ false))) {
      return Status::OK();
    }
  }
  LOG(INFO) << "Replica identity of table " << table->id() << " of internal stream "
            << stream->id() << " is being altered to " << PgReplicaIdentity_Name(replica_identity)
            << ". Its tablets keep their history from here on";
  return SetHistoryRetention(stream, {table->id()}, /* required= */ true, rpc, epoch);
}

Result<HybridTime> CdcsdkManager::PersistHistoryDecision(
    const CDCStreamInfoPtr& stream, const std::vector<TableId>& requiring_table_ids,
    const std::vector<TableId>& releasing_table_ids, const LeaderEpoch& epoch) {
  auto l = stream->LockForWrite();
  auto& pb = l.mutable_data()->pb;
  const auto time = std::max(
      master_.clock()->Now(), HybridTime(pb.cdc_table_last_history_decision_time() + 1));
  pb.set_cdc_table_last_history_decision_time(time.ToUint64());

  auto* entries = pb.mutable_cdc_table_history_retention();
  const auto set_entry = [entries, time](
                             const TableId& table_id, CdcTableHistoryRetentionPB::State state) {
    auto it = std::ranges::find_if(*entries, [&table_id](const auto& entry) {
      return entry.table_id() == table_id;
    });
    auto* entry = it != entries->end() ? &*it : entries->Add();
    entry->set_table_id(table_id);
    entry->set_state(state);
    entry->set_decision_time(time.ToUint64());
  };
  for (const auto& table_id : requiring_table_ids) {
    set_entry(table_id, CdcTableHistoryRetentionPB::REQUIRING);
  }
  for (const auto& table_id : releasing_table_ids) {
    set_entry(table_id, CdcTableHistoryRetentionPB::RELEASING);
  }
  RETURN_NOT_OK_PREPEND(
      sys_catalog_.Upsert(epoch, stream),
      Format("Failed to persist a history decision of stream $0", stream->id()));
  l.Commit();
  return time;
}

Result<HybridTime> CdcsdkManager::PersistHistoryDecision(
    const CDCStreamInfoPtr& stream, const std::vector<TableId>& table_ids, bool required,
    const LeaderEpoch& epoch) {
  const std::vector<TableId> none;
  return PersistHistoryDecision(
      stream, required ? table_ids : none, required ? none : table_ids, epoch);
}

Status CdcsdkManager::FinishHistoryDecision(
    const CDCStreamInfoPtr& stream, const std::vector<TableId>& table_ids, bool required,
    const LeaderEpoch& epoch) {
  const std::vector<TableId> none;
  return FinishHistoryDecision(
      stream, required ? table_ids : none, required ? none : table_ids, epoch);
}

Status CdcsdkManager::FinishHistoryDecision(
    const CDCStreamInfoPtr& stream, const std::vector<TableId>& required_table_ids,
    const std::vector<TableId>& removed_table_ids, const LeaderEpoch& epoch) {
  auto l = stream->LockForWrite();
  auto* entries = l.mutable_data()->pb.mutable_cdc_table_history_retention();
  bool changed = false;
  for (auto it = entries->begin(); it != entries->end();) {
    if (std::ranges::find(removed_table_ids, it->table_id()) != removed_table_ids.end()) {
      it = entries->erase(it);
      changed = true;
      continue;
    }
    if (it->state() == CdcTableHistoryRetentionPB::REQUIRING &&
        std::ranges::find(required_table_ids, it->table_id()) != required_table_ids.end()) {
      it->set_state(CdcTableHistoryRetentionPB::REQUIRED);
      changed = true;
    }
    ++it;
  }
  if (!changed) {
    return Status::OK();
  }
  RETURN_NOT_OK(sys_catalog_.Upsert(epoch, stream));
  l.Commit();
  return Status::OK();
}

Status CdcsdkManager::SetHistoryRetention(
    const CDCStreamInfoPtr& stream, const std::vector<TableId>& table_ids, bool required,
    rpc::RpcContext* rpc, const LeaderEpoch& epoch) {
  if (table_ids.empty()) {
    return Status::OK();
  }
  CdcTableHistoryDecision decision;
  decision.time = VERIFY_RESULT(PersistHistoryDecision(stream, table_ids, required, epoch));
  if (required) {
    decision.tables_requiring_history.insert(table_ids.begin(), table_ids.end());
  }
  LOG(INFO) << "Tablets of tables " << AsString(table_ids) << " of internal stream " << stream->id()
            << (required ? " keep their history for before images"
                         : " no longer keep their history for before images")
            << ", as of the decision of " << decision.time;
  // The request that sets the retention barriers of a table whose tablets have their rows in
  // cdc_state: it leaves the barriers of WAL and intents where they are, and holds the history
  // from the time it is applied if that is asked for.
  RETURN_NOT_OK(catalog_manager_.SetAllCDCSDKRetentionBarriers(
      rpc, epoch, table_ids, stream->StreamId(), /* has_consistent_snapshot_option= */ true,
      required, UseAlterTableThrottler::kFalse,
      CDCStateRowWriteOptions{
          .tables_to_skip_cdc_state_update = {table_ids.begin(), table_ids.end()},
          .active_time = std::nullopt},
      &decision));
  return FinishHistoryDecision(stream, table_ids, required, epoch);
}

Result<std::optional<HybridTime>> CdcsdkManager::MinPolledSafeTime(
    const xrepl::StreamId& stream_id, const TableId& table_id,
    const CdcTablePolledTablets& polled) {
  std::optional<HybridTime> result;
  for (const auto& [tablet_id, tablet] : polled.tablets) {
    if (!tablet.table_ids.contains(table_id)) {
      continue;
    }
    const auto entry = VERIFY_RESULT(catalog_manager_.cdc_state_table_->TryFetchEntry(
        {tablet_id, stream_id}, cdc::CDCStateTableEntrySelector().IncludeCDCSDKSafeTime()));
    if (!entry || !entry->cdc_sdk_safe_time) {
      return std::nullopt;
    }
    const HybridTime safe_time(*entry->cdc_sdk_safe_time);
    result = result ? std::min(*result, safe_time) : safe_time;
  }
  return result;
}

Status CdcsdkManager::ReconcileHistoryRetention(
    const CDCStreamInfoPtr& stream, CdcTablePolledTablesPB* polled_tables, DatabaseState& state,
    const LeaderEpoch& epoch) {
  const auto& stream_id = stream->StreamId();
  const auto catalog_safe_time = CatalogSafeTime(stream_id, epoch);

  std::map<TableId, CdcTableHistoryRetentionPB> history;
  std::set<TableId> stream_table_ids;
  bool takes_new_tables;
  {
    auto l = stream->LockForRead();
    for (const auto& entry : l->pb.cdc_table_history_retention()) {
      history.emplace(entry.table_id(), entry);
    }
    stream_table_ids.insert(l->table_id().begin(), l->table_id().end());
    takes_new_tables = l->pb.cdcsdk_ysql_include_new_tables();
  }

  // A table that was dropped cannot be altered, which is how its tablets are told. They keep
  // what they were told last, until they are deleted.
  const auto can_be_told = [this](const TableId& table_id) {
    const auto table = catalog_manager_.GetTableInfo(table_id);
    if (!table) {
      return false;
    }
    auto l = table->LockForRead();
    return !l->started_deleting() && l->visible_to_client();
  };

  // The entries that are left of a table that is gone, or that did not make it into the stream,
  // and of a decision that is not known to have reached all tablets: this master failed to send
  // it, or another one was sending it when it lost its leadership. It is sent again as it was,
  // with its own time, so a tablet that has a later one keeps to that.
  std::vector<TableId> removed;
  std::map<std::pair<uint64_t, bool>, std::vector<TableId>> unfinished;
  for (const auto& [table_id, entry] : history) {
    if (!can_be_told(table_id) || (!stream_table_ids.contains(table_id) && !takes_new_tables)) {
      removed.push_back(table_id);
    } else if (entry.state() != CdcTableHistoryRetentionPB::REQUIRED) {
      unfinished[{entry.decision_time(), entry.state() == CdcTableHistoryRetentionPB::REQUIRING}]
          .push_back(table_id);
    }
  }
  RETURN_NOT_OK(FinishHistoryDecision(stream, {}, removed, epoch));
  for (const auto& table_id : removed) {
    history.erase(table_id);
  }
  for (const auto& [time_and_required, table_ids] : unfinished) {
    const auto [time, required] = time_and_required;
    LOG(INFO) << "Sending again to the tablets of tables " << AsString(table_ids)
              << " of internal stream " << stream_id << " the decision of " << HybridTime(time)
              << (required ? " to keep" : " not to keep") << " their history";
    CdcTableHistoryDecision decision;
    decision.time = HybridTime(time);
    if (required) {
      decision.tables_requiring_history.insert(table_ids.begin(), table_ids.end());
    }
    const auto status = catalog_manager_.SetAllCDCSDKRetentionBarriers(
        /* rpc= */ nullptr, epoch, table_ids, stream_id,
        /* has_consistent_snapshot_option= */ true, required, UseAlterTableThrottler::kFalse,
        CDCStateRowWriteOptions{
            .tables_to_skip_cdc_state_update = {table_ids.begin(), table_ids.end()},
            .active_time = std::nullopt},
        &decision);
    if (!status.ok()) {
      // The next pass sends it again. The tables that need their history from now on, below, do not
      // wait for that.
      LOG(WARNING) << "Failed to send the decision of " << decision.time << " on the history of "
                   << "tables " << AsString(table_ids) << " of internal stream " << stream_id
                   << ": " << status;
      continue;
    }
    RETURN_NOT_OK(FinishHistoryDecision(stream, table_ids, required, epoch));
    if (!required) {
      for (const auto& table_id : table_ids) {
        history.erase(table_id);
      }
    }
  }

  bool trimmed = false;
  std::vector<TableId> to_require;
  std::vector<TableId> to_release;
  std::set<TableId> candidates;
  for (auto& polled_table : *polled_tables->mutable_tables()) {
    const auto& table_id = polled_table.table_id();
    auto* replica_identities = polled_table.mutable_replica_identities();
    if (replica_identities->size() > 1) {
      // A poller that starts on a tablet asks for the changes that commit after the safe time in
      // the tablet's row. Once all of them are at the time that the second replica identity holds
      // from, the first one applies to nothing that can be asked for. The CDC safe time of the
      // database would not do: it is ahead of the rows, like the safe times of the pollers.
      const auto min_safe_time = VERIFY_RESULT(MinPolledSafeTime(
          stream_id, table_id, state.polled_tablets));
      while (min_safe_time && replica_identities->size() > 1 &&
             replica_identities->Get(1).from_time() <= min_safe_time->ToUint64()) {
        LOG(INFO) << "Table " << table_id << " of internal stream " << stream_id
                  << " is polled past " << HybridTime(replica_identities->Get(1).from_time())
                  << " in all its tablets, and is done with replica identity "
                  << PgReplicaIdentity_Name(replica_identities->Get(0).replica_identity());
        replica_identities->erase(replica_identities->begin());
        trimmed = true;
      }
    }

    if (!can_be_told(table_id)) {
      continue;
    }
    const auto history_it = history.find(table_id);
    if (AnyTakesBeforeImages(polled_table)) {
      // Also for an entry without a decision time, which is not known to be what the tablets
      // have: see EnsureTablesInInternalStream.
      if (history_it == history.end() || history_it->second.decision_time() == 0) {
        to_require.push_back(table_id);
      }
      continue;
    }
    if (history_it == history.end()) {
      continue;
    }
    // Nothing that is yet to be polled takes before images, as far as the catalog changes have
    // been applied. The history is given up once that is known to be all of them:
    // - No DDL on the table is in flight. One that alters the replica identity has asked for the
    //   history to be kept, and is not in the catalog until it commits.
    // - Every DDL that was done with when that was found has been applied. One that altered the
    //   replica identity and committed is then among the replica identities above.
    // - Nothing has asked for the history since, which is what a change of the decision time
    //   tells: a DDL can come and go between two passes.
    const auto table = catalog_manager_.GetTableInfo(table_id);
    if (!table || table->LockForRead()->has_ysql_ddl_txn_verifier_state()) {
      continue;
    }
    const auto decision_time = history_it->second.decision_time();
    const auto now = master_.clock()->MaxGlobalNow();
    auto [it, inserted] = state.history_release_candidates.try_emplace(
        table_id, DatabaseState::HistoryReleaseCandidate{now, decision_time});
    if (!inserted && it->second.decision_time != decision_time) {
      it->second = {now, decision_time};
    } else if (!inserted && catalog_safe_time >= it->second.time) {
      to_release.push_back(table_id);
      continue;
    }
    candidates.insert(table_id);
  }
  std::erase_if(state.history_release_candidates, [&candidates](const auto& candidate) {
    return !candidates.contains(candidate.first);
  });

  if (trimmed) {
    RETURN_NOT_OK(PersistPolledTables(stream, *polled_tables, epoch));
  }
  if (!to_require.empty()) {
    // A table that the stream took when its tablets were created, which kept their history from
    // then on if the table was created with such a replica identity. Or one whose DocDB schema
    // does not have the replica identity of its relation, as after a rewrite (#22409): the before
    // images of its changes up to now are only there if the history has not been compacted.
    LOG(INFO) << "Tables " << AsString(to_require) << " of internal stream " << stream_id
              << " have a replica identity that takes before images, and their tablets are not "
              << "known to keep their history";
    RETURN_NOT_OK(
        SetHistoryRetention(stream, to_require, /* required= */ true, /* rpc= */ nullptr, epoch));
  }
  return SetHistoryRetention(stream, to_release, /* required= */ false, /* rpc= */ nullptr, epoch);
}

Status CdcsdkManager::ReplicationSlotCreated(const CdcTableLock& lock, const LeaderEpoch& epoch) {
  return RefreshDatabase(lock, /* slot_is_being_created= */ false, epoch);
}

Result<CdcsdkManager::CdcTableLock> CdcsdkManager::PrepareReplicationSlot(
    const NamespaceId& namespace_id, const std::optional<std::vector<TableId>>& scope_table_ids,
    rpc::RpcContext* rpc, const LeaderEpoch& epoch) {
  auto lock = VERIFY_RESULT(LockDatabase(namespace_id, GetDeadline(rpc), epoch));
  SCHECK(lock.owns_lock(), IllegalState, "No changes are written to CDC tables");
  auto stream = FindInternalStream(lock);
  if (!stream) {
    RETURN_NOT_OK(catalog_manager_.CreateCdcTableInternalStream(namespace_id, epoch));
    stream = FindInternalStream(lock);
    SCHECK_FORMAT(stream, NotFound, "No internal stream for database $0", namespace_id);
  }
  auto& state = lock.state();
  const auto [is_polled, cdc_table_id] = [&stream] {
    auto l = stream->LockForRead();
    return std::pair(l->pb.has_cdc_table_polled_tables(), l->pb.cdc_table_id());
  }();
  if (!is_polled) {
    // What a stream that was polled before can have kept, see DeactivateInternalStream. Its
    // tables start afresh: their rows in cdc_state have not been moved since.
    RETURN_NOT_OK(DeactivateInternalStream(stream, state, epoch));
    RETURN_NOT_OK(ActivateInternalStream(stream, state, epoch));
  } else if (!cdc_table_id.empty()) {
    // Before the stream gets the tables of a slot that RefreshDatabase would refuse below.
    RETURN_NOT_OK(CheckCdcTable(cdc_table_id));
  }
  // Whether or not the slot gets created, the polled tables are brought in line with the slots
  // that exist after this.
  state.slot_ids.reset();

  std::vector<TableId> table_ids;
  if (scope_table_ids) {
    table_ids = *scope_table_ids;
  } else {
    // Before the tables are listed. The tablets of a table that is not listed are yet to be
    // created, and get their barriers when they are.
    RETURN_NOT_OK(SetIncludeNewTables(stream, true, epoch));
    CatalogManager::SharedLock lock(catalog_manager_.mutex_);
    for (const auto& table : catalog_manager_.FindAllTablesForCDCSDK(
             namespace_id, stream->IsTablesWithoutPrimaryKeyAllowed(),
             /* include_catalog_tables= */ false)) {
      table_ids.push_back(table->id());
    }
  }
  RETURN_NOT_OK(EnsureTablesInInternalStream(
      stream, table_ids, /* expected_in_stream= */ false, rpc, epoch));

  auto polled_tables = stream->LockForRead()->pb.cdc_table_polled_tables();
  bool changed = false;
  for (const auto& table_id : table_ids) {
    auto it = std::ranges::find_if(*polled_tables.mutable_tables(), [&table_id](const auto& table) {
      return table.table_id() == table_id;
    });
    if (it == polled_tables.mutable_tables()->end()) {
      // Polled from where its tablets' rows in cdc_state start, which is before the time that the
      // slot is going to start from.
      polled_tables.add_tables()->set_table_id(table_id);
      changed = true;
    } else if (it->has_stop_time()) {
      it->clear_stop_time();
      changed = true;
    }
  }
  // The tables that are polled from here on get the replica identity they have now.
  changed |= VERIFY_RESULT(UpdateReplicaIdentitiesAsOf(
      *stream, master_.clock()->Now(), &polled_tables, /* only_tables_without_any= */ true));
  if (changed) {
    LOG(INFO) << "Tables polled for internal stream " << stream->id()
              << " with the replication slot that is being created: "
              << polled_tables.ShortDebugString();
    RETURN_NOT_OK(PersistPolledTables(stream, polled_tables, epoch));
  }
  // The tablets of these tables are in the registry before the slot gets the time it starts
  // from. Until their pollers have a safe time, they hold back the CDC safe time of the database,
  // which is then below that time.
  RETURN_NOT_OK(RefreshDatabase(lock, /* slot_is_being_created= */ true, epoch));
  return lock;
}

Status CdcsdkManager::ProcessSysCatalogChanges(
    const xrepl::StreamId& stream_id, const cdc::GetChangesResponsePB& resp,
    CoarseTimePoint deadline) {
  if (!FLAGS_TEST_cdcsdk_enable_cdc_table) {
    return Status::OK();
  }
  SCOPED_LEADER_SHARED_LOCK(leader_lock, &catalog_manager_);
  RETURN_NOT_OK(leader_lock.first_failed_status());
  const auto& epoch = leader_lock.epoch();

  auto stream = VERIFY_RESULT(catalog_manager_.GetXReplStreamInfo(stream_id));
  {
    auto stream_lock = stream->LockForRead();
    // Only the poller of an internal stream that has slots is served here.
    if (!stream_lock->pb.cdc_table_internal_stream() ||
        !stream_lock->pb.has_cdc_table_polled_tables()) {
      return Status::OK();
    }
  }
  // Which tables are in a scope follows from these catalog tables. Any change to one of them is
  // taken as a possible change to that, and the tables in scope are read again as of its commit
  // time. A change is not interpreted: that would need the publications each table is in.
  const auto database_oid = VERIFY_RESULT(GetPgsqlDatabaseOid(stream->namespace_id()));
  // Built for the first change only: most responses have none.
  std::optional<std::array<TableId, kPublicationCatalogTableOids.size()>> catalog_table_ids;
  std::set<uint64_t> commit_times;
  for (const auto& record : resp.cdc_sdk_proto_records()) {
    const auto& row = record.row_message();
    const bool is_dml = row.op() == cdc::RowMessage::INSERT ||
                        row.op() == cdc::RowMessage::UPDATE ||
                        row.op() == cdc::RowMessage::DELETE;
    if (!is_dml) {
      continue;
    }
    if (!catalog_table_ids) {
      catalog_table_ids.emplace();
      std::ranges::transform(
          kPublicationCatalogTableOids, catalog_table_ids->begin(),
          [database_oid](uint32_t table_oid) { return GetPgsqlTableId(database_oid, table_oid); });
    }
    if (std::ranges::find(*catalog_table_ids, row.table_id()) != catalog_table_ids->end()) {
      commit_times.insert(row.commit_time());
    }
  }

  // Only a response with such a change waits for the lock of the database, which is held across sys
  // catalog writes and RPCs to tablets. The others must not: the catalog safe time, and with it the
  // CDC safe time of the database, would stand still for as long.
  if (!commit_times.empty()) {
    RETURN_NOT_OK(ApplyCatalogChanges(stream, commit_times, deadline, epoch));
  }
  // The poller asks for the changes that commit after the safe time of this response next, so
  // every change up to it has been through here.
  if (resp.has_safe_hybrid_time() && resp.safe_hybrid_time() > 0) {
    // The registry has every change to the catalog up to this time. Those of this response were
    // applied above. The ones before it were in a response that the poller got, or it would have
    // been sent them again: so they were applied by a call that returned OK, and they were
    // persisted before any time that covers them was handed out, which is what the entry of the
    // stream was computed from if it has one in this leader term.
    std::lock_guard registry_lock(cdc_table_registry_mutex_);
    if (cdc_table_registry_leader_term_ == epoch.leader_term &&
        FindRegistryEntryUnlocked(stream_id)) {
      auto& safe_time =
          cdc_table_catalog_safe_times_.try_emplace(stream_id, HybridTime::kMin).first->second;
      safe_time = std::max(safe_time, HybridTime(resp.safe_hybrid_time()));
    }
  }
  return Status::OK();
}

Status CdcsdkManager::ApplyCatalogChanges(
    const CDCStreamInfoPtr& stream, const std::set<uint64_t>& commit_times,
    CoarseTimePoint deadline, const LeaderEpoch& epoch) {
  const auto lock = VERIFY_RESULT(LockDatabase(stream->namespace_id(), deadline, epoch));
  CdcTablePolledTablesPB polled_tables;
  {
    auto stream_lock = stream->LockForRead();
    // The last slot can have been dropped while this waited for the lock.
    if (!stream_lock->pb.has_cdc_table_polled_tables()) {
      return Status::OK();
    }
    polled_tables = stream_lock->pb.cdc_table_polled_tables();
  }
  // In commit order, and each as of its own commit time. The catalog as of now would do for a
  // single change, but not for a table that entered a scope and left it again since: its changes
  // from in between have to be polled.
  bool changed = false;
  const auto slots = GetSlots(stream->namespace_id());
  for (const auto commit_time : commit_times) {
    // Applied before: the response is a repeat, or came from a second poller of the sys catalog
    // tablet. Applying an older change again would undo the later ones.
    if (commit_time <= polled_tables.catalog_time()) {
      continue;
    }
    VERIFY_RESULT(
        UpdatePolledTablesAsOf(stream, slots, HybridTime(commit_time), epoch, &polled_tables));
    // Also when the change left the tables as they are. The tables are brought in line with the
    // slots as of this time when a slot is dropped, and with the catalog from before a change
    // that did nothing while that slot was there, they would go back to what they were then.
    polled_tables.set_catalog_time(commit_time);
    changed = true;
  }
  if (changed) {
    RETURN_NOT_OK(PersistPolledTables(stream, polled_tables, epoch));
  }
  // Also when nothing changed here. An earlier call can have failed after it persisted the
  // tables, and this one must not return before the registry has them either.
  return RefreshDatabase(lock, /* slot_is_being_created= */ false, epoch);
}

HybridTime CdcsdkManager::CatalogSafeTime(
    const xrepl::StreamId& stream_id, const LeaderEpoch& epoch) const {
  std::lock_guard l(cdc_table_registry_mutex_);
  if (cdc_table_registry_leader_term_ != epoch.leader_term) {
    return HybridTime::kMin;
  }
  const auto it = cdc_table_catalog_safe_times_.find(stream_id);
  return it != cdc_table_catalog_safe_times_.end() ? it->second : HybridTime::kMin;
}

Status CdcsdkManager::UpdateCdcTablePolledTablets(
    const xrepl::StreamId& stream_id, const CdcTablePolledTablesPB& polled_tables,
    const CdcTableSplitReports& split_reports, CdcTablePolledTablets* polled) {
  std::set<TableId> polled_table_ids;
  for (const auto& polled_table : polled_tables.tables()) {
    polled_table_ids.insert(polled_table.table_id());
  }

  if (polled->initialized) {
    // A polled tablet that no longer exists was not handed over to its children, for example
    // because its table was dropped.
    for (const auto& [tablet_id, polled_tablet] : polled->tablets) {
      // The tablets of a table that left are removed below. Once the table has left, the master
      // may delete them, see GetTimeDoneWithHiddenTable.
      const bool is_polled = std::ranges::any_of(
          polled_tablet.table_ids, [&polled_table_ids](const auto& table_id) {
            return polled_table_ids.contains(table_id);
          });
      if (!is_polled) {
        continue;
      }
      auto tablet = catalog_manager_.GetTabletInfo(tablet_id);
      if (!tablet.ok() || (*tablet)->LockForRead()->is_deleted()) {
        LOG(WARNING) << "Polled tablet " << tablet_id << " of stream " << stream_id
                     << " is gone, starting over from the current tablets of its tables";
        polled->initialized = false;
        break;
      }
    }
  }

  if (!polled->initialized) {
    // The tablets are added again below, each polled from its own row in cdc_state. For a tablet
    // whose parent was polled, that row is a copy the master made of the parent's row when the
    // split was registered, so nothing is skipped. The parent may have been polled further since.
    // Its row says how far at least, and its children start from there while it exists (see
    // SplitAncestors). The changes after that are read again.
    polled->tablets.clear();
    polled->tables.clear();
    polled->initialized = true;
  }

  for (const auto& polled_table : polled_tables.tables()) {
    const auto& table_id = polled_table.table_id();
    if (polled->tables.contains(table_id)) {
      continue;
    }
    // The tablets of a table that entered a scope after its stream got it have rows in cdc_state
    // with a checkpoint from before it did. Their pollers read from there, and leave out the
    // changes that committed before it was in a scope.
    std::optional<cdc::CdcTablePollerPositionPB> start_position;
    if (polled_table.has_start_time()) {
      start_position.emplace();
      start_position->set_term(OpId::Invalid().term);
      start_position->set_index(OpId::Invalid().index);
      start_position->set_safe_hybrid_time(polled_table.start_time());
    }
    auto table = catalog_manager_.GetTableInfo(table_id);
    if (table) {
      for (const auto& tablet : VERIFY_RESULT(table->GetTablets())) {
        if (tablet->LockForRead()->is_deleted()) {
          continue;
        }
        // A colocated tablet that is polled for another table already stays as it is.
        auto [it, inserted] = polled->tablets.try_emplace(tablet->id());
        if (inserted) {
          it->second.start_position = start_position;
        }
        it->second.table_ids.insert(table_id);
      }
    } else {
      // Dropped, and nothing of it is left to poll. It leaves once the CDC safe time, which it
      // does not hold back, reaches the time of the drop.
      LOG(WARNING) << "Polled table " << table_id << " of stream " << stream_id << " is gone";
    }
    // Only now: if the tablets could not be had, the next pass tries again.
    polled->tables.insert(table_id);
  }
  // The tables that left. Their pollers have read what was wanted, see RemoveStoppedTables.
  std::erase_if(polled->tables, [&polled_table_ids](const auto& table_id) {
    return !polled_table_ids.contains(table_id);
  });
  std::erase_if(polled->tablets, [&polled_table_ids](auto& tablet) {
    std::erase_if(tablet.second.table_ids, [&polled_table_ids](const auto& table_id) {
      return !polled_table_ids.contains(table_id);
    });
    return tablet.second.table_ids.empty();
  });

  for (const auto& [tablet_id, position] : split_reports) {
    if (!polled->tablets.contains(tablet_id)) {
      continue;
    }

    std::vector<TabletId> children;
    {
      auto parent = VERIFY_RESULT(catalog_manager_.GetTabletInfo(tablet_id));
      auto parent_lock = parent->LockForRead();
      const auto& split_tablet_ids = parent_lock->pb.split_tablet_ids();
      children.assign(split_tablet_ids.begin(), split_tablet_ids.end());
    }
    const bool children_known =
        children.size() == 2 && std::ranges::all_of(children, [this](const auto& child) {
          return catalog_manager_.GetTabletInfo(child).ok();
        });
    if (!children_known) {
      // The tserver repeats the report.
      YB_LOG_EVERY_N_SECS(WARNING, 10)
          << "Tablet " << tablet_id << " of stream " << stream_id
          << " was reported as split, but its children are not known yet: " << AsString(children);
      continue;
    }

    // The parent leaves and both children enter in the same pass, and so in the same registry
    // version. With only one of them polled, or with neither the parent nor the children, the CDC
    // safe time would be computed without part of the key range, and could pass changes that are
    // not in the CDC table.
    LOG(INFO) << "Tablet " << tablet_id << " of stream " << stream_id
              << " has been split. Its children " << AsString(children)
              << " are polled from where its poller stopped: " << position.ShortDebugString();
    const auto table_ids = polled->tablets[tablet_id].table_ids;
    polled->tablets.erase(tablet_id);
    for (const auto& child : children) {
      polled->tablets[child] =
          CdcTablePolledTablets::Tablet{.table_ids = table_ids, .start_position = position};
    }
  }
  return Status::OK();
}

void CdcsdkManager::RefreshCdcTableRegistry(const LeaderEpoch& epoch) {
  TEST_SYNC_POINT("CdcsdkManager::RefreshCdcTableRegistry::Start");
  StartCdcTableRegistry(epoch);

  // Read before the streams: a stream that is in the registry by now and not among them is gone.
  std::map<xrepl::StreamId, NamespaceId> polled_streams;
  {
    std::lock_guard l(cdc_table_registry_mutex_);
    polled_streams = cdc_table_polled_streams_;
  }

  std::set<NamespaceId> namespace_ids;
  for (const auto& stream : GetInternalStreams()) {
    polled_streams.erase(stream->StreamId());
    if (!catalog_manager_.FindNamespaceById(stream->namespace_id()).ok()) {
      // Created while its database was being dropped, so the drop did not take it along.
      LOG(INFO) << "Dropping internal stream " << stream->id() << " of a database that is gone";
      std::vector<CDCStreamInfoPtr> streams_to_drop{stream};
      WARN_NOT_OK(
          catalog_manager_.DropXReplStreams(streams_to_drop, SysCDCStreamEntryPB::DELETING),
          "Failed to drop an internal stream");
      RemoveRegistryEntry(stream->StreamId(), epoch);
      continue;
    }
    namespace_ids.insert(stream->namespace_id());
  }
  for (const auto& [stream_id, _] : polled_streams) {
    RemoveRegistryEntry(stream_id, epoch);
  }
  ForgetDroppedInvalidatedSlots();
  {
    std::lock_guard l(cdc_table_databases_mutex_);
    // References are only taken under this mutex, so nobody can get to one that has no other.
    std::erase_if(cdc_table_databases_, [this](const auto& entry) {
      return entry.second.use_count() == 1 && !catalog_manager_.FindNamespaceById(entry.first).ok();
    });
  }

  // Every database gets its internal stream when it is created. The ones that were created
  // before the changes of databases were written to CDC tables get it below.
  std::set<NamespaceId> running_namespace_ids;
  std::vector<scoped_refptr<NamespaceInfo>> namespaces;
  catalog_manager_.GetAllNamespaces(&namespaces, /* include_only_running_namespaces= */ true);
  for (const auto& ns : namespaces) {
    // yb_system has the slot of LISTEN/NOTIFY, which is consumed by a walsender.
    if (ns->database_type() == YQL_DATABASE_PGSQL && ns->name() != kYbSystemDbName) {
      running_namespace_ids.insert(ns->id());
      namespace_ids.insert(ns->id());
    }
  }

  for (const auto& namespace_id : namespace_ids) {
    const auto lock = TryLockDatabase(namespace_id, epoch);
    if (!lock) {
      VLOG(1) << "Not refreshing database " << namespace_id << ", which is locked";
      continue;
    }
    if (running_namespace_ids.contains(namespace_id) && !FindInternalStream(*lock)) {
      auto stream = catalog_manager_.CreateCdcTableInternalStream(namespace_id, epoch);
      if (!stream.ok()) {
        // The database can have been dropped since. The next pass tries again otherwise.
        LOG(WARNING) << "Failed to create the internal stream of database " << namespace_id << ": "
                     << stream.status();
        continue;
      }
    }
    // Logged there.
    const auto status = RefreshDatabase(*lock, /* slot_is_being_created= */ false, epoch);
    VLOG_IF(1, !status.ok()) << "Failed to refresh database " << namespace_id << ": " << status;
  }
}

void CdcsdkManager::StartCdcTableRegistry(const LeaderEpoch& epoch) {
  {
    std::lock_guard l(cdc_table_registry_mutex_);
    if (cdc_table_registry_leader_term_ == epoch.leader_term) {
      return;
    }
  }
  // Read before the registry mutex: no stream lock is taken with it held. A stream that starts or
  // stops being polled after this gets or loses its entry in the registry that is started here,
  // since whoever does that has been through this function first. The same goes for a slot that is
  // invalidated.
  std::map<xrepl::StreamId, NamespaceId> polled_streams;
  std::unordered_map<xrepl::StreamId, HybridTime> persisted_safe_times;
  for (const auto& stream : GetInternalStreams()) {
    auto l = stream->LockForRead();
    if (!l->pb.has_cdc_table_polled_tables()) {
      continue;
    }
    polled_streams.emplace(stream->StreamId(), l->namespace_id());
    if (l->pb.cdc_table_safe_time() != 0) {
      persisted_safe_times.emplace(stream->StreamId(), HybridTime(l->pb.cdc_table_safe_time()));
    }
  }
  auto invalidated_slots = GetInvalidatedSlots();

  std::lock_guard l(cdc_table_registry_mutex_);
  if (cdc_table_registry_leader_term_ == epoch.leader_term) {
    return;
  }
  cdc_table_registry_leader_term_ = epoch.leader_term;
  // What an earlier leader term of this master left does not hold for what another master has
  // done since.
  cdc_table_registry_.clear_streams();
  cdc_table_registry_.clear_unloaded_stream_ids();
  cdc_table_sys_catalog_pollers_.Clear();
  cdc_table_catalog_safe_times_.clear();
  cdc_safe_time_metrics_.clear();
  cdc_table_refresh_failures_.clear();
  cdc_table_split_reports_.clear();
  cdc_table_restart_times_.clear();
  cdc_table_invalidated_slots_ = std::move(invalidated_slots);
  for (auto& [_, slot] : cdc_table_invalidated_slots_) {
    slot.announced_at = MonoTime::Now();
  }
  cdc_table_max_fence_sent_ = MonoDelta::kZero;
  for (const auto& [stream_id, _] : polled_streams) {
    cdc_table_registry_.add_unloaded_stream_ids(stream_id.ToString());
  }
  cdc_table_polled_streams_ = std::move(polled_streams);
  // Each persisted time was a CDC safe time, and the changes up to it are in the CDC table for
  // good.
  cdc_safe_times_ = std::move(persisted_safe_times);
  RegistryChangedUnlocked(epoch.leader_term);
  LOG(INFO) << "New CDC table poller registry in leader term " << epoch.leader_term << ": "
            << cdc_table_registry_.ShortDebugString();
}

Status CdcsdkManager::RefreshDatabase(
    const CdcTableLock& lock, bool slot_is_being_created, const LeaderEpoch& epoch) {
  SCHECK(lock.owns_lock(), IllegalState, "The database is not locked");
  StartCdcTableRegistry(epoch);
  const auto stream = FindInternalStream(lock);
  if (!stream) {
    return Status::OK();
  }
  auto namespace_id = lock.namespace_id();
  TEST_SYNC_POINT_CALLBACK("CdcsdkManager::RefreshDatabase::Locked", &namespace_id);
  auto& state = lock.state();
  // If it fails, the slots keep the changes until a later pass counts them out.
  WARN_NOT_OK(
      FenceInvalidatedSlots(namespace_id, epoch),
      Format("Failed to count out the invalidated slots of internal stream $0", stream->id()));
  const auto slots = GetSlots(namespace_id);
  if (slots.empty() && !slot_is_being_created) {
    // Also when the stream is not polled: it can have kept tables from when it was.
    const auto status = DeactivateInternalStream(stream, state, epoch);
    if (!status.ok()) {
      LOG(WARNING) << "Failed to give up what internal stream " << stream->id()
                   << " has without replication slots: " << status;
      return status;
    }
    SendCdcTableGcBoundWithoutSlots(stream, state, epoch);
    if (state.metrics) {
      state.metrics->gc_bound_lag_ms->set_value(0);
      state.metrics->oldest_unread_change_age_ms->set_value(0);
    }
    return Status::OK();
  }

  RETURN_NOT_OK(RefreshRegistryEntry(stream, state, epoch));
  if (slot_is_being_created) {
    return Status::OK();
  }
  const auto changed = ReconcilePolledTables(stream, slots, state, epoch);
  if (!changed.ok()) {
    LOG(WARNING) << "Failed to bring the polled tables of internal stream " << stream->id()
                 << " in line with its replication slots: " << changed.status();
    return Status::OK();
  }
  if (*changed) {
    RETURN_NOT_OK(RefreshRegistryEntry(stream, state, epoch));
  }
  WARN_NOT_OK(
      MaintainInternalStream(stream, slots, state, epoch),
      Format("Failed to maintain internal stream $0", stream->id()));
  return Status::OK();
}

Result<bool> CdcsdkManager::ReconcilePolledTables(
    const CDCStreamInfoPtr& stream, const std::vector<SlotScope>& slots, DatabaseState& state,
    const LeaderEpoch& epoch) {
  auto polled_tables = stream->LockForRead()->pb.cdc_table_polled_tables();
  bool changed = false;
  std::set<xrepl::StreamId> slot_ids;
  bool take_new_tables = false;
  for (const auto& slot : slots) {
    slot_ids.insert(slot.slot_id);
    take_new_tables |= slot.takes_new_tables;
  }
  const bool slots_changed = state.slot_ids != slot_ids;
  if (slots_changed) {
    // A slot was created or dropped, or this is the first pass of this master leader. A table
    // that the slots which are left do not have in their scope is polled no further than the
    // changes to the catalog have been applied: nothing reads its changes after that.
    LOG(INFO) << "Replication slots of internal stream " << stream->id() << ": "
              << AsString(slot_ids);
    changed |= VERIFY_RESULT(UpdatePolledTablesAsOf(
        stream, slots, HybridTime(polled_tables.catalog_time()), epoch, &polled_tables));
  }
  RETURN_NOT_OK(SetIncludeNewTables(stream, take_new_tables, epoch));
  changed |= RemoveStoppedTables(*stream, &polled_tables);
  if (changed) {
    RETURN_NOT_OK(PersistPolledTables(stream, polled_tables, epoch));
  }
  // Only now: a later pass does the above again if it failed.
  if (slots_changed) {
    state.slot_ids = std::move(slot_ids);
  }
  return changed;
}

Status CdcsdkManager::MaintainInternalStream(
    const CDCStreamInfoPtr& stream, const std::vector<SlotScope>& slots, DatabaseState& state,
    const LeaderEpoch& epoch) {
  auto [polled_tables, cdc_table_id] = [&stream] {
    auto l = stream->LockForRead();
    return std::pair(l->pb.cdc_table_polled_tables(), l->pb.cdc_table_id());
  }();
  const auto& stream_id = stream->StreamId();
  auto slowest_slot_id = xrepl::StreamId::Nil();
  // On every pass, since a walsender moves the restart time of its slot as its client confirms
  // changes. Under the lock of the database, which the creation of a slot also takes, so the
  // restart time of the stream cannot pass a slot that is being created.
  // If it fails, the stream retains more than it has to until a later pass does it.
  const auto restart_time = catalog_manager_.UpdateCdcTableInternalSlotEntry(
      stream_id, std::vector<xrepl::StreamId>(state.slot_ids->begin(), state.slot_ids->end()),
      /* initial_restart_time= */ std::nullopt, &slowest_slot_id);
  WARN_NOT_OK(
      restart_time, Format("Failed to update the slot entry of internal stream $0", stream->id()));
  // Invalid when no slot has an entry.
  if (restart_time.ok() && restart_time->is_valid()) {
    SendCdcTableGcBound(cdc_table_id, *restart_time, state, epoch);
    if (state.slowest_slot_id != slowest_slot_id) {
      LOG(INFO) << "Replication slot " << slowest_slot_id << " holds the restart time of "
                << "internal stream " << stream_id << " at " << *restart_time;
      state.slowest_slot_id = slowest_slot_id;
    }
    GetDatabaseMetrics(stream->namespace_id(), state)
        .gc_bound_lag_ms->set_value(AgeMs(*restart_time, master_.clock()->Now()));
    std::lock_guard l(cdc_table_registry_mutex_);
    if (cdc_table_registry_leader_term_ == epoch.leader_term &&
        cdc_table_polled_streams_.contains(stream_id)) {
      cdc_table_restart_times_[stream_id] = {cdc_table_id, *restart_time};
    }
  }
  // Before what can fail below: a slot that is too far behind must not outlast that.
  WARN_NOT_OK(
      InvalidateSlotsFarBehind(stream, cdc_table_id, slots, state, epoch),
      Format("Failed to look for slots of internal stream $0 to invalidate", stream_id));
  RETURN_NOT_OK(ReleaseUnneededTables(stream, slots, polled_tables, state, epoch));
  return ReconcileHistoryRetention(stream, &polled_tables, state, epoch);
}

Status CdcsdkManager::RefreshRegistryEntry(
    const CDCStreamInfoPtr& stream, DatabaseState& state, const LeaderEpoch& epoch) {
  bool cdc_table_is_wrong = false;
  const auto status = DoRefreshRegistryEntry(stream, state, epoch, &cdc_table_is_wrong);
  RecordRefreshResult(*stream, status, cdc_table_is_wrong, epoch);
  return status;
}

Status CdcsdkManager::DoRefreshRegistryEntry(
    const CDCStreamInfoPtr& stream, DatabaseState& state, const LeaderEpoch& epoch,
    bool* cdc_table_is_wrong) {
  const auto& stream_id = stream->StreamId();
  if (!stream->LockForRead()->pb.has_cdc_table_polled_tables()) {
    // Not expected: PrepareReplicationSlot makes the stream polled before a slot exists.
    LOG(WARNING) << "Internal stream " << stream_id << " has replication slots and is not polled";
    RETURN_NOT_OK(ActivateInternalStream(stream, state, epoch));
  }
  auto [polled_tables, cdc_table_id] = [&stream] {
    auto l = stream->LockForRead();
    return std::pair(l->pb.cdc_table_polled_tables(), l->pb.cdc_table_id());
  }();

  // Before anything else that can fail: the CDC safe time has to be held for as long as this does.
  *cdc_table_is_wrong = true;
  const bool persist_cdc_table_id = cdc_table_id.empty();
  if (persist_cdc_table_id) {
    // Polled since before the id was persisted.
    cdc_table_id = VERIFY_RESULT(FindCdcTableId(*stream));
  }
  RETURN_NOT_OK(CheckCdcTable(cdc_table_id));
  *cdc_table_is_wrong = false;

  SCHECK_NE(
      FLAGS_TEST_cdcsdk_fail_cdc_table_refresh_of_database,
      VERIFY_RESULT(GetPgsqlDatabaseOid(stream->namespace_id())), InternalError,
      "TEST_cdcsdk_fail_cdc_table_refresh_of_database");

  // None is without one unless it was persisted before the tables had them.
  if (VERIFY_RESULT(UpdateReplicaIdentitiesAsOf(
          *stream, HybridTime(polled_tables.catalog_time()), &polled_tables,
          /* only_tables_without_any= */ true)) ||
      persist_cdc_table_id) {
    RETURN_NOT_OK(PersistPolledTables(stream, polled_tables, epoch, cdc_table_id));
  }

  CdcTableSplitReports split_reports;
  {
    std::lock_guard l(cdc_table_registry_mutex_);
    if (const auto it = cdc_table_split_reports_.find(stream_id);
        it != cdc_table_split_reports_.end()) {
      split_reports = std::move(it->second);
      cdc_table_split_reports_.erase(it);
    }
  }
  auto& polled = state.polled_tablets;
  RETURN_NOT_OK(UpdateCdcTablePolledTablets(stream_id, polled_tables, split_reports, &polled));

  cdc::CdcTableStreamEntryPB entry;
  entry.set_stream_id(stream->id());
  entry.set_namespace_id(stream->namespace_id());
  entry.set_cdc_table_id(cdc_table_id);
  // The stream has the catalog tables for as long as it is polled, see ActivateInternalStream.
  entry.set_poll_sys_catalog(true);
  std::map<TableId, cdc::CdcTablePolledTableInfoPB*> polled_table_infos;
  for (const auto& polled_table : polled_tables.tables()) {
    entry.add_published_table_ids(polled_table.table_id());
    auto* info = entry.add_polled_tables();
    info->set_table_id(polled_table.table_id());
    *info->mutable_replica_identities() = polled_table.replica_identities();
    polled_table_infos.emplace(polled_table.table_id(), info);
  }
  for (const auto& [tablet_id, tablet] : polled.tablets) {
    entry.add_tablet_ids(tablet_id);
    for (const auto& table_id : tablet.table_ids) {
      if (const auto info_it = polled_table_infos.find(table_id);
          info_it != polled_table_infos.end()) {
        info_it->second->add_tablet_ids(tablet_id);
      }
    }
    const auto split_ancestors = SplitAncestors(tablet_id);
    if (!tablet.start_position && split_ancestors.empty()) {
      continue;
    }
    auto* tablet_start = entry.add_tablet_starts();
    tablet_start->set_tablet_id(tablet_id);
    if (tablet.start_position) {
      *tablet_start->mutable_position() = *tablet.start_position;
    }
    for (const auto& ancestor : split_ancestors) {
      tablet_start->add_split_ancestor_tablet_ids(ancestor);
    }
  }
  PublishRegistryEntry(std::move(entry), epoch);
  return Status::OK();
}

const cdc::CdcTableStreamEntryPB* CdcsdkManager::FindRegistryEntryUnlocked(
    const xrepl::StreamId& stream_id) const {
  const auto it = std::ranges::find(
      cdc_table_registry_.streams(), stream_id.ToString(),
      [](const auto& entry) { return entry.stream_id(); });
  return it != cdc_table_registry_.streams().end() ? &*it : nullptr;
}

void CdcsdkManager::RegistryChangedUnlocked(int64_t leader_term) {
  // An empty registry keeps version 0, which is what a tserver without pollers reports.
  const bool is_empty = cdc_table_registry_.streams().empty() &&
                        cdc_table_registry_.unloaded_stream_ids().empty();
  cdc_table_registry_.set_version(is_empty ? 0 : NextCdcTableRegistryVersion(leader_term));
}

void CdcsdkManager::PublishRegistryEntry(
    cdc::CdcTableStreamEntryPB entry, const LeaderEpoch& epoch) {
  const auto stream_id = CHECK_RESULT(xrepl::StreamId::FromString(entry.stream_id()));
  const auto candidates = GetSysCatalogPollerCandidates(catalog_manager_, *master_.ts_manager());
  std::lock_guard l(cdc_table_registry_mutex_);
  if (cdc_table_registry_leader_term_ != epoch.leader_term) {
    return;
  }
  cdc_table_polled_streams_[stream_id] = entry.namespace_id();
  entry.set_sys_catalog_poller_ts_uuid(
      cdc_table_sys_catalog_pollers_.Choose(stream_id, candidates, MonoTime::Now()));
  auto* streams = cdc_table_registry_.mutable_streams();
  const auto it = std::ranges::find(
      *streams, entry.stream_id(), [](const auto& stream) { return stream.stream_id(); });
  if (it != streams->end() && it->SerializeAsString() == entry.SerializeAsString()) {
    return;
  }
  auto* unloaded = cdc_table_registry_.mutable_unloaded_stream_ids();
  unloaded->erase(std::remove(unloaded->begin(), unloaded->end(), entry.stream_id()),
                  unloaded->end());
  auto& published = it != streams->end() ? *it : *streams->Add();
  published = std::move(entry);
  RegistryChangedUnlocked(epoch.leader_term);
  LOG(INFO) << "CDC table poller registry version " << cdc_table_registry_.version()
            << " has a new entry: " << published.ShortDebugString();
}

void CdcsdkManager::RemoveRegistryEntry(
    const xrepl::StreamId& stream_id, const LeaderEpoch& epoch) {
  std::lock_guard l(cdc_table_registry_mutex_);
  if (cdc_table_registry_leader_term_ != epoch.leader_term) {
    return;
  }
  cdc_table_refresh_failures_.erase(stream_id);
  if (cdc_table_polled_streams_.erase(stream_id) == 0) {
    return;
  }
  cdc_table_sys_catalog_pollers_.Remove(stream_id);
  cdc_table_catalog_safe_times_.erase(stream_id);
  cdc_table_split_reports_.erase(stream_id);
  cdc_table_restart_times_.erase(stream_id);
  cdc_safe_times_.erase(stream_id);
  const auto id = stream_id.ToString();
  auto* streams = cdc_table_registry_.mutable_streams();
  streams->erase(
      std::remove_if(
          streams->begin(), streams->end(),
          [&id](const auto& stream) { return stream.stream_id() == id; }),
      streams->end());
  auto* unloaded = cdc_table_registry_.mutable_unloaded_stream_ids();
  unloaded->erase(std::remove(unloaded->begin(), unloaded->end(), id), unloaded->end());
  RegistryChangedUnlocked(epoch.leader_term);
  LOG(INFO) << "CDC table poller registry version " << cdc_table_registry_.version()
            << " is without internal stream " << stream_id;
}

void CdcsdkManager::RecordRefreshResult(
    const CDCStreamInfo& stream, const Status& status, bool cdc_table_is_wrong,
    const LeaderEpoch& epoch) {
  const auto& stream_id = stream.StreamId();
  const auto namespace_id = stream.namespace_id();
  const bool is_polled = stream.LockForRead()->pb.has_cdc_table_polled_tables();
  if (!status.ok()) {
    IncrementCounter(metric_refresh_failures_);
  }

  std::lock_guard l(cdc_table_registry_mutex_);
  if (cdc_table_registry_leader_term_ != epoch.leader_term) {
    return;
  }
  if (status.ok()) {
    const auto it = cdc_table_refresh_failures_.find(stream_id);
    if (it != cdc_table_refresh_failures_.end()) {
      LOG(INFO) << "Refreshed the registry entry of internal stream " << stream_id << " after "
                << it->second.failures_in_a_row << " failures";
      cdc_table_refresh_failures_.erase(it);
    }
    return;
  }
  if (is_polled && cdc_table_polled_streams_.try_emplace(stream_id, namespace_id).second) {
    cdc_table_registry_.add_unloaded_stream_ids(stream_id.ToString());
    RegistryChangedUnlocked(epoch.leader_term);
  }
  auto [it, inserted] = cdc_table_refresh_failures_.try_emplace(stream_id);
  auto& failure = it->second;
  if (inserted) {
    failure.namespace_id = namespace_id;
    failure.since = MonoTime::Now();
  }
  failure.error = status;
  failure.cdc_table_is_wrong = cdc_table_is_wrong;
  // It is tried again on every pass.
  constexpr int kFailuresPerLog = 60;
  if (failure.failures_in_a_row++ % kFailuresPerLog == 0) {
    LOG(WARNING) << "Failed to refresh the registry entry of internal stream " << stream_id
                 << " of database " << namespace_id << ", " << failure.failures_in_a_row
                 << " times in a row"
                 << (cdc_table_is_wrong ? ". Its CDC safe time is held" : "") << ": " << status;
  }
}

void CdcsdkManager::SysCatalogPolled(
    const xrepl::StreamId& stream_id, const std::string& ts_uuid) {
  if (!FLAGS_TEST_cdcsdk_enable_cdc_table) {
    return;
  }
  const auto leader_term = catalog_manager_.GetLeaderEpochInternal().leader_term;
  std::lock_guard l(cdc_table_registry_mutex_);
  if (cdc_table_registry_leader_term_ == leader_term) {
    cdc_table_sys_catalog_pollers_.RequestReceived(stream_id, ts_uuid, MonoTime::Now());
  }
}

void CdcsdkManager::MoveSysCatalogPollers(const LeaderEpoch& epoch) {
  const auto candidates = GetSysCatalogPollerCandidates(catalog_manager_, *master_.ts_manager());
  std::lock_guard l(cdc_table_registry_mutex_);
  if (cdc_table_registry_leader_term_ != epoch.leader_term) {
    return;
  }
  bool changed = false;
  for (auto& entry : *cdc_table_registry_.mutable_streams()) {
    const auto stream_id = CHECK_RESULT(xrepl::StreamId::FromString(entry.stream_id()));
    const auto failure_it = cdc_table_refresh_failures_.find(stream_id);
    if (failure_it != cdc_table_refresh_failures_.end() && failure_it->second.cdc_table_is_wrong) {
      continue;
    }
    auto ts_uuid = cdc_table_sys_catalog_pollers_.Choose(stream_id, candidates, MonoTime::Now());
    if (ts_uuid == entry.sys_catalog_poller_ts_uuid()) {
      continue;
    }
    LOG(INFO) << "The sys catalog tablet is polled for internal stream " << stream_id
              << " by tserver " << ts_uuid << " from here on, before by "
              << (entry.sys_catalog_poller_ts_uuid().empty() ? "none"
                                                             : entry.sys_catalog_poller_ts_uuid());
    entry.set_sys_catalog_poller_ts_uuid(std::move(ts_uuid));
    changed = true;
  }
  if (changed) {
    RegistryChangedUnlocked(epoch.leader_term);
  }
}

void CdcsdkManager::RunSafeTimeTask(const LeaderEpoch& epoch) {
  if (!FLAGS_TEST_cdcsdk_enable_cdc_table) {
    return;
  }
  if (!FLAGS_TEST_cdcsdk_skip_cdc_table_registry_refresh) {
    StartCdcTableRegistry(epoch);
    MoveSysCatalogPollers(epoch);
  }
  ComputeCdcSafeTimes(epoch);
  PersistCdcSafeTimes(epoch);
}

void CdcsdkManager::ComputeCdcSafeTimes(const LeaderEpoch& epoch) {
  TSDescriptorVector live_descriptors;
  master_.ts_manager()->GetAllLiveDescriptors(&live_descriptors);
  std::unordered_set<std::string> live_tservers;
  for (const auto& ts : live_descriptors) {
    live_tservers.insert(ts->permanent_uuid());
  }

  std::lock_guard l(cdc_table_registry_mutex_);
  if (cdc_table_registry_leader_term_ != epoch.leader_term ||
      cdc_table_safe_time_tracker_leader_term_ != epoch.leader_term) {
    return;
  }
  cdc_table_safe_time_tracker_.RemoveTservers(
      [&live_tservers](const std::string& ts_uuid) { return live_tservers.contains(ts_uuid); });
  std::erase_if(cdc_table_oldest_unread_times_, [&live_tservers](const auto& entry) {
    return !live_tservers.contains(entry.first);
  });
  UpdateCdcSafeTimesUnlocked(epoch.leader_term);
  if (cdc_safe_times_sent_leader_term_ == epoch.leader_term) {
    return;
  }
  for (const auto& ts_uuid : live_tservers) {
    if (!cdc_table_safe_time_tracker_.HasReportOf(ts_uuid)) {
      return;
    }
  }
  // Each was a CDC safe time, handed out by an earlier leader.
  const auto handed_out = cdc_table_safe_time_tracker_.MaxHandedOutSafeTimes();
  for (const auto& [stream_id, namespace_id] : cdc_table_polled_streams_) {
    const auto handed_out_it = handed_out.find(namespace_id);
    if (handed_out_it == handed_out.end()) {
      continue;
    }
    auto [it, inserted] = cdc_safe_times_.try_emplace(stream_id, handed_out_it->second);
    if (!inserted && it->second < handed_out_it->second) {
      it->second = handed_out_it->second;
    }
  }
  LOG(INFO) << "Sending the CDC safe times to the tservers in leader term " << epoch.leader_term;
  cdc_safe_times_sent_leader_term_ = epoch.leader_term;
}

void CdcsdkManager::UpdateCdcSafeTimesUnlocked(int64_t leader_term) {
  if (cdc_table_registry_leader_term_ != leader_term ||
      cdc_table_safe_time_tracker_leader_term_ != leader_term) {
    return;
  }
  cdc_safe_times_computed_at_ = MonoTime::Now();
  // Under the registry mutex, which every report is taken with: the registry is at least as new
  // as the reports, see CdcTableSafeTimeTracker::Compute.
  const auto computed = cdc_table_safe_time_tracker_.Compute(cdc_table_registry_);

  for (const auto& [stream_id, safe_time] : computed) {
    const auto failure_it = cdc_table_refresh_failures_.find(stream_id);
    if (failure_it != cdc_table_refresh_failures_.end() && failure_it->second.cdc_table_is_wrong) {
      continue;
    }
    // Never goes back in a leader term. A safe time from an older report can be below the last
    // one, and both are lower bounds.
    auto [it, inserted] = cdc_safe_times_.try_emplace(stream_id, safe_time);
    if (!inserted && it->second < safe_time) {
      it->second = safe_time;
    }
    VLOG(2) << "CDC safe time of internal stream " << stream_id << ": " << it->second;
  }
  UpdateCdcSafeTimeMetricsUnlocked();
}

void CdcsdkManager::UpdateCdcSafeTimeMetricsUnlocked() {
  const auto max_reported = cdc_table_safe_time_tracker_.MaxReportedSafeTimes();
  const auto now_micros = static_cast<uint64_t>(GetCurrentTimeMicros());
  std::unordered_set<NamespaceId> polled_namespace_ids;
  for (const auto& [stream_id, namespace_id] : cdc_table_polled_streams_) {
    polled_namespace_ids.insert(namespace_id);
    const auto safe_time = FindWithDefault(cdc_safe_times_, stream_id, HybridTime::kInvalid);
    auto max_safe_time = FindWithDefault(max_reported, stream_id, HybridTime::kInvalid);
    // The CDC safe time never goes back in a leader term, and the reports can.
    if (!safe_time.is_special() && !max_safe_time.is_special()) {
      max_safe_time = std::max(max_safe_time, safe_time);
    }
    auto& metrics = cdc_safe_time_metrics_[namespace_id];
    if (!metrics) {
      metrics = std::make_unique<xcluster::XClusterConsumerClusterMetrics>(
          master_.metric_registry(), xcluster::SafeTimeMetricsKind::kCdcTable, namespace_id);
    }
    // 0 while the database has no CDC safe time.
    metrics->Set(xcluster::ComputeSafeTimeLagAndSkew(safe_time, max_safe_time, now_micros)
                     .value_or(xcluster::SafeTimeLagAndSkew{}));
  }
  std::erase_if(cdc_safe_time_metrics_, [&polled_namespace_ids](const auto& entry) {
    return !polled_namespace_ids.contains(entry.first);
  });
}

xcluster::XClusterConsumerClusterMetrics* CdcsdkManager::TEST_GetCdcSafeTimeMetrics(
    const NamespaceId& namespace_id) const {
  std::lock_guard l(cdc_table_registry_mutex_);
  const auto it = cdc_safe_time_metrics_.find(namespace_id);
  return it != cdc_safe_time_metrics_.end() ? it->second.get() : nullptr;
}

void CdcsdkManager::ClearCdcSafeTimeMetrics() {
  std::lock_guard l(cdc_table_registry_mutex_);
  cdc_safe_time_metrics_.clear();
}

void CdcsdkManager::PersistCdcSafeTimes(const LeaderEpoch& epoch) {
  const auto now = MonoTime::Now();
  if (cdc_safe_times_persisted_at_ &&
      now - cdc_safe_times_persisted_at_ <
          MonoDelta::FromSeconds(FLAGS_cdc_table_safe_time_persist_interval_secs)) {
    return;
  }

  std::unordered_map<xrepl::StreamId, HybridTime> safe_times;
  {
    std::lock_guard l(cdc_table_registry_mutex_);
    if (cdc_table_registry_leader_term_ != epoch.leader_term) {
      return;
    }
    safe_times = cdc_safe_times_;
  }
  cdc_safe_times_persisted_at_ = now;
  for (const auto& stream : GetInternalStreams()) {
    const auto it = safe_times.find(stream->StreamId());
    if (it == safe_times.end()) {
      continue;
    }
    auto l = stream->LockForWrite();
    if (l->pb.state() != SysCDCStreamEntryPB::ACTIVE ||
        l->pb.cdc_table_safe_time() >= it->second.ToUint64()) {
      continue;
    }
    l.mutable_data()->pb.set_cdc_table_safe_time(it->second.ToUint64());
    const auto status = sys_catalog_.Upsert(epoch, stream);
    if (!status.ok()) {
      LOG(WARNING) << "Failed to persist the CDC safe time of internal stream " << stream->id()
                   << ": " << status;
      continue;
    }
    l.Commit();
  }
}

void CdcsdkManager::SendCdcTableGcBoundWithoutSlots(
    const CDCStreamInfoPtr& stream, DatabaseState& state, const LeaderEpoch& epoch) {
  HybridTime gc_time;
  {
    auto l = stream->LockForRead();
    if (!l->pb.has_cdc_table_gc_time()) {
      return;
    }
    gc_time = HybridTime(l->pb.cdc_table_gc_time());
  }
  if (state.unpolled_cdc_table_id.empty()) {
    auto found = FindCdcTableId(*stream);
    if (!found.ok()) {
      YB_LOG_EVERY_N_SECS(WARNING, 300)
          << "No CDC table garbage collection bound for internal stream " << stream->id() << ": "
          << found.status();
      return;
    }
    state.unpolled_cdc_table_id = std::move(*found);
  }
  SendCdcTableGcBound(state.unpolled_cdc_table_id, gc_time, state, epoch);
}

void CdcsdkManager::SendCdcTableGcBound(
    const TableId& cdc_table_id, HybridTime gc_time, DatabaseState& state,
    const LeaderEpoch& epoch) {
  if (!FLAGS_cdc_table_gc_enabled) {
    return;
  }
  const auto delta_ms = FLAGS_TEST_cdc_table_gc_bound_offset_ms -
                        static_cast<int64_t>(FLAGS_cdc_table_gc_retention_ms);
  if (gc_time.is_special() ||
      static_cast<int64_t>(gc_time.GetPhysicalValueMicros()) +
              delta_ms * MonoTime::kMicrosecondsPerMillisecond <= 0) {
    return;
  }
  const auto bound = gc_time.AddMilliseconds(delta_ms);
  const auto now = CoarseMonoClock::now();
  if (state.gc_bound_table_id == cdc_table_id && state.gc_bound_sent.is_valid() &&
      bound < state.gc_bound_sent.AddMilliseconds(
                  static_cast<int64_t>(FLAGS_cdc_table_gc_interval_ms)) &&
      now < state.gc_bound_sent_at + kCdcTableGcResendInterval) {
    return;
  }
  const auto table = catalog_manager_.GetTableInfo(cdc_table_id);
  if (!table) {
    return;
  }
  auto tablets = table->GetTablets();
  if (!tablets.ok()) {
    YB_LOG_EVERY_N_SECS(WARNING, 60) << "No CDC table garbage collection bound sent to table "
                                     << cdc_table_id << ": " << tablets.status();
    return;
  }
  // A tablet that misses this bound gets the next one, or this one again. A new tablet of a
  // split gets the bound of its parent with its metadata, see
  // RaftGroupMetadata::CreateSplitChildMetadata.
  for (const auto& tablet : *tablets) {
    auto task = std::make_shared<AsyncSetCdcTableGcBound>(
        &master_, catalog_manager_.AsyncTaskPool(), tablet, epoch, bound);
    table->AddTask(task);
    WARN_NOT_OK(
        catalog_manager_.ScheduleTask(task),
        Format("Failed to send CDC table garbage collection bound to tablet $0", tablet->id()));
  }
  VLOG(1) << "CDC table garbage collection bound of table " << cdc_table_id << ": " << bound;
  state.gc_bound_table_id = cdc_table_id;
  state.gc_bound_sent = bound;
  state.gc_bound_sent_at = now;
}

Status CdcsdkManager::InvalidateSlots(
    const NamespaceId& namespace_id, const std::optional<xrepl::StreamId>& slot_id,
    const std::string& reason, CoarseTimePoint deadline, const LeaderEpoch& epoch) {
  const auto lock = VERIFY_RESULT(LockDatabase(namespace_id, deadline, epoch));
  SCHECK(lock.owns_lock(), IllegalState, "No changes are written to CDC tables");
  // Before a slot is marked: a registry that starts later could have read the slots before that.
  StartCdcTableRegistry(epoch);
  return DoInvalidateSlots(namespace_id, slot_id, reason, lock.state(), epoch);
}

Status CdcsdkManager::DoInvalidateSlots(
    const NamespaceId& namespace_id, const std::optional<xrepl::StreamId>& slot_id,
    const std::string& reason, DatabaseState& state, const LeaderEpoch& epoch) {
  SCHECK(
      FLAGS_enable_cdc_table_slot_invalidation, IllegalState,
      "Replication slots can be invalidated only once the upgrade is finalized");
  std::vector<CDCStreamInfoPtr> slots;
  {
    CatalogManager::SharedLock lock(catalog_manager_.mutex_);
    for (const auto& [stream_id, stream] : catalog_manager_.cdc_stream_map_) {
      if (slot_id && *slot_id != stream_id) {
        continue;
      }
      auto l = stream->LockForRead();
      if (l->pb.cdc_table_user_slot() && l->namespace_id() == namespace_id &&
          !l->started_deleting()) {
        slots.push_back(stream);
      }
    }
  }
  SCHECK_FORMAT(
      !slot_id || !slots.empty(), NotFound,
      "Replication slot $0 of database $1 is not streamed from a CDC table", slot_id, namespace_id);

  for (const auto& slot : slots) {
    {
      auto l = slot->LockForWrite();
      if (l->started_deleting() || l->pb.has_cdc_table_invalidated_time()) {
        continue;
      }
      auto& pb = l.mutable_data()->pb;
      pb.set_cdc_table_invalidated_time(master_.clock()->Now().ToUint64());
      pb.set_cdc_table_invalidation_reason(reason);
      RETURN_NOT_OK(sys_catalog_.Upsert(epoch, slot));
      l.Commit();
    }
    LOG(WARNING) << "Replication slot " << slot->id() << " of database " << namespace_id
                 << " has been invalidated: " << reason;
    GetDatabaseMetrics(namespace_id, state).slots_invalidated->Increment();
    std::lock_guard l(cdc_table_registry_mutex_);
    if (cdc_table_registry_leader_term_ == epoch.leader_term) {
      cdc_table_invalidated_slots_.try_emplace(
          slot->StreamId(), InvalidatedSlot{
                                .namespace_id = namespace_id,
                                .reason = reason,
                                .announced_at = MonoTime::Now()});
    }
  }
  return Status::OK();
}

Status CdcsdkManager::FenceInvalidatedSlots(
    const NamespaceId& namespace_id, const LeaderEpoch& epoch) {
  std::vector<xrepl::StreamId> fenced;
  {
    std::lock_guard l(cdc_table_registry_mutex_);
    if (cdc_table_registry_leader_term_ != epoch.leader_term) {
      return Status::OK();
    }
    const auto fence = std::max(
        cdc_table_max_fence_sent_,
        MonoDelta::FromMilliseconds(FLAGS_cdc_table_slot_invalidation_fence_ms));
    const auto now = MonoTime::Now();
    for (const auto& [slot_id, slot] : cdc_table_invalidated_slots_) {
      if (slot.namespace_id == namespace_id && now - slot.announced_at >= fence) {
        fenced.push_back(slot_id);
      }
    }
  }
  for (const auto& slot_id : fenced) {
    const auto slot = catalog_manager_.GetXReplStreamInfo(slot_id);
    if (!slot.ok()) {
      // Dropped since.
      continue;
    }
    if ((*slot)->LockForRead()->pb.cdc_table_invalidation_fenced()) {
      continue;
    }
    auto l = (*slot)->LockForWrite();
    if (l->started_deleting()) {
      continue;
    }
    // Persisted, so that a new master leader does not have the tables of the slot polled again, or
    // a stream that was deactivated since activated for it.
    l.mutable_data()->pb.set_cdc_table_invalidation_fenced(true);
    RETURN_NOT_OK(sys_catalog_.Upsert(epoch, *slot));
    l.Commit();
    LOG(INFO) << "Invalidated replication slot " << slot_id << " of database " << namespace_id
              << " no longer keeps changes in the CDC table";
  }
  return Status::OK();
}

Status CdcsdkManager::InvalidateSlotsFarBehind(
    const CDCStreamInfoPtr& stream, const TableId& cdc_table_id,
    const std::vector<SlotScope>& slots, DatabaseState& state, const LeaderEpoch& epoch) {
  const auto max_retention = MonoDelta::FromSeconds(FLAGS_cdc_table_max_slot_retention_secs);
  const auto now = master_.clock()->Now();

  // The latest of the changes that are past the retention: every slot with a restart time below it
  // has yet to read it.
  HybridTime unread_time = HybridTime::kMin;
  if (FLAGS_enable_cdc_table_slot_invalidation && max_retention > MonoDelta::kZero) {
    std::lock_guard l(cdc_table_registry_mutex_);
    const auto safe_time = cdc_safe_times_.find(stream->StreamId());
    for (const auto& [_, unread_times] : cdc_table_oldest_unread_times_) {
      const auto it = unread_times.find(cdc_table_id);
      // No slot can have read a change from above the CDC safe time.
      if (it != unread_times.end() && safe_time != cdc_safe_times_.end() &&
          it->second < safe_time->second && now.PhysicalDiff(it->second) > max_retention) {
        unread_time = std::max(unread_time, it->second);
      }
    }
  }

  std::map<xrepl::StreamId, MonoTime> far_behind;
  if (unread_time != HybridTime::kMin) {
    for (const auto& slot : slots) {
      const auto slot_info = catalog_manager_.GetXReplStreamInfo(slot.slot_id);
      // Dropped since, or invalidated and yet to be counted out.
      if (!slot_info.ok() || (*slot_info)->LockForRead()->pb.has_cdc_table_invalidated_time()) {
        continue;
      }
      const auto entry = VERIFY_RESULT(catalog_manager_.cdc_state_table_->TryFetchEntry(
          {kCDCSDKSlotEntryTabletId, slot.slot_id},
          cdc::CDCStateTableEntrySelector().IncludeRecordIdCommitTime()));
      // The restart time is the commit time of the last transaction that the client confirmed.
      if (!entry || !entry->record_id_commit_time ||
          HybridTime(*entry->record_id_commit_time) >= unread_time) {
        continue;
      }
      const auto it = state.slots_far_behind.find(slot.slot_id);
      far_behind.emplace(
          slot.slot_id, it != state.slots_far_behind.end() ? it->second : MonoTime::Now());
    }
  }
  state.slots_far_behind = std::move(far_behind);
  GetDatabaseMetrics(stream->namespace_id(), state)
      .oldest_unread_change_age_ms->set_value(
          state.slots_far_behind.empty() ? 0 : AgeMs(unread_time, now));

  for (const auto& [slot_id, since] : state.slots_far_behind) {
    if (MonoTime::Now() - since >= std::min(MonoDelta(kFarBehindSlotGracePeriod), max_retention)) {
      RETURN_NOT_OK(DoInvalidateSlots(
          stream->namespace_id(), slot_id,
          Format(
              "it has not read a change that is older than cdc_table_max_slot_retention_secs ($0)",
              max_retention),
          state, epoch));
    }
  }
  return Status::OK();
}

std::map<xrepl::StreamId, CdcsdkManager::InvalidatedSlot> CdcsdkManager::GetInvalidatedSlots()
    const {
  std::map<xrepl::StreamId, InvalidatedSlot> result;
  CatalogManager::SharedLock lock(catalog_manager_.mutex_);
  for (const auto& [stream_id, stream] : catalog_manager_.cdc_stream_map_) {
    auto l = stream->LockForRead();
    if (l->pb.has_cdc_table_invalidated_time() && !l->started_deleting()) {
      result.emplace(
          stream_id, InvalidatedSlot{
                         .namespace_id = l->namespace_id(),
                         .reason = l->pb.cdc_table_invalidation_reason(),
                         .announced_at = {}});
    }
  }
  return result;
}

void CdcsdkManager::ForgetDroppedInvalidatedSlots() {
  std::vector<xrepl::StreamId> slot_ids;
  {
    std::lock_guard l(cdc_table_registry_mutex_);
    for (const auto& [slot_id, _] : cdc_table_invalidated_slots_) {
      slot_ids.push_back(slot_id);
    }
  }
  std::erase_if(slot_ids, [this](const auto& slot_id) {
    return catalog_manager_.GetXReplStreamInfo(slot_id).ok();
  });
  if (slot_ids.empty()) {
    return;
  }
  // In whatever leader term this is by now: a slot that is gone does not come back.
  std::lock_guard l(cdc_table_registry_mutex_);
  for (const auto& slot_id : slot_ids) {
    cdc_table_invalidated_slots_.erase(slot_id);
  }
}

void CdcsdkManager::FillSlotInvalidation(CdcTableSlotInvalidationPB* invalidation) {
  for (const auto& [slot_id, slot] : cdc_table_invalidated_slots_) {
    auto* slot_pb = invalidation->add_invalidated_slots();
    slot_pb->set_stream_id(slot_id.ToString());
    slot_pb->set_reason(slot.reason);
  }
  const auto fence_ms = FLAGS_cdc_table_slot_invalidation_fence_ms;
  invalidation->set_fence_ms(fence_ms);
  cdc_table_max_fence_sent_ =
      std::max(cdc_table_max_fence_sent_, MonoDelta::FromMilliseconds(fence_ms));

  const auto max_retention = MonoDelta::FromSeconds(FLAGS_cdc_table_max_slot_retention_secs);
  if (!FLAGS_enable_cdc_table_slot_invalidation || max_retention == MonoDelta::kZero) {
    return;
  }
  const auto now = master_.clock()->Now();
  for (const auto& [_, table_and_time] : cdc_table_restart_times_) {
    const auto& [cdc_table_id, restart_time] = table_and_time;
    // A change above a later restart time is not past the retention either.
    if (now.PhysicalDiff(restart_time) > max_retention) {
      (*invalidation->mutable_restart_times())[cdc_table_id] = restart_time.ToUint64();
    }
  }
}

CdcsdkManager::DatabaseMetrics& CdcsdkManager::GetDatabaseMetrics(
    const NamespaceId& namespace_id, DatabaseState& state) {
  if (!state.metrics) {
    state.metrics = std::make_shared<DatabaseMetrics>(METRIC_ENTITY_cluster.Instantiate(
        master_.metric_registry(), namespace_id, {{"namespace_id", namespace_id}}));
  }
  return *state.metrics;
}

uint64_t CdcsdkManager::NextCdcTableRegistryVersion(int64_t leader_term) {
  const auto first_of_term = (static_cast<uint64_t>(leader_term) << 32) + 1;
  cdc_table_registry_last_version_ =
      std::max(cdc_table_registry_last_version_ + 1, first_of_term);
  return cdc_table_registry_last_version_;
}

void CdcsdkManager::RunBgTasks(const LeaderEpoch& epoch) {
  if (FLAGS_TEST_cdcsdk_enable_cdc_table && !FLAGS_TEST_cdcsdk_skip_cdc_table_registry_refresh) {
    RefreshCdcTableRegistry(epoch);
  }

  if (!FLAGS_TEST_cdcsdk_skip_processing_dynamic_table_addition) {
    // Find if there have been any new tables added to any namespace with an active cdcsdk
    // stream.
    TableStreamIdsMap table_unprocessed_streams_map;
    // In case of master leader restart of leadership changes, we will scan all streams for
    // unprocessed tables, but from the second iteration onwards we will only consider the
    // 'cdcsdk_unprocessed_tables' field of CDCStreamInfo object stored in the cdc_state_map.
    Status s = catalog_manager_.FindCDCSDKStreamsForAddedTables(&table_unprocessed_streams_map);

    if (s.ok() && !table_unprocessed_streams_map.empty()) {
      s = catalog_manager_.ProcessNewTablesForCDCSDKStreams(table_unprocessed_streams_map, epoch);
    }
    if (!s.ok()) {
      YB_LOG_EVERY_N(WARNING, 10)
          << "Encountered failure while trying to add unprocessed tables to cdc_state table: "
          << s.ToString();
    }
  } else {
    LOG(INFO) << "Skipping processing of dynamic table addition due to "
                 "cdcsdk_skip_processing_dynamic_table_addition being true";
  }

  if (FLAGS_cdcsdk_enable_dynamic_table_addition_with_table_cleanup) {
    // Find if there are any non eligible tables (indexes, mat views) present in cdcsdk streams.
    TableStreamIdsMap non_eligible_tables_to_streams_map;
    // In case of master leader restart or leadership changes, we would have scanned all
    // streams in ACTIVE/DELETING METADATA state for non eligible tables and marked such tables for
    // removal in namespace_to_cdcsdk_non_eligible_table_map_.
    Status s =
        catalog_manager_.FindCDCSDKStreamsForNonEligibleTables(&non_eligible_tables_to_streams_map);

    if (s.ok() && !non_eligible_tables_to_streams_map.empty()) {
      s = catalog_manager_.ProcessTablesToBeRemovedFromCDCSDKStreams(
          non_eligible_tables_to_streams_map, /* non_eligible_table_cleanup */ true, epoch);
    }
    if (!s.ok()) {
      YB_LOG_EVERY_N(WARNING, 10) << "Encountered failure while trying to remove non eligible "
                                     "tables from cdc_state table: "
                                  << s.ToString();
    }
  }

  if (FLAGS_cdcsdk_enable_dynamic_table_addition_with_table_cleanup &&
      !FLAGS_TEST_cdcsdk_skip_processing_unqualified_tables) {
    TableStreamIdsMap tables_to_be_removed_streams_map;
    Status s = catalog_manager_.FindCDCSDKStreamsForUnprocessedUnqualifiedTables(
        &tables_to_be_removed_streams_map);

    if (s.ok() && !tables_to_be_removed_streams_map.empty()) {
      s = catalog_manager_.ProcessTablesToBeRemovedFromCDCSDKStreams(
          tables_to_be_removed_streams_map, /* non_eligible_table_cleanup */ false, epoch);
    }

    if (!s.ok()) {
      YB_LOG_EVERY_N(WARNING, 10) << "Encountered failure while trying to remove unqualified "
                                     "tables from stream metadata & updating cdc_state table: "
                                  << s.ToString();
    }
  }

  if (FLAGS_cdcsdk_enable_dynamic_table_addition_with_table_cleanup) {
    TableStreamIdsMap ineligible_tables_to_streams_map;
    Status s =
        catalog_manager_.FindCDCSDKStreamsForIneligibleTables(&ineligible_tables_to_streams_map);
    if (s.ok() && !ineligible_tables_to_streams_map.empty()) {
      s = catalog_manager_.ProcessTablesToBeDeletedFromCDCStateTable(
          ineligible_tables_to_streams_map, epoch);
    }

    if (!s.ok()) {
      YB_LOG_EVERY_N(WARNING, 10) << "Encountered failure while trying to delete entries for "
                                     "ineligible tables from cdc_state table: "
                                  << s.ToString();
    }
  }

  // Roll back publication DDLs that will not commit. A record is ABORTED only once its RPC has
  // stopped adding tables, so the rollback cannot interleave with them.
  Status s = catalog_manager_.CleanUpAbortedPublicationDdlStates(epoch);
  if (!s.ok()) {
    YB_LOG_EVERY_N(WARNING, 10) << "Failed to roll back aborted publication DDLs: " << s.ToString();
  }

  s = catalog_manager_.CleanUpPublicationDroppedTables(epoch);
  if (!s.ok()) {
    YB_LOG_EVERY_N(WARNING, 10) << "Failed to clean up tables dropped from publications: "
                                << s.ToString();
  }
}

}  // namespace yb::master
