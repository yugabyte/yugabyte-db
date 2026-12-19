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

// Transaction-site cases that need sessions on different tservers, follower reads, a node kill,
// or pg_cron. ExternalMiniCluster with 3 tservers (RF 3), one postmaster per tserver.

#include <chrono>
#include <set>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "yb/integration-tests/external_mini_cluster.h"

#include "yb/util/backoff_waiter.h"
#include "yb/util/monotime.h"
#include "yb/util/test_macros.h"
#include "yb/util/test_thread_holder.h"

#include "yb/yql/pgwrapper/libpq_test_base.h"
#include "yb/yql/pgwrapper/libpq_utils.h"
#include "yb/yql/pgwrapper/pg_txn_site_test_util.h"

using namespace std::literals;

namespace yb::pgwrapper {

using txn_site::ExecuteAsync;
using txn_site::IsBlocked;
using txn_site::SqlState;

class PgTxnSiteMultiNodeTest : public LibPqTestBase {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* opts) override {
    LibPqTestBase::UpdateMiniClusterOptions(opts);
    opts->extra_tserver_flags.push_back("--yb_enable_read_committed_isolation=true");
    for (auto* flags : {&opts->extra_tserver_flags, &opts->extra_master_flags}) {
      flags->push_back("--ysql_yb_enable_advisory_locks=true");
    }
  }

  Result<PGConn> ConnectToNode(size_t idx) {
    auto conn = VERIFY_RESULT(ConnectToTs(*cluster_->tablet_server(idx)));
    RETURN_NOT_OK(conn.Execute("SET statement_timeout = '60s'"));
    return conn;
  }
};

// case: id=L-9-5 kind=3 other=P8 timing=T3 level=RC node=other-node placement=hash-split
// A deadlock whose two waiters sit on different tservers and different tablets: the probe must
// cross nodes; one session gets 40P01, the other completes.
TEST_F(PgTxnSiteMultiNodeTest, L_9_5_DeadlockAcrossNodes) {
  auto setup = ASSERT_RESULT(ConnectToNode(0));
  ASSERT_OK(setup.Execute(
      "CREATE TABLE dl9 (k INT, v INT, PRIMARY KEY (k HASH)) SPLIT INTO 3 TABLETS"));
  ASSERT_OK(setup.Execute("INSERT INTO dl9 VALUES (1, 0), (2, 0)"));
  auto a = ASSERT_RESULT(ConnectToNode(0));
  auto b = ASSERT_RESULT(ConnectToNode(1));
  ASSERT_OK(a.Execute("BEGIN ISOLATION LEVEL READ COMMITTED"));
  ASSERT_OK(a.Execute("UPDATE dl9 SET v = v + 1 WHERE k = 1"));
  ASSERT_OK(b.Execute("BEGIN ISOLATION LEVEL READ COMMITTED"));
  ASSERT_OK(b.Execute("UPDATE dl9 SET v = v + 10 WHERE k = 2"));
  auto fa = ExecuteAsync(a, "UPDATE dl9 SET v = v + 1 WHERE k = 2");
  ASSERT_TRUE(IsBlocked(fa, 1s));
  auto fb = ExecuteAsync(b, "UPDATE dl9 SET v = v + 10 WHERE k = 1");
  auto sa = fa.get();
  auto sb = fb.get();
  LOG(INFO) << "L-9-5 a: " << sa << " b: " << sb;
  ASSERT_NE(sa.ok(), sb.ok()) << "exactly one session must fail";
  ASSERT_EQ(SqlState(sa.ok() ? sb : sa), "40P01");
  ASSERT_OK(a.Execute(sa.ok() ? "COMMIT" : "ROLLBACK"));
  ASSERT_OK(b.Execute(sb.ok() ? "COMMIT" : "ROLLBACK"));
  ASSERT_EQ(ASSERT_RESULT(setup.FetchAllAsString("SELECT k, v FROM dl9 ORDER BY k")),
            sa.ok() ? "1, 1; 2, 1" : "1, 10; 2, 10");
}

