// Licensed to the Apache Software Foundation (ASF) under one
// or more contributor license agreements.  See the NOTICE file
// distributed with this work for additional information
// regarding copyright ownership.  The ASF licenses this file
// to you under the Apache License, Version 2.0 (the
// "License"); you may not use this file except in compliance
// with the License.  You may obtain a copy of the License at
//
//   http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing,
// software distributed under the License is distributed on an
// "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY
// KIND, either express or implied.  See the License for the
// specific language governing permissions and limitations
// under the License.
//
// The following only applies to changes made to this file as part of YugabyteDB development.
//
// Portions Copyright (c) YugabyteDB, Inc.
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

#include "yb/rpc/acceptor.h"

#include <pthread.h>

#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include <gtest/gtest_prod.h>

#include "yb/gutil/ref_counted.h"

#include "yb/rpc/reactor.h"

#include "yb/util/logging.h"
#include "yb/util/metrics.h"
#include "yb/util/net/sockaddr.h"
#include "yb/util/cgroups.h"
#include "yb/util/status.h"
#include "yb/util/status_format.h"
#include "yb/util/status_log.h"
#include "yb/util/thread.h"

METRIC_DEFINE_counter(server, rpc_connections_accepted,
                      "RPC Connections Accepted",
                      yb::MetricUnit::kConnections,
                      "Number of incoming TCP connections made to the RPC server");

DEFINE_UNKNOWN_int32(rpc_acceptor_listen_backlog, 128,
             "Socket backlog parameter used when listening for RPC connections. "
             "This defines the maximum length to which the queue of pending "
             "TCP connections inbound to the RPC server may grow. If a connection "
             "request arrives when the queue is full, the client may receive "
             "an error. Higher values may help the server ride over bursts of "
             "new inbound connection requests.");
TAG_FLAG(rpc_acceptor_listen_backlog, advanced);

namespace yb::rpc {

Acceptor::Acceptor(
    const scoped_refptr<MetricEntity>& metric_entity, NewSocketHandler handler, Cgroup* cgroup)
    : handler_(std::move(handler)),
      rpc_connections_accepted_(METRIC_rpc_connections_accepted.Instantiate(metric_entity)),
      loop_(CreateEventLoop())
#ifdef __linux__
      , cgroup_(cgroup)
#endif
{
  (void)cgroup;
  // Create the async watcher up front: Listen() (which signals it) can be called before Start(),
  // matching the original ev::async value-member semantics.
  async_ = loop_->CreateAsyncWatcher([this](int events) { AsyncHandler(events); });
}

Acceptor::~Acceptor() {
  Shutdown();
}

Status Acceptor::Listen(const Endpoint& endpoint, Endpoint* bound_endpoint) {
  Socket socket;
  RETURN_NOT_OK(socket.Init(endpoint.address().is_v6() ? Socket::FLAG_IPV6 : 0));
  RETURN_NOT_OK(socket.SetReuseAddr(true));
  RETURN_NOT_OK(socket.Bind(endpoint));
  if (bound_endpoint) {
    RETURN_NOT_OK(socket.GetSocketAddress(bound_endpoint));
  }
  RETURN_NOT_OK(socket.SetNonBlocking(true));
  RETURN_NOT_OK(socket.Listen(FLAGS_rpc_acceptor_listen_backlog));

  bool was_empty;
  {
    std::lock_guard lock(mutex_);
    if (closing_) {
      return STATUS_FORMAT(ServiceUnavailable, "Acceptor closing");
    }
    was_empty = sockets_to_add_.empty();
    sockets_to_add_.push_back(std::move(socket));
  }

  if (was_empty) {
    async_->Send();
  }

  return Status::OK();
}

Status Acceptor::Start() {
  async_->Start();
  async_->Send();
  return yb::Thread::Create("acceptor", "acceptor", &Acceptor::RunThread, this, &thread_);
}

void Acceptor::Shutdown() {
  {
    std::lock_guard lock(mutex_);
    if (closing_) {
      CHECK(sockets_to_add_.empty());
      VLOG(2) << "Acceptor already shut down";
      return;
    }
    closing_ = true;
  }

  if (thread_) {
    async_->Send();

    CHECK_OK(ThreadJoiner(thread_.get()).Join());
    thread_.reset();
  } else {
    // This is reached if Start() was never called.
    std::lock_guard lock(mutex_);
    sockets_to_add_.clear();
  }
}

void Acceptor::IoHandler(int fd, int events) {
  auto it = sockets_.find(fd);
  if (it == sockets_.end()) {
    LOG(DFATAL) << "IoHandler for unknown socket fd: " << fd;
    return;
  }
  Socket& socket = it->second.socket;
  if (events & kEventError) {
    LOG(INFO) << "Acceptor socket failure: " << socket.GetFd()
              << ", endpoint: " << it->second.endpoint;
    sockets_.erase(it);
    return;
  }

  if (events & kEventRead) {
    for (;;) {
      Socket new_sock;
      Endpoint remote;
      VLOG(2) << "calling accept() on socket " << socket.GetFd();
      Status s = socket.Accept(&new_sock, &remote, Socket::FLAG_NONBLOCKING);
      if (!s.ok()) {
        if (!s.IsTryAgain()) {
          LOG(WARNING) << "Acceptor: accept failed: " << s;
        }
        return;
      }
      s = new_sock.SetNoDelay(true);
      if (!s.ok()) {
        LOG(WARNING) << "Acceptor with remote = " << remote
                     << " failed to set TCP_NODELAY on a newly accepted socket: "
                     << s.ToString();
        continue;
      }
      rpc_connections_accepted_->Increment();
      handler_(&new_sock, remote);
    }
  }
}

void Acceptor::AsyncHandler(int events) {
  bool closing;
  {
    std::lock_guard lock(mutex_);
    closing = closing_;
    sockets_to_add_.swap(processing_sockets_to_add_);
  }

  if (closing) {
    processing_sockets_to_add_.clear();
    sockets_.clear();
    loop_->Break();
    return;
  }

  while (!processing_sockets_to_add_.empty()) {
    auto& socket = processing_sockets_to_add_.back();
    Endpoint endpoint;
    auto status = socket.GetSocketAddress(&endpoint);
    if (!status.ok()) {
      LOG(WARNING) << "Failed to get address for socket: " << socket.GetFd() << ": "
                   << status.ToString();
    }
    int fd = socket.GetFd();
    VLOG(1) << "Adding socket fd " << fd << " at " << endpoint;
    AcceptingSocket ac{
        .io = loop_->CreateIoWatcher([this, fd](int io_events) { IoHandler(fd, io_events); }),
        .socket = Socket(std::move(socket)),
        .endpoint = endpoint};
    processing_sockets_to_add_.pop_back();
    ac.io->Start(fd, kEventRead);
    sockets_.emplace(fd, std::move(ac));
  }
}

void Acceptor::RunThread() {
#ifdef __linux__
  if (cgroup_) {
    WARN_NOT_OK(cgroup_->MoveCurrentThreadToGroup(),
                "Failed to move acceptor thread to cgroup");
  }
#endif
  loop_->Run();
  VLOG(1) << "Acceptor shutting down.";
}

} // namespace yb::rpc
