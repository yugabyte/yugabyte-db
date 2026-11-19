//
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
//

#pragma once

#include "yb/rpc/rpc_fwd.h"

#include "yb/util/metrics_fwd.h"
#include "yb/util/net/net_fwd.h"

namespace yb {

class MemTracker;

namespace rpc {

class ProxyContext {
 public:
  virtual scoped_refptr<MetricEntity> metric_entity() const = 0;

  // Queue a call for transmission. This will pick the appropriate reactor, and enqueue a task on
  // that reactor to assign and send the call.
  virtual void QueueOutboundCall(OutboundCallPtr call) = 0;

  virtual void HandleLocal(LocalYBInboundCallPtr call, Queue queue) = 0;

  virtual const Protocol& DefaultProtocol() = 0;
  virtual const Protocol& UncompressedProtocol() = 0;

  virtual ThreadPool& CallbackThreadPool(ServicePriority priority = ServicePriority::kNormal) = 0;

  virtual IoService& io_service() = 0;

  virtual DnsResolver& resolver() = 0;

  virtual const std::shared_ptr<RpcMetrics>& rpc_metrics() = 0;

  virtual const std::shared_ptr<MemTracker>& parent_mem_tracker() = 0;

  // Number of connections to create per destination address.
  virtual int num_connections_to_server() const = 0;

  // The index of a connection to `remote` that the calling thread's reactor owns, for a caller
  // running on a reactor, so the call needs no hand-off to another reactor; or -1 to pick any.
  virtual int OwnConnectionIndex(const Endpoint& remote, int num_connections) {
    return -1;
  }

  // The thread-per-core shard to run a local call on when the caller is not on a shard, or nullptr
  // to leave it to the service thread pool.
  virtual Reactor* PickShardForLocalCall() { return nullptr; }

  virtual MetadataSerializerFactory* metadata_serializer_factory() = 0;

  virtual CallStateListenerFactory* call_state_listener_factory() = 0;

  virtual ~ProxyContext() {}
};

} // namespace rpc
} // namespace yb
