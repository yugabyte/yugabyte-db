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

// Stackful fibers for deep synchronous code (DocDB / RocksDB reads) on thread-per-core shards.
//
// A coroutine runs synchronous code with co_await RunOnFiber(func). The function runs on its own
// stack on the same thread; when code deep inside it would block (a file read), it calls
// Fiber::SuspendCurrent() after arranging for Fiber::Resume() to be called later, and the shard
// goes on running other work. A fiber never migrates between threads, so thread-locals stay valid,
// but per-request thread-locals (Trace, ASH wait state) are re-adopted on every resumption.
//
// Rules for code that may run on a fiber:
//   * Never suspend while holding a mutex that another fiber on the same thread may take: the
//     second fiber would block the whole shard thread and deadlock.
//   * Fiber::Resume() must be called on the thread that runs the fiber.

#pragma once

#include <coroutine>
#include <exception>
#include <functional>

#include "yb/util/coro/awaitables.h"
#include "yb/util/coro/executor.h"

namespace yb::coro {

class Fiber {
 public:
  using Function = std::function<void()>;

  // The fiber running the calling code, or nullptr when not on a fiber.
  static Fiber* Current();

  // Suspends the current fiber until Resume() is called. Must be called on a fiber.
  static void SuspendCurrent();

  // Switches into the fiber until it suspends or finishes. Must be called on the fiber's thread,
  // outside of any fiber.
  void Resume();

  bool finished() const { return finished_; }

  // The executor of the thread that runs this fiber; callbacks from other threads must post the
  // Resume() call to it.
  Executor* executor() const { return executor_; }

 private:
  friend class FiberAwaiter;
  friend struct FiberAccess;

  Fiber(Function function, const TaskContext* context, Executor* executor);
  ~Fiber();

  static void Entry(Fiber* fiber);
  void SwitchIn();
  void SwitchOut();

  Function function_;
  const TaskContext* context_;
  Executor* executor_;
  void* stack_base_ = nullptr;
  size_t stack_size_ = 0;
  void* fiber_sp_ = nullptr;
  void* caller_sp_ = nullptr;
  Fiber* previous_ = nullptr;
  bool finished_ = false;
  std::exception_ptr exception_;
  std::function<void()> on_finish_;
};

// co_await RunOnFiber(func): runs `func` on a fiber on the current thread; the awaiting coroutine
// continues once it has returned. Exceptions thrown by `func` propagate to the awaiter.
class FiberAwaiter {
 public:
  explicit FiberAwaiter(Fiber::Function function) : function_(std::move(function)) {}

  bool await_ready() const noexcept { return false; }

  template <class Promise>
  bool await_suspend(std::coroutine_handle<Promise> handle) {
    suspension_.Capture(handle);
    return Start(handle.promise().context());
  }

  void await_resume();

 private:
  bool Start(const TaskContext* context);

  Fiber::Function function_;
  detail::Suspension suspension_;
  Fiber* fiber_ = nullptr;
  std::exception_ptr exception_;
};

inline FiberAwaiter RunOnFiber(Fiber::Function function) {
  return FiberAwaiter(std::move(function));
}

// Suspends the current fiber until the callback passed to `starter` is invoked, from any thread.
// Off a fiber, blocks the calling thread instead. Returns the callback's argument.
template <class T>
T FiberWait(std::function<void(std::function<void(T)>)> starter);

void FiberWaitVoid(std::function<void(std::function<void()>)> starter);

// Number of live fibers on this thread (tests).
size_t LiveFibersOnThisThread();

} // namespace yb::coro
