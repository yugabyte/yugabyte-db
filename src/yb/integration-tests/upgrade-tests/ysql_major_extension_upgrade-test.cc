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

#include "yb/util/env_util.h"
#include "yb/yql/pgwrapper/libpq_utils.h"

namespace yb {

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
};

TEST_F(YsqlMajorExtensionUpgradeTest, Simple) {
  ASSERT_OK(ExecuteStatement(Format("CREATE EXTENSION sslinfo")));
  ASSERT_OK(ExecuteStatement(Format("CREATE EXTENSION tablefunc")));
  ASSERT_OK(ExecuteStatement(Format("CREATE EXTENSION \"uuid-ossp\"")));
  ASSERT_OK(ExecuteStatement(Format("CREATE EXTENSION hll")));
  ASSERT_OK(ExecuteStatement(Format("CREATE EXTENSION pg_partman")));
  ASSERT_OK(ExecuteStatement(Format("CREATE EXTENSION pg_cron")));
  ASSERT_OK(ExecuteStatement(Format("CREATE EXTENSION pgaudit")));
  ASSERT_OK(ExecuteStatement(Format("CREATE EXTENSION cube")));
  ASSERT_OK(ExecuteStatement(Format("CREATE EXTENSION earthdistance")));
  ASSERT_OK(UpgradeClusterToCurrentVersion());

}

TEST_F(YsqlMajorExtensionUpgradeTest, HStore) {
  ASSERT_OK(ExecuteStatement(Format("CREATE EXTENSION hstore")));
  auto check_query = [&](const std::optional<size_t> tserver_idx, bool should_fail) {
    // Test a function that was added in a newer version of the extension.
    const auto query =
      "SELECT hstore_hash_extended('\"a key\" =>1'::hstore, 0),"
      "hstore_hash_extended('\"a key\" =>1'::hstore, 1)";
    auto conn = ASSERT_RESULT(CreateConnToTs(tserver_idx));
    if (should_fail) {
      ASSERT_NOK_STR_CONTAINS(conn.Execute(query),
          "function hstore_hash_extended(hstore, integer) does not exist");
    } else {
      auto result = ASSERT_RESULT((conn.FetchRows<int64_t, int64_t>(query)));
      ASSERT_FALSE(result.empty());
    }
  };

  ASSERT_NO_FATALS(check_query(kAnyTserver, /*should_fail=*/ true));
  ASSERT_OK(UpgradeClusterToMixedMode());
  ASSERT_NO_FATALS(check_query(kMixedModeTserverPg15, /*should_fail=*/ false));
  // should fail as the new function still doesn't exist.
  ASSERT_NO_FATALS(check_query(kMixedModeTserverPg11, /*should_fail=*/ true));
  ASSERT_OK(FinalizeUpgradeFromMixedMode());
  ASSERT_NO_FATALS(check_query(kAnyTserver, /*should_fail=*/ false));
}

