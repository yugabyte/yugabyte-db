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

constexpr auto kExtensionVersion =
    "SELECT extversion FROM pg_extension WHERE extname = 'pg_partman'";
constexpr auto kAtDefaultVersion =
    "SELECT extversion = default_version FROM pg_extension "
    "JOIN pg_available_extensions ON name = extname WHERE extname = 'pg_partman'";
constexpr auto kPartmanFunctionDefs =
    "SELECT string_agg(pg_get_functiondef(p.oid), E'\\n' ORDER BY p.oid::regprocedure::text) "
    "FROM pg_depend d JOIN pg_proc p ON p.oid = d.objid "
    "WHERE d.classid = 'pg_proc'::regclass AND d.deptype = 'e' "
    "AND d.refobjid = (SELECT oid FROM pg_extension WHERE extname = 'pg_partman')";
constexpr auto kNewDatabase = "partman_after_upgrade";

} // namespace

class PgPartmanUpgradeTest : public UpgradeTestBase {
 public:
  PgPartmanUpgradeTest() : UpgradeTestBase(kBuild_2_33_0_0) {}

 protected:
  static Status CreateExtension(pgwrapper::PGConn& conn) {
    RETURN_NOT_OK(conn.Execute("CREATE SCHEMA partman"));
    return conn.Execute("CREATE EXTENSION pg_partman WITH SCHEMA partman");
  }
};

// pg_partman stays at its old version until the upgrade is finalized, and is then updated.
TEST_F(PgPartmanUpgradeTest, UpdateAtFinalize) {
  ASSERT_OK(StartClusterInOldVersion());
  std::string old_version;
  {
    auto conn = ASSERT_RESULT(cluster_->ConnectToDB());
    ASSERT_OK(CreateExtension(conn));
    old_version = ASSERT_RESULT(conn.FetchRow<std::string>(kExtensionVersion));
  }

  ASSERT_OK(UpgradeClusterToCurrentVersion(kNoDelayBetweenNodes, /*auto_finalize=*/false));
  {
    auto conn = ASSERT_RESULT(cluster_->ConnectToDB());
    ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<std::string>(kExtensionVersion)), old_version);
  }

  ASSERT_OK(FinalizeUpgrade());
  auto conn = ASSERT_RESULT(cluster_->ConnectToDB());
  ASSERT_TRUE(ASSERT_RESULT(conn.FetchRow<bool>(kAtDefaultVersion)));
  ASSERT_OK(conn.ExecuteFormat("CREATE DATABASE $0", kNewDatabase));
  auto new_db_conn = ASSERT_RESULT(cluster_->ConnectToDB(kNewDatabase));
  ASSERT_OK(CreateExtension(new_db_conn));

  // An updated database has the same pg_partman functions as a fresh install. If this fails, a
  // function under sql/functions or sql/procedures changed without a new version: bump
  // default_version in pg_partman.control, add updates/pg_partman--<old>--<new>.sql with the
  // changed definitions, and add a YSQL migration that runs ALTER EXTENSION pg_partman UPDATE.
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<std::string>(kPartmanFunctionDefs)),
            ASSERT_RESULT(new_db_conn.FetchRow<std::string>(kPartmanFunctionDefs)));
}

} // namespace yb
