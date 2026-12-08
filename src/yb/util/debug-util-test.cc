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

#include <signal.h>

#include <regex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>
#include <set>

#include "yb/util/logging.h"

#include "yb/gutil/ref_counted.h"

#include "yb/util/countdown_latch.h"
#include "yb/util/debug-util.h"
#include "yb/util/debug/long_operation_tracker.h"
#include "yb/util/scope_exit.h"
#include "yb/util/stack_trace_tracker.h"
#include "yb/util/test_macros.h"
#include "yb/util/test_util.h"
#include "yb/util/thread.h"
#include "yb/util/tsan_util.h"
#include "yb/util/test_thread_holder.h"
#include "yb/util/lockfree.h"
#include "yb/util/random_util.h"
#include "yb/util/tostring.h"

using std::string;
using std::vector;

using namespace std::literals;

DECLARE_bool(track_stack_traces);
DECLARE_bool(stack_trace_symbolize);
DECLARE_bool(TEST_disable_thread_stack_collection_wait);

namespace yb {

class DebugUtilTest : public YBTest {
 protected:
  void WaitForSleeperThreadNameInStackTrace(ThreadIdForStack thread_id) {
    string stack;
    for (int i = 0; i < 10000; i++) {
      stack = DumpThreadStack(thread_id);
      if (stack.find("SleeperThread") != string::npos) break;
      SleepFor(MonoDelta::FromMicroseconds(100));
    }
    ASSERT_STR_CONTAINS(stack, "SleeperThread");
  }
};

TEST_F(DebugUtilTest, TestStackTrace) {
  StackTrace t;
  t.Collect(1);
  string trace = t.Symbolize();
  LOG(INFO) << "Trace:\n" << trace;
  ASSERT_STR_CONTAINS(trace, "yb::DebugUtilTest_TestStackTrace_Test::TestBody");
  ASSERT_STR_CONTAINS(trace, "testing::internal::UnitTestImpl::RunAllTests()");
  ASSERT_STR_CONTAINS(trace, "main");
}

TEST_F(DebugUtilTest, TestGetStackTrace) {
  string stack_trace = GetStackTrace();

  const std::string kExpectedLineFormatNoFileLineReStr = R"#(\s*@\s+0x[0-9a-f]+\s+.*)#";
  SCOPED_TRACE(Format("Regex with no file/line: $0", kExpectedLineFormatNoFileLineReStr));
  const std::string kFileLineReStr = R"#(\S+:\d+:)#";
  const std::string kFileLineInBracesReStr = R"#( \(\S+:\d+\))#";

  const std::regex kExpectedLineFormatNoFileLineRe("^" + kExpectedLineFormatNoFileLineReStr + "$");
  const std::regex kExpectedLineFormatWithFileLineRe(
      "^" + kFileLineReStr + kExpectedLineFormatNoFileLineReStr + "$");
  const std::regex kExpectedLineFormatWithFileLineInBracesRe(
      "^" + kExpectedLineFormatNoFileLineReStr + kFileLineInBracesReStr + "$");
  const std::regex kNilUnknownRe(R"#(^\s*@\s+\(nil\)\s+\(unknown\)$)#");

  // Expected line format:
  // @ 0x41255d yb::DebugUtilTest_TestGetStackTrace_Test::TestBody() (yb/util/debug-util-test.cc:85)
  // or
  // ../../src/yb/util/debug-util-test.cc:85: @ 0x270715
  // yb::DebugUtilTest_TestGetStackTrace_Test::TestBody()
  SCOPED_TRACE(Format("Stack trace to be checked:\n:$0", stack_trace));
  std::stringstream ss(stack_trace);
  std::smatch match;

  int with_file_line __attribute__((unused)) = 0;
  int without_file_line  __attribute__((unused)) = 0;
  int unmatched = 0;
  int num_lines = 0;
  std::ostringstream debug_info;
  std::string next_line;
  std::getline(ss, next_line);
  while (ss) {
    const auto line = next_line;
    std::getline(ss, next_line);
    if (std::regex_match(line, match, kExpectedLineFormatWithFileLineRe) ||
        std::regex_match(line, match, kExpectedLineFormatWithFileLineInBracesRe)) {
      ++with_file_line;
      debug_info << "Line matched regex with file/line number: " << line << std::endl;
    } else if (std::regex_match(line, match, kExpectedLineFormatNoFileLineRe)) {
      ++without_file_line;
      debug_info << "Line matched regex without file/line number: " << line << std::endl;
    } else if (!ss && std::regex_match(line, match, kNilUnknownRe)) {
      debug_info << "Last line matched '(nil) (unknown)' pattern: " << line << std::endl;
    } else {
      ++unmatched;
      debug_info << "Line did not match either regex: " << line << std::endl;
    }
    ++num_lines;
  }
  SCOPED_TRACE(debug_info.str());
  ASSERT_EQ(unmatched, 0);
  ASSERT_GE(num_lines, 0);
#if defined(__linux__) && !defined(NDEBUG)
  ASSERT_GE(with_file_line, 0);
#else
  ASSERT_GE(without_file_line, 0);
#endif
}

TEST_F(DebugUtilTest, TestStackTraceNoSymbolize) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_stack_trace_symbolize) = false;
  auto se = ScopeExit([] { ANNOTATE_UNPROTECTED_WRITE(FLAGS_stack_trace_symbolize) = true; });

  StackTrace t;
  t.Collect(1);
  for (const auto& trace : {t.Symbolize(), GetStackTrace()}) {
    LOG(INFO) << "Trace:\n" << trace;
    // Every frame is "@ 0x<pc> (<module>+0x<offset>)", no symbol names.
    const std::regex kLineRe(R"#(^\s*@\s+0x[0-9a-f]+ \(\S+\+0x[0-9a-f]+\)$)#");
    std::stringstream ss(trace);
    std::string line;
    int num_lines = 0;
    while (std::getline(ss, line)) {
      SCOPED_TRACE(line);
      ASSERT_TRUE(std::regex_match(line, kLineRe));
      ++num_lines;
    }
    ASSERT_GT(num_lines, 2);
    ASSERT_STR_NOT_CONTAINS(trace, "TestBody");
    // TestBody is the top frame, or the second one when GetStackTrace() reports itself first.
    auto second_newline = trace.find('\n', trace.find('\n') + 1);
    ASSERT_STR_CONTAINS(trace.substr(0, second_newline), "debug-util-test");
  }
}

