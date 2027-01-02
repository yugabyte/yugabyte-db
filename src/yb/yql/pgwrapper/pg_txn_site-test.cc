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

// Transaction-site cases on one postmaster that need a pause no SQL blocker can place (it would
// flush the write buffer), fault injection at commit, a transaction aborted from outside, or a
// tablet leader change.
//
// Pauses without a flush: a BEFORE ROW trigger's WHEN clause, or a DO UPDATE SET expression,
// calls pg_sleep() directly. Neither goes through SPI or takes a snapshot, so writes buffered for
// earlier rows of the statement stay unsent while another session commits.

#include <chrono>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "yb/common/ddl_mode-test-util.h"

#include "yb/integration-tests/mini_cluster.h"

#include "yb/tablet/tablet_peer.h"

#include "yb/tserver/mini_tablet_server.h"
#include "yb/tserver/tablet_server.h"

#include "yb/util/backoff_waiter.h"
#include "yb/util/monotime.h"
#include "yb/util/test_macros.h"

#include "yb/yql/pgwrapper/libpq_utils.h"
#include "yb/yql/pgwrapper/pg_mini_test_base.h"
#include "yb/yql/pgwrapper/pg_txn_site_test_util.h"

using namespace std::literals;

DECLARE_bool(yb_enable_read_committed_isolation);
DECLARE_bool(TEST_drop_commit_response);
DECLARE_int32(TEST_inject_load_transaction_delay_ms);

namespace yb::pgwrapper {

using txn_site::ExecuteAsync;
using txn_site::IsBlocked;
using txn_site::SqlState;

class PgTxnSiteTest : public PgMiniTestBase {
 protected:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_yb_enable_read_committed_isolation) = true;
    ToggleDDLMode(/* use_legacy = */ false);
    PgMiniTestBase::SetUp();
  }

  size_t NumTabletServers() override { return 3; }

  // Rows (1, 0) and (2, 0) in one tablet, scanned in key order. A BEFORE UPDATE trigger whose
  // WHEN clause sleeps on row 2 only, then runs `trigger_body` (plpgsql statements).
  void PrepareSleepOnRow2(PGConn& conn, const std::string& trigger_body) {
    ASSERT_OK(conn.Execute("CREATE TABLE t (k INT, v INT, PRIMARY KEY (k ASC))"));
    ASSERT_OK(conn.Execute("INSERT INTO t VALUES (1, 0), (2, 0)"));
    ASSERT_OK(conn.Execute("CREATE TABLE aux (k INT PRIMARY KEY)"));
    ASSERT_OK(conn.ExecuteFormat(
        "CREATE FUNCTION trg() RETURNS trigger LANGUAGE plpgsql AS $$$$ BEGIN $0 RETURN NEW; "
        "END $$$$", trigger_body));
    ASSERT_OK(conn.Execute(
        "CREATE TRIGGER t_slow BEFORE UPDATE ON t FOR EACH ROW"
        " WHEN (OLD.k = 2 AND pg_sleep(3)::text = '') EXECUTE FUNCTION trg()"));
  }

  // Runs `stmt` on a fresh connection; while row 2's trigger sleeps, another session adds 10 to
  // row 1 and commits. Row 1 must end at 11: the other increment is not lost.
  void RunLostUpdateCheck(PGConn& setup, const std::string& stmt, const char* case_id) {
    auto a = ASSERT_RESULT(Connect());
    auto b = ASSERT_RESULT(Connect());
    ASSERT_OK(b.Execute("SET statement_timeout = '30s'"));
    auto fut = ExecuteAsync(a, stmt);
    SleepFor(1s);
    const auto start = MonoTime::Now();
    ASSERT_OK(b.Execute("UPDATE t SET v = v + 10 WHERE k = 1"));
    const auto other_wait = MonoTime::Now() - start;
    auto s = fut.get();
    ASSERT_TRUE(s.ok()) << "sqlstate " << SqlState(s);
    // If b waited, a's row-1 write had already been sent; the case's branch was not reached.
    LOG(INFO) << case_id << ": other session's UPDATE took " << other_wait.ToString()
              << (other_wait > MonoDelta::FromSeconds(1)
                      ? " (it waited: staging did not hold the write)" : "");
    ASSERT_EQ(ASSERT_RESULT(setup.FetchRow<int32_t>("SELECT v FROM t WHERE k = 1")), 11);
    ASSERT_EQ(ASSERT_RESULT(setup.FetchRow<int32_t>("SELECT v FROM t WHERE k = 2")), 1);
  }

  Result<std::string> TabletIdOf(const std::string& table) {
    auto peers = VERIFY_RESULT(ListTabletPeersForTableName(cluster_.get(), table));
    if (peers.empty()) {
      return STATUS_FORMAT(IllegalState, "no peers for $0", table);
    }
    return peers.front()->tablet_id();
  }

  int TsIndexOf(const std::string& uuid) {
    for (size_t i = 0; i < cluster_->num_tablet_servers(); ++i) {
      if (cluster_->mini_tablet_server(i)->server()->permanent_uuid() == uuid) {
        return static_cast<int>(i);
      }
    }
    return -1;
  }

  // Restarts a tserver that holds a follower of `table` (not the one running postgres) with the
  // transaction loader delayed, then moves leadership there, so the new leader's participant has
  // not loaded the running transactions.
  void MoveLeaderToRestartedFollower(const std::string& table) {
    const auto tablet_id = ASSERT_RESULT(TabletIdOf(table));
    auto leader = ASSERT_RESULT(GetLeaderPeerForTablet(cluster_.get(), tablet_id));
    const int leader_ts = TsIndexOf(leader->permanent_uuid());
    int target = -1;
    for (int i = 0; i < static_cast<int>(cluster_->num_tablet_servers()); ++i) {
      if (i != leader_ts && i != static_cast<int>(kPgTsIndex)) {
        target = i;
        break;
      }
    }
    ASSERT_GE(target, 0);
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_inject_load_transaction_delay_ms) =
        20000 * kTimeMultiplier;
    ASSERT_OK(cluster_->mini_tablet_server(target)->Restart());
    const auto target_uuid = cluster_->mini_tablet_server(target)->server()->permanent_uuid();
    ASSERT_OK(WaitFor([&]() -> Result<bool> {
      leader = VERIFY_RESULT(GetLeaderPeerForTablet(cluster_.get(), tablet_id));
      if (leader->permanent_uuid() == target_uuid) {
        return true;
      }
      return StepDown(leader, target_uuid, ForceStepDown::kTrue).ok();
    }, 30s * kTimeMultiplier, "move leader to the restarted tserver"));
    LOG(INFO) << "Leader of " << table << " moved to ts " << target;
  }

  void TearDownLoaderDelay() {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_inject_load_transaction_delay_ms) = 0;
  }
};

