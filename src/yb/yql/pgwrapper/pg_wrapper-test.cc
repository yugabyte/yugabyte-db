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

#include <functional>
#include <regex>

#include <boost/algorithm/string.hpp>
#include "yb/client/yb_table_name.h"

#include "yb/common/ddl_mode-test-util.h"
#include "yb/common/wire_protocol.h"

#include "yb/master/master_admin.proxy.h"

#include "yb/rpc/rpc_controller.h"

#include "yb/server/server_base.pb.h"
#include "yb/server/server_base.proxy.h"

#include "yb/util/backoff_waiter.h"
#include "yb/util/env.h"
#include "yb/util/flags.h"
#include "yb/util/logging_test_util.h"
#include "yb/util/path_util.h"
#include "yb/util/pg_util.h"
#include "yb/util/result.h"
#include "yb/util/status_format.h"
#include "yb/util/subprocess.h"
#include "yb/util/test_util.h"
#include "yb/util/to_stream.h"
#include "yb/util/tsan_util.h"

#include "yb/client/client.h"
#include "yb/client/table_info.h"

#include "yb/gutil/sysinfo.h"

#include "yb/yql/pgwrapper/pg_wrapper.h"
#include "yb/yql/pgwrapper/pg_wrapper_test_base.h"
#include "yb/yql/pgwrapper/libpq_utils.h"

using gflags::CommandLineFlagInfo;
using yb::master::FlushTablesRequestPB;
using yb::master::FlushTablesResponsePB;
using yb::master::IsFlushTablesDoneRequestPB;
using yb::master::IsFlushTablesDoneResponsePB;

using std::string;
using std::vector;
using std::unique_ptr;

using yb::rpc::RpcController;

using namespace std::literals;

DECLARE_int32(ysql_log_min_duration_statement);
DECLARE_string(ysql_pg_conf_csv);

namespace yb {
namespace pgwrapper {
namespace {

constexpr std::string_view kPgFlagPrefix = "ysql_";

template<bool Auth, bool Encrypted>
struct ConnectionStrategy {
  static const bool UseAuth = Auth;
  static const bool EncryptConnection = Encrypted;
};

template<class Strategy>
class PgWrapperTestHelper: public PgCommandTestBase {
 protected:
  PgWrapperTestHelper() : PgCommandTestBase(Strategy::UseAuth, Strategy::EncryptConnection) {}
};

} // namespace

TEST(FormatPgGFlagValueTest, QuotingBehavior) {
  // Pre-quoted string values should pass through unchanged.
  ASSERT_EQ(FormatPgGFlagValue("'read committed'", "string"), "'read committed'");
  ASSERT_EQ(FormatPgGFlagValue("'serializable'", "string"), "'serializable'");

  // Unquoted string values should be wrapped in single quotes.
  // ysql_default_transaction_isolation: spaces cause PG config parse failure without quotes.
  ASSERT_EQ(FormatPgGFlagValue("read committed", "string"), "'read committed'");
  ASSERT_EQ(FormatPgGFlagValue("repeatable read", "string"), "'repeatable read'");
  // ysql_datestyle: comma+space causes PG config parse failure without quotes.
  ASSERT_EQ(FormatPgGFlagValue("ISO, MDY", "string"), "'ISO, MDY'");
  // ysql_timezone: no spaces, quoting is harmless.
  ASSERT_EQ(FormatPgGFlagValue("America/New_York", "string"), "'America/New_York'");
  ASSERT_EQ(FormatPgGFlagValue("GMT+5", "string"), "'GMT+5'");
  ASSERT_EQ(FormatPgGFlagValue("none", "string"), "'none'");

  // Internal single quotes should be escaped by doubling.
  ASSERT_EQ(FormatPgGFlagValue("foo'bar", "string"), "'foo''bar'");
  ASSERT_EQ(FormatPgGFlagValue("foo'''bar", "string"), "'foo''''''bar'");

  // Non-string types should pass through unchanged without quoting.
  ASSERT_EQ(FormatPgGFlagValue("42", "int32"), "42");
  ASSERT_EQ(FormatPgGFlagValue("true", "bool"), "true");
}

TEST(PgWrapperPathTest, PostgresExecutablePath) {
  const auto install_root = GetPostgresInstallRoot();
  const auto executable_path = PgWrapper::GetPostgresExecutablePath();

  ASSERT_EQ(executable_path, JoinPathSegments(install_root, "bin", "postgres"));
  ASSERT_EQ(DirName(executable_path), JoinPathSegments(install_root, "bin"));
  ASSERT_EQ(BaseName(executable_path), "postgres");
}

YB_DEFINE_ENUM(FlushOrCompaction, (kFlush)(kFlushRegularOnly)(kCompaction));

auto GetFlushCompactFlags(FlushOrCompaction flush_or_compaction) {
  return flush_or_compaction == FlushOrCompaction::kFlushRegularOnly ?
      tablet::FLUSH_COMPACT_REGULAR_FOR_TEST_ONLY : tablet::FLUSH_COMPACT_DEFAULT;
}

class PgWrapperTest : public PgWrapperTestHelper<ConnectionStrategy<false, false>> {
 protected:
  Result<PGConn> ConnectToDB(const std::string& dbname) const {
    return PGConnBuilder({
      .host = pg_ts->bound_rpc_addr().host(),
      .port = pg_ts->ysql_port(),
      .dbname = dbname
    }).Connect();
  }

  void FlushTableById(const TableId&  table_id) {
    DoFlushOrCompact(table_id, /* namespace_name= */ "", FlushOrCompaction::kFlush);
  }

  void CompactTableById(const TableId& table_id) {
    DoFlushOrCompact(table_id, /* namespace_name= */ "", FlushOrCompaction::kCompaction);
  }

  void FlushRegularRocksDbInNamespace(string namespace_name) {
    DoFlushOrCompact(/* table_id= */ "", namespace_name, FlushOrCompaction::kFlushRegularOnly);
  }

  void DoFlushOrCompact(
      const TableId& table_id,
      const std::string& namespace_name,
      FlushOrCompaction flush_or_compaction) {
    if (!table_id.empty() && !namespace_name.empty()) {
      FAIL() << "Only one of table_id and namespace_name should be specified: "
             << YB_EXPR_TO_STREAM_COMMA_SEPARATED(table_id, namespace_name);
    }
    RpcController rpc;
    auto master_proxy = cluster_->GetMasterProxy<master::MasterAdminProxy>();

    FlushTablesResponsePB flush_tables_resp;
    FlushTablesRequestPB compaction_req;
    if (!table_id.empty()) {
      compaction_req.add_tables()->set_table_id(table_id);
    }
    if (!namespace_name.empty()) {
      auto& ns = *compaction_req.add_tables()->mutable_namespace_();
      ns.set_name(namespace_name);
      ns.set_database_type(YQLDatabase::YQL_DATABASE_PGSQL);
    }
    compaction_req.set_is_compaction(flush_or_compaction == FlushOrCompaction::kCompaction);
    compaction_req.set_flags(GetFlushCompactFlags(flush_or_compaction));
    LOG(INFO) << "Sending a " << flush_or_compaction << " request: "
              << compaction_req.DebugString();
    ASSERT_OK(master_proxy.FlushTables(compaction_req, &flush_tables_resp, &rpc));

    if (flush_tables_resp.has_error()) {
      FAIL() << flush_tables_resp.error().ShortDebugString();
    }

    IsFlushTablesDoneRequestPB wait_req;
    IsFlushTablesDoneResponsePB wait_resp;
    wait_req.set_flush_request_id(flush_tables_resp.flush_request_id());

    ASSERT_OK(WaitFor(
        [&]() -> Result<bool> {
          rpc.Reset();
          RETURN_NOT_OK(master_proxy.IsFlushTablesDone(wait_req, &wait_resp, &rpc));

          if (wait_resp.has_error()) {
            if (wait_resp.error().status().code() == AppStatusPB::NOT_FOUND) {
              return STATUS_FORMAT(
                  NotFound, "$0 request was deleted: $1",
                  flush_or_compaction, flush_tables_resp.flush_request_id());
            }

            return StatusFromPB(wait_resp.error().status());
          }

          if (wait_resp.done()) {
            if (!wait_resp.success()) {
              return STATUS_FORMAT(
                  InternalError, "$0 request failed: $1", flush_or_compaction,
                  wait_resp.ShortDebugString());
            }
            return true;
          }
          return false;
        },
        MonoDelta::FromSeconds(20),
        "Compaction"
    ));
    LOG(INFO) << "Table " << table_id << " " << flush_or_compaction << " finished";
  }

  // Verifier signature: (hba_content, guc_content, ident_content,
  //                      hba_error_expected, guc_error_expected, ident_error_expected)
  // Empty content means "skip this config type". Empty error means "expect success".
  using ConfVerifier = std::function<void(
      const string&, const string&, const string&, const string&, const string&, const string&)>;

  void RunConfValidationCases(ConfVerifier verify) {
    // GUC validation
    verify("", "enable_seqscan=on", "", "", "", "");
    verify("", "enable_seqscan=onn", "", "", "enable_seqscan.*requires a boolean value", "");
    verify("", "work_mem='not_a_number'", "", "", "invalid value.*work_mem", "");
    verify("", "= bad_syntax", "", "", "syntax error", "");
    verify("", "nonexistent_param=42", "", "", "nonexistent_param", "");
    verify(
        "", "log_min_messages='foo'", "", "",
        "invalid value.*log_min_messages.*"
        "Unrecognized log level",
        "");

    // HBA validation
    verify("host all all 0.0.0.0/0 trust", "", "", "", "", "");
    verify(
        "host all all 0.0.0.0/0 bogus_method", "", "",
        "invalid authentication method \"bogus_method\"", "", "");
    verify(
        "host all all 999.999.999.999/32 trust", "", "",
        "specifying both host name and CIDR mask is invalid", "", "");
    verify("host all all 0.0.0.0/0", "", "", "end-of-line before authentication method", "", "");

    // Ident validation
    verify("", "", "mymap system_user pg_user", "", "", "");
    verify("", "", "only_one_field", "", "", "missing entry");
    verify("", "", "mymap /[invalid pg_user", "", "", "invalid regular expression");

    // Multiple errors in one request
    verify(
        "host all all 0.0.0.0/0 bad_auth", "work_mem='not_a_number'", "",
        "invalid authentication method", "work_mem", "");
  }
};

using PgWrapperTestAuth = PgWrapperTestHelper<ConnectionStrategy<true, false>>;
using PgWrapperTestSecure = PgWrapperTestHelper<ConnectionStrategy<false, true>>;
using PgWrapperTestAuthSecure = PgWrapperTestHelper<ConnectionStrategy<true, true>>;

TEST_F(PgWrapperTestAuth, TestConnectionAuth) {
  ASSERT_NO_FATALS(RunPsqlCommand(
      "SELECT client_dn FROM pg_stat_ssl WHERE ssl=true",
      R"#(
         client_dn
        -----------
        (0 rows)
      )#"
  ));
}

TEST_F(PgWrapperTestSecure, TestConnectionTLS) {
  ASSERT_NO_FATALS(RunPsqlCommand(
      "SELECT client_dn FROM pg_stat_ssl WHERE ssl=true",
      R"#(
                client_dn
        -------------------------
         /O=YugaByte/CN=yugabyte
        (1 row)
      )#"
  ));
}


