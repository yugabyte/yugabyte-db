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

#include "yb/cdc/cdc_service.h"

#include <algorithm>
#include <chrono>
#include <memory>

#include <boost/algorithm/string.hpp>
#include <boost/lexical_cast.hpp>
#include <boost/multi_index/hashed_index.hpp>
#include <boost/multi_index/mem_fun.hpp>
#include <boost/multi_index/member.hpp>
#include <boost/multi_index_container.hpp>

#include "yb/cdc/cdc_error.h"
#include "yb/cdc/cdc_producer.h"
#include "yb/cdc/cdc_service.pb.h"
#include "yb/cdc/cdc_service.proxy.h"
#include "yb/cdc/cdc_service_context.h"
#include "yb/cdc/cdc_state_table.h"
#include "yb/cdc/cdc_types.h"
#include "yb/cdc/cdc_util.h"
#include "yb/cdc/cdcsdk_virtual_wal.h"
#include "yb/cdc/xcluster_producer_bootstrap.h"
#include "yb/cdc/xcluster_rpc.h"
#include "yb/cdc/xrepl_stream_metadata.h"
#include "yb/cdc/xrepl_stream_stats.h"

#include "yb/client/client.h"
#include "yb/client/meta_cache.h"
#include "yb/client/schema.h"
#include "yb/client/table_handle.h"
#include "yb/client/yb_table_name.h"

#include "yb/common/colocated_util.h"
#include "yb/common/common_util.h"
#include "yb/common/wire_protocol.h"
#include "yb/common/xcluster_util.h"

#include "yb/consensus/log.h"
#include "yb/consensus/log_reader.h"
#include "yb/consensus/raft_consensus.h"
#include "yb/consensus/replicate_msgs_holder.h"

#include "yb/gutil/map-util.h"
#include "yb/gutil/strings/join.h"

#include "yb/master/master_client.pb.h"
#include "yb/master/master_ddl.pb.h"
#include "yb/master/sys_catalog_constants.h"

#include "yb/rocksdb/rate_limiter.h"

#include "yb/rpc/rpc_context.h"
#include "yb/rpc/rpc_controller.h"

#include "yb/server/async_client_initializer.h"

#include "yb/tablet/tablet_metadata.h"
#include "yb/tablet/tablet_peer.h"
#include "yb/tablet/transaction_participant.h"

#include "yb/tserver/service_util.h"

#include "yb/util/flag_validators.h"
#include "yb/util/flags.h"
#include "yb/util/format.h"
#include "yb/util/logging.h"
#include "yb/util/metrics.h"
#include "yb/util/monotime.h"
#include "yb/util/scope_exit.h"
#include "yb/util/service_util.h"
#include "yb/util/shared_lock.h"
#include "yb/util/cgroups.h"
#include "yb/util/status.h"
#include "yb/util/status_format.h"
#include "yb/util/status_log.h"
#include "yb/util/stopwatch.h"
#include "yb/util/sync_point.h"
#include "yb/util/thread.h"
#include "yb/util/trace.h"


using std::max;
using std::min;
using std::pair;
using std::string;
using std::vector;

constexpr uint32_t kUpdateIntervalMs = 15 * 1000;

DECLARE_int32(cdc_read_rpc_timeout_ms);

DEFINE_NON_RUNTIME_int32(cdc_write_rpc_timeout_ms, 30 * 1000,
    "Timeout used for CDC write rpc calls.  Writes normally occur intra-cluster.");
TAG_FLAG(cdc_write_rpc_timeout_ms, advanced);

DEPRECATE_FLAG(int32, cdc_ybclient_reactor_threads, "09_2023");

DEFINE_RUNTIME_int32(cdc_state_checkpoint_update_interval_ms, kUpdateIntervalMs,
    "Rate at which CDC state's checkpoint is updated.");

DEFINE_RUNTIME_int32(update_metrics_interval_ms, kUpdateIntervalMs,
    "How often to update xDC cluster metrics.");

// enable_cdc_client_tablet_caching is disabled because cdc code does notify the meta cache when
// requests to the peers fail. Also, meta cache does not handle addition of peers, which can cause
// issues with cdc checkpoint updates.
DEFINE_RUNTIME_bool(enable_cdc_client_tablet_caching, false,
    "Enable caching the tablets found by client.");

DEFINE_RUNTIME_bool(enable_collect_cdc_metrics, true,
    "Enable collecting cdc and xcluster metrics.");

DEFINE_RUNTIME_double(cdc_read_safe_deadline_ratio, .10,
    "When the heartbeat deadline has this percentage of time remaining, "
    "the master should halt tablet report processing so it can respond in time.");

DEFINE_NON_RUNTIME_double(cdc_get_changes_free_rpc_ratio, .10,
    "When the TServer only has this percentage of RPCs remaining because the rest are "
    "GetChanges, reject additional requests to throttle/backoff and prevent deadlocks.");

DEFINE_RUNTIME_bool(enable_update_local_peer_min_index, true,
    "Enable each local peer to update its own log checkpoint instead of the leader "
    "updating all peers.");

DEPRECATE_FLAG(bool, parallelize_bootstrap_producer, "08_2023");

DEFINE_test_flag(uint64, cdc_log_init_failure_timeout_seconds, 0,
    "Timeout in seconds for CDCServiceImpl::SetCDCCheckpoint to return log init failure");

DEFINE_RUNTIME_int32(wait_replication_drain_tserver_max_retry, 3,
    "Maximum number of retry that a tserver will poll its tablets until the tablets"
    "are all caught-up in the replication, before responding to the caller.");

DEFINE_RUNTIME_int32(wait_replication_drain_tserver_retry_interval_ms, 100,
    "Time in microseconds that a tserver will sleep between each iteration of polling "
    "its tablets until the tablets are all caught-up in the replication.");

DEFINE_test_flag(bool, block_get_changes, false,
    "For testing only. When set to true, GetChanges will not send any new changes "
    "to the consumer.");

DEFINE_test_flag(bool, force_get_checkpoint_from_cdc_state, false,
    "Always bypass the cache and fetch the checkpoint from the cdc state table");

DEFINE_RUNTIME_int32(xcluster_get_changes_max_send_rate_mbps, 100,
                     "Server-wide max send rate in megabytes per second for GetChanges response "
                     "traffic. Throttles xcluster but not cdc traffic.");

DEFINE_RUNTIME_bool(enable_xcluster_stat_collection, true,
    "When enabled, stats are collected from xcluster streams for reporting purposes.");

DEFINE_RUNTIME_uint32(cdcsdk_tablet_not_of_interest_timeout_secs, 4 * 60 * 60,
                      "Timeout after which it can be inferred that tablet is not of interest "
                      "for the stream");

DEFINE_RUNTIME_uint32(cdcsdk_slot_active_time_update_interval_secs, 300,
    "How often each tserver saves the active time of each replication slot bound to a "
    "publication in the slot's cdc_state row. A slot's active time is the latest active time "
    "of its tablets. The tablets of such a slot expire only when the whole slot goes unread for "
    "cdc_intent_retention_ms.");

DEFINE_test_flag(bool, cdc_force_destroy_virtual_wal_failure, false,
                 "For testing only. When set to true, DestroyVirtualWal RPC will return RPC "
                 "failure response.");

DEFINE_RUNTIME_bool(enable_cdcsdk_setting_get_changes_response_byte_limit, true,
    "When enabled, we'll consider the proto field getchanges_resp_max_size_bytes in "
    "GetChangesRequestPB to limit the size of GetChanges response.");
DEFINE_test_flag(bool, cdcsdk_skip_stream_active_check, false,
                 "When enabled, GetChanges will skip checking if stream is active as well as skip "
                 "updating the active time.");

DEFINE_RUNTIME_uint32(xcluster_checkpoint_max_staleness_secs, 300,
    "The maximum interval in seconds that the xcluster checkpoint map can go without being "
    "refreshed. If the map is not refreshed within this interval, it is considered stale, "
    "and all WAL segments will be retained until the next refresh. "
    "Setting to 0 will disable Opid-based and time-based WAL segment retention for XCluster.");

DEFINE_RUNTIME_int32(cdcsdk_max_expired_tables_to_clean_per_run, 1,
    "This flag determines the maximum number of tables to be cleaned up per run of "
    "UpdatePeersAndMetrics. Since a lot of tables can become not of interest at the same time, "
    "this flag is used to prevent storming of cleanup requests to master. When the flag value is "
    "1, the number of cleanup requests sent will be min(num_tables_to_cleanup, num_of_nodes)");

DEFINE_RUNTIME_AUTO_bool(cdcsdk_enable_cleanup_of_expired_table_entries,
    kLocalPersisted, false, true,
    "When enabled, Update Peers and Metrics will look for entries in the state table that have "
    "either become not of interest or have expired for a stream. The cleanup logic will then "
    "update these entries in cdc_state table and also move the corresponding table's entry to "
    "unqualified tables list in stream metadata.");

DEFINE_RUNTIME_AUTO_bool(cdcsdk_enable_selective_retention_barrier_revision,
    kLocalVolatile, false, true,
    "When enabled, a retention barrier revision request may move only a subset of the WAL, intents "
    "and history retention barriers, via the no_*_retention_barrier fields of "
    "UpdateCdcReplicatedIndexRequestPB. Requires every peer to understand these fields, else "
    "peer ignores them and moves all three barriers.");

DEFINE_RUNTIME_bool(cdc_enable_implicit_checkpointing, false,
    "When enabled, users will be able to create a CDC stream having IMPLICIT checkpointing.");

DEFINE_RUNTIME_bool(cdc_enable_local_rpc_in_virtual_wal, true,
    "When enabled, RPCs will be called locally via empty HostPort in the VirtualWAL.");

DEFINE_RUNTIME_uint32(cdc_max_virtual_wal_per_tserver, 5,
                      "Maximum VirtualWAL instances that can be present on a tserver at any time.");

DEFINE_test_flag(int32, cdc_simulate_error_for_get_changes, -1,
    "Based on the value of this flag, an error will be simulated by TEST_SimulateError() in "
    "GetChanges().");

DEFINE_test_flag(string, cdc_tablet_id_to_stall_state_table_updates, "",
    "If set to a valid tablet id, UpdateCheckpointAndActiveTime() will NOT update the cdc_state "
    "table entry for this tablet. Used in tests.");

DEFINE_test_flag(bool, cdc_skip_master_bg_task, false,
    "When set, CDCMasterBgTask will skip its work and immediately continue the loop. "
    "Used to test upgrade scenarios where the bg task should not run until explicitly allowed.");

DECLARE_int32(log_min_seconds_to_retain);

DECLARE_int32(update_min_cdc_indices_interval_secs);

static bool ValidateMaxRefreshInterval(const char* flag_name, uint32 value) {
  // This validation depends on the value of other flag(s):
  // log_min_seconds_to_retain, update_min_cdc_indices_interval_secs.
  DELAY_FLAG_VALIDATION_ON_STARTUP(flag_name);

  uint32 min_allowed = FINAL_FLAG_VALUE(log_min_seconds_to_retain) +
                       FINAL_FLAG_VALUE(update_min_cdc_indices_interval_secs);
  if (value == 0 || value < min_allowed) {
    return true;
  }
  LOG_FLAG_VALIDATION_ERROR(flag_name, value)
      << "Must be less than the sum of log_min_seconds_to_retain and "
      << "update_min_cdc_indices_interval_secs. Minimum value allowed: " << min_allowed;
  return false;
}

DEFINE_validator(xcluster_checkpoint_max_staleness_secs, &ValidateMaxRefreshInterval);

DECLARE_bool(enable_log_retention_by_op_idx);

DECLARE_int32(cdc_checkpoint_opid_interval_ms);

DECLARE_int32(rpc_workers_limit);

DECLARE_uint64(cdc_intent_retention_ms);

DECLARE_bool(ysql_yb_enable_replication_commands);
DECLARE_bool(enable_xcluster_auto_flag_validation);
DECLARE_bool(ysql_yb_enable_replication_slot_consumption);

DECLARE_bool(ysql_yb_enable_replica_identity);

DEFINE_RUNTIME_bool(enable_cdcsdk_lag_collection, false,
    "When enabled, vlog containing the lag for the getchanges call as well as last commit record "
    "in response will be printed.");

DECLARE_bool(cdcsdk_enable_dynamic_table_addition_with_table_cleanup);

DECLARE_bool(ysql_yb_enable_consistent_replication_from_hash_range);

DECLARE_bool(ysql_yb_enable_implicit_dynamic_tables_logical_replication);

DECLARE_bool(enable_table_rewrite_for_cdcsdk_table);

DECLARE_bool(ysql_yb_enable_replication_slot_transactional_ddl);

DECLARE_bool(TEST_cdcsdk_enable_cdc_table);

DECLARE_bool(cdc_enable_dynamic_schema_changes);

METRIC_DEFINE_entity(xcluster);

METRIC_DEFINE_entity(cdcsdk);

METRIC_DEFINE_entity(cdc_table_stream);

#define VERIFY_STRING_TO_STREAM_ID(stream_id_str) \
  VERIFY_RESULT_OR_SET_CODE( \
      xrepl::StreamId::FromString(stream_id_str), CDCError(CDCErrorPB::INVALID_REQUEST))

#define RPC_VERIFY_STRING_TO_STREAM_ID(stream_id_str) \
  RPC_VERIFY_RESULT( \
      xrepl::StreamId::FromString(stream_id_str), resp->mutable_error(), \
      CDCErrorPB::INVALID_REQUEST, context)

using namespace std::literals;
using namespace std::placeholders;

namespace yb::cdc {

using client::internal::RemoteTabletServer;
using rpc::RpcContext;

constexpr int kMaxDurationForTabletLookup = 50;

MonoTime test_expire_time_cdc_log_init_failure = MonoTime::kUninitialized;

namespace {

// These are guarded by lock_.
// Map of checkpoints that have been sent to CDC consumer and stored in cdc_state.
struct TabletCheckpointInfo {
 public:
  TabletStreamInfo producer_tablet_info;

  mutable TabletCheckpoint cdc_state_checkpoint;
  mutable TabletCheckpoint sent_checkpoint;
  mutable MemTrackerPtr mem_tracker;

  const TabletId& tablet_id() const { return producer_tablet_info.tablet_id; }

  const xrepl::StreamId& stream_id() const { return producer_tablet_info.stream_id; }
};

struct CDCStateMetadataInfo {
  TabletStreamInfo producer_tablet_info;

  mutable HybridTime commit_timestamp;
  mutable OpId last_streamed_op_id;
  mutable SchemaDetailsMap schema_details_map;

  std::shared_ptr<MemTracker> mem_tracker;

  const TableId& tablet_id() const { return producer_tablet_info.tablet_id; }

  const xrepl::StreamId& stream_id() const { return producer_tablet_info.stream_id; }
};

class TabletTag;
class StreamTag;

using TabletCheckpoints = boost::multi_index_container<
    TabletCheckpointInfo,
    boost::multi_index::indexed_by<
        boost::multi_index::hashed_unique<boost::multi_index::member<
            TabletCheckpointInfo, TabletStreamInfo, &TabletCheckpointInfo::producer_tablet_info>>,
        boost::multi_index::hashed_non_unique<
            boost::multi_index::tag<TabletTag>,
            boost::multi_index::const_mem_fun<
                TabletCheckpointInfo, const TabletId&, &TabletCheckpointInfo::tablet_id>>,
        boost::multi_index::hashed_non_unique<
            boost::multi_index::tag<StreamTag>,
            boost::multi_index::const_mem_fun<
                TabletCheckpointInfo, const xrepl::StreamId&, &TabletCheckpointInfo::stream_id>>>>;

using CDCStateMetadata = boost::multi_index_container<
    CDCStateMetadataInfo,
    boost::multi_index::indexed_by<
        boost::multi_index::hashed_unique<boost::multi_index::member<
            CDCStateMetadataInfo, TabletStreamInfo, &CDCStateMetadataInfo::producer_tablet_info>>,
        boost::multi_index::hashed_non_unique<
            boost::multi_index::tag<TabletTag>,
            boost::multi_index::const_mem_fun<
                CDCStateMetadataInfo, const TabletId&, &CDCStateMetadataInfo::tablet_id>>,
        boost::multi_index::hashed_non_unique<
            boost::multi_index::tag<StreamTag>,
            boost::multi_index::const_mem_fun<
                CDCStateMetadataInfo, const xrepl::StreamId&, &CDCStateMetadataInfo::stream_id>>>>;

bool RecordHasValidOp(const CDCSDKProtoRecordPB& record) {
  return record.row_message().op() == RowMessage_Op_INSERT ||
         record.row_message().op() == RowMessage_Op_UPDATE ||
         record.row_message().op() == RowMessage_Op_DELETE ||
         record.row_message().op() == RowMessage_Op_SAFEPOINT ||
         record.row_message().op() == RowMessage_Op_READ;
}

// Find the right-most proto record from the cdc_sdk_proto_records
// having valid commit_time, which will be used to calculate
// CDCSDK lag metrics cdcsdk_sent_lag_micros.
std::optional<MicrosTime> GetCDCSDKLastSendRecordTime(const GetChangesResponsePB& resp) {
  int cur_idx = resp.cdc_sdk_proto_records_size() - 1;
  while (cur_idx >= 0) {
    auto& each_record = resp.cdc_sdk_proto_records(cur_idx);
    if (RecordHasValidOp(each_record)) {
      return HybridTime(each_record.row_message().commit_time()).GetPhysicalValueMicros();
    }
    cur_idx -= 1;
  }
  return std::nullopt;
}

const std::string GetXreplMetricsKey(const xrepl::StreamId& stream_id) {
  return Format("XreplMetrics::$0", stream_id);
}

// The internal stream of a CDC table is a CDCSDK stream. Its metrics get a key of their own, so
// that they are never read as the CDCSDK metrics of the stream.
const std::string GetCdcTableStreamMetricsKey(const xrepl::StreamId& stream_id) {
  return Format("CdcTableStreamMetrics::$0", stream_id);
}

template <typename T>
Result<std::shared_ptr<T>> GetOrCreateXreplTabletMetrics(
    const tablet::TabletPeer& tablet_peer, const xrepl::StreamId& stream_id,
    const std::string& key, const MetricEntityPrototype& entity_prototype,
    MetricRegistry* metric_registry,
    std::function<Status(MetricEntity::AttributeMap&)> adjust_attributes_func,
    CreateMetricsEntityIfNotFound create,
    const std::optional<std::string>& slot_name = std::nullopt) {
  const auto tablet_id = tablet_peer.tablet_id();
  auto tablet = VERIFY_RESULT(tablet_peer.shared_tablet());

  auto metrics_raw = tablet->GetAdditionalMetadata(key);
  if (!metrics_raw && create) {
    MetricEntity::AttributeMap attrs;
    {
      auto raft_group_metadata = tablet->metadata();
      attrs["table_id"] = raft_group_metadata->table_id();
      attrs["namespace_name"] = raft_group_metadata->namespace_name();
      attrs["table_name"] = raft_group_metadata->table_name();
      attrs["table_type"] = TableType_Name(raft_group_metadata->table_type());
      attrs["stream_id"] = stream_id.ToString();
      if (slot_name.has_value()) {
        attrs["slot_name"] = slot_name.value();
      }
    }
    RETURN_NOT_OK(adjust_attributes_func(attrs));

    const std::string metric_id = Format("$0:$1", stream_id, tablet_id);

    auto entity = entity_prototype.Instantiate(metric_registry, metric_id, attrs);

    metrics_raw = tablet->AddAdditionalMetadata(key, std::make_shared<T>(entity));
  }

  SCHECK(
      metrics_raw, NotFound, Format("Xrepl Tablet Metric not found for Tablet id $0", tablet_id));
  return std::static_pointer_cast<T>(metrics_raw);
}

// What the GetChangesTabletMetrics of a (stream, tablet) are computed from after a GetChanges
// call. An xCluster stream and the internal stream of a CDC table fill it from their own kind of
// response, and UpdateGetChangesTabletMetrics computes the metrics of both.
struct GetChangesMetricsInput {
  // The checkpoint of the response, and the index the consumer asked from.
  OpId last_read_op_id;
  int64_t checkpoint_index;
  int64_t last_readable_index;
  // The physical time of the last record replicated on the tablet.
  int64_t last_replicated_micros;
  HaveMoreMessages have_more_messages;
  // The times of the first and of the last record of the response. Unset without records.
  std::optional<std::pair<HybridTime, HybridTime>> record_times;
  size_t response_bytes;
};

void UpdateGetChangesTabletMetrics(
    const GetChangesMetricsInput& input, xrepl::GetChangesTabletMetrics* tablet_metric) {
  tablet_metric->last_read_opid_term->set_value(input.last_read_op_id.term);
  tablet_metric->last_read_opid_index->set_value(input.last_read_op_id.index);
  tablet_metric->last_readable_opid_index->set_value(input.last_readable_index);
  tablet_metric->last_checkpoint_opid_index->set_value(input.checkpoint_index);
  tablet_metric->last_getchanges_time->set_value(GetCurrentTimeMicros());

  const auto last_replicated_micros = input.last_replicated_micros;
  if (!input.record_times) {
    tablet_metric->rpc_heartbeats_responded->Increment();
    if (!input.have_more_messages) {
      // If there are no more entries to be read, that means we're caught up.
      tablet_metric->last_read_physicaltime->set_value(last_replicated_micros);
      tablet_metric->last_checkpoint_physicaltime->set_value(last_replicated_micros);
      tablet_metric->last_caughtup_physicaltime->set_value(GetCurrentTimeMicros());
      tablet_metric->async_replication_sent_lag_micros->set_value(1);
      tablet_metric->async_replication_committed_lag_micros->set_value(1);
    } else {
      auto replication_lag = std::max<int64_t>(
          1, last_replicated_micros - tablet_metric->last_read_physicaltime->value());
      tablet_metric->async_replication_sent_lag_micros->set_value(replication_lag);
      tablet_metric->async_replication_committed_lag_micros->set_value(replication_lag);
    }
    return;
  }

  const auto& [first_record_time, last_record_time] = *input.record_times;

  tablet_metric->last_read_hybridtime->set_value(last_record_time.ToUint64());
  auto last_record_micros = last_record_time.GetPhysicalValueMicros();
  tablet_metric->last_read_physicaltime->set_value(last_record_micros);
  // Only count bytes responded if we are including a response payload.
  tablet_metric->rpc_payload_bytes_responded->Increment(input.response_bytes);
  // Get the physical time of the last committed record on producer.
  tablet_metric->async_replication_sent_lag_micros->set_value(
      last_replicated_micros - last_record_micros);

  auto first_record_micros = first_record_time.GetPhysicalValueMicros();
  tablet_metric->last_checkpoint_physicaltime->set_value(first_record_micros);
  // When there is lag between consumer and producer, consumer is caught up to either
  // the previous caught-up time, or to the last committed record time on consumer.
  tablet_metric->last_caughtup_physicaltime->set_value(
      std::max(tablet_metric->last_caughtup_physicaltime->value(), first_record_micros));
  tablet_metric->async_replication_committed_lag_micros->set_value(
      last_replicated_micros - first_record_micros);
}

// The commit times of the first and of the last record of a CDCSDK response that has one. The
// records are in commit order when the request asks for consistent records.
std::optional<std::pair<HybridTime, HybridTime>> GetCDCSDKRecordTimes(
    const GetChangesResponsePB& resp) {
  std::optional<std::pair<HybridTime, HybridTime>> result;
  for (const auto& record : resp.cdc_sdk_proto_records()) {
    if (!record.row_message().has_commit_time()) {
      continue;
    }
    const HybridTime commit_time(record.row_message().commit_time());
    if (!result) {
      result.emplace(commit_time, commit_time);
    } else {
      result->second = commit_time;
    }
  }
  return result;
}

}  // namespace

namespace {

Status TEST_SimulateError() {
  if (FLAGS_TEST_cdc_simulate_error_for_get_changes < 0) {
    return Status::OK();
  }

  TestSimulateErrorCode error_to_simulate =
      static_cast<TestSimulateErrorCode>(FLAGS_TEST_cdc_simulate_error_for_get_changes);

  switch (error_to_simulate) {
#define TEST_SIMULATE_ERROR(name, value, status_code, message) \
  case TestSimulateErrorCode::name: { \
    return STATUS_FORMAT(status_code, "Simulated error: $0", message); \
  }
    TEST_SIMULATE_ALL_ERRORS
#undef TEST_SIMULATE_ERROR
    default:
      return Status::OK();
  }
}

}  // namespace

class CDCServiceImpl::Impl {
 public:
  explicit Impl(CDCServiceContext* context, rw_spinlock* mutex) : mutex_(*mutex) {}

  void UpdateCDCStateMetadata(
      const TabletStreamInfo& producer_tablet, HybridTime timestamp,
      const SchemaDetailsMap& schema_details, const OpId& op_id) {
    std::lock_guard l(mutex_);
    auto it = cdc_state_metadata_.find(producer_tablet);
    if (it == cdc_state_metadata_.end()) {
      LOG(DFATAL) << "Failed to update the cdc state metadata for tablet id: "
                  << producer_tablet.tablet_id;
      return;
    }
    it->commit_timestamp = timestamp;
    it->last_streamed_op_id = op_id;
    it->schema_details_map = std::move(schema_details);
  }

  SchemaDetailsMap GetOrAddSchema(
      const TabletStreamInfo& producer_tablet, const bool need_schema_info) {
    std::lock_guard l(mutex_);
    auto it = cdc_state_metadata_.find(producer_tablet);

    if (it != cdc_state_metadata_.end()) {
      if (need_schema_info) {
        it->schema_details_map.clear();
      }
      return it->schema_details_map;
    }
    auto info = CDCStateMetadataInfo{
        .producer_tablet_info = producer_tablet,
        .commit_timestamp = {},
        .last_streamed_op_id = OpId::Invalid(),
        .schema_details_map = {},
        .mem_tracker = nullptr};
    cdc_state_metadata_.emplace(info);
    it = cdc_state_metadata_.find(producer_tablet);
    return it->schema_details_map;
  }

  std::optional<OpId> GetLastStreamedOpId(const TabletStreamInfo& producer_tablet) {
    SharedLock<rw_spinlock> lock(mutex_);
    auto it = cdc_state_metadata_.find(producer_tablet);
    if (it != cdc_state_metadata_.end()) {
      return it->last_streamed_op_id;
    }
    return std::nullopt;
  }

  void AddTabletCheckpoint(
      OpId op_id, const xrepl::StreamId& stream_id, const TabletId& tablet_id) {
    TabletStreamInfo producer_tablet{.stream_id = stream_id, .tablet_id = tablet_id};
    CoarseTimePoint time = CoarseMonoClock::Now();
    int64_t active_time = GetCurrentTimeMicros();

    std::lock_guard l(mutex_);
    if (!tablet_checkpoints_.count(producer_tablet)) {
      tablet_checkpoints_.emplace(TabletCheckpointInfo{
          .producer_tablet_info = producer_tablet,
          .cdc_state_checkpoint =
              {.op_id = op_id, .last_update_time = time, .last_active_time = active_time},
          .sent_checkpoint =
              {.op_id = op_id, .last_update_time = time, .last_active_time = active_time},
          .mem_tracker = nullptr});
    }
  }

  void EraseStreams(
      const std::vector<TabletStreamInfo>& producer_entries_modified,
      bool erase_cdc_states) NO_THREAD_SAFETY_ANALYSIS {
    for (const auto& entry : producer_entries_modified) {
      tablet_checkpoints_.get<StreamTag>().erase(entry.stream_id);
      if (erase_cdc_states) {
        cdc_state_metadata_.get<StreamTag>().erase(entry.stream_id);
      }
    }
  }

  std::optional<int64_t> GetLastActiveTime(const TabletStreamInfo& producer_tablet) {
    SharedLock<rw_spinlock> lock(mutex_);
    auto it = tablet_checkpoints_.find(producer_tablet);
    if (it == tablet_checkpoints_.end()) {
      VLOG(1) << "Did not find entry in 'tablet_checkpoints_' cache for tablet: "
              << producer_tablet.tablet_id << ", stream: " << producer_tablet.stream_id;
      return std::nullopt;
    }

    // Return whatever the cache holds, without a staleness check. Callers that need the latest
    // value (e.g. before declaring a tablet expired or not-of-interest) re-read from the cdc_state
    // table via GetLastActiveTime(..., ignore_cache=true). Rejecting a "stale" cached value here
    // only forced redundant cdc_state reads.
    if (it->cdc_state_checkpoint.last_active_time > 0) {
      VLOG(2) << "Found entry in cache with active time: "
              << it->cdc_state_checkpoint.last_active_time
              << ", for tablet: " << producer_tablet.tablet_id
              << ", and stream: " << producer_tablet.stream_id;
      return it->cdc_state_checkpoint.last_active_time;
    }

    return std::nullopt;
  }

  void EraseTabletAndStreamEntry(const TabletStreamInfo& info) {
    std::lock_guard l(mutex_);
    tablet_checkpoints_.erase(info);
    cdc_state_metadata_.erase(info);
  }

  std::optional<OpId> GetLastCheckpoint(const TabletStreamInfo& producer_tablet) {
    SharedLock<rw_spinlock> lock(mutex_);
    auto it = tablet_checkpoints_.find(producer_tablet);
    if (it != tablet_checkpoints_.end()) {
      // Use checkpoint from cache only if it is current.
      if (it->cdc_state_checkpoint.op_id.index > 0 &&
          !it->cdc_state_checkpoint.ExpiredAt(
              FLAGS_cdc_state_checkpoint_update_interval_ms * 1ms, CoarseMonoClock::Now())) {
        return it->cdc_state_checkpoint.op_id;
      }
    }
    return std::nullopt;
  }

  bool UpdateCheckpoint(
      const TabletStreamInfo& producer_tablet, const OpId& sent_op_id, const OpId& commit_op_id) {
    VLOG(1) << "T " << producer_tablet.tablet_id << " going to update the checkpoint with "
            << commit_op_id;
    auto now = CoarseMonoClock::Now();
    auto active_time = GetCurrentTimeMicros();

    TabletCheckpoint sent_checkpoint = {
        .op_id = sent_op_id,
        .last_update_time = now,
        .last_active_time = active_time,
    };
    TabletCheckpoint commit_checkpoint = {
        .op_id = commit_op_id,
        .last_update_time = now,
        .last_active_time = active_time,
    };

    std::lock_guard l(mutex_);
    auto it = tablet_checkpoints_.find(producer_tablet);
    if (it != tablet_checkpoints_.end()) {
      it->sent_checkpoint = sent_checkpoint;

      if (commit_op_id.index >= 0) {
        it->cdc_state_checkpoint.op_id = commit_op_id;
      }

      // Check if we need to update cdc_state table.
      if (!it->cdc_state_checkpoint.ExpiredAt(
              FLAGS_cdc_state_checkpoint_update_interval_ms * 1ms, now)) {
        return false;
      }

      it->cdc_state_checkpoint.last_update_time = now;
    } else {
      tablet_checkpoints_.emplace(TabletCheckpointInfo{
          .producer_tablet_info = producer_tablet,
          .cdc_state_checkpoint = commit_checkpoint,
          .sent_checkpoint = sent_checkpoint,
          .mem_tracker = nullptr,
      });
    }

    return true;
  }

  OpId GetMinSentCheckpointForTablet(const TabletId& tablet_id) {
    OpId min_op_id = OpId::Max();

    SharedLock<rw_spinlock> l(mutex_);
    auto it_range = tablet_checkpoints_.get<TabletTag>().equal_range(tablet_id);
    if (it_range.first == it_range.second) {
      LOG(WARNING) << "Tablet ID not found in stream_tablets map: " << tablet_id;
      return min_op_id;
    }

    auto cdc_checkpoint_opid_interval = FLAGS_cdc_checkpoint_opid_interval_ms * 1ms;
    for (auto it = it_range.first; it != it_range.second; ++it) {
      // We don't want to include streams that are not being actively polled.
      // So, if the stream has not been polled in the last x seconds,
      // then we ignore that stream while calculating min op ID.
      if (!it->sent_checkpoint.ExpiredAt(cdc_checkpoint_opid_interval, CoarseMonoClock::Now()) &&
          it->sent_checkpoint.op_id.index < min_op_id.index) {
        min_op_id = it->sent_checkpoint.op_id;
      }
    }
    return min_op_id;
  }

  MemTrackerPtr GetMemTracker(
      const std::shared_ptr<tablet::TabletPeer>& tablet_peer,
      const TabletStreamInfo& producer_info) {
    {
      SharedLock<rw_spinlock> l(mutex_);
      auto it = tablet_checkpoints_.find(producer_info);
      if (it == tablet_checkpoints_.end()) {
        return nullptr;
      }
      if (it->mem_tracker) {
        return it->mem_tracker;
      }
    }
    std::lock_guard l(mutex_);
    auto it = tablet_checkpoints_.find(producer_info);
    if (it == tablet_checkpoints_.end()) {
      return nullptr;
    }
    if (it->mem_tracker) {
      return it->mem_tracker;
    }
    auto tablet_ptr = tablet_peer->shared_tablet_maybe_null();
    if (!tablet_ptr) {
      return nullptr;
    }
    auto cdc_mem_tracker = MemTracker::FindOrCreateTracker(
        "CDC", tablet_ptr->mem_tracker());
    it->mem_tracker =
        MemTracker::FindOrCreateTracker(producer_info.stream_id.ToString(), cdc_mem_tracker);
    return it->mem_tracker;
  }

  Result<bool> PreCheckTabletValidForStream(const TabletStreamInfo& info) {
    SharedLock<rw_spinlock> l(mutex_);
    if (tablet_checkpoints_.count(info) != 0) {
      return true;
    }

    if (tablet_checkpoints_.get<StreamTag>().count(info.stream_id) != 0) {
      // Did not find matching tablet ID.
      LOG(INFO) << "Tablet ID " << info.tablet_id << " is not part of stream ID " << info.stream_id
                << ". Repopulating tablet list for this stream.";
    }
    return false;
  }

  Status AddEntriesForChildrenTabletsOnSplitOp(
      const TabletStreamInfo& info, const std::array<TabletId, 2>& tablets,
      const OpId& children_op_id) {
    std::lock_guard l(mutex_);

    for (const auto& tablet : tablets) {
      TabletStreamInfo producer_info{.stream_id = info.stream_id, .tablet_id = tablet};
      tablet_checkpoints_.emplace(TabletCheckpointInfo{
          .producer_tablet_info = producer_info,
          .cdc_state_checkpoint =
              TabletCheckpoint{
                  .op_id = children_op_id, .last_update_time = {}, .last_active_time = {}},
          .sent_checkpoint =
              TabletCheckpoint{
                  .op_id = children_op_id, .last_update_time = {}, .last_active_time = {}},
          .mem_tracker = nullptr,
      });
      cdc_state_metadata_.emplace(CDCStateMetadataInfo{
          .producer_tablet_info = producer_info,
          .commit_timestamp = {},
          .last_streamed_op_id = children_op_id,
          .schema_details_map = {},
          .mem_tracker = nullptr,
      });
    }

    return Status::OK();
  }

  Status CheckTabletValidForStream(
      const TabletStreamInfo& info,
      const google::protobuf::RepeatedPtrField<master::TabletLocationsPB>& tablets) {
    bool found = false;
    {
      std::lock_guard l(mutex_);
      for (const auto& tablet : tablets) {
        // Add every tablet in the stream.
        TabletStreamInfo producer_info{
            .stream_id = info.stream_id, .tablet_id = tablet.tablet_id()};
        tablet_checkpoints_.emplace(TabletCheckpointInfo{
            .producer_tablet_info = producer_info,
            .cdc_state_checkpoint =
                TabletCheckpoint{.op_id = {}, .last_update_time = {}, .last_active_time = {}},
            .sent_checkpoint =
                TabletCheckpoint{.op_id = {}, .last_update_time = {}, .last_active_time = {}},
            .mem_tracker = nullptr,
        });
        cdc_state_metadata_.emplace(CDCStateMetadataInfo{
            .producer_tablet_info = producer_info,
            .commit_timestamp = {},
            .last_streamed_op_id = OpId::Invalid(),
            .schema_details_map = {},
            .mem_tracker = nullptr,
        });
        // If this is the tablet that the user requested.
        if (tablet.tablet_id() == info.tablet_id) {
          found = true;
        }
      }
    }
    return found ? Status::OK()
                 : STATUS_FORMAT(
                       InvalidArgument, "Tablet ID $0 is not part of stream ID $1", info.tablet_id,
                       info.stream_id);
  }

  std::optional<OpId> MinOpId(const TabletId& tablet_id) {
    std::optional<OpId> result;
    SharedLock<rw_spinlock> l(mutex_);
    // right => multimap where keys are tablet_ids and values are stream_ids.
    // left => multimap where keys are stream_ids and values are tablet_ids.
    auto it_range = tablet_checkpoints_.get<TabletTag>().equal_range(tablet_id);
    if (it_range.first != it_range.second) {
      // Iterate over all the streams for this tablet.
      for (auto it = it_range.first; it != it_range.second; ++it) {
        if (!result || it->cdc_state_checkpoint.op_id.index < result->index) {
          result = it->cdc_state_checkpoint.op_id;
        }
      }
    } else {
      VLOG(2) << "Didn't find any streams for tablet " << tablet_id;
    }

    return result;
  }

  TabletCheckpoints TabletCheckpointsCopy() {
    SharedLock<rw_spinlock> lock(mutex_);
    return tablet_checkpoints_;
  }

  Result<TabletCheckpoint> TEST_GetTabletInfoFromCache(const TabletStreamInfo& producer_tablet) {
    SharedLock<rw_spinlock> l(mutex_);
    auto it = tablet_checkpoints_.find(producer_tablet);
    if (it != tablet_checkpoints_.end()) {
      return it->cdc_state_checkpoint;
    }
    return STATUS_FORMAT(
        InternalError, "Tablet info: $0 not found in cache.", producer_tablet.ToString());
  }

  void UpdateActiveTime(const TabletStreamInfo& producer_tablet) {
    SharedLock<rw_spinlock> l(mutex_);
    auto it = tablet_checkpoints_.find(producer_tablet);
    if (it != tablet_checkpoints_.end()) {
      auto active_time = GetCurrentTimeMicros();
      VLOG(2) << "Updating active time for tablet: " << producer_tablet.tablet_id
              << ", stream: " << producer_tablet.stream_id << ", as: " << active_time
              << ", previous value: " << it->cdc_state_checkpoint.last_active_time;
      it->cdc_state_checkpoint.last_active_time = active_time;
    }
  }

  void ForceCdcStateUpdate(const TabletStreamInfo& producer_tablet) {
    std::lock_guard l(mutex_);
    auto it = tablet_checkpoints_.find(producer_tablet);
    if (it != tablet_checkpoints_.end()) {
      // Setting the timestamp to min will result in ExpiredAt saying it is expired.
      it->cdc_state_checkpoint.last_update_time = CoarseTimePoint::min();
    }
  }

