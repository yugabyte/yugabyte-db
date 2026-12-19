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

#include "yb/tserver/xcluster_consumer.h"

#include <algorithm>
#include <map>
#include <set>

#include "yb/cdc/cdc_consumer.pb.h"
#include "yb/cdc/cdc_state_table.h"
#include "yb/cdc/xcluster_types.h"

#include "yb/client/client.h"
#include "yb/client/error.h"
#include "yb/client/session.h"
#include "yb/client/table_handle.h"
#include "yb/client/xcluster_client.h"
#include "yb/client/yb_op.h"
#include "yb/client/yb_table_name.h"

#include "yb/common/common_flags.h"
#include "yb/common/pg_types.h"
#include "yb/common/ql_protocol.messages.h"
#include "yb/common/wire_protocol.h"
#include "yb/common/xcluster_util.h"
#include "yb/common/ysql_utils.h"

#include "yb/gutil/map-util.h"

#include "yb/master/master_defaults.h"
#include "yb/master/master_heartbeat.pb.h"
#include "yb/master/sys_catalog_constants.h"

#include "yb/rocksdb/rate_limiter.h"
#include "yb/rpc/rpc.h"

#include "yb/cdc/cdc_service.pb.h"

#include "yb/tserver/cdc_table_poller.h"
#include "yb/tserver/tserver_xcluster_context_if.h"
#include "yb/tserver/xcluster_consumer_auto_flags_info.h"
#include "yb/tserver/xcluster_output_client.h"
#include "yb/tserver/xcluster_poller.h"

#include "yb/util/callsite_profiling.h"
#include "yb/util/flags.h"
#include "yb/util/flag_validators.h"
#include "yb/util/logging.h"
#include "yb/util/shared_lock.h"
#include "yb/util/size_literals.h"
#include "yb/util/status_log.h"
#include "yb/util/thread.h"
#include "yb/util/unique_lock.h"

using std::string;

METRIC_DEFINE_counter(server, xcluster_consumer_replication_error_count,
    "XCluster consumer replication error count", yb::MetricUnit::kUnits,
    "Number of replication errors encountered by XClusterConsumer. Replication errors are "
    "errors that require user intervention to fix, such as mismatched schemas or missing op ids.");

METRIC_DEFINE_counter(server, xcluster_consumer_apply_failure_count,
    "XCluster consumer apply failure count", yb::MetricUnit::kUnits,
    "Number of apply failures encountered by XClusterConsumer. Apply failures are "
    "errors with calling GetChanges on the source cluster.");

METRIC_DEFINE_counter(server, xcluster_consumer_poll_failure_count,
    "XCluster consumer poll failure count", yb::MetricUnit::kUnits,
    "Number of poll failures encountered by XClusterConsumer. Poll failures are "
    "errors applying changes to the target cluster.");

METRIC_DEFINE_counter(server, cdc_table_poller_local_get_changes,
    "CDC table poller local GetChanges", yb::MetricUnit::kRequests,
    "Number of GetChanges calls that the CDC table pollers made on the CDC service of their own "
    "tserver in process, in the poller's own thread, instead of as a GetChangesRpc.");

METRIC_DEFINE_counter(server, cdc_table_poller_skipped_applies,
    "CDC table poller skipped applies", yb::MetricUnit::kUnits,
    "Number of GetChanges responses with nothing for the CDC table that a CDC table poller did "
    "not pass through the output client.");

DEPRECATE_FLAG(int32, cdc_consumer_handler_thread_pool_size, "05_2024");

DEFINE_NON_RUNTIME_int32(xcluster_consumer_thread_pool_size, 0,
    "Override the max thread pool size for XClusterConsumerHandler, which is used by "
    "XClusterPoller. If set to 0, then the thread pool will use the default size (number of "
    "cpus on the system).");
TAG_FLAG(xcluster_consumer_thread_pool_size, advanced);

DEFINE_RUNTIME_int32(xcluster_safe_time_update_interval_secs, 1,
    "The interval at which xcluster safe time is computed. This controls the staleness of the data "
    "seen when performing database level xcluster consistent reads. If there is any additional lag "
    "in the replication, then it will add to the overall staleness of the data.");

DEFINE_validator(xcluster_safe_time_update_interval_secs, FLAG_GT_VALUE_VALIDATOR(0));

DEFINE_RUNTIME_int32(apply_changes_max_send_rate_mbps, 100,
    "Server-wide max apply rate for xcluster traffic.");

DEFINE_NON_RUNTIME_int32(cdc_table_poller_thread_pool_size, 0,
    "Max size of the thread pool of the CDC table pollers, which is separate from the one of the "
    "xCluster pollers. With cdc_table_poller_local_get_changes, a poller holds a thread for the "
    "whole of each GetChanges. If set to 0, then the thread pool will use the default size (number "
    "of cpus on the system).");
TAG_FLAG(cdc_table_poller_thread_pool_size, advanced);

DEFINE_RUNTIME_int32(cdc_table_poller_max_write_rate_mbps, 100,
    "Server-wide max rate at which the CDC table pollers write to the CDC tables. Separate from "
    "apply_changes_max_send_rate_mbps, which is for xCluster.");

METRIC_DEFINE_counter(server, cdc_table_poller_apply_failure_count,
    "CDC table poller apply failures", yb::MetricUnit::kRequests,
    "Number of failed writes of polled changes to a CDC table. Not counted in "
    "xcluster_consumer_apply_failure_count.");

METRIC_DEFINE_counter(server, cdc_table_poller_poll_failure_count,
    "CDC table poller poll failures", yb::MetricUnit::kRequests,
    "Number of failed GetChanges calls of the CDC table pollers. Not counted in "
    "xcluster_consumer_poll_failure_count.");

DEFINE_test_flag(bool, xcluster_disable_delete_old_pollers, false,
    "Disables the deleting of old xcluster pollers that are no longer needed.");

using namespace std::chrono_literals;

#define ACQUIRE_SHARED_LOCK_IF_ONLINE \
  SharedLock l(master_data_mutex_); \
  do { \
    if (is_shutdown_) { \
      return; \
    } \
  } while (false)

