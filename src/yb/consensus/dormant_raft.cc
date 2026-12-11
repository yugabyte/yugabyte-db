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
#include <unordered_set>
#include <vector>

#include "yb/common/wire_protocol.h"

#include "yb/consensus/consensus.pb.h"
#include "yb/consensus/consensus.proxy.h"
#include "yb/consensus/raft_consensus.h"

#include "yb/gutil/singleton.h"

#include "yb/rpc/periodic.h"
#include "yb/rpc/rpc_controller.h"

#include "yb/util/flags.h"
#include "yb/util/hash_util.h"
#include "yb/util/logging.h"
#include "yb/util/random_util.h"
#include "yb/util/status_format.h"

using namespace std::literals;

DEFINE_RUNTIME_bool(raft_enable_dormant_tablets, false,
    "Whether an idle tablet leader stops heartbeating followers that have caught up. The server "
    "then sends one NodeHeartbeat per follower server for all such tablets.");
TAG_FLAG(raft_enable_dormant_tablets, experimental);

DEFINE_RUNTIME_uint32(raft_dormant_idle_ms, 2000,
    "How long a tablet must have appended nothing before its leader makes it dormant.");
TAG_FLAG(raft_dormant_idle_ms, experimental);

DEFINE_test_flag(double, dormant_raft_drop_response_probability, 0.0,
    "Probability that the leader drops a NodeHeartbeat response the follower sent.");

DECLARE_int32(raft_heartbeat_interval_ms);

