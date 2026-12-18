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
#include <future>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "yb/consensus/consensus_context.h"
#include "yb/consensus/consensus_fwd.h"
#include "yb/consensus/consensus_meta.h"
#include "yb/consensus/log_fwd.h"
#include "yb/gutil/callback.h"
#include "yb/gutil/ref_counted.h"
#include "yb/gutil/thread_annotations.h"
#include "yb/rpc/rpc_fwd.h"

#include "yb/tablet/mvcc.h"
#include "yb/tablet/operations/operation_tracker.h"
#include "yb/tablet/preparer.h"
#include "yb/tablet/tablet_bootstrap_state_flusher.h"
#include "yb/tablet/tablet_bootstrap_state_manager.h"
#include "yb/tablet/tablet_context.h"
#include "yb/tablet/tablet_fwd.h"
#include "yb/tablet/tablet_options.h"
#include "yb/tablet/transaction_coordinator.h"
#include "yb/tablet/transaction_participant_context.h"
#include "yb/tablet/write_query_context.h"

#include "yb/util/atomic.h"
#include "yb/util/disk_space_checker.h"

using yb::consensus::StateChangeContext;

namespace yb {

class Cgroup;

namespace tserver {
class CatchUpServiceTest;
class UpdateTransactionResponsePB;
}

class MaintenanceManager;
class MaintenanceOp;
class ThreadPool;

namespace tablet {

struct TabletOnDiskSizeInfo {
  int64_t consensus_metadata_disk_size = 0;
  int64_t wal_files_disk_size = 0;
  int64_t sst_files_disk_size = 0;
  int64_t uncompressed_sst_files_disk_size = 0;
  int64_t vector_index_disk_size = 0;

  // Sum of consensus metadata, WALs, SSTs, and vector indexes. Excludes snapshots, retryable
  // requests, MANIFEST, and other files in those directories. This is always up-to-date.
  int64_t active_on_disk_size = 0;

  // Estimated size of the tablet on disk, including snapshots, retryable requests, MANIFEST,
  // and other files in those directories. This is updated periodically, so may be stale or 0.
  int64_t total_on_disk_size = 0;

  template <class PB>
  static TabletOnDiskSizeInfo FromPB(const PB& pb) {
    return {
      .consensus_metadata_disk_size = pb.consensus_metadata_disk_size(),
      .wal_files_disk_size = pb.wal_files_disk_size(),
      .sst_files_disk_size = pb.sst_files_disk_size(),
      .uncompressed_sst_files_disk_size = pb.uncompressed_sst_files_disk_size(),
      .vector_index_disk_size = pb.vector_index_disk_size(),
      .active_on_disk_size = pb.active_on_disk_size(),
      .total_on_disk_size = pb.total_on_disk_size(),
    };
  }

  template <class PB>
  void ToPB(PB* pb) const {
    pb->set_consensus_metadata_disk_size(consensus_metadata_disk_size);
    pb->set_wal_files_disk_size(wal_files_disk_size);
    pb->set_sst_files_disk_size(sst_files_disk_size);
    pb->set_uncompressed_sst_files_disk_size(uncompressed_sst_files_disk_size);
    pb->set_vector_index_disk_size(vector_index_disk_size);
    pb->set_active_on_disk_size(active_on_disk_size);
    pb->set_total_on_disk_size(total_on_disk_size);
  }

  void operator+=(const TabletOnDiskSizeInfo& other) {
    consensus_metadata_disk_size += other.consensus_metadata_disk_size;
    wal_files_disk_size += other.wal_files_disk_size;
    sst_files_disk_size += other.sst_files_disk_size;
    uncompressed_sst_files_disk_size += other.uncompressed_sst_files_disk_size;
    vector_index_disk_size += other.vector_index_disk_size;
    active_on_disk_size += other.active_on_disk_size;
    total_on_disk_size += other.total_on_disk_size;
  }

