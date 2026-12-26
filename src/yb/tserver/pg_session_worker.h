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

#include <atomic>
#include <coroutine>
#include <deque>
#include <exception>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

#include <boost/preprocessor/cat.hpp>

#include "yb/gutil/macros.h"
#include "yb/gutil/thread_annotations.h"

#include "yb/tserver/tserver_shared_mem.h"

#include "yb/util/logging.h"
#include "yb/util/monotime.h"
#include "yb/util/result.h"
#include "yb/util/status.h"
#include "yb/util/thread.h"
#include "yb/util/thread_pool.h"

// Threads and coroutines for PG client sessions, used when FLAGS_pg_client_session_use_workers is
// set.
//
// A fixed number of worker threads serve all sessions of the tserver. Each session belongs to one
// worker for its whole life. Only the request that holds the turn of the session uses its state, so
// a session needs no lock. Every request is a coroutine. When it has to wait it suspends, and the
// worker runs other requests, so a waiting request holds no thread.
//
// Order of the requests of a session (PgSessionQueue):
//   A session runs one request at a time, in the order Postgres issued them. A request keeps its
//   turn while it is suspended, so session state does not change under it at a co_await. When a
//   request needs a result of an earlier one, it waits for it.
//
//   A request brings what happened in Postgres before it (PgSessionCommandPB), and that is sent
//   only once. So a request gets its turn even after Postgres stopped waiting for it: its commands
//   run, its own work does not. When a request never arrives, its commands are lost, and the
//   session refuses requests until Postgres begins another transaction.
//
// Requests overlap only where Postgres goes on without the answer. These requests end their turn
// once they have fixed the read point, transaction and subtransaction they use and have sent their
// work, and wait for the result after it:
//   - Perform. Postgres reads ahead in a scan, sends buffered writes, and runs parallel workers.
//   - AcquireObjectLock, WaitForLockersMultiple, BackfillIndex, GetTableKeyRanges. Postgres waits
//     for them, but it can give up, and its abort should not wait for them.
// Because of them, commit and rollback to a savepoint wait for the writes sent before. An abort
// does not.
//
// The expiry of a session is the only thing that uses its state without a turn. It aborts the
// transactions and releases the locks of a backend that is gone, and cannot wait for a request that
// blocks.
//
// A worker must never block. Work that does is passed to RunBlocking, which runs it in another
// thread while the request keeps the turn.

// RETURN_NOT_OK and VERIFY_RESULT for coroutines, where "return" is not allowed.
#define CO_RETURN_NOT_OK(expr) \
  if (auto&& co_status = (expr); !co_status.ok()) \
    co_return std::move(co_status)

#define CO_ASSIGN_OR_RETURN_IMPL(result, lhs, ...) \
  auto result = (__VA_ARGS__); \
  if (!result.ok()) \
    co_return result.status(); \
  lhs = std::move(*result)

#define CO_ASSIGN_OR_RETURN(lhs, ...) \
  CO_ASSIGN_OR_RETURN_IMPL(BOOST_PP_CAT(co_result_, __LINE__), lhs, __VA_ARGS__)

namespace yb::tserver {

class PgSessionQueue;
class PgSessionWorker;

// A coroutine that nobody waits for. Starts at once and frees itself when it is done.
class PgSessionCoroutine {
 public:
  struct promise_type {
    PgSessionCoroutine get_return_object() { return {}; }
    std::suspend_never initial_suspend() noexcept { return {}; }
    std::suspend_never final_suspend() noexcept { return {}; }
    void return_void() {}
    void unhandled_exception() { std::terminate(); }
  };
};

// A coroutine that computes a value for the coroutine that awaits it.
template <class T>
class [[nodiscard]] PgSessionAwaitable {
 public:
  struct promise_type {
    PgSessionAwaitable get_return_object() {
      return PgSessionAwaitable(std::coroutine_handle<promise_type>::from_promise(*this));
    }
    std::suspend_always initial_suspend() noexcept { return {}; }
    auto final_suspend() noexcept {
      struct ResumeCaller {
        bool await_ready() noexcept { return false; }
        std::coroutine_handle<> await_suspend(
            std::coroutine_handle<promise_type> handle) noexcept {
          return handle.promise().caller;
        }
        void await_resume() noexcept {}
      };
      return ResumeCaller();
    }
    template <class U>
    void return_value(U&& u) { value.emplace(std::forward<U>(u)); }
    void unhandled_exception() { std::terminate(); }

