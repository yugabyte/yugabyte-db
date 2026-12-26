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

#include "yb/tserver/pg_request_sequencer.h"

#include <atomic>
#include <condition_variable>
#include <map>
#include <tuple>
#include <type_traits>
#include <variant>

#include "yb/gutil/map-util.h"

#include "yb/tserver/pg_client_session.h"
#include "yb/tserver/pg_session_guard.h"

#include "yb/util/debug-util.h"
#include "yb/util/enums.h"
#include "yb/util/logging.h"
#include "yb/util/scope_exit.h"
#include "yb/util/status_format.h"
#include "yb/util/strongly_typed_bool.h"
#include "yb/util/tostring.h"

namespace yb::tserver {
namespace {

YB_STRONGLY_TYPED_BOOL(IsRegularCheck);

using SerialNo = PgRequestSequencer::SequenceNum::SerialNo;
using Executor = PgRequestSequencer::Executor;
using ExecutorWithGuard = PgRequestSequencer::ExecutorWithGuard;
using SessionWithGuard = PgRequestSequencer::SessionWithGuard;

Status MakeRequestRejectStatus(SerialNo serial_no) {
  return STATUS_FORMAT(
      TimedOut, "Predecessor request for $0 was not applied in time", serial_no);
}

static const auto kShutdownStatus = STATUS(ShutdownInProgress, "Shutting down");

class AsyncExecution {
  template <class S, class Self>
  [[nodiscard]] auto* Get(this Self& self) {
    return std::get_if<S>(&self.executor_);
  }

 public:
  AsyncExecution(Executor&& executor, CoarseTimePoint deadline)
      : executor_{std::move(executor)}, deadline_{deadline} {}

  AsyncExecution(ExecutorWithGuard&& executor, CoarseTimePoint deadline)
      : executor_{std::move(executor)}, deadline_{deadline} {}

  [[nodiscard]] bool TryExecute(
      PgClientSession& session, CoarseTimePoint now, SerialNo serial_no,
      ExecutorWithGuard* detached_executor) {
    DCHECK(!detached_executor || !*detached_executor);
    if (deadline_ <= now) {
      Execute(MakeRequestRejectStatus(serial_no));
    } else if (auto* executor = Get<ExecutorWithGuard>(); executor) {
      if (!detached_executor) {
        return false;
      }
      *detached_executor = std::move(*executor);
    } else {
      (*DCHECK_NOTNULL(Get<Executor>()))(session);
    }
    return true;
  }

  void Execute(const Status& status) {
    DCHECK(!status.ok());
    if (const auto* executor = Get<ExecutorWithGuard>(); executor) {
      (*executor)(status);
    } else {
      (*DCHECK_NOTNULL(Get<Executor>()))(status);
    }
  }

 private:
  std::variant<Executor, ExecutorWithGuard> executor_;
  CoarseTimePoint deadline_;
};

struct PlaceholderState {
  explicit PlaceholderState(CoarseTimePoint deadline_) : deadline(deadline_) {}

  CoarseTimePoint deadline;
};

struct RequestState {
  explicit RequestState(std::optional<AsyncExecution>&& async_) : async(std::move(async_)) {}

  bool is_ready_to_process{false};
  std::optional<AsyncExecution> async;
};

YB_DEFINE_ENUM(RequestKind, (kAsync)(kSync));

class PendingRequest {
  template <class S, class Self>
  [[nodiscard]] auto* Get(this Self& self) {
    return std::get_if<S>(&self.state_);
  }

 public:
  explicit PendingRequest(CoarseTimePoint wait_deadline)
      : state_(std::in_place_type<PlaceholderState>, wait_deadline) {}

  [[nodiscard]] std::optional<CoarseTimePoint> PlaceholderExpiration() const {
    const auto* state = Get<PlaceholderState>();
    return state ? std::optional(state->deadline) : std::nullopt;
  }

  [[nodiscard]] bool HasDependentRequest() const {
    return dependent_request_is_ready_to_process_;
  }

  void ConvertToRequest(PendingRequest* predecessor, std::optional<AsyncExecution>&& async) {
    DCHECK(!Get<RequestState>());
    auto& state = state_.emplace<RequestState>(std::move(async));
    if (predecessor) {
      DCHECK(!predecessor->dependent_request_is_ready_to_process_);
      predecessor->dependent_request_is_ready_to_process_ = &state.is_ready_to_process;
    } else {
      state.is_ready_to_process = true;
    }
  }

