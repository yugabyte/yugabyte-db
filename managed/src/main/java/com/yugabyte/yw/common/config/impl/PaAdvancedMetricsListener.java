// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.config.impl;

import com.google.inject.Provider;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfigChangeListener;
import com.yugabyte.yw.common.pa.PACollectorSync;
import javax.inject.Inject;
import javax.inject.Singleton;

/** Registers universes for Advanced Metrics as soon as the flag is turned on. */
@Singleton
public class PaAdvancedMetricsListener implements RuntimeConfigChangeListener {

  // A Provider, since PACollectorSync depends on the runtime config factory that notifies us.
  private final Provider<PACollectorSync> paCollectorSync;

  @Inject
  public PaAdvancedMetricsListener(Provider<PACollectorSync> paCollectorSync) {
    this.paCollectorSync = paCollectorSync;
  }

  @Override
  public String getKeyPath() {
    return GlobalConfKeys.paAdvancedMetricsEnabled.getKey();
  }

  @Override
  public void processGlobal() {
    paCollectorSync.get().syncNow();
  }
}
