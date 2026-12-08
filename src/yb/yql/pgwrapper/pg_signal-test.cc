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
#include <sys/syscall.h>
#include <unistd.h>

#include <filesystem>
#include <fstream>
#include <string>

#include "yb/integration-tests/external_mini_cluster.h"

#include "yb/util/errno.h"
#include "yb/util/test_util.h"
#include "yb/util/tsan_util.h"

#include "yb/yql/pgwrapper/libpq_test_base.h"
#include "yb/yql/pgwrapper/libpq_utils.h"

using namespace std::literals;

namespace yb::pgwrapper {

namespace {

constexpr auto kSignalThreadName = "yb_sig_test";

Result<pid_t> FindThread(pid_t pid, const std::string& name) {
  const auto task_dir = std::filesystem::path(Format("/proc/$0/task", pid));
  for (const auto& entry : std::filesystem::directory_iterator(task_dir)) {
    std::ifstream comm_file(entry.path() / "comm");
    std::string comm;
    std::getline(comm_file, comm);
    if (comm.starts_with(name)) {
      return std::stoi(entry.path().filename().string());
    }
  }
  return STATUS_FORMAT(NotFound, "No thread named $0 in process $1", name, pid);
}

} // namespace

class PgSignalTest : public LibPqTestBase {
 protected:
  int GetNumTabletServers() const override { return 1; }

  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    LibPqTestBase::UpdateMiniClusterOptions(options);
    options->replication_factor = 1;
    options->extra_tserver_flags.push_back("--TEST_ysql_start_signal_accepting_thread=true");
  }
};

// Postgres signal handlers must run on the backend's main thread: die(), for one, aborts the
// process when it runs anywhere else. Delivers SIGTERM to another thread of a backend that leaves
// it unblocked, and checks that the backend terminates normally and reports the real sender.
TEST_F(PgSignalTest, YB_DISABLE_TEST_ON_MACOS(SignalOnNonMainThread)) {
  auto conn = ASSERT_RESULT(Connect());
  auto bystander = ASSERT_RESULT(Connect());
  const pid_t pid = ASSERT_RESULT(conn.FetchRow<PGUint32>("SELECT pg_backend_pid()"));
  const auto tid = ASSERT_RESULT(FindThread(pid, kSignalThreadName));

  // die() logs this detail on the main thread after the "terminating connection due to
  // administrator command" FATAL. It names the test process only if forwarding kept the sender.
  LogWaiter sender_waiter(cluster_->tablet_server(0), Format("Signal sent by PID $0,", getpid()));
  ASSERT_EQ(syscall(SYS_tgkill, pid, tid, SIGTERM), 0) << ErrnoToString(errno);
  ASSERT_OK(sender_waiter.WaitFor(10s * kTimeMultiplier));

  ASSERT_NOK(conn.FetchRow<int32_t>("SELECT 1"));
  // A backend crash makes the postmaster terminate every other backend too.
  ASSERT_RESULT(bystander.FetchRow<int32_t>("SELECT 1"));
}

} // namespace yb::pgwrapper
