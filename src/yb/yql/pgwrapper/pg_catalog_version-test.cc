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

#include <future>

#include "yb/common/common_flags.h"
#include "yb/common/ddl_mode-test-util.h"
#include "yb/common/entity_ids.h"
#include "yb/common/wire_protocol.h"
#include "yb/gutil/strings/util.h"
#include "yb/master/master_defaults.h"
#include "yb/tserver/tserver_service.proxy.h"
#include "yb/tserver/tserver_shared_mem.h"
#include "yb/util/backoff_waiter.h"
#include "yb/util/env_util.h"
#include "yb/util/monotime.h"
#include "yb/util/path_util.h"
#include "yb/util/scope_exit.h"
#include "yb/util/status_log.h"
#include "yb/util/string_util.h"
#include "yb/util/strongly_typed_bool.h"
#include "yb/util/tostring.h"
#include "yb/util/test_thread_holder.h"

#include "yb/yql/pgwrapper/libpq_test_base.h"
#include "yb/yql/pgwrapper/libpq_test_utils.h"
#include "yb/yql/pgwrapper/pg_test_utils.h"
#include "yb/yql/pgwrapper/ysql_binary_runner.h"

using std::string;

using namespace std::literals;

DECLARE_string(vmodule);
DECLARE_bool(ysql_enable_auto_analyze);
METRIC_DECLARE_counter(handler_latency_yb_tserver_PgClientService_OpenTable);
METRIC_DECLARE_counter(handler_latency_yb_master_MasterDdl_GetTableSchema);

METRIC_DECLARE_counter(handler_latency_yb_tserver_TabletServerService_Read);

namespace yb {
namespace pgwrapper {

YB_STRONGLY_TYPED_BOOL(SingleAttempt);

class PgCatalogVersionTest : public LibPqTestBase {

 public:
  void SetUp() override {
    LibPqTestBase::SetUp();
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_vmodule) = "libpq_utils=1";
  }

 protected:
  using Version = uint64_t;

  struct CatalogVersion {
    Version current_version;
    Version last_breaking_version;

    std::string ToString() const {
      return YB_STRUCT_TO_STRING(current_version, last_breaking_version);
    }
  };

  static constexpr auto* kYugabyteDatabase = "yugabyte";
  static constexpr auto* kTestDatabase = "test_db";

  using MasterCatalogVersionMap = std::unordered_map<Oid, CatalogVersion>;
  using ShmCatalogVersionMap = std::unordered_map<Oid, Version>;

  // These report the mode the running cluster is in. Several tests below restart it in the legacy
  // mode (invalidation messages off, for instance, which the DDL mode requires), so reading this
  // process's own gflags would report the build default instead of what the cluster is running.
  bool IsClusterFlagEnabled(const std::string& flag) const {
    return CHECK_RESULT(cluster_->GetFlag(cluster_->tablet_server(0), flag)) == "true";
  }

  bool IsObjectLockingEnabled() const {
    return IsClusterFlagEnabled("enable_object_locking_for_table_locks");
  }

  bool IsTransactionalDdlEnabled() const {
    return IsClusterFlagEnabled("ysql_yb_ddl_transaction_block_enabled");
  }

  void CheckDroppedDatabaseError(const Status& status, Oid db_oid) {
    const auto status_str = status.ToString();
    const auto contains = [&status_str](const std::string& substr) {
      return status_str.find(substr) != std::string::npos;
    };
    const auto namespace_not_found =
        contains(GetPgsqlNamespaceId(db_oid)) && contains("OBJECT_NOT_FOUND");
    const auto database_dropped =
        contains(Format("base $0", db_oid)) && contains("base may have been dropped");
    ASSERT_TRUE(namespace_not_found || database_dropped) << status;
  }

  // Sync up pg_yb_catalog_version with pg_database so that there is one row per
  // database. Per-database catalog version mode is now mandatory; the legacy
  // global / shared mode is no longer supported.
  Status PrepareDBCatalogVersion(PGConn* conn) {
    LOG(INFO) << "Preparing pg_yb_catalog_version to have one row per database";
    RETURN_NOT_OK(SetNonDDLTxnAllowedForSysTableWrite(*conn, true));
    // The boolean argument is now ignored by the SQL function but remains in
    // its signature for backward compatibility; pass true to be explicit.
    VERIFY_RESULT(conn->Fetch("SELECT yb_fix_catalog_version_table(true)"));
    return SetNonDDLTxnAllowedForSysTableWrite(*conn, false);
  }

  void RestartClusterSetDBCatalogVersionMode(
      bool enabled, const std::vector<string>& extra_tserver_flags = {}) {
    // Per-database catalog version mode is now mandatory; the legacy "off" path is no longer
    // supported. The parameter is kept so that existing callers continue to compile.
    ASSERT_TRUE(enabled) << "Per-database catalog version mode must be enabled";
    cluster_->Shutdown();
    for (size_t i = 0; i != cluster_->num_tablet_servers(); ++i) {
      for (const auto& flag : extra_tserver_flags) {
        cluster_->tablet_server(i)->mutable_flags()->push_back(flag);
      }
    }
    ASSERT_OK(cluster_->Restart());
  }

  void RestartClusterWithDBCatalogVersionMode(
      const std::vector<string>& extra_tserver_flags = {}) {
    RestartClusterSetDBCatalogVersionMode(true, extra_tserver_flags);
  }

  void RestartClusterWithInvalMessageMode(
      bool mode,
      const std::vector<string>& extra_tserver_flags = {},
      const std::vector<string>& extra_master_flags = {}) {
    const auto mode_str = mode ? "true" : "false";
    LOG(INFO) << "Restart the cluster with --ysql_yb_enable_invalidation_messages=" << mode_str;
    cluster_->Shutdown();
    for (size_t i = 0; i != cluster_->num_masters(); ++i) {
      auto* flags = cluster_->master(i)->mutable_flags();
      flags->push_back(Format("--ysql_yb_enable_invalidation_messages=$0", mode_str));
      flags->push_back("--log_ysql_catalog_versions=true");
      // The new DDL mode requires invalidation messages, enforced by the cross-flag validators in
      // common_flags.cc, so it must be off whenever invalidation messages are off, otherwise the
      // daemons FATAL at startup.
      if (!mode) {
        ToggleDDLMode(*flags, /* use_legacy = */ true);
      }
      for (const auto& flag : extra_master_flags) {
        flags->push_back(flag);
      }
    }
    for (size_t i = 0; i != cluster_->num_tablet_servers(); ++i) {
      auto* flags = cluster_->tablet_server(i)->mutable_flags();
      flags->push_back(Format("--ysql_yb_enable_invalidation_messages=$0", mode_str));
      flags->push_back("--log_ysql_catalog_versions=true");
      if (!mode) {
        ToggleDDLMode(*flags, /* use_legacy = */ true);
      }
      for (const auto& flag : extra_tserver_flags) {
        flags->push_back(flag);
      }
    }
    ASSERT_OK(cluster_->Restart());
  }
  void RestartClusterWithInvalMessageEnabled(
      const std::vector<string>& extra_tserver_flags = {},
      const std::vector<string>& extra_master_flags = {}) {
    RestartClusterWithInvalMessageMode(true /* mode */, extra_tserver_flags, extra_master_flags);
  }
  void RestartClusterWithInvalMessageDisabled(
      const std::vector<string>& extra_tserver_flags = {}) {
    RestartClusterWithInvalMessageMode(false /* mode */, extra_tserver_flags);
  }

  // Return a MasterCatalogVersionMap by making a query of the pg_yb_catalog_version table.
  static Result<MasterCatalogVersionMap> GetMasterCatalogVersionMap(PGConn* conn) {
    const auto rows = VERIFY_RESULT((
        conn->FetchRows<pgwrapper::PGOid, pgwrapper::PGUint64, pgwrapper::PGUint64>(
          "SELECT * FROM pg_yb_catalog_version")));
    SCHECK(!rows.empty(), IllegalState, "empty version map");
    MasterCatalogVersionMap result;
    std::string output;
    for (const auto& [db_oid, current_version, last_breaking_version] : rows) {
      result.emplace(db_oid, CatalogVersion{current_version, last_breaking_version});
      if (!output.empty()) {
        output += ", ";
      }
      output += Format("($0, $1, $2)", db_oid, current_version, last_breaking_version);
    }
    LOG(INFO) << "Catalog version map: " << output;
    return result;
  }

  // Verify that all the tservers have identical shared memory db catalog version array by
  // making RPCs to the tservers. Unallocated array slots should have value 0. Return a
  // ShmCatalogVersionMap which represents the contents of allocated slots in the shared
  // memory db catalog version array.
  Result<ShmCatalogVersionMap> GetShmCatalogVersionMap() {
    constexpr auto kRpcTimeout = 30s;
    ShmCatalogVersionMap result;
    for (size_t tablet_index = 0; tablet_index != cluster_->num_tablet_servers(); ++tablet_index) {
      // Get the shared memory object from tserver at 'tablet_index'.
      auto uuid = cluster_->tablet_server(tablet_index)->instance_id().permanent_uuid();
      tserver::SharedMemoryManager shared_mem_manager;
      RETURN_NOT_OK(shared_mem_manager.InitializePgBackend(uuid));

      auto tserver_shared_data = shared_mem_manager.SharedData();

      size_t initialized_slots_count = 0;
      for (size_t i = 0; i < tserver::TServerSharedData::kMaxNumDbCatalogVersions; ++i) {
        if (tserver_shared_data->ysql_db_catalog_version(i)) {
          ++initialized_slots_count;
        }
      }

      // Get the tserver catalog version info from tserver at 'tablet_index'.
      rpc::RpcController controller;
      controller.set_timeout(kRpcTimeout);
      auto proxy = cluster_->GetProxy<tserver::TabletServerServiceProxy>(
          cluster_->tablet_server(tablet_index));

      tserver::GetTserverCatalogVersionInfoRequestPB catalog_version_req;
      tserver::GetTserverCatalogVersionInfoResponsePB catalog_version_resp;
      RETURN_NOT_OK(proxy.GetTserverCatalogVersionInfo(
          catalog_version_req, &catalog_version_resp, &controller));
      if (catalog_version_resp.has_error()) {
        return StatusFromPB(catalog_version_resp.error().status());
      }
      ShmCatalogVersionMap catalog_versions;
      std::string output;
      for (const auto& entry : catalog_version_resp.entries()) {
        SCHECK(entry.has_db_oid() && entry.has_shm_index(), IllegalState, "missed fields");
        auto db_oid = entry.db_oid();
        auto shm_index = entry.shm_index();
        const auto current_version = tserver_shared_data->ysql_db_catalog_version(shm_index);
        SCHECK_NE(current_version, 0UL, IllegalState, "uninitialized version is not expected");
        catalog_versions.emplace(db_oid, current_version);
        if (!output.empty()) {
          output += ", ";
        }
        output += Format("($0, $1)", db_oid, current_version);
      }
      SCHECK_EQ(
        initialized_slots_count, catalog_versions.size(),
        IllegalState, "unexpected version count");
      LOG(INFO) << "Shm catalog version map at tserver " << tablet_index << ": " << output;
      if (tablet_index == 0) {
        result = std::move(catalog_versions);
      } else {
        // In stable state, all tservers should have the same catalog version map.
        SCHECK(result == catalog_versions, IllegalState, "catalog versions doesn't match");
      }
    }
    return result;
  }

  // Return the shared memory catalog version of 'db_oid' at the tserver at 'tablet_index'.
  Result<Version> GetShmDBCatalogVersion(size_t tablet_index, Oid db_oid) {
    auto* ts = cluster_->tablet_server(tablet_index);
    tserver::SharedMemoryManager shared_mem_manager;
    RETURN_NOT_OK(shared_mem_manager.InitializePgBackend(ts->instance_id().permanent_uuid()));
    auto tserver_shared_data = shared_mem_manager.SharedData();

    rpc::RpcController controller;
    controller.set_timeout(30s);
    auto proxy = cluster_->GetProxy<tserver::TabletServerServiceProxy>(ts);
    tserver::GetTserverCatalogVersionInfoRequestPB req;
    tserver::GetTserverCatalogVersionInfoResponsePB resp;
    req.set_db_oid(db_oid);
    RETURN_NOT_OK(proxy.GetTserverCatalogVersionInfo(req, &resp, &controller));
    if (resp.has_error()) {
      return StatusFromPB(resp.error().status());
    }
    SCHECK_EQ(resp.entries_size(), 1, IllegalState, "expected one entry");
    const auto& entry = resp.entries(0);
    SCHECK(entry.has_shm_index(), IllegalState, "missing shm_index");
    return tserver_shared_data->ysql_db_catalog_version(entry.shm_index());
  }

  struct CatalogVersionMatcher {
    Status operator()(const CatalogVersion& lhs, const CatalogVersion& rhs) const {
      SCHECK_EQ(
          lhs.last_breaking_version, rhs.last_breaking_version, InvalidArgument,
          "last_breaking_version doesn't match");
      return (*this)(lhs.current_version, rhs.current_version);
    }

    Status operator()(const CatalogVersion& lhs, const Version& rhs) const {
      return (*this)(lhs.current_version, rhs);
    }

    Status operator()(const Version& lhs, const CatalogVersion& rhs) const {
      return (*this)(lhs, rhs.current_version);
    }

    Status operator()(const Version& lhs, const Version& rhs) const {
      SCHECK_EQ(lhs, rhs, InvalidArgument, "current_version doesn't match");
      return Status::OK();
    }
  };

  static Status CheckMatch(const CatalogVersion& lhs, const CatalogVersion& rhs) {
    return CatalogVersionMatcher()(lhs, rhs);
  }

  template<class K, class V1, class V2, class Matcher>
  static Status CheckMatch(
      const std::unordered_map<K, V1>& lhs,
      const std::unordered_map<K, V2>& rhs,
      Matcher matcher) {
    SCHECK_EQ(
        lhs.size(), rhs.size(), InvalidArgument, "map size doesn't match");
    for (const auto& entry : lhs) {
      auto it = rhs.find(entry.first);
      SCHECK(
          it != rhs.end(), InvalidArgument,
          Format("key '$0' is not found in second map", entry.first));
      RETURN_NOT_OK_PREPEND(matcher(entry.second, it->second),
                            Format("value for key '$0' doesn't match", entry.first));
    }
    return Status::OK();
  }

  template<class K, class V1, class V2>
  static Status CheckMatch(
      const std::unordered_map<K, V1>& lhs, const std::unordered_map<K, V2>& rhs) {
    return CheckMatch(lhs, rhs, CatalogVersionMatcher());
  }

  static Result<PGConn> EnableCacheEventLog(Result<PGConn> connection) {
    return VLOG_IS_ON(1) ? Execute(std::move(connection), "SET yb_debug_log_catcache_events = ON")
                         : std::move(connection);
  }

  // Verify the table pg_yb_catalog_version has the expected set of db_oids:
  // * when single_row is true, return true if pg_yb_catalog_version has one row
  //   for db_oid 1.
  // * when single_row is false, return true if pg_yb_catalog_version has the same set
  //   of db_oids as the set of oids of pg_database.
  Result<bool> VerifyCatalogVersionTableDbOids(PGConn* conn, bool single_row) {
    auto values = VERIFY_RESULT(conn->FetchRows<PGOid>("SELECT db_oid FROM pg_yb_catalog_version"));
    std::unordered_set<PgOid> pg_yb_catalog_version_db_oids;
    for (const auto& oid : values) {
      pg_yb_catalog_version_db_oids.insert(oid);
    }
    if (single_row) {
      return pg_yb_catalog_version_db_oids.size() == 1 &&
             *pg_yb_catalog_version_db_oids.begin() == 1;
    }
    values = VERIFY_RESULT(conn->FetchRows<PGOid>("SELECT oid FROM pg_database"));
    std::unordered_set<PgOid> pg_database_oids;
    for (const auto& oid : values) {
      pg_database_oids.insert(oid);
    }
    return pg_database_oids == pg_yb_catalog_version_db_oids;
  }

  // A global DDL statement is a DDL statement that has a cluster-wide impact.
  // If a global DDL statement is executed from a connection that is connected
  // to one database, it should cause catalog cache refreshes on all the active
  // connections that are connected to different databases in order to ensure
  // correctness. A simple implementation is to increment catalog versions of
  // all the databases in pg_yb_catalog_version. Per-database catalog version
  // mode should not be used in single-tenant clusters until we can properly
  // identify and support global DDL statements.
  // Not all shared relations have catalog caches. The following 6 shared
  // relations have been identified that have catalog caches:
  //   pg_authid
  //   pg_auth_members
  //   pg_database
  //   pg_replication_origin
  //   pg_subscription
  //   pg_tablespace
  // Currently, pg_replication_origin and pg_subscription are not used by YSQL.
  // These two tables are used for PostgreSQL replication but YSQL uses raft to
  // achieve that. YSQL also uses a different mechanism to do asynchronous
  // replication.
  // In this test we cover global DDL statements that involve
  //   pg_authid
  //   pg_auth_members
  //   pg_database
  //   pg_tablespace
  void TestDBCatalogVersionGlobalDDLHelper(bool disable_global_ddl) {
    constexpr auto* kTestUser1 = "test_user1";
    constexpr auto* kTestUser2 = "test_user2";
    constexpr auto* kTestGroup = "test_group";
    constexpr auto* kTestTablespace = "test_tsp";
    // Test setup.
    auto conn_yugabyte = ASSERT_RESULT(ConnectToDB(kYugabyteDatabase));
    ASSERT_OK(PrepareDBCatalogVersion(&conn_yugabyte));
    if (disable_global_ddl) {
      RestartClusterWithDBCatalogVersionMode(
        {"--ysql_disable_global_impact_ddl_statements=true"});
    } else {
      RestartClusterWithDBCatalogVersionMode();
    }
    LOG(INFO) << "Connects to database " << kYugabyteDatabase << " on node at index 0.";
    pg_ts = cluster_->tablet_server(0);
    conn_yugabyte = ASSERT_RESULT(EnableCacheEventLog(ConnectToDB(kYugabyteDatabase)));
    LOG(INFO) << "Create a new database";
    ASSERT_OK(conn_yugabyte.ExecuteFormat("CREATE DATABASE $0", kTestDatabase));
    {
      // In PG15, SCHEMA public by default is more restrictive, grant CREATE privilege
      // to all users to allow this test to run successfully in both PG11 and PG15.
      auto conn_yugabyte_on_test = ASSERT_RESULT(ConnectToDB(kTestDatabase));
      ASSERT_OK(conn_yugabyte_on_test.Execute("GRANT CREATE ON SCHEMA public TO public"));
    }
    LOG(INFO) << "Create two new test users";
    ASSERT_OK(conn_yugabyte.ExecuteFormat("CREATE USER $0", kTestUser1));
    ASSERT_OK(conn_yugabyte.ExecuteFormat("CREATE USER $0", kTestUser2));
    LOG(INFO) << "Create a new group that has the second new user";
    ASSERT_OK(conn_yugabyte.ExecuteFormat(
        "CREATE GROUP $0 WITH USER $1", kTestGroup, kTestUser2));
    LOG(INFO) << "Create a new tablespace";
    ASSERT_OK(conn_yugabyte.ExecuteFormat(
        "CREATE TABLESPACE $0 LOCATION '/data'", kTestTablespace));
    LOG(INFO) << "Connects to database " << kTestDatabase << " as user "
              << kTestUser1 << " on node at index 1.";
    pg_ts = cluster_->tablet_server(1);
    auto conn_test = ASSERT_RESULT(ConnectToDBAsUser(kTestDatabase, kTestUser1));

    // Test case 1: global ddl writing to pg_database.
    LOG(INFO) << "Create a temporary table t1 on conn_test";
    ASSERT_OK(conn_test.Execute("CREATE TEMP TABLE t1(id INT)"));

    // The following REVOKE is a global DDL that writes to shared relation
    // pg_database and should cause catalog cache refresh of all connections.
    LOG(INFO) << "Revoke temp table creation privilege on the new database";
    ASSERT_OK(conn_yugabyte.ExecuteFormat(
        "REVOKE TEMP ON DATABASE $0 FROM public", kTestDatabase));
    WaitForCatalogVersionToPropagate();

    auto status = conn_test.Execute("CREATE TEMP TABLE t2(id INT)");
    if (disable_global_ddl) {
      // This temp table t2 creation succeeds because global DDL statements
      // are disabled and the effect of the previous REVOKE is only seen on
      // conn_yugabyte, not on conn_test.
      ASSERT_OK(status);
    } else {
      // This temp table t2 creation should fail because the effect of the
      // previous REVOKE is not only seen on conn_yugabyte but also on
      // conn_test.
      ASSERT_TRUE(status.IsNetworkError()) << status;
      ASSERT_STR_CONTAINS(status.ToString(), "permission denied for schema");
    }

    // Test case 2: global ddl writing to pg_tablespace.
    LOG(INFO) << "Try to create a table t3 in the test tablespace on conn_test";
    ASSERT_NOK(conn_test.ExecuteFormat(
        "CREATE TABLE t3(id INT) TABLESPACE $0", kTestTablespace));

    // The following GRANT is a global DDL that writes to shared relation
    // pg_tablespace and should cause catalog cache refresh of all connections.
    LOG(INFO) << "Grant usage of the new tablespace";
    ASSERT_OK(conn_yugabyte.ExecuteFormat(
        "GRANT CREATE ON TABLESPACE $0 TO public", kTestTablespace));
    WaitForCatalogVersionToPropagate();

    LOG(INFO) << "Try to create a table t4 in the test tablespace on conn_test";
    status = conn_test.ExecuteFormat(
          "CREATE TABLE t4(id INT) TABLESPACE $0", kTestTablespace);
    if (disable_global_ddl) {
      // This table t4 creation fails because global DDL statements are
      // disabled and the effect of the previous GRANT is only seen on
      // conn_yugabyte, not on conn_test.
      ASSERT_NOK(status);
    } else {
      // This table t4 creation should succeed because the effect of the
      // previous GRANT is not only seen on conn_yugabyte but also on conn_test.
      ASSERT_OK(status);
    }

    // Test case 3: global ddl writing to pg_authid and pg_auth_members.
    LOG(INFO) << "Connects to database " << kTestDatabase << " as user "
              << kTestUser1 << " on node at index 0.";
    pg_ts = cluster_->tablet_server(0);
    auto conn_test1 = ASSERT_RESULT(ConnectToDBAsUser(kTestDatabase, kTestUser1));
    LOG(INFO) << "Create a table t5 on conn_test1 and grant all to test_group";
    ASSERT_OK(conn_test1.Execute("CREATE TABLE t5(id INT)"));
    ASSERT_OK(conn_test1.ExecuteFormat("GRANT ALL ON t5 TO $0", kTestGroup));

    // Connect to database yugabyte as test_user2.
    LOG(INFO) << "Connects to database " << kTestDatabase << " as user "
              << kTestUser2 << " on node at index 1.";
    pg_ts = cluster_->tablet_server(1);
    auto conn_test2 = ASSERT_RESULT(ConnectToDBAsUser(kTestDatabase, kTestUser2));
    // The test_user2 is a member of test_group, which has been granted ALL
    // privileges on table t5. Therefore this query should succeed.
    ASSERT_OK(conn_test2.Fetch("SELECT * FROM t5"));

    LOG(INFO) << "Connects to database template1 on node at index 0.";
    pg_ts = cluster_->tablet_server(0);
    auto conn_template1 = ASSERT_RESULT(ConnectToDB("template1"));

    // The following ALTER is a global DDL that writes to shared relations
    // pg_authid and pg_auth_members so it should cause catalog cache refresh
    // of all connections.
    ASSERT_OK(conn_template1.ExecuteFormat(
        "ALTER GROUP $0 DROP USER $1", kTestGroup, kTestUser2));
    WaitForCatalogVersionToPropagate();

    status = ResultToStatus(conn_test2.Fetch("SELECT * FROM t5"));
    if (disable_global_ddl) {
      // This table t5 selection succeeds because global DDL statements are
      // disabled and the effect of the previous ALTER GROUP is only seen on
      // conn_template1, not on conn_test2.
      ASSERT_OK(status);
    } else {
      // This table t5 selection should fail because test_user2 no longer
      // belongs to test_group and therefore has lost privilege on table t5.
      // Notice that the effect of the previous ALTER GROUP is not only seen
      // on conn_template1 but also on conn_test2.
      ASSERT_TRUE(status.IsNetworkError()) << status;
      ASSERT_STR_CONTAINS(status.ToString(), "permission denied for table t5");
    }
  }
  void InvalMessageLocalCatalogVersionHelper() {
    // Create a number of databases.
    auto conn_yugabyte = ASSERT_RESULT(ConnectToDB(kYugabyteDatabase));
    const auto yugabyte_db_oid = ASSERT_RESULT(GetDatabaseOid(&conn_yugabyte, kYugabyteDatabase));
    const int num_databases = (IsTsan() || IsAsan()) ? 5 : 10;
    for (int i = 0; i < num_databases; ++i) {
      ASSERT_OK(conn_yugabyte.ExecuteFormat("CREATE DATABASE test_db$0", i));
    }
    // Create a number of connections.
    const int num_connections = num_databases * (num_databases + 1) / 2;
    std::vector<int> indexes;
    for (int i = 1; i <= num_databases; ++i) {
      for (int j = 0; j < i; ++j) {
        indexes.push_back(i - 1);
      }
    }
    LOG(INFO) << "indexes: " << yb::ToString(indexes);
    CHECK_EQ(num_connections, static_cast<int>(indexes.size()));
    std::vector<PGConn> conns;
    // indexes:
    // 0,              connect to test_db0
    // 1, 1,           connect to test_db1
    // 2, 2, 2,        connect to test_db2
    // 3, 3, 3, 3,     connect to test_db3
    // 4, 4, 4, 4, 4   connect to test_db4
    for (size_t i = 0; i < indexes.size(); ++i) {
      std::string dbname = Format("test_db$0", indexes[i]);
      PGConn conn = ASSERT_RESULT(ConnectToDB(dbname));
      conns.emplace_back(std::move(conn));
    }
    // Use the standalone connection conn_yugabyte to cause global impact catalog version bump,
    // so that in the end each connection will have a different local catalog version.
    for (size_t i = 0; i < indexes.size(); ++i) {
      auto result = ASSERT_RESULT(conns[i].FetchAllAsString("SELECT 1"));
      ASSERT_EQ(result, "1");
      // i == 0 needs to be NOCREATEDB or else it is a noop that does not increment
      // the catalog version.
      ASSERT_OK(BumpCatalogVersion(1, &conn_yugabyte, i % 2 == 0 ? "NOCREATEDB" : "CREATEDB"));
      WaitForCatalogVersionToPropagate();
    }
    // Use datid != 1 to exclude template1, which is the database that the tserver
    // background task periodically run a query to find out local catalog versions
    // of all PG backends. Otherwise, it there is a coincident that the background
    // task happens to be running and we will see an extra result of (1, 56).
    const std::string query = "SELECT datid, local_catalog_version FROM "
                              "yb_pg_stat_get_backend_local_catalog_version(NULL) "
                              "WHERE datid != 1 ORDER BY datid ASC, local_catalog_version ASC";
    auto result = ASSERT_RESULT((conn_yugabyte.FetchAllAsString(query)));
    const string expected =
        (IsTsan() || IsAsan())
            ? Format(
                  "$0, 21; 16384, 6; 16385, 6; 16385, 7; 16386, 7; 16386, 8; 16386, 9; 16387, 9; "
                  "16387, 10; 16387, 11; 16387, 12; 16388, 12; 16388, 13; 16388, 14; 16388, 15; "
                  "16388, 16",
                  yugabyte_db_oid)
            : Format(
                  "$0, 66; 16384, 11; 16385, 11; 16385, 12; 16386, 12; 16386, 13; 16386, 14; "
                  "16387, 14; 16387, 15; 16387, 16; 16387, 17; 16388, 17; 16388, 18; 16388, 19; "
                  "16388, 20; 16388, 21; 16389, 21; 16389, 22; 16389, 23; 16389, 24; 16389, 25; "
                  "16389, 26; 16390, 26; 16390, 27; 16390, 28; 16390, 29; 16390, 30; 16390, 31; "
                  "16390, 32; 16391, 32; 16391, 33; 16391, 34; 16391, 35; 16391, 36; 16391, 37; "
                  "16391, 38; 16391, 39; 16392, 39; 16392, 40; 16392, 41; 16392, 42; 16392, 43; "
                  "16392, 44; 16392, 45; 16392, 46; 16392, 47; 16393, 47; 16393, 48; 16393, 49; "
                  "16393, 50; 16393, 51; 16393, 52; 16393, 53; 16393, 54; 16393, 55; 16393, 56",
                  yugabyte_db_oid);
    ASSERT_EQ(result, expected);
  }

  static size_t CountRelCacheInitFiles(const string& dirpath, const string& skip_prefix) {
    auto CloseDir = [](DIR* d) { closedir(d); };
    std::unique_ptr<DIR, decltype(CloseDir)> d(opendir(dirpath.c_str()),
                                               CloseDir);
    CHECK(d);
    struct dirent* entry;
    unsigned int count = 0;
    while ((entry = readdir(d.get())) != nullptr) {
      if (strstr(entry->d_name, "pg_internal.init")) {
        LOG(INFO) << "found rel cache init file " << dirpath << "/" << entry->d_name;
        if (strncmp(entry->d_name, skip_prefix.c_str(), skip_prefix.size()) == 0) {
          continue;
        }
        count++;
      }
    }
    return count;
  }
  void RemoveRelCacheInitFilesHelper() {
    auto conn_yugabyte = ASSERT_RESULT(Connect());
    ASSERT_OK(PrepareDBCatalogVersion(&conn_yugabyte));
    RestartClusterWithDBCatalogVersionMode();
    conn_yugabyte = ASSERT_RESULT(Connect());
    // The bootstrap can still run after the restart and leave yb_system's init file; exclude it.
    const auto yb_system_prefix = Format("$0_", ASSERT_RESULT(conn_yugabyte.FetchRow<PGOid>(
        Format("SELECT oid FROM pg_database WHERE datname = '$0'", master::kYbSystemDbName))));
    // Under per-database catalog version mode, there is one shared rel
    // cache init file for each database. Test this by making a second
    // connection to the template1 database.
    auto conn_template1 = ASSERT_RESULT(ConnectToDB("template1"));
    auto data_root = cluster_->data_root();
    auto pg_data_root = JoinPathSegments(data_root, "ts-1", "pg_data");
    auto pg_data_global = JoinPathSegments(pg_data_root, "global");
    ASSERT_EQ(CountRelCacheInitFiles(pg_data_global, yb_system_prefix), 2);
    ASSERT_EQ(CountRelCacheInitFiles(pg_data_root, yb_system_prefix), 2);

    // Restart the cluster. The rel cache init files should be removed
    // during postmaster startup.
    cluster_->Shutdown();
    ASSERT_OK(cluster_->Restart());

    ASSERT_EQ(CountRelCacheInitFiles(pg_data_global, yb_system_prefix), 0);
    ASSERT_EQ(CountRelCacheInitFiles(pg_data_root, yb_system_prefix), 0);
  }

  void VerifyCatCacheRefreshMetricsHelper(
      int num_full_refreshes, int num_delta_refreshes,
      std::pair<bool, bool> at_least = {false, false},
      size_t ts_idx = 0) {
    auto json_metrics = GetJsonMetrics(ts_idx);

    int count = 0;
    for (const auto& metric : json_metrics) {
      if (metric.name.find("CatCacheRefresh") != std::string::npos) {
        ++count;
        LOG(INFO) << "CatCacheRefresh count: " << metric.value;
        if (at_least.first) {
          ASSERT_GE(metric.value, num_full_refreshes);
        } else {
          ASSERT_EQ(metric.value, num_full_refreshes);
        }
      }
      if (metric.name.find("CatCacheDeltaRefresh") != std::string::npos) {
        ++count;
        LOG(INFO) << "CatCacheDeltaRefresh count: " << metric.value;
        if (at_least.second) {
          ASSERT_GE(metric.value, num_delta_refreshes);
        } else {
          ASSERT_EQ(metric.value, num_delta_refreshes);
        }
      }
      if (count == 2) {
        break;
      }
    }
    ASSERT_EQ(count, 2);
  }

  int64_t GetInt64MetricsHelper(const string& metric_name, size_t ts_idx = 0) {
    auto json_metrics = GetJsonMetrics(ts_idx);

    for (const auto& metric : json_metrics) {
      if (metric.name.find(metric_name) != std::string::npos) {
        LOG(INFO) << metric_name << ":" << metric.value;
        return metric.value;
      }
    }
    LOG(INFO) << metric_name << " not found";
    return -1;
  }

  int64_t GetNumRelCachePreloads() {
    return GetInt64MetricsHelper("RelCachePreload");
  }

  int64_t GetNumAuthorizedConnections() {
    return GetInt64MetricsHelper("AuthorizedConnection");
  }

  static std::string ConnInitLatencyMetricName(bool auth_backend) {
    return auth_backend ? "handler_latency_yb_ysqlserver_SQLProcessor_ConnMgrAuthBackendInit"
                        : "handler_latency_yb_ysqlserver_SQLProcessor_BackendInit";
  }

  // Returns {count, sum_us} for the conn-init-latency metric
  std::pair<int64_t, int64_t> GetConnInitLatencyStats(bool auth_backend) {
    const std::string kMetricName = ConnInitLatencyMetricName(auth_backend);
    auto json_metrics = GetJsonMetrics();
    for (const auto& metric : json_metrics) {
      if (metric.name == kMetricName) {
        LOG(INFO) << kMetricName << ": count=" << metric.value << " sum_us=" << metric.sum;
        return {metric.value, metric.sum};
      }
    }
    ADD_FAILURE() << kMetricName << " not found in metrics output";
    return {-1, -1};
  }

  // This function is extracted and adapted from ysql_upgrade.cc.
  std::string ReadMigrationFile(const string& migration_file) {
    const char* kStaticDataParentDir = "share";
    const char* kMigrationsDir = "ysql_migrations";
    const std::string search_for_dir = JoinPathSegments(kStaticDataParentDir, kMigrationsDir);
    const std::string root_dir       = env_util::GetRootDir(search_for_dir);
    CHECK(!root_dir.empty());
    const std::string migrations_dir =
      JoinPathSegments(root_dir, kStaticDataParentDir, kMigrationsDir);
    faststring migration_content;
    CHECK_OK(ReadFileToString(Env::Default(),
                              JoinPathSegments(migrations_dir, migration_file),
                              &migration_content));
    return migration_content.ToString();
  }