// DumpThreadStack is only supported on Linux, since the implementation relies
// on the tgkill syscall which is not portable.
//
// TODO: it might be possible to enable other tests in this section to work on macOS.

TEST_F(DebugUtilTest, TestStackTraceInvalidTid) {
#if defined(__linux__)
  ThreadIdForStack bad_tid = 1;
#else
  ThreadIdForStack bad_tid = reinterpret_cast<ThreadIdForStack>(1);
#endif
  string s = DumpThreadStack(bad_tid);
  ASSERT_STR_CONTAINS(s, "Unable to deliver signal");
}

TEST_F(DebugUtilTest, TestStackTraceSelf) {
  string s = DumpThreadStack(Thread::CurrentThreadIdForStack());
  ASSERT_STR_CONTAINS(s, "yb::DebugUtilTest_TestStackTraceSelf_Test::TestBody()");
}

#if defined(__linux__)

TEST_F(DebugUtilTest, TestStackTraceMainThread) {
  string s = DumpThreadStack(getpid());
  ASSERT_STR_CONTAINS(s, "yb::DebugUtilTest_TestStackTraceMainThread_Test::TestBody()");
}

#endif

namespace {

void SleeperThread(CountDownLatch* l) {
  // We use an infinite loop around WaitFor() instead of a normal Wait()
  // so that this test passes in TSAN. Without this, we run into this TSAN
  // bug which prevents the sleeping thread from handling signals:
  // https://code.google.com/p/thread-sanitizer/issues/detail?id=91
  while (!l->WaitFor(MonoDelta::FromMilliseconds(10))) {
  }
}

void fake_signal_handler(int signum) {}

bool IsSignalHandlerRegistered(int signum) {
  struct sigaction cur_action;
  CHECK_EQ(0, sigaction(signum, nullptr, &cur_action));
  return cur_action.sa_handler != SIG_DFL;
}

} // anonymous namespace

