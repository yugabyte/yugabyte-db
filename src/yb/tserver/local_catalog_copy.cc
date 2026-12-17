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

#include "yb/tserver/local_catalog_copy.h"

#include <algorithm>

#include "yb/cdc/cdc_service.pb.h"

#include "yb/common/constants.h"
#include "yb/common/wire_protocol.h"


#include "yb/master/master_admin.pb.h"
#include "yb/master/master_admin.proxy.h"
#include "yb/master/master_ysql_lease.proxy.h"
#include "yb/master/sys_catalog_constants.h"

#include "yb/rpc/lightweight_message.h"
#include "yb/rpc/messenger.h"
#include "yb/rpc/rpc_controller.h"
#include "yb/rpc/sidecars.h"

#include "yb/server/server_base.pb.h"
#include "yb/server/server_base.proxy.h"

#include "yb/tablet/operations/change_metadata_operation.h"
#include "yb/tablet/read_result.h"
#include "yb/tablet/tablet.h"
#include "yb/tablet/tablet_peer.h"
#include "yb/tablet/write_query.h"

#include "yb/tserver/master_leader_poller.h"
#include "yb/tserver/pg_client.messages.h"
#include "yb/tserver/tablet_server.h"
#include "yb/tserver/tserver.messages.h"
#include "yb/tserver/ts_tablet_manager.h"
#include "yb/tserver/xcluster_write_interface.h"

#include "yb/util/async_util.h"
#include "yb/util/flags.h"
#include "yb/util/logging.h"
#include "yb/util/metrics.h"
#include "yb/util/random_util.h"
#include "yb/util/status_format.h"
#include "yb/util/status_log.h"
#include "yb/util/thread.h"

DEFINE_RUNTIME_uint32(local_catalog_bootstrap_retry_max_backoff_ms, 30000,
    "Upper bound of the jittered backoff between attempts to bootstrap the tserver's copy of the "
    "system catalog.");

DEFINE_RUNTIME_uint32(local_catalog_master_rpc_timeout_ms, 30000,
    "Timeout of the requests the tserver's copy of the system catalog sends to master while it "
    "bootstraps.");

DEFINE_RUNTIME_uint32(local_catalog_apply_write_timeout_ms, 60000,
    "Timeout for one write of pushed records into the tserver-local catalog copy.");

DEFINE_test_flag(bool, local_catalog_inject_apply_error, false,
    "Make every ApplyBatch call return an error, for testing.");

DEFINE_test_flag(bool, local_catalog_pause_apply, false,
    "Pause at the start of ApplyBatch until the flag is cleared, for testing concurrent pushes.");

DEFINE_test_flag(bool, local_catalog_pause_read, false,
    "Pause a read on the tserver's local catalog copy after it has taken the copy's tablet.");

DEFINE_test_flag(int32, local_catalog_waiters_timer_early_ms, 0,
    "Have the timer of the waiters for the local catalog copy's safe time run this many "
    "milliseconds before the time it is set for, as when the coarse clock is behind the "
    "scheduler's clock.");

DEFINE_test_flag(int32, local_catalog_push_request_interval_ms, 0,
    "If positive, how often the local catalog copy repeats its push request to the master while "
    "a caller waits, in place of the default.");

DEFINE_test_flag(bool, local_catalog_skip_copy, false,
    "Do not create the tserver's copy of the system catalog even when enable_local_tserver_catalog "
    "is set.");

DEFINE_test_flag(bool, local_catalog_pause_before_download, false,
    "Pause the local catalog copy after it found the master leader, before it downloads from it.");

DEFINE_test_flag(bool, local_catalog_pause_before_leader, false,
    "Pause the local catalog copy after its tablet is opened, before it starts its election. The "
    "copy can still elect itself during the pause.");

METRIC_DEFINE_gauge_int64(server, local_catalog_copy_state,
    "Local catalog copy state", yb::MetricUnit::kUnits,
    "State of the tserver's copy of the system catalog: 0 absent, 1 bootstrapping, 2 open, "
    "3 stopped.");
METRIC_DEFINE_counter(server, local_catalog_bootstraps,
    "Local catalog bootstraps", yb::MetricUnit::kOperations,
    "Number of copies of the master's system catalog tablet the tserver downloaded and opened.");
METRIC_DEFINE_counter(server, local_catalog_bootstrap_attempts,
    "Local catalog bootstrap attempts", yb::MetricUnit::kOperations,
    "Number of downloads of the master's system catalog tablet the tserver started.");
METRIC_DEFINE_counter(server, local_catalog_apply_batches,
    "Local catalog apply batches", yb::MetricUnit::kOperations,
    "Number of WAL batches applied to the tserver's local catalog copy.");
METRIC_DEFINE_counter(server, local_catalog_apply_errors,
    "Local catalog apply errors", yb::MetricUnit::kOperations,
    "Number of ApplyBatch failures on the tserver's local catalog copy.");
METRIC_DEFINE_gauge_uint64(server, local_catalog_apply_safe_time_lag_ms,
    "Local catalog apply safe time lag", yb::MetricUnit::kMilliseconds,
    "Milliseconds between the wall clock and the safe time the tserver's local catalog copy "
    "has certified, as of its last push.");
METRIC_DEFINE_event_stats(server, local_catalog_read_latency,
    "Local catalog read latency", yb::MetricUnit::kMicroseconds,
    "Microseconds that the tserver's local catalog copy took to answer a catalog read request. "
    "Its count is the number of requests that the copy answered.");