// case: id=L-21-4 kind=22 other=P5 timing=T3 level=RC node=other-node
// Object locks are global: DML on another node waits for our ACCESS EXCLUSIVE lock.
TEST_F(PgTxnSiteMultiNodeTest, L_21_4_TableLockAcrossNodes) {
  auto a = ASSERT_RESULT(ConnectToNode(0));
  auto b = ASSERT_RESULT(ConnectToNode(1));
  ASSERT_OK(a.Execute("CREATE TABLE lt (k INT PRIMARY KEY, v INT)"));
  ASSERT_RESULT(b.Fetch("SELECT * FROM lt"));
  ASSERT_OK(a.Execute("BEGIN"));
  ASSERT_OK(a.Execute("LOCK TABLE lt IN ACCESS EXCLUSIVE MODE"));
  auto fb = ExecuteAsync(b, "INSERT INTO lt VALUES (1, 1)");
  ASSERT_TRUE(IsBlocked(fb, 3s)) << "DML on the other node did not wait for the table lock";
  ASSERT_OK(a.Execute("COMMIT"));
  ASSERT_OK(fb.get());
}

// case: id=L-22-9 kind=22 other=P5 timing=T3 level=RC node=other-node
// Advisory locks are global through the tserver: pg_advisory_lock(1) on another node waits.
TEST_F(PgTxnSiteMultiNodeTest, L_22_9_AdvisoryLockAcrossNodes) {
  auto a = ASSERT_RESULT(ConnectToNode(0));
  auto b = ASSERT_RESULT(ConnectToNode(1));
  ASSERT_RESULT(a.Fetch("SELECT pg_advisory_lock(1)"));
  auto fb = ExecuteAsync(b, "SELECT pg_advisory_lock(1)");
  ASSERT_TRUE(IsBlocked(fb, 3s)) << "advisory lock on the other node did not wait";
  ASSERT_TRUE(ASSERT_RESULT(a.FetchRow<bool>("SELECT pg_advisory_unlock(1)")));
  ASSERT_OK(fb.get());
  ASSERT_TRUE(ASSERT_RESULT(b.FetchRow<bool>("SELECT pg_advisory_unlock(1)")));
}

// case: id=C-1-6 kind=3 shape=S2 node=other-node placement=hash-split
// A commit is atomic across tablets: a reader on another node polling during the commit sees all
// rows or none.
TEST_F(PgTxnSiteMultiNodeTest, C_1_6_CommitAtomicAcrossTablets) {
  constexpr int kRows = 2000;
  auto writer = ASSERT_RESULT(ConnectToNode(0));
  auto reader = ASSERT_RESULT(ConnectToNode(1));
  ASSERT_OK(writer.Execute("CREATE TABLE c16 (k INT PRIMARY KEY, r INT) SPLIT INTO 8 TABLETS"));
  std::set<int64_t> seen;
  for (int round = 1; round <= 5; ++round) {
    ASSERT_OK(writer.Execute("DELETE FROM c16"));
    ASSERT_OK(writer.Execute("BEGIN"));
    ASSERT_OK(writer.ExecuteFormat(
        "INSERT INTO c16 SELECT g, $0 FROM generate_series(1, $1) g", round, kRows));
    std::atomic<bool> done{false};
    TestThreadHolder poller;
    std::vector<int64_t> counts;
    poller.AddThreadFunctor([&reader, &done, &counts] {
      while (!done.load()) {
        counts.push_back(ASSERT_RESULT(reader.FetchRow<int64_t>("SELECT count(*) FROM c16")));
      }
      counts.push_back(ASSERT_RESULT(reader.FetchRow<int64_t>("SELECT count(*) FROM c16")));
    });
    SleepFor(300ms);
    ASSERT_OK(writer.Execute("COMMIT"));
    SleepFor(300ms);
    done = true;
    poller.JoinAll();
    for (auto n : counts) {
      seen.insert(n);
      ASSERT_TRUE(n == 0 || n == kRows) << "round " << round << ": partial commit seen: " << n;
    }
    ASSERT_EQ(counts.back(), kRows);
  }
  LOG(INFO) << "C-1-6 counts seen: " << AsString(seen);
}

