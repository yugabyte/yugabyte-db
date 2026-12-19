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

#include "yb/master/xcluster/xcluster_safe_time_service.h"

#include <chrono>

#include <boost/asio/dispatch.hpp>
#include <boost/asio/post.hpp>

#include "yb/client/client.h"
#include "yb/client/schema.h"
#include "yb/client/session.h"
#include "yb/client/table_handle.h"
#include "yb/client/yb_op.h"
#include "yb/client/yb_table_name.h"

#include "yb/common/common_flags.h"
#include "yb/common/ql_protocol.messages.h"
#include "yb/common/schema_pbutil.h"
#include "yb/common/xcluster_util.h"

#include "yb/master/catalog_manager.h"
#include "yb/master/cdcsdk_manager.h"
#include "yb/master/master_ddl.pb.h"
#include "yb/master/master_replication.pb.h"
#include "yb/master/master.h"
#include "yb/master/scoped_leader_shared_lock.h"
#include "yb/master/sys_catalog_constants.h"
#include "yb/master/xcluster/xcluster_manager_if.h"

#include "yb/rpc/messenger.h"

#include "yb/tablet/tablet_peer.h"

#include "yb/util/atomic.h"
#include "yb/util/monotime.h"
#include "yb/util/status.h"
#include "yb/util/status_format.h"
#include "yb/util/status_log.h"
#include "yb/util/thread.h"

using std::min;

using namespace std::chrono_literals;

DEFINE_NON_RUNTIME_int32(xcluster_safe_time_table_num_tablets, 1,
    "Number of tablets to use when creating the xcluster safe time table. "
    "0 to use the same default num tablets as for regular tables.");
TAG_FLAG(xcluster_safe_time_table_num_tablets, advanced);

DECLARE_bool(xcluster_safe_time_table_include_stream_id);
DECLARE_int32(xcluster_safe_time_update_interval_secs);

DEFINE_RUNTIME_uint32(xcluster_safe_time_log_outliers_interval_secs, 600,
    "Frequency in seconds at which to log outlier tablets for xcluster safe time.");

DEFINE_RUNTIME_uint32(xcluster_safe_time_slow_tablet_delta_secs, 600,
    "Lag in seconds at which a tablet is considered an outlier for xcluster safe time.");