    std::coroutine_handle<> caller;
    std::optional<T> value;
  };

  PgSessionAwaitable(PgSessionAwaitable&& rhs) : handle_(std::exchange(rhs.handle_, {})) {}
  ~PgSessionAwaitable() {
    if (handle_) {
      handle_.destroy();
    }
  }

  bool await_ready() { return false; }
  std::coroutine_handle<> await_suspend(std::coroutine_handle<> caller) {
    handle_.promise().caller = caller;
    return handle_;
  }
  T await_resume() { return std::move(*handle_.promise().value); }

 private:
  explicit PgSessionAwaitable(std::coroutine_handle<promise_type> handle) : handle_(handle) {}

  std::coroutine_handle<promise_type> handle_;

  DISALLOW_COPY_AND_ASSIGN(PgSessionAwaitable);
};

class PgSessionWorker {
 public:
  using TimerId = std::pair<CoarseTimePoint, uint64_t>;

  static Result<std::unique_ptr<PgSessionWorker>> Create(
      const std::string& instance_id, size_t index);
  ~PgSessionWorker();

  // Runs the functor on the worker thread. Could be called from any thread.
  void Post(std::function<void()> functor);
  // Resumes the coroutine on the worker thread. Could be called from any thread.
  void Resume(std::coroutine_handle<> handle);

  // The functions below are for the worker thread only.
  [[nodiscard]] bool IsCurrent() const;
  // The worker that runs the current thread, nullptr when it is another thread.
  static PgSessionWorker* Current();
  TimerId AddTimer(CoarseTimePoint time, std::function<void()> functor);
  void CancelTimer(const TimerId& id);

  // Postgres backends wake the worker through the shared memory doorbell. Each session that uses
  // shared memory gets a slot, and the listener is called on the worker thread when the slot is
  // rung. Returns nullopt when there is no free slot.
  std::optional<size_t> AllocateSlot(std::function<void()> listener);
  // Worker thread only. The listener is not called after it.
  void FreeSlot(size_t slot);

  [[nodiscard]] size_t index() const { return index_; }

  // All sessions of the worker should be shut down before it.
  void Shutdown();

 private:
  PgSessionWorker(size_t index, PgSessionDoorbellHolder&& doorbell);

  void Run();
  bool RunQueued();
  bool RunSlots();
  bool RunTimers();

  const size_t index_;
  PgSessionDoorbellHolder doorbell_;
  ThreadPtr thread_;
  std::atomic<bool> stop_{false};

  std::mutex mutex_;
  std::vector<std::function<void()>> queue_ GUARDED_BY(mutex_);
  std::vector<std::coroutine_handle<>> resume_queue_ GUARDED_BY(mutex_);

  // Coroutines to resume, added by the worker thread itself.
  std::deque<std::coroutine_handle<>> local_queue_;
  std::map<TimerId, std::function<void()>> timers_;
  uint64_t last_timer_id_ = 0;

  std::mutex slots_mutex_;
  std::vector<size_t> free_slots_ GUARDED_BY(slots_mutex_);
  size_t num_slots_ GUARDED_BY(slots_mutex_) = 0;
  // Shared pointer, so that a listener could free its own slot.
  std::unordered_map<size_t, std::shared_ptr<std::function<void()>>> listeners_
      GUARDED_BY(slots_mutex_);

  DISALLOW_COPY_AND_ASSIGN(PgSessionWorker);
};

// A value that a coroutine awaits and that any thread provides, usually from a callback. Only the
// first value counts. The state is shared, so a callback may outlive the waiting coroutine.
template <class T>
class PgSessionEvent {
  struct State {
    explicit State(PgSessionWorker& worker_) : worker(worker_) {}

