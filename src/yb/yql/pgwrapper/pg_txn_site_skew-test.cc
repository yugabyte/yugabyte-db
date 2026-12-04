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

// Transaction-site cases that need a commit on one node inside another node's uncertainty window.
// The fixture is the one of pg_read_after_commit_visibility-test.cc: MiniCluster with 2 tservers
// and RF 1, a postmaster on each, the proxy blacklisted so all data lives on the host, and the
// host's clock jumped forward right before the write under test. A commit on the host is then
// "in the future" for a read time picked on the proxy.

#include <chrono>
#include <optional>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "yb/common/ddl_mode-test-util.h"

#include "yb/integration-tests/mini_cluster.h"

#include "yb/server/skewed_clock.h"

#include "yb/tablet/tablet_peer.h"

#include "yb/tserver/mini_tablet_server.h"
#include "yb/tserver/tablet_server.h"

#include "yb/util/backoff_waiter.h"
#include "yb/util/logging_test_util.h"
#include "yb/util/monotime.h"
#include "yb/util/test_macros.h"
#include "yb/util/test_thread_holder.h"

#include "yb/yql/pgwrapper/libpq_utils.h"
#include "yb/yql/pgwrapper/pg_mini_test_base.h"
#include "yb/yql/pgwrapper/pg_txn_site_test_util.h"
#include "yb/yql/pgwrapper/pg_wrapper.h"

using namespace std::literals;

DECLARE_string(time_source);
DECLARE_int32(replication_factor);
DECLARE_bool(yb_enable_read_committed_isolation);
DECLARE_uint64(ysql_lease_refresher_interval_ms);

