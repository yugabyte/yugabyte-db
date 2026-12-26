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

#include <functional>
#include <list>
#include <map>
#include <set>
#include <string>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <boost/functional/hash.hpp>
#include <gtest/internal/gtest-internal.h>

#include "yb/cdc/cdc_service.fwd.h"

#include "yb/client/client_fwd.h"

#include "yb/common/ql_protocol.fwd.h"

#include "yb/master/catalog_manager_if.h"
#include "yb/master/master_admin.fwd.h"
#include "yb/master/master_dcl.fwd.h"
#include "yb/master/master_ddl.fwd.h"
#include "yb/master/master_encryption.fwd.h"
#include "yb/master/master_fwd.h"
#include "yb/master/master_heartbeat.fwd.h"
#include "yb/master/pg_catalog_versions_cache.h"
#include "yb/master/snapshot_coordinator_context.h"

#include "yb/master/table_index.h"
#include "yb/rocksdb/rocksdb_fwd.h"

#include "yb/util/absl_mutex.h"
#include "yb/util/async_task_util.h"
#include "yb/util/debug/lock_debug.h"
#include "yb/util/flags/flags_callback.h"
#include "yb/util/locks.h"
#include "yb/util/monotime.h"
#include "yb/util/rw_mutex.h"
#include "yb/util/status_fwd.h"
#include "yb/util/unique_lock.h"
#include "yb/util/version_tracker.h"

namespace yb {

class AddTransactionStatusTabletRequestPB;
class AddTransactionStatusTabletResponsePB;
class AsyncTaskThrottlerBase;
class Counter;
class DynamicAsyncTaskThrottler;
class IsOperationDoneResult;
struct ReadHybridTime;
class Schema;
class ScopedRWOperation;
class ThreadPool;
class UniverseKeyRegistryPB;

template<class T>
class AtomicGauge;

#define CALL_GTEST_TEST_CLASS_NAME_(...) GTEST_TEST_CLASS_NAME_(__VA_ARGS__)

#define VERIFY_NAMESPACE_FOUND(expr, resp) \
  RESULT_CHECKER_HELPER( \
      expr, \
      if (!__result.ok()) { return SetupError((resp)->mutable_error(), __result.status()); });

namespace pgwrapper {
class CALL_GTEST_TEST_CLASS_NAME_(PgMiniTest, DropDBMarkDeleted);
class CALL_GTEST_TEST_CLASS_NAME_(PgMiniTest, DropDBUpdateSysTablet);
class CALL_GTEST_TEST_CLASS_NAME_(PgMiniTest, DropDBWithTables);
}

class CALL_GTEST_TEST_CLASS_NAME_(MasterPartitionedTest, VerifyOldLeaderStepsDown);
#undef CALL_GTEST_TEST_CLASS_NAME_

namespace rpc {
class ScheduledTaskTracker;
}  // namespace rpc

namespace docdb {

struct HistoryCutoff;

}  // namespace docdb

namespace tablet {

struct TableInfo;
enum RaftGroupStatePB : int;

}  // namespace tablet

namespace cdc {
class CDCServiceProxy;
class CDCStateTable;
struct CDCStateTableEntry;
struct CDCStateTableKey;
}  // namespace cdc

YB_STRONGLY_TYPED_UUID_DECL(UniverseUuid);

namespace master {

struct CDCStateRowWriteOptions;
class CMGlobalLoadState;
class CMPerTableLoadState;
struct DeferredAssignmentActions;
class ImportSnapshotAddTableToTabletWaiter;
class InitialSysCatalogSnapshotWriter;
struct KeyRange;
struct PgTypeInfo;
class ScopedLeaderSharedLock;
struct SysCatalogLoadingState;

// The txn of a table's pending DDL cleanup.
Result<TransactionId> PendingDdlCleanupTxn(
    const SysTablesEntryPB::YsqlDdlTxnPendingCleanupPB& cleanup);
// Whether pb has a pending DDL cleanup of txn. An entry with a bad txn id is ignored, so that it
// cannot hold any txn's verification entry and object locks.
bool HasPendingDdlCleanup(const SysTablesEntryPB& pb, const TransactionId& txn);
struct TabletDeleteRetainerInfo;
class AlterTableBatchTracker;
class RestoreSysCatalogState;
class YsqlInitDBAndMajorUpgradeHandler;
class OnlineSchemaChangeController;
class YsqlManager;
class YsqlManagerIf;

using PlacementId = std::string;

using TabletToTabletServerMap = std::unordered_map<TabletId, TabletServerId>;

using TableToTabletInfos = std::unordered_map<TableId, std::vector<TabletInfoPtr>>;

YB_DEFINE_ENUM(CDCSDKStreamCreationState,
    // Stream has been initialized but no in-memory data structures or sys-catalog have been
    // modified.
    (kInitialized)
    // Stream has been added to the in-memory maps.
    (kAddedToMaps)
    // Stream has been added to the in-memory maps and sys-catalog. Also an in-memory mutation has
    // been created but not yet committed.
    (kPreCommitMutation)
    // Stream has been added to the in-memory maps and sys-catalog. The in-memory mutation has
    // been committed.
    (kPostCommitMutation)
    // Stream has been created successfully and is ready to be streamed.
    (kReady)
);

const std::string& GetIndexedTableId(const SysTablesEntryPB& pb);

YB_DEFINE_ENUM(YsqlDdlVerificationState,
    (kDdlInProgress)
    (kDdlPostProcessing)
    (kDdlPostProcessingFailed));

// kNoChange is used when a PG DDL statement only increments the table's schema version
// without any real DocDB table schema change (e.g., alter table t alter column c set not null).
// In this case we cannot decide whether the PG DDL txn has committed or aborted by doing
// schema comparison of DocDB current schema or previous schema against the PG catalog schema.
// That's fine because whether the PG DDL txn has committed or aborted makes no difference for
// this table's DocDB schema.
YB_DEFINE_ENUM(TxnState, (kUnknown)(kCommitted)(kAborted)(kNoChange));

YB_DEFINE_ENUM(YsqlDdlSubTransactionRollbackState,
    (kDdlSubTxnRollbackInProgress)
    (kDdlSubTxnRollbackPostProcessingFailed));

YB_DEFINE_ENUM(DeleteYsqlDBTablesType,
    (kNormal)                // Reglar DB drop. Can we used during both normal operations and major
                             // upgrade.
    (kMajorUpgradeRollback)  // Delete all rows and tables of the current catalog in order to
                             // rollback a ysql major upgrade. This can only be used during a ysql
                             // major version upgrade.
    (kMajorUpgradeCleanup)   // Delete the previous version of the catalog tables after the major
                             // ysql upgrade has been finalized.
);

YB_DEFINE_ENUM(CDCStreamType, (kNone)(kLogicalReplication)(kgRPC));

YB_DEFINE_ENUM(PrepareSlotForTxnDdlResult,
               (kPrepared)(kNotReadyForConversion)(kNotLogicalReplication)(kNotificationSlot)
               (kDeleting)(kAlreadyUnusable));

struct YsqlTableDdlTxnState;
using google::protobuf::RepeatedPtrField;
using TabletIdWithEntry = std::pair<TabletId, SysTabletsEntryPB>;
using SysTabletsEntriesWithIds = std::vector<TabletIdWithEntry>;
struct TableWithTabletsEntries {
  TableWithTabletsEntries(
      const SysTablesEntryPB& table_entry, const SysTabletsEntriesWithIds& tablets_entries) {
    this->table_entry = table_entry;
    this->tablets_entries = tablets_entries;
  }
  TableWithTabletsEntries() {}

  // Construct a TableDescription out of this entry using the provided factory for TableInfo.
  // - table_id: id of the table corresponding to this entry (key in the map)
  // - namespace_info: namespace to attach to the TableDescription
  Result<TableDescription> DescribeTable(
      const TableId& table_id, const NamespaceInfoPtr& namespace_info) const;

  // Add the table with table_id and its tablets entries to a list of backup entries.
  void AddToBackupEntries(
      const TableId& table_id, RepeatedPtrField<BackupRowEntryPB>& backup_entries) const;

  void OrderTabletsByPartitions();

  static SysRowEntry ToSysRowEntry(
      const std::string& id, SysRowEntryType type, const std::string& data) {
    SysRowEntry entry;
    entry.set_id(id);
    entry.set_type(type);
    entry.set_data(data);
    return entry;
  }

  SysTablesEntryPB table_entry;
  SysTabletsEntriesWithIds tablets_entries;
};

// What the master keeps of a split parent once its TabletInfo is dropped.
struct DeletedSplitParent {
  // The table it belonged to, so its entry can be found by table and dropped with it.
  TableId table_id;
  // The tablets that replaced it. A vector because a split can produce more than two tablets.
  std::vector<TabletId> child_ids;
  // Its state message when it was deleted, which records when; shown in the master UI.
  std::string state_msg;
};

// The component of the master which tracks the state and location
// of tables/tablets in the cluster.
//
// This is the master-side counterpart of TSTabletManager, which tracks
// the state of each tablet on a given tablet-server.
//
// Thread-safe.
class CatalogManager : public CatalogManagerIf, public SnapshotCoordinatorContext {
  using NamespaceInfoMap = std::unordered_map<NamespaceName, scoped_refptr<NamespaceInfo>>;

  class NamespaceNameMapper {
   public:
    NamespaceInfoMap& operator[](YQLDatabase db_type);
    const NamespaceInfoMap& operator[](YQLDatabase db_type) const;
    void clear();
    std::vector<scoped_refptr<NamespaceInfo>> GetAll() const;

   private:
    std::array<NamespaceInfoMap, 4> typed_maps_;
  };

 public:
  explicit CatalogManager(Master *master, SysCatalogTable* sys_catalog);
  ~CatalogManager() override;

  Status Init();

  bool StartShutdown();
  void CompleteShutdown();

  struct CreateYsqlSysTableData;

  // Create Postgres sys catalog table.
  // If a non-null value of change_meta_req is passed then it does not
  // add the ysql sys table into the raft metadata but adds it in the request
  // pb. The caller is then responsible for performing the ChangeMetadataOperation.
  Status CreateYsqlSysTable(
      const NamespaceInfo& ns, CreateYsqlSysTableData& data, const LeaderEpoch& epoch,
      tablet::ChangeMetadataRequestPB* change_meta_req = nullptr,
      SysCatalogWriter* writer = nullptr);

  Status CreateYsqlSysTableInMemory(const NamespaceInfo& ns, CreateYsqlSysTableData& data)
      REQUIRES(mutex_);

  Status CompleteCreateYsqlSysTable(
      CreateYsqlSysTableData& data, const LeaderEpoch& epoch,
      tablet::ChangeMetadataRequestPB* change_meta_req, SysCatalogWriter* writer);

  Status AddYsqlSysTableToSystemTablet(
      const TabletInfoPtr& sys_catalog_tablet, CreateYsqlSysTableData& data,
      TabletInfo::WriteLock& lock);

  Status ReplicatePgMetadataChange(const tablet::ChangeMetadataRequestPB* req);

  // Reserve Postgres oids for a Postgres database.
  Status ReservePgsqlOids(const ReservePgsqlOidsRequestPB* req,
                          ReservePgsqlOidsResponsePB* resp,
                          rpc::RpcContext* rpc);

  // Get the info (current only version) for the ysql system catalog.
  Status GetYsqlCatalogConfig(const GetYsqlCatalogConfigRequestPB* req,
                              GetYsqlCatalogConfigResponsePB* resp,
                              rpc::RpcContext* rpc);

  // Copy Postgres sys catalog tables into a new namespace.
  Status CopyPgsqlSysTables(
      const NamespaceInfo& ns, const std::vector<TableInfoPtr>& tables,
      const LeaderEpoch& epoch);

  // Create a new Table with the specified attributes.
  //
  // The RPC context is provided for logging/tracing purposes,
  // but this function does not itself respond to the RPC.
  Status CreateTable(const CreateTableRequestPB* req,
                     CreateTableResponsePB* resp,
                     rpc::RpcContext* rpc,
                     const LeaderEpoch& epoch) override;

  Status CreateTableIfNotFound(
      const std::string& namespace_name, const std::string& table_name,
      std::function<Result<CreateTableRequestPB>()> generate_request, const LeaderEpoch& epoch)
      EXCLUDES(mutex_);

  // Create a new transaction status table.
  Status CreateTransactionStatusTable(const CreateTransactionStatusTableRequestPB* req,
                                      CreateTransactionStatusTableResponsePB* resp,
                                      rpc::RpcContext *rpc, const LeaderEpoch& epoch);

  // Create a transaction status table with the given name.
  Status CreateTransactionStatusTableInternal(rpc::RpcContext* rpc,
                                              const std::string& table_name,
                                              const TablespaceId* tablespace_id,
                                              const LeaderEpoch& epoch,
                                              const ReplicationInfoPB* replication_info);

  // Add a tablet to a transaction status table.
  Status AddTransactionStatusTablet(const AddTransactionStatusTabletRequestPB* req,
                                    AddTransactionStatusTabletResponsePB* resp,
                                    rpc::RpcContext* rpc,
                                    const LeaderEpoch& epoch);

  // Get tablet ids of the global transaction status table and local transaction status tables
  // matching a given placement.
  Status GetTransactionStatusTablets(const GetTransactionStatusTabletsRequestPB* req,
                                     GetTransactionStatusTabletsResponsePB* resp,
                                     rpc::RpcContext *rpc) EXCLUDES(mutex_);

  // Create the metrics snapshots table if needed (i.e. if it does not exist already).
  //
  // This is called at the end of CreateTable.
  Status CreateMetricsSnapshotsTableIfNeeded(const LeaderEpoch& epoch, rpc::RpcContext *rpc);

  Status CreateStatefulService(
      const StatefulServiceKind& service_kind, const client::YBSchema& yb_schema,
      const LeaderEpoch& epoch);

  struct StatefulServiceStatus {
    std::string service_name;
    TSDescriptorPtr hosting_node = nullptr;
    TableId service_table_id;
    TabletId service_tablet_id;
  };
  Result<std::vector<StatefulServiceStatus>> GetStatefulServicesStatus() const EXCLUDES(mutex_);

  Status CreateTestEchoService(const LeaderEpoch& epoch);

  Status CreatePgCronService(const LeaderEpoch& epoch) EXCLUDES(mutex_);

  // Get the information about an in-progress create operation.
  Status IsCreateTableDone(const IsCreateTableDoneRequestPB* req,
                           IsCreateTableDoneResponsePB* resp) override;

  Status IsCreateTableInProgress(const TableId& table_id,
                                 CoarseTimePoint deadline,
                                 bool* create_in_progress);

  Status WaitForCreateTableToFinish(const TableId& table_id, CoarseTimePoint deadline);

  Status IsAlterTableInProgress(const TableId& table_id,
                                 CoarseTimePoint deadline,
                                 bool* alter_in_progress);

  Status WaitForAlterTableToFinish(const TableId& table_id, CoarseTimePoint deadline);

  void ScheduleVerifyTablePgLayer(TransactionMetadata txn,
      const TableInfoPtr& table, const LeaderEpoch& epoch);

  // Called when transaction associated with table create finishes. Verifies postgres layer present.
  Status VerifyTablePgLayer(scoped_refptr<TableInfo> table, Result<std::optional<bool>> exists,
    const LeaderEpoch& epoch);

  // Truncate the specified table.
  //
  // The RPC context is provided for logging/tracing purposes,
  // but this function does not itself respond to the RPC.
  Status TruncateTable(const TruncateTableRequestPB* req,
                       TruncateTableResponsePB* resp,
                       rpc::RpcContext* rpc,
                       const LeaderEpoch& epoch);

  // Get the information about an in-progress truncate operation.
  Status IsTruncateTableDone(const IsTruncateTableDoneRequestPB* req,
                             IsTruncateTableDoneResponsePB* resp);

  Status RefreshYsqlLease(const RefreshYsqlLeaseRequestPB* req,
                          RefreshYsqlLeaseResponsePB* resp,
                          rpc::RpcContext* rpc,
                          const LeaderEpoch& epoch);

  Status RelinquishYsqlLease(const RelinquishYsqlLeaseRequestPB* req,
                             RelinquishYsqlLeaseResponsePB* resp,
                             rpc::RpcContext* rpc,
                             const LeaderEpoch& epoch);

  // Backfill the specified index.  Currently only supported for YSQL.  YCQL does not need this as
  // master automatically runs backfill according to the DocDB permissions.
  Status BackfillIndex(const BackfillIndexRequestPB* req,
                       BackfillIndexResponsePB* resp,
                       rpc::RpcContext* rpc,
                       const LeaderEpoch& epoch);

  // Gets the backfill jobs state associated with the requested table.
  Status GetBackfillJobs(const GetBackfillJobsRequestPB* req,
                         GetBackfillJobsResponsePB* resp,
                         rpc::RpcContext* rpc);

  // Gets the backfilling status of the specified index tables. The response will contain all the
  // specified tables with either their index permissions or an error in the corresponding field.
  Status GetBackfillStatus(const GetBackfillStatusRequestPB* req,
                           GetBackfillStatusResponsePB* resp,
                           rpc::RpcContext* rpc);

  // Gets the backfilling status of the specified index tables. The result is provided via
  // the callback for every index from the indexes argument. If the indexes argument is empty,
  // the result is provided for every index of the specified indexed table. The callback must have
  // the following signature:
  // void (const Status&, const TableId&, IndexStatusPB::BackfillStatus, uint64_t birth_time,
  //       IndexInfoPB::BirthTimeState birth_time_state).
  // birth_time and birth_time_state are the values persisted on the index table's IndexInfo
  // (birth_time is 0 if unset).
  void GetBackfillStatus(const TableId& indexed_table_id, TableIdSet&& indexes, auto&& callback);

  // Backfill the indexes for the specified table.
  // Used for backfilling YCQL defered indexes when triggered from yb-admin.
  Status LaunchBackfillIndexForTable(const LaunchBackfillIndexForTableRequestPB* req,
                                     LaunchBackfillIndexForTableResponsePB* resp,
                                     rpc::RpcContext* rpc,
                                     const LeaderEpoch& epoch);

  Status StartTableBackfill(const StartTableBackfillRequestPB* req,
                            StartTableBackfillResponsePB* resp,
                            rpc::RpcContext* rpc,
                            const LeaderEpoch& epoch);

  // The target of an online schema change backfill always lives in the source table's namespace.
  Result<scoped_refptr<TableInfo>> GetOnlineSchemaChangeTargetTable(
      const NamespaceId& source_namespace_id, uint32_t target_table_oid);

  // Sets retain_delete_markers and table_backfill_pin_job_id on an online schema change backfill's
  // target and on each of its indexes, for the life of the backfill.
  //
  // The capture trigger writes a source DELETE as tombstones on the target and its indexes at the
  // delete's hybrid time, which is above the backfill read time. The backfill then writes the same
  // row at the read time, below those tombstones. A compaction that removed a tombstone first
  // would make the row live again. retain_delete_markers also waives the snapshot-too-old check in
  // TabletRetentionPolicy::RegisterReaderTimestamp, which backfill writes to the target and its
  // unique indexes would otherwise fail once the job outlives the history retention cutoff.
  //
  // Idempotent for the same job. Returns TryAgain if a table already has retain_delete_markers set
  // by someone else, e.g. an index backfill that has not finished releasing it.
  Status PinOnlineSchemaChangeTargetDeleteMarkers(
      const scoped_refptr<TableInfo>& target, int64_t pg_job_id, const LeaderEpoch& epoch);

  // Releases the pin that PinOnlineSchemaChangeTargetDeleteMarkers placed for `pg_job_id`. Only
  // clears tables whose table_backfill_pin_job_id matches, so it never takes a pin owned by an
  // index backfill or by another online schema change job. The clear reaches the tablets through
  // the BACKFILL_DONE op, as for the index backfill, because an alter does not see a
  // retain_delete_markers change. Idempotent.
  Status UnpinOnlineSchemaChangeTargetDeleteMarkers(
      const scoped_refptr<TableInfo>& target, int64_t pg_job_id, const LeaderEpoch& epoch);

  void AcquireObjectLocksGlobal(
      const AcquireObjectLocksGlobalRequestPB* req, AcquireObjectLocksGlobalResponsePB* resp,
      rpc::RpcContext rpc);
  void ReleaseObjectLocksGlobal(
      const ReleaseObjectLocksGlobalRequestPB* req, ReleaseObjectLocksGlobalResponsePB* resp,
      rpc::RpcContext rpc);
  void WaitForLockersMultipleGlobal(
      const WaitForLockersMultipleGlobalRequestPB* req,
      WaitForLockersMultipleGlobalResponsePB* resp,
      rpc::RpcContext rpc);
  ObjectLockInfoManager* object_lock_info_manager() { return object_lock_info_manager_.get(); }

  // Gets the progress of ongoing index backfills.
  Status GetIndexBackfillProgress(const GetIndexBackfillProgressRequestPB* req,
                                  GetIndexBackfillProgressResponsePB* resp,
                                  rpc::RpcContext* rpc);

  // Schedules a table deletion to run as a background task.
  Status ScheduleDeleteTable(const scoped_refptr<TableInfo>& table, const LeaderEpoch& epoch);

  // Delete the specified table.
  //
  // The RPC context is provided for logging/tracing purposes,
  // but this function does not itself respond to the RPC.
  Status DeleteTable(const DeleteTableRequestPB* req,
                     DeleteTableResponsePB* resp,
                     rpc::RpcContext* rpc, const LeaderEpoch& epoch);
  Status DeleteTableInternal(
      const DeleteTableRequestPB* req, DeleteTableResponsePB* resp, rpc::RpcContext* rpc,
      const LeaderEpoch& epoch);

  // Get the information about an in-progress delete operation.
  Status IsDeleteTableDone(const IsDeleteTableDoneRequestPB* req,
                           IsDeleteTableDoneResponsePB* resp);

  // Alter the specified table.
  //
  // The RPC context is provided for logging/tracing purposes,
  // but this function does not itself respond to the RPC.
  Status AlterTable(const AlterTableRequestPB* req,
                    AlterTableResponsePB* resp,
                    rpc::RpcContext* rpc,
                    const LeaderEpoch& epoch);

  // Variant of AlterTable that additionally forwards a batch tracker to the per-tablet
  // AsyncAlterTable tasks produced by the request. The tracker is only attached when the
  // request carries cdc_sdk_stream_id (i.e. originates from CreateCDCStream ->
  // SetAllCDCSDKRetentionBarriers). Public AlterTable above delegates to this with a null
  // tracker. We use a separate name (rather than overloading AlterTable) because the
  // macro-generated MasterDdl dispatch resolves &CatalogManager::AlterTable and would be
  // confused by any other signature on that symbol.
  Status AlterTableWithBatchTracker(
      const AlterTableRequestPB* req,
      AlterTableResponsePB* resp,
      rpc::RpcContext* rpc,
      const LeaderEpoch& epoch,
      std::shared_ptr<AlterTableBatchTracker> cdc_alter_batch_tracker);

  Status UpdateSysCatalogWithNewSchema(
    const scoped_refptr<TableInfo>& table,
    const std::vector<DdlLogEntry>& ddl_log_entries,
    const LeaderEpoch& epoch,
    AlterTableResponsePB* resp);

  // Get the information about an in-progress alter operation.
  Status IsAlterTableDone(const IsAlterTableDoneRequestPB* req,
                          IsAlterTableDoneResponsePB* resp);

  Result<NamespaceId> GetTableNamespaceId(TableId table_id) EXCLUDES(mutex_);

  Status ScheduleYsqlTxnVerification(const TableInfoPtr& table,
                                     const TransactionMetadata& txn, const LeaderEpoch& epoch)
                                     EXCLUDES(ddl_txn_verifier_mutex_);

  // If YsqlDdlVerificationState already exists for 'txn', update it by adding an entry for 'table'.
  // Otherwise, create a new YsqlDdlVerificationState for 'txn' with an entry for 'table'.
  // Returns true if the caller must schedule the verification task: the YsqlDdlVerificationState
  // is new, or was rebuilt from pending cleanups only.
  bool CreateOrUpdateDdlTxnVerificationState(
      const TableInfoPtr& table, const TransactionMetadata& txn)
      EXCLUDES(ddl_txn_verifier_mutex_);

  // Schedules a task to find the status of 'txn' and update the schema of 'table' based on whether
  // 'txn' was committed or aborted. This function should only ever be invoked after using
  // the above CreateOrUpdateDdlTxnVerificationState to verify that no task for the same transaction
  // has already been invoked. Scheduling two tasks for the same transaction will not lead to any
  // correctness issues, but will lead to unnecessary work (i.e. polling the transaction
  // coordinator and performing schema comparison).
  Status ScheduleVerifyTransaction(const TableInfoPtr& table,
                                   const TransactionMetadata& txn, const LeaderEpoch& epoch);

  Status YsqlTableSchemaChecker(TableInfoPtr table,
                                const std::string& pb_txn_id,
                                Result<std::optional<bool>> is_committed,
                                const LeaderEpoch& epoch);

  Status YsqlDdlTxnCompleteCallback(TableInfoPtr table,
                                    const std::string& pb_txn_id,
                                    std::optional<bool> is_committed,
                                    const LeaderEpoch& epoch,
                                    const std::string& debug_caller_info);

  Status YsqlDdlTxnCompleteCallbackInternal(
      TableInfo* table, const TransactionId& txn_id, std::optional<bool> success,
      const LeaderEpoch& epoch);

  Status HandleSuccessfulYsqlDdlTxn(const YsqlTableDdlTxnState txn_data);

  Status HandleAbortedYsqlDdlTxn(const YsqlTableDdlTxnState txn_data);

