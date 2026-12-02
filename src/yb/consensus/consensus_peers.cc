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

#include "yb/consensus/consensus_peers.h"

#include <algorithm>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <boost/container/small_vector.hpp>

#include "yb/common/wire_protocol.h"

#include "yb/consensus/consensus.h"
#include "yb/consensus/consensus.proxy.h"
#include "yb/consensus/consensus_meta.h"
#include "yb/consensus/consensus_queue.h"
#include "yb/consensus/replicate_msgs_holder.h"
#include "yb/consensus/multi_raft_batcher.h"

#include "yb/rpc/periodic.h"
#include "yb/rpc/rpc_controller.h"
#include "yb/rpc/thread_per_core.h"

#include "yb/tablet/tablet_error.h"
#include "yb/tserver/tserver_error.h"

#include "yb/util/atomic.h"
#include "yb/util/backoff_waiter.h"
#include "yb/util/coro/fiber_wait.h"
#include "yb/util/dist_trace.h"
#include "yb/util/fault_injection.h"
#include "yb/util/flag_validators.h"
#include "yb/util/flags.h"
#include "yb/util/format.h"
#include "yb/util/logging.h"
#include "yb/util/monotime.h"
#include "yb/util/net/net_util.h"
#include "yb/util/scope_exit.h"
#include "yb/util/status_callback.h"
#include "yb/util/status_format.h"
#include "yb/util/status_log.h"
#include "yb/util/threadpool.h"
#include "yb/util/tsan_util.h"
#include "yb/util/url-coding.h"

using namespace std::literals;
using namespace std::placeholders;

DEFINE_UNKNOWN_int32(consensus_rpc_timeout_ms, 3000,
             "Timeout used for all consensus internal RPC communications.");
TAG_FLAG(consensus_rpc_timeout_ms, advanced);

DEFINE_UNKNOWN_int32(max_wait_for_processresponse_before_closing_ms,
             yb::RegularBuildVsSanitizers(5000, 60000),
             "Maximum amount of time we will wait in Peer::Close() for Peer::ProcessResponse() to "
             "finish before returning proceding to close the Peer and return");
TAG_FLAG(max_wait_for_processresponse_before_closing_ms, advanced);

DEFINE_RUNTIME_int32(consensus_max_outstanding_requests_per_peer, 1,
    "The most UpdateConsensus requests a leader keeps in flight to one peer. With more than one, "
    "the leader sends newly appended operations to a peer that is still processing earlier ones "
    "instead of waiting for their replies.");
TAG_FLAG(consensus_max_outstanding_requests_per_peer, advanced);
DEFINE_validator(consensus_max_outstanding_requests_per_peer, FLAG_RANGE_VALIDATOR(1, 64));

DEFINE_RUNTIME_bool(collect_update_consensus_traces, false,
    "If true, collected traces from followers for UpdateConsensus "
    "running on a different server. ");
TAG_FLAG(collect_update_consensus_traces, advanced);

DECLARE_int32(raft_heartbeat_interval_ms);

DECLARE_bool(enable_multi_raft_heartbeat_batcher);

DEFINE_test_flag(double, fault_crash_on_leader_request_fraction, 0.0,
                 "Fraction of the time when the leader will crash just before sending an "
                 "UpdateConsensus RPC.");

DEFINE_test_flag(int32, delay_removing_peer_with_failed_tablet_secs, 0,
                 "If greater than 0, Peer::ProcessResponse will sleep after receiving a response "
                 "indicating that a tablet is in the FAILED state, and before marking this peer "
                 "as failed.");

DEFINE_RUNTIME_int32(consensus_stuck_peer_call_threshold_ms, 10000 * yb::kTimeMultiplier,
    "Time to wait after timeout before considering an RPC call as stuck.");
TAG_FLAG(consensus_stuck_peer_call_threshold_ms, advanced);

DEFINE_RUNTIME_bool(consensus_force_recover_from_stuck_peer_call, false,
    "Set this flag to true in addition to consensus_stuck_peer_call_threshold_ms to automatically "
    "recover from stuck RPC call.");
TAG_FLAG(consensus_force_recover_from_stuck_peer_call, advanced);

// Allow for disabling remote bootstrap in unit tests where we want to test
// certain scenarios without triggering bootstrap of a remote peer.
DEFINE_test_flag(bool, enable_remote_bootstrap, true,
                 "Whether remote bootstrap will be initiated by the leader when it "
                 "detects that a follower is out of date or does not have a tablet "
                 "replica.");

DECLARE_int32(TEST_log_change_config_every_n);

DEFINE_test_flag(bool, skip_change_role, false,
    "When set, skip promoting PRE_[VOTER/OBSERVER] to VOTER/OBSERVER while preparing "
    "consensus requests for the peer. This would lead to the new peers getting stuck in "
    "the transitioning state.");

