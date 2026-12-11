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
  private static final int NOT_RUNNING_SENTINEL = Integer.MAX_VALUE;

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
    assertEquals(1, progress.getMaxRunning());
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
    assertEquals(-1, progress.getMaxRunning());
  }

  @Test
  public void testSentinelIsIgnored() {
    // The tserver answers INT_MAX for both counts until its tablet manager is running.
    ReadinessProgress progress = new ReadinessProgress(stopwatch, STALL);
    at(10);
    progress.record(NOT_RUNNING_SENTINEL, NOT_RUNNING_SENTINEL);
    assertEquals(-1, progress.getMaxRunning());
    at(16);
    assertTrue(progress.isStalled());
  }

  @Test
  public void testAddedTabletsDoNotHideProgress() {
    ReadinessProgress progress = new ReadinessProgress(stopwatch, STALL);
    progress.record(50, 100);
    // 20 tablets were added (not running) while 10 others came up: more not running than before.
    at(14);
    progress.record(60, 120);
    assertEquals(60, progress.getMaxRunning());
    at(28);
    assertFalse(progress.isStalled());
  }

  @Test
  public void testDroppedRunningTabletsDoNotHideProgress() {
    ReadinessProgress progress = new ReadinessProgress(stopwatch, STALL);
    progress.record(400, 1000);
    // A table with 200 tablets running here was dropped.
    at(5);
    progress.record(400, 800);
    // 10 more came up: 410 running is below the high of 600, but 390 not running is a new low.
    at(14);
    progress.record(390, 800);
    at(28);
    assertFalse(progress.isStalled());
  }

  @Test
  public void testTabletChurnWithStuckTabletStalls() {
    // One tablet stays stuck while tablets are created and dropped around it.
    ReadinessProgress progress = new ReadinessProgress(stopwatch, STALL);
    progress.record(1, 100);
    at(5);
    progress.record(2, 101);
    at(10);
    progress.record(1, 100);
    at(14);
    progress.record(2, 101);
    at(16);
    assertTrue(progress.isStalled());
  }

  @Test
  public void testRestartLoopStalls() {
    // The server restarts every few minutes and never gets further than 40 tablets running.
    ReadinessProgress progress = new ReadinessProgress(stopwatch, STALL);
    progress.record(60, 100);
    for (int i = 1; i <= 4; i++) {
      at(4L * i);
      progress.record(NOT_RUNNING_SENTINEL, NOT_RUNNING_SENTINEL);
      progress.record(100, 100);
      progress.record(70, 100);
    }
    assertEquals(40, progress.getMaxRunning());
    at(16);
    assertTrue(progress.isStalled());
  }

  @Test
  public void testZeroStallTimeoutDisablesCheck() {
    ReadinessProgress progress = new ReadinessProgress(stopwatch, Duration.ZERO);
    progress.record(5, 10);
    at(600);
    assertFalse(progress.isStalled());
  }
}
