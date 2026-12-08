//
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
//

#pragma once

#include <concepts>
#include <memory>
#include <string>

#include "yb/gutil/port.h"

#include "yb/util/debug/leakcheck_disabler.h"
#include "yb/util/dist_trace.h"
#include "yb/util/enums.h"
#include "yb/util/metrics.h"
#include "yb/util/lockfree.h"
#include "yb/util/scope_exit.h"
#include "yb/util/status.h"
#include "yb/util/tostring.h"
#include "yb/util/type_traits.h"
#include "yb/util/unique_lock.h"

namespace yb {

class Cgroup;
class Status;
class Thread;

class ThreadSubPoolBase;

class ThreadPoolTask {
 public:
  // Invoked in thread pool
  virtual void Run() = 0;

  // When the thread pool done with a task, i.e. it completed or failed, it invokes Done.
  virtual void Done(const Status& status) = 0;

  const std::optional<std::weak_ptr<void>>& run_token() const {
    return run_token_;
  }

  void set_run_token(std::weak_ptr<void> run_token) {
    run_token_ = std::move(run_token);
  }

  // Trace context captured at Enqueue (on the submitting thread, where it is still live) and
  // re-activated around Run() on the worker thread.
  const std::optional<dist_trace::trace::SpanContext>& trace_parent() const {
    return trace_parent_;
  }

  virtual void set_trace_parent(std::optional<dist_trace::trace::SpanContext> trace_parent) {
    trace_parent_ = std::move(trace_parent);
  }

  void set_submit_time(MonoTime value) {
    submit_time_ = value;
  }

  MonoTime submit_time() {
    return submit_time_;
  }

  // Per-task cgroup for per-DB cgroup switching in per_db pool mode.
  void set_cgroup(Cgroup* cgroup) { task_cgroup_ = cgroup; }
  Cgroup* cgroup() const { return task_cgroup_; }

 protected:
  virtual ~ThreadPoolTask() {}

  friend inline void SetNext(ThreadPoolTask& task, ThreadPoolTask* next) {
    task.next_ = next;
  }

  DISABLE_ASAN friend inline ThreadPoolTask* GetNext(ThreadPoolTask& task) {
    return task.next_;
  }

  // If there is a sub-pool set on the task, the thread pool will also notify the sub-pool about
  // the task completion.
  ThreadPoolTask* next_ = nullptr;
  std::optional<std::weak_ptr<void>> run_token_;
  std::optional<dist_trace::trace::SpanContext> trace_parent_;
  MonoTime submit_time_;
  [[maybe_unused]] Cgroup* task_cgroup_ = nullptr;
};

template <typename T>
concept ThreadPoolTaskOrSubclass = requires (T* t) {
  std::is_base_of_v<ThreadPoolTask, T>;
};

template <class F, ThreadPoolTaskOrSubclass Base>
class FunctorThreadPoolTask : public Base {
 public:
  explicit FunctorThreadPoolTask(const F& f) : f_(f) {}
  explicit FunctorThreadPoolTask(F&& f) : f_(std::move(f)) {}

  virtual ~FunctorThreadPoolTask() = default;

 private:
  void Run() override {
    f_();
  }

  void Done(const Status& status) override {
    delete this;
  }

  F f_;
};

template <class F, ThreadPoolTaskOrSubclass TaskBase>
FunctorThreadPoolTask<F, TaskBase>* MakeFunctorThreadPoolTask(const F& f) {
  return new FunctorThreadPoolTask<F, TaskBase>(f);
}

template <class F, ThreadPoolTaskOrSubclass TaskBase>
FunctorThreadPoolTask<F, TaskBase>* MakeFunctorThreadPoolTask(F&& f) {
  return new FunctorThreadPoolTask<F, TaskBase>(std::move(f));
}

// Calls f(Status::OK()) in the pool. If the pool rejects or drops the task, calls f with the pool's
// failure status on the thread that reports it, so f always runs exactly once.
template <class F>
class FallbackToThisThreadTask : public ThreadPoolTask {
 public:
  explicit FallbackToThisThreadTask(F f) : f_(std::move(f)) {}

  void Run() override { f_(Status::OK()); }

  void Done(const Status& status) override {
    if (!status.ok()) {
      f_(status);
    }
    delete this;
  }

