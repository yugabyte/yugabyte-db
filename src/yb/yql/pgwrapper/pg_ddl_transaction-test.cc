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

#include "yb/client/table_info.h"

#include "yb/client/client-test-util.h"

#include "yb/common/ddl_mode-test-util.h"
#include "yb/common/ql_type.h"
#include "yb/common/transaction.h"

#include "yb/master/catalog_manager.h"
#include "yb/master/catalog_manager_if.h"
#include "yb/master/master_ddl.pb.h"
#include "yb/master/master_ddl.proxy.h"
#include "yb/master/mini_master.h"
#include "yb/master/sys_catalog_constants.h"
#include "yb/server/monitored_task.h"
#include "yb/tablet/tablet.h"
#include "yb/tablet/tablet_peer.h"
#include "yb/util/async_util.h"
#include "yb/util/backoff_waiter.h"
#include "yb/util/monotime.h"
#include "yb/util/sync_point.h"
#include "yb/util/test_thread_holder.h"
#include "yb/yql/pgwrapper/libpq_test_base.h"
#include "yb/yql/pgwrapper/libpq_utils.h"
#include "yb/yql/pgwrapper/pg_mini_test_base.h"

DECLARE_bool(yb_enable_read_committed_isolation);
DECLARE_bool(ysql_yb_enable_ddl_savepoint_support);
DECLARE_bool(report_ysql_ddl_txn_status_to_master);
DECLARE_bool(ysql_ddl_transaction_wait_for_ddl_verification);
DECLARE_bool(TEST_ysql_ddl_fail_transaction_status_poll);
DECLARE_int32(TEST_ysql_ddl_atomicity_alter_table_request_delay_ms);
DECLARE_double(TEST_ysql_ddl_verification_failure_probability);
DECLARE_int32(master_ts_rpc_timeout_ms);
DECLARE_int32(timestamp_history_retention_interval_sec);
DECLARE_int32(retrying_ts_rpc_max_delay_ms);
DECLARE_int32(unresponsive_ts_rpc_retry_limit);
DECLARE_int32(ysql_ddl_post_processing_failed_verification_retry_secs);
DECLARE_bool(TEST_pause_alter_schema);

namespace yb::pgwrapper {

const std::string kDatabase = "yugabyte";
const auto kTableName = "test";
const auto kTableName2 = "test2";

YB_STRONGLY_TYPED_BOOL(MarkedForDeletion);
YB_STRONGLY_TYPED_BOOL(TestCommit);
YB_STRONGLY_TYPED_BOOL(TableExistedBefore);

enum class DdlOp : uint8_t {
  kNone = 0,
  kCreate = 1 << 0,
  kAlter = 1 << 1,
  kDrop = 1 << 2,
};

inline DdlOp operator|(DdlOp a, DdlOp b) {
  return static_cast<DdlOp>(static_cast<uint8_t>(a) | static_cast<uint8_t>(b));
}

inline DdlOp operator&(DdlOp a, DdlOp b) {
  return static_cast<DdlOp>(static_cast<uint8_t>(a) & static_cast<uint8_t>(b));
}

inline void VerifyDdlOps(const yb::master::YsqlDdlTxnVerifierStatePB& state, DdlOp expected_ops) {
  if ((expected_ops & DdlOp::kCreate) == DdlOp::kCreate) {
    ASSERT_TRUE(state.contains_create_table_op());
  } else {
    ASSERT_FALSE(state.contains_create_table_op());
  }

  if ((expected_ops & DdlOp::kAlter) == DdlOp::kAlter) {
    ASSERT_TRUE(state.contains_alter_table_op());
  } else {
    ASSERT_FALSE(state.contains_alter_table_op());
  }

  if ((expected_ops & DdlOp::kDrop) == DdlOp::kDrop) {
    ASSERT_TRUE(state.contains_drop_table_op());
  } else {
    ASSERT_FALSE(state.contains_drop_table_op());
  }
}

class PgDdlTransactionTest : public LibPqTestBase {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* opts) override {
    LibPqTestBase::UpdateMiniClusterOptions(opts);
    ToggleDDLMode(opts->extra_master_flags, /* use_legacy = */ false);
    opts->extra_master_flags.push_back("--yb_enable_read_committed_isolation=true");
    opts->extra_tserver_flags.push_back("--ysql_pg_conf_csv=log_statement=all");
    ToggleDDLMode(opts->extra_tserver_flags, /* use_legacy = */ false);
    opts->extra_tserver_flags.push_back("--yb_enable_read_committed_isolation=true");
    opts->extra_tserver_flags.push_back(
        Format("--ysql_yb_enable_new_relation_fastpath_write_in_txn_blocks=$0",
               (RandomUniformBool() ? "true" : "false")));
  }
};

TEST_F(PgDdlTransactionTest, TestTableCreateDropSameTransaction) {
  auto conn = ASSERT_RESULT(Connect());
  auto client = ASSERT_RESULT(cluster_->CreateClient());
  ASSERT_OK(cluster_->SetFlagOnTServers(
      "report_ysql_ddl_txn_status_to_master", "false"));

  // Table shouldn't exist in DocDB after the transaction commmit.
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("CREATE TABLE txn_create_drop_commit(id int)"));
  ASSERT_OK(conn.Execute("DROP TABLE txn_create_drop_commit"));
  ASSERT_OK(conn.Execute("COMMIT"));
  VerifyTableNotExists(client.get(), kDatabase, "txn_create_drop_commit", 10);

  // Table shouldn't exist in DocDB after the transaction rollback.
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("CREATE TABLE txn_create_drop_rollback(id int)"));
  ASSERT_OK(conn.Execute("DROP TABLE txn_create_drop_rollback"));
  ASSERT_OK(conn.Execute("ROLLBACK"));
  VerifyTableNotExists(client.get(), kDatabase, "txn_create_drop_rollback", 10);
}

TEST_F(PgDdlTransactionTest, TestTableCreateDropSameTransactionAnotherTableUsedForDisambiguation) {
  auto conn = ASSERT_RESULT(Connect());
  auto client = ASSERT_RESULT(cluster_->CreateClient());
  ASSERT_OK(cluster_->SetFlagOnTServers(
      "report_ysql_ddl_txn_status_to_master", "false"));

  // The state of the table 'foo' should be used to determine that the transaction was a success.
  // As a result, the table 'foo' should exist in DocDB.
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("CREATE TABLE txn_create_drop_commit(id int)"));
  ASSERT_OK(conn.Execute("DROP TABLE txn_create_drop_commit"));
  ASSERT_OK(conn.Execute("CREATE TABLE foo(id int)"));
  ASSERT_OK(conn.Execute("COMMIT"));
  VerifyTableNotExists(client.get(), kDatabase, "txn_create_drop_commit", 10);
  ASSERT_RESULT(GetTableIdByTableName(client.get(), "yugabyte", "foo"));
  VerifyTableExists(client.get(), kDatabase, "foo", 10);

  // The state of the table 'bar' should be used to determine that the transaction was an abort.
  // As a result, the table 'bar' should not exist in DocDB.
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("CREATE TABLE txn_create_drop_rollback(id int)"));
  ASSERT_OK(conn.Execute("DROP TABLE txn_create_drop_rollback"));
  ASSERT_OK(conn.Execute("CREATE TABLE bar(id int)"));
  ASSERT_OK(conn.Execute("ROLLBACK"));
  VerifyTableNotExists(client.get(), kDatabase, "txn_create_drop_rollback", 10);
  VerifyTableNotExists(client.get(), kDatabase, "bar", 10);
}

TEST_F(PgDdlTransactionTest, TestTableDropCommit) {
  auto conn = ASSERT_RESULT(Connect());
  auto client = ASSERT_RESULT(cluster_->CreateClient());
  ASSERT_OK(cluster_->SetFlagOnTServers(
      "report_ysql_ddl_txn_status_to_master", "false"));

  ASSERT_OK(conn.Execute("CREATE TABLE txn_drop_existing(id int)"));
  ASSERT_RESULT(GetTableIdByTableName(client.get(), "yugabyte", "txn_drop_existing"));

  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("DROP TABLE txn_drop_existing"));
  ASSERT_OK(conn.Execute("COMMIT"));
  VerifyTableNotExists(client.get(), kDatabase, "txn_drop_existing", 10);
}

// Test for https://github.com/yugabyte/yugabyte-db/issues/27359.
TEST_F(PgDdlTransactionTest, TestRewriteAndDropMaterializedViewInTxn) {
  auto conn = ASSERT_RESULT(Connect());
  auto client = ASSERT_RESULT(cluster_->CreateClient());
  ASSERT_OK(cluster_->SetFlagOnTServers(
      "report_ysql_ddl_txn_status_to_master", "false"));

  ASSERT_OK(conn.Execute("CREATE TABLE transactions (id SERIAL PRIMARY KEY, amount INT)"));
  ASSERT_OK(conn.Execute("CREATE TABLE foo (id SERIAL PRIMARY KEY)"));
  ASSERT_OK(conn.Execute("INSERT INTO transactions (amount) VALUES (10), (20), (30)"));
  ASSERT_OK(conn.Execute(
      "CREATE MATERIALIZED VIEW sales_summary AS "
      "SELECT COUNT(*) AS transaction_count, SUM(amount) AS total_amount FROM transactions"));
  auto row = ASSERT_RESULT((conn.FetchRow<int64_t, int64_t>("SELECT * FROM sales_summary")));
  std::tuple<int64_t, int64_t> expected_row = {3, 60}; // 3 rows, total amount 10+20+30
  ASSERT_EQ(row, expected_row);

  ASSERT_OK(conn.Execute("INSERT INTO transactions (amount) VALUES (40)"));

  // Rewrite and drop the materialized view in a transaction. We are using the table 'foo' to
  // detect whether the transaction was determined to be a success or an abort.
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("REFRESH MATERIALIZED VIEW sales_summary"));
  ASSERT_OK(conn.Execute("DROP MATERIALIZED VIEW sales_summary"));
  ASSERT_OK(conn.Execute("ALTER TABLE foo ADD COLUMN new_col INT"));
  ASSERT_OK(conn.Execute("ROLLBACK"));

  // The transaction must have been deemed as an abort. This can be detected by the absence of the
  // column 'new_col' in the table 'foo'.
  auto foo_table_id = ASSERT_RESULT(GetTableIdByTableName(client.get(), kDatabase, "foo"));
  std::shared_ptr<client::YBTableInfo> foo_table_info = std::make_shared<client::YBTableInfo>();
  Synchronizer sync;
  ASSERT_OK(client->GetTableSchemaById(foo_table_id, foo_table_info, sync.AsStatusCallback()));
  ASSERT_OK(sync.Wait());
  const auto& columns = foo_table_info->schema.columns();
  ASSERT_EQ(columns.size(), 1);
  ASSERT_EQ(columns[0].name(), "id");

  // View should still exist and show the old data as the refresh was rolled back.
  row = ASSERT_RESULT((conn.FetchRow<int64_t, int64_t>("SELECT * FROM sales_summary")));
  expected_row = {3, 60};
  ASSERT_EQ(row, expected_row);
}

class PgDdlTransactionMiniClusterTest : public PgMiniTestBase {
 protected:
  void SetUp() override {
    ToggleDDLMode(/* use_legacy = */ false);
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_ddl_post_processing_failed_verification_retry_secs) = 5;
    pgwrapper::PgMiniTestBase::SetUp();
  }
};