namespace yb::pgwrapper {

using txn_site::SqlState;

class PgTxnSiteSkewTest : public PgMiniTestBase {
 public:
  void SetUp() override {
    server::SkewedClock::Register();
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_yb_enable_read_committed_isolation) = true;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_time_source) = server::SkewedClock::kName;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_replication_factor) = 1;
    ToggleDDLMode(/* use_legacy = */ false);
    PgMiniTestBase::SetUp();
    SpawnSupervisors();
  }

  void DoTearDown() override {
    for (auto&& supervisor : pg_supervisors_) {
      if (supervisor) {
        supervisor->Stop();
      }
    }
    PgMiniTestBase::DoTearDown();
  }

  size_t NumTabletServers() override { return 2; }

  void BeforePgProcessStart() override {
    auto conn_params = MakeConnSettings();
    auto ntservers = static_cast<int>(cluster_->num_tablet_servers());
    for (int idx = 0; idx < ntservers; idx++) {
      if (cluster_->mini_tablet_server(idx)->bound_rpc_addr().address().to_string() ==
          conn_params.host) {
        conn_idx_ = idx;
        break;
      }
    }
  }

  Result<PGConn> ConnectToIdx(int idx) const {
    if (idx == conn_idx_) {
      return Connect();
    }
    auto conn = VERIFY_RESULT(PGConnBuilder(PGConnSettings {
      .host = pg_host_ports_[idx].host(),
      .port = pg_host_ports_[idx].port()
    }).Connect());
    RETURN_NOT_OK(SetupConnection(&conn));
    return conn;
  }

  // Blacklists the proxy and waits until it hosts no replica, so no hybrid time flows from the
  // host to the proxy except through the proxy's own requests. Call once per test, before any
  // table is created.
  Result<PGConn> ConnectToProxy() {
    if (static_cast<int>(cluster_->LeaderMasterIdx()) == proxy_idx_) {
      return STATUS(IllegalState, "Proxy cannot be on the master node");
    }
    RETURN_NOT_OK(cluster_->AddTServerToBlacklist(proxy_idx_));
    RETURN_NOT_OK(WaitFor(
        [this] {
          for (const auto& peer : cluster_->GetTabletPeers(proxy_idx_)) {
            const auto state = peer->state();
            if (state != tablet::SHUTDOWN && state != tablet::FAILED) {
              return false;
            }
          }
          return true;
        },
        60s * kTimeMultiplier, "No tablet replicas left on the proxy"));
    return ConnectToIdx(proxy_idx_);
  }

  Result<PGConn> ConnectToHost() { return ConnectToIdx(host_idx_); }

  std::vector<server::SkewedClockDeltaChanger> JumpHostClock(
      std::chrono::milliseconds skew = kSkew) {
    std::vector<server::SkewedClockDeltaChanger> changers;
    auto ntservers = static_cast<int>(cluster_->num_tablet_servers());
    for (int idx = 0; idx < ntservers; idx++) {
      if (idx != proxy_idx_) {
        changers.push_back(JumpClock(cluster_->mini_tablet_server(idx), skew));
      }
    }
    return changers;
  }

  // Proxy connection, second proxy connection, host connection; table kv(k, v) with (1, 1).
  void PrepareKv(const std::string& extra_ddl = "") {
    proxy_.emplace(ASSERT_RESULT(ConnectToProxy()));
    proxy2_.emplace(ASSERT_RESULT(ConnectToIdx(proxy_idx_)));
    host_.emplace(ASSERT_RESULT(ConnectToHost()));
    ASSERT_OK(host_->Execute(
        "CREATE TABLE kv (k INT, v INT, PRIMARY KEY (k HASH)) SPLIT INTO 1 TABLETS"));
    ASSERT_OK(host_->Execute("INSERT INTO kv VALUES (1, 1)"));
    if (!extra_ddl.empty()) {
      ASSERT_OK(host_->Execute(extra_ddl));
    }
    // Fill the proxy's catalog caches so later statements send no catalog reads.
    for (auto* c : {&*proxy_, &*proxy2_}) {
      ASSERT_OK(c->Execute("SET statement_timeout = '60s'"));
      ASSERT_RESULT(c->FetchRows<int32_t>("SELECT v FROM kv"));
    }
  }

  static constexpr auto kSkew = 100ms;

 protected:
  Status CreateSupervisor(int idx) {
    auto pg_ts = cluster_->mini_tablet_server(idx);
    auto port = pg_ts->server()->pgsql_proxy_bind_address().port();
    PgProcessConf pg_process_conf = VERIFY_RESULT(PgProcessConf::CreateValidateAndRunInitDb(
        AsString(Endpoint(pg_ts->bound_rpc_addr().address(), port)),
        pg_ts->options()->fs_opts.data_paths.front() + "/pg_data"));
    pg_process_conf.master_addresses = pg_ts->options()->master_addresses_flag;
    pg_process_conf.force_disable_log_file = true;
    pg_host_ports_[idx] = HostPort(pg_process_conf.listen_addresses, pg_process_conf.pg_port);
    pg_supervisors_[idx] = std::make_unique<PgSupervisor>(pg_process_conf, pg_ts->server());
    return Status::OK();
  }

  void SpawnSupervisors() {
    auto ntservers = static_cast<int>(cluster_->num_tablet_servers());
    pg_host_ports_.resize(ntservers);
    pg_supervisors_.resize(ntservers);
    for (int idx = 0; idx < ntservers; idx++) {
      if (idx == conn_idx_) {
        continue;
      }
      auto log_waiter = StringWaiterLogSink("PG restarter callback not registered");
      ASSERT_OK(cluster_->mini_tablet_server(idx)->server()->StartYSQLLeaseRefresher());
      ASSERT_OK(log_waiter.WaitFor(MonoDelta::FromMilliseconds(
          5 * kTimeMultiplier * FLAGS_ysql_lease_refresher_interval_ms)));
      TEST_SetThreadPrefixScoped prefix_se(std::to_string(idx));
      ASSERT_OK(CreateSupervisor(idx));
      ASSERT_OK(pg_supervisors_[idx]->Start());
    }
  }

  int conn_idx_ = 0;
  int proxy_idx_ = 1;
  int host_idx_ = 0;
  std::vector<HostPort> pg_host_ports_;
  std::vector<std::unique_ptr<PgSupervisor>> pg_supervisors_;
  std::optional<PGConn> proxy_;
  std::optional<PGConn> proxy2_;
  std::optional<PGConn> host_;
};

// case: id=T-8-1 kind=17 level=RC node=skew
// Strict visibility: an RC read whose window holds a commit from the other node restarts
// transparently and sees it.
TEST_F(PgTxnSiteSkewTest, T_8_1_StrictRcRestartSeesCommit) {
  PrepareKv();
  auto changers = JumpHostClock();
  ASSERT_OK(host_->Execute("UPDATE kv SET v = 2 WHERE k = 1"));
  ASSERT_OK(proxy_->Execute("BEGIN ISOLATION LEVEL READ COMMITTED"));
  auto v = proxy_->FetchRow<int32_t>("SELECT v FROM kv WHERE k = 1");
  ASSERT_OK(v);
  ASSERT_EQ(*v, 2);
  ASSERT_OK(proxy_->Execute("COMMIT"));
}

// case: id=T-8-2 kind=17 level=RR context=later node=skew
// A restart after the first RR statement cannot move the read point: 40001, never the new value.
TEST_F(PgTxnSiteSkewTest, T_8_2_StrictRrLaterRestartNeverNewValue) {
  PrepareKv();
  ASSERT_OK(proxy_->Execute("BEGIN ISOLATION LEVEL REPEATABLE READ"));
  ASSERT_EQ(ASSERT_RESULT(proxy_->FetchRow<int32_t>("SELECT v FROM kv WHERE k = 1")), 1);
  auto changers = JumpHostClock();
  ASSERT_OK(host_->Execute("UPDATE kv SET v = 2 WHERE k = 1"));
  auto v = proxy_->FetchRow<int32_t>("SELECT v FROM kv WHERE k = 1");
  LOG(INFO) << "T-8-2 second read: " << (v.ok() ? AsString(*v) : v.status().ToString());
  if (v.ok()) {
    ASSERT_EQ(*v, 1) << "RR transaction saw a value committed after its snapshot";
  } else {
    ASSERT_EQ(SqlState(v), "40001") << v.status();
  }
  ASSERT_OK(proxy_->Execute("ROLLBACK"));
}

