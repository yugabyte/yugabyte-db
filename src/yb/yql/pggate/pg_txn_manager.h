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
//

// No include guards here because this file is expected to be included multiple times.

#pragma once

#include <atomic>
#include <mutex>
#include <memory>
#include <optional>
#include <utility>

#include "yb/common/clock.h"
#include "yb/common/pg_types.h"
#include "yb/common/read_hybrid_time.h"
#include "yb/common/transaction.h"

#include "yb/docdb/object_lock_shared_fwd.h"

#include "yb/gutil/ref_counted.h"

#include "yb/tserver/pg_client.fwd.h"
#include "yb/tserver/pg_client.pb.h"
#include "yb/tserver/tserver_fwd.h"

#include "yb/util/enums.h"
#include "yb/util/scope_exit.h"

#include "yb/yql/pggate/pg_client.h"
#include "yb/yql/pggate/pg_callbacks.h"
#include "yb/yql/pggate/pg_gate_fwd.h"
#include "yb/yql/pggate/pg_setup_perform_options_accessor_tag.h"
#include "yb/yql/pggate/util/ybc_guc.h"
#include "yb/yql/pggate/ybc_pg_typedefs.h"

namespace yb::pggate {

// These should match XACT_READ_UNCOMMITED, XACT_READ_COMMITED, XACT_REPEATABLE_READ,
// XACT_SERIALIZABLE from xact.h. Please do not change this enum.
YB_DEFINE_ENUM(PgIsolationLevel,
  ((READ_UNCOMMITED, 0))
  ((READ_COMMITTED, 1))
  ((REPEATABLE_READ, 2))
  ((SERIALIZABLE, 3))
);

YB_DEFINE_ENUM(ReadTimeAction, (ENSURE_IS_SET)(RESET));
YB_STRONGLY_TYPED_BOOL(IsLocalObjectLockOp);
YB_STRONGLY_TYPED_BOOL(NonTransactionalWrites);
YB_STRONGLY_TYPED_BOOL(SkipReadTimeOptions);
YB_STRONGLY_TYPED_BOOL(IsCatalogSnapshot);

struct TxnReadPoint {
  uint64_t txn; // Transaction serial number
  uint64_t read_time_serial_no; // Read time serial number
};

class PgTxnManager : public RefCountedThreadSafe<PgTxnManager> {
 public:
  PgTxnManager(
      PgClient* pg_client, YbcPgCallbacks pg_callbacks, bool backend_should_take_object_locks,
      std::atomic<uint64_t>& next_read_time_serial_no);

  ~PgTxnManager();

  // Abort any active transactions. Must be called before pgapi is destroyed since the abort
  // path calls YBCIsLegacyModeForCatalogOps which dereferences the global pgapi pointer.
  void Shutdown();

  Status BeginTransaction(int64_t start_time, uint64_t origination_time);

