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

// Transaction-site cases that need a non-default tserver/master gflag. Each fixture sets its flags
// in-process before the MiniCluster starts; the postmaster inherits them.

#include <chrono>
#include <set>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "yb/common/ddl_mode-test-util.h"

#include "yb/util/backoff_waiter.h"
#include "yb/util/monotime.h"
#include "yb/util/test_macros.h"

#include "yb/yql/pgwrapper/libpq_utils.h"
#include "yb/yql/pgwrapper/pg_mini_test_base.h"
#include "yb/yql/pgwrapper/pg_txn_site_test_util.h"

using namespace std::literals;

DECLARE_bool(yb_enable_read_committed_isolation);
DECLARE_bool(ysql_yb_enable_advisory_locks);
DECLARE_bool(ysql_yb_enable_listen_notify);
DECLARE_bool(skip_prefix_locks);
DECLARE_bool(ysql_non_txn_copy);
DECLARE_bool(ysql_suppress_unsupported_error);
DECLARE_int32(ysql_client_read_write_timeout_ms);
DECLARE_int32(ysql_output_buffer_size);
DECLARE_uint64(force_single_shard_waiter_retry_ms);
DECLARE_uint64(rpc_max_message_size);
DECLARE_double(max_buffer_size_to_rpc_limit_ratio);
DECLARE_string(ysql_sequence_cache_method);

namespace yb::pgwrapper {

using txn_site::ExecuteAsync;
using txn_site::IsBlocked;
using txn_site::SqlState;

class PgTxnSiteFlagsTest : public PgMiniTestBase {
 protected:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_yb_enable_read_committed_isolation) = true;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_yb_enable_advisory_locks) = true;
    ToggleDDLMode(/* use_legacy = */ false);
    SetFlags();
    PgMiniTestBase::SetUp();
  }

  size_t NumTabletServers() override { return 1; }

  virtual void SetFlags() {}

  Result<PGConn> ConnectWithTimeout() {
    auto conn = VERIFY_RESULT(Connect());
    RETURN_NOT_OK(conn.Execute("SET statement_timeout = '60s'"));
    return conn;
  }
};

// --- ysql_client_read_write_timeout_ms short ------------------------------------------------

class PgTxnSiteShortRpcTimeoutTest : public PgTxnSiteFlagsTest {
 protected:
  static constexpr int kRpcTimeoutMs = 4000;
  void SetFlags() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_client_read_write_timeout_ms) = kRpcTimeoutMs;
  }
};

// known-failure: category=new issue=new family=L (locks)
// case: id=L-21-6 kind=22 other=P5 timing=T3 level=RC config=ysql_client_read_write_timeout_ms
// With lock_timeout = 0 a table-lock wait must last until the holder ends, as in PostgreSQL,
// even past the RPC timeout.
TEST_F(PgTxnSiteShortRpcTimeoutTest, YB_DISABLE_TEST(L_21_6_TableLockWaitPastRpcTimeout)) {
  auto holder = ASSERT_RESULT(ConnectWithTimeout());
  auto waiter = ASSERT_RESULT(ConnectWithTimeout());
  ASSERT_OK(holder.Execute("CREATE TABLE lt (k INT PRIMARY KEY)"));
  ASSERT_OK(holder.Execute("BEGIN"));
  ASSERT_OK(holder.Execute("LOCK TABLE lt IN ACCESS EXCLUSIVE MODE"));
  ASSERT_OK(waiter.Execute("SET lock_timeout = 0"));
  ASSERT_OK(waiter.Execute("BEGIN"));
  auto fut = ExecuteAsync(waiter, "LOCK TABLE lt IN ACCESS EXCLUSIVE MODE");
  const bool still_waiting = IsBlocked(fut, std::chrono::milliseconds(2 * kRpcTimeoutMs));
  ASSERT_OK(holder.Execute("COMMIT"));
  auto s = fut.get();
  LOG(INFO) << "L-21-6 waiter: still_waiting=" << still_waiting << " " << s;
  // TODO(new): the LOCK_TIMEOUT armed at the RPC timeout minus slack ends the wait with 55P03.
  ASSERT_TRUE(still_waiting) << "wait ended early: " << s;
  ASSERT_OK(s);
  ASSERT_OK(waiter.Execute("COMMIT"));
}

// known-failure: category=new issue=new family=L (locks)
// case: id=L-26-6 kind=22 other=P5 timing=T3 level=RC config=ysql_client_read_write_timeout_ms
// With lock_timeout = 0 an advisory-lock wait must last until the holder ends, as in PostgreSQL.
TEST_F(PgTxnSiteShortRpcTimeoutTest, YB_DISABLE_TEST(L_26_6_AdvisoryLockWaitPastRpcTimeout)) {
  auto holder = ASSERT_RESULT(ConnectWithTimeout());
  auto waiter = ASSERT_RESULT(ConnectWithTimeout());
  ASSERT_RESULT(holder.Fetch("SELECT pg_advisory_lock(1)"));
  ASSERT_OK(waiter.Execute("SET lock_timeout = 0"));
  auto fut = ExecuteAsync(waiter, "SELECT pg_advisory_lock(1)");
  const bool still_waiting = IsBlocked(fut, std::chrono::milliseconds(2 * kRpcTimeoutMs));
  ASSERT_TRUE(ASSERT_RESULT(holder.FetchRow<bool>("SELECT pg_advisory_unlock(1)")));
  auto s = fut.get();
  LOG(INFO) << "L-26-6 waiter: still_waiting=" << still_waiting << " " << s;
  // TODO(new): the advisory-lock RPC keeps the default RPC timeout with lock_timeout = 0.
  ASSERT_TRUE(still_waiting) << "wait ended early: " << s;
  ASSERT_OK(s);
}