  void ConvertRequestToFakeAsync(CoarseTimePoint deadline) {
    auto* state = Get<RequestState>();
    DCHECK(state && !state->async);
    state->async.emplace(Executor{[](const auto&) {}}, deadline);
  }

  [[nodiscard]] bool TryProcess(
      PgClientSession& session, CoarseTimePoint now, SerialNo serial_no,
      ExecutorWithGuard* detached_executor = nullptr) {
    DCHECK(!detached_executor || !*detached_executor);
    if (const auto* state = Get<PlaceholderState>(); state) {
      return state->deadline <= now;
    }

    auto& state = *DCHECK_NOTNULL(Get<RequestState>());
    if (state.is_ready_to_process && state.async) {
      return state.async->TryExecute(session, now, serial_no, detached_executor);
    }
    return false;
  }

  [[nodiscard]] bool TryCompleteOnShutdown() {
    if (auto* state = Get<RequestState>(); state) {
      if (!state->is_ready_to_process) {
        state->is_ready_to_process = true;
      }
      if (!state->async) {
        dependent_request_is_ready_to_process_ = nullptr;
        return false;
      }
      state->async->Execute(kShutdownStatus);
    }
    return true;
  }

  void OnCompleted() {
    [[maybe_unused]] const auto* state = Get<RequestState>();
    DCHECK(!state || state->is_ready_to_process);
    if (dependent_request_is_ready_to_process_) {
      DCHECK(!*dependent_request_is_ready_to_process_);
      *dependent_request_is_ready_to_process_ = true;
    }
  }

  [[nodiscard]] std::optional<RequestKind> IsReadyToProcessRequest() const {
    const auto* state = Get<RequestState>();
    if (!(state && state->is_ready_to_process)) {
      return std::nullopt;
    }
    return state->async ? RequestKind::kAsync : RequestKind::kSync;
  }

 private:
  bool* dependent_request_is_ready_to_process_{nullptr};
  std::variant<PlaceholderState, RequestState> state_;
};

std::ostream& operator<<(std::ostream& str, PgRequestSequencer::SequenceNum sequence_num) {
  str << "[serial_no: " << sequence_num.serial_no;
  if (sequence_num.predecessor_serial_no) {
    str << ", predecessor: " << *sequence_num.predecessor_serial_no;
  }
  return str << "]";
}

YB_DEFINE_ENUM(PendingRequestsState, (kEmpty)(kNonEmpty)(kHasReadyAsync));

} // namespace

std::ostream& operator<<(std::ostream& str, PgRequestSequencer::LogPrefix prefix) {
  return str << "Session id " << prefix.session_id_ << ": ";
}

class PgRequestSequencer::Impl {
  using PendingRequests = std::map<SerialNo, PendingRequest>;

 public:
  Impl(CoarseDuration wait_duration, PgRequestSequencer::LogPrefix log_prefix)
      : log_prefix_(log_prefix), wait_duration_(wait_duration) {
    VLOG_WITH_PREFIX_AND_FUNC(3) << "wait_duration=" << AsString(wait_duration_);
  }

  Result<bool> TryRegisterForProcessing(SequenceNum sequence_num) {
    VLOG_WITH_PREFIX_AND_FUNC(3) << "sequence_num=" << sequence_num;
    return HandleNewRequest(&Impl::DoTryRegisterForProcessing, sequence_num);
  }

  Status RegisterForProcessing(
      SequenceNum sequence_num, PgSessionGuard& guard, CoarseTimePoint deadline) {
    VLOG_WITH_PREFIX_AND_FUNC(3)
        << "sequence_num=" << sequence_num << " deadline=" << AsString(deadline);
    std::optional<PgSessionGuard::LostOwnership> ownership;
    return HandleNewRequest(
        &Impl::DoRegisterForProcessing, sequence_num, guard, deadline, ownership);
  }

  template <class E>
  Status Enqueue(SequenceNum sequence_num, E&& executor, CoarseTimePoint deadline) {
    VLOG_WITH_PREFIX_AND_FUNC(3)
        << "sequence_num=" << sequence_num << " deadline=" << AsString(deadline);
    return HandleNewRequest(
        &Impl::DoEnqueue, sequence_num, AsyncExecution{std::forward<E>(executor), deadline});
  }

