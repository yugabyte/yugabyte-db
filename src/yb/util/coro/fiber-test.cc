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

#include <fcntl.h>
#include <unistd.h>

#include <atomic>
#include <condition_variable>
#include <deque>
#include <future>
#include <random>
#include <thread>

#include <gtest/gtest.h>

#include "yb/util/async_io.h"
#include "yb/util/async_util.h"
#include "yb/util/backoff_waiter.h"
#include "yb/util/countdown_latch.h"
#include "yb/util/coro/fiber.h"
#include "yb/util/coro/fiber_cv.h"
#include "yb/util/coro/fiber_lock.h"
#include "yb/util/coro/fiber_mutex.h"
#include "yb/util/coro/sync_wait.h"
#include "yb/util/coro/task.h"
#include "yb/util/test_util.h"
#include "yb/util/trace.h"

using namespace std::literals;

namespace yb::coro {

namespace {

class FunctionTask : public ThreadPoolTask {
 public:
  explicit FunctionTask(std::function<void()> function) : function_(std::move(function)) {}
  void Run() override { function_(); }
  void Done(const Status&) override { delete this; }

 private:
  std::function<void()> function_;
};

// A single-threaded executor that hosts fibers, like a reactor shard.
class TestShard : public Executor {
 public:
  TestShard() {
    std::promise<std::thread::id> id;
    auto id_future = id.get_future();
    thread_ = std::thread([this, &id] {
      id.set_value(std::this_thread::get_id());
      Run();
    });
    thread_id_ = id_future.get();
  }

  ~TestShard() { Stop(); }

  void Schedule(std::coroutine_handle<> handle, const TaskContext* context) override {
    Post(new FunctionTask([handle, context] { Resume(handle, context); }));
  }

  void Post(ThreadPoolTask* task) override {
    std::lock_guard lock(mutex_);
    queue_.push_back(task);
    cond_.notify_one();
  }

  bool IsCurrentThread() const override { return std::this_thread::get_id() == thread_id_; }
  bool SupportsFibers() const override { return true; }

  // Runs `function` on a fiber on this shard and waits for it to finish.
  void RunOnFiberAndWait(std::function<void()> function) {
    CountDownLatch latch(1);
    Fiber::Start(this, [&] {
      function();
      latch.CountDown();
    });
    latch.Wait();
  }

  size_t tasks_run() const { return tasks_run_.load(); }

  void Stop() {
    {
      std::lock_guard lock(mutex_);
      if (stop_) {
        return;
      }
      stop_ = true;
      cond_.notify_one();
    }
    thread_.join();
  }

 private:
  void Run() {
    ScopedCurrentExecutor scoped_executor(this);
    for (;;) {
      auto next_deadline = RunDueFiberTimers();
      std::deque<ThreadPoolTask*> batch;
      {
        std::unique_lock lock(mutex_);
        if (queue_.empty()) {
          if (stop_ && LiveFibersOnThisThread() == 0) {
            break;
          }
          cond_.wait_until(lock, std::min(next_deadline, std::chrono::steady_clock::now() + 10ms));
        }
        batch.swap(queue_);
      }
      for (auto* task : batch) {
        task->Run();
        task->Done(Status::OK());
        ++tasks_run_;
      }
    }
  }