namespace yb {

namespace tserver {

namespace {
Result<SchemaVersion> ProcessSchemaVersionsAndGetMinSchemaVersion(
    const cdc::SchemaVersionsPB& versions,
    std::unordered_map<SchemaVersion, SchemaVersion>& schema_version_map) {
  schema_version_map[versions.current_producer_schema_version()] =
      versions.current_consumer_schema_version();

  auto min_schema_version = versions.current_consumer_schema_version();
  RSTATUS_DCHECK(
      versions.old_producer_schema_versions_size() == versions.old_consumer_schema_versions_size(),
      IllegalState, "Mismatch in old producer and consumer schema versions sizes");

  for (int i = 0; i < versions.old_producer_schema_versions_size(); ++i) {
    RSTATUS_DCHECK(
        versions.old_producer_schema_versions(i) < versions.current_producer_schema_version(),
        IllegalState,
        "Old producer schema version should be less than current producer schema version");
    schema_version_map[versions.old_producer_schema_versions(i)] =
        versions.old_consumer_schema_versions(i);
    min_schema_version = std::min(min_schema_version, versions.old_consumer_schema_versions(i));
  }
  return min_schema_version;
}

// The poller of the sys catalog tablet does not run on the leader of that tablet. It polls for as
// long as the master names this tserver, which is when its tablet is in the registry.
constexpr int64_t kCdcTableSysCatalogLeaderTerm = 1;
int64_t GetCdcTableSysCatalogLeaderTerm(const TabletId&) { return kCdcTableSysCatalogLeaderTerm; }

bool IsCdcTablePoller(const XClusterPoller& poller) {
  return dynamic_cast<const CdcTablePoller*>(&poller) != nullptr;
}

std::shared_future<client::YBClient*> MakeReadyClientFuture(client::YBClient& client) {
  std::promise<client::YBClient*> promise;
  promise.set_value(&client);
  return promise.get_future().share();
}
}  // namespace

Result<std::unique_ptr<XClusterConsumerIf>> CreateXClusterConsumer(
    std::function<int64_t(const TabletId&)> get_leader_term, const std::string& ts_uuid,
    client::YBClient& local_client, ConnectToPostgresFunc connect_to_pg_func,
    GetNamespaceInfoFunc get_namespace_info_func, TserverXClusterContextIf& xcluster_context,
    const scoped_refptr<MetricEntity>& server_metric_entity) {
  auto xcluster_consumer = std::make_unique<XClusterConsumer>(
      std::move(get_leader_term), ts_uuid, local_client, std::move(connect_to_pg_func),
      std::move(get_namespace_info_func), xcluster_context, server_metric_entity);

  RETURN_NOT_OK(xcluster_consumer->Init());

  return xcluster_consumer;
}

XClusterConsumer::XClusterConsumer(
    std::function<int64_t(const TabletId&)> get_leader_term, const string& ts_uuid,
    client::YBClient& local_client, ConnectToPostgresFunc connect_to_pg_func,
    GetNamespaceInfoFunc get_namespace_info_func, TserverXClusterContextIf& xcluster_context,
    const scoped_refptr<MetricEntity>& server_metric_entity)
    : get_leader_term_func_(std::move(get_leader_term)),
      rpcs_(new rpc::Rpcs),
      log_prefix_(Format("[TS $0]: ", ts_uuid)),
      local_client_(local_client),
      last_safe_time_published_at_(MonoTime::Now()),
      connect_to_pg_func_(std::move(connect_to_pg_func)),
      get_namespace_info_func_(std::move(get_namespace_info_func)),
      xcluster_context_(xcluster_context),
      cdc_state_table_(
          std::make_unique<cdc::CDCStateTable>(MakeReadyClientFuture(local_client))),
      ts_uuid_(ts_uuid) {
  rate_limiter_ = std::unique_ptr<rocksdb::RateLimiter>(rocksdb::NewGenericRateLimiter(
      FLAGS_apply_changes_max_send_rate_mbps * 1_MB));
  rate_limiter_->EnableLoggingWithDescription("XCluster Output Client");
  SetRateLimiterSpeed();

  rate_limiter_callback_ = CHECK_RESULT(RegisterFlagUpdateCallback(
      &FLAGS_apply_changes_max_send_rate_mbps, "xclusterConsumerRateLimiter",
      std::bind(&XClusterConsumer::SetRateLimiterSpeed, this)));

  auto_flags_version_handler_ = std::make_unique<AutoFlagsVersionHandler>(&local_client_);

  metric_apply_failure_count_ =
      METRIC_xcluster_consumer_apply_failure_count.Instantiate(server_metric_entity);

  metric_poll_failure_count_ =
      METRIC_xcluster_consumer_poll_failure_count.Instantiate(server_metric_entity);

  metric_replication_error_count_ =
      METRIC_xcluster_consumer_replication_error_count.Instantiate(server_metric_entity);

  cdc_table_poller_metrics_ = {
      .apply_failures =
          METRIC_cdc_table_poller_apply_failure_count.Instantiate(server_metric_entity),
      .poll_failures = METRIC_cdc_table_poller_poll_failure_count.Instantiate(server_metric_entity),
      .local_get_changes =
          METRIC_cdc_table_poller_local_get_changes.Instantiate(server_metric_entity),
      .skipped_applies = METRIC_cdc_table_poller_skipped_applies.Instantiate(server_metric_entity),
  };
}

XClusterConsumer::~XClusterConsumer() {
  Shutdown();
  SharedLock read_lock(pollers_map_mutex_);
  DCHECK(pollers_map_.empty());
}

Status XClusterConsumer::Init() {
  RETURN_NOT_OK(yb::Thread::Create(
      "XClusterConsumer", "Poll", &XClusterConsumer::RunThread, this, &run_trigger_poll_thread_));
  ThreadPoolBuilder thread_pool_builder("XClusterConsumerHandler");
  if (FLAGS_xcluster_consumer_thread_pool_size > 0) {
    thread_pool_builder.set_max_threads(FLAGS_xcluster_consumer_thread_pool_size);
  }

  return thread_pool_builder.Build(&thread_pool_);
}

void XClusterConsumer::Shutdown() {
  LOG_WITH_PREFIX(INFO) << "Shutting down XClusterConsumer";
  is_shutdown_ = true;

  YB_PROFILE(run_thread_cond_.notify_all());

  // Shutdown the pollers outside of the master_data_mutex lock to keep lock ordering the same.
  std::vector<std::shared_ptr<XClusterPoller>> pollers_to_shutdown;
  decltype(remote_clients_) clients_to_shutdown;
  ThreadPool* cdc_table_thread_pool;
  {
    std::lock_guard write_lock(master_data_mutex_);
    // Not created after this: is_shutdown_ is set.
    cdc_table_thread_pool = cdc_table_thread_pool_.get();
    producer_consumer_tablet_map_from_master_.clear();
    uuid_master_addrs_.clear();
    {
      std::lock_guard l(pollers_map_mutex_);

      clients_to_shutdown = std::move(remote_clients_);

      pollers_to_shutdown.reserve(pollers_map_.size());
      for (const auto& poller : pollers_map_) {
        pollers_to_shutdown.emplace_back(std::move(poller.second));
      }
      pollers_map_.clear();
    }
  }

  for (const auto& poller : pollers_to_shutdown) {
    poller->StartShutdown();
  }

  // A CDC table poller reading its checkpoint would otherwise hold up the thread pool shutdown.
  cdc_state_table_->Shutdown();

  if (thread_pool_) {
    thread_pool_->Shutdown();
  }
  if (cdc_table_thread_pool) {
    cdc_table_thread_pool->Shutdown();
  }

  // TODO: Shutdown the client after the thread pool shutdown, otherwise we seem to get stuck. This
  // ordering indicates some bug in the client shutdown code.

  for (auto& [replication_id, client] : clients_to_shutdown) {
    client->Shutdown();
  }

  for (const auto& poller : pollers_to_shutdown) {
    poller->CompleteShutdown();
  }

  if (run_trigger_poll_thread_) {
    WARN_NOT_OK(ThreadJoiner(run_trigger_poll_thread_.get()).Join(), "Could not join thread");
  }

  rate_limiter_callback_.Deregister();
  cdc_table_rate_limiter_callback_.Deregister();

  LOG_WITH_PREFIX(INFO) << "Shut down XClusterConsumer completed";
}

void XClusterConsumer::SetCdcTableRateLimiterSpeed() {
  WARN_NOT_OK(ResultToStatus(cdc_table_rate_limiter_->SetBytesPerSecond(
      FLAGS_cdc_table_poller_max_write_rate_mbps * 1_MB)),
      "CDC table rate limiter set bytes per second failed");
}

void XClusterConsumer::SetRateLimiterSpeed() {
  WARN_NOT_OK(ResultToStatus(rate_limiter_->SetBytesPerSecond(
      FLAGS_apply_changes_max_send_rate_mbps * 1_MB)),
      "Rate limiter set bytes per second failed");
}

void XClusterConsumer::RunThread() {
  while (true) {
    {
      UniqueLock l(shutdown_mutex_);
      if (run_thread_cond_.wait_for(
              GetLockForCondition(l), 1s, [this]() { return is_shutdown_.load(); })) {
        return;
      }
    }

    TriggerDeletionOfOldPollers();
    TriggerPollForNewTablets();

    PublishXClusterSafeTime();
  }
}

std::vector<std::string> XClusterConsumer::TEST_producer_tablets_running() const {
  SharedLock read_lock(pollers_map_mutex_);

  std::vector<TabletId> tablets;
  for (const auto& producer : pollers_map_) {
    tablets.push_back(producer.first.tablet_id);
  }
  return tablets;
}

std::vector<std::shared_ptr<XClusterPoller>> XClusterConsumer::TEST_ListPollers() const {
  std::vector<std::shared_ptr<XClusterPoller>> ret;
  {
    SharedLock read_lock(pollers_map_mutex_);
    for (const auto& producer : pollers_map_) {
      ret.push_back(producer.second);
    }
  }
  return ret;
}

std::vector<XClusterPollerStats> XClusterConsumer::GetPollerStats() const {
  std::vector<XClusterPollerStats> ret;
  SharedLock read_lock(pollers_map_mutex_);
  for (const auto& [_, poller] : pollers_map_) {
    // The stats are of xCluster replication.
    if (IsCdcTablePoller(*poller)) {
      continue;
    }
    ret.push_back(poller->GetStats());
  }
  return ret;
}

CdcTableStats XClusterConsumer::GetCdcTableStats() const {
  CdcTableStats stats;
  {
    SharedLock master_lock(master_data_mutex_);
    stats.registry_version = cdc_table_registry_.version();
    // Parallel to stats.streams.
    std::vector<xrepl::StreamId> stream_ids;
    std::unordered_map<xrepl::StreamId, size_t> stream_indexes;
    for (const auto& [stream_id, stream] : cdc_table_streams_) {
      stream_indexes.emplace(stream_id, stats.streams.size());
      stream_ids.push_back(stream_id);
      auto& stream_stats = stats.streams.emplace_back();
      stream_stats.stream_id = stream.stream_id();
      stream_stats.namespace_id = stream.namespace_id();
      stream_stats.cdc_table_id = stream.cdc_table_id();
      stream_stats.polled_table_ids.assign(
          stream.published_table_ids().begin(), stream.published_table_ids().end());
    }

    {
      SharedLock pollers_lock(pollers_map_mutex_);
      for (const auto& [producer_info, poller] : pollers_map_) {
        const auto* cdc_table_poller = dynamic_cast<const CdcTablePoller*>(poller.get());
        if (!cdc_table_poller) {
          continue;
        }
        const auto [it, inserted] =
            stream_indexes.try_emplace(producer_info.stream_id, stats.streams.size());
        if (inserted) {
          // The stream has left the registry, and the poller is about to be stopped.
          stream_ids.push_back(producer_info.stream_id);
          auto& stream_stats = stats.streams.emplace_back();
          stream_stats.stream_id = producer_info.stream_id.ToString();
          stream_stats.namespace_id = poller->GetConsumerNamespaceId();
          stream_stats.cdc_table_id = poller->GetConsumerTabletInfo().table_id;
        }
        stats.streams[it->second].pollers.push_back(cdc_table_poller->GetCdcTableStats());
      }
    }

    // Not taken with pollers_map_mutex_ held: the pollers take it with their own mutex held.
    std::lock_guard polling_lock(cdc_table_polling_mutex_);
    for (size_t i = 0; i < stats.streams.size(); ++i) {
      auto& stream_stats = stats.streams[i];
      if (const auto* safe_time = FindOrNull(cdc_table_catalog_safe_times_, stream_ids[i])) {
        stream_stats.catalog_safe_time = *safe_time;
      }
      const auto* tables_of_tablets = FindOrNull(cdc_table_tablet_tables_, stream_ids[i]);
      if (!tables_of_tablets) {
        continue;
      }
      std::set<TableId> locally_polled_table_ids;
      for (auto& poller_stats : stream_stats.pollers) {
        const auto* tables = FindOrNull(*tables_of_tablets, poller_stats.poll.producer_tablet_id);
        if (!tables) {
          continue;
        }
        for (const auto* table : *tables) {
          poller_stats.table_ids.push_back(table->table_id());
          locally_polled_table_ids.insert(table->table_id());
        }
      }
      stream_stats.locally_polled_table_ids.assign(
          locally_polled_table_ids.begin(), locally_polled_table_ids.end());
    }
  }

  for (auto& stream_stats : stats.streams) {
    // Outside the locks above: the context has a lock of its own.
    stream_stats.cdc_safe_time = xcluster_context_.GetCdcSafeTime(stream_stats.namespace_id);
    std::ranges::sort(
        stream_stats.pollers, {},
        [](const CdcTablePollerStats& poller_stats) -> const TabletId& {
          return poller_stats.poll.producer_tablet_id;
        });
  }
  std::ranges::sort(stats.streams, {}, &CdcTableStreamStats::namespace_id);
  return stats;
}

void XClusterConsumer::HandleMasterHeartbeatResponse(
    const cdc::ConsumerRegistryPB* consumer_registry, int32_t cluster_config_version) {
  // This function is called from the Master heartbeat response which means the errors in sending
  // state have been processed by the Master leader.
  error_collector_.TransitionErrorsFromSendingToSent();

  std::lock_guard write_lock_master(master_data_mutex_);
  if (is_shutdown_) {
    return;
  }

  // Only update it if the version is newer.
  if (cluster_config_version <= cluster_config_version_.load(std::memory_order_acquire)) {
    return;
  }

  cluster_config_version_.store(cluster_config_version, std::memory_order_release);
  producer_consumer_tablet_map_from_master_.clear();
  // The map also holds the CDC table tablets, which the xCluster registry does not carry.
  AddCdcTableTablets();
  decltype(uuid_master_addrs_) old_uuid_master_addrs;
  uuid_master_addrs_.swap(old_uuid_master_addrs);

  std::unordered_set<NamespaceId> target_namespaces_in_automatic_mode;
  if (!consumer_registry) {
    // A consumer that only runs CDC table pollers gets an empty registry on every new cluster
    // config version.
    LOG_IF_WITH_PREFIX(INFO, !old_uuid_master_addrs.empty() || VLOG_IS_ON(1))
        << "Given empty xCluster consumer registry: removing Pollers";
    xcluster_context_.UpdateTargetNamespacesInAutomaticModeSet(target_namespaces_in_automatic_mode);
    YB_PROFILE(run_thread_cond_.notify_all());
    return;
  }

  LOG_WITH_PREFIX(INFO) << "Updating xCluster consumer registry: "
                        << consumer_registry->DebugString();

  streams_with_local_tserver_optimization_.clear();
  ddl_queue_streams_.clear();
  stream_schema_version_map_.clear();
  stream_colocated_schema_version_map_.clear();
  min_schema_version_map_.clear();

  for (const auto& [replication_group_id_str, producer_entry_pb] :
       DCHECK_NOTNULL(consumer_registry)->producer_map()) {
    const xcluster::ReplicationGroupId replication_group_id(replication_group_id_str);

    std::vector<HostPort> hp;
    HostPortsFromPBs(producer_entry_pb.master_addrs(), &hp);
    if (ContainsKey(old_uuid_master_addrs, replication_group_id) &&
        old_uuid_master_addrs[replication_group_id] != hp) {
      // If master addresses changed, mark for YBClient update.
      changed_master_addrs_.insert(replication_group_id);
    }
    uuid_master_addrs_[replication_group_id] = std::move(hp);

    if (producer_entry_pb.automatic_ddl_mode()) {
      for (const auto& [_, stream_entry_pb] : producer_entry_pb.stream_map()) {
        const auto& consumer_table_id = stream_entry_pb.consumer_table_id();
        // In automatic mode, every namespace that is being replicated to has a stream for the table
        // sequences_data; we use the alias of that table to extract the namespace ID.
        if (xcluster::IsSequencesDataAlias(consumer_table_id)) {
          auto namespace_id = xcluster::GetReplicationNamespaceBelongsTo(consumer_table_id);
          if (namespace_id) {
            target_namespaces_in_automatic_mode.insert(*namespace_id);
          } else {
            LOG_WITH_FUNC(DFATAL) << "Bad sequences_data alias: " << consumer_table_id;
          }
        }
      }
    }

    UpdateReplicationGroupInMemState(replication_group_id, producer_entry_pb);
  }
  xcluster_context_.UpdateTargetNamespacesInAutomaticModeSet(target_namespaces_in_automatic_mode);
  // Wake up the background thread to stop old pollers and start new ones.
  YB_PROFILE(run_thread_cond_.notify_all());
}

void XClusterConsumer::HandleCdcTableRegistry(const cdc::CdcTablePollerRegistryPB& registry) {
  std::lock_guard write_lock_master(master_data_mutex_);
  if (is_shutdown_ || registry.version() == cdc_table_registry_.version()) {
    return;
  }
  if (auto status = InitCdcTablePolling(); !status.ok()) {
    // The registry version is not stored, so the master sends the registry again.
    LOG_WITH_PREFIX(WARNING) << "Cannot start CDC table polling: " << status;
    return;
  }
  LOG_WITH_PREFIX(INFO) << "Updating CDC table poller registry: " << registry.ShortDebugString();
  auto new_registry = registry;
  for (const auto& stream_id : registry.unloaded_stream_ids()) {
    // Its pollers go on until the master sends another entry, or no longer lists the stream.
    const auto it = std::ranges::find(
        cdc_table_registry_.streams(), stream_id,
        [](const auto& stream) { return stream.stream_id(); });
    if (it != cdc_table_registry_.streams().end()) {
      *new_registry.add_streams() = *it;
    }
  }
  cdc_table_registry_ = std::move(new_registry);

  auto& tablet_infos = producer_consumer_tablet_map_from_master_;
  for (auto it = tablet_infos.begin(); it != tablet_infos.end();) {
    it = it->is_cdc_table ? tablet_infos.erase(it) : std::next(it);
  }
  AddCdcTableTablets();

  // Only now, so that the master resends a registry that we did not get to apply.
  cdc_table_registry_version_.store(registry.version(), std::memory_order_release);
  YB_PROFILE(run_thread_cond_.notify_all());
}

Status XClusterConsumer::InitCdcTablePolling() {
  if (cdc_table_thread_pool_) {
    return Status::OK();
  }
  cdc_table_rate_limiter_.reset(rocksdb::NewGenericRateLimiter(
      FLAGS_cdc_table_poller_max_write_rate_mbps * 1_MB));
  cdc_table_rate_limiter_->EnableLoggingWithDescription("CDC Table Output Client");
  cdc_table_rate_limiter_callback_ = VERIFY_RESULT(RegisterFlagUpdateCallback(
      &FLAGS_cdc_table_poller_max_write_rate_mbps, "cdcTablePollerRateLimiter",
      std::bind(&XClusterConsumer::SetCdcTableRateLimiterSpeed, this)));
  ThreadPoolBuilder thread_pool_builder("CdcTablePoller");
  if (FLAGS_cdc_table_poller_thread_pool_size > 0) {
    thread_pool_builder.set_max_threads(FLAGS_cdc_table_poller_thread_pool_size);
  }
  return thread_pool_builder.Build(&cdc_table_thread_pool_);
}

void XClusterConsumer::HandleCdcTableCatalogSafeTimes(
    const cdc::CdcTableCatalogSafeTimesPB& safe_times) {
  SharedLock read_lock_master(master_data_mutex_);
  // For another registry than the one the pollers take their replica identities from.
  if (safe_times.registry_version() != cdc_table_registry_.version()) {
    return;
  }
  std::lock_guard l(cdc_table_polling_mutex_);
  for (const auto& entry : safe_times.safe_times()) {
    auto stream_id = xrepl::StreamId::FromString(entry.stream_id());
    if (!stream_id.ok()) {
      LOG_WITH_PREFIX(DFATAL) << "Invalid stream id in CDC table catalog safe times: "
                              << entry.stream_id();
      continue;
    }
    auto& safe_time = cdc_table_catalog_safe_times_[*stream_id];
    const HybridTime new_safe_time(entry.safe_time());
    if (!safe_time.is_valid() || safe_time < new_safe_time) {
      safe_time = new_safe_time;
    }
  }
}

void XClusterConsumer::FillCdcTableGetChangesOptions(
    const xrepl::StreamId& stream_id, const TabletId& tablet_id,
    cdc::GetChangesCdcTableOptionsPB* options) const {
  std::lock_guard l(cdc_table_polling_mutex_);
  // Until the master has said how far the catalog changes are applied, nothing is asked for.
  const auto safe_time_it = cdc_table_catalog_safe_times_.find(stream_id);
  options->set_max_commit_time(
      safe_time_it != cdc_table_catalog_safe_times_.end() ? safe_time_it->second.ToUint64() : 0);

  const auto stream_it = cdc_table_tablet_tables_.find(stream_id);
  if (stream_it == cdc_table_tablet_tables_.end()) {
    return;
  }
  const auto tablet_it = stream_it->second.find(tablet_id);
  if (tablet_it == stream_it->second.end()) {
    return;
  }
  for (const auto* polled_table : tablet_it->second) {
    auto* table = options->add_tables();
    table->set_table_id(polled_table->table_id());
    *table->mutable_replica_identities() = polled_table->replica_identities();
  }
}

void XClusterConsumer::AddCdcTableTablets() {
  {
    auto registry = std::make_shared<const cdc::CdcTablePollerRegistryPB>(cdc_table_registry_);
    decltype(cdc_table_tablet_tables_) tablet_tables;
    for (const auto& stream : registry->streams()) {
      auto stream_id = xrepl::StreamId::FromString(stream.stream_id());
      if (!stream_id.ok()) {
        continue;
      }
      auto& tables_of_tablets = tablet_tables[*stream_id];
      for (const auto& polled_table : stream.polled_tables()) {
        for (const auto& tablet_id : polled_table.tablet_ids()) {
          tables_of_tablets[tablet_id].push_back(&polled_table);
        }
      }
    }
    std::lock_guard l(cdc_table_polling_mutex_);
    cdc_table_tablet_tables_ = std::move(tablet_tables);
    cdc_table_polling_registry_ = std::move(registry);
    for (auto it = cdc_table_catalog_safe_times_.begin();
         it != cdc_table_catalog_safe_times_.end();) {
      it = cdc_table_tablet_tables_.contains(it->first) ? std::next(it)
                                                        : cdc_table_catalog_safe_times_.erase(it);
    }
  }

  cdc_table_streams_.clear();
  for (const auto& stream : cdc_table_registry_.streams()) {
    auto stream_id = xrepl::StreamId::FromString(stream.stream_id());
    if (!stream_id.ok()) {
      LOG_WITH_PREFIX(DFATAL) << "Invalid stream id in CDC table poller registry: "
                              << stream.stream_id();
      continue;
    }
    cdc_table_streams_[*stream_id] = stream;

    auto add_tablet = [this, &stream, &stream_id](const TabletId& tablet_id)
                          REQUIRES(master_data_mutex_) {
      producer_consumer_tablet_map_from_master_.emplace(xcluster::XClusterTabletInfo{
          .producer_tablet_info =
              {xcluster::kCdcTableReplicationGroupId, *stream_id, tablet_id, /* table_id= */ ""},
          .consumer_tablet_info = {tablet_id, stream.cdc_table_id()},
          .disable_stream = false,
          .automatic_ddl_mode = false,
          .is_cdc_table = true});
    };
    for (const auto& tablet_id : stream.tablet_ids()) {
      add_tablet(tablet_id);
    }
    // No tserver hosts the sys catalog tablet, so the master names the one to poll it.
    if (stream.poll_sys_catalog() && stream.sys_catalog_poller_ts_uuid() == ts_uuid_) {
      add_tablet(master::kSysCatalogTabletId);
    }
  }
}

void XClusterConsumer::StartCdcTablePoller(
    const xcluster::XClusterTabletInfo& tablet_info, int64_t leader_term) {
  const auto& producer_tablet_info = tablet_info.producer_tablet_info;
  const auto* stream = FindOrNull(cdc_table_streams_, producer_tablet_info.stream_id);
  if (!stream) {
    LOG_WITH_PREFIX(DFATAL) << "No CDC table stream for " << producer_tablet_info.ToString();
    return;
  }

  const bool is_sys_catalog = producer_tablet_info.tablet_id == master::kSysCatalogTabletId;
  std::function<int64_t(const TabletId&)> get_leader_term = get_leader_term_func_;
  if (is_sys_catalog) {
    get_leader_term = GetCdcTableSysCatalogLeaderTerm;
  }
  auto poller = std::make_shared<CdcTablePoller>(
      producer_tablet_info, tablet_info.consumer_tablet_info, stream->namespace_id(),
      cdc_table_thread_pool_.get(), rpcs_.get(), local_client_, this, leader_term,
      std::move(get_leader_term), ts_uuid_, *cdc_state_table_);
  std::optional<cdc::CdcTablePollerPositionPB> start_position;
  std::vector<TabletId> split_ancestor_tablet_ids;
  for (const auto& tablet_start : stream->tablet_starts()) {
    if (tablet_start.tablet_id() == producer_tablet_info.tablet_id) {
      if (tablet_start.has_position()) {
        start_position = tablet_start.position();
      }
      split_ancestor_tablet_ids.assign(
          tablet_start.split_ancestor_tablet_ids().begin(),
          tablet_start.split_ancestor_tablet_ids().end());
      break;
    }
  }
  // The sys catalog tablet only returns changes of the catalog tables of the stream.
  poller->InitCdcTablePoller(
      cdc_table_rate_limiter_.get(),
      is_sys_catalog
          ? std::nullopt
          : std::make_optional<std::unordered_set<TableId>>(
                stream->published_table_ids().begin(), stream->published_table_ids().end()),
      std::move(start_position), std::move(split_ancestor_tablet_ids));

  LOG_WITH_PREFIX(INFO) << "Start polling tablet " << producer_tablet_info.tablet_id
                        << " of stream " << producer_tablet_info.stream_id
                        << " into CDC table " << stream->cdc_table_id();
  pollers_map_[producer_tablet_info] = poller;
  // Not added to error_collector_: its errors are reported to the master per xCluster replication
  // group, and this poller belongs to none.
  poller->StartPolling();
}

void XClusterConsumer::FillCdcTableSplitReports(
    google::protobuf::RepeatedPtrField<cdc::CdcTableSplitReportPB>* reports) {
  if (!FLAGS_TEST_cdcsdk_enable_cdc_table) {
    return;
  }
  SharedLock read_lock(pollers_map_mutex_);
  for (const auto& [producer_info, poller] : pollers_map_) {
    auto* cdc_table_poller = dynamic_cast<CdcTablePoller*>(poller.get());
    if (!cdc_table_poller) {
      continue;
    }
    auto position = cdc_table_poller->GetSplitPosition();
    if (!position) {
      continue;
    }
    auto* report = reports->Add();
    report->set_stream_id(producer_info.stream_id.ToString());
    report->set_tablet_id(producer_info.tablet_id);
    *report->mutable_position() = std::move(*position);
  }
}

void XClusterConsumer::FillCdcTableSafeTimeReport(cdc::CdcTableSafeTimeReportPB* report) {
  // By stream: the minimum safe time, and the tablets of the pollers it is the minimum of. Each
  // safe time is read once, so that a tablet is only reported with a time that is in the minimum.
  std::map<xrepl::StreamId, std::pair<HybridTime, std::vector<TabletId>>> streams;
  {
    SharedLock read_lock(pollers_map_mutex_);
    for (const auto& [producer_info, poller] : pollers_map_) {
      if (!IsCdcTablePoller(*poller)) {
        continue;
      }
      // Invalid until the poller has applied a response, and once it stops.
      const auto safe_time = poller->GetSafeTime();
      if (safe_time.is_special()) {
        continue;
      }
      auto& [min_safe_time, tablet_ids] =
          streams.try_emplace(producer_info.stream_id, HybridTime::kMax, std::vector<TabletId>())
              .first->second;
      min_safe_time = std::min(min_safe_time, safe_time);
      tablet_ids.push_back(producer_info.tablet_id);
    }
  }
  std::map<xrepl::StreamId, std::vector<TabletId>> covered_tablets;
  for (auto& [stream_id, entry] : streams) {
    std::ranges::sort(entry.second);
    covered_tablets.emplace(stream_id, entry.second);
  }

  std::lock_guard l(cdc_table_safe_time_report_mutex_);
  // An empty set is reported as well: the master must drop what this tserver reported before.
  if (cdc_table_cover_seqno_ == 0 || covered_tablets != cdc_table_covered_tablets_) {
    ++cdc_table_cover_seqno_;
    cdc_table_covered_tablets_ = std::move(covered_tablets);
  }
  report->set_cover_seqno(cdc_table_cover_seqno_);
  const bool has_tablets = cdc_table_acked_cover_seqno_ != cdc_table_cover_seqno_;
  report->set_has_tablets(has_tablets);
  for (auto& [stream_id, entry] : streams) {
    auto* stream = report->add_streams();
    stream->set_stream_id(stream_id.ToString());
    stream->set_safe_time(entry.first.ToUint64());
    if (has_tablets) {
      for (auto& tablet_id : entry.second) {
        stream->add_tablet_ids(std::move(tablet_id));
      }
    }
  }
}

void XClusterConsumer::HandleCdcTableSafeTimeAck(std::optional<uint64_t> acked_cover_seqno) {
  std::lock_guard l(cdc_table_safe_time_report_mutex_);
  cdc_table_acked_cover_seqno_ = acked_cover_seqno;
}

// NOTE: This happens on TS.heartbeat, so it needs to finish quickly
void XClusterConsumer::UpdateReplicationGroupInMemState(
    const xcluster::ReplicationGroupId& replication_group_id,
    const yb::cdc::ProducerEntryPB& producer_entry_pb) {
  auto_flags_version_handler_->InsertOrUpdate(
      replication_group_id, producer_entry_pb.compatible_auto_flag_config_version(),
      producer_entry_pb.validated_auto_flags_config_version());

  for (const auto& [stream_id_str, stream_entry_pb] : producer_entry_pb.stream_map()) {
    auto stream_id_result = xrepl::StreamId::FromString(stream_id_str);
    if (!stream_id_result) {
      LOG_WITH_PREFIX_AND_FUNC(WARNING) << "Invalid stream id: " << stream_id_str;
      continue;
    }
    auto& stream_id = *stream_id_result;

    if (stream_entry_pb.local_tserver_optimized()) {
      LOG_WITH_PREFIX(INFO) << Format("Stream $0 will use local tserver optimization", stream_id);
      streams_with_local_tserver_optimization_.insert(stream_id);
    }
    if (stream_entry_pb.is_ddl_queue_table()) {
      LOG(INFO) << Format("Stream $0 is a ddl_queue stream", stream_id);
      ddl_queue_streams_.insert(stream_id);
    }

    if (stream_entry_pb.has_schema_versions()) {
      auto& schema_version_map = stream_schema_version_map_[stream_id];
      auto schema_versions = stream_entry_pb.schema_versions();
      ProcessStreamSchemaVersions(
          stream_id, stream_entry_pb.consumer_table_id(), schema_versions, schema_version_map);
    }

    for (const auto& [colocated_id, versions] : stream_entry_pb.colocated_schema_versions()) {
      auto& schema_version_map = stream_colocated_schema_version_map_[stream_id][colocated_id];
      ProcessStreamSchemaVersions(
          stream_id, stream_entry_pb.consumer_table_id(), versions, schema_version_map,
          colocated_id);
    }

    for (const auto& [consumer_tablet_id, producer_tablet_list] :
         stream_entry_pb.consumer_producer_tablet_map()) {
      for (const auto& producer_tablet_id : producer_tablet_list.tablets()) {
        auto xCluster_tablet_info = xcluster::XClusterTabletInfo{
            .producer_tablet_info =
                {replication_group_id, stream_id, producer_tablet_id,
                 stream_entry_pb.producer_table_id()},
            .consumer_tablet_info = {consumer_tablet_id, stream_entry_pb.consumer_table_id()},
            .disable_stream = producer_entry_pb.disable_stream(),
            .automatic_ddl_mode = producer_entry_pb.automatic_ddl_mode()};
        producer_consumer_tablet_map_from_master_.emplace(std::move(xCluster_tablet_info));
      }
    }
  }
}

void XClusterConsumer::ProcessStreamSchemaVersions(
    const xrepl::StreamId& stream_id, const TableId& consumer_table_id,
    const cdc::SchemaVersionsPB& schema_versions,
    std::unordered_map<SchemaVersion, SchemaVersion>& schema_version_map,
    const ColocationId& colocation_id) {
  auto min_schema_version_result =
      ProcessSchemaVersionsAndGetMinSchemaVersion(schema_versions, schema_version_map);
  if (!min_schema_version_result) {
    LOG_WITH_PREFIX(ERROR) << Format(
        "Failed to process schema versions for stream $0: $1", stream_id,
        min_schema_version_result);
    return;
  }
  min_schema_version_map_[std::make_pair(consumer_table_id, colocation_id)] =
      *min_schema_version_result;
}

SchemaVersion XClusterConsumer::GetMinXClusterSchemaVersion(const TableId& table_id,
    const ColocationId& colocation_id) {
  SharedLock l(master_data_mutex_);
  if (!is_shutdown_) {
    auto iter = min_schema_version_map_.find(make_pair(table_id, colocation_id));
    if (iter != min_schema_version_map_.end()) {
      VLOG_WITH_FUNC(4) << Format("XCluster min schema version for $0,$1:$2",
          table_id, colocation_id, iter->second);
      return iter->second;
    }

    VLOG_WITH_FUNC(4) << Format("XCluster tableid,colocationid pair not found in registry: $0,$1",
        table_id, colocation_id);
  }

  return cdc::kInvalidSchemaVersion;
}

Result<std::shared_ptr<client::XClusterRemoteClientHolder>> XClusterConsumer::CreateSourceClient(
    const xcluster::ReplicationGroupId& replication_group_id) {
  auto* master_addrs = FindOrNull(uuid_master_addrs_, replication_group_id);
  RSTATUS_DCHECK(
      master_addrs, NotFound, "Master address not found for $0", replication_group_id);
  return client::XClusterRemoteClientHolder::Create(replication_group_id, *master_addrs);
}

void XClusterConsumer::TriggerPollForNewTablets() {
  // TODO(#24924): Check if our config is stale before starting new pollers.

  ACQUIRE_SHARED_LOCK_IF_ONLINE;

  int32_t current_cluster_config_version = cluster_config_version();
  // Creating a source client blocks for up to cdc_read_rpc_timeout_ms, so try once per group.
  std::unordered_set<xcluster::ReplicationGroupId> groups_without_source_client;

  for (const auto& entry : producer_consumer_tablet_map_from_master_) {
    const auto& producer_tablet_info = entry.producer_tablet_info;
    const auto& consumer_tablet_info = entry.consumer_tablet_info;
    const auto& replication_group_id = producer_tablet_info.replication_group_id;
    // A CDC table entry names the polled tablet as the consumer tablet, so its poller runs where
    // that tablet's leader is. The sys catalog tablet is the exception, see AddCdcTableTablets.
    const bool is_cdc_table_sys_catalog =
        entry.is_cdc_table && producer_tablet_info.tablet_id == master::kSysCatalogTabletId;
    const auto get_leader_term = [this, is_cdc_table_sys_catalog, &consumer_tablet_info] {
      return is_cdc_table_sys_catalog ? kCdcTableSysCatalogLeaderTerm
                                      : get_leader_term_func_(consumer_tablet_info.tablet_id);
    };
    bool start_polling;
    {
      SharedLock read_lock_pollers(pollers_map_mutex_);
      // Iff we are the leader we will get a valid term.
      start_polling =
          !pollers_map_.contains(producer_tablet_info) &&
          get_leader_term() != yb::OpId::kUnknownTerm;

      // Update the Master Addresses, if altered after setup.
      if (ContainsKey(remote_clients_, replication_group_id) &&
          changed_master_addrs_.count(replication_group_id) > 0) {
        auto status = remote_clients_[replication_group_id]->SetMasterAddresses(
            uuid_master_addrs_[replication_group_id]);
        if (status.ok()) {
          changed_master_addrs_.erase(replication_group_id);
        } else {
          LOG_WITH_PREFIX(WARNING) << "Problem Setting Master Addresses for "
                                   << replication_group_id << ": " << status.ToString();
        }
      }
    }
    if (start_polling) {
      if (groups_without_source_client.contains(replication_group_id)) {
        continue;
      }
      std::lock_guard write_lock_pollers(pollers_map_mutex_);
      const auto leader_term = get_leader_term();

      // Check again, since we unlocked.
      start_polling =
          !pollers_map_.contains(producer_tablet_info) && leader_term != yb::OpId::kUnknownTerm;
      if (start_polling && entry.is_cdc_table) {
        StartCdcTablePoller(entry, leader_term);
        continue;
      }
      if (start_polling) {
        // This is a new tablet, trigger a poll.
        // See if we need to create a new client connection.
        // A disabled stream's poller never polls, so it doesn't need a source client.
        auto source_client = FindPtrOrNull(remote_clients_, replication_group_id);
        if (!source_client && !entry.disable_stream) {
          auto result = CreateSourceClient(replication_group_id);
          if (!result.ok()) {
            LOG(WARNING) << "Could not create source client for " << replication_group_id << ": "
                         << result.status();
            groups_without_source_client.insert(replication_group_id);
            continue;  // Try again on the next heartbeat.
          }
          source_client = remote_clients_[replication_group_id] = std::move(*result);
        }

        // Now create the poller.
        bool use_local_tserver =
            streams_with_local_tserver_optimization_.contains(producer_tablet_info.stream_id);

        NamespaceId consumer_namespace_id;
        NamespaceName consumer_namespace_name;
        auto consumer_table_id = consumer_tablet_info.table_id;
        if (xcluster::IsSequencesDataAlias(consumer_table_id)) {
          auto namespace_id_result = xcluster::GetReplicationNamespaceBelongsTo(consumer_table_id);
          if (namespace_id_result) {
            consumer_namespace_id = *namespace_id_result;
            // We don't need consumer_namespace_name for sequence streams so don't bother computing
            // it.
            consumer_namespace_name = "<unknown>";
          } else {
            LOG(DFATAL) << "Malformed sequences_data alias table ID: " << consumer_table_id
                        << "; skipping creation of a poller for a tablet belonging to that table: "
                        << consumer_tablet_info.tablet_id;
            continue;
          }
        } else {
          auto namespace_info_result = get_namespace_info_func_(consumer_tablet_info.tablet_id);
          if (!namespace_info_result.ok()) {
            LOG(WARNING) << "Could not get namespace info for tablet "
                         << consumer_tablet_info.tablet_id << ": "
                         << namespace_info_result.status().ToString();
            continue;  // Don't finish creation.  Try again on the next RunThread().
          }
          consumer_namespace_id = namespace_info_result->first;
          consumer_namespace_name = namespace_info_result->second;
        }

        auto xcluster_poller = std::make_shared<XClusterPoller>(
            producer_tablet_info, consumer_tablet_info, consumer_namespace_id,
            auto_flags_version_handler_->GetAutoFlagsCompatibleVersion(
                producer_tablet_info.replication_group_id),
            thread_pool_.get(), rpcs_.get(), local_client_, source_client, this, leader_term,
            get_leader_term_func_, entry.automatic_ddl_mode, entry.disable_stream, ts_uuid_);

        if (ddl_queue_streams_.contains(producer_tablet_info.stream_id)) {
          auto source_namespace_id = GetNamespaceIdFromYsqlTableId(producer_tablet_info.table_id);
          if (!source_namespace_id.ok()) {
            LOG(WARNING) << "Could not get source namespace id for table "
                         << producer_tablet_info.table_id << ": "
                         << source_namespace_id.status().ToString();
            continue;  // Don't finish creation.  Try again on the next RunThread().
          }
          xcluster_poller->InitDDLQueuePoller(
              use_local_tserver, rate_limiter_.get(), consumer_namespace_name, *source_namespace_id,
              xcluster_context_, connect_to_pg_func_);
        } else {
          xcluster_poller->Init(use_local_tserver, rate_limiter_.get());
        }

        UpdatePollerSchemaVersionMaps(xcluster_poller, producer_tablet_info.stream_id);

        LOG_WITH_PREFIX(INFO) << Format(
            "Start polling for producer tablet $0, consumer tablet $1", producer_tablet_info,
            consumer_tablet_info.tablet_id);
        pollers_map_[producer_tablet_info] = xcluster_poller;

        error_collector_.AddPoller(xcluster_poller->GetPollerId());
        xcluster_poller->SchedulePoll();
      }
    }

    // Notify existing pollers only if there was a cluster config refresh since last time.
    if (current_cluster_config_version > last_polled_at_cluster_config_version_) {
      SharedLock read_lock_pollers(pollers_map_mutex_);
      auto xcluster_poller = FindPtrOrNull(pollers_map_, producer_tablet_info);
      if (xcluster_poller) {
        UpdatePollerSchemaVersionMaps(xcluster_poller, producer_tablet_info.stream_id);
      }
    }
  }

  last_polled_at_cluster_config_version_ = current_cluster_config_version;
}

void XClusterConsumer::UpdatePollerSchemaVersionMaps(
    std::shared_ptr<XClusterPoller> xcluster_poller, const xrepl::StreamId& stream_id) const {
  auto schema_versions = FindOrNull(stream_schema_version_map_, stream_id);
  if (schema_versions) {
    xcluster_poller->UpdateSchemaVersions(*schema_versions);
  }

  auto colocated_schema_versions = FindOrNull(stream_colocated_schema_version_map_, stream_id);
  if (colocated_schema_versions) {
    xcluster_poller->UpdateColocatedSchemaVersionMap(*colocated_schema_versions);
  }
}

void XClusterConsumer::TriggerDeletionOfOldPollers() {
  // Shutdown outside of master_data_mutex_ lock, to not block any heartbeats.
  std::vector<std::shared_ptr<client::XClusterRemoteClientHolder>> clients_to_delete;
  std::vector<std::shared_ptr<XClusterPoller>> pollers_to_shutdown;
  // Paused ddl_queue pollers blocked inside a replicated DDL that cannot finish while paused. This
  // is level triggered: a DDL can start after the pause flag was set (a poll cycle already in
  // flight still runs its DDLs), and a terminate can fail, so re-check on every pass.
  std::vector<std::shared_ptr<XClusterPoller>> pollers_to_kill_ddl_backend;
  {
    ACQUIRE_SHARED_LOCK_IF_ONLINE;
    std::lock_guard write_lock_pollers(pollers_map_mutex_);
    for (auto it = pollers_map_.cbegin(); it != pollers_map_.cend();) {
      const xcluster::ProducerTabletInfo producer_info = it->first;
      std::shared_ptr<XClusterPoller> poller = it->second;
      // Check if we need to delete this poller.
      std::string reason;
      const bool should_continue_polling = ShouldContinuePolling(producer_info, *poller, reason);
      if (poller->ShouldKillStuckDdlBackend()) {
        pollers_to_kill_ddl_backend.emplace_back(poller);
      }
      if (should_continue_polling) {
        ++it;
        continue;
      }

      const xcluster::ConsumerTabletInfo& consumer_info = poller->GetConsumerTabletInfo();

      LOG_WITH_PREFIX(INFO) << Format(
          "Stop polling for producer tablet $0, consumer tablet $1. Reason: $2.", producer_info,
          consumer_info.tablet_id, reason);
      pollers_to_shutdown.emplace_back(poller);
      it = pollers_map_.erase(it);

      // Check if no more objects with this ReplicationGroup exist after registry refresh. A CDC
      // table poller belongs to no xCluster replication group.
      if (!IsCdcTablePoller(*poller) &&
          !ContainsKey(uuid_master_addrs_, producer_info.replication_group_id)) {
        auto_flags_version_handler_->Delete(producer_info.replication_group_id);

        auto clients_it = remote_clients_.find(producer_info.replication_group_id);
        if (clients_it != remote_clients_.end()) {
          clients_to_delete.emplace_back(clients_it->second);
          remote_clients_.erase(clients_it);
        }
      }
    }

    // These pollers are no longer in pollers_map_, so ShouldContinuePolling does not update their
    // pause state. Do it here so a stuck DDL on them is also killed when the stream is paused.
    for (auto it = ddl_queue_pollers_with_deferred_shutdown_.begin();
         it != ddl_queue_pollers_with_deferred_shutdown_.end();) {
      const auto& poller = *it;
      DCHECK(poller->IsDdlQueuePoller());
      if (poller->IsShutdownComplete()) {
        it = ddl_queue_pollers_with_deferred_shutdown_.erase(it);
        continue;
      }
      const auto& master_it =
          producer_consumer_tablet_map_from_master_.find(poller->GetProducerTabletInfo());
      if (master_it != producer_consumer_tablet_map_from_master_.end()) {
        poller->SetPaused(master_it->disable_stream);
        if (poller->ShouldKillStuckDdlBackend()) {
          pollers_to_kill_ddl_backend.emplace_back(poller);
        }
      }
      ++it;
    }
  }

  for (const auto& poller : pollers_to_kill_ddl_backend) {
    poller->KillStuckDdlBackend();
  }

  for (const auto& poller : pollers_to_shutdown) {
    poller->StartShutdown();
  }

  for (const auto& poller : pollers_to_shutdown) {
    poller->CompleteShutdown();
  }

  for (const auto& poller : pollers_to_shutdown) {
    if (!poller->IsShutdownComplete()) {
      DCHECK(poller->IsDdlQueuePoller());
      ddl_queue_pollers_with_deferred_shutdown_.emplace_back(poller);
    }
  }

  for (const auto& poller : pollers_to_shutdown) {
    error_collector_.RemovePoller(poller->GetPollerId());
  }

  for (const auto& client : clients_to_delete) {
    client->Shutdown();
  }
}

bool XClusterConsumer::ShouldContinuePolling(
    const xcluster::ProducerTabletInfo producer_tablet_info, XClusterPoller& poller,
    std::string& reason) {
  if (FLAGS_TEST_xcluster_disable_delete_old_pollers) {
    return true;
  }

  if (!poller.ShouldContinuePolling()) {
    reason = "the Poller failed or is stuck";
    return false;
  }

  const auto& it = producer_consumer_tablet_map_from_master_.find(producer_tablet_info);
  // We either no longer need to poll for this tablet, or a different tablet should be polling
  // for it now instead of this one (due to a local tablet split).
  if (it == producer_consumer_tablet_map_from_master_.end()) {
    reason = "the Poller is no longer needed";
    return false;
  }
  if (it->consumer_tablet_info.tablet_id != poller.GetConsumerTabletInfo().tablet_id) {
    reason = "the consumer tablet changed";
    return false;
  }

  poller.SetPaused(it->disable_stream);

  return true;
}

std::string XClusterConsumer::LogPrefix() { return log_prefix_; }

int32_t XClusterConsumer::cluster_config_version() const {
  return cluster_config_version_.load(std::memory_order_acquire);
}

Status XClusterConsumer::ReloadCertificates() {
  SharedLock read_lock(pollers_map_mutex_);
  for (const auto& [_, client] : remote_clients_) {
    RETURN_NOT_OK(client->ReloadCertificates());
  }

  return Status::OK();
}

void XClusterConsumer::PublishXClusterSafeTime() {
  typeof(safe_time_callbacks_) callbacks;
  {
    std::lock_guard l(safe_time_callback_mutex_);
    callbacks.swap(safe_time_callbacks_);
  }

  auto s = PublishXClusterSafeTimeInternal();

  if (s.ok()) {
    for (auto& callback : callbacks) {
      callback();
    }
  } else {
    YB_LOG_EVERY_N(WARNING, 10) << "PublishXClusterSafeTime failed: " << s;

    // Retry the callbacks on the next iteration.
    std::lock_guard l(safe_time_callback_mutex_);
    safe_time_callbacks_.insert(
        safe_time_callbacks_.end(), std::make_move_iterator(callbacks.begin()),
        std::make_move_iterator(callbacks.end()));
  }
}

Status XClusterConsumer::PublishXClusterSafeTimeInternal() {
  if (is_shutdown_ || !xcluster_context_.SafeTimeComputationRequired()) {
    return Status::OK();
  }

  std::lock_guard l(safe_time_update_mutex_);

  int wait_time = FLAGS_xcluster_safe_time_update_interval_secs;
  if (wait_time <= 0 || MonoTime::Now() - last_safe_time_published_at_ < wait_time * 1s) {
    return Status::OK();
  }

  std::unordered_map<xcluster::ProducerTabletInfo, HybridTime> safe_time_map;
  {
    SharedLock read_lock(pollers_map_mutex_);
    for (auto& [producer_info, poller] : pollers_map_) {
      // The safe times of the CDC table pollers go to the master in the heartbeat instead, see
      // FillCdcTableSafeTimeReport.
      if (!IsCdcTablePoller(*poller) &&
          xcluster_context_.SafeTimeComputationRequired(poller->GetConsumerNamespaceId())) {
        auto safe_time = poller->GetSafeTime();
        VLOG_IF_WITH_FUNC(2, safe_time.is_special()) << Format(
            "Found special safe time for producer tablet $0: $1", producer_info, safe_time);
        if (!safe_time.is_special()) {
          safe_time_map[producer_info] = safe_time;
        }
      }
    }
  }

  if (safe_time_map.empty()) {
    last_safe_time_published_at_ = MonoTime::Now();
    return Status::OK();
  }

  static const client::YBTableName safe_time_table_name(
      YQL_DATABASE_CQL, master::kSystemNamespaceName, master::kXClusterSafeTimeTableName);

  if (!xcluster_safe_time_table_ready_) {
    // Master has not created the table yet. Nothing to do for now.
    if (!VERIFY_RESULT(local_client_.TableExists(safe_time_table_name))) {
      return Status::OK();
    }
    RETURN_NOT_OK(local_client_.WaitForCreateTableToFinish(safe_time_table_name));

    xcluster_safe_time_table_ready_ = true;
  }

  if (!safe_time_table_) {
    auto table = std::make_unique<client::TableHandle>();
    RETURN_NOT_OK(table->Open(safe_time_table_name, &local_client_));
    safe_time_table_.swap(table);
  }

  auto session = local_client_.NewSession(local_client_.default_rpc_timeout());
  for (auto& [producer_info, safe_time] : safe_time_map) {
    RSTATUS_DCHECK(
        !safe_time.is_special(), IllegalState,
        Format("Unexpected safe time for $0: $1", producer_info, safe_time.ToDebugString()));
    const auto safe_time_uint64 = safe_time.ToUint64();
    const auto key =
        VERIFY_RESULT(xcluster::SafeTimeTablePK::FromProducerTabletInfo(producer_info));

    const auto op = safe_time_table_->NewWriteOp(
        session->arena(), QLWriteRequestPB::QL_STMT_INSERT);
    auto* const req = op->mutable_request();
    QLAddStringHashValue(req, key.replication_group_id_column_value().ToString());
    QLAddStringHashValue(req, key.tablet_id_column_value());
    safe_time_table_->AddInt64ColumnValue(req, master::kXCSafeTime, safe_time_uint64);

    // Ensure that we only update the row if the safe time is greater than the current value.
    auto condition = req->mutable_if_expr()->mutable_condition();
    condition->set_op(QL_OP_OR);
    safe_time_table_->AddCondition(condition, QL_OP_NOT_EXISTS);
    safe_time_table_->AddInt64Condition(
        condition, master::kXCSafeTime, QL_OP_LESS_THAN, safe_time_uint64);
    // Add ref for the columns since we need to fetch it to evaluate the condition.
    req->mutable_column_refs()->add_ids(safe_time_table_->ColumnId(master::kXCSafeTime));

    VLOG_WITH_FUNC(2) << "Key: " << key.ToString()
                      << ", Producer TableId: " << producer_info.table_id
                      << ", Producer TabletId: " << producer_info.tablet_id
                      << ", SafeTime: " << safe_time.ToDebugString();
    session->Apply(std::move(op));
  }

  // TODO(async_flush): https://github.com/yugabyte/yugabyte-db/issues/12173
  // We dont use TEST_Flush here since it gets stuck on shutdown (#19402).
  auto future = session->FlushFuture();
  SCHECK(
      future.wait_for(local_client_.default_rpc_timeout().ToSteadyDuration()) ==
          std::future_status::ready,
      IllegalState, "Failed to flush to XClusterSafeTime table");

  RETURN_NOT_OK_PREPEND(future.get().status, "Failed to flush to XClusterSafeTime table");

  last_safe_time_published_at_ = MonoTime::Now();

  return Status::OK();
}

void XClusterConsumer::AddSafeTimePublishCallback(std::function<void()> callback) {
  std::lock_guard l(safe_time_callback_mutex_);
  safe_time_callbacks_.push_back(std::move(callback));
}

void XClusterConsumer::StoreReplicationError(
    const XClusterPollerId& poller_id, ReplicationErrorPb error,
    const std::string& error_detail) {
  error_collector_.StoreError(poller_id, error, error_detail);
  if (error != ReplicationErrorPb::REPLICATION_OK &&
      error != ReplicationErrorPb::REPLICATION_PAUSED) {
    metric_replication_error_count_->Increment();
  }
}

// This happens on TS.heartbeat request, so it needs to finish quickly.
void XClusterConsumer::PopulateMasterHeartbeatRequest(
    master::TSHeartbeatRequestPB* req, bool needs_full_tablet_report) {
  if (needs_full_tablet_report) {
    // We first fill partial report and then figure out if a full report is needed. Clear out any
    // partially filled state.
    req->clear_xcluster_consumer_replication_status();
  } else {
    DCHECK(req->xcluster_consumer_replication_status().empty()) << "Request populated twice";
  }

  // Map of ReplicationGroupId, consumer TableId, producer TabletId to consumer term and
  // error.
  auto errors_to_send = error_collector_.GetErrorsToSend(needs_full_tablet_report);

  for (const auto& [replication_group_id, table_map] : errors_to_send) {
    auto* replication_group_status = req->add_xcluster_consumer_replication_status();
    replication_group_status->set_replication_group_id(std::move(replication_group_id.ToString()));
    for (const auto& [consumer_table_id, producer_tablet_map] : table_map) {
      auto* table_status = replication_group_status->add_table_status();
      table_status->set_consumer_table_id(std::move(consumer_table_id));
      for (const auto& [producer_tablet_id, error_info] : producer_tablet_map) {
        auto* stream_tablet_status = table_status->add_stream_tablet_status();
        stream_tablet_status->set_producer_tablet_id(std::move(producer_tablet_id));
        stream_tablet_status->set_consumer_term(error_info.consumer_term);
        stream_tablet_status->set_error(error_info.error);
        if (!error_info.error_detail.empty()) {
          stream_tablet_status->set_error_detail(error_info.error_detail);
        }
      }
    }
  }
}

Status XClusterConsumer::ReportNewAutoFlagConfigVersion(
    const xcluster::ReplicationGroupId& replication_group_id, uint32_t new_version) const {
  return auto_flags_version_handler_->ReportNewAutoFlagConfigVersion(
      replication_group_id, new_version);
}

void XClusterConsumer::ClearAllClientMetaCaches() const {
  std::lock_guard write_lock_pollers(pollers_map_mutex_);
  for (auto& [group_id, xcluster_client] : remote_clients_) {
    xcluster_client->GetYbClient().ClearAllMetaCachesOnServer();
  }
}

void XClusterConsumer::WriteServerMetaCacheAsJson(JsonWriter& writer) const {
  SharedLock read_lock(pollers_map_mutex_);
  for (const auto& [_, remote_client] : remote_clients_) {
    const auto& client = remote_client->GetYbClient();
    writer.String(client.client_name());
    client.AddMetaCacheInfo(&writer);
  }
}

}  // namespace tserver
}  // namespace yb