TEST_F(DebugUtilTest, TestSignalStackTrace) {
  CountDownLatch l(1);
  scoped_refptr<Thread> t;
  ASSERT_OK(Thread::Create("test", "test thread", &SleeperThread, &l, &t));

  // We have to loop a little bit because it takes a little while for the thread
  // to start up and actually call our function.
  WaitForSleeperThreadNameInStackTrace(t->tid_for_stack());

  // Test that we can change the signal and that the stack traces still work,
  // on the new signal.
  ASSERT_FALSE(IsSignalHandlerRegistered(SIGUSR1));
  ASSERT_OK(SetStackTraceSignal(SIGUSR1));

  // Should now be registered.
  ASSERT_TRUE(IsSignalHandlerRegistered(SIGUSR1));

  // SIGUSR2 should be relinquished.
  ASSERT_FALSE(IsSignalHandlerRegistered(SIGUSR2));

  // Stack traces should work using the new handler. We've had a test failure here when we ust had
  // a one-time check, so we do the same waiting loop as in the beginning of the test.
  WaitForSleeperThreadNameInStackTrace(t->tid_for_stack());

  // Switch back to SIGUSR2 and ensure it changes back.
  ASSERT_OK(SetStackTraceSignal(SIGUSR2));
  ASSERT_TRUE(IsSignalHandlerRegistered(SIGUSR2));
  ASSERT_FALSE(IsSignalHandlerRegistered(SIGUSR1));

  // Stack traces should work using the new handler. Also has a test failure here, so using a retry
  // loop.
  WaitForSleeperThreadNameInStackTrace(t->tid_for_stack());

  // Register our own signal handler on SIGUSR1, and ensure that
  // we get a bad Status if we try to use it.
  signal(SIGUSR1, &fake_signal_handler);
  ASSERT_STR_CONTAINS(SetStackTraceSignal(SIGUSR1).ToString(),
                      "Unable to install signal handler");
  signal(SIGUSR1, SIG_IGN);

  // Stack traces should be disabled
  ASSERT_STR_CONTAINS(DumpThreadStack(t->tid_for_stack()), "Unable to take thread stack");

  // Re-enable so that other tests pass.
  ASSERT_OK(SetStackTraceSignal(SIGUSR2));

  // Allow the thread to finish.
  l.CountDown();
  t->Join();
}

#if defined(__linux__)

// Test which dumps all known threads within this process.
// We don't validate the results in any way -- but this verifies that we can
// dump library threads such as the libc timer_thread and properly time out.
TEST_F(DebugUtilTest, TestDumpAllThreads) {
  std::vector<pid_t> tids;
  ASSERT_OK(ListThreads(&tids));
  for (pid_t tid : tids) {
    LOG(INFO) << DumpThreadStack(tid);
  }
}

#endif

// This will probably be really slow on Mac OS X, so only enabling on Linux.
TEST_F(DebugUtilTest, TestGetStackTraceInALoop) {
  for (int i = 1; i <= 10000; ++i) {
    GetStackTrace();
  }
}

// TODO: enable this test when we fully fix https://github.com/yugabyte/yugabyte-db/issues/6672.
TEST_F(DebugUtilTest, YB_DISABLE_TEST(GetStackTraceParallelWithDumpThreadStack)) {
  std::atomic<ThreadIdForStack> get_stack_trace_thread_id;

  CountDownLatch get_stack_trace_thread_started(1);
  CountDownLatch dump_started(1);

  std::thread thread1([&] {
    get_stack_trace_thread_id = Thread::CurrentThreadIdForStack();
    get_stack_trace_thread_started.CountDown();
    dump_started.Wait();
    LOG(INFO) << "Starting GetStacktrace loop";
    for (int i = 0; i < 10000; i++) {
      const auto s = GetStackTrace();
      if (i == 0) {
        LOG(INFO) << "My stack trace: " << s;
      }
    }
  });

  get_stack_trace_thread_started.Wait();
  std::vector<std::thread> dump_threads;
  for (int t = 0; t < 10; ++t) {
    dump_threads.emplace_back([&] {
      const auto thread_id = get_stack_trace_thread_id.load();
      LOG(INFO) << "Starting dump loop";
      for (int i = 0; i < 10000; ++i) {
        const auto s = ThreadStack(thread_id);
        if (i == 0) {
          LOG(INFO) << (s.ok() ? "Got stacktrace" : AsString(s.status()));
        }
      }
    });
  }
  LOG(INFO) << "Started dump loops";
  std::this_thread::sleep_for(1s);
  dump_started.CountDown();

  thread1.join();
  for (auto& thread : dump_threads) {
    thread.join();
  }
  LOG(INFO) << "Done";
}