TEST_F(PgWrapperTestAuthSecure, TestConnectionAuthTLS) {
  ASSERT_NO_FATALS(RunPsqlCommand(
      "SELECT client_dn FROM pg_stat_ssl WHERE ssl=true",
      R"#(
                client_dn
        -------------------------
         /O=YugaByte/CN=yugabyte
        (1 row)
      )#"
  ));
}

TEST_F(PgWrapperTest, TestStartStop) {
  ASSERT_NO_FATALS(CreateTable("CREATE TABLE mytbl (k INT PRIMARY KEY, v TEXT)"));
  ASSERT_NO_FATALS(InsertOneRow("INSERT INTO mytbl (k, v) VALUES (100, 'foo')"));
  ASSERT_NO_FATALS(InsertOneRow("INSERT INTO mytbl (k, v) VALUES (200, 'bar')"));
  ASSERT_NO_FATALS(RunPsqlCommand(
      "SELECT k, v FROM mytbl ORDER BY k",
      R"#(
          k  |  v
        -----+-----
         100 | foo
         200 | bar
        (2 rows)
      )#"
  ));
}

TEST_F(PgWrapperTest, TestCompactHistoryWithTxn) {
  ASSERT_NO_FATALS(CreateTable("CREATE TABLE mytbl (k INT PRIMARY KEY, v TEXT)"));

  ASSERT_NO_FATALS(InsertOneRow("INSERT INTO mytbl (k, v) VALUES (100, 'value1')"));
  string table_id;
  LOG(INFO) << "Preparing to force a compaction on the table we created";
  {
    auto client = ASSERT_RESULT(cluster_->CreateClient());

    const auto tables = ASSERT_RESULT(client->ListTables());
    for (const auto& table : tables) {
      if (table.has_table() && table.table_name() == "mytbl") {
        table_id = table.table_id();
        break;
      }
    }
  }
  ASSERT_TRUE(!table_id.empty());

  for (int i = 2; i <= 5; ++i) {
    ASSERT_NO_FATALS(UpdateOneRow(
        Format("UPDATE mytbl SET v = 'value$0' WHERE k = 100", i)));
    ASSERT_NO_FATALS(FlushTableById(table_id));
  }

  ASSERT_NO_FATALS(RunPsqlCommand(
      "SELECT k, v FROM mytbl WHERE k = 100",
      R"#(
          k  |   v
        -----+--------
         100 | value5
        (1 row)
      )#"
  ));

  std::thread read_txn_thread([this]{
    LOG(INFO) << "Starting transaction to read data and wait";
    RunPsqlCommand(
        "BEGIN TRANSACTION ISOLATION LEVEL REPEATABLE READ; "
        "SELECT * FROM mytbl WHERE k = 100; "
        "SELECT pg_sleep(30); "
        "SELECT * FROM mytbl WHERE k = 100; "
        "COMMIT; "
        "SELECT * FROM mytbl WHERE k = 100;",
        R"#(
          BEGIN
            k  |   v
          -----+--------
           100 | value5
          (1 row)

           pg_sleep
          ----------

          (1 row)

          ROLLBACK
            k  |   v
          -----+--------
           100 | value7
          (1 row)
        )#");
    LOG(INFO) << "Transaction finished";
  });

  // Give our transaction a chance to start up the backend and perform the first read.
  std::this_thread::sleep_for(5s);

  // Generate a few more files.
  for (int i = 6; i <= 7; ++i) {
    ASSERT_NO_FATALS(UpdateOneRow(
        Format("UPDATE mytbl SET v = 'value$0' WHERE k = 100", i)));
    ASSERT_NO_FATALS(FlushTableById(table_id));
  }

  ASSERT_NO_FATALS(CompactTableById(table_id));

  read_txn_thread.join();
}

TEST_F(PgWrapperTest, InsertSelect) {
  ASSERT_NO_FATALS(CreateTable("CREATE TABLE mytbl (k INT, v TEXT)"));

  ASSERT_NO_FATALS(InsertOneRow("INSERT INTO mytbl (k, v) VALUES (1, 'abc')"));
  for (size_t i = 0; i != RegularBuildVsSanitizers(7U, 1U); ++i) {
     ASSERT_NO_FATALS(InsertRows(
         "INSERT INTO mytbl SELECT * FROM mytbl", 1 << i /* expected_rows */));
  }
}

TEST_F(PgWrapperTest, TestHungPg) {
  const std::string kTableName = "test_table";
  const auto SIGKILL_CHILDREN_AFTER_SECS = 5s;
  const auto kQuery = Format("EXPLAIN ANALYZE SELECT * FROM $0", kTableName);

  auto conn = ASSERT_RESULT(ConnectToDB(std::string()));
  ASSERT_OK(conn.ExecuteFormat("CREATE TABLE $0 (i int)", kTableName));
  ASSERT_OK(conn.FetchAllAsString(kQuery)); // Sanity check

  LOG(INFO) << "Killing the other two tservers: " << cluster_->num_tablet_servers();
  ASSERT_EQ(cluster_->num_tablet_servers(), 3);
  for (size_t i = 0; i < cluster_->num_tablet_servers(); i++) {
    if (cluster_->tablet_server(i) != pg_ts)
      kill(cluster_->tablet_server(i)->pid(), SIGKILL);
  }

  std::atomic<bool> select_complete = false;
  auto select_thread = std::thread([&conn, &select_complete, kQuery] {
    ASSERT_NOK(conn.FetchAllAsString(kQuery));
    select_complete = true;
  });

  // The select should still be running because it's stuck waiting for other tservers
  std::this_thread::sleep_for(5s);
  ASSERT_FALSE(select_complete.load());

  LOG(INFO) << "Sending interrupt to the postmaster";
  ASSERT_OK(pg_ts->SignalPostmaster(SIGINT));

  ASSERT_OK(LoggedWaitFor([&select_complete]() -> Result<bool> {
    return select_complete.load();
  }, SIGKILL_CHILDREN_AFTER_SECS + 1s, "Waiting for query started before the postmaster signal"));

  // The select should have completed
  ASSERT_TRUE(select_complete.load());

  // Wrap things up
  select_thread.join();
}

class PgWrapperOneNodeClusterTest : public PgWrapperTest {
 public:
  int GetNumTabletServers() const override {
    return 1;
  }

  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgCommandTestBase::UpdateMiniClusterOptions(options);
    options->replication_factor = 1;
  }

  Status WaitForPostgresToStart(MonoDelta timeout) {
    return WaitFor([this]() -> Result<bool> {
      return ResultToStatus(RunPsqlCommand("SELECT 1")).ok();
    }, timeout, "Postgres has started");
  }
};

TEST_F(PgWrapperOneNodeClusterTest, TestPostgresLockFiles) {
  MonoDelta timeout = 15s;

  const auto pid_file = JoinPathSegments(pg_ts->GetRootDir(), "pg_data", "postmaster.pid");

  std::vector<std::string> lock_files;
  lock_files.push_back(pid_file);
  lock_files.emplace_back(
      PgDeriveSocketLockFile(HostPort(pg_ts->bind_host(), pg_ts->pgsql_rpc_port())));

  auto validate_files = [&lock_files, env = Env::Default()](bool exists) -> Status {
    for (const auto& lock_file : lock_files) {
      SCHECK_EQ(
          exists, env->FileExists(lock_file), IllegalState,
          Format("$0 file $1found", lock_file, (exists ? " not " : "")));
    }
    return Status::OK();
  };

  auto write_lock_files = [this, &lock_files](const std::string& data) -> Status {
    // Use sync_on_close flag to ensure that the file is flushed to disk when tserver tries to read
    // it.
    RWFileOptions opts;
    opts.sync_on_close = true;
    opts.mode = Env::CREATE_IF_NON_EXISTING_TRUNCATE;

    LOG(INFO) << "Writing lock files with data: \n'" << data << "'";

    for (const auto& lock_file : lock_files) {
      std::unique_ptr<RWFile> file;
      RETURN_NOT_OK(env_->NewRWFile(opts, lock_file, &file));
      if (!data.empty()) {
        RETURN_NOT_OK(file->Write(0, data));
      }
      RETURN_NOT_OK(file->Close());
    }
    return Status::OK();
  };

  auto restart_tserver_and_validate = [&](const std::string& lock_file_data) -> Status {
    pg_ts->Shutdown();
    RETURN_NOT_OK(WaitFor(
        [&]() -> Result<bool> { return validate_files(/*exists=*/false).ok(); }, timeout,
        "Lock files to clear"));

    RETURN_NOT_OK(write_lock_files(lock_file_data));

    RETURN_NOT_OK(pg_ts->Start(false /* start_cql_proxy */));
    RETURN_NOT_OK(cluster_->WaitForTabletServerCount(GetNumTabletServers(), timeout));
    RETURN_NOT_OK(WaitForPostgresToStart(timeout));
    RETURN_NOT_OK(validate_files(/*exists=*/true));

    return Status::OK();
  };

  // Wait for postgres server to start and setup lock files.
  ASSERT_OK(WaitForPostgresToStart(timeout));
  ASSERT_OK(validate_files(/*exists=*/true));

  // Test empty lock files.
  ASSERT_OK(restart_tserver_and_validate(""));

  // Test lock files with string pid (invalid).
  ASSERT_OK(restart_tserver_and_validate("abcde\n" + pid_file));

  const auto killMsg = "Killing older postgres process";

  // Test lock files with a random integer pid (valid).
  {
    auto kill_mgs_watcher = StringWaiterLogSink(killMsg);
    ASSERT_OK(restart_tserver_and_validate("1002\n" + pid_file));
    ASSERT_FALSE(kill_mgs_watcher.IsEventOccurred());
  }

  // Test lock files with integer pid (our own pid) and ensure that tserver does not kill us.
  {
    const auto my_pid = getpid();
    auto kill_mgs_watcher = StringWaiterLogSink(killMsg);
    ASSERT_OK(restart_tserver_and_validate(Format("$0\n$1", my_pid, pid_file)));
    ASSERT_FALSE(kill_mgs_watcher.IsEventOccurred());
  }
}