// --- skip_prefix_locks ----------------------------------------------------------------------

class PgTxnSitePrefixLocksTest : public PgTxnSiteFlagsTest {
 protected:
  void SetFlags() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_skip_prefix_locks) = skip_prefix_locks_;
  }

  void Prepare(PGConn& conn) {
    ASSERT_OK(conn.Execute("CREATE TABLE t (h INT, r INT, v INT, PRIMARY KEY (h ASC, r ASC))"));
    ASSERT_OK(conn.Execute("INSERT INTO t VALUES (1, 1, 0), (1, 2, 0)"));
  }

  bool skip_prefix_locks_ = true;
};

class PgTxnSitePrefixLocksOffTest : public PgTxnSitePrefixLocksTest {
 protected:
  PgTxnSitePrefixLocksOffTest() { skip_prefix_locks_ = false; }
};

// case: id=L-10-2 kind=2 timing=T3 level=SER shape=range-pk config=prefix-off
// Prefix locks on: the RC writer's weak lock on (h=1) meets the SERIALIZABLE strong lock on the
// prefix, so the other session's UPDATE of (1, 2) waits.
TEST_F(PgTxnSitePrefixLocksOffTest, L_10_2_SerForUpdatePrefixBlocksRcUpdate) {
  auto ser = ASSERT_RESULT(ConnectWithTimeout());
  auto rc = ASSERT_RESULT(ConnectWithTimeout());
  Prepare(ser);
  ASSERT_OK(ser.Execute("BEGIN ISOLATION LEVEL SERIALIZABLE"));
  ASSERT_RESULT(ser.Fetch("SELECT * FROM t WHERE h = 1 FOR UPDATE"));
  auto fut = ExecuteAsync(rc, "UPDATE t SET v = 2 WHERE h = 1 AND r = 2");
  ASSERT_TRUE(IsBlocked(fut, 3s)) << "RC UPDATE did not wait";
  ASSERT_OK(ser.Execute("COMMIT"));
  ASSERT_OK(fut.get());
}

// case: id=L-10-4 kind=1 other=P1 timing=T3 level=SER shape=range-pk config=prefix-off
// Prefix locks on: the RC INSERT of (1, 9) under the SERIALIZABLE prefix read waits, or one side
// gets 40001; never a phantom.
TEST_F(PgTxnSitePrefixLocksOffTest, L_10_4_SerPrefixReadVsRcInsert) {
  auto ser = ASSERT_RESULT(ConnectWithTimeout());
  auto rc = ASSERT_RESULT(ConnectWithTimeout());
  Prepare(ser);
  ASSERT_OK(ser.Execute("BEGIN ISOLATION LEVEL SERIALIZABLE"));
  ASSERT_EQ(ASSERT_RESULT(ser.FetchRow<int64_t>("SELECT count(*) FROM t WHERE h = 1")), 2);
  auto fut = ExecuteAsync(rc, "INSERT INTO t VALUES (1, 9, 0)");
  const bool waited = IsBlocked(fut, 3s);
  auto second = ser.FetchRow<int64_t>("SELECT count(*) FROM t WHERE h = 1");
  auto commit = ser.Execute("COMMIT");
  auto ins = fut.get();
  LOG(INFO) << "L-10-4 waited=" << waited << " insert=" << ins << " commit=" << commit;
  if (second.ok()) {
    ASSERT_EQ(*second, 2) << "phantom row seen";
  }
  ASSERT_TRUE(waited || SqlState(ins) == "40001" || SqlState(commit) == "40001")
      << "no wait and no 40001";
}

// case: id=L-10-5 kind=1 timing=T3 level=SER shape=range-pk config=skip_prefix_locks:true->false
// skip_prefix_locks is turned off while an RC fast-mode transaction is open. A SERIALIZABLE
// transaction started after the flip must see HasFastModeRRRCTransactions and pick the coarse
// mode, so its read still conflicts with the RC write.
TEST_F(PgTxnSitePrefixLocksTest, L_10_5_FlagFlipWithOpenFastModeTxn) {
  auto ser = ASSERT_RESULT(ConnectWithTimeout());
  auto rc = ASSERT_RESULT(ConnectWithTimeout());
  Prepare(ser);
  ASSERT_OK(rc.Execute("BEGIN ISOLATION LEVEL READ COMMITTED"));
  ASSERT_OK(rc.Execute("UPDATE t SET v = 1 WHERE h = 1 AND r = 2"));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_skip_prefix_locks) = false;
  ASSERT_OK(ser.Execute("BEGIN ISOLATION LEVEL SERIALIZABLE"));
  auto fut = txn_site::FetchRowAsync<int64_t>(
      ser, "SELECT count(*) FROM t WHERE h = 1 AND v = 0");
  const bool waited = IsBlocked(fut, 3s);
  ASSERT_OK(rc.Execute("COMMIT"));
  auto r = fut.get();
  LOG(INFO) << "L-10-5 SER read waited=" << waited << " result="
            << (r.ok() ? AsString(*r) : r.status().ToString());
  ASSERT_TRUE(waited || SqlState(r) == "40001") << "SERIALIZABLE read did not conflict";
  ASSERT_OK(ser.Execute("ROLLBACK"));
}