  Result<int64_t> GetMasterReadRPCCount() {
    int64_t result = 0;
    for (auto* tserver : cluster_->master_daemons()) {
      int64_t count = CHECK_RESULT(tserver->GetMetric<int64>(
          &METRIC_ENTITY_server, "yb.master",
          &METRIC_handler_latency_yb_tserver_TabletServerService_Read, "total_count"));
      result += count;
    }
    return result;
  }
};

TEST_F(PgCatalogVersionTest, DBCatalogVersion) {
  auto conn_yugabyte = ASSERT_RESULT(ConnectToDB(kYugabyteDatabase));
  ASSERT_OK(PrepareDBCatalogVersion(&conn_yugabyte));
  // Remember the number of pre-existing databases.
  size_t num_initial_databases = ASSERT_RESULT(GetMasterCatalogVersionMap(&conn_yugabyte)).size();
  LOG(INFO) << "num_initial_databases: " << num_initial_databases;
  // Set --ysql_num_databases_reserved_in_db_catalog_version_mode to a large number
  // that allows room for only one more database to be created.
  RestartClusterWithDBCatalogVersionMode(
      {Format("--ysql_num_databases_reserved_in_db_catalog_version_mode=$0",
              tserver::TServerSharedData::kMaxNumDbCatalogVersions -
              num_initial_databases - 1)});
  LOG(INFO) << "Connects to database '" << kYugabyteDatabase << "' on node at index 0.";
  pg_ts = cluster_->tablet_server(0);
  conn_yugabyte = ASSERT_RESULT(EnableCacheEventLog(ConnectToDB(kYugabyteDatabase)));

  const auto yugabyte_db_oid = ASSERT_RESULT(GetDatabaseOid(&conn_yugabyte, kYugabyteDatabase));

  // Get the initial catalog version map.
  constexpr CatalogVersion kInitialCatalogVersion{1, 1};
  auto expected_versions = ASSERT_RESULT(GetMasterCatalogVersionMap(&conn_yugabyte));
  ASSERT_TRUE(expected_versions.find(yugabyte_db_oid) != expected_versions.end());
  for (const auto& entry : expected_versions) {
    ASSERT_OK(CheckMatch(entry.second, kInitialCatalogVersion));
  }

  ASSERT_OK(CheckMatch(expected_versions, ASSERT_RESULT(GetShmCatalogVersionMap())));

  LOG(INFO) << "Create a new database";
  ASSERT_OK(conn_yugabyte.ExecuteFormat("CREATE DATABASE $0", kTestDatabase));
  // When we do CREATE DATABASE, the database's catalog version starts at 1 and is
  // immediately incremented to 2 by the CREATE DATABASE statement.
  constexpr CatalogVersion kNewDatabaseInitialCatalogVersion{2, 1};

  // Wait for heartbeat to happen so that we can see from the test logs that the catalog version
  // change caused by the last DDL is passed from master to tserver via heartbeat. Without the
  // wait, if the next DDL is executed before the next heartbeat then last DDL's catalog version
  // change will be overwritten and we will not see the effect of the last DDL from test logs.
  // So the purpose of this wait is not for correctness but for us to see the catalog version
  // propagation from the test logs. Same is true for all the following calls to do this wait.
  WaitForCatalogVersionToPropagate();
  // There should be a new row in pg_yb_catalog_version for the newly created database.
  const auto new_db_oid = ASSERT_RESULT(GetDatabaseOid(&conn_yugabyte, kTestDatabase));
  for (const auto& [db_oid, catalog_version] : expected_versions) {
    const auto& [current_version, last_breaking_version] = catalog_version;
    expected_versions[db_oid] = {current_version + 1, last_breaking_version};
  }
  expected_versions[new_db_oid] = kNewDatabaseInitialCatalogVersion;

  ASSERT_OK(CheckMatch(expected_versions,
                       ASSERT_RESULT(GetMasterCatalogVersionMap(&conn_yugabyte))));
  ASSERT_OK(CheckMatch(expected_versions,
                       ASSERT_RESULT(GetShmCatalogVersionMap())));

  LOG(INFO) << "Make a new connection to a different node at index 1";
  pg_ts = cluster_->tablet_server(1);
  auto conn_test = ASSERT_RESULT(EnableCacheEventLog(ConnectToDB(kTestDatabase)));

  LOG(INFO) << "Create a table";
  ASSERT_OK(conn_test.ExecuteFormat("CREATE TABLE t(id int)"));

  WaitForCatalogVersionToPropagate();
  // Should still have the same number of rows in pg_yb_catalog_version.
  // The CREATE TABLE should increment the catalog version of the new database only.
  ++expected_versions[new_db_oid].current_version;
  ASSERT_OK(CheckMatch(expected_versions,
                       ASSERT_RESULT(GetMasterCatalogVersionMap(&conn_yugabyte))));
  ASSERT_OK(CheckMatch(expected_versions,
                       ASSERT_RESULT(GetShmCatalogVersionMap())));

  LOG(INFO) << "Read the table from 'conn_test'";
  ASSERT_OK(conn_test.Fetch("SELECT * FROM t"));

  LOG(INFO) << "Drop the table from 'conn_test'";
  ASSERT_OK(conn_test.ExecuteFormat("DROP TABLE t"));

  WaitForCatalogVersionToPropagate();
  // Only the row for 'new_db_oid' is updated.
  ++expected_versions[new_db_oid].current_version;
  ASSERT_OK(CheckMatch(expected_versions,
                       ASSERT_RESULT(GetMasterCatalogVersionMap(&conn_yugabyte))));
  ASSERT_OK(CheckMatch(expected_versions,
                       ASSERT_RESULT(GetShmCatalogVersionMap())));

  LOG(INFO) << "Execute a DDL statement that causes a breaking catalog change";
  ASSERT_OK(conn_test.Execute("REVOKE ALL ON SCHEMA public FROM public"));

  WaitForCatalogVersionToPropagate();
  // Only the row for 'new_db_oid' is updated.
  // We should have incremented the row for 'new_db_oid', including both the current version
  // and the last breaking version because REVOKE is a DDL statement that causes a breaking
  // catalog change.
  expected_versions[new_db_oid].last_breaking_version =
      ++expected_versions[new_db_oid].current_version;
  ASSERT_OK(CheckMatch(expected_versions,
                       ASSERT_RESULT(GetMasterCatalogVersionMap(&conn_yugabyte))));
  ASSERT_OK(CheckMatch(expected_versions,
                       ASSERT_RESULT(GetShmCatalogVersionMap())));

  // Even though 'conn_test' is still accessing 'test_db' through node at index 1, we
  // can still drop it from 'conn_yugabyte'.
  LOG(INFO) << "Drop the new database from 'conn_yugabyte'";
  ASSERT_OK(conn_yugabyte.ExecuteFormat("DROP DATABASE $0", kTestDatabase));

  WaitForCatalogVersionToPropagate();
  // The row for 'new_db_oid' should be deleted.
  // All existing databases' catalog version should be incremented from the DROP DATABASE statement.
  expected_versions.erase(new_db_oid);
  for (auto& [db_oid, catalog_version] : expected_versions) {
    catalog_version.current_version++;
  }
  ASSERT_OK(CheckMatch(expected_versions,
                       ASSERT_RESULT(GetMasterCatalogVersionMap(&conn_yugabyte))));
  ASSERT_OK(CheckMatch(expected_versions,
                       ASSERT_RESULT(GetShmCatalogVersionMap())));

  // After the test database is dropped, 'conn_test' should no longer succeed.
  LOG(INFO) << "Read the table from 'conn_test'";
  auto status = ResultToStatus(conn_test.Fetch("SELECT * FROM t"));
  ASSERT_NO_FATALS(CheckDroppedDatabaseError(status, new_db_oid));

  // Recreate the same database and table.
  LOG(INFO) << "Re-create the same database";
  ASSERT_OK(conn_yugabyte.ExecuteFormat("CREATE DATABASE $0", kTestDatabase));

  // Use a new connection to re-create the table.
  auto new_conn_test = ASSERT_RESULT(EnableCacheEventLog(ConnectToDB(kTestDatabase)));
  LOG(INFO) << "Re-create the table";
  ASSERT_OK(new_conn_test.ExecuteFormat("CREATE TABLE t(id int)"));

  WaitForCatalogVersionToPropagate();
  // Although we recreate the database using the same name, a new db OID is allocated.
  const auto recreated_db_oid = ASSERT_RESULT(GetDatabaseOid(&conn_yugabyte, kTestDatabase));
  ASSERT_GT(recreated_db_oid, new_db_oid);
  // All existing databases' catalog version should be incremented
  // by the CREATE DATABASE statement.
  for (auto& [db_oid, catalog_version] : expected_versions) {
    catalog_version.current_version++;
  }
  // The new database's catalog version will be incremented once from the CREATE DATABASE statement
  // and once by the CREATE TABLE statement.
  expected_versions[recreated_db_oid] = {3, 1};

  ASSERT_OK(CheckMatch(expected_versions,
                       ASSERT_RESULT(GetMasterCatalogVersionMap(&conn_yugabyte))));
  ASSERT_OK(CheckMatch(expected_versions,
                       ASSERT_RESULT(GetShmCatalogVersionMap())));

  // The old connection will not become valid simply because we have recreated the
  // same database and table.
  LOG(INFO) << "Read the table from 'conn_test'";
  status = ResultToStatus(conn_test.Fetch("SELECT * FROM t"));
  ASSERT_NO_FATALS(CheckDroppedDatabaseError(status, new_db_oid));

  // We need to make a new connection to the recreated database in order to have a
  // successful query of the re-created table.
  conn_test = ASSERT_RESULT(EnableCacheEventLog(ConnectToDB(kTestDatabase)));
  ASSERT_OK(conn_test.Fetch("SELECT * FROM t"));

  // This create database will hit the limit.
  status = conn_yugabyte.ExecuteFormat("CREATE DATABASE $0_2", kTestDatabase);
  ASSERT_TRUE(status.IsNetworkError()) << status;
  ASSERT_STR_CONTAINS(status.ToString(), "too many databases");
}

/*
 * (1) the test session connects to a database
 * (2) the yugabyte session drops the database from another node
 * (3) the test session runs its first query
 */
TEST_F(PgCatalogVersionTest, DBCatalogVersionDropDB) {
  auto conn_yugabyte = ASSERT_RESULT(ConnectToDB(kYugabyteDatabase));
  ASSERT_OK(PrepareDBCatalogVersion(&conn_yugabyte));
  RestartClusterWithDBCatalogVersionMode();
  LOG(INFO) << "Connects to database '" << kYugabyteDatabase << "' on node at index 0.";
  pg_ts = cluster_->tablet_server(0);
  conn_yugabyte = ASSERT_RESULT(EnableCacheEventLog(ConnectToDB(kYugabyteDatabase)));
  LOG(INFO) << "Create a new database";
  const string new_db_name = kTestDatabase;
  ASSERT_OK(conn_yugabyte.ExecuteFormat("CREATE DATABASE $0", new_db_name));
  auto new_db_oid = ASSERT_RESULT(GetDatabaseOid(&conn_yugabyte, new_db_name));
  // The test session connects to a database from node at index 1.
  pg_ts = cluster_->tablet_server(1);
  auto conn_test = ASSERT_RESULT(EnableCacheEventLog(ConnectToDB(new_db_name)));

  // The yugabyte session drops the database from node at index 0.
  ASSERT_OK(conn_yugabyte.ExecuteFormat("DROP DATABASE $0", new_db_name));
  WaitForCatalogVersionToPropagate();

  // Execute any query in the test session that requires metadata lookup
  // should fail with error indicating that the database has been dropped.
  auto status = ResultToStatus(conn_test.Fetch("SELECT * FROM non_exist_table"));
  ASSERT_NO_FATALS(CheckDroppedDatabaseError(status, new_db_oid));
}

// A connection that starts while DROP DATABASE removes its database must fail on its own, without
// crashing its backend (which makes the postmaster restart every backend on that node).
// The pg_database recheck in InitPostgres reads the startup catalog prefetch, which predates the
// drop, so it passes. The connection then finds its relcache init file stale and cannot revalidate
// it, so it rebuilds the file, and that rebuild makes the first live pg_database read.
//
// The test runs in the legacy DDL mode (no object locking, no invalidation messages) because there
// the window is deterministic: the database lock is local to the node, so the DROP on another node
// commits while the connection is paused after its recheck, and without invalidation messages a
// stale init file is always rebuilt. With object locking, the DROP has to commit before the
// connection takes the database lock, and the connection crashes only if its node learns of the
// drop between the connection resolving its shared memory slot and fetching invalidation messages.
TEST_F(PgCatalogVersionTest, ConnectDuringDropDatabase) {
  constexpr auto kDelayMs = 10000 * kTimeMultiplier;
  RestartClusterWithInvalMessageDisabled();
  pg_ts = cluster_->tablet_server(0);
  auto conn_yugabyte = ASSERT_RESULT(ConnectToDB(kYugabyteDatabase));
  ASSERT_OK(conn_yugabyte.ExecuteFormat("CREATE DATABASE $0", kTestDatabase));

  // Every backend that starts on node 1 from now on pauses after its database recheck and before
  // RelationCacheInitializePhase3.
  auto* ts1 = cluster_->tablet_server(1);
  ts1->Shutdown();
  ASSERT_OK(ts1->Restart(
      ExternalMiniClusterOptions::kDefaultStartCqlProxy,
      {{"TEST_ysql_delay_before_relcache_init_phase3_ms", std::to_string(kDelayMs)}}));

  // Setup connections retry while node 1 comes back up. The racing connection makes a single
  // attempt, so that a retry cannot hide a backend crash.
  const auto connect_to_ts1 = [ts1](const std::string& dbname, SingleAttempt single_attempt) {
    PGConnSettings settings{
        .host = ts1->bind_host(),
        .port = ts1->ysql_port(),
        .dbname = dbname,
        .connect_timeout = static_cast<size_t>(4 * kDelayMs / 1000),
    };
    if (single_attempt) {
      settings.should_stop = [] { return true; };
    }
    return PGConnBuilder(settings).Connect();
  };

  // Write the test database's relcache init file on node 1, then leave it behind by one catalog
  // version.
  ASSERT_RESULT(connect_to_ts1(kTestDatabase, SingleAttempt::kFalse));
  {
    auto conn_test = ASSERT_RESULT(ConnectToDB(kTestDatabase));
    ASSERT_OK(conn_test.Execute("CREATE TABLE t (k INT)"));
  }
  WaitForCatalogVersionToPropagate();

  // A bystander session on node 1, which must survive.
  auto conn_bystander =
      ASSERT_RESULT(connect_to_ts1(kYugabyteDatabase, SingleAttempt::kFalse));

  const auto db_oid = ASSERT_RESULT(conn_yugabyte.FetchRow<PGOid>(Format(
      "SELECT oid FROM pg_database WHERE datname = '$0'", kTestDatabase)));
  LogWaiter delay_started(
      ts1, Format("delaying $0 ms before RelationCacheInitializePhase3 for database $1",
                  kDelayMs, db_oid));
  auto connect_future = std::async(std::launch::async, [&connect_to_ts1] {
    return ResultToStatus(connect_to_ts1(kTestDatabase, SingleAttempt::kTrue));
  });
  // Drop the database once the connection has passed its database recheck and is paused. The
  // DROP must commit before the pause ends. The pause started a little before the log line
  // arrived here, so require the DROP to finish within half the pause; if it is slower, fail
  // with that reason rather than on the connection unexpectedly succeeding.
  ASSERT_OK(delay_started.WaitFor(MonoDelta::FromMilliseconds(kDelayMs)));
  const auto log_seen = MonoTime::Now();
  ASSERT_OK(conn_yugabyte.ExecuteFormat("DROP DATABASE $0", kTestDatabase));
  const auto drop_time = MonoTime::Now() - log_seen;
  ASSERT_LT(drop_time, MonoDelta::FromMilliseconds(kDelayMs / 2))
      << "DROP DATABASE took too long to be sure it committed within the connection's pause";
  WaitForCatalogVersionToPropagate();

  const auto status = connect_future.get();
  LOG(INFO) << "Connection status: " << status;
  ASSERT_NOK(status);
  // Only the relcache.c check reports this OID form and detail. The InitPostgres recheck would
  // name the database and say "dropped or renamed".
  ASSERT_STR_CONTAINS(status.ToString(), Format("database $0 does not exist", db_oid));
  ASSERT_STR_CONTAINS(status.ToString(), "It seems to have just been dropped.");
  ASSERT_OK(conn_bystander.Fetch("SELECT 1"));
}

// Test various global DDL statements in a single-tenant cluster setting.
TEST_F(PgCatalogVersionTest, DBCatalogVersionGlobalDDL) {
  TestDBCatalogVersionGlobalDDLHelper(false /* disable_global_ddl */);
}

// Test disabling global DDL statements in a multi-tenant cluster setting.
TEST_F(PgCatalogVersionTest, DBCatalogVersionDisableGlobalDDL) {
  TestDBCatalogVersionGlobalDDLHelper(true /* disable_global_ddl */);
}

// Test system procedure yb_increment_all_db_catalog_versions works as expected.
TEST_F(PgCatalogVersionTest, IncrementAllDBCatalogVersions) {
  auto conn_yugabyte = ASSERT_RESULT(ConnectToDB(kYugabyteDatabase));
  ASSERT_OK(PrepareDBCatalogVersion(&conn_yugabyte));
  RestartClusterWithDBCatalogVersionMode();
  conn_yugabyte = ASSERT_RESULT(EnableCacheEventLog(ConnectToDB(kYugabyteDatabase)));

  // Verify the initial catalog version map.
  constexpr CatalogVersion kFirstCatalogVersion{1, 1};
  auto expected_versions = ASSERT_RESULT(GetMasterCatalogVersionMap(&conn_yugabyte));
  for (const auto& entry : expected_versions) {
    ASSERT_OK(CheckMatch(entry.second, kFirstCatalogVersion));
  }
  ASSERT_OK(CheckMatch(expected_versions, ASSERT_RESULT(GetShmCatalogVersionMap())));

  constexpr CatalogVersion kSecondCatalogVersion{2, 1};
  ASSERT_OK(IncrementAllDBCatalogVersions(conn_yugabyte, IsBreakingCatalogVersionChange::kFalse));
  WaitForCatalogVersionToPropagate();
  expected_versions = ASSERT_RESULT(GetMasterCatalogVersionMap(&conn_yugabyte));
  for (const auto& entry : expected_versions) {
    ASSERT_OK(CheckMatch(entry.second, kSecondCatalogVersion));
  }
  ASSERT_OK(CheckMatch(expected_versions, ASSERT_RESULT(GetShmCatalogVersionMap())));

  constexpr CatalogVersion kThirdCatalogVersion{3, 3};
  ASSERT_OK(IncrementAllDBCatalogVersions(conn_yugabyte));
  WaitForCatalogVersionToPropagate();
  expected_versions = ASSERT_RESULT(GetMasterCatalogVersionMap(&conn_yugabyte));
  for (const auto& entry : expected_versions) {
    ASSERT_OK(CheckMatch(entry.second, kThirdCatalogVersion));
  }
  ASSERT_OK(CheckMatch(expected_versions, ASSERT_RESULT(GetShmCatalogVersionMap())));

  // Ensure that PUBLICATION will not cause yb_increment_all_db_catalog_versions
  // to fail.
  ASSERT_OK(conn_yugabyte.Execute("SET yb_enable_replication_commands = true"));
  ASSERT_OK(conn_yugabyte.Execute("CREATE PUBLICATION testpub_foralltables FOR ALL TABLES"));
  ASSERT_OK(IncrementAllDBCatalogVersions(conn_yugabyte));
}

// Test yb_fix_catalog_version_table: it syncs up pg_yb_catalog_version with
// pg_database (one row per database). The boolean argument is no longer
// meaningful (legacy global / shared catalog version mode has been removed)
// but the signature is preserved for backward compatibility with existing
// callers.
TEST_F(PgCatalogVersionTest, FixCatalogVersionTable) {
  RestartClusterWithDBCatalogVersionMode();
  auto conn_template1 = ASSERT_RESULT(ConnectToDB("template1"));
  // Prepare the table pg_yb_catalog_version for per-db catalog version mode.
  ASSERT_OK(PrepareDBCatalogVersion(&conn_template1));
  // Verify pg_database and pg_yb_catalog_version are in sync.
  ASSERT_TRUE(ASSERT_RESULT(
      VerifyCatalogVersionTableDbOids(&conn_template1, false /* single_row */)));

  const auto max_oid = ASSERT_RESULT(
      conn_template1.FetchRow<PGOid>("SELECT max(oid) FROM pg_database"));
  // Delete the row with max_oid from pg_catalog.pg_yb_catalog_version.
  ASSERT_OK(SetNonDDLTxnAllowedForSysTableWrite(conn_template1, true));
  ASSERT_OK(conn_template1.ExecuteFormat(
      "DELETE FROM pg_catalog.pg_yb_catalog_version WHERE db_oid = $0", max_oid));
  // Add an extra row to pg_catalog.pg_yb_catalog_version.
  ASSERT_OK(conn_template1.ExecuteFormat(
      "INSERT INTO pg_catalog.pg_yb_catalog_version VALUES ($0, 1, 1)", max_oid + 1));
  // Verify pg_database and pg_yb_catalog_version are not in sync.
  ASSERT_FALSE(ASSERT_RESULT(
      VerifyCatalogVersionTableDbOids(&conn_template1, false /* single_row */)));

  // Re-run yb_fix_catalog_version_table; it should add the missing row and
  // remove the extra row, restoring sync with pg_database.
  ASSERT_OK(PrepareDBCatalogVersion(&conn_template1));
  // Verify pg_database and pg_yb_catalog_version are in sync.
  ASSERT_TRUE(ASSERT_RESULT(
      VerifyCatalogVersionTableDbOids(&conn_template1, false /* single_row */)));
}

// This test exercises the wrap around logic in tserver shared memory free
// slot allocation algorithm for a newly created database.
TEST_F(PgCatalogVersionTest, RecycleManyDatabases) {
  RestartClusterWithDBCatalogVersionMode();
  auto conn = ASSERT_RESULT(ConnectToDB("template1"));
  const auto initial_count = ASSERT_RESULT(conn.FetchRow<PGUint64>(
      "SELECT COUNT(*) FROM pg_yb_catalog_version"));
  PgOid db_oid = kPgFirstNormalObjectId;
  // Pick a number so that we can trigger wrap around in about 10 passes.
  constexpr int kNumRows = std::max(kYBCMaxNumDbCatalogVersions / 10, 1);
  // Run 11 passes to ensure we can trigger wrap around.
  constexpr int kNumPasses = 11;
  for (int pass = 0; pass < kNumPasses; ++pass) {
    // Each pass we simulate creating a batch of databases by inserting
    // that many rows into pg_yb_catalog_version, then deleting them.
    // The last pass exercises the wrap around logic.
    std::ostringstream ss;
    ss << "INSERT INTO pg_yb_catalog_version VALUES";
    for (int i = 0; i < kNumRows; ++i) {
      ss << Format(i == 0 ? "($0, 1, 1)" : ", ($0, 1, 1)", db_oid++);
    }
    LOG(INFO) << "Inserting " << kNumRows << " rows";
    ASSERT_OK(SetNonDDLTxnAllowedForSysTableWrite(conn, true));
    ASSERT_OK(conn.Execute(ss.str()));
    ASSERT_OK(SetNonDDLTxnAllowedForSysTableWrite(conn, false));
    WaitForCatalogVersionToPropagate();
    auto count = ASSERT_RESULT(conn.FetchRow<PGUint64>(
        "SELECT COUNT(*) FROM pg_yb_catalog_version"));
    CHECK_EQ(count, kNumRows + initial_count);
    LOG(INFO) << "Deleting the newly inserted " << kNumRows << " rows";
    ASSERT_OK(SetNonDDLTxnAllowedForSysTableWrite(conn, true));
    ASSERT_OK(conn.ExecuteFormat(
        "DELETE FROM pg_yb_catalog_version WHERE db_oid >= $0", kPgFirstNormalObjectId));
    ASSERT_OK(SetNonDDLTxnAllowedForSysTableWrite(conn, false));
    WaitForCatalogVersionToPropagate();
    count = ASSERT_RESULT(conn.FetchRow<PGUint64>(
        "SELECT COUNT(*) FROM pg_yb_catalog_version"));
    CHECK_EQ(count, initial_count);
  }
}

class PgCatalogVersionEnableAuthTest
    : public PgCatalogVersionTest,
      public ::testing::WithParamInterface<bool> {

  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgCatalogVersionTest::UpdateMiniClusterOptions(options);
    options->extra_tserver_flags.push_back("--ysql_enable_auth=true");
  }
};

INSTANTIATE_TEST_CASE_P(PgCatalogVersionEnableAuthTest,
                        PgCatalogVersionEnableAuthTest,
                        ::testing::Values(true, false));

// This test verifies that changing a user's password does not affect existing
// this user's existing connection. The user is able to continue in the existing
// connection that was authenticated using the old password. Making a new
// connection using the old password will fail.
TEST_P(PgCatalogVersionEnableAuthTest, ChangeUserPassword) {
  const bool use_tserver_response_cache = GetParam();
  LOG(INFO) << "use_tserver_response_cache: " << use_tserver_response_cache;
  string conn_str_prefix = Format("host=$0 port=$1 dbname='$2'",
                                  pg_ts->bind_host(),
                                  pg_ts->ysql_port(),
                                  kYugabyteDatabase);
  auto conn_yugabyte = ASSERT_RESULT(PGConnBuilder({
      .host = pg_ts->bind_host(),
      .port = pg_ts->ysql_port(),
      .dbname = kYugabyteDatabase,
      .user = "yugabyte",
      .password = "yugabyte",
    }).Connect());
  constexpr CatalogVersion kInitialCatalogVersion{1, 1};
  auto expected_versions = ASSERT_RESULT(GetMasterCatalogVersionMap(&conn_yugabyte));
  for (const auto& entry : expected_versions) {
    ASSERT_OK(CheckMatch(entry.second, kInitialCatalogVersion));
  }
  ASSERT_OK(PrepareDBCatalogVersion(&conn_yugabyte));
  std::vector<string> extra_tserver_flags =
    { Format("--ysql_enable_read_request_caching=$0", use_tserver_response_cache) };
  RestartClusterWithDBCatalogVersionMode(extra_tserver_flags);
  conn_yugabyte = ASSERT_RESULT(PGConnBuilder({
      .host = pg_ts->bind_host(),
      .port = pg_ts->ysql_port(),
      .dbname = kYugabyteDatabase,
      .user = "yugabyte",
      .password = "yugabyte",
    }).Connect());
  constexpr auto* kTestUser = "test_user";
  constexpr auto* kOldPassword = "123";
  constexpr auto* kNewPassword = "456";
  ASSERT_OK(conn_yugabyte.ExecuteFormat(
      "CREATE USER $0 PASSWORD '$1'", kTestUser, kOldPassword));
  auto conn_test = ASSERT_RESULT(PGConnBuilder({
      .host = pg_ts->bind_host(),
      .port = pg_ts->ysql_port(),
      .dbname = kYugabyteDatabase,
      .user = kTestUser,
      .password = kOldPassword,
    }).Connect());
  auto res = ASSERT_RESULT(conn_test.Fetch("SELECT * FROM pg_yb_catalog_version"));
  ASSERT_OK(conn_yugabyte.ExecuteFormat(
      "ALTER USER $0 PASSWORD '$1'", kTestUser, kNewPassword));
  WaitForCatalogVersionToPropagate();
  // The existing connection that was authenticated with the old password is
  // not affected by the password change.
  res = ASSERT_RESULT(conn_test.Fetch("SELECT * FROM pg_yb_catalog_version"));
  // Making a new connection using the old password should fail.
  auto status = ResultToStatus(PGConnBuilder({
      .host = pg_ts->bind_host(),
      .port = pg_ts->ysql_port(),
      .dbname = kYugabyteDatabase,
      .user = kTestUser,
      .password = kOldPassword,
    }).Connect());
  ASSERT_STR_CONTAINS(status.ToString(), "password authentication failed");
  // Making a new connection using the new password should succeed. As of
  // 2023-06-29, pg_authid is not cached in tserver response cache during
  // the authentication phase when making a new connection. If we ever read
  // cached pg_authid from tserver response cache during authentication
  // time, making a new connection with the new password would fail because
  // tserver cache would have stored the old password.
  auto conn_test_new = ASSERT_RESULT(PGConnBuilder({
      .host = pg_ts->bind_host(),
      .port = pg_ts->ysql_port(),
      .dbname = kYugabyteDatabase,
      .user = kTestUser,
      .password = kNewPassword,
    }).Connect());
  res = ASSERT_RESULT(conn_test_new.Fetch("SELECT * FROM pg_yb_catalog_version"));
  // Verify that catalog version does not change.
  expected_versions = ASSERT_RESULT(GetMasterCatalogVersionMap(&conn_yugabyte));
  for (const auto& entry : expected_versions) {
    ASSERT_OK(CheckMatch(entry.second, {3, 1}));
  }
}

// Connection manager auth passthrough control backends are long-lived and authenticate against
// the pg_authid rows in their catalog caches, which only a catalog version increment refreshes.
// The parameter selects whether the DDL runs through connection manager or directly on postgres.
class PgCatalogVersionConnMgrAuthPassthroughTest
    : public PgCatalogVersionTest,
      public ::testing::WithParamInterface<bool> {
 protected:
  static constexpr int kHeartbeatIntervalMs = 3000;

  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgCatalogVersionTest::UpdateMiniClusterOptions(options);
    options->enable_ysql_conn_mgr = true;
    options->extra_tserver_flags.push_back("--ysql_enable_auth=true");
    options->extra_tserver_flags.push_back("--ysql_conn_mgr_use_auth_backend=false");
    // The tserver response cache already makes role DDLs increment the catalog version.
    options->extra_tserver_flags.push_back(
        "--ysql_enable_read_request_cache_for_connection_auth=false");
    // See PgCatalogVersionConnManagerTest.
    options->extra_tserver_flags.push_back("--ysql_conn_mgr_reserve_internal_conns=5");
    // The 2025.2 defaults, under which ALTER ROLE ... PASSWORD does not increment the catalog
    // version by itself; it then does only because connection manager auth may be stale. Negative
    // catcache entries are off there too: they are only supported when every DDL increments the
    // catalog version.
    options->extra_tserver_flags.push_back(
        "--ysql_yb_test_make_all_ddl_statements_incrementing=false");
    options->extra_tserver_flags.push_back(
        "--ysql_pg_conf_csv=" + MaxQueryLayerRetriesConf(2) +
        ",yb_always_increment_catalog_version_on_ddl=false"
        ",yb_enable_negative_catcache_entries=false");
    // Object locking and transactional DDL are off there too. With object locking, releasing the
    // DDL's locks hands the new catalog version to every tserver; without it, the other nodes hear
    // of it only at their next heartbeat.
    ToggleDDLMode(options->extra_tserver_flags, /* use_legacy = */ true);
    ToggleDDLMode(options->extra_master_flags, /* use_legacy = */ true);
    // Widens the window in which another node has not yet heard of the new catalog version, so
    // that a login right after the DDL lands in it unless the DDL waited it out.
    options->extra_tserver_flags.push_back(
        Format("--heartbeat_interval_ms=$0", kHeartbeatIntervalMs));
  }
};

INSTANTIATE_TEST_CASE_P(DdlThroughConnMgr, PgCatalogVersionConnMgrAuthPassthroughTest,
                        ::testing::Bool());

// A password change must reach the control backends of every node before the DDL returns, whether
// or not it runs through connection manager.
TEST_P(PgCatalogVersionConnMgrAuthPassthroughTest,
       YB_DISABLE_TEST_IN_SANITIZERS_OR_MAC(ChangeUserPassword)) {
  const bool ddl_through_conn_mgr = GetParam();
  constexpr auto* kTestUser = "test_user";
  constexpr auto* kOldPassword = "123";
  constexpr auto* kNewPassword = "456";
  // Logins are sequential, so they mostly reuse one control backend; repeat them so that any
  // control backend still holding the old pg_authid row gets exercised.
  constexpr int kNumLogins = 3;
  auto* const ddl_ts = cluster_->tablet_server(0);
  auto* const login_ts = cluster_->tablet_server(1);
  auto connect = [](ExternalTabletServer* ts, uint16_t port, const std::string& user,
                    const std::string& password) {
    return PGConnBuilder({
        .host = ts->bind_host(),
        .port = port,
        .dbname = kYugabyteDatabase,
        .user = user,
        .password = password,
      }).Connect();
  };
  auto conn_yugabyte = ASSERT_RESULT(connect(
      ddl_ts, ddl_through_conn_mgr ? ddl_ts->ysql_port() : ddl_ts->pgsql_rpc_port(),
      "yugabyte", "yugabyte"));
  const auto initial_version = ASSERT_RESULT(GetCatalogVersion(&conn_yugabyte));
  ASSERT_OK(conn_yugabyte.ExecuteFormat(
      "CREATE USER $0 PASSWORD '$1'", kTestUser, kOldPassword));
  // CREATE USER still does not increment it; only ALTER ROLE ... PASSWORD loses its exemption.
  ASSERT_EQ(ASSERT_RESULT(GetCatalogVersion(&conn_yugabyte)), initial_version);
  // Caches the pg_authid row of the test user in the control backends of login_ts.
  for (int i = 0; i < kNumLogins; ++i) {
    ASSERT_OK(connect(login_ts, login_ts->ysql_port(), kTestUser, kOldPassword));
  }

  const auto version_before = ASSERT_RESULT(GetCatalogVersion(&conn_yugabyte));
  ASSERT_OK(conn_yugabyte.ExecuteFormat(
      "ALTER USER $0 PASSWORD '$1'", kTestUser, kNewPassword));
  ASSERT_GT(ASSERT_RESULT(GetCatalogVersion(&conn_yugabyte)), version_before);

  for (int i = 0; i < kNumLogins; ++i) {
    auto status = ResultToStatus(
        connect(login_ts, login_ts->ysql_port(), kTestUser, kOldPassword));
    ASSERT_STR_CONTAINS(status.ToString(), "password authentication failed");
    ASSERT_OK(connect(login_ts, login_ts->ysql_port(), kTestUser, kNewPassword));
  }
}

class PgCatalogVersionFailOnConflictTest : public PgCatalogVersionTest {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    UpdateMiniClusterFailOnConflict(options);
    PgCatalogVersionTest::UpdateMiniClusterOptions(options);
  }
};

