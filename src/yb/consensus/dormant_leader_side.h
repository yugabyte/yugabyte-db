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

#include <memory>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

#include "yb/common/entity_ids_types.h"
#include "yb/common/hybrid_time.h"

#include "yb/consensus/consensus_fwd.h"
#include "yb/consensus/leader_lease.h"
#include "yb/consensus/metadata.pb.h"

#include "yb/gutil/thread_annotations.h"

#include "yb/rpc/rpc_fwd.h"

#include "yb/util/monotime.h"
#include "yb/util/operation_counter.h"
#include "yb/util/status_fwd.h"
#include "yb/util/strongly_typed_bool.h"

namespace yb::consensus {

struct DormantLocalServer;

YB_STRONGLY_TYPED_BOOL(DormantAdded);

// A tablet this server leads, dormant toward one follower.
struct DormantLeaderTablet {
  int64_t term;
  // Voters of a majority, the leader included.
  size_t majority_size;
  std::weak_ptr<RaftConsensus> consensus;
  // The first heartbeat toward the follower that carries the tablet. Set by AddTablet.
  int64_t first_seq_no = 0;
  // When the last UpdateConsensus the follower acked was prepared, at least the one that entered:
  // the leases it granted run from then.
  CoarseTimePoint lease_sent_at;
};

// Tablets this server leads that are dormant toward some follower. Sends one NodeHeartbeat per
// follower server and records the leases it acks in each tablet's queue.
//
// The follower safe time of a heartbeat is at most every tablet's majority hybrid time lease, which
// a new leader waits out. With a majority of two, the leader and the follower, the follower's last
// ack covers it, so no tablet is read; other tablets are read from their queues.
//
// Lock order: replica state lock, then Peer::dormant_mutex_, then mutex_.
class DormantLeaderSide {
 public:
  explicit DormantLeaderSide(const DormantLocalServer& local);
  ~DormantLeaderSide();

  void Start();
  void Shutdown();

  // Returns false if the tablet could not be added.
  bool AddTablet(const RaftPeerPB& follower, const TabletId& tablet_id, DormantLeaderTablet tablet);
  void RemoveTablet(const TabletServerId& follower_uuid, const TabletId& tablet_id);

  // Tablets dormant toward all followers, or toward the given one.
  size_t NumTablets() const;
  size_t NumTablets(const TabletServerId& follower_uuid) const;

  // Changes of the dormant set not yet acked by the follower.
  size_t TEST_NumChanges(const TabletServerId& follower_uuid) const;
  // Node heartbeats sent to the follower.
  int64_t TEST_NumHeartbeats(const TabletServerId& follower_uuid) const;

 private:
  using Tablet = DormantLeaderTablet;

  using TabletList = std::vector<std::pair<TabletId, Tablet>>;

  // State toward one follower server.
  struct FollowerServer;

  // Leases granted by one round of heartbeats.
  struct Leases {
    CoarseTimePoint sent_at;
    HybridTime now;
    LeaderLeaseRequest lease;
  };

  struct HeartbeatCall;
  using HeartbeatCallPtr = std::shared_ptr<HeartbeatCall>;

  static void WakeTablets(const TabletServerId& follower_uuid, const TabletList& tablets);

  // To every follower, or only to the given one.
  void SendHeartbeats(const TabletServerId* follower_uuid = nullptr);
  // Wakes every dormant tablet, used when dormancy turns off at runtime.
  void WakeAll();
  std::vector<HeartbeatCallPtr> PrepareHeartbeats(const TabletServerId* only_follower_uuid);
  HeartbeatCallPtr PrepareHeartbeatUnlocked(
      const TabletServerId& follower_uuid, FollowerServer& server, const Leases& leases)
      REQUIRES(mutex_);

  // Sets the follower safe time of the call, prepared under mutex_. Reads the queues of the tablets
  // the follower's acks do not cover, so takes no lock. Returns the tablets whose majority hybrid
  // time lease does not cover the call's time, to wake after the call is sent.
  std::vector<std::shared_ptr<RaftConsensus>> SetSafeTime(HeartbeatCall& call) const;
  void HeartbeatDone(const HeartbeatCallPtr& call);
  // Also updates the clock from a successful response.
  Status ResponseStatus(const HeartbeatCall& call);
  bool ShouldWakeAllUnlocked(
      const HeartbeatCall& call, const Status& status, FollowerServer& server) REQUIRES(mutex_);
  // When node heartbeats to the server have failed for too long, it wakes every tablet toward it.
  static CoarseTimePoint WakeTime(const FollowerServer& server);
  void ScheduleSendAddedUnlocked(const TabletServerId& follower_uuid, FollowerServer& server)
      REQUIRES(mutex_);
  void WakeIfFailing(const TabletServerId& follower_uuid);
  // Wakes every tablet and refuses new ones for a back-off, after failures or a mismatch.
  static void ResetWithBackoff(FollowerServer& server, TabletList* to_wake);
  void ProcessAckUnlocked(
      HeartbeatCall& call, FollowerServer& server, TabletList* to_wake, TabletList* to_ack)
      REQUIRES(mutex_);
  // Whether the tablets the follower confirmed are the acked ones, if it reported them.
  static bool ConfirmedTabletsMatch(const HeartbeatCall& call, const TabletList& acked);

  const DormantLocalServer& local_;
  std::shared_ptr<rpc::PeriodicTimer> timer_;
  OperationCounter running_calls_{"DormantLeaderSide: "};

  mutable std::mutex mutex_;
  bool shutdown_ GUARDED_BY(mutex_) = false;
  std::unordered_map<TabletServerId, FollowerServer> followers_ GUARDED_BY(mutex_);
};

} // namespace yb::consensus
