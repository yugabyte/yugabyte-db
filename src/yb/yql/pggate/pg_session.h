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

#pragma once

#include <functional>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "yb/client/client_fwd.h"
#include "yb/client/tablet_server.h"

#include "yb/common/pg_types.h"
#include "yb/common/transaction.h"

#include "yb/gutil/ref_counted.h"

#include "yb/util/debug-util.h"
#include "yb/util/result.h"

#include "yb/yql/pggate/insert_on_conflict_buffer.h"
#include "yb/yql/pggate/pg_client.h"
#include "yb/yql/pggate/pg_doc_metrics.h"
#include "yb/yql/pggate/pg_explicit_row_lock_buffer.h"
#include "yb/yql/pggate/pg_flush_future.h"
#include "yb/yql/pggate/pg_gate_fwd.h"
#include "yb/yql/pggate/pg_operation_buffer.h"
#include "yb/yql/pggate/pg_perform_future.h"
#include "yb/yql/pggate/pg_session_fwd.h"
#include "yb/yql/pggate/pg_setup_perform_options_accessor_tag.h"
#include "yb/yql/pggate/pg_tabledesc.h"
#include "yb/yql/pggate/pg_tools.h"
#include "yb/yql/pggate/pg_txn_manager.h"

namespace yb::pggate {

class PgFlushDebugContext;

// What a request says about the connection start it belongs to. Carried outside CacheOptions
// because a connection start reading without the cache sets it too. See PgPerformOptionsPB.
struct PgConnectionPrefetchOptions {
  bool part_of_connection_prefetch = false;
  bool completes_connection_prefetch = false;
};

struct PgSessionRunOptions {
  HybridTime in_txn_limit{};
  ForceNonBufferable force_non_bufferable{ForceNonBufferable::kFalse};
  std::optional<PgSessionRunOperationMarker> marker{};

  friend bool operator==(const PgSessionRunOptions&, const PgSessionRunOptions&) = default;

  std::string ToString() const {
      return YB_STRUCT_TO_STRING(in_txn_limit, force_non_bufferable, marker);
  }
};

// A write that keeps bound rows in pggate, before they go to the operation buffer.
class PgPendingRowsWrite {
 public:
  virtual Status SendPendingRows() = 0;

 protected:
  ~PgPendingRowsWrite() = default;
};

// This class is not thread-safe as it is mostly used by a single-threaded PostgreSQL backend
// process.
class PgSession final : public std::enable_shared_from_this<PgSession> {
  class PrivateTag {};
 public:
  using TableCache = std::unordered_map<PgObjectId, PgTableDescPtr, PgObjectIdHash>;
  PgSession(
      PrivateTag,
      PgClient& pg_client,
      scoped_refptr<PgTxnManager> pg_txn_manager,
      const YbcPgCallbacks& pg_callbacks,
      YbcPgExecStatsState& stats_state,
      bool is_pg_binary_upgrade,
      std::reference_wrapper<const WaitEventWatcher> wait_event_watcher,
      BufferingSettings& buffering_settings);
  ~PgSession();

  // Resets the read point for catalog tables.
  // Next catalog read operation will read the very latest catalog's state.
  void ResetCatalogReadPoint();
  [[nodiscard]] const ReadHybridTime& catalog_read_time() const { return catalog_read_time_; }

  void SetHistoricalReadContext(
      const ReadHybridTime& read_time, std::string transaction_id,
      std::vector<uint32_t> aborted_subtxn_set);
  void ResetHistoricalReadContext();

  //------------------------------------------------------------------------------------------------
  // Operations on Session.
  //------------------------------------------------------------------------------------------------

  Status IsDatabaseColocated(const PgOid database_oid, bool *colocated,
                             bool *legacy_colocated_database);

  //------------------------------------------------------------------------------------------------
  // Operations on Tablegroup.
  //------------------------------------------------------------------------------------------------

  // API for schema operations.
  // TODO(neil) Schema should be a sub-database that have some specialized property.
  Status CreateSchema(const std::string& schema_name, bool if_not_exist);
  Status DropSchema(const std::string& schema_name, bool if_exist);

  // API for table operations.
  Status DropTable(
      const PgObjectId& table_id, bool use_regular_transaction_block, CoarseTimePoint deadline);
  Status DropIndex(
      const PgObjectId& index_id, bool use_regular_transaction_block,
      client::YBTableName* indexed_table_name, CoarseTimePoint deadline);
  Result<PgTableDescPtr> LoadTable(const PgObjectId& table_id);
  void InvalidateTableCache(
      const PgObjectId& table_id, InvalidateOnPgClient invalidate_on_pg_client);

  // Start operation buffering. Buffering must not be in progress.
  Status StartOperationsBuffering();
  // Flush all pending buffered operation and stop further buffering.
  // Buffering must be in progress.
  Status StopOperationsBuffering();
  // Drop all pending buffered operations and stop further buffering. Buffering may be in any state.
  void ResetOperationsBuffering();
  // Adjust buffer batch size.
  Status AdjustOperationsBuffering(int multiple = 1);

