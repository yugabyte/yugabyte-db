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

#include <fcntl.h>

#include <map>
#include <thread>

#include "yb/rpc/reactor.h"
#include "yb/rpc/remote_method.h"
#include "yb/rpc/rpc-test-base.h"
#include "yb/rpc/thread_per_core.h"

#include "yb/util/async_io.h"
#include "yb/util/coro/fiber.h"
#include "yb/util/coro/file_io.h"
#include "yb/util/coro/sync_wait.h"
#include "yb/util/coro/task.h"
#include "yb/util/env.h"
#include "yb/util/errno.h"
#include "yb/util/path_util.h"

#include "yb/util/countdown_latch.h"
#include "yb/util/logging.h"
#include "yb/util/backoff_waiter.h"
#include "yb/util/test_macros.h"
#include "yb/util/thread.h"

using namespace std::literals;
using namespace std::placeholders;

DECLARE_bool(reactor_run_remote_items_first);
DECLARE_bool(tserver_thread_per_core);
DECLARE_bool(tserver_thread_per_core_outbound_on_own_shard);
DECLARE_int32(tserver_thread_per_core_balance_margin);
DECLARE_int32(TEST_rpc_reactor_index_for_init_failure_simulation);
DECLARE_int32(rpc_reactor_task_timeout_ms);
DECLARE_string(rpc_event_loop_backend);
DECLARE_string(tserver_thread_per_core_urgent_methods);

namespace yb::rpc {

MessengerOptions MakeMessengerOptions() {
  auto result = kDefaultClientMessengerOptions;
  result.n_reactors = 4;
  return result;
}

class ReactorTest : public RpcTestBase {
 public:
  ReactorTest() {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_rpc_reactor_task_timeout_ms) = 500;

    messenger_.reset(CreateMessenger("my_messenger", MakeMessengerOptions()).release());
  }

  void ScheduledTask(const Status& status, const Status& expected_status) {
    ASSERT_EQ(expected_status.CodeAsString(), status.CodeAsString());
    latch_.CountDown();
  }

  void ScheduledTaskCheckThread(const Status& status, const Thread* thread) {
    ASSERT_OK(status);
    ASSERT_EQ(thread, Thread::current_thread());
    latch_.CountDown();
  }

  void ScheduledTaskScheduleAgain(const Status& status) {
    auto expected_task_id = messenger_->TEST_next_task_id();
    auto task_id = ASSERT_RESULT(messenger_->ScheduleOnReactor(
        std::bind(&ReactorTest::ScheduledTaskCheckThread, this, _1, Thread::current_thread()),
        0s, SOURCE_LOCATION()));
    ASSERT_EQ(expected_task_id, task_id);
    latch_.CountDown();
  }

 protected:
  AutoShutdownMessengerHolder messenger_;
  CountDownLatch latch_{1};
};

TEST_F_EX(ReactorTest, MessengerInitFailure, YBTest) {
  MessengerBuilder builder("test-msgr");
  // Test Reactor::Init failure in very first Messenger's reactor
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_rpc_reactor_index_for_init_failure_simulation) = 0;
  ASSERT_NOK(builder.Build());
  // Test Reactor::Init failure in second Messenger's reactor
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_rpc_reactor_index_for_init_failure_simulation) = 1;
  ASSERT_NOK(builder.Build());
}

TEST_F(ReactorTest, TestFunctionIsCalled) {
  auto expected_task_id = messenger_->TEST_next_task_id();
  auto task_id = ASSERT_RESULT(messenger_->ScheduleOnReactor(
      std::bind(&ReactorTest::ScheduledTask, this, _1, Status::OK()), 0s,
      SOURCE_LOCATION()));
  ASSERT_EQ(expected_task_id, task_id);
  latch_.Wait();
}

TEST_F(ReactorTest, TestFunctionIsCalledAtTheRightTime) {
  MonoTime before = MonoTime::Now();
  auto expected_task_id = messenger_->TEST_next_task_id();
  auto task_id = ASSERT_RESULT(messenger_->ScheduleOnReactor(
      std::bind(&ReactorTest::ScheduledTask, this, _1, Status::OK()),
      100ms, SOURCE_LOCATION()));
  ASSERT_EQ(expected_task_id, task_id);
  latch_.Wait();
  MonoTime after = MonoTime::Now();
  MonoDelta delta = after.GetDeltaSince(before);
  CHECK_GE(delta.ToMilliseconds(), 100);
}