namespace yb {
using OK = Status::OK;

namespace master {

const client::YBTableName kSafeTimeTableName(
    YQL_DATABASE_CQL, kSystemNamespaceName, kXClusterSafeTimeTableName);

XClusterSafeTimeService::XClusterSafeTimeService(
    Master* master, CatalogManager* catalog_manager, MetricRegistry* metric_registry)
    : master_(master),
      catalog_manager_(catalog_manager),
      poller_("XClusterSafeTimeService: ", [this] {
        boost::asio::post(*poll_strand_, [this] { ProcessTaskPeriodically(); });
      }),
      metric_registry_(metric_registry) {
  poller_.Pause();
  if (master_) {
    poll_strand_.emplace(boost::asio::make_strand(master->messenger()->io_service()));
    poller_.Start(
        master->messenger()->scheduler(),
        FLAGS_xcluster_safe_time_update_interval_secs * 1s);
  }
}

XClusterSafeTimeService::~XClusterSafeTimeService() {
  Shutdown();
}

void XClusterSafeTimeService::Shutdown() {
  poller_.Shutdown();
}

void XClusterSafeTimeService::ScheduleTaskIfNeeded() {
  boost::asio::dispatch(*poll_strand_, [this] { poller_.Resume(); });
}

void XClusterSafeTimeService::ProcessTaskPeriodically() {
  auto leader_term_result = GetLeaderTermFromCatalogManager();
  if (!leader_term_result.ok()) {
    auto leader_status = catalog_manager_->CheckIsLeaderAndReady();
    if (!leader_status.ok()) {
      LOG_WITH_FUNC(INFO) << "Going into idle mode due to master leader change: " << leader_status;
      poller_.Pause();
    } else {
      YB_LOG_EVERY_N_SECS_OR_VLOG(INFO, 60, 1)
          << "Skip xCluster safe time computation since this is not a healthy master leader: "
          << leader_term_result.status();
    }
    return;
  }
  int64_t leader_term = leader_term_result.get();

  // Compute safe time now and also update the metrics.
  bool further_computation_needed = true;
  auto result = ComputeSafeTime(leader_term, /* update_metrics */ true);
  if (result.ok()) {
    further_computation_needed = result.get();
  } else if (result.status().IsTryAgain()) {
    // For one, a new master leader that has not listed the tablets of the CDC table pollers yet.
    YB_LOG_EVERY_N_SECS(INFO, 30) << "XClusterSafeTime task is not ready: " << result.status();
  } else {
    LOG(WARNING) << "Failure in XClusterSafeTime task: " << result;
  }

  if (!further_computation_needed) {
    VLOG_WITH_FUNC(1) << "Going into idle mode due to lack of work";
    poller_.Pause();
    return;
  }
}

Status XClusterSafeTimeService::ComputeAndGetXClusterSafeTimeInfo(
    const LeaderEpoch& epoch, GetXClusterSafeTimeResponsePB& resp) {
  // Recompute safe times again before fetching maps.
  RETURN_NOT_OK(ComputeSafeTime(epoch.leader_term));

  const auto& current_safe_time_map = GetXClusterNamespaceToSafeTimeMap();
  XClusterNamespaceToSafeTimeMap max_safe_time_map;
  {
    std::lock_guard lock(mutex_);
    max_safe_time_map = GetMaxNamespaceSafeTimeFromMap(VERIFY_RESULT(GetSafeTimeFromTable()));
  }
  const auto cur_time_micros = GetCurrentTimeMicros();

  for (const auto& [namespace_id, safe_time] : current_safe_time_map) {
    // First set all the current safe time values.
    auto entry = resp.add_namespace_safe_times();
    entry->set_namespace_id(namespace_id);
    entry->set_safe_time_ht(safe_time.ToUint64());
    // Safe time lag is calculated as (current time - current safe time).
    entry->set_safe_time_lag(
        std::max(cur_time_micros - safe_time.GetPhysicalValueMicros(), (uint64_t)0));

    // Then find and set the skew.
    // Safe time skew is calculated as (safe time of most caught up tablet - safe time of
    // laggiest tablet).
    const auto it = max_safe_time_map.find(namespace_id);
    if (safe_time.is_special() || it == max_safe_time_map.end() || it->second.is_special()) {
      // Missing a valid safe time, so return an invalid value.
      entry->set_safe_time_skew(UINT64_MAX);
      continue;
    }

    const auto& max_safe_time = it->second;
    if (max_safe_time < safe_time) {
      // Very rare case that could happen since clocks are not synced.
      entry->set_safe_time_skew(0);
    } else {
      entry->set_safe_time_skew(max_safe_time.PhysicalDiff(safe_time).ToMicroseconds());
    }
  }

  return Status::OK();
}

Result<XClusterNamespaceToSafeTimeMap> XClusterSafeTimeService::GetFilteredXClusterSafeTimeMap(
    const XClusterSafeTimeFilter& filter) const {
  switch (filter) {
    case XClusterSafeTimeFilter::NONE:
      return GetXClusterNamespaceToSafeTimeMap();
    case XClusterSafeTimeFilter::DDL_QUEUE:
      return safe_time_map_without_ddl_queue_;
  }
  return STATUS_FORMAT(InvalidArgument, "Received unknown XClusterSafeTimeFilter: $0", filter);
}

// If the filter removes all tables, then this returns master leader's safe time.
Result<HybridTime> XClusterSafeTimeService::GetXClusterSafeTimeForNamespace(
    const NamespaceId& namespace_id, const XClusterSafeTimeFilter& filter) const {
  SharedLock lock(mutex_);
  SCHECK(safe_time_table_ready_, IllegalState, "Safe time table is not ready yet.");

  const XClusterNamespaceToSafeTimeMap& safe_time_map =
      VERIFY_RESULT(GetFilteredXClusterSafeTimeMap(filter));

  const auto* safe_time = FindOrNull(safe_time_map, namespace_id);
  SCHECK(safe_time, NotFound, "Could not find safe time entry for namespace $0", namespace_id);

  return *safe_time;
}

Result<std::unordered_map<NamespaceId, uint64_t>>
XClusterSafeTimeService::GetEstimatedDataLossMicroSec(const LeaderEpoch& epoch) {
  // Recompute safe times again before fetching maps.
  RETURN_NOT_OK(ComputeSafeTime(epoch.leader_term));
  auto current_safe_time_map = GetXClusterNamespaceToSafeTimeMap();
  XClusterNamespaceToSafeTimeMap max_safe_time_map;
  {
    std::lock_guard lock(mutex_);
    max_safe_time_map = GetMaxNamespaceSafeTimeFromMap(VERIFY_RESULT(GetSafeTimeFromTable()));
  }

  std::unordered_map<NamespaceId, uint64_t> safe_time_diff_map;
  // current_safe_time_map is the source of truth, so loop over it to construct the final mapping.
  for (const auto& [namespace_id, safe_time] : current_safe_time_map) {
    const auto it = max_safe_time_map.find(namespace_id);
    if (safe_time.is_special() || it == max_safe_time_map.end() || it->second.is_special()) {
      // Missing a valid safe time, so return an invalid value.
      safe_time_diff_map[namespace_id] = UINT64_MAX;
      continue;
    }

    const auto& max_safe_time = it->second;
    if (max_safe_time < safe_time) {
      // Very rare case that could happen since clocks are not synced.
      safe_time_diff_map[namespace_id] = 0;
    } else {
      safe_time_diff_map[namespace_id] = max_safe_time.PhysicalDiff(safe_time).ToMicroseconds();
    }
  }

  return safe_time_diff_map;
}

Status XClusterSafeTimeService::CreateXClusterSafeTimeTableIfNotFound() {
  if (PREDICT_TRUE(VERIFY_RESULT(
          catalog_manager_->TableExists(kSystemNamespaceName, kXClusterSafeTimeTableName)))) {
    return OK();
  }

  // Set up a CreateTable request internally.
  CreateTableRequestPB req;
  CreateTableResponsePB resp;
  req.set_name(kXClusterSafeTimeTableName);
  req.mutable_namespace_()->set_name(kSystemNamespaceName);
  req.set_table_type(TableType::YQL_TABLE_TYPE);

  // Schema:
  // replication_group_id string (HASH), tablet_id string (HASH), safe_time int64
  client::YBSchemaBuilder schema_builder;
  schema_builder.AddColumn(kXCReplicationGroupId)->HashPrimaryKey()->Type(DataType::STRING);
  schema_builder.AddColumn(kXCProducerTabletId)->HashPrimaryKey()->Type(DataType::STRING);
  schema_builder.AddColumn(kXCSafeTime)->Type(DataType::INT64);

  client::YBSchema yb_schema;
  RETURN_NOT_OK(schema_builder.Build(&yb_schema));

  const auto& schema = yb::client::internal::GetSchema(yb_schema);
  SchemaToPB(schema, req.mutable_schema());

  // Explicitly set the number tablets if the corresponding flag is set, otherwise CreateTable
  // will use the same defaults as for regular tables.
  if (FLAGS_xcluster_safe_time_table_num_tablets > 0) {
    req.mutable_schema()->mutable_table_properties()->set_num_tablets(
        FLAGS_xcluster_safe_time_table_num_tablets);
  }

  Status status = catalog_manager_->CreateTable(
      &req, &resp, nullptr /*RpcContext*/, catalog_manager_->GetLeaderEpochInternal());

  // We do not lock here so it is technically possible that the table was already created.
  // If so, there is nothing to do so we just ignore the "AlreadyPresent" error.
  if (!status.ok() && !status.IsAlreadyPresent()) {
    return status;
  }

  return OK();
}

namespace {
// Pick valid safe time such that we do not go backwards.
// If the new value is not valid then we return the previous value.
HybridTime GetNewSafeTime(
    const XClusterNamespaceToSafeTimeMap& previous_safe_time_map, const NamespaceId& namespace_id,
    const HybridTime& safe_time) {
  auto previous_safe_time =
      HybridTime(FindWithDefault(previous_safe_time_map, namespace_id, HybridTime::kInvalid));

  if (!safe_time.is_special() &&
      (!previous_safe_time.is_valid() || safe_time > previous_safe_time)) {
    return safe_time;
  }

  return previous_safe_time;
}

void MakeAtLeastPrevious(
    const XClusterNamespaceToSafeTimeMap& previous_safe_time_map,
    std::unordered_map<NamespaceId, HybridTime>& namespace_safe_time) {
  for (auto& [namespace_id, safe_time] : namespace_safe_time) {
    safe_time = GetNewSafeTime(previous_safe_time_map, namespace_id, safe_time);
  }
}

// Similar to YB_LOG_EVERY_N_SECS, but doesn't return ShouldLog true until interval has passed since
// instance creation. (YB_LOG_EVERY_N_SECS returns ShouldLog true the first time it is called)
class LogThrottle {
 public:
  LogThrottle() { last_timestamp_ = GetMonoTimeMicros(); }