TEST_F(YsqlMajorExtensionUpgradeTest, FileFdw) {
  const auto test_file_1 = JoinPathSegments(env_util::GetRootDir("postgres_build"),
    "postgres_build/contrib/file_fdw/data/list1.csv");
  const auto test_file_2 = JoinPathSegments(env_util::GetRootDir("postgres_build"),
    "postgres_build/contrib/file_fdw/data/list2.csv");
  ASSERT_OK(ExecuteStatement(Format("CREATE EXTENSION file_fdw")));
  ASSERT_OK(ExecuteStatement(Format("CREATE SERVER file_server FOREIGN DATA WRAPPER file_fdw")));
  ASSERT_OK(ExecuteStatement(Format("CREATE FOREIGN DATA WRAPPER file_fdw2 HANDLER "
    "file_fdw_handler VALIDATOR file_fdw_validator")));
  ASSERT_OK(ExecuteStatement(Format(
    "CREATE FOREIGN TABLE sample_data_foreign(id integer, name text) "
    "SERVER file_server "
    "OPTIONS (format 'csv', delimiter ',', filename '$0')", test_file_1)));
  auto query = "SELECT * FROM sample_data_foreign";
  auto check_query = [&](const std::optional<size_t> tserver_idx) {
    auto conn = ASSERT_RESULT(CreateConnToTs(tserver_idx));
    auto result = ASSERT_RESULT((conn.FetchRows<int, std::string>(query)));
    ASSERT_VECTORS_EQ(result, (decltype(result){{1, "foo"}, {1, "bar"}}));
  };
  ASSERT_NO_FATALS(check_query(kAnyTserver));
  ASSERT_OK(UpgradeClusterToMixedMode());
  ASSERT_NO_FATALS(check_query(kMixedModeTserverPg15));
  ASSERT_NO_FATALS(check_query(kMixedModeTserverPg11));
  ASSERT_OK(FinalizeUpgradeFromMixedMode());
  ASSERT_NO_FATALS(check_query(kMixedModeTserverPg11));
  {
    auto conn = ASSERT_RESULT(CreateConnToTs(2));
    ASSERT_OK(conn.ExecuteFormat(
        "CREATE FOREIGN TABLE sample_data_foreign2(id integer, name text) "
        "SERVER file_server "
        "OPTIONS (format 'csv', delimiter ',', filename '$0')", test_file_2));
    auto result = ASSERT_RESULT(
        (conn.FetchRows<int, std::string>("SELECT * FROM sample_data_foreign2")));
    ASSERT_VECTORS_EQ(result, (decltype(result){{2, "baz"}, {2, "qux"}}));
  }
}

TEST_F(YsqlMajorExtensionUpgradeTest, FuzzyStrMatch) {
    ASSERT_OK(ExecuteStatement(Format("CREATE EXTENSION fuzzystrmatch")));
    auto query = "SELECT soundex('hello world!');";
    auto check_query = [&](const std::optional<size_t> tserver_idx) {
        auto conn = ASSERT_RESULT(CreateConnToTs(tserver_idx));
        auto result = ASSERT_RESULT((conn.FetchRows<std::string>(query)));
        ASSERT_VECTORS_EQ(result, (decltype(result){{"H464"}}));
    };
    ASSERT_NO_FATALS(check_query(kAnyTserver));
    ASSERT_OK(UpgradeClusterToMixedMode());
    ASSERT_NO_FATALS(check_query(kMixedModeTserverPg15));
    ASSERT_NO_FATALS(check_query(kMixedModeTserverPg11));
    ASSERT_OK(FinalizeUpgradeFromMixedMode());
    ASSERT_NO_FATALS(check_query(kMixedModeTserverPg11));
}


TEST_F(YsqlMajorExtensionUpgradeTest, PasswordCheck) {
  ASSERT_OK(ExecuteStatement("CREATE USER user1"));
  ASSERT_OK(UpgradeClusterToCurrentVersion(kNoDelayBetweenNodes));
  const auto query = "ALTER USER user1 PASSWORD 'xyzuser1';";
  auto conn = ASSERT_RESULT(CreateConnToTs(0));
  ASSERT_NOK_STR_CONTAINS(conn.Execute(query), "password must not contain user name");
}

TEST_F(YsqlMajorExtensionUpgradeTest, PgCrypto) {
  ASSERT_OK(ExecuteStatement(Format("CREATE EXTENSION pgcrypto")));
  const auto query =
    "select encode(decrypt(encrypt('foo', '0123456', '3des'), '0123456', '3des'), 'escape');";
  auto check_query = [&](const std::optional<size_t> tserver_idx) {
    auto conn = ASSERT_RESULT(CreateConnToTs(tserver_idx));
    auto result = ASSERT_RESULT((conn.FetchRows<std::string>(query)));
    ASSERT_VECTORS_EQ(result, (decltype(result){"foo"}));
  };
  ASSERT_NO_FATALS(check_query(kAnyTserver));
  ASSERT_OK(UpgradeClusterToMixedMode());
  ASSERT_NO_FATALS(check_query(kMixedModeTserverPg15));
  ASSERT_NO_FATALS(check_query(kMixedModeTserverPg11));
  ASSERT_OK(FinalizeUpgradeFromMixedMode());
  ASSERT_NO_FATALS(check_query(kAnyTserver));
}