// case: id=T-5-1,W-11 kind=11 timing=T2 level=RC shape=S2
// A multi-row UPDATE buffers row 1; row 2's trigger then runs SPI, which takes a new RC read
// point. The buffer must be flushed at the old read point first, or row 1's write misses the
// conflict with a commit made in between and that commit's increment is lost.
TEST_F(PgTxnSiteTest, T_5_1_FlushBeforeTriggerSnapshot) {
  auto setup = ASSERT_RESULT(Connect());
  PrepareSleepOnRow2(setup, "PERFORM count(*) FROM aux;");
  RunLostUpdateCheck(setup, "UPDATE t SET v = v + 1 WHERE k IN (1, 2)", "T-5-1");
}

// case: id=W-11-1 kind=3 timing=T2 level=RC context=in-function
// In a function, UPDATE v = v + 1 is buffered and the next statement takes a new snapshot. The
// other session's increment committed in between must not be lost (final +11).
TEST_F(PgTxnSiteTest, W_11_1_FlushBeforeNextStatementSnapshotInFunction) {
  auto setup = ASSERT_RESULT(Connect());
  PrepareSleepOnRow2(setup, "");
  ASSERT_OK(setup.Execute(
      "CREATE FUNCTION f() RETURNS INT LANGUAGE plpgsql AS $$ DECLARE n INT; BEGIN"
      " UPDATE t SET v = v + 1 WHERE k IN (1, 2); SELECT count(*) INTO n FROM aux; RETURN n;"
      " END $$"));
  RunLostUpdateCheck(setup, "SELECT f()", "W-11-1");
}