  Result<SetupPerformOptionsAccessorTag> FlushBufferedEntities(const PgFlushDebugContext& dbg_ctx);
  SetupPerformOptionsAccessorTag ClearState();

  PgIsolationLevel GetIsolationLevel();

  bool IsHashBatchingEnabled();

  // Run (apply + flush) list of given operations to read and write database content.
  template<class OpPtr>
  struct TableOperation {
    const OpPtr* operation = nullptr;
    const PgTableDesc* table = nullptr;

    bool IsEmpty() const {
      return *this == TableOperation();
    }

    friend bool operator==(const TableOperation&, const TableOperation&) = default;
  };

  using OperationGenerator = LWFunction<TableOperation<PgsqlOpPtr>()>;
  using ReadOperationGenerator = LWFunction<TableOperation<PgsqlReadOpPtr>()>;
  using RunOptions = PgSessionRunOptions;

  struct CacheOptions {
    uint32_t key_group;
    std::string key_value;
    std::optional<uint32_t> lifetime_threshold_ms;
    // Catalog version the response is cached at, for the tserver to record. Already inside
    // key_value, but only as bytes it cannot interpret.
    uint64_t catalog_version;
    // Do not fill on a miss; see CachingInfoPB.lookup_only.
    bool lookup_only;
    // Return rather than wait behind a fill already under way; see
    // CachingInfoPB.send_away_if_fill_in_flight.
    bool send_away_if_fill_in_flight;
  };

  Result<PerformFuture> RunAsync(
      std::span<const PgsqlOpPtr> ops, const PgTableDesc& table, const RunOptions& options = {});

  Result<PerformFuture> RunAsync(
      const OperationGenerator& generator, const RunOptions& options = {});

  Result<PerformFuture> RunAsync(
      const ReadOperationGenerator& generator, std::optional<CacheOptions>&& cache_options,
      PgConnectionPrefetchOptions connection_prefetch);

  std::string GenerateNewYbrowid();

  void InvalidateAllTablesCache(uint64_t min_ysql_catalog_version);
  void UpdateTableCacheMinVersion(uint64_t min_ysql_catalog_version);

  InsertOnConflictBuffer& GetInsertOnConflictBuffer(void* plan);
  InsertOnConflictBuffer& GetInsertOnConflictBuffer();
  void ClearAllInsertOnConflictBuffers();
  void ClearInsertOnConflictBuffer(void* plan);
  bool IsInsertOnConflictBufferEmpty() const;

  // Sets the specified timeout in the rpc service.
  void SetTimeout(int timeout_ms);

  void SetLockTimeout(int lock_timeout_ms);

  Status ValidatePlacements(
      const std::string& live_placement_info,
      const std::string& read_replica_placement_info,
      bool check_satisfiable);

  void TrySetCatalogReadPoint(const ReadHybridTime& read_ht);

  PgClient& pg_client() const { return pg_client_; }

  Status SetupPerformOptionsForDdl(tserver::PgPerformOptionsPB* options);

  void SetupPerformOptionsForSeparateDdlTxn(tserver::PgPerformOptionsPB* options) const;

  void SetTransactionHasWrites();
  Result<bool> CurrentTransactionUsesFastPath() const;

  void ResetHasCatalogWriteOperationsInDdlMode();
  bool HasCatalogWriteOperationsInDdlMode() const;

  void SetDdlHasSyscatalogChanges();

  PgDocMetrics& metrics() { return metrics_; }

  [[nodiscard]] const BufferingSettings& buffering_settings() const { return buffering_settings_; }

  // A read or write of the table sends the pending rows of the write first, so the read sees them
  // and the write keeps its order after them.
  void RegisterPendingRowsWrite(const PgObjectId& relfilenode_id, PgPendingRowsWrite* write);
  void UnregisterPendingRowsWrite(PgPendingRowsWrite* write);
  // Sends the pending rows of the writes to the table, before accessing it.
  Status SendPendingRows(const PgTableDesc& table);
  // Sends the pending rows of all writes.
  Status SendAllPendingRows();

  [[nodiscard]] PgWaitEventWatcher StartWaitEvent(ash::WaitStateCode wait_event, uint32_t aux);

  Status AcquireAdvisoryLock(
      const YbcAdvisoryLockId& lock_id, YbcAdvisoryLockMode mode, bool wait, bool session);
  Status ReleaseAdvisoryLock(const YbcAdvisoryLockId& lock_id, YbcAdvisoryLockMode mode);
  Status ReleaseAllAdvisoryLocks(uint32_t db_oid);

  Status AcquireObjectLock(
      const YbcObjectLockId& lock_id, YbcObjectLockMode mode, bool is_session_lock);
  Status ReleaseSessionObjectLock(const YbcObjectLockId& lock_id, bool release_all);
  Status WaitForLockersMultiple(
      const YbcObjectLockId* lock_ids, YbcObjectLockMode lock_mode, int num_locks);

  template<class... Args>
  [[nodiscard]] static PgSessionPtr Make(Args&&... args) {
    return std::make_shared<PgSession>(PrivateTag{}, std::forward<Args>(args)...);
  }

