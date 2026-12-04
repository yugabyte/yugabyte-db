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

#include <signal.h>

#include <chrono>
#include <latch>
#include <optional>
#include <thread>

#include <gtest/gtest.h>

#include "yb/util/backoff_waiter.h"
#ifdef __linux__
#include "yb/util/cgroups.h"
#endif
#include "yb/util/test_macros.h"
#include "yb/util/test_thread_holder.h"
#include "yb/util/test_util.h"

#include "yb/yql/process_wrapper/process_wrapper.h"

using namespace std::literals;

namespace yb {

class FailStartProcessWrapper : public ProcessWrapper {
 public:
  explicit FailStartProcessWrapper(bool succeed_on_start);

  Status PreflightCheck() override;
  Status ReloadConfig() override;

  Status UpdateAndReloadConfig() override;

  Status Start() override;

  Status WaitForStart();

 private:
  bool succeed_on_start_;
  Status start_status_;
  std::latch started_;
};

class FailStartProcessSupervisor : public ProcessSupervisor {
 public:
  FailStartProcessSupervisor();

  std::shared_ptr<ProcessWrapper> CreateProcessWrapper() override;

  std::string GetProcessName() override;

  std::shared_ptr<FailStartProcessWrapper> WaitForProcessSpawn(uint64_t count);

  void SetSucceedProcessStart(bool succeed_process_start);

 private:
  uint64_t start_count_{0};
  std::mutex mutex_;
  std::condition_variable cv_;
  std::atomic_bool succeed_process_start_;
  std::shared_ptr<FailStartProcessWrapper> last_spawned_proc_;
};

TEST(ProcessWrapperTest, ProcessWrapperStartFails) {
  FailStartProcessSupervisor supervisor;
  ASSERT_OK(supervisor.Start());
  auto first_proc = supervisor.WaitForProcessSpawn(1);
  ASSERT_OK(first_proc->WaitForStart());
  // Now fail the next process start.
  supervisor.SetSucceedProcessStart(false);
  ASSERT_OK(supervisor.Restart());
  // Give 2 go rounds to ensure the process runner thread has dealt with the Start() failure.
  auto last_failed_proc = supervisor.WaitForProcessSpawn(3);
  ASSERT_NOK(last_failed_proc->WaitForStart());
  supervisor.SetSucceedProcessStart(true);
  supervisor.Stop();
}

class TestCatProcessWrapper : public ProcessWrapper {
 public:
  Status PreflightCheck() override;
  Status ReloadConfig() override;
  Status UpdateAndReloadConfig() override;
  Status Start() override;
};


class TestCatProcessSupervisor : public ProcessSupervisor {
 public:
  TestCatProcessSupervisor() {}
  ~TestCatProcessSupervisor();
  std::shared_ptr<ProcessWrapper> CreateProcessWrapper() override;
  uint64_t cnt();

 protected:
  std::string GetProcessName() override;

