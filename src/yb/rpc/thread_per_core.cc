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

#include <utility>

#include "yb/rpc/messenger.h"

#include "yb/util/hash_util.h"
#include "yb/util/string_util.h"

DEFINE_NON_RUNTIME_bool(tserver_thread_per_core, false,
    "Run tserver RPC handlers and the Raft/WAL pipeline as coroutines on the reactor threads, one "
    "per core, instead of handing them to worker thread pools. Uses the io_uring event loop for "
    "network and disk IO.");
TAG_FLAG(tserver_thread_per_core, advanced);

DEFINE_NON_RUNTIME_string(tserver_thread_per_core_methods,
    "TabletServerService.Write,TabletServerService.Read,TabletServerService.WaitForAsyncWrite,"
    "ConsensusService.UpdateConsensus,ConsensusService.MultiRaftUpdateConsensus,"
    "ConsensusService.RequestConsensusVote",
    "With --tserver_thread_per_core, the Service.Method list whose inbound calls run on a fiber on "
    "the reactor shard that received them. Other methods keep using the service thread pools.");
TAG_FLAG(tserver_thread_per_core_methods, advanced);

DEFINE_RUNTIME_bool(tserver_thread_per_core_raft_observers_on_shard, false,
    "With --tserver_thread_per_core, drain each tablet's Raft majority-replicated strand (commit "
    "index advance and leader-side apply) on the shard that processed the peer response instead "
    "of the Raft notifications pool. Read when the tablet's Raft is created.");
TAG_FLAG(tserver_thread_per_core_raft_observers_on_shard, advanced);

namespace yb::rpc {

namespace {

thread_local Reactor* current_shard = nullptr;

} // namespace

Reactor* HomeShard(const Messenger& messenger, Slice key) {
  auto hash = HashUtil::MurmurHash2_64(key.data(), key.size(), /* seed= */ 0);
  return messenger.reactor(hash % messenger.num_reactors());
}

std::vector<std::string> ThreadPerCoreMethods(const std::string& service_name) {
  std::vector<std::string> result;
  if (!ThreadPerCoreEnabled()) {
    return result;
  }
  auto pos = service_name.rfind('.');
  auto short_name = pos == std::string::npos ? service_name : service_name.substr(pos + 1);
  for (const auto& entry : StringSplit(FLAGS_tserver_thread_per_core_methods, ',')) {
    auto dot = entry.find('.');
    if (dot != std::string::npos && entry.substr(0, dot) == short_name) {
      result.push_back(entry.substr(dot + 1));
    }
  }
  return result;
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
