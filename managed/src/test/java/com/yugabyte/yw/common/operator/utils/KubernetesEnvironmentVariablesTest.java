// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.operator.utils;

import static org.junit.Assert.assertEquals;

import org.junit.Test;

public class KubernetesEnvironmentVariablesTest {

  @Test
  public void testMemoryQuantityBytes() {
    assertEquals(512L * 1024 * 1024, KubernetesEnvironmentVariables.memoryQuantityBytes("512Mi"));
    assertEquals(
        4L * 1024 * 1024 * 1024, KubernetesEnvironmentVariables.memoryQuantityBytes("4Gi"));
    assertEquals(1_000_000_000L, KubernetesEnvironmentVariables.memoryQuantityBytes(" 1G "));
    assertEquals(1024L, KubernetesEnvironmentVariables.memoryQuantityBytes("1024"));
    assertEquals(-1L, KubernetesEnvironmentVariables.memoryQuantityBytes(null));
    assertEquals(-1L, KubernetesEnvironmentVariables.memoryQuantityBytes(""));
    assertEquals(-1L, KubernetesEnvironmentVariables.memoryQuantityBytes("lots"));
  }
}
