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

// Task<T>: a lazily started, move-only coroutine that produces a T.
//
// Semantics follow folly::coro::Task:
//   * Nothing runs until the task is awaited (co_await std::move(task)) or spawned (Spawn).
//   * Awaiting a task transfers control to it directly (symmetric transfer), and its completion
//     transfers straight back, so arbitrarily deep await chains use constant stack.
//   * A chain of tasks shares the TaskContext of its root, re-adopted on every resumption.
//
// Rules for code written as tasks:
//   * Never hold a lock across co_await: the coroutine may resume on another thread.
//   * Do not use ADOPT_TRACE / ADOPT_WAIT_STATE across co_await; the root's context is used.
//   * Reference parameters must outlive the task; prefer by-value parameters.

#pragma once

#include <coroutine>
#include <exception>
#include <optional>
#include <type_traits>
#include <utility>

#include "yb/util/coro/executor.h"
#include "yb/util/logging.h"

namespace yb::coro {

template <class T = void>
class Task;

namespace detail {

class PromiseBase {
 public:
  std::suspend_always initial_suspend() noexcept { return {}; }

  struct FinalAwaiter {
    bool await_ready() const noexcept { return false; }

    template <class Promise>
    std::coroutine_handle<> await_suspend(std::coroutine_handle<Promise> handle) noexcept {
      return handle.promise().continuation_;
    }

    void await_resume() const noexcept {}
  };

  FinalAwaiter final_suspend() noexcept { return {}; }

  void unhandled_exception() noexcept { exception_ = std::current_exception(); }

  void set_continuation(std::coroutine_handle<> continuation) { continuation_ = continuation; }

  const TaskContext* context() const { return context_; }
  void set_context(const TaskContext* context) { context_ = context; }

 protected:
  void RethrowIfException() {
    if (exception_) {
      std::rethrow_exception(std::exchange(exception_, nullptr));
    }
  }

 private:
  std::coroutine_handle<> continuation_ = std::noop_coroutine();
  const TaskContext* context_ = nullptr;
  std::exception_ptr exception_;
};

template <class T>
class Promise : public PromiseBase {
 public:
  Task<T> get_return_object() noexcept;

  template <class U>
  requires std::is_constructible_v<T, U&&>
  void return_value(U&& value) {
    value_.emplace(std::forward<U>(value));
  }

  T TakeResult() {
    RethrowIfException();
    return std::move(*value_);
  }

 private:
  std::optional<T> value_;
};

template <>
class Promise<void> : public PromiseBase {
 public:
  Task<void> get_return_object() noexcept;

  void return_void() noexcept {}

  void TakeResult() { RethrowIfException(); }
};

} // namespace detail

template <class T>
class [[nodiscard]] Task {
 public:
  using promise_type = detail::Promise<T>;
  using Handle = std::coroutine_handle<promise_type>;
  using value_type = T;

  Task() = default;
  explicit Task(Handle handle) : handle_(handle) {}

  Task(Task&& rhs) noexcept : handle_(std::exchange(rhs.handle_, {})) {}

  Task& operator=(Task&& rhs) noexcept {
    if (this != &rhs) {
      Reset();
      handle_ = std::exchange(rhs.handle_, {});
    }
    return *this;
  }

  Task(const Task&) = delete;
  void operator=(const Task&) = delete;

  ~Task() { Reset(); }

  bool valid() const { return static_cast<bool>(handle_); }

  class Awaiter {
   public:
    explicit Awaiter(Handle handle) : handle_(handle) {}

    bool await_ready() const noexcept { return false; }

    template <class Promise>
    std::coroutine_handle<> await_suspend(std::coroutine_handle<Promise> awaiting) noexcept {
      auto& promise = handle_.promise();
      promise.set_continuation(awaiting);
      promise.set_context(awaiting.promise().context());
      return handle_;
    }

    T await_resume() { return handle_.promise().TakeResult(); }

   private:
    Handle handle_;
  };

  Awaiter operator co_await() && noexcept {
    DCHECK(handle_);
    return Awaiter(handle_);
  }

 private:
  void Reset() {
    if (handle_) {
      handle_.destroy();
      handle_ = {};
    }
  }

  Handle handle_;
};

namespace detail {

template <class T>
Task<T> Promise<T>::get_return_object() noexcept {
  return Task<T>(std::coroutine_handle<Promise<T>>::from_promise(*this));
}

inline Task<void> Promise<void>::get_return_object() noexcept {
  return Task<void>(std::coroutine_handle<Promise<void>>::from_promise(*this));
}

// The root of a spawned chain. It owns the chain's TaskContext and frees itself on completion.
class DetachedTask {
 public:
  struct promise_type {
    DetachedTask get_return_object() noexcept {
      return DetachedTask(std::coroutine_handle<promise_type>::from_promise(*this));
    }
    std::suspend_always initial_suspend() noexcept { return {}; }
    std::suspend_never final_suspend() noexcept { return {}; }
    void return_void() noexcept {}
    void unhandled_exception() noexcept;

    const TaskContext* context() const { return &context_; }

    TaskContext context_;
  };

  using Handle = std::coroutine_handle<promise_type>;

  explicit DetachedTask(Handle handle) : handle_(handle) {}

  Handle handle() const { return handle_; }

 private:
  Handle handle_;
};

void LogUnhandledException(std::exception_ptr exception);

inline void DetachedTask::promise_type::unhandled_exception() noexcept {
  LogUnhandledException(std::current_exception());
}

template <class T, class Callback>
DetachedTask RunDetached(Task<T> task, Callback callback) {
  if constexpr (std::is_void_v<T>) {
    co_await std::move(task);
    callback();
  } else {
    callback(co_await std::move(task));
  }
}

} // namespace detail

// Starts `task` on `executor` (or inline on the calling thread if `executor` is null) and invokes
// `callback` with its result on whichever thread completes it. The chain adopts `context`.
template <class T, class Callback>
void Spawn(
    Executor* executor, Task<T> task, Callback&& callback,
    TaskContext context = TaskContext::CaptureCurrent()) {
  auto detached = detail::RunDetached<T, std::decay_t<Callback>>(
      std::move(task), std::forward<Callback>(callback));
  auto handle = detached.handle();
  auto& promise = handle.promise();
  promise.context_ = std::move(context);
  if (executor) {
    executor->Schedule(handle, &promise.context_);
  } else {
    Resume(handle, &promise.context_);
  }
}

// Runs a task whose result is not needed. A failed Status is logged.
void SpawnDetached(Executor* executor, Task<void> task);

} // namespace yb::coro