  void RecomputeTotalSize() {
    active_on_disk_size =
        consensus_metadata_disk_size +
        sst_files_disk_size +
        wal_files_disk_size +
        vector_index_disk_size;
  }
};

YB_DEFINE_ENUM(TabletObjectState,
    (kUninitialized)
    (kAvailable)
    (kDestroyed));

// A tablet enters the quiescent mode after nothing was appended to its log for this time.
CoarseDuration QuiescentTabletIdleTime();

YB_STRONGLY_TYPED_BOOL(LockFreeRead);

// A peer is a tablet consensus configuration, which coordinates writes to tablets.
// Each time Write() is called this class appends a new entry to a replicated
// state machine through a consensus algorithm, which makes sure that other
// peers see the same updates in the same order. In addition to this, this
// class also splits the work and coordinates multi-threaded execution.
class TabletPeer : public std::enable_shared_from_this<TabletPeer>,
                   public consensus::ConsensusContext,
                   public TabletContext,
                   public TransactionParticipantContext,
                   public TransactionCoordinatorContext,
                   public WriteQueryContext {
 public:
  using MaxIdxToSegmentSizeMap = std::map<int64_t, int64_t>;

  // Creates TabletPeer.
  // `tablet_splitter` will be used for applying split tablet Raft operation.
  // `persistence_gate` may refuse to let stamped YSQL writes and commits replicate, and may have
  // this tablet's transaction coordinator abort stamped pending transactions; nullptr does neither.
  // `ysql_lease_check` must pass for YSQL writes and commits with a YSQL lease stamp to replicate
  // (see YsqlLeaseStampPB); nullptr checks nothing. It must outlive this peer, and is called under
  // the Raft lock, so it must be cheap and must not block.
  TabletPeer(
      const RaftGroupMetadataPtr& meta,
      const consensus::RaftPeerPB& local_peer_pb,
      const scoped_refptr<server::Clock>& clock,
      const std::string& permanent_uuid,
      Callback<void(std::shared_ptr<StateChangeContext> context)> mark_dirty_clbk,
      MetricRegistry* metric_registry,
      TabletSplitter* tablet_splitter,
      const PersistenceGate* persistence_gate,
      const YsqlLeaseCheckFunc* ysql_lease_check,
      ThreadPool* snapshot_flush_pool,
      const std::shared_future<client::YBClient*>& client_future);

  ~TabletPeer() override;

  // Initializes the TabletPeer, namely creating the Log and initializing
  // Consensus.
  // split_op_id is the ID of split tablet Raft operation requesting split of this tablet or unset.
  Status InitTabletPeer(
      const TabletPtr& tablet,
      const std::shared_ptr<MemTracker>& server_mem_tracker,
      rpc::Messenger* messenger,
      rpc::ThreadPoolPtr service_pool,
      rpc::ProxyCache* proxy_cache,
      const scoped_refptr<log::Log>& log,
      const scoped_refptr<MetricEntity>& table_metric_entity,
      const scoped_refptr<MetricEntity>& tablet_metric_entity,
      ThreadPool* raft_pool,
      ThreadPool* snapshot_cleanup_pool,
      rpc::ThreadPool* raft_notifications_pool,
      ThreadPool* tablet_prepare_pool,
      consensus::RetryableRequests* retryable_requests,
      std::shared_ptr<TabletBootstrapStateManager> bootstrap_state_manager,
      std::unique_ptr<consensus::ConsensusMetadata> consensus_meta,
      consensus::MultiRaftManager* multi_raft_manager,
      ThreadPool* flush_bootstrap_state_pool);

  // Set the per-database cgroup on all internal consensus/WAL tokens and the tablet's
  // RocksDB task cgroup. Used for per-DB cgroup mode.
  void SetPerDbCgroup(Cgroup* cgroup);

  // Starts the TabletPeer, making it available for Write()s. If this
  // TabletPeer is part of a consensus configuration this will connect it to other peers
  // in the consensus configuration.
  Status Start(const consensus::ConsensusBootstrapInfo& info);

  // Starts shutdown process.
  // Returns true if shutdown was just initiated, false if shutdown was already running.
  // The tablet starts shutting its RocksDB instances down here (see Tablet::StartShutdown), so
  // disable_flush_on_shutdown and abort_ops -- which control flush-on-shutdown and pending
  // operation aborting -- are supplied to StartShutdown (CompleteShutdown takes no such options).
  MUST_USE_RESULT bool StartShutdown(
      DisableFlushOnShutdown disable_flush_on_shutdown, AbortOps abort_ops);
  // Completes shutdown process and waits for it's completeness.
  // StartShutdown must have been called first (it carries the flush-on-shutdown / abort options).
  void CompleteShutdown();

  // Abort active transactions on the tablet after shutdown is initiated.
  void AbortActiveTransactions(
      std::optional<TransactionId>&& exclude_aborting_txn_id = std::nullopt) const;

  // Convenience helper that runs the full shutdown (StartShutdown, then CompleteShutdown if this
  // call initiated the shutdown, otherwise WaitUntilShutdown). Tests only: production shutdown
  // paths drive StartShutdown / CompleteShutdown explicitly. In particular, an RPC handler must not
  // call this -- WaitUntilShutdown can block the RPC worker until another thread completes the
  // shutdown, which deadlocks if that thread is in turn joining the RPC threadpool. See issue
  // #32211.
  Status TEST_Shutdown(
      ShouldAbortActiveTransactions should_abort_active_txns,
      DisableFlushOnShutdown disable_flush_on_shutdown,
      std::optional<TransactionId>&& exclude_aborting_txn_id = std::nullopt);

  // Check that the tablet is in a RUNNING state.
  Status CheckRunning() const;

  // Returns whether shutdown started. If shutdown already completed returns true as well.
  bool IsShutdownStarted() const;

  // Check that the tablet is in a SHUTDOWN/NOT_STARTED state.
  Status CheckShutdownOrNotStarted() const;

  // Wait until the tablet is in a RUNNING state or if there's a timeout.
  // TODO have a way to wait for any state?
  Status WaitUntilConsensusRunning(const MonoDelta& timeout);

  // Submits a write to a tablet and executes it asynchronously.
  // The caller is expected to build and pass a WriteOperation that points
  // to the RPC WriteRequest, WriteResponse, RpcContext and to the tablet's
  // MvccManager.
  // The operation_state is deallocated after use by this function.
  void WriteAsync(std::unique_ptr<WriteQuery> query);

  void Submit(std::unique_ptr<Operation> operation, int64_t term) override;

  void UpdateClock(HybridTime hybrid_time) override;

  std::unique_ptr<UpdateTxnOperation> CreateUpdateTransaction(
      std::shared_ptr<LWTransactionStatePB> request) override;

  // `operation` is moved from in the event of success, and left alive in event of failure.
  Status SubmitUpdateTransaction(
      std::unique_ptr<UpdateTxnOperation>& operation, int64_t term) override;

  HybridTime SafeTimeForTransactionParticipant() override;
  Result<HybridTime> WaitForSafeTime(HybridTime safe_time, CoarseTimePoint deadline) override;

  Status GetLastReplicatedData(RemoveIntentsData* data) override;
  Status GetLastReplicatedDataLockFree(RemoveIntentsData* data) override;

  void GetTabletStatusPB(TabletStatusPB* status_pb_out);

  // Used by consensus to create and start a new ReplicaOperation.
  Status StartReplicaOperation(
      const scoped_refptr<consensus::ConsensusRound>& round,
      HybridTime propagated_safe_time) override;

  // This is an override of a ConsensusContext method. This is called from
  // UpdateReplica -> EnqueuePreparesUnlocked on Raft heartbeats.
  void SetPropagatedSafeTime(HybridTime ht) override;

  void SetMvccPropagatedSafeTime(HybridTime ht) override;

  // Returns false if it is preferable to don't apply write operation.
  bool ShouldApplyWrite() override;

  bool AreWritesStopped() override;

  std::future<void> PostponeApply(
      const consensus::LWReplicateMsg& replicate_msg,
      const consensus::ResumeApplyFunc& resume) override;

  bool PostponeApplyOnLeader() override;

  // Returns valid shared pointer to the consensus. Returns a not OK status if the consensus is not
  // in a valid state or a peer is not running (shutting down or shut down).
  Result<std::shared_ptr<consensus::Consensus>> GetConsensus() const EXCLUDES(lock_);
  Result<std::shared_ptr<consensus::RaftConsensus>> GetRaftConsensus() const EXCLUDES(lock_);

  std::shared_ptr<TabletBootstrapStateFlusher> shared_bootstrap_state_flusher() const;

  // ----------------------------------------------------------------------------------------------
  // Functions for accessing the tablet. We need to gradually improve the safety so that all callers
  // obtain the tablet as a shared pointer (TabletPtr) and hold a refcount to it throughout the
  // entire time period they are using it. In the meantime, we provide functions that perform some
  // checking and return a raw pointer.
  // ----------------------------------------------------------------------------------------------

  TabletPtr shared_tablet_maybe_null() const {
    auto tablet_result = shared_tablet();
    if (tablet_result.ok()) {
      return *tablet_result;
    }
    return nullptr;
  }

  Result<TabletPtr> shared_tablet() const;

  RaftGroupStatePB state() const {
    return state_.load(std::memory_order_acquire);
  }

  TabletDataState data_state() const;

  TabletStatusListener* status_listener() const {
    return status_listener_.get();
  }

  // Sets the tablet to a BOOTSTRAPPING state, indicating it is starting up.
  Status SetBootstrapping() {
    return UpdateState(RaftGroupStatePB::NOT_STARTED, RaftGroupStatePB::BOOTSTRAPPING, "");
  }

  Status UpdateState(RaftGroupStatePB expected, RaftGroupStatePB new_state,
                     const std::string& error_message);

  // sets the tablet state to FAILED additionally setting the error to the provided
  // one.
  void SetFailed(const Status& error);

  // Returns the error that occurred, when state is FAILED.
  Status error() const {
    Status *error;
    if ((error = error_.get(std::memory_order_acquire)) != nullptr) {
      // Once the error_ is set, we do not reset it to nullptr
      return *error;
    }
    return Status::OK();
  }

  // Returns a human-readable string indicating the state of the tablet.
  // Typically this looks like "NOT_STARTED", "TABLET_DATA_COPYING",
  // etc. For use in places like the Web UI.
  std::string HumanReadableState() const;

  // Adds list of transactions in-flight at the time of the call to
  // 'out'. OperationStatusPB objects are used to allow this method
  // to be used by both the web-UI and ts-cli.
  void GetInFlightOperations(Operation::TraceType trace_type,
                             std::vector<consensus::OperationStatusPB>* out) const;

  // Returns the op-index floors that bound Log GC for this tablet (see log::MinRetainLogIndexInfo):
  // the earliest index needed by the tablet itself (in-memory / in-flight / durability) and the
  // index xrepl (CDCSDK/xCluster) still needs retained. Both the Log GC path and remote bootstrap
  // consume this.
  // If retention_details is specified then this function appends explanation of how index was
  // calculated to it.
  Result<log::MinRetainLogIndexInfo> GetEarliestNeededLogIndex(
      std::string* retention_details = nullptr) const;

  Result<OpId> MaxPersistentOpId() const override;

  // Returns the the minimum log index for transaction tables and latest log index for other tables.
  // Returns the bootstrap_time which is safe_time higher than the time of the returned OpId.
  // If FLAGS_abort_active_txns_during_cdc_bootstrap is set then all active transactions are
  // aborted.
  Result<std::pair<OpId, HybridTime>> GetOpIdAndSafeTimeForXReplBootstrap() const;

  bool IsRunning() const override;

  // Returns the amount of bytes that would be GC'd if RunLogGC() was called.
  //
  // Returns a non-ok status if the tablet isn't running.
  Status GetGCableDataSize(int64_t* retention_size) const;

  // Returns true if it is safe to retrieve the log pointer using the log() function from this
  // tablet peer. Once the log pointer is initialized, it will stay valid for the lifetime of the
  // TabletPeer.
  bool log_available() const {
    return log_atomic_.load(std::memory_order_acquire) != nullptr;
  }

  // Return a pointer to the Log. TabletPeer keeps a reference to Log after Init(). This function
  // will crash if the log has not been initialized yet.
  log::Log* log() const;

  // Returns the OpId of the latest entry in the log, or a zero OpId if the log has not been
  // initialized.
  yb::OpId GetLatestLogEntryOpId() const;

  const server::ClockPtr& clock_ptr() const override {
    return clock_;
  }

  void Enqueue(rpc::ThreadPoolTask* task);
  void StrandEnqueue(rpc::StrandTask* task) override;

  const std::shared_future<client::YBClient*>& client_future() const override {
    return client_future_;
  }

  Result<client::YBClient*> client() const override;

  int64_t LeaderTerm() const override;
  consensus::LeaderStatus LeaderStatus(bool allow_stale = false) const;
  Result<HybridTime> LeaderSafeTime() const override;

  bool IsLeaderAndReady() const;
  bool IsNotLeader() const;

  Status CheckTransactionMayContinue(const LWOriginationInfoPB& origination_info) const override;

  Result<HybridTime> HtLeaseExpiration() const override;

  const scoped_refptr<log::LogAnchorRegistry>& log_anchor_registry() const {
    return log_anchor_registry_;
  }

  // Returns the tablet_id of the tablet managed by this TabletPeer.
  // Returns the correct tablet_id even if the underlying tablet is not available
  // yet.
  const std::string& tablet_id() const override { return tablet_id_; }

  // Convenience method to return the permanent_uuid of this peer.
  const std::string& permanent_uuid() const override {
    return permanent_uuid_;
  }

  Result<OperationDriverPtr> NewOperationDriver(std::unique_ptr<Operation>* operation,
                                                int64_t term);

  Result<OperationDriverPtr> NewLeaderOperationDriver(
      std::unique_ptr<Operation>* operation, int64_t term);
  Result<OperationDriverPtr> NewReplicaOperationDriver(std::unique_ptr<Operation>* operation);

  // Tells the tablet's log to garbage collect.
  Status RunLogGC(bool rollover = false);

  // Enters the quiescent mode if nothing was appended to the log for quiescent_tablet_idle_sec.
  // Returns when the tablet should be checked next, always after now.
  // Called from one thread.
  CoarseTimePoint MaybeEnterQuiescentMode(CoarseTimePoint now);

  // Flushes all storages and replaces the WAL segments with a quiescent marker at op_id, the last
  // op in the log. Returns TryAgain if the tablet is not idle at op_id.
  Status EnterQuiescentMode(const OpId& op_id);

  // Returns true if the log has no segments and its quiescent marker is the last op.
  bool IsQuiescent() const;

  // Register the maintenance ops associated with this peer's tablet, also invokes
  // Tablet::RegisterMaintenanceOps().
  void RegisterMaintenanceOps(MaintenanceManager* maintenance_manager);

  // Unregister the maintenance ops associated with this peer's tablet.
  // This method is not thread safe.
  void UnregisterMaintenanceOps();

  // Return pointer to the transaction tracker for this peer.
  const OperationTracker* operation_tracker() const { return &operation_tracker_; }

  const RaftGroupMetadataPtr& tablet_metadata() const {
    return meta_;
  }

  //------------------------------------------------------------------------------------------------
  // CDC Related

  // Checks staleness of the WAL and intent retention barriers, tracked together via
  // cdc_min_replicated_index_refresh_time_.
  bool is_cdc_min_replicated_index_stale(double* seconds_since_last_refresh = nullptr) const;

  // Checks staleness of the history retention barrier, tracked via cdc_sdk_safe_time_refresh_time_.
  bool is_cdc_sdk_safe_time_stale(double* seconds_since_last_refresh = nullptr) const;

  Status set_cdc_min_replicated_index(int64_t cdc_min_replicated_index);

  Status set_cdc_min_replicated_index_unlocked(int64_t cdc_min_replicated_index);

  Status reset_cdc_min_replicated_index_if_stale();

  int64_t get_cdc_min_replicated_index();

  Status set_cdc_sdk_min_checkpoint_op_id(const OpId& cdc_sdk_min_checkpoint_op_id);

  Status set_cdc_sdk_safe_time(const HybridTime& cdc_sdk_safe_time = HybridTime::kInvalid);

  HybridTime get_cdc_sdk_safe_time();

  OpId cdc_sdk_min_checkpoint_op_id();

  CoarseTimePoint cdc_sdk_min_checkpoint_op_id_expiration();

  bool is_under_cdc_sdk_replication();

  // Releases the WAL/intent and/or history retention barrier groups that have gone stale, and
  // returns which groups were released (all-false if none were stale).
  Result<CDCRetentionBarrierMoveSelector> reset_cdc_retention_barriers_if_stale();

  HybridTime GetMinStartHTRunningTxnsOrLeaderSafeTime();

  Status SetCDCSDKRetainOpIdAndTime(
      const OpId& cdc_sdk_op_id, const MonoDelta& cdc_sdk_op_id_expiration,
      const HybridTime& cdc_sdk_safe_time = HybridTime::kInvalid);

  Result<MonoDelta> GetCDCSDKIntentRetainTime(const int64_t& cdc_sdk_latest_active_time);

  Result<bool> SetAllCDCRetentionBarriers(
      int64 cdc_wal_index, OpId cdc_sdk_intents_op_id, MonoDelta cdc_sdk_op_id_expiration,
      HybridTime cdc_sdk_history_cutoff, bool require_history_cutoff,
      bool initial_retention_barrier, CDCRetentionBarrierMoveSelector barrier_move_selector = {});

  Result<bool> SetAllInitialCDCRetentionBarriers(
      int64 cdc_wal_index, OpId cdc_sdk_intents_op_id, HybridTime cdc_sdk_history_cutoff,
      bool require_history_cutoff, CDCRetentionBarrierMoveSelector barrier_move_selector = {});

  Result<bool> SetAllInitialCDCSDKRetentionBarriers(
      OpId cdc_sdk_op_id, HybridTime cdc_sdk_history_cutoff, bool require_history_cutoff);

  Result<bool> MoveForwardAllCDCRetentionBarriers(
      int64 cdc_wal_index, OpId cdc_sdk_intents_op_id, MonoDelta cdc_sdk_op_id_expiration,
      HybridTime cdc_sdk_history_cutoff, bool require_history_cutoff,
      CDCRetentionBarrierMoveSelector barrier_move_selector = {});

  std::string AllCDCRetentionBarriersToString() const;
  //------------------------------------------------------------------------------------------------

  OpId GetLatestCheckPoint();

  Result<NamespaceId> GetNamespaceId();

  TableType TEST_table_type();

  // Returns the number of segments in log_.
  size_t GetNumLogSegments() const;

  // Might update the can_be_deleted_.
  bool CanBeDeleted();

  std::string LogPrefix() const;

  Result<consensus::RetryableRequests> GetRetryableRequests();
  Status FlushBootstrapState();
  Result<OpId> CopyBootstrapStateTo(const std::string& dest_path);
  // Returns the op id the child's bootstrap state covers.
  Result<OpId> CopyBootstrapStateForTabletSplit(const std::string& child_wal_dir);
  Status SubmitFlushBootstrapStateTask();

  void EnableFlushBootstrapState();

  bool TEST_HasBootstrapStateOnDisk();
  TabletBootstrapFlushState TEST_TabletBootstrapStateFlusherState() const;

  std::shared_ptr<TabletBootstrapStateManager> bootstrap_state_manager() {
    return bootstrap_state_manager_;
  }

  Preparer* DEBUG_GetPreparer();

  std::string Tserver_uuid() {
    return local_peer_pb_.permanent_uuid();
  }

  bool HasSufficientDiskSpaceForWrite();

  TabletOnDiskSizeInfo GetOnDiskSizeInfo() const EXCLUDES(lock_);

  void SetTabletOnDiskSize(size_t total_on_disk_size);

  void NotifyCommitedAsyncWrites(const OpId& committed_op_id) EXCLUDES(async_write_queries_mutex_);

  void FailAllAsyncWrites(const Status& status) EXCLUDES(async_write_queries_mutex_);

  void RegisterAsyncWrite(const OpId& op_id) override;
  void RegisterAsyncWriteCompletion(const OpId& op_id, StdStatusCallback&& callback)
      EXCLUDES(async_write_queries_mutex_) override;

  // Verifies that this peer has the op_id in its local log. Without allow_log_lookup, a write from
  // two or more terms ago is rejected.
  Status VerifyAsyncWriteReceived(
      const OpId& op_id, AllowLogLookup allow_log_lookup = AllowLogLookup::kTrue);

 protected:
  friend class RefCountedThreadSafe<TabletPeer>;
  friend class TabletPeerTest;
  FRIEND_TEST(TabletPeerTest, TestDMSAnchorPreventsLogGC);
  FRIEND_TEST(TabletPeerTest, TestActiveOperationPreventsLogGC);

  // Wait until the TabletPeer is fully in SHUTDOWN state.
  void WaitUntilShutdown();

  // After bootstrap is complete and consensus is setup this initiates the transactions
  // that were not complete on bootstrap.
  // Not implemented yet. See .cc file.
  Status StartPendingOperations(PeerRole my_role,
                                const consensus::ConsensusBootstrapInfo& bootstrap_info);

  scoped_refptr<OperationDriver> CreateOperationDriver();

  virtual std::unique_ptr<Operation> CreateOperation(consensus::LWReplicateMsg* replicate_msg);

  const RaftGroupMetadataPtr meta_;

  const std::string tablet_id_;

  const consensus::RaftPeerPB local_peer_pb_;

  // The atomics state_, error_ and consensus_obj_state_ maintain information about the tablet peer.
  // While modifying the other fields in tablet peer, state_ is modified last.
  // error_ is set before state_ is set to an error state.
  std::atomic<enum RaftGroupStatePB> state_;
  AtomicUniquePtr<Status> error_;
  std::atomic<TabletObjectState> consensus_obj_state_{TabletObjectState::kUninitialized};

  OperationTracker operation_tracker_;

  scoped_refptr<log::Log> log_;
  std::atomic<log::Log*> log_atomic_{nullptr};

  TabletPtr tablet_;
  TabletWeakPtr tablet_weak_;
  std::atomic<TabletObjectState> tablet_obj_state_{TabletObjectState::kUninitialized};

  std::shared_ptr<consensus::RaftConsensus> consensus_ GUARDED_BY(lock_);
  // Written at most once, before consensus_obj_state_ becomes kAvailable, so a reader that sees a
  // state other than kUninitialized reads it without lock_.
  std::weak_ptr<consensus::RaftConsensus> consensus_weak_;
  std::unique_ptr<TabletStatusListener> status_listener_;
  simple_spinlock prepare_replicate_lock_;

  // Lock protecting state_ as well as smart pointers to collaborating
  // classes such as tablet_ and consensus_.
  mutable simple_spinlock lock_;

  // Lock taken during Init/Shutdown which ensures that only a single thread
  // attempts to perform major lifecycle operations (Init/Shutdown) at once.
  // This must be acquired before acquiring lock_ if they are acquired together.
  // We don't just use lock_ since the lifecycle operations may take a while
  // and we'd like other threads to be able to quickly poll the state_ variable
  // during them in order to reject RPCs, etc.
  mutable simple_spinlock state_change_lock_;

  std::unique_ptr<Preparer> prepare_thread_;

  scoped_refptr<server::Clock> clock_;

  scoped_refptr<log::LogAnchorRegistry> log_anchor_registry_;

  // Function to mark this TabletPeer's tablet as dirty in the TSTabletManager.
  // This function must be called any time the cluster membership or cluster
  // leadership changes. Note that this function is called synchronously on the followers
  // or leader via the consensus round completion callback of NonTrackedRoundReplicationFinished.
  // Hence this should be a relatively lightweight function - e.g., update in-memory only state
  // and defer any other heavy duty operations to a thread pool.
  Callback<void(std::shared_ptr<consensus::StateChangeContext> context)> mark_dirty_clbk_;

  // List of maintenance operations for the tablet that need information that only the peer
  // can provide.
  std::vector<std::unique_ptr<MaintenanceOp>> maintenance_ops_;

  // Cache the permanent of the tablet UUID to retrieve it without a lock in the common case.
  const std::string permanent_uuid_;

  std::atomic<rpc::ThreadPool*> service_thread_pool_{nullptr};
  AtomicUniquePtr<rpc::Strand> strand_;

  std::shared_ptr<rpc::PeriodicTimer> wait_queue_heartbeater_;

  OperationCounter preparing_operations_counter_;

  // Protects the CDC retention-barriers refresh times (i.e cdc_min_replicated_index_refresh_time_
  // and cdc_sdk_safe_time_refresh_time_).
  mutable simple_spinlock cdc_resource_refresh_time_lock_;
  // Last time the WAL and intent retention barriers were refreshed.
  MonoTime cdc_min_replicated_index_refresh_time_ = MonoTime::Min();
  // Last time the history retention barrier was refreshed.
  MonoTime cdc_sdk_safe_time_refresh_time_ = MonoTime::Min();

 private:
  Status DoGetLastReplicatedData(RemoveIntentsData* data, LockFreeRead lock_free_read);

  // Checks whether the barrier last refreshed at refresh_time is stale.
  bool is_cdc_barrier_stale(const MonoTime& refresh_time, double* seconds_since_last_refresh_ptr)
      const REQUIRES(cdc_resource_refresh_time_lock_);

  Result<HybridTime> ReportReadRestart() override;

  Result<FixedHybridTimeLease> HybridTimeLease(HybridTime min_allowed, CoarseTimePoint deadline);

  log::WalEntryState WalState(const OpId& op_id) override;

  bool Failed() const override {
    return error_.get(std::memory_order_acquire) != nullptr;
  }

  Result<HybridTime> PreparePeerRequest() override;
  Status MajorityReplicated(const OpId& committed_op_id) override;
  void BecomeReplica() override;
  void ChangeConfigReplicated(const consensus::RaftConfigPB& config) override;
  uint64_t NumSSTFiles() override;
  void ListenNumSSTFilesChanged(std::function<void()> listener) override;
  bool PendingPostSplitCompaction() override;
  rpc::Scheduler& scheduler() const override;
  Status CheckOperationAllowed(
      const OpId& op_id, consensus::OperationType op_type) override;
  Status CheckReplicateAllowed(consensus::LWReplicateMsg& replicate_msg) override;
  bool ShouldRelinquishLeadership() override;
  // Returns an error if replicate_msg is a YSQL write or commit that ysql_lease_check_ refuses.
  Status CheckYsqlLease(const consensus::LWReplicateMsg& replicate_msg) const;
  // Return granular types of on-disk size of this tablet replica, in bytes.
  TabletOnDiskSizeInfo GetOnDiskSizeInfoUnlocked() const REQUIRES(lock_);

  bool FlushBootstrapStateEnabled() const;

  void MinReplayTxnFirstWriteTimeUpdated(HybridTime first_write_ht);

  Status VerifyAsyncWriteCompletion(const OpId& op_id);

  MetricRegistry* metric_registry_;

  bool IsLeader() override {
    return LeaderTerm() != OpId::kUnknownTerm;
  }

  // Returns the consensus. Can be nullptr.
  std::shared_ptr<consensus::RaftConsensus> GetRaftConsensusUnsafe() const EXCLUDES(lock_);

  TabletSplitter* tablet_splitter_;

  const PersistenceGate* const persistence_gate_;

  const YsqlLeaseCheckFunc* const ysql_lease_check_;

  // Waits for pending applies and flushes the tablet before an operation that creates a checkpoint
  // is applied, see PostponeApply. Null if such operations are not postponed.
  ThreadPool* const snapshot_flush_pool_;

  std::shared_future<client::YBClient*> client_future_;
  mutable std::atomic<client::YBClient*> client_cache_{nullptr};

  rpc::Messenger* messenger_;

  std::shared_ptr<TabletBootstrapStateManager> bootstrap_state_manager_;

  std::atomic<bool> flush_bootstrap_state_enabled_{false};
  std::shared_ptr<TabletBootstrapStateFlusher> bootstrap_state_flusher_;

  // The size of the tablet on disk in bytes, including snapshots, retryable requests, MANIFEST,
  // and other files in those directories. This can be stale as it is only updated every
  // FLAGS_data_size_metric_updater_interval_sec seconds.
  std::atomic<size_t> total_on_disk_size_{0};

  // Earliest time at which the next WAL retention diagnostics log line may be emitted for this
  // tablet, used to throttle that log per-tablet.
  mutable std::atomic<CoarseTimePoint> next_wal_retention_diag_log_time_{CoarseTimePoint::min()};

  std::mutex async_write_queries_mutex_;
  std::atomic<OpId> last_known_committed_op_id_;
  std::deque<std::pair<OpId, std::vector<StdStatusCallback>>> in_flight_async_write_queries_
      GUARDED_BY(async_write_queries_mutex_);

  rpc::ThreadPoolPtr service_thread_pool_holder_;

  // Tracks the free space on the data directory. The WAL directory, which can be on a different
  // disk, is tracked by the Log.
  DiskSpaceChecker data_disk_space_checker_;

  DISALLOW_COPY_AND_ASSIGN(TabletPeer);
};

Status BackfillNamespaceIdIfNeeded(
    const TableId& table_id, tablet::RaftGroupMetadata& metadata, client::YBClient& client);

}  // namespace tablet
}  // namespace yb
