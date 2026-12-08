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

#include <condition_variable>
#include <exception>
#include <mutex>
#include <optional>
#include <type_traits>

#include "yb/util/coro/task.h"

namespace yb::coro {

namespace detail {

template <class T>
Task<void> CaptureOutcome(
    Task<T> task,
    std::conditional_t<std::is_void_v<T>, bool, std::optional<T>>* value,
    std::exception_ptr* exception) {
  try {
    if constexpr (std::is_void_v<T>) {
      co_await std::move(task);
      *value = true;
    } else {
      value->emplace(co_await std::move(task));
    }
  } catch (...) {
    *exception = std::current_exception();
  }
}

} // namespace detail

// Blocks the calling thread until `task` completes; for tests and for callers that are allowed to
// block. The task starts on `executor`, or inline on the calling thread if `executor` is null.
template <class T>
T SyncWait(Task<T> task, Executor* executor = nullptr) {
  std::mutex mutex;
  std::condition_variable cond;
  bool done = false;
  std::conditional_t<std::is_void_v<T>, bool, std::optional<T>> value{};
  std::exception_ptr exception;
  Spawn(executor, detail::CaptureOutcome<T>(std::move(task), &value, &exception), [&] {
    std::lock_guard lock(mutex);
    done = true;
    cond.notify_one();
  });
  {
    std::unique_lock lock(mutex);
    cond.wait(lock, [&done] { return done; });
  }
  if (exception) {
    std::rethrow_exception(exception);
  }
  if constexpr (!std::is_void_v<T>) {
    return std::move(*value);
  }
}

// Tracks tasks started with Spawn so an owner can wait for all of them during shutdown.
class AsyncScope {
 public:
  AsyncScope() = default;
  AsyncScope(const AsyncScope&) = delete;
  void operator=(const AsyncScope&) = delete;

  ~AsyncScope() {
    LOG_IF(DFATAL, outstanding_ != 0) << "AsyncScope destroyed with " << outstanding_ << " tasks";
  }

  template <class T, class Callback>
  void Spawn(Executor* executor, Task<T> task, Callback&& callback) {
    {
      std::lock_guard lock(mutex_);
      ++outstanding_;
    }
    if constexpr (std::is_void_v<T>) {
      coro::Spawn(
          executor, std::move(task), [this, cb = std::forward<Callback>(callback)]() mutable {
            cb();
            Release();
          });
    } else {
      coro::Spawn(
          executor, std::move(task), [this, cb = std::forward<Callback>(callback)](T&& v) mutable {
        cb(std::move(v));
        Release();
      });
    }
  }

  void Spawn(Executor* executor, Task<void> task) {
    Spawn(executor, std::move(task), [] {});
  }

  // Blocks until every spawned task has finished.
  void Join() {
    std::unique_lock lock(mutex_);
    cond_.wait(lock, [this] { return outstanding_ == 0; });
  }

  size_t outstanding() const {
    std::lock_guard lock(mutex_);
    return outstanding_;
  }

 private:
  void Release() {
    std::lock_guard lock(mutex_);
    if (--outstanding_ == 0) {
      cond_.notify_all();
    }
  }

  mutable std::mutex mutex_;
  std::condition_variable cond_;
  size_t outstanding_ = 0;
};

} // namespace yb::coro
