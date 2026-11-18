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

// The parking primitive that lets blocking primitives (condition variables, latches) suspend a
// fiber instead of blocking its thread. Deliberately light: included by util/condition_variable.h.

#pragma once

#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <vector>

namespace yb::coro {

class Fiber;

// A one-shot wakeup for one park of one fiber. Wake() may be called from any thread any number of
// times; only the first call (or the park's timeout) resumes the fiber, so a late waker can never
// resume a later, unrelated park.
class FiberWaitToken {
 public:
  explicit FiberWaitToken(Fiber* fiber) : fiber_(fiber) {}

  FiberWaitToken(const FiberWaitToken&) = delete;
  void operator=(const FiberWaitToken&) = delete;

  // Returns true if this call woke the fiber.
  bool Wake();

  bool woken() const { return woken_.load(std::memory_order_acquire); }

 private:
  friend struct FiberAccess;

  Fiber* const fiber_;
  std::atomic<bool> woken_{false};
  // The fields below are only touched on the fiber's own thread.
  bool timed_out_ = false;
  bool timer_armed_ = false;
};

using FiberWaitTokenPtr = std::shared_ptr<FiberWaitToken>;

// True if the calling code runs on a fiber and may park, and so should park rather than block its
// thread.
bool OnFiber();

// True if the calling code runs on a fiber, whether or not it may park right now.
bool InFiber();

// While alive, waits and file IO on the calling fiber block its thread instead of parking. For code
// that holds a mutex which another fiber of the same shard may try to take: parking with it held
// would block that fiber's thread forever.
class ScopedFiberNoPark {
 public:
  ScopedFiberNoPark();
  ~ScopedFiberNoPark();

  ScopedFiberNoPark(const ScopedFiberNoPark&) = delete;
  void operator=(const ScopedFiberNoPark&) = delete;
};

// A token for the calling fiber. Requires OnFiber().
FiberWaitTokenPtr NewFiberWaitToken();

// Parks the calling fiber until `token` is woken or `deadline` passes. Returns false on timeout.
bool ParkFiber(
    const FiberWaitTokenPtr& token,
    std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::time_point::max());

// Parks the calling fiber for about `duration`, letting its shard run other work. Off a fiber,
// sleeps the thread.
void SleepFiber(std::chrono::steady_clock::duration duration);

// Fibers waiting for a condition. Thread-safe.
class FiberWaitQueue {
 public:
  FiberWaitQueue() = default;
  FiberWaitQueue(const FiberWaitQueue&) = delete;
  void operator=(const FiberWaitQueue&) = delete;

  // Cheap check for notifiers. Waiters register under the waited-on mutex, so a notifier that
  // changed the condition under that mutex cannot miss them.
  bool HasWaiters() const { return size_.load(std::memory_order_seq_cst) != 0; }

  void Add(FiberWaitTokenPtr token);
  void Remove(const FiberWaitToken* token);
  void WakeOne();
  void WakeAll();

  // Registers the calling fiber, calls `unlock`, parks until woken or `deadline`, then calls
  // `lock`. Returns false on timeout.
  template <class Unlock, class Lock>
  bool Wait(Unlock unlock, Lock lock, std::chrono::steady_clock::time_point deadline) {
    auto token = NewFiberWaitToken();
    Add(token);
    unlock();
    bool woken = ParkFiber(token, deadline);
    if (!woken) {
      Remove(token.get());
    }
    lock();
    return woken;
  }

 private:
  std::mutex mutex_;
  std::vector<FiberWaitTokenPtr> waiters_;
  std::atomic<size_t> size_{0};
};

} // namespace yb::coro
