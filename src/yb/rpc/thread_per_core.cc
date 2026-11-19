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

#include "yb/rpc/thread_per_core.h"

#include <random>
#include <thread>
#include <utility>

#include "yb/rpc/messenger.h"
#include "yb/rpc/reactor.h"
#include "yb/rpc/remote_method.h"

#include "yb/util/hash_util.h"
#include "yb/util/string_util.h"

DEFINE_NON_RUNTIME_bool(tserver_thread_per_core, false,
    "Run tserver RPC handlers and the Raft/WAL pipeline as coroutines on the reactor threads, one "
    "per core, instead of handing them to worker thread pools. Uses the io_uring event loop for "
    "network and disk IO.");
TAG_FLAG(tserver_thread_per_core, advanced);

DEFINE_NON_RUNTIME_string(tserver_thread_per_core_methods,
    "TabletServerService.Write,TabletServerService.Read,TabletServerService.WaitForAsyncWrite,"
    "TabletServerService.UpdateTransaction,ConsensusService.UpdateConsensus,"
    "ConsensusService.MultiRaftUpdateConsensus,ConsensusService.RequestConsensusVote",
    "With --tserver_thread_per_core, the Service.Method list whose inbound calls run on a fiber on "
    "the reactor shard that received them. Other methods keep using the service thread pools.");
TAG_FLAG(tserver_thread_per_core_methods, advanced);

DEFINE_RUNTIME_bool(tserver_thread_per_core_raft_observers_on_shard, false,
    "With --tserver_thread_per_core, drain each tablet's Raft majority-replicated strand (commit "
    "index advance and leader-side apply) on the shard that processed the peer response instead "
    "of the Raft notifications pool. Read when the tablet's Raft is created.");
TAG_FLAG(tserver_thread_per_core_raft_observers_on_shard, advanced);

DEFINE_RUNTIME_int32(tserver_thread_per_core_balance_margin, 2,
    "With --tserver_thread_per_core, start the fiber of an inbound call on another shard when the "
    "shard that read it has at least this many more run items queued or running than the less "
    "loaded of two other shards picked at random. A shard reads only its own connections, so "
    "without this the calls of a shard that falls behind (e.g. preempted by other processes) wait "
    "while other shards idle. 0 disables.");
TAG_FLAG(tserver_thread_per_core_balance_margin, advanced);

DEFINE_RUNTIME_bool(tserver_thread_per_core_callbacks_on_shard, true,
    "With --tserver_thread_per_core, run the callback of every outbound call whose response "
    "arrives on a shard (e.g. the client RPCs the tserver issues for PG sessions: Read, Write, "
    "UpdateTransaction) on a fiber of that shard, instead of waking a callback pool thread.");
TAG_FLAG(tserver_thread_per_core_callbacks_on_shard, advanced);

DEFINE_NON_RUNTIME_bool(tserver_thread_per_core_pin_shards, false,
    "With --tserver_thread_per_core, pin reactor (shard) thread i to the i-th CPU the process may "
    "use. Unpinned, the kernel often runs two shards on one CPU while another CPU idles, and every "
    "fiber of the waiting shard stalls with it.");
TAG_FLAG(tserver_thread_per_core_pin_shards, advanced);

DEFINE_RUNTIME_bool(tserver_thread_per_core_outbound_on_own_shard, true,
    "With --tserver_thread_per_core, send an outbound call issued on a shard over a connection that "
    "shard owns, when --num_connections_to_server gives it one to that server, instead of the next "
    "connection in turn, which another shard usually owns and must first pick the call up. The "
    "response then also comes back to the issuing shard.");
TAG_FLAG(tserver_thread_per_core_outbound_on_own_shard, advanced);

DEFINE_RUNTIME_bool(tserver_thread_per_core_local_calls_on_shard, false,
    "With --tserver_thread_per_core, run a thread-per-core method called locally from off the "
    "shards (e.g. a PG session's read of a tablet led by this tserver) on a fiber of the less loaded "
    "of two random shards, and its callback on that shard, instead of on service and callback pool "
    "threads.");
TAG_FLAG(tserver_thread_per_core_local_calls_on_shard, advanced);

DEFINE_NON_RUNTIME_string(tserver_thread_per_core_urgent_methods,
    "ConsensusService.UpdateConsensus,ConsensusService.MultiRaftUpdateConsensus,"
    "ConsensusService.RequestConsensusVote",
    "With --tserver_thread_per_core, the Service.Method list whose shard fibers run ahead of the "
    "other work queued on the shard: the fibers of their inbound calls, and the callbacks of the "
    "calls this server makes to them. Raft replication latency is on the critical path of every "
    "write and of reads waiting for safe time, so by default the Raft methods jump the queue of "
    "Read and Write fibers. Empty disables.");
TAG_FLAG(tserver_thread_per_core_urgent_methods, advanced);

