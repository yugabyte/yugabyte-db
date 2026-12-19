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

// Postgres signal handlers must run on a backend's main thread: die(), for one, aborts the process
// when it runs anywhere else, and a crashed backend can make the postmaster terminate every other
// backend too. With --TEST_ysql_start_signal_accepting_thread, every backend has a thread named
// yb_sig_test that leaves the postgres signals unblocked, standing in for threads that libraries
// start on demand (#37265). These tests deliver signals to that thread and check that the handler
// runs on the main thread instead.

#include <signal.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <unordered_set>
#include <vector>

#include "yb/gutil/strings/join.h"

#include "yb/integration-tests/external_mini_cluster.h"

#include "yb/util/backoff_waiter.h"
#include "yb/util/env.h"
#include "yb/util/errno.h"
#include "yb/util/scope_exit.h"
#include "yb/util/stol_utils.h"
#include "yb/util/string_trim.h"
#include "yb/util/test_thread_holder.h"
#include "yb/util/test_util.h"
#include "yb/util/tsan_util.h"

#include "yb/yql/pgwrapper/libpq_test_base.h"
#include "yb/yql/pgwrapper/libpq_utils.h"

using namespace std::literals;

namespace yb::pgwrapper {

namespace {

constexpr auto kSignalThreadName = "yb_sig_test";
constexpr auto kSleepQuery = "SELECT pg_sleep(600)";

std::string ReadProcLine(const std::string& path, std::string_view key) {
  std::ifstream file(path);
  std::string line;
  while (std::getline(file, line)) {
    if (line.starts_with(key)) {
      return util::TrimStr(line.substr(key.size()));
    }
  }
  return "";
}

Result<pid_t> FindThread(pid_t pid, const std::string& name) {
  const auto task_dir = Format("/proc/$0/task", pid);
  for (const auto& tid : VERIFY_RESULT(Env::Default()->GetChildren(task_dir, ExcludeDots::kTrue))) {
    std::ifstream comm_file(Format("$0/$1/comm", task_dir, tid));
    std::string comm;
    std::getline(comm_file, comm);
    if (comm.starts_with(name)) {
      return CheckedStoInt<pid_t>(tid);
    }
  }
  return STATUS_FORMAT(NotFound, "No thread named $0 in process $1", name, pid);
}

// Whether thread tid of process pid has sig blocked, from SigBlk in /proc.
Result<bool> ThreadBlocks(pid_t pid, pid_t tid, int sig) {
  const auto value = ReadProcLine(Format("/proc/$0/task/$1/status", pid, tid), "SigBlk:");
  SCHECK(!value.empty(), NotFound, Format("No SigBlk for thread $0 of process $1", tid, pid));
  return (VERIFY_RESULT(CheckedStoull(value, 16)) >> (sig - 1)) & 1;
}

// The children of process ppid, from /proc/<pid>/stat.
Result<std::unordered_set<pid_t>> ChildProcesses(pid_t ppid) {
  std::unordered_set<pid_t> result;
  for (const auto& name : VERIFY_RESULT(Env::Default()->GetChildren("/proc", ExcludeDots::kTrue))) {
    auto pid = CheckedStoInt<pid_t>(name);
    if (!pid.ok()) {
      continue;
    }
    std::ifstream stat_file(Format("/proc/$0/stat", name));
    std::string stat;
    std::getline(stat_file, stat);
    // The comm field is in parentheses and may contain spaces; the parent PID is the second field
    // after it.
    const auto comm_end = stat.rfind(')');
    if (comm_end == std::string::npos) {
      continue;
    }
    std::istringstream rest(stat.substr(comm_end + 1));
    std::string state;
    pid_t parent = 0;
    rest >> state >> parent;
    if (parent == ppid) {
      result.insert(*pid);
    }
  }
  return result;
}

Result<pid_t> ParentProcess(pid_t pid) {
  const auto value = ReadProcLine(Format("/proc/$0/status", pid), "PPid:");
  SCHECK(!value.empty(), NotFound, Format("No PPid for process $0", pid));
  return CheckedStoInt<pid_t>(value);
}

Result<uint64_t> VoluntarySwitches(pid_t pid, pid_t tid) {
  const auto value =
      ReadProcLine(Format("/proc/$0/task/$1/status", pid, tid), "voluntary_ctxt_switches:");
  SCHECK(!value.empty(), NotFound, Format("No context switches for thread $0", tid));
  return CheckedStoull(value);
}

// A backend that runs a handler on the wrong thread can hang instead of dying, and so can the
// client waiting on it. Killing it on failure lets the test fail instead of running into the test
// timeout. Declare after the TestThreadHolder whose thread waits, so that this runs first.
auto KillOnFailure(pid_t pid) {
  return ScopeExit([pid] {
    if (testing::Test::HasFailure()) {
      kill(pid, SIGKILL);
    }
  });
}

Status SendToThread(pid_t pid, pid_t tid, int sig) {
  if (syscall(SYS_tgkill, pid, tid, sig) != 0) {
    return STATUS_FROM_ERRNO(Format("tgkill($0, $1, $2)", pid, tid, sig), errno);
  }
  return Status::OK();
}

// Collects every log line of a daemon while it is alive.
class LogCollector : public ExternalDaemon::StringListener {
 public:
  explicit LogCollector(ExternalDaemon* daemon) : daemon_(daemon) {
    daemon_->SetLogListener(this);
  }