 private:
  F f_;
};

template <class F>
FallbackToThisThreadTask<std::decay_t<F>>* MakeFallbackToThisThreadTask(F&& f) {
  return new FallbackToThisThreadTask<std::decay_t<F>>(std::forward<F>(f));
}

MonoDelta DefaultIdleTimeout();

// Interesting thread pool metrics. Can be applied to the entire pool (see
// ThreadPoolBuilder) or to individual tokens.
struct ThreadPoolMetrics {
  // Measures the queue length seen by tasks when they enter the queue.
  scoped_refptr<EventStats> queue_length_stats;

  // Measures the amount of time that tasks spend waiting in a queue.
  scoped_refptr<EventStats> queue_time_us_stats;

  // Measures the amount of time that tasks spend running.
  scoped_refptr<EventStats> run_time_us_stats;
};

// Which parked worker Enqueue wakes for a task. kLifo wakes the most recently parked worker,
// keeping a small hot set of threads so that idle ones are reclaimed. kFifo wakes the one parked
// longest, rotating through all parked workers. kMixed wakes in FIFO order but holds back up to 16
// of the longest parked workers, waking them last, so that idle ones are reclaimed.
YB_DEFINE_ENUM(WorkerWakeOrder, (kLifo)(kFifo)(kMixed));

// Value of --thread_pool_worker_wake_order, the default for pools that do not set one.
WorkerWakeOrder DefaultWorkerWakeOrder();

struct ThreadPoolOptions {
  std::string name;

  size_t max_workers;
  size_t min_workers = 0;
  MonoDelta idle_timeout = DefaultIdleTimeout();
  WorkerWakeOrder wake_order = DefaultWorkerWakeOrder();

  Cgroup* cgroup = nullptr;

  ThreadPoolMetrics metrics = {};

  std::string ToString() const {
    return YB_STRUCT_TO_STRING(name, max_workers, min_workers, idle_timeout, wake_order);
  }

  static constexpr auto kUnlimitedWorkers = std::numeric_limits<decltype(max_workers)>::max();
  static constexpr auto kUnlimitedWorkersWithoutQueue = kUnlimitedWorkers - 1;
};

// An object that can enqueue/submit tasks, e.g. a thread pool, a sub-pool, or a strand.
template<ThreadPoolTaskOrSubclass TaskType>
class TaskRecipient {
 public:
  TaskRecipient() {}
  virtual ~TaskRecipient() {}

  // Returns true if the task has been successfully enqueued. In case of failure to enqueue, the
  // Done method of the task should also be called with an error status.
  virtual bool Enqueue(TaskType* task) = 0;

  Status EnqueueWithStatus(TaskType* task) {
    if (!Enqueue(task)) {
      static const auto kFailedToEnqueueStatus =
          STATUS(Aborted, "Failed to enqueue thread pool task");
      return kFailedToEnqueueStatus;
    }
    return Status::OK();
  }

  template <NonReferenceType F>
  bool EnqueueFunctor(const F& f) {
    return Enqueue(MakeFunctorThreadPoolTask<F, TaskType>(f));
  }

  template <NonReferenceType F>
  bool EnqueueFunctor(F&& f) {
    return Enqueue(MakeFunctorThreadPoolTask<F, TaskType>(std::move(f)));
  }

  // Matches the interface of yb::ThreadPool::Submit.
  template <NonReferenceType F>
  Status Submit(const F& f) {
    return EnqueueWithStatus(MakeFunctorThreadPoolTask<F, TaskType>(f));
  }
};

class YBThreadPool : public TaskRecipient<ThreadPoolTask> {
 public:
  explicit YBThreadPool(ThreadPoolOptions options);

  template <class... Args>
  explicit YBThreadPool(Args&&... args)
      : YBThreadPool(ThreadPoolOptions{std::forward<Args>(args)...}) {
  }

  virtual ~YBThreadPool();

  YBThreadPool(YBThreadPool&& rhs) noexcept;
  YBThreadPool& operator=(YBThreadPool&& rhs) noexcept;

  const ThreadPoolOptions& options() const;

  bool Enqueue(ThreadPoolTask* task) override;

  void Shutdown();

  // Returns true once Shutdown() has been initiated. From that point on, Enqueue() is
  // guaranteed to return false. Note that Enqueue() can also return false for a non-closing
  // reason if max_workers == kUnlimitedWorkersWithoutQueue and worker-thread creation fails;
  // in any other configuration "Enqueue returned false" and "IsClosing()" are equivalent.
  bool IsClosing() const;

