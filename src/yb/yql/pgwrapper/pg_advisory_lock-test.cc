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

#include <signal.h>
#include "yb/yql/pgwrapper/pg_mini_test_base.h"

#include "yb/tablet/tablet.h"
#include "yb/tablet/tablet_peer.h"
#include "yb/tablet/transaction_coordinator.h"
#include "yb/tserver/ysql_advisory_lock_table.h"
#include "yb/util/backoff_waiter.h"
#include "yb/util/countdown_latch.h"
#include "yb/util/sync_point.h"
#include "yb/util/test_thread_holder.h"
#include "yb/yql/pgwrapper/pg_test_utils.h"

DECLARE_bool(enable_load_balancing);
DECLARE_bool(enable_wait_queues);
DECLARE_bool(ysql_yb_enable_advisory_locks);
DECLARE_bool(yb_enable_read_committed_isolation);
DECLARE_uint32(num_advisory_locks_tablets);
DECLARE_uint64(pg_client_session_expiration_ms);
DECLARE_uint64(pg_client_heartbeat_interval_ms);
DECLARE_string(ysql_pg_conf_csv);
DECLARE_uint64(refresh_waiter_timeout_ms);
DECLARE_int32(pg_client_extra_timeout_ms);
DECLARE_bool(TEST_simulate_failing_pg_session_txn_heartbeats);
DECLARE_bool(transaction_disable_heartbeat_in_tests);
DECLARE_uint64(transaction_heartbeat_usec);
DECLARE_double(transaction_max_missed_heartbeat_periods);

namespace yb::pgwrapper {

namespace {

// The backend FATALs when its session level txn was aborted. The client sees either the FATAL or
// just the connection getting closed.
bool IsSessionTerminatedError(const Status& status) {
  const auto message = status.ToString();
  return message.find("session level transaction") != std::string::npos ||
         message.find("server closed the connection unexpectedly") != std::string::npos;
}

} // namespace

const std::string session_level_locks[] = {
  "select pg_advisory_lock(1)",
  "select pg_advisory_unlock(1)",
  "select pg_advisory_lock_shared(1)",
  "select pg_advisory_unlock_shared(1)",
  "select pg_advisory_lock(1, 1)",
  "select pg_advisory_unlock(1, 1)",
  "select pg_advisory_lock_shared(1, 1)",
  "select pg_advisory_unlock_shared(1, 1)",
  "select pg_try_advisory_lock(1)",
  "select pg_try_advisory_lock(1, 1)",
  "select pg_try_advisory_lock_shared(1)",
  "select pg_try_advisory_lock_shared(1, 1)",
  "select pg_advisory_unlock_all()",
};

const std::string xact_level_locks[] = {
  "select pg_advisory_xact_lock(1)",
  "select pg_advisory_xact_lock_shared(1)",
  "select pg_advisory_xact_lock(1, 1)",
  "select pg_advisory_xact_lock_shared(1, 1)",
  "select pg_try_advisory_xact_lock(1)",
  "select pg_try_advisory_xact_lock(1, 1)",
  "select pg_try_advisory_xact_lock_shared(1)",
  "select pg_try_advisory_xact_lock_shared(1, 1)",
};

class PgAdvisoryLockTestBase : public PgMiniTestBase {
 protected:
  void CheckStmtNotFullyImplemented(const std::string& stmt) {
    auto conn = ASSERT_RESULT(Connect());
    auto status = conn.Execute(stmt);
    ASSERT_NOK(status);
    ASSERT_STR_CONTAINS(status.message().ToBuffer(),
                        "session-level advisory locks are not yet implemented");
  }

  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_yb_enable_read_committed_isolation) = true;
    PgMiniTestBase::SetUp();
  }

  static constexpr int kExpiredSessionCleanupMs = 3000;
};

