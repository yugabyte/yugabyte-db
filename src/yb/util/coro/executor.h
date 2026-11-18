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

// Resumes `handle` with `context` adopted as the calling thread's request context, then restores
// the thread's previous context.
void Resume(std::coroutine_handle<> handle, const TaskContext* context);

class Executor {
 public:
  virtual ~Executor() = default;

  // Arranges for Resume(handle, context) to run on this executor. Must never drop the handle: an
  // executor that is shutting down resumes it inline instead.
  virtual void Schedule(std::coroutine_handle<> handle, const TaskContext* context) = 0;

  // True if the calling thread belongs to this executor.
  virtual bool IsCurrentThread() const = 0;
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
  bool IsCurrentThread() const override { return true; }

  static InlineExecutor& Instance();
};

class ThreadPoolExecutor : public Executor {
 public:
  explicit ThreadPoolExecutor(YBThreadPool* pool) : pool_(pool) {}

  void Schedule(std::coroutine_handle<> handle, const TaskContext* context) override;
  bool IsCurrentThread() const override;

 private:
  YBThreadPool* const pool_;
};

} // namespace coro
} // namespace yb
