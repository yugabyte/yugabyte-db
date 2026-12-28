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

#include "yb/common/ddl_mode-test-util.h"
#include "yb/integration-tests/external_mini_cluster.h"
#include "yb/integration-tests/yb_mini_cluster_test_base.h"
#include "yb/util/enums.h"
#include "yb/util/env_util.h"
#include "yb/util/os-util.h"
#include "yb/yql/pgwrapper/libpq_utils.h"

namespace yb {

namespace {

constexpr auto kNativeFlag = "ysql_yb_pg_partman_use_native_txn_ddl_and_locks";
constexpr auto kUseNative = "SELECT pg_catalog.yb_pg_partman_check_native_txn_ddl_and_locks()";
constexpr auto kColocatedDatabase = "colocated_db";

} // namespace

class PgPartmanTestBase : public MiniClusterTestWithClient<ExternalMiniCluster> {
 public:
  void SetUp() override {
    YB_SKIP_TEST_IN_TSAN();
    YBMiniClusterTestBase<ExternalMiniCluster>::SetUp();
    cluster_.reset(new ExternalMiniCluster(ClusterOptions()));
    ASSERT_OK(cluster_->Start());
    ASSERT_OK(MiniClusterTestWithClient<ExternalMiniCluster>::CreateClient());

    conn_ = std::make_unique<pgwrapper::PGConn>(ASSERT_RESULT(cluster_->ConnectToDB()));
    if (UseColocatedDatabase()) {
      ASSERT_OK(conn_->ExecuteFormat("CREATE DATABASE $0 WITH colocation = true",
                                     kColocatedDatabase));
      conn_ = std::make_unique<pgwrapper::PGConn>(
          ASSERT_RESULT(cluster_->ConnectToDB(kColocatedDatabase)));
    }

    auto out = ASSERT_RESULT(
        conn_->FetchRows<std::string>("SELECT setting FROM pg_settings WHERE name = 'port'"));
    port_ = out[0];
    out = ASSERT_RESULT(conn_->FetchRows<std::string>("SELECT current_user"));
    user_ = out[0];
    out = ASSERT_RESULT(conn_->FetchRows<std::string>("SELECT current_database()"));
    database_ = out[0];

    out = ASSERT_RESULT(conn_->FetchRows<std::string>("SHOW listen_addresses"));
    ip_address_ = out[0];

    InitYsqlshBinPath();
    InitializeTestCommand();
    InitTestDir();
    ASSERT_OK(CreatePartmanSchema());
    ASSERT_OK(CreatePgPartmanExtension());
    ASSERT_OK(CreatePgTapExtension());
  }

  void InitializeTestCommand(std::string user = "") {
    if (user.empty()) {
        user = user_;
    }
    test_command_ = Format(
        "pg_prove --psql-bin $0 -U $1 -d $2 -h $4 -p $3", ysql_bin_path_, user, database_,
        port_, ip_address_);
  }

  Status CreatePgPartmanExtension(pgwrapper::PGConn* conn = nullptr) {
    return ExecuteQuery(conn, "CREATE EXTENSION pg_partman WITH SCHEMA partman");
  }

  Status CreatePartmanSchema(pgwrapper::PGConn* conn = nullptr) {
    return ExecuteQuery(conn, "CREATE SCHEMA IF NOT EXISTS partman");
  }

  Status CreatePgTapExtension(pgwrapper::PGConn* conn = nullptr) {
    return ExecuteQuery(conn, "CREATE EXTENSION pgtap");
  }

  void InitTestDir(pgwrapper::PGConn* conn = nullptr) {
    auto root_dir = env_util::GetRootDir("bin");
    test_dir_ = JoinPathSegments(root_dir, "postgres_build/third-party-extensions/pgtap/test/sql");
    test_dir_partman_ =
        JoinPathSegments(root_dir, "postgres_build/third-party-extensions/pg_partman/test");
  }

  void InitYsqlshBinPath() {
    auto root_dir = env_util::GetRootDir("bin");
    ysql_bin_path_ = JoinPathSegments(root_dir, "postgres/bin/ysqlsh");
  }

  Status ExecuteQuery(pgwrapper::PGConn* conn, const std::string& query) {
    conn = UseDefaultConnIfNull(conn);
    return conn->Execute(query);
  }

  pgwrapper::PGConn* UseDefaultConnIfNull(pgwrapper::PGConn* conn) {
    return conn == nullptr ? conn_.get() : conn;
  }

  void RunAndAssertTest(const std::string& test_file_name) {
    std::string test_file = JoinPathSegments(test_dir_partman_, test_file_name);
    auto output = ASSERT_RESULT(RunShellProcess(Format("$0 $1", test_command_, test_file)));
    LOG(INFO) << "pg_prove output for "<< test_file_name << ": "  << output;
  }

  std::unique_ptr<pgwrapper::PGConn> conn_;
  std::string user_;
  std::string database_;
  std::string ip_address_;
  std::string port_;
  std::string test_dir_;
  std::string test_dir_partman_;
  std::string test_command_;
  std::string ysql_bin_path_;

 protected:
  ExternalMiniClusterOptions ClusterOptions() {
    ExternalMiniClusterOptions opts;
    opts.num_tablet_servers = 1;
    opts.replication_factor = 1;
    opts.num_masters = 1;
    opts.enable_ysql = true;
    // (Auto Analyze #28389)
    opts.extra_tserver_flags.push_back("--ysql_enable_auto_analyze=false");
    ConfigureClusterFlags(&opts);
    return opts;
  }

  virtual void ConfigureClusterFlags(ExternalMiniClusterOptions* opts) = 0;

  // Whether the test runs in a colocated database instead of the default one.
  virtual bool UseColocatedDatabase() const { return false; }

  static void ConfigurePrerequisitesOffFlags(ExternalMiniClusterOptions* opts) {
    ToggleDDLMode(opts->extra_tserver_flags, /* use_legacy = */ true);
    ToggleDDLMode(opts->extra_master_flags, /* use_legacy = */ true);
  }