  bool ShouldLog(const MonoDelta& interval) {
    MicrosecondsInt64 current_timestamp = GetMonoTimeMicros();
    if (current_timestamp - last_timestamp_ > interval.ToMicroseconds()) {
      last_timestamp_ = current_timestamp;
      return true;
    }
    return false;
  }

 private:
  MicrosecondsInt64 last_timestamp_;
};

// Joins tablet ids for the outlier logs below, tagging the ddl_queue ones. A lagging ddl_queue
// tablet is expected whenever a DDL is pending, so it should not be read the same way as a lagging
// data tablet.
std::string TabletIdsForLog(
    const std::vector<TabletId>& tablet_ids,
    const std::unordered_set<TabletId>& ddl_queue_tablet_ids) {
  std::vector<std::string> tagged_tablet_ids;
  tagged_tablet_ids.reserve(tablet_ids.size());
  for (const auto& tablet_id : tablet_ids) {
    tagged_tablet_ids.emplace_back(
        ddl_queue_tablet_ids.contains(tablet_id) ? Format("$0 (ddl_queue)", tablet_id) : tablet_id);
  }
  return JoinStringsLimitCount(tagged_tablet_ids, ",", 20);
}
}  // namespace

Result<bool> XClusterSafeTimeService::ComputeSafeTime(
    const int64_t leader_term, bool update_metrics) {
  std::lock_guard lock(mutex_);
  auto tablet_to_safe_time_map = VERIFY_RESULT(GetSafeTimeFromTable());
  // Default value for filtered namespace safe times when all tables are filtered out.
  auto master_safe_time = VERIFY_RESULT(GetLeaderSafeTimeFromCatalogManager());

  // The tablet map has to be updated after we read the table, as consumer registry could have
  // changed and tservers may have already started populating new entries in it.
  RETURN_NOT_OK(RefreshProducerTabletToNamespaceMap());

  static LogThrottle log_throttle;
  const bool should_log_outlier_tablets =
      log_throttle.ShouldLog(1s * FLAGS_xcluster_safe_time_log_outliers_interval_secs);

  std::unordered_map<NamespaceId, HybridTime> namespace_safe_time_map;
  std::unordered_map<NamespaceId, HybridTime> namespace_safe_time_map_without_ddl_queue;
  std::vector<xcluster::SafeTimeTablePK> table_entries_to_delete;

  // Track tablets that are missing from the safe time, or slow. This is for reporting only.
  std::unordered_map<NamespaceId, std::vector<TabletId>> tablets_missing_safe_time_map;
  std::unordered_map<NamespaceId, std::vector<TabletId>> slow_tablets_map;
  std::unordered_map<NamespaceId, HybridTime> namespace_max_safe_time;
  // The non-ddl_queue values are tracked separately since the ddl_queue tablet is often the slowest
  // tablet (it lags whenever a DDL is pending), which hides how far behind the safe time computed
  // without the ddl_queue table (used by CREATE TABLE/INDEX waits) is.
  struct NamespaceMinSafeTime {
    // Min safe time across the slow tablets.
    HybridTime min_safe_time;
    // Min safe time across all non-ddl_queue tablets, and the tablet it came from.
    HybridTime min_non_ddl_queue_safe_time;
    TabletId min_non_ddl_queue_tablet_id;
    // Min safe time across the ddl_queue tablet(s). Invalid if the namespace has none, in which
    // case there is nothing to exclude and the non-ddl_queue values are not worth reporting.
    HybridTime min_ddl_queue_safe_time;
  };
  std::unordered_map<NamespaceId, NamespaceMinSafeTime> namespace_min_safe_time;

  for (const auto& [tablet_info, namespace_id] : producer_tablet_namespace_map_) {
    SCHECK_NE(namespace_id, kSystemNamespaceId, IllegalState, "System tables cannot be replicated");

    namespace_safe_time_map[namespace_id] = HybridTime::kMax;
    namespace_safe_time_map_without_ddl_queue[namespace_id] = HybridTime::kMax;
    // Add Invalid values for missing tablets
    InsertIfNotPresent(&tablet_to_safe_time_map, tablet_info, HybridTime::kInvalid);
    if (should_log_outlier_tablets) {
      const auto& tablet_safe_time = tablet_to_safe_time_map[tablet_info];
      if (tablet_safe_time.is_special()) {
        tablets_missing_safe_time_map[namespace_id].emplace_back(tablet_info.tablet_id());
      } else {
        namespace_max_safe_time[namespace_id].MakeAtLeast(tablet_safe_time);
      }
    }
  }

  if (should_log_outlier_tablets) {
    for (const auto& [namespace_id, tablet_ids] : tablets_missing_safe_time_map) {
      LOG(WARNING) << "Missing xcluster safe time for producer tablet(s) "
                   << TabletIdsForLog(tablet_ids, ddl_queue_tablet_ids_) << " in namespace "
                   << namespace_id;
    }
  }

  for (const auto& [tablet_info, tablet_safe_time] : tablet_to_safe_time_map) {
    auto* namespace_id = FindOrNull(producer_tablet_namespace_map_, tablet_info);
    if (!namespace_id) {
      // Mark dropped tablets for cleanup
      table_entries_to_delete.emplace_back(tablet_info);
      continue;
    }

    // Ignore values like Invalid, Min, Max and only consider a valid clock time.
    if (tablet_safe_time.is_special()) {
      namespace_safe_time_map[*namespace_id] = HybridTime::kInvalid;
      if (!ddl_queue_tablet_ids_.contains(tablet_info.tablet_id())) {
        namespace_safe_time_map_without_ddl_queue[*namespace_id] = HybridTime::kInvalid;
      }
      continue;
    }

    if (should_log_outlier_tablets) {
      auto& min_safe_time_info = namespace_min_safe_time[*namespace_id];
      if (tablet_safe_time.AddDelta(1s * FLAGS_xcluster_safe_time_slow_tablet_delta_secs) <
          namespace_max_safe_time[*namespace_id]) {
        min_safe_time_info.min_safe_time.MakeAtMost(tablet_safe_time);
        slow_tablets_map[*namespace_id].emplace_back(tablet_info.tablet_id());
      }
      if (ddl_queue_tablet_ids_.contains(tablet_info.tablet_id())) {
        min_safe_time_info.min_ddl_queue_safe_time.MakeAtMost(tablet_safe_time);
      } else if (
          !min_safe_time_info.min_non_ddl_queue_safe_time.is_valid() ||
          tablet_safe_time < min_safe_time_info.min_non_ddl_queue_safe_time) {
        min_safe_time_info.min_non_ddl_queue_safe_time = tablet_safe_time;
        min_safe_time_info.min_non_ddl_queue_tablet_id = tablet_info.tablet_id();
      }
    }

    auto& namespace_safe_time = FindOrDie(namespace_safe_time_map, *namespace_id);

    // Ignore if it has been marked as invalid.
    if (namespace_safe_time.is_valid()) {
      namespace_safe_time.MakeAtMost(tablet_safe_time);

      // Also update namespace_safe_time_map_without_ddl_queue at same time.
      if (!ddl_queue_tablet_ids_.contains(tablet_info.tablet_id())) {
        namespace_safe_time_map_without_ddl_queue[*namespace_id].MakeAtMost(tablet_safe_time);
      }
    }
  }

  if (should_log_outlier_tablets) {
    for (const auto& [namespace_id, tablet_ids] : slow_tablets_map) {
      const auto& min_safe_time_info = namespace_min_safe_time[namespace_id];
      const auto& namespace_max = namespace_max_safe_time[namespace_id];
      std::string non_ddl_queue_info;
      if (min_safe_time_info.min_ddl_queue_safe_time.is_valid() &&
          min_safe_time_info.min_non_ddl_queue_safe_time.is_valid()) {
        non_ddl_queue_info = Format(
            "; Excluding ddl_queue tablet, safe time is held up by $0 due to $1",
            namespace_max.PhysicalDiff(min_safe_time_info.min_non_ddl_queue_safe_time)
                .ToPrettyString(),
            min_safe_time_info.min_non_ddl_queue_tablet_id);
      }
      LOG(WARNING) << "xcluster safe time for namespace " << namespace_id << " is held up by "
                   << namespace_max.PhysicalDiff(min_safe_time_info.min_safe_time).ToPrettyString()
                   << " due to producer tablet(s) "
                   << TabletIdsForLog(tablet_ids, ddl_queue_tablet_ids_) << non_ddl_queue_info;
    }
  }

  auto previous_safe_time_map = GetXClusterNamespaceToSafeTimeMap();
  if (cdc_table_registry_version_) {
    previous_safe_time_map.merge(master_->xcluster_manager()->GetCdcNamespaceToSafeTimeMap());
  }
  MakeAtLeastPrevious(previous_safe_time_map, namespace_safe_time_map);

  // Update any namespace safe times where the filter removed all tables.
  for (auto& [_, safe_time] : namespace_safe_time_map_without_ddl_queue) {
    if (safe_time == HybridTime::kMax) {
      safe_time = master_safe_time;
    }
  }
  MakeAtLeastPrevious(safe_time_map_without_ddl_queue_, namespace_safe_time_map_without_ddl_queue);
  safe_time_map_without_ddl_queue_ = namespace_safe_time_map_without_ddl_queue;

  // Use the leader term to ensure leader has not changed between the time we did our computation
  // and setting the new config. Its important to make sure that the config we persist is accurate
  // as only that protects the safe time from going backwards.
  RETURN_NOT_OK(SetXClusterSafeTime(leader_term, namespace_safe_time_map));

  if (update_metrics) {
    // Update the metrics using the newly computed maps.
    UpdateMetrics(tablet_to_safe_time_map, namespace_safe_time_map);
  }

  // There is no guarantee that we are still running on a leader. But this is ok as we are just
  // performing idempotent clean up of stale entries in the table.
  RETURN_NOT_OK(CleanupEntriesFromTable(table_entries_to_delete));

  // We can stop the task when there is no replication streams present. We have already cleaned up
  // the safe time map in sys catalog and the table.
  // Note: Some TServers may not have gotten the updated registry yet and may reinsert into the
  // table. This is not an issue, as we will clean these up when replication starts again.
  bool further_computation_needed = !producer_tablet_namespace_map_.empty();

  return further_computation_needed;
}

Result<XClusterSafeTimeService::ProducerTabletToSafeTimeMap>
XClusterSafeTimeService::GetSafeTimeFromTable() {
  ProducerTabletToSafeTimeMap tablet_safe_time;

  auto* yb_client = master_->client_future().get();
  if (!yb_client) {
    return STATUS(IllegalState, "Client not initialized or shutting down");
  }

  if (!safe_time_table_ready_) {
    if (!VERIFY_RESULT(yb_client->TableExists(kSafeTimeTableName))) {
      if (!VERIFY_RESULT(CreateTableRequired())) {
        // Return empty map if table does not exist and create is not needed
        return tablet_safe_time;
      }

      // Table is created when consumer registry is updated. But this is needed to handle upgrades
      // of old clusters that have an already existing replication stream
      RETURN_NOT_OK(CreateXClusterSafeTimeTableIfNotFound());
    }

    RETURN_NOT_OK(yb_client->WaitForCreateTableToFinish(kSafeTimeTableName));
    safe_time_table_ready_ = true;
  }

  if (!safe_time_table_) {
    auto table = std::make_unique<client::TableHandle>();
    RETURN_NOT_OK(table->Open(kSafeTimeTableName, yb_client));
    table.swap(safe_time_table_);
  }

  Status table_scan_status;
  client::TableIteratorOptions options;
  options.error_handler = [&table_scan_status](const Status& status) {
    table_scan_status = status;
  };

  for (const auto& row : client::TableRange(*safe_time_table_, options)) {
    auto replication_group_id_column_value =
        xcluster::ReplicationGroupId(row.column(kXCReplicationGroupIdIdx).string_value());
    auto tablet_id_column_value = row.column(kXCProducerTabletIdIdx).string_value();
    auto key = VERIFY_RESULT(xcluster::SafeTimeTablePK::FromSafeTimeTableRow(
        replication_group_id_column_value, tablet_id_column_value));
    auto safe_time = row.column(kXCSafeTimeIdx).int64_value();
    HybridTime safe_ht;
    RETURN_NOT_OK_PREPEND(
        safe_ht.FromUint64(static_cast<uint64_t>(safe_time)),
        Format(
            "Invalid safe time set in table $0 tablet key $1", kSafeTimeTableName.table_name(),
            key));

    tablet_safe_time[key] = safe_ht;
  }

  RETURN_NOT_OK_PREPEND(
      table_scan_status, Format(
                             "Scan of table $0 failed: $1. Could not compute xcluster safe time.",
                             kSafeTimeTableName.table_name(), table_scan_status));

  return tablet_safe_time;
}

XClusterNamespaceToSafeTimeMap XClusterSafeTimeService::GetMaxNamespaceSafeTimeFromMap(
    const ProducerTabletToSafeTimeMap& tablet_to_safe_time_map) {
  XClusterNamespaceToSafeTimeMap max_safe_time_map;
  for (const auto& [prod_tablet_info, safe_time] : tablet_to_safe_time_map) {
    const auto* namespace_id = FindOrNull(producer_tablet_namespace_map_, prod_tablet_info);
    if (!namespace_id) {
      // Stale entry in the table, can skip this namespace.
      continue;
    }
    if (!safe_time.is_special()) {
      auto it = max_safe_time_map.find(*namespace_id);
      if (it == max_safe_time_map.end() || (!it->second.is_special() && it->second < safe_time)) {
        max_safe_time_map[*namespace_id] = safe_time;
      }
    } else {
      max_safe_time_map[*namespace_id] = HybridTime::kInvalid;
    }
  }
  return max_safe_time_map;
}

Status XClusterSafeTimeService::AddCdcTableTabletsToNamespaceMap(
    const cdc::CdcTablePollerRegistryPB& registry) {
  for (const auto& stream : registry.streams()) {
    const auto stream_id = VERIFY_RESULT(xrepl::StreamId::FromString(stream.stream_id()));
    auto tablet_ids = stream.tablet_ids();
    // Catalog changes are written to the CDC table as well, by the one tserver that polls the
    // sys catalog tablet for them.
    if (stream.poll_sys_catalog()) {
      *tablet_ids.Add() = kSysCatalogTabletId;
    }
    for (const auto& tablet_id : tablet_ids) {
      const auto key = VERIFY_RESULT(xcluster::SafeTimeTablePK::FromProducerTabletInfo(
          xcluster::kCdcTableReplicationGroupId, tablet_id, /* producer_table_id= */ "",
          stream_id));
      producer_tablet_namespace_map_[key] = stream.namespace_id();
      cdc_table_namespace_ids_.insert(stream.namespace_id());
    }
  }
  return Status::OK();
}

Status XClusterSafeTimeService::RefreshProducerTabletToNamespaceMap() {
  // With the CDC table, the map also has the tablets that the CDC table pollers poll, and the
  // service computes the CDC safe time of their databases alongside the xCluster safe times.
  // Everything downstream of this map is shared.
  std::optional<cdc::CdcTablePollerRegistryPB> cdc_table_registry;
  if (FLAGS_TEST_cdcsdk_enable_cdc_table) {
    cdc_table_registry =
        VERIFY_RESULT(catalog_manager_->GetCdcsdkManagerImpl().GetCdcTableRegistry());
  }
  const auto cdc_table_registry_version =
      cdc_table_registry ? std::optional(cdc_table_registry->version()) : std::nullopt;
  auto latest_config_version = VERIFY_RESULT(catalog_manager_->GetClusterConfigVersion());
  const bool include_stream_id = FLAGS_xcluster_safe_time_table_include_stream_id;

  if (latest_config_version == cluster_config_version_ &&
      include_stream_id == producer_tablet_keys_have_stream_id_ &&
      cdc_table_registry_version == cdc_table_registry_version_) {
    return Status::OK();
  }

  producer_tablet_namespace_map_.clear();
  ddl_queue_tablet_ids_.clear();
  cdc_table_namespace_ids_.clear();
  std::set<NamespaceId> xcluster_namespace_ids;
  const auto transactional_replication_groups =
      master_->xcluster_manager()->GetInboundTransactionalReplicationGroups();
  if (!transactional_replication_groups.empty()) {
    const auto consumer_registry = VERIFY_RESULT(catalog_manager_->GetConsumerRegistry());
    if (consumer_registry) {
      for (const auto& [replication_group_id_str, producer_entry] :
           consumer_registry->producer_map()) {
        auto replication_group_id = xcluster::ReplicationGroupId(replication_group_id_str);
        if (!transactional_replication_groups.contains(replication_group_id)) {
          continue;
        }

        for (const auto& [stream_id_str, stream_entry] : producer_entry.stream_map()) {
          const auto& consumer_table_id = stream_entry.consumer_table_id();
          const auto& producer_table_id = stream_entry.producer_table_id();
          NamespaceId consumer_namespace_id;
          if (xcluster::IsSequencesDataAlias(consumer_table_id)) {
            consumer_namespace_id =
                VERIFY_RESULT(xcluster::GetReplicationNamespaceBelongsTo(consumer_table_id));
          } else {
            consumer_namespace_id =
                VERIFY_RESULT(catalog_manager_->GetTableNamespaceId(consumer_table_id));
          }
          const auto stream_id = VERIFY_RESULT(xrepl::StreamId::FromString(stream_id_str));
          for (const auto& [_, producer_tablets] : stream_entry.consumer_producer_tablet_map()) {
            for (const auto& tablet_id : producer_tablets.tablets()) {
              const auto key = VERIFY_RESULT(xcluster::SafeTimeTablePK::FromProducerTabletInfo(
                  replication_group_id, tablet_id, producer_table_id, stream_id));
              producer_tablet_namespace_map_[key] = consumer_namespace_id;
              xcluster_namespace_ids.insert(consumer_namespace_id);
              if (stream_entry.is_ddl_queue_table()) {
                ddl_queue_tablet_ids_.insert(tablet_id);
              }
            }
          }
        }
      }
    }
  }

  if (cdc_table_registry) {
    RETURN_NOT_OK(AddCdcTableTabletsToNamespaceMap(*cdc_table_registry));
  }
  xcluster_namespace_ids_ = std::move(xcluster_namespace_ids);

  // It's important to use the version and flag value we got before getting the registry, as they
  // could have changed again.
  cluster_config_version_ = latest_config_version;
  producer_tablet_keys_have_stream_id_ = include_stream_id;
  cdc_table_registry_version_ = cdc_table_registry_version;

  return Status::OK();
}

Result<bool> XClusterSafeTimeService::CreateTableRequired() {
  // Create the table only if we have some replication streams

  RETURN_NOT_OK(RefreshProducerTabletToNamespaceMap());
  return !producer_tablet_namespace_map_.empty();
}

XClusterNamespaceToSafeTimeMap XClusterSafeTimeService::GetXClusterNamespaceToSafeTimeMap() const {
  return master_->xcluster_manager()->GetXClusterNamespaceToSafeTimeMap();
}

Status XClusterSafeTimeService::SetXClusterSafeTime(
    const int64_t leader_term, const XClusterNamespaceToSafeTimeMap& new_safe_time_map) {
  if (VLOG_IS_ON(2)) {
    for (auto& [namespace_id, safe_time] : new_safe_time_map) {
      VLOG_WITH_FUNC(2) << "NamespaceId: " << namespace_id
                        << ", SafeTime: " << HybridTime(safe_time).ToDebugString();
    }
  }

  // A CDC safe time is persisted apart from the xCluster safe times, so that it never reaches a
  // tserver as one: the tserver would make the database read only.
  XClusterNamespaceToSafeTimeMap xcluster_safe_time_map;
  XClusterNamespaceToSafeTimeMap cdc_safe_time_map;
  for (const auto& [namespace_id, safe_time] : new_safe_time_map) {
    auto& map =
        xcluster_namespace_ids_.contains(namespace_id) ? xcluster_safe_time_map : cdc_safe_time_map;
    map[namespace_id] = safe_time;
  }
  return master_->xcluster_manager()->SetNamespaceToSafeTimeMaps(
      leader_term, xcluster_safe_time_map, cdc_safe_time_map);
}

Status XClusterSafeTimeService::CleanupEntriesFromTable(
    const std::vector<xcluster::SafeTimeTablePK>& entries_to_delete) {
  if (entries_to_delete.empty()) {
    return OK();
  }

  auto* ybclient = master_->client_future().get();
  if (!ybclient) {
    return STATUS(IllegalState, "Client not initialized or shutting down");
  }

  // We should have already scanned the table to get the list of entries to delete.
  DCHECK(safe_time_table_ready_);
  DCHECK(safe_time_table_);

  auto session = ybclient->NewSession(ybclient->default_rpc_timeout());

  for (auto& tablet_info : entries_to_delete) {
    const auto op = safe_time_table_->NewWriteOp(
        session->arena(), QLWriteRequestPB::QL_STMT_DELETE);
    auto* const req = op->mutable_request();
    QLAddStringHashValue(req, tablet_info.replication_group_id_column_value().ToString());
    QLAddStringHashValue(req, tablet_info.tablet_id_column_value());

    VLOG_WITH_FUNC(1) << "Cleaning up tablet from " << kSafeTimeTableName.table_name() << ". "
                      << tablet_info.ToString();

    session->Apply(std::move(op));
  }

  // TODO(async_flush): https://github.com/yugabyte/yugabyte-db/issues/12173
  RETURN_NOT_OK_PREPEND(session->TEST_Flush(), "Failed to cleanup to XClusterSafeTime table");

  return OK();
}

Result<int64_t> XClusterSafeTimeService::GetLeaderTermFromCatalogManager() {
  SCOPED_LEADER_SHARED_LOCK(l, catalog_manager_);

  if (!l.IsInitializedAndIsLeader()) {
    return l.first_failed_status();
  }

  return l.GetLeaderReadyTerm();
}

Result<HybridTime> XClusterSafeTimeService::GetLeaderSafeTimeFromCatalogManager() {
  return catalog_manager_->tablet_peer()->LeaderSafeTime();
}

void XClusterSafeTimeService::UpdateMetrics(
    const ProducerTabletToSafeTimeMap& safe_time_map,
    const XClusterNamespaceToSafeTimeMap& current_safe_time_map) {
  const auto max_safe_time_map = GetMaxNamespaceSafeTimeFromMap(safe_time_map);
  const auto cur_time_micros = (uint64_t)GetCurrentTimeMicros();

  // current_safe_time_map is the source of truth, so loop over it to construct the final mapping.
  for (const auto& [namespace_id, safe_time] : current_safe_time_map) {
    const bool is_xcluster = xcluster_namespace_ids_.contains(namespace_id);
    const bool has_cdc_table = cdc_table_namespace_ids_.contains(namespace_id);

    // Computed once: a namespace has one safe time, whichever kinds of gauges it is published as.
    const auto lag_and_skew = xcluster::ComputeSafeTimeLagAndSkew(
        safe_time, FindWithDefault(max_safe_time_map, namespace_id, HybridTime::kInvalid),
        cur_time_micros);

    if (lag_and_skew) {
      const char* const kind = is_xcluster ? "xCluster" : "CDC";
      const auto safe_time_micros = safe_time.GetPhysicalValueMicros();
      const auto log_every_n =
          static_cast<int>(FLAGS_xcluster_safe_time_log_outliers_interval_secs) * 3 /* 30 mins */;
      if (cur_time_micros < safe_time_micros) {
        // Source's clock is ahead of the target's clock.
        YB_LOG_IF_EVERY_N(
            WARNING,
            (safe_time_micros - cur_time_micros) >
                (1000 * MonoTime::kMicrosecondsPerMillisecond) /* 1s */,
            log_every_n)
            << "Source's clock is ahead of target's clock."
            << " Source " << kind << " safe time: " << safe_time_micros
            << " Target current time: " << cur_time_micros;
      } else {
        YB_LOG_IF_EVERY_N(
            WARNING, lag_and_skew->lag_ms > 30 * 60 * 1000 /* 30 mins */, log_every_n)
            << "High " << kind << " Safe time lag detected. " << kind
            << " safe time: " << safe_time_micros << ", " << kind
            << " safe time lag(ms): " << lag_and_skew->lag_ms << ", " << kind
            << " safe time skew(ms): " << lag_and_skew->skew_ms;
      }
    }

    // In the case that we cannot get valid safe times yet, set the metrics to 0.
    const auto metric_values = lag_and_skew.value_or(xcluster::SafeTimeLagAndSkew{});

    VLOG(4) << "XClusterSafeTimeService::UpdateMetrics for namespace " << namespace_id
            << ", safe_time " << safe_time << ", cur_time_micros " << cur_time_micros
            << ", consumer_safe_time_skew_ms " << metric_values.skew_ms
            << ", consumer_safe_time_lag_ms " << metric_values.lag_ms;

    if (is_xcluster) {
      SetMetrics(
          xcluster::SafeTimeMetricsKind::kXCluster, namespace_id, metric_values,
          &cluster_metrics_per_namespace_);
    }
    if (has_cdc_table) {
      SetMetrics(
          xcluster::SafeTimeMetricsKind::kCdcTable, namespace_id, metric_values,
          &cdc_table_metrics_per_namespace_);
    }
  }

  // Delete any non-existant namespaces leftover in the metrics, and the gauges of a kind that a
  // namespace no longer is.
  const auto erase_stale = [&current_safe_time_map](
                               const std::set<NamespaceId>& namespace_ids,
                               NamespaceMetricsMap* metrics_per_namespace) {
    std::erase_if(*metrics_per_namespace, [&](const auto& entry) {
      return !current_safe_time_map.contains(entry.first) || !namespace_ids.contains(entry.first);
    });
  };
  erase_stale(xcluster_namespace_ids_, &cluster_metrics_per_namespace_);
  erase_stale(cdc_table_namespace_ids_, &cdc_table_metrics_per_namespace_);
}

void XClusterSafeTimeService::SetMetrics(
    xcluster::SafeTimeMetricsKind kind, const NamespaceId& namespace_id,
    const xcluster::SafeTimeLagAndSkew& lag_and_skew, NamespaceMetricsMap* metrics_per_namespace) {
  auto& metrics = (*metrics_per_namespace)[namespace_id];
  if (!metrics) {
    metrics = std::make_unique<xcluster::XClusterConsumerClusterMetrics>(
        metric_registry_, kind, namespace_id);
  }
  metrics->Set(lag_and_skew);
}

void XClusterSafeTimeService::EnterIdleMode(const std::string& reason) {
  VLOG(1) << "XClusterSafeTimeService entering idle mode due to: " << reason;
  std::lock_guard lock(mutex_);
  cluster_metrics_per_namespace_.clear();
  cdc_table_metrics_per_namespace_.clear();
  return;
}

xcluster::XClusterConsumerClusterMetrics* XClusterSafeTimeService::TEST_GetMetricsForNamespace(
    const NamespaceId& namespace_id) {
  std::lock_guard lock(mutex_);
  const auto* metrics = FindOrNull(cluster_metrics_per_namespace_, namespace_id);
  return metrics ? metrics->get() : nullptr;
}

xcluster::XClusterConsumerClusterMetrics*
XClusterSafeTimeService::TEST_GetCdcTableMetricsForNamespace(const NamespaceId& namespace_id) {
  std::lock_guard lock(mutex_);
  const auto* metrics = FindOrNull(cdc_table_metrics_per_namespace_, namespace_id);
  return metrics ? metrics->get() : nullptr;
}

}  // namespace master
}  // namespace yb