  TableSchemaPackingStorage GetSchemaPackingStorages(
      const std::vector<TableId>& table_ids, const TableType& table_type) {
    std::lock_guard l(mutex_);
    TableSchemaPackingStorage result;

    for (const auto& table_id : table_ids) {
      auto it = table_to_schema_packing_storage_.find(table_id);
      if (it != table_to_schema_packing_storage_.end()) {
        result.emplace(table_id, it->second);
      } else {
        result.emplace(table_id, dockv::SchemaPackingStorage(table_type, schema_packing_registry_));
      }
    }

    return result;
  }

  void UpdateSchemaPackingStorages(const TableSchemaPackingStorage& schema_packing_storages) {
    std::lock_guard l(mutex_);

    for (const auto& [table_id, schema_packing_storage] : schema_packing_storages) {
      table_to_schema_packing_storage_.erase(table_id);
      table_to_schema_packing_storage_.emplace(table_id, schema_packing_storage);
    }
  }

  void ClearCaches() {
    std::lock_guard l(mutex_);
    tablet_checkpoints_.clear();
    cdc_state_metadata_.clear();
    table_to_schema_packing_storage_.clear();
  }

  // this will be used for the std::call_once call while caching the client
  std::once_flag is_client_cached_;

 private:
  rw_spinlock& mutex_;

  const dockv::SchemaPackingRegistryPtr schema_packing_registry_ =
      std::make_shared<dockv::SchemaPackingRegistry>("CDCService: ");

  TabletCheckpoints tablet_checkpoints_ GUARDED_BY(mutex_);

  CDCStateMetadata cdc_state_metadata_ GUARDED_BY(mutex_);

