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

#include "yb/consensus/dormant_leader_side.h"

#include <deque>
#include <limits>
#include <map>
#include <unordered_set>
#include <vector>

#include "yb/common/wire_protocol.h"

#include "yb/consensus/consensus.pb.h"
#include "yb/consensus/consensus.proxy.h"
#include "yb/consensus/consensus_meta.h"
#include "yb/consensus/dormant_raft.h"
#include "yb/consensus/raft_consensus.h"

#include "yb/rpc/messenger.h"
#include "yb/rpc/periodic.h"
#include "yb/rpc/rpc_controller.h"
#include "yb/rpc/scheduler.h"

#include "yb/util/flags.h"
#include "yb/util/logging.h"
#include "yb/util/net/net_util.h"
#include "yb/util/physical_time.h"
#include "yb/util/random_util.h"
#include "yb/util/status_format.h"

using namespace std::literals;

DEFINE_test_flag(double, dormant_raft_drop_response_probability, 0.0,
    "Probability that the leader drops a NodeHeartbeat response the follower sent. Never drops "
    "two in a row, which would wake the tablets.");

DEFINE_test_flag(int32, dormant_raft_min_reenter_backoff_ms, 5000,
    "Back-off before tablets enter dormancy toward a follower again, after node heartbeats to it "
    "failed. Doubles up to 12 times this while such wakes recur.");

namespace yb::consensus {

namespace {

struct Change {
  int64_t version;
  TabletId tablet_id;
  int64_t term;
  DormantAdded added;
};

// From the preparation of the leases in force. The retry of a lost response is in flight 1.5
// periods after it, at least half a period earlier (see the design doc).
CoarseDuration WakeDelay() {
  return DormantFailureHorizon() / 2;
}

} // namespace

struct DormantLeaderSide::FollowerServer {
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
  // Every tablet in the set holds leases from the follower that run from this time: the
  // preparation of the last acked heartbeat that carried all of them, or the entering
  // UpdateConsensus of a tablet added since.
  CoarseTimePoint lease_sent_at;
  // The highest first_seq_no of a tablet added: an ack of a heartbeat at or above it covers the
  // whole set.
  int64_t newest_first_seq_no = 0;
  // After a wake caused by failed heartbeats or a mismatch, no tablet enters before
  // reenter_after. The back-off doubles while such wakes recur.
  CoarseDuration reenter_backoff{};
  CoarseTimePoint reenter_after;
  // The last heartbeat failed. Failures arrive once a period, so the wake is checked at its time.
  bool failing = false;
  rpc::ScheduledTaskTracker wake_check;
  // Sends a heartbeat that carries tablets added since the last one, half a period after the last
  // heartbeat instead of a period.
  rpc::ScheduledTaskTracker send_added;
  bool send_added_pending = false;
  CoarseTimePoint last_sent_at;
  bool dropped_last_response = false; // Test only.