  Status YsqlRollbackDocdbSchemaToSubTxn(const std::string& pb_txn_id,
                                    const SubTransactionId sub_txn_id,
                                    const LeaderEpoch& epoch);

  Status YsqlRollbackDocdbSchemaToSubTxnHelper(TableInfo* table,
                                          const TransactionId& txn_id,
                                          const SubTransactionId sub_txn_id,
                                          const LeaderEpoch& epoch);

  // Returns true if the table deletion is happening due to a rollback to sub-transaction operation.
  // If returning true, the txn_id field is populated with the transaction that it undergoing the
  // rollback to sub-transaction operation.
  // NOTE: This function must only be called when we know that the table is being deleted i.e. it
  // assumes that the table is being deleted.
  bool IsTableDeletionDueToRollbackToSubTxn(const TableInfo* table, TransactionId& txn_id);
  template <class LockType>
  bool IsTableDeletionDueToRollbackToSubTxnWithLock(
      const TableInfo* table, const LockType& l, TransactionId& txn_id);

  // Rollback all the DDL state changes made by the YSQL transaction from the end till
  // rollback_till_ddl_state_index of ysql_ddl_txn_verifier_state i.e.
  // ysql_ddl_txn_verifier_state[rollback_till_ddl_state_index, end)
  Status RollbackYsqlTxnDdlStates(
      const YsqlTableDdlTxnState txn_data, bool is_rollback_to_subtxn,
      int rollback_till_ddl_state_index = 0);

  Status ClearYsqlDdlTxnState(const YsqlTableDdlTxnState txn_data,
                              int rollback_till_ddl_state_index = 0,
                              bool is_success = true);

  Status YsqlDdlTxnAlterTableHelper(const YsqlTableDdlTxnState txn_data,
                                    const std::vector<DdlLogEntry>& ddl_log_entries,
                                    bool success,
                                    int rollback_till_ddl_state_index = 0,
                                    bool is_rollback_to_subtxn = false);

  Status YsqlDdlTxnDropTableHelper(
      const YsqlTableDdlTxnState txn_data, bool success, bool is_rollback_to_subtxn = false);

  void UpdateDdlVerificationStateUnlocked(const TransactionId& txn,
                                          YsqlDdlVerificationState state)
      REQUIRES_SHARED(ddl_txn_verifier_mutex_);
  void UpdateDdlVerificationState(const TransactionId& txn, YsqlDdlVerificationState state);

  void UpdateDdlRollbackToSubTxnStateUnlocked(const TransactionId& txn,
                                              const SubTransactionId sub_txn_id,
                                              YsqlDdlSubTransactionRollbackState state)
      REQUIRES_SHARED(ddl_txn_verifier_mutex_);
  void UpdateDdlRollbackToSubTxnState(const TransactionId& txn,
                                      const SubTransactionId sub_txn_id,
                                      YsqlDdlSubTransactionRollbackState state);

  // Returns true if txn has a DDL verification entry, in which case the caller must not apply its
  // release request yet. txn's locks are then released when the entry goes away: by the DDL
  // verifier once txn finishes, or by txn's own release-all if the entry was erased while txn was
  // running. A deferred release of all of txn's locks is persisted, so that any master leader
  // sends it once the entry is gone.
  bool DeferObjectLockReleaseToDdlVerifier(const TransactionId& txn, bool release_all)
      EXCLUDES(ddl_txn_verifier_mutex_);
  void RemoveDdlTransactionStateUnlocked(
      const TableId& table_id, const std::vector<TransactionId>& txn_ids)
      REQUIRES(ddl_txn_verifier_mutex_);

  void RemoveDdlTransactionState(
      const TableId& table_id, const std::vector<TransactionId>& txn_ids)
      EXCLUDES(ddl_txn_verifier_mutex_);

  // A table whose DDL post-processing for txn waits for the tablets to report a schema version
  // carries a pending cleanup on disk. These rebuild, finish and query that wait.
  Status LoadPendingDdlCleanup(
      const TableInfoPtr& table,
      const SysTablesEntryPB::YsqlDdlTxnPendingCleanupPB& pending_cleanup,
      bool table_is_altering, SysCatalogLoadingState* state) EXCLUDES(ddl_txn_verifier_mutex_);
  void FinishDdlCleanupsWaitingForSchemaVersion(
      const TableInfoPtr& table, uint32_t version, const LeaderEpoch& epoch)
      EXCLUDES(ddl_txn_verifier_mutex_);
  // Clears table's pending cleanups for txn that wait for at most reported_version (all of them if
  // unset) and removes table from txn's verification entry, unless txn has since changed table
  // again or still has a cleanup waiting for a later version.
  Status FinishPendingDdlCleanup(
      const TableInfoPtr& table, const TransactionId& txn, const LeaderEpoch& epoch,
      std::optional<uint32_t> reported_version) EXCLUDES(ddl_txn_verifier_mutex_);
  // Retries FinishPendingDdlCleanup in the background until it succeeds or epoch is stale.
  void ScheduleFinishPendingDdlCleanup(
      const TableInfoPtr& table, const TransactionId& txn, const LeaderEpoch& epoch,
      std::optional<uint32_t> reported_version);
  // Marks an entry rebuilt from pending cleanups of a finished txn as finished, unless one of its
  // tables still has DDL state to verify.
  void MarkRebuiltDdlTxnFinished(const TransactionId& txn) EXCLUDES(ddl_txn_verifier_mutex_);
  bool HasDdlVerificationState(const TransactionId& txn) const EXCLUDES(ddl_txn_verifier_mutex_);

  void RemoveDdlRollbackToSubTxnStateUnlocked(const TableId& table_id, TransactionId txn_id)
      REQUIRES(ddl_txn_verifier_mutex_);

  void RemoveDdlRollbackToSubTxnState(const TableId& table_id, TransactionId txn_id)
      EXCLUDES(ddl_txn_verifier_mutex_);

  Status TriggerDdlVerificationIfNeeded(const TransactionMetadata& txn, const LeaderEpoch& epoch);
  void ScheduleTriggerDdlVerificationIfNeeded(
    const TransactionMetadata& txn, const LeaderEpoch& epoch, int32_t delay_ms);

  // Invokes TriggerDdlVerificationIfNeeded for each DDL transaction whose verification state is
  // kDdlPostProcessingFailed.
  void TriggerDdlVerificationForPostProcessingFailedTxns(const LeaderEpoch& epoch);

  // Test-only: current YsqlDdlVerificationState for txn, or nullopt if not in the verifier map.
  std::optional<YsqlDdlVerificationState> TEST_GetYsqlDdlVerificationState(
      const TransactionId& txn_id) const EXCLUDES(ddl_txn_verifier_mutex_);

  // Get the information about the specified table.
  Status GetTableSchema(const GetTableSchemaRequestPB* req,
                        GetTableSchemaResponsePB* resp) override;
  Status GetTableSchemaInternal(const GetTableSchemaRequestPB* req,
                                GetTableSchemaResponsePB* resp,
                                bool always_get_fully_applied_indexes);

  // Get the information about the specified tablegroup.
  Status GetTablegroupSchema(const GetTablegroupSchemaRequestPB* req,
                             GetTablegroupSchemaResponsePB* resp);

  // Get the information about the specified colocated databsae.
  Status GetColocatedTabletSchema(const GetColocatedTabletSchemaRequestPB* req,
                                  GetColocatedTabletSchemaResponsePB* resp);

  // List all the running tables.
  Status ListTables(const ListTablesRequestPB* req,
                    ListTablesResponsePB* resp) override;

  Status GetTableLocations(const GetTableLocationsRequestPB* req,
                           GetTableLocationsResponsePB* resp) override;

  // Lookup tablet by ID, then call GetTabletLocations below.
  Status GetTabletLocations(
      TabletIdView tablet_id,
      TabletLocationsPB* locs_pb,
      IncludeHidden include_hidden) override;

  // Look up the locations of the given tablet. The locations
  // vector is overwritten (not appended to).
  // If the tablet is not found, returns Status::NotFound.
  // If the tablet is not running, returns Status::ServiceUnavailable.
  // Otherwise, returns Status::OK and puts the result in 'locs_pb'.
  // This only returns tablets which are in RUNNING state.
  Status GetTabletLocations(
      const TabletInfoPtr& tablet_info,
      TabletLocationsPB* locs_pb,
      IncludeHidden include_hidden) override;

  // Returns the system tablet in catalog manager by the id.
  Result<std::shared_ptr<tablet::AbstractTablet>> GetSystemTablet(TabletIdView id) override;

  // Send the "delete tablet request" to the specified TS/tablet.
  // The specified 'reason' will be logged on the TS.
  void SendDeleteTabletRequest(
      const TabletId& tablet_id, tablet::TabletDataState delete_type,
      const std::optional<int64_t>& cas_config_opid_index_less_or_equal,
      const scoped_refptr<TableInfo>& table, const std::string& ts_uuid, const std::string& reason,
      const LeaderEpoch& epoch, HideOnly hide_only = HideOnly::kFalse,
      KeepData keep_data = KeepData::kFalse,
      const TransactionId& exclude_aborting_transaction_id = TransactionId::Nil());

  std::shared_ptr<AsyncDeleteReplica> MakeDeleteReplicaTask(
      const TabletServerId& peer_uuid, const TableInfoPtr& table, const TabletId& tablet_id,
      tablet::TabletDataState delete_type,
      std::optional<int64_t> cas_config_opid_index_less_or_equal, LeaderEpoch epoch,
      const std::string& reason);

  void SetTabletReplicaLocations(
      const TabletInfoPtr& tablet, const std::shared_ptr<TabletReplicaMap>& replica_locations);
  void UpdateTabletReplicaLocations(
      const TabletInfoPtr& tablet, const std::string& ts_uuid, const TabletReplica& replica);

  void WakeBgTaskIfPendingUpdates() EXCLUDES(mutex_);

  // Get the ycql system.partitions vtable. Note that this has EXCLUDES(mutex_), in order to
  // maintain lock ordering.
  const YQLPartitionsVTable& GetYqlPartitionsVtable() const EXCLUDES(mutex_);

  Status HandleTabletSchemaVersionReport(
      TabletInfo *tablet, uint32_t version,
      const LeaderEpoch& epoch,
      const scoped_refptr<TableInfo>& table = nullptr) override;

  void HandleAlterTableTaskFailed(const TableInfo& table) override
      EXCLUDES(ddl_txn_verifier_mutex_);

  // For a table that is currently in PREPARING state, if all its tablets have transitioned to
  // RUNNING state, then collect and start the required post tablet creation async tasks. Table is
  // advanced to the RUNNING state after all of these tasks complete successfully.
  // new_running_tablets is the new set of tablets that are being transitioned to RUNNING state
  // (dirty copy is modified) and yet to be persisted. These should be persisted before the table
  // lock is released. Note:
  //    WriteLock on the table is required.
  void SchedulePostTabletCreationTasks(
      const TableInfoPtr& table_info, const LeaderEpoch& epoch,
      const std::set<TabletId>& new_running_tablets = {});

  void StartElectionIfReady(
      const consensus::ConsensusStatePB& cstate, const LeaderEpoch& epoch,
      const TabletInfoPtr& tablet);

  Result<bool> IsTableUndergoingPitrRestore(const TableInfo& table_info);

  // Register the tablet server with the ts manager using the Raft config. This is called for
  // servers that are part of the Raft config but haven't registered as yet.
  Status RegisterTsFromRaftConfig(const consensus::RaftPeerPB& peer, const LeaderEpoch& epoch);

  // Create a new Namespace with the specified attributes.
  //
  // The RPC context is provided for logging/tracing purposes,
  // but this function does not itself respond to the RPC.
  Status CreateNamespace(const CreateNamespaceRequestPB* req,
                         CreateNamespaceResponsePB* resp,
                         rpc::RpcContext* rpc, const LeaderEpoch& epoch) override;
  // Get the information about an in-progress create operation.
  Status IsCreateNamespaceDone(const IsCreateNamespaceDoneRequestPB* req,
                               IsCreateNamespaceDoneResponsePB* resp);

  // Simulates a PG verification failure (creating transaction aborted).
  Status TEST_FailNamespacePgVerification(const NamespaceId& ns_id);

  // Delete the specified Namespace.
  //
  // The RPC context is provided for logging/tracing purposes,
  // but this function does not itself respond to the RPC.
  Status DeleteNamespace(const DeleteNamespaceRequestPB* req,
                         DeleteNamespaceResponsePB* resp,
                         rpc::RpcContext* rpc,
                         const LeaderEpoch& epoch);
  // Get the information about an in-progress delete operation.
  Status IsDeleteNamespaceDone(const IsDeleteNamespaceDoneRequestPB* req,
                               IsDeleteNamespaceDoneResponsePB* resp);

  // Alter the specified Namespace.
  Status AlterNamespace(const AlterNamespaceRequestPB* req,
                        AlterNamespaceResponsePB* resp,
                        rpc::RpcContext* rpc);

  // User API to Delete YSQL database tables.
  Status DeleteYsqlDatabase(const DeleteNamespaceRequestPB* req,
                            DeleteNamespaceResponsePB* resp,
                            rpc::RpcContext* rpc,
                            const LeaderEpoch& epoch);

  // Work to delete YSQL database tables, handled asynchronously from the User API call.
  void DeleteYsqlDatabaseAsync(scoped_refptr<NamespaceInfo> database, const LeaderEpoch& epoch);

  // Delete all tables in YSQL database.
  Status DeleteYsqlDBTables(
      const NamespaceId& database_id, DeleteYsqlDBTablesType delete_type, const LeaderEpoch& epoch);

  // List all the current namespaces.
  Status ListNamespaces(const ListNamespacesRequestPB* req,
                        ListNamespacesResponsePB* resp);

  // Get information about a namespace.
  Status GetNamespaceInfo(const GetNamespaceInfoRequestPB* req,
                          GetNamespaceInfoResponsePB* resp,
                          rpc::RpcContext* rpc);

  // Set Redis Config
  Status RedisConfigSet(const RedisConfigSetRequestPB* req,
                        RedisConfigSetResponsePB* resp,
                        rpc::RpcContext* rpc);

  // Get Redis Config
  Status RedisConfigGet(const RedisConfigGetRequestPB* req,
                        RedisConfigGetResponsePB* resp,
                        rpc::RpcContext* rpc);

  Status CreateTablegroup(
      const CreateTablegroupRequestPB* req, CreateTablegroupResponsePB* resp, rpc::RpcContext* rpc,
      const LeaderEpoch& epoch);

  Status DeleteTablegroup(const DeleteTablegroupRequestPB* req,
                          DeleteTablegroupResponsePB* resp,
                          rpc::RpcContext* rpc, const LeaderEpoch& epoch);

  // List all the current tablegroups for a namespace.
  Status ListTablegroups(const ListTablegroupsRequestPB* req,
                         ListTablegroupsResponsePB* resp,
                         rpc::RpcContext* rpc);

  // Create a new User-Defined Type with the specified attributes.
  //
  // The RPC context is provided for logging/tracing purposes,
  // but this function does not itself respond to the RPC.
  Status CreateUDType(const CreateUDTypeRequestPB* req,
                      CreateUDTypeResponsePB* resp,
                      rpc::RpcContext* rpc);

  // Delete the specified UDType.
  //
  // The RPC context is provided for logging/tracing purposes,
  // but this function does not itself respond to the RPC.
  Status DeleteUDType(const DeleteUDTypeRequestPB* req,
                      DeleteUDTypeResponsePB* resp,
                      rpc::RpcContext* rpc);

  // List all user defined types in given namespaces.
  Status ListUDTypes(const ListUDTypesRequestPB* req,
                     ListUDTypesResponsePB* resp);

  // Get the info (id, name, namespace, fields names, field types) of a (user-defined) type.
  Status GetUDTypeInfo(const GetUDTypeInfoRequestPB* req,
                       GetUDTypeInfoResponsePB* resp,
                       rpc::RpcContext* rpc);

  // Delete CDC streams metadata for a table by marking streams as DELETING_METADATA.
  // Used when FLAGS_cdcsdk_use_dropped_table_list_for_cleanup is false.
  Status DropCDCSDKStreams(const std::unordered_set<TableId>& table_ids) EXCLUDES(mutex_);

  // It removes the entries corresponding to 'table_ids' from cdcsdk_tables_to_stream_map_. It also
  // adds the 'table_ids' to the 'dropped_table_id' list of the associated CDCSDK streams' metadata
  // so that the streams can track which tables were deleted while being part of it. The background
  // task CleanUpCDCSDKStreamsMetadata() will handle the actual cleanup of the CDCSDK streams'
  // metadata and cdc_state table entries.
  // Used when FLAGS_cdcsdk_use_dropped_table_list_for_cleanup is true.
  Status HandleDroppedTablesForCDCSDKStreams(const std::unordered_set<TableId>& table_ids)
      EXCLUDES(mutex_);

  // Delete all the CDCSDK streams on a namespace.
  Status DropAllCDCSDKStreams(const NamespaceId& ns_id) EXCLUDES(mutex_);

  // Add new table metadata to all CDCSDK streams of required namespace.
  Status AddNewTableToCDCDKStreamsMetadata(const TableId& table_id, const NamespaceId& ns_id)
      EXCLUDES(mutex_);

  Status XReplValidateSplitCandidateTable(const TableId& table_id) const override;

  Status ChangeEncryptionInfo(
      const ChangeEncryptionInfoRequestPB* req, ChangeEncryptionInfoResponsePB* resp);

  Status SetEncryptionAlgorithm(
      const SetEncryptionAlgorithmRequestPB* req, SetEncryptionAlgorithmResponsePB* resp);

  // Applies update to the cluster config's encryption info, persists it, and resends the universe
  // key registry to tservers on their next heartbeat.
  Status UpdateEncryptionInfo(const std::function<Status(EncryptionInfoPB*)>& update);

  Status GetFullUniverseKeyRegistry(const GetFullUniverseKeyRegistryRequestPB* req,
                                    GetFullUniverseKeyRegistryResponsePB* resp);

  Status GetObjectLockStatus(
      const GetObjectLockStatusRequestPB* req, GetObjectLockStatusResponsePB* resp);

  Status GetTabletsMetadata(
      const GetTabletsMetadataRequestPB* req, GetTabletsMetadataResponsePB* resp);

  Status UpdateCDCProducerOnTabletSplit(
      const TableId& producer_table_id, const SplitTabletIds& split_tablet_ids) override;

  // Re-fetch all CDCSDK streams for the table and confirm the inserted children tablet entries
  // belong to one of these streams. If not, delete such entries. This is to handle race condition
  // where the table being removed from the stream splits simultaneously.
  Status ReVerifyChildrenEntriesOnTabletSplit(
      const TableId& producer_table_id, const std::vector<cdc::CDCStateTableEntry>& entries,
      const std::unordered_set<xrepl::StreamId>& cdcsdk_stream_ids);

  // Advance OID counters as needed to ensure future OID allocations do not run into trouble.
  //
  // After this function returns, the following will hold:
  //   * All the in-use OIDs that xCluster needs to preserve are below the associated OID counter.
  //   * There are no DocDB hidden tables whose OIDs are at or above the associated OID counter.
  //
  // Remember that OIDs are cached at TServers so you may want to use InvalidateTserverOidCaches()
  // after calling this function.
  // Overrides SnapshotCoordinatorContext::AdvanceOidCounters. Also callable directly
  // from backup/restore and clone paths.
  Status AdvanceOidCounters(const NamespaceId& namespace_id) override;

  // Invalidate all the TServer OID caches in this universe.  After this returns, each TServer cache
  // will be effectively invalidated when that TServer receives a heartbeat response from master.
  Status InvalidateTserverOidCaches() override;

  Result<uint64_t> IncrementYsqlCatalogVersion() override;

  // Check if the initdb operation has been completed. This is intended for use by whoever wants
  // to wait for the cluster to be fully initialized, e.g. minicluster, YugaWare, etc.
  Status IsInitDbDone(
      const IsInitDbDoneRequestPB* req, IsInitDbDoneResponsePB* resp) override;

  Status GetYsqlCatalogVersion(
      uint64_t* catalog_version, uint64_t* last_breaking_version,
      bool use_cache = false) override;
  Status GetYsqlAllDBCatalogVersions(
      bool use_cache, DbOidToCatalogVersionMap* versions, uint64_t* fingerprint,
      HybridTime* out_read_ht = nullptr) override;
  // False until initdb creates pg_yb_catalog_version, or its prior-version copy during a YSQL major
  // upgrade.
  Result<bool> IsYsqlCatalogVersionTableCreated() const;
  Result<DbOidVersionToMessageListMap> GetYsqlCatalogInvalationMessages(bool use_cache) override;

  Status GetYsqlDBCatalogVersion(
      uint32_t db_oid, uint64_t* catalog_version, uint64_t* last_breaking_version,
      bool use_cache = false) override;

  Status InitializeTransactionTablesConfig(int64_t term);

  Status IncrementTransactionTablesVersion();

  uint64_t GetTransactionTablesVersion() override;

  Status WaitForTransactionTableVersionUpdateToPropagate();

  Status FillHeartbeatResponse(const TSHeartbeatRequestPB& req, TSHeartbeatResponsePB* resp);

  SysCatalogTable* sys_catalog() override { return sys_catalog_; }

  // Tablet peer for the sys catalog tablet's peer.
  std::shared_ptr<tablet::TabletPeer> tablet_peer() const override;

  // Returns { peer_uuid -> ms since the sys catalog Raft leader last had a successful
  // exchange with that follower }. Only the leader tracks its followers, so this returns
  // an empty map on any other role. The local peer is never included, so the leader has
  // no entry for itself.
  //
  // Note that the underlying timestamp defaults to the time the peer started being
  // tracked, so a follower that has never been successfully reached reports a small
  // delay that then grows, rather than a distinguishable "never reached" value. This is
  // the same data source as the max_follower_heartbeat_delay metric in ReportMetrics().
  std::unordered_map<std::string, int64_t> GetMasterFollowerHeartbeatDelaysMs() const;

  ClusterLoadBalancer* cluster_balancer() override { return load_balance_policy_.get(); }

  // This never returns nullptr.
  XClusterManagerIf* GetXClusterManager() override;
  // This never returns nullptr.
  XClusterManager* GetXClusterManagerImpl() override { return xcluster_manager_.get(); }

  // The leader term the in-memory catalog was last fully loaded for, or OpId::kUnknownTerm while a
  // load is in progress (including a reload within the same term, e.g., after a sys catalog
  // restore) or before the first load.  Unlike leader_ready_term(), it is reset when a load
  // starts, so a match with the current term means the in-memory state was loaded in that term.
  int64_t catalog_loaded_term() const {
    return catalog_loaded_term_.load(std::memory_order_acquire);
  }

  YsqlManagerIf& GetYsqlManager();

  OnlineSchemaChangeController& online_schema_change() { return *online_schema_change_; }
  YsqlManager& GetYsqlManagerImpl() { return *DCHECK_NOTNULL(ysql_manager_.get()); }

  // Dump all of the current state about tables and tablets to the
  // given output stream. This is verbose, meant for debugging.
  Status DumpState(std::ostream* out, bool on_disk_dump = false) const override;

  void SetLoadBalancerEnabled(bool is_enabled);

  bool IsLoadBalancerEnabled() override;

  // Return the table info for the table with the specified UUID, if it exists.
  TableInfoPtr GetTableInfo(const TableId& table_id) const EXCLUDES(mutex_) override;
  TableInfoPtr GetTableInfoUnlocked(const TableId& table_id) const REQUIRES_SHARED(mutex_);

  // Gets the table info for each table id, or sets it to null if the table id was not found.
  std::unordered_map<TableId, TableInfoPtr> GetTableInfos(const std::vector<TableId>& table_ids)
      EXCLUDES(mutex_);

  // Get Table info given namespace id and table name.
  // Very inefficient for YSQL tables.
  scoped_refptr<TableInfo> GetTableInfoFromNamespaceNameAndTableName(
      YQLDatabase db_type, const NamespaceName& namespace_name,
      const TableName& table_name, const PgSchemaName pg_schema_name = {}) override;

  Result<std::vector<scoped_refptr<TableInfo>>> GetTableInfosForNamespace(
      const NamespaceId& namespace_id) const;

  Status CheckNoYsqlDdlVerificationInProgress(const NamespaceId& namespace_id) const override;

  // Return TableInfos according to specified mode.
  virtual std::vector<TableInfoPtr> GetTables(
      GetTablesMode mode, PrimaryTablesOnly = PrimaryTablesOnly::kFalse) override;

  // Return one TabletInfoPtr per physical tablet. Colocated tables that share a
  // tablet are represented by a single entry.
  TabletInfos GetTablets();

  // Return all the available NamespaceInfo. The flag 'includeOnlyRunningNamespaces' determines
  // whether to retrieve all Namespaces irrespective of their state or just 'RUNNING' namespaces.
  // To retrieve all live tables in the system, you should set this flag to true.
  void GetAllNamespaces(std::vector<scoped_refptr<NamespaceInfo> >* namespaces,
                        bool include_only_running_namespaces = false) override;

  // Return all the available (user-defined) types.
  void GetAllUDTypes(std::vector<scoped_refptr<UDTypeInfo>>* types) override;

  // Return the recent tasks.
  std::vector<std::shared_ptr<server::MonitoredTask>> GetRecentTasks() override;

  // Return the recent user-initiated jobs.
  std::vector<std::shared_ptr<server::MonitoredTask>> GetRecentJobs() override;

  Result<NamespaceId> GetNamespaceId(YQLDatabase db_type, const NamespaceName& namespace_name);

  NamespaceName GetNamespaceNameUnlocked(const NamespaceId& id) const REQUIRES_SHARED(mutex_);
  NamespaceName GetNamespaceName(const NamespaceId& id) const override;

