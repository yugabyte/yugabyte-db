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

#ifdef __linux__
#include <sched.h>
#include <sys/utsname.h>
#endif

#include <chrono>
#include <fstream>
#include <tuple>

#include "yb/common/common_flags.h"
#include "yb/common/ddl_mode-test-util.h"
#include "yb/yql/pgwrapper/pg_mini_test_base.h"

#include "yb/yql/pggate/ybc_pggate.h"

#include "yb/util/size_literals.h"
#include "yb/util/status_format.h"
#include "yb/util/tostring.h"

#include "yb/yql/pgwrapper/libpq_utils.h"

DECLARE_int32(heartbeat_interval_ms);
DECLARE_bool(ysql_yb_enable_invalidation_messages);
DECLARE_bool(ysql_tcmalloc_per_cpu_caches);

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

// The CPU-affinity APIs used below are Linux-only.
#ifdef __linux__

namespace {

// Same check as kernel_breaks_tcmalloc_rseq in bin/yugabyted and yb-server-exec.sh.j2: kernels
// 6.19.0 through 7.0.13 break TCMalloc's own rseq registration (google/tcmalloc#292), so
// glibc.pthread.rseq=0 must not be set there.
bool KernelBreaksTCMallocRseq() {
  struct utsname uts;
  if (uname(&uts) != 0) {
    return false;
  }
  std::string release = uts.release;
  // Ubuntu's release (e.g. 7.0.0-14-generic) hides the upstream patch level, which is the last
  // field of /proc/version_signature.
  std::ifstream signature("/proc/version_signature");
  std::string line;
  if (std::getline(signature, line)) {
    auto pos = line.find_last_of(' ');
    release = pos == std::string::npos ? line : line.substr(pos + 1);
  }
  int major = 0, minor = 0, patch = 0;
  if (sscanf(release.c_str(), "%d.%d.%d", &major, &minor, &patch) != 3) {
    return false;
  }
  const auto version = std::make_tuple(major, minor, patch);
  return std::make_tuple(6, 19, 0) <= version && version <= std::make_tuple(7, 0, 13);
}

}  // namespace

// glibc.pthread.rseq=0 is how tserver launchers give TCMalloc per-CPU caches on glibc that
// registers rseq itself. It is appended here, as the launchers do, so that the per-CPU run below
// gets per-CPU caches on any glibc. Where the launchers would not set it, the per-CPU run is
// skipped.
class PgTCMallocCacheModeTest : public PgMiniTestBase {
 protected:
  void SetUp() override {
    std::string tunables;
    if (const char* value = getenv("GLIBC_TUNABLES")) {
      saved_tunables_ = tunables = value;
    }
    if (tunables.find("glibc.pthread.rseq=") != std::string::npos) {
      // An explicit setting is the operator's call; keep it.
      if (tunables.find("glibc.pthread.rseq=0") == std::string::npos) {
        per_cpu_skip_reason_ = "GLIBC_TUNABLES=" + tunables + " does not set rseq=0";
      }
    } else if (KernelBreaksTCMallocRseq()) {
      per_cpu_skip_reason_ = "kernel breaks TCMalloc's rseq registration";
    } else {
      setenv("GLIBC_TUNABLES",
             (tunables.empty() ? "" : tunables + ":").append("glibc.pthread.rseq=0").c_str(),
             /* overwrite = */ 1);
    }
    PgMiniTestBase::SetUp();
  }

  void DoTearDown() override {
    PgMiniTestBase::DoTearDown();
    if (saved_tunables_) {
      setenv("GLIBC_TUNABLES", saved_tunables_->c_str(), /* overwrite = */ 1);
    } else {
      unsetenv("GLIBC_TUNABLES");
    }
  }

  // Moves one backend across `cpus`, as the scheduler would, running an allocation-heavy statement
  // on each. Returns the free bytes in TCMalloc's front-end caches and central free lists after
  // each statement.
  Result<std::vector<int64_t>> RunOnEachCpu(const std::vector<int>& cpus) {
    auto conn = VERIFY_RESULT(Connect());
    RETURN_NOT_OK(conn.Execute("SET work_mem = '256MB'"));
    const auto pid = VERIFY_RESULT(conn.FetchRow<int32_t>("SELECT pg_backend_pid()"));
    std::vector<int64_t> cache_free;
    for (auto cpu : cpus) {
      cpu_set_t cpu_set;
      CPU_ZERO(&cpu_set);
      CPU_SET(cpu, &cpu_set);
      SCHECK_EQ(sched_setaffinity(pid, sizeof(cpu_set), &cpu_set), 0, IllegalState,
                Format("sched_setaffinity failed: $0", strerror(errno)));
      // Sorts 200k strings of 64 sizes.
      RETURN_NOT_OK(conn.Fetch(
          "SELECT count(*) FROM (SELECT repeat('x', (i % 64) * 16) || i AS s "
          "FROM generate_series(1, 200000) i ORDER BY s) t"));
      cache_free.push_back(VERIFY_RESULT(conn.FetchRow<int64_t>(
          "SELECT total_heap_requested - total_heap_allocation - cached_free_memory "
          "FROM yb_heap_stats()")));
    }
    return cache_free;
  }

  std::optional<std::string> saved_tunables_;
  // Set when the postmaster cannot get per-CPU caches.
  std::string per_cpu_skip_reason_;
};

TEST_F(PgTCMallocCacheModeTest, YB_DISABLE_TEST_IN_SANITIZERS_OR_MAC(PerThreadCachesByDefault)) {
  std::vector<int> cpus;
  cpu_set_t allowed;
  ASSERT_EQ(sched_getaffinity(0, sizeof(allowed), &allowed), 0);
  for (int cpu = 0; cpu < CPU_SETSIZE && cpus.size() < 8; ++cpu) {
    if (CPU_ISSET(cpu, &allowed)) {
      cpus.push_back(cpu);
    }
  }
  if (cpus.size() < 4) {
    GTEST_SKIP() << "Needs 4 CPUs, has " << cpus.size();
  }

  auto per_thread = ASSERT_RESULT(RunOnEachCpu(cpus));
  LOG(INFO) << "Cache free bytes with per-thread caches: " << AsString(per_thread);
  ASSERT_LT(per_thread.back() - per_thread.front(), static_cast<int64_t>(1_MB));

  if (!per_cpu_skip_reason_.empty()) {
    GTEST_SKIP() << "Skipping the per-CPU run: " << per_cpu_skip_reason_;
  }

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_tcmalloc_per_cpu_caches) = true;
  ASSERT_OK(RestartPostgres());
  auto per_cpu = ASSERT_RESULT(RunOnEachCpu(cpus));
  LOG(INFO) << "Cache free bytes with per-CPU caches: " << AsString(per_cpu);
  // Checks that the workload shows the problem: each statement leaves about 1 MB in the cache of
  // the CPU it ran on.
  ASSERT_GT(per_cpu.back() - per_cpu.front(), static_cast<int64_t>((cpus.size() - 1) * 512_KB));
}

#endif // __linux__

}  // namespace yb::pgwrapper
