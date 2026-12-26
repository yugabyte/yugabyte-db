// Licensed to the Apache Software Foundation (ASF) under one
// or more contributor license agreements.  See the NOTICE file
// distributed with this work for additional information
// regarding copyright ownership.  The ASF licenses this file
// to you under the Apache License, Version 2.0 (the
// "License"); you may not use this file except in compliance
// with the License.  You may obtain a copy of the License at
//
//   http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing,
// software distributed under the License is distributed on an
// "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY
// KIND, either express or implied.  See the License for the
// specific language governing permissions and limitations
// under the License.
//
// The following only applies to changes made to this file as part of YugabyteDB development.
//
// Portions Copyright (c) YugabyteDB, Inc.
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

#include "yb/consensus/consensus_queue.h"

#include <algorithm>
#include <mutex>
#include <string>
#include <tuple>
#include <utility>

#include <boost/container/small_vector.hpp>

#include "yb/cdc/cdc_error.h"

#include "yb/common/tablespace_parser.h"
#include "yb/consensus/consensus.messages.h"
#include "yb/consensus/consensus_context.h"
#include "yb/consensus/leader_lease.h"
#include "yb/consensus/log.h"
#include "yb/consensus/log_util.h"
#include "yb/consensus/opid_util.h"
#include "yb/consensus/quorum_util.h"
#include "yb/consensus/raft_consensus.h"
#include "yb/consensus/replicate_msgs_holder.h"

#include "yb/gutil/bind.h"
#include "yb/gutil/dynamic_annotations.h"
#include "yb/gutil/map-util.h"
#include "yb/gutil/stl_util.h"

#include "yb/util/enums.h"
#include "yb/util/fault_injection.h"
#include "yb/util/flag_validators.h"
#include "yb/util/flags.h"
#include "yb/util/format.h"
#include "yb/util/logging.h"
#include "yb/util/mem_tracker.h"
#include "yb/util/metrics.h"
#include "yb/util/monotime.h"
#include "yb/util/random_util.h"
#include "yb/util/result.h"
#include "yb/util/shared_lock.h"
#include "yb/util/size_literals.h"
#include "yb/util/status_log.h"
#include "yb/util/sync_point.h"
#include "yb/util/tostring.h"
#include "yb/util/url-coding.h"

using namespace std::literals;
using namespace yb::size_literals;

DECLARE_uint64(rpc_max_message_size);

DECLARE_uint64(consensus_max_batch_size_bytes);
DECLARE_bool(enable_quiescent_tablets);
DECLARE_bool(enable_wal_sync_on_consensus_update);
DECLARE_int32(raft_heartbeat_interval_ms);
DECLARE_double(leader_failure_max_missed_heartbeat_periods);
DECLARE_uint32(raft_dormant_idle_ms);
DECLARE_bool(raft_enable_dormant_tablets);

DEFINE_RUNTIME_int32(follower_unavailable_considered_failed_sec, 900,
             "Seconds that a leader is unable to successfully heartbeat to a "
             "follower after which the follower is considered to be failed and "
             "evicted from the config. This value should match "
             "log_min_seconds_to_retain.");
TAG_FLAG(follower_unavailable_considered_failed_sec, advanced);
DEFINE_validator(follower_unavailable_considered_failed_sec,
  FLAG_DELAYED_COND_VALIDATOR(
      _value >= FINAL_FLAG_VALUE(raft_heartbeat_interval_ms) *
                static_cast<double>(FINAL_FLAG_VALUE(leader_failure_max_missed_heartbeat_periods)) /
                    1000,
      yb::Format("Must be >= ($0 * $1) / 1000",
                 "raft_heartbeat_interval_ms", "leader_failure_max_missed_heartbeat_periods")));

DEFINE_UNKNOWN_int32(consensus_inject_latency_ms_in_notifications, 0,
             "Injects a random sleep between 0 and this many milliseconds into "
             "asynchronous notifications from the consensus queue back to the "
             "consensus implementation.");
TAG_FLAG(consensus_inject_latency_ms_in_notifications, hidden);
TAG_FLAG(consensus_inject_latency_ms_in_notifications, unsafe);

DEFINE_UNKNOWN_int32(cdc_checkpoint_opid_interval_ms, 60 * 1000,
             "Interval up to which CDC consumer's checkpoint is considered for retaining log cache."
             "If we haven't received an updated checkpoint from CDC consumer within the interval "
             "specified by cdc_checkpoint_opid_interval, then log cache does not consider that "
             "consumer while determining which op IDs to evict.");

DEFINE_RUNTIME_bool(enable_consensus_exponential_backoff, true,
    "Whether exponential backoff based on number of retransmissions at tablet leader "
    "for number of entries to replicate to lagging follower is enabled.");
TAG_FLAG(enable_consensus_exponential_backoff, advanced);

DEFINE_RUNTIME_int32(consensus_lagging_follower_threshold, 10,
    "Number of retransmissions at tablet leader to mark a follower as lagging. "
    "-1 disables the feature.");
TAG_FLAG(consensus_lagging_follower_threshold, advanced);

DEFINE_test_flag(bool, disallow_lmp_failures, false,
                 "Whether we disallow PRECEDING_ENTRY_DIDNT_MATCH failures for non new peers.");

DEFINE_RUNTIME_AUTO_bool(remote_bootstrap_from_leader_only, kLocalVolatile, true, false,
    "Whether to instruct the peer to attempt bootstrap from the closest peer instead of the "
    "leader. The leader too could be the closest peer depending on the new peer's geographic "
    "placement. Setting the flag to false will enable remote bootstrap from the closest peer. "
    "On addition of a new node, it follows that most bootstrap sources would now be from a "
    "single node and could result in increased load on the node. If bootstrap of a new node is "
    "slow, it might be worth setting the flag to true and enable bootstrapping from leader only.");

DEFINE_RUNTIME_uint32(max_remote_bootstrap_attempts_from_non_leader, 5,
    "When FLAGS_remote_bootstrap_from_leader_only is enabled, the flag represents the maximum "
    "number of times we attempt to remote bootstrap a new peer from a closest non-leader peer "
    "that result in a failure. We fallback to bootstrapping from the leader peer post this.");

DEFINE_RUNTIME_uint32(retain_wal_secs_for_progressing_prevoter, 900,
    "Seconds to pin WAL for a catching-up PRE_VOTER. The WAL is always pinned for this long "
    "after the PRE_VOTER is first pinned. Once the window elapses, the pin is renewed for another "
    "window only if the PRE_VOTER has advanced at least as far as the majority-replicated op since "
    "the last pin; otherwise the PRE_VOTER's WAL is no longer pinned.");
TAG_FLAG(retain_wal_secs_for_progressing_prevoter, advanced);

DEFINE_test_flag(bool, assert_remote_bootstrap_happens_from_same_zone, false,
    "Assert that remote bootstrap is served by a peer in the same zone as the new peer.");

DEFINE_test_flag(bool, stop_committed_op_id_updation, false,
    "Test flag to stop the updation of committed_op_id");

DEFINE_RUNTIME_uint32(cdcsdk_wal_reads_deadline_buffer_secs, 5,
    "This flag determines the buffer time from the deadline at which we must stop reading the WAL "
    "messages and start processing the records we have read till now.");

DEFINE_RUNTIME_uint32(cdcsdk_commit_index_poll_interval_ms, 1,
    "How long CDC WAL reads sleep between checks of the committed op id while waiting for "
    "replicated ops to commit. Checking without a sleep takes the consensus queue lock nonstop, "
    "starving the commit path, which needs that lock to renew the leader lease.");

DEFINE_test_flag(bool, cdc_hit_deadline_on_wal_read, false,
    "When set, we will return from ReadReplicatedMessagesForConsistentCDC() without reading any "
    "WAL message due to approaching deadline.");

