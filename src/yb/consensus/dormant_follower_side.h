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

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <vector>

#include "yb/common/entity_ids_types.h"
#include "yb/common/hybrid_time.h"

#include "yb/consensus/consensus_fwd.h"

#include "yb/gutil/thread_annotations.h"

#include "yb/util/monotime.h"
#include "yb/util/physical_time.h"
#include "yb/util/status_fwd.h"

namespace yb::consensus {

struct DormantLocalServer;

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

} // namespace yb::consensus
