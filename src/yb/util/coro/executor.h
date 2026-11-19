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

#include <coroutine>
#include <memory>

#include "yb/gutil/ref_counted.h"

namespace yb {

class ThreadPoolTask;
class Trace;
class YBThreadPool;

namespace coro {

// Per-request state that YB keeps in thread-locals (the current Trace and ASH wait state). A
// coroutine chain carries one TaskContext and re-adopts it every time it is resumed, because a
// chain can suspend on one thread and resume on another.
struct TaskContext {
  TaskContext();
  TaskContext(TaskContext&&) noexcept;
  TaskContext& operator=(TaskContext&&) noexcept;
  ~TaskContext();

  static TaskContext CaptureCurrent();

  scoped_refptr<Trace> trace;
  // An ash::WaitStateInfoPtr. Type-erased because yb_util cannot depend on yb_ash.
  std::shared_ptr<void> wait_state;
};

struct WaitStateHooks {
  std::shared_ptr<void> (*get)() = nullptr;
  void (*set)(std::shared_ptr<void>) = nullptr;
};

void RegisterWaitStateHooks(WaitStateHooks hooks);

// The calling thread's wait state through the registered hooks; empty / no-op without hooks.
std::shared_ptr<void> GetThreadWaitState();
void SetThreadWaitState(std::shared_ptr<void> wait_state);

// Adopts `context` as the calling thread's request context for the scope's lifetime.
class ScopedAdoptTaskContext {
 public:
  explicit ScopedAdoptTaskContext(const TaskContext* context);
  ~ScopedAdoptTaskContext();

  ScopedAdoptTaskContext(const ScopedAdoptTaskContext&) = delete;
  void operator=(const ScopedAdoptTaskContext&) = delete;

 private:
  const TaskContext* context_;
  Trace* previous_trace_ = nullptr;
  std::shared_ptr<void> previous_wait_state_;
  bool swapped_wait_state_ = false;
};

// Resumes `handle` with `context` adopted as the calling thread's request context, then restores
// the thread's previous context.
void Resume(std::coroutine_handle<> handle, const TaskContext* context);

class Executor {
 public:
  virtual ~Executor() = default;

  // Arranges for Resume(handle, context) to run on this executor. Must never drop the handle: an
  // executor that is shutting down resumes it inline instead.
  virtual void Schedule(std::coroutine_handle<> handle, const TaskContext* context) = 0;

  // Runs `task` (Run(), then Done(OK)) on this executor. Must never drop the task.
  virtual void Post(ThreadPoolTask* task) = 0;

  // Like Post(), but `task` runs ahead of the work posted without urgency.
  virtual void PostUrgent(ThreadPoolTask* task) { Post(task); }

  // True if the calling thread belongs to this executor.
  virtual bool IsCurrentThread() const = 0;

  // True if all work posted to this executor runs on one thread, so it can host fibers, which
  // must always resume on the thread they started on. Such an executor calls RunDueFiberTimers()
  // from its loop and never runs posted work on another thread.
  virtual bool SupportsFibers() const { return false; }
};

// The executor whose thread is running the caller, or nullptr on threads that are not driven by an
// executor. Awaitables use it to resume a coroutine on the thread that suspended it.
Executor* CurrentExecutor();

class ScopedCurrentExecutor {
 public:
  explicit ScopedCurrentExecutor(Executor* executor);
  ~ScopedCurrentExecutor();

  ScopedCurrentExecutor(const ScopedCurrentExecutor&) = delete;
  void operator=(const ScopedCurrentExecutor&) = delete;

 private:
  Executor* previous_;
};

class InlineExecutor : public Executor {
 public:
  void Schedule(std::coroutine_handle<> handle, const TaskContext* context) override;
  void Post(ThreadPoolTask* task) override;
  bool IsCurrentThread() const override { return true; }

  static InlineExecutor& Instance();
};

class ThreadPoolExecutor : public Executor {
 public:
  explicit ThreadPoolExecutor(YBThreadPool* pool) : pool_(pool) {}

  void Schedule(std::coroutine_handle<> handle, const TaskContext* context) override;
  void Post(ThreadPoolTask* task) override;
  bool IsCurrentThread() const override;

 private:
  YBThreadPool* const pool_;
};

} // namespace coro
} // namespace yb