// case: id=T-8-3 kind=17 level=RC node=relaxed
// Relaxed visibility clamps the window: no restart error; staleness at most the max clock skew.
TEST_F(PgTxnSiteSkewTest, T_8_3_RelaxedNoRestartBoundedStaleness) {
  PrepareKv();
  ASSERT_OK(proxy_->Execute("SET yb_read_after_commit_visibility = relaxed"));
  auto changers = JumpHostClock();
  ASSERT_OK(host_->Execute("UPDATE kv SET v = 2 WHERE k = 1"));
  auto v = proxy_->FetchRow<int32_t>("SELECT v FROM kv WHERE k = 1");
  ASSERT_OK(v);
  ASSERT_TRUE(*v == 1 || *v == 2) << *v;
  LOG(INFO) << "T-8-3 relaxed read right after the commit: " << *v;
  // max_clock_skew_usec defaults to 500ms; after that the commit must be visible.
  SleepFor(600ms * kTimeMultiplier);
  ASSERT_EQ(ASSERT_RESULT(proxy_->FetchRow<int32_t>("SELECT v FROM kv WHERE k = 1")), 2);
}

// case: id=T-8-4 kind=17 level=SER node=relaxed
// SERIALIZABLE returns before the relaxed clamp, so it sees a commit made on the other node.
TEST_F(PgTxnSiteSkewTest, T_8_4_SerializableIgnoresRelaxed) {
  PrepareKv();
  ASSERT_OK(proxy_->Execute("SET yb_read_after_commit_visibility = relaxed"));
  auto changers = JumpHostClock();
  ASSERT_OK(host_->Execute("UPDATE kv SET v = 2 WHERE k = 1"));
  ASSERT_OK(proxy_->Execute("BEGIN ISOLATION LEVEL SERIALIZABLE"));
  ASSERT_EQ(ASSERT_RESULT(proxy_->FetchRow<int32_t>("SELECT v FROM kv WHERE k = 1")), 2);
  ASSERT_OK(proxy_->Execute("COMMIT"));
}

// case: id=T-8-5 kind=7 level=RC node=relaxed
// The relaxed clamp also covers the batched FK read: it may miss a parent just committed on the
// other node and raise a false 23503. Rule INT-2: the child insert succeeds.
TEST_F(PgTxnSiteSkewTest, T_8_5_RelaxedFkReadSeesNewParent) {
  PrepareKv(
      "CREATE TABLE p (id INT, PRIMARY KEY (id HASH)) SPLIT INTO 1 TABLETS;"
      "CREATE TABLE c (id INT, pid INT REFERENCES p, PRIMARY KEY (id HASH)) SPLIT INTO 1 TABLETS");
  ASSERT_OK(host_->Execute("INSERT INTO p VALUES (0)"));
  ASSERT_OK(proxy_->Execute("INSERT INTO c VALUES (0, 0)"));
  ASSERT_OK(proxy_->Execute("SET yb_read_after_commit_visibility = relaxed"));
  auto changers = JumpHostClock();
  ASSERT_OK(host_->Execute("INSERT INTO p VALUES (1)"));
  auto s = proxy_->Execute("INSERT INTO c VALUES (1, 1)");
  // TODO(new): a false 23503 here means the relaxed clamp hid the parent from the FK check.
  ASSERT_TRUE(s.ok()) << "sqlstate " << SqlState(s);
}

// case: id=T-8-6 kind=5 level=RC node=relaxed
// The relaxed clamp also covers the ON CONFLICT arbiter read: the existing row must be updated,
// never 23505.
TEST_F(PgTxnSiteSkewTest, T_8_6_RelaxedOnConflictArbiterSeesNewRow) {
  PrepareKv();
  ASSERT_OK(proxy_->Execute(
      "INSERT INTO kv VALUES (1, 0) ON CONFLICT (k) DO UPDATE SET v = EXCLUDED.v + 1"));
  ASSERT_OK(proxy_->Execute("SET yb_read_after_commit_visibility = relaxed"));
  auto changers = JumpHostClock();
  ASSERT_OK(host_->Execute("INSERT INTO kv VALUES (2, 20)"));
  auto s = proxy_->Execute("INSERT INTO kv VALUES (2, 5) ON CONFLICT (k) DO UPDATE SET v = 50");
  // TODO(new): 23505 here means the clamped arbiter read missed the key and fell through to
  // INSERT.
  ASSERT_TRUE(s.ok()) << "sqlstate " << SqlState(s);
  ASSERT_EQ(ASSERT_RESULT(host_->FetchRow<int32_t>("SELECT v FROM kv WHERE k = 2")), 50);
}