TEST_F(PgDdlTransactionMiniClusterTest, TestWaitForSchemaVersionAfterRollback) {
  auto conn = ASSERT_RESULT(Connect());
  auto client = ASSERT_RESULT(cluster_->CreateClient());

  ASSERT_OK(conn.Execute("CREATE TABLE foo (id SERIAL PRIMARY KEY)"));
  auto foo_table_id = ASSERT_RESULT(GetTableIdByTableName(client.get(), "yugabyte", "foo"));

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_ysql_ddl_atomicity_alter_table_request_delay_ms) = 5000;

  // Required ordering of operations to get SCHEMA_VERSION_MISMATCH:
  // 1. Background verification task (ysql_ddl_verification_task) should call
  // YsqlDdlTxnCompleteCallback and process the ALTER by clearing the verification state on foo but
  // not yet sent the ALTER TABLE request to the tablet servers to rollback the schema.
  // 2. ReportYsqlDdlTxnStatus should be sent and it will observe the cleared verification state on
  // foo, incorrectly (bug) assume that the table is no longer under verification and call
  // RemoveDdlTransactionState.
  // 3. ROLLBACK command returns to the client (bug).
  //
  // Now there is a race between the SELECT query and the ALTER request to the tablet servers.
  // With the right timing, the SELECT query can first observe the schema version 1 for table 'foo'
  // but later observe the schema version 2 when read is happening on DocDB if the schema bump
  // happens in between.
  // Note that this ordering cannot be reproduced by sync points because then the test will hang
  // forever with the bug fix. This is because with the fix, the ROLLBACK will never return unless
  // the schema version bump happens while we need the SELECT to start execution before the schema
  // version bump. Hence, we inject a delay to hit the race condition.
  SyncPoint::GetInstance()->LoadDependency({
    {
      "CatalogManager::YsqlDdlTxnAlterTableHelper:AfterClearYsqlDdlTxnState",
      "PgClientSession::DdlAtomicityFinishTransaction:BeforeReportYsqlDdlTxnStatus"
    },
    {
      "PgClientSession::DdlAtomicityFinishTransaction:BeforeReportYsqlDdlTxnStatus",
      "CatalogManager::YsqlDdlTxnCompleteCallback:NoTxnIdOnTable"
    },
    {
      "CatalogManager::YsqlDdlTxnCompleteCallback:NoTxnIdOnTable",
      "CatalogManager::YsqlDdlTxnAlterTableHelper:SendAlterTableRequestInternal"
    }
  });
  SyncPoint::GetInstance()->ClearTrace();
  SyncPoint::GetInstance()->EnableProcessing();

  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("ALTER TABLE foo ADD COLUMN new_col INT"));
  ASSERT_OK(conn.Execute("ROLLBACK"));

  for (int i = 0; i < 1000; ++i) {
    ASSERT_OK(conn.Fetch("SELECT * FROM foo"));
  }

  SyncPoint::GetInstance()->DisableProcessing();
}

TEST_F(PgDdlTransactionMiniClusterTest, TestPostProcessingFailedPeriodicRetrigger) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_ddl_post_processing_failed_verification_retry_secs) = -1;
  auto conn = ASSERT_RESULT(Connect());
  auto client = ASSERT_RESULT(cluster_->CreateClient());
  auto& catalog_manager = ASSERT_RESULT(cluster_->GetLeaderMiniMaster())->catalog_manager_impl();

  ASSERT_OK(conn.Execute("CREATE TABLE ddl_pp_failed_retrigger (id INT PRIMARY KEY)"));

  // Fail verification task so that it ends up in kDdlPostProcessingFailed state.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_ysql_ddl_verification_failure_probability) = 1.0;

  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("ALTER TABLE ddl_pp_failed_retrigger ADD COLUMN c INT"));

  const auto table_id =
      ASSERT_RESULT(GetTableIdByTableName(client.get(), kDatabase, "ddl_pp_failed_retrigger"));
  auto table_info = catalog_manager.GetTableInfo(table_id);
  ASSERT_NE(table_info, nullptr);
  const auto txn_id_pb = table_info->LockForRead()->pb_transaction_id();
  ASSERT_FALSE(txn_id_pb.empty());
  const auto txn_id = ASSERT_RESULT(FullyDecodeTransactionId(txn_id_pb));

  // Disable YSQL reporting the status to yb-master so that we fully rely on the background task
  // and mimic the nemesis case when tserver - master communication breaks down.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_report_ysql_ddl_txn_status_to_master) = false;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_ddl_transaction_wait_for_ddl_verification) = false;
  ASSERT_OK(conn.Execute("ROLLBACK"));

  ASSERT_OK(WaitFor(
      [&] {
        const auto st = catalog_manager.TEST_GetYsqlDdlVerificationState(txn_id);
        return Result<bool>(
            st.has_value() &&
            *st == master::YsqlDdlVerificationState::kDdlPostProcessingFailed);
      },
      MonoDelta::FromSeconds(60),
      "DDL verification should reach kDdlPostProcessingFailed"));

  LOG(INFO) << "Done waiting for kDdlPostProcessingFailed state";

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_ddl_post_processing_failed_verification_retry_secs) = 1;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_ysql_ddl_verification_failure_probability) = 0.0;

  ASSERT_OK(WaitFor(
    [&] {
      const auto st = catalog_manager.TEST_GetYsqlDdlVerificationState(txn_id);
      return Result<bool>(
          !st.has_value() ||
          *st != master::YsqlDdlVerificationState::kDdlPostProcessingFailed);
    },
    MonoDelta::FromSeconds(60),
    "DDL verification task should have been re-triggered"));
}

TEST_F(PgDdlTransactionMiniClusterTest, TestPostProcessingFailedDueToFailedStatusPoll) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_ddl_post_processing_failed_verification_retry_secs) = -1;
  auto conn = ASSERT_RESULT(Connect());
  auto client = ASSERT_RESULT(cluster_->CreateClient());
  auto& catalog_manager = ASSERT_RESULT(cluster_->GetLeaderMiniMaster())->catalog_manager_impl();

  ASSERT_OK(conn.Execute("CREATE TABLE ddl_pp_failed_retrigger_poll (id INT PRIMARY KEY)"));

  // Fail status polling so that the DDL verifier fails and ends up in the kDdlPostProcessingFailed
  // state.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_ysql_ddl_fail_transaction_status_poll) = true;

  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("ALTER TABLE ddl_pp_failed_retrigger_poll ADD COLUMN c INT"));

  const auto table_id =
      ASSERT_RESULT(GetTableIdByTableName(client.get(), kDatabase, "ddl_pp_failed_retrigger_poll"));
  auto table_info = catalog_manager.GetTableInfo(table_id);
  ASSERT_NE(table_info, nullptr);
  const auto txn_id_pb = table_info->LockForRead()->pb_transaction_id();
  ASSERT_FALSE(txn_id_pb.empty());
  const auto txn_id = ASSERT_RESULT(FullyDecodeTransactionId(txn_id_pb));

  // Disable YSQL reporting the status to yb-master so that we fully rely on the background task
  // and mimic the nemesis case when tserver - master communication breaks down.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_report_ysql_ddl_txn_status_to_master) = false;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_ddl_transaction_wait_for_ddl_verification) = false;
  ASSERT_OK(conn.Execute("ROLLBACK"));

  ASSERT_OK(WaitFor(
      [&] {
        const auto st = catalog_manager.TEST_GetYsqlDdlVerificationState(txn_id);
        return Result<bool>(
            st.has_value() &&
            *st == master::YsqlDdlVerificationState::kDdlPostProcessingFailed);
      },
      MonoDelta::FromSeconds(60),
      "DDL verification should reach kDdlPostProcessingFailed"));

  LOG(INFO) << "Done waiting for kDdlPostProcessingFailed state (poll-path setup)";

  // Allow status polling to succeed on retrigger.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_ysql_ddl_fail_transaction_status_poll) = false;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_ddl_post_processing_failed_verification_retry_secs) = 1;

  ASSERT_OK(WaitFor(
    [&] {
      const auto st = catalog_manager.TEST_GetYsqlDdlVerificationState(txn_id);
      return Result<bool>(
          !st.has_value() ||
          *st != master::YsqlDdlVerificationState::kDdlPostProcessingFailed);
    },
    MonoDelta::FromSeconds(60),
    "DDL verification task should have been re-triggered"));
}

// A rollback AlterSchema that runs out of retries after the abort has been reported must be sent
// again. Before the fix the txn stayed in kDdlPostProcessing, which none of the re-trigger paths
// act on, and in the table's ddl_txns_waiting_for_schema_version_, which is only drained by a
// tablet reporting the new schema version (#34514).
TEST_F(PgDdlTransactionMiniClusterTest, TestRollbackAlterResentAfterRetriesExhausted) {
  // Keep the periodic re-trigger off until the rollback alter has given up, so the txn stays in
  // kDdlPostProcessingFailed.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_ddl_post_processing_failed_verification_retry_secs) = -1;
  auto conn = ASSERT_RESULT(Connect());
  auto client = ASSERT_RESULT(cluster_->CreateClient());
  auto& catalog_manager = ASSERT_RESULT(cluster_->GetLeaderMiniMaster())->catalog_manager_impl();

  const std::string kTable = "rollback_alter_gives_up";
  ASSERT_OK(conn.ExecuteFormat(
      "CREATE TABLE $0 (id INT PRIMARY KEY) SPLIT INTO 1 TABLETS", kTable));
  const auto table_id = ASSERT_RESULT(GetTableIdByTableName(client.get(), kDatabase, kTable));
  auto table_info = catalog_manager.GetTableInfo(table_id);
  ASSERT_NE(table_info, nullptr);

  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.ExecuteFormat("ALTER TABLE $0 ADD COLUMN c INT", kTable));
  const auto txn_id_pb = table_info->LockForRead()->pb_transaction_id();
  ASSERT_FALSE(txn_id_pb.empty());
  const auto txn_id = ASSERT_RESULT(FullyDecodeTransactionId(txn_id_pb));
  ASSERT_OK(WaitFor(
      [&] { return !table_info->HasTasks(server::MonitoredTaskType::kAlterTable); },
      MonoDelta::FromSeconds(30), "Forward ADD COLUMN alter to finish"));

  // A held write permit makes PauseWritePermits in the tserver's AlterSchema time out, so every
  // rollback AlterSchema attempt fails. This is what the long-running backfill write did in the
  // colocated DDL/backfill stall.
  std::vector<ScopedRWOperation> write_permits;
  for (const auto& peer : ListTableTabletPeers(cluster_.get(), table_id)) {
    auto tablet = peer->shared_tablet_maybe_null();
    ASSERT_NE(tablet, nullptr);
    auto permit = tablet->GetPermitToWrite(CoarseMonoClock::Now() + MonoDelta::FromSeconds(10));
    ASSERT_TRUE(permit.ok());
    write_permits.push_back(std::move(permit));
  }

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_master_ts_rpc_timeout_ms) = 2000;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_unresponsive_ts_rpc_retry_limit) = 2;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_retrying_ts_rpc_max_delay_ms) = 500;
  // Verification can't finish while the permits are held. Don't wait for it in ROLLBACK; the
  // master's object lock release still waits for it until the release RPC times out (~60s).
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_ddl_transaction_wait_for_ddl_verification) = false;
  ASSERT_OK(conn.Execute("ROLLBACK"));

  // Only HandleAlterTableTaskFailed moves the txn out of kDdlPostProcessing here, and only after
  // a rollback AlterSchema has given up.
  ASSERT_OK(WaitFor(
      [&] {
        return catalog_manager.TEST_GetYsqlDdlVerificationState(txn_id) ==
               master::YsqlDdlVerificationState::kDdlPostProcessingFailed;
      },
      MonoDelta::FromSeconds(60), "Rollback alter to give up"));
  ASSERT_FALSE(table_info->GetDdlTxnsWaitingForSchemaVersion().empty());
  LOG(INFO) << "Rollback alter gave up. Waiting for schema version: "
            << AsString(table_info->GetDdlTxnsWaitingForSchemaVersion());

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_ddl_post_processing_failed_verification_retry_secs) = 1;
  write_permits.clear();

  // Nothing blocks AlterSchema anymore, so the alter that the periodic re-trigger resends every
  // second succeeds.
  ASSERT_OK(WaitFor(
      [&] { return !catalog_manager.TEST_GetYsqlDdlVerificationState(txn_id).has_value(); },
      MonoDelta::FromSeconds(30),
      "DDL verification to finish after the rollback alter is unblocked"));
  ASSERT_TRUE(table_info->GetDdlTxnsWaitingForSchemaVersion().empty());

  // Every replica, not just the leader that reported the version, has the rolled-back schema.
  const auto table_schema_version = table_info->LockForRead()->pb.version();
  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        for (const auto& peer : ListTableTabletPeers(cluster_.get(), table_id)) {
          const auto& metadata = peer->tablet_metadata();
          if (metadata->primary_table_schema_version() != table_schema_version ||
              metadata->schema()->find_column("c") != Schema::kColumnNotFound) {
            return false;
          }
        }
        return true;
      },
      MonoDelta::FromSeconds(30), "Tablets to apply the rolled-back schema"));
}

