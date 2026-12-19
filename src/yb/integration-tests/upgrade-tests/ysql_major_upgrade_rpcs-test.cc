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

#include "yb/integration-tests/upgrade-tests/ysql_major_upgrade_test_base.h"

#include "yb/master/master_admin.proxy.h"
#include "yb/master/master_ddl.proxy.h"
#include "yb/util/backoff_waiter.h"
#include "yb/util/scope_exit.h"
#include "yb/util/status_format.h"
#include "yb/util/test_thread_holder.h"

using namespace std::literals;

namespace yb {

static const MonoDelta kNoDelayBetweenNodes = 0s;

class YsqlMajorUpgradeRpcsTest : public YsqlMajorUpgradeTestBase {
 public:
  YsqlMajorUpgradeRpcsTest() = default;

  void SetUp() override {
    TEST_SETUP_SUPER(YsqlMajorUpgradeTestBase);

    CHECK_OK(CreateSimpleTable());
  }

 protected:
  master::MasterAdminProxy GetMasterAdminProxy() {
    return master::MasterAdminProxy(cluster_->GetLeaderMasterProxy<master::MasterAdminProxy>());
  }

  master::MasterDdlProxy GetMasterDdlProxy() {
    return master::MasterDdlProxy(cluster_->GetLeaderMasterProxy<master::MasterDdlProxy>());
  }

  void AsyncStartYsqlMajorUpgrade(
      master::StartYsqlMajorCatalogUpgradeResponsePB& resp, rpc::RpcController& rpc,
      CountDownLatch& latch) {
    LOG_WITH_FUNC(INFO) << "Starting ysql major upgrade";

    master::StartYsqlMajorCatalogUpgradeRequestPB req;
    GetMasterAdminProxy().StartYsqlMajorCatalogUpgradeAsync(
        req, &resp, &rpc, [&latch]() { latch.CountDown(); });
  }

  void AsyncStartYsqlMajorRollback(
      master::RollbackYsqlMajorCatalogVersionResponsePB& resp, rpc::RpcController& rpc,
      CountDownLatch& latch) {
    LOG_WITH_FUNC(INFO) << "Starting ysql major upgrade rollback";

    master::RollbackYsqlMajorCatalogVersionRequestPB req;
    GetMasterAdminProxy().RollbackYsqlMajorCatalogVersionAsync(
        req, &resp, &rpc, [&latch]() { latch.CountDown(); });
  }

  Result<std::vector<std::string>> GetTableIds(const std::string& table_name) {
    master::ListTablesRequestPB req;
    master::ListTablesResponsePB resp;
    req.set_name_filter(table_name);

    rpc::RpcController controller;
    controller.set_timeout(10s);

    CHECK_OK(GetMasterDdlProxy().ListTables(req, &resp, &controller));

    std::vector<std::string> table_ids;
    for (const auto& table : resp.tables()) {
      if (table.name() == table_name) {
        table_ids.push_back(table.id());
      }
    }

    return table_ids;
  }

  Result<std::string> GetNamespaceId(const std::string& namespace_name) {
    master::ListNamespacesRequestPB req;
    master::ListNamespacesResponsePB resp;

    rpc::RpcController controller;
    controller.set_timeout(10s);

    CHECK_OK(GetMasterDdlProxy().ListNamespaces(req, &resp, &controller));

    for (const auto& ns : resp.namespaces()) {
      if (ns.name() == namespace_name)
        return ns.id();
    }

    return STATUS_FORMAT(
        IllegalState, "Unable to find namespace $0", namespace_name);
  }

