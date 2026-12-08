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

// Thread-per-core mode (--tserver_thread_per_core).
//
// The messenger's reactor threads become per-core "shards": besides network IO, each one runs the
// RPC handlers for calls that arrive on its connections and the Raft/WAL pipeline of the tablets
// whose home shard it is, all as coroutines that suspend instead of blocking. Disk IO goes through
// the shard's io_uring.

#pragma once

#include <string>
#include <vector>

#include "yb/rpc/rpc_fwd.h"

#include "yb/util/flags.h"
#include "yb/util/slice.h"

DECLARE_bool(tserver_thread_per_core);

namespace yb::coro {
class Executor;
} // namespace yb::coro

namespace yb::rpc {

inline bool ThreadPerCoreEnabled() {
  return FLAGS_tserver_thread_per_core;
}

// The stable home shard for `key` (e.g. a tablet id) among the messenger's reactors.
Reactor* HomeShard(const Messenger& messenger, Slice key);

// The methods of service `service_name` (e.g. "yb.tserver.TabletServerService") whose inbound calls
// run on a fiber on the shard that received them, per --tserver_thread_per_core_methods. Empty
// unless --tserver_thread_per_core is set.
std::vector<std::string> ThreadPerCoreMethods(const std::string& service_name);

// The methods of service `service_name` whose shard fibers run ahead of the other work queued on
// the shard, per --tserver_thread_per_core_urgent_methods. Empty unless --tserver_thread_per_core
// is set.
std::vector<std::string> ThreadPerCoreUrgentMethods(const std::string& service_name);

// The methods of service `service_name` that --tserver_thread_per_core_route_by_tablet routes to
// the tablet's shard, per --tserver_thread_per_core_routed_methods.
std::vector<std::string> ThreadPerCoreRoutedMethods(const std::string& service_name);

// Whether the shard-fiber callback of an outbound call of `method` runs ahead of the other work
// queued on the shard (--tserver_thread_per_core_urgent_methods).
bool IsUrgentMethod(const RemoteMethod& method);

// The shard running the calling thread, or nullptr when the caller is not on a reactor thread of
// a thread-per-core messenger.
Reactor* CurrentShard();

// Whether outbound calls run their callbacks on a fiber of the shard that receives the response
// rather than on a callback pool (--tserver_thread_per_core_callbacks_on_shard).
bool OutboundCallbacksOnShard();

// Whether reactor (shard) threads pin themselves to a CPU each
// (--tserver_thread_per_core_pin_shards).
bool PinShardsToCpus();

// Whether an outbound call issued on a shard prefers a connection that shard owns
// (--tserver_thread_per_core_outbound_on_own_shard).
bool OutboundCallsOnOwnShard();

// Whether a thread-per-core method called locally from off the shards runs on a shard
// (--tserver_thread_per_core_local_calls_on_shard).
bool LocalCallsOnShard();

// The less loaded of two reactors of `messenger` picked at random.
Reactor* PickLessLoadedShard(const Messenger& messenger);

// The executor of PickLessLoadedShard(messenger), for code that only sees reactors as forward
// declarations.
coro::Executor* PickLessLoadedShardExecutor(const Messenger& messenger);

// The shard to start the fiber of an inbound call that `receiving` read on: `receiving`, or a less
// loaded shard when `receiving` has fallen behind (--tserver_thread_per_core_balance_margin).
Reactor* PickShardForCall(Reactor* receiving);

// Whether a WAL append submitted on a shard is written by that shard instead of an append pool
// thread (--tserver_thread_per_core_wal_on_shard).
bool WalOnShard();

// Whether a tablet peer's strand is drained on shard fibers
// (--tserver_thread_per_core_tablet_strand_on_shard).
bool TabletStrandOnShard();

// Whether non-shard tserver threads and the PG backends run under SCHED_BATCH
// (--tserver_thread_per_core_sched_batch_helpers).
bool SchedBatchHelpers();

// The executor of the shard running the calling thread, or nullptr.
coro::Executor* CurrentShardExecutor();

// The executor of the calling shard when a timer armed there should run as a fiber on it
// (--tserver_thread_per_core_timers_on_shard), or nullptr to use the messenger's scheduler.
coro::Executor* TimerShardExecutor();

// Whether the leader's apply stops at an op its WAL has not written yet instead of waiting
// (--tserver_thread_per_core_leader_apply_no_wait).
bool LeaderApplyNoWait();

// Whether the calls of thread-per-core methods run on the shard that owns their tablet
// (--tserver_thread_per_core_route_by_tablet).
bool RouteByTablet();

// The shard that owns `tablet_id` among the messenger's reactors. A tablet goes to the shard that
// owns the fewest tablets the first time it is looked up, and keeps it.
Reactor* TabletShard(const Messenger& messenger, Slice tablet_id);
coro::Executor* TabletShardExecutor(const Messenger& messenger, Slice tablet_id);

// Field 1 of a serialized protobuf message if it is length-delimited, else an empty Slice. Field 1
// is the tablet id in every single-tablet tserver and consensus request.
Slice TabletIdOfSerializedRequest(Slice request);

// The tablet id of a local call's request. The tserver, which knows the request types, sets the
// function; without one, local calls are not routed by tablet.
using LocalCallTabletIdFunction = Slice (*)(const LightweightMessage& request);
void SetLocalCallTabletIdFunction(LocalCallTabletIdFunction function);
Slice LocalCallTabletId(const LightweightMessage& request);

class ScopedCurrentShard {
 public:
  explicit ScopedCurrentShard(Reactor* shard);
  ~ScopedCurrentShard();

  ScopedCurrentShard(const ScopedCurrentShard&) = delete;
  void operator=(const ScopedCurrentShard&) = delete;

 private:
  Reactor* previous_;
};

} // namespace yb::rpc