  static void ConfigureNativeFlags(ExternalMiniClusterOptions* opts) {
    // Enable everything ysql_yb_pg_partman_use_native_txn_ddl_and_locks needs, then the flag
    // itself.
    for (auto* flags : {&opts->extra_master_flags, &opts->extra_tserver_flags}) {
      ToggleDDLMode(*flags, /* use_legacy = */ false);
      flags->push_back("--ysql_yb_enable_advisory_locks=true");
      flags->push_back("--ysql_yb_enable_ddl_savepoint_support=true");
      flags->push_back(Format("--$0=true", kNativeFlag));
    }
  }

  // The flag is on, but pg_partman keeps the flag-off path because a prerequisite is off.
  void CheckFlagOffPath() {
    ASSERT_FALSE(ASSERT_RESULT(conn_->FetchRow<bool>(kUseNative)));
    ASSERT_OK(conn_->Execute(
        "CREATE TABLE public.t (id int NOT NULL, created timestamptz NOT NULL) "
        "PARTITION BY RANGE (created)"));
    ASSERT_TRUE(ASSERT_RESULT(conn_->FetchRow<bool>(
        "SELECT partman.create_parent('public.t', 'created', 'native', 'daily')")));
    ASSERT_TRUE(ASSERT_RESULT(
        conn_->FetchRow<bool>("SELECT to_regclass('public.t_default') IS NULL")));
    ASSERT_RESULT(conn_->Fetch("SELECT partman.run_maintenance()"));
  }
};

YB_DEFINE_ENUM(PgPartmanTestMode, (kFlagOff)(kFlagOn)(kColocated));

// Tests that run with ysql_yb_pg_partman_use_native_txn_ddl_and_locks off and on, and with it on in
// a colocated database.
class PgPartmanTest : public PgPartmanTestBase,
                      public ::testing::WithParamInterface<PgPartmanTestMode> {
 public:
  // The yb.port tests branch on pg_partman's own answer, so check that it matches the parameter.
  void SetUp() override {
    PgPartmanTestBase::SetUp();
    if (IsSkipped() || HasFatalFailure()) {
      return;
    }
    ASSERT_EQ(ASSERT_RESULT(conn_->FetchRow<bool>(kUseNative)), Native());
  }

 protected:
  bool Native() const { return GetParam() != PgPartmanTestMode::kFlagOff; }

  bool UseColocatedDatabase() const override {
    return GetParam() == PgPartmanTestMode::kColocated;
  }

  void ConfigureClusterFlags(ExternalMiniClusterOptions* opts) override {
    if (Native()) {
      ConfigureNativeFlags(opts);
    } else {
      ConfigurePrerequisitesOffFlags(opts);
      // The flag defaults to true in release builds.
      opts->extra_tserver_flags.push_back(Format("--$0=false", kNativeFlag));
    }
  }
};

std::string TestModeName(const ::testing::TestParamInfo<PgPartmanTestMode>& info) {
  // FlagOff, FlagOn, or Colocated.
  return ToString(info.param).substr(1);
}

INSTANTIATE_TEST_SUITE_P(
    , PgPartmanTest, ::testing::ValuesIn(kPgPartmanTestModeArray), TestModeName);

class PgPartmanNativeTest : public PgPartmanTestBase {
 protected:
  void ConfigureClusterFlags(ExternalMiniClusterOptions* opts) override {
    ConfigureNativeFlags(opts);
  }

  Status RestartTServersWithFlag(const std::string& flag, const std::string& value) {
    cluster_->AddExtraFlagOnTServers(flag, value);
    cluster_->Shutdown(ExternalMiniCluster::NodeSelectionMode::TS_ONLY);
    RETURN_NOT_OK(cluster_->Restart());
    RETURN_NOT_OK(cluster_->WaitForTabletServersToAcceptYSQLConnection(
        MonoTime::Now() + MonoDelta::FromSeconds(60 * kTimeMultiplier)));
    conn_ = std::make_unique<pgwrapper::PGConn>(VERIFY_RESULT(cluster_->ConnectToDB()));
    return Status::OK();
  }

