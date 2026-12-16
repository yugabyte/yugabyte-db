// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.aeon;

import com.google.inject.Inject;
import com.google.inject.Singleton;
import com.yugabyte.yw.common.PlatformScheduler;
import java.time.Duration;

/**
 * Keeps every Aeon integration's ingest keys fresh. Runs on the HA leader only, so two YBAs never
 * mint keys for the same integration.
 */
@Singleton
public class AeonIngestKeyRotator {

  /** Far shorter than any key lifetime, so a key is replaced soon after half of it has passed. */
  private static final Duration INTERVAL = Duration.ofHours(1);

  private final PlatformScheduler platformScheduler;
  private final AeonIntegrationService service;

  @Inject
  public AeonIngestKeyRotator(PlatformScheduler platformScheduler, AeonIntegrationService service) {
    this.platformScheduler = platformScheduler;
    this.service = service;
  }

  public void start() {
    platformScheduler.schedule(
        getClass().getSimpleName(), Duration.ofMinutes(5), INTERVAL, service::maintainAll);
  }
}