class PgAdvisoryLockTest : public PgAdvisoryLockTestBase {
 protected:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_wait_queues) = true;
    // A transaction's involved tablets are soft state at its status tablet, refreshed only by the
    // client's periodic heartbeat. While the load balancer moves a status tablet leader, the new
    // leader reports the transaction with no involved tablets, and pg_locks drops such transactions
    // altogether, hiding a live waiter. These tests assert on exact pg_locks contents, so keep the
    // cluster topology stable.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_load_balancing) = false;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_num_advisory_locks_tablets) = GetNumAdvisoryLockTablets();
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_pg_client_heartbeat_interval_ms) =
        GetExpiredSessionCleanupMs() / 2;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_pg_client_session_expiration_ms) =
        GetExpiredSessionCleanupMs();
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_pg_conf_csv) = MaxQueryLayerRetriesConf(5);
    PgAdvisoryLockTestBase::SetUp();
    // pg_locks also lists object locks, and can report a DDL's global locks as not granted until
    // the DDL transaction ends. Keep the LISTEN/NOTIFY bootstrap DDL out of these tests' exact
    // pg_locks counts.
    ASSERT_OK(WaitForListenNotifyBootstrap());
  }

  virtual uint32_t GetNumAdvisoryLockTablets() {
    return 1;
  }

  // Session expiration / heartbeat interval to configure. Tests that exercise expired-session
  // cleanup use the short default; tests that do not should return a larger value so that a
  // transient reactor stall under load cannot expire a live session (whose next statement would
  // then fail with an unknown session error).
  virtual int GetExpiredSessionCleanupMs() {
    return kExpiredSessionCleanupMs;
  }
};


TEST_F(PgAdvisoryLockTest, TwoSessionsWithDependencies) {
  auto conn1 = ASSERT_RESULT(Connect());
  auto conn2 = ASSERT_RESULT(Connect());

  // Verify session-level locks.
  ASSERT_OK(conn1.Execute("CREATE TABLE test_table (id INT PRIMARY KEY, value INT);"));
  ASSERT_OK(conn1.Execute("INSERT INTO test_table (id, value) VALUES (0, 0);"));
  ASSERT_OK(conn1.Fetch("SELECT pg_advisory_lock(10);"));
  ASSERT_OK(conn1.Execute("UPDATE test_table SET value = value + 1 WHERE id = 0;"));
  std::future<Status> conn2_session_lock_future = std::async(std::launch::async, [&]() -> Status {
    RETURN_NOT_OK(conn2.Fetch("SELECT pg_advisory_lock(10);"));
    return Status::OK();
  });
  // conn2 attempt to acquire session-level lock on the same key should block.
  ASSERT_EQ(conn2_session_lock_future.wait_for(
      std::chrono::seconds(1)), std::future_status::timeout);
  ASSERT_TRUE(ASSERT_RESULT(conn1.FetchRow<bool>("SELECT pg_advisory_unlock(10);")));
  // Unlocking the conn1 session-level lock should allow conn2 session-level lock to proceed.
  ASSERT_OK(conn2_session_lock_future.get());
  ASSERT_OK(conn2.Execute("UPDATE test_table SET value = value + 1 WHERE id = 0;"));
  auto result =
      ASSERT_RESULT(conn2.FetchRow<int32_t>("SELECT value FROM test_table WHERE id = 0;"));
  ASSERT_EQ(result, 2);
  ASSERT_TRUE(ASSERT_RESULT(conn2.FetchRow<bool>("SELECT pg_advisory_unlock(10);")));

  // Verify transaction-level locks.
  ASSERT_OK(conn1.Execute("BEGIN;"));
  ASSERT_OK(conn1.Fetch("SELECT pg_advisory_xact_lock(10);"));
  ASSERT_OK(conn1.Execute("UPDATE test_table SET value = value + 1 WHERE id = 0;"));
  std::future<Status> conn2_txn_lock_future = std::async(std::launch::async, [&]() -> Status {
    RETURN_NOT_OK(conn2.Execute("BEGIN;"));
    RETURN_NOT_OK(conn2.Fetch("SELECT pg_advisory_xact_lock(10);"));
    return Status::OK();
  });
  // conn2 attempt to acquire xact lock on the same key should block.
  ASSERT_EQ(conn2_txn_lock_future.wait_for(
      std::chrono::seconds(1)), std::future_status::timeout);
  ASSERT_OK(conn1.Execute("COMMIT;"));
  // Unlocking the conn1 xact lock should allow conn2 xact lock to proceed.
  ASSERT_OK(conn2_txn_lock_future.get());
  ASSERT_OK(conn2.Execute("UPDATE test_table SET value = value + 1 WHERE id = 0;"));
  ASSERT_OK(conn2.Execute("COMMIT;"));
  result =
      ASSERT_RESULT(conn2.FetchRow<int32_t>("SELECT value FROM test_table WHERE id = 0;"));
  ASSERT_EQ(result, 4);
}

