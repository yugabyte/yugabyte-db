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
#include <memory>

#include "yb/client/client_fwd.h"

#include "yb/common/entity_ids.h"
#include "yb/common/pg_types.h"
#include "yb/common/transaction.h"

#include "yb/docdb/doc_rowwise_iterator.h"

#include "yb/master/catalog_entity_info.h"
#include "yb/master/catalog_entity_tasks.h"
#include "yb/master/master_fwd.h"
#include "yb/master/multi_step_monitored_task.h"

#include "yb/rpc/rpc.h"

#include "yb/server/server_fwd.h"

#include "yb/util/async_util.h"
#include "yb/util/enums.h"
#include "yb/util/status_fwd.h"
#include "yb/util/threadpool.h"

namespace yb {
namespace tserver {
class GetTransactionStatusResponsePB;
}

namespace master {
/*
 * Currently the metadata for YSQL Tables is stored in both the PG catalog and DocDB schema.
 * This class helps maintain consistency between the two schemas. When a DDL transaction fails,
 * since the PG catalog is modified using the DocDB transactions framework, the changes to the
 * PG catalog are automatically rolled-back. This tasks in this file help perform similar rollback
 * for the DocDB schema upon transaction failure.
 * When a DDL transaction modifies the DocDB schema, the transaction metadata, and the current
 * schema of the table is stored in the SysTablesEntryPB. At this point, future DDL operations on
 * this table are blocked until verification is complete. A poller is scheduled to monitor whether
 * the transaction is complete. Once the transaction is detected to be complete, it compares the PG
 * catalog and the DocDB schema and finds whether the transaction is a success or a failure.
 * Based on whether the transaction was a success or failure, the CatalogManager will effect
 * rollback or roll-forward of the DocDB schema.
 *
 * Note that the above protocol introduces eventual consistency between the two types of metadata.
 * However this does not affect correctness because of the following two properties:
 * 1) When inconsistent, the DocDB schema always has more columns/constraints than PG schema.
 * 2) Clients always use the PG schema (which is guaranteed to not return uncommitted state)
 * to prepare their read/write requests.
 *
 * These two properties ensure that we can't have orphaned data or failed integrity checks
 * or use DDL entities created by uncommitted transactions.
 */

// Callbacks for DdlRequesterLivenessTask to interact with the background DDL operation
// (e.g. BackfillTable) that it is monitoring.
struct BackgroundDdlCallbacks {
  // Returns true when the operation has completed and no further polling is needed.
  std::function<bool()> done_;
  // Cancels the operation. Called when the initiating PG backend is detected as killed.
  std::function<Status()> abort_;
};

// Helper class that encapsulates the logic to poll the transaction status.
class PollTransactionStatusBase {
 public:
  // clock, if set, is updated with the hybrid time propagated on transaction status responses, so
  // that it is past the commit time of a committed transaction once polling finds it complete.
  PollTransactionStatusBase(
      const TransactionMetadata& transaction, std::shared_future<client::YBClient*> client_future,
      const std::string& description, server::Clock* clock = nullptr);

  virtual ~PollTransactionStatusBase();

 protected:
  Status VerifyTransaction();
  virtual void TransactionPending() = 0;
  virtual void FinishPollTransaction(bool aborted) = 0;
  void Shutdown();
  std::string LogPrefix() const;

  TransactionMetadata transaction_;
  std::string description_;

 private:
  void TransactionReceived(Status txn_status,
                           const tserver::GetTransactionStatusResponsePB& response);

  std::shared_future<client::YBClient*> client_future_;
  server::Clock* const clock_;
  rpc::Rpcs rpcs_;
  Synchronizer sync_;

  std::mutex rpc_mutex_;

