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

#include <filesystem>
#include <fstream>
#include <sstream>

#include "yb/integration-tests/upgrade-tests/ysql_major_upgrade_test_base.h"

#include "yb/util/env_util.h"
#include "yb/util/logging_test_util.h"
#include "yb/util/test_util.h"
#include "yb/yql/pgwrapper/libpq_utils.h"

namespace yb {

namespace {

// An extension to carry through a YSQL major upgrade. All of them share one upgrade, since each
// upgrade takes over a minute.
struct ExtensionUpgradeCase {
  std::string name;
  std::function<void()> setup;
  std::function<void()> check_before_upgrade = [] {};
  // Runs once yb-tserver kMixedModeTserverPg15 is on PG15 and the other yb-tservers are on PG11.
  std::function<void()> check_in_mixed_mode = [] {};
  std::function<void()> check_after_upgrade = [] {};
};

}  // namespace

class YsqlMajorExtensionUpgradeTest : public YsqlMajorUpgradeTestBase {
 public:
  YsqlMajorExtensionUpgradeTest() = default;

  void SetUpOptions(ExternalMiniClusterOptions& opts) override {
    opts.extra_tserver_flags.push_back(Format(
        "--ysql_pg_conf_csv=\"shared_preload_libraries=passwordcheck,pg_stat_monitor,anon\""));
    opts.extra_tserver_flags.push_back("--enable_pg_cron=true");
    opts.extra_master_flags.push_back("--enable_pg_cron=true");
    // TODO: Exclude passwordcheck for now, as upgrade fails with it enabled. Add separate test for
    // passwordcheck (see GH#26618).
    opts.extra_master_flags.push_back(Format(
        "--ysql_pg_conf_csv=\"shared_preload_libraries=pg_stat_monitor,anon\""));
    YsqlMajorUpgradeTestBase::SetUpOptions(opts);
  }

 protected:
  Result<pgwrapper::PGConn> ConnectToDb(
      const std::string& db_name, std::optional<size_t> ts_id,
      const std::string& user = "postgres") {
    return cluster_->ConnectToDB(db_name, ts_id, /*simple_query_protocol=*/false, user);
  }

  void TestUpgrade(const std::vector<ExtensionUpgradeCase>& cases) {
    const auto for_each_case = [&cases](const auto& step) {
      for (const auto& c : cases) {
        SCOPED_TRACE(c.name);
        ASSERT_NO_FATALS(step(c));
      }
    };
    ASSERT_NO_FATALS(for_each_case([](const auto& c) { c.setup(); }));
    ASSERT_NO_FATALS(for_each_case([](const auto& c) { c.check_before_upgrade(); }));
    ASSERT_OK(UpgradeClusterToMixedMode());
    ASSERT_NO_FATALS(for_each_case([](const auto& c) { c.check_in_mixed_mode(); }));
    ASSERT_OK(FinalizeUpgradeFromMixedMode());
    ASSERT_NO_FATALS(for_each_case([](const auto& c) { c.check_after_upgrade(); }));
  }

  ExtensionUpgradeCase Simple() {
    return {
      .name = "Simple",
      .setup = [this] {
        for (const auto& extension : {"sslinfo", "tablefunc", "\"uuid-ossp\"", "hll",
                                      "pg_partman", "pg_cron", "pgaudit", "cube",
                                      "earthdistance"}) {
          ASSERT_OK(ExecuteStatement(Format("CREATE EXTENSION $0", extension)));
        }
      },
      .check_after_upgrade = [this] {
        // pg_upgrade's ALTER EXTENSION UPDATE takes pg_partman through its update scripts.
        auto conn = ASSERT_RESULT(cluster_->ConnectToDB());
        ASSERT_TRUE(ASSERT_RESULT(conn.FetchRow<bool>(
            "SELECT extversion = default_version FROM pg_extension "
            "JOIN pg_available_extensions ON name = extname WHERE extname = 'pg_partman'")));
      },
    };
  }

  // An extension whose objects behave the same on PG11 and PG15.
  ExtensionUpgradeCase UnchangedCase(
      std::string name, std::string extension, std::function<void(pgwrapper::PGConn&)> check) {
    auto check_query = [this, check](std::optional<size_t> tserver_idx) {
      auto conn = ASSERT_RESULT(CreateConnToTs(tserver_idx));
      ASSERT_NO_FATALS(check(conn));
    };
    return {
      .name = std::move(name),
      .setup = [this, extension] {
        ASSERT_OK(ExecuteStatement(Format("CREATE EXTENSION $0", extension)));
      },
      .check_before_upgrade = [check_query] { ASSERT_NO_FATALS(check_query(kAnyTserver)); },
      .check_in_mixed_mode = [check_query] {
        ASSERT_NO_FATALS(check_query(kMixedModeTserverPg15));
        ASSERT_NO_FATALS(check_query(kMixedModeTserverPg11));
      },
      .check_after_upgrade = [check_query] {
        ASSERT_NO_FATALS(check_query(kMixedModeTserverPg11));
      },
    };
  }

