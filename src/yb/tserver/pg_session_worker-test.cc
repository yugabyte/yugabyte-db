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

#include <atomic>
#include <memory>
#include <thread>
#include <vector>

#include "yb/tserver/pg_session_worker.h"

#include "yb/util/backoff_waiter.h"
#include "yb/util/countdown_latch.h"
#include "yb/util/test_macros.h"
#include "yb/util/test_util.h"
#include "yb/util/tsan_util.h"

DECLARE_uint32(pg_client_session_num_workers);

using namespace std::literals;

namespace yb::tserver {

class PgSessionWorkerTest : public YBTest {
 protected:
  void SetUp() override {
    YBTest::SetUp();
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_pg_client_session_num_workers) = 1;
    pool_ = ASSERT_RESULT(PgSessionWorkerPool::Create(Format("test_$0", getpid())));
    queue_ = NewQueue(1);
  }

  void TearDown() override {
    if (queue_) {
      Close(*queue_);
    }
    pool_->Shutdown();
    queue_.reset();
    pool_.reset();
    YBTest::TearDown();
  }

  std::unique_ptr<PgSessionQueue> NewQueue(uint64_t id, CoarseDuration max_reorder_wait = 60s) {
    return std::make_unique<PgSessionQueue>(
        id, pool_->ForSession(id), pool_->blocking_pool(), max_reorder_wait);
  }

  void Close(PgSessionQueue& queue) {
    queue.Close([] {});
    ASSERT_OK(WaitFor(
        [&queue] { return queue.closed() && queue.Idle(); }, 10s * kTimeMultiplier, "Closed"));
  }

  PgSessionWorker& worker() { return queue_->worker(); }

  std::unique_ptr<PgSessionWorkerPool> pool_;
  std::unique_ptr<PgSessionQueue> queue_;
};

namespace {

PgSessionCoroutine WaitInTurn(
    PgSessionQueue& queue, PgSessionEvent<bool> event, std::atomic<size_t>& waiting,
    CountDownLatch& done) {
  const auto request = queue.TrackRequest();
  {
    auto turn = co_await queue.Turn();
    CHECK_OK(turn);
    waiting.fetch_add(1);
    co_await event;
  }
  done.CountDown();
}

PgSessionCoroutine Record(
    PgSessionQueue& queue, uint64_t serial_no, std::optional<uint64_t> predecessor,
    CoarseTimePoint deadline, std::vector<std::pair<uint64_t, Status>>& log,
    CountDownLatch& done) {
  const auto request = queue.TrackRequest();
  const auto turn = co_await queue.TurnAfter(serial_no, predecessor, deadline);
  log.emplace_back(serial_no, ResultToStatus(turn));
  done.CountDown();
}

} // namespace

// All requests wait at the same time for something that happens only when all of them wait. With a
// thread for each waiting request this needs as many threads as requests, there is one here.
TEST_F(PgSessionWorkerTest, MoreWaitingRequestsThanThreads) {
  constexpr size_t kNumSessions = 200;
  std::vector<std::unique_ptr<PgSessionQueue>> queues;
  std::atomic<size_t> waiting{0};
  CountDownLatch done(kNumSessions);
  std::vector<PgSessionEvent<bool>> all_events;
  for (size_t i = 0; i != kNumSessions; ++i) {
    queues.push_back(NewQueue(i + 10));
    all_events.emplace_back(worker());
    worker().Post([&queue = *queues.back(), event = all_events.back(), &waiting, &done] {
      WaitInTurn(queue, event, waiting, done);
    });
  }
  ASSERT_OK(WaitFor(
      [&waiting] { return waiting.load() == kNumSessions; }, 10s * kTimeMultiplier, "All wait"));
  for (const auto& event : all_events) {
    event.Set(true);
  }
  ASSERT_TRUE(done.WaitFor(10s * kTimeMultiplier));
  for (const auto& queue : queues) {
    Close(*queue);
  }
}

