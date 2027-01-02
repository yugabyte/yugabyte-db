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

#include <chrono>
#include <optional>
#include <tuple>

#include "yb/master/async_rpc_tasks.h"
#include "yb/master/catalog_loading_state.h"
#include "yb/master/catalog_manager.h"
#include "yb/master/master_ddl.pb.h"
#include "yb/master/master.h"
#include "yb/master/ysql/ysql_manager.h"
#include "yb/master/object_lock_info_manager.h"
#include "yb/master/scoped_leader_shared_lock.h"
#include "yb/master/sys_catalog.h"
#include "yb/master/xcluster/xcluster_manager_if.h"
#include "yb/master/ysql_ddl_verification_task.h"

#include "yb/rpc/scheduler.h"

#include "yb/util/format.h"
#include "yb/util/scope_exit.h"
#include "yb/util/status_format.h"
#include "yb/util/status_log.h"
#include "yb/util/string_util.h"
#include "yb/util/sync_point.h"

DEFINE_RUNTIME_bool(retry_if_ddl_txn_verification_pending, true,
    "Whether to retry a transaction if it fails verification.");

DEFINE_RUNTIME_int32(wait_for_ysql_ddl_verification_timeout_ms, 200,
    "Timeout in milliseconds to wait for YSQL DDL transaction verification to finish");

DEFINE_test_flag(bool, disable_ysql_ddl_txn_verification, false,
    "Simulates a condition where the background process that checks whether the YSQL transaction "
    "was a success or a failure is indefinitely delayed");

DEFINE_test_flag(int32, ysql_max_random_delay_before_ddl_verification_usecs, 0,
                  "Maximum #usecs to randomly sleep before verifying a YSQL DDL transaction");

DEFINE_test_flag(bool, pause_ddl_rollback, false, "Pause DDL rollback");

DEFINE_test_flag(bool, hang_on_ddl_verification_progress, false,
    "Used in tests to simulate a hang while checking ddl verification progress.");

DEFINE_test_flag(double, ysql_fail_probability_of_catalog_writes_by_ddl_verification, 0.0,
    "Inject random failure in sys catalog writes made by ddl transaction verification");

DEFINE_test_flag(double, ysql_ddl_rollback_failure_probability, 0.0,
    "Inject random failure of ddl rollback operations");

DEFINE_test_flag(double, ysql_ddl_verification_failure_probability, 0.0,
    "Inject random failure of ddl verification operations");

DEFINE_test_flag(bool, disable_release_object_locks_on_ddl_verification, false,
    "When set, skip release object lock rpcs to tservers triggered at the end of DDL verification, "
    "that release object locks acquired by the DDL.");

DEFINE_test_flag(int32, ysql_ddl_atomicity_alter_table_request_delay_ms, 0,
  "Inject delay before sending ALTER TABLE request as part of DDL atomicity rollback.");

DECLARE_bool(ysql_yb_enable_ddl_savepoint_support);
DECLARE_bool(enable_heartbeat_pg_catalog_versions_cache);

using namespace std::placeholders;
using std::shared_ptr;
using std::string;
using std::vector;