TEST_F(ReactorTest, TestFunctionIsCalledIfReactorShutdown) {
  auto expected_task_id = messenger_->TEST_next_task_id();
  auto task_id = ASSERT_RESULT(messenger_->ScheduleOnReactor(
      std::bind(&ReactorTest::ScheduledTask, this, _1, STATUS(Aborted, "doesn't matter")),
      60s, SOURCE_LOCATION()));
  ASSERT_EQ(expected_task_id, task_id);
  messenger_->Shutdown();
  latch_.Wait();
}

TEST_F(ReactorTest, TestReschedulesOnSameReactorThread) {
  // Our scheduled task will schedule yet another task.
  latch_.Reset(2);

  auto expected_task_id = messenger_->TEST_next_task_id();
  auto task_id = ASSERT_RESULT(messenger_->ScheduleOnReactor(
      std::bind(&ReactorTest::ScheduledTaskScheduleAgain, this, _1), 0s,
      SOURCE_LOCATION()));
  ASSERT_EQ(expected_task_id, task_id);
  latch_.Wait();
  latch_.Wait();
}

namespace {

class MonitorTestLogger : public google::base::Logger {
 public:
  MonitorTestLogger() : impl_(google::base::GetLogger(google::GLOG_WARNING)) {
  }

  size_t num_writes() const {
    return num_writes_.load();
  }
 private:
  void Write(bool force_flush, time_t timestamp, const char* message, int message_len) override {
    ++num_writes_;
    impl_->Write(force_flush, timestamp, message, message_len);
  }

  void Flush() override {
    impl_->Flush();
  }

  uint32 LogSize() override {
    return impl_->LogSize();
  }
 private:
  std::atomic<size_t> num_writes_{0};
  google::base::Logger* impl_;
};

} // namespace

TEST_F(ReactorTest, Monitor) {
  latch_.Reset(2);
  auto* logger = new MonitorTestLogger;
  google::base::SetLogger(google::GLOG_WARNING, logger);
  ASSERT_RESULT(messenger_->ScheduleOnReactor([this](const Status& status) {
    CHECK_OK(status);
    latch_.CountDown();
  }, 0s, SOURCE_LOCATION()));
  ASSERT_RESULT(messenger_->ScheduleOnReactor([this, logger](const Status& status) {
    CHECK_OK(status);
    while (!logger->num_writes()) {
      std::this_thread::sleep_for(100ms);
    }
    latch_.CountDown();
  }, 0s, SOURCE_LOCATION()));
  latch_.Wait();
  ASSERT_EQ(logger->num_writes(), 1);
}

namespace {

// Visits every reactor of `messenger` in turn and returns how many hops ran on the right thread.
coro::Task<int> HopAcrossReactors(Messenger* messenger, int rounds) {
  int on_expected_thread = 0;
  for (int round = 0; round != rounds; ++round) {
    for (size_t i = 0; i != messenger->num_reactors(); ++i) {
      auto* reactor = messenger->reactor(i);
      co_await coro::ScheduleOn(reactor->executor());
      on_expected_thread += reactor->IsCurrentThread() &&
                            coro::CurrentExecutor() == reactor->executor();
    }
  }
  co_return on_expected_thread;
}

coro::Task<Status> WriteSyncReadBack(std::string path, std::string payload, bool on_reactor) {
  int fd = ::open(path.c_str(), O_CREAT | O_RDWR | O_TRUNC | O_CLOEXEC, 0644);
  if (fd < 0) {
    co_return STATUS_FROM_ERRNO("open", errno);
  }
  bool used_async_io = CurrentAsyncIo() != nullptr;
  auto written = co_await coro::FileIo::Write(fd, payload.data(), payload.size(), 0);
  auto synced = co_await coro::FileIo::Sync(fd, /* data_only= */ true);
  std::string read_back(payload.size(), '\0');
  auto read = co_await coro::FileIo::Read(fd, read_back.data(), read_back.size(), 0);
  ::close(fd);
  if (written != static_cast<int64_t>(payload.size()) || synced != 0 ||
      read != static_cast<int64_t>(payload.size()) || read_back != payload) {
    co_return STATUS_FORMAT(
        IOError, "written=$0 synced=$1 read=$2 match=$3", written, synced, read,
        read_back == payload);
  }
  if (on_reactor && FLAGS_rpc_event_loop_backend == "io_uring" && !used_async_io) {
    co_return STATUS(IllegalState, "io_uring reactor did not install an AsyncIoBackend");
  }
  co_return Status::OK();
}

} // namespace