  // An extension whose newer version adds an object, which `query` uses. The query only works on
  // PG15 yb-tservers, and on the PG11 ones once the upgrade is finalized.
  ExtensionUpgradeCase NewObjectCase(
      std::string name, std::string extension, std::string query, std::string missing_error,
      std::function<void(pgwrapper::PGConn&)> check_result) {
    auto check_query = [this, query, missing_error, check_result](
        std::optional<size_t> tserver_idx, bool should_fail) {
      auto conn = ASSERT_RESULT(CreateConnToTs(tserver_idx));
      if (should_fail) {
        ASSERT_NOK_STR_CONTAINS(conn.Execute(query), missing_error);
      } else {
        ASSERT_NO_FATALS(check_result(conn));
      }
    };
    return {
      .name = std::move(name),
      .setup = [this, extension] {
        ASSERT_OK(ExecuteStatement(Format("CREATE EXTENSION $0", extension)));
      },
      .check_before_upgrade = [check_query] {
        ASSERT_NO_FATALS(check_query(kAnyTserver, /*should_fail=*/true));
      },
      .check_in_mixed_mode = [check_query] {
        ASSERT_NO_FATALS(check_query(kMixedModeTserverPg15, /*should_fail=*/false));
        ASSERT_NO_FATALS(check_query(kMixedModeTserverPg11, /*should_fail=*/true));
      },
      .check_after_upgrade = [check_query] {
        ASSERT_NO_FATALS(check_query(kMixedModeTserverPg11, /*should_fail=*/false));
      },
    };
  }

  ExtensionUpgradeCase HStore() {
    static const auto kQuery =
        "SELECT hstore_hash_extended('\"a key\" =>1'::hstore, 0),"
        "hstore_hash_extended('\"a key\" =>1'::hstore, 1)";
    return NewObjectCase(
        "HStore", "hstore", kQuery,
        "function hstore_hash_extended(hstore, integer) does not exist",
        [](pgwrapper::PGConn& conn) {
          auto result = ASSERT_RESULT((conn.FetchRows<int64_t, int64_t>(kQuery)));
          ASSERT_FALSE(result.empty());
        });
  }