  ~LogCollector() {
    daemon_->RemoveLogListener(this);
  }

  void Handle(const GStringPiece& s) override {
    std::string_view line(s.data(), s.size());
    while (line.ends_with('\n')) {
      line.remove_suffix(1);
    }
    std::lock_guard lock(mutex_);
    lines_.emplace_back(line);
  }

  std::vector<std::string> lines() const {
    std::lock_guard lock(mutex_);
    return lines_;
  }

 private:
  ExternalDaemon* const daemon_;
  mutable std::mutex mutex_;
  std::vector<std::string> lines_;
};

} // namespace

class PgSignalTest : public LibPqTestBase {
 protected:
  int GetNumTabletServers() const override { return 1; }

  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    LibPqTestBase::UpdateMiniClusterOptions(options);
    options->replication_factor = 1;
    options->extra_tserver_flags.push_back("--TEST_ysql_start_signal_accepting_thread=true");
    // By default the postmaster cleans up after a crashed client backend that holds no locks and
    // keeps the others running, which would hide a crash from CheckNoCrash().
    options->extra_tserver_flags.push_back("--yb_pg_terminate_child_backend=true");
  }

  Result<pid_t> BackendPid(PGConn& conn) {
    return static_cast<pid_t>(VERIFY_RESULT(conn.FetchRow<PGUint32>("SELECT pg_backend_pid()")));
  }

  // Waits until the backend with the given pid runs kSleepQuery.
  Status WaitForSleep(PGConn& observer, pid_t pid) {
    return LoggedWaitFor(
        [&observer, pid]() -> Result<bool> {
          return VERIFY_RESULT(observer.FetchRow<PGUint64>(Format(
              "SELECT COUNT(*) FROM pg_stat_activity WHERE pid = $0 AND state = 'active' "
              "AND query = '$1'", pid, kSleepQuery))) > 0;
        },
        30s * kTimeMultiplier, Format("Backend $0 runs $1", pid, kSleepQuery));
  }

  // A backend crash makes the postmaster terminate every other backend, bystander included.
  void CheckNoCrash(PGConn& bystander) {
    ASSERT_RESULT(bystander.FetchRow<int32_t>("SELECT 1"));
  }
};

// SIGTERM to a non-main thread terminates the backend as if it had reached the main thread, and
// die() still reports the real sender.
TEST_F(PgSignalTest, SignalOnNonMainThread) {
  auto conn = ASSERT_RESULT(Connect());
  auto bystander = ASSERT_RESULT(Connect());
  const auto pid = ASSERT_RESULT(BackendPid(conn));
  const auto tid = ASSERT_RESULT(FindThread(pid, kSignalThreadName));

  // ProcessInterrupts() logs this detail with the "terminating connection due to administrator
  // command" FATAL. It names the test process only if forwarding kept the sender.
  LogWaiter sender_waiter(cluster_->tablet_server(0), Format("Signal sent by PID $0,", getpid()));
  ASSERT_OK(SendToThread(pid, tid, SIGTERM));
  ASSERT_OK(sender_waiter.WaitFor(10s * kTimeMultiplier));

  ASSERT_NOK(conn.FetchRow<int32_t>("SELECT 1"));
  CheckNoCrash(bystander);
}