  Status CalculateIsolation(
      bool read_only_op, YbcTxnPriorityRequirement txn_priority_requirement,
      IsLocalObjectLockOp is_local_object_lock_op = IsLocalObjectLockOp::kFalse);
  // Used by query layer retries. Both apply the change on the tserver before returning.
  Status RecreateTransaction(SetupPerformOptionsAccessorTag tag);
  Status RestartTransaction(SetupPerformOptionsAccessorTag tag);
  Status ResetTransactionReadPoint(bool is_catalog_snapshot);
  Status EnsureReadPoint();
  Status RestartReadPoint(SetupPerformOptionsAccessorTag tag);
  void ResetRetryReadLimitCaps();
  bool IsReadRestartRetryInProgress() const { return read_restart_retry_in_progress_; }
  // A whole-transaction retry aborts the transaction and starts a new one. These carry the
  // aborted transaction's priority and read-restart limit caps into the new one, which the
  // abort would otherwise reset.
  void StashStateForRetry();
  void ApplyStashedStateForRetry();
  void SetActiveSubTransactionId(SubTransactionId id);
  Status SetDdlStateInPlainTransaction();
  Status CommitPlainTransaction(const std::optional<PgDdlCommitInfo>& ddl_commit_info);
  Status AbortPlainTransaction();
  Status SetPgIsolationLevel(int isolation);
  PgIsolationLevel GetPgIsolationLevel() const;
  void SetReadOnly(bool read_only);
  Status SetEnableTracing(bool tracing);
  void UpdateFollowerReadsConfig(bool enable_follower_reads, int32_t staleness);
  Status SetDeferrable(bool deferrable);
  Status EnterSeparateDdlTxnMode();
  Status ExitSeparateDdlTxnModeWithAbort();
  Status ExitSeparateDdlTxnModeWithCommit(uint32_t db_oid, bool is_silent_altering);
  void DdlEnableForceCatalogModification();
  void SetDdlHasSyscatalogChanges();
  Status SetInTxnBlock(bool in_txn_blk);
  Status SetReadOnlyStmt(bool read_only_stmt);
  void SetTransactionHasWrites();
  Result<bool> TransactionHasNonTransactionalWrites() const;

  bool IsTxnInProgress() const { return txn_in_progress_; }
  IsolationLevel GetIsolationLevel() const { return isolation_level_; }
  bool IsSerializableIsolation() const {
    return isolation_level_ == IsolationLevel::SERIALIZABLE_ISOLATION;
  }
  bool IsDdlMode() const { return ddl_state_.has_value(); }
  bool IsDdlModeWithRegularTransactionBlock() const {
    return ddl_state_.has_value() && ddl_state_->use_regular_transaction_block;
  }
  bool IsDdlModeWithSeparateTransaction() const {
    return ddl_state_.has_value() && !ddl_state_->use_regular_transaction_block;
  }
  std::optional<bool> GetDdlForceCatalogModification() const {
    return ddl_state_ ? std::optional(ddl_state_->force_catalog_modification) : std::nullopt;
  }
  bool ShouldEnableTracing() const { return enable_tracing_; }

  // Users can request the deferrable mode via:
  // (1) DEFERRABLE READ ONLY setting in transaction blocks
  // (2) SET yb_read_after_commit_visibility = 'deferred';
  //
  // The feature doesn't apply for non read-only serializable isolation txns and fast-path
  // transactions because:
  // (1) Serializable isolation txns don't face read restart errors because
  //    they use the latest timestamp for reading.
  // (2) Fast-path txns don't face read restart errors because
  //    they pick a read time after conflict resolution.
  bool ShouldDeferReadPoint() const {
    return (read_only_ && deferrable_) ||
           yb_read_after_commit_visibility == YB_DEFERRED_READ_AFTER_COMMIT_VISIBILITY;
  }

  Status SetupPerformOptions(SetupPerformOptionsAccessorTag tag,
      tserver::PgPerformOptionsPB& options, NonTransactionalWrites ops_has_non_transactional_writes,
      std::optional<ReadTimeAction> read_time_action = {},
      SkipReadTimeOptions skip_read_time_options = SkipReadTimeOptions::kFalse,
      IsCatalogSnapshot is_catalog_snapshot = IsCatalogSnapshot::kFalse);

  double GetTransactionPriority() const;
  YbcTxnPriorityRequirement GetTransactionPriorityType() const;

  void DumpSessionState(YbcPgSessionState* session_data);
  void RestoreSessionState(const YbcPgSessionState& session_data);

  [[nodiscard]] YbcReadPointHandle GetCurrentReadPoint() const;
  [[nodiscard]] YbcReadPointHandle GetMaxReadPoint() const;
  [[nodiscard]] TxnReadPoint GetCurrentReadPointState() const;
  Status RestoreReadPoint(YbcReadPointHandle read_point);
  // Restores the read point to saved_read_point.read_time, but only if the current
  // txn matches saved_read_point.txn. If txn doesn't match, no restore is performed.
  Status RestoreReadPoint(const TxnReadPoint& saved_read_point);
  Result<YbcReadPointHandle> RegisterSnapshotReadTime(uint64_t read_time, bool use_read_time);

