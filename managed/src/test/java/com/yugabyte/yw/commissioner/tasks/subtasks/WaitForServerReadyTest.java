// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks.subtasks;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertTrue;

import com.google.common.base.Stopwatch;
import com.google.common.base.Ticker;
import com.yugabyte.yw.commissioner.tasks.subtasks.WaitForServerReady.ReadinessProgress;
import java.time.Duration;
import org.junit.Before;
import org.junit.Test;

public class WaitForServerReadyTest {

  private static final Duration STALL = Duration.ofMinutes(15);

  private static class FakeTicker extends Ticker {
    private long nanos;

    @Override
    public long read() {
      return nanos;
    }
  }

  private FakeTicker ticker;
  private Stopwatch stopwatch;

  @Before
  public void setUp() {
    ticker = new FakeTicker();
    stopwatch = Stopwatch.createStarted(ticker);
  }

  // Moves the clock to this many minutes after the stopwatch started.
  private void at(long minutes) {
    ticker.nanos = Duration.ofMinutes(minutes).toNanos();
  }

  @Test
  public void testSteadyProgressNeverStalls() {
    ReadinessProgress progress = new ReadinessProgress(stopwatch, STALL);
    // 1000 tablets, 10 come up every 10 minutes: far longer than the stall timeout in total.
    for (int i = 0; i <= 90; i++) {
      at(10L * i);
      progress.record(1000 - 10 * i, 1000);
      at(10L * i + 9);
      assertFalse(progress.isStalled());
    }
  }

  @Test
  public void testStuckCountStalls() {
    ReadinessProgress progress = new ReadinessProgress(stopwatch, STALL);
    at(1);
    progress.record(1, 22);
    at(10);
    progress.record(1, 22);
    at(16);
    assertFalse(progress.isStalled());
    at(17);
    assertTrue(progress.isStalled());
  }

  @Test
  public void testFlappingCountIsNotProgress() {
    ReadinessProgress progress = new ReadinessProgress(stopwatch, STALL);
    progress.record(99, 100);
    for (int i = 1; i <= 20; i++) {
      at(i);
      progress.record(i % 2 == 0 ? 99 : 100, 100);
    }
    assertEquals(99, progress.getPrevPending());
    assertTrue(progress.isStalled());
  }

  @Test
  public void testNoResponsesStallFromStart() {
    // RPC errors record nothing, so the stall window runs from the start.
    ReadinessProgress progress = new ReadinessProgress(stopwatch, STALL);
    at(15);
    assertFalse(progress.isStalled());
    at(16);
    assertTrue(progress.isStalled());
    assertEquals(Long.MAX_VALUE, progress.getPrevPending());
  }

  @Test
  public void testTotalIncreaseRestartsTracking() {
    ReadinessProgress progress = new ReadinessProgress(stopwatch, STALL);
    progress.record(50, 100);
    at(14);
    progress.record(70, 120);
    assertEquals(70, progress.getPrevPending());
    at(28);
    assertFalse(progress.isStalled());
    at(30);
    assertTrue(progress.isStalled());
  }

  @Test
  public void testTotalDecreaseRestartsTracking() {
    ReadinessProgress progress = new ReadinessProgress(stopwatch, STALL);
    progress.record(50, 100);
    at(14);
    progress.record(50, 90);
    assertEquals(50, progress.getPrevPending());
    at(28);
    assertFalse(progress.isStalled());
    at(30);
    assertTrue(progress.isStalled());
  }

  @Test
  public void testFirstRealResponseAfterManagerNotRunning() {
    // The tserver answers INT_MAX for both counts until its tablet manager is running.
    ReadinessProgress progress = new ReadinessProgress(stopwatch, STALL);
    at(1);
    progress.record(Integer.MAX_VALUE, Integer.MAX_VALUE);
    at(5);
    progress.record(500, 1000);
    assertEquals(500, progress.getPrevPending());
    at(20);
    assertFalse(progress.isStalled());
  }

  @Test
  public void testZeroStallTimeoutDisablesCheck() {
    ReadinessProgress progress = new ReadinessProgress(stopwatch, Duration.ZERO);
    progress.record(5, 10);
    at(600);
    assertFalse(progress.isStalled());
  }
}
