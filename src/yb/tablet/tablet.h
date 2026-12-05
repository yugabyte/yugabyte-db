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

#include <optional>
#include <span>

#include <boost/intrusive/list.hpp>

#include "yb/common/common_fwd.h"
#include "yb/common/read_hybrid_time.h"
#include "yb/common/snapshot.h"
#include "yb/common/transaction.h"

#include "yb/consensus/consensus_fwd.h"
#include "yb/consensus/consensus_types.pb.h"

#include "yb/docdb/conflict_resolution.h"
#include "yb/docdb/consensus_frontier.h"
#include "yb/docdb/docdb_fwd.h"
#include "yb/docdb/unique_index_verifier.h"
#include "yb/docdb/docdb_types.h"
#include "yb/docdb/key_bounds.h"
#include "yb/docdb/shared_lock_manager.h"
#include "yb/docdb/storage_set.h"

#include "yb/gutil/ref_counted.h"

#include "yb/qlexpr/qlexpr_fwd.h"

#include "yb/rocksdb/rocksdb_fwd.h"
#include "yb/rocksdb/options.h"
#include "yb/rocksdb/table.h"
#include "yb/rocksdb/types.h"

#include "yb/tablet/tablet_fwd.h"
#include "yb/tablet/abstract_tablet.h"
#include "yb/tablet/mvcc.h"
#include "yb/tablet/operations/operation.h"
#include "yb/tablet/operation_filter.h"
#include "yb/tablet/tablet_context.h"
#include "yb/tablet/tablet_metadata.h"
#include "yb/tablet/tablet_options.h"
#include "yb/tablet/transaction_intent_applier.h"
#include "yb/tablet/tablet_retention_policy.h"

#include "yb/tserver/tserver_admin.fwd.h"
#include "yb/tserver/tserver_fwd.h"

#include "yb/util/status_fwd.h"
#include "yb/util/abort_source.h"
#include "yb/util/enums.h"
#include "yb/util/locks.h"
#include "yb/util/memory/arena_list.h"
#include "yb/util/mem_tracker.h"
#include "yb/util/net/net_fwd.h"
#include "yb/util/operation_counter.h"
#include "yb/util/status_callback.h"
#include "yb/util/strongly_typed_bool.h"
#include "yb/util/threadpool.h"

DECLARE_bool(TEST_docdb_log_write_batches);

namespace yb {

class Cgroup;

namespace rpc {
class Scheduler;
}
class FsManager;
class MetricEntity;

namespace server {
class Clock;
}

namespace tablet {

YB_STRONGLY_TYPED_BOOL(BlockingRocksDbShutdownStart);
YB_STRONGLY_TYPED_BOOL(FlushOnShutdown);
YB_STRONGLY_TYPED_BOOL(CheckRegularDB)
YB_DEFINE_ENUM(Direction, (kForward)(kBackward));

constexpr inline FlushFlags operator|(FlushFlags lhs, FlushFlags rhs) {
  return static_cast<FlushFlags>(std::to_underlying(lhs) | std::to_underlying(rhs));
}

constexpr inline FlushFlags operator&(FlushFlags lhs, FlushFlags rhs) {
  return static_cast<FlushFlags>(std::to_underlying(lhs) & std::to_underlying(rhs));
}

constexpr inline FlushFlags operator~(FlushFlags a) {
  return static_cast<FlushFlags>(~std::to_underlying(a));
}

constexpr inline FlushFlags operator-(FlushFlags a, FlushFlags b) {
  return a & ~b;
}

constexpr inline bool HasFlags(FlushFlags lhs, FlushFlags rhs) {
  return (lhs & rhs) != FlushFlags::kNone;
}

class WriteOperation;

using AddTableListener = std::function<Status(const TableInfo&)>;

YB_STRONGLY_TYPED_BOOL(AllowBootstrappingState);
YB_STRONGLY_TYPED_BOOL(ResetSplit);

struct ManualCompactionOptions {
  rocksdb::CompactionReason compaction_reason = rocksdb::CompactionReason::kUnknown;
  StdStatusCallback compaction_completion_callback;
  TableIdsPtr vector_index_ids;
  VectorIndexOnly vector_index_only = VectorIndexOnly::kTrue;
  rocksdb::SkipCorruptDataBlocksUnsafe skip_corrupt_data_blocks_unsafe =
      rocksdb::SkipCorruptDataBlocksUnsafe::kFalse;
};

// Tiered storage: bookkeeping for one migration pass, from Tablet::StartTierMigrationPass to
// Tablet::FinishTierMigrationPass.
struct TierMigrationPass;
struct TierPathInfo;

// Where this replica stands relative to its persisted target tier
// (RaftGroupMetadata::target_storage_tier() / target_tier_path_id()). In memory only: after a
// restart the next migration pass rebuilds it from the persisted target and a scan of the live
// SSTs.
struct TierMigrationStatus {
  enum class State {
    kNone,        // Nothing has looked at this tablet since the process started.
    kInProgress,  // A target is set; set by SetTierMigrationTarget and by every pass that
                  // schedules a move.
    // The two terminal states belong to the background reconciler: only its
    // scans decide that a tablet has converged or that retrying is pointless.
    kDone,        // A reconciler scan found every live SST under the target directory.
    kFailed,      // Passes kept hitting hard errors without moving anything, so automatic
                  // retries stopped. The next AlterTabletTier resets it.
  };
  State state = State::kNone;

  // True while a migration pass still has moves outstanding. Independent of `state`: a tablet
  // stays kInProgress between passes.
  bool migration_pass_in_flight = false;

  // Counters of the most recent pass.
  uint32_t files_total = 0;     // live SSTs its scan found outside the target directory
  uint32_t files_moved = 0;     // now under the target directory (moved, or already there)
  uint32_t files_deferred = 0;  // busy with a compaction at the time; the next pass retries them
  uint32_t files_failed = 0;    // hit an unrecoverable error; see last_error
  uint32_t obsoleted = 0;       // gone before the move ran (rewritten by a compaction)

  // Passes in a row that hit a hard error without moving a single file. Any progress resets it,
  // as does any accepted AlterTabletTier or target write.
  uint32_t consecutive_failed_passes = 0;
  Status last_error;
};

// Tiered storage: a placement intent, (tier, path_id) as RaftGroupMetadata persists it.
struct TierTarget {
  std::string tier;
  uint32_t path_id = 0;
};

// Policy for one reconciler pass (Tablet::RunTierReconcilePass). The values are tserver flags;
// the tablet only applies them.
struct TierReconcileOptions {
  // consecutive_failed_passes at which the reconciler stops retrying (kFailed); 0 never stops.
  uint32_t failed_pass_threshold = 0;
};

// Outcome of one Tablet::RunTierReconcilePass.
struct TierReconcileResult {
  // Status right after the pass was scheduled, or after the state changed.
  TierMigrationStatus status;
  // Live SSTs the scan found outside the target directory.
  size_t candidates = 0;
  // Moves this pass scheduled.
  size_t scheduled = 0;
  // The pass's verdict changed status.state. A change made under the pass by
  // SetTierMigrationTarget is not counted: that call reports its own.
  bool state_changed = false;
  // A split child whose RocksDB parent data has not been compacted away yet: nothing scanned or
  // scheduled. The reconciler counts these and reports them through its metrics.
  bool awaiting_post_split_compaction = false;
};

// What a migration pass reports back to the tserver's TierMigrationReconciler, which owns this
// and hands it to each Tablet through TabletInitData; null where tablets are built without a
// tserver (tests, the sys catalog).
struct TierMigrationHooks {
  // Counters every pass feeds from FinishTierMigrationPass, whoever scheduled it.
  scoped_refptr<Counter> files_moved;
  scoped_refptr<Counter> files_failed;
  // Runs a reconciler pass as soon as its thread is free. A pass that AlterTabletTier started
  // calls it when it ends with nothing left to retry, so the verdict does not wait for the
  // reconciler's interval. Must be safe to call from any thread, and after shutdown.
  std::function<void()> wake_reconciler;
  // Runs after the tablet's target tier or migration state changed, so the tserver can report
  // the new values to the master (TSTabletManager::MarkTabletReportDirty). Called with no tablet
  // lock held. Same thread and lifetime rules as wake_reconciler.
  std::function<void(const TabletId&)> tier_state_changed;
};

// Whether a migration pass runs on behalf of the background reconciler, the only caller allowed
// to move a tablet into TierMigrationStatus::State::kDone or kFailed.
YB_STRONGLY_TYPED_BOOL(ReconcilerPass);

// Per-path_id entry of Tablet::GetTierInfo: how many live regular-DB SSTs (and how many bytes)
// currently sit under this disk.
struct TierPathStats {
  uint32_t path_id = 0;
  std::string tier;
  std::string path;
  bool is_home = false;
  uint32_t sst_count = 0;
  // Both physical files of each split SST (the base .sst and its .sblock data file), since they
  // always live together under this same path.
  uint64_t total_bytes = 0;
};

// Result of Tablet::GetTierInfo: where this tablet replica's data currently lives, without
// moving anything.
struct TabletTierInfo {
  // One entry per RaftGroupMetadata::tier_paths() entry, in path_id order.
  std::vector<TierPathStats> tier_paths;
  // The tier all live regular-DB SSTs currently sit on. With zero live SSTs yet (never flushed,
  // still bootstrapping) it is the tier of the disk the next flush lands on: target_tier_path_id
  // when a target is set, the home disk (path_id 0) otherwise; an empty tablet is trivially "on"
  // that tier, which is also the reconciler's verdict for it. Empty only when the tablet
  // straddles more than one tier (e.g. mid-migration).
  std::string current_tier;
  // The tier this tablet is supposed to end up on -- the persisted placement intent
  // set at creation from the tablespace or later via AlterTabletTier. Empty means no preference.
  std::string target_tier;
  // The last resolved disk (path_id) for this tablet. Only meaningful together
  // with target_tier; ignore if target_tier is empty.
  uint32_t target_tier_path_id = 0;
  std::string wal_dir;
  // Live SSTs whose directory matched no tier_paths entry. Should always be 0.
  uint32_t unmatched_sst_count = 0;
  // Where this replica stands relative to target_tier; see TierMigrationStatus.
  TierMigrationStatus migration;
};

struct TabletScopedRWOperationPauses {
  ScopedRWOperationPause blocking_rocksdb_shutdown_start;
  ScopedRWOperationPause not_blocking_rocksdb_shutdown_start;

  std::array<ScopedRWOperationPause*, 2> AsArray() {
    return {&blocking_rocksdb_shutdown_start, &not_blocking_rocksdb_shutdown_start};
  }

