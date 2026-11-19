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

// Stackful fibers for running existing synchronous code on thread-per-core shards.
//
// A fiber runs a function on its own stack on one executor thread (a reactor shard). Where the
// code would block its thread (a condition variable or latch wait, a Synchronizer, file IO through
// the shard's io_uring ring), it parks the fiber instead, and the shard keeps serving its other
// connections and fibers. A fiber never migrates between threads, so thread-locals stay valid; the
// per-request thread-locals (Trace, ASH wait state) are swapped on every switch.
//
// Rules for code that runs on a fiber:
//   * Do not park while holding a mutex that another fiber on the same shard may take: that fiber
//     would block the whole shard thread, and the holder could never resume.
//   * Plain mutexes, sleeps and syscalls still block the shard thread; keep them short.

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <coroutine>
#include <exception>
#include <functional>
#include <memory>

#include "yb/util/coro/awaitables.h"
#include "yb/util/coro/executor.h"
#include "yb/util/coro/fiber_wait.h"
#include "yb/util/thread_pool.h"

namespace yb {

class Trace;

namespace coro {

// True if fibers are implemented on this platform. Without them Fiber::Start runs the function as a
// plain task and RunOnFiber runs it inline, both blocking the thread where they would park.
bool FibersSupported();

// A thread-local variable of which every fiber gets its own copy, for request state that lives
// across code that may park. `exchange(value)` installs `value` in the calling thread and returns
// the previous value; it is called on every switch into and out of a fiber. A new fiber starts with
// nullptr. `destroy`, if set, runs on a finishing fiber with the fiber's value installed.
struct FiberLocalSlot {
  void* (*exchange)(void* value) = nullptr;
  void (*destroy)() = nullptr;
};

// Registers a slot. Call during static initialization, before any fiber runs.
void RegisterFiberLocal(FiberLocalSlot slot);

constexpr size_t kMaxFiberLocals = 4;

class Fiber {
 public:
  using Function = std::function<void()>;

  // The fiber running the calling code, or nullptr.
  static Fiber* Current();

  // Runs `function` on a new fiber on `executor`, which must run all of its work on one thread (a
  // reactor shard). The fiber first runs when the executor next runs its posted work. The fiber
  // starts with `context` (if any) as its request context. An urgent fiber's start and every
  // resume after a park use Executor::PostUrgent.
  static void Start(
      Executor* executor, Function function, const TaskContext* context = nullptr,
      bool urgent = false);

  Executor* executor() const { return executor_; }

 private:
  friend struct FiberAccess;
  friend class ScopedFiberNoInline;
  friend bool OnFiberInlineOk();

  enum class State : uint8_t {
    kRunning,      // Runnable, running, or about to park.
    kParked,       // Switched out, waiting for a wake.
    kWakePending,  // Woken before it finished switching out; resumes right away.
  };

  class ResumeTask : public ThreadPoolTask {
   public:
    explicit ResumeTask(Fiber* fiber) : fiber_(fiber) {}
    void Run() override;
    // Deletes a finished fiber, and this task with it: executors call Done() after Run().
    void Done(const Status& status) override;

   private:
    Fiber* const fiber_;
  };

  Fiber(Executor* executor, Function function);
  ~Fiber();

  // The object is shared by the fiber itself and its wait tokens: a waker may still be inside
  // Wake() when the fiber, having seen its token woken, finishes.
  void Ref() { refs_.fetch_add(1, std::memory_order_relaxed); }
  void Unref();

  // Runs on the fiber's thread once it finished: returns the stack to the thread's pool.
  void ReleaseStack();

  // Runs on the executor thread, outside any fiber: switches into the fiber until it parks or
  // finishes.
  void RunSlice();
  void SwitchIn();
  // Runs on the fiber: saves its context and switches back to RunSlice.
  void SwitchOut();
  void Wake();
  void ScheduleResume();
  void AllocateStack();

  static void Entry(Fiber* fiber) noexcept;

  Function function_;
  Executor* const executor_;
  ResumeTask resume_task_{this};
  std::atomic<int> refs_{1};
  std::atomic<State> state_{State::kRunning};
  bool finished_ = false;
  bool urgent_ = false;

  void* stack_base_ = nullptr;   // Lowest address of the mapping, including the guard page.
  size_t stack_size_ = 0;        // Size of the mapping.
  void* fiber_sp_ = nullptr;
  void* caller_sp_ = nullptr;

  // The fiber's request context while it is switched out, and the thread's while it is in.
  Trace* trace_ = nullptr;
  std::shared_ptr<void> wait_state_;
  Trace* saved_trace_ = nullptr;
  std::shared_ptr<void> saved_wait_state_;
  std::array<void*, kMaxFiberLocals> locals_{};

  int no_inline_depth_ = 0;
  std::array<void*, kMaxFiberLocals> saved_locals_{};

  // Sanitizer bookkeeping.
  [[maybe_unused]] void* sanitizer_fake_stack_ = nullptr;
  [[maybe_unused]] const void* asan_caller_bottom_ = nullptr;
  [[maybe_unused]] size_t asan_caller_size_ = 0;
  [[maybe_unused]] void* tsan_fiber_ = nullptr;
  [[maybe_unused]] void* tsan_caller_ = nullptr;
};

// OnFiber(), and the calling fiber is not inside a ScopedFiberNoInline. Code that would run nested
// work inline on the calling fiber (e.g. the leader Preparer replicating new operations) checks
// this instead of OnFiber().
bool OnFiberInlineOk();

// Within its scope the calling fiber hands nested work off instead of running it inline, because it
// may hold locks that work takes (a strand drain applies Raft operations under the update lock).
// Unlike a thread-local, it follows the fiber across parks.
class ScopedFiberNoInline {
 public:
  ScopedFiberNoInline();
  ~ScopedFiberNoInline();

  ScopedFiberNoInline(const ScopedFiberNoInline&) = delete;
  void operator=(const ScopedFiberNoInline&) = delete;

 private:
  Fiber* const fiber_;
};

// co_await RunOnFiber(func): runs synchronous `func` on a fiber on the current executor's thread;
// the awaiting coroutine continues once it returns. Exceptions thrown by `func` propagate. Off an
// executor, or already on a fiber, `func` runs inline.
class FiberAwaiter {
 public:
  explicit FiberAwaiter(Fiber::Function function) : function_(std::move(function)) {}

  bool await_ready() const noexcept { return false; }

  template <class Promise>
  bool await_suspend(std::coroutine_handle<Promise> handle) {
    suspension_.Capture(handle);
    return Start(handle.promise().context());
  }

  void await_resume() {
    if (exception_) {
      std::rethrow_exception(exception_);
    }
  }

 private:
  bool Start(const TaskContext* context);
  void RunFunction() noexcept;

  Fiber::Function function_;
  detail::Suspension suspension_;
  std::exception_ptr exception_;
};

inline FiberAwaiter RunOnFiber(Fiber::Function function) {
  return FiberAwaiter(std::move(function));
}

// Runs the calling thread's fiber timers that are due and returns the earliest pending deadline,
// or time_point::max(). Loops that host fibers call this every iteration.
std::chrono::steady_clock::time_point RunDueFiberTimers();

// Number of live fibers owned by the calling thread.
size_t LiveFibersOnThisThread();

} // namespace coro
} // namespace yb
