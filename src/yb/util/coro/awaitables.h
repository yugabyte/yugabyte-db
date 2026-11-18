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
#include <mutex>
#include <optional>
#include <type_traits>
#include <utility>
#include <vector>

#include "yb/util/coro/executor.h"
#include "yb/util/logging.h"

namespace yb::coro {

// co_await ScheduleOn(executor): continue on `executor`. No-op if already on one of its threads.
class ScheduleOn {
 public:
  explicit ScheduleOn(Executor* executor) : executor_(executor) {}

  bool await_ready() const { return executor_ == nullptr || executor_->IsCurrentThread(); }

  template <class Promise>
  void await_suspend(std::coroutine_handle<Promise> handle) {
    executor_->Schedule(handle, handle.promise().context());
  }

  void await_resume() const noexcept {}

 private:
  Executor* executor_;
};

// co_await Yield(): let other work queued on the current executor run first.
class Yield {
 public:
  bool await_ready() const noexcept { return CurrentExecutor() == nullptr; }

  template <class Promise>
  void await_suspend(std::coroutine_handle<Promise> handle) {
    CurrentExecutor()->Schedule(handle, handle.promise().context());
  }

  void await_resume() const noexcept {}
};

namespace detail {

// Resumes a suspended coroutine on the executor it suspended on, or inline when it suspended on a
// thread without an executor.
class Suspension {
 public:
  template <class Promise>
  void Capture(std::coroutine_handle<Promise> handle) {
    handle_ = handle;
    context_ = handle.promise().context();
    executor_ = CurrentExecutor();
  }

  void Resume() const {
    if (executor_) {
      executor_->Schedule(handle_, context_);
    } else {
      coro::Resume(handle_, context_);
    }
  }

 private:
  std::coroutine_handle<> handle_;
  const TaskContext* context_ = nullptr;
  Executor* executor_ = nullptr;
};

} // namespace detail

template <class T>
class CallbackCompletion;

// Adapts a callback-style API to co_await. `starter` receives a CallbackCompletion<T> and must
// arrange for it to be invoked exactly once, possibly synchronously and possibly on any thread:
//
//   Status s = co_await WaitForCallback<Status>([&](auto completion) {
//     log->AsyncSync(std::move(completion));
//   });
template <class T, class Starter>
class CallbackAwaiter {
 public:
  explicit CallbackAwaiter(Starter starter) : starter_(std::move(starter)) {}

  bool await_ready() const noexcept { return false; }

  template <class Promise>
  bool await_suspend(std::coroutine_handle<Promise> handle) {
    suspension_.Capture(handle);
    state_.store(kStarting, std::memory_order_relaxed);
    starter_(CallbackCompletion<T>(this));
    auto expected = kStarting;
    // Fails if the callback already ran inside starter_, in which case we continue immediately.
    return state_.compare_exchange_strong(expected, kSuspended, std::memory_order_acq_rel);
  }

  T await_resume() {
    if constexpr (!std::is_void_v<T>) {
      return std::move(*value_);
    }
  }

 private:
  friend class CallbackCompletion<T>;

  enum State : int { kStarting, kSuspended, kDone };

  template <class... Args>
  void Complete(Args&&... args) {
    if constexpr (!std::is_void_v<T>) {
      value_.emplace(std::forward<Args>(args)...);
    }
    auto previous = state_.exchange(kDone, std::memory_order_acq_rel);
    DCHECK_NE(previous, kDone) << "Callback invoked twice";
    if (previous == kSuspended) {
      suspension_.Resume();
    }
  }

  struct Empty {};

  Starter starter_;
  detail::Suspension suspension_;
  std::atomic<int> state_{kStarting};
  std::conditional_t<std::is_void_v<T>, Empty, std::optional<T>> value_;
};

template <class T>
class CallbackCompletion {
 public:
  CallbackCompletion(CallbackCompletion&& rhs) noexcept
      : complete_(std::exchange(rhs.complete_, nullptr)), awaiter_(rhs.awaiter_) {}

  CallbackCompletion(const CallbackCompletion&) = delete;
  void operator=(const CallbackCompletion&) = delete;

  ~CallbackCompletion() {
    LOG_IF(DFATAL, complete_ != nullptr) << "Coroutine callback destroyed without being invoked";
  }

  template <class... Args>
  void operator()(Args&&... args) {
    auto complete = std::exchange(complete_, nullptr);
    DCHECK(complete) << "Callback invoked twice";
    if constexpr (std::is_void_v<T>) {
      complete(awaiter_, nullptr);
    } else {
      T value(std::forward<Args>(args)...);
      complete(awaiter_, &value);
    }
  }

 private:
  template <class, class>
  friend class CallbackAwaiter;

  using ValuePtr = std::conditional_t<std::is_void_v<T>, void*, T*>;

  template <class Starter>
  explicit CallbackCompletion(CallbackAwaiter<T, Starter>* awaiter)
      : complete_(&CompleteImpl<Starter>), awaiter_(awaiter) {}

  template <class Starter>
  static void CompleteImpl(void* awaiter, ValuePtr value) {
    auto* typed = static_cast<CallbackAwaiter<T, Starter>*>(awaiter);
    if constexpr (std::is_void_v<T>) {
      typed->Complete();
    } else {
      typed->Complete(std::move(*value));
    }
  }

  void (*complete_)(void*, ValuePtr);
  void* awaiter_;
};

template <class T, class Starter>
auto WaitForCallback(Starter&& starter) {
  return CallbackAwaiter<T, std::decay_t<Starter>>(std::forward<Starter>(starter));
}

// A one-shot event that many coroutines can wait on. Set() resumes every waiter on the executor it
// suspended on; waiting after Set() continues immediately.
class AsyncEvent {
 public:
  AsyncEvent() = default;
  AsyncEvent(const AsyncEvent&) = delete;
  void operator=(const AsyncEvent&) = delete;

  ~AsyncEvent() {
    LOG_IF(DFATAL, !waiters_.empty()) << "AsyncEvent destroyed with waiters";
  }

  void Set() {
    std::vector<detail::Suspension*> waiters;
    {
      std::lock_guard lock(mutex_);
      if (set_) {
        return;
      }
      set_ = true;
      waiters.swap(waiters_);
    }
    for (auto* waiter : waiters) {
      waiter->Resume();
    }
  }

  bool IsSet() const {
    std::lock_guard lock(mutex_);
    return set_;
  }

  class Awaiter {
   public:
    explicit Awaiter(AsyncEvent* event) : event_(event) {}

    bool await_ready() const { return event_->IsSet(); }

    template <class Promise>
    bool await_suspend(std::coroutine_handle<Promise> handle) {
      suspension_.Capture(handle);
      std::lock_guard lock(event_->mutex_);
      if (event_->set_) {
        return false;
      }
      event_->waiters_.push_back(&suspension_);
      return true;
    }

    void await_resume() const noexcept {}

   private:
    AsyncEvent* event_;
    detail::Suspension suspension_;
  };

  Awaiter operator co_await() { return Awaiter(this); }

 private:
  mutable std::mutex mutex_;
  bool set_ = false;
  std::vector<detail::Suspension*> waiters_;
};

} // namespace yb::coro
