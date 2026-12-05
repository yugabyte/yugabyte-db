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

#include <dlfcn.h>
#include <sched.h>

#include <chrono>

#include "yb/common/common_flags.h"
#include "yb/common/ddl_mode-test-util.h"
#include "yb/yql/pgwrapper/pg_mini_test_base.h"

#include "yb/yql/pggate/ybc_pggate.h"

#include "yb/util/env.h"
#include "yb/util/faststring.h"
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

// The tserver is started the way the launchers start it on glibc with rseq: with
// glibc.pthread.rseq=0, which gives TCMalloc rseq and per-CPU caches.
class PgTCMallocCacheModeTest : public PgMiniTestBase {
 protected:
  void SetUp() override {
    if (const char* tunables = getenv("GLIBC_TUNABLES")) {
      saved_tunables_ = tunables;
    }
    setenv("GLIBC_TUNABLES", "glibc.pthread.rseq=0", /* overwrite = */ 1);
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

  struct BackendCacheStats {
    bool environ_has_rseq_tunable;
    // Free bytes in TCMalloc's front-end caches and central free lists after the statement ran on
    // each CPU.
    std::vector<int64_t> cache_free;
  };

  // Moves one backend across `cpus`, as the scheduler would, running an allocation-heavy statement
  // on each.
  Result<BackendCacheStats> RunOnEachCpu(const std::vector<int>& cpus) {
    auto conn = VERIFY_RESULT(Connect());
    RETURN_NOT_OK(conn.Execute("SET work_mem = '256MB'"));
    const auto pid = VERIFY_RESULT(conn.FetchRow<int32_t>("SELECT pg_backend_pid()"));

    BackendCacheStats stats;
    faststring proc_environ;
    RETURN_NOT_OK(
        ReadFileToString(Env::Default(), Format("/proc/$0/environ", pid), &proc_environ));
    stats.environ_has_rseq_tunable =
        proc_environ.ToString().find("glibc.pthread.rseq") != std::string::npos;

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
      stats.cache_free.push_back(VERIFY_RESULT(conn.FetchRow<int64_t>(
          "SELECT total_heap_requested - total_heap_allocation - cached_free_memory "
          "FROM yb_heap_stats()")));
    }
    return stats;
  }

  std::optional<std::string> saved_tunables_;
};

TEST_F(PgTCMallocCacheModeTest, YB_DISABLE_TEST_IN_SANITIZERS_OR_MAC(PerThreadCachesByDefault)) {
  // Without rseq in glibc, TCMalloc uses per-thread caches either way, and only the environment can
  // be checked.
  const auto* rseq_size = static_cast<const unsigned int*>(dlsym(RTLD_DEFAULT, "__rseq_size"));
  std::vector<int> cpus;
  if (rseq_size) {
    cpu_set_t allowed;
    ASSERT_EQ(sched_getaffinity(0, sizeof(allowed), &allowed), 0);
    for (int cpu = 0; cpu < CPU_SETSIZE && cpus.size() < 8; ++cpu) {
      if (CPU_ISSET(cpu, &allowed)) {
        cpus.push_back(cpu);
      }
    }
    if (cpus.size() < 4) {
      LOG(INFO) << "Only " << cpus.size() << " CPUs, not checking the caches";
      cpus.clear();
    }
  } else {
    LOG(INFO) << "glibc does not register rseq, not checking the caches";
  }

  auto per_thread = ASSERT_RESULT(RunOnEachCpu(cpus));
  LOG(INFO) << "Cache free bytes with per-thread caches: " << AsString(per_thread.cache_free);
  ASSERT_FALSE(per_thread.environ_has_rseq_tunable);
  if (!cpus.empty()) {
    ASSERT_LT(per_thread.cache_free.back() - per_thread.cache_free.front(), 1_MB);
  }

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_tcmalloc_per_cpu_caches) = true;
  ASSERT_OK(RestartPostgres());
  auto per_cpu = ASSERT_RESULT(RunOnEachCpu(cpus));
  LOG(INFO) << "Cache free bytes with per-CPU caches: " << AsString(per_cpu.cache_free);
  ASSERT_TRUE(per_cpu.environ_has_rseq_tunable);
  // Checks that the workload shows the problem: each statement leaves about 1 MB in the cache of
  // the CPU it ran on.
  if (!cpus.empty()) {
    ASSERT_GT(per_cpu.cache_free.back() - per_cpu.cache_free.front(),
              static_cast<int64_t>((cpus.size() - 1) * 512_KB));
  }
}

}  // namespace yb::pgwrapper