// case: id=T-8-7 kind=17 level=RC node=skew
// Deferred visibility waits out the window instead of restarting: sees the commit, no error.
TEST_F(PgTxnSiteSkewTest, T_8_7_DeferredSeesCommit) {
  PrepareKv();
  ASSERT_OK(proxy_->Execute("SET yb_read_after_commit_visibility = deferred"));
  auto changers = JumpHostClock();
  ASSERT_OK(host_->Execute("UPDATE kv SET v = 2 WHERE k = 1"));
  ASSERT_EQ(ASSERT_RESULT(proxy_->FetchRow<int32_t>("SELECT v FROM kv WHERE k = 1")), 2);
}

// case: id=T-7-3 kind=17 level=SER node=skew
// SERIALIZABLE READ ONLY DEFERRABLE defers the read point past the max clock skew: no restart,
// the read sees the commit.
TEST_F(PgTxnSiteSkewTest, T_7_3_DeferrableSeesCommit) {
  PrepareKv();
  auto changers = JumpHostClock();
  ASSERT_OK(host_->Execute("UPDATE kv SET v = 2 WHERE k = 1"));
  ASSERT_OK(proxy_->Execute("BEGIN ISOLATION LEVEL SERIALIZABLE READ ONLY DEFERRABLE"));
  auto v = proxy_->FetchRow<int32_t>("SELECT v FROM kv WHERE k = 1");
  ASSERT_TRUE(v.ok()) << "sqlstate " << SqlState(v);
  ASSERT_EQ(*v, 2);
  ASSERT_OK(proxy_->Execute("COMMIT"));
}

// case: id=C-3-6 kind=1 own=O6 level=SER node=skew
// The chained SERIALIZABLE READ ONLY DEFERRABLE transaction must defer too: no Restart read
// required, and the read sees the commit.
TEST_F(PgTxnSiteSkewTest, C_3_6_ChainedDeferrableNoRestart) {
  PrepareKv();
  ASSERT_OK(proxy_->Execute("BEGIN ISOLATION LEVEL SERIALIZABLE READ ONLY DEFERRABLE"));
  ASSERT_EQ(ASSERT_RESULT(proxy_->FetchRow<int32_t>("SELECT v FROM kv WHERE k = 1")), 1);
  ASSERT_OK(proxy_->Execute("COMMIT AND CHAIN"));
  ASSERT_EQ(ASSERT_RESULT(proxy_->FetchRow<std::string>("SHOW transaction_deferrable")), "on");
  auto changers = JumpHostClock();
  ASSERT_OK(host_->Execute("UPDATE kv SET v = 2 WHERE k = 1"));
  auto v = proxy_->FetchRow<int32_t>("SELECT v FROM kv WHERE k = 1");
  ASSERT_TRUE(v.ok()) << "sqlstate " << SqlState(v);
  ASSERT_EQ(*v, 2);
  ASSERT_OK(proxy_->Execute("COMMIT"));
}

// case: id=T-8-10 kind=19 level=RC node=skew
// Catalog reads are clamped; the DDL lock release must carry the commit time so that a SELECT
// of the new column on the other node right after ADD COLUMN succeeds.
TEST_F(PgTxnSiteSkewTest, T_8_10_CatalogReadSeesNewColumn) {
  PrepareKv();
  auto changers = JumpHostClock();
  ASSERT_OK(host_->Execute("ALTER TABLE kv ADD COLUMN w INT DEFAULT 7"));
  auto w = proxy_->FetchRow<int32_t>("SELECT w FROM kv WHERE k = 1");
  ASSERT_TRUE(w.ok()) << "sqlstate " << SqlState(w);
  ASSERT_EQ(*w, 7);
}

// case: id=T-8-11,L-14-7 kind=7 level=RC node=skew
// Strict: the batched FK read restarts like a user read and sees a parent committed on the
// other node; no false 23503.
TEST_F(PgTxnSiteSkewTest, T_8_11_StrictFkReadSeesNewParent) {
  PrepareKv(
      "CREATE TABLE p (id INT, PRIMARY KEY (id HASH)) SPLIT INTO 1 TABLETS;"
      "CREATE TABLE c (id INT, pid INT REFERENCES p, PRIMARY KEY (id HASH)) SPLIT INTO 1 TABLETS");
  ASSERT_OK(host_->Execute("INSERT INTO p VALUES (0)"));
  ASSERT_OK(proxy_->Execute("INSERT INTO c VALUES (0, 0)"));
  auto changers = JumpHostClock();
  ASSERT_OK(host_->Execute("INSERT INTO p VALUES (1)"));
  auto s = proxy_->Execute("INSERT INTO c VALUES (1, 1)");
  ASSERT_TRUE(s.ok()) << "sqlstate " << SqlState(s);
}

