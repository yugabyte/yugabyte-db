// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.pa;

import static org.junit.Assert.assertTrue;

import com.google.common.collect.ImmutableMap;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.models.Customer;
import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.Path;
import org.junit.Test;
import play.Application;

public class PACollectorSyncNoCustomerTest extends FakeDBApplication {

  private Path dir;

  @Override
  protected Application provideApplication() {
    try {
      dir = Files.createTempDirectory("otel-collector");
    } catch (IOException e) {
      throw new RuntimeException(e);
    }
    return provideApplication(
        ImmutableMap.of(
            "yb.yba_otel_collector.config_dir",
            dir.toString(),
            "yb.yba_otel_collector.log_export.enabled",
            "true",
            "yb.yba_otel_collector.log_export.endpoint",
            "https://logs.example.com/v1/logs"));
  }

  /** An HA standby has no customers, nor does a YBA before anyone registers. */
  @Test
  public void logsAreExportedBeforeThereIsACustomer() {
    assertTrue(Customer.getAll().isEmpty());

    app.injector().instanceOf(PACollectorSync.class).initializeAll();

    assertTrue(Files.exists(dir.resolve("config.yml")));
  }
}
