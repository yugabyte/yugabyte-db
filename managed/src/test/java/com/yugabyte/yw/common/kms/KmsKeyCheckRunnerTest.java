// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.kms;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertThrows;

import com.google.common.util.concurrent.Uninterruptibles;
import com.yugabyte.yw.common.TimedCallRunner;
import com.yugabyte.yw.common.kms.KmsKeyCheckRunner.KmsNotAnsweringException;
import java.time.Duration;
import java.util.UUID;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.SynchronousQueue;
import java.util.concurrent.ThreadPoolExecutor;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.TimeoutException;
import org.junit.Test;

public class KmsKeyCheckRunnerTest {

  @Test(timeout = 10000)
  public void testHungConfigFailsAsKmsNotAnswering() throws Exception {
    CountDownLatch release = new CountDownLatch(1);
    ThreadPoolExecutor executor =
        new ThreadPoolExecutor(0, 8, 1, TimeUnit.MINUTES, new SynchronousQueue<>());
    try {
      KmsKeyCheckRunner runner =
          new KmsKeyCheckRunner(
              new TimedCallRunner(executor, KmsKeyCheckRunner.MAX_ABANDONED_CALLS_PER_CONFIG));
      UUID config = UUID.randomUUID();
      for (int i = 0; i < KmsKeyCheckRunner.MAX_ABANDONED_CALLS_PER_CONFIG; i++) {
        assertThrows(
            TimeoutException.class,
            () ->
                runner.call(
                    config,
                    () -> {
                      Uninterruptibles.awaitUninterruptibly(release);
                      return "late";
                    },
                    Duration.ofMillis(100)));
      }
      KmsNotAnsweringException e =
          assertThrows(
              KmsNotAnsweringException.class,
              () -> runner.call(config, () -> "key", Duration.ofMinutes(1)));
      assertEquals("2 earlier calls have not returned", e.getMessage());
    } finally {
      release.countDown();
      executor.shutdownNow();
    }
  }
}