METRIC_DEFINE_counter(server, local_catalog_reads_to_master,
    "Local catalog reads to master", yb::MetricUnit::kOperations,
    "Number of catalog read requests outside a DDL that went to the master and not to the "
    "tserver's local catalog copy.");

using namespace std::literals;

namespace yb::tserver {

namespace {

constexpr auto kInitialBackoff = 500ms;
constexpr auto kInitDbPollInterval = 1s;
// A push request is sent again this often while a wait is open, so that it reaches a new master
// leader.
constexpr auto kDefaultPushRequestInterval = 1s;
// The answer to a push request carries nothing; a request without an answer for this long is
// given up, so that the next one can go to a new master leader.
constexpr auto kPushRequestTimeout = 5s;

CoarseDuration PushRequestInterval() {
  const auto test_interval_ms = FLAGS_TEST_local_catalog_push_request_interval_ms;
  return test_interval_ms > 0 ? CoarseDuration(test_interval_ms * 1ms)
                              : CoarseDuration(kDefaultPushRequestInterval);
}

MonoDelta MasterRpcTimeout() {
  return MonoDelta::FromMilliseconds(FLAGS_local_catalog_master_rpc_timeout_ms);
}

}  // namespace

struct LocalCatalogCopy::Metrics {
  explicit Metrics(const scoped_refptr<MetricEntity>& entity)
      : state(METRIC_local_catalog_copy_state.Instantiate(entity, 0)),
        bootstraps(METRIC_local_catalog_bootstraps.Instantiate(entity)),
        bootstrap_attempts(METRIC_local_catalog_bootstrap_attempts.Instantiate(entity)),
        apply_batches(METRIC_local_catalog_apply_batches.Instantiate(entity)),
        apply_errors(METRIC_local_catalog_apply_errors.Instantiate(entity)),
        apply_safe_time_lag_ms(
            METRIC_local_catalog_apply_safe_time_lag_ms.Instantiate(entity, 0)),
        read_latency(METRIC_local_catalog_read_latency.Instantiate(entity)),
        reads_to_master(METRIC_local_catalog_reads_to_master.Instantiate(entity)) {}