TEST_F(PgCatalogVersionTest, ResetIsGlobalDdlState) {
  auto conn_yugabyte = ASSERT_RESULT(ConnectToDB(kYugabyteDatabase));
  ASSERT_OK(conn_yugabyte.Execute("CREATE TABLE foo(a int)"));
  ASSERT_OK(PrepareDBCatalogVersion(&conn_yugabyte));
  RestartClusterWithDBCatalogVersionMode();

  conn_yugabyte = ASSERT_RESULT(EnableCacheEventLog(ConnectToDB(kYugabyteDatabase)));
  const auto yugabyte_db_oid = ASSERT_RESULT(GetDatabaseOid(&conn_yugabyte, kYugabyteDatabase));
  // Get the initial catalog version map.
  constexpr CatalogVersion kInitialCatalogVersion{1, 1};
  auto actual_versions = ASSERT_RESULT(GetMasterCatalogVersionMap(&conn_yugabyte));
  auto expected_versions = actual_versions;
  for (auto& [db_oid, catalog_version] : expected_versions) {
    if (db_oid != yugabyte_db_oid)
      catalog_version = kInitialCatalogVersion;
    else
      catalog_version = {2, 1};
  }
  ASSERT_TRUE(expected_versions.find(yugabyte_db_oid) != expected_versions.end());
  ASSERT_OK(CheckMatch(expected_versions, actual_versions));

  ASSERT_OK(conn_yugabyte.Execute("SET yb_test_fail_next_inc_catalog_version=true"));
  // The following ALTER ROLE is a global impact DDL statement. It will
  // fail due to yb_test_fail_next_inc_catalog_version=true.
  auto status = conn_yugabyte.Execute("ALTER ROLE yugabyte NOCREATEDB");
  ASSERT_TRUE(status.IsNetworkError()) << status;
  ASSERT_STR_CONTAINS(status.ToString(), "Failed increment catalog version as requested");

  // Verify that the above failed global impact DDL statement does not change
  // any of the catalog versions.
  expected_versions = ASSERT_RESULT(GetMasterCatalogVersionMap(&conn_yugabyte));
  ASSERT_OK(CheckMatch(expected_versions, actual_versions));

  // The following ALTER TABLE is a not a global impact DDL statement, if
  // we had not reset is_global_ddl state in YbDdlTransactionState because of
  // the above injected error, this ALTER TABLE would be incorrectly treated
  // as a global impact DDL statement and caused catalog versions of all
  // the databases to increase.
  ASSERT_OK(conn_yugabyte.Execute("ALTER TABLE foo ADD COLUMN b int"));
  actual_versions = ASSERT_RESULT(GetMasterCatalogVersionMap(&conn_yugabyte));
  expected_versions[yugabyte_db_oid].current_version++;
  ASSERT_OK(CheckMatch(expected_versions, actual_versions));
}

TEST_F(PgCatalogVersionTest, InvalidateWholeRelCache) {
  auto conn_yugabyte = ASSERT_RESULT(ConnectToDB(kYugabyteDatabase));
  ASSERT_OK(PrepareDBCatalogVersion(&conn_yugabyte));
  RestartClusterWithDBCatalogVersionMode();
  conn_yugabyte = ASSERT_RESULT(ConnectToDB(kYugabyteDatabase));
  const auto yugabyte_db_oid = ASSERT_RESULT(GetDatabaseOid(&conn_yugabyte, kYugabyteDatabase));
  // CREATE PUBLICATION is not a global-impact DDL in PG11, but is a global-impact DDL in PG15.
  ASSERT_OK(conn_yugabyte.Execute("SET yb_enable_replication_commands = true"));
  ASSERT_OK(conn_yugabyte.Execute("CREATE PUBLICATION testpub_foralltables FOR ALL TABLES"));

  // This ALTER PUBLICATION causes invalidation of the whole relcache (including
  // shared relations) in PG. YB inherits this behavior but during the execution
  // of this DDL there wasn't any write to a shared relation that has a syscache.
  // In per-database catalog version mode there is a shared rel init file for
  // each database. Ensure we still detect this DDL as global impact so that
  // all shared rel cache init files can be invalidated.
  ASSERT_OK(conn_yugabyte.Execute(
        R"#(
ALTER PUBLICATION testpub_foralltables SET (publish = 'insert, update, delete, truncate')
        )#"));
  auto expected_versions = ASSERT_RESULT(GetMasterCatalogVersionMap(&conn_yugabyte));
  ASSERT_TRUE(expected_versions.find(yugabyte_db_oid) != expected_versions.end());
  auto version_string = ASSERT_RESULT(GetPGVersionString(&conn_yugabyte));
  LOG(INFO) << "PG version string: " << version_string;
  auto is_pg11 = StringStartsWithOrEquals(version_string, "PostgreSQL 11");
  for (const auto& entry : expected_versions) {
    if (entry.first != yugabyte_db_oid && is_pg11) {
      ASSERT_OK(CheckMatch(entry.second, {2, 2}));
    } else {
      ASSERT_OK(CheckMatch(entry.second, {3, 3}));
    }
  }
}

TEST_F(PgCatalogVersionTest, RemoveRelCacheInitFiles) {
  RemoveRelCacheInitFilesHelper();
}

TEST_F(PgCatalogVersionTest, SqlCrossDBLoadWithDDL) {

  const std::vector<std::vector<string>> ddlLists = {
    {
      "CREATE INDEX idx1 ON $0 (k)",
      "DROP INDEX idx1",
    },
    {
      "CREATE TABLE tempTable1 AS SELECT * FROM $0 limit 1000000",
      "ALTER TABLE tempTable1 RENAME TO tempTable1_new",
      "DROP TABLE tempTable1_new",
    },
    {
      "CREATE MATERIALIZED VIEW mv1 as SELECT k from $0 limit 10000",
      "REFRESH MATERIALIZED VIEW mv1",
      "DROP MATERIALIZED VIEW mv1",
    },
    {
      "ALTER TABLE $0 ADD newColumn1 TEXT DEFAULT 'dummyString'",
      "ALTER TABLE $0 DROP newColumn1",
    },
    {
      "ALTER TABLE $0 ADD newColumn2 TEXT NULL",
      "ALTER TABLE $0 DROP newColumn2",
    },
    {
      "CREATE VIEW view1_$0 AS SELECT k from $0",
      "DROP VIEW view1_$0",
    },
    {
      "ALTER TABLE $0 ADD newColumn3 TEXT DEFAULT 'dummyString'",
      "ALTER TABLE $0 ALTER newColumn3 TYPE VARCHAR(1000)",
      "ALTER TABLE $0 DROP newColumn3",
    },
    {
      "CREATE TABLE tempTable2 AS SELECT * FROM $0 limit 1000000",
      "CREATE INDEX idx2 ON tempTable2(k)",
      "ALTER TABLE $0 ADD newColumn4 TEXT DEFAULT 'dummyString'",
      "ALTER TABLE tempTable2 ADD newColumn2 TEXT DEFAULT 'dummyString'",
      "TRUNCATE table $0 cascade",
      "ALTER TABLE $0 DROP newColumn4",
      "ALTER TABLE tempTable2 DROP newColumn2",
      "DROP INDEX idx2",
      "DROP TABLE tempTable2",
    },
    {
      "CREATE VIEW view2_$0 AS SELECT k from $0",
      "CREATE MATERIALIZED VIEW mv2 as SELECT k from $0 limit 10000",
      "REFRESH MATERIALIZED VIEW mv2",
      "DROP MATERIALIZED VIEW mv2",
      "DROP VIEW view2_$0",
    },
  };
  const std::vector<string> tableList = {
    "tb_0",
    "tb_1",
  };

  auto conn_yugabyte = ASSERT_RESULT(Connect());
  ASSERT_OK(PrepareDBCatalogVersion(&conn_yugabyte));
  RestartClusterWithDBCatalogVersionMode();

  const int num_databases = 3;
  std::vector<string> db_names;
  for (int i = 0; i < num_databases; ++i) {
    db_names.emplace_back(Format("sqlcrossdb_$0", i));
  }
  conn_yugabyte = ASSERT_RESULT(Connect());
  constexpr auto* kTestUser = "test_user";
  ASSERT_OK(conn_yugabyte.ExecuteFormat("CREATE USER $0", kTestUser));
  for (const auto& db_name : db_names) {
    ASSERT_OK(conn_yugabyte.ExecuteFormat("CREATE DATABASE $0", db_name));
  }

  for (const auto& db_name : db_names) {
    // On each database, create the tables.
    auto conn = ASSERT_RESULT(ConnectToDB(db_name));
    ASSERT_OK(conn.ExecuteFormat("GRANT ALL ON SCHEMA public TO $0", kTestUser));
    ASSERT_OK(conn.ExecuteFormat("SET SESSION AUTHORIZATION $0", kTestUser));
    for (const auto& table_name : tableList) {
      auto query = Format(
          "CREATE TABLE IF NOT EXISTS $0 "
          "(k varchar PRIMARY KEY, v1 VARCHAR, v2 integer, "
          "v3 money, v4 JSONB, v5 TIMESTAMP, v6 bool, v7 DATE, "
          "v8 TIME, v9 VARCHAR, v10 integer, v11 money, v12 JSONB, "
          "v13 TIMESTAMP, v14 bool, v15 DATE, v16 TIME, v17 VARCHAR, "
          "v18 integer, v19 money, v20 JSONB, "
          "v21 TIMESTAMP, v22 bool, v23 DATE, v24 TIME, v25 VARCHAR, "
          "v26 integer, v27 money, v28 JSONB, v29 TIMESTAMP, v30 bool)",
        table_name);
      LOG(INFO) << db_name << ":" << query;
      ASSERT_OK(conn.Execute(query));
    }
  }
  TestThreadHolder thread_holder;
  const int iterations = 4 / kTimeMultiplier;
  LOG(INFO) << "iterations: " << iterations;
  ASSERT_GE(iterations, 1);
  for (const auto& db_name : db_names) {
    thread_holder.AddThreadFunctor([this, &ddlLists, &tableList, &db_name] {

      for (int i = 0; i < iterations; ++i) {
        auto conn_test = ASSERT_RESULT(ConnectToDBAsUser(db_name, kTestUser));
        for (const auto& table_name : tableList) {
          // Randomly pick 3 lists of DDLs from ddlLists.
          for (int j = 0; j < 3; ++j) {
            const auto max_index = static_cast<int>(ddlLists.size() - 1);
            const size_t random_index = RandomUniformInt(0, max_index);
            // Run the DDLs in the current randomly selected DDL list.
            int k = 0;
            for (const auto& query : ddlLists[random_index]) {
              auto ddlQuery = Format(query, table_name);
              LOG(INFO) << "Executing (" << i << "," << j << "," << k << ") "
                        << db_name << ":" << table_name << " ddl: " << ddlQuery;
              ASSERT_OK(conn_test.Execute(ddlQuery));
              ++k;
            }
          }
        }
      }
    });
  }
  thread_holder.Stop();
}

TEST_F(PgCatalogVersionTest, NonBreakingDDLMode) {
  const string kDatabaseName = "yugabyte";

  auto conn1 = ASSERT_RESULT(ConnectToDB(kDatabaseName));
  auto conn2 = ASSERT_RESULT(ConnectToDB(kDatabaseName));
  ASSERT_OK(conn1.Execute("CREATE TABLE t1(a int)"));
  ASSERT_OK(conn1.Execute("CREATE TABLE t2(a int)"));
  ASSERT_OK(conn1.Execute("BEGIN"));
  auto values = ASSERT_RESULT(conn1.FetchRows<int32_t>("SELECT * FROM t1"));
  ASSERT_TRUE(values.empty());
  ASSERT_OK(conn2.Execute("REVOKE ALL ON t2 FROM public"));
  // Wait for the new catalog version to propagate to TServers.
  std::this_thread::sleep_for(2s);
  auto status = ResultToStatus(conn1.Fetch("SELECT * FROM t1"));
  const string msg = "catalog snapshot used for this transaction has been invalidated";
  if (IsObjectLockingEnabled()) {
    // When object locking is enabled, the connect accepts invalidation messages and refreshes
    // its catalog cache in function 'AcceptInvalidationMessages'.
    ASSERT_OK(status);
  } else {
    // REVOKE is a breaking catalog change, the running transaction on conn1 is aborted.
    ASSERT_TRUE(status.IsNetworkError()) << status;
    ASSERT_STR_CONTAINS(status.ToString(), msg);
  }
  ASSERT_OK(conn1.Execute("ABORT"));

  // Let's start over, but this time use yb_make_next_ddl_statement_nonbreaking to suppress the
  // breaking catalog change and the SELECT command on conn1 runs successfully.
  ASSERT_OK(conn1.Execute("BEGIN"));
  values = ASSERT_RESULT(conn1.FetchRows<int32_t>("SELECT * FROM t1"));
  ASSERT_TRUE(values.empty());

  // Do grant first otherwise the next two REVOKE statements will be no-ops.
  ASSERT_OK(conn2.Execute("GRANT ALL ON t2 TO public"));

  ASSERT_OK(conn2.Execute("SET yb_make_next_ddl_statement_nonbreaking TO TRUE"));
  ASSERT_OK(conn2.Execute("REVOKE SELECT ON t2 FROM public"));
  // Wait for the new catalog version to propagate to TServers.
  std::this_thread::sleep_for(2s);
  values = ASSERT_RESULT(conn1.FetchRows<int32_t>("SELECT * FROM t1"));
  ASSERT_TRUE(values.empty());

  // Verify that the session variable yb_make_next_ddl_statement_nonbreaking auto-resets to false.
  // As a result, the running transaction on conn1 is aborted.
  ASSERT_OK(conn2.Execute("REVOKE INSERT ON t2 FROM public"));
  // Wait for the new catalog version to propagate to TServers.
  std::this_thread::sleep_for(2s);
  status = ResultToStatus(conn1.Fetch("SELECT * FROM t1"));
  if (IsObjectLockingEnabled()) {
    ASSERT_OK(status);
  } else {
    ASSERT_TRUE(status.IsNetworkError()) << status;
    ASSERT_STR_CONTAINS(status.ToString(), msg);
  }
  ASSERT_OK(conn1.Execute("ABORT"));
}

class PgCatalogVersionNonIncrementingDDLModeTest
    : public PgCatalogVersionTest,
      public ::testing::WithParamInterface<bool> {
};

INSTANTIATE_TEST_CASE_P(, PgCatalogVersionNonIncrementingDDLModeTest,
                        ::testing::Values(false, true));

TEST_P(PgCatalogVersionNonIncrementingDDLModeTest, NonIncrementingDDLMode) {
  const bool enable_inval_messages = GetParam();
  enable_inval_messages ? RestartClusterWithInvalMessageEnabled()
                        : RestartClusterWithInvalMessageDisabled();
  // Concurrent CREATE INDEX bumps the catalog version once more with object locking
  // for the post-backfill WaitForBackendsCatalogVersion.
  const int concurrent_create_index_bumps =
      (enable_inval_messages && IsObjectLockingEnabled()) ? 4 : 3;
  const string kDatabaseName = "yugabyte";

  auto conn = ASSERT_RESULT(ConnectToDB(kDatabaseName));
  ASSERT_OK(conn.Execute("GRANT CREATE ON SCHEMA public TO yb_db_admin"));
  ASSERT_OK(conn.Execute("SET ROLE yb_db_admin"));
  ASSERT_OK(conn.Execute("CREATE TABLE t1(a int)"));
  auto version = ASSERT_RESULT(GetCatalogVersion(&conn));

  // REVOKE bumps up the catalog version by 1.
  ASSERT_OK(conn.Execute("REVOKE SELECT ON t1 FROM public"));
  auto new_version = ASSERT_RESULT(GetCatalogVersion(&conn));
  ASSERT_EQ(new_version, version + 1);
  version = new_version;

  // GRANT bumps up the catalog version by 1.
  ASSERT_OK(conn.Execute("GRANT SELECT ON t1 TO public"));
  new_version = ASSERT_RESULT(GetCatalogVersion(&conn));
  ASSERT_EQ(new_version, version + 1);
  version = new_version;

  ASSERT_OK(conn.Execute("CREATE INDEX idx1 ON t1(a)"));
  new_version = ASSERT_RESULT(GetCatalogVersion(&conn));
  // By default CREATE INDEX runs concurrently.
  ASSERT_EQ(new_version, version + concurrent_create_index_bumps);
  version = new_version;

  // CREATE INDEX NONCONCURRENTLY bumps up catalog version by 1.
  ASSERT_OK(conn.Execute("CREATE INDEX NONCONCURRENTLY idx2 ON t1(a)"));
  new_version = ASSERT_RESULT(GetCatalogVersion(&conn));
  ASSERT_EQ(new_version, version + 1);
  version = new_version;

  // Let's start over, but this time use yb_make_next_ddl_statement_nonincrementing to suppress
  // incrementing catalog version.
  // If invalidation messages are enabled, then yb_make_next_ddl_statement_nonincrementing
  // should not have any effect at all.
  ASSERT_OK(conn.Execute("SET yb_make_next_ddl_statement_nonincrementing TO TRUE"));
  ASSERT_OK(conn.Execute("REVOKE SELECT ON t1 FROM public"));
  new_version = ASSERT_RESULT(GetCatalogVersion(&conn));
  if (enable_inval_messages) {
    ASSERT_EQ(new_version, version + 1);
  } else {
    ASSERT_EQ(new_version, version);
  }

  ASSERT_OK(conn.Execute("SET yb_make_next_ddl_statement_nonincrementing TO TRUE"));
  ASSERT_OK(conn.Execute("GRANT SELECT ON t1 TO public"));
  new_version = ASSERT_RESULT(GetCatalogVersion(&conn));
  if (enable_inval_messages) {
    ASSERT_EQ(new_version, version + 2);
  } else {
    ASSERT_EQ(new_version, version);
  }

  ASSERT_OK(conn.Execute("SET yb_make_next_ddl_statement_nonincrementing TO TRUE"));
  ASSERT_OK(conn.Execute("CREATE INDEX idx3 ON t1(a)"));
  new_version = ASSERT_RESULT(GetCatalogVersion(&conn));
  // Concurrent CREATE INDEX bumps the catalog version concurrent_create_index_bumps times; with
  // invalidation messages disabled only the first bump is suppressed by
  // yb_make_next_ddl_statement_nonincrementing. version is still the pre-REVOKE baseline, so with
  // invalidation messages enabled also add the REVOKE and GRANT bumps (+2).
  if (enable_inval_messages) {
    ASSERT_EQ(new_version, version + 2 + concurrent_create_index_bumps);
  } else {
    ASSERT_EQ(new_version, version + concurrent_create_index_bumps - 1);
  }
  version = new_version;

  ASSERT_OK(conn.Execute("SET yb_make_next_ddl_statement_nonincrementing TO TRUE"));
  ASSERT_OK(conn.Execute("CREATE INDEX NONCONCURRENTLY idx4 ON t1(a)"));
  new_version = ASSERT_RESULT(GetCatalogVersion(&conn));
  if (enable_inval_messages) {
    ASSERT_EQ(new_version, version + 1);
  } else {
    ASSERT_EQ(new_version, version);
  }

  // Verify that the session variable yb_make_next_ddl_statement_nonincrementing auto-resets
  // to false.
  version = new_version;
  ASSERT_OK(conn.Execute("REVOKE SELECT ON t1 FROM public"));
  new_version = ASSERT_RESULT(GetCatalogVersion(&conn));
  ASSERT_EQ(new_version, version + 1);
  version = new_version;

  // Since yb_make_next_ddl_statement_nonincrementing auto-resets to false, we should see catalog
  // version gets bumped up as before.
  ASSERT_OK(conn.Execute("GRANT SELECT ON t1 TO public"));
  new_version = ASSERT_RESULT(GetCatalogVersion(&conn));
  ASSERT_EQ(new_version, version + 1);
  version = new_version;

  ASSERT_OK(conn.Execute("CREATE INDEX idx5 ON t1(a)"));
  new_version = ASSERT_RESULT(GetCatalogVersion(&conn));
  ASSERT_EQ(new_version, version + concurrent_create_index_bumps);
  version = new_version;

  ASSERT_OK(conn.Execute("CREATE INDEX NONCONCURRENTLY idx6 ON t1(a)"));
  new_version = ASSERT_RESULT(GetCatalogVersion(&conn));
  ASSERT_EQ(new_version, version + 1);
  version = new_version;

  // Now test the scenario where we create a new table, followed by create index nonconcurrently
  // on the new table. Use yb_make_next_ddl_statement_nonincrementing to suppress catalog version
  // increment on the create index statement.
  // First create a second connection conn2.
  auto conn2 = ASSERT_RESULT(ConnectToDB(kDatabaseName));

  ASSERT_OK(conn.Execute("CREATE TABLE demo (a INT, b INT)"));
  ASSERT_OK(conn.Execute("SET yb_make_next_ddl_statement_nonincrementing TO TRUE"));
  ASSERT_OK(conn.Execute("CREATE INDEX NONCONCURRENTLY a_idx ON demo (a)"));
  new_version = ASSERT_RESULT(GetCatalogVersion(&conn));
  // We expect CREATE TABLE to bump the catalog version.
  version++;
  if (enable_inval_messages) {
    ASSERT_EQ(new_version, version + 1);
  } else {
    ASSERT_EQ(new_version, version);
  }

  // Sanity test on conn2 write, count, select and delete on the new table created on conn.
  ASSERT_OK(conn2.Execute("INSERT INTO demo SELECT n, n FROM generate_series(1,100) n"));
  auto row_count = ASSERT_RESULT(conn.FetchRow<PGUint64>("SELECT COUNT(*) FROM demo"));
  ASSERT_EQ(row_count, 100);
  std::tuple<int32_t, int32_t> expected_row = {50, 50};
  auto row = ASSERT_RESULT((conn2.FetchRow<int32_t, int32_t>("SELECT * FROM demo WHERE a = 50")));
  ASSERT_EQ(row, expected_row);
  ASSERT_OK(conn2.Execute("DELETE FROM demo WHERE a = 50"));
  row_count = ASSERT_RESULT(conn.FetchRow<PGUint64>("SELECT COUNT(*) FROM demo"));
  ASSERT_EQ(row_count, 99);

  // Temp table DDLs should not increment the catalog version.
  version = ASSERT_RESULT(GetCatalogVersion(&conn));
  ASSERT_OK(conn.Execute("CREATE TEMP TABLE temp_demo (a INT, b INT)"));
  ASSERT_OK(conn.Execute("ALTER TABLE temp_demo ADD COLUMN c INT"));
  ASSERT_OK(conn.Execute("CREATE INDEX temp_idx ON temp_demo(c)"));
  ASSERT_OK(conn.Execute("ALTER TABLE temp_demo RENAME TO temp_demo_new"));
  ASSERT_OK(conn.Execute("ALTER INDEX temp_idx RENAME TO temp_idx_new"));
  ASSERT_OK(conn.Execute("DROP INDEX temp_idx_new"));
  ASSERT_OK(conn.Execute("DROP TABLE temp_demo_new"));
  new_version = ASSERT_RESULT(GetCatalogVersion(&conn));
  ASSERT_EQ(new_version, version);
}

// This test that ALTER ROLE statement will increment catalog version
// if --FLAGS_ysql_yb_enable_nop_alter_role_optimization=false.
TEST_F(PgCatalogVersionTest, DisableNopAlterRoleOptimization) {
  auto conn = ASSERT_RESULT(Connect());
  auto v1 = ASSERT_RESULT(GetCatalogVersion(&conn));
  // This ALTER ROLE should be a nop DDL.
  ASSERT_OK(conn.Execute("ALTER ROLE yugabyte SUPERUSER"));
  auto v2 = ASSERT_RESULT(GetCatalogVersion(&conn));
  ASSERT_EQ(v2, v1);
  ASSERT_OK(cluster_->SetFlagOnTServers(
      "ysql_yb_enable_nop_alter_role_optimization", "false"));
  // This ALTER ROLE is not a nop DDL because the nop alter role optimization is disabled.
  ASSERT_OK(conn.Execute("ALTER ROLE yugabyte SUPERUSER"));
  auto v3 = ASSERT_RESULT(GetCatalogVersion(&conn));
  ASSERT_EQ(v3, v2 + 1);
}

TEST_F(PgCatalogVersionTest, AlterDatabaseCatalogVersionIncrement) {
  PGConn conn = ASSERT_RESULT(Connect());
  // Create a test db and a test user.
  ASSERT_OK(conn.Execute("CREATE DATABASE test_db"));
  ASSERT_OK(conn.Execute("CREATE USER test_user"));
  auto v1_yugabyte = ASSERT_RESULT(GetCatalogVersion(&conn));

  // Connect to the test db as the test user.
  PGConn conn_test1 = ASSERT_RESULT(ConnectToDBAsUser("test_db" /* db_name */, "test_user"));
  auto v1_test_db = ASSERT_RESULT(GetCatalogVersion(&conn_test1));

  // Try to perform alter database test_db as the test user, which isn't the owner.
  auto status = conn_test1.Execute("ALTER DATABASE test_db SET statement_timeout = 100");
  ASSERT_TRUE(status.IsNetworkError()) << status;
  ASSERT_STR_CONTAINS(status.ToString(), "must be owner of database");
  status = conn_test1.Execute("ALTER DATABASE test_db SET temp_file_limit = 1024");
  ASSERT_TRUE(status.IsNetworkError()) << status;
  ASSERT_STR_CONTAINS(status.ToString(), "must be owner of database");
  status = conn_test1.Execute("ALTER DATABASE test_db RENAME TO test_db_renamed");
  ASSERT_TRUE(status.IsNetworkError()) << status;
  ASSERT_STR_CONTAINS(status.ToString(), "must be owner of database");

  ASSERT_OK(conn.Execute("ALTER DATABASE test_db OWNER TO test_user"));
  auto v2_yugabyte = ASSERT_RESULT(GetCatalogVersion(&conn));
  auto v2_test_db = ASSERT_RESULT(GetCatalogVersion(&conn_test1));
  ASSERT_EQ(v2_yugabyte, v1_yugabyte + 1);
  ASSERT_EQ(v2_test_db, v1_test_db + 1);
  WaitForCatalogVersionToPropagate();
  ASSERT_OK(conn_test1.Execute("ALTER DATABASE test_db SET statement_timeout = 100"));
  auto v3_yugabyte = ASSERT_RESULT(GetCatalogVersion(&conn));
  auto v3_test_db = ASSERT_RESULT(GetCatalogVersion(&conn_test1));
  ASSERT_EQ(v3_yugabyte, v2_yugabyte);
  ASSERT_EQ(v3_test_db, v2_test_db + 1);
  // temp_file_limit requires PGC_SUSET, test_user only has PGC_USERSET.
  status = conn_test1.Execute("ALTER DATABASE test_db SET temp_file_limit = 1024");
  ASSERT_TRUE(status.IsNetworkError()) << status;
  ASSERT_STR_CONTAINS(status.ToString(), "permission denied to set parameter");

  // Rename database requires createdb priviledge.
  status = conn_test1.Execute("ALTER DATABASE test_db RENAME TO test_db_renamed");
  ASSERT_TRUE(status.IsNetworkError()) << status;
  ASSERT_STR_CONTAINS(status.ToString(), "permission denied to rename database");

  // Grant createdb priviledge to test user.
  ASSERT_OK(conn.Execute("ALTER USER test_user CREATEDB"));
  auto v4_yugabyte = ASSERT_RESULT(GetCatalogVersion(&conn));
  auto v4_test_db = ASSERT_RESULT(GetCatalogVersion(&conn_test1));
  // Alter user is a global-impact DDL.
  ASSERT_EQ(v4_yugabyte, v3_yugabyte + 1);
  ASSERT_EQ(v4_test_db, v3_test_db + 1);
  WaitForCatalogVersionToPropagate();
  status = conn_test1.Execute("ALTER DATABASE test_db RENAME TO test_db_renamed");
  ASSERT_TRUE(status.IsNetworkError()) << status;
  ASSERT_STR_CONTAINS(status.ToString(), "current database cannot be renamed");

  PGConn conn_test2 = ASSERT_RESULT(ConnectToDBAsUser(
      "yugabyte" /* db_name */, "test_user"));
  status = conn_test2.Execute("ALTER DATABASE test_db RENAME TO test_db_renamed");
  ASSERT_TRUE(status.IsNetworkError()) << status;
  // The error is only detected on connection to the same node.
  ASSERT_STR_CONTAINS(status.ToString(), "is being accessed by other users");

  // Make a connection to the second node as test user.
  pg_ts = cluster_->tablet_server(1);
  PGConn conn_test3 = ASSERT_RESULT(ConnectToDBAsUser(
      "yugabyte" /* db_name */, "test_user"));
  // The error is not detected on connection to the a different node, this is
  // unique for YB.
  ASSERT_OK(conn_test3.Execute("ALTER DATABASE test_db RENAME TO test_db_renamed"));
}

// This test ensures that ALTER DATABASE RENAME has global impact. If we only bump up
// the catalog version of the altered database (test_db), or even if we also bump up the
// catalog version of MyDatabaseId (yugabyte in this test), we can have a situation
// where DROP DATABASE executed from a connection to a third DB (postgres) stucks in
// a PG infinite loop: this third-DB connection has a stale cache entry of the database
// with its old name, and performing a scan-based query from the master returns the new
// name. The PG infinite loop can only break until they compare equal but if the third
// DB's catalog version isn't bumped, its connection will never refresh its catalog caches
// and the old name remains in the stale cache entry.
// Note that due to tserver/master heartbeat delay, it is still possible that even if
// ALTER DATABASE RENAME has global impact, the third-DB connection has already entered
// into the infinite loop before it receives the heartbeat and performs a catalog cache
// refresh. So this DROP DATABASE hanging problem is only mitigated not completed avoided.
TEST_F(PgCatalogVersionTest, AlterDatabaseRename) {
  // Test setup: create a test db.
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE DATABASE test_db"));

  auto conn_yugabyte = ASSERT_RESULT(ConnectToDB(kYugabyteDatabase));
  auto conn_postgres = ASSERT_RESULT(ConnectToDB("postgres"));

  auto v1_yugabyte = ASSERT_RESULT(GetCatalogVersion(&conn_yugabyte));
  auto v1_postgres = ASSERT_RESULT(GetCatalogVersion(&conn_postgres));

  // Execute a query on the postgres-connection to get a cache entry with the old DB name.
  ASSERT_OK(conn_postgres.Execute("ALTER DATABASE test_db SET temp_file_limit = 1024"));
  auto v2_yugabyte = ASSERT_RESULT(GetCatalogVersion(&conn_yugabyte));
  auto v2_postgres = ASSERT_RESULT(GetCatalogVersion(&conn_postgres));
  ASSERT_EQ(v1_yugabyte, v2_yugabyte);
  ASSERT_EQ(v1_postgres, v2_postgres);

  // Execute a query on the yugabyte-connection to rename the test_db.
  ASSERT_OK(conn_yugabyte.Execute("ALTER DATABASE test_db RENAME TO test_db_renamed"));

  auto v3_yugabyte = ASSERT_RESULT(GetCatalogVersion(&conn_yugabyte));
  auto v3_postgres = ASSERT_RESULT(GetCatalogVersion(&conn_postgres));

  // Wait for the global-impact RENAME version bump to propagate to conn_postgres's tserver so
  // that conn_postgres refreshes its catalog snapshot to the new version before running the
  // DROP below. Otherwise conn_postgres may still send the DROP with its stale catalog version
  // while the tserver has already advanced, producing a spurious MISMATCHED_SCHEMA (40001) error.
  WaitForCatalogVersionToPropagate();

  // If we did not bump up the catalog version of postgres DB, this DROP DATABASE would
  // stuck and the test timed out.
  ASSERT_OK(conn_postgres.Execute("DROP DATABASE test_db_renamed"));
  auto v4_yugabyte = ASSERT_RESULT(GetCatalogVersion(&conn_yugabyte));
  auto v4_postgres = ASSERT_RESULT(GetCatalogVersion(&conn_postgres));

  // ALTER DATABASE RENAME has global-impact.
  ASSERT_EQ(v2_yugabyte + 1, v3_yugabyte);
  ASSERT_EQ(v2_postgres + 1, v3_postgres);

  // DROP DATABASE is a same-version DDL that does not bump up catalog version.
  ASSERT_EQ(v3_yugabyte + 1, v4_yugabyte);
  ASSERT_EQ(v3_postgres + 1, v4_postgres);
}

// This test ensures that ALTER DATABASE OWNER has global impact. If we only bump up
// the catalog version of the altered database (test_db), or even if we also bump up the
// catalog version of MyDatabaseId (yugabyte in this test), we can have a situation
// where a user connected to a third DB (postgres in this test) can end up having a
// stale database entry, which prevents/allows the user to perform an operation
// of the test_db incorrectly.
TEST_F(PgCatalogVersionTest, AlterDatabaseOwner) {
  // Test setup: create a test db and two users.
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE DATABASE test_db"));
  ASSERT_OK(conn.Execute("CREATE USER test_user1"));
  ASSERT_OK(conn.Execute("CREATE USER test_user2"));

  auto conn_test_user1 = ASSERT_RESULT(ConnectToDBAsUser(
      "postgres" /* db_name */, "test_user1"));
  auto conn_test_user2 = ASSERT_RESULT(ConnectToDBAsUser(
      "postgres" /* db_name */, "test_user2"));

  // Initially neither user can drop test_db.
  ASSERT_NOK_STR_CONTAINS(conn_test_user1.Execute("DROP DATABASE test_db"),
                          "must be owner of database");
  ASSERT_NOK_STR_CONTAINS(conn_test_user2.Execute("DROP DATABASE test_db"),
                          "must be owner of database");

  // Change the owner of test_db to test_user1.
  ASSERT_OK(conn.Execute("ALTER DATABASE test_db OWNER TO test_user1"));

  WaitForCatalogVersionToPropagate();

  // Now test_user1 owns the database, test_user2 should continue not be able to drop test_db.
  ASSERT_NOK_STR_CONTAINS(conn_test_user2.Execute("DROP DATABASE test_db"),
                          "must be owner of database");
  // Now test_user1 owns the database, so test_user1 should be able to drop test_db.
  ASSERT_OK(conn_test_user1.Execute("DROP DATABASE test_db"));

  // Redo the test in a different way.
  ASSERT_OK(conn.Execute("CREATE DATABASE test_db"));

  // Initially neither user can drop test_db.
  ASSERT_NOK_STR_CONTAINS(conn_test_user1.Execute("DROP DATABASE test_db"),
                          "must be owner of database");
  ASSERT_NOK_STR_CONTAINS(conn_test_user2.Execute("DROP DATABASE test_db"),
                          "must be owner of database");

  // Change the owner of test_db to test_user1.
  ASSERT_OK(conn.Execute("ALTER DATABASE test_db OWNER TO test_user1"));

  WaitForCatalogVersionToPropagate();

  // Now test_user1 owns the database, so test_user1 should be able to alter it. This gets
  // the test_db cache entry loaded in conn_test_user1. Note that temp_file_limit requires
  // PGC_SUSET, test_user only has PGC_USERSET so we still get a permission denied error.
  ASSERT_NOK_STR_CONTAINS(conn_test_user1.Execute(
      "ALTER DATABASE test_db SET temp_file_limit = 1024"),
      "permission denied to set parameter");

  // Change the owner of test_db to test_user2.
  ASSERT_OK(conn.Execute("ALTER DATABASE test_db OWNER TO test_user2"));

  WaitForCatalogVersionToPropagate();

  // Now test_user2 owns the database, so test_user1 should not be able to drop test_db.
  ASSERT_NOK_STR_CONTAINS(conn_test_user1.Execute("DROP DATABASE test_db"),
                          "must be owner of database");

  // Now test_user2 owns the database, so test_user2 should be able to drop test_db.
  ASSERT_OK(conn_test_user2.Execute("DROP DATABASE test_db"));
}

// Create or replace view should increment catalog version.
TEST_F(PgCatalogVersionTest, CreateOrReplaceView) {
  auto conn1 = ASSERT_RESULT(Connect());
  ASSERT_OK(conn1.Execute("CREATE TABLE foo(a INT, b INT)"));
  ASSERT_OK(conn1.Execute("INSERT INTO foo VALUES(1, 2)"));

  auto v1 = ASSERT_RESULT(GetCatalogVersion(&conn1));
  ASSERT_OK(conn1.Execute("CREATE VIEW v AS SELECT a, b FROM foo"));
  auto v2 = ASSERT_RESULT(GetCatalogVersion(&conn1));
  // Create view increments catalog version.
  ASSERT_EQ(v2, v1 + 1);

  auto query = "SELECT * FROM v"s;
  auto conn2 = ASSERT_RESULT(Connect());
  auto expected_result1 = "1, 2";
  auto expected_result2 = "2, 1";
  auto result = ASSERT_RESULT(conn2.FetchAllAsString(query));
  ASSERT_EQ(result, expected_result1);
  ASSERT_OK(conn1.Execute("CREATE OR REPLACE VIEW v AS SELECT b AS a, a AS b FROM foo"));
  auto v3 = ASSERT_RESULT(GetCatalogVersion(&conn1));
  // Create or replace view increments catalog version.
  ASSERT_EQ(v3, v2 + 1);

  WaitForCatalogVersionToPropagate();

  result = ASSERT_RESULT(conn2.FetchAllAsString(query));
  ASSERT_EQ(result, expected_result2);
}

// A security_invoker view built by the relcache preload must check its base
// tables as the invoking user, not the view owner.
TEST_F(PgCatalogVersionTest, SecurityInvokerViewAfterRelCachePreload) {
  auto conn = ASSERT_RESULT(ConnectToDB(kYugabyteDatabase));
  ASSERT_OK(conn.Execute("CREATE ROLE reader LOGIN"));
  ASSERT_OK(conn.Execute("CREATE TABLE secret_t (id int PRIMARY KEY, s text)"));
  ASSERT_OK(conn.Execute("INSERT INTO secret_t VALUES (1, 'secret')"));
  ASSERT_OK(conn.Execute(
      "CREATE VIEW v_inv WITH (security_invoker = true) AS SELECT * FROM secret_t"));
  ASSERT_OK(conn.Execute("GRANT SELECT ON v_inv TO reader"));
  // Without this, the reader's full refresh below would preload only system relations.
  ASSERT_OK(conn.Execute(
      "ALTER ROLE reader SET yb_minimal_catalog_caches_preload_on_full_refresh = off"));

  const auto check_denied = [](PGConn& reader_conn) {
    ASSERT_NOK_STR_CONTAINS(
        reader_conn.Fetch("SELECT * FROM v_inv"), "permission denied for table secret_t");
  };

  auto reader_conn = ASSERT_RESULT(ConnectToDBAsUser(kYugabyteDatabase, "reader"));
  ASSERT_NO_FATALS(check_denied(reader_conn));

  // A breaking catalog version bump makes the reader's backend do a full
  // catalog cache refresh, which rebuilds v_inv through the preload path.
  ASSERT_OK(IncrementAllDBCatalogVersions(conn));
  WaitForCatalogVersionToPropagate();
  ASSERT_NO_FATALS(check_denied(reader_conn));

  RestartClusterWithDBCatalogVersionMode({"--ysql_catalog_preload_additional_tables=true"});
  reader_conn = ASSERT_RESULT(ConnectToDBAsUser(kYugabyteDatabase, "reader"));
  ASSERT_NO_FATALS(check_denied(reader_conn));
}

// This test does sanity check that invalidation messages are portable
// across nodes and they are stable.
TEST_F(PgCatalogVersionTest, InvalMessageSanityTest) {
  RestartClusterWithInvalMessageEnabled();
  auto ts_index = RandomUniformInt(0UL, cluster_->num_tablet_servers() - 1);
  pg_ts = cluster_->tablet_server(ts_index);
  LOG(INFO) << "ts_index: " << ts_index;
  auto conn_postgres = ASSERT_RESULT(ConnectToDB("postgres"));
  ASSERT_OK(conn_postgres.Execute("SET yb_test_inval_message_portability = true"));
  ASSERT_OK(conn_postgres.Execute("SET log_min_messages = DEBUG1"));
  auto choice = RandomUniformInt(0, 1);
  LOG(INFO) << "choice: " << choice;
  // We connect to a randomly selected node, and create two types of tables.
  if (choice) {
    ASSERT_OK(conn_postgres.Execute("CREATE TABLE foo(a INT, b INT)"));
  } else {
    ASSERT_OK(conn_postgres.Execute("CREATE TABLE foo(id TEXT)"));
  }
  ASSERT_OK(conn_postgres.Execute("DROP TABLE foo"));

  auto query = "SELECT current_version, encode(messages, 'hex') "
               "FROM pg_yb_invalidation_messages"s;
  auto expected_result0 =
      "2, 50000000000000000500000047a2537b00000000000000004f0000000000000005000"
      "00021e2d2ca000000000000000050000000000000000500000040c1eb0a0000000000000"
      "0004f00000000000000050000005ac4b8530000000000000000370000000000000005000"
      "00046570853000000000000000036000000000000000500000021e2d2ca0000000000000"
      "00007000000000000000500000017e0201d0000000000000000060000000000000005000"
      "0004ba32d1e0000000000000000070000000000000005000000c76e67a20000000000000"
      "000060000000000000005000000f3cf9e8c0000000000000000070000000000000005000"
      "0003f53cbc600000000000000000600000000000000050000001310debc0000000000000"
      "000070000000000000005000000ecbba9650000000000000000060000000000000005000"
      "00084a01e3000000000000000000700000000000000050000000ce84cf30000000000000"
      "000060000000000000005000000f1f7a7e80000000000000000070000000000000005000"
      "000d519492c0000000000000000060000000000000005000000532bd64f0000000000000"
      "000070000000000000005000000849f9c130000000000000000060000000000000005000"
      "00002517d2400000000000000000700000000000000050000004a34179b0000000000000"
      "0000600000000000000050000003239589f0000000000000000fb0000000000000005000"
      "000300a00000000000000000000fe0000000000000005000000004000000000000000000"
      "000; 3, 50000000000000000500000040c1eb0a00000000000000004f00000000000000"
      "050000005ac4b853000000000000000050000000000000000500000047a2537b00000000"
      "000000004f000000000000000500000021e2d2ca00000000000000000700000000000000"
      "050000004a34179b00000000000000000600000000000000050000003239589f00000000"
      "00000000070000000000000005000000849f9c1300000000000000000600000000000000"
      "0500000002517d240000000000000000070000000000000005000000d519492c00000000"
      "00000000060000000000000005000000532bd64f00000000000000000700000000000000"
      "050000000ce84cf30000000000000000060000000000000005000000f1f7a7e800000000"
      "00000000070000000000000005000000ecbba96500000000000000000600000000000000"
      "0500000084a01e3000000000000000000700000000000000050000003f53cbc600000000"
      "000000000600000000000000050000001310debc00000000000000000700000000000000"
      "05000000c76e67a20000000000000000060000000000000005000000f3cf9e8c00000000"
      "0000000007000000000000000500000017e0201d00000000000000000600000000000000"
      "050000004ba32d1e00000000000000003700000000000000050000004657085300000000"
      "0000000036000000000000000500000021e2d2ca0000000000000000fb00000000000000"
      "05000000300a00000000000000000000fb0000000000000005000000300a000000000000"
      "00000000fe0000000000000005000000004000000000000000000000fb00000000000000"
      "05000000300a00000000000000000000";
  auto expected_result1 =
      "2, 50000000000000000500000047a2537b00000000000000004f0000000000000005000"
      "00021e2d2ca000000000000000050000000000000000500000040c1eb0a0000000000000"
      "0004f00000000000000050000005ac4b8530000000000000000370000000000000005000"
      "00046570853000000000000000036000000000000000500000021e2d2ca0000000000000"
      "00007000000000000000500000017e0201d0000000000000000060000000000000005000"
      "00006e6784000000000000000000700000000000000050000007651cba70000000000000"
      "000060000000000000005000000bdf7d7b60000000000000000070000000000000005000"
      "000c76e67a20000000000000000060000000000000005000000f3cf9e8c0000000000000"
      "0000700000000000000050000003f53cbc60000000000000000060000000000000005000"
      "0001310debc0000000000000000070000000000000005000000ecbba9650000000000000"
      "00006000000000000000500000084a01e300000000000000000070000000000000005000"
      "0000ce84cf30000000000000000060000000000000005000000f1f7a7e80000000000000"
      "000070000000000000005000000d519492c0000000000000000060000000000000005000"
      "000532bd64f0000000000000000070000000000000005000000849f9c130000000000000"
      "00006000000000000000500000002517d240000000000000000070000000000000005000"
      "0004a34179b00000000000000000600000000000000050000003239589f0000000000000"
      "000fb0000000000000005000000300a00000000000000000000fe0000000000000005000"
      "000004000000000000000000000; 3, 50000000000000000500000040c1eb0a00000000"
      "000000004f00000000000000050000005ac4b85300000000000000005000000000000000"
      "0500000047a2537b00000000000000004f000000000000000500000021e2d2ca00000000"
      "000000000700000000000000050000004a34179b00000000000000000600000000000000"
      "050000003239589f0000000000000000070000000000000005000000849f9c1300000000"
      "0000000006000000000000000500000002517d2400000000000000000700000000000000"
      "05000000d519492c0000000000000000060000000000000005000000532bd64f00000000"
      "000000000700000000000000050000000ce84cf300000000000000000600000000000000"
      "05000000f1f7a7e80000000000000000070000000000000005000000ecbba96500000000"
      "0000000006000000000000000500000084a01e3000000000000000000700000000000000"
      "050000003f53cbc600000000000000000600000000000000050000001310debc00000000"
      "00000000070000000000000005000000c76e67a200000000000000000600000000000000"
      "05000000f3cf9e8c000000000000000007000000000000000500000017e0201d00000000"
      "0000000006000000000000000500000006e6784000000000000000000700000000000000"
      "050000007651cba70000000000000000060000000000000005000000bdf7d7b600000000"
      "000000003700000000000000050000004657085300000000000000003600000000000000"
      "0500000021e2d2ca0000000000000000fb0000000000000005000000300a000000000000"
      "00000000fb0000000000000005000000300a00000000000000000000fe00000000000000"
      "05000000004000000000000000000000fb0000000000000005000000300a000000000000"
      "00000000";
  auto result = ASSERT_RESULT(conn_postgres.FetchAllAsString(query));
  if (choice) {
    ASSERT_EQ(result, expected_result1);
  } else {
    ASSERT_EQ(result, expected_result0);
  }
}

TEST_F(PgCatalogVersionTest, InvalMessageMultiDDLTest) {
  RestartClusterWithInvalMessageEnabled();
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("SET log_min_messages = DEBUG1"));
  ASSERT_OK(conn.Execute("CREATE TABLE foo(id INT)"));
  auto query = "BEGIN; "s;
  for (int i = 1; i <= 5; i++) {
    query += Format("ALTER TABLE foo ADD COLUMN id$0 INT; ", i);
  }
  query += "END";
  LOG(INFO) << "multi-ddl query: " << query;
  ASSERT_OK(conn.Execute(query));
  auto yugabyte_db_oid = ASSERT_RESULT(GetDatabaseOid(&conn, kYugabyteDatabase));
  auto result = ASSERT_RESULT(conn.FetchAllAsString(
      Format("SELECT current_version, length(messages) FROM pg_yb_invalidation_messages "
             "WHERE db_oid = $0", yugabyte_db_oid)));
  LOG(INFO) << "result: " << result;
  const string expected = IsTransactionalDdlEnabled()
      ? "2, 576; 3, 600"
      : "2, 576; 3, 120; 4, 144; 5, 144; 6, 144; 7, 144";
  ASSERT_EQ(result, expected);
}