// An AlterTable from a DDL transaction that the master is already rolling back, such as one from a
// DDL that kept running after the deadlock detector aborted its transaction, must not mark the
// table again. The verifier would forget the transaction once its rollback finished, and leave the
// table marked, refusing all later DDL on it (#39702).
TEST_F(PgDdlTransactionMiniClusterTest, LateAlterTableFromAbortedDdlTxn) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_ddl_transaction_wait_for_ddl_verification) = false;
  auto client = ASSERT_RESULT(cluster_->CreateClient());
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t (k INT PRIMARY KEY)"));
  const auto table_id = ASSERT_RESULT(GetTableIdByTableName(client.get(), kDatabase, "t"));
  auto& catalog_manager = ASSERT_RESULT(cluster_->GetLeaderMiniMaster())->catalog_manager_impl();
  auto table = catalog_manager.GetTableInfo(table_id);
  auto wait_for_no_mark = [&table](const std::string& description) {
    return LoggedWaitFor(
        [&table]() { return !table->LockForRead()->has_ysql_ddl_txn_verifier_state(); },
        MonoDelta::FromSeconds(60) * kTimeMultiplier, description);
  };
  ASSERT_OK(wait_for_no_mark("Wait for the CREATE TABLE verification to finish"));

  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("ALTER TABLE t ADD COLUMN a INT"));
  const auto txn_pb = table->LockForRead()->pb.transaction();
  const auto txn = ASSERT_RESULT(TransactionMetadata::FromPB(txn_pb));

  // Keep the tablets from applying the rollback of t after it clears the mark on t, so that the
  // verifier still tracks the transaction and knows that it aborted.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_alter_schema) = true;
  // ROLLBACK can wait for the verifier to finish, so run it in the background.
  TestThreadHolder thread_holder;
  thread_holder.AddThreadFunctor([&conn]() { ASSERT_OK(conn.Execute("ROLLBACK")); });
  ASSERT_OK(wait_for_no_mark("Wait for the rollback to clear the mark on t"));
  ASSERT_TRUE(catalog_manager.TEST_GetYsqlDdlVerificationState(txn.transaction_id).has_value());

  // The late request from the aborted transaction is refused.
  master::AlterTableRequestPB req;
  master::AlterTableResponsePB resp;
  req.mutable_table()->set_table_id(table_id);
  *req.mutable_transaction() = txn_pb;
  req.set_ysql_yb_ddl_rollback_enabled(true);
  req.set_increment_schema_version(true);
  rpc::RpcController controller;
  controller.set_timeout(MonoDelta::FromSeconds(30) * kTimeMultiplier);
  auto proxy = ASSERT_RESULT(cluster_->GetLeaderMasterProxy<master::MasterDdlProxy>());
  ASSERT_OK(proxy.AlterTable(req, &resp, &controller));
  ASSERT_TRUE(resp.has_error()) << resp.ShortDebugString();
  ASSERT_STR_CONTAINS(resp.error().status().message(), "is already");
  ASSERT_FALSE(table->LockForRead()->has_ysql_ddl_txn_verifier_state());

  // Once the rollback finishes, the verifier forgets the transaction and t takes new DDL.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_alter_schema) = false;
  thread_holder.JoinAll();
  ASSERT_OK(LoggedWaitFor(
      [&]() {
        return !catalog_manager.TEST_GetYsqlDdlVerificationState(txn.transaction_id).has_value();
      },
      MonoDelta::FromSeconds(60) * kTimeMultiplier,
      "Wait for the verifier to forget the transaction"));
  ASSERT_OK(conn.Execute("ALTER TABLE t ADD COLUMN b INT"));
  ASSERT_OK(wait_for_no_mark("Wait for the ALTER TABLE verification to finish"));
}

// A table left marked by a DDL transaction that the verifier does not track is verified again by
// the next DDL on it, instead of refusing DDL until the master leader changes (#39702).
TEST_F(PgDdlTransactionMiniClusterTest, DdlOnTableMarkedByUntrackedTxn) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_ddl_transaction_wait_for_ddl_verification) = false;
  auto client = ASSERT_RESULT(cluster_->CreateClient());
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t (k INT PRIMARY KEY)"));
  const auto table_id = ASSERT_RESULT(GetTableIdByTableName(client.get(), kDatabase, "t"));
  auto& catalog_manager = ASSERT_RESULT(cluster_->GetLeaderMiniMaster())->catalog_manager_impl();
  auto table = catalog_manager.GetTableInfo(table_id);
  auto wait_for_no_mark = [&table](const std::string& description) {
    return LoggedWaitFor(
        [&table]() { return !table->LockForRead()->has_ysql_ddl_txn_verifier_state(); },
        MonoDelta::FromSeconds(60) * kTimeMultiplier, description);
  };
  ASSERT_OK(wait_for_no_mark("Wait for the CREATE TABLE verification to finish"));

  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("ALTER TABLE t ADD COLUMN a INT"));
  const auto txn =
      ASSERT_RESULT(TransactionMetadata::FromPB(table->LockForRead()->pb.transaction()));
  // Make the verifier forget the transaction while t is still marked by it.
  catalog_manager.RemoveDdlTransactionState(table_id, {txn.transaction_id});
  ASSERT_OK(conn.Execute("ROLLBACK"));
  ASSERT_TRUE(table->LockForRead()->has_ysql_ddl_txn_verifier_state());

  // The first DDL on t may be refused, but has the transaction verified, which clears the mark.
  auto conn2 = ASSERT_RESULT(Connect());
  ASSERT_OK(LoggedWaitFor(
      [&conn2]() -> Result<bool> {
        auto s = conn2.Execute("ALTER TABLE t ADD COLUMN b INT");
        if (!s.ok()) {
          LOG(INFO) << "ALTER TABLE failed: " << s;
        }
        return s.ok();
      },
      MonoDelta::FromSeconds(60) * kTimeMultiplier, "Wait for DDL on t to succeed"));
  ASSERT_OK(wait_for_no_mark("Wait for the ALTER TABLE verification to finish"));
  // The rollback removed column a from the DocDB schema.
  ASSERT_OK(conn2.Execute("ALTER TABLE t ADD COLUMN a INT"));
}

// The background retry also clears a mark left by a DDL transaction that the verifier does not
// track, when no other DDL comes to the table (#39702).
TEST_F(PgDdlTransactionMiniClusterTest, BackgroundRetryClearsUntrackedMark) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_ddl_transaction_wait_for_ddl_verification) = false;
  auto client = ASSERT_RESULT(cluster_->CreateClient());
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t (k INT PRIMARY KEY)"));
  const auto table_id = ASSERT_RESULT(GetTableIdByTableName(client.get(), kDatabase, "t"));
  auto& catalog_manager = ASSERT_RESULT(cluster_->GetLeaderMiniMaster())->catalog_manager_impl();
  auto table = catalog_manager.GetTableInfo(table_id);
  auto wait_for_no_mark = [&table](const std::string& description) {
    return LoggedWaitFor(
        [&table]() { return !table->LockForRead()->has_ysql_ddl_txn_verifier_state(); },
        MonoDelta::FromSeconds(60) * kTimeMultiplier, description);
  };
  ASSERT_OK(wait_for_no_mark("Wait for the CREATE TABLE verification to finish"));

  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("ALTER TABLE t ADD COLUMN a INT"));
  const auto txn =
      ASSERT_RESULT(TransactionMetadata::FromPB(table->LockForRead()->pb.transaction()));
  // Make the verifier forget the transaction while t is still marked by it.
  catalog_manager.RemoveDdlTransactionState(table_id, {txn.transaction_id});
  ASSERT_OK(conn.Execute("ROLLBACK"));
  ASSERT_TRUE(table->LockForRead()->has_ysql_ddl_txn_verifier_state());

  // Untracked marks are looked for on every fifth retry.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_ddl_post_processing_failed_verification_retry_secs) = 1;
  ASSERT_OK(wait_for_no_mark("Wait for the background retry to clear the mark on t"));
  // The rollback removed column a from the DocDB schema.
  ASSERT_OK(conn.Execute("ALTER TABLE t ADD COLUMN a INT"));
}

TEST_F(PgDdlTransactionTest, TestRenameIndexAndTruncateInTxn) {
  auto conn = ASSERT_RESULT(Connect());

  const std::string kTable = "rename_truncate_tbl";
  const std::string kIndex = "rename_truncate_idx";
  const std::string kRenamedIndex = "rename_truncate_idx_new";

  ASSERT_OK(conn.ExecuteFormat("DROP TABLE IF EXISTS $0 CASCADE", kTable));
  ASSERT_OK(conn.ExecuteFormat("CREATE TABLE $0 (k INT PRIMARY KEY, v INT)", kTable));
  ASSERT_OK(conn.ExecuteFormat("CREATE INDEX $0 ON $1 (v)", kIndex, kTable));
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 VALUES (1, 1)", kTable));

  ASSERT_OK(cluster_->SetFlagOnTServers(
    "report_ysql_ddl_txn_status_to_master", "false"));

  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.ExecuteFormat("ALTER INDEX $0 RENAME TO $1", kIndex, kRenamedIndex));
  ASSERT_OK(conn.ExecuteFormat("TRUNCATE TABLE $0", kTable));
  ASSERT_OK(conn.Execute("COMMIT"));

  for (size_t i = 0; i != cluster_->num_masters(); ++i) {
    ASSERT_TRUE(cluster_->master(i)->IsProcessAlive())
        << "Master " << i << " fatally exited";
  }
}

TEST_F(PgDdlTransactionTest, TestNoSkipIntentsWriteOnSavepoint) {
  auto client = ASSERT_RESULT(cluster_->CreateClient());
  auto conn = ASSERT_RESULT(Connect());

  ASSERT_OK(conn.Execute("SET yb_enable_new_relation_fastpath_write = true"));
  ASSERT_OK(conn.Execute("SET yb_enable_new_relation_fastpath_write_in_txn_blocks = true"));

  const int nrows = 100;
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("CREATE TABLE users (first_name TEXT, last_name TEXT)"));
  ASSERT_OK(conn.Execute("CREATE TABLE users2 (first_name TEXT, last_name TEXT)"));
  ASSERT_OK(conn.Execute("CREATE TABLE users3 (first_name TEXT, last_name TEXT)"));
  ASSERT_OK(conn.ExecuteFormat(
      "INSERT INTO users SELECT md5(random()::text), md5(random()::text) FROM "
      "(SELECT * FROM generate_series(1,$0) AS id) AS id", nrows));
  ASSERT_OK(conn.Execute("SAVEPOINT sp1; -- currentSubTransactionId = 2"));
  ASSERT_OK(conn.ExecuteFormat(
      "INSERT INTO users2 SELECT md5(random()::text), md5(random()::text) FROM "
      "(SELECT * FROM generate_series(1,$0) AS id) AS id", nrows));
  ASSERT_OK(conn.Execute("SAVEPOINT sp2; -- currentSubTransactionId = 3"));
  ASSERT_OK(conn.ExecuteFormat(
      "INSERT INTO users3 SELECT md5(random()::text), md5(random()::text) FROM "
      "(SELECT * FROM generate_series(1,$0) AS id) AS id", nrows));
  ASSERT_OK(conn.Execute("ROLLBACK TO SAVEPOINT sp2; -- currentSubTransactionId = 2"));
  ASSERT_OK(conn.Execute("COMMIT"));

  auto count = ASSERT_RESULT(conn.FetchRow<PGUint64>(("SELECT COUNT(*) FROM users")));
  ASSERT_EQ(count, nrows);
  count = ASSERT_RESULT(conn.FetchRow<PGUint64>(("SELECT COUNT(*) FROM users2")));
  ASSERT_EQ(count, nrows);
  count = ASSERT_RESULT(conn.FetchRow<PGUint64>(("SELECT COUNT(*) FROM users3")));
  ASSERT_EQ(count, 0);
}

