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

#include "yb/consensus/dormant_raft.h"

#include <limits>

#include "yb/consensus/raft_consensus.h"

#include "yb/gutil/singleton.h"

#include "yb/util/flags.h"
#include "yb/util/hash_util.h"

using namespace std::literals;

DEFINE_RUNTIME_bool(raft_enable_dormant_tablets, false,
    "Whether an idle tablet leader stops heartbeating followers that have caught up. The server "
    "then sends one NodeHeartbeat per follower server for all such tablets.");
TAG_FLAG(raft_enable_dormant_tablets, experimental);

DEFINE_RUNTIME_uint32(raft_dormant_idle_ms, 2000,
    "How long a tablet must have appended nothing before its leader makes it dormant.");
TAG_FLAG(raft_dormant_idle_ms, experimental);

DECLARE_int32(raft_heartbeat_interval_ms);

namespace yb::consensus {

namespace {

// The shorter of the leader and hybrid time lease durations. 0 turns hybrid time leases off.
CoarseDuration LeaseDuration() {
  auto result = FLAGS_leader_lease_duration_ms;
  if (FLAGS_ht_lease_duration_ms > 0) {
    result = std::min(result, FLAGS_ht_lease_duration_ms);
  }
  return result * 1ms;
}

} // namespace

CoarseDuration DormantFailureHorizon() {
  // The quarter keeps the per-tablet heartbeats ahead of the follower's vote window, which is
  // MaxNodeHeartbeatSkew shorter than the election timeout.
  return std::min<CoarseDuration>(
      LeaseDuration(), RaftConsensus::MinimumElectionTimeout().ToSteadyDuration() * 3 / 4);
}

CoarseDuration NodeHeartbeatPeriod() {
  return std::min<CoarseDuration>(
      FLAGS_raft_heartbeat_interval_ms * 1ms, DormantFailureHorizon() / 4);
}

CoarseDuration MaxNodeHeartbeatSkew() {
  // A tick sends to every follower, ticks are at most 1 + jitter periods apart, and a call ends
  // within its timeout, before the next tick.
  return std::chrono::duration_cast<CoarseDuration>(
      NodeHeartbeatPeriod() * (1 + kNodeHeartbeatJitter));
}

CoarseDuration MaxDormantEntryRoundTrip() {
  return NodeHeartbeatTimeout() / 2;
}

CoarseDuration NodeHeartbeatTimeout() {
  return NodeHeartbeatPeriod() / 2;
}

uint64_t CombineDormantTabletHash(uint64_t hash, const TabletId& tablet_id, int64_t term) {
  return HashUtil::MurmurHash2_64(tablet_id, hash ^ static_cast<uint64_t>(term));
}

DormantRaftManager::DormantRaftManager() = default;

DormantRaftManager::DormantRaftManager(
    rpc::Messenger& messenger, rpc::ProxyCache& proxy_cache, CloudInfoPB local_cloud_info,
    server::ClockPtr clock, TabletServerId local_uuid, DormantRaftSettings settings)
    : local_{
          .messenger = &messenger,
          .proxy_cache = &proxy_cache,
          .cloud_info = std::move(local_cloud_info),
          .clock = std::move(clock),
          .uuid = std::move(local_uuid),
          .settings = std::move(settings),
      } {}

DormantRaftManager& DormantRaftManager::Unsupported() {
  return *Singleton<DormantRaftManager>::get();
}

bool DormantLocalServer::enabled() const {
  return supported() && FLAGS_raft_enable_dormant_tablets &&
         (!settings.allowed || settings.allowed());
}

bool DormantLocalServer::propagate_safe_time() const {
  return !settings.propagate_safe_time || settings.propagate_safe_time();
}

uint64_t DormantLocalServer::sst_files_soft_limit() const {
  return settings.sst_files_soft_limit ? settings.sst_files_soft_limit()
                                       : std::numeric_limits<uint64_t>::max();
}

uint64_t DormantRaftManager::SstFilesSoftLimit() const {
  return local_.sst_files_soft_limit();
}

bool DormantRaftManager::Enabled() const {
  return local_.enabled();
}

void DormantRaftManager::Start(int64_t local_instance_seqno) {
  if (!local_.supported()) {
    return;
  }
  local_.instance_seqno.store(local_instance_seqno, std::memory_order_release);
  leader_.Start();
}

void DormantRaftManager::Shutdown() {
  leader_.Shutdown();
}

} // namespace yb::consensus