// --- object locking off (legacy DDL mode) -----------------------------------------------------

class PgTxnSiteLegacyDdlTest : public PgTxnSiteFlagsTest {
 protected:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_yb_enable_read_committed_isolation) = true;
    ToggleDDLMode(/* use_legacy = */ true);
    PgMiniTestBase::SetUp();
  }

  void PrepareT(PGConn& conn) {
    ASSERT_OK(conn.Execute("CREATE TABLE t (k INT PRIMARY KEY, v INT)"));
    ASSERT_OK(conn.Execute("INSERT INTO t VALUES (1, 1)"));
  }
};

// case: id=W-11-2 kind=11 own=O1 level=SER config=locking-off context=in-function
// Snapshot management is skipped in legacy mode under SERIALIZABLE, so there is no flush at the
// snapshot reset; read-your-writes must still hold: INSERT then SELECT in PL/pgSQL sees the row.
TEST_F(PgTxnSiteLegacyDdlTest, W_11_2_SerReadYourWritesInFunction) {
  auto conn = ASSERT_RESULT(ConnectWithTimeout());
  PrepareT(conn);
  ASSERT_OK(conn.Execute(
      "CREATE FUNCTION f() RETURNS BIGINT LANGUAGE plpgsql AS $$ DECLARE n BIGINT; BEGIN"
      " INSERT INTO t VALUES (5, 5); SELECT count(*) INTO n FROM t WHERE k = 5; RETURN n;"
      " END $$"));
  ASSERT_OK(conn.Execute("BEGIN ISOLATION LEVEL SERIALIZABLE"));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int64_t>("SELECT f()")), 1);
  ASSERT_OK(conn.Execute("COMMIT"));
}

// With object locking off, LOCK TABLE in any mode but ACCESS SHARE is 0A000 unless
// ysql_suppress_unsupported_error turns it into a warning and a no-op (the DEV-10 shape).
class PgTxnSiteLegacyDdlSuppressTest : public PgTxnSiteLegacyDdlTest {
 protected:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_suppress_unsupported_error) = true;
    PgTxnSiteLegacyDdlTest::SetUp();
  }
};

// case: id=W-20-4 kind=22 other=P1 timing=T3 level=RC config=locking-off context=in-function
// With object locking off LOCK TABLE is a no-op (DEV-10): it does not wait; the other session's
// insert of the same key waits on our row; no 40P01.
TEST_F(PgTxnSiteLegacyDdlSuppressTest, W_20_4_LockTableNoOpWithBufferedWrite) {
  auto a = ASSERT_RESULT(ConnectWithTimeout());
  auto b = ASSERT_RESULT(ConnectWithTimeout());
  ASSERT_OK(a.Execute("CREATE TABLE u (k INT PRIMARY KEY)"));
  ASSERT_OK(a.Execute("CREATE TABLE lt (k INT)"));
  ASSERT_OK(a.Execute(
      "CREATE FUNCTION f() RETURNS TEXT LANGUAGE plpgsql AS $$ BEGIN INSERT INTO u VALUES (1);"
      " LOCK TABLE lt IN ACCESS EXCLUSIVE MODE; RETURN 'done'; END $$"));
  ASSERT_OK(b.Execute("BEGIN"));
  ASSERT_OK(b.Execute("LOCK TABLE lt IN ACCESS EXCLUSIVE MODE"));
  ASSERT_OK(a.Execute("BEGIN"));
  auto fa = ExecuteAsync(a, "SELECT f()");
  ASSERT_FALSE(IsBlocked(fa, 3s)) << "LOCK TABLE waited with object locking off";
  ASSERT_OK(fa.get());
  auto fb = ExecuteAsync(b, "INSERT INTO u VALUES (1)");
  ASSERT_TRUE(IsBlocked(fb, 2s)) << "insert of the same key did not wait on our row";
  ASSERT_OK(a.Execute("COMMIT"));
  auto sb = fb.get();
  ASSERT_EQ(SqlState(sb), "23505") << sb;
  ASSERT_OK(b.Execute("ROLLBACK"));
}

