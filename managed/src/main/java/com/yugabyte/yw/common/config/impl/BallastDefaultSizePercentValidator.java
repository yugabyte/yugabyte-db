// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.config.impl;

import com.yugabyte.yw.common.BallastUtil;
import com.yugabyte.yw.common.config.ProviderConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfigPreChangeValidator;
import javax.inject.Singleton;

@Singleton
public class BallastDefaultSizePercentValidator implements RuntimeConfigPreChangeValidator {

  @Override
  public String getKeyPath() {
    return ProviderConfKeys.ballastDefaultSizePercent.getKey();
  }

  @Override
  public void validateAny(String path, String newValue) {
    BallastUtil.validatePercentage(
        ProviderConfKeys.ballastDefaultSizePercent.getDataType().getParser().apply(newValue));
  }
}