// SIGINT to a non-main thread cancels the statement that the main thread is waiting in, and the
// session survives.
TEST_F(PgSignalTest, CancelOnNonMainThread) {
  auto conn = ASSERT_RESULT(Connect());
  auto bystander = ASSERT_RESULT(Connect());
  const auto pid = ASSERT_RESULT(BackendPid(conn));
  const auto tid = ASSERT_RESULT(FindThread(pid, kSignalThreadName));

  TestThreadHolder thread_holder;
  thread_holder.AddThreadFunctor([&conn] {
    auto status = conn.Execute(kSleepQuery);
    ASSERT_NOK(status);
    ASSERT_STR_CONTAINS(status.ToString(), "canceling statement due to user request");
  });
  ASSERT_OK(WaitForSleep(bystander, pid));
  ASSERT_OK(SendToThread(pid, tid, SIGINT));
  thread_holder.JoinAll();

  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int32_t>("SELECT 1")), 1);
  CheckNoCrash(bystander);
}

// SIGFPE sent with kill() or tgkill() to a non-main thread raises the "floating-point exception"
// ERROR on the main thread. Only hardware faults are handled where they occur.
// FloatExceptionHandler() longjmps to the main thread's error handler. Run on another thread, it
// moves that thread onto the main thread's stack, where it serves the session while the main thread
// still waits in pg_sleep(). Waking the main thread afterwards makes it return into stack frames
// that the other thread has overwritten.
TEST_F(PgSignalTest, FloatExceptionOnNonMainThread) {
  auto conn = ASSERT_RESULT(Connect());
  auto bystander = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t (k INT PRIMARY KEY)"));
  const auto pid = ASSERT_RESULT(BackendPid(conn));
  const auto tid = ASSERT_RESULT(FindThread(pid, kSignalThreadName));

  TestThreadHolder thread_holder;
  thread_holder.AddThreadFunctor([&conn] {
    auto status = conn.Execute(kSleepQuery);
    ASSERT_NOK(status);
    ASSERT_STR_CONTAINS(status.ToString(), "floating-point exception");
  });
  ASSERT_OK(WaitForSleep(bystander, pid));
  auto kill_on_failure = KillOnFailure(pid);
  ASSERT_OK(SendToThread(pid, tid, SIGFPE));
  thread_holder.JoinAll();

  // A thread that took over the main thread's stack blocks reading the next statement. The count
  // settles once the thread is back in pause().
  uint64_t switches = 0;
  ASSERT_OK(LoggedWaitFor(
      [pid, tid, &switches]() -> Result<bool> {
        const auto before = VERIFY_RESULT(VoluntarySwitches(pid, tid));
        SleepFor(100ms);
        switches = VERIFY_RESULT(VoluntarySwitches(pid, tid));
        return switches == before;
      },
      10s * kTimeMultiplier, "Thread switch count settles"));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int32_t>("SELECT 1")), 1);
  ASSERT_EQ(ASSERT_RESULT(VoluntarySwitches(pid, tid)), switches)
      << "Thread " << tid << " serves the session";

  // A process-directed signal goes to the main thread, which leaves it unblocked.
  ASSERT_EQ(kill(pid, SIGUSR1), 0) << ErrnoToString(errno);
  for (int i = 0; i < 10; ++i) {
    ASSERT_OK(conn.ExecuteFormat("INSERT INTO t VALUES ($0)", i));
    ASSERT_RESULT(conn.Fetch("SELECT pg_sleep(0.1)"));
  }
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<PGUint64>("SELECT COUNT(*) FROM t")), 10);
  CheckNoCrash(bystander);
}

// A stream of signals whose handlers only set flags and the latch, sent to a non-main thread while
// the main thread runs statements, interrupts the main thread's waits on pggate RPCs without
// breaking any statement.
TEST_F(PgSignalTest, SignalStreamOnNonMainThread) {
  auto conn = ASSERT_RESULT(Connect());
  auto bystander = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t (k INT PRIMARY KEY, v INT)"));
  const auto pid = ASSERT_RESULT(BackendPid(conn));
  const auto tid = ASSERT_RESULT(FindThread(pid, kSignalThreadName));

  TestThreadHolder thread_holder;
  std::atomic<int> signals_sent{0};
  thread_holder.AddThreadFunctor([pid, tid, &signals_sent, &stop = thread_holder.stop_flag()] {
    // No SIGALRM handler work is pending, so handle_sig_alarm() only sets the latch.
    constexpr int kSignals[] = {SIGHUP, SIGUSR1, SIGALRM};
    for (int i = 0; !stop; ++i) {
      ASSERT_OK(SendToThread(pid, tid, kSignals[i % std::size(kSignals)]));
      ++signals_sent;
      std::this_thread::sleep_for(100us);
    }
  });

  constexpr int kStatements = 500;
  for (int i = 0; i < kStatements; ++i) {
    ASSERT_OK(conn.ExecuteFormat("INSERT INTO t VALUES ($0, $0)", i));
    ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int32_t>(Format("SELECT v FROM t WHERE k = $0", i))), i);
  }
  thread_holder.Stop();
  thread_holder.JoinAll();
  LOG(INFO) << "Sent " << signals_sent << " signals";
  ASSERT_GT(signals_sent, kStatements);

  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<PGUint64>("SELECT COUNT(*) FROM t")),
            static_cast<uint64_t>(kStatements));
  CheckNoCrash(bystander);
}

