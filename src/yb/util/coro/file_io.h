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

#include "yb/util/async_io.h"
#include "yb/util/coro/awaitables.h"

namespace yb::coro {

// co_await-able file IO. On a thread with an AsyncIoBackend (a shard) the request goes to its
// io_uring and the coroutine suspends until the completion; elsewhere it is a blocking syscall.
// The result is syscall-style: bytes transferred, 0 for syncs, or -errno.
class FileIo : public AsyncIoRequest {
 public:
  bool await_ready() {
    backend_ = CurrentAsyncIo();
    if (!backend_) {
      result_ = RunBlockingIo(*this);
      return true;
    }
    return false;
  }

  template <class Promise>
  void await_suspend(std::coroutine_handle<Promise> handle) {
    suspension_.Capture(handle);
    backend_->Submit(this);
  }

  int64_t await_resume() const noexcept { return result_; }

  void Complete(int64_t result) override {
    result_ = result;
    suspension_.Resume();
  }

  static FileIo Read(int fd, void* buffer, size_t length, uint64_t offset) {
    return Make(AsyncIoOp::kRead, fd, buffer, nullptr, length, offset);
  }

  static FileIo Write(int fd, const void* buffer, size_t length, uint64_t offset) {
    return Make(AsyncIoOp::kWrite, fd, const_cast<void*>(buffer), nullptr, length, offset);
  }

  static FileIo Writev(int fd, const iovec* iov, size_t iov_count, uint64_t offset) {
    return Make(AsyncIoOp::kWritev, fd, nullptr, iov, iov_count, offset);
  }

  static FileIo Sync(int fd, bool data_only) {
    return Make(data_only ? AsyncIoOp::kFdatasync : AsyncIoOp::kFsync, fd, nullptr, nullptr, 0, 0);
  }

 private:
  static FileIo Make(
      AsyncIoOp op, int fd, void* buffer, const iovec* iov, size_t length, uint64_t offset) {
    FileIo result;
    result.op = op;
    result.fd = fd;
    result.buffer = buffer;
    result.iov = iov;
    result.length = length;
    result.offset = offset;
    return result;
  }

  AsyncIoBackend* backend_ = nullptr;
  detail::Suspension suspension_;
  int64_t result_ = 0;
};

} // namespace yb::coro