TEST_F(PgCatalogVersionTest, InvalMessageCatCacheRefreshTest) {
  RestartClusterWithInvalMessageEnabled();
  auto conn1 = ASSERT_RESULT(Connect());
  auto conn2 = ASSERT_RESULT(Connect());
  ASSERT_OK(conn1.Execute("SET log_min_messages = DEBUG1"));
  ASSERT_OK(conn2.Execute("SET log_min_messages = DEBUG1"));

  ASSERT_OK(conn1.Execute("CREATE TABLE foo(id INT PRIMARY KEY)"));
  ASSERT_OK(conn1.Execute("INSERT INTO foo VALUES(1)"));

  auto query = "SELECT * FROM foo"s;
  auto result = ASSERT_RESULT(conn2.FetchAllAsString(query));
  auto expected_result1 = "1";
  ASSERT_EQ(result, expected_result1);

  ASSERT_OK(conn1.Execute("ALTER TABLE foo ADD COLUMN value TEXT"));
  ASSERT_OK(conn1.Execute("INSERT INTO foo VALUES(2, '2')"));

  WaitForCatalogVersionToPropagate();
  result = ASSERT_RESULT(conn2.FetchAllAsString(query));
  auto expected_result2 = "1, NULL; 2, 2";
  ASSERT_EQ(result, expected_result2);

  // Verify that 2 incremental catalog cache refreshes happened on conn2.
  VerifyCatCacheRefreshMetricsHelper(0 /* num_full_refreshes */, 2 /* num_delta_refreshes */);
}

TEST_F(PgCatalogVersionTest, InvalMessageQueueOverflowTest) {
  RestartClusterWithInvalMessageEnabled(
      {"--ysql_max_invalidation_message_queue_size=3"});
  auto conn1 = ASSERT_RESULT(Connect());
  auto conn2 = ASSERT_RESULT(Connect());
  ASSERT_OK(conn1.Execute("SET log_min_messages = DEBUG1"));
  ASSERT_OK(conn2.Execute("SET log_min_messages = DEBUG1"));


  auto query = "SELECT 1"s;
  auto result = ASSERT_RESULT(conn2.FetchAllAsString(query));
  ASSERT_EQ(result, "1");

  ASSERT_OK(conn1.Execute("CREATE TABLE foo(id INT PRIMARY KEY)"));

  // Execute 4 DDLs that cause catalog version to bump to cause the
  // tserver message queue to overflow.
  for (int i = 0; i < 2; ++i) {
    ASSERT_OK(conn1.Execute("ALTER TABLE foo ADD COLUMN value TEXT"));
    ASSERT_OK(conn1.Execute("ALTER TABLE foo DROP COLUMN value"));
  }

  WaitForCatalogVersionToPropagate();
  result = ASSERT_RESULT(conn2.FetchAllAsString(query));
  ASSERT_EQ(result, "1");

  // Since the message queue overflowed, we will see a full catalog cache refresh on conn2.
  VerifyCatCacheRefreshMetricsHelper(1 /* num_full_refreshes */, 0 /* num_delta_refreshes */);
}

TEST_F(PgCatalogVersionTest, InvalMessageExceedPgMaxNumMessagesTest) {
  std::vector<std::string> extra_tserver_flags;
  std::vector<std::string> extra_master_flags;
  ToggleDDLMode(extra_tserver_flags, /* use_legacy = */ false);
  ToggleDDLMode(extra_master_flags, /* use_legacy = */ false);
  RestartClusterWithInvalMessageEnabled(extra_tserver_flags, extra_master_flags);
  auto conn_same_node = ASSERT_RESULT(ConnectToTs(*cluster_->tablet_server(0)));
  auto conn_other_node = ASSERT_RESULT(ConnectToTs(*cluster_->tablet_server(1)));
  ASSERT_OK(conn_same_node.Execute("SET log_min_messages = DEBUG1"));
  ASSERT_OK(conn_other_node.Execute("SET log_min_messages = DEBUG1"));

  auto query = "SELECT 1"s;
  auto result = ASSERT_RESULT(conn_other_node.FetchAllAsString(query));
  ASSERT_EQ(result, "1");

  // Execute a DDL block that generates > 4096 messages, but < 8192.
  // Each CREATE TABLE generates ~24 messages. 200 * 24 = 4800 messages.
  // Use a tablegroup: creating 600 tablet replicas overloads tservers in sanitizer builds.
  // Heartbeat propagation timing varies; query until conn_other_node does a delta refresh.
  auto wait_for_delta_refresh = [&](int64_t expected) {
    return WaitFor([&]() -> Result<bool> {
      result = VERIFY_RESULT(conn_other_node.FetchAllAsString(query));
      return GetInt64MetricsHelper("CatCacheDeltaRefresh", 1) >= expected ||
             GetInt64MetricsHelper("CatCacheRefresh", 1) > 0;
    }, 60s * kTimeMultiplier, "Catalog cache refresh on other node");
  };
  // CREATE TABLEGROUP bumps the catalog version, so let it be applied separately first.
  ASSERT_OK(conn_same_node.Execute("CREATE TABLEGROUP tg"));
  ASSERT_OK(wait_for_delta_refresh(1));
  ASSERT_OK(conn_same_node.Execute(
      "DO $$ "
      "BEGIN "
      "  FOR i IN 1..200 LOOP "
      "    EXECUTE 'CREATE TABLE foo_' || i || '(id INT) TABLEGROUP tg'; "
      "  END LOOP; "
      "END $$;"));

  ASSERT_OK(wait_for_delta_refresh(2));
  ASSERT_EQ(result, "1");

  auto yugabyte_db_oid = ASSERT_RESULT(GetDatabaseOid(&conn_same_node, kYugabyteDatabase));
  auto msg_length_result = ASSERT_RESULT(conn_same_node.FetchRow<int32_t>(
      Format("SELECT length(messages) FROM pg_yb_invalidation_messages "
             "WHERE db_oid = $0 ORDER BY current_version DESC LIMIT 1", yugabyte_db_oid)));

  // Verify we generated more than 4096 messages (4096 * 24 bytes = 98304 bytes)
  // The size of SharedInvalidationMessage is hardcoded to 24 bytes in PostgreSQL.
  // There is a static_assert in src/postgres/src/backend/utils/cache/inval.c:
  // static_assert(sizeof(SharedInvalidationMessage) == 24, "size mismatch");
  const int kSharedInvalidationMessageSize = 24;
  ASSERT_GT(msg_length_result, 4096 * kSharedInvalidationMessageSize);
  // Verify we stayed under 8192 messages (8192 * 24 bytes = 196608 bytes)
  ASSERT_LT(msg_length_result, 8192 * kSharedInvalidationMessageSize);

  // Since the number of messages is > 4096 but < 8192, we should see an incremental refresh
  // on conn_other_node (ts_idx = 1), NOT a full refresh. One more delta refresh is from
  // CREATE TABLEGROUP.
  VerifyCatCacheRefreshMetricsHelper(
      0 /* num_full_refreshes */, 2 /* num_delta_refreshes */, {false, false}, 1 /* ts_idx */);

  // But on the same node (ts_idx = 0), we will see a full refresh because the local shared
  // memory buffer overflowed (it has a hardcoded limit of 4096 messages).
  auto conn_same_node_2 = ASSERT_RESULT(ConnectToTs(*cluster_->tablet_server(0)));
  ASSERT_OK(conn_same_node_2.Execute("SET log_min_messages = DEBUG1"));
  result = ASSERT_RESULT(conn_same_node_2.FetchAllAsString(query));
  ASSERT_EQ(result, "1");

  VerifyCatCacheRefreshMetricsHelper(
      1 /* num_full_refreshes */, 0 /* num_delta_refreshes */, {true, true}, 0 /* ts_idx */);
}

TEST_F(PgCatalogVersionTest, WaitForSharedCatalogVersionToCatchup) {
  RestartClusterWithInvalMessageEnabled(
      { "--TEST_ysql_disable_transparent_cache_refresh_retry=true" });

  std::string ddl_script;
  for (int i = 1; i < 100; ++i) {
    ddl_script += Format("GRANT ALL ON SCHEMA public TO PUBLIC;\n");
    ddl_script += Format("REVOKE USAGE ON SCHEMA public FROM PUBLIC;\n");
  }
  std::unique_ptr<WritableFile> ddl_script_file;
  std::string tmp_file_name;
  ASSERT_OK(Env::Default()->NewTempWritableFile(
      WritableFileOptions(), "ddl_XXXXXX", &tmp_file_name, &ddl_script_file));
  ASSERT_OK(ddl_script_file->Append(ddl_script));
  ASSERT_OK(ddl_script_file->Close());
  LOG(INFO) << "ddl_script:\n" << ddl_script;

  auto hostport = cluster_->ysql_hostport(0);
  std::string main_script = "SET yb_test_delay_after_applying_inval_message_ms = 2000;\n"s;
  main_script += "SET yb_max_query_layer_retries = 0;\n"s;
  main_script += "CREATE TABLE foo(id INT);\n"s;
  main_script += "SELECT * FROM foo;\n"s;
  std::string ysqlsh_path = CHECK_RESULT(path_utils::GetPgToolPath("ysqlsh"));
  main_script += Format("\\! $0 -f $1 -h $2 -p $3 yugabyte > /dev/null\n",
                        ysqlsh_path, tmp_file_name, hostport.host(), hostport.port());
  main_script += "SELECT * FROM foo;\n"s;
  LOG(INFO) << "main_script:\n" << main_script;

  auto scope_exit = ScopeExit([tmp_file_name] {
    if (Env::Default()->FileExists(tmp_file_name)) {
      WARN_NOT_OK(
          Env::Default()->DeleteFile(tmp_file_name),
          Format("Failed to delete temporary sql script file $0.", tmp_file_name));
    }
  });
  YsqlshRunner ysqlsh_runner = CHECK_RESULT(YsqlshRunner::GetYsqlshRunner(hostport));
  auto output = CHECK_RESULT(ysqlsh_runner.ExecuteSqlScript(
      main_script, "WaitForSharedCatalogVersionToCatchup" /* tmp_file_prefix */));
  LOG(INFO) << "output: " << output;
}

TEST_F(PgCatalogVersionTest, AnalyzeSingleTable) {
  RestartClusterWithInvalMessageEnabled();
  auto conn_yugabyte = ASSERT_RESULT(ConnectToDB(kYugabyteDatabase));
  const auto yugabyte_db_oid = ASSERT_RESULT(GetDatabaseOid(&conn_yugabyte, kYugabyteDatabase));
  // Analyze a single table, PG simply uses the transaction that enclosing the YB DDL
  // transaction. We only see one catalog version increment due to the DDL so we should
  // only see one row of version 2 in pg_yb_invalidation_messages.
  ASSERT_OK(conn_yugabyte.Execute("ANALYZE pg_class"));
  auto result = ASSERT_RESULT(conn_yugabyte.FetchAllAsString(
      "SELECT db_oid, current_version, length(messages) FROM pg_yb_invalidation_messages"));
  LOG(INFO) << "result:\n" << result;
  const string expected = Format("$0, 2, 816", yugabyte_db_oid);
  ASSERT_EQ(result, expected);
}

TEST_F(PgCatalogVersionTest, AnalyzeTwoTables) {
  RestartClusterWithInvalMessageEnabled();
  auto conn_yugabyte = ASSERT_RESULT(ConnectToDB(kYugabyteDatabase));
  const auto yugabyte_db_oid = ASSERT_RESULT(GetDatabaseOid(&conn_yugabyte, kYugabyteDatabase));
  // Analyze two tables, PG internally creates an additional transaction that commits separately.
  // We see two catalog version increments so we should see two rows of version 2 and 3 in
  // pg_yb_invalidation_messages.
  ASSERT_OK(conn_yugabyte.Execute("ANALYZE pg_class, pg_attribute"));
  auto result = ASSERT_RESULT(conn_yugabyte.FetchAllAsString(
      "SELECT db_oid, current_version, length(messages) FROM pg_yb_invalidation_messages"));
  LOG(INFO) << "result:\n" << result;
  const string expected = IsTransactionalDdlEnabled()
      ? Format("$0, 2, 816; $0, 3, 600", yugabyte_db_oid)
      : Format("$0, 2, 1416", yugabyte_db_oid);
  ASSERT_EQ(result, expected);
}

TEST_F(PgCatalogVersionTest, AnalyzeAllTables) {
  RestartClusterWithInvalMessageEnabled();
  auto conn_yugabyte = ASSERT_RESULT(ConnectToDB(kYugabyteDatabase));
  const auto yugabyte_db_oid = ASSERT_RESULT(GetDatabaseOid(&conn_yugabyte, kYugabyteDatabase));
  ASSERT_OK(conn_yugabyte.Execute("ANALYZE"));
  auto result = ASSERT_RESULT(conn_yugabyte.FetchAllAsString(
      "SELECT db_oid, current_version, length(messages) FROM pg_yb_invalidation_messages"));
  LOG(INFO) << "result:\n" << result;
  string expected = IsTransactionalDdlEnabled()
      ? "$0, 2, 120; $0, 3, 768; $0, 4, 600; $0, 5, 720; "
        "$0, 6, 816; $0, 7, 288; $0, 8, 168; $0, 9, 648; $0, 10, 192; "
        "$0, 11, 192; $0, 12, 216; $0, 13, 528; $0, 14, 96; $0, 15, 216; "
        "$0, 16, 144; $0, 17, 144; $0, 18, 672; $0, 19, 192; $0, 20, 168; "
        "$0, 21, 96; $0, 22, 504; $0, 23, 216; $0, 24, 96; $0, 25, 216; "
        "$0, 26, 360; $0, 27, 192; $0, 28, 120; $0, 29, 192; $0, 30, 72; "
        "$0, 31, 120; $0, 32, 288; $0, 33, 288; $0, 34, 144; $0, 35, 192; "
        "$0, 36, 120; $0, 37, 96; $0, 38, 120; $0, 39, 216; $0, 40, 96; "
        "$0, 41, 48; $0, 42, 240; $0, 43, 168; $0, 44, 120; $0, 45, 120; "
        "$0, 46, 96"
      : "$0, 2, 11184";
  expected = Format(expected, yugabyte_db_oid);
  if (result != expected) {
    LOG(INFO) << ASSERT_RESULT(conn_yugabyte.FetchAllAsString(
        "SELECT db_oid, current_version, messages FROM pg_yb_invalidation_messages"));
  }
  ASSERT_EQ(result, expected);
}

TEST_F(PgCatalogVersionTest, AnalyzeInsideDdlEventTrigger) {
  // Under TSAN the script can outlast the default 10s expiration, purging early versions.
  RestartClusterWithInvalMessageEnabled(
      { "--ysql_yb_invalidation_message_expiration_secs=36000" });
  auto conn_yugabyte = ASSERT_RESULT(ConnectToDB(kYugabyteDatabase));
  const auto yugabyte_db_oid = ASSERT_RESULT(GetDatabaseOid(&conn_yugabyte, kYugabyteDatabase));
  const string query =
        R"#(
CREATE OR REPLACE FUNCTION log_ddl()
  RETURNS event_trigger AS $$
BEGIN
  ANALYZE pg_class, pg_attribute;
END;
$$ LANGUAGE plpgsql;

CREATE EVENT TRIGGER log_ddl_info ON ddl_command_end EXECUTE PROCEDURE log_ddl();

CREATE TABLE testtable (id INT);
ALTER TABLE testtable ADD COLUMN value INT;
        )#";
  // ANALYZE two tables when nested inside another DDL (CREATE TABLE and ALTER TABLE),
  // PG does not generate a transaction for ANALYZE that commits separately. In this
  // case ANALYZE is executed inside a trigger when the outer DDL execution is active.
  // All of the invalidation messages generated by ANALYZE are simply included into
  // that of the outer DDL. The 4 versions are:
  // 2: CREATE OR REPLACE FUNCTION
  // 3: CREATE EVENT TRIGGER
  // 4: CREATE TABLE -- increments because of the embedded ANALYZE
  // 5: ALTER TABLE
  ASSERT_OK(conn_yugabyte.Execute(query));
  auto result = ASSERT_RESULT(conn_yugabyte.FetchAllAsString(
      "SELECT db_oid, current_version, length(messages) FROM pg_yb_invalidation_messages"));
  const string expected = IsTransactionalDdlEnabled()
      ? Format("$0, 2, 4392", yugabyte_db_oid)
      : Format("$0, 2, 72; $0, 3, 96; $0, 4, 2520; $0, 5, 1776", yugabyte_db_oid);
  LOG(INFO) << "result:\n" << result;
  ASSERT_EQ(result, expected);
}

// This test verifies that for a set of common DDLs generate stable invalidation messages.
// If the test fails due to fingerprint change that indicates one or more DDL has generated
// a different list of invalidation messages and we need to examine that to decide whether
// we should increment yb_version of one or more types of SharedInvalidationMessage.
TEST_F(PgCatalogVersionTest, InvalMessageSampleDDLs) {
  // Disable auto analyze to prevent unexpected invalidation messages.
  RestartClusterWithInvalMessageEnabled(
      { "--ysql_enable_auto_analyze=false",
        "--ysql_yb_invalidation_message_expiration_secs=36000" });
  const string sample_ddl_script =
        R"#(
SET yb_test_inval_message_portability = true;
SET log_min_messages = DEBUG1;
CREATE TABLE my_first_table (
    first_column text,
    second_column integer
);
CREATE TABLE products (
    product_no integer,
    name text,
    price numeric
);
DROP TABLE my_first_table;
DROP TABLE products;
CREATE TABLE products (
    product_no integer PRIMARY KEY,
    name text,
    price numeric
);
CREATE TABLE orders (
    order_id integer PRIMARY KEY,
    product_no integer REFERENCES products (product_no),
    quantity integer
);
CREATE TABLE tenants (
    tenant_id integer PRIMARY KEY
);
CREATE TABLE users (
    tenant_id integer REFERENCES tenants ON DELETE CASCADE,
    user_id integer NOT NULL,
    PRIMARY KEY (tenant_id, user_id)
);
CREATE TABLE posts (
    tenant_id integer REFERENCES tenants ON DELETE CASCADE,
    post_id integer NOT NULL,
    author_id integer,
    PRIMARY KEY (tenant_id, post_id),
    FOREIGN KEY (tenant_id, author_id) REFERENCES users ON DELETE SET NULL (author_id)
);
ALTER TABLE products ADD COLUMN description text CHECK (description <> '');
ALTER TABLE products DROP COLUMN description;
ALTER TABLE products ADD CHECK (name <> '');
ALTER TABLE posts ALTER COLUMN author_id SET NOT NULL;
ALTER TABLE products ADD CONSTRAINT some_name UNIQUE (product_no);
ALTER TABLE products DROP CONSTRAINT some_name;
ALTER TABLE posts ALTER COLUMN author_id DROP NOT NULL;
ALTER TABLE products ALTER COLUMN price SET DEFAULT 7.77;
ALTER TABLE products ALTER COLUMN price DROP DEFAULT;
ALTER TABLE products ALTER COLUMN price TYPE numeric(10,2);
ALTER TABLE products RENAME COLUMN product_no TO product_number;
ALTER TABLE products RENAME TO items;

-- row security example
-- Simple passwd-file based example
CREATE TABLE passwd (
  user_name             text UNIQUE NOT NULL,
  pwhash                text,
  uid                   int  PRIMARY KEY,
  gid                   int  NOT NULL,
  real_name             text NOT NULL,
  home_phone            text,
  extra_info            text,
  home_dir              text NOT NULL,
  shell                 text NOT NULL
);

CREATE ROLE admin;  -- Administrator
CREATE ROLE bob;    -- Normal user
CREATE ROLE alice;  -- Normal user

-- Populate the table
INSERT INTO passwd VALUES
  ('admin','xxx',0,0,'Admin','111-222-3333',null,'/root','/bin/dash');
INSERT INTO passwd VALUES
  ('bob','xxx',1,1,'Bob','123-456-7890',null,'/home/bob','/bin/zsh');
INSERT INTO passwd VALUES
  ('alice','xxx',2,1,'Alice','098-765-4321',null,'/home/alice','/bin/zsh');

-- Be sure to enable row level security on the table
ALTER TABLE passwd ENABLE ROW LEVEL SECURITY;

-- Create policies
-- Administrator can see all rows and add any rows
CREATE POLICY admin_all ON passwd TO admin USING (true) WITH CHECK (true);
-- Normal users can view all rows
CREATE POLICY all_view ON passwd FOR SELECT USING (true);
-- Normal users can update their own records, but
-- limit which shells a normal user is allowed to set
CREATE POLICY user_mod ON passwd FOR UPDATE
  USING (current_user = user_name)
  WITH CHECK (
    current_user = user_name AND
    shell IN ('/bin/bash','/bin/sh','/bin/dash','/bin/zsh','/bin/tcsh')
  );

-- Allow admin all normal rights
GRANT SELECT, INSERT, UPDATE, DELETE ON passwd TO admin;
-- Users only get select access on public columns
GRANT SELECT
  (user_name, uid, gid, real_name, home_phone, extra_info, home_dir, shell)
  ON passwd TO public;
-- Allow users to update certain columns
GRANT UPDATE
  (pwhash, real_name, home_phone, extra_info, shell)
  ON passwd TO public;

CREATE SCHEMA hollywood;
CREATE TABLE hollywood.films (title text, release date, awards text[]);
CREATE VIEW hollywood.winners AS
    SELECT title, release FROM hollywood.films WHERE awards IS NOT NULL;
DROP SCHEMA hollywood CASCADE;

-- Create a partitioned hierarchy of LIST, RANGE and HASH.
CREATE TABLE root_list_parent (list_part_key char, hash_part_key int, range_part_key int)
  PARTITION BY LIST(list_part_key);
CREATE TABLE hash_parent PARTITION OF root_list_parent FOR VALUES in ('a', 'b')
  PARTITION BY HASH (hash_part_key);
CREATE TABLE range_parent PARTITION OF hash_parent FOR VALUES WITH (modulus 1, remainder 0)
  PARTITION BY RANGE (range_part_key);
CREATE TABLE child_partition PARTITION OF range_parent FOR VALUES FROM (1) TO (5);

-- Add a column to the parent table, verify that selecting data still works.
ALTER TABLE root_list_parent ADD COLUMN foo VARCHAR(2);

-- Alter column type at the parent table.
ALTER TABLE root_list_parent ALTER COLUMN foo TYPE VARCHAR(3);

-- Drop a column from the parent table, verify that selecting data still works.
ALTER TABLE root_list_parent DROP COLUMN foo;

-- Retry adding a column after error.
ALTER TABLE root_list_parent ADD COLUMN foo text not null DEFAULT 'abc'; -- passes

-- Rename a column belonging to the parent table.
ALTER TABLE root_list_parent RENAME COLUMN list_part_key TO list_part_key_renamed;
TRUNCATE root_list_parent;

-- Add constraint to the parent table, verify that it reflects on the child partition.
ALTER TABLE root_list_parent ADD CONSTRAINT constraint_test UNIQUE
  (list_part_key_renamed, hash_part_key, range_part_key, foo);

-- Remove constraint from the parent table, verify that it reflects on the child partition.
ALTER TABLE root_list_parent DROP CONSTRAINT constraint_test;

CREATE USER test_user;
CREATE DATABASE sqlcrossdb_0;
\c sqlcrossdb_0
SET yb_test_inval_message_portability = true;
SET log_min_messages = DEBUG1;
GRANT ALL ON SCHEMA public TO test_user;
SET SESSION AUTHORIZATION test_user;
CREATE TABLE IF NOT EXISTS tb_0 (k varchar PRIMARY KEY, v1 VARCHAR, v2 integer, v3 money, v4 JSONB,
v5 TIMESTAMP, v6 bool, v7 DATE, v8 TIME, v9 VARCHAR, v10 integer, v11 money, v12 JSONB, v13
TIMESTAMP, v14 bool, v15 DATE, v16 TIME, v17 VARCHAR, v18 integer, v19 money, v20 JSONB, v21
TIMESTAMP, v22 bool, v23 DATE, v24 TIME, v25 VARCHAR, v26 integer, v27 money, v28 JSONB, v29
TIMESTAMP, v30 bool);
CREATE MATERIALIZED VIEW mv2 as SELECT k from tb_0 limit 10000;
REFRESH MATERIALIZED VIEW mv2;
DROP MATERIALIZED VIEW mv2;
CREATE VIEW view2_tb_0 AS SELECT k from tb_0;
DROP VIEW view2_tb_0;
CREATE TABLE tempTable2 AS SELECT * FROM tb_0 limit 1000000;
CREATE INDEX idx2 ON tempTable2(k);
ALTER TABLE tb_0 ADD newColumn4 TEXT DEFAULT 'dummyString';
ALTER TABLE tempTable2 ADD newColumn2 TEXT DEFAULT 'dummyString';
TRUNCATE table tb_0 cascade;
DROP INDEX idx2;
DROP TABLE tempTable2;
        )#";

  auto ts_index = static_cast<int>(RandomUniformInt(0UL, cluster_->num_tablet_servers() - 1));
  auto hostport = cluster_->ysql_hostport(ts_index);
  // ysqlsh does not retry its connect, so it can still see "the database system is starting up".
  // Connect once with retries first.
  ASSERT_RESULT(ConnectToTsForDB(*cluster_->tablet_server(ts_index), "postgres"));
  YsqlshRunner ysqlsh_runner = CHECK_RESULT(YsqlshRunner::GetYsqlshRunner(hostport));
  auto output = CHECK_RESULT(ysqlsh_runner.ExecuteSqlScript(
      sample_ddl_script, "sample_ddl" /* tmp_file_prefix */,
      "postgres" /* connect_as_user */,
      "postgres" /* connect_to_database */));
  LOG(INFO) << "output: " << output;
  auto query = "SELECT current_version, encode(messages, 'hex') "
               "FROM pg_yb_invalidation_messages"s;
  auto conn = ASSERT_RESULT(Connect());
  auto result = ASSERT_RESULT(conn.FetchAllAsString(query));
  auto fingerprint = HashUtil::MurmurHash2_64(result.data(), result.size(), 0 /* seed */);
  LOG(INFO) << "result.size(): " << result.size();
  LOG(INFO) << "fingerprint: " << fingerprint;
  // Concurrent CREATE INDEX produces one extra invalidation message with object locking
  // (post-backfill WaitForBackendsCatalogVersion). Object locking is off by default in debug
  // builds (fastdebug, ASAN, TSAN), so they check the second pair of values.
  if (IsObjectLockingEnabled()) {
    ASSERT_EQ(result.size(), 84371U);
    ASSERT_EQ(fingerprint, 2847386067960096240UL);
  } else {
    ASSERT_EQ(result.size(), 84317U);
    ASSERT_EQ(fingerprint, 15160001237822712471UL);
  }
}

