//--------------------------------------------------------------------------------------------------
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
//--------------------------------------------------------------------------------------------------

#include <chrono>
#include <mutex>

#include "yb/common/common_flags.h"
#include "yb/common/ddl_mode-test-util.h"
#include "yb/integration-tests/external_mini_cluster.h"
#include "yb/yql/pgwrapper/libpq_test_base.h"
#include "yb/yql/pgwrapper/pg_mini_test_base.h"

#include "yb/yql/pggate/ybc_pggate.h"

#include "yb/util/backoff_waiter.h"
#include "yb/util/size_literals.h"

#include "yb/yql/pgwrapper/libpq_utils.h"

DECLARE_int32(heartbeat_interval_ms);
DECLARE_bool(ysql_yb_enable_invalidation_messages);

using std::string;

using namespace std::chrono_literals;

namespace yb::pgwrapper {

class PgHeapSnapshotTest : public PgMiniTestBase {
 public:
  void SetUp() override {
    if (CURRENT_TEST_CASE_AND_TEST_NAME_STR() == "PgHeapSnapshotTest.TestYsqlHeapSnapshotSimple") {
      ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_yb_enable_invalidation_messages) = false;
      // Object locking and concurrent DDL require invalidation messages (see the gflag validator in
      // common_flags.cc), so keep them consistent with the flag disabled above.
      ToggleDDLMode(/* use_legacy = */ true);
    }
    LOG(INFO) << "FLAGS_ysql_yb_enable_invalidation_messages: "
              << FLAGS_ysql_yb_enable_invalidation_messages;
    PgMiniTestBase::SetUp();
  }

 protected:
  auto PgConnect(const std::string& username) {
    auto settings = MakeConnSettings();
    settings.user = username;
    return pgwrapper::PGConnBuilder(settings).Connect();
  }
};

TEST_F(PgHeapSnapshotTest, YB_DISABLE_TEST_IN_SANITIZERS_OR_MAC(TestYsqlHeapSnapshotSimple)) {
  auto conn1 = ASSERT_RESULT(Connect());
  auto conn2 = ASSERT_RESULT(Connect());

  ASSERT_OK(conn1.Execute("CREATE TABLE t1 (k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(conn1.Execute("CREATE TABLE t2 (k INT PRIMARY KEY, v INT)"));

  // Turn on tcmalloc sampling on conn1.
  ASSERT_OK(conn1.Execute("SET yb_tcmalloc_sample_period = '1kB'"));

  // Trigger several cache refreshes by doing DDLs on conn2 followed by a DML on conn1.
  for (int i = 2; i <= 6; i++) {
    ASSERT_OK(conn2.Execute(Format("ALTER TABLE t1 ADD COLUMN v$0 INT", i)));
    // Sleep for 2 heartbeats to ensure that the catalog version has been propagated.
    std::this_thread::sleep_for(FLAGS_heartbeat_interval_ms * 1ms * 2);
    ASSERT_RESULT(conn1.Fetch("SELECT * FROM t2"));
  }

  // Check the YSQL heap snapshot for conn1.
  auto res = ASSERT_RESULT(conn1.Fetch("SELECT * FROM yb_backend_heap_snapshot()"));
  ASSERT_GT(PQntuples(res.get()), 0) << "Expected more than 0 rows from yb_backend_heap_snapshot";

  // Set the sample frequency to 8 bytes for more granular sampling
  ASSERT_OK(conn1.Execute("SET yb_tcmalloc_sample_period = '8B'"));

  // Trigger several cache refreshes by doing DDLs on conn2 followed by a DML on conn1.
  for (int i = 2; i <= 6; i++) {
    ASSERT_OK(conn2.Execute(Format("ALTER TABLE t1 DROP COLUMN v$0", i)));
    // Sleep for 2 heartbeats to ensure that the catalog version has been propagated.
    std::this_thread::sleep_for(FLAGS_heartbeat_interval_ms * 1ms * 2);
    ASSERT_RESULT(conn1.Fetch("SELECT * FROM t2"));
  }

  // Check the YSQL heap snapshot again with the new sampling frequency
  res = ASSERT_RESULT(conn1.Fetch("SELECT * FROM yb_backend_heap_snapshot()"));
  ASSERT_GT(PQntuples(res.get()), 10)
      << "Expected more than 10 rows from yb_backend_heap_snapshot with 8B sampling";

  ASSERT_OK(conn1.Execute("DROP TABLE t1"));
  ASSERT_OK(conn1.Execute("DROP TABLE t2"));
}

TEST_F(PgHeapSnapshotTest, YB_DISABLE_TEST_IN_SANITIZERS_OR_MAC(TCMallocReleaseAfterStatement)) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("SET work_mem = '1GB'"));
  // Sorts about 100 MB in memory and frees it when the statement ends.
  auto page_heap_free_after_sort = [&conn]() -> Result<int64_t> {
    RETURN_NOT_OK(conn.Fetch(
        "SELECT count(*) FROM (SELECT repeat('x', 1000) || i AS s "
        "FROM generate_series(1, 100000) i ORDER BY s) t"));
    return conn.FetchRow<int64_t>("SELECT cached_free_memory FROM yb_heap_stats()");
  };

  // TCMalloc's own lookback defaults.
  ASSERT_OK(conn.Execute("SET yb_tcmalloc_skip_subrelease_short_interval = '60s'"));
  ASSERT_OK(conn.Execute("SET yb_tcmalloc_skip_subrelease_long_interval = '300s'"));
  ASSERT_OK(conn.Execute("SET yb_tcmalloc_release_after_statement = off"));
  const auto free_without_release = ASSERT_RESULT(page_heap_free_after_sort());

  // The lookbacks keep the free pages of partially used hugepages.
  ASSERT_OK(conn.Execute("RESET yb_tcmalloc_release_after_statement"));
  const auto free_with_lookback = ASSERT_RESULT(page_heap_free_after_sort());

  ASSERT_OK(conn.Execute("RESET yb_tcmalloc_skip_subrelease_short_interval"));
  ASSERT_OK(conn.Execute("RESET yb_tcmalloc_skip_subrelease_long_interval"));
  const auto free_with_defaults = ASSERT_RESULT(page_heap_free_after_sort());

  LOG(INFO) << "Page heap free bytes after the sort: " << free_without_release
            << " without the release, " << free_with_lookback << " with the lookbacks, "
            << free_with_defaults << " with the defaults";
  ASSERT_GT(free_without_release, 2_MB);
  ASSERT_GT(free_with_lookback, 1_MB);
  ASSERT_LT(free_with_defaults, 512_KB);
}

