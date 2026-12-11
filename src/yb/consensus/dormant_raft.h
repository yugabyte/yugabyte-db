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
#include <optional>
#include <map>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "yb/common/common_net.pb.h"
#include "yb/common/entity_ids_types.h"
#include "yb/common/hybrid_time.h"

#include "yb/consensus/consensus_fwd.h"
#include "yb/consensus/leader_lease.h"
#include "yb/consensus/metadata.pb.h"

#include "yb/gutil/thread_annotations.h"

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

// What a NodeHeartbeat pushes into each dormant tablet on the follower. Pushing takes no consensus
// lock.
struct DormantHeartbeat {
  HybridTime leader_time;
  // Local physical time when the heartbeat arrived.
  uint64_t received_time_ms;
  // Invalid if not above what the tablet already has.
  HybridTime safe_time;
};

// What a NodeHeartbeat grants to the tablets dormant toward its sender. The tablets pull it when
// they need it.
struct DormantGrant {
  // Seq no of the heartbeat.
  int64_t seq_no = 0;
  MonoTime received_at;
  CoarseTimePoint lease_expiration;
  MicrosTime ht_lease_expiration = 0;
};

// The grants of one leader server, shared by the tablets dormant toward it.
struct DormantGrants {
  std::mutex mutex;
  DormantGrant last GUARDED_BY(mutex);
};

// A tablet dormant toward its leader, as registered with DormantFollowerSide. The tablet holds it
// while dormant and pulls the leader's liveness and lease from it.
class DormantFollowerTablet {
 public:
  DormantFollowerTablet(
      TabletId tablet_id, TabletServerId leader_uuid, int64_t term,
      std::weak_ptr<RaftConsensus> consensus, std::shared_ptr<DormantGrants> grants,
      HybridTime safe_time);

  const TabletId& tablet_id() const { return tablet_id_; }
  const TabletServerId& leader_uuid() const { return leader_uuid_; }
  int64_t term() const { return term_; }

  // The last grant of a heartbeat that the leader sent while it had this tablet dormant and that
  // this server applied while it had the tablet confirmed. Nullopt if none.
  std::optional<DormantGrant> Grant() const EXCLUDES(grants_->mutex);

 private:
  friend class DormantFollowerSide;

  std::optional<DormantGrant> GrantUnlocked() const REQUIRES(grants_->mutex);
  // Stops following the grants and returns the last one this tablet may use.
  std::optional<DormantGrant> Deactivate() EXCLUDES(grants_->mutex);
  // Returns false if the tablet is gone.
  bool Push(DormantHeartbeat heartbeat) EXCLUDES(grants_->mutex);

  const TabletId tablet_id_;
  const TabletServerId leader_uuid_;
  const int64_t term_;
  const std::weak_ptr<RaftConsensus> consensus_;
  const std::shared_ptr<DormantGrants> grants_;
  CoarseTimePoint added_time_;
  // Seq no of the heartbeat that confirmed this tablet, 0 while not confirmed yet. Written under
  // both DormantFollowerSide::mutex_ and grants_->mutex, read under either.
  int64_t confirmed_seq_no_ = 0;
  // A tablet is deactivated before the grant of any heartbeat that the leader sent after it removed
  // the tablet is published. Deactivation keeps the last grant the tablet may use.
  bool active_ GUARDED_BY(grants_->mutex) = true;
  std::optional<DormantGrant> last_grant_ GUARDED_BY(grants_->mutex);
  HybridTime safe_time_ GUARDED_BY(grants_->mutex);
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

// A tablet this server leads, dormant toward one follower.
struct DormantLeaderTablet {
  int64_t term;
  // Voters of a majority, the leader included.
  size_t majority_size;
  std::weak_ptr<RaftConsensus> consensus;
  // The first heartbeat toward the follower that carries the tablet. Set by AddTablet.
  int64_t first_seq_no = 0;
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