  // pg_upgrade updates citext from 1.6 to 1.8-yb-1.0, whose default lsm operator class makes
  // grouping and sorting use citext's comparison instead of comparing bytes (#36118).
  ExtensionUpgradeCase Citext() {
    static const auto kVersion = "SELECT extversion FROM pg_extension WHERE extname = 'citext'";
    static const auto kNumGroups = "SELECT count(DISTINCT name) FROM citext_t";
    auto check = [this](std::optional<size_t> tserver_idx, const std::string& version,
                        int64_t groups) {
      auto conn = ASSERT_RESULT(CreateConnToTs(tserver_idx));
      ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<std::string>(kVersion)), version);
      ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int64_t>(kNumGroups)), groups);
    };
    return {
      .name = "Citext",
      .setup = [this] {
        ASSERT_OK(ExecuteStatements({
            "CREATE EXTENSION citext",
            "CREATE TABLE citext_t (id int PRIMARY KEY, name citext)",
            "INSERT INTO citext_t VALUES (1, 'b'), (2, 'A'), (3, 'a'), (4, 'B')"}));
      },
      .check_before_upgrade = [check] { ASSERT_NO_FATALS(check(kAnyTserver, "1.6", 4)); },
      .check_in_mixed_mode = [check] {
        ASSERT_NO_FATALS(check(kMixedModeTserverPg15, "1.8-yb-1.0", 2));
        ASSERT_NO_FATALS(check(kMixedModeTserverPg11, "1.6", 4));
      },
      .check_after_upgrade = [check] {
        ASSERT_NO_FATALS(check(kMixedModeTserverPg11, "1.8-yb-1.0", 2));
      },
    };
  }

  ExtensionUpgradeCase PostgresFdw() {
    static const auto kQuery = "SELECT server_name FROM postgres_fdw_get_connections() ORDER BY 1;";
    return NewObjectCase(
        "PostgresFdw", "postgres_fdw", kQuery,
        "function postgres_fdw_get_connections() does not exist",
        [](pgwrapper::PGConn& conn) {
          auto result = ASSERT_RESULT((conn.FetchRows<std::string>(kQuery)));
          ASSERT_VECTORS_EQ(result, (decltype(result){}));
        });
  }

  ExtensionUpgradeCase HypoPG() {
    static const auto kQuery = "SELECT COUNT(*) FROM hypopg_hidden_indexes();";
    return NewObjectCase(
        "HypoPG", "hypopg", kQuery, "function hypopg_hidden_indexes() does not exist",
        [](pgwrapper::PGConn& conn) {
          auto result = ASSERT_RESULT((conn.FetchRows<pgwrapper::PGUint64>(kQuery)));
          ASSERT_VECTORS_EQ(result, (decltype(result){0}));
        });
  }

  ExtensionUpgradeCase Orafce() {
    static const auto kQueryNew = "SELECT oracle.greatest(10, 20, 30) AS result";
    auto c = NewObjectCase(
        "Orafce", "orafce", kQueryNew,
        "function oracle.greatest(integer, integer, integer) does not exist",
        [](pgwrapper::PGConn& conn) {
          auto result_new = ASSERT_RESULT(conn.FetchRows<int>(kQueryNew));
          ASSERT_VECTORS_EQ(result_new, (decltype(result_new){30}));
        });
    // The objects that the old version already had keep working everywhere.
    auto check_old_objects = [this](std::optional<size_t> tserver_idx) {
      auto conn = ASSERT_RESULT(CreateConnToTs(tserver_idx));
      auto res = ASSERT_RESULT(conn.FetchRows<std::string>("SELECT * FROM oracle.user_tables"));
      ASSERT_FALSE(res.empty());
    };
    c.check_before_upgrade = [check_old_objects, check = c.check_before_upgrade] {
      ASSERT_NO_FATALS(check_old_objects(kAnyTserver));
      ASSERT_NO_FATALS(check());
    };
    c.check_in_mixed_mode = [check_old_objects, check = c.check_in_mixed_mode] {
      ASSERT_NO_FATALS(check_old_objects(kMixedModeTserverPg15));
      ASSERT_NO_FATALS(check_old_objects(kMixedModeTserverPg11));
      ASSERT_NO_FATALS(check());
    };
    c.check_after_upgrade = [check_old_objects, check = c.check_after_upgrade] {
      ASSERT_NO_FATALS(check_old_objects(kMixedModeTserverPg11));
      ASSERT_NO_FATALS(check());
    };
    return c;
  }

  ExtensionUpgradeCase FuzzyStrMatch() {
    return UnchangedCase("FuzzyStrMatch", "fuzzystrmatch", [](pgwrapper::PGConn& conn) {
      auto result = ASSERT_RESULT((conn.FetchRows<std::string>("SELECT soundex('hello world!');")));
      ASSERT_VECTORS_EQ(result, (decltype(result){{"H464"}}));
    });
  }

  ExtensionUpgradeCase PgCrypto() {
    return UnchangedCase("PgCrypto", "pgcrypto", [](pgwrapper::PGConn& conn) {
      auto result = ASSERT_RESULT((conn.FetchRows<std::string>(
          "select encode(decrypt(encrypt('foo', '0123456', '3des'), '0123456', '3des'), "
          "'escape');")));
      ASSERT_VECTORS_EQ(result, (decltype(result){"foo"}));
    });
  }

  ExtensionUpgradeCase YbYcqlUtils() {
    return UnchangedCase("YbYcqlUtils", "yb_ycql_utils", [](pgwrapper::PGConn& conn) {
      auto result = ASSERT_RESULT((conn.FetchRows<pgwrapper::PGUint64>(
          "SELECT COUNT(*) FROM ycql_stat_statements;")));
      ASSERT_FALSE(result.empty());
    });
  }

  ExtensionUpgradeCase FileFdw() {
    const auto test_file_1 = JoinPathSegments(env_util::GetRootDir("postgres_build"),
      "postgres_build/contrib/file_fdw/data/list1.csv");
    const auto test_file_2 = JoinPathSegments(env_util::GetRootDir("postgres_build"),
      "postgres_build/contrib/file_fdw/data/list2.csv");
    auto check_query = [this](std::optional<size_t> tserver_idx) {
      auto conn = ASSERT_RESULT(CreateConnToTs(tserver_idx));
      auto result = ASSERT_RESULT(
          (conn.FetchRows<int, std::string>("SELECT * FROM sample_data_foreign")));
      ASSERT_VECTORS_EQ(result, (decltype(result){{1, "foo"}, {1, "bar"}}));
    };
    return {
      .name = "FileFdw",
      .setup = [this, test_file_1] {
        ASSERT_OK(ExecuteStatements({
          "CREATE EXTENSION file_fdw",
          "CREATE SERVER file_server FOREIGN DATA WRAPPER file_fdw",
          "CREATE FOREIGN DATA WRAPPER file_fdw2 HANDLER file_fdw_handler "
          "VALIDATOR file_fdw_validator",
          Format("CREATE FOREIGN TABLE sample_data_foreign(id integer, name text) "
                 "SERVER file_server OPTIONS (format 'csv', delimiter ',', filename '$0')",
                 test_file_1),
        }));
      },
      .check_before_upgrade = [check_query] { ASSERT_NO_FATALS(check_query(kAnyTserver)); },
      .check_in_mixed_mode = [check_query] {
        ASSERT_NO_FATALS(check_query(kMixedModeTserverPg15));
        ASSERT_NO_FATALS(check_query(kMixedModeTserverPg11));
      },
      .check_after_upgrade = [this, check_query, test_file_2] {
        ASSERT_NO_FATALS(check_query(kMixedModeTserverPg11));
        auto conn = ASSERT_RESULT(CreateConnToTs(2));
        ASSERT_OK(conn.ExecuteFormat(
            "CREATE FOREIGN TABLE sample_data_foreign2(id integer, name text) "
            "SERVER file_server OPTIONS (format 'csv', delimiter ',', filename '$0')",
            test_file_2));
        auto result = ASSERT_RESULT(
            (conn.FetchRows<int, std::string>("SELECT * FROM sample_data_foreign2")));
        ASSERT_VECTORS_EQ(result, (decltype(result){{2, "baz"}, {2, "qux"}}));
      },
    };
  }

  ExtensionUpgradeCase PasswordCheck() {
    return {
      .name = "PasswordCheck",
      .setup = [this] { ASSERT_OK(ExecuteStatement("CREATE USER user1")); },
      .check_after_upgrade = [this] {
        auto conn = ASSERT_RESULT(CreateConnToTs(0));
        ASSERT_NOK_STR_CONTAINS(
            conn.Execute("ALTER USER user1 PASSWORD 'xyzuser1';"),
            "password must not contain user name");
      },
    };
  }

  ExtensionUpgradeCase PgHintPlan() {
    static const std::vector<std::string> kTables = {"t_hint", "t_hint2", "t_hint3"};
    auto check_query = [this](std::optional<size_t> tserver_idx, size_t expected_count) {
      auto conn = ASSERT_RESULT(CreateConnToTs(tserver_idx));
      ASSERT_OK(conn.Execute("SET pg_hint_plan.enable_hint_table=on"));
      for (size_t i = 0; i < expected_count; ++i) {
        ASSERT_TRUE(ASSERT_RESULT(conn.HasIndexScan(Format("SELECT a FROM $0", kTables[i]))));
      }
      auto result = ASSERT_RESULT((conn.FetchRows<pgwrapper::PGUint64>(
        "SELECT count(*) FROM hint_plan.hints")));
      ASSERT_VECTORS_EQ(result, (decltype(result){expected_count}));
    };
    auto get_hints_table_oid = [this](size_t tserver_idx) -> Result<uint32_t> {
      auto conn = VERIFY_RESULT(CreateConnToTs(tserver_idx));
      return conn.FetchRow<pgwrapper::PGOid>("SELECT oid FROM pg_class WHERE relname = 'hints'");
    };
    auto hints_table_oid = std::make_shared<uint32_t>();
    return {
      .name = "PgHintPlan",
      .setup = [this, get_hints_table_oid, hints_table_oid] {
        ASSERT_OK(ExecuteStatement("CREATE EXTENSION pg_hint_plan"));
        for (const auto& table : kTables) {
          ASSERT_OK(ExecuteStatement(Format("CREATE TABLE $0 (a int)", table)));
          ASSERT_OK(ExecuteStatement(Format("CREATE INDEX ON $0 (a)", table)));
        }
        ASSERT_OK(ExecuteStatement(
            "INSERT INTO hint_plan.hints (norm_query_string, application_name, hints)"
            " VALUES ('EXPLAIN SELECT a FROM t_hint', '', 'IndexOnlyScan(t_hint t_hint_a_idx)');"));
        *hints_table_oid = ASSERT_RESULT(get_hints_table_oid(kMixedModeTserverPg11));
      },
      .check_before_upgrade = [check_query] { ASSERT_NO_FATALS(check_query(kAnyTserver, 1)); },
      .check_in_mixed_mode = [this, check_query] {
        {
          auto conn = ASSERT_RESULT(CreateConnToTs(kMixedModeTserverPg11));
          ASSERT_OK(conn.Execute(
              "INSERT INTO hint_plan.hints (norm_query_string, application_name, hints) VALUES "
              "('EXPLAIN SELECT a FROM t_hint2', '', 'IndexOnlyScan(t_hint2 t_hint2_a_idx)');"));
          ASSERT_NO_FATALS(check_query(kMixedModeTserverPg11, 2));
        }
        auto conn = ASSERT_RESULT(CreateConnToTs(kMixedModeTserverPg15));
        ASSERT_OK(conn.Execute(
            "INSERT INTO hint_plan.hints (norm_query_string, application_name, hints) VALUES "
            "('EXPLAIN SELECT a FROM t_hint3', '', 'IndexOnlyScan(t_hint3 t_hint3_a_idx)');"));
        ASSERT_NO_FATALS(check_query(kMixedModeTserverPg11, 3));

        // Check that the hint cache invalidation trigger exists.
        auto result = ASSERT_RESULT(conn.FetchRow<pgwrapper::PGUint64>(
            "SELECT COUNT(*) FROM pg_trigger "
            "WHERE tgname = 'yb_invalidate_hint_plan_cache'"));
        ASSERT_EQ(result, 1);
      },
      .check_after_upgrade = [check_query, get_hints_table_oid, hints_table_oid] {
        ASSERT_NO_FATALS(check_query(kMixedModeTserverPg11, 3));
        ASSERT_EQ(*hints_table_oid, ASSERT_RESULT(get_hints_table_oid(2)));
      },
    };
  }

  // pg_stat_statements counts the statements of every database, so this case gets a database of
  // its own and only looks at its statements.
  ExtensionUpgradeCase PgStatStatements() {
    static const auto kDb = "pgss_db";
    static const auto kCreateTableStmt = "CREATE TABLE test (t int)";
    auto check_query = [this](std::optional<size_t> tserver_idx, bool after_upgrade) {
      const auto select_pg_stat_stmts =
          "SELECT query FROM pg_stat_statements WHERE query NOT LIKE 'SELECT%' AND dbid = "
          "(SELECT oid FROM pg_database WHERE datname = current_database()) ORDER BY query";
      const auto select_pg_stat_stmts_info = "SELECT dealloc FROM pg_stat_statements_info";
      auto conn = ASSERT_RESULT(ConnectToDb(kDb, tserver_idx));
      auto result = ASSERT_RESULT(conn.FetchRows<std::string>(select_pg_stat_stmts));
      if (after_upgrade) {
        ASSERT_TRUE(result.empty());
        const auto delete_stmt = "DELETE FROM test";
        ASSERT_OK(conn.Execute(delete_stmt));
        result = ASSERT_RESULT(conn.FetchRows<std::string>(select_pg_stat_stmts));
        ASSERT_VECTORS_EQ(result, (decltype(result){delete_stmt}));
        auto info = ASSERT_RESULT(conn.FetchRows<int64_t>(select_pg_stat_stmts_info));
        ASSERT_FALSE(info.empty());
      } else {
        ASSERT_VECTORS_EQ(result, (decltype(result){kCreateTableStmt}));
        ASSERT_NOK_STR_CONTAINS(conn.Execute(select_pg_stat_stmts_info),
            "relation \"pg_stat_statements_info\" does not exist");
      }
    };
    return {
      .name = "PgStatStatements",
      .setup = [this] {
        ASSERT_OK(ExecuteStatement(Format("CREATE DATABASE $0", kDb)));
        auto conn = ASSERT_RESULT(ConnectToDb(kDb, kMixedModeTserverPg11));
        ASSERT_OK(conn.Execute("CREATE EXTENSION IF NOT EXISTS pg_stat_statements"));
        ASSERT_OK(conn.Fetch("SELECT pg_stat_statements_reset()"));
        ASSERT_OK(conn.Execute(kCreateTableStmt));
      },
      .check_before_upgrade = [check_query] {
        ASSERT_NO_FATALS(check_query(kMixedModeTserverPg11, /*after_upgrade=*/false));
      },
      .check_in_mixed_mode = [check_query] {
        ASSERT_NO_FATALS(check_query(kMixedModeTserverPg15, /*after_upgrade=*/true));
        ASSERT_NO_FATALS(check_query(kMixedModeTserverPg11, /*after_upgrade=*/false));
      },
      .check_after_upgrade = [check_query] {
        ASSERT_NO_FATALS(check_query(kMixedModeTserverPg11, /*after_upgrade=*/true));
      },
    };
  }

  // Dropping plpgsql would drop the plpgsql functions of other extensions, so this case gets a
  // database of its own.
  ExtensionUpgradeCase PlPgsql() {
    static const auto kDb = "plpgsql_db";
    return {
      .name = "PlPgsql",
      .setup = [this] {
        ASSERT_OK(ExecuteStatement(Format("CREATE DATABASE $0", kDb)));
        auto conn = ASSERT_RESULT(ConnectToDb(kDb, kAnyTserver));
        for (const auto& statement : {
            "DROP EXTENSION plpgsql CASCADE",
            "CREATE LANGUAGE plpgsql",
            "CREATE FUNCTION test() RETURNS INTEGER AS $$begin return 1; end$$ LANGUAGE plpgsql",
            "DROP LANGUAGE plpgsql CASCADE",
            "CREATE EXTENSION plpgsql"}) {
          ASSERT_OK(conn.Execute(statement));
        }
      },
    };
  }

  ExtensionUpgradeCase PgStatStatementsResetAcl() {
    using AclRow = std::tuple<std::string, std::string, std::string, bool>;
    // Every entry in the ACL, named rather than by OID and sorted, so that it compares across the
    // upgrade.
    auto fetch_acl = [this](std::optional<size_t> tserver_idx) -> Result<std::vector<AclRow>> {
      auto conn = VERIFY_RESULT(CreateConnToTs(tserver_idx));
      return conn.FetchRows<std::string, std::string, std::string, bool>(
          "SELECT pg_get_userbyid(a.grantee), pg_get_userbyid(a.grantor), a.privilege_type, "
          "a.is_grantable FROM pg_proc p CROSS JOIN LATERAL aclexplode(p.proacl) a "
          "WHERE p.pronamespace = 'pg_catalog'::regnamespace "
          "AND p.proname = 'pg_stat_statements_reset' "
          "ORDER BY 1, 2, 3");
    };
    auto expected_acl = std::make_shared<std::vector<AclRow>>();
    auto check_acl = [fetch_acl, expected_acl](std::optional<size_t> tserver_idx) {
      ASSERT_EQ(ASSERT_RESULT(fetch_acl(tserver_idx)), *expected_acl);
    };
    return {
      .name = "PgStatStatementsResetAcl",
      // No owner change here: the dump does not carry one for an extension member.
      .setup = [this, fetch_acl, expected_acl] {
        const std::string granted_role = "dba_ops";
        const std::string delegated_role = "dba_reader";
        auto conn = ASSERT_RESULT(CreateConnToTs(kMixedModeTserverPg11));
        const std::string owner = ASSERT_RESULT(conn.FetchRow<std::string>(
            "SELECT pg_get_userbyid(p.proowner) FROM pg_proc p "
            "WHERE p.pronamespace = 'pg_catalog'::regnamespace "
            "AND p.proname = 'pg_stat_statements_reset'"));
        // The extension grants EXECUTE to the owner alone, so the owner is the one role we can
        // revoke.
        const std::string revoked_role = owner;

        ASSERT_OK(ExecuteStatement(Format("CREATE ROLE $0 NOLOGIN", granted_role)));
        ASSERT_OK(ExecuteStatement(Format("CREATE ROLE $0 NOLOGIN", delegated_role)));
        ASSERT_OK(ExecuteStatement(Format(
            "GRANT EXECUTE ON FUNCTION pg_stat_statements_reset() TO $0 WITH GRANT OPTION",
            granted_role)));
        ASSERT_OK(ExecuteStatement(
            "GRANT EXECUTE ON FUNCTION pg_stat_statements_reset() TO PUBLIC"));
        ASSERT_OK(ExecuteStatement(Format(
            "REVOKE EXECUTE ON FUNCTION pg_stat_statements_reset() FROM $0", revoked_role)));

        // Granted by a non-owner through its grant option, so the grantor is not the owner.
        ASSERT_OK(conn.Execute(Format("SET SESSION AUTHORIZATION $0", granted_role)));
        ASSERT_OK(conn.Execute(Format(
            "GRANT EXECUTE ON FUNCTION pg_stat_statements_reset() TO $0", delegated_role)));
        ASSERT_OK(conn.Execute("RESET SESSION AUTHORIZATION"));

        *expected_acl = ASSERT_RESULT(fetch_acl(kMixedModeTserverPg11));
      },
      .check_in_mixed_mode = [check_acl] {
        ASSERT_NO_FATALS(check_acl(kMixedModeTserverPg15));
        ASSERT_NO_FATALS(check_acl(kMixedModeTserverPg11));
      },
      .check_after_upgrade = [check_acl] { ASSERT_NO_FATALS(check_acl(kAnyTserver)); },
    };
  }
};