TEST_F(ReactorTest, CoroutinesHopAcrossReactors) {
  constexpr int kRounds = 100;
  auto expected = static_cast<int>(kRounds * messenger_->num_reactors());
  ASSERT_EQ(coro::SyncWait(HopAcrossReactors(messenger_.get(), kRounds)), expected);
}

TEST_F(ReactorTest, ManyConcurrentCoroutinesAcrossReactors) {
  coro::AsyncScope scope;
  std::atomic<int> total{0};
  constexpr int kTasks = 500;
  for (int i = 0; i != kTasks; ++i) {
    scope.Spawn(
        messenger_->reactor(i % messenger_->num_reactors())->executor(),
        HopAcrossReactors(messenger_.get(), 5), [&total](int hops) { total += hops; });
  }
  scope.Join();
  ASSERT_EQ(total.load(), kTasks * 5 * static_cast<int>(messenger_->num_reactors()));
}

TEST_F(ReactorTest, PostRunsOnReactorThread) {
  auto* reactor = messenger_->reactor(1);
  constexpr int kTasks = 1000;
  CountDownLatch latch(kTasks);
  std::atomic<int> on_reactor{0};
  for (int i = 0; i != kTasks; ++i) {
    reactor->PostFunctor([reactor, &latch, &on_reactor] {
      on_reactor += reactor->IsCurrentThread();
      latch.CountDown();
    });
  }
  latch.Wait();
  ASSERT_EQ(on_reactor.load(), kTasks);
}

TEST_F(ReactorTest, FileIoOnReactor) {
  auto path = JoinPathSegments(GetTestDataDirectory(), "reactor_file_io");
  ASSERT_OK(coro::SyncWait(
      WriteSyncReadBack(path, std::string(1 << 20, 'y'), /* on_reactor= */ true),
      messenger_->reactor(2)->executor()));
  ASSERT_OK(coro::SyncWait(
      WriteSyncReadBack(path + ".blocking", "blocking path", /* on_reactor= */ false)));
}

// Many fibers per reactor read a file through RunFileIo: with io_uring each read parks its fiber
// on the shard's ring while the shard runs the other fibers.
TEST_F(ReactorTest, FibersReadFilesOnShards) {
  if (!coro::FibersSupported()) {
    GTEST_SKIP() << "Fibers are not supported on this platform";
  }
  auto path = JoinPathSegments(GetTestDataDirectory(), "fiber_reads");
  constexpr size_t kBlockSize = 4096;
  constexpr size_t kBlocks = 256;
  {
    int fd = ::open(path.c_str(), O_CREAT | O_RDWR | O_TRUNC | O_CLOEXEC, 0644);
    ASSERT_GE(fd, 0);
    for (size_t i = 0; i != kBlocks; ++i) {
      std::string block(kBlockSize, static_cast<char>('a' + i % 26));
      ASSERT_EQ(::pwrite(fd, block.data(), block.size(), i * kBlockSize),
                static_cast<ssize_t>(kBlockSize));
    }
    ::close(fd);
  }

  constexpr int kFibersPerReactor = 64;
  const auto num_reactors = messenger_->num_reactors();
  CountDownLatch done(kFibersPerReactor * num_reactors);
  std::atomic<int> bad_reads{0};
  std::atomic<int> async_reads{0};
  for (size_t r = 0; r != num_reactors; ++r) {
    auto* reactor = messenger_->reactor(r);
    for (int f = 0; f != kFibersPerReactor; ++f) {
      coro::Fiber::Start(reactor->executor(), [&, reactor, f] {
        int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
        if (CurrentAsyncIo() != nullptr) {
          ++async_reads;
        }
        for (size_t i = 0; i != 16; ++i) {
          auto block_index = (f * 16 + i) % kBlocks;
          std::string buffer(kBlockSize, '\0');
          auto read = RunFileIo(
              AsyncIoOp::kRead, fd, buffer.data(), nullptr, kBlockSize, block_index * kBlockSize);
          if (read != static_cast<int64_t>(kBlockSize) ||
              buffer != std::string(kBlockSize, static_cast<char>('a' + block_index % 26)) ||
              !reactor->IsCurrentThread()) {
            ++bad_reads;
          }
        }
        ::close(fd);
        done.CountDown();
      });
    }
  }
  done.Wait();
  ASSERT_EQ(bad_reads.load(), 0);
  if (FLAGS_rpc_event_loop_backend == "io_uring") {
    ASSERT_EQ(async_reads.load(), kFibersPerReactor * static_cast<int>(num_reactors));
  }
}