// case: id=G-8-2 kind=19 timing=T3 level=RC config=locking-off context=later
// A DDL in an RC block that hits a retriable conflict (injected with yb_test_fail_next_ddl = 5)
// is not retried: 40001 at the DDL, and ROLLBACK leaves no trace of it.
TEST_F(PgTxnSiteLegacyDdlTest, G_8_2_DdlInRcBlockConflictNotRetried) {
  auto conn = ASSERT_RESULT(ConnectWithTimeout());
  PrepareT(conn);
  ASSERT_OK(conn.Execute("BEGIN ISOLATION LEVEL READ COMMITTED"));
  ASSERT_RESULT(conn.Fetch("SELECT 1"));
  ASSERT_OK(conn.Execute("SET yb_test_fail_next_ddl = 5"));
  auto s = conn.Execute("ALTER TABLE t ADD COLUMN extra INT");
  LOG(INFO) << "G-8-2 DDL: " << s;
  if (s.ok()) {
    ASSERT_OK(conn.Execute("ROLLBACK"));
    GTEST_SKIP() << "not-staged: yb_test_fail_next_ddl = 5 did not fire for a legacy-mode DDL";
  }
  ASSERT_EQ(SqlState(s), "40001") << s;
  ASSERT_OK(conn.Execute("ROLLBACK"));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int64_t>(
      "SELECT count(*) FROM pg_attribute WHERE attrelid = 't'::regclass AND attname = 'extra'")),
      0);
}

// known-failure: category=gh issue=#36935 family=T (read time)
// case: id=T-17-2 kind=19 other=P1 level=RR config=locking-off context=later
// In legacy mode catalog reads go through the catalog session with its own read time; a user
// query on pg_class in an RR transaction must still return what it returned before (0), as in
// PG17, after another session creates the table.
TEST_F(PgTxnSiteLegacyDdlTest, YB_DISABLE_TEST(T_17_2_RrCatalogQueryStable)) {
  auto a = ASSERT_RESULT(ConnectWithTimeout());
  auto b = ASSERT_RESULT(ConnectWithTimeout());
  const std::string q = "SELECT count(*) FROM pg_class WHERE relname = 'newt'";
  ASSERT_OK(a.Execute("BEGIN ISOLATION LEVEL REPEATABLE READ"));
  ASSERT_EQ(ASSERT_RESULT(a.FetchRow<int64_t>(q)), 0);
  ASSERT_OK(b.Execute("CREATE TABLE newt (k INT)"));
  auto n = a.FetchRow<int64_t>(q);
  ASSERT_TRUE(n.ok()) << "sqlstate " << SqlState(n);
  // TODO(#36935): the RR user query on pg_class sees the DDL committed after the snapshot.
  ASSERT_EQ(*n, 0);
  ASSERT_OK(a.Execute("COMMIT"));
}

// case: id=L-21-5 kind=19 timing=T3 level=RC config=locking-off
// With object locking off a DDL does not wait for DML (DEV-10); correctness falls back to
// schema-version checks: the DML fails with a schema-version error or runs on one schema; never
// wrong data.
TEST_F(PgTxnSiteLegacyDdlTest, L_21_5_DdlAgainstOpenDml) {
  auto a = ASSERT_RESULT(ConnectWithTimeout());
  auto b = ASSERT_RESULT(ConnectWithTimeout());
  PrepareT(a);
  ASSERT_OK(a.Execute("BEGIN ISOLATION LEVEL READ COMMITTED"));
  ASSERT_OK(a.Execute("INSERT INTO t VALUES (2, 20)"));
  ASSERT_OK(b.Execute("ALTER TABLE t ADD COLUMN w INT DEFAULT 5"));
  auto s1 = a.Execute("INSERT INTO t VALUES (3, 30)");
  auto s2 = s1.ok() ? a.Execute("COMMIT") : a.Execute("ROLLBACK");
  LOG(INFO) << "L-21-5 insert: " << s1 << " end: " << s2;
  if (!s1.ok()) {
    ASSERT_TRUE(SqlState(s1) == "40001" || SqlState(s1) == "XX000" || SqlState(s1) == "")
        << s1;
  }
  const auto rows = ASSERT_RESULT(b.FetchAllAsString("SELECT k, v, w FROM t ORDER BY k"));
  LOG(INFO) << "L-21-5 rows: " << rows;
  const bool committed = s1.ok() && s2.ok();
  ASSERT_EQ(rows, committed ? "1, 1, 5; 2, 20, 5; 3, 30, 5" : "1, 1, 5");
}

// Starts `stmt` on `a` with a pause between planning and execution, and runs ALTER TABLE t ADD
// COLUMN on `b` during the pause, so `stmt` executes with a stale schema.
template <class F>
auto RunWithConcurrentAlter(PGConn& a, PGConn& b, F&& stmt) {
  EXPECT_OK(a.Execute("SET yb_test_sleep_before_executor_start_ms = 3000"));
  auto fut = std::async(std::launch::async, std::forward<F>(stmt));
  SleepFor(1s);
  EXPECT_OK(b.Execute("ALTER TABLE t ADD COLUMN w INT"));
  auto r = fut.get();
  // Fails harmlessly when `stmt` left a block aborted; the caller ends the block.
  auto reset = a.Execute("SET yb_test_sleep_before_executor_start_ms = 0");
  LOG_IF(INFO, !reset.ok()) << "reset sleep: " << reset;
  return r;
}

