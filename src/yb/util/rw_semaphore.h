// Licensed to the Apache Software Foundation (ASF) under one
// or more contributor license agreements.  See the NOTICE file
// distributed with this work for additional information
// regarding copyright ownership.  The ASF licenses this file
// to you under the Apache License, Version 2.0 (the
// "License"); you may not use this file except in compliance
// with the License.  You may obtain a copy of the License at
//
//   http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing,
// software distributed under the License is distributed on an
// "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY
// KIND, either express or implied.  See the License for the
// specific language governing permissions and limitations
// under the License.
//
// The following only applies to changes made to this file as part of YugabyteDB development.
//
// Portions Copyright (c) YugabyteDB, Inc.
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

#include <sched.h>

#include <atomic>

#include <boost/smart_ptr/detail/yield_k.hpp>
#include "yb/util/logging.h"

#include "yb/gutil/atomicops.h"
#include "yb/gutil/port.h"

namespace yb {

// Read-Write semaphore. 32bit uint that contains the number of readers.
// When someone wants to write, tries to set the 32bit, and waits until
// the readers have finished. Readers are spinning while the write flag is set.
//
// This rw-semaphore makes no attempt at fairness, though it does avoid write
// starvation (no new readers may obtain the lock if a write is waiting).
//
// Given that this is currently based only on spinning (and not futex),
// it should only be used in cases where the lock is held for very short
// time intervals.
//
// If the semaphore is expected to always be released from the same thread
// that acquired it, use rw_spinlock instead.
//
// In order to support easier debugging of leaked locks, this class can track
// the stack trace of the last thread to lock it in write mode. To do so,
// uncomment the following define:
//   #define RW_SEMAPHORE_TRACK_HOLDER 1
// ... and then in gdb, print the contents of the semaphore, and you should
// see the collected stack trace.
class rw_semaphore {
#ifndef NDEBUG
  static constexpr int64_t kInvalidThreadId = -1;
#endif
 public:
  rw_semaphore() = default;
  ~rw_semaphore() = default;

  void lock_shared() {
    int loop_count = 0;
    // Readers register with one fetch_add, so concurrent readers never retry because of each
    // other. A reader that finds the write flag backs out and waits for the writer to finish.
    while (state_.fetch_add(1, std::memory_order_acquire) & kWriteFlag) {
      state_.fetch_sub(1, std::memory_order_relaxed);
      do {
        Backoff(loop_count++);
      } while (is_write_locked());
    }
  }

  void unlock_shared() {
    DCHECK_GT(state_.load(std::memory_order_relaxed) & kNumReadersMask, 0U)
        << "unlock_shared() called when there are no shared locks held";
    state_.fetch_sub(1, std::memory_order_release);
  }

  // Tries to acquire a write lock, if no one else has it.
  // This function retries on CAS failure and waits for readers to complete.
  bool try_lock() {
    int loop_count = 0;
    auto cur_state = state_.load(std::memory_order_relaxed);
    while (true) {
      // someone else has already the write lock
      if (cur_state & kWriteFlag) {
        return false;
      }
      if (state_.compare_exchange_weak(
              cur_state, cur_state | kWriteFlag, std::memory_order_relaxed)) {
        break;
      }
      Backoff(loop_count++);
    }

    WaitPendingReaders();
    RecordLockHolderStack();
    return true;
  }

  void lock() {
    int loop_count = 0;
    auto cur_state = state_.load(std::memory_order_relaxed);
    while (true) {
      if (!(cur_state & kWriteFlag)) {
        // The acquire barrier is in WaitPendingReaders.
        if (state_.compare_exchange_weak(
                cur_state, cur_state | kWriteFlag, std::memory_order_relaxed)) {
          break;
        }
      } else {
        cur_state = state_.load(std::memory_order_relaxed);
      }
      Backoff(loop_count++);
    }

    WaitPendingReaders();

#ifndef NDEBUG
    AssignWriterTid();
#endif // NDEBUG
    RecordLockHolderStack();
  }

  void unlock() {
    DCHECK(is_write_locked());

#ifndef NDEBUG
    writer_tid_ = kInvalidThreadId; // Invalid tid.
#endif // NDEBUG

    ResetLockHolderStack();
    // Readers that are backing out may still have their increment in the count, so clear only
    // the flag.
    state_.fetch_and(kNumReadersMask, std::memory_order_release);
  }

  // Return true if the lock is currently held for write by any thread.
  // See simple_semaphore::is_locked() for details about where this is useful.
  bool is_write_locked() const {
    return state_.load(std::memory_order_relaxed) & kWriteFlag;
  }

  // Return true if the lock is currently held, either for read or write
  // by any thread.
  // See simple_semaphore::is_locked() for details about where this is useful.
  bool is_locked() const {
    return state_.load(std::memory_order_relaxed);
  }

 private:
  static constexpr uint32_t kNumReadersMask = 0x7fffffff;
  static constexpr uint32_t kWriteFlag = 1U << 31;

  // Spins first, then yields the CPU, and sleeps only after a long wait. Boost's yield(k) sleeps
  // on every retry after the first, and on a busy node such a sleep lasts hundreds of
  // microseconds, so a reader that merely lost a CAS race to another reader stalled that long.
  static void Backoff(int loop_count) {
    if (loop_count < 64) {
#if defined(__x86_64__)
      __builtin_ia32_pause();
#elif defined(__aarch64__)
      asm volatile("yield");
#endif
    } else if (loop_count < 1024) {
      sched_yield();
    } else {
      boost::detail::yield(loop_count);
    }
  }

#ifdef RW_SEMAPHORE_TRACK_HOLDER
  StackTrace writer_stack_;
  void RecordLockHolderStack() {
    writer_stack_.Collect();
  }
  void ResetLockHolderStack() {
    writer_stack_.Reset();
  }
#else
  void RecordLockHolderStack() {
  }
  void ResetLockHolderStack() {
  }
#endif

  void WaitPendingReaders() {
    int loop_count = 0;
    while ((state_.load(std::memory_order_acquire) & kNumReadersMask) > 0) {
      Backoff(loop_count++);
    }
  }

 private:
  std::atomic<uint32_t> state_{0};
#ifndef NDEBUG
  void AssignWriterTid();

  int64_t writer_tid_ = kInvalidThreadId;
#endif // NDEBUG
};

} // namespace yb