namespace yb::consensus {

namespace {

// A follower drops a tablet that the leader did not confirm in this many heartbeat intervals.
constexpr int kUnconfirmedTabletIntervals = 10;

// Both sides combine their tablets in id order. Murmur instead of boost::hash_combine: the leader
// and the follower can run different software versions, and boost may change its algorithm.
uint64_t CombineDormantTabletHash(uint64_t hash, const TabletId& tablet_id, int64_t term) {
  return HashUtil::MurmurHash2_64(tablet_id, hash ^ static_cast<uint64_t>(term));
}

} // namespace

struct DormantLeaderSide::HeartbeatCall {
  TabletServerId follower_uuid;
  std::shared_ptr<ConsensusServiceProxy> proxy;
  int64_t seq_no;
  int64_t version;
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

DormantLeaderSide::DormantLeaderSide(const DormantLocalServer& local) : local_(local) {}

DormantLeaderSide::~DormantLeaderSide() {
  std::lock_guard lock(mutex_);
  LOG_IF(DFATAL, timer_ && !shutdown_) << "Shutdown was not invoked";
}

void DormantLeaderSide::Start() {
  timer_ = rpc::PeriodicTimer::Create(
      local_.messenger, [this] { SendHeartbeats(); }, FLAGS_raft_heartbeat_interval_ms * 1ms);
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
  auto& server = followers_[follower.permanent_uuid()];
  auto host_port = HostPortFromPB(DesiredHostPort(follower, local_.cloud_info));
  // The follower may have come back with the same uuid at another address.
  if (!server.proxy || server.proxy_host_port != host_port) {
    server.proxy = std::make_shared<ConsensusServiceProxy>(local_.proxy_cache, host_port);
    server.proxy_host_port = std::move(host_port);
  }
  tablet.first_seq_no = server.last_seq_no + 1;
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

void DormantLeaderSide::SendHeartbeats() {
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
  for (auto& call : PrepareHeartbeats()) {
    SetSafeTime(*call);
    call->controller.set_timeout(FLAGS_raft_heartbeat_interval_ms * 2ms);
    call->controller.set_invoke_callback_mode(rpc::InvokeCallbackMode::kThreadPoolHigh);
    call->proxy->NodeHeartbeatAsync(
        call->req, &call->resp, &call->controller, [this, call] { HeartbeatDone(call); });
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

std::vector<DormantLeaderSide::HeartbeatCallPtr> DormantLeaderSide::PrepareHeartbeats() {
  std::vector<HeartbeatCallPtr> calls;
  std::lock_guard lock(mutex_);
  if (shutdown_) {
    return calls;
  }
  // Read under mutex_: a tablet leaves the set before its next op gets a hybrid time, so every op
  // of a tablet in this snapshot gets a hybrid time above leases.now.
  auto now = local_.clock->Now();
  Leases leases {
    .now = now,
    .lease = NewLeaderLeaseRequest(now.GetPhysicalValueMicros()),
  };
  for (auto& [follower_uuid, server] : followers_) {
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

void DormantLeaderSide::SetSafeTime(HeartbeatCall& call) const {
  if (!local_.propagate_safe_time() || call.tablets.empty()) {
    return;
  }
  auto ht_lease = call.acked_ht_lease;
  for (auto i : call.uncovered_tablets) {
    const auto& tablet = call.tablets[i].second;
    auto consensus = tablet.consensus.lock();
    ht_lease = std::min(ht_lease, consensus ? consensus->MajorityHtLeaseFromQueue(tablet.term)
                                            : PhysicalComponentLease::NoneValue());
  }
  if (FLAGS_ht_lease_duration_ms == 0) {
    ht_lease = kMaxHybridTimePhysicalMicros;
  }
  if (ht_lease != PhysicalComponentLease::NoneValue()) {
    auto safe_time = std::min(call.now, HybridTime::FromMicros(ht_lease).Decremented());
    call.req.set_propagated_safe_time(safe_time.ToPB());
  }
}

Status DormantLeaderSide::ResponseStatus(const HeartbeatCall& call) {
  RETURN_NOT_OK(call.controller.status());
  if (call.resp.has_error()) {
    return StatusFromPB(call.resp.error().status());
  }
  if (RandomActWithProbability(FLAGS_TEST_dormant_raft_drop_response_probability)) {
    return STATUS(NetworkError, "Response dropped by test");
  }
  local_.clock->Update(HybridTime::FromPB(call.resp.propagated_hybrid_time()));
  return Status::OK();
}

void DormantLeaderSide::HeartbeatDone(const HeartbeatCallPtr& call) {
  auto status = ResponseStatus(*call);
  TabletList to_wake;
  TabletList to_ack;
  bool acked = false;
  {
    std::lock_guard lock(mutex_);
    auto& server = followers_[call->follower_uuid];
    server.in_flight = false;
    if (ShouldWakeAllUnlocked(*call, status, server)) {
      YB_LOG_EVERY_N_SECS(INFO, 10)
          << "Waking " << server.tablets.size() << " dormant tablets toward "
          << call->follower_uuid << ": "
          << (status.ok() ? "follower restarted"s : AsString(status));
      server.Reset(&to_wake);
    } else if (status.ok()) {
      ProcessAckUnlocked(*call, server, &to_wake, &to_ack);
      if (ConfirmedTabletsMatch(*call, to_ack)) {
        acked = true;
      } else {
        // Waking every tablet brings both sides back to empty sets.
        to_ack.clear();
        server.Reset(&to_wake);
      }
    }
  }

  WakeTablets(call->follower_uuid, to_wake);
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
  if (!status.ok()) {
    // The follower may have processed the request; its unacked changes and wake reports are resent.
    // Wake everything only when the follower looks gone, so that the per-tablet path detects and
    // evicts it.
    auto now = CoarseMonoClock::Now();
    server.failing_since = std::min(server.failing_since, now);
    return now - server.failing_since >= RaftConsensus::MinimumElectionTimeout();
  }
  server.failing_since = CoarseTimePoint::max();
  if (server.instance_seqno == call.resp.responder_instance_seqno()) {
    return false;
  }
  // A restarted follower lost its dormant tablets.
  auto restarted = server.instance_seqno != -1;
  server.instance_seqno = call.resp.responder_instance_seqno();
  server.acked_seq_no = 0;
  return restarted;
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
