// Copyright (c) YugabyteDB, Inc.

package api.v2.controllers;

import api.v2.handlers.YbaInstanceHandler;
import api.v2.handlers.YbaTelemetryConfigHandler;
import api.v2.models.YBAInfo;
import api.v2.models.YbaTelemetryConfig;
import com.google.inject.Inject;
import com.typesafe.config.Config;
import com.yugabyte.yw.common.audit.AuditService;
import com.yugabyte.yw.controllers.handlers.GFlagsAuditHandler;
import java.util.UUID;
import play.mvc.Http;

public class YbaInstanceApiControllerImp extends YbaInstanceApiControllerImpInterface {
  private final YbaInstanceHandler ybaInstanceHandler;
  private final YbaTelemetryConfigHandler ybaTelemetryConfigHandler;

  @Inject
  public YbaInstanceApiControllerImp(
      AuditService auditService,
      Config config,
      GFlagsAuditHandler gFlagsAuditHandler,
      YbaInstanceHandler ybaInstanceHandler,
      YbaTelemetryConfigHandler ybaTelemetryConfigHandler) {
    super(auditService, config, gFlagsAuditHandler);
    this.ybaInstanceHandler = ybaInstanceHandler;
    this.ybaTelemetryConfigHandler = ybaTelemetryConfigHandler;
  }

  @Override
  public YBAInfo getYBAInstanceInfo(Http.Request request) {
    return ybaInstanceHandler.getYBAInstanceInfo();
  }

  @Override
  public YbaTelemetryConfig getYbaTelemetryConfig(Http.Request request, UUID cUUID) {
    return ybaTelemetryConfigHandler.get(cUUID);
  }

  @Override
  public YbaTelemetryConfig setYbaTelemetryConfig(
      Http.Request request, UUID cUUID, YbaTelemetryConfig ybaTelemetryConfig) {
    return ybaTelemetryConfigHandler.set(cUUID, ybaTelemetryConfig);
  }
}
