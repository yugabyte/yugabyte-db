// Copyright (c) YugabyteDB, Inc.

package api.v2.controllers;

import api.v2.handlers.ProviderValidationHandler;
import api.v2.models.ProviderValidation;
import api.v2.models.ProviderValidationSpec;
import api.v2.models.YBATask;
import com.google.inject.Inject;
import com.typesafe.config.Config;
import com.yugabyte.yw.common.audit.AuditService;
import com.yugabyte.yw.controllers.handlers.GFlagsAuditHandler;
import java.util.UUID;
import play.mvc.Http;

public class ProviderApiControllerImp extends ProviderApiControllerImpInterface {
  private final ProviderValidationHandler providerValidationHandler;

  @Inject
  public ProviderApiControllerImp(
      AuditService auditService,
      Config config,
      GFlagsAuditHandler gFlagsAuditHandler,
      ProviderValidationHandler providerValidationHandler) {
    super(auditService, config, gFlagsAuditHandler);
    this.providerValidationHandler = providerValidationHandler;
  }

  @Override
  public YBATask validateProvider(
      Http.Request request, UUID cUUID, ProviderValidationSpec providerValidationSpec) {
    return providerValidationHandler.validateProvider(cUUID, providerValidationSpec);
  }

  @Override
  public ProviderValidation getProviderValidation(Http.Request request, UUID cUUID, UUID vUUID) {
    return providerValidationHandler.getProviderValidation(cUUID, vUUID);
  }
}