// Regression test for https://github.com/yugabyte/yugabyte-db/issues/31431.
// The user-visible flag --ysql_yb_invalidation_message_expiration_secs (and
// the matching GUC) must be transparently floored at ~10 *
// --heartbeat_interval_ms so that deployments that increase the heartbeat
// interval (for example multi-region clusters) do not purge invalidation
// messages before TServers ever heartbeat.
//
// The test uses a long heartbeat (5s) and a tiny configured expiration (1s).
// The first DDL inserts an invalidation message; we then sleep for longer
// than the configured expiration but well below the heartbeat-derived floor
// (10 * 5s = 50s). Without the fix the second DDL's "delete from
// pg_yb_invalidation_messages where message_time < now - expiration_sec"
// would purge the first DDL's row. With the fix the effective expiration is
// floored to ~50s and the row survives.
TEST_F(PgCatalogVersionTest, InvalMessageExpirationFlooredByHeartbeat) {
  constexpr int kHeartbeatIntervalMs = 5000;
  constexpr int kExpirationSecs = 1;
  const string heartbeat_flag =
      Format("--heartbeat_interval_ms=$0", kHeartbeatIntervalMs);
  cluster_->Shutdown();
  for (size_t i = 0; i != cluster_->num_masters(); ++i) {
    cluster_->master(i)->mutable_flags()->push_back(
        "--ysql_yb_enable_invalidation_messages=true");
    cluster_->master(i)->mutable_flags()->push_back("--log_ysql_catalog_versions=true");
    cluster_->master(i)->mutable_flags()->push_back(heartbeat_flag);
  }
  for (size_t i = 0; i != cluster_->num_tablet_servers(); ++i) {
    cluster_->tablet_server(i)->mutable_flags()->push_back(
        "--ysql_yb_enable_invalidation_messages=true");
    cluster_->tablet_server(i)->mutable_flags()->push_back("--log_ysql_catalog_versions=true");
    cluster_->tablet_server(i)->mutable_flags()->push_back(heartbeat_flag);
    cluster_->tablet_server(i)->mutable_flags()->push_back(
        Format("--ysql_yb_invalidation_message_expiration_secs=$0", kExpirationSecs));
    cluster_->tablet_server(i)->mutable_flags()->push_back(
        "--ysql_enable_auto_analyze=false");
  }
  ASSERT_OK(cluster_->Restart());

  auto conn = ASSERT_RESULT(ConnectToDB(kYugabyteDatabase));
  const auto yugabyte_db_oid = ASSERT_RESULT(GetDatabaseOid(&conn, kYugabyteDatabase));

  ASSERT_OK(conn.Execute("CREATE TABLE inval_floor_test_a (k INT)"));
  // Capture the catalog version produced by the first DDL so we can look up
  // its invalidation message row directly.
  const auto first_version = ASSERT_RESULT(conn.FetchRow<PGUint64>(
      Format("SELECT current_version FROM pg_yb_catalog_version "
             "WHERE db_oid = $0",
             yugabyte_db_oid)));

  // Sleep longer than --ysql_yb_invalidation_message_expiration_secs but well
  // under the heartbeat-derived floor of 10 * 5s = 50s.
  SleepFor(1s * (kExpirationSecs + 4));

  ASSERT_OK(conn.Execute("CREATE TABLE inval_floor_test_b (k INT)"));

  // The second DDL would have purged the first DDL's invalidation message
  // without the fix because more than kExpirationSecs has elapsed. With the
  // fix the row is preserved.
  const auto first_message_present = ASSERT_RESULT(conn.FetchRow<PGUint64>(
      Format("SELECT count(*) FROM pg_yb_invalidation_messages "
             "WHERE db_oid = $0 AND current_version = $1",
             yugabyte_db_oid, first_version)));
  ASSERT_EQ(first_message_present, 1);
}

TEST_F(PgCatalogVersionTest, InvalMessageAlterTableRefreshTest) {
  RestartClusterWithInvalMessageEnabled();
  auto conn1 = ASSERT_RESULT(EnableCacheEventLog(Connect()));
  auto conn2 = ASSERT_RESULT(EnableCacheEventLog(Connect(true /* simple_query_protocol */)));
  ASSERT_OK(conn1.Execute("SET log_min_messages = DEBUG1"));
  ASSERT_OK(conn2.Execute("SET log_min_messages = DEBUG1"));
  ASSERT_OK(conn1.Execute("CREATE TABLE foo(id INT PRIMARY KEY)"));
  auto query = "SELECT id FROM foo"s;
  auto result = ASSERT_RESULT(conn2.FetchAllAsString(query));
  for (int i = 0; i < 10; i++) {
    ASSERT_OK(conn1.ExecuteFormat("ALTER TABLE foo ADD COLUMN val$0 TEXT", i));
    // Immediately execute the query on conn2 so that we can have
    // "schema version mismatch". Verify that we still do incremental catalog
    // cache refresh in error handling code path.
    result = ASSERT_RESULT(conn2.FetchAllAsString(query));
  }
  // Verify that the incremental catalog cache refresh happened on conn2.
  VerifyCatCacheRefreshMetricsHelper(0 /* num_full_refreshes */, 11 /* num_delta_refreshes */);
}

TEST_F(PgCatalogVersionTest, InvalMessageLocalCatalogVersion) {
  RestartClusterWithInvalMessageEnabled({ "--ysql_enable_auto_analyze=false" });
  InvalMessageLocalCatalogVersionHelper();
}

TEST_F(PgCatalogVersionTest, InvalMessageGarbageCollection) {
  RestartClusterWithInvalMessageEnabled(
      { "--check_lagging_catalog_versions_interval_secs=5",
        "--min_invalidation_message_retention_time_secs=1",
        "--ysql_enable_auto_analyze=false" });
  InvalMessageLocalCatalogVersionHelper();
}

class PgCatalogVersionHasCatalogWriteTest
    : public PgCatalogVersionTest,
      public ::testing::WithParamInterface<bool> {
};

INSTANTIATE_TEST_CASE_P(PgCatalogVersionHasCatalogWriteTest,
                        PgCatalogVersionHasCatalogWriteTest,
                        ::testing::Values(false, true));

TEST_P(PgCatalogVersionHasCatalogWriteTest, WriteUserTableInsideDdlEventTrigger) {
  const bool enable_inval_messages = GetParam();
  enable_inval_messages ? RestartClusterWithInvalMessageEnabled()
                        : RestartClusterWithInvalMessageDisabled();
  auto conn_yugabyte = ASSERT_RESULT(ConnectToDB(kYugabyteDatabase));
  const string query =
        R"#(
-- Create a table to store DDL history
-- this DDL does not increment catalog version
CREATE TABLE ddl_history (
    id SERIAL PRIMARY KEY,
    ddl_date TIMESTAMP WITH TIME ZONE,
    ddl_tag TEXT,
    object_name TEXT
);

-- Create the log_ddl function (example)
-- this DDL does not increment catalog version
CREATE FUNCTION log_ddl()
RETURNS event_trigger AS $$
DECLARE
    obj record;
BEGIN
    obj := pg_event_trigger_ddl_commands();
    INSERT INTO ddl_history (ddl_date, ddl_tag, object_name)
    VALUES (statement_timestamp(), tg_tag, obj.object_identity);
END;
$$ LANGUAGE plpgsql;

-- Create an event trigger to execute log_ddl on DDL events
-- this DDL does increment catalog version by 1
CREATE EVENT TRIGGER ddl_event_log
ON ddl_command_end
EXECUTE PROCEDURE log_ddl();
        )#";
  ASSERT_OK(conn_yugabyte.Execute(query));
  ASSERT_OK(conn_yugabyte.Execute("SET log_min_messages = DEBUG1"));
  // The first GRANT statement even though could have been a no-op, it writes
  // to pg_attribute table and updated a NULL value to {yugabyte=r/postgres}.
  // So it indeed has written a catalog table. That's why the catalog version
  // is incremented by 1, from 2 to 3.
  ASSERT_OK(conn_yugabyte.Execute(
      "GRANT SELECT (rolname, rolsuper) ON pg_authid TO CURRENT_USER"));
  auto v = ASSERT_RESULT(GetCatalogVersion(&conn_yugabyte));
  uint64_t expected_catalog_version = IsTransactionalDdlEnabled() ? 3 : 5;
  ASSERT_EQ(v, expected_catalog_version);
  // The next GRANT statement is a no-op because it is identical to the first GRANT.
  // However we used to increment the catalog version because of the INSERT inside
  // function log_ddl() which is executed as part of the GRANT statement so the GRANT
  // was detected to have made writes. This test ensures that we are now able to more
  // acurately detect that the GRANT statement has not made any catalog table writes.
  // Therefore the sys catalog has not changed and we do not need to increment the
  // catalog version.
  ASSERT_OK(conn_yugabyte.Execute(
      "GRANT SELECT (rolname, rolsuper) ON pg_authid TO CURRENT_USER"));
  v = ASSERT_RESULT(GetCatalogVersion(&conn_yugabyte));
  ASSERT_EQ(v, expected_catalog_version);
}

// We have made a special case to allow expression pushdown for table pg_yb_catalog_version
// in order to ensure continued support of cross-database concurrent DDLs. Without expression
// pushdown PG would read all the rows of pg_yb_catalog_version in order to check for not null
// constraint on column current_version and column last_breaking_version. Reading all the rows
// defeats concurrent cross-database DDLs which would otherwise operate on different rows without
// conflicts. This test verifies our pushdown special case does not incorrectly allow a null
// value gets inserted into the table pg_yb_catalog_version.
TEST_F(PgCatalogVersionTest, NotNullConstraint) {
  const string query =
        R"#(
CREATE OR REPLACE FUNCTION foo(amount INT) RETURNS VOID AS
$$
  UPDATE pg_yb_catalog_version SET current_version = current_version + amount WHERE db_oid = 1;
$$ LANGUAGE SQL;
SET enable_seqscan = off;
SET yb_non_ddl_txn_for_sys_tables_allowed=1;
        )#";
  auto conn = ASSERT_RESULT(ConnectToDB(kYugabyteDatabase));
  ASSERT_OK(conn.Execute(query));
  auto status = conn.Execute("SELECT foo(null)");
  ASSERT_TRUE(status.IsNetworkError()) << status;
  ASSERT_STR_CONTAINS(status.ToString(), "null value in column \"current_version\" of relation "
                                         "\"pg_yb_catalog_version\" violates not-null constraint");
  auto expected = "1, 1, 1"s;
  auto result = ASSERT_RESULT(conn.FetchAllAsString(
      "SELECT * FROM pg_yb_catalog_version WHERE db_oid = 1"));
  ASSERT_EQ(expected, result);
}

// Test YSQL upgrade where we can directly write to catalog tables using DML
// statements under the GUC yb_non_ddl_txn_for_sys_tables_allowed=1. These
// DML statements do generate invalidation messages. We make the COMMIT statement
// in a YSQL migrate script to be a DDL so that we can capture the messages
// generated by these DML statements.
TEST_F(PgCatalogVersionTest, InvalMessageYsqlUpgradeCommit1) {
  RestartClusterWithInvalMessageEnabled();
  auto conn_yugabyte = ASSERT_RESULT(Connect());
  ASSERT_OK(conn_yugabyte.Execute("SET log_min_messages = DEBUG1"));
  // Use snapshot isolation mode during YSQL upgrade. This is needed as a simple work
  // around so that we do not start subtransactions during YSQL upgrade. Otherwise the
  // COMMIT will only capture the invalidation messages generated by the last DML statement
  // preceding the COMMIT statement.
  ASSERT_OK(conn_yugabyte.Execute("SET DEFAULT_TRANSACTION_ISOLATION TO \"REPEATABLE READ\""));
  auto v = ASSERT_RESULT(GetCatalogVersion(&conn_yugabyte));
  ASSERT_EQ(v, 1);
  string migrate_sql = "SET yb_non_ddl_txn_for_sys_tables_allowed=1;\n";
  // We directly make an update to pg_class that will generate 1 invalidation message.
  // Write for a random number of times, and verify we have captured the same number
  // of messages by the COMMIT statement.
  const auto inval_message_count = RandomUniformInt(1, 100);
  LOG(INFO) << "inval_message_count: " << inval_message_count;
  for (int i = 0; i < inval_message_count; ++i) {
    // The nested BEGIN; does not have any effect other than causing a warning messages
    // WARNING:  there is already a transaction in progress
    // However if we allow YSQL upgrade to run in read committed isolation, then
    // each statement will start a subtransaction which prevents the final COMMIT
    // statement to catpure all the invalidation messages. For now we disallow YSQL
    // upgrade to run in read committed isolation to avoid that.
    migrate_sql += "BEGIN;\nUPDATE pg_class SET relam = 2 WHERE oid = 8010;\n";
  }
  migrate_sql += "COMMIT;\n";
  ASSERT_OK(conn_yugabyte.Execute("SET ysql_upgrade_mode TO true"));
  ASSERT_OK(conn_yugabyte.Execute(migrate_sql));
  // The migrate sql is run under YSQL upgrade mode. Therefore the COMMIT is
  // considered as a DDL and causes catalog version to increment.
  v = ASSERT_RESULT(GetCatalogVersion(&conn_yugabyte));
  ASSERT_EQ(v, 2);
  const auto count = ASSERT_RESULT(conn_yugabyte.FetchRow<PGUint64>(
      "SELECT COUNT(*) FROM pg_yb_invalidation_messages"));
  ASSERT_EQ(count, 1);
  auto query = "SELECT encode(messages, 'hex') FROM pg_yb_invalidation_messages "
               "WHERE current_version=$0"s;
  auto result2 = ASSERT_RESULT(conn_yugabyte.FetchAllAsString(Format(query, 2)));
  // Each invalidation messages is 24 bytes, in hex is 48 bytes.
  ASSERT_EQ(result2.size(), inval_message_count * 48U);
  // Make sure we only have simple usage of COMMIT in a migration script. PG allows
  // COMMIT inside a an anonymous code block, in YSQL upgrade we do not allow.
  migrate_sql =
        R"#(
DO $$
BEGIN
    UPDATE pg_class SET relam = 2 WHERE oid = 8010;
    COMMIT;
END$$;
        )#";
  auto status = conn_yugabyte.Execute(migrate_sql);
  ASSERT_TRUE(status.IsNetworkError()) << status;
  ASSERT_STR_CONTAINS(status.ToString(), "invalid transaction termination");
  ASSERT_OK(conn_yugabyte.Execute("ROLLBACK"));
  // PG also allows COMMIT inside a procedure that is invoked via CALL statement.
  // In YSQL upgrade we do not allow.
  migrate_sql =
        R"#(
CREATE OR REPLACE PROCEDURE myproc() AS
$$
BEGIN
    UPDATE pg_class SET relam = 2 WHERE oid = 8010;
    COMMIT;
END $$ LANGUAGE 'plpgsql';
CALL myproc();
        )#";
  status = conn_yugabyte.Execute(migrate_sql);
  ASSERT_TRUE(status.IsNetworkError()) << status;
  ASSERT_STR_CONTAINS(status.ToString(), "invalid transaction termination");
}

TEST_F(PgCatalogVersionTest, InvalMessageYsqlUpgradeCommit2) {
  RestartClusterWithInvalMessageEnabled();
  // Prepare the test setup by reverting
  // V75__26335__pg_set_relation_stats.sql
  auto conn_yugabyte = ASSERT_RESULT(Connect());
  ASSERT_OK(conn_yugabyte.Execute("SET log_min_messages = DEBUG1"));
  ASSERT_OK(conn_yugabyte.Execute("SET DEFAULT_TRANSACTION_ISOLATION TO \"REPEATABLE READ\""));
  auto v = ASSERT_RESULT(GetCatalogVersion(&conn_yugabyte));
  ASSERT_EQ(v, 1);
  const string setup_sql =
        R"#(
BEGIN;
SET LOCAL yb_non_ddl_txn_for_sys_tables_allowed TO true;
DELETE FROM pg_catalog.pg_proc WHERE oid in (8091, 8092, 8093, 8094);
DELETE FROM pg_catalog.pg_description WHERE objoid in (8091, 8092, 8093, 8094)
    AND classoid = 1255 AND objsubid = 0;
COMMIT;
        )#";
  ASSERT_OK(conn_yugabyte.Execute(setup_sql));
  // The setup sql is not run under YSQL upgrade mode. Therefore its COMMIT is
  // considered as a DML and does not cause catalog version to increment.
  v = ASSERT_RESULT(GetCatalogVersion(&conn_yugabyte));
  ASSERT_EQ(v, 1);

  // Now run the migrate sql under YSQL upgrade mode:
  // V75__26335__pg_set_relation_stats.sql
  const string migrate_sql =
    ReadMigrationFile("V75__26335__pg_set_relation_stats.sql");
  ASSERT_OK(conn_yugabyte.Execute("SET ysql_upgrade_mode TO true"));
  ASSERT_OK(conn_yugabyte.Execute(migrate_sql));
  // The migrate sql is run under YSQL upgrade mode. Therefore each COMMIT is
  // considered as a DDL and causes catalog version to increment.
  v = ASSERT_RESULT(GetCatalogVersion(&conn_yugabyte));
  ASSERT_EQ(v, 5);
  const auto count = ASSERT_RESULT(conn_yugabyte.FetchRow<PGUint64>(
      "SELECT COUNT(*) FROM pg_yb_invalidation_messages"));
  ASSERT_EQ(count, 4);
  auto query = "SELECT encode(messages, 'hex') FROM pg_yb_invalidation_messages "
              "WHERE current_version=$0"s;

  // version 2 messages.
  auto result2 = ASSERT_RESULT(conn_yugabyte.FetchAllAsString(Format(query, 2)));
  ASSERT_EQ(result2.size(), 48U);

  // version 3 messages.
  auto result3 = ASSERT_RESULT(conn_yugabyte.FetchAllAsString(Format(query, 3)));
  ASSERT_EQ(result3.size(), 144U);

  // version 4 messages.
  auto result4 = ASSERT_RESULT(conn_yugabyte.FetchAllAsString(Format(query, 4)));
  ASSERT_EQ(result4.size(), 48U);

  // version 5 messages.
  auto result5 = ASSERT_RESULT(conn_yugabyte.FetchAllAsString(Format(query, 5)));
  ASSERT_EQ(result5.size(), 144U);
}

TEST_F(PgCatalogVersionTest, InvalMessageYsqlUpgradeCommit3) {
  RestartClusterWithInvalMessageEnabled();
  auto conn_yugabyte = ASSERT_RESULT(Connect());
  ASSERT_OK(conn_yugabyte.Execute("SET log_min_messages = DEBUG1"));
  ASSERT_OK(conn_yugabyte.Execute("SET DEFAULT_TRANSACTION_ISOLATION TO \"REPEATABLE READ\""));
  auto v = ASSERT_RESULT(GetCatalogVersion(&conn_yugabyte));
  ASSERT_EQ(v, 1);

  ASSERT_OK(conn_yugabyte.Execute("SET ysql_upgrade_mode TO true"));
  // V77 predates global views and does DROP VIEW pg_catalog.yb_terminated_queries.
  // On a fresh cluster the global view wrapper
  // yb_terminated_queries_with_server_uuid (created at initdb) depends on that
  // view and would block the DROP. Drop the wrapper first to mimic the
  // pre-global-views state the migration was written for. This standalone DDL
  // bumps the catalog version from 1 to 2 in both transactional and
  // non-transactional DDL modes (a lone autocommit statement is its own version)
  ASSERT_OK(conn_yugabyte.Execute(
      "DROP VIEW pg_catalog.yb_terminated_queries_with_server_uuid CASCADE"));

  // Now run the migrate sql under YSQL upgrade mode.
  // V77__26590__query_id_yb_terminated_queries_view.sql
  const string migrate_sql =
    ReadMigrationFile("V77__26590__query_id_yb_terminated_queries_view.sql");
  ASSERT_OK(conn_yugabyte.Execute(migrate_sql));
  // The dropped wrapper above occupies version 2. The migrate sql then runs
  // under YSQL upgrade mode; its COMMITs are DDLs. The first COMMIT increments
  // the version from 2 to 3.
  //
  // For the second transaction block:
  // If Transactional DDL is enabled: the COMMIT is counted as a DDL and causes
  // catalog version to increment from 3 to 4.
  // Otherwise, the DROP VIEW statement increments from 3 to 4, the next
  // CREATE OR REPLACE VIEW from 4 to 5, and the last COMMIT from 5 to 6 (the
  // call to increment catalog version itself generates one message that is not
  // captured by the call).
  v = ASSERT_RESULT(GetCatalogVersion(&conn_yugabyte));
  ASSERT_EQ(v, IsTransactionalDdlEnabled() ? 4 : 6);
  const auto count = ASSERT_RESULT(conn_yugabyte.FetchRow<PGUint64>(
      "SELECT COUNT(*) FROM pg_yb_invalidation_messages"));
  ASSERT_EQ(count, IsTransactionalDdlEnabled() ? 3 : 5);
  auto query = "SELECT encode(messages, 'hex') FROM pg_yb_invalidation_messages "
               "WHERE current_version=$0"s;

  // version 3 messages.
  auto result3 = ASSERT_RESULT(conn_yugabyte.FetchAllAsString(Format(query, 3)));
  ASSERT_EQ(result3.size(), 144U);

  // version 4 messages.
  auto result4 = ASSERT_RESULT(conn_yugabyte.FetchAllAsString(Format(query, 4)));
  ASSERT_EQ(result4.size(), IsTransactionalDdlEnabled() ? 2544U : 1248U);

  if (!IsTransactionalDdlEnabled()) {
    // version 5 messages.
    auto result5 = ASSERT_RESULT(conn_yugabyte.FetchAllAsString(Format(query, 5)));
    ASSERT_EQ(result5.size(), 1344U);

    // version 6 messages.
    auto result6 = ASSERT_RESULT(conn_yugabyte.FetchAllAsString(Format(query, 6)));
    ASSERT_EQ(result6.size(), 48U);
  }
}

TEST_F(PgCatalogVersionTest, InvalMessageYsqlUpgradeCommit4) {
  RestartClusterWithInvalMessageEnabled();
  // Prepare the test setup by reverting
  // V78__26645__yb_binary_upgrade_set_next_pg_enum_sortorder.sql
  auto conn_yugabyte = ASSERT_RESULT(Connect());
  ASSERT_OK(conn_yugabyte.Execute("SET log_min_messages = DEBUG1"));
  ASSERT_OK(conn_yugabyte.Execute("SET DEFAULT_TRANSACTION_ISOLATION TO \"REPEATABLE READ\""));
  auto v = ASSERT_RESULT(GetCatalogVersion(&conn_yugabyte));
  ASSERT_EQ(v, 1);
  const string setup_sql =
        R"#(
BEGIN;
SET LOCAL yb_non_ddl_txn_for_sys_tables_allowed TO true;
DELETE FROM pg_catalog.pg_proc WHERE oid = 8095;
DELETE FROM pg_catalog.pg_description WHERE objoid = 8095 AND classoid = 1255 AND objsubid = 0;
COMMIT;
        )#";
  ASSERT_OK(conn_yugabyte.Execute(setup_sql));
  // The setup sql is not run under YSQL upgrade mode. Therefore its COMMIT is
  // considered as a DML and does not cause catalog version to increment.
  v = ASSERT_RESULT(GetCatalogVersion(&conn_yugabyte));
  ASSERT_EQ(v, 1);

  // Now run the migrate sql under YSQL upgrade mode:
  // V78__26645__yb_binary_upgrade_set_next_pg_enum_sortorder.sql
  const string migrate_sql =
    ReadMigrationFile("V78__26645__yb_binary_upgrade_set_next_pg_enum_sortorder.sql");
  ASSERT_OK(conn_yugabyte.Execute("SET ysql_upgrade_mode TO true"));
  ASSERT_OK(conn_yugabyte.Execute(migrate_sql));
  // The migrate sql is run under YSQL upgrade mode. Therefore its COMMIT is
  // considered as a DDL and causes catalog version to increment.
  v = ASSERT_RESULT(GetCatalogVersion(&conn_yugabyte));
  ASSERT_EQ(v, 2);
  auto query = "SELECT encode(messages, 'hex') FROM pg_yb_invalidation_messages"s;
  auto result = ASSERT_RESULT(conn_yugabyte.FetchAllAsString(query));
  // The migrate script has generated 3 messages:
  // 1 SharedInvalCatcacheMsg for PROCNAMEARGSNSP
  // 1 SharedInvalCatcacheMsg for PROCOID
  // 1 SharedInvalSnapshotMsg for pg_description
  // each messages is 24 raw bytes and 48 bytes in 'hex' (48 * 3 = 144).
  ASSERT_EQ(result.size(), 144U);
}

// https://github.com/yugabyte/yugabyte-db/issues/27170
TEST_F(PgCatalogVersionTest, InvalMessageDuplicateVersion) {
  RestartClusterWithInvalMessageEnabled(
      { "--check_lagging_catalog_versions_interval_secs=1" });
  // Make two connections on two different nodes.
  pg_ts = cluster_->tablet_server(0);
  auto conn1 = ASSERT_RESULT(Connect());
  pg_ts = cluster_->tablet_server(1);
  auto conn2 = ASSERT_RESULT(Connect());
  // Let two concurrent DDLs operate on two tables to avoid any concurrent DDL related
  // errors to interfere and prevent the case that we are trying to contrive.
  ASSERT_OK(conn1.Execute("CREATE TABLE foo(id INT)"));
  ASSERT_OK(conn1.Execute("CREATE TABLE bar(id INT)"));
  ASSERT_OK(conn1.Execute("SET yb_test_delay_set_local_tserver_inval_message_ms = 3000"));
  TestThreadHolder thread_holder;
  auto ddl1 = "ALTER TABLE foo ADD COLUMN val TEXT"s;
  auto ddl2 = "ALTER TABLE bar ADD COLUMN val TEXT"s;
  thread_holder.AddThreadFunctor([&conn2, &ddl2] {
    // Delay 1s so that conn1's ddl1 is executed first.
    SleepFor(1s);
    // Statement ddl2 leads to version 3.
    ASSERT_OK(conn2.Execute(ddl2));
  });

  // Execute ddl1 on conn1 that increments the catalog version. The 3-second delay caused by
  // SET yb_test_delay_set_local_tserver_inval_message_ms = 3000 will be long enough for ddl2
  // on conn2 to complete, and heartbeat should happen to propagate the new version of ddl1
  // and the new version of ddl2 to the local tserver.
  // Statement ddl1 leads to version 2.
  ASSERT_OK(conn1.Execute(ddl1));

  // This wait is needed to reproduce the bug 27170 so that we don't jump to the next
  // query right away which will trigger calling TabletServer::GetTserverCatalogMessageLists
  // that also detects the duplication of version 2, causing tserver to FATAL differently
  // from what we expect to see as in GHI 27170.
  SleepFor(5s);

  // In pg_yb_invalidation_messages we should see two rows for DB yugabyte: version 2 and
  // version 3 because version 2 has not expired yet when version 3 was inserted.
  const auto count = ASSERT_RESULT(conn2.FetchRow<PGUint64>(
      "SELECT COUNT(*) FROM pg_yb_invalidation_messages"));
  ASSERT_EQ(count, 4);
  thread_holder.Stop();
}