namespace yb::consensus {

using log::Log;
using std::unique_ptr;
using std::string;
using std::max;

METRIC_DEFINE_gauge_int64(tablet, majority_done_ops, "Leader Operations Acked by Majority",
                          MetricUnit::kOperations,
                          "Number of operations in the leader queue ack'd by a majority but "
                          "not all peers.");
METRIC_DEFINE_gauge_int64(tablet, in_progress_ops, "Leader Operations in Progress",
                          MetricUnit::kOperations,
                          "Number of operations in the leader queue ack'd by a minority of "
                          "peers.");

const auto kCDCConsumerCheckpointInterval = FLAGS_cdc_checkpoint_opid_interval_ms * 1ms;

std::string MajorityReplicatedData::ToString() const {
  return YB_STRUCT_TO_STRING(
      op_id, leader_lease_expiration, ht_lease_expiration, num_sst_files, all_durable_op_id);
}

std::string PeerMessageQueue::TrackedPeer::ToString() const {
  auto time_since_last_communication_ms =
      MonoTime::Now().GetDeltaSince(last_successful_communication_time).ToMilliseconds();
  return YB_STRUCT_TO_STRING(
      (peer, uuid), is_new, last_received, next_index, last_known_committed_idx,
      is_last_exchange_successful, needs_remote_bootstrap, requested_wal_pin_info,
      (member_type, PeerMemberType_Name(member_type)), num_sst_files, last_applied,
      (last_successful_communication_time,
       std::to_string(time_since_last_communication_ms) + "ms ago"),
      leader_lease_expiration);
}

void PeerMessageQueue::TrackedPeer::ResetLeaderLeases() {
  leader_lease_expiration.Reset();
  leader_ht_lease_expiration.Reset();
}

void PeerMessageQueue::TrackedPeer::ResetLastRequest() {
  // Reset so that next transmission is not considered a re-transmission.
  last_num_messages_sent = -1;
  current_retransmissions = -1;
}

#define INSTANTIATE_METRIC(x) \
  x.Instantiate(metric_entity, 0)
PeerMessageQueue::Metrics::Metrics(const scoped_refptr<MetricEntity>& metric_entity)
  : num_majority_done_ops(INSTANTIATE_METRIC(METRIC_majority_done_ops)),
    num_in_progress_ops(INSTANTIATE_METRIC(METRIC_in_progress_ops)) {
}
#undef INSTANTIATE_METRIC

PeerMessageQueue::PeerMessageQueue(const scoped_refptr<MetricEntity>& metric_entity,
                                   const scoped_refptr<log::Log>& log,
                                   const MemTrackerPtr& server_tracker,
                                   const MemTrackerPtr& parent_tracker,
                                   const RaftPeerPB& local_peer_pb,
                                   const string& tablet_id,
                                   const server::ClockPtr& clock,
                                   ConsensusContext* context,
                                   unique_ptr<rpc::Strand> raft_pool_observers_strand)
    : notifications_strand_(std::move(raft_pool_observers_strand)),
      local_peer_pb_(local_peer_pb),
      local_peer_uuid_(local_peer_pb_.has_permanent_uuid() ? local_peer_pb_.permanent_uuid()
                                                           : string()),
      tablet_id_(tablet_id),
      log_(log),
      log_cache_(metric_entity, log, server_tracker, local_peer_pb.permanent_uuid(), tablet_id),
      operations_mem_tracker_(
          MemTracker::FindOrCreateTracker("OperationsFromDisk", parent_tracker)),
      metrics_(metric_entity),
      clock_(clock),
      context_(context) {
  DCHECK(local_peer_pb_.has_permanent_uuid());
  DCHECK(!local_peer_pb_.last_known_private_addr().empty());
}

void PeerMessageQueue::Init(const OpId& last_locally_replicated) {
  {
    LockGuard lock(queue_lock_);
    CHECK_EQ(queue_state_.state, State::kQueueConstructed);
    log_cache_.Init(last_locally_replicated.ToPB<OpIdPB>());
    queue_state_.last_appended = last_locally_replicated;
    queue_state_.state = State::kQueueOpen;
    local_peer_ = TrackPeerUnlocked(local_peer_pb_);
  }  // Ensure that the queue_lock_ is released.

  if (context_) {
    context_->ListenNumSSTFilesChanged([this] { NumSSTFilesChanged(); });
    installed_num_sst_files_changed_listener_ = true;
  }

}

void PeerMessageQueue::SetLeaderMode(const OpId& committed_op_id,
                                     int64_t current_term,
                                     const OpId& last_applied_op_id,
                                     const OpId& pending_config_op_id,
                                     const RaftConfigPB& active_config) {
  LockGuard lock(queue_lock_);
  queue_state_.current_term = current_term;
  queue_state_.committed_op_id = committed_op_id;
  queue_state_.last_applied_op_id = last_applied_op_id;
  queue_state_.majority_replicated_op_id = committed_op_id;
  queue_state_.previous_wal_gc_majority_replicated_op_id = OpId::Max();
  queue_state_.pending_config_op_id = pending_config_op_id;
  queue_state_.active_config.reset(new RaftConfigPB(active_config));
  CHECK(IsRaftConfigVoter(local_peer_uuid_, *queue_state_.active_config))
      << local_peer_pb_.ShortDebugString() << " not a voter in config: "
      << queue_state_.active_config->ShortDebugString();
  queue_state_.majority_size_ = MajoritySize(CountVoters(*queue_state_.active_config));
  queue_state_.mode = Mode::LEADER;
  majority_leases_frozen_ = false;
  // As a follower only the local peer is tracked, so all_applied_op_id holds the local applied op
  // id. Reset it until every remote peer has reported its applied op id.
  queue_state_.all_applied_op_id = OpId::Min();

  LOG_WITH_PREFIX_UNLOCKED(INFO) << "Queue going to LEADER mode. State: "
      << queue_state_.ToString();
  CheckPeersInActiveConfigIfLeaderUnlocked();

  // Leases are per leadership term. last_successful_communication_time is not: SetLeaderMode also
  // runs on every config change, and restarting the failure clock there would make a dead follower
  // look live again (blocking eviction and stepdown). Newly tracked peers already start at Now().
  for (const PeersMap::value_type& entry : peers_map_) {
    entry.second->ResetLeaderLeases();
  }
}

void PeerMessageQueue::SetPendingConfigOpId(const OpId& pending_config_op_id) {
  LockGuard lock(queue_lock_);
  queue_state_.pending_config_op_id = pending_config_op_id;
}

void PeerMessageQueue::ClearPendingConfigOpId() {
  LockGuard lock(queue_lock_);
  queue_state_.pending_config_op_id = OpId();
}

void PeerMessageQueue::SetNonLeaderMode() {
  LockGuard lock(queue_lock_);
  queue_state_.pending_config_op_id = OpId();
  queue_state_.active_config.reset();
  queue_state_.mode = Mode::NON_LEADER;
  queue_state_.majority_size_ = -1;
  LOG_WITH_PREFIX_UNLOCKED(INFO) << "Queue going to NON_LEADER mode. State: "
      << queue_state_.ToString();
}

void PeerMessageQueue::TrackPeer(const RaftPeerPB& raft_peer_pb) {
  LockGuard lock(queue_lock_);
  TrackPeerUnlocked(raft_peer_pb);
}

PeerMessageQueue::TrackedPeer* PeerMessageQueue::SetupNewTrackedPeerUnlocked(
    std::unique_ptr<PeerMessageQueue::TrackedPeer> tracked_peer) {
  // We don't know the last operation received by the peer so, following the Raft protocol, we set
  // next_index to one past the end of our own log. This way, if calling this method is the result
  // of a successful leader election and the logs between the new leader and remote peer match, the
  // peer->next_index will point to the index of the soon-to-be-written NO_OP entry that is used to
  // assert leadership. If we guessed wrong, and the peer does not have a log that matches ours, the
  // normal queue negotiation process will eventually find the right point to resume from.
  tracked_peer->next_index = queue_state_.last_appended.index + 1;
  PeerMessageQueue::TrackedPeer* tracked_peer_raw_ptr = tracked_peer.release();
  InsertOrDie(&peers_map_, tracked_peer_raw_ptr->uuid, tracked_peer_raw_ptr);

  CheckPeersInActiveConfigIfLeaderUnlocked();

  // We don't know how far back this peer is, so set the all replicated watermark to
  // MinimumOpId. We'll advance it when we know how far along the peer is.
  queue_state_.all_replicated_op_id = OpId::Min();
  queue_state_.all_applied_op_id = OpId::Min();
  return tracked_peer_raw_ptr;
}

PeerMessageQueue::TrackedPeer* PeerMessageQueue::TrackPeerUnlocked(const RaftPeerPB& raft_peer_pb) {
  CHECK(!raft_peer_pb.permanent_uuid().empty()) << "Got request to track peer with empty UUID";
  DCHECK_EQ(queue_state_.state, State::kQueueOpen);

  std::unique_ptr<TrackedPeer> tracked_peer = std::make_unique<TrackedPeer>(raft_peer_pb);
  return SetupNewTrackedPeerUnlocked(std::move(tracked_peer));
}

void PeerMessageQueue::UntrackPeer(const string& uuid) {
  LockGuard lock(queue_lock_);
  TrackedPeer* peer = EraseKeyReturnValuePtr(&peers_map_, uuid);
  if (peer != nullptr) {
    delete peer;
  }
}

void PeerMessageQueue::CheckPeersInActiveConfigIfLeaderUnlocked() const {
  if (queue_state_.mode != Mode::LEADER) return;
  std::unordered_set<std::string> config_peer_uuids;
  for (const RaftPeerPB& peer_pb : queue_state_.active_config->peers()) {
    InsertOrDie(&config_peer_uuids, peer_pb.permanent_uuid());
  }
  for (const PeersMap::value_type& entry : peers_map_) {
    if (!ContainsKey(config_peer_uuids, entry.first)) {
      LOG_WITH_PREFIX_UNLOCKED(FATAL) << Format("Peer $0 is not in the active config. "
                                                "Queue state: $1",
                                                entry.first,
                                                queue_state_.ToString());
    }
  }
}

void PeerMessageQueue::NumSSTFilesChanged() {
  auto num_sst_files = context_->NumSSTFiles();

  uint64_t majority_replicated_num_sst_files;
  {
    LockGuard lock(queue_lock_);
    if (queue_state_.mode != Mode::LEADER) {
      return;
    }
    auto it = peers_map_.find(local_peer_uuid_);
    if (it == peers_map_.end()) {
      return;
    }
    it->second->num_sst_files = num_sst_files;
    majority_replicated_num_sst_files = NumSSTFilesWatermark();
  }

  NotifyObservers(
      "majority replicated num SST files changed",
      [majority_replicated_num_sst_files](PeerMessageQueueObserver* observer) {
    observer->MajorityReplicatedNumSSTFilesChanged(majority_replicated_num_sst_files);
  });
}

void PeerMessageQueue::LocalPeerAppendFinished(const OpId& id, const Status& status) {
  CHECK_OK(status);

  // Fake an RPC response from the local peer.
  // TODO: we should probably refactor the ResponseFromPeer function so that we don't need to
  // construct this fake response, but this seems to work for now.
  // TODO(lw_uc) arena that encapsulates first block.
  ThreadSafeArena arena;
  LWConsensusResponsePB fake_response(&arena);
  id.ToPB(fake_response.mutable_status()->mutable_last_received());
  id.ToPB(fake_response.mutable_status()->mutable_last_received_current_leader());
  if (context_) {
    fake_response.set_num_sst_files(context_->NumSSTFiles());
  }
  int64_t evict_index = -1;
  bool is_leader;
  {
    LockGuard lock(queue_lock_);
    if (PREDICT_FALSE(queue_state_.state != State::kQueueOpen)) {
      LOG_WITH_PREFIX_UNLOCKED(WARNING) << "Queue is closed, disregarding appender finished. "
          "OpId: " << id;
      return;
    }

    // TODO This ugly fix is required because we unlock queue_lock_ while doing AppendOperations.
    // So LocalPeerAppendFinished could be invoked before rest of AppendOperations.
    if (queue_state_.last_appended.index < id.index) {
      queue_state_.last_appended = id;
    }

    is_leader = (queue_state_.mode == Mode::LEADER);
    if (is_leader) {  // fake_response is only used in Leader case
      fake_response.mutable_status()->set_last_committed_idx(queue_state_.committed_op_id.index);
      queue_state_.last_applied_op_id.ToPB(fake_response.mutable_status()->mutable_last_applied());
    } else {
      evict_index = id.index;
      UpdateMetrics();
    }
  }

  if (is_leader) {
    ResponseFromPeer(local_peer_uuid_, fake_response);
  } else {
    log_cache_.EvictThroughOp(evict_index);
  }
}

Status PeerMessageQueue::TEST_AppendOperation(const ReplicateMsgPtr& msg) {
  return AppendOperations(
      { msg }, OpId::FromPB(msg->committed_op_id()), RestartSafeCoarseMonoClock().Now());
}

Status PeerMessageQueue::AppendOperations(const ReplicateMsgs& msgs,
                                          const OpId& committed_op_id,
                                          RestartSafeCoarseTimePoint batch_mono_time) {
  DFAKE_SCOPED_LOCK(append_fake_lock_);
  OpId last_id;
  if (!msgs.empty()) {
    last_id = OpId::FromPB(msgs.back()->id());

    LockGuard lock(queue_lock_);

    if (last_id.term > queue_state_.current_term) {
      queue_state_.current_term = last_id.term;
    }
  } else {
    LockGuard lock(queue_lock_);
    last_id = queue_state_.last_appended;
  }

  // Unlock ourselves during Append to prevent a deadlock: it's possible that the log buffer is
  // full, in which case AppendOperations would block. However, for the log buffer to empty, it may
  // need to call LocalPeerAppendFinished() which also needs queue_lock_.
  //
  // Since we are doing AppendOperations only in one thread, no concurrent AppendOperations could
  // be executed and queue_state_.last_appended will be updated correctly.
  RETURN_NOT_OK(log_cache_.AppendOperations(
      msgs, committed_op_id, batch_mono_time,
      Bind(&PeerMessageQueue::LocalPeerAppendFinished, Unretained(this), last_id)));

  if (!msgs.empty()) {
    {
      LockGuard lock(queue_lock_);
      queue_state_.last_appended = last_id;
      last_append_time_ = CoarseMonoClock::Now();
      UpdateMetrics();
    }
  }

  return Status::OK();
}

uint64_t GetNumMessagesToSendWithBackoff(int64_t last_num_messages_sent) {
  return std::max<int64_t>((last_num_messages_sent >> 1) - 1, 0);
}

namespace {

// The last operation the peer has after accepting the request. The committed op id sent in the
// request is capped by it.
OpId LastOpIdAfterRequest(const LWConsensusRequestPB& request, const OpId& preceding_id) {
  return request.ops().empty() ? preceding_id : OpId::FromPB(request.ops().rbegin()->id());
}

// CDC WAL reads return this close to the deadline, leaving time for the CDC producer and the
// virtual WAL to process the records read.
bool IsNearCDCWalReadDeadline(CoarseTimePoint deadline) {
  return deadline - CoarseMonoClock::Now() <= FLAGS_cdcsdk_wal_reads_deadline_buffer_secs * 1s;
}

// Returns false once committed_index reaches target_index; otherwise sleeps before the next check.
bool WaitForCDCCommit(int64_t committed_index, int64_t target_index) {
  if (committed_index >= target_index) {
    return false;
  }
  SleepFor(FLAGS_cdcsdk_commit_index_poll_interval_ms * 1ms);
  return true;
}

} // namespace

Status PeerMessageQueue::RequestForPeer(const string& uuid,
                                        LWConsensusRequestPB* request,
                                        LWReplicateMsgsHolder* msgs_holder,
                                        bool* needs_remote_bootstrap,
                                        PeerMemberType* member_type,
                                        bool* last_exchange_successful,
                                        bool* batch_reaches_majority_replicated) {
  static constexpr uint64_t kSendUnboundedLogOps = std::numeric_limits<uint64_t>::max();
  DCHECK(request->ops().empty()) << request->ShortDebugString();

  OpId preceding_id;
  MonoDelta unreachable_time = MonoDelta::kMin;
  bool is_voter = false;
  bool is_new;
  int64_t previously_sent_index;
  uint64_t num_log_ops_to_send;
  HybridTime propagated_safe_time;

  // Should be before now_ht, i.e. not greater than propagated_hybrid_time.
  if (context_) {
    propagated_safe_time = VERIFY_RESULT(context_->PreparePeerRequest());
  }

  // Followers do the same on each request they get. Without it the last ops of an idle leader stay
  // unsynced until the next append.
  if (FLAGS_enable_wal_sync_on_consensus_update) {
    log_->MaybeSyncInBackground();
  }

  int64 current_term;
  RaftConfigPB active_config;
  {
    LockGuard lock(queue_lock_);
    DCHECK_EQ(queue_state_.state, State::kQueueOpen);
    DCHECK_NE(uuid, local_peer_uuid_);

    auto peer = FindPtrOrNull(peers_map_, uuid);
    if (PREDICT_FALSE(peer == nullptr || queue_state_.mode == Mode::NON_LEADER)) {
      return STATUS(NotFound, "Peer not tracked or queue not in leader mode.");
    }

    HybridTime now_ht;

    is_new = peer->is_new;
    if (!is_new) {
      now_ht = clock_->Now();

      auto lease = NewLeaderLeaseRequest(now_ht.GetPhysicalValueMicros());
      request->set_leader_lease_duration_ms(lease.duration_ms);
      request->set_ht_lease_expiration(lease.ht_expiration);
      peer->leader_lease_expiration.last_sent = lease.expiration;
      peer->leader_ht_lease_expiration.last_sent = lease.ht_expiration;
    } else {
      now_ht = clock_->Now();
      request->clear_leader_lease_duration_ms();
      request->clear_ht_lease_expiration();
      peer->leader_lease_expiration.Reset();
      peer->leader_ht_lease_expiration.Reset();
    }
    // This is initialized to the queue's last appended op but gets set to the id of the
    // log entry preceding the first one in 'messages' if messages are found for the peer.
    //
    // The leader does not know the actual state of a peer but it should always send a value of
    // preceding_id that is present in the leader's own log, so the follower can verify the log
    // matching property.
    //
    // In case we decide not to send any messages to the follower this time due to exponential
    // backoff to an unresponsive follower, we will keep preceding_id equal to last_appended.
    // This is safe because unless the follower already has that operation, it will fail to find
    // it in its pending operations in EnforceLogMatchingPropertyMatchesUnlocked and will return
    // a log matching property violation error without applying any incorrect messages from its log.
    //
    // See this scenario for more context on the issue we are trying to avoid:
    // https://github.com/yugabyte/yugabyte-db/issues/8150#issuecomment-827821784
    preceding_id = queue_state_.last_appended;

    request->set_propagated_hybrid_time(now_ht.ToUint64());

    // NOTE: committed_op_id may be overwritten later.
    // In our system committed_op_id means that this operation was also applied.
    // If we have operation that applied significant time, followers would not know that this
    // operation is committed until it is applied in the leader.
    // To address this issue we use majority_replicated_op_id, that is updated before apply.
    // But we could use it only when its term matches current term, see Fig.8 in Raft paper.
    if (queue_state_.majority_replicated_op_id.index > queue_state_.committed_op_id.index &&
        queue_state_.majority_replicated_op_id.term == queue_state_.current_term) {
      queue_state_.majority_replicated_op_id.ToPB(request->mutable_committed_op_id());
    } else {
      queue_state_.committed_op_id.ToPB(request->mutable_committed_op_id());
    }
    // Nothing is sent to a peer that needs remote bootstrap.
    if (!peer->needs_remote_bootstrap) {
      peer->last_sent_committed_idx = request->committed_op_id().index();
    }

    request->set_caller_term(queue_state_.current_term);
    // Dormant tablets need it too: quiescent tablets may be turned on while they are dormant.
    if (FLAGS_enable_quiescent_tablets || FLAGS_raft_enable_dormant_tablets) {
      CalcAllDurableOpIdOnLeaderUnlocked().ToPB(request->mutable_all_durable_op_id());
    }
    unreachable_time =
        MonoTime::Now().GetDeltaSince(peer->last_successful_communication_time);
    if (member_type) *member_type = peer->member_type;
    if (last_exchange_successful) *last_exchange_successful = peer->is_last_exchange_successful;
    *needs_remote_bootstrap = peer->needs_remote_bootstrap;

    previously_sent_index = peer->next_index - 1;
    if (FLAGS_enable_consensus_exponential_backoff && peer->last_num_messages_sent >= 0) {
      // Previous request to peer has not been acked. Reduce number of entries to be sent
      // in this attempt using exponential backoff. Note that to_index is inclusive.
      num_log_ops_to_send = GetNumMessagesToSendWithBackoff(peer->last_num_messages_sent);
    } else {
      // Previous request to peer has been acked or a heartbeat response has been received.
      // Transmit as many entries as allowed.
      num_log_ops_to_send = kSendUnboundedLogOps;
    }

    peer->current_retransmissions++;

    if (peer->member_type == PeerMemberType::VOTER) {
      is_voter = true;
    }
    current_term = queue_state_.current_term;
    active_config = *queue_state_.active_config;
  }

  if (unreachable_time.ToSeconds() > FLAGS_follower_unavailable_considered_failed_sec) {
    if (!is_voter || CountVoters(active_config) > 2) {
      // We never drop from 2 voters to 1 voter automatically, at least for now (12/4/18). We may
      // want to revisit this later, we're just being cautious with this.
      // We remove unconditionally any failed non-voter replica (PRE_VOTER,PRE_OBSERVER,OBSERVER).
      string msg = Format("Leader has been unable to successfully communicate "
                          "with Peer $0 for more than $1 seconds ($2)",
                          uuid,
                          FLAGS_follower_unavailable_considered_failed_sec,
                          unreachable_time.ToString());
      NotifyObserversOfFailedFollower(uuid, current_term, msg);
    }
  }

  if (PREDICT_FALSE(*needs_remote_bootstrap)) {
      YB_LOG_WITH_PREFIX_EVERY_N_SECS(INFO, 30)
          << "Peer needs remote bootstrap: " << uuid;
    return Status::OK();
  }
  *needs_remote_bootstrap = false;

  request->clear_propagated_safe_time();

  // If we've never communicated with the peer, we don't know what messages to send, so we'll send a
  // status-only request. If the peer has not responded to the point that our to_index == next_index
  // due to exponential backoff of replicated segment size, we also send a status-only request.
  // Otherwise, we grab requests from the log starting at the last_received point.
  if (!is_new && num_log_ops_to_send > 0) {
    // The batch of messages to send to the peer.
    auto max_batch_size = FLAGS_consensus_max_batch_size_bytes - request->SerializedSize();
    auto to_index = num_log_ops_to_send == kSendUnboundedLogOps
                        ? 0
                        : previously_sent_index + num_log_ops_to_send;
    auto result = ReadFromLogCache(
        previously_sent_index, to_index, max_batch_size, uuid, log::ObeyMemoryLimit::kFalse);

    if (PREDICT_FALSE(!result.ok())) {
      if (PREDICT_TRUE(result.status().IsNotFound())) {
        std::string msg = Format("The logs necessary to catch up peer $0 have been "
                                 "garbage collected. The follower will never be able "
                                 "to catch up ($1)", uuid, result.status());
        NotifyObserversOfFailedFollower(uuid, current_term, msg);
      }
      return result.status();
    }

    preceding_id = result->preceding_op;
    // We use AddAllocated rather than copy, because we pin the log cache at the "all replicated"
    // point. At some point we may want to allow partially loading (and not pinning) earlier
    // messages. At that point we'll need to do something smarter here, like copy or ref-count.
    for (const auto& msg : result->messages) {
      request->mutable_ops()->push_back_ref(msg.get());
    }

    {
      LockGuard lock(queue_lock_);
      auto peer = FindPtrOrNull(peers_map_, uuid);
      if (PREDICT_FALSE(peer == nullptr)) {
        return STATUS(NotFound, "Peer not tracked.");
      }

      // The committed op id is capped below, see max_allowed_committed_op_id.
      peer->last_sent_committed_idx = std::min(
          peer->last_sent_committed_idx, LastOpIdAfterRequest(*request, preceding_id).index);
      peer->last_num_messages_sent = result->messages.size();
      if (batch_reaches_majority_replicated &&
          queue_state_.majority_replicated_op_id.is_valid_not_empty()) {
        const auto majority_index = queue_state_.majority_replicated_op_id.index;
        int64_t index_after_batch;
        if (!request->ops().empty()) {
          index_after_batch = request->ops().rbegin()->id().index();
        } else {
          index_after_batch = peer->last_received.index;
        }
        *batch_reaches_majority_replicated =
            majority_index > 0 && index_after_batch >= majority_index;
      }
    }

    ScopedTrackedConsumption consumption;
    if (result->read_from_disk_size) {
      consumption = ScopedTrackedConsumption(operations_mem_tracker_, result->read_from_disk_size);
    }
    *msgs_holder = LWReplicateMsgsHolder(std::move(result->messages), std::move(consumption));

    if (propagated_safe_time &&
        !result->have_more_messages &&
        num_log_ops_to_send == kSendUnboundedLogOps) {
      // Get the current local safe time on the leader and propagate it to the follower.
      request->set_propagated_safe_time(propagated_safe_time.ToUint64());
    }
  }

  preceding_id.ToPB(request->mutable_preceding_id());

  // All entries committed at leader may not be available at lagging follower.
  // `commited_op_id` in this request may make a lagging follower aware of the
  // highest committed op index at the leader. We have a sanity check during tablet
  // bootstrap, in TabletBootstrap::PlaySegments(), that this tablet did not lose a
  // committed operation. Hence avoid sending a committed op id that is too large
  // to such a lagging follower.
  // If we send operations to it, then last know operation to this follower will be last sent
  // operation. If we don't send any operation, then last known operation will be preceding
  // operation.
  // We don't have to change committed_op_id when it is less than max_allowed_committed_op_id,
  // because it will have actual committed_op_id value and this operation is known to the
  // follower.
  const auto max_allowed_committed_op_id = LastOpIdAfterRequest(*request, preceding_id);
  if (max_allowed_committed_op_id.index < request->committed_op_id().index()) {
    max_allowed_committed_op_id.ToPB(request->mutable_committed_op_id());
  }

  if (PREDICT_FALSE(VLOG_IS_ON(2))) {
    if (!request->ops().empty()) {
      VLOG_WITH_PREFIX(2) << "Sending request with operations to Peer: " << uuid
          << ". Size: " << request->ops().size()
          << ". From: " << request->ops().front().id().ShortDebugString() << ". To: "
          << request->ops().back().id().ShortDebugString();
      VLOG_WITH_PREFIX(3) << "Operations: " << yb::ToString(request->ops());
    } else {
      VLOG_WITH_PREFIX(2)
          << "Sending " << (is_new ? "new " : "") << "status only request to Peer: " << uuid
          << ": " << request->ShortDebugString();
    }
  }

  return Status::OK();
}

PeerMessageQueue::WalGcPeerRetentionInfo PeerMessageQueue::GetWalGcPeerRetentionInfo() {
  LockGuard lock(queue_lock_);
  WalGcPeerRetentionInfo result;
  if (queue_state_.mode != Mode::LEADER) {
    return result;
  }

  // Majority replicated op could drop when PRE_VOTER is promoted to VOTER. Prevent WAL GC
  // from reclaiming the logs needed by the new VOTER. This is necessary to maintain a
  // healthy quorum when few of the existing VOTERs are lagging.
  // The new VOTER could still not have enough logs to catch up if other existing voters
  // advance the majority replicated op, but we would still have a healthy quorum in that
  // case, and kick the new VOTER out.
  auto majority_replicated = OpIdWatermark();
  if (majority_replicated != OpId::Min()) {
    result.majority_replicated_op_id = majority_replicated.index == MaximumOpId().index()
        ? local_peer_->last_received
        : majority_replicated;
  }

  const auto now = MonoTime::Now();
  const auto retain_wal_window = FLAGS_retain_wal_secs_for_progressing_prevoter * 1s;
  // Hold WAL for PRE_VOTERs which are catching up at a rate as fast as the majority voters, this
  // is best effort. Progress is compared against the majority once per
  // retain_wal_secs_for_progressing_prevoter window rather than on every call (each
  // maintenance_manager_polling_interval_ms), since over a single poll a PRE_VOTER with an
  // in-flight batch can look slower than the majority.
  for (const auto& entry : peers_map_) {
    auto& peer = *entry.second;
    if (peer.member_type != PeerMemberType::PRE_VOTER ||
        !peer.is_last_exchange_successful ||
        peer.needs_remote_bootstrap ||
        !peer.last_received.is_valid_not_empty()) {
      continue;
    }

    auto& pin_info = peer.requested_wal_pin_info;
    bool renew_pin = pin_info.last_pinned_time == MonoTime::kUninitialized;
    if (!renew_pin && now - pin_info.last_pinned_time >= retain_wal_window) {
      int64_t majority_advancement = 0;
      if (pin_info.majority_replicated_op_id != OpId::Max() &&
          result.majority_replicated_op_id != OpId::Max()) {
        majority_advancement = std::max<int64_t>(
            0, result.majority_replicated_op_id.index - pin_info.majority_replicated_op_id.index);
      }
      if (peer.last_received.index - pin_info.op_id.index < majority_advancement) {
        continue;
      }
      renew_pin = true;
    }
    if (renew_pin) {
      pin_info.op_id = peer.last_received;
      pin_info.majority_replicated_op_id = result.majority_replicated_op_id;
      pin_info.last_pinned_time = now;
    }
    result.min_progressing_pre_voter_op_id =
        std::min(result.min_progressing_pre_voter_op_id, peer.last_received);
  }

  return result;
}

Result<ReadOpsResult> PeerMessageQueue::ReadFromLogCache(
    int64_t after_index, int64_t to_index, size_t max_batch_size, const std::string& peer_uuid,
    log::ObeyMemoryLimit obey_memory_limit, const CoarseTimePoint deadline,
    const bool fetch_single_entry, const OpId* known_preceding_op) {
  DCHECK_LT(FLAGS_consensus_max_batch_size_bytes + 1_KB, FLAGS_rpc_max_message_size);

  // We try to get the follower's next_index from our log.
  // Note this is not using "term" and needs to change
  auto result = log_cache_.ReadOps(
      after_index, to_index, max_batch_size, obey_memory_limit, deadline, fetch_single_entry,
      known_preceding_op);
  if (PREDICT_FALSE(!result.ok())) {
    auto s = result.status();
    if (PREDICT_TRUE(s.IsNotFound())) {
      return s;
    } else if (s.IsBusy()) {
      // We have insufficient memory to read any WAL entries at the moment; caller will need to
      // retry.
      return s;
    } else if (s.IsIncomplete()) {
      // IsIncomplete() means that we tried to read beyond the head of the log (in the future). This
      // is usually a sign that this peer is under load and is about to step down as leader. See
      // KUDU-1078.
      LOG_WITH_PREFIX(INFO)
          << "Error trying to read ahead of the log while preparing peer request: " << s
          << ". Destination peer: " << peer_uuid;
      return s;
    } else {
      LOG_WITH_PREFIX(WARNING)
          << "Error reading the log while preparing peer request or GetChanges response: "
          << s.ToString() << ". Destination peer: " << peer_uuid;
      return s;
    }
  }
  return result;
}

std::pair<int64_t, int64_t> PeerMessageQueue::GetCommittedAndMajorityReplicatedIndex() {
  std::pair<int64_t, int64_t> result;
  {
    LockGuard lock(queue_lock_);
    result = {queue_state_.committed_op_id.index, queue_state_.majority_replicated_op_id.index};
  }
  TEST_SYNC_POINT_CALLBACK(
      "PeerMessageQueue::GetCommittedAndMajorityReplicatedIndex",
      const_cast<TabletId*>(&tablet_id_));
  return result;
}

Result<int64_t> PeerMessageQueue::GetStartOpIdIndex(int64_t start_index) {
  return start_index == 0 ? max<int64_t>(VERIFY_RESULT(log_cache_.earliest_op_index()), 0)
                          : start_index;
}

Result<ReadOpsResult> PeerMessageQueue::ReadFromLogCacheForXRepl(
    const yb::OpId& last_op_id, int64_t to_index, log::ObeyMemoryLimit obey_memory_limit,
    CoarseTimePoint deadline, bool fetch_single_entry) {
  // If an empty OpID is only sent on the first read request, start at the earliest known entry,
  // and LogCache skips LookupOpId in this case.
  int64_t after_op_index = VERIFY_RESULT(GetStartOpIdIndex(last_op_id.index));

  auto result = ReadFromLogCache(
      after_op_index, to_index, FLAGS_consensus_max_batch_size_bytes, local_peer_uuid_,
      obey_memory_limit, deadline, fetch_single_entry, &last_op_id);
  if (PREDICT_FALSE(!result.ok()) && PREDICT_TRUE(result.status().IsNotFound())) {
    const std::string premature_gc_warning = Format(
        "The logs from index $0 have been garbage collected and cannot be read ", after_op_index);
    LOG_WITH_PREFIX(WARNING) << premature_gc_warning;
    return result.status()
        .CloneAndPrepend(premature_gc_warning)
        .CloneAndAddErrorCode(cdc::CDCError(cdc::CDCErrorPB::CHECKPOINT_TOO_OLD));
  }
  return result;
}

Result<XClusterReadOpsResult> PeerMessageQueue::ReadReplicatedMessagesForXCluster(
    const yb::OpId& last_op_id, const CoarseTimePoint deadline, bool fetch_single_entry) {
  const auto [committed_index, majority_replicated_index] =
      GetCommittedAndMajorityReplicatedIndex();
  bool pending_messages = committed_index != majority_replicated_index;

  XClusterReadOpsResult xcluster_result{
      .result =
          {.messages = ReplicateMsgs(),
           .preceding_op = OpId(),
           .have_more_messages = HaveMoreMessages(pending_messages)},
      .majority_replicated_index = majority_replicated_index};

  if (last_op_id.index >= committed_index) {
    // No committed records left to read.
    return xcluster_result;
  }

  auto read_result = ReadFromLogCacheForXRepl(
      last_op_id, committed_index, log::ObeyMemoryLimit::kTrue, deadline, fetch_single_entry);
  if (!read_result) {
    if (read_result.status().IsBusy()) {
      xcluster_result.result.have_more_messages = HaveMoreMessages(true);
      return xcluster_result;
    }
    return read_result.status();
  }
  xcluster_result.result = *read_result;

  xcluster_result.result.have_more_messages =
      HaveMoreMessages(xcluster_result.result.have_more_messages.get() || pending_messages);

  return xcluster_result;
}

// Read majority replicated messages from cache for CDC.
// CDC producer will use this to get the messages to send in response to cdc::GetChanges RPC.
Result<ReadOpsResult> PeerMessageQueue::ReadReplicatedMessagesForCDC(
    const yb::OpId& last_op_id, int64_t* repl_index, const CoarseTimePoint deadline,
    const bool fetch_single_entry) {
  // The batch of messages read from cache.

  int64_t to_index;
  bool pending_messages = false;
  {
    LockGuard lock(queue_lock_);
    // Use committed_op_id because it's already been processed by the Transaction codepath.
    to_index = queue_state_.committed_op_id.index;
    // Determine if there are pending operations in RAFT but not yet LogCache.
    pending_messages = to_index != queue_state_.majority_replicated_op_id.index;
  }
  if (repl_index) {
    *repl_index = to_index;
  }

  if (last_op_id.index >= to_index && !fetch_single_entry) {
    // Nothing to read.
    return ReadOpsResult {
      .messages = ReplicateMsgs(),
      .preceding_op = OpId(),
      .have_more_messages = HaveMoreMessages(pending_messages)
    };
  }

  // TODO(#28779): Switch this to obeying the memory limit.
  auto result = VERIFY_RESULT(ReadFromLogCacheForXRepl(
      last_op_id, to_index, log::ObeyMemoryLimit::kFalse, deadline, fetch_single_entry));

  result.have_more_messages =
      HaveMoreMessages(result.have_more_messages.get() || pending_messages);

  return result;
}

// Read all the commited messages from cache for CDC.
// CDC producer will use these to get the messages to send in response to cdc::GetChanges RPC.
Result<ReadOpsResult> PeerMessageQueue::ReadReplicatedMessagesForConsistentCDC(
    OpId last_op_id, uint64_t stream_safe_time, CoarseTimePoint deadline, bool fetch_single_entry,
    int64_t* repl_index) {
  auto res = ReadOpsResult();
  res.have_more_messages = HaveMoreMessages(false);
  // An op is applied, moving the safe time past it, before committed_op_id covers it, and it is
  // majority replicated before it is applied. The caller computed its safe time before this call,
  // so once committed_op_id reaches this index, every op that safe time covers is readable. Read
  // it once, so that new writes cannot extend the wait.
  const auto majority_replicated_op_id_index = GetCommittedAndMajorityReplicatedIndex().second;
  int64_t committed_op_id_index = -1;
  uint64_t last_read_hybrid_time = 0;

  do {
    if (IsNearCDCWalReadDeadline(deadline) ||
        PREDICT_FALSE(FLAGS_TEST_cdc_hit_deadline_on_wal_read)) {
      res.have_more_messages = HaveMoreMessages(true);
      return res;
    }

    // Ops after majority_replicated_op_id_index commit after the caller's safe time, so this call
    // cannot ship them. Reading them would chase new commits, which under heavy writes can last
    // until the deadline.
    committed_op_id_index = std::min(
        GetCommittedAndMajorityReplicatedIndex().first, majority_replicated_op_id_index);
    if (repl_index) {
      *repl_index = committed_op_id_index;
    }
  } while (WaitForCDCCommit(committed_op_id_index, majority_replicated_op_id_index));

  if (last_op_id.index >= committed_op_id_index && !fetch_single_entry) {
    // Nothing to read.
    return res;
  }

  do {
    if (IsNearCDCWalReadDeadline(deadline) ||
        PREDICT_FALSE(FLAGS_TEST_cdc_hit_deadline_on_wal_read)) {
      res.have_more_messages = HaveMoreMessages(true);
      return res;
    }

    // TODO(#28779): Switch this to obeying the memory limit.
    auto result = VERIFY_RESULT(ReadFromLogCacheForXRepl(
        last_op_id, committed_op_id_index, log::ObeyMemoryLimit::kFalse, deadline,
        fetch_single_entry));
    VLOG_WITH_FUNC(1) << "Read " << result.messages.size() << " messages from WAL";

    res.messages.insert(res.messages.end(), result.messages.begin(), result.messages.end());
    res.read_from_disk_size += result.read_from_disk_size;

    if (res.messages.size() > 0) {
      auto msg = res.messages.back();
      last_op_id = OpId::FromPB(msg->id());
      last_read_hybrid_time = msg->hybrid_time();
    } else {
      // If an empty last_op_id is sent in the first read request, then ReadFromLogCacheForCDC reads
      // from the earliest known OpId. If this earliest known OpId turns out to be same as
      // committed_op_id then we receive an empty message list in the result. The earliest known
      // OpId is present in the preceding_op of the result. We update the last_op_id with this to
      // prevent unncessary looping.
      last_op_id = result.preceding_op;
    }
  } while (last_op_id.index < committed_op_id_index && last_read_hybrid_time <= stream_safe_time);

  return res;
}

Result<ReadOpsResult> PeerMessageQueue::ReadReplicatedMessagesInSegmentForCDC(
    const OpId& from_op_id, CoarseTimePoint deadline, bool fetch_single_entry,
    int64_t* last_committed_index, HybridTime* consistent_stream_safe_time_footer,
    bool* read_entire_wal) {
  auto read_ops = ReadOpsResult();
  int64_t start_op_id_index = -1;
  int64_t current_segment_num = -1;
  int64_t segment_last_index = -1;
  int64_t committed_op_id_index = -1;
  int64_t last_replicated_op_id_index = -1;
  bool pending_messages;

  do {
    // We wait till committed_op_id_index becomes >= last index of the segment that contains the
    // from_op_id. If we reach deadline, then return have_more_messages as true to wait for wal
    // update.
    if (IsNearCDCWalReadDeadline(deadline)) {
      LOG(INFO) << "Deadline reached on tablet: " << tablet_id_
                << " while waiting for committed_op_id_index: " << committed_op_id_index
                << " to become >= segment's last index: " << segment_last_index
                << ", current_segment_num: " << current_segment_num
                << ", start_op_id_index: " << start_op_id_index
                << ", last_replicated_op_id_index: " << last_replicated_op_id_index;
      read_ops.have_more_messages = HaveMoreMessages(true);
      return read_ops;
    }

    std::tie(committed_op_id_index, last_replicated_op_id_index) =
        GetCommittedAndMajorityReplicatedIndex();

    // Determine if there are pending operations in RAFT but not yet LogCache.
    pending_messages = committed_op_id_index != last_replicated_op_id_index;

    if (last_committed_index) {
      *last_committed_index = committed_op_id_index;
    }

    if (from_op_id.index >= committed_op_id_index && !fetch_single_entry) {
      // Nothing to read.
      return ReadOpsResult{
          .messages = ReplicateMsgs(),
          .preceding_op = OpId(),
          .have_more_messages = HaveMoreMessages(pending_messages)};
    }

    start_op_id_index = VERIFY_RESULT(GetStartOpIdIndex(from_op_id.index));

    VLOG_WITH_FUNC(1) << "Will read Ops from a WAL segment for tablet: " << tablet_id_
                      << " start_op_id_index = " << start_op_id_index
                      << " committed_op_id_index = " << committed_op_id_index
                      << " last_replicated_op_id_index = " << last_replicated_op_id_index;

    auto current_segment_num_result = log_cache_.LookupOpWalSegmentNumber(start_op_id_index);
    if (!current_segment_num_result.ok() ||
        (*current_segment_num_result == log_cache_.GetActiveSegmentNumber())) {
      // Read entire WAL.
      *read_entire_wal = true;
      return ReadReplicatedMessagesForConsistentCDC(
          from_op_id, HybridTime::kInvalid.ToUint64(), deadline, fetch_single_entry);
    }

    current_segment_num = *current_segment_num_result;
    segment_last_index =
        VERIFY_RESULT(log_cache_.GetMaxReplicateIndexFromSegmentFooter(current_segment_num));

    // Nothing to read in this segment, read the next segment.
    if (start_op_id_index == segment_last_index) {
      current_segment_num =
          VERIFY_RESULT(log_cache_.LookupOpWalSegmentNumber(start_op_id_index + 1));
      if (current_segment_num == log_cache_.GetActiveSegmentNumber()) {
        // Read entire WAL.
        *read_entire_wal = true;
        return ReadReplicatedMessagesForConsistentCDC(
            from_op_id, HybridTime::kInvalid.ToUint64(), deadline, fetch_single_entry);
      }
      segment_last_index =
          VERIFY_RESULT(log_cache_.GetMaxReplicateIndexFromSegmentFooter(current_segment_num));
    }
  } while (WaitForCDCCommit(committed_op_id_index, segment_last_index));

  auto consistent_stream_safe_time =
      VERIFY_RESULT(log_cache_.GetMinStartTimeRunningTxnsFromSegmentFooter(current_segment_num));

  if (consistent_stream_safe_time_footer) {
    *consistent_stream_safe_time_footer = consistent_stream_safe_time;
  }

  VLOG_WITH_FUNC(1) << "Reading a new WAL segment for tablet: " << tablet_id_ << " Segment info:"
                    << " current_segment_num = " << current_segment_num
                    << " active_segment_num = " << log_cache_.GetActiveSegmentNumber()
                    << " segment_last_index = " << segment_last_index
                    << " consistent_stream_safe_time = " << consistent_stream_safe_time
                    << " start_op_id_index = " << start_op_id_index;

  OpId last_consumed_wal_op = from_op_id;
  auto current_index = start_op_id_index;

  // Read the ops from the segment starting from current_index + 1.
  while (current_index < segment_last_index) {
    // TODO(#28779): Switch this to obeying the memory limit.
    auto result = VERIFY_RESULT(ReadFromLogCacheForXRepl(
        last_consumed_wal_op, segment_last_index, log::ObeyMemoryLimit::kFalse, deadline,
        fetch_single_entry));
    VLOG_WITH_FUNC(1) << "Read " << result.messages.size() << " messages from WAL";

    read_ops.read_from_disk_size += result.read_from_disk_size;
    read_ops.messages.insert(
        read_ops.messages.end(), result.messages.begin(), result.messages.end());

    if (!result.messages.empty()) {
      last_consumed_wal_op = OpId::FromPB(result.messages.back()->id());
      current_index = last_consumed_wal_op.index;
    }
  }

  // In addition to actually reading the active segment, the following condition also indicates that
  // we have read the entire WAL. This can happen if a new segment has been allocated but there are
  // no more writes on the tablet. Hence, last replicated op id falls in the last closed segment and
  // active segment is essentially empty.
  if(!pending_messages && current_index == last_replicated_op_id_index) {
    *read_entire_wal = true;
  }

  return read_ops;
}

Result<const PeerMessageQueue::TrackedPeer*> PeerMessageQueue::FindClosestPeerForBootstrap(
    const TrackedPeer* remote_tracked_peer) {
  const CloudInfoPB& src_cloud_info = remote_tracked_peer->cloud_info.value();
  // Prefer a source that finished post-split compaction, so the new peer doesn't copy the split
  // parent's data, unless it's outside the new peer's region.
  auto score = [&src_cloud_info](const TrackedPeer& peer) {
    auto level = TablespaceParser::GetLocalityLevel(src_cloud_info, peer.cloud_info.value());
    bool compacted = !peer.pending_post_split_compaction;
    bool compacted_in_region = compacted && level >= LocalityLevel::kRegion;
    return std::tuple(compacted_in_region, level, compacted);
  };
  // initializing rbs_source as the leader itself.
  auto best_score = score(*local_peer_);
  PeerMessageQueue::TrackedPeer* rbs_source = local_peer_;
  const auto min_anchorable_index = VERIFY_RESULT(log_cache_.min_anchorable_index());
  for (auto it = peers_map_.begin(); it != peers_map_.end(); it++) {
    // don't consider locality of remote_tracked_peer with itself
    if (!it->second->cloud_info.has_value() || remote_tracked_peer == it->second ||
        it->second->needs_remote_bootstrap) {
      continue;
    }

    // Consider only those followers as rbs source which are in the same term as the leader
    // and have last_received_opid >= leader log's min anchorable index, since the source anchors
    // the leader's log at its last op.
    // TODO: Add a gflag that sets the max allowed difference between the leader's last
    // logged opid and that of the rbs source. Reject peer as an rbs source if
    // leader->last_received.index - remote_peer->last_received.index > flag_value
    OpId remote_last_received_opid = it->second->last_received;
    if (it->second->member_type != PeerMemberType::VOTER ||
        remote_last_received_opid.term != queue_state_.current_term ||
        remote_last_received_opid.index < min_anchorable_index ||
        !it->second->is_last_exchange_successful) {
      continue;
    }

    auto cur_score = score(*it->second);
    if (cur_score > best_score) {
      best_score = cur_score;
      rbs_source = it->second;
    }
  }

  return rbs_source;
}

Status PeerMessageQueue::GetRemoteBootstrapRequestForPeer(const string& uuid,
                                                          StartRemoteBootstrapRequestPB* req) {
  // Read here rather than on local appends, which stop on a tablet without writes and leave the
  // value stale. Outside queue_lock_ because the check takes a ScopedRWOperation and the metadata
  // mutex.
  const bool local_pending_post_split_compaction =
      context_ && context_->PendingPostSplitCompaction();
  // The whole request is populated under queue_lock_: rbs_source points into peers_map_, and
  // UntrackPeer deletes those objects under the same lock.
  LockGuard lock(queue_lock_);
  DCHECK_EQ(queue_state_.state, State::kQueueOpen);
  DCHECK_NE(uuid, local_peer_uuid_);
  local_peer_->pending_post_split_compaction = local_pending_post_split_compaction;
  TrackedPeer* peer = FindPtrOrNull(peers_map_, uuid);
  if (PREDICT_FALSE(peer == nullptr || queue_state_.mode == Mode::NON_LEADER)) {
    return STATUS(NotFound, "Peer not tracked or queue not in leader mode.");
  }

  if (PREDICT_FALSE(!peer->needs_remote_bootstrap)) {
    return STATUS(IllegalState, "Peer does not need to remotely bootstrap", uuid);
  }

  if (peer->member_type == PeerMemberType::VOTER ||
      peer->member_type == PeerMemberType::OBSERVER) {
    LOG(INFO) << "Remote bootstrapping peer " << uuid << " with type "
              << PeerMemberType_Name(peer->member_type);
  }

  // Check if a closest follower can serve as the RBS source.
  auto rbs_from_leader_only =
      FLAGS_remote_bootstrap_from_leader_only ||
      !peer->cloud_info.has_value() ||
      peer->failed_bootstrap_attempts_from_non_leader >=
          FLAGS_max_remote_bootstrap_attempts_from_non_leader;

  const TrackedPeer* rbs_source =
      rbs_from_leader_only ? local_peer_ : VERIFY_RESULT(FindClosestPeerForBootstrap(peer));

  peer->needs_remote_bootstrap = false;
  if (PREDICT_FALSE(FLAGS_TEST_assert_remote_bootstrap_happens_from_same_zone)) {
    CHECK_EQ(
        TablespaceParser::GetLocalityLevel(
            rbs_source->cloud_info.value(), peer->cloud_info.value()),
        LocalityLevel::kZone)
        << "Expected rbs source to be in same zone as new peer";
  }

  req->Clear();
  req->set_dest_uuid(uuid);
  req->set_tablet_id(tablet_id_);
  // can use leader's current term as the bootstrap request is served by the leader or any other
  // closest peer that is in the same term (when FLAGS_remote_bootstrap_from_leader_only is false).
  req->set_caller_term(queue_state_.current_term);
  // populate req with the closest peer's info for remote bootstrapping the tracked peer
  req->set_bootstrap_source_peer_uuid(rbs_source->uuid);
  *req->mutable_bootstrap_source_private_addr() = {
      rbs_source->last_known_private_addr.begin(), rbs_source->last_known_private_addr.end()};
  *req->mutable_bootstrap_source_broadcast_addr() = {
      rbs_source->last_known_broadcast_addr.begin(), rbs_source->last_known_broadcast_addr.end()};
  if (rbs_source->cloud_info.has_value()) {
    *req->mutable_bootstrap_source_cloud_info() = rbs_source->cloud_info.value();
  }
  if (queue_state_.pending_config_op_id.is_valid_not_empty()) {
    queue_state_.pending_config_op_id.ToPB(req->mutable_pending_config_op_id());
  }

  if (rbs_source->uuid != local_peer_uuid_) {
    // rbs source is not the leader, hence set the leader info.
    req->set_is_served_by_tablet_leader(false);
    req->set_tablet_leader_peer_uuid(uuid);
    *req->mutable_tablet_leader_private_addr() = local_peer_pb_.last_known_private_addr();
    *req->mutable_tablet_leader_broadcast_addr() = local_peer_pb_.last_known_broadcast_addr();
    *req->mutable_tablet_leader_cloud_info() = local_peer_pb_.cloud_info();
  } else {
    req->set_is_served_by_tablet_leader(true);
  }

  return Status::OK();
}

void PeerMessageQueue::UpdateCDCConsumerOpId(const yb::OpId& op_id) {
  std::lock_guard l(cdc_consumer_lock_);
  cdc_consumer_op_id_ = op_id;
  cdc_consumer_op_id_last_updated_ = CoarseMonoClock::Now();
}

yb::OpId PeerMessageQueue::GetCDCConsumerOpIdToEvict() {
  SharedLock l(cdc_consumer_lock_);
  // For log cache eviction, we only want to include CDC consumers that are actively polling.
  // If CDC consumer checkpoint has not been updated recently, we exclude it.
  if (CoarseMonoClock::Now() - cdc_consumer_op_id_last_updated_ <= kCDCConsumerCheckpointInterval) {
    return cdc_consumer_op_id_;
  } else {
    return yb::OpId::Max();
  }
}

void PeerMessageQueue::UpdateAllReplicatedOpId(OpId* result) {
  OpId new_op_id = OpId::Max();

  for (const auto& peer : peers_map_) {
    if (!peer.second->is_last_exchange_successful) {
      return;
    }
    if (peer.second->last_received.index < new_op_id.index) {
      new_op_id = peer.second->last_received;
    }
  }

  CHECK_NE(OpId::Max(), new_op_id);
  *result = new_op_id;
}

void PeerMessageQueue::UpdateAllAppliedOpId(OpId* result) {
  OpId all_applied_op_id = OpId::Max();
  for (const auto& peer : peers_map_) {
    if (!peer.second->is_last_exchange_successful) {
      return;
    }
    all_applied_op_id = std::min(all_applied_op_id, peer.second->last_applied);
  }

  CHECK_NE(OpId::Max(), all_applied_op_id);
  *result = all_applied_op_id;
}

void PeerMessageQueue::UpdateAllNonLaggingReplicatedOpId(int32_t threshold) {
  OpId new_op_id = OpId::Max();

  for (const auto& peer : peers_map_) {
    // Ignore lagging follower.
    if (peer.second->current_retransmissions >= threshold) {
      continue;
    }
    if (peer.second->last_received.index < new_op_id.index) {
      new_op_id = peer.second->last_received;
    }
  }

  if (new_op_id == OpId::Max()) {
    LOG_WITH_PREFIX_UNLOCKED(INFO) << "Non lagging peer(s) not found.";
    new_op_id = queue_state_.all_replicated_op_id;
  }

  if (queue_state_.all_nonlagging_replicated_op_id.index < new_op_id.index) {
    queue_state_.all_nonlagging_replicated_op_id = new_op_id;
  }
}

HAS_MEMBER_FUNCTION(InfiniteWatermarkForLocalPeer);

template <class Policy, bool HasMemberFunction_InfiniteWatermarkForLocalPeer>
struct GetInfiniteWatermarkForLocalPeer;

template <class Policy>
struct GetInfiniteWatermarkForLocalPeer<Policy, true> {
  static auto Apply() {
    return Policy::InfiniteWatermarkForLocalPeer();
  }
};

template <class Policy>
struct GetInfiniteWatermarkForLocalPeer<Policy, false> {
  // Should not be invoked, but have to define to make compiler happy.
  static typename Policy::result_type Apply() {
    LOG(DFATAL) << "Invoked Apply when InfiniteWatermarkForLocalPeer is not defined";
    return typename Policy::result_type();
  }
};

template <class Policy>
typename Policy::result_type PeerMessageQueue::GetWatermark() {
  DCHECK(queue_lock_.is_locked());
  const auto num_peers_required = queue_state_.majority_size_;
  if (num_peers_required == kUninitializedMajoritySize) {
    // We don't even know the quorum majority size yet.
    return Policy::NotEnoughPeersValue();
  }
  CHECK_GE(num_peers_required, 0);

  const ssize_t num_peers = peers_map_.size();
  if (num_peers < num_peers_required) {
    return Policy::NotEnoughPeersValue();
  }

  // This flag indicates whether to implicitly assume that the local peer has an "infinite"
  // replicated value of the dimension that we are computing a watermark for. There is a difference
  // in logic between handling of OpIds vs. leader leases:
  // - For OpIds, the local peer might actually be less up-to-date than followers.
  // - For leader leases, we always assume that we've replicated an "infinite" lease to ourselves.
  const bool local_peer_infinite_watermark =
      HasMemberFunction_InfiniteWatermarkForLocalPeer<Policy>::value;

  if (num_peers_required == 1 && local_peer_infinite_watermark) {
    // We give "infinite lease" to ourselves.
    return GetInfiniteWatermarkForLocalPeer<
        Policy, HasMemberFunction_InfiniteWatermarkForLocalPeer<Policy>::value>::Apply();
  }

  constexpr size_t kMaxPracticalReplicationFactor = 5;
  boost::container::small_vector<
      typename Policy::result_type, kMaxPracticalReplicationFactor> watermarks;
  watermarks.reserve(num_peers - 1 + !local_peer_infinite_watermark);

  for (const PeersMap::value_type &peer_map_entry : peers_map_) {
    const TrackedPeer &peer = *peer_map_entry.second;
    if (local_peer_infinite_watermark && peer.uuid == local_peer_uuid_) {
      // Don't even include the local peer in the watermarks array. Assume it has an "infinite"
      // value of the watermark.
      continue;
    }
    if (!IsRaftConfigVoter(peer.uuid, *queue_state_.active_config)) {
      // Only votes from VOTERs in the active config should be taken into consideration
      continue;
    }
    if (peer.is_last_exchange_successful) {
      watermarks.push_back(Policy::ExtractValue(peer));
    }
  }

  // We always assume that local peer has most recent information.
  const ssize_t num_responsive_peers = watermarks.size() + local_peer_infinite_watermark;

  if (num_responsive_peers < num_peers_required) {
    VLOG_WITH_PREFIX_UNLOCKED(2)
        << Policy::Name() << " watermarks by peer: " << ::yb::ToString(watermarks)
        << ", num_peers_required=" << num_peers_required
        << ", num_responsive_peers=" << num_responsive_peers
        << ", not enough responsive peers";
    // There are not enough peers with which the last message exchange was successful.
    return Policy::NotEnoughPeersValue();
  }

  // If there are 5 peers (and num_peers_required is 3), and we have successfully replicated
  // something to 3 of them and 4th is our local peer, there are two possibilities:
  // - If local_peer_infinite_watermark is false (for OpId): watermarks.size() is 4,
  //   and we want an OpId value such that 3 or more peers have replicated that or greater value.
  //   Then index_of_interest = 1, computed as watermarks.size() - num_peers_required, or
  //   num_responsive_peers - num_peers_required.
  //
  // - If local_peer_infinite_watermark is true (for leader leases): watermarks.size() is 3, and we
  //   are assuming that the local peer (leader) has replicated an infinitely high watermark to
  //   itself. Then watermark.size() is 3 (because we skip the local peer when populating
  //   watermarks), but num_responsive_peers is still 4, and the expression stays the same.

  const size_t index_of_interest = num_responsive_peers - num_peers_required;
  DCHECK_LT(index_of_interest, watermarks.size());

  auto nth = watermarks.begin() + index_of_interest;
  std::nth_element(watermarks.begin(), nth, watermarks.end(), typename Policy::Comparator());
  VLOG_WITH_PREFIX_UNLOCKED(2)
      << Policy::Name() << " watermarks by peer: " << ::yb::ToString(watermarks)
      << ", num_peers_required=" << num_peers_required
      << ", local_peer_infinite_watermark=" << local_peer_infinite_watermark
      << ", watermark: " << yb::ToString(*nth);

  return *nth;
}

CoarseTimePoint PeerMessageQueue::LeaderLeaseExpirationWatermark() {
  struct Policy {
    using result_type = CoarseTimePoint;
    // Workaround for a gcc bug. That does not understand that Comparator is actually being used.
    __attribute__((unused)) typedef std::less<result_type> Comparator;

    static result_type NotEnoughPeersValue() {
      return result_type::min();
    }

    static result_type InfiniteWatermarkForLocalPeer() {
      return result_type::max();
    }

    static result_type ExtractValue(const TrackedPeer& peer) {
      auto lease_exp = peer.leader_lease_expiration.last_received;
      return lease_exp != CoarseTimePoint() ? lease_exp : CoarseTimePoint::min();
    }

    static const char* Name() {
      return "Leader lease expiration";
    }
  };

  return GetWatermark<Policy>();
}

MicrosTime PeerMessageQueue::HybridTimeLeaseExpirationWatermark() {
  struct Policy {
    using result_type = MicrosTime;
    // Workaround for a gcc bug. That does not understand that Comparator is actually being used.
    __attribute__((unused)) typedef std::less<result_type> Comparator;

    static result_type NotEnoughPeersValue() {
      return HybridTime::kMin.GetPhysicalValueMicros();
    }

    static result_type InfiniteWatermarkForLocalPeer() {
      return kInfiniteHybridTimeLeaseExpiration;
    }

    static result_type ExtractValue(const TrackedPeer& peer) {
      return peer.leader_ht_lease_expiration.last_received;
    }

    static const char* Name() {
      return "Hybrid time leader lease expiration";
    }
  };

  return GetWatermark<Policy>();
}

uint64_t PeerMessageQueue::NumSSTFilesWatermark() {
  struct Policy {
    using result_type = uint64_t;
    // Workaround for a gcc bug. That does not understand that Comparator is actually being used.
    __attribute__((unused)) typedef std::greater<result_type> Comparator;

    static result_type NotEnoughPeersValue() {
      return 0;
    }

    static result_type ExtractValue(const TrackedPeer& peer) {
      return peer.num_sst_files;
    }

    static const char* Name() {
      return "Num SST files";
    }
  };

  auto watermark = GetWatermark<Policy>();
  return std::max(watermark, local_peer_->num_sst_files);
}

OpId PeerMessageQueue::OpIdWatermark() {
  struct Policy {
    using result_type = OpId;

    static result_type NotEnoughPeersValue() {
      return OpId::Min();
    }

    static result_type ExtractValue(const TrackedPeer& peer) {
      return peer.last_received;
    }

    struct Comparator {
      bool operator()(const OpId& lhs, const OpId& rhs) {
        return lhs.index < rhs.index;
      }
    };

    static const char* Name() {
      return "OpId";
    }
  };

  return GetWatermark<Policy>();
}

void PeerMessageQueue::IncrementFailedBootstrapAttemptsFromNonLeader(const std::string& peer_uuid) {
  LockGuard l(queue_lock_);
  TrackedPeer* peer = FindPtrOrNull(peers_map_, peer_uuid);
  if (!peer) {
    return;
  }
  peer->failed_bootstrap_attempts_from_non_leader += 1;
}

void PeerMessageQueue::NotifyPeerIsResponsiveDespiteError(const std::string& peer_uuid) {
  LockGuard l(queue_lock_);
  TrackedPeer* peer = FindPtrOrNull(peers_map_, peer_uuid);
  if (!peer) return;
  peer->last_successful_communication_time = MonoTime::Now();
}

void PeerMessageQueue::RequestWasNotSent(const std::string& peer_uuid) {
  LockGuard scoped_lock(queue_lock_);
  DCHECK_NE(State::kQueueConstructed, queue_state_.state);

  TrackedPeer* peer = FindPtrOrNull(peers_map_, peer_uuid);
  if (PREDICT_FALSE(queue_state_.state != State::kQueueOpen || peer == nullptr)) {
    LOG_WITH_PREFIX_UNLOCKED(WARNING) << "Queue is closed or peer was untracked.";
    return;
  }

  peer->ResetLastRequest();
}


bool PeerMessageQueue::ResponseFromPeer(const std::string& peer_uuid,
                                        const LWConsensusResponsePB& response) {
  MajorityReplicatedData majority_replicated;
  Mode mode_copy;
  bool result = false;
  int64_t evict_index = -1;
  {
    LockGuard scoped_lock(queue_lock_);
    DCHECK_NE(State::kQueueConstructed, queue_state_.state);

    TrackedPeer* peer = FindPtrOrNull(peers_map_, peer_uuid);
    if (PREDICT_FALSE(queue_state_.state != State::kQueueOpen || peer == nullptr)) {
      LOG_WITH_PREFIX_UNLOCKED(WARNING) << "Queue is closed or peer was untracked, disregarding "
          "peer response. Response: " << response.ShortDebugString();
      return false;
    }

    // Remotely bootstrap the peer if the tablet is not found or deleted.
    if (response.has_error()) {
      // We only let special types of errors through to this point from the peer.
      CHECK_EQ(tserver::TabletServerErrorPB::TABLET_NOT_FOUND, response.error().code())
          << response.ShortDebugString();

      peer->needs_remote_bootstrap = true;
      // Since we received a response from the peer, we know it is alive. So we need to update
      // peer->last_successful_communication_time, otherwise, we will remove this peer from the
      // configuration if the remote bootstrap is not completed within
      // FLAGS_follower_unavailable_considered_failed_sec seconds.
      peer->last_successful_communication_time = MonoTime::Now();
      YB_LOG_WITH_PREFIX_UNLOCKED_EVERY_N_SECS(INFO, 30)
          << "Marked peer as needing remote bootstrap: " << peer->ToString();
      return true;
    }

    if (queue_state_.active_config) {
      RaftPeerPB peer_pb;
      if (!GetRaftConfigMember(*queue_state_.active_config, peer_uuid, &peer_pb).ok()) {
        LOG(FATAL) << "Peer " << peer_uuid << " not in active config";
      }
      peer->member_type = peer_pb.member_type();
    } else {
      peer->member_type = PeerMemberType::UNKNOWN_MEMBER_TYPE;
    }

    // Application level errors should be handled elsewhere
    DCHECK(!response.has_error());

    // Take a snapshot of the current peer status.
    TrackedPeer previous = *peer;

    // Update the peer status based on the response.
    peer->is_new = false;
    peer->last_successful_communication_time = MonoTime::Now();

    peer->ResetLastRequest();

    if (response.has_status()) {
      const auto& status = response.status();
      // The status must always have a last received op id and a last committed index.
      DCHECK(status.has_last_received());
      DCHECK(status.has_last_received_current_leader());
      DCHECK(status.has_last_committed_idx());

      peer->last_known_committed_idx = status.last_committed_idx();
      peer->last_applied = OpId::FromPB(status.last_applied());

      // If the reported last-received op for the replica is in our local log, then resume sending
      // entries from that point onward. Otherwise, resume after the last op they received from us.
      // If we've never successfully sent them anything, start after the last-committed op in their
      // log, which is guaranteed by the Raft protocol to be a valid op.

      bool peer_has_prefix_of_log = IsOpInLog(OpId::FromPB(status.last_received()));
      // The peer's durable op is in its log, so in ours too when the peer has a prefix of our log.
      peer->last_durable = peer_has_prefix_of_log && status.has_last_durable()
          ? OpId::FromPB(status.last_durable()) : OpId::Min();
      if (peer_has_prefix_of_log) {
        // If the latest thing in their log is in our log, we are in sync.
        peer->last_received = OpId::FromPB(status.last_received());
        peer->next_index = peer->last_received.index + 1;

      } else if (OpId::FromPB(status.last_received_current_leader()) != OpId::Min()) {
        // Their log may have diverged from ours, however we are in the process of replicating our
        // ops to them, so continue doing so. Eventually, we will cause the divergent entry in their
        // log to be overwritten.
        peer->last_received = OpId::FromPB(status.last_received_current_leader());
        peer->next_index = peer->last_received.index + 1;
      } else {
        // The peer is divergent and they have not (successfully) received anything from us yet.
        // Start sending from their last committed index.  This logic differs from the Raft spec
        // slightly because instead of stepping back one-by-one from the end until we no longer have
        // an LMP error, we jump back to the last committed op indicated by the peer with the hope
        // that doing so will result in a faster catch-up process.
        DCHECK_GE(peer->last_known_committed_idx, 0);
        peer->next_index = peer->last_known_committed_idx + 1;
      }

      if (PREDICT_FALSE(status.has_error())) {
        peer->is_last_exchange_successful = false;
        switch (status.error().code()) {
          case ConsensusErrorPB::PRECEDING_ENTRY_DIDNT_MATCH: {
            DCHECK(status.has_last_received());
            if (previous.is_new) {
              // That's currently how we can detect that we able to connect to a peer.
              LOG_WITH_PREFIX_UNLOCKED(INFO) << "Connected to new peer: " << peer->ToString();
            } else {
              LOG_WITH_PREFIX_UNLOCKED(INFO) << "Got LMP mismatch error from peer: "
                                             << peer->ToString();
              CHECK(!FLAGS_TEST_disallow_lmp_failures);
            }
            return true;
          }
          case ConsensusErrorPB::INVALID_TERM: {
            CHECK(response.has_responder_term());
            LOG_WITH_PREFIX_UNLOCKED(INFO) << "Peer responded invalid term: " << peer->ToString()
                                           << ". Peer's new term: " << response.responder_term();
            NotifyObserversOfTermChange(response.responder_term());
            return false;
          }
          default: {
            LOG_WITH_PREFIX_UNLOCKED(FATAL) << "Unexpected consensus error. Code: "
                << ConsensusErrorPB::Code_Name(status.error().code()) << ". Response: "
                << response.ShortDebugString();
          }
        }
      }
    }

    peer->is_last_exchange_successful = true;
    peer->num_sst_files = response.num_sst_files();
    peer->pending_post_split_compaction = response.pending_post_split_compaction();

    if (response.has_responder_term()) {
      // The peer must have responded with a term that is greater than or equal to the last known
      // term for that peer.
      peer->CheckMonotonicTerms(response.responder_term());

      // If the responder didn't send an error back that must mean that it has a term that is the
      // same or lower than ours.
      CHECK_LE(response.responder_term(), queue_state_.current_term);
    }

    if (PREDICT_FALSE(VLOG_IS_ON(2))) {
      VLOG_WITH_PREFIX_UNLOCKED(2) << "Received Response from Peer (" << peer->ToString() << "). "
          << "Response: " << response.ShortDebugString();
    }

    // If our log has the next request for the peer, or the peer's committed index is lower than our
    // own and the peer was not sent it yet, set 'more_pending' to true. A peer that was sent it,
    // but stopped applying because of a write stall or ConsensusContext::PostponeApply, gets it
    // again in heartbeats, instead of in a tight loop of requests.
    result = log_cache_.HasOpBeenWritten(peer->next_index) ||
        (peer->last_known_committed_idx < queue_state_.committed_op_id.index &&
         peer->last_sent_committed_idx < queue_state_.committed_op_id.index);

    mode_copy = queue_state_.mode;
    if (mode_copy == Mode::LEADER) {
      auto new_majority_replicated_opid = OpIdWatermark();
      if (new_majority_replicated_opid != OpId::Min()) {
        if (new_majority_replicated_opid.index == MaximumOpId().index()) {
          queue_state_.majority_replicated_op_id = local_peer_->last_received;
        } else {
          queue_state_.majority_replicated_op_id = new_majority_replicated_opid;
        }
      }

      peer->leader_lease_expiration.OnReplyFromFollower();
      peer->leader_ht_lease_expiration.OnReplyFromFollower();

      majority_replicated.op_id = queue_state_.majority_replicated_op_id;
      majority_replicated.leader_lease_expiration = LeaderLeaseExpirationWatermark();
      majority_replicated.ht_lease_expiration = HybridTimeLeaseExpirationWatermark();
      majority_replicated.num_sst_files = NumSSTFilesWatermark();
      majority_replicated.all_durable_op_id = CalcAllDurableOpIdOnLeaderUnlocked();
    }

    UpdateAllReplicatedOpId(&queue_state_.all_replicated_op_id);
    UpdateAllAppliedOpId(&queue_state_.all_applied_op_id);

    evict_index = GetCDCConsumerOpIdToEvict().index;

    int32_t lagging_follower_threshold = FLAGS_consensus_lagging_follower_threshold;
    if (lagging_follower_threshold > 0) {
      UpdateAllNonLaggingReplicatedOpId(lagging_follower_threshold);
      evict_index = std::min(evict_index, queue_state_.all_nonlagging_replicated_op_id.index);
    } else {
      evict_index = std::min(evict_index, queue_state_.all_replicated_op_id.index);
    }

    UpdateMetrics();
  }

  if (evict_index != -1) {
    log_cache_.EvictThroughOp(evict_index);
  }

  if (mode_copy == Mode::LEADER) {
    NotifyObserversOfMajorityReplOpChange(majority_replicated);
  }

  return result;
}

PeerMessageQueue::TrackedPeer PeerMessageQueue::GetTrackedPeerForTests(string uuid) {
  LockGuard scoped_lock(queue_lock_);
  TrackedPeer* tracked = FindOrDie(peers_map_, uuid);
  return *tracked;
}

OpId PeerMessageQueue::TEST_GetAllReplicatedIndex() const {
  LockGuard lock(queue_lock_);
  return queue_state_.all_replicated_op_id;
}

OpId PeerMessageQueue::GetAllDurableOpId() const {
  {
    LockGuard lock(queue_lock_);
    if (queue_state_.mode == Mode::LEADER) {
      return CalcAllDurableOpIdOnLeaderUnlocked();
    }
  }
  return all_durable_op_id_from_leader_.load(std::memory_order_acquire);
}

void PeerMessageQueue::SetAllDurableOpIdFromLeader(const OpId& op_id) {
  all_durable_op_id_from_leader_.store(op_id, std::memory_order_release);
}

OpId PeerMessageQueue::CalcAllDurableOpIdOnLeaderUnlocked() const {
  // All these ops are in our log, where ordering by op id matches ordering by index.
  auto result = log_->GetLatestDurableOpId();
  for (const auto& [uuid, peer] : peers_map_) {
    if (peer != local_peer_) {
      result = std::min(result, peer->last_durable);
    }
  }
  return result;
}

OpId PeerMessageQueue::GetAllAppliedOpId() const {
  LockGuard lock(queue_lock_);
  return queue_state_.mode == Mode::LEADER ? queue_state_.all_applied_op_id : OpId::Min();
}

OpId PeerMessageQueue::TEST_GetCommittedIndex() const {
  LockGuard lock(queue_lock_);
  return queue_state_.committed_op_id;
}

OpId PeerMessageQueue::TEST_GetMajorityReplicatedOpId() const {
  LockGuard lock(queue_lock_);
  return queue_state_.majority_replicated_op_id;
}

OpId PeerMessageQueue::TEST_GetLastAppended() const {
  LockGuard lock(queue_lock_);
  return queue_state_.last_appended;
}

OpId PeerMessageQueue::TEST_GetLastAppliedOpId() const {
  LockGuard lock(queue_lock_);
  return queue_state_.last_applied_op_id;
}

void PeerMessageQueue::UpdateMetrics() {
  // Since operations have consecutive indices we can update the metrics based on simple index math.
  metrics_.num_majority_done_ops->set_value(queue_state_.committed_op_id.index
          - queue_state_.all_replicated_op_id.index);
  metrics_.num_in_progress_ops->set_value(queue_state_.last_appended.index
          - queue_state_.committed_op_id.index);
}

void PeerMessageQueue::DumpToHtml(std::ostream& out) const {
  using std::endl;

  LockGuard lock(queue_lock_);
  out << "<h3>Watermarks</h3>" << endl;
  out << "<table>" << endl;;
  out << "  <tr><th>Peer</th><th>Watermark</th></tr>" << endl;
  for (const PeersMap::value_type& entry : peers_map_) {
    out << Format(
               "  <tr><td><ul><li>$0</li><li>$1</li></ul></td><td>$2</td></tr>",
               EscapeForHtmlToString("UUID: " + entry.first),
               EscapeForHtmlToString("Host: " + entry.second->last_known_private_addr[0].host()),
               EscapeForHtmlToString(entry.second->ToString()))
        << endl;
  }
  out << "</table>" << endl;

  log_cache_.DumpToHtml(out);
}

void PeerMessageQueue::ClearUnlocked() {
  STLDeleteValues(&peers_map_);
  queue_state_.state = State::kQueueClosed;
}

void PeerMessageQueue::Close() {
  if (installed_num_sst_files_changed_listener_) {
    context_->ListenNumSSTFilesChanged(std::function<void()>());
    installed_num_sst_files_changed_listener_ = false;
  }
  notifications_strand_->Shutdown();
  LockGuard lock(queue_lock_);
  ClearUnlocked();
}

string PeerMessageQueue::ToString() const {
  // Even though metrics are thread-safe obtain the lock so that we get a "consistent" snapshot of
  // the metrics.
  LockGuard lock(queue_lock_);
  return ToStringUnlocked();
}

string PeerMessageQueue::ToStringUnlocked() const {
  return Format("Consensus queue metrics:"
                "Only Majority Done Ops: $0, In Progress Ops: $1, Cache: $2",
                metrics_.num_majority_done_ops->value(), metrics_.num_in_progress_ops->value(),
                log_cache_.StatsString());
}

void PeerMessageQueue::RegisterObserver(PeerMessageQueueObserver* observer) {
  LockGuard lock(queue_lock_);
  auto iter = std::find(observers_.begin(), observers_.end(), observer);
  if (iter == observers_.end()) {
    observers_.push_back(observer);
  }
}

Status PeerMessageQueue::UnRegisterObserver(PeerMessageQueueObserver* observer) {
  LockGuard lock(queue_lock_);
  auto iter = std::find(observers_.begin(), observers_.end(), observer);
  if (iter == observers_.end()) {
    return STATUS(NotFound, "Can't find observer.");
  }
  observers_.erase(iter);
  return Status::OK();
}

const char* PeerMessageQueue::ModeToStr(Mode mode) {
  switch (mode) {
    case Mode::LEADER: return "LEADER";
    case Mode::NON_LEADER: return "NON_LEADER";
  }
  FATAL_INVALID_ENUM_VALUE(PeerMessageQueue::Mode, mode);
}

const char* PeerMessageQueue::StateToStr(State state) {
  switch (state) {
    case State::kQueueConstructed:
      return "QUEUE_CONSTRUCTED";
    case State::kQueueOpen:
      return "QUEUE_OPEN";
    case State::kQueueClosed:
      return "QUEUE_CLOSED";

  }
  FATAL_INVALID_ENUM_VALUE(PeerMessageQueue::State, state);
}

bool PeerMessageQueue::IsOpInLog(const yb::OpId& desired_op) const {
  auto result = log_cache_.LookupOpId(desired_op.index);
  if (PREDICT_TRUE(result.ok())) {
    return desired_op == *result;
  }
  if (PREDICT_TRUE(result.status().IsNotFound() || result.status().IsIncomplete())) {
    return false;
  }
  LOG_WITH_PREFIX(FATAL) << "Error while reading the log: " << result.status();
  return false; // Unreachable; here to squelch GCC warning.
}

void PeerMessageQueue::NotifyObserversOfMajorityReplOpChange(
    const MajorityReplicatedData& majority_replicated_data) {
  notifications_strand_->Enqueue(new rpc::StrandTaskWithErrorFunc(
    [this, majority_replicated_data]() {
      PeerMessageQueue::NotifyObserversOfMajorityReplOpChangeTask(majority_replicated_data);
    },
    [this](const Status& status) {
      LOG_WITH_PREFIX(WARNING)
          << "Unable to notify RaftConsensus of majority replicated op change: " << status;
    }
  ));
}

template <class Func>
void PeerMessageQueue::NotifyObservers(const char* title, Func&& func) {
  notifications_strand_->Enqueue(new rpc::StrandTaskWithErrorFunc(
      [this, func = std::move(func)] {
        MAYBE_INJECT_RANDOM_LATENCY(FLAGS_consensus_inject_latency_ms_in_notifications);
        std::vector<PeerMessageQueueObserver*> copy;
        {
          LockGuard lock(queue_lock_);
          copy = observers_;
        }

        for (PeerMessageQueueObserver* observer : copy) {
          func(observer);
        }
      },
      [this, title](const Status& status) {
        LOG_WITH_PREFIX(WARNING)
            << "Unable to notify observers for " << title << ": " << status;
      }));
}

void PeerMessageQueue::NotifyObserversOfTermChange(int64_t term) {
  NotifyObservers("term change", [term](PeerMessageQueueObserver* observer) {
    observer->NotifyTermChange(term);
  });
}

void PeerMessageQueue::NotifyObserversOfMajorityReplOpChangeTask(
    const MajorityReplicatedData& majority_replicated_data) {
  std::vector<PeerMessageQueueObserver*> copy;
  {
    LockGuard lock(queue_lock_);
    copy = observers_;
  }

  // TODO move commit index advancement here so that the queue is not dependent on consensus at all,
  // but that requires a bit more work.
  OpId new_committed_op_id;
  OpId last_applied_op_id;
  for (PeerMessageQueueObserver* observer : copy) {
    observer->UpdateMajorityReplicated(
        majority_replicated_data, &new_committed_op_id, &last_applied_op_id);
  }

  {
    LockGuard lock(queue_lock_);
    if (!new_committed_op_id.empty() &&
        new_committed_op_id.index > queue_state_.committed_op_id.index &&
        !FLAGS_TEST_stop_committed_op_id_updation) {
      queue_state_.committed_op_id = new_committed_op_id;
    }
    queue_state_.last_applied_op_id.MakeAtLeast(last_applied_op_id);
    local_peer_->last_applied = queue_state_.last_applied_op_id;
    UpdateAllAppliedOpId(&queue_state_.all_applied_op_id);
  }
}

void PeerMessageQueue::NotifyObserversOfFailedFollower(const string& uuid,
                                                       const string& reason) {
  int64_t current_term;
  {
    LockGuard lock(queue_lock_);
    current_term = queue_state_.current_term;
  }
  NotifyObserversOfFailedFollower(uuid, current_term, reason);
}

void PeerMessageQueue::NotifyObserversOfFailedFollower(const string& uuid,
                                                       int64_t term,
                                                       const string& reason) {
  NotifyObservers("failed follower", [uuid, term, reason](PeerMessageQueueObserver* observer) {
    observer->NotifyFailedFollower(uuid, term, reason);
  });
}

bool PeerMessageQueue::CanPeerBeDormant(
    const TabletServerId& uuid, const std::optional<OpId>& sent_all_durable_op_id,
    uint64_t sst_files_soft_limit) const {
  LockGuard lock(queue_lock_);
  if (queue_state_.mode != Mode::LEADER) {
    return false;
  }
  auto* peer = FindPtrOrNull(peers_map_, uuid);
  if (!peer) {
    return false;
  }
  const auto& last_appended = queue_state_.last_appended;
  return !peer->is_new && peer->is_last_exchange_successful && !peer->needs_remote_bootstrap &&
         peer->member_type == PeerMemberType::VOTER &&
         peer->num_sst_files < sst_files_soft_limit && !peer->pending_post_split_compaction &&
         peer->last_received == last_appended && peer->last_durable == last_appended &&
         peer->last_known_committed_idx == last_appended.index &&
         queue_state_.committed_op_id == last_appended &&
         // Also requests the sync: an idle log is synced only on request, e.g. after bootstrap
         // replayed it.
         log_->WalState(last_appended) == log::WalEntryState::kDurable &&
         sent_all_durable_op_id.has_value() &&
         CoarseMonoClock::Now() >= last_append_time_ + FLAGS_raft_dormant_idle_ms * 1ms;
}

std::optional<MajorityLeases> PeerMessageQueue::MajorityLeasesFor(
    std::optional<int64_t> term, FreezeMajorityLeases freeze) {
  LockGuard lock(queue_lock_);
  if (queue_state_.mode != Mode::LEADER || (term && queue_state_.current_term != *term) ||
      majority_leases_frozen_) {
    return std::nullopt;
  }
  majority_leases_frozen_ = freeze.get();
  return MajorityLeases {
    .leader_lease_expiration = LeaderLeaseExpirationWatermark(),
    .ht_lease_expiration = HybridTimeLeaseExpirationWatermark(),
  };
}

void PeerMessageQueue::DormantPeerAcked(
    const TabletServerId& uuid, int64_t term, CoarseTimePoint lease_expiration,
    MicrosTime ht_lease_expiration) {
  LockGuard lock(queue_lock_);
  if (queue_state_.mode != Mode::LEADER || queue_state_.current_term != term) {
    return;
  }
  auto* peer = FindPtrOrNull(peers_map_, uuid);
  if (!peer) {
    return;
  }
  auto& lease = peer->leader_lease_expiration.last_received;
  lease = std::max(lease, lease_expiration);
  auto& ht_lease = peer->leader_ht_lease_expiration.last_received;
  ht_lease = std::max(ht_lease, ht_lease_expiration);
  peer->last_successful_communication_time = MonoTime::Now();
}

bool PeerMessageQueue::PeerAcceptedOurLease(const std::string& uuid) const {
  std::lock_guard lock(queue_lock_);
  TrackedPeer* peer = FindPtrOrNull(peers_map_, uuid);
  if (peer == nullptr) {
    return false;
  }

  return peer->leader_lease_expiration.last_received != CoarseTimePoint();
}

std::optional<CoarseTimePoint> PeerMessageQueue::PeerLeaderLeaseExpiration(
    const std::string& uuid) const {
  std::lock_guard lock(queue_lock_);
  TrackedPeer* peer = FindPtrOrNull(peers_map_, uuid);
  if (peer == nullptr || peer->leader_lease_expiration.last_received == CoarseTimePoint()) {
    return std::nullopt;
  }
  return peer->leader_lease_expiration.last_received;
}

bool PeerMessageQueue::CanPeerBecomeLeader(const std::string& peer_uuid) const {
  std::lock_guard lock(queue_lock_);
  TrackedPeer* peer = FindPtrOrNull(peers_map_, peer_uuid);
  if (peer == nullptr) {
    LOG(WARNING) << "Invalid peer UUID: " << peer_uuid;
    return false;
  }
  const bool peer_can_be_leader = peer->last_received >= queue_state_.majority_replicated_op_id;
  if (!peer_can_be_leader) {
    LOG(INFO) << Format(
        "Peer $0 cannot become Leader as it is not caught up: Majority OpId $1, Peer OpId $2",
        peer_uuid, queue_state_.majority_replicated_op_id, peer->last_received);
  }
  return peer_can_be_leader;
}

bool PeerMessageQueue::IsPeerLive(const std::string& peer_uuid) const {
  std::lock_guard lock(queue_lock_);
  TrackedPeer* peer = FindPtrOrNull(peers_map_, peer_uuid);
  // Untracked peers are treated as live so a just-added PRE_VOTER cannot race past this check
  // before the queue starts tracking it.
  if (peer == nullptr) {
    return true;
  }
  return MonoTime::Now().GetDeltaSince(peer->last_successful_communication_time).ToSeconds() <=
         FLAGS_follower_unavailable_considered_failed_sec;
}

OpId PeerMessageQueue::PeerLastReceivedOpId(const TabletServerId& uuid) const {
  std::lock_guard lock(queue_lock_);
  TrackedPeer* peer = FindPtrOrNull(peers_map_, uuid);
  if (peer == nullptr) {
    LOG(WARNING) << "Invalid peer UUID: " << uuid;
    return OpId::Min();
  }
  return peer->last_received;
}

string PeerMessageQueue::FindBestNewLeader() const {
  OpId highest_op_id = OpId::Min();
  std::vector<std::string> candidates;

  {
    std::lock_guard lock(queue_lock_);
    for (const auto& [peer_uuid, peer] : peers_map_) {
      if (local_peer_uuid_ == peer_uuid) {
        continue;
      }
      if (peer->member_type != VOTER) {
        continue;
      }
      if (highest_op_id > peer->last_received) {
        continue;
      } else if (highest_op_id == peer->last_received) {
        candidates.push_back(peer_uuid);
      } else {
        candidates = {peer_uuid};
        highest_op_id = peer->last_received;
      }
    }
  }

  if (candidates.empty()) {
    return {};
  }
  // Choose randomly among candidates at the same op id.
  return RandomElement(candidates);
}

PeerMessageQueue::~PeerMessageQueue() {
  Close();
}

string PeerMessageQueue::LogPrefix() const {
  LockGuard lock(queue_lock_);
  return LogPrefixUnlocked();
}

string PeerMessageQueue::LogPrefixUnlocked() const {
  // TODO: we should probably use an atomic here. We'll just annotate away the TSAN error for now,
  // since the worst case is a slightly out-of-date log message, and not very likely.
  Mode mode = ANNOTATE_UNPROTECTED_READ(queue_state_.mode);
  return Format("T $0 P $1 [$2]: ",
                tablet_id_,
                local_peer_uuid_,
                ModeToStr(mode));
}

string PeerMessageQueue::QueueState::ToString() const {
  return Format(
      "All replicated op: $0, Majority replicated op: $1, Committed index: $2, Last applied: $3, "
      "Last appended: $4, Current term: $5, Majority size: $6, State: $7, Mode: $8$9",
      /* 0 */ all_replicated_op_id,
      /* 1 */ majority_replicated_op_id,
      /* 2 */ committed_op_id,
      /* 3 */ last_applied_op_id,
      /* 4 */ last_appended,
      /* 5 */ current_term,
      /* 6 */ majority_size_,
      /* 7 */ StateToStr(state),
      /* 8 */ ModeToStr(mode),
      /* 9 */ active_config ? ", active raft config: " + active_config->ShortDebugString() : "");
}

size_t PeerMessageQueue::LogCacheSize() {
  return log_cache_.BytesUsed();
}

size_t PeerMessageQueue::EvictLogCache(size_t bytes_to_evict) {
  return log_cache_.EvictThroughOp(std::numeric_limits<int64_t>::max(), bytes_to_evict);
}

Result<OpId> PeerMessageQueue::LookupOpId(int64_t op_index) const {
  return log_cache_.LookupOpId(op_index);
}

void PeerMessageQueue::TrackOperationsMemory(const OpIds& op_ids) {
  log_cache_.TrackOperationsMemory(op_ids);
}

Result<OpId> PeerMessageQueue::TEST_GetLastOpIdWithType(
    int64_t max_allowed_index, OperationType op_type) {
  return log_cache_.TEST_GetLastOpIdWithType(max_allowed_index, op_type);
}

std::vector<FollowerCommunicationTime> PeerMessageQueue::GetFollowerCommunicationTimes() const {
  std::vector<FollowerCommunicationTime> result;
  std::lock_guard lock(queue_lock_);
  result.reserve(peers_map_.size());
  for (const auto& [peer_uuid, peer] : peers_map_) {
    if (peer_uuid == local_peer_uuid_) {
      continue;
    }
    result.emplace_back(peer_uuid, peer->last_successful_communication_time);
  }
  return result;
}

void PeerMessageQueue::SetNotificationStrandCgroup(Cgroup* cgroup) {
  notifications_strand_->SetTaskCgroup(cgroup);
}

void PeerMessageQueue::TEST_WaitForNotificationToFinish() {
  notifications_strand_->TEST_BusyWait();
}

} // namespace yb::consensus
