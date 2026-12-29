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

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "yb/util/backoff_waiter.h"
#include "yb/util/env_util.h"
#include "yb/util/monotime.h"
#include "yb/util/path_util.h"
#include "yb/util/subprocess.h"
#include "yb/util/test_macros.h"
#include "yb/util/test_util.h"
#include "yb/util/tsan_util.h"

#include "yb/yql/pgwrapper/libpq_test_base.h"
#include "yb/yql/pgwrapper/libpq_utils.h"
#include "yb/yql/pgwrapper/pg_mini_test_base.h"

using namespace std::chrono_literals;

namespace yb::pgwrapper {

class PgCoverageTest : public PgMiniTestBase {
 protected:
  size_t NumTabletServers() override { return 1; }

  void SetUp() override {
#if !defined(YB_COVERAGE) || !defined(__clang__)
    GTEST_SKIP() << "Coverage dumps exist only in the cov build type";
#endif
    profile_dir_ = GetTestPath("profiles");
    std::filesystem::create_directories(profile_dir_);
    // Postgres inherits this; the test process read its own copy at startup and keeps it.
    setenv("LLVM_PROFILE_FILE", (profile_dir_ + "/%p-%4m.profraw").c_str(), /* overwrite */ 1);
    PgMiniTestBase::SetUp();
  }

  bool HasProfileOfProcess(int pid) const {
    const auto prefix = std::to_string(pid) + "-";
    for (const auto& entry : std::filesystem::directory_iterator(profile_dir_)) {
      if (entry.path().filename().string().starts_with(prefix)) {
        return true;
      }
    }
    return false;
  }

  std::string profile_dir_;
};

// A backend that stays connected must write its coverage periodically, so that a crash or SIGKILL
// does not lose everything it ran since it connected.
TEST_F(PgCoverageTest, IdleBackendWritesCoverage) {
  auto conn = ASSERT_RESULT(Connect());
  const auto pid = ASSERT_RESULT(conn.FetchRow<int32_t>("SELECT pg_backend_pid()"));
  ASSERT_FALSE(HasProfileOfProcess(pid));
  ASSERT_OK(WaitFor(
      [this, pid] { return HasProfileOfProcess(pid); }, 90s * kTimeMultiplier,
      "connected backend writes its coverage"));
}

// Runs the daemons as separate processes with LLVM_PROFILE_FILE unset and reads their raw profiles
// through merge_coverage.sh.
class PgCoverageReportTest : public LibPqTestBase {
 protected:
  void SetUp() override {
#if !defined(YB_COVERAGE) || !defined(__clang__) || !defined(__linux__)
    GTEST_SKIP() << "merge_coverage.sh reads only the ELF objects of a cov build";
#endif
    unsetenv("LLVM_PROFILE_FILE");
    // The default file pattern is relative, and the daemons inherit the working directory.
    working_dir_ = GetTestPath("working_dir");
    std::filesystem::create_directories(working_dir_);
    std::filesystem::current_path(working_dir_);
    start_time_ = MonoTime::Now();
    LibPqTestBase::SetUp();
    pg_data_dir_ = JoinPathSegments(pg_ts->GetRootDir(), "pg_data");
  }

  int GetNumTabletServers() const override { return 1; }

  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    options->replication_factor = 1;
    options->enable_ysql_conn_mgr = true;
  }

  // Source files with at least one executed line.
  Result<std::set<std::string>> CoveredFiles(const std::vector<std::string>& profile_dirs) {
    const auto report_dir = GetTestPath("report");
    std::vector<std::string> argv{
        JoinPathSegments(
            env_util::GetRootDir("build-support"), "build-support/coverage/merge_coverage.sh"),
        env_util::GetRootDir("bin"), report_dir};
    argv.insert(argv.end(), profile_dirs.begin(), profile_dirs.end());
    RETURN_NOT_OK(Subprocess::Call(argv));

    std::set<std::string> result;
    std::ifstream lcov(JoinPathSegments(report_dir, "coverage.lcov"));
    std::string source_file;
    for (std::string line; std::getline(lcov, line);) {
      if (line.starts_with("SF:")) {
        source_file = line.substr(3);
      } else if (line.starts_with("LH:") && line != "LH:0") {
        result.insert(source_file);
      }
    }
    return result;
  }

  static bool HasFile(const std::set<std::string>& files, const std::string& suffix) {
    return std::ranges::any_of(files, [&](const auto& file) { return file.ends_with(suffix); });
  }

  bool IsConnMgrCovered() {
    const auto files = CoveredFiles({pg_data_dir_});
    return files.ok() && HasFile(*files, "/src/odyssey/sources/system.c");
  }

  MonoTime start_time_;
  std::string working_dir_;
  std::string pg_data_dir_;
};

// Raw profiles are also collected from clusters that keep running, so no daemon is stopped here.
TEST_F(PgCoverageReportTest, RunningClusterCoversEveryComponent) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t (k INT PRIMARY KEY)"));
  ASSERT_OK(conn.Execute("INSERT INTO t VALUES (1)"));
  ASSERT_OK(WaitFor(
      [this] { return IsConnMgrCovered(); }, 180s * kTimeMultiplier,
      "running connection manager writes its coverage"));

  const auto covered = ASSERT_RESULT(CoveredFiles({working_dir_, pg_data_dir_}));
  for (const auto* file : {
           "/src/yb/cdc/cdc_service.cc",
           "/src/yb/client/client.cc",
           "/src/yb/consensus/raft_consensus.cc",
           "/src/yb/docdb/docdb.cc",
           "/src/yb/master/catalog_manager.cc",
           "/src/yb/rocksdb/db/db_impl.cc",
           "/src/yb/rpc/messenger.cc",
           "/src/yb/tablet/tablet.cc",
           "/src/yb/tserver/tablet_server.cc",
           "/src/yb/util/mem_tracker.cc",
           "/initdb.c",
       }) {
    EXPECT_TRUE(HasFile(covered, file)) << file << " is not covered";
  }
  // Here only yb-master and yb-tserver load this library. Its source files are not proof: the
  // postgres executable contains them too.
  EXPECT_TRUE(std::filesystem::exists(
      JoinPathSegments(GetTestPath("report"), "report/libyb_pgbackend.so.txt")));
  for (const auto& dir : {working_dir_, pg_data_dir_}) {
    EXPECT_FALSE(std::filesystem::exists(JoinPathSegments(dir, "default.profraw"))) << dir;
  }
}

// The connection manager gets SIGINT when its tablet server dies and skips the exit handlers.
TEST_F(PgCoverageReportTest, StoppedConnMgrWritesCoverage) {
  ASSERT_OK(Connect());
  pg_ts->Shutdown();
  ASSERT_LT(MonoTime::Now() - start_time_, 60s)
      << "The periodic dump may have run, so this run cannot check the dump at exit";
  ASSERT_OK(WaitFor(
      [this] { return IsConnMgrCovered(); }, 180s * kTimeMultiplier,
      "stopped connection manager writes its coverage"));
}

}  // namespace yb::pgwrapper