  NamespaceName GetNamespaceNameUnlocked(const scoped_refptr<TableInfo>& table) const
      REQUIRES_SHARED(mutex_);
  NamespaceName GetNamespaceName(const scoped_refptr<TableInfo>& table) const;

  // Let the catalog manager know that we have received a response for a prepare delete
  // transaction tablet request. This will trigger delete tablet requests on all replicas.
  void NotifyPrepareDeleteTransactionTabletFinished(
      const TabletInfoPtr& tablet, const std::string& msg, HideOnly hide_only,
      const LeaderEpoch& epoch) override;

  // Let the catalog manager know that we have received a response for a delete tablet request,
  // and that we either deleted the tablet successfully, or we received a fatal error.
  //
  // Async tasks should call this when they finish. The last such tablet peer notification will
  // trigger trying to transition the table from DELETING to DELETED state.
  void NotifyTabletDeleteFinished(
      const TabletServerId& tserver_uuid, const TabletId& tablet_id,
      const TableInfoPtr& table, const LeaderEpoch& epoch,
      server::MonitoredTaskState task_state) override;
  bool IsDeletedTabletLoadedFromSysCatalog(const TabletId& tablet_id) const;

  // For a DeleteTable, we first mark tables as DELETING then move them to DELETED once all
  // outstanding tasks are complete and the TS side tablets are deleted.
  // For system tables or colocated tables, we just need outstanding tasks to be done.
  //
  // If all conditions are met, returns a locked write lock on this table.
  // Otherwise lock is default constructed, i.e. not locked.
  // pending_cleanup_txns gets the other txns with a pending DDL cleanup on table, whose
  // verification entries the caller removes table from once the deletion is persisted.
  std::pair<TableInfo::WriteLock, TransactionId> PrepareTableDeletion(
      const TableInfoPtr& table, std::vector<TransactionId>* pending_cleanup_txns);
  bool ShouldDeleteTable(const TableInfoPtr& table);

  Result<HybridTime> GetTabletHideTime(const TabletId& tablet_id) const EXCLUDES(mutex_);

  // Used by ConsensusService to retrieve the TabletPeer for a system
  // table specified by 'tablet_id'.
  //
  // See also: TabletPeerLookupIf, ConsensusServiceImpl.
  Result<tablet::TabletPeerPtr> GetServingTablet(const TabletId& tablet_id) const override;
  Result<tablet::TabletPeerPtr> GetServingTablet(const Slice& tablet_id) const override;

  const NodeInstancePB& NodeInstance() const override;

  Status GetRegistration(ServerRegistrationPB* reg) const override;

  bool IsInitialized() const;

  virtual Status StartRemoteBootstrap(const consensus::StartRemoteBootstrapRequestPB& req)
      override;

  // Checks that placement info can be accommodated by available ts_descs.
  Status CheckValidPlacementInfo(const PlacementInfoPB& placement_info,
                                 const TSDescriptorVector& ts_descs,
                                 ValidateReplicationInfoResponsePB* resp);

  // How many replicas SelectReplicasForPlacement can put on ts_descs under placement_info:
  // exact unless placement blocks overlap, then an upper bound.
  Result<size_t> CountPlaceableReplicas(
      const PlacementInfoPB& placement_info, const TSDescriptorVector& ts_descs);

  // The tservers allowed to host a table's replicas under one PlacementInfoPB (live or read
  // replica). Built once per table and reused for every tablet of that table; the bool vectors
  // are indexed like the ts_descs the candidates were built from.
  struct PlacementCandidates {
    struct Block {
      size_t min_num_replicas;
      // Effective maximum, a hard cap on replicas placed in the block.
      size_t max_num_replicas;
      size_t num_allowed;
      std::vector<bool> allowed;
    };
    consensus::PeerMemberType member_type;
    size_t nreplicas;
    // Empty when the placement has no placement blocks.
    std::vector<Block> blocks;
    // Union of the blocks, or every tserver in the placement when there are none.
    size_t num_allowed;
    std::vector<bool> all_allowed;
  };

  // Resolves and validates the table's replication info and builds the candidates for its live
  // placement and each read replica placement.
  Result<std::vector<PlacementCandidates>> BuildPlacementCandidates(
      const TableInfoPtr& table, const TSDescriptorVector& ts_descs);

  static Result<PlacementCandidates> BuildPlacementCandidates(
      const PlacementInfoPB& placement_info, const TSDescriptorVector& ts_descs,
      consensus::PeerMemberType member_type);

  // Populates ts_descs with all tservers belonging to a certain placement.
  void GetTsDescsFromPlacementInfo(const PlacementInfoPB& placement_info,
                                   const TSDescriptorVector& all_ts_descs,
                                   TSDescriptorVector* ts_descs);

    // Set the current committed config.
  Status GetCurrentConfig(consensus::ConsensusStatePB *cpb) const override;

  // Returns the committed_op_index of the sys catalog's committed config. Does not take the Raft
  // state lock.
  Result<int64_t> GetCommittedConfigIndex() const;

  // Return OK if this CatalogManager is a leader in a consensus configuration and if
  // the required leader state (metadata for tables and tablets) has
  // been successfully loaded into memory. CatalogManager must be
  // initialized before calling this method.
  Status CheckIsLeaderAndReady() const override;

  // Returns OK if the catalog manager is running and not in shell mode, the sys catalog tablet
  // peer's consensus is available, this master's role in the active Raft config is LEADER, and its
  // current term equals leader_ready_term_. Takes neither the Raft state lock nor state_lock_.
  //
  // Precondition: the caller holds a ScopedLeaderSharedLock that passed (IsInitializedAndIsLeader()
  // returned true). Under such a lock this is equivalent to CheckIsLeaderAndReady.
  Status CheckLeaderRoleAndReadyTerm() const REQUIRES_SHARED(leader_mutex_);

  Status IsEpochValid(const LeaderEpoch& epoch) const override;

  auto GetValidateEpochFunc() const {
    return std::bind(&CatalogManager::IsEpochValid, this, std::placeholders::_1);
  }

  // Returns this CatalogManager's role in a consensus configuration. CatalogManager
  // must be initialized before calling this method.
  PeerRole Role() const;

  Status PeerStateDump(const std::vector<consensus::RaftPeerPB>& masters_raft,
                       const DumpMasterStateRequestPB* req,
                       DumpMasterStateResponsePB* resp);

  // If we get removed from an existing cluster, leader might ask us to detach ourselves from the
  // cluster. So we enter a shell mode equivalent state, with no bg tasks and no tablet peer
  // nor consensus.
  Status GoIntoShellMode();

  // Setters and getters for the cluster config item.
  //
  // To change the cluster config, a client would need to do a client-side read-modify-write by
  // issuing a get for the latest config, obtaining the current valid config (together with its
  // respective version number), modify the values it wants of said config and issuing a write
  // afterwards, without changing the version number. In case the version number does not match
  // on the server, the change will fail and the client will have to retry the get, as someone
  // must have updated the config in the meantime.
  Result<SysClusterConfigEntryPB> GetClusterConfig() override;
  struct ClusterConfigUuids {
    std::string cluster_uuid;
    std::string universe_uuid;
  };
  Result<ClusterConfigUuids> GetClusterConfigUuids();
  Result<int32_t> GetClusterConfigVersion();
  Result<uint32_t> GetOidCacheInvalidationsCount();

  // Validator for placement information with respect to cluster configuration
  Status ValidateReplicationInfo(
      const ValidateReplicationInfoRequestPB* req, ValidateReplicationInfoResponsePB* resp);

  Result<size_t> GetReplicationFactor() override;
  Result<size_t> GetNumTabletReplicas(const TabletInfoPtr& tablet);

  // Lookup tablet by ID, then call GetExpectedNumberOfReplicasForTable below.
  Status GetExpectedNumberOfReplicasForTablet(const TabletId& tablet_id,
                                              int* num_live_replicas,
                                              int* num_read_replicas);

  // Get the number of live and read replicas for a given table.
  Status GetExpectedNumberOfReplicasForTable(const scoped_refptr<TableInfo>& table,
                                             int* num_live_replicas,
                                             int* num_read_replicas);

  // API to check if all the live tservers have similar tablet workload.
  Status IsLoadBalanced(const IsLoadBalancedRequestPB* req,
                        IsLoadBalancedResponsePB* resp) override;

  MonoTime LastLoadBalancerRunTime() const;

  Status IsLoadBalancerIdle(const IsLoadBalancerIdleRequestPB* req,
                            IsLoadBalancerIdleResponsePB* resp);

  // Return the placement uuid of the primary cluster containing this master.
  Result<std::string> placement_uuid() const;

  // Clears out the existing metadata ('table_names_map_', 'table_ids_map_',
  // and 'tablet_map_'), loads tables metadata into memory and if successful
  // loads the tablets metadata.
  // TODO(asrivastava): This is only public because it is used by a test
  // (CreateTableStressTest.TestConcurrentCreateTableAndReloadMetadata). Can we refactor that test
  // to avoid this call and make this private?
  Status VisitSysCatalog(SysCatalogLoadingState* state);
  Status RunLoaders(SysCatalogLoadingState* state) REQUIRES(mutex_);

  // Adds a post-load task that calls ScheduleAddTableToTablet for each PREPARING colocated table
  // the tablet loader collected.
  void AddPostLoadTaskToSendAddTableToTablet(SysCatalogLoadingState* state);

  // Sends AddTableToTablet for a PREPARING colocated table to each of its tablets. The table is
  // promoted to RUNNING once all of them have added it.
  void ScheduleAddTableToTablet(
      const TableInfoPtr& table, const TabletInfos& tablets, const LeaderEpoch& epoch)
      EXCLUDES(mutex_);

  // Waits for the worker queue to finish processing, returns OK if worker queue is idle before
  // the provided timeout, TimedOut Status otherwise.
  Status WaitForWorkerPoolTests(
      const MonoDelta& timeout = MonoDelta::FromSeconds(10)) const override;

  // Get the disk size of tables (Used for YSQL \d+ command)
  Status GetTableDiskSize(
      const GetTableDiskSizeRequestPB* req, GetTableDiskSizeResponsePB* resp, rpc::RpcContext* rpc);

  Result<scoped_refptr<UDTypeInfo>> FindUDTypeById(
      const UDTypeId& udt_id) const EXCLUDES(mutex_);

  Result<scoped_refptr<UDTypeInfo>> FindUDTypeByIdUnlocked(
      const UDTypeId& udt_id) const REQUIRES_SHARED(mutex_);

  Result<scoped_refptr<NamespaceInfo>> FindNamespaceUnlocked(
      const NamespaceIdentifierPB& ns_identifier) const REQUIRES_SHARED(mutex_);

  Result<scoped_refptr<NamespaceInfo>> FindNamespace(
      const NamespaceIdentifierPB& ns_identifier) const override EXCLUDES(mutex_);

  Result<scoped_refptr<NamespaceInfo>> FindNamespaceById(
      const NamespaceId& id) const override EXCLUDES(mutex_);

  Result<scoped_refptr<NamespaceInfo>> FindNamespaceByIdUnlocked(
      const NamespaceId& id) const REQUIRES_SHARED(mutex_);

  Result<scoped_refptr<NamespaceInfo>> FindNamespaceByName(
      YQLDatabase db_type, const std::string& name) const;
  Result<scoped_refptr<NamespaceInfo>> FindNamespaceByNameUnlocked(
      YQLDatabase db_type, const std::string& name) const REQUIRES_SHARED(mutex_);

  Result<scoped_refptr<TableInfo>> FindTableUnlocked(
      const TableIdentifierPB& table_identifier, bool include_deleted = true) const
      REQUIRES_SHARED(mutex_);

  Result<scoped_refptr<TableInfo>> FindTable(
      const TableIdentifierPB& table_identifier, bool include_deleted = true) const override
      EXCLUDES(mutex_);

  Result<scoped_refptr<TableInfo>> FindTableById(
      const TableId& table_id) const override EXCLUDES(mutex_);

  Result<scoped_refptr<TableInfo>> FindTableByIdUnlocked(
      const TableId& table_id, bool include_deleted = true) const REQUIRES_SHARED(mutex_);

  template <class Resp>
  Result<TableInfoPtr> FindTableByIdOrSetupError(const TableId& table_id, Resp* resp);

  Result<bool> HasTableWithColocationId(
      const TablegroupId& tablegroup_id, ColocationId colocation_id) const EXCLUDES(mutex_);

  Result<TableId> GetColocatedTableId(
      const TablegroupId& tablegroup_id, ColocationId colocation_id) const EXCLUDES(mutex_);

  Result<TableId> GetColocatedTableIdUnlocked(
      const TablegroupId& tablegroup_id, ColocationId colocation_id) const REQUIRES_SHARED(mutex_);

  Result<bool> TableExists(
      const std::string& namespace_name, const std::string& table_name) const EXCLUDES(mutex_);

  Result<TableDescription> DescribeTable(
      const TableIdentifierPB& table_identifier, bool succeed_if_create_in_progress);

  Result<TableDescription> DescribeTable(
      const TableInfoPtr& table_info, bool succeed_if_create_in_progress);

  Result<std::unordered_map<std::string, uint32_t>> GetPgAttNameTypidMap(
      const TableId& table_id, const PersistentTableInfo& table_info);

  Result<std::unordered_map<uint32_t, PgTypeInfo>> GetPgTypeInfo(
      const scoped_refptr<NamespaceInfo>& namespace_info, std::vector<uint32_t>* type_oids)
      REQUIRES_SHARED(mutex_);

  void AssertLeaderLockAcquiredForReading() const override {
    leader_mutex_.AssertAcquiredForReading();
  }

  void AssertLeaderLockAcquiredForWriting() const {
    leader_mutex_.AssertAcquiredForWriting();
  }

  // For thread safety annotations outside this class.
  const RWMutex& leader_mutex() const RETURN_CAPABILITY(leader_mutex_) { return leader_mutex_; }

  std::string GenerateId() override { return GenerateId(std::nullopt); }

  std::string GenerateId(std::optional<const SysRowEntryType> entity_type);
  std::string GenerateIdUnlocked(std::optional<const SysRowEntryType> entity_type = std::nullopt)
      REQUIRES_SHARED(mutex_);

  ThreadPool* AsyncTaskPool() override { return async_task_pool_.get(); }

  PermissionsManager* permissions_manager() override { return permissions_manager_.get(); }

  intptr_t tablets_version() const override NO_THREAD_SAFETY_ANALYSIS {
    // This method should not hold the lock, because Version method is thread safe.
    return tablet_map_.Version() + tables_.Version();
  }

  intptr_t tablet_locations_version() const override {
    return tablet_locations_version_.load(std::memory_order_acquire);
  }

  EncryptionManager& encryption_manager() {
    return *encryption_manager_;
  }

  client::UniverseKeyClient& universe_key_client() {
    return *universe_key_client_;
  }

  Status FlushSysCatalog(const FlushSysCatalogRequestPB* req,
                         FlushSysCatalogResponsePB* resp,
                         rpc::RpcContext* rpc);

  Status CompactSysCatalog(const CompactSysCatalogRequestPB* req,
                           CompactSysCatalogResponsePB* resp,
                           rpc::RpcContext* rpc);

  Status SplitTablet(
      const TabletId& tablet_id, ManualSplit is_manual_split, int split_factor,
      const LeaderEpoch& epoch) override;

  // Splits tablet specified in the request using middle of the partition as a split point.
  Status SplitTablet(
      const SplitTabletRequestPB* req, SplitTabletResponsePB* resp, rpc::RpcContext* rpc,
      const LeaderEpoch& epoch);

  Status DumpSysCatalogEntries(
      const DumpSysCatalogEntriesRequestPB* req, DumpSysCatalogEntriesResponsePB* resp,
      rpc::RpcContext* rpc);

  Status WriteSysCatalogEntry(
      const WriteSysCatalogEntryRequestPB* req, WriteSysCatalogEntryResponsePB* resp,
      rpc::RpcContext* rpc);

  // Deletes a tablet that is no longer serving user requests. This would require that the tablet
  // has been split and both of its children are now in RUNNING state and serving user requests
  // instead.
  Status DeleteNotServingTablet(
      const DeleteNotServingTabletRequestPB* req, DeleteNotServingTabletResponsePB* resp,
      rpc::RpcContext* rpc, const LeaderEpoch& epoch);

  Status DdlLog(
      const DdlLogRequestPB* req, DdlLogResponsePB* resp, rpc::RpcContext* rpc);

  // Test wrapper around protected DoSplitTablet method.
  Status TEST_SplitTablet(
      const TabletInfoPtr& source_tablet_info,
    const std::vector<docdb::DocKeyHash>& split_hash_codes) override;

  Status TEST_SplitTablet(
      const TabletInfoPtr& source_tablet_info,
      docdb::DocKeyHash split_hash_code) override;

  Status TEST_SplitTablet(
      const TabletId& tablet_id, const std::string& split_encoded_key,
      const std::string& split_partition_key) override;

  Status TEST_IncrementTablePartitionListVersion(const TableId& table_id) override;

  PitrCount pitr_count() const override;

  // Returns the current valid LeaderEpoch.
  // This function should generally be avoided. RPC handlers that require the LeaderEpoch
  // should get the current LeaderEpoch from the leader lock by adding a const ref to LeaderEpoch
  // to their signature. Async work should get the leader epoch by parameter passing from
  // the context that initiated the work.
  // This is present for tests and as an escape hatch.
  LeaderEpoch GetLeaderEpochInternal() const override {
    return LeaderEpoch(leader_ready_term(), pitr_count());
  }

  // Schedule a task to run on the async task thread pool.
  Status ScheduleTask(std::shared_ptr<server::RunnableMonitoredTask> task) override;

  // Time since this peer last became master leader.
  MonoDelta TimeSinceElectedLeader() const;

  Result<std::vector<TableDescription>> CollectTables(
      const google::protobuf::RepeatedPtrField<TableIdentifierPB>& table_identifiers,
      bool add_indexes,
      bool include_parent_colocated_table = false) override;

  Result<std::vector<TableDescription>> CollectTables(
      const google::protobuf::RepeatedPtrField<TableIdentifierPB>& table_identifiers,
      CollectFlags flags,
      std::unordered_set<NamespaceId>* namespaces = nullptr);

  // Collect all tables belonging to a specific namespace by reading the sys_catalog from disk as of
  // a provided hybrid_time.
  Result<std::vector<TableDescription>> CollectTablesAsOfTime(
      const NamespaceId& namespace_id, CollectFlags flags, HybridTime read_time,
      CoarseTimePoint deadline);

  // Returns 'table_replication_info' itself if set. Else looks up placement info for its
  // 'tablespace_id'. If neither is set, returns the cluster level replication info.
  Result<ReplicationInfoPB> GetTableReplicationInfo(
      const ReplicationInfoPB& table_replication_info,
      const TablespaceId& tablespace_id) override;

  ReplicationInfoPB GetTableReplicationInfoWithDefault(const TableInfoPtr& table) const override;

  Result<ReplicationInfoPB> GetTableReplicationInfoNoDefault(
      const TableInfoPtr& table) const override;

  Result<std::optional<TablespaceId>> GetTablespaceForTable(
      const scoped_refptr<TableInfo>& table) const override;

  void CheckTableDeleted(const TableInfoPtr& table, const LeaderEpoch& epoch) override;

  Result<SplitPhase> GetTableSplitPhase(
      const scoped_refptr<const TableInfo>& table) const override;
  Result<SplitPhase> ShouldSplitValidCandidate(
      const TabletInfo& tablet_info, const TabletReplicaDriveInfo& drive_info) const override;

  Status GetAllAffinitizedZones(std::vector<AffinitizedZonesSet>* affinitized_zones) override;
  Result<std::vector<BlacklistSet>> GetAffinitizedZoneSet();
  Result<BlacklistSet> BlacklistSetFromPB(bool leader_blacklist = false) const override;

  Status GetUniverseKeyRegistryFromOtherMastersAsync();

  std::vector<std::string> GetMasterAddresses();
  Result<std::vector<HostPort>> GetMasterAddressHostPorts();

  // Returns true if there is at-least one snapshot schedule on any database/keyspace
  // in the cluster.
  Status CheckIfPitrActive(
    const CheckIfPitrActiveRequestPB* req, CheckIfPitrActiveResponsePB* resp);

  // Get the parent table id for a colocated table. The table parameter must be colocated and
  // not satisfy IsColocationParentTableId.
  Result<TableId> GetParentTableIdForColocatedTable(const scoped_refptr<TableInfo>& table);
  Result<TableId> GetParentTableIdForColocatedTableUnlocked(
      const scoped_refptr<TableInfo>& table) REQUIRES_SHARED(mutex_);

  Result<std::optional<cdc::ConsumerRegistryPB>> GetConsumerRegistry();

  Status SubmitToSysCatalog(std::unique_ptr<tablet::Operation> operation);

  Status ReportYsqlDdlTxnStatus(
      const ReportYsqlDdlTxnStatusRequestPB* req,
      ReportYsqlDdlTxnStatusResponsePB* resp,
      rpc::RpcContext* rpc,
      const LeaderEpoch& epoch);

  Status IsYsqlDdlVerificationDone(
      const IsYsqlDdlVerificationDoneRequestPB* req,
      IsYsqlDdlVerificationDoneResponsePB* resp,
      rpc::RpcContext* rpc,
      const LeaderEpoch& epoch);

  Status RollbackDocdbSchemaToSubtxn(
      const RollbackDocdbSchemaToSubtxnRequestPB* req,
      RollbackDocdbSchemaToSubtxnResponsePB* resp,
      rpc::RpcContext* rpc,
      const LeaderEpoch& epoch);

  Status IsRollbackDocdbSchemaToSubtxnDone(
      const IsRollbackDocdbSchemaToSubtxnDoneRequestPB* req,
      IsRollbackDocdbSchemaToSubtxnDoneResponsePB* resp,
      rpc::RpcContext* rpc,
      const LeaderEpoch& epoch);

  Status GetStatefulServiceLocation(
      const GetStatefulServiceLocationRequestPB* req,
      GetStatefulServiceLocationResponsePB* resp);

  // API to start a snapshot creation.
  Status CreateSnapshot(
      const CreateSnapshotRequestPB* req, CreateSnapshotResponsePB* resp, rpc::RpcContext* rpc,
      const LeaderEpoch& epoch);
  Status DoCreateSnapshot(
      const CreateSnapshotRequestPB* req, CreateSnapshotResponsePB* resp, CoarseTimePoint deadline,
      const LeaderEpoch& epoch) override;

  // API to list all available snapshots.
  Status ListSnapshots(
      const ListSnapshotsRequestPB* req, ListSnapshotsResponsePB* resp);

  Status ListSnapshotsInternal(
      const ListSnapshotsRequestPB* req, ListSnapshotsResponsePB* resp,
      bool skip_missing_tables = false);

  Status ListSnapshotRestorations(
      const ListSnapshotRestorationsRequestPB* req,
      ListSnapshotRestorationsResponsePB* resp) override;

  Result<SnapshotInfoPB> GetSnapshotInfoForClone(const TxnSnapshotId& snapshot_id);

  // Generate the SnapshotInfoPB as of read_time from the provided snapshot schedule, and return
  // the set of tablets that were RUNNING as of read_time but were HIDDEN before the actual snapshot
  // was taken).
  // The SnapshotInfoPB generated by export snapshot as of time should be identical to the
  // SnapshotInfoPB generated by the normal export_snapshot (even ordering of tables/tablets).
  Result<CloneSnapshotInfo>
  GenerateSnapshotInfoFromScheduleForClone(
      const SnapshotScheduleId& snapshot_schedule_id, HybridTime read_time,
      CoarseTimePoint deadline) override;

  struct BackupEntriesAndTabletLimitInfo {
    google::protobuf::RepeatedPtrField<BackupRowEntryPB> backup_entries;
    // List of replication info and the number of tablets we are going to clone for each table.
    // Used for the tablet limits pre-check.
    std::vector<std::pair<ReplicationInfoPB, int>> replication_info_and_num_tablets;
  };
  Result<BackupEntriesAndTabletLimitInfo> GetBackupEntriesAsOfTime(
      const TxnSnapshotId& snapshot_id, const NamespaceId& source_ns_id, HybridTime read_time);

  Status RestoreSnapshot(
      const RestoreSnapshotRequestPB* req, RestoreSnapshotResponsePB* resp, rpc::RpcContext* rpc,
      const LeaderEpoch& epoch);

  // API to delete a snapshot.
  Status DeleteSnapshot(
      const DeleteSnapshotRequestPB* req, DeleteSnapshotResponsePB* resp, rpc::RpcContext* rpc,
      const LeaderEpoch& epoch);

  // API to abort a snapshot restore.
  Status AbortSnapshotRestore(
      const AbortSnapshotRestoreRequestPB* req,
      AbortSnapshotRestoreResponsePB* resp,
      rpc::RpcContext* rpc);

  Status ImportSnapshotMeta(
      const ImportSnapshotMetaRequestPB* req,
      ImportSnapshotMetaResponsePB* resp,
      rpc::RpcContext* rpc,
      const LeaderEpoch& epoch);

  Status CreateSnapshotSchedule(
      const CreateSnapshotScheduleRequestPB* req,
      CreateSnapshotScheduleResponsePB* resp,
      rpc::RpcContext* rpc);

  Status ListSnapshotSchedules(
      const ListSnapshotSchedulesRequestPB* req,
      ListSnapshotSchedulesResponsePB* resp,
      rpc::RpcContext* rpc);

  Status DeleteSnapshotSchedule(
      const DeleteSnapshotScheduleRequestPB* req,
      DeleteSnapshotScheduleResponsePB* resp,
      rpc::RpcContext* rpc);