  void ProcessPending(PgClientSession& session) {
    VLOG_WITH_PREFIX_AND_FUNC(3);
    DoProcessPending(session);
  }

  void ProcessPending(SessionWithGuard info) {
    VLOG_WITH_PREFIX_AND_FUNC(3);
    const auto& [session, guard] = info;
    DCHECK(guard.OwnsLock());
    do {
      ExecutorWithGuard detached_executor;
      DoProcessPending(session, &detached_executor);
      if (!detached_executor) {
        return;
      }
      detached_executor(info);
    } while (guard.OwnsLock());
  }

  [[nodiscard]] bool IsProcessingRequired(
      IsRegularCheck is_regular_check = IsRegularCheck::kFalse) const {
    const auto value = pending_requests_state_.load(std::memory_order_acquire);
    VLOG_WITH_PREFIX_AND_FUNC(3)
        << "pending_requests_state=" << AsString(value)
        << " is_regular_check=" << AsString(is_regular_check);
    switch(value) {
      case PendingRequestsState::kEmpty:
        return false;
      case PendingRequestsState::kNonEmpty:
        return is_regular_check;
      case PendingRequestsState::kHasReadyAsync:
        return true;
    }
    FATAL_INVALID_ENUM_VALUE(PendingRequestsState, value);
  }

  void Shutdown() {
    VLOG_WITH_PREFIX_AND_FUNC(3);
    is_active_ = false;
    MarkPendingRequestsStateChanged();
    for (auto it = pending_.begin(); it != pending_.end();) {
      if (it->second.TryCompleteOnShutdown()) {
        it = DropCompleted(it);
      } else {
        ++it;
      }
    }
    UpdatePendingRequestsState();
  }

 private:
  const PgRequestSequencer::LogPrefix& LogPrefix() const { return log_prefix_; }

  void UpdatePendingRequestsState() {
    VLOG_WITH_PREFIX_AND_FUNC(3)
        << "pending_requests_state_changed_=" << pending_requests_state_changed_;
    if (!pending_requests_state_changed_) {
      return;
    }
    pending_requests_state_changed_ = false;
    auto new_state = PendingRequestsState::kEmpty;
    if (!pending_.empty()) {
      new_state = PendingRequestsState::kNonEmpty;
      auto any_request_ready = false;
      for (const auto& [_, req] : pending_) {
        if (auto ready_req_kind = req.IsReadyToProcessRequest(); ready_req_kind) {
          any_request_ready = true;
          if (ready_req_kind == RequestKind::kAsync) {
            new_state = PendingRequestsState::kHasReadyAsync;
            break;
          }
        }
      }
      if (any_request_ready) {
        sync_request_cond_.notify_all();
      }

      if (!is_active_) {
        new_state = PendingRequestsState::kEmpty;
      }
    }
    pending_requests_state_.store(new_state, std::memory_order_release);
  }

  void MarkPendingRequestsStateChanged() {
    pending_requests_state_changed_ = true;
  }

  PendingRequests::iterator DropCompleted(PendingRequests::iterator it) {
    DCHECK(it != pending_.end());
    VLOG_WITH_PREFIX_AND_FUNC(3) << "serial_no=" << it->first;
    it->second.OnCompleted();
    MarkPendingRequestsStateChanged();
    return pending_.erase(it);
  }

  Result<PendingRequests::iterator> Register(
      SequenceNum sequence_num, std::optional<AsyncExecution>&& async = {}) {
    VLOG_WITH_PREFIX_AND_FUNC(3) << "sequence_num=" << sequence_num;
    const auto& serial_no = sequence_num.serial_no;
    const auto& predecessor = sequence_num.predecessor_serial_no;
    const auto deadline = CoarseMonoClock::Now() + wait_duration_;
    auto it = pending_.end();
    if (!last_seen_ || *last_seen_ < serial_no) {
      const auto new_placeholders =
          std::views::iota(last_seen_ ? (*last_seen_ + 1) : 0, serial_no + 1);
      for (auto i : new_placeholders) {
        it = AddRequestPlaceholder(i, deadline);
      }
      if (!min_placeholder_expiration_ && new_placeholders.size() > 1) {
        min_placeholder_expiration_.emplace(deadline);
      }
      last_seen_ = serial_no;
    } else {
      it = pending_.find(serial_no);
    }
    DCHECK(it != pending_.end());
    it->second.ConvertToRequest(
        predecessor ? FindOrNull(pending_, *predecessor) : nullptr, std::move(async));
    MarkPendingRequestsStateChanged();
    return it;
  }