class PgDdlSavepointMiniClusterTest : public PgMiniTestBase,
                                      public ::testing::WithParamInterface<TestCommit> {
 protected:
  void SetUp() override {
    ToggleDDLMode(/* use_legacy = */ false);
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_yb_enable_ddl_savepoint_support) = true;

    // Disable READ_COMMITTED isolation because it creates additional savepoints (sub_transactions)
    // for a statement that requires special handling when asserting the size of
    // ysql_ddl_txn_verifier_state.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_yb_enable_read_committed_isolation) = false;
    pgwrapper::PgMiniTestBase::SetUp();
  }

  struct PersistedColumnInformation {
    std::string name;
    PersistentDataType persistent_data_type;
    MarkedForDeletion marked_for_deletion;
  };

  void ValidateSchemaColumns(
      const SchemaPB& schema,
      const std::vector<PersistedColumnInformation>& expected_column_informations) {
    std::unordered_map<std::string, const ColumnSchemaPB*> schema_columns;
    for (const auto& column : schema.columns()) {
      schema_columns[column.name()] = &column;
    }

    EXPECT_EQ(schema_columns.size(), expected_column_informations.size());
    for (const auto& [column_name, expected_column_type, expected_marked_for_deletion] :
         expected_column_informations) {
      SCOPED_TRACE(Format("column_name: $0", column_name));
      auto column_info = *ASSERT_NOTNULL(FindOrNull(schema_columns, column_name));
      EXPECT_EQ(column_info->type().main(), expected_column_type);
      EXPECT_EQ(
          MarkedForDeletion(column_info->marked_for_deletion()), expected_marked_for_deletion);
    }
  }

  struct ColumnInformation {
    std::string name;
    DataType data_type;
  };

  void ValidateTabletSchema(
      const TableId table_id, const std::vector<ColumnInformation>& expected_column_informations) {
    auto tablet_peers = ListTableTabletPeers(cluster_.get(), table_id, ListPeersFilter::kLeaders);

    for (const auto& peer : tablet_peers) {
      auto tablet = peer->shared_tablet_maybe_null();
      if (!tablet) {
        continue;
      }

      auto table_schema = ASSERT_RESULT(tablet->metadata()->GetTableInfo(table_id))->schema();
      std::unordered_map<std::string, const ColumnSchema*> schema_columns;
      for (const auto& column : table_schema.columns()) {
        schema_columns[column.name()] = &column;
      }

      EXPECT_EQ(schema_columns.size(), expected_column_informations.size());
      for (const auto& [column_name, expected_column_type] : expected_column_informations) {
        SCOPED_TRACE(Format("column_name: $0", column_name));
        auto column_info = *ASSERT_NOTNULL(FindOrNull(schema_columns, column_name));
        EXPECT_EQ(column_info->type()->main(), expected_column_type);
      }
    }
  }

  Status WaitForTableDeletionToFinish(client::YBClient* client, const std::string& table_id) {
    return LoggedWaitFor([&]() -> Result<bool> {
      bool table_found = false;
      const auto tables = VERIFY_RESULT(client->ListTables());
      for (const auto& t : tables) {
        if (t.namespace_name() == "yugabyte" && t.table_id() == table_id) {
          table_found = true;
          break;
        }
      }
      return !table_found;
    }, MonoDelta::FromSeconds(60), "Wait for Table deletion to finish for table " + table_id);
  }
};

INSTANTIATE_TEST_CASE_P(bool, PgDdlSavepointMiniClusterTest,
    ::testing::Values(TestCommit::kFalse, TestCommit::kTrue));

TEST_P(PgDdlSavepointMiniClusterTest, TestTransactionStateMultipleSubTransactions) {
  auto client = ASSERT_RESULT(cluster_->CreateClient());
  auto conn = ASSERT_RESULT(Connect());
  auto& catalog_manager = ASSERT_RESULT(cluster_->GetLeaderMiniMaster())->catalog_manager();

  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.ExecuteFormat("CREATE TABLE $0 (k INT PRIMARY KEY, v INT)", kTableName));
  auto table_id = ASSERT_RESULT(GetTableIdByTableName(client.get(), "yugabyte", kTableName));
  auto table_info = catalog_manager.GetTableInfo(table_id);
  ASSERT_EQ(table_info->LockForRead()->ysql_ddl_txn_verifier_state().size(), 1);

  ASSERT_OK(conn.Execute("SAVEPOINT a"));
  ASSERT_OK(conn.ExecuteFormat("ALTER TABLE $0 ADD COLUMN b TEXT", kTableName));
  ASSERT_OK(conn.ExecuteFormat("ALTER TABLE $0 ADD COLUMN c TEXT", kTableName));
  ASSERT_EQ(table_info->LockForRead()->ysql_ddl_txn_verifier_state().size(), 2);

  ASSERT_OK(conn.Execute("SAVEPOINT b"));
  ASSERT_OK(conn.ExecuteFormat("DROP TABLE $0", kTableName));

  ASSERT_OK(conn.Execute("SAVEPOINT c"));
  ASSERT_OK(conn.ExecuteFormat("CREATE TABLE $0 (k INT PRIMARY KEY, v INT)", kTableName2));
  auto new_table_id = ASSERT_RESULT(GetTableIdByTableName(client.get(), "yugabyte", kTableName2));
  auto new_table_info = catalog_manager.GetTableInfo(new_table_id);

  // 'table' must have 3 ddl verification states due to the 2 savepoints 'a' and 'b'. Savepoint 'c'
  // is not relevant here since it is after the DROP TABLE. The CREATE TABLE post that creates a new
  // DocDB table with a different table_id.
  auto table_verifier_states = table_info->LockForRead()->ysql_ddl_txn_verifier_state();
  ASSERT_EQ(table_verifier_states.size(), 3);
  VerifyDdlOps(table_verifier_states[0], DdlOp::kCreate);
  VerifyDdlOps(table_verifier_states[1], DdlOp::kAlter);
  VerifyDdlOps(table_verifier_states[2], DdlOp::kDrop);
  ASSERT_TRUE(table_info->LockForRead()->is_being_created_by_ysql_ddl_txn());
  ASSERT_TRUE(table_info->LockForRead()->is_being_altered_by_ysql_ddl_txn());
  ASSERT_TRUE(table_info->LockForRead()->is_being_deleted_by_ysql_ddl_txn());
  ValidateSchemaColumns(
      table_verifier_states[1].previous_schema(),
      {{.name = "k",
        .persistent_data_type = PersistentDataType::INT32,
        .marked_for_deletion = MarkedForDeletion::kFalse},
       {.name = "v",
        .persistent_data_type = PersistentDataType::INT32,
        .marked_for_deletion = MarkedForDeletion::kFalse}});

  // 'new_table' must have only 1 ddl verification state
  auto new_table_verifier_states = new_table_info->LockForRead()->ysql_ddl_txn_verifier_state();
  ASSERT_EQ(new_table_verifier_states.size(), 1);
  VerifyDdlOps(new_table_verifier_states[0], DdlOp::kCreate);
  ASSERT_TRUE(new_table_info->LockForRead()->is_being_created_by_ysql_ddl_txn());
  ASSERT_FALSE(new_table_info->LockForRead()->is_being_altered_by_ysql_ddl_txn());
  ASSERT_FALSE(new_table_info->LockForRead()->is_being_deleted_by_ysql_ddl_txn());

  if (GetParam()) {
    ASSERT_OK(conn.Execute("COMMIT"));
    ASSERT_FALSE(table_info->LockForRead()->has_ysql_ddl_txn_verifier_state());
    ASSERT_FALSE(new_table_info->LockForRead()->has_ysql_ddl_txn_verifier_state());
  } else {
    ASSERT_OK(conn.Execute("ROLLBACK"));
  }
}

// Test multiple sub-transactions with DDLs that roll forward such as Drop Column and Drop Table.
TEST_P(PgDdlSavepointMiniClusterTest, TestTransactionStateRollForwards) {
  auto client = ASSERT_RESULT(cluster_->CreateClient());
  auto conn = ASSERT_RESULT(Connect());
  auto& catalog_mgr = ASSERT_RESULT(cluster_->GetLeaderMiniMaster())->catalog_manager();

  ASSERT_OK(conn.ExecuteFormat(
      "CREATE TABLE $0 (a int primary key, b text, c text, d text, e text, f text)", kTableName));
  ASSERT_OK(conn.ExecuteFormat("CREATE TABLE $0 (k INT PRIMARY KEY, v INT)", kTableName2));
  ASSERT_OK(conn.Execute("BEGIN"));

  ASSERT_OK(conn.ExecuteFormat("ALTER TABLE $0 DROP COLUMN b", kTableName));
  ASSERT_OK(conn.ExecuteFormat("DROP TABLE $0", kTableName2));
  ASSERT_OK(conn.Execute("SAVEPOINT a"));
  ASSERT_OK(conn.ExecuteFormat("ALTER TABLE $0 DROP COLUMN c", kTableName));

  auto table_id = ASSERT_RESULT(GetTableIdByTableName(client.get(), "yugabyte", kTableName));
  auto table = catalog_mgr.GetTableInfo(table_id);
  auto table_verifier_states = table->LockForRead()->ysql_ddl_txn_verifier_state();
  ASSERT_EQ(table_verifier_states.size(), 2);
  VerifyDdlOps(table_verifier_states[0], DdlOp::kAlter);
  // All columns from 'a' to 'f' exist including 'b'.
  ValidateSchemaColumns(
      table_verifier_states[0].previous_schema(),
      {{.name = "a",
        .persistent_data_type = PersistentDataType::INT32,
        .marked_for_deletion = MarkedForDeletion::kFalse},
       {.name = "b",
        .persistent_data_type = PersistentDataType::STRING,
        .marked_for_deletion = MarkedForDeletion::kFalse},
       {.name = "c",
        .persistent_data_type = PersistentDataType::STRING,
        .marked_for_deletion = MarkedForDeletion::kFalse},
       {.name = "d",
        .persistent_data_type = PersistentDataType::STRING,
        .marked_for_deletion = MarkedForDeletion::kFalse},
       {.name = "e",
        .persistent_data_type = PersistentDataType::STRING,
        .marked_for_deletion = MarkedForDeletion::kFalse},
       {.name = "f",
        .persistent_data_type = PersistentDataType::STRING,
        .marked_for_deletion = MarkedForDeletion::kFalse}});
  VerifyDdlOps(table_verifier_states[1], DdlOp::kAlter);
  // 'b' must be marked for deletion due to the DROP COLUMN operation.
  ValidateSchemaColumns(
      table_verifier_states[1].previous_schema(),
      {{.name = "a",
        .persistent_data_type = PersistentDataType::INT32,
        .marked_for_deletion = MarkedForDeletion::kFalse},
       {.name = "b",
        .persistent_data_type = PersistentDataType::STRING,
        .marked_for_deletion = MarkedForDeletion::kTrue},
       {.name = "c",
        .persistent_data_type = PersistentDataType::STRING,
        .marked_for_deletion = MarkedForDeletion::kFalse},
       {.name = "d",
        .persistent_data_type = PersistentDataType::STRING,
        .marked_for_deletion = MarkedForDeletion::kFalse},
       {.name = "e",
        .persistent_data_type = PersistentDataType::STRING,
        .marked_for_deletion = MarkedForDeletion::kFalse},
       {.name = "f",
        .persistent_data_type = PersistentDataType::STRING,
        .marked_for_deletion = MarkedForDeletion::kFalse}});

  auto table_id_2 = ASSERT_RESULT(GetTableIdByTableName(client.get(), "yugabyte", kTableName2));
  auto table_2 = catalog_mgr.GetTableInfo(table_id_2);
  auto table_2_verifier_states = table_2->LockForRead()->ysql_ddl_txn_verifier_state();
  ASSERT_EQ(table_2_verifier_states.size(), 1);
  VerifyDdlOps(table_2_verifier_states[0], DdlOp::kDrop);

  if (GetParam()) {
    ASSERT_OK(conn.Execute("COMMIT"));
  } else {
    ASSERT_OK(conn.Execute("ROLLBACK"));
  }
  ASSERT_FALSE(table->LockForRead()->has_ysql_ddl_txn_verifier_state());
  ASSERT_FALSE(table_2->LockForRead()->has_ysql_ddl_txn_verifier_state());
}