  TableSchemaPackingStorage table_to_schema_packing_storage_ GUARDED_BY(mutex_);
};

CDCServiceImpl::CDCServiceImpl(
    std::unique_ptr<CDCServiceContext> context,
    const scoped_refptr<MetricEntity>& metric_entity_server, MetricRegistry* metric_registry,
    const std::shared_future<client::YBClient*>& client_future,
    const std::function<int32()>& get_update_peers_interval, bool is_master)
    : CDCServiceImpl(
          std::move(context), metric_entity_server, metric_registry,
          std::max(
              1.0, floor(FLAGS_rpc_workers_limit * (1 - FLAGS_cdc_get_changes_free_rpc_ratio))),
          client_future, get_update_peers_interval, is_master) {}

CDCServiceImpl::CDCServiceImpl(
    std::unique_ptr<CDCServiceContext> context,
    const scoped_refptr<MetricEntity>& metric_entity_server, MetricRegistry* metric_registry,
    int get_changes_concurrency, const std::shared_future<client::YBClient*>& client_future,
    const std::function<int32()>& get_update_peers_interval, bool is_master)
    : CDCServiceIf(metric_entity_server),
      context_(std::move(context)),
      metric_registry_(metric_registry),
      server_metrics_(std::make_shared<xrepl::CDCServerMetrics>(metric_entity_server)),
      get_changes_rpc_sem_(get_changes_concurrency),
      rate_limiter_(std::unique_ptr<rocksdb::RateLimiter>(rocksdb::NewGenericRateLimiter(
          FLAGS_xcluster_get_changes_max_send_rate_mbps * 1_MB))),
      impl_(new Impl(context_.get(), &mutex_)),
      client_future_(client_future),
      get_update_peers_interval_(get_update_peers_interval),
      is_master_(is_master) {
  cdc_state_table_ = std::make_unique<cdc::CDCStateTable>(client_future);

  if (is_master_) {
    CHECK_OK(
        Thread::Create(
            "cdc_service", "cdc_master_bg_task", &CDCServiceImpl::CDCMasterBgTask, this,
            &cdc_master_bg_task_thread_));
  } else {
    CHECK_OK(
        Thread::Create(
            "cdc_service", "update_peers_and_metrics", &CDCServiceImpl::UpdatePeersAndMetrics, this,
            &update_peers_and_metrics_thread_));
  }

  rate_limiter_->EnableLoggingWithDescription("CDC Service");

  LOG_IF(WARNING, get_changes_rpc_sem_.GetValue() == 1) << "only 1 thread available for GetChanges";
}

CDCServiceImpl::~CDCServiceImpl() { Shutdown(); }

client::YBClient* CDCServiceImpl::client() { return client_future_.get(); }

namespace {

std::unordered_map<std::string, std::string> GetCreateCDCStreamOptions(
    const CreateCDCStreamRequestPB* req) {
  std::unordered_map<std::string, std::string> options;
  if (req->has_namespace_name()) {
    options.reserve(5);
  } else {
    options.reserve(4);
  }

  options.emplace(kRecordType, CDCRecordType_Name(req->record_type()));
  options.emplace(kRecordFormat, CDCRecordFormat_Name(req->record_format()));
  options.emplace(kSourceType, CDCRequestSource_Name(req->source_type()));
  options.emplace(kCheckpointType, CDCCheckpointType_Name(req->checkpoint_type()));
  if (req->has_namespace_name()) {
    options.emplace(kIdType, kNamespaceId);
  }

  return options;
}

Status DoUpdateCDCConsumerOpId(
    const std::shared_ptr<tablet::TabletPeer>& tablet_peer,
    const OpId& checkpoint,
    const TabletId& tablet_id) {
  VERIFY_RESULT(tablet_peer->GetConsensus())->UpdateCDCConsumerOpId(checkpoint);
  return Status::OK();
}

bool UpdateCheckpointRequired(
    const StreamMetadata& record, const CDCSDKCheckpointPB& cdc_sdk_op_id, bool* is_snapshot) {
  *is_snapshot = false;
  switch (record.GetSourceType()) {
    case XCLUSTER:
      return true;

    case CDCSDK:
      if (cdc_sdk_op_id.write_id() == 0) {
        return true;
      }
      if (CDCServiceImpl::IsCDCSDKSnapshotRequest(cdc_sdk_op_id)) {
        *is_snapshot = true;
        // CDC should update the stream active time in cdc_state table, during snapshot operation to
        // avoid stream expiry.
        return true;
      }
      break;

    default:
      return false;
  }
  return false;
}

bool GetExplicitOpIdAndSafeTime(
    const GetChangesRequestPB* req, OpId* op_id, CDCSDKCheckpointPB* cdc_sdk_explicit_op_id,
    uint64_t* cdc_sdk_explicit_safe_time) {
  if (req->has_explicit_cdc_sdk_checkpoint()) {
    *cdc_sdk_explicit_op_id = req->explicit_cdc_sdk_checkpoint();
    *op_id = OpId::FromPB(*cdc_sdk_explicit_op_id);
    if (!req->explicit_cdc_sdk_checkpoint().has_snapshot_time()) {
      *cdc_sdk_explicit_safe_time = 0;
    } else {
      *cdc_sdk_explicit_safe_time = req->explicit_cdc_sdk_checkpoint().snapshot_time();
    }
    return true;
  }

  return false;
}

bool GetFromOpId(const GetChangesRequestPB* req, OpId* op_id, CDCSDKCheckpointPB* cdc_sdk_op_id) {
  if (req->has_from_checkpoint()) {
    *op_id = OpId::FromPB(req->from_checkpoint().op_id());
  } else if (req->has_from_cdc_sdk_checkpoint()) {
    *cdc_sdk_op_id = req->from_cdc_sdk_checkpoint();
    *op_id = OpId::FromPB(*cdc_sdk_op_id);
  } else {
    return false;
  }
  return true;
}

CoarseTimePoint GetDeadline(const RpcContext& context, client::YBClient* client) {
  CoarseTimePoint deadline = context.GetClientDeadline();
  if (deadline == CoarseTimePoint::max()) {  // Not specified by user.
    deadline = CoarseMonoClock::now() + client->default_rpc_timeout();
  }
  return deadline;
}

Status VerifyArg(const SetCDCCheckpointRequestPB& req) {
  if (!req.has_checkpoint() && !req.has_bootstrap()) {
    return STATUS(InvalidArgument, "OpId is required to set checkpoint");
  }

  if (!req.has_tablet_id()) {
    return STATUS(InvalidArgument, "Tablet ID is required to set checkpoint");
  }

  if (!req.has_stream_id()) {
    return STATUS(InvalidArgument, "Stream ID is required to set checkpoint");
  }

  if (req.has_checkpoint()) {
    OpId op_id = OpId::FromPB(req.checkpoint().op_id());
    if (op_id.term < OpId::Invalid().term || op_id.index < OpId::Invalid().index) {
      LOG(WARNING) << "Received Invalid OpId " << op_id;
      return STATUS_FORMAT(InvalidArgument, "Valid OpId is required to set checkpoint : $0", op_id);
    }
  }
  return Status::OK();
}

// An entry is in "uninitialized state" when its tablet has not been polled yet, e.g. a table
// created after the stream. It holds no checkpoint and no history.
bool IsUninitializedCDCSDKEntry(const CDCStateTableEntry& entry) {
  return entry.checkpoint == OpId::Invalid() && entry.active_time == 0;
}

}  // namespace

template <class ReqType, class RespType>
bool CDCServiceImpl::CheckOnline(const ReqType* req, RespType* resp, rpc::RpcContext* rpc) {
  TRACE("Received RPC $0: $1", rpc->ToString(), req->DebugString());
  if (PREDICT_FALSE(!context_)) {
    SetupErrorAndRespond(
        resp->mutable_error(),
        STATUS(ServiceUnavailable, "Tablet Server is not running"),
        CDCErrorPB::NOT_RUNNING,
        rpc);
    return false;
  }
  return true;
}

void CDCServiceImpl::InitNewTabletStreamEntry(
    const xrepl::StreamId& stream_id, const TabletId& tablet_id,
    std::vector<TabletStreamInfo>* producer_entries_modified,
    std::vector<CDCStateTableEntry>* entries_to_insert) {
  // For CDCSDK the initial checkpoint for each tablet will be maintained
  // in cdc_state table as -1.-1(Invalid), which is the default value of 'op_id'. Checkpoint will be
  // updated when client call setCDCCheckpoint.
  const auto op_id = OpId::Invalid();
  CDCStateTableEntry entry(tablet_id, stream_id);
  entry.checkpoint = op_id;
  entry.active_time = 0;
  entry.cdc_sdk_safe_time = 0;
  entries_to_insert->push_back(std::move(entry));

  producer_entries_modified->push_back({.stream_id = stream_id, .tablet_id = tablet_id});

  impl_->AddTabletCheckpoint(op_id, stream_id, tablet_id);
}

Result<NamespaceId> CDCServiceImpl::GetNamespaceId(
    const std::string& ns_name, YQLDatabase db_type) {
  master::GetNamespaceInfoResponsePB namespace_info_resp;
  RETURN_NOT_OK(client()->GetNamespaceInfo(ns_name, db_type, &namespace_info_resp));

  return namespace_info_resp.namespace_().id();
}

Result<EnumOidLabelMap> CDCServiceImpl::GetEnumMapFromCache(
    const NamespaceName& ns_name, bool cql_namespace) {
  {
    yb::SharedLock<decltype(mutex_)> l(mutex_);
    if (enumlabel_cache_.find(ns_name) != enumlabel_cache_.end()) {
      return enumlabel_cache_.at(ns_name);
    }
  }
  return UpdateEnumCacheAndGetMap(ns_name, cql_namespace);
}

Result<EnumOidLabelMap> CDCServiceImpl::UpdateEnumCacheAndGetMap(
    const NamespaceName& ns_name, bool cql_namespace) {
  std::lock_guard l(mutex_);
  if (enumlabel_cache_.find(ns_name) == enumlabel_cache_.end()) {
    if (cql_namespace) {
      EnumOidLabelMap empty_map;
      enumlabel_cache_[ns_name] = empty_map;
    } else {
      return UpdateEnumMapInCacheUnlocked(ns_name);
    }
  }
  return enumlabel_cache_.at(ns_name);
}

Result<EnumOidLabelMap> CDCServiceImpl::UpdateEnumMapInCacheUnlocked(const NamespaceName& ns_name) {
  EnumOidLabelMap enum_oid_label_map = VERIFY_RESULT(client()->GetPgEnumOidLabelMap(ns_name));
  enumlabel_cache_[ns_name] = enum_oid_label_map;
  return enumlabel_cache_[ns_name];
}

Result<CompositeAttsMap> CDCServiceImpl::GetCompositeAttsMapFromCache(
    const NamespaceName& ns_name, bool cql_namespace) {
  {
    yb::SharedLock<decltype(mutex_)> l(mutex_);
    if (composite_type_cache_.find(ns_name) != composite_type_cache_.end()) {
      return composite_type_cache_.at(ns_name);
    }
  }
  return UpdateCompositeCacheAndGetMap(ns_name, cql_namespace);
}

Result<CompositeAttsMap> CDCServiceImpl::UpdateCompositeCacheAndGetMap(
    const NamespaceName& ns_name, bool cql_namespace) {
  std::lock_guard l(mutex_);
  if (composite_type_cache_.find(ns_name) == composite_type_cache_.end()) {
    if (cql_namespace) {
      CompositeAttsMap empty_map;
      composite_type_cache_[ns_name] = empty_map;
    } else {
      return UpdateCompositeMapInCacheUnlocked(ns_name);
    }
  }
  return composite_type_cache_.at(ns_name);
}

Result<CompositeAttsMap> CDCServiceImpl::UpdateCompositeMapInCacheUnlocked(
    const NamespaceName& ns_name) {
  CompositeAttsMap enum_oid_label_map = VERIFY_RESULT(client()->GetPgCompositeAttsMap(ns_name));
  composite_type_cache_[ns_name] = enum_oid_label_map;
  return composite_type_cache_[ns_name];
}

Status CDCServiceImpl::CreateCDCStreamForNamespace(
    const CreateCDCStreamRequestPB* req,
    CreateCDCStreamResponsePB* resp,
    CoarseTimePoint deadline) {
  // Used to delete streams in case of failure.
  CDCCreationState creation_state;

  auto scope_exit = ScopeExit([this, &creation_state] { RollbackPartialCreate(creation_state); });

  auto ns_id = VERIFY_RESULT_OR_SET_CODE(
      GetNamespaceId(req->namespace_name(), req->db_type()), CDCError(CDCErrorPB::INVALID_REQUEST));

  // Generate a stream id by calling CreateCDCStream, and also setup the stream in the master.
  std::unordered_map<std::string, std::string> options = GetCreateCDCStreamOptions(req);

  // Forward request to master directly since we support creating CDCSDK stream for a namespace
  // atomically in master now.
  // If FLAGS_ysql_yb_enable_replication_commands, populate the namespace id in the newly added
  // namespace_id field, otherwise use the table_id as done before.
  bool populate_namespace_id_as_table_id = !FLAGS_ysql_yb_enable_replication_commands;

  // Consistent Snapshot option
  std::optional<CDCSDKSnapshotOption> snapshot_option = std::nullopt;
  if (req->has_cdcsdk_consistent_snapshot_option()) {
     snapshot_option = req->cdcsdk_consistent_snapshot_option();
  }

  // Dynamic Tables option
  CDCSDKDynamicTablesOption dynamic_tables_option =
      CDCSDKDynamicTablesOption::DYNAMIC_TABLES_ENABLED;
  if (req->has_cdcsdk_stream_create_options() &&
      req->cdcsdk_stream_create_options().has_cdcsdk_dynamic_tables_option()) {
     dynamic_tables_option = req->cdcsdk_stream_create_options().cdcsdk_dynamic_tables_option();
  }

  std::vector<TableId> bound_table_ids;
  if (req->has_cdcsdk_stream_create_options() &&
      req->cdcsdk_stream_create_options().has_bound_table_ids()) {
    const auto& ids = req->cdcsdk_stream_create_options().bound_table_ids().table_ids();
    bound_table_ids.assign(ids.begin(), ids.end());
  }

  xrepl::StreamId db_stream_id = VERIFY_RESULT_OR_SET_CODE(
      client()->CreateCDCSDKStreamForNamespace(
          ns_id, options, populate_namespace_id_as_table_id, ReplicationSlotName(""), std::nullopt,
          snapshot_option, deadline, dynamic_tables_option,
          nullptr /* consistent_snapshot_time_out */,
          std::nullopt /* lsn_type */,
          std::nullopt /* ordering_mode */,
          bound_table_ids),
      CDCError(CDCErrorPB::INTERNAL_ERROR));
  resp->set_db_stream_id(db_stream_id.ToString());
  return Status::OK();
}

void CDCServiceImpl::CreateCDCStream(
    const CreateCDCStreamRequestPB* req, CreateCDCStreamResponsePB* resp, RpcContext context) {
  if (!CheckOnline(req, resp, &context)) {
    return;
  }

  if (req->has_table_id() || req->source_type() == XCLUSTER) {
    RPC_STATUS_RETURN_ERROR(
        STATUS(InvalidArgument, "xCluster stream should be created on master"),
        resp->mutable_error(), CDCErrorPB::INVALID_REQUEST, context);
  }

  RPC_CHECK_AND_RETURN_ERROR(
      req->has_namespace_name(),
      STATUS(InvalidArgument, "Table ID or Database name is required to create CDCSDK stream"),
      resp->mutable_error(), CDCErrorPB::INVALID_REQUEST, context);

  // Return error if we see that no checkpoint type has been populated.
  RPC_CHECK_AND_RETURN_ERROR(
      req->has_checkpoint_type(),
      STATUS(InvalidArgument, "Checkpoint type is required to create a CDCSDK stream"),
      resp->mutable_error(), CDCErrorPB::INVALID_REQUEST, context);

  if (!FLAGS_cdc_enable_implicit_checkpointing) {
    RPC_CHECK_AND_RETURN_ERROR(
        req->source_type() == CDCSDK && req->checkpoint_type() != IMPLICIT,
        STATUS(InvalidArgument, "Stream creation with IMPLICIT checkpointing is disabled."),
        resp->mutable_error(), CDCErrorPB::INVALID_REQUEST, context);
  }

  auto deadline = GetDeadline(context, client());
  Status status = CreateCDCStreamForNamespace(req, resp, deadline);
  CDCError error(status);

  if (!status.ok()) {
    SetupErrorAndRespond(resp->mutable_error(), status, error.value(), &context);
    return;
  }

  context.RespondSuccess();
}

Result<SetCDCCheckpointResponsePB> CDCServiceImpl::SetCDCCheckpoint(
    const SetCDCCheckpointRequestPB& req, CoarseTimePoint deadline) {
  VLOG(1) << "Received SetCDCCheckpoint request " << req.ShortDebugString();

  RETURN_NOT_OK_SET_CODE(VerifyArg(req), CDCError(CDCErrorPB::INVALID_REQUEST));

  auto stream_id = VERIFY_STRING_TO_STREAM_ID(req.stream_id());
  auto record = VERIFY_RESULT(GetStream(stream_id));

  if (record->GetSourceType() != XCLUSTER) {
    LOG(INFO) << "SetCDCCheckpoint is not supported for xCluster stream " << req.tablet_id();
  }
  RSTATUS_DCHECK(record->GetSourceType() != XCLUSTER,
      InvalidArgument, "SetCDCCheckpoint is not supported for xCluster stream $0", stream_id);

  if (record->GetCheckpointType() != EXPLICIT) {
    LOG(WARNING) << "Setting the checkpoint explicitly even though the checkpoint type is implicit";
  }

  auto tablet_peer = context_->LookupTablet(req.tablet_id());

  // Case-1 The connected tserver does not contain the requested tablet_id.
  // Case-2 The connected tserver does not contain the tablet LEADER.
  if ((!tablet_peer || tablet_peer->IsNotLeader()) && req.serve_as_proxy()) {
    // Proxy to the leader
    auto ts_leader = GetLeaderTServer(req.tablet_id(), /*use_cache=*/false);
    RETURN_NOT_OK_SET_CODE(ts_leader, CDCError(CDCErrorPB::NOT_LEADER));
    auto cdc_proxy = GetCDCServiceProxy(*ts_leader);

    SetCDCCheckpointRequestPB new_req;
    new_req.CopyFrom(req);
    new_req.set_serve_as_proxy(false);

    rpc::RpcController rpc;
    rpc.set_deadline(deadline);
    SetCDCCheckpointResponsePB resp;
    if (tablet_peer) {
      VLOG(2) << "Current tablet_peer: " << tablet_peer->permanent_uuid()
              << "is not a LEADER for tablet_id: " << req.tablet_id()
              << " so handovering to the actual LEADER.";
    } else {
      VLOG(2) << "Current TServer doesn not host tablet_id: " << req.tablet_id()
              << " so handovering to the actual LEADER.";
    }

    RETURN_NOT_OK_SET_CODE(
        cdc_proxy->SetCDCCheckpoint(new_req, &resp, &rpc), CDCError(CDCErrorPB::INTERNAL_ERROR));
    return resp;
  }

  // Case-3 The connected tserver is the tablet LEADER but not yet ready.
  if (!tablet_peer || !tablet_peer->IsLeaderAndReady()) {
    VLOG(2) << "Current LEADER is not ready to serve tablet_id: " << req.tablet_id();
    return STATUS(
        LeaderNotReadyToServe, "Not ready to serve", CDCError(CDCErrorPB::LEADER_NOT_READY));
  }

  RETURN_NOT_OK_SET_CODE(
      CheckCanServeTabletData(*tablet_peer->tablet_metadata()),
      CDCError(CDCErrorPB::LEADER_NOT_READY));

  TabletStreamInfo producer_tablet{VERIFY_STRING_TO_STREAM_ID(req.stream_id()), req.tablet_id()};
  RETURN_NOT_OK_SET_CODE(
      CheckTabletValidForStream(producer_tablet), CDCError(CDCErrorPB::INVALID_REQUEST));

  OpId checkpoint;
  HybridTime cdc_sdk_safe_time = HybridTime::kInvalid;
  bool set_latest_entry = req.bootstrap();
  const string err_message = Format(
      "Unable to get the latest entry op id from "
      "peer $0 and tablet $1 because its log object hasn't been initialized",
      tablet_peer->permanent_uuid(), tablet_peer->tablet_id());
  if (set_latest_entry) {
    // CDC will keep sending log init failure until FLAGS_TEST_cdc_log_init_failure_timeout_seconds
    // is expired.
    auto cdc_log_init_failure_timeout_seconds =
        FLAGS_TEST_cdc_log_init_failure_timeout_seconds;
    if (cdc_log_init_failure_timeout_seconds > 0) {
      if (test_expire_time_cdc_log_init_failure == MonoTime::kUninitialized) {
        test_expire_time_cdc_log_init_failure =
            MonoTime::Now() + MonoDelta::FromSeconds(cdc_log_init_failure_timeout_seconds);
      }

      if (MonoTime::Now() < test_expire_time_cdc_log_init_failure) {
        return STATUS(ServiceUnavailable, err_message, CDCError(CDCErrorPB::LEADER_NOT_READY));
      }
    }

    if (!tablet_peer->log_available()) {
      return STATUS(ServiceUnavailable, err_message, CDCError(CDCErrorPB::LEADER_NOT_READY));
    }
    checkpoint = tablet_peer->log()->GetLatestEntryOpId();
  } else {
    checkpoint = OpId::FromPB(req.checkpoint().op_id());
  }

  if (!tablet_peer->log_available()) {
    return STATUS(ServiceUnavailable, err_message, CDCError(CDCErrorPB::LEADER_NOT_READY));
  }
  auto result = tablet_peer->LeaderSafeTime();
  if (!result.ok()) {
    LOG(WARNING) << "Could not find the leader safe time successfully";
  } else {
    cdc_sdk_safe_time = *result;
  }

  // If bootstrap is false and valid cdcsdk_safe_time is set, than set the input safe_time.
  if (!set_latest_entry && HybridTime::FromPB(req.cdc_sdk_safe_time()) != HybridTime::kInvalid) {
    cdc_sdk_safe_time = HybridTime::FromPB(req.cdc_sdk_safe_time());
  }

  // If set_latest_entry is true i.e. the case of bootstrap, we know it is not a snapshot call.
  // Similarly, if bootstrap (set_latest_entry) is false, we know it is a snapshot call.
  RETURN_NOT_OK_SET_CODE(
      UpdateCheckpointAndActiveTime(
          producer_tablet, checkpoint, checkpoint, GetCurrentTimeMicros(), cdc_sdk_safe_time,
          CDCRequestSource::CDCSDK, /*force_update=*/true, !set_latest_entry),
      CDCError(CDCErrorPB::INTERNAL_ERROR));

  if (req.has_initial_checkpoint() || set_latest_entry) {
    auto result = SetInitialCheckPoint(checkpoint, req.tablet_id(), tablet_peer, cdc_sdk_safe_time);
    RETURN_NOT_OK_SET_CODE(result, CDCError(CDCErrorPB::INTERNAL_ERROR));
  }
  return SetCDCCheckpointResponsePB();
}

void CDCServiceImpl::GetTabletListToPollForCDC(
    const GetTabletListToPollForCDCRequestPB* req,
    GetTabletListToPollForCDCResponsePB* resp,
    RpcContext context) {
  VLOG(1) << "Received GetTabletListToPollForCDC request " << req->ShortDebugString();

  RPC_CHECK_AND_RETURN_ERROR(
      !(req->has_table_info() && req->table_info().table_id().empty() &&
        req->table_info().stream_id().empty()),
      STATUS(InvalidArgument, "StreamId and tableId required"), resp->mutable_error(),
      CDCErrorPB::INVALID_REQUEST, context);

  const auto& table_id = req->table_info().table_id();
  const auto req_stream_id = RPC_VERIFY_STRING_TO_STREAM_ID(req->table_info().stream_id());

  // Look up stream in sys catalog.
  std::vector<TableId> table_ids;
  NamespaceId ns_id;
  std::unordered_map<std::string, std::string> options;
  StreamModeTransactional transactional(false);
  std::optional<uint64_t> consistent_snapshot_time;
  RPC_STATUS_RETURN_ERROR(
      client()->GetCDCStream(
          req_stream_id, &ns_id, &table_ids, &options, &transactional, &consistent_snapshot_time),
      resp->mutable_error(), CDCErrorPB::INTERNAL_ERROR, context);

  // This means the table has not been added to the stream's metadata.
  if (std::find(table_ids.begin(), table_ids.end(), table_id) == table_ids.end()) {
    SetupErrorAndRespond(
        resp->mutable_error(),
        STATUS(NotFound, Format("Table $0 not found under stream", req->table_info().table_id())),
        CDCErrorPB::TABLE_NOT_FOUND, &context);
    return;
  }

  client::YBTableName table_name;
  google::protobuf::RepeatedPtrField<master::TabletLocationsPB> tablets;
  auto stripped_table_id = xcluster::StripSequencesDataAliasIfPresent(table_id);
  table_name.set_table_id(stripped_table_id);
  RPC_STATUS_RETURN_ERROR(
      client()->GetTablets(
          table_name, 0, &tablets, /* partition_list_version =*/nullptr,
          RequireTabletsRunning::kFalse, master::IncludeInactive::kTrue),
      resp->mutable_error(), CDCErrorPB::INTERNAL_ERROR, context);

  std::unordered_map<TabletId, master::TabletLocationsPB> tablet_id_to_tablet_locations_map;
  if (!req->has_tablet_id() || req->tablet_id().empty()) {
    std::set<TabletId> active_or_hidden_tablets;
    std::set<TabletId> parent_tablets;
    std::map<TabletId, TabletId> child_to_parent_mapping;

    for (const auto& tablet : tablets) {
      active_or_hidden_tablets.insert(tablet.tablet_id());
      if (tablet.has_split_parent_tablet_id() && !tablet.split_parent_tablet_id().empty()) {
        const auto& parent_tablet_id = tablet.split_parent_tablet_id();
        parent_tablets.insert(parent_tablet_id);
        child_to_parent_mapping.insert({tablet.tablet_id(), parent_tablet_id});
      }
      tablet_id_to_tablet_locations_map[tablet.tablet_id()] = tablet;
    }

    std::vector<std::pair<TabletId, CDCSDKCheckpointPB>> tablet_checkpoint_pairs;
    RPC_STATUS_RETURN_ERROR(
        GetTabletIdsToPoll(
            req_stream_id, active_or_hidden_tablets, parent_tablets, child_to_parent_mapping,
            &tablet_checkpoint_pairs),
        resp->mutable_error(), CDCErrorPB::INTERNAL_ERROR, context);

    resp->mutable_tablet_checkpoint_pairs()->Reserve(
        static_cast<int>(tablet_checkpoint_pairs.size()));
    for (auto tablet_checkpoint_pair : tablet_checkpoint_pairs) {
      auto tablet_checkpoint_pair_pb = resp->add_tablet_checkpoint_pairs();

      tablet_checkpoint_pair_pb->mutable_tablet_locations()->CopyFrom(
          tablet_id_to_tablet_locations_map[tablet_checkpoint_pair.first]);
      tablet_checkpoint_pair_pb->mutable_cdc_sdk_checkpoint()->CopyFrom(
          tablet_checkpoint_pair.second);
    }
  } else {
    // If the request had tablet_id populated, we will only return the details of the child tablets
    // of the specified tablet.
    boost::container::small_vector<TabletId, 2> child_tablet_ids;
    for (const auto& cur_tablet : tablets) {
      if (cur_tablet.has_split_parent_tablet_id() &&
          cur_tablet.split_parent_tablet_id() == req->tablet_id()) {
        child_tablet_ids.push_back(cur_tablet.tablet_id());
        tablet_id_to_tablet_locations_map[cur_tablet.tablet_id()] = cur_tablet;
      } else if (cur_tablet.tablet_id() == req->tablet_id()) {
        tablet_id_to_tablet_locations_map[cur_tablet.tablet_id()] = cur_tablet;
      }
    }

    // Get the checkpoint from the parent tablet.
    CDCSDKCheckpointPB parent_checkpoint_pb;
    {
      auto last_checkpoint = RPC_VERIFY_RESULT(
          GetLastCheckpointFromCdcState(req_stream_id, req->tablet_id(), CDCRequestSource::CDCSDK),
          resp->mutable_error(), CDCErrorPB::INTERNAL_ERROR, context);
      parent_checkpoint_pb.CopyFrom(last_checkpoint);
    }

    for (const auto& child_tablet_id : child_tablet_ids) {
      TabletStreamInfo cur_child_tablet = {
          .stream_id = req_stream_id, .tablet_id = child_tablet_id};

      auto tablet_checkpoint_pair_pb = resp->add_tablet_checkpoint_pairs();
      tablet_checkpoint_pair_pb->mutable_tablet_locations()->CopyFrom(
          tablet_id_to_tablet_locations_map[child_tablet_id]);

      auto last_checkpoint = RPC_VERIFY_RESULT(
          GetLastCheckpointFromCdcState(
              cur_child_tablet.stream_id, cur_child_tablet.tablet_id, CDCRequestSource::CDCSDK),
          resp->mutable_error(), CDCErrorPB::INTERNAL_ERROR, context);
      // If the child's checkpoint is invalid, we will rely on the parent tablet's checkpoint.
      if (last_checkpoint.term() > 0 && last_checkpoint.index() > 0) {
        CDCSDKCheckpointPB checkpoint_pb;
        checkpoint_pb.CopyFrom(last_checkpoint);
        tablet_checkpoint_pair_pb->mutable_cdc_sdk_checkpoint()->CopyFrom(checkpoint_pb);
      } else {
        tablet_checkpoint_pair_pb->mutable_cdc_sdk_checkpoint()->CopyFrom(parent_checkpoint_pb);
      }
    }
  }

  context.RespondSuccess();
}

void CDCServiceImpl::DeleteCDCStream(
    const DeleteCDCStreamRequestPB* req, DeleteCDCStreamResponsePB* resp, RpcContext context) {
  if (!CheckOnline(req, resp, &context)) {
    return;
  }

  LOG(INFO) << "Received DeleteCDCStream request " << req->ShortDebugString();

  RPC_CHECK_AND_RETURN_ERROR(
      !req->stream_id().empty(),
      STATUS(InvalidArgument, "Stream ID or Database stream ID is required to delete CDC stream"),
      resp->mutable_error(),
      CDCErrorPB::INVALID_REQUEST,
      context);

  vector<xrepl::StreamId> streams;
  for (const auto& stream_id : req->stream_id()) {
    streams.emplace_back(RPC_VERIFY_STRING_TO_STREAM_ID(stream_id));
  }

  Status s = client()->DeleteCDCStream(
      streams,
      (req->has_force_delete() && req->force_delete()),
      (req->has_ignore_errors() && req->ignore_errors()));
  RPC_STATUS_RETURN_ERROR(s, resp->mutable_error(), CDCErrorPB::INTERNAL_ERROR, context);

  context.RespondSuccess();
}

void CDCServiceImpl::ListTablets(
    const ListTabletsRequestPB* req, ListTabletsResponsePB* resp, RpcContext context) {
  if (!CheckOnline(req, resp, &context)) {
    return;
  }

  RPC_CHECK_AND_RETURN_ERROR(
      req->has_stream_id(),
      STATUS(InvalidArgument, "Stream ID is required to list tablets"),
      resp->mutable_error(),
      CDCErrorPB::INVALID_REQUEST,
      context);

  auto stream_id = RPC_VERIFY_STRING_TO_STREAM_ID(req->stream_id());
  auto tablets = RPC_VERIFY_RESULT(
      GetTablets(stream_id), resp->mutable_error(), CDCErrorPB::INTERNAL_ERROR, context);

  if (!req->local_only()) {
    resp->mutable_tablets()->Reserve(tablets.size());
  }

  for (const auto& tablet : tablets) {
    // Filter local tablets if needed.
    if (req->local_only()) {
      bool is_local = false;
      for (const auto& replica : tablet.replicas()) {
        if (replica.ts_info().permanent_uuid() == context_->permanent_uuid()) {
          is_local = true;
          break;
        }
      }

      if (!is_local) {
        continue;
      }
    }

    auto res = resp->add_tablets();
    res->set_tablet_id(tablet.tablet_id());
    res->mutable_tservers()->Reserve(tablet.replicas_size());
    for (const auto& replica : tablet.replicas()) {
      auto tserver = res->add_tservers();
      tserver->mutable_broadcast_addresses()->CopyFrom(replica.ts_info().broadcast_addresses());
      if (tserver->broadcast_addresses_size() == 0) {
        LOG(WARNING) << "No public broadcast addresses found for "
                     << replica.ts_info().permanent_uuid() << ".  Using private addresses instead.";
        tserver->mutable_broadcast_addresses()->CopyFrom(replica.ts_info().private_rpc_addresses());
      }
    }
  }

  context.RespondSuccess();
}

Result<google::protobuf::RepeatedPtrField<master::TabletLocationsPB>> CDCServiceImpl::GetTablets(
    const xrepl::StreamId& stream_id,
    bool ignore_errors) {
  auto stream_metadata = VERIFY_RESULT(GetStream(stream_id, RefreshStreamMapOption::kAlways));
  client::YBTableName table_name;
  google::protobuf::RepeatedPtrField<master::TabletLocationsPB> all_tablets;

  std::vector<TableId> table_ids = stream_metadata->GetTableIds();

  for (const auto& table_id : table_ids) {
    google::protobuf::RepeatedPtrField<master::TabletLocationsPB> tablets;
    auto stripped_table_id = xcluster::StripSequencesDataAliasIfPresent(table_id);
    table_name.set_table_id(stripped_table_id);
    Status s = client()->GetTablets(
        table_name, 0, &tablets, /* partition_list_version =*/nullptr,
        RequireTabletsRunning::kFalse, master::IncludeInactive::kTrue);

    if (!s.ok()) {
      if (ignore_errors) {
        LOG(WARNING) << "Fetching tablets for table " << table_name.table_id()
                     << " failed with error: " << s;
        continue;
      }

      return s;
    }

    all_tablets.MergeFrom(tablets);
  }

  return all_tablets;
}

Result<TabletCheckpoint> CDCServiceImpl::TEST_GetTabletInfoFromCache(
    const TabletStreamInfo& producer_tablet) {
  return impl_->TEST_GetTabletInfoFromCache(producer_tablet);
}

bool CDCServiceImpl::IsReplicationPausedForStream(const std::string& stream_id) const {
  SharedLock l(mutex_);
  return paused_xcluster_producer_streams_.contains(stream_id);
}

void CDCServiceImpl::GetChanges(
    const GetChangesRequestPB* req, GetChangesResponsePB* resp, RpcContext context) {
  const auto start_time = MonoTime::Now();
  if (req->cdc_table_options().has_sys_catalog_poller_ts_uuid()) {
    if (const auto poller_stream_id = xrepl::StreamId::FromString(req->stream_id());
        poller_stream_id.ok()) {
      context_->CdcTableSysCatalogPolled(
          *poller_stream_id, req->cdc_table_options().sys_catalog_poller_ts_uuid());
    }
  }
  RPC_CHECK_AND_RETURN_ERROR(
      get_changes_rpc_sem_.TryAcquire(), STATUS(LeaderNotReadyToServe, "Not ready to serve"),
      resp->mutable_error(), CDCErrorPB::LEADER_NOT_READY, context);

  auto scope_exit = ScopeExit([this] { get_changes_rpc_sem_.Release(); });

  if (!CheckOnline(req, resp, &context)) {
    return;
  }
  YB_LOG_EVERY_N_SECS_OR_VLOG(INFO, 300, 5)
      << "Received GetChanges request " << req->ShortDebugString();

  // Mocking the error set by the flag TEST_cdc_simulate_error_for_get_changes for testing purposes.
  auto status = TEST_SimulateError();
  if (!status.ok()) {
    RPC_STATUS_RETURN_ERROR(status, resp->mutable_error(), CDCErrorPB::INTERNAL_ERROR, context);
  }

  RPC_CHECK_AND_RETURN_ERROR(
      req->has_tablet_id(),
      STATUS(InvalidArgument, "Tablet ID is required to get CDC changes"),
      resp->mutable_error(),
      CDCErrorPB::INVALID_REQUEST,
      context);
  RPC_CHECK_AND_RETURN_ERROR(
      req->has_stream_id() || req->has_db_stream_id(),
      STATUS(InvalidArgument, "Stream ID/DB Stream ID is required to get CDC changes"),
      resp->mutable_error(),
      CDCErrorPB::INVALID_REQUEST,
      context);

  ash::WaitStateInfo::UpdateCurrentTabletId(req->tablet_id());

  auto stream_id = RPC_VERIFY_STRING_TO_STREAM_ID(
      req->has_db_stream_id() ? req->db_stream_id() : req->stream_id());

  CoarseTimePoint deadline = GetDeadline(context, client());

  // Check that requested tablet_id is part of the CDC stream.
  TabletStreamInfo producer_tablet = {.stream_id = stream_id, .tablet_id = req->tablet_id()};

  status = CheckTabletValidForStream(producer_tablet);
  if (!status.ok()) {
    RPC_STATUS_RETURN_ERROR(
        status, resp->mutable_error(),
        status.IsTabletSplit() ? CDCErrorPB::TABLET_SPLIT : CDCErrorPB::INVALID_REQUEST, context);
  }

  auto tablet_peer = context_->LookupTablet(req->tablet_id());

  auto original_leader_term = tablet_peer ? tablet_peer->LeaderTerm() : OpId::kUnknownTerm;

  bool isNotLeader = tablet_peer && tablet_peer->IsNotLeader();
  if (!tablet_peer || isNotLeader) {
    if (req->serve_as_proxy()) {
      // Forward GetChanges() to tablet leader. This commonly happens in Kubernetes setups.
      auto context_ptr = std::make_shared<RpcContext>(std::move(context));
      VLOG(2)
          << "GetChangesRpc::TabletLeaderGetChanges is called because serve_as_proxy is turned on";
      TabletLeaderGetChanges(req, resp, context_ptr, tablet_peer);
      return;
    }
  }
  if (isNotLeader) {
    tserver::FillTabletConsensusInfo(resp, tablet_peer->tablet_id(), tablet_peer);
  }

  // If we can't serve this tablet...
  RPC_CHECK_NE_AND_RETURN_ERROR(
      tablet_peer, nullptr, STATUS_FORMAT(NotFound, "Tablet $0 not found", req->tablet_id()),
      resp->mutable_error(), CDCErrorPB::TABLET_NOT_FOUND, context);

  RPC_CHECK_AND_RETURN_ERROR(
      !tablet_peer->IsNotLeader(),
      STATUS_FORMAT(
          NotFound, "Not leader for $0 $1", req->tablet_id(), tablet_peer->LeaderStatus()),
      resp->mutable_error(),
      CDCErrorPB::TABLET_NOT_FOUND,
      context);

  RPC_CHECK_AND_RETURN_ERROR(
      tablet_peer->IsLeaderAndReady(),
      STATUS(LeaderNotReadyToServe, "Not ready to serve"),
      resp->mutable_error(),
      CDCErrorPB::LEADER_NOT_READY,
      context);
  // Fill in tablet consensus info now we know that the tablet exists and is leader.
  tserver::FillTabletConsensusInfoIfRequestOpIdStale(tablet_peer, req, resp);
  auto stream_meta_ptr = RPC_VERIFY_RESULT(
      GetStream(stream_id, RefreshStreamMapOption::kIfInitiatedState), resp->mutable_error(),
      CDCErrorPB::INTERNAL_ERROR, context);
  StreamMetadata& record = *stream_meta_ptr;

  // Polling sys catalog tablet is only supported for CDC.
  RPC_CHECK_AND_RETURN_ERROR(
      !tablet_peer->tablet_metadata()->IsSysCatalog() || record.GetSourceType() == CDCSDK,
      STATUS(InvalidArgument, "Polling sys catalog tablet is only supported for CDC"),
      resp->mutable_error(),
      CDCErrorPB::INVALID_REQUEST,
      context);

  if (record.GetSourceType() == CDCSDK) {
    RPC_STATUS_RETURN_ERROR(
        CheckTabletNotOfInterest(producer_tablet), resp->mutable_error(),
        CDCErrorPB::INTERNAL_ERROR, context);

    if (!FLAGS_TEST_cdcsdk_skip_stream_active_check) {
      RPC_STATUS_RETURN_ERROR(
          CheckStreamActive(producer_tablet), resp->mutable_error(), CDCErrorPB::INTERNAL_ERROR,
          context);
      impl_->UpdateActiveTime(producer_tablet);
    }

    if (record.GetSourceType() == CDCSDK) {
      YB_LOG_EVERY_N_SECS_OR_VLOG(INFO, 300, 1) << tablet_peer->AllCDCRetentionBarriersToString();
    }

    if (IsCDCSDKSnapshotDone(*req)) {
      // Remove 'kCDCSDKSnapshotKey' from the colocated snapshot row, to indicate that the snapshot
      // is done.
      RPC_STATUS_RETURN_ERROR(
          UpdateSnapshotDone(
              stream_id, req->tablet_id(),
              tablet_peer->tablet_metadata()->colocated() ? req->table_id() : "",
              req->from_cdc_sdk_checkpoint()),
          resp->mutable_error(), CDCErrorPB::INTERNAL_ERROR, context);

      // We will return the streaming checkpoint as a response, so that the connector will start
      // streaming from that point.
      auto streaming_checkpoint_pb = RPC_VERIFY_RESULT(
          GetLastCheckpointFromCdcState(stream_id, req->tablet_id(), CDCRequestSource::CDCSDK),
          resp->mutable_error(), CDCErrorPB::INTERNAL_ERROR, context);
      streaming_checkpoint_pb.set_key("");
      streaming_checkpoint_pb.set_write_id(0);
      resp->mutable_cdc_sdk_checkpoint()->CopyFrom(streaming_checkpoint_pb);
      context.RespondSuccess();
      return;
    }
  }
  // This is the leader tablet, so mark cdc as enabled.
  SetCDCServiceEnabled();

  OpId from_op_id;
  CDCSDKCheckpointPB cdc_sdk_from_op_id;

  OpId explicit_op_id;
  CDCSDKCheckpointPB cdc_sdk_explicit_op_id;
  uint64_t cdc_sdk_explicit_safe_time = 0;

  bool got_explicit_checkpoint_from_request = false;
  if (record.GetCheckpointType() == EXPLICIT) {
    got_explicit_checkpoint_from_request = GetExplicitOpIdAndSafeTime(
        req, &explicit_op_id, &cdc_sdk_explicit_op_id, &cdc_sdk_explicit_safe_time);
  }

  std::optional<uint64_t> consistent_snapshot_time = record.GetConsistentSnapshotTime();
  if (consistent_snapshot_time.has_value()) {
    VLOG(2) << "consistent snapshot time from metadata = "
            << *consistent_snapshot_time;
  } else {
    VLOG(2) << "consistent snapshot time not present in metadata";
  }

  // Get opId from request.
  if (!GetFromOpId(req, &from_op_id, &cdc_sdk_from_op_id)) {
    auto last_checkpoint = RPC_VERIFY_RESULT(
        GetLastCheckpoint(producer_tablet, stream_meta_ptr.get()->GetSourceType(), false),
        resp->mutable_error(), CDCErrorPB::INTERNAL_ERROR, context);
    YB_LOG_EVERY_N_SECS_OR_VLOG(INFO, 10, 1)
        << "GetChanges called on T " << req->tablet_id() << " S " << req->stream_id()
        << " without an index. Using last checkpoint: " << last_checkpoint;
    if (record.GetSourceType() == XCLUSTER) {
      from_op_id = last_checkpoint;
    } else {
      // This is the initial checkpoint set in cdc_state table, during create of CDCSDK
      // create stream, so throw an exeception to client to call setCDCCheckpoint or  take Snapshot.
      if (last_checkpoint == OpId::Invalid()) {
        SetupErrorAndRespond(
            resp->mutable_error(),
            STATUS_FORMAT(
                InvalidArgument,
                "Invalid checkpoint $0 for tablet $1. Hint: set checkpoint explicitly or take "
                "snapshot",
                last_checkpoint, req->tablet_id()),
            CDCErrorPB::INTERNAL_ERROR, &context);
        return;
      }
      last_checkpoint.ToPB(&cdc_sdk_from_op_id);
      from_op_id = OpId::FromPB(cdc_sdk_from_op_id);
    }
  }

  bool is_replication_paused_for_stream = IsReplicationPausedForStream(req->stream_id());
  if (is_replication_paused_for_stream || PREDICT_FALSE(FLAGS_TEST_block_get_changes)) {
    if (is_replication_paused_for_stream && VLOG_IS_ON(1)) {
      YB_LOG_EVERY_N_SECS(INFO, 300)
          << "Replication is paused from the producer for stream: " << req->stream_id();
      // Below log line used in tests to detect when streams are paused.
      VLOG(3) << "Replication is paused from the producer for stream: " << req->stream_id();
    }
    // Returning success to slow down polling on the consumer side while replication is paused or
    // early exit for testing purpose.
    from_op_id.ToPB(resp->mutable_checkpoint()->mutable_op_id());
    context.RespondSuccess();
    return;
  }

  int64_t last_readable_index;
  consensus::ReplicateMsgsHolder msgs_holder;
  MemTrackerPtr mem_tracker = impl_->GetMemTracker(tablet_peer, producer_tablet);

  // Calculate deadline to be passed to GetChanges.
  CoarseTimePoint get_changes_deadline = CoarseTimePoint::max();
  if (deadline != CoarseTimePoint::max()) {
    // Check if we are too close to calculate a safe deadline.
    RPC_CHECK_AND_RETURN_ERROR(
        deadline - CoarseMonoClock::Now() > 1ms,
        STATUS(TimedOut, "Too close to rpc timeout to call GetChanges."), resp->mutable_error(),
        CDCErrorPB::INTERNAL_ERROR, context);

    // Calculate a safe deadline so that CdcProducer::GetChanges times out
    // 20% faster than CdcServiceImpl::GetChanges. This gives enough
    // time (unless timeouts are unrealistically small) for CdcServiceImpl::GetChanges
    // to finish post-processing and return the partial results without itself timing out.
    const auto safe_deadline =
        deadline - (FLAGS_cdc_read_rpc_timeout_ms * 1ms * FLAGS_cdc_read_safe_deadline_ratio);
    get_changes_deadline = ToCoarse(MonoTime::FromUint64(safe_deadline.time_since_epoch().count()));
  }

  bool report_tablet_split = false;
  HaveMoreMessages have_more_messages = HaveMoreMessages::kFalse;
  CDCThroughputMetrics throughput_metrics;
  // Read the latest changes from the Log.
  if (record.GetSourceType() == XCLUSTER) {
    // Check AutoFlags version and fail early on errors before scanning the WAL.
    if (!ValidateAutoFlagsConfigVersion(*req, *resp, context)) {
      return;
    }
    TEST_SYNC_POINT("GetChanges::AfterFirstValidateAutoFlagsConfigVersion1");
    TEST_SYNC_POINT("GetChanges::AfterFirstValidateAutoFlagsConfigVersion2");
    XClusterGetChangesContext get_changes_context = {
        .stream_id = stream_id,
        .tablet_id = req->tablet_id(),
        .from_op_id = from_op_id,
        .tablet_peer = tablet_peer,
        .update_on_split_op_func =
            std::bind(
                &CDCServiceImpl::UpdateChildrenTabletsOnSplitOpForXCluster, this, producer_tablet,
                _1),
        .mem_tracker = mem_tracker,
        .deadline = get_changes_deadline,
        .stream_metadata = &record,
        .msgs_holder = &msgs_holder,
        .resp = resp,
        .have_more_messages = &have_more_messages,
        .last_readable_opid_index = &last_readable_index,
    };
    status = GetChangesForXCluster(get_changes_context);

    // Check AutoFlags version again if we are sending any records back.
    if (resp->records_size() > 0 && !ValidateAutoFlagsConfigVersion(*req, *resp, context)) {
      return;
    }
  } else {
    HybridTime commit_timestamp;
    OpId last_streamed_op_id;
    auto cached_schema_details = impl_->GetOrAddSchema(producer_tablet, req->need_schema_info());

    auto tablet_ptr = RPC_VERIFY_RESULT(
        tablet_peer->shared_tablet(), resp->mutable_error(), CDCErrorPB::INTERNAL_ERROR, context);

    auto schema_packing_storages = impl_->GetSchemaPackingStorages(
        tablet_peer->tablet_metadata()->GetAllColocatedTables(), tablet_ptr->table_type());
    auto namespace_name = tablet_ptr->metadata()->namespace_name();
    auto last_sent_checkpoint = impl_->GetLastStreamedOpId(producer_tablet);
    // If from_op_id is more than the last sent op_id, it indicates a potential stale schema entry.
    if (last_sent_checkpoint == std::nullopt ||
        OpId::FromPB(cdc_sdk_from_op_id) != *last_sent_checkpoint) {
      VLOG(1) << "Stale entry in the cache, because last sent checkpoint: " << *last_sent_checkpoint
              << " less than from_op_id: " << OpId::FromPB(cdc_sdk_from_op_id)
              << ", get proper schema version from system catalog.";
      cached_schema_details.clear();
    }
    bool cql_namespace = tablet_ptr->table_type() == YQL_TABLE_TYPE;
    auto enum_map = RPC_VERIFY_RESULT(
        GetEnumMapFromCache(namespace_name, cql_namespace), resp->mutable_error(),
        CDCErrorPB::INTERNAL_ERROR, context);

    auto composite_atts_map = RPC_VERIFY_RESULT(
        GetCompositeAttsMapFromCache(namespace_name, cql_namespace), resp->mutable_error(),
        CDCErrorPB::INTERNAL_ERROR, context);

    std::optional<uint64_t> getchanges_resp_max_size_bytes = std::nullopt;
    if (FLAGS_enable_cdcsdk_setting_get_changes_response_byte_limit &&
        req->has_getchanges_resp_max_size_bytes()) {
      getchanges_resp_max_size_bytes = req->getchanges_resp_max_size_bytes();
    }

    status = GetChangesForCDCSDK(
        stream_id, req->tablet_id(), cdc_sdk_from_op_id, record, tablet_peer, mem_tracker, enum_map,
        composite_atts_map, req->cdcsdk_request_source(), client(), &msgs_holder, resp,
        &commit_timestamp, &cached_schema_details, &schema_packing_storages, &last_streamed_op_id,
        req->safe_hybrid_time(), consistent_snapshot_time, req->wal_segment_index(),
        req->max_index_in_sort_window(), &last_readable_index,
        tablet_peer->tablet_metadata()->colocated() ? req->table_id() : "",
        get_changes_deadline, getchanges_resp_max_size_bytes, &throughput_metrics,
        req->has_cdc_table_options() ? &req->cdc_table_options() : nullptr);
    // This specific error from the docdb_pgapi layer is used to identify enum cache entry is
    // out of date, hence we need to repopulate.
    if (status.IsCacheMissError()) {
      {
        string message = status.ToUserMessage(false);
        if (message == "enum") {
          // Recreate the enum cache entry for the corresponding namespace.
          std::lock_guard l(mutex_);
          enum_map = RPC_VERIFY_RESULT(
              UpdateEnumMapInCacheUnlocked(namespace_name), resp->mutable_error(),
              CDCErrorPB::INTERNAL_ERROR, context);
        } else if (message == "composite") {
          std::lock_guard l(mutex_);
          composite_atts_map = RPC_VERIFY_RESULT(
              UpdateCompositeMapInCacheUnlocked(namespace_name), resp->mutable_error(),
              CDCErrorPB::INTERNAL_ERROR, context);
        }
      }
      // Clean all the records which got added in the resp, till the enum cache miss failure is
      // encountered.
      resp->clear_cdc_sdk_proto_records();
      if (req->has_need_schema_info() && req->need_schema_info()) {
        VLOG(2) << "Clearing cached schema for tablet " << req->tablet_id()
                << "since the response needs schema details.";
        cached_schema_details.clear();
      }

      VLOG(2) << "Handling GetChanges retry internally for tablet " << req->tablet_id()
              << " for error: " << status.ToString();
      status = GetChangesForCDCSDK(
          stream_id, req->tablet_id(), cdc_sdk_from_op_id, record, tablet_peer, mem_tracker,
          enum_map, composite_atts_map, req->cdcsdk_request_source(), client(), &msgs_holder, resp,
          &commit_timestamp, &cached_schema_details, &schema_packing_storages, &last_streamed_op_id,
          req->safe_hybrid_time(), consistent_snapshot_time, req->wal_segment_index(),
          req->max_index_in_sort_window(), &last_readable_index,
          tablet_peer->tablet_metadata()->colocated() ? req->table_id() : "",
          get_changes_deadline, getchanges_resp_max_size_bytes, &throughput_metrics,
          req->has_cdc_table_options() ? &req->cdc_table_options() : nullptr);
    }
    // This specific error indicates that a tablet split occured on the tablet.
    if (status.IsTabletSplit()) {
      LOG(INFO) << "Updating children tablets on detected split on tablet "
                << producer_tablet.tablet_id;
      status = UpdateChildrenTabletsOnSplitOpForCDCSDK(producer_tablet);
      RPC_STATUS_RETURN_ERROR(status, resp->mutable_error(), CDCErrorPB::INTERNAL_ERROR, context);

      report_tablet_split = true;
    }

    impl_->UpdateCDCStateMetadata(
        producer_tablet, commit_timestamp, cached_schema_details,
        OpId::FromPB(resp->cdc_sdk_checkpoint()));
    impl_->UpdateSchemaPackingStorages(schema_packing_storages);
  }

  if (FLAGS_enable_xcluster_stat_collection) {
    const auto latest_wal_index = tablet_peer->log()->GetLatestEntryOpId().index;
    auto sent_index = resp->checkpoint().op_id().index();
    auto num_records = resp->records_size();
    auto bytes_sent = num_records > 0 ? resp->ByteSizeLong() : 0;
    record.GetTabletMetadata(req->tablet_id())
        ->UpdateStats(start_time, status, num_records, bytes_sent, sent_index, latest_wal_index);
  }

  if (record.GetSourceType() == XCLUSTER) {
    auto tablet_metric_result =
        GetXClusterTabletMetrics(*tablet_peer.get(), producer_tablet.stream_id);
    if (tablet_metric_result) {
      tablet_metric_result.get()->is_bootstrap_required->set_value(status.IsNotFound());
    }
  }

  VLOG_WITH_FUNC(1)
      << "T " << req->tablet_id() << ", record: " << AsString(record) << " sending response: "
      << AsString(*resp);
  if (record.GetSourceType() == CDCSDK && FLAGS_enable_cdcsdk_lag_collection) {
    LogGetChangesLagForCDCSDK(stream_id, *resp);
  }

  RPC_STATUS_RETURN_ERROR(
      status,
      resp->mutable_error(),
      CDCError::ValueFromStatus(status).value_or(CDCErrorPB::UNKNOWN_ERROR),
      context);
  tablet_peer = context_->LookupTablet(req->tablet_id());

  // Verify leadership was maintained for the duration of the GetChanges() read.
  RPC_CHECK_AND_RETURN_ERROR(
      tablet_peer && tablet_peer->IsLeaderAndReady() &&
          tablet_peer->LeaderTerm() == original_leader_term,
      STATUS_FORMAT(NotFound, "Not leader for $0", req->tablet_id()), resp->mutable_error(),
      CDCErrorPB::TABLET_NOT_FOUND, context);

  if (FLAGS_TEST_cdcsdk_enable_cdc_table && record.GetSourceType() == CDCSDK &&
      req->tablet_id() == master::kSysCatalogTabletId) {
    // Before the caller gets the response: see CdcsdkManager::ProcessSysCatalogChanges for why
    // the order matters. If this fails, the caller asks for the same changes again.
    RPC_STATUS_RETURN_ERROR(
        context_->ProcessCdcTableSysCatalogChanges(stream_id, *resp, deadline),
        resp->mutable_error(), CDCErrorPB::INTERNAL_ERROR, context);
  }

  // Store information about the last server read & remote client ACK.
  uint64_t last_record_hybrid_time =
      resp->records_size() > 0
          ? resp->records(resp->records_size() - 1).time()
          : ((resp->cdc_sdk_proto_records_size() > 0 &&
              resp->cdc_sdk_proto_records(resp->cdc_sdk_proto_records_size() - 1)
                  .row_message()
                  .has_commit_time())
                 ? resp->cdc_sdk_proto_records(resp->cdc_sdk_proto_records_size() - 1)
                       .row_message()
                       .commit_time()
                 : 0);

  bool snapshot_bootstrap = IsCDCSDKSnapshotBootstrapRequest(cdc_sdk_from_op_id);
  if (record.GetCheckpointType() == IMPLICIT ||
      (record.GetCheckpointType() == EXPLICIT &&
       ((got_explicit_checkpoint_from_request && explicit_op_id != OpId::Invalid()) ||
        snapshot_bootstrap))) {
    bool is_snapshot = false;
    bool is_colocated = tablet_peer->tablet_metadata()->colocated();
    OpId snapshot_op_id = OpId::Invalid();
    std::string snapshot_key = "";

    // If snapshot operation or before image is enabled, don't allow compaction.
    std::optional<HybridTime> cdc_sdk_safe_time;
    if (record.GetCheckpointType() == EXPLICIT) {
      if (snapshot_bootstrap) {
        if (resp->safe_hybrid_time() == 0) {
          LOG(WARNING) << "Response safe time is 0 for tablet " << tablet_peer->tablet_id()
                       << ", stream: " << stream_id
                       << ", setting cdc_sdk_safe_time to HybridTime::kInitial";
        }
        cdc_sdk_safe_time = (resp->safe_hybrid_time() == 0)
                                ? HybridTime::kInitial
                                : HybridTime::FromPB(resp->safe_hybrid_time());
      } else if (cdc_sdk_explicit_safe_time != 0) {
        cdc_sdk_safe_time = HybridTime::FromPB(cdc_sdk_explicit_safe_time);
      }
    } else if (req->safe_hybrid_time() != -1) {
      cdc_sdk_safe_time = HybridTime::FromPB(req->safe_hybrid_time());
    } else {
      YB_LOG_EVERY_N_SECS(WARNING, 600)
          << "safe_hybrid_time is not present in request, using response to get safe_hybrid_time";
      cdc_sdk_safe_time = HybridTime::FromPB(resp->safe_hybrid_time());
    }

    if (UpdateCheckpointRequired(record, cdc_sdk_from_op_id, &is_snapshot)) {
      // This is the snapshot bootstrap operation, so taking the checkpoint from the resp.
      if (is_snapshot) {
        snapshot_op_id =
            OpId(resp->cdc_sdk_checkpoint().term(), resp->cdc_sdk_checkpoint().index());
        snapshot_key = (record.GetCheckpointType() == EXPLICIT) ?
                          req->explicit_cdc_sdk_checkpoint().key()
                            : req->from_cdc_sdk_checkpoint().key();

        if (snapshot_bootstrap) {
          LOG(INFO) << "Snapshot bootstrapping is initiated for tablet_id: " << req->tablet_id()
                    << " with stream_id: " << stream_id
                    << ", we will update the checkpoint: " << snapshot_op_id
                    << ", cdcsdk safe time: " << *cdc_sdk_safe_time;
        }

        // If this is the first 'GetChanges'call with snapshot_key empty and the table_id set in the
        // request, this means this is the first snapshot call for a colocated tablet with the
        // requested table_id.
        if (snapshot_key.empty() && req->has_table_id() && record.GetSourceType() == CDCSDK &&
            is_colocated) {
          RPC_STATUS_RETURN_ERROR(
              InsertRowForColocatedTableInCDCStateTable(
                  producer_tablet, req->table_id(), snapshot_op_id, cdc_sdk_safe_time),
              resp->mutable_error(), CDCErrorPB::INTERNAL_ERROR, context);
          LOG(INFO) << "Added row in cdc_state table for stream: " << producer_tablet.stream_id
                    << ", tablet: " << producer_tablet.tablet_id
                    << ", colocated table: " << req->table_id();
        }
      }

      // In IMPLICIT mode the from_op_id itself will be the checkpoint.
      OpId commit_op_id = from_op_id;
      if (snapshot_bootstrap) {
        // During snapshot irrespective of IMPLICIT or EXPLICIT mode, we will use the snapshot_op_id
        // as checkpoint.
        commit_op_id = snapshot_op_id;
      } else if (record.GetCheckpointType() == EXPLICIT) {
        commit_op_id = explicit_op_id;
      }

      bool force_update = req->force_update_cdc_state_checkpoint() || snapshot_bootstrap;
      // A CDC table poller runs this handler in its own thread. A write to a cdc_state tablet that
      // has lost its majority, as at tserver shutdown, would hold that thread, and the shutdown
      // that joins it, for the session's timeout, 60 s by default, so the call's deadline bounds
      // it. Other callers don't wait for the handler past their timeout.
      const auto checkpoint_write_deadline =
          req->has_cdc_table_options() ? deadline : CoarseTimePoint::max();
      RPC_STATUS_RETURN_ERROR(
          UpdateCheckpointAndActiveTime(
              producer_tablet, OpId::FromPB(resp->checkpoint().op_id()), commit_op_id,
              last_record_hybrid_time, cdc_sdk_safe_time, record.GetSourceType(), force_update,
              is_snapshot, snapshot_key, (is_snapshot && is_colocated) ? req->table_id() : "",
              checkpoint_write_deadline),
          resp->mutable_error(), CDCErrorPB::INTERNAL_ERROR, context);
    }

    // TODO(#25632): Due to incorrect memory tracking in log cache, we accumulate a lot of untracked
    // memory on tserver if log cache fills up. This can come up especially if CDC starts lagging.
    // As a workaround, we don't retain log cache entries for CDCSDK streams. We should go back to
    // previous mechanism once this bug is fixed.
    if (record.GetSourceType() == CDCRequestSource::XCLUSTER) {
      RPC_STATUS_RETURN_ERROR(
          DoUpdateCDCConsumerOpId(
              tablet_peer, impl_->GetMinSentCheckpointForTablet(req->tablet_id()),
              req->tablet_id()),
          resp->mutable_error(), CDCErrorPB::INTERNAL_ERROR, context);
    }
  }

  // We don't want to create metrics for the sys catalog tablet.
  if (producer_tablet.tablet_id != master::kSysCatalogTabletId) {
    // Update relevant GetChanges metrics before handing off the Response.
    UpdateTabletMetrics(
        *resp, producer_tablet, tablet_peer, from_op_id, record, last_readable_index,
        have_more_messages, throughput_metrics, start_time);
  }

  if (report_tablet_split) {
    // Here we just remove the entries of the tablet from the in-memory caches. The deletion from
    // the 'cdc_state' table will happen when the hidden parent tablet will be deleted
    // asynchronously.
    impl_->EraseTabletAndStreamEntry(producer_tablet);

    SetupErrorAndRespond(
        resp->mutable_error(),
        STATUS(TabletSplit, Format("Tablet Split detected on $0", req->tablet_id())),
        CDCErrorPB::TABLET_SPLIT, &context);
    return;
  }
  if (record.GetSourceType() == XCLUSTER) {
    LOG_SLOW_EXECUTION_EVERY_N_SECS(INFO, 1 /* n_secs */, 100 /* max_expected_millis */,
        Format("Rate limiting GetChanges request for tablet $0", req->tablet_id())) {
      rate_limiter_->Request(resp->ByteSizeLong(), IOPriority::kHigh);
    };
  }
  context.RespondSuccess();
}

Status CDCServiceImpl::UpdatePeersCdcMinReplicatedIndex(
    const TabletId& tablet_id, const TabletCDCCheckpointInfo& cdc_checkpoint_min,
    bool ignore_failures, bool initial_retention_barrier,
    tablet::CDCRetentionBarrierMoveSelector barrier_move_selector) {
  std::vector<client::internal::RemoteTabletServer*> servers;
  RETURN_NOT_OK(GetTServers(tablet_id, &servers));

  for (const auto& server : servers) {
    if (server->IsLocal()) {
      // We modify our log directly. Avoid calling itself through the proxy.
      continue;
    }
    VLOG(1) << "Modifying remote peer " << server->ToString();
    auto proxy = GetCDCServiceProxy(server);
    UpdateCdcReplicatedIndexRequestPB update_index_req;
    UpdateCdcReplicatedIndexResponsePB update_index_resp;
    update_index_req.add_tablet_ids(tablet_id);
    update_index_req.add_replicated_indices(cdc_checkpoint_min.cdc_op_id.index);
    update_index_req.add_replicated_terms(cdc_checkpoint_min.cdc_op_id.term);
    update_index_req.add_cdc_sdk_safe_times(cdc_checkpoint_min.cdc_sdk_safe_time.ToUint64());
    cdc_checkpoint_min.cdc_sdk_op_id.ToPB(update_index_req.add_cdc_sdk_consumed_ops());
    update_index_req.add_cdc_sdk_ops_expiration_ms(
        cdc_checkpoint_min.cdc_sdk_op_id_expiration.ToMilliseconds());
    update_index_req.set_initial_retention_barrier(initial_retention_barrier);
    update_index_req.set_skip_moving_wal_retention_barrier(
        !barrier_move_selector.move_cdc_min_replicated_index);
    update_index_req.set_skip_moving_intents_retention_barrier(
        !barrier_move_selector.move_cdc_sdk_min_checkpoint_op_id);
    update_index_req.set_skip_moving_history_retention_barrier(
        !barrier_move_selector.move_cdc_sdk_safe_time);

    rpc::RpcController rpc;
    rpc.set_timeout(MonoDelta::FromMilliseconds(FLAGS_cdc_write_rpc_timeout_ms));
    auto status = proxy->UpdateCdcReplicatedIndex(update_index_req, &update_index_resp, &rpc);
    if (status.ok() && update_index_resp.has_error()) {
      status = StatusFromPB(update_index_resp.error().status());
    }

    if (!status.ok()) {
      status = status.CloneAndPrepend(
          Format("Failed to update cdc replicated index for tablet $0 on $1: ",
          tablet_id, *server));

      // If UpdateCdcReplicatedIndex failed for one of the tablet peers, don't stop to update
      // the minimum checkpoint to other FOLLOWERs, if ignore_failures is set to 'true'.
      LOG(WARNING) << status;
      if (!ignore_failures) {
        return status;
      }
    }
  }
  return Status::OK();
}

void ComputeLagMetric(
    int64_t last_replicated_micros, int64_t metric_last_timestamp_micros,
    int64_t cdc_state_last_replication_time_micros, scoped_refptr<AtomicGauge<int64_t>> metric) {
  if (metric_last_timestamp_micros == 0) {
    // The tablet metric timestamp is uninitialized, so try to use last replicated time in cdc
    // state.
    if (cdc_state_last_replication_time_micros == 0) {
      // Last replicated time in cdc state is uninitialized as well, so set the metric value to
      // 0 and update later when we have a suitable lower bound.
      metric->set_value(0);
    } else {
      // In the case where no GetChanges request propagates while the producer keeps taking writes,
      // the lag metric will eventually grow large as an indicator of problems.
      // cdc_state returns last_replication_time truncated to milliseconds, so compare at that
      // precision. Otherwise an op in the same millisecond, e.g. the stream's own retention
      // barrier, shows as lag that never clears on a tablet that is not polled.
      int64_t lag_metric =
          last_replicated_micros / MonoTime::kMicrosecondsPerMillisecond *
              MonoTime::kMicrosecondsPerMillisecond -
          cdc_state_last_replication_time_micros;
      metric->set_value(lag_metric > 0 ? lag_metric : 0);
    }
  } else {
    auto lag_metric = last_replicated_micros - metric_last_timestamp_micros;
    metric->set_value(lag_metric > 0 ? lag_metric : 0);
  }
}

void CDCServiceImpl::ProcessMetricsForEmptyChildrenTablets(
    const EmptyChildrenTabletMap& empty_children_tablets,
    TabletInfoToLastReplicationTimeMap* cdc_state_tablets_to_last_replication_time) {
  // Loop through all the children that are missing metrics. For each child, work up the hierarchy
  // until we find a parent with a valid replication time in cdc_state and use that.
  for (const auto& [child_tablet, child_tablet_meta] : empty_children_tablets) {
    std::optional<uint64_t>* cdc_state_last_repl_time =
        FindOrNull(*cdc_state_tablets_to_last_replication_time, child_tablet);
    uint64_t last_replication_time = 0;

    if (cdc_state_last_repl_time) {
      if (*cdc_state_last_repl_time) {
        // Value was filled by another child tablet earlier, can use that.
        last_replication_time = **cdc_state_last_repl_time;
        continue;
      }

      // Need to work our way up the hierarchy until we find a tablet with a valid value.
      auto parent_tablet = child_tablet_meta.parent_tablet_info;
      std::unordered_set<TabletStreamInfo> tablet_hierarchy;
      tablet_hierarchy.insert(child_tablet);

      while (!parent_tablet.tablet_id.empty()) {
        cdc_state_last_repl_time =
            FindOrNull(*cdc_state_tablets_to_last_replication_time, parent_tablet);
        if (!cdc_state_last_repl_time) {
          // Could not find an ancestor tablet with a valid time. Set all metrics to 0.
          VLOG(4) << "Could not find valid ancestor tablet for split tablet id "
                  << child_tablet.ToString();
          break;
        }
        // Check if this tablet has a valid time.
        if (*cdc_state_last_repl_time) {
          last_replication_time = **cdc_state_last_repl_time;
          break;
        }
        // Need to continue up the hierarchy, fetch the next parent tablet.
        tablet_hierarchy.insert(parent_tablet);
        auto tablet_res = GetRemoteTablet(parent_tablet.tablet_id);
        if (!tablet_res.ok()) {
          VLOG(4) << "Error when searching for tablet " << parent_tablet.ToString() << " : "
                  << tablet_res;
          break;
        }
        parent_tablet.tablet_id = (*tablet_res)->split_parent_tablet_id();
      }

      // Fill all children tablets with the found value.
      // If last_replication_time == 0 (ie we didn't find the parent), still update the mappings
      // so that we don't try again on other children.
      for (const auto& tablet : tablet_hierarchy) {
        (*cdc_state_tablets_to_last_replication_time)[tablet] = last_replication_time;
      }
    }
    // Update metrics with this value.
    // If last_replication_time == 0, then the final metric will also be set to 0.
    ComputeLagMetric(
        child_tablet_meta.last_replication_time, last_replication_time, 0,
        child_tablet_meta.tablet_metric->async_replication_committed_lag_micros);
    ComputeLagMetric(
        child_tablet_meta.last_replication_time, last_replication_time, 0,
        child_tablet_meta.tablet_metric->async_replication_sent_lag_micros);
  }
}

Result<StreamIdHybridTimeMap> CDCServiceImpl::GetStreamIdToRestartTimeMap(
    const CDCStateTableRange& table_range, Status* iteration_status,
    StreamIdActiveTimeMap* slot_active_times) {
  StreamIdHybridTimeMap stream_id_to_restart_time;
  for (const auto& entry_result : table_range) {
    if (!entry_result) {
      LOG(WARNING) << "Failed to read cdc_state entry. "
                   << entry_result.status();
      return entry_result.status();
    }
    const auto& entry = *entry_result;

    if (entry.key.tablet_id != kCDCSDKSlotEntryTabletId) {
      continue;
    }

    RSTATUS_DCHECK(
        entry.record_id_commit_time.has_value(), NotFound,
        "Restart time not present in slot entry for the stream {}", entry.key.stream_id);
    stream_id_to_restart_time.emplace(entry.key.stream_id, *entry.record_id_commit_time);
    if (slot_active_times && entry.active_time) {
      slot_active_times->emplace(entry.key.stream_id, *entry.active_time);
    }
  }

  RETURN_NOT_OK(*iteration_status);
  return stream_id_to_restart_time;
}

void CDCServiceImpl::UpdateGetChangesTabletLagMetrics(
    const CDCStateTableEntry& entry, const TabletStreamInfo& tablet_info,
    const std::shared_ptr<tablet::TabletPeer>& tablet_peer, bool is_leader,
    const std::shared_ptr<xrepl::GetChangesTabletMetrics>& tablet_metric,
    EmptyChildrenTabletMap* empty_children_tablets) {
  if (!is_leader) {
    // If we aren't the leader and have already wiped the metric, can exit early.
    // Set all tablet level metrics to 0 since we're not the leader anymore.
    // For certain metrics, such as last_*_physicaltime this leads to us using cdc_state
    // checkpoint values the next time to become leader.
    tablet_metric->ClearMetrics();
    // Also remove this metric metadata so it can be removed by metrics gc.
    RemoveXReplTabletMetrics(tablet_info.stream_id, tablet_peer);
    return;
  }

  // Get the physical time of the last committed record on producer.
  auto last_replicated_micros = GetLastReplicatedTime(tablet_peer);
  auto cdc_state_last_replication_time_micros =
      entry.last_replication_time ? *entry.last_replication_time : 0;
  auto last_sent_micros = tablet_metric->last_read_physicaltime->value();
  auto last_committed_micros = tablet_metric->last_checkpoint_physicaltime->value();

  if (cdc_state_last_replication_time_micros == 0 && last_sent_micros == 0 &&
      last_committed_micros == 0) {
    auto consensus_res = tablet_peer->GetRaftConsensus();
    if (consensus_res.ok()) {
      const auto& parent_tablet_id = (*consensus_res)->split_parent_tablet_id();
      if (!parent_tablet_id.empty()) {
        // This is a child tablet which has not yet been polled yet, so it still has an empty
        // last_replication_time in cdc_state. In order to update metrics, we will use its
        // parent's last_replication_time.
        TabletStreamInfo parent_info = {
            .stream_id = entry.key.stream_id, .tablet_id = parent_tablet_id};
        empty_children_tablets->insert(
            {tablet_info,
             {.parent_tablet_info = parent_info,
              .last_replication_time = last_replicated_micros,
              .tablet_metric = tablet_metric}});
        return;
      }
    }
  }

  ComputeLagMetric(
      last_replicated_micros, last_sent_micros, cdc_state_last_replication_time_micros,
      tablet_metric->async_replication_sent_lag_micros);
  ComputeLagMetric(
      last_replicated_micros, last_committed_micros, cdc_state_last_replication_time_micros,
      tablet_metric->async_replication_committed_lag_micros);

  // Time elapsed since last GetChanges, or since stream creation if no GetChanges received.
  // If no GetChanges received and creation time uninitialized, do not update the metric.
  auto last_getchanges_time = tablet_metric->last_getchanges_time->value();
  if (last_getchanges_time || cdc_state_last_replication_time_micros) {
    last_getchanges_time = last_getchanges_time == 0 ? cdc_state_last_replication_time_micros
                                                     : last_getchanges_time;
    tablet_metric->time_since_last_getchanges->set_value(
        GetCurrentTimeMicros() - last_getchanges_time);
  }
}

void CDCServiceImpl::UpdateMetrics() {
  std::unordered_set<TabletStreamInfo> latest_tablet_stream_entries;
  TabletInfoToLastReplicationTimeMap cdc_state_tablets_to_last_replication_time;
  std::unordered_set<TabletStreamInfo> expired_entries;
  EmptyChildrenTabletMap empty_children_tablets;
  std::vector<CDCStateTableEntry> cdc_table_slot_entries;

  Status iteration_status;
  auto range_result = cdc_state_table_->GetTableRange(
      CDCStateTableEntrySelector().IncludeLastReplicationTime().IncludeData(), &iteration_status);

  if (!range_result) {
    YB_LOG_EVERY_N_SECS(WARNING, 30) << "Could not update metrics: " << range_result.status();
    return;
  }

  StreamIdActiveTimeMap slot_active_times;
  auto stream_id_to_restart_time_result =
      GetStreamIdToRestartTimeMap(*range_result, &iteration_status, &slot_active_times);
  if (!stream_id_to_restart_time_result.ok()) {
    YB_LOG_EVERY_N_SECS(WARNING, 30) << " Error getting restart times for the slots "
                                     << stream_id_to_restart_time_result.status();
  }

  for (auto entry_result : *range_result) {
    if (!entry_result) {
      YB_LOG_EVERY_N_SECS(WARNING, 30) << "Could not update metrics: " << entry_result.status();
      continue;
    }
    const auto& entry = *entry_result;

    // Ignore rows added for colocated tables.
    if (!entry.key.colocated_table_id.empty()) {
      continue;
    }

    // A slot entry has no tablet. That of a slot which streams from the CDC table carries the
    // slot's metrics.
    if (entry.key.tablet_id == kCDCSDKSlotEntryTabletId) {
      if (entry.slot_host_tserver) {
        cdc_table_slot_entries.push_back(entry);
      }
      continue;
    }

    // Keep track of all tablets in cdc_state and their last_replication time. This is done to help
    // fill any empty split tablets later, as well as determine what metrics can be cleaned up.
    TabletStreamInfo tablet_info = {
        .stream_id = entry.key.stream_id, .tablet_id = entry.key.tablet_id};
    latest_tablet_stream_entries.insert(tablet_info);
    cdc_state_tablets_to_last_replication_time.emplace(tablet_info, entry.last_replication_time);

    auto tablet_peer = context_->LookupTablet(entry.key.tablet_id);
    if (!tablet_peer) {
      continue;
    }

    auto get_stream_metadata = GetStream(entry.key.stream_id);
    if (!get_stream_metadata.ok()) {
      continue;
    }
    StreamMetadata& record = **get_stream_metadata;

    bool is_leader = (tablet_peer->LeaderStatus() == consensus::LeaderStatus::LEADER_AND_READY);

    if (record.GetSourceType() == CDCSDK) {
      if (entry.active_time.has_value() &&
          CheckTabletExpiredOrNotOfInterest(tablet_info, *entry.active_time, &slot_active_times)) {
        expired_entries.insert(tablet_info);
        continue;
      }
      if (record.IsCdcTableInternalStream()) {
        auto tablet_metric_result =
            GetCdcTableStreamTabletMetrics(*tablet_peer.get(), tablet_info.stream_id);
        if (tablet_metric_result) {
          UpdateGetChangesTabletLagMetrics(
              entry, tablet_info, tablet_peer, is_leader, *tablet_metric_result,
              &empty_children_tablets);
        }
        continue;
      }
      auto tablet_metric_result = GetCDCSDKTabletMetrics(
          *tablet_peer.get(), tablet_info.stream_id, CreateMetricsEntityIfNotFound::kTrue,
          record.GetReplicationSlotName());
      if (!tablet_metric_result) {
        continue;
      }
      auto& tablet_metric = tablet_metric_result.get();

      // Update the expiry time of for the tablet_id and stream_id combination.
      if (!entry.active_time) {
        tablet_metric->cdcsdk_expiry_time_ms->set_value(
            FLAGS_cdc_intent_retention_ms);
      } else {
        int64_t expiry_time =
            *entry.active_time + 1000 * (FLAGS_cdc_intent_retention_ms);
        auto now = GetCurrentTimeMicros();
        int64_t remaining_expiry_time_ms = 0;
        if (now < expiry_time) {
          // Convert to milli seconds.
          remaining_expiry_time_ms = (expiry_time - now) / 1000;
        }
        tablet_metric->cdcsdk_expiry_time_ms->set_value(remaining_expiry_time_ms);
      }

      if (!is_leader) {
        tablet_metric->cdcsdk_sent_lag_micros->set_value(0);
        tablet_metric->cdcsdk_flush_lag->set_value(0);
        tablet_metric->cdcsdk_last_sent_physicaltime->set_value(0);
      } else {
        auto last_replicated_micros = GetLastReplicatedTime(tablet_peer);
        auto cdc_state_last_replication_time_micros =
            entry.last_replication_time ? *entry.last_replication_time : 0;
        auto last_sent_micros = tablet_metric->cdcsdk_last_sent_physicaltime->value();
        ComputeLagMetric(
            last_replicated_micros, last_sent_micros, cdc_state_last_replication_time_micros,
            tablet_metric->cdcsdk_sent_lag_micros);

        if (stream_id_to_restart_time_result.ok()) {
          if (stream_id_to_restart_time_result->contains(tablet_info.stream_id)) {
            const int64_t flush_lag_value =
                last_replicated_micros -
                (*stream_id_to_restart_time_result)[tablet_info.stream_id].GetPhysicalValueMicros();
            tablet_metric->cdcsdk_flush_lag->set_value(flush_lag_value > 0 ? flush_lag_value : 0);
          } else {
            // We will set the value of cdcsdk_flush_lag metric to zero for gRPC model.
            tablet_metric->cdcsdk_flush_lag->set_value(0);
          }
        }
      }
    } else {
      // xCluster metrics.
      // Only create the metric if we are the leader.
      auto tablet_metric_result =
          GetXClusterTabletMetrics(*tablet_peer.get(), tablet_info.stream_id);
      if (!tablet_metric_result) {
        // If tablet is not found then continue.
        continue;
      }
      UpdateGetChangesTabletLagMetrics(
          entry, tablet_info, tablet_peer, is_leader, *tablet_metric_result,
          &empty_children_tablets);
    }
  }

  if (!iteration_status.ok()) {
    YB_LOG_EVERY_N_SECS(WARNING, 30) << "Could not update metrics: " << iteration_status;
    return;
  }

  UpdateCdcTableSlotMetrics(cdc_table_slot_entries);

  // Process metrics for the children tablets that do not have last_replication_time.
  ProcessMetricsForEmptyChildrenTablets(
      empty_children_tablets, &cdc_state_tablets_to_last_replication_time);

  // Now, go through tablet-stream entries in last_seen_tablet_stream_entries_ and remove metrics
  // for all streams for a tablet that we're no longer replicating.
  if (last_seen_tablet_stream_entries_) {
    for (const auto& tablet_stream_info : *last_seen_tablet_stream_entries_) {
      if (!latest_tablet_stream_entries.contains(tablet_stream_info) ||
          expired_entries.contains(tablet_stream_info)) {
        // We're no longer replicating this tablet for stream 'tablet_stream_info.stream_id', so
        // remove the associated metrics.
        auto tablet_peer = context_->LookupTablet(tablet_stream_info.tablet_id);
        if (!tablet_peer) {
          continue;
        }
        RemoveXReplTabletMetrics(tablet_stream_info.stream_id, tablet_peer);

        // If the cdc_state row for this tablet-stream pair has been deleted (stream deletion or
        // table drop), we will clear the in-memory caches for this pair. If we don't do this, a
        // subsequent GetChanges RPC would pass (because the check CheckStreamActive() passes as it
        // finds stale cached active_time) and then would re-create the metric objects we just
        // removed.
        //
        // We intentionally skip this for expired entries whose cdc_state rows still exist, because:
        // - Erasing the cache would force every subsequent GetChanges RPC to read the
        // tablet-stream entry from the cdc_state table (via CheckStreamActive() ->
        // GetLastActiveTime()), adding unnecessary RPCs.
        // - Keeping the cache also allows the stream to resume correctly if the expiry window is
        // later widened (by increasing cdc_intent_retention_ms).
        if (!latest_tablet_stream_entries.contains(tablet_stream_info)) {
          VLOG_WITH_FUNC(1) << "Erasing tablet-stream cache entry for stream "
                            << tablet_stream_info.stream_id << " tablet "
                            << tablet_stream_info.tablet_id;
          impl_->EraseTabletAndStreamEntry(tablet_stream_info);
        }
      }
    }
  } else {
    // If last_seen_tablet_stream_entries_ is not set, create a new one.
    last_seen_tablet_stream_entries_ = std::make_shared<std::unordered_set<TabletStreamInfo>>();
  }

  // Update the last_seen_tablet_stream_entries_ with the latest tablet-stream entries.
  *last_seen_tablet_stream_entries_ = std::move(latest_tablet_stream_entries);
}

bool CDCServiceImpl::ShouldUpdateMetrics(MonoTime time_of_last_update_metrics) {
  // Only update metrics if cdc is enabled, which means we have a valid replication stream.
  if (!FLAGS_enable_collect_cdc_metrics) {
    return false;
  }
  if (time_of_last_update_metrics == MonoTime::kUninitialized) {
    return true;
  }

  const auto delta_since_last_update = MonoTime::Now() - time_of_last_update_metrics;
  const auto update_interval_ms = FLAGS_update_metrics_interval_ms;
  // Only log warning message if it has been more than 4 times the metrics update interval.
  // By default, this is 15s * 4 = 1 minute.
  if (delta_since_last_update >= update_interval_ms * 4ms) {
    YB_LOG_EVERY_N_SECS(WARNING, 300)
        << "UpdateCDCMetrics was delayed by " << delta_since_last_update;
  }
  return delta_since_last_update >= MonoDelta::FromMilliseconds(update_interval_ms);
}

bool CDCServiceImpl::CDCEnabled() { return cdc_enabled_.load(std::memory_order_acquire); }

void CDCServiceImpl::SetCDCServiceEnabled() { cdc_enabled_.store(true, std::memory_order_release); }

void CDCServiceImpl::SetPausedXClusterProducerStreams(
    const ::google::protobuf::Map<std::string, bool>& paused_producer_stream_ids,
    uint32_t xcluster_config_version) {
  std::lock_guard l(mutex_);
  if (xcluster_config_version_ < xcluster_config_version) {
    paused_xcluster_producer_streams_.clear();
    for (const auto& stream_id : paused_producer_stream_ids) {
      paused_xcluster_producer_streams_.insert(stream_id.first);
    }
    xcluster_config_version_ = xcluster_config_version;
    const auto list_str = JoinStrings(paused_xcluster_producer_streams_, ",");
    LOG(INFO) << "Updating xCluster paused producer streams: " << list_str
              << " Config version: " << xcluster_config_version_;
  }
}

uint32_t CDCServiceImpl::GetXClusterConfigVersion() const {
  SharedLock<rw_spinlock> l(mutex_);
  return xcluster_config_version_;
}

MicrosTime CDCServiceImpl::GetLastReplicatedTime(
    const std::shared_ptr<tablet::TabletPeer>& tablet_peer) {
  tablet::RemoveIntentsData data;
  auto status = tablet_peer->GetLastReplicatedData(&data);
  return status.ok() ? data.log_ht.GetPhysicalValueMicros() : 0;
}

void SetMinCDCSDKCheckpoint(const OpId& checkpoint, OpId* cdc_sdk_op_id) {
  if (*cdc_sdk_op_id != OpId::Invalid()) {
    *cdc_sdk_op_id = min(*cdc_sdk_op_id, checkpoint);
  } else {
    *cdc_sdk_op_id = checkpoint;
  }
}

void SetMinCDCSDKSafeTime(const HybridTime& cdc_sdk_safe_time, HybridTime* cdc_sdk_min_safe_time) {
  (*cdc_sdk_min_safe_time).MakeAtMost(cdc_sdk_safe_time);
}

void PopulateTabletMinCheckpointAndLatestActiveTime(
    const string& tablet_id, const OpId& checkpoint, CDCRequestSource cdc_source_type,
    const int64_t& last_active_time, TabletIdCDCCheckpointMap& tablet_min_checkpoint_index,
    const HybridTime cdc_sdk_safe_time = HybridTime::kInvalid) {
  if (cdc_source_type == XCLUSTER) {
    return;
  }

  auto& tablet_info = tablet_min_checkpoint_index[tablet_id];

  tablet_info.cdc_op_id = min(tablet_info.cdc_op_id, checkpoint);
  // Case:1  2 different CDCSDK stream(stream-1 and stream-2) on same tablet_id.
  //        for stream-1 there is get changes call and stream-2 there is not get change
  //        call(i.e initial checkpoint is -1.-1).
  //
  // Case:2 for the same tablet_id we read CDC stream-1 and we set cdc_sdk_op_id = Invalid(-1.-1)
  //       then we read CDCSDK stream-2 which have valid checkpoint detail in cdc_state table,
  //       update cdc_sdk_op_id to checkpoint.
  //
  if (cdc_source_type == CDCSDK) {
    SetMinCDCSDKCheckpoint(checkpoint, &tablet_info.cdc_sdk_op_id);
    SetMinCDCSDKSafeTime(cdc_sdk_safe_time, &tablet_info.cdc_sdk_safe_time);
    tablet_info.cdc_sdk_latest_active_time =
        max(tablet_info.cdc_sdk_latest_active_time, last_active_time);
  }
}

void CDCServiceImpl::ProcessEntryForXCluster(
    const CDCStateTableEntry& entry,
    std::unordered_map<TabletId, OpId>& xcluster_tablet_min_opid_map) {
  const auto& checkpoint = *entry.checkpoint;

  if (checkpoint == OpId::Invalid()) {
    return;
  }

  auto [it, inserted] =
      xcluster_tablet_min_opid_map.insert({entry.key.tablet_id, checkpoint});
  if (!inserted) {
    it->second = std::min(it->second, checkpoint);
  }
}

void CDCServiceImpl::ProcessEntryForCdcsdk(
    const CDCStateTableEntry& entry, const StreamMetadata& stream_metadata,
    const std::shared_ptr<tablet::TabletPeer>& tablet_peer,
    TabletIdCDCCheckpointMap& tablet_min_checkpoint_map, StreamIdSet* slot_entries_to_be_deleted,
    const std::unordered_map<NamespaceId, uint64_t>& namespace_to_min_record_id_commit_time,
    TableIdToStreamIdMap* expired_tables_map, const StreamIdActiveTimeMap* slot_active_times) {
  DCHECK(stream_metadata.GetSourceType() == CDCSDK);
  const auto& stream_id = entry.key.stream_id;
  const auto& tablet_id = entry.key.tablet_id;
  const auto& checkpoint = *entry.checkpoint;

  bool is_before_image_active = false;
  bool before_image_not_found = false;
  auto is_before_image_active_result =
      CheckBeforeImageActive(tablet_id, stream_metadata, tablet_peer);
  if (!is_before_image_active_result.ok()) {
    LOG(WARNING) << "Unable to obtain before image / replica identity information for tablet: "
                 << tablet_id << " in stream " << stream_id.ToString() << ": "
                 << is_before_image_active_result.status();
    before_image_not_found = true;
  } else {
    is_before_image_active = *is_before_image_active_result;
  }

  HybridTime cdc_sdk_safe_time = HybridTime::kInvalid;

  // Do not move the history barriers if the requirement of before image could not be discerned.
  if (before_image_not_found) {
    cdc_sdk_safe_time = HybridTime::kInitial;
  }

  // We will only populate the "cdc_sdk_safe_time" when before image is active or when we are in
  // taking the snapshot of any table.
  // TODO(#26427): We will also set the cdc_sdk_safe_time for sys catalog tablet but this will not
  // govern its history barriers. Instead the flag
  // timestamp_syscatalog_history_retention_interval_sec will be used until all the streams have
  // been upgraded to use sys catalog for implicitly reflecting the changes made to the
  // publication's tables list.
  auto namespace_id = stream_metadata.GetNamespaceId();
  if ((is_before_image_active || entry.snapshot_key.has_value() ||
       tablet_peer->tablet_metadata()->IsSysCatalog())) {
    // For replication slot consumption we can set the cdc_sdk_safe_time to the minimum
    // acknowledged commit time among all the slots on the namespace.
    //
    // Not for the internal stream of a CDC table: no slot is consumed through it, and that time
    // is only for the sys catalog tablet, whose poller retains what the slots still read of it. The
    // tablet's own row is used, as for a gRPC stream: a CDC table poller that starts on the tablet
    // reads from it. A slot that a walsender still reads from the WAL, such
    // as the one of LISTEN/NOTIFY in yb_system, goes by the slots as before.
    if (stream_metadata.IsLogicalReplicationStream() &&
        FLAGS_ysql_yb_enable_replication_slot_consumption &&
        !stream_metadata.IsCdcTableInternalStream()) {
      if (slot_entries_to_be_deleted && !slot_entries_to_be_deleted->contains(stream_id)) {
        // This is possible when Update Peers and Metrics thread comes into action before the slot
        // entry is added to the cdc_state table.
        auto it = namespace_to_min_record_id_commit_time.find(namespace_id);
        if (it == namespace_to_min_record_id_commit_time.end()) {
          LOG(WARNING) << "Did not find any value for record_id_commit_time for the namespace: "
                       << namespace_id;
          return;
        }
        cdc_sdk_safe_time = HybridTime(it->second);
      }
    } else if (entry.cdc_sdk_safe_time) {
      cdc_sdk_safe_time = HybridTime(*entry.cdc_sdk_safe_time);
    }
  }

  int64_t last_active_time_cdc_state_table = std::numeric_limits<int64_t>::min();

  if (entry.active_time) {
    last_active_time_cdc_state_table = *entry.active_time;
  }

  std::string last_replicated_time_str = "";
  if (entry.last_replication_time) {
    last_replicated_time_str = Timestamp(*entry.last_replication_time).ToFormattedString();
  }

  VLOG(1) << "stream_id: " << stream_id << ", tablet_id: " << tablet_id
          << ", checkpoint: " << checkpoint
          << ", last replicated time: " << last_replicated_time_str
          << ", last active time: " << last_active_time_cdc_state_table
          << ", cdc_sdk_safe_time: " << cdc_sdk_safe_time;

  // If a tablet_id, stream_id pair is in "uninitialized state", we don't need to send the
  // checkpoint to the tablet peers.
  if (IsUninitializedCDCSDKEntry(entry)) {
    return;
  }

  // Check that requested tablet_id is part of the CDC stream.
  TabletStreamInfo producer_tablet = {.stream_id = stream_id, .tablet_id = tablet_id};

  // Check stream associated with the tablet is active or not.
  // Don't consider those inactive stream for the min_checkpoint calculation.
  int64_t latest_active_time = 0;
  // Support backward compatibility, where active_time as not part of cdc_state table.
  if (last_active_time_cdc_state_table == std::numeric_limits<int64_t>::min()) {
    LOG(WARNING) << "In previous server version, active time was not part of cdc_state table,"
                    "as a part of upgrade, updating the active time forcefully for the tablet_id: "
                 << tablet_id;
    last_active_time_cdc_state_table = GetCurrentTimeMicros();
  }
  auto status = CheckTabletNotOfInterest(
      producer_tablet, last_active_time_cdc_state_table, /*deletion_check=*/true);
  if (!status.ok()) {
    // If checkpoint is max, it indicates that cleanup is already in progress. No need to add
    // such entries to the expired_tables_map.
    if (expired_tables_map && checkpoint != OpId::Max()) {
      AddTableToExpiredTablesMap(tablet_peer, stream_id, expired_tables_map);
    }

    if (!tablet_min_checkpoint_map.contains(tablet_id)) {
      VLOG(2) << "Stream: " << stream_id << ", is not of interest for tablet: " << tablet_id
              << ", hence we are adding default entries to tablet_min_checkpoint_map";
      auto& tablet_info = tablet_min_checkpoint_map[tablet_id];
      tablet_info.cdc_sdk_op_id = OpId::Max();
      tablet_info.cdc_sdk_safe_time = HybridTime::kInvalid;
    }
    return;
  }
  status = CheckStreamActive(producer_tablet, last_active_time_cdc_state_table, slot_active_times);
  if (!status.ok()) {
    // If checkpoint is max, it indicates that cleanup is already in progress. No need to add
    // such entries to the expired_tables_map.
    if (expired_tables_map && checkpoint != OpId::Max()) {
      AddTableToExpiredTablesMap(tablet_peer, stream_id, expired_tables_map);
    }

    // It is possible that all streams associated with a tablet have expired, in which case we
    // have to create a default entry in 'tablet_min_checkpoint_map' corresponding to the
    // tablet. This way the fact that all the streams have expired will be communicated to the
    // tablet_peer as well, through the method: "UpdateTabletPeersWithMinReplicatedIndex". If
    // 'tablet_min_checkpoint_map' already had an entry corresponding to the tablet, then
    // either we already saw an inactive stream assocaited with the tablet and created the
    // default entry or we saw an active stream and the map has a legitimate entry, in both
    // cases repopulating the map is not needed.
    if (tablet_min_checkpoint_map.find(tablet_id) == tablet_min_checkpoint_map.end()) {
      VLOG(2) << "Stream: " << stream_id << ", is expired for tablet: " << tablet_id
              << ", hence we are adding default entries to tablet_min_checkpoint_map";
      auto& tablet_info = tablet_min_checkpoint_map[tablet_id];
      tablet_info.cdc_sdk_op_id = OpId::Max();
      tablet_info.cdc_sdk_safe_time = HybridTime::kInvalid;
    }
    return;
  }
  latest_active_time = last_active_time_cdc_state_table;
  // The tablet keeps its intents based on this time. A bound slot keeps the tablet based on the
  // slot's active time, so the tablet must keep its intents based on that time too.
  if (slot_active_times) {
    auto slot_active_time = GetActiveTimeOfBoundSlot(stream_id, slot_active_times);
    if (slot_active_time.ok() && *slot_active_time) {
      latest_active_time = std::max(latest_active_time, static_cast<int64_t>(**slot_active_time));
    }
  }

  // Ignoring those non-bootstrapped CDCSDK stream
  if (checkpoint != OpId::Invalid()) {
    PopulateTabletMinCheckpointAndLatestActiveTime(
        tablet_id, checkpoint, stream_metadata.GetSourceType(), latest_active_time,
        tablet_min_checkpoint_map, cdc_sdk_safe_time);
  }
}

Status CDCServiceImpl::SetInitialCheckPoint(
    const OpId& checkpoint, const string& tablet_id,
    const std::shared_ptr<tablet::TabletPeer>& tablet_peer, HybridTime cdc_sdk_safe_time) {
  VLOG(1) << "Setting the checkpoint is " << checkpoint.ToString()
          << " and the latest entry OpID is " << tablet_peer->log()->GetLatestEntryOpId()
          << " for tablet_id: " << tablet_id;
  auto result = PopulateCDCSDKTabletCheckPointInfo(tablet_id);
  TabletCDCCheckpointInfo tablet_op_id;
  if (result.ok()) {
    tablet_op_id = *result;
  } else if (!result.status().IsNotFound()) {
    return result.status().CloneAndAddErrorCode(CDCError(CDCErrorPB::INTERNAL_ERROR));
  }
  SetMinCDCSDKSafeTime(cdc_sdk_safe_time, &tablet_op_id.cdc_sdk_safe_time);
  SetMinCDCSDKCheckpoint(checkpoint, &tablet_op_id.cdc_sdk_op_id);
  tablet_op_id.cdc_sdk_op_id_expiration =
      MonoDelta::FromMilliseconds(FLAGS_cdc_intent_retention_ms);

  // Update the minimum checkpoint op_id for LEADER for intent cleanup for CDCSDK Stream type.
  RETURN_NOT_OK_SET_CODE(
      tablet_peer->SetAllInitialCDCSDKRetentionBarriers(
          tablet_op_id.cdc_sdk_op_id, tablet_op_id.cdc_sdk_safe_time,
          true /* require_history_cutoff */),
      CDCError(CDCErrorPB::INTERNAL_ERROR));

  //  Even if the flag is enable_update_local_peer_min_index is set, for the first time
  //  we need to set it to follower too.
  return UpdatePeersCdcMinReplicatedIndex(
      tablet_id, tablet_op_id, /*ignore_failures=*/false, /*initial_retention_barrier=*/true);
}

void CDCServiceImpl::RemoveTabletEntriesToBeDeletedByAllStreams(
    TabletIdCDCCheckpointMap* tablet_checkpoint_map) {
  for (auto iter = tablet_checkpoint_map->begin(); iter != tablet_checkpoint_map->end();) {
    if (iter->second.cdc_sdk_op_id == OpId::Max()) {
      iter = tablet_checkpoint_map->erase(iter);
    } else {
      ++iter;
    }
  }
}

Result<bool> CDCServiceImpl::CheckBeforeImageActive(
    const TabletId& tablet_id, const StreamMetadata& stream_metadata,
    const tablet::TabletPeerPtr& tablet_peer) {
  // No replica identity map. The master tells the tablet when the history of one of its tables
  // has to be kept, and when it no longer has to be: before a replica identity that takes before
  // images can commit, and after the changes from before one that takes none have been read. A
  // map that this tserver has cached would be neither.
  if (stream_metadata.IsCdcTableInternalStream()) {
    return !tablet_peer->tablet_metadata()->IsSysCatalog() &&
           tablet_peer->tablet_metadata()->IsCdcHistoryRetentionRequired();
  }

  bool is_before_image_active = false;
  // record_type is set only for gRPC streams without a replica_identity_map (legacy/backfilled/
  // yb-admin). Logical and PG-syntax gRPC streams use replica_identity_map instead.
  auto stream_record_type = stream_metadata.GetRecordType();
  if (FLAGS_ysql_yb_enable_replica_identity && !stream_record_type.has_value()) {
    auto replica_identity_map = stream_metadata.GetReplicaIdentities();
    bool is_colocated_tablet = tablet_peer->tablet_metadata()->colocated();
    bool is_sys_catalog_tablet = tablet_peer->tablet_metadata()->IsSysCatalog();

    // - If the tablet is colocated, we check the replica identities of this tablet's tables which
    // are present in the stream metadata's replica identity map.
    // - If the tablet is sys catalog, we check the replica identities of only tables
    // 'pg_publication_rel', 'pg_class', 'pg_replication_origin', 'pg_publication' and, when
    // ysql_yb_enable_replication_slot_transactional_ddl is enabled, 'pg_attribute', 'pg_namespace'
    // and 'pg_publication_rel_prpubid_index' residing in it. If before image is active for any
    // such tables then we should return true.
    if (is_colocated_tablet || is_sys_catalog_tablet) {
      auto table_ids = tablet_peer->tablet_metadata()->GetAllColocatedTables();
      bool replica_identity_found_for_any_table = false;
      for (auto table_id : table_ids) {
        auto table_name = tablet_peer->tablet_metadata()->table_name(table_id);
        if (is_colocated_tablet &&
            (boost::ends_with(table_name, kTablegroupParentTableNameSuffix) ||
             boost::ends_with(table_name, kColocationParentTableNameSuffix))) {
          continue;
        }

        if (is_sys_catalog_tablet &&
            !VERIFY_RESULT(IsStreamableCatalogTable(table_id, stream_metadata.GetNamespaceId()))) {
          continue;
        }

        if (replica_identity_map.find(table_id) != replica_identity_map.end()) {
          replica_identity_found_for_any_table = true;
          auto table_replica_identity = replica_identity_map.at(table_id);
          if (table_replica_identity != PgReplicaIdentity::CHANGE &&
              table_replica_identity != PgReplicaIdentity::NOTHING) {
            is_before_image_active = true;
            break;
          }
        }
      }
      // There is no table present in the replica identity map of 'stream_metadata' for the tablet.
      // Given that the cdc_state table contains the entry for this tablet-stream pair, this should
      // never happen.
      if (!replica_identity_found_for_any_table) {
        return STATUS_FORMAT(
            NotFound, "Replica identity not found for any table of tablet $0 in stream $1",
            tablet_id, stream_metadata.GetStreamId().ToString());
      }
    } else {
      auto table_id = tablet_peer->tablet_metadata()->table_id();
      if (replica_identity_map.find(table_id) != replica_identity_map.end()) {
        auto table_replica_identity = replica_identity_map.at(table_id);
        if (table_replica_identity != PgReplicaIdentity::CHANGE &&
            table_replica_identity != PgReplicaIdentity::NOTHING) {
          is_before_image_active = true;
        }
      } else {
        return STATUS_FORMAT(
            NotFound, "Replica identity not found for table $0 in stream $1", table_id,
            stream_metadata.GetStreamId().ToString());
      }
    }

  } else {
    RSTATUS_DCHECK(
        stream_record_type.has_value(), InternalError,
        "record_type must be set for a stream that does not use replica identities");
    is_before_image_active = *stream_record_type != CDCRecordType::CHANGE &&
                             *stream_record_type != CDCRecordType::PG_NOTHING;
  }

  return is_before_image_active;
}

StreamIdActiveTimeMap BoundSlotActiveTimes::Max() const {
  auto result = existing_active_time;
  for (const auto& [stream_id, active_time] : latest_active_time) {
    auto& max_active_time = result[stream_id];
    max_active_time = std::max(max_active_time, active_time);
  }
  return result;
}

namespace {

// If this tablet row's active time is later than the latest one seen so far for its stream, it
// becomes the new latest. Some rows are skipped, because their active time doesn't mean that the
// tablet was read:
// - placeholder rows, written before the tablet's retention barriers are set
// - rows being deleted
// - per-table rows of colocated tables, which only hold the table's snapshot state
void CalculateSlotRowLatestActiveTime(
    const CDCStateTableEntry& entry, StreamIdActiveTimeMap* latest_active_times) {
  if (!entry.key.colocated_table_id.empty() || !entry.active_time || *entry.active_time == 0 ||
      !entry.checkpoint || *entry.checkpoint == OpId::Invalid() ||
      *entry.checkpoint == OpId::Max()) {
    return;
  }
  auto& latest = (*latest_active_times)[entry.key.stream_id];
  latest = std::max(latest, *entry.active_time);
}

}  // namespace

Result<std::unordered_map<NamespaceId, uint64_t>>
CDCServiceImpl::GetNamespaceMinRecordIdCommitTimeMap(
    const CDCStateTableRange& table_range, Status* iteration_status,
    StreamIdSet* slot_entries_to_be_deleted, BoundSlotActiveTimes* bound_slot_active_times) {
  std::unordered_map<NamespaceId, uint64_t> namespace_to_min_record_id_commit_time;
  // Used at the end of the scan to fill bound_slot_active_times->latest_active_time.
  StreamIdActiveTimeMap latest_active_times;
  std::unordered_set<xrepl::StreamId> bound_slot_stream_ids;

  // Iterate over all the slot entries and find the minimum record_id_commit_time for each
  // namespace.
  for (auto entry_result : table_range) {
    if (!entry_result) {
      LOG(WARNING) << "Failed to get min record_id_commit_time per namespace. "
                   << entry_result.status();
      return entry_result.status();
    }
    const auto& entry = *entry_result;

    if (entry.key.tablet_id != kCDCSDKSlotEntryTabletId) {
      if (bound_slot_active_times) {
        CalculateSlotRowLatestActiveTime(entry, &latest_active_times);
      }
      continue;
    }

    const auto& stream_id = entry.key.stream_id;

    RSTATUS_DCHECK(
        entry.record_id_commit_time.has_value(), InternalError,
        Format("The slot entry for the stream $0 did not have a value for record_id_commit_time"),
        stream_id);

    if (slot_entries_to_be_deleted && entry.checkpoint == OpId::Max()) {
      LOG(INFO) << "Stream : " << stream_id << " is being deleted";
      slot_entries_to_be_deleted->insert(stream_id);
      continue;
    }

    auto stream_metadata = VERIFY_RESULT(GetStream(stream_id));
    auto namespace_id = (*stream_metadata).GetNamespaceId();

    if (bound_slot_active_times && stream_metadata->ExpiresByLatestReadOfSlot()) {
      bound_slot_stream_ids.insert(stream_id);
      if (entry.active_time) {
        bound_slot_active_times->existing_active_time[stream_id] = *entry.active_time;
      }
    }

    auto record_id_commit_time = *entry.record_id_commit_time;
    auto [it, inserted] = namespace_to_min_record_id_commit_time.try_emplace(
        namespace_id, record_id_commit_time);
    if (!inserted) {
      it->second = std::min(it->second, record_id_commit_time);
    }
  }

  RETURN_NOT_OK(*iteration_status);

  if (bound_slot_active_times) {
    for (const auto& [stream_id, active_time] : latest_active_times) {
      if (bound_slot_stream_ids.contains(stream_id)) {
        bound_slot_active_times->latest_active_time[stream_id] = active_time;
      }
    }
  }
  return namespace_to_min_record_id_commit_time;
}

Result<TabletCDCCheckpointInfo> CDCServiceImpl::PopulateCDCSDKTabletCheckPointInfo(
    const TabletId& input_tablet_id) {
  TabletIdCDCCheckpointMap tablet_min_checkpoint_map;

  Status iteration_status;
  auto table_range = VERIFY_RESULT(cdc_state_table_->GetTableRange(
      CDCStateTableEntrySelector().IncludeCheckpoint().IncludeLastReplicationTime().IncludeData(),
      &iteration_status));

  for (auto entry_result : table_range) {
    if (!entry_result) {
      LOG(WARNING) << "Populate tablet checkpoint failed for row. " << entry_result.status();
      continue;
    }

    const auto& entry = *entry_result;

    // We ignore rows added for colocated tables.
    if (!entry.key.colocated_table_id.empty()) {
      continue;
    }

    const auto& stream_id = entry.key.stream_id;
    const auto& tablet_id = entry.key.tablet_id;

    if (input_tablet_id != tablet_id) {
      continue;
    }

    auto tablet_peer = context_->LookupTablet(tablet_id);
    if (!tablet_peer) {
      LOG(WARNING) << "Could not find tablet peer for tablet_id: " << tablet_id
                   << ". Will not update its peers in this round";
      break;
    }

    auto get_stream_metadata = GetStream(stream_id, RefreshStreamMapOption::kIfInitiatedState);
    if (!get_stream_metadata.ok()) {
      LOG(WARNING) << "Read invalid stream id: " << stream_id << " for tablet " << tablet_id << ": "
                   << get_stream_metadata.status();
      break;
    }

    StreamMetadata& stream_metadata = **get_stream_metadata;

    // This function is exclusively for CDCSDK, hence XCLUSTER is not considered.
    if (stream_metadata.GetSourceType() == XCLUSTER) {
      break;
    }

    ProcessEntryForCdcsdk(entry, stream_metadata, tablet_peer, tablet_min_checkpoint_map);
  }

  RETURN_NOT_OK(iteration_status);

  auto it = FindOrNull(tablet_min_checkpoint_map, input_tablet_id);
  SCHECK(it != nullptr, NotFound,
      Format("Failed to populate CDCSDK checkpoint info for tablet: $0", input_tablet_id));

  return *it;
}

std::optional<int64_t> CDCServiceImpl::TryGetXClusterMinRequiredIndex(
    const TabletId& tablet_id) {
  if (!CDCEnabled()) {
    return std::numeric_limits<int64_t>::max();
  }

  auto max_staleness_secs = FLAGS_xcluster_checkpoint_max_staleness_secs;
  if (max_staleness_secs == 0) {
    // Feature is disabled.
    return std::numeric_limits<int64_t>::max();
  }

  SharedLock l(xcluster_replication_maps_mutex_);

  auto seconds_since_last_refresh =
      MonoTime::Now().GetDeltaSince(xcluster_map_last_refresh_time_).ToSeconds();
  if (seconds_since_last_refresh > max_staleness_secs) {
    return std::nullopt;
  }

  auto* min_replicated_opid = FindOrNull(xcluster_tablet_min_opid_map_, tablet_id);
  if (min_replicated_opid == nullptr) {
    // Tablet is not under XCluster replication.
    return std::numeric_limits<int64_t>::max();
  }

  VLOG(2) << min_replicated_opid->index
          << " is the xcluster min required index for tablet " << tablet_id;

  return min_replicated_opid->index;
}

int64_t CDCServiceImpl::GetXClusterMinRequiredIndex(const TabletId& tablet_id) {
  auto min_index = TryGetXClusterMinRequiredIndex(tablet_id);
  if (!min_index) {
    YB_LOG_EVERY_N_SECS(WARNING, 60)
        << "XCluster min opid map hasn't been refreshed for a while, "
        << "retain all WAL segments until the map is refreshed";
    return 0;
  }
  return *min_index;
}

void CDCServiceImpl::AddTableToExpiredTablesMap(
    const tablet::TabletPeerPtr& tablet_peer, const xrepl::StreamId& stream_id,
    TableIdToStreamIdMap* expired_tables_map) {
  auto table_ids = tablet_peer->tablet_metadata()->colocated()
                       ? tablet_peer->tablet_metadata()->GetAllColocatedTables()
                       : std::vector<TableId>{tablet_peer->tablet_metadata()->table_id()};

  for (const auto& table_id : table_ids) {
    auto it = expired_tables_map->find(table_id);
    if (it != expired_tables_map->end()) {
      // The cleanup request to master should be sent exactly once per {table, stream} pair. To
      // ensure this, the node hosting the leader of the tablet with lexicographically smallest
      // tablet_id will send the request.
      if ((tablet_peer->tablet_id() <= it->second.first)) {
        it->second.first = tablet_peer->tablet_id();
        it->second.second.insert(stream_id);
      }
    } else {
      expired_tables_map->emplace(
          table_id,
          std::make_pair(tablet_peer->tablet_id(), std::unordered_set<xrepl::StreamId>{stream_id}));
    }
  }
}

Status CDCServiceImpl::PopulateTabletCheckPointInfo(
    TabletIdCDCCheckpointMap& cdcsdk_min_checkpoint_map,
    std::unordered_map<TabletId, OpId>& xcluster_tablet_min_opid_map,
    TabletIdStreamIdSet& tablet_stream_to_be_deleted, StreamIdSet& slot_entries_to_be_deleted,
    TableIdToStreamIdMap& expired_tables_map, BoundSlotActiveTimes& bound_slot_active_times) {
  std::unordered_set<xrepl::StreamId> refreshed_metadata_set;

  int count = 0;
  Status iteration_status;
  auto table_range = VERIFY_RESULT(cdc_state_table_->GetTableRange(
      CDCStateTableEntrySelector().IncludeCheckpoint().IncludeLastReplicationTime().IncludeData(),
      &iteration_status));

  // Get the minimum record_id_commit_time for each namespace by looking at all the slot entries.
  Result<std::unordered_map<NamespaceId, uint64_t>> namespace_to_min_record_id_commit_time =
      std::unordered_map<NamespaceId, uint64_t>();
  StreamIdSet streams_with_tablet_entries_to_be_deleted;
  if (FLAGS_ysql_yb_enable_replication_slot_consumption) {
    namespace_to_min_record_id_commit_time = GetNamespaceMinRecordIdCommitTimeMap(
        table_range, &iteration_status, &slot_entries_to_be_deleted, &bound_slot_active_times);
    LOG_IF(WARNING, !namespace_to_min_record_id_commit_time.ok())
        << "Failed to get namespace_to_min_record_id_commit_time: "
        << namespace_to_min_record_id_commit_time.status();
  }
  const auto slot_active_times = bound_slot_active_times.Max();

  for (auto entry_result : table_range) {
    if (!entry_result) {
      LOG(WARNING) << "Populate tablet checkpoint failed for row. " << entry_result.status();
      continue;
    }

    const auto& entry = *entry_result;

    // We ignore rows added for colocated tables.
    if (!entry.key.colocated_table_id.empty()) {
      continue;
    }

    const auto& stream_id = entry.key.stream_id;
    const auto& tablet_id = entry.key.tablet_id;
    count++;

    // kCDCSDKSlotEntryTabletId represent cdc_state entry for a replication slot. The required
    // information from slot entry has been extracted and stored into
    // 'namespace_to_min_record_id_commit_time' map.
    if (tablet_id == kCDCSDKSlotEntryTabletId) {
      continue;
    }

    RefreshStreamMapOption refresh_option = RefreshStreamMapOption::kNone;
    if (refreshed_metadata_set.find(stream_id) == refreshed_metadata_set.end()) {
      refresh_option = RefreshStreamMapOption::kIfInitiatedState;
    }
    auto get_stream_metadata = GetStream(stream_id, refresh_option);
    if (!get_stream_metadata.ok()) {
      LOG(WARNING) << "Read invalid stream id: " << stream_id << " for tablet " << tablet_id << ": "
                   << get_stream_metadata.status();
      // The stream_id present in the cdc_state table was not found in the master cache, it means
      // that the stream is deleted. To update the corresponding tablet PEERs, give an entry in
      // cdcsdk_min_checkpoint_map which will update  cdc_sdk_min_checkpoint_op_id to
      // OpId::Max()(i.e no need to retain the intents.). And also mark the row to be deleted.
      if (!cdcsdk_min_checkpoint_map.contains(tablet_id)) {
        VLOG(2) << "We could not get the metadata for the stream: " << stream_id;
        auto& tablet_info = cdcsdk_min_checkpoint_map[tablet_id];
        tablet_info.cdc_op_id = OpId::Max();
        tablet_info.cdc_sdk_op_id = OpId::Max();
        tablet_info.cdc_sdk_safe_time = HybridTime::kInvalid;
      }
      if (get_stream_metadata.status().IsNotFound()) {
        VLOG(2) << "We will remove the entry for the stream: " << stream_id
                << ", from cdc_state table.";
        tablet_stream_to_be_deleted.insert({tablet_id, stream_id});
        streams_with_tablet_entries_to_be_deleted.insert(stream_id);
        RemoveStreamFromCache(stream_id);
      }
      continue;
    }
    StreamMetadata& stream_metadata = **get_stream_metadata;
    // Refresh metadata from master for a stream in INITIATED state only once per round
    if (stream_metadata.GetState() == master::SysCDCStreamEntryPB_State_INITIATED) {
      refreshed_metadata_set.insert(stream_id);
    }

    // Add the {tablet_id, stream_id} pair to the set if its checkpoint is OpId::Max().
    if (*entry.checkpoint == OpId::Max()) {
      VLOG(2) << "We will remove the entry for the stream: " << stream_id
              << ", tablet_id: " << tablet_id
              << ", from cdc_state table since it has OpId::Max().";
      tablet_stream_to_be_deleted.insert({tablet_id, stream_id});
      streams_with_tablet_entries_to_be_deleted.insert(stream_id);
    }

    switch (stream_metadata.GetSourceType()) {
      case CDCRequestSource::CDCSDK: {
        if (!namespace_to_min_record_id_commit_time.ok()) {
          continue;
        }
        auto tablet_peer = context_->LookupTablet(tablet_id);
        if (!tablet_peer) {
          VLOG(2) << "Could not find tablet peer for tablet_id: " << tablet_id
                  << ". Will not update its peers in this round";
          continue;
        }

        ProcessEntryForCdcsdk(
            entry, stream_metadata, tablet_peer, cdcsdk_min_checkpoint_map,
            &slot_entries_to_be_deleted, *namespace_to_min_record_id_commit_time,
            &expired_tables_map, &slot_active_times);
        continue;
      }
      case CDCRequestSource::XCLUSTER:
        ProcessEntryForXCluster(entry, xcluster_tablet_min_opid_map);
        continue;
    }
    FATAL_INVALID_ENUM_VALUE(CDCRequestSource, stream_metadata.GetSourceType());
  }

  RETURN_NOT_OK(iteration_status);

  // Delete the slot entry in the state table in the next pass of Update Peers and Metrics, if
  // entries with valid tablet_id are being deleted in this pass. This will ensure that the slot
  // entry is the last entry to be deleted from the state table for a particular stream.
  for (const auto& stream : streams_with_tablet_entries_to_be_deleted) {
    if (slot_entries_to_be_deleted.contains(stream)) {
      slot_entries_to_be_deleted.erase(stream);
    }
  }

  YB_LOG_EVERY_N_SECS(INFO, 300) << "Read " << count << " records from "
                                 << kCdcStateTableName;
  return Status::OK();
}

void CDCServiceImpl::UpdateTabletPeersWithMinReplicatedIndex(
    TabletIdCDCCheckpointMap* tablet_min_checkpoint_map) {
  auto enable_update_local_peer_min_index = context_->ShouldLocalPeerUpdateOwnBarriers();

  for (auto& [tablet_id, tablet_info] : *tablet_min_checkpoint_map) {
    auto s =
        UpdateTabletPeerWithCheckpoint(tablet_id, &tablet_info, enable_update_local_peer_min_index);
  }
}

Status CDCServiceImpl::ReleaseSysCatalogRetentionBarriers() {
  TabletCDCCheckpointInfo checkpoint_info;
  checkpoint_info.cdc_sdk_op_id = OpId::Max();
  return UpdateTabletPeerWithCheckpoint(
      master::kSysCatalogTabletId, &checkpoint_info, false /* enable_update_local_peer_min_index */,
      false /* ignore_rpc_failures */);
}

Status CDCServiceImpl::UpdateTabletPeerWithCheckpoint(
    const TabletId& tablet_id, TabletCDCCheckpointInfo* tablet_info,
    bool enable_update_local_peer_min_index, bool ignore_rpc_failures,
    tablet::CDCRetentionBarrierMoveSelector barrier_move_selector) {
  auto tablet_peer_result = context_->GetTablet(tablet_id);
  if (!tablet_peer_result.ok()) {
    VLOG(2) << "Did not find tablet peer for tablet " << tablet_id << " : "
            << tablet_peer_result.status();
    return STATUS_FORMAT(NotFound, "Tablet peer not found");
  }

  auto tablet_peer = std::move(*tablet_peer_result);
  if (!enable_update_local_peer_min_index && !tablet_peer->IsLeaderAndReady()) {
    VLOG(2) << "Tablet peer " << tablet_peer->permanent_uuid() << " is not the leader for tablet "
            << tablet_id;
    return STATUS_FORMAT(InternalError, "Current TServer does not host leader");
  }

  auto min_index = tablet_info->cdc_op_id.index;
  auto current_term = tablet_info->cdc_op_id.term;

  // At this point, this tserver, either hosts the leader tablet peer for tablet_id OR
  // has a follower local peer for which it is allowed to update the retention barriers.
  // Thus, in any case, we can update the retention barriers on the local peer.

  // We would need to set the initial retention barriers for sys_catalog tablet if this is
  // CDCMasterBgTask's 1st run and sys_catalog tablet's cdc_sdk_safe_time is HybridTime::kInvalid.
  // This is because in old versions, the sys_catalog tablet's cdc_sdk_safe_time was never set and
  // so its value was HybridTime::kInvalid. Moving the history barrier to a valid value via
  // MoveForwardAllCDCRetentionBarriers() is not possible because this API only moves the barrier
  // forward and the sys_catalog's current history barrier value ('HybridTime::kInvalid') is anyway
  // ahead of any valid HybridTime value.
  bool set_initial_retention_barriers =
      tablet_id == master::kSysCatalogTabletId &&
      tablet_peer->tablet_metadata()->cdc_sdk_safe_time() == HybridTime::kInvalid &&
      !HasCDCMasterBgTaskRunOnce();

  auto result = tablet_peer->GetCDCSDKIntentRetainTime(tablet_info->cdc_sdk_latest_active_time);
  WARN_NOT_OK(
      result, "Unable to get the intent retain time for tablet peer " +
                  tablet_peer->permanent_uuid() + ", and tablet " + tablet_peer->tablet_id());
  RETURN_NOT_OK(result);
  tablet_info->cdc_sdk_op_id_expiration = *result;

  VLOG_WITH_FUNC(1)
      << (set_initial_retention_barriers ? "Trying to set initial retention barriers"
                                         : "Trying to move forward retention barriers");
  auto barrier_revised = VERIFY_RESULT(tablet_peer->SetAllCDCRetentionBarriers(
      min_index, tablet_info->cdc_sdk_op_id, tablet_info->cdc_sdk_op_id_expiration,
      tablet_info->cdc_sdk_safe_time, /* require_history_cutoff */
      tablet_info->cdc_sdk_safe_time == HybridTime::kInitial ? false : true,
      set_initial_retention_barriers, barrier_move_selector));

  if (!ignore_rpc_failures && !barrier_revised) {
    return STATUS_FORMAT(TryAgain, "Revision of CDC retention barriers is currently blocked");
  }

  if (!enable_update_local_peer_min_index) {
    // At this point, this tserver definitely hosts the leader tablet peer for tablet_id
    VLOG(1) << "Updating followers for tablet " << tablet_id << " with index " << min_index
            << " term " << current_term
            << " cdc_sdk_op_id: " << tablet_info->cdc_sdk_op_id.ToString()
            << " expiration: " << tablet_info->cdc_sdk_op_id_expiration.ToMilliseconds()
            << " cdc_sdk_safe_time: " << tablet_info->cdc_sdk_safe_time;
    auto status = UpdatePeersCdcMinReplicatedIndex(
        tablet_id, *tablet_info, ignore_rpc_failures, set_initial_retention_barriers,
        barrier_move_selector);
    WARN_NOT_OK(status, "UpdatePeersCdcMinReplicatedIndex failed");
    if (!ignore_rpc_failures && !status.ok()) {
      return status;
    }
  }

  return Status::OK();
}

Status CDCServiceImpl::GetTabletIdsToPoll(
    const xrepl::StreamId stream_id,
    const std::set<TabletId>& active_or_hidden_tablets,
    const std::set<TabletId>& parent_tablets,
    const std::map<TabletId, TabletId>& child_to_parent_mapping,
    std::vector<std::pair<TabletId, CDCSDKCheckpointPB>>* result) {
  std::map<TabletId, uint> parent_to_polled_child_count;
  std::set<TabletId> polled_tablets;

  Status iteration_status;
  auto entries = VERIFY_RESULT(cdc_state_table_->GetTableRange(
      CDCStateTableEntrySelector()
          .IncludeCheckpoint()
          .IncludeLastReplicationTime()
          .IncludeCDCSDKSafeTime(),
      &iteration_status));

  // Materialize the stream's rows in a single scan. Iterating the range a second time would issue
  // another full scan of cdc_state (CDCStateTableRange::begin() starts a fresh table scan), so we
  // collect the rows once here and reuse them for the selection pass below.
  std::vector<CDCStateTableEntry> stream_entries;
  for (auto entry_result : entries) {
    if (!entry_result) {
      LOG(WARNING) << "GetTabletIdsToPoll failed to parse row :" << entry_result.status();
      continue;
    }
    auto& entry = *entry_result;
    if (entry.key.stream_id != stream_id) {
      continue;
    }

    auto& tablet_id = entry.key.tablet_id;
    auto is_cur_tablet_polled = entry.last_replication_time.has_value();
    if (is_cur_tablet_polled) {
      polled_tablets.insert(tablet_id);

      auto iter = child_to_parent_mapping.find(tablet_id);
      if (iter != child_to_parent_mapping.end()) {
        parent_to_polled_child_count[iter->second] += 1;
      }
    }

    stream_entries.push_back(std::move(entry));
  }
  RETURN_NOT_OK(iteration_status);

  for (const auto& entry : stream_entries) {
    auto& tablet_id = entry.key.tablet_id;
    auto is_active_or_hidden =
        (active_or_hidden_tablets.find(tablet_id) != active_or_hidden_tablets.end());
    if (!is_active_or_hidden) {
      // This means the row is for a child tablet for which split is initiated but the process is
      // not complete.
      continue;
    }

    auto is_parent = (parent_tablets.find(tablet_id) != parent_tablets.end());

    auto are_both_children_polled = [&](const TabletId& tablet_id) {
      auto iter = parent_to_polled_child_count.find(tablet_id);
      if (iter != parent_to_polled_child_count.end() && iter->second == 2) {
        return true;
      }
      return false;
    };

    CDCSDKCheckpointPB checkpoint_pb;
    checkpoint_pb.set_term(entry.checkpoint->term);
    checkpoint_pb.set_index(entry.checkpoint->index);
    if (entry.cdc_sdk_safe_time.has_value()) {
      checkpoint_pb.set_snapshot_time(*entry.cdc_sdk_safe_time);
    }

    bool is_cur_tablet_polled = entry.last_replication_time.has_value();

    // Determines whether a parent tablet should be included in the poll list.
    // A parent is included only if it has been polled and atleast one of its children has not been
    // polled yet (i.e., it is still actively being streamed). If the parent has not been polled,
    // its children can be polled directly. If both children have been polled, the parent is
    // inactive.
    auto should_include_parent = [&](const TabletId& parent_tablet_id,
                                     bool is_polled,
                                     const std::string& caller) -> bool {
      bool children_polled = are_both_children_polled(parent_tablet_id);
      if (!children_polled && is_polled) {
        return true;
      }
      VLOG_IF(1, !is_polled)
          << "[" << caller << "] Tablet: " << parent_tablet_id
          << " has children and hasn't been polled yet. The CDC stream: " << stream_id
          << " can directly start polling from children tablets.";
      return false;
    };

    bool add_to_result = false;
    auto parent_iter = child_to_parent_mapping.find(tablet_id);

    // The current tablet is a child tablet. Walk up the ancestor chain to check if any ancestor
    // is still active (polled but not both children polled). If an active ancestor is found,
    // this child is not yet ready to be polled.
    if (parent_iter != child_to_parent_mapping.end()) {
      bool found_active_ancestor = false;
      while (parent_iter != child_to_parent_mapping.end()) {
        const auto& ancestor_tablet_id = parent_iter->second;

        bool ancestor_children_polled = are_both_children_polled(ancestor_tablet_id);
        bool is_ancestor_polled = (polled_tablets.find(ancestor_tablet_id) != polled_tablets.end());
        if (is_ancestor_polled && !ancestor_children_polled) {
          VLOG(1) << "Found polled ancestor tablet: " << ancestor_tablet_id
                  << ", for un-polled child tablet: " << tablet_id
                  << ". Hence this tablet is not yet ready to be polled by CDC stream: "
                  << stream_id;
          found_active_ancestor = true;
          break;
        }

        // Get the iter to the parent of the current tablet.
        parent_iter = child_to_parent_mapping.find(ancestor_tablet_id);
      }

      if (!found_active_ancestor) {
        // This tablet is a child whose ancestors are all retired. If it is also a parent
        // (dual-role tablet), apply parent retirement logic: only include it if it has been
        // polled and not all of its own children have been polled yet. Once both children
        // are polled, this tablet is retired in favour of its children.
        if (is_parent) {
          add_to_result = should_include_parent(tablet_id, is_cur_tablet_polled, "child_branch");
        } else {
          add_to_result = true;
        }
      }
    } else if (is_parent) {
      // This means the current tablet itself was a parent tablet. If we find
      // that we have already started polling both the children, we will not add the parent tablet
      // to the result set. This situation is only possible within a small window where we have
      // reported the tablet split to the client and but the background thread has not yet deleted
      // the hidden parent tablet.
      add_to_result = should_include_parent(tablet_id, is_cur_tablet_polled, "root_parent_branch");
    } else {
      // This means the current tablet is not a child tablet, nor a parent, we add the tablet to the
      // result set.
      RSTATUS_DCHECK(
          parent_iter == child_to_parent_mapping.end(), InternalError,
          Format("Tablet $0 is neither a parent nor a child but has a parent mapping", tablet_id));
      add_to_result = true;
    }

    if (add_to_result) {
      result->push_back(std::make_pair(tablet_id, checkpoint_pb));
    }
  }

  return iteration_status;
}

void CDCServiceImpl::UpdatePeersAndMetrics() {
#ifdef __linux__
  if (auto* cgroup = context_->SystemHighCgroup()) {
    WARN_NOT_OK(cgroup->MoveCurrentThreadToGroup(),
                "Failed to move update_peers_and_metrics thread to cgroup");
  }
#endif
  MonoTime time_since_update_peers = MonoTime::kUninitialized;
  MonoTime time_since_update_metrics = MonoTime::kUninitialized;
  MonoTime time_since_update_slot_active_times = MonoTime::kUninitialized;

  // Returns false if the CDC service has been stopped.
  auto sleep_while_not_stopped = [this]() {
    int min_sleep_ms = std::min(100, FLAGS_update_metrics_interval_ms);
    auto sleep_period = MonoDelta::FromMilliseconds(min_sleep_ms);
    if (shutting_down_) {
      return false;
    }
    SleepFor(sleep_period);
    return !shutting_down_;
  };

  do {
    if (!cdc_enabled_.load(std::memory_order_acquire)) {
      // CDC service not enabled, so skip background thread work.
      continue;
    }
    // Should we update lag metrics default every 1s.
    if (ShouldUpdateMetrics(time_since_update_metrics)) {
      UpdateMetrics();
      time_since_update_metrics = MonoTime::Now();
    }
    // Fires on each iteration while CDC is enabled, so a test can wait out a pass that began before
    // it disabled metrics.
    TEST_SYNC_POINT_CALLBACK("UpdatePeersAndMetrics::AfterUpdateMetrics", this);

    const auto& update_peers_interval = MonoDelta::FromSeconds(get_update_peers_interval_());
    if (!FLAGS_enable_log_retention_by_op_idx ||
        (time_since_update_peers != MonoTime::kUninitialized &&
         MonoTime::Now() - time_since_update_peers < update_peers_interval)) {
      continue;
    }
    TEST_SYNC_POINT("UpdatePeersAndMetrics::Start");

    time_since_update_peers = MonoTime::Now();
    VLOG(2) << "Updating tablet peers with min cdc replicated index";
    {
      YB_LOG_EVERY_N_SECS(INFO, 300)
          << "Started to read minimum replicated indices for all tablets";
    }
    // Don't exit from this thread even if below method throw error, because
    // if we fail to read cdc_state table, lets wait for the next retry after 60 secs.
    TabletIdStreamIdSet cdc_state_entries_to_delete;
    StreamIdSet slot_entries_to_be_deleted;
    TabletIdCDCCheckpointMap cdcsdk_min_checkpoint_map;
    std::unordered_map<TabletId, OpId> xcluster_tablet_min_opid_map;
    TableIdToStreamIdMap expired_tables_map;
    BoundSlotActiveTimes bound_slot_active_times;
    const auto now = MonoTime::Now();

    auto status = PopulateTabletCheckPointInfo(
        cdcsdk_min_checkpoint_map, xcluster_tablet_min_opid_map, cdc_state_entries_to_delete,
        slot_entries_to_be_deleted, expired_tables_map, bound_slot_active_times);
    if (!status.ok()) {
      LOG(WARNING) << "Failed to populate tablets checkpoint info: " << status;
      continue;
    }

    if (time_since_update_slot_active_times == MonoTime::kUninitialized ||
        now - time_since_update_slot_active_times >=
            MonoDelta::FromSeconds(FLAGS_cdcsdk_slot_active_time_update_interval_secs)) {
      WARN_NOT_OK(
          UpdateBoundSlotActiveTimes(bound_slot_active_times),
          "Failed to save the active times of the replication slots bound to a publication");
      time_since_update_slot_active_times = now;
    }

    VLOG(3) << "Number of cdcsdk tablets with checkpoint info read from cdc_state table: "
            << cdcsdk_min_checkpoint_map.size()
            << "\n Number of xcluster tablets with checkpoint info read from cdc_state table: "
            << xcluster_tablet_min_opid_map.size();

    UpdateXClusterReplicationMaps(std::move(xcluster_tablet_min_opid_map), now);

    // Remove entries for the tablet_ids for which we have set the checkpoint to 'OpId::Max' earlier
    // in 'cdcsdk_min_checkpoint_map'.
    RemoveTabletEntriesToBeDeletedByAllStreams(&cdcsdk_min_checkpoint_map);

    UpdateTabletPeersWithMinReplicatedIndex(&cdcsdk_min_checkpoint_map);
    TEST_SYNC_POINT("UpdateTabletPeersWithMinReplicatedIndex::Done");

    {
      YB_LOG_EVERY_N_SECS(INFO, 300)
          << "Done reading all the indices for all tablets and updating peers";
    }

    WARN_NOT_OK(
        DeleteCDCStateTableMetadata(cdc_state_entries_to_delete, slot_entries_to_be_deleted),
        "Unable to cleanup CDC State table metadata");

    if (FLAGS_cdcsdk_enable_cleanup_of_expired_table_entries &&
        FLAGS_cdcsdk_enable_dynamic_table_addition_with_table_cleanup &&
        !FLAGS_ysql_yb_enable_consistent_replication_from_hash_range) {
      WARN_NOT_OK(
          CleanupExpiredTables(expired_tables_map),
          "Failed to remove an expired table entry from stream");
    }

    WARN_NOT_OK(ResultToStatus(rate_limiter_->SetBytesPerSecond(
        FLAGS_xcluster_get_changes_max_send_rate_mbps * 1_MB)),
        "Rate limiter set bytes per second failed");

  } while (sleep_while_not_stopped());
}

void CDCServiceImpl::CDCMasterBgTask() {
  MonoTime time_since_last_run = MonoTime::kUninitialized;

  auto sleep_while_not_stopped = [this]() {
    auto sleep_period = MonoDelta::FromMilliseconds(100);
    if (shutting_down_) {
      return false;
    }
    SleepFor(sleep_period);
    return !shutting_down_;
  };

  do {
    if (!cdc_enabled_.load(std::memory_order_acquire) || !FLAGS_cdc_enable_dynamic_schema_changes ||
        PREDICT_FALSE(FLAGS_TEST_cdc_skip_master_bg_task)) {
      // When CDC service is not enabled or the auto flag cdc_enable_dynamic_schema_changes is
      // not promoted yet or the test flag TEST_cdc_skip_master_bg_task is set, then we skip the
      // background thread work.
      continue;
    }

    const auto update_interval = MonoDelta::FromSeconds(get_update_peers_interval_());
    if (time_since_last_run != MonoTime::kUninitialized &&
        MonoTime::Now() - time_since_last_run < update_interval) {
      continue;
    }

    time_since_last_run = MonoTime::Now();
    TEST_SYNC_POINT_CALLBACK("CDCMasterBgTask::Start", this);
    VLOG(2) << "Running CDCMasterBgTask";

    TableIdToStreamIdMap expired_tables_map;

    auto result = PopulateSysCatalogTabletCheckPointInfo(&expired_tables_map);
    if (!result.ok()) {
      LOG(WARNING) << "Failed to compute sys_catalog barriers from full scan: " << result.status();
      continue;
    }
    if (!*result) {
      // No CDCSDK stream entry visible in cdc_state yet - nothing to advance, nothing to update.
      // Skip propagation so the initial barriers set by stream creation aren't trampled by the
      // sentinel "Max" values we'd otherwise compute.
      VLOG(2) << "CDCMasterBgTask: no CDCSDK streams visible in cdc_state, skipping propagation";
      continue;
    }
    auto& [checkpoint_info, grpc_safe_times] = **result;

    auto update_status = UpdateGRPCSlotEntries(grpc_safe_times);
    if (!update_status.ok()) {
      LOG(WARNING) << "Failed to update gRPC slot entries: " << update_status;
    }

    // We have 2 cases where sys_catalog_tablet-stream entry is not present or contains Invalid
    // checkpoint:
    // - System only contains old logical replication streams (which don't poll sys_catalog tablet)
    // or gRPC streams. There's no sys_catalog_tablet-stream entry in cdc_state table for such
    // streams.
    // - A first logical replication stream (which polls the sys_catalog) creation is ongoing during
    // which sys_catalog_tablet-stream entry is populated with Invalid checkpoint initially.
    //
    // In both such cases we advance only the history barrier, retaining the user tables' schema.
    // Stream creation may set sys_catalog_tablet-stream entry to a valid checkpoint concurrently.
    // Thus, it is not correct to release the WAL and intent barriers and anyways is not required.
    tablet::CDCRetentionBarrierMoveSelector barrier_move_selector;
    if (checkpoint_info.cdc_sdk_op_id == OpId::Max()) {
      if (!FLAGS_cdcsdk_enable_selective_retention_barrier_revision) {
        // Not every master necessarily understands the skip_moving_*_retention_barrier request
        // fields yet, and one that ignores them would move all three barriers to the sentinel. Skip
        // propagation altogether until the AutoFlag is promoted.
        VLOG(2) << "CDCMasterBgTask: no sys_catalog checkpoint available yet and selective barrier "
                   "revision is not enabled, skipping propagation";
        continue;
      }
      VLOG(2) << "CDCMasterBgTask: no sys_catalog checkpoint available yet, advancing only the "
                 "history retention barrier";
      barrier_move_selector = {
          .move_cdc_min_replicated_index = false,
          .move_cdc_sdk_min_checkpoint_op_id = false,
          .move_cdc_sdk_safe_time = true};
    }

    auto propagate_status = UpdateTabletPeerWithCheckpoint(
        master::kSysCatalogTabletId, &checkpoint_info, context_->ShouldLocalPeerUpdateOwnBarriers(),
        true /* ignore_rpc_failures */, barrier_move_selector);
    WARN_NOT_OK(propagate_status, "Failed to propagate sys_catalog retention barriers");
    if (propagate_status.ok()) {
      set_cdc_master_bg_task_ran_once();
    }

    if (FLAGS_cdcsdk_enable_cleanup_of_expired_table_entries &&
        FLAGS_cdcsdk_enable_dynamic_table_addition_with_table_cleanup &&
        !FLAGS_ysql_yb_enable_consistent_replication_from_hash_range) {
      WARN_NOT_OK(
          CleanupExpiredTables(expired_tables_map),
          "Failed to remove an expired table entry from stream");
    }

    YB_LOG_EVERY_N_SECS_OR_VLOG(INFO, 300, 2)
        << "Completed CDCMasterBgTask. sys_catalog barrier state:"
        << " cdc_op_id=" << checkpoint_info.cdc_op_id.ToString()
        << " cdc_sdk_op_id=" << checkpoint_info.cdc_sdk_op_id.ToString()
        << " cdc_sdk_safe_time=" << checkpoint_info.cdc_sdk_safe_time;
  } while (sleep_while_not_stopped());
}

Result<std::optional<std::pair<TabletCDCCheckpointInfo, StreamIdHybridTimeMap>>>
CDCServiceImpl::PopulateSysCatalogTabletCheckPointInfo(TableIdToStreamIdMap* expired_tables_map) {
  std::unordered_set<xrepl::StreamId> refreshed_metadata_set;

  TabletCDCCheckpointInfo info;
  info.cdc_sdk_op_id = OpId::Max();

  bool cdcsdk_stream_available = false;

  // Map from gRPC stream id to minimum safe time in their tablet-stream entries in cdc_state table.
  // This is used to set the new restart time for each gRPC slot entry in cdc_state table.
  StreamIdHybridTimeMap grpc_stream_to_min_safe_time;

  // Maps from stream id to existing restart time in their slot entries in cdc_state table.
  StreamIdHybridTimeMap grpc_stream_to_restart_time;
  StreamIdHybridTimeMap logical_replication_stream_to_restart_time;

  // Streams which are not expired as per the fact that there are some non-sys_catalog tablet-stream
  // entries present in cdc_state table for such streams.
  std::unordered_set<xrepl::StreamId> streams_not_expired;
  // Streams which are expired as per the check CheckStreamActive() for sys_catalog tablet-stream
  // entries for such streams.
  std::unordered_set<xrepl::StreamId> streams_expired;

  auto tablet_peer = VERIFY_RESULT(context_->GetServingTablet(master::kSysCatalogTabletId));

  Status iteration_status;
  auto table_range = VERIFY_RESULT(cdc_state_table_->GetTableRange(
      CDCStateTableEntrySelector()
          .IncludeCDCSDKSafeTime()
          .IncludeRecordIdCommitTime()
          .IncludeCheckpoint()
          .IncludeActiveTime(),
      &iteration_status));

  for (auto entry_result : table_range) {
    if (!entry_result) {
      LOG(WARNING) << "Failed to read cdc_state entry: " << entry_result.status();
      continue;
    }
    const auto& entry = *entry_result;
    const auto& stream_id = entry.key.stream_id;

    if (!entry.key.colocated_table_id.empty()) {
      continue;
    }

    // We expect the stream metadata to be present in the master cache. If not, then it means that
    // the stream is deleted. We skip this entry from the calculation of sys_catalog retention
    // barriers.
    RefreshStreamMapOption refresh_option = RefreshStreamMapOption::kNone;
    if (!refreshed_metadata_set.contains(stream_id)) {
      refresh_option = RefreshStreamMapOption::kIfInitiatedState;
    }
    auto stream_metadata_result = GetStream(stream_id, refresh_option);
    if (!stream_metadata_result.ok()) {
      VLOG(2) << "Failed to get stream metadata for stream " << stream_id << ": "
              << stream_metadata_result.status();
      continue;
    }
    auto& stream_metadata = **stream_metadata_result;
    // Refresh metadata from master for a stream in INITIATED state only once per round.
    if (stream_metadata.GetState() == master::SysCDCStreamEntryPB_State_INITIATED) {
      refreshed_metadata_set.insert(stream_id);
    }
    if (stream_metadata.GetSourceType() != CDCRequestSource::CDCSDK) {
      continue;
    }

    cdcsdk_stream_available = true;
    // We can have 3 types of CDCSDK streams:
    // 1. Logical replication streams which poll sys_catalog tablet.
    // 2. Logical replication streams which don't poll sys_catalog tablet.
    // 3. gRPC streams (which never poll sys_catalog tablet)
    // Streams of type 2 and 3 won't have stream_metadata.GetDetectPublicationChangesImplicitly()
    // set to true. A type 2 stream being converted to type 1 also has a sys_catalog entry, holding
    // its catalog barrier.

    const bool is_logical_replication_stream = stream_metadata.IsLogicalReplicationStream();
    // To update the restart time of a gRPC stream entry, we need to track min(cdc_sdk_safe_time)
    // from all the gRPC tablet-stream entries for each gRPC stream. An uninitialized entry holds
    // no history, so its safe time of 0 is skipped, as in ProcessEntryForCdcsdk.
    if (!is_logical_replication_stream && entry.key.tablet_id != kCDCSDKSlotEntryTabletId &&
        entry.cdc_sdk_safe_time.has_value() && !IsUninitializedCDCSDKEntry(entry)) {
      auto safe_time = HybridTime(*entry.cdc_sdk_safe_time);
      auto [it, inserted] = grpc_stream_to_min_safe_time.try_emplace(stream_id, safe_time);
      if (!inserted) {
        it->second = std::min(it->second, safe_time);
      }
    }

    // If we have the non-sys_catalog tablet-stream entry, then it can be safely assumed that the
    // stream is not expired and so such stream's restart time can be used for the calculation of
    // info.cdc_sdk_safe_time (aka history barrier).
    if (entry.key.tablet_id != kCDCSDKSlotEntryTabletId &&
        entry.key.tablet_id != master::kSysCatalogTabletId) {
      streams_not_expired.insert(stream_id);
      continue;
    }

    if (entry.key.tablet_id == kCDCSDKSlotEntryTabletId) {
      RSTATUS_DCHECK(
          entry.record_id_commit_time.has_value(), InternalError,
          Format("Slot entry for stream $0 missing record_id_commit_time", stream_id));
      if (is_logical_replication_stream) {
        auto [it, inserted] = logical_replication_stream_to_restart_time.try_emplace(
            stream_id, HybridTime(*entry.record_id_commit_time));
        RSTATUS_DCHECK(
            inserted, InvalidArgument,
            Format(
                "Duplicate slot entry for logical replication stream $0 found in cdc_state table",
                stream_id));
      } else {
        auto [it, inserted] = grpc_stream_to_restart_time.try_emplace(
            stream_id, HybridTime(*entry.record_id_commit_time));
        RSTATUS_DCHECK(
            inserted, InvalidArgument,
            Format("Duplicate slot entry for gRPC stream $0 found in cdc_state table", stream_id));
      }
      continue;
    }

    // sys_catalog tablet-stream entry, of a 'Type 1' stream or a 'Type 2' stream being converted.
    // Collect WAL, intent barriers and active_time.
    if (entry.key.tablet_id == master::kSysCatalogTabletId && entry.checkpoint.has_value() &&
        *entry.checkpoint != OpId::Invalid()) {
      int64_t last_active_time = static_cast<int64_t>(*entry.active_time);
      TabletStreamInfo producer_tablet = {
          .stream_id = stream_id, .tablet_id = master::kSysCatalogTabletId};
      if (!CheckStreamActive(producer_tablet, last_active_time).ok()) {
        if (expired_tables_map && *entry.checkpoint != OpId::Max()) {
          AddTableToExpiredTablesMap(tablet_peer, stream_id, expired_tables_map);
        }
        // No need to use current ts_entry->checkpoint to set info.cdc_sdk_op_id and
        // info.cdc_sdk_safe_time since the stream with id 'stream_id' is expired for sys_catalog
        // tablet. Also, no need to use slot entry's restart time to set info.cdc_sdk_safe_time. So,
        // we will add the stream to the set 'streams_expired'. Such streams' restart time will be
        // skipped from the calculation of info.cdc_sdk_safe_time.
        streams_expired.insert(stream_id);
        continue;
      }

      SetMinCDCSDKCheckpoint(*entry.checkpoint, &info.cdc_sdk_op_id);
      info.cdc_op_id = min(info.cdc_op_id, *entry.checkpoint);
      info.cdc_sdk_latest_active_time =
          std::max(info.cdc_sdk_latest_active_time, static_cast<int64_t>(*entry.active_time));
    }
  }

  RETURN_NOT_OK(iteration_status);

  // The history retention barrier for sys_catalog is the minimum restart time of all non-expired
  // slot entries in cdc_state table.
  // - For a gRPC stream, the new restart time is the minimum safe time of its tablet-stream
  //   entries, leaving out uninitialized entries. If this is lower than the stored restart time,
  //   the stored restart time is kept and used for the barrier instead.
  for (auto it = grpc_stream_to_min_safe_time.begin(); it != grpc_stream_to_min_safe_time.end();) {
    const auto& [stream_id, safe_time] = *it;
    auto stream_restart_time = grpc_stream_to_restart_time.find(stream_id);
    if (stream_restart_time == grpc_stream_to_restart_time.end()) {
      LOG(WARNING) << "Slot entry not found for gRPC stream " << stream_id;
    } else if (stream_restart_time->second > safe_time) {
      // The restart time must not move back. Keep it, and hold the history from it, until the
      // entries below it are polled or cleaned up. Failing here would stop the sys_catalog barrier
      // refresh for all streams.
      YB_LOG_EVERY_N_SECS(WARNING, 300)
          << "Restart time " << stream_restart_time->second << " for gRPC stream " << stream_id
          << " is greater than computed safe time " << safe_time << ", not updating it";
      info.cdc_sdk_safe_time = std::min(info.cdc_sdk_safe_time, stream_restart_time->second);
      it = grpc_stream_to_min_safe_time.erase(it);
      continue;
    }
    info.cdc_sdk_safe_time = std::min(info.cdc_sdk_safe_time, safe_time);
    ++it;
  }

  // Also for the internal stream of a CDC table, whose slot entry the master moves forward as the
  // slots of its database ack (see ProcessEntryForCdcsdk for the user tablets).
  for (const auto& [stream_id, restart_time] : logical_replication_stream_to_restart_time) {
    if (streams_expired.contains(stream_id) || !streams_not_expired.contains(stream_id)) {
      continue;
    }
    info.cdc_sdk_safe_time = std::min(info.cdc_sdk_safe_time, restart_time);
  }

  // If no CDCSDK stream entry was visible in cdc_state, there is nothing to advance. Return
  // nullopt so the caller skips both the gRPC slot entry update and the sys_catalog barrier
  // propagation - otherwise the default sentinel values (cdc_sdk_op_id = OpId::Max,
  // cdc_sdk_safe_time = HybridTime::kInvalid) would clobber initial barriers that may have just
  // been set by stream creation.
  if (!cdcsdk_stream_available) {
    return std::nullopt;
  }

  // If we have any CDCSDK streams available but all such streams are expired for sys_catalog
  // tablet, then we set the safe time to the current time.
  if (info.cdc_sdk_safe_time == HybridTime::kInvalid) {
    info.cdc_sdk_safe_time = HybridTime::FromMicros(GetCurrentTimeMicros());
  }

  return std::make_pair(std::move(info), std::move(grpc_stream_to_min_safe_time));
}

Status CDCServiceImpl::UpdateBoundSlotActiveTimes(
    const BoundSlotActiveTimes& bound_slot_active_times) {
  std::vector<CDCStateTableEntry> slot_entries;
  for (const auto& [stream_id, active_time] : bound_slot_active_times.latest_active_time) {
    // Every tserver saves the time it found. A tserver with an older scan can overwrite a later
    // time. The saved time then lags by about one UpdatePeersAndMetrics pass, until the next save.
    const auto* existing = FindOrNull(bound_slot_active_times.existing_active_time, stream_id);
    if (existing && *existing >= active_time) {
      continue;
    }
    CDCStateTableEntry slot_entry(kCDCSDKSlotEntryTabletId, stream_id);
    slot_entry.active_time = active_time;
    slot_entries.push_back(std::move(slot_entry));
  }
  if (slot_entries.empty()) {
    return Status::OK();
  }
  // Update only, never insert. If the slot was dropped after the scan, its row must not come back.
  return cdc_state_table_->UpdateEntries(slot_entries);
}

Status CDCServiceImpl::UpdateGRPCSlotEntries(
    const StreamIdHybridTimeMap& grpc_stream_to_min_safe_time) {
  std::vector<CDCStateTableEntry> entries_to_update;
  for (const auto& [stream_id, computed_safe_time] : grpc_stream_to_min_safe_time) {
    CDCStateTableEntry slot_entry(kCDCSDKSlotEntryTabletId, stream_id);
    slot_entry.record_id_commit_time = computed_safe_time.ToUint64();
    entries_to_update.push_back(std::move(slot_entry));
  }

  if (!entries_to_update.empty()) {
    RETURN_NOT_OK(cdc_state_table_->UpdateEntries(entries_to_update));
  }

  return Status::OK();
}

void CDCServiceImpl::UpdateXClusterReplicationMaps(
    std::unordered_map<TabletId, OpId> new_map,
    const MonoTime& last_refresh_time) {
  std::lock_guard l(xcluster_replication_maps_mutex_);

  xcluster_tablet_min_opid_map_.swap(new_map);

  xcluster_map_last_refresh_time_ = last_refresh_time;
}

Status CDCServiceImpl::DeleteCDCStateTableMetadata(
    const TabletIdStreamIdSet& cdc_state_entries_to_delete,
    const StreamIdSet& slot_entries_to_be_deleted) {
  // Iterating over set and deleting entries from the cdc_state table.
  for (const auto& [tablet_id, stream_id] : cdc_state_entries_to_delete) {
    auto tablet_peer_result = GetServingTablet(tablet_id);
    if (!tablet_peer_result.ok()) {
      VLOG(2) << "Could not delete the metric object for CDC state table entry for stream "
              << stream_id << " and the tablet " << tablet_id;
      continue;
    }
    if ((*tablet_peer_result)->IsLeaderAndReady()) {
      Status s = cdc_state_table_->DeleteEntries({{tablet_id, stream_id}});
      if (!s.ok()) {
        VLOG(2) << "Unable to flush operations to delete cdc streams: " << s;
        return s.CloneAndPrepend("Error deleting cdc stream rows from cdc_state table");
      }
      LOG(INFO) << "CDC state table entry for tablet " << tablet_id << " and streamid " << stream_id
                << " is deleted";

      RemoveXReplTabletMetrics(stream_id, *tablet_peer_result);
      LOG(INFO) << "Metric object for CDC state table entry for tablet " << tablet_id
                << " and streamid " << stream_id << " is deleted";
    }
  }

  std::vector<CDCStateTableKey> slot_entry_keys_to_be_deleted;
  for (const auto& stream_id : slot_entries_to_be_deleted) {
    slot_entry_keys_to_be_deleted.emplace_back(kCDCSDKSlotEntryTabletId, stream_id);
  }
  if (!slot_entry_keys_to_be_deleted.empty()) {
    Status s = cdc_state_table_->DeleteEntries(slot_entry_keys_to_be_deleted);
    if (!s.ok()) {
      LOG(WARNING) << "Unable to flush operations to delete slot entries from state table: " << s;
      return s.CloneAndPrepend("Error deleting slot rows from cdc_state table");
    }
  }
  return Status::OK();
}

Status CDCServiceImpl::CleanupExpiredTables(const TableIdToStreamIdMap& expired_tables_map) {
  if (expired_tables_map.empty()) {
    return Status::OK();
  }

  int num_cleanup_requests = 0;
  for (const auto& entry : expired_tables_map) {
    const auto& table_id = entry.first;
    const auto& tablet_id = entry.second.first;
    const auto& streams = entry.second.second;

    auto tablet_peer = context_->LookupTablet(tablet_id);
    if (!tablet_peer) {
      VLOG(2) << "Could not find tablet peer for tablet_id: " << tablet_id
              << ", for table: " << table_id
              << ". Will not remove its entries from state table in this round.";
      continue;
    }

    if (tablet_peer->IsNotLeader()) {
      continue;
    }

    for (const auto& stream_id : streams) {
      if (num_cleanup_requests >=
          FLAGS_cdcsdk_max_expired_tables_to_clean_per_run) {
        return Status::OK();
      }

      auto stream_metadata = VERIFY_RESULT(GetStream(stream_id));
      auto colocated = tablet_peer->tablet_metadata()->colocated();
      auto sys_catalog = tablet_peer->tablet_metadata()->IsSysCatalog();

      std::vector<TableId> table_ids;
      if (sys_catalog) {
        table_ids = VERIFY_RESULT(GetStreamableCatalogTables(stream_metadata->GetNamespaceId()));
      } else if (colocated) {
        table_ids = tablet_peer->tablet_metadata()->GetAllColocatedTables();
      } else {
        table_ids = std::vector<TableId>{table_id};
      }

      if (colocated) {
        for (auto it = table_ids.begin(); it != table_ids.end();) {
          if (boost::ends_with(*it, kColocatedDbParentTableIdSuffix) ||
              boost::ends_with(*it, kTablegroupParentTableIdSuffix) ||
              boost::ends_with(*it, kColocationParentTableIdSuffix)) {
            it = table_ids.erase(it);
          } else {
            ++it;
          }
        }
      }

      auto status = client()->RemoveTablesFromCDCSDKStream(table_ids, stream_id);
      if (!status.ok()) {
        LOG(WARNING) << "Failed to remove table: " << table_id << " from stream: " << stream_id
                     << " : " << status;
      }
      num_cleanup_requests++;
    }
  }
  return Status::OK();
}

Result<client::internal::RemoteTabletPtr> CDCServiceImpl::GetRemoteTablet(
    const TabletId& tablet_id, const bool use_cache) {
  std::promise<Result<client::internal::RemoteTabletPtr>> tablet_lookup_promise;
  auto future = tablet_lookup_promise.get_future();
  auto callback =
      [&tablet_lookup_promise](const Result<client::internal::RemoteTabletPtr>& result) {
        tablet_lookup_promise.set_value(result);
      };

  auto start = CoarseMonoClock::Now();
  client()->LookupTabletById(
      tablet_id,
      /* table =*/nullptr,
      // In case this is a split parent tablet, it will be hidden so we need this flag to access it.
      master::IncludeHidden::kTrue,
      master::IncludeDeleted::kFalse,
      CoarseMonoClock::Now() + MonoDelta::FromMilliseconds(FLAGS_cdc_read_rpc_timeout_ms),
      callback,
      FLAGS_enable_cdc_client_tablet_caching && use_cache
          ? client::UseCache::kTrue
          : client::UseCache::kFalse);
  future.wait();

  auto duration = CoarseMonoClock::Now() - start;
  if (duration > (kMaxDurationForTabletLookup * 1ms)) {
    LOG(WARNING) << "LookupTabletByKey took long time: " << AsString(duration);
  }

  auto remote_tablet = VERIFY_RESULT(future.get());
  return remote_tablet;
}

Result<RemoteTabletServer*> CDCServiceImpl::GetLeaderTServer(
    const TabletId& tablet_id, const bool use_cache) {
  auto result = VERIFY_RESULT(GetRemoteTablet(tablet_id, use_cache));

  auto ts = result->LeaderTServer();
  if (ts == nullptr) {
    return STATUS(NotFound, "Tablet leader not found for tablet", tablet_id);
  }
  return ts;
}

Status CDCServiceImpl::GetTServers(
    const TabletId& tablet_id, std::vector<client::internal::RemoteTabletServer*>* servers) {
  auto result = VERIFY_RESULT(GetRemoteTablet(tablet_id));

  result->GetRemoteTabletServers(servers);
  return Status::OK();
}

std::shared_ptr<CDCServiceProxy> CDCServiceImpl::GetCDCServiceProxy(RemoteTabletServer* ts) {
  auto hostport = HostPortFromPB(ts->DesiredHostPort(client()->cloud_info()));
  DCHECK(!hostport.host().empty());

  {
    SharedLock<decltype(mutex_)> l(mutex_);
    auto it = cdc_service_map_.find(hostport);
    if (it != cdc_service_map_.end()) {
      return it->second;
    }
  }

  auto cdc_service = std::make_shared<CDCServiceProxy>(&client()->proxy_cache(), hostport);

  {
    std::lock_guard l(mutex_);
    auto it = cdc_service_map_.find(hostport);
    if (it != cdc_service_map_.end()) {
      return it->second;
    }
    cdc_service_map_.emplace(hostport, cdc_service);
  }
  return cdc_service;
}

// TODO(20946): This will be removed once change RPC calls to local function calls.
std::shared_ptr<CDCServiceProxy> CDCServiceImpl::GetCDCServiceProxy(HostPort hostport) {
  DCHECK(!hostport.host().empty());
  {
    SharedLock<decltype(mutex_)> l(mutex_);
    auto it = cdc_service_map_.find(hostport);
    if (it != cdc_service_map_.end()) {
      return it->second;
    }
  }

  auto cdc_service = std::make_shared<CDCServiceProxy>(&client()->proxy_cache(), hostport);

  {
    std::lock_guard l(mutex_);
    auto it = cdc_service_map_.find(hostport);
    if (it != cdc_service_map_.end()) {
      return it->second;
    }
    cdc_service_map_.emplace(hostport, cdc_service);
  }
  return cdc_service;
}

void CDCServiceImpl::TabletLeaderGetChanges(
    const GetChangesRequestPB* req,
    GetChangesResponsePB* resp,
    std::shared_ptr<RpcContext>
        context,
    std::shared_ptr<tablet::TabletPeer>
        peer) {
  auto rpc_handle = rpcs_.Prepare();
  RPC_CHECK_AND_RETURN_ERROR(
      rpc_handle != rpcs_.InvalidHandle(),
      STATUS(
          Aborted,
          Format(
              "Could not create valid handle for GetChangesRpc: tablet=$0, peer=$1",
              req->tablet_id(),
              // Null when this tserver has no replica of the tablet.
              peer ? peer->permanent_uuid() : std::string("none"))),
      resp->mutable_error(), CDCErrorPB::INTERNAL_ERROR, *context.get());

  // Increment Proxy Metric.
  server_metrics_->cdc_rpc_proxy_count->Increment();
  if (FLAGS_TEST_cdcsdk_enable_cdc_table && req->has_cdc_table_options()) {
    // Only the pollers of a CDC table send these options, on its internal stream.
    server_metrics_->cdc_table_rpc_proxy_count->Increment();
  }

  // Forward this Request Info to the proper TabletServer.
  GetChangesRequestPB new_req;
  new_req.CopyFrom(*req);
  new_req.set_serve_as_proxy(false);
  CoarseTimePoint deadline = GetDeadline(*context, client());

  *rpc_handle = rpc::xcluster::CreateGetChangesRpc(
      deadline, /*tablet=*/nullptr, /* RemoteTablet: will get this from 'new_req' */
      client(), &new_req,
      [this, resp, context, rpc_handle](const Status& status, GetChangesResponsePB&& new_resp) {
        auto retained = rpcs_.Unregister(rpc_handle);
        *resp = std::move(new_resp);
        VLOG(1) << "GetChangesRPC TabletLeaderGetChanges finished with status: " << status;
        RPC_STATUS_RETURN_ERROR(status, resp->mutable_error(), resp->error().code(), *context);
        context->RespondSuccess();
      });
  (**rpc_handle).SendRpc();
}

void CDCServiceImpl::TabletLeaderGetCheckpoint(
    const GetCheckpointRequestPB* req, GetCheckpointResponsePB* resp, RpcContext* context) {
  auto ts_leader = RPC_VERIFY_RESULT(
      GetLeaderTServer(req->tablet_id(), false /* use_cache */), resp->mutable_error(),
      CDCErrorPB::TABLET_NOT_FOUND, *context);

  auto cdc_proxy = GetCDCServiceProxy(ts_leader);
  rpc::RpcController rpc;
  rpc.set_deadline(GetDeadline(*context, client()));

  GetCheckpointRequestPB new_req;
  new_req.CopyFrom(*req);
  new_req.set_serve_as_proxy(false);

  // TODO(NIC): Change to GetCheckpointAsync like XClusterPoller::DoPoll.
  auto status = cdc_proxy->GetCheckpoint(new_req, resp, &rpc);
  RPC_STATUS_RETURN_ERROR(status, resp->mutable_error(), CDCErrorPB::INTERNAL_ERROR, *context);
  context->RespondSuccess();
}

void CDCServiceImpl::GetCheckpoint(
    const GetCheckpointRequestPB* req, GetCheckpointResponsePB* resp, RpcContext context) {
  if (!CheckOnline(req, resp, &context)) {
    return;
  }

  RPC_CHECK_AND_RETURN_ERROR(
      req->has_tablet_id(),
      STATUS(InvalidArgument, "Tablet ID is required to get CDC checkpoint"),
      resp->mutable_error(),
      CDCErrorPB::INVALID_REQUEST,
      context);
  RPC_CHECK_AND_RETURN_ERROR(
      req->has_stream_id(),
      STATUS(InvalidArgument, "Stream ID is required to get CDC checkpoint"),
      resp->mutable_error(),
      CDCErrorPB::INVALID_REQUEST,
      context);

  auto tablet_peer = context_->LookupTablet(req->tablet_id());

  if ((!tablet_peer || tablet_peer->IsNotLeader()) && req->serve_as_proxy()) {
    // Forward GetCheckpoint() to tablet leader. This happens often in Kubernetes setups.
    return TabletLeaderGetCheckpoint(req, resp, &context);
  }

  RPC_CHECK_AND_RETURN_ERROR(
      tablet_peer && tablet_peer->IsLeaderAndReady(),
      STATUS(LeaderNotReadyToServe, "Not ready to serve"), resp->mutable_error(),
      CDCErrorPB::LEADER_NOT_READY, context);

  auto req_stream_id = RPC_VERIFY_STRING_TO_STREAM_ID(req->stream_id());
  // Check that requested tablet_id is part of the CDC stream.
  TabletStreamInfo producer_tablet = {.stream_id = req_stream_id, .tablet_id = req->tablet_id()};
  auto s = CheckTabletValidForStream(producer_tablet);
  RPC_STATUS_RETURN_ERROR(s, resp->mutable_error(), CDCErrorPB::INVALID_REQUEST, context);

  auto stream_ptr = RPC_VERIFY_RESULT(
      GetStream(req_stream_id), resp->mutable_error(), CDCErrorPB::INTERNAL_ERROR, context);

  if (stream_ptr->GetSourceType() == CDCRequestSource::XCLUSTER) {
    auto last_checkpoint = RPC_VERIFY_RESULT(
        GetLastCheckpoint(producer_tablet, stream_ptr->GetSourceType()), resp->mutable_error(),
        CDCErrorPB::INTERNAL_ERROR, context);

    last_checkpoint.ToPB(resp->mutable_checkpoint()->mutable_op_id());
  } else {
    // CDCSDK Source type
    auto cdc_sdk_checkpoint = RPC_VERIFY_RESULT(
        GetLastCheckpointFromCdcState(req_stream_id, req->tablet_id(), stream_ptr->GetSourceType()),
        resp->mutable_error(), CDCErrorPB::INTERNAL_ERROR, context);

    bool is_colocated = tablet_peer->tablet_metadata()->colocated() && req->has_table_id() &&
                        !req->table_id().empty();
    bool send_colocated_snapshot_checkpoint = false;
    CDCSDKCheckpointPB colocated_snapshot_checkpoint;

    if (is_colocated) {
      colocated_snapshot_checkpoint = RPC_VERIFY_RESULT(
          GetLastCheckpointFromCdcState(
              req_stream_id, req->tablet_id(), stream_ptr->GetSourceType(), req->table_id()),
          resp->mutable_error(), CDCErrorPB::INTERNAL_ERROR, context);

      bool found_colocated_row = true;
      if (colocated_snapshot_checkpoint.term() == -1 &&
          colocated_snapshot_checkpoint.index() == -1 && !colocated_snapshot_checkpoint.has_key() &&
          !colocated_snapshot_checkpoint.has_snapshot_time()) {
        found_colocated_row = false;
        send_colocated_snapshot_checkpoint = true;
      }

      // For colocated tables, we need to see if the snapshot stage was still ongoing, in which
      // case we need to get the checkpoint details from : 'colocated_table_cdc_sdk_checkpoint'
      // i.e the specific row maintained for the colocated table.
      if (found_colocated_row && colocated_snapshot_checkpoint.has_key()) {
        send_colocated_snapshot_checkpoint = true;
      }
    }
    // 'send_colocated_snapshot_checkpoint' would only be true for colocated tablets.
    DCHECK(send_colocated_snapshot_checkpoint ? is_colocated : true);

    auto set_resp_checkpoint = [&](const CDCSDKCheckpointPB& checkpoint_pb) {
      resp->mutable_checkpoint()->mutable_op_id()->set_term(checkpoint_pb.term());
      resp->mutable_checkpoint()->mutable_op_id()->set_index(checkpoint_pb.index());
      if (checkpoint_pb.has_key()) {
        resp->set_snapshot_key(checkpoint_pb.key());
      }
      if (checkpoint_pb.has_snapshot_time()) {
        resp->set_snapshot_time(checkpoint_pb.snapshot_time());
      }
    };

    if (send_colocated_snapshot_checkpoint) {
      set_resp_checkpoint(colocated_snapshot_checkpoint);
    } else {
      set_resp_checkpoint(cdc_sdk_checkpoint);
    }
  }
  context.RespondSuccess();
}

void CDCServiceImpl::UpdateCdcReplicatedIndex(
    const UpdateCdcReplicatedIndexRequestPB* req,
    UpdateCdcReplicatedIndexResponsePB* resp,
    rpc::RpcContext context) {
  if (!CheckOnline(req, resp, &context)) {
    return;
  }

  // If we fail to update at least one tablet, roll back the replicated index for all mutated
  // tablets.
  std::vector<const std::string*> rollback_tablet_id_vec;
  RollBackTabletIdCheckpointMap rollback_tablet_id_map;
  auto scope_exit = ScopeExit([this, &rollback_tablet_id_map] {
    for (const auto& [tablet_id, rollback_info] : rollback_tablet_id_map) {
      VLOG(1) << "Rolling back the cdc replicated index for the tablet_id: " << tablet_id;
      RollbackCdcReplicatedIndexEntry(*tablet_id, rollback_info);
    }
  });

  // Backwards compatibility for deprecated fields.
  if (req->has_tablet_id() && req->has_replicated_index()) {
    Status s = UpdateCdcReplicatedIndexEntry(
        req->tablet_id(), req->replicated_index(), OpId::Max(),
        MonoDelta::FromMilliseconds(FLAGS_cdc_intent_retention_ms),
        &rollback_tablet_id_map, HybridTime::FromPB(req->cdc_sdk_safe_time()));
    RPC_STATUS_RETURN_ERROR(s, resp->mutable_error(), CDCErrorPB::INVALID_REQUEST, context);
    rollback_tablet_id_map.clear();
    context.RespondSuccess();
    return;
  }

  RPC_CHECK_AND_RETURN_ERROR(
      req->tablet_ids_size() > 0 || req->replicated_indices_size() > 0 ||
          req->replicated_terms_size() > 0,
      STATUS(
          InvalidArgument,
          "Tablet ID, Index, & Term "
          "are all required to set the log replicated index"),
      resp->mutable_error(), CDCErrorPB::INVALID_REQUEST, context);

  RPC_CHECK_AND_RETURN_ERROR(
      req->tablet_ids_size() == req->replicated_indices_size() &&
          req->tablet_ids_size() == req->replicated_terms_size(),
      STATUS(InvalidArgument, "Tablet ID, Index, & Term Count must match"), resp->mutable_error(),
      CDCErrorPB::INVALID_REQUEST, context);

  auto initial_retention_barrier =
      req->has_initial_retention_barrier() && req->initial_retention_barrier();

  tablet::CDCRetentionBarrierMoveSelector barrier_move_selector{
      .move_cdc_min_replicated_index = !req->skip_moving_wal_retention_barrier(),
      .move_cdc_sdk_min_checkpoint_op_id = !req->skip_moving_intents_retention_barrier(),
      .move_cdc_sdk_safe_time = !req->skip_moving_history_retention_barrier()};

  rollback_tablet_id_vec.reserve(req->tablet_ids_size());
  for (int i = 0; i < req->tablet_ids_size(); i++) {
    const OpId& cdc_sdk_op = req->cdc_sdk_consumed_ops().empty()
                                 ? OpId::Max()
                                 : OpId::FromPB(req->cdc_sdk_consumed_ops(i));
    const MonoDelta cdc_sdk_op_id_expiration = MonoDelta::FromMilliseconds(
        req->cdc_sdk_ops_expiration_ms().empty() ? FLAGS_cdc_intent_retention_ms
                                                 : req->cdc_sdk_ops_expiration_ms(i));

    Status s = UpdateCdcReplicatedIndexEntry(
        req->tablet_ids(i), req->replicated_indices(i), cdc_sdk_op, cdc_sdk_op_id_expiration,
        &rollback_tablet_id_map,
        req->cdc_sdk_safe_times().size() > i ? HybridTime::FromPB(req->cdc_sdk_safe_times(i))
                                             : HybridTime::kInvalid,
        initial_retention_barrier, barrier_move_selector);
    RPC_STATUS_RETURN_ERROR(s, resp->mutable_error(), CDCErrorPB::INVALID_REQUEST, context);
  }

  rollback_tablet_id_map.clear();
  context.RespondSuccess();
}

Status CDCServiceImpl::UpdateCdcReplicatedIndexEntry(
    const string& tablet_id, int64 replicated_index, const OpId& cdc_sdk_replicated_op,
    const MonoDelta& cdc_sdk_op_id_expiration,
    RollBackTabletIdCheckpointMap* rollback_tablet_id_map, const HybridTime cdc_sdk_safe_time,
    bool initial_retention_barrier, tablet::CDCRetentionBarrierMoveSelector barrier_move_selector) {
  auto tablet_peer = VERIFY_RESULT(GetServingTablet(tablet_id));
  if (!tablet_peer->log_available()) {
    return STATUS(TryAgain, "Tablet peer is not ready to set its log cdc index");
  }

  if (rollback_tablet_id_map) {
    auto remaining_expiration =
        tablet_peer->cdc_sdk_min_checkpoint_op_id_expiration() - CoarseMonoClock::Now();
    (*rollback_tablet_id_map)[&tablet_id] = {
        tablet_peer->get_cdc_min_replicated_index(), tablet_peer->cdc_sdk_min_checkpoint_op_id(),
        tablet_peer->get_cdc_sdk_safe_time(),
        remaining_expiration > MonoDelta::kZero ? remaining_expiration : MonoDelta::kZero};
  }

  auto barrier_revised = VERIFY_RESULT(tablet_peer->SetAllCDCRetentionBarriers(
      replicated_index, cdc_sdk_replicated_op, cdc_sdk_op_id_expiration, cdc_sdk_safe_time,
      cdc_sdk_safe_time == HybridTime::kInitial ? false : true /* require_history_cutoff */,
      initial_retention_barrier, barrier_move_selector));
  // If initial_retention_barrier was passed as true to tablet_peer's
  // SetAllCDCRetentionBarriers(), it always returns true for an OK status since the tablet's
  // SetAllInitialCDCRetentionBarriers() gets called.
  // Thus, if barrier_revised is false, it means initial_retention_barrier was passed as false
  // (signifying tablet's MoveForwardAllCDCRetentionBarriers() was called) and the barrier
  // revision is blocked.
  if (!barrier_revised) {
    // No need to rollback in this case
    if (rollback_tablet_id_map) {
      (*rollback_tablet_id_map).erase(&tablet_id);
    }
    return STATUS(TryAgain, "Revision of CDC retention barriers is currently blocked");
  }

  return Status::OK();
}

void CDCServiceImpl::RollbackCdcReplicatedIndexEntry(
    const string& tablet_id, const RollbackBarrierInfo& rollback_info) {
  auto tablet_peer = GetServingTablet(tablet_id);
  if (!tablet_peer.ok()) {
    LOG(WARNING) << "Unable to rollback replicated index for " << tablet_id;
    return;
  }

  WARN_NOT_OK(
      (**tablet_peer).set_cdc_min_replicated_index(rollback_info.cdc_min_replicated_index),
      "Unable to update min index for tablet $0 " + tablet_id);
  WARN_NOT_OK(
      (**tablet_peer)
          .SetCDCSDKRetainOpIdAndTime(
              rollback_info.cdc_sdk_min_checkpoint_op_id, rollback_info.cdc_sdk_op_id_expiration,
              rollback_info.cdc_sdk_safe_time),
      "Unable to update op id and expiration time for tablet $0 " + tablet_id);
}

// Given a list of tablet ids, retrieve the latest entry op_id for each of them.
// The response should contain a list of op_ids for each input tablet id that was
// successfully processed, in the same order that the tablet ids were passed in.
Result<GetLatestEntryOpIdResponsePB> CDCServiceImpl::GetLatestEntryOpId(
    const GetLatestEntryOpIdRequestPB& req, CoarseTimePoint deadline) {
  GetLatestEntryOpIdResponsePB resp;

  std::vector<TabletId> tablet_ids;
  if (req.has_tablet_id()) {
    // Support backwards compatibility.
    tablet_ids.push_back(req.tablet_id());
  } else {
    for (int i = 0; i < req.tablet_ids_size(); i++) {
      tablet_ids.push_back(req.tablet_ids(i));
    }
  }

  if (tablet_ids.empty()) {
    return STATUS(
        InvalidArgument, "Tablet IDs are required to set the log replicated index",
        CDCError(CDCErrorPB::INVALID_REQUEST));
  }

  HybridTime bootstrap_time = HybridTime::kMin;
  for (auto& tablet_id : tablet_ids) {
    auto tablet_peer = VERIFY_RESULT_OR_SET_CODE(
        GetServingTablet(tablet_id), CDCError(CDCErrorPB::INTERNAL_ERROR));

    if (!tablet_peer->log_available()) {
      const string err_message = Format(
          "Unable to get the latest entry op id from "
          "peer $0 and tablet $1 because its log object hasn't been initialized",
          tablet_peer->permanent_uuid(), tablet_peer->tablet_id());
      LOG(WARNING) << err_message;
      return STATUS(ServiceUnavailable, err_message, CDCError(CDCErrorPB::INTERNAL_ERROR));
    }

    // Add op_id to response.
    auto [op_id, ht] = VERIFY_RESULT(tablet_peer->GetOpIdAndSafeTimeForXReplBootstrap());
    op_id.ToPB(resp.add_op_ids());
    bootstrap_time.MakeAtLeast(ht);
  }

  if (!bootstrap_time.is_special()) {
    resp.set_bootstrap_time(bootstrap_time.ToUint64());
  }

  return resp;
}

void CDCServiceImpl::GetCDCDBStreamInfo(
    const GetCDCDBStreamInfoRequestPB* req,
    GetCDCDBStreamInfoResponsePB* resp,
    rpc::RpcContext context) {
  if (!CheckOnline(req, resp, &context)) {
    return;
  }

  LOG(INFO) << "Received GetCDCDBStreamInfo request " << req->ShortDebugString();

  RPC_CHECK_AND_RETURN_ERROR(
      req->has_db_stream_id(),
      STATUS(InvalidArgument, "Database Stream ID is required to get DB stream information"),
      resp->mutable_error(),
      CDCErrorPB::INVALID_REQUEST,
      context);

  std::vector<pair<std::string, std::string>> db_stream_qualified_table_info;
  std::vector<pair<std::string, std::string>> db_stream_unqualified_table_info;
  Status s = client()->GetCDCDBStreamInfo(
      req->db_stream_id(), &db_stream_qualified_table_info, &db_stream_unqualified_table_info);
  RPC_STATUS_RETURN_ERROR(s, resp->mutable_error(), CDCErrorPB::INTERNAL_ERROR, context);

  for (const auto& tabinfo : db_stream_qualified_table_info) {
    auto* const table_info = resp->add_table_info();
    table_info->set_stream_id(tabinfo.first);
    table_info->set_table_id(tabinfo.second);
  }

  for (const auto& tabinfo : db_stream_unqualified_table_info) {
    auto* const unqualified_table_info = resp->add_unqualified_table_info();
    unqualified_table_info->set_stream_id(tabinfo.first);
    unqualified_table_info->set_table_id(tabinfo.second);
  }

  context.RespondSuccess();
}

void CDCServiceImpl::RollbackPartialCreate(const CDCCreationState& creation_state) {
  const TabletCDCCheckpointInfo kOpIdMax;

  if (!creation_state.created_cdc_streams.empty()) {
    WARN_NOT_OK(
        client()->DeleteCDCStream(creation_state.created_cdc_streams),
        Format("Unable to delete streams $0", yb::ToString(creation_state.created_cdc_streams)));
  }

  // For all tablets we modified state for, reverse those changes if the operation failed
  // halfway through.
  if (creation_state.producer_entries_modified.empty()) {
    return;
  }
  {
    std::lock_guard l(mutex_);
    // Erase tablet_checkpoint_ entries.
    // TODO: Also need to clear tablet_checkpoints_ on remote peers as well, since currently they
    // would never get cleared until a node restart.
    impl_->EraseStreams(creation_state.producer_entries_modified, /*erase_cdc_states=*/false);
  }

  // TODO(1:N): Need to support rollback if we already have an existing stream set up (GH #18817).
  // Currently, we always reset cdc_min_replicated_index to OpId::Max (should be previous value).
  // TODO: Do we need to clean this up - can we just use reset_cdc_min_replicated_index_if_stale?
  for (const auto& entry : creation_state.producer_entries_modified) {
    // Update the term and index for the consumed checkpoint to tablet's LEADER as well as FOLLOWER.
    auto tablet_peer = GetServingTablet(entry.tablet_id);
    if (tablet_peer.ok()) {  // if local
      WARN_NOT_OK(
          (**tablet_peer).set_cdc_min_replicated_index(kOpIdMax.cdc_op_id.index),
          "Unable to update min index for local tablet " + entry.tablet_id);
    }
    WARN_NOT_OK(
        UpdatePeersCdcMinReplicatedIndex(entry.tablet_id, kOpIdMax),
        "Unable to update min index for remote tablet " + entry.tablet_id);
  }
}

void CDCServiceImpl::BootstrapProducer(
    const cdc::BootstrapProducerRequestPB* req, cdc::BootstrapProducerResponsePB* resp,
    rpc::RpcContext context) {
  LOG(INFO) << "Received BootstrapProducer request " << req->ShortDebugString();
  RPC_CHECK_AND_RETURN_ERROR(
      req->table_ids().size() > 0,
      STATUS(InvalidArgument, "Table ID is required to create CDC stream"), resp->mutable_error(),
      CDCErrorPB::INVALID_REQUEST, context);

  // Used to delete streams in case of failure.
  CDCCreationState creation_state;
  auto scope_exit = ScopeExit([this, &creation_state] { RollbackPartialCreate(creation_state); });

  XClusterProducerBootstrap xcluster_producer_bootstrap(
      this, *req, resp, &creation_state, context_.get(), cdc_state_table_.get());
  Status s = xcluster_producer_bootstrap.RunBootstrapProducer();
  RPC_STATUS_RETURN_ERROR(s, resp->mutable_error(), CDCErrorPB::INTERNAL_ERROR, context);

  // Clear these vectors so no changes are reversed by scope_exit since we succeeded.
  creation_state.Clear();
  context.RespondSuccess();
}

void CDCServiceImpl::Shutdown() {
  if (!shutting_down_.Set()) {
    return;
  }
  cdc_state_table_->Shutdown();
  if (update_peers_and_metrics_thread_) {
    update_peers_and_metrics_thread_->Join();
  }
  if (cdc_master_bg_task_thread_) {
    cdc_master_bg_task_thread_->Join();
  }
  rpcs_.Shutdown();
  cdc_state_table_.reset();
  impl_->ClearCaches();
}

Status CDCServiceImpl::CheckStreamActive(
    const TabletStreamInfo& producer_tablet, const int64_t& last_active_time_passed,
    const StreamIdActiveTimeMap* slot_active_times) {
  auto last_active_time = (last_active_time_passed == 0)
                              ? VERIFY_RESULT(GetLastActiveTime(producer_tablet))
                              : last_active_time_passed;

  auto now = GetCurrentTimeMicros();
  int64_t intent_retention_duration =
      static_cast<int64_t>(1000 * FLAGS_cdc_intent_retention_ms);
  if (now < last_active_time + intent_retention_duration) {
    VLOG(1) << "Tablet: " << producer_tablet.ToString()
            << " found in CDCState table/ cache with active time: " << last_active_time
            << " current time:" << now << ", for stream: " << producer_tablet.stream_id;
    return Status::OK();
  }

  last_active_time = VERIFY_RESULT(GetLastActiveTime(producer_tablet, true));
  if (now < last_active_time + intent_retention_duration) {
    VLOG(1) << "Tablet: " << producer_tablet.ToString()
            << " found in CDCState table with active time: " << last_active_time
            << " current time:" << now << ", for stream: " << producer_tablet.stream_id;
    return Status::OK();
  }

  const auto slot_active_time =
      VERIFY_RESULT(GetActiveTimeOfBoundSlot(producer_tablet.stream_id, slot_active_times));
  if (slot_active_time &&
      now < static_cast<int64_t>(*slot_active_time) + intent_retention_duration) {
    VLOG(1) << "Tablet: " << producer_tablet.ToString() << " with active time " << last_active_time
            << " is kept by its slot's active time " << *slot_active_time
            << ", current time: " << now;
    return Status::OK();
  }

  VLOG(1) << "Stream: " << producer_tablet.stream_id
          << ", is expired for tablet: " << producer_tablet.tablet_id
          << ", active time in CDCState table: " << last_active_time << ", current time: " << now;
  return STATUS_FORMAT(
      InternalError, "Stream ID $0 is expired for Tablet ID $1", producer_tablet.stream_id,
      producer_tablet.tablet_id);
}

Status CDCServiceImpl::CheckTabletNotOfInterest(
    const TabletStreamInfo& producer_tablet, int64_t last_active_time_passed, bool deletion_check) {
  // This is applicable only to Consistent Snapshot Streams,
  auto record = VERIFY_RESULT(GetStream(producer_tablet.stream_id));
  if (!record->GetSnapshotOption().has_value() || !record->GetStreamCreationTime().has_value()) {
    return Status::OK();
  }
  // The CheckTabletNotOfInterest rule releases tables that a slot covers but its client doesn't
  // read. A slot bound to a publication covers only the publication's tables. If its client never
  // reads it, the slot expires after cdc_intent_retention_ms (see CheckStreamActive).
  if (record->IsCdcsdkYsqlPublicationsBoundStream()) {
    return Status::OK();
  }

  auto last_active_time = (last_active_time_passed == 0)
                              ? VERIFY_RESULT(GetLastActiveTime(producer_tablet))
                              : last_active_time_passed;
  auto stream_creation_time = *record->GetStreamCreationTime();

  // A tablet is of interest to the stream if:
  // If it has been polled at least once since creation OR
  // if it is a tablet of a dynamic table (a table that was created after the stream is created)
  DCHECK_GE(last_active_time, 0);
  if (last_active_time < 0 || stream_creation_time != static_cast<uint64>(last_active_time)) {
    return Status::OK();
  }

  int64_t limit_flag = FLAGS_cdcsdk_tablet_not_of_interest_timeout_secs;
  auto limit = limit_flag * 1000 * 1000;
  if (deletion_check) {
    // Add a little bit more to the timeout limit to determine if the cdc_state table
    // entry for this producer_tablet can be deleted. This will help avoid race conditions.
    limit += 2*1000*1000;
  }

  auto now = GetCurrentTimeMicros();
  if (now < last_active_time + limit) {
    return Status::OK();
  }

  last_active_time = VERIFY_RESULT(GetLastActiveTime(producer_tablet, true));
  if (last_active_time < 0 || stream_creation_time != static_cast<uint64>(last_active_time)) {
    return Status::OK();
  }
  if (now < last_active_time + limit) {
    return Status::OK();
  }

  VLOG(1) << "Stream: " << producer_tablet.stream_id
          << ", unpolled for too long " << (now - last_active_time) << " mus"
          << ", limit was " << limit << " mus"
          << ", for tablet: " << producer_tablet.tablet_id
          << ", active time in CDCState table: " << last_active_time << ", current time: " << now;
  return STATUS_FORMAT(
      InternalError,
      "Stream ID $0 unpolled for too long for Tablet ID $1", producer_tablet.stream_id,
      producer_tablet.tablet_id);
}

bool CDCServiceImpl::CheckTabletExpiredOrNotOfInterest(
    const TabletStreamInfo& producer_tablet, int64_t last_active_time_passed,
    const StreamIdActiveTimeMap* slot_active_times) {
  auto s = CheckStreamActive(producer_tablet, last_active_time_passed, slot_active_times);
  if (!s.ok()) {
    VLOG(3) << "Tablet: " << producer_tablet.tablet_id
            << " expired for stream: " << producer_tablet.stream_id;
    return true;
  }

  s = CheckTabletNotOfInterest(producer_tablet, last_active_time_passed);
  if (!s.ok()) {
    VLOG(3) << "Tablet: " << producer_tablet.tablet_id
            << " is not of interest for stream: " << producer_tablet.stream_id;
    return true;
  }

  return false;
}

Result<std::optional<uint64_t>> CDCServiceImpl::GetActiveTimeOfBoundSlot(
    const xrepl::StreamId& stream_id, const StreamIdActiveTimeMap* slot_active_times) {
  auto stream_metadata = VERIFY_RESULT(GetStream(stream_id));
  if (!stream_metadata->ExpiresByLatestReadOfSlot()) {
    return std::nullopt;
  }

  if (slot_active_times) {
    const auto* slot_active_time = FindOrNull(*slot_active_times, stream_id);
    return slot_active_time ? std::optional<uint64_t>(*slot_active_time) : std::nullopt;
  }

  auto slot_entry = VERIFY_RESULT(cdc_state_table_->TryFetchEntry(
      {kCDCSDKSlotEntryTabletId, stream_id}, CDCStateTableEntrySelector().IncludeActiveTime()));
  if (!slot_entry) {
    return std::nullopt;
  }
  return slot_entry->active_time;
}

Result<int64_t> CDCServiceImpl::GetLastActiveTime(
    const TabletStreamInfo& producer_tablet, bool ignore_cache) {
  DCHECK(producer_tablet.stream_id && !producer_tablet.tablet_id.empty());

  if (!ignore_cache) {
    auto result = impl_->GetLastActiveTime(producer_tablet);
    if (result) {
      return *result;
    }
  }

  auto entry_opt = VERIFY_RESULT(cdc_state_table_->TryFetchEntry(
      {producer_tablet.tablet_id, producer_tablet.stream_id},
      CDCStateTableEntrySelector().IncludeData()));
  if (!entry_opt) {
    // This could happen when concurrently as this function is running the stream is deleted, in
    // which case we return last active_time as "0".
    return 0;
  }

  if (entry_opt->active_time) {
    auto last_active_time = *entry_opt->active_time;

    VLOG(2) << "Found entry in cdc_state table with active time: " << last_active_time
            << ", for tablet: " << producer_tablet.tablet_id
            << ", and stream: " << producer_tablet.stream_id;
    return last_active_time;
  }

  return GetCurrentTimeMicros();
}

Result<CDCSDKCheckpointPB> CDCServiceImpl::GetLastCheckpointFromCdcState(
    const xrepl::StreamId& stream_id, const TabletId& tablet_id,
    const CDCRequestSource& request_source, const TableId& colocated_table_id,
    const bool ignore_unpolled_tablets) {
  auto entry_opt = VERIFY_RESULT(cdc_state_table_->TryFetchEntry(
      {tablet_id, stream_id, colocated_table_id},
      CDCStateTableEntrySelector().IncludeCheckpoint().IncludeLastReplicationTime().IncludeData()));

  CDCSDKCheckpointPB cdc_sdk_checkpoint_pb;
  if (!entry_opt) {
    LOG(WARNING) << "Did not find any row in the cdc state table for tablet: " << tablet_id
                 << ", stream: " << stream_id << ", colocated_table_id:" << colocated_table_id;
    if (colocated_table_id.empty()) {
      cdc_sdk_checkpoint_pb.set_term(0);
      cdc_sdk_checkpoint_pb.set_index(0);
    } else {
      // In cases of colocated_table_id is true, we need to return OpId::Invalid(), to indicate no
      // row was found.
      cdc_sdk_checkpoint_pb.set_term(-1);
      cdc_sdk_checkpoint_pb.set_index(-1);
    }
    return cdc_sdk_checkpoint_pb;
  }

  const auto& entry = *entry_opt;
  auto& cdc_sdk_op_id = *entry.checkpoint;

  if (ignore_unpolled_tablets && !entry.last_replication_time
        && request_source == CDCRequestSource::CDCSDK) {
    // This would mean the row is un-polled through GetChanges, since the 'kCdcLastReplicationTime'
    // column is null. There is a small window where children tablets after tablet split have a
    // valid checkpoint but they will not have the 'kCdcLastReplicationTime' value set.
    cdc_sdk_checkpoint_pb.set_term(-1);
    cdc_sdk_checkpoint_pb.set_index(-1);
    return cdc_sdk_checkpoint_pb;
  }

  if (entry.cdc_sdk_safe_time) {
    cdc_sdk_checkpoint_pb.set_snapshot_time(*entry.cdc_sdk_safe_time);
  } else {
    cdc_sdk_checkpoint_pb.set_snapshot_time(0);
  }

  // If we do not find the 'kCDCSDKSnapshotKey' key in the 'kCdcData' column, we will infer that
  // the snapshot is completed, and hence we will not populate the snapshot key.
  if (entry.snapshot_key) {
    cdc_sdk_checkpoint_pb.set_key(*entry.snapshot_key);
  }

  cdc_sdk_checkpoint_pb.set_term(cdc_sdk_op_id.term);
  cdc_sdk_checkpoint_pb.set_index(cdc_sdk_op_id.index);

  return cdc_sdk_checkpoint_pb;
}

Result<OpId> CDCServiceImpl::GetLastCheckpoint(
    const TabletStreamInfo& producer_tablet, const CDCRequestSource& request_source,
    const bool ignore_unpolled_tablets) {
  if (!PREDICT_FALSE(FLAGS_TEST_force_get_checkpoint_from_cdc_state)) {
    auto result = impl_->GetLastCheckpoint(producer_tablet);
    if (result) {
      return *result;
    }
  }

  const auto cdc_sdk_checkpoint = VERIFY_RESULT(GetLastCheckpointFromCdcState(
      producer_tablet.stream_id, producer_tablet.tablet_id, request_source,
      "", ignore_unpolled_tablets /* ignore_unpolled_tablets */));
  return OpId(cdc_sdk_checkpoint.term(), cdc_sdk_checkpoint.index());
}

Result<uint64_t> CDCServiceImpl::GetSafeTime(
    const xrepl::StreamId& stream_id, const TabletId& tablet_id) {
  const auto cdc_sdk_checkpoint =
      VERIFY_RESULT(GetLastCheckpointFromCdcState(stream_id, tablet_id, CDCRequestSource::CDCSDK));

  return cdc_sdk_checkpoint.has_snapshot_time() ? cdc_sdk_checkpoint.snapshot_time() : 0;
}

void CDCServiceImpl::UpdateTabletMetrics(
    const GetChangesResponsePB& resp, const TabletStreamInfo& producer_tablet,
    const std::shared_ptr<tablet::TabletPeer>& tablet_peer, const OpId& op_id,
    const StreamMetadata& stream_metadata, int64_t last_readable_index,
    HaveMoreMessages have_more_messages,
    const CDCThroughputMetrics& throughput_metrics, MonoTime start_time) {
  if (stream_metadata.GetSourceType() == XCLUSTER) {
    UpdateTabletXClusterMetrics(resp, producer_tablet, tablet_peer, op_id, last_readable_index,
                                have_more_messages);
  } else if (stream_metadata.IsCdcTableInternalStream()) {
    UpdateTabletCdcTableStreamMetrics(
        resp, producer_tablet, tablet_peer, op_id, last_readable_index, throughput_metrics,
        start_time);
  } else {
    UpdateTabletCDCSDKMetrics(
        resp, producer_tablet, tablet_peer, throughput_metrics,
        stream_metadata.GetReplicationSlotName());
  }
}

void CDCServiceImpl::UpdateTabletXClusterMetrics(
    const GetChangesResponsePB& resp, const TabletStreamInfo& producer_tablet,
    const std::shared_ptr<tablet::TabletPeer>& tablet_peer, const OpId& op_id,
    int64_t last_readable_index, HaveMoreMessages have_more_messages) {
  auto tablet_metric_result =
      GetXClusterTabletMetrics(*tablet_peer.get(), producer_tablet.stream_id);
  if (!tablet_metric_result) {
    LOG_WITH_FUNC(INFO) << "Skipped Updating Tablet metrics for " << producer_tablet.ToString()
                        << ": " << tablet_metric_result.status();
    return;
  }

  GetChangesMetricsInput input{
      .last_read_op_id = OpId::FromPB(resp.checkpoint().op_id()),
      .checkpoint_index = op_id.index,
      .last_readable_index = last_readable_index,
      .last_replicated_micros = static_cast<int64_t>(GetLastReplicatedTime(tablet_peer)),
      .have_more_messages = have_more_messages,
      .record_times = std::nullopt,
      .response_bytes = 0,
  };
  const auto records_size = resp.records_size();
  if (records_size > 0) {
    input.record_times.emplace(
        HybridTime(resp.records(0).time()), HybridTime(resp.records(records_size - 1).time()));
    input.response_bytes = resp.ByteSize();
  }
  UpdateGetChangesTabletMetrics(input, tablet_metric_result->get());
}

void CDCServiceImpl::UpdateTabletCdcTableStreamMetrics(
    const GetChangesResponsePB& resp, const TabletStreamInfo& producer_tablet,
    const std::shared_ptr<tablet::TabletPeer>& tablet_peer, const OpId& op_id,
    int64_t last_readable_index, const CDCThroughputMetrics& throughput_metrics,
    MonoTime start_time) {
  auto tablet_metric_result =
      GetCdcTableStreamTabletMetrics(*tablet_peer.get(), producer_tablet.stream_id);
  if (!tablet_metric_result) {
    LOG_WITH_FUNC(INFO) << "Skipped Updating Tablet metrics for " << producer_tablet.ToString()
                        << ": " << tablet_metric_result.status();
    return;
  }
  auto& tablet_metric = *tablet_metric_result;

  GetChangesMetricsInput input{
      .last_read_op_id = OpId::FromPB(resp.cdc_sdk_checkpoint()),
      .checkpoint_index = op_id.index,
      .last_readable_index = last_readable_index,
      .last_replicated_micros = static_cast<int64_t>(GetLastReplicatedTime(tablet_peer)),
      // An empty response means the poller has caught up, unless the request's max_commit_time
      // held the response back. A CDCSDK response doesn't say whether the WAL has more.
      .have_more_messages = HaveMoreMessages(throughput_metrics.held_by_max_commit_time),
      .record_times = GetCDCSDKRecordTimes(resp),
      .response_bytes = 0,
  };
  if (input.record_times) {
    input.response_bytes = resp.ByteSize();
  }
  UpdateGetChangesTabletMetrics(input, tablet_metric.get());

  tablet_metric->cdc_wal_read_time->Increment(throughput_metrics.wal_read_time.ToMicroseconds());
  tablet_metric->cdc_intent_read_time->Increment(
      throughput_metrics.intent_read_time.ToMicroseconds());
  tablet_metric->cdc_getchanges_total_processing_latency->Increment(
      (MonoTime::Now() - start_time).ToMicroseconds());
}

void CDCServiceImpl::UpdateTabletCDCSDKMetrics(
    const GetChangesResponsePB& resp, const TabletStreamInfo& producer_tablet,
    const std::shared_ptr<tablet::TabletPeer>& tablet_peer,
    const CDCThroughputMetrics& throughput_metrics,
    const std::optional<std::string>& slot_name) {
  auto tablet_metric_result = GetCDCSDKTabletMetrics(
      *tablet_peer.get(), producer_tablet.stream_id, CreateMetricsEntityIfNotFound::kTrue,
      slot_name);
  if (!tablet_metric_result) {
    LOG_WITH_FUNC(INFO) << "Skipped Updating Tablet metrics for " << producer_tablet.ToString()
                        << ": " << tablet_metric_result.status();
    return;
  }
  auto& tablet_metric = tablet_metric_result.get();

  const auto cdc_sdk_proto_records_size = resp.cdc_sdk_proto_records_size();
  tablet_metric->cdcsdk_change_event_count->IncrementBy(throughput_metrics.records_sent);
  tablet_metric->cdcsdk_expiry_time_ms->set_value(FLAGS_cdc_intent_retention_ms);
  if (cdc_sdk_proto_records_size <= 0) {
    auto last_replicated_micros = GetLastReplicatedTime(tablet_peer);
    tablet_metric->cdcsdk_last_sent_physicaltime->set_value(last_replicated_micros);
    tablet_metric->cdcsdk_sent_lag_micros->set_value(0);
    return;
  }

  tablet_metric->cdcsdk_traffic_sent->IncrementBy(throughput_metrics.bytes_sent);
  auto last_record_time = GetCDCSDKLastSendRecordTime(resp);
  auto last_record_micros = last_record_time
                                ? last_record_time.value()
                                : tablet_metric->cdcsdk_last_sent_physicaltime->value();
  auto last_replicated_micros = GetLastReplicatedTime(tablet_peer);
  if (last_record_micros == 0) {
    const auto& last_row = resp.cdc_sdk_proto_records(cdc_sdk_proto_records_size - 1).row_message();
    last_record_micros =
        last_row.has_commit_time()
            ? HybridTime(last_row.commit_time()).GetPhysicalValueMicros()
            : HybridTime(resp.safe_hybrid_time()).GetPhysicalValueMicros();
  }
  tablet_metric->cdcsdk_last_sent_physicaltime->set_value(last_record_micros);
  const int64_t sent_lag_value = last_replicated_micros - last_record_micros;
  tablet_metric->cdcsdk_sent_lag_micros->set_value(sent_lag_value > 0 ? sent_lag_value : 0);
}

bool CDCServiceImpl::IsCDCSDKSnapshotDone(const GetChangesRequestPB& req) {
  if (req.from_cdc_sdk_checkpoint().has_write_id() &&
      req.from_cdc_sdk_checkpoint().write_id() == 0 &&
      req.from_cdc_sdk_checkpoint().key() == kCDCSDKSnapshotDoneKey &&
      req.from_cdc_sdk_checkpoint().snapshot_time() == 0) {
    return true;
  }

  return false;
}

bool CDCServiceImpl::IsCDCSDKSnapshotRequest(const CDCSDKCheckpointPB& req_checkpoint) {
  return req_checkpoint.write_id() == -1;
}

bool CDCServiceImpl::IsCDCSDKSnapshotBootstrapRequest(const CDCSDKCheckpointPB& req_checkpoint) {
  return req_checkpoint.write_id() == -1 && req_checkpoint.key().empty();
}

Result<std::vector<TableId>> CDCServiceImpl::GetStreamableCatalogTables(
    const NamespaceId& namespace_id) {
  std::vector<TableId> table_ids;
  auto pg_database_oid = VERIFY_RESULT(GetPgsqlDatabaseOid(namespace_id));
  table_ids.push_back(GetPgsqlTableId(pg_database_oid, kPgClassTableOid));
  if (FLAGS_ysql_yb_enable_replication_slot_transactional_ddl) {
    for (const auto table_oid : kTxnDdlCatalogTableOids) {
      table_ids.push_back(GetPgsqlTableId(pg_database_oid, table_oid));
    }
  }
  table_ids.push_back(GetPgsqlTableId(pg_database_oid, kPgPublicationRelOid));
  table_ids.push_back(GetPgsqlTableId(kTemplate1Oid, kPgReplicationOriginOid));
  table_ids.push_back(GetPgsqlTableId(pg_database_oid, kPgPublicationOid));
  // As the master's GetCatalogTableIdsPolledByLogicalReplication.
  if (FLAGS_TEST_cdcsdk_enable_cdc_table) {
    AppendCdcTableCatalogTableIds(pg_database_oid, &table_ids);
  }
  return table_ids;
}

Result<bool> CDCServiceImpl::IsStreamableCatalogTable(
    const TableId& table_id, const NamespaceId& namespace_id) {
  auto catalog_tables = VERIFY_RESULT(GetStreamableCatalogTables(namespace_id));
  return std::ranges::find(catalog_tables, table_id) != catalog_tables.end();
}

Status CDCServiceImpl::InsertRowForColocatedTableInCDCStateTable(
    const TabletStreamInfo& producer_tablet, const TableId& colocated_table_id,
    const OpId& commit_op_id, const std::optional<HybridTime>& cdc_sdk_safe_time) {
  DCHECK(
      producer_tablet.stream_id && !producer_tablet.tablet_id.empty() &&
      !colocated_table_id.empty());

  // We will store a string of the format: '<stream_id>_<table_id>' in the cdc_state table under the
  // stream_id column.
  CDCStateTableEntry entry(
      producer_tablet.tablet_id,
      producer_tablet.stream_id, colocated_table_id);
  entry.checkpoint = commit_op_id;
  entry.last_replication_time = 0;
  if (cdc_sdk_safe_time.has_value()) {
    entry.cdc_sdk_safe_time = cdc_sdk_safe_time->ToUint64();
  }
  entry.snapshot_key = "";

  return cdc_state_table_->InsertEntries({entry});
}

Status CDCServiceImpl::UpdateCheckpointAndActiveTime(
    const TabletStreamInfo& producer_tablet, const OpId& sent_op_id, const OpId& commit_op_id,
    uint64_t last_record_hybrid_time, const std::optional<HybridTime>& cdc_sdk_safe_time,
    const CDCRequestSource& request_source, bool force_update, bool is_snapshot,
    const std::string& snapshot_key, const TableId& colocated_table_id, CoarseTimePoint deadline) {
  bool update_cdc_state = impl_->UpdateCheckpoint(producer_tablet, sent_op_id, commit_op_id);
  if (!update_cdc_state && !force_update) {
    return Status::OK();
  }

  // Two tservers can poll the sys catalog tablet for the same internal stream of the CDC table for
  // a while: the one the master has named, and the one it replaced, until a heartbeat tells that
  // one. The checkpoint of the one that is behind must not take the row back. The retention
  // barriers of the tablet only move forward, so the row would then name WAL that can be gone,
  // which a poller that starts from it could not read. The row then also keeps its safe time and
  // last replication time, which go with its checkpoint.
  std::unique_lock<std::mutex> sys_catalog_checkpoint_lock;
  OpId checkpoint = commit_op_id;
  bool keep_stored_checkpoint = false;
  const auto is_cdc_table_internal_stream = [this, &producer_tablet] {
    auto stream = GetStream(producer_tablet.stream_id);
    return stream.ok() && (*stream)->IsCdcTableInternalStream();
  };
  if (FLAGS_TEST_cdcsdk_enable_cdc_table &&
      producer_tablet.tablet_id == master::kSysCatalogTabletId && request_source == CDCSDK &&
      is_cdc_table_internal_stream()) {
    sys_catalog_checkpoint_lock = std::unique_lock(cdc_table_sys_catalog_checkpoint_mutex_);
    // The write has to be over before the lock is released: one that is still in flight could
    // apply after that of a later checkpoint.
    deadline = CoarseTimePoint::max();
    const auto stored = VERIFY_RESULT(cdc_state_table_->TryFetchEntry(
        {producer_tablet.tablet_id, producer_tablet.stream_id},
        CDCStateTableEntrySelector().IncludeCheckpoint()));
    if (stored && stored->checkpoint && *stored->checkpoint > checkpoint) {
      VLOG(1) << "Keeping checkpoint " << *stored->checkpoint << " of the sys catalog tablet for "
              << "stream " << producer_tablet.stream_id << " rather than " << checkpoint;
      checkpoint = *stored->checkpoint;
      keep_stored_checkpoint = true;
    }
  }

  bool update_colocated_snapshot_row =
      is_snapshot && !colocated_table_id.empty() && request_source == CDCSDK;
  // In case of updating the checkpoint during snapshot process of a colocated table, we will first
  // need to update the checkpoint for the colocated table (i.e kCdcStreamId column has
  // streamId_TableId), and then update the active time of the tablet row. In all other cases this
  // we will only have to update a single row.
  DCHECK(producer_tablet.stream_id && !producer_tablet.tablet_id.empty());
  const auto& last_active_time = GetCurrentTimeMicros();

  {
    CDCStateTableKey key(producer_tablet.tablet_id, producer_tablet.stream_id);
    if (update_colocated_snapshot_row) {
      key = CDCStateTableKey(
          producer_tablet.tablet_id, producer_tablet.stream_id, colocated_table_id);
    }
    CDCStateTableEntry entry(std::move(key));
    entry.checkpoint = checkpoint;
    // If we have a last record hybrid time, use that for physical time. If not, it means we're
    // caught up, so the current time. A field left unset keeps its stored value.
    if (!keep_stored_checkpoint) {
      entry.last_replication_time =
          last_record_hybrid_time != 0
              ? HybridTime(last_record_hybrid_time).GetPhysicalValueMicros()
              : GetCurrentTimeMicros();
    }

    if (request_source == CDCSDK) {
      entry.active_time = last_active_time;
      if (cdc_sdk_safe_time.has_value() && !keep_stored_checkpoint) {
        entry.cdc_sdk_safe_time = cdc_sdk_safe_time->ToUint64();
      }

      if (is_snapshot) {
        // The 'GetChanges' call bootstrapping snapshot will have snapshot key empty.
        // In cases of taking snapshot for a colocated table, we will only update the "snapshot_key"
        // in the rows for meant each colocated tableId.
        entry.snapshot_key = snapshot_key;
      }

      std::string safe_time =
          cdc_sdk_safe_time.has_value() ? Format(", safe time: $0", *cdc_sdk_safe_time) : "";
      VLOG(2) << "Updating cdc state table with: checkpoint: " << checkpoint.ToString()
              << ", last active time: " << last_active_time << safe_time
              << ", for tablet: " << producer_tablet.tablet_id
              << ", and stream: " << producer_tablet.stream_id
              << ", last replication time: " << entry.last_replication_time.value_or(0);
    }

    if (producer_tablet.tablet_id != FLAGS_TEST_cdc_tablet_id_to_stall_state_table_updates) {
      if (!is_snapshot) {
        RETURN_NOT_OK(
            cdc_state_table_->UpdateEntries({entry}, false, {"snapshot_key"}, deadline));
      } else {
        RETURN_NOT_OK(cdc_state_table_->UpdateEntries({entry}, false, {}, deadline));
      }
    }
  }

  // If we update the colocated snapshot row, we still need to do one of two things:
  // 1. Update the "safe_time" in the row used for streaming, if the checkpoint is not set
  // 2. Else, Only update the active time on the row used for streaming
  if (update_colocated_snapshot_row) {
    auto checkpoint = VERIFY_RESULT(GetLastCheckpointFromCdcState(
        producer_tablet.stream_id, producer_tablet.tablet_id, CDCRequestSource::CDCSDK));

    if (force_update && checkpoint.term() == 0 && checkpoint.index() == 0) {
      RETURN_NOT_OK(UpdateCheckpointAndActiveTime(
          producer_tablet, sent_op_id, commit_op_id, last_record_hybrid_time, cdc_sdk_safe_time,
          request_source, force_update, is_snapshot, "", "", deadline));
    } else {
      CDCStateTableEntry entry(producer_tablet.tablet_id, producer_tablet.stream_id);
      entry.active_time = last_active_time;
      entry.cdc_sdk_safe_time = checkpoint.has_snapshot_time() ? checkpoint.snapshot_time() : 0;
      RETURN_NOT_OK(
          cdc_state_table_->UpdateEntries({entry}, false, {"snapshot_key"}, deadline));
    }
  }

  return Status::OK();
}

Status CDCServiceImpl::UpdateSnapshotDone(
    const xrepl::StreamId& stream_id,
    const TabletId& tablet_id,
    const TableId& colocated_table_id,
    const CDCSDKCheckpointPB& cdc_sdk_checkpoint) {
  DCHECK(stream_id && !tablet_id.empty());

  auto current_time = GetCurrentTimeMicros();
  {
    CDCStateTableEntry entry(tablet_id, stream_id, colocated_table_id);
    entry.cdc_sdk_safe_time =
        !cdc_sdk_checkpoint.has_snapshot_time() ? 0 : cdc_sdk_checkpoint.snapshot_time();
    entry.active_time = current_time;
    entry.last_replication_time = 0;
    // Insert if row not found, Update if row already exists. Remove snapshot_key from map
    RETURN_NOT_OK(cdc_state_table_->UpsertEntries({entry}, false, {"snapshot_key"}));
  }

  // Also update the active_time in the streaming row.
  if (!colocated_table_id.empty()) {
    CDCStateTableEntry entry(tablet_id, stream_id);
    entry.active_time = current_time;
    entry.cdc_sdk_safe_time = VERIFY_RESULT(GetSafeTime(stream_id, tablet_id));
    RETURN_NOT_OK(cdc_state_table_->UpdateEntries({entry}, false, {"snapshot_key"}));
  }

  return Status::OK();
}

Result<std::shared_ptr<xrepl::XClusterTabletMetrics>> CDCServiceImpl::GetXClusterTabletMetrics(
    const tablet::TabletPeer& tablet_peer, const xrepl::StreamId& stream_id,
    CreateMetricsEntityIfNotFound create) {
  auto adjust_attributes_func = [this,
                                 &stream_id](MetricEntity::AttributeMap& attributes) -> Status {
    if (attributes["table_id"] != kPgSequencesDataTableId) {
      return Status::OK();
    }

    // Note that the below code runs only once per sequences_data
    // stream (per TServer restart), of which there is one per
    // replication group x database pair; this makes the call below to
    // Master affordable.
    //
    // For streams for table sequences_data, we need to get the table
    // ID and namespace from the stream's table ID, which will be a
    // sequences_data alias.
    auto stream_metadata =
        VERIFY_RESULT(GetStream(stream_id, RefreshStreamMapOption::kIfInitiatedState));
    SCHECK(stream_metadata, NotFound, "xCluster stream $0 not found", stream_id);
    std::vector<TableId> table_ids = stream_metadata->GetTableIds();
    SCHECK_EQ(
        table_ids.size(), 1, IllegalState,
        Format("xCluster stream $0 has the wrong number of tables", stream_id));
    const auto& table_id = table_ids[0];
    attributes["table_id"] = table_id;
    const auto namespace_id = VERIFY_RESULT(xcluster::GetReplicationNamespaceBelongsTo(table_id));
    master::GetNamespaceInfoResponsePB namespace_info_resp;
    RETURN_NOT_OK(client()->GetNamespaceInfo(namespace_id, &namespace_info_resp));
    attributes["namespace_name"] = namespace_info_resp.namespace_().name();
    return Status::OK();
  };

  auto result = GetOrCreateXreplTabletMetrics<xrepl::XClusterTabletMetrics>(
      tablet_peer, stream_id, GetXreplMetricsKey(stream_id), METRIC_ENTITY_xcluster,
      metric_registry_, adjust_attributes_func, create);
  return result;
}

Result<std::shared_ptr<xrepl::CDCSDKTabletMetrics>> CDCServiceImpl::GetCDCSDKTabletMetrics(
    const tablet::TabletPeer& tablet_peer, const xrepl::StreamId& stream_id,
    CreateMetricsEntityIfNotFound create, const std::optional<std::string>& slot_name) {
  auto adjust_attributes_func = [](MetricEntity::AttributeMap&) { return Status::OK(); };
  return GetOrCreateXreplTabletMetrics<xrepl::CDCSDKTabletMetrics>(
      tablet_peer, stream_id, GetXreplMetricsKey(stream_id), METRIC_ENTITY_cdcsdk,
      metric_registry_, adjust_attributes_func, create, slot_name);
}

Result<std::shared_ptr<xrepl::CdcTableStreamTabletMetrics>>
CDCServiceImpl::GetCdcTableStreamTabletMetrics(
    const tablet::TabletPeer& tablet_peer, const xrepl::StreamId& stream_id,
    CreateMetricsEntityIfNotFound create) {
  auto adjust_attributes_func = [](MetricEntity::AttributeMap&) { return Status::OK(); };
  return GetOrCreateXreplTabletMetrics<xrepl::CdcTableStreamTabletMetrics>(
      tablet_peer, stream_id, GetCdcTableStreamMetricsKey(stream_id),
      METRIC_ENTITY_cdc_table_stream, metric_registry_, adjust_attributes_func, create);
}

void CDCServiceImpl::RemoveXReplTabletMetrics(
    const xrepl::StreamId& stream_id, std::shared_ptr<tablet::TabletPeer> tablet_peer) {
  if (tablet_peer == nullptr) {
    LOG_WITH_FUNC(WARNING) << "Received null tablet peer pointer.";
    return;
  }
  auto tablet = tablet_peer->shared_tablet_maybe_null();
  if (tablet == nullptr) {
    VLOG_WITH_FUNC(2) << "Could not find tablet for tablet peer: " << tablet_peer->tablet_id();
    return;
  }

  // Removing the metadata still leaves the metric_entity in metric_registry_, but that will be
  // cleaned up as part of RetireOldMetrics(), as the metric_registry_ will be the only ref left.
  VLOG_WITH_FUNC(2) << "Removing xrepl metrics key: " << GetXreplMetricsKey(stream_id)
                    << " for tablet: " << tablet_peer->tablet_id() << " and stream: " << stream_id;
  tablet->RemoveAdditionalMetadata(GetXreplMetricsKey(stream_id));
  tablet->RemoveAdditionalMetadata(GetCdcTableStreamMetricsKey(stream_id));
}

Result<std::shared_ptr<StreamMetadata>> CDCServiceImpl::GetStream(
    const xrepl::StreamId& stream_id, RefreshStreamMapOption opts) {
  std::shared_ptr<StreamMetadata> stream_metadata;
  {
    SharedLock l(mutex_);
    stream_metadata = FindPtrOrNull(stream_metadata_, stream_id);
  }

  if (stream_metadata == nullptr) {
    std::lock_guard l(mutex_);
    stream_metadata =
        LookupOrInsert(&stream_metadata_, stream_id, std::make_shared<StreamMetadata>());
  }

  RETURN_NOT_OK(stream_metadata->InitOrReloadIfNeeded(stream_id, opts, client()));

  return stream_metadata;
}

std::vector<xrepl::StreamTabletStats> CDCServiceImpl::GetAllStreamTabletStats() const {
  std::vector<xrepl::StreamTabletStats> result;
  SharedLock l(mutex_);
  for (const auto& [stream_id, metadata] : stream_metadata_) {
    auto tablet_status = metadata->GetAllStreamTabletStats(stream_id);
    result.insert(
        std::end(result), std::make_move_iterator(std::begin(tablet_status)),
        std::make_move_iterator(std::end(tablet_status)));
  }
  return result;
}

void CDCServiceImpl::RemoveStreamFromCache(const xrepl::StreamId& stream_id) {
  std::lock_guard l(mutex_);
  stream_metadata_.erase(stream_id);
}

Status CDCServiceImpl::CheckTabletValidForStream(const TabletStreamInfo& info) {
  auto result = VERIFY_RESULT(impl_->PreCheckTabletValidForStream(info));
  if (result) {
    return Status::OK();
  }
  // If we don't recognize the tablet_id, populate our full tablet list for this stream.
  // This can happen if we call "GetChanges" on a split tablet. We will initalise the entries for
  // the split tablets in both: tablet_checkpoints_ and cdc_state_metadata_.
  auto tablets = VERIFY_RESULT(GetTablets(info.stream_id, true /* ignore_errors */));

  auto status = impl_->CheckTabletValidForStream(info, tablets);

  if (status.IsInvalidArgument()) {
    // We check and see if tablet split has occured on the tablet.
    for (const auto& tablet : tablets) {
      if (tablet.has_split_parent_tablet_id() &&
          tablet.split_parent_tablet_id() == info.tablet_id) {
        return STATUS_FORMAT(
            TabletSplit, Format("Tablet Split detected on $0 : $1", info.tablet_id, status));
      }
    }
  }

  return status;
}

void CDCServiceImpl::IsBootstrapRequired(
    const IsBootstrapRequiredRequestPB* req,
    IsBootstrapRequiredResponsePB* resp,
    rpc::RpcContext context) {
  RPC_CHECK_AND_RETURN_ERROR(
      req->tablet_ids_size() > 0,
      STATUS(InvalidArgument, "Tablet ID is required to check for replication"),
      resp->mutable_error(), CDCErrorPB::INVALID_REQUEST, context);

  for (auto& tablet_id : req->tablet_ids()) {
    auto tablet_peer = context_->LookupTablet(tablet_id);

    RPC_CHECK_AND_RETURN_ERROR(
        tablet_peer && tablet_peer->IsLeaderAndReady(),
        STATUS(LeaderNotReadyToServe, "Not ready to serve"), resp->mutable_error(),
        CDCErrorPB::LEADER_NOT_READY, context);
    std::shared_ptr<xrepl::XClusterTabletMetrics> tablet_metric = nullptr;

    OpId op_id = OpId::Invalid();
    if (req->has_stream_id() && !req->stream_id().empty()) {
      auto stream_id = RPC_VERIFY_STRING_TO_STREAM_ID(req->stream_id());
      // Check that requested tablet_id is part of the CDC stream.
      TabletStreamInfo producer_tablet = {.stream_id = stream_id, .tablet_id = tablet_id};
      RPC_STATUS_RETURN_ERROR(
          CheckTabletValidForStream(producer_tablet), resp->mutable_error(),
          CDCErrorPB::INVALID_REQUEST, context);

      op_id = RPC_VERIFY_RESULT(
          GetLastCheckpoint(producer_tablet, CDCRequestSource::XCLUSTER), resp->mutable_error(),
          CDCErrorPB::INTERNAL_ERROR, context);

      auto tablet_metric_result = GetXClusterTabletMetrics(*tablet_peer.get(), stream_id);
      if (tablet_metric_result) {
        tablet_metric = tablet_metric_result.get();
      }
    }

    auto is_bootstrap_required = RPC_VERIFY_RESULT(
        IsBootstrapRequiredForTablet(tablet_peer, op_id, context.GetClientDeadline()),
        resp->mutable_error(), CDCErrorPB::INTERNAL_ERROR, context);

    if (is_bootstrap_required) {
      resp->set_bootstrap_required(true);

      if (!tablet_metric) {
        // If we don't have a metrics, return immediately.
        break;
      }
    }

    if (tablet_metric) {
      // TODO: Computing this on producer side is expensive. Replace this producer side metric with
      // consumer side APIs or metrics.
      tablet_metric->is_bootstrap_required->set_value(is_bootstrap_required ? true : false);
    }
  }
  context.RespondSuccess();
}

Status CDCServiceImpl::UpdateChildrenTabletsOnSplitOpForCDCSDK(const TabletStreamInfo& info) {
  auto tablets = VERIFY_RESULT(GetTablets(info.stream_id, true /* ignore_errors */));

  // Initializing the children to 0.0 to prevent garbage collection on them.
  const OpId& children_op_id = OpId();

  std::array<TabletId, 2> children;
  uint found_children = 0;
  for (auto const& tablet : tablets) {
    if (tablet.has_split_parent_tablet_id() && tablet.split_parent_tablet_id() == info.tablet_id) {
      children[found_children] = tablet.tablet_id();
      found_children += 1;

      if (found_children == 2) {
        break;
      }
    }
  }

  if (FLAGS_TEST_cdcsdk_enable_cdc_table) {
    // A CDC table poller keeps polling a tablet while it is split, and can get here before the
    // tablet list from the master has the children. The poller tries again.
    SCHECK_EQ(
        found_children, 2U, TryAgain,
        Format("The split children of tablet $0 are not known yet", info.tablet_id));
  }
  RSTATUS_DCHECK(
      found_children == 2, InternalError,
      Format("Could not find the two split children for tablet: $0", info.tablet_id));

  RETURN_NOT_OK_SET_CODE(
      impl_->AddEntriesForChildrenTabletsOnSplitOp(info, children, children_op_id),
      CDCError(CDCErrorPB::INTERNAL_ERROR));
  VLOG(1) << "Added entries for children tablets: " << children[0] << " and "
          << children[1] << ", of parent tablet: " << info.tablet_id
          << ", to 'cdc_state_metadata_' and 'tablet_checkpoints_'";

  return Status::OK();
}

Status CDCServiceImpl::UpdateChildrenTabletsOnSplitOpForXCluster(
    const TabletStreamInfo& producer_tablet, const consensus::ReplicateMsg& split_op_msg) {
  const auto children_tablets = GetSplitChildTabletIds(split_op_msg.split_request());

  // First check if the children tablet entries exist yet in cdc_state.
  for (const auto& child_tablet_id : children_tablets) {
    auto entry_opt = VERIFY_RESULT(cdc_state_table_->TryFetchEntry(
        {child_tablet_id, producer_tablet.stream_id},
        CDCStateTableEntrySelector().IncludeCheckpoint()));
    if (!entry_opt) {
      return STATUS_FORMAT(
          NotFound,
          "Did not find a row in the cdc_state table for parent tablet: $0, child tablet: $1 and "
          "stream: $2",
          producer_tablet.tablet_id, child_tablet_id, producer_tablet.stream_id);
    }
  }

  // Force an update of parent tablet checkpoint/timestamp to ensure that there it gets updated at
  // least once (otherwise, we may have a situation where consecutive splits occur within the
  // cdc_state table update window, and we wouldn't update the tablet's row with non-null values).
  impl_->ForceCdcStateUpdate(producer_tablet);

  std::vector<CDCStateTableEntry> entries;
  // If we found both entries then lets update their checkpoints to this split_op's op id, to
  // ensure that we continue replicating from where we left off.
  for (const auto& child_tablet : children_tablets) {
    CDCStateTableEntry entry(child_tablet, producer_tablet.stream_id);
    // No need to update the timestamp here as we haven't started replicating the child yet.
    entry.checkpoint = OpId(split_op_msg.id().term(), split_op_msg.id().index());
    LOG(INFO) << "Updating cdc_state entry for split child tablet: " << entry.ToString();
    entries.push_back(std::move(entry));
  }
  return cdc_state_table_->UpdateEntries(entries);
}

void CDCServiceImpl::CheckReplicationDrain(
    const CheckReplicationDrainRequestPB* req,
    CheckReplicationDrainResponsePB* resp,
    rpc::RpcContext context) {
  RPC_CHECK_AND_RETURN_ERROR(
      req->stream_info_size() > 0,
      STATUS(
          InvalidArgument,
          "At least one (stream ID, tablet ID) pair required to check "
          "for replication drain"),
      resp->mutable_error(), CDCErrorPB::INVALID_REQUEST, context);
  RPC_CHECK_AND_RETURN_ERROR(
      req->has_target_time(),
      STATUS(InvalidArgument, "target_time is required to check for replication drain"),
      resp->mutable_error(), CDCErrorPB::INVALID_REQUEST, context);

  std::vector<std::pair<xrepl::StreamId, TabletId>> stream_tablet_to_check;
  stream_tablet_to_check.reserve(req->stream_info_size());
  for (const auto& stream_info : req->stream_info()) {
    auto stream_id = RPC_VERIFY_STRING_TO_STREAM_ID(stream_info.stream_id());
    stream_tablet_to_check.emplace_back(stream_id, stream_info.tablet_id());
  }

  // Rate limiting.
  int num_retry = 0;
  auto sleep_while_unfinished = [&]() {
    if ((++num_retry) >= FLAGS_wait_replication_drain_tserver_max_retry ||
        stream_tablet_to_check.empty()) {
      return false;
    }
    SleepFor(MonoDelta::FromMilliseconds(
        FLAGS_wait_replication_drain_tserver_retry_interval_ms));
    return true;
  };

  do {
    // (stream ID, tablet ID) pairs to keep checking in the next iteration.
    std::vector<std::pair<xrepl::StreamId, TabletId>> unfinished_stream_tablet;
    for (const auto& [stream_id, tablet_id] : stream_tablet_to_check) {
      auto tablet_peer = context_->LookupTablet(tablet_id);
      if (!tablet_peer || !tablet_peer->IsLeaderAndReady()) {
        LOG_WITH_FUNC(INFO) << "Not the leader for tablet " << tablet_id << ". Skipping.";
        continue;
      }

      TabletStreamInfo producer_tablet = {.stream_id = stream_id, .tablet_id = tablet_id};
      auto s = CheckTabletValidForStream(producer_tablet);
      if (!s.ok()) {
        LOG_WITH_FUNC(WARNING) << "Tablet not valid for stream: " << s << ". Skipping.";
        continue;
      }

      auto tablet_metric = RPC_VERIFY_RESULT(
          GetXClusterTabletMetrics(*tablet_peer.get(), producer_tablet.stream_id),
          resp->mutable_error(), CDCErrorPB::INTERNAL_ERROR, context);
      if (!tablet_metric->last_getchanges_time->value()) {
        LOG_WITH_FUNC(INFO) << "GetChanges never received: " << producer_tablet.ToString();
        unfinished_stream_tablet.emplace_back(stream_id, tablet_id);
        continue;
      }

      // Check if the consumer is caught-up to the user-specified timestamp.
      auto last_caughtup_time = tablet_metric->last_caughtup_physicaltime->value();
      if (req->target_time() <= last_caughtup_time) {
        auto drained_stream_info = resp->add_drained_stream_info();
        drained_stream_info->set_stream_id(stream_id.ToString());
        drained_stream_info->set_tablet_id(tablet_id);
      } else {
        unfinished_stream_tablet.emplace_back(stream_id, tablet_id);
      }
    }
    stream_tablet_to_check.swap(unfinished_stream_tablet);
  } while (sleep_while_unfinished());

  context.RespondSuccess();
}

void CDCServiceImpl::AddTabletCheckpoint(
    OpId op_id, const xrepl::StreamId& stream_id, const TabletId& tablet_id) {
  impl_->AddTabletCheckpoint(op_id, stream_id, tablet_id);
}

bool CDCServiceImpl::ValidateAutoFlagsConfigVersion(
    const GetChangesRequestPB& req, GetChangesResponsePB& resp, rpc::RpcContext& context) {
  if (!FLAGS_enable_xcluster_auto_flag_validation || !req.has_auto_flags_config_version()) {
    return true;
  }

  const auto get_auto_flags_version_result = context_->GetAutoFlagsConfigVersion();

  if (!get_auto_flags_version_result) {
    SetupErrorAndRespond(
        resp.mutable_error(), get_auto_flags_version_result.status(), CDCErrorPB::INTERNAL_ERROR,
        &context);
    return false;
  }
  const auto local_auto_flags_config_version = *get_auto_flags_version_result;

  if (local_auto_flags_config_version == req.auto_flags_config_version()) {
    return true;
  }

  resp.set_auto_flags_config_version(local_auto_flags_config_version);
  SetupErrorAndRespond(
      resp.mutable_error(),
      STATUS_FORMAT(
          InvalidArgument, "AutoFlags config version mismatch. Expected: $0, Actual: $1",
          req.auto_flags_config_version(), local_auto_flags_config_version),
      CDCErrorPB::AUTO_FLAGS_CONFIG_VERSION_MISMATCH, &context);
  return false;
}

Result<tablet::TabletPeerPtr> CDCServiceImpl::GetServingTablet(const TabletId& tablet_id) const {
  return context_->GetServingTablet(tablet_id);
}

Status CDCServiceImpl::PersistActivePidInSlotEntry(
    const CDCSDKVirtualWAL& virtual_wal, uint64_t active_pid) {
  cdc::CDCStateTableEntry entry(kCDCSDKSlotEntryTabletId, virtual_wal.GetStreamId());
  entry.active_pid = active_pid;
  entry.vwal_instance_id = virtual_wal.GetInstanceId();
  RETURN_NOT_OK(cdc_state_table_->UpdateEntries({entry}));
  return Status::OK();
}

Status CDCServiceImpl::ResetActivePidInSlotEntry(const CDCSDKVirtualWAL& virtual_wal) {
  cdc::CDCStateTableEntry entry(kCDCSDKSlotEntryTabletId, virtual_wal.GetStreamId());
  entry.active_pid = 0;
  entry.vwal_instance_id = "";
  return cdc_state_table_->UpdateEntriesIfDataEntriesEqual(
      {entry}, {{kCDCSDKVWALInstanceId, virtual_wal.GetInstanceId()}});
}

void CDCServiceImpl::GetLagMetrics(
    const GetLagMetricsRequestPB* req, GetLagMetricsResponsePB* resp, rpc::RpcContext context) {
  auto stream_id = RPC_VERIFY_STRING_TO_STREAM_ID(req->stream_id());
  std::shared_ptr<CDCSDKVirtualWAL> virtual_wal;
  {
    std::lock_guard l(mutex_);
    if (session_virtual_wal_.empty() ||
        session_virtual_wal_.find(stream_to_session_[stream_id]) ==
            session_virtual_wal_.end()) {
      resp->set_lag_metric(-1);
      context.RespondSuccess();
      return;
    }
    virtual_wal = session_virtual_wal_[stream_to_session_[stream_id]];
  }
  auto tablet_ids = virtual_wal->GetTabletIdsFromVirtualWAL();
  tablet::TabletPeerPtr tablet_peer = nullptr;
  for (auto& tablet_id : tablet_ids) {
    tablet_peer = context_->LookupTablet(tablet_id);
    if (tablet_peer) {
      break;
    }
  }

  if (!tablet_peer) {
    resp->set_lag_metric(-1);
    context.RespondSuccess();
    return;
  }

  auto tablet = tablet_peer->shared_tablet_maybe_null();
  if (!tablet) {
    resp->set_lag_metric(-1);
    context.RespondSuccess();
    return;
  }
  const auto key = GetXreplMetricsKey(stream_id);

  auto metrics_raw = tablet->GetAdditionalMetadata(key);
  if (!metrics_raw) {
    resp->set_lag_metric(-1);
    context.RespondSuccess();
    return;
  }

  auto lag_metric_value = std::static_pointer_cast<xrepl::CDCSDKTabletMetrics>(metrics_raw)
                              .get()->cdcsdk_flush_lag->value();
  resp->set_lag_metric(lag_metric_value);
  context.RespondSuccess();
}

void CDCServiceImpl::InitVirtualWALForCDC(
    const InitVirtualWALForCDCRequestPB* req, InitVirtualWALForCDCResponsePB* resp,
    rpc::RpcContext context) {
  if (!CheckOnline(req, resp, &context)) {
    return;
  }

  LOG(INFO) << "Received InitVirtualWALForCDC request: " << req->ShortDebugString();

  RPC_CHECK_AND_RETURN_ERROR(
      req->has_session_id(),
      STATUS(InvalidArgument, "Session ID is required to initialise VirtualWAL"),
      resp->mutable_error(), CDCErrorPB::INVALID_REQUEST, context);

  RPC_CHECK_AND_RETURN_ERROR(
      req->has_stream_id(),
      STATUS(InvalidArgument, "Stream ID is required to initialise VirtualWAL"),
      resp->mutable_error(), CDCErrorPB::INVALID_REQUEST, context);

  auto session_id = req->session_id();
  auto stream_id = RPC_VERIFY_STRING_TO_STREAM_ID(req->stream_id());
  std::shared_ptr<CDCSDKVirtualWAL> virtual_wal;

  // Ensure that stream metadata is populated with the newly created stream_id and
  // it is present in the tserver cache.
  auto stream_metadata_result = GetStream(stream_id, RefreshStreamMapOption::kAlways);

  RPC_CHECK_AND_RETURN_ERROR(
      stream_metadata_result.ok(),
      STATUS_FORMAT(NotFound, "Stream metadata not found for stream id $0", stream_id),
      resp->mutable_error(), CDCErrorPB::INTERNAL_ERROR, context);

  // The CDC table pollers call GetChanges on the stream of the slot and own its checkpoints. A
  // virtual WAL polling the same stream would overwrite them.
  RPC_CHECK_AND_RETURN_ERROR(
      !FLAGS_TEST_cdcsdk_enable_cdc_table || stream_metadata_result->get()->IsNotificationSlot(),
      STATUS(
          NotSupported,
          "Replication slots cannot be consumed while TEST_cdcsdk_enable_cdc_table is set"),
      resp->mutable_error(), CDCErrorPB::INVALID_REQUEST, context);

  auto lsn_type = stream_metadata_result->get()->GetReplicationSlotLsnType().value_or(
      ReplicationSlotLsnType_SEQUENCE);

  uint64_t consistent_snapshot_time = HybridTime::kInvalid.ToUint64();
  std::unique_ptr<ReplicationSlotHashRange> slot_hash_range = nullptr;
  if (FLAGS_ysql_yb_enable_consistent_replication_from_hash_range) {
    RPC_CHECK_AND_RETURN_ERROR(
        stream_metadata_result->get()->GetConsistentSnapshotTime().has_value(),
        STATUS_FORMAT(NotFound, "Consistent snapshot time not found for stream id $0", stream_id),
        resp->mutable_error(), CDCErrorPB::INTERNAL_ERROR, context);

    consistent_snapshot_time = stream_metadata_result->get()->GetConsistentSnapshotTime().value();

    if (req->has_slot_hash_range()) {
      RPC_CHECK_AND_RETURN_ERROR(
          req->slot_hash_range().has_start_range() && req->slot_hash_range().has_end_range(),
          STATUS_FORMAT(
              IllegalState, "Invalid hash ranges for stream: $0, session_id: $1", stream_id,
              session_id),
          resp->mutable_error(), CDCErrorPB::INVALID_REQUEST, context);
      slot_hash_range = std::make_unique<ReplicationSlotHashRange>(
          req->slot_hash_range().start_range(), req->slot_hash_range().end_range());
    }
  }

  // Get an exclusive lock to prevent multiple threads from creating VirtualWAL instance for the
  // same session_id.
  {
    std::lock_guard l(mutex_);
    RPC_CHECK_AND_RETURN_ERROR(
        !session_virtual_wal_.contains(session_id),
        STATUS_FORMAT(
            AlreadyPresent, "Virtual WAL instance already exists for the session_id: $0",
            session_id),
        resp->mutable_error(), CDCErrorPB::INVALID_REQUEST, context);

    RPC_CHECK_AND_RETURN_ERROR(
        session_virtual_wal_.size() < FLAGS_cdc_max_virtual_wal_per_tserver,
        STATUS_FORMAT(
            InternalError,
            "Failed to create VirtualWAL for stream: $0 & session_id: $1 as max capacity reached "
            "for VirtualWAL "
            "on tserver",
            stream_id, session_id),
        resp->mutable_error(), CDCErrorPB::INTERNAL_ERROR, context);

    virtual_wal = std::make_shared<CDCSDKVirtualWAL>(
        this, stream_id, session_id, lsn_type, consistent_snapshot_time);
    session_virtual_wal_[session_id] = virtual_wal;
    stream_to_session_[stream_id] = session_id;
  }

  Status curr_status = PersistActivePidInSlotEntry(*virtual_wal, req->active_pid());
  RPC_CHECK_AND_RETURN_ERROR(
    curr_status.ok(),
    STATUS_FORMAT(InternalError, "Failed to populate active_pid for stream: $0", stream_id),
    resp->mutable_error(), CDCErrorPB::INTERNAL_ERROR, context);

  std::unordered_set<TableId> table_list;
  for (const auto& table_id : req->table_id()) {
    table_list.insert(table_id);
  }

  bool pub_all_tables = false;
  std::unordered_set<uint32_t> publications_list;
  if (FLAGS_ysql_yb_enable_implicit_dynamic_tables_logical_replication) {
    for (const auto& publication : req->publication_oid()) {
      publications_list.insert(publication);
    }

    if (req->has_pub_all_tables()) {
      pub_all_tables = req->pub_all_tables();
    }
  }

  std::unordered_map<uint32_t, uint32_t> oid_to_relfilenode;
  if (FLAGS_enable_table_rewrite_for_cdcsdk_table) {
    for (const auto& e : req->oid_to_relfilenode()) {
      oid_to_relfilenode.emplace(e.first, e.second);
    }
  }

  // If cdc_enable_local_rpc_in_virtual_wal is enabled, pass empty HostPort so that local
  // short-circuit is used in the RPC framework. See call_local_service_ in Proxy::DoAsyncRequest
  // for more details.
  // TODO(#20946): Remove the HostPort parameter once we don't need the fallback to remote call.
  HostPort hostport;
  if (!FLAGS_cdc_enable_local_rpc_in_virtual_wal) {
    hostport = RPC_VERIFY_RESULT(
        context_->GetDesiredHostPortForLocal(), resp->mutable_error(),
        CDCErrorPB::INTERNAL_ERROR, context);
  }

  Status s = virtual_wal->InitVirtualWALInternal(
      table_list, oid_to_relfilenode, hostport, GetDeadline(context, client()),
      std::move(slot_hash_range), publications_list, pub_all_tables);
  if (!s.ok()) {
    {
      std::lock_guard l(mutex_);
      auto stream_it = stream_to_session_.find(stream_id);
      if (stream_it != stream_to_session_.end() && stream_it->second == session_id) {
        stream_to_session_.erase(stream_it);
      }
      session_virtual_wal_.erase(session_id);
    }

    if (!ResetActivePidInSlotEntry(*virtual_wal).ok()) {
      VLOG(2) << "Failed to reset active_pid for stream_id: " << stream_id;
    }

    std::string error_msg = Format(
        "VirtualWAL initialisation failed for stream_id: $0 & session_id: $1", stream_id,
        session_id);
    LOG(WARNING) << s.CloneAndPrepend(error_msg);
    RPC_STATUS_RETURN_ERROR(
        s.CloneAndPrepend(error_msg), resp->mutable_error(), CDCErrorPB::INTERNAL_ERROR, context);
    return;
  }

  LOG(INFO) << "VirtualWAL instance successfully created for stream_id: " << stream_id
            << " with session_id: " << session_id;
  context.RespondSuccess();
}

void CDCServiceImpl::GetConsistentChanges(
    const GetConsistentChangesRequestPB* req, GetConsistentChangesResponsePB* resp,
    RpcContext context) {
  if (!CheckOnline(req, resp, &context)) {
    return;
  }

  YB_LOG_EVERY_N_SECS_OR_VLOG(INFO, 300, 1)
      << "Received GetConsistentChanges request: " << req->ShortDebugString();

  RPC_CHECK_AND_RETURN_ERROR(
      req->has_session_id(),
      STATUS(InvalidArgument, "Session ID is required for GetConsistentChanges"),
      resp->mutable_error(), CDCErrorPB::INVALID_REQUEST, context);

  RPC_CHECK_AND_RETURN_ERROR(
      req->has_stream_id(), STATUS(InvalidArgument, "Stream ID is required for GetChanges"),
      resp->mutable_error(), CDCErrorPB::INVALID_REQUEST, context);

  auto session_id = req->session_id();
  std::shared_ptr<CDCSDKVirtualWAL> virtual_wal;
  {
    SharedLock l(mutex_);
    RPC_CHECK_AND_RETURN_ERROR(
        session_virtual_wal_.contains(session_id),
        STATUS_FORMAT(
            NotFound, "Virtual WAL instance not found for the session_id: $0", session_id),
        resp->mutable_error(), CDCErrorPB::INTERNAL_ERROR, context);

    virtual_wal = session_virtual_wal_[session_id];
  }

  auto stream_id = RPC_VERIFY_STRING_TO_STREAM_ID(req->stream_id());

  // If cdc_enable_local_rpc_in_virtual_wal is enabled, pass empty HostPort so that local
  // short-circuit is used in the RPC framework. See call_local_service_ in Proxy::DoAsyncRequest
  // for more details.
  // TODO(#20946): Remove the HostPort parameter once we don't need the fallback to remote call.
  HostPort hostport;
  if (!FLAGS_cdc_enable_local_rpc_in_virtual_wal) {
    hostport = RPC_VERIFY_RESULT(
        context_->GetDesiredHostPortForLocal(), resp->mutable_error(),
        CDCErrorPB::INTERNAL_ERROR, context);
  }

  Status s =
      virtual_wal->GetConsistentChangesInternal(resp, hostport, GetDeadline(context, client()));
  if (!s.ok()) {
    std::string msg =
        Format("GetConsistentChanges failed for stream_id: $0 with error: $1", stream_id, s);
    if (!s.IsTryAgain()) {
      LOG(WARNING) << msg;
      RPC_STATUS_RETURN_ERROR(s, resp->mutable_error(), CDCErrorPB::INTERNAL_ERROR, context);
    } else {
      YB_LOG_EVERY_N_SECS(WARNING, 300) << msg;
    }
  }

  context.RespondSuccess();
}

void CDCServiceImpl::DestroyVirtualWALForCDC(
    const DestroyVirtualWALForCDCRequestPB* req, DestroyVirtualWALForCDCResponsePB* resp,
    rpc::RpcContext context) {
  if (!CheckOnline(req, resp, &context)) {
    return;
  }

  LOG_WITH_FUNC(INFO) << "Received DestroyVirtualWALForCDC request: " << req->ShortDebugString();

  if (FLAGS_TEST_cdc_force_destroy_virtual_wal_failure) {
    LOG(WARNING)
        << "Returning error response since FLAGS_TEST_cdc_force_destroy_virtual_wal_failure. "
           "This should only happen in TEST environment.";
    SetupErrorAndRespond(
        resp->mutable_error(),
        STATUS(Aborted, "Test flag FLAGS_TEST_cdc_force_destroy_virtual_wal_failure is true"),
        CDCErrorPB::NOT_RUNNING, &context);
    return;
  }

  RPC_CHECK_AND_RETURN_ERROR(
      req->has_session_id(),
      STATUS(
          InvalidArgument,
          "Session ID is required to destroy the corresponding Virtual WAL instance"),
      resp->mutable_error(), CDCErrorPB::INVALID_REQUEST, context);

  auto session_id = req->session_id();

  // Get an exclusive lock to prevent multiple threads from trying to delete the same VirtualWAL
  // instance.
  std::shared_ptr<CDCSDKVirtualWAL> virtual_wal;
  {
    std::lock_guard l(mutex_);
    RPC_CHECK_AND_RETURN_ERROR(
        session_virtual_wal_.contains(session_id),
        STATUS_FORMAT(
            NotFound, "Virtual WAL instance not found for the session_id: $0", session_id),
        resp->mutable_error(), CDCErrorPB::INVALID_REQUEST, context);
    virtual_wal = session_virtual_wal_[session_id];
    // A later VirtualWAL of the stream replaces this one in stream_to_session_.
    auto stream_it = stream_to_session_.find(virtual_wal->GetStreamId());
    if (stream_it != stream_to_session_.end() && stream_it->second == session_id) {
      stream_to_session_.erase(stream_it);
    }
    session_virtual_wal_.erase(session_id);
  }

  // mutex_ is a spinlock, so the blocking cdc_state write must stay outside of it. During tserver
  // shutdown that write retries until client RPCs are aborted, and the heartbeat thread spinning
  // on mutex_ would keep TabletServer::Shutdown from ever reaching that abort.
  if (!ResetActivePidInSlotEntry(*virtual_wal).ok()) {
    VLOG(2) << "Failed to reset active_pid for stream_id: " << virtual_wal->GetStreamId();
  }

  LOG_WITH_FUNC(INFO) << "VirtualWAL instance successfully deleted for session_id: " << session_id;
  context.RespondSuccess();
}

void CDCServiceImpl::DestroyVirtualWALBatchForCDC(
    const std::vector<uint64_t>& expired_session_ids) {
  // Return early without acquiring the mutex_ in case the walsender consumption feature is disabled
  // or there are no sessions to be cleaned up.
  if (!FLAGS_ysql_yb_enable_replication_slot_consumption || expired_session_ids.empty()) {
    return;
  }

  VLOG_WITH_FUNC(2) << "Received expired session ids: " << AsString(expired_session_ids)
                    << " for virtual WAL batch cleanup";

  std::vector<std::shared_ptr<CDCSDKVirtualWAL>> virtual_wals;
  {
    std::lock_guard l(mutex_);
    for (auto it = expired_session_ids.begin(); it != expired_session_ids.end(); ++it) {
      if (!session_virtual_wal_.contains(*it)) {
        VLOG_WITH_FUNC(2) << "Session id: " << *it
                          << " does not have a virtual WAL associated with it";
        continue;
      }
      const auto& virtual_wal = session_virtual_wal_[*it];
      const auto stream_id = virtual_wal->GetStreamId();
      LOG_WITH_FUNC(INFO) << "Received DestroyVirtualWALBatchForCDC request for session_id: " << *it
                          << " and stream_id: " << stream_id;
      virtual_wals.push_back(virtual_wal);
      // A later VirtualWAL of the stream replaces this one in stream_to_session_.
      auto stream_it = stream_to_session_.find(stream_id);
      if (stream_it != stream_to_session_.end() && stream_it->second == *it) {
        stream_to_session_.erase(stream_it);
      }
      if (session_virtual_wal_.erase(*it)) {
        LOG_WITH_FUNC(INFO) << "VirtualWAL instance successfully deleted for session_id: " << *it;
      }
    }
  }

  // Persist outside mutex_, see DestroyVirtualWALForCDC.
  for (const auto& virtual_wal : virtual_wals) {
    if (!ResetActivePidInSlotEntry(*virtual_wal).ok()) {
      VLOG(2) << "Failed to reset active_pid for stream_id: " << virtual_wal->GetStreamId();
    }
  }
}

Status CDCServiceImpl::PublishCdcTableSlotMetrics(const CDCStateTableEntry& slot_entry) {
  const auto& stream_id = slot_entry.key.stream_id;
  std::shared_ptr<xrepl::CdcTableSlotMetrics> metrics;
  {
    std::lock_guard l(cdc_table_slot_metrics_mutex_);
    metrics = FindPtrOrNull(cdc_table_slot_metrics_, stream_id);
  }
  if (!metrics) {
    const auto stream = VERIFY_RESULT(GetStream(stream_id));
    master::GetNamespaceInfoResponsePB namespace_info;
    RETURN_NOT_OK(client()->GetNamespaceInfo(stream->GetNamespaceId(), &namespace_info));
    MetricEntity::AttributeMap attrs;
    attrs["namespace_name"] = namespace_info.namespace_().name();
    attrs["stream_id"] = stream_id.ToString();
    if (auto slot_name = stream->GetReplicationSlotName()) {
      attrs["slot_name"] = *slot_name;
    }
    // The id that a (stream, tablet) of the virtual WAL would have with the tablet of the slot's
    // entry, which no real tablet has.
    auto entity = METRIC_ENTITY_cdcsdk.Instantiate(
        metric_registry_, Format("$0:$1", stream_id, kCDCSDKSlotEntryTabletId), attrs);
    std::lock_guard l(cdc_table_slot_metrics_mutex_);
    metrics = cdc_table_slot_metrics_
                  .try_emplace(stream_id, std::make_shared<xrepl::CdcTableSlotMetrics>(entity))
                  .first->second;
  }

  const auto now_micros = static_cast<int64_t>(GetCurrentTimeMicros());
  const auto lag_since = [now_micros](uint64_t hybrid_time) {
    return std::max<int64_t>(
        0, now_micros - static_cast<int64_t>(HybridTime(hybrid_time).GetPhysicalValueMicros()));
  };
  if (slot_entry.slot_last_sent_time) {
    metrics->cdcsdk_sent_lag_micros->set_value(lag_since(*slot_entry.slot_last_sent_time));
  }
  if (slot_entry.record_id_commit_time) {
    metrics->cdcsdk_flush_lag->set_value(lag_since(*slot_entry.record_id_commit_time));
  }
  // The entity can be older than this object: it stays registered for a while after a walsender
  // moved away, and has its counters when the walsender comes back.
  const auto raise_to = [](const scoped_refptr<Counter>& counter, uint64_t total) {
    const auto current = static_cast<uint64_t>(counter->value());
    if (total > current) {
      counter->IncrementBy(total - current);
    }
  };
  raise_to(metrics->cdcsdk_change_event_count, slot_entry.slot_change_event_count.value_or(0));
  raise_to(metrics->cdcsdk_traffic_sent, slot_entry.slot_traffic_sent.value_or(0));
  return Status::OK();
}

void CDCServiceImpl::UpdateCdcTableSlotMetrics(
    const std::vector<CDCStateTableEntry>& slot_entries) {
  std::unordered_set<xrepl::StreamId> hosted_here;
  for (const auto& entry : slot_entries) {
    if (entry.slot_host_tserver != context_->permanent_uuid()) {
      continue;
    }
    hosted_here.insert(entry.key.stream_id);
    WARN_NOT_OK(
        PublishCdcTableSlotMetrics(entry),
        Format("Could not publish the metrics of slot $0", entry.key.stream_id));
  }
  std::lock_guard l(cdc_table_slot_metrics_mutex_);
  std::erase_if(cdc_table_slot_metrics_, [&hosted_here](const auto& stream_and_metrics) {
    return !hosted_here.contains(stream_and_metrics.first);
  });
}

std::shared_ptr<xrepl::CdcTableSlotMetrics> CDCServiceImpl::TEST_GetCdcTableSlotMetrics(
    const xrepl::StreamId& stream_id) {
  std::lock_guard l(cdc_table_slot_metrics_mutex_);
  return FindPtrOrNull(cdc_table_slot_metrics_, stream_id);
}

void CDCServiceImpl::ReportCdcTableSlotStats(
    const ReportCdcTableSlotStatsRequestPB* req, ReportCdcTableSlotStatsResponsePB* resp,
    rpc::RpcContext context) {
  if (!CheckOnline(req, resp, &context)) {
    return;
  }

  RPC_CHECK_AND_RETURN_ERROR(
      FLAGS_TEST_cdcsdk_enable_cdc_table,
      STATUS(InvalidArgument, "ReportCdcTableSlotStats needs TEST_cdcsdk_enable_cdc_table"),
      resp->mutable_error(), CDCErrorPB::INVALID_REQUEST, context);
  RPC_CHECK_AND_RETURN_ERROR(
      req->has_stream_id() && req->has_last_sent_time(),
      STATUS(InvalidArgument, "ReportCdcTableSlotStats needs a stream id and a last sent time"),
      resp->mutable_error(), CDCErrorPB::INVALID_REQUEST, context);
  auto stream_id = RPC_VERIFY_STRING_TO_STREAM_ID(req->stream_id());
  auto stream_result = GetStream(stream_id);
  RPC_CHECK_AND_RETURN_ERROR(
      stream_result.ok(),
      STATUS_FORMAT(NotFound, "Stream metadata not found for stream id $0", stream_id),
      resp->mutable_error(), CDCErrorPB::INVALID_REQUEST, context);
  RPC_CHECK_AND_RETURN_ERROR(
      !(*stream_result)->IsCdcTableInternalStream() &&
          (*stream_result)->GetReplicationSlotLsnType() == ReplicationSlotLsnType_HYBRID_TIME,
      STATUS_FORMAT(
          InvalidArgument, "Stream $0 is not a replication slot with HYBRID_TIME LSNs", stream_id),
      resp->mutable_error(), CDCErrorPB::INVALID_REQUEST, context);

  const CDCStateTableKey key(kCDCSDKSlotEntryTabletId, stream_id);
  auto stored_result =
      cdc_state_table_->TryFetchEntry(key, CDCStateTableEntrySelector().IncludeData());
  RPC_STATUS_RETURN_ERROR(
      ResultToStatus(stored_result), resp->mutable_error(), CDCErrorPB::INTERNAL_ERROR, context);
  RPC_CHECK_AND_RETURN_ERROR(
      stored_result->has_value(),
      STATUS_FORMAT(NotFound, "Slot $0 has no entry in cdc_state: it was dropped", stream_id),
      resp->mutable_error(), CDCErrorPB::INVALID_REQUEST, context);
  auto& stored = **stored_result;

  // The totals never go down: a walsender that another one replaced can still report, and its
  // totals are older than those of its successor.
  CDCStateTableEntry entry(key);
  entry.slot_change_event_count =
      std::max(stored.slot_change_event_count.value_or(0), req->change_event_count());
  entry.slot_traffic_sent = std::max(stored.slot_traffic_sent.value_or(0), req->traffic_sent());
  // A walsender that exits after one on another tserver has reported leaves the rest of the
  // entry to that one.
  const bool superseded = req->walsender_exiting() && stored.slot_host_tserver &&
                          *stored.slot_host_tserver != context_->permanent_uuid();
  if (!superseded) {
    entry.slot_host_tserver = context_->permanent_uuid();
    entry.slot_last_sent_time = req->last_sent_time();
    if (!req->walsender_exiting()) {
      entry.active_pid = req->active_pid();
    } else if (stored.active_pid == req->active_pid()) {
      // Not that of a walsender that has taken the slot over on this tserver.
      entry.active_pid = 0;
    }
    if (req->has_pg_stat_replication_slot()) {
      entry.slot_pg_stats = req->pg_stat_replication_slot();
    }
  }
  RPC_STATUS_RETURN_ERROR(
      cdc_state_table_->UpdateEntries({entry}), resp->mutable_error(), CDCErrorPB::INTERNAL_ERROR,
      context);

  if (!superseded) {
    // The periodic pass keeps the metrics up to date from here on, also if this walsender never
    // reports again.
    SetCDCServiceEnabled();
    entry.record_id_commit_time = stored.record_id_commit_time;
    WARN_NOT_OK(
        PublishCdcTableSlotMetrics(entry),
        Format("Could not publish the metrics of slot $0", stream_id));
  }

  resp->set_change_event_count(*entry.slot_change_event_count);
  resp->set_traffic_sent(*entry.slot_traffic_sent);
  if (stored.slot_pg_stats) {
    resp->set_pg_stat_replication_slot(*stored.slot_pg_stats);
  }
  context.RespondSuccess();
}

void CDCServiceImpl::UpdateAndPersistLSN(
    const UpdateAndPersistLSNRequestPB* req, UpdateAndPersistLSNResponsePB* resp,
    rpc::RpcContext context) {
  if (!CheckOnline(req, resp, &context)) {
    return;
  }

  YB_LOG_EVERY_N_SECS_OR_VLOG(INFO, 300, 1)
      << "Received UpdateAndPersistLSN request: " << req->ShortDebugString();

  RPC_CHECK_AND_RETURN_ERROR(
      req->has_stream_id(),
      STATUS(InvalidArgument, "Stream ID is required for UpdateAndPersistLSN RPC"),
      resp->mutable_error(), CDCErrorPB::INVALID_REQUEST, context);

  RPC_CHECK_AND_RETURN_ERROR(
      req->has_restart_lsn(),
      STATUS(InvalidArgument, "Restart LSN is required for UpdateAndPersistLSN RPC"),
      resp->mutable_error(), CDCErrorPB::INVALID_REQUEST, context);

  RPC_CHECK_AND_RETURN_ERROR(
      req->has_confirmed_flush_lsn(),
      STATUS(InvalidArgument, "Confirmed Flush LSN is required for UpdateAndPersistLSN RPC"),
      resp->mutable_error(), CDCErrorPB::INVALID_REQUEST, context);

  if (req->table_based()) {
    // A walsender that streams the slot from the CDC table has no virtual WAL. Its LSNs are commit
    // times, and restart_lsn is one past the commit time of the last transaction that the client
    // flushed, so the slot restarts there and its history is retained from that commit time.
    RPC_CHECK_AND_RETURN_ERROR(
        FLAGS_TEST_cdcsdk_enable_cdc_table,
        STATUS(InvalidArgument, "A table based ack needs TEST_cdcsdk_enable_cdc_table"),
        resp->mutable_error(), CDCErrorPB::INVALID_REQUEST, context);
    RPC_CHECK_AND_RETURN_ERROR(
        req->restart_lsn() > 0,
        STATUS(InvalidArgument, "A table based slot needs a restart LSN"),
        resp->mutable_error(), CDCErrorPB::INVALID_REQUEST, context);
    auto stream_id = RPC_VERIFY_STRING_TO_STREAM_ID(req->stream_id());
    // The ack writes commit times as the slot's LSNs. In a slot with another LSN type that would
    // corrupt the slot, and in the internal stream it would move the restart time of the CDC table
    // past slots that have not confirmed up to it.
    auto stream_result = GetStream(stream_id);
    if (!stream_result.ok()) {
      RPC_STATUS_RETURN_ERROR(
          stream_result.status().CloneAndPrepend(
              Format("Failed to get the metadata of stream $0", stream_id)),
          resp->mutable_error(), CDCErrorPB::INTERNAL_ERROR, context);
    }
    const auto& stream = **stream_result;
    RPC_CHECK_AND_RETURN_ERROR(
        !stream.IsCdcTableInternalStream() &&
            stream.GetReplicationSlotLsnType() == ReplicationSlotLsnType_HYBRID_TIME,
        STATUS_FORMAT(
            InvalidArgument, "Stream $0 is not a replication slot with HYBRID_TIME LSNs",
            stream_id),
        resp->mutable_error(), CDCErrorPB::INVALID_REQUEST, context);
    if (auto s = context_->CheckCdcTableSlotNotInvalidated(stream_id); !s.ok()) {
      RPC_STATUS_RETURN_ERROR(s, resp->mutable_error(), CDCErrorPB::INVALID_REQUEST, context);
    }
    auto restart_lsn = cdc_state_table_->AdvanceSlotPosition(
        stream_id, req->restart_lsn(), req->confirmed_flush_lsn());
    if (!restart_lsn.ok()) {
      RPC_STATUS_RETURN_ERROR(
          restart_lsn.status().CloneAndPrepend(
              Format("UpdateAndPersistLSN failed for stream_id: $0", stream_id)),
          resp->mutable_error(), CDCErrorPB::INTERNAL_ERROR, context);
    }
    resp->set_restart_lsn(*restart_lsn);
    context.RespondSuccess();
    return;
  }

  RPC_CHECK_AND_RETURN_ERROR(
      req->has_session_id(),
      STATUS(InvalidArgument, "Session ID is required for UpdateAndPersistLSN RPC"),
      resp->mutable_error(), CDCErrorPB::INVALID_REQUEST, context);

  auto session_id = req->session_id();
  std::shared_ptr<CDCSDKVirtualWAL> virtual_wal;
  {
    SharedLock l(mutex_);
    RPC_CHECK_AND_RETURN_ERROR(
        session_virtual_wal_.contains(session_id),
        STATUS_FORMAT(
            NotFound, "Virtual WAL instance not found for the session_id: $0", session_id),
        resp->mutable_error(), CDCErrorPB::INTERNAL_ERROR, context);

    virtual_wal = session_virtual_wal_[session_id];
  }

  auto stream_id = RPC_VERIFY_STRING_TO_STREAM_ID(req->stream_id());
  auto confirmed_flush_lsn = req->confirmed_flush_lsn();
  auto restart_lsn = req->restart_lsn();
  auto res = virtual_wal->UpdateAndPersistLSNInternal(confirmed_flush_lsn, restart_lsn);
  if (!res.ok()) {
    std::string error_msg = Format("UpdateAndPersistLSN failed for stream_id: $0", stream_id);
    LOG(WARNING) << error_msg;
    RPC_STATUS_RETURN_ERROR(
        res.status().CloneAndPrepend(error_msg), resp->mutable_error(), CDCErrorPB::INTERNAL_ERROR,
        context);
  }

  resp->set_restart_lsn(*res);

  YB_LOG_EVERY_N_SECS_OR_VLOG(INFO, 300, 1)
      << "Successfully persisted LSN values for stream_id: " << stream_id
      << ", confirmed_flush_lsn = " << confirmed_flush_lsn << ", restart_lsn = " << *res;

  context.RespondSuccess();
}

void CDCServiceImpl::InvalidateStreamMetadataCache(
    const InvalidateStreamMetadataCacheRequestPB* req,
    InvalidateStreamMetadataCacheResponsePB* resp, rpc::RpcContext context) {
  if (!CheckOnline(req, resp, &context)) {
    return;
  }

  LOG_WITH_FUNC(INFO) << "Received InvalidateStreamMetadataCache request";
  // Destroys the metadata outside the spinlock.
  decltype(stream_metadata_) stream_metadata;
  {
    std::lock_guard l(mutex_);
    stream_metadata.swap(stream_metadata_);
  }
  context.RespondSuccess();
}

void CDCServiceImpl::UpdatePublicationTableList(
    const UpdatePublicationTableListRequestPB* req, UpdatePublicationTableListResponsePB* resp,
    rpc::RpcContext context) {
  if (!CheckOnline(req, resp, &context)) {
    return;
  }

  LOG(INFO) << "Received UpdatePublicationTableList request: " << req->ShortDebugString();

  RPC_CHECK_AND_RETURN_ERROR(
      req->has_session_id(),
      STATUS(InvalidArgument, "Session ID is required for UpdatePublicationTableList"),
      resp->mutable_error(), CDCErrorPB::INVALID_REQUEST, context);

  RPC_CHECK_AND_RETURN_ERROR(
      req->has_stream_id(),
      STATUS(InvalidArgument, "Stream ID is required for UpdatePublicationTableList"),
      resp->mutable_error(), CDCErrorPB::INVALID_REQUEST, context);

  auto session_id = req->session_id();
  std::shared_ptr<CDCSDKVirtualWAL> virtual_wal;
  {
    SharedLock l(mutex_);
    RPC_CHECK_AND_RETURN_ERROR(
        session_virtual_wal_.contains(session_id),
        STATUS_FORMAT(
            NotFound, "Virtual WAL instance not found for the session_id: $0", session_id),
        resp->mutable_error(), CDCErrorPB::INTERNAL_ERROR, context);

    virtual_wal = session_virtual_wal_[session_id];
  }

  auto stream_id = RPC_VERIFY_STRING_TO_STREAM_ID(req->stream_id());
  HostPort hostport = RPC_VERIFY_RESULT(
      context_->GetDesiredHostPortForLocal(), resp->mutable_error(),
      CDCErrorPB::INTERNAL_ERROR, context);
  std::unordered_set<TableId> new_table_list;
  for (const auto& table_id : req->table_id()) {
    new_table_list.insert(table_id);
  }

  std::unordered_map<uint32_t, uint32_t> new_oid_to_relfilenode;
  if (FLAGS_enable_table_rewrite_for_cdcsdk_table) {
    for (const auto& e : req->oid_to_relfilenode()) {
      new_oid_to_relfilenode.emplace(e.first, e.second);
    }
  }

  Status s = virtual_wal->UpdatePublicationTableListInternal(
      new_table_list, new_oid_to_relfilenode, hostport, GetDeadline(context, client()));
  if (!s.ok()) {
    std::string error_msg =
        Format("UpdatePublicationTableList failed for stream_id: $0", stream_id);
    LOG(WARNING) << error_msg;
    RPC_STATUS_RETURN_ERROR(
        s.CloneAndPrepend(error_msg), resp->mutable_error(), CDCErrorPB::INTERNAL_ERROR, context);
    return;
  }

  context.RespondSuccess();
}

void CDCServiceImpl::LogGetChangesLagForCDCSDK(
    const xrepl::StreamId& stream_id, const GetChangesResponsePB& resp) {
  auto current_clock_time_ht = HybridTime::FromMicros(GetCurrentTimeMicros());
  MonoDelta getchanges_call_lag;
  if (resp.safe_hybrid_time() != -1) {
    getchanges_call_lag =
        current_clock_time_ht.PhysicalDiff(HybridTime::FromPB(resp.safe_hybrid_time()));
  }

  MonoDelta commit_time_lag;
  uint64_t commit_record_ct = 0;
  uint64_t safepoint_ct = 0;
  // If there are no commit records in the response, we take the safepoint record's commit_time.
  for (auto it = resp.cdc_sdk_proto_records().rbegin(); it != resp.cdc_sdk_proto_records().rend();
       ++it) {
    if (it->row_message().op() == RowMessage::SAFEPOINT) {
      safepoint_ct = it->row_message().commit_time();
    } else if (it->row_message().op() == RowMessage::COMMIT) {
      commit_record_ct = it->row_message().commit_time();
      break;
    }
  }

  if (commit_record_ct > 0) {
    commit_time_lag = current_clock_time_ht.PhysicalDiff(HybridTime::FromPB(commit_record_ct));
  } else if (safepoint_ct > 0) {
    commit_time_lag = current_clock_time_ht.PhysicalDiff(HybridTime::FromPB(safepoint_ct));
  }

  VLOG(3) << "stream_id: " << stream_id << ", GetChanges call lag: "
          << getchanges_call_lag.ToPrettyString()
          << ", Commit time lag: " << commit_time_lag.ToPrettyString();
}
} // namespace yb::cdc