TEST_F(PgHeapSnapshotTest, TestYsqlHeapSnapshotPermissions) {
  auto conn1 = ASSERT_RESULT(Connect());

  ASSERT_OK(conn1.Execute("CREATE USER test_user"));

  auto conn2 = ASSERT_RESULT(PgConnect("test_user"));

  auto res = conn2.Fetch("SELECT * FROM yb_backend_heap_snapshot()");
  ASSERT_TRUE(!res.ok()) << "Expected an error when executing yb_backend_heap_snapshot() "
                         << "with insufficient permissions";
}

TEST_F(PgHeapSnapshotTest, TestYsqlLogHeapSnapshot) {
  auto conn1 = ASSERT_RESULT(Connect());
  auto conn2 = ASSERT_RESULT(Connect());

  // Get the backend PID from conn1
  auto pid = ASSERT_RESULT(conn1.FetchRow<PGUint32>("SELECT pg_backend_pid()"));
  ASSERT_GT(pid, 0) << "Expected a valid PID";

  // Call yb_log_backend_heap_snapshot from conn2 targeting conn1's PID
  auto return_value =
      ASSERT_RESULT(conn2.FetchRow<bool>(Format("SELECT yb_log_backend_heap_snapshot($0)", pid)));
  ASSERT_EQ(return_value, true) << "Expected yb_log_backend_heap_snapshot to return true";

  // Test calling with pg_backend_pid()
  return_value = ASSERT_RESULT(
      conn2.FetchRow<bool>(Format("SELECT yb_log_backend_heap_snapshot(pg_backend_pid())")));
  ASSERT_EQ(return_value, true)
      << "Expected yb_log_backend_heap_snapshot to return true when targeting the current process";

  // Also test peak heap snapshot
  return_value = ASSERT_RESULT(
      conn2.FetchRow<bool>(Format("SELECT yb_log_backend_heap_snapshot_peak($0)", pid)));
  ASSERT_EQ(return_value, true) << "Expected yb_log_backend_heap_snapshot_peak to return true";

  // Test with invalid PID
  return_value =
      ASSERT_RESULT(conn2.FetchRow<bool>(Format("SELECT yb_log_backend_heap_snapshot(0)")));
  ASSERT_EQ(return_value, false)
      << "Expected yb_log_backend_heap_snapshot to return false for invalid PID";
}