TEST_P(PgDdlSavepointMiniClusterTest, TestRollbackToSavepoints) {
  auto client = ASSERT_RESULT(cluster_->CreateClient());
  auto conn = ASSERT_RESULT(Connect());
  auto& catalog_mgr = ASSERT_RESULT(cluster_->GetLeaderMiniMaster())->catalog_manager();

  ASSERT_OK(conn.ExecuteFormat("DROP TABLE IF EXISTS $0", kTableName));

  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.ExecuteFormat(
      "CREATE TABLE $0 (a int primary key, b text, c text, d text, e text, f text)", kTableName));
  ASSERT_OK(conn.Execute("SAVEPOINT a"));
  ASSERT_OK(conn.ExecuteFormat("ALTER TABLE $0 ADD COLUMN g TEXT", kTableName));
  ASSERT_OK(conn.Execute("SAVEPOINT b"));
  ASSERT_OK(conn.ExecuteFormat("ALTER TABLE $0 DROP COLUMN b", kTableName));
  ASSERT_OK(conn.Execute("SAVEPOINT c"));
  ASSERT_OK(conn.ExecuteFormat("DROP TABLE $0", kTableName));

  ASSERT_OK(conn.Execute("ROLLBACK TO SAVEPOINT c"));
  auto table_id = ASSERT_RESULT(GetTableIdByTableName(client.get(), "yugabyte", kTableName));
  // Column 'b' stays, marked for deletion, until commit: ROLLBACK TO SAVEPOINT b brings it back.
  ValidateTabletSchema(
      table_id, {{.name = "a", .data_type = DataType::INT32},
                 {.name = "b", .data_type = DataType::STRING},
                 {.name = "c", .data_type = DataType::STRING},
                 {.name = "d", .data_type = DataType::STRING},
                 {.name = "e", .data_type = DataType::STRING},
                 {.name = "f", .data_type = DataType::STRING},
                 {.name = "g", .data_type = DataType::STRING}});

  auto table = catalog_mgr.GetTableInfo(table_id);
  auto table_verifier_states = table->LockForRead()->ysql_ddl_txn_verifier_state();
  ASSERT_EQ(table_verifier_states.size(), 3);
  VerifyDdlOps(table_verifier_states[0], DdlOp::kCreate);
  VerifyDdlOps(table_verifier_states[1], DdlOp::kAlter);
  // Column 'g' won't exist in the previous_schema since it was created as part of savepoint 'b'.
  ValidateSchemaColumns(
      table_verifier_states[1].previous_schema(),
      {{.name = "a",
        .persistent_data_type = PersistentDataType::INT32,
        .marked_for_deletion = MarkedForDeletion::kFalse},
       {.name = "b",
        .persistent_data_type = PersistentDataType::STRING,
        .marked_for_deletion = MarkedForDeletion::kFalse},
       {.name = "c",
        .persistent_data_type = PersistentDataType::STRING,
        .marked_for_deletion = MarkedForDeletion::kFalse},
       {.name = "d",
        .persistent_data_type = PersistentDataType::STRING,
        .marked_for_deletion = MarkedForDeletion::kFalse},
       {.name = "e",
        .persistent_data_type = PersistentDataType::STRING,
        .marked_for_deletion = MarkedForDeletion::kFalse},
       {.name = "f",
        .persistent_data_type = PersistentDataType::STRING,
        .marked_for_deletion = MarkedForDeletion::kFalse}});
  VerifyDdlOps(table_verifier_states[2], DdlOp::kAlter);
  // Column 'g' exists now in previous_schema.
  ValidateSchemaColumns(
      table_verifier_states[2].previous_schema(),
      {{.name = "a",
        .persistent_data_type = PersistentDataType::INT32,
        .marked_for_deletion = MarkedForDeletion::kFalse},
       {.name = "b",
        .persistent_data_type = PersistentDataType::STRING,
        .marked_for_deletion = MarkedForDeletion::kFalse},
       {.name = "c",
        .persistent_data_type = PersistentDataType::STRING,
        .marked_for_deletion = MarkedForDeletion::kFalse},
       {.name = "d",
        .persistent_data_type = PersistentDataType::STRING,
        .marked_for_deletion = MarkedForDeletion::kFalse},
       {.name = "e",
        .persistent_data_type = PersistentDataType::STRING,
        .marked_for_deletion = MarkedForDeletion::kFalse},
       {.name = "f",
        .persistent_data_type = PersistentDataType::STRING,
        .marked_for_deletion = MarkedForDeletion::kFalse},
       {.name = "g",
        .persistent_data_type = PersistentDataType::STRING,
        .marked_for_deletion = MarkedForDeletion::kFalse}});

  ASSERT_OK(conn.Execute("ROLLBACK TO SAVEPOINT b"));
  // Drop of column 'b' must be rolled back now.
  ValidateTabletSchema(
      table_id, {{.name = "a", .data_type = DataType::INT32},
                 {.name = "b", .data_type = DataType::STRING},
                 {.name = "c", .data_type = DataType::STRING},
                 {.name = "d", .data_type = DataType::STRING},
                 {.name = "e", .data_type = DataType::STRING},
                 {.name = "f", .data_type = DataType::STRING},
                 {.name = "g", .data_type = DataType::STRING}});
  table_verifier_states = table->LockForRead()->ysql_ddl_txn_verifier_state();
  ASSERT_EQ(table_verifier_states.size(), 2);
  VerifyDdlOps(table_verifier_states[0], DdlOp::kCreate);
  VerifyDdlOps(table_verifier_states[1], DdlOp::kAlter);

  ASSERT_OK(conn.Execute("ROLLBACK TO SAVEPOINT a"));
  // Column 'g' doesn't exist anymore.
  ValidateTabletSchema(
      table_id, {{.name = "a", .data_type = DataType::INT32},
                 {.name = "b", .data_type = DataType::STRING},
                 {.name = "c", .data_type = DataType::STRING},
                 {.name = "d", .data_type = DataType::STRING},
                 {.name = "e", .data_type = DataType::STRING},
                 {.name = "f", .data_type = DataType::STRING}});
  table_verifier_states = table->LockForRead()->ysql_ddl_txn_verifier_state();
  ASSERT_EQ(table_verifier_states.size(), 1);
  VerifyDdlOps(table_verifier_states[0], DdlOp::kCreate);

  if (GetParam()) {
    ASSERT_OK(conn.Execute("COMMIT"));
  } else {
    ASSERT_OK(conn.Execute("ROLLBACK"));
  }
  ASSERT_FALSE(table->LockForRead()->has_ysql_ddl_txn_verifier_state());
}

// Tests that rollback to savepoint which involves DROP and CREATE TABLE with same name works.
TEST_P(PgDdlSavepointMiniClusterTest, TestRollbackToSavepointWithDropCreateTableSameName) {
  auto client = ASSERT_RESULT(cluster_->CreateClient());
  auto conn = ASSERT_RESULT(Connect());
  auto& catalog_mgr = ASSERT_RESULT(cluster_->GetLeaderMiniMaster())->catalog_manager();

  ASSERT_OK(conn.ExecuteFormat("DROP TABLE IF EXISTS $0", kTableName));

  ASSERT_OK(conn.ExecuteFormat(
    "CREATE TABLE $0 (a int primary key, b text, c text, d text, e text, f text)", kTableName));
  auto table_id = ASSERT_RESULT(GetTableIdByTableName(client.get(), "yugabyte", kTableName));
  auto table = catalog_mgr.GetTableInfo(table_id);

  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("SAVEPOINT a"));
  ASSERT_OK(conn.ExecuteFormat("DROP TABLE $0", kTableName));
  ASSERT_OK(conn.ExecuteFormat("CREATE TABLE $0 (a int, b text, c text, d text)", kTableName));

  auto table_verifier_states = table->LockForRead()->ysql_ddl_txn_verifier_state();
  ASSERT_EQ(table_verifier_states.size(), 1);
  VerifyDdlOps(table_verifier_states[0], DdlOp::kDrop);

  // Get the id of the table created with the same name but after the drop statement.
  // The GetTableIdByTableName function cannot be used here because it returns the id of the first
  // table with the given name. In this case, there are two. So we need to choose the one different
  // from the first table.
  std::string table_id_after_drop;
  {
    const auto tables = ASSERT_RESULT(client->ListTables());
    for (const auto& t : tables) {
      if (t.namespace_name() == "yugabyte" && t.table_name() == kTableName &&
          t.table_id() != table_id) {
        table_id_after_drop = t.table_id();
      }
    }
  }
  ASSERT_FALSE(table_id_after_drop.empty());
  auto table_after_drop = catalog_mgr.GetTableInfo(table_id_after_drop);
  ASSERT_EQ(table_after_drop->LockForRead()->ysql_ddl_txn_verifier_state().size(), 1);
  VerifyDdlOps(table_after_drop->LockForRead()->ysql_ddl_txn_verifier_state()[0], DdlOp::kCreate);

  ASSERT_OK(conn.Execute("ROLLBACK TO SAVEPOINT a"));
  ValidateTabletSchema(
      table_id, {{.name = "a", .data_type = DataType::INT32},
                 {.name = "b", .data_type = DataType::STRING},
                 {.name = "c", .data_type = DataType::STRING},
                 {.name = "d", .data_type = DataType::STRING},
                 {.name = "e", .data_type = DataType::STRING},
                 {.name = "f", .data_type = DataType::STRING}});
  ASSERT_FALSE(table->LockForRead()->has_ysql_ddl_txn_verifier_state());
  ASSERT_OK(WaitForTableDeletionToFinish(client.get(), table_id_after_drop));
  ASSERT_FALSE(table_after_drop->LockForRead()->has_ysql_ddl_txn_verifier_state());

  if (GetParam()) {
    ASSERT_OK(conn.Execute("COMMIT"));
  } else {
    ASSERT_OK(conn.Execute("ROLLBACK"));
  }
  ASSERT_FALSE(table->LockForRead()->has_ysql_ddl_txn_verifier_state());
  ASSERT_FALSE(table_after_drop->LockForRead()->has_ysql_ddl_txn_verifier_state());
}

