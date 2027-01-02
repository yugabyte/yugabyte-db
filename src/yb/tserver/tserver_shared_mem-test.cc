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

#include "yb/tserver/tserver_shared_mem.h"

#include <pthread.h>
#include <signal.h>

#include <atomic>
#include <chrono>

#include "yb/util/backoff_waiter.h"
#include "yb/util/flags.h"
#include "yb/util/monotime.h"
#include "yb/util/result.h"
#include "yb/util/scope_exit.h"
#include "yb/util/signal_util.h"
#include "yb/util/sync_point.h"
#include "yb/util/test_thread_holder.h"
#include "yb/util/test_util.h"
#include "yb/util/tsan_util.h"
#include "yb/util/uuid.h"

DECLARE_bool(TEST_pause_shared_exchange_before_post);

using namespace std::literals;

namespace yb::tserver {

namespace {

constexpr uint64_t kSessionId = 1;
constexpr size_t kRequestSize = 100;
constexpr size_t kResponseSize = 200;
constexpr auto kTimeout = 10s * kTimeMultiplier;
constexpr auto kShortTimeout = 100ms;

} // namespace

class SharedExchangeTest : public YBTest {
 protected:
  void SetUp() override {
    YBTest::SetUp();
    auto instance_id = Uuid::Generate().ToString();
    server_ = ASSERT_RESULT(PgSessionSharedMemoryManager::Make(
        instance_id, kSessionId, Create::kTrue));
    client_ = ASSERT_RESULT(PgSessionSharedMemoryManager::Make(
        instance_id, kSessionId, Create::kFalse));
  }

  void TearDown() override {
    SetPauseBeforePost(false);
    threads_.JoinAll();
    server().ResetBusy();
    YBTest::TearDown();
  }

  void SetPauseBeforePost(bool value) {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_shared_exchange_before_post) = value;
  }

  void AssertFetchResponseTimedOut(CoarseDuration timeout) {
    auto response = client().FetchResponse(CoarseMonoClock::now() + timeout);
    ASSERT_NOK(response);
    ASSERT_TRUE(response.status().IsTimedOut()) << response.status();
  }

  SharedExchange& server() {
    return server_.exchange();
  }

  SharedExchange& client() {
    return client_.exchange();
  }

  PgSessionSharedMemoryManager server_;
  PgSessionSharedMemoryManager client_;
  TestThreadHolder threads_;
};

TEST_F(SharedExchangeTest, FetchResponseWaitsUntilDeadline) {
  constexpr auto kRequestTimeout = 300ms;
  // The deadline is on the coarse clock, which is behind the precise one by up to its resolution.
  constexpr auto kTolerance = 50ms;

  ASSERT_NE(client().Obtain(kRequestSize), nullptr);
  ASSERT_OK(client().SendRequest());

  // A deadline that lost its sub-second part is still honored when it is just past a whole second,
  // but then the next round starts at that whole second.
  for (int i = 0; i != 3; ++i) {
    auto start = std::chrono::steady_clock::now();
    ASSERT_NO_FATALS(AssertFetchResponseTimedOut(kRequestTimeout));
    auto passed = std::chrono::steady_clock::now() - start;
    ASSERT_GE(ToMilliseconds(passed), ToMilliseconds(kRequestTimeout - kTolerance));
  }
}

TEST_F(SharedExchangeTest, RequestTimedOut) {
  ASSERT_NE(client().Obtain(kRequestSize), nullptr);
  ASSERT_OK(client().SendRequest());
  ASSERT_NO_FATALS(AssertFetchResponseTimedOut(kShortTimeout));
  ASSERT_FALSE(client().ReadyToSend());

  ASSERT_EQ(ASSERT_RESULT(server().Poll()), kRequestSize);
  server().Respond(kResponseSize);
  ASSERT_FALSE(client().ReadyToSend());
  server().ResetBusy();
  ASSERT_TRUE(client().ReadyToSend());

  ASSERT_NE(client().Obtain(kRequestSize + 1), nullptr);
  ASSERT_OK(client().SendRequest());
  ASSERT_EQ(ASSERT_RESULT(server().Poll()), kRequestSize + 1);
  ASSERT_NO_FATALS(AssertFetchResponseTimedOut(kShortTimeout));

  server().Respond(kResponseSize + 1);
  server().ResetBusy();
  auto response = ASSERT_RESULT(client().FetchResponse(CoarseMonoClock::now() + kTimeout));
  ASSERT_EQ(response.size(), kResponseSize + 1);
}

TEST_F(SharedExchangeTest, FetchResponseTimedOutBeforePost) {
  ASSERT_NE(client().Obtain(kRequestSize), nullptr);
  ASSERT_OK(client().SendRequest());
  ASSERT_EQ(ASSERT_RESULT(server().Poll()), kRequestSize);

  SetPauseBeforePost(true);
  threads_.AddThread([this] {
    server().Respond(kResponseSize);
    server().ResetBusy();
  });
  ASSERT_OK(WaitFor(
      [this] { return client().ResponseReady(); }, kTimeout,
      "Responder to pause before posting the response semaphore"));

  ASSERT_NO_FATALS(AssertFetchResponseTimedOut(kShortTimeout));

  SetPauseBeforePost(false);
  threads_.JoinAll();

  ASSERT_TRUE(client().ReadyToSend());
  ASSERT_NE(client().Obtain(kRequestSize + 1), nullptr);
  ASSERT_OK(client().SendRequest());
  ASSERT_EQ(ASSERT_RESULT(server().Poll()), kRequestSize + 1);
  threads_.AddThread([this] {
    server().Respond(kResponseSize + 1);
    server().ResetBusy();
  });
  auto response = ASSERT_RESULT(client().FetchResponse(CoarseMonoClock::now() + kTimeout));
  ASSERT_EQ(response.size(), kResponseSize + 1);
}

TEST_F(SharedExchangeTest, YB_LINUX_DEBUG_ONLY_TEST(PollInterruptedBySignal)) {
  ASSERT_OK(InstallSignalHandler(SIGUSR1, [](int) {}));
  ScopeExit restore_handler([] { CHECK_OK(InstallSignalHandler(SIGUSR1, SIG_DFL)); });

  std::atomic<bool> interrupted{false};
  SyncPointScope sync_point;
  sync_point->SetCallBack(
      "InterprocessSemaphore::TimedWait:Interrupted",
      [&interrupted](void*) { interrupted.store(true); });
  sync_point->EnableProcessing();

  SetPauseBeforePost(true);
  threads_.AddThread([this] {
    ASSERT_NE(client().Obtain(kRequestSize), nullptr);
    ASSERT_OK(client().SendRequest());
  });
  ASSERT_OK(WaitFor(
      [this] { return !server().ReadyToSend(); }, kTimeout,
      "Sender to pause before posting the request semaphore"));

  TestThreadHolder signaler;
  signaler.AddThread([this, &interrupted, &stop = signaler.stop_flag(), poller = pthread_self()] {
    // Signals before we get to the semaphore wait do nothing, so keep sending them.
    while (!interrupted.load() && !stop.load()) {
      ASSERT_EQ(pthread_kill(poller, SIGUSR1), 0);
      SleepFor(1ms);
    }
    SetPauseBeforePost(false);
  });

  ASSERT_EQ(ASSERT_RESULT(server().Poll()), kRequestSize);
  signaler.JoinAll();
  threads_.JoinAll();

  server().Respond(kResponseSize);
  auto response = ASSERT_RESULT(client().FetchResponse(CoarseMonoClock::now() + kTimeout));
  ASSERT_EQ(response.size(), kResponseSize);
}

} // namespace yb::tserver