  Result<std::string> ExportSnapshot(
      SetupPerformOptionsAccessorTag tag, const YbcPgTxnSnapshot& snapshot,
      std::optional<YbcReadPointHandle> explicit_read_time);
  Result<YbcPgTxnSnapshot> ImportSnapshot(
      SetupPerformOptionsAccessorTag tag, std::string_view snapshot_id);
  [[nodiscard]] bool has_exported_snapshots() const { return has_exported_snapshots_; }
  void ClearExportedTxnSnapshots();
  Status RollbackToSubTransaction(SetupPerformOptionsAccessorTag tag, SubTransactionId id);
  [[nodiscard]] bool TryAcquireObjectLock(
      const YbcObjectLockId& lock_id, docdb::ObjectLockFastpathLockType lock_type);

  Status AcquireObjectLock(
      SetupPerformOptionsAccessorTag tag, const YbcObjectLockId& lock_id, YbcObjectLockMode mode,
      bool is_session_lock, std::optional<PgTablespaceOid> tablespace_oid);
  struct DdlState {
    bool has_docdb_schema_changes = false;
    bool force_catalog_modification = false;
    bool use_regular_transaction_block = false;

    std::string ToString() const {
      return YB_STRUCT_TO_STRING(
          has_docdb_schema_changes, force_catalog_modification, use_regular_transaction_block);
    }
  };

  YbcTxnPriorityRequirement GetTxnPriorityRequirement(RowMarkType row_mark_type) const;

  auto TemporaryDisableReadTimeHistoryCutoff() {
    const auto original_value = is_read_time_history_cutoff_disabled_;
    is_read_time_history_cutoff_disabled_ = true;
    return ScopeExit(
        [this, original_value] { is_read_time_history_cutoff_disabled_ = original_value; });
  }

  bool UsingObjectLocksGloballyForCurrentTxn() const;
  bool UsingObjectLocksLocally() const;

  void SetClampUncertaintyWindow(bool clamp) { clamp_uncertainty_window_ = clamp; }

  void SetConnectedDatabaseOid(PgOid oid) { connected_database_oid_ = oid; }
  PgOid connected_database_oid() const { return connected_database_oid_; }

  // HybridTime value of origination_time_; 0, meaning unstamped, when there is none.
  uint64_t GetOriginationHt() const {
    return origination_time_ ? HybridTime::FromMicros(origination_time_).ToUint64() : 0;
  }

 private:
  class SerialNo {
   public:
    explicit SerialNo(std::atomic<uint64_t>& next_read_time_serial_no);
    void Set(uint64_t txn_serial_no, uint64_t read_time_serial_no);
    void IncTxn(bool preserve_read_time_history, YbcReadPointHandle catalog_read_time_serial_no);
    void IncReadTime();
    void IncMaxReadTime();
    Status RestoreReadTime(uint64_t read_time_serial_no);
    [[nodiscard]] uint64_t txn() const { return txn_; }
    [[nodiscard]] uint64_t read_time() const { return read_time_; }
    [[nodiscard]] uint64_t min_read_time() const { return min_read_time_; }
    [[nodiscard]] uint64_t max_read_time() const { return max_read_time_; }
    std::string ToString() const {
      return YB_CLASS_TO_STRING(txn, read_time, min_read_time, max_read_time);
    }

   private:
    uint64_t NextReadTimeSerialNo();

    std::atomic<uint64_t>& next_read_time_serial_no_;
    uint64_t txn_;
    uint64_t read_time_;
    // Txn may have multiple valid read time values (i.e. multiple read times inside
    // same transaction). The [min_read_time_, max_read_time_] segment describes the set of
    // valid values for read_time_ for current txn_. The RestoreReadTime method checks that
    // read_time_serial_no has a valid value in context of current txn_.
    uint64_t min_read_time_;
    uint64_t max_read_time_;
  };