// A fiber parked on a latch must not stop its reactor from running other work.
TEST_F(ReactorTest, ParkedFiberKeepsReactorRunning) {
  if (!coro::FibersSupported()) {
    GTEST_SKIP() << "Fibers are not supported on this platform";
  }
  auto* reactor = messenger_->reactor(0);
  CountDownLatch release(1);
  CountDownLatch parked_done(1);
  coro::Fiber::Start(reactor->executor(), [&] {
    release.Wait();
    parked_done.CountDown();
  });
  CountDownLatch posted(100);
  for (int i = 0; i != 100; ++i) {
    reactor->PostFunctor([&posted] { posted.CountDown(); });
  }
  ASSERT_TRUE(posted.WaitFor(10s));
  ASSERT_EQ(parked_done.count(), 1);
  release.CountDown();
  ASSERT_TRUE(parked_done.WaitFor(10s));
}

// An item another thread queues while the reactor runs a task goes ahead of the items that task
// queued locally, unless --reactor_run_remote_items_first is off.
TEST_F(ReactorTest, RemoteItemsRunFirst) {
  auto* reactor = messenger_->reactor(0);
  for (bool remote_first : {true, false}) {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_reactor_run_remote_items_first) = remote_first;
    std::vector<std::string> order;
    CountDownLatch done(3);
    reactor->PostFunctor([&] {
      for (auto name : {"local1", "local2"}) {
        reactor->PostFunctor([&order, &done, name] {
          order.push_back(name);
          done.CountDown();
        });
      }
      std::thread([&] {
        reactor->PostFunctor([&order, &done] {
          order.push_back("remote");
          done.CountDown();
        });
      }).join();
    });
    ASSERT_TRUE(done.WaitFor(10s));
    std::vector<std::string> expected = remote_first
        ? std::vector<std::string>{"remote", "local1", "local2"}
        : std::vector<std::string>{"local1", "local2", "remote"};
    ASSERT_EQ(order, expected) << "remote_first: " << remote_first;
  }
}

// Urgent items, queued by the reactor itself or by another thread, and urgent fibers run ahead of
// the normal items queued before them.
TEST_F(ReactorTest, UrgentItemsRunFirst) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_reactor_run_remote_items_first) = false;
  auto* reactor = messenger_->reactor(0);
  std::vector<std::string> order;
  CountDownLatch done(5);
  auto record = [&order, &done](const char* name) {
    return [&order, &done, name] {
      order.push_back(name);
      done.CountDown();
    };
  };
  auto post_urgent = [reactor](auto f) {
    reactor->PostUrgent(MakeFunctorThreadPoolTask<decltype(f), ThreadPoolTask>(std::move(f)));
  };
  reactor->PostFunctor([&] {
    reactor->PostFunctor(record("local1"));
    reactor->PostFunctor(record("local2"));
    post_urgent(record("urgent_local"));
    std::thread([&] { post_urgent(record("urgent_remote")); }).join();
    coro::Fiber::Start(
        reactor->executor(), record("urgent_fiber"), /* context= */ nullptr, /* urgent= */ true);
  });
  ASSERT_TRUE(done.WaitFor(10s));
  ASSERT_EQ(order, (std::vector<std::string>{
      "urgent_local", "urgent_fiber", "urgent_remote", "local1", "local2"}));
}