 private:
  uint64_t cnt_{0};
};

Status RestartAndWaitForRespawn(TestCatProcessSupervisor& supervisor, MonoDelta timeout);

std::unique_ptr<TestCatProcessSupervisor> MakeTestSupervisor();

TEST(TestProcessSupervisor, StopUnStartedSupervisor) {
  auto supervisor = MakeTestSupervisor();
  supervisor->Stop();
}

TEST(TestProcessSupervisor, StartPausedAndStop) {
  auto supervisor = MakeTestSupervisor();
  ASSERT_OK(supervisor->InitPaused());
  supervisor->Stop();
}

TEST(TestProcessSupervisor, StartPausedAndRestart) {
  auto supervisor = MakeTestSupervisor();
  ASSERT_OK(supervisor->InitPaused());
  ASSERT_OK(RestartAndWaitForRespawn(*supervisor, MonoDelta::FromSeconds(10)));
  // todo(zdrudi): There might be a race here. Use sleeps to avoid for now.
  std::this_thread::sleep_for(1s);
  ASSERT_OK(supervisor->Pause());
  supervisor->Stop();
}

TEST(TestProcessSupervisor, StartAndRestart) {
  auto supervisor = MakeTestSupervisor();
  ASSERT_OK(supervisor->Start());
  // todo(zdrudi): There might be a race here. Use sleeps to avoid for now.
  std::this_thread::sleep_for(1s);
  ASSERT_OK(RestartAndWaitForRespawn(*supervisor, MonoDelta::FromSeconds(10)));
  std::this_thread::sleep_for(1s);
  ASSERT_OK(supervisor->Pause());
  supervisor->Stop();
}

TEST(TestProcessSupervisor, WaitForProcessStartAfterLastRestart) {
  auto supervisor = MakeTestSupervisor();
  ASSERT_OK(supervisor->InitPaused());
  // The supervisor is paused, so no process has been started yet: the wait should time out.
  auto status = supervisor->WaitForProcessStartAfterLastRestart(MonoDelta::FromMilliseconds(200));
  ASSERT_TRUE(status.IsTimedOut()) << status;

  // Wait from another thread, then trigger the first process start via Restart.
  TestThreadHolder thread_holder;
  thread_holder.AddThreadFunctor([&supervisor] {
    ASSERT_OK(supervisor->WaitForProcessStartAfterLastRestart(MonoDelta::FromSeconds(10)));
  });
  ASSERT_OK(supervisor->Restart());
  thread_holder.JoinAll();

  // Once the requested process start has happened, the wait returns immediately.
  ASSERT_OK(supervisor->WaitForProcessStartAfterLastRestart(MonoDelta::FromMilliseconds(1)));
  supervisor->Stop();
}

TEST(TestProcessSupervisor, WaitForProcessStartAfterLastRestartNeedsFreshStart) {
  FailStartProcessSupervisor supervisor;
  ASSERT_OK(supervisor.Start());
  auto first_proc = supervisor.WaitForProcessSpawn(1);
  ASSERT_OK(first_proc->WaitForStart());
  // The initial start satisfies the wait: no restart has been requested yet.
  ASSERT_OK(supervisor.WaitForProcessStartAfterLastRestart(MonoDelta::FromSeconds(10)));

  // Request a restart whose process starts keep failing. Even though the process was
  // successfully started once before, the wait must not be satisfied by that old start.
  supervisor.SetSucceedProcessStart(false);
  ASSERT_OK(supervisor.Restart());
  auto status = supervisor.WaitForProcessStartAfterLastRestart(MonoDelta::FromMilliseconds(200));
  ASSERT_TRUE(status.IsTimedOut()) << status;

  // Once process starts succeed again, the supervisor thread's retry loop starts the process and
  // the wait completes.
  supervisor.SetSucceedProcessStart(true);
  ASSERT_OK(supervisor.WaitForProcessStartAfterLastRestart(MonoDelta::FromSeconds(30)));
  supervisor.Stop();
}

TEST(TestProcessSupervisor, WaitForProcessStartAfterLastRestartOneStartServesManyRequests) {
  FailStartProcessSupervisor supervisor;
  ASSERT_OK(supervisor.Start());
  ASSERT_OK(supervisor.WaitForProcessSpawn(1)->WaitForStart());
  ASSERT_OK(supervisor.WaitForProcessStartAfterLastRestart(MonoDelta::FromSeconds(10)));

  supervisor.SetSucceedProcessStart(false);
  ASSERT_OK(supervisor.Restart());
  ASSERT_OK(supervisor.Restart());
  auto status = supervisor.WaitForProcessStartAfterLastRestart(MonoDelta::FromMilliseconds(200));
  ASSERT_TRUE(status.IsTimedOut()) << status;

  // The process stays up after this start, so it is the only one that can satisfy both requests.
  supervisor.SetSucceedProcessStart(true);
  ASSERT_OK(supervisor.WaitForProcessStartAfterLastRestart(MonoDelta::FromSeconds(30)));
  supervisor.Stop();
}

TEST(TestProcessSupervisor, WaitForProcessStartAfterLastRestartAfterCrashRespawn) {
  FailStartProcessSupervisor supervisor;
  ASSERT_OK(supervisor.Start());
  ASSERT_OK(supervisor.WaitForProcessSpawn(1)->WaitForStart());
  ASSERT_OK(supervisor.WaitForProcessStartAfterLastRestart(MonoDelta::FromSeconds(10)));

  auto pid = supervisor.ProcessId();
  ASSERT_TRUE(pid.has_value());
  ASSERT_EQ(kill(static_cast<pid_t>(*pid), SIGKILL), 0);
  ASSERT_OK(supervisor.WaitForProcessSpawn(2)->WaitForStart());
  ASSERT_OK(supervisor.WaitForProcessStartAfterLastRestart(MonoDelta::FromSeconds(10)));
  supervisor.Stop();
}

TEST(TestProcessSupervisor, WaitForProcessStartAfterLastRestartOnStoppedSupervisor) {
  auto supervisor = MakeTestSupervisor();
  ASSERT_OK(supervisor->InitPaused());
  supervisor->Stop();
  auto status = supervisor->WaitForProcessStartAfterLastRestart(MonoDelta::FromSeconds(10));
  ASSERT_TRUE(status.IsShutdownInProgress()) << status;
}

TEST(TestProcessSupervisor, RestartOnUnStarted) {
  auto supervisor = MakeTestSupervisor();
  auto s = supervisor->Restart();
  ASSERT_NOK(s);
  ASSERT_TRUE(s.IsIllegalState());
}

FailStartProcessWrapper::FailStartProcessWrapper(bool succeed_on_start)
    : succeed_on_start_(succeed_on_start), started_(1) {}

Status FailStartProcessWrapper::PreflightCheck() { return Status::OK(); }

Status FailStartProcessWrapper::ReloadConfig() { return Status::OK(); }

Status FailStartProcessWrapper::UpdateAndReloadConfig() { return Status::OK(); }

Status FailStartProcessWrapper::Start() {
  if (!succeed_on_start_) {
    start_status_ = STATUS(IllegalState, "Failed to spawn sleep process due to count hit");
    started_.count_down();
    return start_status_;
  }
  std::vector<std::string> argv{"cat"};
  proc_.emplace("/bin/cat", argv);
  start_status_ = proc_->Start();
  started_.count_down();
  return start_status_;
}

Status FailStartProcessWrapper::WaitForStart() {
  started_.wait();
  return start_status_;
}

FailStartProcessSupervisor::FailStartProcessSupervisor() : succeed_process_start_(true) {}

std::shared_ptr<ProcessWrapper> FailStartProcessSupervisor::CreateProcessWrapper() {
  auto proc = std::make_shared<FailStartProcessWrapper>(succeed_process_start_);
  {
    std::lock_guard<std::mutex> lock(mutex_);
    start_count_++;
    last_spawned_proc_ = proc;
  }
  cv_.notify_all();
  return proc;
}

std::string FailStartProcessSupervisor::GetProcessName() { return "test_process"; }

std::shared_ptr<FailStartProcessWrapper> FailStartProcessSupervisor::WaitForProcessSpawn(
    uint64_t count) {
  std::unique_lock<std::mutex> lock(mutex_);
  cv_.wait(lock, [this, &count] { return start_count_ >= count; });
  return last_spawned_proc_;
}

void FailStartProcessSupervisor::SetSucceedProcessStart(bool succeed_process_start) {
  succeed_process_start_ = succeed_process_start;
}

Status TestCatProcessWrapper::PreflightCheck() { return Status::OK(); }

Status TestCatProcessWrapper::ReloadConfig() { return Status::OK(); }

Status TestCatProcessWrapper::UpdateAndReloadConfig() { return Status::OK(); }

Status TestCatProcessWrapper::Start() {
  std::vector<std::string> argv{"cat"};
  proc_.emplace("/bin/cat", argv);
  return proc_->Start();
}

TestCatProcessSupervisor::~TestCatProcessSupervisor() {
  Stop();
}

std::shared_ptr<ProcessWrapper> TestCatProcessSupervisor::CreateProcessWrapper() {
  cnt_++;
  LOG(INFO) << "Creating process wrapper, count is: " << cnt_;
  return std::make_shared<TestCatProcessWrapper>();
}

uint64_t TestCatProcessSupervisor::cnt() {
  std::lock_guard lock(mtx_);
  return cnt_;
}

std::string TestCatProcessSupervisor::GetProcessName() { return "test_process"; }

Status RestartAndWaitForRespawn(TestCatProcessSupervisor& supervisor, MonoDelta timeout) {
  auto current_count = supervisor.cnt();
  RETURN_NOT_OK(supervisor.Restart());
  return WaitFor(
      [&supervisor, current_count]() -> bool { return supervisor.cnt() > current_count; },
      MonoDelta::FromSeconds(10), "Waiting for supervisor thread to restart process");
}

std::unique_ptr<TestCatProcessSupervisor> MakeTestSupervisor() {
  return std::make_unique<TestCatProcessSupervisor>();
}

#ifdef __linux__

class TestSleepProcessWrapper : public ProcessWrapper {
 public:
  Status PreflightCheck() override { return Status::OK(); }
  Status ReloadConfig() override { return Status::OK(); }
  Status UpdateAndReloadConfig() override { return Status::OK(); }