  [[nodiscard]] ExplicitRowLockBuffer& explicit_row_lock_buffer() {
    return explicit_row_lock_buffer_;
  }

  // Id of the innermost subtransaction a rollback can still target, not counting the internal
  // ones READ COMMITTED creates per statement.
  [[nodiscard]] SubTransactionId InnermostSavepointSubTransactionId() const {
    return pg_callbacks_.GetInnermostSavepointSubTransactionId();
  }

 private:
  Result<PgTableDescPtr> DoLoadTable(
      const PgObjectId& table_id, bool fail_on_cache_hit,
      master::IncludeHidden include_hidden = master::IncludeHidden::kFalse);
  Result<FlushFuture> FlushOperations(
      BufferableOperations&& ops, bool transactional, const PgFlushDebugContext& debug_context);
  std::string FlushReasonToString(const PgFlushDebugContext& debug_context) const;

  std::string LogPrefix() const;
  Result<TxnReadPoint> UpdateReadPointForCatalogOps(PgOid catalog_table_oid);

  class RunHelper;

  struct PerformOptions {
    UseLegacyCatalogSession use_legacy_catalog_session = UseLegacyCatalogSession::kFalse;
    bool has_catalog_ops = false;
    std::optional<ReadTimeAction> read_time_action = {};
    std::optional<CacheOptions> cache_options = std::nullopt;
    PgConnectionPrefetchOptions connection_prefetch = {};
    HybridTime in_txn_limit = {};
  };

  Result<PerformFuture> Perform(BufferableOperations&& ops, PerformOptions&& options);

  NonTransactionalWrites OpsHaveNonTransactionalWrites(const PgsqlOps& operations) const;

  Status SetReadTimeIfPresent(
      const PgsqlOps& operations, bool has_catalog_ops, tserver::PgPerformOptionsPB& options);
  Status CheckConflictWithYbReadTime(const PgsqlOps& operations);

  template<class Generator>
  Result<PerformFuture> DoRunAsync(
      const Generator& generator, const RunOptions& options,
      std::optional<CacheOptions>&& cache_options, PgConnectionPrefetchOptions connection_prefetch);

  template <class... Args>
  auto SetupPerformOptions(Args&&... args) {
    RSTATUS_DCHECK(buffer_.IsEmpty(), IllegalState, "No buffered operations are expected");
    return SetupPerformOptions(SetupPerformOptionsAccessorTag{}, std::forward<Args>(args)...);
  }

  template <class... Args>
  auto SetupPerformOptions(SetupPerformOptionsAccessorTag tag, Args&&... args) {
    return pg_txn_manager_->SetupPerformOptions(tag, std::forward<Args>(args)...);
  }

  struct TxnSerialNoPerformInfo {
    TxnSerialNoPerformInfo() : TxnSerialNoPerformInfo(0, ReadHybridTime()) {}

    TxnSerialNoPerformInfo(uint64_t txn_serial_no_, const ReadHybridTime& read_time_)
        : txn_serial_no(txn_serial_no_), read_time(read_time_) {
    }

    const uint64_t txn_serial_no;
    const ReadHybridTime read_time;
  };

  PgClient& pg_client_;

  // A transaction manager allowing to begin/abort/commit transactions.
  scoped_refptr<PgTxnManager> pg_txn_manager_;

  ReadHybridTime catalog_read_time_;

  struct HistoricalReadContext {
    ReadHybridTime read_time;
    std::string transaction_id;
    std::vector<uint32_t> aborted_subtxn_set;
  };
  std::optional<HistoricalReadContext> historical_read_context_;

  // Execution status.
  Status status_;
  std::string errmsg_;

  uint64_t table_cache_min_ysql_catalog_version_ = 0;
  TableCache table_cache_;

  using InsertOnConflictPlanBuffer = std::pair<void *, InsertOnConflictBuffer>;
  std::vector<InsertOnConflictPlanBuffer> insert_on_conflict_buffers_;

  PgDocMetrics metrics_;

  const YbcPgCallbacks& pg_callbacks_;

  // Should write operations be buffered?
  bool buffering_enabled_ = false;
  BufferingSettings& buffering_settings_;
  PgOperationBuffer buffer_;
  std::vector<std::pair<PgObjectId, PgPendingRowsWrite*>> pending_rows_writes_;

  bool has_catalog_write_ops_in_ddl_mode_ = false;

  // This session is upgrading to PG15.
  const bool is_major_pg_version_upgrade_;

  const WaitEventWatcher& wait_event_watcher_;
  TablespaceCache tablespace_cache_;
  ExplicitRowLockBuffer explicit_row_lock_buffer_;
};

template<class PB>
Status SetupPerformOptionsForDdlIfNeeded(PgSession& session, PB& req) {
  if (req.use_regular_transaction_block()) {
    return session.SetupPerformOptionsForDdl(req.mutable_options());
  }
  session.SetupPerformOptionsForSeparateDdlTxn(req.mutable_options());
  return Status::OK();
}

}  // namespace yb::pggate
