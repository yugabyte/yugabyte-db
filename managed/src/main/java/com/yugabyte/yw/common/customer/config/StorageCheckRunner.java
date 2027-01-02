// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.customer.config;

import com.yugabyte.yw.common.PlatformExecutorFactory;
import com.yugabyte.yw.common.TimedCallRunner;
import java.time.Duration;
import java.util.concurrent.Executors;
import java.util.concurrent.RejectedExecutionException;
import java.util.concurrent.TimeoutException;
import javax.inject.Inject;
import javax.inject.Singleton;
import org.apache.pekko.actor.CoordinatedShutdown;

/**
 * Runs the storage checks of the ValidateStorageConfig task with a deadline. They block on cloud
 * SDK calls that have no overall deadline of their own. When every thread of the pool
 * (yb.storage_config_validation) is busy, the check is rejected.
 */
@Singleton
public class StorageCheckRunner {

  public static final String POOL_NAME = "storage_config_validation";

  private final TimedCallRunner runner;

  @Inject
  public StorageCheckRunner(
      PlatformExecutorFactory executorFactory, CoordinatedShutdown coordinatedShutdown) {
    this.runner =
        TimedCallRunner.create(
            executorFactory,
            coordinatedShutdown,
            POOL_NAME,
            "storage-config-validation",
            0 /* maxAbandonedCallsPerKey */);
  }

  /**
   * Runs the check and waits for it up to the timeout. A failure of the check is rethrown as is.
   *
   * @throws RejectedExecutionException when every thread of the pool is busy
   * @throws TimeoutException when the check didn't finish in time
   * @throws InterruptedException when the waiting thread was interrupted
   */
  public void run(Runnable check, Duration timeout) throws TimeoutException, InterruptedException {
    runner.callUnchecked(Executors.callable(check), timeout);
  }
}
