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

#pragma once

#include <atomic>
#include <cstdint>
#include <functional>

#include "yb/common/common_net.pb.h"
#include "yb/common/entity_ids_types.h"

#include "yb/consensus/consensus_fwd.h"
#include "yb/consensus/dormant_follower_side.h"
#include "yb/consensus/dormant_leader_side.h"

#include "yb/rpc/rpc_fwd.h"

#include "yb/server/clock.h"

#include "yb/util/monotime.h"

namespace yb::consensus {

// The time the per-tablet path has to take over from failing node heartbeats: the shortest of the
// leader lease, the hybrid time lease and three quarters of the minimum election timeout.
CoarseDuration DormantFailureHorizon();

// The node heartbeat period: the Raft heartbeat interval, at most a quarter of the horizon.
CoarseDuration NodeHeartbeatPeriod();

// How far apart the last node heartbeats of a leader to two healthy followers can be.
CoarseDuration MaxNodeHeartbeatSkew();

// A tablet does not enter dormancy toward a follower whose UpdateConsensus round trip is longer:
// node heartbeats to it would time out.
CoarseDuration MaxDormantEntryRoundTrip();

// The node heartbeat timer's jitter.
constexpr double kNodeHeartbeatJitter = 0.25;

CoarseDuration NodeHeartbeatTimeout();

// Both sides combine their tablets in id order. Murmur instead of boost::hash_combine: the leader
// and the follower can run different software versions, and boost may change its algorithm.
uint64_t CombineDormantTabletHash(uint64_t hash, const TabletId& tablet_id, int64_t term);

// Server settings from outside the consensus library, read on every use. An unset one does not
// restrict dormancy.
struct DormantRaftSettings {
  // Extra condition for dormancy.
  std::function<bool()> allowed;
  // Whether NodeHeartbeat propagates a safe time to followers, as UpdateConsensus does.
  std::function<bool()> propagate_safe_time;
  // A follower that reported this many SST files stays awake: the leader learns a new count only
  // from UpdateConsensus, and write throttling uses it.
  std::function<uint64_t()> sst_files_soft_limit;
};

// The local server, shared by both sides of DormantRaftManager.
struct DormantLocalServer {
  // Null in an unsupported manager.
  rpc::Messenger* messenger = nullptr;
  rpc::ProxyCache* proxy_cache = nullptr;
  CloudInfoPB cloud_info;
  server::ClockPtr clock;
  TabletServerId uuid;
  DormantRaftSettings settings;
  std::atomic<int64_t> instance_seqno{-1};

  bool supported() const { return messenger != nullptr; }
  // Whether tablets may be dormant now. When this turns false, both sides wake their tablets.
  bool enabled() const;
  bool propagate_safe_time() const;
  uint64_t sst_files_soft_limit() const;
};

// Per-tserver state of dormant Raft groups, see architecture/design/docdb-dormant-raft-groups.md.
//
// A tablet is dormant toward a follower when its leader stopped sending UpdateConsensus to it. The
// leader's server sends one NodeHeartbeat per follower server instead.
class DormantRaftManager {
 public:
  // An unsupported manager, for a server that cannot have dormant tablets: it never makes one
  // dormant and refuses NodeHeartbeat.
  DormantRaftManager();
  DormantRaftManager(
      rpc::Messenger& messenger, rpc::ProxyCache& proxy_cache, CloudInfoPB local_cloud_info,
      server::ClockPtr clock, TabletServerId local_uuid, DormantRaftSettings settings);

  // An unsupported manager shared by masters and tests.
  static DormantRaftManager& Unsupported();

  void Start(int64_t local_instance_seqno);
  void Shutdown();

  // Whether tablets may become dormant now.
  bool Enabled() const;

  uint64_t SstFilesSoftLimit() const;

  DormantLeaderSide& leader() { return leader_; }
  const DormantLeaderSide& leader() const { return leader_; }
  DormantFollowerSide& follower() { return follower_; }
  const DormantFollowerSide& follower() const { return follower_; }

 private:
  DormantLocalServer local_;
  DormantLeaderSide leader_{local_};
  DormantFollowerSide follower_{local_};
};

} // namespace yb::consensus