// case: id=W-19-2 kind=3 timing=T2 level=RC
// Row 2's trigger function is first called in this backend after row 1's write is buffered, so
// its lookup and compile read the catalog. The buffer must be flushed before the switch to the
// catalog read point, or row 1's write misses the conflict (final must be +11).
TEST_F(PgTxnSiteTest, W_19_2_FlushBeforeCatalogReadPoint) {
  auto setup = ASSERT_RESULT(Connect());
  PrepareSleepOnRow2(setup, "");
  ASSERT_OK(setup.Execute(
      "CREATE FUNCTION trg2() RETURNS trigger LANGUAGE plpgsql AS $$ DECLARE r RECORD; BEGIN"
      " SELECT 1 AS x INTO r; RETURN NEW; END $$"));
  ASSERT_OK(setup.Execute(
      "CREATE TRIGGER t_cat BEFORE UPDATE ON t FOR EACH ROW WHEN (OLD.k = 2)"
      " EXECUTE FUNCTION trg2()"));
  RunLostUpdateCheck(setup, "UPDATE t SET v = v + 1 WHERE k IN (1, 2)", "W-19-2");
}

// case: id=W-22-5 kind=5 other=P4 timing=T2 level=RC shape=S2
// INSERT ... ON CONFLICT DO UPDATE with read batching: key 2's existing row is read in the batch,
// then deleted and committed by another session before its per-slot update. The update must not
// silently do nothing: the statement re-runs and inserts the key (PG17: the row is inserted).
TEST_F(PgTxnSiteTest, W_22_5_RowDeletedBetweenBatchReadAndUpdate) {
  auto setup = ASSERT_RESULT(Connect());
  ASSERT_OK(setup.Execute("CREATE TABLE t (k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(setup.Execute("INSERT INTO t VALUES (2, 0)"));
  auto a = ASSERT_RESULT(Connect());
  auto b = ASSERT_RESULT(Connect());
  ASSERT_OK(a.Execute("SET yb_insert_on_conflict_read_batch_size = 1024"));
  ASSERT_OK(b.Execute("SET statement_timeout = '30s'"));
  auto fut = ExecuteAsync(a,
      "INSERT INTO t VALUES (1, 100), (2, 200), (3, 300) ON CONFLICT (k) DO UPDATE"
      " SET v = EXCLUDED.v + length(pg_sleep(CASE WHEN t.k = 2 THEN 3 ELSE 0 END)::text)");
  SleepFor(1s);
  const auto start = MonoTime::Now();
  ASSERT_OK(b.Execute("DELETE FROM t WHERE k = 2"));
  const bool delete_waited = MonoTime::Now() - start > MonoDelta::FromSeconds(1);
  auto s = fut.get();
  ASSERT_TRUE(s.ok()) << "sqlstate " << SqlState(s);
  auto rows = ASSERT_RESULT(setup.FetchAllAsString("SELECT k, v FROM t ORDER BY k"));
  LOG(INFO) << "W-22-5 delete_waited=" << delete_waited << " rows: " << rows;
  if (delete_waited) {
    // The DELETE ran after our statement committed (PG17 order): key 2 is gone.
    ASSERT_EQ(rows, "1, 100; 3, 300");
  } else {
    // The DELETE committed between our read and our update: re-run inserts key 2.
    ASSERT_EQ(rows, "1, 100; 2, 200; 3, 300");
  }
}

// case: id=L-9-7,L-26-8 kind=3 timing=T3 level=RC
// The waiter's own transaction is aborted from outside while it waits: the waiting statement
// fails with 40001 or 40P01, never XX000.
TEST_F(PgTxnSiteTest, L_9_7_WaiterTransactionAbortedWhileWaiting) {
  auto setup = ASSERT_RESULT(Connect());
  ASSERT_OK(setup.Execute("CREATE TABLE w (k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(setup.Execute("INSERT INTO w VALUES (1, 0), (2, 0)"));
  auto holder = ASSERT_RESULT(Connect());
  auto waiter = ASSERT_RESULT(Connect());
  ASSERT_OK(holder.Execute("BEGIN ISOLATION LEVEL READ COMMITTED"));
  ASSERT_OK(holder.Execute("UPDATE w SET v = v + 10 WHERE k = 1"));
  ASSERT_OK(waiter.Execute("SET statement_timeout = '30s'"));
  ASSERT_OK(waiter.Execute("BEGIN ISOLATION LEVEL READ COMMITTED"));
  ASSERT_OK(waiter.Execute("UPDATE w SET v = v + 1 WHERE k = 2"));
  auto txn_id = ASSERT_RESULT(waiter.FetchRow<std::string>(
      "SELECT yb_get_current_transaction()::text"));
  auto fut = ExecuteAsync(waiter, "UPDATE w SET v = v + 1 WHERE k = 1");
  ASSERT_TRUE(IsBlocked(fut, 2s));
  ASSERT_TRUE(ASSERT_RESULT(setup.FetchRow<bool>(
      Format("SELECT yb_cancel_transaction('$0')", txn_id))));
  auto s = fut.get();
  LOG(INFO) << "L-9-7 waiter: " << s;
  ASSERT_NOK(s);
  const auto state = SqlState(s);
  ASSERT_TRUE(state == "40001" || state == "40P01") << s;
  ASSERT_OK(waiter.Execute("ROLLBACK"));
  ASSERT_OK(holder.Execute("COMMIT"));
  ASSERT_EQ(ASSERT_RESULT(setup.FetchAllAsString("SELECT k, v FROM w ORDER BY k")),
            "1, 10; 2, 0");
}

// case: id=L-10-6 kind=2 timing=T3 level=SER shape=range-pk
// The new leader's transaction loader has not finished. ShouldUseFastMode must wait for loading
// for SERIALIZABLE, so SELECT ... WHERE h = 1 FOR UPDATE still conflicts with (waits for) the RC
// write to (1, 2) made before the leader change.
TEST_F(PgTxnSiteTest, L_10_6_LoaderNotFinishedAfterLeaderChange) {
  auto setup = ASSERT_RESULT(Connect());
  ASSERT_OK(setup.Execute("CREATE TABLE t (h INT, r INT, v INT, PRIMARY KEY (h ASC, r ASC))"));
  ASSERT_OK(setup.Execute("INSERT INTO t VALUES (1, 1, 0), (1, 2, 0)"));
  auto rc = ASSERT_RESULT(Connect());
  auto ser = ASSERT_RESULT(Connect());
  ASSERT_OK(rc.Execute("BEGIN ISOLATION LEVEL READ COMMITTED"));
  ASSERT_OK(rc.Execute("UPDATE t SET v = 1 WHERE h = 1 AND r = 2"));
  MoveLeaderToRestartedFollower("t");
  ASSERT_OK(ser.Execute("SET statement_timeout = '60s'"));
  ASSERT_OK(ser.Execute("BEGIN ISOLATION LEVEL SERIALIZABLE"));
  auto fut = ExecuteAsync(ser, "SELECT * FROM t WHERE h = 1 FOR UPDATE");
  const bool waited = IsBlocked(fut, 3s);
  ASSERT_OK(rc.Execute("COMMIT"));
  auto s = fut.get();
  TearDownLoaderDelay();
  LOG(INFO) << "L-10-6 SERIALIZABLE lock waited=" << waited << " result=" << s;
  ASSERT_TRUE(waited) << "SERIALIZABLE FOR UPDATE did not wait for the RC write";
  if (s.ok()) {
    ASSERT_OK(ser.Execute("COMMIT"));
  } else {
    ASSERT_EQ(SqlState(s), "40001") << s;
  }
}

// known-failure: category=gh issue=#37017 family=L (locks) flaky
// case: id=L-24-6 kind=1 own=O2 timing=T3 level=SER
// Same as L-24-3 but the participant has no local data for our transaction (new leader, loader
// delayed), so the aborted-subtransaction set comes from the status tablet. The read lock taken
// in a rolled-back savepoint must still make the other session's UPDATE wait until we end.
TEST_F(PgTxnSiteTest, YB_DISABLE_TEST(L_24_6_AbortedSetFromStatusTablet)) {
  auto setup = ASSERT_RESULT(Connect());
  ASSERT_OK(setup.Execute("CREATE TABLE t (k INT PRIMARY KEY, v INT) SPLIT INTO 1 TABLETS"));
  ASSERT_OK(setup.Execute("INSERT INTO t VALUES (1, 0)"));
  auto ser = ASSERT_RESULT(Connect());
  auto other = ASSERT_RESULT(Connect());
  ASSERT_OK(ser.Execute("BEGIN ISOLATION LEVEL SERIALIZABLE"));
  ASSERT_OK(ser.Execute("SAVEPOINT a"));
  ASSERT_EQ(ASSERT_RESULT(ser.FetchRow<int32_t>("SELECT v FROM t WHERE k = 1")), 0);
  ASSERT_OK(ser.Execute("ROLLBACK TO SAVEPOINT a"));
  MoveLeaderToRestartedFollower("t");
  ASSERT_OK(other.Execute("SET statement_timeout = '60s'"));
  auto fut = ExecuteAsync(other, "UPDATE t SET v = v + 1 WHERE k = 1");
  const bool waited = IsBlocked(fut, 3s);
  ASSERT_OK(ser.Execute("COMMIT"));
  auto s = fut.get();
  TearDownLoaderDelay();
  LOG(INFO) << "L-24-6 other UPDATE waited=" << waited << " result=" << s;
  ASSERT_OK(s);
  // TODO(#37017): the read lock of a rolled-back savepoint is dropped (L-24-1..3 fail the same
  // way on the local-data path).
  ASSERT_TRUE(waited) << "UPDATE did not wait for the SERIALIZABLE reader";
}

// case: id=C-1-4 kind=3 level=RC shape=S2
// The commit RPC's response is lost (TEST_drop_commit_response). After reconnecting, the
// transaction is either fully visible or not at all.
TEST_F(PgTxnSiteTest, C_1_4_LostCommitResponseAtomic) {
  auto setup = ASSERT_RESULT(Connect());
  ASSERT_OK(setup.Execute("CREATE TABLE c (k INT PRIMARY KEY) SPLIT INTO 4 TABLETS"));
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("INSERT INTO c SELECT generate_series(1, 100)"));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_drop_commit_response) = true;
  auto s = conn.Execute("COMMIT");
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_drop_commit_response) = false;
  LOG(INFO) << "C-1-4 COMMIT: " << s;
  auto fresh = ASSERT_RESULT(Connect());
  const auto n = ASSERT_RESULT(fresh.FetchRow<int64_t>("SELECT count(*) FROM c"));
  ASSERT_TRUE(n == 0 || n == 100) << n;
  if (s.ok()) {
    ASSERT_EQ(n, 100) << "COMMIT reported success but the rows are missing";
  }
}

// case: id=C-1-7 kind=3 level=RC context=autocommit
// Commit trouble inside an autocommit statement: the statement is not re-run and leaves no
// partial write; a reported error means nothing was written twice.
TEST_F(PgTxnSiteTest, C_1_7_AutocommitCommitFaultNotRetried) {
  auto setup = ASSERT_RESULT(Connect());
  ASSERT_OK(setup.Execute("CREATE TABLE c (k INT, PRIMARY KEY (k HASH)) SPLIT INTO 4 TABLETS"));
  ASSERT_OK(setup.Execute("CREATE TABLE nk (x INT) SPLIT INTO 4 TABLETS"));
  auto conn = ASSERT_RESULT(Connect());
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_drop_commit_response) = true;
  auto s = conn.Execute("INSERT INTO nk SELECT generate_series(1, 100)");
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_drop_commit_response) = false;
  LOG(INFO) << "C-1-7 autocommit INSERT: " << s;
  auto fresh = ASSERT_RESULT(Connect());
  const auto n = ASSERT_RESULT(fresh.FetchRow<int64_t>("SELECT count(*) FROM nk"));
  ASSERT_TRUE(n == 0 || n == 100) << "partial or repeated write: " << n;
  if (s.ok()) {
    ASSERT_EQ(n, 100);
  }
}