  std::thread thread_;
  std::thread::id thread_id_;
  std::mutex mutex_;
  std::condition_variable cond_;
  std::deque<ThreadPoolTask*> queue_;
  bool stop_ = false;
  std::atomic<size_t> tasks_run_{0};
};

void CompleteLater(std::function<void()> function, std::chrono::milliseconds delay) {
  std::thread([function = std::move(function), delay] {
    std::this_thread::sleep_for(delay);
    function();
  }).detach();
}

} // namespace

class FiberTest : public YBTest {
 protected:
  void SetUp() override {
    YBTest::SetUp();
    if (!FibersSupported()) {
      GTEST_SKIP() << "Fibers are not supported on this platform";
    }
  }
};

TEST_F(FiberTest, RunsToCompletion) {
  TestShard shard;
  std::atomic<bool> on_fiber{false};
  std::atomic<bool> on_shard{false};
  shard.RunOnFiberAndWait([&] {
    on_fiber = Fiber::Current() != nullptr && OnFiber();
    on_shard = shard.IsCurrentThread();
  });
  ASSERT_TRUE(on_fiber);
  ASSERT_TRUE(on_shard);
}

TEST_F(FiberTest, ParkedFiberDoesNotBlockShard) {
  TestShard shard;
  std::promise<FiberWaitTokenPtr> token_promise;
  CountDownLatch first_done(1);
  Fiber::Start(&shard, [&] {
    auto token = NewFiberWaitToken();
    token_promise.set_value(token);
    ASSERT_TRUE(ParkFiber(token));
    first_done.CountDown();
  });
  auto token = token_promise.get_future().get();

  // The first fiber is parked; others still run.
  std::atomic<bool> second_ran{false};
  shard.RunOnFiberAndWait([&] { second_ran = true; });
  ASSERT_TRUE(second_ran);
  ASSERT_EQ(first_done.count(), 1);

  ASSERT_TRUE(token->Wake());
  ASSERT_FALSE(token->Wake());
  first_done.Wait();
}

TEST_F(FiberTest, ParkTimesOut) {
  TestShard shard;
  std::atomic<bool> woken{true};
  std::chrono::steady_clock::duration elapsed{};
  shard.RunOnFiberAndWait([&] {
    auto start = std::chrono::steady_clock::now();
    woken = ParkFiber(NewFiberWaitToken(), start + 30ms);
    elapsed = std::chrono::steady_clock::now() - start;
  });
  ASSERT_FALSE(woken);
  ASSERT_GE(elapsed, 30ms);
  ASSERT_LT(elapsed, 5s);
}

TEST_F(FiberTest, LateWakeDoesNotResumeLaterPark) {
  TestShard shard;
  shard.RunOnFiberAndWait([&] {
    auto first = NewFiberWaitToken();
    ASSERT_FALSE(ParkFiber(first, std::chrono::steady_clock::now() + 5ms));
    // A waker of the timed-out park arrives late; the next park must still wait for its own.
    ASSERT_FALSE(first->Wake());
    auto second = NewFiberWaitToken();
    auto start = std::chrono::steady_clock::now();
    ASSERT_FALSE(ParkFiber(second, start + 20ms));
    ASSERT_GE(std::chrono::steady_clock::now() - start, 20ms);
  });
}

// A token woken before its park leaves a pending wake on the fiber; the next park must still wait
// for its own token.
TEST_F(FiberTest, EarlyWakeDoesNotEndNextPark) {
  TestShard shard;
  std::promise<FiberWaitTokenPtr> second_promise;
  CountDownLatch done(1);
  std::atomic<bool> second_returned_early{false};
  Fiber::Start(&shard, [&] {
    auto first = NewFiberWaitToken();
    std::thread([first] { first->Wake(); }).join();
    ASSERT_TRUE(ParkFiber(first));
    auto second = NewFiberWaitToken();
    second_promise.set_value(second);
    ParkFiber(second);
    second_returned_early = !second->woken();
    done.CountDown();
  });
  auto second = second_promise.get_future().get();
  ASSERT_FALSE(done.WaitFor(50ms));
  second->Wake();
  done.Wait();
  ASSERT_FALSE(second_returned_early);
}

TEST_F(FiberTest, FiberCondVar) {
  TestShard shard;
  std::mutex mutex;
  FiberCondVar cond;
  bool ready = false;
  CountDownLatch waiting(1);
  CountDownLatch done(1);
  Fiber::Start(&shard, [&] {
    std::unique_lock lock(mutex);
    waiting.CountDown();
    cond.wait(lock, [&] { return ready; });
    done.CountDown();
  });
  waiting.Wait();
  std::atomic<bool> other_ran{false};
  shard.RunOnFiberAndWait([&] { other_ran = true; });
  ASSERT_TRUE(other_ran);
  {
    std::lock_guard lock(mutex);
    ready = true;
  }
  cond.notify_all();
  done.Wait();

  // Timed wait, on a fiber and off one.
  shard.RunOnFiberAndWait([&] {
    std::unique_lock lock(mutex);
    ASSERT_FALSE(cond.wait_for(lock, 10ms, [] { return false; }));
  });
  std::unique_lock lock(mutex);
  ASSERT_FALSE(cond.wait_for(lock, 10ms, [] { return false; }));
}

// A fiber that finds a FiberMutex held by another fiber of its shard parks instead of blocking
// the shard's thread, even while the holder is itself parked, and runs as soon as it is released.
TEST_F(FiberTest, FiberMutexParksBehindParkedHolder) {
  TestShard shard;
  FiberMutex mutex;
  std::promise<FiberWaitTokenPtr> holder_token;
  CountDownLatch holder_done(1);
  CountDownLatch waiter_done(1);
  std::vector<int> order;
  Fiber::Start(&shard, [&] {
    std::unique_lock lock(mutex);
    auto token = NewFiberWaitToken();
    holder_token.set_value(token);
    ASSERT_TRUE(ParkFiber(token));
    order.push_back(1);
    lock.unlock();
    holder_done.CountDown();
  });
  auto token = holder_token.get_future().get();
  Fiber::Start(&shard, [&] {
    std::unique_lock lock(mutex);
    order.push_back(2);
    waiter_done.CountDown();
  });
  std::atomic<bool> other_ran{false};
  shard.RunOnFiberAndWait([&] { other_ran = true; });
  ASSERT_TRUE(other_ran);
  ASSERT_EQ(waiter_done.count(), 1);
  ASSERT_TRUE(token->Wake());
  holder_done.Wait();
  waiter_done.Wait();
  ASSERT_EQ(order, (std::vector<int>{1, 2}));
}

// A thread holding the mutex wakes the fiber parked on it when it unlocks, and a deadline on a
// fiber or a thread gives up while it is held.
TEST_F(FiberTest, FiberMutexThreadHolderAndDeadline) {
  TestShard shard;
  FiberTimedMutex mutex;
  std::unique_lock held(mutex);
  CountDownLatch done(1);
  Fiber::Start(&shard, [&] {
    std::unique_lock lock(mutex);
    done.CountDown();
  });
  shard.RunOnFiberAndWait([&] {
    std::unique_lock lock(mutex, std::defer_lock);
    ASSERT_FALSE(lock.try_lock_until(std::chrono::steady_clock::now() + 10ms));
  });
  std::thread([&] {
    std::unique_lock lock(mutex, std::defer_lock);
    ASSERT_FALSE(lock.try_lock_until(std::chrono::steady_clock::now() + 10ms));
  }).join();
  ASSERT_EQ(done.count(), 1);
  held.unlock();
  done.Wait();
}

// Fibers on two shards and plain threads increment a counter under the mutex; none is lost and
// nobody hangs.
TEST_F(FiberTest, FiberMutexStress) {
  constexpr int kFibersPerShard = 50;
  constexpr int kThreads = 4;
  constexpr int kIterations = 2000;
  TestShard shards[2];
  FiberMutex mutex;
  int64_t counter = 0;
  CountDownLatch done(2 * kFibersPerShard + kThreads);
  for (auto& shard : shards) {
    for (int i = 0; i != kFibersPerShard; ++i) {
      Fiber::Start(&shard, [&, i] {
        for (int j = 0; j != kIterations / 10; ++j) {
          std::unique_lock lock(mutex);
          ++counter;
          if ((i + j) % 7 == 0) {
            // Park while holding it, so that others of this shard queue behind a parked holder.
            YieldFiber();
          }
        }
        done.CountDown();
      });
    }
  }
  std::vector<std::thread> threads;
  for (int i = 0; i != kThreads; ++i) {
    threads.emplace_back([&] {
      for (int j = 0; j != kIterations; ++j) {
        std::unique_lock lock(mutex);
        ++counter;
      }
      done.CountDown();
    });
  }
  ASSERT_TRUE(done.WaitFor(60s));
  for (auto& thread : threads) {
    thread.join();
  }
  std::unique_lock lock(mutex);
  ASSERT_EQ(counter, 2 * kFibersPerShard * (kIterations / 10) + kThreads * kIterations);
}

// BasicFiberCondVar over a FiberMutex: a fiber waits, a thread waits with a timeout.
TEST_F(FiberTest, FiberCondVarWithFiberMutex) {
  TestShard shard;
  FiberMutex mutex;
  BasicFiberCondVar<FiberMutex> cond;
  bool ready = false;
  CountDownLatch waiting(1);
  CountDownLatch done(1);
  Fiber::Start(&shard, [&] {
    std::unique_lock lock(mutex);
    waiting.CountDown();
    cond.wait(lock, [&] { return ready; });
    done.CountDown();
  });
  waiting.Wait();
  {
    std::lock_guard lock(mutex);
    ready = true;
  }
  cond.notify_all();
  done.Wait();
  std::unique_lock lock(mutex);
  ASSERT_FALSE(cond.wait_for(lock, 10ms, [] { return false; }));
}

TEST_F(FiberTest, CountDownLatchParks) {
  TestShard shard;
  CountDownLatch latch(1);
  CountDownLatch done(1);
  Fiber::Start(&shard, [&] {
    latch.Wait();
    done.CountDown();
  });
  std::atomic<bool> other_ran{false};
  shard.RunOnFiberAndWait([&] { other_ran = true; });
  ASSERT_TRUE(other_ran);
  ASSERT_EQ(done.count(), 1);
  latch.CountDown();
  done.Wait();

  // Timed wait that expires.
  shard.RunOnFiberAndWait([&] {
    CountDownLatch never(1);
    ASSERT_FALSE(never.WaitFor(10ms));
  });
}

TEST_F(FiberTest, SynchronizerParks) {
  TestShard shard;
  Status result;
  shard.RunOnFiberAndWait([&] {
    Synchronizer sync;
    auto callback = sync.AsStdStatusCallback();
    CompleteLater([callback] { callback(STATUS(NotFound, "test")); }, 20ms);
    result = sync.Wait();
  });
  ASSERT_TRUE(result.IsNotFound()) << result;
}

TEST_F(FiberTest, TraceIsIsolatedPerFiber) {
  TestShard shard;
  constexpr int kFibers = 8;
  std::atomic<int> mismatches{0};
  CountDownLatch parked(kFibers);
  CountDownLatch release(1);
  CountDownLatch done(kFibers);
  for (int i = 0; i != kFibers; ++i) {
    Fiber::Start(&shard, [&] {
      scoped_refptr<Trace> trace(new Trace);
      {
        ADOPT_TRACE(trace.get());
        parked.CountDown();
        release.Wait();
        if (Trace::CurrentTrace() != trace.get()) {
          ++mismatches;
        }
      }
      if (Trace::CurrentTrace() != nullptr) {
        ++mismatches;
      }
      done.CountDown();
    });
  }
  parked.Wait();
  release.CountDown();
  done.Wait();
  ASSERT_EQ(mismatches, 0);
  // The shard thread itself must be left without a trace.
  std::atomic<bool> clean{false};
  shard.Post(new FunctionTask([&] { clean = Trace::CurrentTrace() == nullptr; }));
  shard.RunOnFiberAndWait([] {});
  ASSERT_TRUE(clean);
}

namespace {

Task<int> SumOnFiber(int n) {
  int result = 0;
  co_await RunOnFiber([&] {
    SleepFiber(5ms);
    for (int i = 1; i <= n; ++i) {
      result += i;
    }
  });
  co_return result;
}

Task<void> ThrowOnFiber() {
  co_await RunOnFiber([] { throw std::runtime_error("from fiber"); });
}

} // namespace

TEST_F(FiberTest, RunOnFiberFromCoroutine) {
  TestShard shard;
  ASSERT_EQ(SyncWait(SumOnFiber(100), &shard), 5050);
  ASSERT_THROW(SyncWait(ThrowOnFiber(), &shard), std::runtime_error);
  // Off an executor the function runs inline.
  ASSERT_EQ(SyncWait(SumOnFiber(10)), 55);
}

namespace {

__attribute__((noinline)) int UseStack(int depth) {
  volatile char buffer[1024];
  buffer[0] = static_cast<char>(depth);
  if (depth == 0) {
    return buffer[0];
  }
  return UseStack(depth - 1) + buffer[0];
}

} // namespace

TEST_F(FiberTest, DeepStack) {
  TestShard shard;
  int result = -1;
  // About 300 KiB of the default 512 KiB stack.
  shard.RunOnFiberAndWait([&] { result = UseStack(300); });
  ASSERT_GE(result, 0);
}

TEST_F(FiberTest, NoParkScope) {
  TestShard shard;
  shard.RunOnFiberAndWait([&] {
    ASSERT_TRUE(OnFiber());
    {
      ScopedFiberNoPark no_park;
      ASSERT_FALSE(OnFiber());
      // Blocks the thread like on a plain thread.
      CountDownLatch latch(1);
      ASSERT_FALSE(latch.WaitFor(5ms));
    }
    ASSERT_TRUE(OnFiber());
  });
}

// The no-inline scope belongs to the fiber: another fiber that runs on the same thread while the
// first is parked inside the scope may still run work inline.
TEST_F(FiberTest, NoInlineScopeFollowsFiber) {
  TestShard shard;
  ASSERT_FALSE(OnFiberInlineOk());
  std::promise<FiberWaitTokenPtr> token_promise;
  CountDownLatch done(1);
  std::atomic<bool> inline_ok_in_scope{true};
  std::atomic<bool> inline_ok_after_park{true};
  std::atomic<bool> inline_ok_after_scope{false};
  Fiber::Start(&shard, [&] {
    {
      ScopedFiberNoInline no_inline;
      inline_ok_in_scope = OnFiberInlineOk();
      auto token = NewFiberWaitToken();
      token_promise.set_value(token);
      ParkFiber(token);
      inline_ok_after_park = OnFiberInlineOk();
    }
    inline_ok_after_scope = OnFiberInlineOk();
    done.CountDown();
  });
  auto token = token_promise.get_future().get();
  std::atomic<bool> other_inline_ok{false};
  shard.RunOnFiberAndWait([&] { other_inline_ok = OnFiberInlineOk(); });
  ASSERT_TRUE(other_inline_ok);
  token->Wake();
  done.Wait();
  ASSERT_FALSE(inline_ok_in_scope);
  ASSERT_FALSE(inline_ok_after_park);
  ASSERT_TRUE(inline_ok_after_scope);
}

TEST_F(FiberTest, BlockingFileIoOnFiber) {
  TestShard shard;
  auto path = GetTestPath("fiber_io");
  {
    int fd = open(path.c_str(), O_CREAT | O_RDWR | O_TRUNC, 0644);
    ASSERT_GE(fd, 0);
    std::string data = "hello fibers";
    ASSERT_EQ(write(fd, data.data(), data.size()), static_cast<ssize_t>(data.size()));
    close(fd);
  }
  std::string read_back(12, '\0');
  int64_t result = -1;
  shard.RunOnFiberAndWait([&] {
    int fd = open(path.c_str(), O_RDONLY);
    result = RunFileIo(AsyncIoOp::kRead, fd, read_back.data(), nullptr, read_back.size(), 0);
    close(fd);
  });
  ASSERT_EQ(result, 12);
  ASSERT_EQ(read_back, "hello fibers");
}

// Many fibers on several shards park and get woken from arbitrary threads, with racing timeouts.
TEST_F(FiberTest, Stress) {
  constexpr int kShards = 4;
  constexpr int kFibersPerShard = 500;
  constexpr int kParksPerFiber = 20;
  std::vector<std::unique_ptr<TestShard>> shards;
  for (int i = 0; i != kShards; ++i) {
    shards.push_back(std::make_unique<TestShard>());
  }

  std::mutex tokens_mutex;
  std::vector<FiberWaitTokenPtr> tokens;
  std::atomic<int> finished{0};
  std::atomic<int> wrong_thread{0};
  std::atomic<bool> stop_wakers{false};

  std::vector<std::thread> wakers;
  for (int i = 0; i != 4; ++i) {
    wakers.emplace_back([&, i] {
      std::mt19937 rng(i);
      while (!stop_wakers.load()) {
        FiberWaitTokenPtr token;
        {
          std::lock_guard lock(tokens_mutex);
          if (!tokens.empty()) {
            auto index = rng() % tokens.size();
            token = tokens[index];
            tokens[index] = tokens.back();
            tokens.pop_back();
          }
        }
        if (token) {
          token->Wake();
        } else {
          std::this_thread::yield();
        }
      }
    });
  }

  for (int s = 0; s != kShards; ++s) {
    auto* shard = shards[s].get();
    for (int f = 0; f != kFibersPerShard; ++f) {
      Fiber::Start(shard, [&, shard, f] {
        for (int p = 0; p != kParksPerFiber; ++p) {
          auto token = NewFiberWaitToken();
          {
            std::lock_guard lock(tokens_mutex);
            tokens.push_back(token);
          }
          // Some parks time out while a waker may be racing to wake them.
          auto deadline = (f + p) % 7 == 0 ? std::chrono::steady_clock::now() + 1ms
                                           : std::chrono::steady_clock::time_point::max();
          ParkFiber(token, deadline);
          if (!shard->IsCurrentThread()) {
            ++wrong_thread;
          }
        }
        ++finished;
      });
    }
  }

  ASSERT_OK(WaitFor([&] { return finished.load() == kShards * kFibersPerShard; },
                    MonoDelta::FromSeconds(60),
                    "All fibers finish"));
  stop_wakers = true;
  for (auto& waker : wakers) {
    waker.join();
  }
  ASSERT_EQ(wrong_thread, 0);
  shards.clear();
}

} // namespace yb::coro