// The process from #37265: a parallel worker that its leader terminates. SIGTERM to a non-main
// thread of the worker terminates the worker, and the leader reports the worker's FATAL as an
// ERROR.
TEST_F(PgSignalTest, ParallelWorkerSignalOnNonMainThread) {
  auto conn = ASSERT_RESULT(Connect());
  auto bystander = ASSERT_RESULT(Connect());
  const auto leader_pid = ASSERT_RESULT(BackendPid(conn));
  // A single-copy Gather: the worker runs pg_sleep() and the leader waits for it.
  ASSERT_OK(conn.Execute("SET debug_parallel_query = on"));

  TestThreadHolder thread_holder;
  thread_holder.AddThreadFunctor([&conn] {
    auto status = conn.Execute(kSleepQuery);
    ASSERT_NOK(status);
    ASSERT_STR_CONTAINS(
        status.ToString(),
        "terminating background worker \"parallel worker\" due to administrator command");
  });

  auto kill_on_failure = KillOnFailure(leader_pid);

  pid_t worker_pid = 0;
  ASSERT_OK(LoggedWaitFor(
      [&bystander, leader_pid, &worker_pid]() -> Result<bool> {
        auto pids = VERIFY_RESULT(bystander.FetchRows<PGUint32>(Format(
            "SELECT pid FROM pg_stat_activity WHERE leader_pid = $0 AND pid <> $0", leader_pid)));
        if (pids.empty()) {
          return false;
        }
        worker_pid = static_cast<pid_t>(pids.front());
        return true;
      },
      30s * kTimeMultiplier, "Parallel worker starts"));
  pid_t tid = 0;
  ASSERT_OK(LoggedWaitFor(
      [worker_pid, &tid]() -> Result<bool> {
        auto result = FindThread(worker_pid, kSignalThreadName);
        if (!result.ok()) {
          return false;
        }
        tid = *result;
        return true;
      },
      30s * kTimeMultiplier, "Parallel worker starts its yb_sig_test thread"));

  LogWaiter sender_waiter(cluster_->tablet_server(0), Format("Signal sent by PID $0,", getpid()));
  ASSERT_OK(SendToThread(worker_pid, tid, SIGTERM));
  ASSERT_OK(sender_waiter.WaitFor(10s * kTimeMultiplier));
  thread_holder.JoinAll();

  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int32_t>("SELECT 1")), 1);
  CheckNoCrash(bystander);
}

// abort() raises SIGABRT on the failing thread, and YbCriticalSignalHandler() logs the stack of the
// thread it runs on, so SIGABRT is handled where it lands instead of being forwarded. The backend
// still dies, and the logged stack is the non-main thread's.
TEST_F(PgSignalTest, AbortStaysOnReceivingThread) {
  auto conn = ASSERT_RESULT(Connect());
  const auto pid = ASSERT_RESULT(BackendPid(conn));
  const auto tid = ASSERT_RESULT(FindThread(pid, kSignalThreadName));

  // Dumping the core of a backend, with its large address space, can outlast the test. A core
  // limit of 1 makes the kernel skip the dump, whatever core_pattern says.
  const struct rlimit no_core = {.rlim_cur = 1, .rlim_max = 1};
  ASSERT_EQ(prlimit(pid, RLIMIT_CORE, &no_core, nullptr), 0) << ErrnoToString(errno);

  LogCollector log(cluster_->tablet_server(0));
  ASSERT_OK(SendToThread(pid, tid, SIGABRT));

  // The stack is logged as frame lines ("@ <address> <function>") after the "received critical
  // signal" line.
  std::string stack;
  ASSERT_OK(LoggedWaitFor(
      [&log, &stack] {
        const auto lines = log.lines();
        auto it = std::find_if(lines.begin(), lines.end(), [](const auto& line) {
          return line.find("received critical signal 6") != std::string::npos;
        });
        if (it == lines.end()) {
          return false;
        }
        std::vector<std::string> frames;
        for (++it; it != lines.end(); ++it) {
          if (it->find(" @ ") != std::string::npos) {
            frames.push_back(*it);
          } else if (!frames.empty()) {
            stack = JoinStrings(frames, "\n");
            return true;
          }
        }
        return false;
      },
      30s * kTimeMultiplier, "Critical signal stack is logged"));
  LOG(INFO) << "Logged stack:\n" << stack;
  ASSERT_STR_CONTAINS(stack, "SuperviseThread");
  ASSERT_STR_NOT_CONTAINS(stack, "PostgresMain");

  // The postmaster restarts all backends after a crash; wait for it to accept connections again
  // so that the cluster shuts down cleanly.
  ASSERT_OK(LoggedWaitFor(
      [this]() -> Result<bool> { return Connect().ok(); }, 60s * kTimeMultiplier,
      "Postmaster accepts connections after crash restart"));
}

