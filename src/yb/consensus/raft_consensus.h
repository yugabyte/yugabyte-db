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

#pragma once

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "yb/common/entity_ids_types.h"
#include "yb/common/opid.h"

#include "yb/consensus/consensus.h"
#include "yb/consensus/consensus.pb.h"
#include "yb/consensus/consensus_meta.h"
#include "yb/consensus/consensus_queue.h"
#include "yb/consensus/multi_raft_batcher.h"

#include "yb/gutil/callback.h"

#include "yb/rpc/scheduler.h"

#include "yb/util/atomic.h"
#include "yb/util/locks.h"
#include "yb/util/random.h"

DECLARE_int32(leader_lease_duration_ms);
DECLARE_int32(ht_lease_duration_ms);

namespace yb {

class Cgroup;
class Counter;
class HostPort;
class ThreadPool;
class ThreadPoolToken;

namespace server {
class Clock;
}

namespace rpc {
class PeriodicTimer;
}

namespace consensus {

class ConsensusMetadata;
class Peer;
class PeerProxyFactory;
class PeerManager;
class ReplicaState;
struct ElectionResult;

constexpr int32_t kDefaultLeaderLeaseDurationMs = 2000;

YB_STRONGLY_TYPED_BOOL(IgnorePeersInTransition);
YB_STRONGLY_TYPED_BOOL(PreElected);
YB_STRONGLY_TYPED_BOOL(WriteEmpty);

YB_DEFINE_ENUM(RejectMode, (kNone)(kAll)(kNonEmpty));

std::unique_ptr<ConsensusRoundCallback> MakeNonTrackedRoundCallback(
    ConsensusRound* round, const StdStatusCallback& callback);

YB_DEFINE_ENUM(RaftConsensusShutdownState, (kNotStarted)(kStarted)(kCompleted));

class RaftConsensus : public std::enable_shared_from_this<RaftConsensus>,
                      public Consensus,
                      public PeerMessageQueueObserver,
                      public SafeOpIdWaiter {
 public:
  class ConsensusFaultHooks;

  // Creates RaftConsensus.
  static std::shared_ptr<RaftConsensus> Create(
    const ConsensusOptions& options,
    std::unique_ptr<ConsensusMetadata> cmeta,
    const RaftPeerPB& local_peer_pb,
    const scoped_refptr<MetricEntity>& table_metric_entity,
    const scoped_refptr<MetricEntity>& tablet_metric_entity,
    const scoped_refptr<server::Clock>& clock,
    ConsensusContext* consensus_context,
    rpc::Messenger* messenger,
    rpc::ProxyCache* proxy_cache,
    const scoped_refptr<log::Log>& log,
    const std::shared_ptr<MemTracker>& server_mem_tracker,
    const std::shared_ptr<MemTracker>& parent_mem_tracker,
    const Callback<void(std::shared_ptr<StateChangeContext> context)> mark_dirty_clbk,
    TableType table_type,
    ThreadPool* raft_pool,
    rpc::ThreadPool* raft_notifications_pool,
    RetryableRequests* retryable_requests,
    MultiRaftManager* multi_raft_manager,
    DormantRaftManager& dormant_manager);

  // Creates RaftConsensus.
  RaftConsensus(
    const ConsensusOptions& options,
    std::unique_ptr<ConsensusMetadata> cmeta,
    std::unique_ptr<PeerProxyFactory> peer_proxy_factory,
    std::unique_ptr<PeerMessageQueue> queue,
    std::unique_ptr<PeerManager> peer_manager,
    std::unique_ptr<ThreadPoolToken> raft_pool_concurrent_token,
    const scoped_refptr<MetricEntity>& table_metric_entity,
    const scoped_refptr<MetricEntity>& tablet_metric_entity,
    const std::string& peer_uuid,
    const scoped_refptr<server::Clock>& clock,
    ConsensusContext* consensus_context,
    const scoped_refptr<log::Log>& log,
    std::shared_ptr<MemTracker> parent_mem_tracker,
    Callback<void(std::shared_ptr<StateChangeContext> context)> mark_dirty_clbk,
    TableType table_type,
    RetryableRequests* retryable_requests);

  virtual ~RaftConsensus() override;

  // Set the per-database cgroup on consensus tokens/strands for per-DB cgroup mode.
  void SetPerDbCgroup(Cgroup* cgroup);

  virtual Status Start(const ConsensusBootstrapInfo& info) override;

  virtual bool IsRunning() const override;

  // Emulates an election by increasing the term number and asserting leadership
  // in the configuration by sending a NO_OP to other peers.
  // This is NOT safe to use in a distributed configuration with failure detection
  // enabled, as it could result in a split-brain scenario.
  Status EmulateElection() override;

  Status ElectionLostByProtege(const std::string& election_lost_by_uuid) override;

  Status WaitUntilLeaderForTests(const MonoDelta& timeout) override;

  Status StepDown(const LeaderStepDownRequestPB* req,
                  LeaderStepDownResponsePB* resp) override;

  // With ignore_peers_in_transition, steps down even while a live PRE_VOTER or PRE_OBSERVER may
  // still be in remote bootstrap.  That remote bootstrap must then be redone if the new leader has
  // GCed the WAL its new peer needs to catch up.
  Status StepDown(const LeaderStepDownRequestPB* req, LeaderStepDownResponsePB* resp,
                  IgnorePeersInTransition ignore_peers_in_transition);

  Status TEST_Replicate(const ConsensusRoundPtr& round) override;
  Status ReplicateBatch(const ConsensusRounds& rounds) override;

  Status Update(
      const std::shared_ptr<LWConsensusRequestPB>& request,
      LWConsensusResponsePB* response, CoarseTimePoint deadline) override;

  Status RequestVote(const VoteRequestPB* request,
                     VoteResponsePB* response) override;

  Status ChangeConfig(
      const ChangeConfigRequestPB& req, const StdStatusCallback& client_cb,
      std::optional<tserver::TabletServerErrorPB::Code>* error_code) override;

  Status UnsafeChangeConfig(
      const UnsafeChangeConfigRequestPB& req,
      std::optional<tserver::TabletServerErrorPB::Code>* error_code) override;

  std::vector<FollowerCommunicationTime> GetFollowerCommunicationTimes() override;

  PeerRole GetRoleUnlocked() const;

  PeerRole role() const override;

  LeaderState GetLeaderState(bool allow_stale = false) const override;

  const std::string& peer_uuid() const override;

  const TabletId& tablet_id() const override;

  const TabletId& split_parent_tablet_id() const override;

  const std::optional<CloneSourceInfo>& clone_source_info() const override;

  OpId GetPendingConfigOpId() const override;

  LeaderLeaseStatus GetLeaderLeaseStatusIfLeader(MicrosTime* ht_lease_exp) const;
  LeaderLeaseStatus GetLeaderLeaseStatusUnlocked(MicrosTime* ht_lease_exp) const;

  ConsensusStatePB ConsensusState(
      ConsensusConfigType type,
      LeaderLeaseStatus* leader_lease_status) const override;

  ConsensusStatePB ConsensusStateUnlocked(
      ConsensusConfigType type,
      LeaderLeaseStatus* leader_lease_status) const override;

  // Returns a copy of ConsensusState from the committed consensus state cache.
  // This method is thread safe.
  ConsensusStatePB GetConsensusStateFromCache() const;

  // committed_op_index of the cached committed config. Thread safe and lock free.
  int64_t GetCachedCommittedConfigOpIndex() const;

  // Lock-free read of this peer's role with the current term.
  std::pair<PeerRole, int64_t> GetRoleAndTerm() const;

  RaftConfigPB CommittedConfig() const override;
  RaftConfigPB CommittedConfigUnlocked() const;

  void DumpStatusHtml(std::ostream& out) const override;

  void StartShutdown();
  void CompleteShutdown();
  void Shutdown() override;

  // Return the active (as opposed to committed) role.
  PeerRole GetActiveRole() const;

  // Returns the replica state for tests. This should never be used outside of
  // tests, in particular calling the LockFor* methods on the returned object
  // can cause consensus to deadlock.
  ReplicaState* GetReplicaStateForTests();

  void TEST_UpdateMajorityReplicated(
      const OpId& majority_replicated, OpId* committed_index, OpId* last_committed_op_id) {
    UpdateMajorityReplicated(
        MajorityReplicatedData{
            .op_id = majority_replicated,
            .leader_lease_expiration = CoarseTimePoint::min(),
            .ht_lease_expiration = HybridTime::kMin.GetPhysicalValueMicros(),
            .num_sst_files = 0},
        committed_index, last_committed_op_id);
  }

  OpId GetLastReceivedOpId() override;

  OpId GetLastCommittedOpId() override;

  // Same as GetLastCommittedOpId, but does not wait for the operations being applied.
  OpId GetLastCommittedOpIdLockFree() const;

  OpId GetLastAppliedOpId() override;

  OpId GetAllAppliedOpId();

  // The last op that all peers, the leader included, fsynced, as known by the leader. On a
  // follower it is the value most recently sent by a leader.
  OpId GetAllDurableOpId() const;

  struct WalGcRetentionOpIdInfo {
    OpId committed_op_id = OpId::Max();
    OpId majority_replicated_op_id = OpId::Max();
    OpId min_progressing_pre_voter_op_id = OpId::Max();

    std::string ToString() const {
      return YB_STRUCT_TO_STRING(
          committed_op_id, majority_replicated_op_id, min_progressing_pre_voter_op_id);
    }
  };

  WalGcRetentionOpIdInfo GetWalGcRetentionOpIdInfo();

  Status CheckReadyAsRbsSource();

  Result<MicrosTime> MajorityReplicatedHtLeaseExpiration(
      MicrosTime min_allowed, CoarseTimePoint deadline) const override;

  // The on-disk size of the consensus metadata.
  uint64_t OnDiskSize() const;

  OpId MinRetryableRequestOpId();

  Status StartElection(const LeaderElectionData& data) override {
    return DoStartElection(data, PreElected::kFalse);
  }

  size_t LogCacheSize();
  size_t EvictLogCache(size_t bytes_to_evict);

  // NotFound if the entry was GCed.
  Result<OpId> LookupOpId(int64_t op_index) const;

  const scoped_refptr<log::Log>& log() { return log_; }

  RetryableRequestsCounts TEST_CountRetryableRequests();

  void TEST_RejectMode(RejectMode value) {
    reject_mode_.store(value, std::memory_order_release);
  }

  // Delays each Update by duration. Setting it to zero also releases any hold in progress.
  void TEST_DelayUpdate(MonoDelta duration) {
    TEST_delay_update_.store(duration, std::memory_order_release);
  }

  void TEST_PauseUpdateConsensus(bool paused) {
    TEST_pause_update_consensus_.store(paused, std::memory_order_release);
  }

  bool TEST_CanPeerBecomeLeader(const std::string& peer_uuid) const {
    return queue_->CanPeerBecomeLeader(peer_uuid);
  }

  Result<XClusterReadOpsResult> ReadReplicatedMessagesForXCluster(
      const OpId& from, const CoarseTimePoint deadline, bool fetch_single_entry) override;

  Result<ReadOpsResult> ReadReplicatedMessagesForCDC(
      const OpId& from,
      int64_t* last_replicated_opid_index,
      const CoarseTimePoint deadline = CoarseTimePoint::max(),
      const bool fetch_single_entry = false) override;

  Result<ReadOpsResult> ReadReplicatedMessagesForConsistentCDC(
      OpId from,
      uint64_t stream_safe_time,
      CoarseTimePoint deadline,
      bool fetch_single_entry = false,
      int64_t* last_replicated_opid_index = nullptr) override;

  // Read all the messages in a segment for CDC producer.
  Result<ReadOpsResult> ReadReplicatedMessagesInSegmentForCDC(
      const OpId& from_op_id,
      CoarseTimePoint deadline,
      bool fetch_single_entry = false,
      int64_t* last_committed_index = nullptr,
      HybridTime* consistent_stream_safe_time_footer = nullptr,
      bool* read_entire_wal = nullptr);

  void UpdateCDCConsumerOpId(const OpId& op_id) override;

  // Start memory tracking of following operation in case it is still present in our caches.
  void TrackOperationMemory(const OpId& op_id);

  uint64_t MajorityNumSSTFiles() const {
    return majority_num_sst_files_.load(std::memory_order_acquire);
  }

  // Returns last op id from log cache with specified op id type and operation type.
  Result<OpId> TEST_GetLastOpIdWithType(OpIdType opid_type, OperationType op_type);

  int64_t TEST_LeaderTerm() const;

  int64_t GetFirstIndexOfCurrentTerm() const;

  // Atomically returns the leader state and the first log index of the current leader's term.
  // The first index is only meaningful when the leader state's status is LEADER_AND_READY.
  std::pair<LeaderState, int64_t> GetLeaderStateAndFirstIndexOfCurrentTerm() const;

  // Trigger that a non-Operation ConsensusRound has finished replication.
  // If the replication was successful, an status will be OK. Otherwise, it
  // may be Aborted or some other error status.
  // If 'status' is OK, write a Commit message to the local WAL based on the
  // type of message it is.
  // The 'client_cb' will be invoked at the end of this execution.
  virtual void NonTrackedRoundReplicationFinished(
      ConsensusRound* round, const StdStatusCallback& client_cb, const Status& status);

  Result<RetryableRequests> GetRetryableRequests() const;
  Result<std::unique_ptr<RetryableRequests>> TakeSnapshotOfRetryableRequests();
  OpId GetLastFlushedOpIdInRetryableRequests();
  Status SetLastFlushedOpIdInRetryableRequests(const OpId& op_id);

  int64_t follower_lag_ms() const;

  int TEST_RetryableRequestTimeoutSecs() const;

  // Return the minimum election timeout. Due to backoff and random
  // jitter, election timeouts may be longer than this.
  static MonoDelta MinimumElectionTimeout();

  void TryEnterDormant(
      const TabletServerId& follower_uuid, const OpId& follower_last_received,
      const OpId& sent_all_durable_op_id) override;

  // Leader side: the follower server acked a NodeHeartbeat granting these leases to this tablet.
  // Takes no consensus lock: lease readers pull them from the queue.
  void DormantPeerAcked(
      const TabletServerId& follower_uuid, int64_t term, CoarseTimePoint lease_expiration,
      MicrosTime ht_lease_expiration);

  // Leader side: resume UpdateConsensus to the follower.
  // Leader side: the queue's majority hybrid time lease, or none if it does not lead the term.
  // Takes no consensus lock.
  MicrosTime MajorityHtLeaseFromQueue(int64_t term) const;

  // Leader side: whether the queue's majority hybrid time lease covers half the lease duration from
  // now, or hybrid time leases are off. Takes no consensus lock.
  bool MajorityHtLeaseFromQueueCoversHalfLease(int64_t term) const;

  // The majority hybrid time lease to advance a leader's propagated safe time with, from the queue,
  // or nullopt unless this replica leads with its no-op committed. kMaxHybridTimePhysicalMicros
  // when hybrid time leases are off. Takes no consensus lock.
  std::optional<MicrosTime> LeaderHtLeaseForSafeTime() const;

  void WakeDormantPeer(const TabletServerId& follower_uuid);

  // Follower side: applies what a NodeHeartbeat from the leader pushes. Takes no consensus lock,
  // and is not invoked after this tablet left dormancy.
  void DormantLeaderHeartbeat(const DormantHeartbeat& heartbeat);

 protected:
  // As a leader, append a new ConsensusRound to the queue.
  // Only virtual and protected for mocking purposes.
  virtual Status AppendNewRoundToQueueUnlocked(const ConsensusRoundPtr& round);

  // processed_rounds - out value for number of rounds that were processed.
  // This function doesn't invoke callbacks for not processed rounds for performance reasons and it
  // is responsibility of the caller to invoke callbacks after lock has been released.
  virtual Status AppendNewRoundsToQueueUnlocked(
      const ConsensusRounds& rounds, size_t* processed_rounds);

  Status CheckLeasesUnlocked(const LWReplicateMsg& replicate_msg);

  // As a follower, start a consensus round not associated with a Operation.
  // Only virtual and protected for mocking purposes.
  virtual Status StartConsensusOnlyRoundUnlocked(const ReplicateMsgPtr& msg);

  // Assuming we are the leader, wait until we have a valid leader lease (i.e. the old leader's
  // lease has expired, and we have replicated a new lease that has not expired yet).
  // This says "Imprecise" because there is a slight race condition where this could wait for an
  // additional short time interval (e.g. 100 ms) in case we've just acquired the lease and the
  // waiting thread missed the notification. However, as of 08/14/2017 this is only used in a
  // context where this does not matter, such as catalog manager initialization.
  Status WaitForLeaderLeaseImprecise(CoarseTimePoint deadline) override;

  Status CheckIsActiveLeaderAndHasLease() const override;

 private:
  friend class ReplicaState;
  friend class RaftConsensusQuorumTest;

  // processed_rounds - out value for number of rounds that were processed.
  Status DoReplicateBatch(const ConsensusRounds& rounds, size_t* processed_rounds);

  void WakeDormantPeersUnlocked();

  // Follower side: ends dormancy toward the leader and removes the tablet from the dormant set.
  void LeaveDormantFollowerUnlocked();

  // What a follower does for every accepted UpdateConsensus: snoozes the failure detector, records
  // the leader's leases unless lease_duration is uninitialized, and withholds votes.
  void AcceptLeaderMessageUnlocked(
      const TabletServerId& leader_uuid, MonoDelta lease_duration, MicrosTime ht_lease_expiration);

  // What AcceptLeaderMessageUnlocked would have done for the heartbeat of the grant, applied when
  // the tablet leaves dormancy.
  void AcceptDormantGrantUnlocked(const TabletServerId& leader_uuid, const DormantGrant& grant);

  // Follower side: how long past now the leader of a dormant tablet counts as alive, given the
  // timeout after its last heartbeat. Zero if not dormant or not alive.
  MonoDelta DormantLeaderAliveFor(MonoDelta timeout) const EXCLUDES(dormant_tablet_mutex_);

  // Until when votes are withheld because the leader is alive.
  MonoTime WithholdVotesUntilUnlocked() const;

  // Uses the local clock when leader_time is invalid.
  void UpdateFollowerLastUpdateTime(HybridTime leader_time);

  Status DoStartElection(const LeaderElectionData& data, PreElected preelected);

  Result<LeaderElectionPtr> CreateElectionUnlocked(
      const LeaderElectionData& data,
      MonoDelta timeout,
      PreElection preelection);

  // Updates the committed_index, triggers the Apply()s for whatever
  // operations were pending and updates last_applied_op_id.
  // This is idempotent.
  void UpdateMajorityReplicated(
      const MajorityReplicatedData& data, OpId* committed_op_id, OpId* last_applied_op_id) override;

  void NotifyTermChange(int64_t term) override;

  void NotifyFailedFollower(const std::string& uuid,
                            int64_t term,
                            const std::string& reason) override;

  void MajorityReplicatedNumSSTFilesChanged(uint64_t majority_replicated_num_sst_files) override;

  Status DoAppendNewRoundsToQueueUnlocked(
        const ConsensusRounds& rounds, size_t* processed_rounds,
        std::vector<ReplicateMsgPtr>* replicate_msgs);

  // Fails a round that ConsensusContext::CheckReplicateAllowed rejected, i.e., after
  // NotifyAddedToLeader and before the round was added as pending.  The round is then unbound, and
  // the caller must skip it.
  void RejectRoundUnlocked(const ConsensusRoundPtr& round, const Status& status);

  // Control whether printing of log messages should be done for a particular
  // function call.
  enum AllowLogging {
    DO_NOT_LOG = 0,
    ALLOW_LOGGING = 1,
  };

  // Helper struct that contains the messages from the leader that we need to
  // append to our log, after they've been deduplicated.
  struct LeaderRequest;

  std::string LogPrefix();

  // Set the leader UUID of the configuration and mark the tablet config dirty for
  // reporting to the master.
  void SetLeaderUuidUnlocked(const std::string& uuid);

  // Replicate (as leader) a pre-validated config change. This includes
  // updating the peers and setting the new_configuration as pending.
  Status ReplicateConfigChangeUnlocked(const ReplicateMsgPtr& replicate_ref,
                                       const RaftConfigPB& new_config,
                                       ChangeConfigType type,
                                       StdStatusCallback client_cb);

  // Update the peers and queue to be consistent with a new active configuration.
  // Should only be called by the leader.
  void RefreshConsensusQueueAndPeersUnlocked();

  // Makes the peer become leader.
  // Returns OK once the change config operation that has this peer as leader
  // has been enqueued, the operation will complete asynchronously.
  //
  // The ReplicaState must be locked for configuration change before calling.
  Status BecomeLeaderUnlocked();

  // Makes the peer become a replica, i.e. a FOLLOWER or a LEARNER.
  // initial_fd_wait is the initial wait time before the FailureDetector wakes up and triggers a
  // leader election.
  //
  // The ReplicaState must be locked for configuration change before calling.
  Status BecomeReplicaUnlocked(
      const std::string& new_leader_uuid,
      MonoDelta initial_fd_wait = MonoDelta());

  struct UpdateReplicaResult {
    OpId wait_for_op_id;

    // The request carried no ops, so the wait is bounded tighter. See Update().
    bool empty_request = false;

    // Start an election after the writes are committed?
    bool start_election = false;

    int64_t current_term = OpId::kUnknownTerm;
  };

  // Updates the state in a replica by storing the received operations in the log
  // and triggering the required operations. This method won't return until all
  // operations have been stored in the log and all Prepares() have been completed,
  // and a replica cannot accept any more Update() requests until this is done.
  Result<UpdateReplicaResult> UpdateReplica(
      const std::shared_ptr<LWConsensusRequestPB>& request,
      LWConsensusResponsePB* response);

  // Deduplicates an RPC request making sure that we get only messages that we
  // haven't appended to our log yet.
  // On return 'deduplicated_req' is instantiated with only the new messages
  // and the correct preceding id.
  Status DeduplicateLeaderRequestUnlocked(
      const std::shared_ptr<LWConsensusRequestPB>& rpc_req,
      LeaderRequest* deduplicated_req);

  // Handles a request from a leader, refusing the request if the term is lower than
  // ours or stepping down if it's higher.
  Status HandleLeaderRequestTermUnlocked(const LWConsensusRequestPB& request,
                                         LWConsensusResponsePB* response);

  // Checks that the preceding op in 'req' is locally committed or pending and sets an
  // appropriate error message in 'response' if not.
  // If there is term mismatch between the preceding op id in 'req' and the local log's
  // pending operations, we proactively abort those pending operations after and including
  // the preceding op in 'req' to avoid a pointless cache miss in the leader's log cache.
  Status EnforceLogMatchingPropertyMatchesUnlocked(const LeaderRequest& req,
                                                   LWConsensusResponsePB* response);

  // Checks that deduplicated messages in an UpdateConsensus request are in the right order.
  Status CheckLeaderRequestOpIdSequence(
      const LeaderRequest& deduped_req, const LWConsensusRequestPB& request);

  // Check a request received from a leader, making sure:
  // - The request is in the right term
  // - The log matching property holds
  // - Messages are de-duplicated so that we only process previously unprocessed requests.
  // - We abort operations if the leader sends operations that have the same index as
  //   operations currently on the pendings set, but different terms.
  // If this returns ok and the response has no errors, 'deduped_req' is set with only
  // the messages to add to our state machine.
  Status CheckLeaderRequestUnlocked(
      const std::shared_ptr<LWConsensusRequestPB>& request,
      LWConsensusResponsePB* response, LeaderRequest* deduped_req);

  // Returns the most recent OpId written to the Log.
  OpId GetLatestOpIdFromLog();

  // Begin a replica operation. If the type of message in 'msg' is not a type
  // that uses operations, delegates to StartConsensusOnlyRoundUnlocked().
  Status StartReplicaOperationUnlocked(const ReplicateMsgPtr& msg,
                                       HybridTime propagated_safe_time);

  // Return header string for RequestVote log messages. The ReplicaState lock must be held.
  std::string GetRequestVoteLogPrefix(const VoteRequestPB& request) const;

  // Fills the response with the current status, if an update was successful.
  void FillConsensusResponseOKUnlocked(LWConsensusResponsePB* response);

  // Fills the response with an error code and error message.
  void FillConsensusResponseError(LWConsensusResponsePB* response,
                                  ConsensusErrorPB::Code error_code,
                                  const Status& status);

  // Fill VoteResponsePB with the following information:
  // - Update responder_term to current local term.
  // - Set vote_granted to true.
  void FillVoteResponseVoteGranted(const VoteRequestPB& request, VoteResponsePB* response);

  // Fill VoteResponsePB with the following information:
  // - Update responder_term to current local term.
  // - Set vote_granted to false.
  // - Set consensus_error.code to the given code.
  void FillVoteResponseVoteDenied(ConsensusErrorPB::Code error_code, VoteResponsePB* response);

  void RequestVoteRespondVoteDenied(
      ConsensusErrorPB::Code error_code, const std::string& message_suffix,
      const VoteRequestPB& request, VoteResponsePB* response);

  // Respond to VoteRequest that the candidate has an old term.
  Status RequestVoteRespondInvalidTerm(const VoteRequestPB* request,
                                       VoteResponsePB* response);

  // Respond to VoteRequest that we already granted our vote to the candidate.
  Status RequestVoteRespondVoteAlreadyGranted(const VoteRequestPB* request,
                                              VoteResponsePB* response);

  // Respond to VoteRequest that we already granted our vote to someone else.
  Status RequestVoteRespondAlreadyVotedForOther(const VoteRequestPB* request,
                                                VoteResponsePB* response);

  // Respond to VoteRequest that the candidate's last-logged OpId is too old.
  Status RequestVoteRespondLastOpIdTooOld(const OpIdPB& local_last_opid,
                                          const VoteRequestPB* request,
                                          VoteResponsePB* response);

  // Respond to VoteRequest that the vote was not granted because we believe
  // the leader to be alive.
  Status RequestVoteRespondLeaderIsAlive(const VoteRequestPB* request,
                                         VoteResponsePB* response,
                                         const std::string& leader_uuid,
                                         MonoTime withhold_votes_until);

  // Respond to VoteRequest that the replica is already in the middle of servicing
  // another vote request or an update from a valid leader.
  Status RequestVoteRespondIsBusy(const VoteRequestPB* request,
                                  VoteResponsePB* response);

  // Respond to VoteRequest that the vote is granted for candidate.
  Status RequestVoteRespondVoteGranted(const VoteRequestPB* request,
                                       VoteResponsePB* response);

  // Callback for leader election driver. ElectionCallback is run on the
  // reactor thread, so it simply defers its work to DoElectionCallback.
  void ElectionCallback(const LeaderElectionData& data, const ElectionResult& result);
  void DoElectionCallback(const LeaderElectionData& data, const ElectionResult& result);
  void NotifyOriginatorAboutLostElection(const std::string& originator_uuid);

  // Helper struct that tracks the RunLeaderElection as part of leadership transferral.
  struct RunLeaderElectionState {
    PeerProxyPtr proxy;
    RunLeaderElectionRequestPB req;
    RunLeaderElectionResponsePB resp;
    rpc::RpcController rpc;
  };

  // Callback for RunLeaderElection async request.
  void RunLeaderElectionResponseRpcCallback(std::shared_ptr<RunLeaderElectionState> election_state);

  // Start tracking the leader for failures. This typically occurs at startup
  // and when the local peer steps down as leader.
  //
  // If 'delta' is set, it is used as the initial failure period. Otherwise, the period is
  // MinimumElectionTimeout() with the timer's own +/-25% jitter, which spreads out replicas whose
  // detectors start together, for example when a cluster restarts.
  //
  // If the failure detector is already registered, has no effect.
  void EnableFailureDetector(MonoDelta delta = MonoDelta());

  // Stop tracking the current leader for failures.
  // This typically happens when the local peer becomes leader.
  // If the failure detector is already disabled, has no effect.
  void DisableFailureDetector();

  // "Reset" the failure detector to indicate leader activity.
  // When this is called a failure is guaranteed not to be detected
  // before RandomizedElectionTimeout() has elapsed, unless 'delta' is set, in
  // which case its value is used as the next failure period.
  // If 'allow_logging' is set to ALLOW_LOGGING, then this method
  // will print a log message when called.
  // If the failure detector is not registered, this method has no effect.
  void SnoozeFailureDetector(AllowLogging allow_logging,
                             MonoDelta delta = MonoDelta());

  // Sets the next failure check to 'delta' from now, even if that is earlier than an already
  // scheduled check. SnoozeFailureDetector() can't move a check much earlier than the timer's
  // minimum period.
  void RescheduleFailureDetector(AllowLogging allow_logging, MonoDelta delta);

  // Returns MinimumElectionTimeout() plus a random delay of up to
  // leader_failure_detection_max_jitter_fraction heartbeat intervals, so that followers that last
  // heard from the leader at the same moment don't time out together.
  MonoDelta RandomizedElectionTimeout() const;

  // Returns how long a candidate waits before retrying an election it lost to a concurrent
  // candidate: at least leader_failure_detection_max_jitter_fraction heartbeat intervals,
  // randomized over a window that grows with each failed election, and never more than
  // MinimumElectionTimeout().
  MonoDelta ConcurrentElectionRetryDelay() const;

  // Whether the next election this replica starts begins with a pre-election.
  bool PreElectionsEnabled() const;

  // Calculates a snooze delta for leader election.
  // The delta increases exponentially with the difference
  // between the current term and the term of the last committed
  // operation.
  // The maximum delta is capped by 'FLAGS_leader_failure_exp_backoff_max_delta_ms'.
  MonoDelta LeaderElectionExpBackoffDeltaUnlocked();

  // Checks if the leader is ready to process a change config request
  // 1. has at least one committed op in the current term
  // 2. has no pending change config request
  //
  // For sys catalog tablet, the function additionally ensures that there are no servers
  // currently amidst transition.
  Status IsLeaderReadyForChangeConfigUnlocked(ChangeConfigType type,
                                              const std::string& server_uuid);

  // Increment the term to the next term, resetting the current leader, etc.
  Status IncrementTermUnlocked(FlushConsensusMeta flush);

  // Handle when the term has advanced beyond the current term.
  Status HandleTermAdvanceUnlocked(
      ConsensusTerm new_term, FlushConsensusMeta flush = FlushConsensusMeta::kTrue);

  // Notify the tablet peer that the consensus configuration
  // has changed, thus reporting it back to the master. This is performed inline.
  void MarkDirty(std::shared_ptr<StateChangeContext> context);

  // Calls MarkDirty() if 'status' == OK. Then, always calls 'client_cb' with
  // 'status' as its argument.
  void MarkDirtyOnSuccess(std::shared_ptr<StateChangeContext> context,
                          const StdStatusCallback& client_cb,
                          const Status& status);

  // Attempt to remove the follower with the specified 'uuid' from the config,
  // if the 'committed_config' is still the committed config and if the current
  // node is the leader.
  //
  // Since this is inherently an asynchronous operation run on a thread pool,
  // it may fail due to the configuration changing, the local node losing
  // leadership, or the tablet shutting down.
  // Logs a warning on failure.
  void TryRemoveFollowerTask(const std::string& uuid,
                             const RaftConfigPB& committed_config,
                             const std::string& reason);

  // Called when the failure detector expires.
  // Submits ReportFailureDetectedTask() to a thread pool.
  void ReportFailureDetected();

  // Call StartElection(), log a warning if the call fails (usually due to
  // being shut down).
  void ReportFailureDetectedTask();

  // OK unless a live PRE_VOTER/PRE_OBSERVER is in the active or committed config.
  // Unreachable transitioning peers (follower_unavailable_considered_failed_sec) do not count.
  Status CheckNoLiveServersInTransitionUnlocked();

  // Prevent starting new election for some time, after we stepped down.
  // protege_uuid - in case of step down we remember our protege.
  // After that we use its UUID to check whether node that lost election is our active protege.
  // There could be case that we already initiated another stepdown, and after that we received
  // delayed packet from old protege.
  // So this field allows us to filter out this situation.
  // Also we could introduce serial number of stepdown and filter using it.
  // That woule be more robust, since it handles also situation when we tried to stepdown
  // to the same node twice, and first retry was delayed, but second procedure is on the way.
  void WithholdElectionAfterStepDown(const std::string& protege_uuid);

  // Steps of UpdateReplica.
  Status EarlyCommitUnlocked(const LWConsensusRequestPB& request,
                             const LeaderRequest& deduped_req);
  Result<bool> EnqueuePreparesUnlocked(const LWConsensusRequestPB& request,
                                       LeaderRequest* deduped_req,
                                       LWConsensusResponsePB* response);
  // Returns last op id received from leader.
  OpId EnqueueWritesUnlocked(const LeaderRequest& deduped_req, WriteEmpty write_empty);
  Status MarkOperationsAsCommittedUnlocked(const LWConsensusRequestPB& request,
                                           const LeaderRequest& deduped_req,
                                           OpId last_from_leader);

  // Wait until the operation with op id equal to wait_for_op_id is flushed in the WAL.
  // If term was changed during wait from the specified one - exit with error.
  // If the op is still not flushed when the deadline expires - exit with TimedOut.
  Status WaitForWrites(int64_t term, const OpId& wait_for_op_id, CoarseTimePoint deadline);

  // See comment for ReplicaState::CancelPendingOperation
  void RollbackIdAndDeleteOpId(const ReplicateMsgPtr& replicate_msg, bool should_exists);

  OpId WaitForSafeOpIdToApply(const OpId& op_id) override;

  void AppendEmptyBatchToLeaderLog();

  // Step down in favor of peer.
  // When graceful is true, protege would not be stored and election would not take place in case
  // of protege election failure.
  Status StartStepDownUnlocked(const RaftPeerPB& peer, bool graceful);

  // Checked whether we should start step down when protege did not synchronize before timeout.
  void CheckDelayedStepDown(const Status& status);

  void SignalDeferredRequest(const Status& status);

  // Whether the delayed step down protege has received every operation present in our log.
  bool ProtegeSynchronizedUnlocked() const;

  void ClearPendingConfigUnlocked();

  // Threadpool token for constructing requests to peers, handling RPC callbacks,
  // etc.
  std::unique_ptr<ThreadPoolToken> raft_pool_concurrent_token_;

  scoped_refptr<log::Log> log_;
  scoped_refptr<server::Clock> clock_;
  std::unique_ptr<PeerProxyFactory> peer_proxy_factory_;

  std::unique_ptr<PeerManager> peer_manager_;

  // The queue of messages that must be sent to peers.
  std::unique_ptr<PeerMessageQueue> queue_;

  std::unique_ptr<ReplicaState> state_;

  Random rng_;

  std::shared_ptr<rpc::PeriodicTimer> failure_detector_;

  // If any RequestVote() RPC arrives before this hybrid time,
  // the request will be ignored. This prevents abandoned or partitioned
  // nodes from disturbing the healthy leader.
  std::atomic<MonoTime> withhold_votes_until_;

  // UUID of new desired leader during stepdown.
  TabletServerId protege_leader_uuid_;

  // This is the time (in the MonoTime's uint64 representation) for which election should not start
  // on this peer.
  std::atomic<MonoTime> withhold_election_start_until_{MonoTime::Min()};

  // Until this time, a failure detector election doesn't start: this replica has just voted for
  // another candidate. Covers an election task the failure detector queued before the vote, which
  // the vote's snooze can't recall. Protected by the ReplicaState lock.
  MonoTime withhold_election_after_vote_until_ = MonoTime::Min();

  // We record the moment at which we discover that an election has been lost by our "protege"
  // during leader stepdown. Then, when the master asks us to step down again in favor of the same
  // server, we'll reply with the amount of time that has passed to avoid leader stepdown loops.s
  MonoTime election_lost_by_protege_at_;

  struct DelayedStepDown {
    int64_t term = OpId::kUnknownTerm;
    TabletServerId protege;
    bool graceful;

    std::string ToString() const;
  };

  DelayedStepDown delayed_step_down_;
  rpc::ScheduledTaskTracker step_down_check_tracker_;

  // Holds the signal deferred by raft_deferred_update_delay_ms.
  rpc::ScheduledTaskTracker deferred_signal_tracker_;
  // Last op index in the log when the pending deferred signal was armed.
  std::atomic<int64_t> deferred_signal_op_index_{0};
  // Set (under the replica lock) by whoever schedules the deferred signal and cleared when it runs
  // or is aborted. At most one task is armed, so its deadline is fixed by the first arming and a
  // run of deferrable appends cannot keep pushing the send out.
  std::atomic<bool> deferred_signal_armed_{false};

  // Leader side: some peer may be dormant. Guarded by the replica state lock.
  bool has_dormant_peers_ = false;
  // Leader side: some dormant peer may hold an all-durable op id below its last op. Guarded by
  // the replica state lock.
  bool has_stale_dormant_peers_ = false;
  // Follower side: set while this tablet is dormant toward its leader. Written under both the
  // replica state lock and dormant_tablet_mutex_, read under either.
  mutable simple_spinlock dormant_tablet_mutex_;
  DormantFollowerTabletPtr dormant_tablet_;

  // The number of times this node has called and lost a leader election since
  // the last time it saw a stable leader (either itself or another node).
  // This is used to calculate back-off of the election timeout.
  std::atomic<int> failed_elections_since_stable_leader_{0};

  const Callback<void(std::shared_ptr<StateChangeContext> context)> mark_dirty_clbk_;

  // Lock ordering note: If both this lock and the ReplicaState lock are to be
  // taken, this lock must be taken first.
  mutable std::timed_mutex update_mutex_;

  std::atomic<bool> outstanding_report_failure_task_{false};

  using ShutdownState = RaftConsensusShutdownState;
  std::atomic<ShutdownState> shutdown_state_{ShutdownState::kNotStarted};

  scoped_refptr<Counter> deprecated_follower_memory_pressure_rejections_;
  scoped_refptr<AtomicGauge<int64_t>> term_metric_;
  scoped_refptr<Counter> concurrent_election_losses_metric_;
  scoped_refptr<AtomicMillisLag> follower_last_update_time_ms_metric_;
  scoped_refptr<AtomicGauge<int64_t>> is_raft_leader_metric_;
  std::shared_ptr<MemTracker> parent_mem_tracker_;

  TableType table_type_;

  // Mutex / condition used for waiting for acquiring a valid leader lease.
  std::mutex leader_lease_wait_mtx_;
  std::condition_variable leader_lease_wait_cond_;

  scoped_refptr<EventStats> update_raft_config_dns_latency_;

  // Used only when TEST_follower_reject_update_consensus_requests_seconds is greater than 0.
  // Any requests to update the replica will be rejected until this time. For testing only.
  MonoTime withold_replica_updates_until_ = MonoTime::kUninitialized;

  std::atomic<RejectMode> reject_mode_{RejectMode::kNone};

  CoarseTimePoint disable_pre_elections_until_ = CoarseTimePoint::min();

  std::atomic<MonoDelta> TEST_delay_update_{MonoDelta::kZero};
  std::atomic<bool> TEST_pause_update_consensus_{false};

  std::atomic<uint64_t> majority_num_sst_files_{0};

  const TabletId split_parent_tablet_id_;

  const std::optional<CloneSourceInfo> clone_source_info_;

  std::atomic<uint64_t> follower_last_update_received_time_ms_{0};

  DISALLOW_COPY_AND_ASSIGN(RaftConsensus);
};

}  // namespace consensus
}  // namespace yb