    PgSessionWorker& worker;
    std::mutex mutex;
    std::optional<T> value GUARDED_BY(mutex);
    std::coroutine_handle<> waiter GUARDED_BY(mutex);
  };

 public:
  explicit PgSessionEvent(PgSessionWorker& worker) : state_(std::make_shared<State>(worker)) {}

  // Returns false when a value was already set.
  bool Set(T value) const {
    // The resumed coroutine could destroy this object before the function ends.
    auto state = state_;
    std::coroutine_handle<> waiter;
    {
      std::lock_guard lock(state->mutex);
      if (state->value) {
        return false;
      }
      state->value.emplace(std::move(value));
      waiter = std::exchange(state->waiter, {});
    }
    if (waiter) {
      state->worker.Resume(waiter);
    }
    return true;
  }

  // Awaits the value, or on_timeout() if there is no value at the deadline.
  template <class F>
  PgSessionAwaitable<T> WaitUntil(CoarseTimePoint deadline, F on_timeout) const {
    auto self = *this;
    if (self.IsSet() || deadline == CoarseTimePoint::max()) {
      co_return co_await self;
    }
    auto timer = self.state_->worker.AddTimer(
        deadline, [self, on_timeout] { self.Set(on_timeout()); });
    auto result = co_await self;
    self.state_->worker.CancelTimer(timer);
    co_return result;
  }

  // The value, if there is one. Does not take it.
  std::optional<T> Peek() const {
    std::lock_guard lock(state_->mutex);
    return state_->value;
  }

  bool await_ready() const { return IsSet(); }
  bool await_suspend(std::coroutine_handle<> handle) const {
    std::lock_guard lock(state_->mutex);
    if (state_->value) {
      return false;
    }
    state_->waiter = handle;
    return true;
  }
  T await_resume() const {
    std::lock_guard lock(state_->mutex);
    return std::move(*state_->value);
  }

 private:
  [[nodiscard]] bool IsSet() const {
    std::lock_guard lock(state_->mutex);
    return state_->value.has_value();
  }

  std::shared_ptr<State> state_;
};

// The right to use the state of a session, see the comment at the top of the file. Ends in the
// destructor. Used on the worker thread only.
class PgSessionTurn {
 public:
  PgSessionTurn(PgSessionTurn&& rhs) : queue_(std::exchange(rhs.queue_, nullptr)) {}
  PgSessionTurn& operator=(PgSessionTurn&& rhs) {
    End();
    queue_ = std::exchange(rhs.queue_, nullptr);
    return *this;
  }
  ~PgSessionTurn() { End(); }

  void End();

 private:
  friend class PgSessionQueue;
  explicit PgSessionTurn(PgSessionQueue* queue) : queue_(queue) {}

  PgSessionQueue* queue_;

  DISALLOW_COPY_AND_ASSIGN(PgSessionTurn);
};

class PgSessionQueue {
 public:
  PgSessionQueue(
      uint64_t session_id, PgSessionWorker& worker, YBThreadPool& blocking_pool,
      CoarseDuration max_reorder_wait);
  ~PgSessionQueue();

  [[nodiscard]] PgSessionWorker& worker() { return worker_; }

  // Counts a request as running while the returned object exists. Could be destroyed in any thread.
  [[nodiscard]] std::shared_ptr<void> TrackRequest();
  [[nodiscard]] bool Idle() const { return running_requests_.load() == 0; }

  // The functions below are for the worker thread only.

  // Waits for the turn of the caller. Fails when the session is shutting down.
  auto Turn() { return TurnAwaiter{.queue = *this, .for_close = false}; }

  struct OrderedTurn {
    PgSessionTurn turn;
    // The predecessor did not arrive in max_reorder_wait.
    bool predecessor_lost;
  };

  // Waits for the turn of a request that names its predecessor, and gives it after the turn of the
  // predecessor. Requests of one session arrive by two routes, shared memory and RPC, so the order
  // of arrival is not enough. The deadline of the request does not end the wait, see above.
  PgSessionAwaitable<Result<OrderedTurn>> TurnAfter(
      uint64_t serial_no, std::optional<uint64_t> predecessor);