  scoped_refptr<AtomicGauge<int64_t>> state;
  scoped_refptr<Counter> bootstraps;
  scoped_refptr<Counter> bootstrap_attempts;
  scoped_refptr<Counter> apply_batches;
  scoped_refptr<Counter> apply_errors;
  scoped_refptr<AtomicGauge<uint64_t>> apply_safe_time_lag_ms;
  EventStatsPtr read_latency;
  scoped_refptr<Counter> reads_to_master;
};

LocalCatalogCopy::LocalCatalogCopy(TabletServer* server, TSTabletManager* tablet_manager)
    : server_(server), tablet_manager_(tablet_manager),
      metrics_(std::make_unique<Metrics>(server->metric_entity())) {}

LocalCatalogCopy::~LocalCatalogCopy() {
  CompleteShutdown();
}

Status LocalCatalogCopy::Start() {
  finder_ = std::make_unique<MasterLeaderFinder>(
      server_->messenger(), server_->proxy_cache(), server_->options().GetMasterAddresses());
  return Thread::Create(
      "local_catalog", "copy", &LocalCatalogCopy::ThreadMain, this, &thread_);
}

void LocalCatalogCopy::StartShutdown() {
  tablet::TabletPeerPtr peer;
  SafeTimeWaiters waiters;
  {
    std::lock_guard lock(mutex_);
    if (state_ != LocalCatalogCopyState::kStopped) {
      state_ = LocalCatalogCopyState::kStopped;
      metrics_->state->set_value(static_cast<int64_t>(state_));
    }
    stop_.store(true, std::memory_order_release);
    peer = std::move(peer_);
    peer_ = nullptr;
    waiters.swap(safe_time_waiters_);
  }
  stop_cv_.notify_all();
  for (const auto& [_, waiter] : waiters) {
    waiter.callback(STATUS(ShutdownInProgress, "The local catalog copy is shutting down"));
  }
  if (finder_) {
    finder_->Shutdown();
  }
  if (peer) {
    if (peer->StartShutdown(tablet::DisableFlushOnShutdown::kFalse, tablet::AbortOps::kTrue)) {
      std::lock_guard lock(mutex_);
      shutting_down_peer_ = std::move(peer);
    }
  }
}

void LocalCatalogCopy::CompleteShutdown() {
  StartShutdown();
  if (thread_) {
    thread_->Join();
    thread_ = nullptr;
  }
  tablet::TabletPeerPtr started;
  tablet::TabletPeerPtr opened_later;
  {
    std::lock_guard lock(mutex_);
    started = std::move(shutting_down_peer_);
    shutting_down_peer_ = nullptr;
    opened_later = std::move(peer_);
    peer_ = nullptr;
  }
  if (started) {
    started->CompleteShutdown();
  }
  if (opened_later) {
    if (opened_later->StartShutdown(
            tablet::DisableFlushOnShutdown::kFalse, tablet::AbortOps::kTrue)) {
      opened_later->CompleteShutdown();
    }
  }
}

// NO_THREAD_SAFETY_ANALYSIS: uses unique_lock with explicit unlock/relock, which the analysis
// does not track correctly.
Status LocalCatalogCopy::HandlePush(
    const PushCatalogChangesRequestPB& req, PushCatalogChangesResponsePB* resp)
    NO_THREAD_SAFETY_ANALYSIS {
  std::unique_lock lock(mutex_);
  switch (state_) {
    case LocalCatalogCopyState::kAbsent: [[fallthrough]];
    case LocalCatalogCopyState::kBootstrapping:
      resp->set_code(PushCatalogChangesResponsePB::BOOTSTRAPPING);
      OpId(0, 0).ToPB(resp->mutable_applied_op_id());
      return Status::OK();
    case LocalCatalogCopyState::kStopped:
      return STATUS(ServiceUnavailable, "The local catalog copy is shutting down");
    case LocalCatalogCopyState::kOpen:
      break;
  }

  if (req.has_leader_term() && req.leader_term() > newest_seen_leader_term_) {
    newest_seen_leader_term_ = req.leader_term();
  }

  if (req.reseed_required()) {
    // A reseed from a term lower than the highest seen is from a stale leader; ignore it.
    if (req.has_leader_term() && req.leader_term() < newest_seen_leader_term_) {
      applied_op_id_.ToPB(resp->mutable_applied_op_id());
      if (safe_time_.is_valid()) {
        resp->set_safe_time(safe_time_.ToUint64());
      }
      resp->set_code(PushCatalogChangesResponsePB::OK);
      return Status::OK();
    }
    // Set state directly without calling SetState, which would deadlock by re-acquiring mutex_.
    state_ = LocalCatalogCopyState::kBootstrapping;
    metrics_->state->set_value(static_cast<int64_t>(state_));
    reseed_ = true;
    lock.unlock();
    stop_cv_.notify_all();
    OpId(0, 0).ToPB(resp->mutable_applied_op_id());
    resp->set_code(PushCatalogChangesResponsePB::OK);
    return Status::OK();
  }

  const auto to_op_id = OpId::FromPB(req.to_op_id());
  const auto from_op_id = OpId::FromPB(req.from_op_id());

  // A batch whose to_op_id is strictly behind the copy's position carries no new data; return OK.
  // When to_op_id == applied_op_id_ the master may be sending a safe-time-only empty batch;
  // fall through to the apply path so safe_time_ advances.
  if (to_op_id.index < applied_op_id_.index) {
    applied_op_id_.ToPB(resp->mutable_applied_op_id());
    if (safe_time_.is_valid()) {
      resp->set_safe_time(safe_time_.ToUint64());
    }
    resp->set_code(PushCatalogChangesResponsePB::OK);
    return Status::OK();
  }

  if (from_op_id != applied_op_id_) {
    applied_op_id_.ToPB(resp->mutable_applied_op_id());
    if (safe_time_.is_valid()) {
      resp->set_safe_time(safe_time_.ToUint64());
    }
    resp->set_code(PushCatalogChangesResponsePB::GAP);
    return Status::OK();
  }

  // Snapshot the peer and position. After re-locking we verify the position is unchanged: if a
  // reseed completed mid-apply, ThreadMain would have reset applied_op_id_ to OpId(), which
  // differs from the snapshot, and we return ServiceUnavailable instead of advancing past a
  // batch that was written to the now-abandoned peer.
  const auto snapshot_applied = applied_op_id_;
  auto peer = peer_;
  lock.unlock();

  auto apply_status = ApplyBatch(req, peer);

  lock.lock();
  if (!apply_status.ok()) {
    metrics_->apply_errors->Increment();
    return apply_status;
  }

  if (state_ != LocalCatalogCopyState::kOpen || applied_op_id_ != snapshot_applied) {
    return STATUS(ServiceUnavailable, "The local catalog copy is no longer open");
  }

  if (req.records_size() > 0) {
    metrics_->apply_batches->Increment();
  }
  applied_op_id_ = to_op_id;
  std::vector<StdStatusCallback> satisfied_waiters;
  if (req.has_safe_time()) {
    const auto batch_safe_time = HybridTime(req.safe_time());
    if (!safe_time_.is_valid() || batch_safe_time > safe_time_) {
      safe_time_ = batch_safe_time;
    }
    const auto now_us = server_->Clock()->Now().GetPhysicalValueMicros();
    const auto safe_time_us = safe_time_.GetPhysicalValueMicros();
    const uint64_t lag_ms = now_us > safe_time_us ? (now_us - safe_time_us) / 1000 : 0;
    metrics_->apply_safe_time_lag_ms->set_value(lag_ms);
    satisfied_waiters = TakeSatisfiedWaitersUnlocked();
  }

  applied_op_id_.ToPB(resp->mutable_applied_op_id());
  if (safe_time_.is_valid()) {
    resp->set_safe_time(safe_time_.ToUint64());
  }
  resp->set_code(PushCatalogChangesResponsePB::OK);
  lock.unlock();
  for (const auto& callback : satisfied_waiters) {
    callback(Status::OK());
  }
  return Status::OK();
}

LocalCatalogCopyState LocalCatalogCopy::state() const {
  std::lock_guard lock(mutex_);
  return state_;
}

OpId LocalCatalogCopy::applied_op_id() const {
  std::lock_guard lock(mutex_);
  return applied_op_id_;
}

HybridTime LocalCatalogCopy::safe_time() const {
  std::lock_guard lock(mutex_);
  return safe_time_;
}

bool LocalCatalogCopy::CanServeReadsUnlocked() const {
  if (state_ != LocalCatalogCopyState::kOpen || !peer_ || !safe_time_.is_valid()) {
    return false;
  }
  // The master pushes catalog changes only to tservers that hold the YSQL lease.
  const auto lease = server_->GetYSQLLeaseInfo();
  return lease.ok() && lease->IsLiveNow();
}

HybridTime LocalCatalogCopy::ReadableSafeTime() const {
  std::lock_guard lock(mutex_);
  return CanServeReadsUnlocked() ? safe_time_ : HybridTime::kInvalid;
}

Result<bool> LocalCatalogCopy::TryRead(
    HybridTime read_time, CoarseTimePoint deadline, const PgPerformRequestMsg& req,
    rpc::Sidecars& sidecars, PgPerformResponseMsg* resp) {
  const auto start = MonoTime::Now();
  tablet::TabletPeerPtr peer;
  {
    std::lock_guard lock(mutex_);
    // A snapshot that took its time from the clock is ahead of the copy.
    if (!CanServeReadsUnlocked() || read_time > safe_time_) {
      return false;
    }
    peer = peer_;
  }
  const auto tablet = peer->shared_tablet_maybe_null();
  if (!tablet || req.ops().empty()) {
    return false;
  }
  for (const auto& op : req.ops()) {
    if (!op.has_read() || !tablet->metadata()->HasTable(op.read().table_id().ToBuffer())) {
      return false;
    }
    if (op.read().has_index_request() &&
        !tablet->metadata()->HasTable(op.read().index_request().table_id().ToBuffer())) {
      return false;
    }
  }
  // read_time comes from the master's clock and can be ahead of this tserver's clock. The lease
  // path waits for the clock to reach it; the path without a lease does not.
  if (!tablet->SafeTime(tablet::RequireLease::kTrue, read_time, deadline).ok()) {
    return false;
  }
  // Fails for a read time below the copy's history cutoff.
  const auto read_op = tablet::ScopedReadOperation::Create(
      tablet.get(), tablet::RequireLease::kFalse, ReadHybridTime::SingleTime(read_time));
  if (!read_op.ok()) {
    return false;
  }
  PauseWhile(FLAGS_TEST_local_catalog_pause_read, "in read");

  auto& arena = resp->arena();
  // A catalog snapshot read is not part of a distributed transaction.
  const auto& no_txn = *arena.NewArenaObject<TransactionMetadataMsg>();
  const auto& no_subtxn = *arena.NewArenaObject<SubTransactionMetadataMsg>();
  const docdb::ReadOperationData read_operation_data = {
      .deadline = deadline,
      .read_time = read_op->read_time(),
  };
  for (const auto& op : req.ops()) {
    const auto table_info = VERIFY_RESULT(tablet->metadata()->GetTableInfo(op.read().table_id()));
    tablet::PgsqlReadRequestResult result(arena, &sidecars.Start());
    const auto status = tablet->HandlePgsqlReadRequest(
        read_operation_data, /* is_explicit_request_read_time= */ true, table_info, op.read(),
        no_txn, no_subtxn, &result);
    // A read that fails on the copy, for example because the copy is being rebuilt, is left to the
    // master. So is a failed read or a schema version mismatch that the tablet reports in the
    // response with an OK status: the master path turns these into the error that PG expects.
    if (!status.ok() || result.response->status() != PgsqlResponsePB::PGSQL_STATUS_OK) {
      resp->mutable_responses()->clear();
      sidecars.Reset();
      return false;
    }
    SCHECK(
        !result.read_restart_data.is_valid(), IllegalState,
        "Read restart requested by a local catalog read at a single read time");
    result.response->set_rows_data_sidecar(narrow_cast<int32_t>(sidecars.Complete()));
    if (result.response->has_paging_state()) {
      // As on the master path: the session's read point gives the next page its read time.
      result.response->mutable_paging_state()->clear_read_time();
    }
    resp->mutable_responses()->push_back_ref(result.response);
  }
  {
    // Checked after the reads, so that no rows are returned if the tserver's YSQL lease ended, or
    // the copy stopped serving, while they ran.
    std::lock_guard lock(mutex_);
    if (!CanServeReadsUnlocked()) {
      resp->mutable_responses()->clear();
      sidecars.Reset();
      return false;
    }
  }
  metrics_->read_latency->Increment((MonoTime::Now() - start).ToMicroseconds());
  return true;
}

void LocalCatalogCopy::WaitForSafeTime(
    HybridTime time, CoarseTimePoint deadline, StdStatusCallback callback) {
  // No catalog change can have committed after this time. The master refuses such a floor, which
  // would hold back the requests of the other waiters.
  if (time > server_->Clock()->MaxGlobalNow()) {
    callback(STATUS_FORMAT(InvalidArgument, "Time to wait for is ahead of the clock: $0", time));
    return;
  }
  Status status;
  bool registered = false;
  std::optional<PushRequest> request;
  {
    std::lock_guard lock(mutex_);
    if (Stopping()) {
      status = STATUS(ShutdownInProgress, "The local catalog copy is shutting down");
    } else if (state_ == LocalCatalogCopyState::kOpen && safe_time_.is_valid() &&
               safe_time_ >= time) {
      // The copy already holds every change up to `time`.
      status = Status::OK();
    } else {
      safe_time_waiters_.emplace(time, SafeTimeWaiter {
        .deadline = deadline,
        .callback = std::move(callback),
      });
      registered = true;
      waiter_added_since_push_request_ = true;
      const auto now = CoarseMonoClock::Now();
      // Set unless a request is in flight; the waiter then only registers.
      request = StartPushRequestUnlocked(now);
      // The timer ends the waiter at its deadline and repeats the request.
      ScheduleWaitersTimerUnlocked(NextWaitersTimerTimeUnlocked(deadline));
    }
  }
  if (!registered) {
    callback(status);
  } else if (request) {
    SendPushRequest(*request);
  }
}

std::vector<StdStatusCallback> LocalCatalogCopy::TakeSatisfiedWaitersUnlocked() {
  std::vector<StdStatusCallback> callbacks;
  if (state_ != LocalCatalogCopyState::kOpen || !safe_time_.is_valid()) {
    return callbacks;
  }
  const auto end = safe_time_waiters_.upper_bound(safe_time_);
  for (auto it = safe_time_waiters_.begin(); it != end; ++it) {
    callbacks.push_back(std::move(it->second.callback));
  }
  safe_time_waiters_.erase(safe_time_waiters_.begin(), end);
  return callbacks;
}

std::optional<LocalCatalogCopy::PushRequest> LocalCatalogCopy::StartPushRequestUnlocked(
    CoarseTimePoint now) {
  if (safe_time_waiters_.empty() || push_request_in_flight_ || Stopping()) {
    return std::nullopt;
  }
  if (!waiter_added_since_push_request_ && now < next_push_request_time_) {
    return std::nullopt;
  }
  push_request_in_flight_ = true;
  waiter_added_since_push_request_ = false;
  return PushRequest {
    .floor = safe_time_waiters_.rbegin()->first,
    .master_leader = master_leader_,
  };
}

void LocalCatalogCopy::SendPushRequest(const PushRequest& request) {
  struct Call {
    master::RequestCatalogPushRequestPB req;
    master::RequestCatalogPushResponsePB resp;
    rpc::RpcController controller;
  };
  // Not read from the finder: it holds its mutex for the whole of a search for the leader.
  const auto& leader = request.master_leader;
  if (leader.host().empty()) {
    PushRequestDone(leader, /* reached_leader= */ false);
    return;
  }
  auto call = std::make_shared<Call>();
  call->req.set_floor(request.floor.ToUint64());
  call->controller.set_timeout(kPushRequestTimeout);
  master::MasterYsqlLeaseProxy proxy(&server_->proxy_cache(), leader);
  proxy.RequestCatalogPushAsync(
      call->req, &call->resp, &call->controller, [this, call, leader] {
        auto status = call->controller.status();
        bool reached_leader = status.ok();
        if (status.ok() && call->resp.has_error()) {
          status = StatusFromPB(call->resp.error().status());
          reached_leader = call->resp.error().code() != master::MasterErrorPB::NOT_THE_LEADER;
        }
        if (!status.ok()) {
          YB_LOG_WITH_PREFIX_EVERY_N_SECS(WARNING, 10)
              << "Catalog push request to " << leader << " failed: " << status;
        }
        PushRequestDone(leader, reached_leader);
      });
}

void LocalCatalogCopy::PushRequestDone(const HostPort& leader, bool reached_leader) {
  std::optional<PushRequest> next_request;
  {
    std::lock_guard lock(mutex_);
    const auto now = CoarseMonoClock::Now();
    push_request_in_flight_ = false;
    next_push_request_time_ = now + PushRequestInterval();
    if (!reached_leader) {
      // The copy's thread looks for the master leader again.
      unreachable_master_leader_ = leader;
    }
    // A waiter may have been added meanwhile.
    next_request = StartPushRequestUnlocked(now);
    if (!next_request && !safe_time_waiters_.empty() && !Stopping()) {
      // The repeat of this request.
      ScheduleWaitersTimerUnlocked(next_push_request_time_);
    }
  }
  if (!reached_leader) {
    stop_cv_.notify_all();
  }
  if (next_request) {
    SendPushRequest(*next_request);
  }
}

CoarseTimePoint LocalCatalogCopy::NextWaitersTimerTimeUnlocked(CoarseTimePoint next_deadline) {
  // While a request is in flight, PushRequestDone sets the timer for its repeat.
  return push_request_in_flight_ ? next_deadline
                                 : std::min(next_deadline, next_push_request_time_);
}

void LocalCatalogCopy::ScheduleWaitersTimerUnlocked(CoarseTimePoint when) {
  if (when >= waiters_timer_time_) {
    return;
  }
  auto& scheduler = server_->messenger()->scheduler();
  // One timer is pending at a time.
  if (waiters_timer_task_ != rpc::kInvalidTaskId) {
    scheduler.Abort(waiters_timer_task_);
  }
  waiters_timer_time_ = when;
  waiters_timer_task_ = scheduler.Schedule(
      [this](rpc::ScheduledTaskId task, const Status& status) { WaitersTimer(task, status); },
      std::chrono::steady_clock::now() +
          std::max(
              when - CoarseMonoClock::Now() -
                  FLAGS_TEST_local_catalog_waiters_timer_early_ms * 1ms,
              CoarseDuration::zero()));
}

void LocalCatalogCopy::WaitersTimer(rpc::ScheduledTaskId task, const Status& status) {
  // Not OK when the timer was replaced by an earlier one, or the messenger is shutting down;
  // StartShutdown ends the waiters.
  if (!status.ok()) {
    return;
  }
  std::vector<StdStatusCallback> timed_out;
  Status timed_out_status;
  std::optional<PushRequest> request;
  {
    std::lock_guard lock(mutex_);
    // A timer that was replaced while it was about to run.
    if (Stopping() || task != waiters_timer_task_) {
      return;
    }
    // No timer is pending from here on. Not conditional on the time: CoarseMonoClock can be behind
    // the scheduler's clock, so this timer can run before `now` reaches the time it was set for.
    waiters_timer_time_ = CoarseTimePoint::max();
    waiters_timer_task_ = rpc::kInvalidTaskId;
    const auto now = CoarseMonoClock::Now();
    auto next = CoarseTimePoint::max();
    for (auto it = safe_time_waiters_.begin(); it != safe_time_waiters_.end();) {
      if (it->second.deadline <= now) {
        timed_out.push_back(std::move(it->second.callback));
        it = safe_time_waiters_.erase(it);
      } else {
        next = std::min(next, it->second.deadline);
        ++it;
      }
    }
    if (!timed_out.empty()) {
      timed_out_status = STATUS_FORMAT(
          TimedOut, "The local catalog copy did not reach the time waited for, its safe time is $0",
          safe_time_);
    }
    request = StartPushRequestUnlocked(now);
    if (!safe_time_waiters_.empty()) {
      ScheduleWaitersTimerUnlocked(NextWaitersTimerTimeUnlocked(next));
    }
  }
  for (const auto& callback : timed_out) {
    callback(timed_out_status);
  }
  if (request) {
    SendPushRequest(*request);
  }
}

void LocalCatalogCopy::NoteReadSentToMaster() {
  metrics_->reads_to_master->Increment();
}

tablet::TabletPeerPtr LocalCatalogCopy::TEST_tablet_peer() const {
  std::lock_guard lock(mutex_);
  return peer_;
}

std::string LocalCatalogCopy::LogPrefix() const {
  return Format(
      "T $0 P $1 [local catalog copy]: ", kLocalCatalogTabletId, server_->permanent_uuid());
}

void LocalCatalogCopy::SetState(LocalCatalogCopyState state) {
  std::lock_guard lock(mutex_);
  if (state_ == LocalCatalogCopyState::kStopped) {
    return;
  }
  state_ = state;
  metrics_->state->set_value(static_cast<int64_t>(state));
}

bool LocalCatalogCopy::WaitUnlessStopped(MonoDelta delay) {
  std::unique_lock lock(mutex_);
  stop_cv_.wait_for(lock, delay.ToSteadyDuration(), [this] { return Stopping(); });
  return !Stopping();
}

void LocalCatalogCopy::PauseWhile(const bool& flag, const char* name) {
  if (!flag) {
    return;
  }
  LOG_WITH_PREFIX(INFO) << "Pausing at " << name;
  while (flag && WaitUnlessStopped(100ms)) {
  }
  LOG_WITH_PREFIX(INFO) << "Resuming from " << name;
}

void LocalCatalogCopy::ThreadMain() {
  auto backoff = MonoDelta(kInitialBackoff);
  const auto max_backoff = [] {
    return MonoDelta::FromMilliseconds(FLAGS_local_catalog_bootstrap_retry_max_backoff_ms);
  };
  while (!Stopping()) {
    auto status = BootstrapAndOpen();
    if (!status.ok()) {
      if (Stopping()) {
        break;
      }
      LOG_WITH_PREFIX(WARNING) << "Local catalog copy bootstrap failed: " << status;
      backoff = std::min(backoff, max_backoff());
      const auto delay = MonoDelta::FromMilliseconds(RandomUniformInt<int64_t>(
          backoff.ToMilliseconds() / 2, std::max<int64_t>(backoff.ToMilliseconds(), 1)));
      if (!WaitUnlessStopped(delay)) {
        break;
      }
      backoff = std::min(backoff * 2, max_backoff());
      continue;
    }

    LOG_WITH_PREFIX(INFO) << "Local catalog copy is open at " << applied_op_id();
    backoff = kInitialBackoff;

    // Wait in kOpen until stopped or reseeded.
    for (;;) {
      std::optional<HostPort> unreachable_leader;
      // NO_THREAD_SAFETY_ANALYSIS: the analysis does not track unique_lock.
      [this, &unreachable_leader]() NO_THREAD_SAFETY_ANALYSIS {
        std::unique_lock lock(mutex_);
        stop_cv_.wait(lock, [this]() NO_THREAD_SAFETY_ANALYSIS {
          return Stopping() || reseed_ || unreachable_master_leader_;
        });
        if (!Stopping() && !reseed_) {
          unreachable_leader.swap(unreachable_master_leader_);
        }
      }();
      if (!unreachable_leader) {
        break;
      }
      LOG_WITH_PREFIX(INFO) << "Looking for the master leader: a catalog push request did not "
                            << "reach it at " << *unreachable_leader;
      const auto leader = FindMasterLeader(MasterRpcTimeout());
      if (!leader.ok() || *leader == *unreachable_leader) {
        continue;
      }
      // The waiters do not wait for the next timed request to reach the new leader.
      std::optional<PushRequest> request;
      {
        std::lock_guard lock(mutex_);
        next_push_request_time_ = CoarseTimePoint();
        request = StartPushRequestUnlocked(CoarseMonoClock::Now());
      }
      if (request) {
        SendPushRequest(*request);
      }
    }
    if (Stopping()) {
      break;
    }

    // Reseed: state_ is already kBootstrapping (set by HandlePush under lock).
    LOG_WITH_PREFIX(INFO) << "Reseeding local catalog copy";
    tablet::TabletPeerPtr old_peer;
    {
      std::lock_guard lock(mutex_);
      reseed_ = false;
      old_peer = std::move(peer_);
      applied_op_id_ = OpId();
      safe_time_ = HybridTime::kInvalid;
      // newest_seen_leader_term_ is intentionally kept: a reseed never lowers the
      // high-water mark, so a delayed reseed from the same stale leader cannot
      // re-trigger a reseed after the new bootstrap completes.
    }
    if (old_peer) {
      if (old_peer->StartShutdown(
              tablet::DisableFlushOnShutdown::kFalse, tablet::AbortOps::kTrue)) {
        old_peer->CompleteShutdown();
      }
    }
    // Loop back: DoBootstrapAndOpen calls OpenOrCreateLocalCatalogTablet which
    // deletes and re-downloads the tablet.
  }
  LOG_WITH_PREFIX(INFO) << "Local catalog copy thread done";
}

Status LocalCatalogCopy::BootstrapAndOpen() {
  tablet::TabletPeerPtr peer;
  auto status = DoBootstrapAndOpen(&peer);
  if (status.ok() || !peer) {
    return status;
  }
  {
    std::lock_guard lock(mutex_);
    // Once StartShutdown has taken the peer, the shutdown owns it.
    if (peer_ != peer) {
      return status;
    }
    peer_ = nullptr;
    applied_op_id_ = OpId();
  }
  WARN_NOT_OK(
      tablet_manager_->DeleteLocalCatalogTablet(kLocalCatalogTabletId, peer),
      LogPrefix() + "Unable to delete the local catalog copy");
  return status;
}

Status LocalCatalogCopy::DoBootstrapAndOpen(tablet::TabletPeerPtr* peer) {
  SetState(LocalCatalogCopyState::kBootstrapping);
  RETURN_NOT_OK(WaitForInitDbDone());
  // The copy is taken from the master leader, whose log master pushes from.
  const auto leader = VERIFY_RESULT(FindMasterLeader(MasterRpcTimeout()));
  const auto leader_uuid = VERIFY_RESULT(GetPeerUuid(leader));
  PauseWhile(FLAGS_TEST_local_catalog_pause_before_download, "before download");
  if (Stopping()) {
    return STATUS(ShutdownInProgress, "The local catalog copy is shutting down");
  }

  LOG_WITH_PREFIX(INFO) << "Copying the system catalog tablet from master " << leader_uuid
                        << " at " << leader;
  metrics_->bootstrap_attempts->Increment();
  OpId applied_op_id;
  *peer = VERIFY_RESULT(tablet_manager_->OpenOrCreateLocalCatalogTablet(
      kLocalCatalogTabletId, master::kSysCatalogTabletId, leader_uuid, leader,
      /* force_reseed= */ true, &applied_op_id));
  {
    std::lock_guard lock(mutex_);
    peer_ = *peer;
  }

  // TODO: A DDL transaction open on the source at download time leaves native intents in the copy
  // whose APPLY arrives only as a pushed external record. Not handled yet.
  {
    std::lock_guard lock(mutex_);
    applied_op_id_ = applied_op_id;
    safe_time_ = HybridTime::kInvalid;
  }
  LOG_WITH_PREFIX(INFO) << "Opened the local catalog copy at " << applied_op_id;

  PauseWhile(FLAGS_TEST_local_catalog_pause_before_leader, "before leader");
  if (Stopping()) {
    return STATUS(ShutdownInProgress, "The local catalog copy is shutting down");
  }
  RETURN_NOT_OK(tablet_manager_->MakeLocalCatalogTabletLeader(*peer));
  SetState(LocalCatalogCopyState::kOpen);
  metrics_->bootstraps->Increment();
  return Status::OK();
}

Status LocalCatalogCopy::WaitForInitDbDone() {
  // The copy of a system catalog that initdb is still writing would miss the rest of initdb and
  // the initial snapshot restore, which replaces the tablet's files.
  for (;;) {
    const auto timeout = MasterRpcTimeout();
    const auto leader = VERIFY_RESULT(FindMasterLeader(timeout));
    master::MasterAdminProxy proxy(&finder_->get_proxy_cache(), leader);
    master::IsInitDbDoneRequestPB req;
    master::IsInitDbDoneResponsePB resp;
    rpc::RpcController controller;
    controller.set_timeout(timeout);
    RETURN_NOT_OK(proxy.IsInitDbDone(req, &resp, &controller));
    SCHECK(
        !resp.has_error(), IllegalState,
        Format("IsInitDbDone failed: $0", resp.error().ShortDebugString()));
    if (resp.done()) {
      SCHECK(
          !resp.has_initdb_error() || resp.initdb_error().empty(), IllegalState,
          Format("initdb failed: $0", resp.initdb_error()));
      return Status::OK();
    }
    VLOG_WITH_PREFIX(1) << "initdb is not done";
    if (!WaitUnlessStopped(kInitDbPollInterval)) {
      return STATUS(ShutdownInProgress, "The local catalog copy is shutting down");
    }
  }
}

Result<HostPort> LocalCatalogCopy::FindMasterLeader(MonoDelta timeout) {
  // The tserver's master addresses change when masters are added or replaced.
  finder_->set_master_addresses(server_->options().GetMasterAddresses());
  const auto leader = VERIFY_RESULT(finder_->UpdateMasterLeaderHostPort(timeout));
  {
    std::lock_guard lock(mutex_);
    master_leader_ = leader;
  }
  return leader;
}

Result<std::string> LocalCatalogCopy::GetPeerUuid(const HostPort& host_port) {
  server::GenericServiceProxy proxy(&finder_->get_proxy_cache(), host_port);
  server::GetStatusRequestPB req;
  server::GetStatusResponsePB resp;
  rpc::RpcController controller;
  controller.set_timeout(MasterRpcTimeout());
  RETURN_NOT_OK(proxy.GetStatus(req, &resp, &controller));
  return resp.status().node_instance().permanent_uuid();
}

Status LocalCatalogCopy::ApplyBatch(
    const PushCatalogChangesRequestPB& req, const tablet::TabletPeerPtr& peer) {
  if (PREDICT_FALSE(FLAGS_TEST_local_catalog_inject_apply_error)) {
    return STATUS(InternalError, "Injected apply error for testing");
  }
  PauseWhile(FLAGS_TEST_local_catalog_pause_apply, "in apply");
  return ApplyRecords(req.records(), peer);
}

Status LocalCatalogCopy::ApplyRecords(
    const google::protobuf::RepeatedPtrField<cdc::CDCRecordPB>& records,
    const tablet::TabletPeerPtr& peer) {
  std::unique_ptr<XClusterWriteInterface> write_strategy;
  ResetWriteInterface(&write_strategy);

  auto flush_pending = [&]() -> Status {
    while (auto write_request = write_strategy->FetchNextRequest()) {
      RETURN_NOT_OK(WriteBatchToLocalTablet(write_request, peer));
    }
    return Status::OK();
  };

  for (const auto& record : records) {
    switch (record.operation()) {
      case cdc::CDCRecordPB::WRITE:
      case cdc::CDCRecordPB::DELETE:
      case cdc::CDCRecordPB::APPLY: {
        const ProcessRecordInfo info{
            .tablet_id = kLocalCatalogTabletId,
            .schema_versions_map = {},
            .colocation_id = kColocationIdNotSet,
        };
        RETURN_NOT_OK(write_strategy->ProcessRecord(info, record));
        break;
      }
      case cdc::CDCRecordPB::CHANGE_METADATA: {
        // Flush buffered writes before applying the schema change.
        RETURN_NOT_OK(flush_pending());
        ResetWriteInterface(&write_strategy);
        RETURN_NOT_OK(ApplyChangeMetadataRecord(record, peer));
        break;
      }
      case cdc::CDCRecordPB::SPLIT_OP:
        return STATUS(IllegalState, "SPLIT_OP in system catalog push");
      default:
        return STATUS_FORMAT(
            IllegalState, "Unexpected CDC op type $0 in system catalog push",
            record.operation());
    }
  }

  RETURN_NOT_OK(flush_pending());
  return Status::OK();
}

Status LocalCatalogCopy::WriteBatchToLocalTablet(
    const std::shared_ptr<WriteRequestMsg>& write_request, const tablet::TabletPeerPtr& peer) {
  auto tablet = VERIFY_RESULT(peer->shared_tablet());
  auto response = rpc::MakeSharedMessage<WriteResponseMsg>();
  auto query = std::make_unique<tablet::WriteQuery>(
      peer->LeaderTerm(),
      CoarseMonoClock::Now() +
          std::chrono::milliseconds(FLAGS_local_catalog_apply_write_timeout_ms),
      peer.get(), tablet, nullptr, response.get());
  query->set_client_request(std::cref(*write_request));
  Synchronizer sync;
  query->set_callback(sync.AsStdStatusCallback());
  peer->WriteAsync(std::move(query));
  RETURN_NOT_OK(sync.Wait());
  if (response->has_error()) {
    return StatusFromPB(response->error().status());
  }
  return Status::OK();
}

Status LocalCatalogCopy::ApplyChangeMetadataRecord(
    const cdc::CDCRecordPB& record, const tablet::TabletPeerPtr& peer) {
  auto tablet = VERIFY_RESULT(peer->shared_tablet());
  const auto leader_term = peer->LeaderTerm();
  auto operation =
      std::make_unique<tablet::ChangeMetadataOperation>(tablet, peer->log());
  auto* request = operation->AllocateRequest(record.change_metadata_request());
  // AllocateRequest overrides use_mvcc with FLAGS_change_metadata_use_mvcc; restore the
  // master's decision so the copy mirrors the master's behavior exactly.
  request->set_use_mvcc(record.change_metadata_request().use_mvcc());
  request->dup_tablet_id(kLocalCatalogTabletId);
  Synchronizer synchronizer;
  operation->set_completion_callback(synchronizer.AsStdStatusCallback());
  peer->Submit(std::move(operation), leader_term);
  return synchronizer.Wait();
}

}  // namespace yb::tserver
