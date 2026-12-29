// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common;

import com.google.common.annotations.VisibleForTesting;
import com.google.common.base.Preconditions;
import com.google.common.base.Throwables;
import com.google.common.util.concurrent.ThreadFactoryBuilder;
import java.time.Duration;
import java.util.Map;
import java.util.Objects;
import java.util.concurrent.Callable;
import java.util.concurrent.CompletableFuture;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.ExecutionException;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Future;
import java.util.concurrent.RejectedExecutionException;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.TimeoutException;
import java.util.concurrent.atomic.AtomicInteger;
import org.apache.pekko.Done;
import org.apache.pekko.actor.CoordinatedShutdown;

/**
 * Runs blocking external calls (cloud SDKs, KMS) with a deadline. Such a call can't be interrupted
 * reliably, so one that timed out keeps its thread until it returns. The pool has no queue, so
 * calls don't time out waiting behind hung ones; when every thread is busy, a call is rejected.
 * With a limit on abandoned calls, a key with that many such calls fails its new calls at once, so
 * one hung endpoint does not take the threads that other keys need. The limit is checked before the
 * call is counted, so calls that start together can pass it.
 */
public class TimedCallRunner {

  // States of one call. Only the waiter moves it to ABANDONED, only the call moves it to DONE.
  private static final int NEW = 0;
  private static final int RUNNING = 1;
  private static final int DONE = 2;
  private static final int ABANDONED = 3;

  /** Thrown when the key already has the most abandoned calls the runner allows. */
  public static class TooManyAbandonedCallsException extends RuntimeException {
    private final int abandonedCalls;

    TooManyAbandonedCallsException(int abandonedCalls) {
      super(abandonedCalls + " earlier calls have not returned");
      this.abandonedCalls = abandonedCalls;
    }

    public int getAbandonedCalls() {
      return abandonedCalls;
    }
  }

  private final ExecutorService executor;

  // 0 means no limit, and then no call is counted.
  private final int maxAbandonedCallsPerKey;

  // Calls that timed out or were interrupted and have not returned yet, per key. A call that
  // returns before its waiter counts it makes the count -1 for a moment.
  private final Map<Object, Integer> abandonedCalls = new ConcurrentHashMap<>();

  @VisibleForTesting
  public TimedCallRunner(ExecutorService executor, int maxAbandonedCallsPerKey) {
    Preconditions.checkArgument(maxAbandonedCallsPerKey >= 0, "maxAbandonedCallsPerKey < 0");
    this.executor = executor;
    this.maxAbandonedCallsPerKey = maxAbandonedCallsPerKey;
  }

  /**
   * A runner on the pool yb.{@code poolName}, which must have queue_capacity = 0. Its threads are
   * named {@code threadPrefix}-N, and it is shut down with YBA.
   */
  public static TimedCallRunner create(
      PlatformExecutorFactory executorFactory,
      CoordinatedShutdown coordinatedShutdown,
      String poolName,
      String threadPrefix,
      int maxAbandonedCallsPerKey) {
    ExecutorService executor =
        executorFactory.createNonBlockingExecutor(
            poolName,
            new ThreadFactoryBuilder().setNameFormat(threadPrefix + "-%d").setDaemon(true).build());
    coordinatedShutdown.addTask(
        CoordinatedShutdown.PhaseServiceStop(),
        threadPrefix + "-shutdown",
        () -> {
          executor.shutdown();
          return CompletableFuture.completedFuture(Done.done());
        });
    return new TimedCallRunner(executor, maxAbandonedCallsPerKey);
  }

  /**
   * Runs the call and waits for its result up to the timeout. Abandoned calls are not counted.
   *
   * @throws RejectedExecutionException when every thread of the pool is busy
   * @throws TimeoutException when the call didn't finish in time
   * @throws InterruptedException when the waiting thread was interrupted
   * @throws ExecutionException when the call failed; its cause is the failure
   */
  public <T> T call(Callable<T> call, Duration timeout)
      throws TimeoutException, InterruptedException, ExecutionException {
    Future<T> future = executor.submit(call);
    try {
      return future.get(timeout.toMillis(), TimeUnit.MILLISECONDS);
    } catch (TimeoutException | InterruptedException e) {
      future.cancel(true /* mayInterruptIfRunning */);
      throw e;
    }
  }

  /**
   * Same as {@link #call(Callable, Duration)}, but rethrows the call's failure as is, wrapped in a
   * RuntimeException only when it is checked.
   */
  public <T> T callUnchecked(Callable<T> call, Duration timeout)
      throws TimeoutException, InterruptedException {
    try {
      return call(call, timeout);
    } catch (ExecutionException e) {
      Throwables.throwIfUnchecked(e.getCause());
      throw new RuntimeException(e.getCause());
    }
  }

  /**
   * Runs the call for the key and waits for its result up to the timeout. Same as {@link
   * #call(Callable, Duration)} when the runner has no limit on abandoned calls.
   *
   * @throws TooManyAbandonedCallsException when the key has too many abandoned calls
   * @throws RejectedExecutionException when every thread of the pool is busy
   * @throws TimeoutException when the call didn't finish in time
   * @throws InterruptedException when the waiting thread was interrupted
   * @throws ExecutionException when the call failed; its cause is the failure
   */
  public <T> T call(Object key, Callable<T> call, Duration timeout)
      throws TimeoutException, InterruptedException, ExecutionException {
    Objects.requireNonNull(key, "key");
    if (maxAbandonedCallsPerKey == 0) {
      return call(call, timeout);
    }
    int abandoned = getAbandonedCalls(key);
    if (abandoned >= maxAbandonedCallsPerKey) {
      throw new TooManyAbandonedCallsException(abandoned);
    }
    AtomicInteger state = new AtomicInteger(NEW);
    Future<T> future =
        executor.submit(
            () -> {
              if (!state.compareAndSet(NEW, RUNNING)) {
                return null;
              }
              try {
                return call.call();
              } finally {
                if (!state.compareAndSet(RUNNING, DONE)) {
                  addAbandonedCalls(key, -1);
                }
              }
            });
    try {
      return future.get(timeout.toMillis(), TimeUnit.MILLISECONDS);
    } catch (TimeoutException | InterruptedException e) {
      // Mark the call before the cancel, so that a call that has not started never runs.
      // A running one is counted until it returns.
      if (!state.compareAndSet(NEW, ABANDONED) && state.compareAndSet(RUNNING, ABANDONED)) {
        addAbandonedCalls(key, 1);
      }
      future.cancel(true /* mayInterruptIfRunning */);
      throw e;
    }
  }

  @VisibleForTesting
  public int getAbandonedCalls(Object key) {
    return abandonedCalls.getOrDefault(key, 0);
  }

  private void addAbandonedCalls(Object key, int delta) {
    abandonedCalls.merge(key, delta, (a, b) -> a + b == 0 ? null : a + b);
  }
}