TEST_P(PgDdlSavepointMiniClusterTest, TestRollbackToSavepointWithNestedSavepoint) {
  auto client = ASSERT_RESULT(cluster_->CreateClient());
  auto conn = ASSERT_RESULT(Connect());
  auto& catalog_mgr = ASSERT_RESULT(cluster_->GetLeaderMiniMaster())->catalog_manager();

  ASSERT_OK(conn.ExecuteFormat("DROP TABLE IF EXISTS $0", kTableName));

  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.ExecuteFormat("CREATE TABLE $0 (a INT, b INT)", kTableName));
  ASSERT_OK(conn.Execute("SAVEPOINT a"));
  ASSERT_OK(conn.ExecuteFormat("ALTER TABLE $0 ADD COLUMN c TEXT", kTableName));
  ASSERT_OK(conn.Execute("SAVEPOINT b"));
  ASSERT_OK(conn.ExecuteFormat("ALTER TABLE $0 ADD COLUMN d TEXT", kTableName));
  ASSERT_OK(conn.ExecuteFormat("ALTER TABLE $0 DROP COLUMN b", kTableName));

  // Rollback to savepoint a -> should remove column 'c', 'd', and bring back column 'b'.
  ASSERT_OK(conn.Execute("ROLLBACK TO SAVEPOINT a"));
  auto table_id = ASSERT_RESULT(GetTableIdByTableName(client.get(), "yugabyte", kTableName));
  ValidateTabletSchema(
      table_id, {{"ybrowid", DataType::BINARY},
                 {"a", DataType::INT32},
                 {"b", DataType::INT32}});
  auto table = catalog_mgr.GetTableInfo(table_id);
  auto table_verifier_states = table->LockForRead()->ysql_ddl_txn_verifier_state();
  ASSERT_EQ(table_verifier_states.size(), 1);
  VerifyDdlOps(table_verifier_states[0], DdlOp::kCreate);
  auto table_schema = ASSERT_RESULT(table->GetSchema());
  ASSERT_EQ(table_schema.num_columns(), 3); // Only column 'ybrowid', 'a' and 'b'.
  ASSERT_EQ(table_schema.columns()[0].name(), "ybrowid");
  ASSERT_EQ(table_schema.columns()[1].name(), "a");
  ASSERT_EQ(table_schema.columns()[2].name(), "b");

  ASSERT_OK(conn.ExecuteFormat("ALTER TABLE $0 ADD COLUMN e TEXT", kTableName));
  table_verifier_states = table->LockForRead()->ysql_ddl_txn_verifier_state();
  ASSERT_EQ(table_verifier_states.size(), 2);
  VerifyDdlOps(table_verifier_states[0], DdlOp::kCreate);
  VerifyDdlOps(table_verifier_states[1], DdlOp::kAlter);

  if (GetParam()) {
    ASSERT_OK(conn.Execute("COMMIT"));
  } else {
    ASSERT_OK(conn.Execute("ROLLBACK"));
  }
  ASSERT_FALSE(table->LockForRead()->has_ysql_ddl_txn_verifier_state());
}

TEST_P(PgDdlSavepointMiniClusterTest, TestRollbackToSavepointWithReleaseSavepoint) {
  auto client = ASSERT_RESULT(cluster_->CreateClient());
  auto conn = ASSERT_RESULT(Connect());
  auto& catalog_mgr = ASSERT_RESULT(cluster_->GetLeaderMiniMaster())->catalog_manager();

  ASSERT_OK(conn.ExecuteFormat("DROP TABLE IF EXISTS $0", kTableName));

  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.ExecuteFormat("CREATE TABLE $0 (a INT, b INT)", kTableName));
  auto table_id = ASSERT_RESULT(GetTableIdByTableName(client.get(), "yugabyte", kTableName));
  ASSERT_OK(conn.Execute("SAVEPOINT a"));
  ASSERT_OK(conn.ExecuteFormat("DROP TABLE $0", kTableName));
  ASSERT_OK(conn.Execute("SAVEPOINT b"));
  ASSERT_OK(conn.ExecuteFormat("CREATE TABLE $0 (a INT, b INT)", kTableName));
  std::string table_id_after_drop;
  {
    const auto tables = ASSERT_RESULT(client->ListTables());
    for (const auto& t : tables) {
      if (t.namespace_name() == "yugabyte" && t.table_name() == kTableName &&
          t.table_id() != table_id) {
        table_id_after_drop = t.table_id();
      }
    }
  }
  ASSERT_FALSE(table_id_after_drop.empty());
  // Hold the TableInfo now: once the rollback below deletes this table, the catalog manager's
  // background cleanup erases it from its table map and GetTableInfo returns null.
  auto table_after_drop = catalog_mgr.GetTableInfo(table_id_after_drop);
  ASSERT_OK(conn.ExecuteFormat("ALTER TABLE $0 DROP COLUMN b", kTableName));
  ASSERT_OK(conn.Execute("RELEASE SAVEPOINT b"));
  ASSERT_OK(conn.Execute("SAVEPOINT c"));
  ASSERT_OK(conn.ExecuteFormat("ALTER TABLE $0 ADD COLUMN c INT", kTableName));

  // Rollback to savepoint a -> should bring bring the earlier table with column 'a' and 'b'.
  ASSERT_OK(conn.Execute("ROLLBACK TO SAVEPOINT a"));
  ValidateTabletSchema(
      table_id, {{"ybrowid", DataType::BINARY},
                 {"a", DataType::INT32},
                 {"b", DataType::INT32}});
  auto table = catalog_mgr.GetTableInfo(table_id);
  auto table_verifier_states = table->LockForRead()->ysql_ddl_txn_verifier_state();
  ASSERT_EQ(table_verifier_states.size(), 1);
  VerifyDdlOps(table_verifier_states[0], DdlOp::kCreate);
  auto table_schema = ASSERT_RESULT(table->GetSchema());
  ASSERT_EQ(table_schema.num_columns(), 3); // Only column 'ybrowid', 'a' and 'b'.
  ASSERT_EQ(table_schema.columns()[0].name(), "ybrowid");
  ASSERT_EQ(table_schema.columns()[1].name(), "a");
  ASSERT_EQ(table_schema.columns()[2].name(), "b");

  ASSERT_OK(WaitForTableDeletionToFinish(client.get(), table_id_after_drop));
  ASSERT_FALSE(table_after_drop->LockForRead()->has_ysql_ddl_txn_verifier_state());

  ASSERT_OK(conn.ExecuteFormat("ALTER TABLE $0 ADD COLUMN e TEXT", kTableName));
  table_verifier_states = table->LockForRead()->ysql_ddl_txn_verifier_state();
  ASSERT_EQ(table_verifier_states.size(), 2);
  VerifyDdlOps(table_verifier_states[0], DdlOp::kCreate);
  VerifyDdlOps(table_verifier_states[1], DdlOp::kAlter);

  if (GetParam()) {
    ASSERT_OK(conn.Execute("COMMIT"));
  } else {
    ASSERT_OK(conn.Execute("ROLLBACK"));
  }
  ASSERT_FALSE(table->LockForRead()->has_ysql_ddl_txn_verifier_state());
}

// Test case for https://github.com/yugabyte/yugabyte-db/issues/30721.
TEST_P(PgDdlSavepointMiniClusterTest, TestRollbackToSavepointWithSlowIndexDeletion) {
  if (GetParam()) {
    return;
  }

  auto conn = ASSERT_RESULT(Connect());

  ASSERT_OK(conn.Execute("DROP TABLE IF EXISTS existing_table"));
  ASSERT_OK(conn.ExecuteFormat("DROP TABLE IF EXISTS $0", kTableName));
  ASSERT_OK(conn.Execute("CREATE TABLE existing_table (k INT PRIMARY KEY)"));
  ASSERT_OK(conn.Execute("INSERT INTO existing_table VALUES (1)"));

  // Ensure that the deletion of the base table is completed before we call
  // IsTableDeletionDueToRollbackToSubTxn for the index table.
  // With the fix to call IsTableDeletionDueToRollbackToSubTxn before initiating any tablet
  // deletion, this ordering is a no-op but this leads to test failures in the old buggy code where
  // we were calling it from within SendDeleteTabletRequest.
  SyncPoint::GetInstance()->LoadDependency({
      {
          "CatalogManager::CheckTableDeleted:AfterRemoveDdlTransactionState",
          "CatalogManager::SendDeleteTabletRequest:IndexTable",
      },
  });
  SyncPoint::GetInstance()->ClearTrace();
  SyncPoint::GetInstance()->EnableProcessing();

  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("SAVEPOINT sp"));
  ASSERT_OK(conn.ExecuteFormat("CREATE TABLE $0 (a INT PRIMARY KEY, b INT)", kTableName));
  ASSERT_OK(conn.ExecuteFormat("CREATE INDEX idx_$0 ON $0 (b)", kTableName));
  // The below insert is important to ensure that we have at least one operation on the index
  // tablets from this transaction. Otherwise, we will not see the transaction abort while deletion
  // of the tablet in the old buggy code.
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 VALUES (1, 1)", kTableName));
  ASSERT_OK(conn.Execute("ROLLBACK TO SAVEPOINT sp"));
  ASSERT_OK(conn.Execute("ALTER TABLE existing_table ADD COLUMN b INT"));
  ASSERT_OK(conn.Execute("INSERT INTO existing_table VALUES (2, 2)"));
  ASSERT_OK(conn.Execute("COMMIT"));

  SyncPoint::GetInstance()->DisableProcessing();

  ASSERT_OK(conn.Execute("DROP TABLE existing_table"));
}

TEST_P(PgDdlSavepointMiniClusterTest, TestRollbackToSavepointAfterStaleVerificationTaskFails) {
  auto client = ASSERT_RESULT(cluster_->CreateClient());
  auto& catalog_manager = ASSERT_RESULT(cluster_->GetLeaderMiniMaster())->catalog_manager_impl();
  auto conn = ASSERT_RESULT(Connect());
  auto conn2 = ASSERT_RESULT(Connect());

  ASSERT_OK(conn.ExecuteFormat("CREATE TABLE $0 (k INT PRIMARY KEY)", kTableName));
  ASSERT_OK(conn.ExecuteFormat("CREATE TABLE $0 (k INT PRIMARY KEY)", kTableName2));
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 VALUES (1), (2), (3)", kTableName2));
  auto table2_info = catalog_manager.GetTableInfo(
      ASSERT_RESULT(GetTableIdByTableName(client.get(), kDatabase, kTableName2)));

  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("SAVEPOINT a"));
  ASSERT_OK(conn.ExecuteFormat("ALTER TABLE $0 ADD COLUMN x INT", kTableName));
  ASSERT_OK(conn.Execute("ROLLBACK TO SAVEPOINT a"));
  ASSERT_OK(conn.Execute("SAVEPOINT b"));
  ASSERT_OK(conn.ExecuteFormat("DROP TABLE $0", kTableName2));
  const auto txn_id =
      ASSERT_RESULT(FullyDecodeTransactionId(table2_info->LockForRead()->pb_transaction_id()));

  // The stale task of the first ALTER fails only if it polls while conn2's ALTER owns the table's
  // verifier state. Keep conn2's transaction open until then: an autocommit ALTER can begin and
  // finish within the task's initial ysql_transaction_bg_task_wait_ms delay.
  ASSERT_OK(conn2.Execute("BEGIN"));
  ASSERT_OK(conn2.ExecuteFormat("ALTER TABLE $0 ADD COLUMN y INT", kTableName));
  ASSERT_OK(WaitFor(
      [&] {
        return catalog_manager.TEST_GetYsqlDdlVerificationState(txn_id) ==
               master::YsqlDdlVerificationState::kDdlPostProcessingFailed;
      },
      MonoDelta::FromSeconds(30), "Wait for the verification task of the first ALTER to fail"));
  ASSERT_OK(conn2.Execute("COMMIT"));

  ASSERT_OK(conn.Execute("ROLLBACK TO SAVEPOINT b"));
  ASSERT_OK(conn.Execute(GetParam() ? "COMMIT" : "ROLLBACK"));
  ASSERT_EQ(
      ASSERT_RESULT(conn.FetchRow<int64_t>(Format("SELECT COUNT(*) FROM $0", kTableName2))), 3);
}