  [[nodiscard]] PendingRequests::iterator AddRequestPlaceholder(
      SerialNo serial_no, CoarseTimePoint deadline) {
    VLOG_WITH_PREFIX_AND_FUNC(3)
        << "serial_no: " << serial_no << ", deadline: " << ToString(deadline);
    auto ipair = pending_.emplace(
        std::piecewise_construct,
        std::forward_as_tuple(serial_no), std::forward_as_tuple(deadline));
    DCHECK(ipair.second);
    MarkPendingRequestsStateChanged();
    return ipair.first;
  }

  [[nodiscard]] bool IsAlreadyProcessed(SerialNo serial_no) const {
    return last_seen_ && serial_no <= *last_seen_ && !pending_.contains(serial_no);
  }

  Status DoEnqueue(SequenceNum sequence_num, AsyncExecution&& execution) {
    return ResultToStatus(Register(sequence_num, std::move(execution)));
  }

  Result<bool> DoTryRegisterForProcessing(SequenceNum sequence_num) {
    if (sequence_num.predecessor_serial_no &&
        !IsAlreadyProcessed(*sequence_num.predecessor_serial_no)) {
      return false;
    }
    DropCompleted(VERIFY_RESULT(Register(sequence_num)));
    return true;
  }

  Status DoRegisterForProcessing(
      SequenceNum sequence_num, PgSessionGuard& guard, CoarseTimePoint deadline,
      std::optional<PgSessionGuard::LostOwnership>& ownership) {
    DCHECK(!ownership);
    if (VERIFY_RESULT(DoTryRegisterForProcessing(sequence_num))) {
      return Status::OK();
    }
    auto it = VERIFY_RESULT(Register(sequence_num));
    auto& req = it->second;
    const auto serial_no = sequence_num.serial_no;
    auto pred = [this, serial_no, &req] {
      DCHECK(pending_.contains(serial_no))
          << "serial_no " << serial_no << " unexpectedly gone";
      return req.IsReadyToProcessRequest().has_value();
    };
    UpdatePendingRequestsState();
    auto [result, lost_ownership] = guard.WaitUntil(sync_request_cond_, deadline, pred);
    if (lost_ownership.has_value()) [[unlikely]] {
      ownership.emplace(std::move(*lost_ownership));
    }
    DCHECK(pending_.contains(serial_no));
    if (!result) {
      DCHECK(!req.IsReadyToProcessRequest());
      // The predecessor is not yet completed, current request should not be completed. Because this
      // will allow further (dependent) requests to be processed, and this will break execution
      // sequence.
      // Convert current node to a fake async executor to wait for predecessor completion.
      req.ConvertRequestToFakeAsync(deadline);
    } else {
      DropCompleted(it);
    }
    if (!is_active_) {
      return kShutdownStatus;
    }
    if (!result) {
      return MakeRequestRejectStatus(sequence_num.serial_no);
    }
    SCHECK(!ownership, TimedOut, "Failed to restore owning on session");
    return Status::OK();
  }

  bool DropExpiredPlaceholders(CoarseTimePoint now) {
    VLOG_WITH_PREFIX_AND_FUNC(5)
        << "min_placeholder_expiration_=" << ToString(min_placeholder_expiration_)
        << " now " << ToString(now);
    auto dropped = false;
    if (min_placeholder_expiration_ && *min_placeholder_expiration_ <= now) {
      min_placeholder_expiration_.reset();
      for (auto it = pending_.begin(); it != pending_.end(); ) {
        if (const auto expiration = it->second.PlaceholderExpiration(); expiration) {
          if (*expiration <= now) {
            it = DropCompleted(it);
            dropped = true;
            continue;
          }
          min_placeholder_expiration_ = *expiration;
          break;
        }
        ++it;
      }
    }
    return dropped;
  }

