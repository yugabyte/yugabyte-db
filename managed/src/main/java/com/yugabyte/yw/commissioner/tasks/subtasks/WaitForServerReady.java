/*
 * Copyright 2019 YugabyteDB, Inc. and Contributors
 *
 * Licensed under the Polyform Free Trial License 1.0.0 (the "License"); you
 * may not use this file except in compliance with the License. You
 * may obtain a copy of the License at
 *
 *     https://github.com/YugaByte/yugabyte-db/blob/master/licenses/POLYFORM-FREE-TRIAL-LICENSE-1.0.0.txt
 */

package com.yugabyte.yw.commissioner.tasks.subtasks;

import com.google.api.client.util.Throwables;
import com.google.common.annotations.VisibleForTesting;
import com.google.common.base.Stopwatch;
import com.google.common.net.HostAndPort;
import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.commissioner.tasks.UniverseTaskBase.ServerType;
import com.yugabyte.yw.commissioner.tasks.params.ServerSubTaskParams;
import java.time.Duration;
import java.util.concurrent.CancellationException;
import javax.inject.Inject;
import lombok.extern.slf4j.Slf4j;
import org.yb.client.IsServerReadyResponse;
import org.yb.client.YBClientApi;

@Slf4j
public class WaitForServerReady extends ServerSubTaskBase {

  // Time to wait (in millisec) during each iteration of server readiness check.
  private static final int WAIT_EACH_ATTEMPT_MS = 1000;

  // Log after these many iterations.
  private static final int LOG_EVERY_NUM_ITERS = 100;

  @Inject
  protected WaitForServerReady(BaseTaskDependencies baseTaskDependencies) {
    super(baseTaskDependencies);
  }

  // Parameters for wait task.
  public static class Params extends ServerSubTaskParams {
    // Hard cap on the wait, even while tablets are still coming up.
    public long waitTimeMs;
    // Fail if neither the number of running tablets has reached a new high nor the number of
    // tablets not running a new low for this long. Zero disables the check.
    public long stallTimeoutMs;
  }

  /**
   * Progress is a new high in running tablets or a new low in tablets not running: added tablets
   * hide it from the low, dropped running tablets from the high. Both move one way, so restarts,
   * flapping and churn don't fake it. The tserver's INT_MAX reply before its tablet manager runs is
   * ignored.
   */
  @VisibleForTesting
  static class ReadinessProgress {
    private final Duration stallTimeout;
    private long maxRunning;
    private long minNotRunning;
    private Duration lastProgress;
    private Stopwatch stopwatch;

    ReadinessProgress(Stopwatch stopwatch, Duration stallTimeout) {
      this.stallTimeout = stallTimeout;
      this.stopwatch = stopwatch;
      this.lastProgress = this.stopwatch.elapsed();
      this.maxRunning = -1;
      this.minNotRunning = Long.MAX_VALUE;
    }

    void record(long notRunning, long total) {
      if (total == Integer.MAX_VALUE) return;
      long running = total - notRunning;
      if (running > maxRunning || notRunning < minNotRunning) {
        maxRunning = Math.max(maxRunning, running);
        minNotRunning = Math.min(minNotRunning, notRunning);
        lastProgress = stopwatch.elapsed();
      }
    }

    boolean isStalled() {
      return stallTimeout.compareTo(Duration.ZERO) > 0
          && sinceProgress().compareTo(stallTimeout) > 0;
    }

    Duration sinceProgress() {
      return stopwatch.elapsed().minus(lastProgress);
    }

    // -1 until a real count has been reported.
    long getMaxRunning() {
      return maxRunning;
    }
  }

  @Override
  protected Params taskParams() {
    return (Params) taskParams;
  }

  private void sleepFor(long waitTimeMs) {
    waitFor(Duration.ofMillis(getSleepMultiplier() * waitTimeMs));
  }

  @Override
  public void run() {
    checkParams();

    int numIters = 0;
    HostAndPort hp = getHostPort();
    boolean isMasterTask = taskParams().serverType == ServerType.MASTER;
    IsServerReadyResponse response = null;
    String errorMessage = null;
    boolean shouldLog = false;

    // Max timeout to wait for check to complete.
    Stopwatch stopwatch = Stopwatch.createStarted();
    Duration maxSubtaskTimeout = Duration.ofMillis(taskParams().waitTimeMs);
    ReadinessProgress progress =
        new ReadinessProgress(stopwatch, Duration.ofMillis(taskParams().stallTimeoutMs));
    try (YBClientApi client = getClient()) {
      while (true) {
        shouldLog = (numIters % LOG_EVERY_NUM_ITERS) == 0;
        Duration elapsed = stopwatch.elapsed();
        if (elapsed.compareTo(maxSubtaskTimeout) > 0) {
          log.info("Timing out after iters={}. error '{}'.", numIters, errorMessage);
          throw new RuntimeException(
              String.format(
                  "WaitForServerReady, timing out after retrying %d times for a duration of %dms,"
                      + " greater than max time out of %dms. Last error: %s Failing...",
                  numIters, elapsed.toMillis(), maxSubtaskTimeout.toMillis(), errorMessage));
        }
        if (progress.isStalled()) {
          log.info("No progress after iters={}. error '{}'.", numIters, errorMessage);
          throw new RuntimeException(
              String.format(
                  "WaitForServerReady, no progress for %dms (stall timeout %dms) after retrying %d"
                      + " times. Last error: %s Most tablets running: %s. Failing...",
                  progress.sinceProgress().toMillis(),
                  taskParams().stallTimeoutMs,
                  numIters,
                  errorMessage,
                  progress.getMaxRunning() < 0
                      ? "none reported"
                      : String.valueOf(progress.getMaxRunning())));
        }
        errorMessage = null;

        try {
          response = client.isServerReady(hp, !isMasterTask);
          if (response.hasError()) {
            errorMessage = String.format("isServerReady rpc failed: %s", response.errorMessage());
          } else if (response.getNumNotRunningTablets() == 0) {
            log.info(
                "{} on node {} ready after iters={}.",
                taskParams().serverType,
                taskParams().nodeName,
                numIters);
            break;
          } else {
            // At least one tablet is not in running state.
            progress.record(response.getNumNotRunningTablets(), response.getTotalTablets());
            errorMessage =
                String.format(
                    "%d tablets not running out of %d.",
                    response.getNumNotRunningTablets(), response.getTotalTablets());
          }

          if (shouldLog) {
            log.info(
                "{} on node {} not ready after iters={}, error '{}'.",
                taskParams().serverType,
                taskParams().nodeName,
                numIters,
                errorMessage);
          }

        } catch (CancellationException e) {
          throw e;
        } catch (Exception e) {
          log.error("{} hit error : '{}' after {} iters", getName(), e.getMessage(), numIters);
          errorMessage = String.format("YBClient error: %s", e.getMessage());
        } finally {
          numIters++;
          sleepFor(WAIT_EACH_ATTEMPT_MS);
        }
      }
    } catch (Exception e) {
      Throwables.propagate(e);
    }
  }
}
