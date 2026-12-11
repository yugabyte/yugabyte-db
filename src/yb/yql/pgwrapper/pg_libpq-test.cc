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

#include <signal.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <fstream>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <regex>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include <boost/lexical_cast.hpp>

#include "yb/client/client-test-util.h"
#include "yb/client/client_fwd.h"
#include "yb/client/meta_cache.h"
#include "yb/client/table.h"
#include "yb/client/table_info.h"
#include "yb/client/yb_table_name.h"

#include "yb/common/colocated_util.h"
#include "yb/common/common.pb.h"
#include "yb/common/ddl_mode-test-util.h"
#include "yb/common/pgsql_error.h"
#include "yb/common/wire_protocol.h"

#include "yb/master/master_client.pb.h"
#include "yb/master/master_ddl.pb.h"

#include "yb/tserver/tserver_admin.proxy.h"
#include "yb/tserver/tserver_service.pb.h"
#include "yb/util/async_util.h"
#include "yb/util/backoff_waiter.h"
#include "yb/util/barrier.h"
#include "yb/util/json_document.h"
#include "yb/util/metrics.h"
#include "yb/util/monotime.h"
#include "yb/util/os-util.h"
#include "yb/util/path_util.h"
#include "yb/util/random_util.h"
#include "yb/util/scope_exit.h"
#include "yb/util/status_format.h"
#include "yb/util/status_log.h"
#include "yb/util/test_thread_holder.h"
#include "yb/util/tsan_util.h"

#include "yb/yql/pgwrapper/libpq_test_base.h"
#include "yb/yql/pgwrapper/libpq_utils.h"
#include "yb/yql/pgwrapper/pg_test_utils.h"

using std::future;
using std::pair;
using std::promise;
using std::string;

using namespace std::literals;

DEFINE_NON_RUNTIME_int32(num_iter, yb::RegularBuildVsSanitizers(10000, 1000),
                         "Number of iterations to run StaleMasterReads test");

DECLARE_int64(external_mini_cluster_max_log_bytes);

DECLARE_string(vmodule);
METRIC_DECLARE_entity(tablet);
METRIC_DECLARE_counter(transaction_not_found);

METRIC_DECLARE_entity(server);
METRIC_DECLARE_counter(rpc_inbound_calls_created);
METRIC_DECLARE_counter(rpc_inbound_calls_failed);
METRIC_DECLARE_histogram(handler_latency_yb_tserver_TabletServerService_Read);
METRIC_DECLARE_histogram(handler_latency_yb_tserver_PgClientService_ListSlotEntries);

namespace yb::pgwrapper {

class PgLibPqTest : public LibPqTestBase {
 protected:
  using GetParentTableTabletLocation = std::function<Result<master::TabletLocationsPB>(
      client::YBClient*, std::string, PGConn*, MonoDelta)>;
  using promise_future_pair = pair<
      promise<Result<client::internal::RemoteTabletPtr>>,
      future<Result<client::internal::RemoteTabletPtr>>>;

  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    // Let colocated database related tests cover new Colocation GA implementation instead of legacy
    // colocated database.
    options->extra_master_flags.emplace_back("--ysql_legacy_colocated_database_creation=false");
  }

  void TestMultiBankAccount(IsolationLevel isolation, const bool colocation = false);

  void DoIncrement(int key, int num_increments, IsolationLevel isolation, bool lock_first = false);

  void TestParallelCounter(IsolationLevel isolation);

  void TestConcurrentCounter(IsolationLevel isolation, bool lock_first = false);

  void TestOnConflict(bool kill_master, const MonoDelta& duration);

  void TestCacheRefreshRetry(const bool is_retry_disabled);

  void CreateDatabaseWithTablegroup(
      const string database_name, const string tablegroup_name, yb::pgwrapper::PGConn* conn);

  void PerformSimultaneousTxnsAndVerifyConflicts(
      const string database_name, bool colocated, const string tablegroup_name = "",
      const string query_statement = "SELECT * FROM t FOR UPDATE");

  void FlushTablesAndPerformBootstrap(
      const string database_name,
      const int timeout_secs,
      bool colocated,
      const bool test_backward_compatibility,
      const string tablegroup_name = "");

  void FlushTablesAndCreateData(
      const string database_name,
      const int timeout_secs,
      bool colocated,
      const string tablegroup_name = "");

  void AddTSToLoadBalanceSingleInstance(
      const auto timeout, const std::map<std::string, int>& ts_loads,
      const std::unique_ptr<yb::client::YBClient>& client);

  void AddTSToLoadBalanceMultipleInstances(
      const auto timeout, const std::unique_ptr<yb::client::YBClient>& client);

  void VerifyLoadBalance(const std::map<std::string, int>& ts_loads);

  void TestTableColocation(GetParentTableTabletLocation getParentTableTabletLocation);

  void TestLoadBalanceSingleColocatedDB(GetParentTableTabletLocation getParentTableTabletLocation);

  void TestLoadBalanceMultipleColocatedDB(
      GetParentTableTabletLocation getParentTableTabletLocation);

  void TestTableColocationEnabledByDefault(
      GetParentTableTabletLocation getParentTableTabletLocation);

  Status TestDuplicateCreateTableRequest(PGConn conn);

  void TestSecondaryIndexInsertSelect();

  Status TestEmbeddedIndexScanOptimization(bool is_colocated_with_tablespaces);

  Status TestPagingReadRestart(
      size_t alter_count, size_t reader_count, bool expect_retryable_errors);

  void KillPostmasterProcessOnTservers();

  Result<string> GetPostmasterPidViaShell(pid_t backend_pid);
  Result<string> GetPostmasterPidViaShell(PGConn* conn);

  Result<string> GetSchemaName(const string& relname, PGConn* conn);

 private:
  Result<PGConn> RestartTSAndConnectToPostgres(int ts_idx, const std::string& db_name);
};

class PgLibPqFailOnConflictTest : public PgLibPqTest {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    UpdateMiniClusterFailOnConflict(options);
    PgLibPqTest::UpdateMiniClusterOptions(options);
  }
};

static Result<PgOid> GetTablegroupOid(PGConn* conn, const std::string& tablegroup_name) {
  return conn->FetchRow<PGOid>(
      Format("SELECT oid FROM pg_yb_tablegroup WHERE grpname = '$0'", tablegroup_name));
}

TEST_F(PgLibPqTest, Simple) {
  auto conn = ASSERT_RESULT(Connect());

  ASSERT_OK(conn.Execute("CREATE TABLE t (key INT, value TEXT)"));
  ASSERT_OK(conn.Execute("INSERT INTO t (key, value) VALUES (1, 'hello')"));

  const auto row = ASSERT_RESULT((conn.FetchRow<int32_t, std::string>("SELECT * FROM t")));
  ASSERT_EQ(row, (decltype(row){1, "hello"}));
}

// Make sure index scan queries that error at the beginning of scanning don't bump up the pgstat
// idx_scan metric.
TEST_F(PgLibPqTest, PgStatIdxScanNoIncrementOnErrorTest) {
  auto conn = ASSERT_RESULT(Connect());
  constexpr auto kNumColumns = 30;
  constexpr auto kMaxPredicates = 64;
  // This matches PGSTAT_STAT_INTERVAL.
  const auto kPgstatStatInterval = 500ms;
  // This matches PGSTAT_MAX_WAIT_TIME.
  const auto kPgstatMaxWaitTime = 10000ms;

  std::ostringstream create_table_ss;
  create_table_ss << "CREATE TABLE many (";
  for (int i = 1; i <= kNumColumns; ++i)
    create_table_ss << "c" << i << " INT,";
  create_table_ss << "k INT PRIMARY KEY)";
  ASSERT_OK(conn.Execute(create_table_ss.str()));

  std::ostringstream create_index_ss;
  create_index_ss << "CREATE INDEX ON many (c1 ASC";
  for (int i = 2; i <= kNumColumns; ++i)
    create_index_ss << ", c" << i;
  create_index_ss << ")";
  ASSERT_OK(conn.Execute(create_index_ss.str()));

  // There should be only two indexes: pkey index and secondary index.  We want to get stats for the
  // secondary index, but its name is too long, so filter by != 'many_pkey'.
  const auto idx_scan_query =
      "SELECT idx_scan FROM pg_stat_user_indexes WHERE indexrelname != 'many_pkey'";
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int64_t>(idx_scan_query)), 0);

  std::ostringstream query_ss;
  query_ss << "SELECT k FROM many WHERE TRUE";
  auto num_predicates = 0;
  for (int i = 1; i <= kNumColumns && num_predicates < kMaxPredicates; ++i, ++num_predicates) {
    query_ss << " AND c" << i << " = 1";
  }
  for (int i = 1; i <= kNumColumns && num_predicates < kMaxPredicates; ++i, ++num_predicates) {
    query_ss << " AND c" << i << " > 0";
  }
  for (int i = 1; i <= kNumColumns && num_predicates < kMaxPredicates; ++i, ++num_predicates) {
    query_ss << " AND c" << i << " < 2";
  }

  // Successful scan should increment idx_scan.
  ASSERT_TRUE(ASSERT_RESULT(conn.HasIndexScan(query_ss.str())));
  ASSERT_OK(conn.FetchMatrix(query_ss.str(), 0, 1));
  // Stats can take time to update, so retry-loop.
  ASSERT_OK(LoggedWaitFor(
      [&conn, &idx_scan_query]() -> Result<bool> {
        return VERIFY_RESULT(conn.FetchRow<int64_t>(idx_scan_query)) == 1;
      },
      kPgstatMaxWaitTime,
      "idx_scan == 1"));

  // Add last predicate, which should not have been added from above and therefore is a new
  // predicate.
  static_assert(kMaxPredicates < kNumColumns * 3);
  query_ss << " AND c" << kNumColumns << " < 2";

  // Unsuccessful scan should not increment idx_scan.
  ASSERT_TRUE(ASSERT_RESULT(conn.HasIndexScan(query_ss.str())));
  auto status = ResultToStatus(conn.Fetch(query_ss.str()));
  ASSERT_NOK(status);
  ASSERT_STR_CONTAINS(status.ToString(),
                      Format("ERROR:  cannot use more than $0 predicates in a table or index scan",
                             kMaxPredicates));
  // To avoid sleeping too long, wait the minimum time (x2) rather than maximum time.  In most
  // cases, the stats should be updated at the minimum pace, so this should be sufficient to catch
  // regressions.
  SleepFor(kPgstatStatInterval * 2);
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int64_t>(idx_scan_query)), 1);
}

TEST_F_EX(PgLibPqTest, SerializableColoring, PgLibPqFailOnConflictTest) {
  SerializableColoringHelper();
}

TEST_F_EX(PgLibPqTest, SerializableReadWriteConflict, PgLibPqFailOnConflictTest) {
  const auto kKeys = RegularBuildVsSanitizers(20, 5);
  const auto kNumTries = RegularBuildVsSanitizers(4, 1);
  auto tries = 1;
  for (; tries <= kNumTries; ++tries) {
    auto conn = ASSERT_RESULT(Connect());
    ASSERT_OK(conn.Execute("DROP TABLE IF EXISTS t"));
    ASSERT_OK(conn.Execute("CREATE TABLE t (key INT PRIMARY KEY)"));

    size_t reads_won = 0, writes_won = 0;
    for (int i = 0; i != kKeys; ++i) {
      // With fail-on-conflict concurrency control, we expect one of these operations to fail.
      // Otherwise, one of them will block indefinitely.
      auto read_conn = ASSERT_RESULT(Connect());
      ASSERT_OK(read_conn.Execute("BEGIN ISOLATION LEVEL SERIALIZABLE"));
      auto res = read_conn.FetchFormat("SELECT * FROM t WHERE key = $0", i);
      auto read_status = ResultToStatus(res);

      auto write_conn = ASSERT_RESULT(Connect());
      ASSERT_OK(write_conn.Execute("BEGIN ISOLATION LEVEL SERIALIZABLE"));
      auto write_status = write_conn.ExecuteFormat("INSERT INTO t (key) VALUES ($0)", i);

      std::thread read_commit_thread([&read_conn, &read_status] {
        if (read_status.ok()) {
          read_status = read_conn.Execute("COMMIT");
        }
      });

      std::thread write_commit_thread([&write_conn, &write_status] {
        if (write_status.ok()) {
          write_status = write_conn.Execute("COMMIT");
        }
      });

      read_commit_thread.join();
      write_commit_thread.join();

      LOG(INFO) << "Read: " << read_status << ", write: " << write_status;

      if (!read_status.ok()) {
        ASSERT_OK(write_status);
        ++writes_won;
      } else {
        ASSERT_NOK(write_status);
        ++reads_won;
      }
    }

    LOG(INFO) << "Reads won: " << reads_won << ", writes won: " << writes_won
              << " (" << tries << "/" << kNumTries << ")";
    // always pass for TSAN, we're just looking for memory issues
    if (RegularBuildVsSanitizers(/*regular_build_value=*/false, /*sanitizer_value=*/true)) {
      break;
    }
    // break (succeed) if we hit 25% on our "coin toss" transaction conflict above
    if (reads_won >= kKeys / 4 && writes_won >= kKeys / 4) {
      break;
    }
    // otherwise, retry and see if this is consistent behavior
  }
  ASSERT_LE(tries, kNumTries);
}

TEST_F(PgLibPqTest, ReadRestart) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t (key INT PRIMARY KEY)"));

  std::atomic<bool> stop(false);
  std::atomic<int> last_written(0);

  std::thread write_thread([this, &stop, &last_written] {
    auto write_conn = ASSERT_RESULT(Connect());
    int write_key = 1;
    while (!stop.load(std::memory_order_acquire)) {
      SCOPED_TRACE(Format("Writing: $0", write_key));

      ASSERT_OK(write_conn.Execute("BEGIN"));
      auto status = write_conn.ExecuteFormat("INSERT INTO t (key) VALUES ($0)", write_key);
      if (status.ok()) {
        status = write_conn.Execute("COMMIT");
      }
      if (status.ok()) {
        last_written.store(write_key, std::memory_order_release);
        ++write_key;
      } else {
        LOG(INFO) << "Write " << write_key << " failed: " << status;
      }
    }
  });

  auto se = ScopeExit([&stop, &write_thread] {
    stop.store(true, std::memory_order_release);
    write_thread.join();
  });

  auto deadline = CoarseMonoClock::now() + 30s;

  while (CoarseMonoClock::now() < deadline) {
    int read_key = last_written.load(std::memory_order_acquire);
    if (read_key == 0) {
      std::this_thread::sleep_for(100ms);
      continue;
    }

    SCOPED_TRACE(Format("Reading: $0", read_key));

    ASSERT_OK(conn.Execute("BEGIN"));
    auto key = ASSERT_RESULT(conn.FetchRow<int32_t>(Format(
        "SELECT * FROM t WHERE key = $0", read_key)));
    ASSERT_EQ(key, read_key);
    ASSERT_OK(conn.Execute("ROLLBACK"));
  }

  ASSERT_GE(last_written.load(std::memory_order_acquire), 100);
}

// Concurrently insert records into tables with foreign key relationship while truncating both.
TEST_F(PgLibPqTest, ConcurrentInsertTruncateForeignKey) {
  auto conn = ASSERT_RESULT(Connect());

  ASSERT_OK(conn.Execute("DROP TABLE IF EXISTS t2"));
  ASSERT_OK(conn.Execute("DROP TABLE IF EXISTS t1"));
  ASSERT_OK(conn.Execute("CREATE TABLE t1 (k int primary key, v int)"));
  ASSERT_OK(conn.Execute(
        "CREATE TABLE t2 (k int primary key, t1_k int, FOREIGN KEY (t1_k) REFERENCES t1 (k))"));

  const int kMaxKeys = 1 << 20;

  constexpr auto kWriteThreads = 4;
  constexpr auto kTruncateThreads = 2;

  TestThreadHolder thread_holder;
  for (int i = 0; i != kWriteThreads; ++i) {
    thread_holder.AddThreadFunctor([this, &stop = thread_holder.stop_flag()] {
      auto write_conn = ASSERT_RESULT(Connect());
      while (!stop.load(std::memory_order_acquire)) {
        int t1_k = RandomUniformInt(0, kMaxKeys - 1);
        int t1_v = RandomUniformInt(0, kMaxKeys - 1);
        auto status = write_conn.ExecuteFormat("INSERT INTO t1 VALUES ($0, $1)", t1_k, t1_v);
        int t2_k = RandomUniformInt(0, kMaxKeys - 1);
        status = write_conn.ExecuteFormat("INSERT INTO t2 VALUES ($0, $1)", t2_k, t1_k);
      }
    });
  }

  for (int i = 0; i != kTruncateThreads; ++i) {
    thread_holder.AddThreadFunctor([this, &stop = thread_holder.stop_flag()] {
      // TODO (#19975): Enable read committed isolation
      auto truncate_conn = ASSERT_RESULT(
          SetDefaultTransactionIsolation(Connect(), IsolationLevel::SNAPSHOT_ISOLATION));
      int idx __attribute__((unused)) = 0;
      while (!stop.load(std::memory_order_acquire)) {
        auto status = truncate_conn.Execute("TRUNCATE TABLE t1, t2 CASCADE");
        ++idx;
        std::this_thread::sleep_for(100ms);
      }
    });
  }

  thread_holder.WaitAndStop(30s);
}

// Concurrently insert records to table with index.
TEST_F(PgLibPqTest, ConcurrentIndexInsert) {
  auto conn = ASSERT_RESULT(Connect());

  ASSERT_OK(conn.Execute(
      "CREATE TABLE IF NOT EXISTS users(id text, ename text, age int, PRIMARY KEY(id))"));

  ASSERT_OK(conn.Execute(
      "CREATE INDEX IF NOT EXISTS name_idx ON users(ename)"));

  constexpr auto kWriteThreads = 4;

  std::atomic<bool> stop(false);
  std::vector<std::thread> write_threads;

  while (write_threads.size() != kWriteThreads) {
    write_threads.emplace_back([this, &stop] {
      auto write_conn = ASSERT_RESULT(Connect());
      auto this_thread_id = std::this_thread::get_id();
      auto tid = std::hash<decltype(this_thread_id)>()(this_thread_id);
      int idx = 0;
      while (!stop.load(std::memory_order_acquire)) {
        ASSERT_OK(write_conn.ExecuteFormat(
            "INSERT INTO users (id, ename, age) VALUES ('user-$0-$1', 'name-$1', $2)",
            tid, idx, 20 + (idx % 50)));
        ++idx;
      }
    });
  }

  auto se = ScopeExit([&stop, &write_threads] {
    stop.store(true, std::memory_order_release);
    for (auto& thread : write_threads) {
      thread.join();
    }
  });

  std::this_thread::sleep_for(30s);
}

// Concurrently insert records followed by deletes to tables with a foreign key relationship with
// on-delete cascade. https://github.com/yugabyte/yugabyte-db/issues/14471
TEST_F(PgLibPqTest, ConcurrentInsertAndDeleteOnTablesWithForeignKey) {
  auto conn1 = ASSERT_RESULT(Connect());
  auto conn2 = ASSERT_RESULT(Connect());
  const auto num_iterations = 25;
  const auto kTimeout = 60s;

  ASSERT_OK(conn1.Execute("CREATE TABLE IF NOT EXISTS t1 (a int PRIMARY KEY, b int)"));
  ASSERT_OK(conn1.Execute(
      "CREATE TABLE IF NOT EXISTS t2 (i int, j int REFERENCES t1(a) ON DELETE CASCADE)"));

  for (int i = 0; i < num_iterations; ++i) {
    // Insert 50 rows in t1.
    for (int count = 0; count < 50; count++) {
      ASSERT_OK(conn1.ExecuteFormat("INSERT INTO t1 VALUES ($0, $1)", count, count + 1));
    }

    std::atomic<bool> stop = false;
    std::atomic<int> values_in_t1 = 50;
    std::atomic<int> values_in_t2 = 0;

    // Insert rows in t2 on a separate thread.
    std::thread insertion_thread([&conn2, &stop, &values_in_t1, &values_in_t2] {
      while (!stop) {
        // Only reference keys already inserted in t1, i.e. 0 .. values_in_t1 - 1. Otherwise this
        // thread fails the FK check whenever it gets ahead of the main thread.
        if (values_in_t2 + 1 >= values_in_t1) {
          std::this_thread::yield();
          continue;
        }
        ASSERT_OK(conn2.ExecuteFormat(
            "INSERT INTO t2 VALUES ($0, $1)", values_in_t2, values_in_t2 + 1));
        values_in_t2++;
      }

      // Verify insert prevention due to FK constraints.
      Status s = conn2.Execute("INSERT INTO t2 VALUES (999, 999)");
      ASSERT_FALSE(s.ok());
      ASSERT_EQ(PgsqlError(s), YBPgErrorCode::YB_PG_FOREIGN_KEY_VIOLATION);
      ASSERT_STR_CONTAINS(s.ToString(), "violates foreign key constraint");
    });

    // Insert 50 more values in t1.
    for (int j = 50; j < 100; ++j) {
      ASSERT_OK(conn1.ExecuteFormat("INSERT INTO t1 values ($0, $1)", j, j + 1));
      values_in_t1++;
    }

    // Wait till (9, 10) is inserted in t2 before we delete the row (10, 11) from t1.
    ASSERT_OK(WaitFor([&values_in_t2] { return values_in_t2 >= 10; }, kTimeout,
        Format("Wait till t2 has Row(9, 10)")));

    // Verify for CASCADE behaviour.
    ASSERT_OK(conn1.Execute("DELETE FROM t1 where a = 10"));
    ASSERT_EQ(ASSERT_RESULT(conn1.FetchRow<int64_t>("SELECT COUNT(*) FROM t2 WHERE j = 10")), 0);

    stop = true;
    insertion_thread.join();

    // Verify t1 has 99 i.e. (100 - 1) rows.
    auto curr_rows = ASSERT_RESULT(conn1.FetchRow<int64_t>("SELECT COUNT(*) FROM t1"));
    ASSERT_EQ(curr_rows, 99);

    // Reset the tables for next iteration.
    ASSERT_OK(conn1.Execute("TRUNCATE TABLE t1 CASCADE"));
    curr_rows = ASSERT_RESULT(conn1.FetchRow<int64_t>("SELECT COUNT(*) FROM t2"));
    ASSERT_EQ(curr_rows, 0);
  }
}

Result<int64_t> ReadSumBalance(
    PGConn* conn, int accounts, IsolationLevel isolation,
    std::atomic<int>* counter) {
  RETURN_NOT_OK(conn->StartTransaction(isolation));
  CancelableScopeExit rollback_se{[conn] { EXPECT_OK(conn->Execute("ROLLBACK")); }};

  std::string query = "";
  for (int i = 1; i <= accounts; ++i) {
    if (!query.empty()) {
      query += " UNION ";
    }
    query += Format("SELECT balance, id FROM account_$0 WHERE id = $0", i);
  }

  auto res = VERIFY_RESULT(conn->FetchMatrix(query, accounts, 2));
  int64_t sum = 0;
  for (int i = 0; i != accounts; ++i) {
    sum += VERIFY_RESULT(GetValue<int64_t>(res.get(), i, 0));
  }

  rollback_se.Cancel();
  RETURN_NOT_OK(conn->Execute("COMMIT"));
  return sum;
}

void PgLibPqTest::TestMultiBankAccount(IsolationLevel isolation, const bool colocation) {
  constexpr int kAccounts = RegularBuildVsSanitizers(20, 10);
  constexpr int64_t kInitialBalance = 100;
  const std::string db_name = "testdb";

#ifndef NDEBUG
  const auto kTimeout = 180s;
  constexpr int kThreads = RegularBuildVsSanitizers(12, 5);
#else
  const auto kTimeout = 60s;
  constexpr int kThreads = 5;
#endif

  PGConn conn = ASSERT_RESULT(Connect());

  if (colocation) {
    ASSERT_OK(conn.ExecuteFormat("CREATE DATABASE $0 WITH COLOCATION = true", db_name));
  } else {
    ASSERT_OK(conn.ExecuteFormat("CREATE DATABASE $0", db_name));
  }

  conn = ASSERT_RESULT(ConnectToDB(db_name));

  std::vector<PGConn> thread_connections;
  for (int i = 0; i < kThreads; ++i) {
    thread_connections.push_back(ASSERT_RESULT(ConnectToDB(db_name)));
  }

  for (int i = 1; i <= kAccounts; ++i) {
    ASSERT_OK(
        conn.ExecuteFormat("CREATE TABLE account_$0 (id int, balance bigint, PRIMARY KEY(id))", i));

    ASSERT_OK(conn.ExecuteFormat(
        "INSERT INTO account_$0 (id, balance) VALUES ($0, $1)", i, kInitialBalance));
  }

  std::atomic<int> writes(0);
  std::atomic<int> reads(0);

  constexpr auto kRequiredReads = RegularBuildVsSanitizers(5, 2);
  constexpr auto kRequiredWrites = RegularBuildVsSanitizers(1000, 500);

  std::atomic<int> counter(100000);
  TestThreadHolder thread_holder;
  for (int i = 1; i <= kThreads; ++i) {
    thread_holder.AddThreadFunctor(
        [&conn = thread_connections[i - 1], &writes, &isolation,
         &stop_flag = thread_holder.stop_flag()]() {
      while (!stop_flag.load(std::memory_order_acquire)) {
        int from = RandomUniformInt(1, kAccounts);
        int to = RandomUniformInt(1, kAccounts - 1);
        if (to >= from) {
          ++to;
        }
        int64_t amount = RandomUniformInt(1, 10);
        ASSERT_OK(conn.StartTransaction(isolation));
        auto status = conn.ExecuteFormat(
              "UPDATE account_$0 SET balance = balance - $1 WHERE id = $0", from, amount);
        if (status.ok()) {
          status = conn.ExecuteFormat(
              "UPDATE account_$0 SET balance = balance + $1 WHERE id = $0", to, amount);
        }
        if (status.ok()) {
          status = conn.Execute("COMMIT;");
        } else {
          ASSERT_OK(conn.Execute("ROLLBACK;"));
        }
        if (!status.ok()) {
          ASSERT_TRUE(TransactionalFailure(status)) << status;
        } else {
          LOG(INFO) << "Updated: " << from << " => " << to << " by " << amount;
          ++writes;
        }
      }
    });
  }

  thread_holder.AddThreadFunctor([this, &counter, &reads, &writes, isolation,
                                  &stop_flag = thread_holder.stop_flag(), &db_name]() {
    SetFlagOnExit set_flag_on_exit(&stop_flag);
    auto connection = ASSERT_RESULT(ConnectToDB(db_name));
    auto failures_in_row = 0;
    while (!stop_flag.load(std::memory_order_acquire)) {
      if (isolation == IsolationLevel::SERIALIZABLE_ISOLATION) {
        auto lower_bound = reads.load() * kRequiredWrites < writes.load() * kRequiredReads
            ? 1.0 - 1.0 / (1ULL << failures_in_row) : 0.0;
        ASSERT_OK(connection.ExecuteFormat(
            "SET yb_transaction_priority_lower_bound = $0", lower_bound));
      }
      auto sum = ReadSumBalance(&connection, kAccounts, isolation, &counter);
      if (!sum.ok()) {
        // Do not overflow long when doing bitshift above.
        failures_in_row = std::min(failures_in_row + 1, 63);
        ASSERT_TRUE(TransactionalFailure(sum.status())) << sum.status();
      } else {
        failures_in_row = 0;
        ASSERT_EQ(*sum, kAccounts * kInitialBalance);
        ++reads;
      }
    }
  });

  auto wait_status = WaitFor([&reads, &writes, &stop = thread_holder.stop_flag()] {
    return stop.load() || (writes.load() >= kRequiredWrites && reads.load() >= kRequiredReads);
  }, kTimeout, Format("At least $0 reads and $1 writes", kRequiredReads, kRequiredWrites));

  LOG(INFO) << "Writes: " << writes.load() << ", reads: " << reads.load();

  ASSERT_OK(wait_status);

  thread_holder.Stop();

  ASSERT_OK(WaitFor([&conn, isolation, &counter]() -> Result<bool> {
    auto sum = ReadSumBalance(&conn, kAccounts, isolation, &counter);
    if (!sum.ok()) {
      if (!TransactionalFailure(sum.status())) {
        return sum.status();
      }
      return false;
    }
    EXPECT_EQ(*sum, kAccounts * kInitialBalance);
    return true;
  }, 10s, "Final read"));

  auto total_not_found = 0;
  for (auto* tserver : cluster_->tserver_daemons()) {
    auto tablets = ASSERT_RESULT(cluster_->GetTabletIds(tserver));
    for (const auto& tablet : tablets) {
      auto result = tserver->GetMetric<int64>(
          &METRIC_ENTITY_tablet, tablet.c_str(), &METRIC_transaction_not_found, "value");
      if (result.ok()) {
        total_not_found += *result;
      } else {
        ASSERT_TRUE(result.status().IsNotFound()) << result.status();
      }
    }
  }

  LOG(INFO) << "Total not found: " << total_not_found;
  // Check that total not found is not too big.
  ASSERT_LE(total_not_found, 200);
}

class PgLibPqFailoverDuringInitDb : public LibPqTestBase {
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    options->allow_crashes_during_init_db = true;
    options->extra_master_flags.emplace_back("--TEST_fail_initdb_after_snapshot_restore=true");
  }

  int GetNumMasters() const override {
    return 3;
  }
};

TEST_F(PgLibPqFailoverDuringInitDb, CreateTable) {
  auto conn = ASSERT_RESULT(Connect());

  ASSERT_OK(conn.Execute("CREATE TABLE t (key INT, value TEXT)"));
  ASSERT_OK(conn.Execute("INSERT INTO t (key, value) VALUES (1, 'hello')"));

  auto res = ASSERT_RESULT(conn.Fetch("SELECT * FROM t"));
}

class PgLibPqSmallClockSkewFailOnConflictTest : public PgLibPqTest {
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    // Use small clock skew, to decrease number of read restarts.
    options->extra_tserver_flags.emplace_back("--max_clock_skew_usec=5000");
    UpdateMiniClusterFailOnConflict(options);
  }
};

TEST_F_EX(PgLibPqTest, MultiBankAccountSnapshot, PgLibPqSmallClockSkewFailOnConflictTest) {
  TestMultiBankAccount(IsolationLevel::SNAPSHOT_ISOLATION);
}

TEST_F_EX(
    PgLibPqTest, MultiBankAccountSnapshotWithColocation, PgLibPqSmallClockSkewFailOnConflictTest) {
  TestMultiBankAccount(IsolationLevel::SNAPSHOT_ISOLATION, /*colocation=*/true);
}

TEST_F_EX(PgLibPqTest, MultiBankAccountSerializable, PgLibPqFailOnConflictTest) {
  TestMultiBankAccount(IsolationLevel::SERIALIZABLE_ISOLATION);
}

TEST_F_EX(PgLibPqTest, MultiBankAccountSerializableWithColocation, PgLibPqFailOnConflictTest) {
  TestMultiBankAccount(IsolationLevel::SERIALIZABLE_ISOLATION, /*colocation=*/true);
}

void PgLibPqTest::DoIncrement(
    int key, int num_increments, IsolationLevel isolation, bool lock_first) {
  auto conn = ASSERT_RESULT(Connect());

  // Perform increments
  int succeeded_incs = 0;
  while (succeeded_incs < num_increments) {
    ASSERT_OK(conn.StartTransaction(isolation));
    bool committed = false;
    if (lock_first) {
      ASSERT_OK(conn.FetchFormat("SELECT * FROM t WHERE key = $0 FOR UPDATE", key));
    }
    auto exec_status = conn.ExecuteFormat("UPDATE t SET value = value + 1 WHERE key = $0", key);
    if (exec_status.ok()) {
      auto commit_status = conn.Execute("COMMIT");
      if (commit_status.ok()) {
        succeeded_incs++;
        committed = true;
      }
    }
    if (!committed) {
      ASSERT_OK(conn.Execute("ROLLBACK"));
    }
  }
}

void PgLibPqTest::TestParallelCounter(IsolationLevel isolation) {
  auto conn = ASSERT_RESULT(Connect());

  ASSERT_OK(conn.Execute("CREATE TABLE t (key INT, value INT)"));

  const auto kThreads = RegularBuildVsSanitizers(3, 2);
  const auto kIncrements = RegularBuildVsSanitizers(100, 20);

  // Make a counter for each thread and have each thread increment it
  std::vector<std::thread> threads;
  while (threads.size() != kThreads) {
    int key = narrow_cast<int>(threads.size());
    ASSERT_OK(conn.ExecuteFormat("INSERT INTO t (key, value) VALUES ($0, 0)", key));

    threads.emplace_back([this, key, isolation] {
      DoIncrement(key, kIncrements, isolation);
    });
  }

  // Wait for completion
  for (auto& thread : threads) {
    thread.join();
  }

  // Check each counter
  for (int i = 0; i < kThreads; i++) {
    ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int32_t>(Format("SELECT value FROM t WHERE key = $0",
                                                            i))),
              kIncrements);
  }
}

TEST_F(PgLibPqTest, TestParallelCounterSerializable) {
  TestParallelCounter(IsolationLevel::SERIALIZABLE_ISOLATION);
}

TEST_F(PgLibPqTest, TestParallelCounterRepeatableRead) {
  TestParallelCounter(IsolationLevel::SNAPSHOT_ISOLATION);
}

void PgLibPqTest::TestConcurrentCounter(IsolationLevel isolation, bool lock_first) {
  auto conn = ASSERT_RESULT(Connect());

  ASSERT_OK(conn.Execute("CREATE TABLE t (key INT, value INT)"));

  ASSERT_OK(conn.Execute("INSERT INTO t (key, value) VALUES (0, 0)"));

  const auto kThreads = RegularBuildVsSanitizers(3, 2);
  const auto kIncrements = RegularBuildVsSanitizers(100, 20);

  // Have each thread increment the same already-created counter
  std::vector<std::thread> threads;
  while (threads.size() != kThreads) {
    threads.emplace_back([this, isolation, lock_first] {
      DoIncrement(0, kIncrements, isolation, lock_first);
    });
  }

  // Wait for completion
  for (auto& thread : threads) {
    thread.join();
  }

  // Check that we incremented exactly the desired number of times
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int32_t>("SELECT value FROM t WHERE key = 0")),
            kThreads * kIncrements);
}

TEST_F_EX(PgLibPqTest, TestConcurrentCounterSerializable, PgLibPqFailOnConflictTest) {
  // Each of the three threads perform the following:
  // BEGIN TRANSACTION ISOLATION LEVEL SERIALIZABLE;
  // UPDATE t SET value = value + 1 WHERE key = 0;
  // COMMIT;
  // The UPDATE first does a read and acquires a kStrongRead lock on the key=0 row. So each thread
  // is able to acquire this lock concurrently. The UPDATE then does a write to the same row and
  // gets blocked. With fail-on-conflict behavior, one of the threads will win at the second RPC and
  // progress can be made. But with wait-on-conflict behavior, progress cannot be made since
  // deadlock is repeatedly encountered by all threads most of the time.
  //
  // In order to test a similar scenario with wait-on-conflict behavior,
  // TestLockedConcurrentCounterSerializable adds a SELECT...FOR UPDATE before the UPDATE, so only
  // one thread can block the row and deadlocks are not encountered.
  TestConcurrentCounter(IsolationLevel::SERIALIZABLE_ISOLATION);
}

TEST_F(PgLibPqTest, TestLockedConcurrentCounterSerializable) {
  // See comment in TestConcurrentCounterSerializable.
  TestConcurrentCounter(IsolationLevel::SERIALIZABLE_ISOLATION, /* lock_first = */ true);
}

TEST_F(PgLibPqTest, TestConcurrentCounterRepeatableRead) {
  TestConcurrentCounter(IsolationLevel::SNAPSHOT_ISOLATION);
}

TEST_F(PgLibPqTest, TestConcurrentCounterReadCommitted) {
  TestConcurrentCounter(IsolationLevel::READ_COMMITTED);
}

void PgLibPqTest::TestSecondaryIndexInsertSelect() {
  constexpr int kThreads = 4;

  auto conn = ASSERT_RESULT(Connect());

  ASSERT_OK(conn.Execute("CREATE TABLE t (a INT PRIMARY KEY, b INT)"));
  ASSERT_OK(conn.Execute("CREATE INDEX ON t (b, a)"));

  TestThreadHolder holder;
  std::array<std::atomic<int>, kThreads> written;
  for (auto& w : written) {
    w.store(0, std::memory_order_release);
  }

  for (int i = 0; i != kThreads; ++i) {
    holder.AddThread([this, i, &stop = holder.stop_flag(), &written] {
      auto connection = ASSERT_RESULT(Connect());
      int key = 0;

      while (!stop.load(std::memory_order_acquire)) {
        if (RandomUniformBool()) {
          int a = i * 1000000 + key;
          int b = key;
          ASSERT_OK(connection.ExecuteFormat("INSERT INTO t (a, b) VALUES ($0, $1)", a, b));
          written[i].store(++key, std::memory_order_release);
        } else {
          int writer_index = RandomUniformInt(0, kThreads - 1);
          int num_written = written[writer_index].load(std::memory_order_acquire);
          if (num_written == 0) {
            continue;
          }
          int read_key = num_written - 1;
          int b = read_key;
          int read_a = ASSERT_RESULT(connection.FetchRow<int32_t>(
              Format("SELECT a FROM t WHERE b = $0 LIMIT 1", b)));
          ASSERT_EQ(read_a % 1000000, read_key);
        }
      }
    });
  }

  holder.WaitAndStop(60s);
}

TEST_F(PgLibPqTest, SecondaryIndexInsertSelect) {
  TestSecondaryIndexInsertSelect();
}

class PgLibPqWithSharedMemTest : public PgLibPqTest {
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    options->extra_tserver_flags.emplace_back("--pg_client_use_shared_memory=true");
    UpdateMiniClusterFailOnConflict(options);
  }
};

TEST_F_EX(PgLibPqTest, SecondaryIndexInsertSelectWithSharedMem, PgLibPqWithSharedMemTest) {
  TestSecondaryIndexInsertSelect();
}

Status PgLibPqTest::TestEmbeddedIndexScanOptimization(bool is_colocated_with_tablespaces) {
  auto conn = VERIFY_RESULT(Connect());
  constexpr auto kPgCatalogOid = 11;

  // Secondary index scan on system table.
  auto query = Format(
      "EXPLAIN (ANALYZE, DIST, FORMAT JSON)"
      " SELECT * FROM pg_class WHERE relname = 'pg_class' AND relnamespace = $0",
      kPgCatalogOid);
  // First run is to warm up the cache.
  RETURN_NOT_OK(conn.FetchRow<std::string>(query));
  // Second run is the real test.
  auto explain_json = VERIFY_RESULT(conn.FetchRow<JsonDocument>(query));
  auto scan_type = VERIFY_RESULT(explain_json.Root()[0]["Plan"]["Node Type"].GetString());
  SCHECK_EQ(scan_type, "Index Scan",
            IllegalState,
            "Unexpected scan type");
  SCHECK_EQ(VERIFY_RESULT(explain_json.Root()[0]["Catalog Read Requests"].GetDouble()), 1,
            IllegalState,
            "Unexpected number of catalog read requests");

  // Secondary index scan on copartitioned table.
  RETURN_NOT_OK(conn.Execute("CREATE EXTENSION vector"));
  RETURN_NOT_OK(conn.Execute(
      "CREATE TABLE vector_test (id int PRIMARY KEY, embedding vector(3)) SPLIT INTO 2 TABLETS"));
  RETURN_NOT_OK(conn.Execute(
      "CREATE INDEX ON vector_test USING ybhnsw (embedding vector_l2_ops)"));
  RETURN_NOT_OK(conn.Execute("INSERT INTO vector_test VALUES (1, '[1, 2, 3]')"));
  explain_json = VERIFY_RESULT(conn.FetchRow<JsonDocument>(
      "EXPLAIN (ANALYZE, DIST, FORMAT JSON)"
      " SELECT * FROM vector_test ORDER BY embedding <-> '[0, 0, 0]' LIMIT 1"));
  scan_type = VERIFY_RESULT(explain_json.Root()[0]["Plan"]["Node Type"].GetString());
  SCHECK_EQ(scan_type, "Limit",
            IllegalState,
            "Unexpected scan type");
  scan_type = VERIFY_RESULT(explain_json.Root()[0]["Plan"]["Plans"][0]["Node Type"].GetString());
  SCHECK_EQ(scan_type, "Index Scan",
            IllegalState,
            "Unexpected scan type");
  SCHECK_EQ(VERIFY_RESULT(explain_json.Root()[0]["Storage Read Requests"].GetDouble()), 1,
            IllegalState,
            "Unexpected number of storage read requests");

  // Secondary index scan on colocated table and index.
  RETURN_NOT_OK(conn.Execute("CREATE DATABASE colodb WITH colocation = true"));
  conn = VERIFY_RESULT(ConnectToDB("colodb"));
  RETURN_NOT_OK(conn.Execute(
      "CREATE TABLE colo_test (id int PRIMARY KEY, value TEXT)"));
  RETURN_NOT_OK(conn.Execute("CREATE INDEX ON colo_test (value)"));
  RETURN_NOT_OK(conn.Execute("INSERT INTO colo_test VALUES (1, 'hi')"));
  query = "EXPLAIN (ANALYZE, DIST, FORMAT JSON) SELECT * FROM colo_test WHERE value = 'hi'";
  explain_json = VERIFY_RESULT(conn.FetchRow<JsonDocument>(query));
  scan_type = VERIFY_RESULT(explain_json.Root()[0]["Plan"]["Node Type"].GetString());
  SCHECK_EQ(scan_type, "Index Scan",
            IllegalState,
            "Unexpected scan type");
  SCHECK_EQ(VERIFY_RESULT(explain_json.Root()[0]["Storage Read Requests"].GetDouble()), 1,
            IllegalState,
            "Unexpected number of storage read requests");

  // Secondary index scan on colocated table and index on different tablespaces.
  if (is_colocated_with_tablespaces) {
    RETURN_NOT_OK(conn.Execute("DROP INDEX colo_test_value_idx"));
    RETURN_NOT_OK(conn.Execute("CREATE TABLESPACE spc LOCATION '/dne'"));
    RETURN_NOT_OK(conn.Execute("CREATE INDEX ON colo_test (value) TABLESPACE spc"));
    explain_json = VERIFY_RESULT(conn.FetchRow<JsonDocument>(query));
    scan_type = VERIFY_RESULT(explain_json.Root()[0]["Plan"]["Node Type"].GetString());
    SCHECK_EQ(scan_type, "Index Scan",
              IllegalState,
              "Unexpected scan type");
    SCHECK_GT(VERIFY_RESULT(explain_json.Root()[0]["Storage Read Requests"].GetDouble()), 1,
              IllegalState,
              "Unexpected number of storage read requests");
  }

  return Status::OK();
}

class PgLibPqColocatedTablesWithTablespacesOffTest : public PgLibPqTest {
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    const auto flag = "--ysql_yb_enable_colocated_tables_with_tablespaces=false"s;
    options->extra_master_flags.push_back(flag);
    options->extra_tserver_flags.push_back(flag);
  }
};

TEST_F_EX(PgLibPqTest,
          EmbeddedIndexScanOptimizationColocatedWithTablespacesFalse,
          PgLibPqColocatedTablesWithTablespacesOffTest) {
  ASSERT_OK(TestEmbeddedIndexScanOptimization(false));
}

TEST_F(PgLibPqTest, EmbeddedIndexScanOptimizationColocatedWithTablespacesTrue) {
  ASSERT_OK(TestEmbeddedIndexScanOptimization(true));
}

void AssertRows(PGConn *conn, int expected_num_rows) {
  auto res = ASSERT_RESULT(conn->Fetch("SELECT * FROM test"));
  ASSERT_EQ(PQntuples(res.get()), expected_num_rows);
}

TEST_F(PgLibPqTest, InTxnDelete) {
  auto conn = ASSERT_RESULT(Connect());

  ASSERT_OK(conn.Execute("CREATE TABLE test (pk int PRIMARY KEY)"));
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("INSERT INTO test VALUES (1)"));
  ASSERT_NO_FATALS(AssertRows(&conn, 1));
  ASSERT_OK(conn.Execute("DELETE FROM test"));
  ASSERT_NO_FATALS(AssertRows(&conn, 0));
  ASSERT_OK(conn.Execute("INSERT INTO test VALUES (1)"));
  ASSERT_NO_FATALS(AssertRows(&conn, 1));
  ASSERT_OK(conn.Execute("COMMIT"));

  ASSERT_NO_FATALS(AssertRows(&conn, 1));
}

namespace {

void AddSysCatalogTombstoneGcFlags(ExternalMiniClusterOptions* options) {
  // Too little data written by DDLs to flush to SSTs with default memstore size.
  // This helps compaction since compaction only happens on SST files.
  options->extra_master_flags.emplace_back("--memstore_size_mb=1");
  // Increase frequency of compaction.
  options->extra_master_flags.emplace_back("--rocksdb_level0_file_num_compaction_trigger=2");
  // Reduce history retention interval to remove tombstones.
  options->extra_master_flags.emplace_back(
      "--timestamp_syscatalog_history_retention_interval_sec=1");
  options->extra_master_flags.emplace_back("--timestamp_history_retention_interval_sec=1");
}

}  // namespace

class PgLibPqReadFromSysCatalogTest : public PgLibPqTest {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgLibPqTest::UpdateMiniClusterOptions(options);
    options->extra_master_flags.emplace_back(
        "--TEST_get_ysql_catalog_version_from_sys_catalog=true");
    AddSysCatalogTombstoneGcFlags(options);
    // Disable auto analyze for catalog version tests.
    options->extra_tserver_flags.emplace_back("--ysql_enable_auto_analyze=false");
  }

  Status ReadLatestCatalogVersion() {
    auto conn = VERIFY_RESULT(Connect());
    auto client = VERIFY_RESULT(cluster_->CreateClient());

    uint64_t ver_orig = 0;
    RETURN_NOT_OK(client->GetYsqlDBCatalogMasterVersion("postgres", &ver_orig));
    auto enable_inval_messages = VERIFY_RESULT(
        cluster_->tablet_server(0)->GetFlag("ysql_yb_enable_invalidation_messages"));
    auto num_iter = FLAGS_num_iter;
    // When using invalidation messages, each DDL takes longer time to complete
    // because in addition to incrementing the catalog version, it also needs to
    // insert the associated invalidation messages. Reduce the number of iterations
    // to reduce the chance of test timeout.
    if (enable_inval_messages == "true") {
      num_iter /= 1.2;
    }
    LOG(INFO) << "num_iter: " << num_iter;
    const auto deadline = CoarseMonoClock::Now() + 15min;
    for (int i = 1; i <= num_iter; i++) {
      if (CoarseMonoClock::Now() >= deadline) {
        LOG(INFO) << "Ending after " << i - 1 << " iterations to stay within the test time budget";
        break;
      }
      LOG(INFO) << "ITERATION " << i;
      RETURN_NOT_OK(BumpCatalogVersion(1, &conn, i % 2 == 1 ? "NOCREATEDB" : "CREATEDB"));
      LOG(INFO) << "Fetching CatalogVersion. Expecting " << i + ver_orig;
      uint64_t ver = 0;
      RETURN_NOT_OK(client->GetYsqlDBCatalogMasterVersion("postgres", &ver));
      SCHECK_EQ(ver_orig + i, ver, IllegalState, "unexpected master catalog version");
    }
    return Status::OK();
  }
};

TEST_F_EX(PgLibPqTest, StaleMasterReads, PgLibPqReadFromSysCatalogTest) {
  ASSERT_OK(ReadLatestCatalogVersion());
}

// A low max clock skew of 1.5ms is used to trigger the following scenario:
// 1. A write to sys catalog table happens at time T2.
// 2. A read from sys catalog table happens at read time T1 < T2, global limit T3 > T2.
// 3. This causes a read restart error with restart time = safe time = T4 > T3.
// 4. Prevent a case where the read is restarted with read time = T4 and global limit = T3 < T4.
class PgLibPqLowClockSkewTest : public PgLibPqReadFromSysCatalogTest {
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    options->extra_tserver_flags.emplace_back("--max_clock_skew_usec=1500");
    options->extra_master_flags.emplace_back("--max_clock_skew_usec=1500");
    PgLibPqReadFromSysCatalogTest::UpdateMiniClusterOptions(options);
  }
};

TEST_F_EX(PgLibPqTest, MasterRestartReadPastGlobalLimit, PgLibPqLowClockSkewTest) {
  ASSERT_OK(ReadLatestCatalogVersion());
}

TEST_F(PgLibPqTest, CompoundKeyColumnOrder) {
  const string namespace_name = "yugabyte";
  const string table_name = "test";
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.ExecuteFormat(
      "CREATE TABLE $0 (r2 int, r1 int, h int, v2 int, v1 int, primary key (h, r1, r2))",
      table_name));
  auto client = ASSERT_RESULT(cluster_->CreateClient());

  std::string table_id =
      ASSERT_RESULT(GetTableIdByTableName(client.get(), namespace_name, table_name));
  std::shared_ptr<client::YBTableInfo> table_info = std::make_shared<client::YBTableInfo>();
  {
    Synchronizer sync;
    ASSERT_OK(client->GetTableSchemaById(table_id, table_info, sync.AsStatusCallback()));
    ASSERT_OK(sync.Wait());
  }

  const auto& columns = table_info->schema.columns();
  std::array<string, 5> expected_column_names{"h", "r1", "r2", "v2", "v1"};
  ASSERT_EQ(expected_column_names.size(), columns.size());
  for (size_t i = 0; i < expected_column_names.size(); ++i) {
    ASSERT_EQ(columns[i].name(), expected_column_names[i]);
  }
}

TEST_F(PgLibPqTest, BulkCopy) {
  const std::string kTableName = "customer";
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.ExecuteFormat(
      "CREATE TABLE CUSTOMER ( CUSTKEY     INTEGER NOT NULL PRIMARY KEY,\n"
      "                        NAME        VARCHAR(25) NOT NULL,\n"
      "                        ADDRESS     VARCHAR(40) NOT NULL,\n"
      "                        NATIONKEY   INTEGER NOT NULL,\n"
      "                        PHONE       CHAR(15) NOT NULL,\n"
      "                        MKTSEGMENT  CHAR(10) NOT NULL,\n"
      "                        COMMENT     VARCHAR(117) NOT NULL);",
      kTableName));

  constexpr int kNumBatches = 10;
  constexpr int kBatchSize = 1000;

  int customer_key = 0;
  for (int i = 0; i != kNumBatches; ++i) {
    ASSERT_OK(conn.CopyFromStdin(
        kTableName,
        [i, &customer_key](
            PGConn::RowMaker<int32_t, std::string_view, std::string_view, int32_t,
                             std::string_view, std::string_view, std::string_view>& row) {
          for (int j = 0; j != kBatchSize; ++j) {
            ++customer_key;
            row(customer_key,
                Format("Name $0 $1", i, j),
                Format("Address $0 $1", i, j),
                i,
                std::to_string(999999876543210 + customer_key),
                std::to_string(9876543210 + customer_key),
                Format("Comment $0 $1", i, j));
          }
        }));
  }

  LOG(INFO) << "Finished copy";
  for (;;) {
    auto result = conn.FetchRow<PGUint64>(Format("SELECT COUNT(*) FROM $0", kTableName));
    if (result.ok()) {
      auto count = *result;
      LOG(INFO) << "Total count: " << count;
      ASSERT_EQ(count, kNumBatches * kBatchSize);
      break;
    } else {
      auto message = result.status().ToString();
      ASSERT_TRUE(message.find("Snaphost too old") != std::string::npos) << result.status();
    }
  }
}

TEST_F(PgLibPqTest, CatalogManagerMapsTest) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE DATABASE test_db"));
  {
    auto test_conn = ASSERT_RESULT(ConnectToDB("test_db"));
    ASSERT_OK(test_conn.Execute("CREATE TABLE foo (a int PRIMARY KEY)"));
    ASSERT_OK(test_conn.Execute("ALTER TABLE foo RENAME TO bar"));
    ASSERT_OK(test_conn.Execute("ALTER TABLE bar RENAME COLUMN a to b"));
  }
  ASSERT_OK(conn.Execute("ALTER DATABASE test_db RENAME TO test_db_renamed"));

  auto client = ASSERT_RESULT(cluster_->CreateClient());
  Result<bool> result(false);
  result = client->TableExists(client::YBTableName(YQL_DATABASE_PGSQL, "test_db_renamed", "bar"));
  ASSERT_OK(result);
  ASSERT_TRUE(result.get());
  result = client->TableExists(client::YBTableName(YQL_DATABASE_PGSQL, "test_db_renamed", "foo"));
  ASSERT_OK(result);
  ASSERT_FALSE(result.get());
  result = client->NamespaceExists("test_db_renamed", YQL_DATABASE_PGSQL);
  ASSERT_OK(result);
  ASSERT_TRUE(result.get());
  result = client->NamespaceExists("test_db", YQL_DATABASE_PGSQL);
  ASSERT_OK(result);
  ASSERT_FALSE(result.get());

  std::string table_id =
      ASSERT_RESULT(GetTableIdByTableName(client.get(), "test_db_renamed", "bar"));
  std::shared_ptr<client::YBTableInfo> table_info = std::make_shared<client::YBTableInfo>();
  {
    Synchronizer sync;
    ASSERT_OK(client->GetTableSchemaById(table_id, table_info, sync.AsStatusCallback()));
    ASSERT_OK(sync.Wait());
  }
  ASSERT_EQ(table_info->schema.num_columns(), 1);
  ASSERT_EQ(table_info->schema.Column(0).name(), "b");
}

TEST_F(PgLibPqTest, TestSystemTableRollback) {
  auto conn1 = ASSERT_RESULT(Connect());
  ASSERT_OK(conn1.Execute("CREATE TABLE pktable (ptest1 int PRIMARY KEY);"));
  Status s = conn1.Execute("CREATE TABLE fktable (ftest1 inet REFERENCES pktable);");
  LOG(INFO) << "Status of second table creation: " << s;
  auto res = ASSERT_RESULT(conn1.Fetch("SELECT * FROM pg_class WHERE relname='fktable'"));
  ASSERT_EQ(0, PQntuples(res.get()));
}

namespace {

Result<master::TabletLocationsPB> GetLegacyColocatedDBTabletLocations(
    client::YBClient* client,
    std::string database_name,
    PGConn* dummy,
    MonoDelta timeout) {
  const string ns_id =
      VERIFY_RESULT(GetNamespaceIdByNamespaceName(client, database_name));

  google::protobuf::RepeatedPtrField<master::TabletLocationsPB> tablets;

  // Get TabletLocations for the colocated tablet.
  RETURN_NOT_OK(WaitFor(
      [&]() -> Result<bool> {
        Status s = client->GetTabletsFromTableId(
            GetColocatedDbParentTableId(ns_id),
            0 /* max_tablets */,
            &tablets);
        if (s.ok()) {
          return tablets.size() == 1;
        } else if (s.IsNotFound()) {
          return false;
        } else {
          return s;
        }
      },
      timeout,
      "wait for colocated parent tablet"));

  return tablets[0];
}

struct TableGroupInfo {
  Oid oid;
  std::string id;
  TabletId tablet_id;
  std::shared_ptr<client::YBTable> table;
};

Result<TableId> GetColocationOrTablegroupParentTableId(
    client::YBClient* client,
    const std::string& database_name,
    const std::string& tablegroup_id) {
  master::GetNamespaceInfoResponsePB resp;
  Status s = client->GetNamespaceInfo(database_name, YQL_DATABASE_PGSQL, &resp);
  if (!s.ok()) {
    return s;
  }

  TableId parent_table_id;
  if (resp.colocated())
    parent_table_id = GetColocationParentTableId(tablegroup_id);
  else
    parent_table_id = GetTablegroupParentTableId(tablegroup_id);

  return parent_table_id;
}

Result<master::TabletLocationsPB> GetTablegroupTabletLocations(
    client::YBClient* client,
    std::string database_name,
    std::string tablegroup_id,
    MonoDelta timeout) {
  google::protobuf::RepeatedPtrField<master::TabletLocationsPB> tablets;

  bool exists = VERIFY_RESULT(client->TablegroupExists(database_name, tablegroup_id));
  if (!exists) {
    return STATUS(NotFound, "tablegroup does not exist");
  }

  TableId parent_table_id = VERIFY_RESULT(GetColocationOrTablegroupParentTableId(client,
                                                                                 database_name,
                                                                                 tablegroup_id));
  // Get TabletLocations for the tablegroup tablet.
  RETURN_NOT_OK(WaitFor(
      [&]() -> Result<bool> {
        Status s = client->GetTabletsFromTableId(
            parent_table_id,
            0 /* max_tablets */,
            &tablets);
        if (s.ok()) {
          return tablets.size() == 1;
        } else if (s.IsNotFound()) {
          return false;
        } else {
          return s;
        }
      },
      timeout,
      "wait for tablegroup parent tablet"));
  return tablets[0];
}

Result<TableGroupInfo> SelectTablegroup(
    client::YBClient* client, PGConn* conn, const std::string& database_name,
    const std::string& group_name) {
  TableGroupInfo group_info;
  const auto database_oid = VERIFY_RESULT(GetDatabaseOid(conn, database_name));
  group_info.oid = VERIFY_RESULT(conn->FetchRow<PGOid>(
      Format("SELECT oid FROM pg_yb_tablegroup WHERE grpname=\'$0\'", group_name)));

  group_info.id = GetPgsqlTablegroupId(database_oid, group_info.oid);
  group_info.tablet_id = VERIFY_RESULT(GetTablegroupTabletLocations(
      client,
      database_name,
      group_info.id,
      30s))
    .tablet_id();
  TableId parent_table_id = VERIFY_RESULT(GetColocationOrTablegroupParentTableId(client,
                                                                                 database_name,
                                                                                 group_info.id));
  group_info.table = VERIFY_RESULT(client->OpenTable(parent_table_id));
  SCHECK(VERIFY_RESULT(client->TablegroupExists(database_name, group_info.id)),
         InternalError,
         "YBClient::TablegroupExists couldn't find a tablegroup!");
  return group_info;
}

Result<master::TabletLocationsPB>
    GetColocatedDbDefaultTablegroupTabletLocations(
    client::YBClient* client,
    std::string database_name,
    PGConn* conn,
    MonoDelta timeout) {
  // For a colocated database, its default underlying tablegroup is
  // called "default".
  const auto tablegroup =
      VERIFY_RESULT(SelectTablegroup(client, conn, database_name, "default"));

  // Get TabletLocations for the default tablegroup tablet.
  return GetTablegroupTabletLocations(client, database_name, tablegroup.id,
                                      timeout);
}

} // namespace

void PgLibPqTest::CreateDatabaseWithTablegroup(
    const string database_name, const string tablegroup_name, yb::pgwrapper::PGConn* conn) {
  ASSERT_OK(conn->ExecuteFormat("CREATE DATABASE $0", database_name));
  *conn = ASSERT_RESULT(ConnectToDB(database_name));
  ASSERT_OK(conn->ExecuteFormat("CREATE TABLEGROUP $0", tablegroup_name));
}

void PgLibPqTest::TestTableColocation(GetParentTableTabletLocation getParentTableTabletLocation) {
  auto client = ASSERT_RESULT(cluster_->CreateClient());
  const string kDatabaseName = "test_db";
  google::protobuf::RepeatedPtrField<master::TabletLocationsPB> tablets;
  google::protobuf::RepeatedPtrField<master::TabletLocationsPB> tablets_bar_index;

  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.ExecuteFormat("CREATE DATABASE $0 WITH colocation = true", kDatabaseName));
  conn = ASSERT_RESULT(ConnectToDB(kDatabaseName));

  // Create a range partition table, the table should share the tablet with the parent table.
  ASSERT_OK(conn.Execute("CREATE TABLE foo (a INT, PRIMARY KEY (a ASC))"));
  auto table_id = ASSERT_RESULT(GetTableIdByTableName(client.get(), kDatabaseName, "foo"));
  ASSERT_OK(client->GetTabletsFromTableId(table_id, 0, &tablets));
  // A parent table of default tablegroup with one tablet should be created when the first
  // colocated table is created in a colocated database.
  const auto colocated_tablet_locations =
      ASSERT_RESULT(getParentTableTabletLocation(client.get(), kDatabaseName,
                                                                   &conn, 30s));
  const auto colocated_tablet_id = colocated_tablet_locations.tablet_id();
  const auto colocated_table = ASSERT_RESULT(client->OpenTable(
      colocated_tablet_locations.table_id()));
  ASSERT_EQ(tablets.size(), 1);
  ASSERT_EQ(tablets[0].tablet_id(), colocated_tablet_id);

  // Create a colocated index table.
  ASSERT_OK(conn.Execute("CREATE INDEX foo_index1 ON foo (a)"));
  table_id = ASSERT_RESULT(GetTableIdByTableName(client.get(), kDatabaseName, "foo_index1"));
  ASSERT_OK(client->GetTabletsFromTableId(table_id, 0, &tablets));
  ASSERT_EQ(tablets.size(), 1);
  ASSERT_EQ(tablets[0].tablet_id(), colocated_tablet_id);

  // Create a hash partition table and opt out of using the parent tablet.
  ASSERT_OK(conn.Execute("CREATE TABLE bar (a INT) WITH (colocation = false)"));
  table_id = ASSERT_RESULT(GetTableIdByTableName(client.get(), kDatabaseName, "bar"));
  ASSERT_OK(client->GetTabletsFromTableId(table_id, 0, &tablets));
  for (auto& tablet : tablets) {
    ASSERT_NE(tablet.tablet_id(), colocated_tablet_id);
  }

  // Create an index on the non-colocated table. The index should follow the table and opt out of
  // colocation.
  ASSERT_OK(conn.Execute("CREATE INDEX bar_index ON bar (a)"));
  table_id = ASSERT_RESULT(GetTableIdByTableName(client.get(), kDatabaseName, "bar_index"));
  const auto table_bar_index = ASSERT_RESULT(client->OpenTable(table_id));
  ASSERT_OK(client->GetTabletsFromTableId(table_id, 0, &tablets));
  for (auto& tablet : tablets) {
    ASSERT_NE(tablet.tablet_id(), colocated_tablet_id);
  }
  tablets_bar_index.Swap(&tablets);

  // Create a range partition table without specifying primary key.
  ASSERT_OK(conn.Execute("CREATE TABLE baz (a INT)"));
  table_id = ASSERT_RESULT(GetTableIdByTableName(client.get(), kDatabaseName, "baz"));
  ASSERT_OK(client->GetTabletsFromTableId(table_id, 0, &tablets));
  ASSERT_EQ(tablets.size(), 1);
  ASSERT_EQ(tablets[0].tablet_id(), colocated_tablet_id);

  // Create another table and index.
  ASSERT_OK(conn.Execute("CREATE TABLE qux (a INT, PRIMARY KEY (a ASC)) WITH (colocation = true)"));
  ASSERT_OK(conn.Execute("CREATE INDEX qux_index ON qux (a)"));
  table_id = ASSERT_RESULT(GetTableIdByTableName(client.get(), kDatabaseName, "qux_index"));
  ASSERT_OK(client->GetTabletsFromTableId(table_id, 0, &tablets));

  // Drop a table in the parent tablet.
  ASSERT_OK(conn.Execute("DROP TABLE qux"));
  ASSERT_FALSE(ASSERT_RESULT(
        client->TableExists(client::YBTableName(YQL_DATABASE_PGSQL, kDatabaseName, "qux"))));
  ASSERT_FALSE(ASSERT_RESULT(
        client->TableExists(client::YBTableName(YQL_DATABASE_PGSQL, kDatabaseName, "qux_index"))));

  // Drop a table that is opted out.
  ASSERT_OK(conn.Execute("DROP TABLE bar"));
  ASSERT_FALSE(ASSERT_RESULT(
        client->TableExists(client::YBTableName(YQL_DATABASE_PGSQL, kDatabaseName, "bar"))));
  ASSERT_FALSE(ASSERT_RESULT(
        client->TableExists(client::YBTableName(YQL_DATABASE_PGSQL, kDatabaseName, "bar_index"))));

  // The tablets for bar_index should be deleted.
  std::vector<bool> tablet_founds(tablets_bar_index.size(), true);
  std::vector<promise_future_pair> tablet_promises_futures(tablets_bar_index.size());
  ASSERT_OK(WaitFor(
      [&] {
        for (int i = 0; i < tablets_bar_index.size(); ++i) {
          tablet_promises_futures[i].second = tablet_promises_futures[i].first.get_future();
          client->LookupTabletById(
              tablets_bar_index[i].tablet_id(),
              table_bar_index,
              master::IncludeHidden::kFalse,
              master::IncludeDeleted::kFalse,
              CoarseMonoClock::Now() + 30s,
              [&, i](const Result<client::internal::RemoteTabletPtr>& result) {
                tablet_promises_futures[i].first.set_value(result);
              },
              client::UseCache::kFalse);
        }
        for (int i = 0; i < tablets_bar_index.size(); ++i) {
          tablet_founds[i] = tablet_promises_futures[i].second.get().ok();
        }
        return std::all_of(
            tablet_founds.cbegin(),
            tablet_founds.cend(),
            [](bool tablet_found) {
              return !tablet_found;
            });
      },
      30s, "Drop table opted out of colocation"));

  // Drop the database.
  conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.ExecuteFormat("DROP DATABASE $0", kDatabaseName));
  ASSERT_FALSE(ASSERT_RESULT(client->NamespaceExists(kDatabaseName, YQL_DATABASE_PGSQL)));
  ASSERT_FALSE(ASSERT_RESULT(
        client->TableExists(client::YBTableName(YQL_DATABASE_PGSQL, kDatabaseName, "foo"))));
  ASSERT_FALSE(ASSERT_RESULT(
        client->TableExists(client::YBTableName(YQL_DATABASE_PGSQL, kDatabaseName, "foo_index1"))));

  // The colocation tablet should be deleted.
  bool tablet_found = true;
  promise<Result<client::internal::RemoteTabletPtr>> tablet_promise;
  auto tablet_future = tablet_promise.get_future();
  ASSERT_OK(WaitFor(
      [&] {
        client->LookupTabletById(
            colocated_tablet_id,
            colocated_table,
            master::IncludeHidden::kFalse,
            master::IncludeDeleted::kFalse,
            CoarseMonoClock::Now() + 30s,
            [&](const Result<client::internal::RemoteTabletPtr>& result) {
              tablet_promise.set_value(result);
            },
            client::UseCache::kFalse);
        tablet_found = tablet_future.get().ok();
        return !tablet_found;
      },
      30s, "Drop colocated database"));
}

TEST_F(PgLibPqTest, TableColocation) {
  TestTableColocation(GetColocatedDbDefaultTablegroupTabletLocations);
}

class PgLibPqTableColocationEnabledByDefaultTest : public PgLibPqTest {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgLibPqTest::UpdateMiniClusterOptions(options);
    // Enable colocation by default on the cluster.
    options->extra_tserver_flags.emplace_back("--ysql_colocate_database_by_default=true");
  }
};

void PgLibPqTest::TestTableColocationEnabledByDefault(
    GetParentTableTabletLocation getParentTableTabletLocation) {
  auto client = ASSERT_RESULT(cluster_->CreateClient());
  const string kDatabaseNameColocatedByDefault = "test_db_colocated_by_default";
  const string kDatabaseNameColocatedExplicitly = "test_db_colocated_explicitly";
  const string kDatabaseNameNotColocated = "test_db_not_colocated";
  google::protobuf::RepeatedPtrField<master::TabletLocationsPB> tablets;
  google::protobuf::RepeatedPtrField<master::TabletLocationsPB> foo_tablets;
  google::protobuf::RepeatedPtrField<master::TabletLocationsPB> bar_tablets;

  auto conn = ASSERT_RESULT(Connect());

  // Database without specifying colocation value must be created with colocation = true.
  ASSERT_OK(conn.ExecuteFormat("CREATE DATABASE $0", kDatabaseNameColocatedByDefault));
  conn = ASSERT_RESULT(ConnectToDB(kDatabaseNameColocatedByDefault));
  // Create a range partition table, the table should share the tablet with the parent table.
  ASSERT_OK(conn.Execute("CREATE TABLE foo (a INT, PRIMARY KEY (a ASC))"));

  // A parent table with one tablet should be created.
  auto colocated_tablet_locations = ASSERT_RESULT(
      getParentTableTabletLocation(client.get(), kDatabaseNameColocatedByDefault, &conn, 30s));
  auto colocated_tablet_id = colocated_tablet_locations.tablet_id();
  auto colocated_table = ASSERT_RESULT(client->OpenTable(colocated_tablet_locations.table_id()));
  ASSERT_TRUE(colocated_table->colocated());

  auto table_id =
      ASSERT_RESULT(GetTableIdByTableName(client.get(), kDatabaseNameColocatedByDefault, "foo"));
  ASSERT_OK(client->GetTabletsFromTableId(table_id, 0, &tablets));
  ASSERT_EQ(tablets.size(), 1);
  ASSERT_EQ(tablets[0].tablet_id(), colocated_tablet_id);

  // Create a colocated index table.
  ASSERT_OK(conn.Execute("CREATE INDEX foo_index ON foo (a)"));
  table_id = ASSERT_RESULT(
      GetTableIdByTableName(client.get(), kDatabaseNameColocatedByDefault, "foo_index"));
  ASSERT_OK(client->GetTabletsFromTableId(table_id, 0, &tablets));
  ASSERT_EQ(tablets.size(), 1);
  ASSERT_EQ(tablets[0].tablet_id(), colocated_tablet_id);

  // A table should be able to opt out of colocation.
  ASSERT_OK(conn.Execute(
      "CREATE TABLE foo_non_colocated (a INT, PRIMARY KEY (a ASC)) WITH (colocation = false)"));
  table_id = ASSERT_RESULT(
      GetTableIdByTableName(client.get(), kDatabaseNameColocatedByDefault, "foo_non_colocated"));
  ASSERT_OK(client->GetTabletsFromTableId(table_id, 0, &tablets));
  for (auto& tablet : tablets) {
    ASSERT_NE(tablet.tablet_id(), colocated_tablet_id);
  }

  // Database which explicitly specifies colocation = true should work as expected.
  ASSERT_OK(conn.ExecuteFormat(
      "CREATE DATABASE $0 WITH colocation = true", kDatabaseNameColocatedExplicitly));
  conn = ASSERT_RESULT(ConnectToDB(kDatabaseNameColocatedExplicitly));
  // Create a range partition table, the table should share the tablet with the parent table.
  ASSERT_OK(conn.Execute("CREATE TABLE foo (a INT, PRIMARY KEY (a ASC))"));

  // A parent table with one tablet should be created.
  colocated_tablet_locations = ASSERT_RESULT(
      getParentTableTabletLocation(client.get(), kDatabaseNameColocatedExplicitly, &conn, 30s));
  colocated_tablet_id = colocated_tablet_locations.tablet_id();
  colocated_table = ASSERT_RESULT(client->OpenTable(colocated_tablet_locations.table_id()));
  ASSERT_TRUE(colocated_table->colocated());

  table_id =
      ASSERT_RESULT(GetTableIdByTableName(client.get(), kDatabaseNameColocatedExplicitly,
      "foo"));
  ASSERT_OK(client->GetTabletsFromTableId(table_id, 0, &tablets));
  ASSERT_EQ(tablets.size(), 1);
  ASSERT_EQ(tablets[0].tablet_id(), colocated_tablet_id);

  // Database which explicitly opts out of colocation must work as expected.
  ASSERT_OK(
      conn.ExecuteFormat("CREATE DATABASE $0 WITH colocation = false",
      kDatabaseNameNotColocated));
  conn = ASSERT_RESULT(ConnectToDB(kDatabaseNameNotColocated));

  // Create two tables which shouldn't share the same tablet.
  ASSERT_OK(conn.Execute("CREATE TABLE foo (a INT, PRIMARY KEY (a ASC))"));
  ASSERT_OK(conn.Execute("CREATE TABLE bar (b INT)"));
  auto table_id_foo =
      ASSERT_RESULT(GetTableIdByTableName(client.get(), kDatabaseNameNotColocated, "foo"));
  auto table_id_bar =
      ASSERT_RESULT(GetTableIdByTableName(client.get(), kDatabaseNameNotColocated, "bar"));
  ASSERT_OK(client->GetTabletsFromTableId(table_id_foo, 0, &foo_tablets));
  ASSERT_OK(client->GetTabletsFromTableId(table_id_bar, 0, &bar_tablets));
  ASSERT_EQ(foo_tablets.size(), 1);
  for (auto& tablet : bar_tablets) {
    ASSERT_NE(tablet.tablet_id(), foo_tablets[0].tablet_id());
  }
}

TEST_F_EX(
    PgLibPqTest, TableColocationEnabledByDefault,
    PgLibPqTableColocationEnabledByDefaultTest) {
  TestTableColocationEnabledByDefault(GetColocatedDbDefaultTablegroupTabletLocations);
}

void PgLibPqTest::PerformSimultaneousTxnsAndVerifyConflicts(
    const string database_name, bool colocated, const string tablegroup_name,
    const string query_statement) {
  auto conn1 = ASSERT_RESULT(SetHighPriTxn(ConnectToDB(database_name)));
  auto conn2 = ASSERT_RESULT(SetLowPriTxn(ConnectToDB(database_name)));

  if (colocated) {
    ASSERT_OK(conn1.ExecuteFormat("CREATE TABLE t (a INT, PRIMARY KEY (a ASC))"));
  } else {
    ASSERT_OK(conn1.ExecuteFormat(
        "CREATE TABLE t (a INT, PRIMARY KEY (a ASC)) TABLEGROUP $0", tablegroup_name));
  }

  ASSERT_OK(conn1.Execute("INSERT INTO t(a) VALUES(1)"));

  // From conn1, select the row in UPDATE row lock mode. From conn2, delete the row.
  // Ensure that conn1's transaction will detect a conflict at the time of commit.
  ASSERT_OK(conn1.StartTransaction(IsolationLevel::SERIALIZABLE_ISOLATION));
  auto res = ASSERT_RESULT(conn1.Fetch(query_statement));
  ASSERT_EQ(PQntuples(res.get()), 1);

  ASSERT_OK(conn2.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  auto status = conn2.Execute("DELETE FROM t WHERE a = 1");
  ASSERT_TRUE(IsSerializeAccessError(status)) <<  status;
  ASSERT_STR_CONTAINS(status.ToString(), "conflicts with higher priority transaction");

  ASSERT_OK(conn1.CommitTransaction());
  ASSERT_OK(conn2.CommitTransaction());

  // Ensure that reads to separate tables in a colocated database/tablegroup do not conflict.
  if (colocated) {
    ASSERT_OK(conn1.ExecuteFormat("CREATE TABLE t2 (a INT, PRIMARY KEY (a ASC))"));
  } else {
    ASSERT_OK(conn1.ExecuteFormat(
        "CREATE TABLE t2 (a INT, PRIMARY KEY (a ASC)) TABLEGROUP $0", tablegroup_name));
  }

  ASSERT_OK(conn1.Execute("INSERT INTO t2(a) VALUES(1)"));

  ASSERT_OK(conn1.StartTransaction(IsolationLevel::SERIALIZABLE_ISOLATION));
  ASSERT_OK(conn2.StartTransaction(IsolationLevel::SERIALIZABLE_ISOLATION));

  ASSERT_OK(conn1.FetchRow<int32_t>("SELECT * FROM t FOR UPDATE"));
  ASSERT_OK(conn2.FetchRow<int32_t>("SELECT * FROM t2 FOR UPDATE"));

  ASSERT_OK(conn1.CommitTransaction());
  ASSERT_OK(conn2.CommitTransaction());
}

// Test for ensuring that transaction conflicts work as expected for colocated tables.
// Related to https://github.com/yugabyte/yugabyte-db/issues/3251.
TEST_F_EX(PgLibPqTest, TxnConflictsForColocatedTables, PgLibPqFailOnConflictTest) {
  auto conn = ASSERT_RESULT(Connect());
  const string database_name = "test_db";
  ASSERT_OK(conn.ExecuteFormat("CREATE DATABASE $0 WITH colocation = true", database_name));
  PerformSimultaneousTxnsAndVerifyConflicts("test_db" /* database_name */, /*colocated=*/true);
}

// Test for ensuring that transaction conflicts work as expected for Tablegroups.
TEST_F_EX(PgLibPqTest, TxnConflictsForTablegroups, PgLibPqFailOnConflictTest) {
  auto conn = ASSERT_RESULT(Connect());
  CreateDatabaseWithTablegroup(
      "test_db" /* database_name */, "test_tgroup" /* tablegroup_name */, &conn);
  PerformSimultaneousTxnsAndVerifyConflicts(
      "test_db" /* database_name */,
      true, /* colocated */
      "test_tgroup" /* tablegroup_name */);
}

// Test for ensuring that transaction conflicts work as expected for Tablegroups, where the SELECT
// is done with pg_hint_plan to use YB Sequential Scan.
TEST_F_EX(PgLibPqTest, TxnConflictsForTablegroupsYbSeq, PgLibPqFailOnConflictTest) {
  auto conn = ASSERT_RESULT(Connect());
  CreateDatabaseWithTablegroup(
      "test_db" /* database_name */, "test_tgroup" /* tablegroup_name */, &conn);
  PerformSimultaneousTxnsAndVerifyConflicts(
      "test_db" /* database_name */, true, /* colocated */
      "test_tgroup" /* tablegroup_name */,
      "/*+ SeqScan(t) */ SELECT * FROM t FOR UPDATE" /* query_statement */);
}

// Test for ensuring that transaction conflicts work as expected for Tablegroups, where the SELECT
// is done with an ORDER BY clause.
TEST_F_EX(PgLibPqTest, TxnConflictsForTablegroupsOrdered, PgLibPqFailOnConflictTest) {
  auto conn = ASSERT_RESULT(Connect());
  CreateDatabaseWithTablegroup(
      "test_db" /* database_name */, "test_tgroup" /* tablegroup_name */, &conn);
  PerformSimultaneousTxnsAndVerifyConflicts(
      "test_db" /* database_name */, true, /* colocated */
      "test_tgroup" /* tablegroup_name */,
      "SELECT * FROM t ORDER BY a FOR UPDATE" /* query_statement */);
}

Result<PGConn> PgLibPqTest::RestartTSAndConnectToPostgres(
    int ts_idx, const std::string& db_name) {
  cluster_->tablet_server(ts_idx)->Shutdown();

  LOG(INFO) << "Restart tserver " << ts_idx;
  RETURN_NOT_OK(cluster_->tablet_server(ts_idx)->Restart());
  RETURN_NOT_OK(cluster_->WaitForTabletsRunning(cluster_->tablet_server(ts_idx),
      MonoDelta::FromSeconds(60 * kTimeMultiplier)));

  pg_ts = cluster_->tablet_server(ts_idx);
  return ConnectToDB(db_name);
}

void PgLibPqTest::FlushTablesAndCreateData(
    const string database_name,
    const int timeout_secs,
    bool colocated,
    const string tablegroup_name) {
  auto client = ASSERT_RESULT(cluster_->CreateClient());
  PGConn conn_new = ASSERT_RESULT(ConnectToDB(database_name));
  if (colocated) {
    ASSERT_OK(conn_new.Execute("CREATE TABLE foo (i int)"));
  } else {
    ASSERT_OK(conn_new.ExecuteFormat("CREATE TABLE foo (i int) tablegroup $0", tablegroup_name));
  }
  ASSERT_OK(conn_new.Execute("INSERT INTO foo VALUES (10)"));

  // Flush tablets; requests from here on will be replayed from the WAL during bootstrap.
  auto table_id = ASSERT_RESULT(GetTableIdByTableName(client.get(), database_name, "foo"));
  ASSERT_OK(client->FlushTables({table_id}, MonoDelta::FromSeconds(timeout_secs)));

  // ALTER requires foo's table id to be in the TS raft metadata
  ASSERT_OK(conn_new.Execute("ALTER TABLE foo ADD c char"));
  ASSERT_OK(conn_new.Execute("ALTER TABLE foo RENAME COLUMN c to d"));
  // but DROP will remove foo's table id from the TS raft metadata
  ASSERT_OK(conn_new.Execute("DROP TABLE foo"));
  ASSERT_OK(conn_new.Execute("CREATE TABLE bar (c char)"));
}

void PgLibPqTest::FlushTablesAndPerformBootstrap(
    const string database_name,
    const int timeout_secs,
    bool colocated,
    const bool test_backward_compatibility,
    const string tablegroup_name) {

  FlushTablesAndCreateData(database_name, timeout_secs, colocated, tablegroup_name);
  {
    // Restart a TS that serves this tablet so we do a local bootstrap and replay WAL files.
    // Ensure we don't crash here due to missing table info in metadata when replaying the ALTER.
    auto conn_after = ASSERT_RESULT(RestartTSAndConnectToPostgres(0, database_name));
    auto res = ASSERT_RESULT(conn_after.FetchRow<int64_t>("SELECT COUNT(*) FROM bar"));
    ASSERT_EQ(res, 0);
  }

  // Subsequent bootstraps should have the last_flushed_change_metadata_op_id set but
  // they should also not crash.
  if (test_backward_compatibility) {
    ASSERT_OK(cluster_->SetFlagOnTServers("TEST_invalidate_last_change_metadata_op", "false"));
    {
      auto conn_after = ASSERT_RESULT(RestartTSAndConnectToPostgres(0, database_name));
      auto res = ASSERT_RESULT(conn_after.FetchRow<int64_t>("SELECT COUNT(*) FROM bar"));
      ASSERT_EQ(res, 0);

      ASSERT_OK(conn_after.Execute("CREATE TABLE bar2 (c char)"));
      ASSERT_OK(conn_after.Execute("ALTER TABLE bar2 RENAME COLUMN c to d"));
    }
    auto conn_after = ASSERT_RESULT(RestartTSAndConnectToPostgres(0, database_name));

    auto res = ASSERT_RESULT(conn_after.FetchRow<int64_t>("SELECT COUNT(*) FROM bar"));
    ASSERT_EQ(res, 0);
    res = ASSERT_RESULT(conn_after.FetchRow<int64_t>("SELECT COUNT(*) FROM bar2"));
    ASSERT_EQ(res, 0);
  }
}

// Ensure tablet bootstrap doesn't crash when replaying change metadata operations
// for a deleted colocated table. This is a regression test for #6096.
TEST_F(PgLibPqTest, ReplayDeletedTableInColocatedDB) {
  const string database_name = "test_db";
  {
    PGConn conn = ASSERT_RESULT(Connect());
    ASSERT_OK(conn.ExecuteFormat("CREATE DATABASE $0 WITH colocated = true", database_name));
  }
  FlushTablesAndPerformBootstrap(
      database_name /* database_name */, 30 /* timeout_secs */,
      true /* colocated */, false /* test_backward_compatibility */);
}

// Ensure tablet bootstrap doesn't crash when replaying change metadata operations
// for a deleted colocated table after an upgrade from older versions.
TEST_F(PgLibPqTest, ReplayDeletedTableInColocatedDBPostUpgrade) {
  ASSERT_OK(cluster_->SetFlagOnTServers("TEST_invalidate_last_change_metadata_op", "true"));
  const string database_name = "test_db";
  {
    PGConn conn = ASSERT_RESULT(Connect());
    ASSERT_OK(conn.ExecuteFormat("CREATE DATABASE $0 WITH colocated = true", database_name));
  }
  FlushTablesAndPerformBootstrap(
      database_name /* database_name */, 30 /* timeout_secs */,
      true /* colocated */, true /* test_backward_compatibility */);
}

// Ensure tablet bootstrap doesn't crash when replaying change metadata operations
// for a deleted tabelgroup.
TEST_F(PgLibPqTest, ReplayDeletedTableInTablegroups) {
  PGConn conn = ASSERT_RESULT(Connect());
  CreateDatabaseWithTablegroup(
      "test_db" /* database_name */, "test_tgroup" /* tablegroup_name */, &conn);
  FlushTablesAndPerformBootstrap(
      "test_db" /* database_name */,
      30 /* timeout_secs */,
      true /* colocated */,
      false /* test_backward_compatibility */,
      "test_tgroup" /* tablegroup_name */);
}

class PgLibPqDuplicateClientCreateTableTest : public PgLibPqTest {
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    options->extra_tserver_flags.push_back("--TEST_duplicate_create_table_request=true");
    options->extra_tserver_flags.push_back(Format("--yb_client_admin_operation_timeout_sec=$0",
                                                  30));
  }

  void SetUp() override {
    // Skip in TSAN as InitDB times out.
    YB_SKIP_TEST_IN_TSAN();
    PgLibPqTest::SetUp();
  }
};

Status PgLibPqTest::TestDuplicateCreateTableRequest(PGConn conn) {
  RETURN_NOT_OK(conn.Execute("CREATE TABLE tbl (k int primary key)"));
  RETURN_NOT_OK(conn.Execute("INSERT INTO tbl VALUES (1)"));
  const int k = VERIFY_RESULT(conn.FetchRow<int32_t>("SELECT * FROM tbl"));
  SCHECK_EQ(k, 1, IllegalState, "wrong result");

  return Status::OK();
}

Result<string> PgLibPqTest::GetSchemaName(const string& relname, PGConn* conn) {
  return conn->FetchRow<std::string>(Format(
      "SELECT nspname FROM pg_class JOIN pg_namespace "
      "ON pg_class.relnamespace = pg_namespace.oid WHERE relname = '$0'",
      relname));
}

// Ensure if client sends out duplicate create table requests, one create table request can
// succeed and the other create table request should fail.
TEST_F_EX(PgLibPqTest, DuplicateCreateTableRequest, PgLibPqDuplicateClientCreateTableTest) {
  ASSERT_OK(TestDuplicateCreateTableRequest(ASSERT_RESULT(Connect())));
}

// Ensure if client sends out duplicate create table requests, one create table request can
// succeed and the other create table request should fail in a colocated database.
TEST_F_EX(PgLibPqTest, DuplicateCreateTableRequestInColocatedDB,
          PgLibPqDuplicateClientCreateTableTest) {
  const string database_name = "col_db";
  PGConn conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.ExecuteFormat("CREATE DATABASE $0 WITH COLOCATION = true", database_name));
  ASSERT_OK(TestDuplicateCreateTableRequest(ASSERT_RESULT(ConnectToDB(database_name))));
}


class PgLibPqRbsTests : public PgLibPqTest {
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    // colocated database.
    options->extra_master_flags.emplace_back("--ysql_legacy_colocated_database_creation=false");
    options->extra_master_flags.emplace_back("--tserver_unresponsive_timeout_ms=2000");
    options->extra_tserver_flags.emplace_back("--follower_unavailable_considered_failed_sec=5");
    options->extra_tserver_flags.emplace_back("--skip_flushed_entries=false");
  }
};

TEST_F(PgLibPqRbsTests, YB_DISABLE_TEST_IN_TSAN(ReplayRemoteBootstrappedTablet)) {
  const string database_name = "test_db";
  {
    PGConn conn = ASSERT_RESULT(Connect());
    ASSERT_OK(conn.ExecuteFormat("CREATE DATABASE $0 WITH colocated = true", database_name));
  }
  FlushTablesAndCreateData(
      database_name /* database_name */, 30 /* timeout_secs */, /*colocated=*/true);

  // Stop a tserver and wait for it to be removed from quorum.
  cluster_->tablet_server(2)->Shutdown();

  auto client = ASSERT_RESULT(cluster_->CreateClient());
  master::NamespaceIdentifierPB filter;
  client::YBTableName table_name;
  filter.set_database_type(YQLDatabase::YQL_DATABASE_PGSQL);
  filter.set_name(database_name);
  auto tables = ASSERT_RESULT(client->ListUserTables(filter));
  for (const auto& table : tables) {
    if (table.table_name() == "bar") {
      LOG(INFO) << "Complete table details for bar table " << table.ToString();
      table_name = table;
    }
  }

  master::TabletLocationsPB colocated_tablet;
  ASSERT_OK(WaitFor([&]() -> Result<bool> {
    google::protobuf::RepeatedPtrField<yb::master::TabletLocationsPB> tablets;
    RETURN_NOT_OK(client->GetTablets(
        table_name, -1, &tablets, /* partition_list_version =*/ nullptr,
        RequireTabletsRunning::kTrue));
    EXPECT_EQ(tablets.size(), 1);
    colocated_tablet = tablets[0];
    LOG(INFO) << "Got tablet " << colocated_tablet.ShortDebugString();
    return colocated_tablet.replicas_size() == 2;
  }, 60s * kTimeMultiplier, "wait for replica count to become 2"));

  // Add a tserver, it should get remote bootstrapped and not crash.
  ASSERT_OK(cluster_->AddTabletServer(ExternalMiniClusterOptions::kDefaultStartCqlProxy, {}));

  ASSERT_OK(WaitFor([&]() -> Result<bool> {
    auto tablets = VERIFY_RESULT(cluster_->GetTablets(cluster_->tablet_server(3)));
    bool found = false;
    for (const auto& tablet : tablets) {
      if (tablet.tablet_id() == colocated_tablet.tablet_id()) {
        LOG(INFO) << "Found tablet " << tablet.ShortDebugString();
        found = true;
        break;
      }
    }
    return found;
  }, 60s * kTimeMultiplier, "Wait for tablet to be present on tserver"));
}

class PgLibPqTest3Masters: public PgLibPqTest {
  int GetNumMasters() const override {
    return 3;
  }
};

TEST_F(PgLibPqTest3Masters, TabletBootstrapReplayChangeMetadataOp) {
  const std::string kDatabaseName = "testdb";

  // Get details about a master that is not the leader.
  auto follower_idx = ASSERT_RESULT(cluster_->GetFirstNonLeaderMasterIndex());
  std::string follower_uuid = cluster_->master(follower_idx)->uuid();

  // Set flag to skip apply on this follower.
  ASSERT_OK(cluster_->SetFlag(
      cluster_->master(follower_idx), "TEST_ignore_apply_change_metadata_on_followers", "true"));

  // Now create a database. This will trigger a bunch of ADD_TABLE change metadata
  // operations for the pg system tables which will only get applied on the leader
  // and 1 follower and not on the other follower due to the flag.
  PGConn conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.ExecuteFormat("CREATE DATABASE $0", kDatabaseName));
  LOG(INFO) << "Database created successfully";

  // Reset the flag.
  ASSERT_OK(cluster_->SetFlag(
      cluster_->master(follower_idx), "TEST_ignore_apply_change_metadata_on_followers", "false"));

  // Shutdown and restart this follower now. During tablet bootstrap it should apply
  // these ADD_TABLE change metadata operations thus rebuilding state of the created
  // database completely and correctly.
  cluster_->master(follower_idx)->Shutdown();
  ASSERT_OK(cluster_->master(follower_idx)->Restart());
  LOG(INFO) << follower_idx << " has been restarted";

  // Wait for this master to join back the cluster.
  SleepFor(MonoDelta::FromSeconds(2 * kTimeMultiplier));

  // Stepdown the leader to this follower. If the above tablet bootstrap replayed
  // everything correctly, the created database should be usable now.
  ASSERT_OK(cluster_->StepDownMasterLeaderAndWaitForNewLeader(follower_uuid));
  LOG(INFO) << follower_idx << " is the leader";

  // Try to connect to the new db and issue a few commands.
  PGConn conn_new = ASSERT_RESULT(ConnectToDB(kDatabaseName));
  ASSERT_OK(conn_new.Execute("CREATE TABLE foo (i int)"));
  ASSERT_OK(conn_new.Execute("INSERT INTO foo VALUES (10)"));
}

class PgLibPqTablegroupTest : public PgLibPqTest {
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    // Enable tablegroup beta feature
    options->extra_tserver_flags.emplace_back("--ysql_beta_feature_tablegroup=true");
  }
};

TEST_F_EX(PgLibPqTest, TablegroupCreateTables,
          PgLibPqTablegroupTest) {
  auto client = ASSERT_RESULT(cluster_->CreateClient());
  const string kDatabaseName = "test_db";
  const string kTablegroupName = "tg1";

  // Let ts-1 be the leader of tablet.
  ASSERT_OK(cluster_->SetFlagOnMasters("use_create_table_leader_hint", "false"));
  ASSERT_OK(cluster_->SetFlag(
      cluster_->tablet_server(1), "TEST_skip_election_when_fail_detected", "true"));
  ASSERT_OK(cluster_->SetFlag(
      cluster_->tablet_server(2), "TEST_skip_election_when_fail_detected", "true"));

  // Make one follower ignore applying change metadata operations.
  ASSERT_OK(cluster_->SetFlag(
      cluster_->tablet_server(1), "TEST_ignore_apply_change_metadata_on_followers", "true"));

  auto conn = ASSERT_RESULT(Connect());
  CreateDatabaseWithTablegroup(kDatabaseName, kTablegroupName, &conn);

  ASSERT_OK(conn.ExecuteFormat(
      "CREATE TABLE test_tbl ("
      "h INT PRIMARY KEY,"
      "a INT,"
      "b FLOAT CONSTRAINT test_tbl_uniq UNIQUE WITH (colocation_id=654321)"
      ") WITH (colocation_id=123456) TABLEGROUP $0",
      kTablegroupName));

  cluster_->AssertNoCrashes();
}

TEST_F_EX(PgLibPqTest, TablegroupBasics,
          PgLibPqTablegroupTest) {
  auto client = ASSERT_RESULT(cluster_->CreateClient());
  const string kDatabaseName = "test_db";
  const string kTablegroupName ="test_tgroup";
  const string kTablegroupAltName = "test_alt_tgroup";
  google::protobuf::RepeatedPtrField<master::TabletLocationsPB> tablets;
  google::protobuf::RepeatedPtrField<master::TabletLocationsPB> tablets_bar_index;

  auto conn = ASSERT_RESULT(Connect());
  CreateDatabaseWithTablegroup(kDatabaseName, kTablegroupName, &conn);

  // A parent table with one tablet should be created when the tablegroup is created.
  const auto tablegroup = ASSERT_RESULT(SelectTablegroup(
      client.get(), &conn, kDatabaseName, kTablegroupName));

  // Create a range partition table, the table should share the tablet with the parent table.
  ASSERT_OK(conn.ExecuteFormat("CREATE TABLE foo (a INT, PRIMARY KEY (a ASC)) TABLEGROUP $0",
                               kTablegroupName));
  auto table_id = ASSERT_RESULT(GetTableIdByTableName(client.get(), kDatabaseName, "foo"));
  ASSERT_OK(client->GetTabletsFromTableId(table_id, 0, &tablets));
  ASSERT_EQ(tablets.size(), 1);
  ASSERT_EQ(tablets[0].tablet_id(), tablegroup.tablet_id);

  // Create a index table that uses the tablegroup by default.
  ASSERT_OK(conn.Execute("CREATE INDEX foo_index1 ON foo (a)"));
  table_id = ASSERT_RESULT(GetTableIdByTableName(client.get(), kDatabaseName, "foo_index1"));
  ASSERT_OK(client->GetTabletsFromTableId(table_id, 0, &tablets));
  ASSERT_EQ(tablets.size(), 1);
  ASSERT_EQ(tablets[0].tablet_id(), tablegroup.tablet_id);

  // Create a hash partition table and dont use tablegroup.
  ASSERT_OK(conn.Execute("CREATE TABLE bar (a INT)"));
  table_id = ASSERT_RESULT(GetTableIdByTableName(client.get(), kDatabaseName, "bar"));
  ASSERT_OK(client->GetTabletsFromTableId(table_id, 0, &tablets));
  for (auto& tablet : tablets) {
    ASSERT_NE(tablet.tablet_id(), tablegroup.tablet_id);
  }

  // Create an index on the table not in a tablegroup. The index should follow the table
  // and opt out of the tablegroup.
  ASSERT_OK(conn.Execute("CREATE INDEX bar_index ON bar (a)"));
  table_id = ASSERT_RESULT(GetTableIdByTableName(client.get(), kDatabaseName, "bar_index"));
  const auto table_bar_index = ASSERT_RESULT(client->OpenTable(table_id));
  ASSERT_OK(client->GetTabletsFromTableId(table_id, 0, &tablets));
  for (auto& tablet : tablets) {
    ASSERT_NE(tablet.tablet_id(), tablegroup.tablet_id);
  }
  tablets_bar_index.Swap(&tablets);

  // Create a range partition table without specifying primary key.
  ASSERT_OK(conn.ExecuteFormat("CREATE TABLE baz (a INT) TABLEGROUP $0", kTablegroupName));
  table_id = ASSERT_RESULT(GetTableIdByTableName(client.get(), kDatabaseName, "baz"));
  ASSERT_OK(client->GetTabletsFromTableId(table_id, 0, &tablets));
  ASSERT_EQ(tablets.size(), 1);
  ASSERT_EQ(tablets[0].tablet_id(), tablegroup.tablet_id);

  // Create another table and index.
  ASSERT_OK(conn.ExecuteFormat("CREATE TABLE qux (a INT, PRIMARY KEY (a ASC)) TABLEGROUP $0",
                               kTablegroupName));
  ASSERT_OK(conn.Execute("CREATE INDEX qux_index ON qux (a)"));
  table_id = ASSERT_RESULT(GetTableIdByTableName(client.get(), kDatabaseName, "qux"));
  ASSERT_OK(client->GetTabletsFromTableId(table_id, 0, &tablets));
  ASSERT_EQ(tablets[0].tablet_id(), tablegroup.tablet_id);
  table_id = ASSERT_RESULT(GetTableIdByTableName(client.get(), kDatabaseName, "qux_index"));
  ASSERT_OK(client->GetTabletsFromTableId(table_id, 0, &tablets));
  ASSERT_EQ(tablets[0].tablet_id(), tablegroup.tablet_id);

  // Now create a second tablegroup.
  ASSERT_OK(conn.ExecuteFormat("CREATE TABLEGROUP $0", kTablegroupAltName));

  // A parent table with one tablet should be created when the tablegroup is created.
  auto tablegroup_alt = ASSERT_RESULT(SelectTablegroup(
      client.get(), &conn, kDatabaseName, kTablegroupAltName));

  // Create another range partition table - should be part of the second tablegroup
  ASSERT_OK(conn.ExecuteFormat("CREATE TABLE quuz (a INT, PRIMARY KEY (a ASC)) TABLEGROUP $0",
                               kTablegroupAltName));
  table_id = ASSERT_RESULT(GetTableIdByTableName(client.get(), kDatabaseName, "quuz"));
  ASSERT_OK(client->GetTabletsFromTableId(table_id, 0, &tablets));
  ASSERT_EQ(tablets.size(), 1);
  ASSERT_EQ(tablets[0].tablet_id(), tablegroup_alt.tablet_id);

  // Drop a table in the parent tablet.
  ASSERT_OK(conn.Execute("DROP TABLE quuz"));
  ASSERT_FALSE(ASSERT_RESULT(
        client->TableExists(client::YBTableName(YQL_DATABASE_PGSQL, kDatabaseName, "quuz"))));
  ASSERT_FALSE(ASSERT_RESULT(
        client->TableExists(client::YBTableName(YQL_DATABASE_PGSQL, kDatabaseName, "quuz_index"))));

  // Drop a table that is opted out.
  ASSERT_OK(conn.Execute("DROP TABLE bar"));
  ASSERT_FALSE(ASSERT_RESULT(
        client->TableExists(client::YBTableName(YQL_DATABASE_PGSQL, kDatabaseName, "bar"))));
  ASSERT_FALSE(ASSERT_RESULT(
        client->TableExists(client::YBTableName(YQL_DATABASE_PGSQL, kDatabaseName, "bar_index"))));

  // The tablets for bar_index should be deleted.
  std::vector<bool> tablet_founds(tablets_bar_index.size(), true);
  std::vector<promise_future_pair> tablet_promises_futures(tablets_bar_index.size());
  ASSERT_OK(WaitFor(
      [&] {
        for (int i = 0; i < tablets_bar_index.size(); ++i) {
          tablet_promises_futures[i].second = tablet_promises_futures[i].first.get_future();
          client->LookupTabletById(
              tablets_bar_index[i].tablet_id(),
              table_bar_index,
              master::IncludeHidden::kFalse,
              master::IncludeDeleted::kFalse,
              CoarseMonoClock::Now() + 30s,
              [&, i](const Result<client::internal::RemoteTabletPtr>& result) {
                tablet_promises_futures[i].first.set_value(result);
              },
              client::UseCache::kFalse);
        }
        for (int i = 0; i < tablets_bar_index.size(); ++i) {
          tablet_founds[i] = tablet_promises_futures[i].second.get().ok();
        }
        return std::all_of(
            tablet_founds.cbegin(),
            tablet_founds.cend(),
            [](bool tablet_found) {
              return !tablet_found;
            });
      },
      30s, "Drop table did not use tablegroups"));

  // Drop a tablegroup.
  ASSERT_TRUE(ASSERT_RESULT(client->TablegroupExists(kDatabaseName, tablegroup_alt.id)));
  ASSERT_OK(conn.ExecuteFormat("DROP TABLEGROUP $0", kTablegroupAltName));
  ASSERT_FALSE(ASSERT_RESULT(client->TablegroupExists(kDatabaseName, tablegroup_alt.id)));

  // The alt tablegroup tablet should be deleted after dropping the tablegroup.
  bool alt_tablet_found = true;
  promise<Result<client::internal::RemoteTabletPtr>> alt_tablet_promise;
  auto alt_tablet_future = alt_tablet_promise.get_future();
  ASSERT_OK(WaitFor(
      [&] {
        client->LookupTabletById(
            tablegroup_alt.tablet_id,
            tablegroup_alt.table,
            master::IncludeHidden::kFalse,
            master::IncludeDeleted::kFalse,
            CoarseMonoClock::Now() + 30s,
            [&](const Result<client::internal::RemoteTabletPtr>& result) {
              alt_tablet_promise.set_value(result);
            },
            client::UseCache::kFalse);
        alt_tablet_found = alt_tablet_future.get().ok();
        return !alt_tablet_found;
      },
      30s, "Drop tablegroup"));

  // Recreate that tablegroup. Being able to recreate it and add tables to it tests that it was
  // properly cleaned up from catalog manager maps and postgres metadata at time of DROP.
  ASSERT_OK(conn.ExecuteFormat("CREATE TABLEGROUP $0", kTablegroupAltName));

  // A parent table with one tablet should be created when the tablegroup is created.
  tablegroup_alt = ASSERT_RESULT(SelectTablegroup(
        client.get(), &conn, kDatabaseName, kTablegroupAltName));

  // Add a table back in and ensure that it is part of the recreated tablegroup.
  ASSERT_OK(conn.ExecuteFormat("CREATE TABLE quuz (a INT, PRIMARY KEY (a ASC)) TABLEGROUP $0",
                               kTablegroupAltName));
  table_id = ASSERT_RESULT(GetTableIdByTableName(client.get(), kDatabaseName, "quuz"));
  ASSERT_OK(client->GetTabletsFromTableId(table_id, 0, &tablets));
  ASSERT_EQ(tablets.size(), 1);
  ASSERT_EQ(tablets[0].tablet_id(), tablegroup_alt.tablet_id);

  // Drop the database.
  conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.ExecuteFormat("DROP DATABASE $0", kDatabaseName));
  ASSERT_FALSE(ASSERT_RESULT(client->NamespaceExists(kDatabaseName, YQL_DATABASE_PGSQL)));
  ASSERT_FALSE(ASSERT_RESULT(
        client->TableExists(client::YBTableName(YQL_DATABASE_PGSQL, kDatabaseName, "foo"))));
  ASSERT_FALSE(ASSERT_RESULT(
        client->TableExists(client::YBTableName(YQL_DATABASE_PGSQL, kDatabaseName, "foo_index1"))));

  // The original tablegroup tablet should be deleted after dropping the database.
  bool orig_tablet_found = true;
  promise<Result<client::internal::RemoteTabletPtr>> orig_tablet_promise;
  auto orig_tablet_future = orig_tablet_promise.get_future();
  ASSERT_OK(WaitFor(
      [&] {
        client->LookupTabletById(
            tablegroup.tablet_id,
            tablegroup.table,
            master::IncludeHidden::kFalse,
            master::IncludeDeleted::kFalse,
            CoarseMonoClock::Now() + 30s,
            [&](const Result<client::internal::RemoteTabletPtr>& result) {
              orig_tablet_promise.set_value(result);
            },
            client::UseCache::kFalse);
        orig_tablet_found = orig_tablet_future.get().ok();
        return !orig_tablet_found;
      },
      30s, "Drop database with tablegroup"));

  // The second tablegroup tablet should also be deleted after dropping the database.
  bool second_tablet_found = true;
  promise<Result<client::internal::RemoteTabletPtr>> second_tablet_promise;
  auto second_tablet_future = second_tablet_promise.get_future();
  ASSERT_OK(WaitFor(
      [&] {
        client->LookupTabletById(
            tablegroup_alt.tablet_id,
            tablegroup_alt.table,
            master::IncludeHidden::kFalse,
            master::IncludeDeleted::kFalse,
            CoarseMonoClock::Now() + 30s,
            [&](const Result<client::internal::RemoteTabletPtr>& result) {
              second_tablet_promise.set_value(result);
            },
            client::UseCache::kFalse);
        second_tablet_found = second_tablet_future.get().ok();
        return !second_tablet_found;
      },
      30s, "Drop database with tablegroup"));
}

TEST_F_EX(
    PgLibPqTest, TablegroupTruncateTable,
    PgLibPqTablegroupTest) {
  auto client = ASSERT_RESULT(cluster_->CreateClient());
  const string kDatabaseName = "test_db";
  const string kTablegroupName = "test_tgroup";

  auto conn = ASSERT_RESULT(Connect());
  CreateDatabaseWithTablegroup(kDatabaseName, kTablegroupName, &conn);

  // Create a table within the tablegroup and insert some values.
  ASSERT_OK(conn.ExecuteFormat(
      "CREATE TABLE foo (a INT, value TEXT, PRIMARY KEY (a ASC)) TABLEGROUP $0", kTablegroupName));
  ASSERT_OK(conn.Execute("INSERT INTO foo (a, value) VALUES (1, 'hello')"));
  ASSERT_OK(conn.Execute("INSERT INTO foo (a, value) VALUES (2, 'hello2')"));
  ASSERT_OK(conn.Execute("INSERT INTO foo (a, value) VALUES (3, 'hello3')"));
  ASSERT_EQ(PQntuples(ASSERT_RESULT(conn.Fetch("SELECT * FROM foo")).get()), 3);

  // Create index and verify it's content by forcing an index scan.
  ASSERT_OK(conn.Execute("CREATE INDEX foo_index ON foo (a ASC)"));
  ASSERT_TRUE(ASSERT_RESULT(conn.HasIndexScan("SELECT * FROM foo ORDER BY a")));
  const auto rows = ASSERT_RESULT((conn.FetchRows<int32_t, std::string>(
      "SELECT * FROM foo ORDER BY a")));
  ASSERT_EQ(rows, (decltype(rows){{1, "hello"}, {2, "hello2"}, {3, "hello3"}}));

  // Create another table within the tablegroup and insert some values.
  ASSERT_OK(conn.ExecuteFormat("CREATE TABLE bar (a INT) TABLEGROUP $0", kTablegroupName));
  ASSERT_OK(conn.Execute("INSERT INTO bar (a) VALUES (100)"));
  ASSERT_OK(conn.Execute("INSERT INTO bar (a) VALUES (200)"));
  ASSERT_EQ(PQntuples(ASSERT_RESULT(conn.Fetch("SELECT * FROM bar")).get()), 2);

  // Create index on bar and verify it's content by forcing an index scan.
  ASSERT_OK(conn.Execute("CREATE INDEX bar_index ON bar (a DESC)"));
  ASSERT_TRUE(ASSERT_RESULT(conn.HasIndexScan("SELECT * FROM bar ORDER BY a DESC")));
  auto values = ASSERT_RESULT(conn.FetchRows<int32_t>("SELECT * FROM bar ORDER BY a DESC"));
  ASSERT_EQ(values, (decltype(values){200, 100}));

  // Truncating foo works correctly.
  ASSERT_OK(conn.Execute("TRUNCATE TABLE foo"));
  ASSERT_OK(conn.FetchMatrix("SELECT * FROM foo", 0, 2));

  // Index scan on foo should also return 0 rows.
  const auto query = "SELECT * FROM foo ORDER BY a";
  ASSERT_TRUE(ASSERT_RESULT(conn.HasIndexScan(query)));
  ASSERT_OK(conn.FetchMatrix(query, 0, 2));

  // Truncation of foo shouldn't affect bar.
  ASSERT_OK(conn.FetchMatrix("SELECT * FROM bar", 2, 1));
  const auto query2 = "SELECT * FROM bar ORDER BY a DESC";
  ASSERT_TRUE(ASSERT_RESULT(conn.HasIndexScan(query2)));
  values = ASSERT_RESULT(conn.FetchRows<int32_t>(query2));
  ASSERT_EQ(values, (decltype(values){200, 100}));
}

TEST_F_EX(
    PgLibPqTest, TablegroupDDLs,
    PgLibPqTablegroupTest) {
  auto client = ASSERT_RESULT(cluster_->CreateClient());
  const string kDatabaseName = "test_db";
  const string kSchemaName = "test_schema";
  const string kTablegroupName = "test_tgroup";
  google::protobuf::RepeatedPtrField<master::TabletLocationsPB> tablets;

  auto conn = ASSERT_RESULT(Connect());
  CreateDatabaseWithTablegroup(kDatabaseName, kTablegroupName, &conn);

  // A parent table with one tablet should be created when the tablegroup is created.
  const auto tablegroup =
      ASSERT_RESULT(SelectTablegroup(client.get(), &conn, kDatabaseName, kTablegroupName));

  // Create a table within the tablegroup.
  ASSERT_OK(
      conn.ExecuteFormat("CREATE TABLE foo (a INT, value TEXT) TABLEGROUP $0", kTablegroupName));
  ASSERT_OK(conn.Execute("INSERT INTO foo (a, value) VALUES (1, 'hello')"));

  // Adding a PK works and inserting duplicate PK fails.
  ASSERT_OK(conn.Execute("ALTER TABLE foo ADD PRIMARY KEY (a)"));
  ASSERT_NOK(conn.Execute("INSERT INTO foo (a, value) VALUES (1, 'hello2')"));
  ASSERT_OK(conn.Execute("INSERT INTO foo (a, value) VALUES (2, 'hello2')"));

  // Creating a unique index on non-PK column works.
  ASSERT_OK(conn.Execute("CREATE UNIQUE INDEX foo_unique_index ON foo(value)"));
  ASSERT_NOK(conn.Execute("INSERT INTO foo (a, value) VALUES (3, 'hello')"));
  ASSERT_OK(conn.Execute("INSERT INTO foo (a, value) VALUES (3, 'hello3')"));

  // Creating a view for the table works.
  ASSERT_OK(conn.ExecuteFormat("CREATE VIEW odd_a_view AS SELECT * FROM foo WHERE MOD(a, 2) = 1"));
  const auto rows = ASSERT_RESULT((conn.FetchRows<int32_t, std::string>(
      "SELECT * FROM odd_a_view ORDER BY a")));
  ASSERT_EQ(rows, (decltype(rows){{1, "hello"}, {3, "hello3"}}));

  // Creating a table within the tablegroup with a different schema is successful.
  ASSERT_OK(conn.ExecuteFormat("CREATE SCHEMA $0", kSchemaName));
  ASSERT_OK(conn.ExecuteFormat(
      "CREATE TABLE $0.bar (a INT, value TEXT) TABLEGROUP $1", kSchemaName, kTablegroupName));
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0.bar (a, value) VALUES (1, 'hello')", kSchemaName));

  // Index on bar should work.
  ASSERT_OK(
      conn.ExecuteFormat("CREATE UNIQUE INDEX bar_unique_index ON $0.bar(value)", kSchemaName));
  ASSERT_NOK(conn.ExecuteFormat("INSERT INTO $0.bar (a, value) VALUES (2, 'hello')", kSchemaName));
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0.bar (a, value) VALUES (2, 'hello2')", kSchemaName));

  // All tables/indexes should be in the same tablet as the parent.
  auto relation_names = {"foo", "foo_unique_index", "bar", "bar_unique_index"};
  for (auto relation : relation_names) {
    auto table_id = ASSERT_RESULT(GetTableIdByTableName(client.get(), kDatabaseName, relation));
    ASSERT_OK(client->GetTabletsFromTableId(table_id, 0, &tablets));
    ASSERT_EQ(tablets.size(), 1);
    ASSERT_EQ(tablets[0].tablet_id(), tablegroup.tablet_id);
  }
}

TEST_F_EX(
    PgLibPqTest, TablegroupCreationFailure,
    PgLibPqTablegroupTest) {
  auto client = ASSERT_RESULT(cluster_->CreateClient());
  const string kDatabaseName = "test_db";

  const string set_next_tablegroup_oid_sql = "SELECT binary_upgrade_set_next_tablegroup_oid($0)";

  auto conn = ASSERT_RESULT(Connect());
  CreateDatabaseWithTablegroup(kDatabaseName, "tg1", &conn);
  const auto database_oid = ASSERT_RESULT(GetDatabaseOid(&conn, kDatabaseName));

  // Expect the next tablegroup created to take the next OID.
  PgOid next_tg_oid = ASSERT_RESULT(GetTablegroupOid(&conn, "tg1")) + 1;
  TablegroupId next_tg_id = GetPgsqlTablegroupId(database_oid, next_tg_oid);

  // Force CREATE TABLEGROUP to fail, and delay the cleanup.
  ASSERT_OK(cluster_->SetFlagOnMasters("TEST_pause_ddl_rollback", "true"));
  ASSERT_OK(conn.TestFailDdl("CREATE TABLEGROUP tg2"));

  // Forcing PG to reuse tablegroup OID.
  ASSERT_OK(conn.Execute("SET yb_binary_restore TO true"));
  ASSERT_OK(conn.FetchFormat(set_next_tablegroup_oid_sql, next_tg_oid));
  // Cleanup hasn't been processed yet, so this fails.
  ASSERT_NOK_STR_CONTAINS(conn.Execute("CREATE TABLEGROUP tg3"), "Duplicate tablegroup");

  // Wait for cleanup thread to delete the table.
  ASSERT_OK(cluster_->SetFlagOnMasters("TEST_pause_ddl_rollback", "false"));
  // Since delete hasn't started initially, WaitForDeleteTableToFinish will error out.
  const auto tg_parent_table_id = GetTablegroupParentTableId(next_tg_id);
  ASSERT_OK(WaitFor(
      [&client, &tg_parent_table_id] {
        Status s = client->WaitForDeleteTableToFinish(tg_parent_table_id);
        return s.ok();
      },
      30s,
      "Wait for tablegroup cleanup"));

  ASSERT_OK(conn.FetchFormat(set_next_tablegroup_oid_sql, next_tg_oid));
  ASSERT_OK(conn.Execute("CREATE TABLEGROUP tg4"));
  ASSERT_EQ(ASSERT_RESULT(GetTablegroupOid(&conn, "tg4")), next_tg_oid);
}

TEST_F_EX(
    PgLibPqTest, TablegroupCreationFailureWithRestart,
    PgLibPqTablegroupTest) {
  auto client = ASSERT_RESULT(cluster_->CreateClient());
  const string kDatabaseName = "test_db";

  const string set_next_tablegroup_oid_sql = "SELECT binary_upgrade_set_next_tablegroup_oid($0)";

  auto conn = ASSERT_RESULT(Connect());
  CreateDatabaseWithTablegroup(kDatabaseName, "tg1", &conn);

  // Expect the next tablegroup created to take the next OID.
  PgOid next_tg_oid = ASSERT_RESULT(GetTablegroupOid(&conn, "tg1")) + 1;
  const auto database_oid = ASSERT_RESULT(GetDatabaseOid(&conn, kDatabaseName));

  // Force CREATE TABLEGROUP to fail, and delay the cleanup.
  ASSERT_OK(cluster_->SetFlagOnMasters("ysql_transaction_bg_task_wait_ms", "3000"));
  ASSERT_OK(conn.TestFailDdl("CREATE TABLEGROUP tg2"));

  // Verify that tablegroup is cleaned up on startup.
  cluster_->Shutdown();
  ASSERT_OK(cluster_->Restart());

  // Wait for cleanup thread to delete a table.
  // Since delete hasn't started initially, WaitForDeleteTableToFinish will error out.
  TablegroupId next_tg_id = GetPgsqlTablegroupId(database_oid, next_tg_oid);
  const auto tg_parent_table_id = GetTablegroupParentTableId(next_tg_id);
  ASSERT_OK(WaitFor(
    [&client, &tg_parent_table_id] {
      Status s = client->WaitForDeleteTableToFinish(tg_parent_table_id);
      return s.ok();
    },
    30s,
    "Wait for tablegroup cleanup"));

  conn = ASSERT_RESULT(ConnectToDB(kDatabaseName));

  // Cleanup (DeleteTable) has been processed during cluster startup, we're good to go.
  ASSERT_OK(conn.Execute("SET yb_binary_restore TO true"));
  ASSERT_OK(conn.FetchFormat(set_next_tablegroup_oid_sql, next_tg_oid));
  ASSERT_OK(conn.Execute("CREATE TABLEGROUP tg3"));
  ASSERT_EQ(ASSERT_RESULT(GetTablegroupOid(&conn, "tg3")), next_tg_oid);
}

TEST_F_EX(
    PgLibPqTest, TablegroupAccessMethods,
    PgLibPqTablegroupTest) {
  auto client = ASSERT_RESULT(cluster_->CreateClient());
  const string kDatabaseName = "test_db";
  const string kTablegroupName = "test_tgroup";
  const string kQuery = "SELECT * FROM $0 ORDER BY value";
  const string kQueryForIndexScan = "SELECT * FROM $0 ORDER BY a";
  const string kQueryForIndexOnlyScan = "SELECT a FROM $0 ORDER BY a";
  const std::vector<string> kTableNames = {"table_without_pk", "table_with_pk"};
  const std::vector<string> kCreateTableQueries = {
      Format("CREATE TABLE $0 (a INT, value TEXT) TABLEGROUP $1", kTableNames[0], kTablegroupName),
      Format(
          "CREATE TABLE $0 (a INT, value TEXT, PRIMARY KEY (a ASC)) TABLEGROUP $1", kTableNames[1],
          kTablegroupName)};

  auto conn = ASSERT_RESULT(Connect());
  CreateDatabaseWithTablegroup(kDatabaseName, kTablegroupName, &conn);

  for (size_t idx = 0; idx < kTableNames.size(); idx++) {
    // Create a table within the tablegroup and insert some values.
    ASSERT_OK(conn.Execute(kCreateTableQueries[idx]));
    ASSERT_OK(
        conn.ExecuteFormat("INSERT INTO $0 (a, value) VALUES (1, 'hello')", kTableNames[idx]));
    ASSERT_OK(
        conn.ExecuteFormat("INSERT INTO $0 (a, value) VALUES (2, 'hello2')", kTableNames[idx]));
    ASSERT_OK(
        conn.ExecuteFormat("INSERT INTO $0 (a, value) VALUES (3, 'hello3')", kTableNames[idx]));

    // Sequential scan.
    auto query = Format(kQuery, kTableNames[idx]);
    ASSERT_TRUE(ASSERT_RESULT(conn.HasScanType(query, "Seq")));
    auto rows = ASSERT_RESULT((conn.FetchRows<int32_t, std::string>(query)));
    ASSERT_EQ(rows, (decltype(rows){{1, "hello"}, {2, "hello2"}, {3, "hello3"}}));

    // Index scan.
    ASSERT_OK(
        conn.ExecuteFormat("CREATE UNIQUE INDEX foo_index_$0 ON $0 (a ASC)", kTableNames[idx]));
    auto queryForIndexScan = Format(kQueryForIndexScan, kTableNames[idx]);
    ASSERT_TRUE(ASSERT_RESULT(conn.HasScanType(queryForIndexScan, "Index")));
    rows = ASSERT_RESULT((conn.FetchRows<int32_t, std::string>(queryForIndexScan)));
    ASSERT_EQ(rows, (decltype(rows){{1, "hello"}, {2, "hello2"}, {3, "hello3"}}));

    // Index only scan.
    auto queryForIndexOnlyScan = Format(kQueryForIndexOnlyScan, kTableNames[idx]);
    ASSERT_TRUE(ASSERT_RESULT(conn.HasScanType(queryForIndexOnlyScan, "Index Only")));
    {
      const auto values = ASSERT_RESULT(conn.FetchRows<int32_t>(queryForIndexOnlyScan));
      ASSERT_EQ(values, (decltype(values){1, 2, 3}));
    }
  }
}

namespace {

class PgLibPqTestRF1: public PgLibPqTest {
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    options->replication_factor = 1;
  }

  int GetNumMasters() const override {
    return 1;
  }

  int GetNumTabletServers() const override {
    return 1;
  }
};

Result<int64> GetMasterMetric(const ExternalMaster& master, const MetricPrototype& metric_proto) {
  return VERIFY_RESULT(master.GetMetric<int64>(
      &METRIC_ENTITY_server, "yb.master", &metric_proto, "value"));
}

} // namespace

// Test that the number of RPCs sent to master upon first connection is not too high.
// See https://github.com/yugabyte/yugabyte-db/issues/3049
// Test uses RF1 cluster to avoid possible relelections which affects the number of RPCs received
// by a master.
TEST_F_EX(PgLibPqTest, NumberOfInitialRpcs, PgLibPqTestRF1) {
  auto get_master_inbound_rpcs_succeed = [cluster = cluster_.get()]() -> Result<int64_t> {
    int64_t result = 0;
    for (const auto* master : cluster->master_daemons()) {
      result += VERIFY_RESULT(GetMasterMetric(*master, METRIC_rpc_inbound_calls_created)) -
                VERIFY_RESULT(GetMasterMetric(*master, METRIC_rpc_inbound_calls_failed));
    }
    return result;
  };

  // Keep the bootstrap's master RPCs out of the measured window.
  ASSERT_OK(WaitForListenNotifyBootstrap());

  const auto rpcs_before = ASSERT_RESULT(get_master_inbound_rpcs_succeed());
  ASSERT_RESULT(Connect());
  const auto rpcs_during = ASSERT_RESULT(get_master_inbound_rpcs_succeed()) - rpcs_before;

  // [outdated] Real-world numbers (debug build, local PC): 58 RPCs
  // TODO(#28813): Unfortunately, the number of RPCs crept up because this test was silently broken
  // for a while.  As of 10/2025, we are seeing 102-105 RPCs here.  Issue #28813 is to get this
  // number of RPCs under control again and lower the test limit to something more reasonable.
  LOG(INFO) << "Master inbound RPC during connection: " << rpcs_during;
  // RPC counter is affected no only by table read/write operations but also by heartbeat mechanism.
  // As far as ASAN builds are slower they can receive more heartbeats while processing requests.
  // As a result RPC count might be higher in comparison to other build types.
  ASSERT_LT(rpcs_during, 120);
}

namespace {

template<class T>
T RelativeDiff(T a, T b) {
  const auto d = std::max(std::abs(a), std::abs(b));
  return d == 0.0 ? 0.0 : std::abs(a - b) / d;
}

template<typename T>
concept HasExactRepresentation = std::numeric_limits<T>::is_exact || std::is_same_v<T, std::string>;

template<HasExactRepresentation T>
bool IsEqual(const T& a, const T& b) {
  return a == b;
}

bool IsEqual(long double a, long double b) {
  constexpr auto kRelativeThreshold = 1e-10;
  return RelativeDiff(a, b) < kRelativeThreshold;
}

// Run SELECT query of [T in] casted to the equivalent pg type. Check that FetchRow returns the
// same thing back.
template<typename Tag, typename T>
Status CheckFetch(PGConn* conn, const T& in, const std::string& type) {
  std::ostringstream ss;
  constexpr int kPrecision = 1000;
  // In case of a large float/double, all digits should be specified to avoid rounding to an
  // out-of-bounds number.
  ss << std::setprecision(kPrecision) << in;
  const auto query = Format("SELECT '$0'::$1", ss.str(), type);
  LOG(INFO) << "Query: " << query;

  auto out = VERIFY_RESULT(conn->FetchRow<Tag>(query));
  LOG(INFO) << "Result: " << out;
  SCHECK(IsEqual(in, out), IllegalState, Format("Unexpected result: in=$0, out=$1", in, out));
  return Status::OK();
}

template<typename T>
Status CheckFetch(PGConn* conn, const T& in, const std::string& type) {
  return CheckFetch<T, T>(conn, in, type);
}

} // namespace

TEST_F_EX(PgLibPqTest, Fetch, PgLibPqTestRF1) {
  constexpr auto kPgTypeBool = "bool";
  constexpr auto kPgTypeInt2 = "int2";
  constexpr auto kPgTypeInt4 = "int4";
  constexpr auto kPgTypeInt8 = "int8";
  constexpr auto kPgTypeFloat4 = "float4";
  constexpr auto kPgTypeFloat8 = "float8";
  constexpr auto kPgTypeOid = "oid";

  auto conn = ASSERT_RESULT(Connect());

  LOG(INFO) << "Test bool";
  ASSERT_OK(CheckFetch(&conn, false, kPgTypeBool));
  ASSERT_OK(CheckFetch(&conn, true, kPgTypeBool));

  LOG(INFO) << "Test signed ints";
  ASSERT_OK(CheckFetch(&conn, std::numeric_limits<int16_t>::min(), kPgTypeInt2));
  ASSERT_OK(CheckFetch(&conn, std::numeric_limits<int16_t>::max(), kPgTypeInt2));
  ASSERT_OK(CheckFetch(&conn, std::numeric_limits<int32_t>::min(), kPgTypeInt4));
  ASSERT_OK(CheckFetch(&conn, std::numeric_limits<int32_t>::max(), kPgTypeInt4));
  ASSERT_OK(CheckFetch(&conn, std::numeric_limits<int64_t>::min(), kPgTypeInt8));
  ASSERT_OK(CheckFetch(&conn, std::numeric_limits<int64_t>::max(), kPgTypeInt8));

  LOG(INFO) << "Test float/double";
  ASSERT_OK(CheckFetch(&conn, std::numeric_limits<float>::lowest(), kPgTypeFloat4));
  ASSERT_OK(CheckFetch(&conn, std::numeric_limits<float>::min(), kPgTypeFloat4));
  ASSERT_OK(CheckFetch(&conn, std::numeric_limits<float>::max(), kPgTypeFloat4));
  ASSERT_OK(CheckFetch(&conn, std::numeric_limits<double>::lowest(), kPgTypeFloat8));
  ASSERT_OK(CheckFetch(&conn, std::numeric_limits<double>::min(), kPgTypeFloat8));
  ASSERT_OK(CheckFetch(&conn, std::numeric_limits<double>::max(), kPgTypeFloat8));

  LOG(INFO) << "Test string";
  const auto str = "hello     "s;
  ASSERT_OK(CheckFetch(&conn, str, "text"));
  ASSERT_OK(CheckFetch(&conn, str, "char(10)"));
  ASSERT_OK(CheckFetch(&conn, str, "bpchar"));
  ASSERT_OK(CheckFetch(&conn, str, "bpchar(10)"));
  ASSERT_OK(CheckFetch(&conn, str, "varchar"));
  ASSERT_OK(CheckFetch(&conn, str, "varchar(10)"));
  ASSERT_OK(CheckFetch(&conn, str, "cstring"));

  LOG(INFO) << "Test oid: unsigned int with no conversion";
  ASSERT_OK(CheckFetch<PGOid>(&conn, std::numeric_limits<Oid>::min(), kPgTypeOid));
  ASSERT_OK(CheckFetch<PGOid>(&conn, std::numeric_limits<Oid>::max(), kPgTypeOid));

  LOG(INFO) << "Test unsigned ints: signed int converted to unsigned int with sign check";
  ASSERT_NOK(CheckFetch<PGUint16>(&conn, -1, kPgTypeInt2));
  ASSERT_OK(CheckFetch<PGUint16>(&conn, 0, kPgTypeInt2));
  ASSERT_OK(CheckFetch<PGUint16>(&conn, std::numeric_limits<int16_t>::max(), kPgTypeInt2));
  ASSERT_NOK(CheckFetch<PGUint32>(&conn, -1, kPgTypeInt4));
  ASSERT_OK(CheckFetch<PGUint32>(&conn, 0, kPgTypeInt4));
  ASSERT_OK(CheckFetch<PGUint32>(&conn, std::numeric_limits<int32_t>::max(), kPgTypeInt4));
  ASSERT_NOK(CheckFetch<PGUint64>(&conn, -1, kPgTypeInt8));
  ASSERT_OK(CheckFetch<PGUint64>(&conn, 0, kPgTypeInt8));
  ASSERT_OK(CheckFetch<PGUint64>(&conn, std::numeric_limits<int64_t>::max(), kPgTypeInt8));
}

TEST_F(PgLibPqTest, RangePresplit) {
  const string kDatabaseName ="yugabyte";
  auto client = ASSERT_RESULT(cluster_->CreateClient());

  auto conn = ASSERT_RESULT(ConnectToDB(kDatabaseName));
  ASSERT_OK(conn.Execute("CREATE TABLE range(a int, PRIMARY KEY(a ASC)) " \
      "SPLIT AT VALUES ((100), (1000))"));

  auto ns_id = ASSERT_RESULT(GetNamespaceIdByNamespaceName(client.get(), kDatabaseName));
  ASSERT_FALSE(ns_id.empty());

  google::protobuf::RepeatedPtrField<master::TabletLocationsPB> tablets;
  auto table_id = ASSERT_RESULT(GetTableIdByTableName(client.get(), kDatabaseName, "range"));

  // Validate that number of tablets created is 3.
  ASSERT_OK(client->GetTabletsFromTableId(table_id, 0, &tablets));
  ASSERT_EQ(tablets.size(), 3);
}

// Override the base test to start a cluster that kicks out unresponsive tservers faster.
class PgLibPqTestSmallTSTimeout : public PgLibPqTest {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    options->extra_master_flags.emplace_back("--ysql_legacy_colocated_database_creation=false");
    options->extra_master_flags.emplace_back("--tserver_unresponsive_timeout_ms=8000");
    options->extra_master_flags.emplace_back("--unresponsive_ts_rpc_timeout_ms=10000");
    options->extra_tserver_flags.emplace_back("--follower_unavailable_considered_failed_sec=8");
  }
};

void PgLibPqTest::AddTSToLoadBalanceSingleInstance(
    const auto timeout, const std::map<std::string, int>& ts_loads,
    const std::unique_ptr<yb::client::YBClient>& client) {
  const auto starting_num_tablet_servers = cluster_->num_tablet_servers();
  ExternalMiniClusterOptions opts;
  static const int tserver_unresponsive_timeout_ms = 8000;

  // Ensure each tserver has exactly one colocation/tablegroup tablet replica.
  ASSERT_EQ(ts_loads.size(), starting_num_tablet_servers);
  for (const auto& entry : ts_loads) {
    ASSERT_ONLY_NOTNULL(cluster_->tablet_server_by_uuid(entry.first));
    ASSERT_EQ(entry.second, 1);
    LOG(INFO) << "found ts " << entry.first << " has " << entry.second << " replicas";
  }

  // Add a tablet server.
  UpdateMiniClusterOptions(&opts);
  ASSERT_OK(cluster_->AddTabletServer(ExternalMiniClusterOptions::kDefaultStartCqlProxy,
                          opts.extra_tserver_flags));
  ASSERT_OK(cluster_->WaitForTabletServerCount(starting_num_tablet_servers + 1, timeout));

  // Wait for load balancing.  This should move some tablet-peers (e.g. of the colocation tablet,
  // system.transactions tablets) to the new tserver.
  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        bool is_idle = VERIFY_RESULT(client->IsLoadBalancerIdle());
        return !is_idle;
      },
      timeout,
      "wait for load balancer to be active"));
  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> { return client->IsLoadBalancerIdle(); },
      timeout,
      "wait for load balancer to be idle"));

  // Remove a tablet server.
  cluster_->tablet_server(1)->Shutdown();

  // Wait for the master leader to mark it dead.
  ASSERT_OK(WaitFor([&]() -> Result<bool> {
    return cluster_->is_ts_stale(1);
  },
  MonoDelta::FromMilliseconds(2 * tserver_unresponsive_timeout_ms),
  "Is TS dead",
  MonoDelta::FromSeconds(1)));
}

void PgLibPqTest::TestLoadBalanceSingleColocatedDB(
    GetParentTableTabletLocation getParentTableTabletLocation) {
  const std::string database_name = "test_db";
  const auto timeout = 60s;
  const auto starting_num_tablet_servers = cluster_->num_tablet_servers();
  std::map<std::string, int> ts_loads;

  auto client = ASSERT_RESULT(cluster_->CreateClient());
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.ExecuteFormat("CREATE DATABASE $0 WITH colocation = true", database_name));
  conn = ASSERT_RESULT(ConnectToDB(database_name));
  ASSERT_OK(conn.ExecuteFormat("CREATE TABLE tbl (k INT, v INT)"));

  // Collect colocation tablet replica locations.
  {
    master::TabletLocationsPB tablet_locations =
        ASSERT_RESULT(getParentTableTabletLocation(client.get(), database_name,
                                                   &conn, timeout));
    for (const auto& replica : tablet_locations.replicas()) {
      ts_loads[replica.ts_info().permanent_uuid()]++;
    }
  }

  AddTSToLoadBalanceSingleInstance(timeout, ts_loads, client);

  // Collect colocation tablet replica locations and verify that load has been moved off
  // from the dead TS.
  ASSERT_OK(LoggedWaitFor([&]() -> Result<bool> {
    master::TabletLocationsPB tablet_locations =
      VERIFY_RESULT(getParentTableTabletLocation(client.get(), database_name,
                                                 &conn, timeout));
    ts_loads.clear();
    for (const auto& replica : tablet_locations.replicas()) {
      ts_loads[replica.ts_info().permanent_uuid()]++;
    }
    // Ensure each colocation tablet replica is on the three tablet servers excluding the first
    // one, which is shut down.
    if (ts_loads.size() != starting_num_tablet_servers) {
      return false;
    }
    for (const auto& entry : ts_loads) {
      ExternalTabletServer* ts = cluster_->tablet_server_by_uuid(entry.first);
      if (ts == nullptr || ts == cluster_->tablet_server(1) || entry.second != 1) {
        return false;
      }
    }
    return true;
  },
  timeout,
  "Wait for load to be moved off from tserver 1"));
}

// Test that adding a tserver and removing a tserver causes the colocation tablet of a colocation
// database to adjust raft configuration off the old tserver and onto the new tserver.
TEST_F_EX(PgLibPqTest,
          LoadBalanceSingleColocatedDB,
          PgLibPqTestSmallTSTimeout) {
  TestLoadBalanceSingleColocatedDB(GetColocatedDbDefaultTablegroupTabletLocations);
}

// Test that adding a tserver and removing a tserver causes the tablegroup tablet to adjust raft
// configuration off the old tserver and onto the new tserver.
TEST_F_EX(
    PgLibPqTest, LoadBalanceSingleTablegroup, PgLibPqTestSmallTSTimeout) {
  const std::string database_name = "test_db";
  const string tablegroup_name = "test_tgroup";
  const auto timeout = 60s;
  const auto starting_num_tablet_servers = cluster_->num_tablet_servers();
  std::map<std::string, int> ts_loads;

  auto client = ASSERT_RESULT(cluster_->CreateClient());
  auto conn = ASSERT_RESULT(Connect());

  CreateDatabaseWithTablegroup(database_name, tablegroup_name, &conn);
  const auto tablegroup =
      ASSERT_RESULT(SelectTablegroup(client.get(), &conn, database_name, tablegroup_name));

  // Collect tablegroup tablet replica locations.
  {
    master::TabletLocationsPB tablet_locations = ASSERT_RESULT(GetTablegroupTabletLocations(
        client.get(),
        database_name,
        tablegroup.id,
        timeout));
    for (const auto& replica : tablet_locations.replicas()) {
      ts_loads[replica.ts_info().permanent_uuid()]++;
    }
  }

  AddTSToLoadBalanceSingleInstance(timeout, ts_loads, client);

  // Collect tablegroup tablet replica locations and verify that load has been moved off
  // from the dead TS.
  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> {
        master::TabletLocationsPB tablet_locations = VERIFY_RESULT(
            GetTablegroupTabletLocations(client.get(), database_name, tablegroup.id, timeout));
        ts_loads.clear();
        for (const auto& replica : tablet_locations.replicas()) {
          ts_loads[replica.ts_info().permanent_uuid()]++;
        }
        // Ensure each tablegroup tablet replica is on the three tablet servers excluding the first
        // one, which is shut down.
        if (ts_loads.size() != starting_num_tablet_servers) {
          return false;
        }
        for (const auto& entry : ts_loads) {
          ExternalTabletServer* ts = cluster_->tablet_server_by_uuid(entry.first);
          if (ts == nullptr || ts == cluster_->tablet_server(1) || entry.second != 1) {
            return false;
          }
        }
        return true;
      },
      timeout,
      "Wait for load to be moved off from tserver 1"));
}

void PgLibPqTest::AddTSToLoadBalanceMultipleInstances(
    const auto timeout,
    const std::unique_ptr<yb::client::YBClient>& client) {
  const size_t starting_num_tablet_servers = cluster_->num_tablet_servers();
  // Add a tablet server.
  ASSERT_OK(cluster_->AddTabletServer());
  ASSERT_OK(cluster_->WaitForTabletServerCount(starting_num_tablet_servers + 1, timeout));

  // Wait for load balancing.  This should move some tablet-peers (e.g. of the colocation tablets,
  // system.transactions tablets) to the new tserver.
  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        bool is_idle = VERIFY_RESULT(client->IsLoadBalancerIdle());
        return !is_idle;
      },
      timeout,
      "wait for load balancer to be active"));
  ASSERT_OK(cluster_->WaitForLoadBalancerToBecomeIdle(client, timeout));
}

void PgLibPqTest::VerifyLoadBalance(const std::map<std::string, int>& ts_loads) {
  DumpTabletDistribution(cluster_.get());
  constexpr int kNumDatabases = 3;
  // Ensure that the load is properly distributed.
  int min_load = kNumDatabases;
  int max_load = 0;
  for (const auto& entry : ts_loads) {
    if (entry.second < min_load) {
      min_load = entry.second;
    } else if (entry.second > max_load) {
      max_load = entry.second;
    }
  }
  LOG(INFO) << "Found max_load on a TS = " << max_load << ", and min_load on a ts = " << min_load;
  ASSERT_LT(max_load - min_load, 2);
  ASSERT_EQ(ts_loads.size(), kNumDatabases + 1);
}

void PgLibPqTest::TestLoadBalanceMultipleColocatedDB(
    GetParentTableTabletLocation getParentTableTabletLocation) {
  constexpr int num_databases = 3;
  const auto timeout = 60s * kTimeMultiplier;
  const std::string database_prefix = "co";
  std::map<std::string, int> ts_loads;
  auto client = ASSERT_RESULT(cluster_->CreateClient());
  // Stabilize the load balancer.
  ASSERT_OK(cluster_->WaitForLoadBalancerToBecomeIdle(client, timeout));
  auto conn = ASSERT_RESULT(Connect());

  for (int i = 0; i < num_databases; ++i) {
    ASSERT_OK(conn.ExecuteFormat("CREATE DATABASE $0$1 WITH colocation = true",
                                 database_prefix, i));
    conn = ASSERT_RESULT(ConnectToDB(Format("$0$1", database_prefix, i)));
    ASSERT_OK(conn.ExecuteFormat("CREATE TABLE tbl (k INT, v INT)"));
  }

  AddTSToLoadBalanceMultipleInstances(timeout, client);

  // Collect colocation tablets' replica locations.
  for (int i = 0; i < num_databases; ++i) {
    const std::string database_name = Format("$0$1", database_prefix, i);
    conn = ASSERT_RESULT(ConnectToDB(database_name));
    master::TabletLocationsPB tablet_locations = ASSERT_RESULT(
        getParentTableTabletLocation(client.get(), database_name,
                                     &conn, timeout));
    for (const auto& replica : tablet_locations.replicas()) {
      ts_loads[replica.ts_info().permanent_uuid()]++;
    }
  }

  VerifyLoadBalance(ts_loads);
}

// Fixture for the multi-database load-balancing tests, which add a tserver and then assert that a
// small set of single-tablet parent tablets (one per database) ends up near-evenly spread.
class PgLibPqLoadBalanceMultipleDBsTest : public PgLibPqTest {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgLibPqTest::UpdateMiniClusterOptions(options);
    // These tests add a 4th tserver and assert that the parent tablets are well balanced. Ensure
    // that the other system / pg internal tables that get created have a multiple of 4 tablets, so
    // that they distribute evenly across the 4 tservers and don't affect the global balancing of
    // the parent tablets the test inspects. pg_auto_analyze_table is a single-tablet stateful
    // service that cannot be made a multiple of 4, so disable its creation entirely.
    options->transaction_table_num_tablets = 4;
    options->extra_master_flags.push_back("--num_advisory_locks_tablets=4");
    options->extra_master_flags.push_back("--ysql_enable_auto_analyze_infra=false");
    options->extra_tserver_flags.push_back("--ysql_enable_auto_analyze_infra=false");
  }
};

// Test that adding a tserver causes colocation tablets of colocation databases to offload
// tablet-peers to the new tserver.
TEST_F_EX(PgLibPqTest, LoadBalanceMultipleColocatedDB, PgLibPqLoadBalanceMultipleDBsTest) {
  TestLoadBalanceMultipleColocatedDB(GetColocatedDbDefaultTablegroupTabletLocations);
}

TEST_F_EX(PgLibPqTest, LoadBalanceMultipleTablegroups, PgLibPqLoadBalanceMultipleDBsTest) {
  constexpr int num_databases = 3;
  const auto timeout = 60s * kTimeMultiplier;
  const std::string database_prefix = "test_db";
  const std::string tablegroup_prefix = "tg";
  std::map<std::string, int> ts_loads;

  auto client = ASSERT_RESULT(cluster_->CreateClient());
  // Stabilize the load balancer.
  ASSERT_OK(cluster_->WaitForLoadBalancerToBecomeIdle(client, timeout));
  auto conn = ASSERT_RESULT(Connect());

  for (int i = 0; i < num_databases; ++i) {
    ASSERT_OK(conn.ExecuteFormat("CREATE DATABASE $0$1", database_prefix, i));
    conn = ASSERT_RESULT(ConnectToDB(Format("$0$1", database_prefix, i)));
    ASSERT_OK(conn.ExecuteFormat("CREATE TABLEGROUP $0$1", tablegroup_prefix, i));
  }

  AddTSToLoadBalanceMultipleInstances(timeout, client);

  // Collect tablegroup tablets' replica locations.
  for (int i = 0; i < num_databases; ++i) {
    conn = ASSERT_RESULT(ConnectToDB(Format("$0$1", database_prefix, i)));
    const auto tablegroup = ASSERT_RESULT(SelectTablegroup(
        client.get(), &conn, Format("$0$1", database_prefix, i),
        Format("$0$1", tablegroup_prefix, i)));

    master::TabletLocationsPB tablet_locations = ASSERT_RESULT(GetTablegroupTabletLocations(
        client.get(), Format("$0$1", database_prefix, i), tablegroup.id, timeout));
    for (const auto& replica : tablet_locations.replicas()) {
      ts_loads[replica.ts_info().permanent_uuid()]++;
    }
  }

  VerifyLoadBalance(ts_loads);
}

class PgLibPqTestDisableObjectLocking : public PgLibPqTest {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    ToggleDDLMode(options->extra_tserver_flags, /* use_legacy = */ true);
    ToggleDDLMode(options->extra_master_flags, /* use_legacy = */ true);
  }
};

// Override the base test to start a cluster with transparent retries on cache version mismatch
// disabled.
class PgLibPqTestDisableObjectLockingNoRetry : public PgLibPqTestDisableObjectLocking {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    options->extra_tserver_flags.emplace_back(
        "--TEST_ysql_disable_transparent_cache_refresh_retry=true");
    PgLibPqTestDisableObjectLocking::UpdateMiniClusterOptions(options);
  }
};

// This test is like "TestPgCacheConsistency#testVersionMismatchWithFailedRetry".  That one gets
// failures because the queries are "parse" message types, and we don't consider retry for those.
// These queries are "simple query" message types, so they should be considered for transparent
// retry.  The last factor is whether `--TEST_ysql_disable_transparent_cache_refresh_retry` is
// specified.
void PgLibPqTest::TestCacheRefreshRetry(const bool is_retry_disabled) {
  constexpr int kNumTries = 5;
  const std::string kNamespaceName = "yugabyte";
  const std::string kTableName = "t";
  int num_successes = 0;
  std::array<PGConn, 2> conns = {
    ASSERT_RESULT(ConnectToDB(kNamespaceName, true /* simple_query_protocol */)),
    // For this test, we need to have the DDL connection and DML connection connected to
    // two nodes in order to have heartbeat delay to cause stale cache which shows catalog
    // version mismatch symptom.
    ASSERT_RESULT((pg_ts = cluster_->tablet_server(1),
                   ConnectToDB(kNamespaceName, true /* simple_query_protocol */))),
  };

  ASSERT_OK(conns[0].ExecuteFormat("CREATE TABLE $0 (i int)", kTableName));
  // Make the catalog version cache up to date.
  ASSERT_OK(conns[1].FetchFormat("SELECT * FROM $0", kTableName));

  for (int i = 0; i < kNumTries; ++i) {
    ASSERT_OK(conns[0].ExecuteFormat("ALTER TABLE $0 ADD COLUMN j$1 int", kTableName, i));
    auto res = conns[1].FetchFormat("SELECT * FROM $0", kTableName);
    if (is_retry_disabled) {
      // Ensure that we fall under one of two cases:
      // 1. tserver gets updated catalog version before SELECT (rare)
      //    - YBCheckSharedCatalogCacheVersion causes YBRefreshCache
      //    - trying the SELECT requires getting the table schema, but it will be a cache miss since
      //      the whole cache was invalidated, so we get the up-to-date table schema and succeed
      // 2. tserver doesn't get updated catalog version before SELECT (common)
      //    - trying the SELECT causes schema version mismatch
      if (res.ok()) {
        LOG(WARNING) << "SELECT was ok";
        num_successes++;
        continue;
      }
      auto msg = res.status().message().ToBuffer();
      ASSERT_TRUE(msg.find("schema version mismatch") != std::string::npos) << res.status();
    } else {
      // Ensure that the request is successful (thanks to retry).
      if (!res.ok()) {
        LOG(WARNING) << "SELECT was not ok: " << res.status();
        continue;
      }
      num_successes++;
    }
    // Make the catalog version cache up to date, if needed.
    ASSERT_OK(conns[1].FetchFormat("SELECT * FROM $0", kTableName));
  }

  LOG(INFO) << "number of successes: " << num_successes << "/" << kNumTries;
  if (is_retry_disabled) {
    // Expect at least half of the tries to fail with catalog version mismatch.  There can be some
    // successes because, between the ALTER and SELECT, the catalog version could have propogated
    // through shared memory (see `YBCheckSharedCatalogCacheVersion`).
    const int num_failures = kNumTries - num_successes;
    ASSERT_GE(num_failures, kNumTries / 2);
  } else {
    // Expect all the tries to succeed.  This is because it is unacceptable to fail when retries are
    // enabled.
    ASSERT_EQ(num_successes, kNumTries);
  }
}

// Object locking is disabled to allow catalog version mismatches for testing.
TEST_F_EX(PgLibPqTest,
          CacheRefreshRetryDisabled,
          PgLibPqTestDisableObjectLockingNoRetry) {
  TestCacheRefreshRetry(true /* is_retry_disabled */);
}

// Object locking is disabled to allow catalog version mismatches for testing.
TEST_F_EX(PgLibPqTest,
          CacheRefreshRetryEnabled,
          PgLibPqTestDisableObjectLocking) {
  TestCacheRefreshRetry(false /* is_retry_disabled */);
}

class PgLibPqTestEnumType: public PgLibPqTest {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    options->extra_tserver_flags.emplace_back("--TEST_do_not_add_enum_sort_order=true");
    // The EnumType test kills all postmasters on tservers so it must wait until they are spawned.
    options->wait_for_tservers_to_accept_ysql_connections = true;
  }
};

void PgLibPqTest::KillPostmasterProcessOnTservers() {
  for (size_t i = 0; i < cluster_->num_tablet_servers(); ++i) {
    ExternalTabletServer* ts = cluster_->tablet_server(i);
    int ret = ASSERT_RESULT(ts->SignalPostmaster(SIGKILL));
    ASSERT_EQ(ret, 0);
  }
}

// Make sure that enum type backfill works.
TEST_F_EX(PgLibPqTest,
          EnumType,
          PgLibPqTestEnumType) {
  const string kDatabaseName ="yugabyte";
  const string kTableName ="enum_table";
  const string kEnumTypeName ="enum_type";
  auto conn = std::make_unique<PGConn>(ASSERT_RESULT(ConnectToDB(kDatabaseName)));
  ASSERT_OK(conn->ExecuteFormat(
    "CREATE TYPE $0 as enum('b', 'e', 'f', 'c', 'a', 'd')", kEnumTypeName));
  ASSERT_OK(conn->ExecuteFormat("CREATE TABLE $0 (id $1)", kTableName, kEnumTypeName));
  ASSERT_OK(conn->ExecuteFormat("INSERT INTO $0 VALUES ('a'), ('b'), ('c')", kTableName));

  // Do table scan to verify contents the table with an ORDER BY clause. This
  // ensures that old enum values which did not have sort order can be read back,
  // sorted and displayed correctly.
  const auto query = Format("SELECT id::text AS text_id FROM $0 ORDER BY id", kTableName);
  ASSERT_FALSE(ASSERT_RESULT(conn->HasIndexScan(query)));
  auto values = ASSERT_RESULT(conn->FetchRows<std::string>(query));
  ASSERT_EQ(values, (decltype(values){"b", "c", "a"}));

  // Now alter the gflag so any new values will have sort order added.
  ASSERT_OK(cluster_->SetFlagOnTServers("TEST_do_not_add_enum_sort_order", "false"));

  // Disconnect from the database so we don't have a case where the
  // postmaster dies while clients are still connected.
  conn = nullptr;

  // For each tablet server, kill the corresponding PostgreSQL process.
  // A new PostgreSQL process will be respawned by the tablet server and
  // inherit the new --TEST_do_not_add_enum_sort_order flag from the tablet
  // server.
  KillPostmasterProcessOnTservers();

  // Reconnect to the database after the new PostgreSQL starts.
  conn = std::make_unique<PGConn>(ASSERT_RESULT(ConnectToDB(kDatabaseName)));

  // Insert three more rows with --TEST_do_not_add_enum_sort_order=false.
  // The new enum values will have sort order added.
  ASSERT_OK(conn->ExecuteFormat("INSERT INTO $0 VALUES ('d'), ('e'), ('f')", kTableName));

  // Do table scan again to verify contents the table with an ORDER BY clause.
  // This ensures that old enum values which did not have sort order, mixed
  // with new enum values which have sort order, can be read back, sorted and
  // displayed correctly.
  ASSERT_FALSE(ASSERT_RESULT(conn->HasIndexScan(query)));
  values = ASSERT_RESULT(conn->FetchRows<std::string>(query));
  ASSERT_EQ(values, (decltype(values){"b", "e", "f", "c", "a", "d"}));

  // Create an index on the enum table column.
  ASSERT_OK(conn->ExecuteFormat("CREATE INDEX ON $0 (id ASC)", kTableName));

  // Index only scan to verify contents of index table.
  ASSERT_TRUE(ASSERT_RESULT(conn->HasIndexScan(query)));
  values = ASSERT_RESULT(conn->FetchRows<std::string>(query));
  ASSERT_EQ(values, (decltype(values){"b", "e", "f", "c", "a", "d"}));

  // Test where clause.
  const std::string query2 = Format("SELECT id::text FROM $0 where id = 'b'", kTableName);
  ASSERT_TRUE(ASSERT_RESULT(conn->HasIndexScan(query2)));
  ASSERT_EQ(ASSERT_RESULT(conn->FetchRow<std::string>(query2)), "b");
}

// Test postgres large oid (>= 2^31). Internally postgres oid is an unsigned 32-bit integer. But
// when extended to Datum type (unsigned long), the sign-bit is extended so that the high 32-bit
// is ffffffff. This caused unexpected assertion failures and errors.
class PgLibPqLargeOidTest: public PgLibPqTest {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    options->extra_tserver_flags.push_back(
      Format("--TEST_ysql_oid_prefetch_adjustment=$0", kOidAdjustment));
  }
  const Oid kOidAdjustment = 2147483648U - kPgFirstNormalObjectId; // 2^31 - 16384
};
TEST_F_EX(PgLibPqTest,
          LargeOid,
          PgLibPqLargeOidTest) {
  // Test large OID with enum type which had Postgres Assert failure.
  const string kDatabaseName ="yugabyte";
  const string kTableName ="enum_table";
  const string kEnumTypeName ="enum_type";
  PGConn conn = ASSERT_RESULT(ConnectToDB(kDatabaseName));
  ASSERT_OK(conn.ExecuteFormat("CREATE TYPE $0 as enum('a', 'c')", kEnumTypeName));
  // Do ALTER TYPE to ensure we correctly put sort order as the high 32-bit after clearing
  // the signed extended ffffffff. The following index scan would yield wrong order if we
  // left ffffffff in the high 32-bit.
  ASSERT_OK(conn.ExecuteFormat("ALTER TYPE $0 ADD VALUE 'b' BEFORE 'c'", kEnumTypeName));
  auto query = "SELECT oid FROM pg_enum"s;
  auto values = ASSERT_RESULT(conn.FetchRows<PGOid>(query));
  ASSERT_EQ(values.size(), 3);
  // Ensure that we do see large OIDs in pg_enum table.
  for (const auto& oid : values) {
    ASSERT_GT(oid, kOidAdjustment);
  }

  // Create a table using the enum type and insert a few rows.
  ASSERT_OK(conn.ExecuteFormat(
    "CREATE TABLE $0 (id $1)",
    kTableName,
    kEnumTypeName));
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 VALUES ('a'), ('b'), ('c')", kTableName));

  // Create an index on the enum table column.
  ASSERT_OK(conn.ExecuteFormat("CREATE INDEX ON $0 (id ASC)", kTableName));

  // Index only scan to verify that with large OIDs, the contents of index table
  // is still correct. This also triggers index backfill statement, which used to
  // fail on large oid such as:
  // BACKFILL INDEX 2147500041 WITH x'0880011a00' READ TIME 6725053491126669312 PARTITION x'5555';
  // We fix the syntax error by rewriting it to
  // BACKFILL INDEX -2147467255 WITH x'0880011a00' READ TIME 6725053491126669312 PARTITION x'5555';
  // Internally, -2147467255 will be reinterpreted as OID 2147500041 which is the OID of the index.
  query = Format("SELECT id::text as text_id FROM $0 ORDER BY id", kTableName);
  ASSERT_TRUE(ASSERT_RESULT(conn.HasIndexScan(query)));
  {
    auto values = ASSERT_RESULT(conn.FetchRows<std::string>(query));
    ASSERT_EQ(values, (decltype(values){"a", "b", "c"}));
  }
}

namespace {

class CoordinatedRunner {
 public:
  using RepeatableCommand = std::function<Status()>;

  explicit CoordinatedRunner(std::vector<RepeatableCommand> commands)
      : barrier_(commands.size()) {
    threads_.reserve(commands.size());
    for (auto& c : commands) {
      threads_.emplace_back([this, cmd = std::move(c)] () {
        while (!(stop_.load(std::memory_order_acquire) ||
            error_detected_.load(std::memory_order_acquire))) {
          barrier_.Wait();
          const auto status = cmd();
          if (!status.ok()) {
            LOG(ERROR) << "Error detected: " << status;
            error_detected_.store(true, std::memory_order_release);
          }
        }
        barrier_.Detach();
      });
    }
  }

  void Stop() {
    stop_.store(true, std::memory_order_release);
    for (auto& thread : threads_) {
      thread.join();
    }
  }

  bool HasError() {
    return error_detected_.load(std::memory_order_acquire);
  }

 private:
  std::vector<std::thread> threads_;
  Barrier barrier_;
  std::atomic<bool> stop_{false};
  std::atomic<bool> error_detected_{false};
};

} // namespace

Status PgLibPqTest::TestPagingReadRestart(
    size_t alter_count, size_t reader_count, bool expect_retryable_errors) {
  auto conn = VERIFY_RESULT(Connect());
  RETURN_NOT_OK(conn.Execute("CREATE TABLE t (key INT PRIMARY KEY)"));
  RETURN_NOT_OK(conn.Execute("INSERT INTO t SELECT generate_series(1, 5000)"));
  std::vector<CoordinatedRunner::RepeatableCommand> commands;
  commands.reserve(reader_count + alter_count);
  for (size_t i = 0; i < alter_count; ++i) {
    commands.emplace_back(
        [connection = std::make_shared<PGConn>(VERIFY_RESULT(Connect())), i] -> Status {
          RETURN_NOT_OK(connection->ExecuteFormat(
              "ALTER TABLE t ADD COLUMN v$0 INT DEFAULT 100", i));
          return connection->ExecuteFormat("ALTER TABLE t DROP COLUMN v$0", i);
    });
  }
  for (size_t i = 0; i < reader_count; ++i) {
    commands.emplace_back(
        [connection = std::make_shared<PGConn>(VERIFY_RESULT(Connect())),
         expect_retryable_errors] -> Status {
          const auto res = connection->Fetch("SELECT key FROM t");
          if (!expect_retryable_errors) {
            return ResultToStatus(res);
          }
          return (res.ok() || IsRetryable(res.status())) ? Status::OK() : res.status();
    });
  }
  CoordinatedRunner runner(std::move(commands));
  std::this_thread::sleep_for(10s);
  runner.Stop();
  SCHECK(!runner.HasError(), IllegalState, "Expected to not see any error");
  return Status::OK();
}

TEST_F(PgLibPqTest, PagingReadRestart) {
  const auto is_object_locking_enabled = ASSERT_RESULT(
      cluster_->tablet_server(0)->GetFlag("enable_object_locking_for_table_locks")) == "true";
  ASSERT_OK(TestPagingReadRestart(
      1 /* alter_count */, 20 /* reader_count */, !is_object_locking_enabled));
}

TEST_F(PgLibPqTest, CollationRangePresplit) {
  const string kDatabaseName ="yugabyte";
  auto client = ASSERT_RESULT(cluster_->CreateClient());

  auto conn = ASSERT_RESULT(ConnectToDB(kDatabaseName));
  ASSERT_OK(conn.Execute("CREATE TABLE collrange(a text COLLATE \"en-US-x-icu\", "
                         "PRIMARY KEY(a ASC)) SPLIT AT VALUES (('100'), ('200'))"));

  google::protobuf::RepeatedPtrField<master::TabletLocationsPB> tablets;
  auto table_id = ASSERT_RESULT(GetTableIdByTableName(client.get(), kDatabaseName, "collrange"));

  // Validate that number of tablets created is 3.
  ASSERT_OK(client->GetTabletsFromTableId(table_id, 0, &tablets));
  ASSERT_EQ(tablets.size(), 3);
  // Partition key length of plain encoded '100' or '200'.
  const size_t partition_key_length = 7;
  // When a text value is collation encoded, we need at least 3 extra bytes.
  const size_t min_collation_extra_bytes = 3;
  for (const auto& tablet : tablets) {
    ASSERT_TRUE(tablet.has_partition());
    auto partition_start = tablet.partition().partition_key_start();
    auto partition_end = tablet.partition().partition_key_end();
    LOG(INFO) << "partition_start: " << b2a_hex(partition_start)
              << ", partition_end: " << b2a_hex(partition_end);
    ASSERT_TRUE(partition_start.empty() ||
                partition_start.size() >= partition_key_length + min_collation_extra_bytes);
    ASSERT_TRUE(partition_end.empty() ||
                partition_end.size() >= partition_key_length + min_collation_extra_bytes);
  }
}

Result<string> PgLibPqTest::GetPostmasterPidViaShell(pid_t backend_pid) {
  auto postmaster_pid = VERIFY_RESULT(RunShellProcess(Format("ps -o ppid= $0", backend_pid)));

  postmaster_pid.erase(
      std::remove(postmaster_pid.begin(), postmaster_pid.end(), '\n'), postmaster_pid.end());

  return postmaster_pid;
}

Result<string> PgLibPqTest::GetPostmasterPidViaShell(PGConn* conn) {
  auto backend_pid = VERIFY_RESULT(conn->FetchRow<int32_t>("SELECT pg_backend_pid()"));
  return GetPostmasterPidViaShell(static_cast<pid_t>(backend_pid));
}

class PgLibPqConcurrentDdlDml : public PgLibPqTest {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    ToggleDDLMode(options->extra_tserver_flags, /* use_legacy = */ false);
    ToggleDDLMode(options->extra_master_flags, /* use_legacy = */ false);
    PgLibPqTest::UpdateMiniClusterOptions(options);
  }
};

TEST_F(PgLibPqConcurrentDdlDml, YB_DISABLE_TEST_IN_TSAN(Simple)) {
  ASSERT_OK(TestPagingReadRestart(
      5 /* alter_count */, 15 /* reader_count */, false /* expect_retryable_errors */));
}

// The motive of this test is to prove that when a postgres backend crashes
// while possessing an LWLock, the postmaster will kill all postgres backends
// and would perform a restart.
// TEST_lwlock_crash_after_acquire_lock_pg_stat_statements_reset when set true
// will crash a postgres backend after acquiring a LWLock. Specifically in this
// example, when pg_stat_statements_reset() function is called when this flag
// is set, it crashes after acquiring a lock on pgss->lock. This causes the
// postmaster to terminate all the connections. Hence, the SELECT 1 that is
// executed by conn2 also fails.
class PgLibPqYSQLBackendCrash: public PgLibPqTest {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    options->extra_tserver_flags.push_back(
        Format("--TEST_yb_lwlock_crash_after_acquire_pg_stat_statements_reset=true"));
    options->extra_tserver_flags.push_back(
        Format("--yb_backend_oom_score_adj=" + expected_backend_oom_score));
    options->extra_tserver_flags.push_back(
        Format("--yb_webserver_oom_score_adj=" + expected_webserver_oom_score));
  }

 protected:
  const std::string expected_backend_oom_score = "123";
  const std::string expected_webserver_oom_score = "456";

  Result<string> GetPostmasterPid() {
    auto conn = VERIFY_RESULT(Connect());
    return GetPostmasterPidViaShell(&conn);
  }
};

TEST_F_EX(PgLibPqTest,
          TestLWPgBackendKillAfterLWLockAcquire,
          PgLibPqYSQLBackendCrash) {
  auto conn1 = ASSERT_RESULT(Connect());
  auto conn2 = ASSERT_RESULT(Connect());
  ASSERT_NOK(conn1.Fetch("SELECT pg_stat_statements_reset()"));
  ASSERT_NOK(conn2.Fetch("SELECT 1"));

  // validate that this query is added to yb_terminated_queries
  auto conn3 = ASSERT_RESULT(Connect());
  const string get_yb_terminated_queries =
    "SELECT query_text, termination_reason FROM yb_terminated_queries";
  auto row = ASSERT_RESULT((conn3.FetchRow<std::string, std::string>(get_yb_terminated_queries)));
  ASSERT_EQ(row, (decltype(row){"SELECT pg_stat_statements_reset()", "Terminated by SIGKILL"}));
}

// The postmaster does not release AIO state, so a backend killed while holding any must restart
// every child. test_aio leaves that state outside a critical section and without locks, so the AIO
// check can validate that the postmaster refuses the cleanup.
namespace {

constexpr auto kAioStateWarning = "cannot cleanup after a process that left AIO state behind";

Status WaitForPgSleep(PGConn* conn, int32_t pid) {
  return WaitFor([conn, pid]() -> Result<bool> {
    auto wait_event = VERIFY_RESULT(conn->FetchRow<std::string>(Format(
        "SELECT COALESCE(wait_event, '') FROM pg_stat_activity WHERE pid = $0", pid)));
    return wait_event == "PgSleep";
  }, 30s * kTimeMultiplier, Format("Backend $0 to sleep", pid));
}

Status WaitForRestart(PGConn* conn) {
  return WaitFor([conn]() -> Result<bool> {
    return !conn->Fetch("SELECT 1").ok();
  }, 30s * kTimeMultiplier, "Postmaster to restart all children");
}

} // namespace

TEST_F(PgLibPqTest, TestPgBackendKillWithAioHandle) {
  auto conn = ASSERT_RESULT(Connect());
  auto other_conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE EXTENSION test_aio"));
  const auto pid = ASSERT_RESULT(conn.FetchRow<int32_t>("SELECT pg_backend_pid()"));

  TestThreadHolder thread_holder;
  thread_holder.AddThreadFunctor([&conn] {
    // handle_get() keeps its handle until the statement ends.
    ASSERT_NOK(conn.Fetch("SELECT handle_get(), pg_sleep(600)"));
  });
  ASSERT_OK(WaitForPgSleep(&other_conn, pid));

  LogWaiter log_waiter(cluster_->tablet_server(0), kAioStateWarning);
  ASSERT_EQ(kill(pid, SIGKILL), 0);
  ASSERT_OK(log_waiter.WaitFor(30s * kTimeMultiplier));
  thread_holder.JoinAll();
  ASSERT_OK(WaitForRestart(&other_conn));
}

TEST_F(PgLibPqTest, TestPgBackendKillInAioBatchMode) {
  auto conn = ASSERT_RESULT(Connect());
  auto other_conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE EXTENSION test_aio"));
  const auto pid = ASSERT_RESULT(conn.FetchRow<int32_t>("SELECT pg_backend_pid()"));

  // Batch mode stays on until the transaction ends.
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Fetch("SELECT batch_start()"));

  LogWaiter log_waiter(cluster_->tablet_server(0), kAioStateWarning);
  ASSERT_EQ(kill(pid, SIGKILL), 0);
  ASSERT_OK(log_waiter.WaitFor(30s * kTimeMultiplier));
  ASSERT_OK(WaitForRestart(&other_conn));
}

TEST_F(PgLibPqTest, TestPgBackendKillAfterAioHandleReleased) {
  auto conn = ASSERT_RESULT(Connect());
  auto other_conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE EXTENSION test_aio"));
  const auto pid = ASSERT_RESULT(conn.FetchRow<int32_t>("SELECT pg_backend_pid()"));
  ASSERT_OK(conn.Fetch("SELECT handle_get_release()"));

  LogWaiter log_waiter(cluster_->tablet_server(0), kAioStateWarning);
  ASSERT_EQ(kill(pid, SIGKILL), 0);

  // The dead backend leaves pg_stat_activity only if the postmaster cleaned up after it; a restart
  // would instead break other_conn and fail the wait.
  ASSERT_OK(WaitFor([&other_conn, pid]() -> Result<bool> {
    return VERIFY_RESULT(other_conn.FetchRow<int64_t>(Format(
        "SELECT COUNT(*) FROM pg_stat_activity WHERE pid = $0", pid))) == 0;
  }, 30s * kTimeMultiplier, Format("Backend $0 to be cleaned up", pid)));
  ASSERT_FALSE(log_waiter.IsEventOccurred());
}

TEST_F_EX(PgLibPqTest,
          YB_DISABLE_TEST_IN_TSAN(TestWebserverKill),
          PgLibPqYSQLBackendCrash) {
  string postmaster_pid = ASSERT_RESULT(GetPostmasterPid());

  for (int i = 0; i < 50; i++) {
    ASSERT_OK(WaitFor([postmaster_pid]() -> Result<bool> {
      // The Mac implementation of pgrep has a bug and requires -P before -f.
      // Otherwise, the -f argument is ignored.
      auto count = VERIFY_RESULT(RunShellProcess(
          Format("pgrep -P $0 -f 'YSQL webserver' | wc -l", postmaster_pid)));
      return count.find("1") != string::npos;
    }, 2500ms, "Webserver restarting..."));
    // Same Mac quirk as above: -P must precede -f, or this kills unrelated processes.
    ASSERT_OK(RunShellProcess(Format("pkill -9 -P $0 -f 'YSQL webserver'", postmaster_pid)));
  }
}

TEST_F_EX(PgLibPqTest, YB_LINUX_ONLY_TEST(TestOomScoreAdjPGBackend), PgLibPqYSQLBackendCrash) {
  auto conn = ASSERT_RESULT(Connect());
  auto backend_pid = ASSERT_RESULT(conn.FetchRow<int32_t>("SELECT pg_backend_pid()"));
  std::string file_name = "/proc/" + std::to_string(backend_pid) + "/oom_score_adj";
  std::ifstream fPtr(file_name);
  std::string oom_score_adj;
  getline(fPtr, oom_score_adj);
  ASSERT_EQ(oom_score_adj, expected_backend_oom_score);
}

TEST_F_EX(PgLibPqTest, YB_LINUX_ONLY_TEST(TestOomScoreAdjPGWebserver), PgLibPqYSQLBackendCrash) {
  string postmaster_pid = ASSERT_RESULT(GetPostmasterPid());

  // Get the webserver pid using postmaster pid
  auto webserver_pid = ASSERT_RESULT(RunShellProcess(
      Format("pgrep -f 'YSQL webserver' -P $0", postmaster_pid)));
  webserver_pid.erase(std::remove(webserver_pid.begin(), webserver_pid.end(), '\n'),
                      webserver_pid.end());

  // Check the webserver's OOM score
  std::string file_name = "/proc/" + webserver_pid + "/oom_score_adj";
  std::ifstream fPtr(file_name);
  std::string oom_score_adj;
  getline(fPtr, oom_score_adj);
  ASSERT_EQ(oom_score_adj, expected_webserver_oom_score);
}

class PgLibPqPgssQtextLeakTest : public PgLibPqTest {
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgLibPqTest::UpdateMiniClusterOptions(options);
    options->replication_factor = 1;
    // Auto-analyze tries to create its backing table at RF3, which fails
    // with only one tserver and causes cascading backend crashes.
    options->extra_tserver_flags.push_back("--ysql_enable_auto_analyze=false");
    options->extra_tserver_flags.push_back(
        "--ysql_pg_conf_csv=yb_enable_memory_tracking=true");
  }

  int GetNumMasters() const override { return 1; }
  int GetNumTabletServers() const override { return 1; }
};

// Verify that repeatedly hitting an encoding error in pg_stat_statements does
// not leak the qtext file buffer. Before the palloc_extended fix, the buffer
// was allocated with malloc and freed only on the normal exit path. An
// ereport(ERROR) from pg_any_to_server would longjmp past the free(), leaking
// the entire buffer on every call.
TEST_F(PgLibPqPgssQtextLeakTest, TestNoMemoryLeakOnCorruptedPgssQtext) {
  constexpr int kNumPopulateQueries = 500;
  constexpr int kPgMaxIdentifierLen = 63;  // NAMEDATALEN - 1
  const int kLeakIterations = RegularBuildVsSanitizers(2000, 500);
  // The sanitizer threshold is set well above the ASAN baseline overhead (issue #31709):
  // 500 iterations of the error path accumulate ~200 MB of RSS from ASAN's shadow memory,
  // redzones, allocator metadata, and per-error ereport/longjmp cleanup state -- not from
  // the leak this test guards against. Before bumping to 400 MB, runs consistently landed
  // at ~203 MB and tipped over the previous 200 MB threshold ~28% of the time. A real
  // regression of the qtext-buffer leak would add file_size * iterations of growth (with
  // ASAN's per-allocation overhead on top -- empirically ~4x), so a threshold of 400 MB
  // still detects an unfixed leak comfortably while leaving room for ASAN measurement
  // noise. The non-sanitizer threshold (50 MB) is unchanged.
  const int64_t kMaxRssGrowthKb = RegularBuildVsSanitizers(50, 400) * 1024;
  constexpr size_t kCorruptOffset = 500;

  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE EXTENSION IF NOT EXISTS pg_stat_statements"));
  ASSERT_OK(conn.Fetch("SELECT pg_stat_statements_reset()"));

  // Populate pg_stat_statements with unique queries so the qtext file grows large.
  // Each query uses a padded CTE name to maximize per-entry size.
  for (int i = 0; i < kNumPopulateQueries; ++i) {
    std::string cte_name = Format("q_$0", i);
    while (cte_name.size() < kPgMaxIdentifierLen) {
      cte_name += '_';
    }
    ASSERT_OK(conn.FetchFormat(
        "WITH $0 AS (SELECT 1) SELECT * FROM $0 a1, $0 a2, $0 a3", cte_name));
  }

  auto entry_count = ASSERT_RESULT(conn.FetchRow<PGUint64>(
      "SELECT COUNT(*) FROM pg_stat_statements WHERE query LIKE '%q\\_%' ESCAPE '\\'"));
  LOG(INFO) << "pg_stat_statements populated with " << entry_count << " entries";
  ASSERT_EQ(entry_count, kNumPopulateQueries);

  auto data_dir = ASSERT_RESULT(conn.FetchRow<std::string>("SHOW data_directory"));
  std::string qtext_path = JoinPathSegments(data_dir, "pg_stat_tmp/pgss_query_texts.stat");

  // Inject an invalid UTF-8 byte (0xFF) into the qtext file. This causes
  // pg_any_to_server to throw ERROR on the entry that spans this offset.
  std::string file_contents;
  {
    std::ifstream ifs(qtext_path, std::ios::binary);
    ASSERT_TRUE(ifs.good()) << "Failed to open qtext file: " << qtext_path;
    file_contents.assign(
        std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
  }
  LOG(INFO) << "Query text file: " << qtext_path << " (" << file_contents.size() << " bytes)";
  ASSERT_GT(file_contents.size(), kCorruptOffset);

  file_contents[kCorruptOffset] = static_cast<char>(0xFF);
  {
    std::ofstream ofs(qtext_path, std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(ofs.good()) << "Failed to write qtext file: " << qtext_path;
    ofs.write(file_contents.data(), file_contents.size());
  }

  auto backend_pid = ASSERT_RESULT(conn.FetchRow<int32_t>("SELECT pg_backend_pid()"));

  auto get_backend_rss_kb = [&conn, backend_pid]() -> Result<int64_t> {
    auto rss_bytes = VERIFY_RESULT(conn.FetchRow<int64_t>(Format(
        "SELECT yb_pg_stat_get_backend_rss_mem_bytes(beid) "
        "FROM pg_stat_get_backend_idset() AS beid "
        "WHERE pg_stat_get_backend_pid(beid) = $0", backend_pid)));
    return rss_bytes / 1024;
  };

  auto rss_before = ASSERT_RESULT(get_backend_rss_kb());
  LOG(INFO) << "Backend PID: " << backend_pid << ", RSS before: " << rss_before << " KB";

  for (int i = 0; i < kLeakIterations; ++i) {
    auto result = conn.Fetch("SELECT count(*) FROM pg_stat_statements");
    ASSERT_NOK(result);
    ASSERT_STR_CONTAINS(result.status().ToString(), "invalid byte sequence");
  }

  auto rss_after = ASSERT_RESULT(get_backend_rss_kb());
  int64_t rss_growth_kb = rss_after - rss_before;
  LOG(INFO) << "RSS before: " << rss_before << " KB, after: " << rss_after
            << " KB, growth: " << rss_growth_kb << " KB";

  ASSERT_LT(rss_growth_kb, kMaxRssGrowthKb)
      << Format(
             "RSS grew by $0 KB ($1 MB) after $2 iterations - likely memory leak. "
             "File was $3 bytes; theoretical leak if unfixed: ~$4 MB.",
             rss_growth_kb, rss_growth_kb / 1024, kLeakIterations, file_contents.size(),
             (static_cast<int64_t>(file_contents.size()) * kLeakIterations) / (1024 * 1024));
}

TEST_F_EX(PgLibPqTest, YbcTableProperties, PgLibPqTestRF1) {
  const string kDatabaseName = "yugabyte";
  const string kTableName = "test";

  auto conn = ASSERT_RESULT(ConnectToDB(kDatabaseName));
  ASSERT_OK(conn.Execute("CREATE TABLE test (k int, v int, PRIMARY KEY (k ASC))"));
  ASSERT_OK(conn.Execute("INSERT INTO test SELECT i, i FROM generate_series(1,100) AS i"));
  const string query1 = "SELECT * FROM yb_table_properties('test'::regclass)";
  auto row = ASSERT_RESULT((
      conn.FetchRow<PGUint64, PGUint64, bool, std::optional<PGOid>, std::optional<PGOid>>(query1)));
  ASSERT_EQ(row, (decltype(row){1, 0, false, std::nullopt, std::nullopt}));
  const string query2 = "SELECT * FROM yb_get_range_split_clause('test'::regclass)";
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<std::string>(query2)), "");
  const TabletId tablet_to_split = ASSERT_RESULT(GetSingleTabletId(kTableName));
  LOG(INFO) << "tablet_to_split: " << tablet_to_split;
  auto output = ASSERT_RESULT(RunYbAdminCommand("flush_table ysql.yugabyte test"));
  LOG(INFO) << "flush_table command output: " << output;

  output = ASSERT_RESULT(
      RunYbAdminCommand(Format("split_tablet $0", tablet_to_split)));
  LOG(INFO) << "split_tablet command output: " << output;

  // Wait for the tablet split to complete.
  auto client = ASSERT_RESULT(cluster_->CreateClient());
  auto table_id = ASSERT_RESULT(GetTableIdByTableName(client.get(), kDatabaseName, kTableName));
  google::protobuf::RepeatedPtrField<master::TabletLocationsPB> tablets;
  do {
    std::this_thread::sleep_for(1s);
    ASSERT_OK(client->GetTabletsFromTableId(table_id, 0, &tablets));
  } while (tablets.size() < 2);
  ASSERT_EQ(tablets.size(), 2);

  // Execute simple command to update table's partitioning at pggate side.
  // The split_tablet command does not increment catalog version or table
  // schema version. It increments partition_list_version.
  ASSERT_OK(conn.FetchFormat("SELECT count(*) FROM $0", kTableName));

  row = ASSERT_RESULT((
      conn.FetchRow<PGUint64, PGUint64, bool, std::optional<PGOid>, std::optional<PGOid>>(query1)));
  ASSERT_EQ(row, (decltype(row){2, 0, false, std::nullopt, std::nullopt}));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<std::string>(query2)), "SPLIT AT VALUES ((51))");
}

TEST_F(PgLibPqTest, AggrSystemColumn) {
  const string kDatabaseName = "yugabyte";
  auto conn = ASSERT_RESULT(ConnectToDB(kDatabaseName));

  // Count oid column which is a system column.
  const auto count_oid = ASSERT_RESULT(conn.FetchRow<PGUint64>("SELECT COUNT(oid) FROM pg_type"));

  // Count oid column which is a system column, but cast oid to int.
  const auto count_oid_int = ASSERT_RESULT(
      conn.FetchRow<PGUint64>("SELECT COUNT(oid::int) FROM pg_type"));
  // Should get the same count.
  ASSERT_EQ(count_oid_int, count_oid);

  // Count typname column which is a regular column.
  const auto count_typname = ASSERT_RESULT(
      conn.FetchRow<PGUint64>("SELECT COUNT(typname) FROM pg_type"));
  // Should get the same count.
  ASSERT_EQ(count_oid, count_typname);

  // Test unsupported system columns which would otherwise get the same count as shown
  // in vanilla Postgres.
  ASSERT_NOK(conn.Fetch("SELECT COUNT(ctid) FROM pg_type"));
  ASSERT_NOK(conn.Fetch("SELECT COUNT(cmin) FROM pg_type"));
  ASSERT_NOK(conn.Fetch("SELECT COUNT(cmax) FROM pg_type"));
  ASSERT_NOK(conn.Fetch("SELECT COUNT(xmin) FROM pg_type"));
  ASSERT_NOK(conn.Fetch("SELECT COUNT(xmax) FROM pg_type"));

  // Test SUM(oid) results in error.
  ASSERT_NOK(conn.Fetch("SELECT SUM(oid) FROM pg_type"));
}

class PgLibPqLegacyColocatedDBTest : public PgLibPqTest {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    // Override the flag value set in parent class PgLibPqTest to enable to create legacy colocated
    // databases.
    options->extra_master_flags.emplace_back("--ysql_legacy_colocated_database_creation=true");
  }
};

class PgLibPqLegacyColocatedDBFailOnConflictTest : public PgLibPqLegacyColocatedDBTest {
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    UpdateMiniClusterFailOnConflict(options);
    PgLibPqLegacyColocatedDBTest::UpdateMiniClusterOptions(options);
  }
};

TEST_F_EX(PgLibPqTest, LegacyColocatedDBTableColocation, PgLibPqLegacyColocatedDBTest) {
  TestTableColocation(GetLegacyColocatedDBTabletLocations);
}

// Test for ensuring that transaction conflicts work as expected for colocated tables in a legacy
// colocated database.
TEST_F_EX(PgLibPqTest,
    TxnConflictsForColocatedTablesInLegacyColocatedDB,
    PgLibPqLegacyColocatedDBFailOnConflictTest) {
  auto conn = ASSERT_RESULT(Connect());
  const string database_name = "test_db";
  ASSERT_OK(conn.ExecuteFormat("CREATE DATABASE $0 WITH colocation = true", database_name));
  PerformSimultaneousTxnsAndVerifyConflicts("test_db" /* database_name */, true /* colocated */);
}

// Ensure tablet bootstrap doesn't crash when replaying change metadata operations
// for a deleted colocated table in a legacy colocated database.
TEST_F_EX(PgLibPqTest,
    ReplayDeletedTableInLegacyColocatedDB, PgLibPqLegacyColocatedDBTest) {
  PGConn conn = ASSERT_RESULT(Connect());
  const string database_name = "test_db";
  ASSERT_OK(conn.ExecuteFormat("CREATE DATABASE $0 WITH colocation = true", database_name));
  FlushTablesAndPerformBootstrap(
      "test_db" /* database_name */, 30 /* timeout_secs */, true /* colocated */,
      false /* test_backward_compatibility */);
}

class PgLibPqLegacyColocatedDBTestSmallTSTimeout : public PgLibPqTestSmallTSTimeout {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    // Override the flag value set in parent class to enable to create legacy colocated
    // databases.
    options->extra_master_flags.emplace_back("--ysql_legacy_colocated_database_creation=true");
    options->extra_master_flags.emplace_back("--tserver_unresponsive_timeout_ms=8000");
    options->extra_master_flags.emplace_back("--unresponsive_ts_rpc_timeout_ms=10000");
    options->extra_tserver_flags.emplace_back("--follower_unavailable_considered_failed_sec=8");
  }
};

// Test that adding a tserver and removing a tserver causes the colocation tablet of a legacy
// database to adjust raft configuration off the old tserver and onto the new tserver.
TEST_F_EX(PgLibPqTest, LoadBalanceSingleLegacyColocatedDB,
    PgLibPqLegacyColocatedDBTestSmallTSTimeout) {
  TestLoadBalanceSingleColocatedDB(GetLegacyColocatedDBTabletLocations);
}

// Like PgLibPqLoadBalanceMultipleDBsTest but for legacy colocated databases.
class PgLibPqLegacyLoadBalanceMultipleDBsTest : public PgLibPqLoadBalanceMultipleDBsTest {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgLibPqLoadBalanceMultipleDBsTest::UpdateMiniClusterOptions(options);
    options->extra_master_flags.push_back("--ysql_legacy_colocated_database_creation=true");
  }
};

// Test that adding a tserver causes colocation tablets of legacy colocated databases to offload
// tablet-peers to the new tserver.
TEST_F_EX(PgLibPqTest, LoadBalanceMultipleLegacyColocatedDB,
    PgLibPqLegacyLoadBalanceMultipleDBsTest) {
  TestLoadBalanceMultipleColocatedDB(GetLegacyColocatedDBTabletLocations);
}

class PgLibPqLegacyColocatedDBTableColocationEnabledByDefaultTest
    : public PgLibPqTableColocationEnabledByDefaultTest {
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgLibPqTableColocationEnabledByDefaultTest::UpdateMiniClusterOptions(options);
    options->extra_master_flags.emplace_back("--ysql_legacy_colocated_database_creation=true");
  }
};

TEST_F_EX(PgLibPqTest,
    LegacyColocatedDBTableColocationEnabledByDefault,
    PgLibPqLegacyColocatedDBTableColocationEnabledByDefaultTest) {
  TestTableColocationEnabledByDefault(GetLegacyColocatedDBTabletLocations);
}

// Instead of introducing test sleeps in the code, use wait-on-conflict feature to make testing the
// timeout functionality easier.
class PgLibPqTestStatementTimeout : public PgLibPqTest {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgLibPqTest::UpdateMiniClusterOptions(options);
    options->extra_tserver_flags.push_back(
        Format("--ysql_pg_conf_csv=statement_timeout=$0", kClientStatementTimeoutSeconds * 1000));
    options->extra_tserver_flags.push_back("--enable_wait_queues=true");
  }

  Result<std::future<Status>> ExpectBlockedAsync(
      pgwrapper::PGConn* conn, const std::string& query) {
    auto status = std::async(std::launch::async, [&conn, query]() {
      return conn->Execute(query);
    });

    RETURN_NOT_OK(WaitFor([&conn] () {
      return conn->IsBusy();
    }, 1s * kTimeMultiplier, "Wait for blocking request to be submitted to the query layer"));
    return status;
  }

 protected:
  static constexpr int kClientStatementTimeoutSeconds = 4;
};

TEST_F_EX(
    PgLibPqTest, YB_DISABLE_TEST_IN_TSAN(TestStatementTimeout), PgLibPqTestStatementTimeout) {
  auto setup_conn = ASSERT_RESULT(Connect());

  ASSERT_OK(setup_conn.Execute("CREATE TABLE foo (k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(setup_conn.Execute("insert into foo VALUES (1, 1)"));

  auto conn1 = ASSERT_RESULT(Connect());
  auto conn2 = ASSERT_RESULT(Connect());

  ASSERT_OK(conn1.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(conn2.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));

  ASSERT_OK(conn1.Execute("UPDATE foo SET v=v+10 WHERE k=1"));

  auto status_future =
      ASSERT_RESULT(ExpectBlockedAsync(&conn2, "UPDATE foo SET v=v+100 WHERE k=1"));

  SleepFor(MonoDelta::FromSeconds(kClientStatementTimeoutSeconds * 2));
  // conn2 should not wait on conn1 to release the lock, for reporting back the
  // timeout error to the client.
  ASSERT_OK(WaitFor([&status_future] () {
    return status_future.wait_for(0s) == std::future_status::ready;
  }, 1s, "Wait for status_future to be available"));
  ASSERT_NOK(status_future.get());
}

class PgOidCollisionTestBase : public PgLibPqTest {
 protected:
  void RestartClusterWithOidAllocator(bool per_database) {
    cluster_->Shutdown();
    const string oid_allocator_gflag =
        Format("--ysql_enable_pg_per_database_oid_allocator=$0",
               per_database ? "true" : "false");
    const string create_database_retry_gflag =
        Format("--ysql_enable_create_database_oid_collision_retry=$0",
               ysql_enable_create_database_oid_collision_retry ? "true" : "false");
    LOG(INFO) << "Restart cluster with " << oid_allocator_gflag << " "
              << create_database_retry_gflag;
    for (size_t i = 0; i != cluster_->num_masters(); ++i) {
      cluster_->master(i)->mutable_flags()->push_back(oid_allocator_gflag);
    }
    for (size_t i = 0; i != cluster_->num_tablet_servers(); ++i) {
      cluster_->tablet_server(i)->mutable_flags()->push_back(oid_allocator_gflag);
      cluster_->tablet_server(i)->mutable_flags()->push_back(create_database_retry_gflag);
    }
    ASSERT_OK(cluster_->Restart());
  }

  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgLibPqTest::UpdateMiniClusterOptions(options);
    // The tests assert exact OIDs from the global allocator. The bootstrap's CREATE TABLE draws
    // from that allocator at runtime, and a wait cannot give those OIDs back.
    options->extra_master_flags.emplace_back("--ysql_yb_enable_listen_notify=false");
  }

  bool ysql_enable_create_database_oid_collision_retry = true;
};

class PgOidCollisionTest
    : public PgOidCollisionTestBase,
      public ::testing::WithParamInterface<bool> {
};

INSTANTIATE_TEST_CASE_P(PgOidCollisionTest,
                        PgOidCollisionTest,
                        ::testing::Values(false, true));

// Test case for PG per-database oid allocation.
// Using the old PG global oid allocation method, we can hit the following OID collision.
// Connections used in the example:
// Connection 1 on tserver 0 (Conn1) && Connection 2 on tserver 1 (Conn2)
// Example:
// Conn1: CREATE TABLE tbl (k INT); -- tbl OID: 16384
// Conn1: CREATE MATERIALIZED VIEW mv AS SELECT * FROM tbl; -- mv OID: 16387, mv relfilenode: 16387
// Conn1: REFRESH MATERIALIZED VIEW mv; -- mv OID: 16387, mv relfilenode: 16391
// Conn1: CREATE DATABASE db2; -- Used to trigger the same range of OID allocation on tserver 1
// Conn2: \c db2
// Conn2: CREATE TABLE trigger_oid_allocation (k INT); -- trigger_oid_allocation OID: 16384
// Conn2: create 4 dummy types to increase OID
// Conn2: \c yugabyte
// Conn2: CREATE TABLE danger (k INT); -- danger OID: 16391 (same as relfilenode of mv, so danger
// and refreshed mv uses the same table id in DocDB as well)
TEST_P(PgOidCollisionTest, MaterializedViewPgOidCollisionFromTservers) {
  const bool ysql_enable_pg_per_database_oid_allocator = GetParam();
  RestartClusterWithOidAllocator(ysql_enable_pg_per_database_oid_allocator);
  const string db2 = "db2";
  // Tserver 0
  auto conn1 = ASSERT_RESULT(Connect());
  ASSERT_OK(conn1.Execute("CREATE TABLE tbl (k INT)"));
  ASSERT_OK(conn1.Execute("CREATE MATERIALIZED VIEW mv AS SELECT * FROM tbl"));
  ASSERT_OK(conn1.Execute("REFRESH MATERIALIZED VIEW mv"));
  ASSERT_OK(conn1.ExecuteFormat("CREATE DATABASE $0", db2));
  // Tserver 1
  LOG(INFO) << "Make a new connection to a different node at index 1";
  pg_ts = cluster_->tablet_server(1);
  auto conn2 = ASSERT_RESULT(ConnectToDB(db2));
  ASSERT_OK(conn2.Execute("CREATE TABLE trigger_oid_allocation (k INT)"));
  for (int i = 0; i < 4; ++i) {
    ASSERT_OK(conn2.ExecuteFormat("CREATE TYPE dummy$0", i));
  }
  conn2 = ASSERT_RESULT(Connect());
  auto status = conn2.Execute("CREATE TABLE danger (k INT, V INT)");
  if (ysql_enable_pg_per_database_oid_allocator) {
    ASSERT_OK(status);
    ASSERT_OK(conn2.Execute("INSERT INTO danger VALUES (1, 1)"));
    // Verify
    ASSERT_OK(conn1.FetchMatrix("SELECT * FROM mv", 0, 1));
    auto row = ASSERT_RESULT((conn1.FetchRow<int32_t, int32_t>("SELECT * FROM danger")));
    ASSERT_EQ(row, (decltype(row){1, 1}));
  } else {
    ASSERT_TRUE(status.IsNetworkError()) << status;
    ASSERT_STR_CONTAINS(status.ToString(), "Duplicate table");
  }
}

// Test case for PG per-database oid allocation based on issue #15468.
// meta-cache cannot handle table id resue.
// Using the old PG global oid allocation method, we can hit the following OID collision.
// Connections used in the example:
// Connection 1 on tserver 0 (Conn1) && Connection 2 on tserver 1 (Conn2)
// Example:
// Conn1: CREATE DATABASE db2;
// Conn1: CREATE TABLE tbl (k INT); -- tbl OID: 16385
// Conn2: \c db2
// Conn2: CREATE TYPE dummy;
// Conn2: \c yugabyte
// Conn2: SELECT COUNT(*) FROM tbl;
// Conn2: DROP TABLE tbl;
// -- danger OID: 16385 (same as table id of deleted table tbl)
// Conn2: CREATE TABLE danger (k INT, v INT);
// Conn2: INSERT INTO danger SELECT i, i from generate_series(1, 100) i;
// This test will fail in DEBUG builds because table ID reuse will trigger certain DCHECK failure.
TEST_P(PgOidCollisionTest, YB_RELEASE_ONLY_TEST(MetaCachePgOidCollisionFromTservers)) {
  const bool ysql_enable_pg_per_database_oid_allocator = GetParam();
  RestartClusterWithOidAllocator(ysql_enable_pg_per_database_oid_allocator);
  const string dbname = "db2";
  // Tserver 0
  auto conn1 = ASSERT_RESULT(Connect());
  ASSERT_OK(conn1.ExecuteFormat("CREATE DATABASE $0", dbname));
  ASSERT_OK(conn1.Execute("CREATE TABLE tbl (k INT)"));
  // Tserver 1
  LOG(INFO) << "Make a new connection to a different node at index 1";
  pg_ts = cluster_->tablet_server(1);
  auto conn2 = ASSERT_RESULT(ConnectToDB(dbname));
  ASSERT_OK(conn2.Execute("CREATE TYPE dummy"));
  conn2 = ASSERT_RESULT(ConnectToDB("yugabyte"));
  ASSERT_OK(conn2.Fetch("SELECT COUNT(*) FROM tbl"));
  ASSERT_OK(conn2.Execute("DROP TABLE tbl"));
  ASSERT_OK(conn2.Execute("CREATE TABLE danger (k INT, v INT)"));
  auto status = conn2.Execute("INSERT INTO danger SELECT i, i from generate_series(1, 100) i");
  if (ysql_enable_pg_per_database_oid_allocator) {
    ASSERT_OK(status);
    // Verify
    ASSERT_EQ(ASSERT_RESULT(conn1.FetchRow<PGUint64>("SELECT COUNT(*) FROM danger")), 100);
  } else {
    ASSERT_TRUE(status.IsNetworkError()) << status;
    ASSERT_STR_CONTAINS(status.ToString(), "Tablet deleted:");
  }
}

class PgOidCollisionCreateDatabaseTest
    : public PgOidCollisionTestBase,
    public ::testing::WithParamInterface<std::pair<bool, bool>> {
};

INSTANTIATE_TEST_CASE_P(PgOidCollisionCreateDatabaseTest,
                        PgOidCollisionCreateDatabaseTest,
                        ::testing::Values(std::make_pair(false, false),
                                          std::make_pair(false, true),
                                          std::make_pair(true, false),
                                          std::make_pair(true, true)));

// Test case for PG per-database oid allocation.
// Using the old PG global oid allocation method, we can hit the following OID collision.
// for PG CREATE DATABASE.
// Connections used in the example:
// Connection 1 on tserver 0 (Conn1) && Connection 2 on tserver 1 (Conn2)
// Example:
// Conn1: CREATE DATABASE db1; -- db1 OID: 16384; OID range: [16384, 16640) on tserver 0
// -- db2 OID: 16385; db2 is used to trigger the same range of OID allocation on tserver 1
// Conn1: CREATE DATABASE db2;
// Conn1: DROP DATABASE db1;
// Conn2: \c db2
// Conn2: CREATE DATABASE db3; -- db3 OID: 16384; OID range: [16384, 16640) on tserver 1
// ERROR:  Keyspace 'db3' already exists
// Using a per-database PG oid allocator, or retry CREATE DATABASE on oid
// collision, the CREATE DATABASE OID collision issue can be solved.
TEST_P(PgOidCollisionCreateDatabaseTest, CreateDatabasePgOidCollisionFromTservers) {
  const bool ysql_enable_pg_per_database_oid_allocator = GetParam().first;
  ysql_enable_create_database_oid_collision_retry = GetParam().second;
  RestartClusterWithOidAllocator(ysql_enable_pg_per_database_oid_allocator);
  // Verify the keyspace already exists issue still doesn't exist if we disable retry CREATE
  // DATABASE because we use new PG per-database oid allocation.
  const string db1 = "db1";
  const string db2 = "db2";
  const string db3 = "db3";

  // Tserver 0
  // if ysql_enable_pg_per_database_oid_allocator=true
  //   template1's range [16384, 16640) is allocated on tserver 0
  // else
  //   yugabyte's range [16384, 16640) is allocated on tserver 0
  auto conn1 = ASSERT_RESULT(Connect());
  ASSERT_OK(conn1.ExecuteFormat("CREATE DATABASE $0", db1));
  ASSERT_OK(conn1.ExecuteFormat("CREATE DATABASE $0", db2));
  ASSERT_OK(conn1.ExecuteFormat("DROP DATABASE $0", db1));

  // Tserver 1
  // if ysql_enable_pg_per_database_oid_allocator=true
  //   template1's range [16640, 16896) is allocated on tserver 1
  // else
  //   db2's range [16384, 16640) is allocated on tserver 1
  LOG(INFO) << "Make a new connection to a different node at index 1";
  pg_ts = cluster_->tablet_server(1);
  auto conn2 = ASSERT_RESULT(ConnectToDB(db2));
  auto db_oid_fetcher = [&conn2] (const std::string& db_name) {
    return conn2.FetchRow<PGOid>(
        Format("SELECT oid FROM pg_database WHERE datname = \'$0\'", db_name));
  };
  auto status = conn2.ExecuteFormat("CREATE DATABASE $0", db3);
  if (ysql_enable_pg_per_database_oid_allocator) {
    ASSERT_OK(status);
    // Verify no OID collision and the expected OID is used.
    const auto db3_oid = ASSERT_RESULT(db_oid_fetcher(db3));
    ASSERT_EQ(db3_oid, 16640);
  } else if (ysql_enable_create_database_oid_collision_retry) {
    ASSERT_OK(status);
    // Verify internally retry CREATE DATABASE works.
    const auto db3_oid = ASSERT_RESULT(db_oid_fetcher(db3));
    ASSERT_EQ(db3_oid, 16386);
  } else {
    // Verify the keyspace already exists issue still exists if we disable retry.
    // Creation of db3 on Tserver 1 uses 16384 as the next available oid.
    ASSERT_TRUE(status.IsNetworkError()) << status;
    ASSERT_STR_CONTAINS(status.ToString(), "Keyspace with id");
    ASSERT_STR_CONTAINS(status.ToString(), "already exists");
  }
}

// This test shows interop between using the old PG allocator and new PG
// allocator.
TEST_P(PgOidCollisionTest, TablespaceOidCollision) {
  const bool ysql_enable_pg_per_database_oid_allocator = GetParam();
  // Restart the cluster using the specified PG OID allocator.
  RestartClusterWithOidAllocator(ysql_enable_pg_per_database_oid_allocator);
  auto conn = ASSERT_RESULT(Connect());
  const int32_t num_system_tablespaces = 2; // pg_default and pg_global
  const int32_t num_tablespaces = 512; // two allocation chunks of OIDs.
  // Create some tablespaces using the specified PG OID allocator.
  for (int i = 0; i < num_tablespaces; i++) {
    ASSERT_OK(conn.ExecuteFormat("CREATE TABLESPACE tp$0 LOCATION '/data'", i));
  }
  const string shared_pg_table = "pg_tablespace";
  const string count_oid_query =
    Format("SELECT count(oid) FROM $0", shared_pg_table);
  const string max_oid_query =
    Format("SELECT max(oid) FROM $0", shared_pg_table);
  auto count_oid = ASSERT_RESULT(conn.FetchRow<int64_t>(count_oid_query));
  auto max_oid = ASSERT_RESULT(conn.FetchRow<PGOid>(max_oid_query));
  ASSERT_EQ(count_oid, num_tablespaces + num_system_tablespaces);
  ASSERT_EQ(max_oid, kPgFirstNormalObjectId + num_tablespaces - 1);

  // Restart the cluster using the opposite PG OID allocator.
  RestartClusterWithOidAllocator(!ysql_enable_pg_per_database_oid_allocator);
  conn = ASSERT_RESULT(Connect());
  // Create some more tablespaces using the opposite PG OID allocator.
  // We should not see any OID collision. The PG function DoesOidExistInRelation
  // should keep generate new OID until we find one not in the shared table.
  for (int i = num_tablespaces; i < num_tablespaces * 2; i++) {
    ASSERT_OK(conn.ExecuteFormat("CREATE TABLESPACE tp$0 LOCATION '/data'", i));
  }
  count_oid = ASSERT_RESULT(conn.FetchRow<int64_t>(count_oid_query));
  max_oid = ASSERT_RESULT(conn.FetchRow<PGOid>(max_oid_query));
  ASSERT_EQ(count_oid, num_tablespaces * 2 + num_system_tablespaces);
  ASSERT_EQ(max_oid, kPgFirstNormalObjectId + num_tablespaces * 2 - 1);
}

class PgOidCollisionReservedNormalOid
    : public PgOidCollisionTestBase {
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgOidCollisionTestBase::UpdateMiniClusterOptions(options);
    // This gflag simulates the scenario that OIDs < 65532 are already allocated
    // so the next OID to allocate will be FirstNormalObjectId + 49148 = 65532.
    options->extra_tserver_flags.push_back(
        Format("--TEST_ysql_oid_prefetch_adjustment=49148"));
  }
};

TEST_F(PgOidCollisionReservedNormalOid, PgOidCollisionSystemPostgresTest) {
  auto conn = ASSERT_RESULT(Connect());
  for (int i = 0; i < 4; i++) {
    ASSERT_OK(conn.ExecuteFormat("CREATE DATABASE test_db$0", i));
  }
  conn = ASSERT_RESULT(ConnectToDB("test_db3"));
  for (int i = 0; i < 2; i++) {
    ASSERT_OK(conn.ExecuteFormat("CREATE TABLE t$0 (id int)", i));
  }
  ASSERT_OK(conn.Execute("CREATE TABLE t(k SERIAL, v INT)"));
  auto query = "SELECT oid FROM pg_database WHERE oid >= 16384"s;
  auto values = ASSERT_RESULT(conn.FetchRows<PGOid>(query));
  std::unordered_set<PgOid> user_created_db_oids;
  for (const auto& oid : values) {
    user_created_db_oids.insert(oid);
  }
  std::unordered_set<PgOid> expected = std::unordered_set<PgOid>(
     {65532, 65533, 65534, 65536});
  ASSERT_TRUE(user_created_db_oids == expected) << yb::ToString(user_created_db_oids);
  auto client = ASSERT_RESULT(cluster_->CreateClient());
  master::GetNamespaceInfoResponsePB namespace_info;
  ASSERT_OK(client->GetNamespaceInfo("system_postgres", YQL_DATABASE_PGSQL, &namespace_info));

  const auto db_oid = CHECK_RESULT(GetPgsqlDatabaseOid(
      namespace_info.namespace_().id()));
  // Make sure the reserved db_oid for system_postgres hasn't changed otherwise
  // the value of --TEST_ysql_oid_prefetch_adjustment in this test needs to be
  // adjusted.
  ASSERT_EQ(db_oid, 65535);
}

class PgLibPqTempTest: public PgLibPqTest {
 public:
  Status TestDeletedByQuery(
      const std::vector<string>& relnames, const string& query, PGConn* conn) {
    std::vector<string> filepaths;
    filepaths.reserve(relnames.size());
    for (const string& relname : relnames) {
      string pg_filepath = VERIFY_RESULT(
          conn->FetchRow<std::string>(Format("SELECT pg_relation_filepath('$0')", relname)));
      filepaths.push_back(JoinPathSegments(pg_ts->GetRootDir(), "pg_data", pg_filepath));
    }
    for (const string& filepath : filepaths) {
      SCHECK(Env::Default()->FileExists(filepath), IllegalState,
             Format("File $0 should exist, but does not", filepath));
    }
    RETURN_NOT_OK(conn->Execute(query));
    for (const string& filepath : filepaths) {
      SCHECK(!Env::Default()->FileExists(filepath), IllegalState,
             Format("File $0 should not exist, but does", filepath));
    }
    return Status::OK();
  }

  Status TestRemoveTempTable(bool is_drop) {
    PGConn conn = VERIFY_RESULT(Connect());
    RETURN_NOT_OK(conn.Execute("CREATE TEMP TABLE foo (k INT PRIMARY KEY, v INT)"));
    const string schema = VERIFY_RESULT(GetSchemaName("foo", &conn));
    RETURN_NOT_OK(conn.ExecuteFormat("CREATE TABLE $0.bar (k INT PRIMARY KEY, v INT)", schema));

    string command = is_drop ? "DROP TABLE foo, bar" : "DISCARD TEMP";
    RETURN_NOT_OK(TestDeletedByQuery({"foo", "foo_pkey", "bar", "bar_pkey"}, command, &conn));
    return Status::OK();
  }

  Status TestRemoveTempSequence(bool is_drop) {
    PGConn conn = VERIFY_RESULT(Connect());
    RETURN_NOT_OK(conn.Execute("CREATE TEMP SEQUENCE foo"));
    const string schema = VERIFY_RESULT(GetSchemaName("foo", &conn));
    RETURN_NOT_OK(conn.ExecuteFormat("CREATE SEQUENCE $0.bar ", schema));

    if (is_drop) {
      // TODO(#880): use single call to drop both sequences at the same time.
      RETURN_NOT_OK(TestDeletedByQuery({"foo"}, "DROP SEQUENCE foo", &conn));
      RETURN_NOT_OK(TestDeletedByQuery({"bar"}, "DROP SEQUENCE bar", &conn));
    } else {
      RETURN_NOT_OK(TestDeletedByQuery({"foo", "bar"}, "DISCARD TEMP", &conn));
    }
    return Status::OK();
  }
};

// Test that the physical storage for a temporary sequence is removed
// when calling DROP SEQUENCE.
TEST_F(PgLibPqTempTest, DropTempSequence) {
  ASSERT_OK(TestRemoveTempSequence(true));
}

// Test that the physical storage for a temporary sequence is removed
// when calling DISCARD TEMP.
TEST_F(PgLibPqTempTest, DiscardTempSequence) {
  ASSERT_OK(TestRemoveTempSequence(false));
}

// Test that the physical storage for a temporary table and index are removed
// when calling DROP TABLE.
TEST_F(PgLibPqTempTest, DropTempTable) {
  ASSERT_OK(TestRemoveTempTable(true));
}

// Test that the physical storage for a temporary table and index are removed
// when calling DISCARD TEMP.
TEST_F(PgLibPqTempTest, DiscardTempTable) {
  ASSERT_OK(TestRemoveTempTable(false));
}

// Drop Sequence test.
TEST_F(PgLibPqTest, DropSequenceTest) {
  PGConn conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE SEQUENCE foo"));

  // Verify that if DROP SEQUENCE fails, the sequence is actually not
  // dropped.
  ASSERT_OK(conn.Execute("SET yb_test_fail_next_ddl=1"));
  ASSERT_NOK(conn.Execute("DROP SEQUENCE foo"));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int64_t>("SELECT nextval('foo')")), 1);

  // Verify same behavior for sequences created using CREATE TABLE.
  ASSERT_OK(conn.Execute("CREATE TABLE t (k SERIAL)"));
  ASSERT_OK(conn.Execute("SET yb_test_fail_next_ddl=1"));
  ASSERT_NOK(conn.Execute("DROP SEQUENCE t_k_seq CASCADE"));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int64_t>("SELECT nextval('t_k_seq')")), 1);

  // Verify same behavior is seen while trying to drop the table.
  ASSERT_OK(conn.Execute("SET yb_test_fail_next_ddl=1"));
  ASSERT_NOK(conn.Execute("DROP TABLE t"));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int64_t>("SELECT nextval('t_k_seq')")), 2);

  // Verify that if DROP SEQUENCE is successful, we cannot query the sequence
  // anymore.
  ASSERT_OK(conn.Execute("DROP SEQUENCE foo"));
  ASSERT_NOK(conn.FetchRow<int64_t>("SELECT nextval('foo')"));
}

TEST_F(PgLibPqTest, TempTableViewFileCountTest) {
  const std::string kTableName = "foo";
  PGConn conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.ExecuteFormat("CREATE TEMP TABLE $0 (k INT)", kTableName));

  // Check that only one file is present in this database and that corresponds to temp table foo.
  auto query = Format(
      "SELECT pg_ls_dir('$0/pg_data/' || substring(pg_relation_filepath('$1') from '.*/')) ~  "
      "('t[0-9]_' || '$1'::regclass::oid::text)",
      pg_ts->GetRootDir(), kTableName);
  auto values = ASSERT_RESULT(conn.FetchRows<bool>(query));
  ASSERT_EQ(values, decltype(values){true});

  ASSERT_OK(conn.ExecuteFormat("CREATE VIEW tempview AS SELECT * FROM $0", kTableName));

  // Check that no new files are created on view creation.
  values = ASSERT_RESULT(conn.FetchRows<bool>(query));
  ASSERT_EQ(values, decltype(values){true});
}

// Test to verify backends with the same backend id do not operate on the
// same temporary table namespace.
TEST_F(PgLibPqTest, TempTableMultiNodeNamespaceConflict) {
  const std::string kTableName = "foo";
  const std::string kTableName2 = "foo2";
  auto* ts1 = cluster_->tserver_daemons()[0];
  auto* ts2 = cluster_->tserver_daemons()[1];
  auto conn1 = ASSERT_RESULT(PGConnBuilder({
        .host = ts1->bind_host(),
        .port = ts1->ysql_port(),
      }).Connect());
  auto conn2 = ASSERT_RESULT(PGConnBuilder({
        .host = ts2->bind_host(),
        .port = ts2->ysql_port(),
      }).Connect());
  ASSERT_OK(conn1.ExecuteFormat("CREATE TEMP TABLE $0 (k INT)", kTableName));
  ASSERT_OK(conn1.ExecuteFormat("CREATE TEMP TABLE $0 (k INT)", kTableName2));
  ASSERT_OK(conn2.ExecuteFormat("CREATE TEMP TABLE $0 (k INT)", kTableName));
  ASSERT_OK(conn1.ExecuteFormat("INSERT INTO $0 VALUES (1), (2), (3)", kTableName));
  ASSERT_OK(conn1.ExecuteFormat("INSERT INTO $0 VALUES (4), (5), (6)", kTableName2));

  ASSERT_OK(conn2.ExecuteFormat("DROP TABLE $0", kTableName));
  auto rows = ASSERT_RESULT((
      conn1.FetchRows<int32_t>(Format("SELECT * FROM $0", kTableName))));
  ASSERT_EQ(rows, (decltype(rows){1, 2, 3}));
  conn2.Reset();
  rows = ASSERT_RESULT((
      conn1.FetchRows<int32_t>(Format("SELECT * FROM $0", kTableName2))));
  ASSERT_EQ(rows, (decltype(rows){4, 5, 6}));
}

TEST_F(PgLibPqTest, CatalogCacheMemoryLeak) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_vmodule) = "libpq_utils*=1";
  auto conn1 = ASSERT_RESULT(Connect());
  auto conn2 = ASSERT_RESULT(Connect());
  ASSERT_OK(conn1.Execute("SET log_statement='ALL';"));
  ASSERT_OK(conn2.Execute("SET log_statement='ALL';"));
  auto query = "SELECT total_bytes, used_bytes FROM "
               "pg_get_backend_memory_contexts() "
               "WHERE name = 'CacheMemoryContext'"s;
  string stable_result;
  for (int i = 0; i < 20; i++) {
    ASSERT_OK(BumpCatalogVersion(1, &conn1));
    // Wait for heartbeat to propagate the new catalog version to trigger
    // catalog cache refresh on conn2.
    SleepFor(2s);
    auto result = ASSERT_RESULT(conn2.FetchAllAsString(query));
    LOG(INFO) << "result: " << result;
    if (stable_result.empty()) {
      stable_result = result;
    } else {
      // If each catalog cache refresh had a memory leak in cache memory,
      // then this assertion would fail.
      ASSERT_EQ(result, stable_result);
    }
  }
}

// Previously used regex pattern to filter and get catalog table name, not used currently
// and kept for future uses.
[[maybe_unused]] static std::optional<std::string> GetCatalogTableNameFromIndexName(
  const string& index_name
) {
  static const std::regex table_name_regex(
    "(pg_propgraph_label_property|"
    "pg_propgraph_element_label|"
    "pg_propgraph_element|"
    "pg_propgraph_property|"
    "pg_propgraph_label|"
    "pg_publication_namespace|"
    "pg_foreign_data_wrapper|"
    "pg_largeobject_metadata|"
    "pg_replication_origin|"
    "pg_statistic_ext_data|"
    "pg_yb_catalog_version|"
    "pg_partitioned_table|"
    "pg_subscription_rel|"
    "pg_db_role_setting|"
    "pg_publication_rel|"
    "pg_yb_role_profile|"
    "pg_foreign_server|"
    "pg_event_trigger|"
    "pg_foreign_table|"
    "pg_parameter_acl|"
    "pg_shdescription|"
    "pg_statistic_ext|"
    "pg_ts_config_map|"
    "pg_yb_tablegroup|"
    "pg_auth_members|"
    "pg_subscription|"
    "pg_user_mapping|"
    "pg_yb_migration|"
    "pg_default_acl|"
    "pg_description|"
    "pg_largeobject|"
    "pg_publication|"
    "pg_ts_template|"
    "pg_constraint|"
    "pg_conversion|"
    "pg_init_privs|"
    "pg_shseclabel|"
    "pg_tablespace|"
    "pg_yb_profile|"
    "pg_aggregate|"
    "pg_attribute|"
    "pg_collation|"
    "pg_extension|"
    "pg_namespace|"
    "pg_statistic|"
    "pg_transform|"
    "pg_ts_config|"
    "pg_ts_parser|"
    "pg_database|"
    "pg_inherits|"
    "pg_language|"
    "pg_operator|"
    "pg_opfamily|"
    "pg_seclabel|"
    "pg_sequence|"
    "pg_shdepend|"
    "pg_attrdef|"
    "pg_opclass|"
    "pg_rewrite|"
    "pg_trigger|"
    "pg_ts_dict|"
    "pg_amproc|"
    "pg_authid|"
    "pg_depend|"
    "pg_policy|"
    "pg_class|"
    "pg_index|"
    "pg_range|"
    "pg_amop|"
    "pg_cast|"
    "pg_enum|"
    "pg_proc|"
    "pg_type|"
    "pg_am)_.*");

  std::smatch match;
  if (std::regex_search(index_name, match, table_name_regex)) {
    return match[1].str();
  }
  return std::nullopt;
}

TEST_F(PgLibPqTest, CatalogCacheIdMissMetricsTest) {
  auto conn_a = ASSERT_RESULT(Connect());
  conn_a = ASSERT_RESULT(Connect());
  ASSERT_OK(conn_a.Execute("CREATE TABLE t_a (key INT, value TEXT)"));
  ASSERT_OK(conn_a.Execute("INSERT INTO t_a (key, value) VALUES (1, 'hello')"));
  ASSERT_OK(conn_a.Fetch("SELECT * FROM t_a"));

  const auto db_a_oid = ASSERT_RESULT(conn_a.FetchRow<PGOid>(
      "SELECT oid FROM pg_database WHERE datname = current_database()"));
  const auto db_a_oid_str = std::to_string(db_a_oid);

  constexpr auto kSecondDbName = "catalog_cache_metrics_db_b";
  ASSERT_OK(conn_a.ExecuteFormat("CREATE DATABASE $0", kSecondDbName));
  auto conn_b = ASSERT_RESULT(ConnectToDB(kSecondDbName));
  ASSERT_OK(conn_b.Execute("CREATE TABLE t_b (key INT, value TEXT)"));
  ASSERT_OK(conn_b.Execute("INSERT INTO t_b (key, value) VALUES (2, 'world')"));
  ASSERT_OK(conn_b.Execute("DELETE FROM t_b WHERE key = 2"));
  ASSERT_OK(conn_b.Fetch("SELECT * FROM t_b"));

  const auto db_b_oid = ASSERT_RESULT(conn_b.FetchRow<PGOid>(
      "SELECT oid FROM pg_database WHERE datname = current_database()"));
  const auto db_b_oid_str = std::to_string(db_b_oid);

  ASSERT_NE(db_a_oid, db_b_oid)
      << "Both connections resolved to the same database OID; per-DB attribution "
         "cannot be tested. db_a=" << db_a_oid_str << ", db_b=" << db_b_oid_str;
  LOG(INFO) << "Per-DB metric db_oids under test: " << db_a_oid_str
            << " and " << db_b_oid_str;

  EasyCurl c;
  faststring buf;

  auto prometheus_metrics = GetPrometheusMetrics();
  auto json_metrics = GetJsonMetrics();

  for (const auto& metrics : {json_metrics, prometheus_metrics}) {
    auto is_per_db = [](const YsqlMetric& m) {
      return m.labels.find("db_oid") != m.labels.end();
    };

    int64_t expected_total_cache_misses = 0;
    for (const auto& metric : metrics) {
      if (metric.name.find("yb_ysqlserver_CatalogCacheMisses") != std::string::npos &&
          metric.labels.find("table_name") == metric.labels.end()) {
        expected_total_cache_misses = metric.value;
        break;
      }
    }
    ASSERT_GT(expected_total_cache_misses, 0);
    LOG(INFO) << "Expected total cache misses: " << expected_total_cache_misses;

    // Bucket per-DB rows by metric and table.
    using PerDbMap =
        std::unordered_map<std::string, std::unordered_map<std::string, int64_t>>;
    PerDbMap per_db_index;
    PerDbMap per_db_table;
    PerDbMap per_db_list;
    PerDbMap per_db_neg;
    std::unordered_set<std::string> observed_db_oids;
    std::unordered_map<std::string, int64_t> per_db_total_by_db_oid;
    size_t per_db_row_count = 0;

    for (const auto& metric : metrics) {
      if (!is_per_db(metric) ||
          metric.labels.find("table_name") == metric.labels.end()) {
        continue;
      }
      const auto& table_name = metric.labels.at("table_name");

      PerDbMap* per_db_bucket = nullptr;
      if (metric.name.find("yb_ysqlserver_CatalogCacheTableMisses") != std::string::npos) {
        per_db_bucket = &per_db_table;
      } else if (metric.name.find("yb_ysqlserver_CatalogCacheListMisses") != std::string::npos) {
        per_db_bucket = &per_db_list;
      } else if (metric.name.find("yb_ysqlserver_CatalogCacheNegMisses") != std::string::npos) {
        per_db_bucket = &per_db_neg;
      } else if (metric.name.find("yb_ysqlserver_CatalogCacheMisses") != std::string::npos) {
        per_db_bucket = &per_db_index;
      } else {
        continue;
      }

      const auto& ns_id = metric.labels.at("db_oid");
      (*per_db_bucket)[table_name][ns_id] += metric.value;
      observed_db_oids.insert(ns_id);
      per_db_total_by_db_oid[ns_id] += metric.value;
      ++per_db_row_count;
      LOG_IF(INFO, metric.value > 0)
          << "Per-DB " << metric.name << " { table_name=" << table_name
          << ", db_oid=" << ns_id << " } = " << metric.value;
    }

    ASSERT_GT(per_db_row_count, 0)
        << "Expected at least one per-database catalog cache metric row to be emitted";

    // Both test databases must show up in the per-DB rows
    std::string observed_db_oids_str;
    for (const auto& ns : observed_db_oids) {
      if (!observed_db_oids_str.empty()) observed_db_oids_str += ", ";
      observed_db_oids_str += ns;
    }
    ASSERT_TRUE(observed_db_oids.count(db_a_oid_str))
        << "Expected per-DB metrics to include db_oid=" << db_a_oid_str
        << " (database A), but only observed: [" << observed_db_oids_str << "]";
    ASSERT_TRUE(observed_db_oids.count(db_b_oid_str))
        << "Expected per-DB metrics to include db_oid=" << db_b_oid_str
        << " (database B), but only observed: [" << observed_db_oids_str << "]";

    // Each test database must have attributed a positive count somewhere across
    // its per-DB rows. If db_b's counts were misattributed to db_a (or vice
    // versa), one of these totals would be zero.
    ASSERT_GT(per_db_total_by_db_oid[db_a_oid_str], 0)
        << "Database A (" << db_a_oid_str
        << ") has no per-DB catalog cache misses attributed to it";
    ASSERT_GT(per_db_total_by_db_oid[db_b_oid_str], 0)
        << "Database B (" << db_b_oid_str
        << ") has no per-DB catalog cache misses attributed to it";

    // Sum all per-DB CatalogCacheMisses rows (across every table_name and
    // every db_oid) and verify it matches the total CatalogCacheMisses metric.
    int64_t total_per_db_index_misses = 0;
    for (const auto& [table_name, by_ns] : per_db_index) {
      for (const auto& [ns_id, value] : by_ns) {
        total_per_db_index_misses += value;
      }
    }
    ASSERT_EQ(expected_total_cache_misses, total_per_db_index_misses)
        << "Sum of per-DB CatalogCacheMisses rows (" << total_per_db_index_misses
        << ") does not match the grand total (" << expected_total_cache_misses << ")";

    // Make sure at least one per-DB list-miss or neg-miss row was emitted.
    int64_t total_list_misses = 0;
    int64_t total_neg_misses = 0;
    for (const auto& [table_name, by_ns] : per_db_list) {
      for (const auto& [ns_id, value] : by_ns) total_list_misses += value;
    }
    for (const auto& [table_name, by_ns] : per_db_neg) {
      for (const auto& [ns_id, value] : by_ns) total_neg_misses += value;
    }
    LOG(INFO) << "Total list misses: " << total_list_misses
              << ", total neg misses: " << total_neg_misses;
    ASSERT_GT(total_list_misses + total_neg_misses, 0)
        << "Expected at least some per-DB list or neg misses to be recorded";
  }
}

// Shrinks the per-DB catalog cache metrics array to 2 entries with a single per-DB slot
// at index 0 and the catchall slot at index 1. Every DB metric that is recorded after the
// dedicated slot is claimed should be aggregated into the catchall slot.
class PgLibPqCatalogCacheCatchallTest : public PgLibPqTest {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgLibPqTest::UpdateMiniClusterOptions(options);
    options->extra_tserver_flags.emplace_back(
        "--ysql_pg_conf_csv=yb_pg_metrics.db_catalog_cache_metrics_max_entries=2");
  }
};

TEST_F_EX(PgLibPqTest, CatalogCacheMetricsCatchallSlotTest,
          PgLibPqCatalogCacheCatchallTest) {
  constexpr int kNumTestDbs = 3;
  std::vector<std::string> test_db_names;
  std::vector<std::string> test_db_oids;
  test_db_names.reserve(kNumTestDbs);
  test_db_oids.reserve(kNumTestDbs);
  for (int i = 0; i < kNumTestDbs; ++i) {
    test_db_names.emplace_back(Format("catchall_db_$0", i));
  }

  auto conn_setup = ASSERT_RESULT(Connect());
  for (const auto& db_name : test_db_names) {
    ASSERT_OK(conn_setup.ExecuteFormat("CREATE DATABASE $0", db_name));
  }
  ASSERT_OK(conn_setup.Fetch("SELECT 1"));

  for (const auto& db_name : test_db_names) {
    auto conn = ASSERT_RESULT(ConnectToDB(db_name));
    ASSERT_OK(conn.Execute("CREATE TABLE t (key INT, value TEXT)"));
    ASSERT_OK(conn.Execute("INSERT INTO t (key, value) VALUES (1, 'hello')"));
    ASSERT_OK(conn.Fetch("SELECT * FROM t"));

    const auto oid = ASSERT_RESULT(conn.FetchRow<PGOid>(
        "SELECT oid FROM pg_database WHERE datname = current_database()"));
    test_db_oids.emplace_back(std::to_string(oid));
    LOG(INFO) << "Test DB " << db_name << " oid=" << test_db_oids.back();
  }

  // Bucket per-DB catalog cache miss values by db_oid.
  auto bucket_per_db_misses = [](const std::vector<YsqlMetric>& metrics) {
    std::unordered_map<std::string, int64_t> totals;
    for (const auto& m : metrics) {
      if (m.labels.find("db_oid") == m.labels.end() ||
          m.labels.find("table_name") == m.labels.end()) {
        continue;
      }
      const bool is_cc_metric =
          m.name.find("yb_ysqlserver_CatalogCacheMisses") != std::string::npos ||
          m.name.find("yb_ysqlserver_CatalogCacheTableMisses") != std::string::npos ||
          m.name.find("yb_ysqlserver_CatalogCacheListMisses") != std::string::npos ||
          m.name.find("yb_ysqlserver_CatalogCacheNegMisses") != std::string::npos;
      if (!is_cc_metric) continue;
      totals[m.labels.at("db_oid")] += m.value;
    }
    return totals;
  };

  auto find_or_zero = [](const std::unordered_map<std::string, int64_t>& m,
                       const std::string& k) -> int64_t {
    auto it = m.find(k);
    return it == m.end() ? 0 : it->second;
  };

  constexpr const char* kCatchallNamespaceId = "0";

  // Snapshot the catchall before triggering another overflow DB.
  const auto totals_before_json = bucket_per_db_misses(GetJsonMetrics());
  const auto totals_before_prom = bucket_per_db_misses(GetPrometheusMetrics());
  const int64_t catchall_before_json = find_or_zero(totals_before_json, kCatchallNamespaceId);
  const int64_t catchall_before_prom = find_or_zero(totals_before_prom, kCatchallNamespaceId);
  LOG(INFO) << "Catchall total before extra DB: json=" << catchall_before_json
            << ", prom=" << catchall_before_prom;

  ASSERT_GT(catchall_before_json, 0)
      << "Expected catchall (json) to accumulate misses from initial overflow DBs";
  ASSERT_GT(catchall_before_prom, 0)
      << "Expected catchall (prom) to accumulate misses from initial overflow DBs";

  // With only one dedicated per-DB slot, at most one test DB has its own row.
  int test_dbs_with_own_slot = 0;
  for (const auto& oid : test_db_oids) {
    if (totals_before_json.count(oid)) ++test_dbs_with_own_slot;
  }
  ASSERT_LE(test_dbs_with_own_slot, 1)
      << "With max_entries=2 only one test DB may claim the dedicated slot; "
         "observed " << test_dbs_with_own_slot;

  // Trigger more misses from new DB, should increment last slot
  constexpr const char* kExtraDbName = "catchall_db_extra";
  ASSERT_OK(conn_setup.ExecuteFormat("CREATE DATABASE $0", kExtraDbName));
  auto extra_conn = ASSERT_RESULT(ConnectToDB(kExtraDbName));
  ASSERT_OK(extra_conn.Execute("CREATE TABLE t (key INT, value TEXT)"));
  ASSERT_OK(extra_conn.Execute("INSERT INTO t (key, value) VALUES (1, 'hi')"));
  ASSERT_OK(extra_conn.Fetch("SELECT * FROM t"));

  const auto totals_after_json = bucket_per_db_misses(GetJsonMetrics());
  const auto totals_after_prom = bucket_per_db_misses(GetPrometheusMetrics());
  const int64_t catchall_after_json = find_or_zero(totals_after_json, kCatchallNamespaceId);
  const int64_t catchall_after_prom = find_or_zero(totals_after_prom, kCatchallNamespaceId);
  LOG(INFO) << "Catchall total after extra DB: json=" << catchall_after_json
            << ", prom=" << catchall_after_prom;

  ASSERT_GT(catchall_after_json, catchall_before_json)
      << "Catchall (json) did not grow after extra overflow DB";
  ASSERT_GT(catchall_after_prom, catchall_before_prom)
      << "Catchall (prom) did not grow after extra overflow DB";
}

// Base fixture for the ysql_preload_pg_authid_for_auth tests. Enables full
// catalog preload and disables the relcache init file, so each fresh backend
// rebuilds its catalog caches and the pg_authid auth/startup reads are real
// cache misses unless the preload populates them before authentication.
// (ysql_preload_pg_authid_for_auth is effectively start-time: it is read during
// backend startup, so the two cases are exercised by separate fixtures rather
// than a runtime flag toggle.)
class PgPreloadPgAuthidTestBase : public PgLibPqTest {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgLibPqTest::UpdateMiniClusterOptions(options);
    options->extra_tserver_flags.emplace_back("--ysql_catalog_preload_additional_tables=true");
    options->extra_tserver_flags.emplace_back(
        "--ysql_enable_relcache_init_optimization=false");
    for (const auto& flag : ExtraTServerFlags()) {
      options->extra_tserver_flags.emplace_back(flag);
    }
  }

  virtual std::vector<std::string> ExtraTServerFlags() const { return {}; }

  // Returns the pg_authid catalog cache misses incurred while opening `n` fresh
  // backends. Each runs a query and is then closed so its startup miss counters
  // are flushed to the shared YSQL metrics.
  Result<int64_t> PgAuthidMissesForFreshConnections(int n) {
    const auto pg_authid_misses = [this]() -> Result<int64_t> {
      auto res = GetCatCacheTableMissMetric("pg_authid");
      // The per-table metric is absent until the first such miss is recorded.
      if (!res.ok() && res.status().IsNotFound()) {
        return 0;
      }
      return res;
    };
    const auto before = VERIFY_RESULT(pg_authid_misses());
    for (int i = 0; i < n; ++i) {
      auto conn = VERIFY_RESULT(Connect());
      RETURN_NOT_OK(conn.Fetch("SELECT 1"));
    }
    // Let the just-closed backends' metrics propagate to the YSQL webserver.
    std::this_thread::sleep_for(3s * kTimeMultiplier);
    const auto delta = VERIFY_RESULT(pg_authid_misses()) - before;
    LOG(INFO) << "pg_authid catalog cache miss delta over " << n
              << " fresh connections: " << delta;
    return delta;
  }
};

// ysql_preload_pg_authid_for_auth defaults to true.
class PgPreloadPgAuthidEnabledTest : public PgPreloadPgAuthidTestBase {};

class PgPreloadPgAuthidDisabledTest : public PgPreloadPgAuthidTestBase {
 protected:
  std::vector<std::string> ExtraTServerFlags() const override {
    return {"--ysql_preload_pg_authid_for_auth=false"};
  }
};

// pg_authid is read by name during authentication (to fetch the stored
// password) and again during backend startup (by name for session-user setup
// and by OID for the superuser check). Those reads happen before the regular
// catalog cache preload, so with the preload disabled each fresh backend incurs
// pg_authid catalog cache misses.
TEST_F_EX(PgLibPqTest, YbPreloadPgAuthidForAuthDisabled, PgPreloadPgAuthidDisabledTest) {
  ASSERT_RESULT(Connect());  // warm up the cluster's catalog state
  ASSERT_GT(ASSERT_RESULT(PgAuthidMissesForFreshConnections(5)), 0)
      << "with ysql_preload_pg_authid_for_auth=false, fresh connections should "
         "incur pg_authid catalog cache misses";
}

// With the preload enabled (default), the pg_authid caches are populated before
// authentication, so fresh backends incur no pg_authid catalog cache misses.
TEST_F_EX(PgLibPqTest, YbPreloadPgAuthidForAuthEnabled, PgPreloadPgAuthidEnabledTest) {
  ASSERT_RESULT(Connect());  // warm up the cluster's catalog state
  ASSERT_EQ(ASSERT_RESULT(PgAuthidMissesForFreshConnections(5)), 0)
      << "with ysql_preload_pg_authid_for_auth=true, fresh connections should "
         "incur no pg_authid catalog cache misses";
}

class PgCatalogPreloadCacheListTestBase : public PgLibPqTest {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgLibPqTest::UpdateMiniClusterOptions(options);
    options->extra_tserver_flags.emplace_back("--ysql_enable_auto_analyze=false");
    for (const auto& flag : ExtraTServerFlags()) {
      options->extra_tserver_flags.emplace_back(flag);
    }
  }

  virtual std::vector<std::string> ExtraTServerFlags() const { return {}; }

  // A view and a partitioned table make the relcache build look up the caches it needs.
  Status CreateTestObjects() {
    auto conn = VERIFY_RESULT(Connect());
    RETURN_NOT_OK(conn.Execute("CREATE TABLE t (k INT PRIMARY KEY, a INT, b INT)"));
    RETURN_NOT_OK(conn.Execute("CREATE INDEX ON t (a, b)"));
    RETURN_NOT_OK(conn.Execute("CREATE VIEW v AS SELECT * FROM t"));
    RETURN_NOT_OK(
        conn.Execute("CREATE TABLE p (k INT, PRIMARY KEY (k ASC)) PARTITION BY RANGE (k)"));
    return conn.Execute("CREATE TABLE p1 PARTITION OF p FOR VALUES FROM (0) TO (10)");
  }

  // Catalog cache misses, keyed by the index of the catalog cache.
  std::unordered_map<std::string, int64_t> GetCatalogCacheMisses() {
    std::unordered_map<std::string, int64_t> misses;
    for (const auto& metric : GetJsonMetrics()) {
      const auto it = metric.labels.find("table_name");
      if (metric.name.find("yb_ysqlserver_CatalogCacheMisses") != std::string::npos &&
          it != metric.labels.end()) {
        misses[it->second] += metric.value;
      }
    }
    return misses;
  }

  // Runs the query and returns the catalog cache misses it caused, keyed by catalog cache index.
  Result<std::unordered_map<std::string, int64_t>> MissesFor(
      PGConn& conn, const std::string& query) {
    auto before = GetCatalogCacheMisses();
    RETURN_NOT_OK(conn.Fetch(query));
    auto delta = GetCatalogCacheMisses();
    for (auto& [index, misses] : delta) {
      misses -= before[index];
    }
    std::erase_if(delta, [](const auto& entry) { return entry.second == 0; });
    LOG(INFO) << "Catalog cache misses for '" << query << "': " << AsString(delta);
    return delta;
  }

  // The caches the catalog preload looks up itself are filled whatever the flag says.
  static void AssertNoRequiredCacheMisses(std::unordered_map<std::string, int64_t>& misses) {
    for (const auto* index : {
             "pg_am_oid_index", "pg_amproc_fam_proc_index", "pg_authid_oid_index",
             "pg_opclass_oid_index", "pg_collation_oid_index", "pg_database_oid_index",
             "pg_index_indexrelid_index", "pg_namespace_nspname_index",
             "pg_partitioned_table_partrelid_index", "pg_class_oid_index",
             "pg_rewrite_rel_rulename_index", "pg_type_oid_index"}) {
      ASSERT_EQ(misses[index], 0) << index;
    }
  }

  Status SetCacheList(const std::string& value) {
    RETURN_NOT_OK(cluster_->SetFlagOnTServers("ysql_yb_test_catalog_preload_cache_list", value));
    return LoggedWaitFor(
        [this, &value]() -> Result<bool> {
          auto conn = VERIFY_RESULT(Connect());
          return VERIFY_RESULT(conn.FetchRow<std::string>(
                     "SELECT current_setting('yb_test_catalog_preload_cache_list')")) == value;
        },
        30s * kTimeMultiplier, "postgres reloads ysql_yb_test_catalog_preload_cache_list");
  }

  static constexpr auto kAttnameIndex = "pg_attribute_relid_attnam_index";
  static constexpr auto kAttnumIndex = "pg_attribute_relid_attnum_index";
  static constexpr auto kOperatorNameIndex = "pg_operator_oprname_l_r_n_index";
  // Looks up a column of t by name.
  static constexpr auto kAttnameQuery = "SELECT pg_get_serial_sequence('t', 'a')";
  // The parser checks that a system column exists by looking it up by number.
  static constexpr auto kAttnumQuery = "SELECT tableoid FROM t";
  // Operator resolution looks up operators by name, in a list of the OPERNAMENSP cache.
  static constexpr auto kOperatorQuery = "SELECT k FROM t WHERE a = 1";
};

struct CatalogPreloadCacheListParam {
  std::string value;
  bool fills_attname;
  bool fills_attnum;
};

// Forces the full catalog preload with ysql_catalog_preload_additional_tables, so that connection
// start-up and every full catalog cache refresh fill the catalog caches.
class PgCatalogPreloadCacheListTest
    : public PgCatalogPreloadCacheListTestBase,
      public ::testing::WithParamInterface<CatalogPreloadCacheListParam> {
 protected:
  std::vector<std::string> ExtraTServerFlags() const override {
    return {"--ysql_catalog_preload_additional_tables=true",
            "--ysql_yb_test_catalog_preload_cache_list=" + GetParam().value};
  }
};

INSTANTIATE_TEST_CASE_P(, PgCatalogPreloadCacheListTest, ::testing::Values(
    CatalogPreloadCacheListParam{"", true, true},
    // A value of only whitespace counts as empty.
    CatalogPreloadCacheListParam{" ", true, true},
    CatalogPreloadCacheListParam{"pg_attribute", true, true},
    CatalogPreloadCacheListParam{"pg_attribute_relid_attnam_index", true, false},
    CatalogPreloadCacheListParam{"attnum", false, true},
    CatalogPreloadCacheListParam{"pg_class", false, false}));

TEST_P(PgCatalogPreloadCacheListTest, CacheMisses) {
  ASSERT_OK(CreateTestObjects());
  auto ddl_conn = ASSERT_RESULT(Connect());

  // The first statement also reports the misses of the connection start-up.
  auto conn = ASSERT_RESULT(Connect());
  auto misses = ASSERT_RESULT(MissesFor(conn, "SELECT * FROM v, p"));
  ASSERT_NO_FATALS(AssertNoRequiredCacheMisses(misses));
  ASSERT_EQ(misses[kAttnameIndex], 0);
  ASSERT_EQ(misses[kAttnumIndex], 0);

  misses = ASSERT_RESULT(MissesFor(conn, kAttnameQuery));
  ASSERT_EQ(misses[kAttnameIndex] == 0, GetParam().fills_attname);

  misses = ASSERT_RESULT(MissesFor(conn, kAttnumQuery));
  ASSERT_EQ(misses[kAttnumIndex] == 0, GetParam().fills_attnum);

  // A breaking catalog version bump makes the next statement do a full catalog cache refresh,
  // which rebuilds the relcache entry of every index, including its opclass options. Without the
  // ATTNUM cache filled, each lookup there would scan the whole prefetched pg_attribute, so the
  // refresh must not do any.
  const auto refreshes_before = GetMetricValue(GetJsonMetrics(), "CatCacheRefresh");
  ASSERT_OK(IncrementAllDBCatalogVersions(ddl_conn, IsBreakingCatalogVersionChange::kTrue));
  WaitForCatalogVersionToPropagate();
  misses = ASSERT_RESULT(MissesFor(conn, "SELECT * FROM v, p"));
  ASSERT_NO_FATALS(AssertNoRequiredCacheMisses(misses));
  ASSERT_EQ(misses[kAttnameIndex], 0);
  ASSERT_EQ(misses[kAttnumIndex], 0);
  ASSERT_GT(GetMetricValue(GetJsonMetrics(), "CatCacheRefresh"), refreshes_before);
}

// Setting the list turns on the catalog preload, like the additional-tables gflags, and fills
// only the listed caches. The flag takes effect at runtime.
TEST_F_EX(PgLibPqTest, CatalogPreloadCacheListTurnsOnPreload, PgCatalogPreloadCacheListTestBase) {
  ASSERT_OK(CreateTestObjects());

  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Fetch("SELECT 1"));
  ASSERT_GT(ASSERT_RESULT(MissesFor(conn, kOperatorQuery))[kOperatorNameIndex], 0);

  ASSERT_OK(SetCacheList("pg_operator"));
  conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Fetch("SELECT 1"));
  ASSERT_EQ(ASSERT_RESULT(MissesFor(conn, kOperatorQuery))[kOperatorNameIndex], 0);
  ASSERT_GT(ASSERT_RESULT(MissesFor(conn, kAttnameQuery))[kAttnameIndex], 0);
}

class PgCatalogPreloadCacheListOldFlagTest : public PgCatalogPreloadCacheListTestBase {
 protected:
  std::vector<std::string> ExtraTServerFlags() const override {
    return {"--ysql_catalog_preload_additional_table_list=pg_operator"};
  }
};

// If both are set, the list replaces ysql_catalog_preload_additional_table_list.
TEST_F_EX(PgLibPqTest, CatalogPreloadCacheListOverridesOldFlags,
          PgCatalogPreloadCacheListOldFlagTest) {
  ASSERT_OK(CreateTestObjects());

  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Fetch("SELECT 1"));
  ASSERT_EQ(ASSERT_RESULT(MissesFor(conn, kOperatorQuery))[kOperatorNameIndex], 0);

  ASSERT_OK(SetCacheList("pg_attribute"));
  conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Fetch("SELECT 1"));
  ASSERT_GT(ASSERT_RESULT(MissesFor(conn, kOperatorQuery))[kOperatorNameIndex], 0);
  ASSERT_EQ(ASSERT_RESULT(MissesFor(conn, kAttnameQuery))[kAttnameIndex], 0);
}

struct CatalogPreloadCacheSplitParam {
  std::string value;
  std::string query;
  std::string list_index;
  bool fills_list;
};

// Each catalog cache of pg_proc and pg_constraint can be filled on its own. The by-name function
// lists and the foreign key lists are built only when the cache that holds them is filled.
class PgCatalogPreloadCacheSplitTest
    : public PgCatalogPreloadCacheListTestBase,
      public ::testing::WithParamInterface<CatalogPreloadCacheSplitParam> {
 protected:
  std::vector<std::string> ExtraTServerFlags() const override {
    return {"--ysql_yb_test_catalog_preload_cache_list=" + GetParam().value};
  }
};

// Function lookup by name.
constexpr auto kFunctionNameQuery = "SELECT lower('A')";
// Planning a join of two tables reads the foreign keys of each.
constexpr auto kForeignKeyQuery = "SELECT * FROM fk JOIN t ON fk.k = t.k";

INSTANTIATE_TEST_CASE_P(, PgCatalogPreloadCacheSplitTest, ::testing::Values(
    CatalogPreloadCacheSplitParam{
        "PROCOID", kFunctionNameQuery, "pg_proc_proname_args_nsp_index", false},
    CatalogPreloadCacheSplitParam{
        "PROCNAMEARGSNSP", kFunctionNameQuery, "pg_proc_proname_args_nsp_index", true},
    CatalogPreloadCacheSplitParam{
        "CONSTROID", kForeignKeyQuery, "pg_constraint_conrelid_contypid_conname_index", false},
    CatalogPreloadCacheSplitParam{
        "YBCONSTRAINTRELIDTYPIDNAME", kForeignKeyQuery,
        "pg_constraint_conrelid_contypid_conname_index", true}));

TEST_P(PgCatalogPreloadCacheSplitTest, ListMisses) {
  {
    auto conn = ASSERT_RESULT(Connect());
    ASSERT_OK(conn.Execute("CREATE TABLE t (k INT PRIMARY KEY, a INT)"));
    ASSERT_OK(conn.Execute("CREATE TABLE fk (k INT REFERENCES t (k))"));
  }
  auto ddl_conn = ASSERT_RESULT(Connect());
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Fetch("SELECT 1"));
  auto misses = ASSERT_RESULT(MissesFor(conn, GetParam().query));
  ASSERT_EQ(misses[GetParam().list_index] == 0, GetParam().fills_list);

  // A full catalog cache refresh fills the same caches again.
  ASSERT_OK(IncrementAllDBCatalogVersions(ddl_conn, IsBreakingCatalogVersionChange::kTrue));
  WaitForCatalogVersionToPropagate();
  ASSERT_OK(conn.Fetch("SELECT 1"));
  misses = ASSERT_RESULT(MissesFor(conn, GetParam().query));
  ASSERT_EQ(misses[GetParam().list_index] == 0, GetParam().fills_list);
}

// With a partitioned table, the relcache build requests pg_proc and pg_range and fills all their
// caches, also when the list names only some of them or none.
class PgCatalogPreloadCachePartitionedTest
    : public PgCatalogPreloadCacheListTestBase,
      public ::testing::WithParamInterface<std::string> {
 protected:
  std::vector<std::string> ExtraTServerFlags() const override {
    return {"--ysql_yb_test_catalog_preload_cache_list=" + GetParam()};
  }

  static void AssertNoPrefilledCacheMisses(std::unordered_map<std::string, int64_t>& misses) {
    ASSERT_EQ(misses["pg_proc_oid_index"], 0);
    ASSERT_EQ(misses["pg_proc_proname_args_nsp_index"], 0);
    ASSERT_EQ(misses["pg_range_rngtypid_index"], 0);
    ASSERT_EQ(misses["pg_range_rngmultitypid_index"], 0);
  }
};

INSTANTIATE_TEST_CASE_P(, PgCatalogPreloadCachePartitionedTest,
                        ::testing::Values("PROCOID", "PROCNAMEARGSNSP", "pg_attribute",
                                          "pg_database"));

TEST_P(PgCatalogPreloadCachePartitionedTest, PrefilledCacheMisses) {
  {
    auto conn = ASSERT_RESULT(Connect());
    ASSERT_OK(conn.Execute(
        "CREATE TABLE p (k INT, PRIMARY KEY (k ASC)) PARTITION BY RANGE (k)"));
    ASSERT_OK(conn.Execute("CREATE TABLE p1 PARTITION OF p FOR VALUES FROM (0) TO (10)"));
    // Building an expression key looks up its function by OID.
    ASSERT_OK(conn.Execute("CREATE TABLE pe (k INT) PARTITION BY RANGE ((k % 10))"));
    ASSERT_OK(conn.Execute("CREATE TABLE pe1 PARTITION OF pe FOR VALUES FROM (0) TO (5)"));
    // Sorting the bounds of a range-type key looks up the range type.
    ASSERT_OK(conn.Execute("CREATE TABLE pr (r int4range) PARTITION BY RANGE (r)"));
    ASSERT_OK(conn.Execute(
        "CREATE TABLE pr1 PARTITION OF pr FOR VALUES FROM ('[1,2)') TO ('[5,6)')"));
    ASSERT_OK(conn.Execute(
        "CREATE TABLE pr2 PARTITION OF pr FOR VALUES FROM ('[5,6)') TO ('[9,10)')"));
  }
  auto ddl_conn = ASSERT_RESULT(Connect());

  // The first statement also reports the misses of the connection start-up.
  auto conn = ASSERT_RESULT(Connect());
  auto misses = ASSERT_RESULT(MissesFor(conn, kFunctionNameQuery));
  ASSERT_NO_FATALS(AssertNoPrefilledCacheMisses(misses));

  // The type cache keeps the range info of int4range across the refresh, so only a key type that
  // the backend has not seen yet makes the refresh look up pg_range. A multirange key looks up both
  // the multirange and its range.
  ASSERT_OK(ddl_conn.Execute("CREATE TABLE pm (m int8multirange) PARTITION BY RANGE (m)"));
  ASSERT_OK(ddl_conn.Execute(
      "CREATE TABLE pm1 PARTITION OF pm FOR VALUES FROM ('{[1,2)}') TO ('{[5,6)}')"));
  ASSERT_OK(ddl_conn.Execute(
      "CREATE TABLE pm2 PARTITION OF pm FOR VALUES FROM ('{[5,6)}') TO ('{[9,10)}')"));
  ASSERT_OK(IncrementAllDBCatalogVersions(ddl_conn, IsBreakingCatalogVersionChange::kTrue));
  WaitForCatalogVersionToPropagate();
  misses = ASSERT_RESULT(MissesFor(conn, kFunctionNameQuery));
  ASSERT_NO_FATALS(AssertNoPrefilledCacheMisses(misses));
}

// The tserver rejects a value that is not a comma separated list of names, so it never reaches the
// postgres configuration file.
TEST_F_EX(PgLibPqTest, CatalogPreloadCacheListInvalidSyntax, PgCatalogPreloadCacheListTestBase) {
  constexpr auto kValidValue = "pg_attribute";
  ASSERT_OK(SetCacheList(kValidValue));
  for (const auto& invalid_value : {
           "pg_class,",          // empty item
           ",pg_class",
           "pg_class,,ATTNUM",
           "-ATTNAME",           // no exclusions
           "\"ATTNUM\"",         // no quoting
           "pg class"}) {
    ASSERT_NOK(cluster_->SetFlagOnTServers(
        "ysql_yb_test_catalog_preload_cache_list", invalid_value))
        << "Value: '" << invalid_value << "'";
  }
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<std::string>(
                "SELECT current_setting('yb_test_catalog_preload_cache_list')")),
            kValidValue);
}

// Postgres ignores the items that select no preloadable catalog cache and fills the caches the
// other items select.
TEST_F_EX(PgLibPqTest, CatalogPreloadCacheListIgnoresUnknownNames,
          PgCatalogPreloadCacheListTestBase) {
  ASSERT_OK(CreateTestObjects());
  for (const auto& value : {
           "pg_operator,pg_nosuch",     // unknown name
           "pg_operator,default",       // no keywords
           "pg_operator,pg_trigger",    // has no catalog cache
           "pg_operator,pg_inherits",   // its cache is always filled
           "pg_operator,LANGOID"}) {    // on a catalog that is not preloadable
    ASSERT_OK(SetCacheList(value));
    auto conn = ASSERT_RESULT(Connect());
    ASSERT_OK(conn.Fetch("SELECT 1"));
    ASSERT_EQ(ASSERT_RESULT(MissesFor(conn, kOperatorQuery))[kOperatorNameIndex], 0)
        << "Value: '" << value << "'";
  }
}

class PgCatalogPreloadCacheListUnknownNameAtStartupTest
    : public PgCatalogPreloadCacheListTestBase {
 protected:
  std::vector<std::string> ExtraTServerFlags() const override {
    return {"--ysql_yb_test_catalog_preload_cache_list=pg_operator,pg_nosuch"};
  }
};

// An unknown name in the list does not keep postgres from starting.
TEST_F_EX(PgLibPqTest, CatalogPreloadCacheListUnknownNameAtStartup,
          PgCatalogPreloadCacheListUnknownNameAtStartupTest) {
  ASSERT_OK(CreateTestObjects());
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Fetch("SELECT 1"));
  ASSERT_EQ(ASSERT_RESULT(MissesFor(conn, kOperatorQuery))[kOperatorNameIndex], 0);
}

// A full catalog cache refresh does not build the indexes on temp tables: loading their opclass
// options would look up ATTNUM, which the list leaves unfilled. They are built on first use.
TEST_F_EX(PgLibPqTest, CatalogPreloadCacheListTempIndexOptions,
          PgCatalogPreloadCacheListTestBase) {
  ASSERT_OK(SetCacheList("pg_class"));
  auto ddl_conn = ASSERT_RESULT(Connect());
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TEMP TABLE tt (k INT, x TSVECTOR)"));
  ASSERT_OK(conn.Execute("CREATE INDEX tt_x ON tt USING gist (x tsvector_ops (siglen = 100))"));
  ASSERT_OK(conn.Execute(
      "INSERT INTO tt SELECT g, to_tsvector('w' || g) FROM generate_series(1, 100) g"));
  // Reports the misses of the statements above.
  ASSERT_OK(conn.Fetch("SELECT 1"));

  ASSERT_OK(IncrementAllDBCatalogVersions(ddl_conn, IsBreakingCatalogVersionChange::kTrue));
  WaitForCatalogVersionToPropagate();
  auto misses = ASSERT_RESULT(MissesFor(conn, "SELECT 1"));
  ASSERT_EQ(misses[kAttnumIndex], 0);

  ASSERT_TRUE(ASSERT_RESULT(conn.FetchRow<bool>(
      "SELECT pg_get_indexdef('tt_x'::regclass) LIKE '%siglen=''100''%'")));
  ASSERT_OK(conn.Execute("SET enable_seqscan = off"));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int64_t>(
                "SELECT count(*) FROM tt WHERE x @@ to_tsquery('w5')")),
            1);
}

// The list is set for the whole server, so not even a superuser can set it in a session.
TEST_F_EX(PgLibPqTest, CatalogPreloadCacheListNotSettableInSession,
          PgCatalogPreloadCacheListTestBase) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_NOK_STR_CONTAINS(
      conn.Execute("SET yb_test_catalog_preload_cache_list = 'pg_class'"),
      "cannot be changed now");
}

// Enables the regular-backend tserver response cache for the connection-auth
// prefetch (#32063): the connection-auth prefetch batch (pg_authid, ...) is
// served from the tserver response cache, removing the per-connection master
// read for the batch. It requires invalidation messages.
class PgPreloadPgAuthidWithTserverCacheTest : public PgPreloadPgAuthidTestBase {
 protected:
  std::vector<std::string> ExtraTServerFlags() const override {
    return {"--ysql_enable_read_request_cache_for_connection_auth=true",
            "--ysql_yb_enable_invalidation_messages=true"};
  }
};

// Same tserver auth cache, but with the pg_authid catcache preload disabled.
class PgPreloadPgAuthidWithTserverCacheNoPreloadTest
    : public PgPreloadPgAuthidWithTserverCacheTest {
 protected:
  std::vector<std::string> ExtraTServerFlags() const override {
    auto flags = PgPreloadPgAuthidWithTserverCacheTest::ExtraTServerFlags();
    flags.emplace_back("--ysql_preload_pg_authid_for_auth=false");
    return flags;
  }
};

// The two changes are complementary layers and compose: the regular-backend
// tserver response cache (#32063) caches the connection-auth prefetch batch,
// and the pg_authid catcache preload (this change, #31999) populates the PG
// catcache before authentication. Together a fresh backend incurs no pg_authid
// catalog cache misses -- the preload reads pg_authid from the (now cached)
// prefetch buffer and fully loads the catcache.
TEST_F_EX(PgLibPqTest, YbPreloadPgAuthidForAuthWithTserverCache,
          PgPreloadPgAuthidWithTserverCacheTest) {
  ASSERT_RESULT(Connect());  // warm up the cluster + tserver response cache
  ASSERT_EQ(ASSERT_RESULT(PgAuthidMissesForFreshConnections(5)), 0)
      << "with both the pg_authid catcache preload and the regular-backend "
         "tserver auth cache enabled, fresh connections should incur no "
         "pg_authid catalog cache misses";
}

// The tserver response cache for the connection-auth prefetch is a tserver-side
// (master-read) optimization; it does not populate the PG catcache. So with the
// pg_authid catcache preload disabled, fresh backends still incur pg_authid
// catalog cache misses even though the prefetch batch itself is cached -- i.e.
// the tserver auth cache alone does not eliminate per-connection pg_authid
// catalog cache work; the catcache preload (#31999) is also required.
TEST_F_EX(PgLibPqTest, YbPreloadPgAuthidForAuthWithTserverCacheNoPreload,
          PgPreloadPgAuthidWithTserverCacheNoPreloadTest) {
  ASSERT_RESULT(Connect());  // warm up the cluster + tserver response cache
  ASSERT_GT(ASSERT_RESULT(PgAuthidMissesForFreshConnections(5)), 0)
      << "the regular-backend tserver auth cache alone (without the pg_authid "
         "catcache preload) does not eliminate per-connection pg_authid "
         "catalog cache misses";
}

class PgLibPqNegCacheTest : public PgLibPqTest {
 public:
  enum class NegCacheTestType {
    kPreload,
    kNoPreload,
    kNegCache
  };
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    options->extra_tserver_flags.emplace_back(
        "--ysql_pg_conf_csv=yb_debug_log_catcache_events=true");
    PgLibPqTest::UpdateMiniClusterOptions(options);
  }

  struct NegCacheMetrics {
    int64_t total;
    int64_t negative;
  };

  auto runQueryAndGetMetrics(
      PGConn& conn,
      const std::string& query,
      const std::string& catalog_table
    ) -> Result<NegCacheMetrics> {
    auto str = VERIFY_RESULT(
        conn.FetchAllAsString(query));
    LOG(INFO) << "output " << str;

    NegCacheMetrics m;
    m.total = VERIFY_RESULT(GetCatCacheTableMissMetric(catalog_table));
    m.negative = VERIFY_RESULT(GetCatCacheNegMissMetric(catalog_table));
    LOG(INFO) << catalog_table << " total misses " << m.total
              << ", neg misses " << m.negative;
    return m;
  }

  void TestProcoidNegCacheMiss(NegCacheTestType test_type) {
    auto conn = ASSERT_RESULT(Connect());
    ASSERT_OK(conn.Execute("CREATE TABLE test(k TEXT PRIMARY KEY)"));

    auto conn2 = ASSERT_RESULT(Connect());

    const std::string query = "SELECT pg_get_functiondef(9999999)";
    auto m1 = ASSERT_RESULT(runQueryAndGetMetrics(conn2, query, "pg_proc"));
    auto m2 = ASSERT_RESULT(runQueryAndGetMetrics(conn2, query, "pg_proc"));

    switch (test_type) {
      case NegCacheTestType::kNegCache:
        ASSERT_EQ(m2.total, m1.total);
        ASSERT_EQ(m2.negative, m1.negative);
      break;
      case NegCacheTestType::kPreload: FALLTHROUGH_INTENDED;
      case NegCacheTestType::kNoPreload:
        ASSERT_GT(m2.total, m1.total);
        ASSERT_GT(m2.negative, m1.negative);
        break;
    }

    LOG(INFO) << "Testing invalid values for yb_neg_catcache_ids";
    ASSERT_NOK_PG_ERROR_CODE(conn2.Execute("SET yb_neg_catcache_ids='52252'"),
      YBPgErrorCode::YB_PG_INVALID_PARAMETER_VALUE);
    ASSERT_NOK_PG_ERROR_CODE(conn2.Execute("SET yb_neg_catcache_ids='45.14'"),
      YBPgErrorCode::YB_PG_INVALID_PARAMETER_VALUE);
    ASSERT_NOK_PG_ERROR_CODE(conn2.Execute("SET yb_neg_catcache_ids=45.14"),
      YBPgErrorCode::YB_PG_INVALID_PARAMETER_VALUE);
    LOG(INFO) << "Completed invalid tests";

    ASSERT_OK(conn2.Execute("SET yb_neg_catcache_ids='45'"));
    auto m3 = ASSERT_RESULT(runQueryAndGetMetrics(conn2, query, "pg_proc"));

    switch (test_type) {
      case NegCacheTestType::kNegCache:
        ASSERT_EQ(m3.total, m1.total);
        ASSERT_EQ(m3.negative, m1.negative);
      break;
      case NegCacheTestType::kPreload:
        // When preloaded and neg caching now allowed, the table scan is
        // skipped (fully loaded), so neither total nor neg misses
        // increase.
        ASSERT_EQ(m3.total, m2.total);
        ASSERT_EQ(m3.negative, m2.negative);
        break;
      case NegCacheTestType::kNoPreload:
        ASSERT_GT(m3.total, m2.total);
        ASSERT_GT(m3.negative, m2.negative);

        auto m4 = ASSERT_RESULT(runQueryAndGetMetrics(conn2, query, "pg_proc"));
        ASSERT_EQ(m4.total, m3.total);
        ASSERT_EQ(m4.negative, m3.negative);
        break;
    }
  }

  // With AMOPOPID and AMOPSTRATEGY NegCache whitelisted, cache misses should be the same
  // regardless of server flags.
  void TestAmopNegCacheMiss() {
    auto conn = ASSERT_RESULT(Connect());
    ASSERT_OK(conn.Execute("CREATE TABLE test(k TEXT PRIMARY KEY)"));

    auto conn2 = ASSERT_RESULT(Connect());

    const std::string query = "EXPLAIN (ANALYZE, DIST) SELECT * FROM test WHERE k <> 'a'";
    auto m1 = ASSERT_RESULT(runQueryAndGetMetrics(conn2, query, "pg_amop"));
    auto m2 = ASSERT_RESULT(runQueryAndGetMetrics(conn2, query, "pg_amop"));

    ASSERT_EQ(m2.total, m1.total);
    ASSERT_EQ(m2.negative, m1.negative);

    LOG(INFO) << "Testing invalid values for yb_neg_catcache_ids";
    ASSERT_NOK_PG_ERROR_CODE(conn2.Execute("SET yb_neg_catcache_ids='52252'"),
      YBPgErrorCode::YB_PG_INVALID_PARAMETER_VALUE);
    ASSERT_NOK_PG_ERROR_CODE(conn2.Execute("SET yb_neg_catcache_ids='3.14'"),
      YBPgErrorCode::YB_PG_INVALID_PARAMETER_VALUE);
    ASSERT_NOK_PG_ERROR_CODE(conn2.Execute("SET yb_neg_catcache_ids=3.14"),
      YBPgErrorCode::YB_PG_INVALID_PARAMETER_VALUE);
    LOG(INFO) << "Completed invalid tests";

    ASSERT_OK(conn2.Execute("SET yb_neg_catcache_ids='3'"));
    auto m3 = ASSERT_RESULT(runQueryAndGetMetrics(conn2, query, "pg_amop"));

    ASSERT_EQ(m3.total, m1.total);
    ASSERT_EQ(m3.negative, m1.negative);
  }
};

class PgLibPqNoPreloadNegCacheTest : public PgLibPqNegCacheTest {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    options->extra_tserver_flags.emplace_back(
        "--ysql_pg_conf_csv=yb_test_make_all_ddl_statements_incrementing=false,"
        "yb_enable_negative_catcache_entries=false");
    PgLibPqTest::UpdateMiniClusterOptions(options);
  }
};

class PgLibPqPrecoidPreloadNegCacheTest : public PgLibPqNegCacheTest {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    options->extra_tserver_flags.emplace_back(
        "--ysql_pg_conf_csv=yb_test_make_all_ddl_statements_incrementing=false,"
        "yb_enable_negative_catcache_entries=false");
    options->extra_tserver_flags.emplace_back(
        "--ysql_catalog_preload_additional_table_list=pg_proc");
  }
};

// Default behavior: negative caching is enabled.
TEST_F_EX(PgLibPqTest, PgProcoidNegCacheTest, PgLibPqNegCacheTest) {
  TestProcoidNegCacheMiss(NegCacheTestType::kNegCache);
}

// Disable negative caching.
TEST_F_EX(PgLibPqTest, PgProcoidNoPreloadCacheTest, PgLibPqNoPreloadNegCacheTest) {
  TestProcoidNegCacheMiss(NegCacheTestType::kNoPreload);
}

// Disable negative caching and preload pg_amop.
TEST_F_EX(PgLibPqTest, PgProcoidPreloadCacheTest, PgLibPqPrecoidPreloadNegCacheTest) {
  TestProcoidNegCacheMiss(NegCacheTestType::kPreload);
}

// Whitelisted NegCache should be cached regardless of server flags.
TEST_F_EX(PgLibPqTest, PgAmopNoPreloadCacheTest, PgLibPqNoPreloadNegCacheTest) {
  TestAmopNegCacheMiss();
}

class PgLibPqOperatorCacheLazyListTest : public PgLibPqTest {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    options->extra_tserver_flags.emplace_back(
        "--ysql_pg_conf_csv=yb_debug_log_catcache_events=true");
    options->extra_tserver_flags.emplace_back(
        "--ysql_catalog_preload_additional_table_list=pg_operator");
    PgLibPqTest::UpdateMiniClusterOptions(options);
  }
};

TEST_F_EX(PgLibPqTest, PgOperatorCacheLazyList, PgLibPqOperatorCacheLazyListTest) {
  // Phase 1: With yb_catcache_list_from_preloaded_limit = 100000 (default),
  // the lazy list build should satisfy the list miss locally -- no RPC misses.
  {
    auto conn = ASSERT_RESULT(Connect());
    ASSERT_OK(conn.Execute("SET yb_catcache_list_from_preloaded_limit = 100000"));

    auto start_misses = ASSERT_RESULT(GetCatCacheTableMissMetric("pg_operator"));
    auto start_list = ASSERT_RESULT(GetCatCacheListMissMetric("pg_operator"));

    auto result = ASSERT_RESULT(conn.FetchRow<int32_t>("SELECT 2 + 2"));
    ASSERT_EQ(result, 4);

    auto end_misses = ASSERT_RESULT(GetCatCacheTableMissMetric("pg_operator"));
    auto end_list = ASSERT_RESULT(GetCatCacheListMissMetric("pg_operator"));
    LOG(INFO) << "Lazy build (limit=100K): table misses " << start_misses
              << " -> " << end_misses
              << ", list misses " << start_list << " -> " << end_list;
    ASSERT_EQ(end_misses, 0);
    ASSERT_EQ(end_list, 0);
  }

  // Phase 2: With yb_catcache_list_from_preloaded_limit = 0, the lazy build
  // is disabled and the list miss must go to the master -- expect misses.
  {
    auto conn = ASSERT_RESULT(Connect());
    ASSERT_OK(conn.Execute("SET yb_catcache_list_from_preloaded_limit = 0"));

    auto start_misses = ASSERT_RESULT(GetCatCacheTableMissMetric("pg_operator"));
    auto start_list = ASSERT_RESULT(GetCatCacheListMissMetric("pg_operator"));

    auto result = ASSERT_RESULT(conn.FetchRow<int32_t>("SELECT 2 + 2"));
    ASSERT_EQ(result, 4);

    auto end_misses = ASSERT_RESULT(GetCatCacheTableMissMetric("pg_operator"));
    auto end_list = ASSERT_RESULT(GetCatCacheListMissMetric("pg_operator"));
    LOG(INFO) << "No lazy build (limit=0): table misses " << start_misses
              << " -> " << end_misses
              << ", list misses " << start_list << " -> " << end_list;
    ASSERT_GT(end_misses, start_misses);
    ASSERT_GT(end_list, start_list);
  }
}

class PgLibPqPgInheritsNegCacheTest : public PgLibPqTest {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    options->extra_tserver_flags.emplace_back(
        "--ysql_catalog_preload_additional_table_list=pg_inherits");
    options->extra_tserver_flags.emplace_back(
        "--ysql_pg_conf_csv=yb_debug_log_catcache_events=true");
    PgLibPqTest::UpdateMiniClusterOptions(options);
  }

  void TestInheritsNegCache(bool minimal_preload) {
    google::SetVLOGLevel("libpq_utils", 1);
    auto conn = ASSERT_RESULT(Connect());

    // Prepare schema
    ASSERT_OK(conn.Execute(
      "CREATE TABLE foo (h INT, r INT, v1 INT, v2 INT, PRIMARY KEY (h, r))"
      "PARTITION BY RANGE(r);"
      "CREATE TABLE foo_part_1 PARTITION OF foo FOR VALUES FROM (1) TO (10);"
      "CREATE UNIQUE INDEX ON foo (v1, r);"
      "INSERT INTO foo VALUES (1,1,1,1);"));

    auto start_total = ASSERT_RESULT(GetCatCacheTableMissMetric("pg_inherits"));
    auto start_neg = ASSERT_RESULT(GetCatCacheNegMissMetric("pg_inherits"));

    // Run the query on a fresh conn
    auto conn2 = ASSERT_RESULT(Connect());
    auto str = conn2.FetchAllAsString(
        "EXPLAIN (ANALYZE, DIST) INSERT INTO foo VALUES (1,1,1,1) ON CONFLICT (h, r) DO UPDATE SET "
        "v2=foo.v2+1");
    auto end_total = ASSERT_RESULT(GetCatCacheTableMissMetric("pg_inherits"));
    auto end_neg = ASSERT_RESULT(GetCatCacheNegMissMetric("pg_inherits"));

    LOG(INFO) << "pg_inherits total misses: " << start_total << " -> " << end_total
              << ", neg misses: " << start_neg << " -> " << end_neg;

    int32_t updated_v2 = ASSERT_RESULT(conn2.FetchRow<int32_t>(
        "SELECT v2 FROM foo WHERE h=1 AND r=1"));
    ASSERT_EQ(2, updated_v2);

    if (!minimal_preload) {
      ASSERT_EQ(end_total, start_total);
      ASSERT_EQ(end_neg, start_neg);
    } else {
      ASSERT_GT(end_total, start_total);
      // Some of the misses under minimal preload should be negative (lookups
      // for non-existent parent relations).
      ASSERT_GE(end_neg, start_neg);
    }
  }
};

class PgLibPqPgInheritsNegCacheMinimalPreloadTest : public PgLibPqPgInheritsNegCacheTest {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    options->extra_tserver_flags.emplace_back("--ysql_minimal_catalog_caches_preload=true");
    PgLibPqPgInheritsNegCacheTest::UpdateMiniClusterOptions(options);
  }
};


TEST_F_EX(PgLibPqTest, PgInheritsNegCacheTest, PgLibPqPgInheritsNegCacheTest) {
  TestInheritsNegCache(false /*minimal preload*/);
}

TEST_F_EX(PgLibPqTest, PgInheritsNegCacheMinPreloadTest,
            PgLibPqPgInheritsNegCacheMinimalPreloadTest) {
  TestInheritsNegCache(true /*minimal preload*/);
}

// Test that preloading pg_enum prevents cache misses on the pg_enum catcaches.
class BasePgEnumTest : public PgLibPqTest {
 protected:
  void RunTest(bool is_pg_enum_preloaded) {
    auto conn = ASSERT_RESULT(Connect());

    ASSERT_OK(conn.Execute(
        "CREATE TYPE color AS ENUM ('cerulean', 'chartreuse', 'vermilion');"
        "CREATE TABLE e (c color);"
        "INSERT INTO e VALUES ('cerulean');"));

    auto start_value = ASSERT_RESULT(GetCatCacheTableMissMetric("pg_enum"));

    auto conn2 = ASSERT_RESULT(Connect());

    // Trigger ENUMTYPOIDNAME via text->enum input cast.
    auto s1 = ASSERT_RESULT(conn2.FetchAllAsString("SELECT 'cerulean'::color"));

    // Trigger ENUMOID via enum->text output.
    auto s2 = ASSERT_RESULT(conn2.FetchAllAsString("SELECT c::text FROM e"));

    auto end_value = ASSERT_RESULT(GetCatCacheTableMissMetric("pg_enum"));

    LOG(INFO) << "pg_enum cache misses start value: " << start_value
              << " end value: " << end_value;

    if (is_pg_enum_preloaded) {
      ASSERT_EQ(end_value, start_value);
    } else {
      ASSERT_EQ(end_value, start_value + 2);
    }
  }
};

class BasePgEnumPreloadTest : public BasePgEnumTest {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    options->extra_tserver_flags.push_back(
        "--ysql_catalog_preload_additional_table_list=pg_enum");
        BasePgEnumTest::UpdateMiniClusterOptions(options);
  }
};

class BasePgEnumPreloadMinimalPreloadTest : public BasePgEnumPreloadTest {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    options->extra_tserver_flags.push_back(
        "--ysql_minimal_catalog_caches_preload=true");
    BasePgEnumPreloadTest::UpdateMiniClusterOptions(options);
  }
};

TEST_F_EX(PgLibPqTest, PgEnumNegativeTest, BasePgEnumTest) {
  RunTest(false /* preloaded */);
}

TEST_F_EX(PgLibPqTest, PgEnumPreloadTest, BasePgEnumPreloadTest) {
  RunTest(true /* preloaded */);
}

TEST_F_EX(PgLibPqTest, PgEnumPreloadMinPreloadTest, BasePgEnumPreloadMinimalPreloadTest) {
  RunTest(false /* preloaded */);
}

// Test that negative caching works correctly when ysql_minimal_catalog_caches_preload=true.
TEST_F_EX(PgLibPqTest, PgEnumMinPreloadNegativeCaching, BasePgEnumPreloadMinimalPreloadTest) {
  auto conn = ASSERT_RESULT(Connect());

  // Create a user-defined enum type.
  ASSERT_OK(conn.Execute(
      "CREATE TYPE user_color AS ENUM ('red', 'green', 'blue');"
      "CREATE TABLE user_enum_table (c user_color);"
    ));

  auto conn2 = ASSERT_RESULT(Connect());

  ASSERT_OK(conn2.Execute("SET yb_neg_catcache_ids='23,24'"));
  ASSERT_OK(conn2.Execute("INSERT INTO user_enum_table VALUES ('red')"));

  auto neg_before = ASSERT_RESULT(GetCatCacheNegMissMetric("pg_enum"));

  auto result = ASSERT_RESULT(conn2.FetchRow<std::string>(
      "SELECT c::text FROM user_enum_table"));
  ASSERT_EQ(result, "red");

  auto cast_result = ASSERT_RESULT(conn2.FetchRow<std::string>(
      "SELECT 'green'::user_color::text"));
  ASSERT_EQ(cast_result, "green");

  auto neg_after = ASSERT_RESULT(GetCatCacheNegMissMetric("pg_enum"));
  LOG(INFO) << "pg_enum neg misses: " << neg_before << " -> " << neg_after;

  // pg_enum is preloaded and the enum values exist, so there should be
  // no neg misses (all lookups find the tuple).
  ASSERT_EQ(neg_after, 0);
}

// Test fixture with ysql_catalog_preload_additional_tables=true (preloads pg_proc, pg_cast, etc.)
// and ysql_minimal_catalog_caches_preload=true.
class PgMinimalPreloadAdditionalTablesTest : public PgLibPqTest {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    options->extra_tserver_flags.push_back(
        "--ysql_catalog_preload_additional_tables=true");
    options->extra_tserver_flags.push_back(
        "--ysql_minimal_catalog_caches_preload=true");
    PgLibPqTest::UpdateMiniClusterOptions(options);
  }
};

// Test that user-defined functions whose name collides with a builtin can be
// resolved correctly when minimal preloading + additional table preload are on.
// gen_random_uuid is a builtin (pg_catalog) and is commonly also installed in
// the public schema via the pgcrypto extension.
TEST_F_EX(PgLibPqTest, PgProcMinPreloadBuiltinNameCollision,
          PgMinimalPreloadAdditionalTablesTest) {
  auto conn = ASSERT_RESULT(Connect());

  // Create a user-defined function that shadows a builtin name.
  ASSERT_OK(conn.Execute(
      "CREATE OR REPLACE FUNCTION public.gen_random_uuid() "
      "RETURNS uuid AS $$ SELECT 'a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11'::uuid $$ "
      "LANGUAGE sql"));

  // Open a new connection so catcache lists are freshly loaded from preload.
  auto conn2 = ASSERT_RESULT(Connect());

  // The direct call goes through FuncnameGetCandidates ->
  // SearchSysCacheList(PROCNAMEARGSNSP, ...) and should invoke the
  // user-defined version, not the pg_catalog builtin.
  auto uuid = ASSERT_RESULT(conn2.FetchRow<std::string>(
      "SELECT public.gen_random_uuid()::text"));
  ASSERT_EQ(uuid, "a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11");
}

// Test that a user-defined function with a unique name (no builtin collision)
// works correctly with minimal preloading + additional table preload.
TEST_F_EX(PgLibPqTest, PgProcMinPreloadUniqueUserFunc,
          PgMinimalPreloadAdditionalTablesTest) {
  auto conn = ASSERT_RESULT(Connect());

  ASSERT_OK(conn.Execute(
      "CREATE FUNCTION my_custom_add(a int, b int) RETURNS int AS $$ "
      "SELECT a + b $$ LANGUAGE sql"));

  auto conn2 = ASSERT_RESULT(Connect());

  auto result = ASSERT_RESULT(conn2.FetchRow<int32_t>(
      "SELECT my_custom_add(3, 4)"));
  ASSERT_EQ(result, 7);
}

// Test that preloading pg_range prevents cache misses on the RANGEMULTIRANGE catcache.
class PgRangeTest : public PgLibPqTest,
      public ::testing::WithParamInterface<bool> {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    const bool is_pg_range_preloaded = GetParam();
    if (is_pg_range_preloaded) {
      options->extra_tserver_flags.push_back(
          "--ysql_catalog_preload_additional_table_list=pg_range");
    }
  }
};

INSTANTIATE_TEST_CASE_P(, PgRangeTest,
                        ::testing::Values(false, true));

TEST_P(PgRangeTest, PgRangeCatalogCacheTest) {
  const bool is_pg_range_preloaded = GetParam();
  auto conn = ASSERT_RESULT(Connect());

  // An integer multirange.
  ASSERT_OK(conn.Execute(
      "CREATE TABLE resource_schedule ("
      "    resource_id    INT PRIMARY KEY,"
      "    active_hours   INT4MULTIRANGE)"));

  auto start_value = ASSERT_RESULT(GetCatCacheTableMissMetric("pg_range"));

  auto conn2 = ASSERT_RESULT(Connect());

  // Trigger RANGEMULTIRANGE and RANGETYPE.
  ASSERT_OK(conn2.Execute("INSERT INTO resource_schedule (resource_id, active_hours)"
                          "VALUES (101, '{[9,12), [13,17)}')"));

  auto end_value = ASSERT_RESULT(GetCatCacheTableMissMetric("pg_range"));

  LOG(INFO) << "pg_range cache misses start value: " << start_value
            << " end value: " << end_value;

  if (is_pg_range_preloaded) {
    ASSERT_EQ(end_value, start_value);
  } else {
    ASSERT_EQ(end_value, start_value + 2);
  }
};

class PgAuthMembersTest : public PgLibPqTest,
      public ::testing::WithParamInterface<bool> {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    const bool is_pg_auth_members_preloaded = GetParam();
    if (is_pg_auth_members_preloaded) {
      options->extra_tserver_flags.push_back(
          "--ysql_catalog_preload_additional_table_list=pg_auth_members");
    }
  }
};

INSTANTIATE_TEST_CASE_P(, PgAuthMembersTest,
                        ::testing::Values(false, true));

TEST_P(PgAuthMembersTest, PgAuthMembersCatalogCacheTest) {
  const bool is_pg_auth_members_preloaded = GetParam();
  auto conn = ASSERT_RESULT(ConnectToDB("yugabyte"));

  ASSERT_OK(conn.Execute("CREATE ROLE parent_role"));
  ASSERT_OK(conn.Execute("CREATE ROLE member_role LOGIN"));
  ASSERT_OK(conn.Execute("GRANT parent_role TO member_role"));
  ASSERT_OK(conn.Execute("CREATE TABLE granted_table (k INT)"));
  ASSERT_OK(conn.Execute("GRANT SELECT ON granted_table TO parent_role"));
  WaitForCatalogVersionToPropagate();

  auto start_table = ASSERT_RESULT(GetCatCacheTableMissMetric("pg_auth_members"));
  auto start_list = ASSERT_RESULT(GetCatCacheListMissMetric("pg_auth_members"));

  // A fresh backend as a non-superuser member role. pg_has_role() and the
  // privilege check on granted_table both go through roles_is_member_of(),
  // which does an AUTHMEMMEMROLE list lookup for each role in the
  // membership closure.
  auto conn2 = ASSERT_RESULT(ConnectToDBAsUser("yugabyte", "member_role"));
  ASSERT_TRUE(ASSERT_RESULT(conn2.FetchRow<bool>(
      "SELECT pg_has_role('parent_role', 'MEMBER')")));
  // SELECT is allowed only via membership in parent_role.
  ASSERT_OK(conn2.Fetch("SELECT * FROM granted_table"));

  auto end_table = ASSERT_RESULT(GetCatCacheTableMissMetric("pg_auth_members"));
  auto end_list = ASSERT_RESULT(GetCatCacheListMissMetric("pg_auth_members"));

  LOG(INFO) << "pg_auth_members cache misses: " << start_table << " -> "
            << end_table << ", list misses: " << start_list << " -> "
            << end_list;

  if (is_pg_auth_members_preloaded) {
    ASSERT_EQ(end_table, start_table);
    ASSERT_EQ(end_list, start_list);
  } else {
    ASSERT_GT(end_table, start_table);
    ASSERT_GT(end_list, start_list);
  }

  // Role-membership DDL must invalidate the preloaded cache: both an existing
  // backend (via cache refresh) and a fresh backend (via a new preload) must
  // see the membership change.
  ASSERT_OK(conn.Execute("REVOKE parent_role FROM member_role"));
  WaitForCatalogVersionToPropagate();

  ASSERT_FALSE(ASSERT_RESULT(conn2.FetchRow<bool>(
      "SELECT pg_has_role('parent_role', 'MEMBER')")));
  ASSERT_NOK_STR_CONTAINS(conn2.Fetch("SELECT * FROM granted_table"),
                          "permission denied");

  auto conn3 = ASSERT_RESULT(ConnectToDBAsUser("yugabyte", "member_role"));
  ASSERT_FALSE(ASSERT_RESULT(conn3.FetchRow<bool>(
      "SELECT pg_has_role('parent_role', 'MEMBER')")));
  ASSERT_NOK_STR_CONTAINS(conn3.Fetch("SELECT * FROM granted_table"),
                          "permission denied");

  // And the membership must be visible again after a re-GRANT (the
  // fully-loaded cache must not keep serving the stale absence).
  ASSERT_OK(conn.Execute("GRANT parent_role TO member_role"));
  WaitForCatalogVersionToPropagate();

  ASSERT_TRUE(ASSERT_RESULT(conn2.FetchRow<bool>(
      "SELECT pg_has_role('parent_role', 'MEMBER')")));
  ASSERT_OK(conn2.Fetch("SELECT * FROM granted_table"));
}

class PgLibPqCreateSequenceNamespaceRaceTest : public PgLibPqTest {
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    options->extra_tserver_flags.emplace_back(
        "--TEST_create_namespace_if_not_exist_inject_delay_ms=5000");
  }
};

TEST_F(PgLibPqCreateSequenceNamespaceRaceTest, CreateSequenceNamespaceRaceTest) {
  // Make two connections to two different nodes so that they can have a race.
  // Both will try to create the YB specific system sequence table. The race
  // is created via --TEST_create_namespace_if_not_exist_inject_delay_ms=5000.
  pg_ts = cluster_->tablet_server(1);
  auto conn1 = ASSERT_RESULT(Connect());
  pg_ts = cluster_->tablet_server(2);
  auto conn2 = ASSERT_RESULT(Connect());
  TestThreadHolder thread_holder;
  // The concurrent CREATE TABLEs bump the catalog version and can race with each other.
  // When transactional DDL is disabled (--ysql_yb_ddl_transaction_block_enabled=false),
  // a catalog-version-mismatch abort does not roll back the table that the first attempt
  // already wrote to DocDB; instead the master's DDL atomicity infrastructure cleans it up
  // asynchronously. That cleanup can land between a successful CREATE TABLE IF NOT EXISTS
  // (which no-ops on the still-cached pg_class entry) and the INSERT, leaving the INSERT to
  // fail with "relation does not exist". Wrap the whole create+insert in a retry loop so we
  // recover from each of these transient outcomes.
  auto create_and_insert = [](PGConn* conn, const std::string& table) {
    while (true) {
      auto create_status = conn->ExecuteFormat(
          "CREATE TABLE IF NOT EXISTS $0(k SERIAL, v INT)", table);
      ASSERT_TRUE(create_status.ok() ||
                  HasTransactionError(create_status) || IsRetryable(create_status))
          << create_status;
      auto insert_status = conn->ExecuteFormat("INSERT INTO $0(v) VALUES(1)", table);
      if (insert_status.ok()) return;
      // The table may have been removed by the master's DDL atomicity cleanup after a
      // catalog-mismatch abort of a concurrent CREATE TABLE; that surfaces as "relation
      // does not exist" on the INSERT and is also retryable.
      ASSERT_TRUE(HasTransactionError(insert_status) || IsRetryable(insert_status) ||
                  insert_status.message().ToBuffer().find("does not exist") != std::string::npos)
          << insert_status;
    }
  };
  thread_holder.AddThreadFunctor([&conn1, &create_and_insert]() -> void {
    create_and_insert(&conn1, "t1");
  });
  thread_holder.AddThreadFunctor([&conn2, &create_and_insert]() -> void {
    create_and_insert(&conn2, "t2");
  });
  thread_holder.WaitAndStop(10s * kTimeMultiplier);
}

class PgLibPqDropIndexDelayTest : public PgLibPqTest {
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    options->extra_master_flags.emplace_back("--TEST_delay_clearing_fully_applied_ms=5000");
  }
};

TEST_F(PgLibPqDropIndexDelayTest, DropIndexDelayUpdateTableTest) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute(
    "CREATE TABLE IF NOT EXISTS tb_1 "
    "(k varchar PRIMARY KEY, v1 VARCHAR, v2 integer)"));
  ASSERT_OK(conn.Execute("CREATE INDEX idx1_tb_1 ON tb_1 (k)"));
  ASSERT_OK(conn.Execute("DROP INDEX idx1_tb_1"));
  ASSERT_OK(conn.Execute(
      "CREATE TABLE tempTable2 AS SELECT * FROM tb_1 limit 1000000"));
}

class PgBackendsSessionExpireTest : public LibPqTestBase {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    LibPqTestBase::UpdateMiniClusterOptions(options);
    options->extra_tserver_flags.insert(
        options->extra_tserver_flags.end(),
        {
          Format("--pg_client_session_expiration_ms=$0", kHeartbeatTimeout.ToMilliseconds()),
          Format("--pg_client_heartbeat_interval_ms=$0", kHeartbeatInterval.ToMilliseconds()),
          Format("--max_num_tablets_for_table=$0", kMaxTabletsPerTable)
        });
  }

  // Sanitizer builds can spend multiple seconds in backend startup/relcache
  // initialization, so a 1s session lifetime can expire unrelated connection
  // attempts. Using a conservative 10x multipler in sanitizer builds as a
  // workaround.
  const MonoDelta kHeartbeatTimeout = RegularBuildVsSanitizers(1s, 10s);
  const MonoDelta kHeartbeatInterval = kHeartbeatTimeout * 10;
  static constexpr int kMaxTabletsPerTable = 10;
};

// Test validates that a backend with an expired tablet server session causes
// the connection to FATAL.
TEST_F(PgBackendsSessionExpireTest, UnknownSessionFatal) {
  constexpr auto query = "SELECT * FROM pg_class LIMIT 1";
  PGConn conn = ASSERT_RESULT(Connect());

  // The backend sends a heartbeat to the tablet server every kHeartbeatInterval.
  // This is controlled by the 'pg_client_heartbeat_interval_ms' flag.
  // The flag 'pg_client_session_expiration_ms' controls how often the tserver checks for the
  // expiry of sessions. By reducing the session expiration time to 1s and sleeping for a little
  // over 2x the duration, we can ensure that the session has indeed expired.
  SleepFor((kHeartbeatTimeout * 2) + 100ms);
  auto result = conn.Fetch(query);
  ASSERT_NOK(result);
  ASSERT_STR_CONTAINS(result.status().ToString(), "server closed the connection unexpectedly");
  ASSERT_EQ(conn.ConnStatus(), CONNECTION_BAD);

  // "Unknown Session" is an InvalidArgument error.
  // Validate that other InvalidArgument errors do not produce FATALs.
  // Creating a table with an invalid number of tablets produces an InvalidArgument error.
  // The error is not propagated to the client, so we cannot assert it here.
  conn.Reset();
  ASSERT_NOK(conn.FetchFormat("CREATE TABLE test (h INT) SPLIT INTO $0 TABLETS",
                              kMaxTabletsPerTable + 1));
  ASSERT_NE(conn.ConnStatus(), CONNECTION_BAD);
  ASSERT_OK(conn.Fetch(query));
}

class PgPostmasterExitTest : public PgLibPqTest {
 public:
  Status TestPostmasterExit(string cmd = "") {
    PGConn conn = VERIFY_RESULT(Connect());
    auto backend_pid = VERIFY_RESULT(conn.FetchRow<int32_t>("SELECT pg_backend_pid()"));

    // Find the postmaster PID corresponding to the connection.
    string postmaster_pid = VERIFY_RESULT(GetPostmasterPidViaShell(backend_pid));

    // Find the tablet server corresponding to the postmaster.
    ExternalTabletServer* postmaster_ts = nullptr;
    for (size_t i = 0; i < cluster_->num_tablet_servers(); ++i) {
      const auto& ts = cluster_->tablet_server(i);
      pid_t pg_pid = VERIFY_RESULT(ts->PostmasterPid());
      if (static_cast<pid_t>(std::stoi(postmaster_pid)) == pg_pid) {
        LOG(INFO) << Format("Tablet Server with index $0 is associated with postmaster", i);
        postmaster_ts = ts;
        break;
      }
    }

    SCHECK_NOTNULL(postmaster_ts);

    // Run the supplied command.
    TestThreadHolder thread_holder;
    if (!cmd.empty()) {
      thread_holder.AddThreadFunctor([&conn, &cmd]() -> void { ASSERT_NOK(conn.Execute(cmd)); });
    }

    // Kill the postmaster process.
    auto ret = VERIFY_RESULT(postmaster_ts->SignalPostmaster(SIGKILL));
    SCHECK_EQ(ret, 0, IllegalState, "Failed to kill postmaster");

    // Give the backend enough time to ensure that it has received and processed
    // the PDEATH_SIG. The timeout is generous to ensure that in the future, the backend has
    // enough time to cleanup and gracefully exit if PDEATH_SIG is changed from SIGKILL to a
    // signal that can be caught and handled. Sanitizer builds need a much larger budget: tearing
    // down the instrumented postmaster and then the backend address spaces alone takes ~600ms.
    const auto kExitTimeout = RegularBuildVsSanitizers(500ms, 5000ms);
    RETURN_NOT_OK(WaitFor(
        [&backend_pid]() -> Result<bool> {
          // Ensure that the backend is no longer running.
          return !RunShellProcess(Format("ps -p $0", backend_pid)).ok();
        },
        kExitTimeout, "Backend still running, should have exited"));

    thread_holder.Stop();
    return Status::OK();
  }
};

// This test validates that in a Linux environment, a backend is signaled with the configured
// PDEATH_SIG when the postmaster exits.
TEST_F(PgPostmasterExitTest, YB_LINUX_ONLY_TEST(SignalBackendOnPostmasterDeath)) {
  constexpr auto kDummyTable = "dummy";
  PGConn conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute(Format("CREATE TABLE $0 (h INT)", kDummyTable)));
  ASSERT_OK(conn.Execute(Format("INSERT INTO $0 SELECT generate_series(1, 100000)", kDummyTable)));

  // Backend is in sleep state.
  ASSERT_OK(TestPostmasterExit("SELECT pg_sleep(60)"));

  // Backend is busy performing computation.
  ASSERT_OK(TestPostmasterExit("SELECT generate_series(1, 1000000000)"));

  // Backend is waiting on a DocDB read.
  ASSERT_OK(TestPostmasterExit(Format("SELECT * FROM $0", kDummyTable)));

  // Backend is performing a DocDB write.
  ASSERT_OK(
      TestPostmasterExit(Format("INSERT INTO $0 SELECT generate_series(1, 100000)", kDummyTable)));
}

// This test validates that in an all environments, an idle backend exits when the postmaster exits.
TEST_F(PgPostmasterExitTest, SignalIdleBackendOnPostmasterDeath) {
  ASSERT_OK(TestPostmasterExit());
}

TEST_F(PgLibPqTest, FillShellTypeDefinition) {
  PGConn conn1 = ASSERT_RESULT(Connect());
  PGConn conn2 = ASSERT_RESULT(Connect());
  // Create a shell type.
  ASSERT_OK(conn1.Execute(
      R"#(
CREATE TYPE base_type; -- create shell type
CREATE FUNCTION base_type_in(cstring) RETURNS base_type
   LANGUAGE internal IMMUTABLE STRICT PARALLEL SAFE AS 'int2in';
CREATE FUNCTION base_type_out(base_type) RETURNS cstring
   LANGUAGE internal IMMUTABLE STRICT PARALLEL SAFE AS 'int2out';
CREATE FUNCTION base_type_recv(internal) RETURNS base_type
   LANGUAGE internal IMMUTABLE STRICT PARALLEL SAFE AS 'int2recv';
CREATE FUNCTION base_type_send(base_type) RETURNS bytea
   LANGUAGE internal IMMUTABLE STRICT PARALLEL SAFE AS 'int2send';
      )#"));

  // Using a shell type as column type is an error. Note that shell type is now
  // cached in conn2.
  ASSERT_NOK(conn2.Execute("CREATE TABLE default_test (f1 base_type, f2 int)"));

  // Fill the definition of the shell type.
  ASSERT_OK(conn1.Execute(
      R"#(
CREATE TYPE base_type (
   INPUT = base_type_in,
   OUTPUT = base_type_out,
   RECEIVE = base_type_recv,
   SEND = base_type_send,
   LIKE = smallint,
   CATEGORY = 'N',
   PREFERRED = FALSE,
   DELIMITER = ',',
   COLLATABLE = FALSE
); -- fill definition
      )#"));
  // Wait for heartbeat to propagate the new catalog version to trigger
  // catalog cache refresh on conn2.
  SleepFor(2s);

  // Now that the shell type definition is filled, we should not get an error any more.
  ASSERT_OK(conn2.Execute("CREATE TABLE default_test (f1 base_type, f2 int)"));
}

TEST_F(PgLibPqTest, CollationWithPartitionedTable) {
  PGConn conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLESPACE n_tablespace LOCATION '/data_n'"));
  ASSERT_OK(conn.Execute("CREATE TABLESPACE e_tablespace LOCATION '/data_e'"));
  ASSERT_OK(conn.Execute("CREATE DATABASE a"));
  conn = ASSERT_RESULT(ConnectToDB("a"));
  ASSERT_OK(conn.Execute("CREATE COLLATION numeric (provider = icu, locale = 'en-u-kn-true')"));
  ASSERT_OK(conn.Execute("CREATE TABLE t(a text NOT NULL collate numeric) PARTITION BY RANGE(a)"));
  ASSERT_OK(conn.Execute("CREATE TABLE t_n PARTITION of t (a, PRIMARY KEY (a HASH)) "
                         "FOR VALUES FROM ('A') TO ('Lzzzzz') TABLESPACE n_tablespace"));
  ASSERT_OK(conn.Execute("CREATE TABLE t_e PARTITION of t (a, PRIMARY KEY (a HASH)) "
                         "FOR VALUES FROM ('M') TO ('Zzzzzz') TABLESPACE e_tablespace"));
  conn = ASSERT_RESULT(ConnectToDB("a"));
}

class PgLibPqBlockDangerousRolesTest : public PgLibPqTest {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgLibPqTest::UpdateMiniClusterOptions(options);
    options->extra_tserver_flags.emplace_back("--ysql_block_dangerous_roles=true");
  }
};

TEST_F_EX(PgLibPqTest, BlockDangerousRoles, PgLibPqBlockDangerousRolesTest) {
  // Without ADMIN OPTION on a role, admin's grant of it fails PG's own check, whose error has the
  // same error code as the dangerous-role check's, so match the messages.
  constexpr auto kNoAdminOptionError = "permission denied to grant role";
  constexpr auto kDangerousRoleError = "read/write data/files roles are disabled";
  PGConn conn_yugabyte = ASSERT_RESULT(Connect());
  // Create admin as a member of yb_db_admin. "IN ROLE yb_db_admin" adds admin to
  // yb_db_admin; the similar-looking "ROLE yb_db_admin" would do the opposite and add
  // yb_db_admin to admin.
  ASSERT_OK(conn_yugabyte.Execute("CREATE USER admin WITH CREATEROLE IN ROLE yb_db_admin"));
  PGConn conn_admin = ASSERT_RESULT(ConnectToDBAsUser("" /* db_name */, "admin"));
  ASSERT_OK(conn_admin.Execute("CREATE ROLE r"));

  for (const auto& granted_role : {"pg_read_all_data", "pg_write_all_data", "pg_read_server_files",
                                   "pg_write_server_files", "pg_execute_server_program"}) {
    LOG(INFO) << "granted_role: " << granted_role;
    // Without ADMIN OPTION, the grant fails before reaching the dangerous-role check.
    ASSERT_NOK_STR_CONTAINS(conn_admin.ExecuteFormat("GRANT $0 TO r", granted_role),
                            kNoAdminOptionError);
    ASSERT_OK(conn_yugabyte.ExecuteFormat("GRANT $0 TO admin WITH ADMIN OPTION", granted_role));
    ASSERT_NOK_STR_CONTAINS(conn_admin.ExecuteFormat("GRANT $0 TO r", granted_role),
                            kDangerousRoleError);
    // GRANTED BY admin, because a non-superuser can only revoke grants made by itself.
    ASSERT_OK(conn_yugabyte.ExecuteFormat("GRANT $0 to r GRANTED BY admin", granted_role));
    ASSERT_OK(conn_admin.ExecuteFormat("REVOKE $0 FROM r", granted_role));
    // Avoid catalog version mismatch by refreshing session.
    conn_yugabyte.Reset();
    for (const auto& option : {"IN ROLE", "IN GROUP"}) {
      LOG(INFO) << "option: " << option;
      ASSERT_NOK_STR_CONTAINS(conn_admin.ExecuteFormat("CREATE ROLE invalid WITH $0 $1",
                                                       option, granted_role),
                              kDangerousRoleError);
      ASSERT_OK(conn_yugabyte.ExecuteFormat("CREATE ROLE \"invalid$0$1\" WITH $0 $1",
                                            option, granted_role));
    }
    for (const auto& option : {"ROLE", "ADMIN"}) {
      LOG(INFO) << "option: " << option;
      // While it is bad if a user role has the privileges of a dangerous role, the opposite is ok.
      ASSERT_OK(conn_admin.ExecuteFormat("CREATE ROLE valid$0$1 WITH $0 $1", option, granted_role));
    }
  }

  // The flag blocks only the five roles above: admin can still grant other predefined roles,
  // yb_db_admin, and an ordinary role.
  for (const auto& granted_role : {"pg_checkpoint", "pg_read_all_stats", "yb_db_admin"}) {
    LOG(INFO) << "granted_role: " << granted_role;
    ASSERT_NOK_STR_CONTAINS(conn_admin.ExecuteFormat("GRANT $0 TO r", granted_role),
                            kNoAdminOptionError);
    ASSERT_OK(conn_yugabyte.ExecuteFormat("GRANT $0 TO admin WITH ADMIN OPTION", granted_role));
    ASSERT_OK(conn_admin.ExecuteFormat("GRANT $0 TO r", granted_role));
  }
  // admin created u, so it already has ADMIN OPTION on it.
  ASSERT_OK(conn_admin.Execute("CREATE ROLE u"));
  ASSERT_OK(conn_admin.Execute("GRANT u TO r"));

  // Avoid catalog version mismatch by refreshing session.
  conn_admin.Reset();
  ASSERT_OK(conn_admin.Execute("ALTER GROUP r ADD USER pg_read_all_data"));
  ASSERT_OK(conn_admin.Execute("ALTER GROUP r DROP USER pg_read_all_data"));
  ASSERT_OK(conn_admin.Execute("ALTER ROLE r WITH USER pg_read_all_data"));
  ASSERT_NOK_PG_ERROR_CODE(conn_admin.Execute("ALTER GROUP pg_read_all_data ADD USER r"),
                           YBPgErrorCode::YB_PG_RESERVED_NAME);
  ASSERT_NOK_PG_ERROR_CODE(conn_admin.Execute("ALTER ROLE pg_read_all_data WITH USER r"),
                           YBPgErrorCode::YB_PG_RESERVED_NAME);
}

class BatchInsertOnConflictTest : public PgLibPqTestRF1 {
 protected:
  static auto MakeConflictingIOCTxnFunctor(
      PGConn& conn, IsolationLevel isolation_level, int32_t expected_price) {
    return [&conn, isolation_level, expected_price] {
      ASSERT_OK(conn.StartTransaction(isolation_level));
      ASSERT_OK(conn.Execute(
          "INSERT INTO products VALUES (1, 'oats', 10) ON CONFLICT (id) "
          "DO UPDATE SET price = products.price + 5"));
      const int32_t price = ASSERT_RESULT(conn.FetchRow<int32_t>(
          "SELECT price FROM products WHERE id = 1"));

      ASSERT_EQ(price, expected_price);
      ASSERT_OK(conn.CommitTransaction());
    };
  }

  static Status StartMainTxn(PGConn& conn) {
    RETURN_NOT_OK(conn.StartTransaction(READ_COMMITTED));
    return conn.Execute("UPDATE products SET price = price + 5 WHERE id = 1");
  }
};

TEST_F_EX(PgLibPqTest, InsertOnConflictWithQueryRestart, BatchInsertOnConflictTest) {
  auto conn1 = ASSERT_RESULT(Connect());
  auto conn2 = ASSERT_RESULT(Connect());

  ASSERT_OK(conn2.Execute("CREATE TABLE products (id INT PRIMARY KEY, name TEXT, price INT)"));
  ASSERT_OK(conn2.Execute("INSERT INTO products VALUES (1, 'oats', 10)"));
  ASSERT_OK(conn2.ExecuteFormat("SET yb_insert_on_conflict_read_batch_size TO $0", 1024));

  int32_t expected_price = 10;
  // Test that a query retried due to a kConflict error correctly clears the insert on conflict
  // buffer between retries. Not clearing the buffer would result in an incorrect "command cannot
  // affect row a second time" error.
  for (auto isolation_level : {READ_COMMITTED, SNAPSHOT_ISOLATION, SERIALIZABLE_ISOLATION}) {
    expected_price += 10;
    ASSERT_OK(StartMainTxn(conn1));
    ThreadHolder thread_holder;
    thread_holder.AddThreadFunctor(MakeConflictingIOCTxnFunctor(
        conn2, isolation_level, expected_price));
    std::this_thread::sleep_for(RandomUniformInt(1, 10) * 100ms);
    ASSERT_OK(conn1.CommitTransaction());
  }
}

// https://github.com/yugabyte/yugabyte-db/issues/24320.
TEST_F(PgLibPqTest, TableRewriteOidCollision) {
  PGConn conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("SET yb_binary_restore = true"));
  ASSERT_OK(conn.Execute("SET yb_ignore_pg_class_oids = false"));
  ASSERT_OK(conn.Execute("SET yb_ignore_relfilenode_ids = false"));

  uint32_t next_oid = 16384;

  // Simulating some table/index restore operations.
  for (const auto& table : {"t1", "t2", "t3"}) {
    ASSERT_RESULT(conn.FetchFormat(
      "SELECT pg_catalog.binary_upgrade_set_next_pg_type_oid('$0'::pg_catalog.oid)", next_oid++));
    ASSERT_RESULT(conn.FetchFormat(
      "SELECT pg_catalog.binary_upgrade_set_next_array_pg_type_oid('$0'::pg_catalog.oid)",
      next_oid++));
    ASSERT_RESULT(conn.FetchFormat(
        "SELECT pg_catalog.binary_upgrade_set_next_heap_pg_class_oid('$0'::pg_catalog.oid)",
        next_oid));
    ASSERT_RESULT(conn.FetchFormat(
        "SELECT pg_catalog.binary_upgrade_set_next_heap_relfilenode('$0'::pg_catalog.oid)",
        next_oid++));

    // Restore table.
    ASSERT_OK(conn.ExecuteFormat("CREATE TABLE $0(id int)", table));

    ASSERT_RESULT(conn.FetchFormat(
        "SELECT pg_catalog.binary_upgrade_set_next_index_pg_class_oid('$0'::pg_catalog.oid)",
        next_oid));
    ASSERT_RESULT(conn.FetchFormat(
        "SELECT pg_catalog.binary_upgrade_set_next_index_relfilenode('$0'::pg_catalog.oid)",
        next_oid++));
    // Restore first index of the table.
    ASSERT_OK(conn.ExecuteFormat("CREATE INDEX $0_idx1 on $1(id)", table, table));

    ASSERT_RESULT(conn.FetchFormat(
        "SELECT pg_catalog.binary_upgrade_set_next_index_pg_class_oid('$0'::pg_catalog.oid)",
        next_oid));
    ASSERT_RESULT(conn.FetchFormat(
        "SELECT pg_catalog.binary_upgrade_set_next_index_relfilenode('$0'::pg_catalog.oid)",
        next_oid++));
    // Restore second index of the table.
    ASSERT_OK(conn.ExecuteFormat("CREATE INDEX $0_idx2 on $1(id)", table, table));
  }

  // Turn off restore simulation and run regular "ALTER TABLE" operation.
  ASSERT_OK(conn.ExecuteFormat("SET yb_binary_restore = false"));
  ASSERT_OK(conn.ExecuteFormat("SET yb_ignore_pg_class_oids = true"));

  // This DDL used to show "Duplicate table" error due to OID collision because the OID
  // 16393 was already used by yugabyte.t2_idx2 and is reused as relfilenode for t3_idx1
  // during table rewrite.
  ASSERT_OK(conn.ExecuteFormat("ALTER TABLE t3 ALTER COLUMN id TYPE TEXT"));
}

TEST_F(PgLibPqTest, RelfilenodeOidCollision) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE DATABASE db1"));
  conn = ASSERT_RESULT(ConnectToDB("db1"));
  ASSERT_OK(conn.Execute("CREATE TABLE base_t(k int, c1 INT, c2 INT)"));
  ASSERT_OK(conn.Execute("CREATE INDEX base_t_c1_idx ON base_t(c1)"));
  ASSERT_OK(conn.Execute("CREATE INDEX base_t_c2_idx ON base_t(c2)"));
  auto result = ASSERT_RESULT(conn.FetchAllAsString(
    "SELECT oid,relfilenode,relname FROM pg_class WHERE relname LIKE 'base_t%'"));
  LOG(INFO) << "result: " << result;
  ASSERT_OK(conn.Execute("ALTER TABLE base_t ADD PRIMARY KEY (k)"));
  result = ASSERT_RESULT(conn.FetchAllAsString(
    "SELECT oid,relfilenode,relname FROM pg_class WHERE relname LIKE 'base_t%'"));
  LOG(INFO) << "result: " << result;

  std::unique_ptr<WritableFile> file_handle;
  std::string tmpname;
  ASSERT_OK(yb::Env::Default()->NewTempWritableFile(
    WritableFileOptions(),
    "/tmp/tmp_fileXXXXXX",
    &tmpname,
    &file_handle));
  ASSERT_OK(file_handle->Close());

  auto hostport = cluster_->ysql_hostport(0);
  std::string ysql_dump_path = ASSERT_RESULT(path_utils::GetPgToolPath("ysql_dump"));
  std::string ysql_dump_cmd = Format(
    "$0 --include-yb-metadata --serializable-deferrable --create --schema-only "
    "--dbname db1 --file $1 -h $2 -p $3",
    ysql_dump_path, tmpname, hostport.host(), hostport.port());
  LOG(INFO) << "Executing " << ysql_dump_cmd;
  ASSERT_EQ(system(ysql_dump_cmd.c_str()), 0);
  conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("DROP DATABASE db1"));
  std::string ysqlsh_path = ASSERT_RESULT(path_utils::GetPgToolPath("ysqlsh"));
  std::string ysqlsh_cmd = Format(
    "$0 -f $1 -h $2 -p $3", ysqlsh_path, tmpname, hostport.host(), hostport.port());
  LOG(INFO) << "Executing " << ysqlsh_cmd;
  ASSERT_EQ(system(ysqlsh_cmd.c_str()), 0);
  conn = ASSERT_RESULT(ConnectToDB("db1"));
  ASSERT_OK(conn.Execute("CREATE TABLE base_t_dummy1(k INT)"));
  ASSERT_OK(conn.Execute("CREATE TABLE base_t_faulty(k INT, c1 INT, c2 INT)"));
  ASSERT_OK(conn.Execute("CREATE INDEX base_t_faulty_c1_idx ON base_t_faulty(c1)"));
  ASSERT_OK(conn.Execute("CREATE INDEX base_t_faulty_c2_idx ON base_t_faulty(c2)"));
  std::string rm_cmd = Format("rm -f $0", tmpname);
  LOG(INFO) << "Executing " << rm_cmd;
  ASSERT_EQ(system(rm_cmd.c_str()), 0);
}

// pg_restore -d sends table definitions and the DATABASE PROPERTIES entry (ALTER DATABASE ... SET)
// one statement at a time through the YB block in _printTocEntry, which leaked the SQL-splitting
// buffer (#35009) and so failed pg_restore on ASAN builds.
TEST_F(PgLibPqTest, RestoreToDb) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE DATABASE restore_db"));
  {
    auto db_conn = ASSERT_RESULT(ConnectToDB("restore_db"));
    ASSERT_OK(db_conn.Execute("CREATE TABLE t (k INT PRIMARY KEY, v TEXT)"));
    ASSERT_OK(db_conn.Execute("INSERT INTO t VALUES (1, 'one')"));
  }
  ASSERT_OK(conn.Execute("ALTER DATABASE restore_db SET statement_timeout = '1min'"));

  const auto dump_path = GetTestPath("restore_db.dump");
  const auto hostport = cluster_->ysql_hostport(0);
  const auto ysql_dump_cmd = Format(
      "$0 -Fc -U yugabyte -h $1 -p $2 --dbname restore_db --file $3",
      ASSERT_RESULT(path_utils::GetPgToolPath("ysql_dump")), hostport.host(), hostport.port(),
      dump_path);
  LOG(INFO) << "Executing " << ysql_dump_cmd;
  ASSERT_EQ(system(ysql_dump_cmd.c_str()), 0);

  ASSERT_OK(conn.Execute("DROP DATABASE restore_db"));

  const auto pg_restore_cmd = Format(
      "$0 -U yugabyte -h $1 -p $2 -d yugabyte -C $3",
      ASSERT_RESULT(path_utils::GetPgToolPath("pg_restore")), hostport.host(), hostport.port(),
      dump_path);
  LOG(INFO) << "Executing " << pg_restore_cmd;
  ASSERT_EQ(system(pg_restore_cmd.c_str()), 0);

  auto db_conn = ASSERT_RESULT(ConnectToDB("restore_db"));
  ASSERT_EQ(ASSERT_RESULT(db_conn.FetchRow<std::string>("SELECT v FROM t WHERE k = 1")), "one");
  ASSERT_EQ(ASSERT_RESULT(db_conn.FetchRow<std::string>("SHOW statement_timeout")), "1min");
}

// Restoring an --inserts dump sends TABLE DATA through ExecuteSimpleCommands, which leaves the
// SQL-splitting buffer allocated but empty.  The YB per-statement block in _printTocEntry must
// still accept the INDEX entry that follows instead of aborting.
TEST_F(PgLibPqTest, RestoreInsertsDumpWithIndex) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE DATABASE inserts_src"));
  ASSERT_OK(conn.Execute("CREATE DATABASE inserts_dst"));
  {
    auto src_conn = ASSERT_RESULT(ConnectToDB("inserts_src"));
    ASSERT_OK(src_conn.Execute("CREATE TABLE t (k INT PRIMARY KEY, v INT)"));
    ASSERT_OK(src_conn.Execute("CREATE INDEX t_v ON t (v)"));
    ASSERT_OK(src_conn.Execute("INSERT INTO t VALUES (1, 10), (2, 20)"));
  }

  const auto dump_path = GetTestPath("inserts_src.dump");
  const auto hostport = cluster_->ysql_hostport(0);
  const auto ysql_dump_cmd = Format(
      "$0 -Fc --inserts -U yugabyte -h $1 -p $2 --dbname inserts_src --file $3",
      ASSERT_RESULT(path_utils::GetPgToolPath("ysql_dump")), hostport.host(), hostport.port(),
      dump_path);
  LOG(INFO) << "Executing " << ysql_dump_cmd;
  ASSERT_EQ(system(ysql_dump_cmd.c_str()), 0);

  const auto pg_restore_cmd = Format(
      "$0 -U yugabyte -h $1 -p $2 -d inserts_dst $3",
      ASSERT_RESULT(path_utils::GetPgToolPath("pg_restore")), hostport.host(), hostport.port(),
      dump_path);
  LOG(INFO) << "Executing " << pg_restore_cmd;
  ASSERT_EQ(system(pg_restore_cmd.c_str()), 0);

  auto dst_conn = ASSERT_RESULT(ConnectToDB("inserts_dst"));
  ASSERT_EQ(ASSERT_RESULT(dst_conn.FetchRow<PGUint64>("SELECT count(*) FROM t")), 2);
  ASSERT_EQ(ASSERT_RESULT(dst_conn.FetchRow<PGUint64>(
      "SELECT count(*) FROM pg_indexes WHERE indexname = 't_v'")), 1);
}

TEST_F(PgLibPqTest, TablePartitionByCollationTextColumn) {
  PGConn conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute(
      R"#(
CREATE DATABASE test_en_us_utf8_db
LOCALE "en_US.UTF-8"
TEMPLATE template0;
      )#"));
  ASSERT_OK(conn.Execute(
      R"#(
CREATE DATABASE test_en_us_x_icu_db
LOCALE_PROVIDER icu
ICU_LOCALE "en-US-x-icu"
LOCALE "en_US.UTF-8"
TEMPLATE template0
      )#"));
  for (int i = 1; i <= 3; ++i) {
    ASSERT_OK(conn.ExecuteFormat("CREATE TABLESPACE tsp$0 LOCATION '/tmp'", i));
  }
  const auto createStmt =
        R"#(
CREATE TABLE t1 (a INT, region VARCHAR, c INT, PRIMARY KEY(a, region)) PARTITION BY LIST (region);
CREATE TABLE t1_1 PARTITION OF t1 FOR VALUES IN ('uswest') TABLESPACE tsp1;
CREATE TABLE t1_2 PARTITION OF t1 FOR VALUES IN ('USEAST') TABLESPACE tsp2;
CREATE TABLE t1_3 PARTITION OF t1 FOR VALUES IN ('apsouth') TABLESPACE tsp3;
CREATE TABLE t1_default PARTITION OF t1 DEFAULT;
      )#";
  std::vector<std::string> regions = {"uswest", "USEAST", "apsouth", "EUWEST", "apsouthEAST"};
  std::ostringstream insert_table_ss;
  insert_table_ss << "INSERT INTO t1 VALUES ";
  for (int i = 0; i < 30; ++i) {
    if (i > 0) {
      insert_table_ss << ", ";
    }
    insert_table_ss << "(" << i << ", '" << regions[i % 5] << "', " << 100 * i << ")";
  }
  auto insertStmt = insert_table_ss.str();
  LOG(INFO) << "insertStmt: " << insertStmt;

  // Populate default database
  conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute(createStmt));
  ASSERT_OK(conn.Execute(insertStmt));

  // Populate DB test_en_us_utf8_db.
  conn = ASSERT_RESULT(ConnectToDB("test_en_us_utf8_db"));
  ASSERT_OK(conn.Execute(createStmt));
  ASSERT_OK(conn.Execute(insertStmt));

  // Populate DB test_en_us_x_icu_db.
  conn = ASSERT_RESULT(ConnectToDB("test_en_us_x_icu_db"));
  ASSERT_OK(conn.Execute(createStmt));
  ASSERT_OK(conn.Execute(insertStmt));

  // Trigger prefetching on three DBs that have user defined partition tables.
  ASSERT_OK(cluster_->SetFlagOnTServers("ysql_use_relcache_file", "false"));
  ASSERT_OK(cluster_->SetFlagOnTServers("ysql_pg_conf_csv", "log_min_messages=debug1"));
  auto c_expected =
     "3, EUWEST, 300; 28, EUWEST, 2800; 8, EUWEST, 800; 18, EUWEST, 1800; 23, EUWEST, 2300; "
     "13, EUWEST, 1300; 1, USEAST, 100; 11, USEAST, 1100; 21, USEAST, 2100; 16, USEAST, 1600; "
     "6, USEAST, 600; 26, USEAST, 2600; 12, apsouth, 1200; 22, apsouth, 2200; 7, apsouth, 700; "
     "17, apsouth, 1700; 27, apsouth, 2700; 2, apsouth, 200; 19, apsouthEAST, 1900; "
     "29, apsouthEAST, 2900; 9, apsouthEAST, 900; 4, apsouthEAST, 400; 14, apsouthEAST, 1400; "
     "24, apsouthEAST, 2400; 25, uswest, 2500; 0, uswest, 0; 10, uswest, 1000; "
     "5, uswest, 500; 20, uswest, 2000; 15, uswest, 1500";
  auto utf8_expected =
     "12, apsouth, 1200; 7, apsouth, 700; 17, apsouth, 1700; 27, apsouth, 2700; 2, apsouth, 200; "
     "22, apsouth, 2200; 9, apsouthEAST, 900; 24, apsouthEAST, 2400; 14, apsouthEAST, 1400; "
     "4, apsouthEAST, 400; 19, apsouthEAST, 1900; 29, apsouthEAST, 2900; 3, EUWEST, 300; "
     "13, EUWEST, 1300; 23, EUWEST, 2300; 18, EUWEST, 1800; 8, EUWEST, 800; 28, EUWEST, 2800; "
     "11, USEAST, 1100; 1, USEAST, 100; 26, USEAST, 2600; 6, USEAST, 600; 21, USEAST, 2100; "
     "16, USEAST, 1600; 20, uswest, 2000; 15, uswest, 1500; 10, uswest, 1000; 0, uswest, 0; "
     "25, uswest, 2500; 5, uswest, 500";
  conn = ASSERT_RESULT(Connect());
  auto result = ASSERT_RESULT(conn.FetchAllAsString("SELECT * FROM t1 ORDER BY region"));
  LOG(INFO) << "c db result: " << result;
  ASSERT_EQ(result, c_expected);
  conn = ASSERT_RESULT(ConnectToDB("test_en_us_utf8_db"));
  result = ASSERT_RESULT(conn.FetchAllAsString("SELECT * FROM t1 ORDER BY region"));
  LOG(INFO) << "test_en_us_utf8_db result: " << result;
  ASSERT_EQ(result, utf8_expected);
  conn = ASSERT_RESULT(ConnectToDB("test_en_us_x_icu_db"));
  result = ASSERT_RESULT(conn.FetchAllAsString("SELECT * FROM t1 ORDER BY region"));
  LOG(INFO) << "test_en_us_x_icu_db result: " << result;
  ASSERT_EQ(result, utf8_expected);
}

TEST_F(PgLibPqTest, InconsistentIndexRead) {
  auto conn = ASSERT_RESULT(Connect());

  ASSERT_OK(conn.Execute("CREATE TABLE bank (id INT, balance INT)"));
  // In this test do the following:
  // (0) Create an index on balance with a partial clause as id>=0
  // The partial clause is used to generate a secondary index scan on SELECT SUM(balance).
  ASSERT_OK(conn.Execute("CREATE INDEX balance_idx ON bank(balance) WHERE id >= 0"));

  // (1) Add 10 accounts to the bank account table each with a balance of 1000.
  for (int i = 0; i < 10; ++i) {
    ASSERT_OK(conn.ExecuteFormat("INSERT INTO bank (id, balance) VALUES ($0, 1000)", i));
  }
  auto initial_sum = ASSERT_RESULT(
      conn.FetchRow<int64_t>("SELECT SUM(balance) FROM bank WHERE id >= 0"));

  TestThreadHolder thread_holder;

  // (2) Start a writer thread that keeps executing a transaction which deletes the smallest id row
  // and inserts a new id row with the next available id and a balance of 1000.
  thread_holder.AddThreadFunctor([this, &stop = thread_holder.stop_flag()]() {
    auto writer_conn = ASSERT_RESULT(Connect());
    int min_id = 0, next_id = 10;
    while (!stop.load(std::memory_order_acquire)) {
      ASSERT_OK(writer_conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
      ASSERT_OK(writer_conn.ExecuteFormat("DELETE FROM bank WHERE id = $0", min_id));
      min_id++;
      ASSERT_OK(writer_conn.ExecuteFormat(
          "INSERT INTO bank (id, balance) VALUES ($0, 1000)", next_id));
      next_id++;
      ASSERT_OK(writer_conn.CommitTransaction());
    }
  });

  // (3) Start a reader thread that keeps fetching the sum of balances for all id>=0.
  // Assert that the balance is always 10k.
  thread_holder.AddThreadFunctor([this, &stop = thread_holder.stop_flag(), initial_sum]() {
    auto reader_conn = ASSERT_RESULT(Connect());
    ASSERT_OK(reader_conn.Execute("SET yb_parallel_range_rows = 0"));
    while (!stop.load(std::memory_order_acquire)) {
      auto sum_balance = ASSERT_RESULT(reader_conn.FetchRow<int64_t>(
          "/*+ IndexScan(bank) */ SELECT SUM(balance) FROM bank WHERE id >= 0"));
      ASSERT_EQ(sum_balance, initial_sum);
    }
  });

  thread_holder.WaitAndStop(std::chrono::seconds(30));
}

// Widens the read-restart uncertainty window and warms PG catalog caches at connect time so
// the InconsistentUpdateReadNonPrefixKey test is not derailed by sanitizer-amplified per-backend
// catalog warm-up: under SAN the first DML on a fresh connection pays 100s of ms loading
// bank_accounts metadata, which would push the conflicting UPDATE past the default 500ms
// max_clock_skew_usec and leave it outside s_sum's uncertainty window (no read restart fires).
class PgLibPqInconsistentReadTest : public PgLibPqTest {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    options->extra_tserver_flags.emplace_back("--max_clock_skew_usec=10000000");
    options->extra_master_flags.emplace_back("--max_clock_skew_usec=10000000");
    options->extra_tserver_flags.emplace_back("--ysql_catalog_preload_additional_tables=true");
    PgLibPqTest::UpdateMiniClusterOptions(options);
  }
};

// Test case for GitHub issue #28628. The IN-list is on a non-prefix range column so the
// variable bloom filter (which is keyed on the prefix range column) does not bypass scan
// choices' intermediate seeks, allowing the rollback-of-max_seen_ht bug to surface. A
// third range column `sub_id` is added so the planner cannot form full ybctids and must
// exercise HybridScanChoices on the non-prefix `id` column.
TEST_F_EX(PgLibPqTest, InconsistentUpdateReadNonPrefixKey, PgLibPqInconsistentReadTest) {
  auto conn = ASSERT_RESULT(Connect());

  ASSERT_OK(conn.Execute(
      "CREATE TABLE bank_accounts (type VARCHAR(50), id INT, sub_id INT, balance INT, "
      "PRIMARY KEY(type ASC, id ASC, sub_id ASC)) "
      "SPLIT AT VALUES (('savings', 5, 0))"));

  for (int i = 0; i < 10; ++i) {
    ASSERT_OK(conn.ExecuteFormat(
        "INSERT INTO bank_accounts (type, id, sub_id, balance) "
        "VALUES ('savings', $0, 0, 100)", i));
  }

  // Verify initial balances of (3, 7, 10): 3 and 7 exist, 10 does not.
  auto initial_balances = ASSERT_RESULT(conn.FetchRows<int32_t>(
      "SELECT balance FROM bank_accounts WHERE type = 'savings' AND id IN (3, 7, 10)"));
  auto initial_sum = std::accumulate(initial_balances.begin(), initial_balances.end(), 0);
  ASSERT_EQ(initial_sum, 200);

  auto s_sum = ASSERT_RESULT(Connect());
  auto s_update = ASSERT_RESULT(Connect());

  // s_sum: read from first tablet to set local_limit there only.
  ASSERT_OK(s_sum.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  auto balance3 = ASSERT_RESULT(s_sum.FetchRow<int32_t>(
      "SELECT balance FROM bank_accounts WHERE type = 'savings' AND id = 3 AND sub_id = 0"));
  ASSERT_EQ(balance3, 100);

  // s_update: cross-tablet update transferring 10 from id=3 (tablet 1) to id=7 (tablet 2).
  // Only atomicity is needed -- a default-isolation transaction is sufficient.
  ASSERT_OK(s_update.Execute("BEGIN"));
  ASSERT_OK(s_update.Execute(
      "UPDATE bank_accounts SET balance = balance - 10 "
      "WHERE type = 'savings' AND id = 3 AND sub_id = 0"));
  ASSERT_OK(s_update.Execute(
      "UPDATE bank_accounts SET balance = balance + 10 "
      "WHERE type = 'savings' AND id = 7 AND sub_id = 0"));
  ASSERT_OK(s_update.Execute("COMMIT"));

  // Re-read with IN-list on the non-prefix key. The variable bloom filter remains enabled
  // (prefix `type` is fixed), but the IN-list on `id` still drives scan choices, so the
  // read must observe the conflicting update and require a restart.
  ASSERT_OK(s_sum.Execute("SET yb_debug_log_docdb_requests=true"));
  auto updated_balances_result = s_sum.FetchRows<int32_t>(
      "SELECT balance FROM bank_accounts WHERE type = 'savings' AND id IN (3, 7, 9)");
  ASSERT_NOK(updated_balances_result);
  ASSERT_STR_CONTAINS(updated_balances_result.status().ToString(), "Restart read required");

  ASSERT_OK(s_sum.RollbackTransaction());
}

// Test aborting concurrent ANALYZEs doesn't cause the connection to FATAL.
// During execution of ANALYZE, when analyzing each table, CurrentUserId is switched to the table
// owner's userid and SecurityRestrictionContext is set to indicate security-restricted operations.
// StartTransactionCommand and CommitTransactionCommand are called internally by ANALYZE
// for (1) the ANALYZE command itself and
//     (2) analyzing each individual table selected by the ANALYZE.
// In read committed isolation, we used to retry aborted ANALYZE queries.
// An unclean retry of ANALYZE having set SecurityRestrictionContext, in_progress_list_len, or
// other variables causes assertion failure in StartTransactionCommand, making
// its connection FATAL. So, retries on `ANALYZE` are disabled.
TEST_F(PgLibPqTest, ConcurrentAnalyzeWithDDL) {
  auto conn = ASSERT_RESULT(Connect());
  auto conn2 = ASSERT_RESULT(Connect());

  // Create a few tables so ANALYZE has some work to do.
  for (int i = 1; i <= 3; i++) {
    ASSERT_OK(conn2.Execute(
        "CREATE TABLE test" + std::to_string(i) +
        "(k SERIAL PRIMARY KEY, v INT) SPLIT INTO 1 TABLETS"));
    ASSERT_OK(conn2.Execute(
        "INSERT INTO test" + std::to_string(i) + "(v) (SELECT * FROM generate_series(1,10))"));
  }

  std::atomic<bool> stop = false;
  // Execute concurrent DDLs in separate threads.
  std::thread analyze_thread([&conn, &stop] {
    while (!stop) {
        // Setting yb_use_internal_auto_analyze_service_conn simulates ANALYZE command
        // as ANALYZE command run by auto analyze service -- auto-ANALYZE command has
        // a lower txn priority than regular DDLs, so that ANALYZE in this thread
        // is always aborted by DROP TABLE.
        ASSERT_OK(conn.Execute("SET yb_use_internal_auto_analyze_service_conn = TRUE"));
        ASSERT_OK(conn.Execute("SET yb_debug_log_internal_restarts=TRUE"));
        ASSERT_OK(conn.Execute("SET log_min_messages=DEBUG3"));
        auto status = conn.Execute("ANALYZE");
    }
  });

  for (int i = 0; i < 10; ++i) {
    ASSERT_OK(conn2.ExecuteFormat("CREATE TABLE tbl_$0 (k INT)", i));
    ASSERT_OK(conn2.ExecuteFormat("DROP TABLE tbl_$0", i));
  }
  stop = true;
  analyze_thread.join();
  ASSERT_NE(conn.ConnStatus(), CONNECTION_BAD);
}

// Test dumping tablet data works for leaders and followers and each returns the same XOR hash.
TEST_F(PgLibPqTest, DumpTabletData) {
  ASSERT_OK(EnsureClientCreated());

  const auto namespace_name = "yugabyte";
  auto conn = ASSERT_RESULT(cluster_->ConnectToDB(namespace_name));
  const auto table_name = "tbl1";
  ASSERT_OK(conn.ExecuteFormat(
      "CREATE TABLE $0 (id INT PRIMARY KEY, name TEXT, salary NUMERIC(12,2)) SPLIT INTO 1 TABLETS",
      table_name));
  ASSERT_OK(conn.ExecuteFormat(
      "INSERT INTO $0 (id, name, salary) SELECT i, 'test' || i, i + 0.50 "
      "FROM generate_series(1, 10) i", table_name));

  std::vector<TabletId> tablet_ids;
  auto table_names = ASSERT_RESULT(client_->ListTables(table_name));
  ASSERT_EQ(table_names.size(), 1);
  const auto yb_table_name = table_names.front();
  ASSERT_OK(client_->GetTablets(yb_table_name, 0 /* max_tablets */, &tablet_ids, NULL));
  ASSERT_EQ(tablet_ids.size(), 1);
  const auto tablet_id = tablet_ids.front();

  // Wait for rows to get replicated to followers.
  SleepFor(1s * kTimeMultiplier);

  // Dump tablet data with a destination path to exercise the binary -> string conversion path,
  // which is required to reproduce decoding bugs for types like NUMERIC.
  const auto dest_path = GetTestPath("dump_tablet_data.out");
  ASSERT_OK(DumpTabletData(/* tserver_idx */ 0, tablet_id, HybridTime(), dest_path));

  faststring dumped;
  ASSERT_OK(ReadFileToString(Env::Default(), dest_path, &dumped));
  const auto dumped_str = dumped.ToString();
  LOG(INFO) << "Dumped tablet data:\n" << dumped_str;
  ASSERT_STR_CONTAINS(dumped_str, Format("Tablet ID: $0", tablet_id));
  ASSERT_STR_CONTAINS(dumped_str, "Row count: 10");
  for (int i = 1; i <= 10; ++i) {
    ASSERT_STR_CONTAINS(dumped_str, Format("$0, test$0, $0.5", i));
  }

  ASSERT_OK(ValidateTabletDataAcrossReplicas(tablet_id));
}

// pg_stat_replication must not wait for the cdc_state table when it doesn't exist (#34797).
TEST_F(PgLibPqTest, PgStatReplicationWithoutCdcStateTable) {
  auto list_slot_entries_calls = [this] {
    return pg_ts->GetMetric<int64>(
        &METRIC_ENTITY_server, "yb.tabletserver",
        &METRIC_handler_latency_yb_tserver_PgClientService_ListSlotEntries, "total_count");
  };
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("SET statement_timeout = '10s'"));
  const auto initial_calls = ASSERT_RESULT(list_slot_entries_calls());

  // No walsenders, so no ListSlotEntries RPC.
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int64_t>("SELECT COUNT(*) FROM pg_stat_replication")), 0);
  ASSERT_EQ(ASSERT_RESULT(list_slot_entries_calls()), initial_calls);

  // A replication connection without a slot makes ListSlotEntries run without cdc_state.
  auto repl_conn = ASSERT_RESULT(ConnectToDBWithReplication("yugabyte"));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int64_t>("SELECT COUNT(*) FROM pg_stat_replication")), 1);
  ASSERT_EQ(ASSERT_RESULT(list_slot_entries_calls()), initial_calls + 1);
}

// Tests that YSQL upgrade re-runs a migration that fails with an error that concurrent user
// activity can cause: a serialization failure (#32301) or a deadlock (#33275).
class PgLibPqYsqlUpgradeRetryTest : public PgLibPqTest {
 protected:
  static constexpr auto kDbName = "upgrade_retry_db";

  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgLibPqTest::UpdateMiniClusterOptions(options);
    // Object locking is on by default only in release builds, and the deadlock test needs it. A
    // deadlock victim that waits on a global object lock fails only when its wait times out, so
    // shorten the wait from 30 s.
    for (auto* flags : {&options->extra_master_flags, &options->extra_tserver_flags}) {
      flags->insert(flags->end(), {
          "--enable_object_locking_for_table_locks=true",
          "--ysql_yb_ddl_transaction_block_enabled=true",
          "--ysql_enable_concurrent_ddl=true",
          "--ysql_yb_enable_invalidation_messages=true",
          "--refresh_waiter_timeout_ms=5000",
      });
    }
  }

  // Creates kDbName with yb_enable_extended_sql_codes enabled, as a user could. The upgrade
  // connection must override it, or a read restart (YB002) and a row-lock deadlock (YB004) would
  // not reach ysql_upgrade as 40001 and 40P01 and would not be retried. The database setting
  // applies to every new connection to it, including the one ysql_upgrade opens.
  Status SetUpDatabase() {
    {
      auto conn = VERIFY_RESULT(Connect());
      RETURN_NOT_OK(conn.ExecuteFormat("CREATE DATABASE $0", kDbName));
      RETURN_NOT_OK(conn.ExecuteFormat(
          "ALTER DATABASE $0 SET yb_enable_extended_sql_codes = true", kDbName));
    }
    conn_.emplace(VERIFY_RESULT(ConnectToDB(kDbName)));
    // ysql_upgrade takes a database's version from the highest row in its pg_yb_migration. A
    // fresh database holds a single row, the newest migration.
    std::tie(major_, minor_) = VERIFY_RESULT((conn_->FetchRow<int32_t, int32_t>(
        "SELECT major, minor FROM pg_yb_migration ORDER BY major DESC, minor DESC LIMIT 1")));
    default_max_retries_ = VERIFY_RESULT(
        cluster_->GetFlag(cluster_->tablet_server(0), "ysql_upgrade_migration_max_retries"));
    return Status::OK();
  }

  // Replaces the newest version row with the previous version, so the database is one migration
  // behind and the UpgradeYsql RPC re-applies the newest migration to it and to no other database.
  // Deleting the only row instead would leave pg_yb_migration empty, and ysql_upgrade would then
  // re-derive the version from catalog state and re-run every migration.
  Status ForgetLatestMigration() {
    const auto [prev_major, prev_minor] =
        minor_ > 0 ? std::pair(major_, minor_ - 1) : std::pair(major_ - 1, 0);
    return conn_->ExecuteFormat(
        "BEGIN;\n"
        "SET LOCAL yb_non_ddl_txn_for_sys_tables_allowed TO true;\n"
        "INSERT INTO pg_yb_migration (major, minor, name) SELECT $2, $3, 'test' WHERE NOT EXISTS "
        "(SELECT 1 FROM pg_yb_migration WHERE major = $2 AND minor = $3);\n"
        "DELETE FROM pg_yb_migration WHERE major = $0 AND minor = $1;\n"
        "COMMIT;", major_, minor_, prev_major, prev_minor);
  }

  // Runs YSQL upgrade the way YBA's RunYsqlUpgrade does: the UpgradeYsql RPC on a tserver, which
  // applies every pending migration to every database.
  Status RunUpgrade() {
    tserver::UpgradeYsqlRequestPB req;
    tserver::UpgradeYsqlResponsePB resp;
    rpc::RpcController rpc;
    rpc.set_timeout(4min * kTimeMultiplier);
    RETURN_NOT_OK(cluster_->GetTServerProxy<tserver::TabletServerAdminServiceProxy>(0)
        .UpgradeYsql(req, &resp, &rpc));
    if (resp.has_error()) {
      return StatusFromPB(resp.error().status());
    }
    return Status::OK();
  }

  // ysql_upgrade inserts the version row only after the script succeeds, so the row is present
  // exactly when the migration was applied.
  Result<uint64_t> LatestMigrationCount() {
    return conn_->FetchRow<PGUint64>(Format(
        "SELECT COUNT(*) FROM pg_yb_migration WHERE major = $0 AND minor = $1", major_, minor_));
  }

  // Makes the first `attempts` attempts of each migration script run `sql` in a new transaction
  // block after the script's own statements have committed.
  Status FailMigrationAttempts(int attempts, const std::string& sql) {
    RETURN_NOT_OK(cluster_->SetFlagOnTServers("TEST_ysql_upgrade_fail_migration_sql", sql));
    return cluster_->SetFlagOnTServers(
        "TEST_ysql_upgrade_fail_migration_attempts", std::to_string(attempts));
  }

  Status SetMaxRetries(const std::string& max_retries) {
    return cluster_->SetFlagOnTServers("ysql_upgrade_migration_max_retries", max_retries);
  }

  std::optional<PGConn> conn_;
  int32_t major_ = 0;
  int32_t minor_ = 0;
  std::string default_max_retries_;
};

// Retries of injected errors.
//
// For each retryable error, a read restart (YB002, seen as 40001) and a row-lock deadlock (YB004,
// seen as 40P01):
// 1. Inject two failures. Each failing attempt runs the whole script, whose statements commit, and
//    then a new transaction block raises the error and is left aborted. So each retry needs a
//    ROLLBACK and an idempotent re-run of a script whose changes are already in the catalog. With
//    the default retry budget the upgrade succeeds and records the migration once.
// 2. Lower ysql_upgrade_migration_max_retries to 1, so the two injected failures exhaust it. The
//    upgrade then fails with the injected error and does not record the migration.
// Finally:
// 3. Inject a single failure that isn't retryable: XX000 without the deadlock message. The upgrade
//    fails on it even with the default retry budget.
//
// Because the test re-applies whichever migration is newest, a new migration that errors when
// re-run also fails here. TestYsqlUpgrade.upgradeIsIdempotent is what checks that a re-run leaves
// the catalog, including OIDs, unchanged.
TEST_F_EX(PgLibPqTest, YsqlUpgradeRetriesConcurrencyErrors, PgLibPqYsqlUpgradeRetryTest) {
  constexpr auto kInjectedError = "Injected error";
  const auto raise_sql = [kInjectedError](const char* errcode) {
    return Format(
        "DO $$$$ BEGIN RAISE EXCEPTION '$0' USING ERRCODE = '$1'; END $$$$;",
        kInjectedError, errcode);
  };

  ASSERT_OK(SetUpDatabase());

  for (const auto* errcode : {"YB002", "YB004"}) {
    SCOPED_TRACE(errcode);
    ASSERT_OK(SetMaxRetries(default_max_retries_));

    // Step 1: attempts 1 and 2 fail and are retried, attempt 3 succeeds.
    ASSERT_OK(FailMigrationAttempts(2, raise_sql(errcode)));
    ASSERT_OK(ForgetLatestMigration());
    ASSERT_OK(RunUpgrade());
    ASSERT_EQ(ASSERT_RESULT(LatestMigrationCount()), 1U);

    // Step 2: attempt 1 fails and is retried once, attempt 2 fails and the error is returned.
    ASSERT_OK(SetMaxRetries("1"));
    ASSERT_OK(ForgetLatestMigration());
    auto status = RunUpgrade();
    ASSERT_NOK(status);
    ASSERT_STR_CONTAINS(status.ToString(), kInjectedError);
    ASSERT_EQ(ASSERT_RESULT(LatestMigrationCount()), 0U);
  }

  // Step 3: a non-retryable error fails the upgrade on its first occurrence. The previous
  // iteration left the migration unrecorded, so the upgrade re-applies it.
  ASSERT_OK(SetMaxRetries(default_max_retries_));
  ASSERT_OK(FailMigrationAttempts(1, raise_sql("XX000")));
  auto status = RunUpgrade();
  ASSERT_NOK(status);
  ASSERT_STR_CONTAINS(status.ToString(), kInjectedError);
  ASSERT_EQ(ASSERT_RESULT(LatestMigrationCount()), 0U);
}

// Retries of a real deadlock on global object locks (#33275).
//
// The migration's first attempt locks t1 and then t2, while a user transaction locks t2 and then
// t1. The user transaction starts first, and the deadlock detector aborts the newest transaction
// in a cycle, so the migration is the victim. The error reaches ysql_upgrade as XX000 with the
// deadlock detector's message rather than as 40P01, which is what ysql_upgrade matches on.
// 1. With retries disabled, the upgrade fails with that message. This step fails if the message
//    changes and ysql_upgrade would no longer recognize the deadlock.
// 2. With the default retry budget, the upgrade succeeds and records the migration.
TEST_F_EX(PgLibPqTest, YsqlUpgradeRetriesObjectLockDeadlock, PgLibPqYsqlUpgradeRetryTest) {
  ASSERT_OK(SetUpDatabase());
  ASSERT_OK(conn_->Execute("CREATE TABLE t1 (k INT)"));
  ASSERT_OK(conn_->Execute("CREATE TABLE t2 (k INT)"));
  ASSERT_OK(FailMigrationAttempts(
      1, "LOCK TABLE t1 IN ACCESS EXCLUSIVE MODE; LOCK TABLE t2 IN ACCESS EXCLUSIVE MODE;"));
  auto user_conn = ASSERT_RESULT(ConnectToDB(kDbName));

  const auto run_deadlocked_upgrade = [this, &user_conn]() -> Status {
    RETURN_NOT_OK(ForgetLatestMigration());
    RETURN_NOT_OK(user_conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
    RETURN_NOT_OK(user_conn.Execute("LOCK TABLE t2 IN ACCESS EXCLUSIVE MODE"));
    auto upgrade = std::async(std::launch::async, [this] { return RunUpgrade(); });
    // The migration holds t1 once it waits for t2.
    auto status = WaitFor([this]() -> Result<bool> {
      return VERIFY_RESULT(conn_->FetchRow<PGUint64>(
          "SELECT COUNT(*) FROM pg_locks WHERE NOT granted AND relation = 't2'::regclass")) > 0;
    }, 60s * kTimeMultiplier, "Migration waits for t2");
    if (status.ok()) {
      // Closes the cycle. The migration is aborted, so this lock is then granted.
      status = user_conn.Execute("LOCK TABLE t1 IN ACCESS EXCLUSIVE MODE");
    }
    // Ends the user transaction either way, so that the upgrade can finish.
    const auto commit_status = user_conn.CommitTransaction();
    const auto upgrade_status = upgrade.get();
    RETURN_NOT_OK(status);
    RETURN_NOT_OK(commit_status);
    return upgrade_status;
  };

  // Step 1.
  ASSERT_OK(SetMaxRetries("0"));
  auto status = run_deadlocked_upgrade();
  ASSERT_NOK(status);
  ASSERT_STR_CONTAINS(status.ToString(), "aborted due to a deadlock");
  ASSERT_EQ(ASSERT_RESULT(LatestMigrationCount()), 0U);

  // Step 2.
  ASSERT_OK(SetMaxRetries(default_max_retries_));
  ASSERT_OK(run_deadlocked_upgrade());
  ASSERT_EQ(ASSERT_RESULT(LatestMigrationCount()), 1U);
}

// A retried UpgradeYsql RPC waits for the upgrade that an earlier, timed-out RPC started, instead
// of running a second upgrade next to it (#35773).
//
// Flow:
// 1. Pause upgrades once they start. The first RPC starts an upgrade and times out on the client,
//    but the upgrade keeps running on the tserver.
// 2. A retry waits for that upgrade until its own deadline and fails with a clear error. Without
//    the wait, the retry would start a second upgrade.
// 3. After the pause ends, the first upgrade finishes and a retry succeeds.
TEST_F(PgLibPqTest, YsqlUpgradeRetryWaitsForRunningUpgrade) {
  const auto run_upgrade = [this](MonoDelta timeout) -> Status {
    tserver::UpgradeYsqlRequestPB req;
    tserver::UpgradeYsqlResponsePB resp;
    rpc::RpcController rpc;
    rpc.set_timeout(timeout);
    RETURN_NOT_OK(cluster_->GetTServerProxy<tserver::TabletServerAdminServiceProxy>(0)
        .UpgradeYsql(req, &resp, &rpc));
    if (resp.has_error()) {
      return StatusFromPB(resp.error().status());
    }
    return Status::OK();
  };

  // Step 1.
  ASSERT_OK(cluster_->SetFlagOnTServers("TEST_pause_ysql_upgrade", "true"));
  auto status = run_upgrade(2s);
  ASSERT_TRUE(status.IsTimedOut()) << status;

  // Step 2.
  status = run_upgrade(5s);
  ASSERT_TRUE(status.IsTimedOut()) << status;
  ASSERT_STR_CONTAINS(status.ToString(), "YSQL upgrade already in progress");

  // Step 3.
  ASSERT_OK(cluster_->SetFlagOnTServers("TEST_pause_ysql_upgrade", "false"));
  ASSERT_OK(run_upgrade(4min * kTimeMultiplier));
}

// Test yb-admin get_table_hash command for colocated, non-colocated tables with different number of
// tablets, but same data returns the same XOR hash.
TEST_F(PgLibPqTest, TestGetTableXorHash) {
  ASSERT_OK(EnsureClientCreated());

  auto conn = ASSERT_RESULT(Connect());
  const auto namespace_name = "colocated_db";
  ASSERT_OK(conn.ExecuteFormat("CREATE DATABASE $0 WITH colocation = true", namespace_name));
  conn = ASSERT_RESULT(ConnectToDB(namespace_name));

  // Non-colocated table with 1 tablet.
  const auto tbl1 = "tbl1";
  ASSERT_OK(conn.ExecuteFormat(
      "CREATE TABLE $0 (id INT PRIMARY KEY, name TEXT) WITH (colocation = false) SPLIT INTO 1 "
      "TABLETS",
      tbl1));
  ASSERT_OK(conn.ExecuteFormat(
      "INSERT INTO $0 (id, name) SELECT i, 'test' || i FROM generate_series(1, 10) i", tbl1));
  const auto tbl1_id = ASSERT_RESULT(GetTableIdByTableName(client_.get(), namespace_name, tbl1));

  // Non-colocated table with 5 tablets.
  const auto tbl2 = "tbl2";
  ASSERT_OK(conn.ExecuteFormat(
      "CREATE TABLE $0 (id INT PRIMARY KEY, name TEXT) WITH (colocation = false) SPLIT INTO 5 "
      "TABLETS",
      tbl2));
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 SELECT * FROM $1", tbl2, tbl1));
  const auto tbl2_id = ASSERT_RESULT(GetTableIdByTableName(client_.get(), namespace_name, tbl2));

  // Colocated table with 1 tablet.
  const auto colocated_tbl = "colocated_tbl";
  ASSERT_OK(conn.ExecuteFormat("CREATE TABLE $0 (id INT PRIMARY KEY, name TEXT)", colocated_tbl));
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 SELECT * FROM $1", colocated_tbl, tbl1));
  const auto colocated_tbl_id =
      ASSERT_RESULT(GetTableIdByTableName(client_.get(), namespace_name, colocated_tbl));

  auto tbl1_output = ASSERT_RESULT(RunYbAdminCommand(Format("get_table_hash $0", tbl1_id)));
  auto tbl2_output = ASSERT_RESULT(RunYbAdminCommand(Format("get_table_hash $0", tbl2_id)));
  auto colocated_tbl_output =
      ASSERT_RESULT(RunYbAdminCommand(Format("get_table_hash $0", colocated_tbl_id)));

  auto extract_from_output = [&](const std::string& output) -> std::pair<uint64_t, uint64_t> {
    LOG(INFO) << "Command output: " << output;
    // Extract the row count from the output.
    // Total row count: 100
    // Total XOR hash: 1234567890
    const auto total_row_count_prefix = "Total row count: ";
    const auto total_xor_hash_prefix = "Total XOR hash: ";
    auto row_count_pos = output.find(total_row_count_prefix);
    auto xor_hash_pos = output.find(total_xor_hash_prefix);
    auto row_count = std::stoull(output.substr(row_count_pos + strlen(total_row_count_prefix)));
    auto xor_hash = std::stoull(output.substr(xor_hash_pos + strlen(total_xor_hash_prefix)));
    LOG(INFO) << "Row count: " << row_count << ", XOR hash: " << xor_hash;
    return std::make_pair(row_count, xor_hash);
  };
  auto [tbl1_row_count, tbl1_xor_hash] = extract_from_output(tbl1_output);
  auto [tbl2_row_count, tbl2_xor_hash] = extract_from_output(tbl2_output);
  auto [colocated_tbl_row_count, colocated_tbl_xor_hash] =
      extract_from_output(colocated_tbl_output);

  ASSERT_EQ(tbl1_row_count, 10);
  ASSERT_NE(tbl1_xor_hash, 0);

  ASSERT_EQ(tbl2_row_count, 10);
  ASSERT_EQ(tbl1_xor_hash, tbl2_xor_hash);

  ASSERT_EQ(colocated_tbl_row_count, 10);
  ASSERT_EQ(colocated_tbl_xor_hash, tbl1_xor_hash);
}

class PgLibPqTestDropTableIfExistsCascadeRetry : public PgLibPqTest {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgLibPqTest::UpdateMiniClusterOptions(options);

    // Disable object locking and transactional DDL. If they are enabled, DDL conflicts
    // are either avoided or DDL statement retries are not supported in READ COMMITTED,
    // which would prevent us from exercising the DDL retry path.
    ToggleDDLMode(options->extra_master_flags, /* use_legacy = */ true);
    ToggleDDLMode(options->extra_tserver_flags, /* use_legacy = */ true);

    // DDL statement retries are only supported in READ COMMITTED isolation.
    // In debug builds, this flag defaults to false, causing READ COMMITTED to fall back
    // to REPEATABLE READ, which would prevent the DDL retry.
    options->extra_master_flags.push_back("--yb_enable_read_committed_isolation=true");
    options->extra_tserver_flags.push_back("--yb_enable_read_committed_isolation=true");
  }
};

// Test for #29871: SMgrRelation hashtable corrupted during DDL retry.
TEST_F(PgLibPqTestDropTableIfExistsCascadeRetry, DropTableIfExistsCascadeRetry) {
  auto conn = ASSERT_RESULT(Connect());
  // Using SERIAL creates a sequence. Dropping a sequence schedules a physical file
  // deletion via RelationDropStorage, which adds it to the pendingDeletes list.
  ASSERT_OK(conn.Execute("CREATE TABLE drop_retry_test(a SERIAL PRIMARY KEY)"));
  ASSERT_OK(conn.Execute("CREATE INDEX drop_retry_test_idx ON drop_retry_test(a)"));

  // Inject a transaction conflict error at the end of the next DDL statement.
  ASSERT_OK(conn.Execute("SET yb_test_fail_next_ddl = 5"));

  // This should succeed because the DDL retry wrapper will catch the conflict and retry.
  // The fix ensures that the pendingDeletes list is cleared before the retry,
  // preventing the "SMgrRelation hashtable corrupted" double-close error.
  ASSERT_OK(conn.Execute("DROP TABLE IF EXISTS drop_retry_test CASCADE"));
}

// Test for #31248: NULL-pointer dereference during DDL retry.
TEST_F(PgLibPqTestDropTableIfExistsCascadeRetry, DropTableIfExistsCascadeRetryCrash) {
  auto conn = ASSERT_RESULT(Connect());

  // Suppress NOTICE messages (e.g., from CREATE TABLE IF NOT EXISTS).
  // If any messages are sent to the client before the DDL retry is triggered,
  // the query layer will refuse to retry, throwing "query layer retry isn't
  // possible because data was already transferred".
  ASSERT_OK(conn.Execute("SET client_min_messages = WARNING"));

  // The injected fault causes a transaction conflict, which triggers a DDL retry.
  // The bug (NULL-pointer dereference) occurs during this retry because the
  // aborted transaction clears the relcache, causing RelationIdGetRelation
  // to return NULL on the second attempt.
  // If the bug is present, this will crash with SIGSEGV.
  // If the bug is fixed, the retry will gracefully fail with an error because
  // the relation is already dropped in the relcache.
  auto status = conn.Execute(
      "DO $$ \n"
      "BEGIN \n"
      "  CREATE TABLE IF NOT EXISTS drop_retry_test_crash(a INT); \n"
      "  SET yb_test_fail_drop_after_heap_drop = true; \n"
      "  DROP TABLE IF EXISTS drop_retry_test_crash CASCADE; \n"
      "END $$;");

  ASSERT_NOK_STR_CONTAINS(status, "could not open relation with OID");

  // Verify that the catalog is NOT corrupted.
  // Note that this test runs with transactional DDL disabled! This means
  // that in YB DDL operations (like CREATE TABLE) commit immediately and
  // are not rolled back even if the surrounding PL/pgSQL DO block aborts.
  // Because the DROP TABLE failed and aborted the DO block, the CREATE TABLE
  // from the first attempt remains committed.
  // The fact that this SELECT succeeds proves that the table exists in BOTH
  // the PostgreSQL catalog and DocDB (no split-brain corruption).
  ASSERT_OK(conn.FetchMatrix("SELECT * FROM drop_retry_test_crash", 0, 1));
}

class PgLibPqTestTxnDdlCommitRetry : public PgLibPqTest {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgLibPqTest::UpdateMiniClusterOptions(options);
    for (auto* flags : {&options->extra_master_flags, &options->extra_tserver_flags}) {
      flags->insert(flags->end(), {
          "--enable_object_locking_for_table_locks=true",
          "--ysql_yb_ddl_transaction_block_enabled=true",
          "--ysql_enable_concurrent_ddl=true",
          "--ysql_yb_enable_ddl_savepoint_support=true",
          "--yb_enable_read_committed_isolation=true",
      });
    }
  }

  struct Isolation {
    std::string name;
    std::string suffix;
    // Whether a statement that changed the catalog is retried in an explicit block.
    bool retry_allowed_in_block;
  };
  const std::vector<Isolation> kIsolations = {
      {"read committed", "rc", true}, {"repeatable read", "rr", false}};
};

// Test for #37717: a retryable error raised while committing a statement that
// ran DDL outside a transaction block must reach the client, and must not leave
// pg_class.relchecks out of step with the table's CHECK constraints.
// yb_test_fail_next_ddl = 5 (kConflict) and 6 (kDeadlock) raise the error at
// the start of YBCommitTransactionContainingDDL; 7 (kConflict) and 8 (kDeadlock)
// raise it in place of an error from the commit RPC, after the DDL transaction
// state has been cleared.  Each mode runs the ALTER on its own, inside a DO
// block, and inside a function called by a SELECT, under both READ COMMITTED
// and REPEATABLE READ: a retry would re-run the whole statement, DDL included,
// with the same stale caches.  (Under REPEATABLE READ, only the SELECT is
// retried by default.)
TEST_F(PgLibPqTestTxnDdlCommitRetry, AddCheckConstraintCommitRetry) {
  struct FailMode {
    int mode;
    std::string error;
  };
  struct StmtForm {
    std::string name;
    std::string format;  // $0 is the table.
    bool returns_rows;
  };
  auto conn = ASSERT_RESULT(Connect());
  // Runs the statements under test, all through the simple query protocol so
  // that every form goes through the same retry path.
  auto stmt_conn = ASSERT_RESULT(Connect(/* simple_query_protocol = */ true));
  const auto run = [&stmt_conn](const std::string& stmt, bool returns_rows) {
    return returns_rows ? ResultToStatus(stmt_conn.Fetch(stmt)) : stmt_conn.Execute(stmt);
  };
  ASSERT_OK(conn.Execute(
      "CREATE FUNCTION add_check(tbl text) RETURNS void LANGUAGE plpgsql AS $$ BEGIN "
      "EXECUTE format('ALTER TABLE %I ADD CONSTRAINT c CHECK (a > 0) NOT VALID', tbl); "
      "END $$"));
  const std::vector<StmtForm> kForms = {
      {"alter", "ALTER TABLE $0 ADD CONSTRAINT c CHECK (a > 0) NOT VALID", false},
      {"do", "DO $$$$ BEGIN ALTER TABLE $0 ADD CONSTRAINT c CHECK (a > 0) NOT VALID; END $$$$",
       false},
      {"func", "SELECT add_check('$0')", true}};
  for (const auto& [isolation, suffix, _] : kIsolations) {
    ASSERT_OK(stmt_conn.ExecuteFormat("SET default_transaction_isolation = '$0'", isolation));
    for (const auto& [mode, error] : std::vector<FailMode>{
             {5, "failed DDL operation with conflict as requested"},
             {6, "failed DDL operation with deadlock as requested"},
             {7, "failed DDL commit with conflict as requested"},
             {8, "failed DDL commit with deadlock as requested"}}) {
      for (const auto& form : kForms) {
        SCOPED_TRACE(Format(
            "$0, yb_test_fail_next_ddl = $1, statement: $2", isolation, mode, form.name));
        const auto table = Format("t$0_$1_$2", mode, form.name, suffix);
        const auto stmt = Format(form.format, table);
        const auto check_query = Format(
            "SELECT relchecks, (SELECT count(*) FROM pg_constraint "
            "WHERE conrelid = '$0'::regclass AND contype = 'c') "
            "FROM pg_class WHERE oid = '$0'::regclass", table);
        ASSERT_OK(conn.ExecuteFormat("CREATE TABLE $0 (a INT)", table));

        // The failed commit must not be retried internally: the PG-side
        // transaction is not aborted before such a retry, and the re-run used
        // to see the failed attempt's constraint in the backend's caches and
        // set relchecks to 2.
        ASSERT_OK(stmt_conn.ExecuteFormat("SET yb_test_fail_next_ddl = $0", mode));
        ASSERT_NOK_STR_CONTAINS(run(stmt, form.returns_rows), error);
        auto [relchecks, check_rows] =
            ASSERT_RESULT((conn.FetchRow<int16_t, int64_t>(check_query)));
        ASSERT_EQ(relchecks, 0);
        ASSERT_EQ(check_rows, 0);

        // Running the statement again works and leaves the catalog consistent.
        ASSERT_OK(run(stmt, form.returns_rows));
        std::tie(relchecks, check_rows) =
            ASSERT_RESULT((conn.FetchRow<int16_t, int64_t>(check_query)));
        ASSERT_EQ(relchecks, 1);
        ASSERT_EQ(check_rows, 1);
        ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 VALUES (1)", table));
      }
    }
  }
}

// Test for #37717 in an explicit transaction block: the first statement after
// BEGIN calls a function that runs an ALTER and then, once, raises a retryable
// error (read restart, kConflict or kDeadlock).  In READ COMMITTED the retry
// rolls back the statement's internal subtransaction first, so it is allowed
// and must commit a consistent catalog.  In REPEATABLE READ the retry would
// restart the transaction without aborting the PG-side transaction, with no
// internal subtransaction to roll back, so it must be refused, and the session
// must stay usable.
TEST_F(PgLibPqTestTxnDdlCommitRetry, AddCheckConstraintRetryInBlock) {
  struct ErrorCode {
    std::string sqlstate;
    std::string name;
  };
  auto conn = ASSERT_RESULT(Connect());
  // Runs the statements under test through the simple query protocol.
  auto stmt_conn = ASSERT_RESULT(Connect(/* simple_query_protocol = */ true));
  // nextval is not rolled back, so the error is raised by the first attempt
  // only, however the retry treats the PG-side state.
  ASSERT_OK(conn.Execute("CREATE SEQUENCE fail_once CACHE 1"));
  ASSERT_OK(conn.Execute(
      "CREATE FUNCTION add_check_then_fail(tbl text, code text) RETURNS void "
      "LANGUAGE plpgsql AS $$ BEGIN "
      "EXECUTE format('ALTER TABLE %I ADD CONSTRAINT c CHECK (a > 0) NOT VALID', tbl); "
      "IF nextval('fail_once') = 1 THEN "
      "RAISE EXCEPTION 'injected retryable error' USING ERRCODE = code; "
      "END IF; "
      "END $$"));
  for (const auto& [isolation, suffix, retry_allowed] : kIsolations) {
    for (const auto& [sqlstate, error_name] : std::vector<ErrorCode>{
             {"YB002", "read_restart"}, {"YB003", "conflict"}, {"YB004", "deadlock"}}) {
      SCOPED_TRACE(Format("$0, $1", isolation, error_name));
      const auto table = Format("tb_$0_$1", suffix, error_name);
      const auto check_query = Format(
          "SELECT relchecks, (SELECT count(*) FROM pg_constraint "
          "WHERE conrelid = '$0'::regclass AND contype = 'c') "
          "FROM pg_class WHERE oid = '$0'::regclass", table);
      ASSERT_OK(conn.ExecuteFormat("CREATE TABLE $0 (a INT)", table));
      ASSERT_OK(ResultToStatus(stmt_conn.Fetch("SELECT setval('fail_once', 1, false)")));

      ASSERT_OK(stmt_conn.ExecuteFormat("BEGIN ISOLATION LEVEL $0", isolation));
      const auto select_status = ResultToStatus(stmt_conn.FetchFormat(
          "SELECT add_check_then_fail('$0', '$1')", table, sqlstate));
      if (retry_allowed) {
        ASSERT_OK(select_status);
        ASSERT_OK(stmt_conn.Execute("COMMIT"));
      } else {
        ASSERT_NOK_STR_CONTAINS(select_status, "injected retryable error");
        ASSERT_OK(stmt_conn.Execute("ROLLBACK"));
      }
      auto [relchecks, check_rows] =
          ASSERT_RESULT((conn.FetchRow<int16_t, int64_t>(check_query)));
      ASSERT_EQ(relchecks, check_rows);
      ASSERT_EQ(check_rows, retry_allowed ? 1 : 0);

      // The session stays usable, and the table ends up with the constraint.
      if (!retry_allowed) {
        ASSERT_OK(stmt_conn.ExecuteFormat(
            "ALTER TABLE $0 ADD CONSTRAINT c CHECK (a > 0) NOT VALID", table));
        std::tie(relchecks, check_rows) =
            ASSERT_RESULT((conn.FetchRow<int16_t, int64_t>(check_query)));
        ASSERT_EQ(relchecks, 1);
        ASSERT_EQ(check_rows, 1);
      }
      ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 VALUES (1)", table));
    }
  }
}

class PgMinimalPrefetchStaleRelcacheTest : public PgLibPqTest {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgLibPqTest::UpdateMiniClusterOptions(options);
    options->extra_tserver_flags.push_back("--ysql_minimal_catalog_caches_preload=true");
    options->extra_tserver_flags.push_back("--ysql_enable_relcache_init_optimization=false");
    // Force relcache rebuild by disabling revalidation, to ensure we test the rebuild path.
    options->extra_tserver_flags.push_back("--ysql_max_invalidation_message_queue_size=0");
  }
};

TEST_F_EX(PgLibPqTest, StaleRelcacheNegativeCacheBug, PgMinimalPrefetchStaleRelcacheTest) {
  auto conn = ASSERT_RESULT(Connect());

  // 1. Create a user and a schema with the same name.
  ASSERT_OK(conn.Execute("CREATE ROLE test_user LOGIN"));
  ASSERT_OK(conn.Execute("CREATE SCHEMA test_user AUTHORIZATION test_user"));
  ASSERT_OK(conn.Execute("CREATE TABLE test_user.my_table (id INT)"));
  ASSERT_OK(conn.Execute("GRANT SELECT ON test_user.my_table TO test_user"));

  // 2. Run ANALYZE to increment the catalog version and make the relcache init file stale.
  ASSERT_OK(conn.Execute("ANALYZE test_user.my_table"));

  // 3. Connect as the new user.
  // Because the init file is stale and optimization is off, this connection will rebuild
  // the relcache. Because minimal prefetch is on, it will prefetch only system tables.
  // During rebuild, it will call get_namespace_oid("test_user").
  // The active prefetcher will intercept this, find nothing (since it's a user schema),
  // and create a negative cache entry for the "test_user" namespace.
  auto conn2 = ASSERT_RESULT(ConnectToDBAsUser("yugabyte", "test_user"));

  // 4. Try to query the table.
  // The parser will look up the "test_user" namespace.
  // Before the fix, this would hit the negative cache entry and fail to resolve the table.
  // After the fix, it should succeed.
  auto res = ASSERT_RESULT(conn2.Fetch("SELECT * FROM test_user.my_table"));
  ASSERT_EQ(PQntuples(res.get()), 0);
}

// Query layer retries of a statement inside a transaction block that is sent in an
// extended-protocol pipeline. Each function raises a retriable error on its first call only.
class PgLibPqTestRetryInBlock : public PgLibPqTest {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgLibPqTest::UpdateMiniClusterOptions(options);
    options->extra_master_flags.push_back("--yb_enable_read_committed_isolation=true");
    options->extra_tserver_flags.push_back("--yb_enable_read_committed_isolation=true");
  }

  struct PipelineResult {
    ExecStatusType status;
    std::string text;  // first row's first column, or the error message
  };

  // Sends the statements in one pipeline with a single Sync, and returns one result per statement.
  Result<std::vector<PipelineResult>> RunPipeline(const std::vector<std::string>& statements) {
    const auto hostport = cluster_->ysql_hostport(0);
    const auto conn_str = Format(
        "host=$0 port=$1 dbname=yugabyte user=$2", hostport.host(), hostport.port(),
        PGConnSettings::kDefaultUser);
    PGConnPtr conn(PQconnectdb(conn_str.c_str()));
    SCHECK_EQ(PQstatus(conn.get()), CONNECTION_OK, IllegalState, PQerrorMessage(conn.get()));
    SCHECK_EQ(PQenterPipelineMode(conn.get()), 1, IllegalState, PQerrorMessage(conn.get()));
    for (const auto& statement : statements) {
      SCHECK_EQ(
          PQsendQueryParams(
              conn.get(), statement.c_str(), 0, nullptr, nullptr, nullptr, nullptr, 0),
          1, IllegalState, PQerrorMessage(conn.get()));
    }
    SCHECK_EQ(PQpipelineSync(conn.get()), 1, IllegalState, PQerrorMessage(conn.get()));
    SCHECK_EQ(PQflush(conn.get()), 0, IllegalState, PQerrorMessage(conn.get()));

    std::vector<PipelineResult> results;
    for (bool done = false; !done;) {
      PGResultPtr res(PQgetResult(conn.get()));
      if (!res) {
        // A NULL result only delimits one command's results from the next.
        SCHECK_NE(PQstatus(conn.get()), CONNECTION_BAD, IllegalState, PQerrorMessage(conn.get()));
        continue;
      }
      const auto status = PQresultStatus(res.get());
      switch (status) {
        case PGRES_PIPELINE_SYNC:
          done = true;
          break;
        case PGRES_TUPLES_OK:
          results.push_back({status, PQntuples(res.get()) ? PQgetvalue(res.get(), 0, 0) : ""});
          break;
        case PGRES_COMMAND_OK:
          results.push_back({status, PQcmdStatus(res.get())});
          break;
        default:
          results.push_back({status, PQresultErrorMessage(res.get())});
          break;
      }
    }
    return results;
  }
};

// An internal savepoint is pushed for every Execute of the batch, so the READ COMMITTED statement
// retry of a non-first statement rolls back its own subtransaction rather than FATALing with
// "RollbackAndReleaseCurrentSubTransaction: unexpected state INPROGRESS" when the first
// statement's tag (SET) skipped the savepoint.
TEST_F(PgLibPqTestRetryInBlock, ReadCommittedPipelineRetryAfterSet) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE SEQUENCE attempt"));
  ASSERT_OK(conn.Execute("CREATE TABLE t (k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(conn.Execute("INSERT INTO t VALUES (1, 0)"));
  // STABLE: a volatile function advances the command id, which the batch check refuses to retry.
  ASSERT_OK(conn.Execute(
      "CREATE FUNCTION f() RETURNS INT LANGUAGE plpgsql STABLE AS $$ BEGIN "
      "IF nextval('attempt') = 1 THEN "
      "RAISE EXCEPTION 'injected kConflict' USING ERRCODE = 'YB003'; END IF; "
      "RETURN 1; END $$"));

  const auto results = ASSERT_RESULT(RunPipeline({
      "BEGIN ISOLATION LEVEL READ COMMITTED",
      "SET work_mem = '7MB'",
      "UPDATE t SET v = f() WHERE k = 1",
      "SELECT v FROM t WHERE k = 1",
      "COMMIT",
  }));
  ASSERT_EQ(results.size(), 5);
  for (const auto& result : results) {
    ASSERT_NE(result.status, PGRES_FATAL_ERROR) << result.text;
  }
  ASSERT_EQ(results[2].text, "UPDATE 1");
  ASSERT_EQ(results[3].text, "1");
}

// A retry inside a REPEATABLE READ block keeps the state the batch set before the failed
// statement: a user SAVEPOINT and a SET ROLE (#36679, #33921).
TEST_F(PgLibPqTestRetryInBlock, RepeatableReadPipelineRetryKeepsSavepointAndRole) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE SEQUENCE attempt"));
  ASSERT_OK(conn.Execute("CREATE ROLE alice"));
  ASSERT_OK(conn.Execute("GRANT USAGE ON SEQUENCE attempt TO alice"));
  ASSERT_OK(conn.Execute(
      "CREATE FUNCTION f() RETURNS TEXT LANGUAGE plpgsql AS $$ BEGIN "
      "IF nextval('attempt') = 1 THEN "
      "RAISE EXCEPTION 'injected kConflict' USING ERRCODE = 'YB003'; END IF; "
      "RETURN current_user; END $$"));
  ASSERT_OK(conn.Execute("GRANT EXECUTE ON FUNCTION f() TO alice"));

  const auto results = ASSERT_RESULT(RunPipeline({
      "BEGIN ISOLATION LEVEL REPEATABLE READ",
      "SAVEPOINT s",
      "SET ROLE alice",
      "SELECT f()",
      "RELEASE SAVEPOINT s",
      "COMMIT",
  }));
  ASSERT_EQ(results.size(), 6);
  for (const auto& result : results) {
    ASSERT_NE(result.status, PGRES_FATAL_ERROR) << result.text;
  }
  ASSERT_EQ(results[3].text, "alice");
}

// A REPEATABLE READ retry takes a new transaction snapshot, so it must be refused once an earlier
// statement of the batch used the old one: its rows, at the old read point, are already in the
// reply even though nothing was flushed and no command id advanced.
TEST_F(PgLibPqTestRetryInBlock, RepeatableReadPipelineRefusesRetryAfterRead) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE SEQUENCE attempt"));
  ASSERT_OK(conn.Execute("CREATE TABLE t (k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(conn.Execute("INSERT INTO t VALUES (1, 0)"));
  ASSERT_OK(conn.Execute(
      "CREATE FUNCTION f() RETURNS INT LANGUAGE plpgsql STABLE AS $$ BEGIN "
      "IF nextval('attempt') = 1 THEN "
      "RAISE EXCEPTION 'injected kConflict' USING ERRCODE = 'YB003'; END IF; "
      "RETURN 1; END $$"));

  const auto results = ASSERT_RESULT(RunPipeline({
      "BEGIN ISOLATION LEVEL REPEATABLE READ",
      "SELECT v FROM t WHERE k = 1",
      "UPDATE t SET v = f() WHERE k = 1",
      "COMMIT",
  }));
  ASSERT_GE(results.size(), 3);
  ASSERT_EQ(results[1].text, "0");
  ASSERT_EQ(results[2].status, PGRES_FATAL_ERROR);
  ASSERT_STR_CONTAINS(results[2].text, "already used its snapshot");
}

} // namespace yb::pgwrapper