// case: id=T-8-12 kind=9 level=RC node=skew
// Strict: the cascade SPI read restarts like a user read, so a parent DELETE also deletes a child
// just committed on the other node; no orphan.
TEST_F(PgTxnSiteSkewTest, T_8_12_StrictCascadeSeesNewChild) {
  PrepareKv(
      "CREATE TABLE p (id INT, PRIMARY KEY (id HASH)) SPLIT INTO 1 TABLETS;"
      "CREATE TABLE c (id INT, pid INT REFERENCES p ON DELETE CASCADE, PRIMARY KEY (id HASH))"
      " SPLIT INTO 1 TABLETS");
  ASSERT_OK(host_->Execute("INSERT INTO p VALUES (0), (1)"));
  ASSERT_OK(proxy_->Execute("DELETE FROM p WHERE id = 0"));
  auto changers = JumpHostClock();
  ASSERT_OK(host_->Execute("INSERT INTO c VALUES (1, 1)"));
  auto s = proxy_->Execute("DELETE FROM p WHERE id = 1");
  ASSERT_TRUE(s.ok()) << "sqlstate " << SqlState(s);
  ASSERT_EQ(ASSERT_RESULT(host_->FetchRow<int64_t>(
      "SELECT count(*) FROM c WHERE pid NOT IN (SELECT id FROM p)")), 0) << "orphan child";
}

// case: id=T-9-2 kind=17 level=RC shape=S2 node=skew
// A long multi-batch scan under constant updates committed on the other node completes; the
// global/local limit caps keep each restart inside the first window, so no 40001.
TEST_F(PgTxnSiteSkewTest, T_9_2_LongScanUnderUpdatesCompletes) {
  constexpr int kRows = 3000;
  PrepareKv(Format(
      "CREATE TABLE t (k INT, v INT, PRIMARY KEY (k HASH)) SPLIT INTO 3 TABLETS;"
      "INSERT INTO t SELECT g, 0 FROM generate_series(1, $0) g", kRows));
  ASSERT_OK(proxy_->Execute("SET yb_fetch_row_limit = 100"));
  ASSERT_RESULT(proxy_->FetchRows<int32_t>("SELECT k FROM t LIMIT 1"));
  auto changers = JumpHostClock();
  TestThreadHolder writers;
  writers.AddThreadFunctor([this, &stop = writers.stop_flag()] {
    auto conn = ASSERT_RESULT(ConnectToHost());
    unsigned int seed = SeedRandom();
    while (!stop.load()) {
      ASSERT_OK(conn.ExecuteFormat(
          "UPDATE t SET v = v + 1 WHERE k = $0", rand_r(&seed) % kRows + 1));
    }
  });
  int failures = 0;
  std::string first_failure;
  for (int i = 0; i < 20; ++i) {
    auto rows = proxy_->FetchRows<int32_t, int32_t>("SELECT k, v FROM t");
    if (!rows.ok()) {
      if (failures++ == 0) {
        first_failure = rows.status().ToString();
      }
      continue;
    }
    ASSERT_EQ(rows->size(), kRows);
  }
  writers.Stop();
  ASSERT_EQ(failures, 0) << "first failure: " << first_failure;
}

// case: id=T-10-1 kind=22 level=RC context=in-function node=skew
// After LOCK TABLE a the clamp flag stays on for the rest of the message, but only a is ordered
// by the lock. A read of b in the same function must still see b's update committed just before
// on the other node.
TEST_F(PgTxnSiteSkewTest, T_10_1_ClampAfterLockDoesNotHideOtherTable) {
  PrepareKv(
      "CREATE TABLE a (k INT PRIMARY KEY, v INT) SPLIT INTO 1 TABLETS;"
      "CREATE TABLE b (k INT PRIMARY KEY, v INT) SPLIT INTO 1 TABLETS;"
      "INSERT INTO a VALUES (1, 1); INSERT INTO b VALUES (1, 1);"
      "CREATE FUNCTION f() RETURNS INT LANGUAGE plpgsql AS $$ DECLARE x INT; BEGIN"
      " LOCK TABLE a IN ACCESS EXCLUSIVE MODE; SELECT v INTO x FROM b WHERE k = 1; RETURN x;"
      " END $$");
  ASSERT_EQ(ASSERT_RESULT(proxy_->FetchRow<int32_t>("SELECT f()")), 1);
  auto changers = JumpHostClock();
  ASSERT_OK(host_->Execute("UPDATE b SET v = 2 WHERE k = 1"));
  auto v = proxy_->FetchRow<int32_t>("SELECT f()");
  ASSERT_TRUE(v.ok()) << "sqlstate " << SqlState(v);
  // TODO(new): 1 here means the session-wide clamp hid b's commit.
  ASSERT_EQ(*v, 2);
}