// case: id=R-9-1 kind=3 level=RC config=locking-off context=autocommit
// A schema-version mismatch outside a block with no data sent is retried once after the
// concurrent ALTER and returns correct results.
TEST_F(PgTxnSiteLegacyDdlTest, R_9_1_SchemaMismatchRetriedOutsideBlock) {
  auto a = ASSERT_RESULT(ConnectWithTimeout());
  auto b = ASSERT_RESULT(ConnectWithTimeout());
  PrepareT(a);
  auto s = RunWithConcurrentAlter(a, b, [&a] {
    return a.Execute("UPDATE t SET v = v + 1 WHERE k = 1");
  });
  LOG(INFO) << "R-9-1 UPDATE: " << s;
  ASSERT_TRUE(s.ok()) << "sqlstate " << SqlState(s);
  ASSERT_EQ(ASSERT_RESULT(b.FetchAllAsString("SELECT k, v, w FROM t")), "1, 2, NULL");
}

// case: id=R-9-2 kind=3 level=RC config=locking-off context=later
// A schema-version mismatch inside a block is rethrown with 40001; it never continues on the
// stale plan, and no wrong row is written.
TEST_F(PgTxnSiteLegacyDdlTest, R_9_2_SchemaMismatchInBlockErrors) {
  auto a = ASSERT_RESULT(ConnectWithTimeout());
  auto b = ASSERT_RESULT(ConnectWithTimeout());
  PrepareT(a);
  ASSERT_OK(a.Execute("BEGIN ISOLATION LEVEL READ COMMITTED"));
  ASSERT_RESULT(a.Fetch("SELECT 1"));
  auto s = RunWithConcurrentAlter(a, b, [&a] {
    return a.Execute("UPDATE t SET v = v + 1 WHERE k = 1");
  });
  LOG(INFO) << "R-9-2 UPDATE: " << s;
  ASSERT_OK(a.Execute("ROLLBACK"));
  ASSERT_EQ(SqlState(s), "40001") << s;
  ASSERT_EQ(ASSERT_RESULT(b.FetchAllAsString("SELECT k, v, w FROM t")), "1, 1, NULL");
}

// case: id=R-9-3 kind=3 level=RC config=locking-off context=autocommit protocol=extended
// can_retry is false for parameterized portals: the schema-version error reaches the client
// cleanly (not a retry) and no wrong row is written.
TEST_F(PgTxnSiteLegacyDdlTest, R_9_3_SchemaMismatchParameterizedPortal) {
  auto a = ASSERT_RESULT(ConnectWithTimeout());
  auto b = ASSERT_RESULT(ConnectWithTimeout());
  PrepareT(a);
  auto r = RunWithConcurrentAlter(a, b, [&a] {
    return a.Fetch("UPDATE t SET v = v + $1 WHERE k = $2", std::nullopt, {"1", "1"});
  });
  LOG(INFO) << "R-9-3 UPDATE: " << (r.ok() ? "ok" : r.status().ToString());
  const auto rows = ASSERT_RESULT(b.FetchAllAsString("SELECT k, v, w FROM t"));
  ASSERT_FALSE(r.ok()) << "parameterized portal was retried; rows " << rows;
  ASSERT_EQ(rows, "1, 1, NULL");
}

// case: id=G-1-2 kind=3 level=RC context=autocommit
// A PG-coded 40001 (schema changed under a whole-row reference) under RC: DDL-7 says the error
// reaches the client; RC-3 says the user never sees 40001. Owner to decide; asserts that the
// result is either that 40001 or a correct row, never a wrong row or XX000.
TEST_F(PgTxnSiteLegacyDdlTest, G_1_2_WholeRowSchemaMismatchUnderRc) {
  auto a = ASSERT_RESULT(ConnectWithTimeout());
  auto b = ASSERT_RESULT(ConnectWithTimeout());
  PrepareT(a);
  auto r = RunWithConcurrentAlter(a, b, [&a] {
    return a.FetchRow<std::string>("SELECT t::text FROM t WHERE k = 1");
  });
  LOG(INFO) << "G-1-2 whole-row SELECT: " << (r.ok() ? *r : r.status().ToString());
  if (r.ok()) {
    ASSERT_TRUE(*r == "(1,1)" || *r == "(1,1,)") << *r;
  } else {
    ASSERT_EQ(SqlState(r), "40001") << r.status();
  }
}

// --- yb_enable_read_committed_isolation = false -----------------------------------------------

class PgTxnSiteRcOffTest : public PgTxnSiteFlagsTest {
 protected:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_yb_enable_read_committed_isolation) = false;
    ToggleDDLMode(/* use_legacy = */ false);
    PgMiniTestBase::SetUp();
  }
};