  // Restarts the cluster in the legacy DDL mode, where DDLs take no table level locks and don't
  // run in the enclosing transaction block, or back in the mode that ConfigureNativeFlags sets.
  Status RestartInDDLMode(bool use_legacy) {
    cluster_->Shutdown();
    for (auto* daemon : cluster_->daemons()) {
      ToggleDDLMode(*daemon->mutable_flags(), use_legacy);
      if (!use_legacy) {
        daemon->mutable_flags()->push_back("--ysql_yb_enable_ddl_savepoint_support=true");
      }
    }
    RETURN_NOT_OK(cluster_->Restart());
    RETURN_NOT_OK(cluster_->WaitForTabletServersToAcceptYSQLConnection(
        MonoTime::Now() + MonoDelta::FromSeconds(60 * kTimeMultiplier)));
    conn_ = std::make_unique<pgwrapper::PGConn>(VERIFY_RESULT(cluster_->ConnectToDB()));
    return Status::OK();
  }
};

// The flag is on and transactional DDL is off, as the CDC docs ask for.
class PgPartmanNativeWithoutTxnDdlTest : public PgPartmanTestBase {
 protected:
  void ConfigureClusterFlags(ExternalMiniClusterOptions* opts) override {
    ConfigurePrerequisitesOffFlags(opts);
    opts->extra_tserver_flags.push_back(Format("--$0=true", kNativeFlag));
  }
};

TEST_F(PgPartmanNativeWithoutTxnDdlTest, TakesFlagOffPathAndWarns) {
  ASSERT_NO_FATALS(CheckFlagOffPath());

  // The flag was set explicitly, so the tserver logs at startup that it has no effect.
  auto* tserver = cluster_->tablet_server(0);
  LogWaiter log_waiter(tserver, "pg_partman keeps its existing behavior");
  tserver->Shutdown();
  ASSERT_OK(tserver->Restart());
  ASSERT_OK(log_waiter.WaitFor(MonoDelta::FromSeconds(60 * kTimeMultiplier)));
}

// The flag and its prerequisites are on, but an infra auto flag is off, as before an upgrade that
// adds it is finalized.
class PgPartmanNativeWithoutInfraTest : public PgPartmanTestBase,
                                        public ::testing::WithParamInterface<std::string> {
 protected:
  void ConfigureClusterFlags(ExternalMiniClusterOptions* opts) override {
    ConfigureNativeFlags(opts);
    opts->extra_tserver_flags.push_back(Format("--$0=false", GetParam()));
  }
};

TEST_P(PgPartmanNativeWithoutInfraTest, TakesFlagOffPath) {
  ASSERT_NO_FATALS(CheckFlagOffPath());
}

INSTANTIATE_TEST_SUITE_P(
    InfraAutoFlags, PgPartmanNativeWithoutInfraTest,
    ::testing::Values(
        "ysql_yb_enable_global_object_locking_infra", "ysql_yb_enable_ddl_savepoint_infra"));

// Turning the flag off once partition sets have default partitions, as its description says to.
// Set a follows the documented steps first, set b does not.
TEST_F(PgPartmanNativeTest, DisableAndReEnable) {
  for (const auto* table : {"a", "b"}) {
    ASSERT_OK(conn_->ExecuteFormat(
        "CREATE TABLE public.$0 (id int NOT NULL, created timestamptz NOT NULL) "
        "PARTITION BY RANGE (created)", table));
    ASSERT_TRUE(ASSERT_RESULT(conn_->FetchRow<bool>(Format(
        "SELECT partman.create_parent('public.$0', 'created', 'native', 'monthly', "
        "p_premake := 2)", table))));
    // Past the premade children, so the rows land in the default partition.
    ASSERT_OK(conn_->ExecuteFormat(
        "INSERT INTO public.$0 SELECT g, now() + interval '3 months' "
        "FROM generate_series(1, 10) g", table));
  }
  ASSERT_RESULT(
      conn_->Fetch("SELECT partman.partition_data_time('public.a', p_batch_count := 10)"));
  ASSERT_OK(conn_->Execute("DROP TABLE public.a_default"));

  const auto num_children = [this](const char* table) -> Result<int64_t> {
    return conn_->FetchRow<int64_t>(
        Format("SELECT count(*) FROM partman.show_partitions('public.$0')", table));
  };
  const auto a_children = ASSERT_RESULT(num_children("a"));
  const auto b_children = ASSERT_RESULT(num_children("b"));

  ASSERT_OK(RestartTServersWithFlag(kNativeFlag, "false"));
  ASSERT_OK(conn_->Execute("UPDATE partman.part_config SET premake = 4"));
  ASSERT_RESULT(conn_->Fetch("SELECT partman.run_maintenance()"));
  ASSERT_GT(ASSERT_RESULT(num_children("a")), a_children);
  ASSERT_EQ(ASSERT_RESULT(num_children("b")), b_children);

  ASSERT_OK(RestartTServersWithFlag(kNativeFlag, "true"));
  ASSERT_RESULT(conn_->Fetch("SELECT partman.run_maintenance('public.a')"));
  ASSERT_NOK_STR_CONTAINS(
      conn_->Fetch("SELECT partman.run_maintenance('public.b')"),
      "updated partition constraint for default partition");
  ASSERT_RESULT(
      conn_->Fetch("SELECT partman.partition_data_time('public.b', p_batch_count := 10)"));
  ASSERT_RESULT(conn_->Fetch("SELECT partman.run_maintenance('public.b')"));
  ASSERT_EQ(ASSERT_RESULT(conn_->FetchRow<int64_t>("SELECT count(*) FROM ONLY public.b_default")),
            0);
  for (const auto* table : {"a", "b"}) {
    ASSERT_EQ(ASSERT_RESULT(conn_->FetchRow<int64_t>(
                  Format("SELECT count(*) FROM public.$0", table))),
              10);
  }
}

// A colocated set registered on the native path, after table level locks and transactional DDL
// are turned off. Without table level locks, a schema change of a colocated table aborts every
// other transaction on the colocation tablet, so run_maintenance skips the set, and the functions
// that create or drop its partitions fail before any DDL, which would commit at once. A
// non-colocated set in the same database is still maintained.
TEST_F(PgPartmanNativeTest, ColocatedSetInLegacyDDLMode) {
  constexpr auto kDatabase = "db1";
  ASSERT_OK(conn_->ExecuteFormat("CREATE DATABASE $0 WITH colocation = true", kDatabase));
  auto conn = ASSERT_RESULT(cluster_->ConnectToDB(kDatabase));
  ASSERT_OK(CreatePartmanSchema(&conn));
  ASSERT_OK(CreatePgPartmanExtension(&conn));
  ASSERT_OK(conn.Execute(
      "CREATE TABLE public.colocated (id int NOT NULL, created timestamptz NOT NULL) "
      "PARTITION BY RANGE (created)"));
  ASSERT_OK(conn.Execute(
      "CREATE TABLE public.not_colocated (id int NOT NULL, created timestamptz NOT NULL, "
      "PRIMARY KEY (id, created)) PARTITION BY RANGE (created) WITH (colocation = false)"));
  ASSERT_OK(conn.Execute(
      "CREATE TABLE public.colocated_ids (id int NOT NULL) PARTITION BY RANGE (id)"));
  for (const auto& [table, control_and_interval] :
       {std::pair{"colocated", "'created', 'native', 'daily'"},
        std::pair{"not_colocated", "'created', 'native', 'daily'"},
        std::pair{"colocated_ids", "'id', 'native', '10'"}}) {
    ASSERT_TRUE(ASSERT_RESULT(conn.FetchRow<bool>(Format(
        "SELECT partman.create_parent('public.$0', $1, p_premake := 1)", table,
        control_and_interval))));
    // In the legacy DDL mode, run_maintenance also skips any set that has a default partition.
    ASSERT_OK(conn.ExecuteFormat("DROP TABLE public.$0_default", table));
  }
  // Premake ahead of the clock rather than of the newest row, since the sets have no rows.
  ASSERT_OK(conn.Execute(
      "UPDATE partman.part_config SET premake = 4, infinite_time_partitions = true"));

  const auto num_children = [&conn](const char* table) {
    return conn.FetchRow<int64_t>(
        Format("SELECT count(*) FROM partman.show_partitions('public.$0')", table));
  };
  const auto colocated_children = ASSERT_RESULT(num_children("colocated"));
  const auto not_colocated_children = ASSERT_RESULT(num_children("not_colocated"));
  const auto colocated_ids_children = ASSERT_RESULT(num_children("colocated_ids"));

  ASSERT_OK(RestartInDDLMode(/* use_legacy = */ true));
  conn = ASSERT_RESULT(cluster_->ConnectToDB(kDatabase));
  ASSERT_FALSE(ASSERT_RESULT(conn.FetchRow<bool>(kUseNative)));
  ASSERT_RESULT(conn.Fetch("SELECT partman.run_maintenance()"));
  ASSERT_EQ(ASSERT_RESULT(num_children("colocated")), colocated_children);
  ASSERT_GT(ASSERT_RESULT(num_children("not_colocated")), not_colocated_children);
  for (const auto* query : {
           "SELECT partman.create_partition_time('public.colocated', "
           "ARRAY[now() + interval '10 days'])",
           "SELECT partman.drop_partition_time('public.colocated', interval '1 hour')",
           "SELECT partman.create_sub_parent('public.colocated', 'id', 'native', '10', "
           "p_native_check := 'yes')",
           "SELECT partman.create_partition_id('public.colocated_ids', ARRAY[100]::bigint[])",
           "SELECT partman.drop_partition_id('public.colocated_ids', 10)"}) {
    ASSERT_NOK_STR_CONTAINS(
        conn.Fetch(query),
        "is a colocated table hence maintaining it with pg_partman requires the gflag "
        "ysql_yb_pg_partman_use_native_txn_ddl_and_locks");
  }
  ASSERT_EQ(ASSERT_RESULT(num_children("colocated")), colocated_children);
  ASSERT_EQ(ASSERT_RESULT(num_children("colocated_ids")), colocated_ids_children);

  ASSERT_OK(RestartInDDLMode(/* use_legacy = */ false));
  conn = ASSERT_RESULT(cluster_->ConnectToDB(kDatabase));
  ASSERT_TRUE(ASSERT_RESULT(conn.FetchRow<bool>(kUseNative)));
  ASSERT_RESULT(conn.Fetch("SELECT partman.run_maintenance()"));
  ASSERT_GT(ASSERT_RESULT(num_children("colocated")), colocated_children);
}

// A partition's colocation is fixed when it is created, so a template's colocation option must not
// reach the partition's reloptions: ysql_dump writes them out, and a colocated table stored with
// colocation = false fails to restore.
TEST_F(PgPartmanNativeTest, TemplateColocationIsNotCopied) {
  constexpr auto kDatabase = "db1";
  ASSERT_OK(conn_->ExecuteFormat("CREATE DATABASE $0 WITH colocation = true", kDatabase));
  auto conn = ASSERT_RESULT(cluster_->ConnectToDB(kDatabase));
  ASSERT_OK(CreatePartmanSchema(&conn));
  ASSERT_OK(CreatePgPartmanExtension(&conn));
  ASSERT_OK(conn.Execute(
      "CREATE TABLE public.t (id int NOT NULL, created timestamptz NOT NULL) "
      "PARTITION BY RANGE (created)"));
  ASSERT_OK(conn.Execute(
      "CREATE TABLE public.t_template (id int NOT NULL, created timestamptz NOT NULL) "
      "WITH (colocation = false)"));
  ASSERT_TRUE(ASSERT_RESULT(conn.FetchRow<bool>(
      "SELECT partman.create_parent('public.t', 'created', 'native', 'daily', "
      "p_template_table := 'public.t_template')")));
  const auto [with_option, colocated, total] =
      ASSERT_RESULT((conn.FetchRow<int64_t, int64_t, int64_t>(
          "SELECT count(*) FILTER (WHERE c.reloptions::text LIKE '%colocat%'), "
          "count(*) FILTER (WHERE p.is_colocated), count(*) FROM pg_inherits i "
          "JOIN pg_class c ON c.oid = i.inhrelid CROSS JOIN LATERAL yb_table_properties(c.oid) p "
          "WHERE i.inhparent = 'public.t'::regclass")));
  ASSERT_GT(total, 0);
  ASSERT_EQ(colocated, total);
  ASSERT_EQ(with_option, 0);
}

// NOWAIT is ignored for table locks (#33629), so undo_partition bounds each lock try with
// lock_timeout. Without that, each of its 6 tries waits out the RPC deadline, about 10 minutes.
TEST_F(PgPartmanNativeTest, UndoPartitionLockWaitIsBounded) {
  ASSERT_OK(conn_->Execute("CREATE TABLE public.u (id int NOT NULL) PARTITION BY RANGE (id)"));
  ASSERT_TRUE(ASSERT_RESULT(conn_->FetchRow<bool>(
      "SELECT partman.create_parent('public.u', 'id', 'native', '10')")));
  ASSERT_OK(conn_->Execute("CREATE TABLE public.u_target (id int NOT NULL)"));
  constexpr auto kUndo =
      "SELECT partitions_undone FROM partman.undo_partition('public.u', p_lock_wait := 1, "
      "p_target_table := 'public.u_target')";

  // undo_partition starts with the empty default partition, so it goes straight to locking it.
  auto blocker = ASSERT_RESULT(cluster_->ConnectToDB());
  ASSERT_OK(blocker.Execute("BEGIN"));
  ASSERT_RESULT(blocker.Fetch("SELECT * FROM public.u_default"));

  const auto start = MonoTime::Now();
  ASSERT_EQ(ASSERT_RESULT(conn_->FetchRow<int32_t>(kUndo)), -1);
  ASSERT_LT(MonoTime::Now() - start, MonoDelta::FromSeconds(120 * kTimeMultiplier));

  ASSERT_OK(blocker.Execute("COMMIT"));
  ASSERT_GT(ASSERT_RESULT(conn_->FetchRow<int32_t>(kUndo)), 0);
}

// Retention with retention_keep_table detaches an expired sub-parent and keeps it along with its
// own default partition. Moving a late row for that range out of the top default re-attaches the
// sub-parent and runs create_parent on it, which has to accept the default it already has.
TEST_F(PgPartmanNativeTest, ReattachSubParentWithDefault) {
  ASSERT_OK(conn_->Execute(
      "CREATE TABLE public.e (id int NOT NULL, created timestamptz NOT NULL) "
      "PARTITION BY RANGE (created)"));
  ASSERT_TRUE(ASSERT_RESULT(conn_->FetchRow<bool>(
      "SELECT partman.create_parent('public.e', 'created', 'native', 'monthly', p_premake := 1)")));
  ASSERT_TRUE(ASSERT_RESULT(conn_->FetchRow<bool>(
      "SELECT partman.create_sub_parent('public.e', 'created', 'native', 'daily', "
      "p_native_check := 'yes', p_premake := 1)")));

  // Detach the oldest month the way drop_partition_time does with retention_keep_table.
  const auto month = ASSERT_RESULT(conn_->FetchRow<std::string>(
      "SELECT partition_tablename FROM partman.show_partitions('public.e') LIMIT 1"));
  const auto start = ASSERT_RESULT(conn_->FetchRow<std::string>(Format(
      "SELECT child_start_time::text FROM partman.show_partition_info('public.$0')", month)));
  ASSERT_OK(conn_->ExecuteFormat("ALTER TABLE public.e DETACH PARTITION public.$0", month));
  ASSERT_OK(conn_->ExecuteFormat(
      "DELETE FROM partman.part_config WHERE parent_table = 'public.$0'", month));

  ASSERT_OK(conn_->ExecuteFormat(
      "INSERT INTO public.e VALUES (1, '$0'::timestamptz + interval '1 hour')", start));
  ASSERT_RESULT(conn_->Fetch("SELECT partman.partition_data_time('public.e')"));
  ASSERT_EQ(ASSERT_RESULT(conn_->FetchRow<int64_t>("SELECT count(*) FROM ONLY public.e_default")),
            0);
  ASSERT_EQ(ASSERT_RESULT(conn_->FetchRow<int64_t>(
                Format("SELECT count(*) FROM public.$0", month))),
            1);
}

TEST_F(PgPartmanNativeTest, TestIdDefaultChildNative) {
  RunAndAssertTest("test_native/test_default_child/test-id-default-child.sql");
}

TEST_F(PgPartmanNativeTest, TestTime1Day8HrSubpartNative) {
  RunAndAssertTest("test_native/test_default_child/test-time-1day-8hr-subpart-native.sql");
}

TEST_F(PgPartmanNativeTest, TestTime7HourNative) {
  RunAndAssertTest("test_native/test_default_child/test-time-7hour-native.sql");
}

TEST_F(PgPartmanNativeTest, TestTimeDefaultChildPremade) {
  RunAndAssertTest("test_native/test_default_child/test-time-default-child-premade.sql");
}

TEST_F(PgPartmanNativeTest, TestTimeDefaultChild) {
  RunAndAssertTest("test_native/test_default_child/test-time-default-child.sql");
}

TEST_F(PgPartmanNativeTest, TestTimeElevenWeeksNative) {
  RunAndAssertTest("test_native/test_default_child/test-time-eleven-weeks-native.sql");
}

TEST_F(PgPartmanNativeTest, TestTimeEpochMillisecondsWeekly) {
  RunAndAssertTest(
      "test_native/test_default_child/test-time-epoch-milliseconds-weekly.sql");
}

TEST_F(PgPartmanNativeTest, TestTimeEpochNanosecondsWeekly) {
  RunAndAssertTest("test_native/test_default_child/test-time-epoch-nanoseconds-weekly.sql");
}

TEST_P(PgPartmanTest, TestIdNative) {
  RunAndAssertTest("test_native/yb.port.test-id-native.sql");
}

TEST_P(PgPartmanTest, TestIdGapFill) {
  RunAndAssertTest("test_native/yb.port.test-id-gap-fill.sql");
}

TEST_P(PgPartmanTest, TestIdNativeMixedCase) {
  RunAndAssertTest("test_native/yb.port.test-id-native-mixed-case.sql");
}

TEST_P(PgPartmanTest, TestTimeGapFill) {
  RunAndAssertTest("test_native/yb.port.test-time-gap-fill.sql");
}

TEST_P(PgPartmanTest, TestTimeNativeMixedCase) {
  RunAndAssertTest("test_native/yb.port.test-time-native-mixed-case.sql");
}

TEST_P(PgPartmanTest, TestIdTimeSubpartNative) {
  RunAndAssertTest("test_native/yb.port.test-id-time-subpart-native.sql");
}

TEST_P(PgPartmanTest, TestIdTimeSubpartCustomStartNative) {
  RunAndAssertTest("test_native/yb.port.test-id-time-subpart-custom-start-native.sql");
}

TEST_P(PgPartmanTest, TestTimeIdSubpartNative) {
  RunAndAssertTest("test_native/yb.port.test-time-id-subpart-native.sql");
}

TEST_P(PgPartmanTest, TestTimeEpochIdSubpartNative) {
  RunAndAssertTest("test_native/yb.port.test-time-epoch-id-subpart-native.sql");
}

TEST_P(PgPartmanTest, TestTimeEpochWeeklyNative) {
  RunAndAssertTest("test_native/yb.port.test-time-epoch-weekly-native.sql");
}

TEST_P(PgPartmanTest, TestTimeCustom100YearsWeeklyNative) {
  RunAndAssertTest("test_native/yb.port.test-time-custom-100years-native.sql");
}

TEST_P(PgPartmanTest, TestTimeDailyNative) {
  RunAndAssertTest("test_native/yb.port.test-time-daily-native.sql");
}

TEST_P(PgPartmanTest, TestTimeDailyNativeTablespaceTemplate) {
  RunAndAssertTest(
      "test_native/test_tablespace/yb.port.test-time-daily-native-tablespace-template.sql");
}

TEST_P(PgPartmanTest, TestTimeDailyNativeTablespace) {
  RunAndAssertTest(
      "test_native/test_tablespace/yb.port.test-time-daily-native-tablespace-pg12.sql");
}

TEST_P(PgPartmanTest, TestIdProcedureSourceTable) {
  RunAndAssertTest("test_procedure/yb.port.test-id-procedure-source-table-part1.sql");

  ASSERT_OK(conn_->Execute(
      "CALL partman.partition_data_proc('partman_test.id_taptest_table', p_wait := 0, "
      "p_source_table := 'partman_test.id_taptest_table_source')"));

  RunAndAssertTest("test_procedure/yb.port.test-id-procedure-source-table-part2.sql");

  ASSERT_OK(conn_->Execute("CALL partman.run_maintenance_proc();"));

  RunAndAssertTest("test_procedure/yb.port.test-id-procedure-source-table-part3.sql");
}

TEST_P(PgPartmanTest, TestTimeProcedureEpochWeeklyNative) {
  RunAndAssertTest("test_procedure/yb.port.test-time-procedure-epoch-weekly-native-part1.sql");

  ASSERT_OK(conn_->Execute(
      "CALL partman.partition_data_proc('partman_test.time_taptest_table', p_wait := 0, "
      "p_source_table := 'partman_test.time_taptest_table_source')"));

  RunAndAssertTest("test_procedure/test-time-procedure-epoch-weekly-native-part2.sql");

  ASSERT_OK(conn_->Execute("CALL partman.run_maintenance_proc();"));

  if (!Native()) {
    // part3 counts rows in the default partition, which only the flag-on path creates.
    RunAndAssertTest("test_procedure/test-time-procedure-epoch-weekly-native-part2.sql");
    return;
  }
  RunAndAssertTest("test_procedure/test-time-procedure-epoch-weekly-native-part3.sql");

  ASSERT_OK(conn_->Execute(
      "CALL partman.undo_partition_proc('partman_test.time_taptest_table', p_keep_table := false, "
      "p_wait := 0, p_target_table := 'partman_test.time_taptest_table_target')"));

  RunAndAssertTest("test_procedure/test-time-procedure-epoch-weekly-native-part4.sql");
}

TEST_P(PgPartmanTest, TestTimeProcedureSourceTable) {
  RunAndAssertTest("test_procedure/yb.port.test-time-procedure-source-table-part1.sql");

  ASSERT_OK(conn_->Execute(
      "CALL partman.partition_data_proc('partman_test.time_taptest_table', p_wait := 0, "
      "p_source_table := 'partman_test.time_taptest_table_source')"));

  RunAndAssertTest("test_procedure/yb.port.test-time-procedure-source-table-part2.sql");

  ASSERT_OK(conn_->Execute("CALL partman.run_maintenance_proc();"));

  RunAndAssertTest("test_procedure/yb.port.test-time-procedure-source-table-part3.sql");

  if (!Native()) {
    // undo_partition needs the flag.
    return;
  }
  ASSERT_OK(conn_->Execute(
      "CALL partman.undo_partition_proc('partman_test.time_taptest_table', p_keep_table := false, "
      "p_wait := 0, p_target_table := 'partman_test.time_taptest_table_target')"));

  RunAndAssertTest("test_procedure/test-time-procedure-source-table-part4.sql");
}

TEST_P(PgPartmanTest, TestTimeProcedureWeekly) {
  RunAndAssertTest("test_procedure/yb.port.test-time-procedure-weekly-part1.sql");

  ASSERT_OK(
      conn_->Execute("CALL partman.reapply_constraints_proc('partman_test.time_taptest_table', "
                     "p_drop_constraints := true, p_apply_constraints := true)"));

  RunAndAssertTest("test_procedure/yb.port.test-time-procedure-weekly-part2.sql");
}

TEST_P(PgPartmanTest, TestIdNonSuperUser) {
  RunAndAssertTest("test_native/test_nonsuperuser/test-nonsuperuser-part1.sql");

  std::string owner = "partman_owner";
  InitializeTestCommand(owner);
  RunAndAssertTest("test_native/test_nonsuperuser/yb.port.test-id-nonsuperuser-part2.sql");

  InitializeTestCommand();
  RunAndAssertTest("test_native/test_nonsuperuser/test-nonsuperuser-part3.sql");
}

TEST_P(PgPartmanTest, TestTimeHourlyNonSuperUser) {
  RunAndAssertTest("test_native/test_nonsuperuser/test-nonsuperuser-part1.sql");

  std::string owner = "partman_basic";
  InitializeTestCommand(owner);
  RunAndAssertTest("test_native/test_nonsuperuser/yb.port.test-time-hourly-nonsuperuser-part2.sql");

}

// In a colocated database, a colocated parent needs the native path, and a colocation = false
// parent works on both. Every partition, at every level, and every template gets its parent's
// colocation. Colocated partitions would break a colocation = false parent: its default HASH
// primary key can't be colocated, and without table level locks, a schema change of a colocated
// table, such as ATTACH PARTITION or the template's ALTER OWNER, aborts every other transaction on
// the colocation tablet. A transaction kept open on another colocated table checks the latter.
TEST_P(PgPartmanTest, TestColocatedDatabase) {
  if (UseColocatedDatabase()) {
    GTEST_SKIP() << "The test makes its own colocated database, so this would repeat FlagOn";
  }
  constexpr auto kDatabase = "db1";
  ASSERT_OK(conn_->ExecuteFormat("CREATE DATABASE $0 WITH colocation = true", kDatabase));
  auto conn = ASSERT_RESULT(cluster_->ConnectToDB(kDatabase));
  ASSERT_OK(CreatePartmanSchema(&conn));
  ASSERT_OK(CreatePgPartmanExtension(&conn));

  auto other = ASSERT_RESULT(cluster_->ConnectToDB(kDatabase));
  ASSERT_OK(other.Execute("CREATE TABLE public.other (id int PRIMARY KEY)"));
  ASSERT_OK(other.Execute("BEGIN"));
  ASSERT_OK(other.Execute("INSERT INTO public.other VALUES (1)"));

  ASSERT_OK(conn.Execute(
      "CREATE TABLE public.colocated (id int NOT NULL, created timestamptz NOT NULL) "
      "PARTITION BY RANGE (created)"));
  constexpr auto kCreateColocated =
      "SELECT partman.create_parent('public.colocated', 'created', 'native', 'daily')";
  if (Native()) {
    ASSERT_TRUE(ASSERT_RESULT(conn.FetchRow<bool>(kCreateColocated)));
    ASSERT_OK(conn.Execute(
        "INSERT INTO public.colocated SELECT g, now() FROM generate_series(1, 10) g"));
  } else {
    ASSERT_NOK_STR_CONTAINS(
        conn.FetchRow<bool>(kCreateColocated),
        "is a colocated table hence registering it to pg_partman maintenance requires the gflag "
        "ysql_yb_pg_partman_use_native_txn_ddl_and_locks");
  }

  // A time based set, and an id based one sub-partitioned by time.
  ASSERT_OK(conn.Execute(
      "CREATE TABLE public.not_colocated (id int NOT NULL, created timestamptz NOT NULL, "
      "PRIMARY KEY (id, created)) PARTITION BY RANGE (created) WITH (colocation = false)"));
  ASSERT_TRUE(ASSERT_RESULT(conn.FetchRow<bool>(
      "SELECT partman.create_parent('public.not_colocated', 'created', 'native', 'daily')")));
  ASSERT_OK(conn.Execute(
      "CREATE TABLE public.not_colocated_ids (id int NOT NULL, created timestamptz NOT NULL, "
      "PRIMARY KEY (id, created)) PARTITION BY RANGE (id) WITH (colocation = false)"));
  ASSERT_TRUE(ASSERT_RESULT(conn.FetchRow<bool>(
      "SELECT partman.create_parent('public.not_colocated_ids', 'id', 'native', '10', "
      "p_premake := 1)")));
  ASSERT_TRUE(ASSERT_RESULT(conn.FetchRow<bool>(
      "SELECT partman.create_sub_parent('public.not_colocated_ids', 'created', 'native', 'daily', "
      "p_native_check := 'yes', p_premake := 1)")));
  for (const auto* table : {"not_colocated", "not_colocated_ids"}) {
    ASSERT_OK(conn.ExecuteFormat(
        "INSERT INTO public.$0 SELECT g, now() FROM generate_series(1, 10) g", table));
  }
  ASSERT_RESULT(conn.Fetch("SELECT partman.run_maintenance()"));

  ASSERT_OK(other.Execute("COMMIT"));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int64_t>("SELECT count(*) FROM public.other")), 1);

  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int64_t>(
                "SELECT count(*) FROM pg_inherits i JOIN pg_class c ON c.oid = i.inhrelid "
                "CROSS JOIN LATERAL yb_table_properties(i.inhparent) p "
                "CROSS JOIN LATERAL yb_table_properties(i.inhrelid) k "
                "WHERE c.relkind IN ('r', 'p') AND (k.is_colocated IS DISTINCT FROM p.is_colocated "
                "OR k.tablegroup_oid IS DISTINCT FROM p.tablegroup_oid)")),
            0);
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int64_t>(
                "SELECT count(*) FROM partman.part_config c "
                "CROSS JOIN LATERAL yb_table_properties(c.parent_table::regclass) p "
                "CROSS JOIN LATERAL yb_table_properties(c.template_table::regclass) t "
                "WHERE t.is_colocated IS DISTINCT FROM p.is_colocated")),
            0);

  // How many tables of a set, its parent and partitions at every level, are colocated, how many are
  // partitioned, and how many there are.
  const auto set_tables = [&conn](const std::string& table) {
    return conn.FetchRow<int64_t, int64_t, int64_t>(Format(
        "WITH RECURSIVE tree(relid) AS (SELECT 'public.$0'::regclass::oid UNION ALL "
        "SELECT i.inhrelid FROM pg_inherits i JOIN tree ON i.inhparent = tree.relid) "
        "SELECT count(*) FILTER (WHERE p.is_colocated), count(*) FILTER (WHERE c.relkind = 'p'), "
        "count(*) FROM tree JOIN pg_class c ON c.oid = tree.relid "
        "CROSS JOIN LATERAL yb_table_properties(tree.relid) p", table));
  };
  if (Native()) {
    const auto [colocated, partitioned, total] = ASSERT_RESULT(set_tables("colocated"));
    ASSERT_GT(total, 1);
    ASSERT_EQ(colocated, total);
  }
  {
    const auto [colocated, partitioned, total] = ASSERT_RESULT(set_tables("not_colocated"));
    ASSERT_GT(total, 1);
    ASSERT_EQ(colocated, 0);
  }
  const auto [colocated, partitioned, total] = ASSERT_RESULT(set_tables("not_colocated_ids"));
  ASSERT_GT(partitioned, 1);
  ASSERT_GT(total, partitioned);
  ASSERT_EQ(colocated, 0);
}

