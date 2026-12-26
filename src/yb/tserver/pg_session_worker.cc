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

#include "yb/tserver/pg_session_worker.h"

#include <algorithm>
#include <ranges>

#include "yb/gutil/sysinfo.h"

#include "yb/util/flags.h"
#include "yb/util/scope_exit.h"
#include "yb/util/status_format.h"
#include "yb/util/thread_restrictions.h"

DEFINE_NON_RUNTIME_uint32(pg_client_session_num_workers, 0,
    "Number of threads that serve all PG client sessions of a tserver when "
    "pg_client_session_use_workers is set. 0 means the number of CPUs.");

namespace yb::tserver {

namespace {

const auto kShutdownStatus = STATUS(ShutdownInProgress, "Shutting down");

thread_local PgSessionWorker* current_worker = nullptr;
thread_local const PgSessionQueue* current_blocking_queue = nullptr;

} // namespace

//--------------------------------------------------------------------------------------------------
// PgSessionWorker
//--------------------------------------------------------------------------------------------------

PgSessionWorker::PgSessionWorker(size_t index, PgSessionDoorbellHolder&& doorbell)
    : index_(index), doorbell_(std::move(doorbell)) {}

Result<std::unique_ptr<PgSessionWorker>> PgSessionWorker::Create(
    const std::string& instance_id, size_t index) {
  auto doorbell = VERIFY_RESULT(PgSessionDoorbellHolder::Make(instance_id, index, Create::kTrue));
  std::unique_ptr<PgSessionWorker> result(new PgSessionWorker(index, std::move(doorbell)));
  result->thread_ = VERIFY_RESULT(Thread::Make(
      "pg_session", Format("pg_session_$0", index), &PgSessionWorker::Run, result.get()));
  return result;
}

PgSessionWorker::~PgSessionWorker() {
  Shutdown();
}

void PgSessionWorker::Shutdown() {
  if (!thread_ || stop_.exchange(true)) {
    return;
  }
  WARN_NOT_OK(doorbell_.Wake(), "Failed to wake PG session worker");
  thread_->Join();
}

bool PgSessionWorker::IsCurrent() const {
  return current_worker == this;
}

PgSessionWorker* PgSessionWorker::Current() {
  return current_worker;
}

void PgSessionWorker::Post(std::function<void()> functor) {
  {
    std::lock_guard lock(mutex_);
    queue_.push_back(std::move(functor));
  }
  WARN_NOT_OK(doorbell_.Wake(), "Failed to wake PG session worker");
}

void PgSessionWorker::Resume(std::coroutine_handle<> handle) {
  if (IsCurrent()) {
    local_queue_.push_back(handle);
    return;
  }
  {
    std::lock_guard lock(mutex_);
    resume_queue_.push_back(handle);
  }
  WARN_NOT_OK(doorbell_.Wake(), "Failed to wake PG session worker");
}

PgSessionWorker::TimerId PgSessionWorker::AddTimer(
    CoarseTimePoint time, std::function<void()> functor) {
  DCHECK(IsCurrent());
  TimerId id{time, ++last_timer_id_};
  timers_.emplace(id, std::move(functor));
  return id;
}

void PgSessionWorker::CancelTimer(const TimerId& id) {
  DCHECK(IsCurrent());
  timers_.erase(id);
}

std::optional<size_t> PgSessionWorker::AllocateSlot(std::function<void()> listener) {
  std::lock_guard lock(slots_mutex_);
  size_t slot;
  if (!free_slots_.empty()) {
    slot = free_slots_.back();
    free_slots_.pop_back();
  } else if (num_slots_ < PgSessionDoorbellHolder::kNumSlots) {
    slot = num_slots_++;
  } else {
    return std::nullopt;
  }
  listeners_[slot] = std::make_shared<std::function<void()>>(std::move(listener));
  return slot;
}

void PgSessionWorker::FreeSlot(size_t slot) {
  DCHECK(IsCurrent());
  std::lock_guard lock(slots_mutex_);
  listeners_.erase(slot);
  free_slots_.push_back(slot);
}

void PgSessionWorker::Run() {
  current_worker = this;
  // Checked in debug builds only. Mutexes are not covered.
  ThreadRestrictions::SetWaitAllowed(false);
  ThreadRestrictions::SetIOAllowed(false);
  for (;;) {
    auto progress = RunQueued();
    progress |= RunSlots();
    progress |= RunTimers();
    if (progress) {
      continue;
    }
    if (stop_.load()) {
      break;
    }
    // A producer publishes its work before it wakes the doorbell, so nothing is missed between the
    // checks above and this wait.
    doorbell_.Wait(timers_.empty() ? CoarseTimePoint::max() : timers_.begin()->first.first);
  }
  current_worker = nullptr;
}

bool PgSessionWorker::RunQueued() {
  std::vector<std::function<void()>> queue;
  std::vector<std::coroutine_handle<>> resume_queue;
  {
    std::lock_guard lock(mutex_);
    queue.swap(queue_);
    resume_queue.swap(resume_queue_);
  }
  const auto progress = !queue.empty() || !resume_queue.empty() || !local_queue_.empty();
  for (const auto& handle : resume_queue) {
    handle.resume();
  }
  for (auto& functor : queue) {
    functor();
    // Free what the functor keeps before the next one runs.
    functor = nullptr;
  }
  while (!local_queue_.empty()) {
    auto handle = local_queue_.front();
    local_queue_.pop_front();
    handle.resume();
  }
  return progress;
}

bool PgSessionWorker::RunSlots() {
  return doorbell_.TakeRung([this](size_t slot) {
    std::shared_ptr<std::function<void()>> listener;
    {
      std::lock_guard lock(slots_mutex_);
      auto it = listeners_.find(slot);
      if (it == listeners_.end()) {
        return;
      }
      listener = it->second;
    }
    (*listener)();
  });
}

bool PgSessionWorker::RunTimers() {
  auto progress = false;
  while (!timers_.empty() && timers_.begin()->first.first <= CoarseMonoClock::now()) {
    auto functor = std::move(timers_.begin()->second);
    timers_.erase(timers_.begin());
    functor();
    progress = true;
  }
  return progress;
}

//--------------------------------------------------------------------------------------------------
// PgSessionQueue
//--------------------------------------------------------------------------------------------------

void PgSessionTurn::End() {
  if (queue_) {
    std::exchange(queue_, nullptr)->EndTurn();
  }
}

PgSessionQueue::PgSessionQueue(
    uint64_t session_id, PgSessionWorker& worker, YBThreadPool& blocking_pool,
    CoarseDuration max_reorder_wait)
    : session_id_(session_id), worker_(worker), blocking_pool_(blocking_pool),
      max_reorder_wait_(max_reorder_wait) {}

PgSessionQueue::~PgSessionQueue() {
  LOG_IF(DFATAL, !Idle()) << "Session " << session_id_ << " destroyed with running requests";
}

std::shared_ptr<void> PgSessionQueue::TrackRequest() {
  running_requests_.fetch_add(1);
  return {static_cast<void*>(this), [this](void*) { running_requests_.fetch_sub(1); }};
}

bool PgSessionQueue::TurnAwaiter::await_ready() {
  DCHECK(queue.worker_.IsCurrent());
  if (queue.closing_ && !for_close) {
    return true;
  }
  if (queue.busy_) {
    return false;
  }
  queue.busy_ = true;
  granted = true;
  return true;
}

void PgSessionQueue::TurnAwaiter::await_suspend(std::coroutine_handle<> handle_) {
  handle = handle_;
  if (for_close) {
    queue.waiters_.push_front(this);
  } else {
    queue.waiters_.push_back(this);
  }
}

Result<PgSessionTurn> PgSessionQueue::TurnAwaiter::await_resume() {
  if (!granted) {
    return kShutdownStatus;
  }
  return PgSessionTurn(&queue);
}

void PgSessionQueue::EndTurn() {
  DCHECK(worker_.IsCurrent());
  DCHECK(busy_);
  while (!waiters_.empty()) {
    auto* waiter = waiters_.front();
    waiters_.pop_front();
    waiter->granted = !closing_ || waiter->for_close;
    // The waiter is resumed by the loop of the worker, not from here, so the state of the caller
    // does not change under it.
    worker_.Resume(waiter->handle);
    if (waiter->granted) {
      return;
    }
  }
  busy_ = false;
}

void PgSessionQueue::BlockingTask::Run() {
  current_blocking_queue = &queue_;
  functor_();
  current_blocking_queue = nullptr;
}

void PgSessionQueue::BlockingTask::Done(const Status& status) {
  done.Set(status);
}

const PgSessionQueue* PgSessionQueue::CurrentBlocking() {
  return current_blocking_queue;
}

Status PgSessionQueue::RegisterArrival(uint64_t serial_no, std::optional<uint64_t> predecessor) {
  const auto now = CoarseMonoClock::now();
  // Give up on requests that did not arrive in time.
  while (!not_started_.empty()) {
    const auto& [first_serial_no, state] = *not_started_.begin();
    if (!state.give_up_time || *state.give_up_time > now) {
      break;
    }
    Started(first_serial_no);
  }

  if (predecessor) {
    SCHECK_LT(
        *predecessor, serial_no, InvalidArgument,
        Format("Bad request serial_no $0, predecessor $1", serial_no, *predecessor));
    auto it = not_started_.find(*predecessor);
    SCHECK(
        it == not_started_.end() || !it->second.successor, InvalidArgument,
        Format("Predecessor $0 is already in use", *predecessor));
  }

  if (last_seen_serial_no_ && serial_no <= *last_seen_serial_no_) {
    auto it = not_started_.find(serial_no);
    SCHECK(it != not_started_.end(), Expired, Format("Too old request $0", serial_no));
    SCHECK(
        it->second.give_up_time, InvalidArgument,
        Format("Request $0 is already registered", serial_no));
    it->second.give_up_time.reset();
    return Status::OK();
  }

  for (auto i = last_seen_serial_no_ ? *last_seen_serial_no_ + 1 : 0; i < serial_no; ++i) {
    not_started_[i].give_up_time = now + max_reorder_wait_;
  }
  not_started_.try_emplace(serial_no);
  last_seen_serial_no_ = serial_no;
  return Status::OK();
}

void PgSessionQueue::Started(uint64_t serial_no) {
  std::optional<uint64_t> next = serial_no;
  while (next) {
    auto node = not_started_.extract(*next);
    next.reset();
    if (node.empty() || !node.mapped().successor) {
      return;
    }
    if (node.mapped().successor_event) {
      node.mapped().successor_event->Set(Status::OK());
    } else {
      // The successor failed while it waited. It counts as started now, not earlier, so that the
      // requests after it do not overtake its predecessor.
      next = node.mapped().successor;
    }
  }
}

PgSessionAwaitable<Result<PgSessionTurn>> PgSessionQueue::TurnAfter(
    uint64_t serial_no, std::optional<uint64_t> predecessor, CoarseTimePoint deadline) {
  // Nothing should suspend between the two waits. The first one lets the successor go, and it has
  // to queue behind this request.
  CO_RETURN_NOT_OK(co_await WaitForPredecessor(serial_no, predecessor, deadline));
  co_return co_await Turn();
}

PgSessionAwaitable<Status> PgSessionQueue::WaitForPredecessor(
    uint64_t serial_no, std::optional<uint64_t> predecessor, CoarseTimePoint deadline) {
  DCHECK(worker_.IsCurrent());
  if (closing_) {
    co_return kShutdownStatus;
  }
  if (auto status = RegisterArrival(serial_no, predecessor); !status.ok()) {
    co_return status;
  }
  while (predecessor) {
    auto it = not_started_.find(*predecessor);
    if (it == not_started_.end()) {
      break;
    }
    const auto give_up_time = it->second.give_up_time;
    PgSessionEvent<Status> started(worker_);
    it->second.successor = serial_no;
    it->second.successor_event = started;
    static const auto kTimedOut = STATUS(TimedOut, "Predecessor request was not applied in time");
    const auto status = co_await started.WaitUntil(
        give_up_time ? std::min(*give_up_time, deadline) : deadline, [] { return kTimedOut; });
    if (status.ok()) {
      break;
    }
    it = not_started_.find(*predecessor);
    if (it != not_started_.end()) {
      it->second.successor_event.reset();
    }
    if (!status.IsTimedOut() || CoarseMonoClock::now() >= deadline || it == not_started_.end()) {
      co_return status.CloneAndPrepend(Format("Request $0", serial_no));
    }
    if (it->second.give_up_time && *it->second.give_up_time <= CoarseMonoClock::now()) {
      // The predecessor did not arrive. This request goes on without it.
      it->second.successor.reset();
      Started(*predecessor);
    }
  }
  // The successor is resumed by the loop of the worker, after the caller has asked for its turn.
  Started(serial_no);
  co_return Status::OK();
}

void PgSessionQueue::WriteStarted() {
  std::lock_guard lock(writes_mutex_);
  ++running_writes_;
}

void PgSessionQueue::WriteFinished() {
  std::vector<PgSessionEvent<bool>> waiters;
  {
    std::lock_guard lock(writes_mutex_);
    DCHECK_GT(running_writes_, 0);
    if (--running_writes_ == 0) {
      waiters.swap(writes_waiters_);
    }
  }
  for (const auto& waiter : waiters) {
    waiter.Set(true);
  }
}

PgSessionEvent<bool> PgSessionQueue::WritesFinished() {
  PgSessionEvent<bool> result(worker_);
  {
    std::lock_guard lock(writes_mutex_);
    if (running_writes_) {
      writes_waiters_.push_back(result);
      return result;
    }
  }
  result.Set(true);
  return result;
}

void PgSessionQueue::Close(std::function<void()> functor) {
  worker_.Post([this, functor = std::move(functor)] { DoClose(functor); });
}

PgSessionCoroutine PgSessionQueue::DoClose(std::function<void()> functor) {
  closing_ = true;
  std::vector<PgSessionEvent<Status>> events;
  for (auto& [_, state] : not_started_) {
    if (state.successor_event) {
      events.push_back(*state.successor_event);
    }
  }
  for (const auto& event : events) {
    event.Set(kShutdownStatus);
  }
  {
    auto turn = co_await TurnAwaiter{.queue = *this, .for_close = true};
    functor();
  }
  closed_.store(true, std::memory_order_release);
}

//--------------------------------------------------------------------------------------------------
// PgSessionWorkerPool
//--------------------------------------------------------------------------------------------------

Result<std::unique_ptr<PgSessionWorkerPool>> PgSessionWorkerPool::Create(
    const std::string& instance_id) {
  std::unique_ptr<PgSessionWorkerPool> result(new PgSessionWorkerPool());
  const size_t num_workers =
      FLAGS_pg_client_session_num_workers ? FLAGS_pg_client_session_num_workers : base::NumCPUs();
  for (size_t i = 0; i != num_workers; ++i) {
    result->workers_.push_back(VERIFY_RESULT(PgSessionWorker::Create(instance_id, i)));
  }
  // Without a limit, since a request that waits here must not keep others from running.
  result->blocking_pool_ = std::make_unique<YBThreadPool>(ThreadPoolOptions {
    .name = "pg_session_blocking",
    .max_workers = ThreadPoolOptions::kUnlimitedWorkersWithoutQueue,
  });
  return result;
}

PgSessionWorkerPool::~PgSessionWorkerPool() {
  Shutdown();
}

void PgSessionWorkerPool::Shutdown() {
  if (blocking_pool_) {
    blocking_pool_->Shutdown();
  }
  for (const auto& worker : workers_) {
    worker->Shutdown();
  }
}

} // namespace yb::tserver
