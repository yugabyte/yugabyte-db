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

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <type_traits>

#include "yb/util/coro/fiber_wait.h"

namespace yb::coro {

// Drop-in replacement for std::condition_variable. Called on a fiber (a thread-per-core shard),
// the waits park the fiber so the shard keeps running other work; elsewhere they block the thread
// exactly like std::condition_variable. With a `Mutex` other than std::mutex (e.g. FiberMutex),
// threads wait on a std::condition_variable_any, which unlocks through `Mutex`.
template <class Mutex>
class BasicFiberCondVar {
 public:
  using SteadyTimePoint = std::chrono::steady_clock::time_point;
  using Lock = std::unique_lock<Mutex>;

  void notify_one() noexcept {
    cv_.notify_one();
    if (fiber_waiters_.HasWaiters()) {
      fiber_waiters_.WakeOne();
    }
  }

  void notify_all() noexcept {
    cv_.notify_all();
    if (fiber_waiters_.HasWaiters()) {
      fiber_waiters_.WakeAll();
    }
  }

  void wait(Lock& lock) {
    if (OnFiber()) {
      FiberWait(lock, SteadyTimePoint::max());
      return;
    }
    cv_.wait(lock);
  }

  template <class Predicate>
  void wait(Lock& lock, Predicate pred) {
    while (!pred()) {
      wait(lock);
    }
  }

  template <class Clock, class Duration>
  std::cv_status wait_until(
      Lock& lock, const std::chrono::time_point<Clock, Duration>& time) {
    if (OnFiber()) {
      return FiberWait(lock, ToSteady(time)) ? std::cv_status::no_timeout
                                             : std::cv_status::timeout;
    }
    return cv_.wait_until(lock, time);
  }

  template <class Clock, class Duration, class Predicate>
  bool wait_until(
      Lock& lock, const std::chrono::time_point<Clock, Duration>& time,
      Predicate pred) {
    while (!pred()) {
      if (wait_until(lock, time) == std::cv_status::timeout) {
        return pred();
      }
    }
    return true;
  }

  template <class Rep, class Period>
  std::cv_status wait_for(
      Lock& lock, const std::chrono::duration<Rep, Period>& duration) {
    return wait_until(lock, DeadlineAfter(duration));
  }

  template <class Rep, class Period, class Predicate>
  bool wait_for(
      Lock& lock, const std::chrono::duration<Rep, Period>& duration,
      Predicate pred) {
    return wait_until(lock, DeadlineAfter(duration), std::move(pred));
  }

 private:
  template <class Rep, class Period>
  static SteadyTimePoint DeadlineAfter(const std::chrono::duration<Rep, Period>& duration) {
    // Clamp so that huge durations (e.g. CoarseDuration::max()) do not overflow.
    constexpr auto kMaxWait = std::chrono::hours(24 * 365);
    if (duration >= kMaxWait) {
      return SteadyTimePoint::max();
    }
    return std::chrono::steady_clock::now() +
           std::chrono::duration_cast<std::chrono::steady_clock::duration>(duration);
  }

  template <class Clock, class Duration>
  static SteadyTimePoint ToSteady(const std::chrono::time_point<Clock, Duration>& time) {
    if (time == std::chrono::time_point<Clock, Duration>::max()) {
      return SteadyTimePoint::max();
    }
    if constexpr (std::is_same_v<Clock, std::chrono::steady_clock>) {
      return std::chrono::time_point_cast<std::chrono::steady_clock::duration>(time);
    } else {
      return DeadlineAfter(time - Clock::now());
    }
  }

  bool FiberWait(Lock& lock, SteadyTimePoint deadline) {
    return fiber_waiters_.Wait([&lock] { lock.unlock(); }, [&lock] { lock.lock(); }, deadline);
  }

  std::conditional_t<
      std::is_same_v<Mutex, std::mutex>, std::condition_variable, std::condition_variable_any> cv_;
  FiberWaitQueue fiber_waiters_;
};

using FiberCondVar = BasicFiberCondVar<std::mutex>;

} // namespace yb::coro
