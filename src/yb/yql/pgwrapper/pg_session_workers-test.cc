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

#include <atomic>
#include <fstream>
#include <string>
#include <vector>

#include "yb/util/backoff_waiter.h"
#include "yb/util/random_util.h"
#include "yb/util/test_thread_holder.h"
#include "yb/util/tsan_util.h"

#include "yb/yql/pgwrapper/libpq_utils.h"
#include "yb/yql/pgwrapper/pg_mini_test_base.h"

DECLARE_bool(TEST_emulate_op_lost_on_write);
DECLARE_bool(TEST_fail_write_perform_early);
DECLARE_bool(TEST_hold_write_perform_before_turn);
DECLARE_bool(enable_object_locking_for_table_locks);
DECLARE_bool(pg_client_session_use_workers);
DECLARE_bool(pg_client_use_shared_memory);
DECLARE_bool(yb_enable_read_committed_isolation);
DECLARE_bool(ysql_yb_ddl_transaction_block_enabled);
DECLARE_int32(pg_client_extra_timeout_ms);
DECLARE_int32(rpc_workers_limit);
DECLARE_uint32(pg_client_session_num_workers);
DECLARE_uint64(pg_client_heartbeat_interval_ms);
DECLARE_uint64(pg_client_session_expiration_ms);

using namespace std::literals;

namespace yb::pgwrapper {

// Runs PG client sessions on two workers, less than any test here has connections.
class PgSessionWorkersTest : public PgMiniTestBase {
 protected:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_pg_client_session_use_workers) = UseWorkers();
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_pg_client_session_num_workers) = 2;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_yb_enable_read_committed_isolation) = true;
    PgMiniTestBase::SetUp();
  }

  size_t NumTabletServers() override { return 1; }

  virtual bool UseWorkers() const { return true; }

  void TestTransfers();
};

// Each transaction moves money between two accounts, so the total stays the same. Covers fast path
// writes, savepoints, aborts and conflicts from many sessions of one worker. Half of the threads
// use READ COMMITTED, where each statement has an internal savepoint and is retried after a
// conflict.
void PgSessionWorkersTest::TestTransfers() {
  constexpr int kNumAccounts = 40;
  constexpr int kInitialBalance = 1000;
  constexpr int kNumThreads = 16;
  constexpr int kNumTransfers = RegularBuildVsSanitizers(60, 10);

  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE accounts (id INT PRIMARY KEY, balance INT)"));
  ASSERT_OK(conn.ExecuteFormat(
      "INSERT INTO accounts SELECT i, $0 FROM generate_series(1, $1) i",
      kInitialBalance, kNumAccounts));
  ASSERT_OK(conn.Execute("CREATE TABLE log (id SERIAL PRIMARY KEY, thread INT)"));

  std::atomic<int> committed{0};
  TestThreadHolder threads;
  for (int t = 0; t != kNumThreads; ++t) {
    threads.AddThreadFunctor([this, t, &committed] {
      auto thread_conn = ASSERT_RESULT(Connect());
      for (int i = 0; i != kNumTransfers; ++i) {
        const auto from = RandomUniformInt(1, kNumAccounts);
        const auto to = from % kNumAccounts + 1;
        auto transfer = [&]() -> Status {
          RETURN_NOT_OK(thread_conn.StartTransaction(
              t % 2 ? IsolationLevel::SNAPSHOT_ISOLATION : IsolationLevel::READ_COMMITTED));
          RETURN_NOT_OK(thread_conn.ExecuteFormat(
              "UPDATE accounts SET balance = balance - 1 WHERE id = $0", from));
          RETURN_NOT_OK(thread_conn.Execute("SAVEPOINT s"));
          RETURN_NOT_OK(thread_conn.ExecuteFormat(
              "UPDATE accounts SET balance = balance + 100 WHERE id = $0", to));
          RETURN_NOT_OK(thread_conn.Execute("ROLLBACK TO SAVEPOINT s"));
          RETURN_NOT_OK(thread_conn.ExecuteFormat(
              "UPDATE accounts SET balance = balance + 1 WHERE id = $0", to));
          return i % 5 == 0 ? thread_conn.RollbackTransaction() : thread_conn.CommitTransaction();
        };
        if (transfer().ok()) {
          ++committed;
        } else {
          ASSERT_OK(thread_conn.RollbackTransaction());
        }
        ASSERT_OK(thread_conn.ExecuteFormat("INSERT INTO log (thread) VALUES ($0)", t));
      }
    });
  }
  threads.JoinAll();
  LOG(INFO) << "Finished transfers: " << committed.load();
  ASSERT_GT(committed.load(), 0);
  ASSERT_EQ(
      ASSERT_RESULT(conn.FetchRow<int64_t>("SELECT SUM(balance) FROM accounts")),
      kNumAccounts * kInitialBalance);
  ASSERT_EQ(
      ASSERT_RESULT(conn.FetchRow<int64_t>("SELECT COUNT(*) FROM log")),
      kNumThreads * kNumTransfers);
}

