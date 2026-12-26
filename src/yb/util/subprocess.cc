// Licensed to the Apache Software Foundation (ASF) under one
// or more contributor license agreements.  See the NOTICE file
// distributed with this work for additional information
// regarding copyright ownership.  The ASF licenses this file
// to you under the Apache License, Version 2.0 (the
// "License"); you may not use this file except in compliance
// with the License.  You may obtain a copy of the License at
//
//   http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing,
// software distributed under the License is distributed on an
// "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY
// KIND, either express or implied.  See the License for the
// specific language governing permissions and limitations
// under the License.
//
// The following only applies to changes made to this file as part of YugabyteDB development.
//
// Portions Copyright (c) YugabyteDB, Inc.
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

#include "yb/util/subprocess.h"

#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>

#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <boost/container/small_vector.hpp>
#include "yb/util/format.h"
#include "yb/util/logging.h"

#include "yb/gutil/once.h"
#include "yb/gutil/port.h"
#include "yb/gutil/strings/join.h"
#include "yb/gutil/strings/numbers.h"
#include "yb/gutil/strings/split.h"

#include "yb/util/errno.h"
#include "yb/util/path_util.h"
#include "yb/util/result.h"
#include "yb/util/scope_exit.h"
#include "yb/util/status.h"
#include "yb/util/status_format.h"
#include "yb/util/status_log.h"
#include "yb/util/thread.h"
#include "yb/util/unique_lock.h"

using std::mutex;
using std::string;
using std::vector;
using strings::Split;

extern char** environ;

