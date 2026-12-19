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

#include "yb/tserver/xcluster_poller.h"

#include "yb/ash/wait_state.h"

#include "yb/client/client_fwd.h"
#include "yb/client/xcluster_client.h"
#include "yb/common/wire_protocol.h"
#include "yb/gutil/strings/split.h"
#include "yb/tserver/xcluster_consumer.h"
#include "yb/tserver/xcluster_ddl_queue_handler.h"

#include "yb/cdc/xcluster_rpc.h"
#include "yb/cdc/cdc_service.pb.h"
#include "yb/client/client.h"

#include "yb/consensus/opid_util.h"

#include "yb/gutil/dynamic_annotations.h"
#include "yb/util/callsite_profiling.h"
#include "yb/tserver/xcluster_consumer_auto_flags_info.h"
#include "yb/util/flags.h"
#include "yb/util/format.h"
#include "yb/util/logging.h"
#include "yb/util/scope_exit.h"
#include "yb/util/status_format.h"
#include "yb/util/sync_point.h"
#include "yb/util/threadpool.h"
#include "yb/util/unique_lock.h"

// Similar heuristic to heartbeat_interval in heartbeater.cc.
DEFINE_RUNTIME_int32(async_replication_polling_delay_ms, 0,
    "How long to delay in ms between applying and polling.");

DEFINE_RUNTIME_int32(async_replication_idle_delay_ms, 100,
    "How long to delay between polling when we expect no data at the destination.");

DEFINE_RUNTIME_uint32(async_replication_max_idle_wait, 3,
    "Maximum number of consecutive empty GetChanges until the poller "
    "backs off to the idle interval, rather than immediately retrying.");

DEFINE_RUNTIME_uint32(replication_failure_delay_exponent, 16 /* ~ 2^16/1000 ~= 65 sec */,
    "Max number of failures (N) to use when calculating exponential backoff (2^N-1).");

DEFINE_RUNTIME_bool(cdc_consumer_use_proxy_forwarding, false,
    "When enabled, read requests from the XClusterConsumer that go to the wrong node are "
    "forwarded to the correct node by the Producer.");

DEFINE_RUNTIME_uint32(xcluster_poller_task_delay_considered_stuck_secs, 3600 /* 1 hours */,
    "Maximum amount of time between tasks of a xcluster poller above which it is considered as "
    "stuck.");

DEFINE_RUNTIME_bool(xcluster_kill_ddl_queue_pg_connection_on_pause, true,
    "If true, terminate the pg backend running a replicated DDL whenever the replication group is "
    "paused, whether by a user or by failover, so that the pause can complete.");

DEFINE_test_flag(int32, xcluster_simulated_lag_ms, 0,
    "Simulate lag in xcluster replication. Replication is paused if set to -1.");
DEFINE_test_flag(string, xcluster_simulated_lag_tablet_filter, "",
    "Comma separated list of producer tablet ids. If non empty, simulate lag in only applied to "
    "this list of tablets.");

DEFINE_test_flag(bool, cdc_skip_replication_poll, false,
                 "If true, polling will be skipped.");

DEFINE_test_flag(bool, xcluster_block_first_poll, false,
    "If true, pollers that have not yet sent a GetChanges request will not send one. Pollers that "
    "have already polled are not affected.");

DEFINE_test_flag(bool, xcluster_simulate_get_changes_response_error, false,
                 "Simulate xCluster GetChanges returning an error.");

DEFINE_test_flag(bool, xcluster_disable_poller_term_check, false,
    "If true, the poller will not check the leader term.");

DEFINE_test_flag(double, xcluster_simulate_random_failure_after_apply, 0,
    "If non-zero, simulate a random failure after writing rows to the target tablet.");

DECLARE_int32(cdc_read_rpc_timeout_ms);
DECLARE_bool(enable_xcluster_stat_collection);
DECLARE_bool(enable_xcluster_auto_flag_validation);
DECLARE_int32(xcluster_safe_time_update_interval_secs);

using namespace std::placeholders;

#define RETURN_WHEN_OFFLINE \
  do { \
    if (IsOffline()) { \
      LOG_WITH_PREFIX(WARNING) << "XCluster Poller went offline"; \
      return; \
    } \
  } while (false)

// CompleteShutdown gets and releases the lock after setting shutdown_. Here we lock the mutex
// before checking shutdown_ to make sure we do not run after CompleteShutdown.
#define ACQUIRE_MUTEX_IF_ONLINE_ELSE_RETURN \
  std::lock_guard data_mutex_lock(data_mutex_); \
  RETURN_WHEN_OFFLINE; \
  do { \
    if (!IsLeaderTermValid()) { \
      return; \
    } \
  } while (false)

using namespace std::chrono_literals;