TEST_F(PgAdvisoryLockTest, AcquireXactLocksInDifferentDBs) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE DATABASE db1"));
  ASSERT_OK(conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(conn.Fetch("select pg_advisory_xact_lock(1)"));
  auto conn2 = ASSERT_RESULT(ConnectToDB("db1"));
  ASSERT_OK(conn2.Fetch("select pg_advisory_xact_lock(1)"));
  ASSERT_OK(conn.CommitTransaction());
}

TEST_F(PgAdvisoryLockTest, SessionAdvisoryLockAndUnlock) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Fetch("select pg_advisory_lock(10)"));
  ASSERT_OK(conn.Fetch("select pg_advisory_lock(10)"));
  ASSERT_FALSE(ASSERT_RESULT(conn.FetchRow<bool>("select pg_advisory_unlock_shared(10)")));

  ASSERT_OK(conn.Fetch("select pg_advisory_lock_shared(10)"));
  ASSERT_OK(conn.Fetch("select pg_advisory_unlock_shared(10)"));

  ASSERT_FALSE(ASSERT_RESULT(conn.FetchRow<bool>("select pg_advisory_unlock_shared(10)")));

  ASSERT_OK(conn.Fetch("select pg_advisory_unlock(10)"));
  ASSERT_OK(conn.Fetch("select pg_advisory_unlock(10)"));

  ASSERT_FALSE(ASSERT_RESULT(conn.FetchRow<bool>("select pg_advisory_unlock(10)")));
}

// Aborting the session level txn in the background releases the session's advisory locks, so the
// session must not be allowed to continue.
TEST_F(PgAdvisoryLockTest, SessionTerminatedOnSessionTxnAbort) {
  auto conn1 = ASSERT_RESULT(Connect());
  auto conn2 = ASSERT_RESULT(Connect());
  ASSERT_OK(conn1.Execute("CREATE TABLE foo (k INT PRIMARY KEY)"));
  ASSERT_OK(conn1.Fetch("select pg_advisory_lock(10)"));

  ASSERT_OK(conn2.Execute("SET yb_locks_min_txn_age='0ms'"));
  std::string session_txn_id;
  ASSERT_OK(WaitFor([&]() -> Result<bool> {
    auto rows = VERIFY_RESULT(conn2.FetchRows<std::string>(
        "SELECT ybdetails->>'transactionid' FROM pg_locks WHERE locktype = 'advisory'"));
    if (rows.empty()) {
      return false;
    }
    session_txn_id = rows.front();
    return true;
  }, 10s * kTimeMultiplier, "Wait for the session advisory lock to show up in pg_locks"));
  ASSERT_TRUE(ASSERT_RESULT(conn2.FetchRow<bool>(
      Format("SELECT yb_cancel_transaction('$0')", session_txn_id))));

  // The session's requests start failing once the session txn's heartbeat learns about the abort.
  // Use a statement that reaches the tserver.
  Status status;
  int k = 0;
  ASSERT_OK(WaitFor([&] {
    status = conn1.ExecuteFormat("INSERT INTO foo VALUES ($0)", ++k);
    return !status.ok();
  }, 10s * kTimeMultiplier, "Wait for the session to be terminated"));
  ASSERT_TRUE(IsSessionTerminatedError(status)) << status;
  ASSERT_NOK(conn1.Execute("SELECT 1"));

  ASSERT_TRUE(ASSERT_RESULT(conn2.FetchRow<bool>("select pg_try_advisory_lock(10)")));
}