// A colocated database on the native path, with ysql_yb_enable_colocated_tables_with_tablespaces
// off, or on (its default).
class PgPartmanColocatedTablespaceTest : public PgPartmanTestBase,
                                         public ::testing::WithParamInterface<bool> {
 protected:
  bool UseColocatedDatabase() const override { return true; }

  void ConfigureClusterFlags(ExternalMiniClusterOptions* opts) override {
    ConfigureNativeFlags(opts);
    opts->AddFlag(Format("--ysql_yb_enable_colocated_tables_with_tablespaces=$0", GetParam()));
  }
};

// Partitions are created in their parent's tablespace. With the flag on, a colocated parent and its
// partitions share that tablespace's own tablegroup, so the tablespace's placement applies to them.
// With it off, they stay in the default tablegroup, and the tablespace is only recorded.
TEST_P(PgPartmanColocatedTablespaceTest, PartitionsFollowParentTablespace) {
  ASSERT_OK(conn_->Execute(
      "CREATE TABLESPACE ts1 WITH (replica_placement = '{\"num_replicas\": 1, "
      "\"placement_blocks\": [{\"cloud\": \"cloud1\", \"region\": \"datacenter1\", "
      "\"zone\": \"rack1\", \"min_num_replicas\": 1}]}')"));
  ASSERT_OK(conn_->Execute(
      "CREATE TABLE public.colocated (id int NOT NULL, created timestamptz NOT NULL) "
      "PARTITION BY RANGE (created) TABLESPACE ts1"));
  ASSERT_OK(conn_->Execute(
      "CREATE TABLE public.not_colocated (id int NOT NULL, created timestamptz NOT NULL, "
      "PRIMARY KEY (id, created)) PARTITION BY RANGE (created) WITH (colocation = false) "
      "TABLESPACE ts1"));
  // Past the premade partitions, so that rows for it go to the default partition, and
  // partition_data_time creates a partition for them.
  const auto [later, later_suffix] = ASSERT_RESULT((conn_->FetchRow<std::string, std::string>(
      "SELECT (now() + interval '10 days')::text, "
      "to_char(now() + interval '10 days', 'YYYY_MM_DD')")));
  // A non-colocated default that already exists outside the parent's tablespace is moved there
  // when create_parent attaches it.
  ASSERT_OK(conn_->Execute(
      "CREATE TABLE public.not_colocated_default (LIKE public.not_colocated INCLUDING ALL) "
      "WITH (colocation = false)"));
  for (const auto* table : {"colocated", "not_colocated"}) {
    ASSERT_TRUE(ASSERT_RESULT(conn_->FetchRow<bool>(Format(
        "SELECT partman.create_parent('public.$0', 'created', 'native', 'daily', "
        "p_premake := 1)", table))));
  }
  // A non-colocated child that already exists outside the parent's tablespace, say from a run
  // that failed after creating it, is moved there when it is attached.
  ASSERT_OK(conn_->ExecuteFormat(
      "CREATE TABLE public.not_colocated_p$0 (LIKE public.not_colocated INCLUDING ALL) "
      "WITH (colocation = false)", later_suffix));
  for (const auto* table : {"colocated", "not_colocated"}) {
    ASSERT_OK(conn_->ExecuteFormat(
        "INSERT INTO public.$0 SELECT g, '$1' FROM generate_series(1, 10) g", table, later));
    ASSERT_RESULT(conn_->Fetch(Format(
        "SELECT partman.partition_data_time('public.$0', p_batch_count := 10)", table)));
  }
  ASSERT_RESULT(conn_->Fetch("SELECT partman.run_maintenance()"));

  // How many of a set's partitions, its default included, are outside ts1, are colocated, are in
  // a tablegroup other than the parent's, and how many there are.
  const auto partitions = [this](const std::string& table) {
    return conn_->FetchRow<int64_t, int64_t, int64_t, int64_t>(Format(
        "SELECT count(*) FILTER (WHERE t.spcname IS DISTINCT FROM 'ts1'), "
        "count(*) FILTER (WHERE k.is_colocated), "
        "count(*) FILTER (WHERE k.tablegroup_oid IS DISTINCT FROM p.tablegroup_oid), count(*) "
        "FROM pg_inherits i JOIN pg_class c ON c.oid = i.inhrelid "
        "LEFT JOIN pg_tablespace t ON t.oid = c.reltablespace "
        "CROSS JOIN LATERAL yb_table_properties(i.inhparent) p "
        "CROSS JOIN LATERAL yb_table_properties(i.inhrelid) k "
        "WHERE i.inhparent = 'public.$0'::regclass", table));
  };
  for (const auto& [table, is_colocated] :
       {std::pair{"colocated", true}, std::pair{"not_colocated", false}}) {
    const auto [outside_ts1, colocated, other_tablegroup, total] =
        ASSERT_RESULT(partitions(table));
    ASSERT_GT(total, 3);
    ASSERT_EQ(outside_ts1, 0);
    ASSERT_EQ(colocated, is_colocated ? total : 0);
    ASSERT_EQ(other_tablegroup, 0);
    ASSERT_EQ(ASSERT_RESULT(conn_->FetchRow<int64_t>(
                  Format("SELECT count(*) FROM ONLY public.$0_default", table))),
              0);
    ASSERT_EQ(ASSERT_RESULT(conn_->FetchRow<int64_t>(
                  Format("SELECT count(*) FROM public.$0", table))),
              10);
  }
  ASSERT_EQ(ASSERT_RESULT(conn_->FetchRow<std::string>(
                "SELECT coalesce(t.spcname, '') "
                "FROM yb_table_properties('public.colocated'::regclass) p "
                "JOIN pg_yb_tablegroup g ON g.oid = p.tablegroup_oid "
                "LEFT JOIN pg_tablespace t ON t.oid = g.grptablespace")),
            GetParam() ? "ts1" : "");
}