  // Waits for the catalog upgrade to finish and completes the rest of the upgrade with validation
  // checks.
  // Ysql major upgrade must already be started.
  Status CompleteUpgradeAndValidate() {
    RETURN_NOT_OK(WaitForYsqlMajorCatalogUpgradeToFinish());

    RETURN_NOT_OK(ValidateYsqlMajorCatalogUpgradeState(
        master::YSQL_MAJOR_CATALOG_UPGRADE_PENDING_FINALIZE_OR_ROLLBACK));

    LOG(INFO) << "Restarting yb-tserver " << kMixedModeTserverNew << " in current version";
    auto mixed_mode_new_tserver = cluster_->tablet_server(kMixedModeTserverNew);
    RETURN_NOT_OK(RestartTServerInCurrentVersion(
        *mixed_mode_new_tserver, /*wait_for_cluster_to_stabilize=*/true));

    RETURN_NOT_OK(InsertRowInSimpleTableAndValidate(kMixedModeTserverOld));
    RETURN_NOT_OK(InsertRowInSimpleTableAndValidate(kMixedModeTserverNew));

    RETURN_NOT_OK(FinalizeUpgradeFromMixedMode());

    return InsertRowInSimpleTableAndValidate();
  }

  Status ValidateYsqlMajorCatalogUpgradeState(master::YsqlMajorCatalogUpgradeState state) {
    rpc::RpcController rpc;
    rpc.set_timeout(10s);
    master::GetYsqlMajorCatalogUpgradeStateRequestPB req;
    master::GetYsqlMajorCatalogUpgradeStateResponsePB resp;
    RETURN_NOT_OK(GetMasterAdminProxy().GetYsqlMajorCatalogUpgradeState(req, &resp, &rpc));
    if (resp.has_error()) {
      return StatusFromPB(resp.error().status());
    }

    SCHECK(
        resp.state() == state, IllegalState,
        Format(
            "Expected state: $0, actual state: $1",
            master::YsqlMajorCatalogUpgradeState_Name(state),
            master::YsqlMajorCatalogUpgradeState_Name(resp.state())));

    RETURN_NOT_OK(ValidateYsqlMajorUpgradeCatalogStateViaYbAdmin(state));
    return Status::OK();
  }

  Status ValidateYsqlMajorUpgradeCatalogStateViaYbAdmin(
      master::YsqlMajorCatalogUpgradeState state) {
    std::string output;
    RETURN_NOT_OK(cluster_->CallYbAdmin({"get_ysql_major_version_catalog_state"}, 10min, &output));

    switch (state) {
      case master::YSQL_MAJOR_CATALOG_UPGRADE_UNINITIALIZED:
        // Bad enum, fail the call.
        break;
      case master::YSQL_MAJOR_CATALOG_UPGRADE_DONE:
        SCHECK_STR_CONTAINS(
            output, "YSQL major catalog upgrade already completed, or is not required.");
        return Status::OK();
      case master::YSQL_MAJOR_CATALOG_UPGRADE_PENDING:
        SCHECK_STR_CONTAINS(
            output, "YSQL major catalog upgrade for YSQL major upgrade has not yet started.");
        return Status::OK();
      case master::YSQL_MAJOR_CATALOG_UPGRADE_IN_PROGRESS:
        SCHECK_STR_CONTAINS(output, "YSQL major catalog upgrade is in progress.");
        return Status::OK();
      case master::YSQL_MAJOR_CATALOG_UPGRADE_PENDING_ROLLBACK:
        SCHECK_STR_CONTAINS(output, "YSQL major catalog upgrade failed.");
        return Status::OK();
      case master::YSQL_MAJOR_CATALOG_UPGRADE_PENDING_FINALIZE_OR_ROLLBACK:
        SCHECK_STR_CONTAINS(output, "YSQL major catalog awaiting finalization or rollback.");
        return Status::OK();
      case master::YSQL_MAJOR_CATALOG_UPGRADE_ROLLBACK_IN_PROGRESS:
        SCHECK_STR_CONTAINS(output, "YSQL major catalog rollback is in progress.");
        return Status::OK();
    }
    return STATUS_FORMAT(IllegalState, "Unknown state: $0", state);
  }