TEST_F(PgSessionWorkersTest, Transfers) {
  TestTransfers();
}

class PgSessionWorkersRpcTest : public PgSessionWorkersTest {
 protected:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_pg_client_use_shared_memory) = false;
    PgSessionWorkersTest::SetUp();
  }
};

TEST_F_EX(PgSessionWorkersTest, TransfersOverRpc, PgSessionWorkersRpcTest) {
  TestTransfers();
}

// More sessions wait for an advisory lock than there are RPC threads. With the session lock each of
// them holds an RPC thread, so the request that releases the lock cannot run.
class PgSessionWorkersAdvisoryLockTest : public PgSessionWorkersTest {
 protected:
  static constexpr int kRpcWorkers = 12;

  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_rpc_workers_limit) = kRpcWorkers;
    PgSessionWorkersTest::SetUp();
  }

  void TestMoreWaitersThanRpcThreads() {
    constexpr int kNumWaiters = kRpcWorkers * 2;
    auto holder = ASSERT_RESULT(Connect());
    std::vector<PGConn> conns;
    std::vector<int> pids;
    for (int i = 0; i != kNumWaiters; ++i) {
      conns.push_back(ASSERT_RESULT(Connect()));
      pids.push_back(ASSERT_RESULT(conns.back().FetchRow<int32_t>("SELECT pg_backend_pid()")));
      // Fills the caches, so that a waiter sends nothing but the lock request.
      ASSERT_OK(conns.back().Fetch("SELECT pg_advisory_lock_shared(2)"));
    }
    ASSERT_OK(holder.Fetch("SELECT pg_advisory_lock(1)"));

    std::atomic<int> locked{0};
    TestThreadHolder threads;
    for (auto& conn : conns) {
      threads.AddThreadFunctor([&conn, &locked] {
        ASSERT_OK(conn.Fetch("SELECT pg_advisory_lock_shared(1)"));
        ++locked;
      });
    }
    ASSERT_OK(WaitFor([&pids] {
      return NumActiveBackends(pids) == kNumWaiters;
    }, 30s * kTimeMultiplier, "Waiters"));
    ASSERT_EQ(locked.load(), 0);

    ASSERT_OK(holder.Fetch("SELECT pg_advisory_unlock(1)"));
    threads.JoinAll();
    ASSERT_EQ(locked.load(), kNumWaiters);
  }

  // Number of backends that execute a statement, from the process titles, because a query could
  // need the threads that are all taken.
  static int NumActiveBackends(const std::vector<int>& pids) {
    int result = 0;
    for (const auto pid : pids) {
      std::ifstream stream(Format("/proc/$0/cmdline", pid));
      std::string title;
      std::getline(stream, title);
      result += title.find("SELECT") != std::string::npos;
    }
    return result;
  }
};

TEST_F_EX(PgSessionWorkersTest, MoreWaitersThanRpcThreads, PgSessionWorkersAdvisoryLockTest) {
  TestMoreWaitersThanRpcThreads();
}

// Scans of the leader and its parallel workers share a session and come by two routes.
TEST_F(PgSessionWorkersTest, ParallelQuery) {
  constexpr int kNumRows = 20000;
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t (k INT, v INT, PRIMARY KEY (k ASC))"));
  ASSERT_OK(conn.ExecuteFormat(
      "INSERT INTO t SELECT i, i FROM generate_series(1, $0) i", kNumRows));
  ASSERT_OK(conn.Execute("ANALYZE t"));
  ASSERT_OK(conn.Execute("SET yb_enable_parallel_append = true"));
  ASSERT_OK(conn.Execute("SET parallel_setup_cost = 0"));
  ASSERT_OK(conn.Execute("SET parallel_tuple_cost = 0"));
  ASSERT_OK(conn.Execute("SET min_parallel_table_scan_size = 0"));
  ASSERT_OK(conn.Execute("SET yb_parallel_range_rows = 1000"));
  ASSERT_OK(conn.Execute("SET debug_parallel_query = on"));
  constexpr auto kQuery = "SELECT SUM(v)::BIGINT FROM t WHERE v % 2 = 0 OR v % 2 = 1";
  const auto plan = AsString(ASSERT_RESULT(
      conn.FetchRows<std::string>(Format("EXPLAIN (COSTS OFF) $0", kQuery))));
  LOG(INFO) << "Plan: " << plan;
  ASSERT_STR_CONTAINS(plan, "Gather");
  for (int i = 0; i != 10; ++i) {
    ASSERT_EQ(
        ASSERT_RESULT(conn.FetchRow<int64_t>(kQuery)),
        static_cast<int64_t>(kNumRows) * (kNumRows + 1) / 2);
  }
}