namespace yb::rpc {

namespace {

thread_local Reactor* current_shard = nullptr;

std::vector<std::string> MethodsOf(const std::string& list, const std::string& service_name) {
  std::vector<std::string> result;
  auto pos = service_name.rfind('.');
  auto short_name = pos == std::string::npos ? service_name : service_name.substr(pos + 1);
  for (const auto& entry : StringSplit(list, ',')) {
    auto dot = entry.find('.');
    if (dot != std::string::npos && entry.substr(0, dot) == short_name) {
      result.push_back(entry.substr(dot + 1));
    }
  }
  return result;
}

// --tserver_thread_per_core_urgent_methods as (short service name, method name) pairs.
const std::vector<std::pair<std::string, std::string>>& UrgentMethods() {
  static const auto result = [] {
    std::vector<std::pair<std::string, std::string>> methods;
    for (const auto& entry : StringSplit(FLAGS_tserver_thread_per_core_urgent_methods, ',')) {
      auto dot = entry.find('.');
      if (dot != std::string::npos) {
        methods.emplace_back(entry.substr(0, dot), entry.substr(dot + 1));
      }
    }
    return methods;
  }();
  return result;
}

} // namespace

bool OutboundCallbacksOnShard() {
  return ThreadPerCoreEnabled() && FLAGS_tserver_thread_per_core_callbacks_on_shard;
}

bool PinShardsToCpus() {
  return ThreadPerCoreEnabled() && FLAGS_tserver_thread_per_core_pin_shards;
}

bool OutboundCallsOnOwnShard() {
  return ThreadPerCoreEnabled() && FLAGS_tserver_thread_per_core_outbound_on_own_shard;
}

bool LocalCallsOnShard() {
  return ThreadPerCoreEnabled() && FLAGS_tserver_thread_per_core_local_calls_on_shard;
}

namespace {

std::minstd_rand& ThreadRng() {
  thread_local std::minstd_rand rng(static_cast<uint32_t>(std::hash<std::thread::id>()(
      std::this_thread::get_id())));
  return rng;
}

} // namespace

Reactor* PickLessLoadedShard(const Messenger& messenger) {
  const auto num_reactors = messenger.num_reactors();
  auto& rng = ThreadRng();
  auto* first = messenger.reactor(rng() % num_reactors);
  if (num_reactors < 2) {
    return first;
  }
  auto* second = messenger.reactor(rng() % num_reactors);
  return second->QueuedRunItems() < first->QueuedRunItems() ? second : first;
}

coro::Executor* PickLessLoadedShardExecutor(const Messenger& messenger) {
  return PickLessLoadedShard(messenger)->executor();
}

Reactor* PickShardForCall(Reactor* receiving) {
  const int64_t margin = FLAGS_tserver_thread_per_core_balance_margin;
  if (margin <= 0) {
    return receiving;
  }
  const auto own_load = receiving->QueuedRunItems();
  if (own_load < margin) {
    return receiving;
  }
  const auto& messenger = receiving->messenger();
  const auto num_reactors = messenger.num_reactors();
  if (num_reactors < 2) {
    return receiving;
  }
  auto& rng = ThreadRng();
  Reactor* best = receiving;
  auto best_load = own_load - margin + 1;
  for (int i = 0; i != 2; ++i) {
    // Uniform over the other reactors: the receiving reactor's index stands for the last one.
    auto* candidate = messenger.reactor(rng() % (num_reactors - 1));
    if (candidate == receiving) {
      candidate = messenger.reactor(num_reactors - 1);
    }
    auto load = candidate->QueuedRunItems();
    if (load < best_load) {
      best = candidate;
      best_load = load;
    }
  }
  return best;
}

Reactor* HomeShard(const Messenger& messenger, Slice key) {
  auto hash = HashUtil::MurmurHash2_64(key.data(), key.size(), /* seed= */ 0);
  return messenger.reactor(hash % messenger.num_reactors());
}

std::vector<std::string> ThreadPerCoreMethods(const std::string& service_name) {
  if (!ThreadPerCoreEnabled()) {
    return {};
  }
  return MethodsOf(FLAGS_tserver_thread_per_core_methods, service_name);
}

std::vector<std::string> ThreadPerCoreUrgentMethods(const std::string& service_name) {
  if (!ThreadPerCoreEnabled()) {
    return {};
  }
  return MethodsOf(FLAGS_tserver_thread_per_core_urgent_methods, service_name);
}

bool IsUrgentMethod(const RemoteMethod& method) {
  if (!ThreadPerCoreEnabled()) {
    return false;
  }
  Slice service(method.service_name());
  for (const auto& [short_service, method_name] : UrgentMethods()) {
    if (method.method_name() == method_name && service.ends_with(short_service) &&
        (service.size() == short_service.size() ||
         service[service.size() - short_service.size() - 1] == '.')) {
      return true;
    }
  }
  return false;
}

Reactor* CurrentShard() {
  return current_shard;
}

ScopedCurrentShard::ScopedCurrentShard(Reactor* shard)
    : previous_(std::exchange(current_shard, shard)) {}

ScopedCurrentShard::~ScopedCurrentShard() {
  current_shard = previous_;
}

} // namespace yb::rpc