TEST_F(PgHeapSnapshotTest, TestYsqlLogHeapSnapshotPermissions) {
  // Create superuser connections
  auto conn_superuser1 = ASSERT_RESULT(PgConnect("yugabyte"));
  auto conn_superuser2 = ASSERT_RESULT(PgConnect("yugabyte"));
  auto superuser_pid = ASSERT_RESULT(conn_superuser1.FetchRow<PGUint32>("SELECT pg_backend_pid()"));
  ASSERT_GT(superuser_pid, 0) << "Expected a valid PID";


  // Create test users
  ASSERT_OK(conn_superuser1.Execute("CREATE USER test_user1"));
  ASSERT_OK(conn_superuser1.Execute("CREATE USER test_user2"));

  // Connect as test_user1
  auto conn_test1 = ASSERT_RESULT(PgConnect("test_user1"));
  auto test_user1_pid = ASSERT_RESULT(conn_test1.FetchRow<PGUint32>("SELECT pg_backend_pid()"));
  ASSERT_GT(test_user1_pid, 0) << "Expected a valid PID";

  // Connect as test_user2
  auto conn_test2 = ASSERT_RESULT(PgConnect("test_user2"));
  auto test_user2_pid = ASSERT_RESULT(conn_test2.FetchRow<PGUint32>("SELECT pg_backend_pid()"));
  ASSERT_GT(test_user2_pid, 0) << "Expected a valid PID";

  // Test logging the superuser's heap snapshot with test_user1
  // Should fail due to insufficient permissions
  auto res =
      conn_test1.FetchRow<bool>(Format("SELECT yb_log_backend_heap_snapshot($0)", superuser_pid));

  ASSERT_TRUE(!res.ok()) << "Expected an error when executing yb_log_backend_heap_snapshot() "
                         << "with insufficient permissions";

  // Test logging a superuser's heap snapshot with another superuser backend
  auto return_value = ASSERT_RESULT(conn_superuser2.FetchRow<bool>(
      Format("SELECT yb_log_backend_heap_snapshot($0)", superuser_pid)));
  ASSERT_EQ(return_value, true)
      << "Expected yb_log_backend_heap_snapshot to return true for superuser";

  // Test logging test_user2's heap snapshot with test_user1
  // Should fail due to insufficient permissions
  res = conn_test1.FetchRow<bool>(
    Format("SELECT yb_log_backend_heap_snapshot($0)", test_user2_pid));
  ASSERT_TRUE(!res.ok()) << "Expected an error when executing yb_log_backend_heap_snapshot() "
                         << "on different user's backend";

  // Grant test_user1 superuser privileges
  ASSERT_OK(conn_superuser1.Execute("ALTER USER test_user1 SUPERUSER"));

  // Test logging test_user2's heap snapshot with test_user1 - should succeed now
  res = conn_test1.FetchRow<bool>(
    Format("SELECT yb_log_backend_heap_snapshot($0)", test_user2_pid));
  ASSERT_TRUE(res.ok()) << "Expected success when executing yb_log_backend_heap_snapshot() "
                        << "with same role permissions";
}

// Postgres log lines reach the test only through an external cluster's daemon output.
class PgHeapSnapshotOnGrowthTest : public LibPqTestBase {};

namespace {

// Collects the log lines that contain any of the given substrings. A daemon holds one log
// listener at a time, so a test that watches for several lines at once can't use one LogWaiter
// per line.
class LogLineCollector : public ExternalDaemon::StringListener {
 public:
  LogLineCollector(std::vector<ExternalDaemon*> daemons, std::vector<std::string> substrings)
      : daemons_(std::move(daemons)), substrings_(std::move(substrings)) {
    for (auto* daemon : daemons_) {
      daemon->SetLogListener(this);
    }
  }

  ~LogLineCollector() {
    for (auto* daemon : daemons_) {
      daemon->RemoveLogListener(this);
    }
  }

