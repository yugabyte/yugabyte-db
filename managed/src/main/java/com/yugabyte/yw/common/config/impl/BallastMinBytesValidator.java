// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.config.impl;

import com.typesafe.config.Config;
import com.yugabyte.yw.common.BallastUtil;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.config.RuntimeConfigPreChangeValidator;
import java.util.UUID;
import javax.inject.Inject;
import javax.inject.Singleton;

@Singleton
public class BallastMinBytesValidator implements RuntimeConfigPreChangeValidator {

  @Inject private Config staticConfig;
  @Inject private RuntimeConfGetter confGetter;

  @Override
  public String getKeyPath() {
    return GlobalConfKeys.ballastMinBytes.getKey();
  }

  @Override
  public void validateConfigGlobal(UUID scopeUUID, String path, String newValue) {
    validate(GlobalConfKeys.ballastMinBytes.getDataType().getParser().apply(newValue));
  }

  @Override
  public void validateDeleteConfig(UUID scopeUUID, String path) {
    // A reset is a set to the application.conf default.
    validate(staticConfig.getBytes(path));
  }

  private void validate(long minBytes) {
    BallastUtil.validateBounds(minBytes, confGetter.getGlobalConf(GlobalConfKeys.ballastMaxBytes));
  }
}