// This test verifies that CREATE FUNCTION bumps the catalog version.
// It does so by checking that a function defined on anyenum is not shadowed by a later
// function defined on a specific enum type.
TEST_F(PgCatalogVersionTest, CreateFunction) {
  auto conn1 = ASSERT_RESULT(ConnectToDB(kYugabyteDatabase));
  auto conn2 = ASSERT_RESULT(ConnectToDB(kYugabyteDatabase));

  // Connection 1: Create enum type and a function on anyenum
  ASSERT_OK(conn1.Execute("CREATE TYPE rainbow AS ENUM ('red','orange','yellow')"));
  ASSERT_OK(conn1.Execute(R"(
    CREATE FUNCTION echo_me(v anyenum)
    RETURNS text
    LANGUAGE sql
    IMMUTABLE
    AS $$ SELECT 'omg' $$;
  )"));

  // Connection 2: Call the function with the enum value
  auto result = ASSERT_RESULT(conn2.FetchRow<std::string>("SELECT echo_me('red'::rainbow)"));
  ASSERT_EQ(result, "omg");

  // Connection 1: Create a function specifically for the rainbow enum type
  ASSERT_OK(conn1.Execute(R"(
    CREATE FUNCTION echo_me(v rainbow)
    RETURNS text
    LANGUAGE sql
    IMMUTABLE
    AS $$ SELECT 'dom' $$;
  )"));

  // Connection 2: Call the function again; should now return 'dom'
  result = ASSERT_RESULT(conn2.FetchRow<std::string>("SELECT echo_me('red'::rainbow)"));
  ASSERT_EQ(result, "dom");
}

// Tests that CREATE RULE increments the catalog version.
TEST_F(PgCatalogVersionTest, CreateRule) {
  auto conn1 = ASSERT_RESULT(ConnectToDB(kYugabyteDatabase));
  auto conn2 = ASSERT_RESULT(ConnectToDB(kYugabyteDatabase));

  ASSERT_OK(conn1.Execute("CREATE TABLE source_table(id int, name text)"));
  ASSERT_OK(conn1.Execute("CREATE TABLE intermediate_table(id int, name text)"));
  ASSERT_OK(conn1.Execute("CREATE TABLE destination_table(id int, name text)"));

  // First backend: rule that forwards some inserts from source_table -> intermediate_table
  ASSERT_OK(conn1.Execute(R"(
      CREATE RULE forward_to_intermediate AS ON INSERT TO source_table
          WHERE NEW.id >= 20 AND NEW.id < 30 DO
      INSERT INTO intermediate_table VALUES (NEW.id, NEW.name);
  )"));

  // Second backend: INSTEAD rule on intermediate_table that forwards to destination_table
  ASSERT_OK(conn2.Execute(R"(
      CREATE RULE redirect_to_destination AS ON INSERT TO intermediate_table
          WHERE NEW.id > 25 DO INSTEAD
      INSERT INTO destination_table VALUES (NEW.id, NEW.name);
  )"));

  // Back on backend 1: insert should ultimately land in destination_table, not intermediate_table
  // Note that conn1 and conn2 are on the same node, so we don't need to wait for the heartbeat
  // to propagate the new version of the rule.
  ASSERT_OK(conn1.Execute("INSERT INTO intermediate_table VALUES (32,'custom entry')"));

  auto intermediate_count =
      ASSERT_RESULT(conn1.FetchRow<PGUint64>("SELECT count(*) FROM intermediate_table"));
  auto destination_count =
      ASSERT_RESULT(conn1.FetchRow<PGUint64>("SELECT count(*) FROM destination_table"));
  ASSERT_EQ(intermediate_count, 0);
  ASSERT_EQ(destination_count, 1);
}

TEST_F(PgCatalogVersionTest, InvalMessageMinimalRetention) {
  RestartClusterWithInvalMessageEnabled(
      { "--check_lagging_catalog_versions_interval_secs=1" });
  auto conn = ASSERT_RESULT(ConnectToDB(kYugabyteDatabase));
  ASSERT_OK(conn.Execute("CREATE TABLE test_table(id int)"));
  TestThreadHolder thread_holder;
  // Use fewer connection-creating threads under sanitizers so the tserver does
  // not accumulate enough PG backend / session state to make daemon shutdown
  // exceed the unit-test wall-clock timeout. "A few" threads is still enough
  // to exercise the race the test targets.
  constexpr int kThreads = RegularBuildVsSanitizers(5, 2);
  // Start a few threads to simulate the situation where we keep creating new connections,
  // and run a query, while the main thread concurrently running DDLs to increment catalog
  // versions. Some of the new connections should see a catalog version V1 during setup,
  // but when they complete the connection setup and are ready to execute the query, a
  // newer catalog version V2 is seen at the shared memory so they will need to refresh
  // catalog cache.
  for (int i = 0; i != kThreads; ++i) {
    thread_holder.AddThreadFunctor([this, &stop = thread_holder.stop_flag()] {
      while (!stop.load(std::memory_order_acquire)) {
        auto new_conn = ASSERT_RESULT(ConnectToDB(kYugabyteDatabase));
        auto result = ASSERT_RESULT(new_conn.FetchAllAsString("SELECT 1"));
        ASSERT_EQ(result, "1");
      }
    });
  }
  CoarseTimePoint start = CoarseMonoClock::Now();
  // The race is timing dependent and may not occur within the minimal duration on TSAN, so keep
  // running DDLs until a delta refresh is seen, up to a limit. ASAN is not extended: longer runs
  // exceed the test timeout (#32059).
  const auto deadline = start + ReleaseVsDebugVsAsanVsTsan(60s, 60s, 20s, 90s);
  auto next_check = start + RegularBuildVsSanitizers(60s, 20s);
  for (;;) {
    ASSERT_OK(conn.Execute("ALTER TABLE test_table ADD COLUMN c2 INT"));
    ASSERT_OK(conn.Execute("ALTER TABLE test_table DROP COLUMN c2"));
    const auto now = CoarseMonoClock::Now();
    if (now >= deadline) {
      break;
    }
    if (now < next_check) {
      continue;
    }
    // Throttled: each metrics fetch is costly under sanitizers and slows the DDL rate.
    if (GetInt64MetricsHelper("CatCacheDeltaRefresh") > 0) {
      break;
    }
    next_check = now + 5s;
  }
  LOG(INFO) << "DDL loop ran for " << MonoDelta(CoarseMonoClock::Now() - start);
  thread_holder.Stop();
  // We expect to see 0 full refreshes, should see some incremental refreshes.
  VerifyCatCacheRefreshMetricsHelper(
      0 /* num_full_refreshes */, 1 /* num_delta_refreshes */,
      std::make_pair(false, true) /* at_least */);
}

// https://github.com/yugabyte/yugabyte-db/issues/27822
TEST_F(PgCatalogVersionTest, InvalMessageWaitOnVersionGap) {
  // Disable auto analyze in this test because it introduce flakiness of metrics.
  RestartClusterWithInvalMessageEnabled(
      { "--heartbeat_interval_ms=10000",
        "--ysql_pg_conf_csv=log_statement=all",
        "--ysql_enable_auto_analyze=false" });
  // Create a test table.
  auto conn = ASSERT_RESULT(ConnectToDB(kYugabyteDatabase));
  ASSERT_OK(conn.Execute("CREATE TABLE test_table(id int)"));
  ASSERT_OK(conn.Execute("INSERT INTO test_table VALUES(1)"));

  // Execute a pair of DDLs to get some initial catalog version/inval messages
  // propagated to all tservers.
  ASSERT_OK(conn.Execute("ANALYZE"));
  ASSERT_OK(conn.Execute("ANALYZE"));
  SleepFor(12s);

  // conn1 connects to node 1
  auto conn1 = ASSERT_RESULT(ConnectToDB(kYugabyteDatabase));
  auto v = ASSERT_RESULT(GetCatalogVersion(&conn1));
  // ANALYZE bumps the catalog version once per non-empty relation it writes stats
  // for. The global views populate three formerly-empty FDW catalogs
  // (pg_foreign_data_wrapper, pg_foreign_server, pg_foreign_table), so each ANALYZE
  // now updates 3 more relations. This test runs ANALYZE twice: +6, so 88 -> 94.
  ASSERT_EQ(v, IsTransactionalDdlEnabled() ? 94 : 4);
  auto result = ASSERT_RESULT(conn1.FetchAllAsString("SELECT id FROM test_table"));
  ASSERT_EQ(result, "1");

  std::atomic<bool> conn2_executed_ddl = false;
  TestThreadHolder thread_holder;
  thread_holder.AddThreadFunctor([this, &conn2_executed_ddl, &stop = thread_holder.stop_flag()] {
    // conn2 connects to node 2
    pg_ts = cluster_->tablet_server(1);
    auto conn2 = ASSERT_RESULT(ConnectToDB(kYugabyteDatabase));
    // Execute a DDL on conn2 to cause catalog version bump to v+1.
    ASSERT_OK(conn2.Execute("ALTER TABLE test_table ADD COLUMN c2 INT"));
    conn2_executed_ddl = true;
    while (!stop.load(std::memory_order_acquire)) { }
  });
  thread_holder.AddThreadFunctor([this, &conn2_executed_ddl, &stop = thread_holder.stop_flag()] {
    // Ensure conn3 sees catalog version v+1.
    while (!conn2_executed_ddl.load(std::memory_order_acquire)) {}

    // Start conn3 connects to node 1 before the new catalog version v+1 has propagated to node 1.
    pg_ts = cluster_->tablet_server(0);
    auto conn3 = ASSERT_RESULT(ConnectToDB(kYugabyteDatabase));
    // Execute a DDL on conn3 to cause catalog version bump again to new catalog version v+2.
    // This DDL should not set version v+2 in tserver at node 1 because tserver 1 has
    // only seen catalog version 1, the missing version v+1 is yet to propagate to tserver 1
    // via heartbeat response. Setting new catalog version v+2 on tserver 1 would have cause
    // a gap between version 1 and version v+2, which can lead to the next query on conn1
    // to trigger a full catalog cache refresh because it would need catalog versions v+1 and
    // v+2 and their invalidation messages in order to do incremental catalog cache refresh.
    // After fixing GHI 27822, the DDL on conn3 will not set catalog version v+2 in tserver 1,
    // instead it waits for version v+2 to propagate to tserver 1.

    // Let the next query on conn1 starts first.
    SleepFor(100ms);

    ASSERT_OK(conn3.Execute("ALTER TABLE test_table DROP COLUMN c2"));
    while (!stop.load(std::memory_order_acquire)) { }
  });

  // Ensure conn1 sees new table schema.
  while (!conn2_executed_ddl.load(std::memory_order_acquire)) {}

  // Execute query on conn1 again.
  result = ASSERT_RESULT(conn1.FetchAllAsString("SELECT id FROM test_table"));
  ASSERT_EQ(result, "1");
  thread_holder.Stop();

  // Verify that the incremental catalog cache refresh happened on conn3.
  // Before the fix of GHI 27822, there would be a full catalog cache refresh.
  VerifyCatCacheRefreshMetricsHelper(0 /* num_full_refreshes */, 1 /* num_delta_refreshes */);
}

// Test GUC yb_test_preload_catalog_tables=true triggers full catalog cache refresh.
TEST_F(PgCatalogVersionTest, TestPreloadCatalogTables) {
  RestartClusterWithInvalMessageEnabled({ "--ysql_pg_conf_csv=log_statement=all" });

  // Note that yb_test_preload_catalog_tables=true does not invalidate tserver cache,
  // so preloading will read the same catalog data from tserver cache as other active
  // connections. A typical use is to start a new session, set this GUC, and then
  // SELECT yb_mem_usage_sql_kb();
  for (int i = 0; i < 5; ++i) {
    auto conn = ASSERT_RESULT(ConnectToDB(kYugabyteDatabase));

    // Make a new connection to get the default memory size.
    conn = ASSERT_RESULT(ConnectToDB(kYugabyteDatabase));
    auto defaultSize = ASSERT_RESULT(conn.FetchRow<PGUint64>("SELECT yb_mem_usage_sql_kb()"));
    ASSERT_OK(conn.Execute("SET yb_test_preload_catalog_tables=true"));
    auto preloadSize = ASSERT_RESULT(conn.FetchRow<PGUint64>("SELECT yb_mem_usage_sql_kb()"));
    LOG(INFO) << "defaultSize: " << defaultSize << ", preloadSize: " << preloadSize;
    // With preloading, we see significant increase in session memory.
    ASSERT_GT(preloadSize, defaultSize * 5);
  }
  VerifyCatCacheRefreshMetricsHelper(5 /* num_full_refreshes */, 0 /* num_delta_refreshes */);
}

TEST_F(PgCatalogVersionTest, MinimalPreloadOnFullRefresh) {
  constexpr int kNumTables = 100;
  RestartClusterWithInvalMessageEnabled();
  auto ddl_conn = ASSERT_RESULT(Connect());
  // A tablegroup keeps the number of tablets low.
  ASSERT_OK(ddl_conn.Execute("CREATE TABLEGROUP tg"));
  ASSERT_OK(ddl_conn.ExecuteFormat(
      "DO $$$$ BEGIN FOR i IN 1..$0 LOOP "
      "EXECUTE 'CREATE TABLE t_' || i || '(k INT PRIMARY KEY, v TEXT) TABLEGROUP tg'; "
      "END LOOP; END $$$$",
      kNumTables));

  // The preload skips relations with rules on the assumption that only views have them.
  ASSERT_EQ(ASSERT_RESULT(ddl_conn.FetchRow<PGUint64>(
      "SELECT count(*) FROM pg_class WHERE relhasrules AND relkind <> 'v' AND oid < 16384")), 0);

  struct MemAfterRefresh {
    uint64_t mem_kb;
    uint64_t num_rule_contexts;
  };
  int num_ddls = 0;
  // ddl_conn must have yb_max_num_invalidation_messages = 0, so that its DDL stores NULL instead of
  // its invalidation messages and conn cannot reach the new catalog version incrementally.
  auto refresh_and_measure = [&](PGConn& ddl_conn, PGConn& conn) -> Result<MemAfterRefresh> {
    const auto full_refreshes = GetInt64MetricsHelper("CatCacheRefresh");
    RETURN_NOT_OK(ddl_conn.ExecuteFormat("ALTER TABLE t_1 ADD COLUMN c_$0 INT", ++num_ddls));
    MemAfterRefresh result;
    // The DDL returns after the shared catalog version of this tserver moved, so conn refreshes at
    // the start of its next statement, and that statement reports the memory after the refresh.
    result.mem_kb = VERIFY_RESULT(conn.FetchRow<PGUint64>("SELECT yb_mem_usage_sql_kb()"));
    SCHECK_EQ(GetInt64MetricsHelper("CatCacheRefresh"), full_refreshes + 1, IllegalState,
              "Expected one full catalog cache refresh");
    // One "relation rules" context holds the parsed rules of one view. pg_backend_memory_contexts
    // is itself a view, so leave out its own context.
    result.num_rule_contexts = VERIFY_RESULT(conn.FetchRow<PGUint64>(
        "SELECT count(*) FROM pg_backend_memory_contexts "
        "WHERE name = 'relation rules' AND ident <> 'pg_backend_memory_contexts'"));
    LOG(INFO) << "yb_mem_usage_sql_kb: " << result.mem_kb
              << ", relation rules contexts: " << result.num_rule_contexts;
    return result;
  };

  ASSERT_OK(ddl_conn.Execute("SET yb_max_num_invalidation_messages = 0"));
  auto conn = ASSERT_RESULT(Connect());
  // This session's temp TOAST table and its index stay in its relcache across a refresh, although
  // a minimal preload does not scan their pg_class rows.
  ASSERT_OK(conn.Execute("CREATE TEMP TABLE tmp (v TEXT)"));
  ASSERT_OK(conn.Execute("ALTER TABLE tmp ALTER COLUMN v SET STORAGE EXTERNAL"));
  ASSERT_OK(conn.Execute("INSERT INTO tmp VALUES (repeat('x', 100000))"));

  const auto minimal = ASSERT_RESULT(refresh_and_measure(ddl_conn, conn));
  ASSERT_EQ(minimal.num_rule_contexts, 0);
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int32_t>("SELECT length(v) FROM tmp")), 100000);

  // Views and user tables that the preload left out load when a query uses them.
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<PGUint64>(
      "SELECT count(*) FROM information_schema.tables WHERE table_name LIKE 't\\_%'")),
      kNumTables);
  ASSERT_OK(conn.Execute("INSERT INTO t_2 VALUES (1, 'a')"));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<std::string>("SELECT v FROM t_2 WHERE k = 1")), "a");

  ASSERT_OK(conn.Execute("SET yb_minimal_catalog_caches_preload_on_full_refresh = off"));
  const auto full = ASSERT_RESULT(refresh_and_measure(ddl_conn, conn));
  ASSERT_GT(full.num_rule_contexts, 100);
  ASSERT_LT(minimal.mem_kb * 4, full.mem_kb * 3);

  // A gflag that makes connections preload the catalog keeps the full preload on refresh.
  RestartClusterWithInvalMessageEnabled({"--ysql_catalog_preload_additional_tables=true"});
  ddl_conn = ASSERT_RESULT(Connect());
  ASSERT_OK(ddl_conn.Execute("SET yb_max_num_invalidation_messages = 0"));
  conn = ASSERT_RESULT(Connect());
  ASSERT_RESULT(conn.FetchAllAsString("SELECT 1"));
  const auto additional_tables = ASSERT_RESULT(refresh_and_measure(ddl_conn, conn));
  ASSERT_GT(additional_tables.num_rule_contexts, 100);
}

// Make sure ALTER ROLE SET GUC has global impact.
TEST_F(PgCatalogVersionTest, TestAlterRoleSetGUCHasGlobalImpact) {
  auto conn = ASSERT_RESULT(ConnectToDB("yugabyte"));
  ASSERT_OK(conn.Execute("CREATE ROLE user1 WITH login"));
  ASSERT_OK(conn.Execute("CREATE ROLE user2 WITH login"));
  ASSERT_OK(conn.Execute("CREATE DATABASE db1"));

  auto conn_db1_user1 = ASSERT_RESULT(ConnectToDBAsUser("db1" /* db_name */, "user1"));
  auto conn_db1_user2 = ASSERT_RESULT(ConnectToDBAsUser("db1" /* db_name */, "user2"));
  auto row1 = ASSERT_RESULT(conn_db1_user1.FetchAllAsString("SHOW log_planner_stats"));
  auto row2 = ASSERT_RESULT(conn_db1_user2.FetchAllAsString("SHOW log_planner_stats"));
  ASSERT_EQ(row1, "off");
  ASSERT_EQ(row2, "off");

  ASSERT_OK(conn.Execute("ALTER ROLE user1 SET log_planner_stats = on"));

  conn_db1_user1 = ASSERT_RESULT(ConnectToDBAsUser("db1" /* db_name */, "user1"));
  auto conn_yb_user1 = ASSERT_RESULT(ConnectToDBAsUser("yugabyte" /* db_name */, "user1"));
  conn_db1_user2 = ASSERT_RESULT(ConnectToDBAsUser("db1" /* db_name */, "user2"));
  auto conn_yb_user2 = ASSERT_RESULT(ConnectToDBAsUser("yugabyte" /* db_name */, "user2"));

  auto row3 = ASSERT_RESULT(conn_db1_user1.FetchAllAsString("SHOW log_planner_stats"));
  auto row4 = ASSERT_RESULT(conn_yb_user1.FetchAllAsString("SHOW log_planner_stats"));
  auto row5 = ASSERT_RESULT(conn_db1_user2.FetchAllAsString("SHOW log_planner_stats"));
  auto row6 = ASSERT_RESULT(conn_yb_user2.FetchAllAsString("SHOW log_planner_stats"));
  ASSERT_EQ(row3, "on");
  ASSERT_EQ(row4, "on");
  ASSERT_EQ(row5, "off");
  ASSERT_EQ(row6, "off");
}

// Make sure GRANT/REVOKE SET ON PARAMETER has global impact.
TEST_F(PgCatalogVersionTest, TestGrantSetOnParameterHasGlobalImpact) {
  auto conn = ASSERT_RESULT(ConnectToDB("yugabyte"));
  ASSERT_OK(conn.Execute("CREATE ROLE user1 WITH login"));
  ASSERT_OK(conn.Execute("CREATE DATABASE db1"));

  auto conn_db1_user1 = ASSERT_RESULT(ConnectToDBAsUser("db1" /* db_name */, "user1"));
  auto set_denied = [&]() -> Result<bool> {
    auto s = conn_db1_user1.Execute("SET log_planner_stats = on");
    if (s.ok()) {
      return false;
    }
    if (s.ToString().find("permission denied to set parameter") == std::string::npos) {
      return s;
    }
    return true;
  };
  ASSERT_TRUE(ASSERT_RESULT(set_denied()));
  auto v1_db1 = ASSERT_RESULT(GetCatalogVersion(&conn_db1_user1));

  ASSERT_OK(conn.Execute("GRANT SET ON PARAMETER log_planner_stats TO user1"));
  auto v2_db1 = ASSERT_RESULT(GetCatalogVersion(&conn_db1_user1));
  ASSERT_EQ(v2_db1, v1_db1 + 1);
  ASSERT_OK(WaitFor([&]() -> Result<bool> { return !VERIFY_RESULT(set_denied()); },
                    60s * kTimeMultiplier, "GRANT to reach the db1 backend"));

  ASSERT_OK(conn.Execute("REVOKE SET ON PARAMETER log_planner_stats FROM user1"));
  auto v3_db1 = ASSERT_RESULT(GetCatalogVersion(&conn_db1_user1));
  ASSERT_EQ(v3_db1, v2_db1 + 1);
  ASSERT_OK(WaitFor(set_denied, 60s * kTimeMultiplier, "REVOKE to reach the db1 backend"));
}

TEST_F(PgCatalogVersionTest, InvalMessageDeltaTableLoad) {
  // A restarted master skips the bootstrap only if it is complete. Otherwise the bootstrap's
  // RPCs land in the count windows below.
  ASSERT_OK(WaitForListenNotifyBootstrap());
  for (int i = 0; i < 2; i++) {
    // Disable auto analyze in this test because it introduce flakiness of metrics.
    if (i == 0) {
      RestartClusterWithInvalMessageEnabled({ "--ysql_enable_auto_analyze=false" });
    } else {
      RestartClusterWithInvalMessageEnabled(
          { "--ysql_yb_enable_invalidate_table_cache_entry=false",
            "--ysql_enable_auto_analyze=false" });
    }
    auto conn = CHECK_RESULT(Connect());
    ASSERT_OK(conn.ExecuteFormat("create table test_table$0(id int)", i));
    auto conn1 = ASSERT_RESULT(Connect());
    auto conn2 = ASSERT_RESULT(Connect());
    auto open_table_count = [this]() -> Result<int64_t> {
      int64_t result = 0;
      for (auto* tserver : cluster_->tserver_daemons()) {
        int64_t count = CHECK_RESULT(tserver->GetMetric<int64>(
            &METRIC_ENTITY_server, "yb.tabletserver",
            &METRIC_handler_latency_yb_tserver_PgClientService_OpenTable, "total_count"));
        result += count;
      }
      return result;
    };

    auto get_schema_count = [this]() -> Result<int64_t> {
      int64_t result = 0;
      for (auto* master : cluster_->master_daemons()) {
        int64_t count = CHECK_RESULT(master->GetMetric<int64>(
            &METRIC_ENTITY_server, "yb.master",
            &METRIC_handler_latency_yb_master_MasterDdl_GetTableSchema, "total_count"));
        result += count;
      }
      return result;
    };
    auto open_table_count_before = CHECK_RESULT(open_table_count());
    auto get_schema_count_before = CHECK_RESULT(get_schema_count());
    for (int col = 0; col < 100; col++) {
      ASSERT_OK(conn1.ExecuteFormat("alter table test_table$0 add column c$1 int", i, col));
      auto res = CHECK_RESULT(conn2.FetchFormat("select * from test_table$0", i));
    }
    auto open_table_count_after = CHECK_RESULT(open_table_count());
    auto get_schema_count_after = CHECK_RESULT(get_schema_count());
    LOG(INFO) << "i: " << i
              << ", open_table_count_before: " << open_table_count_before
              << ", open_table_count_after: " << open_table_count_after
              << ", get_schema_count_before: " << get_schema_count_before
              << ", get_schema_count_after: " << get_schema_count_after;
    if (i == 0) {
      ASSERT_EQ(open_table_count_after - open_table_count_before, 146);
      ASSERT_EQ(get_schema_count_after - get_schema_count_before, 737);
    } else {
      ASSERT_EQ(open_table_count_after - open_table_count_before, 641);
      ASSERT_EQ(get_schema_count_after - get_schema_count_before, 837);
    }
  }
}

TEST_F(PgCatalogVersionTest, InvalMessageDropDatabase) {
  auto conn = CHECK_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE DATABASE test_db"));
  conn = ASSERT_RESULT(ConnectToDBAsUser("test_db", "yugabyte"));
  ASSERT_OK(conn.Execute("CREATE TABLE test_table(id INT)"));

  // Each alter inserts a new row into pg_yb_invalidation_messages for test_db.
  ASSERT_OK(conn.Execute("ALTER TABLE test_table ADD COLUMN val TEXT"));
  ASSERT_OK(conn.Execute("ALTER TABLE test_table DROP COLUMN val"));

  const auto test_db_oid = ASSERT_RESULT(GetDatabaseOid(&conn, "test_db"));
  const auto query =
      Format("SELECT COUNT(*) FROM pg_yb_invalidation_messages WHERE db_oid = $0", test_db_oid);
  auto message_count  = ASSERT_RESULT(conn.FetchRow<PGUint64>(query));
  ASSERT_EQ(message_count, 4);
  conn = CHECK_RESULT(Connect());
  // After dropping the database, its associated invalidation messages should also be
  // deleted from pg_yb_invalidation_messages.
  ASSERT_OK(conn.Execute("DROP DATABASE test_db"));
  message_count = ASSERT_RESULT(conn.FetchRow<PGUint64>(query));
  ASSERT_EQ(message_count, 0);
}

class PgCatalogVersionConnManagerTest
    : public PgCatalogVersionTest,
      public ::testing::WithParamInterface<bool> {
  const bool enable_ysql_conn_mgr = GetParam();
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    options->enable_ysql_conn_mgr = enable_ysql_conn_mgr;
    PgCatalogVersionTest::UpdateMiniClusterOptions(options);
    options->extra_tserver_flags.push_back(
        "--ysql_enable_read_request_cache_for_connection_auth=true");
    // The conn-mgr wrapper derives max_connections by parsing the postgresql.conf
    // that PG regenerates on every (re)start; a read that races the regeneration
    // finds no max_connections line and falls back to 10, which is below the
    // default reserve of 15 and trips a fatal CHECK during startup. Pin a small
    // reserve on every cluster start so reserve <= max_connections holds even
    // against that 10 fallback.
    options->extra_tserver_flags.push_back(
        "--ysql_conn_mgr_reserve_internal_conns=5");
  }
};

INSTANTIATE_TEST_CASE_P(, PgCatalogVersionConnManagerTest,
                        ::testing::Values(false, true));

/* Tests that are only meaningful with connection manager enabled. */
class PgCatalogVersionConnManagerOnlyTest : public PgCatalogVersionConnManagerTest {};

INSTANTIATE_TEST_CASE_P(, PgCatalogVersionConnManagerOnlyTest, ::testing::Values(true));

TEST_P(PgCatalogVersionConnManagerTest,
       YB_DISABLE_TEST_IN_SANITIZERS_OR_MAC(TestConnectionManagerRpcCount)) {
  const bool enable_ysql_conn_mgr = GetParam();
  // Keep the bootstrap's master reads out of the RPC-count windows below.
  ASSERT_OK(WaitForListenNotifyBootstrap());
  // Create the first logical connection to warm up the tserver cache
  // for later auth backends to use.
  auto conn = ASSERT_RESULT(Connect());

  // Without conn mgr each connection is a separate backend with its own threads; keep the count
  // low enough that parallel test runs don't exhaust the host's process/thread limit.
  const int num_logical_connections = 100;
  // Other tservers' postgres may still be starting and issuing master reads; wait until every
  // postgres accepts connections and the master read count is stable.
  for (size_t i = 0; i < cluster_->num_tablet_servers(); ++i) {
    ASSERT_RESULT(ConnectToTs(*cluster_->tablet_server(i)));
  }
  int64_t master_read_count_before = -1;
  ASSERT_OK(WaitFor([&]() -> Result<bool> {
    auto prev = master_read_count_before;
    master_read_count_before = VERIFY_RESULT(GetMasterReadRPCCount());
    return prev == master_read_count_before;
  }, 60s * kTimeMultiplier, "Wait for master read count to stabilize",
     /* initial_delay= */ 2s, /* delay_multiplier= */ 1.0));
  LOG(INFO) << "Create " << num_logical_connections << " logical connections";
  std::vector<PGConn> conns;
  // Create additional logical connections. With
  // ysql_enable_read_request_cache_for_connection_auth=true (set by the fixture)
  // the connection-auth catalog prefetch is served from the tserver response
  // cache for both connection manager auth backends and regular backends, so it
  // costs no master read in either mode. A regular backend, however, is its own
  // physical backend and still resolves the latest catalog version once in
  // RelationCacheInitializePhase3() (YbGetMasterCatalogVersion) -- a read the
  // connection-auth cache does not cover -- so each fresh regular backend costs
  // one master read. Connection manager multiplexes logical connections onto
  // already-initialized physical backends, so it costs none.
  for (int i = 0; i < num_logical_connections; i++) {
    conns.emplace_back(ASSERT_RESULT(Connect()));
  }
  auto master_read_count_after = ASSERT_RESULT(GetMasterReadRPCCount());
  LOG(INFO) << ", master_read_count_before: " << master_read_count_before
            << ", master_read_count_after: " << master_read_count_after;
  const int expected_count = (enable_ysql_conn_mgr ? 0 : 1) * num_logical_connections;
  ASSERT_EQ(master_read_count_after - master_read_count_before, expected_count);

  // Validate the conn-init-latency metrics:
  // - BackendInit covers all regular (non-auth) backends.
  // - ConnMgrAuthBackendInit appears only when connection manager is active.
  auto [regular_count, regular_sum] = GetConnInitLatencyStats(/*auth_backend=*/false);
  ASSERT_GT(regular_count, 0) << "Expected BackendInit count > 0";
  ASSERT_GT(regular_sum, 0) << "Expected BackendInit sum_us > 0";

  auto [auth_count, auth_sum] = GetConnInitLatencyStats(/*auth_backend=*/true);
  if (enable_ysql_conn_mgr) {
    ASSERT_GT(auth_count, 0) << "Expected ConnMgrAuthBackendInit count with conn manager";
    ASSERT_GT(auth_sum, 0) << "Expected ConnMgrAuthBackendInit sum_us with conn manager";
  } else {
    // Metric is always registered but should have zero auth connections without conn mgr.
    ASSERT_EQ(auth_count, 0) << "Expected no ConnMgrAuthBackendInit without conn manager";
  }
}

TEST_P(PgCatalogVersionConnManagerTest,
       YB_DISABLE_TEST_IN_SANITIZERS_OR_MAC(TestConnectionManagerRelCacheInitRpcCount)) {
  const bool enable_ysql_conn_mgr = GetParam();
  // As in InvalMessageDeltaTableLoad, wait so the restarted master has no bootstrap left to run.
  ASSERT_OK(WaitForListenNotifyBootstrap());
  RestartClusterWithInvalMessageEnabled({ "--ysql_use_relcache_file=false" });
  // Create the first logical connection to warm up the tserver cache
  // for later auth backends to use.
  auto conn = ASSERT_RESULT(Connect());

  auto master_read_count_before = ASSERT_RESULT(GetMasterReadRPCCount());

  // This triggers a pg auth backend to create a second logical connection.
  auto conn2 = ASSERT_RESULT(Connect());
  auto master_read_count_after = ASSERT_RESULT(GetMasterReadRPCCount());
  LOG(INFO) << ", master_read_count_before: " << master_read_count_before
            << ", master_read_count_after: " << master_read_count_after;
  // CM auth-passthrough serves auth from the response cache and the reused
  // control backend does no relcache rebuild -> 0. After #32063 a regular
  // backend also serves the auth prefetch from cache, leaving only the relcache
  // rebuild -> 1.
  auto expected_count = (enable_ysql_conn_mgr ? 0 : 1);
  ASSERT_EQ(master_read_count_after - master_read_count_before, expected_count);

  ASSERT_OK(conn.Execute("CREATE TABLE test_table(id int)"));
  // Increase the catalog version to invalidate relcache init file.
  // Increment more 200 times so that a backend see heartbeat propagated a newer
  // shared catalog version like 131, when the master catalog version is already 201.
  for (int i = 1; i <= 200; i++) {
    ASSERT_OK(IncrementAllDBCatalogVersions(conn, IsBreakingCatalogVersionChange::kFalse));
  }

  // This triggers a new pg auth backend, it needs to rebuild relcache init file.
  pg_ts = cluster_->tablet_server(1);
  master_read_count_before = ASSERT_RESULT(GetMasterReadRPCCount());
  auto conn3 = ASSERT_RESULT(Connect());
  master_read_count_after = ASSERT_RESULT(GetMasterReadRPCCount());
  LOG(INFO) << ", master_read_count_before: " << master_read_count_before
            << ", master_read_count_after: " << master_read_count_after;
  // #32063: the regular-backend auth prefetch is served from the response cache
  // when its version-keyed slot is warm. conn3 connects right after 200 version
  // bumps, so the slot's warmth is timing-dependent -> 4 (hit) or 5 (miss).
  // #30148: in CM Auth Passthrough mode (default) the first auth prefetches at
  // the global (template1) shared catalog version but rebuilds the relcache at
  // the per-DB master version; the differing versions cost one extra master RPC
  // -> 5 (hit) or 6 (miss).
  // Both modes include one read for the default global views (#30591), and catalog
  // prefetch batching (#34114) reduces the relcache-rebuild reads.
  auto rebuild_delta = master_read_count_after - master_read_count_before;
  if (enable_ysql_conn_mgr) {
    ASSERT_GE(rebuild_delta, 5);
    ASSERT_LE(rebuild_delta, 6);
  } else {
    ASSERT_GE(rebuild_delta, 4);
    ASSERT_LE(rebuild_delta, 5);
  }
}

TEST_P(PgCatalogVersionConnManagerTest,
       YB_DISABLE_TEST_IN_SANITIZERS_OR_MAC(TestConnectionManagerChangePassword)) {
  // Create a test user with password.
  auto conn = ASSERT_RESULT(ConnectToDBAsUser("yugabyte", "yugabyte"));
  ASSERT_OK(conn.ExecuteFormat("CREATE USER test_user PASSWORD 'old_password'"));

  RestartClusterWithInvalMessageEnabled(
      { "--ysql_enable_auth=true" });

  // Connect as test_user with the right password.
  setenv("PGPASSWORD", "old_password", /*overwrite=*/true);
  auto conn_test = ASSERT_RESULT(ConnectToDBAsUser("yugabyte", "test_user"));

  auto version = ASSERT_RESULT(GetCatalogVersion(&conn_test));

  // Connect as yugabyte and change the test_user's password.
  setenv("PGPASSWORD", "yugabyte", /*overwrite=*/true);
  conn = ASSERT_RESULT(ConnectToDBAsUser("yugabyte", "yugabyte"));
  ASSERT_OK(conn.ExecuteFormat("ALTER USER test_user WITH PASSWORD 'new_password'"));

  WaitForCatalogVersionToPropagate();
  // Verify the old password no longer works.
  setenv("PGPASSWORD", "old_password", /*overwrite=*/true);
  ASSERT_NOK_STR_CONTAINS(ConnectToDBAsUser("yugabyte", "test_user"),
      "password authentication failed for user \"test_user\"");

  // Verify the new password works.
  setenv("PGPASSWORD", "new_password", /*overwrite=*/true);
  ASSERT_RESULT(ConnectToDBAsUser("yugabyte", "test_user"));

  auto new_version = ASSERT_RESULT(GetCatalogVersion(&conn));

  // We always increment the catalog version when changing a user's password.
  ASSERT_EQ(version + 1, new_version);
}

