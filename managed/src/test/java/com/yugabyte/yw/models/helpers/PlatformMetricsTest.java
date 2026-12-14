// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.models.helpers;

import static org.junit.Assert.assertEquals;

import java.util.Arrays;
import java.util.List;
import java.util.stream.Collectors;
import org.junit.Test;

public class PlatformMetricsTest {

  // MetricsController drops the unit, and logs a warning on every scrape, for a metric whose name
  // doesn't end with it.
  @Test
  public void testMetricNamesEndWithTheirUnit() {
    List<String> invalid =
        Arrays.stream(PlatformMetrics.values())
            .filter(m -> !m.getUnitName().isEmpty())
            .filter(m -> !m.getMetricName().endsWith("_" + m.getUnitName()))
            .map(PlatformMetrics::getMetricName)
            .collect(Collectors.toList());
    assertEquals(List.of(), invalid);
  }
}
