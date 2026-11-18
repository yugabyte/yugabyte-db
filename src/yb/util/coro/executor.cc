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

#include "yb/util/coro/executor.h"

#include <atomic>

#include "yb/util/thread_pool.h"
#include "yb/util/trace.h"

namespace yb::coro {

namespace {

thread_local Executor* current_executor = nullptr;

std::atomic<std::shared_ptr<void> (*)()> wait_state_get{nullptr};
std::atomic<void (*)(std::shared_ptr<void>)> wait_state_set{nullptr};

} // namespace

TaskContext::TaskContext() = default;
TaskContext::TaskContext(TaskContext&&) noexcept = default;
TaskContext& TaskContext::operator=(TaskContext&&) noexcept = default;
TaskContext::~TaskContext() = default;

TaskContext TaskContext::CaptureCurrent() {
  TaskContext result;
  result.trace = Trace::CurrentTrace();
  if (auto get = wait_state_get.load(std::memory_order_acquire)) {
    result.wait_state = get();
  }
  return result;
}

void RegisterWaitStateHooks(WaitStateHooks hooks) {
  wait_state_set.store(hooks.set, std::memory_order_release);
  wait_state_get.store(hooks.get, std::memory_order_release);
}

void Resume(std::coroutine_handle<> handle, const TaskContext* context) {
  if (!context) {
    handle.resume();
    return;
  }
  ScopedAdoptTrace adopt_trace(context->trace.get());
  auto get = wait_state_get.load(std::memory_order_acquire);
  auto set = wait_state_set.load(std::memory_order_acquire);
  if (!get || !set) {
    handle.resume();
    return;
  }
  auto previous_wait_state = get();
  set(context->wait_state);
  handle.resume();
  set(std::move(previous_wait_state));
}

Executor* CurrentExecutor() {
  return current_executor;
}

ScopedCurrentExecutor::ScopedCurrentExecutor(Executor* executor)
    : previous_(std::exchange(current_executor, executor)) {}

ScopedCurrentExecutor::~ScopedCurrentExecutor() {
  current_executor = previous_;
}

void InlineExecutor::Schedule(std::coroutine_handle<> handle, const TaskContext* context) {
  Resume(handle, context);
}

InlineExecutor& InlineExecutor::Instance() {
  static InlineExecutor instance;
  return instance;
}

void ThreadPoolExecutor::Schedule(std::coroutine_handle<> handle, const TaskContext* context) {
  auto run = [this, handle, context] {
    ScopedCurrentExecutor scoped_executor(this);
    Resume(handle, context);
  };
  if (!pool_->EnqueueFunctor(run)) {
    run();
  }
}

bool ThreadPoolExecutor::IsCurrentThread() const {
  return pool_->OwnsThisThread();
}

} // namespace yb::coro
