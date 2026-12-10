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
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "yb/common/common_net.pb.h"
#include "yb/common/entity_ids_types.h"

#include "yb/consensus/consensus_fwd.h"
#include "yb/consensus/leader_lease.h"
#include "yb/consensus/metadata.pb.h"

#include "yb/rpc/rpc_fwd.h"

#include "yb/server/clock.h"

#include "yb/util/monotime.h"
#include "yb/util/net/net_util.h"
#include "yb/util/operation_counter.h"
#include "yb/util/physical_time.h"
#include "yb/util/status_fwd.h"

namespace yb {

namespace consensus {

YB_STRONGLY_TYPED_BOOL(DormantAdded);

// What a NodeHeartbeat grants to each dormant tablet on the follower.
struct DormantHeartbeat {
  TabletServerId leader_uuid;
  MonoDelta leader_lease_duration;
  MicrosTime ht_lease_expiration;
  HybridTime leader_time;
};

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

// Tablets this server leads that are dormant toward some follower. Sends one NodeHeartbeat per
// follower server and pushes the leases it acks into each tablet.
//
// Lock order: replica state lock, then Peer::dormant_mutex_, then mutex_.
class DormantLeaderSide {
 public:
  explicit DormantLeaderSide(const DormantLocalServer& local);
  ~DormantLeaderSide();

  void Start();
  void Shutdown();

  // Returns false if the tablet could not be added.
  bool AddTablet(const RaftPeerPB& follower, const TabletId& tablet_id, int64_t term,
                 std::weak_ptr<RaftConsensus> consensus);
  void RemoveTablet(const TabletServerId& follower_uuid, const TabletId& tablet_id);

  // Tablets dormant toward all followers, or toward the given one.
  size_t NumTablets() const;
  size_t NumTablets(const TabletServerId& follower_uuid) const;

  // Changes of the dormant set not yet acked by the follower.
  size_t TEST_NumChanges(const TabletServerId& follower_uuid) const;

 private:
  struct Tablet {
    int64_t term;
    std::weak_ptr<RaftConsensus> consensus;
  };

  struct Change {
    int64_t version;
    TabletId tablet_id;
    int64_t term;
    DormantAdded added;
  };

  using TabletList = std::vector<std::pair<TabletId, Tablet>>;

  // State toward one follower server.
  struct FollowerServer {
    std::shared_ptr<ConsensusServiceProxy> proxy;
    HostPort proxy_host_port;
    std::unordered_map<TabletId, Tablet> tablets;
    // Changes of tablets since the last acked heartbeat.
    std::deque<Change> changes;
    int64_t session = 0;
    int64_t version = 0;
    int64_t last_seq_no = 0;
    bool in_flight = false;
    int64_t acked_seq_no = 0;
    int64_t instance_seqno = -1;
    // Start of the current run of failed heartbeats, max() if the last one succeeded.
    CoarseTimePoint failing_since = CoarseTimePoint::max();

    void AddChange(const TabletId& tablet_id, int64_t term, DormantAdded added);
    // Erases the tablet and queues its removal.
    Tablet EraseTablet(std::unordered_map<TabletId, Tablet>::iterator it);
    // Erases every tablet and starts a new session instead of queuing removals, which only a
    // follower that comes back could ack. Nothing is sent until a tablet enters again.
    void Reset(TabletList* erased);
  };

  // Leases granted by one round of heartbeats.
  struct Leases {
    HybridTime now;
    LeaderLeaseRequest lease;
  };

  struct HeartbeatCall;
  using HeartbeatCallPtr = std::shared_ptr<HeartbeatCall>;

  static void WakeTablets(const TabletServerId& follower_uuid, const TabletList& tablets);

  void SendHeartbeats();
  // Wakes every dormant tablet, used when dormancy turns off at runtime.
  void WakeAll();
  std::vector<HeartbeatCallPtr> PrepareHeartbeats();
  HeartbeatCallPtr PrepareHeartbeatUnlocked(
      const TabletServerId& follower_uuid, FollowerServer& server, const Leases& leases)
      REQUIRES(mutex_);