 private:
  using Tablet = DormantLeaderTablet;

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
    // Ordered by id, as the follower's set, for the check of the tablets it confirmed.
    std::map<TabletId, Tablet> tablets;
    // Changes of tablets since the last acked heartbeat.
    std::deque<Change> changes;
    int64_t session = 0;
    int64_t version = 0;
    int64_t last_seq_no = 0;
    bool in_flight = false;
    int64_t acked_seq_no = 0;
    // The last heartbeat whose leases every tablet's queue recorded, and its hybrid time lease.
    int64_t lease_acked_seq_no = 0;
    MicrosTime acked_ht_lease = 0;
    int64_t instance_seqno = -1;
    // Start of the current run of failed heartbeats, max() if the last one succeeded.
    CoarseTimePoint failing_since = CoarseTimePoint::max();

    void AddChange(const TabletId& tablet_id, int64_t term, DormantAdded added);
    // Erases the tablet and queues its removal.
    Tablet EraseTablet(std::map<TabletId, Tablet>::iterator it);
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

  // Sets the follower safe time of the call, prepared under mutex_. Reads the queues of the tablets
  // the follower's acks do not cover, so takes no lock.
  void SetSafeTime(HeartbeatCall& call) const;
  void HeartbeatDone(const HeartbeatCallPtr& call);
  // Also updates the clock from a successful response.
  Status ResponseStatus(const HeartbeatCall& call);
  bool ShouldWakeAllUnlocked(
      const HeartbeatCall& call, const Status& status, FollowerServer& server) REQUIRES(mutex_);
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

// Tablets this server follows that are dormant toward their leader. Handles NodeHeartbeat: pushes
// what needs no consensus lock into each tablet and publishes the rest as a grant they pull.
//
// Lock order: replica state lock, then mutex_, then DormantGrants::mutex, then the MVCC and log
// locks that a push takes.
class DormantFollowerSide {
 public:
  explicit DormantFollowerSide(const DormantLocalServer& local);

  // The tablet becomes dormant once a NodeHeartbeat from the leader confirms it. safe_time is the
  // last one the tablet got from its leader.
  DormantFollowerTabletPtr AddTablet(
      const TabletServerId& leader_uuid, const TabletId& tablet_id, int64_t term,
      std::weak_ptr<RaftConsensus> consensus, HybridTime safe_time);

  // Removes the tablet and returns the last grant it may use. A confirmed tablet is reported to the
  // leader for waking.
  std::optional<DormantGrant> RemoveTablet(DormantFollowerTablet& tablet);

  // Refused before DormantRaftManager::Start and on an unsupported manager.
  Result<NodeHeartbeatResponsePB> HandleNodeHeartbeat(const NodeHeartbeatRequestPB& req);

  // Confirmed dormant tablets.
  size_t NumTablets() const;

 private:
  // State toward one leader server.
  struct LeaderServer {
    int64_t instance_seqno = -1;
    int64_t session = 0;
    int64_t last_seq_no = 0;
    std::shared_ptr<DormantGrants> grants = std::make_shared<DormantGrants>();
    // Ordered by id, as the leader's set, for the check of the confirmed tablets.
    std::map<TabletId, DormantFollowerTabletPtr> tablets;
    // Tablets reported for waking, with the seq no of the heartbeat that first reported them.
    std::unordered_map<TabletId, int64_t> pending_wakes;

    // Erases the tablet and deactivates it.
    void EraseTablet(std::map<TabletId, DormantFollowerTabletPtr>::iterator it);
  };

  using TabletList = std::vector<DormantFollowerTabletPtr>;

  Result<int64_t> LocalInstanceSeqno() const;
  // Applies the request's changes, publishes its grant and returns the confirmed tablets.
  Result<TabletList> ApplyRequest(const NodeHeartbeatRequestPB& req);
  // Drops the tablets the leader confirmed, which it no longer has dormant.
  static void ResetUnlocked(LeaderServer& server);
  void ApplyChangesUnlocked(const NodeHeartbeatRequestPB& req, LeaderServer& server)
      REQUIRES(mutex_);
  // Reports every confirmed tablet for waking.
  static void WakeAllUnlocked(const NodeHeartbeatRequestPB& req, LeaderServer& server);
  // Also drops tablets left unconfirmed for too long.
  TabletList CollectConfirmedUnlocked(LeaderServer& server) REQUIRES(mutex_);
  // Returns the tablets that are gone.
  TabletList PushHeartbeat(const NodeHeartbeatRequestPB& req, const TabletList& confirmed);
  void ReportWakes(
      const NodeHeartbeatRequestPB& req, const TabletList& gone, NodeHeartbeatResponsePB* resp);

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
