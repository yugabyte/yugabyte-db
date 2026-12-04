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

#include "yb/integration-tests/upgrade-tests/upgrade_test_base.h"

#include "yb/yql/pgwrapper/libpq_utils.h"

namespace yb {

namespace {

constexpr auto kCreatedDb = "created_before_finalize";
constexpr auto kDroppedDb = "dropped_before_finalize";
constexpr auto kOldVersionDb = "created_on_old_version";
constexpr auto kAfterRollbackDb = "created_after_rollback";
constexpr auto kRole = "lcv_role";

} // namespace

// 2025.1 reads a per-database row of pg_yb_logical_client_version on every connection. The
// coarse-grained logical client version migration replaces those rows with a single db_oid = 0
// row, so until it runs at finalize, CREATE/DROP DATABASE on the current version must keep the
// per-database rows in sync.
class LogicalClientVersionUpgradeTest : public UpgradeTestBase {
 public:
  LogicalClientVersionUpgradeTest() : UpgradeTestBase(kBuild_2025_1_1_0) {}

 protected:
  Status CreateAndDropDatabases() {
    auto conn = VERIFY_RESULT(cluster_->ConnectToDB());
    RETURN_NOT_OK(conn.ExecuteFormat("CREATE DATABASE $0", kCreatedDb));
    RETURN_NOT_OK(conn.ExecuteFormat("CREATE DATABASE $0", kDroppedDb));
    return conn.ExecuteFormat("DROP DATABASE $0", kDroppedDb);
  }

  Status RunVersionBumpingStatements() {
    auto conn = VERIFY_RESULT(cluster_->ConnectToDB());
    RETURN_NOT_OK(conn.ExecuteFormat("ALTER ROLE $0 SET statement_timeout = '10s'", kRole));
    RETURN_NOT_OK(conn.Execute("ALTER DATABASE yugabyte SET statement_timeout = '20s'"));
    RETURN_NOT_OK(conn.ExecuteFormat("ALTER ROLE $0 NOSUPERUSER CREATEDB", kRole));
    return conn.ExecuteFormat("ALTER ROLE $0 SUPERUSER", kRole);
  }

  Result<std::string> FetchLogicalClientVersionRows() {
    auto conn = VERIFY_RESULT(cluster_->ConnectToDB());
    return conn.FetchAllAsString(
        "SELECT db_oid, current_version FROM pg_yb_logical_client_version ORDER BY db_oid");
  }
};

// Databases created and dropped on the current version before finalize must leave
// pg_yb_logical_client_version as the old version expects it after rollback: the created database
// is reachable (the old version FATALs on connect if its row is missing), and every database has
// exactly one row with no row left behind for the dropped ones. The old version must still be able
// to CREATE/DROP DATABASE after rollback.
TEST_F(LogicalClientVersionUpgradeTest, CreateDatabaseBeforeRollback) {
  ASSERT_OK(StartClusterInOldVersion());
  {
    auto conn = ASSERT_RESULT(cluster_->ConnectToDB());
    ASSERT_OK(conn.ExecuteFormat("CREATE DATABASE $0", kOldVersionDb));
  }
  ASSERT_OK(UpgradeClusterToCurrentVersion(kNoDelayBetweenNodes, /*auto_finalize=*/false));
  ASSERT_OK(CreateAndDropDatabases());
  {
    auto conn = ASSERT_RESULT(cluster_->ConnectToDB());
    ASSERT_OK(conn.ExecuteFormat("DROP DATABASE $0", kOldVersionDb));
  }
  ASSERT_OK(RollbackClusterToOldVersion(kNoDelayBetweenNodes));

  auto conn = ASSERT_RESULT(cluster_->ConnectToDB(kCreatedDb));
  ASSERT_OK(conn.ExecuteFormat("CREATE DATABASE $0", kAfterRollbackDb));
  ASSERT_RESULT(cluster_->ConnectToDB(kAfterRollbackDb));
  ASSERT_OK(conn.ExecuteFormat("DROP DATABASE $0", kAfterRollbackDb));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<pgwrapper::PGUint64>(
      "SELECT COUNT(*) FROM pg_yb_logical_client_version v FULL JOIN pg_database d "
      "ON v.db_oid = d.oid WHERE v.db_oid IS NULL OR d.oid IS NULL")), 0);
}

// Per-database rows written before finalize are replaced by the db_oid = 0 row at finalize, and
// CREATE/DROP DATABASE after finalize stop writing per-database rows.
TEST_F(LogicalClientVersionUpgradeTest, CreateDatabaseBeforeFinalize) {
  ASSERT_OK(StartClusterInOldVersion());
  ASSERT_OK(UpgradeClusterToCurrentVersion(kNoDelayBetweenNodes, /*auto_finalize=*/false));
  ASSERT_OK(CreateAndDropDatabases());
  ASSERT_OK(FinalizeUpgrade());

  auto conn = ASSERT_RESULT(cluster_->ConnectToDB(kCreatedDb));
  ASSERT_OK(conn.ExecuteFormat("CREATE DATABASE $0", kDroppedDb));
  ASSERT_OK(conn.ExecuteFormat("DROP DATABASE $0", kDroppedDb));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchAllAsString(
      "SELECT db_oid FROM pg_yb_logical_client_version")), "0");
}

// Statements that bump the logical client version must succeed before finalize, when there is no
// db_oid = 0 row to bump, and leave the per-database rows alone. After finalize they bump the
// db_oid = 0 row.
TEST_F(LogicalClientVersionUpgradeTest, AlterRoleBeforeFinalize) {
  ASSERT_OK(StartClusterInOldVersion());
  {
    auto conn = ASSERT_RESULT(cluster_->ConnectToDB());
    ASSERT_OK(conn.ExecuteFormat("CREATE ROLE $0 SUPERUSER LOGIN", kRole));
  }
  ASSERT_OK(UpgradeClusterToCurrentVersion(kNoDelayBetweenNodes, /*auto_finalize=*/false));

  const auto rows_before = ASSERT_RESULT(FetchLogicalClientVersionRows());
  ASSERT_OK(RunVersionBumpingStatements());
  ASSERT_EQ(ASSERT_RESULT(FetchLogicalClientVersionRows()), rows_before);

  ASSERT_OK(FinalizeUpgrade());

  auto conn = ASSERT_RESULT(cluster_->ConnectToDB());
  constexpr auto kGlobalVersionQuery =
      "SELECT current_version FROM pg_yb_logical_client_version WHERE db_oid = 0";
  const auto version_before = ASSERT_RESULT(conn.FetchRow<pgwrapper::PGUint64>(
      kGlobalVersionQuery));
  ASSERT_OK(conn.ExecuteFormat("ALTER ROLE $0 SET statement_timeout = '30s'", kRole));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<pgwrapper::PGUint64>(kGlobalVersionQuery)),
            version_before + 1);
}

} // namespace yb