INSTANTIATE_TEST_SUITE_P(
    , PgPartmanColocatedTablespaceTest, ::testing::Bool(),
    [](const ::testing::TestParamInfo<bool>& info) {
      return info.param ? "TablespacesFlagOn" : "TablespacesFlagOff";
    });

// Children are named after the parent table alone, so same-named partition sets in two schemas
// have children with the same names.
TEST_P(PgPartmanTest, TestSameNameInTwoSchemas) {
  for (const auto* schema : {"s1", "s2"}) {
    ASSERT_OK(conn_->ExecuteFormat("CREATE SCHEMA $0", schema));
    ASSERT_OK(conn_->ExecuteFormat(
        "CREATE TABLE $0.by_time (id int NOT NULL, created timestamptz NOT NULL) "
        "PARTITION BY RANGE (created)", schema));
    ASSERT_TRUE(ASSERT_RESULT(conn_->FetchRow<bool>(Format(
        "SELECT partman.create_parent('$0.by_time', 'created', 'native', 'daily')", schema))));
    ASSERT_OK(conn_->ExecuteFormat(
        "CREATE TABLE $0.by_id (id int NOT NULL) PARTITION BY RANGE (id)", schema));
    ASSERT_TRUE(ASSERT_RESULT(conn_->FetchRow<bool>(Format(
        "SELECT partman.create_parent('$0.by_id', 'id', 'native', '10')", schema))));
  }
  for (const auto* table : {"by_time", "by_id"}) {
    const auto num_children = [this, table](const char* schema) -> Result<int64_t> {
      return conn_->FetchRow<int64_t>(
          Format("SELECT count(*) FROM partman.show_partitions('$0.$1')", schema, table));
    };
    const auto s1_children = ASSERT_RESULT(num_children("s1"));
    ASSERT_GT(s1_children, 0);
    ASSERT_EQ(ASSERT_RESULT(num_children("s2")), s1_children);
  }
}

}; // namespace yb