namespace yb {

namespace {

static const char* kProcSelfFd =
#if defined(__APPLE__)
  "/dev/fd";
#else
  "/proc/self/fd";
#endif // defined(__APPLE__)

#if defined(__linux__)
#define READDIR readdir64
#define DIRENT dirent64
#else
#define READDIR readdir
#define DIRENT dirent
#endif

void DisableSigPipe() {
  struct sigaction act;

  act.sa_handler = SIG_IGN;
  sigemptyset(&act.sa_mask);
  act.sa_flags = 0;
  PCHECK(sigaction(SIGPIPE, &act, nullptr) == 0);
}

void EnsureSigPipeDisabled() {
  static GoogleOnceType once = GOOGLE_ONCE_INIT;
  GoogleOnceInit(&once, &DisableSigPipe);
}

// Since opendir() calls malloc(), this must be called before fork().
// This function is not async-signal-safe.
Result<DIR*> OpenProcFdDir() {
  DIR* dir = opendir(kProcSelfFd);
  if (PREDICT_FALSE(dir == nullptr)) {
    return STATUS(IOError, Format("opendir(\"$0\") failed", kProcSelfFd), Errno(errno));
  }
  return dir;
}

// Close the directory stream opened by OpenProcFdDir().
// This function is not async-signal-safe.
void CloseProcFdDir(DIR* dir) {
  if (PREDICT_FALSE(closedir(dir) == -1)) {
    LOG(WARNING)
        << "Unable to close fd dir: "
        << STATUS(IOError, Format("closedir(\"$0\") failed", kProcSelfFd), Errno(errno));
  }
}

} // anonymous namespace

namespace util {

void LogWaitCode(int ret_code, const std::string &process_name) {
  std::ostringstream msg;
  msg << process_name << " server returned with code " << ret_code;
  // Status handling based on https://linux.die.net/man/2/waitpid
  if (WIFEXITED(ret_code)) {
    msg << ", exited with status " << WEXITSTATUS(ret_code);
  }
  if (WIFSIGNALED(ret_code)) {
    msg << ", terminated with signal " << WTERMSIG(ret_code);
  }
  if (WIFSTOPPED(ret_code)) {
    msg << ", stopped with signal " << WSTOPSIG(ret_code);
  }
  LOG(WARNING) << msg.str();
}

} // namespace util

LogTailerThread::LogTailerThread(const std::string& process_name, const int child_fd, int severity)
    : process_name_(process_name), severity_(severity) {
  CHECK_GE(severity_, google::GLOG_INFO);
  CHECK_LT(severity_, google::GLOG_FATAL);

  CHECK_OK(Thread::Create(
      "LogTailer", Format("$0[$1]", process_name, SeverityStr()),
      std::bind(&LogTailerThread::Run, this, child_fd), &thread_));
}

std::string LogTailerThread::SeverityStr() const {
  switch (severity_) {
    case google::GLOG_INFO:
      return "INFO";
    case google::GLOG_WARNING:
      return "WARNING";
    case google::GLOG_ERROR:
      return "ERROR";
    default:
      return "UNKNOWN";
  }
}

void LogTailerThread::Run(const int child_fd) {
  const auto prefix = Format("[$0] ", process_name_);
  VLOG(1) << "Starting LogTailer(" << SeverityStr() << ") for " << process_name_;
  FILE* const fp = fdopen(child_fd, "rb");
  char buf[65536];

  bool is_eof = false;
  bool is_fgets_null = false;
  // NOTE: fgets is a blocking call, which means we might not respond to stopped unless the child
  // process actually writes to the pipe or stops. This is not expected to happen in practice.
  while (!(is_eof = feof(fp)) && !stopped_) {
    if (fgets(buf, sizeof(buf), fp) == nullptr) {
      if (ferror(fp) && errno == EINTR) {
        clearerr(fp);
        continue;
      }
      is_fgets_null = true;
      break;
    }
    size_t l = strlen(buf);
    if (l > 0) {
      if (buf[l - 1] == '\n') {
        buf[l - 1] = '\0';
      }
      google::LogMessage(__FILE__, __LINE__, severity_).stream() << prefix << buf;
    }
  }
  fclose(fp);
  VLOG(1) << "Completed LogTailer(" << SeverityStr() << ") for " << process_name_
          << ": is_eof=" << is_eof << ", is_fgets_null=" << is_fgets_null
          << ", stopped=" << stopped_;
}

LogTailerThread::~LogTailerThread() {
  VLOG(1) << "Stopping LogTailer(" << SeverityStr() << ") for " << process_name_;

  // Wait so that all logs are printed.
  ThreadJoiner joiner(thread_.get());
  joiner.give_up_after(MonoDelta::FromSeconds(5));
  auto status = joiner.Join();
  if (status.ok()) {
    return;
  }

  LOG(WARNING) << "Failed to gracefully join LogTailer(" << SeverityStr() << ") for "
               << process_name_ << ". Will force it to exit: " << status;
  stopped_ = true;
  thread_->Join();
}

Subprocess::Subprocess(string program, vector<string> argv)
    : program_(std::move(program)),
      argv_(std::move(argv)),
      state_(SubprocessState::kNotStarted),
      child_pid_(0),
      fd_state_(),
      child_fds_() {
  fd_state_[STDIN_FILENO] = SubprocessStreamMode::kPiped;
  fd_state_[STDOUT_FILENO] = SubprocessStreamMode::kShared;
  fd_state_[STDERR_FILENO] = SubprocessStreamMode::kShared;
  child_fds_[STDIN_FILENO] = -1;
  child_fds_[STDOUT_FILENO] = -1;
  child_fds_[STDERR_FILENO] = -1;
}

Subprocess::~Subprocess() {
  if (state() == SubprocessState::kRunning) {
    LOG(WARNING) << "Child process " << child_pid_
                 << "(" << JoinStrings(argv_, " ") << ") "
                 << " was orphaned. Sending SIGKILL...";
    WARN_NOT_OK(Kill(SIGKILL), "Failed to send SIGKILL");
    int junk = 0;
    WARN_NOT_OK(Wait(&junk), "Failed to Wait()");
  }

  for (int i = 0; i < 3; ++i) {
    if (fd_state_[i] == SubprocessStreamMode::kPiped && child_fds_[i] >= 0) {
      close(child_fds_[i]);
    }
  }
}

void Subprocess::SetEnv(const std::string& key, const std::string& value) {
  CHECK_EQ(state_, SubprocessState::kNotStarted);
  env_[key] = value;
}

void Subprocess::SetFdShared(int stdfd, SubprocessStreamMode mode) {
  CHECK_NE(mode, SubprocessStreamMode::kDisabled);
  UniqueLock l(state_lock_);
  CHECK_EQ(state_, SubprocessState::kNotStarted);
  CHECK_NE(fd_state_[stdfd], SubprocessStreamMode::kDisabled);
  fd_state_[stdfd] = mode;
}

void Subprocess::InheritNonstandardFd(int fd) {
  ns_fds_inherited_.insert(fd);
}

void Subprocess::BlockSignalInChild(int signal) {
  UniqueLock l(state_lock_);
  CHECK_EQ(state_, SubprocessState::kNotStarted);
  signals_blocked_in_child_.push_back(signal);
}

Result<sigset_t> Subprocess::GetChildSignalMask() {
  sigset_t mask;
  RETURN_ON_ERRNO_RV_FN_CALL(pthread_sigmask, SIG_BLOCK, /* set= */ nullptr, &mask);
  for (int signal : signals_blocked_in_child_) {
    SCHECK_EQ(sigaddset(&mask, signal), 0, InvalidArgument, Format("Invalid signal $0", signal));
  }
  return mask;
}

void Subprocess::DisableStderr() {
  UniqueLock l(state_lock_);
  CHECK_EQ(state_, SubprocessState::kNotStarted);
  fd_state_[STDERR_FILENO] = SubprocessStreamMode::kDisabled;
}

void Subprocess::DisableStdout() {
  UniqueLock l(state_lock_);
  CHECK_EQ(state_, SubprocessState::kNotStarted);
  fd_state_[STDOUT_FILENO] = SubprocessStreamMode::kDisabled;
}

#if defined(__APPLE__)
static int pipe2(int pipefd[2], int flags) {
  DCHECK_EQ(O_CLOEXEC, flags);

  int new_fds[2] = { 0, 0 };
  if (pipe(new_fds) == -1) {
    return -1;
  }
  if (fcntl(new_fds[0], F_SETFD, O_CLOEXEC) == -1) {
    close(new_fds[0]);
    close(new_fds[1]);
    return -1;
  }
  if (fcntl(new_fds[1], F_SETFD, O_CLOEXEC) == -1) {
    close(new_fds[0]);
    close(new_fds[1]);
    return -1;
  }
  pipefd[0] = new_fds[0];
  pipefd[1] = new_fds[1];
  return 0;
}
#endif

Status Subprocess::Start() {
  std::lock_guard l(state_lock_);
  SCHECK_EQ(state_, SubprocessState::kNotStarted, IllegalState,
            "Incorrect state when starting the process");
  EnsureSigPipeDisabled();
#if defined(__APPLE__)
  // Closing file descriptors with posix_spawn has some issues on macOS so we still use fork/exec
  // there.
  Status s = StartWithForkExec();
#else
  Status s = StartWithPosixSpawn();
#endif
  if (s.ok()) {
    state_ = SubprocessState::kRunning;
  }
  return s;
}

Status Subprocess::Run(bool log_stdout_and_stderr) {
  if (log_stdout_and_stderr) {
    PipeParentStdout();
    PipeParentStderr();
  }

  RETURN_NOT_OK(Start());

  std::unique_ptr<LogTailerThread> stdout_logger, stderr_logger;
  if (log_stdout_and_stderr) {
    const auto process_name = BaseName(program_);
    stdout_logger =
        std::make_unique<LogTailerThread>(process_name, ReleaseChildStdoutFd(), google::GLOG_INFO);
    stderr_logger = std::make_unique<LogTailerThread>(
        process_name, ReleaseChildStderrFd(), google::GLOG_WARNING);
  }

  return Wait();
}

namespace {

static void RedirectToDevNull(int fd) {
  // We must not close stderr or stdout, because then when a new file descriptor
  // gets opened, it might get that fd number.  (We always allocate the lowest
  // available file descriptor number.)  Instead, we reopen that fd as
  // /dev/null.
  int dev_null = open("/dev/null", O_WRONLY);
  if (dev_null < 0) {
    PLOG(WARNING) << "failed to open /dev/null";
  } else {
    PCHECK(dup2(dev_null, fd));
  }
}

// Close all open file descriptors other than stdin, stderr, stdout.
// Expects a directory stream created by OpenProdFdDir() as a parameter.
// This function is called after fork() and must not call malloc().
// The rule of thumb is to only call async-signal-safe functions in such cases
// if at all possible.
void CloseNonStandardFDs(DIR* fd_dir, const std::unordered_set<int>& excluding) {
  // This is implemented by iterating over the open file descriptors
  // rather than using sysconf(SC_OPEN_MAX) -- the latter is error prone
  // since it may not represent the highest open fd if the fd soft limit
  // has changed since the process started. This should also be faster
  // since iterating over all possible fds is likely to cause 64k+ syscalls
  // in typical configurations.
  //
  // Note also that this doesn't use any of the Env utility functions, to
  // make it as lean and mean as possible -- this runs in the subprocess
  // after a fork, so there's some possibility that various global locks
  // inside malloc() might be held, so allocating memory is a no-no.
  PCHECK(fd_dir != nullptr);
  int dir_fd = dirfd(fd_dir);

  struct DIRENT* ent;
  // readdir64() is not reentrant (it uses a static buffer) and it also
  // locks fd_dir->lock, so it must not be called in a multi-threaded
  // environment and is certainly not async-signal-safe.
  // However, it appears to be safe to call right after fork(), since only one
  // thread exists in the child process at that time. It also does not call
  // malloc() or free(). We could use readdir64_r() instead, but all that
  // buys us is reentrancy, and not async-signal-safety, due to the use of
  // dir->lock, so seems not worth the added complexity in lifecycle & plumbing.
  while ((ent = READDIR(fd_dir)) != nullptr) {
    int32_t fd;
    if (!safe_strto32(ent->d_name, &fd)) continue;
    if (!(fd == STDIN_FILENO  ||
          fd == STDOUT_FILENO ||
          fd == STDERR_FILENO ||
          fd == dir_fd ||
          excluding.count(fd))) {
      close(fd);
    }
  }
}

} // anonymous namespace

Status Subprocess::StartWithForkExec() {
  auto argv_ptrs = VERIFY_RESULT(GetArgvPtrs());
  const auto child_signal_mask = VERIFY_RESULT(GetChildSignalMask());
  auto child_pipes = VERIFY_RESULT(CreateChildPipes());

  DIR* fd_dir = VERIFY_RESULT(OpenProcFdDir());
  SCHECK_NOTNULL(fd_dir);
  auto scope_exit_fd_dir = ScopeExit([fd_dir]() {
    CloseProcFdDir(fd_dir);
  });

  // Set the child's mask before fork() so that the child inherits it. If the child set it itself, a
  // signal sent right after fork() could arrive first.
  sigset_t parent_signal_mask;
  RETURN_ON_ERRNO_RV_FN_CALL(
      pthread_sigmask, SIG_SETMASK, &child_signal_mask, &parent_signal_mask);
  int ret = fork();
  const int fork_errno = errno;
  if (ret != 0) { // We are the parent, or fork() failed
    CHECK_EQ(pthread_sigmask(SIG_SETMASK, &parent_signal_mask, nullptr), 0);
  }
  if (ret == -1) {
    return STATUS(RuntimeError, "Unable to fork", Errno(fork_errno));
  }
  if (ret == 0) { // We are the child
    // Send the child a SIGTERM when the parent dies. This is done as early
    // as possible in the child's life to prevent any orphaning whatsoever
    // (e.g. from KUDU-402).

    // stdin
    if (fd_state_[STDIN_FILENO] == SubprocessStreamMode::kPiped) {
      PCHECK(dup2(child_pipes.child_stdin[0], STDIN_FILENO) == STDIN_FILENO);
    }
    ConfigureOutputStreamAfterFork(STDOUT_FILENO, child_pipes.child_stdout[1]);
    ConfigureOutputStreamAfterFork(STDERR_FILENO, child_pipes.child_stderr[1]);
    CloseNonStandardFDs(fd_dir, ns_fds_inherited_);

    // setenv does allocate memory, which has led to the child process getting stuck on a lock
    // when attempting to allocate memory, because that lock is held by the parent process.
    // If we don't find a way to switch to posix_spawn on macOS, we will need to ensure setenv
    // does not attempt to allocate memory here.
    for (const auto& env_kv : env_) {
      setenv(env_kv.first.c_str(), env_kv.second.c_str(), /* replace */ true);
    }

    execvp(program_.c_str(), &argv_ptrs[0]);
    PLOG(WARNING) << "Couldn't exec " << program_;
    _exit(errno);
  } else {
    // We are the parent
    child_pid_ = ret;
    FinalizeParentSideOfPipes(child_pipes);
  }

  return Status::OK();
}

void Subprocess::ConfigureOutputStreamAfterFork(int out_stream_fd, int child_write_fd) {
  // out_stream_id is STDOUT_FILENO or STDERR_FILENO.
  // Not doing sanity checks because we are in the forked process and can't allocate memory.l
  switch (fd_state_[out_stream_fd]) {
    case SubprocessStreamMode::kPiped: {
      PCHECK(dup2(child_write_fd, out_stream_fd) == out_stream_fd);
      break;
    }
    case SubprocessStreamMode::kDisabled: {
      RedirectToDevNull(out_stream_fd);
      break;
    }
    default: break;
  }
}

Status Subprocess::StartWithPosixSpawn() {

  auto argv_ptrs = VERIFY_RESULT(GetArgvPtrs());

  const auto child_signal_mask = VERIFY_RESULT(GetChildSignalMask());

  auto child_pipes = VERIFY_RESULT(CreateChildPipes());

  posix_spawn_file_actions_t file_actions;

  // posix_spawn_file_actions_... functions do not necessarily set errno, but they return an errno.
  RETURN_ON_ERRNO_RV_FN_CALL(posix_spawn_file_actions_init, &file_actions);

  auto scope_exit_destroy_file_actions = ScopeExit([&file_actions] {
    WARN_NOT_OK(
        STATUS_FROM_ERRNO_RV_FN_CALL(posix_spawn_file_actions_destroy, &file_actions),
        "posix_spawn_file_actions_destroy failed");
  });

  RETURN_NOT_OK(ConfigureFileActionsForPosixSpawn(&file_actions, child_pipes));
  std::vector<int> fds_to_be_closed = VERIFY_RESULT(
      CloseFileDescriptorsForPosixSpawn(&file_actions));

  auto combined_env = GetCombinedEnv();

  posix_spawnattr_t attrs;
  posix_spawnattr_init(&attrs);
  auto scope_exit_spawnattr = ScopeExit([&attrs] {
    WARN_NOT_OK(
        STATUS_FROM_ERRNO_RV_FN_CALL(posix_spawnattr_destroy, &attrs),
        "posix_spawnattr_destroy failed");
  });
  RETURN_ON_ERRNO_RV_FN_CALL(posix_spawnattr_setsigmask, &attrs, &child_signal_mask);
  RETURN_ON_ERRNO_RV_FN_CALL(posix_spawnattr_setflags, &attrs, POSIX_SPAWN_SETSIGMASK);

  child_pid_ = 0;

  auto posix_spawn_status = STATUS_FROM_ERRNO_RV_FN_CALL(
      posix_spawnp,
      &child_pid_,
      program_.c_str(),
      &file_actions,
      &attrs,
      argv_ptrs.data(),
      combined_env.second.data());
  RETURN_NOT_OK_PREPEND(
      posix_spawn_status,
      Format("Tried to close file descriptors as part of posix_spawn: $0", fds_to_be_closed));

  FinalizeParentSideOfPipes(child_pipes);

  return Status::OK();
}

Status Subprocess::Wait(int* ret) {
  return DoWait(ret, 0);
}

Status Subprocess::Wait() {
  int retcode = 0;
  RETURN_NOT_OK(Wait(&retcode));
  if (retcode == 0) {
    return Status::OK();
  }

  util::LogWaitCode(retcode, program_);
  return STATUS(
      RuntimeError,
      Format("Subprocess '$0' terminated with non-zero exit status $1", program_, retcode));
}

Status Subprocess::DoWait(int* ret, int options) {
  if (!ret) {
    return STATUS(InvalidArgument, "ret is NULL");
  }
  *ret = 0;

  pid_t child_pid = 0;
  {
    UniqueLock l(state_lock_);
    if (state_ == SubprocessState::kExited) {
      *ret = cached_rc_;
      return Status::OK();
    }
    if (state_ != SubprocessState::kRunning) {
      return STATUS(IllegalState, "DoWait called on a process that is not running");
    }
    child_pid = child_pid_;
  }

  CHECK_NE(child_pid, 0);

  int waitpid_ret_val;
  do {
    waitpid_ret_val = waitpid(child_pid, ret, options);
  } while (waitpid_ret_val == -1 && errno == EINTR);
  if (waitpid_ret_val == -1 && errno == ECHILD) {
    // The kernel auto-reaped the child while SIGCHLD was SIG_IGN (e.g. during webserver start),
    // so its exit status is lost.
    LOG(WARNING) << "Child " << child_pid << " of " << program_ << " was reaped elsewhere";
    waitpid_ret_val = child_pid;
    *ret = W_EXITCODE(255, 0);
  }
  if (waitpid_ret_val == -1) {
    return STATUS(RuntimeError, "Unable to wait on child", Errno(errno));
  }
  if ((options & WNOHANG) && waitpid_ret_val == 0) {
    return STATUS(TimedOut, "");
  }

  UniqueLock l(state_lock_);
  if (state_ == SubprocessState::kExited) {
    // A concurrent DoWait got here first; all callers return the status it recorded.
    *ret = cached_rc_;
    return Status::OK();
  }
  CHECK_EQ(waitpid_ret_val, child_pid_);
  child_pid_ = 0;
  cached_rc_ = *ret;
  state_ = SubprocessState::kExited;
  return Status::OK();
}

Status Subprocess::Kill(int signal) {
  return KillInternal(signal, /* must_be_running = */ true);
}

Status Subprocess::KillNoCheckIfRunning(int signal) {
  return KillInternal(signal, /* must_be_running = */ false);
}

Status Subprocess::KillInternal(int signal, bool must_be_running) {
  UniqueLock l(state_lock_);

  if (must_be_running) {
    CHECK_EQ(state_, SubprocessState::kRunning);
  } else if (state_ == SubprocessState::kNotStarted) {
    return STATUS(IllegalState, "Child process has not been started, cannot send signal");
  } else if (state_ == SubprocessState::kExited) {
    return STATUS(IllegalState, "Child process has exited, cannot send signal");
  }
  CHECK_NE(child_pid_, 0);

  if (kill(child_pid_, signal) != 0) {
    return STATUS(RuntimeError, "Unable to kill", Errno(errno));
  }
  return Status::OK();
}

std::pair<std::vector<std::string>, std::vector<char*>> Subprocess::GetCombinedEnv() {
  std::map<std::string, std::string> complete_env;
  for (char **env_var = environ; *env_var != nullptr; env_var++) {
    const char* equal_char = strchr(*env_var, '=');
    if (equal_char) {
      size_t name_length = equal_char - *env_var;
      complete_env[std::string(*env_var, name_length)] = equal_char + 1;
    }
  }
  for (const auto& env_kv : env_) {
    complete_env[env_kv.first] = env_kv.second;
  }

  std::vector<std::string> k_equals_v_strings;
  k_equals_v_strings.reserve(complete_env.size());

  std::vector<char*> envp;
  envp.reserve(complete_env.size() + 1);

  for (const auto& kv : complete_env) {
    k_equals_v_strings.push_back(yb::Format("$0=$1", kv.first, kv.second));
    envp.push_back(const_cast<char*>(k_equals_v_strings.back().c_str()));
  }
  envp.push_back(nullptr);

  return {std::move(k_equals_v_strings), std::move(envp)};
}

Result<std::vector<char*>> Subprocess::GetArgvPtrs() {
  if (argv_.size() < 1) {
    return STATUS(InvalidArgument, "argv must have at least one elem");
  }

  vector<char*> argv_ptrs;
  argv_ptrs.reserve(argv_.size() + 1);
  for (const string& arg : argv_) {
    argv_ptrs.push_back(const_cast<char*>(arg.c_str()));
  }
  argv_ptrs.push_back(nullptr);
  return argv_ptrs;
}

bool Subprocess::IsRunning() const {
  UniqueLock l(state_lock_);
  if (state_ == SubprocessState::kRunning) {
    CHECK_NE(child_pid_, 0);
    return kill(child_pid_, 0) == 0;
  }
  return false;
}

Status Subprocess::Call(const string& arg_str) {
  VLOG(2) << "Invoking command: " << arg_str;
  vector<string> argv = Split(arg_str, " ");
  return Call(argv);
}

Status Subprocess::Call(const vector<string>& argv, bool log_stdout_and_stderr) {
  Subprocess proc(argv[0], argv);
  return proc.Run(log_stdout_and_stderr);
}

Status Subprocess::Call(const vector<string>& argv, string* output, string* error) {
  Subprocess p(argv[0], argv);
  return p.Call(output, error);
}

Status Subprocess::Call(string* output, string* error) {
  StdFdTypes read_fds;
  if (output) {
    read_fds.Set(StdFdType::kOut);
    output->clear();
  }
  if (error) {
    read_fds.Set(StdFdType::kErr);
    error->clear();
  }

  for (const auto fd_type : read_fds) {
    SetFdShared(std::to_underlying(fd_type), SubprocessStreamMode::kPiped);
  }

  RETURN_NOT_OK_PREPEND(Start(), "Unable to fork " + argv_[0]);
  // On Linux the fd is released even if close() fails with EINTR, so it must not be retried.
  const int err = close(ReleaseChildStdinFd());
  if (PREDICT_FALSE(err != 0 && errno != EINTR)) {
    return STATUS(IOError, "Unable to close child process stdin", Errno(errno));
  }

  char buf[1024];

  if (read_fds.Any()) {
    std::vector<pollfd> pollfds;
    std::vector<std::string*> streams;
    for (const auto fd_type : read_fds) {
      int fd = CheckAndOffer(std::to_underlying(fd_type));
      pollfds.push_back(pollfd {
        .fd = fd,
        .events = POLLIN,
        .revents = 0,
      });
      streams.push_back(fd_type == StdFdType::kOut ? output : error);
    }

    bool done = false;
    while (!done) {
      int res = poll(pollfds.data(), static_cast<nfds_t>(pollfds.size()), /* timeout= */ -1);
      if (res <= 0) {
        LOG_IF(WARNING, res < 0 && errno != EINTR) << "Poll failed: " << strerror(errno);
        continue;
      }
      done = true;
      for (size_t i = 0; i != pollfds.size(); ++i) {
        if (pollfds[i].revents & (POLLHUP | POLLIN)) {
          auto n = read(pollfds[i].fd, buf, arraysize(buf));
          if (n < 0) {
            if (errno == EINTR) {
              // Not at EOF yet; poll again instead of dropping the rest of the output.
              done = false;
              continue;
            }
            return STATUS(IOError, "IO error reading from " + argv_[0], Errno(errno));
          }
          done = done && n == 0;
          streams[i]->append(buf, n);
        }
      }
    }
  }

  int retcode = 0;
  RETURN_NOT_OK_PREPEND(Wait(&retcode), "Unable to wait() for " + argv_[0]);

  if (PREDICT_FALSE(retcode != 0)) {
    return STATUS(RuntimeError, Format(
        "Subprocess '$0' terminated with non-zero exit status $1",
        argv_[0],
        retcode));
  }
  return Status::OK();
}

int Subprocess::CheckAndOffer(int stdfd) const {
  UniqueLock l(state_lock_);
  CHECK_EQ(state_, SubprocessState::kRunning);
  CHECK_EQ(fd_state_[stdfd], SubprocessStreamMode::kPiped);
  return child_fds_[stdfd];
}

int Subprocess::ReleaseChildFd(int stdfd) {
  UniqueLock l(state_lock_);
  CHECK_EQ(state_, SubprocessState::kRunning);
  CHECK_GE(child_fds_[stdfd], 0);
  CHECK_EQ(fd_state_[stdfd], SubprocessStreamMode::kPiped);
  int ret = child_fds_[stdfd];
  child_fds_[stdfd] = -1;
  return ret;
}

pid_t Subprocess::pid() const {
  UniqueLock l(state_lock_);
  CHECK_EQ(state_, SubprocessState::kRunning);
  return child_pid_;
}

SubprocessState Subprocess::state() const {
  UniqueLock l(state_lock_);
  return state_;
}

Result<Subprocess::ChildPipes> Subprocess::CreateChildPipes() {
  ChildPipes pipes;
  // Pipe from caller process to child's stdin
  // [0] = stdin for child, [1] = how parent writes to it
  if (fd_state_[STDIN_FILENO] == SubprocessStreamMode::kPiped) {
    RETURN_NOT_OK(STATUS_FROM_ERRNO_IF_NONZERO_RV(
        "pipe2 failed for stdin", pipe2(pipes.child_stdin, O_CLOEXEC)));
  }

  // Pipe from child's stdout back to caller process
  // [0] = how parent reads from child's stdout, [1] = how child writes to it
  if (fd_state_[STDOUT_FILENO] == SubprocessStreamMode::kPiped) {
    RETURN_NOT_OK(STATUS_FROM_ERRNO_IF_NONZERO_RV(
        "pipe2 failed for stdout", pipe2(pipes.child_stdout, O_CLOEXEC)));
  }
  // Pipe from child's stderr back to caller process
  // [0] = how parent reads from child's stderr, [1] = how child writes to it
  if (fd_state_[STDERR_FILENO] == SubprocessStreamMode::kPiped) {
    RETURN_NOT_OK(STATUS_FROM_ERRNO_IF_NONZERO_RV(
        "pipe2 failed for stderr", pipe2(pipes.child_stderr, O_CLOEXEC)));
  }

  return pipes;
}

Status Subprocess::ConfigureFileActionsForPosixSpawn(
    posix_spawn_file_actions_t* file_actions,
    const Subprocess::ChildPipes& child_pipes) {
  // stdin
  if (fd_state_[STDIN_FILENO] == SubprocessStreamMode::kPiped) {
    RETURN_ON_ERRNO_RV_FN_CALL(
        posix_spawn_file_actions_adddup2, file_actions, child_pipes.child_stdin[0], STDIN_FILENO);
  }

  RETURN_NOT_OK(ConfigureOutputStreamActionForPosixSpawn(
      file_actions, STDOUT_FILENO, child_pipes.child_stdout[1]));
  RETURN_NOT_OK(ConfigureOutputStreamActionForPosixSpawn(
      file_actions, STDERR_FILENO, child_pipes.child_stderr[1]));

  return Status::OK();
}

Status Subprocess::ConfigureOutputStreamActionForPosixSpawn(
    posix_spawn_file_actions_t* file_actions, int out_stream_fd, int pipe_input_fd) {
  SCHECK_FORMAT(
      out_stream_fd == STDOUT_FILENO || out_stream_fd == STDERR_FILENO,
      IllegalState,
      "out_stream_fd must be one of STDOUT_FILENO ($0) or STDERR_FILENO ($1), but is $2",
      STDOUT_FILENO, STDERR_FILENO, out_stream_fd);

  switch (fd_state_[out_stream_fd]) {
    case SubprocessStreamMode::kPiped: {
      RETURN_ON_ERRNO_RV_FN_CALL(
          posix_spawn_file_actions_adddup2, file_actions, pipe_input_fd, out_stream_fd);
      break;
    }
    case SubprocessStreamMode::kDisabled: {
      RETURN_ON_ERRNO_RV_FN_CALL(
          posix_spawn_file_actions_addopen, file_actions, out_stream_fd, "/dev/null", O_WRONLY,
          0 /* mode */);
      break;
    }
    default:
      break;
  }
  return Status::OK();
}

Result<std::vector<int>> Subprocess::CloseFileDescriptorsForPosixSpawn(
    posix_spawn_file_actions_t* file_actions) {
  DIR* fd_dir = VERIFY_RESULT(OpenProcFdDir());
  SCHECK_NOTNULL(fd_dir);
  auto scope_exit_fd_dir = ScopeExit([fd_dir]() {
    CloseProcFdDir(fd_dir);
  });

  int dir_fd = dirfd(fd_dir);
  struct DIRENT* ent;
  std::vector<int> fds_to_close;
  while ((ent = READDIR(fd_dir)) != nullptr) {
    int32_t fd;
    if (!safe_strto32(ent->d_name, &fd)) continue;
    if (fd == STDIN_FILENO  ||
        fd == STDOUT_FILENO ||
        fd == STDERR_FILENO ||
        fd == dir_fd ||
        ns_fds_inherited_.count(fd)) {
      continue;
    }

    int fcntl_result = fcntl(fd, F_GETFD);
    if (fcntl_result != 0) {
      int fcntl_errno = errno;
      if (fcntl_result == FD_CLOEXEC) {
        VLOG(1) << "fcntl(fd=" << fd << ", F_GETFD) is FD_CLOEXEC (" << FD_CLOEXEC << ") "
                << ", skipping posix_spawn_file_actions_addclose";
        continue;
      }
      if (fcntl_result != 0) {
        if (fcntl_result == -1 && fcntl_errno == EBADF) {
          // This is an expected combination, only print a VLOG.
          VLOG(1) << "fcntl(fd=" << fd << ", F_GETFD) is -1 and errno is EBADF ("
                  << EBADF << "): skipping posix_spawn_file_actions_addclose (already closed?)";
          continue;
        }
        LOG(WARNING) << "fcntl(fd=" << fd << ", F_GETFD) is " << fcntl_result << ", errno="
                     << fcntl_errno << " (" << strerror(fcntl_errno) << "): an unexpected "
                     << "combination. Skipping posix_spawn_file_actions_addclose.";
        continue;
      }
    }
    VLOG(1) << "Calling posix_spawn_file_actions_addclose for fd=" << fd;
    RETURN_ON_ERRNO_RV_FN_CALL(posix_spawn_file_actions_addclose, file_actions, fd);
    fds_to_close.push_back(fd);
  }
  return fds_to_close;
}

void Subprocess::FinalizeParentSideOfPipes(const Subprocess::ChildPipes& child_pipes) {
  // Close child's side of the pipes.
  if (fd_state_[STDIN_FILENO] == SubprocessStreamMode::kPiped) {
    close(child_pipes.child_stdin[0]);
  }
  if (fd_state_[STDOUT_FILENO] == SubprocessStreamMode::kPiped) {
    close(child_pipes.child_stdout[1]);
  }
  if (fd_state_[STDERR_FILENO] == SubprocessStreamMode::kPiped) {
    close(child_pipes.child_stderr[1]);
  }

  // Keep parent's side of the pipes.
  child_fds_[STDIN_FILENO] = child_pipes.child_stdin[1];
  child_fds_[STDOUT_FILENO] = child_pipes.child_stdout[0];
  child_fds_[STDERR_FILENO] = child_pipes.child_stderr[0];
}

Status Subprocess::WaitNoBlock(int* ret) {
  return DoWait(ret, WNOHANG);
}

}  // namespace yb