// known-failure: category=new issue=new family=T (read time)
// case: id=T-10-2 kind=22 level=RR context=multi-stmt node=skew
// Under RR the clamped first read time becomes the transaction read time; b's update committed
// before the query string must still be seen.
TEST_F(PgTxnSiteSkewTest, YB_DISABLE_TEST(T_10_2_ClampedRrReadTimeSeesOtherTable)) {
  PrepareKv(
      "CREATE TABLE a (k INT PRIMARY KEY, v INT) SPLIT INTO 1 TABLETS;"
      "CREATE TABLE b (k INT PRIMARY KEY, v INT) SPLIT INTO 1 TABLETS;"
      "INSERT INTO a VALUES (1, 1); INSERT INTO b VALUES (1, 1)");
  ASSERT_RESULT(proxy_->FetchRows<int32_t>("SELECT v FROM a"));
  ASSERT_RESULT(proxy_->FetchRows<int32_t>("SELECT v FROM b"));
  // One simple-protocol message holds all three statements.
  auto simple = ASSERT_RESULT(PGConnBuilder(PGConnSettings {
    .host = pg_host_ports_[proxy_idx_].host(),
    .port = pg_host_ports_[proxy_idx_].port()
  }).Connect(/* simple_query_protocol = */ true));
  ASSERT_RESULT(simple.FetchRow<std::string>("SELECT v::text FROM b WHERE k = 1"));
  auto changers = JumpHostClock();
  ASSERT_OK(host_->Execute("UPDATE b SET v = 2 WHERE k = 1"));
  auto v = simple.FetchRow<std::string>(
      "BEGIN ISOLATION LEVEL REPEATABLE READ; LOCK TABLE a IN ACCESS EXCLUSIVE MODE;"
      " SELECT v::text FROM b WHERE k = 1");
  ASSERT_TRUE(v.ok()) << "sqlstate " << SqlState(v);
  ASSERT_OK(simple.Execute("COMMIT"));
  // TODO(new): 1 here means the clamped read time missed b's commit for the whole transaction.
  ASSERT_EQ(*v, "2");
}

// case: id=T-10-3 kind=22 timing=T3 level=RC node=skew
// LOCK TABLE ... IN SHARE MODE waits for the writer on the other node; once it commits, the
// clamped read of a must see its write (the lock release carries the commit time).
TEST_F(PgTxnSiteSkewTest, T_10_3_LockWaitThenClampedReadSeesWrite) {
  PrepareKv(
      "CREATE TABLE a (k INT PRIMARY KEY, v INT) SPLIT INTO 1 TABLETS;"
      "INSERT INTO a VALUES (1, 1)");
  ASSERT_RESULT(proxy_->FetchRows<int32_t>("SELECT v FROM a"));
  ASSERT_OK(host_->Execute("BEGIN"));
  ASSERT_OK(host_->Execute("UPDATE a SET v = 2 WHERE k = 1"));
  ASSERT_OK(proxy_->Execute("BEGIN ISOLATION LEVEL READ COMMITTED"));
  auto lock = txn_site::ExecuteAsync(*proxy_, "LOCK TABLE a IN SHARE MODE");
  ASSERT_TRUE(txn_site::IsBlocked(lock, 2s)) << "LOCK TABLE did not wait for the writer";
  auto changers = JumpHostClock();
  ASSERT_OK(host_->Execute("COMMIT"));
  ASSERT_OK(lock.get());
  auto v = proxy_->FetchRow<int32_t>("SELECT v FROM a WHERE k = 1");
  ASSERT_TRUE(v.ok()) << "sqlstate " << SqlState(v);
  ASSERT_EQ(*v, 2);
  ASSERT_OK(proxy_->Execute("COMMIT"));
}

