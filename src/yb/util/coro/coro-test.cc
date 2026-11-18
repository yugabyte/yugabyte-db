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
#include <stdexcept>
#include <thread>

#include <gtest/gtest.h>

#include "yb/util/coro/awaitables.h"
#include "yb/util/coro/macros.h"
#include "yb/util/coro/sync_wait.h"
#include "yb/util/coro/task.h"
#include "yb/util/backoff_waiter.h"
#include "yb/util/test_util.h"
#include "yb/util/thread_pool.h"
#include "yb/util/trace.h"

using namespace std::literals;

namespace yb::coro {

class CoroTest : public YBTest {
 protected:
  static std::unique_ptr<YBThreadPool> MakePool(const std::string& name, size_t workers) {
    return std::make_unique<YBThreadPool>(ThreadPoolOptions {
      .name = name,
      .max_workers = workers,
    });
  }
};

namespace {

Task<int> Answer() {
  co_return 42;
}

Task<int64_t> SumTo(int64_t n) {
  if (n == 0) {
    co_return 0;
  }
  co_return n + co_await SumTo(n - 1);
}

Task<void> Throws() {
  throw std::runtime_error("boom");
  co_return;
}

Task<Result<int>> MaybeValue(bool ok) {
  if (!ok) {
    co_return STATUS(InvalidArgument, "no value");
  }
  co_return 7;
}

Task<Status> UsesMacros(bool ok) {
  auto value = CO_VERIFY_RESULT(co_await MaybeValue(ok));
  CO_SCHECK(value == 7, IllegalState, "Unexpected value $0", value);
  Status ok_status;
  CO_RETURN_NOT_OK(ok_status);
  co_return Status::OK();
}

// Completes `completion` from a freshly started thread after `delay`.
template <class Completion, class... Args>
void CompleteFromThread(Completion completion, std::chrono::microseconds delay, Args... args) {
  std::thread([completion = std::move(completion), delay, args...]() mutable {
    std::this_thread::sleep_for(delay);
    completion(args...);
  }).detach();
}

} // namespace

TEST_F(CoroTest, ReturnsValue) {
  ASSERT_EQ(SyncWait(Answer()), 42);
}

TEST_F(CoroTest, DeepChainUsesConstantStack) {
  constexpr int64_t kDepth = 200000;
  ASSERT_EQ(SyncWait(SumTo(kDepth)), kDepth * (kDepth + 1) / 2);
}

TEST_F(CoroTest, ExceptionPropagates) {
  ASSERT_THROW(SyncWait(Throws()), std::runtime_error);
}

TEST_F(CoroTest, StatusMacros) {
  ASSERT_OK(SyncWait(UsesMacros(true)));
  auto status = SyncWait(UsesMacros(false));
  ASSERT_TRUE(status.IsInvalidArgument()) << status;
}

TEST_F(CoroTest, CallbackCompletesSynchronously) {
  auto task = []() -> Task<int> {
    co_return co_await WaitForCallback<int>([](auto completion) { completion(5); });
  };
  ASSERT_EQ(SyncWait(task()), 5);
}

TEST_F(CoroTest, CallbackCompletesOnAnotherThread) {
  auto task = []() -> Task<Status> {
    co_return co_await WaitForCallback<Status>([](auto completion) {
      CompleteFromThread(std::move(completion), 2ms, STATUS(TimedOut, "late"));
    });
  };
  ASSERT_TRUE(SyncWait(task()).IsTimedOut());
}

TEST_F(CoroTest, VoidCallback) {
  std::atomic<int> calls{0};
  auto task = [&calls]() -> Task<void> {
    co_await WaitForCallback<void>([&calls](auto completion) {
      ++calls;
      CompleteFromThread(std::move(completion), 1ms);
    });
  };
  SyncWait(task());
  ASSERT_EQ(calls.load(), 1);
}

TEST_F(CoroTest, ScheduleOnSwitchesThreads) {
  auto pool = MakePool("coro_a", 2);
  ThreadPoolExecutor executor(pool.get());
  auto task = [&]() -> Task<bool> {
    bool before = pool->OwnsThisThread();
    co_await ScheduleOn(&executor);
    co_return !before && pool->OwnsThisThread() && CurrentExecutor() == &executor;
  };
  ASSERT_TRUE(SyncWait(task()));
  pool->Shutdown();
}

// A coroutine that suspends on a pool thread must resume on that pool even when the callback that
// wakes it runs on an unrelated thread.
TEST_F(CoroTest, ResumesOnSuspendingExecutor) {
  auto pool = MakePool("coro_affinity", 4);
  ThreadPoolExecutor executor(pool.get());
  auto task = [&]() -> Task<int> {
    int on_pool = 0;
    for (int i = 0; i != 50; ++i) {
      co_await WaitForCallback<void>([](auto completion) {
        CompleteFromThread(std::move(completion), 10us);
      });
      on_pool += pool->OwnsThisThread();
    }
    co_return on_pool;
  };
  ASSERT_EQ(SyncWait(task(), &executor), 50);
  pool->Shutdown();
}

TEST_F(CoroTest, ContextFollowsChainAcrossThreads) {
  auto pool = MakePool("coro_ctx", 2);
  ThreadPoolExecutor executor(pool.get());
  scoped_refptr<Trace> trace(new Trace);
  std::atomic<Trace*> seen_on_pool{nullptr};
  std::atomic<Trace*> pool_trace_after{reinterpret_cast<Trace*>(1)};
  auto task = [&]() -> Task<void> {
    co_await ScheduleOn(&executor);
    seen_on_pool = Trace::CurrentTrace();
    co_await WaitForCallback<void>([](auto completion) {
      CompleteFromThread(std::move(completion), 1ms);
    });
    EXPECT_EQ(Trace::CurrentTrace(), trace.get());
  };
  {
    ScopedAdoptTrace adopt(trace.get());
    SyncWait(task());
  }
  ASSERT_EQ(seen_on_pool.load(), trace.get());
  ASSERT_OK(pool->Submit([&pool_trace_after] { pool_trace_after = Trace::CurrentTrace(); }));
  ASSERT_OK(WaitFor(
      [&] { return pool_trace_after.load() != reinterpret_cast<Trace*>(1); }, 5s, "pool task"));
  ASSERT_EQ(pool_trace_after.load(), nullptr);
  pool->Shutdown();
}

TEST_F(CoroTest, AsyncEventWakesAllWaiters) {
  auto pool = MakePool("coro_event", 4);
  ThreadPoolExecutor executor(pool.get());
  AsyncEvent event;
  AsyncScope scope;
  std::atomic<int> woken{0};
  constexpr int kWaiters = 64;
  // Coroutine lambdas must not capture: the closure is a temporary that dies before the task runs.
  auto waiter = [](AsyncEvent* event, std::atomic<int>* woken) -> Task<void> {
    co_await *event;
    ++*woken;
  };
  for (int i = 0; i != kWaiters; ++i) {
    scope.Spawn(&executor, waiter(&event, &woken));
  }
  std::this_thread::sleep_for(20ms);
  ASSERT_EQ(woken.load(), 0);
  event.Set();
  scope.Join();
  ASSERT_EQ(woken.load(), kWaiters);
  auto late = [&]() -> Task<bool> {
    co_await event;
    co_return true;
  };
  ASSERT_TRUE(SyncWait(late()));
  pool->Shutdown();
}

TEST_F(CoroTest, Stress) {
  auto pool_a = MakePool("coro_sa", 4);
  auto pool_b = MakePool("coro_sb", 4);
  ThreadPoolExecutor a(pool_a.get());
  ThreadPoolExecutor b(pool_b.get());
  AsyncScope scope;
  std::atomic<int64_t> total{0};
  constexpr int kTasks = 2000;
  constexpr int kHops = 20;
  auto bouncer = [](
      int i, Executor* a, Executor* b, std::atomic<int64_t>* total) -> Task<void> {
    int64_t local = 0;
    for (int hop = 0; hop != kHops; ++hop) {
      co_await ScheduleOn((hop & 1) ? a : b);
      local += co_await WaitForCallback<int>([i, hop](auto completion) {
        if ((i + hop) % 3 == 0) {
          completion(1);
        } else {
          CompleteFromThread(std::move(completion), 0us, 1);
        }
      });
    }
    *total += local;
  };
  for (int i = 0; i != kTasks; ++i) {
    scope.Spawn(&a, bouncer(i, &a, &b, &total));
  }
  scope.Join();
  ASSERT_EQ(total.load(), int64_t{kTasks} * kHops);
  pool_a->Shutdown();
  pool_b->Shutdown();
}

} // namespace yb::coro