// Heartbeat errors other than the txn being expired are retried, e.g. while the status tablet is
// unreachable, during which the coordinator expires the txn and releases its advisory locks. The
// session must be terminated before that.
TEST_F(PgAdvisoryLockTest, SessionTerminatedOnSessionTxnHeartbeatFailures) {
  auto conn1 = ASSERT_RESULT(Connect());
  auto conn2 = ASSERT_RESULT(Connect());
  ASSERT_OK(conn1.Execute("CREATE TABLE foo (k INT PRIMARY KEY)"));
  ASSERT_OK(conn1.Fetch("select pg_advisory_lock(10)"));

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_simulate_failing_pg_session_txn_heartbeats) = true;
  // The last successful heartbeat was sent before this.
  const auto start = CoarseMonoClock::now();
  const auto txn_timeout = tablet::GetTransactionTimeout();
  Status status;
  int k = 0;
  ASSERT_OK(WaitFor([&] {
    status = conn1.ExecuteFormat("INSERT INTO foo VALUES ($0)", ++k);
    return !status.ok();
  }, 2 * txn_timeout, "Wait for the session to be terminated", 50ms /* initial_delay */,
  1 /* delay_multiplier */));
  ASSERT_LT(CoarseMonoClock::now() - start, txn_timeout);
  ASSERT_TRUE(IsSessionTerminatedError(status)) << status;

  // Let conn2's session level txn heartbeat. conn1's locks are released by its session cleanup.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_simulate_failing_pg_session_txn_heartbeats) = false;
  ASSERT_OK(WaitFor([&]() -> Result<bool> {
    return conn2.FetchRow<bool>("select pg_try_advisory_lock(10)");
  }, 10s * kTimeMultiplier, "Wait for conn1's advisory lock to be released"));
}

TEST_F(PgAdvisoryLockTest, CleanupSessionAdvisoryLock) {
  {
    auto conn = ASSERT_RESULT(Connect());
    ASSERT_OK(conn.Fetch("select pg_advisory_lock(10)"));
  }
  SleepFor(2 * kExpiredSessionCleanupMs * 1ms * kTimeMultiplier);
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Fetch("select pg_advisory_lock(10)"));
  ASSERT_OK(conn.Fetch("select pg_advisory_unlock(10)"));

  ASSERT_FALSE(ASSERT_RESULT(conn.FetchRow<bool>("select pg_advisory_unlock(10)")));
}

// A session's advisory locks are held by its session-level transaction. Once the transaction
// coordinator expires that transaction the locks are gone, so the session must end too.
TEST_F(PgAdvisoryLockTest, SessionEndsWhenSessionTxnExpires) {
  auto conn = ASSERT_RESULT(Connect());
  const auto backend_pid = ASSERT_RESULT(conn.FetchRow<int32_t>("SELECT pg_backend_pid()"));
  ASSERT_OK(conn.Fetch("SELECT pg_advisory_lock(10)"));

  // Stop heartbeats long enough for the transaction coordinator to expire the session-level
  // transaction, as in a network partition. The tserver learns of it from its next heartbeat.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_transaction_max_missed_heartbeat_periods) = 4;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_transaction_disable_heartbeat_in_tests) = true;
  SleepFor(FLAGS_transaction_heartbeat_usec * 1us * 10);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_transaction_disable_heartbeat_in_tests) = false;

  // The backend is idle, so it exits only because the tserver terminates it.
  ASSERT_OK(WaitFor([backend_pid]() -> Result<bool> {
    return kill(backend_pid, 0) != 0 && errno == ESRCH;
  }, 30s * kTimeMultiplier, "Wait for the backend to exit"));
  ASSERT_NOK(conn.Fetch("SELECT 1"));

  auto conn2 = ASSERT_RESULT(Connect());
  ASSERT_TRUE(ASSERT_RESULT(conn2.FetchRow<bool>("SELECT pg_try_advisory_lock(10)")));
}