  Status Start() override {
    std::vector<std::string> argv{"sleep", "300"};
    proc_.emplace("/bin/sleep", argv);
    return proc_->Start();
  }
};

class TestSleepSupervisor : public ProcessSupervisor {
 public:
  explicit TestSleepSupervisor(Cgroup* cgroup = nullptr) : ProcessSupervisor(cgroup) {}
  ~TestSleepSupervisor() { Stop(); }

  std::shared_ptr<ProcessWrapper> CreateProcessWrapper() override {
    return std::make_shared<TestSleepProcessWrapper>();
  }

 protected:
  std::string GetProcessName() override { return "test_sleep"; }
};

TEST(TestProcessSupervisor, CgroupAssignmentOnStart) {
  ASSERT_OK(SetupCgroupManagement(ClearChildCgroups::kTrue));

  auto& test_cgroup = ASSERT_RESULT_REF(
      RootCgroup()->CreateOrLoadChild("@test-supervisor"));

  TestSleepSupervisor supervisor(&test_cgroup);
  ASSERT_OK(supervisor.Start());

  // Give the process a moment to be fully started and moved.
  std::this_thread::sleep_for(500ms);

  auto child_pid = supervisor.ProcessId();
  ASSERT_TRUE(child_pid.has_value()) << "Child process not running";

  auto child_cgroup = ASSERT_RESULT(GetProcessCpuCgroup(*child_pid));
  std::string root_name = RootCgroup()->full_name();
  std::string relative = child_cgroup.substr(root_name.size());
  LOG(INFO) << "Child pid=" << *child_pid << " cgroup=" << relative;
  EXPECT_EQ(relative, "/@test-supervisor");

  // Restart and verify the new process also lands in the cgroup.
  ASSERT_OK(supervisor.Restart());
  std::this_thread::sleep_for(1s);

  auto new_pid = supervisor.ProcessId();
  ASSERT_TRUE(new_pid.has_value()) << "Child process not running after restart";
  ASSERT_NE(*new_pid, *child_pid) << "PID should change after restart";

  auto new_cgroup = ASSERT_RESULT(GetProcessCpuCgroup(*new_pid));
  std::string new_relative = new_cgroup.substr(root_name.size());
  LOG(INFO) << "Restarted child pid=" << *new_pid << " cgroup=" << new_relative;
  EXPECT_EQ(new_relative, "/@test-supervisor");

  supervisor.Stop();
}

#endif // __linux__

}  // namespace yb