  bool Owns(Thread* thread);
  bool OwnsThisThread();
  bool BusyWait(MonoTime deadline);

  size_t NumWorkers() const;

  // Returns the cumulative number of worker threads ever created by this pool. Unlike NumWorkers(),
  // this counter only grows, so it reflects how many new threads were spawned rather than how many
  // are currently alive. Useful for verifying that the pool reuses threads instead of spawning a
  // fresh one per task.
  size_t TEST_NumWorkersCreated() const;

  bool Idle() const;

#ifdef __linux__
  void SetCgroup(Cgroup* cgroup);
#endif

  // Used to disable detailed logging in pggate thread pools.
  static void DisableDetailedLogging();

 private:
  class Impl;

  std::unique_ptr<Impl> impl_;
};

// Base class for our two equivalents of ThreadPoolToken of yb::ThreadPool (Strand for serial token
// and ThreadSubPool for concurrent token). Has common logic for maintaining the closing state and
// waiting for shutdown.
class ThreadSubPoolBase {
 public:
  explicit ThreadSubPoolBase(YBThreadPool* thread_pool) : thread_pool_(*thread_pool) {}
  virtual ~ThreadSubPoolBase() {}

  // Shut down the strand and wait for running tasks to finish. Concurrent calls to this function
  // are OK, and each of them will wait for all tasks.
  void Shutdown();

  // Returns true if either this sub-pool / strand or the underlying YBThreadPool is shutting
  // down. From that point on, Enqueue() is guaranteed to return false. This is the
  // sub-pool-level analogue of YBThreadPool::IsClosing().
  bool IsClosing() const {
    return Closing() || thread_pool_.IsClosing();
  }

 protected:
  static constexpr size_t kStopMark = 1ULL << 48;
  static constexpr size_t kStoppedMark = 1ULL << 63;

  bool Closing() const {
    return active_enqueues_.load(std::memory_order_relaxed) >= kStopMark;
  }

  virtual void AbortTasks();

  template <class Functor>
  bool EnqueueHelper(const Functor& functor) {
    if (Closing()) {
      return functor(false);
    }
    auto se = ScopeExit([this] {
      --active_enqueues_;
    });
    if (++active_enqueues_ >= kStopMark) {
      return functor(false);
    }
    return functor(true);
  }

  YBThreadPool& thread_pool_;

  // Number of active tasks. This field is managed differently in the two subclasses.
  std::shared_ptr<void> run_token_ = std::make_shared<int>();

  std::atomic<size_t> active_enqueues_{0};
};

class ThreadSubPool : public ThreadSubPoolBase, public TaskRecipient<ThreadPoolTask> {
 public:
  explicit ThreadSubPool(YBThreadPool* thread_pool);
  virtual ~ThreadSubPool();

  bool Enqueue(ThreadPoolTask* task) override;
};

using YBThreadPoolPtr = std::shared_ptr<YBThreadPool>;
// Set of thread pools where each thread pool is associated with a tag (uint64_t). This is useful
// for managing sets of thread pools where each is associated with a different cgroup.
// Pools are cleaned up when they have no threads in them and no one else holding references to
// them, the next time that we need to allocate a new pool.
class YBTaggedThreadPools {
 public:
  using Tag = uint64_t;
  using OptionsGenerator = std::function<ThreadPoolOptions(Tag)>;

  explicit YBTaggedThreadPools(OptionsGenerator options_generator);

  ~YBTaggedThreadPools();

  void Shutdown() EXCLUDES(mutex_);

  Result<YBThreadPoolPtr> Pool(Tag tag) EXCLUDES(mutex_);

  size_t ActivePools() EXCLUDES(mutex_);

 private:
  YBThreadPoolPtr LookupPool(Tag tag) REQUIRES_SHARED(mutex_);

  std::vector<YBThreadPoolPtr> CleanupIdlePools() REQUIRES(mutex_);

  using PoolMap = std::unordered_map<uint64_t, YBThreadPoolPtr>;

  const OptionsGenerator options_generator_;

  std::shared_mutex mutex_;
  bool shutting_down_ GUARDED_BY(mutex_) = false;
  PoolMap pools_ GUARDED_BY(mutex_);
};

} // namespace yb