  Status EditSnapshotSchedule(
      const EditSnapshotScheduleRequestPB* req,
      EditSnapshotScheduleResponsePB* resp,
      rpc::RpcContext* rpc);

  Status RestoreSnapshotSchedule(
      const RestoreSnapshotScheduleRequestPB* req,
      RestoreSnapshotScheduleResponsePB* resp,
      rpc::RpcContext* rpc,
      const LeaderEpoch& epoch);

  // Is encryption at rest enabled for this cluster.
  Status IsEncryptionEnabled(
      const IsEncryptionEnabledRequestPB* req, IsEncryptionEnabledResponsePB* resp);

  // Create a new CDC stream with the specified attributes.
  Status CreateCDCStream(
      const CreateCDCStreamRequestPB* req, CreateCDCStreamResponsePB* resp, rpc::RpcContext* rpc,
      const LeaderEpoch& epoch);

  Status PopulateCDCStateTableWithCDCSDKSnapshotSafeOpIdDetails(
      const scoped_refptr<TableInfo>& table,
      const yb::TabletId& tablet_id,
      const xrepl::StreamId& cdc_sdk_stream_id,
      const yb::OpIdPB& safe_opid,
      const yb::HybridTime& proposed_snapshot_time,
      bool require_history_cutoff,
      UpdateExistingTabletRowOnly update_existing_tablet_row_only,
      std::optional<uint64_t> active_time) override;

  Status PopulateCDCStateTableOnNewTableCreation(
    const scoped_refptr<TableInfo>& table,
    const TabletId& tablet_id,
    const OpId& safe_opid) override;

  Status WaitForSnapshotSafeOpIdToBePopulated(
      const xrepl::StreamId& stream_id,
      const std::vector<TableId>& table_ids,
      CoarseTimePoint deadline) override;

  // Get the Table schema from system catalog table.
  Status GetTableSchemaFromSysCatalog(
      const GetTableSchemaFromSysCatalogRequestPB* req,
      GetTableSchemaFromSysCatalogResponsePB* resp, rpc::RpcContext* rpc);

  // Delete the specified CDCStream.
  Status DeleteCDCStream(
      const DeleteCDCStreamRequestPB* req, DeleteCDCStreamResponsePB* resp, rpc::RpcContext* rpc);

  // Delete the notifications replication slot for a tserver.
  Status DeleteNotificationsReplicationSlot(
      const std::string& tserver_uuid, uint64_t tserver_start_time = 0);

  // List CDC streams (optionally, for a given table).
  Status ListCDCStreams(
      const ListCDCStreamsRequestPB* req, ListCDCStreamsResponsePB* resp) override;

  // Whether there is a CDC stream for a given table.
  Status IsObjectPartOfXRepl(
    const IsObjectPartOfXReplRequestPB* req, IsObjectPartOfXReplResponsePB* resp) override;

  // Whether there is a CDC stream for a given namespace (database).
  Status IsNamespacePartOfCDCSDK(
    const IsNamespacePartOfCDCSDKRequestPB* req,
    IsNamespacePartOfCDCSDKResponsePB* resp) override;

  // Fetch CDC stream info corresponding to a db stream id
  Status GetCDCDBStreamInfo(
      const GetCDCDBStreamInfoRequestPB* req, GetCDCDBStreamInfoResponsePB* resp) override;

  // Get CDC stream.
  Status GetCDCStream(
      const GetCDCStreamRequestPB* req, GetCDCStreamResponsePB* resp, rpc::RpcContext* rpc);

  // Update a CDC stream.
  Status UpdateCDCStream(
      const UpdateCDCStreamRequestPB* req, UpdateCDCStreamResponsePB* resp, rpc::RpcContext* rpc);

  // This is used to backfill legacy gRPC streams (having no slot_name and plugin_name) which were
  // created before promotion of FLAGS_cdc_pg_create_grpc_stream. Such streams are given a slot
  // name, plugin name, and logical replication stream's analogous slot entry in cdc_state table.
  Status BackfillLegacyGrpcStreams(const LeaderEpoch& epoch);

  // Backfills the plugin name (to yboutput) for internal LISTEN/NOTIFY notifications streams that
  // were created with an empty plugin name.
  Status BackfillNotificationsStreamsPluginName(const LeaderEpoch& epoch);

  // Converts paused pub-refresh slots to implicit slots and marks the other pub-refresh slots
  // unusable. Then adds the catalog tables used to decode transactional DDL to implicit slots
  // created without them.
  Status PrepareReplicationSlotsForTransactionalDDL(
      const PrepareReplicationSlotsForTransactionalDDLRequestPB* req,
      PrepareReplicationSlotsForTransactionalDDLResponsePB* resp, rpc::RpcContext* rpc)
      EXCLUDES(mutex_);

  Status DisableDynamicTableAdditionOnCDCSDKStream(
      const DisableDynamicTableAdditionOnCDCSDKStreamRequestPB* req,
      DisableDynamicTableAdditionOnCDCSDKStreamResponsePB* resp, rpc::RpcContext* rpc);

  Status RemoveUserTableFromCDCSDKStream(
      const RemoveUserTableFromCDCSDKStreamRequestPB* req,
      RemoveUserTableFromCDCSDKStreamResponsePB* resp, rpc::RpcContext* rpc);

  Status ValidateAndSyncCDCStateEntriesForCDCSDKStream(
      const ValidateAndSyncCDCStateEntriesForCDCSDKStreamRequestPB* req,
      ValidateAndSyncCDCStateEntriesForCDCSDKStreamResponsePB* resp, rpc::RpcContext* rpc);

  Status CleanupStaleCDCStreams(
      const CleanupStaleCDCStreamsRequestPB* req,
      CleanupStaleCDCStreamsResponsePB* resp,
      rpc::RpcContext* rpc);

  Status RemoveTablesFromCDCSDKStream(
      const RemoveTablesFromCDCSDKStreamRequestPB* req,
      RemoveTablesFromCDCSDKStreamResponsePB* resp, rpc::RpcContext* rpc);

  Status SetReplicationSlotCatalogBarrier(
      const SetReplicationSlotCatalogBarrierRequestPB* req,
      SetReplicationSlotCatalogBarrierResponsePB* resp, rpc::RpcContext* rpc);

  Status PauseReplicationSlot(
      const PauseReplicationSlotRequestPB* req, PauseReplicationSlotResponsePB* resp,
      rpc::RpcContext* rpc);

  Status ReleaseReplicationSlot(
      const ReleaseReplicationSlotRequestPB* req, ReleaseReplicationSlotResponsePB* resp,
      rpc::RpcContext* rpc);

  // Records an ALTER PUBLICATION ... ADD / DROP / SET TABLE for the CDCSDK streams bound to that
  // publication. Issued by a PG backend while the DDL is still uncommitted. The added tables are
  // set up in those streams right away; the dropped tables are acted on only once the DDL commits
  // (see ResolvePublicationDdlState). A non-OK return aborts the DDL.
  Status AlterPublicationModifyTables(
      const AlterPublicationModifyTablesRequestPB* req,
      AlterPublicationModifyTablesResponsePB* resp, rpc::RpcContext* rpc,
      const LeaderEpoch& epoch);

  // Query if Bootstrapping is required for a CDC stream (e.g. Are we missing logs).
  Status IsBootstrapRequired(
      const IsBootstrapRequiredRequestPB* req,
      IsBootstrapRequiredResponsePB* resp,
      rpc::RpcContext* rpc);

  // Get metadata required to decode UDTs in CDCSDK.
  Status GetUDTypeMetadata(
      const GetUDTypeMetadataRequestPB* req, GetUDTypeMetadataResponsePB* resp,
      rpc::RpcContext* rpc);

  Status ChangeXClusterRole(
      const ChangeXClusterRoleRequestPB* req,
      ChangeXClusterRoleResponsePB* resp,
      rpc::RpcContext* rpc);

  Status BootstrapProducer(
      const master::BootstrapProducerRequestPB* req, master::BootstrapProducerResponsePB* resp,
      rpc::RpcContext* rpc);

  // Get Universe Replication.
  Status GetUniverseReplication(
      const GetUniverseReplicationRequestPB* req,
      GetUniverseReplicationResponsePB* resp,
      rpc::RpcContext* rpc);

  scoped_refptr<UniverseReplicationInfo> GetUniverseReplication(
      const xcluster::ReplicationGroupId& replication_group_id);

  std::vector<scoped_refptr<UniverseReplicationInfo>> GetAllUniverseReplications() const;

  // On a producer side split, creates new pollers on the consumer for the new tablet children.
  Status UpdateConsumerOnProducerSplit(
      const UpdateConsumerOnProducerSplitRequestPB* req,
      UpdateConsumerOnProducerSplitResponsePB* resp,
      rpc::RpcContext* rpc);

  // On a producer side metadata change, halts replication until Consumer applies the Meta change.
  Status UpdateConsumerOnProducerMetadata(
      const UpdateConsumerOnProducerMetadataRequestPB* req,
      UpdateConsumerOnProducerMetadataResponsePB* resp, rpc::RpcContext* rpc);

  // If check_min_consumer_schema_version istrue, will also validate that the provided consumer
  // schema version is >= to the minimum consumer schema version in the mapping (to ensure it hasn't
  // been GC-ed).
  Status DoUpdateConsumerOnProducerMetadata(
      const xcluster::ReplicationGroupId& replication_group_id, const xrepl::StreamId& stream_id,
      SchemaVersion producer_schema_version, SchemaVersion consumer_schema_version,
      ColocationId colocation_id, bool check_min_consumer_schema_version,
      UpdateConsumerOnProducerMetadataResponsePB* resp);

  // Store packing schemas for upcoming colocated tables on an xCluster automatic mode target,
  // since their rows are replicated before the corresponding table is created.
  Status InsertHistoricalColocatedSchemaPacking(
      const xcluster::ReplicationGroupId& replication_group_id, const TablegroupId& tablegroup_id,
      const ColocationId colocation_id,
      const std::function<Status(UniverseReplicationInfo&)>& add_historical_schema_fn);

  // Wait for replication to drain on CDC streams.
  using StreamTabletIdPair = std::pair<xrepl::StreamId, TabletId>;
  using StreamTabletIdHash = boost::hash<StreamTabletIdPair>;
  Status WaitForReplicationDrain(
      const WaitForReplicationDrainRequestPB* req,
      WaitForReplicationDrainResponsePB* resp,
      rpc::RpcContext* rpc);

  std::vector<SysUniverseReplicationEntryPB> GetAllXClusterUniverseReplicationInfos();

  using TableStreamIdsMap = std::unordered_map<TableId, std::list<CDCStreamInfoPtr>>;

  // Returns true if the CDC bg thread would add 'table' to 'stream_info'. For a stream bound to a
  // publication with a table list, a caller that tests many tables against it passes
  // 'stream_pg_table_oids' so it is built once; otherwise it is null.
  bool CanUnprocessedTableBePartOfCDCSDKStream(
      const CDCStreamInfoPtr& stream_info, const TableInfoPtr& table,
      const std::unordered_set<uint32_t>* stream_pg_table_oids) const
      REQUIRES_SHARED(mutex_);

  // Find all CDCSDK streams which do not have metadata for the newly added tables.
  Status FindCDCSDKStreamsForAddedTables(TableStreamIdsMap* table_to_unprocessed_streams_map);

  Status CleanUpAbortedPublicationDdlStates(const LeaderEpoch& epoch)
      EXCLUDES(ddl_txn_verifier_mutex_);

  // Run by the CDC background task, once per
  // cdcsdk_publication_dropped_tables_cleanup_interval_secs. Cleans up the tables dropped from a
  // publication from the replication slots bound to it.
  Status CleanUpPublicationDroppedTables(const LeaderEpoch& epoch) EXCLUDES(mutex_);

  // Find all CDCSDK streams that contain non eligible tables like indexes, mat views etc. in
  // their metadata.
  Status FindCDCSDKStreamsForNonEligibleTables(
      TableStreamIdsMap* non_eligible_tables_to_streams_map);

  // Returns true if the table is eligible for CDCSDK streams. 'allow_tables_without_primary_key' is
  // used only when 'check_schema' is sent as 'true'.
  bool IsTableEligibleForCDCSDKStream(
      const TableInfoPtr& table_info, const TableInfo::ReadLock& lock, bool check_schema,
      const bool allow_tables_without_primary_key,
      const bool allow_cdc_used_syscatalog_tables) const;

  // Returns true if the table is created internally by a YugabyteDB feature/extension (e.g.
  // xCluster DDL replication) and must be excluded from CDCSDK streams. Such tables look like
  // ordinary user PG tables but exist solely to drive those features, so they should never be
  // streamed. When a new feature/extension introduces a table that CDCSDK must exclude, add a
  // check for it here and in yb_is_internal_table_to_be_excluded_from_cdc() in pg_publication.c,
  // which keeps the table out of every logical replication slot's table list.
  bool IsInternalTableToBeExcludedFromCDCSDKStream(const TableInfo::ReadLock& lock) const;

  // Returns true if the given CDCSDK stream is an internal LISTEN/NOTIFY notifications stream.
  bool IsNotificationSlotStream(const CDCStreamInfo& stream) const REQUIRES_SHARED(mutex_);

  // Returns true if the given CDCSDK stream is a logical replication stream.
  bool IsCdcLogicalReplicationStream(const CDCStreamInfo& stream) const REQUIRES_SHARED(mutex_);

  // Returns true if the given CDCSDK stream resolves per-table record types through the replica
  // identity map instead of the record_type option. Logical replication streams and PG-syntax
  // gRPC streams (with yb_grpc plugin) are such streams.
  bool StreamRequiresReplicaIdentityMap(const CDCStreamInfo& stream) const REQUIRES_SHARED(mutex_);

  // This method compares all tables in the namespace to all the tables added to a CDCSDK stream,
  // to find tables which are not yet processed by the CDCSDK streams.
  void FindAllTablesMissingInCDCSDKStream(
      const xrepl::StreamId& stream_id,
      const google::protobuf::RepeatedPtrField<std::string>& table_ids,
      const std::vector<TableInfoPtr>& eligible_tables_info,
      const google::protobuf::RepeatedPtrField<std::string>& unqualified_table_ids)
      REQUIRES(mutex_);

  // Returns the PG table oids of the given tables of a CDCSDK stream.
  std::unordered_set<uint32_t> GetPgTableOidsOfCDCSDKStreamTables(
      const google::protobuf::RepeatedPtrField<std::string>& table_ids) const
      REQUIRES_SHARED(mutex_);

  // Whether 'table', created after the CDCSDK stream, can be added to the stream: a regular stream
  // and one bound to a FOR ALL TABLES publication take every new table, while a stream bound to a
  // publication with a table list takes it only if it is a rewrite of one of its tables.
  // 'stream_pg_table_oids', if given, is GetPgTableOidsOfCDCSDKStreamTables of the stream's tables,
  // so a caller testing many tables builds it once; otherwise it is computed here when needed.
  bool CDCSDKStreamTakesNewTable(
      const CDCStreamInfo& stream, const TableInfo& table,
      const std::unordered_set<uint32_t>* stream_pg_table_oids = nullptr) const
      REQUIRES_SHARED(mutex_);

  // Whether 'table' is a rewrite of one of the tables of a CDCSDK stream, whose tables have the PG
  // table oids 'stream_pg_table_oids'. A rewrite gives the PG table a new DocDB table with the same
  // PG table oid, so sharing a PG table oid with a stream table is what identifies one.
  static bool IsRewriteOfStreamTable(
      const std::unordered_set<uint32_t>& stream_pg_table_oids, const TableInfo& table);

  // This method compares all tables in the namespace eligible for a CDCSDK stream to all the tables
  // added to a CDCSDK stream, to find indexes / mat views that are part of the CDCSDK streams.
  void FindAllNonEligibleTablesInCDCSDKStream(
      const xrepl::StreamId& stream_id,
      const google::protobuf::RepeatedPtrField<std::string>& table_ids,
      const std::vector<TableInfoPtr>& eligible_tables_info) REQUIRES(mutex_);

  // This method finds the intersection of tables between the qualified & unqualified table list of
  // a stream to find unprocessed unqualified tables that needs to be removed from the stream. For a
  // stream bound to a publication, every table in the unqualified list is unprocessed.
  void FindAllUnproccesedUnqualifiedTablesInCDCSDKStream(
      const xrepl::StreamId& stream_id,
      const google::protobuf::RepeatedPtrField<std::string>& qualified_table_ids,
      const google::protobuf::RepeatedPtrField<std::string>& unqualified_table_ids,
      const std::vector<TableInfoPtr>& eligible_tables_info, bool is_publications_bound_stream);

  Status ValidateCDCSDKRequestProperties(
      const CreateCDCStreamRequestPB& req, const std::string& source_type_option_value,
      const std::string& record_type_option_value, const std::string& id_type_option_value);

  Status RollbackFailedCreateCDCSDKStream(
      CDCSDKStreamCreationState cdcsdk_stream_creation_state, const CDCStreamInfoPtr& stream);

  // Process the newly created tables that are relevant to existing CDCSDK streams.
  Status ProcessNewTablesForCDCSDKStreams(
      const TableStreamIdsMap& table_to_unprocessed_streams_map, const LeaderEpoch& epoch);

  // Process the removal of tables from CDCSDK streams. This function is common for removal of
  // non-eligible tables as well as unprocessed unqualified tables from a CDC stream.
  Status ProcessTablesToBeRemovedFromCDCSDKStreams(
      const TableStreamIdsMap& unprocessed_tables_to_streams_map, bool non_eligible_table_cleanup,
      const LeaderEpoch& epoch);

  // Process the deletion of entries for ineligible tables from cdc_state table.
  Status ProcessTablesToBeDeletedFromCDCStateTable(
      const TableStreamIdsMap& ineligible_tables_to_streams_map, const LeaderEpoch& epoch);

  Status AddTableForRemovalFromCDCSDKStream(
      const std::unordered_set<TableId>& table_ids, const CDCStreamInfoPtr& stream);

  Status AddTableForDeletionFromCDCStateTable(
      const std::unordered_set<TableId>& table_ids, const CDCStreamInfoPtr& stream);

  Status ValidateStreamForTableRemoval(const CDCStreamInfoPtr& stream);

  Status ValidateTableForRemovalFromCDCSDKStream(
      const scoped_refptr<TableInfo>& table, bool check_for_ineligibility,
      bool allow_tables_without_primary_key = false, bool allow_cdc_used_syscatalog_tables = false);

  // Validate the streams in 'cdcsdk_unprocessed_unqualified_tables_to_streams_' for table removal
  // and get the StreamInfo.
  Status FindCDCSDKStreamsForUnprocessedUnqualifiedTables(
      TableStreamIdsMap* tables_to_be_removed_streams_map);

  // Gets the ineligible qualified tables and associated streams from
  // 'cdcsdk_ineligible_tables_to_streams_' and returns them in the provided map.
  Status FindCDCSDKStreamsForIneligibleTables(TableStreamIdsMap* ineligible_tables_to_streams_map);

  void RemoveStreamsFromUnprocessedRemovedTableMap(
      const TableId& table_id, const std::unordered_set<xrepl::StreamId>& stream_ids);

  void RemoveStreamsFromIneligibleTableMap(
      const TableId& table_id, const std::unordered_set<xrepl::StreamId>& stream_ids);

  // Find all the CDC streams that have been marked as provided state.
  // If is_cdcsdk_stream is specified, filters to only CDCSDK (true) or xCluster (false) streams.
  Result<std::vector<CDCStreamInfoPtr>> FindXReplStreamsMarkedForDeletion(
      SysCDCStreamEntryPB::State deletion_state,
      std::optional<bool> is_cdcsdk_stream = std::nullopt);

  Status CleanUpDeletedCDCSDKStreams(const LeaderEpoch& epoch);

  Status CleanUpDeletedXClusterStreams(const LeaderEpoch& epoch);

  Status CleanUpDeletedXReplStreams(
      const LeaderEpoch& epoch, std::vector<CDCStreamInfoPtr> streams);

  Status GetValidTabletsAndDroppedTablesForStream(
      const CDCStreamInfoPtr stream, std::set<TabletId>* tablets_with_streams,
      std::set<TableId>* dropped_tables);

  Status GetDroppedTablesFromCDCSDKStream(
      const std::unordered_set<TableId>& table_ids, std::set<TabletId>* tablets_with_streams,
      std::set<TableId>* dropped_tables);

  Status GetTabletsForNonDroppedTables(
      const std::unordered_set<TableId>& table_ids, const std::set<TableId>& dropped_tables,
      std::set<TabletId>* tablets_with_streams);

  // Delete specified CDC streams metadata.
  Status CleanUpCDCSDKStreamsMetadata(const LeaderEpoch& epoch) EXCLUDES(mutex_);

  Result<PrepareSlotForTxnDdlResult> PrepareStreamForTransactionalDDL(
      const CDCStreamInfoPtr& stream) EXCLUDES(mutex_);

  Result<CDCStreamInfoPtr> GetPubRefreshStream(const std::string& slot_name) EXCLUDES(mutex_);
  Result<bool> HasSysCatalogRetentionBarrier(const CDCStreamInfo& stream) EXCLUDES(mutex_);
  Status ClearImplicitConversionState(const CDCStreamInfoPtr& stream) EXCLUDES(mutex_);
  // Requires cdcsdk_sys_catalog_barrier_mutex_.
  Status ReleaseSysCatalogRetentionBarriersIfUnused(const xrepl::StreamId& stream_id)
      EXCLUDES(mutex_);

  // Returns CDCSDK streams that need metadata cleanup. This includes streams with non-empty
  // dropped_table_id list and, when FLAGS_cdcsdk_use_dropped_table_list_for_cleanup is false,
  // streams in DELETING_METADATA state. When the flag is true, streams in DELETING_METADATA state
  // are transitioned to ACTIVE after populating their dropped_table_id list with the identified
  // dropped tables.
  Result<std::vector<CDCStreamInfoPtr>> GetCDCSDKStreamsToCleanMetadata() EXCLUDES(mutex_);

  using StreamTablesMap = std::map<xrepl::StreamId, std::set<TableId>>;

  Result<CDCStreamInfoPtr> GetXReplStreamInfo(const xrepl::StreamId& stream_id) EXCLUDES(mutex_);

  Status CleanupCDCSDKDroppedTablesFromStreamInfo(
      const LeaderEpoch& epoch,
      const StreamTablesMap& drop_stream_tablelist) EXCLUDES(mutex_);

  Status CleanupXReplStreamFromMaps(CDCStreamInfoPtr stream) REQUIRES(mutex_);

  Status UpdateCDCStreams(
      const std::vector<xrepl::StreamId>& stream_ids,
      const std::vector<yb::master::SysCDCStreamEntryPB>& update_entries);

  Result<size_t> GetNumLiveTServersForActiveCluster() override;

  Status ClearFailedUniverse(const LeaderEpoch& epoch);

  void SetCDCServiceEnabled();

  void PrepareRestore(const TxnSnapshotRestorationId& restoration_id) override;

  // Fails in-flight sys catalog work and rejects new RPCs ahead of the RESTORE_SYS_CATALOG op for
  // restoration_id. Must be called before the op is submitted, not on apply.
  void FenceSysCatalogForRestore(const TxnSnapshotRestorationId& restoration_id);

  // Drops the fence for restoration_id unless its op was applied on this node.
  // Must be called once the op has completed or failed to submit.
  void UnfenceSysCatalogForRestore(const TxnSnapshotRestorationId& restoration_id);

  void RunXReplBgTasks(const LeaderEpoch& epoch);

  Status SetUniverseUuidIfNeeded(const LeaderEpoch& epoch);

  void StartXReplParentTabletDeletionTaskIfStopped();

  void ScheduleXReplParentTabletDeletionTask();

  Result<scoped_refptr<TableInfo>> GetTableById(const TableId& table_id) const override;

  void AddPendingBackFill(const TableId& id) override {
    std::lock_guard lock(backfill_mutex_);
    pending_backfill_tables_.emplace(id);
  }

  void WriteTableToSysCatalog(const TableId& table_id);

  void WriteTabletToSysCatalog(const TabletId& tablet_id);

  Status UpdateLastFullCompactionRequestTime(
      const TableId& table_id, const LeaderEpoch& epoch) override;

  Status GetCompactionStatus(
      const GetCompactionStatusRequestPB* req, GetCompactionStatusResponsePB* resp) override;

  docdb::HistoryCutoff AllowedHistoryCutoffProvider(tablet::RaftGroupMetadata* metadata);

  // Publishes the cluster-wide ysql catalog history retention pin, aggregated by this leader from
  // tserver heartbeats, to the sys catalog. Master followers get no heartbeats, so this row is how
  // they learn which catalog history a live transaction can still read. Expected to be called
  // periodically; writes only when the pin has changed.
  Status PersistYsqlHistoryRetentionPin(const LeaderEpoch& epoch);

  // Reloads the pin published by the master leader. Needed on masters that are not the leader,
  // since they never run the catalog loaders.
  Status RefreshYsqlHistoryRetentionPin();

  // The pin published by the master leader, or an invalid HybridTime if nothing is pinned. This is
  // the raw pin: callers apply db_history_retention_pin_max_txn_age_sec themselves, so that a pin
  // whose publisher is gone still ages out.
  HybridTime GetPublishedYsqlHistoryRetentionPin() const;

  Result<std::optional<ReplicationInfoPB>> GetTablespaceReplicationInfoWithRetry(
      const TablespaceId& tablespace_id);

  // Promote the table from a PREPARING state to a RUNNING state, and persist in sys_catalog.
  Status PromoteTableToRunningState(TableInfoPtr table_info, const LeaderEpoch& epoch) override;

