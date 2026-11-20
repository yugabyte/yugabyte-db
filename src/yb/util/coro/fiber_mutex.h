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
#include <chrono>
#include <mutex>
#include <thread>

#include "yb/gutil/thread_annotations.h"

#include "yb/util/coro/fiber_wait.h"

namespace yb::coro {

// A mutex for state that fibers and threads share. When it is contended, lock() on a fiber parks
// the fiber in a queue that unlock() wakes, so the shard runs its other fibers meanwhile (blocking
// the shard's thread could deadlock with a holder parked on the same shard, and polling delays the
// handover). Off fibers it blocks the thread like `Mutex`. Every unlock must go through unlock(),
// so lock it through std::unique_lock<BasicFiberMutex>, never through the inner mutex.
template <class Mutex>
class CAPABILITY("mutex") BasicFiberMutex {
 public:
  using SteadyTimePoint = std::chrono::steady_clock::time_point;

  void lock() ACQUIRE() NO_THREAD_SAFETY_ANALYSIS {
    if (!mutex_.try_lock()) {
      LockSlow(SteadyTimePoint::max());
    }
  }

  bool try_lock() TRY_ACQUIRE(true) NO_THREAD_SAFETY_ANALYSIS { return mutex_.try_lock(); }

  // Returns false if `deadline` passed first. Off fibers, needs a timed `Mutex`.
  template <class Clock, class Duration>
  bool try_lock_until(const std::chrono::time_point<Clock, Duration>& deadline)
      TRY_ACQUIRE(true) NO_THREAD_SAFETY_ANALYSIS {
    if (mutex_.try_lock()) {
      return true;
    }
    if (deadline == std::chrono::time_point<Clock, Duration>::max()) {
      return LockSlow(SteadyTimePoint::max());
    }
    return LockSlow(std::chrono::steady_clock::now() +
                    std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                        deadline - Clock::now()));
  }

  void unlock() RELEASE() NO_THREAD_SAFETY_ANALYSIS {
    mutex_.unlock();
    // Pairs with a waiter registering before its last try_lock: either that try_lock finds the
    // mutex free or this finds the waiter.
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (waiters_.HasWaiters()) {
      waiters_.WakeOne();
    }
  }

 private:
  bool LockSlow(SteadyTimePoint deadline) NO_THREAD_SAFETY_ANALYSIS {
    if (!OnFiber()) {
      if (deadline == SteadyTimePoint::max()) {
        mutex_.lock();
        return true;
      }
      if constexpr (requires(Mutex& m) { m.try_lock_until(deadline); }) {
        return mutex_.try_lock_until(deadline);
      } else {
        while (!mutex_.try_lock()) {
          if (std::chrono::steady_clock::now() >= deadline) {
            return false;
          }
          std::this_thread::yield();
        }
        return true;
      }
    }
    for (int spin = 0; spin != 64; ++spin) {
#if defined(__x86_64__)
      __builtin_ia32_pause();
#elif defined(__aarch64__)
      asm volatile("yield");
#endif
      if (mutex_.try_lock()) {
        return true;
      }
    }
    for (;;) {
      auto token = NewFiberWaitToken();
      waiters_.Add(token);
      // An unlock between Add and this try_lock either leaves the mutex to us here or wakes the
      // token. If both happen, the wake is spent on us, and our own unlock wakes the next waiter.
      if (mutex_.try_lock()) {
        waiters_.Remove(token.get());
        return true;
      }
      if (!ParkFiber(token, deadline)) {
        waiters_.Remove(token.get());
        return mutex_.try_lock();
      }
      if (mutex_.try_lock()) {
        return true;
      }
    }
  }

  Mutex mutex_;
  FiberWaitQueue waiters_;
};

using FiberMutex = BasicFiberMutex<std::mutex>;
using FiberTimedMutex = BasicFiberMutex<std::timed_mutex>;

} // namespace yb::coro
