// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.export;

import lombok.AllArgsConstructor;
import lombok.Getter;

/** A log the collector next to YBA can export. Where it is on disk is in reference.conf. */
@AllArgsConstructor
@Getter
public enum YbaLogSource {
  YBA("yugaware"),
  YBA_CTL("yba-ctl"),
  BYOC_API_PROXY("byoc-api-proxy"),
  PERF_ADVISOR("perf-advisor");

  /** The service.name of the exported logs. */
  private final String serviceName;
}