// Test that a column dropped in a later savepoint than the one that created its table or added the
// column is only marked for deletion, so that ROLLBACK TO the earlier savepoint brings it back.
// 1. Create a table and insert rows.
// 2. In savepoint a, drop v (the table was created before a), then add w and fill it.
// 3. In savepoint b, drop w (w was added before b).
// 4. Check that the master marks both columns for deletion instead of removing them.
// 5. Roll back to b and check w's values, then to a and check v's values.
TEST_P(PgDdlSavepointMiniClusterTest, TestDropColumnInLaterSavepointIsTwoPhase) {
  constexpr int kNumRows = 10;
  auto client = ASSERT_RESULT(cluster_->CreateClient());
  auto conn = ASSERT_RESULT(Connect());
  auto& catalog_mgr = ASSERT_RESULT(cluster_->GetLeaderMiniMaster())->catalog_manager();
  const auto count_v_intact = Format("SELECT COUNT(*) FROM $0 WHERE v = k", kTableName);
  const auto count_w_intact = Format("SELECT COUNT(*) FROM $0 WHERE w = k", kTableName);

  // Step 1
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.ExecuteFormat("CREATE TABLE $0 (k INT PRIMARY KEY, v INT)", kTableName));
  ASSERT_OK(conn.ExecuteFormat(
      "INSERT INTO $0 SELECT g, g FROM generate_series(1, $1) g", kTableName, kNumRows));

  // Step 2
  ASSERT_OK(conn.Execute("SAVEPOINT a"));
  ASSERT_OK(conn.ExecuteFormat("ALTER TABLE $0 DROP COLUMN v", kTableName));
  ASSERT_OK(conn.ExecuteFormat("ALTER TABLE $0 ADD COLUMN w INT", kTableName));
  ASSERT_OK(conn.ExecuteFormat("UPDATE $0 SET w = k", kTableName));

  // Step 3
  ASSERT_OK(conn.Execute("SAVEPOINT b"));
  ASSERT_OK(conn.ExecuteFormat("ALTER TABLE $0 DROP COLUMN w", kTableName));

  // Step 4
  auto table_id = ASSERT_RESULT(GetTableIdByTableName(client.get(), "yugabyte", kTableName));
  auto table = catalog_mgr.GetTableInfo(table_id);
  ValidateSchemaColumns(
      table->LockForRead()->schema(),
      {{.name = "k",
        .persistent_data_type = PersistentDataType::INT32,
        .marked_for_deletion = MarkedForDeletion::kFalse},
       {.name = "v",
        .persistent_data_type = PersistentDataType::INT32,
        .marked_for_deletion = MarkedForDeletion::kTrue},
       {.name = "w",
        .persistent_data_type = PersistentDataType::INT32,
        .marked_for_deletion = MarkedForDeletion::kTrue}});

  // Step 5
  ASSERT_OK(conn.Execute("ROLLBACK TO SAVEPOINT b"));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int64_t>(count_w_intact)), kNumRows);
  ASSERT_OK(conn.Execute("ROLLBACK TO SAVEPOINT a"));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int64_t>(count_v_intact)), kNumRows);
  ASSERT_OK(conn.Execute(GetParam() ? "COMMIT" : "ROLLBACK"));
  if (GetParam()) {
    ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int64_t>(count_v_intact)), kNumRows);
  }
}

// Tests for #39490: a column dropped in a savepoint and brought back by a rollback to that
// savepoint keeps its values even when a compaction runs in between. The new-relation fast path
// writes the transaction's rows of a created or rewritten table straight to the regular DB, where a
// compaction discards the values of every column the tablets have recorded as deleted.
// Parameters: whether READ COMMITTED is enabled (it opens an internal savepoint per statement), and
// whether the transaction commits or rolls back at the end.
class PgDdlSavepointDropColumnDataTest
    : public PgMiniTestBase,
      public ::testing::WithParamInterface<std::tuple<bool, TestCommit>> {
 protected:
  static constexpr int kNumRows = 100;

  void SetUp() override {
    ToggleDDLMode(/* use_legacy = */ false);
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_yb_enable_ddl_savepoint_support) = true;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_yb_enable_read_committed_isolation) = ReadCommitted();
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_timestamp_history_retention_interval_sec) = 0;
    pgwrapper::PgMiniTestBase::SetUp();
  }

  static bool ReadCommitted() { return std::get<0>(GetParam()); }
  static bool Commit() { return std::get<1>(GetParam()) ? true : false; }

  // The fast path is fixed on first use in a transaction, so it is set before BEGIN.
  Result<PGConn> ConnectWithFastPath() {
    auto conn = VERIFY_RESULT(Connect());
    RETURN_NOT_OK(conn.Execute("SET yb_enable_new_relation_fastpath_write = true"));
    RETURN_NOT_OK(conn.Execute("SET yb_enable_new_relation_fastpath_write_in_txn_blocks = true"));
    return conn;
  }

  // Creates the table with rows committed before the test's transaction.
  Status CreateAndFillTable(PGConn& conn) {
    RETURN_NOT_OK(conn.ExecuteFormat(
        "CREATE TABLE $0 (k INT PRIMARY KEY, x INT, v INT NOT NULL)", kTableName));
    return conn.ExecuteFormat(
        "INSERT INTO $0 SELECT g, g, g FROM generate_series(1, $1) g", kTableName, kNumRows);
  }

  Status CheckColumnIntact(PGConn& conn) {
    auto [total, intact] = VERIFY_RESULT((conn.FetchRow<int64_t, int64_t>(Format(
        "SELECT COUNT(*), COUNT(*) FILTER (WHERE v = k) FROM $0", kTableName))));
    SCHECK_EQ(total, kNumRows, IllegalState, "Unexpected number of rows");
    SCHECK_EQ(intact, kNumRows, IllegalState, "Values of column v were lost");
    return Status::OK();
  }

  // Ends the transaction as the test parameter says, then checks v again if the table still exists.
  void EndTransactionAndCheck(PGConn& conn, TableExistedBefore table_existed_before) {
    ASSERT_OK(conn.Execute(Commit() ? "COMMIT" : "ROLLBACK"));
    if (Commit() || table_existed_before) {
      ASSERT_OK(CheckColumnIntact(conn));
    }
  }
};

INSTANTIATE_TEST_CASE_P(
    , PgDdlSavepointDropColumnDataTest,
    ::testing::Combine(::testing::Bool(), ::testing::Values(TestCommit::kFalse, TestCommit::kTrue)),
    [](const ::testing::TestParamInfo<std::tuple<bool, TestCommit>>& info) {
      return std::string(std::get<0>(info.param) ? "ReadCommitted" : "Snapshot") +
             (std::get<1>(info.param) ? "Commit" : "Rollback");
    });

// The table is created in the transaction.
// 1. Create a table and insert rows in a transaction. The fast path writes them to the regular DB.
// 2. Drop a column in a savepoint.
// 3. Compact with no history retention.
// 4. Roll back to the savepoint and check the column's values.
TEST_P(PgDdlSavepointDropColumnDataTest, CreatedTable) {
  auto conn = ASSERT_RESULT(ConnectWithFastPath());

  // Step 1
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.ExecuteFormat("CREATE TABLE $0 (k INT PRIMARY KEY, v INT NOT NULL)", kTableName));
  ASSERT_OK(conn.ExecuteFormat(
      "INSERT INTO $0 SELECT g, g FROM generate_series(1, $1) g", kTableName, kNumRows));

  // Step 2
  ASSERT_OK(conn.Execute("SAVEPOINT a"));
  ASSERT_OK(conn.ExecuteFormat("ALTER TABLE $0 DROP COLUMN v", kTableName));

  // Step 3
  FlushAndCompactTablets();

  // Step 4
  ASSERT_OK(conn.Execute("ROLLBACK TO SAVEPOINT a"));
  ASSERT_OK(CheckColumnIntact(conn));
  ASSERT_NO_FATALS(EndTransactionAndCheck(conn, TableExistedBefore::kFalse));
}

// The table is rewritten in the transaction: ALTER COLUMN ... TYPE builds a new DocDB table and
// copies the rows committed before the transaction into it.
// 1. Create a table and insert rows, outside the transaction.
// 2. In a transaction, rewrite the table.
// 3. Drop a column in a savepoint.
// 4. Compact with no history retention.
// 5. Roll back to the savepoint and check the column's values.
TEST_P(PgDdlSavepointDropColumnDataTest, RewrittenTable) {
  auto conn = ASSERT_RESULT(ConnectWithFastPath());

  // Step 1
  ASSERT_OK(CreateAndFillTable(conn));

  // Step 2
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.ExecuteFormat("ALTER TABLE $0 ALTER COLUMN x TYPE BIGINT", kTableName));

  // Step 3
  ASSERT_OK(conn.Execute("SAVEPOINT a"));
  ASSERT_OK(conn.ExecuteFormat("ALTER TABLE $0 DROP COLUMN v", kTableName));

  // Step 4
  FlushAndCompactTablets();

  // Step 5
  ASSERT_OK(conn.Execute("ROLLBACK TO SAVEPOINT a"));
  ASSERT_OK(CheckColumnIntact(conn));
  ASSERT_NO_FATALS(EndTransactionAndCheck(conn, TableExistedBefore::kTrue));
}

// As RewrittenTable, but a PL/pgSQL EXCEPTION block undoes the DROP by rolling back its internal
// savepoint.
// 1. Create a table and insert rows, outside the transaction. Take an advisory lock on another
//    connection. The gate is an advisory lock, not a row lock: a row read that waits through the
//    compaction would fail with "Snapshot too old".
// 2. In a transaction, rewrite the table.
// 3. On another thread, run a block that drops a column, waits for the advisory lock, then raises
//    an error it catches.
// 4. Once the block waits for the lock, compact with no history retention, then release the lock.
// 5. After the block ends, check the column's values.
TEST_P(PgDdlSavepointDropColumnDataTest, RewrittenTableExceptionBlock) {
  static constexpr int kGateLockKey = 39490;
  auto conn = ASSERT_RESULT(ConnectWithFastPath());
  auto gate_conn = ASSERT_RESULT(Connect());

  // Step 1
  ASSERT_OK(CreateAndFillTable(conn));
  ASSERT_OK(gate_conn.Execute("BEGIN"));
  ASSERT_OK(gate_conn.FetchFormat("SELECT pg_advisory_xact_lock($0)", kGateLockKey));

  // Step 2
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.ExecuteFormat("ALTER TABLE $0 ALTER COLUMN x TYPE BIGINT", kTableName));

  // Step 3
  std::atomic<bool> block_done{false};
  TestThreadHolder thread_holder;
  thread_holder.AddThreadFunctor([&conn, &block_done] {
    ASSERT_OK(conn.ExecuteFormat(
        "DO $$$$ BEGIN "
        "  ALTER TABLE $0 DROP COLUMN v; "
        "  PERFORM pg_advisory_xact_lock($1); "
        "  RAISE EXCEPTION 'undo the drop'; "
        "EXCEPTION WHEN raise_exception THEN NULL; "
        "END $$$$",
        kTableName, kGateLockKey));
    block_done = true;
  });

  // Step 4
  // pg_locks asks every transaction status tablet, which fails while one has no ready leader, as
  // on slow builds such as ASAN. Retry then, on a connection of its own: an error in gate_conn's
  // transaction would abort the transaction that holds the lock.
  auto poll_conn = ASSERT_RESULT(Connect());
  ASSERT_OK(WaitFor(
      [&poll_conn]() -> Result<bool> {
        auto num_waiting =
            poll_conn.FetchRow<int64_t>("SELECT COUNT(*) FROM pg_locks WHERE NOT granted");
        if (!num_waiting.ok()) {
          LOG(INFO) << "Querying pg_locks failed, will retry: " << num_waiting.status();
          return false;
        }
        return *num_waiting > 0;
      },
      MonoDelta::FromSeconds(30 * kTimeMultiplier),
      "Wait for the block to wait for the advisory lock after the DROP"));
  FlushAndCompactTablets();
  ASSERT_FALSE(block_done.load());
  ASSERT_OK(gate_conn.Execute("COMMIT"));

  // Step 5
  thread_holder.JoinAll();
  ASSERT_TRUE(block_done.load());
  ASSERT_OK(CheckColumnIntact(conn));
  ASSERT_NO_FATALS(EndTransactionAndCheck(conn, TableExistedBefore::kTrue));
}