  void Handle(const GStringPiece& s) override {
    for (const auto& substring : substrings_) {
      if (s.contains(substring)) {
        std::lock_guard lock(mutex_);
        lines_.push_back(s.as_string());
        return;
      }
    }
  }

  std::vector<std::string> LinesContaining(const std::string& substring) const {
    std::lock_guard lock(mutex_);
    std::vector<std::string> result;
    for (const auto& line : lines_) {
      if (line.find(substring) != std::string::npos) {
        result.push_back(line);
      }
    }
    return result;
  }

 private:
  const std::vector<ExternalDaemon*> daemons_;
  const std::vector<std::string> substrings_;
  mutable std::mutex mutex_;
  std::vector<std::string> lines_ GUARDED_BY(mutex_);
};

// Sorts about 160 MB in memory, so the heap grows past 64 MB and 128 MB but not 256 MB. A
// connection's heap starts well below 64 MB, and the sort grows it in steps of at most a few MB,
// so each threshold is logged on its own.
constexpr auto kSort =
    "SELECT count(*) FROM (SELECT repeat('x', 1000) || i AS s "
    "FROM generate_series(1, 150000) i ORDER BY s) t";
constexpr auto kGrowthLog = "logging peak heap snapshot of PID";
constexpr auto kProfileLog = "Heap Profile:";
constexpr auto kOnDemandLog = "logging heap snapshot of PID";

}  // namespace

TEST_F(PgHeapSnapshotOnGrowthTest, YB_DISABLE_TEST_IN_SANITIZERS_OR_MAC(LogOnEachDoubling)) {
  const auto timeout = 60s * kTimeMultiplier;
  auto* ts = cluster_->tablet_server(0);
  LogLineCollector collector({ts}, {kGrowthLog, kProfileLog, kOnDemandLog});

  auto conn = ASSERT_RESULT(ConnectToTs(*ts));
  ASSERT_OK(conn.Execute("SET work_mem = '1GB'"));
  ASSERT_OK(conn.Execute("SET yb_log_heap_snapshot_on_growth_threshold = '64MB'"));
  ASSERT_RESULT(conn.Fetch(kSort));
  ASSERT_OK(WaitFor(
      [&collector] { return collector.LinesContaining(kProfileLog).size() >= 2; }, timeout,
      "Two heap profiles logged"));
  auto growth_lines = collector.LinesContaining(kGrowthLog);
  ASSERT_EQ(growth_lines.size(), 2) << AsString(growth_lines);
  ASSERT_STR_CONTAINS(
      growth_lines[0], "crossing the 65536 KB threshold; next threshold 131072 KB, baseline ");
  ASSERT_STR_CONTAINS(
      growth_lines[1], "crossing the 131072 KB threshold; next threshold 262144 KB, baseline ");

  // The same peak again is not a new high, so nothing more is logged. The on-demand snapshot is
  // a barrier: the backend logs in order, so a repeated growth log would come before it.
  ASSERT_RESULT(conn.Fetch(kSort));
  ASSERT_RESULT(conn.Fetch("SELECT yb_log_backend_heap_snapshot(pg_backend_pid())"));
  ASSERT_OK(WaitFor(
      [&collector] { return !collector.LinesContaining(kOnDemandLog).empty(); }, timeout,
      "On-demand heap snapshot logged"));
  growth_lines = collector.LinesContaining(kGrowthLog);
  ASSERT_EQ(growth_lines.size(), 2) << AsString(growth_lines);
}