TEST_F(YsqlMajorExtensionUpgradeTest, Upgrade) {
  TestUpgrade({
      Simple(), HStore(), Citext(), FileFdw(), FuzzyStrMatch(), PasswordCheck(), PgCrypto(),
      PgStatStatements(), PgStatStatementsResetAcl(), PostgresFdw(), HypoPG(), Orafce(),
      PgHintPlan(), PlPgsql(), YbYcqlUtils()});
}

// A single pg_upgrade --check reports every incompatible extension.
TEST_F(YsqlMajorExtensionUpgradeTest, IncompatibleExtensions) {
  ASSERT_OK(ExecuteStatement("CREATE EXTENSION pg_stat_monitor"));
  ASSERT_OK(ExecuteStatement("CREATE EXTENSION pgcrypto SCHEMA pg_catalog"));
  ASSERT_OK(ExecuteStatement("CREATE EXTENSION pgrowlocks"));
  ASSERT_OK(ExecuteStatement("CREATE EXTENSION pgstattuple"));
  ASSERT_OK(ValidateUpgradeCompatibilityFailure(std::vector<std::string>{
      "In database: yugabyte",
      "  pg_stat_monitor",
      "  pgrowlocks",
      "  pgstattuple",
      "Your installation contains extensions that are not compatible",
      "with YSQL major version upgrade. Please uninstall the extensions",
      "using DROP EXTENSION, and reinstall them after the upgrade. A list of",
      "extensions with problems is printed above and in the file:",
      "  pgcrypto installed in pg_catalog schema",
      "Your installation contains the 'pgcrypto' extension in the",
      "conflicting 'pg_catalog' schema. To proceed with the upgrade, please",
      "uninstall the extension using DROP EXTENSION, and reinstall it into",
      "a different schema (e.g. public).",
  }));
  // pg_catalog prohibits ALTER EXTENSION, so pgcrypto has to be dropped and recreated.
  ASSERT_OK(ExecuteStatements({
      "DROP EXTENSION pg_stat_monitor",
      "DROP EXTENSION pgcrypto",
      "DROP EXTENSION pgrowlocks",
      "DROP EXTENSION pgstattuple",
      "CREATE EXTENSION pgcrypto SCHEMA public",
  }));
  ASSERT_OK(UpgradeClusterToCurrentVersion());
  ASSERT_OK(ExecuteStatement("CREATE EXTENSION pg_stat_monitor"));
  // Unlike the others, these two can no longer be created.
  for (const auto* extension : {"pgrowlocks", "pgstattuple"}) {
    ASSERT_NOK_STR_CONTAINS(
        ExecuteStatement(Format("CREATE EXTENSION $0", extension)),
        Format("extension \"$0\" is not available", extension));
  }
}