TEST_F(PgWrapperOneNodeClusterTest, TestPgStatUserTablesPersistence) {

  const std::string kTableName = "test_table";
  {
    auto conn = ASSERT_RESULT(ConnectToDB(std::string()));
    ASSERT_OK(conn.ExecuteFormat("CREATE TABLE $0 (i int)", kTableName));
    ASSERT_OK(conn.ExecuteFormat("ANALYZE $0", kTableName));
  }

  const auto get_last_analyze_time = [this]() -> Result<MonoDelta> {
    auto conn = VERIFY_RESULT(ConnectToDB(std::string()));
    auto result = VERIFY_RESULT(conn.FetchRow<MonoDelta>(
        "SELECT last_analyze FROM pg_stat_user_tables WHERE relname = 'test_table'"));
    return result;
  };

  auto last_analyze_time_before_restart = ASSERT_RESULT(get_last_analyze_time());

  auto shutdown_mode = SafeShutdown::kTrue;
#ifdef HAVE_SYS_PRCTL_H
  shutdown_mode = SafeShutdown::kFalse;
#endif

  pg_ts->Shutdown(shutdown_mode);
  LOG(INFO) << "Starting the tablet server again";
  ASSERT_OK(pg_ts->Restart(/* start_cql_proxy= */ false));

  auto last_analyze_time_after_restart = ASSERT_RESULT(get_last_analyze_time());
  ASSERT_EQ(
      last_analyze_time_before_restart.ToMicroseconds(),
      last_analyze_time_after_restart.ToMicroseconds());
}

class PgWrapperLocalhostTest : public PgWrapperOneNodeClusterTest {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgWrapperOneNodeClusterTest::UpdateMiniClusterOptions(options);
    // Bind to 127.0.0.1, which is what "localhost" resolves to.
    options->bind_to_unique_loopback_addresses = false;
    options->wait_for_tservers_to_accept_ysql_connections = true;
  }
};

// With no host given, YB's libpq must connect to localhost over TCP rather than to a Unix socket in
// DEFAULT_PGSOCKET_DIR: the tserver puts its socket in a per-tserver directory instead.
TEST_F(PgWrapperLocalhostTest, ConnectWithoutHost) {
  ASSERT_EQ(pg_ts->bind_host(), "127.0.0.1");
  // Go through env so that PGHOST and PGHOSTADDR from the test's environment can't supply a host.
  const std::vector<std::string> argv{
      "/usr/bin/env", "-u", "PGHOST", "-u", "PGHOSTADDR",
      GetPostgresInstallRoot() + "/bin/ysqlsh",
      "-p", std::to_string(pg_ts->ysql_port()),
      "-U", "yugabyte",
      "-X", "-A", "-t",
      "-c", "SELECT 1"};
  Subprocess proc(argv.front(), argv);
  std::string out, err;
  ASSERT_OK_PREPEND(proc.Call(&out, &err), Format("ysqlsh stderr: $0", err));
  ASSERT_EQ(boost::trim_copy(out), "1");
}

class PgWrapperSingleNodeLongTxnTest : public PgWrapperOneNodeClusterTest {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgWrapperOneNodeClusterTest::UpdateMiniClusterOptions(options);
    options->extra_tserver_flags.push_back("--txn_max_apply_batch_records=3");
    options->extra_tserver_flags.push_back("--apply_intents_task_injected_delay_ms=200");
  }
};

// Write a large transaction, give it a chance to start applying intents, but with a limited large
// transaction batch size and injected delay. Flush regular RocksDB of the tablet and then restart
// the tserver before the transaction has finished applying. Verify that bug #19359 does not happen:
// tablet bootstrap erroneously decides that the transaction is already fully applied, because its
// APPLYING record's opid is <= regular_flushed_op_id, and it cleans it up, resulting in loss of
// some of the inserted rows.
TEST_F(PgWrapperSingleNodeLongTxnTest, RestartMidApply) {
  ASSERT_OK(EnsureClientCreated());
  ASSERT_OK(LoggedWaitFor(
      [this]() {
        auto table_info_result = client_->GetYBTableInfo(
            client::YBTableName{YQLDatabase::YQL_DATABASE_UNKNOWN, "system", "transactions"});
        return table_info_result.ok();
      },
      MonoDelta::FromSeconds(15), "Waiting for transaction status table to be created", 100ms));

  const std::string kDbName = "mydb";
  {
    auto admin_conn = ASSERT_RESULT(ConnectToDB("postgres"));
    ASSERT_OK(admin_conn.ExecuteFormat("CREATE DATABASE $0", kDbName));
  }

  const std::string kTableName = "mytbl";
  constexpr int kNumRows = 1000;
  {
    auto conn = ASSERT_RESULT(ConnectToDB(kDbName));
    ASSERT_OK(conn.ExecuteFormat(
        "CREATE TABLE $0 (k INT PRIMARY KEY, v TEXT) SPLIT INTO 1 TABLETS",
        kTableName));
    LOG(INFO) << "Created table " << kTableName << " successfully";
    ASSERT_OK(conn.Execute("BEGIN TRANSACTION"));
    for (int i = 0; i < kNumRows; ++i) {
      ASSERT_OK(conn.ExecuteFormat(
          "INSERT INTO $0 (k, v) VALUES ($1, 'value_$1')", kTableName, i));
    }
    ASSERT_OK(conn.Execute("COMMIT"));

    // Give the APPLY record some time to be written, then do the flush.
    std::this_thread::sleep_for(5s);
    FlushRegularRocksDbInNamespace("mydb");

    LOG(INFO) << "Shutting down the tablet server";
  }
  pg_ts->Shutdown(SafeShutdown::kFalse);
  LOG(INFO) << "Starting the tablet server again";
  ASSERT_OK(pg_ts->Restart(/* start_cql_proxy= */ false));

  auto conn = ASSERT_RESULT(ConnectToDB(kDbName));
  auto count = ASSERT_RESULT(conn.FetchRow<PGUint64>("SELECT COUNT(*) FROM mytbl"));
  ASSERT_EQ(kNumRows, count);
}

class PgWrapperFlagsTest : public PgWrapperTest {
  void ValidateGucValue(
      const string& gflag_name, const string& expected_value, bool check_default_value) {
    ASSERT_TRUE(gflag_name.starts_with(kPgFlagPrefix))
        << "Flag " << gflag_name << " does not start with prefix " << kPgFlagPrefix;

    auto guc_name = gflag_name.substr(kPgFlagPrefix.size());
    boost::to_lower(guc_name);

    string normalized_expected_value = expected_value;
    if (boost::iequals(normalized_expected_value, "true")) {
      normalized_expected_value = "on";
    } else if (boost::iequals(normalized_expected_value, "false")) {
      normalized_expected_value = "off";
    }

    ASSERT_NO_FATALS(RunPsqlCommand(
        Format(
            "SELECT $0 FROM pg_settings WHERE LOWER(name)='$1'",
            check_default_value ? "boot_val" : "reset_val", guc_name),
        normalized_expected_value, true /* tuples_only */));
  }

 public:
  void ValidateDefaultGucValue(const string& gflag_name, const string& expected_value) {
    ValidateGucValue(gflag_name, expected_value, true /* check_default_value */);
  }

  void ValidateCurrentGucValue(const string& gflag_name, const string& expected_value) {
    ValidateGucValue(gflag_name, expected_value, false /* check_default_value */);
  }

  // Returns the lowercased names of all GUCs visible in pg_settings. Hidden GUCs
  // (those tagged GUC_NO_SHOW_ALL) are excluded from this view.
  Result<std::unordered_set<string>> GetVisibleGucNames() {
    auto conn = VERIFY_RESULT(ConnectToDB(/* dbname= */ ""));
    auto rows = VERIFY_RESULT(
        conn.FetchRows<std::string>("SELECT LOWER(name) FROM pg_settings"));
    return std::unordered_set<string>(rows.begin(), rows.end());
  }

  void ValidateGucIsRuntime(const string& guc_name, const bool runtime_expected) {
    // internal and postmaster context flags cannot be updated after process startup. See GucContext
    // in guc.h for more information
    const std::unordered_set<string> disallowed_context = {"internal", "postmaster"};

    const auto result = ASSERT_RESULT(RunPsqlCommand(
        Format("SELECT context FROM pg_settings WHERE LOWER(name)='$0'", guc_name),
        TuplesOnly::kTrue));

    const bool is_runtime = !disallowed_context.contains(result);
    EXPECT_EQ(is_runtime, runtime_expected)
        << "Pg guc variable '" << guc_name << "' is tagged as context '" << result << "' which "
        << (is_runtime ? "can" : "cannot") << " be modified at runtime, but its gFlag "
        << (runtime_expected ? "has" : "does not have") << " a runtime tag";
  }

  Status SetFlagOnAllTServers(const string& flag, const string& value) {
    for (size_t i = 0; i < cluster_->num_tablet_servers(); i++) {
      auto proxy = cluster_->GetTServerProxy<server::GenericServiceProxy>(i);

      rpc::RpcController controller;
      controller.set_timeout(MonoDelta::FromSeconds(30));
      server::SetFlagRequestPB req;
      server::SetFlagResponsePB resp;
      req.set_flag(flag);
      req.set_value(value);
      req.set_force(false);
      RETURN_NOT_OK_PREPEND(proxy.SetFlag(req, &resp, &controller), "rpc failed");
      if (resp.result() != server::SetFlagResponsePB::SUCCESS) {
        return STATUS(RemoteError, "failed to set flag", resp.ShortDebugString());
      }
    }
    return Status::OK();
  }