namespace yb {
namespace consensus {

using std::shared_ptr;
using std::string;
using rpc::Messenger;
using rpc::PeriodicTimer;

namespace {

int MaxOutstandingRequests() {
  return std::max(FLAGS_consensus_max_outstanding_requests_per_peer, 1);
}

constexpr int kNoPendingSignal = 0;

int PendingSignalValue(RequestTriggerMode mode) {
  return 1 + std::to_underlying(mode);
}

RequestTriggerMode PendingSignalMode(int value) {
  return static_cast<RequestTriggerMode>(value - 1);
}

} // namespace

Peer::Peer(
    const RaftPeerPB& peer_pb, string tablet_id, string leader_uuid, PeerProxyPtr proxy,
    PeerMessageQueue* queue, MultiRaftHeartbeatBatcherPtr multi_raft_batcher,
    ThreadPoolToken* raft_pool_token, Consensus* consensus, rpc::Messenger* messenger)
    : tablet_id_(std::move(tablet_id)),
      leader_uuid_(std::move(leader_uuid)),
      peer_pb_(peer_pb),
      proxy_(std::move(proxy)),
      queue_(queue),
      multi_raft_batcher_(std::move(multi_raft_batcher)),
      raft_pool_token_(raft_pool_token),
      consensus_(consensus),
      messenger_(messenger) {}

Status Peer::Init() {
  std::lock_guard lock(peer_lock_);
  queue_->TrackPeer(peer_pb_);
  // Capture a weak_ptr reference into the functor so it can safely handle
  // outliving the peer.
  std::weak_ptr<Peer> weak_peer = shared_from_this();
  heartbeater_ = PeriodicTimer::Create(
      messenger_,
      [weak_peer]() {
        if (auto p = weak_peer.lock()) {
          Status s = p->SignalRequest(RequestTriggerMode::kAlwaysSend);
        }
      },
      MonoDelta::FromMilliseconds(FLAGS_raft_heartbeat_interval_ms));
  heartbeater_->Start();
  state_ = kPeerStarted;
  return Status::OK();
}

bool Peer::LockPerformingUpdateOrDefer(
    std::unique_lock<AtomicTryMutex>* performing_update_lock, RequestTriggerMode* trigger_mode) {
  if (performing_update_lock->try_lock()) {
    return true;
  }
  if (MaxOutstandingRequests() <= 1) {
    return false;
  }
  UpdateAtomicMax(&pending_signal_, PendingSignalValue(*trigger_mode));
  // Retry in case the holder unlocked before seeing it.
  if (!performing_update_lock->try_lock()) {
    return false;
  }
  auto pending = pending_signal_.exchange(kNoPendingSignal, std::memory_order_acq_rel);
  if (pending != kNoPendingSignal) {
    *trigger_mode = std::max(*trigger_mode, PendingSignalMode(pending));
  }
  return true;
}

void Peer::UnlockPerformingUpdate(std::unique_lock<AtomicTryMutex>* performing_update_lock) {
  performing_update_lock->unlock();
  auto pending = pending_signal_.exchange(kNoPendingSignal, std::memory_order_acq_rel);
  if (pending != kNoPendingSignal) {
    Status s = SignalRequest(PendingSignalMode(pending));
  }
}

Status Peer::SignalRequest(RequestTriggerMode trigger_mode) {
  // If the peer is currently sending, return Status::OK().
  // If there are new requests in the queue we'll get them on ProcessResponse().
  auto performing_update_lock = LockPerformingUpdate(std::defer_lock);
  if (!LockPerformingUpdateOrDefer(&performing_update_lock, &trigger_mode)) {
    MaybeRecoverStuckCalls();
    TRACE("Could not get the lock to send update request for peer $0", peer_pb().permanent_uuid());
    return Status::OK();
  }

  bool send = true;
  {
    auto processing_lock = StartProcessingUnlocked();
    if (!processing_lock.owns_lock()) {
      return STATUS(IllegalState, "Peer was closed.");
    }

    // For the first request sent by the peer, we send it even if the queue is empty, which it will
    // always appear to be for the first request, since this is the negotiation round.
    if (PREDICT_FALSE(state_ == kPeerStarted)) {
      trigger_mode = RequestTriggerMode::kAlwaysSend;
      state_ = kPeerRunning;
    }
    DCHECK_EQ(state_, kPeerRunning);

    // If our last request generated an error, and this is not a normal heartbeat request (i.e.
    // we're not forcing a request even if the queue is empty, unlike we do during heartbeats),
    // then don't send the "per-RPC" request. Instead, we'll wait for the heartbeat.
    //
    // TODO: we could consider looking at the number of consecutive failed attempts, and instead of
    // ignoring the signal, ask the heartbeater to "expedite" the next heartbeat in order to achieve
    // something like exponential backoff after an error. As it is implemented today, any transient
    // error will result in a latency blip as long as the heartbeat period.
    if ((failed_attempts_ > 0 && trigger_mode == RequestTriggerMode::kNonEmptyOnly) ||
        !CanSendUnlocked()) {
      send = false;
    } else {
      using_thread_pool_.fetch_add(1, std::memory_order_acq_rel);
    }
  }
  if (!send) {
    UnlockPerformingUpdate(&performing_update_lock);
    return Status::OK();
  }
  if (coro::OnFiber()) {
    // Thread-per-core: build and send the request on the calling shard fiber instead of waking a
    // raft pool thread; the RPC itself is asynchronous. using_thread_pool_ only covers the hand-off
    // (Close() waits for it while holding peer_lock_, which SendNextRequest takes), so drop it
    // first. SendNextRequest adopts the lock.
    using_thread_pool_.fetch_sub(1, std::memory_order_acq_rel);
    performing_update_lock.release();
    SendNextRequest(trigger_mode);
    return Status::OK();
  }
  auto status = raft_pool_token_->SubmitFunc(
      std::bind(&Peer::SendNextRequest, shared_from_this(), trigger_mode));
  using_thread_pool_.fetch_sub(1, std::memory_order_acq_rel);
  if (status.ok()) {
    performing_update_lock.release();
  }
  return status;
}

bool Peer::CanSendUnlocked() const {
  // A pipelined call only continues ones that went through, and only while there is room.
  return num_outstanding_ < static_cast<size_t>(MaxOutstandingRequests()) &&
         (num_outstanding_current_ == 0 || failed_attempts_ == 0);
}

void Peer::MaybeRecoverStuckCalls() {
  // In production, we have seen some cases where OutboundCall is stuck in SENT state and there is
  // no callback invoked for the call. When FLAGS_consensus_stuck_peer_call_threshold_ms config is
  // set, we try to detect this situation. And if FLAGS_consensus_force_recover_from_stuck_peer_call
  // config is set to true, then we will mark the outstanding call as failed. Note: if there is no
  // outstanding call in controller or timeout is not initialized, then we won't be able to recover
  // it (we didn't see this situation in production).
  if (FLAGS_consensus_stuck_peer_call_threshold_ms <= 0) {
    return;
  }
  const auto now = CoarseMonoClock::Now();
  auto next_check = next_stuck_check_time_.load(std::memory_order_acquire);
  if (now < next_check ||
      !next_stuck_check_time_.compare_exchange_strong(
          next_check, now + 1s, std::memory_order_acq_rel)) {
    return;
  }
  const MonoDelta stuck_threshold = FLAGS_consensus_stuck_peer_call_threshold_ms * 1ms;
  boost::container::small_vector<rpc::RpcController*, 4> stuck;
  auto check = [this, now, stuck_threshold, &stuck](
      rpc::RpcController* controller, CoarseTimePoint start_time) {
    auto timeout = controller->timeout();
    if (!timeout.Initialized() || start_time == CoarseTimePoint::min() ||
        now <= start_time + stuck_threshold + timeout || controller->finished()) {
      return;
    }
    YB_LOG_WITH_PREFIX_EVERY_N_SECS(DFATAL, 1) << Format(
        "Found an RPC call in stuck state - timeout: $0, last_rpc_start_time: $1, "
        "stuck threshold: $2, force recover: $3, call state: $4",
        timeout, start_time, stuck_threshold,
        FLAGS_consensus_force_recover_from_stuck_peer_call, controller->CallStateDebugString());
    stuck.push_back(controller);
  };
  {
    std::lock_guard lock(peer_lock_);
    for (const auto& call : calls_) {
      if (call->in_flight) {
        check(&call->controller, call->start_time);
      }
    }
  }
  check(&controller_, last_rpc_start_time_.load(std::memory_order_acquire));
  if (FLAGS_consensus_force_recover_from_stuck_peer_call) {
    for (auto* controller : stuck) {
      controller->MarkCallAsFailed();
    }
  }
}

void Peer::DumpToHtml(std::ostream& out) const {
  const auto peer_pb_str = EscapeForHtmlToString("Peer PB: " + peer_pb_.DebugString());
  out << "Peer:" << std::endl;
  std::lock_guard lock(peer_lock_);
  auto oldest_call_start_time = CoarseTimePoint::max();
  for (const auto& call : calls_) {
    if (call->in_flight) {
      oldest_call_start_time = std::min(oldest_call_start_time, call->start_time);
    }
  }
  out << Format(
             "<ul><li>$0</li><li>$1</li><li>$2</li><li>$3</li><li>$4</li><li>$5</li></ul>",
             EscapeForHtmlToString(Format("State: $0", state_)),
             EscapeForHtmlToString(Format("Current Heartbeat Id: $0", cur_heartbeat_id_)),
             EscapeForHtmlToString(Format("Failed Attempts: $0", failed_attempts_)),
             EscapeForHtmlToString(Format(
                 "Last RPC start time: $0",
                 num_outstanding_ ? oldest_call_start_time
                                  : last_rpc_start_time_.load(std::memory_order_acquire))),
             EscapeForHtmlToString(
                 Format("WaitingForRPCResponse: $0", num_outstanding_)),
             peer_pb_str)
      << std::endl;
}

Peer::UpdateCall* Peer::AcquireCall() {
  if (free_calls_.empty()) {
    calls_.push_back(std::make_unique<UpdateCall>());
    return calls_.back().get();
  }
  auto* call = free_calls_.back();
  free_calls_.pop_back();
  return call;
}

void Peer::ReleaseCall(UpdateCall* call) {
  free_calls_.push_back(call);
}

void Peer::SendNextRequest(RequestTriggerMode trigger_mode) {
  DCHECK(performing_update_mutex_.is_locked()) << "Cannot send request";
  auto performing_update_lock = LockPerformingUpdate(std::adopt_lock);
  DoSendNextRequest(trigger_mode, &performing_update_lock);
  if (performing_update_lock.owns_lock()) {
    UnlockPerformingUpdate(&performing_update_lock);
  }
}

void Peer::DoSendNextRequest(
    RequestTriggerMode trigger_mode, std::unique_lock<AtomicTryMutex>* performing_update_lock) {
  // TODO(#16670): give consensus its own root trace.
  auto detach_token = dist_trace::DetachTraceContext();
  auto retain_self = shared_from_this();
  // peer_lock_ is held while RequestForPeer may read the WAL from disk.
  coro::ScopedFiberNoPark no_park;

  auto processing_lock = StartProcessingUnlocked();
  if (!processing_lock.owns_lock() || !CanSendUnlocked()) {
    return;
  }
  DCHECK(!pipeline_full_);

  const bool pipelined = num_outstanding_current_ > 0;
  auto* call = AcquireCall();
  call->arena.Reset(ResetMode::kKeepFirst);
  call->request = call->arena.NewObject<LWConsensusRequestPB>(&call->arena);
  call->response = call->arena.NewObject<LWConsensusResponsePB>(&call->arena);
  call->info = PeerRequestInfo();
  if (pipelined) {
    call->info.pipelined_from_index = pipeline_next_index_;
  }
  auto* request = call->request;

  // The peer has no pending request nor is sending: send the request.
  bool needs_remote_bootstrap = false;
  bool last_exchange_successful = false;
  bool batch_reaches_majority_replicated = false;
  PeerMemberType member_type = PeerMemberType::UNKNOWN_MEMBER_TYPE;
  LWReplicateMsgsHolder msgs_holder;
  Status s = queue_->RequestForPeer(
      peer_pb_.permanent_uuid(), request, &msgs_holder, &needs_remote_bootstrap,
      &member_type, &last_exchange_successful, &batch_reaches_majority_replicated, &call->info);
  int64_t commit_index_after = request->has_committed_op_id() ?
      request->committed_op_id().index() : kMinimumOpIdIndex;

  if (PREDICT_FALSE(!s.ok())) {
    ReleaseCall(call);
    LOG_WITH_PREFIX(INFO) << "Could not obtain request from queue for peer: " << s;
    return;
  }

  if (pipelined && request->ops().empty()) {
    ReleaseCall(call);
    return;
  }

  if (PREDICT_FALSE(needs_remote_bootstrap)) {
    ReleaseCall(call);
    Status status;
    if (!FLAGS_TEST_enable_remote_bootstrap) {
      failed_attempts_++;
      status = STATUS(NotSupported, "remote bootstrap is disabled");
    } else {
      status = queue_->GetRemoteBootstrapRequestForPeer(peer_pb_.permanent_uuid(), &rb_request_);
      if (!consensus_->split_parent_tablet_id().empty()) {
        rb_request_.set_split_parent_tablet_id(consensus_->split_parent_tablet_id());
      }

      auto clone_source_info = consensus_->clone_source_info();
      if (clone_source_info) {
        rb_request_.set_clone_source_seq_no(clone_source_info->seq_no);
        rb_request_.set_clone_source_tablet_id(clone_source_info->tablet_id);
      }
    }
    if (!status.ok()) {
      LOG_WITH_PREFIX(WARNING) << "Unable to generate remote bootstrap request for peer: "
                               << status;
      return;
    }

    using_thread_pool_.fetch_add(1, std::memory_order_acq_rel);
    s = SendRemoteBootstrapRequest();
    using_thread_pool_.fetch_sub(1, std::memory_order_acq_rel);
    if (s.ok()) {
      performing_update_lock->release();
    }
    return;
  }

  // Promote PRE_VOTER / PRE_OBSERVER only once the packed UpdateConsensus batch would catch the
  // peer up through the current majority_replicated_op_id. Promoting earlier can grow quorum
  // while the peer still needs WAL that may be GC'd.
  if (last_exchange_successful &&
      batch_reaches_majority_replicated &&
      (member_type == PeerMemberType::PRE_VOTER || member_type == PeerMemberType::PRE_OBSERVER)) {
    if (PREDICT_FALSE(FLAGS_TEST_skip_change_role)) {
      LOG_WITH_PREFIX(INFO)
          << "Not changing role because flag FLAGS_TEST_skip_change_role is set";
    } else if (PREDICT_TRUE(consensus_)) {
      ReleaseCall(call);
      if (coro::InFiber()) {
        // Inline on a shard the caller may hold locks that ChangeConfig takes: PeerManager's
        // SignalRequest holds its mutex, which ChangeConfig takes again to update the peers.
        using_thread_pool_.fetch_add(1, std::memory_order_acq_rel);
        processing_lock.unlock();
        performing_update_lock->unlock();
        auto status = raft_pool_token_->SubmitFunc(std::bind(&Peer::PromotePeer, retain_self));
        using_thread_pool_.fetch_sub(1, std::memory_order_acq_rel);
        WARN_NOT_OK(status, LogPrefix() + "Unable to submit peer promotion");
        return;
      }
      // Remove these here, before we drop the locks.
      processing_lock.unlock();
      performing_update_lock->unlock();
      PromotePeer();
      return;
    }
  }

  if (request->tablet_id().empty()) {
    request->ref_tablet_id(tablet_id_);
    request->ref_caller_uuid(leader_uuid_);
    request->ref_dest_uuid(peer_pb_.permanent_uuid());
  }

  const bool req_is_heartbeat = request->ops().empty() &&
                                commit_index_after <= last_sent_committed_index_;

  // If the queue is empty, check if we were told to send a status-only message (which is what
  // happens during heartbeats). If not, just return.
  if (PREDICT_FALSE(req_is_heartbeat && trigger_mode == RequestTriggerMode::kNonEmptyOnly)) {
    ReleaseCall(call);
    queue_->RequestWasNotSent(peer_pb_.permanent_uuid());
    return;
  }

  // If we're actually sending ops there's no need to heartbeat for a while, reset the heartbeater.
  if (!req_is_heartbeat) {
    heartbeater_->Snooze();
  }

  MAYBE_FAULT(FLAGS_TEST_fault_crash_on_leader_request_fraction);

  // Heartbeat batching allows for network layer savings by reducing CPU cycles
  // spent on computing state, context switching (sending/receiving RPC's)
  // and serializing/deserializing protobufs.
  if (req_is_heartbeat && multi_raft_batcher_
      && FLAGS_enable_multi_raft_heartbeat_batcher) {
    auto performing_heartbeat_lock = LockPerformingHeartbeat(std::try_to_lock);
    if (!performing_heartbeat_lock.owns_lock()) {
      // Outstanding heartbeat already in flight so don't schedule another.
      ReleaseCall(call);
      return;
    }

    // TODO(lw_uc) support multiraft heartbeat with LW
    request->ToGoogleProtobuf(&heartbeat_request_);
    call->response->ToGoogleProtobuf(&heartbeat_response_);
    heartbeat_info_ = call->info;
    last_sent_committed_index_ = commit_index_after;
    cur_heartbeat_id_++;
    ReleaseCall(call);
    processing_lock.unlock();
    UnlockPerformingUpdate(performing_update_lock);
    performing_heartbeat_lock.release();
    multi_raft_batcher_->AddRequestToBatch(
        &heartbeat_request_, &heartbeat_response_,
        std::bind(&Peer::ProcessHeartbeatResponse, retain_self, _1));
    return;
  }

  TracePtr trace(Trace::CurrentTrace());
  if (trace && FLAGS_collect_update_consensus_traces) {
    request->set_trace_requested(true);
  }
  if (pipelined) {
    request->set_pipelined(true);
  }
  // The minimum_viable_heartbeat_ represents the
  // heartbeat that is sent immediately following this op.
  // Any heartbeats which are outstanding are considered no longer viable.
  // It's simpler for us to drop the responses for these heartbeats
  // rather than attempt to ensure we process the responses of the outstanding heartbeat
  // and this new request in the same order they were received by the remote peer.
  // TODO: Remove batched but unsent heartbeats (in the respective MultiRaftBatcher) in this case
  minimum_viable_heartbeat_ = cur_heartbeat_id_ + 1;

  call->generation = generation_;
  call->sequence = ++last_sent_sequence_;
  call->start_time = CoarseMonoClock::now();
  call->in_flight = true;
  ++num_outstanding_;
  ++num_outstanding_current_;
  pipeline_next_index_ = call->info.next_index;
  last_sent_committed_index_ = commit_index_after;
  // Without room for another call, the calls in flight keep performing_update_mutex_ until the
  // first reply.
  pipeline_full_ = !CanSendUnlocked();
  if (pipeline_full_) {
    performing_update_lock->release();
  }
  processing_lock.unlock();
  call->controller.set_invoke_callback_mode(rpc::InvokeCallbackMode::kThreadPoolHigh);
  call->controller.set_callback_on_shard_fiber(rpc::ThreadPerCoreEnabled());
  proxy_->UpdateAsync(request, trigger_mode, call->response, &call->controller,
                      std::bind(&Peer::ProcessResponse, retain_self, call, trace));
}

void Peer::PromotePeer() {
  auto uuid = peer_pb_.permanent_uuid();
  consensus::ChangeConfigRequestPB req;

  req.set_tablet_id(tablet_id_);
  req.set_type(consensus::CHANGE_ROLE);
  RaftPeerPB* peer = req.mutable_server();
  peer->set_permanent_uuid(peer_pb_.permanent_uuid());

  std::optional<tserver::TabletServerErrorPB::Code> error_code;

  // If another ChangeConfig is being processed, our request will be rejected.
  YB_LOG_EVERY_N(INFO, FLAGS_TEST_log_change_config_every_n)
      << "Sending ChangeConfig request to promote peer";
  auto status = consensus_->ChangeConfig(req, &DoNothingStatusCB, &error_code);
  if (PREDICT_FALSE(!status.ok())) {
    YB_LOG_EVERY_N(INFO, FLAGS_TEST_log_change_config_every_n)
        << "Unable to change role for peer " << uuid << ": " << status;
    // Since we released the semaphore, we need to call SignalRequest again to send a message
    status = SignalRequest(RequestTriggerMode::kAlwaysSend);
    if (PREDICT_FALSE(!status.ok())) {
      LOG(WARNING) << "Unexpected error when trying to send request: "
                   << status;
    }
  }
}

std::unique_lock<simple_spinlock> Peer::StartProcessingUnlocked() {
  std::unique_lock<simple_spinlock> lock(peer_lock_);

  if (state_ == kPeerClosed) {
    lock.unlock();
  }

  return lock;
}

bool Peer::ProcessResponseWithStatus(const Status& status,
                                     LWConsensusResponsePB* response,
                                     PeerRequestInfo* request) {
  if (!status.ok()) {
    if (status.IsRemoteError()) {
      // Most controller errors are caused by network issues or corner cases like shutdown and
      // failure to serialize a protobuf. Therefore, we generally consider these errors to indicate
      // an unreachable peer.  However, a RemoteError wraps some other error propagated from the
      // remote peer, so we know the remote is alive. Therefore, we will let the queue know that the
      // remote is responsive.
      queue_->NotifyPeerIsResponsiveDespiteError(peer_pb_.permanent_uuid());
    }
    ProcessResponseError(status);
    return false;
  }

  if (response->has_propagated_hybrid_time()) {
    queue_->clock()->Update(HybridTime(response->propagated_hybrid_time()));
  }

  // We should try to evict a follower which returns a WRONG UUID error.
  if (response->has_error() &&
      response->error().code() == tserver::TabletServerErrorPB::WRONG_SERVER_UUID) {
    queue_->NotifyObserversOfFailedFollower(
        peer_pb_.permanent_uuid(),
        Format("Leader communication with peer $0 received error $1, will try to "
               "evict peer", peer_pb_.permanent_uuid(),
               response->error().ShortDebugString()));
    ProcessResponseError(StatusFromPB(response->error().status()));
    return false;
  }

  auto s = ResponseStatus(*response);
  if (!s.ok() &&
      tserver::TabletServerError(s) == tserver::TabletServerErrorPB::TABLET_NOT_RUNNING &&
      tablet::RaftGroupStateError(s) == tablet::RaftGroupStatePB::FAILED) {
    if (PREDICT_FALSE(FLAGS_TEST_delay_removing_peer_with_failed_tablet_secs > 0)) {
      LOG(INFO) << "TEST: Sleeping for " << FLAGS_TEST_delay_removing_peer_with_failed_tablet_secs
                << " seconds";
      SleepFor(MonoDelta::FromSeconds(FLAGS_TEST_delay_removing_peer_with_failed_tablet_secs));
    }
    queue_->NotifyObserversOfFailedFollower(
        peer_pb_.permanent_uuid(),
        Format("Tablet in peer $0 is in FAILED state, will try to evict peer",
               peer_pb_.permanent_uuid()));
    ProcessResponseError(StatusFromPB(response->error().status()));
  }

  // Response should be either error or status.
  LOG_IF(DFATAL, response->has_error() == response->has_status())
    << "Invalid response: " << response->ShortDebugString();

  // Pass through errors we can respond to, like not found, since in that case
  // we will need to remotely bootstrap. TODO: Handle DELETED response once implemented.
  if ((response->has_error() &&
      response->error().code() != tserver::TabletServerErrorPB::TABLET_NOT_FOUND) ||
      (response->status().has_error() &&
          response->status().error().code() == consensus::ConsensusErrorPB::CANNOT_PREPARE)) {
    // Again, let the queue know that the remote is still responsive, since we will not be sending
    // this error response through to the queue.
    queue_->NotifyPeerIsResponsiveDespiteError(peer_pb_.permanent_uuid());
    ProcessResponseError(StatusFromPB(response->error().status()));
    return false;
  }

  failed_attempts_ = 0;
  return queue_->ResponseFromPeer(peer_pb_.permanent_uuid(), *response, request);
}

void Peer::ProcessResponse(UpdateCall* call, TracePtr trace) {
  ADOPT_TRACE(trace.get());
  auto status = call->controller.status();
  if (status.ok()) {
    status = call->controller.thread_pool_failure();
  }

  if (call->response->has_trace_buffer()) {
    TRACE(
        "Received response from $0:\nBEGIN UpdateConsensus\n$1END UpdateConsensus",
        peer_pb_.permanent_uuid(), call->response->trace_buffer().ToBuffer());
  }
  // Another fiber of this shard may be spinning on peer_lock_ to process another reply.
  coro::ScopedFiberNoPark no_park;
  auto performing_update_lock = LockPerformingUpdate(std::defer_lock);
  std::unique_lock processing_lock(peer_lock_);
  if (pipeline_full_) {
    pipeline_full_ = false;
    performing_update_lock = LockPerformingUpdate(std::adopt_lock);
  }
  DCHECK(call->in_flight);
  call->in_flight = false;
  call->controller.Reset();
  --num_outstanding_;
  const bool current_generation = call->generation == generation_;
  if (current_generation) {
    --num_outstanding_current_;
  }
  bool more_pending = false;
  if (state_ != kPeerClosed && current_generation && call->sequence > last_processed_sequence_) {
    last_processed_sequence_ = call->sequence;
    more_pending = ProcessResponseWithStatus(status, call->response, &call->info);
    if (!call->info.fully_acked) {
      // The pipelined calls after this one assumed it would go through.
      ++generation_;
      num_outstanding_current_ = 0;
    }
  }
  ReleaseCall(call);
  if (state_ == kPeerClosed) {
    return;
  }

  auto trigger_mode = RequestTriggerMode::kAlwaysSend;
  if (more_pending && !performing_update_lock.owns_lock() &&
      !LockPerformingUpdateOrDefer(&performing_update_lock, &trigger_mode)) {
    return;
  }
  processing_lock.unlock();
  if (!more_pending) {
    if (performing_update_lock.owns_lock()) {
      UnlockPerformingUpdate(&performing_update_lock);
    }
    return;
  }
  performing_update_lock.release();
  SendNextRequest(trigger_mode);
}

void Peer::ProcessHeartbeatResponse(const Status& status) {
  DCHECK(performing_heartbeat_mutex_.is_locked()) << "Got a heartbeat when nothing was pending.";
  DCHECK(heartbeat_request_.ops().empty()) << "Got a heartbeat with a non-zero number of ops.";

  coro::ScopedFiberNoPark no_park;
  auto performing_heartbeat_lock = LockPerformingHeartbeat(std::adopt_lock);
  auto processing_lock = StartProcessingUnlocked();
  if (!processing_lock.owns_lock()) {
    return;
  }

  if (cur_heartbeat_id_ < minimum_viable_heartbeat_) {
    // If we receive a response from a heartbeat that was sent before a valid op
    // then we should discard it as the op is more recent and the heartbeat should not
    // be modifying any state.
    // TODO: Add a metric to track the frequency of this
    return;
  }

  // TODO(lw_uc) support multiraft heartbeat with LW
  auto lw_response = rpc::CopySharedMessage(heartbeat_response_);
  bool more_pending = ProcessResponseWithStatus(status, lw_response.get(), &heartbeat_info_);

  if (more_pending) {
    auto performing_update_lock = LockPerformingUpdate(std::try_to_lock);
    if (!performing_update_lock.owns_lock()) {
      return;
    }
    performing_heartbeat_lock.unlock();
    processing_lock.unlock();
    performing_update_lock.release();
    SendNextRequest(RequestTriggerMode::kAlwaysSend);
  }
}

Status Peer::SendRemoteBootstrapRequest() {
  YB_LOG_WITH_PREFIX_EVERY_N_SECS(INFO, 30) << "Sending request to remotely bootstrap";
  controller_.set_invoke_callback_mode(rpc::InvokeCallbackMode::kThreadPoolNormal);
  // The peer answers only once it has been promoted, which needs this call to end first. The
  // controller used to be shared with UpdateConsensus and kept its timeout.
  controller_.set_timeout(MonoDelta::FromMilliseconds(FLAGS_consensus_rpc_timeout_ms));
  return raft_pool_token_->SubmitFunc([retain_self = shared_from_this()]() {
    retain_self->last_rpc_start_time_.store(CoarseMonoClock::now(), std::memory_order_release);
    retain_self->proxy_->StartRemoteBootstrap(
      &retain_self->rb_request_, &retain_self->rb_response_, &retain_self->controller_,
      std::bind(&Peer::ProcessRemoteBootstrapResponse, retain_self));
  });
}

void Peer::ProcessRemoteBootstrapResponse() {
  Status status = controller_.status();
  last_rpc_start_time_.store(CoarseTimePoint::min(), std::memory_order_release);
  controller_.Reset();
  // Signals during the request wait for the next heartbeat, which paces the retries.
  pending_signal_.store(kNoPendingSignal, std::memory_order_release);

  auto performing_update_lock = LockPerformingUpdate(std::adopt_lock);
  auto processing_lock = StartProcessingUnlocked();
  if (!processing_lock.owns_lock()) {
    return;
  }

  if (!status.ok()) {
    YB_LOG_WITH_PREFIX_EVERY_N_SECS(WARNING, 30)
        << "Unable to begin remote bootstrap on peer: " << status;
    return;
  }

  if (rb_response_.has_error()) {
    const auto error_code = rb_response_.error().code();
    if (
        error_code == tserver::TabletServerErrorPB::ALREADY_IN_PROGRESS ||
        error_code == tserver::TabletServerErrorPB::TABLET_SPLIT_PARENT_STILL_LIVE) {
      queue_->NotifyPeerIsResponsiveDespiteError(peer_pb_.permanent_uuid());
      YB_LOG_WITH_PREFIX_EVERY_N_SECS(WARNING, 30)
        << ":::Unable to begin remote bootstrap on peer: " << rb_response_.ShortDebugString();
      return;
    }

    LOG_WITH_PREFIX(WARNING) << "Unable to begin remote bootstrap on peer: "
                             << rb_response_.ShortDebugString();

    // If an attempt to bootstrap with a non-leader peer as rbs source resulted in a failure,
    // increment the corresponding count.
    if (!rb_request_.is_served_by_tablet_leader()) {
      queue_->IncrementFailedBootstrapAttemptsFromNonLeader(peer_pb_.permanent_uuid());
    }
  }
  // If the bootstrap of a new peer resulted in a success, we wouldn't reach here as the exisiting
  // connection with the new PRE_VOTER peer would have been closed, and a new entry of type VOTER
  // would have been made for the peer. It happens as part of ChangeConfig request initiated by
  // the new peer at the end of RBS.
}

void Peer::ProcessResponseError(const Status& status) {
  DCHECK(peer_lock_.is_locked());
  failed_attempts_++;
  YB_LOG_WITH_PREFIX_EVERY_N_SECS(WARNING, 5) << "Couldn't send request. "
      << " Status: " << status.ToString() << ". Retrying in the next heartbeat period."
      << " Already tried " << failed_attempts_ << " times. State: " << state_;
}

string Peer::LogPrefix() const {
  return Format("T $0 P $1 -> Peer $2 ($3, $4): ",
                tablet_id_, leader_uuid_, peer_pb_.permanent_uuid(),
                peer_pb_.last_known_private_addr(), peer_pb_.last_known_broadcast_addr());
}

void Peer::Close() {
  if (heartbeater_) {
    heartbeater_->Stop();
  }

  // If the peer is already closed return.
  {
    std::lock_guard processing_lock(peer_lock_);
    if (using_thread_pool_.load(std::memory_order_acquire) > 0) {
      auto deadline = std::chrono::steady_clock::now() +
                      FLAGS_max_wait_for_processresponse_before_closing_ms * 1ms;
      BackoffWaiter waiter(deadline, 100ms);
      while (using_thread_pool_.load(std::memory_order_acquire) > 0) {
        if (!waiter.Wait()) {
          LOG_WITH_PREFIX(DFATAL)
              << "Timed out waiting for ThreadPoolToken::SubmitFunc() to finish. "
              << "Number of pending calls: " << using_thread_pool_.load(std::memory_order_acquire);
          break;
        }
      }
    }
    if (state_ == kPeerClosed) {
      return;
    }
    DCHECK(state_ == kPeerRunning || state_ == kPeerStarted) << "Unexpected state: " << state_;
    state_ = kPeerClosed;
    LOG_WITH_PREFIX(INFO) << "Closing peer";
  }

  auto retain_self = shared_from_this();

  queue_->UntrackPeer(peer_pb_.permanent_uuid());
}

Peer::~Peer() {
  std::lock_guard processing_lock(peer_lock_);
  CHECK_EQ(state_, kPeerClosed) << "Peer cannot be implicitly closed";
}

RpcPeerProxy::RpcPeerProxy(HostPort hostport, ConsensusServiceProxyPtr consensus_proxy)
    : hostport_(std::move(hostport)), consensus_proxy_(std::move(consensus_proxy)) {
}

void RpcPeerProxy::UpdateAsync(const LWConsensusRequestPB* request,
                               RequestTriggerMode trigger_mode,
                               LWConsensusResponsePB* response,
                               rpc::RpcController* controller,
                               const rpc::ResponseCallback& callback) {
  controller->set_timeout(MonoDelta::FromMilliseconds(FLAGS_consensus_rpc_timeout_ms));
  consensus_proxy_->UpdateConsensusAsync(*request, response, controller, callback);
}

void RpcPeerProxy::RequestConsensusVoteAsync(
    const VoteRequestPB* request, VoteResponsePB* response, rpc::RpcController* controller,
    const rpc::ResponseCallback& callback) {
  consensus_proxy_->RequestConsensusVoteAsync(*request, response, controller, callback);
}

void RpcPeerProxy::RunLeaderElectionAsync(const RunLeaderElectionRequestPB* request,
                                          RunLeaderElectionResponsePB* response,
                                          rpc::RpcController* controller,
                                          const rpc::ResponseCallback& callback) {
  controller->set_timeout(MonoDelta::FromMilliseconds(FLAGS_consensus_rpc_timeout_ms));
  consensus_proxy_->RunLeaderElectionAsync(*request, response, controller, callback);
}

void RpcPeerProxy::LeaderElectionLostAsync(
    const LeaderElectionLostRequestPB* request, LeaderElectionLostResponsePB* response,
    rpc::RpcController* controller, const rpc::ResponseCallback& callback) {
  consensus_proxy_->LeaderElectionLostAsync(*request, response, controller, callback);
}

void RpcPeerProxy::StartRemoteBootstrap(
    const StartRemoteBootstrapRequestPB* request, StartRemoteBootstrapResponsePB* response,
    rpc::RpcController* controller, const rpc::ResponseCallback& callback) {
  consensus_proxy_->StartRemoteBootstrapAsync(*request, response, controller, callback);
}

RpcPeerProxy::~RpcPeerProxy() {}

RpcPeerProxyFactory::RpcPeerProxyFactory(
    Messenger* messenger, rpc::ProxyCache* proxy_cache, CloudInfoPB from)
    : messenger_(messenger), proxy_cache_(proxy_cache), from_(std::move(from)) {}

PeerProxyPtr RpcPeerProxyFactory::NewProxy(const RaftPeerPB& peer_pb) {
  auto hostport = HostPortFromPB(DesiredHostPort(peer_pb, from_));
  auto proxy = std::make_unique<ConsensusServiceProxy>(proxy_cache_, hostport);
  return std::make_unique<RpcPeerProxy>(std::move(hostport), std::move(proxy));
}

RpcPeerProxyFactory::~RpcPeerProxyFactory() {}

rpc::Messenger* RpcPeerProxyFactory::messenger() const { return messenger_; }

struct GetNodeInstanceRequest {
  GetNodeInstanceRequestPB req;
  GetNodeInstanceResponsePB resp;
  rpc::RpcController controller;
  ConsensusServiceProxy proxy;