TEST_P(PgCatalogVersionConnManagerTest,
       YB_DISABLE_TEST_IN_SANITIZERS_OR_MAC(TestConnectionManagerBoundedStaleness)) {
  const bool enable_ysql_conn_mgr = GetParam();
  // Create a test user with password.
  auto conn = ASSERT_RESULT(ConnectToDBAsUser("yugabyte", "yugabyte"));
  ASSERT_OK(conn.ExecuteFormat("CREATE USER test_user PASSWORD 'old_password'"));

  const int stale_cache_bound_ms = 15000; /* 15 seconds */
  RestartClusterWithInvalMessageEnabled(
      { "--ysql_enable_auth=true",
        Format("--pg_cache_response_trust_auth_lifetime_limit_ms=$0", stale_cache_bound_ms) });

  // Connect as test_user with the right password, this will create tserver cache
  // entry used for auth in node at index 0.
  setenv("PGPASSWORD", "old_password", /*overwrite=*/true);
  pg_ts = cluster_->tablet_server(0);
  auto conn_test = ASSERT_RESULT(ConnectToDBAsUser("yugabyte", "test_user"));

  ASSERT_OK(cluster_->SetFlagOnTServers(
      "TEST_tserver_disable_catalog_refresh_on_heartbeat", "true"));

  // Connect as yugabyte and change the test_user's password from node at index 1.
  setenv("PGPASSWORD", "yugabyte", /*overwrite=*/true);
  pg_ts = cluster_->tablet_server(1);
  conn = ASSERT_RESULT(ConnectToDBAsUser("yugabyte", "yugabyte"));
  ASSERT_OK(conn.ExecuteFormat("ALTER USER test_user WITH PASSWORD 'new_password'"));

  pg_ts = cluster_->tablet_server(0);
  // After #32063 the connection-auth prefetch (pg_authid etc.) is served from
  // the tserver response cache for regular backends too, not just connection
  // manager auth backends, so a regular backend now also exhibits bounded auth
  // staleness: a new connection on ts-0 keeps authenticating against the cached
  // pre-ALTER password until that entry expires. The checks below run in both
  // modes, but the staleness bound differs -- a regular backend re-reads auth
  // fresh from master once the trust-auth lifetime expires (even while ts-0's
  // shared catalog version is frozen), whereas a CM auth-passthrough backend
  // stays at the frozen shared version until it advances. Only the
  // master-read-count assertion stays CM-specific (a regular backend resolves
  // the latest master version on every connect, so its count scales with the
  // number of connections rather than being a small constant).
  setenv("PGPASSWORD", "old_password", /*overwrite=*/true);
  if (IsObjectLockingEnabled()) {
    // Object locking force-refreshes the catalog version on all tservers despite
    // TEST_tserver_disable_catalog_refresh_on_heartbeat being set, so the stale
    // cache entry is invalidated and the old password is already rejected.
    ASSERT_NOK_STR_CONTAINS(ConnectToDBAsUser("yugabyte", "test_user"),
        "password authentication failed for user \"test_user\"");
  } else {
    // The freeze flag pins ts-0's catalog version at the pre-ALTER value, so the
    // cached auth entry keyed on it still serves the old password.
    ASSERT_RESULT(ConnectToDBAsUser("yugabyte", "test_user"));
  }

  // Wait for the stale cache entry in the tserver to expire.
  SleepFor(1ms * stale_cache_bound_ms);

  // verify() checks how the password change is observed by new connections. When
  // expect_password_change_visible is true the old password must be rejected and
  // the new accepted; when false the expectation is flipped (while ts-0 is still
  // frozen at v_old, auth is served from the response cache at the frozen
  // version, so the change is not yet visible).
  auto verify = [this](bool expect_password_change_visible) -> void {
    setenv("PGPASSWORD", "old_password", /*overwrite=*/true);
    if (expect_password_change_visible) {
      ASSERT_NOK_STR_CONTAINS(ConnectToDBAsUser("yugabyte", "test_user"),
          "password authentication failed for user \"test_user\"");
    } else {
      ASSERT_RESULT(ConnectToDBAsUser("yugabyte", "test_user"));
    }
    setenv("PGPASSWORD", "new_password", /*overwrite=*/true);
    if (expect_password_change_visible) {
      ASSERT_RESULT(ConnectToDBAsUser("yugabyte", "test_user"));
    } else {
      ASSERT_NOK_STR_CONTAINS(ConnectToDBAsUser("yugabyte", "test_user"),
          "password authentication failed for user \"test_user\"");
    }
  };

  // First verify (ts-0 still frozen at v_old): a CM auth-passthrough backend
  // serves auth at the frozen shared version and never reads master during auth,
  // so the stale old password is still accepted until ts-0 advances -- visible
  // only under object locking. A regular backend re-reads auth fresh from master
  // once the trust-auth cache entry expires, so the change is already visible.
  verify(/*expect_password_change_visible=*/
         enable_ysql_conn_mgr ? IsObjectLockingEnabled() : true);
  ASSERT_OK(cluster_->SetFlagOnTServers(
      "TEST_tserver_disable_catalog_refresh_on_heartbeat", "false"));
  WaitForCatalogVersionToPropagate();

  // Capture the baseline only after ts-0 has advanced to v_new, so deferred,
  // setup-induced relcache rebuilds are excluded from the measured window.
  auto master_read_count_before = ASSERT_RESULT(GetMasterReadRPCCount());

  const int verify_count = 10;
  for (int i = 0; i < verify_count; i++) {
    verify(/*expect_password_change_visible=*/ true);
  }
  auto master_read_count_after = ASSERT_RESULT(GetMasterReadRPCCount());
  LOG(INFO) << ", master_read_count_before: " << master_read_count_before
            << ", master_read_count_after: " << master_read_count_after;

  if (enable_ysql_conn_mgr) {
    // CM auth-passthrough serves auth from the cache and does no relcache rebuild
    // during auth, so the loop's master reads are a small constant independent of
    // the number of user connections: rebuilding the expired auth-phase cache
    // entry, a possible auth-cache refresh if the trust-auth lifetime lapses mid
    // loop, and at most a couple of one-time catalog-init reads when CM recycles a
    // control connection after ts-0's catalog version advances -- none of these
    // scale with the connection count. Without the response-cache path (#32063)
    // each of the loop's connections would read master, so requiring strictly
    // fewer than one master read per verify() iteration still catches that
    // regression while tolerating the nondeterministic constant control-conn noise.
    ASSERT_LT(master_read_count_after - master_read_count_before, verify_count);
  }
  // A regular backend resolves the latest master version in
  // RelationCacheInitializePhase3() on every connect, so its master-read count
  // scales with the number of connections rather than being a small constant;
  // only the staleness behavior (verified above) is asserted for that mode.
}

TEST_P(PgCatalogVersionConnManagerTest,
       YB_DISABLE_TEST_IN_SANITIZERS_OR_MAC(TestConnectionManagerBoundedStalenessPostAuth)) {
  const bool enable_ysql_conn_mgr = GetParam();
  // Create a test database and a test user
  auto conn = ASSERT_RESULT(ConnectToDBAsUser("yugabyte", "yugabyte"));
  ASSERT_OK(conn.ExecuteFormat("CREATE DATABASE test_db"));
  ASSERT_OK(conn.ExecuteFormat("CREATE USER test_user"));

  const int stale_cache_bound_ms = 15000; /* 15 seconds */
  RestartClusterWithInvalMessageEnabled(
      { Format("--pg_cache_response_trust_auth_lifetime_limit_ms=$0", stale_cache_bound_ms) });

  // Connect as test_user this will create tserver cache entry used for both auth and post auth
  // in node at index 0.
  pg_ts = cluster_->tablet_server(0);
  ASSERT_RESULT(ConnectToDBAsUser("test_db", "test_user"));

  ASSERT_OK(cluster_->SetFlagOnTServers(
      "TEST_tserver_disable_catalog_refresh_on_heartbeat", "true"));

  // Connect as yugabyte and disallow connection to test_db from node at index 1.
  pg_ts = cluster_->tablet_server(1);
  conn = ASSERT_RESULT(ConnectToDBAsUser("yugabyte", "yugabyte"));
  ASSERT_OK(conn.ExecuteFormat("ALTER DATABASE test_db ALLOW_CONNECTIONS false"));

  pg_ts = cluster_->tablet_server(0);
  auto expected_error = "database \"test_db\" is not currently accepting connections";
  if (enable_ysql_conn_mgr) {
    // Verify we can still connect to test_db as test_user from node at index 0.
    // The stale tserver cache entries continue to go undetected because we have set the
    // gflag --TEST_tserver_disable_catalog_refresh_on_heartbeat=true.
    ASSERT_RESULT(ConnectToDBAsUser("test_db", "test_user"));

    LOG(INFO) << "successfully connected with stale post-auth cache entry";

    // Wait for the stale cache in tserver expires.
    SleepFor(1ms * stale_cache_bound_ms);

    // Verify the connection to test_db no longer works after the threshold specified by
    // --pg_cache_response_trust_auth_lifetime_limit_ms has passed.
    ASSERT_NOK_STR_CONTAINS(ConnectToDBAsUser("test_db", "test_user"), expected_error);
  } else {
    // Bounded staleness only applies when connection manager is used.
    // When connection manager is not used, we use tserver cache but with
    // latest master catalog version to determine that the current post-auth
    // tserver cache entry is obsolete and we build a new one, so we should
    // see the expected error immediately.
    ASSERT_NOK_STR_CONTAINS(ConnectToDBAsUser("test_db", "test_user"), expected_error);
  }
}

// Sometimes, a DDL that starts at local catalog version x and commits at version x + 2
// (because a concurrent DDL from another node produced version x + 1 that has
// not reached this node's shared memory yet). In this case, we want to ensure that
// a DDL run under YSQL conn mgr waits until x + 2 is published in local shared memory.
// Test disables object locking because in that case, all DDL changes are propagated
// on commit anyway, so there's nothing to test.
TEST_P(PgCatalogVersionConnManagerOnlyTest,
       YB_DISABLE_TEST_IN_SANITIZERS_OR_MAC(TestConnectionManagerDdlVersionGapWait)) {
  cluster_->Shutdown();
  for (size_t i = 0; i != cluster_->num_masters(); ++i) {
    ToggleDDLMode(*cluster_->master(i)->mutable_flags(), /* use_legacy = */ true);
  }
  for (size_t i = 0; i != cluster_->num_tablet_servers(); ++i) {
    ToggleDDLMode(*cluster_->tablet_server(i)->mutable_flags(), /* use_legacy = */ true);
  }
  ASSERT_OK(cluster_->Restart());

  pg_ts = cluster_->tablet_server(0);
  auto conn_gap = ASSERT_RESULT(Connect());
  auto conn_watcher = ASSERT_RESULT(Connect());
  ASSERT_RESULT(conn_gap.FetchRow<int32_t>("SELECT 1"));
  ASSERT_RESULT(conn_watcher.FetchRow<int32_t>("SELECT 1"));
  const auto yugabyte_db_oid = ASSERT_RESULT(GetDatabaseOid(&conn_watcher, kYugabyteDatabase));
  const auto version_x = ASSERT_RESULT(GetCatalogVersion(&conn_watcher));

  // Freeze catalog refresh on ts-0 so that a version increment from another
  // node does not reach ts-0's shared memory.
  ASSERT_OK(cluster_->SetFlag(cluster_->tablet_server(0),
      "TEST_tserver_disable_catalog_refresh_on_heartbeat", "true"));

  // Increment the catalog version to x + 1 from ts-1. Its shared memory
  // publish is local to ts-1, so ts-0 stays at x.
  pg_ts = cluster_->tablet_server(1);
  auto conn_bump = ASSERT_RESULT(Connect());
  ASSERT_OK(conn_bump.Execute("CREATE TABLE gap_table1(id INT)"));

  // This DDL runs on ts-0 at local catalog version x and commits at x + 2.
  // The DDL must not return before ts-0's shared memory has version x + 2,
  // which can only happen after the freeze is lifted below.
  TestThreadHolder thread_holder;
  thread_holder.AddThreadFunctor([this, &conn_gap, version_x, yugabyte_db_oid] {
    const auto start = MonoTime::Now();
    ASSERT_OK(conn_gap.Execute("CREATE TABLE gap_table2(id INT)"));
    const auto shm_version_at_return = ASSERT_RESULT(
        GetShmDBCatalogVersion(0 /* tablet_index */, yugabyte_db_oid));
    LOG(INFO) << "CREATE TABLE gap_table2 took " << MonoTime::Now() - start
              << ", shared memory version at return: " << shm_version_at_return;
    ASSERT_GE(shm_version_at_return, version_x + 2);
  });
  // Hold the freeze longer than the 2 * heartbeat_interval_ms that the DDL
  // commit path used to sleep for. A DDL that returns after a fixed sleep, or
  // without waiting at all, returns while ts-0's shared memory is still
  // frozen at x and fails the assertion above; only waiting for the version
  // itself is correct.
  SleepFor(5s);
  ASSERT_OK(cluster_->SetFlag(cluster_->tablet_server(0),
      "TEST_tserver_disable_catalog_refresh_on_heartbeat", "false"));
  thread_holder.JoinAll();

  // Any logical connection (routed to any physical backend) sees both tables
  // right away.
  ASSERT_RESULT(conn_watcher.FetchRow<PGUint64>("SELECT COUNT(*) FROM gap_table1"));
  ASSERT_RESULT(conn_watcher.FetchRow<PGUint64>("SELECT COUNT(*) FROM gap_table2"));

  const auto version_after = ASSERT_RESULT(GetCatalogVersion(&conn_watcher));
  ASSERT_EQ(version_after, version_x + 2);
}

TEST_F(PgCatalogVersionTest, NewConnectionRelCachePreloadTest) {
  // Disable auto analyze because it makes the number of the metric: RelCachePreload flaky.
  // Also set ysql_enable_relcache_init_optimization=false to show concurrent new connections
  // all trying to rebuild the relcache init file.
  RestartClusterWithInvalMessageEnabled(
    { "--ysql_enable_auto_analyze=false",
      "--ysql_enable_relcache_init_optimization=false" });
  // Wait a bit for the webserver background process to get ready to serve curl request.
  SleepFor(2s);
  auto conn_yugabyte = ASSERT_RESULT(Connect());
  auto initialCount = GetNumRelCachePreloads();
  LOG(INFO) << "initialCount: " << initialCount;
  ASSERT_GT(initialCount, 0);
  ASSERT_OK(conn_yugabyte.Execute("CREATE TABLE foo(id int)"));
  // We should see the same number of relcache preloads.
  ASSERT_EQ(GetNumRelCachePreloads(), initialCount);
  const int loop_count = 10;
  auto version = ASSERT_RESULT(GetCatalogVersion(&conn_yugabyte));
  for (int i = 1; i <= loop_count; i++) {
    ASSERT_OK(BumpCatalogVersion(1, &conn_yugabyte));
    auto new_version = ASSERT_RESULT(GetCatalogVersion(&conn_yugabyte));
    ASSERT_EQ(new_version, version + i);
    // Next connection is a new connection after a DDL, it needs to rebuild relcache.
    auto conn = ASSERT_RESULT(Connect());
    // Therefore the relcache rebuild counter should increment.
    ASSERT_EQ(GetNumRelCachePreloads(), initialCount + i) << i;
    // Next connection is a subsequent connection after a DDL, it does not rebuild relcache.
    conn = ASSERT_RESULT(Connect());
    // Therefore the relcache rebuild counter does not change.
    ASSERT_EQ(GetNumRelCachePreloads(), initialCount + i);
  }

  // At this point, we have seen initialCount + loop_count relcache preloads.
  ASSERT_EQ(GetNumRelCachePreloads(), initialCount + loop_count);
  // Execute another DDL that increments the catalog version.
  ASSERT_OK(BumpCatalogVersion(1, &conn_yugabyte));

  // Concurrently creates a number of connections.
  TestThreadHolder thread_holder;
  for (int i = 0; i < loop_count; i++) {
    thread_holder.AddThreadFunctor([this] {
      auto conn = ASSERT_RESULT(Connect());
    });
  }
  thread_holder.Stop();

  // Some of them (we assert more than half) will all trying to do relcache preloads. Others will
  // find relcache init file already rebuilt by other concurrent connections and is now valid so
  // they will not do relcache preloads.
  auto relcache_preloads = GetNumRelCachePreloads();
  ASSERT_GE(relcache_preloads, initialCount + loop_count + loop_count / 2);
  auto authorized_connections = GetNumAuthorizedConnections();
  LOG(INFO) << "authorized_connections: " << authorized_connections;
  // Total authorized connections should also include those "subsequent" connections that did
  // not trigger relcache preload, so the number should be more than relcache_preloads.
  ASSERT_GT(authorized_connections, relcache_preloads);
}

TEST_F(PgCatalogVersionTest, ConcurrentNonSuperuserNewConnectionsTest) {
  const int num_databases = ReleaseVsDebugVsAsanVsTsanVsApple(10, 10, 5, 4, 3);
  const int connections_perdb = 10;
  // TSAN build needs more max allowed connections.
  RestartClusterWithInvalMessageEnabled(
      { Format("--ysql_max_connections=$0", connections_perdb * 2),
        "--ysql_enable_relcache_init_optimization=true",
        "--ysql_enable_auto_analyze=false",
        "--ysql_pg_conf_csv=log_connections=1,log_disconnections=1",
        "--vmodule=tablet_server=1" });
  // Wait a bit for the webserver background process to get ready to serve curl request.
  SleepFor(2s);
  auto conn_yugabyte = ASSERT_RESULT(Connect());
  constexpr auto* kTestUser = "test_user";
  std::vector<string> dbnames;
  for (int i = 0; i < num_databases; i++) {
    dbnames.push_back(Format("$0_$1", kTestDatabase, i));
  }
  ASSERT_OK(conn_yugabyte.ExecuteFormat("CREATE USER $0", kTestUser));
  for (int i = 0; i < num_databases; i++) {
    ASSERT_OK(conn_yugabyte.ExecuteFormat("CREATE DATABASE $0", dbnames[i]));
  }

  auto initialCount = GetNumRelCachePreloads();
  LOG(INFO) << "initialCount: " << initialCount;
  ASSERT_GT(initialCount, 0);

  // Increments the catalog version.
  ASSERT_OK(IncrementAllDBCatalogVersions(conn_yugabyte, IsBreakingCatalogVersionChange::kFalse));

  // Concurrently creates a number of connections.
  TestThreadHolder thread_holder;
  for (int i = 0; i < num_databases; i++) {
    for (int j = 0; j < connections_perdb; j++) {
      thread_holder.AddThreadFunctor([this, dbname = dbnames[i]] {
        // It appears that the libpq connection library automatically retries
        // until a timeout of 60s. That's why we can have a max connections only
        // 10 but serving these 100 connections.
        auto conn_test = ASSERT_RESULT(ConnectToDBAsUser(dbname, kTestUser));
      });
    }
  }
  thread_holder.Stop();

  auto relcache_preloads = GetNumRelCachePreloads();
  ASSERT_EQ(relcache_preloads, initialCount + num_databases);
  auto authorized_connections = GetNumAuthorizedConnections();
  LOG(INFO) << "authorized_connections: " << authorized_connections;
  ASSERT_GT(authorized_connections, relcache_preloads);

  auto [regular_count, regular_sum] = GetConnInitLatencyStats(/*auth_backend=*/false);
  ASSERT_GE(regular_count, authorized_connections)
      << "BackendInit count should be at least authorized_connections";
  ASSERT_GT(regular_sum, 0) << "Expected BackendInit sum_us > 0";

  auto [auth_count, auth_sum] = GetConnInitLatencyStats(/*auth_backend=*/true);
  // The metric is always registered but should have zero connections without conn mgr.
  ASSERT_EQ(auth_count, 0) << "No auth backends expected without connection manager";
}

// Test the two-step upgrade process for enabling negative caching safely.
// This test verifies that we can:
// 1. Enable yb_always_increment_catalog_version_on_ddl to make all DDLs
//    increment the catalog version
// 2. Turn on yb_enable_negative_catcache_entries to enable negative caching
TEST_F(PgCatalogVersionTest, TwoPhaseNegativeCacheUpgrade) {
  // ======================================================
  // Initial state: No catalog version bump, no negative caching
  // ======================================================
  RestartClusterWithInvalMessageEnabled({
      "--ysql_pg_conf_csv="
      "yb_test_make_all_ddl_statements_incrementing=false,"
      "yb_always_increment_catalog_version_on_ddl=false,"
      "yb_enable_negative_catcache_entries=false"});

  {
    auto conn1 = ASSERT_RESULT(ConnectToDB(kYugabyteDatabase));
    auto conn2 = ASSERT_RESULT(ConnectToDB(kYugabyteDatabase));

    auto initial_version = ASSERT_RESULT(GetCatalogVersion(&conn1));

    // This query should cause cache misses on pg_class (RELNAMENSP cache) when looking
    // up the non-existent table. If negative caching were enabled, this would create a
    // negative cache entry.
    ASSERT_NOK(conn1.FetchRow<int32_t>("SELECT 1 FROM no_version_bump LIMIT 1"));

    // Catalog version should be incremented on CREATE TABLE.
    ASSERT_OK(conn2.Execute("CREATE TABLE no_version_bump (id int)"));
    auto version = ASSERT_RESULT(GetCatalogVersion(&conn1));
    LOG(INFO) << "Catalog version after CREATE TABLE: " << version;
    ASSERT_EQ(version, initial_version);

    // Verify we did not create a negative cache entry.
    ASSERT_OK(conn2.Execute("INSERT INTO no_version_bump VALUES (1)"));
    auto pg_class_misses_before = ASSERT_RESULT(GetCatCacheTableMissMetric("pg_class"));
    ASSERT_EQ(ASSERT_RESULT(conn1.FetchRow<int32_t>("SELECT 1 FROM no_version_bump LIMIT 1")), 1);
    auto pg_class_misses_after = ASSERT_RESULT(GetCatCacheTableMissMetric("pg_class"));
    ASSERT_GT(pg_class_misses_after, pg_class_misses_before);
  }

  // ======================================================
  // Phase one: Catalog version bump enabled, no negative caching
  // This simulates the first step of the upgrade: enabling version bumps.
  // ======================================================
  RestartClusterWithInvalMessageEnabled({
    "--ysql_pg_conf_csv="
    "yb_test_make_all_ddl_statements_incrementing=false,"
    "yb_always_increment_catalog_version_on_ddl=true,"
    "yb_enable_negative_catcache_entries=false"});

  {
    auto conn1 = ASSERT_RESULT(ConnectToDB(kYugabyteDatabase));
    auto conn2 = ASSERT_RESULT(ConnectToDB(kYugabyteDatabase));

    auto initial_version = ASSERT_RESULT(GetCatalogVersion(&conn1));

    // This query should cause cache misses on pg_class (RELNAMENSP cache) when looking
    // up the non-existent table. If negative caching were enabled, this would create a
    // negative cache entry.
    ASSERT_NOK(conn1.FetchRow<int32_t>("SELECT 1 FROM version_bump_1 LIMIT 1"));

    // Catalog version should not be incremented on CREATE TABLE.
    ASSERT_OK(conn2.Execute("CREATE TABLE version_bump_1 (id int)"));
    auto version = ASSERT_RESULT(GetCatalogVersion(&conn1));
    LOG(INFO) << "Catalog version after CREATE TABLE: " << version;
    ASSERT_GT(version, initial_version);

    // Verify we did not create a negative cache entry.
    ASSERT_OK(conn2.Execute("INSERT INTO version_bump_1 VALUES (1)"));
    auto pg_class_misses_before = ASSERT_RESULT(GetCatCacheTableMissMetric("pg_class"));
    ASSERT_EQ(ASSERT_RESULT(conn1.FetchRow<int32_t>("SELECT 1 FROM version_bump_1 LIMIT 1")), 1);
    auto pg_class_misses_after = ASSERT_RESULT(GetCatCacheTableMissMetric("pg_class"));
    ASSERT_GT(pg_class_misses_after, pg_class_misses_before);
  }

  // ======================================================
  // Second phase of the upgrade: Enabling negative caching after all nodes
  // are incrementing the catalog version.
  // ======================================================
  RestartClusterWithInvalMessageEnabled({
    "--ysql_pg_conf_csv="
    "yb_test_make_all_ddl_statements_incrementing=false,"
    "yb_always_increment_catalog_version_on_ddl=true,"
    "yb_enable_negative_catcache_entries=true"});

  {
    auto conn1 = ASSERT_RESULT(ConnectToDB(kYugabyteDatabase));
    auto conn2 = ASSERT_RESULT(ConnectToDB(kYugabyteDatabase));

    auto initial_version = ASSERT_RESULT(GetCatalogVersion(&conn1));

    // This query should cause cache misses on pg_class (RELNAMENSP cache) when looking
    // up the non-existent table. If negative caching were enabled, this would create a
    // negative cache entry.
    ASSERT_NOK(conn1.FetchRow<int32_t>("SELECT 1 FROM version_bump_2 LIMIT 1"));

    // Verify we created a negative cache entry.
    auto pg_class_misses_before = ASSERT_RESULT(GetCatCacheTableMissMetric("pg_class"));
    ASSERT_NOK(conn1.FetchRow<int32_t>("SELECT 1 FROM version_bump_2 LIMIT 1"));
    auto pg_class_misses_after = ASSERT_RESULT(GetCatCacheTableMissMetric("pg_class"));
    ASSERT_EQ(pg_class_misses_after, pg_class_misses_before);

    // Catalog version should be incremented by CREATE TABLE.
    ASSERT_OK(conn2.Execute("CREATE TABLE version_bump_2 (id int)"));
    auto version = ASSERT_RESULT(GetCatalogVersion(&conn1));
    LOG(INFO) << "Catalog version after CREATE TABLE: " << version;
    ASSERT_GT(version, initial_version);

    // Verify the negative cache entry was invalidated by the CREATE TABLE
    ASSERT_OK(conn2.Execute("INSERT INTO version_bump_2 VALUES (1)"));
    ASSERT_EQ(ASSERT_RESULT(conn1.FetchRow<int32_t>("SELECT 1 FROM version_bump_2 LIMIT 1")), 1);
  }
}

// Test that REFRESH MATERIALIZED VIEW CONCURRENTLY does not increment the catalog version.
TEST_F(PgCatalogVersionTest, RefreshMaterializedViewConcurrently) {
  auto conn_yugabyte = ASSERT_RESULT(ConnectToDB(kYugabyteDatabase));
  ASSERT_OK(PrepareDBCatalogVersion(&conn_yugabyte));
  RestartClusterWithDBCatalogVersionMode();
  conn_yugabyte = ASSERT_RESULT(EnableCacheEventLog(ConnectToDB(kYugabyteDatabase)));

  // Create the base table.
  ASSERT_OK(conn_yugabyte.Execute(R"#(
    CREATE TABLE sales_data (
        order_id INT PRIMARY KEY,
        product_name TEXT,
        amount NUMERIC,
        order_date TIMESTAMP DEFAULT now()
    )
  )#"));

  // Create the materialized view. It should be empty when we create it.
  ASSERT_OK(conn_yugabyte.Execute(R"#(
    CREATE MATERIALIZED VIEW sales_summary AS
    SELECT product_name, SUM(amount) as total_sales
    FROM sales_data
    GROUP BY product_name
  )#"));

  // REFRESH MATERIALIZED VIEW CONCURRENTLY requires a unique index.
  ASSERT_OK(conn_yugabyte.Execute(
      "CREATE UNIQUE INDEX idx_summary_product ON sales_summary (product_name)"));

  // Update the base table by inserting some data.
  ASSERT_OK(conn_yugabyte.Execute(
    "INSERT INTO sales_data (order_id, product_name, amount) "
    "VALUES (1, 'Laptop', 1200), (2, 'Mouse', 25), (3, 'Keyboard', 75)"));

  // Get catalog version before refresh.
  auto version_before = ASSERT_RESULT(GetCatalogVersion(&conn_yugabyte));

  ASSERT_OK(conn_yugabyte.Execute("REFRESH MATERIALIZED VIEW CONCURRENTLY sales_summary"));

  // REFRESH MATERIALIZED VIEW CONCURRENTLY should not increment the catalog version.
  auto version_after = ASSERT_RESULT(GetCatalogVersion(&conn_yugabyte));
  ASSERT_EQ(version_after, version_before);

  // The materialized view should now contain the data from the base table.
  auto result = ASSERT_RESULT(conn_yugabyte.FetchAllAsString(
      "SELECT product_name, total_sales FROM sales_summary ORDER BY product_name"));
  ASSERT_STR_CONTAINS(result, "Keyboard");
  ASSERT_STR_CONTAINS(result, "Laptop");
  ASSERT_STR_CONTAINS(result, "Mouse");
}

class PgCatalogVersionLegacyDdlTest : public PgCatalogVersionTest {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgCatalogVersionTest::UpdateMiniClusterOptions(options);
    ToggleDDLMode(options->extra_master_flags, /* use_legacy = */ true);
    ToggleDDLMode(options->extra_tserver_flags, /* use_legacy = */ true);
  }
};

// An error between YBIncrementDdlNestingLevel and YBDecrementDdlNestingLevel outside a DDL
// statement must not leave the backend in DDL state, or its next DDL fails.
TEST_F(PgCatalogVersionLegacyDdlTest, DdlAfterErrorInCreateEmptyExtension) {
  auto conn = ASSERT_RESULT(ConnectToDB(kYugabyteDatabase));
  ASSERT_OK(conn.Execute("SET yb_binary_restore = true"));
  ASSERT_NOK_STR_CONTAINS(
      conn.Fetch("SELECT binary_upgrade_create_empty_extension("
                 "'pgrowlocks', 'no_such_schema', true, '1.2', NULL, NULL, ARRAY[]::text[])"),
      "schema \"no_such_schema\" does not exist");
  ASSERT_OK(conn.Execute("RESET yb_binary_restore"));

  const auto version = ASSERT_RESULT(GetCatalogVersion(&conn));
  ASSERT_OK(conn.Execute("CREATE VIEW v AS SELECT 1 AS a"));
  ASSERT_EQ(ASSERT_RESULT(GetCatalogVersion(&conn)), version + 1);
}

// An error while the DDL transaction commits must not leave its mode to the next DDL.
TEST_F(PgCatalogVersionLegacyDdlTest, DdlAfterCreateEmptyExtensionCommitError) {
  auto conn = ASSERT_RESULT(ConnectToDB(kYugabyteDatabase));
  const auto version = ASSERT_RESULT(GetCatalogVersion(&conn));
  ASSERT_OK(conn.Execute("SET yb_binary_restore = true"));
  ASSERT_OK(conn.Execute("SET yb_test_fail_next_ddl = 1"));
  ASSERT_NOK_STR_CONTAINS(
      conn.Fetch("SELECT binary_upgrade_create_empty_extension("
                 "'pgrowlocks', 'public', true, '1.2', NULL, NULL, ARRAY[]::text[])"),
      "Failed DDL operation as requested");
  // Not RESET: a non-DDL utility statement clears the DDL state.
  ASSERT_OK(conn.Fetch("SELECT set_config('yb_binary_restore', 'false', false)"));
  ASSERT_OK(conn.Execute("CREATE TEMP TABLE t (k INT)"));
  ASSERT_EQ(ASSERT_RESULT(GetCatalogVersion(&conn)), version);
}

// A query layer retry does not abort the transaction, so it must clear the DDL state itself.
TEST_F(PgCatalogVersionLegacyDdlTest, RetryCreateEmptyExtension) {
  auto conn = ASSERT_RESULT(ConnectToDB(kYugabyteDatabase));
  ASSERT_OK(conn.Execute("SET yb_binary_restore = true"));
  // Fail the first attempt with a conflict at the start of the DDL commit (5) or at its RPC (7).
  for (const auto mode : {5, 7}) {
    SCOPED_TRACE(Format("yb_test_fail_next_ddl = $0", mode));
    const auto version = ASSERT_RESULT(GetCatalogVersion(&conn));
    ASSERT_OK(conn.ExecuteFormat("SET yb_test_fail_next_ddl = $0", mode));
    ASSERT_OK(conn.FetchFormat(
        "SELECT binary_upgrade_create_empty_extension("
        "'ext$0', 'public', true, '1.2', NULL, NULL, ARRAY[]::text[])", mode));
    ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<PGUint64>(Format(
        "SELECT count(*) FROM pg_extension WHERE extname = 'ext$0'", mode))), 1);
    ASSERT_EQ(ASSERT_RESULT(GetCatalogVersion(&conn)), version + 1);
    ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<std::string>("SHOW yb_test_fail_next_ddl")), "0");
  }
}

// GHI 31309: reproduce the race condition where a new connection sees the master catalog
// version (already incremented by a DDL commit) but the local tserver does not yet have
// the corresponding invalidation messages (because YBCPgSetTserverCatalogMessageList has
// not been called yet). This causes YbTryRevalidateRelcacheFile to fail and log
// "Cannot revalidate shared relcache init file".
// The fix is to add YbWaitForSharedCatalogVersionToCatchup in YbTryRevalidateRelcacheFile
// so that the new connection waits for the local tserver to catch up before attempting
// to fetch invalidation messages.
TEST_F(PgCatalogVersionTest, RelcacheInitFileRevalidationRace) {
  RestartClusterWithInvalMessageEnabled();
  pg_ts = cluster_->tablet_server(0);
  auto conn = ASSERT_RESULT(ConnectToDB(kYugabyteDatabase));
  ASSERT_OK(conn.Execute("CREATE TABLE race_test(id INT)"));

  // Widen the race window: after DDL commit bumps the master catalog version,
  // the PG backend sleeps before calling YBCPgSetTserverCatalogMessageList.
  // During this sleep, new connections read the new master version but the
  // local tserver has no messages for it yet.
  ASSERT_OK(conn.Execute("SET yb_test_delay_set_local_tserver_inval_message_ms = 5000"));

  // Ensure a shared relcache init file exists.
  {
    auto temp_conn = ASSERT_RESULT(ConnectToDB(kYugabyteDatabase));
    ASSERT_RESULT(temp_conn.FetchAllAsString("SELECT 1"));
  }

  TestThreadHolder thread_holder;
  constexpr int kNewConnThreads = 3;

  // Threads that continuously spawn new connections during the race window.
  for (int i = 0; i < kNewConnThreads; ++i) {
    thread_holder.AddThreadFunctor([this, &stop = thread_holder.stop_flag()] {
      while (!stop.load(std::memory_order_acquire)) {
        auto new_conn = ASSERT_RESULT(ConnectToDB(kYugabyteDatabase));
        auto result = ASSERT_RESULT(new_conn.FetchAllAsString("SELECT 1"));
        ASSERT_EQ(result, "1");
      }
    });
  }

  // Main thread: execute DDLs that bump the catalog version. Each DDL has
  // a 5-second window (from yb_test_delay_set_local_tserver_inval_message_ms)
  // between master version bump and local tserver message update.
  for (int i = 0; i < 5; ++i) {
    ASSERT_OK(conn.Execute("ALTER TABLE race_test ADD COLUMN val TEXT"));
    ASSERT_OK(conn.Execute("ALTER TABLE race_test DROP COLUMN val"));
  }

  thread_holder.Stop();

  auto json_metrics = GetJsonMetrics();
  auto revalidated = GetMetricValue(json_metrics, "RelCacheInitFileRevalidated");
  auto revalidation_failed = GetMetricValue(json_metrics, "RelCacheInitFileRevalidationFailed");
  LOG(INFO) << "RelCacheInitFileRevalidated: " << revalidated
            << ", RelCacheInitFileRevalidationFailed: " << revalidation_failed;
  // With the fix (YbWaitForSharedCatalogVersionToCatchup in YbTryRevalidateRelcacheFile),
  // revalidation should succeed and failures should be 0.
  // Without the fix, some new connections will fail to revalidate (reason 4).
  ASSERT_EQ(revalidation_failed, 0);
  ASSERT_GT(revalidated, 0);
}