TEST_F(DebugUtilTest, TestConcurrentStackTrace) {
  constexpr size_t kTotalThreads = 10;
  constexpr size_t kNumCycles = 100;
  std::vector<std::thread> threads;
  LOG(INFO) << "Spawning threads";
  while (threads.size() != kTotalThreads) {
    threads.emplace_back([] {
      LOG(INFO) << "Thread started";
      for (size_t i = 0; i != kNumCycles; ++i) {
        GetStackTrace();
      }
      LOG(INFO) << "Thread finished";
    });
  }

  LOG(INFO) << "Joining thread";
  for (auto& thread : threads) {
    thread.join();
  }
}

TEST_F(DebugUtilTest, TestStackTraceSignalDuringAllocation) {
  constexpr size_t kNumThreads = 10;
  TestThreadHolder thread_holder;
  // Each thread has a queue from which it consumes entries. Each thread will add entries to
  // a random thread's queue.

  struct Entry : public MPSCQueueEntry<Entry> {
    char* bytes = nullptr;

    explicit Entry(char* bytes_) : bytes(bytes_) {}
    ~Entry() {
      if (bytes) {
        free(bytes);
        bytes = nullptr;
      }
    }
  };

  std::vector<std::unique_ptr<MPSCQueue<Entry>>> queues;
  for (size_t i = 0; i < kNumThreads; ++i) {
    queues.push_back(std::make_unique<MPSCQueue<Entry>>());
  }

  std::mutex thread_ids_mutex;
  std::vector<ThreadIdForStack> thread_ids;

  CountDownLatch start_latch(kNumThreads);

  for (size_t i = 0; i < kNumThreads; ++i) {
    thread_holder.AddThreadFunctor([
        &thread_ids_mutex,
        &start_latch,
        &thread_ids,
        &queues,
        thread_index = i,
        &stop = thread_holder.stop_flag()
      ]() {
      {
        std::lock_guard lock(thread_ids_mutex);
        thread_ids.push_back(Thread::CurrentThreadIdForStack());
      }
      start_latch.CountDown();
      while (!stop.load(std::memory_order_acquire)) {
        if (RandomUniformBool()) {
          // Allocate between 1 and 16 KB, with some random jitter.
          size_t allocation_size =
              (1L << RandomUniformInt(0, 10)) * RandomUniformInt(1, 16) + RandomUniformInt(1, 128);
          char* bytes = pointer_cast<char*>(malloc(allocation_size));
          size_t target_thread = RandomUniformInt<size_t>(0, kNumThreads - 1);
          Entry* entry = new Entry(bytes);
          queues[target_thread]->Push(entry);
        } else {
          Entry* entry = queues[thread_index]->Pop();
          delete entry;
        }
      }
    });
  }
  // Wait until all threads start running.
  start_latch.Wait();
  auto deadline = MonoTime::Now() + 10s;

  // Every empty result must say why; see HandleStackTraceSignal. A thread that misses the
  // ThreadStacks deadline is reported by the caller, not the handler, and is allowed.
  int num_in_alloc_dealloc = 0;
  int num_collecting = 0;
  int num_timed_out = 0;

  // Keep dumping thread stacks.
  while (MonoTime::Now() < deadline) {
    for (size_t i = 0; i < 100; ++i) {
      auto stacks = ThreadStacks(thread_ids);
      int num_ok = 0;
      int num_errors = 0;
      int num_empty_stacks = 0;
      std::set<std::string> error_statuses;
      for (const auto& stack : stacks) {
        if (stack.ok()) {
          if (*stack) {
            num_ok++;
          } else {
            num_empty_stacks++;
          }
        } else {
          const auto status_str = stack.status().ToString();
          if (status_str.find(kThreadStackInAllocDeallocMsg) != std::string::npos) {
            ++num_in_alloc_dealloc;
          } else if (status_str.find(kThreadStackCollectingMsg) != std::string::npos) {
            ++num_collecting;
          } else if (status_str.find(kThreadStackTimedOutMsg) != std::string::npos) {
            ++num_timed_out;
          } else {
            FAIL() << "Unexpected error status: " << status_str;
          }
          error_statuses.insert(status_str);
          num_errors++;
        }
      }
      if (num_errors || num_empty_stacks) {
        LOG(WARNING) << "OK stacks: " << num_ok << ", error stacks: " << num_errors
                     << ", empty stacks: " << num_empty_stacks
                     << ", errors statuses: " << ToString(error_statuses);
      }
    }
  }
  thread_holder.Stop();
  thread_holder.JoinAll();

  LOG(INFO) << "Empty stacks inside tcmalloc alloc/dealloc: " << num_in_alloc_dealloc
            << ", during another stack collection: " << num_collecting
            << ", timed out: " << num_timed_out;
#if YB_GOOGLE_TCMALLOC
  ASSERT_GT(num_in_alloc_dealloc, 0);
#endif

  for (size_t i = 0; i < kNumThreads; ++i) {
    auto& queue = queues[i];
    while (auto* entry = queue->Pop()) {
      delete entry;
    }
  }
}

