// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.config.impl;

import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.config.RuntimeConfigChangeListener;
import com.yugabyte.yw.common.pa.PACollectorSync;
import javax.inject.Inject;
import javax.inject.Singleton;

/**
 * Registers universes for Advanced Metrics as soon as the flag is turned on, and removes those
 * registrations when it is turned off.
 */
@Singleton
public class PaAdvancedMetricsListener implements RuntimeConfigChangeListener {

  private final PACollectorSync paCollectorSync;
  private final RuntimeConfGetter confGetter;

  @Inject
  public PaAdvancedMetricsListener(PACollectorSync paCollectorSync, RuntimeConfGetter confGetter) {
    this.paCollectorSync = paCollectorSync;
    this.confGetter = confGetter;
  }

  @Override
  public String getKeyPath() {
    return GlobalConfKeys.paAdvancedMetricsEnabled.getKey();
  }

  @Override
  public void processGlobal() {
    if (confGetter.getGlobalConf(GlobalConfKeys.paAdvancedMetricsEnabled)) {
      paCollectorSync.syncNow();
    } else {
      paCollectorSync.removeAdvancedMetricsNow();
    }
  }
}