// Exercises the interaction between the two master paths that publish catalog versions: the
// heartbeat cache (refreshed by a background task) and the ReleaseObjectLocksGlobal broadcast on
// DDL commit, which reads pg_yb_catalog_version directly and bypasses that cache. Object locking
// must be on, since without it there is no broadcast.
class PgCatalogVersionFrozenCacheTest : public PgCatalogVersionTest {
 protected:
  // The fatal threshold, in seconds before scaling. Exact rather than random because the fixture
  // zeroes ysql_stale_catalog_version_random_extra_seconds, so the test does not have to wait out
  // the default [30, 180] s window.
  //
  // Must stay comfortably above one heartbeat interval: with the fix in place a heartbeat already
  // in flight when a DDL commits can still deliver the pre-commit version, opening a transient
  // stale episode that the next heartbeat closes. That benign race has been observed lasting
  // ~1.1 s in a healthy cluster, so a 1 s threshold would make this test crash the very tserver
  // it is asserting stays alive. Scaled by kTimeMultiplier so sanitizer builds, where everything
  // runs ~3x slower, keep proportional headroom.
  static constexpr int kThresholdSecs = 5;

  // When false, there is no DDL-commit broadcast, so the heartbeat is the only way a new catalog
  // version reaches a tserver that did not run the DDL.
  virtual bool UseObjectLocking() const { return true; }

  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgCatalogVersionTest::UpdateMiniClusterOptions(options);
    options->extra_master_flags.push_back("--enable_heartbeat_pg_catalog_versions_cache=true");
    options->extra_master_flags.push_back("--TEST_log_catalog_version_cache_events=true");

    // Object locking requires DDL transaction blocks and invalidation messages (cross-flag
    // validators in common_flags.cc). Invalidation messages matter without object locking too:
    // only with them does the committing backend call SetTserverCatalogMessageList, which is
    // what puts its own tserver ahead of the frozen cache.
    for (auto* flags : {&options->extra_master_flags, &options->extra_tserver_flags}) {
      ToggleDDLMode(*flags, /* use_legacy = */ !UseObjectLocking());
      flags->push_back("--ysql_yb_enable_invalidation_messages=true");
    }

    // Make the staleness check fire fast and deterministically, so the test does not have to wait
    // out the production window to observe a pre-fix crash.
    options->extra_tserver_flags.push_back(Format(
        "--ysql_stale_catalog_version_min_seconds=$0", kThresholdSecs * kTimeMultiplier));
    options->extra_tserver_flags.push_back(
        "--ysql_stale_catalog_version_random_extra_seconds=0");
  }
};

// Regression test for the tserver FATAL "Ignoring ysql db catalog version update: new version too
// old". While the master's catalog versions cache is stale, the DDL-commit
// ReleaseObjectLocksGlobal broadcast still reads pg_yb_catalog_version directly and pushes every
// tserver forward. If that broadcast does not also feed the cache, heartbeats keep reporting the
// stale version, and the tserver reads its own (correct, master-supplied) version as divergence
// and crashes.
//
// Restarting clears the tserver's map but not the master's cache, so the next DDL commit's
// broadcast re-establishes the same divergence. Whether it crashes a second time then depends on a
// quiet DDL gap exceeding a fresh random threshold.
//
// Before the fix this crashes a tserver a second or two after the first DDL below. After it, the
// broadcast installs its snapshot into the cache, so the heartbeat never regresses.
TEST_F(
    PgCatalogVersionFrozenCacheTest, BroadcastKeepsFrozenCacheFromCrashingTserver) {
  auto conn = ASSERT_RESULT(ConnectToDB(kYugabyteDatabase));
  ASSERT_OK(PrepareDBCatalogVersion(&conn));
  ASSERT_OK(conn.Execute("CREATE TABLE t (k INT PRIMARY KEY)"));

  // Let the cache populate at least once, so the freeze below leaves it populated-but-stale
  // rather than empty. An empty cache makes the heartbeat send no catalog versions at all, which
  // would not reproduce the divergence.
  auto cache_ready = cluster_->GetMasterLogWaiter("RefreshPgCatalogVersionCache: cache refreshed");
  ASSERT_OK(cache_ready.WaitFor(60s * kTimeMultiplier));

  // Freeze the cache against *every* refresh path. TEST_simulate_catalog_version_refresh_failure
  // is not sufficient here: it only stops the periodic task, while ysql_ddl_handler refreshes the
  // cache on demand at each DDL commit, so the cache would never actually fall behind the table.
  ASSERT_OK(cluster_->SetFlagOnMasters("TEST_pause_pg_catalog_versions_cache_refresh", "true"));

  const auto versions_before = ASSERT_RESULT(GetMasterCatalogVersionMap(&conn));

  // Advance the catalog version several times. Each DDL commit broadcasts the new version to all
  // tservers, moving them past whatever the frozen cache holds.
  constexpr int kNumDdls = 5;
  for (int i = 0; i != kNumDdls; ++i) {
    ASSERT_OK(conn.ExecuteFormat("ALTER TABLE t ADD COLUMN c$0 INT", i));
  }

  // The test's own precondition check: if pg_yb_catalog_version did not actually advance, nothing
  // could have pushed a tserver past the frozen cache and the scenario under test was never
  // reached. Failing here rather than passing vacuously is the point.
  const auto versions_after = ASSERT_RESULT(GetMasterCatalogVersionMap(&conn));
  const auto db_oid = ASSERT_RESULT(conn.FetchRow<PGOid>(
      "SELECT oid FROM pg_database WHERE datname = current_database()"));
  ASSERT_TRUE(versions_before.contains(db_oid) && versions_after.contains(db_oid))
      << "pg_yb_catalog_version has no row for db " << db_oid;
  ASSERT_GT(versions_after.at(db_oid).current_version,
            versions_before.at(db_oid).current_version)
      << "Catalog version did not advance across " << kNumDdls << " DDLs, so this test is not "
      << "exercising the bug";

  // No further DDL runs from here, so nothing resets the staleness window. Wait out several
  // multiples of the (already scaled) threshold, so a tserver that is going to abort has ample
  // opportunity to do so before the assertions below.
  SleepFor(1s * (kThresholdSecs + 10) * kTimeMultiplier);

  // The pre-fix failure mode is a tserver process aborting on tablet_server.cc's staleness check.
  cluster_->AssertNoCrashes();

  // And the cluster must still be usable: a fresh connection performs catalog reads, and DDL
  // still works, which would not hold if a tserver had been lost.
  auto conn2 = ASSERT_RESULT(ConnectToDB(kYugabyteDatabase));
  ASSERT_OK(conn2.Execute("ALTER TABLE t ADD COLUMN c_final INT"));
  ASSERT_OK(conn2.Fetch("SELECT * FROM t LIMIT 1"));
}

// Freezes the master's cache like the test above, but object locking is off, so there is no
// DDL-commit broadcast. Only the tserver that ran the DDL gets the new catalog version, and every
// heartbeat afterwards reports the frozen lower one. The staleness check must not abort on that:
// pg_yb_catalog_version does hold the newer version, the master has simply not re-read it.
class PgCatalogVersionFrozenCacheNoBroadcastTest : public PgCatalogVersionFrozenCacheTest {
 protected:
  bool UseObjectLocking() const override { return false; }
};

TEST_F(
    PgCatalogVersionFrozenCacheNoBroadcastTest, FrozenCacheDoesNotCrashTserverAfterLocalInstall) {
  auto conn = ASSERT_RESULT(ConnectToDB(kYugabyteDatabase));
  ASSERT_OK(PrepareDBCatalogVersion(&conn));
  ASSERT_OK(conn.Execute("CREATE TABLE t (k INT PRIMARY KEY)"));

  // The cache has to be populated before it is frozen. An empty one makes the heartbeat send no
  // catalog versions at all, so the tserver never sees a version lower than its own and no stale
  // episode ever starts.
  auto cache_ready = cluster_->GetMasterLogWaiter("RefreshPgCatalogVersionCache: cache refreshed");
  ASSERT_OK(cache_ready.WaitFor(60s * kTimeMultiplier));

  ASSERT_OK(cluster_->SetFlagOnMasters("TEST_pause_pg_catalog_versions_cache_refresh", "true"));

  // Unless a heartbeat reports a version below the one this tserver installed, the staleness
  // path is never entered and the rest of the test passes without exercising anything.
  LogWaiter stale_warning(
      cluster_->tablet_server(0), "catalog version update: new version too old");

  const auto versions_before = ASSERT_RESULT(GetMasterCatalogVersionMap(&conn));

  constexpr int kNumDdls = 5;
  for (int i = 0; i != kNumDdls; ++i) {
    ASSERT_OK(conn.ExecuteFormat("ALTER TABLE t ADD COLUMN c$0 INT", i));
  }

  // Precondition: without a real advance in pg_yb_catalog_version nothing puts this tserver ahead
  // of the frozen cache, and the test would pass vacuously.
  const auto versions_after = ASSERT_RESULT(GetMasterCatalogVersionMap(&conn));
  const auto db_oid = ASSERT_RESULT(conn.FetchRow<PGOid>(
      "SELECT oid FROM pg_database WHERE datname = current_database()"));
  ASSERT_TRUE(versions_before.contains(db_oid) && versions_after.contains(db_oid))
      << "pg_yb_catalog_version has no row for db " << db_oid;
  ASSERT_GT(versions_after.at(db_oid).current_version,
            versions_before.at(db_oid).current_version)
      << "Catalog version did not advance across " << kNumDdls << " DDLs, so this test is not "
      << "exercising the bug";

  // No more DDL from here, so nothing closes the staleness window: the tserver keeps receiving the
  // frozen version for several multiples of the threshold.
  SleepFor(1s * (kThresholdSecs + 10) * kTimeMultiplier);

  ASSERT_TRUE(stale_warning.IsEventOccurred())
      << "tserver never received a stale catalog version, so the check under test never ran";
  cluster_->AssertNoCrashes();

  // The tserver's version matches pg_yb_catalog_version exactly. That is what makes this
  // episode a stale master cache rather than a tserver that is ahead of pg_yb_catalog_version
  // itself. Index 0 is pg_ts, where the DDLs ran.
  ASSERT_EQ(ASSERT_RESULT(GetShmDBCatalogVersion(0, db_oid)),
            versions_after.at(db_oid).current_version);

  auto conn2 = ASSERT_RESULT(ConnectToDB(kYugabyteDatabase));
  ASSERT_OK(conn2.Execute("ALTER TABLE t ADD COLUMN c_final INT"));
  ASSERT_OK(conn2.Fetch("SELECT * FROM t LIMIT 1"));

  ASSERT_OK(cluster_->SetFlagOnMasters("TEST_pause_pg_catalog_versions_cache_refresh", "false"));
  WaitForCatalogVersionToPropagate();
  cluster_->AssertNoCrashes();
}

// The counterpart to the two tests above: they check that the staleness check tolerates a master
// that has stopped reading pg_yb_catalog_version, and this one checks that it still aborts when
// the master is reading normally and pg_yb_catalog_version really is behind. That case is
// #34074, where a PITR restore of one database drops an already-committed DDL transaction
// belonging to another, and the FATAL is the only signal that the write was lost.
class PgCatalogVersionStaleFatalTest : public PgCatalogVersionTest {
 protected:
  // Exact rather than random: the fixture zeroes the random extra seconds so the test does not
  // wait out the default [30, 180] s window.
  static constexpr int kThresholdSecs = 5;

  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgCatalogVersionTest::UpdateMiniClusterOptions(options);
    options->extra_master_flags.push_back("--enable_heartbeat_pg_catalog_versions_cache=true");
    options->extra_tserver_flags.push_back(Format(
        "--ysql_stale_catalog_version_min_seconds=$0", kThresholdSecs * kTimeMultiplier));
    options->extra_tserver_flags.push_back(
        "--ysql_stale_catalog_version_random_extra_seconds=0");
  }
};

TEST_F(PgCatalogVersionStaleFatalTest, TableBehindTserverCrashesTserver) {
  auto conn = ASSERT_RESULT(ConnectToDB(kYugabyteDatabase));
  ASSERT_OK(PrepareDBCatalogVersion(&conn));
  ASSERT_OK(conn.Execute("CREATE TABLE t (k INT PRIMARY KEY)"));
  ASSERT_OK(conn.Execute("ALTER TABLE t ADD COLUMN c1 INT"));
  WaitForCatalogVersionToPropagate();

  const auto db_oid = ASSERT_RESULT(conn.FetchRow<PGOid>(
      "SELECT oid FROM pg_database WHERE datname = current_database()"));

  // Move pg_yb_catalog_version below what the tservers hold.
  // yb_non_ddl_txn_for_sys_tables_allowed keeps the write itself from incrementing the version,
  // so the master keeps reading normally: its reported read time advances while its versions
  // stay behind. That is divergence, and it is what separates this case from a master that
  // stopped reading.
  ASSERT_OK(conn.ExecuteFormat(R"#(
BEGIN;
SET LOCAL yb_non_ddl_txn_for_sys_tables_allowed TO true;
UPDATE pg_catalog.pg_yb_catalog_version SET current_version = current_version - 1
    WHERE db_oid = $0;
COMMIT;
  )#", db_oid));

  ASSERT_OK(cluster_->WaitForTSToCrash(
      cluster_->tablet_server(0), (kThresholdSecs + 60) * 1s * kTimeMultiplier));
}

class PgCatalogVersionMasterCacheTest : public PgCatalogVersionTest {
 protected:
  // The tests restart the master right away. A bootstrap that has not finished by then runs its
  // CREATE TABLE after the restart, and that DDL's status report refreshes the catalog version
  // cache past the failure injection the tests rely on.
  void SetUp() override {
    PgCatalogVersionTest::SetUp();
    ASSERT_OK(WaitForListenNotifyBootstrap());
  }

  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgCatalogVersionTest::UpdateMiniClusterOptions(options);
    options->extra_master_flags.push_back("--enable_heartbeat_pg_catalog_versions_cache=true");
    options->extra_master_flags.push_back("--TEST_log_catalog_version_cache_events=true");

    // These tests observe the catalog-version cache being consulted on the read path via
    // CatalogVersionChecker (GetYsqlDBCatalogVersion). With object locking enabled,
    // CatalogVersionChecker short-circuits and never reads the catalog version, so the
    // cache is not exercised. Disable object locking to avoid this.
    ToggleDDLMode(options->extra_master_flags, /* use_legacy = */ true);
    ToggleDDLMode(options->extra_tserver_flags, /* use_legacy = */ true);
  }
};

// Verify that once the catalog version cache is warm, reads on the master's tserver
// interface (which call GetYsqlDBCatalogVersion) are served from the in-memory cache
// without hitting the sys catalog on disk.
TEST_F(
    PgCatalogVersionMasterCacheTest,
    YB_DISABLE_TEST_IN_SANITIZERS(CatalogVersionCacheUsedOnReadPath)) {
  auto conn = ASSERT_RESULT(ConnectToDB(kYugabyteDatabase));
  ASSERT_OK(PrepareDBCatalogVersion(&conn));
  cluster_->Shutdown();
  for (size_t i = 0; i != cluster_->num_masters(); ++i) {
    cluster_->master(i)->mutable_flags()->push_back(
        "--enable_heartbeat_pg_catalog_versions_cache=true");
    cluster_->master(i)->mutable_flags()->push_back("--TEST_log_catalog_version_cache_events=true");
  }
  ASSERT_OK(cluster_->Restart());

  // Wait for the background task to populate the cache at least once.
  auto cache_ready = cluster_->GetMasterLogWaiter("RefreshPgCatalogVersionCache: cache refreshed");
  ASSERT_OK(cache_ready.WaitFor(30s * kTimeMultiplier));

  // Arm both watchers BEFORE running any catalog reads. LogWaiter is edge-triggered:
  // events emitted before construction are invisible to the watcher.
  auto miss_watcher = cluster_->GetMasterLogWaiter("GetYsqlDBCatalogVersion: cache miss");
  auto hit_watcher = cluster_->GetMasterLogWaiter("GetYsqlDBCatalogVersion: cache hit");

  // New connections always read pg_authid and related catalog tables during auth,
  // unconditionally issuing Read RPCs to the sys catalog tablet on the master.
  // A catalog-heavy query makes the cache benefit even more visible.
  conn = ASSERT_RESULT(ConnectToDB(kYugabyteDatabase));
  ASSERT_OK(conn.Fetch("SELECT * FROM pg_class LIMIT 1"));

  // Confirm the cache was used.
  ASSERT_OK(hit_watcher.WaitFor(10s * kTimeMultiplier));
  ASSERT_FALSE(miss_watcher.IsEventOccurred())
      << "Cache miss observed: GetYsqlDBCatalogVersion read from disk even though cache was warm";
}

// Verify that when the cache refresh is injected to fail (cache stays uninitialized),
// reads fall back to the slow disk path. After the failure is cleared and the cache
// is repopulated, reads return to using the cache.
TEST_F(
    PgCatalogVersionMasterCacheTest,
    YB_DISABLE_TEST_IN_SANITIZERS(CatalogVersionCacheFallbackOnRefreshFailure)) {
  auto conn = ASSERT_RESULT(ConnectToDB(kYugabyteDatabase));
  ASSERT_OK(PrepareDBCatalogVersion(&conn));

  // Start with failure injection so the cache is never populated (stays nullopt).
  cluster_->Shutdown();
  for (size_t i = 0; i != cluster_->num_masters(); ++i) {
    cluster_->master(i)->mutable_flags()->push_back(
        "--enable_heartbeat_pg_catalog_versions_cache=true");
    cluster_->master(i)->mutable_flags()->push_back("--TEST_log_catalog_version_cache_events=true");
    cluster_->master(i)->mutable_flags()->push_back(
        "--TEST_simulate_catalog_version_refresh_failure=true");
  }
  ASSERT_OK(cluster_->Restart());

  // Phase A: cache never initialized, slow path expected.

  // Arm both watchers before any reads. LogWaiter is edge-triggered: events emitted
  // before construction are invisible to the watcher.
  auto hit_watcher_a = cluster_->GetMasterLogWaiter("GetYsqlDBCatalogVersion: cache hit");
  auto miss_watcher_a = cluster_->GetMasterLogWaiter("GetYsqlDBCatalogVersion: cache miss");

  conn = ASSERT_RESULT(ConnectToDB(kYugabyteDatabase));
  ASSERT_OK(conn.Fetch("SELECT * FROM pg_class LIMIT 1"));

  // Wait for a miss confirming the slow path was taken.
  ASSERT_OK(miss_watcher_a.WaitFor(10s * kTimeMultiplier));
  ASSERT_FALSE(hit_watcher_a.IsEventOccurred())
      << "Unexpected cache hit: cache should not be warm with failure injection enabled";

  // Phase B: disable failure injection, cache populates, fast path resumes.

  ASSERT_OK(cluster_->SetFlagOnMasters("TEST_simulate_catalog_version_refresh_failure", "false"));

  // Wait for the background task to succeed and populate the cache.
  auto cache_ready = cluster_->GetMasterLogWaiter("RefreshPgCatalogVersionCache: cache refreshed");
  ASSERT_OK(cache_ready.WaitFor(30s * kTimeMultiplier));

  // Arm both watchers before the next read. LogWaiter is edge-triggered: events emitted
  // before construction (including those from ConnectToDB auth) are invisible to the watcher.
  auto miss_watcher_b = cluster_->GetMasterLogWaiter("GetYsqlDBCatalogVersion: cache miss");
  auto hit_watcher_b = cluster_->GetMasterLogWaiter("GetYsqlDBCatalogVersion: cache hit");

  conn = ASSERT_RESULT(ConnectToDB(kYugabyteDatabase));
  ASSERT_OK(conn.Fetch("SELECT * FROM pg_class LIMIT 1"));

  // Confirm cache is now used.
  ASSERT_OK(hit_watcher_b.WaitFor(10s * kTimeMultiplier));
  ASSERT_FALSE(miss_watcher_b.IsEventOccurred())
      << "Cache miss after recovery: cache should be warm after failure injection was cleared";
}

// A master leader stepdown resets the leader's cached catalog versions and invalidation messages,
// and must reset the cached fingerprint with them: it is what the next refresh compares the
// catalog versions read from disk against to decide whether to re-read
// pg_yb_invalidation_messages. Left stale, a refresh that runs after the master regains
// leadership with no DDL in between concludes nothing changed and keeps serving heartbeats out of
// an empty invalidation messages cache, so a tserver that missed the last catalog version bump
// gets that version with no messages and its backends fall back to a full catalog cache refresh.
class PgCatalogVersionMasterFailoverTest : public PgCatalogVersionTest {
 protected:
  // The node the DDL runs on updates its own tserver directly at commit time, so the catalog
  // cache refresh under test has to be observed from a different node.
  static constexpr size_t kDdlTs = 0;
  static constexpr size_t kObserverTs = 1;

  int GetNumMasters() const override { return 3; }

  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgCatalogVersionTest::UpdateMiniClusterOptions(options);
    options->extra_master_flags.push_back("--TEST_log_catalog_version_cache_events=true");
    for (auto* flags : {&options->extra_master_flags, &options->extra_tserver_flags}) {
      flags->push_back("--ysql_yb_enable_invalidation_messages=true");
      flags->push_back("--log_ysql_catalog_versions=true");
      // With object locking, releasing the DDL's exclusive lock pushes catalog versions and
      // invalidation messages from the master to every tserver, bypassing the heartbeat. This
      // test needs the heartbeat to be the only path that carries them to the observer node.
      ToggleDDLMode(*flags, /* use_legacy = */ true);
    }
  }
};

TEST_F(PgCatalogVersionMasterFailoverTest,
       YB_DISABLE_TEST_IN_SANITIZERS(InvalMessagesAfterMasterLeaderFailover)) {
  auto conn_ddl = ASSERT_RESULT(ConnectToTs(*cluster_->tablet_server(kDdlTs)));
  auto conn_observer = ASSERT_RESULT(ConnectToTs(*cluster_->tablet_server(kObserverTs)));
  ASSERT_OK(conn_ddl.Execute("CREATE TABLE foo(id INT PRIMARY KEY)"));
  ASSERT_OK(conn_ddl.Execute("INSERT INTO foo VALUES(1)"));
  WaitForCatalogVersionToPropagate();

  // Bring conn_observer up to date with the CREATE TABLE so that the only catalog cache refresh
  // it does from here on is the one caused by the ALTER TABLE below.
  ASSERT_EQ(ASSERT_RESULT(conn_observer.FetchAllAsString("SELECT * FROM foo")), "1");
  const auto full_refreshes_before = GetInt64MetricsHelper("CatCacheRefresh", kObserverTs);
  const auto delta_refreshes_before = GetInt64MetricsHelper("CatCacheDeltaRefresh", kObserverTs);

  // Cut the observer node off from the master leader, so that it can only learn about the DDL
  // below after the failover has completed.
  auto* const observer_ts = cluster_->tablet_server(kObserverTs);
  ASSERT_OK(cluster_->SetFlag(observer_ts, "TEST_tserver_disable_heartbeat", "true"));

  auto* const old_leader = cluster_->GetLeaderMaster();
  ASSERT_OK(conn_ddl.Execute("ALTER TABLE foo ADD COLUMN value TEXT"));

  // The leader has to cache the DDL's catalog versions before it steps down: its stale
  // fingerprint only matches what the post-failover refresh reads back from disk if it was
  // computed after the DDL.
  WaitForCatalogVersionToPropagate();

  // Fail over away from the leader and back. The first stepdown makes it reset its caches, the
  // second one puts it back in charge of serving heartbeats with catalog versions that have not
  // changed since the reset.
  // Note that a daemon only holds one log listener at a time, so the two waiters must not
  // overlap. The refresh waiter cannot fire early: the old leader stops refreshing at the reset
  // and only starts again once it is the leader.
  {
    auto reset_waiter = LogWaiter(old_leader, "PgCatalogVersionsCache: reset");
    ASSERT_OK(cluster_->StepDownMasterLeaderAndWaitForNewLeader());
    ASSERT_OK(reset_waiter.WaitFor(30s * kTimeMultiplier));
  }
  auto refresh_waiter = LogWaiter(old_leader, "RefreshPgCatalogVersionCache: cache refreshed");
  ASSERT_OK(cluster_->StepDownMasterLeaderAndWaitForNewLeader(old_leader->uuid()));
  ASSERT_OK(refresh_waiter.WaitFor(30s * kTimeMultiplier));

  ASSERT_OK(cluster_->SetFlag(observer_ts, "TEST_tserver_disable_heartbeat", "false"));

  // conn_observer refreshes its catalog cache on its first query after the restored leader has
  // sent the new catalog version to the observer node. Queries that run before that do not
  // refresh, so polling here does not perturb the refresh counts. Poll with a query whose result
  // shape does not depend on foo: a "SELECT * FROM foo" that races the refresh fails in libpq
  // with "unexpected field count", because its row description is built from the pre-refresh
  // relcache while its rows come from the post-refresh one.
  int64_t full_refreshes_after = 0;
  int64_t delta_refreshes_after = 0;
  ASSERT_OK(WaitFor([&]() -> Result<bool> {
    RETURN_NOT_OK(conn_observer.FetchAllAsString("SELECT 1"));
    full_refreshes_after = GetInt64MetricsHelper("CatCacheRefresh", kObserverTs);
    delta_refreshes_after = GetInt64MetricsHelper("CatCacheDeltaRefresh", kObserverTs);
    return full_refreshes_after + delta_refreshes_after >
           full_refreshes_before + delta_refreshes_before;
  }, 60s * kTimeMultiplier, "observer to refresh its catalog cache"));

  // The refresh must have been incremental. With a stale fingerprint the restored leader keeps
  // an empty invalidation messages cache, so it sends the observer node the new catalog version
  // without the messages that go with it, and conn_observer has to refresh in full instead.
  EXPECT_EQ(full_refreshes_after - full_refreshes_before, 0)
      << "conn_observer did a full catalog cache refresh: the master leader sent the new catalog "
      << "version without its invalidation messages";
  EXPECT_GE(delta_refreshes_after - delta_refreshes_before, 1);

  // The refresh brought in the DDL: conn_observer now sees the new column.
  ASSERT_EQ(ASSERT_RESULT(conn_observer.FetchAllAsString("SELECT * FROM foo")), "1, NULL");
}

// Test CREATE TABLE (global + breaking via event-trigger REVOKE + ALTER ROLE)
// executed inside a plpgsql function, racing with a concurrent non-breaking
// ANALYZE.
//
// Customer-shaped race:
//   1. Function starts; session local catalog version is x.
//   2. Concurrent ANALYZE commits version x + 1 (non-breaking).
//   3. CREATE TABLE inside the function increments all DB catalog versions as
//      breaking and gets x + 2 back instead of x + 1.
//   4. YbCheckNewLocalCatalogVersionOptimization refuses to jump x -> x + 2
//      (would skip x + 1's inval messages), so local stays at x
//      ("skipped optimization, local catalog version ... kept at x, new ... x+2").
//   5. Still inside the function, following DML sends RPCs with version x.
//
// Behavior depends on whether object locking / transactional DDL are enabled
// (and thus whether AcceptInvalidationMessages can mid-txn refresh):
//
// * Debug builds (object locking off by default): no mid-txn catalog refresh.
//   YBCheckSharedCatalogCacheVersion is a no-op inside a transaction. Local
//   stays at x; tservers reject following DML with breaking version x + 2
//   (the session's own CREATE TABLE), e.g.
//   "The catalog snapshot used for this transaction has been invalidated".
//
// * Release builds (object locking and transactional DDL on): lock acquisition
//   calls AcceptInvalidationMessages, which can mid-txn refresh local x -> x + 1
//   from ANALYZE before/around CREATE TABLE's bump. CREATE TABLE then gets
//   x + 2 with local already at x + 1, so
//   YbCheckNewLocalCatalogVersionOptimization applies (no "skipped optimization"
//   log) and following DML succeeds.
TEST_F(PgCatalogVersionTest, CreateTableGlobalBreakingRaceWithAnalyze) {
  RestartClusterWithInvalMessageEnabled({"--ysql_enable_auto_analyze=false"});

  auto* ts = cluster_->tablet_server(0);
  pg_ts = ts;
  auto conn = ASSERT_RESULT(ConnectToDB(kYugabyteDatabase));

  ASSERT_OK(conn.Execute("SET yb_enable_replication_commands = true"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION app_cdc_publication"));
  ASSERT_OK(conn.Execute("CREATE ROLE test_trigger_role"));
  ASSERT_OK(conn.Execute("CREATE TABLE dml_target(id INT PRIMARY KEY, val TEXT)"));
  ASSERT_OK(conn.Execute(
      "INSERT INTO dml_target SELECT i, 'v' FROM generate_series(1, 10) i"));

  // Event trigger: REVOKE => breaking, ALTER ROLE IN DATABASE => global, so the
  // outer CREATE TABLE becomes a global + breaking catalog version increment.
  ASSERT_OK(conn.Execute(R"#(
CREATE OR REPLACE FUNCTION auto_add_table_to_publication()
RETURNS event_trigger AS $$
DECLARE
    obj RECORD;
    cur_user TEXT;
    cur_db TEXT;
BEGIN
    SELECT session_user, current_database() INTO cur_user, cur_db;

    FOR obj IN SELECT * FROM pg_event_trigger_ddl_commands()
               WHERE command_tag = 'CREATE TABLE'
               AND object_type = 'table' LOOP

        IF obj.schema_name NOT IN ('pg_catalog', 'information_schema', 'pg_toast')
        THEN
            RAISE NOTICE 'Executing REVOKE and ALTER ROLE on % inside event trigger',
                         obj.object_identity;

            -- 1. REVOKE sets is_breaking = true
            EXECUTE format('REVOKE ALL ON TABLE %s FROM test_trigger_role',
                           obj.object_identity);

            -- 2. ALTER ROLE IN DATABASE sets is_global = true (pg_db_role_setting)
            EXECUTE format(
                'ALTER ROLE %I IN DATABASE %I SET work_mem = ''64MB''',
                cur_user, cur_db);

            -- 3. Add to publication
            EXECUTE format('ALTER PUBLICATION app_cdc_publication ADD TABLE %s',
                           obj.object_identity);
        END IF;

    END LOOP;
END;
$$ LANGUAGE plpgsql;
  )#"));

  ASSERT_OK(conn.Execute(R"#(
CREATE TABLE orders_partitioned (
    order_id INT,
    order_date DATE,
    amount NUMERIC,
    PRIMARY KEY (order_id, order_date)
) PARTITION BY RANGE (order_date);
  )#"));

  ASSERT_OK(conn.Execute(R"#(
CREATE EVENT TRIGGER trg_auto_add_table_to_pub
ON ddl_command_end
WHEN TAG IN ('CREATE TABLE')
EXECUTE FUNCTION auto_add_table_to_publication();
  )#"));

  // plpgsql function that runs CREATE TABLE then DML in the same call.
  // ANALYZE must finish *before* CREATE TABLE starts: overlapping ANALYZE with
  // CREATE TABLE's open DDL commit contends on pg_yb_catalog_version and yields
  // "could not serialize access due to concurrent update" instead of the
  // catalog version mismatch. Sleep first so ANALYZE can commit x+1; then
  // CREATE TABLE (local still x, no mid-txn refresh) gets x+2 back.
  const int kSleepSec = 5 * kTimeMultiplier;
  const std::string create_partition_sql =
R"#(
CREATE OR REPLACE FUNCTION create_partition_and_dml()
RETURNS void AS $$
DECLARE
    cnt INT;
BEGIN
    -- LOG (not NOTICE): NOTICE is below default log_min_messages=WARNING.
    RAISE LOG 'create_partition_and_dml: waiting for concurrent ANALYZE';
    PERFORM pg_sleep()#" + std::to_string(kSleepSec) +
R"#();
    CREATE TABLE orders_y2026m08 PARTITION OF orders_partitioned
        FOR VALUES FROM ('2026-08-01') TO ('2026-09-01');

    -- DML still uses local catalog version x; tservers already have breaking
    -- version x+2 from the CREATE TABLE above.
    SELECT count(*) INTO cnt FROM dml_target;
    INSERT INTO dml_target VALUES (100 + cnt, 'from_function');
    INSERT INTO orders_y2026m08 VALUES (1, '2026-08-15', 10.0);
    PERFORM count(*) FROM orders_y2026m08;
END;
$$ LANGUAGE plpgsql;
)#";
  ASSERT_OK(conn.Execute(create_partition_sql));

  auto conn_create = ASSERT_RESULT(ConnectToDB(kYugabyteDatabase));
  auto conn_analyze = ASSERT_RESULT(ConnectToDB(kYugabyteDatabase));
  ASSERT_OK(conn_create.Execute("SET yb_max_query_layer_retries = 0"));

  TestThreadHolder thread_holder;
  Status fn_status;
  auto waiter = LogWaiter(ts, "create_partition_and_dml: waiting for concurrent ANALYZE");
  thread_holder.AddThreadFunctor([&conn_create, &fn_status] {
    // Use Fetch: SELECT returns a row; Execute rejects PGRES_TUPLES_OK.
    fn_status = ResultToStatus(conn_create.Fetch("SELECT create_partition_and_dml()"));
  });

  // Wait until the function is inside pg_sleep (before CREATE TABLE), then run
  // ANALYZE so it commits x+1 with no open DDL txn to conflict with.
  ASSERT_OK(waiter.WaitFor(30s));
  ASSERT_OK(conn_analyze.Execute("ANALYZE dml_target"));
  // Let ANALYZE's non-breaking x+1 commit/propagate before CREATE TABLE runs.
  SleepFor(1s * kTimeMultiplier);

  thread_holder.Stop();
  if (IsObjectLockingEnabled()) {
    // Object locking refreshes the local catalog version on each lock acquisition,
    // which absorbs ANALYZE's x + 1 before/around CREATE TABLE's bump.
    ASSERT_OK(fn_status);

    auto row_count = ASSERT_RESULT(
        conn_create.FetchRow<PGUint64>("SELECT count(*) FROM orders_y2026m08"));
    ASSERT_EQ(row_count, 1);
  } else {
    // Without object locking, there is no mid-txn refresh and the DML after
    // CREATE TABLE fails with a catalog version mismatch.
    ASSERT_NOK_STR_CONTAINS(
        fn_status,
        "The catalog snapshot used for this transaction has been invalidated");
  }
}

} // namespace pgwrapper
} // namespace yb