// case: id=T-6-1 kind=1 timing=T1 level=RC config=rc-off context=later
// With the RC flag off, READ COMMITTED maps to RR: the second SELECT returns the old value.
TEST_F(PgTxnSiteRcOffTest, T_6_1_RcMapsToRrSecondSelectOld) {
  auto a = ASSERT_RESULT(ConnectWithTimeout());
  auto b = ASSERT_RESULT(ConnectWithTimeout());
  ASSERT_OK(a.Execute("CREATE TABLE t (k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(a.Execute("INSERT INTO t VALUES (1, 1)"));
  ASSERT_OK(a.Execute("BEGIN ISOLATION LEVEL READ COMMITTED"));
  ASSERT_EQ(ASSERT_RESULT(a.FetchRow<int32_t>("SELECT v FROM t WHERE k = 1")), 1);
  ASSERT_OK(b.Execute("UPDATE t SET v = 2 WHERE k = 1"));
  ASSERT_EQ(ASSERT_RESULT(a.FetchRow<int32_t>("SELECT v FROM t WHERE k = 1")), 1);
  ASSERT_OK(a.Execute("COMMIT"));
}

// case: id=T-6-2 kind=3 timing=T1 level=RC config=rc-off context=later
// With the RC flag off, updating a row changed after the snapshot fails with 40001 as RR would.
TEST_F(PgTxnSiteRcOffTest, T_6_2_RcMapsToRrUpdateFails) {
  auto a = ASSERT_RESULT(ConnectWithTimeout());
  auto b = ASSERT_RESULT(ConnectWithTimeout());
  ASSERT_OK(a.Execute("CREATE TABLE t (k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(a.Execute("INSERT INTO t VALUES (1, 1)"));
  ASSERT_OK(a.Execute("BEGIN ISOLATION LEVEL READ COMMITTED"));
  ASSERT_EQ(ASSERT_RESULT(a.FetchRow<int32_t>("SELECT v FROM t WHERE k = 1")), 1);
  ASSERT_OK(b.Execute("UPDATE t SET v = 2 WHERE k = 1"));
  auto s = a.Execute("UPDATE t SET v = v + 10 WHERE k = 1");
  ASSERT_EQ(SqlState(s), "40001") << s;
  ASSERT_OK(a.Execute("ROLLBACK"));
  ASSERT_EQ(ASSERT_RESULT(b.FetchRow<int32_t>("SELECT v FROM t WHERE k = 1")), 2);
}

// --- small write-buffer byte limit --------------------------------------------------------------

class PgTxnSiteSmallWriteBufferTest : public PgTxnSiteFlagsTest {
 protected:
  void SetFlags() override {
    // Byte limit = rpc_max_message_size * ratio = ~4 KB, so ~3 rows of 1 KB fill a buffer long
    // before the count limit.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_max_buffer_size_to_rpc_limit_ratio) =
        4096.0 / static_cast<double>(FLAGS_rpc_max_message_size);
  }
};

// case: id=W-17-4 kind=3 other=P2 timing=T3 level=RC shape=S2 config=rpc_max_message_size:small
// The byte limit is reached before the count limit; same answer as the count-limit case: the
// statement waits on the held row, re-runs, and each row is updated once.
TEST_F(PgTxnSiteSmallWriteBufferTest, W_17_4_ByteLimitBatchesWaitAndRerun) {
  auto a = ASSERT_RESULT(ConnectWithTimeout());
  auto b = ASSERT_RESULT(ConnectWithTimeout());
  ASSERT_OK(a.Execute("CREATE TABLE t (k INT, v INT, pad TEXT, PRIMARY KEY (k ASC))"));
  ASSERT_OK(a.Execute("INSERT INTO t SELECT g, 0, '' FROM generate_series(1, 12) g"));
  ASSERT_OK(a.Execute("BEGIN ISOLATION LEVEL READ COMMITTED"));
  ASSERT_OK(a.Execute("UPDATE t SET v = v + 10 WHERE k = 10"));
  auto fut = ExecuteAsync(b, "UPDATE t SET v = v + 1, pad = repeat('x', 1000)");
  ASSERT_TRUE(IsBlocked(fut, 2s)) << "UPDATE did not wait for the held row";
  ASSERT_OK(a.Execute("COMMIT"));
  ASSERT_OK(fut.get());
  ASSERT_EQ(ASSERT_RESULT(a.FetchAllAsString(
      "SELECT k, v FROM t WHERE v <> CASE WHEN k = 10 THEN 11 ELSE 1 END ORDER BY k")), "");
}

// --- ysql_sequence_cache_method = server -------------------------------------------------------

class PgTxnSiteServerSequenceCacheTest : public PgTxnSiteFlagsTest {
 protected:
  void SetFlags() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_sequence_cache_method) = "server";
  }
};

// case: id=W-25-5 kind=28 other=P8 timing=T2 level=RC config=ysql_sequence_cache_method:server
// The node-shared sequence cache: interleaved nextval from two sessions on one node never return
// a duplicate.
TEST_F(PgTxnSiteServerSequenceCacheTest, W_25_5_ServerCacheNoDuplicates) {
  auto a = ASSERT_RESULT(ConnectWithTimeout());
  auto b = ASSERT_RESULT(ConnectWithTimeout());
  ASSERT_OK(a.Execute("CREATE SEQUENCE s CACHE 10"));
  std::vector<int64_t> order;
  std::set<int64_t> seen;
  for (int i = 0; i < 30; ++i) {
    auto& c = (i % 2 == 0) ? a : b;
    const auto v = ASSERT_RESULT(c.FetchRow<int64_t>("SELECT nextval('s')"));
    order.push_back(v);
    ASSERT_TRUE(seen.insert(v).second) << "duplicate " << v << " after " << AsString(order);
  }
  LOG(INFO) << "W-25-5 interleaved values: " << AsString(order);
}

// --- ysql_output_buffer_size small -------------------------------------------------------------

class PgTxnSiteSmallOutputBufferTest : public PgTxnSiteFlagsTest {
 protected:
  void SetFlags() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_output_buffer_size) = 4096;
  }
};