class PgSignalWhileBlockedTest : public PgSignalTest {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgSignalTest::UpdateMiniClusterOptions(options);
    options->extra_tserver_flags.push_back(
        Format("--TEST_ysql_pggate_init_delay_ms=$0", kInitDelay / 1ms));
  }

  static constexpr auto kInitDelay = 5s;
};

// The production path: the main thread has the postgres signals blocked, here during pggate init,
// so the kernel delivers a process-directed SIGTERM to another thread that leaves them unblocked.
// The signal is forwarded, stays pending on the main thread until it unblocks it, and then
// terminates the backend normally. Pggate init runs during client authentication, where
// ProcessInterrupts() reports SIGTERM as an authentication timeout and tells the client nothing.
TEST_F_EX(PgSignalTest, KillWhileMainThreadBlocksSignal, PgSignalWhileBlockedTest) {
  auto bystander = ASSERT_RESULT(Connect());
  const auto postmaster_pid = ASSERT_RESULT(ParentProcess(ASSERT_RESULT(BackendPid(bystander))));
  const auto children_before = ASSERT_RESULT(ChildProcesses(postmaster_pid));

  TestThreadHolder thread_holder;
  // Connect() retries when the server closes the connection, so its result says nothing here.
  thread_holder.AddThreadFunctor([this] {
    auto result = Connect();
    LOG(INFO) << "Connect: " << (result.ok() ? "OK" : result.status().ToString());
  });

  // The new backend, once its yb_sig_test thread accepts SIGTERM and its main thread blocks it.
  pid_t pid = 0;
  ASSERT_OK(LoggedWaitFor(
      [postmaster_pid, &children_before, &pid]() -> Result<bool> {
        for (auto child : VERIFY_RESULT(ChildProcesses(postmaster_pid))) {
          if (children_before.contains(child)) {
            continue;
          }
          std::ifstream cmdline_file(Format("/proc/$0/cmdline", child));
          std::string cmdline;
          std::getline(cmdline_file, cmdline);
          // A client backend's title until it is ready; background workers never show it.
          if (cmdline.find(" initializing") == std::string::npos) {
            continue;
          }
          auto tid = FindThread(child, kSignalThreadName);
          if (!tid.ok() || VERIFY_RESULT(ThreadBlocks(child, *tid, SIGTERM)) ||
              !VERIFY_RESULT(ThreadBlocks(child, child, SIGTERM))) {
            continue;
          }
          pid = child;
          return true;
        }
        return false;
      },
      kInitDelay / 2, "New backend in pggate init"));

  auto kill_on_failure = KillOnFailure(pid);
  LogWaiter fatal_waiter(
      cluster_->tablet_server(0),
      Format("[$0] FATAL:  canceling authentication due to timeout", pid));
  ASSERT_EQ(kill(pid, SIGTERM), 0) << ErrnoToString(errno);
  // Still blocked on the main thread, so the signal must not have been handled yet.
  ASSERT_TRUE(ASSERT_RESULT(ThreadBlocks(pid, pid, SIGTERM)));
  ASSERT_OK(fatal_waiter.WaitFor(kInitDelay + 10s * kTimeMultiplier));
  thread_holder.JoinAll();

  CheckNoCrash(bystander);
}

} // namespace yb::pgwrapper