namespace yb {
namespace tserver {

XClusterPoller::XClusterPoller(
    const xcluster::ProducerTabletInfo& producer_tablet_info,
    const xcluster::ConsumerTabletInfo& consumer_tablet_info,
    const NamespaceId& consumer_namespace_id,
    std::shared_ptr<const AutoFlagsCompatibleVersion> auto_flags_version, ThreadPool* thread_pool,
    rpc::Rpcs* rpcs, client::YBClient& local_client,
    const std::shared_ptr<client::XClusterRemoteClientHolder>& source_client,
    XClusterConsumer* xcluster_consumer, int64_t leader_term,
    std::function<int64_t(const TabletId&)> get_leader_term, bool is_automatic_mode,
    bool is_stream_paused, const std::string& ts_uuid)
    : XClusterAsyncExecutor(thread_pool, local_client.messenger(), rpcs),
      producer_tablet_info_(producer_tablet_info),
      consumer_tablet_info_(consumer_tablet_info),
      consumer_namespace_id_(consumer_namespace_id),
      poller_id_(
          producer_tablet_info.replication_group_id, consumer_tablet_info.table_id,
          producer_tablet_info.tablet_id, leader_term),
      auto_flags_version_(std::move(auto_flags_version)),
      is_automatic_mode_(is_automatic_mode),
      op_id_(consensus::MinimumOpId()),
      get_leader_term_(std::move(get_leader_term)),
      local_client_(local_client),
      source_client_(source_client),
      xcluster_consumer_(xcluster_consumer),
      producer_safe_time_(HybridTime::kInvalid),
      is_stream_paused_(is_stream_paused),
      wait_state_(ash::WaitStateInfo::CreateIfAshIsEnabled<ash::WaitStateInfo>()) {
  DCHECK_NE(GetLeaderTerm(), yb::OpId::kUnknownTerm);
  if (wait_state_) {
    auto status = InitializeWaitState(ts_uuid);
    if (!status.ok()) {
      LOG(DFATAL) << "Failed to initialize ASH metadata for XCluster poller: " << status;
      wait_state_ = nullptr;
      return;
    }
    ASH_ENABLE_CONCURRENT_UPDATES_FOR(wait_state_);
    SET_WAIT_STATUS_TO(wait_state_, Idle);
    ash::XClusterPollerTracker().Track(wait_state_);
  }
}

XClusterPoller::~XClusterPoller() {
  VLOG_WITH_PREFIX(1) << "Destroying XClusterPoller";
  DCHECK(shutdown_);
  if (wait_state_) {
    ash::XClusterPollerTracker().Untrack(wait_state_);
  }
}

void XClusterPoller::Init(
    bool use_local_tserver, rocksdb::RateLimiter* rate_limiter, bool is_ddl_queue_client) {
  DCHECK(source_client_ || is_stream_paused_);
  ACQUIRE_MUTEX_IF_ONLINE_ELSE_RETURN;

  output_client_ = CreateXClusterOutputClient(
      this, consumer_tablet_info_, producer_tablet_info_, local_client_, thread_pool_, rpcs_,
      use_local_tserver, is_automatic_mode_, is_ddl_queue_client, rate_limiter);
}

void XClusterPoller::InitDDLQueuePoller(
    bool use_local_tserver, rocksdb::RateLimiter* rate_limiter, const NamespaceName& namespace_name,
    const NamespaceId& source_namespace_id, TserverXClusterContextIf& xcluster_context,
    ConnectToPostgresFunc connect_to_pg_func) {
  DCHECK_EQ(is_automatic_mode_, true);
  Init(use_local_tserver, rate_limiter, /*is_ddl_queue_client=*/true);

  ddl_queue_handler_ = std::make_shared<XClusterDDLQueueHandler>(
      &local_client_, namespace_name, source_namespace_id, consumer_namespace_id_, LogPrefix(),
      xcluster_context, std::move(connect_to_pg_func),
      std::bind(&XClusterPoller::UpdateSafeTime, this, _1));
}

void XClusterPoller::StartShutdown() {
  // The poller is shutdown in two cases:
  // 1. The regular case where the poller is deleted via XClusterConsumer's
  // TriggerDeletionOfOldPollers.
  //    This happens when the stream is deleted or the consumer tablet leader changes.
  // 2. During XClusterConsumer::Shutdown(). Note that in this scenario, we may still be processing
  //    a GetChanges request / handle callback, so we shutdown what we can here (note that
  //    thread_pool_ is shutdown before we shutdown the pollers, so that will force most
  //    codepaths to exit early). Callbacks use weak pointer so they are safe to run even after we
  //    get destroyed.
  VLOG_WITH_PREFIX(2) << "StartShutdown";

  DCHECK(!shutdown_);
  shutdown_ = true;
  YB_PROFILE(shutdown_cv_.notify_all());

  if (output_client_) {
    output_client_->StartShutdown();
  }
  XClusterAsyncExecutor::StartShutdown();
}

void XClusterPoller::CompleteShutdown() {
  DCHECK(shutdown_);
  VLOG_WITH_PREFIX_AND_FUNC(2) << "Begin";

  if (ddl_queue_handler_ && active_ddl_queue_handler_calls_ > 0) {
    // DDLQueueHandlerCallScope completes the shutdown once ddl_queue handler finishes its work.
    LOG_WITH_PREFIX(INFO)
        << "DDL queue handler is running, it will complete the shutdown once done";
    return;
  }

  // Wait for tasks that started before shutdown to complete. We release mutex as new tasks acquire
  // it before checking for shutdown.
  { std::lock_guard l(data_mutex_); }

  DoCompleteShutdown();
}

void XClusterPoller::DoCompleteShutdown() {
  if (shutdown_completed_.exchange(true)) {
    return;
  }

  if (output_client_) {
    output_client_->CompleteShutdown();
  }
  if (ddl_queue_handler_) {
    // Only clean up the ddl queue handler after all other tasks have completed.
    ddl_queue_handler_->Shutdown();
  }

  XClusterAsyncExecutor::CompleteShutdown();

  VLOG_WITH_PREFIX_AND_FUNC(2) << "End";
}

XClusterPoller::DDLQueueHandlerCallScope::DDLQueueHandlerCallScope(XClusterPoller& poller)
    : poller_(poller) {
  DCHECK(poller_.ddl_queue_handler_);
  // Must store the time before the increment, see active_ddl_queue_handler_calls_.
  poller_.last_task_schedule_time_ = MonoTime::Now();
  ++poller_.active_ddl_queue_handler_calls_;
}

XClusterPoller::DDLQueueHandlerCallScope::~DDLQueueHandlerCallScope() {
  // Must store the time before the decrement, see active_ddl_queue_handler_calls_.
  poller_.last_task_schedule_time_ = MonoTime::Now();
  --poller_.active_ddl_queue_handler_calls_;

  // Load shutdown_ before the count: a call that starts after we load shutdown_ is guaranteed to
  // see it set and return before touching the handler.
  if (poller_.shutdown_ && poller_.active_ddl_queue_handler_calls_ == 0) {
    LOG(INFO) << poller_.LogPrefix() << "DDL queue handler finished, completing shutdown";
    poller_.DoCompleteShutdown();
  }
}

std::string XClusterPoller::LogPrefix() const {
  return Format(
      "P [$0:$1] C [$2:$3]: ",
      producer_tablet_info_.stream_id,
      producer_tablet_info_.tablet_id,
      consumer_tablet_info_.table_id,
      consumer_tablet_info_.tablet_id);
}

bool XClusterPoller::IsOffline() { return shutdown_ || is_failed_; }

void XClusterPoller::UpdateSchemaVersions(const cdc::XClusterSchemaVersionMap& schema_versions) {
  RETURN_WHEN_OFFLINE;
  {
    std::lock_guard l(schema_version_lock_);
    schema_version_map_ = schema_versions;
  }
  for (const auto& [producer_schema_version, consumer_schema_version] : schema_versions) {
    LOG_WITH_PREFIX(INFO) << Format(
        "Producer Schema Version:$0, Consumer Schema Version:$1", producer_schema_version,
        consumer_schema_version);
  }
}

void XClusterPoller::UpdateColocatedSchemaVersionMap(
    const cdc::ColocatedSchemaVersionMap& input_colocated_schema_version_map) {
  RETURN_WHEN_OFFLINE;
  {
    std::lock_guard l(schema_version_lock_);
    colocated_schema_version_map_ = input_colocated_schema_version_map;
  }
  for (const auto& [colocation_id, schema_versions] : input_colocated_schema_version_map) {
    for (const auto& [producer_schema_version, consumer_schema_version] : schema_versions) {
      LOG_WITH_PREFIX(INFO) << Format(
          "ColocationId:$0 Producer Schema Version:$1, Consumer Schema Version:$2", colocation_id,
          producer_schema_version, consumer_schema_version);
    }
  }
}

HybridTime XClusterPoller::GetSafeTime() const {
  if (!ShouldContinuePolling()) {
    return HybridTime::kInvalid;
  }

  auto safe_time = producer_safe_time_.load();

  TEST_SYNC_POINT_CALLBACK("XClusterPoller::GetSafeTime", &safe_time);

  return safe_time;
}

void XClusterPoller::UpdateSafeTime(HybridTime new_time) {
  if (new_time.is_special()) {
    LOG_WITH_PREFIX(WARNING) << "Received invalid xCluster safe time: " << new_time;
    return;
  }

  auto existing = producer_safe_time_.load();
  for (;;) {
    if (!existing.is_special() && existing > new_time) {
      break;
    }
    if (producer_safe_time_.compare_exchange_strong(existing, new_time)) {
      VLOG_WITH_PREFIX(2) << Format("Updated safe time from $0 -> $1", existing, new_time);
      break;
    }
  }
}

void XClusterPoller::InvalidateSafeTime() {
  VLOG_WITH_PREFIX(2) << "Invalidating safe time";
  producer_safe_time_.store(HybridTime::kInvalid);
}

void XClusterPoller::SchedulePoll() {
  if (is_stream_paused_) {
    // Run immediately.
    ScheduleFunc(BIND_FUNCTION_AND_ARGS(XClusterPoller::DoPoll));
    return;
  }

  // determine if we should delay our upcoming poll
  int64_t delay_ms =
      FLAGS_async_replication_polling_delay_ms;  // normal throttling.
  if (idle_polls_ >= FLAGS_async_replication_max_idle_wait) {
    delay_ms = std::max(
        delay_ms, (int64_t)FLAGS_async_replication_idle_delay_ms);  // idle backoff.
  }
  if (poll_failures_ > 0) {
    delay_ms =
        std::max(delay_ms, (int64_t)1 << poll_failures_);  // exponential backoff for failures.
  }

  ScheduleFuncWithDelay(delay_ms, BIND_FUNCTION_AND_ARGS(XClusterPoller::DoPoll));
}

void XClusterPoller::DoPoll() {
  ADOPT_WAIT_STATE(wait_state_);
  SCOPED_WAIT_STATUS(OnCpu_Active);
  if (is_stream_paused_) {
    auto status = DoPausePoller();
    if (!status.ok()) {
      LOG_WITH_PREFIX(WARNING) << "Failed to pause poller: " << status.ToString();
      SchedulePoll();
    }
    return;
  }

  auto* get_changes_client = GetChangesClient();
  if (!get_changes_client) {
    // Pause-only poller whose stream was resumed. The consumer recreates it with a source client.
    MarkFailed("the stream was resumed and this pause-only poller has no source client");
    return;
  }

  if (ddl_queue_handler_) {
    DDLQueueHandlerCallScope ddl_queue_handler_call(*this);
    ACQUIRE_MUTEX_IF_ONLINE_ELSE_RETURN;
    if (op_id_.index() == 0 && op_id_.term() == 0) {
      // This a new ddl_queue poller, so need to first process anything currently in the DDL queue.
      // This is needed to ensure that we don't miss any DDLs that were already in the queue when
      // the last poller was stopped.
      auto ddl_queue_status = ddl_queue_handler_->ProcessPendingBatchIfExists();
      RETURN_WHEN_OFFLINE;
      if (!ddl_queue_status.ok()) {
        LOG_WITH_PREFIX(WARNING) << "Failed to process existing DDL queue: "
                                 << ddl_queue_status.ToString();
        StoreDdlQueueReplicationError(ddl_queue_status);
        if (FLAGS_enable_xcluster_stat_collection) {
          poll_stats_history_.SetError(ddl_queue_status);
        }
        IncrementPollFailures(ddl_queue_status);
        return SchedulePoll();
      }
      // We can only send a new GetChanges request once we finish processing this batch.
    }
  }

  if (FLAGS_enable_xcluster_stat_collection) {
    poll_stats_history_.RecordBeginPoll();
  }

  // ACQUIRE_MUTEX_IF_ONLINE_ELSE_RETURN, with a lock that a subclass's send can release.
  UniqueLock data_mutex_lock(data_mutex_);
  RETURN_WHEN_OFFLINE;
  if (!IsLeaderTermValid()) {
    return;
  }

  if (PREDICT_FALSE(FLAGS_TEST_cdc_skip_replication_poll)) {
    idle_polls_ = FLAGS_async_replication_max_idle_wait;
    SchedulePoll();
    return;
  }

  if (PREDICT_FALSE(FLAGS_TEST_xcluster_block_first_poll) && !TEST_has_polled_) {
    idle_polls_ = FLAGS_async_replication_max_idle_wait;
    SchedulePoll();
    return;
  }
  TEST_has_polled_ = true;

  const auto xcluster_simulated_lag_ms = FLAGS_TEST_xcluster_simulated_lag_ms;
  if (PREDICT_FALSE(xcluster_simulated_lag_ms != 0)) {
    auto flag_info =
        gflags::GetCommandLineFlagInfoOrDie("TEST_xcluster_simulated_lag_tablet_filter");
    const auto& tablet_filter = flag_info.current_value;
    const auto tablet_filter_list = strings::Split(tablet_filter, ",");
    if (tablet_filter.empty() || std::find(
                                     tablet_filter_list.begin(), tablet_filter_list.end(),
                                     producer_tablet_info_.tablet_id) != tablet_filter_list.end()) {
      auto delay = FLAGS_async_replication_idle_delay_ms;
      if (xcluster_simulated_lag_ms > 0) {
        delay = xcluster_simulated_lag_ms;
      }

      ANNOTATE_UNPROTECTED_WRITE(TEST_is_sleeping_) = true;
      auto se = ScopeExit([this]() { ANNOTATE_UNPROTECTED_WRITE(TEST_is_sleeping_) = false; });
      UniqueLock shutdown_l(shutdown_mutex_);
      if (shutdown_cv_.wait_for(
              GetLockForCondition(shutdown_l), delay * 1ms, [this] { return IsOffline(); })) {
        return;
      }

      // If replication is paused skip the GetChanges call
      if (xcluster_simulated_lag_ms < 0) {
        return SchedulePoll();
      }
    }
  }

  cdc::GetChangesRequestPB req;
  auto prepare_status = PrepareGetChangesRequest(&req);
  if (!prepare_status.ok()) {
    LOG_WITH_PREFIX(WARNING) << "Failed to prepare GetChanges request: " << prepare_status;
    if (FLAGS_enable_xcluster_stat_collection) {
      poll_stats_history_.SetError(prepare_status);
    }
    IncrementPollFailures(prepare_status);
    return SchedulePoll();
  }

  VLOG_WITH_PREFIX(5) << "Sending GetChangesRequest: " << req.ShortDebugString();
  auto send_unlocked = SendGetChangesRequest(get_changes_client, &req);
  if (!send_unlocked) {
    return;
  }
  data_mutex_lock.unlock();
  send_unlocked();
}

std::function<void()> XClusterPoller::SendGetChangesRequest(
    client::YBClient* client, cdc::GetChangesRequestPB* req) {
  auto handle = rpcs_->Prepare();
  if (handle == rpcs_->InvalidHandle()) {
    DCHECK(IsOffline());
    MarkFailed("we could not prepare rpc as it is shutting down");
    return nullptr;
  }

  // It is safe to pass rpcs_ raw pointer as the call is guaranteed to complete before Rpcs
  // shutdown.
  *handle = rpc::xcluster::CreateGetChangesRpc(
      CoarseMonoClock::now() + MonoDelta::FromMilliseconds(FLAGS_cdc_read_rpc_timeout_ms),
      nullptr, /* RemoteTablet: will get this from 'req' */
      client, req,
      [weak_ptr = weak_from_this(), this, handle, rpcs = rpcs_](
          const Status& status, cdc::GetChangesResponsePB&& resp) {
        RpcCallback(
            weak_ptr, handle, rpcs,
            BIND_FUNCTION_AND_ARGS(
                XClusterPoller::HandleGetChangesResponse, status,
                std::make_shared<cdc::GetChangesResponsePB>(std::move(resp))));
      });

  SET_WAIT_STATUS(XCluster_WaitingForGetChanges);
  SetHandleAndSendRpc(handle);
  return nullptr;
}

client::YBClient* XClusterPoller::GetChangesClient() {
  return source_client_ ? &source_client_->GetYbClient() : nullptr;
}

Status XClusterPoller::PrepareGetChangesRequest(cdc::GetChangesRequestPB* req) {
  req->set_stream_id(producer_tablet_info_.stream_id.ToString());
  req->set_tablet_id(producer_tablet_info_.tablet_id);
  req->set_serve_as_proxy(FLAGS_cdc_consumer_use_proxy_forwarding);
  // If we finished processing a ChangeMetadataOp, then we need to force update the cdc_state
  // checkpoint. This ensures that if the poller restarts, it will only go back at most 1 schema
  // version.
  // If this poller ever restarts while processed_change_metadata_op_in_last_poll_ is still true,
  // then the next poller will start at the previous checkpoint (before the ChangeMetadataOp).
  req->set_force_update_cdc_state_checkpoint(processed_change_metadata_op_in_last_poll_);

  if (FLAGS_enable_xcluster_auto_flag_validation && auto_flags_version_) {
    req->set_auto_flags_config_version(auto_flags_version_->GetCompatibleVersion());
  }

  cdc::CDCCheckpointPB checkpoint;
  *checkpoint.mutable_op_id() = op_id_;
  if (checkpoint.op_id().index() > 0 || checkpoint.op_id().term() > 0) {
    // Only send non-zero checkpoints in request.
    // If we don't know the latest checkpoint, then XClusterProducer can use the checkpoint from
    // cdc_state table.
    // This is useful in scenarios where a new tablet peer becomes replication leader for a
    // producer tablet and is not aware of the last checkpoint.
    *req->mutable_from_checkpoint() = checkpoint;
  }
  return Status::OK();
}

void XClusterPoller::ChangesApplied(const XClusterOutputClientResponse& response) {
  op_id_ = response.last_applied_op_id;

  if (response.get_changes_response->has_safe_hybrid_time()) {
    // Once all changes have been successfully applied we can update the safe time.
    UpdateSafeTime(HybridTime(response.get_changes_response->safe_hybrid_time()));
  }

  processed_change_metadata_op_in_last_poll_ = response.processed_change_metadata_op;
}

Status XClusterPoller::DoPausePoller() {
  DCHECK(is_stream_paused_);
  if (ddl_queue_handler_) {
    DDLQueueHandlerCallScope ddl_queue_handler_call(*this);
    SCHECK(!IsOffline(), ShutdownInProgress, "Poller is offline");
    // Before pausing, ensure that we've updated the safe time to include the last executed DDL.
    RETURN_NOT_OK_PREPEND(
        ddl_queue_handler_->UpdateSafeTimeForPause(),
        "Failed to update DDL queue safe time on poller pause");
  }

  const auto safe_time = GetSafeTime();
  if (!safe_time.is_special()) {
    VLOG_WITH_PREFIX(1) << "Waiting for safe time to get published.";
    xcluster_consumer_->AddSafeTimePublishCallback([weak_this = weak_from_this()]() {
      auto shared_this = std::static_pointer_cast<XClusterPoller>(weak_this.lock());
      if (shared_this) {
        shared_this->MarkReplicationPaused();
        VLOG(1) << shared_this->LogPrefix() << "Safe time has been published.";
      }
    });
  } else {
    MarkReplicationPaused();
  }

  return Status::OK();
}

void XClusterPoller::UpdateSchemaVersionsForApply() {
  SharedLock lock(schema_version_lock_);
  output_client_->UpdateSchemaVersionMappings(schema_version_map_, colocated_schema_version_map_);
}

void XClusterPoller::HandleGetChangesResponse(
    Status status, std::shared_ptr<cdc::GetChangesResponsePB> resp) {
  ADOPT_WAIT_STATE(wait_state_);
  SCOPED_WAIT_STATUS(OnCpu_Active);
  if (FLAGS_enable_xcluster_stat_collection) {
    poll_stats_history_.RecordEndGetChanges();
  }

  bool skip_apply = false;
  {
    ACQUIRE_MUTEX_IF_ONLINE_ELSE_RETURN;

    if (status.ok()) {
      status = ProcessGetChangesResponseError(*resp);
    }

    if (!status.ok()) {
      LOG_WITH_PREFIX(WARNING) << "XClusterPoller GetChanges failure: " << status.ToString();

      if (status.IsTimedOut() || status.IsNetworkError()) {
        StoreReplicationError(ReplicationErrorPb::REPLICATION_SOURCE_UNREACHABLE);
      } else {
        StoreNOKReplicationError();
      }

      if (FLAGS_enable_xcluster_stat_collection) {
        poll_stats_history_.SetError(status);
      }

      // In case of errors, try polling again with backoff
      IncrementPollFailures(status);
      return SchedulePoll();
    }
    // Recover slowly if we're congested.
    poll_failures_ = static_cast<uint32>(
        std::max(static_cast<int64>(poll_failures_) - 2, static_cast<int64>(0)));

    skip_apply = CanSkipApply(*resp);
  }

  if (!skip_apply) {
    ScheduleApplyChanges(std::move(resp));
    return;
  }

  XClusterOutputClientResponse response;
  response.processed_record_count = 0;
  response.last_applied_op_id = resp->checkpoint().op_id();
  response.get_changes_response = std::move(resp);
  HandleApplyChangesResponse(std::move(response));
}

Status XClusterPoller::ProcessGetChangesResponseError(const cdc::GetChangesResponsePB& resp) {
  if (PREDICT_FALSE(FLAGS_TEST_xcluster_simulate_get_changes_response_error)) {
    return STATUS(IllegalState, "Simulate get change failure for testing");
  }

  if (!resp.has_error()) {
    SCHECK(
        resp.has_checkpoint(), NotFound, "XClusterPoller GetChanges failure: No checkpoint found");
    return Status::OK();
  }

  const auto& error_code = resp.error().code();

  LOG_WITH_PREFIX(WARNING) << "XClusterPoller GetChanges failure response: code=" << error_code
                           << ", status=" << resp.error().status().DebugString();

  if (resp.error().code() == cdc::CDCErrorPB::AUTO_FLAGS_CONFIG_VERSION_MISMATCH) {
    StoreReplicationError(ReplicationErrorPb::REPLICATION_AUTO_FLAG_CONFIG_VERSION_MISMATCH);

    SCHECK(
        resp.has_auto_flags_config_version(), NotFound,
        "New AutoFlags config version not found in response when error code is "
        "AUTO_FLAGS_CONFIG_VERSION_MISMATCH");

    auto new_version = resp.auto_flags_config_version();
    RETURN_NOT_OK_PREPEND(
        xcluster_consumer_->ReportNewAutoFlagConfigVersion(GetReplicationGroupId(), new_version),
        Format("Reporting new AutoFlags config version $0", new_version));

    return STATUS_FORMAT(
        IllegalState, "AutoFlags config version mismatch. New version: $0", new_version);
  }

  if (resp.error().code() == cdc::CDCErrorPB::CHECKPOINT_TOO_OLD) {
    StoreReplicationError(ReplicationErrorPb::REPLICATION_MISSING_OP_ID);
  }

  return StatusFromPB(resp.error().status())
      .CloneAndPrepend("Unable to find expected op id on the producer");
}

void XClusterPoller::ApplyChangesCallback(XClusterOutputClientResponse&& response) {
  if (FLAGS_enable_xcluster_stat_collection) {
    poll_stats_history_.RecordEndApplyChanges();
  }

  ScheduleFunc(
      BIND_FUNCTION_AND_ARGS(XClusterPoller::VerifyApplyChangesResponse, std::move(response)));
}

void XClusterPoller::VerifyApplyChangesResponse(XClusterOutputClientResponse response) {
  ADOPT_WAIT_STATE(wait_state_);
  SCOPED_WAIT_STATUS(OnCpu_Active);

  // Verify if the ApplyChanges failed, in which case we need to reschedule it.
  if (!response.status.ok() ||
      RandomActWithProbability(FLAGS_TEST_xcluster_simulate_random_failure_after_apply)) {
    if (is_stream_paused_) {
      // If replication is paused, skip the Apply and Poll again so that we enter the pausing
      // workflow.
      SchedulePoll();
      return;
    }

    LOG_WITH_PREFIX(WARNING) << "ApplyChanges failure: " << response.status;

    StoreNOKReplicationError();

    if (FLAGS_enable_xcluster_stat_collection) {
      poll_stats_history_.SetError(response.status);
    }

    // We've ack-ed the previous batch to the source, so it will have updated the cdc_state
    // checkpoint already - can reset the flag now.
    processed_change_metadata_op_in_last_poll_ = false;

    // Repeat the ApplyChanges step, with exponential backoff.
    apply_failures_ =
        std::min(apply_failures_ + 1, FLAGS_replication_failure_delay_exponent);
    CountApplyFailure(response.status);
    ScheduleApplyChanges(std::move(response.get_changes_response));
    return;
  }

  HandleApplyChangesResponse(std::move(response));
}

void XClusterPoller::HandleApplyChangesResponse(XClusterOutputClientResponse response) {
  ADOPT_WAIT_STATE(wait_state_);
  SCOPED_WAIT_STATUS(OnCpu_Active);
  DCHECK(response.get_changes_response);

  if (ddl_queue_handler_) {
    DDLQueueHandlerCallScope ddl_queue_handler_call(*this);
    ACQUIRE_MUTEX_IF_ONLINE_ELSE_RETURN;
    auto s = ddl_queue_handler_->ProcessGetChangesResponse(response);
    RETURN_WHEN_OFFLINE;
    if (!s.ok()) {
      if (s.IsTryAgain()) {
        // The handler will return try again when waiting for safe time to catch up, so can log
        // these errors less frequently.
        YB_LOG_EVERY_N_SECS_OR_VLOG(WARNING, 300, 1)
            << LogPrefix() << "ExecuteCommittedDDLs Error: " << s << " ";
      } else {
        YB_LOG_EVERY_N_SECS_OR_VLOG(WARNING, 30, 1)
            << LogPrefix() << "ExecuteCommittedDDLs Error: " << s << " ";
      }
      StoreDdlQueueReplicationError(s);
      if (FLAGS_enable_xcluster_stat_collection) {
        poll_stats_history_.SetError(s);
      }

      // If we're paused or failed, then stop processing the DDL queue table.
      if (is_stream_paused_ || is_failed_) {
        SchedulePoll();
        return;
      }

      // If processing ddl_queue table fails, then retry just this part (don't repeat ApplyChanges).
      ScheduleFuncWithDelay(
          FLAGS_xcluster_safe_time_update_interval_secs * MonoTime::kMillisecondsPerSecond,
          BIND_FUNCTION_AND_ARGS(XClusterPoller::HandleApplyChangesResponse, std::move(response)));
      return;
    }
  }

  if (FLAGS_enable_xcluster_stat_collection) {
    const auto received = GetReceivedChanges(response);
    poll_stats_history_.RecordEndPoll(received.num_records, received.index, received.bytes);
  }

  ClearReplicationError();

  {
    ACQUIRE_MUTEX_IF_ONLINE_ELSE_RETURN;

    // Recover slowly if we've gotten congested.
    apply_failures_ = static_cast<uint32>(
        std::max(static_cast<int64>(apply_failures_) - 2, static_cast<int64>(0)));

    idle_polls_ = (response.processed_record_count == 0) ? idle_polls_ + 1 : 0;

    ChangesApplied(response);
  }

  SchedulePoll();
}

XClusterPoller::ReceivedChanges XClusterPoller::GetReceivedChanges(
    const XClusterOutputClientResponse& response) const {
  ReceivedChanges received;
  received.num_records = response.get_changes_response->records_size();
  received.index = response.last_applied_op_id.index();
  if (received.num_records > 0) {
    received.bytes = response.get_changes_response->ByteSizeLong();
  }
  return received;
}

void XClusterPoller::ScheduleApplyChanges(
    std::shared_ptr<cdc::GetChangesResponsePB> get_changes_response) {
  DCHECK(get_changes_response);

  ACQUIRE_MUTEX_IF_ONLINE_ELSE_RETURN;

  int64_t delay_ms = 0;
  if (apply_failures_ > 0) {
    delay_ms = (1 << apply_failures_) - 1;
  }

  ScheduleFuncWithDelay(
      delay_ms,
      BIND_FUNCTION_AND_ARGS(XClusterPoller::ApplyChanges, std::move(get_changes_response)));
}

void XClusterPoller::ApplyChanges(std::shared_ptr<cdc::GetChangesResponsePB> get_changes_response) {
  ADOPT_WAIT_STATE(wait_state_);
  SCOPED_WAIT_STATUS(OnCpu_Active);
  DCHECK(get_changes_response);

  if (FLAGS_enable_xcluster_stat_collection) {
    poll_stats_history_.RecordBeginApplyChanges();
  }

  ACQUIRE_MUTEX_IF_ONLINE_ELSE_RETURN;

  UpdateSchemaVersionsForApply();
  output_client_->ApplyChanges(get_changes_response);
}

bool XClusterPoller::IsLeaderTermValid() {
  if (is_failed_) {
    return false;
  }

  if (FLAGS_TEST_xcluster_disable_poller_term_check) {
    return true;
  }

  auto current_term = get_leader_term_(consumer_tablet_info_.tablet_id);
  if (current_term != GetLeaderTerm()) {
    MarkFailed(Format("leader term changed. Old: $0, New: $1", GetLeaderTerm(), current_term));
    return false;
  }

  return true;
}

bool XClusterPoller::IsStuck() const {
  if (is_stream_paused_) {
    return false;
  }

  // Load the count before last_task_schedule_time_, see active_ddl_queue_handler_calls_.
  const bool has_in_progress_ddl = ddl_queue_handler_ && active_ddl_queue_handler_calls_ > 0;
  const MonoDelta lag = MonoTime::Now() - last_task_schedule_time_;

  if (has_in_progress_ddl) {
    // The ddl_queue poller may run long-running DDLs, so allow it to run longer than regular
    // pollers.  Each DDL is still bounded by its own RPC timeouts, and a pause terminates it.
    if (lag > 10min) {
      YB_LOG_WITH_PREFIX_EVERY_N_SECS(WARNING, 600)
          << "ddl_queue poller has been processing DDLs for " << lag
          << ". Current DDL: " << ddl_queue_handler_->GetRunningDdlDescription();
    }
    return false;
  }

  if (lag > 1s * FLAGS_xcluster_poller_task_delay_considered_stuck_secs) {
    LOG_WITH_PREFIX(DFATAL) << "XCluster Poller has not executed any tasks for " << lag.ToString();
    return true;
  }
  return false;
}

std::string XClusterPoller::State() const {
  if (is_failed_) {
    return "Failed";
  }

  if (is_stream_paused_) {
    return "Paused";
  }

  return "Running";
}

bool XClusterPoller::ShouldContinuePolling() const {
  if (is_failed_ || IsStuck()) {
    // All failed and stuck pollers need to be deleted. If the tablet leader is still on this node
    // they will be recreated.
    return false;
  }

  // If we are not the leader, we should not poll.
  return GetLeaderTerm() == get_leader_term_(consumer_tablet_info_.tablet_id);
}

void XClusterPoller::MarkFailed(const std::string& reason, const Status& status) {
  LOG_WITH_PREFIX(WARNING) << "Stopping xCluster Poller as " << reason
                           << (status.ok() ? "" : Format(": $0", status));
  is_failed_ = true;

  // Invalidate our safe time so that we dont keep updating the safe time table with a stale value.
  InvalidateSafeTime();
}

XClusterPollerStats XClusterPoller::GetStats() const {
  XClusterPollerStats stats(producer_tablet_info_, consumer_tablet_info_);
  stats.state = State();
  poll_stats_history_.PopulateStats(&stats);

  return stats;
}

void XClusterPoller::StoreReplicationError(
    ReplicationErrorPb error, const std::string& error_detail) {
  DCHECK_NE(error, ReplicationErrorPb::REPLICATION_ERROR_UNINITIALIZED);

  std::lock_guard l(replication_error_mutex_);
  if (previous_replication_error_ != error || previous_replication_error_detail_ != error_detail) {
    // Avoid unnecessarily storing same errors since this is used in perf critical master heartbeat
    // path.
    ReportReplicationError(error, error_detail);
    previous_replication_error_ = error;
    previous_replication_error_detail_ = error_detail;
  }
}

void XClusterPoller::ReportReplicationError(
    ReplicationErrorPb error, const std::string& error_detail) {
  xcluster_consumer_->StoreReplicationError(GetPollerId(), error, error_detail);
}

void XClusterPoller::StoreNOKReplicationError() {
  {
    std::lock_guard l(replication_error_mutex_);
    if (previous_replication_error_ != ReplicationErrorPb::REPLICATION_OK &&
        previous_replication_error_ != ReplicationErrorPb::REPLICATION_ERROR_UNINITIALIZED) {
      return;
    }
  }

  StoreReplicationError(ReplicationErrorPb::REPLICATION_SYSTEM_ERROR);
}

void XClusterPoller::StoreDdlQueueReplicationError(const Status& status) {
  DCHECK(!status.ok());
  if (ddl_queue_handler_->IsDdlReplicationPausedDueToStuckDdl()) {
    StoreReplicationError(
        ReplicationErrorPb::REPLICATION_DDL_QUEUE_PAUSED,
        status.ToString(/*include_file_and_line=*/false));
    return;
  }
  // Don't report TryAgain errors as these are expected during normal operations.
  if (status.IsTryAgain()) {
    return;
  }
  StoreNOKReplicationError();
}

void XClusterPoller::ClearReplicationError() {
  StoreReplicationError(ReplicationErrorPb::REPLICATION_OK);
}

void XClusterPoller::TEST_IncrementNumSuccessfulWriteRpcs() {
  xcluster_consumer_->TEST_IncrementNumSuccessfulWriteRpcs();
}

void XClusterPoller::MarkReplicationPaused() {
  if (!is_stream_paused_) {
    // We got unpaused before we could process the pause.
    return;
  }

  StoreReplicationError(ReplicationErrorPb::REPLICATION_PAUSED);

  // Invalidate our safe time so that we dont keep updating the safe time table with the same value
  // unnecessarily.
  InvalidateSafeTime();
}

void XClusterPoller::SetPaused(bool is_paused) {
  if (is_stream_paused_.exchange(is_paused) && !is_paused) {
    // Resume of a paused poller.
    // Ideally would invoke SchedulePoll here, but this expects us to not be in the middle of a
    // Poll. To safely handle the cases where we were paused and unpaused all within the same poll,
    // we simply mark ourself as failed and let the consumer recreate a fresh poller.
    MarkFailed("the stream was unpaused. The poller should be recreated.");
  }
}

bool XClusterPoller::ShouldKillStuckDdlBackend() const {
  return is_stream_paused_ && ddl_queue_handler_ &&
         FLAGS_xcluster_kill_ddl_queue_pg_connection_on_pause &&
         ddl_queue_handler_->HasDdlInFlight();
}

void XClusterPoller::KillStuckDdlBackend() {
  DDLQueueHandlerCallScope ddl_queue_handler_call(*this);
  if (!is_stream_paused_) {
    return;
  }
  ddl_queue_handler_->KillPgConnection();
}

Status XClusterPoller::InitializeWaitState(const std::string& ts_uuid) {
  wait_state_->UpdateMetadata({
      .root_request_id = producer_tablet_info_.stream_id.GetUuid(),
      .top_level_node_id = VERIFY_RESULT(Uuid::FromHexString(ts_uuid)),
      .query_id = std::to_underlying(ash::FixedQueryId::kQueryIdForXCluster),
      .database_id = IsPgsqlId(consumer_namespace_id_)
          ? VERIFY_RESULT(GetPgsqlDatabaseOid(consumer_namespace_id_))
          : 0
  });

  wait_state_->UpdateTabletId(consumer_tablet_info_.tablet_id);

  return Status::OK();
}

void XClusterPoller::IncrementPollFailures(const Status& status) {
  poll_failures_ =
      std::min(poll_failures_ + 1, FLAGS_replication_failure_delay_exponent);

  CountPollFailure(status);
}

void XClusterPoller::CountApplyFailure(const Status& status) {
  xcluster_consumer_->IncrementApplyFailureCount();
}

void XClusterPoller::CountPollFailure(const Status& status) {
  xcluster_consumer_->IncrementPollFailureCount();
}

}  // namespace tserver
}  // namespace yb