TEST_F(YsqlMajorExtensionUpgradeTest, PgStatStatements) {
  const auto select_pg_stat_stmts =
      "SELECT query FROM pg_stat_statements WHERE query NOT LIKE 'SELECT%' ORDER BY query";
  const auto select_pg_stat_stmts_info = "SELECT dealloc FROM pg_stat_statements_info";
  const auto create_table_stmt = "CREATE TABLE test (t int)";
  auto conn = ASSERT_RESULT(CreateConnToTs(kMixedModeTserverPg11));
  ASSERT_OK(conn.Execute("CREATE EXTENSION IF NOT EXISTS pg_stat_statements"));
  ASSERT_OK(conn.Fetch("SELECT pg_stat_statements_reset()"));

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
    static const auto kQuery =
        "SELECT server_name FROM postgres_fdw_get_connections(true) ORDER BY 1;";
    // Global views already install postgres_fdw in pg_catalog.
    return NewObjectCase(
        "PostgresFdw", "IF NOT EXISTS postgres_fdw", kQuery,
        "function postgres_fdw_get_connections(boolean) does not exist",
        [](pgwrapper::PGConn& conn) {
          auto result = ASSERT_RESULT((conn.FetchRows<std::string>(kQuery)));
          ASSERT_VECTORS_EQ(result, (decltype(result){}));
        });
  }

  // hypopg_hidden_indexes() is in hypopg on both versions.
  ExtensionUpgradeCase HypoPG() {
    return UnchangedCase("HypoPG", "hypopg", [](pgwrapper::PGConn& conn) {
      auto result = ASSERT_RESULT((conn.FetchRows<pgwrapper::PGUint64>(
          "SELECT COUNT(*) FROM hypopg_hidden_indexes();")));
      ASSERT_VECTORS_EQ(result, (decltype(result){0}));
    });
  }

  // pg_upgrade updates orafce in each database, and the update creates a cluster-wide role.
  ExtensionUpgradeCase Orafce() {
    static const auto kOtherDb = "orafce_db2";
    static const auto kQueryNew =
        "SELECT oracle.sys_extract_utc('2026-01-01 05:00:00+05'::timestamptz)::text AS result";
    auto check_query = [this](std::optional<size_t> tserver_idx, bool should_fail) {
      for (const auto& db : {std::string("yugabyte"), std::string(kOtherDb)}) {
        auto conn = ASSERT_RESULT(cluster_->ConnectToDB(db, tserver_idx));
        // The objects that the old version already had keep working everywhere.
        auto res = ASSERT_RESULT(conn.FetchRows<std::string>("SELECT * FROM oracle.user_tables"));
        ASSERT_FALSE(res.empty());
        if (should_fail) {
          ASSERT_NOK_STR_CONTAINS(conn.Execute(kQueryNew),
              "function oracle.sys_extract_utc(timestamp with time zone) does not exist");
        } else {
          auto result_new = ASSERT_RESULT(conn.FetchRows<std::string>(kQueryNew));
          ASSERT_VECTORS_EQ(result_new, (decltype(result_new){"2026-01-01 00:00:00"}));
        }
      }
    };
    return {
      .name = "Orafce",
      .setup = [this] {
        ASSERT_OK(ExecuteStatement(Format("CREATE DATABASE $0", kOtherDb)));
        for (const auto& db : {std::string("yugabyte"), std::string(kOtherDb)}) {
          auto conn = ASSERT_RESULT(cluster_->ConnectToDB(db));
          ASSERT_OK(conn.Execute("CREATE EXTENSION orafce"));
        }
      },
      .check_before_upgrade = [check_query] {
        ASSERT_NO_FATALS(check_query(kAnyTserver, /*should_fail=*/true));
      },
      .check_in_mixed_mode = [check_query] {
        ASSERT_NO_FATALS(check_query(kMixedModeTserverPg15, /*should_fail=*/false));
        ASSERT_NO_FATALS(check_query(kMixedModeTserverPg11, /*should_fail=*/true));
      },
      .check_after_upgrade = [this, check_query] {
        ASSERT_NO_FATALS(check_query(kMixedModeTserverPg11, /*should_fail=*/false));
        auto conn = ASSERT_RESULT(CreateConnToTs(kAnyTserver));
        auto role_count = ASSERT_RESULT(conn.FetchRow<pgwrapper::PGUint64>(
            "SELECT count(*) FROM pg_roles WHERE rolname = 'orafce_set_umask'"));
        ASSERT_EQ(role_count, 1U);
      },
    };
  }

  // fuzzystrmatch 1.2 adds daitch_mokotoff().
  ExtensionUpgradeCase FuzzyStrMatch() {
    static const auto kQueryNew = "SELECT daitch_mokotoff('Augsburg'::text)::text";
    auto c = NewObjectCase(
        "FuzzyStrMatch", "fuzzystrmatch", kQueryNew,
        "function daitch_mokotoff(text) does not exist",
        [](pgwrapper::PGConn& conn) {
          auto result_new = ASSERT_RESULT(conn.FetchRows<std::string>(kQueryNew));
          ASSERT_VECTORS_EQ(result_new, (decltype(result_new){"{054795}"}));
        });
    // The objects that the old version already had keep working everywhere.
    auto check_old_objects = [this](std::optional<size_t> tserver_idx) {
      auto conn = ASSERT_RESULT(CreateConnToTs(tserver_idx));
      auto result = ASSERT_RESULT((conn.FetchRows<std::string>("SELECT soundex('hello world!');")));
      ASSERT_VECTORS_EQ(result, (decltype(result){{"H464"}}));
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

  // TODO(#31987): no pg_hint_plan update path from 1.5.1-yb-1.0, so Upgrade leaves this case
  // out.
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
      const auto select_stats_since = "SELECT count(stats_since) FROM pg_stat_statements";
      auto conn = ASSERT_RESULT(ConnectToDb(kDb, tserver_idx));
      auto result = ASSERT_RESULT(conn.FetchRows<std::string>(select_pg_stat_stmts));
      if (after_upgrade) {
        ASSERT_TRUE(result.empty());
        const auto delete_stmt = "DELETE FROM test";
        ASSERT_OK(conn.Execute(delete_stmt));
        result = ASSERT_RESULT(conn.FetchRows<std::string>(select_pg_stat_stmts));
        ASSERT_VECTORS_EQ(result, (decltype(result){delete_stmt}));
        auto stats_since = ASSERT_RESULT(conn.FetchRows<int64_t>(select_stats_since));
        ASSERT_FALSE(stats_since.empty());
      } else {
        ASSERT_VECTORS_EQ(result, (decltype(result){kCreateTableStmt}));
        ASSERT_NOK_STR_CONTAINS(conn.Execute(select_stats_since),
            "column \"stats_since\" does not exist");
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
            // Since PG13, CREATE LANGUAGE creates the extension, which DROP LANGUAGE cannot drop.
            "DROP EXTENSION plpgsql CASCADE",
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
            "GRANT EXECUTE ON FUNCTION pg_stat_statements_reset TO $0 WITH GRANT OPTION",
            granted_role)));
        ASSERT_OK(ExecuteStatement(
            "GRANT EXECUTE ON FUNCTION pg_stat_statements_reset TO PUBLIC"));
        ASSERT_OK(ExecuteStatement(Format(
            "REVOKE EXECUTE ON FUNCTION pg_stat_statements_reset FROM $0", revoked_role)));

        // Granted by a non-owner through its grant option, so the grantor is not the owner.
        ASSERT_OK(conn.Execute(Format("SET SESSION AUTHORIZATION $0", granted_role)));
        ASSERT_OK(conn.Execute(Format(
            "GRANT EXECUTE ON FUNCTION pg_stat_statements_reset TO $0", delegated_role)));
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
      PlPgsql(), YbYcqlUtils()});
}