  std::unordered_set<xrepl::StreamId> GetAllXReplStreamIds() const EXCLUDES(mutex_);

  std::shared_ptr<ClusterConfigInfo> ClusterConfig() const;

  auto GetTasksTracker() { return tasks_tracker_; }

  void MarkUniverseForCleanup(const xcluster::ReplicationGroupId& replication_group_id)
      EXCLUDES(mutex_);

  Status CreateCdcStateTableIfNotFound(const LeaderEpoch& epoch) EXCLUDES(mutex_);

  // Create new XRepl streams, start their mutations in StreamId order and add them to
  // cdc_stream_map_. The streams are returned in StreamId order.
  // Caller is responsible for writing the streams to sys_catalog followed by CommitMutation.
  // or calling ReleaseAbandonedXReplStream to release the unused streams.
  std::vector<scoped_refptr<CDCStreamInfo>> InitNewXReplStreams(size_t count) EXCLUDES(mutex_);
  void ReleaseAbandonedXReplStream(const xrepl::StreamId& stream_id) EXCLUDES(mutex_);

  Status BackfillMetadataForXRepl(const TableInfoPtr& table_info, const LeaderEpoch& epoch);

  Result<TabletInfoPtr> GetTabletInfo(TabletIdView tablet_id) const override EXCLUDES(mutex_);

  // Gets the tablet info for each tablet id, or nullptr if the tablet was not found.
  TabletInfos GetTabletInfos(const std::vector<TabletId>& ids) override;

  // Returns the split parents of table_id in deleted_split_parents_. Used by the master UI to list
  // split parents no longer in memory.
  std::vector<std::pair<TabletId, DeletedSplitParent>> GetDeletedSplitParents(
      const TableId& table_id) const EXCLUDES(mutex_);

  bool IsColocatedNamespace(const NamespaceId& ns_id) const EXCLUDES(mutex_);

  // Gets the set of table IDs that belong to the sys.catalog tablet.
  std::unordered_set<TableId> GetSysCatalogTableIds() EXCLUDES(mutex_);

  // Mark specified CDC streams as DELETING/DELETING_METADATA so they can be removed later.
  // CDCSDK cleanup runs on the CDC bg thread; xCluster cleanup stays on the catalog manager loop.
  Status DropXReplStreams(
      std::vector<CDCStreamInfoPtr>& streams, SysCDCStreamEntryPB::State delete_state);

  std::optional<UniverseUuid> GetUniverseUuidIfExists() const;

  // Calculate the total number of replicas which are being handled by servers in state.
  int64_t GetNumRelevantReplicas(const BlacklistPB& state, bool leaders_only);

  std::shared_ptr<YsqlTablespaceManager> GetTablespaceManager() const;

  Result<std::map<std::string, KeyRange>> GetTableKeyRanges(const TableId& table_id);

  Result<SchemaVersion> GetTableSchemaVersion(const TableId& table_id);

  Result<TablegroupId> GetTablegroupId(const TableId& table_id) EXCLUDES(mutex_);

  void InsertNewUniverseReplication(UniverseReplicationInfo& replication_group) EXCLUDES(mutex_);

  void MarkReplicationBootstrapForCleanup(const xcluster::ReplicationGroupId& replication_group_id)
      EXCLUDES(mutex_);

  // Will return nullptr if not found.
  scoped_refptr<UniverseReplicationBootstrapInfo> GetUniverseReplicationBootstrap(
      const xcluster::ReplicationGroupId& replication_group_id) EXCLUDES(mutex_);

  void InsertNewUniverseReplicationInfoBootstrapInfo(
      UniverseReplicationBootstrapInfo& bootstrap_info) EXCLUDES(mutex_);

  void RemoveUniverseReplicationFromMap(const xcluster::ReplicationGroupId& replication_group_id)
      EXCLUDES(mutex_);

  Status DoImportSnapshotMeta(
      const SnapshotInfoPB& snapshot_pb, const LeaderEpoch& epoch,
      const std::optional<std::string>& clone_target_namespace_name, NamespaceMap* namespace_map,
      UDTypeMap* type_map, ExternalTableSnapshotDataMap* tables_data,
      CoarseTimePoint deadline) override;

  Status CreateTransactionAwareSnapshot(
      const CreateSnapshotRequestPB& req, CreateSnapshotResponsePB* resp, CoarseTimePoint deadline);

  InitialSysCatalogSnapshotWriter& AllocateAndGetInitialSysCatalogSnapshotWriter();

  Result<std::vector<SysCatalogEntryDumpPB>> FetchFromSysCatalog(
      SysRowEntryType type, const std::string& item_id_filter);

  Status WriteToSysCatalog(
      SysRowEntryType type, const std::string& item_id, const std::string& debug_string,
      QLWriteRequestPB_QLStmtType op_type);

  Result<TSDescriptorPtr> GetClosestLiveTserver(bool* local_ts = nullptr) const override;

  Result<TSDescriptorPtr> LookupTSByUUID(const TabletServerId& tserver_uuid);

  rpc::Scheduler& Scheduler() override;

  // Submit a task to run on the background thread pool.
  Status SubmitBackgroundTask(const std::function<void()>& func);


  // Below functions are temporarily made public until they can be moved into YsqlManager.

  // Helper function to refresh the tablespace info.
  Status DoRefreshTablespaceInfo(const LeaderEpoch& epoch);

  // Writes the observed tablespace of a capped number of tables whose persisted value differs into
  // their SysTablesEntryPB. Only tables present in the map are touched: a table absent from it may
  // be HIDDEN, and its last known tablespace is exactly the value that must not be cleared.
  Status PersistTablespaceIds(
      const TableToTablespaceIdMap& table_to_tablespace_map, const LeaderEpoch& epoch);


  // Refresh the in-memory map for YSQL pg_yb_catalog_version table. Concurrent refreshes and
  // resets are not serialized against each other: ordering is settled by
  // PgCatalogVersionsCache::Install(), which drops a snapshot older than what is already cached,
  // or one read before a reset.
  // Returns true on success, false on failure (cache is left intact on failure).
  bool RefreshPgCatalogVersionCache();

  // The heartbeat catalog versions cache. Its ordering, reset and messages rules are documented
  // on the class; callers use it directly rather than through forwards here.
  PgCatalogVersionsCache& pg_catalog_versions_cache() { return pg_catalog_versions_cache_; }

  Status GetYsqlYbSystemTableInfo(
      const GetYsqlYbSystemTableInfoRequestPB* req, GetYsqlYbSystemTableInfoResponsePB* resp,
      rpc::RpcContext* rpc);

  void IncrementBackfillAborted();

 protected:
  // TODO Get rid of these friend classes and introduce formal interface.
  friend class TableLoader;
  friend class TabletLoader;
  friend class NamespaceLoader;
  friend class UDTypeLoader;
  friend class ClusterConfigLoader;
  friend class RoleLoader;
  friend class RedisConfigLoader;
  friend class SysConfigLoader;
  friend class ::yb::master::ScopedLeaderSharedLock;
  friend class PermissionsManager;
  friend class MultiStageAlterTable;
  friend class BackfillTable;
  friend class BackfillTablet;
  friend class OnlineSchemaChangeController;
  friend class YsqlBackendsManager;
  friend class BackendsCatalogVersionJob;
  friend class AddTableToXClusterTargetTask;
  friend class VerifyDdlTransactionTask;
  friend class ObjectLockLoader;
  friend class CdcsdkPublicationDdlStateLoader;

  FRIEND_TEST(yb::MasterPartitionedTest, VerifyOldLeaderStepsDown);
  FRIEND_TEST(TestCatalogManager, PlaceReplicasWithoutPlacementBlocks);
  FRIEND_TEST(TestCatalogManager, PlaceReplicasPerBlockMinimums);
  FRIEND_TEST(TestCatalogManager, PlaceReplicasBlockMaximumCapsLeftovers);
  FRIEND_TEST(TestCatalogManager, PlaceReadReplicas);
  FRIEND_TEST(TestCatalogManager, PlaceReplicasExcludesOtherPlacementUuids);
  FRIEND_TEST(TestCatalogManager, PlaceReplicasBlockWithTooFewTservers);
  FRIEND_TEST(TestCatalogManager, PlaceReplicasOverlappingBlocksFail);
  FRIEND_TEST(MasterTestXRepl, TestXReplBgTasksRunDuringSharedLockHold);

  // Called by SysCatalog::SysCatalogStateChanged when this node
  // becomes the leader of a consensus configuration.
  //
  // Executes LoadSysCatalogDataTask below and marks the current time as time since leader.
  Status ElectedAsLeaderCb();

  // Loops and sleeps until one of the following conditions occurs:
  // 1. The current node is the leader master in the current term
  //    and at least one op from the current term is committed. Returns OK.
  // 2. The current node is not the leader master.
  //    Returns IllegalState.
  // 3. The provided timeout expires. Returns TimedOut.
  //
  // This method is intended to ensure that all operations replicated by
  // previous masters are committed and visible to the local node before
  // reading that data, to ensure consistency across failovers.
  Status WaitUntilCaughtUpAsLeader(const MonoDelta& timeout) override;

  // This method is submitted to 'leader_initialization_pool_' by
  // ElectedAsLeaderCb above. It:
  // 1) Acquired 'mutex_'
  // 2) Runs the various Visitors defined below
  // 3) Releases 'mutex_' and, if successful, sets 'leader_ready_term_' to the loaded term
  //    while still holding leader_mutex_ exclusively.
  void LoadSysCatalogDataTask();

  // This method checks that resource such as keyspace is available for GrantRevokePermission
  // request.
  // Since this method takes lock on mutex_, it is separated out of permissions manager
  // so that the thread safety relationship between the two managers is easy to reason about.
  Status CheckResource(const GrantRevokePermissionRequestPB* req,
                       GrantRevokePermissionResponsePB* resp);

  // Generated the default entry for the cluster config, that is written into sys_catalog on very
  // first leader election of the cluster.
  //
  // Sets the version field of the SysClusterConfigEntryPB to 0.
  Status PrepareDefaultClusterConfig(int64_t term) REQUIRES(mutex_);

  // Sets up various system configs.
  Status PrepareDefaultSysConfig(int64_t term) REQUIRES(mutex_);

  Status PrepareDefaultNamespaces(int64_t term) REQUIRES(mutex_);

  Status PrepareSystemTables(const LeaderEpoch& epoch) REQUIRES(mutex_);

  Status PrepareSysCatalogTable(const LeaderEpoch& epoch) REQUIRES(mutex_);

  template <class T>
  Status PrepareSystemTableTemplate(const TableName& table_name,
                                    const NamespaceName& namespace_name,
                                    const NamespaceId& namespace_id,
                                    const LeaderEpoch& epoch) REQUIRES(mutex_);

  Status PrepareSystemTable(const TableName& table_name,
                            const NamespaceName& namespace_name,
                            const NamespaceId& namespace_id,
                            const Schema& schema,
                            const LeaderEpoch& epoch,
                            YQLVirtualTable* vtable) REQUIRES(mutex_);

  Status PrepareNamespace(YQLDatabase db_type,
                          const NamespaceName& name,
                          const NamespaceId& id,
                          int64_t term) REQUIRES(mutex_);

  void ProcessPendingNamespace(const NamespaceId& id,
                               const std::vector<TableInfoPtr>& template_tables,
                               const TransactionMetadata& txn,
                               const LeaderEpoch& epoch);

  // Called when transaction associated with NS create finishes. Verifies postgres layer present.
  void ScheduleVerifyNamespacePgLayer(TransactionMetadata txn,
      scoped_refptr<NamespaceInfo> ns, const LeaderEpoch& epoch);

  Status VerifyNamespacePgLayer(scoped_refptr<NamespaceInfo> ns,
                                TransactionId txn_id,
                                Result<bool> exists,
                                const LeaderEpoch& epoch);

  Status ConsensusStateToTabletLocations(const consensus::ConsensusStatePB& cstate,
                                         TabletLocationsPB* locs_pb);

  // Creates the table and associated tablet objects in-memory and updates the appropriate
  // catalog manager maps.
  Status CreateTableInMemory(const CreateTableRequestPB& req,
                             const Schema& schema,
                             const dockv::PartitionSchema& partition_schema,
                             const NamespaceId& namespace_id,
                             const NamespaceName& namespace_name,
                             const std::vector<dockv::Partition>& partitions,
                             bool colocated,
                             IsSystemObject system_table,
                             IndexInfoPB* index_info,
                             TabletInfos* tablets,
                             CreateTableResponsePB* resp,
                             TableInfoPtr* table,
                             TableInfoWithWriteLock* indexed_table) REQUIRES(mutex_);

  Result<TabletInfos> CreateTabletsFromTable(
      const std::vector<dockv::Partition>& partitions,
      const TableInfoPtr& table,
      SysTabletsEntryPB::State state = SysTabletsEntryPB::PREPARING) REQUIRES(mutex_);

  // Check that local host is present in master addresses for normal master process start.
  // On error, it could imply that master_addresses is incorrectly set for shell master startup
  // or that this master host info was missed in the master addresses and it should be
  // participating in the very first quorum setup.
  Status CheckLocalHostInMasterAddresses();

  // Helper for initializing 'sys_catalog_'. After calling this
  // method, the caller should call WaitUntilRunning() on sys_catalog_
  // WITHOUT holding 'lock_' to wait for consensus to start for
  // sys_catalog_.
  //
  // This method is thread-safe.
  Status InitSysCatalogAsync();

  // Helper for creating the initial TableInfo state
  // Leaves the table "write locked" with the new info in the
  // "dirty" state field.
  scoped_refptr<TableInfo> CreateTableInfo(const CreateTableRequestPB& req,
                                           const Schema& schema,
                                           const dockv::PartitionSchema& partition_schema,
                                           const NamespaceId& namespace_id,
                                           const NamespaceName& namespace_name,
                                           bool colocated,
                                           IndexInfoPB* index_info,
                                           TableInfoWithWriteLock* indexed_table) REQUIRES(mutex_);

  // Remove the specified entries from the protobuf field table_ids of a TabletInfo.
  Status RemoveTableIdsFromTabletInfo(
      TabletInfoPtr tablet_info, const std::unordered_set<TableId>& tables_to_remove,
      const LeaderEpoch& epoch);

  // Add index info to the uncommitted metadata of the indexed table. The caller must hold the
  // write lock on the indexed table, persist it in the same sys catalog write as the index table,
  // and afterwards commit the lock and send the alter table request.
  Status PrepareAddIndexInfoToTable(TableInfoWithWriteLock& indexed_table,
                                    const IndexInfoPB& index_info,
                                    CreateTableResponsePB* resp);

  // Write a new table, its tablets and, for an index, the indexed table that references it to the
  // sys catalog in a single operation. The caller commits the in-memory state of the table, its
  // tablets and the indexed table if this succeeds, and aborts the creation of the table if this
  // returns an error.
  Status PersistNewTable(
      const CreateTableRequestPB& req, const TableInfoPtr& table, const TabletInfos& tablets,
      TableInfoWithWriteLock& indexed_table, IndexInfoPB* index_info, bool index_backfill_enabled,
      bool is_pg_table, const LeaderEpoch& epoch, CreateTableResponsePB* resp);

  struct DeletingTableData;
  struct DeleteTableOperation;

  // Delete index info from the indexed table.
  Status MarkIndexInfoFromTableForDeletion(
      const TableId& indexed_table_id, const TableId& index_table_id, bool multi_stage,
      const LeaderEpoch& epoch,
      DeleteTableResponsePB* resp,
      DeleteTableOperation* op,
      const NamespaceInfoPtr& ns_info);

  // Delete index info from the indexed table.
  Status DeleteIndexInfoFromTable(
      const TableId& indexed_table_id, const TableId& index_table_id, DeleteTableOperation* op);

  // Write the changes collected in op to the sys catalog in a single operation, release the tables
  // it leaves unchanged, commit the in-memory state of the deleted tables and the altered indexed
  // table, then abort the tasks of the deleted tables that are not only being hidden.
  Status PersistDeleteTableOperation(
      const LeaderEpoch& epoch, DeleteTableOperation& op, DeleteTableResponsePB* resp);

  // Builds the TabletLocationsPB for a tablet based on the provided TabletInfo.
  // Populates locs_pb and returns true on success.
  // Returns Status::ServiceUnavailable if tablet is not running.
  // Set include_hidden_tablets to true in order to also get information about hidden tablets.
  Status BuildLocationsForTablet(
      const TabletInfoPtr& tablet,
      TabletLocationsPB* locs_pb,
      IncludeHidden include_hidden_tablets = IncludeHidden::kFalse,
      PartitionsOnly partitions_only = PartitionsOnly::kFalse);

  // Extract the set of tablets that can be deleted and the set of tablets
  // that must be processed because not running yet.
  // Returns a map of table_id -> {tablet_info1, tablet_info2, etc.}.
  void ExtractTabletsToProcess(TabletInfos *tablets_to_delete,
                               TableToTabletInfos *tablets_to_process);

  // Determine whether any tables are in the DELETING state.
  bool AreTablesDeletingOrHiding() override;

  // Task that takes care of the tablet assignments/creations.
  // Loops through the "not created" tablets and sends a CreateTablet() request.
  Status ProcessPendingAssignmentsPerTable(
      const TableId& table_id, const TabletInfos& tablets, const LeaderEpoch& epoch,
      CMGlobalLoadState* global_load_state);

  // Index of the least loaded tserver that is in 'allowed' and not in 'excluded', if any.
  static std::optional<size_t> SelectReplica(
      const std::vector<bool>& allowed, const std::vector<bool>& excluded,
      const CMPerTableLoadState& per_table_state);

  // Select and assign a tablet server as the protege 'config'. This protege is selected from the
  // set of tservers in 'global_state' that have the lowest current protege load.
  Status SelectProtegeForTablet(
      const TabletInfoPtr& tablet, consensus::RaftConfigPB* config,
      CMGlobalLoadState* global_state);

  // Fills the tablet's consensus configuration with replicas chosen from 'candidates', which
  // must have been built from 'ts_descs'.
  //
  // This method is called by "ProcessPendingAssignmentsPerTable()".
  Status SelectReplicasForTablet(
      const TSDescriptorVector& ts_descs, const std::vector<PlacementCandidates>& candidates,
      const TabletInfoPtr& tablet, CMPerTableLoadState* per_table_state,
      CMGlobalLoadState* global_state);

  // Places one placement's replicas: the minimum for each placement block first, then the rest
  // on the least loaded allowed tservers, up to each block's effective maximum.
  static Status SelectReplicasForPlacement(
      const TSDescriptorVector& ts_descs, const PlacementCandidates& placement,
      consensus::RaftConfigPB* config, CMPerTableLoadState* per_table_state);

  // Adds 'nreplicas' peers of 'member_type' to 'config', least loaded tservers in 'allowed'
  // first, skipping and then marking the ones in 'already_selected'.
  static Status SelectReplicas(
      const TSDescriptorVector& ts_descs, const std::vector<bool>& allowed, size_t nreplicas,
      consensus::RaftConfigPB* config, std::vector<bool>* already_selected,
      consensus::PeerMemberType member_type, CMPerTableLoadState* per_table_state);

  // Adds tserver 'idx' as a replica of 'member_type' to 'config' and updates the load bookkeeping.
  static void AddReplicaToConfig(
      const TSDescriptorVector& ts_descs, size_t idx, consensus::RaftConfigPB* config,
      std::vector<bool>* already_selected, consensus::PeerMemberType member_type,
      CMPerTableLoadState* per_table_state);

  void HandleAssignPreparingTablet(const TabletInfoPtr& tablet,
                                   DeferredAssignmentActions* deferred);

  // Returns true if the tablet stayed in CREATING state past tablet_creation_timeout_ms and has
  // to be replaced. Takes only a read lock, so it can run before the write locks are acquired.
  bool ShouldReplaceCreatingTablet(const TabletInfo& tablet);

  // Replaces a tablet whose creation timed out with 'replacement', which must be write locked.
  // The out param 'new_tablets' should have any newly-created TabletInfo
  // objects appended to it.
  Status HandleAssignCreatingTablet(
      const TabletInfoPtr& tablet, const TabletInfoPtr& replacement,
      DeferredAssignmentActions* deferred, TabletInfos* new_tablets);

  // Send the create tablet requests to the selected peers of the consensus configurations.
  // The creation is async, and at the moment there is no error checking on the
  // caller side. We rely on the assignment timeout. If we don't see the tablet
  // after the timeout, we regenerate a new one and proceed with a new
  // assignment/creation.
  //
  // This method is part of the "ProcessPendingAssignmentsPerTable()"
  //
  // This must be called after persisting the tablet state as
  // CREATING to ensure coherent state after Master failover.
  Status SendCreateTabletRequests(
      const std::vector<TabletInfoPtr>& tablets,
      const LeaderEpoch& epoch);

  // Send the "alter table request" to all tablets of the specified table.
  //
  // Also, initiates the required AlterTable requests to backfill the Index.
  // Initially the index is set to be in a INDEX_PERM_DELETE_ONLY state, then
  // updated to INDEX_PERM_WRITE_AND_DELETE state; followed by backfilling. Once
  // all the tablets have completed backfilling, the index will be updated
  // to be in INDEX_PERM_READ_WRITE_AND_DELETE state.
  Status SendAlterTableRequest(const scoped_refptr<TableInfo>& table,
                               const LeaderEpoch& epoch,
                               const AlterTableRequestPB* req = nullptr,
                               std::shared_ptr<AlterTableBatchTracker>
                                   cdc_alter_batch_tracker = nullptr);

  Status SendAlterTableRequestInternal(
      const scoped_refptr<TableInfo>& table, const TransactionId& txn_id, const LeaderEpoch& epoch,
      const AlterTableRequestPB* req = nullptr,
      std::shared_ptr<AlterTableBatchTracker> cdc_alter_batch_tracker = nullptr);

  // The target and its indexes: the capture trigger writes tombstones into all of them. Indexes
  // that have since been dropped are skipped.
  std::vector<scoped_refptr<TableInfo>> GetOnlineSchemaChangePinnedTables(
      const scoped_refptr<TableInfo>& target);

  // Starts the background task to send the SplitTablet RPC to the leader for the specified tablet.
  Status SendSplitTabletRequest(
      const TabletInfoPtr& tablet, std::vector<TabletId>& new_tablet_ids,
      const std::vector<std::string>& split_encoded_keys,
      const std::vector<std::string>& split_partition_keys, const LeaderEpoch& epoch);

  // Send the "truncate table request" to all tablets of the specified table.
  void SendTruncateTableRequest(const scoped_refptr<TableInfo>& table, const LeaderEpoch& epoch);

  // Start the background task to send the TruncateTable() RPC to the leader for this tablet.
  void SendTruncateTabletRequest(const TabletInfoPtr& tablet, const LeaderEpoch& epoch);

  // Truncate the specified table/index.
  Status TruncateTable(const TableId& table_id,
                       TruncateTableResponsePB* resp,
                       rpc::RpcContext* rpc,
                       const LeaderEpoch& epoch);

  // Helper function to acquire write locks in the order of table_id for table deletion.
  Status DeleteTableInMemoryAcquireLocks(
      const scoped_refptr<master::TableInfo>& table,
      bool is_index_table,
      bool update_indexed_table,
      const SnapshotSchedulesToObjectIdsMap& schedules_to_tables_map,
      std::map<TableId, DeletingTableData>* data_map);

  // Delete the specified table in memory. The DeletingTableData of the deleted table, with its
  // TableInfo and write lock, is added to op->tables, and the changes to persist are collected in
  // op. The top-level caller is responsible for persisting op, altering
  // op->altered_indexed_table, and deleting the actual table and tablets.
  Status DeleteTableInMemory(
      const TableIdentifierPB& table_identifier,
      bool is_index_table,
      bool update_indexed_table,
      const SnapshotSchedulesToObjectIdsMap& schedules_to_tables_map,
      const LeaderEpoch& epoch,
      DeleteTableOperation* op,
      DeleteTableResponsePB* resp,
      rpc::RpcContext* rpc,
      const NamespaceInfoPtr& ns_info);

  // Request tablet servers to delete all replicas of the tablet.
  void DeleteTabletReplicas(
      const TabletInfoPtr& tablet, const std::string& msg, HideOnly hide_only, KeepData keep_data,
      const TransactionId& exclude_aborting_transaction_id,
      const LeaderEpoch& epoch) override;

  // Returns error if and only if it is forbidden to both:
  // 1) Delete single tablet from table.
  // 2) Delete the whole table.
  // This is used for pre-checks in both `DeleteTablet` and `DeleteOrHideTabletsAndSendRequests`.
  Status CheckIfForbiddenToDeleteTabletOf(const TableInfo& table);

  // Marks each of the tablets in the given table as deleted and triggers requests to the tablet
  // servers to delete them. The table parameter is expected to be given "write locked".
  Status DeleteOrHideTabletsOfTable(
      const TableInfo& table_info, const TabletDeleteRetainerInfo& delete_retainer,
      const LeaderEpoch& epoch);

  // Marks each of the given tablets as deleted and triggers requests to the tablet
  // servers to delete them.
  // Tablets should be sorted by tablet_id to avoid deadlocks.
  Status DeleteOrHideTabletsAndSendRequests(
      const TabletInfos& tablets, const TabletDeleteRetainerInfo& delete_retainer,
      const std::string& reason, const LeaderEpoch& epoch,
      TransactionId exclude_abort_txn_id = TransactionId::Nil());

  // Sends a prepare delete transaction tablet request to the leader of the status tablet.
  // This will be followed by delete tablet requests to each replica.
  Status SendPrepareDeleteTransactionTabletRequest(
      const TabletInfoPtr& tablet, const std::string& leader_uuid,
      const std::string& reason, HideOnly hide_only, const LeaderEpoch& epoch);