// Verify that session-level and transaction-level advisory locks within the same session
// coexist without conflicts.
TEST_F(PgAdvisoryLockTest, VerifyNoConflictBetweenSessionAndTransactionLocks) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Fetch("select pg_advisory_lock(10)"));
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Fetch("select pg_advisory_xact_lock(10)"));
  ASSERT_OK(conn.Fetch("select pg_advisory_lock(10)"));
  ASSERT_TRUE(ASSERT_RESULT(conn.FetchRow<bool>("select pg_advisory_unlock(10)")));
  ASSERT_OK(conn.Execute("COMMIT"));
  ASSERT_TRUE(ASSERT_RESULT(conn.FetchRow<bool>("select pg_advisory_unlock(10)")));
  ASSERT_FALSE(ASSERT_RESULT(conn.FetchRow<bool>("select pg_advisory_unlock(10)")));
}

TEST_F(PgAdvisoryLockTest, SessionAdvisoryLocksDeadlock) {
  std::atomic<bool> deadlock_detected{false};
  CountDownLatch num_selects(2);

  TestThreadHolder thread_holder;
  thread_holder.AddThreadFunctor([&] {
    auto conn = ASSERT_RESULT(Connect());
    ASSERT_OK(conn.Fetch("select pg_advisory_lock(10)"));
    num_selects.CountDown();
    ASSERT_TRUE(num_selects.WaitFor(5s * kTimeMultiplier));
    if (!conn.Fetch("select pg_advisory_lock(11)").ok()) {
      LOG(INFO) << "Connection 1 deadlocked";
      deadlock_detected = true;
    }
  });

  thread_holder.AddThreadFunctor([&] {
    auto conn = ASSERT_RESULT(Connect());
    ASSERT_OK(conn.Fetch("select pg_advisory_lock(11)"));
    num_selects.CountDown();
    ASSERT_TRUE(num_selects.WaitFor(5s * kTimeMultiplier));
    if (!conn.Fetch("select pg_advisory_lock(10)").ok()) {
      LOG(INFO) << "Connection 2 deadlocked";
      deadlock_detected = true;
    }
  });
  thread_holder.JoinAll();
  SleepFor(2 * kExpiredSessionCleanupMs * 1ms * kTimeMultiplier);
  ASSERT_TRUE(deadlock_detected);
}

TEST_F(PgAdvisoryLockTest, SessionAdvisoryLockReleaseUnlocksWaiters) {
  auto conn1 = ASSERT_RESULT(Connect());
  ASSERT_OK(conn1.Fetch("select pg_advisory_lock(10)"));

  auto conn2 = ASSERT_RESULT(Connect());
  auto status_future = std::async(std::launch::async, [&]() -> Status {
    RETURN_NOT_OK(conn2.Fetch("select pg_advisory_lock(10)"));
    return Status::OK();
  });

  ASSERT_OK(conn1.Fetch("select pg_advisory_unlock(10)"));
  ASSERT_OK(status_future.get());
}