// The Raft methods are urgent by default, on both the inbound and the callback side.
TEST_F(ReactorTest, UrgentMethods) {
  ASSERT_TRUE(FLAGS_tserver_thread_per_core_urgent_methods.empty());
  // IsUrgentMethod parses the flag once per process, so set it before the first call.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tserver_thread_per_core_urgent_methods) =
      "ConsensusService.UpdateConsensus,ConsensusService.MultiRaftUpdateConsensus,"
      "ConsensusService.RequestConsensusVote";
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tserver_thread_per_core) = true;
  ASSERT_EQ(ThreadPerCoreUrgentMethods("yb.consensus.ConsensusService"),
            (std::vector<std::string>{
                "UpdateConsensus", "MultiRaftUpdateConsensus", "RequestConsensusVote"}));
  ASSERT_TRUE(ThreadPerCoreUrgentMethods("yb.tserver.TabletServerService").empty());
  ASSERT_TRUE(IsUrgentMethod(RemoteMethod("yb.consensus.ConsensusService", "UpdateConsensus")));
  ASSERT_FALSE(IsUrgentMethod(RemoteMethod("yb.consensus.ConsensusService", "GetNodeInstance")));
  ASSERT_FALSE(IsUrgentMethod(RemoteMethod("yb.tserver.TabletServerService", "Write")));
  ASSERT_FALSE(IsUrgentMethod(RemoteMethod("yb.consensus.XConsensusService", "UpdateConsensus")));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tserver_thread_per_core) = false;
  ASSERT_FALSE(IsUrgentMethod(RemoteMethod("yb.consensus.ConsensusService", "UpdateConsensus")));
}

// The tablet id is field 1 of the serialized request, usually first but not necessarily.
TEST_F(ReactorTest, TabletIdOfSerializedRequest) {
  auto bytes = [](std::initializer_list<int> values) {
    std::string result;
    for (auto value : values) {
      result.push_back(static_cast<char>(value));
    }
    return result;
  };
  const std::string first = bytes({0x0a, 3, 't', 'a', 'b', 0x10, 7});
  ASSERT_EQ(TabletIdOfSerializedRequest(Slice(first)).ToBuffer(), "tab");
  // Field 3 (varint), field 4 (length-delimited) and field 5 (fixed32) before field 1.
  const std::string later = bytes(
      {0x18, 0x96, 0x01, 0x22, 2, 'x', 'y', 0x2d, 1, 2, 3, 4, 0x0a, 2, 'i', 'd'});
  ASSERT_EQ(TabletIdOfSerializedRequest(Slice(later)).ToBuffer(), "id");
  // Field 1 as a varint is not a tablet id; a length past the end is malformed.
  ASSERT_TRUE(TabletIdOfSerializedRequest(Slice(bytes({0x08, 5}))).empty());
  ASSERT_TRUE(TabletIdOfSerializedRequest(Slice(bytes({0x0a, 9, 'a'}))).empty());
  ASSERT_TRUE(TabletIdOfSerializedRequest(Slice()).empty());
}

// Tablets are spread over the shards by count, and keep their shard on every thread.
TEST_F(ReactorTest, TabletShard) {
  const auto num_reactors = messenger_->num_reactors();
  std::vector<std::string> tablets;
  for (size_t i = 0; i != num_reactors * 3; ++i) {
    tablets.push_back(Format("tablet-$0", i));
  }
  std::map<Reactor*, size_t> per_shard;
  std::vector<Reactor*> shards;
  for (const auto& tablet : tablets) {
    shards.push_back(TabletShard(*messenger_, tablet));
    ++per_shard[shards.back()];
  }
  ASSERT_EQ(per_shard.size(), num_reactors);
  for (const auto& [_, count] : per_shard) {
    ASSERT_EQ(count, 3);
  }
  std::thread([&] {
    for (size_t i = 0; i != tablets.size(); ++i) {
      ASSERT_EQ(TabletShard(*messenger_, tablets[i]), shards[i]);
    }
  }).join();
}

// A reactor stuck on a long item, with more items queued behind it, hands new calls to an idle one.
TEST_F(ReactorTest, PickShardForCallAvoidsBusyReactor) {
  auto* busy = messenger_->reactor(0);
  ASSERT_EQ(PickShardForCall(busy), busy);

  CountDownLatch running(1);
  CountDownLatch release(1);
  CountDownLatch done(4);
  busy->PostFunctor([&] {
    running.CountDown();
    release.Wait();
    done.CountDown();
  });
  running.Wait();
  for (int i = 0; i != 3; ++i) {
    busy->PostFunctor([&done] { done.CountDown(); });
  }
  ASSERT_GE(busy->QueuedRunItems(), 4);
  for (int i = 0; i != 20; ++i) {
    ASSERT_NE(PickShardForCall(busy), busy);
  }
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tserver_thread_per_core_balance_margin) = 0;
  ASSERT_EQ(PickShardForCall(busy), busy);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tserver_thread_per_core_balance_margin) = 2;

  release.CountDown();
  ASSERT_TRUE(done.WaitFor(10s));
  ASSERT_OK(WaitFor([busy] { return busy->QueuedRunItems() == 0; }, 10s, "queue drained"));
}