// With no savepoint since the table was created, nothing can bring a dropped column back, so it is
// dropped at once and a column with the same name can be added again. Under READ COMMITTED, each
// statement runs in its own internal savepoint, released when the statement succeeds; those do not
// count.
// 1. Create a table and insert rows in a transaction, then add column c.
// 2. Drop b and c and add them again with another type.
// 3. Check the new columns after the transaction ends.
TEST_P(PgDdlSavepointDropColumnDataTest, ReAddColumnDroppedFromCreatedTable) {
  auto conn = ASSERT_RESULT(Connect());

  // Step 1
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.ExecuteFormat("CREATE TABLE $0 (k INT PRIMARY KEY, b INT)", kTableName));
  ASSERT_OK(conn.ExecuteFormat(
      "INSERT INTO $0 SELECT g, g FROM generate_series(1, $1) g", kTableName, kNumRows));
  ASSERT_OK(conn.ExecuteFormat("ALTER TABLE $0 ADD COLUMN c INT", kTableName));

  // Step 2
  for (const auto* column : {"b", "c"}) {
    ASSERT_OK(conn.ExecuteFormat("ALTER TABLE $0 DROP COLUMN $1", kTableName, column));
    ASSERT_OK(conn.ExecuteFormat("ALTER TABLE $0 ADD COLUMN $1 TEXT", kTableName, column));
  }

  // Step 3
  ASSERT_OK(conn.Execute(Commit() ? "COMMIT" : "ROLLBACK"));
  if (Commit()) {
    ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int64_t>(Format(
        "SELECT COUNT(*) FROM $0 WHERE b IS NULL AND c IS NULL", kTableName))), kNumRows);
  }
}

// Probe for #29139 / D51840: without the fix, when sys.catalog raft replication on yb-master is
// delayed, the master's safe time lags current hybrid time and this can cause a read restart error
// even without concurrent sessions. This can happen in a single connection in auto-commit mode
// running sequential autonomous DDLs (i.e., the legacy DDL mode) that modify the PG catalog (say
// stmt1 and stmt2), and stmt2 picks safe_time as its read time which can predate stmt1's catalog
// write time -- causing a read restart error. Also, note that the read restart error is faced by
// any rpc other than the 1st one in stmt2 because the error is retried internally on yb-master if
// faced by the 1st rpc.
//
// Note that in the new mode (i.e., transactional DDL + object locking) this wouldn't happen because
// catalog reads "clamp" the uncertainty window that causes read restart errors (see the reasoning
// in PgTxnManager::ClampCatalogReadTime).
class PgMasterDDLReadRestartProbeTest : public LibPqTestBase {
 public:
  int GetNumMasters() const override { return 3; }

 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    ToggleDDLMode(options->extra_master_flags, /* use_legacy = */ true);
    ToggleDDLMode(options->extra_tserver_flags, /* use_legacy = */ true);
    LibPqTestBase::UpdateMiniClusterOptions(options);
  }

  Status RunRepro(bool expect_error);

  void RestartClusterSetDDLMode(bool use_legacy) {
    LOG(INFO) << "Restart the cluster in the " << (use_legacy ? "legacy" : "new") << " DDL mode";
    cluster_->Shutdown();
    for (const auto& daemon : cluster_->daemons()) {
      ToggleDDLMode(*daemon->mutable_flags(), use_legacy);
    }
    ASSERT_OK(cluster_->Restart());
  }
};

Status PgMasterDDLReadRestartProbeTest::RunRepro(bool expect_error) {
  const auto iterations = 10;
  auto setup_conn = VERIFY_RESULT(Connect());
  RETURN_NOT_OK(setup_conn.Execute("DROP DATABASE IF EXISTS db_a"));
  RETURN_NOT_OK(setup_conn.Execute("DROP DATABASE IF EXISTS db_b"));
  RETURN_NOT_OK(setup_conn.Execute("CREATE DATABASE db_a"));
  RETURN_NOT_OK(setup_conn.Execute("CREATE DATABASE db_b"));

  // Lag master sys.catalog raft replication so safe_time trails current_ht. Targeted at
  // the sys.catalog tablet only -- leader heartbeats and background master tasks stay
  // fast, avoiding the cluster collapse seen with a global UpdateConsensus delay.
  RETURN_NOT_OK(cluster_->SetFlagOnMasters(
      "TEST_delay_update_consensus_before_mark_committed_tablet_id",
      master::kSysCatalogTabletId));
  RETURN_NOT_OK(cluster_->SetFlagOnMasters(
      "TEST_delay_update_consensus_before_mark_committed_ms", "10"));

  TestThreadHolder thread_holder;

  // Background: continuous lightweight DDLs on db_b to keep ops in flight on master
  // sys.catalog, holding majority_replicated (and hence safe_time) behind current_ht.
  thread_holder.AddThreadFunctor(
      [this, &stop = thread_holder.stop_flag()] {
    auto conn = ASSERT_RESULT(ConnectToDB("db_b"));
    int i = 0;
    while (!stop.load(std::memory_order_acquire)) {
      auto s = conn.ExecuteFormat("CREATE SCHEMA bg_r_$0", i);
      if (!s.ok()) {
        LOG(WARNING) << "bg CREATE SCHEMA iter=" << i << " failed: " << s;
      }
      s = conn.ExecuteFormat("DROP SCHEMA bg_r_$0", i);
      if (!s.ok()) {
        LOG(WARNING) << "bg DROP SCHEMA iter=" << i << " failed: " << s;
      }
      ++i;
    }
  });

  auto conn = VERIFY_RESULT(ConnectToDB("db_a"));
  RETURN_NOT_OK(conn.Execute("SET yb_non_ddl_txn_for_sys_tables_allowed=true"));

  auto is_read_restart = [](const Status& s) {
    return !s.ok() &&
        s.message().ToBuffer().find("Restart read required") != std::string::npos;
  };

  const char* const kStmts[] = {
      "CREATE TABLE public.test(k int primary key, "
      "\"........pg.dropped.62........\" integer)",
      "UPDATE pg_catalog.pg_attribute SET attlen = -1, attalign = 'i', "
      "attbyval = false WHERE attname = '........pg.dropped.62........' "
      "AND attrelid = 'public.test'::pg_catalog.regclass",
      "ALTER TABLE ONLY public.test DROP COLUMN \"........pg.dropped.62........\";",
      "DROP TABLE public.test",
  };

  const auto deadline = MonoTime::Now() + MonoDelta::FromSeconds(60);
  for (int i = 0; i < iterations || (expect_error && MonoTime::Now() < deadline); ++i) {
    for (const auto* stmt : kStmts) {
      auto s = conn.Execute(stmt);
      if (is_read_restart(s)) {
        LOG(INFO) << "Read restart observed at iter=" << i << ": " << s;
        if (expect_error) {
          return Status::OK();
        }
        return STATUS(IllegalState, "Faced a read restart error when none were expected");
      } else if (!s.ok()) {
        LOG(WARNING) << "Non-read-restart failure iter=" << i << ": " << s;
      }
    }
  }

  thread_holder.Stop();
  if (expect_error) {
    return STATUS(TimedOut, "Timed out waiting for the expected read restart error");
  }
  return Status::OK();
}

TEST_F(PgMasterDDLReadRestartProbeTest,
       YB_DISABLE_TEST_IN_SANITIZERS(DDLStaleSafeTimeReadRestart)) {
  ASSERT_OK(RunRepro(false /* expect_error */));

  ASSERT_NO_FATALS(RestartClusterSetDDLMode(/* use_legacy = */ false));

  ASSERT_OK(RunRepro(false /* expect_error */));
}

// TODO(#32073): Also run with transactional DDL, once a retried statement restores the user in
// that mode.
class PgLegacyDdlUserContextTest : public LibPqTestBase {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    LibPqTestBase::UpdateMiniClusterOptions(options);
    for (auto* flags : {&options->extra_master_flags, &options->extra_tserver_flags}) {
      ToggleDDLMode(*flags, /* use_legacy = */ true);
      // Fail-on-Conflict, so that a conflicting write aborts the lower-priority transaction.
      flags->push_back("--enable_wait_queues=false");
    }
  }

  // The session is back to its own user and out of any security-restricted operation.
  static void AssertSessionUserRestored(PGConn& conn) {
    ASSERT_TRUE(ASSERT_RESULT(conn.FetchRow<bool>("SELECT current_user = session_user")));
    ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<std::string>("SELECT current_setting('role')")),
              "none");
    ASSERT_OK(conn.Execute("CREATE TEMP TABLE restored_check (a int)"));
    ASSERT_OK(conn.Execute("DROP TABLE restored_check"));
  }
};

// An ANALYZE run through SPI switches to the table owner under SECURITY_RESTRICTED_OPERATION.
// When it fails and the query layer retries the enclosing SELECT, which does not abort the PG
// transaction, the retry must run as the caller again.
TEST_F(PgLegacyDdlUserContextTest, RetriedStatementRestoresAnalyzeUser) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE ROLE analyze_owner"));
  ASSERT_OK(conn.Execute("CREATE TABLE t (k int PRIMARY KEY)"));
  ASSERT_OK(conn.Execute("INSERT INTO t SELECT generate_series(1, 10)"));
  ASSERT_OK(conn.Execute("ALTER TABLE t OWNER TO analyze_owner"));
  // The GUC survives the retry, so only the first attempt runs the ANALYZE, and it fails.
  ASSERT_OK(conn.Execute(R"#(
      CREATE FUNCTION analyze_once() RETURNS text LANGUAGE plpgsql AS $$
      BEGIN
        IF current_setting('test.analyzed', true) = 'true' THEN
          RETURN current_user;
        END IF;
        PERFORM set_config('test.analyzed', 'true', false);
        ANALYZE t;
        RAISE EXCEPTION 'ANALYZE did not fail';
      END $$
  )#"));
  const auto session_user = ASSERT_RESULT(conn.FetchRow<std::string>("SELECT session_user::text"));

  // Holds a write intent on the pg_class row of t, which ANALYZE updates while it runs as the
  // table owner. The ANALYZE of an auto-ANALYZE connection has the lowest priority, so it is the
  // one that fails.
  auto blocker = ASSERT_RESULT(Connect());
  ASSERT_OK(blocker.Execute("SET yb_non_ddl_txn_for_sys_tables_allowed = on"));
  ASSERT_OK(blocker.Execute("BEGIN"));
  ASSERT_OK(blocker.Execute(
      "UPDATE pg_class SET reltuples = reltuples WHERE oid = 't'::regclass"));
  ASSERT_OK(conn.Execute("SET yb_use_internal_auto_analyze_service_conn = on"));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<std::string>("SELECT analyze_once()")), session_user);
  ASSERT_OK(conn.Execute("RESET yb_use_internal_auto_analyze_service_conn"));
  ASSERT_OK(blocker.Execute("ROLLBACK"));
  ASSERT_NO_FATALS(AssertSessionUserRestored(conn));
}

} // namespace yb::pgwrapper