TEST_F(PgAdvisoryLockTest, SessionLockDeadlockWithRowLocks) {
  auto conn1 = ASSERT_RESULT(Connect());
  ASSERT_OK(conn1.Execute("CREATE TABLE foo (k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(conn1.Execute("INSERT INTO foo SELECT generate_series(0, 11), 0"));

  ASSERT_OK(conn1.Fetch("select pg_advisory_lock(10)"));
  // The deadlock detector aborts the regular transaction with the latest start time in the cycle,
  // so begin conn1's transaction before conn2's to make conn2 the victim.
  ASSERT_OK(conn1.StartTransaction(IsolationLevel::READ_COMMITTED));
  ASSERT_OK(conn1.Execute("UPDATE foo SET v=v+1 WHERE k=2"));

  auto conn2 = ASSERT_RESULT(Connect());
  ASSERT_OK(conn2.StartTransaction(IsolationLevel::READ_COMMITTED));
  ASSERT_OK(conn2.Execute("UPDATE foo SET v=v+1 WHERE k=1"));
  const auto conn2_txn_id =
      ASSERT_RESULT(conn2.FetchRow<std::string>("SELECT yb_get_current_transaction()::text"));

  // The coordinator learns a transaction's start time from its heartbeats and treats it as oldest
  // until then. pg_locks lists a transaction only once its coordinator knows the start time.
  // Wait before conn2 blocks, so a timeout cannot leave conn2's request waiting forever.
  auto conn3 = ASSERT_RESULT(Connect());
  ASSERT_OK(conn3.Execute("SET yb_locks_min_txn_age='0ms'"));
  Status last_error;
  const auto wait_status = WaitFor([&]() -> Result<bool> {
    auto count = conn3.FetchRow<int64_t>(Format(
        "SELECT COUNT(*) FROM pg_locks WHERE ybdetails->>'transactionid' = '$0'", conn2_txn_id));
    if (!count.ok()) {
      // Keep polling past a transient pg_locks error, but report it if the wait times out.
      last_error = count.status();
      return false;
    }
    return *count > 0;
  }, 10s * kTimeMultiplier, "conn2's transaction start time known to its coordinator");
  ASSERT_TRUE(wait_status.ok()) << wait_status << ", last pg_locks error: " << last_error;

  auto status_future = std::async(std::launch::async, [&]() -> Status {
    RETURN_NOT_OK(conn2.Fetch("select pg_advisory_lock(10)"));
    return Status::OK();
  });
  // Introduce a deadlock with session lock and row lock. conn1's UPDATE is not the first statement
  // of its transaction, so it cannot be retried. Neither can conn2's advisory lock request.
  ASSERT_OK(conn1.Execute("UPDATE foo SET v=v+1 where k=1"));
  ASSERT_TRUE(status_future.wait_for(2s * kTimeMultiplier) == std::future_status::ready);
  ASSERT_NOK(status_future.get());
  ASSERT_OK(conn2.RollbackTransaction());
  ASSERT_OK(conn1.CommitTransaction());
}

TEST_F(PgAdvisoryLockTest, YB_DISABLE_TEST_IN_TSAN(PgLocksSanityTest)) {
  constexpr int kMinTxnAgeMs = 0;
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE foo (k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(conn.Execute("INSERT INTO foo SELECT generate_series(0, 11), 0"));

  ASSERT_OK(conn.Fetch("select pg_advisory_lock(10)"));
  ASSERT_OK(conn.StartTransaction(IsolationLevel::READ_COMMITTED));
  ASSERT_OK(conn.Execute("UPDATE foo SET v=v+1 where k=1"));

  // Ensure that the active locks are visible in pg_locks.
  ASSERT_OK(conn.ExecuteFormat("SET yb_locks_min_txn_age='$0ms'", kMinTxnAgeMs));
  SleepFor(MonoDelta::FromSeconds(1 * kTimeMultiplier));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int64>(
      "SELECT COUNT(DISTINCT(ybdetails->>'transactionid')) FROM pg_locks")), 2);
  ASSERT_OK(conn.CommitTransaction());
  ASSERT_OK(conn.Fetch("select pg_advisory_unlock(10)"));
}

// The deprecated GUC must not skip YB advisory locks.
TEST_F(PgAdvisoryLockTest,
       YB_DISABLE_TEST_IN_TSAN(DeprecatedSilenceGucStillAcquiresYbAdvisoryLocks)) {
  constexpr int kMinTxnAgeMs = 0;
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("SET yb_silence_advisory_locks_not_supported_error = on"));
  ASSERT_OK(conn.Execute("CREATE TABLE foo (k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(conn.Execute("INSERT INTO foo SELECT generate_series(0, 11), 0"));

  ASSERT_OK(conn.Fetch("select pg_advisory_lock(10)"));
  ASSERT_OK(conn.StartTransaction(IsolationLevel::READ_COMMITTED));
  ASSERT_OK(conn.Execute("UPDATE foo SET v=v+1 where k=1"));

  ASSERT_OK(conn.ExecuteFormat("SET yb_locks_min_txn_age='$0ms'", kMinTxnAgeMs));
  SleepFor(MonoDelta::FromSeconds(1 * kTimeMultiplier));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int64>(
      "SELECT COUNT(DISTINCT(ybdetails->>'transactionid')) FROM pg_locks")),
      2);
  ASSERT_OK(conn.CommitTransaction());
  ASSERT_OK(conn.Fetch("select pg_advisory_unlock(10)"));
}

