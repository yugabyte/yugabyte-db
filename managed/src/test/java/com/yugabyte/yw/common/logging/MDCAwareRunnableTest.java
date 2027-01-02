// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.logging;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertTrue;
import static org.mockito.Mockito.mockStatic;

import java.util.HashMap;
import java.util.UUID;
import java.util.concurrent.FutureTask;
import org.junit.Test;
import org.mockito.MockedStatic;

public class MDCAwareRunnableTest {

  @Test
  public void testRunsWhenCorrelationIdCannotBeGenerated() throws Exception {
    FutureTask<String> future = new FutureTask<>(() -> "done");
    MDCAwareRunnable runnable = new MDCAwareRunnable(new HashMap<>(), future);
    try (MockedStatic<UUID> uuidMock = mockStatic(UUID.class)) {
      uuidMock
          .when(UUID::randomUUID)
          .thenThrow(new RuntimeException("RDSEED persistently failed to produce entropy"));
      runnable.run();
    }
    assertTrue(future.isDone());
    assertEquals("done", future.get());
  }
}
