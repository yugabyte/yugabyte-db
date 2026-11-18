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
#include <unistd.h>

#include <cerrno>
#include <utility>

#include "yb/util/coro/fiber_wait.h"

namespace yb {

namespace {

thread_local AsyncIoBackend* current_async_io = nullptr;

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