  void AddChange(const TabletId& tablet_id, int64_t term, DormantAdded added);
  // Erases the tablet and queues its removal.
  Tablet EraseTablet(std::map<TabletId, Tablet>::iterator it);
  // Erases every tablet and starts a new session instead of queuing removals, which only a
  // follower that comes back could ack. Nothing is sent until a tablet enters again.
  void Reset(TabletList* erased);
};

struct DormantLeaderSide::HeartbeatCall {
  TabletServerId follower_uuid;
  std::shared_ptr<ConsensusServiceProxy> proxy;
  int64_t seq_no;
  int64_t version;
  CoarseTimePoint sent_at;
  CoarseTimePoint lease_expiration;
  MicrosTime ht_lease_expiration;
  HybridTime now;
  std::vector<std::pair<TabletId, Tablet>> tablets;
  // The lease the follower's acks cover, and the tablets they do not cover.
  MicrosTime acked_ht_lease = std::numeric_limits<MicrosTime>::max();
  std::vector<size_t> uncovered_tablets;
  NodeHeartbeatRequestPB req;
  NodeHeartbeatResponsePB resp;
  rpc::RpcController controller;
  // Shutdown waits until every call is destroyed.
  ScopedOperation operation;
};

DormantLeaderSide::DormantLeaderSide(const DormantLocalServer& local) : local_(local) {}

DormantLeaderSide::~DormantLeaderSide() {
  std::lock_guard lock(mutex_);
  LOG_IF(DFATAL, timer_ && !shutdown_) << "Shutdown was not invoked";
}

void DormantLeaderSide::Start() {
  rpc::PeriodicTimer::Options options;
  // One timer serves every follower, so there is nothing to spread out, and jitter would lengthen
  // the gap between heartbeats that the wake time must cover.
  options.jitter_pct = 0;
  timer_ = rpc::PeriodicTimer::Create(
      local_.messenger, [this] { SendHeartbeats(); }, NodeHeartbeatPeriod(), options);
  timer_->Start();
}

void DormantLeaderSide::Shutdown() {
  {
    std::lock_guard lock(mutex_);
    if (std::exchange(shutdown_, true)) {
      return;
    }
  }
  if (timer_) {
    timer_->Stop();
  }
  running_calls_.Shutdown();
  // No server is added after shutdown_ is set and the calls are done.
  std::vector<rpc::ScheduledTaskTracker*> trackers;
  {
    std::lock_guard lock(mutex_);
    for (auto& [follower_uuid, server] : followers_) {
      trackers.push_back(&server.wake_check);
      trackers.push_back(&server.send_added);
    }
  }
  for (auto* tracker : trackers) {
    tracker->StartShutdown();
  }
  for (auto* tracker : trackers) {
    tracker->CompleteShutdown();
  }
}

void DormantLeaderSide::FollowerServer::AddChange(
    const TabletId& tablet_id, int64_t term, DormantAdded added) {
  changes.push_back(Change {
    .version = ++version,
    .tablet_id = tablet_id,
    .term = term,
    .added = added,
  });
}

DormantLeaderSide::Tablet DormantLeaderSide::FollowerServer::EraseTablet(
    std::map<TabletId, Tablet>::iterator it) {
  AddChange(it->first, it->second.term, DormantAdded::kFalse);
  auto result = std::move(it->second);
  tablets.erase(it);
  return result;
}

void DormantLeaderSide::FollowerServer::Reset(TabletList* erased) {
  erased->insert(erased->end(), std::make_move_iterator(tablets.begin()),
                 std::make_move_iterator(tablets.end()));
  tablets.clear();
  changes.clear();
  ++session;
}

void DormantLeaderSide::WakeTablets(
    const TabletServerId& follower_uuid, const TabletList& tablets) {
  for (const auto& [tablet_id, tablet] : tablets) {
    if (auto consensus = tablet.consensus.lock()) {
      consensus->WakeDormantPeer(follower_uuid);
    }
  }
}

bool DormantLeaderSide::AddTablet(
    const RaftPeerPB& follower, const TabletId& tablet_id, DormantLeaderTablet tablet) {
  std::lock_guard lock(mutex_);
  if (shutdown_) {
    return false;
  }
  auto [it, inserted] = followers_.try_emplace(follower.permanent_uuid());
  auto& server = it->second;
  if (inserted) {
    server.wake_check.Bind(&local_.messenger->scheduler());
    server.send_added.Bind(&local_.messenger->scheduler());
  }
  auto now = CoarseMonoClock::Now();
  if (now < server.reenter_after) {
    return false;
  }
  // The tablet's leases run from its last acked UpdateConsensus until an acked heartbeat carries
  // it.
  if (server.tablets.empty()) {
    server.lease_sent_at = tablet.lease_sent_at;
    server.failing = false;
  } else {
    server.lease_sent_at = std::min(server.lease_sent_at, tablet.lease_sent_at);
  }
  auto host_port = HostPortFromPB(DesiredHostPort(follower, local_.cloud_info));
  // The follower may have come back with the same uuid at another address.
  if (!server.proxy || server.proxy_host_port != host_port) {
    server.proxy = std::make_shared<ConsensusServiceProxy>(local_.proxy_cache, host_port);
    server.proxy_host_port = std::move(host_port);
  }
  tablet.first_seq_no = server.last_seq_no + 1;
  server.newest_first_seq_no = tablet.first_seq_no;
  ScheduleSendAddedUnlocked(follower.permanent_uuid(), server);
  auto term = tablet.term;
  server.tablets[tablet_id] = std::move(tablet);
  server.AddChange(tablet_id, term, DormantAdded::kTrue);
  return true;
}

void DormantLeaderSide::RemoveTablet(
    const TabletServerId& follower_uuid, const TabletId& tablet_id) {
  std::lock_guard lock(mutex_);
  auto server_it = followers_.find(follower_uuid);
  if (server_it == followers_.end()) {
    return;
  }
  auto& server = server_it->second;
  auto it = server.tablets.find(tablet_id);
  if (it != server.tablets.end()) {
    server.EraseTablet(it);
  }
}

void DormantLeaderSide::SendHeartbeats(const TabletServerId* follower_uuid) {
  // PeriodicTimer::Stop does not wait for a running callback; Shutdown waits for this operation.
  ScopedOperation operation;
  {
    std::lock_guard lock(mutex_);
    if (shutdown_) {
      return;
    }
    operation = ScopedOperation(running_calls_);
  }
  if (!local_.enabled()) {
    WakeAll();
  }
  for (auto& call : PrepareHeartbeats(follower_uuid)) {
    auto to_wake = SetSafeTime(*call);
    auto follower_uuid = call->follower_uuid;
    call->controller.set_timeout(NodeHeartbeatTimeout());
    call->controller.set_invoke_callback_mode(rpc::InvokeCallbackMode::kThreadPoolHigh);
    call->proxy->NodeHeartbeatAsync(
        call->req, &call->resp, &call->controller, [this, call] { HeartbeatDone(call); });
    for (const auto& consensus : to_wake) {
      consensus->WakeDormantPeer(follower_uuid);
    }
  }
}

void DormantLeaderSide::WakeAll() {
  std::vector<std::pair<TabletServerId, TabletList>> to_wake;
  {
    std::lock_guard lock(mutex_);
    for (auto& [follower_uuid, server] : followers_) {
      if (!server.tablets.empty() || !server.changes.empty()) {
        server.Reset(&to_wake.emplace_back(follower_uuid, TabletList()).second);
      }
    }
  }
  for (const auto& [follower_uuid, tablets] : to_wake) {
    WakeTablets(follower_uuid, tablets);
  }
}

std::vector<DormantLeaderSide::HeartbeatCallPtr> DormantLeaderSide::PrepareHeartbeats(
    const TabletServerId* only_follower_uuid) {
  std::vector<HeartbeatCallPtr> calls;
  std::lock_guard lock(mutex_);
  if (shutdown_) {
    return calls;
  }
  // Taken first: both leases run from a later time.
  auto sent_at = CoarseMonoClock::Now();
  // Read under mutex_: a tablet leaves the set before its next op gets a hybrid time, so every op
  // of a tablet in this snapshot gets a hybrid time above leases.now.
  auto now = local_.clock->Now();
  Leases leases {
    .sent_at = sent_at,
    .now = now,
    .lease = NewLeaderLeaseRequest(now.GetPhysicalValueMicros()),
  };
  for (auto& [follower_uuid, server] : followers_) {
    if (only_follower_uuid && follower_uuid != *only_follower_uuid) {
      continue;
    }
    server.send_added_pending = false;
    if (server.in_flight || (server.tablets.empty() && server.changes.empty())) {
      continue;
    }
    calls.push_back(PrepareHeartbeatUnlocked(follower_uuid, server, leases));
  }
  return calls;
}

DormantLeaderSide::HeartbeatCallPtr DormantLeaderSide::PrepareHeartbeatUnlocked(
    const TabletServerId& follower_uuid, FollowerServer& server, const Leases& leases) {
  auto call = std::make_shared<HeartbeatCall>();
  // Under mutex_ after the shutdown_ check, so that Shutdown waits for this call.
  call->operation = ScopedOperation(running_calls_);
  call->follower_uuid = follower_uuid;
  call->proxy = server.proxy;
  call->seq_no = ++server.last_seq_no;
  call->version = server.version;
  call->sent_at = leases.sent_at;
  server.last_sent_at = leases.sent_at;
  call->lease_expiration = leases.lease.expiration;
  call->ht_lease_expiration = leases.lease.ht_expiration;
  call->now = leases.now;
  call->tablets.assign(server.tablets.begin(), server.tablets.end());
  for (size_t i = 0; i != call->tablets.size(); ++i) {
    const auto& tablet = call->tablets[i].second;
    if (tablet.majority_size <= 2 && tablet.first_seq_no <= server.lease_acked_seq_no) {
      call->acked_ht_lease = std::min(call->acked_ht_lease, server.acked_ht_lease);
    } else {
      call->uncovered_tablets.push_back(i);
    }
  }

  auto& req = call->req;
  req.set_dest_uuid(follower_uuid);
  req.set_caller_uuid(local_.uuid);
  req.set_caller_instance_seqno(local_.instance_seqno.load(std::memory_order_acquire));
  req.set_seq_no(call->seq_no);
  req.set_session(server.session);
  req.set_leader_lease_duration_ms(leases.lease.duration_ms);
  req.set_ht_lease_expiration(leases.lease.ht_expiration);
  req.set_propagated_hybrid_time(leases.now.ToPB());
  req.set_acked_seq_no(server.acked_seq_no);
  for (const auto& change : server.changes) {
    auto& out = *req.add_changes();
    out.set_tablet_id(change.tablet_id);
    out.set_term(change.term);
    out.set_added(change.added.get());
  }
  server.in_flight = true;
  return call;
}

std::vector<std::shared_ptr<RaftConsensus>> DormantLeaderSide::SetSafeTime(
    HeartbeatCall& call) const {
  std::vector<std::shared_ptr<RaftConsensus>> lease_less;
  if (!local_.propagate_safe_time() || call.tablets.empty()) {
    return lease_less;
  }
  const bool ht_leases_enabled = FLAGS_ht_lease_duration_ms != 0;
  auto ht_lease = call.acked_ht_lease;
  for (auto i : call.uncovered_tablets) {
    const auto& tablet = call.tablets[i].second;
    auto consensus = tablet.consensus.lock();
    auto tablet_ht_lease = consensus ? consensus->MajorityHtLeaseFromQueue(tablet.term)
                                     : PhysicalComponentLease::NoneValue();
    // Such a tablet, e.g. one whose other followers are down, would hold back the safe time of
    // every heartbeat to this follower. Woken, it bounds only its own.
    if (ht_leases_enabled && consensus &&
        tablet_ht_lease <= call.now.GetPhysicalValueMicros()) {
      lease_less.push_back(std::move(consensus));
    }
    ht_lease = std::min(ht_lease, tablet_ht_lease);
  }
  if (!ht_leases_enabled) {
    ht_lease = kMaxHybridTimePhysicalMicros;
  }
  if (ht_lease != PhysicalComponentLease::NoneValue()) {
    auto safe_time = std::min(call.now, HybridTime::FromMicros(ht_lease).Decremented());
    call.req.set_propagated_safe_time(safe_time.ToPB());
  }
  return lease_less;
}

Status DormantLeaderSide::ResponseStatus(const HeartbeatCall& call) {
  RETURN_NOT_OK(call.controller.status());
  if (call.resp.has_error()) {
    return StatusFromPB(call.resp.error().status());
  }
  local_.clock->Update(HybridTime::FromPB(call.resp.propagated_hybrid_time()));
  return Status::OK();
}

void DormantLeaderSide::HeartbeatDone(const HeartbeatCallPtr& call) {
  auto status = ResponseStatus(*call);
  TabletList to_wake;
  TabletList to_ack;
  bool acked = false;
  bool retry = false;
  {
    std::lock_guard lock(mutex_);
    auto& server = followers_[call->follower_uuid];
    server.in_flight = false;
    auto was_failing = server.failing;
    if (PREDICT_FALSE(FLAGS_TEST_dormant_raft_drop_response_probability > 0)) {
      if (status.ok() && !server.dropped_last_response &&
          RandomActWithProbability(FLAGS_TEST_dormant_raft_drop_response_probability)) {
        status = STATUS(NetworkError, "Response dropped by test");
        server.dropped_last_response = true;
      } else {
        server.dropped_last_response = false;
      }
    }
    auto wake_all = ShouldWakeAllUnlocked(*call, status, server);
    // Retry the first failure in a row at once instead of at the next period, so that the retry
    // of a lost response is done or in flight at the wake time. Not after a failure, so a
    // rejecting follower does not make this spin.
    retry = !wake_all && !status.ok() && !was_failing;
    if (!wake_all && !retry && server.newest_first_seq_no > server.last_seq_no) {
      ScheduleSendAddedUnlocked(call->follower_uuid, server);
    }
    if (wake_all) {
      YB_LOG_EVERY_N_SECS(INFO, 10)
          << "Waking " << server.tablets.size() << " dormant tablets toward "
          << call->follower_uuid << ": "
          << (status.ok() ? "follower restarted"s : AsString(status));
      if (status.ok()) {
        server.Reset(&to_wake);
      } else {
        ResetWithBackoff(server, &to_wake);
      }
    } else if (status.ok()) {
      ProcessAckUnlocked(*call, server, &to_wake, &to_ack);
      if (ConfirmedTabletsMatch(*call, to_ack)) {
        acked = true;
        if (call->seq_no >= server.newest_first_seq_no) {
          server.lease_sent_at = std::max(server.lease_sent_at, call->sent_at);
        }
      } else {
        // Waking every tablet brings both sides back to empty sets.
        to_ack.clear();
        ResetWithBackoff(server, &to_wake);
      }
    }
  }

  WakeTablets(call->follower_uuid, to_wake);
  if (retry) {
    SendHeartbeats(&call->follower_uuid);
  }
  for (const auto& [tablet_id, tablet] : to_ack) {
    if (auto consensus = tablet.consensus.lock()) {
      consensus->DormantPeerAcked(
          call->follower_uuid, tablet.term, call->lease_expiration, call->ht_lease_expiration);
    }
  }
  if (acked) {
    // After the queues recorded it: a leader that steps down reports the leases in its queue, which
    // must cover every safe time the followers got.
    std::lock_guard lock(mutex_);
    auto& server = followers_[call->follower_uuid];
    if (call->seq_no > server.lease_acked_seq_no) {
      server.lease_acked_seq_no = call->seq_no;
      server.acked_ht_lease = call->ht_lease_expiration;
    }
  }
}

bool DormantLeaderSide::ShouldWakeAllUnlocked(
    const HeartbeatCall& call, const Status& status, FollowerServer& server) {
  auto now = CoarseMonoClock::Now();
  if (!status.ok()) {
    // The follower may have processed the request; its unacked changes and wake reports are resent.
    server.failing = true;
    auto wake_time = WakeTime(server);
    if (now >= wake_time) {
      return true;
    }
    server.wake_check.Schedule([this, follower_uuid = call.follower_uuid](const Status& status) {
      if (status.ok()) {
        WakeIfFailing(follower_uuid);
      }
    }, wake_time - now);
    return false;
  }
  server.failing = false;
  if (server.reenter_backoff != CoarseDuration::zero() &&
      now >= server.reenter_after + server.reenter_backoff) {
    server.reenter_backoff = CoarseDuration::zero();
  }
  if (server.instance_seqno == call.resp.responder_instance_seqno()) {
    return false;
  }
  // A restarted follower lost its dormant tablets.
  auto restarted = server.instance_seqno != -1;
  server.instance_seqno = call.resp.responder_instance_seqno();
  server.acked_seq_no = 0;
  return restarted;
}

void DormantLeaderSide::ScheduleSendAddedUnlocked(
    const TabletServerId& follower_uuid, FollowerServer& server) {
  // An added tablet's lease runs from before it entered, so a period's wait would eat the slack
  // that lets a lost response be retried before the wake. Half a period after the last heartbeat
  // keeps it while tablets that enter together share heartbeats: each walks the whole set.
  // A call in flight schedules it when done.
  if (server.in_flight || server.send_added_pending) {
    return;
  }
  server.send_added_pending = true;
  auto delay = std::max<CoarseDuration>(
      server.last_sent_at + NodeHeartbeatPeriod() / 2 - CoarseMonoClock::Now(),
      CoarseDuration::zero());
  server.send_added.Schedule([this, follower_uuid](const Status& status) {
    if (status.ok()) {
      SendHeartbeats(&follower_uuid);
    }
  }, delay);
}

CoarseTimePoint DormantLeaderSide::WakeTime(const FollowerServer& server) {
  // Leaves the per-tablet heartbeats half the horizon to renew the leases, and to reach the
  // follower before its election timers, which run from its last grant.
  return server.lease_sent_at + WakeDelay();
}

void DormantLeaderSide::WakeIfFailing(const TabletServerId& follower_uuid) {
  TabletList to_wake;
  {
    std::lock_guard lock(mutex_);
    if (shutdown_) {
      return;
    }
    auto& server = followers_[follower_uuid];
    // The result of a call in flight decides.
    if (!server.failing || server.in_flight || server.tablets.empty() ||
        CoarseMonoClock::Now() < WakeTime(server)) {
      return;
    }
    YB_LOG_EVERY_N_SECS(INFO, 10)
        << "Waking " << server.tablets.size() << " dormant tablets toward " << follower_uuid
        << ": node heartbeats failing";
    ResetWithBackoff(server, &to_wake);
  }
  WakeTablets(follower_uuid, to_wake);
}

void DormantLeaderSide::ResetWithBackoff(FollowerServer& server, TabletList* to_wake) {
  server.Reset(to_wake);
  CoarseDuration min_backoff = FLAGS_TEST_dormant_raft_min_reenter_backoff_ms * 1ms;
  server.reenter_backoff = server.reenter_backoff == CoarseDuration::zero()
      ? min_backoff : std::min(server.reenter_backoff * 2, min_backoff * 12);
  server.reenter_after = CoarseMonoClock::Now() + server.reenter_backoff;
}

void DormantLeaderSide::ProcessAckUnlocked(
    HeartbeatCall& call, FollowerServer& server, TabletList* to_wake, TabletList* to_ack) {
  server.acked_seq_no = call.seq_no;
  while (!server.changes.empty() && server.changes.front().version <= call.version) {
    server.changes.pop_front();
  }
  std::unordered_set<TabletId> wake_ids;
  for (const auto& tablet_id : call.resp.wake_tablet_ids()) {
    wake_ids.insert(tablet_id);
    auto it = server.tablets.find(tablet_id);
    if (it != server.tablets.end()) {
      to_wake->emplace_back(tablet_id, server.EraseTablet(it));
    }
  }
  for (auto& entry : call.tablets) {
    if (!wake_ids.contains(entry.first)) {
      to_ack->push_back(std::move(entry));
    }
  }
}

bool DormantLeaderSide::ConfirmedTabletsMatch(const HeartbeatCall& call, const TabletList& acked) {
  if (!call.resp.has_num_confirmed_tablets()) {
    return true;
  }
  uint64_t hash = 0;
  for (const auto& [tablet_id, tablet] : acked) {
    hash = CombineDormantTabletHash(hash, tablet_id, tablet.term);
  }
  if (acked.size() == call.resp.num_confirmed_tablets() &&
      hash == call.resp.confirmed_tablets_hash()) {
    return true;
  }
  LOG(DFATAL) << "Dormant tablets toward " << call.follower_uuid << " differ from the ones it "
              << "confirmed in heartbeat " << call.seq_no << ": " << acked.size() << " with hash "
              << hash << " vs " << call.resp.num_confirmed_tablets() << " with hash "
              << call.resp.confirmed_tablets_hash();
  return false;
}

size_t DormantLeaderSide::NumTablets() const {
  std::lock_guard lock(mutex_);
  size_t result = 0;
  for (const auto& [uuid, server] : followers_) {
    result += server.tablets.size();
  }
  return result;
}

size_t DormantLeaderSide::NumTablets(const TabletServerId& follower_uuid) const {
  std::lock_guard lock(mutex_);
  auto it = followers_.find(follower_uuid);
  return it == followers_.end() ? 0 : it->second.tablets.size();
}

size_t DormantLeaderSide::TEST_NumChanges(const TabletServerId& follower_uuid) const {
  std::lock_guard lock(mutex_);
  auto it = followers_.find(follower_uuid);
  return it == followers_.end() ? 0 : it->second.changes.size();
}

int64_t DormantLeaderSide::TEST_NumHeartbeats(const TabletServerId& follower_uuid) const {
  std::lock_guard lock(mutex_);
  auto it = followers_.find(follower_uuid);
  return it == followers_.end() ? 0 : it->second.last_seq_no;
}

} // namespace yb::consensus