// A request keeps its turn while it waits, and the next one starts after it.
TEST_F(PgSessionWorkerTest, TurnsDoNotOverlap) {
  std::atomic<size_t> waiting{0};
  CountDownLatch done(2);
  const PgSessionEvent<bool> first(worker());
  const PgSessionEvent<bool> second(worker());
  worker().Post([&] {
    WaitInTurn(*queue_, first, waiting, done);
    WaitInTurn(*queue_, second, waiting, done);
  });
  second.Set(true);
  ASSERT_OK(WaitFor([&waiting] { return waiting.load() == 1; }, 10s * kTimeMultiplier, "First"));
  // The worker is idle after this, so the second request would have started if it could.
  CountDownLatch idle(1);
  worker().Post([&idle] { idle.CountDown(); });
  idle.Wait();
  ASSERT_EQ(waiting.load(), 1);
  first.Set(true);
  ASSERT_TRUE(done.WaitFor(10s * kTimeMultiplier));
  ASSERT_EQ(waiting.load(), 2);
}

// Requests start after their predecessors, whatever the order of arrival.
TEST_F(PgSessionWorkerTest, Predecessors) {
  std::vector<std::pair<uint64_t, Status>> log;
  CountDownLatch done(5);
  const auto deadline = CoarseMonoClock::now() + 30s * kTimeMultiplier;
  worker().Post([&] {
    Record(*queue_, 4, 3, deadline, log, done);
    Record(*queue_, 3, 2, deadline, log, done);
    Record(*queue_, 1, std::nullopt, deadline, log, done);
    Record(*queue_, 2, 1, deadline, log, done);
    Record(*queue_, 0, std::nullopt, deadline, log, done);
  });
  ASSERT_TRUE(done.WaitFor(10s * kTimeMultiplier));
  std::vector<uint64_t> order;
  for (const auto& [serial_no, status] : log) {
    ASSERT_OK(status);
    order.push_back(serial_no);
  }
  ASSERT_EQ(order, (std::vector<uint64_t>{1, 2, 0, 3, 4}));
}

// A request that fails while it waits does not let its successor overtake the predecessor.
TEST_F(PgSessionWorkerTest, PredecessorTimeout) {
  std::vector<std::pair<uint64_t, Status>> log;
  CountDownLatch failed(1);
  CountDownLatch done(2);
  const auto far = CoarseMonoClock::now() + 60s * kTimeMultiplier;
  worker().Post([&] {
    Record(*queue_, 1, 0, CoarseMonoClock::now() + 10ms, log, failed);
    Record(*queue_, 2, 1, far, log, done);
  });
  ASSERT_TRUE(failed.WaitFor(10s * kTimeMultiplier));
  worker().Post([&] { Record(*queue_, 0, std::nullopt, far, log, done); });
  ASSERT_TRUE(done.WaitFor(10s * kTimeMultiplier));
  ASSERT_EQ(log.size(), 3);
  ASSERT_EQ(log[0].first, 1);
  ASSERT_TRUE(log[0].second.IsTimedOut()) << log[0].second;
  ASSERT_EQ(log[1].first, 0);
  ASSERT_OK(log[1].second);
  ASSERT_EQ(log[2].first, 2);
  ASSERT_OK(log[2].second);
}

// Requests that did not get a turn fail when the session is closed.
TEST_F(PgSessionWorkerTest, Close) {
  std::atomic<size_t> waiting{0};
  CountDownLatch first_done(1);
  CountDownLatch done(2);
  std::vector<std::pair<uint64_t, Status>> log;
  const PgSessionEvent<bool> event(worker());
  const auto deadline = CoarseMonoClock::now() + 60s * kTimeMultiplier;
  worker().Post([&] {
    WaitInTurn(*queue_, event, waiting, first_done);
    Record(*queue_, 0, std::nullopt, deadline, log, done);  // Waits for the turn.
    Record(*queue_, 2, 1, deadline, log, done);  // Waits for the predecessor.
  });
  ASSERT_OK(WaitFor([&waiting] { return waiting.load() == 1; }, 10s * kTimeMultiplier, "First"));
  std::atomic<bool> closed_in_turn{false};
  queue_->Close([&] { closed_in_turn = first_done.count() == 0; });
  // The request that waits for its predecessor fails at once, so the queue is closing after it.
  ASSERT_OK(WaitFor([&done] { return done.count() == 1; }, 10s * kTimeMultiplier, "Closing"));
  event.Set(true);
  ASSERT_TRUE(done.WaitFor(10s * kTimeMultiplier));
  ASSERT_OK(WaitFor([this] { return queue_->closed(); }, 10s * kTimeMultiplier, "Closed"));
  ASSERT_TRUE(closed_in_turn.load());
  ASSERT_EQ(log.size(), 2);
  for (const auto& [_, status] : log) {
    ASSERT_TRUE(status.IsShutdownInProgress()) << status;
  }
}

} // namespace yb::tserver