// The failed INSERT is the only request that says that the transaction needs a DocDB transaction.
// If that was lost with it, the second INSERT would not be part of the transaction.
TEST_F(PgSessionWorkersTest, CommandsOfRequestThatFailsEarly) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t (k INT PRIMARY KEY)"));
  ASSERT_OK(conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(conn.Execute("SAVEPOINT s"));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_fail_write_perform_early) = true;
  const auto status = conn.Execute("INSERT INTO t VALUES (1)");
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_fail_write_perform_early) = false;
  ASSERT_STR_CONTAINS(status.ToString(), "TEST_fail_write_perform_early");
  ASSERT_OK(conn.Execute("ROLLBACK TO SAVEPOINT s"));
  ASSERT_OK(conn.Execute("INSERT INTO t VALUES (2)"));
  auto other = ASSERT_RESULT(Connect());
  ASSERT_EQ(ASSERT_RESULT(other.FetchRow<int64_t>("SELECT COUNT(*) FROM t")), 0);
  ASSERT_OK(conn.CommitTransaction());
  ASSERT_EQ(ASSERT_RESULT(other.FetchRow<int32_t>("SELECT k FROM t")), 2);
}

// Postgres gives up on an INSERT that did not get its turn yet.
class PgSessionWorkersTimeoutTest : public PgSessionWorkersTest {
 protected:
  static constexpr auto kStatementTimeout = 1000ms * kTimeMultiplier;

  // The INSERT gets its turn after its deadline in the tserver.
  static void InsertWithTimeout(PGConn& conn, int k) {
    ASSERT_OK(conn.ExecuteFormat(
        "SET statement_timeout TO '$0ms'", ToMilliseconds(kStatementTimeout)));
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_hold_write_perform_before_turn) = true;
    // In another thread, because the abort of Postgres waits for the turn after the INSERT.
    TestThreadHolder threads;
    threads.AddThreadFunctor([] {
      SleepFor(kStatementTimeout * 2 + FLAGS_pg_client_extra_timeout_ms * 1ms);
      ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_hold_write_perform_before_turn) = false;
    });
    const auto status = conn.ExecuteFormat("INSERT INTO t VALUES ($0)", k);
    threads.JoinAll();
    ASSERT_STR_CONTAINS(status.ToString(), "statement timeout");
  }
};

// The operations of the request do not run, because Postgres has reported an error for them.
TEST_F_EX(PgSessionWorkersTest, OperationsAfterTimeout, PgSessionWorkersTimeoutTest) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t (k INT PRIMARY KEY)"));
  ASSERT_NO_FATALS(InsertWithTimeout(conn, 1));
  // It gets its turn after the INSERT.
  ASSERT_OK(conn.Execute("INSERT INTO t VALUES (2)"));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int32_t>("SELECT k FROM t")), 2);
}

// The commands of the request run, because Postgres does not send them again.
TEST_F_EX(PgSessionWorkersTest, CommandsAfterTimeout, PgSessionWorkersTimeoutTest) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t (k INT PRIMARY KEY)"));
  ASSERT_OK(conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(conn.Execute("SAVEPOINT s"));
  ASSERT_NO_FATALS(InsertWithTimeout(conn, 1));
  ASSERT_OK(conn.Execute("ROLLBACK TO SAVEPOINT s"));
  ASSERT_OK(conn.Execute("INSERT INTO t VALUES (2)"));
  auto other = ASSERT_RESULT(Connect());
  ASSERT_EQ(ASSERT_RESULT(other.FetchRow<int64_t>("SELECT COUNT(*) FROM t")), 0);
  ASSERT_OK(conn.CommitTransaction());
  ASSERT_EQ(ASSERT_RESULT(other.FetchRow<int32_t>("SELECT k FROM t")), 2);
}