// case: id=T-18-3,W-10-2 kind=18 level=RC shape=S2 node=skew
// No parallel workers while a read-restart retry is in progress: the parallel query restarts
// and returns the committed values; no 40001.
TEST_F(PgTxnSiteSkewTest, T_18_3_ParallelQueryRestart) {
  constexpr int kRows = 2000;
  PrepareKv(Format(
      "CREATE TABLE t (k INT, v INT, PRIMARY KEY (k ASC)) SPLIT AT VALUES ((500), (1000), (1500));"
      "INSERT INTO t SELECT g, 0 FROM generate_series(1, $0) g", kRows));
  ASSERT_OK(proxy_->Execute(
      "SET yb_enable_base_scans_cost_model TO true; SET yb_parallel_range_rows TO 1;"
      " SET parallel_setup_cost TO 0; SET parallel_tuple_cost TO 0;"
      " SET max_parallel_workers_per_gather TO 2"));
  const auto plan = ASSERT_RESULT(proxy_->FetchAllAsString(
      "EXPLAIN (COSTS OFF) SELECT k, v FROM t"));
  LOG(INFO) << "T-18-3 plan: " << plan;
  if (plan.find("Gather") == std::string::npos) {
    GTEST_SKIP() << "not-staged: the planner did not pick a parallel plan";
  }
  auto changers = JumpHostClock();
  ASSERT_OK(host_->Execute("UPDATE t SET v = 1"));
  auto rows = proxy_->FetchRows<int32_t, int32_t>("SELECT k, v FROM t");
  ASSERT_TRUE(rows.ok()) << "sqlstate " << SqlState(rows);
  ASSERT_EQ(rows->size(), kRows);
  for (const auto& [k, v] : *rows) {
    ASSERT_EQ(v, 1) << "k=" << k;
  }
}

// case: id=T-19-8 kind=21 level=RR node=skew
// A read restart in a transaction that imported a snapshot cannot move the read point: the
// importer gets 40001 or reads the exported state; never XX000.
TEST_F(PgTxnSiteSkewTest, T_19_8_ImportedSnapshotRestart) {
  PrepareKv();
  ASSERT_OK(proxy_->Execute("BEGIN ISOLATION LEVEL REPEATABLE READ"));
  auto snap = ASSERT_RESULT(proxy_->FetchRow<std::string>("SELECT pg_export_snapshot()"));
  auto changers = JumpHostClock();
  ASSERT_OK(host_->Execute("UPDATE kv SET v = 2 WHERE k = 1"));
  ASSERT_OK(proxy2_->Execute("BEGIN ISOLATION LEVEL REPEATABLE READ"));
  ASSERT_OK(proxy2_->ExecuteFormat("SET TRANSACTION SNAPSHOT '$0'", snap));
  auto v = proxy2_->FetchRow<int32_t>("SELECT v FROM kv WHERE k = 1");
  LOG(INFO) << "T-19-8 importer read: " << (v.ok() ? AsString(*v) : v.status().ToString());
  if (v.ok()) {
    ASSERT_EQ(*v, 1) << "importer saw a commit made after the export";
  } else {
    ASSERT_EQ(SqlState(v), "40001") << v.status();
  }
  ASSERT_OK(proxy2_->Execute("ROLLBACK"));
  ASSERT_OK(proxy_->Execute("ROLLBACK"));
}

// case: id=R-3-2 kind=3 level=RC context=later node=skew
// kReadRestart under RC in a later statement of a block restarts the read point: the statement
// sees the write committed on the other node; no 40001.
TEST_F(PgTxnSiteSkewTest, R_3_2_RcLaterStatementRestart) {
  PrepareKv();
  ASSERT_OK(proxy_->Execute("BEGIN ISOLATION LEVEL READ COMMITTED"));
  ASSERT_RESULT(proxy_->Fetch("SELECT 1"));
  auto changers = JumpHostClock();
  ASSERT_OK(host_->Execute("UPDATE kv SET v = 2 WHERE k = 1"));
  auto v = proxy_->FetchRow<int32_t>("SELECT v FROM kv WHERE k = 1");
  ASSERT_TRUE(v.ok()) << "sqlstate " << SqlState(v);
  ASSERT_EQ(*v, 2);
  ASSERT_OK(proxy_->Execute("COMMIT"));
}

// case: id=R-8-1 kind=1 level=RC context=autocommit node=skew
// An autocommit single-tablet SELECT with no read time restarts locally on the tserver: it sees
// the commit from the other node; no 40001.
TEST_F(PgTxnSiteSkewTest, R_8_1_AutocommitSingleTabletRead) {
  PrepareKv();
  auto changers = JumpHostClock();
  ASSERT_OK(host_->Execute("UPDATE kv SET v = 2 WHERE k = 1"));
  auto v = proxy_->FetchRow<int32_t>("SELECT v FROM kv WHERE k = 1");
  ASSERT_TRUE(v.ok()) << "sqlstate " << SqlState(v);
  ASSERT_EQ(*v, 2);
}

// case: id=R-8-2 kind=23 level=RC node=skew
// A fast-path write with no read time restarts inside WriteQuery: SET v = v + 1 builds on the
// other node's commit; no lost update, no 40001.
TEST_F(PgTxnSiteSkewTest, R_8_2_FastPathIncrementNoLostUpdate) {
  PrepareKv();
  auto changers = JumpHostClock();
  ASSERT_OK(host_->Execute("UPDATE kv SET v = v + 1 WHERE k = 1"));
  auto s = proxy_->Execute("UPDATE kv SET v = v + 1 WHERE k = 1");
  ASSERT_TRUE(s.ok()) << "sqlstate " << SqlState(s);
  ASSERT_EQ(ASSERT_RESULT(host_->FetchRow<int32_t>("SELECT v FROM kv WHERE k = 1")), 3);
}