// Ensure the ACL of pg_stat_statements_reset survives its signature going 0 to 3 args in PG15.
TEST_F(YsqlMajorExtensionUpgradeTest, PgStatStatementsResetAcl) {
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

  // No owner change here: the dump does not carry one for an extension member.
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

  ASSERT_OK(UpgradeClusterToMixedMode());
  ASSERT_NO_FATALS(check_acl(kMixedModeTserverPg15));
  ASSERT_NO_FATALS(check_acl(kMixedModeTserverPg11));
  ASSERT_OK(FinalizeUpgradeFromMixedMode());
  ASSERT_NO_FATALS(check_acl(kAnyTserver));
}

TEST_F(YsqlMajorExtensionUpgradeTest, PostgresFdw) {
  ASSERT_OK(ExecuteStatement(Format("CREATE EXTENSION postgres_fdw")));
  auto check_query = [&](const std::optional<size_t> tserver_idx, bool should_fail) {
    const auto query = "SELECT server_name FROM postgres_fdw_get_connections() ORDER BY 1;";
    auto conn = ASSERT_RESULT(CreateConnToTs(tserver_idx));
    if (should_fail) {
      ASSERT_NOK_STR_CONTAINS(conn.Execute(query),
          "function postgres_fdw_get_connections() does not exist");
    } else {
      auto result = ASSERT_RESULT((conn.FetchRows<std::string>(query)));
      ASSERT_VECTORS_EQ(result, (decltype(result){}));
    }
  };
  ASSERT_NO_FATALS(check_query(kAnyTserver, /*should_fail=*/ true));
  ASSERT_OK(UpgradeClusterToMixedMode());
  ASSERT_NO_FATALS(check_query(kMixedModeTserverPg15, /*should_fail=*/ false));
  // should fail as the new function still doesn't exist.
  ASSERT_NO_FATALS(check_query(kMixedModeTserverPg11, /*should_fail=*/ true));
  ASSERT_OK(FinalizeUpgradeFromMixedMode());
  ASSERT_NO_FATALS(check_query(kMixedModeTserverPg11, /*should_fail=*/ false));
}