  void HeartbeatDone(const HeartbeatCallPtr& call);
  // Also updates the clock from a successful response.
  Status ResponseStatus(const HeartbeatCall& call);
  bool ShouldWakeAllUnlocked(
      const HeartbeatCall& call, const Status& status, FollowerServer& server) REQUIRES(mutex_);
  void ProcessAckUnlocked(
      HeartbeatCall& call, FollowerServer& server, TabletList* to_wake, TabletList* to_ack)
      REQUIRES(mutex_);

  const DormantLocalServer& local_;
  std::shared_ptr<rpc::PeriodicTimer> timer_;
  OperationCounter running_calls_{"DormantLeaderSide: "};

  mutable std::mutex mutex_;
  bool shutdown_ GUARDED_BY(mutex_) = false;
  std::unordered_map<TabletServerId, FollowerServer> followers_ GUARDED_BY(mutex_);
};

// Tablets this server follows that are dormant toward their leader. Handles NodeHeartbeat and
// pushes the leases, liveness and safe time it receives into each tablet.
//
// Lock order: replica state lock, then mutex_.
class DormantFollowerSide {
 public:
  explicit DormantFollowerSide(const DormantLocalServer& local);

  // The tablet becomes dormant once a NodeHeartbeat from the leader confirms it.
  void AddTablet(const TabletServerId& leader_uuid, const TabletId& tablet_id, int64_t term,
                 std::weak_ptr<RaftConsensus> consensus);

  // Removes the tablet's entry of that term. A confirmed one is reported to the leader for waking,
  // as a tablet that rejected a heartbeat is.
  void RemoveTablet(const TabletServerId& leader_uuid, const TabletId& tablet_id, int64_t term);

  // Refused before DormantRaftManager::Start and on an unsupported manager.
  void HandleNodeHeartbeat(const NodeHeartbeatRequestPB& req, NodeHeartbeatResponsePB* resp);

  // Confirmed dormant tablets.
  size_t NumTablets() const;

 private:
  struct Tablet {
    int64_t term;
    std::weak_ptr<RaftConsensus> consensus;
    // Seq no of the heartbeat that confirmed this tablet, 0 while not confirmed yet.
    int64_t confirmed_seq_no = 0;
    CoarseTimePoint added_time;
  };

  // State toward one leader server.
  struct LeaderServer {
    int64_t instance_seqno = -1;
    int64_t session = 0;
    int64_t last_seq_no = 0;
    std::unordered_map<TabletId, Tablet> tablets;
    // Tablets reported for waking, with the seq no of the heartbeat that first reported them.
    std::unordered_map<TabletId, int64_t> pending_wakes;
  };

  using TabletList = std::vector<std::pair<TabletId, Tablet>>;

  Result<int64_t> LocalInstanceSeqno() const;
  // Applies the request's changes and returns the confirmed tablets.
  Result<TabletList> ApplyRequest(const NodeHeartbeatRequestPB& req);
  // Drops the tablets the leader confirmed, which it no longer has dormant.
  static void ResetUnlocked(LeaderServer& server);
  void ApplyChangesUnlocked(const NodeHeartbeatRequestPB& req, LeaderServer& server)
      REQUIRES(mutex_);
  // Also drops tablets left unconfirmed for too long.
  TabletList CollectConfirmedUnlocked(LeaderServer& server) REQUIRES(mutex_);
  // Returns the tablets that rejected the heartbeat, with their confirmed seq nos.
  std::vector<std::pair<TabletId, int64_t>> PushHeartbeat(
      const NodeHeartbeatRequestPB& req, const TabletList& confirmed);
  void ReportWakes(
      const NodeHeartbeatRequestPB& req, const std::vector<std::pair<TabletId, int64_t>>& failed,
      NodeHeartbeatResponsePB* resp);

  const DormantLocalServer& local_;

  mutable std::mutex mutex_;
  std::unordered_map<TabletServerId, LeaderServer> leaders_ GUARDED_BY(mutex_);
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

} // namespace consensus
} // namespace yb
