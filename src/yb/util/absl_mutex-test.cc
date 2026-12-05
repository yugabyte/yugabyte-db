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

#include <atomic>
#include <mutex>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "yb/util/absl_mutex.h"
#include "yb/util/backoff_waiter.h"
#include "yb/util/monotime.h"
#include "yb/util/shared_lock.h"
#include "yb/util/test_thread_holder.h"
#include "yb/util/test_util.h"

namespace yb {

class AbslMutexTest : public YBTest {};

// CatalogManager relies on this: once a writer waits, new readers queue behind it instead of
// joining a long shared holder and starving the writer. Timings are in shared_mutex-benchmark.
TEST_F(AbslMutexTest, ReadersQueueBehindWaitingWriter) {
  constexpr int kReaders = 20;
  AbslMutex mutex;
  mutex.lock_shared();

  std::atomic<int> next_position{0};
  std::atomic<int> writer_position{-1};
  std::atomic<int> readers_started{0};
  std::atomic<int> readers_in{0};
  std::vector<int> reader_positions(kReaders, -1);

  TestThreadHolder threads;
  threads.AddThread([&] {
    std::lock_guard lock(mutex);
    writer_position = next_position++;
  });

  // The test holds the lock shared and nothing else waits, so a failed try_lock_shared means the
  // writer is queued: absl::Mutex::ReaderTryLock fails once any thread waits.
  auto writer_queued = WaitFor([&mutex] {
    if (mutex.try_lock_shared()) {
      mutex.unlock_shared();
      return false;
    }
    return true;
  }, MonoDelta::FromSeconds(30), "writer queued on the mutex");

  int readers_in_before_release = 0;
  if (writer_queued.ok()) {
    for (int i = 0; i < kReaders; ++i) {
      threads.AddThread([&, i] {
        ++readers_started;
        SharedLock<AbslMutex> lock(mutex);
        ++readers_in;
        reader_positions[i] = next_position++;
      });
    }
    while (readers_started.load() < kReaders) {
      std::this_thread::yield();
    }
    // A lock without writer preference would let these readers join the shared holder. The sleep
    // gives such a lock time to do that; it cannot make a correct lock fail.
    SleepFor(MonoDelta::FromMilliseconds(100));
    readers_in_before_release = readers_in.load();
  }

  // Released before any ASSERT, so that a failure does not leave the threads blocked in the join.
  mutex.unlock_shared();
  threads.JoinAll();

  ASSERT_OK(writer_queued);
  ASSERT_EQ(readers_in_before_release, 0)
      << "Readers got the lock while a writer was waiting";
  ASSERT_EQ(writer_position.load(), 0) << "A reader got the lock before the waiting writer";
  for (int position : reader_positions) {
    ASSERT_GT(position, 0);
  }
}

} // namespace yb
