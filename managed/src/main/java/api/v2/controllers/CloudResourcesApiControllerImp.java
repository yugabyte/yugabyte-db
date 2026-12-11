// Copyright (c) YugabyteDB, Inc.

package api.v2.controllers;

import api.v2.handlers.CloudResourcesHandler;
import api.v2.models.CloudNetworkDetails;
import api.v2.models.CloudNetworkList;
import com.google.inject.Inject;
import com.typesafe.config.Config;
import com.yugabyte.yw.common.audit.AuditService;
import com.yugabyte.yw.controllers.handlers.GFlagsAuditHandler;
import java.util.UUID;
import play.mvc.Http;

public class CloudResourcesApiControllerImp extends CloudResourcesApiControllerImpInterface {
  private final CloudResourcesHandler cloudResourcesHandler;

  @Inject
  public CloudResourcesApiControllerImp(
      AuditService auditService,
      Config config,
      GFlagsAuditHandler gFlagsAuditHandler,
      CloudResourcesHandler cloudResourcesHandler) {
    super(auditService, config, gFlagsAuditHandler);
    this.cloudResourcesHandler = cloudResourcesHandler;
  }

  @Override
  public CloudNetworkList listCloudNetworks(
      Http.Request request,
      UUID cUUID,
      String cloud,
      String region,
      String project,
      String subscriptionId,
      String resourceGroup) {
    return cloudResourcesHandler.listNetworks(
        cloud, region, project, subscriptionId, resourceGroup);
  }

  @Override
  public CloudNetworkDetails getCloudNetworkDetails(
      Http.Request request,
      UUID cUUID,
      String cloud,
      String networkId,
      String region,
      String project,
      String subscriptionId,
      String resourceGroup) {
    return cloudResourcesHandler.getNetworkDetails(
        cloud, networkId, region, project, subscriptionId, resourceGroup);
  }
}