// case: id=C-1-5 kind=3 placement=hash-split
// After COMMIT returned, losing one replica of three keeps every committed row readable.
TEST_F(PgTxnSiteMultiNodeTest, C_1_5_MinorityReplicaLossAfterCommit) {
  auto conn = ASSERT_RESULT(ConnectToNode(0));
  ASSERT_OK(conn.Execute("CREATE TABLE c15 (k INT PRIMARY KEY) SPLIT INTO 3 TABLETS"));
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("INSERT INTO c15 SELECT generate_series(1, 100)"));
  ASSERT_OK(conn.Execute("COMMIT"));
  cluster_->tablet_server(2)->Shutdown();
  ASSERT_OK(WaitFor([&conn]() -> Result<bool> {
    auto n = conn.FetchRow<int64_t>("SELECT count(*) FROM c15");
    if (!n.ok()) {
      LOG(INFO) << "C-1-5 read while failing over: " << n.status();
      return false;
    }
    if (*n != 100) {
      return STATUS_FORMAT(IllegalState, "committed rows lost: $0 of 100", *n);
    }
    return true;
  }, 60s * kTimeMultiplier, "read all committed rows after a replica loss"));
}

// case: id=T-6-6,T-8 kind=1 level=RC node=follower
// Follower reads apply only to read-only transactions: a read-write transaction with
// yb_read_from_followers on returns the latest value.
TEST_F(PgTxnSiteMultiNodeTest, T_6_6_FollowerReadsNotInReadWriteTxn) {
  auto conn = ASSERT_RESULT(ConnectToNode(1));
  ASSERT_OK(conn.Execute("CREATE TABLE f (k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(conn.Execute("INSERT INTO f VALUES (1, 1)"));
  constexpr int kStalenessMs = 3000;
  SleepFor(MonoDelta::FromMilliseconds(kStalenessMs + 1000));
  ASSERT_OK(conn.Execute("UPDATE f SET v = 2 WHERE k = 1"));
  ASSERT_OK(conn.ExecuteFormat("SET yb_follower_read_staleness_ms = $0", kStalenessMs));
  ASSERT_OK(conn.Execute("SET yb_read_from_followers = true"));
  ASSERT_OK(conn.Execute("BEGIN ISOLATION LEVEL READ COMMITTED"));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int32_t>("SELECT v FROM f WHERE k = 1")), 2);
  ASSERT_OK(conn.Execute("COMMIT"));
}

// case: id=T-6-7,T-8-8 kind=1 level=RC node=follower
// SET TRANSACTION READ ONLY after BEGIN must reach pggate so follower reads apply; the read time
// is now minus yb_follower_read_staleness_ms: stale, but never older than that bound.
TEST_F(PgTxnSiteMultiNodeTest, T_6_7_SetReadOnlyAfterBeginEnablesBoundedFollowerRead) {
  auto conn = ASSERT_RESULT(ConnectToNode(1));
  ASSERT_OK(conn.Execute("CREATE TABLE f (k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(conn.Execute("INSERT INTO f VALUES (1, 1)"));
  constexpr int kStalenessMs = 3000;
  SleepFor(MonoDelta::FromMilliseconds(kStalenessMs + 1000));
  ASSERT_OK(conn.Execute("UPDATE f SET v = 2 WHERE k = 1"));
  const auto update_time = MonoTime::Now();
  ASSERT_OK(conn.ExecuteFormat("SET yb_follower_read_staleness_ms = $0", kStalenessMs));
  ASSERT_OK(conn.Execute("SET yb_read_from_followers = true"));
  ASSERT_OK(conn.Execute("BEGIN ISOLATION LEVEL READ COMMITTED"));
  ASSERT_OK(conn.Execute("SET TRANSACTION READ ONLY"));
  const auto stale = ASSERT_RESULT(conn.FetchRow<int32_t>("SELECT v FROM f WHERE k = 1"));
  ASSERT_OK(conn.Execute("COMMIT"));
  if (MonoTime::Now() - update_time < MonoDelta::FromMilliseconds(kStalenessMs)) {
    ASSERT_EQ(stale, 1) << "SET TRANSACTION READ ONLY did not turn on follower reads";
  }
  // Once the staleness bound has passed, the follower read must return the update.
  SleepFor(MonoDelta::FromMilliseconds(kStalenessMs + 500));
  ASSERT_OK(conn.Execute("BEGIN ISOLATION LEVEL READ COMMITTED"));
  ASSERT_OK(conn.Execute("SET TRANSACTION READ ONLY"));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int32_t>("SELECT v FROM f WHERE k = 1")), 2);
  ASSERT_OK(conn.Execute("COMMIT"));
}