// case: id=G-5-1 kind=2 other=P2 timing=T3 level=RC shape=S2 config=ysql_output_buffer_size
// The statement's own output was already flushed when it hits the conflict: 40001 with the
// output-buffer note (rows already sent are not repeated), and none of its writes persist.
TEST_F(PgTxnSiteSmallOutputBufferTest, G_5_1_OutputFlushedBlocksRetry) {
  constexpr int kRows = 5000;
  auto a = ASSERT_RESULT(ConnectWithTimeout());
  auto b = ASSERT_RESULT(ConnectWithTimeout());
  ASSERT_OK(a.Execute("CREATE TABLE t (k INT, v INT, PRIMARY KEY (k ASC))"));
  ASSERT_OK(a.ExecuteFormat("INSERT INTO t SELECT g, 0 FROM generate_series(1, $0) g", kRows));
  ASSERT_OK(a.Execute("BEGIN ISOLATION LEVEL READ COMMITTED"));
  ASSERT_OK(a.ExecuteFormat("UPDATE t SET v = v + 10 WHERE k = $0", kRows));
  auto fut = std::async(std::launch::async, [&b] {
    return b.Fetch("UPDATE t SET v = v + 1 RETURNING k, v, repeat('x', 100)");
  });
  ASSERT_TRUE(IsBlocked(fut, 2s));
  ASSERT_OK(a.Execute("COMMIT"));
  auto r = fut.get();
  LOG(INFO) << "G-5-1 UPDATE RETURNING: "
            << (r.ok() ? Format("ok, $0 rows", PQntuples(r->get())) : r.status().ToString());
  if (r.ok()) {
    // A retry after rows were sent would repeat them.
    ASSERT_EQ(PQntuples(r->get()), kRows) << "rows repeated by a retry";
    ASSERT_EQ(ASSERT_RESULT(a.FetchRow<int64_t>("SELECT sum(v) FROM t")), kRows + 10);
    GTEST_SKIP() << "not-staged: the statement was retried before any output was flushed";
  }
  ASSERT_EQ(SqlState(r), "40001") << r.status();
  ASSERT_EQ(ASSERT_RESULT(a.FetchRow<int64_t>("SELECT sum(v) FROM t")), 10);
}

// --- force_single_shard_waiter_retry_ms --------------------------------------------------------

class PgTxnSiteSingleShardRetryTest : public PgTxnSiteFlagsTest {
 protected:
  void SetFlags() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_force_single_shard_waiter_retry_ms) = 1000;
  }
};

// case: id=F-11-1 kind=23 other=P2 timing=T3 level=RC config=force_single_shard_waiter_retry_ms
// A fast-path write waiting longer than the forced re-drive keeps waiting and applies after the
// holder commits; kRetrySingleShardOp is retried, never shown as a timeout.
TEST_F(PgTxnSiteSingleShardRetryTest, F_11_1_SingleShardWaitPastReDrive) {
  auto a = ASSERT_RESULT(ConnectWithTimeout());
  auto b = ASSERT_RESULT(ConnectWithTimeout());
  ASSERT_OK(a.Execute("CREATE TABLE t (k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(a.Execute("INSERT INTO t VALUES (1, 0)"));
  ASSERT_OK(a.Execute("BEGIN ISOLATION LEVEL READ COMMITTED"));
  ASSERT_OK(a.Execute("UPDATE t SET v = v + 10 WHERE k = 1"));
  auto fut = ExecuteAsync(b, "UPDATE t SET v = v + 1 WHERE k = 1");
  ASSERT_TRUE(IsBlocked(fut, 4s)) << "fast-path write ended early: " << fut.get();
  ASSERT_OK(a.Execute("COMMIT"));
  auto s = fut.get();
  ASSERT_TRUE(s.ok()) << "sqlstate " << SqlState(s);
  ASSERT_EQ(ASSERT_RESULT(a.FetchRow<int32_t>("SELECT v FROM t WHERE k = 1")), 11);
}

// --- ysql_non_txn_copy ---------------------------------------------------------------------------

class PgTxnSiteNonTxnCopyTest : public PgTxnSiteFlagsTest {
 protected:
  void SetFlags() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_non_txn_copy) = true;
  }
};

// case: id=F-16-1 kind=20 level=RC config=ysql_non_txn_copy:true context=later
// Non-transactional COPY applies even inside BEGIN: after ROLLBACK the rows persist (DEV-12).
TEST_F(PgTxnSiteNonTxnCopyTest, F_16_1_NonTxnCopyInBlockPersistsAfterRollback) {
  auto conn = ASSERT_RESULT(ConnectWithTimeout());
  ASSERT_OK(conn.Execute("CREATE TABLE t (k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.CopyFromStdin("t", [](PGConn::RowMaker<int32_t, int32_t>& row) {
    row(1, 1);
    row(2, 2);
    row(3, 3);
  }));
  ASSERT_OK(conn.Execute("ROLLBACK"));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int64_t>("SELECT count(*) FROM t")), 3);
}

