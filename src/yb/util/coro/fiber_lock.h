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

#include <algorithm>
#include <chrono>
#include <mutex>

#include "yb/util/coro/fiber_wait.h"

namespace yb::coro {

// Acquires `mutex` on a fiber without blocking the shard thread, for mutexes whose holder may park
// (so a blocked thread could never let it resume). Spins briefly, since most holds are a few
// microseconds, then sleeps the fiber with exponential backoff. Returns an unlocked lock if
// `deadline` passes first. Requires OnFiber().
template <class Mutex>
std::unique_lock<Mutex> LockOnFiber(
    Mutex& mutex,
    std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::time_point::max()) {
  std::unique_lock<Mutex> lock(mutex, std::try_to_lock);
  for (int spin = 0; !lock.owns_lock() && spin != 64; ++spin) {
#if defined(__x86_64__)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    asm volatile("yield");
#endif
    lock.try_lock();
  }
  auto delay = std::chrono::microseconds(10);
  while (!lock.owns_lock()) {
    if (std::chrono::steady_clock::now() >= deadline) {
      break;
    }
    SleepFiber(delay);
    delay = std::min<std::chrono::microseconds>(delay * 2, std::chrono::microseconds(500));
    lock.try_lock();
  }
  return lock;
}

} // namespace yb::coro