// case: id=T-8-9 kind=1 level=RR context=later node=follower
// Under RR the serial does not change, so the follower read time picked by the first statement
// is kept: both statements of an RR READ ONLY transaction return the same value while another
// session keeps updating.
TEST_F(PgTxnSiteMultiNodeTest, T_8_9_FollowerReadTimeKeptInRr) {
  auto conn = ASSERT_RESULT(ConnectToNode(1));
  ASSERT_OK(conn.Execute("CREATE TABLE f (k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(conn.Execute("INSERT INTO f VALUES (1, 0)"));
  TestThreadHolder writer;
  writer.AddThreadFunctor([this, &stop = writer.stop_flag()] {
    auto w = ASSERT_RESULT(ConnectToNode(0));
    while (!stop.load()) {
      ASSERT_OK(w.Execute("UPDATE f SET v = v + 1 WHERE k = 1"));
      SleepFor(20ms);
    }
  });
  SleepFor(4s);
  ASSERT_OK(conn.Execute("SET yb_follower_read_staleness_ms = 2000"));
  ASSERT_OK(conn.Execute("SET yb_read_from_followers = true"));
  for (int i = 0; i < 5; ++i) {
    ASSERT_OK(conn.Execute("BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY"));
    const auto v1 = ASSERT_RESULT(conn.FetchRow<int32_t>("SELECT v FROM f WHERE k = 1"));
    SleepFor(500ms);
    const auto v2 = ASSERT_RESULT(conn.FetchRow<int32_t>("SELECT v FROM f WHERE k = 1"));
    ASSERT_OK(conn.Execute("COMMIT"));
    ASSERT_EQ(v1, v2) << "iteration " << i;
  }
  writer.Stop();
}

class PgTxnSiteCronTest : public PgTxnSiteMultiNodeTest {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* opts) override {
    PgTxnSiteMultiNodeTest::UpdateMiniClusterOptions(opts);
    opts->extra_master_flags.push_back("--enable_pg_cron=true");
    opts->extra_tserver_flags.push_back("--enable_pg_cron=true");
    opts->extra_tserver_flags.push_back("--ysql_pg_conf_csv=cron.yb_job_list_refresh_interval=5");
    opts->extra_tserver_flags.push_back("--pg_cron_leadership_refresh_sec=1");
  }
};

// known-failure: category=gh issue=#38946 family=F (single-shard fast path)
// case: id=F-3-1 kind=23 context=multi-stmt
// A pg_cron job with several statements runs as one unit (ATOM-1): when a later statement fails,
// the earlier INSERT is absent.
TEST_F(PgTxnSiteCronTest, YB_DISABLE_TEST(F_3_1_CronMultiStatementJobAtomic)) {
  auto conn = ASSERT_RESULT(ConnectToNode(0));
  ASSERT_OK(conn.Execute("CREATE TABLE cj (a INT)"));
  ASSERT_OK(conn.Execute("CREATE EXTENSION pg_cron"));
  ASSERT_RESULT(conn.Fetch(
      "SELECT cron.schedule('f31', '1 second', $$INSERT INTO cj VALUES (1); SELECT 1/0$$)"));
  ASSERT_OK(WaitFor([&conn]() -> Result<bool> {
    return VERIFY_RESULT(conn.FetchRow<int64_t>(
        "SELECT count(*) FROM cron.job_run_details WHERE status = 'failed'")) > 0;
  }, 90s * kTimeMultiplier, "a failed pg_cron run"));
  ASSERT_RESULT(conn.Fetch("SELECT cron.unschedule('f31')"));
  LOG(INFO) << "F-3-1 runs: " << ASSERT_RESULT(conn.FetchAllAsString(
      "SELECT status, return_message FROM cron.job_run_details ORDER BY runid"));
  // TODO(#38946): each statement of the job runs in its own portal without a block, so the
  // INSERT commits before 1/0 fails.
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int64_t>("SELECT count(*) FROM cj")), 0);
}

} // namespace yb::pgwrapper
