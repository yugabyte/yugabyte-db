// Licensed to the Apache Software Foundation (ASF) under one
// or more contributor license agreements.  See the NOTICE file
// distributed with this work for additional information
// regarding copyright ownership.  The ASF licenses this file
// to you under the Apache License, Version 2.0 (the
// "License"); you may not use this file except in compliance
// with the License.  You may obtain a copy of the License at
//
//   http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing,
// software distributed under the License is distributed on an
// "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY
// KIND, either express or implied.  See the License for the
// specific language governing permissions and limitations
// under the License.
//
// The following only applies to changes made to this file as part of YugabyteDB development.
//
// Portions Copyright (c) YugabyteDB, Inc.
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

#include "yb/rpc/rpc.h"

#include <functional>
#include <string>
#include <thread>

#include "yb/ash/wait_state.h"

#include "yb/rpc/messenger.h"
#include "yb/rpc/rpc_header.pb.h"
#include "yb/rpc/thread_pool.h"

#include "yb/util/callsite_profiling.h"
#include "yb/util/flags.h"
#include "yb/util/format.h"
#include "yb/util/logging.h"
#include "yb/util/random_util.h"
#include "yb/util/source_location.h"
#include "yb/util/status_format.h"
#include "yb/util/trace.h"
#include "yb/util/tsan_util.h"
#include "yb/util/unique_lock.h"

using namespace std::literals;
using namespace std::placeholders;

DEFINE_UNKNOWN_int64(rpcs_shutdown_timeout_ms, 30000 * yb::kTimeMultiplier,
             "Timeout for a batch of multiple RPCs invoked in parallel to shutdown.");
DEFINE_UNKNOWN_int64(rpcs_shutdown_extra_delay_ms, 5000 * yb::kTimeMultiplier,
             "Extra allowed time for a single RPC command to complete after its deadline.");
DEFINE_UNKNOWN_int32(min_backoff_ms_exponent, 7,
             "Min amount of backoff delay if the server responds with TOO BUSY (default: 128ms). "
             "Set this to some amount, during which the server might have recovered.");
DEFINE_UNKNOWN_int32(max_backoff_ms_exponent, 16,
             "Max amount of backoff delay if the server responds with TOO BUSY (default: 64 sec). "
             "Set this to some duration, past which you are okay having no backoff for a Ddos "
             "style build-up, during times when the server is overloaded, and unable to recover.");

DEFINE_UNKNOWN_int32(linear_backoff_ms, 1,
             "Number of milliseconds added to delay while using linear backoff strategy.");

TAG_FLAG(min_backoff_ms_exponent, hidden);
TAG_FLAG(min_backoff_ms_exponent, advanced);
TAG_FLAG(max_backoff_ms_exponent, hidden);
TAG_FLAG(max_backoff_ms_exponent, advanced);

namespace yb {

using std::string;

namespace rpc {

namespace {

// Runs the functor inline if the pool rejects or drops the task on shutdown, so the RPC still
// finishes and its retrier leaves kRunning.
template <class F>
class MustRunTask : public ThreadPoolTask {
 public:
  explicit MustRunTask(F&& f) : f_(std::move(f)) {}

  void Run() override { f_(); }

  void Done(const Status& status) override {
    if (!status.ok()) {
      f_();
    }
    delete this;
  }

