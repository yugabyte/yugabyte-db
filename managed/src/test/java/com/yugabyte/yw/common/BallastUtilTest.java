// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertThrows;

import org.junit.Test;

public class BallastUtilTest {

  private static final long GIB = 1024L * 1024 * 1024;
  private static final long MIN = 2 * GIB;
  private static final long MAX = 10 * GIB;

  @Test
  public void testPercentageWithinBounds() {
    assertEquals(5 * GIB, BallastUtil.computeSizeBytes(500 * GIB, 1, MIN, MAX));
    assertEquals(6 * GIB, BallastUtil.computeSizeBytes(200 * GIB, 3, MIN, MAX));
  }

  @Test
  public void testClampedToBounds() {
    assertEquals(MIN, BallastUtil.computeSizeBytes(100 * GIB, 1, MIN, MAX));
    assertEquals(MAX, BallastUtil.computeSizeBytes(2048 * GIB, 1, MIN, MAX));
    // Equal bounds fix the size.
    assertEquals(MIN, BallastUtil.computeSizeBytes(2048 * GIB, 1, MIN, MIN));
  }

  @Test
  public void testVeryLargeDiskDoesNotOverflow() {
    assertEquals(MAX, BallastUtil.computeSizeBytes(Long.MAX_VALUE, 100, MIN, MAX));
  }

  @Test
  public void testInvalidInput() {
    assertThrows(
        IllegalArgumentException.class, () -> BallastUtil.computeSizeBytes(0, 1, MIN, MAX));
    for (int percentage : new int[] {-1, 0, 101}) {
      assertThrows(
          PlatformServiceException.class,
          () -> BallastUtil.computeSizeBytes(500 * GIB, percentage, MIN, MAX));
    }
    assertThrows(
        PlatformServiceException.class, () -> BallastUtil.computeSizeBytes(500 * GIB, 1, MAX, MIN));
    assertThrows(
        PlatformServiceException.class, () -> BallastUtil.computeSizeBytes(500 * GIB, 1, 0, MAX));
  }
}
