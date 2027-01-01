// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.kms;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertThrows;

import com.google.common.util.concurrent.Uninterruptibles;
import java.time.Duration;
import java.util.UUID;
import java.util.concurrent.Callable;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.ExecutionException;
import java.util.concurrent.RejectedExecutionException;
import java.util.concurrent.SynchronousQueue;
import java.util.concurrent.ThreadPoolExecutor;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.TimeoutException;
import org.junit.After;
import org.junit.Test;

public class KmsKeyCheckRunnerTest {

  private static final Duration SHORT = Duration.ofMillis(100);

  private final CountDownLatch release = new CountDownLatch(1);
  private ThreadPoolExecutor executor;

  @After
  public void tearDown() {
    release.countDown();
    if (executor != null) {
      executor.shutdownNow();
    }
  }

  private KmsKeyCheckRunner runner(int maxThreads) {
    executor = new ThreadPoolExecutor(0, maxThreads, 1, TimeUnit.MINUTES, new SynchronousQueue<>());
    return new KmsKeyCheckRunner(executor);
  }

  // Like a KMS SDK socket read: ignores the interrupt of the timed-out wait.
  private Callable<String> hungCall() {
    return () -> {
      Uninterruptibles.awaitUninterruptibly(release);
      return "late";
    };
  }

  @Test(timeout = 10000)
  public void testHungConfigFailsAtOnceAndOtherConfigsStillRun() throws Exception {
    KmsKeyCheckRunner runner = runner(8);
    UUID hungConfig = UUID.randomUUID();
    for (int i = 0; i < KmsKeyCheckRunner.MAX_ABANDONED_CALLS_PER_CONFIG; i++) {
      assertThrows(TimeoutException.class, () -> runner.call(hungConfig, hungCall(), SHORT));
    }
    assertEquals(2, runner.getAbandonedCalls(hungConfig));
    // Fails before it takes a thread or waits.
    assertThrows(
        KmsKeyCheckRunner.KmsNotAnsweringException.class,
        () -> runner.call(hungConfig, () -> "key", Duration.ofMinutes(1)));
    assertEquals(2, executor.getActiveCount());
    assertEquals("key", runner.call(UUID.randomUUID(), () -> "key", SHORT));
  }

  @Test(timeout = 10000)
  public void testConfigRecoversWhenHungCallsReturn() throws Exception {
    KmsKeyCheckRunner runner = runner(8);
    UUID config = UUID.randomUUID();
    for (int i = 0; i < KmsKeyCheckRunner.MAX_ABANDONED_CALLS_PER_CONFIG; i++) {
      assertThrows(TimeoutException.class, () -> runner.call(config, hungCall(), SHORT));
    }
    release.countDown();
    while (runner.getAbandonedCalls(config) > 0) {
      Thread.sleep(10);
    }
    assertEquals("key", runner.call(config, () -> "key", SHORT));
  }

  @Test(timeout = 10000)
  public void testCallThatReturnsInTimeIsNotCounted() throws Exception {
    KmsKeyCheckRunner runner = runner(8);
    UUID config = UUID.randomUUID();
    assertEquals("key", runner.call(config, () -> "key", SHORT));
    assertThrows(
        ExecutionException.class,
        () ->
            runner.call(
                config,
                () -> {
                  throw new IllegalStateException("KMS key disabled");
                },
                SHORT));
    assertEquals(0, runner.getAbandonedCalls(config));
  }

  @Test(timeout = 10000)
  public void testFullPoolRejectsOtherConfigs() throws Exception {
    KmsKeyCheckRunner runner = runner(1);
    assertThrows(TimeoutException.class, () -> runner.call(UUID.randomUUID(), hungCall(), SHORT));
    assertThrows(
        RejectedExecutionException.class, () -> runner.call(UUID.randomUUID(), () -> "key", SHORT));
  }
}