// The old release ships anon 1.x, whose catalog objects reference C symbols that the pgrx-based
// anon 3.x no longer exports, so the upgrade must be refused until anon is dropped.  DROP
// EXTENSION leaves anon's security labels behind, and those must be removed as well.
TEST_F(YsqlMajorExtensionUpgradeTest, Anon) {
  const auto kColumnLabel =
      "SECURITY LABEL FOR anon ON COLUMN test.name IS 'MASKED WITH VALUE ''CONFIDENTIAL'''";
  const auto kRoleLabel = "SECURITY LABEL FOR anon ON ROLE test_role IS 'MASKED'";
  ASSERT_OK(ExecuteStatement("CREATE EXTENSION anon"));
  ASSERT_OK(ExecuteStatement("CREATE TABLE test (name text, \"Email\" text)"));
  ASSERT_OK(ExecuteStatement("INSERT INTO test VALUES ('hi', 'a'), ('bye', 'b')"));
  ASSERT_OK(ExecuteStatement("CREATE ROLE test_role LOGIN"));
  ASSERT_OK(ExecuteStatement("GRANT SELECT ON test TO test_role"));
  ASSERT_OK(ExecuteStatement(kRoleLabel));
  ASSERT_OK(ExecuteStatement(kColumnLabel));
  ASSERT_OK(ExecuteStatement(
      "SECURITY LABEL FOR anon ON COLUMN test.\"Email\" IS 'MASKED WITH VALUE ''CONFIDENTIAL'''"));
  // anon.init() puts a TRUSTED label on schema anon, a member of the extension.  DROP EXTENSION
  // removes it, so the label check must not report it.
  {
    auto conn = ASSERT_RESULT(CreateConnToTs(kAnyTserver));
    ASSERT_OK(conn.Execute("BEGIN"));
    ASSERT_OK(conn.Execute("SET LOCAL yb_non_ddl_txn_for_sys_tables_allowed = true"));
    ASSERT_OK(conn.Fetch("SELECT anon.init()"));
    ASSERT_OK(conn.Execute("COMMIT"));
    ASSERT_GE(ASSERT_RESULT(conn.FetchRow<int64_t>(
        "SELECT count(*) FROM pg_seclabels WHERE objtype = 'schema' AND objname = 'anon'")), 1);
  }
  StringWaiterLogSink anon_schema_label("ON schema anon");
  constexpr auto kAnonSteps = "anon 1.x cannot be upgraded in place. Before the upgrade";

  // Both anon checks refuse here, and the steps are printed once.
  {
    StringWaiterLogSink steps(kAnonSteps);
    ASSERT_OK(ValidateUpgradeCompatibilityFailure(std::vector<std::string>{
        "In database: yugabyte",
        "  anon",
        "Your installation contains extensions that are not compatible",
        "Your installation contains security labels from the anon",
        "     SELECT anon.stop_dynamic_masking();",
    }));
    ASSERT_EQ(steps.GetEventCount(), 1);
  }
  ASSERT_FALSE(anon_schema_label.IsEventOccurred());
  ASSERT_OK(ExecuteStatement("DROP EXTENSION anon"));

  // Labels are reported as runnable removal statements.
  const std::vector<std::string> kRemovals = {
      "SECURITY LABEL FOR anon ON column public.test.\"Email\" IS NULL;",
      "SECURITY LABEL FOR anon ON column public.test.name IS NULL;",
      "SECURITY LABEL FOR anon ON role test_role IS NULL;",
  };
  ASSERT_OK(ValidateUpgradeCompatibilityFailure(std::vector<std::string>{
      "  \\c yugabyte",
      "  " + kRemovals[0],
      "  " + kRemovals[1],
      "  " + kRemovals[2],
      "Your installation contains security labels from the anon",
      kAnonSteps,
  }));
  ASSERT_FALSE(anon_schema_label.IsEventOccurred());

  // The second file holds the statements that restore the labels after the upgrade.
  std::string restore;
  {
    std::filesystem::path newest;
    std::error_code ec;
    for (auto it = std::filesystem::recursive_directory_iterator(
             GetTestDataDirectory(), std::filesystem::directory_options::skip_permission_denied,
             ec);
         it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
      if (it->path().filename() == "anon_security_labels_restore.txt" &&
          (newest.empty() ||
           it->last_write_time(ec) > std::filesystem::last_write_time(newest, ec))) {
        newest = it->path();
      }
    }
    ASSERT_FALSE(newest.empty());
    std::ifstream in(newest);
    restore.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
  }
  LOG(INFO) << "Restore file:\n" << restore;
  for (const auto& line : {
           "\\c yugabyte\n",
           "SECURITY LABEL FOR anon ON column public.test.\"Email\" IS "
           "'MASKED WITH VALUE ''CONFIDENTIAL''';\n",
           "SECURITY LABEL FOR anon ON column public.test.name IS "
           "'MASKED WITH VALUE ''CONFIDENTIAL''';\n",
           "SECURITY LABEL FOR anon ON role test_role IS 'MASKED';\n"}) {
    ASSERT_STR_CONTAINS(restore, line);
  }

  for (const auto& stmt : kRemovals) {
    ASSERT_OK(ExecuteStatement(stmt));
  }

  ASSERT_OK(UpgradeClusterToCurrentVersion());

  ASSERT_OK(ExecuteStatement("CREATE EXTENSION anon"));
  // Replay the restore file; every label here is in database yugabyte or on a shared object.
  {
    std::istringstream lines(restore);
    for (std::string line; std::getline(lines, line);) {
      if (!line.empty() && !line.starts_with("\\c ")) {
        ASSERT_OK(ExecuteStatement(line));
      }
    }
  }
  ASSERT_OK(ExecuteStatement(
      "ALTER DATABASE yugabyte SET anon.transparent_dynamic_masking TO true"));

  auto conn = ASSERT_RESULT(CreateConnToTs(kAnyTserver, "test_role"));
  auto result = ASSERT_RESULT(conn.FetchRows<std::string>("SELECT name FROM test"));
  ASSERT_VECTORS_EQ(result, (decltype(result){"CONFIDENTIAL", "CONFIDENTIAL"}));
}

} // namespace yb