  Result<bool> HasPreviousVersionCatalogTables(std::optional<std::string> db_name = std::nullopt) {
    master::ListTablesRequestPB req;
    master::ListTablesResponsePB resp;

    auto master_proxy = cluster_->GetLeaderMasterProxy<master::MasterDdlProxy>();
    rpc::RpcController controller;
    RETURN_NOT_OK(master_proxy.ListTables(req, &resp, &controller));

    if (resp.has_error()) {
      return StatusFromPB(resp.error().status());
    }

    for (const auto& table : resp.tables()) {
      if (db_name && table.namespace_().name() != *db_name) {
        continue;
      }
      if (IsPriorVersionYsqlCatalogTable(table.id())) {
        LOG(INFO) << "Found previous version catalog table: " << table.ShortDebugString();
        return true;
      }
    }

    return false;
  }

  Status WaitForPreviousVersionCatalogDeletion() {
    return LoggedWaitFor(
        [this]() -> Result<bool> { return !VERIFY_RESULT(HasPreviousVersionCatalogTables()); },
        5min, "Waiting for previous version catalog tables to be deleted");
  }
};

INSTANTIATE_YSQL_MAJOR_UPGRADE_TEST_SUITE(YsqlMajorUpgradeRpcsTest);

// Start multiple ysql major upgrade RPCs simultaneously. Only one RPC should succeed.
TEST_P(YsqlMajorUpgradeRpcsTest, SimultaneousUpgrades) {
  ASSERT_OK(ValidateYsqlMajorCatalogUpgradeState(master::YSQL_MAJOR_CATALOG_UPGRADE_DONE));

  ASSERT_OK(RestartAllMastersInCurrentVersion(kNoDelayBetweenNodes));

  ASSERT_OK(ValidateYsqlMajorCatalogUpgradeState(master::YSQL_MAJOR_CATALOG_UPGRADE_PENDING));

  const int kNumSimultaneousRpcs = 2;

  rpc::RpcController rpcs[kNumSimultaneousRpcs];
  CountDownLatch latch(kNumSimultaneousRpcs);
  master::StartYsqlMajorCatalogUpgradeResponsePB resps[kNumSimultaneousRpcs];
  for (int i = 0; i < kNumSimultaneousRpcs; i++) {
    AsyncStartYsqlMajorUpgrade(resps[i], rpcs[i], latch);
  }

  // The upgrade takes longer than 5s in all builds.
  SleepFor(5s);
  // Make sure ysql major catalog rollback is blocked while we are running ysql major upgrade.
  ASSERT_NOK_STR_CONTAINS(
      RollbackYsqlMajorCatalogVersion(),
      "Global initdb or ysql major catalog upgrade/rollback is already in progress");

  latch.Wait();

  for (auto& rpc : rpcs) {
    ASSERT_TRUE(rpc.finished());
  }

  int num_success = 0;
  for (auto& resp : resps) {
    LOG(INFO) << "Start upgrade response: " << resp.DebugString();
    num_success += !resp.has_error();
  }
  ASSERT_EQ(num_success, 1);

  ASSERT_OK(ValidateYsqlMajorCatalogUpgradeState(master::YSQL_MAJOR_CATALOG_UPGRADE_IN_PROGRESS));

  ASSERT_OK(CompleteUpgradeAndValidate());

  ASSERT_OK(ValidateYsqlMajorCatalogUpgradeState(master::YSQL_MAJOR_CATALOG_UPGRADE_DONE));

  ASSERT_NOK_STR_CONTAINS(
      PerformYsqlMajorCatalogUpgrade(), "Ysql Catalog is already on the current major version");

  ASSERT_OK(WaitForPreviousVersionCatalogDeletion());
}

// Start multiple ysql major upgrade rollback RPCs simultaneously. Only one RPC should succeed.
TEST_P(YsqlMajorUpgradeRpcsTest, SimultaneousRollback) {
  ASSERT_OK(RestartAllMastersInCurrentVersion(kNoDelayBetweenNodes));

  // Calling rollback before upgrade should succeed immediately.
  ASSERT_OK(RollbackYsqlMajorCatalogVersion());

  ASSERT_OK(ValidateYsqlMajorCatalogUpgradeState(master::YSQL_MAJOR_CATALOG_UPGRADE_PENDING));

  ASSERT_OK(PerformYsqlMajorCatalogUpgrade());

  const int kNumSimultaneousRpcs = 2;

  rpc::RpcController rpcs[kNumSimultaneousRpcs];
  CountDownLatch latch(kNumSimultaneousRpcs);
  master::RollbackYsqlMajorCatalogVersionResponsePB resps[kNumSimultaneousRpcs];
  for (int i = 0; i < kNumSimultaneousRpcs; i++) {
    AsyncStartYsqlMajorRollback(resps[i], rpcs[i], latch);
  }

  // Make sure ysql major catalog upgrade is blocked while we are running ysql major upgrade
  // rollback.
  // Wait for the async work to start. The rollback takes more than 2s in all builds.
  SleepFor(2s);
  ASSERT_NOK_STR_CONTAINS(
      PerformYsqlMajorCatalogUpgrade(),
      "Invalid state transition from PERFORMING_ROLLBACK to PERFORMING_INIT_DB");

  ASSERT_OK(ValidateYsqlMajorCatalogUpgradeState(
      master::YSQL_MAJOR_CATALOG_UPGRADE_ROLLBACK_IN_PROGRESS));

  latch.Wait();

  for (auto& rpc : rpcs) {
    ASSERT_TRUE(rpc.finished());
  }

  int num_success = 0;
  for (auto& resp : resps) {
    LOG(INFO) << "Rollback upgrade response: " << resp.DebugString();
    num_success += !resp.has_error();
  }
  ASSERT_EQ(num_success, 1);

  ASSERT_OK(ValidateYsqlMajorCatalogUpgradeState(master::YSQL_MAJOR_CATALOG_UPGRADE_PENDING));

  ASSERT_OK(RestartAllMastersInOldVersion(kNoDelayBetweenNodes));

  ASSERT_OK(ValidateYsqlMajorCatalogUpgradeState(master::YSQL_MAJOR_CATALOG_UPGRADE_DONE));

  ASSERT_OK(InsertRowInSimpleTableAndValidate());
}

// Make sure an upgrade started right after a rollback waits for the rolled back catalog tables to
// be deleted, instead of recreating them while they are still DELETING.
// Disabled in debug builds: two upgrades from a debug build of the old version can time out.
TEST_F(YsqlMajorUpgradeRpcsTest, YB_RELEASE_ONLY_TEST(UpgradeWaitsForRollbackCleanup)) {
  ASSERT_OK(RestartAllMastersInCurrentVersion(kNoDelayBetweenNodes));
  ASSERT_OK(PerformYsqlMajorCatalogUpgrade());

  // Hold the background task that marks the rolled back tables DELETED.
  auto* master_leader = cluster_->GetLeaderMaster();
  ASSERT_OK(cluster_->SetFlag(master_leader, "TEST_pause_catalog_manager_bg_loop_start", "true"));
  ASSERT_OK(RollbackYsqlMajorCatalogVersion());

  auto log_waiter = cluster_->GetMasterLogWaiter("Waiting for rolled back catalog table");
  TestThreadHolder thread_holder;
  thread_holder.AddThreadFunctor([this, master_leader, &log_waiter] {
    auto resume_bg_task = ScopeExit([this, master_leader] {
      EXPECT_OK(
          cluster_->SetFlag(master_leader, "TEST_pause_catalog_manager_bg_loop_start", "false"));
    });
    ASSERT_OK(log_waiter.WaitFor(5min));
    ASSERT_OK(
        ValidateYsqlMajorCatalogUpgradeState(master::YSQL_MAJOR_CATALOG_UPGRADE_IN_PROGRESS));
  });
  ASSERT_OK(PerformYsqlMajorCatalogUpgrade());
  thread_holder.JoinAll();

  ASSERT_OK(CompleteUpgradeAndValidate());
}

// Make sure ysql major catalog upgrade works with a master crash during the upgrade.
// Disabling in debug builds since this test times out on it.
TEST_P(YsqlMajorUpgradeRpcsTest, YB_RELEASE_ONLY_TEST(MasterCrashDuringUpgrade)) {
  ASSERT_OK(RestartAllMastersInCurrentVersion(kNoDelayBetweenNodes));
  auto master_leader = cluster_->GetLeaderMaster();

  auto state_to_fail_at = master::YsqlMajorCatalogUpgradeInfoPB::PERFORMING_PG_UPGRADE;

  // Block the upgrade from finishing.
  ASSERT_OK(cluster_->SetFlag(
      master_leader, "TEST_fail_ysql_catalog_upgrade_state_transition_from",
      master::YsqlMajorCatalogUpgradeInfoPB::State_Name(state_to_fail_at)));

  rpc::RpcController rpc;
  CountDownLatch latch(1);
  master::StartYsqlMajorCatalogUpgradeResponsePB upgrade_response;
  AsyncStartYsqlMajorUpgrade(upgrade_response, rpc, latch);
  latch.Wait();

  ASSERT_OK(WaitForState(state_to_fail_at));

  // The pg_upgrade takes longer than 2s in all builds.
  SleepFor(2s);

  master_leader->Shutdown();
  ASSERT_OK(WaitForClusterToStabilize());

  auto ysql_catalog_config = ASSERT_RESULT(DumpYsqlCatalogConfig());
  ASSERT_STR_CONTAINS(ysql_catalog_config, "state: FAILED");
  ASSERT_OK(
      ValidateYsqlMajorCatalogUpgradeState(master::YSQL_MAJOR_CATALOG_UPGRADE_PENDING_ROLLBACK));

  ASSERT_OK(InsertRowInSimpleTableAndValidate());

  ASSERT_OK(master_leader->Restart());

  ASSERT_OK(RollbackYsqlMajorCatalogVersion());
  ASSERT_OK(InsertRowInSimpleTableAndValidate());

  ASSERT_OK(RestartAllMastersInOldVersion(kNoDelayBetweenNodes));
  ASSERT_OK(InsertRowInSimpleTableAndValidate());

  ASSERT_OK(UpgradeClusterToCurrentVersion(kNoDelayBetweenNodes));
  ASSERT_OK(InsertRowInSimpleTableAndValidate());
}

// Make sure rollback works after a master restart inside the catalog copy window.
TEST_P(YsqlMajorUpgradeRpcsTest, YB_RELEASE_ONLY_TEST(MasterCrashWhileNamespacePreparing)) {
  ASSERT_OK(RestartAllMastersInCurrentVersion(kNoDelayBetweenNodes));
  auto* master_leader = cluster_->GetLeaderMaster();

  rpc::RpcController rpc;
  CountDownLatch latch(1);
  master::StartYsqlMajorCatalogUpgradeResponsePB upgrade_response;
  AsyncStartYsqlMajorUpgrade(upgrade_response, rpc, latch);
  latch.Wait();

  // Arm after the restore phase starts; initdb's own copy windows would freeze the leader earlier.
  ASSERT_OK(WaitForState(master::YsqlMajorCatalogUpgradeInfoPB::PERFORMING_PG_UPGRADE));
  ASSERT_OK(cluster_->SetFlag(master_leader, "TEST_pause_before_upsert_ysql_sys_table", "true"));

  ASSERT_OK(WaitForNamespaceNextMajorVersionState(
      "template1", master::SysNamespaceEntryPB::NEXT_VER_PREPARING));

  LOG(INFO) << "Killing the master leader inside the catalog copy window";
  master_leader->Shutdown();
  ASSERT_OK(WaitForClusterToStabilize());

  // A master restart during the catalog upgrade fails the upgrade by design.
  auto ysql_catalog_config = ASSERT_RESULT(DumpYsqlCatalogConfig());
  ASSERT_STR_CONTAINS(ysql_catalog_config, "state: FAILED");

  ASSERT_OK(master_leader->Restart());
  ASSERT_OK(cluster_->SetFlagOnMasters("TEST_pause_before_upsert_ysql_sys_table", "false"));

  ASSERT_OK(RollbackYsqlMajorCatalogVersion());
  ASSERT_OK(InsertRowInSimpleTableAndValidate());
}

// Make sure a namespace left in PREPARING before the upgrade is still reaped.
TEST_P(YsqlMajorUpgradeRpcsTest, YB_RELEASE_ONLY_TEST(StaleNamespaceIsStillReaped)) {
  const std::string kStaleDb = "stale_db";

  // Hang the creation so the database stays in PREPARING on disk. The hook has to be one the old
  // version already ships, since the stale database must predate the upgrade.
  auto* master_leader = cluster_->GetLeaderMaster();
  ASSERT_OK(cluster_->SetFlag(master_leader, "TEST_hang_on_namespace_transition", "true"));

  TestThreadHolder thread_holder;
  thread_holder.AddThreadFunctor([this, kStaleDb] {
    // Blocks until the master restart below kills the process it is waiting on.
    WARN_NOT_OK(ExecuteStatement("CREATE DATABASE " + kStaleDb), "CREATE DATABASE");
  });

  ASSERT_OK(WaitForNamespaceState(kStaleDb, master::SysNamespaceEntryPB::PREPARING));

  // Restarting onto the new binary makes IsMajorUpgradeInProgress() true with no upgrade started,
  // and clears the hang flag so the reap can run.
  ASSERT_OK(RestartAllMastersInCurrentVersion(kNoDelayBetweenNodes));
  thread_holder.JoinAll();

  // The row carries no NEXT_VER_PREPARING marker, so the loader reaps it instead of keeping it as a
  // database the upgrade is rebuilding.
  ASSERT_OK(WaitForNamespaceState(kStaleDb, master::SysNamespaceEntryPB::DELETING));
}

// Make sure ysql major catalog upgrade works with a master crash during the upgrade.
TEST_P(YsqlMajorUpgradeRpcsTest, MasterCrashDuringMonitoring) {
  ASSERT_OK(RestartAllMastersInCurrentVersion(kNoDelayBetweenNodes));
  ASSERT_OK(PerformYsqlMajorCatalogUpgrade());

  auto master_leader = cluster_->GetLeaderMaster();
  master_leader->Shutdown();
  ASSERT_OK(WaitForClusterToStabilize());

  auto ysql_catalog_config = ASSERT_RESULT(DumpYsqlCatalogConfig());
  ASSERT_STR_CONTAINS(ysql_catalog_config, "state: MONITORING");
  ASSERT_OK(ValidateYsqlMajorCatalogUpgradeState(
      master::YSQL_MAJOR_CATALOG_UPGRADE_PENDING_FINALIZE_OR_ROLLBACK));

  ASSERT_OK(InsertRowInSimpleTableAndValidate());

  ASSERT_OK(master_leader->Restart());
  ASSERT_OK(CompleteUpgradeAndValidate());
}

TEST_P(YsqlMajorUpgradeRpcsTest, CompactSysCatalogAfterUpgrade) {
  ASSERT_OK(RestartAllMastersInCurrentVersion(kNoDelayBetweenNodes));
  ASSERT_OK(PerformYsqlMajorCatalogUpgrade());

  ASSERT_OK(FlushAndCompactSysCatalog(cluster_.get(), 5min));
  ASSERT_OK(RestartAllMastersInCurrentVersion(kNoDelayBetweenNodes));

  ASSERT_OK(InsertRowInSimpleTableAndValidate());
}

TEST_P(YsqlMajorUpgradeRpcsTest, CompactSysCatalogAfterRollback) {
  ASSERT_OK(RestartAllMastersInCurrentVersion(kNoDelayBetweenNodes));
  ASSERT_OK(PerformYsqlMajorCatalogUpgrade());

  ASSERT_OK(InsertRowInSimpleTableAndValidate());

  ASSERT_OK(RollbackYsqlMajorCatalogVersion());

  ASSERT_OK(FlushAndCompactSysCatalog(cluster_.get(), 5min));
  ASSERT_OK(RestartAllMastersInOldVersion(kNoDelayBetweenNodes));

  ASSERT_OK(InsertRowInSimpleTableAndValidate());
}

TEST_P(YsqlMajorUpgradeRpcsTest, CompactSysCatalogAfterEveryPhase) {
  ASSERT_OK(RestartAllMastersInCurrentVersion(kNoDelayBetweenNodes));
  ASSERT_OK(PerformYsqlMajorCatalogUpgrade());

  ASSERT_OK(FlushAndCompactSysCatalog(cluster_.get(), 5min));
  ASSERT_OK(RestartAllMastersInCurrentVersion(kNoDelayBetweenNodes));

  ASSERT_OK(InsertRowInSimpleTableAndValidate());

  ASSERT_OK(RollbackYsqlMajorCatalogVersion());

  ASSERT_OK(FlushAndCompactSysCatalog(cluster_.get(), 5min));
  ASSERT_OK(RestartAllMastersInOldVersion(kNoDelayBetweenNodes));

  ASSERT_OK(InsertRowInSimpleTableAndValidate());
}

TEST_P(YsqlMajorUpgradeRpcsTest, CleanupPreviousCatalog) {
  const auto db_name = "db1";
  ASSERT_TRUE(ASSERT_RESULT(HasPreviousVersionCatalogTables()));
  ASSERT_FALSE(ASSERT_RESULT(HasPreviousVersionCatalogTables(db_name)));

  ASSERT_OK(ExecuteStatement(Format("CREATE DATABASE $0", db_name)));
  ASSERT_OK(RestartAllMastersInCurrentVersion(kNoDelayBetweenNodes));
  ASSERT_OK(PerformYsqlMajorCatalogUpgrade());
  ASSERT_TRUE(ASSERT_RESULT(HasPreviousVersionCatalogTables(db_name)));

  // Block the cleanup.
  {
    auto master_leader = cluster_->GetLeaderMaster();
    ASSERT_OK(cluster_->SetFlag(
        master_leader, "TEST_ysql_fail_cleanup_previous_version_catalog", "true"));
  }

  ASSERT_OK(CompleteUpgradeAndValidate());
  ASSERT_TRUE(ASSERT_RESULT(HasPreviousVersionCatalogTables(db_name)));

  // Make sure our block worked.
  SleepFor(10s);
  ASSERT_TRUE(ASSERT_RESULT(HasPreviousVersionCatalogTables(db_name)));

  // Drop the database should still cleanup both old and new catalog of this db.
  ASSERT_OK(ExecuteStatement(Format("DROP DATABASE $0", db_name)));
  ASSERT_FALSE(ASSERT_RESULT(HasPreviousVersionCatalogTables(db_name)));

  // Check other databases still hve the old catalog since we have blocked it.
  for (const auto& db : {"template0", "template1", "yugabyte", "postgres"}) {
    ASSERT_TRUE(ASSERT_RESULT(HasPreviousVersionCatalogTables(db)));
  }

  // Failover master leader to make sure new leader picks up the cleanup and can handle dropped
  // databases. This new leader does not have the block gFlag set.
  tserver::TabletServerErrorPB::Code error_code;
  ASSERT_OK(cluster_->StepDownMasterLeader(&error_code));
  ASSERT_OK(WaitForPreviousVersionCatalogDeletion());
}

TEST_P(YsqlMajorUpgradeRpcsTest, TestTableIds) {
  const auto kPgClass = "pg_class";
  const auto kUnversioned = "30008000";
  const auto kOldVersion = "30008001";
  const auto kNewVersion = "30008002";

  const auto validate_simple_table_id = [&]() {
    const auto kSimpleTableIds = ASSERT_RESULT(GetTableIds(kSimpleTableName));
    ASSERT_EQ(kSimpleTableIds.size(), 1);
    ASSERT_STR_CONTAINS(kSimpleTableIds[0], kUnversioned);
  };

  const auto validate_catalog_table_id = [&](std::vector<std::string> expected_versions) -> void {
    const auto kPgClassIds = ASSERT_RESULT(GetTableIds(kPgClass));

    for (const auto& pg_class_id : kPgClassIds) {
      if (expected_versions.size() < 2) {
        ASSERT_STR_CONTAINS(pg_class_id, expected_versions[0]);
      } else { // expect either version
        if (!pg_class_id.contains(kOldVersion) && !pg_class_id.contains(kNewVersion)) {
          throw STATUS_FORMAT(
              IllegalState, "Found table ID with unexpected version: $0", pg_class_id);
        }
      }
    }
  };

  ASSERT_NO_FATALS(validate_simple_table_id());
  ASSERT_NO_FATALS(validate_catalog_table_id({kOldVersion}));

  ASSERT_OK(UpgradeClusterToMixedMode());
  ASSERT_NO_FATALS(validate_simple_table_id());
  ASSERT_NO_FATALS(validate_catalog_table_id({kOldVersion, kNewVersion}));

  ASSERT_OK(CompleteUpgradeAndValidate());
  // The master deletes the previous version's catalog tables in the background after finalize.
  ASSERT_OK(WaitForPreviousVersionCatalogDeletion());
  ASSERT_NO_FATALS(validate_simple_table_id());
  ASSERT_NO_FATALS(validate_catalog_table_id({kNewVersion}));
}

TEST_P(YsqlMajorUpgradeRpcsTest, TestNamespaceIds) {
  std::map<std::string, std::string> db_ids {
    std::make_pair("template0", std::string()),
    std::make_pair("template1", std::string()),
    std::make_pair("postgres", std::string())};

  for (auto& db_id : db_ids)
    db_id.second = ASSERT_RESULT(GetNamespaceId(db_id.first));

  const auto validate_namespace_ids = [&]() {
    for (const auto& db_id : db_ids)
      ASSERT_EQ(ASSERT_RESULT(GetNamespaceId(db_id.first)), db_id.second);
  };

  ASSERT_OK(UpgradeClusterToMixedMode());
  ASSERT_NO_FATALS(validate_namespace_ids());
  ASSERT_OK(CompleteUpgradeAndValidate());
  ASSERT_NO_FATALS(validate_namespace_ids());
}

class YsqlMajorUpgradeYbAdminTest : public YsqlMajorUpgradeTestBase {
 public:
  YsqlMajorUpgradeYbAdminTest() = default;

 protected:
  Status PerformYsqlMajorCatalogUpgrade() override {
    return cluster_->CallYbAdmin({"upgrade_ysql_major_version_catalog"}, 10min);
  }

  Status FinalizeYsqlMajorCatalogUpgrade() override {
    return cluster_->CallYbAdmin({"finalize_ysql_major_version_catalog"}, 10min);
  }

  Status FinalizeUpgrade() override { return cluster_->CallYbAdmin({"finalize_upgrade"}, 10min); }

  Status RollbackYsqlMajorCatalogVersion() override {
    return cluster_->CallYbAdmin({"rollback_ysql_major_version_catalog"}, 10min);
  }
};

INSTANTIATE_YSQL_MAJOR_UPGRADE_TEST_SUITE(YsqlMajorUpgradeYbAdminTest);

TEST_P(YsqlMajorUpgradeYbAdminTest, Upgrade) {
  ASSERT_OK(TestUpgradeWithSimpleTable());
  // Finalize should be idempotent.
  ASSERT_OK(FinalizeUpgrade());
}

TEST_P(YsqlMajorUpgradeYbAdminTest, Rollback) { ASSERT_OK(TestRollbackWithSimpleTable()); }

}  // namespace yb