TEST_F(YsqlMajorExtensionUpgradeTest, HypoPG) {
  ASSERT_OK(ExecuteStatement(Format("CREATE EXTENSION hypopg")));
  auto check_query = [&](const std::optional<size_t> tserver_idx, bool should_fail) {
    const auto query = "SELECT COUNT(*) FROM hypopg_hidden_indexes();";
    auto conn = ASSERT_RESULT(CreateConnToTs(tserver_idx));
    if (should_fail) {
      ASSERT_NOK_STR_CONTAINS(conn.Execute(query),
          "function hypopg_hidden_indexes() does not exist");
    } else {
      auto result = ASSERT_RESULT((conn.FetchRows<pgwrapper::PGUint64>(query)));
      ASSERT_VECTORS_EQ(result, (decltype(result){0}));
    }
  };
  ASSERT_NO_FATALS(check_query(kAnyTserver, /*should_fail=*/ true));
  ASSERT_OK(UpgradeClusterToMixedMode());
  ASSERT_NO_FATALS(check_query(kMixedModeTserverPg15, /*should_fail=*/ false));
  // should fail as the new view still doesn't exist.
  ASSERT_NO_FATALS(check_query(kMixedModeTserverPg11, /*should_fail=*/ true));
  ASSERT_OK(FinalizeUpgradeFromMixedMode());
  ASSERT_NO_FATALS(check_query(kMixedModeTserverPg11, /*should_fail=*/ false));
}

