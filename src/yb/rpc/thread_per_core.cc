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

#include <algorithm>
#include <atomic>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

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

DEFINE_RUNTIME_bool(tserver_thread_per_core_raft_observers_on_shard, true,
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
    "With --tserver_thread_per_core, send an outbound call issued on a shard over a connection "
    "that shard owns, when --num_connections_to_server gives it one to that server, instead of the "
    "next connection in turn, which another shard usually owns and must first pick the call up. "
    "The response then also comes back to the issuing shard.");
TAG_FLAG(tserver_thread_per_core_outbound_on_own_shard, advanced);

DEFINE_RUNTIME_bool(tserver_thread_per_core_local_calls_on_shard, true,
    "With --tserver_thread_per_core, run a thread-per-core method called locally from off the "
    "shards (e.g. a PG session's read of a tablet led by this tserver) on a fiber of the less "
    "loaded of two random shards, and its callback on that shard, instead of on service and "
    "callback pool threads.");
TAG_FLAG(tserver_thread_per_core_local_calls_on_shard, advanced);

DEFINE_NON_RUNTIME_string(tserver_thread_per_core_urgent_methods, "",
    "With --tserver_thread_per_core, the Service.Method list whose shard fibers run ahead of the "
    "other work queued on the shard: the fibers of their inbound calls, and the callbacks of the "
    "calls this server makes to them (e.g. the Consensus methods). Empty (the default) disables: "
    "with the Raft methods urgent, benchmark throughput fell from about 900 to 565 records/s.");
TAG_FLAG(tserver_thread_per_core_urgent_methods, advanced);

DEFINE_RUNTIME_bool(tserver_thread_per_core_wal_on_shard, true,
    "With --tserver_thread_per_core, a WAL append submitted on a shard, when the tablet's appender "
    "is idle, is written (page cache write and callbacks) by a task posted to that shard instead "
    "of by an append pool thread, which had to be woken and then preempted the shard. Background "
    "fsync stays on the log sync threads. Read when the tablet's log is opened.");
TAG_FLAG(tserver_thread_per_core_wal_on_shard, advanced);

DEFINE_RUNTIME_bool(tserver_thread_per_core_tablet_strand_on_shard, true,
    "With --tserver_thread_per_core, a tablet's own strand (intent apply and removal after a "
    "transaction commits, aborted-intent cleanup, transaction metadata writes) is drained on a "
    "shard fiber instead of by a service pool thread: on the shard that enqueued the first task, "
    "or a less loaded one when a Raft notifications thread did. Read when the tablet peer starts.");
TAG_FLAG(tserver_thread_per_core_tablet_strand_on_shard, advanced);

DEFINE_NON_RUNTIME_bool(tserver_thread_per_core_sched_batch_helpers, false,
    "With --tserver_thread_per_core, every tserver thread except the shards runs under "
    "SCHED_BATCH, and so do the PG backends, which inherit it: a woken helper or backend then "
    "takes an idle CPU or waits for its turn instead of preempting a running shard. The shards "
    "keep SCHED_OTHER.");
TAG_FLAG(tserver_thread_per_core_sched_batch_helpers, advanced);

DEFINE_RUNTIME_bool(tserver_thread_per_core_timers_on_shard, true,
    "With --tserver_thread_per_core, run a short timer armed on a shard (Raft's deferred peer "
    "signal) as a sleeping fiber on that shard instead of on the messenger's scheduler threads, "
    "where arming it woke a scheduler thread and the callback then ran off the shards.");
TAG_FLAG(tserver_thread_per_core_timers_on_shard, advanced);

DEFINE_RUNTIME_bool(tserver_thread_per_core_leader_apply_no_wait, true,
    "With --tserver_thread_per_core, the leader's apply of newly committed operations stops at a "
    "non-write operation that its own WAL has not written yet, instead of waiting for the WAL with "
    "the replica state lock held (which stalls every other Raft call and read of the tablet). The "
    "local append's completion notifies the majority observers again and resumes the apply.");
TAG_FLAG(tserver_thread_per_core_leader_apply_no_wait, advanced);

DEFINE_RUNTIME_bool(tserver_thread_per_core_route_by_tablet, false,
    "With --tserver_thread_per_core, run every call (inbound or local) of the methods in "
    "--tserver_thread_per_core_routed_methods on the shard that owns its tablet instead of the "
    "shard that read it, so that one shard runs a tablet's writes and Raft work and that state is "
    "not contended between shards. Tablets are spread over the shards by count.");
TAG_FLAG(tserver_thread_per_core_route_by_tablet, advanced);

DEFINE_NON_RUNTIME_string(tserver_thread_per_core_routed_methods,
    "TabletServerService.Write,ConsensusService.UpdateConsensus,"
    "ConsensusService.RequestConsensusVote",
    "The Service.Method list that --tserver_thread_per_core_route_by_tablet routes to the tablet's "
    "shard. Reads are left out by default: they run concurrently, and a hot tablet's reads on one "
    "shard would leave the other shards idle.");
TAG_FLAG(tserver_thread_per_core_routed_methods, advanced);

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

bool WalOnShard() {
  return ThreadPerCoreEnabled() && FLAGS_tserver_thread_per_core_wal_on_shard;
}

bool TabletStrandOnShard() {
  return ThreadPerCoreEnabled() && FLAGS_tserver_thread_per_core_tablet_strand_on_shard;
}