  bool shutdown_ GUARDED_BY(rpc_mutex_) = false;
};

class NamespaceVerificationTask : public MultiStepNamespaceTaskBase,
                                  public PollTransactionStatusBase {
 public:
  static void CreateAndStartTask(
      CatalogManager& catalog_manager,
      scoped_refptr<NamespaceInfo> ns,
      const TransactionMetadata& transaction,
      std::function<void(Result<bool>)> complete_callback,
      SysCatalogTable* sys_catalog,
      std::shared_future<client::YBClient*> client_future,
      rpc::Messenger& messenger,
      const LeaderEpoch& epoch);

  server::MonitoredTaskType type() const override {
    return server::MonitoredTaskType::kNamespaceVerification;
  }

  std::string type_name() const override { return "Namespace verification"; }

  std::string description() const override {
    return Format("NamespaceSchemaVerificationTask for $0", namespace_info_.ToString());
  };

  ~NamespaceVerificationTask() = default;

  NamespaceVerificationTask(
    CatalogManager& catalog_manager,
    scoped_refptr<NamespaceInfo> ns,
    const TransactionMetadata& transaction,
    std::function<void(Result<bool>)> complete_callback,
    SysCatalogTable* sys_catalog,
    std::shared_future<client::YBClient*> client_future,
    rpc::Messenger& messenger,
    const LeaderEpoch& epoch);

 private:
  Status FirstStep() override;
  void TransactionPending() override;
  Status ValidateRunnable() override;
  void FinishPollTransaction(bool aborted) override;
  Status CheckNsExists();
  void TaskCompleted(const Status& status) override;
  void PerformAbort() override;

  SysCatalogTable& sys_catalog_;
  bool entry_exists_ = false;
};

class TableSchemaVerificationTask : public MultiStepTableTaskBase,
                                    public PollTransactionStatusBase {
 public:
  static void CreateAndStartTask(
    CatalogManager& catalog_manager,
    scoped_refptr<TableInfo> table,
    const TransactionMetadata& transaction,
    std::function<void(Result<std::optional<bool>>)> complete_callback,
    SysCatalogTable* sys_catalog,
    std::shared_future<client::YBClient*> client_future,
    rpc::Messenger& messenger,
    const LeaderEpoch& epoch,
    bool ddl_atomicity_enabled);

  server::MonitoredTaskType type() const override {
    return server::MonitoredTaskType::TableSchemaVerification;
  }

  std::string type_name() const override { return "TableSchemaVerificationTask"; }

  std::string description() const override {
    return Format("TableSchemaVerificationTask for $0", table_info_->ToString());
  };

  ~TableSchemaVerificationTask() = default;

  TableSchemaVerificationTask(
    CatalogManager& catalog_manager,
    scoped_refptr<TableInfo> table,
    const TransactionMetadata& transaction,
    std::function<void(Result<std::optional<bool>>)> complete_callback,
    SysCatalogTable* sys_catalog,
    std::shared_future<client::YBClient*> client_future,
    rpc::Messenger& messenger,
    const LeaderEpoch& epoch,
    bool ddl_atomicity_enabled);

 private:
  Status FirstStep() override;
  void TransactionPending() override;
  Status ValidateRunnable() override;
  Status CheckTableExists();
  Status CompareSchema();
  Status FinishTask(Result<std::optional<bool>> is_committed);
  void FinishPollTransaction(bool aborted) override;
  void TaskCompleted(const Status& status) override;
  void PerformAbort() override;

  SysCatalogTable& sys_catalog_;
  bool ddl_atomicity_enabled_;
  std::optional<bool> is_committed_{std::nullopt};
};

// kTransactionFinished: the DDL's transaction has ended, and whether it committed or aborted is not
// known. It is used when that doesn't matter, because the steps after the DDL are the same either
// way: a DROP or RENAME PUBLICATION record is deleted on commit and on abort alike.
YB_DEFINE_ENUM(PublicationDdlOutcome,
               (kCommitted)(kAborted)(kDatabaseDropped)(kTransactionFinished));

// Polls the transaction of a publication DDL whose master RPC has answered OK, or was lost with an
// earlier leader, and once the transaction has finished, reads pg_publication / pg_publication_rel
// to tell whether it committed. If that read fails because the DDL's database is dropped, the
// outcome is kDatabaseDropped. For a DROP or RENAME PUBLICATION record it skips the read, and the
// outcome is kTransactionFinished. Usually the tserver's commit/abort report resolves the record
// first, and the task then stops.
class PublicationVerificationTask : public MultiStepCatalogEntityTask,
                                    public PollTransactionStatusBase {
 public:
  static void CreateAndStartTask(
      CatalogManager& catalog_manager, std::shared_ptr<CdcsdkPublicationDdlStateInfo> ddl_state,
      const TransactionMetadata& transaction,
      std::function<void(Result<PublicationDdlOutcome>)> complete_callback,
      SysCatalogTable* sys_catalog, std::shared_future<client::YBClient*> client_future,
      rpc::Messenger& messenger, const LeaderEpoch& epoch);

  server::MonitoredTaskType type() const override {
    return server::MonitoredTaskType::kPublicationVerification;
  }

  std::string type_name() const override { return "Publication verification"; }

  std::string description() const override {
    return Format("PublicationVerificationTask for $0", ddl_state_->id());
  }

  ~PublicationVerificationTask() = default;

  PublicationVerificationTask(
      CatalogManager& catalog_manager, std::shared_ptr<CdcsdkPublicationDdlStateInfo> ddl_state,
      const TransactionMetadata& transaction,
      std::function<void(Result<PublicationDdlOutcome>)> complete_callback,
      SysCatalogTable* sys_catalog, std::shared_future<client::YBClient*> client_future,
      rpc::Messenger& messenger, const LeaderEpoch& epoch);

 private:
  Status FirstStep() override;
  void TransactionPending() override;
  Status ValidateRunnable() override;
  void FinishPollTransaction(bool aborted) override;
  Status HandleFinishedDropOrRenamePublicationTransaction();
  Status CheckPublication();
  // kCommitted or kAborted, judged from the catalog after the DDL's transaction has finished.
  Result<PublicationDdlOutcome> ReadOutcomeFromCatalog();
  bool IsDatabaseDropped() const;
  void TaskCompleted(const Status& status) override;
  void PerformAbort() override;

  CatalogManager& catalog_manager_;
  const std::shared_ptr<CdcsdkPublicationDdlStateInfo> ddl_state_;
  SysCatalogTable& sys_catalog_;
  // Set just before Complete(). Completing without it fails the task.
  std::optional<PublicationDdlOutcome> outcome_;
};

// Periodically polls a DDL backend's transaction and calls BackgroundDdlCallbacks::abort
// when the transaction is detected as ABORTED (e.g. pg_terminate_backend killed the session).
// Can be attached to any long-running background DDL operation.
class DdlRequesterLivenessTask : public MultiStepTableTaskBase,
                                 public PollTransactionStatusBase {
 public:
  static std::shared_ptr<DdlRequesterLivenessTask> CreateAndStartTask(
        CatalogManager& catalog_manager,
        scoped_refptr<TableInfo> table,
        const TransactionMetadata& transaction,
        BackgroundDdlCallbacks callbacks,
        std::shared_future<client::YBClient*> client_future,
        rpc::Messenger& messenger,
        const LeaderEpoch& epoch);
  DdlRequesterLivenessTask(
      CatalogManager& catalog_manager,
      scoped_refptr<TableInfo> table,
      const TransactionMetadata& transaction,
      BackgroundDdlCallbacks callbacks,
      std::shared_future<client::YBClient*> client_future,
      rpc::Messenger& messenger,
      const LeaderEpoch& epoch);

  server::MonitoredTaskType type() const override {
    return server::MonitoredTaskType::kDdlRequesterLiveness;
  }
  std::string type_name() const override { return "DdlRequesterLivenessTask"; }
  std::string description() const override;

 private:
  Status FirstStep() override;
  void TransactionPending() override;
  void FinishPollTransaction(bool aborted) override;
  void TaskCompleted(const Status& status) override;
  Status ValidateRunnable() override;
  void PerformAbort() override;

  BackgroundDdlCallbacks callbacks_;
};

}  // namespace master
}  // namespace yb