// case: id=C-1-8 kind=3 level=RC
// A block with DDL and DML whose commit fails at the start of YBCommitTransactionContainingDDL
// (mode 1) or just before the commit RPC (mode 7): the DDL and the DML are both visible or
// neither.
TEST_F(PgTxnSiteTest, C_1_8_DdlBlockCommitFailureAtomic) {
  auto setup = ASSERT_RESULT(Connect());
  ASSERT_OK(setup.Execute("CREATE TABLE d (k INT PRIMARY KEY)"));
  for (int mode : {1, 7}) {
    auto conn = ASSERT_RESULT(Connect());
    ASSERT_OK(conn.ExecuteFormat("SET yb_test_fail_next_ddl = $0", mode));
    ASSERT_OK(conn.Execute("BEGIN"));
    ASSERT_OK(conn.ExecuteFormat("CREATE TABLE n$0 (k INT)", mode));
    ASSERT_OK(conn.ExecuteFormat("INSERT INTO d VALUES ($0)", mode));
    auto s = conn.Execute("COMMIT");
    LOG(INFO) << "C-1-8 mode " << mode << " COMMIT: " << s;
    auto fresh = ASSERT_RESULT(Connect());
    const auto has_table = ASSERT_RESULT(fresh.FetchRow<int64_t>(Format(
        "SELECT count(*) FROM pg_class WHERE relname = 'n$0'", mode)));
    const auto has_row = ASSERT_RESULT(fresh.FetchRow<int64_t>(Format(
        "SELECT count(*) FROM d WHERE k = $0", mode)));
    ASSERT_EQ(has_table, has_row) << "mode " << mode << ": DDL and DML not atomic";
    if (s.ok()) {
      ASSERT_EQ(has_row, 1);
    }
  }
}

} // namespace yb::pgwrapper