  YB_STRONGLY_TYPED_BOOL(NeedsHigherPriorityTxn);
  YB_STRONGLY_TYPED_BOOL(SavePriority);

  void ResetTxnAndSession();

  // Whether the lock is known to be held by the current transaction in a live subtransaction.
  [[nodiscard]] bool IsObjectLockHeld(
      const YbcObjectLockId& lock_id, docdb::ObjectLockFastpathLockType lock_type);
  void RecordObjectLockHeld(
      const YbcObjectLockId& lock_id, docdb::ObjectLockFastpathLockType lock_type);
  void ClearHeldObjectLocks();
  void StartNewSession();
  using RetryRequestPB = tserver::PgRestartTransactionForRetryRequestPB;
  Result<tserver::PgRestartTransactionForRetryResponsePB> RestartTransactionForRetry(
      SetupPerformOptionsAccessorTag tag, RetryRequestPB::Kind kind);
  void CapRetryReadLimits(const tserver::PgRestartTransactionForRetryResponsePB& resp);
  Status RecreateTransaction(SavePriority save_priority);
  Status SetupReadTimeOptions(
      tserver::PgPerformOptionsPB::ReadTimeOptionsPB& read_time_options,
      std::optional<ReadTimeAction> read_time_action,
      NonTransactionalWrites ops_has_non_transactional_writes,
      SkipReadTimeOptions skip_read_time_options,
      IsCatalogSnapshot is_catalog_snapshot);
  bool ShouldResetReadTime(std::optional<ReadTimeAction> read_time_action) const;
  bool ShouldClamp() const;
  void ClampCatalogReadTime(
      tserver::PgPerformOptionsPB::ReadTimeOptionsPB& read_time_options) const;
  Status CheckConflictsAcrossReadTimeOptions(
      const tserver::PgPerformOptionsPB::ReadTimeOptionsPB& read_time_options,
      std::optional<ReadTimeAction> read_time_action,
      tserver::ReadTimeManipulation manipulation,
      NonTransactionalWrites ops_has_non_transactional_writes) const;

  bool UsesFollowerReads() const;

  static uint64_t NewPriority(YbcTxnPriorityRequirement txn_priority_requirement);

  std::string TxnStateDebugStr() const;

  DdlMode GetDdlModeFromDdlState(
    const std::optional<DdlState> ddl_state, const std::optional<PgDdlCommitInfo>& ddl_commit_info);

  Status FinishPlainTransaction(
      Commit commit, const std::optional<PgDdlCommitInfo>& ddl_commit_info);

  void IncTxnSerialNo();

  Status ExitSeparateDdlTxnMode(const std::optional<PgDdlCommitInfo>& commit_info);

  Status CheckConflictWithCrossTxnSnapshotTime(
      std::optional<ReadTimeAction> read_time_action = {},
      NonTransactionalWrites ops_has_non_transactional_writes = NonTransactionalWrites::kFalse,
      bool has_read_time = false) const;

  // ----------------------------------------------------------------------------------------------

  PgClient* client_;

  bool txn_in_progress_ = false;
  IsolationLevel isolation_level_ = IsolationLevel::NON_TRANSACTIONAL;
  SerialNo serial_no_;
  SubTransactionId active_sub_transaction_id_ = kMinSubTransactionId;
  // Each read restart of the statement being retried reports the global and per-tablet local limits
  // of the read point that faced it; these keep the lowest of each across those restarts, and read
  // points picked for the retry are capped at them.
  HybridTime retry_global_limit_cap_;
  google::protobuf::Map<std::string, uint64_t> retry_local_limit_caps_;
  bool read_restart_retry_in_progress_ = false;
  struct RetryCarryOver {
    std::optional<uint64_t> priority;
    HybridTime global_limit_cap;
    google::protobuf::Map<std::string, uint64_t> local_limit_caps;
    bool read_restart_retry_in_progress = false;
    // The deadlock detector aborts the youngest transaction by start time, and the wait queue
    // orders waiters by it, so the new transaction keeps the aborted one's.
    int64_t pg_txn_start_us = 0;
    uint64_t origination_time = 0;
  };
  std::optional<RetryCarryOver> retry_carry_over_;
  tserver::ReadTimeManipulation read_time_manipulation_ = tserver::ReadTimeManipulation::NONE;
  bool in_txn_blk_ = false;
  bool read_only_stmt_ = false;