  // Runs the functor in a thread that may block. The caller should hold the turn.
  template <class F>
  PgSessionAwaitable<Status> RunBlocking(F functor) {
    BlockingTask task(*this, [&functor] { functor(); });
    // On failure the pool passes the status to Done as well.
    blocking_pool_.Enqueue(&task);
    co_return co_await task.done;
  }

  // The queue whose turn the current thread uses inside RunBlocking.
  static const PgSessionQueue* CurrentBlocking();

  // Writes of the session that are sent and not completed yet.
  void WriteStarted();
  // Any thread.
  void WriteFinished();
  PgSessionEvent<bool> WritesFinished();

  // Fails the requests that did not get a turn yet, and all later ones. The functor runs on the
  // worker thread in the last turn. Could be called from any thread.
  void Close(std::function<void()> functor);
  [[nodiscard]] bool closed() const { return closed_.load(std::memory_order_acquire); }

 private:
  friend class PgSessionTurn;

  // Lives in the frame of the waiting coroutine.
  struct TurnAwaiter {
    PgSessionQueue& queue;
    // The turn of Close: goes first and is the only one given after it.
    const bool for_close;
    bool granted = false;
    std::coroutine_handle<> handle = {};

    bool await_ready();
    void await_suspend(std::coroutine_handle<> handle_);
    Result<PgSessionTurn> await_resume();
  };

  class BlockingTask : public ThreadPoolTask {
   public:
    BlockingTask(PgSessionQueue& queue, std::function<void()> functor)
        : done(queue.worker_), queue_(queue), functor_(std::move(functor)) {}
    void Run() override;
    void Done(const Status& status) override;

    PgSessionEvent<Status> done;

   private:
    PgSessionQueue& queue_;
    std::function<void()> functor_;
  };

  struct NotStarted {
    // When to stop waiting for a request that did not arrive. Unset when it arrived and waits.
    std::optional<CoarseTimePoint> give_up_time;
    // Wakes the request that waits for this one.
    std::optional<PgSessionEvent<Status>> successor_event;
  };

  // Returns false when the predecessor is lost.
  PgSessionAwaitable<Result<bool>> WaitForPredecessor(
      uint64_t serial_no, std::optional<uint64_t> predecessor);
  PgSessionCoroutine DoClose(std::function<void()> functor);
  void EndTurn();
  void Started(uint64_t serial_no);
  Status RegisterArrival(uint64_t serial_no, std::optional<uint64_t> predecessor);

  const uint64_t session_id_;
  PgSessionWorker& worker_;
  YBThreadPool& blocking_pool_;
  const CoarseDuration max_reorder_wait_;

  bool busy_ = false;
  bool closing_ = false;
  std::atomic<bool> closed_{false};
  std::deque<TurnAwaiter*> waiters_;

  std::optional<uint64_t> last_seen_serial_no_;
  std::map<uint64_t, NotStarted> not_started_;

  std::atomic<size_t> running_requests_{0};

  std::mutex writes_mutex_;
  size_t running_writes_ GUARDED_BY(writes_mutex_) = 0;
  std::vector<PgSessionEvent<bool>> writes_waiters_ GUARDED_BY(writes_mutex_);

  DISALLOW_COPY_AND_ASSIGN(PgSessionQueue);
};

// The workers of a tserver and the threads for the work that blocks.
class PgSessionWorkerPool {
 public:
  static Result<std::unique_ptr<PgSessionWorkerPool>> Create(const std::string& instance_id);
  ~PgSessionWorkerPool();

  [[nodiscard]] PgSessionWorker& ForSession(uint64_t session_id) {
    return *workers_[session_id % workers_.size()];
  }
  [[nodiscard]] YBThreadPool& blocking_pool() { return *blocking_pool_; }

  void Shutdown();

 private:
  PgSessionWorkerPool() = default;

  std::vector<std::unique_ptr<PgSessionWorker>> workers_;
  std::unique_ptr<YBThreadPool> blocking_pool_;
};

} // namespace yb::tserver