// case: id=F-9-2 kind=23 level=RC node=relaxed
// The fast-path write returns before the relaxed clamp: the increment builds on the other
// node's commit even with relaxed visibility.
TEST_F(PgTxnSiteSkewTest, F_9_2_RelaxedFastPathIncrementNoLostUpdate) {
  PrepareKv();
  ASSERT_OK(proxy_->Execute("SET yb_read_after_commit_visibility = relaxed"));
  auto changers = JumpHostClock();
  ASSERT_OK(host_->Execute("UPDATE kv SET v = v + 1 WHERE k = 1"));
  auto s = proxy_->Execute("UPDATE kv SET v = v + 1 WHERE k = 1");
  ASSERT_TRUE(s.ok()) << "sqlstate " << SqlState(s);
  ASSERT_EQ(ASSERT_RESULT(host_->FetchRow<int32_t>("SELECT v FROM kv WHERE k = 1")), 3);
}

// case: id=G-11-4 kind=15 level=RC context=autocommit node=skew
// A DO body that ran a non-retriable statement (COPY) and then hits kReadRestart under RC must
// not be re-run: either Restart read required reaches the client, or the read succeeds with the
// committed value; the body never runs twice.
TEST_F(PgTxnSiteSkewTest, G_11_4_DoWithCopyReadRestartNotRerun) {
  PrepareKv("CREATE SEQUENCE s; CREATE TABLE lg (x INT)");
  ASSERT_OK(proxy_->Execute("SET yb_read_after_commit_visibility = strict"));
  const std::string kDo =
      "DO $$ DECLARE x INT; BEGIN PERFORM nextval('s');"
      " EXECUTE 'COPY (SELECT 1) TO ''/dev/null''';"
      " SELECT v INTO x FROM kv WHERE k = 1; INSERT INTO lg VALUES (x); END $$";
  ASSERT_OK(proxy_->Execute(kDo));  // warm-up: nextval returns 1
  ASSERT_OK(host_->Execute("TRUNCATE lg"));
  ASSERT_RESULT(proxy_->FetchRows<int32_t>("SELECT x FROM lg"));
  auto changers = JumpHostClock();
  ASSERT_OK(host_->Execute("UPDATE kv SET v = 2 WHERE k = 1"));
  auto s = proxy_->Execute(kDo);
  LOG(INFO) << "G-11-4 DO: " << s;
  // nextval ran once in the warm-up and once (not twice) in the DO under test.
  ASSERT_EQ(ASSERT_RESULT(proxy_->FetchRow<int64_t>("SELECT nextval('s')")), 3)
      << "DO body re-ran after the read restart";
  auto logged = ASSERT_RESULT(host_->FetchRows<int32_t>("SELECT x FROM lg"));
  if (s.ok()) {
    ASSERT_EQ(logged, std::vector<int32_t>{2});
  } else {
    ASSERT_EQ(SqlState(s), "40001") << s;
    ASSERT_TRUE(logged.empty());
  }
}

// case: id=G-12-2 kind=24 level=RC context=later node=skew
// kReadRestart on a utility tag (FETCH) under RC. RET-1 says the statement is retried; the code
// excludes kReadRestart from the RC carve-out for utility tags. Owner to decide; asserts RET-1.
TEST_F(PgTxnSiteSkewTest, G_12_2_RcFetchReadRestart) {
  PrepareKv();
  ASSERT_OK(proxy_->Execute("BEGIN ISOLATION LEVEL READ COMMITTED"));
  ASSERT_RESULT(proxy_->Fetch("SELECT 1"));
  auto changers = JumpHostClock();
  ASSERT_OK(host_->Execute("UPDATE kv SET v = 2 WHERE k = 1"));
  ASSERT_OK(proxy_->Execute("DECLARE c CURSOR FOR SELECT v FROM kv WHERE k = 1"));
  auto v = proxy_->FetchRow<int32_t>("FETCH ALL FROM c");
  LOG(INFO) << "G-12-2 FETCH: " << (v.ok() ? AsString(*v) : v.status().ToString());
  // TODO(owner to decide): RET-1 vs the RC carve-out that excludes kReadRestart.
  ASSERT_TRUE(v.ok()) << "sqlstate " << SqlState(v);
  ASSERT_EQ(*v, 2);
  ASSERT_OK(proxy_->Execute("COMMIT"));
}

} // namespace yb::pgwrapper