  // Start a task to request the specified tablet leader to step down and optionally to remove
  // the server that is over-replicated. A new tablet server can be specified to start an election
  // immediately to become the new leader. If new_leader_ts_uuid is empty, the election will be run
  // following the protocol's default mechanism.
  Result<std::shared_ptr<AsyncTryStepDown>> ScheduleTryStepDownTask(
      const TabletInfoPtr& tablet, const consensus::ConsensusStatePB& cstate,
      const std::string& change_config_ts_uuid, bool also_remove_replica,
      const LeaderEpoch& epoch, const std::string& reason,
      const std::string& new_leader_ts_uuid = "");

  // Start a task to change the config to remove a certain voter because the specified tablet is
  // over-replicated.
  Result<std::shared_ptr<AsyncRemoveServerTask>> ScheduleRemoveServerTask(
      const TabletInfoPtr& tablet, const consensus::ConsensusStatePB& cstate,
      const std::string& change_config_ts_uuid, const LeaderEpoch& epoch,
      const std::string& reason);

  // Start a task to change the config to add an additional voter because the
  // specified tablet is under-replicated.
  Result<std::shared_ptr<AsyncAddServerTask>> ScheduleAddServerTask(
      const TabletInfoPtr& tablet, consensus::PeerMemberType member_type,
      const consensus::ConsensusStatePB& cstate, const std::string& change_config_ts_uuid,
      const LeaderEpoch& epoch, const std::string& reason);

  // Tiered storage: start a task that tells the replica of 'tablet' on 'ts_uuid' to move its
  // SSTs to 'target_tier' (AlterTabletTier).
  Result<std::shared_ptr<RetryingRpcTask>> ScheduleAlterTabletTierTask(
      const TabletInfoPtr& tablet, const TabletServerId& ts_uuid, const std::string& target_tier,
      const LeaderEpoch& epoch, const std::string& reason);

  // Abort creation of 'table': abort all mutation for TabletInfo and
  // TableInfo objects (releasing all COW locks), abort all pending
  // tasks associated with the table, and erase any state related to
  // the table we failed to create from the in-memory maps
  // ('table_names_map_', 'table_ids_map_', 'tablet_map_' below).
  Status AbortTableCreation(TableInfo* table,
                            const TabletInfos& tablets,
                            const Status& s,
                            CreateTableResponsePB* resp,
                            TableInfoWithWriteLock* indexed_table);

  Status CreateTransactionStatusTablesForTablespaces(
      const TablespaceIdToReplicationInfoMap& tablespace_info,
      const TableToTablespaceIdMap& table_to_tablespace_map, const LeaderEpoch& epoch);

  // Report metrics.
  void ReportMetrics();

  // Reset metrics.
  void ResetMetrics();

  // Conventional "T xxx P yyy: " prefix for logging.
  std::string LogPrefix() const;

  // Removes all tasks from jobs_tracker_ and tasks_tracker_.
  void ResetTasksTrackers();
  // Aborts all tasks belonging to 'tables' and waits for them to finish.
  void AbortAndWaitForAllTasks() EXCLUDES(mutex_);
  void AbortAndWaitForAllTasksUnlocked(bool call_task_finisher) REQUIRES_SHARED(mutex_);
  std::vector<std::shared_ptr<CdcsdkPublicationDdlStateInfo>> GetAllPublicationDdlStates() const
      EXCLUDES(ddl_txn_verifier_mutex_);

  // Can be used to create background_tasks_ field for this master.
  // Used on normal master startup or when master comes out of the shell mode.
  Status EnableBgTasks();

  // Helper function for RebuildYQLSystemPartitions to get the system.partitions tablet.
  Status GetYQLPartitionsVTable(std::shared_ptr<SystemTablet>* tablet) REQUIRES(mutex_);
  // Background task for automatically rebuilding system.partitions every
  // partitions_vtable_cache_refresh_secs seconds.
  void RebuildYQLSystemPartitions();

  Result<TabletInfoPtr> GetTabletInfoUnlocked(TabletIdView tablet_id) const REQUIRES_SHARED(mutex_);

  Status DoSplitTablet(
      const TabletInfoPtr& source_tablet_info, const std::vector<std::string>& split_encoded_keys,
      const std::vector<std::string>& split_partition_keys, ManualSplit is_manual_split,
      const LeaderEpoch& epoch);

  // Splits tablet using specified split_hash_code as a split point.
  Status DoSplitTablet(
      const TabletInfoPtr& source_tablet_info,
      const std::vector<docdb::DocKeyHash>& split_hash_codes, ManualSplit is_manual_split,
      const LeaderEpoch& epoch);

  int64_t leader_ready_term() const override {
    return leader_ready_term_.load();
  }

  // Delete tables from internal map by id, if it has no more active tasks and tablets.
  // This function should only be called from the bg_tasks thread, in a single threaded fashion!
  void CleanUpDeletedTables(const LeaderEpoch& epoch);

  // Removes DELETED tablets from TableInfo::tablets_ and tablet_map_, recording split parents'
  // children in deleted_split_parents_. Tablets of a table that has started hiding or deleting are
  // left to CleanUpDeletedTables above. Takes the candidate list
  // ExtractTabletsToProcess already built this cycle. Called from the bg_tasks thread.
  void RemoveDeletedTabletsFromTables(const TabletInfos& candidates);

  // Called when a new table id is added to table_ids_map_.
  void HandleNewTableId(const TableId& id);

  // Creates a new TableInfo object.
  scoped_refptr<TableInfo> NewTableInfo(TableId id, bool colocated) override;

  template <class Loader>
  Status Load(const std::string& title, SysCatalogLoadingState* state);

  void Started();

  void SysCatalogLoaded(SysCatalogLoadingState&& state);

  // Ensure the sys catalog tablet respects the leader affinity and blacklist configuration.
  // Chooses an unblacklisted master in the highest priority affinity location to step down to. If
  // this master is not blacklisted and there is no unblacklisted master in a higher priority
  // affinity location than this one, does nothing.
  // If there is no unblacklisted master in an affinity zone, chooses an arbitrary master to step
  // down to.
  Status SysCatalogRespectLeaderAffinity();

  // Is this table part of xCluster or CDCSDK?
  bool IsTablePartOfXRepl(const TableId& table_id) const REQUIRES_SHARED(mutex_);

  // Returns true if the table is in a CDCSDK stream, or is waiting in the unprocessed map and a
  // stream would accept it once the CDC bg thread runs.
  bool IsTablePartOfCDCSDK(const TableId& table_id, bool require_logical_replication = false) const
      REQUIRES_SHARED(mutex_);

  // Returns true, if there exists atleast one stream which uses pub refresh mechanism (detected by
  // the absence / false value of the field detect_publication_changes_implicitly in stream
  // metadata).
  // Should be called only for tables residing in DB with logical replication streams.
  bool IsTablePartOfCDCStreamUsingPubRefresh(const TableId& table_id) const REQUIRES_SHARED(mutex_);

  bool IsPitrActive();

  // Checks if the database being deleted contains any replicated tables.
  Status CheckIfDatabaseHasReplication(const scoped_refptr<NamespaceInfo>& database);

  Status DoDeleteNamespace(const DeleteNamespaceRequestPB* req,
                           DeleteNamespaceResponsePB* resp,
                           rpc::RpcContext* rpc,
                           const LeaderEpoch& epoch);

  Result<TableInfoPtr> GetGlobalTransactionStatusTable();

  Result<IsOperationDoneResult> IsCreateTableDone(const TableInfoPtr& table);

  struct CleanupFailedReplicationBootstrapInfo {
    // State that the task failed on.
    SysUniverseReplicationBootstrapEntryPB::State state;

    // Connection to producer universe.
    std::shared_ptr<XClusterRpcTasks> xcluster_rpc_task;

    // Delete CDC streams.
    std::vector<xrepl::StreamId> bootstrap_ids;

    // Delete snapshots.
    TxnSnapshotId old_snapshot_id = TxnSnapshotId::Nil();
    TxnSnapshotId new_snapshot_id = TxnSnapshotId::Nil();

    // Cleanup new snapshot objects.
    NamespaceMap namespace_map;
    UDTypeMap type_map;
    ExternalTableSnapshotDataMap tables_data;
    LeaderEpoch epoch{0};
  };

  Status ClearFailedReplicationBootstrap();

  // Cleanup & delete any objects created during the bootstrap process. This includes things like
  // namespaces, UD types, tables, CDC streams, and snapshots.
  Status DoClearFailedReplicationBootstrap(const CleanupFailedReplicationBootstrapInfo& info);

  // TODO: the maps are a little wasteful of RAM, since the TableInfo/TabletInfo
  // objects have a copy of the string key. But STL doesn't make it
  // easy to make a "gettable set".

  // Lock protecting the various in memory storage structures.
  using MutexType = CatalogManagerMutexType;
  using SharedLock = NonRecursiveSharedLock<MutexType>;
  using UniqueLock = yb::UniqueLock<MutexType>;
  using LockGuard = std::lock_guard<MutexType>;
  mutable MutexType mutex_;

  // Note: Namespaces and tables for YSQL databases are identified by their ids only and therefore
  // are not saved in the name maps below.

  // Data structure containing all tables.
  VersionTracker<TableIndex> tables_ GUARDED_BY(mutex_);

  // Table map: [namespace-id, table-name] -> TableInfo
  // Don't have to use VersionTracker for it, since table_ids_map_ already updated at the same time.
  // Note that this map isn't used for YSQL tables.
  TableInfoByNameMap table_names_map_ GUARDED_BY(mutex_);

  // Set of table ids that are transaction status tables.
  // Don't have to use VersionTracker for it, since table_ids_map_ already updated at the same time.
  TableIdSet transaction_table_ids_set_ GUARDED_BY(mutex_);

  // Don't have to use VersionTracker for it, since table_ids_map_ already updated at the same time.
  // Tablet maps: tablet-id -> TabletInfo
  VersionTracker<TabletInfoMap> tablet_map_ GUARDED_BY(mutex_);

  // Tablets that were hidden instead of deleted. Used to clean up such tablets when they expire.
  std::vector<TabletInfoPtr> hidden_tablets_ GUARDED_BY(mutex_);

  // The set of tablets that have ever been deleted from the cluster. This set is populated by the
  // TabletLoader in VisitSysCatalog when it sees a tablet with DELETED state, and whenever a
  // DELETED tablet is dropped from tablet_map_, by CleanUpDeletedTables or
  // RemoveDeletedTabletsFromTables.
  // This set is used when processing a tablet report. If a reported tablet is not present in
  // tablet_map_, then make sure it is present in this set before
  // issuing a DeleteTablet call to tservers. It is possible in the case of corrupted sys catalog or
  // tservers heartbeating into wrong clusters that live data is considered to be orphaned. So make
  // sure that the tablet was explicitly deleted before deleting any on-disk data from tservers.
  UnorderedStringSet<TabletId> deleted_tablets_ GUARDED_BY(mutex_);

  // Split parents dropped from tablet_map_, or never loaded into it, so a lookup for a parent can
  // still redirect to its children. Populated by RemoveDeletedTabletsFromTables and by the
  // TabletLoader, and pruned by CleanUpDeletedTables when the table is dropped.
  UnorderedStringMap<TabletId, DeletedSplitParent> deleted_split_parents_ GUARDED_BY(mutex_);

  // Stores the info about the tablets being hidden and retained for CDC.
  // A tablet is retained by CDC in two scenarios:
  // 1. Split parent tablet is hidden, until both its children are polled by CDC. After which the
  // hidden parent can be deleted and cdc_state metadata can also be cleaned up.
  // 2. A tablet from a table being dropped (either as a consequence of drop table or because the
  // table is being re-written due to a DDL) is hidden, until all the data from this tablet is
  // streamed by CDC.
  struct HiddenReplicationTabletInfo {
    enum HideReason {
      // Tablet is hidden because its table is hidden as part of drop or table-rewrite request.
      kTableDeleted = 0,
      // Tablet is hidden because it is a split parent tablet.
      kTabletSplit = 1,
    };

    TableId table_id_;
    std::string parent_tablet_id_;
    std::vector<TabletId> split_tablets_;
    HybridTime hide_time_;
    HideReason hide_reason_;
  };
  // retained_by_cdcsdk_ is a subset of hidden_tablets_.
  std::unordered_map<TabletId, HiddenReplicationTabletInfo> retained_by_cdcsdk_ GUARDED_BY(mutex_);

  // Stores the mapping between dropped / re-written colocated tables -> tablet id and hide time.
  std::unordered_map<TableId, std::pair<TabletId, HybridTime>> colocated_tables_retained_by_cdcsdk_
      GUARDED_BY(mutex_);

  // TODO(jhe) Cleanup how we use ScheduledTaskTracker, move is_running and util functions to class.
  // Background task for deleting parent split tablets retained by xCluster streams.
  std::atomic<bool> xrepl_parent_tablet_deletion_task_running_{false};
  std::unique_ptr<rpc::ScheduledTaskTracker> xrepl_parent_tablet_deletion_task_;

  // Namespace maps: namespace-id -> NamespaceInfo and namespace-name -> NamespaceInfo
  NamespaceInfoMap namespace_ids_map_ GUARDED_BY(mutex_);
  // Used to enforce global uniqueness for names for both YSQL and YCQL databases.
  // Also used to service requests which only include the namespace name and not the id.
  NamespaceNameMapper namespace_names_mapper_ GUARDED_BY(mutex_);

  // User-Defined type maps: udtype-id -> UDTypeInfo and udtype-name -> UDTypeInfo
  UDTypeInfoMap udtype_ids_map_ GUARDED_BY(mutex_);
  UDTypeInfoByNameMap udtype_names_map_ GUARDED_BY(mutex_);

  // RedisConfig map: RedisConfigKey -> RedisConfigInfo
  using RedisConfigInfoMap = std::unordered_map<RedisConfigKey, scoped_refptr<RedisConfigInfo>>;
  RedisConfigInfoMap redis_config_map_ GUARDED_BY(mutex_);

  // Config information.
  // IMPORTANT: The shared pointer that points to the cluster config
  // is only written to with a new object during a catalog load.
  // At all other times, the address pointed to remains the same
  // (thus the value of this shared ptr remains the same), only
  // the underlying object is read or modified via cow read/write lock mechanism.
  // Catalog load holds leader_mutex_ for writing, so RPC handlers and bg tasks (which hold
  // ScopedLeaderSharedLock) never observe the swap. Some ClusterConfig() callers
  // (e.g. XClusterSafeTimeService) do not hold leader_mutex_, so the pointer is accessed via
  // std::atomic_load/std::atomic_store. Direct reads are only allowed on the load path.
  std::shared_ptr<ClusterConfigInfo> cluster_config_ = nullptr; // No GUARD, only write on load.

  // Transaction tables information.
  scoped_refptr<SysConfigInfo> transaction_tables_config_ =
      nullptr; // No GUARD, only write on Load.

  // The ysql catalog history retention pin published by the master leader
  HistoryRetentionPinInfo ysql_history_retention_pin_;

  Master* const master_;
  Atomic32 closing_;

  SysCatalogTable* sys_catalog_;

  // Mutex to avoid concurrent remote bootstrap sessions.
  std::mutex remote_bootstrap_mtx_;

  // Set to true if this master has received at least the superblock from a remote master.
  bool tablet_exists_;

  // Background thread, used to execute the catalog manager tasks
  // like the assignment and cleaner.
  friend class CatalogManagerBgTasks;
  friend class CatalogManagerCdcBgTasks;
  std::unique_ptr<CatalogManagerBgTasks> background_tasks_;
  std::unique_ptr<CatalogManagerCdcBgTasks> cdc_background_tasks_;

  // Background threadpool, newer features use this (instead of the Background thread)
  // to execute time-lenient catalog manager tasks.
  //
  // Warning: this is a limited size thread pool; deadlocks are possible if a task on this pool
  // needs to wait (indirectly) for another task that needs to run on this pool.
  std::unique_ptr<yb::ThreadPool> background_tasks_thread_pool_;

  // TODO: convert this to YB_DEFINE_ENUM for automatic pretty-printing.
  enum State {
    kConstructed,
    kStarting,
    kRunning,
    kClosing
  };

  // Lock protecting state_. Writers of state_ hold it; GetStateLockFree() reads without it.
  mutable simple_spinlock state_lock_;
  std::atomic<State> state_ GUARDED_BY(state_lock_);

  State GetStateLockFree() const NO_THREAD_SAFETY_ANALYSIS { return state_.load(); }

  // Used to defer Master<->TabletServer work from reactor threads onto a thread where
  // blocking behavior is permissible.
  //
  // NOTE: Presently, this thread pool must contain only a single
  // thread (to correctly serialize invocations of ElectedAsLeaderCb
  // upon closely timed consecutive elections).
  std::unique_ptr<ThreadPool> leader_initialization_pool_;

  // Thread pool to do the async RPC task work.
  std::unique_ptr<ThreadPool> async_task_pool_;

  // This field is updated when a node becomes leader master,
  // waits for all outstanding uncommitted metadata (table and tablet metadata)
  // in the sys catalog to commit, and then reads that metadata into in-memory
  // data structures. This is used to "fence" client and tablet server requests
  // that depend on the in-memory state until this master can respond
  // correctly.
  // Written only with leader_mutex_ held exclusively, so it does not change while a
  // ScopedLeaderSharedLock is held. Not reset when leadership is lost.
  std::atomic<int64_t> leader_ready_term_ = -1;

  // See catalog_loaded_term().
  std::atomic<int64_t> catalog_loaded_term_ = OpId::kUnknownTerm;

  // This field is set to true when the leader master has is restoring sys catalog.
  // While this is true, the ScopedLeaderSharedLock cannot be acquired on this master, so all RPCs
  // that require this lock will fail.
  std::atomic_bool restoring_sys_catalog_ = false;

  // Restorations fenced by FenceSysCatalogForRestore whose op has not been applied yet.
  // restoring_sys_catalog_ is only cleared while this is empty.
  std::mutex restore_fence_mutex_;
  std::vector<TxnSnapshotRestorationId> fenced_restorations_ GUARDED_BY(restore_fence_mutex_);

  void ClearRestoringSysCatalogIfNotFenced() EXCLUDES(restore_fence_mutex_);

  // Lock used to fence operations and leader elections. All logical operations
  // (i.e. create table, alter table, etc.) should acquire this lock for
  // reading. Following an election where this master is elected leader, it
  // should acquire this lock for writing before reloading the metadata.
  //
  // Readers should not acquire this lock directly; use ScopedLeadershipLock
  // instead.
  //
  // Always acquire this lock before state_lock_.
  RWMutex leader_mutex_{RWMutex::Priority::PREFER_WRITING};

  // Async operations are accessing some private methods
  // (TODO: this stuff should be deferred and done in the background thread)
  friend class AsyncAlterTable;

  // Number of live tservers metric.
  scoped_refptr<AtomicGauge<uint32_t>> metric_num_tablet_servers_live_;

  // Number of dead tservers metric.
  scoped_refptr<AtomicGauge<uint32_t>> metric_num_tablet_servers_dead_;

  scoped_refptr<Counter> metric_create_table_too_many_tablets_;

  scoped_refptr<Counter> metric_backfill_aborted_;

  scoped_refptr<AtomicGauge<uint64_t>> metric_max_follower_heartbeat_delay_;

  // Policy for load balancing tablets on tablet servers.
  std::unique_ptr<ClusterLoadBalancer> load_balance_policy_;

  // Use the Raft config that has been bootstrapped to update the in-memory state of master options
  // and also the on-disk state of the consensus meta object.
  Status UpdateMastersListInMemoryAndDisk();

  // Tablets of system tables on the master indexed by the tablet id.
  using SystemTablets = UnorderedStringMap<TabletId, std::shared_ptr<tablet::AbstractTablet>>;
  SystemTablets system_tablets_;

  // Tablet of colocated databases indexed by the namespace id.
  std::unordered_map<NamespaceId, TabletInfoPtr> colocated_db_tablets_map_
      GUARDED_BY(mutex_);

  std::unique_ptr<YsqlTablegroupManager> tablegroup_manager_
      GUARDED_BY(mutex_);

  std::unique_ptr<ObjectLockInfoManager> object_lock_info_manager_;

  std::unique_ptr<InitialSysCatalogSnapshotWriter> initial_snapshot_writer_;

  std::unique_ptr<PermissionsManager> permissions_manager_;

  // Tracks most recent async tasks.
  scoped_refptr<TasksTracker> tasks_tracker_;

  // Tracks most recent user initiated jobs.
  scoped_refptr<TasksTracker> jobs_tracker_;

  std::unique_ptr<EncryptionManager> encryption_manager_;

  std::unique_ptr<client::UniverseKeyClient> universe_key_client_;

  // A pointer to the system.partitions tablet for the RebuildYQLSystemPartitions bg task.
  std::shared_ptr<SystemTablet> system_partitions_tablet_ = nullptr;

  std::atomic<MonoTime> time_elected_leader_;

  std::unique_ptr<client::YBClient> cdc_state_client_;

  // Mutex to avoid simultaneous creation of transaction tables for a tablespace.
  std::mutex tablespace_transaction_table_creation_mutex_;

  mutable MutexType backfill_mutex_;
  std::unordered_set<TableId> pending_backfill_tables_ GUARDED_BY(backfill_mutex_);

  std::unique_ptr<CdcsdkManager> cdcsdk_manager_;

  std::unique_ptr<XClusterManager> xcluster_manager_;

  std::unique_ptr<YsqlManager> ysql_manager_;

  std::unique_ptr<OnlineSchemaChangeController> online_schema_change_;

  Status CanAddPartitionsToTable(
      size_t desired_partitions, const PlacementInfoPB& placement_info) override;

  Status CanSupportAdditionalTablet(
      const TableInfoPtr& table, const ReplicationInfoPB& replication_info) const override;

  Status CanSupportAdditionalTabletsForTableCreation(
    int num_tablets, const ReplicationInfoPB& replication_info) const;

  Status CDCSDKValidateCreateTableRequest(const CreateTableRequestPB& req);

 private:
  friend class yb::master::ClusterLoadBalancer;
  friend class CDCStreamLoader;
  friend class UniverseReplicationLoader;
  friend class UniverseReplicationBootstrapLoader;

  // Performs the provided action with the sys catalog shared tablet instance, or sets up an error
  // if the tablet is not found.
  template <class Req, class Resp, class F>
  Status PerformOnSysCatalogTablet(const Req& req, Resp* resp, const F& f);

  // GetTableSplitPhase for a caller that already holds the table's replication info.
  Result<SplitPhase> GetTableSplitPhase(
      const TableInfo& table, const ReplicationInfoPB& table_replication_info) const;

  Status CollectTable(
      const TableDescription& table_description,
      CollectFlags flags,
      std::vector<TableDescription>* all_tables,
      std::unordered_set<TableId>* parent_colocated_table_ids);

  Status SplitTablet(
      const TabletInfoPtr& tablet, ManualSplit is_manual_split,
      int split_factor, const LeaderEpoch& epoch);

  void SplitTabletWithKeys(
      const TabletInfoPtr& tablet, const std::vector<std::string>& split_encoded_keys,
      const std::vector<std::string>& split_partition_keys, ManualSplit is_manual_split,
      const LeaderEpoch& epoch);

  Status XReplValidateSplitCandidateTableUnlocked(const TableId& table_id) const
      REQUIRES_SHARED(mutex_);

  Status ValidateSplitCandidate(
      const TabletInfoPtr& tablet, ManualSplit is_manual_split) EXCLUDES(mutex_);
  Status ValidateSplitCandidateUnlocked(
      const TabletInfoPtr& tablet, ManualSplit is_manual_split)
      REQUIRES_SHARED(mutex_);

  // From the list of TServers in 'ts_descs', return the ones that match any placement policy
  // in 'placement_info'. Returns error if there are insufficient TServers to match the
  // required replication factor in placement_info.
  // NOTE: This function will only check whether the total replication factor can be
  // satisfied, and not the individual min_num_replicas in each placement block.
  Result<TSDescriptorVector> FindTServersForPlacementInfo(
      const PlacementInfoPB& placement_info,
      const TSDescriptorVector& ts_descs) const;

  // Using the TServer info in 'ts_descs', return the TServers that match 'pplacement_block'.
  // Returns error if there aren't enough TServers to fulfill the min_num_replicas requirement
  // outlined in 'placement_block'.
  Result<TSDescriptorVector> FindTServersForPlacementBlock(
      const PlacementBlockPB& placement_block,
      const TSDescriptorVector& ts_descs);

  Status ValidateTableReplicationInfo(const ReplicationInfoPB& replication_info) const;

  // Return the id of the tablespace associated with a transaction status table, if any.
  std::optional<TablespaceId> GetTransactionStatusTableTablespace(
      const scoped_refptr<TableInfo>& table) REQUIRES_SHARED(mutex_);

  // Clears tablespace id for a transaction status table, reverting it back to cluster default
  // if no placement has been set explicitly.
  void ClearTransactionStatusTableTablespace(const scoped_refptr<TableInfo>& table)
      REQUIRES(mutex_);

  // Checks if there are any transaction tables with tablespace id set for a tablespace not in
  // the given tablespace info map.
  bool CheckTransactionStatusTablesWithMissingTablespaces(
      const TablespaceIdToReplicationInfoMap& tablespace_info) EXCLUDES(mutex_);

  // Updates transaction tables' tablespace ids for tablespaces that don't exist.
  Status UpdateTransactionStatusTableTablespaces(
      const TablespaceIdToReplicationInfoMap& tablespace_info, const LeaderEpoch& epoch)
      EXCLUDES(mutex_);

