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

#include "yb/consensus/dormant_follower_side.h"

#include "yb/consensus/consensus.pb.h"
#include "yb/consensus/dormant_raft.h"
#include "yb/consensus/raft_consensus.h"

#include "yb/util/flags.h"
#include "yb/util/logging.h"
#include "yb/util/status_format.h"

using namespace std::literals;

DEFINE_test_flag(bool, dormant_raft_reject_node_heartbeats, false,
    "Whether the follower rejects every NodeHeartbeat before applying it.");

DEFINE_test_flag(int32, dormant_raft_delay_node_heartbeats_ms, 0,
    "How long the follower sleeps before it applies a NodeHeartbeat.");

DECLARE_int32(raft_heartbeat_interval_ms);

namespace yb::consensus {

namespace {

// A follower drops a tablet that the leader did not confirm in this many heartbeat intervals.
constexpr int kUnconfirmedTabletIntervals = 10;

} // namespace

DormantFollowerTablet::DormantFollowerTablet(
    TabletId tablet_id, TabletServerId leader_uuid, int64_t term,
    std::weak_ptr<RaftConsensus> consensus, std::shared_ptr<DormantGrants> grants,
    HybridTime safe_time)
    : tablet_id_(std::move(tablet_id)),
      leader_uuid_(std::move(leader_uuid)),
      term_(term),
      consensus_(std::move(consensus)),
      grants_(std::move(grants)),
      added_time_(CoarseMonoClock::Now()),
      safe_time_(safe_time) {}

std::optional<DormantGrant> DormantFollowerTablet::Grant() const {
  std::lock_guard lock(grants_->mutex);
  return GrantUnlocked();
}

std::optional<DormantGrant> DormantFollowerTablet::GrantUnlocked() const {
  if (!active_) {
    return last_grant_;
  }
  // A grant published before the confirmation belongs to a heartbeat that the leader sent before it
  // had this tablet dormant.
  if (!confirmed_seq_no_ || grants_->last.seq_no < confirmed_seq_no_) {
    return std::nullopt;
  }
  return grants_->last;
}

std::optional<DormantGrant> DormantFollowerTablet::Deactivate() {
  std::lock_guard lock(grants_->mutex);
  if (active_) {
    last_grant_ = GrantUnlocked();
    active_ = false;
  }
  return last_grant_;
}

bool DormantFollowerTablet::Push(DormantHeartbeat heartbeat) {
  // Under the mutex, so that nothing is pushed into a tablet that left, which it does before it
  // shuts down.
  std::lock_guard lock(grants_->mutex);
  if (!active_) {
    // The tablet left and reported itself.
    return true;
  }
  auto consensus = consensus_.lock();
  if (!consensus) {
    return false;
  }
  if (heartbeat.safe_time && heartbeat.safe_time > safe_time_) {
    safe_time_ = heartbeat.safe_time;
  } else {
    heartbeat.safe_time = HybridTime::kInvalid;
  }
  consensus->DormantLeaderHeartbeat(heartbeat);
  return true;
}

DormantFollowerSide::DormantFollowerSide(const DormantLocalServer& local) : local_(local) {}

void DormantFollowerSide::LeaderServer::EraseTablet(
    std::map<TabletId, DormantFollowerTabletPtr>::iterator it) {
  it->second->Deactivate();
  tablets.erase(it);
}

DormantFollowerTabletPtr DormantFollowerSide::AddTablet(
    const TabletServerId& leader_uuid, const TabletId& tablet_id, int64_t term,
    std::weak_ptr<RaftConsensus> consensus, HybridTime safe_time) {
  std::lock_guard lock(mutex_);
  auto& server = leaders_[leader_uuid];
  auto tablet = std::make_shared<DormantFollowerTablet>(
      tablet_id, leader_uuid, term, std::move(consensus), server.grants, safe_time);
  auto it = server.tablets.find(tablet_id);
  if (it != server.tablets.end()) {
    server.EraseTablet(it);
  }
  server.tablets.emplace(tablet_id, tablet);
  return tablet;
}

std::optional<DormantGrant> DormantFollowerSide::RemoveTablet(DormantFollowerTablet& tablet) {
  std::lock_guard lock(mutex_);
  auto server_it = leaders_.find(tablet.leader_uuid());
  if (server_it != leaders_.end()) {
    auto& server = server_it->second;
    auto it = server.tablets.find(tablet.tablet_id());
    if (it != server.tablets.end() && it->second.get() == &tablet) {
      if (tablet.confirmed_seq_no_) {
        // The leader acks leases for every tablet in its heartbeat that the response does not list.
        server.pending_wakes.try_emplace(tablet.tablet_id(), server.last_seq_no + 1);
      }
      server.EraseTablet(it);
    }
  }
  // Under mutex_: the next heartbeat lists the tablet, so its grant must not reach the tablet.
  return tablet.Deactivate();
}

Result<NodeHeartbeatResponsePB> DormantFollowerSide::HandleNodeHeartbeat(
    const NodeHeartbeatRequestPB& req) {
  auto local_instance_seqno = VERIFY_RESULT(LocalInstanceSeqno());
  SCHECK(!FLAGS_TEST_dormant_raft_reject_node_heartbeats, ServiceUnavailable, "Rejected by test");
  if (PREDICT_FALSE(FLAGS_TEST_dormant_raft_delay_node_heartbeats_ms > 0)) {
    SleepFor(FLAGS_TEST_dormant_raft_delay_node_heartbeats_ms * 1ms);
  }
  local_.clock->Update(HybridTime::FromPB(req.propagated_hybrid_time()));

  auto confirmed = VERIFY_RESULT(ApplyRequest(req));
  auto gone = PushHeartbeat(req, confirmed);
  NodeHeartbeatResponsePB resp;
  resp.set_responder_uuid(local_.uuid);
  resp.set_responder_instance_seqno(local_instance_seqno);
  ReportWakes(req, gone, &resp);
  resp.set_propagated_hybrid_time(local_.clock->Now().ToPB());
  return resp;
}

Result<int64_t> DormantFollowerSide::LocalInstanceSeqno() const {
  if (!local_.supported()) {
    return STATUS(NotSupported, "Dormant tablets are not supported");
  }
  auto result = local_.instance_seqno.load(std::memory_order_acquire);
  if (result < 0) {
    return STATUS(ServiceUnavailable, "Not started");
  }
  return result;
}

Result<DormantFollowerSide::TabletList> DormantFollowerSide::ApplyRequest(
    const NodeHeartbeatRequestPB& req) {
  std::lock_guard lock(mutex_);
  auto& server = leaders_[req.caller_uuid()];
  if (server.instance_seqno != req.caller_instance_seqno()) {
    // The leader restarted: the tablets it confirmed are no longer led by it.
    ResetUnlocked(server);
    server.instance_seqno = req.caller_instance_seqno();
    server.session = req.session();
    server.last_seq_no = 0;
    // Seq nos start over: a grant of the old instance must not pass for a newer one.
    std::lock_guard grants_lock(server.grants->mutex);
    server.grants->last = DormantGrant();
  }
  if (req.seq_no() <= server.last_seq_no) {
    return STATUS_FORMAT(
        IllegalState, "Stale node heartbeat $0, last $1", req.seq_no(), server.last_seq_no);
  }
  server.last_seq_no = req.seq_no();
  // After the seq no check: seq nos keep growing across sessions, so a late request of an older
  // session is rejected as stale.
  if (server.session != req.session()) {
    ResetUnlocked(server);
    server.session = req.session();
  }
  std::erase_if(server.pending_wakes, [&req](const auto& entry) {
    return entry.second <= req.acked_seq_no();
  });
  ApplyChangesUnlocked(req, server);
  if (!local_.enabled()) {
    WakeAllUnlocked(req, server);
  }
  auto result = CollectConfirmedUnlocked(server);
  // After the changes: a tablet the leader removed before sending this heartbeat is deactivated
  // before it could see this grant.
  std::lock_guard grants_lock(server.grants->mutex);
  server.grants->last = DormantGrant {
    .seq_no = req.seq_no(),
    .received_at = MonoTime::Now(),
    .lease_expiration = CoarseMonoClock::Now() + req.leader_lease_duration_ms() * 1ms,
    .ht_lease_expiration = req.ht_lease_expiration(),
  };
  return result;
}

void DormantFollowerSide::ResetUnlocked(LeaderServer& server) {
  // Unconfirmed entries belong to dormant requests the leader has yet to confirm.
  for (auto it = server.tablets.begin(); it != server.tablets.end();) {
    auto next = std::next(it);
    if (it->second->confirmed_seq_no_) {
      server.EraseTablet(it);
    }
    it = next;
  }
  server.pending_wakes.clear();
}

void DormantFollowerSide::WakeAllUnlocked(const NodeHeartbeatRequestPB& req, LeaderServer& server) {
  for (auto it = server.tablets.begin(); it != server.tablets.end();) {
    auto next = std::next(it);
    if (it->second->confirmed_seq_no_) {
      server.pending_wakes.try_emplace(it->first, req.seq_no());
      server.EraseTablet(it);
    }
    it = next;
  }
}

void DormantFollowerSide::ApplyChangesUnlocked(
    const NodeHeartbeatRequestPB& req, LeaderServer& server) {
  for (const auto& change : req.changes()) {
    auto it = server.tablets.find(change.tablet_id());
    if (change.added()) {
      if (it != server.tablets.end() && it->second->term() == change.term()) {
        auto& tablet = *it->second;
        if (!tablet.confirmed_seq_no_) {
          std::lock_guard grants_lock(server.grants->mutex);
          tablet.confirmed_seq_no_ = req.seq_no();
        }
        // The leader removed the reported entry before it added this one.
        server.pending_wakes.erase(change.tablet_id());
      } else {
        server.pending_wakes.try_emplace(change.tablet_id(), req.seq_no());
      }
    } else if (it != server.tablets.end() && it->second->confirmed_seq_no_ &&
               it->second->term() == change.term()) {
      // An unconfirmed entry, or one of another term, belongs to a newer dormant request.
      server.EraseTablet(it);
    }
  }
}

DormantFollowerSide::TabletList DormantFollowerSide::CollectConfirmedUnlocked(
    LeaderServer& server) {
  TabletList result;
  auto unconfirmed_deadline = CoarseMonoClock::Now() -
                              FLAGS_raft_heartbeat_interval_ms * 1ms * kUnconfirmedTabletIntervals;
  for (auto it = server.tablets.begin(); it != server.tablets.end();) {
    auto next = std::next(it);
    if (it->second->confirmed_seq_no_) {
      result.push_back(it->second);
    } else if (it->second->added_time_ < unconfirmed_deadline) {
      server.EraseTablet(it);
    }
    it = next;
  }
  return result;
}

DormantFollowerSide::TabletList DormantFollowerSide::PushHeartbeat(
    const NodeHeartbeatRequestPB& req, const TabletList& confirmed) {
  DormantHeartbeat heartbeat {
    .leader_time = HybridTime::FromPB(req.propagated_hybrid_time()),
    .received_time_ms = local_.clock->Now().GetPhysicalValueMillis(),
    .safe_time = HybridTime::FromPB(req.propagated_safe_time()),
  };
  TabletList gone;
  for (const auto& tablet : confirmed) {
    if (!tablet->Push(heartbeat)) {
      gone.push_back(tablet);
    }
  }
  return gone;
}

void DormantFollowerSide::ReportWakes(
    const NodeHeartbeatRequestPB& req, const TabletList& gone, NodeHeartbeatResponsePB* resp) {
  std::lock_guard lock(mutex_);
  auto& server = leaders_[req.caller_uuid()];
  for (const auto& tablet : gone) {
    auto it = server.tablets.find(tablet->tablet_id());
    // A concurrent heartbeat could have replaced the entry.
    if (it != server.tablets.end() && it->second == tablet) {
      server.EraseTablet(it);
    }
    server.pending_wakes.try_emplace(tablet->tablet_id(), req.seq_no());
  }
  for (const auto& [tablet_id, seq_no] : server.pending_wakes) {
    resp->add_wake_tablet_ids(tablet_id);
  }
  // In one critical section with the wake list: a tablet that leaves moves from one to the other.
  // A newer heartbeat could have changed the set since this one was applied.
  if (server.last_seq_no == req.seq_no()) {
    // Recomputed from the map, rather than kept per change, to also check that bookkeeping.
    uint64_t num_confirmed = 0;
    uint64_t hash = 0;
    for (const auto& [tablet_id, tablet] : server.tablets) {
      if (tablet->confirmed_seq_no_) {
        ++num_confirmed;
        hash = CombineDormantTabletHash(hash, tablet_id, tablet->term());
      }
    }
    resp->set_num_confirmed_tablets(num_confirmed);
    resp->set_confirmed_tablets_hash(hash);
  }
}

size_t DormantFollowerSide::NumTablets() const {
  std::lock_guard lock(mutex_);
  size_t result = 0;
  for (const auto& [uuid, server] : leaders_) {
    for (const auto& [tablet_id, tablet] : server.tablets) {
      result += tablet->confirmed_seq_no_ != 0;
    }
  }
  return result;
}

} // namespace yb::consensus
