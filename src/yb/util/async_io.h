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

// Completion-based file IO submitted to the calling thread's io_uring.
//
// Thread-per-core shard threads install their ring as the thread's AsyncIoBackend. Code that runs
// on a shard submits reads/writes/syncs there and is called back on the same thread when the
// kernel completes them; on any other thread CurrentAsyncIo() is null and callers use blocking
// syscalls.

#pragma once

#include <sys/uio.h>

#include <cstddef>
#include <cstdint>

namespace yb {

enum class AsyncIoOp {
  kRead,
  kWrite,
  kWritev,
  kFsync,
  kFdatasync,
};

class AsyncIoRequest {
 public:
  virtual ~AsyncIoRequest() = default;

  // Called on the submitting thread with the syscall-style result: bytes transferred, 0 for
  // syncs, or -errno.
  virtual void Complete(int64_t result) = 0;

  AsyncIoOp op = AsyncIoOp::kRead;
  int fd = -1;
  void* buffer = nullptr;
  const iovec* iov = nullptr;
  size_t length = 0;  // Bytes for kRead/kWrite, iovec count for kWritev.
  uint64_t offset = 0;
};

class AsyncIoBackend {
 public:
  virtual ~AsyncIoBackend() = default;

  // Must be called on the owning thread. `request` must stay alive until Complete() runs.
  virtual void Submit(AsyncIoRequest* request) = 0;
};

AsyncIoBackend* CurrentAsyncIo();

class ScopedAsyncIo {
 public:
  explicit ScopedAsyncIo(AsyncIoBackend* backend);
  ~ScopedAsyncIo();

  ScopedAsyncIo(const ScopedAsyncIo&) = delete;
  void operator=(const ScopedAsyncIo&) = delete;

 private:
  AsyncIoBackend* previous_;
};

// Performs `request` with a blocking syscall on the calling thread and returns the syscall-style
// result. Used when no AsyncIoBackend is available.
int64_t RunBlockingIo(const AsyncIoRequest& request);

// Runs one file IO syscall and returns its result (bytes transferred, 0 for syncs, or -errno). On
// a fiber whose thread has a completion-based backend (a thread-per-core shard on io_uring), the
// fiber parks until the IO completes and the shard keeps running other work; elsewhere the syscall
// blocks the calling thread.
int64_t RunFileIo(
    AsyncIoOp op, int fd, void* buffer, const iovec* iov, size_t length, uint64_t offset);

} // namespace yb