// known-failure: category=gh issue=#3606 family=F (single-shard fast path)
// case: id=F-16-2 kind=20 level=RC config=ysql_non_txn_copy:true
// The hint says tables with triggers fall back to transactional COPY. A table with an FK (an
// AFTER row trigger) therefore must keep no rows when one row violates the FK.
TEST_F(PgTxnSiteNonTxnCopyTest, YB_DISABLE_TEST(F_16_2_NonTxnCopyWithFkRollsBack)) {
  auto conn = ASSERT_RESULT(ConnectWithTimeout());
  ASSERT_OK(conn.Execute("CREATE TABLE p (id INT PRIMARY KEY)"));
  ASSERT_OK(conn.Execute("INSERT INTO p VALUES (1)"));
  ASSERT_OK(conn.Execute("CREATE TABLE c (k INT PRIMARY KEY, pid INT REFERENCES p)"));
  auto s = conn.CopyFromStdin("c", [](PGConn::RowMaker<int32_t, int32_t>& row) {
    row(1, 1);
    row(2, 999);
    row(3, 1);
  });
  LOG(INFO) << "F-16-2 COPY: " << s;
  ASSERT_TRUE(s.ToString().find("violates foreign key constraint") != std::string::npos) << s;
  // TODO(new): AFTER row triggers do not disable CIM_MULTI, so the FK table takes the
  // non-transactional path despite the hint.
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int64_t>("SELECT count(*) FROM c")), 0);
}

// --- LISTEN/NOTIFY -------------------------------------------------------------------------------

class PgTxnSiteListenNotifyTest : public PgTxnSiteFlagsTest {
 protected:
  void SetFlags() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_yb_enable_listen_notify) = true;
  }
};

// case: id=R-1-3 kind=15 other=P2 timing=T3 level=RC config=yb_enable_listen_notify:true
// A statement that sent NOTIFY and is then retried after a conflict must roll back its pending
// notify: the listener gets exactly one notification.
TEST_F(PgTxnSiteListenNotifyTest, R_1_3_NotifyNotDuplicatedOnRetry) {
  ASSERT_OK(WaitForListenNotifyBootstrap());
  auto a = ASSERT_RESULT(ConnectWithTimeout());
  auto b = ASSERT_RESULT(ConnectWithTimeout());
  ASSERT_OK(a.Execute("CREATE TABLE t (k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(a.Execute("INSERT INTO t VALUES (1, 0)"));

  const auto settings = MakeConnSettings();
  const auto conn_str = Format(
      "host=$0 port=$1 user=$2 dbname=yugabyte", settings.host, settings.port, settings.user);
  std::unique_ptr<PGconn, void (*)(PGconn*)> listener(PQconnectdb(conn_str.c_str()), PQfinish);
  ASSERT_EQ(PQstatus(listener.get()), CONNECTION_OK) << PQerrorMessage(listener.get());
  {
    std::unique_ptr<PGresult, void (*)(PGresult*)> res(
        PQexec(listener.get(), "LISTEN ch"), PQclear);
    ASSERT_EQ(PQresultStatus(res.get()), PGRES_COMMAND_OK) << PQerrorMessage(listener.get());
  }

  ASSERT_OK(b.Execute("BEGIN ISOLATION LEVEL READ COMMITTED"));
  ASSERT_OK(b.Execute("UPDATE t SET v = v + 10 WHERE k = 1"));
  auto fut = ExecuteAsync(a,
      "DO $$ BEGIN PERFORM pg_notify('ch', 'x'); UPDATE t SET v = v + 1 WHERE k = 1; END $$");
  ASSERT_TRUE(IsBlocked(fut, 2s));
  ASSERT_OK(b.Execute("COMMIT"));
  ASSERT_OK(fut.get());
  ASSERT_EQ(ASSERT_RESULT(a.FetchRow<int32_t>("SELECT v FROM t WHERE k = 1")), 11);

  int received = 0;
  const auto deadline = MonoTime::Now() + MonoDelta::FromSeconds(20 * kTimeMultiplier);
  auto last_seen = MonoTime::Max();
  while (MonoTime::Now() < deadline) {
    {
      // An empty query makes libpq read any pending NotificationResponse.
      std::unique_ptr<PGresult, void (*)(PGresult*)> res(
          PQexec(listener.get(), "SELECT 1"), PQclear);
    }
    while (PGnotify* n = PQnotifies(listener.get())) {
      ++received;
      last_seen = MonoTime::Now();
      PQfreemem(n);
    }
    if (received > 0 && MonoTime::Now() - last_seen > MonoDelta::FromSeconds(5)) {
      break;
    }
    SleepFor(200ms);
  }
  ASSERT_EQ(received, 1) << "notifications received by the listener";
}

} // namespace yb::pgwrapper
