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

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>

#include <gtest/gtest.h>

#include "yb/rpc/messenger.h"
#include "yb/rpc/periodic.h"
#include "yb/util/backoff_waiter.h"
#include "yb/util/countdown_latch.h"
#include "yb/util/dist_trace.h"
#include "yb/util/dist_trace_test_util.h"
#include "yb/util/monotime.h"
#include "yb/util/result.h"
#include "yb/util/test_macros.h"
#include "yb/util/test_util.h"
#include "yb/util/tsan_util.h"


using std::atomic;
using std::shared_ptr;

using namespace std::literals;

namespace yb {
namespace rpc {

class PeriodicTimerTest : public YBTest {
 public:
  PeriodicTimerTest()
      : period_ms_(200) {}

  void SetUp() override {
    ASSERT_OK(MessengerBuilder("test").Build().MoveTo(&messenger_));
  }

  void TearDown() override {
    messenger_->Shutdown();
    YBTest::TearDown();
  }

 protected:
  const int64_t period_ms_;
  std::unique_ptr<Messenger> messenger_;
};

class JitteredPeriodicTimerTest : public PeriodicTimerTest,
                                  public ::testing::WithParamInterface<double> {
 public:
  // In TSAN builds it takes a long time to de-schedule a thread. Also,
  // the actual time that thread spends sleeping in SleepFor() scenarios
  // might be much longer than requested. Setting the task period to be long
  // enough allows for more stable behavior of the test, so no flakiness
  // is observed even under substantial load. Otherwise it would be necessary
  // to introduce additional logic to verify that the actual timings satisfy
  // the implicit constraints of the test scenarios below.
  JitteredPeriodicTimerTest()
      : counter_(0) {
  }

  virtual void SetUp() override {
    PeriodicTimerTest::SetUp();
    timer_ = PeriodicTimer::Create(messenger_.get(),
                                   [&] { counter_++; },
                                   MonoDelta::FromMilliseconds(period_ms_),
                                   GetOptions());
  }

  virtual void TearDown() override {
    // Ensure that the reactor threads are fully quiesced (and thus no timer
    // callbacks are running) by the time 'counter_' is destroyed.
    messenger_->Shutdown();

    PeriodicTimerTest::TearDown();
  }

 protected:

  virtual PeriodicTimer::Options GetOptions() {
    PeriodicTimer::Options opts;
    opts.jitter_pct = GetParam();
    return opts;
  }

  atomic<int64_t> counter_;
  shared_ptr<PeriodicTimer> timer_;
};

INSTANTIATE_TEST_CASE_P(AllJitterModes,
                        JitteredPeriodicTimerTest,
                        ::testing::Values(0.0, 0.25));

TEST_P(JitteredPeriodicTimerTest, TestStartStop) {
  // Before the timer starts, the counter's value should not change.
  SleepFor(MonoDelta::FromMilliseconds(period_ms_ * 2));
  ASSERT_EQ(0, counter_);

  // Once started, it should increase (exactly how much depends on load and the
  // underlying OS scheduler).
  timer_->Start();
  SleepFor(MonoDelta::FromMilliseconds(period_ms_ * 2));
  ASSERT_EVENTUALLY([&]{
    ASSERT_GT(counter_, 0);
  });

  // After stopping the timer, the value should either remain the same or
  // increment once (if Stop() raced with a scheduled task).
  timer_->Stop();
  int64_t v = counter_;
  messenger_->Shutdown();
  ASSERT_TRUE(counter_ == v ||
              counter_ == v + 1);
}

TEST_P(JitteredPeriodicTimerTest, TestReset) {
  timer_->Start();
  MonoTime start_time = MonoTime::Now();

  // Loop for a little while, resetting the timer's period over and over. As a
  // result, the timer should never fire.
  while (true) {
    MonoTime now = MonoTime::Now();
    if (now - start_time > MonoDelta::FromMilliseconds(period_ms_ * 5)) {
      break;
    }
    timer_->Snooze();
    ASSERT_EQ(0, counter_);
    SleepFor(MonoDelta::FromMilliseconds(1));
  }
}

TEST_P(JitteredPeriodicTimerTest, TestResetWithDelta) {
  timer_->Start();
  timer_->Snooze(MonoDelta::FromMilliseconds(period_ms_ * 5));

  // One period later, the counter still hasn't incremented...
  SleepFor(MonoDelta::FromMilliseconds(period_ms_));
  ASSERT_EQ(0, counter_);

  // ...but it will increment eventually.
  ASSERT_EVENTUALLY([&](){
    ASSERT_GT(counter_, 0);
  });
}

TEST_P(JitteredPeriodicTimerTest, TestStartWithDelta) {
  timer_->Start(MonoDelta::FromMilliseconds(period_ms_ * 5));

  // One period later, the counter still hasn't incremented...
  SleepFor(MonoDelta::FromMilliseconds(period_ms_));
  ASSERT_EQ(0, counter_);

  // ...but it will increment eventually.
  ASSERT_EVENTUALLY([&](){
    ASSERT_GT(counter_, 0);
  });
}

TEST_F(PeriodicTimerTest, TestCallbackRestartsTimer) {
  const int64_t kPeriods = 10;

  // Create a timer that restarts itself from within its functor.
  PeriodicTimer::Options opts;
  opts.jitter_pct = 0.0; // don't need jittering
  shared_ptr<PeriodicTimer> timer = PeriodicTimer::Create(
      messenger_.get(),
      [&] {
        timer->Stop();
        timer->Start();
      },
      MonoDelta::FromMilliseconds(period_ms_),
      std::move(opts));

  // Run the timer for a fixed amount of time.
  timer->Start();
  SleepFor(MonoDelta::FromMilliseconds(period_ms_ * kPeriods));
  timer->Stop();

  // Although the timer is restarted by its functor, its overall period should
  // remain more or less the same (since the period expired just as the functor
  // ran). As such, we should see no more than three callbacks per period:
  // one to start scheduling the callback loop, one when it fires, and one more
  // after it has been replaced by a new callback loop.
  ASSERT_LE(timer->NumCallbacksForTests(), kPeriods * 3);
}

// A task that snoozes its timer for less than the minimum period runs again on time.
TEST_F(PeriodicTimerTest, TaskSnoozesShort) {
  const auto kPeriod = 2s;
  const auto kSnooze = 100ms;
  std::atomic<int> runs{0};
  std::atomic<CoarseTimePoint> second_run_at{CoarseTimePoint()};
  CoarseTimePoint first_run_at;
  std::shared_ptr<PeriodicTimer> timer;
  timer = PeriodicTimer::Create(
      messenger_.get(),
      [&] {
        if (++runs == 1) {
          first_run_at = CoarseMonoClock::Now();
          timer->Snooze(MonoDelta(kSnooze));
        } else {
          second_run_at.store(CoarseMonoClock::Now());
        }
      },
      MonoDelta(kPeriod));
  timer->Start(MonoDelta(1ms));
  ASSERT_OK(WaitFor([&] { return runs >= 2; }, kPeriod * 2, "Second run"));
  timer->Stop();
  ASSERT_LT(second_run_at.load() - first_run_at, kSnooze + 500ms * kTimeMultiplier);
}

class JitteredOneShotPeriodicTimerTest : public JitteredPeriodicTimerTest {
 protected:
  virtual PeriodicTimer::Options GetOptions() override {
    PeriodicTimer::Options opts;
    opts.jitter_pct = GetParam();
    opts.one_shot = true;
    return opts;
  }
};

INSTANTIATE_TEST_CASE_P(AllJitterModes,
                        JitteredOneShotPeriodicTimerTest,
                        ::testing::Values(0.0, 0.25));

TEST_P(JitteredOneShotPeriodicTimerTest, TestBasics) {
  // Kick off the one-shot timer a few times.
  for (int i = 0; i < 3; i++) {
    ASSERT_EQ(i, counter_);

    // Eventually the task will run.
    timer_->Start();
    ASSERT_EVENTUALLY([&](){
      ASSERT_EQ(i + 1, counter_);
    });

    // Even if we explicitly wait another few periods, the counter value
    // shouldn't change.
    SleepFor(MonoDelta::FromMilliseconds(period_ms_ * 2));
    ASSERT_EQ(i + 1, counter_);
  }
}

TEST_F(PeriodicTimerTest, TestCallbackRestartsOneShotTimer) {
  atomic<int64_t> counter(0);

  // Create a timer that restarts itself from within its functor.
  PeriodicTimer::Options opts;
  opts.jitter_pct = 0.0; // don't need jittering
  opts.one_shot = true;
  shared_ptr<PeriodicTimer> timer = PeriodicTimer::Create(
      messenger_.get(),
      [&] {
        counter++;
        timer->Start();
      },
      MonoDelta::FromMilliseconds(period_ms_),
      std::move(opts));

  // Because the timer restarts itself every time the functor runs, we
  // should see the counter value increase with each period.
  timer->Start();
  ASSERT_EVENTUALLY([&](){
    ASSERT_GE(counter, 5);
  });

  // Ensure that the reactor threads are fully quiesced (and thus no timer
  // callbacks are running) by the time 'counter' is destroyed.
  messenger_->Shutdown();
}

namespace dist_trace_hops {

class PeriodicTimerTraceTest : public PeriodicTimerTest {
 private:
  dist_trace::ScopedTestDistTrace dist_trace_;
};

// Create a one-shot timer under an active trace context, then Start() it after the context is gone:
// the reactor thread runs the task under that context.
TEST_F(PeriodicTimerTraceTest, TraceContextCarriedToTask) {
  const auto expected = dist_trace::MakeTestSpanContext(0x77);

  CountDownLatch latch(1);
  std::optional<dist_trace::trace::SpanContext> observed;

  PeriodicTimer::Options opts;
  opts.jitter_pct = 0.0;
  opts.one_shot = true;
  shared_ptr<PeriodicTimer> timer;
  {
    dist_trace::ScopedAdoptSpan scope(expected);
    ASSERT_TRUE(dist_trace::HasActiveContext());
    timer = PeriodicTimer::Create(
        messenger_.get(),
        [&observed, &latch] {
          observed = dist_trace::GetActiveSpanContext();
          latch.CountDown();
        },
        MonoDelta::FromMilliseconds(period_ms_), std::move(opts));
  }

  timer->Start();
  ASSERT_TRUE(latch.WaitFor(MonoDelta::FromSeconds(30 * kTimeMultiplier)));
  timer->Stop();
  messenger_->Shutdown();

  ASSERT_TRUE(observed.has_value());
  ASSERT_EQ(observed->trace_id(), expected.trace_id());
  ASSERT_EQ(observed->span_id(), expected.span_id());
}

// Create a timer with no active trace context: the reactor thread runs the task with none.
TEST_F(PeriodicTimerTraceTest, NoTraceContextCarriedWhenNoneActive) {
  CountDownLatch latch(1);
  std::optional<dist_trace::trace::SpanContext> observed;

  PeriodicTimer::Options opts;
  opts.jitter_pct = 0.0;
  opts.one_shot = true;
  auto timer = PeriodicTimer::Create(
      messenger_.get(),
      [&observed, &latch] {
        observed = dist_trace::GetActiveSpanContext();
        latch.CountDown();
      },
      MonoDelta::FromMilliseconds(period_ms_), std::move(opts));

  timer->Start();
  ASSERT_TRUE(latch.WaitFor(MonoDelta::FromSeconds(30 * kTimeMultiplier)));
  timer->Stop();
  messenger_->Shutdown();

  ASSERT_FALSE(observed.has_value());
}

} // namespace dist_trace_hops

} // namespace rpc
} // namespace yb