  GetNodeInstanceRequest(rpc::ProxyCache* proxy_cache, const HostPort& hostport)
      : proxy(proxy_cache, hostport) {}
};

Status SetPermanentUuidForRemotePeer(
    rpc::ProxyCache* proxy_cache,
    std::chrono::steady_clock::duration timeout,
    const std::vector<HostPort>& endpoints,
    RaftPeerPB* remote_peer) {

  DCHECK(!remote_peer->has_permanent_uuid());
  auto deadline = std::chrono::steady_clock::now() + timeout;

  std::vector<GetNodeInstanceRequest> requests;
  requests.reserve(endpoints.size());
  for (const auto& hp : endpoints) {
    requests.emplace_back(proxy_cache, hp);
  }

  CountDownLatch latch(requests.size());
  const auto kMaxWait = 10s;
  BackoffWaiter waiter(deadline, kMaxWait);
  for (;;) {
    latch.Reset(requests.size());
    std::atomic<GetNodeInstanceRequest*> last_reply{nullptr};
    for (auto& request : requests) {
      request.controller.Reset();
      request.controller.set_timeout(kMaxWait);
      VLOG(2) << "Getting uuid from remote peer. Request: " << request.req.ShortDebugString();

      request.proxy.GetNodeInstanceAsync(
          request.req, &request.resp, &request.controller,
          [&latch, &request, &last_reply] {
        if (!request.controller.status().IsTimedOut()) {
          last_reply.store(&request, std::memory_order_release);
        }
        latch.CountDown();
      });
    }

    latch.Wait();

    for (auto& request : requests) {
      auto status = request.controller.status();
      if (status.ok()) {
        remote_peer->set_permanent_uuid(request.resp.node_instance().permanent_uuid());
        remote_peer->set_member_type(PeerMemberType::VOTER);
        if (request.resp.has_registration()) {
          CopyRegistration(request.resp.registration(), remote_peer);
        } else {
          // Required for backward compatibility.
          HostPortsToPBs(endpoints, remote_peer->mutable_last_known_private_addr());
        }
        return Status::OK();
      }
    }

    auto* last_reply_value = last_reply.load(std::memory_order_acquire);
    if (last_reply_value == nullptr) {
      last_reply_value = &requests.front();
    }

    LOG(WARNING) << "Error getting permanent uuid from config peer " << yb::ToString(endpoints)
                 << ": " << last_reply_value->controller.status();

    if (last_reply_value->controller.status().IsAborted()) {
      return last_reply_value->controller.status();
    }

    if (!waiter.Wait()) {
      return STATUS_FORMAT(
          TimedOut, "Getting permanent uuid from $0 timed out after $1: $2",
          endpoints, timeout, last_reply_value->controller.status());
    }

    LOG(INFO) << "Retrying to get permanent uuid for remote peer: "
              << yb::ToString(endpoints) << " attempt: " << waiter.attempt();
  }
}

}  // namespace consensus
}  // namespace yb