// On a shard, OwnConnectionIndex names a connection that shard owns; elsewhere, or with the flag
// off, or with fewer connections than would reach this shard, it leaves the choice to the caller.
TEST_F(ReactorTest, OwnConnectionIndex) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tserver_thread_per_core) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tserver_thread_per_core_outbound_on_own_shard) = true;
  const auto num_reactors = static_cast<int>(messenger_->num_reactors());
  for (int port = 10000; port != 10008; ++port) {
    Endpoint remote(boost::asio::ip::make_address("192.0.2.1"), port);
    ASSERT_EQ(messenger_->OwnConnectionIndex(remote, num_reactors), -1);
    for (int r = 0; r != num_reactors; ++r) {
      auto* reactor = messenger_->reactor(r);
      int full = -2;
      int one = -2;
      int flag_off = -2;
      CountDownLatch latch(1);
      reactor->PostFunctor([&] {
        full = messenger_->OwnConnectionIndex(remote, num_reactors);
        one = messenger_->OwnConnectionIndex(remote, 1);
        ANNOTATE_UNPROTECTED_WRITE(FLAGS_tserver_thread_per_core_outbound_on_own_shard) = false;
        flag_off = messenger_->OwnConnectionIndex(remote, num_reactors);
        ANNOTATE_UNPROTECTED_WRITE(FLAGS_tserver_thread_per_core_outbound_on_own_shard) = true;
        latch.CountDown();
      });
      latch.Wait();
      ASSERT_GE(full, 0);
      ASSERT_LT(full, num_reactors);
      ASSERT_EQ(messenger_->TEST_RemoteToReactor(remote, full), reactor);
      ASSERT_EQ(one, messenger_->TEST_RemoteToReactor(remote, 0) == reactor ? 0 : -1);
      ASSERT_EQ(flag_off, -1);
    }
  }
}

#ifdef __linux__
// Reactor i runs on the i-th allowed CPU only, and a thread it starts may run on all of them.
TEST_F(ReactorTest, PinnedReactors) {
  cpu_set_t allowed;
  ASSERT_EQ(sched_getaffinity(0, sizeof(allowed), &allowed), 0);
  const int num_allowed = CPU_COUNT(&allowed);
  auto builder = CreateMessengerBuilder("pinned", MakeMessengerOptions());
  builder.set_num_reactors(3).set_pin_reactors_to_cpus(true);
  AutoShutdownMessengerHolder messenger(ASSERT_RESULT(builder.Build()).release());
  for (int r = 0; r != 3; ++r) {
    cpu_set_t reactor_set;
    cpu_set_t child_set;
    CountDownLatch latch(1);
    scoped_refptr<Thread> child;
    messenger->reactor(r)->PostFunctor([&] {
      CHECK_EQ(sched_getaffinity(0, sizeof(reactor_set), &reactor_set), 0);
      CHECK_OK(Thread::Create("test", "pinned_child", [&child_set] {
        CHECK_EQ(sched_getaffinity(0, sizeof(child_set), &child_set), 0);
      }, &child));
      latch.CountDown();
    });
    latch.Wait();
    child->Join();
    ASSERT_EQ(CPU_COUNT(&reactor_set), 1);
    int expected_cpu = -1;
    for (int cpu = 0, remaining = r % num_allowed; ; ++cpu) {
      if (CPU_ISSET(cpu, &allowed) && remaining-- == 0) {
        expected_cpu = cpu;
        break;
      }
    }
    ASSERT_TRUE(CPU_ISSET(expected_cpu, &reactor_set)) << "reactor " << r;
    ASSERT_TRUE(CPU_EQUAL(&child_set, &allowed)) << "reactor " << r;
  }
}
#endif

} // namespace yb::rpc
