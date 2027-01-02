// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.config.impl;

import static com.yugabyte.yw.models.ScopedRuntimeConfig.GLOBAL_SCOPE_UUID;
import static org.junit.Assert.assertThrows;

import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.config.RuntimeConfigPreChangeNotifier;
import org.junit.Before;
import org.junit.Test;

public class BallastSizeValidatorsTest extends FakeDBApplication {

  private static final String PERCENT = "yb.ballast.default_size_percent";
  private static final String MIN = "yb.ballast.min_bytes";
  private static final String MAX = "yb.ballast.max_bytes";

  private RuntimeConfigPreChangeNotifier notifier;

  @Before
  public void setUp() {
    notifier = app.injector().instanceOf(RuntimeConfigPreChangeNotifier.class);
  }

  private void set(String key, String value) {
    notifier.notifyListeners(GLOBAL_SCOPE_UUID, key, value);
    app.injector()
        .instanceOf(SettableRuntimeConfigFactory.class)
        .globalRuntimeConf()
        .setValue(key, value);
  }

  private void assertRefused(String key, String value) {
    assertThrows(PlatformServiceException.class, () -> set(key, value));
  }

  @Test
  public void minMustNotExceedMax() {
    // The defaults are 2 GiB and 10 GiB.
    assertRefused(MIN, "11 GiB");
    assertRefused(MAX, "1 GiB");
    assertRefused(MIN, "0");
    set(MIN, "10 GiB");
    set(MAX, "20 GiB");
    set(MIN, "15 GiB");
  }

  @Test
  public void resetIsCheckedAgainstTheDefault() {
    set(MAX, "20 GiB");
    set(MIN, "15 GiB");

    assertThrows(
        PlatformServiceException.class,
        () -> notifier.notifyListenersDeleteConfig(GLOBAL_SCOPE_UUID, MAX));
    notifier.notifyListenersDeleteConfig(GLOBAL_SCOPE_UUID, MIN);
  }

  @Test
  public void percentageMustBeInRange() {
    assertRefused(PERCENT, "0");
    assertRefused(PERCENT, "101");
    set(PERCENT, "5");
  }
}