  Result<server::ValidateFlagValueResponsePB> ValidateFlagOnTServer(
      size_t ts_idx, const std::map<string, string>& flags) {
    auto proxy = cluster_->GetTServerProxy<server::GenericServiceProxy>(ts_idx);

    rpc::RpcController controller;
    controller.set_timeout(MonoDelta::FromSeconds(30));
    server::ValidateFlagValueRequestPB req;
    server::ValidateFlagValueResponsePB resp;
    for (const auto& [name, value] : flags) {
      auto* flag_pb = req.add_flags();
      flag_pb->set_name(name);
      flag_pb->set_value(value);
    }
    RETURN_NOT_OK_PREPEND(proxy.ValidateFlagValue(req, &resp, &controller), "rpc failed");
    return resp;
  }

  Result<server::ValidateFlagValueResponsePB> ValidateFlagsOnTServer(
      size_t ts_idx, const std::vector<std::pair<string, string>>& flags,
      const std::vector<string>& deleted_flags = {}) {
    auto proxy = cluster_->GetTServerProxy<server::GenericServiceProxy>(ts_idx);

    rpc::RpcController controller;
    controller.set_timeout(MonoDelta::FromSeconds(30));
    server::ValidateFlagValueRequestPB req;
    server::ValidateFlagValueResponsePB resp;
    for (const auto& [name, value] : flags) {
      auto* flag_pb = req.add_flags();
      flag_pb->set_name(name);
      flag_pb->set_value(value);
    }
    for (const auto& name : deleted_flags) {
      auto* flag_pb = req.add_flags();
      flag_pb->set_name(name);
      flag_pb->set_value("");
      flag_pb->set_deleted(true);
    }
    RETURN_NOT_OK_PREPEND(proxy.ValidateFlagValue(req, &resp, &controller), "rpc failed");
    return resp;
  }

  // Legacy single-flag validation via the flag_name/flag_value fields.
  // Invalid values should return an RPC-level failure (not errors in the response map).
  Status ValidateFlagLegacyOnTServer(
      size_t ts_idx, const string& flag_name, const string& flag_value) {
    auto proxy = cluster_->GetTServerProxy<server::GenericServiceProxy>(ts_idx);

    rpc::RpcController controller;
    controller.set_timeout(MonoDelta::FromSeconds(30));
    server::ValidateFlagValueRequestPB req;
    server::ValidateFlagValueResponsePB resp;
    req.set_flag_name(flag_name);
    req.set_flag_value(flag_value);
    return proxy.ValidateFlagValue(req, &resp, &controller);
  }
};

class PgWrapperConfValidationTest : public PgWrapperFlagsTest {};

class PgWrapperConfValidationOverrideTest : public PgWrapperConfValidationTest {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgWrapperConfValidationTest::UpdateMiniClusterOptions(options);
    options->extra_tserver_flags.emplace_back("--ysql_max_connections=150");
    // A setting that only takes effect at startup, and that initdb leaves commented out. A new
    // ysql_pg_conf_csv value without it therefore removes it from the conf file.
    options->extra_tserver_flags.emplace_back("--ysql_pg_conf_csv=max_wal_senders=12");
  }
};

// Verify the gFlag defaults match the guc defaults for PG gFlags.
TEST_F(PgWrapperFlagsTest, VerifyGFlagDefaults) {
  vector<CommandLineFlagInfo> flags;
  GetAllFlags(&flags);

  // Cache pg_settings names so we can verify hidden flags are not discoverable
  // without spawning a psql process per flag.
  const auto visible_guc_names = ASSERT_RESULT(GetVisibleGucNames());

  for (const CommandLineFlagInfo& flag : flags) {
    std::unordered_set<FlagTag> tags;
    GetFlagTags(flag.name, &tags);
    if (!tags.contains(FlagTag::kPg)) {
      continue;
    }
    // Hidden gFlags use GUC_NO_SHOW_ALL on the corresponding GUC, which excludes them from
    // pg_settings. Verify each hidden flag is not discoverable, then skip the boot_val
    // comparison since boot_val cannot be read for GUCs with GUC_NO_SHOW_ALL.
    if (tags.contains(FlagTag::kHidden)) {
      const auto guc_name = flag.name.substr(kPgFlagPrefix.size());
      EXPECT_FALSE(visible_guc_names.contains(guc_name))
          << "Hidden flag " << flag.name << " has a discoverable GUC '" << guc_name
          << "' in pg_settings; the GUC definition is missing GUC_NO_SHOW_ALL.";
      continue;
    }

    auto expected_val = flag.default_value;

    if (tags.contains(FlagTag::kAuto)) {
      auto* desc = GetAutoFlagDescription(flag.name);
      CHECK_NOTNULL(desc);
      expected_val = desc->target_val;
    }

    // Its ok for empty string and 0 to not match guc defaults. Certain GUC parameters like
    // max_connections and timezone are assigned at runtime, so we use these as undefined values
    // instead of using an incorrect one.
    if (expected_val.empty() || expected_val == "0") {
      continue;
    }

    ASSERT_NO_FATALS(ValidateDefaultGucValue(flag.name, expected_val));
  }
}

TEST_F(PgWrapperFlagsTest, YB_DISABLE_TEST_IN_TSAN(VerifyGFlagRuntimeTag)) {
  vector<CommandLineFlagInfo> flags;
  GetAllFlags(&flags);

  for (const CommandLineFlagInfo& flag : flags) {
    std::unordered_set<FlagTag> tags;
    GetFlagTags(flag.name, &tags);
    if (!tags.contains(FlagTag::kPg)) {
      continue;
    }
    // Hidden gFlags use GUC_NO_SHOW_ALL on the corresponding GUC, which excludes them from
    // pg_settings, so ValidateGucIsRuntime cannot read context.
    if (tags.contains(FlagTag::kHidden)) {
      continue;
    }

    ASSERT_TRUE(flag.name.starts_with(kPgFlagPrefix))
        << "Flag " << flag.name << " does not start with prefix " << kPgFlagPrefix;

    auto guc_name = flag.name.substr(kPgFlagPrefix.size());
    boost::to_lower(guc_name);

    ValidateGucIsRuntime(guc_name, tags.contains(FlagTag::kRuntime));
  }

  // Verify runtime flag is actually updated
  ASSERT_NO_FATALS(ValidateCurrentGucValue("ysql_log_min_duration_statement", "-1"));
  ASSERT_OK(SetFlagOnAllTServers("ysql_log_min_duration_statement", "47"));
  ASSERT_NO_FATALS(ValidateCurrentGucValue("ysql_log_min_duration_statement", "47"));

  ASSERT_NO_FATALS(ValidateCurrentGucValue("ysql_yb_enable_pg_locks", "true"));
  ASSERT_OK(SetFlagOnAllTServers("ysql_yb_enable_pg_locks", "false"));
  ASSERT_NO_FATALS(ValidateCurrentGucValue("ysql_yb_enable_pg_locks", "false"));

  ASSERT_NO_FATALS(ValidateCurrentGucValue("ysql_yb_locks_min_txn_age", "1000"));
  ASSERT_OK(SetFlagOnAllTServers("ysql_yb_locks_min_txn_age", "500"));
  ASSERT_NO_FATALS(ValidateCurrentGucValue("ysql_yb_locks_min_txn_age", "500"));

  ASSERT_NO_FATALS(ValidateCurrentGucValue("ysql_yb_locks_max_transactions", "16"));
  ASSERT_OK(SetFlagOnAllTServers("ysql_yb_locks_max_transactions", "32"));
  ASSERT_NO_FATALS(ValidateCurrentGucValue("ysql_yb_locks_max_transactions", "32"));

  ASSERT_NO_FATALS(ValidateCurrentGucValue("ysql_yb_locks_txn_locks_per_tablet", "200"));
  ASSERT_OK(SetFlagOnAllTServers("ysql_yb_locks_txn_locks_per_tablet", "500"));
  ASSERT_NO_FATALS(ValidateCurrentGucValue("ysql_yb_locks_txn_locks_per_tablet", "500"));

  ASSERT_NO_FATALS(ValidateCurrentGucValue("ysql_yb_enable_replication_commands", "true"));
  ASSERT_NO_FATALS(ValidateCurrentGucValue("ysql_yb_enable_replica_identity", "true"));
  ASSERT_OK(SetFlagOnAllTServers("ysql_yb_enable_replication_commands", "false"));
  ASSERT_OK(SetFlagOnAllTServers("ysql_yb_enable_replica_identity", "false"));
  ASSERT_NO_FATALS(ValidateCurrentGucValue("ysql_yb_enable_replication_commands", "false"));
  ASSERT_NO_FATALS(ValidateCurrentGucValue("ysql_yb_enable_replica_identity", "false"));

  ASSERT_NO_FATALS(ValidateCurrentGucValue("ysql_yb_log_heap_snapshot_on_exit_threshold", "-1"));
  ASSERT_OK(SetFlagOnAllTServers("ysql_yb_log_heap_snapshot_on_exit_threshold", "100"));
  ASSERT_NO_FATALS(ValidateCurrentGucValue("ysql_yb_log_heap_snapshot_on_exit_threshold", "100"));

  // Verify changing non-runtime flag fails
  ASSERT_NOK(SetFlagOnAllTServers("max_connections", "47"));
  ASSERT_NOK(SetFlagOnAllTServers("ysql_conn_mgr_sequence_support_mode", "session"));
}