  // Releases the pauses in the reverse order of StartShutdownStorages, the same order the
  // destructor uses: not blocking operation first, then blocking operation. Callers rely on this
  // order, so changing it requires renaming the method or adding an explicit order parameter.
  void Reset() {
    not_blocking_rocksdb_shutdown_start.Reset();
    blocking_rocksdb_shutdown_start.Reset();
  }
};

class Tablet : public AbstractTablet,
               public TransactionIntentApplier,
               public docdb::TableInfoProvider {
 public:
  class CompactionFaultHooks;
  class FlushCompactCommonHooks;
  class FlushFaultHooks;

  // A function that returns the current majority-replicated hybrid time leader lease, or waits
  // until a hybrid time leader lease with at least the given hybrid time is acquired
  // (first argument), or a timeout occurs (second argument). HybridTime::kInvalid is returned
  // in case of a timeout.
  using HybridTimeLeaseProvider = std::function<Result<FixedHybridTimeLease>(
      HybridTime, CoarseTimePoint)>;
  using TransactionIdSet = std::unordered_set<TransactionId, TransactionIdHash>;

  // Create a new tablet.
  //
  // If 'metric_registry' is non-nullptr, then this tablet will create a 'tablet' entity
  // within the provided registry. Otherwise, no metrics are collected.
  explicit Tablet(const TabletInitData& data);

  ~Tablet();

  // Open the tablet.
  // Upon completion, the tablet enters the kBootstrapping state.
  Status Open();

  Status EnableCompactions(ScopedRWOperationPause* blocking_rocksdb_shutdown_start_ops_pause);

  // Performs backfill for the key range beginning from the row immediately after
  // <backfill_from>, until either it reaches the end of the tablet
  //    or the current time is past deadline.
  // *<number_of_rows_processed> will be set to the number of rows backfilled.
  // <backfilled_until> will be set to the first row that was not backfilled, so that the
  //    next API call can resume from where the backfill was left off.
  //    Note that <backfilled_until> only applies to the non-failing indexes.
  Status BackfillIndexesForYsql(
      const qlexpr::IndexInfo& index,
      const std::string& backfill_from,
      const CoarseTimePoint deadline,
      const HybridTime read_time,
      const HybridTime origination_ht,
      const HostPort& pgsql_proxy_bind_address,
      const std::string& database_name,
      const uint64_t postgres_auth_key,
      bool is_xcluster_target,
      uint64_t* number_of_rows_processed,
      double* num_rows_backfilled_in_index,
      std::string* backfilled_until);

  Status BackfillTableForYsql(
      uint32_t src_oid, uint32_t dst_oid, uint32_t transform_oid,
      const std::string& backfill_from,
      const CoarseTimePoint deadline,
      const HybridTime read_time,
      const HostPort& pgsql_proxy_bind_address,
      const std::string& database_name,
      const uint64_t postgres_auth_key,
      uint64_t* number_of_rows_processed,
      std::string* backfilled_until);

  Status VerifyIndexTableConsistencyForCQL(
      const std::vector<qlexpr::IndexInfo>& indexes,
      const std::string& start_key,
      const int num_rows,
      const CoarseTimePoint deadline,
      const HybridTime read_time,
      std::unordered_map<TableId, uint64>* consistency_stats,
      std::string* verified_until);

  Status VerifyMainTableConsistencyForCQL(
      const TableId& main_table_id,
      const std::string& start_key,
      const int num_rows,
      const CoarseTimePoint deadline,
      const HybridTime read_time,
      std::unordered_map<TableId, uint64>* consistency_stats,
      std::string* verified_until);

  Status VerifyTableConsistencyForCQL(
      const std::vector<TableId>& table_ids,
      const std::vector<ColumnId>& columns,
      const std::string& start_key,
      const int num_rows,
      const CoarseTimePoint deadline,
      const HybridTime read_time,
      const bool is_main_table,
      std::unordered_map<TableId, uint64>* consistency_stats,
      std::string* verified_until);

  Status VerifyTableInBatches(
      const qlexpr::QLTableRow& row,
      const std::vector<TableId>& table_ids,
      const HybridTime read_time,
      const CoarseTimePoint deadline,
      const bool is_main_table,
      const ThreadSafeArenaPtr& arena,
      std::vector<std::pair<const TableId, QLReadRequestMsg*>>* requests,
      CoarseTimePoint* last_flushed_at,
      std::unordered_set<TableId>* failed_indexes,
      std::unordered_map<TableId, uint64>* consistency_stats);

  Status FlushVerifyBatchIfRequired(
      const HybridTime read_time,
      const CoarseTimePoint deadline,
      const ThreadSafeArenaPtr& arena,
      std::vector<std::pair<const TableId, QLReadRequestMsg*>>* requests,
      CoarseTimePoint* last_flushed_at,
      std::unordered_set<TableId>* failed_indexes,
      std::unordered_map<TableId, uint64>* index_consistency_states);
  Status FlushVerifyBatch(
      const HybridTime read_time,
      const CoarseTimePoint deadline,
      const ThreadSafeArenaPtr& arena,
      std::vector<std::pair<const TableId, QLReadRequestMsg*>>* requests,
      CoarseTimePoint* last_flushed_at,
      std::unordered_set<TableId>* failed_indexes,
      std::unordered_map<TableId, uint64>* index_consistency_states);

  // Performs backfill for the key range beginning from the row <backfill_from>,
  // until either it reaches the end of the tablet
  //    or the current time is past deadline.
  // *<number_of_rows_processed> will be set to the number of rows backfilled.
  // <backfilled_until> will be set to the first row that was not backfilled, so that the
  //    next API call can resume from where the backfill was left off.
  //    Note that <backfilled_until> only applies to the non-failing indexes.
  // <failed_indexes> will be updated with the collection of index-ids for which any errors
  //    were encountered.
  Status BackfillIndexes(
      const std::vector<qlexpr::IndexInfo>& indexes,
      const std::string& backfill_from,
      const CoarseTimePoint deadline,
      const HybridTime read_time,
      uint64_t* number_of_rows_processed,
      std::string* backfilled_until,
      std::unordered_set<TableId>* failed_indexes);

  Status UpdateIndexInBatches(
      const qlexpr::QLTableRow& row,
      const std::vector<qlexpr::IndexInfo>& indexes,
      const HybridTime write_time,
      const CoarseTimePoint deadline,
      ThreadSafeArenaPtr& arena,
      docdb::IndexRequests* index_requests,
      std::unordered_set<TableId>* failed_indexes);

  Result<std::shared_ptr<client::YBSession>> GetSessionForVerifyOrBackfill(
      const CoarseTimePoint deadline);

  Status FlushWriteIndexBatchIfRequired(
      const HybridTime write_time,
      const CoarseTimePoint deadline,
      ThreadSafeArenaPtr& arena,
      docdb::IndexRequests* index_requests,
      std::unordered_set<TableId>* failed_indexes);
  Status FlushWriteIndexBatch(
      const HybridTime write_time,
      const CoarseTimePoint deadline,
      const ThreadSafeArenaPtr& arena,
      docdb::IndexRequests* index_requests,
      std::unordered_set<TableId>* failed_indexes);

  template <typename SomeYBqlOp>
  Status FlushWithRetries(
      std::shared_ptr<client::YBSession> session,
      const std::vector<std::shared_ptr<SomeYBqlOp>>& index_ops,
      int num_retries,
      std::unordered_set<TableId>* failed_indexes);

  // Mark that the tablet has finished bootstrapping.
  // This transitions from kBootstrapping to kOpen state.
  void MarkFinishedBootstrapping();

  // Starts tablet subsystems that must not run until the tablet is fully created and published by
  // its TabletPeer (in particular vector index backfill, which resolves transaction statuses and
  // therefore needs the TabletPeer to be able to serve safe time). Called from TabletPeer::Start.
  void Start();

  // This can be called to proactively prevent new operations from being handled, even before
  // Shutdown() is called.
  // Returns true if it was the first call to StartShutdown.
  // On the first call this also starts shutting the RocksDB instances down (StartShutdownStorages),
  // so that writers parked in a RocksDB write stall are released before the peer strand is drained.
  // See issue #32211. The resulting operation pauses are kept in shutdown_op_pauses_ until the
  // RocksDB instances are destroyed in CompleteShutdownStorages.
  bool StartShutdown(DisableFlushOnShutdown disable_flush_on_shutdown, AbortOps abort_ops);
  bool IsShutdownRequested() const {
    return shutdown_requested_.load(std::memory_order::acquire);
  }

  // Blocks until the WAL entry with op_id is durable, or WAL fsync failed, see WalAllowsPersist.
  // Returns at once while the log is not open yet, e.g. during bootstrap.
  // Log::Close appends the queued entries and fsyncs them, so the wait ends at shutdown too.
  void WaitWalDurable(const OpId& op_id);

  // Complete the shutdown of this tablet. This includes shutdown of internal structures such as:
  // - transaction coordinator
  // - transaction participant
  // - RocksDB instances
  // - etc.
  // StartShutdown (which controls flush-on-shutdown and pending-operation aborting) must have been
  // called first; CompleteShutdown consumes the operation pauses it produced.
  void CompleteShutdown();

  // Triggered by a corresponding tablet peer when it has been moved into RUNNING state.
  Status CompleteStartup();

  Status ImportData(const std::string& source_dir);

  docdb::ApplyTransactionState ApplyIntents(const TransactionApplyData& data) override;

  Status RemoveIntents(
      const RemoveIntentsData& data, RemoveReason reason, const TransactionId& id) override;

  Status RemoveIntents(
      const RemoveIntentsData& data, RemoveReason reason,
      const TransactionIdSet& transactions) override;

  Status WritePostApplyMetadata(std::span<const PostApplyTransactionMetadata> metadatas) override;

  Status GetIntentsForCDC(
      const TransactionId& id,
      const SubtxnSet& aborted,
      std::vector<docdb::IntentKeyValueForCDC>* keyValueIntents,
      docdb::ApplyTransactionState* stream_state);

  // Apply all of the row operations associated with this transaction.
  //
  // `apply_to_storages` selects which storages this write is materialized into -- the regular
  // RocksDB (bit 0) and vector indexes (bits 1+); there is no intents-DB bit. It is honored only
  // on the non-transactional (xCluster external-apply) path, where NonTransactionalBatchWriter
  // skips applying to any storage whose bit is clear -- the regular-DB Put, and (via
  // VectorIndexesUpdater) each vector index. Tablet-bootstrap replay narrows it -- clearing the
  // bit for any storage a fused external WRITE_OP is already durably flushed to, so that storage
  // is not written again (GH#31899); every other caller passes All(). The argument has no default,
  // so each caller states its intent explicitly.
  Status ApplyRowOperations(
      WriteOperation* operation,
      const docdb::StorageSet& apply_to_storages,
      bool skip_opid_update = false);

  Status UpdateOpIdForOperation(WriteOperation* operation);

  Status WriteTransactionMetadataUpdate(
      OpId op_id, HybridTime write_hybrid_time, Slice transaction_id,
      const LWTransactionMetadataPB& metadata_update) override;

  // `apply_to_storages`: see ApplyRowOperations.
  Status ApplyOperation(
      const Operation& operation, int64_t batch_idx,
      const docdb::LWKeyValueWriteBatchPB& write_batch,
      const docdb::StorageSet& apply_to_storages,
      bool skip_opid_update = false,
      docdb::XClusterTargetApplied xcluster_target_applied = docdb::XClusterTargetApplied::kFalse);

  // Apply a set of RocksDB row operations.
  // If rocksdb_write_batch is specified it could contain preencoded RocksDB operations.
  // `apply_to_storages`: see ApplyRowOperations.
  Status ApplyKeyValueRowOperations(
      int64_t batch_idx,  // index of this batch in its transaction
      const docdb::LWKeyValueWriteBatchPB& put_batch, docdb::ConsensusFrontiers& frontiers,
      HybridTime write_hybrid_time, HybridTime local_hybrid_time,
      const docdb::StorageSet& apply_to_storages,
      docdb::XClusterTargetApplied xcluster_target_applied,
      std::optional<IntraTxnWriteId> write_id_override = std::nullopt);

  void WriteToRocksDB(
      const storage::UserFrontiers& frontiers,
      rocksdb::WriteBatch* write_batch,
      docdb::StorageDbType storage_db_type);

  //------------------------------------------------------------------------------------------------
  // Redis Request Processing.
  // Takes a Redis WriteRequestPB as input with its redis_write_batch.
  // Constructs a WriteRequestPB containing a serialized WriteBatch that will be
  // replicated by Raft. (Makes a copy, it is caller's responsibility to deallocate
  // write_request afterwards if it is no longer needed).
  // The operation acquires the necessary locks required to correctly serialize concurrent write
  // operations to same/conflicting part of the key/sub-key space. The locks acquired are returned
  // via the 'keys_locked' vector, so that they may be unlocked later when the operation has been
  // committed.
  void KeyValueBatchFromRedisWriteBatch(std::unique_ptr<WriteQuery> query);

  Status HandleRedisReadRequest(
      const docdb::ReadOperationData& read_operation_data,
      const RedisReadRequestMsg& redis_read_request,
      RedisResponseMsg* response) override;

  //------------------------------------------------------------------------------------------------
  // CQL Request Processing.
  Status HandleQLReadRequest(
      const docdb::ReadOperationData& read_operation_data,
      const QLReadRequestMsg& ql_read_request,
      const TransactionMetadataMsg& transaction_metadata,
      QLReadRequestResult* result,
      WriteBuffer* rows_data) override;

  Status CreatePagingStateForRead(
      const QLReadRequestMsg& ql_read_request, const size_t row_count,
      QLResponseMsg* response) const override;

  //------------------------------------------------------------------------------------------------
  // Postgres Request Processing.
  Status HandlePgsqlReadRequest(
      const docdb::ReadOperationData& read_operation_data,
      bool is_explicit_request_read_time,
      const PgsqlReadRequestMsg& pgsql_read_request,
      const TransactionMetadataMsg& transaction_metadata,
      const SubTransactionMetadataMsg& subtransaction_metadata,
      PgsqlReadRequestResult* result) override;

  Status DoHandlePgsqlReadRequest(
      ScopedRWOperation* scoped_read_operation,
      TabletMetrics* metrics,
      const docdb::ReadOperationData& read_operation_data,
      bool is_explicit_request_read_time,
      const PgsqlReadRequestMsg& pgsql_read_request,
      const TransactionMetadataMsg& transaction_metadata,
      const SubTransactionMetadataMsg& subtransaction_metadata,
      PgsqlReadRequestResult* result);

  Status CreatePagingStateForRead(
      const PgsqlReadRequestMsg& pgsql_read_request, const size_t row_count,
      PgsqlResponseMsg* response) const override;

  Status PreparePgsqlWriteOperations(WriteQuery* query);
  void KeyValueBatchFromPgsqlWriteBatch(std::unique_ptr<WriteQuery> query);

  // Creates and returns a new RequestScope, which prevents intents from
  // being removed while the object is alive. It is necessary to hold
  // a RequestScope when scanning with IntentAwareIterator to prevent missing entries
  // due to intent removal.
  Result<RequestScope> CreateRequestScope(bool allow_when_closing = false);

  // Create a new row iterator which yields the rows as of the current MVCC
  // state of this tablet.
  // The returned iterator is not initialized and should be initialized by the caller before usage.
  // Without include_intents it reads the regular DB only, for a read time no running transaction
  // could have written at.
  Result<docdb::DocRowwiseIteratorPtr> NewUninitializedDocRowIterator(
      const dockv::ReaderProjection& projection,
      const ReadHybridTime& read_hybrid_time = {},
      const TableId& table_id = "",
      CoarseTimePoint deadline = CoarseTimePoint::max(),
      AllowBootstrappingState allow_bootstrapping_state = AllowBootstrappingState::kFalse,
      docdb::IncludeIntents include_intents = docdb::IncludeIntents::kTrue) const;

  // The following functions create new row iterator that is already initialized.
  Result<std::unique_ptr<docdb::YQLRowwiseIteratorIf>> NewRowIterator(
      const dockv::ReaderProjection& projection,
      const ReadHybridTime& read_hybrid_time = {},
      const TableId& table_id = "",
      CoarseTimePoint deadline = CoarseTimePoint::max(),
      docdb::SkipSeek skip_seek = docdb::SkipSeek::kFalse) const;

  Result<std::unique_ptr<docdb::YQLRowwiseIteratorIf>> CreateCDCSnapshotIterator(
      const dockv::ReaderProjection& projection,
      const ReadHybridTime& time,
      const std::string& next_key,
      const TableId& table_id = "");
  //------------------------------------------------------------------------------------------------
  // Makes RocksDB Flush.
  Status Flush(
      FlushMode mode, FlushFlags flags, int64_t ignore_if_flushed_after_tick,
      rocksdb::FlushReason rocksdb_flush_reason);

  Status Flush(FlushMode mode, FlushFlags flags, rocksdb::FlushReason rocksdb_flush_reason);

  Status Flush(FlushMode mode, rocksdb::FlushReason rocksdb_flush_reason);

  Status WaitForFlush();

  Status FlushSuperblock(OnlyIfDirty only_if_dirty);

  // Prepares the transaction context for the alter schema operation.
  // An error will be returned if the specified schema is invalid (e.g.
  // key mismatch, or missing IDs)
  Status CreatePreparedChangeMetadata(
      ChangeMetadataOperation* operation,
      const Schema* schema,
      IsLeaderSide is_leader_side);

  // Apply the Schema of the specified operation.
  Status AlterSchema(ChangeMetadataOperation* operation);

  // Insert a historical packed schema, used by xCluster for automatic DDL replication.
  Status InsertPackedSchemaForXClusterTarget(
      ChangeMetadataOperation* operation,
      std::shared_ptr<yb::tablet::TableInfo> current_table_info);

  // Used to update the tablets on the index table that the index has been backfilled.
  // This means that full compactions can now garbage collect delete markers.
  Status MarkBackfillDone(
      const OpId& op_id, const TableId& table_id = "", uint64_t birth_time = 0);

  // Used to finalize the birth_time of a nonconcurrently built index on its tablets.
  Status MarkNonConcurrentIndexDone(
      const OpId& op_id, const TableId& table_id, uint64_t birth_time);

  // Applies the index-backfill ordering-generation ChangeMetadataOperation variant: activates
  // a generation whose base_op_index is the operation's own Raft index, or releases any active
  // one. Idempotent; see IndexBackfillOrderingGenerationOpPB.
  Status UpdateIndexBackfillOrderingGeneration(
      const OpId& op_id, const TableId& table_id, ActivateGeneration activate,
      HybridTime retention_barrier_ht, HybridTime backfill_read_ht,
      uint32_t write_id_floor_version);

  // The cheap, deterministic checks of a verification request: active ordering generation
  // matching the request, valid window, non-colocated tablet. Failures are IllegalState /
  // InvalidArgument and cannot succeed on retry; callers run them before the expensive
  // safe-time and intent-resolution preamble.
  Status ValidateUniqueIndexVerificationRequest(
      const tserver::VerifyUniqueIndexTabletRequestPB& req) const;

  // Runs the deferred uniqueness verification scan (docdb::VerifyUniqueIndexTablet) with
  // options resolved from this tablet: the index table's ybidxbasectid column, the tablet
  // metadata as the schema-packing provider, and the regular DB within the tablet's key
  // bounds. Validates the request, then holds a reader registration just below the window for
  // the scan so the history cutoff stays strictly below it; read-only.
  Result<docdb::UniqueIndexVerificationResult> VerifyUniqueIndex(
      const tserver::VerifyUniqueIndexTabletRequestPB& req, CoarseTimePoint deadline);

  // Change wal_retention_secs in the metadata.
  Status AlterWalRetentionSecs(ChangeMetadataOperation* operation);

  // Apply replicated add table operation.
  Status AddTable(const TableInfoPB& table_info, const OpId& op_id, HybridTime ht);

  Status AddMultipleTables(
      const ArenaList<LWTableInfoPB>& table_infos, const OpId& op_id, HybridTime ht);

  // Apply replicated remove table operation.
  Status RemoveTable(const std::string& table_id, const OpId& op_id);

  // Writes the vector reverse mapping entries a colocated table owns for the rows that reached the
  // tablet before the table did, with op_id as their frontier, see TabletVectorIndexes.
  Status WriteMissingVectorReverseMappings(const TableInfo& table_info, const OpId& op_id);

  // Truncate this tablet by resetting the content of RocksDB.
  Status Truncate(TruncateOperation* operation);

  // Verbosely dump this entire tablet to the logs. This is only
  // really useful when debugging unit tests failures where the tablet
  // has a very small number of rows.
  Status DebugDump(std::vector<std::string>* lines = nullptr);

  const yb::SchemaPtr schema() const;

  // Returns a reference to the key projection of the tablet schema.
  // The schema keys are immutable.
  const Schema& key_schema() const { return *key_schema_; }

  // Return the MVCC manager for this tablet.
  MvccManager* mvcc_manager() { return &mvcc_; }

  docdb::SharedLockManager* shared_lock_manager() { return &shared_lock_manager_; }

  std::atomic<int64_t>* monotonic_counter() { return &monotonic_counter_; }

  // Highest marked-write Raft index applied by this tablet (0 = none); see the member note.
  int64_t max_marked_write_op_index() const {
    return max_marked_write_op_index_.load(std::memory_order_acquire);
  }

  // Schedules the regular-DB flush that pushes released marked writes below the flushed
  // frontier, so the downgrade fence's per-tablet condition (frontier >=
  // released_marked_write_watermark) converges without waiting for an organic flush. Every
  // path that releases a generation or raises its watermark calls this, as does the fence
  // probe when it finds the condition unmet. Best effort: the fence re-checks the frontier, so
  // a lost flush only delays convergence.
  void ScheduleIndexBackfillReleaseFlush();

  // Set the conter to at least 'value'.
  void UpdateMonotonicCounter(int64_t value);

  const RaftGroupMetadata *metadata() const { return metadata_.get(); }
  RaftGroupMetadata *metadata() { return metadata_.get(); }

  Env& env() const {
    return *tablet_options_.env;
  }

  rocksdb::Env& rocksdb_env() const;

  const std::string& tablet_id() const override;

  bool system() const override {
    return false;
  }

  // Return the metrics for this tablet.
  // May be nullptr in unit tests, etc.
  TabletMetrics* metrics() { return metrics_.get(); }

  // Return handle to the metric entity of this tablet/table.
  const scoped_refptr<MetricEntity>& GetTableMetricsEntity() const {
    return table_metrics_entity_;
  }

  const scoped_refptr<MetricEntity>& GetTabletMetricsEntity() const {
    return tablet_metrics_entity_;
  }

  // Returns a reference to this tablet's memory tracker.
  const MemTrackerPtr& mem_tracker() const { return mem_tracker_; }

  TableType table_type() const override { return table_type_; }

  // Returns true if a RocksDB-backed tablet has any SSTables.
  Result<bool> HasSSTables() const;

  // Returns the maximum persistent op ids of the regular DB, the intents DB and each vector index,
  // plus the hybrid time of each vector index.
  // When invalid_if_no_new_data is true then function would return invalid op id when no new
  // data is present in corresponding db.
  Result<DocDbPersistentState> GetPersistentState(bool invalid_if_no_new_data = false) const;

  // Returns the maximum persistent hybrid_time across all SSTables in RocksDB.
  Result<HybridTime> MaxPersistentHybridTime() const;

  // Returns oldest mutable memtable write hybrid time in RocksDB or HybridTime::kMax if memtable
  // is empty.
  Result<HybridTime> OldestMutableMemtableWriteHybridTime() const;

  // For non-kudu table type fills key-value batch in transaction state request and updates
  // request in state. Due to acquiring locks it can block the thread.
  void AcquireLocksAndPerformDocOperations(std::unique_ptr<WriteQuery> query);

  // Given a proposed "history cutoff" timestamp, returns either that value, if possible, or a
  // smaller value corresponding to the oldest active reader, whichever is smaller. This ensures
  // that data needed by active read operations is not compacted away.
  //
  // Also updates the "earliest allowed read time" of the tablet to be equal to the returned value,
  // (if it is still lower than the value about to be returned), so that new readers with timestamps
  // earlier than that will be rejected.
  HybridTime UpdateHistoryCutoff(HybridTime proposed_cutoff);

  const scoped_refptr<server::Clock> &clock() const {
    return clock_;
  }

  docdb::DocReadContextPtr GetDocReadContext() const override;
  Result<docdb::DocReadContextPtr> GetDocReadContext(const std::string& table_id) const override;

  Result<Schema> GetKeySchema(const std::string& table_id = "") const;


  // Provide a way for write operations to wait when tablet schema is
  // being changed.
  ScopedRWOperationPause PauseWritePermits(CoarseTimePoint deadline);
  ScopedRWOperation GetPermitToWrite(CoarseTimePoint deadline);

  // Used from tests
  const std::shared_ptr<rocksdb::Statistics>& regulardb_statistics() const {
    return regulardb_statistics_;
  }

  const std::shared_ptr<rocksdb::Statistics>& intentsdb_statistics() const {
    return intentsdb_statistics_;
  }

  TransactionCoordinator* transaction_coordinator() {
    return transaction_coordinator_.get();
  }

  TransactionParticipant* transaction_participant() const {
    return transaction_participant_.get();
  }

  // Returns true if the tablet was created after a split but it has not yet had data from it's
  // parent which are now outside of its key range removed.
  Result<bool> StillHasOrphanedPostSplitData();

  // Wrapper for StillHasOrphanedPostSplitData. Conservatively returns true if
  // StillHasOrphanedPostSplitData failed, otherwise returns the result value.
  bool MayHaveOrphanedPostSplitData();

  // If true, we should report, in our heartbeat to the master, that loadbalancer moves should be
  // disabled. We do so, for example, when StillHasOrphanedPostSplitData() returns true.
  // Same policy as the split check: vector-index leftover is ignored when
  // vector_index_require_parent_data_compacted_before_split is false.
  bool ShouldDisableLbMove();

  Status ForceManualRocksDBCompact(docdb::SkipFlush skip_flush = docdb::SkipFlush::kFalse);

  // Closes the open table readers of the regular and intents DBs; see
  // rocksdb::DB::EvictTableReaders.
  // Returns the number of readers evicted.
  Result<size_t> EvictTableReaders();

  Status ForceRocksDBCompact(
      rocksdb::CompactionReason compaction_reason,
      docdb::SkipFlush skip_flush = docdb::SkipFlush::kFalse,
      rocksdb::SkipCorruptDataBlocksUnsafe skip_corrupt_data_blocks_unsafe =
          rocksdb::SkipCorruptDataBlocksUnsafe::kFalse);

  // Tiered storage. Records (target_tier, target_path_id) as this tablet's placement intent:
  // persists it to the superblock (RaftGroupMetadata::SetTargetTier) and points new flushes and
  // compaction outputs of the regular DB at that disk. Re-asserting an unchanged intent skips
  // the superblock write but still re-points the DB and resets the migration status. A DB
  // re-point that fails after the superblock write still resets the status and reports the
  // persisted target, then returns the error for the caller to retry.
  // target_path_id must be a tier_paths slot the caller already resolved within target_tier
  // (TSTabletManager::SelectPathIdForTier). A different target is refused with ServiceUnavailable
  // while a migration pass is in flight: nothing changes the target under a running pass. The
  // same target is accepted then too, as the re-assert above.
  Status SetTierMigrationTarget(const std::string& target_tier, uint32_t target_path_id);

  // Tiered storage. Starts one migration pass toward the persisted target: schedules a DB path
  // move for every live regular-DB SST outside the target directory and returns without waiting
  // for them. The moves run on the compaction/flush thread pool and the pass ends in
  // FinishTierMigrationPass once the last one reports; whatever it leaves behind (files busy
  // with a compaction, hard errors, files a concurrent flush/compaction landed on the old disk)
  // is for the next pass. Returns ServiceUnavailable while a pass is already in flight, or, with
  // expected_target (AlterTabletTier passes the target it just wrote), when a concurrent request
  // replaced the persisted target before this pass could claim the tablet.
  Result<TierMigrationStatus> StartTierMigrationPass(
      const std::optional<TierTarget>& expected_target = std::nullopt);

  // Tiered storage. The background reconciler's pass: StartTierMigrationPass plus the terminal
  // states. A scan that finds nothing outside the target directory marks the tablet kDone. A
  // tablet whose consecutive_failed_passes reached options.failed_pass_threshold is marked
  // kFailed and left alone until the next AlterTabletTier. Otherwise moves are scheduled as in
  // StartTierMigrationPass.
  Result<TierReconcileResult> RunTierReconcilePass(const TierReconcileOptions& options);

  // Tiered storage. Snapshot of the migration status; no DB scan.
  TierMigrationStatus tier_migration_status() const;

  // SetTierMigrationTarget followed by StartTierMigrationPass. Backs the AlterTabletTier RPC.
  // While a pass is in flight, the same target is not an error (a re-delivered request, or an
  // operator restarting a failing migration): the intent is re-asserted as for any accepted
  // request, and the result describes that pass. A different target is refused with
  // ServiceUnavailable and nothing is persisted: the moves cannot be cancelled, so accepting it
  // would leave the pass copying to a disk that is no longer the target and booking its outcome
  // against the new one. Also refused when a concurrent request replaced the target before this
  // one's pass could start.
  Result<TierMigrationStatus> AlterTabletTier(
      const std::string& target_tier, uint32_t target_path_id);

  // Reports which tier(s) and directories this tablet replica's live SSTs currently occupy.
  Result<TabletTierInfo> GetTierInfo() const;

  // Tiered storage. GetTierInfo's current_tier alone: the tier every live regular-DB SST sits
  // on, empty while they straddle more than one. Skips GetTierInfo's per-SST metadata scan in
  // the common case, a replica with a target whose SSTs are all under the target's disk, or that
  // has none yet: it is on that disk's tier. Only a replica with SSTs off that disk pays for the
  // scan, to tell one other tier from a straddle. For the tablet report, which can carry every
  // targeted replica at once.
  Result<std::string> CurrentStorageTier() const;

  rocksdb::DB* regular_db() const {
    return regular_db_.get();
  }

  rocksdb::DB* intents_db() const {
    return intents_db_.get();
  }

  // Set per-task cgroup on both regular and intents RocksDB instances for per-DB compaction mode.
  void SetRocksDbTaskCgroup(Cgroup* cgroup);

  // The only way to make any conclusion that a tablet is a product of a split is to check its key
  // bounds are initialized as it is supposed that these key bounds are setup during tablet split.
  const docdb::KeyBounds& key_bounds() const {
    return key_bounds_;
  }

  const docdb::EncodedPartitionBounds& encoded_partition_bounds() const {
    return encoded_partition_bounds_;
  }

  docdb::DocDB doc_db(TabletMetrics* metrics = nullptr) const {
    return {
        .regular = regular_db_.get(),
        .intents = intents_db_.get(),
        .key_bounds = &key_bounds_,
        .retention_policy = retention_policy_.get(),
        .metrics = metrics ? metrics : metrics_.get(),
        .abort_source = &abort_pending_op_source_ };
  }

  struct SplitKeysData {
    std::vector<std::string> encoded_keys;
    std::vector<std::string> partition_keys;
  };

  // Returns a set of split keys that split the tablet data into split_factor number of
  // approximately even partitions.
  // - If FLAGS_use_cross_split_key_detection_algorithm is set, DoGetSplitKeysCross is used for
  //   any split_factor and both hash and range partitioning.
  // - Otherwise:
  //   - split_factor == 2: an approximate middle key is determined.
  //   - split_factor > 2 and hash-partitioning: hash-space arithmetic returns a set of split keys.
  //   - split_factor > 2 and range-partitioning: not supported.
  Result<SplitKeysData> GetSplitKeys(int split_factor) const;

  std::string TEST_DocDBDumpStr(
      docdb::IncludeIntents include_intents = docdb::IncludeIntents::kFalse,
      docdb::IncludeWriteTime include_write_time = docdb::IncludeWriteTime::kTrue);

  void TEST_DocDBDumpToContainer(
      std::unordered_set<std::string>& out, docdb::IncludeIntents include_intents,
      docdb::IncludeWriteTime include_write_time = docdb::IncludeWriteTime::kTrue);

  void TEST_DocDBDumpToContainer(
    std::vector<std::string>& out, docdb::IncludeIntents include_intents,
    docdb::IncludeWriteTime include_write_time = docdb::IncludeWriteTime::kTrue);

  // Dumps DocDB contents to log, every record as a separate log message, with the given prefix.
  void TEST_DocDBDumpToLog(docdb::IncludeIntents include_intents);

  Result<size_t> TEST_CountDBRecords(docdb::StorageDbType db_type);

  Status CreateReadIntents(
      IsolationLevel level,
      const TransactionMetadataMsg& transaction_metadata,
      const SubTransactionMetadataMsg& subtransaction_metadata,
      const QLReadRequestMsgs& ql_batch,
      const PgsqlReadRequestMsgs& pgsql_batch,
      docdb::LWKeyValueWriteBatchPB* out);

  uint64_t GetCurrentVersionSstFilesSize() const;
  uint64_t GetCurrentVersionSstFilesUncompressedSize() const;
  std::pair<uint64_t, uint64_t> GetCurrentVersionSstFilesAllSizes() const;
  uint64_t GetCurrentVersionNumSSTFiles() const;

  // Aggregate of the regular DB's per-file SST statistics; null unless the collector that produces
  // them is enabled (--docdb_enable_sst_stats_collector).
  //
  // Returns a share of the aggregator rather than a raw pointer: Truncate and snapshot restore
  // reopen the regular DB on a live tablet and install a new aggregator, and a caller must not be
  // left reading the old one's mutex after it is freed. Holding the returned pointer keeps that
  // instance alive; it stops being the tablet's current one, which only costs the caller a stale
  // reading.
  std::shared_ptr<docdb::SstStatsAggregator> sst_stats() const EXCLUDES(sst_stats_mutex_);

  // Recomputes the aggregate from the whole live file set, correcting for the file-set changes the
  // RocksDB listener does not see. Runs on a timer from TSTabletManager; no-op when the collector
  // is disabled.
  Status ResyncSstStats();

  void ListenNumSSTFilesChanged(std::function<void()> listener);

  // Returns the number of memtables in intents and regular db-s.
  std::pair<int, int> GetNumMemtables() const;

  void SetHybridTimeLeaseProvider(HybridTimeLeaseProvider provider) {
    ht_lease_provider_ = std::move(provider);
  }

  // When a compaction starts with a particular "history cutoff" timestamp, it calls this function
  // to disallow reads at a time lower than that history cutoff timestamp, to avoid reading
  // invalid/incomplete data.
  //
  // Returns true if the new history cutoff timestamp was successfully registered, or false if
  // it can't be used because there are pending reads at lower timestamps.
  HybridTime Get(HybridTime lower_bound);

  bool ShouldApplyWrite();

  // Returns true if any backing RocksDB (regular_db or intents_db) is in a hard write stop.
  // Lightweight check on atomic counters, safe to call from outside consensus locks.
  bool AreWritesStopped();

  Status TEST_SwitchMemtable();

  // Initialize RocksDB's max persistent op id and hybrid time to that of the operation state.
  // Necessary for cases like truncate or restore snapshot when RocksDB is reset.
  Status ModifyFlushedFrontier(
      const docdb::ConsensusFrontier& value,
      rocksdb::FrontierModificationMode mode,
      FlushFlags flags = FlushFlags::kAllDbs);

  // Get the isolation level of the given transaction from the metadata stored in the provisional
  // records RocksDB.
  Result<IsolationLevel> GetIsolationLevel(const LWTransactionMetadataPB& transaction) override;
  Result<IsolationLevel> GetIsolationLevel(const TransactionMetadataPB& transaction) override;

  // Creates an on-disk sub tablet of this tablet with specified ID, partition and key bounds.
  // Flushes this tablet data onto disk before creating sub tablet.
  // Also updates flushed frontier for regular and intents DBs to match split_op_id and
  // split_op_hybrid_time.
  // In case of error the child tablet could be partially persisted on disk.
  Result<RaftGroupMetadataPtr> CreateSplitChildTablet(
      const TabletId& tablet_id, const dockv::Partition& partition,
      const docdb::KeyBounds& key_bounds, const OpId& split_op_id,
      const HybridTime& split_op_hybrid_time);

  // Scans the intent db. Potentially takes a long time. Used for testing/debugging.
  Result<int64_t> CountIntents();

  // Whether the intents DB holds external intents of a transaction replicated by xCluster, which is
  // applied when its apply record arrives.
  Result<bool> HasExternalIntents() const;

  // Get all the entries of intent db.
  // Potentially takes a long time. Used for testing/debugging.
  Status ReadIntents(std::vector<std::string>* resp);

  using LogIndexFactorCallback = std::function<
      void(const std::string& name, int64_t index, const std::string& extra)>;

  // Flushes storages idle for too long, then returns the lowest Raft index that is not yet
  // flushed by some storage, so WAL entries from it on must be retained. Returns the max int64
  // value when all storages are flushed. Reports each storage's bound via `add_factor`.
  Result<int64_t> EarliestNeededLogIndex(
      const yb::OpId& latest_log_entry_op_id, const LogIndexFactorCallback& add_factor);

  // Flushed intents db if necessary.
  void FlushIntentsDbIfNecessary(const yb::OpId& lastest_log_entry_op_id);

  // The vector index part of EarliestNeededLogIndex: the lowest Raft index some vector index holds
  // only in memory. Along the way flushes every index whose oldest such operation is more than
  // vector_index_num_raft_ops_to_force_flush behind the log tail, so an index that stopped
  // receiving vectors does not retain WAL segments indefinitely.
  Result<int64_t> EarliestNeededLogIndexForVectorIndexes(
      const yb::OpId& latest_log_entry_op_id, const LogIndexFactorCallback& add_factor);

  // May modify the flushed op_id of intents db.
  Status MayModifyIntentsDbFlushedOpId();

  // After a regular DB flush, advances the flushed OpId of deactivated vector indexes that hold
  // nothing unflushed to the regular DB's.
  Status MayAdvanceDeactivatedVectorIndexesFlushedOpId();

  bool is_sys_catalog() const { return is_sys_catalog_; }
  bool IsTransactionalRequest(bool is_ysql_request) const override;

  void SetCleanupPool(ThreadPool* snapshot_cleanup_pool, rpc::Scheduler* scheduler);

  TabletSnapshots& snapshots() {
    return *snapshots_;
  }

  TabletVectorIndexes& vector_indexes() {
    return *vector_indexes_;
  }

  const TabletVectorIndexes& vector_indexes() const {
    return *vector_indexes_;
  }

  SnapshotCoordinator* snapshot_coordinator() {
    return snapshot_coordinator_;
  }

//------------------------------------------------------------------------------------------------
// CDC Related

  docdb::YQLRowwiseIteratorIf* cdc_iterator() {
    return cdc_iterator_;
  }

  Status SetAllCDCRetentionBarriersUnlocked(
      int64 cdc_wal_index, OpId cdc_sdk_intents_op_id, MonoDelta cdc_sdk_op_id_expiration,
      HybridTime cdc_sdk_history_cutoff, bool require_history_cutoff,
      bool initial_retention_barrier, HybridTime min_start_ht_cdc_unstreamed_txns,
      CDCRetentionBarrierMoveSelector barrier_move_selector = {});

  Status SetAllInitialCDCRetentionBarriers(
      log::Log* log, int64 cdc_wal_index, OpId cdc_sdk_intents_op_id,
      HybridTime cdc_sdk_history_cutoff, bool require_history_cutoff,
      CDCRetentionBarrierMoveSelector barrier_move_selector = {});

  Status SetAllInitialCDCSDKRetentionBarriers(
      log::Log* log, OpId cdc_sdk_op_id, HybridTime cdc_sdk_history_cutoff,
      bool require_history_cutoff);

  Result<bool> MoveForwardAllCDCRetentionBarriers(
      log::Log* log, int64 cdc_wal_index, OpId cdc_sdk_intents_op_id,
      MonoDelta cdc_sdk_op_id_expiration, HybridTime cdc_sdk_history_cutoff,
      bool require_history_cutoff, CDCRetentionBarrierMoveSelector barrier_move_selector = {});

  HybridTime GetMinStartHTCDCUnstreamedTxns(log::Log* log) const;

  HybridTime GetMinStartHTRunningTxnsForCDCProducer() const;

  HybridTime GetMinStartHTRunningTxnsForCDCLogCallback() const;

  //------------------------------------------------------------------------------------------------

  // Allows us to add tablet-specific information that will get deref'd when the tablet does.
  std::shared_ptr<void> AddAdditionalMetadata(
      const std::string& key, std::shared_ptr<void> additional_metadata) {
    std::lock_guard lock(control_path_mutex_);
    auto result = additional_metadata_.emplace(key, std::move(additional_metadata));
    return result.first->second;
  }

  std::shared_ptr<void> GetAdditionalMetadata(const std::string& key) {
    std::lock_guard lock(control_path_mutex_);
    auto val = additional_metadata_.find(key);
    return (val != additional_metadata_.end()) ? val->second : nullptr;
  }

  size_t RemoveAdditionalMetadata(const std::string& key) {
    std::lock_guard lock(control_path_mutex_);
    return additional_metadata_.erase(key);
  }

  void InitRocksDBBaseOptions(rocksdb::Options* options);

  // See docdb::InitRocksDBOptionsWithoutTableFactory vs docdb::InitRocksDBOptions.
  void InitRocksDBOptionsWithoutTableFactory(
      rocksdb::Options* options, const std::string& log_prefix);
  void InitRocksDBOptions(
      rocksdb::Options* options, const std::string& log_prefix, docdb::StorageDbType db_type);

  TabletRetentionPolicy* RetentionPolicy() override {
    return retention_policy_.get();
  }

  // Triggers a compaction on this tablet if it is the result of a tablet split but has not yet been
  // compacted. It is an error to call this method if a post-split compaction has been triggered
  // previously by this tablet.
  void TriggerPostSplitCompactionIfNeeded();

  // Triggers a manual compaction on this tablet (e.g. post tablet split, scheduled).
  // It is an error to call this function if it was called previously
  // and that compaction has not yet finished.
  Status TriggerManualCompactionIfNeeded(
      rocksdb::CompactionReason reason, IncludeVectorIndexes include_vector_indexes);

  // Triggers an admin full compaction on this tablet.
  Status TriggerAdminFullCompactionIfNeeded(const ManualCompactionOptions& options);

  bool HasActiveFullCompaction();
  bool HasActiveFullCompactionUnlocked() const REQUIRES(full_compaction_token_mutex_);

  bool HasActiveTTLFileExpiration();

  // Indicates whether this tablet can currently be compacted by any (non-admin) triggered
  // full compaction.
  bool IsEligibleForFullCompaction();

  // Returns ServiceUnavailable until DoEnableCompactions enables compactions, e.g. during startup.
  Status CheckCompactionsEnabled() const;

  // Waits until DoEnableCompactions enables compactions, which a tablet completing startup does
  // soon. Fails if the tablet shuts down, or if its peer fails and so never completes startup.
  Status WaitCompactionsEnabled(CoarseTimePoint deadline) const;

  // Verifies the data on this tablet for consistency. Returns status OK if checks pass.
  Status VerifyDataIntegrity();

  Status CheckOperationAllowed(const OpId& op_id, consensus::OperationType op_type)
      EXCLUDES(operation_filters_mutex_);

  void RegisterOperationFilter(OperationFilter* filter) EXCLUDES(operation_filters_mutex_);
  // Tolerates a filter that is not registered (an operation aborted before it was added as
  // pending unregisters in RemovedFromPending regardless).
  void UnregisterOperationFilter(OperationFilter* filter) EXCLUDES(operation_filters_mutex_);

  void SplitDone();
  Status RestoreStarted(const TxnSnapshotRestorationId& restoration_id);
  Status RestoreFinished(
      const TxnSnapshotRestorationId& restoration_id, HybridTime restoration_hybrid_time);
  Status CheckRestorations(const RestorationCompleteTimeMap& restoration_complete_time);

  bool txns_enabled() const {
    return txns_enabled_;
  }

  client::YBClient& client() {
    return *client_future_.get();
  }

  client::TransactionManager& transaction_manager() {
    return transaction_manager_provider_();
  }

  // Returns the cached metadata cache.
  client::YBMetaDataCache* YBMetaDataCache();

  // Resets the metadata cache if present.
  void ResetYBMetaDataCache();

  // Should only be used in code that could be executed from Raft operations apply or other
  // callsites that doesn't handle RocksDB shutdown start (without destroy, see
  // Tablet::StartShutdownStorages, rocksdb::DB::StartShutdown) during operation, so tablet shutdown
  // will wait till their completion and don't fail Raft operation apply.
  ScopedRWOperation CreateScopedRWOperationBlockingRocksDbShutdownStart(
      const CoarseTimePoint deadline = CoarseTimePoint()) const;

  // Should NOT be used in code that might be executed from Raft operations apply or callsites that
  // doesn't handle RocksDB start shutdown during operation, so we can start shutdown of RocksDB
  // without waiting for these operations and they might be aborted during tablet shutdown.
  ScopedRWOperation CreateScopedRWOperationNotBlockingRocksDbShutdownStart(
      const CoarseTimePoint deadline = CoarseTimePoint()) const;

  Result<TransactionOperationContext> CreateTransactionOperationContext(
      const TransactionMetadataPB& transaction_metadata,
      bool is_ysql_catalog_table,
      const SubTransactionMetadataPB* subtransaction_metadata = nullptr) const;

  Result<TransactionOperationContext> CreateTransactionOperationContext(
      const LWTransactionMetadataPB& transaction_metadata,
      bool is_ysql_catalog_table,
      const LWSubTransactionMetadataPB* subtransaction_metadata = nullptr) const;

  bool XClusterReplicationCaughtUpToTime(HybridTime txn_commit_ht);

  // Store the new AutoFlags config to disk and then applies it. Error Status is returned only for
  // critical failures.
  Status ProcessAutoFlagsConfigOperation(const AutoFlagsConfigPB& config);

  std::string LogPrefix() const;

  // Populate tablet_locks_info with lock information pertaining to locks persisted in intents_db of
  // this tablet. If transactions is not empty, restrict returned information to locks which are
  // held or requested by the given set of transactions and restrict locks to those which are not
  // present in the associated aborted subtxns.
  Status GetLockStatus(
      const std::map<TransactionId, SubtxnSet>& transactions,
      TabletLockInfoPB* tablet_lock_info,
      uint64_t max_single_shard_waiter_start_time_us,
      uint32_t max_txn_locks_per_tablet) const;

  // The returned SchemaPackingProvider lives only as long as this.
  docdb::SchemaPackingProvider& GetSchemaPackingProvider();

  // 1. Pauses new read/write operations that block RocksDB shutdown and wait for all of those that
  // are pending to complete.
  // 2. Starts RocksDB shutdown (that might abort some of the rest of read/write operations).
  // 3. If abort_ops is specified, aborts pending RocksDB operations that are abortable.
  // 4. Pauses new read/write operations and wait for all of those that are pending to complete.
  // Returns TabletScopedRWOperationPauses that are preventing new read/write operations from being
  // started.
  TabletScopedRWOperationPauses StartShutdownStorages(
      DisableFlushOnShutdown disable_flush_on_shutdown, AbortOps abort_ops,
      Stop stop = Stop::kFalse);

  // Returns DB paths for destructed in-memory RocksDBs objects, so caller can delete on-disk
  // directories if needed.
  std::vector<std::string> CompleteShutdownStorages(
      const TabletScopedRWOperationPauses& ops_pauses);

  Status OpenKeyValueTablet();

  // Returns a pointer to the TableInfo corresponding to the colocated table. When called with
  // 'kColocationIdNotSet', returns the TableInfo of the parent/primary table.
  Result<TableInfoPtr> GetTableInfo(ColocationId colocation_id) const override;

  // Breaks tablet data into ranges of approximately range_size_bytes each, at most into
  // `max_num_ranges` and adds to `keys_buffer` a list of these ranges boundary keys (depending on
  // is_forward).
  //
  // It is guaranteed that returned keys are:
  // - valid encoded DocKeys or encoded partition keys (see GetEncodedPartitionKey in
  //   dockv/partition.h).
  // - at most max_key_length bytes.
  //
  // Both lower_bound_key and upper_bound_key are exclusive and should be valid encoded DocKeys or
  // encoded partition keys (see GetEncodedPartitionKey in dockv/partition.h).
  // They are adjusted by this function to be within the following boundaries:
  // - For a colocated table: the colocated_table_id key prefix
  // - For non-colocated: tablet partition bounds.
  // Note: the max_key_length cap above applies to the full encoded DocKeys retrieved from the data;
  // the terminating tablet boundary key is returned as-is and is not length-capped.
  //
  // If `is_forward` is set, list will consist of:
  // - 1st_range_boundary_key \in (adjusted_lower_bound_key, adjusted_upper_bound_key)
  // - 2nd_range_boundary_key \in (1st_range_boundary_key, adjusted_upper_bound_key)
  // ...
  // - nth_range_boundary_key \in ((n-1)th_range_boundary_key, adjusted_upper_bound_key]
  //   or empty key iff next tablet can't have more keys (meaning we've already reached
  //   specified upper_bound_key or the end of the last tablet).
  //
  // If `is_forward` is not set, list will consist of:
  // - 1st_range_boundary_key \in (adjusted_lower_bound_key, adjusted_upper_bound_key)
  // - 2nd_range_boundary_key \in (adjusted_lower_bound_key, 1st_range_boundary_key)
  // ...
  // - nth_range_boundary_key \in [adjusted_lower_bound_key, (n-1)_th_range_boundary_key)
  //   or empty key iff next tablet can't have more keys (meaning we've already reached
  //   specified lower_bound_key or the beginning of the first tablet).
  //
  // where n <= max_num_ranges.
  // max_num_ranges set to 0 is treated as no limit on number of ranges.
  Status GetTabletKeyRanges(
      Slice lower_bound_key, Slice upper_bound_key, uint64_t max_num_ranges,
      uint64_t range_size_bytes, Direction direction, uint32_t max_key_length,
      WriteBuffer* keys_buffer, TableIdView colocated_table_id = "") const;

  Status TEST_GetTabletKeyRanges(
      Slice lower_bound_key, Slice upper_bound_key, uint64_t max_num_ranges,
      uint64_t range_size_bytes, Direction direction, uint32_t max_key_length,
      std::function<void(Slice key)> callback, const TableId& colocated_table_id = "") const {
    return GetTabletKeyRanges(
        lower_bound_key, upper_bound_key, max_num_ranges, range_size_bytes, direction,
        max_key_length, std::move(callback), colocated_table_id);
  }

  Status AbortActiveTransactions(
      CoarseTimePoint deadline, std::optional<TransactionId>&& exclude_txn_id = std::nullopt) const;

  // TODO: Move mutex to private section.
  // Lock used to serialize the creation of RocksDB checkpoints.
  mutable std::mutex create_checkpoint_lock_;

  void CleanupIntentFiles();

  void TEST_SleepBeforeApplyIntents(MonoDelta value) {
    TEST_sleep_before_apply_intents_.store(value, std::memory_order_relaxed);
  }

  void TEST_SleepBeforeDeleteIntentsFile(MonoDelta value) {
    TEST_sleep_before_delete_intents_file_ = value;
  }

  void TEST_SetDisableFlushOnShutdown(bool value) {
    TEST_disable_flush_on_shutdown_ = value;
  }

  // Tiered storage: stands in for the hooks TabletInitData carries on a tserver.
  void TEST_SetTierMigrationHooks(std::shared_ptr<TierMigrationHooks> hooks) {
    tier_migration_hooks_ = std::move(hooks);
  }

  // Reads the current value of FLAGS_rocksdb_compact_flush_rate_limit_bytes_per_sec and
  // updates both regular db and intents db rate limiter speed.
  void RefreshCompactFlushRateLimitBytesPerSec();
  void SetCompactFlushRateLimitBytesPerSec(int64_t bytes_per_sec);

  void SetAllowCompactionFailures(rocksdb::AllowCompactionFailures allow_compaction_failures);

  Status GetSafeTimeReadOperationData(
      const ReadHybridTime& read_hybrid_time, CoarseTimePoint deadline,
      docdb::ReadOperationData& read_operation_data) const;

  Status GetSafeTimeReadOperationData(
      const ReadHybridTime& read_hybrid_time,
      docdb::ReadOperationData& read_operation_data) const {
    return GetSafeTimeReadOperationData(
        read_hybrid_time, CoarseTimePoint::max(), read_operation_data);
  }

  Status DumpTabletData(
      WritableFile* file, uint64_t read_ht, CoarseTimePoint deadline, uint64_t& xor_hash,
      uint64_t& row_count) const;

 private:
  friend class Iterator;
  friend class TabletPeerTest;
  friend class ScopedReadOperation;
  friend class TabletComponent;

  class RocksDbListener;
  class RegularRocksDbListener;

  FRIEND_TEST(TestTablet, TestGetLogRetentionSizeForIndex);

  virtual Status CreateTabletDirectories(const std::string& db_dir, FsManager* fs);

  std::vector<ColumnId> GetColumnSchemasForIndex(
      const std::vector<qlexpr::IndexInfo>& indexes);

  void DocDBDebugDump(std::vector<std::string>* lines);

  // Enable the colocated table-tombstone caches of this tablet's DocReadContexts, which are
  // constructed unarmed (watermark kMax, cache off). Call after any path that builds new contexts.
  // Skipping it only costs the optimization for those fresh contexts - never correctness. That
  // does not describe RestoreCheckpoint, which can leave an already-armed warm cache over swapped
  // RocksDB data (separate follow-up: unarm/re-arm at end of restore).
  void ArmColocatedTombstoneCaches();

  Status WriteTransactionalBatch(
      int64_t batch_idx,  // index of this batch in its transaction
      const docdb::LWKeyValueWriteBatchPB& put_batch, HybridTime hybrid_time,
      const storage::UserFrontiers& frontiers);

  Result<TransactionOperationContext> CreateTransactionOperationContext(
      const std::optional<TransactionId>& transaction_id, bool is_ysql_catalog_table,
      const SubTransactionMetadataPB* subtransaction_metadata = nullptr) const;

  Result<TransactionOperationContext> CreateTransactionOperationContext(
      const std::optional<TransactionId>& transaction_id, bool is_ysql_catalog_table,
      const LWSubTransactionMetadataPB* subtransaction_metadata) const;

  // Pause new read/write operations that are blocking/not blocking start of RocksDB shutdown and
  // wait for all such pending read/write operations to finish.
  // If stop is false, ScopedRWOperation constructor will wait while ScopedRWOperationPause is
  // alive.
  // If stop is true, ScopedRWOperation constructor will create an instance with an error (see
  // ScopedRWOperation::ok()) while ScopedRWOperationPause is alive.
  ScopedRWOperationPause PauseReadWriteOperations(
      BlockingRocksDbShutdownStart blocking_rocksdb_shutdown_start, Stop stop = Stop::kFalse);

  // Attempt to delete on-disk RocksDBs from all provided db_paths, even if errors are encountered.
  // Return the first error encountered.
  Status DeleteStorages(const std::vector<std::string>& db_paths);

  Status DoEnableCompactions();

  std::string LogPrefix(docdb::StorageDbType db_type) const;

  bool MayTargetMultipleTablets(
      const PgsqlReadRequestMsg& pgsql_read_request, size_t row_count) const;

  const std::string* NextReadPartitionKey(const PgsqlReadRequestMsg& pgsql_read_request) const;

  bool SwitchToNextTablet(
    const PgsqlReadRequestMsg& pgsql_read_request, const PgsqlResponseMsg& response) const;

  Status TriggerManualCompactionSyncUnsafe(
      rocksdb::CompactionReason reason,
      rocksdb::SkipCorruptDataBlocksUnsafe skip_corrupt_data_blocks_unsafe);

  Status TriggerManualCompactionSyncUnsafe(const ManualCompactionOptions& options);

  Status TriggerManualCompactionSync(const ManualCompactionOptions& options);

  Status TriggerVectorIndexCompactionSync(const ManualCompactionOptions& options);

  Status ForceRocksDBCompact(
      const rocksdb::CompactRangeOptions& regular_options,
      const rocksdb::CompactRangeOptions& intents_options);

  // Tiered storage: the tier_paths entry for path_id, and just its directory.
  Result<TierPathInfo> LookupTierPath(uint32_t path_id) const;
  Result<std::string> LookupTierDir(uint32_t path_id) const;

  // Tiered storage: file numbers of the live regular-DB SSTs not on target_path_id, i.e. what a
  // migration pass still has to move.
  std::vector<uint64_t> CollectTierMigrationCandidates(uint32_t target_path_id) const;

  // Tiered storage: checks the regular DB is open and target_path_id is a disk of target_tier.
  // The returned operation keeps the DB open for as long as the caller holds it.
  Result<ScopedRWOperation> CheckTierTargetUsable(
      const std::string& target_tier, uint32_t target_path_id);

  // Tiered storage: the one place an open tablet's target is written; creation, remote bootstrap
  // and OpenTablet's path_id repair write it before the Tablet exists. Refuses a different target
  // while a pass is in flight, so a pass always runs toward the current persisted target; the
  // same target is a re-assert. Sets *changed to whether the target or the migration state
  // changed, for the caller to report (NotifyTierStateChanged) once it has released the locks;
  // set on an error too, since a failed DB update comes after the target is persisted.
  Status SetTierMigrationTargetUnlocked(
      const std::string& target_tier, uint32_t target_path_id, bool* changed)
      REQUIRES(tier_target_mutex_);

  // Tiered storage: intent (re)asserted. Convergence is unproven again and earlier failures no
  // longer count toward kFailed. Returns whether the state changed.
  bool ReassertTierIntentUnlocked() REQUIRES(tier_migration_mutex_);

  // Tiered storage: the pass behind StartTierMigrationPass and RunTierReconcilePass. With
  // expected_target, the claim also checks that the persisted target is still that one. Fires
  // TierMigrationHooks::tier_state_changed when the pass changed the migration state.
  Result<TierReconcileResult> RunTierMigrationPass(
      const TierReconcileOptions& options, ReconcilerPass reconciler_pass,
      const std::optional<TierTarget>& expected_target);
  Result<TierReconcileResult> DoRunTierMigrationPass(
      const TierReconcileOptions& options, ReconcilerPass reconciler_pass,
      const std::optional<TierTarget>& expected_target);

  // Tiered storage: whether (target_tier, target_path_id) is the persisted target.
  bool IsPersistedTierTarget(const std::string& target_tier, uint32_t target_path_id) const
      REQUIRES(tier_target_mutex_);

  // Tiered storage: OK while (target_tier, target_path_id) is still the persisted target,
  // ServiceUnavailable naming the replacement otherwise.
  Status CheckTierTargetStillPersisted(const std::string& target_tier, uint32_t target_path_id)
      const REQUIRES(tier_target_mutex_);

  // Tiered storage: schedules one ScheduleDBPathMove call per candidate file. Each callback may
  // run inline, on this thread, if the pool rejects the task. Does not block.
  void ScheduleTierMigrationFiles(
      std::shared_ptr<TierMigrationPass> pass, std::vector<uint64_t> candidates);

  // Tiered storage: callback for one file's move. May run inline on the scheduling thread, on a
  // compaction-pool thread, or during tablet shutdown (RocksDB shutdown aborts queued moves).
  void OnTierMigrationFileDone(
      const std::shared_ptr<TierMigrationPass>& pass, const Status& status);

  // Tiered storage: runs once every move of a pass has reported, and publishes the tallies.
  void FinishTierMigrationPass(const std::shared_ptr<TierMigrationPass>& pass);

  // Tiered storage: TierMigrationHooks::wake_reconciler, when there is one.
  void WakeTierMigrationReconciler();

  // Tiered storage: TierMigrationHooks::tier_state_changed, when there is one. Never call it
  // with tier_migration_mutex_ or tier_target_mutex_ held: the hook takes the tablet manager's
  // lock, which must not nest under a tablet's locks.
  void NotifyTierStateChanged();

  // Opens read-only rocksdb at the specified directory and checks for any file corruption.
  Status OpenDbAndCheckIntegrity(const std::string& db_dir, docdb::StorageDbType db_type);

  // Add or remove restoring operation filter if necessary.
  // If reset_split is true, also reset split state.
  void SyncRestoringOperationFilter(ResetSplit reset_split) EXCLUDES(operation_filters_mutex_);
  void UnregisterOperationFilterUnlocked(OperationFilter* filter)
    REQUIRES(operation_filters_mutex_);

  Status AddTableInMemory(const TableInfoPB& table_info, const OpId& op_id, HybridTime ht);

  // Whether a colocated table about to be added owns a vector reverse mapping with a vector column,
  // and the tablet already has entries under its colocation id.
  bool NeedsVectorReverseMappingRepair(
      const Schema& schema,
      const google::protobuf::RepeatedPtrField<dockv::SchemaPackingPB>& old_schema_packings);

  // Split/LB policy: true when this tablet still has parent data that should block a further
  // split (or, today, a load-balancer move). RocksDB leftover always counts; vector-index leftover
  // counts only when vector_index_include_into_post_split_compaction and
  // vector_index_require_parent_data_compacted_before_split are both true.
  // Compaction retry uses NeedPostSplitCompaction() instead, which ignores the require flag.
  bool StillHasOrphanedPostSplitDataAbortable();

  // True when a post-split compaction should be (re)scheduled: split child with RocksDB parent
  // data still present, or with a vector index post-split compaction still required.
  bool NeedPostSplitCompaction();

  // Split child whose RocksDB parent data has not been compacted away yet. The RocksDB half of
  // NeedPostSplitCompaction(); the tier migration pass waits on this alone.
  bool HasUncompactedRocksDbParentData() const;

  template <class PB>
  Result<IsolationLevel> DoGetIsolationLevel(const PB& transaction);

  Status GetTabletKeyRanges(
      Slice lower_bound_key, Slice upper_bound_key, uint64_t max_num_ranges,
      uint64_t range_size_bytes, Direction direction, uint32_t max_key_length,
      std::function<void(Slice key)> callback, TableIdView colocated_table_id) const;

  // Returns approximate middle key for tablet split:
  // - for hash-based partitions: encoded hash code in order to split by hash code.
  // - for range-based partitions: encoded doc key in order to split by row.
  // If `partition_split_key` is specified it will be updated with partition middle key for
  // hash-based partitions only (to prevent additional memory copying), as partition middle key for
  // range-based partitions always matches the returned middle key.
  Result<std::string> GetEncodedMiddleSplitKey(std::string* partition_split_key = nullptr) const;

  // Validates a RocksDB-produced candidate split key: rejects meta/internal records, trims to the
  // DocKey prefix used as a partition boundary, and checks tablet/partition bounds.
  // On success returns the encoded split key. For hash partitioning, optionally fills
  // partition_split_key with the hash-code partition key.
  Result<std::string> ValidateAndEncodeSplitKey(
      std::string split_key, std::string* partition_split_key = nullptr) const;

  // Returns split_factor - 1 split keys chosen so that each resulting range holds roughly the same
  // amount of SST data, using RocksDB's Cross()/FindTargetKey() size estimates rather than key
  // counts. Works for both partitioning schemes and any split_factor. Gated by
  // FLAGS_use_cross_split_key_detection_algorithm.
  Result<SplitKeysData> DoGetSplitKeysCross(const int split_factor) const;

  // Returns the first legal split boundary after encoded_key (an output of
  // ValidateAndEncodeSplitKey) as {encoded key, partition key}: hash code + 1, or the next
  // existing DocKey. nullopt if none is inside the tablet or it fails validation; errors only
  // on read or encoding failure.
  Result<std::optional<std::pair<std::string, std::string>>> NextSplitBoundary(
      Slice encoded_key, Slice partition_key) const;

  // Refer to Tablet::GetSplitKeys(...) for the description.
  Result<SplitKeysData> DoGetSplitKeys(int split_factor) const;

  Status ProcessPgsqlGetTableKeyRangesRequest(
      const LWPgsqlReadRequestPB& req, PgsqlReadRequestResult* result) const;

  template <class TransactionMetadata, class SubTransactionMetadata>
  Result<TransactionOperationContext> DoCreateTransactionOperationContext(
      const TransactionMetadata& transaction_metadata,
      bool is_ysql_catalog_table,
      const SubTransactionMetadata* subtransaction_metadata) const;

  template <class SubTransactionPB>
  Result<TransactionOperationContext> DoCreateTransactionOperationContext(
      const std::optional<TransactionId>& transaction_id, bool is_ysql_catalog_table,
      const SubTransactionPB* subtransaction_metadata) const;

  template <class Out>
  void TEST_DocDBDumpToContainerImpl(
      Out& out, docdb::IncludeIntents include_intents, docdb::IncludeWriteTime include_write_time);

  std::unique_ptr<const Schema> key_schema_;

  RaftGroupMetadataPtr metadata_;
  TableType table_type_;

  // Lock protecting access to the 'components_' member (i.e the rowsets in the tablet)
  //
  // Shared mode:
  // - Writers take this in shared mode at the same time as they obtain an MVCC hybrid_time
  //   and capture a reference to components_. This ensures that we can use the MVCC hybrid_time
  //   to determine which writers are writing to which components during compaction.
  // - Readers take this in shared mode while capturing their iterators. This ensures that
  //   they see a consistent view when racing against flush/compact.
  //
  // Exclusive mode:
  // - Flushes/compactions take this lock in order to lock out concurrent updates.
  //
  // NOTE: callers should avoid taking this lock for a long time, even in shared mode.
  // This is because the lock has some concept of fairness -- if, while a long reader
  // is active, a writer comes along, then all future short readers will be blocked.
  // TODO: now that this is single-threaded again, we should change it to rw_spinlock
  mutable rw_spinlock component_lock_;

  scoped_refptr<log::LogAnchorRegistry> log_anchor_registry_;
  std::shared_ptr<MemTracker> mem_tracker_;
  // Specifies parent tserver-wise mem trackers under which per-tablet BlockBasedTable and
  // BlockBasedTableBuilder mem trackers would be grouped.
  // parent_block_based_table_builder_mem_tracker_ is optional, if not set, BlockBasedTableBuilder
  // mem tracker will be added under corresponding per-RocksDB mem tracker (as of 2026-03-11:
  // [Regular|Intents]DB->tablet-<tablet_id>->Tablets_overhead->server->root).
  std::shared_ptr<MemTracker> parent_block_based_table_mem_tracker_;
  std::shared_ptr<MemTracker> parent_block_based_table_builder_mem_tracker_;
  // Mem trackers for BlockBasedTable and BlockBasedTableBuilder components for each of RegularDB
  // and IntentsDB.
  std::shared_ptr<MemTracker> regulardb_block_based_table_mem_tracker_;
  std::shared_ptr<MemTracker> regulardb_block_based_table_builder_mem_tracker_;
  std::shared_ptr<MemTracker> intentsdb_block_based_table_mem_tracker_;
  std::shared_ptr<MemTracker> intentsdb_block_based_table_builder_mem_tracker_;

  MetricEntityPtr tablet_metrics_entity_;
  MetricEntityPtr table_metrics_entity_;
  MemTrackerPtr metric_mem_tracker_;
  std::unique_ptr<TabletMetrics> metrics_;
  std::shared_ptr<void> metric_detacher_;

  // A pointer to the server's clock.
  scoped_refptr<server::Clock> clock_;

  MvccManager mvcc_;

  enum State {
    kInitialized,
    kBootstrapping,
    kOpen,
    kShutdown
  };
  State state_ = kInitialized;

  // Set by DoEnableCompactions. RocksDB instances are opened with compactions disabled, e.g. at
  // startup and when a restore reopens them.
  std::atomic<bool> compactions_enabled_{false};

  // Fault hooks. In production code, these will always be nullptr.
  std::shared_ptr<CompactionFaultHooks> compaction_hooks_;
  std::shared_ptr<FlushFaultHooks> flush_hooks_;
  std::shared_ptr<FlushCompactCommonHooks> common_hooks_;

  // Statistics for the RocksDB database.
  std::shared_ptr<rocksdb::Statistics> regulardb_statistics_;
  std::shared_ptr<rocksdb::Statistics> intentsdb_statistics_;

  // RocksDB database instances for key-value tables.
  std::unique_ptr<rocksdb::DB> regular_db_;
  std::unique_ptr<rocksdb::DB> intents_db_;
  std::atomic<bool> rocksdb_shutdown_requested_{false};

  // Optional key bounds (see docdb::KeyBounds) served by this tablet.
  docdb::KeyBounds key_bounds_;

  docdb::EncodedPartitionBounds encoded_partition_bounds_;

  // This is for docdb fine-grained locking.
  docdb::SharedLockManager shared_lock_manager_;

  // For the block cache and memory manager shared across tablets
  const TabletOptions tablet_options_;

  mutable std::shared_mutex mutable_tablet_options_mutex_;
  MutableTabletOptions mutable_tablet_options_ GUARDED_BY (mutable_tablet_options_mutex_);

  // A lightweight way to reject new operations when the tablet is shutting down. This is used to
  // prevent race conditions between destructing the RocksDB in-memory instance and read/write
  // operations.
  std::atomic_bool shutdown_requested_{false};

  // Read/write operation pauses produced by StartShutdownStorages, populated by StartShutdown and
  // consumed by CompleteShutdown. They keep operations paused while the RocksDB instances are being
  // torn down, so they must stay alive across the gap between StartShutdown and CompleteShutdown.
  TabletScopedRWOperationPauses shutdown_op_pauses_;

  // This is a special atomic counter per tablet that increases monotonically.
  // It is like timestamp, but doesn't need locks to read or update.
  // This is raft replicated as well. Each replicate message contains the current number.
  // It is guaranteed to keep increasing for committed entries even across tablet server
  // restarts and leader changes.
  std::atomic<int64_t> monotonic_counter_{0};

  // Number of pending operations that block RocksDB shutdown start. We use this to make sure we
  // don't start RocksDB shutdown before all such pending operations are finished. We don't have a
  // strict definition of an "operation" for the purpose of this counter. We simply wait for this
  // counter to go to zero before starting RocksDB shutdown.
  // Note: as of 2021-06-28 applying of Raft operations could not handle errors that happened due to
  // RocksDB shutdown.
  //
  // This is marked mutable because read path member functions (which are const) are using this.
  mutable RWOperationCounter pending_op_counter_blocking_rocksdb_shutdown_start_;

  // Similar to pending_op_counter_blocking_rocksdb_shutdown_start_ but for operations that don't
  // block RocksDB shutdown start, i.e. operations that could handle start of RocksDB shutdown
  // during their execution, for example manual compactions.
  // We wait for this counter to go to zero after starting RocksDB shutdown and before destructing
  // RocksDB in-memory instance.
  mutable RWOperationCounter pending_op_counter_not_blocking_rocksdb_shutdown_start_;

  // Signals long-running operations (e.g. iterators, which poll it via docdb::DocDB) to abort
  // while StartShutdownStorages drains pending operations for truncate, restore or shutdown.
  AbortSource abort_pending_op_source_;

  // Used by Alter/Schema-change ops to pause new write ops from being submitted.
  RWOperationCounter write_ops_being_submitted_counter_;

  std::unique_ptr<TransactionCoordinator> transaction_coordinator_;

  std::unique_ptr<TransactionParticipant> transaction_participant_;

  std::shared_future<client::YBClient*> client_future_;

  // Expected to live while this object is alive.
  TransactionManagerProvider transaction_manager_provider_;

  // Pointer to shared metadata cache owned by TSTabletManager.
  client::YBMetaDataCache* metadata_cache_;

  std::atomic<int64_t> last_committed_write_index_{0};

  // Whether MayModifyIntentsDbFlushedOpId may force-advance the intents DB flushed frontier to the
  // regular DB's.
  //
  // An external (xCluster target) batch is applied as two RocksDB writes: the regular DB first,
  // which fills the intents write batch as a side effect, then the intents DB. A regular DB flush
  // completing in between sees an empty intents memtable, so the force-advance would persist an
  // intents frontier covering an op whose external intents are still only in memory. An ungraceful
  // crash then drops them, tablet bootstrap skips the op, and the replicated rows are silently lost
  // on this replica (GH#32694).
  //
  // NonTransactionalBatchWriter clears this at the end of Apply(), by then the intents write batch
  // has been filled and the data has been written to regular db memtable. Apply() runs inside the
  // regular DB's write thread and a memtable switch needs that same thread, so the clear always
  // happens before any regular DB flush can cover the op.
  //
  // Nothing sets it back for now except restarting tserver. TODO: It may be safe to reset the
  // variable to true right after the intents write -- by then those intents are in the intents
  // memtable, so GetFlushAbility() reports kHasNewData and the force-advance is skipped.
  std::atomic<bool> can_advance_intents_flush_op_id_{true};

  // Highest marked-write (use_raft_index_for_write_id) Raft index this tablet has applied.
  // Monotonic; re-seeded by bootstrap replay. Persisted into the generation record at
  // release as the downgrade fence's flushed-frontier target.
  std::atomic<int64_t> max_marked_write_op_index_{0};

  HybridTimeLeaseProvider ht_lease_provider_;

  Result<HybridTime> DoGetSafeTime(
      RequireLease require_lease, HybridTime min_allowed, CoarseTimePoint deadline) const override;

  // Queries the WAL state of op_id, which starts its fsync if needed.
  // Returns whether data with ops up to op_id may be persisted, i.e. the ops are durable in WAL,
  // or WAL fsync failed.
  // what names that data in the log message for the latter case.
  bool WalAllowsPersist(const OpId& op_id, const char* what);

  Result<bool> RegularDbFlushFilter(const rocksdb::MemTable& memtable);

  struct IntentsDbFlushFilterState;
  Result<bool> IntentsDbFlushFilter(
      const rocksdb::MemTable& memtable, bool write_blocked,
      std::shared_ptr<IntentsDbFlushFilterState> state);

  template <class Ids>
  Status RemoveIntentsImpl(const RemoveIntentsData& data, RemoveReason reason, const Ids& ids);

  // Remove advisory lock intents for the given transaction id.
  Status RemoveAdvisoryLocks(const TransactionId& id,
                             rocksdb::DirectWriteHandler& handler) override;

  // Remove the advisory lock intent with speficied key and intent_types for the given txn id.
  Status RemoveAdvisoryLock(
      const TransactionId& transaction_id, const Slice& key,
      const dockv::IntentTypeSet& intent_types, rocksdb::DirectWriteHandler& handler) override;

  // Tries to find intent .SST files that could be deleted and remove them.
  void DoCleanupIntentFiles();

  // Flushes the regular DB on behalf of IntentsDbFlushFilter, which must not do it itself. Posts
  // the flush on cleanup_intent_files_token_.
  Status RequestRegularDbFlushForIntentsFlush();
  void FlushRegularDbForIntentsFlush();

  void RegularDbFilesChanged();

  HybridTime ApplierSafeTime(HybridTime min_allowed, CoarseTimePoint deadline) override;

  void MinRunningHybridTimeSatisfied() override {
    CleanupIntentFiles();
  }

  template <class F>
  auto GetRegularDbStat(const F& func, const decltype(func())& default_value) const;

  docdb::CompactionHybridTimeConstraints CompactionHybridTimeConstraints(
      const std::vector<rocksdb::FileMetaData*>& inputs);

  Result<rocksdb::Options> CommonRocksDBOptions();
  Status OpenRegularDB(const rocksdb::Options& common_options);
  Status OpenIntentsDB(const rocksdb::Options& common_options);

  docdb::HistoryCutoff AllowedHistoryCutoff();

  client::LocalTabletFilter local_tablet_filter_;

  // This is typically "P <peer_id>", so we can get a log prefix "T <tablet_id> P <peer_id>: ".
  std::string log_prefix_suffix_;

  TabletContext* const tablet_context_;

  IsSysCatalogTablet is_sys_catalog_;
  TransactionsEnabled txns_enabled_;

  // Serial token on TabletInitData::intent_cleanup_pool for intent SST file cleanup and for the
  // regular DB flushes requested by the intents DB flush filter. Null without a transaction
  // participant.
  std::unique_ptr<ThreadPoolToken> cleanup_intent_files_token_;

  // Set while a regular DB flush posted by RequestRegularDbFlushForIntentsFlush has not run yet,
  // so the intents flush filter's retries do not post another.
  std::atomic<bool> regular_db_flush_for_intents_posted_{false};

  std::unique_ptr<TabletSnapshots> snapshots_;

  std::unique_ptr<TabletVectorIndexes> vector_indexes_;

  SnapshotCoordinator* snapshot_coordinator_ = nullptr;

  docdb::YQLRowwiseIteratorIf* cdc_iterator_ = nullptr;

  AutoFlagsManagerBase* auto_flags_manager_ = nullptr;

  mutable std::mutex control_path_mutex_;
  std::unordered_map<std::string, std::shared_ptr<void>> additional_metadata_
    GUARDED_BY(control_path_mutex_);

  std::mutex num_sst_files_changed_listener_mutex_;
  std::function<void()> num_sst_files_changed_listener_
      GUARDED_BY(num_sst_files_changed_listener_mutex_);

  // Created in OpenRegularDB when the SST statistics collector is enabled, and from then on
  // maintained by RegularRocksDbListener. The aggregator locks internally; the mutex here guards
  // only the pointer, which OpenRegularDB replaces on a truncate or a snapshot restore while
  // readers are running.
  mutable std::mutex sst_stats_mutex_;
  std::shared_ptr<docdb::SstStatsAggregator> sst_stats_ GUARDED_BY(sst_stats_mutex_);
  // The docdb_sst_* gauges over sst_stats_. CompleteShutdownStorages resets this before clearing
  // the tablet's current aggregator so the entity cannot expose values from a destroyed DB.
  std::unique_ptr<docdb::SstStatsMetrics> sst_stats_metrics_;

  AllowedHistoryCutoffProvider allowed_history_cutoff_provider_;
  std::shared_ptr<TabletRetentionPolicy> retention_policy_;

  std::mutex full_compaction_token_mutex_;

  // Thread pool token for triggering full compactions for tablets via full compaction manager.
  // Once set, this token is reused, but only when not active (HasActiveFullCompaction()).
  std::unique_ptr<ThreadPoolToken> full_compaction_task_pool_token_
      GUARDED_BY(full_compaction_token_mutex_);

  // Thread pool token for triggering admin full compactions.
  std::unique_ptr<ThreadPoolToken> admin_full_compaction_task_pool_token_
      GUARDED_BY(full_compaction_token_mutex_);

  std::atomic<size_t> num_active_full_compactions_ GUARDED_BY(full_compaction_token_mutex_) = 0;

  // Pointer to shared thread pool in TsTabletManager. Managed by the FullCompactionManager.
  ThreadPool* full_compaction_pool_ = nullptr;

  // Tiered storage: guards tier_migration_status_, written from SetTierMigrationTarget,
  // RunTierMigrationPass and the ScheduleDBPathMove callbacks, read from GetTierInfo.
  mutable std::mutex tier_migration_mutex_;
  TierMigrationStatus tier_migration_status_ GUARDED_BY(tier_migration_mutex_);
  std::shared_ptr<TierMigrationHooks> tier_migration_hooks_;

  // Tiered storage: serializes the target write (SetTierMigrationTargetUnlocked's in-flight check
  // + superblock write + SetOptions, so the persisted target and the regular DB's target_path_id
  // cannot diverge) against a pass claiming the tablet (RunTierMigrationPass's target read through
  // migration_pass_in_flight = true), so a pass always runs toward the current persisted target.
  // Taken before tier_migration_mutex_, never inside it. Deliberately not tier_migration_mutex_:
  // that one is taken by every move callback and by GetTierInfo, and must not be held across a
  // superblock flush or a SetOptions call.
  std::mutex tier_target_mutex_;

  // Pointer to shared admin triggered thread pool in TsTabletManager.
  ThreadPool* admin_triggered_compaction_pool_ = nullptr;

  // Gauge to monitor post-split compactions that have been started.
  scoped_refptr<yb::AtomicGauge<uint64_t>> ts_post_split_compaction_added_;

  // Function to get min schema version for a table needed for xCluster.
  std::function<uint32_t(const TableId&, const ColocationId&)>
      get_min_xcluster_schema_version_ = nullptr;

  // Used to schedule retain_delete_markers validation when colocated indexes are added
  // to an already-open tablet.
  std::function<void(const RaftGroupMetadata&)> schedule_tablet_metadata_validation_;

  simple_spinlock operation_filters_mutex_;

  boost::intrusive::list<OperationFilter> operation_filters_ GUARDED_BY(operation_filters_mutex_);

  std::unique_ptr<OperationFilter> completed_split_operation_filter_
      GUARDED_BY(operation_filters_mutex_);
  std::unique_ptr<log::LogAnchor> completed_split_log_anchor_ GUARDED_BY(operation_filters_mutex_);

  std::unique_ptr<OperationFilter> restoring_operation_filter_ GUARDED_BY(operation_filters_mutex_);

  // Serializes access to setting/revising/releasing CDCSDK retention barriers
  mutable simple_spinlock cdcsdk_retention_barrier_lock_;
  MonoTime cdcsdk_block_barrier_revision_start_time_ = MonoTime::Now();

  std::atomic<MonoDelta> TEST_sleep_before_apply_intents_{MonoDelta::kZero};
  MonoDelta TEST_sleep_before_delete_intents_file_;
  std::atomic<bool> TEST_disable_flush_on_shutdown_{false};

  DISALLOW_COPY_AND_ASSIGN(Tablet);
};

// A helper class to manage read transactions. Grabs and registers a read point with the tablet
// when created, and deregisters the read point when this object is destructed.
// TODO: should reference the tablet as a shared pointer (make sure there are no reference cycles.)
class ScopedReadOperation {
 public:
  ScopedReadOperation() : tablet_(nullptr) {}
  ScopedReadOperation(ScopedReadOperation&& rhs)
      : tablet_(rhs.tablet_), read_time_(rhs.read_time_) {
    rhs.tablet_ = nullptr;
  }

  void operator=(ScopedReadOperation&& rhs);

  static Result<ScopedReadOperation> Create(
      AbstractTablet* tablet,
      RequireLease require_lease,
      ReadHybridTime read_time);

  ScopedReadOperation(const ScopedReadOperation&) = delete;
  void operator=(const ScopedReadOperation&) = delete;

  ~ScopedReadOperation();

  const ReadHybridTime& read_time() const { return read_time_; }

  Status status() const { return status_; }

  void Reset();

 private:
  explicit ScopedReadOperation(
      AbstractTablet* tablet, const ReadHybridTime& read_time);

  AbstractTablet* tablet_;
  ReadHybridTime read_time_;
  Status status_;
};

bool IsSchemaVersionCompatible(
    uint32_t current_version, uint32_t request_version, bool compatible_with_previous_version);

Result<google::protobuf::RepeatedPtrField<tablet::FilePB>> ListFiles(const std::string& dir);

}  // namespace tablet
}  // namespace yb