TEST_F(PgAdvisoryLockTest, YB_DISABLE_TEST_IN_TSAN(PgLocksWithWaiters)) {
  constexpr int kMinTxnAgeMs = 0;
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.ExecuteFormat("SET yb_locks_min_txn_age='$0ms'", kMinTxnAgeMs));

  auto conn1 = ASSERT_RESULT(Connect());
  ASSERT_OK(conn1.Fetch("select pg_advisory_lock(10)"));

  auto conn2 = ASSERT_RESULT(Connect());
  SyncPoint::GetInstance()->LoadDependency({
      {"WaitQueue::Impl::SetupWaiterUnlocked:1", "PgLocksWithWaiters"}});
  SyncPoint::GetInstance()->ClearTrace();
  SyncPoint::GetInstance()->EnableProcessing();
  auto status_future = std::async(std::launch::async, [&]() -> Status {
    RETURN_NOT_OK(conn2.Fetch("select pg_advisory_lock(10)"));
    return Status::OK();
  });

  TEST_SYNC_POINT("PgLocksWithWaiters");
  SleepFor(MonoDelta::FromSeconds(1 * kTimeMultiplier));
  // Session advisory lock waiting on session lock.
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int64>(
      "SELECT COUNT(DISTINCT(ybdetails->>'transactionid')) FROM pg_locks WHERE NOT GRANTED")), 1);

  ASSERT_OK(conn1.Fetch("select pg_advisory_unlock(10)"));
  ASSERT_OK(status_future.get());

  SyncPoint::GetInstance()->DisableProcessing();
  SyncPoint::GetInstance()->ClearTrace();
  SyncPoint::GetInstance()->EnableProcessing();
  status_future = std::async(std::launch::async, [&]() -> Status {
    RETURN_NOT_OK(conn1.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
    RETURN_NOT_OK(conn1.Fetch("select pg_advisory_xact_lock(10)"));
    return Status::OK();
  });
  TEST_SYNC_POINT("PgLocksWithWaiters");
  SleepFor(MonoDelta::FromSeconds(1 * kTimeMultiplier));
  // Transaction advisory lock waiting on session lock.
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int64>(
      "SELECT COUNT(DISTINCT(ybdetails->>'transactionid')) FROM pg_locks WHERE NOT GRANTED")), 1);

  ASSERT_OK(conn2.Fetch("select pg_advisory_unlock(10)"));
  ASSERT_OK(status_future.get());

  SyncPoint::GetInstance()->DisableProcessing();
  SyncPoint::GetInstance()->ClearTrace();
  SyncPoint::GetInstance()->EnableProcessing();
  status_future = std::async(std::launch::async, [&]() -> Status {
    RETURN_NOT_OK(conn2.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
    RETURN_NOT_OK(conn2.Fetch("select pg_advisory_xact_lock(10)"));
    return Status::OK();
  });
  TEST_SYNC_POINT("PgLocksWithWaiters");
  SleepFor(MonoDelta::FromSeconds(1 * kTimeMultiplier));
  // Transaction advisory lock waiting on transaction advisory lock.
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int64>(
      "SELECT COUNT(DISTINCT(ybdetails->>'transactionid')) FROM pg_locks WHERE NOT GRANTED")), 1);
  ASSERT_OK(conn1.CommitTransaction());
  ASSERT_OK(status_future.get());
  ASSERT_OK(conn2.CommitTransaction());
}

TEST_F(PgAdvisoryLockTest, VerifyLockTimeout) {
  constexpr int kLockTimeoutDurationMs = 3000;
  constexpr int kExtraTimeoutMs = 1000;

  auto conn1 = ASSERT_RESULT(Connect());
  auto conn2 = ASSERT_RESULT(Connect());

  ASSERT_OK(conn1.Fetch("SELECT pg_advisory_lock(10);"));

  ASSERT_OK(conn2.ExecuteFormat("SET lock_timeout='$0ms';", kLockTimeoutDurationMs));
  std::future<Status> conn2_session_lock_future = std::async(std::launch::async, [&]() -> Status {
    RETURN_NOT_OK(conn2.Fetch("SELECT pg_advisory_lock(10);"));
    return Status::OK();
  });

  // Wait briefly to confirm that conn2 is actually blocking on the lock.
  ASSERT_EQ(conn2_session_lock_future.wait_for(
      std::chrono::seconds(1)), std::future_status::timeout);

  auto expected_timeout_ms =
      kLockTimeoutDurationMs + FLAGS_pg_client_extra_timeout_ms + kExtraTimeoutMs;
  ASSERT_EQ(conn2_session_lock_future.wait_for(
      std::chrono::milliseconds(expected_timeout_ms * kTimeMultiplier)), std::future_status::ready);

  // Verify the lock attempt fails with advisory lock timeout error.
  Status result = conn2_session_lock_future.get();
  ASSERT_NOK(result);
  // Most build types return "Timed out" while Mac returns "timed out". Ignore the 'T'.
  ASSERT_STR_CONTAINS(result.ToString(), "imed out waiting for Acquire Advisory Lock");
}