bool SchedBatchHelpers() {
  return ThreadPerCoreEnabled() && FLAGS_tserver_thread_per_core_sched_batch_helpers;
}

coro::Executor* CurrentShardExecutor() {
  auto* shard = CurrentShard();
  return shard ? shard->executor() : nullptr;
}

bool LeaderApplyNoWait() {
  return ThreadPerCoreEnabled() && FLAGS_tserver_thread_per_core_leader_apply_no_wait;
}

coro::Executor* TimerShardExecutor() {
  return ThreadPerCoreEnabled() && FLAGS_tserver_thread_per_core_timers_on_shard
      ? CurrentShardExecutor() : nullptr;
}

bool RouteByTablet() {
  return ThreadPerCoreEnabled() && FLAGS_tserver_thread_per_core_route_by_tablet;
}

namespace {

struct StringViewHash {
  using is_transparent = void;
  size_t operator()(std::string_view value) const { return std::hash<std::string_view>()(value); }
};

using TabletShardMap = std::unordered_map<std::string, size_t, StringViewHash, std::equal_to<>>;

// The shard each tablet of one messenger was given, and how many tablets each shard has.
struct TabletShardRegistry {
  std::mutex mutex;
  TabletShardMap shard_of_tablet;
  std::vector<size_t> tablets_per_shard;
};

TabletShardRegistry& RegistryFor(const Messenger& messenger) {
  static std::mutex mutex;
  static auto* registries =
      new std::unordered_map<const Messenger*, std::unique_ptr<TabletShardRegistry>>();
  std::lock_guard lock(mutex);
  auto& registry = (*registries)[&messenger];
  if (!registry) {
    registry = std::make_unique<TabletShardRegistry>();
  }
  return *registry;
}

size_t AssignTabletShard(const Messenger& messenger, std::string_view tablet_id) {
  auto& registry = RegistryFor(messenger);
  std::lock_guard lock(registry.mutex);
  auto it = registry.shard_of_tablet.find(tablet_id);
  if (it != registry.shard_of_tablet.end()) {
    return it->second;
  }
  registry.tablets_per_shard.resize(messenger.num_reactors());
  auto least = std::min_element(
      registry.tablets_per_shard.begin(), registry.tablets_per_shard.end());
  ++*least;
  const auto index = static_cast<size_t>(least - registry.tablets_per_shard.begin());
  registry.shard_of_tablet.emplace(std::string(tablet_id), index);
  return index;
}

std::atomic<LocalCallTabletIdFunction> local_call_tablet_id_function{nullptr};

} // namespace

Reactor* TabletShard(const Messenger& messenger, Slice tablet_id) {
  // Each thread keeps the assignments it has looked up, so a lookup is one hash probe.
  thread_local const Messenger* cached_messenger = nullptr;
  thread_local TabletShardMap cache;
  if (cached_messenger != &messenger) {
    cache.clear();
    cached_messenger = &messenger;
  }
  std::string_view key(tablet_id.cdata(), tablet_id.size());
  auto it = cache.find(key);
  if (it == cache.end()) {
    it = cache.emplace(std::string(key), AssignTabletShard(messenger, key)).first;
  }
  return messenger.reactor(it->second);
}

coro::Executor* TabletShardExecutor(const Messenger& messenger, Slice tablet_id) {
  return TabletShard(messenger, tablet_id)->executor();
}

Slice TabletIdOfSerializedRequest(Slice request) {
  auto* p = request.data();
  auto* end = request.end();
  auto read_varint = [&p, end](uint64_t* value) {
    *value = 0;
    for (int shift = 0; shift < 64 && p != end; shift += 7) {
      auto byte = *p++;
      *value |= static_cast<uint64_t>(byte & 0x7f) << shift;
      if (!(byte & 0x80)) {
        return true;
      }
    }
    return false;
  };
  // Generated serializers write fields in order, so field 1 normally comes first; a few others are
  // skipped in case it does not.
  for (int field = 0; field != 8 && p != end; ++field) {
    uint64_t tag;
    if (!read_varint(&tag)) {
      return Slice();
    }
    const auto wire_type = tag & 7;
    uint64_t length = 0;
    switch (wire_type) {
      case 0:
        if (!read_varint(&length)) {
          return Slice();
        }
        continue;
      case 1:
        length = 8;
        break;
      case 2:
        if (!read_varint(&length)) {
          return Slice();
        }
        break;
      case 5:
        length = 4;
        break;
      default:
        return Slice();
    }
    if (length > static_cast<uint64_t>(end - p)) {
      return Slice();
    }
    if (wire_type == 2 && (tag >> 3) == 1) {
      return Slice(p, length);
    }
    p += length;
  }
  return Slice();
}

void SetLocalCallTabletIdFunction(LocalCallTabletIdFunction function) {
  local_call_tablet_id_function.store(function, std::memory_order_release);
}

Slice LocalCallTabletId(const LightweightMessage& request) {
  auto function = local_call_tablet_id_function.load(std::memory_order_acquire);
  return function ? function(request) : Slice();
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

std::vector<std::string> ThreadPerCoreRoutedMethods(const std::string& service_name) {
  if (!ThreadPerCoreEnabled()) {
    return {};
  }
  return MethodsOf(FLAGS_tserver_thread_per_core_routed_methods, service_name);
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