class PgWrapperOverrideFlagsTest : public PgWrapperFlagsTest {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgWrapperFlagsTest::UpdateMiniClusterOptions(options);
    options->extra_tserver_flags.emplace_back("--ysql_max_connections=42");
    options->extra_tserver_flags.emplace_back("--ysql_log_min_duration_statement=13");
    options->extra_tserver_flags.emplace_back("--ysql_yb_enable_expression_pushdown=false");
    options->extra_tserver_flags.emplace_back("--ysql_yb_enable_pg_locks=false");
    options->extra_tserver_flags.emplace_back("--ysql_yb_locks_min_txn_age=100");
    options->extra_tserver_flags.emplace_back("--ysql_yb_locks_max_transactions=3");
    options->extra_tserver_flags.emplace_back("--ysql_yb_locks_txn_locks_per_tablet=1000");
    options->extra_tserver_flags.emplace_back("--ysql_yb_enable_replication_commands=true");
    options->extra_tserver_flags.emplace_back("--ysql_yb_enable_replica_identity=true");
    options->extra_tserver_flags.emplace_back("--ysql_yb_enable_docdb_vector_type=false");
    options->extra_tserver_flags.emplace_back(
        "--ysql_default_transaction_isolation=read committed");
    options->extra_tserver_flags.emplace_back("--ysql_datestyle=ISO, YMD");
  }
};

TEST_F_EX(
    PgWrapperFlagsTest, TestGFlagOverrides, PgWrapperOverrideFlagsTest) {
  ASSERT_NO_FATALS(ValidateCurrentGucValue("ysql_max_connections", "42"));
  ASSERT_NO_FATALS(ValidateCurrentGucValue("ysql_log_min_duration_statement", "13"));
  ASSERT_NO_FATALS(ValidateCurrentGucValue("ysql_yb_enable_expression_pushdown", "false"));
  ASSERT_NO_FATALS(ValidateCurrentGucValue("ysql_yb_enable_pg_locks", "false"));
  ASSERT_NO_FATALS(ValidateCurrentGucValue("ysql_yb_locks_min_txn_age", "100"));
  ASSERT_NO_FATALS(ValidateCurrentGucValue("ysql_yb_locks_max_transactions", "3"));
  ASSERT_NO_FATALS(ValidateCurrentGucValue("ysql_yb_locks_txn_locks_per_tablet", "1000"));
  ASSERT_NO_FATALS(ValidateCurrentGucValue("ysql_yb_enable_replication_commands", "true"));
  ASSERT_NO_FATALS(ValidateCurrentGucValue("ysql_yb_enable_replica_identity", "true"));
  ASSERT_NO_FATALS(ValidateCurrentGucValue("ysql_yb_enable_docdb_vector_type", "false"));
  ASSERT_NO_FATALS(ValidateCurrentGucValue("ysql_datestyle", "ISO, YMD"));
  ASSERT_NO_FATALS(ValidateCurrentGucValue("ysql_default_transaction_isolation", "read committed"));
}

// Special test for max_connections to test the case where we have
// (a) initdb set value
// (b) NO ysql_max_connections overriding it
// (c) User gflag setting it via ysql_pg_conf_csv
TEST_F_EX(PgWrapperFlagsTest, ValidateMaxConnectionsFromInitdb, PgWrapperConfValidationTest) {
  auto conn = ASSERT_RESULT(ConnectToDB("yugabyte"));
  auto running = ASSERT_RESULT(
      conn.FetchRow<int32_t>("SELECT current_setting('max_connections')::int"));

  // Changing an unrelated gflag regenerates the file and must validate.
  auto resp = ASSERT_RESULT(
      ValidateFlagOnTServer(0, {{"ysql_pg_conf_csv", "log_min_messages=warning"}}));
  ASSERT_EQ(resp.errors_size(), 0) << resp.ShortDebugString();

  // Changing max_connections is accepted: the file is checked as a restart would apply it.
  resp = ASSERT_RESULT(ValidateFlagOnTServer(
      0, {{"ysql_pg_conf_csv", Format("max_connections=$0", running + 1)}}));
  ASSERT_EQ(resp.errors_size(), 0) << resp.ShortDebugString();
}

class PgWrapperAutoFlagsTest : public PgWrapperFlagsTest {
 public:
  void CheckAutoFlagValues(bool expect_target_value) {
    auto auto_flags = GetAllAutoFlagsDescription();

    for (const auto& flag : auto_flags) {
      std::unordered_set<FlagTag> tags;
      GetFlagTags(flag->name, &tags);
      if (!tags.contains(FlagTag::kPg)) {
        continue;
      }

      auto expected_val = flag->target_val;
      if (!expect_target_value) {
        expected_val = flag->initial_val;
      }

      ValidateCurrentGucValue(flag->name, expected_val);
    }
  }
};

TEST_F_EX(
    PgWrapperFlagsTest, TestAutoFlagOnNewCluster, PgWrapperAutoFlagsTest) {
  // New clusters should start with Target value
  ASSERT_NO_FATALS(ValidateCurrentGucValue("ysql_yb_enable_expression_pushdown", "true"));
  ASSERT_NO_FATALS(ValidateCurrentGucValue("ysql_yb_enable_pg_locks", "true"));
  ASSERT_NO_FATALS(ValidateCurrentGucValue("ysql_yb_enable_docdb_vector_type", "true"));

  ASSERT_NO_FATALS(CheckAutoFlagValues(true /* expect_target_value */));
}

class PgWrapperAutoFlagsDisabledTest : public PgWrapperAutoFlagsTest {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgWrapperFlagsTest::UpdateMiniClusterOptions(options);
    options->extra_master_flags.emplace_back("--disable_auto_flags_management");
  }
};

TEST_F_EX(
    PgWrapperFlagsTest, TestAutoFlagOnOldCluster,
    PgWrapperAutoFlagsDisabledTest) {
  // Old clusters that have upgraded to new version should have Initial value
  ASSERT_NO_FATALS(ValidateCurrentGucValue("ysql_yb_enable_expression_pushdown", "false"));
  ASSERT_NO_FATALS(ValidateCurrentGucValue("ysql_yb_enable_pg_locks", "false"));
  ASSERT_NO_FATALS(ValidateCurrentGucValue("ysql_yb_enable_docdb_vector_type", "false"));

  ASSERT_NO_FATALS(CheckAutoFlagValues(false /* expect_target_value */));
}

TEST_F(PgWrapperFlagsTest, RuntimeUpdateHbaAndIdent) {
  ASSERT_OK(SetFlagOnAllTServers(
      "ysql_hba_conf_csv", "host all all all trust, host all all 127.99.88.77/32 trust"));
  ASSERT_OK(SetFlagOnAllTServers("ysql_ident_conf_csv", "map_x user_foo yb_user_bar"));

  auto conn = ASSERT_RESULT(ConnectToDB(std::string()));

  auto hba_rules = ASSERT_RESULT(conn.FetchRow<std::string>(
      "SELECT auth_method FROM pg_hba_file_rules WHERE address='127.99.88.77'"));
  ASSERT_EQ(hba_rules, "trust");

  // Update the flag again and verify the old rule is deleted.
  ASSERT_OK(SetFlagOnAllTServers(
      "ysql_hba_conf_csv", "host all all all trust, host all all 127.11.22.33/32 trust"));
  auto row_count = ASSERT_RESULT(conn.FetchRow<PGUint64>(
      "SELECT COUNT(*) FROM pg_hba_file_rules WHERE address='127.11.22.33'"));
  ASSERT_EQ(row_count, 1);
  row_count = ASSERT_RESULT(conn.FetchRow<PGUint64>(
      "SELECT COUNT(*) FROM pg_hba_file_rules WHERE address='127.99.88.77'"));
  ASSERT_EQ(row_count, 0);

  auto ident_mappings = ASSERT_RESULT(
      conn.FetchRow<std::string>("SELECT pg_username FROM pg_ident_file_mappings WHERE "
                                 "map_name='map_x' AND sys_name='user_foo'"));
  ASSERT_EQ(ident_mappings, "yb_user_bar");

  // Update the flag again and verify the old rule is deleted.
  ASSERT_OK(SetFlagOnAllTServers("ysql_ident_conf_csv", "map_a user_a yb_user_b"));
  row_count = ASSERT_RESULT(conn.FetchRow<PGUint64>(
      "SELECT COUNT(*) FROM pg_ident_file_mappings WHERE sys_name='user_a'"));
  ASSERT_EQ(row_count, 1);
  row_count = ASSERT_RESULT(conn.FetchRow<PGUint64>(
      "SELECT COUNT(*) FROM pg_ident_file_mappings WHERE sys_name='user_foo'"));
  ASSERT_EQ(row_count, 0);
}

class ValidateYsqlPgConfCsvTest : public YBTest {};

