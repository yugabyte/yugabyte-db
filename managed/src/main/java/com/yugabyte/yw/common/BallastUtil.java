// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common;

import static play.mvc.Http.Status.BAD_REQUEST;

public class BallastUtil {

  private BallastUtil() {}

  /**
   * Size of the ballast file on a data disk: the given percentage of the disk, clamped to
   * [minBytes, maxBytes].
   */
  public static long computeSizeBytes(
      long diskTotalBytes, int percentageSize, long minBytes, long maxBytes) {
    if (diskTotalBytes <= 0) {
      throw new IllegalArgumentException("Invalid disk size " + diskTotalBytes);
    }
    validatePercentage(percentageSize);
    validateBounds(minBytes, maxBytes);
    long size = diskTotalBytes / 100 * percentageSize;
    return Math.min(Math.max(size, minBytes), maxBytes);
  }

  public static void validatePercentage(int percentageSize) {
    if (percentageSize < 1 || percentageSize > 100) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          "Ballast size percentage must be between 1 and 100, but got " + percentageSize);
    }
  }

  public static void validateBounds(long minBytes, long maxBytes) {
    if (minBytes <= 0) {
      throw new PlatformServiceException(
          BAD_REQUEST, "yb.ballast.min_bytes must be positive, but got " + minBytes);
    }
    if (minBytes > maxBytes) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          String.format(
              "yb.ballast.min_bytes (%d) must not be greater than yb.ballast.max_bytes (%d)",
              minBytes, maxBytes));
    }
  }
}