class TestLogSink : public google::LogSink {
 public:
  void send(google::LogSeverity severity, const char* full_filename,
            const char* base_filename, int line,
            const struct ::tm* tm_time,
            const char* message, size_t message_len) override {
    std::lock_guard lock(mutex_);
    log_messages_.emplace_back(message, message_len);
  }

  size_t MessagesSize() {
    std::lock_guard lock(mutex_);
    return log_messages_.size();
  }

  std::string MessageAt(size_t idx) {
    std::lock_guard lock(mutex_);
    return log_messages_[idx];
  }

  size_t CountMessagesContaining(const std::string& substring) {
    std::lock_guard lock(mutex_);
    size_t result = 0;
    for (const auto& message : log_messages_) {
      if (message.find(substring) != std::string::npos) {
        ++result;
      }
    }
    return result;
  }

  std::string FirstMessageContaining(const std::string& substring) {
    std::lock_guard lock(mutex_);
    for (const auto& message : log_messages_) {
      if (message.find(substring) != std::string::npos) {
        return message;
      }
    }
    return std::string();
  }

 private:
  std::mutex mutex_;
  std::vector<std::string> log_messages_;
};

TEST_F(DebugUtilTest, LongOperationTracker) {
#ifndef NDEBUG
  const auto kTimeMultiplier = RegularBuildVsSanitizers(3, 10);
#else
  const auto kTimeMultiplier = 1;
#endif

  const auto kShortDuration = 100ms * kTimeMultiplier;
  const auto kMidDuration = 400ms * kTimeMultiplier;
  const auto kLongDuration = 1000ms * kTimeMultiplier;
  TestLogSink log_sink;
  google::AddLogSink(&log_sink);
  auto se = ScopeExit([&log_sink] {
    google::RemoveLogSink(&log_sink);
  });

  {
    LongOperationTracker tracker("Op1", kLongDuration);
    std::this_thread::sleep_for(kShortDuration);
  }
  {
    LongOperationTracker tracker("Op2", kShortDuration);
    std::this_thread::sleep_for(kLongDuration);
  }
  {
    LongOperationTracker tracker1("Op3", kLongDuration);
    LongOperationTracker tracker2("Op4", kShortDuration);
    std::this_thread::sleep_for(kMidDuration);
  }

  std::this_thread::sleep_for(kLongDuration);

  if (IsSanitizer()) {
    ASSERT_EQ(log_sink.MessagesSize(), 0);
  } else {
    ASSERT_EQ(log_sink.MessagesSize(), 4);
    ASSERT_STR_CONTAINS(log_sink.MessageAt(0), "Op2");
    ASSERT_STR_CONTAINS(log_sink.MessageAt(1), "Op2");
    ASSERT_STR_CONTAINS(log_sink.MessageAt(2), "Op4");
    ASSERT_STR_CONTAINS(log_sink.MessageAt(3), "Op4");
  }
}

TEST_F(DebugUtilTest, LongOperationTrackerInline) {
  TestLogSink log_sink;
  google::AddLogSink(&log_sink);
  auto se = ScopeExit([&log_sink] {
    google::RemoveLogSink(&log_sink);
  });

  {
    ScopedInlineLongOperationTracking inline_tracking;
    {
      LongOperationTracker tracker("InlineFast", 1000ms);
    }
    {
      LongOperationTracker tracker("InlineSlow", 50ms);
      LongOperationTracker moved(std::move(tracker));
      std::this_thread::sleep_for(200ms);
    }
    LongOperationTracker assigned;
    assigned = LongOperationTracker("InlineAssigned", 50ms);
    std::this_thread::sleep_for(200ms);
    // Replacing a late operation reports it.
    assigned = LongOperationTracker();
  }
  // Leave time for a checker thread report, which inline operations must not get.
  std::this_thread::sleep_for(500ms);

  if (IsSanitizer()) {
    ASSERT_EQ(log_sink.MessagesSize(), 0);
    return;
  }
  ASSERT_EQ(log_sink.MessagesSize(), 2);
  ASSERT_STR_CONTAINS(log_sink.MessageAt(0), "InlineSlow took a long time");
  ASSERT_STR_CONTAINS(log_sink.MessageAt(1), "InlineAssigned took a long time");
}