TEST_F_EX(PgWrapperFlagsTest, ValidateYsqlPgConfCsv, ValidateYsqlPgConfCsvTest) {
  // Valid values
  ASSERT_OK(SET_FLAG(ysql_pg_conf_csv, ""));
  ASSERT_OK(SET_FLAG(ysql_pg_conf_csv, "a=1"));
  ASSERT_OK(SET_FLAG(ysql_pg_conf_csv, "a =1 ,b 2"));
  ASSERT_OK(SET_FLAG(ysql_pg_conf_csv, "a=1, b= 'String with spaces' "));
  ASSERT_OK(SET_FLAG(ysql_pg_conf_csv, R"(a=1,b='Special \'String''')"));
  ASSERT_OK(SET_FLAG(ysql_pg_conf_csv, "a=1, # Comment out the bad pattern b='This won't work'"));
  ASSERT_OK(SET_FLAG(ysql_pg_conf_csv, "a=1,b='String # with a comment'"));
  ASSERT_OK(SET_FLAG(ysql_pg_conf_csv, "a=1,b'String with \\n string'"));

  // Invalid values
  ASSERT_NOK(SET_FLAG(ysql_pg_conf_csv, R"(1, "two)"));
  ASSERT_NOK(SET_FLAG(ysql_pg_conf_csv, R"(1, "two")"));
  ASSERT_NOK(SET_FLAG(ysql_pg_conf_csv, R"(1,two "2")"));
  ASSERT_NOK(SET_FLAG(ysql_pg_conf_csv, R"(1,"tw"o")"));
  ASSERT_NOK(SET_FLAG(ysql_pg_conf_csv, "a=1,b='String with a \n char'"));
}

TEST_F_EX(PgWrapperTest, ValidateConfViaSql, PgWrapperConfValidationOverrideTest) {
  auto conn = ASSERT_RESULT(ConnectToDB("yugabyte"));
  auto tmp_dir = GetTestDataDirectory();
  using OptStr = std::optional<std::string>;

  int file_counter = 0;
  auto write_tmp_file = [&](const string& content) {
    auto path = JoinPathSegments(tmp_dir, Format("test_conf_$0.conf", file_counter++));
    CHECK_OK(WriteStringToFile(Env::Default(), content + "\n", path));
    return path;
  };

  auto check_error = [](const OptStr& actual, const string& expected, const string& label,
                        const string& content) {
    if (expected.empty()) {
      ASSERT_FALSE(actual.has_value()) << label << " expected success but got: " << *actual;
    } else {
      ASSERT_TRUE(actual.has_value()) << label << " expected error matching: " << expected;
      LOG(INFO) << label << " got error [" << *actual << "] for content [" << content << "]";
      ASSERT_TRUE(std::regex_search(*actual, std::regex(expected, std::regex::icase)))
          << label << " error [" << *actual << "] did not match pattern [" << expected << "]";
    }
  };

  auto verify = [&](const string& hba, const string& guc, const string& ident,
                    const string& hba_err_expected, const string& guc_err_expected,
                    const string& ident_err_expected) {
    auto hba_arg = hba.empty() ? "NULL" : Format("'$0'", write_tmp_file(hba));
    auto guc_arg = guc.empty() ? "NULL" : Format("'$0'", write_tmp_file(guc));
    auto ident_arg = ident.empty() ? "NULL" : Format("'$0'", write_tmp_file(ident));

    auto start = MonoTime::Now();
    auto [hba_err, guc_err, ident_err] =
        ASSERT_RESULT((conn.FetchRow<OptStr, OptStr, OptStr>(Format(
            "SELECT * FROM yb_pg_validate_conf_file($0, $1, $2)", hba_arg, guc_arg, ident_arg))));
    LOG(INFO) << "SQL validation took " << (MonoTime::Now() - start).ToMicroseconds() << " us";

    check_error(hba_err, hba_err_expected, "HBA", hba);
    check_error(guc_err, guc_err_expected, "GUC", guc);
    check_error(ident_err, ident_err_expected, "Ident", ident);
  };

  RunConfValidationCases(verify);

  // File-only test: comma in address is parsed differently when CSV-delimited.
  verify(
      "host all all 1.2.3.4,5.6.7.8 trust", "", "",
      "multiple values specified for host address.*specify one address", "", "");

  verify("", "= bad_syntax\n= also_bad", "", "", "syntax error[\\s\\S]*syntax error", "");

  // conf includes a non existent file
  verify("", "include '/nonexistent/nowhere.conf'", "", "", "could not open file", "");

  // A parameter listed more than once takes its last value, so only that entry is validated.
  // ysql_pg.conf is generated this way: gflag-derived settings are appended after everything
  // initdb wrote, and supersede them.
  verify("", "work_mem = '4MB'\nwork_mem = 'not_a_number'", "", "", "invalid value.*work_mem", "");
}

TEST_F_EX(
    PgWrapperFlagsTest, ValidateConfViaGflagValidation,
    PgWrapperConfValidationOverrideTest) {
  auto conn = ASSERT_RESULT(ConnectToDB("yugabyte"));

  auto check_flag_error = [](const server::ValidateFlagValueResponsePB& resp,
                             const string& flag_name, const string& content,
                             const string& expected_error) {
    if (expected_error.empty()) {
      ASSERT_FALSE(resp.errors().count(flag_name))
          << flag_name << " expected success but got: " << resp.errors().at(flag_name);
    } else {
      ASSERT_TRUE(resp.errors().count(flag_name))
          << "Expected error for " << flag_name << " matching: " << expected_error;
      const auto& actual = resp.errors().at(flag_name);
      LOG(INFO) << flag_name << " got error [" << actual << "] for content [" << content << "]";
      ASSERT_TRUE(std::regex_search(actual, std::regex(expected_error, std::regex::icase)))
          << flag_name << " error [" << actual << "] did not match pattern [" << expected_error
          << "]";
    }
  };

  auto verify = [&](const string& hba, const string& guc, const string& ident,
                    const string& hba_err, const string& guc_err, const string& ident_err) {
    std::map<string, string> flags;
    if (!hba.empty()) flags["ysql_hba_conf_csv"] = hba;
    if (!guc.empty()) flags["ysql_pg_conf_csv"] = guc;
    if (!ident.empty()) flags["ysql_ident_conf_csv"] = ident;
    ASSERT_FALSE(flags.empty());

    auto start = MonoTime::Now();
    auto resp = ASSERT_RESULT(ValidateFlagOnTServer(0, flags));
    LOG(INFO) << "Gflag validation took " << (MonoTime::Now() - start).ToMilliseconds() << " ms";

    if (!hba.empty()) check_flag_error(resp, "ysql_hba_conf_csv", hba, hba_err);
    if (!guc.empty()) check_flag_error(resp, "ysql_pg_conf_csv", guc, guc_err);
    if (!ident.empty()) check_flag_error(resp, "ysql_ident_conf_csv", ident, ident_err);
  };

  // No ysql_pg_conf_csv value below contains max_wal_senders, so each one removes it. That has to
  // validate, and it must not hide the error of an invalid entry.
  ASSERT_EQ(
      ASSERT_RESULT(conn.FetchRow<int32_t>("SELECT current_setting('max_wal_senders')::int")), 12);
  RunConfValidationCases(verify);

  ASSERT_NO_FATALS(ValidateCurrentGucValue("ysql_max_connections", "150"));
  auto resp = ASSERT_RESULT(
      ValidateFlagOnTServer(0, {{"ysql_pg_conf_csv", "log_min_messages=warning"}}));
  ASSERT_EQ(resp.errors_size(), 0) << resp.ShortDebugString();

  // Writing max_connections changes nothing, because the gflag entry is appended after it
  // but let's test it anyway.
  resp = ASSERT_RESULT(ValidateFlagOnTServer(0, {{"ysql_pg_conf_csv", "max_connections=151"}}));
  ASSERT_EQ(resp.errors_size(), 0) << resp.ShortDebugString();

  // shared_buffers is written by initdb and only takes effect at startup, like max_connections,
  // but has no gflag, so a value written through ysql_pg_conf_csv is the one that survives and is
  // really being changed. It validates because the file is checked as a restart would apply it.
  auto blocks = ASSERT_RESULT(conn.FetchRow<int64_t>(
      "SELECT setting::bigint FROM pg_settings WHERE name = 'shared_buffers'"));
  resp = ASSERT_RESULT(ValidateFlagOnTServer(
      0, {{"ysql_pg_conf_csv", Format("shared_buffers=$0", blocks * 2)}}));
  ASSERT_EQ(resp.errors_size(), 0) << resp.ShortDebugString();

  // superuser_reserved_connections also only takes effect at startup, but nothing writes it to
  // the conf file, so the file introduces it instead of superseding an earlier entry.
  auto reserved = ASSERT_RESULT(
      conn.FetchRow<int32_t>("SELECT current_setting('superuser_reserved_connections')::int"));
  resp = ASSERT_RESULT(ValidateFlagOnTServer(
      0, {{"ysql_pg_conf_csv", Format("superuser_reserved_connections=$0", reserved + 1)}}));
  ASSERT_EQ(resp.errors_size(), 0) << resp.ShortDebugString();

  // Legacy single-flag path: invalid value should produce an RPC-level failure,
  // not an entry in the response errors map (backward compatibility with YBA).
  ASSERT_OK(ValidateFlagLegacyOnTServer(0, "vmodule", "foo=1"));
  ASSERT_NOK(ValidateFlagLegacyOnTServer(0, "vmodule", "foo="));
}

// PostgreSQL checks the gflags that map to one of its settings, at the values that they would have
// after a restart with the update.
TEST_F_EX(PgWrapperFlagsTest, ValidatePgGflags, PgWrapperConfValidationOverrideTest) {
  using Flags = std::vector<std::pair<string, string>>;
  auto expect_ok = [&](const Flags& flags) {
    auto resp = ASSERT_RESULT(ValidateFlagsOnTServer(0, flags));
    ASSERT_EQ(resp.errors_size(), 0) << resp.ShortDebugString();
  };
  auto expect_err = [&](const Flags& flags, const string& flag_name, const string& error) {
    auto resp = ASSERT_RESULT(ValidateFlagsOnTServer(0, flags));
    ASSERT_EQ(resp.errors_size(), 1) << resp.ShortDebugString();
    ASSERT_TRUE(resp.errors().count(flag_name)) << resp.ShortDebugString();
    ASSERT_STR_CONTAINS(resp.errors().at(flag_name), error);
  };

  ASSERT_NO_FATALS(expect_ok({{"ysql_log_min_messages", "error"}}));
  ASSERT_NO_FATALS(expect_err(
      {{"ysql_log_min_messages", "foo"}}, "ysql_log_min_messages", "log_min_messages"));
  ASSERT_NO_FATALS(expect_err(
      {{"ysql_log_min_messages", "foo"}, {"ysql_hba_conf_csv", "local all all trust"}},
      "ysql_log_min_messages", "log_min_messages"));
  ASSERT_NOK(ValidateFlagLegacyOnTServer(0, "ysql_log_min_messages", "foo"));

  // A value that the gflag validator refuses is reported once, and not again by PostgreSQL.
  ASSERT_NO_FATALS(expect_err(
      {{"ysql_yb_enable_cbo", "foo"}, {"ysql_pg_conf_csv", "work_mem=8MB"}},
      "ysql_yb_enable_cbo", "foo"));

  // Setting every flag to its default explicitly is valid. The exceptions are flags whose default
  // stands for a value that PostgreSQL computes.
  Flags defaults;
  vector<CommandLineFlagInfo> flag_infos;
  GetAllFlags(&flag_infos);
  for (const auto& flag : flag_infos) {
    std::unordered_set<FlagTag> tags;
    GetFlagTags(flag.name, &tags);
    if (tags.contains(FlagTag::kPg) && !flag.default_value.empty() &&
        flag.name != "ysql_max_connections") {
      defaults.emplace_back(flag.name, flag.default_value);
    }
  }
  ASSERT_GT(defaults.size(), 50);
  ASSERT_NO_FATALS(expect_ok(defaults));

  // The default of ysql_max_connections is 0, which only means "not set" if the flag is not set.
  // PostgreSQL does not start with an explicit 0.
  ASSERT_NO_FATALS(ValidateCurrentGucValue("ysql_max_connections", "150"));
  ASSERT_NO_FATALS(expect_ok({{"ysql_max_connections", "200"}}));
  ASSERT_NO_FATALS(
      expect_err({{"ysql_max_connections", "0"}}, "ysql_max_connections", "max_connections"));

  // PostgreSQL ignores a bad value on a reload, so it can be running. An update that corrects it
  // has to validate.
  ASSERT_OK(SetFlagOnAllTServers("ysql_log_min_messages", "foo"));
  ASSERT_NO_FATALS(expect_err(
      {{"ysql_pg_conf_csv", "work_mem=8MB"}}, "ysql_pg_conf_csv", "log_min_messages"));
  ASSERT_NO_FATALS(
      expect_ok({{"ysql_pg_conf_csv", "work_mem=8MB"}, {"ysql_log_min_messages", "warning"}}));
}

// A gflag that the update deletes is validated at its default, whatever value it is running with.
TEST_F_EX(PgWrapperFlagsTest, ValidateDeletedGflags, PgWrapperConfValidationOverrideTest) {
  using Flags = std::vector<std::pair<string, string>>;
  auto expect_ok = [&](const Flags& flags, const std::vector<string>& deleted_flags) {
    auto resp = ASSERT_RESULT(ValidateFlagsOnTServer(0, flags, deleted_flags));
    ASSERT_EQ(resp.errors_size(), 0) << resp.ShortDebugString();
  };
  auto expect_err = [&](const Flags& flags, const string& flag_name, const string& error) {
    auto resp = ASSERT_RESULT(ValidateFlagsOnTServer(0, flags));
    ASSERT_EQ(resp.errors_size(), 1) << resp.ShortDebugString();
    ASSERT_TRUE(resp.errors().count(flag_name)) << resp.ShortDebugString();
    ASSERT_STR_CONTAINS(resp.errors().at(flag_name), error);
  };

  // The default of ysql_max_connections is 0, which PostgreSQL refuses if it is set explicitly.
  ASSERT_NO_FATALS(ValidateCurrentGucValue("ysql_max_connections", "150"));
  ASSERT_NO_FATALS(expect_ok({}, {"ysql_max_connections"}));

  // Deleting a gflag corrects a bad running value.
  ASSERT_OK(SetFlagOnAllTServers("ysql_log_min_messages", "foo"));
  ASSERT_NO_FATALS(expect_err(
      {{"ysql_pg_conf_csv", "work_mem=8MB"}}, "ysql_pg_conf_csv", "log_min_messages"));
  ASSERT_NO_FATALS(expect_ok({{"ysql_pg_conf_csv", "work_mem=8MB"}}, {"ysql_log_min_messages"}));
  ASSERT_OK(SetFlagOnAllTServers("ysql_log_min_messages", "warning"));

  ASSERT_OK(SetFlagOnAllTServers("ysql_pg_conf_csv", "work_mem=foo"));
  ASSERT_NO_FATALS(expect_err(
      {{"ysql_log_min_messages", "error"}}, "ysql_log_min_messages", "work_mem"));
  ASSERT_NO_FATALS(expect_ok({{"ysql_log_min_messages", "error"}}, {"ysql_pg_conf_csv"}));
  ASSERT_OK(SetFlagOnAllTServers("ysql_pg_conf_csv", ""));

  // A preview flag can leave the allow list if the same update deletes it.
  constexpr auto kPreviewFlag = "ysql_yb_cdcsdk_allow_dml_without_pk";
  ASSERT_OK(SetFlagOnAllTServers("allowed_preview_flags_csv", kPreviewFlag));
  ASSERT_OK(SetFlagOnAllTServers(kPreviewFlag, "true"));
  ASSERT_NO_FATALS(expect_err(
      {{"allowed_preview_flags_csv", ""}}, "allowed_preview_flags_csv", kPreviewFlag));
  ASSERT_NO_FATALS(expect_ok({{"allowed_preview_flags_csv", ""}}, {kPreviewFlag}));

  // A deleted flag that the server does not have needs no validation.
  ASSERT_NO_FATALS(expect_ok({}, {"no_such_flag"}));
}

// The DDL mode flags depend on each other both ways, so no single-flag write can move them out of
// their starting state: SetFlag's force only bypasses the non-runtime-safe check, not the
// cross-flag validators. Start the cluster in the legacy mode instead, so the test sees the same
// all-false starting point in every build type.
class PgWrapperCoDependentFlagsTest : public PgWrapperFlagsTest {
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgWrapperFlagsTest::UpdateMiniClusterOptions(options);
    ToggleDDLMode(options->extra_master_flags, /* use_legacy = */ true);
    ToggleDDLMode(options->extra_tserver_flags, /* use_legacy = */ true);
  }
};

TEST_F(PgWrapperCoDependentFlagsTest, ValidateCoDependentFlags) {
  auto ts = cluster_->tablet_server(0);
  auto expect_ok = [&](const std::vector<std::pair<string, string>>& flags) {
    auto resp = ASSERT_RESULT(ValidateFlagsOnTServer(0, flags));
    ASSERT_EQ(resp.errors_size(), 0) << resp.ShortDebugString();
  };
  auto expect_err = [&](const std::vector<std::pair<string, string>>& flags,
                        const string& flag_name) {
    auto resp = ASSERT_RESULT(ValidateFlagsOnTServer(0, flags));
    ASSERT_TRUE(resp.errors().count(flag_name))
        << "Expected error for " << flag_name << ": " << resp.ShortDebugString();
  };

  // FLAG_REQUIRES_FLAG_VALIDATOR / FLAG_REQUIRED_BY_FLAG_VALIDATOR.
  ASSERT_NO_FATALS(expect_err(
      {{"enable_object_locking_for_table_locks", "true"}},
      "enable_object_locking_for_table_locks"));
  // Object locking requires transactional DDL, so the two have to move together, in any order.
  ASSERT_NO_FATALS(expect_ok({
      {"enable_object_locking_for_table_locks", "true"},
      {"ysql_yb_ddl_transaction_block_enabled", "true"},
      {"ysql_enable_concurrent_ddl", "true"},
  }));
  ASSERT_NO_FATALS(expect_ok({
      {"ysql_yb_ddl_transaction_block_enabled", "true"},
      {"ysql_enable_concurrent_ddl", "true"},
      {"enable_object_locking_for_table_locks", "true"},
  }));
  // Object locking with concurrent DDL off runs DDLs in a database one at a time.
  ASSERT_NO_FATALS(expect_ok({
      {"enable_object_locking_for_table_locks", "true"},
      {"ysql_yb_ddl_transaction_block_enabled", "true"},
      {"ysql_enable_concurrent_ddl", "false"},
  }));
  ASSERT_EQ(ASSERT_RESULT(ts->GetFlag("enable_object_locking_for_table_locks")), "false");
  ASSERT_EQ(ASSERT_RESULT(ts->GetFlag("ysql_yb_ddl_transaction_block_enabled")), "false");

  // FLAG_REQUIRES_NONZERO_FLAG_VALIDATOR / FLAG_REQUIRED_NONZERO_BY_FLAG_VALIDATOR
  ASSERT_OK(cluster_->SetFlag(ts, "refresh_waiter_timeout_ms", "0"));
  ASSERT_NO_FATALS(expect_err(
      {{"enable_object_locking_for_table_locks", "true"},
       {"ysql_yb_ddl_transaction_block_enabled", "true"},
       {"ysql_enable_concurrent_ddl", "true"}},
      "enable_object_locking_for_table_locks"));
  ASSERT_NO_FATALS(expect_ok({
      {"enable_object_locking_for_table_locks", "true"},
      {"ysql_yb_ddl_transaction_block_enabled", "true"},
      {"ysql_enable_concurrent_ddl", "true"},
      {"refresh_waiter_timeout_ms", "30000"},
  }));
  ASSERT_EQ(ASSERT_RESULT(ts->GetFlag("refresh_waiter_timeout_ms")), "0");
  ASSERT_OK(cluster_->SetFlag(ts, "refresh_waiter_timeout_ms", "30000"));

  // FLAG_LT_FLAG_VALIDATOR / FLAG_GT_FLAG_VALIDATOR
  ASSERT_NO_FATALS(expect_err({{"pg_cron_leadership_refresh_sec", "70"}},
                              "pg_cron_leadership_refresh_sec"));
  ASSERT_NO_FATALS(expect_ok({
      {"pg_cron_leadership_refresh_sec", "70"},
      {"pg_cron_leader_lease_sec", "80"},
  }));
  ASSERT_NO_FATALS(expect_ok({
      {"pg_cron_leader_lease_sec", "80"},
      {"pg_cron_leadership_refresh_sec", "70"},
  }));
  ASSERT_EQ(ASSERT_RESULT(ts->GetFlag("pg_cron_leadership_refresh_sec")), "10");
  ASSERT_EQ(ASSERT_RESULT(ts->GetFlag("pg_cron_leader_lease_sec")), "60");

  // FLAG_GE_FLAG_VALIDATOR
  ASSERT_NO_FATALS(expect_err({{"otel_ysql_batch_max_queue_size", "256"}},
                              "otel_ysql_batch_max_queue_size"));
  ASSERT_NO_FATALS(expect_ok({
      {"otel_ysql_batch_max_queue_size", "256"},
      {"otel_batch_max_export_batch_size", "128"},
  }));
  ASSERT_EQ(ASSERT_RESULT(ts->GetFlag("otel_ysql_batch_max_queue_size")), "2048");
  ASSERT_EQ(ASSERT_RESULT(ts->GetFlag("otel_batch_max_export_batch_size")), "512");

  // FLAG_DELAYED_COND_VALIDATOR (raft lease vs heartbeat)
  ASSERT_NO_FATALS(expect_err({{"leader_lease_duration_ms", "400"}},
                              "leader_lease_duration_ms"));
  ASSERT_NO_FATALS(expect_ok({
      {"leader_lease_duration_ms", "400"},
      {"raft_heartbeat_interval_ms", "100"},
  }));

  // FLAG_DELAYED_COND_VALIDATOR (cdc retention)
  const string nine_hour_ms = std::to_string(9ULL * 3600 * 1000);
  ASSERT_NO_FATALS(expect_err({{"cdc_intent_retention_ms", nine_hour_ms}},
                              "cdc_intent_retention_ms"));
  ASSERT_NO_FATALS(expect_ok({
      {"cdc_intent_retention_ms", nine_hour_ms},
      {"cdc_wal_retention_time_secs", std::to_string(9 * 3600)},
  }));

  // FLAG_DELAYED_COND_VALIDATOR (cdc intent retention vs the barrier refresh intervals and the
  // interval in which a new barrier cannot be revised)
  const string thirty_secs_ms = std::to_string(30 * 1000);
  ASSERT_NO_FATALS(expect_err({{"cdc_intent_retention_ms", thirty_secs_ms}},
                              "cdc_intent_retention_ms"));
  ASSERT_NO_FATALS(expect_err({
      {"cdc_intent_retention_ms", thirty_secs_ms},
      {"update_min_cdc_indices_master_interval_secs", "30"},
      {"cdcsdk_retention_barrier_no_revision_interval_secs", "30"},
  }, "cdc_intent_retention_ms"));
  ASSERT_NO_FATALS(expect_err({
      {"cdc_intent_retention_ms", thirty_secs_ms},
      {"update_min_cdc_indices_interval_secs", "30"},
      {"cdcsdk_retention_barrier_no_revision_interval_secs", "30"},
  }, "cdc_intent_retention_ms"));
  ASSERT_NO_FATALS(expect_err({
      {"cdc_intent_retention_ms", thirty_secs_ms},
      {"update_min_cdc_indices_interval_secs", "30"},
      {"update_min_cdc_indices_master_interval_secs", "30"},
  }, "cdc_intent_retention_ms"));
  ASSERT_NO_FATALS(expect_err({
      {"cdc_intent_retention_ms", thirty_secs_ms},
      {"update_min_cdc_indices_interval_secs", "30"},
      {"update_min_cdc_indices_master_interval_secs", "30"},
      {"cdcsdk_retention_barrier_no_revision_interval_secs", "30"},
  }, "cdc_intent_retention_ms"));
  ASSERT_NO_FATALS(expect_ok({
      {"cdc_intent_retention_ms", std::to_string(30 * 1000 + 1)},
      {"update_min_cdc_indices_interval_secs", "30"},
      {"update_min_cdc_indices_master_interval_secs", "30"},
      {"cdcsdk_retention_barrier_no_revision_interval_secs", "30"},
  }));
  const string nine_hour_secs = std::to_string(9 * 3600);
  ASSERT_NO_FATALS(expect_err({{"update_min_cdc_indices_interval_secs", nine_hour_secs}},
                              "update_min_cdc_indices_interval_secs"));
  ASSERT_NO_FATALS(expect_err({{"update_min_cdc_indices_master_interval_secs", nine_hour_secs}},
                              "update_min_cdc_indices_master_interval_secs"));
  ASSERT_NO_FATALS(expect_err(
      {{"cdcsdk_retention_barrier_no_revision_interval_secs", nine_hour_secs}},
      "cdcsdk_retention_barrier_no_revision_interval_secs"));

  // FLAG_DELAYED_COND_VALIDATOR (stale time of the cdc barriers vs their refresh intervals)
  ASSERT_NO_FATALS(expect_err({{"cdc_min_replicated_index_considered_stale_secs", "60"}},
                              "cdc_min_replicated_index_considered_stale_secs"));
  ASSERT_NO_FATALS(expect_ok({{"cdc_min_replicated_index_considered_stale_secs", "61"}}));
  ASSERT_NO_FATALS(expect_err({{"update_min_cdc_indices_interval_secs", "1800"}},
                              "update_min_cdc_indices_interval_secs"));
  ASSERT_NO_FATALS(expect_err({{"cdc_min_replicated_index_considered_stale_secs_master", "300"}},
                              "cdc_min_replicated_index_considered_stale_secs_master"));
  ASSERT_NO_FATALS(expect_ok({{"cdc_min_replicated_index_considered_stale_secs_master", "301"}}));
  ASSERT_NO_FATALS(expect_err({{"update_min_cdc_indices_master_interval_secs", "14400"}},
                              "update_min_cdc_indices_master_interval_secs"));

  // FLAG_DELAYED_COND_VALIDATOR (follower unavailability vs heartbeat)
  ASSERT_NO_FATALS(expect_err({{"follower_unavailable_considered_failed_sec", "1"}},
                              "follower_unavailable_considered_failed_sec"));
  ASSERT_NO_FATALS(expect_ok({
      {"follower_unavailable_considered_failed_sec", "1"},
      {"raft_heartbeat_interval_ms", "100"},
  }));

  // Custom validators that read a sibling FLAGS_* (rpc vs consensus batch)
  const string consensus_300mb = std::to_string(300ULL * 1024 * 1024);
  const string rpc_400mb = std::to_string(400ULL * 1024 * 1024);
  ASSERT_NO_FATALS(expect_err({{"consensus_max_batch_size_bytes", consensus_300mb}},
                              "consensus_max_batch_size_bytes"));
  ASSERT_NO_FATALS(expect_ok({
      {"consensus_max_batch_size_bytes", consensus_300mb},
      {"rpc_max_message_size", rpc_400mb},
  }));

  // Custom validator that reads sibling flags (cdc staleness vs log retention)
  ASSERT_NO_FATALS(expect_err({{"xcluster_checkpoint_max_staleness_secs", "1000"}},
                              "xcluster_checkpoint_max_staleness_secs"));
  ASSERT_NO_FATALS(expect_ok({
      {"xcluster_checkpoint_max_staleness_secs", "1000"},
      {"log_min_seconds_to_retain", "2000"},
  }));

  // A proposed sibling value can also make an otherwise valid value invalid.
  const auto pg_port = std::to_string(ts->pgsql_rpc_port());
  ASSERT_NO_FATALS(expect_ok({{"ysql_conn_mgr_port", pg_port}}));
  ASSERT_NO_FATALS(expect_err({{"ysql_conn_mgr_port", pg_port},
                               {"enable_ysql_conn_mgr", "true"}},
                              "ysql_conn_mgr_port"));

  // FLAG_IN_SET_VALIDATOR
  ASSERT_NO_FATALS(expect_err({{"otel_internal_log_level", "nope"}}, "otel_internal_log_level"));
  ASSERT_NO_FATALS(expect_ok({{"otel_internal_log_level", "warning"}}));
  ASSERT_NO_FATALS(expect_err(
      {{"ysql_conn_mgr_sequence_support_mode", "pooled"}}, "ysql_conn_mgr_sequence_support_mode"));
  ASSERT_NO_FATALS(expect_ok({{"ysql_conn_mgr_sequence_support_mode", "session"}}));
  ASSERT_NO_FATALS(expect_ok(
      {{"ysql_conn_mgr_sequence_support_mode", "pooled_with_currval_lastval"}}));

  // FLAG_GT_VALUE_VALIDATOR
  ASSERT_NO_FATALS(expect_err({{"pg_client_heartbeat_interval_ms", "500"}},
                              "pg_client_heartbeat_interval_ms"));
  ASSERT_NO_FATALS(expect_ok({{"pg_client_heartbeat_interval_ms", "2000"}}));

  // FLAG_COND_VALIDATOR
  ASSERT_NO_FATALS(expect_err({{"rpc_throttle_threshold_bytes", "8"}},
                              "rpc_throttle_threshold_bytes"));

#ifdef __linux__
  // FLAG_RANGE_VALIDATOR
  ASSERT_NO_FATALS(expect_err({{"qos_evaluation_window_us", "999"}}, "qos_evaluation_window_us"));

  // FLAG_DELAYED_OK_VALIDATOR (cgroup CPU quota vs period). Linux rejects a quota under 1ms, so a
  // low period is invalid against a low live cpu percent but valid if both are raised together.
  const auto ncpu = base::NumCPUs();
  const auto tight_cpu = std::to_string(50.0 / ncpu);
  const auto raised_cpu = std::to_string(100.0 / ncpu);
  ASSERT_OK(cluster_->SetFlag(ts, "qos_evaluation_window_us", "2000"));
  ASSERT_OK(cluster_->SetFlag(ts, "qos_max_db_cpu_percent", tight_cpu));
  const auto live_cpu = ASSERT_RESULT(ts->GetFlag("qos_max_db_cpu_percent"));
  ASSERT_NO_FATALS(expect_err({{"qos_evaluation_window_us", "1000"}}, "qos_evaluation_window_us"));
  ASSERT_NO_FATALS(expect_ok({
      {"qos_evaluation_window_us", "1000"},
      {"qos_max_db_cpu_percent", raised_cpu},
  }));
  ASSERT_NO_FATALS(expect_ok({
      {"qos_max_db_cpu_percent", raised_cpu},
      {"qos_evaluation_window_us", "1000"},
  }));
  ASSERT_EQ(ASSERT_RESULT(ts->GetFlag("qos_evaluation_window_us")), "2000");
  ASSERT_EQ(ASSERT_RESULT(ts->GetFlag("qos_max_db_cpu_percent")), live_cpu);

  ASSERT_NO_FATALS(expect_ok({{"postmaster_cgroup", "/yb_test"}}));
  ASSERT_NO_FATALS(expect_err({{"postmaster_cgroup", "/yb_test"}, {"enable_qos", "true"}},
                              "postmaster_cgroup"));
#endif
}

TEST_F(PgWrapperTest, GetPgSocketDir) {
  auto proxy = cluster_->GetTServerProxy<tserver::TabletServerAdminServiceProxy>(0);

  tserver::GetPgSocketDirRequestPB req;
  tserver::GetPgSocketDirResponsePB resp;
  rpc::RpcController rpc;
  rpc.set_timeout(10s);

  ASSERT_OK(proxy.GetPgSocketDir(req, &resp, &rpc));
  LOG(INFO) << "GetPgSocketDir response: " << resp.DebugString();
  ASSERT_FALSE(resp.has_error());

  auto socket_dir = HostPortFromPB(resp.pg_socket_dir());

  PGConnBuilder builder(
      {.host = socket_dir.host(),
       .port = socket_dir.port(),
       .dbname = "yugabyte",
       .user = "yugabyte"});
  auto conn = ASSERT_RESULT(builder.Connect());

  auto result = ASSERT_RESULT(conn.FetchRow<PGUint32>("SELECT 1"));
  ASSERT_EQ(result, 1);
}

}  // namespace pgwrapper
}  // namespace yb
