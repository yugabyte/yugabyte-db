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
// io_uring-backed implementation of the RPC EventLoop abstraction. Only compiled when the build
// found liburing (YB_HAS_IO_URING). See uring_event_loop.cc for the design notes.

#pragma once

#include <memory>

#include "yb/rpc/event_loop.h"

#include "yb/util/result.h"

namespace yb {
namespace rpc {

// Creates an EventLoop that drives readiness through io_uring (POLL_ADD), timers through
// io_uring_wait_cqe_timeout, and cross-thread wakeups through an eventfd polled via POLL_ADD.
// Fails when the kernel refuses a ring (e.g. kernel.io_uring_disabled).
Result<std::unique_ptr<EventLoop>> CreateUringEventLoop();

}  // namespace rpc
}  // namespace yb