// Stress concurrent registration and completion of tracked operations to exercise the
// lock-free intake path of LongOperationTrackerHelper and reference transfer to the checker
// thread.
TEST_F(DebugUtilTest, LongOperationTrackerStress) {
  constexpr int kNumThreads = 8;
  const auto kRunTime = 3s;
  // Deadline long enough that operations normally complete in time, short enough that the
  // checker thread pops expired entries while the test is running.
  const auto kDeadline = 500ms;

  TestThreadHolder thread_holder;
  for (int i = 0; i != kNumThreads; ++i) {
    thread_holder.AddThreadFunctor([&stop = thread_holder.stop_flag(), kDeadline] {
      while (!stop.load(std::memory_order_acquire)) {
        LongOperationTracker tracker("StressOp", kDeadline);
        // Cover move construction and move assignment while the operation is registered.
        LongOperationTracker moved(std::move(tracker));
        tracker = std::move(moved);
        std::this_thread::sleep_for(100us);
      }
    });
  }
  thread_holder.WaitAndStop(kRunTime);
}

// Verifies that the checker thread keeps detecting overdue operations while registration
// traffic is running, and that operations completing before their deadline are not reported.
// A synchronous burst larger than the checker's per-iteration drain bound guarantees that the
// bounded-drain path runs repeatedly while the overdue operations are pending. A genuine
// indefinite overload, with producers outpacing the checker forever, cannot be reproduced
// deterministically, so this test exercises the bounded-drain code path rather than proving
// starvation freedom.
//
// Also verifies that move construction and move assignment clear the moved-from tracker: the
// moved-from trackers are destroyed after the deadline has passed, so a stale reference left
// behind by either move would produce an extra "took a long time" warning and fail the exact
// count checks below.
TEST_F(DebugUtilTest, LongOperationTrackerUnderLoad) {
#ifndef NDEBUG
  const auto kTimeMultiplier = RegularBuildVsSanitizers(3, 10);
#else
  const auto kTimeMultiplier = 1;
#endif

  const auto kOverdueDuration = 100ms * kTimeMultiplier;
  // Long enough that traffic operations never expire, even on heavily loaded test hosts.
  const auto kTrafficDuration = 60s;
  constexpr int kNumThreads = 8;
  // Significantly more than the checker's drain bound of 1000 registrations per iteration.
  constexpr int kBurstSize = 50000;

  TestLogSink log_sink;
  google::AddLogSink(&log_sink);
  auto se = ScopeExit([&log_sink] {
    google::RemoveLogSink(&log_sink);
  });

  TestThreadHolder thread_holder;
  for (int i = 0; i != kNumThreads; ++i) {
    thread_holder.AddThreadFunctor([&stop = thread_holder.stop_flag(), kTrafficDuration] {
      while (!stop.load(std::memory_order_acquire)) {
        LongOperationTracker tracker("TrafficOp", kTrafficDuration);
        std::this_thread::sleep_for(10us);
      }
    });
  }

  {
    LongOperationTracker move_ctor_source("MoveCtorOp", kOverdueDuration);
    LongOperationTracker move_ctor_target(std::move(move_ctor_source));

    LongOperationTracker move_assign_source("MoveAssignOp", kOverdueDuration);
    LongOperationTracker move_assign_target;
    move_assign_target = std::move(move_assign_source);

    for (int i = 0; i != kBurstSize; ++i) {
      LongOperationTracker tracker("TrafficOp", kTrafficDuration);
    }

    // The checker thread must report both overdue operations while traffic is still running.
    const auto deadline = CoarseMonoClock::now() + 10s * kTimeMultiplier;
    while (!IsSanitizer() &&
           (log_sink.CountMessagesContaining("MoveCtorOp") == 0 ||
            log_sink.CountMessagesContaining("MoveAssignOp") == 0)) {
      ASSERT_LT(CoarseMonoClock::now(), deadline)
          << "Timed out waiting for the overdue operation warnings";
      std::this_thread::sleep_for(10ms);
    }
    // All four trackers are destroyed here, after the deadline has passed. Only the two
    // targets hold operations, so exactly one destructor warning per operation is expected.
  }

  thread_holder.Stop();

  if (IsSanitizer()) {
    ASSERT_EQ(log_sink.CountMessagesContaining("MoveCtorOp"), 0);
    ASSERT_EQ(log_sink.CountMessagesContaining("MoveAssignOp"), 0);
    ASSERT_EQ(log_sink.CountMessagesContaining("TrafficOp"), 0);
  } else {
    for (const auto* operation : {"MoveCtorOp", "MoveAssignOp"}) {
      // Exactly two warnings per overdue operation: the stack trace warning from the checker
      // thread and the "took a long time" warning from the destructor of the move target.
      ASSERT_EQ(log_sink.CountMessagesContaining(std::string(operation) + " running for"), 1)
          << operation;
      ASSERT_EQ(log_sink.CountMessagesContaining(std::string(operation) + " took a long time"), 1)
          << operation;
      ASSERT_EQ(log_sink.CountMessagesContaining(operation), 2) << operation;
      // The checker thread warning identifies the thread that registered the operation.
      ASSERT_STR_CONTAINS(
          log_sink.FirstMessageContaining(std::string(operation) + " running for"), "in thread");
    }
    // Operations that completed before their deadline must not be reported.
    ASSERT_EQ(log_sink.CountMessagesContaining("TrafficOp"), 0);
  }
}