namespace yb::master {

namespace {

void AddTableIfAbsent(std::vector<TableInfoPtr>& tables, const TableInfoPtr& table) {
  if (std::none_of(tables.begin(), tables.end(), [&table](const auto& t) {
        return t->id() == table->id();
      })) {
    tables.push_back(table);
  }
}

struct RemovedPendingDdlCleanups {
  bool removed = false;
  // txn still has pending cleanups waiting for later schema versions.
  bool remaining = false;
};

// Removes txn's pending cleanups that wait for at most up_to_version, or all of txn's if unset.
Result<RemovedPendingDdlCleanups> RemovePendingDdlCleanups(
    SysTablesEntryPB& pb, const TransactionId& txn, std::optional<uint32_t> up_to_version) {
  RemovedPendingDdlCleanups result;
  auto& cleanups = *pb.mutable_ysql_ddl_txn_pending_cleanup();
  for (int i = 0; i < cleanups.size();) {
    const auto& cleanup = cleanups.Get(i);
    auto cleanup_txn = PendingDdlCleanupTxn(cleanup);
    if (!cleanup_txn.ok()) {
      // Unusable by any txn, so dropped while writing the table anyway.
      LOG(DFATAL) << "Dropping pending DDL cleanup with a bad txn id: " << cleanup_txn.status();
      cleanups.DeleteSubrange(i, 1);
      result.removed = true;
    } else if (*cleanup_txn != txn) {
      ++i;
    } else if (up_to_version && cleanup.schema_version() > *up_to_version) {
      result.remaining = true;
      ++i;
    } else {
      cleanups.DeleteSubrange(i, 1);
      result.removed = true;
    }
  }
  return result;
}

}  // namespace

Result<TransactionId> PendingDdlCleanupTxn(
    const SysTablesEntryPB::YsqlDdlTxnPendingCleanupPB& cleanup) {
  return FullyDecodeTransactionId(cleanup.transaction().transaction_id());
}

bool HasPendingDdlCleanup(const SysTablesEntryPB& pb, const TransactionId& txn) {
  for (const auto& cleanup : pb.ysql_ddl_txn_pending_cleanup()) {
    auto cleanup_txn = PendingDdlCleanupTxn(cleanup);
    if (!cleanup_txn.ok()) {
      LOG(DFATAL) << "Ignoring pending DDL cleanup with a bad txn id: " << cleanup_txn.status();
      continue;
    }
    if (*cleanup_txn == txn) {
      return true;
    }
  }
  return false;
}

/*
 * This file contains all the logic required for YSQL DDL transaction verification. This is done
 * by maintaining the verification state for every YSQL DDL transaction in
 * 'ysql_ddl_txn_verfication_state_map_'. Each transaction id is associated with a vector of tables
 * that it affects and has 2 states.
 * 1. txn_state: This indicates whether the transaction has finished, and whether it has
 *  committed or aborted. This is updated either when the poller in ysql_transaction_ddl finishes
 * or when PG sends a ReportYsqlDdlTxnStatus RPC.
 * 2. state: This indicates the state of the transaction verification. It can be one of the
 * following:
 *   a. kDdlInProgress: This indicates that the transaction is not finished yet.
 *   b. kDdlPostProcessing: This indicates that the transaction is finished and 'txn_state'
 *      can tell us whether the transaction is committed or aborted.
 *   c. kDdlPostProcessingFailed: This indicates due to any error (such as failure to schedule
 *      callbacks/could not get reply from the transaction coordinator) we could not perform the
 *      rollback/rollforward necessary. In this case, the tables remain with the DDL state on them.
 *      If a future DDL transaction tries to modify the same table, it will re-trigger the DDL
 *      verification if it sees that the transaction is in kDdlPostProcessingFailed. A master
 *      restart will also re-trigger the DDL verification.
 * If DDL transaction is verified successfully, it will be removed from the map. Note that DDL
 * transaction verificaion can thus be kicked off in 5 ways:
 * a) When a DDL is started, we kick off a poller through ysql_transaction_ddl that checks the
 *    transaction status and starts the DDL transaction verification once the transaction finishes.
 * b) When a DDL is finished, YSQL will send a ReportYsqlDdlTxnStatus RPC to the master with the
 *    status of the transaction. This will also trigger the DDL transaction verification.
 * c) YSQL sends IsYsqlDdlVerificationDone RPC to the master to check whether the DDL transaction
 *    verification is complete before returning to the client. This may also trigger DDL
 *    verification if the transaction is in kDdlPostProcessingFailed state.
 * d) When another DDL tries to modify the same table, it will trigger DDL verification if the
 *    old transaction is in kDdlPostProcessingFailed state.
 * e) When a DDL transaction is in kDdlPostProcessingFailed state, the master leader will
 *    re-trigger the DDL verification periodically via a background task.
*/
Status CatalogManager::ScheduleYsqlTxnVerification(
    const TableInfoPtr& table, const TransactionMetadata& txn,
    const LeaderEpoch& epoch) {

  bool new_transaction = CreateOrUpdateDdlTxnVerificationState(table, txn);

  if (FLAGS_TEST_disable_ysql_ddl_txn_verification) {
    LOG(INFO) << "Skip scheduling table " << table->ToString() << " for transaction verification "
              << "as TEST_disable_ysql_ddl_txn_verification is set";
    return Status::OK();
  }

  if (new_transaction) {
    return ScheduleVerifyTransaction(table, txn, epoch);
  }
  return Status::OK();
}

bool CatalogManager::CreateOrUpdateDdlTxnVerificationState(
    const TableInfoPtr& table, const TransactionMetadata& txn) {
  LockGuard lock(ddl_txn_verifier_mutex_);
  auto state = FindOrNull(ysql_ddl_txn_verfication_state_map_, txn.transaction_id);
  if (state) {
    // This transaction is already being verified. Add this table to the list of tables modified
    // by this transaction and return.
    LOG_IF(DFATAL, state->txn_state == TxnState::kCommitted)
        << "Transaction " << txn << " is already complete, but received request to verify table "
        << table;
    LOG(INFO) << "Enqueuing table " << table->ToString()
              << " to the list of tables being verified for transaction " << txn
              << ", txn_state: " << state->txn_state << ", state: " << state->state;
    // A table rebuilt from a pending cleanup may get new DDL from the same txn. Only those are
    // checked, so that adding a txn's tables stays linear.
    if (state->pending_cleanup_table_ids.contains(table->id())) {
      AddTableIfAbsent(state->tables, table);
    } else {
      state->tables.push_back(table);
    }
    return !std::exchange(state->verification_scheduled, true);
  }

  LOG(INFO) << "Enqueuing table " << table->ToString()
            << " for schema comparison for transaction " << txn;
  ysql_ddl_txn_verfication_state_map_.emplace(txn.transaction_id,
      YsqlDdlTransactionState{TxnState::kUnknown,
                              txn.status_tablet,
                              YsqlDdlVerificationState::kDdlInProgress,
                              {table}, {} /* processed_tables */, {} /* nochange_tables */,
                              ysql_ddl_txns_release_all_deferred_.erase(txn.transaction_id) > 0});
  return true;
}

Status CatalogManager::ScheduleVerifyTransaction(
    const TableInfoPtr& table, const TransactionMetadata& txn,
    const LeaderEpoch& epoch) {
  auto l = table->LockForRead();
  LOG(INFO) << "Enqueuing table for DDL transaction Verification: " << table->name()
            << " id: " << table->id() << " schema version: " << l->pb.version()
            << " for transaction " << txn;
  const string txn_id_pb = l->pb_transaction_id();
  auto when_done = [this, table, txn_id_pb, epoch](Result<std::optional<bool>> is_committed) {
    WARN_NOT_OK(YsqlTableSchemaChecker(table, txn_id_pb, is_committed, epoch),
                "YsqlTableSchemaChecker failed");
  };
  TableSchemaVerificationTask::CreateAndStartTask(
      *this, table, txn, std::move(when_done), sys_catalog_, master_->client_future(),
      *master_->messenger(), epoch, true /* ddl_atomicity_enabled */);
  return Status::OK();
}

Status CatalogManager::YsqlTableSchemaChecker(TableInfoPtr table,
                                              const string& pb_txn_id,
                                              Result<std::optional<bool>> is_committed,
                                              const LeaderEpoch& epoch) {
  if (!is_committed.ok()) {
    auto txn = VERIFY_RESULT(FullyDecodeTransactionId(pb_txn_id));
    LockGuard lock(ddl_txn_verifier_mutex_);
    auto verifier_state = FindOrNull(ysql_ddl_txn_verfication_state_map_, txn);
    if (!verifier_state) {
      VLOG(3) << "Transaction " << txn << " is already verified, ignoring";
      return Status::OK();
    }

    if (verifier_state->state == YsqlDdlVerificationState::kDdlPostProcessing) {
      // Verification is already in progress.
      VLOG(3) << "Transaction " << txn << " is already being verified, ignoring";
      return Status::OK();
    }
    verifier_state->state = YsqlDdlVerificationState::kDdlPostProcessingFailed;
    return STATUS_FORMAT(IllegalState,
        "Find Transaction Status for table $0 txn: $1 failed with $2",
        table->ToString(), txn, is_committed.status());
  }

  return YsqlDdlTxnCompleteCallback(table, pb_txn_id, is_committed.get(), epoch, __FUNCTION__);
}

bool CatalogManager::DeferObjectLockReleaseToDdlVerifier(
    const TransactionId& txn, bool release_all) {
  LockGuard lock(ddl_txn_verifier_mutex_);
  auto verifier_state = FindOrNull(ysql_ddl_txn_verfication_state_map_, txn);
  if (!verifier_state) {
    return false;
  }
  if (release_all) {
    verifier_state->release_all_deferred = true;
  }
  return true;
}

Status CatalogManager::YsqlDdlTxnCompleteCallback(TableInfoPtr table,
                                                  const string& pb_txn_id,
                                                  std::optional<bool> is_committed,
                                                  const LeaderEpoch& epoch,
                                                  const std::string& debug_caller_info) {
  SCHECK(!pb_txn_id.empty(), IllegalState,
      Format("YsqlDdlTxnCompleteCallback called without transaction id: $0", debug_caller_info));
  SleepFor(MonoDelta::FromMicroseconds(RandomUniformInt<int>(0,
    FLAGS_TEST_ysql_max_random_delay_before_ddl_verification_usecs)));

  auto txn = VERIFY_RESULT(FullyDecodeTransactionId(pb_txn_id));
  LOG(INFO) << "YsqlDdlTxnCompleteCallback for transaction "
            << txn << " is_committed: "
            << (is_committed.has_value() ? (*is_committed ? "true" : "false") : "nullopt")
            << ", debug_caller_info " << debug_caller_info;

  // Every caller has seen txn finish, so post-processing owes the release of its object locks.
  // Persisted before post-processing changes any table, so that it survives a master leader
  // change. It is launched only once txn's verification entry is gone.
  if (!FLAGS_TEST_disable_release_object_locks_on_ddl_verification &&
      HasDdlVerificationState(txn)) {
    auto s = object_lock_info_manager_->PersistReleaseLocksForTxn(txn, epoch);
    if (!s.ok()) {
      {
        LockGuard lock(ddl_txn_verifier_mutex_);
        auto* verifier_state = FindOrNull(ysql_ddl_txn_verfication_state_map_, txn);
        // A pass already post-processing txn persisted the release before it started. Otherwise
        // the periodic re-trigger of failed verification retries.
        if (verifier_state &&
            verifier_state->state != YsqlDdlVerificationState::kDdlPostProcessing) {
          verifier_state->state = YsqlDdlVerificationState::kDdlPostProcessingFailed;
        }
      }
      return s.CloneAndPrepend(
          Format("Failed to persist the release of the object locks of txn $0", txn));
    }
  }

  vector<TableInfoPtr> tables;
  std::unordered_set<TableId> processed_tables;
  {
    LockGuard lock(ddl_txn_verifier_mutex_);
    auto verifier_state = FindOrNull(ysql_ddl_txn_verfication_state_map_, txn);
    if (!verifier_state) {
      VLOG(3) << "Transaction " << txn << " is already verified, ignoring";
      return Status::OK();
    }

    auto state = verifier_state->state;
    auto txn_state = is_committed.has_value() ?
        (*is_committed ? TxnState::kCommitted : TxnState::kAborted) : TxnState::kNoChange;
    if (state == YsqlDdlVerificationState::kDdlPostProcessing) {
      // We used to return Status::OK() here on the grounds that the txn is
      // already being verified and we assumed verifier_state->tables represent
      // all of the tables involved in txn and they are taken care of by
      // calling YsqlDdlTxnCompleteCallbackInternal on each of them below.
      // However, verifier_state->tables may not include all of the tables
      // involved in txn. It is possible that a table is only added into the
      // txn after the txn is already in kDdlPostProcessing state. For example,
      // a txn involves three tables t1, t2, t3. After t1 and t2 are added to txn,
      // the txn is aborted due to some reason (e.g., conflict). In this case
      // YsqlDdlTxnCompleteCallbackInternal is only called on t1 and t2 and
      // the state is set to kDdlPostProcessing before t3 gets added. Later when
      // t3 gets added, if we return Status::OK() here, then t3 will never be
      // processed. Therefore we need to call YsqlDdlTxnCompleteCallbackInternal
      // to process t3. It is fine to reprocess t1 and t2, that will result in a
      // no-op, except for delete table operation for which we'll detect and avoid
      // reprocessing.
      // Some alter table DDL statements only increment table schema version and does not make
      // any table schema change, this is represented by TxnState::kNoChange. In this case
      // it does not matter whether the PG DDL transaction is committed or aborted.
      if (txn_state != verifier_state->txn_state &&
          txn_state != TxnState::kNoChange && verifier_state->txn_state != TxnState::kNoChange) {
        return STATUS_FORMAT(IllegalState, "Mismatch in txn_state for transaction $0", txn);
      }
    } else {
      if (verifier_state->txn_state != TxnState::kCommitted &&
          verifier_state->txn_state != TxnState::kAborted) {
        verifier_state->txn_state = txn_state;
      } else if (txn_state != verifier_state->txn_state) {
        // The outcome is already known (e.g. reported by PG) and a retry after a failed post
        // processing must not override it: schema comparison can be wrong once a newer DDL has
        // changed the table.
        LOG(WARNING) << "Using already known state " << verifier_state->txn_state
                     << " for transaction " << txn << " instead of " << txn_state
                     << ", debug_caller_info " << debug_caller_info;
        txn_state = verifier_state->txn_state;
        is_committed = txn_state == TxnState::kCommitted;
      }
      verifier_state->state = YsqlDdlVerificationState::kDdlPostProcessing;
    }
    tables = verifier_state->tables;
    processed_tables = verifier_state->processed_tables;
    if (txn_state == TxnState::kNoChange) {
      DCHECK(table);
      verifier_state->nochange_tables.insert(table->id());
    }

    // If we have used a table whose schema does not change for schema comparison, then we
    // cannot decide whether the transaction is committed or aborted. All we can tell is that
    // the transaction is terminated. In this case, if there are more tables in this
    // transaction, we should try to use another table to do the schema comparison.
    // For example, a DDL like "alter table mytable add constraint x_unique unique(x)"
    // does not change the table mytable's DocDB schema, but it creates a new index
    // x_unique in DocDB. We cannot use mytable to decide whether the transaction has
    // committed or aborted, but we can use x_unique for that purpose.
    if (!is_committed.has_value() &&
      // Try to find a table that may have its schema changed before/after the DDL.
        std::find_if(
          tables.cbegin(), tables.cend(), [verifier_state](const TableInfoPtr& table) {
            return !verifier_state->nochange_tables.contains(table->id());
          }) != tables.cend()) {
      // Set to kDdlPostProcessingFailed so we can restart the verification task next time,
      // where we will try to choose a different table.
      UpdateDdlVerificationStateUnlocked(txn, YsqlDdlVerificationState::kDdlPostProcessingFailed);
      return Status::OK();
    }
  }

  bool ddl_verification_success = true;
  for (auto& table : tables) {
    if (processed_tables.contains(table->id())) {
      VLOG(1) << "DDL already processed on table " << table->id();
      continue;
    }
    auto table_txn_id = table->LockForRead()->pb_transaction_id();
    // If the table is no longer involved in a DDL transaction, check if it waiting for a schema
    // version from the txn.
    // If yes, then it is still bound by the txn. Skip the RemoveDdlTransactionState operation as
    // it'll be done once the ALTER TABLE finishes (see HandleTabletSchemaVersionReport).
    // Otherwise, the txn has already completed.
    if (table_txn_id.empty()) {
      TEST_SYNC_POINT("CatalogManager::YsqlDdlTxnCompleteCallback:NoTxnIdOnTable");
      const auto ddl_txns_waiting_for_schema_version = table->GetDdlTxnsWaitingForSchemaVersion();
      auto schema_version_txn = std::find_if(
          ddl_txns_waiting_for_schema_version.cbegin(), ddl_txns_waiting_for_schema_version.cend(),
          [txn](const std::pair<int, TransactionId>& schema_version_txn) {
            return schema_version_txn.second == txn;
          });
      if (schema_version_txn != ddl_txns_waiting_for_schema_version.cend()) {
        LOG(INFO) << "table " << table->id() << " has no txn id but is waiting for "
                  << schema_version_txn->first << ". So it is still bound by txn " << txn;
        // The alter may never have been sent (e.g. the helper failed after committing the new
        // version), and this call resets a failed state, so resend it to avoid a hang.
        if (!SendAlterTableRequestInternal(table, TransactionId::Nil(), epoch).ok()) {
          ddl_verification_success = false;
        }
        continue;
      }

      // A pending cleanup is written before its wait is registered, and outlives the wait while a
      // failed finish is retried. Either way, the schema version report or the retry finishes it.
      if (HasPendingDdlCleanup(table->LockForRead()->pb, txn)) {
        LOG(INFO) << "table " << table->id() << " has a pending cleanup, so it is still bound by "
                  << "txn " << txn;
        continue;
      }
      LOG(INFO) << "table " << table->id() << " has no txn id"
                << " so is no longer bound by txn " << txn;
      RemoveDdlTransactionState(table->id(), {txn});
      continue;
    }
    // If the table is already involved in a new DDL transaction, then txn
    // has already completed. The table will be taken care of by the new
    // transaction.
    if (table_txn_id != pb_txn_id) {
      auto new_txn = VERIFY_RESULT(FullyDecodeTransactionId(table_txn_id));
      LOG(INFO) << "table " << table->id() << " has a new txn id " << new_txn
                << " and is no longer bound by txn " << txn;
      RemoveDdlTransactionState(table->id(), {txn});
      continue;
    }
    if (table->is_index() && is_committed.has_value() &&
        table->IsBeingDroppedDueToDdlTxn(pb_txn_id, *is_committed)) {
      // Skip an index that is already being deleted, or that is deleted along with its indexed
      // table: the indexed table is running, is being dropped by this transaction, and lists the
      // index. Any other index being dropped, including one whose indexed table is already gone,
      // is dropped on its own.
      const auto& indexed_table_id = table->indexed_table_id();
      auto indexed_table = GetTableInfo(indexed_table_id);
      const bool index_deletion_started = table->LockForRead()->started_deleting();
      TEST_SYNC_POINT("YsqlDdlTxnCompleteCallback::AfterIndexStateRead");
      const bool dropped_with_indexed_table =
          indexed_table && indexed_table->LockForRead()->is_running() &&
          indexed_table->IsBeingDroppedDueToDdlTxn(pb_txn_id, *is_committed) &&
          !indexed_table->GetIndexInfo(table->id()).table_id().empty();
      if (index_deletion_started || dropped_with_indexed_table) {
        LOG(INFO) << "Skipping DDL transaction verification for index " << table->ToString()
                  << " as it is already being deleted or is dropped together with its indexed "
                  << "table " << indexed_table_id;
        continue;
      }
    }

    if (RandomActWithProbability(FLAGS_TEST_ysql_ddl_verification_failure_probability)) {
      LOG(ERROR) << "Injected random failure for testing";
      ddl_verification_success = false;
      continue;
    }

    auto s = background_tasks_thread_pool_->SubmitFunc([this, table, txn, is_committed, epoch]() {
      auto s = YsqlDdlTxnCompleteCallbackInternal(table.get(), txn, is_committed, epoch);
      auto sync_point_arg = std::make_tuple(table.get(), &txn, &s);
      TEST_SYNC_POINT_CALLBACK(
          "YsqlDdlTxnCompleteCallback::TableVerificationDone", &sync_point_arg);
      if (!s.ok()) {
        LOG(WARNING) << "YsqlDdlTxnCompleteCallback failed for table " << table->ToString()
                     << " txn " << txn << ": " << s.ToString();
        UpdateDdlVerificationState(txn, YsqlDdlVerificationState::kDdlPostProcessingFailed);
      }
    });
    if (!s.ok()) {
      ddl_verification_success = false;
    }
  }
  if (!ddl_verification_success) {
    UpdateDdlVerificationState(txn, YsqlDdlVerificationState::kDdlPostProcessingFailed);
  }
  return Status::OK();
}

Status CatalogManager::ReportYsqlDdlTxnStatus(
    const ReportYsqlDdlTxnStatusRequestPB* req, ReportYsqlDdlTxnStatusResponsePB* resp,
    rpc::RpcContext* rpc, const LeaderEpoch& epoch) {
  DCHECK(req);
  const auto& req_txn = req->transaction_id();
  SCHECK(!req_txn.empty(), IllegalState,
      "Received ReportYsqlDdlTxnStatus request without transaction id");
  // Move the clock past the commit time before handling the DDL (see
  // HandleSuccessfulYsqlDdlTxn).
  if (req->has_propagated_hybrid_time()) {
    master_->clock()->Update(HybridTime(req->propagated_hybrid_time()));
  }
  // Ahead of the table verifier so that its failures cannot skip this. The publication DDL poller
  // covers if this call fails.
  WARN_NOT_OK(
      HandlePublicationDdlTxnCompletion(
          VERIFY_RESULT(FullyDecodeTransactionId(req_txn)), req->is_committed(), epoch),
      "Failed to apply the transaction outcome to publication DDL records");
  // When req->is_committed() is known (i.e., not kNoChange), the first argument table is not
  // needed.
  RETURN_NOT_OK(YsqlDdlTxnCompleteCallback(
      nullptr /* table */, req_txn, req->is_committed(), epoch, __FUNCTION__));

  if (FLAGS_enable_heartbeat_pg_catalog_versions_cache) {
    // Best effort refresh of catalog version cache. Bg task
    // will refresh it anyway.
    (void)RefreshPgCatalogVersionCache();
  }
  return Status::OK();
}

struct YsqlTableDdlTxnState {
  TableInfo* table;
  TableInfo::WriteLock& write_lock;
  LeaderEpoch epoch;
  TransactionId ddl_txn_id;
};

Status CatalogManager::YsqlDdlTxnCompleteCallbackInternal(
    TableInfo* table, const TransactionId& txn_id,
    std::optional<bool> success, const LeaderEpoch& epoch) {

  TEST_PAUSE_IF_FLAG(TEST_pause_ddl_rollback);

  const auto id = "table id: " + table->id();

  auto l = table->LockForWrite();
  if (!VERIFY_RESULT(l->is_being_modified_by_ddl_transaction(txn_id))) {
    // Transaction verification completed for this table.
    VLOG(3) << "Verification of transaction " << txn_id << " for " << id
            << " is already complete, ignoring";
    return Status::OK();
  }
  LOG_WITH_FUNC(INFO) << id << " for transaction " << txn_id
                      << ": Success: "
                      << (success.has_value() ? (*success ? "true" : "false") : "nullopt")
                      << " ysql_ddl_txn_verifier_state: "
                      << AsString(l->ysql_ddl_txn_verifier_state());

  // A table this transaction drops on commit, or created and drops on abort, can already be
  // deleting, for example an index deleted by the drop of its indexed table. Its drop is then
  // already under way.
  const bool txn_success = success.value_or(true);
  if (l->started_deleting() &&
      ((l->is_being_created_by_ysql_ddl_txn() && !txn_success) ||
       (l->is_being_deleted_by_ysql_ddl_txn() && txn_success))) {
    LOG_WITH_FUNC(INFO) << table->ToString() << " is already being deleted";
    TEST_SYNC_POINT_CALLBACK("YsqlDdlTxnCompleteCallbackInternal::AlreadyDeleting", table);
    return Status::OK();
  }

  auto& metadata = l.mutable_data()->pb;

  SCHECK(l->is_running(), Aborted,
         "Unexpected table state ($0), abandoning DDL rollback for $1",
         SysTablesEntryPB_State_Name(metadata.state()), table->ToString());

  auto txn_data = YsqlTableDdlTxnState {
    .table = table,
    .write_lock = l,
    .epoch = epoch,
    .ddl_txn_id = txn_id
  };

  if (success.has_value()) {
    if (*success) {
      RETURN_NOT_OK(HandleSuccessfulYsqlDdlTxn(txn_data));
    } else {
      RETURN_NOT_OK(HandleAbortedYsqlDdlTxn(txn_data));
    }
  } else {
    // If success is nullopt, it represents a transaction where all DDL statements are either that:
    // 1. only increments the schema version of the table without any table schema change.
    // 2. were ambiguous to determine and their commit or abort ends up with the same schema.
    //    example: BEGIN; CREATE TABLE; DROP TABLE; COMMIT or ROLLBACK;
    // We can choose either COMMIT or ABORT. It doesn't matter. So we choose COMMIT here.
    VLOG(3) << "Ysql DDL transaction " << txn_id << " for table " << table->ToString()
            << " is ambiguous, treating it as a success";
    RETURN_NOT_OK(HandleSuccessfulYsqlDdlTxn(txn_data));
  }
  return Status::OK();
}

Status CatalogManager::HandleSuccessfulYsqlDdlTxn(
    const YsqlTableDdlTxnState txn_data) {
  // The only DDL operations that roll-forward (i.e. take complete effect after commit) are DROP
  // TABLE and DROP COLUMN.
  auto& l = txn_data.write_lock;
  if (l->is_being_deleted_by_ysql_ddl_txn()) {
    return YsqlDdlTxnDropTableHelper(txn_data, /*success=*/true);
  }

  vector<string> cols_being_dropped;
  auto& mutable_pb = l.mutable_data()->pb;
  for (const auto& col : mutable_pb.schema().columns()) {
    if (col.marked_for_deletion()) {
        cols_being_dropped.push_back(col.name());
    }
  }

  // A nonconcurrently built index was populated inline by the CREATE INDEX transaction and is
  // finalized here, now that the transaction has committed (see IndexInfoPB.birth_time_state).
  // Online (backfilled) indexes are in BIRTH_TIME_PENDING_BACKFILL at this point and are finalized
  // when backfill completes, so they are skipped.
  const bool finalize_index_birth_time =
      txn_data.table->is_index() && l->pb.has_index_info() &&
      l->pb.index_info().birth_time_state() == IndexInfoPB::BIRTH_TIME_PENDING_DDL_COMMIT;
  if (finalize_index_birth_time) {
    // An inline build never retains delete markers; that is only done while backfilling.
    LOG_IF(DFATAL, l->pb.schema().table_properties().retain_delete_markers())
        << "Nonconcurrent index " << txn_data.table->ToString() << " retains delete markers";
    // Index tables have no columns marked for deletion, and the tablets are only updated below.
    LOG_IF(DFATAL, !cols_being_dropped.empty())
        << "Nonconcurrent index " << txn_data.table->ToString() << " has columns being dropped";
  }

  if (cols_being_dropped.empty()) {
    uint64_t index_birth_time = 0;
    if (finalize_index_birth_time) {
      auto* index_info = mutable_pb.mutable_index_info();
      // birth_time must be >= the commit time, so that reads before birth_time are rejected with
      // SnapshotTooOld and reads at/after it see the complete index. The commit time is picked by
      // the transaction coordinator. The master's clock is moved past it before this runs: by the
      // hybrid time propagated on ReportYsqlDdlTxnStatus, or, when the master polls the
      // transaction instead, by the GetTransactionStatus response (PollTransactionStatusBase).
      // xCluster automatic-mode targets get birth_time from the source (TODO(#33155)), so don't
      // stamp one there, but still mark it final so the target index becomes readable.
      if (!GetXClusterManager()->IsTableReplicationConsumer(txn_data.table->id())) {
        index_birth_time = master_->clock()->Now().ToUint64();
        index_info->set_birth_time(index_birth_time);
      }
      index_info->clear_birth_time_state();
      index_info->clear_birth_time_pending_txn_id();
    }
    RETURN_NOT_OK(ClearYsqlDdlTxnState(txn_data));
    // Propagate birth time related information so that the index starts accepting reads.
    // The DDL transaction state is already cleared, so a retry would not get here again: don't
    // fail on a single tablet, but try to reach all of them.
    // TODO(#37622): the master does not resend this if a tablet misses it (e.g. on master
    // failover). The tablet validator usually repairs that, but not if its single check ran
    // while the index was still pending.
    if (finalize_index_birth_time) {
      auto tablets = txn_data.table->GetTablets();
      if (!tablets.ok()) {
        LOG(WARNING) << "Failed to get tablets of " << txn_data.table->ToString()
                     << " to mark the non-concurrent index done: " << tablets.status();
        return Status::OK();
      }
      for (const auto& tablet : *tablets) {
        auto call = std::make_shared<AsyncMarkNonConcurrentIndexDone>(
            master_, AsyncTaskPool(), tablet, txn_data.table->id(), txn_data.epoch,
            index_birth_time);
        tablet->table()->AddTask(call);
        WARN_NOT_OK(
            ScheduleTask(call),
            Format("Failed to schedule marking the non-concurrent index done on $0",
                   tablet->tablet_id()));
      }
    }
    return Status::OK();
  }
  Schema current_schema;
  RETURN_NOT_OK(SchemaFromPB(mutable_pb.schema(), &current_schema));
  SchemaBuilder builder(current_schema);
  std::vector<DdlLogEntry> ddl_log_entries;

  for (const auto& col : cols_being_dropped) {
    RETURN_NOT_OK(builder.RemoveColumn(col));
    ddl_log_entries.emplace_back(
          master_->clock()->Now(),
          txn_data.table->id(),
          mutable_pb,
          Format("Drop column $0", col));
  }
  SchemaToPB(builder.Build(), mutable_pb.mutable_schema());
  return YsqlDdlTxnAlterTableHelper(
      txn_data, ddl_log_entries, /*success=*/true);
}

Status CatalogManager::HandleAbortedYsqlDdlTxn(const YsqlTableDdlTxnState txn_data) {
  return RollbackYsqlTxnDdlStates(
      txn_data, false /* is_rollback_to_subtxn */);
}

// Helper function to rollback DDL states for the given txn_data in the segment
// [rollback_till_ddl_state_index, ysql_ddl_txn_verifier_state().size())
Status CatalogManager::RollbackYsqlTxnDdlStates(
    const YsqlTableDdlTxnState txn_data, bool is_rollback_to_subtxn,
    int rollback_till_ddl_state_index) {
  auto& l = txn_data.write_lock;
  RSTATUS_DCHECK(
      rollback_till_ddl_state_index >= 0 &&
          rollback_till_ddl_state_index < l->ysql_ddl_txn_verifier_state().size(),
      IllegalState,
      Format(
          "Invalid start index $0 to rollback to for transaction $1",
          rollback_till_ddl_state_index, txn_data.ddl_txn_id));

  auto& mutable_pb = l.mutable_data()->pb;
  // A table can undergo DDL operations in the following order:
  // a. 0 or 1 CREATE TABLE
  // b. 0 or more ALTER TABLE
  // c. 0 or 1 DROP TABLE
  const bool table_created_in_txn_segment =
      mutable_pb.ysql_ddl_txn_verifier_state(rollback_till_ddl_state_index)
          .contains_create_table_op();
  const YsqlDdlTxnVerifierStatePB& first_ddl_state =
      mutable_pb.ysql_ddl_txn_verifier_state(rollback_till_ddl_state_index);
  if (table_created_in_txn_segment) {
    RSTATUS_DCHECK_EQ(
        rollback_till_ddl_state_index, 0, IllegalState,
        "Corrupt ysql_ddl_txn_verifier_state. A table creation could have only happened as part of "
        "the first sub-transaction of ysql_ddl_txn_verifier_state.");

    // This table was created in this aborted transaction segment. Drop the xCluster streams and the
    // table.
    RETURN_NOT_OK(YsqlDdlTxnDropTableHelper(txn_data, /*success=*/false, is_rollback_to_subtxn));

    return DropXClusterStreamsOfTables({txn_data.table->id()});
  }

  if (!first_ddl_state.contains_alter_table_op()) {
    // The first_ddl_state is neither a CREATE nor an ALTER. So it must be DELETE and a single such
    // state should be present.
    RSTATUS_DCHECK(
        first_ddl_state.contains_drop_table_op(), IllegalState,
        Format(
            "Corrupt ysql_ddl_txn_verifier_state. "
            "$0 index unexpectedly doesn't include a drop table operation.",
            rollback_till_ddl_state_index));
    DCHECK_EQ(
        mutable_pb.ysql_ddl_txn_verifier_state_size(), rollback_till_ddl_state_index + 1);
    return ClearYsqlDdlTxnState(txn_data, rollback_till_ddl_state_index, /*is_success=*/false);
  }

  // There might be more than one YsqlDdlTxnVerifierStatePB with alter table op but since we are
  // rolling back the transaction, we need the schema of the table at the start of the transaction
  // which is stored in the previous_schema field of the first ddl state.
  DCHECK(first_ddl_state.contains_alter_table_op());
  std::vector<DdlLogEntry> ddl_log_entries;
  ddl_log_entries.emplace_back(
      master_->clock()->Now(),
      txn_data.table->id(),
      mutable_pb,
      is_rollback_to_subtxn ? "Rollback of SubTransactions" : "Rollback of DDL Transaction");
  mutable_pb.mutable_schema()->CopyFrom(first_ddl_state.previous_schema());
  const string new_table_name = first_ddl_state.previous_table_name();
  mutable_pb.set_name(new_table_name);
  if (first_ddl_state.has_previous_next_column_id()) {
    mutable_pb.set_next_column_id(first_ddl_state.previous_next_column_id());
  }
  return YsqlDdlTxnAlterTableHelper(
      txn_data, ddl_log_entries, /*success=*/false,
      rollback_till_ddl_state_index, is_rollback_to_subtxn);
}

void RemoveDdlTxnVerifierStateFromIndex(
    SysTablesEntryPB& table_pb, int rollback_till_ddl_state_index) {
  for (int idx = table_pb.ysql_ddl_txn_verifier_state_size() - 1;
       idx >= rollback_till_ddl_state_index; idx--) {
    table_pb.mutable_ysql_ddl_txn_verifier_state()->RemoveLast();
  }
}

Status CatalogManager::ClearYsqlDdlTxnState(
    const YsqlTableDdlTxnState txn_data, int rollback_till_ddl_state_index, bool is_success) {
  auto& pb = txn_data.write_lock.mutable_data()->pb;
  VLOG(3) << "Clearing ysql_ddl_txn_verifier_state from table "
          << txn_data.table->id() << ", txn_id: " << txn_data.ddl_txn_id
          << ", rollback_till_ddl_state_index: " << rollback_till_ddl_state_index;

  auto final_cleanup = rollback_till_ddl_state_index == 0;
  if (final_cleanup) {
    pb.clear_ysql_ddl_txn_verifier_state();
    pb.clear_transaction();

    // Don't clean up xCluster metadata unless the DDLs succeed since retries will still need
    // this metadata.
    if (is_success) {
      RETURN_NOT_OK(GetXClusterManager()->ClearXClusterFieldsAfterYsqlDDL(
          txn_data.table, pb, txn_data.epoch));
    }
  } else {
    // Only a part of the ysql_ddl_txn_verifier_state needs to be cleared.
    // Represents a rollback to a sub-transaction.
    RemoveDdlTxnVerifierStateFromIndex(pb, rollback_till_ddl_state_index);
  }

  const bool xcluster_has_pending_wal_anchor_deletion =
      pb.has_xcluster_pending_wal_anchor_deletion_source_table_id();
  // An earlier savepoint rollback of the same txn may still wait for a schema version on this
  // table. The table then stays in the txn's entry until that cleanup finishes.
  const bool cleanup_pending = HasPendingDdlCleanup(pb, txn_data.ddl_txn_id);

  RETURN_NOT_OK(sys_catalog_->Upsert(txn_data.epoch, txn_data.table));
  if (RandomActWithProbability(
      FLAGS_TEST_ysql_fail_probability_of_catalog_writes_by_ddl_verification)) {
    return STATUS(InternalError, "Injected random failure for testing.");
  }
  txn_data.write_lock.Commit();
  if (xcluster_has_pending_wal_anchor_deletion) {
    GetXClusterManager()->MarkWalAnchorDeletionPending(txn_data.table->id());
  }
  if (final_cleanup) {
    if (!cleanup_pending) {
      RemoveDdlTransactionState(txn_data.table->id(), {txn_data.ddl_txn_id});
    }
  } else {
    RemoveDdlRollbackToSubTxnState(txn_data.table->id(), txn_data.ddl_txn_id);
  }
  return Status::OK();
}

Status CatalogManager::YsqlDdlTxnAlterTableHelper(const YsqlTableDdlTxnState txn_data,
                                                  const std::vector<DdlLogEntry>& ddl_log_entries,
                                                  bool success,
                                                  int rollback_till_ddl_state_index,
                                                  bool is_rollback_to_subtxn) {
  RSTATUS_DCHECK(
      rollback_till_ddl_state_index == 0 || FLAGS_ysql_yb_enable_ddl_savepoint_support,
      InternalError, "Unexpected value of rollback_till_ddl_state_index");

  auto& table_pb = txn_data.write_lock.mutable_data()->pb;
  const int target_schema_version = table_pb.version() + 1;
  table_pb.set_version(target_schema_version);
  table_pb.set_updates_only_index_permissions(false);
  table_pb.set_state(SysTablesEntryPB::ALTERING);
  table_pb.set_state_msg(
    Format("Alter table version=$0 ts=$1", table_pb.version(), LocalTimeAsString()));

  auto final_cleanup = rollback_till_ddl_state_index == 0;
  if (final_cleanup) {
    VLOG(3) << "Clearing all ysql_ddl_txn_verifier_state from table " << txn_data.table->id()
            << ", txn_id: " << txn_data.ddl_txn_id;
    auto* pending_cleanup = table_pb.add_ysql_ddl_txn_pending_cleanup();
    *pending_cleanup->mutable_transaction() = table_pb.transaction();
    pending_cleanup->set_schema_version(target_schema_version);
    // Only a savepoint rollback post-processes a txn that is still running.
    pending_cleanup->set_txn_finished(!is_rollback_to_subtxn);
    table_pb.clear_ysql_ddl_txn_verifier_state();
    table_pb.clear_transaction();
  } else {
    VLOG(3) << "Clearing ysql_ddl_txn_verifier_state from index: "
            << rollback_till_ddl_state_index << " for table: " << txn_data.table->id()
            << ", txn_id: " << txn_data.ddl_txn_id;
    RemoveDdlTxnVerifierStateFromIndex(table_pb, rollback_till_ddl_state_index);
  }

  // Update sys-catalog with the new table schema.
  RETURN_NOT_OK(UpdateSysCatalogWithNewSchema(
        txn_data.table,
        ddl_log_entries,
        txn_data.epoch,
        nullptr /* resp */));

  if (RandomActWithProbability(
      FLAGS_TEST_ysql_fail_probability_of_catalog_writes_by_ddl_verification)) {
    return STATUS(InternalError, "Injected random failure for testing.");
  }

  txn_data.write_lock.Commit();

  auto table = txn_data.table;
  if (final_cleanup) {
    // Enqueue this transaction to be notified when the alter operation is updated.
    table->AddDdlTxnWaitingForSchemaVersion(target_schema_version, txn_data.ddl_txn_id);
  } else {
    table->AddDdlTxnForRollbackToSubTxnWaitingForSchemaVersion(
        target_schema_version, txn_data.ddl_txn_id);
  }

  TEST_SYNC_POINT("CatalogManager::YsqlDdlTxnAlterTableHelper:AfterClearYsqlDdlTxnState");

  auto action = success ? "roll forward"
                        : (final_cleanup ? "rollback" : "rollback to sub-transaction");
  LOG(INFO) << "Sending Alter Table request as part of " << action << " for table "
            << table->name();
  if (RandomActWithProbability(FLAGS_TEST_ysql_ddl_rollback_failure_probability)) {
    return STATUS(InternalError, "Injected random failure for testing.");
  }
  TEST_SYNC_POINT("CatalogManager::YsqlDdlTxnAlterTableHelper:SendAlterTableRequestInternal");
  if (FLAGS_TEST_ysql_ddl_atomicity_alter_table_request_delay_ms > 0) {
    LOG(INFO) << "Sleeping for " << FLAGS_TEST_ysql_ddl_atomicity_alter_table_request_delay_ms
              << "ms before sending Alter Table request";
    SleepFor(
        MonoDelta::FromMilliseconds(FLAGS_TEST_ysql_ddl_atomicity_alter_table_request_delay_ms));
  }
  return SendAlterTableRequestInternal(table, TransactionId::Nil(), txn_data.epoch);
}

Status CatalogManager::YsqlDdlTxnDropTableHelper(
    const YsqlTableDdlTxnState txn_data, bool success, bool is_rollback_to_subtxn) {
  // TableInfo::ysql_ddl_txn_verifier_state and TableInfo::transaction are cleared once all tablets
  // are deleted (in CheckTableDeleted).
  auto table = txn_data.table;
  txn_data.write_lock.Commit();
  DeleteTableRequestPB dtreq;
  DeleteTableResponsePB dtresp;

  dtreq.mutable_table()->set_table_name(table->name());
  dtreq.mutable_table()->set_table_id(table->id());
  dtreq.set_is_index_table(table->is_index());
  auto action =
      success ? "roll forward" : (is_rollback_to_subtxn ? "rollback to sub-txn" : "rollback");
  LOG(INFO) << "Delete table " << table->id() << " as part of " << action
            << " with is_rollback_to_subtxn: " << is_rollback_to_subtxn;

  if (RandomActWithProbability(FLAGS_TEST_ysql_ddl_rollback_failure_probability)) {
    return STATUS(InternalError, "Injected random failure for testing.");
  }
  // Mark that we have called delete table on this table.
  if (!is_rollback_to_subtxn) {
    LockGuard lock(ddl_txn_verifier_mutex_);
    auto verifier_state = FindOrNull(ysql_ddl_txn_verfication_state_map_, txn_data.ddl_txn_id);
    if (!verifier_state) {
      VLOG(3) << "Transaction " << txn_data.ddl_txn_id << " is already verified, ignoring";
      return Status::OK();
    }
    if (verifier_state->processed_tables.contains(table->id())) {
      VLOG(1) << "Delete table already called on table " << table->id()
              << " in txn " << txn_data.ddl_txn_id;
      return Status::OK();
    }
    verifier_state->processed_tables.insert(table->id());
  }

  return DeleteTableInternal(&dtreq, &dtresp, nullptr /* rpc */, txn_data.epoch);
}

Status CatalogManager::IsYsqlDdlVerificationDone(
    const IsYsqlDdlVerificationDoneRequestPB* req, IsYsqlDdlVerificationDoneResponsePB* resp,
    rpc::RpcContext* rpc, const LeaderEpoch& epoch) {

  if (FLAGS_TEST_hang_on_ddl_verification_progress) {
    TEST_SYNC_POINT("YsqlDdlHandler::IsYsqlDdlVerificationDone:Fail");
  }

  auto txn = VERIFY_RESULT(TransactionMetadata::FromPB(req->transaction()));
  const auto& req_txn = txn.transaction_id;
  SCHECK(!FLAGS_TEST_pause_ddl_rollback, InvalidArgument,
      "DDL Rollback is paused for txn $0", txn.transaction_id);

  bool is_done = false;
  {
    LockGuard lock(ddl_txn_verifier_mutex_);
    is_done = !ysql_ddl_txn_verfication_state_map_.contains(req_txn) &&
              !HasPublicationDdlState(req_txn);
  }
  resp->set_done(is_done);
  VLOG(1) << "Received IsYsqlDdlVerificationDone request for transaction " << req_txn
          << " responding with " << (is_done ? "true" : "false");
  WARN_NOT_OK(TriggerDdlVerificationIfNeeded(txn, epoch),
              Format("Failed to re-trigger DDL verification for transaction $0", req_txn));
  return Status::OK();
}

void CatalogManager::UpdateDdlVerificationStateUnlocked(const TransactionId& txn,
                                                        YsqlDdlVerificationState state) {
  auto verifier_state = FindOrNull(ysql_ddl_txn_verfication_state_map_, txn);
  if (verifier_state) {
    LOG(INFO) << "Updating the verification state for " << txn << " to " << state;
    verifier_state->state = state;
  }
}
void CatalogManager::UpdateDdlVerificationState(const TransactionId& txn,
                                                YsqlDdlVerificationState state) {
  LockGuard lock(ddl_txn_verifier_mutex_);
  UpdateDdlVerificationStateUnlocked(txn, state);
}

void CatalogManager::HandleAlterTableTaskFailed(const TableInfo& table) {
  const auto waiting_txns = table.GetDdlTxnsWaitingForSchemaVersion();
  if (waiting_txns.empty()) {
    return;
  }
  LockGuard lock(ddl_txn_verifier_mutex_);
  for (const auto& [schema_version, txn] : waiting_txns) {
    auto verifier_state = FindOrNull(ysql_ddl_txn_verfication_state_map_, txn);
    if (verifier_state && verifier_state->state == YsqlDdlVerificationState::kDdlPostProcessing) {
      LOG(INFO) << "Alter of table " << table.id() << " to schema version " << schema_version
                << " gave up, marking txn " << txn << " for re-verification";
      verifier_state->state = YsqlDdlVerificationState::kDdlPostProcessingFailed;
    }
  }
}

void CatalogManager::UpdateDdlRollbackToSubTxnStateUnlocked(
    const TransactionId& txn, const SubTransactionId sub_txn_id,
    YsqlDdlSubTransactionRollbackState state) {
  auto current_state = FindOrNull(ysql_ddl_txn_undergoing_subtransaction_rollback_map_, txn);
  if (current_state && current_state->sub_txn == sub_txn_id) {
    LOG(INFO) << "Updating the rollback to sub-transaction state for " << txn
              << ", sub_transaction_id: " << sub_txn_id << " to " << state;
    current_state->state = state;
  }
}

void CatalogManager::UpdateDdlRollbackToSubTxnState(
    const TransactionId& txn, const SubTransactionId sub_txn_id,
    YsqlDdlSubTransactionRollbackState state) {
  LockGuard lock(ddl_txn_verifier_mutex_);
  UpdateDdlRollbackToSubTxnStateUnlocked(txn, sub_txn_id, state);
}

void CatalogManager::RemoveDdlTransactionStateUnlocked(
    const TableId& table_id, const std::vector<TransactionId>& txn_ids) {
  if (txn_ids.size() == 0) {
    return;
  }
  for (const auto& txn_id : txn_ids) {
    auto iter = ysql_ddl_txn_verfication_state_map_.find(txn_id);
    if (iter == ysql_ddl_txn_verfication_state_map_.end()) {
      continue;
    }
    LOG(INFO) << "Removing " << table_id << " from DDL Verification state for " << txn_id;
    auto& tables = iter->second.tables;
    const auto num_tables = std::erase_if(tables,
        [&table_id](const TableInfoPtr& table) {
          return table->id() == table_id;
    });
    DCHECK_LE(num_tables, 1);

    // If savepoint support is enabled, also delete from the
    // ysql_ddl_txn_undergoing_subtransaction_rollback_map_ map since the entire
    // txn is going away for the table.
    if (FLAGS_ysql_yb_enable_ddl_savepoint_support) {
      RemoveDdlRollbackToSubTxnStateUnlocked(table_id, txn_id);
    }

    if (tables.empty()) {
      // A rollback to savepoint can undo every DDL of a txn that is still running (txn_state is
      // kUnknown until the verifier sees the txn finish; state is no signal, since a failed
      // verification task can set kDdlPostProcessingFailed while the txn runs). Such a txn still
      // holds its object locks and releases them itself when it finishes, unless a previous
      // release-all from it was already dropped because this entry existed.
      const bool release_locks =
          iter->second.txn_state != TxnState::kUnknown || iter->second.release_all_deferred;
      LOG(INFO) << "Erasing DDL Verification state for " << txn_id << ", "
                << (release_locks ? "releasing its object locks"
                                  : "txn is still running, deferring its object lock release");
      ysql_ddl_txn_verfication_state_map_.erase(iter);
      // At this point, we can be sure that the docdb schema changes have been applied.
      // For instance, consider the case of an ALTER.
      // 1. Either the alter waits inline successfully before issuing the commit,
      // 2. or when the above times out, this branch is involed by the multi step
      //    TableSchemaVerificationTask's callback post the schema changes have been applied.
      if (release_locks) {
        ScheduleReleaseObjectLocks(txn_id);
      }
    } else {
      VLOG(1) << "DDL Verification state for " << txn_id << " has "
              << tables.size() << " tables remaining";
    }
  }
}

void CatalogManager::RemoveDdlTransactionState(
    const TableId& table_id, const std::vector<TransactionId>& txn_ids) {
  LockGuard lock(ddl_txn_verifier_mutex_);
  RemoveDdlTransactionStateUnlocked(table_id, txn_ids);
}


bool CatalogManager::HasDdlVerificationState(const TransactionId& txn) const {
  LockGuard lock(ddl_txn_verifier_mutex_);
  return ysql_ddl_txn_verfication_state_map_.contains(txn);
}

Status CatalogManager::FinishPendingDdlCleanup(
    const TableInfoPtr& table, const TransactionId& txn, const LeaderEpoch& epoch,
    std::optional<uint32_t> reported_version) {
  bool keep_in_entry = false;
  {
    auto l = table->LockForWrite();
    // After a savepoint rollback, the same txn may have changed the table again, or left another
    // cleanup waiting for a later schema version. The table then stays in the txn's entry.
    const auto& table_txn_id = l->pb_transaction_id();
    keep_in_entry =
        !table_txn_id.empty() && VERIFY_RESULT(FullyDecodeTransactionId(table_txn_id)) == txn;
    auto removed =
        VERIFY_RESULT(RemovePendingDdlCleanups(l.mutable_data()->pb, txn, reported_version));
    keep_in_entry |= removed.remaining;
    if (removed.removed) {
      RETURN_NOT_OK(sys_catalog_->Upsert(epoch, table));
      l.Commit();
    }
  }
  if (!keep_in_entry) {
    RemoveDdlTransactionState(table->id(), {txn});
  }
  return Status::OK();
}

void CatalogManager::ScheduleFinishPendingDdlCleanup(
    const TableInfoPtr& table, const TransactionId& txn, const LeaderEpoch& epoch,
    std::optional<uint32_t> reported_version) {
  constexpr auto kRetryDelay = std::chrono::seconds(1);
  Scheduler().Schedule([this, table, txn, epoch, reported_version](const Status& status) {
    if (!status.ok()) {
      return;
    }
    auto finish = [this, table, txn, epoch, reported_version]() {
      {
        SCOPED_LEADER_SHARED_LOCK(l, this);
        if (!l.IsInitializedAndIsLeader() || l.epoch() != epoch) {
          return;
        }
      }
      auto s = FinishPendingDdlCleanup(table, txn, epoch, reported_version);
      if (s.IsCorruption()) {
        LOG(DFATAL) << "Giving up on the DDL cleanup of txn " << txn << " for table "
                    << table->ToString() << ": " << s;
      } else if (!s.ok()) {
        LOG(WARNING) << "Failed to finish the DDL cleanup of txn " << txn << " for table "
                     << table->ToString() << ", will retry: " << s;
        ScheduleFinishPendingDdlCleanup(table, txn, epoch, reported_version);
      }
    };
    auto s = background_tasks_thread_pool_->SubmitFunc(std::move(finish));
    if (!s.ok()) {
      // Nothing else retries it. On shutdown the scheduler ends this loop with a bad status.
      LOG(WARNING) << "Failed to submit the DDL cleanup of txn " << txn << ", will retry: " << s;
      ScheduleFinishPendingDdlCleanup(table, txn, epoch, reported_version);
    }
  }, kRetryDelay);
}

void CatalogManager::FinishDdlCleanupsWaitingForSchemaVersion(
    const TableInfoPtr& table, uint32_t version, const LeaderEpoch& epoch) {
  for (const auto& txn : table->EraseDdlTxnsWaitingForSchemaVersion(version)) {
    // Off the tablet report path, since it writes to the sys catalog.
    auto finish = [this, table, txn, epoch, version]() {
      auto s = FinishPendingDdlCleanup(table, txn, epoch, version);
      if (!s.ok()) {
        // Not left to a later report, which may not come once every tablet has reported.
        LOG(WARNING) << "Failed to finish the DDL cleanup of txn " << txn << " for table "
                     << table->ToString() << ", will retry: " << s;
        ScheduleFinishPendingDdlCleanup(table, txn, epoch, version);
      }
    };
    if (!background_tasks_thread_pool_->SubmitFunc(std::move(finish)).ok()) {
      ScheduleFinishPendingDdlCleanup(table, txn, epoch, version);
    }
  }
}

void CatalogManager::MarkRebuiltDdlTxnFinished(const TransactionId& txn) {
  LockGuard lock(ddl_txn_verifier_mutex_);
  auto* verifier_state = FindOrNull(ysql_ddl_txn_verfication_state_map_, txn);
  if (!verifier_state || verifier_state->txn_state != TxnState::kUnknown) {
    return;
  }
  // A table with DDL state is verified by its own task, which sets the txn's real outcome.
  for (const auto& table : verifier_state->tables) {
    if (!table->LockForRead()->pb_transaction_id().empty()) {
      return;
    }
  }
  // Only pending cleanups remain, so the outcome no longer matters. kDdlPostProcessing lets a
  // failed alter mark the entry for the periodic re-trigger, which resends it.
  verifier_state->txn_state = TxnState::kNoChange;
  verifier_state->state = YsqlDdlVerificationState::kDdlPostProcessing;
}

Status CatalogManager::LoadPendingDdlCleanup(
    const TableInfoPtr& table,
    const SysTablesEntryPB::YsqlDdlTxnPendingCleanupPB& pending_cleanup,
    bool table_is_altering, SysCatalogLoadingState* state) {
  auto txn = VERIFY_RESULT(TransactionMetadata::FromPB(pending_cleanup.transaction()));
  {
    LockGuard lock(ddl_txn_verifier_mutex_);
    auto [it, inserted] = ysql_ddl_txn_verfication_state_map_.try_emplace(
        txn.transaction_id,
        YsqlDdlTransactionState{TxnState::kUnknown,
                                txn.status_tablet,
                                YsqlDdlVerificationState::kDdlInProgress,
                                {} /* tables */, {} /* processed_tables */,
                                {} /* nochange_tables */});
    auto& verifier_state = it->second;
    if (inserted) {
      verifier_state.verification_scheduled = false;
    }
    AddTableIfAbsent(verifier_state.tables, table);
    verifier_state.pending_cleanup_table_ids.insert(table->id());
  }
  // A finished txn's release is already persisted and is launched once the entry is gone. A txn
  // still running releases its locks itself, and a release-all it sent the previous master leader
  // was persisted when it was deferred.
  if (pending_cleanup.txn_finished()) {
    // Decided after every table is loaded, since a table of the txn that still has DDL state must
    // be verified to learn the txn's outcome.
    state->AddPostLoadTask(
        [this, txn_id = txn.transaction_id] { MarkRebuiltDdlTxnFinished(txn_id); },
        "Mark rebuilt DDL txn finished for table " + table->ToString());
  }
  LOG(INFO) << "Rebuilt the DDL cleanup of txn " << txn << " for table " << table->ToString()
            << ", waiting for schema version " << pending_cleanup.schema_version();
  if (table_is_altering) {
    table->AddDdlTxnWaitingForSchemaVersion(pending_cleanup.schema_version(), txn.transaction_id);
  } else {
    // The schema version was reported before the cleanup finished.
    state->AddPostLoadTask(
        [this, table, txn_id = txn.transaction_id, epoch = state->epoch] {
          ScheduleFinishPendingDdlCleanup(table, txn_id, epoch, std::nullopt);
        },
        "Finish DDL cleanup for table " + table->ToString());
  }
  return Status::OK();
}

void CatalogManager::RemoveDdlRollbackToSubTxnStateUnlocked(
    const TableId& table_id, TransactionId txn_id) {
  auto iter = ysql_ddl_txn_undergoing_subtransaction_rollback_map_.find(txn_id);
  if (iter == ysql_ddl_txn_undergoing_subtransaction_rollback_map_.end()) {
    return;
  }

  LOG(INFO) << "Removing " << table_id << " from DDL rollback to sub-transaction state for "
            << txn_id;

  auto& indexes_skipped_due_to_base_table_deletion =
      iter->second.indexes_skipped_due_to_base_table_deletion;
  if (indexes_skipped_due_to_base_table_deletion.erase(table_id) > 0) {
    VLOG(1) << "Removed " << table_id << " from indexes_skipped_due_to_base_table_deletion for "
            << txn_id;
  }

  auto& tables = iter->second.tables;
  const auto num_tables = std::erase_if(
      tables, [&table_id](const TableInfoPtr& table) { return table->id() == table_id; });
  DCHECK_LE(num_tables, 1);
  if (tables.empty() && indexes_skipped_due_to_base_table_deletion.empty()) {
    LOG(INFO) << "Erasing DDL rollback to sub-transaction state " << txn_id;
    ysql_ddl_txn_undergoing_subtransaction_rollback_map_.erase(iter);
  } else {
    VLOG(1) << "DDL rollback to sub-transaction for " << txn_id << " has " << tables.size()
            << " tables and " << indexes_skipped_due_to_base_table_deletion.size()
            << " indexes skipped due to base table deletion remaining";
  }
}

void CatalogManager::RemoveDdlRollbackToSubTxnState(const TableId& table_id, TransactionId txn_id) {
  LockGuard lock(ddl_txn_verifier_mutex_);
  RemoveDdlRollbackToSubTxnStateUnlocked(table_id, txn_id);
}

Status CatalogManager::TriggerDdlVerificationIfNeeded(
    const TransactionMetadata& txn, const LeaderEpoch& epoch) {
  if (FLAGS_TEST_disable_ysql_ddl_txn_verification) {
    LOG(INFO) << "Skip transaction verification as TEST_disable_ysql_ddl_txn_verification is set";
    return Status::OK();
  }

  TableInfoPtr table;
  {
    LockGuard lock(ddl_txn_verifier_mutex_);
    auto verifier_state = FindOrNull(ysql_ddl_txn_verfication_state_map_, txn.transaction_id);
    if (!verifier_state) {
      VLOG(3) << "Not triggering Ddl Verification as transaction already completed " << txn;
      return Status::OK();
    }

    auto state = verifier_state->state;
    if (state != YsqlDdlVerificationState::kDdlPostProcessingFailed) {
      VLOG(3) << "Not triggering Ddl Verification as it is in progress " << txn
              << ", txn_state: " << verifier_state->txn_state
              << ", state: " << verifier_state->state;
      return Status::OK();
    }

    // A table whose txn id is cleared (e.g. one with only a pending cleanup) has no DDL state to
    // verify, so such tables only need their alters resent. Read once, since a concurrent commit
    // can clear a table's txn id at any time and both decisions below must see the same view.
    std::vector<TableInfoPtr> verifiable_tables;
    for (const auto& t : verifier_state->tables) {
      if (!t->LockForRead()->pb_transaction_id().empty()) {
        verifiable_tables.push_back(t);
      }
    }
    const bool no_table_to_verify = verifiable_tables.empty();
    if (no_table_to_verify || verifier_state->txn_state == TxnState::kCommitted ||
        verifier_state->txn_state == TxnState::kAborted ||
        (verifier_state->txn_state == TxnState::kNoChange && verifier_state->tables.size() == 1)) {
      // (1) For kCommitted and kAborted, we already know whether this transaction is a success or
      // a failure.
      // (2) For kNoChange, if there is only one table involved then we know its DocDB
      // schema does not change so whether we treat it as kCommitted or kAborted does not matter.
      // In both cases, we don't need to poll the transaction coordinator at this point. We can
      // simply invoke post DDL verification directly.
      // When txn_state is kNoChange and there are multiple tables involved, we want to use
      // another table to do schema comparison which can yield kCommitted or kAborted.
      std::optional<bool> is_committed = std::nullopt;
      if (verifier_state->txn_state == TxnState::kCommitted) {
        is_committed = true;
      } else if (verifier_state->txn_state == TxnState::kAborted) {
        is_committed = false;
      }
      std::vector<TableId> table_ids;
      std::vector<TableId> remove_table_ids;
      for (const auto& table : verifier_state->tables) {
        table_ids.push_back(table->id());
        auto pb_txn_id = table->LockForRead()->pb_transaction_id();
        if (pb_txn_id.empty()) {
          // The table involved in ddl transaction txn_id has already finalized
          // with a new schema version, but verifier_state for txn_id isn't
          // cleared which implies the new schema version has not reached
          // all of its tablets yet. Call SendAlterTableRequestInternal to
          // sync them up. If fails, reschedule TriggerDdlVerificationIfNeeded
          // with a delay.
          auto s = SendAlterTableRequestInternal(table, TransactionId::Nil(), epoch);
          if (!s.ok()) {
            LOG(WARNING) << "SendAlterTableRequestInternal failed, table: " << table->id();
            ScheduleTriggerDdlVerificationIfNeeded(txn, epoch, 500 /* delay_ms */);
          }
          continue;
        }
        auto txn_id = CHECK_RESULT(FullyDecodeTransactionId(pb_txn_id));
        if (txn_id != txn.transaction_id) {
          // This can happen when the table schema has already finalized, but
          // the table's verifier state hasn't been cleared from DDL
          // transaction txn.transaction_id yet which means it is still waiting
          // for the finalized schema version to reach all of its tablets.
          // However the table is now involved with a new DDL transaction
          // txn_id, which represents a new DDL transaction that happens after
          // the already finalized DDL transaction txn.transaction_id.
          // In this case we clear the table from txn.transaction_id.
          // The new DDL transaction txn_id will take care of syncing up the
          // table's schema version with its tablets.
          LOG(WARNING) << "pb_txn_id " << txn_id << " on table " << table->id()
                       << " differs from txn.transaction_id " << txn.transaction_id;
          remove_table_ids.push_back(table->id());
          continue;
        }
        return background_tasks_thread_pool_->SubmitFunc([this, table, pb_txn_id, is_committed,
                                                          epoch,
                                                          debug_caller_info = __FUNCTION__]() {
          WARN_NOT_OK(
              YsqlDdlTxnCompleteCallback(table, pb_txn_id, is_committed, epoch, debug_caller_info),
              Format("YsqlDdlTxnCompleteCallback failed, table: $0", table->id()));
        });
      }
      for (const auto& table_id : remove_table_ids) {
        RemoveDdlTransactionStateUnlocked(table_id, {txn.transaction_id});
      }
      VLOG(3) << "All tables " << VectorToString(table_ids) << " in transaction " << txn
              << " have pb_txn_id cleared or have a new txn_id";
      return Status::OK();
    }
    // Pick a table with DDL state that is not in nochange_tables. If none of them have a schema
    // change, use the first one with DDL state to complete the transaction.
    table = verifiable_tables.front();
    for (const auto& candidate : verifiable_tables) {
      if (!verifier_state->nochange_tables.contains(candidate->id())) {
        table = candidate;
        break;
      }
    }
  }

  // Schedule transaction verification.
  auto l = table->LockForRead();
  LOG(INFO) << "Enqueuing table for DDL transaction Verification: " << table->name()
            << " id: " << table->id() << " schema version: " << l->pb.version()
            << " for transaction " << txn;

  const string txn_id_pb = l->pb_transaction_id();
  auto when_done = [this, table, txn_id_pb, epoch](Result<std::optional<bool>> is_committed) {
    WARN_NOT_OK(YsqlTableSchemaChecker(table, txn_id_pb, is_committed, epoch),
                "YsqlTableSchemaChecker failed");
  };
  TableSchemaVerificationTask::CreateAndStartTask(
      *this, table, txn, std::move(when_done), sys_catalog_, master_->client_future(),
      *master_->messenger(), epoch, true /* ddl_atomicity_enabled */);
  return Status::OK();
}

void CatalogManager::TriggerDdlVerificationForPostProcessingFailedTxns(const LeaderEpoch& epoch) {
  std::vector<TransactionMetadata> txns;
  {
    LockGuard lock(ddl_txn_verifier_mutex_);
    for (const auto& [txn_id, verifier_state] : ysql_ddl_txn_verfication_state_map_) {
      if (verifier_state.state == YsqlDdlVerificationState::kDdlPostProcessingFailed) {
        DCHECK(!verifier_state.txn_status_tablet.empty())
            << Format("Missing status tablet for DDL verification txn $0", txn_id);
        TransactionMetadata txn_meta;
        txn_meta.transaction_id = txn_id;
        txn_meta.status_tablet = verifier_state.txn_status_tablet;
        txns.push_back(txn_meta);
      }
    }
  }

  for (const auto& txn_meta : txns) {
    WARN_NOT_OK(
        TriggerDdlVerificationIfNeeded(txn_meta, epoch),
        Format(
            "Failed to re-trigger DDL verification for transaction $0", txn_meta.transaction_id));
  }
}

std::optional<YsqlDdlVerificationState> CatalogManager::TEST_GetYsqlDdlVerificationState(
    const TransactionId& txn_id) const {
  LockGuard lock(ddl_txn_verifier_mutex_);
  const auto* verifier_state = FindOrNull(ysql_ddl_txn_verfication_state_map_, txn_id);
  if (!verifier_state) {
    return std::nullopt;
  }
  return verifier_state->state;
}

// Call TriggerDdlVerificationIfNeeded with a delay.
void CatalogManager::ScheduleTriggerDdlVerificationIfNeeded(
    const TransactionMetadata& txn, const LeaderEpoch& epoch, int32_t delay_ms) {
  Scheduler().Schedule([this, txn, epoch, delay_ms](const Status& status) {
    WARN_NOT_OK(background_tasks_thread_pool_->SubmitFunc([this, txn, epoch, delay_ms]() {
      auto s = TriggerDdlVerificationIfNeeded(txn, epoch);
      if (!s.ok()) {
        LOG(WARNING) << "Failed to re-trigger DDL verification for transaction " << txn;
        ScheduleTriggerDdlVerificationIfNeeded(txn, epoch, delay_ms);
      }
    }),
    Format("Failed to schedule DDL verification for transaction $0", txn));
  }, std::chrono::milliseconds(delay_ms));
}

void CatalogManager::DoReleaseObjectLocksIfNecessary(const TransactionId& txn_id) {
  DEBUG_ONLY_TEST_SYNC_POINT("DoReleaseObjectLocksIfNecessary");
  object_lock_info_manager_->ReleaseLocksForTxn(txn_id);
}

void CatalogManager::ScheduleReleaseObjectLocks(const TransactionId& txn_id) {
  if (FLAGS_TEST_disable_release_object_locks_on_ddl_verification) {
    return;
  }
  WARN_NOT_OK(
      background_tasks_thread_pool_->SubmitFunc(
          [this, txn_id]() { DoReleaseObjectLocksIfNecessary(txn_id); }),
      Format("Failed to submit task for releasing object locks of txn $0", txn_id));
}

void CatalogManager::ReleaseObjectLocksOfDeferredTxnsPostLoad() {
  std::unordered_set<TransactionId> txns;
  {
    LockGuard lock(ddl_txn_verifier_mutex_);
    txns.swap(ysql_ddl_txns_release_all_deferred_);
  }
  if (FLAGS_TEST_disable_release_object_locks_on_ddl_verification) {
    return;
  }
  for (const auto& txn_id : txns) {
    LOG(INFO) << "No DDL verification state for " << txn_id
              << " after sys catalog reload, releasing its deferred object locks";
    DoReleaseObjectLocksIfNecessary(txn_id);
  }
}

Status CatalogManager::RollbackDocdbSchemaToSubtxn(
  const RollbackDocdbSchemaToSubtxnRequestPB* req,
  RollbackDocdbSchemaToSubtxnResponsePB* resp,
  rpc::RpcContext* rpc, const LeaderEpoch& epoch) {
  RSTATUS_DCHECK(req, InvalidArgument, "Received invalid RollbackDocdbSchemaToSubtxn request");
  const auto& req_txn = req->transaction_id();
  SCHECK(!req_txn.empty(), IllegalState,
      "Received RollbackDocdbSchemaToSubtxn request without transaction id");

  const auto& sub_txn_id = req->sub_transaction_id();
  SCHECK_GE(
      sub_txn_id, kMinSubTransactionId, IllegalState,
      Format(
          "Received RollbackDocdbSchemaToSubtxn request with an invalid sub-txn id $0",
          sub_txn_id));

  return YsqlRollbackDocdbSchemaToSubTxn(req_txn, sub_txn_id, epoch);
}

Status CatalogManager::YsqlRollbackDocdbSchemaToSubTxn(const std::string& pb_txn_id,
                                                  const SubTransactionId sub_txn_id,
                                                  const LeaderEpoch& epoch) {
  auto txn = VERIFY_RESULT(FullyDecodeTransactionId(pb_txn_id));
  LOG_WITH_FUNC(INFO) << "transaction: " << txn
                      << " sub_transaction: " << sub_txn_id;

  vector<TableInfoPtr> tables;
  {
    LockGuard lock(ddl_txn_verifier_mutex_);
    auto verifier_state = FindOrNull(ysql_ddl_txn_verfication_state_map_, txn);
    if (!verifier_state || verifier_state->txn_state != TxnState::kUnknown) {
      VLOG(3) << "Rolling back to sub-transaction for an already completed "
              << " transaction: " << txn
              << ", verifier_state: "
              << ((verifier_state) ? ToString(verifier_state->state) : "NULL")
              << ", txn_state: "
              << ((verifier_state) ? ToString(verifier_state->txn_state) : "NULL");
      return Status::OK();
    }

    auto sub_txn_rollback_state =
        FindOrNull(ysql_ddl_txn_undergoing_subtransaction_rollback_map_, txn);
    if (sub_txn_rollback_state) {
      RSTATUS_DCHECK(
          sub_txn_rollback_state->sub_txn == sub_txn_id, IllegalState,
          Format(
              "Rolling back to sub-transaction when another sub-transaction rollback in progress. "
              "transaction: $0, sub_transaction_id: $1, sub_transaction_id_in_progress: $2",
              txn, sub_txn_id, sub_txn_rollback_state->sub_txn));

      VLOG(3) << "Rolling back to sub-transaction is already in progress. "
              << " transaction: " << txn << ", sub_transaction_id: " << sub_txn_id;
      return Status::OK();
    }

    LOG(INFO) << "Enqueuing txn_id " << txn
              << ", sub_txn_id: " << sub_txn_id
              << " for rollback to sub-transaction operation.";
    ysql_ddl_txn_undergoing_subtransaction_rollback_map_.emplace(
        txn, YsqlDdlSubTransactionRollbackMetadata{
                                sub_txn_id,
                                YsqlDdlSubTransactionRollbackState::kDdlSubTxnRollbackInProgress,
                                {} /* tables */,
                                {} /* indexes_skipped_due_to_base_table_deletion */});

    tables = verifier_state->tables;
  }

  vector<TableInfoPtr> tables_to_trigger_rollback_for;
  for (auto& table : tables) {
    auto table_txn_id = table->LockForRead()->pb_transaction_id();

    // A table in the entry only for a pending cleanup (e.g. rebuilt by a new master leader) had
    // all of txn's DDL on it rolled back already.
    if (table_txn_id.empty() && HasPendingDdlCleanup(table->LockForRead()->pb, txn)) {
      continue;
    }

    // Deletion of a table is async. It is possible that the table was deleted in a previous
    // rollback to sub-transaction operation but before it could be removed from the
    // ysql_ddl_txn_verfication_state_map_ map, another RollbackDocdbSchemaToSubTxn RPC arrived.
    // In such cases, we should skip the rollback to sub-transaction for this table.
    if (table->LockForRead()->is_deleting() || table->LockForRead()->is_deleted()) {
      LOG(INFO) << "Skipping rollback to sub-transaction for table " << table->ToString()
                << " as it is being deleted or deleted";
      continue;
    }

    // If the table is no longer involved in a DDL transaction or involved in a new DDL transaction,
    // then txn has already completed.
    // This can happen if the transaction aborts (say client disconnect) during the processing of
    // the rollback to sub-transaction. There isn't much to do in this case. Any cleanup such as
    // removing from ysql_ddl_txn_undergoing_subtransaction_rollback_map_ map will be done by the
    // ysql_ddl_txn_verifier task which handles transaction aborts.
    if (table_txn_id.empty() || table_txn_id != pb_txn_id) {
      VLOG(3) << "Rolling back to sub-transaction for an already completed "
              << " transaction: " << txn
              << ", table: " << table->ToString()
              << ", table_txn_id: " << table_txn_id
              << ", pb_txn_id: " << pb_txn_id;
      return Status::OK();
    }

    bool is_table_index = false;
    if (table->is_index()) {
      // This is an index. If the indexed table lists this index and is being deleted or marked for
      // deletion due to the sub-transaction rollback, then skip doing anything as the deletion of
      // the table will delete this index.
      const auto& indexed_table_id = table->indexed_table_id();
      auto indexed_table = VERIFY_RESULT(FindTableById(indexed_table_id));
      if (table->IsBeingDroppedDueToSubTxnRollback(pb_txn_id, sub_txn_id) &&
          indexed_table->IsBeingDroppedDueToSubTxnRollback(pb_txn_id, sub_txn_id) &&
          !indexed_table->GetIndexInfo(table->id()).table_id().empty()) {
        LOG(INFO) << "Will skip rollback to sub-transaction for index " << table->ToString()
                  << " as the indexed table " << indexed_table->ToString()
                  << " is also being dropped";
        is_table_index = true;
      }
    }

    {
      LockGuard lock(ddl_txn_verifier_mutex_);
      if (is_table_index) {
        LOG(INFO) << "Adding table: " << table->ToString()
                  << " to indexes_skipped_due_to_base_table_deletion";
        ysql_ddl_txn_undergoing_subtransaction_rollback_map_[txn]
            .indexes_skipped_due_to_base_table_deletion.insert(table->id());
        continue;
      }

      LOG(INFO) << "Adding table: " << table->ToString()
                << " to ysql_ddl_txn_undergoing_subtransaction_rollback_map_";
      ysql_ddl_txn_undergoing_subtransaction_rollback_map_[txn].tables.push_back(table);
    }
    tables_to_trigger_rollback_for.push_back(table);
  }

  {
    // With no table to roll back, nothing else would erase the rollback entry, and
    // IsRollbackDocdbSchemaToSubtxnDone would never report done.
    LockGuard lock(ddl_txn_verifier_mutex_);
    auto it = ysql_ddl_txn_undergoing_subtransaction_rollback_map_.find(txn);
    if (it != ysql_ddl_txn_undergoing_subtransaction_rollback_map_.end() &&
        it->second.sub_txn == sub_txn_id && it->second.tables.empty() &&
        it->second.indexes_skipped_due_to_base_table_deletion.empty()) {
      ysql_ddl_txn_undergoing_subtransaction_rollback_map_.erase(it);
    }
  }

  bool rollback_to_sub_txn_success = true;
  for (auto& table : tables_to_trigger_rollback_for) {
    auto s = background_tasks_thread_pool_->SubmitFunc([this, table, txn, sub_txn_id, epoch]() {
      auto s = YsqlRollbackDocdbSchemaToSubTxnHelper(table.get(), txn, sub_txn_id, epoch);
      if (!s.ok()) {
        LOG(WARNING) << "YsqlRollbackDocdbSchemaToSubTxnHelper failed for table "
                     << table->ToString()
                     << " txn " << txn << ": " << s.ToString();
        UpdateDdlRollbackToSubTxnState(
            txn, sub_txn_id,
            YsqlDdlSubTransactionRollbackState::kDdlSubTxnRollbackPostProcessingFailed);
      }
    });
    if (!s.ok()) {
      rollback_to_sub_txn_success = false;
      break;
    }
  }
  if (!rollback_to_sub_txn_success) {
    UpdateDdlRollbackToSubTxnState(
        txn, sub_txn_id,
        YsqlDdlSubTransactionRollbackState::kDdlSubTxnRollbackPostProcessingFailed);
    return STATUS_FORMAT(
        InternalError, "Failed to submit background task to rollback to sub-transaction");
  }

  return Status::OK();
}

Status CatalogManager::YsqlRollbackDocdbSchemaToSubTxnHelper(
  TableInfo* table, const TransactionId& txn_id, const SubTransactionId sub_txn_id,
  const LeaderEpoch& epoch) {
  const auto id = "table id: " + table->id();
  TEST_SYNC_POINT("CatalogManager::YsqlRollbackDocdbSchemaToSubTxnHelper:Start");

  auto l = table->LockForWrite();
  if (!VERIFY_RESULT(l->is_being_modified_by_ddl_transaction(txn_id))) {
    // Transaction is already complete for this table. This could happen if the tserver / PG crashes
    // immediately after the savepoint rollback leading to the transaction abort.
    VLOG(3) << "YsqlRollbackDocdbSchemaToSubTxnHelper called for an already finished txn: "
            << txn_id << ", sub_txn: " << sub_txn_id << ", table: " << id << ". Ignoring";
    RemoveDdlRollbackToSubTxnState(table->id(), txn_id);
    return Status::OK();
  }
  if (!l->is_running()) {
    // This table is not in a running state. Skip the rollback operation for this table.
    // This could happen if the table was deleted as part of a previous rollback operation but is
    // not yet removed from the ysql_ddl_txn_verfication_state_map_ which only happens upon
    // transaction abort / commit.
    VLOG(3) << "YsqlRollbackDocdbSchemaToSubTxnHelper called for table that isn't running."
            << txn_id << ", sub_txn: " << sub_txn_id << ", table: " << id << ". Ignoring";
    RemoveDdlRollbackToSubTxnState(table->id(), txn_id);
    return Status::OK();
  }

  LOG_WITH_FUNC(INFO) << id << " for transaction " << txn_id
                      << ", sub_transaction: " << sub_txn_id
                      << ", ysql_ddl_txn_verifier_state: "
                      << CollectionToString(l->ysql_ddl_txn_verifier_state());

  // Find the index of ddl_state in ysql_ddl_txn_verifier_state with smallest sub-transaction id >=
  // sub_txn_id we have to rollback to.
  //
  // Example:
  //    BEGIN;
  //    SAVEPOINT a;                          -- sub_transaction_id = 2
  //    ALTER TABLE test ADD COLUMN c1 INT;
  //    SAVEPOINT b;                          -- sub_transaction_id = 3
  //    ALTER TABLE test2 ADD COLUMN c2 INT;
  //    SAVEPOINT c;                          -- sub_transaction_id = 4
  //    ALTER TABLE test ADD COLUMN c3 INT;
  //    ROLLBACK TO SAVEPOINT b;              -- Rollback all the DDLs till sub_transaction_id = 3
  //
  // For the table test, the ysql_ddl_txn_verifier_state will look like:
  // [
  //   {alter_table_op: true, .., sub_transaction_id = 2},
  //   {alter_table_op: true, .., sub_transaction_id = 4}
  // ]
  //
  // In the above example, we have to rollback to the state with sub_transaction_id = 3 i.e. for
  // table 'test', we must rollback the changes made by sub_transaction_id = 4.
  // So rollback_till_ddl_state_index must be 1 in this case (zero based index).
  const auto& ddl_states = l->ysql_ddl_txn_verifier_state();
  int rollback_till_ddl_state_index = l->ysql_first_ddl_state_at_or_after_sub_txn(sub_txn_id);
  if (rollback_till_ddl_state_index == ddl_states.size()) {
    // Example:
    //    BEGIN;
    //    ALTER TABLE test ADD COLUMN c INT;
    //    SAVEPOINT a;                          -- sub_transaction_id = 2
    //    ALTER TABLE test2 ADD COLUMN c INT;
    //    ROLLBACK TO SAVEPOINT a;
    //
    // When rolling back to savepoint a, there won't be anything to rollback for table 'test'.
    VLOG_WITH_FUNC(3) << "Nothing to rollback to for transaction: "
      << txn_id << ", sub_transaction: "
      << sub_txn_id << ", table: "
      << id << ", ddl_states: "
      << CollectionToString(ddl_states);
    RemoveDdlRollbackToSubTxnState(table->id(), txn_id);
    return Status::OK();
  }

  VLOG_WITH_FUNC(3) << "rollback_till_ddl_state_index: "
          << rollback_till_ddl_state_index << ", ddl_states: "
          << CollectionToString(ddl_states);

  auto txn_data = YsqlTableDdlTxnState {
    .table = table,
    .write_lock = l,
    .epoch = epoch,
    .ddl_txn_id = txn_id
  };

  return RollbackYsqlTxnDdlStates(
      txn_data, true /* is_rollback_to_subtxn */, rollback_till_ddl_state_index);
}

Status CatalogManager::IsRollbackDocdbSchemaToSubtxnDone(
    const IsRollbackDocdbSchemaToSubtxnDoneRequestPB* req,
    IsRollbackDocdbSchemaToSubtxnDoneResponsePB* resp,
    rpc::RpcContext* rpc, const LeaderEpoch& epoch) {
  auto txn = VERIFY_RESULT(TransactionMetadata::FromPB(req->transaction()));
  const auto& req_txn = txn.transaction_id;
  const auto& sub_txn_id = req->sub_transaction_id();
  SCHECK_GE(sub_txn_id, kMinSubTransactionId, IllegalState,
    Format("Received IsRollbackDocdbSchemaToSubtxnDone request with an invalid sub-txn id $0",
           sub_txn_id));

  bool is_done = false;
  bool is_success = false;
  std::vector<TableInfoPtr> txn_tables;
  {
    LockGuard lock(ddl_txn_verifier_mutex_);
    const auto itr = ysql_ddl_txn_undergoing_subtransaction_rollback_map_.find(req_txn);
    if (itr == ysql_ddl_txn_undergoing_subtransaction_rollback_map_.end()) {
      if (const auto* verifier_state = FindOrNull(ysql_ddl_txn_verfication_state_map_, req_txn)) {
        txn_tables = verifier_state->tables;
      }
    }
    // Rollback is done if:
    // 1. We don't have the state - indicates that the state was cleaned up after a successful
    // rollback.
    // 2. We have the state but it corresponds to a new sub-txn - rollback was successful and then
    // rollback to a different sub-transaction is in progress.
    // 3. The saved state is "failed" - indicates a failure during the rollback operation.
    is_done = itr == ysql_ddl_txn_undergoing_subtransaction_rollback_map_.end() ||
              itr->second.sub_txn != sub_txn_id ||
              itr->second.state ==
                  YsqlDdlSubTransactionRollbackState::kDdlSubTxnRollbackPostProcessingFailed;

    // Condition 1 and 2 of the is_done check.
    is_success = itr == ysql_ddl_txn_undergoing_subtransaction_rollback_map_.end() ||
                 itr->second.sub_txn != sub_txn_id;
  }

  // The rollback map is in memory only, so a new master leader has no entry for a rollback that
  // the old leader started tracking but did not trigger. A finished rollback removes the table's
  // DDL states at or after sub_txn_id, so any left on a running table mean the rollback was lost.
  // Since the rollback was lost, don't report it as done. Return an error instead so that the
  // caller can handle it. Reporting it as not done would only lead to a timeout, since no rollback
  // is in progress.
  for (const auto& table : txn_tables) {
    auto l = table->LockForRead();
    if (l->is_running() && VERIFY_RESULT(l->is_being_modified_by_ddl_transaction(req_txn)) &&
        l->ysql_first_ddl_state_at_or_after_sub_txn(sub_txn_id) <
            l->ysql_ddl_txn_verifier_state().size()) {
      resp->set_done(true);
      return STATUS_FORMAT(
          IllegalState,
          "Rollback to sub-transaction $0 of transaction $1 was not applied to table $2, likely "
          "due to a master leader change",
          sub_txn_id, req_txn, table->ToString());
    }
  }

  resp->set_done(is_done);
  VLOG(1) << "Received IsRollbackDocdbSchemaToSubtxnDoneRequestPB request for transaction "
          << req_txn << ", sub_transaction_id: " << sub_txn_id
          << " responding with " << (is_done ? "true" : "false")
          << ", is_success: " << (is_success ? "true" : "false");
  return (is_done && !is_success)
             ? STATUS_FORMAT(InternalError, "Rollback to sub-transaction failed.")
             : Status::OK();
}

template <class LockType>
bool CatalogManager::IsTableDeletionDueToRollbackToSubTxnWithLock(
    const TableInfo* table, const LockType& l, TransactionId& txn_id) {
  if (!FLAGS_ysql_yb_enable_ddl_savepoint_support) {
    return false;
  }

  // Get the transaction id (if exists) that is modifying the table.
  auto txn_id_res = l->GetCurrentDdlTransactionId();
  if (!txn_id_res.ok() || txn_id_res->IsNil()) {
    // Transaction ID will always be present in case of rollback to sub-transaction operation.
    LOG(INFO) << "No transaction id found on table: " << l->pb.name()
              << " [id=" << table->id() << "]";
    return false;
  }
  txn_id = *txn_id_res;

  VLOG_WITH_FUNC(4) << "The transaction modifying the table: " << l->pb.name()
                    << " [id=" << table->id() << "] is " << txn_id;

  SubTransactionId rolled_back_sub_transaction_id;
  {
    LockGuard lock(ddl_txn_verifier_mutex_);
    const auto rollback_to_subtxn_state =
        FindOrNull(ysql_ddl_txn_undergoing_subtransaction_rollback_map_, txn_id);
    if (rollback_to_subtxn_state == nullptr) {
      VLOG_WITH_FUNC(4) << "No rollback to sub-transaction in progress for transaction: " << txn_id;
      return false;
    }

    // For an index, we skip the deletion of index directly via rollback to sub-transaction
    // operation when the main table is also getting deleted. See the
    // YsqlRollbackDocdbSchemaToSubTxn function above.
    // So, in such a case, we need to check in indexes_skipped_due_to_base_table_deletion.
    if (table->is_index() &&
        rollback_to_subtxn_state->indexes_skipped_due_to_base_table_deletion.contains(
            table->id())) {
      VLOG_WITH_FUNC(4) << "Table: " << l->pb.name() << " [id=" << table->id() << "]"
                        << " is an index whose base table is also getting deleted due to rollback "
                           "to sub-transaction operation.";
      return true;
    }

    auto tables_itr = std::find_if(
        rollback_to_subtxn_state->tables.begin(), rollback_to_subtxn_state->tables.end(),
        [&table](const TableInfoPtr& table_info) {
          return table_info->id() == table->id(); });
    if (tables_itr == rollback_to_subtxn_state->tables.end()) {
      // This table is not undergoing rollback to sub-transaction operation.
      // Either it has already completed or it wasn't affected.
      VLOG_WITH_FUNC(4) << "No rollback to sub-transaction in progress for table: "
                        << l->pb.name() << " [id=" << table->id() << "]";
      return false;
    }
    rolled_back_sub_transaction_id = rollback_to_subtxn_state->sub_txn;
  }

  VLOG_WITH_FUNC(4) << "Table: " << l->pb.name() << " [id=" << table->id() << "]"
                    << " is being deleted due to rollback to sub-transaction: "
                    << rolled_back_sub_transaction_id << " of transaction: " << txn_id;

  // The table must be created within or after the rolled back sub-transaction.
  const YsqlDdlTxnVerifierStatePB& first_ddl_state = l->ysql_ddl_txn_verifier_state_first();
  return first_ddl_state.contains_create_table_op() &&
         first_ddl_state.has_sub_transaction_id() &&
         first_ddl_state.sub_transaction_id() >= rolled_back_sub_transaction_id;
}

// Explicit instantiations for the locks used.
template bool CatalogManager::IsTableDeletionDueToRollbackToSubTxnWithLock(
    const TableInfo* table, const TableInfo::WriteLock& l, TransactionId& txn_id);
template bool CatalogManager::IsTableDeletionDueToRollbackToSubTxnWithLock(
    const TableInfo* table, const TableInfo::ReadLock& l, TransactionId& txn_id);

bool CatalogManager::IsTableDeletionDueToRollbackToSubTxn(
    const TableInfo* table, TransactionId& txn_id) {
  auto l = table->LockForRead();
  return IsTableDeletionDueToRollbackToSubTxnWithLock(table, l, txn_id);
}

bool CatalogManager::HasPublicationDdlState(const TransactionId& txn_id) const {
  return std::any_of(
      cdcsdk_publication_ddl_state_map_.begin(), cdcsdk_publication_ddl_state_map_.end(),
      [&txn_id](const auto& id_and_state) {
        return id_and_state.second->transaction_id() == txn_id;
      });
}

Status CatalogManager::HandlePublicationDdlTxnCompletion(
    const TransactionId& txn_id, bool committed, const LeaderEpoch& epoch) {
  std::vector<std::shared_ptr<CdcsdkPublicationDdlStateInfo>> states;
  {
    LockGuard lock(ddl_txn_verifier_mutex_);
    for (const auto& [_, state] : cdcsdk_publication_ddl_state_map_) {
      if (state->transaction_id() == txn_id) {
        states.push_back(state);
      }
    }
  }

  Status first_error;
  for (const auto& state : states) {
    auto s = ResolvePublicationDdlState(state, committed, epoch);
    if (!s.ok() && first_error.ok()) {
      first_error = std::move(s);
    }
  }
  return first_error;
}

Status CatalogManager::ResolvePublicationDdlState(
    const std::shared_ptr<CdcsdkPublicationDdlStateInfo>& state, bool committed,
    const LeaderEpoch& epoch) {
  {
    auto l = state->LockForWrite();
    if (state->deleted()) {
      return Status::OK();
    }
    switch (l->pb.state()) {
      case SysCdcsdkPublicationDdlStateEntryPB::IN_PROGRESS:
        if (state->rpc_lost()) {
          committed = false;
          break;
        }
        // PG aborted the DDL while the RPC is still running, e.g. on a timeout. Only set the abort
        // mark. The RPC checks it before finishing, fails, and marks the record ABORTED itself.
        if (!committed) {
          state->SetTxnAbortedWhileInProgress();
        }
        return Status::OK();
      case SysCdcsdkPublicationDdlStateEntryPB::AWAITING_COMMIT:
        break;
      case SysCdcsdkPublicationDdlStateEntryPB::ABORTED:
      case SysCdcsdkPublicationDdlStateEntryPB::UNKNOWN:
        return Status::OK();
    }
    if (!state->TryStartResolvingTxnOutcome()) {
      TEST_SYNC_POINT("ResolvePublicationDdlState::OutcomeBeingApplied");
      return STATUS_FORMAT(
          TryAgain, "The outcome of publication DDL $0 is already being applied", state->id());
    }
  }
  // Cleared only on failure (see TryStartResolvingTxnOutcome).
  auto se_stop_resolving = CancelableScopeExit([&state] { state->StopResolvingTxnOutcome(); });
  TEST_SYNC_POINT("ResolvePublicationDdlState::AfterOutcomeCheck");

  if (!committed) {
    RETURN_NOT_OK(MarkPublicationDdlStateAborted(state, epoch));
    se_stop_resolving.Cancel();
    return Status::OK();
  }
  // The RPC set up the added tables before PG committed. Now save the time they were added to the
  // publication, and the pending cleanups of the dropped tables, then delete the record, which
  // unlocks the publication.
  LOG_WITH_FUNC(INFO) << "Publication DDL " << state->id() << " committed";
  RETURN_NOT_OK(SetTimeTablesLastAddedToPublication(*state, epoch));
  RETURN_NOT_OK(ScheduleCleanupOfPublicationDroppedTables(*state, epoch));
  RETURN_NOT_OK(DeletePublicationDdlState(state, epoch));
  se_stop_resolving.Cancel();
  return Status::OK();
}

void CatalogManager::ScheduleVerifyPublicationDdl(
    std::shared_ptr<CdcsdkPublicationDdlStateInfo> state, const LeaderEpoch& epoch) {
  auto transaction = TransactionMetadata::FromPB(state->LockForRead()->pb.transaction());
  if (!transaction.ok()) {
    LOG_WITH_FUNC(DFATAL) << "Publication DDL " << state->id()
                          << " has no usable transaction: " << transaction.status();
    return;
  }
  auto when_done = [this, state, epoch](Result<bool> committed) {
    if (!committed.ok()) {
      // Usually the commit/abort report resolved the record first and the task stopped.
      VLOG(1) << "Verification of publication DDL " << state->id()
              << " ended without an outcome: " << committed.status();
      return;
    }
    const auto s = ResolvePublicationDdlState(state, *committed, epoch);
    if (!s.ok()) {
      LOG(WARNING) << "Failed to resolve publication DDL " << state->id() << ", retrying: " << s;
      ScheduleVerifyPublicationDdl(state, epoch);
    }
  };
  PublicationVerificationTask::CreateAndStartTask(
      *this, std::move(state), *transaction, std::move(when_done), sys_catalog_,
      master_->client_future(), *master_->messenger(), epoch);
}

} // namespace yb::master
