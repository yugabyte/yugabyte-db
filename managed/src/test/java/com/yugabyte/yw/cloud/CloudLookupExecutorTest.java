// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.cloud;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;
import static org.mockito.Mockito.mock;

import com.typesafe.config.Config;
import com.typesafe.config.ConfigFactory;
import com.yugabyte.yw.cloud.CloudNetworkLookup.Page;
import com.yugabyte.yw.common.PlatformExecutorFactory;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.ShutdownHookHandler;
import java.time.Duration;
import java.util.List;
import java.util.concurrent.CompletableFuture;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.RejectedExecutionException;
import java.util.concurrent.TimeUnit;
import org.apache.pekko.actor.CoordinatedShutdown;
import org.junit.After;
import org.junit.Before;
import org.junit.Test;

public class CloudLookupExecutorTest {
  private final CountDownLatch release = new CountDownLatch(1);
  private CloudLookupExecutor executor;

  @Before
  public void setUp() {
    Config config =
        ConfigFactory.parseString(
            "yb.cloud_network_lookup { core_threads = 0, max_threads = 1,"
                + " thread_ttl = 1 minute, queue_capacity = 0 }");
    PlatformExecutorFactory factory =
        new PlatformExecutorFactory(config, mock(ShutdownHookHandler.class));
    executor = new CloudLookupExecutor(factory, mock(CoordinatedShutdown.class));
  }

  @After
  public void tearDown() {
    release.countDown();
  }

  /** Keeps the only thread busy. The pool has no queue. */
  private void fillPool() throws InterruptedException {
    CountDownLatch started = new CountDownLatch(1);
    executor.execute(
        () -> {
          started.countDown();
          waitForRelease();
        });
    assertTrue(started.await(10, TimeUnit.SECONDS));
  }

  private void waitForRelease() {
    try {
      release.await();
    } catch (InterruptedException e) {
      Thread.currentThread().interrupt();
    }
  }

  @Test
  public void fullPoolRejectsRightAway() throws InterruptedException {
    fillPool();

    long start = System.nanoTime();
    assertThrows(RejectedExecutionException.class, () -> executor.execute(() -> {}));
    assertTrue(System.nanoTime() - start < TimeUnit.SECONDS.toNanos(1));
  }

  @Test
  public void fullPoolReadsOnTheCallingThread() throws InterruptedException {
    fillPool();
    Thread caller = Thread.currentThread();

    CompletableFuture<Page<Thread>> read =
        CloudNetworkLookup.readAsync(
            executor, () -> Page.of(List.of(Thread.currentThread()), Thread::getName), e -> null);

    assertTrue(read.isDone());
    assertEquals(List.of(caller), read.join().getItems());
  }

  @Test
  public void slowReadFailsAfterTimeout() {
    CompletableFuture<Page<String>> slow =
        CloudNetworkLookup.readAsync(
            executor,
            () -> {
              waitForRelease();
              return Page.empty();
            },
            e -> null);

    long start = System.nanoTime();
    CloudNetworkLookup.awaitAll(Duration.ofMillis(200), slow);
    assertTrue(System.nanoTime() - start < TimeUnit.SECONDS.toNanos(5));

    PlatformServiceException e =
        assertThrows(
            PlatformServiceException.class,
            () ->
                CloudNetworkLookup.await(
                    slow, cause -> CloudNetworkLookup.cloudError("GCP", "subnets", cause)));
    assertEquals(502, e.getHttpStatus());
    assertTrue(e.getMessage(), e.getMessage().contains("did not finish"));
  }
}