  // Postgres transaction characteristics.
  PgIsolationLevel pg_isolation_level_ = PgIsolationLevel::REPEATABLE_READ;
  bool read_only_ = false;
  bool enable_tracing_ = false;
  std::optional<uint64_t> follower_read_staleness_ms_;
  bool deferrable_ = false;

  // DDL state is set either when entering a separate DDL transaction or when executing a DDL
  // statement within a regular transaction block with transactional DDL enabled i.e.,
  // ysql_yb_ddl_transaction_block_enabled=true. When executing as part of a regular transaction, it
  // stays set until the lifetime of the transaction.
  std::optional<DdlState> ddl_state_;

  // On a transaction conflict error we want to recreate the transaction with the same priority as
  // the last transaction. This avoids the case where the current transaction gets a higher priority
  // and cancels the other transaction.
  std::optional<uint64_t> priority_;
  SavePriority use_saved_priority_ = SavePriority::kFalse;
  int64_t pg_txn_start_us_ = 0;
  PgOid connected_database_oid_ = kPgInvalidOid;
  // Unix microseconds; see yb_origination_time in pg_yb_utils.c.
  uint64_t origination_time_ = 0;
  bool crosstxn_snapshot_read_time_is_used_ = false;
  bool has_exported_snapshots_ = false;

  YbcPgCallbacks pg_callbacks_;
  // The transaction manager tracks the following semantics:
  // 1. read_only_: Is the current transaction marked as read-only? A read-only transaction is one
  //                that does not write to non temporary tables. This is a postgres construct that
  //                is determined by the GUCs "default_transaction_read_only" and
  //                "transaction_read_only". Note that a transaction can be marked as read-only
  //                after it has already performed some writes.
  // 2. read_only_stmt_: Does the current statement write to non temporary tables? Relevant in the
  //                     context of read-only transactions, where all statements must be read-only.
  // 3. has_writes_: Has the current transaction performed any writes to non temporary tables?
  //                 This is used to track whether the transaction writes use the "fast path".
  //                 Note that a transaction can be marked as non-read-only and not have any writes.
  //                 The reverse is also true: a transaction can be marked as read-only and still
  //                 have writes (before it was marked as read-only). So, no conclusion can be drawn
  //                 about the transaction's read-only status based on the has_writes_ flag.
  //                 This flag does not include writes made for object locking.
  bool has_writes_ = false;

  const bool backend_should_take_object_locks_;

  std::unordered_map<YbcReadPointHandle, uint64_t> crosstxn_explicit_snapshot_read_time_;

  // Object locks known to be held by the current transaction, see HeldObjectLocks in the .cc file.
  class HeldObjectLocks;
  const std::unique_ptr<HeldObjectLocks> held_object_locks_;
  bool is_read_time_history_cutoff_disabled_{false};
  bool clamp_uncertainty_window_{false};

#ifndef NDEBUG
 public:
  void DEBUG_CheckOptionsForPerform(const tserver::PgPerformOptionsPB& options) const;
 private:
  void DEBUG_UpdateLastObjectLockingInfo();
  uint64_t debug_last_object_locking_txn_serial_ = 0;
#endif

  DISALLOW_COPY_AND_ASSIGN(PgTxnManager);
};

}  // namespace yb::pggate
