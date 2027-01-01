// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.kms;

import com.google.common.annotations.VisibleForTesting;
import com.google.common.util.concurrent.ThreadFactoryBuilder;
import com.yugabyte.yw.common.PlatformExecutorFactory;
import java.time.Duration;
import java.util.Map;
import java.util.UUID;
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
import javax.inject.Inject;
import javax.inject.Singleton;
import org.apache.pekko.Done;
import org.apache.pekko.actor.CoordinatedShutdown;

/**
 * Runs the KMS call of the CheckUniverseKeyInKms precheck with a deadline, so a hung KMS does not
 * hold the universe lock. Same pattern as StorageCheckRunner: a call that timed out keeps its
 * thread until the KMS SDK returns, so the pool (yb.kms_key_check) has no queue and rejects a call
 * when every thread is busy. A KMS config with MAX_ABANDONED_CALLS_PER_CONFIG such calls fails its
 * new checks at once, so one hung KMS does not take the threads that other configs need.
 */
@Singleton
public class KmsKeyCheckRunner {

  public static final String POOL_NAME = "kms_key_check";

  static final int MAX_ABANDONED_CALLS_PER_CONFIG = 2;

  // States of one call. Only the waiter moves it to ABANDONED, only the call moves it to DONE.
  private static final int NEW = 0;
  private static final int RUNNING = 1;
  private static final int DONE = 2;
  private static final int ABANDONED = 3;

  /** Thrown when the KMS config already has MAX_ABANDONED_CALLS_PER_CONFIG abandoned calls. */
  public static class KmsNotAnsweringException extends RuntimeException {
    KmsNotAnsweringException(int abandonedCalls) {
      super(abandonedCalls + " earlier calls have not returned");
    }
  }

  private final ExecutorService executor;

  // Calls that timed out or were interrupted and have not returned yet, per KMS config. A call
  // that returns before its waiter counts it makes the count -1 for a moment.
  private final Map<UUID, Integer> abandonedCalls = new ConcurrentHashMap<>();

  @Inject
  public KmsKeyCheckRunner(
      PlatformExecutorFactory executorFactory, CoordinatedShutdown coordinatedShutdown) {
    this(
        executorFactory.createNonBlockingExecutor(
            POOL_NAME,
            new ThreadFactoryBuilder().setNameFormat("kms-key-check-%d").setDaemon(true).build()));
    coordinatedShutdown.addTask(
        CoordinatedShutdown.PhaseServiceStop(),
        "kms-key-check-shutdown",
        () -> {
          executor.shutdown();
          return CompletableFuture.completedFuture(Done.done());
        });
  }

  @VisibleForTesting
  KmsKeyCheckRunner(ExecutorService executor) {
    this.executor = executor;
  }

  /**
   * Runs the call to the KMS config and waits for its result up to the timeout.
   *
   * @throws KmsNotAnsweringException when the config has too many abandoned calls
   * @throws RejectedExecutionException when every thread of the pool is busy
   * @throws TimeoutException when the call didn't finish in time
   * @throws InterruptedException when the waiting thread was interrupted
   * @throws ExecutionException when the call failed; its cause is the failure
   */
  public <T> T call(UUID kmsConfigUuid, Callable<T> call, Duration timeout)
      throws TimeoutException, InterruptedException, ExecutionException {
    int abandoned = getAbandonedCalls(kmsConfigUuid);
    if (abandoned >= MAX_ABANDONED_CALLS_PER_CONFIG) {
      throw new KmsNotAnsweringException(abandoned);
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
                  addAbandonedCalls(kmsConfigUuid, -1);
                }
              }
            });
    try {
      return future.get(timeout.toMillis(), TimeUnit.MILLISECONDS);
    } catch (TimeoutException | InterruptedException e) {
      // A call that has not started never runs. A running one is counted until it returns.
      if (!state.compareAndSet(NEW, ABANDONED) && state.compareAndSet(RUNNING, ABANDONED)) {
        addAbandonedCalls(kmsConfigUuid, 1);
      }
      future.cancel(true /* mayInterruptIfRunning */);
      throw e;
    }
  }

  @VisibleForTesting
  int getAbandonedCalls(UUID kmsConfigUuid) {
    return abandonedCalls.getOrDefault(kmsConfigUuid, 0);
  }

  private void addAbandonedCalls(UUID kmsConfigUuid, int delta) {
    abandonedCalls.merge(kmsConfigUuid, delta, (a, b) -> a + b == 0 ? null : a + b);
  }
}