TEST_F(PgAdvisoryLockTest, ToggleAdvisoryLockFlag) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Fetch("SELECT pg_advisory_lock(10);"));

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_yb_enable_advisory_locks) = false;
  // Verify that lock attempts fail with advisory lock disabled error.
  auto s = conn.Fetch("SELECT pg_advisory_lock(10);");
  ASSERT_NOK(s);
  ASSERT_STR_CONTAINS(s.status().message().ToBuffer(), "ERROR:  advisory locks are disabled");
  // Unlock should succeed, this because it ensures that any acquired advisory locks can
  // still be released even if user disables the ysql_yb_enable_advisory_locks flag at runtime
  ASSERT_TRUE(ASSERT_RESULT(conn.FetchRow<bool>("SELECT pg_advisory_unlock(10);")));
  // Verify that unlock attempt return false because the lock is already released.
  ASSERT_FALSE(ASSERT_RESULT(conn.FetchRow<bool>("SELECT pg_advisory_unlock(10);")));
}

class PgAdvisoryLockTestMultipleTablets : public PgAdvisoryLockTest {
 protected:
  uint32_t GetNumAdvisoryLockTablets() override {
    return 3;
  }

  // This test does not exercise expired-session cleanup, so use a generous expiration to avoid
  // spurious "unknown session" heartbeat failures under CPU oversubscription.
  int GetExpiredSessionCleanupMs() override {
    return 60000;
  }
};

TEST_F_EX(PgAdvisoryLockTest, LocksHashedOnAllCols, PgAdvisoryLockTestMultipleTablets) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Fetch("select pg_advisory_lock(0)"));

  auto advisory_table_id =
      ASSERT_RESULT(GetTableIDFromTableName(std::string(tserver::kPgAdvisoryLocksTableName)));
  auto peers = ListTableActiveTabletLeadersPeers(cluster_.get(), advisory_table_id);
  ASSERT_EQ(peers.size(), 3);
  size_t peers_with_intents = 0;
  for (auto peer : peers) {
    auto tablet = ASSERT_RESULT(peer->shared_tablet());
    if (ASSERT_RESULT(tablet->TEST_CountDBRecords(docdb::StorageDbType::kIntents)) > 0) {
      peers_with_intents++;
    }
  }
  ASSERT_EQ(peers_with_intents, 1);

  for (size_t i = 1; i <= 10; ++i) {
    ASSERT_OK(conn.FetchFormat("select pg_advisory_lock($0)", i));
  }
  for (auto peer : peers) {
    auto tablet = ASSERT_RESULT(peer->shared_tablet());
    ASSERT_GT(ASSERT_RESULT(tablet->TEST_CountDBRecords(docdb::StorageDbType::kIntents)), 0);
  }

  auto conn2 = ASSERT_RESULT(Connect());
  auto status_future = std::async(std::launch::async, [&]() -> Status {
    RETURN_NOT_OK(conn2.Fetch("select pg_advisory_lock(1)"));
    return Status::OK();
  });
  ASSERT_EQ(status_future.wait_for(
      std::chrono::seconds(2 * kTimeMultiplier)), std::future_status::timeout);

  ASSERT_OK(conn.Fetch("select pg_advisory_unlock_all()"));
  ASSERT_EQ(status_future.wait_for(
      std::chrono::seconds(1 * kTimeMultiplier)), std::future_status::ready);
  ASSERT_OK(status_future.get());
}

} // namespace yb::pgwrapper