 private:
  F f_;
};

} // namespace

RpcCommand::RpcCommand() : trace_(Trace::MaybeGetNewTraceForParent(Trace::CurrentTrace())) {
}

RpcCommand::~RpcCommand() {}

RpcRetrier::RpcRetrier(CoarseTimePoint deadline, Messenger* messenger, ProxyCache* proxy_cache)
    : start_(CoarseMonoClock::now()),
      deadline_(deadline),
      messenger_(messenger),
      proxy_cache_(*proxy_cache) {
  DCHECK(deadline != CoarseTimePoint());
}

bool RpcRetrier::HandleResponse(
    RpcCommand* rpc, Status* out_status, RetryWhenBusy retry_when_busy) {
  DCHECK_ONLY_NOTNULL(rpc);
  DCHECK_ONLY_NOTNULL(out_status);

  // Always retry a TOO_BUSY error.
  Status controller_status = controller_.status();
  if (controller_status.IsRemoteError() && retry_when_busy) {
    const ErrorStatusPB* err = controller_.error_response();
    if (err &&
        err->has_code() &&
        err->code() == ErrorStatusPB::ERROR_SERVER_TOO_BUSY) {
      // Doubling is for a server that may be down; one that said how long to wait knows better.
      auto status = err->has_retry_after_ms()
          ? DelayedRetry(rpc, controller_status,
                         MonoDelta::FromMilliseconds(err->retry_after_ms()))
          : DelayedRetry(rpc, controller_status, BackoffStrategy::kExponential);
      if (!status.ok()) {
        *out_status = status;
        return false;
      }
      return true;
    }
  }

  *out_status = controller_status;
  return false;
}

Status RpcRetrier::DelayedRetry(
    RpcCommand* rpc, const Status& why_status, BackoffStrategy strategy) {
  // Add some jitter to the retry delay.
  //
  // If the delay causes us to miss our deadline, RetryCb will fail the
  // RPC on our behalf.
  // makes the call redundant by then.
  if (strategy == BackoffStrategy::kExponential) {
    retry_delay_ = fit_bounds<MonoDelta>(
        retry_delay_ * 2,
        1ms * (1ULL << (FLAGS_min_backoff_ms_exponent + 1)),
        1ms * (1ULL << FLAGS_max_backoff_ms_exponent));
  } else {
    retry_delay_ += 1ms * FLAGS_linear_backoff_ms;
  }

  return DoDelayedRetry(rpc, why_status);
}

Status RpcRetrier::DelayedRetry(RpcCommand* rpc, const Status& why_status, MonoDelta add_delay) {
  retry_delay_ += add_delay;
  return DoDelayedRetry(rpc, why_status);
}

Status RpcRetrier::DoDelayedRetry(RpcCommand* rpc, const Status& why_status) {
  if (!why_status.ok() && (last_error_.ok() || last_error_.IsTimedOut())) {
    last_error_ = why_status;
  }
  attempt_num_++;

  RpcRetrierState expected_state = RpcRetrierState::kIdle;
  while (!state_.compare_exchange_strong(expected_state, RpcRetrierState::kScheduling)) {
    if (expected_state == RpcRetrierState::kFinished) {
      auto status = STATUS_FORMAT(IllegalState, "Retry of finished command: $0", rpc);
      LOG(WARNING) << status;
      return status;
    }
    if (expected_state == RpcRetrierState::kWaiting) {
      auto status = STATUS_FORMAT(IllegalState, "Retry of already waiting command: $0", rpc);
      LOG(WARNING) << status;
      return status;
    }
  }

  auto retain_rpc = rpc->shared_from_this();
  auto task_id_result = messenger_->ScheduleOnReactor(
      std::bind(&RpcRetrier::DoRetry, this, rpc, _1),
      retry_delay_ + MonoDelta::FromMilliseconds(RandomUniformInt(0, 4)),
      SOURCE_LOCATION());

  // Scheduling state can be changed only in this method, so we expected both exchanges below to
  // succeed.
  expected_state = RpcRetrierState::kScheduling;
  if (!task_id_result.ok()) {
    task_id_.store(kInvalidTaskId, std::memory_order_release);
    CHECK(state_.compare_exchange_strong(
        expected_state, RpcRetrierState::kFinished, std::memory_order_acq_rel));
    return task_id_result.status();
  }
  task_id_.store(*task_id_result, std::memory_order_release);
  CHECK(state_.compare_exchange_strong(
      expected_state, RpcRetrierState::kWaiting, std::memory_order_acq_rel));
  return Status::OK();
}

void RpcRetrier::DoRetry(RpcCommand* rpc, const Status& status) {
  auto retain_rpc = rpc->shared_from_this();

  RpcRetrierState expected_state = RpcRetrierState::kWaiting;
  bool run = state_.compare_exchange_strong(expected_state, RpcRetrierState::kRunning);
  // There is very rare case when we get here before switching from scheduling to waiting state.
  // It happens only during shutdown, when it invoked soon after we scheduled retry.
  // So we are doing busy wait here, to avoid overhead in general case.
  while (!run && expected_state == RpcRetrierState::kScheduling) {
    expected_state = RpcRetrierState::kWaiting;
    run = state_.compare_exchange_strong(expected_state, RpcRetrierState::kRunning);
    if (run) {
      break;
    }
    std::this_thread::sleep_for(1ms);
  }
  task_id_ = kInvalidTaskId;

  // DoRetry runs on a reactor, while SendRpc and Finished may run callbacks that block (e.g. a
  // commit callback making sync RPCs). A blocked reactor stalls every connection it serves.
  ThreadPool* pool = nullptr;
  switch (controller_.invoke_callback_mode()) {
    case InvokeCallbackMode::kReactorThread:
      break;
    case InvokeCallbackMode::kThreadPoolNormal:
      pool = &messenger_->ThreadPool(ServicePriority::kNormal);
      break;
    case InvokeCallbackMode::kThreadPoolHigh:
      pool = &messenger_->ThreadPool(ServicePriority::kHigh);
      break;
  }
  auto finish = [this, rpc, retain_rpc, run, expected_state, status] {
    FinishRetry(rpc, run, expected_state, status);
  };
  if (pool) {
    // On failure, Done runs the task inline.
    pool->Enqueue(new MustRunTask<decltype(finish)>(std::move(finish)));
  } else {
    finish();
  }
}

void RpcRetrier::FinishRetry(
    RpcCommand* rpc, bool run, RpcRetrierState state, const Status& status) {
  // Covers all exits: SendRpc as well as both Finished paths, whose callbacks may send more RPCs.
  dist_trace::ScopedAdoptSpan parent_scope(trace_parent_);

  if (!run) {
    auto abort_status = STATUS_FORMAT(
        Aborted, "$0 aborted: $1", rpc->ToString(), yb::rpc::ToString(state));
    VTRACE_TO(1, rpc->trace(), "Rpc Finished with status $0", abort_status.ToString());
    rpc->Finished(abort_status);
    return;
  }
  Status new_status = status;
  if (new_status.ok()) {
    // Has this RPC timed out?
    if (deadline_ != CoarseTimePoint::max()) {
      auto now = CoarseMonoClock::Now();
      if (deadline_ < now) {
        string err_str = Format("$0 passed its deadline $1 (passed $2 of $3)",
                                *rpc, deadline_, now - start_, deadline_ - start_);
        if (!last_error_.ok()) {
          err_str += Format(": $0", last_error_.ToString());
        }
        new_status = STATUS(TimedOut, err_str);
      }
    }
  }
  if (new_status.ok()) {
    controller_.Reset();
    VTRACE_TO(1, rpc->trace(), "Sending Rpc");
    rpc->SendRpc();
  } else {
    // Service unavailable here means that we failed to schedule delayed task, i.e. reactor
    // is shut down.
    if (new_status.IsServiceUnavailable()) {
      new_status = STATUS_FORMAT(Aborted, "Aborted because of $0", new_status);
    }
    VTRACE_TO(1, rpc->trace(), "Rpc Finished with status $0", new_status.ToString());
    rpc->Finished(new_status);
  }
  auto expected_state = RpcRetrierState::kRunning;
  state_.compare_exchange_strong(expected_state, RpcRetrierState::kIdle);
}

RpcRetrier::~RpcRetrier() {
  auto task_id = task_id_.load(std::memory_order_acquire);
  auto state = state_.load(std::memory_order_acquire);

  LOG_IF(
      DFATAL,
      (kInvalidTaskId != task_id) ||
          (RpcRetrierState::kFinished != state && RpcRetrierState::kIdle != state))
      << "Destroying RpcRetrier in invalid state: " << ToString();
}

void RpcRetrier::Abort() {
  RpcRetrierState expected_state = RpcRetrierState::kIdle;
  while (!state_.compare_exchange_weak(expected_state, RpcRetrierState::kFinished)) {
    if (expected_state == RpcRetrierState::kFinished) {
      break;
    }
    if (expected_state != RpcRetrierState::kWaiting) {
      expected_state = RpcRetrierState::kIdle;
    }
    std::this_thread::sleep_for(10ms);
  }
  for (;;) {
    auto task_id = task_id_.load(std::memory_order_acquire);
    if (task_id == kInvalidTaskId) {
      break;
    }
    messenger_->AbortOnReactor(task_id);
    std::this_thread::sleep_for(10ms);
  }
}

std::string RpcRetrier::ToString() const {
  return Format("{ task_id: $0 state: $1 deadline: $2 (passed $3 of $4) }",
                task_id_.load(std::memory_order_acquire),
                state_.load(std::memory_order_acquire),
                deadline_, CoarseMonoClock::Now() - start_, deadline_ - start_);
}

RpcController* RpcRetrier::PrepareController() {
  controller_.set_timeout(deadline_ - CoarseMonoClock::now());
  return &controller_;
}

void Rpc::ScheduleRetry(const Status& status) {
  auto retry_status = mutable_retrier()->DelayedRetry(this, status);
  if (!retry_status.ok()) {
    LOG(WARNING) << "Failed to schedule retry: " << retry_status;
    VTRACE_TO(1, trace(), "Rpc Finished with status $0", retry_status.ToString());
    Finished(retry_status);
  }
}

Rpcs::Rpcs(std::mutex* mutex) {
  if (mutex) {
    mutex_ = mutex;
  } else {
    mutex_holder_.emplace();
    mutex_ = &mutex_holder_.value();
  }
}

CoarseTimePoint Rpcs::DoRequestAbortAll(RequestShutdown shutdown) {
  std::vector<Calls::value_type> calls;
  auto deadline = CoarseMonoClock::now() + FLAGS_rpcs_shutdown_timeout_ms * 1ms;
  {
    std::lock_guard lock(*mutex_);
    if (!shutdown_) {
      shutdown_ = shutdown;
      calls.assign(calls_.begin(), calls_.end());
      // It takes some time to complete rpc command after its deadline has passed.
      // So we add extra time for it.
      auto single_call_extra_delay = std::chrono::milliseconds(FLAGS_rpcs_shutdown_extra_delay_ms);
      for (auto& call : calls) {
        CHECK(call);
        deadline = std::max(deadline, call->deadline() + single_call_extra_delay);
      }
      if (shutdown) {
        shutdown_deadline_ = deadline;
      }
    } else if (shutdown) {
      CHECK(calls_.empty());
    }
  }

  for (auto& call : calls) {
    CHECK(call);
    call->Abort();
  }

  return deadline;
}

void Rpcs::StartShutdown() {
  DoRequestAbortAll(RequestShutdown::kTrue);
}

void Rpcs::CompleteShutdown() {
  {
    UniqueLock lock(*mutex_);
    while (!calls_.empty()) {
      LOG(INFO) << "Waiting calls: " << calls_.size();
      if (cond_.wait_until(GetLockForCondition(lock), shutdown_deadline_) ==
              std::cv_status::timeout) {
        break;
      }
    }
    CHECK(calls_.empty()) << "Calls: " << AsString(calls_);
  }
}

void Rpcs::Shutdown() {
  StartShutdown();
  CompleteShutdown();
}

void Rpcs::Register(RpcCommandPtr call, Handle* handle) {
  if (*handle == calls_.end()) {
    *handle = Register(std::move(call));
  }
}

Rpcs::Handle Rpcs::Register(RpcCommandPtr call) {
  std::lock_guard lock(*mutex_);
  if (shutdown_) {
    call->Abort();
    return InvalidHandle();
  }
  calls_.push_back(std::move(call));
  return --calls_.end();
}

bool Rpcs::RegisterAndStart(RpcCommandPtr call, Handle* handle) {
  CHECK(*handle == calls_.end());
  Register(std::move(call), handle);
  if (*handle == InvalidHandle()) {
    return false;
  }

  VTRACE_TO(1, (***handle).trace(), "Sending Rpc");
  (***handle).SendRpc();
  return true;
}

Status Rpcs::RegisterAndStartStatus(RpcCommandPtr call, Handle* handle) {
  if (RegisterAndStart(call, handle)) {
    return Status::OK();
  }
  return STATUS(InternalError, "Failed to send RPC");
}

RpcCommandPtr Rpcs::Unregister(Handle* handle) {
  if (*handle == calls_.end()) {
    return RpcCommandPtr();
  }
  auto result = **handle;
  {
    std::lock_guard lock(*mutex_);
    calls_.erase(*handle);
    YB_PROFILE(cond_.notify_one());
  }
  *handle = calls_.end();
  return result;
}

Rpcs::Handle Rpcs::Prepare() {
  std::lock_guard lock(*mutex_);
  if (shutdown_) {
    return InvalidHandle();
  }
  calls_.emplace_back();
  return --calls_.end();
}

void Rpcs::RequestAbortAll() {
  DoRequestAbortAll(RequestShutdown::kFalse);
}

} // namespace rpc
} // namespace yb