TEST_F(YsqlMajorExtensionUpgradeTest, Orafce) {
  ASSERT_OK(ExecuteStatement(Format("CREATE EXTENSION orafce")));
  auto check_query = [&](const std::optional<size_t> tserver_idx, bool should_fail) {
    const auto query = "SELECT * FROM oracle.user_tables";
    const auto query_new = "SELECT oracle.greatest(10, 20, 30) AS result";
    auto conn = ASSERT_RESULT(CreateConnToTs(tserver_idx));
    auto res = ASSERT_RESULT(conn.FetchRows<std::string>(query));
    ASSERT_FALSE(res.empty());
    if (should_fail) {
        ASSERT_NOK_STR_CONTAINS(conn.Execute(query_new),
            "function oracle.greatest(integer, integer, integer) does not exist");
    } else {
        auto result_new = ASSERT_RESULT(conn.FetchRows<int>(query_new));
        ASSERT_VECTORS_EQ(result_new, (decltype(result_new){30}));
    }
  };
  ASSERT_NO_FATALS(check_query(kAnyTserver, /*should_fail=*/ true));
  ASSERT_OK(UpgradeClusterToMixedMode());
  ASSERT_NO_FATALS(check_query(kMixedModeTserverPg15, /*should_fail=*/ false));
  // should fail as the new function still doesn't exist.
  ASSERT_NO_FATALS(check_query(kMixedModeTserverPg11, /*should_fail=*/ true));
  ASSERT_OK(FinalizeUpgradeFromMixedMode());
  ASSERT_NO_FATALS(check_query(kMixedModeTserverPg11, /*should_fail=*/ false));
}

TEST_F(YsqlMajorExtensionUpgradeTest, PgHintPlan) {
  ASSERT_OK(ExecuteStatement(Format("CREATE EXTENSION pg_hint_plan")));
  std::vector<std::string> tables = {"t_hint", "t_hint2", "t_hint3"};
  for (const auto& table : tables) {
    ASSERT_OK(ExecuteStatement(Format("CREATE TABLE $0 (a int)", table)));
    ASSERT_OK(ExecuteStatement(Format("CREATE INDEX ON $0 (a)", table)));
  }
  auto check_query = [&](const std::optional<size_t> tserver_idx, size_t expected_count) {
    auto conn = ASSERT_RESULT(CreateConnToTs(tserver_idx));
    ASSERT_OK(conn.Execute("SET pg_hint_plan.enable_hint_table=on"));
    for (size_t i = 0; i < expected_count; ++i) {
      ASSERT_TRUE(ASSERT_RESULT(conn.HasIndexScan(Format("SELECT a FROM $0", tables[i]))));
    }
    auto result = ASSERT_RESULT((conn.FetchRows<pgwrapper::PGUint64>(
      "SELECT count(*) FROM hint_plan.hints")));
    ASSERT_VECTORS_EQ(result, (decltype(result){expected_count}));
  };
  ASSERT_OK(ExecuteStatement(Format(
    "INSERT INTO hint_plan.hints (norm_query_string, application_name, hints)"
    " VALUES ('EXPLAIN SELECT a FROM t_hint', '', 'IndexOnlyScan(t_hint t_hint_a_idx)');")));
  auto conn = ASSERT_RESULT(CreateConnToTs(kMixedModeTserverPg11));
  const auto hints_table_oid = ASSERT_RESULT(conn.FetchRow<pgwrapper::PGOid>(
      Format("SELECT oid FROM pg_class WHERE relname = '$0'", "hints")));
  {
    auto conn = ASSERT_RESULT(CreateConnToTs(kMixedModeTserverPg11));
    ASSERT_NO_FATALS(check_query(kAnyTserver, 1));
  }
  ASSERT_OK(UpgradeClusterToMixedMode());
  {
    auto conn = ASSERT_RESULT(CreateConnToTs(kMixedModeTserverPg11));
    ASSERT_OK(conn.Execute(
      "INSERT INTO hint_plan.hints (norm_query_string, application_name, hints)"
      " VALUES ('EXPLAIN SELECT a FROM t_hint2', '', 'IndexOnlyScan(t_hint2 t_hint2_a_idx)');"));
    ASSERT_NO_FATALS(check_query(kMixedModeTserverPg11, 2));
  }
  {
    auto conn = ASSERT_RESULT(CreateConnToTs(kMixedModeTserverPg15));
    ASSERT_OK(conn.Execute(
      "INSERT INTO hint_plan.hints (norm_query_string, application_name, hints)"
      " VALUES ('EXPLAIN SELECT a FROM t_hint3', '', 'IndexOnlyScan(t_hint3 t_hint3_a_idx)');"));
    ASSERT_NO_FATALS(check_query(kMixedModeTserverPg11, 3));

    // Check that the hint cache invalidation trigger exists.
    auto result = ASSERT_RESULT(conn.FetchRow<pgwrapper::PGUint64>(
        "SELECT COUNT(*) FROM pg_trigger "
        "WHERE tgname = 'yb_invalidate_hint_plan_cache'"));
    ASSERT_EQ(result, 1);
  }
  ASSERT_OK(FinalizeUpgradeFromMixedMode());
  {
    ASSERT_NO_FATALS(check_query(kMixedModeTserverPg11, 3));
    auto conn = ASSERT_RESULT(CreateConnToTs(2));
    auto hints_table_oid_after = ASSERT_RESULT(conn.FetchRow<pgwrapper::PGOid>(
        Format("SELECT oid FROM pg_class WHERE relname = '$0'", "hints")));
    ASSERT_EQ(hints_table_oid, hints_table_oid_after);
  }
}

