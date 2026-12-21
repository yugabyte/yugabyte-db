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

// Reader/writer lock behavior when many readers and a writer contend for one lock, for the three
// shared locks in the tree: rw_spinlock, RWMutex (writer-preferring, as leader_mutex_ uses it) and
// AbslMutex. Each case is one scenario run once per repetition; the reported time is the interval
// named in the case's comment, and the counters hold the rest of the measurements.
//
// Build and run (use a release build for meaningful numbers):
//   ./yb_build.sh release --cxx-benchmark shared_mutex-benchmark
// Add --benchmark-args '--benchmark_filter=AbslMutex' to run one lock type, or a case name such as
// Convoy to run one case. The rw_spinlock cases take the longest: its waiters burn CPU.

#include <benchmark/benchmark.h>

#include <algorithm>
#include <atomic>
#include <mutex>
#include <thread>
#include <vector>

#include "yb/util/absl_mutex.h"
#include "yb/util/backoff_waiter.h"
#include "yb/util/countdown_latch.h"
#include "yb/util/locks.h"
#include "yb/util/monotime.h"
#include "yb/util/rw_mutex.h"
#include "yb/util/shared_lock.h"
#include "yb/util/stopwatch.h"
#include "yb/util/thread_holder.h"

namespace yb {
namespace {

class WriterPreferringRWMutex : public RWMutex {
 public:
  WriterPreferringRWMutex() : RWMutex(Priority::PREFER_WRITING) {}
};

// CPU-bound work whose duration depends on how much CPU the calling thread gets.
uint64_t Spin(uint64_t iterations) {
  uint64_t x = 1;
  for (uint64_t i = 0; i < iterations; ++i) {
    x = x * 6364136223846793005ULL + 1442695040888963407ULL;
    // Keeps the compiler from collapsing the loop into a closed form.
    asm volatile("" : "+r"(x));
  }
  return x;
}

double CpuSeconds(const CpuTimes& times) {
  return times.user_cpu_seconds() + times.system_cpu_seconds();
}

double MicrosSince(MonoTime start, MonoTime end) {
  return (end - start).ToMicroseconds();
}

// Settling time for the given number of just-started threads to block on the lock before the timed
// part of a case. Only the measurement depends on it.
void SettleWaiters(int waiters) {
  SleepFor(MonoDelta::FromMilliseconds(100 + waiters / 4));
}

// The caller holds mutex shared, with no other thread waiting, so the queued thread can only be
// the writer it just started.
template <class Mutex>
bool WriterQueued(Mutex& mutex) {
  if constexpr (requires { mutex.try_lock_shared(); }) {
    // absl::Mutex::ReaderTryLock fails once any thread is queued, and a writer-preferring pthread
    // rwlock fails tryrdlock once a writer waits.
    if (mutex.try_lock_shared()) {
      mutex.unlock_shared();
      return false;
    }
    return true;
  } else {
    // rw_spinlock sets its write flag before it waits for the readers to drain.
    return mutex.is_write_locked();
  }
}

template <class Mutex>
Status WaitUntilWriterQueued(Mutex& mutex) {
  return WaitFor(
      [&mutex] { return WriterQueued(mutex); }, MonoDelta::FromSeconds(30),
      "writer queued on the mutex");
}

// Starts count threads that each take the lock shared and record when they got it, and returns
// once all of them are about to call lock_shared() and have had time to block.
template <class Mutex>
void StartSharedWaiters(
    ThreadHolder& threads, Mutex& mutex, std::vector<MonoTime>& acquired) {
  std::atomic<size_t> started{0};
  for (size_t i = 0; i < acquired.size(); ++i) {
    threads.AddThread([&, i] {
      ++started;
      SharedLock<Mutex> lock(mutex);
      acquired[i] = MonoTime::Now();
    });
  }
  while (started.load() < acquired.size()) {
    std::this_thread::yield();
  }
  SettleWaiters(static_cast<int>(acquired.size()));
}

constexpr uint64_t kConvoyWork = 2'000'000'000ULL;

double ConvoyWorkAloneSeconds() {
  static const double result = [] {
    auto start = MonoTime::Now();
    benchmark::DoNotOptimize(Spin(kConvoyWork));
    return (MonoTime::Now() - start).ToSeconds();
  }();
  return result;
}

// The CE-1824 convoy: a long shared holder (the backup repack), a queued writer (the bg task) and
// thousands of RPC threads queued behind the writer. Time: how long the holder's fixed amount of
// work takes. Counters: that time over the uncontended time, and the cores the process burns
// meanwhile.
template <class Mutex>
void BM_Convoy(benchmark::State& state) {
  const auto num_waiters = static_cast<size_t>(state.range(0));
  const double alone = ConvoyWorkAloneSeconds();
  for (auto _ : state) {
    Mutex mutex;
    CountDownLatch holder_locked(1);
    CountDownLatch go(1);
    CpuTimes hold;
    MonoTime holder_out;
    MonoTime writer_in;
    std::vector<MonoTime> waiter_in(num_waiters);

    ThreadHolder threads;
    threads.AddThread([&] {
      SharedLock<Mutex> lock(mutex);
      holder_locked.CountDown();
      go.Wait();
      Stopwatch sw(Stopwatch::ALL_THREADS);
      sw.start();
      benchmark::DoNotOptimize(Spin(kConvoyWork));
      sw.stop();
      hold = sw.elapsed();
      holder_out = MonoTime::Now();
    });
    holder_locked.Wait();

    threads.AddThread([&] {
      std::lock_guard lock(mutex);
      writer_in = MonoTime::Now();
    });
    auto writer_queued = WaitUntilWriterQueued(mutex);
    if (!writer_queued.ok()) {
      go.CountDown();
      threads.JoinAll();
      state.SkipWithError(writer_queued.ToString());
      break;
    }
    StartSharedWaiters(threads, mutex, waiter_in);
    go.CountDown();
    threads.JoinAll();

    if (writer_in < holder_out) {
      state.SkipWithError("Writer got the lock before the shared holder let go");
      break;
    }
    if (num_waiters > 0 && *std::min_element(waiter_in.begin(), waiter_in.end()) < writer_in) {
      state.SkipWithError("A waiter got the lock before the queued writer");
      break;
    }
    state.SetIterationTime(hold.wall_seconds());
    state.counters["slowdown"] = hold.wall_seconds() / alone;
    state.counters["cores"] = CpuSeconds(hold) / hold.wall_seconds();
  }
}

// Steady state: many threads take the lock shared for a moment while one writer takes it
// exclusively every millisecond, like CatalogManagerBgTasks and DDLs against RPC traffic. Time: the
// run's duration. Counters: shared acquisitions per second, the writer's wait to get the lock, and
// the cores the process uses.
template <class Mutex>
void BM_Throughput(benchmark::State& state) {
  const auto num_readers = state.range(0);
  const auto kDuration = MonoDelta::FromSeconds(5);
  for (auto _ : state) {
    Mutex mutex;
    std::atomic<uint64_t> shared_ops{0};
    std::atomic<bool> writer_inside{false};
    std::atomic<uint64_t> overlaps{0};
    std::vector<double> writer_wait_us;

    Stopwatch sw(Stopwatch::ALL_THREADS);
    sw.start();
    ThreadHolder threads;
    auto& stop = threads.stop_flag();
    for (int64_t i = 0; i < num_readers; ++i) {
      threads.AddThread([&] {
        uint64_t ops = 0;
        while (!stop.load(std::memory_order_relaxed)) {
          SharedLock<Mutex> lock(mutex);
          // Checked on entry and on exit, since the writer holds the lock 10x longer than a reader.
          if (writer_inside.load(std::memory_order_relaxed)) {
            ++overlaps;
          }
          benchmark::DoNotOptimize(Spin(200));
          if (writer_inside.load(std::memory_order_relaxed)) {
            ++overlaps;
          }
          ++ops;
        }
        shared_ops += ops;
      });
    }
    threads.AddThread([&] {
      while (!stop.load(std::memory_order_relaxed)) {
        auto t = MonoTime::Now();
        {
          std::lock_guard lock(mutex);
          writer_inside.store(true, std::memory_order_relaxed);
          writer_wait_us.push_back(MicrosSince(t, MonoTime::Now()));
          benchmark::DoNotOptimize(Spin(2000));
          writer_inside.store(false, std::memory_order_relaxed);
        }
        SleepFor(MonoDelta::FromMilliseconds(1));
      }
    });
    SleepFor(kDuration);
    threads.Stop();
    sw.stop();
    const auto elapsed = sw.elapsed();

    if (overlaps.load() != 0) {
      state.SkipWithError("Readers saw the writer inside the lock");
      break;
    }
    if (writer_wait_us.empty()) {
      state.SkipWithError("The writer never got the lock");
      break;
    }
    std::sort(writer_wait_us.begin(), writer_wait_us.end());
    auto pct = [&](double p) { return writer_wait_us[(writer_wait_us.size() - 1) * p]; };
    state.SetIterationTime(elapsed.wall_seconds());
    state.counters["shared_ops_per_s"] = shared_ops.load() / elapsed.wall_seconds();
    state.counters["writer_wait_p50_us"] = pct(0.5);
    state.counters["writer_wait_p99_us"] = pct(0.99);
    state.counters["writer_wait_max_us"] = pct(1.0);
    state.counters["cores"] = CpuSeconds(elapsed) / elapsed.wall_seconds();
  }
}

// Releasing an exclusive lock to N threads waiting for it shared. Time: from unlock() until the
// last waiter has the lock. Counters: how long the unlock() call itself takes, when the first and
// the median waiter get the lock, and the process CPU used during the handoff.
template <class Mutex>
void BM_ReleaseToWaiters(benchmark::State& state) {
  const auto num_waiters = static_cast<size_t>(state.range(0));
  for (auto _ : state) {
    Mutex mutex;
    mutex.lock();
    std::vector<MonoTime> acquired(num_waiters);
    ThreadHolder threads;
    StartSharedWaiters(threads, mutex, acquired);

    Stopwatch sw(Stopwatch::ALL_THREADS);
    sw.start();
    auto t0 = MonoTime::Now();
    mutex.unlock();
    auto unlock_us = MicrosSince(t0, MonoTime::Now());
    threads.JoinAll();
    sw.stop();

    std::sort(acquired.begin(), acquired.end());
    if (acquired.front() < t0) {
      state.SkipWithError("A reader got the lock before the writer let go");
      break;
    }
    state.SetIterationTime((acquired.back() - t0).ToSeconds());
    state.counters["unlock_us"] = unlock_us;
    state.counters["first_in_us"] = MicrosSince(t0, acquired.front());
    state.counters["median_in_us"] = MicrosSince(t0, acquired[num_waiters / 2]);
    state.counters["cpu_ms"] = CpuSeconds(sw.elapsed()) * 1000;
  }
}

// The last reader handing the lock to a queued writer while N readers queue behind that writer
// (the repack finishing while the bg task and RPCs wait). Time: from unlock_shared() until every
// thread has had the lock. Counters: how long the unlock_shared() call itself takes, when the
// writer gets the lock, and the process CPU used until everyone is through.
template <class Mutex>
void BM_ReaderHandoffToWriter(benchmark::State& state) {
  const auto num_waiters = static_cast<size_t>(state.range(0));
  for (auto _ : state) {
    Mutex mutex;
    mutex.lock_shared();
    MonoTime writer_in;
    std::vector<MonoTime> reader_in(num_waiters);
    ThreadHolder threads;
    threads.AddThread([&] {
      std::lock_guard lock(mutex);
      writer_in = MonoTime::Now();
    });
    auto writer_queued = WaitUntilWriterQueued(mutex);
    if (!writer_queued.ok()) {
      mutex.unlock_shared();
      threads.JoinAll();
      state.SkipWithError(writer_queued.ToString());
      break;
    }
    StartSharedWaiters(threads, mutex, reader_in);

    Stopwatch sw(Stopwatch::ALL_THREADS);
    sw.start();
    auto t0 = MonoTime::Now();
    mutex.unlock_shared();
    auto unlock_us = MicrosSince(t0, MonoTime::Now());
    threads.JoinAll();
    auto all_done = MonoTime::Now();
    sw.stop();

    if (writer_in < t0) {
      state.SkipWithError("Writer got the lock before the last reader let go");
      break;
    }
    if (num_waiters > 0 && *std::min_element(reader_in.begin(), reader_in.end()) < writer_in) {
      state.SkipWithError("A reader got the lock before the queued writer");
      break;
    }
    state.SetIterationTime((all_done - t0).ToSeconds());
    state.counters["unlock_us"] = unlock_us;
    state.counters["writer_in_us"] = MicrosSince(t0, writer_in);
    state.counters["cpu_ms"] = CpuSeconds(sw.elapsed()) * 1000;
  }
}

// Each repetition runs the scenario once; the scenario reports its own time.
void OneShot(benchmark::Benchmark* b) {
  b->Iterations(1)->Repetitions(3)->UseManualTime()->Unit(benchmark::kMillisecond);
}

const int kThroughputReaders = std::max(4, static_cast<int>(std::thread::hardware_concurrency()));

#define YB_SHARED_MUTEX_BENCHMARKS(Mutex) \
  BENCHMARK_TEMPLATE(BM_Convoy, Mutex)->ArgName("waiters")->Arg(2000)->Apply(OneShot); \
  BENCHMARK_TEMPLATE(BM_Throughput, Mutex) \
      ->ArgName("readers")->Arg(kThroughputReaders)->Apply(OneShot); \
  BENCHMARK_TEMPLATE(BM_ReleaseToWaiters, Mutex) \
      ->ArgName("waiters")->Arg(1)->Arg(10)->Arg(100)->Arg(1000)->Arg(4000)->Apply(OneShot); \
  BENCHMARK_TEMPLATE(BM_ReaderHandoffToWriter, Mutex) \
      ->ArgName("waiters")->Arg(0)->Arg(100)->Arg(1000)->Arg(4000)->Apply(OneShot)

YB_SHARED_MUTEX_BENCHMARKS(rw_spinlock);
YB_SHARED_MUTEX_BENCHMARKS(WriterPreferringRWMutex);
YB_SHARED_MUTEX_BENCHMARKS(AbslMutex);

} // namespace
} // namespace yb
