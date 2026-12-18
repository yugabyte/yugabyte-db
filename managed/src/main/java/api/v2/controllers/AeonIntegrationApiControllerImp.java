// Copyright (c) YugabyteDB, Inc.

package api.v2.controllers;

import api.v2.handlers.AeonIntegrationHandler;
import api.v2.models.AeonIntegration;
import api.v2.models.AeonIntegrationSpec;
import com.google.inject.Inject;
import com.typesafe.config.Config;
import com.yugabyte.yw.common.audit.AuditService;
import com.yugabyte.yw.controllers.handlers.GFlagsAuditHandler;
import java.util.List;
import java.util.UUID;
import play.mvc.Http;

public class AeonIntegrationApiControllerImp extends AeonIntegrationApiControllerImpInterface {

  private final AeonIntegrationHandler handler;

  @Inject
  public AeonIntegrationApiControllerImp(
      AuditService auditService,
      Config config,
      GFlagsAuditHandler gFlagsAuditHandler,
      AeonIntegrationHandler handler) {
    super(auditService, config, gFlagsAuditHandler);
    this.handler = handler;
  }

  @Override
  public List<AeonIntegration> listAeonIntegrations(Http.Request request, UUID cUUID)
      throws Exception {
    return handler.list(cUUID);
  }

  @Override
  public AeonIntegration getAeonIntegration(Http.Request request, UUID cUUID, UUID aiUUID)
      throws Exception {
    return handler.get(cUUID, aiUUID);
  }

  @Override
  public AeonIntegration createAeonIntegration(
      Http.Request request, UUID cUUID, AeonIntegrationSpec aeonIntegrationSpec) throws Exception {
    return handler.create(cUUID, aeonIntegrationSpec);
  }

  @Override
  public AeonIntegration editAeonIntegration(
      Http.Request request, UUID cUUID, UUID aiUUID, AeonIntegrationSpec aeonIntegrationSpec)
      throws Exception {
    return handler.edit(cUUID, aiUUID, aeonIntegrationSpec);
  }

  @Override
  public void deleteAeonIntegration(Http.Request request, UUID cUUID, UUID aiUUID, Boolean force)
      throws Exception {
    handler.delete(cUUID, aiUUID, force);
  }

  @Override
  public AeonIntegration rotateAeonIntegrationKey(Http.Request request, UUID cUUID, UUID aiUUID)
      throws Exception {
    return handler.rotateKey(cUUID, aiUUID);
  }
}
