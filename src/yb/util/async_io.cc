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