// Each single INSERT comes after a request that never arrives, with what Postgres said until then.
class PgSessionWorkersLostRequestTest : public PgSessionWorkersTest {
 protected:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_emulate_op_lost_on_write) = true;
    // How long the session waits for the lost request.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_pg_client_session_expiration_ms) = 10000 * kTimeMultiplier;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_pg_client_heartbeat_interval_ms) = 1500;
    PgSessionWorkersTest::SetUp();
  }
};

TEST_F_EX(PgSessionWorkersTest, LostRequest, PgSessionWorkersLostRequestTest) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t (k INT PRIMARY KEY)"));
  ASSERT_OK(conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(conn.Execute("SAVEPOINT s"));
  ASSERT_STR_CONTAINS(conn.Execute("INSERT INTO t VALUES (1)").ToString(), "was lost");
  // The transaction has failed as a whole, but the connection goes on.
  ASSERT_OK(conn.Execute("ROLLBACK TO SAVEPOINT s"));
  ASSERT_STR_CONTAINS(
      ResultToStatus(conn.FetchRow<int64_t>("SELECT COUNT(*) FROM t")).ToString(), "was lost");
  ASSERT_OK(conn.RollbackTransaction());

  // The next transaction is not affected.
  ASSERT_OK(conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(conn.Execute("INSERT INTO t SELECT i FROM generate_series(1, 10) i"));
  ASSERT_OK(conn.CommitTransaction());
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int64_t>("SELECT COUNT(*) FROM t")), 10);
}

// The leader and its workers read the table with the read point of the query, and the function
// reads the catalog with other read points in all of them. The sum changes when a request reads
// with a read point that it did not name.
class PgSessionWorkersCatalogReadTest : public PgSessionWorkersTest {
 protected:
  void SetUp() override {
    // Catalog reads use the snapshots of Postgres only with object locks.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_object_locking_for_table_locks) = true;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_yb_ddl_transaction_block_enabled) = true;
    PgSessionWorkersTest::SetUp();
  }
};

TEST_F_EX(PgSessionWorkersTest, ParallelQueryWithCatalogReads, PgSessionWorkersCatalogReadTest) {
  constexpr int kNumRows = 4000;
  constexpr int kNumQueries = RegularBuildVsSanitizers(10, 3);
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t (k INT, v INT, PRIMARY KEY (k ASC))"));
  ASSERT_OK(conn.ExecuteFormat(
      "INSERT INTO t SELECT i, 1 FROM generate_series(1, $0) i", kNumRows));
  ASSERT_OK(conn.Execute("ANALYZE t"));
  // Reads the catalog for some of the rows, so that the processes keep reading at the same time.
  ASSERT_OK(conn.Execute(
      "CREATE FUNCTION with_catalog_read(k INT, v INT) RETURNS INT AS $$"
      "BEGIN "
      "  IF k % 100 = 0 THEN PERFORM COUNT(*) FROM pg_class WHERE relname = 't' || k; END IF; "
      "  RETURN v; "
      "END $$ LANGUAGE plpgsql STABLE PARALLEL SAFE"));

  TestThreadHolder threads;
  threads.AddThreadFunctor([this, &stop = threads.stop_flag()] {
    auto writer = ASSERT_RESULT(Connect());
    while (!stop.load()) {
      ASSERT_OK(writer.Execute("UPDATE t SET v = v + 1"));
    }
  });

  ASSERT_OK(conn.Execute("SET yb_enable_parallel_scan_range_sharded = true"));
  ASSERT_OK(conn.Execute("SET yb_test_force_parallel = force"));
  ASSERT_OK(conn.Execute("SET yb_parallel_range_rows = 200"));
  ASSERT_OK(conn.Execute("SET yb_fetch_row_limit = 50"));
  constexpr auto kQuery =
      "SELECT MIN(with_catalog_read(k, v)), MAX(with_catalog_read(k, v)), COUNT(*) FROM t";
  const auto plan = AsString(ASSERT_RESULT(
      conn.FetchRows<std::string>(Format("EXPLAIN (COSTS OFF) $0", kQuery))));
  ASSERT_STR_CONTAINS(plan, "Parallel Seq Scan");
  for (int i = 0; i != kNumQueries; ++i) {
    const auto [min, max, count] =
        ASSERT_RESULT((conn.FetchRow<int32_t, int32_t, int64_t>(kQuery)));
    ASSERT_EQ(count, kNumRows);
    ASSERT_EQ(min, max) << "Rows of two versions of the table";
  }
}

} // namespace yb::pgwrapper