// A short-deadline operation registered behind a large intake backlog. The intake queue is FIFO,
// so the checker thread adopts this operation only after it has drained the older long-deadline
// registrations. The stack trace warning must still be logged while the operation is running,
// and within a bounded delay after its deadline, i.e. the backlog does not stall detection.
TEST_F(DebugUtilTest, LongOperationTrackerShortDeadlineBehindBacklog) {
#ifndef NDEBUG
  const auto kTimeMultiplier = RegularBuildVsSanitizers(3, 10);
#else
  const auto kTimeMultiplier = 1;
#endif

  // Stays below the checker's short deadline threshold (200ms) in regular builds, so this also
  // exercises the short deadline wakeup path.
  const auto kShortDuration = 20ms * kTimeMultiplier;
  // Generous bound on how long after the deadline the stack trace warning must be observed.
  // The checker's scan interval is 100ms, the rest is slack for draining the backlog on loaded
  // test hosts.
  const auto kDetectionLatencyBound = 500ms * kTimeMultiplier;
  // Long enough that backlog operations never expire.
  const auto kBacklogDuration = 60s;
  constexpr int kNumThreads = 8;
  // Significantly more than the checker's drain bound of 1000 registrations per iteration.
  constexpr int kBacklogPerThread = 25000;

  TestLogSink log_sink;
  google::AddLogSink(&log_sink);
  auto se = ScopeExit([&log_sink] {
    google::RemoveLogSink(&log_sink);
  });

  // Keep the backlog operations alive so that they occupy the intake queue and the checker's
  // priority queue as live long-deadline operations while the short one is processed.
  std::vector<std::vector<LongOperationTracker>> backlog(kNumThreads);
  {
    // Register the backlog concurrently from several threads, so that registrations outpace the
    // single checker thread and a real backlog accumulates in the intake queue.
    TestThreadHolder thread_holder;
    for (int i = 0; i != kNumThreads; ++i) {
      thread_holder.AddThreadFunctor([&ops = backlog[i], kBacklogDuration] {
        ops.reserve(kBacklogPerThread);
        for (int j = 0; j != kBacklogPerThread; ++j) {
          ops.emplace_back("BacklogOp", kBacklogDuration);
        }
      });
    }
    thread_holder.JoinAll();
  }

  {
    LongOperationTracker short_op("ShortOp", kShortDuration);
    const auto deadline = CoarseMonoClock::now() + kShortDuration;

    // Wait for the checker thread to report the running operation.
    const auto timeout = deadline + 10s * kTimeMultiplier;
    while (!IsSanitizer() && log_sink.CountMessagesContaining("ShortOp running for") == 0) {
      ASSERT_LT(CoarseMonoClock::now(), timeout)
          << "Timed out waiting for the short deadline operation warning";
      std::this_thread::sleep_for(1ms);
    }
    const auto detected_at = CoarseMonoClock::now();

    if (!IsSanitizer()) {
      ASSERT_LT(detected_at - deadline, kDetectionLatencyBound)
          << "Stack trace warning delayed by " << MonoDelta(detected_at - deadline)
          << " after the deadline";
    }
    // short_op is destroyed here, after its deadline, producing the destructor warning.
  }

  backlog.clear();

  if (IsSanitizer()) {
    ASSERT_EQ(log_sink.CountMessagesContaining("ShortOp"), 0);
    ASSERT_EQ(log_sink.CountMessagesContaining("BacklogOp"), 0);
  } else {
    ASSERT_EQ(log_sink.CountMessagesContaining("ShortOp running for"), 1);
    ASSERT_EQ(log_sink.CountMessagesContaining("ShortOp took a long time"), 1);
    ASSERT_EQ(log_sink.CountMessagesContaining("ShortOp"), 2);
    ASSERT_STR_CONTAINS(log_sink.FirstMessageContaining("ShortOp running for"), "in thread");
    // Backlog operations completed well before their deadline and must not be reported.
    ASSERT_EQ(log_sink.CountMessagesContaining("BacklogOp"), 0);
  }
}