TEST_F(YsqlMajorExtensionUpgradeTest, PgStatMonitor) {
  const std::vector<std::string> expected_error = {
      "In database: yugabyte",
      "  pg_stat_monitor",
      "  pgrowlocks",
      "  pgstattuple",
      "Your installation contains extensions that are not compatible",
      "with YSQL major version upgrade. Please uninstall the extensions",
      "using DROP EXTENSION, and reinstall them after the upgrade. A list of",
      "extensions with problems is printed above and in the file:",
  };
  ASSERT_OK(ExecuteStatement(Format("CREATE EXTENSION pg_stat_monitor")));
  ASSERT_OK(ExecuteStatement("CREATE EXTENSION pgrowlocks"));
  ASSERT_OK(ExecuteStatement("CREATE EXTENSION pgstattuple"));
  ASSERT_OK(ValidateUpgradeCompatibilityFailure(expected_error));
  ASSERT_OK(ExecuteStatement("DROP EXTENSION pg_stat_monitor"));
  ASSERT_OK(ExecuteStatement("DROP EXTENSION pgrowlocks"));
  ASSERT_OK(ExecuteStatement("DROP EXTENSION pgstattuple"));
  ASSERT_OK(UpgradeClusterToCurrentVersion());
  ASSERT_OK(ExecuteStatement(Format("CREATE EXTENSION pg_stat_monitor")));
  // Unlike pg_stat_monitor, these two can no longer be created.
  for (const auto* extension : {"pgrowlocks", "pgstattuple"}) {
    ASSERT_NOK_STR_CONTAINS(
        ExecuteStatement(Format("CREATE EXTENSION $0", extension)),
        Format("extension \"$0\" is not available", extension));
  }
}