  // Return the tablespaces in the system and their associated replication info from
  // pg catalog tables.
  Result<std::shared_ptr<TablespaceIdToReplicationInfoMap>> GetYsqlTablespaceInfo();

  // Look up pg schema name from PG catalog for a YSQL table. Returns nullopt when lookup should
  // be skipped (e.g. system_postgres.sequences_data) or fails.
  std::optional<std::string> LookupPgSchemaNameForTable(
      const TableInfo& table, const ReadHybridTime& read_time) const;

  // Return the table->tablespace mapping by reading the pg catalog tables.
  Result<std::shared_ptr<TableToTablespaceIdMap>> GetYsqlTableToTablespaceMap(
      const TablespaceIdToReplicationInfoMap& tablespace_info) EXCLUDES(mutex_);

  size_t GetNumLiveTServersForPlacement(const PlacementId& placement_id);

  TSDescriptorVector GetAllLiveNotBlacklistedTServers() const override;

  Status InitializeTableLoadState(
      const TableId& table_id, TSDescriptorVector ts_descs, CMPerTableLoadState* state);

  Result<CMGlobalLoadState> InitializeGlobalLoadState(const TSDescriptorVector& ts_descs);

  // Send a step down request for the sys catalog tablet to the specified master. If the step down
  // RPC response has an error, returns false. If the step down RPC is successful, returns true.
  // For any other failure, returns a non-OK status.
  Result<bool> SysCatalogLeaderStepDown(const ServerEntryPB& master);

  // Attempts to remove a colocated table from tablegroup.
  // NOOP if the table does not belong to one.
  Status TryRemoveFromTablegroup(const TableId& table_id);

  // Deletes or hides the tablets of a table dropped by DeleteTableInternal(). A secondary table,
  // e.g. a vector index, is removed from the tablets it lives on instead.
  Status DeleteOrHideTablets(const DeletingTableData& table, const LeaderEpoch& epoch);

  // Returns an AsyncDeleteReplica task throttler for the given tserver uuid.
  AsyncTaskThrottlerBase* GetDeleteReplicaTaskThrottler(const std::string& ts_uuid)
      EXCLUDES(delete_replica_task_throttler_per_ts_mutex_);

  // Returns the throttler used to bound concurrent AsyncAlterTable RPCs fired by the
  // CreateCDCStream -> SetAllCDCSDKRetentionBarriers path. Returns nullptr when the gflag
  // max_concurrent_cdc_sdk_alter_table_rpcs is 0 (throttling disabled).
  AsyncTaskThrottlerBase* GetCDCStreamAlterTableThrottler();

  // Computes the effective in-flight cap for CDC stream AlterTable RPCs given the two
  // gflags: max_concurrent_cdc_sdk_alter_table_rpcs (global) and
  // max_concurrent_cdc_sdk_alter_table_rpcs_per_tserver.
  uint64_t GetCDCStreamAlterTableRpcLimit();

  // Helper function for BuildLocationsForTablet to handle the special case of a system tablet.
  Status BuildLocationsForSystemTablet(
      const TabletInfoPtr& tablet,
      TabletLocationsPB* locs_pb,
      PartitionsOnly partitions_only);

  Status MaybeCreateLocalTransactionTable(
      const CreateTableRequestPB& request, rpc::RpcContext* rpc, const LeaderEpoch& epoch);

  // Check if there is a transaction table whose tablespace id matches the given tablespace id.
  bool DoesTransactionTableExistForTablespace(
      const TablespaceId& tablespace_id) EXCLUDES(mutex_);

  // Create a local transaction status table for a tablespace if needed
  // (i.e., if it does not exist already).
  //
  // This is called during CreateTable if the table has transactions enabled and is part
  // of a tablespace with a placement set.
  Status CreateLocalTransactionStatusTableIfNeeded(
      rpc::RpcContext* rpc, const TablespaceId& tablespace_id, const LeaderEpoch& epoch)
      EXCLUDES(mutex_);

  bool CheckTransactionStatusTabletUsable(const TabletInfoPtr& tablet);

  // Get tablet ids of the global transaction status table.
  Status GetGlobalTransactionStatusTablets(
      GetTransactionStatusTabletsResponsePB* resp) EXCLUDES(mutex_);

  struct PlacementLocalTransactionStatusTables;

  Result<PlacementLocalTransactionStatusTables> GetPlacementLocalTransactionStatusTables(
      const CloudInfoPB& placement) EXCLUDES(mutex_);

  Status GetPlacementLocalTransactionStatusTablets(
      const PlacementLocalTransactionStatusTables& status_table_infos,
      GetTransactionStatusTabletsResponsePB* resp) EXCLUDES(mutex_);

  Result<int> CalculateNumTabletsForTableCreation(
      const CreateTableRequestPB& request, const Schema& schema,
      const PlacementInfoPB& placement_info);

  Result<std::pair<dockv::PartitionSchema, std::vector<dockv::Partition>>> CreatePartitions(
      const Schema& schema, int num_tablets, bool colocated,
      CreateTableRequestPB* request, CreateTableResponsePB* resp);

  Status ImportSnapshotPreprocess(
      const SnapshotInfoPB& snapshot_pb,
      const LeaderEpoch& epoch,
      const std::optional<std::string>& clone_target_namespace_name,
      NamespaceMap* namespace_map,
      UDTypeMap* type_map,
      ExternalTableSnapshotDataMap* tables_data);
  Status ImportSnapshotProcessUDTypes(
      const SnapshotInfoPB& snapshot_pb,
      UDTypeMap* type_map,
      const NamespaceMap& namespace_map);
  Status ImportSnapshotCreateIndexes(
      const SnapshotInfoPB& snapshot_pb,
      const NamespaceMap& namespace_map,
      const UDTypeMap& type_map,
      const LeaderEpoch& epoch,
      bool is_clone,
      bool use_relfilenode,
      ExternalTableSnapshotDataMap* tables_data,
      const std::shared_ptr<ImportSnapshotAddTableToTabletWaiter>& add_table_waiter);
  Status ImportSnapshotCreateAndWaitForTables(
      const SnapshotInfoPB& snapshot_pb,
      const NamespaceMap& namespace_map,
      const UDTypeMap& type_map,
      const LeaderEpoch& epoch,
      bool is_clone,
      bool use_relfilenode,
      ExternalTableSnapshotDataMap* tables_data,
      const std::shared_ptr<ImportSnapshotAddTableToTabletWaiter>& add_table_waiter,
      CoarseTimePoint deadline);
  Status ImportSnapshotProcessTablets(
      const SnapshotInfoPB& snapshot_pb, bool use_relfilenode,
      ExternalTableSnapshotDataMap* tables_data);
  // Removes base and index tables that are invalid from the map. This includes DocDB tables that
  // are uncommitted in pg layer.
  void ImportSnapshotRemoveInvalidTables(
      bool use_relfilenode, ExternalTableSnapshotDataMap* tables_data);

  void DeleteNewUDtype(
      const UDTypeId& udt_id, const std::unordered_set<UDTypeId>& type_ids_to_delete);
  void DeleteNewSnapshotObjects(
      const NamespaceMap& namespace_map, const UDTypeMap& type_map,
      const ExternalTableSnapshotDataMap& tables_data, const LeaderEpoch& epoch);

  Status RepackSnapshotsForBackup(
      ListSnapshotsResponsePB* resp, bool include_ddl_in_progress_tables,
      bool skip_missing_tables = false);

  // Helper function for ImportTableEntry.
  Result<bool> CheckTableForImport(
      const scoped_refptr<TableInfo>& table, ExternalTableSnapshotData* snapshot_data)
      REQUIRES_SHARED(mutex_);

  Status ImportNamespaceEntry(
      const SysRowEntry& entry,
      const LeaderEpoch& epoch,
      const std::optional<std::string>& clone_target_namespace_name,
      NamespaceMap* namespace_map);
  Status UpdateUDTypes(QLTypePB* pb_type, const UDTypeMap& type_map);
  Status ImportUDTypeEntry(
      const UDTypeId& udt_id, UDTypeMap* type_map, const NamespaceMap& namespace_map);
  Status RecreateTable(
      const NamespaceId& new_namespace_id,
      const UDTypeMap& type_map,
      const ExternalTableSnapshotDataMap& table_map,
      const LeaderEpoch& epoch,
      bool is_clone,
      ExternalTableSnapshotData* table_data);
  Status RepartitionTable(
      const TableInfoPtr& table,
      ExternalTableSnapshotData* table_data,
      const LeaderEpoch& epoch,
      bool is_clone,
      bool tablet_partitions_changed);
  Status ImportTableEntry(
      const NamespaceMap& namespace_map,
      const UDTypeMap& type_map,
      const LeaderEpoch& epoch,
      bool is_clone,
      bool use_relfilenode,
      ExternalTableSnapshotDataMap* table_map,
      ExternalTableSnapshotData* table_data,
      const std::shared_ptr<ImportSnapshotAddTableToTabletWaiter>& add_table_waiter);
  // Get the restore target table id and add it to table_data by using the backup source table id
  // and name. Returns a bool whether the table is a colocated parent table. Used in ycql backups
  // or older ysql backups formats where relfilenode is not preserved.
  Result<bool> ImportTableEntryByName(
      const NamespaceId& new_namespace_id,
      const UDTypeMap& type_map,
      ExternalTableSnapshotDataMap* table_map,
      const LeaderEpoch& epoch,
      bool is_clone,
      ExternalTableSnapshotData* table_data);
  // Construct the colocation parent table id at restore side in case of the legacy 'colocated'
  // database at backup side. This code can be deprecated once restoring old backups of legacy
  // 'colocated' DBs is not supported.
  Result<TableId> GetRestoreTargetParentTableForLegacyColocatedDb(
      const NamespaceId& restore_target_namespace_id);
  // Re-point a colocated secondary user table at its parent's current tablets after the parent
  // has been recreated (clone) or repartitioned (backup/restore). Clears the secondary table's
  // tablet maps, re-adds the parent's current tablets, and adds the secondary table id to each
  // parent tablet's in-memory hosted-tables list. For backup/restore (is_clone == false) this also
  // dispatches AsyncAddTableToTablet so tservers register the secondary table on the new tablets;
  // each scheduled task is registered with `add_table_waiter` so DoImportSnapshotMeta can block
  // until they all complete (or report a per-task failure) before returning.
  Status UpdateColocatedUserTableInfo(
      const TableInfoPtr& table, const TableId& new_parent_table_id,
      ExternalTableSnapshotData* table_data, const LeaderEpoch& epoch, bool is_clone,
      const std::shared_ptr<ImportSnapshotAddTableToTabletWaiter>& add_table_waiter);

  Status PreprocessTabletEntry(const SysRowEntry& entry, ExternalTableSnapshotDataMap* table_map);
  Status ImportTabletEntry(
      const SysRowEntry& entry, bool use_relfilenode, ExternalTableSnapshotDataMap* table_map);

  Result<SysRowEntries> CollectEntriesFromActiveSysCatalog(
      const google::protobuf::RepeatedPtrField<TableIdentifierPB>& tables, CollectFlags flags);
  Result<SysRowEntries> CollectEntriesAsOfTime(
      const NamespaceId& namespace_id, CollectFlags flags, HybridTime read_time,
      CoarseTimePoint deadline) override;

  Result<SysRowEntries> CollectEntriesInternal(
      CollectFlags flags, const std::vector<TableDescription>& tables,
      std::unordered_set<NamespaceId>* namespaces);

  Result<SysRowEntries> CollectEntriesForSnapshot(
      const google::protobuf::RepeatedPtrField<TableIdentifierPB>& tables,
      IncludeHiddenTables includeHiddenTables = IncludeHiddenTables::kFalse) override;

  server::Clock* Clock() override;

  const Schema& schema() override;

  const docdb::DocReadContext& doc_read_context();

  Status Submit(std::unique_ptr<tablet::Operation> operation, int64_t leader_term) override;

  AsyncTabletSnapshotOpPtr CreateAsyncTabletSnapshotOp(
      const TabletInfoPtr& tablet, const std::string& snapshot_id,
      tserver::TabletSnapshotOpRequestPB::Operation operation,
      const LeaderEpoch& epoch, TabletSnapshotOperationCallback callback) override;

  void ScheduleTabletSnapshotOp(const AsyncTabletSnapshotOpPtr& operation) override;

  Result<std::unique_ptr<rocksdb::DB>> RestoreSnapshotToTmpRocksDb(
      tablet::Tablet* tablet, const TxnSnapshotId& snapshot_id, HybridTime restore_at);

  Status RestoreSysCatalogCommon(
    SnapshotScheduleRestoration* restoration, tablet::Tablet* tablet,
    std::reference_wrapper<const ScopedRWOperation> pending_op,
    RestoreSysCatalogState* state, docdb::DocWriteBatch* write_batch,
    docdb::KeyValuePairPB* restore_kv);

  Status RestoreSysCatalogSlowPitr(
    SnapshotScheduleRestoration* restoration, tablet::Tablet* tablet);

  Status RestoreSysCatalogFastPitr(
    SnapshotScheduleRestoration* restoration, tablet::Tablet* tablet);

  Status RestoreSysCatalog(
      SnapshotScheduleRestoration* restoration, tablet::Tablet* tablet, bool leader_mode,
      Status* complete_status) override;

  Status VerifyRestoredObjects(
      const std::unordered_map<std::string, SysRowEntryType>& objects,
      const google::protobuf::RepeatedPtrField<TableIdentifierPB>& tables) override;

  void CleanupHiddenObjects(
      const ScheduleMinRestoreTime& schedule_min_restore_time, const LeaderEpoch& epoch) override;

  Status WaitForSafeTime(HybridTime target_time, CoarseTimePoint deadline);

  void CleanupHiddenTablets(
      const ScheduleMinRestoreTime& schedule_min_restore_time, const LeaderEpoch& epoch)
      EXCLUDES(mutex_);
  // Will filter tables content, so pass it by value here.
  void CleanupHiddenTables(
      const ScheduleMinRestoreTime& schedule_min_restore_time, const LeaderEpoch& epoch)
      EXCLUDES(mutex_);

  bool SkipRemovalOfHiddenColocatedTableFromTablet(
      const TableInfoPtr& table, const TabletInfo& tablet_info,
      const ScheduleMinRestoreTime& schedule_min_restore_time);

  // Checks the colocated table is hidden and is not within the retention of any snapshot schedule
  // or covered by any live snapshot. If the checks pass sends a request to the relevant tserver
  // to remove this table from its metadata for the parent tablet.
  void RemoveHiddenColocatedTableFromTablet(
      const TableInfoPtr& table, const ScheduleMinRestoreTime& schedule_min_restore_time,
      const LeaderEpoch& epoch);

  int64_t LeaderTerm() override;

  static void SetTabletSnapshotsState(
      SysSnapshotEntryPB::State state, SysSnapshotEntryPB* snapshot_pb);

  xrepl::StreamId GenerateNewXreplStreamId() EXCLUDES(xrepl_stream_ids_in_use_mutex_);
  void RecoverXreplStreamId(const xrepl::StreamId& stream_id)
      EXCLUDES(xrepl_stream_ids_in_use_mutex_);

  Status CreateNewCDCStreamForNamespace(
      const CreateCDCStreamRequestPB& req,
      CreateCDCStreamResponsePB* resp, rpc::RpcContext* rpc, const LeaderEpoch& epoch);

  Status CreateNewCdcsdkStream(
      const CreateCDCStreamRequestPB& req, const std::vector<TableId>& table_ids,
      const std::optional<const NamespaceId>& namespace_id,
      bool detect_publication_changes_implicitly, CreateCDCStreamResponsePB* resp,
      const LeaderEpoch& epoch, rpc::RpcContext* rpc);

  Status PopulateCDCStateTable(
      const xrepl::StreamId& stream_id, const std::vector<TableId>& table_ids,
      bool has_consistent_snapshot_option, bool consistent_snapshot_option_use,
      uint64_t consistent_snapshot_time, uint64_t stream_creation_time, bool create_slot_entry);

  Status SetAllCDCSDKRetentionBarriers(
      rpc::RpcContext* rpc, const LeaderEpoch& epoch, const std::vector<TableId>& table_ids,
      const xrepl::StreamId& stream_id, const bool has_consistent_snapshot_option,
      bool require_history_cutoff, UseAlterTableThrottler use_throttler,
      const CDCStateRowWriteOptions& row_write_options);

  // Sets up 'table_ids' for a publication bound stream: writes their placeholder cdc_state rows,
  // sets their retention barriers, checks that the barriers were applied, and adds the tables to
  // the stream's metadata. The stream metadata, not an in-memory queue, is what keeps the tables
  // across a master failover until the DDL's outcome is known. A colocated table on a tablet the
  // stream already reads keeps that tablet's cdc_state row, and gets only the barriers it may lack.
  // Sys catalog tables are not supported.
  Status SetupTablesAdditionInPublication(
      const CDCStreamInfoPtr& stream, const std::vector<TableId>& table_ids, rpc::RpcContext* rpc,
      const LeaderEpoch& epoch, UseAlterTableThrottler use_throttler);

  // Rolls back one ABORTED publication DDL: takes the tables it added out of each stream, deletes
  // their cdc_state rows, then deletes the record. Its dropped tables need nothing: nothing is done
  // for them before the commit.
  Status RollbackForAbortedPublicationDdlState(
      const std::shared_ptr<CdcsdkPublicationDdlStateInfo>& state, const LeaderEpoch& epoch);

  // Rolls back the work done by SetupTablesAdditionInPublication.
  Status RollbackTablesAdditionInPublication(
      const CDCStreamInfoPtr& stream, const std::vector<TableId>& table_ids,
      const LeaderEpoch& epoch);

  // Marks the record (SysCdcsdkPublicationDdlStateEntryPB) ABORTED, which is all a failing
  // publication DDL has to do. The rollback itself is left to CleanUpAbortedPublicationDdlStates.
  // If the sys catalog write fails, the record is still ABORTED in memory and the error is
  // returned.
  Status MarkPublicationDdlStateAborted(
      const std::shared_ptr<CdcsdkPublicationDdlStateInfo>& state, const LeaderEpoch& epoch);

  // The AlterPublicationModifyTables RPC's last step to change the state from IN_PROGRESS ->
  // AWAITING_COMMIT for the persisted SysCdcsdkPublicationDdlStateEntryPB record. Fails if the
  // transaction was reported aborted in the meantime, which sends the RPC down its failure path
  // instead.
  Status MarkPublicationDdlStateAwaitingCommit(
      const std::shared_ptr<CdcsdkPublicationDdlStateInfo>& state, const LeaderEpoch& epoch);

  // Checks whether an AlterPublicationModifyTables request from the transaction that owns
  // 'existing_ddl_record' is a resend of a call that already finished its work. Returns OK if so,
  // and an error otherwise.
  static Status CheckIfPublicationDdlRequestIsResendOfCompletedDdl(
      const CdcsdkPublicationDdlStateInfo& existing_ddl_record,
      const std::vector<TableId>& tables_to_add, const std::vector<TableId>& tables_to_drop,
      const std::string& publication_name);

  // Whether a publication DDL record of 'txn_id' still exists, i.e. the master is not done with it.
  bool HasPublicationDdlState(const TransactionId& txn_id) const
      REQUIRES(ddl_txn_verifier_mutex_);

  // Applies a transaction's outcome, as reported by the tserver at commit/abort, to every
  // publication DDL record of that transaction. No-op when there are none.
  Status HandlePublicationDdlTxnCompletion(
      const TransactionId& txn_id, bool committed, const LeaderEpoch& epoch)
      EXCLUDES(ddl_txn_verifier_mutex_);

  // Applies the DDL's outcome to one record. On commit, an AWAITING_COMMIT record is deleted after
  // its added tables get the time they were added to the publication and its dropped tables get a
  // pending cleanup in the streams bound to it; on abort, it is marked ABORTED. An IN_PROGRESS one
  // only learns of an abort, for its RPC to act on, unless its RPC was lost with an earlier leader,
  // in which case it is marked ABORTED.
  // Returns TryAgain, and changes nothing, while the other caller is applying the outcome. The
  // callers are the commit/abort report and the verification task (see
  // CdcsdkPublicationDdlStateInfo::TryStartResolvingTxnOutcome).
  Status ResolvePublicationDdlState(
      const std::shared_ptr<CdcsdkPublicationDdlStateInfo>& state, bool committed,
      const LeaderEpoch& epoch);

  // Starts a PublicationVerificationTask on an AWAITING_COMMIT record, or on an IN_PROGRESS one
  // whose RPC was lost. It finds the outcome if the tserver's commit/abort report never arrives.
  void ScheduleVerifyPublicationDdl(
      std::shared_ptr<CdcsdkPublicationDdlStateInfo> state, const LeaderEpoch& epoch);

  // Deletes the record from both the sys catalog and the in-memory index, which also unlocks the
  // publication for the next DDL.
  Status DeletePublicationDdlState(
      const std::shared_ptr<CdcsdkPublicationDdlStateInfo>& state, const LeaderEpoch& epoch)
      EXCLUDES(ddl_txn_verifier_mutex_);

  // Called when a publication DDL that added tables commits. Saves the time on each table when it
  // was added to the publication, skipping tables dropped since. Does nothing when no replication
  // slot is bound to the publication. Safe to call again for the same DDL.
  Status SetTimeTablesLastAddedToPublication(
      const CdcsdkPublicationDdlStateInfo& state, const LeaderEpoch& epoch) EXCLUDES(mutex_);

  // Called when a publication DDL that dropped tables commits. In each active stream bound to the
  // publication, saves a pending cleanup for every dropped table the stream holds, with a time at
  // or after the DDL's commit. Safe to call again for the same DDL.
  Status ScheduleCleanupOfPublicationDroppedTables(
      const CdcsdkPublicationDdlStateInfo& state, const LeaderEpoch& epoch) EXCLUDES(mutex_);

  // Pending cleanups of tables dropped from a publication: table id -> drop time.
  using PublicationDroppedTablesCandidates = std::vector<std::pair<TableId, uint64_t>>;

  // The time up to which the slot of 'stream_id' has seen the changes to its publication.
  Result<HybridTime> GetTimeSlotIsPastPublicationChanges(
      const xrepl::StreamId& stream_id, bool detects_publication_changes_from_catalog);

  // For each given stream bound to 'publication_name', cleans up the given tables dropped from the
  // publication that the stream's slot no longer reads. Called with the publication locked by an
  // in-memory record.
  Status CleanUpPublicationDroppedTablesFromStreams(
      const std::string& publication_name,
      std::vector<std::pair<CDCStreamInfoPtr, PublicationDroppedTablesCandidates>>
          streams_with_ready_candidates,
      const LeaderEpoch& epoch) EXCLUDES(mutex_);

  // For each given stream, deletes from its metadata the record that each given table, dropped from
  // its publication, is waiting to be cleaned up from it.
  Status DeletePendingCleanupOfPublicationDroppedTables(
      std::vector<std::pair<CDCStreamInfoPtr, PublicationDroppedTablesCandidates>> pending_cleanups,
      const LeaderEpoch& epoch);

  // Helper for SetAllCDCSDKRetentionBarriers: flushes one accumulated batch of TableInfo
  // entries by pre-counting tablets, building an AlterTableBatchTracker, dispatching one
  // AlterTable per table with the tracker, waiting for all per-tablet AsyncAlterTable RPCs
  // to reach a terminal state, and (optionally) sleeping for
  // cdcsdk_retention_barrier_alter_table_dispatch_delay_ms before returning. Clears
  // current_batch on success. Propagates the first error from either an AlterTable call or
  // from the tracker's wait. Extracted as a named function (rather than a lambda) so log
  // lines and stack traces carry an explicit symbol when triaging issues.
  Status FlushCDCSDKRetentionBarrierBatch(
      std::vector<scoped_refptr<TableInfo>>* current_batch,
      rpc::RpcContext* rpc, const LeaderEpoch& epoch,
      const xrepl::StreamId& stream_id,
      bool has_consistent_snapshot_option, bool require_history_cutoff,
      CoarseTimePoint deadline, UseAlterTableThrottler use_throttler,
      const CDCStateRowWriteOptions& row_write_options);

  Status SetAllInitialCDCSDKRetentionBarriersOnCatalogTable(
      const TableInfoPtr& table, const xrepl::StreamId& stream_id);

  Status TEST_CDCSDKFailCreateStreamRequestIfNeeded(const std::string& sync_point);

  // Create the cdc_state table if needed (i.e. if it does not exist already).
  //
  // This is called at the end of CreateCDCStream.
  Status CreateCdcStateTableIfNeeded(const LeaderEpoch& epoch, rpc::RpcContext* rpc);

  // Check if cdc_state table creation is done.
  Status IsCdcStateTableCreated(IsCreateTableDoneResponsePB* resp);

  // Return all CDC streams.
  void GetAllCDCStreams(std::vector<CDCStreamInfoPtr>* streams);

  // This method returns all tables in the namespace based on the criteria specified by
  // 'allows_tables_without_primary_key'. With 'include_hidden_tables', it also returns eligible
  // tables that are hiding, or that were hidden at or after 'min_hide_time', and are not being
  // deleted.
  std::vector<TableInfoPtr> FindAllTablesForCDCSDK(
      const NamespaceId& ns_id, const bool allow_tables_without_primary_key,
      const bool include_catalog_tables = false,
      IncludeHiddenTables include_hidden_tables = IncludeHiddenTables::kFalse,
      HybridTime min_hide_time = HybridTime::kMin) REQUIRES_SHARED(mutex_);

  // Find CDC streams for a table.
  std::vector<CDCStreamInfoPtr> GetXReplStreamsForTable(
      const TableId& table_id, const cdc::CDCRequestSource cdc_request_source) const
      REQUIRES_SHARED(mutex_);