TEST_F(DebugUtilTest, YB_DISABLE_TEST_ON_MACOS(TestGetStackTraceWhileCreatingThreads)) {
  // This test makes sure we can collect stack traces while threads are being created.
  // We create 10 threads that create threads in a loop. Then we create 100 threads that collect
  // stack traces from the other 10 threads.
  std::atomic<bool> stop = false;
  TestThreadHolder thread_holder;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_disable_thread_stack_collection_wait) = true;

  // Run this once so that all first time initialization routines are executed.
  DumpThreadStack(Thread::CurrentThreadIdForStack());

  std::set<ThreadIdForStack> thread_ids_to_dump;
  auto dump_threads_fn = [&thread_ids_to_dump, &stop]() {
    int64_t count = 0;
    while (!stop.load(std::memory_order_acquire)) {
      for (auto& tid : thread_ids_to_dump) {
        DumpThreadStack(tid);
        count++;
      }
    }
    LOG(INFO) << "Dumped " << count << " threads";
  };

  auto create_threads_fn = [&stop]() {
    int64_t count = 0, failed = 0;
    while (!stop.load(std::memory_order_acquire)) {
      scoped_refptr<Thread> thread;
      auto s = Thread::Create(
          "test", "test thread", []() {}, &thread);
      if (!s.ok()) {
        failed++;
        continue;
      }
      thread->Join();
      count++;
    }
    LOG(INFO) << "Successfully created " << count << " threads, Failed to create " << failed
              << " threads";
  };

  std::vector<scoped_refptr<Thread>> thread_creator_threads;
  for (int i = 0; i < 10; i++) {
    scoped_refptr<Thread> t;
    ASSERT_OK(Thread::Create("test", "test thread", create_threads_fn, &t));
    thread_ids_to_dump.insert(t->tid_for_stack());
    thread_creator_threads.push_back(std::move(t));
  }

  for (int i = 0; i < 100; i++) {
    thread_holder.AddThreadFunctor(dump_threads_fn);
  }

  SleepFor(1min);

  stop.store(true, std::memory_order_release);

  for (auto& creator_thread : thread_creator_threads) {
    creator_thread->Join();
  }
  thread_holder.Stop();
}

TEST_F(DebugUtilTest, TestTrackedStackTraces) {
  constexpr size_t kNumIterations = 100;
  constexpr size_t kWeight = 10;

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_track_stack_traces) = true;

  for (size_t i = 0; i < kNumIterations; ++i) {
    TrackStackTrace(StackTraceTrackingGroup::kDebugging, kWeight);
  }

  DumpTrackedStackTracesToLog(StackTraceTrackingGroup::kDebugging);

  auto traces = GetTrackedStackTraces();
  // There may be I/O traces tracked during test setup, but kDebugging should never be in
  // checked in code, so we can rely on there only be one kDebugging trace.
  bool found_debugging_trace = false;
  for (size_t i = 0; i < traces.size(); ++i) {
    auto& trace = traces[i];
    if (trace.group == StackTraceTrackingGroup::kDebugging) {
      ASSERT_FALSE(found_debugging_trace);
      found_debugging_trace = true;
      ASSERT_EQ(trace.count, kNumIterations);
      ASSERT_EQ(trace.weight, kNumIterations * kWeight);
    }
  }
  ASSERT_TRUE(found_debugging_trace);
}

} // namespace yb