  template<class Member, class... Args>
  std::invoke_result_t<Member, Impl&, SequenceNum, Args...> HandleNewRequest(
      Member member, SequenceNum sequence_num, Args&&... args) {
    if (!is_active_) {
      return kShutdownStatus;
    }
    auto state_updater = ScopeExit([this] { UpdatePendingRequestsState(); });
    DropExpiredPlaceholders(CoarseMonoClock::Now());
    const auto& [serial_no, predecessor] = sequence_num;
    SCHECK(!IsAlreadyProcessed(serial_no), Expired, "Too old request $0", serial_no);
    const auto* item = FindOrNull(pending_, serial_no);
    SCHECK(
        !item || item->PlaceholderExpiration(),
        InvalidArgument, "Request $0 is already registered", serial_no);
    if (predecessor) {
      SCHECK(
          *predecessor < serial_no,
          InvalidArgument,
          "Bad request serial_no $0, predecessor $1", serial_no, *predecessor);
      item = FindOrNull(pending_, *predecessor);
      SCHECK(
          !item || !item->HasDependentRequest(),
          InvalidArgument, "Predecessor $0 is already in use", *predecessor);
    }
    return (*this.*member)(sequence_num, std::forward<Args>(args)...);
  }

  void DoProcessPending(PgClientSession& session, ExecutorWithGuard* detached_executor = nullptr) {
    VLOG_WITH_PREFIX_AND_FUNC(5) << "pending request count=" << pending_.size();
    DCHECK(!detached_executor || !*detached_executor);
    const auto state_updater = ScopeExit{[this] { UpdatePendingRequestsState(); }};
    auto has_ready_async = (pending_requests_state_.load(std::memory_order_acquire) ==
        PendingRequestsState::kHasReadyAsync);
    if (pending_requests_state_changed_) [[unlikely]] {
      LOG(DFATAL) << "Pending requests state changes expected to be published before processing";
      has_ready_async = true;
    }
    const auto now = CoarseMonoClock::Now();
    if (has_ready_async || DropExpiredPlaceholders(now)) {
      for (auto it = pending_.begin(); it != pending_.end();) {
        if (it->second.TryProcess(session, now, it->first, detached_executor)) {
          VLOG_WITH_PREFIX(5) << "request with serial_no=" << it->first << " processed";
          it = DropCompleted(it);
          if (detached_executor && *detached_executor) {
            return;
          }
        } else {
          ++it;
        }
      }
    }
  }

  const PgRequestSequencer::LogPrefix log_prefix_;
  const CoarseDuration wait_duration_;
  std::condition_variable sync_request_cond_;
  bool is_active_{true};
  std::optional<SerialNo> last_seen_;
  PendingRequests pending_;
  bool pending_requests_state_changed_{false};
  std::atomic<PendingRequestsState> pending_requests_state_{PendingRequestsState::kEmpty};
  std::optional<CoarseTimePoint> min_placeholder_expiration_;
};

PgRequestSequencer::PgRequestSequencer(CoarseDuration wait_duration, LogPrefix log_prefix)
    : impl_(new Impl(wait_duration, log_prefix)) {}

PgRequestSequencer::~PgRequestSequencer() = default;

void PgRequestSequencer::ProcessPending(PgClientSession& session) {
  impl_->ProcessPending(session);
}

void PgRequestSequencer::ProcessPending(SessionWithGuard info) {
  impl_->ProcessPending(info);
}

bool PgRequestSequencer::IsProcessingRequiredRegularCheck() const {
  return impl_->IsProcessingRequired(IsRegularCheck::kTrue);
}

bool PgRequestSequencer::IsProcessingRequired() const {
  return impl_->IsProcessingRequired();
}

Result<bool> PgRequestSequencer::TryRegisterForProcessing(SequenceNum req) {
  return impl_->TryRegisterForProcessing(req);
}

Status PgRequestSequencer::RegisterForProcessing(
    SequenceNum req, PgSessionGuard& guard, CoarseTimePoint deadline) {
  return impl_->RegisterForProcessing(req, guard, deadline);
}

Status PgRequestSequencer::Enqueue(
    SequenceNum seq_num, Executor&& executor, CoarseTimePoint deadline) {
  return impl_->Enqueue(seq_num, std::move(executor), deadline);
}

Status PgRequestSequencer::Enqueue(
    SequenceNum seq_num, ExecutorWithGuard&& executor, CoarseTimePoint deadline) {
  return impl_->Enqueue(seq_num, std::move(executor), deadline);
}

void PgRequestSequencer::Shutdown() {
  impl_->Shutdown();
}

} // namespace yb::tserver
