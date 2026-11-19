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

#include "yb/util/async_io.h"

#include <fcntl.h>
#include <sys/uio.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <utility>

#include "yb/util/coro/fiber_wait.h"
#include "yb/util/flags.h"

DEFINE_RUNTIME_bool(fiber_file_read_try_nowait, true,
    "On a thread-per-core shard, try a file read with RWF_NOWAIT first, so a read the page cache "
    "can serve returns at once instead of parking the fiber until the shard's next io_uring "
    "submission. Reads that would block still go through io_uring.");
TAG_FLAG(fiber_file_read_try_nowait, advanced);

namespace yb {

namespace {

thread_local AsyncIoBackend* current_async_io = nullptr;

// Cleared the first time the kernel or file system rejects RWF_NOWAIT for a read.
std::atomic<bool> nowait_reads_supported{true};

// The read's result if the page cache served it without blocking, or -EAGAIN.
int64_t TryReadNoWait(int fd, void* buffer, size_t length, uint64_t offset) {
#if defined(RWF_NOWAIT)
  if (FLAGS_fiber_file_read_try_nowait && nowait_reads_supported.load(std::memory_order_relaxed)) {
    iovec iov{.iov_base = buffer, .iov_len = length};
    ssize_t result;
    do {
      result = ::preadv2(fd, &iov, 1, static_cast<off_t>(offset), RWF_NOWAIT);
    } while (result < 0 && errno == EINTR);
    if (result >= 0) {
      return result;
    }
    if (errno == EOPNOTSUPP || errno == EINVAL || errno == ENOSYS) {
      nowait_reads_supported.store(false, std::memory_order_relaxed);
    }
  }
#endif
  return -EAGAIN;
}

int64_t ResultOrErrno(int64_t result) {
  return result < 0 ? -static_cast<int64_t>(errno) : result;
}

} // namespace

AsyncIoBackend* CurrentAsyncIo() {
  return current_async_io;
}

ScopedAsyncIo::ScopedAsyncIo(AsyncIoBackend* backend)
    : previous_(std::exchange(current_async_io, backend)) {}

ScopedAsyncIo::~ScopedAsyncIo() {
  current_async_io = previous_;
}

namespace {

class SyncIoRequest : public AsyncIoRequest {
 public:
  void Complete(int64_t result) override {}
};

class FiberIoRequest : public AsyncIoRequest {
 public:
  void Complete(int64_t result) override {
    result_ = result;
    token_->Wake();
  }

  coro::FiberWaitTokenPtr token_;
  int64_t result_ = 0;
};

template <class Request>
void FillRequest(
    Request* request, AsyncIoOp op, int fd, void* buffer, const iovec* iov, size_t length,
    uint64_t offset) {
  request->op = op;
  request->fd = fd;
  request->buffer = buffer;
  request->iov = iov;
  request->length = length;
  request->offset = offset;
}

} // namespace

int64_t RunFileIo(
    AsyncIoOp op, int fd, void* buffer, const iovec* iov, size_t length, uint64_t offset) {
  auto* backend = CurrentAsyncIo();
  if (backend && coro::OnFiber()) {
    if (op == AsyncIoOp::kRead) {
      // A short read here (part of the range cached) is fine: callers loop for the rest.
      auto result = TryReadNoWait(fd, buffer, length, offset);
      if (result != -EAGAIN) {
        return result;
      }
    }
    FiberIoRequest request;
    FillRequest(&request, op, fd, buffer, iov, length, offset);
    request.token_ = coro::NewFiberWaitToken();
    backend->Submit(&request);
    coro::ParkFiber(request.token_);
    return request.result_;
  }
  SyncIoRequest request;
  FillRequest(&request, op, fd, buffer, iov, length, offset);
  return RunBlockingIo(request);
}

int64_t RunBlockingIo(const AsyncIoRequest& request) {
  int64_t result;
  do {
    switch (request.op) {
      case AsyncIoOp::kRead:
        result = ::pread(
            request.fd, request.buffer, request.length, static_cast<off_t>(request.offset));
        break;
      case AsyncIoOp::kWrite:
        result = ::pwrite(
            request.fd, request.buffer, request.length, static_cast<off_t>(request.offset));
        break;
      case AsyncIoOp::kWritev:
        result = ::pwritev(
            request.fd, request.iov, static_cast<int>(request.length),
            static_cast<off_t>(request.offset));
        break;
      case AsyncIoOp::kFsync:
        result = ::fsync(request.fd);
        break;
      case AsyncIoOp::kFdatasync:
#if defined(__APPLE__)
        result = ::fsync(request.fd);
#else
        result = ::fdatasync(request.fd);
#endif
        break;
    }
  } while (result < 0 && errno == EINTR);
  return ResultOrErrno(result);
}

} // namespace yb