  // Find CDC streams for a table to clean its metadata.
  std::vector<CDCStreamInfoPtr> FindCDCSDKStreamsToDeleteMetadata(
      const std::unordered_set<TableId>& table_ids) const REQUIRES_SHARED(mutex_);

  Result<std::optional<CDCStreamInfoPtr>> GetStreamIfValidForDelete(
      const xrepl::StreamId& stream_id, bool force_delete) REQUIRES_SHARED(mutex_);

  Result<std::optional<CDCStreamInfoPtr>> GetReplicationSlotStreamForDelete(
      const ReplicationSlotName& slot_name, bool force_delete) REQUIRES_SHARED(mutex_);

  void FillHeartbeatResponseClusterConfig(
      const SysClusterConfigEntryPB& cluster_config,
      const TSHeartbeatRequestPB& req,
      TSHeartbeatResponsePB* resp);

  void FillHeartbeatResponseCDCClusterConfig(
      const SysClusterConfigEntryPB& cluster_config,
      const TSHeartbeatRequestPB& req,
      TSHeartbeatResponsePB* resp);

  Status FillHeartbeatResponseCDC(
      const TSHeartbeatRequestPB& req,
      TSHeartbeatResponsePB* resp);

  Status AddSchemaVersionMappingToUniverseReplication(
      scoped_refptr<UniverseReplicationInfo> universe,
      ColocationId consumer_table,
      const SchemaVersion& producer_schema_version,
      const SchemaVersion& consumer_schema_version);

  std::shared_ptr<cdc::CDCServiceProxy> GetCDCServiceProxy(
      client::internal::RemoteTabletServer* ts);

  // Check if bootstrapping is required for a table.
  Status IsTableBootstrapRequired(
      const TableId& table_id,
      const xrepl::StreamId& stream_id,
      CoarseTimePoint deadline,
      bool* const bootstrap_required);

  std::unordered_set<xrepl::StreamId> GetCDCSDKStreamsForTable(const TableId& table_id) const
      REQUIRES_SHARED(mutex_);

  bool IsCDCSDKUnprocessedTable(const TableId& table_id) const REQUIRES_SHARED(mutex_);

  std::unordered_set<xrepl::StreamId> GetAllCDCSDKStreamsForNamespace(
      const NamespaceId& ns_id) const REQUIRES_SHARED(mutex_);

  // Returns true if stream_ids is non-empty and the streams are logical replication streams (see
  // IsCdcLogicalReplicationStream). Returns NotFound if none of the streams is in cdc_stream_map_.
  Result<bool> AreCdcLogicalReplicationStreams(
      const std::unordered_set<xrepl::StreamId>& stream_ids) REQUIRES_SHARED(mutex_);

  // What IsCDCSDKTabletExpiredOrNotOfInterest needs to know about a tablet row's stream.
  struct CDCSDKStreamExpiryInfo {
    std::optional<HybridTime> creation_time;
    bool is_publications_bound_stream = false;
    // Set only for a bound slot. Its tablet rows expire by the slot's active time.
    std::optional<HybridTime> slot_active_time;
  };
  using CDCSDKStreamExpiryInfoMap = std::unordered_map<xrepl::StreamId, CDCSDKStreamExpiryInfo>;

  // Reads the slot entries for all the stream_ids provided and returns the minimum restart time
  // across them. If expiry_info_map is given, also sets the slot_active_time of its bound slots.
  Result<HybridTime> GetMinRestartTimeAcrossSlots(
      const std::unordered_set<xrepl::StreamId>& stream_ids,
      CDCSDKStreamExpiryInfoMap* expiry_info_map = nullptr) EXCLUDES(mutex_);

  // Doesn't set slot_active_time: it is in cdc_state, which isn't read under mutex_.
  Result<CDCSDKStreamExpiryInfoMap> GetCDCSDKStreamExpiryInfoMap(
      const std::unordered_set<xrepl::StreamId>& stream_ids) REQUIRES_SHARED(mutex_);

  // Matches the tserver checks CheckStreamActive and CheckTabletNotOfInterest in
  // cdc::CDCServiceImpl.
  bool IsCDCSDKTabletExpiredOrNotOfInterest(
      HybridTime last_active_time, const CDCSDKStreamExpiryInfo& stream_info);

  Status AddNamespaceEntriesToPB(
      const std::vector<TableDescription>& tables,
      google::protobuf::RepeatedPtrField<SysRowEntry>* out,
      std::unordered_set<NamespaceId>* namespaces);

  Status AddUDTypeEntriesToPB(
      const std::vector<TableDescription>& tables,
      google::protobuf::RepeatedPtrField<SysRowEntry>* out,
      const std::unordered_set<NamespaceId>& namespaces);

  static Status AddTableAndTabletEntriesToPB(
      const std::vector<TableDescription>& tables,
      google::protobuf::RepeatedPtrField<SysRowEntry>* out,
      google::protobuf::RepeatedPtrField<SysSnapshotEntryPB::TabletSnapshotPB>*
          tablet_snapshot_info = nullptr,
      std::vector<TabletInfoPtr>* all_tablets = nullptr);

  Result<SysRowEntries> CollectEntriesForSequencesDataTable();

  void ProcessXReplHiddenObjectDeletionPeriodically();

  // Currently, there are 2 cases where a tablet is retained by CDCSDK:
  //   1. The table of such tablet was dropped, however, there was atleast one active stream on
  //   it. The table (and so all its tablets) is intended to be deleted once all the streams
  //   complete streaming all its records.
  //   2. Such tablet was split and is intended to kept hidden till the time all streams complete
  //   their streaming from this tablet (aka start streaming from its children tablets).
  // This method processes all such tablets and deletes the ones which are eligible for deletion.
  Status DoProcessCDCSDKTabletDeletion(
      std::unordered_map<TabletId, HiddenReplicationTabletInfo> hidden_tablets);

  Status DoProcessCDCSDKColocatedTableDeletion(
      const std::unordered_map<TableId, std::pair<TabletId, HybridTime>>& hidden_colocated_tables)
      EXCLUDES(mutex_);

  void DoProcessCDCSDKHiddenObjectDeletion() EXCLUDES(mutex_);

  void RecordCDCSDKHiddenTablets(
      const std::vector<TabletInfoPtr>& tablets, const TabletDeleteRetainerInfo& delete_retainer)
      REQUIRES(mutex_);

  // Update the UniverseReplicationInfo object when toggling replication.
  Status SetUniverseReplicationInfoEnabled(
      const xcluster::ReplicationGroupId& replication_group_id, bool is_enabled) EXCLUDES(mutex_);

  // True when the cluster is a consumer of a NS-level replication stream.
  std::atomic<bool> namespace_replication_enabled_{false};

  void RemoveTableFromCDCSDKUnprocessedMap(const TableId& table_id, const NamespaceId& ns_id);

  void RemoveTableFromCDCSDKNonEligibleTableMap(const TableId& table_id, const NamespaceId& ns_id);

  void ClearXReplState() REQUIRES(mutex_);
  Status LoadXReplStream() REQUIRES(mutex_);
  Status LoadUniverseReplication() REQUIRES(mutex_);
  Status LoadUniverseReplicationBootstrap() REQUIRES(mutex_);

  bool CDCSDKShouldRetainHiddenTablet(const TabletId& tablet_id) EXCLUDES(mutex_);

  bool CDCSDKShouldRetainHiddenColocatedTable(const TableId& table_id) EXCLUDES(mutex_);

  void UpdateHideTimeInHiddenColocatedTableToCDCSDKMap(const TableInfo& table) REQUIRES(mutex_);

  void CDCSDKPopulateDeleteRetainerInfoForTabletDrop(
      const TabletInfo& tablet_info, TabletDeleteRetainerInfo& delete_retainer) const
      REQUIRES_SHARED(mutex_);

  void CDCSDKPopulateDeleteRetainerInfoForTableDrop(
      const TableInfo& table_info, TabletDeleteRetainerInfo& delete_retainer) const
      REQUIRES_SHARED(mutex_);

  using SysCatalogPostLoadTasks = std::vector<std::pair<std::function<void()>, std::string>>;
  void StartPostLoadTasks(SysCatalogPostLoadTasks&& post_load_tasks);

  void StartWriteTableToSysCatalogTasks(TableIdSet&& tables_to_persist);

  Status DropXClusterStreamsOfTables(const std::unordered_set<TableId>& table_ids) EXCLUDES(mutex_);

  void SchedulePostTabletCreationTasksForPendingTables(const LeaderEpoch& epoch) EXCLUDES(mutex_);

  // Queues every table that has a backfill job recorded but no backfill running for resumption by
  // CatalogManagerBgTasks.
  void EnqueuePendingBackfillsAfterLoad() EXCLUDES(mutex_);

  Status BumpVersionAndStoreClusterConfig(
      ClusterConfigInfo* cluster_config, ClusterConfigInfo::WriteLock* l);

  Status GetYsqlAllDBCatalogVersionsImpl(
      DbOidToCatalogVersionMap* versions, HybridTime* out_read_ht = nullptr);
  Result<DbOidVersionToMessageListMap> GetYsqlCatalogInvalationMessagesImpl();

  // Create the global transaction status table if needed (i.e. if it does not exist already).
  Status CreateGlobalTransactionStatusTableIfNeededForNewTable(
      const CreateTableRequestPB& req, rpc::RpcContext* rpc, const LeaderEpoch& epoch);
  Status CreateGlobalTransactionStatusTableIfNotPresent(
      rpc::RpcContext* rpc, const LeaderEpoch& epoch);

  Status MaybeRestoreInitialSysCatalogSnapshotAndReloadSysCatalog(SysCatalogLoadingState* state)
      REQUIRES(mutex_);

  // Validates the indexes backfill status and updates their in-memory state if necessary; adds
  // such indexes to the tables_to_persist to write their updated state on disk. The first input
  // argument should be considered as an indexes collection grouped by the indexed table id, which
  // is required to have more effective validation performance.
  void ValidateIndexTablesPostLoad(std::unordered_map<TableId, TableIdSet>&& indexes_map,
                                   TableIdSet* tables_to_persist) EXCLUDES(mutex_);

  // GetTabletDeleteRetainerInfo, MarkTabletAsHidden, RecordHiddenTablets and
  // ShouldRetainHiddenTablet control the workflow of hiding tablets on drop and eventually deleting
  // them.
  // Any manager that needs to retain deleted tablets as hidden must hook into these methods.
  Result<TabletDeleteRetainerInfo> GetDeleteRetainerInfoForTabletDrop(const TabletInfo& tablet_info)
      EXCLUDES(mutex_);
  Result<TabletDeleteRetainerInfo> GetDeleteRetainerInfoForTableDrop(
      const TableInfo& table_info, const SnapshotSchedulesToObjectIdsMap& schedules_to_tables_map)
      EXCLUDES(mutex_);

  void MarkTabletAsHiddenPostReload(TabletId tablet, const LeaderEpoch& epoch);
  void MarkTabletAsHidden(
      SysTabletsEntryPB& tablet_pb, const HybridTime& hide_ht,
      const TabletDeleteRetainerInfo& delete_retainer) const;

  void RecordHiddenTablets(
      const TabletInfos& new_hidden_tablets, const TabletDeleteRetainerInfo& delete_retainer)
      EXCLUDES(mutex_);

  bool ShouldRetainHiddenTablet(
      const TabletInfo& tablet, const ScheduleMinRestoreTime& schedule_to_min_restore_time)
      EXCLUDES(mutex_);

  Status CDCSDKAllowTableRewrite(const TableId& table_id, bool is_truncate_request) const
      REQUIRES_SHARED(mutex_);

  Status RemoveTabletEntriesInCDCState(
      const xrepl::StreamId& stream_id,
      const std::unordered_set<TableId>& tables_in_stream_metadata,
      const TableInfoPtr& table_to_be_removed);

  // The cdc_state entries of 'stream_id' that RemoveTabletEntriesInCDCState deletes for
  // 'table_to_be_removed'.
  Result<std::vector<cdc::CDCStateTableKey>> GetCDCStateEntriesToDeleteForTable(
      const xrepl::StreamId& stream_id,
      const std::unordered_set<TableId>& tables_in_stream_metadata,
      const TableInfoPtr& table_to_be_removed);

  // Scans all the entries in cdc_state table. Deletes the entry if the table of the entry's tablet
  // is not present in qualified table list of the stream.
  Result<std::vector<cdc::CDCStateTableKey>> SyncCDCStateTableEntries(
      const xrepl::StreamId& stream_id,
      const std::unordered_set<TableId>& tables_in_stream_metadata);

  Status RemoveTableFromCDCStreamMetadataAndMaps(
      const CDCStreamInfoPtr stream, const TableId table_id, const LeaderEpoch& epoch);

  void WarnIfTableNotPresentInAllCDCSDKStreams(const TableId& table_id);

  Result<ColocationId> ObtainColocationId(
      const CreateTableRequestPB& req, const TablegroupInfo* tablegroup,
      bool is_colocated_via_database, const NamespaceId& namespace_id,
      const NamespaceName& namespace_name, const TableInfoPtr& indexed_table) REQUIRES(mutex_);

  bool SkipCatalogVersionChecks() override;

  void RemoveNamespaceFromMaps(
      YQLDatabase db_type, const NamespaceId& ns_id, const NamespaceName& ns_name) EXCLUDES(mutex_);

  // Drops ns from the by-name map if it still owns that name. The name may already be absent or
  // owned by a different namespace: mutex_ is not held for the whole span since reservation.
  void ReleaseNamespaceNameIfOwned(const scoped_refptr<NamespaceInfo>& ns) EXCLUDES(mutex_);

  void DoReleaseObjectLocksIfNecessary(const TransactionId& txn_id);

  // Submits DoReleaseObjectLocksIfNecessary for txn_id to the background pool.
  void ScheduleReleaseObjectLocks(const TransactionId& txn_id);

  // Releases the object locks of txns in ysql_ddl_txns_release_all_deferred_, i.e. those whose
  // deferred release-all was carried across a sys catalog reload but got no verification entry.
  void ReleaseObjectLocksOfDeferredTxnsPostLoad() EXCLUDES(ddl_txn_verifier_mutex_);

  Status RegisterFlagCallbacks();

  // Should be bumped up when tablet locations are changed.
  std::atomic<uintptr_t> tablet_locations_version_{0};

  std::unique_ptr<rpc::ScheduledTaskTracker> refresh_yql_partitions_task_;

  mutable MutexType tablespace_mutex_;

  // The tablespace_manager_ encapsulates two maps that are periodically updated by a background
  // task that reads tablespace information from the PG catalog tables. The task creates a new
  // manager instance, populates it with the information read from the catalog tables and updates
  // this shared_ptr. The maps themselves are thus never updated (no inserts/deletes/updates)
  // once populated and are garbage collected once all references to them go out of scope.
  // No clients are expected to update the manager, they take a lock merely to copy the
  // shared_ptr and read from it.
  std::shared_ptr<YsqlTablespaceManager> tablespace_manager_ GUARDED_BY(tablespace_mutex_);

  // Number of slots bound to each publication that are being created right now. An entry blocks
  // DDLs on its publication. In memory only, because a slot creation does not outlive the master
  // serving it.
  std::unordered_map<CdcsdkPublicationId, int> cdcsdk_publications_with_slot_creation_
      GUARDED_BY(mutex_);

  // Start of the last pass of CleanUpPublicationDroppedTables. Only the CDC background task
  // uses it.
  CoarseTimePoint publication_dropped_tables_cleanup_last_pass_time_;

  struct YsqlDdlTransactionState {
    // Indicates whether the transaction is committed or aborted or unknown.
    TxnState txn_state;

    // Status tablet of the transaction. Required when re-triggering verification from a failed
    // state.
    TabletId txn_status_tablet;

    // Indicates the verification state of the DDL transaction.
    YsqlDdlVerificationState state;

    // The table info objects of the tables affected by this transaction.
    // The processed_tables is used to avoid duplicated processing. Currently it is the set of
    // tables for which delete table has already been called. For PITR, we cannot make duplicate
    // delete table calls.
    std::vector<TableInfoPtr> tables;
    std::unordered_set<TableId> processed_tables;
    // Set of tables whose DocDB schema do not change.
    std::unordered_set<TableId> nochange_tables;
    // A release of all the txn's object locks was dropped while this entry existed.
    bool release_all_deferred = false;
    // False for an entry rebuilt from pending cleanups only, which have no verifier state to
    // verify. The first table with verifier state schedules the verification task.
    bool verification_scheduled = true;
    // Tables added from a pending cleanup, the only ones the txn's own DDL may add again.
    std::unordered_set<TableId> pending_cleanup_table_ids = {};
  };

  struct YsqlDdlSubTransactionRollbackMetadata {
    // The sub-transaction to which this transaction is getting rolled back to.
    SubTransactionId sub_txn;

    YsqlDdlSubTransactionRollbackState state;

    // The table info objects of the tables affected by this rollback to sub-transaction operation.
    std::vector<TableInfoPtr> tables;
    // Set of index tables whose deletion due to rollback to sub-transaction operation was skipped
    // since its base table is also being deleted.
    std::unordered_set<TableId> indexes_skipped_due_to_base_table_deletion;
  };

  // This map stores the transaction ids of all the DDL transactions undergoing verification.
  // For each transaction, it also stores pointers to the table info objects of the tables affected
  // by that transaction.
  mutable MutexType ddl_txn_verifier_mutex_;

  std::unordered_map<TransactionId, YsqlDdlTransactionState>
      ysql_ddl_txn_verfication_state_map_ GUARDED_BY(ddl_txn_verifier_mutex_);

  // Stores the transaction ids of all the transactions undergoing rollback to a sub-transaction.
  std::unordered_map<TransactionId, YsqlDdlSubTransactionRollbackMetadata>
      ysql_ddl_txn_undergoing_subtransaction_rollback_map_ GUARDED_BY(ddl_txn_verifier_mutex_);

  // Txns whose release_all_deferred was set when a reload in the same term (e.g. after a PITR)
  // cleared ysql_ddl_txn_verfication_state_map_. The flag lives only in memory and the finished
  // txn will not resend its release-all, so it is reattached to the txn's reloaded entry.
  std::unordered_set<TransactionId> ysql_ddl_txns_release_all_deferred_
      GUARDED_BY(ddl_txn_verifier_mutex_);

  // Publication DDLs whose outcome the master is still acting on. An entry blocks other DDLs on
  // its publication and the creation of slots bound to it. The cleanup of tables dropped from a
  // publication also adds an in-memory entry while it runs. AlterPublicationModifyTables and slot
  // creation also read mutex_-guarded state with it, so they take ddl_txn_verifier_mutex_ while
  // holding mutex_. Take no other lock while holding ddl_txn_verifier_mutex_ for this map.
  std::unordered_map<CdcsdkPublicationId, std::shared_ptr<CdcsdkPublicationDdlStateInfo>>
      cdcsdk_publication_ddl_state_map_ GUARDED_BY(ddl_txn_verifier_mutex_);

  ServerRegistrationPB server_registration_;

  mutable MutexType delete_replica_task_throttler_per_ts_mutex_;

  // Maps a tserver uuid to the AsyncTaskThrottler instance responsible for throttling outstanding
  // AsyncDeletaReplica tasks per destination.
  std::unordered_map<std::string, std::unique_ptr<DynamicAsyncTaskThrottler>>
    delete_replica_task_throttler_per_ts_ GUARDED_BY(delete_replica_task_throttler_per_ts_mutex_);

  // Single global throttler bounding concurrent AsyncAlterTable RPCs from the CDC stream
  // creation path. Limit is read dynamically from FLAGS_max_concurrent_cdc_sdk_alter_table_rpcs.
  // See GetCDCStreamAlterTableThrottler().
  DynamicAsyncTaskThrottler cdc_stream_alter_table_throttler_;

  // mutex on should_send_universe_key_registry_mutex_.
  mutable simple_spinlock should_send_universe_key_registry_mutex_;
  // Should catalog manager resend latest universe key registry to tserver.
  std::unordered_map<TabletServerId, bool> should_send_universe_key_registry_
      GUARDED_BY(should_send_universe_key_registry_mutex_);

  // CDC Stream map: xrepl::StreamId -> CDCStreamInfo.
  using CDCStreamInfoMap = std::map<xrepl::StreamId, CDCStreamInfoPtr>;
  CDCStreamInfoMap cdc_stream_map_ GUARDED_BY(mutex_);
  bool xrepl_maps_loaded_ GUARDED_BY(mutex_) = false;

  std::mutex xrepl_stream_ids_in_use_mutex_;

  // Serializes releasing the sys catalog retention barriers with setting them, so that a release
  // never drops a barrier that a stream being created or a catalog barrier command just set.
  std::mutex cdcsdk_sys_catalog_barrier_mutex_;
  std::unordered_set<xrepl::StreamId> xrepl_stream_ids_in_use_
      GUARDED_BY(xrepl_stream_ids_in_use_mutex_);

  mutable MutexType cdcsdk_unprocessed_table_mutex_;
  // In-memory map containing newly created tables which are yet to be added to CDCSDK stream's
  // metadata. Will be refreshed on master restart / leadership change thorugh the function:
  // 'FindAllTablesMissingInCDCSDKStream'.
  std::unordered_map<NamespaceId, std::unordered_set<TableId>>
      namespace_to_cdcsdk_unprocessed_table_map_ GUARDED_BY(cdcsdk_unprocessed_table_mutex_);

  mutable MutexType cdcsdk_non_eligible_table_mutex_;
  // In-memory map containing non-eligble tables like indexes/ materialized views which got added to
  // CDCSDK stream's metadata. Will be refreshed on master restart / leadership change through the
  // function: 'FindAllNonEligibleTablesInCDCSDKStream'.
  std::unordered_map<NamespaceId, std::unordered_set<TableId>>
      namespace_to_cdcsdk_non_eligible_table_map_ GUARDED_BY(cdcsdk_non_eligible_table_mutex_);

  mutable MutexType cdcsdk_unqualified_table_removal_mutex_;
  // In-memory map containing user tables to be removed from a CDCSDK stream. Will be
  // populated by two entities:
  // 1. Table removal requested by yb-admin command
  // 2. Automatic table removal by UpdatePeersAndMetrics for eligible tables not of
  // interest/expired.
  // Will be refreshed on master restart / leadership change through the funcion:
  //  'FindAllUnproccesedUnqualifiedTablesInCDCSDKStream'
  std::unordered_map<TableId, std::unordered_set<xrepl::StreamId>>
      cdcsdk_unprocessed_unqualified_tables_to_streams_
          GUARDED_BY(cdcsdk_unqualified_table_removal_mutex_);

  mutable MutexType cdcsdk_ineligible_table_removal_mutex_;
  // There can be cdc_state table entries for ineligible tables due to the bug (GHI #30773) in
  // dynamic table addition workflow. This in-memory map is used to track such tables and their
  // associated streams to removed their associated tablet entries from cdc_state table. This will
  // be populated by UpdatePeersAndMetrics for ineligible tables which become 'not of interest' or
  // expired.
  // This is not refreshed on master restart / leadership change. If master restarts, entries in
  // this map will be lost. But the UpdatePeersAndMetrics will be able to refill the previously lost
  // entries.
  std::unordered_map<TableId, std::unordered_set<xrepl::StreamId>>
      cdcsdk_ineligible_tables_to_streams_ GUARDED_BY(cdcsdk_ineligible_table_removal_mutex_);

  std::unordered_map<TableId, std::unordered_set<xrepl::StreamId>> cdcsdk_tables_to_stream_map_
      GUARDED_BY(mutex_);

  // Maps a ReplicationSlotName to the xrepl::StreamId of the stream it belongs to. Present for
  // CDCSDK streams created from the YSQL syntax.
  std::unordered_map<ReplicationSlotName, xrepl::StreamId> cdcsdk_replication_slots_to_stream_map_
      GUARDED_BY(mutex_);

  using UniverseReplicationInfoMap =
      std::unordered_map<xcluster::ReplicationGroupId, scoped_refptr<UniverseReplicationInfo>>;
  UniverseReplicationInfoMap universe_replication_map_ GUARDED_BY(mutex_);

  // List of universe ids to universes that must be deleted
  std::deque<xcluster::ReplicationGroupId> universes_to_clear_ GUARDED_BY(mutex_);

  using UniverseReplicationBootstrapInfoMap = std::unordered_map<
      xcluster::ReplicationGroupId, scoped_refptr<UniverseReplicationBootstrapInfo>>;
  UniverseReplicationBootstrapInfoMap universe_replication_bootstrap_map_ GUARDED_BY(mutex_);

  std::deque<xcluster::ReplicationGroupId> replication_bootstraps_to_clear_ GUARDED_BY(mutex_);

  // mutex on should_send_consumer_registry_mutex_.
  mutable simple_spinlock should_send_consumer_registry_mutex_;
  // Should catalog manager resend latest consumer registry to tserver.
  std::unordered_map<TabletServerId, bool> should_send_consumer_registry_
      GUARDED_BY(should_send_consumer_registry_mutex_);

  // True when the cluster is a producer of a valid replication stream.
  std::atomic<bool> cdc_enabled_{false};

  // Cache of pg_yb_catalog_version served to tservers in heartbeat responses. Owns its own
  // synchronization and the ordering/reset invariants that tie its two writers together; see
  // pg_catalog_versions_cache.h.
  PgCatalogVersionsCache pg_catalog_versions_cache_;

  std::unique_ptr<cdc::CDCStateTable> cdc_state_table_;

  std::atomic<bool> pg_cron_service_created_{false};

  std::vector<FlagCallbackRegistration> flag_callbacks_;

  DISALLOW_COPY_AND_ASSIGN(CatalogManager);
};

}  // namespace master
}  // namespace yb
