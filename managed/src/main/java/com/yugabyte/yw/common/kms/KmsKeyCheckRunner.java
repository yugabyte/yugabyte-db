// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.kms;

import com.google.common.annotations.VisibleForTesting;
import com.yugabyte.yw.common.PlatformExecutorFactory;
import com.yugabyte.yw.common.TimedCallRunner;
import com.yugabyte.yw.common.TimedCallRunner.TooManyAbandonedCallsException;
import java.time.Duration;
import java.util.UUID;
import java.util.concurrent.Callable;
import java.util.concurrent.ExecutionException;
import java.util.concurrent.RejectedExecutionException;
import java.util.concurrent.TimeoutException;
import javax.inject.Inject;
import javax.inject.Singleton;
import org.apache.pekko.actor.CoordinatedShutdown;

/**
 * Runs the KMS call of the CheckUniverseKeyInKms precheck with a deadline, so a hung KMS does not
 * hold the universe lock. A KMS config with MAX_ABANDONED_CALLS_PER_CONFIG abandoned calls fails
 * its new checks at once, so one hung KMS does not take the threads that other configs need.
 */
@Singleton
public class KmsKeyCheckRunner {

  public static final String POOL_NAME = "kms_key_check";

  static final int MAX_ABANDONED_CALLS_PER_CONFIG = 2;

  /** Thrown when the KMS config already has MAX_ABANDONED_CALLS_PER_CONFIG abandoned calls. */
  public static class KmsNotAnsweringException extends RuntimeException {
    KmsNotAnsweringException(TooManyAbandonedCallsException cause) {
      super(cause.getMessage(), cause);
    }
  }

  private final TimedCallRunner runner;

  @Inject
  public KmsKeyCheckRunner(
      PlatformExecutorFactory executorFactory, CoordinatedShutdown coordinatedShutdown) {
    this(
        TimedCallRunner.create(
            executorFactory,
            coordinatedShutdown,
            POOL_NAME,
            "kms-key-check",
            MAX_ABANDONED_CALLS_PER_CONFIG));
  }

  @VisibleForTesting
  KmsKeyCheckRunner(TimedCallRunner runner) {
    this.runner = runner;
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
    try {
      return runner.call(kmsConfigUuid, call, timeout);
    } catch (TooManyAbandonedCallsException e) {
      throw new KmsNotAnsweringException(e);
    }
  }
}
