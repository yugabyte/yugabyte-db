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

#include <functional>

#include "yb/util/lockfree.h"
#include "yb/util/status.h"
#include "yb/util/thread_pool.h"

namespace yb {

namespace coro {
class Executor;
} // namespace coro

class StrandTask : public MPSCQueueEntry<StrandTask> {
 public:
  // Invoked in thread pool
  virtual void Run() = 0;

  // When the thread pool done with a task, i.e. it completed or failed, it invokes Done.
  virtual void Done(const Status& status) = 0;

  const std::optional<dist_trace::trace::SpanContext>& trace_parent() const {
    return trace_parent_;
  }

  void set_trace_parent(std::optional<dist_trace::trace::SpanContext> trace_parent) {
    trace_parent_ = std::move(trace_parent);
  }

  virtual ~StrandTask() = default;

 private:
  friend void SetNext(StrandTask& entry, StrandTask* next) {
    entry.next_ = next;
  }

  friend StrandTask* GetNext(const StrandTask& entry) {
    return entry.next_;
  }

  StrandTask* next_ = nullptr;
  std::optional<dist_trace::trace::SpanContext> trace_parent_;
};

template <class F>
FunctorThreadPoolTask<F, StrandTask>* MakeFunctorStrandTask(const F& f) {
  return new FunctorThreadPoolTask<F, StrandTask>(f);
}

template <class F>
FunctorThreadPoolTask<F, StrandTask>* MakeFunctorStrandTask(F&& f) {
  return new FunctorThreadPoolTask<F, StrandTask>(std::move(f));
}

template <class F, class ErrorFunc>
class StrandTaskWithErrorFunc : public StrandTask {
 public:
  explicit StrandTaskWithErrorFunc(
      const F& f,
      const ErrorFunc& error_handler) : f_(f), error_handler_(error_handler) {}
  explicit StrandTaskWithErrorFunc(
      F&& f, ErrorFunc&& error_handler)
      : f_(std::move(f)),
        error_handler_(std::move(error_handler)) {}

  virtual ~StrandTaskWithErrorFunc() = default;

 private:
  void Run() override {
    f_();
  }

  void Done(const Status& status) override {
    if (!status.ok()) {
      error_handler_(status);
    }
    delete this;
  }

  F f_;
  ErrorFunc error_handler_;
};

// Strand prevent concurrent execution of enqueued tasks.
// If task is submitted into strand and it already has enqueued tasks, new task will be executed
// after all previously enqueued tasks.
//
// Submitted task should inherit StrandTask or wrapped by class that provides such inheritance.
class Strand : public ThreadSubPoolBase,
               public TaskRecipient<StrandTask> {
 public:
  explicit Strand(YBThreadPool* thread_pool);
  virtual ~Strand();

  bool Enqueue(StrandTask* task) override;

  // Set per-task cgroup for per-DB mode. The strand's underlying ThreadPoolTask will switch
  // to this cgroup before processing queued StrandTasks.
  void SetTaskCgroup(Cgroup* cgroup);

  // When the strand becomes busy from a thread-per-core shard, drain it on a fiber of that shard
  // instead of waking a thread pool worker; when it becomes busy from another thread, on the shard
  // `pick_shard` returns (if set), which is usually running already, so the drain needs no thread
  // wake-up. An urgent drain runs ahead of the other work queued on the shard
  // (coro::Executor::PostUrgent).
  void set_run_on_shard_fiber(
      bool value, bool urgent = false, std::function<coro::Executor*()> pick_shard = {}) {
    run_on_shard_fiber_ = value;
    shard_fiber_urgent_ = urgent;
    pick_shard_ = std::move(pick_shard);
  }

  void TEST_BusyWait();

 private:
  void AbortTasks() override;
  void RunOnShardFiber(coro::Executor* executor);

  class Task;
  friend class Task;

  std::unique_ptr<Task> task_;
  bool run_on_shard_fiber_ = false;
  bool shard_fiber_urgent_ = false;
  std::function<coro::Executor*()> pick_shard_;
};

} // namespace yb
