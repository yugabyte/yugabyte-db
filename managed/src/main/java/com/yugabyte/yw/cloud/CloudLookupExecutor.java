// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.cloud;

import com.google.common.util.concurrent.ThreadFactoryBuilder;
import com.google.inject.Inject;
import com.google.inject.Singleton;
import com.yugabyte.yw.common.PlatformExecutorFactory;
import java.time.Duration;
import java.util.concurrent.Executor;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.ThreadPoolExecutor;

/** Shared bounded pool on which a network details lookup reads its lists in parallel. */
@Singleton
public class CloudLookupExecutor implements Executor {
  private static final int THREADS = 8;
  private static final int QUEUE_CAPACITY = 64;

  private final ExecutorService executor;

  @Inject
  public CloudLookupExecutor(PlatformExecutorFactory executorFactory) {
    // A pool grows past its core size only when its queue is full, so core and max are the same,
    // and idle threads end after the keep-alive time.
    ThreadPoolExecutor pool =
        executorFactory.createExecutor(
            "cloud_network_lookup",
            THREADS,
            THREADS,
            Duration.ofMinutes(1) /* keepAliveTime */,
            QUEUE_CAPACITY,
            new ThreadFactoryBuilder().setNameFormat("cloud-network-lookup-%d").build());
    pool.allowCoreThreadTimeOut(true);
    this.executor = pool;
  }

  @Override
  public void execute(Runnable command) {
    executor.execute(command);
  }
}