TEST_F(YsqlMajorExtensionUpgradeTest, Anon) {
  ASSERT_OK(ExecuteStatement("CREATE EXTENSION anon"));
  auto conn = ASSERT_RESULT(CreateConnToTs(kAnyTserver));
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("SET yb_non_ddl_txn_for_sys_tables_allowed = TRUE"));
  auto result = ASSERT_RESULT(conn.FetchRows<bool>("SELECT anon.start_dynamic_masking()"));
  ASSERT_OK(conn.Execute("SET yb_non_ddl_txn_for_sys_tables_allowed = FALSE"));
  ASSERT_OK(conn.Execute("COMMIT"));
  ASSERT_EQ(result, (decltype(result){true}));
  ASSERT_OK(ExecuteStatement("CREATE TABLE test (name text)"));
  ASSERT_OK(ExecuteStatement("CREATE ROLE test_role LOGIN"));
  ASSERT_OK(ExecuteStatement("SECURITY LABEL FOR anon ON ROLE test_role IS 'MASKED'"));
  ASSERT_OK(ExecuteStatement("GRANT SELECT ON test TO test_role"));
  ASSERT_OK(ExecuteStatement(
      "SECURITY LABEL FOR anon ON COLUMN test.name IS 'MASKED WITH VALUE ''CONFIDENTIAL'''"));
  ASSERT_OK(ExecuteStatement("INSERT INTO test VALUES ('hi'), ('bye')"));
  auto check_query = [&](const std::optional<size_t> tserver_idx) {
    auto conn = ASSERT_RESULT(CreateConnToTs(tserver_idx, "test_role"));
    auto result = ASSERT_RESULT((conn.FetchRows<std::string>("SELECT * FROM test")));
    ASSERT_VECTORS_EQ(result, (decltype(result){"CONFIDENTIAL", "CONFIDENTIAL"}));
  };
  ASSERT_NO_FATALS(check_query(kAnyTserver));
  ASSERT_OK(UpgradeClusterToMixedMode());
  ASSERT_NO_FATALS(check_query(kMixedModeTserverPg15));
  ASSERT_NO_FATALS(check_query(kMixedModeTserverPg11));
  ASSERT_OK(FinalizeUpgradeFromMixedMode());
  ASSERT_NO_FATALS(check_query(kAnyTserver));
}

TEST_F(YsqlMajorExtensionUpgradeTest, PlPgsql) {
  ASSERT_OK(ExecuteStatements({
    "DROP EXTENSION plpgsql CASCADE",
    "CREATE LANGUAGE plpgsql",
    "CREATE FUNCTION test() RETURNS INTEGER AS $$begin return 1; end$$ LANGUAGE plpgsql",
    "DROP LANGUAGE plpgsql CASCADE",
    "CREATE EXTENSION plpgsql",
  }));
  ASSERT_OK(UpgradeClusterToMixedMode());
  ASSERT_OK(FinalizeUpgradeFromMixedMode());
}

TEST_F(YsqlMajorExtensionUpgradeTest, YbYcqlUtils) {
  ASSERT_OK(ExecuteStatement(Format("CREATE EXTENSION yb_ycql_utils")));
  auto check_query = [&](const std::optional<size_t> tserver_idx) {
    const auto query = "SELECT COUNT(*) FROM ycql_stat_statements;";
    auto conn = ASSERT_RESULT(CreateConnToTs(tserver_idx));
    auto result = ASSERT_RESULT((conn.FetchRows<pgwrapper::PGUint64>(query)));
    ASSERT_FALSE(result.empty());
  };
  ASSERT_NO_FATALS(check_query(kAnyTserver));
  ASSERT_OK(UpgradeClusterToMixedMode());
  ASSERT_NO_FATALS(check_query(kMixedModeTserverPg15));
  ASSERT_NO_FATALS(check_query(kMixedModeTserverPg11));
  ASSERT_OK(FinalizeUpgradeFromMixedMode());
  ASSERT_NO_FATALS(check_query(kAnyTserver));
}

TEST_F(YsqlMajorExtensionUpgradeTest, PgCryptoSchema) {
  const std::vector<std::string> expected_error = {
      "In database: yugabyte",
      "  pgcrypto installed in pg_catalog schema",
      "Your installation contains the 'pgcrypto' extension in the",
      "conflicting 'pg_catalog' schema. To proceed with the upgrade, please",
      "uninstall the extension using DROP EXTENSION, and reinstall it into",
      "a different schema (e.g. public).",
  };

  // Seems like pg_catalog schema prohibutes alter extension, so we need to drop and recreate
  ASSERT_OK(ExecuteStatement(Format("CREATE EXTENSION pgcrypto SCHEMA pg_catalog")));
  ASSERT_OK(ValidateUpgradeCompatibilityFailure(expected_error));
  ASSERT_OK(ExecuteStatement("DROP EXTENSION pgcrypto"));
  ASSERT_OK(ExecuteStatement("CREATE EXTENSION pgcrypto SCHEMA public"));
  ASSERT_OK(UpgradeClusterToCurrentVersion());
}

} // namespace yb
