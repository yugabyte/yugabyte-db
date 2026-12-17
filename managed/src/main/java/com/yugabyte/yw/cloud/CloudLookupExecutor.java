// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.cloud;

import com.google.common.util.concurrent.ThreadFactoryBuilder;
import com.google.inject.Inject;
import com.google.inject.Singleton;
import com.yugabyte.yw.common.PlatformExecutorFactory;
import java.util.concurrent.CompletableFuture;
import java.util.concurrent.Executor;
import java.util.concurrent.ExecutorService;
import org.apache.pekko.Done;
import org.apache.pekko.actor.CoordinatedShutdown;

/**
 * Shared bounded pool (yb.cloud_network_lookup) on which a network details lookup reads its lists
 * in parallel. When the pool and its queue are full, a read is rejected right away, and the caller
 * reads on its own thread.
 */
@Singleton
public class CloudLookupExecutor implements Executor {
  public static final String POOL_NAME = "cloud_network_lookup";

  private final ExecutorService executor;

  @Inject
  public CloudLookupExecutor(
      PlatformExecutorFactory executorFactory, CoordinatedShutdown coordinatedShutdown) {
    this.executor =
        executorFactory.createNonBlockingExecutor(
            POOL_NAME,
            new ThreadFactoryBuilder()
                .setNameFormat("cloud-network-lookup-%d")
                .setDaemon(true)
                .build());
    coordinatedShutdown.addTask(
        CoordinatedShutdown.PhaseServiceStop(),
        "cloud-network-lookup-shutdown",
        () -> {
          executor.shutdown();
          return CompletableFuture.completedFuture(Done.done());
        });
  }

  @Override
  public void execute(Runnable command) {
    executor.execute(command);
  }
}