// The rate limit is per node, so all connections go to the same tserver.
TEST_F(PgHeapSnapshotOnGrowthTest,
       YB_DISABLE_TEST_IN_SANITIZERS_OR_MAC(RateLimitAcrossBackends)) {
  const auto timeout = 60s * kTimeMultiplier;
  auto* ts = cluster_->tablet_server(0);
  LogLineCollector collector({ts}, {kGrowthLog, kOnDemandLog});
  auto connect = [this, ts](const std::string& interval) -> Result<PGConn> {
    auto conn = VERIFY_RESULT(ConnectToTs(*ts));
    RETURN_NOT_OK(conn.Execute("SET work_mem = '1GB'"));
    RETURN_NOT_OK(conn.Execute("SET yb_log_heap_snapshot_on_growth_threshold = '64MB'"));
    RETURN_NOT_OK(
        conn.ExecuteFormat("SET yb_log_heap_snapshot_on_growth_interval = '$0'", interval));
    return conn;
  };
  auto wait_for_growth_lines = [&collector, timeout](size_t count) {
    return WaitFor(
        [&collector, count] { return collector.LinesContaining(kGrowthLog).size() >= count; },
        timeout, Format("$0 growth snapshots logged", count));
  };

  // The first backend to cross each level logs it.
  auto conn1 = ASSERT_RESULT(connect("1h"));
  ASSERT_RESULT(conn1.Fetch(kSort));
  ASSERT_OK(wait_for_growth_lines(2));

  // A second backend crossing the same levels within the interval logs nothing. The on-demand
  // snapshot is a barrier: the backend logs in order, so a growth log would come before it.
  auto conn2 = ASSERT_RESULT(connect("1h"));
  ASSERT_RESULT(conn2.Fetch(kSort));
  ASSERT_RESULT(conn2.Fetch("SELECT yb_log_backend_heap_snapshot(pg_backend_pid())"));
  ASSERT_OK(WaitFor(
      [&collector] { return !collector.LinesContaining(kOnDemandLog).empty(); }, timeout,
      "On-demand heap snapshot logged"));
  ASSERT_EQ(collector.LinesContaining(kGrowthLog).size(), 2);

  // Once the interval has passed, the next backend logs again and reports the crossing that
  // the second backend skipped.
  SleepFor(2s);
  auto conn3 = ASSERT_RESULT(connect("1s"));
  ASSERT_RESULT(conn3.Fetch(kSort));
  ASSERT_OK(wait_for_growth_lines(4));
  const auto growth_lines = collector.LinesContaining(kGrowthLog);
  ASSERT_EQ(growth_lines.size(), 4) << AsString(growth_lines);
  for (size_t i : {0, 1}) {
    ASSERT_STR_CONTAINS(growth_lines[i], "skipped since it was last logged: 0");
  }
  ASSERT_STR_CONTAINS(growth_lines[2], "crossing the 65536 KB threshold");
  ASSERT_STR_CONTAINS(growth_lines[2], "skipped since it was last logged: 1");
  ASSERT_STR_CONTAINS(growth_lines[3], "crossing the 131072 KB threshold");
  ASSERT_STR_CONTAINS(growth_lines[3], "skipped since it was last logged: 1");
}

// A client backend logs nothing during connection startup, and its first level is at least twice
// the heap it has after startup, so expected startup memory such as catalog preload doesn't log on
// every connection.
TEST_F(PgHeapSnapshotOnGrowthTest,
       YB_DISABLE_TEST_IN_SANITIZERS_OR_MAC(StartFromStartupBaseline)) {
  const auto timeout = 60s * kTimeMultiplier;
  auto* ts = cluster_->tablet_server(0);
  LogLineCollector collector({ts}, {kGrowthLog});

  // Set in the startup packet, a 1 MB threshold would have startup itself cross several levels.
  auto conn = ASSERT_RESULT(ConnectUsingString(Format(
      "host=$0 port=$1 dbname=yugabyte user=$2 "
      "options='-c yb_log_heap_snapshot_on_growth_threshold=1MB "
      "-c yb_log_heap_snapshot_on_growth_interval=0'",
      ts->bind_host(), ts->ysql_port(), PGConnSettings::kDefaultUser)));
  ASSERT_OK(conn.Execute("SET work_mem = '1GB'"));
  ASSERT_RESULT(conn.Fetch(kSort));
  ASSERT_OK(WaitFor(
      [&collector] { return !collector.LinesContaining(kGrowthLog).empty(); }, timeout,
      "Growth snapshot logged"));

  const auto kb_after = [](const std::string& line, const std::string& prefix) {
    const auto pos = line.find(prefix);
    return pos == std::string::npos ? -1 : std::stoll(line.substr(pos + prefix.size()));
  };
  const auto first = collector.LinesContaining(kGrowthLog).front();
  const auto baseline_kb = kb_after(first, "baseline ");
  const auto crossed_kb = kb_after(first, "crossing the ");
  ASSERT_GT(baseline_kb, 1024) << first;
  ASSERT_GE(crossed_kb, 2 * baseline_kb) << first;
  ASSERT_LE(crossed_kb, 2 * baseline_kb + 1) << first;
}

}  // namespace yb::pgwrapper
