// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.controllers;

import static com.yugabyte.yw.controllers.UniverseControllerRequestBinder.bindConfigureParams;
import static com.yugabyte.yw.controllers.UniverseControllerRequestBinder.bindFormDataToTaskParams;

import com.fasterxml.jackson.databind.node.ObjectNode;
import com.google.inject.Inject;
import com.yugabyte.yw.common.KubernetesOverridesRedactor;
import com.yugabyte.yw.common.PlacementInfoUtil;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.RedactingService;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.gflags.GFlagsUtil;
import com.yugabyte.yw.common.gflags.GFlagsValidation;
import com.yugabyte.yw.common.operator.annotations.BlockOperatorResource;
import com.yugabyte.yw.common.operator.annotations.OperatorResourceTypes;
import com.yugabyte.yw.common.rbac.PermissionInfo.Action;
import com.yugabyte.yw.common.rbac.PermissionInfo.ResourceType;
import com.yugabyte.yw.common.rbac.RoleBindingUtil;
import com.yugabyte.yw.controllers.handlers.UniverseCRUDHandler;
import com.yugabyte.yw.controllers.handlers.UniverseInfoHandler;
import com.yugabyte.yw.forms.DiskIncreaseFormData;
import com.yugabyte.yw.forms.ImportUniverseTaskParams;
import com.yugabyte.yw.forms.PlatformResults;
import com.yugabyte.yw.forms.PlatformResults.YBPTask;
import com.yugabyte.yw.forms.TlsConfigUpdateParams;
import com.yugabyte.yw.forms.UniverseConfigureTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.forms.UniverseResp;
import com.yugabyte.yw.forms.UpgradeParams;
import com.yugabyte.yw.forms.UpgradeTaskParams;
import com.yugabyte.yw.models.Audit;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.extended.UserWithFeatures;
import com.yugabyte.yw.models.helpers.CommonUtils;
import com.yugabyte.yw.rbac.annotations.AuthzPath;
import com.yugabyte.yw.rbac.annotations.PermissionAttribute;
import com.yugabyte.yw.rbac.annotations.RequiredPermissionOnResource;
import com.yugabyte.yw.rbac.annotations.Resource;
import com.yugabyte.yw.rbac.enums.SourceType;
import io.swagger.annotations.Api;
import io.swagger.annotations.ApiImplicitParam;
import io.swagger.annotations.ApiImplicitParams;
import io.swagger.annotations.ApiOperation;
import java.util.Collections;
import java.util.LinkedHashMap;
import java.util.Map;
import java.util.Objects;
import java.util.Optional;
import java.util.Set;
import java.util.UUID;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;
import play.libs.Json;
import play.mvc.Http;
import play.mvc.Result;

@Deprecated
@Api(hidden = true)
public class UniverseUiOnlyController extends AuthenticatedController {
  private static final Logger LOG = LoggerFactory.getLogger(UniverseUiOnlyController.class);

  @Inject private RuntimeConfGetter confGetter;
  @Inject private UniverseCRUDHandler universeCRUDHandler;
  @Inject private UniverseInfoHandler universeInfoHandler;
  @Inject private RoleBindingUtil roleBindingUtil;
  @Inject private GFlagsValidation gFlagsValidation;

  /**
   * @deprecated Use UniverseInfoController.getUniverseResources that returns resources for universe
   *     that is in storage
   */
  @Deprecated
  @AuthzPath
  public Result getUniverseResourcesOld(UUID customerUUID, Http.Request request) {
    Customer customer = Customer.getOrBadRequest(customerUUID);
    UniverseDefinitionTaskParams taskParams =
        bindFormDataToTaskParams(request, UniverseDefinitionTaskParams.class, confGetter);

    auditService()
        .createAuditEntryWithReqBody(
            request,
            Audit.TargetType.Customer,
            customerUUID.toString(),
            Audit.ActionType.GetUniverseResources,
            Json.toJson(taskParams));
    // Keeping the current logic.
    UniverseDefinitionTaskParams.ClusterType clusterType = taskParams.currentClusterType;
    if (clusterType == null) {
      clusterType = UniverseDefinitionTaskParams.ClusterType.PRIMARY;
    }

    return PlatformResults.withData(
        universeInfoHandler.getUniverseResources(customer, taskParams, clusterType, true));
  }

  /**
   * Find universe with name filter.
   *
   * @return List of Universe UUID
   * @deprecated Use universe list with name parameter
   */
  @Deprecated
  @AuthzPath({
    @RequiredPermissionOnResource(
        requiredPermission =
            @PermissionAttribute(resourceType = ResourceType.UNIVERSE, action = Action.READ),
        resourceLocation = @Resource(path = Util.UNIVERSES, sourceType = SourceType.ENDPOINT),
        checkOnlyPermission = true)
  })
  public Result find(UUID customerUUID, String name) {
    UserWithFeatures user = RequestContext.get(TokenAuthenticator.USER);
    // Verify the customer with this universe is present.
    Customer customer = Customer.getOrBadRequest(customerUUID);
    LOG.info("Finding Universe with name {}.", name);
    Optional<Universe> universe = Universe.maybeGetUniverseByName(customer.getId(), name);
    if (universe.isPresent()) {
      Set<UUID> resourceUUIDs =
          roleBindingUtil.getResourceUuids(
              user.getUser().getUuid(), ResourceType.UNIVERSE, Action.READ);
      if (resourceUUIDs.contains(universe.get().getUniverseUUID())) {
        return PlatformResults.withData(
            Collections.singletonList(universe.get().getUniverseUUID()));
      }
    }
    return PlatformResults.withData(Collections.emptyList());
  }

  /**
   * @deprecated - Use UniverseClustersController.createAll that configures and creates all clusters
   *     for a universe in one-shot. API that binds the UniverseDefinitionTaskParams class by
   *     merging the UserIntent with the generated taskParams.
   * @param customerUUID the ID of the customer configuring the Universe.
   * @return UniverseDefinitionTasksParams in a serialized form
   */
  @Deprecated
  @AuthzPath({
    @RequiredPermissionOnResource(
        requiredPermission =
            @PermissionAttribute(resourceType = ResourceType.UNIVERSE, action = Action.READ),
        resourceLocation =
            @Resource(path = Util.UNIVERSE_UUID, sourceType = SourceType.REQUEST_BODY))
  })
  @BlockOperatorResource(resource = OperatorResourceTypes.UNIVERSE)
  public Result configure(UUID customerUUID, Http.Request request) {

    // Verify the customer with this universe is present.
    Customer customer = Customer.getOrBadRequest(customerUUID);

    UniverseConfigureTaskParams taskParams =
        bindConfigureParams(request, UniverseConfigureTaskParams.class, customer, confGetter);

    universeCRUDHandler.configure(customer, taskParams);
    auditService()
        .createAuditEntryWithReqBody(
            request,
            Audit.TargetType.Universe,
            Objects.toString(taskParams.getUniverseUUID(), null),
            Audit.ActionType.Configure);
    Util.convertSingleProviderSpecsToOldSchema(confGetter, taskParams);
    if (RedactingService.isGFlagsSensitiveDataApiRedactionEnabled()) {
      redactStoredSecrets(taskParams);
    }
    return PlatformResults.withData(taskParams, false /* enableGFlagsSensitiveDataApiRedaction */);
  }

  // The response can hold the universe's stored gflags and Kubernetes overrides, such as after a
  // reset of its configuration. An edit replaces masterGFlags, tserverGFlags or specificGFlags with
  // the stored one as a whole when any of its values is REDACTED, and restores each REDACTED
  // override secret from the stored overrides, so only values equal to the stored ones are
  // redacted. The others hold the client's own values, which a redaction would drop.
  private void redactStoredSecrets(UniverseConfigureTaskParams taskParams) {
    Universe universe = PlacementInfoUtil.getUniverseForParams(taskParams);
    if (universe == null || taskParams.clusters == null) {
      return;
    }
    for (Cluster cluster : taskParams.clusters) {
      Cluster storedCluster = cluster.uuid == null ? null : universe.getCluster(cluster.uuid);
      if (cluster.userIntent == null || storedCluster == null || storedCluster.userIntent == null) {
        continue;
      }
      UserIntent stored = storedCluster.userIntent;
      UserIntent userIntent = cluster.userIntent;
      if (userIntent.masterGFlags != null && userIntent.masterGFlags.equals(stored.masterGFlags)) {
        userIntent.masterGFlags =
            RedactingService.redactGFlags(
                userIntent.masterGFlags, stored.ybSoftwareVersion, gFlagsValidation);
      }
      if (userIntent.tserverGFlags != null
          && userIntent.tserverGFlags.equals(stored.tserverGFlags)) {
        userIntent.tserverGFlags =
            RedactingService.redactGFlags(
                userIntent.tserverGFlags, stored.ybSoftwareVersion, gFlagsValidation);
      }
      if (userIntent.specificGFlags != null
          && userIntent.specificGFlags.equals(stored.specificGFlags)) {
        userIntent.specificGFlags =
            GFlagsUtil.redactSensitiveSpecificGFlags(
                userIntent.specificGFlags, gFlagsValidation, stored.ybSoftwareVersion);
      }
      if (userIntent.universeOverrides != null
          && userIntent.universeOverrides.equals(stored.universeOverrides)) {
        userIntent.universeOverrides =
            KubernetesOverridesRedactor.redact(userIntent.universeOverrides);
      }
      if (userIntent.azOverrides != null && stored.azOverrides != null) {
        // An edit restores each AZ's overrides from the stored overrides of the same AZ.
        Map<String, String> azOverrides = new LinkedHashMap<>(userIntent.azOverrides);
        azOverrides.replaceAll(
            (az, overrides) ->
                Objects.equals(overrides, stored.azOverrides.get(az))
                    ? KubernetesOverridesRedactor.redact(overrides)
                    : overrides);
        userIntent.azOverrides = azOverrides;
      }
    }
  }

  @ApiOperation(
      value = "Get available update options list",
      notes = "Returns a list of available update options for current state ",
      nickname = "getUpdateOptions",
      response = Set.class,
      hidden = true)
  @ApiImplicitParams(
      @ApiImplicitParam(
          name = "config_params",
          value = "configure params",
          dataType = "com.yugabyte.yw.forms.UniverseConfigureTaskParams",
          required = true,
          paramType = "body"))
  @AuthzPath({
    @RequiredPermissionOnResource(
        requiredPermission =
            @PermissionAttribute(resourceType = ResourceType.UNIVERSE, action = Action.UPDATE),
        resourceLocation =
            @Resource(path = Util.UNIVERSE_UUID, sourceType = SourceType.REQUEST_BODY))
  })
  @BlockOperatorResource(resource = OperatorResourceTypes.UNIVERSE)
  public Result getUpdateOptions(UUID customerUUID, Http.Request request) {
    // Verify the customer with this universe is present.
    Customer customer = Customer.getOrBadRequest(customerUUID);

    UniverseConfigureTaskParams taskParams =
        bindConfigureParams(request, UniverseConfigureTaskParams.class, customer, confGetter);

    Set<UniverseDefinitionTaskParams.UpdateOptions> options =
        UniverseCRUDHandler.getUpdateOptions(taskParams, taskParams.clusterOperation);
    auditService()
        .createAuditEntryWithReqBody(
            request,
            Audit.TargetType.Universe,
            Objects.toString(taskParams.getUniverseUUID(), null),
            Audit.ActionType.UpdateOptions);
    return PlatformResults.withData(options);
  }

  /**
   * @deprecated - Use UniverseClustersController.createAll that configures and creates all clusters
   *     for a universe in one-shot.
   *     <p>API that queues a task to create a new universe. This does not wait for the creation.
   * @return result of the universe create operation.
   */
  @Deprecated
  @AuthzPath({
    @RequiredPermissionOnResource(
        requiredPermission =
            @PermissionAttribute(resourceType = ResourceType.UNIVERSE, action = Action.CREATE),
        resourceLocation =
            @Resource(path = Util.UNIVERSE_UUID, sourceType = SourceType.REQUEST_BODY))
  })
  public Result create(UUID customerUUID, Http.Request request) {
    // Verify the customer with this universe is present.
    Customer customer = Customer.getOrBadRequest(customerUUID);
    UniverseControllerRequestBinder.rejectFipsDisabledOnFipsYba(request);
    UniverseResp universeResp =
        universeCRUDHandler.createUniverse(
            customer,
            bindFormDataToTaskParams(request, UniverseDefinitionTaskParams.class, confGetter));

    auditService()
        .createAuditEntryWithReqBody(
            request,
            Audit.TargetType.Universe,
            Objects.toString(universeResp.universeUUID, null),
            Audit.ActionType.Create,
            universeResp.taskUUID);
    return PlatformResults.withData(universeResp);
  }

  /**
   * @deprecated - Use UniverseClustersController.updatePrimaryCluster or
   *     UniverseClustersController.updateReadOnlyCluster
   *     <p>API that queues a task to update/edit a universe of a given customer. This does not wait
   *     for the completion.
   * @return result of the universe update operation.
   */
  @Deprecated
  @AuthzPath({
    @RequiredPermissionOnResource(
        requiredPermission =
            @PermissionAttribute(resourceType = ResourceType.UNIVERSE, action = Action.UPDATE),
        resourceLocation = @Resource(path = Util.UNIVERSES, sourceType = SourceType.ENDPOINT))
  })
  @BlockOperatorResource(resource = OperatorResourceTypes.UNIVERSE)
  public Result update(UUID customerUUID, UUID universeUUID, Http.Request request) {
    Customer customer = Customer.getOrBadRequest(customerUUID);
    Universe universe = Universe.getOrBadRequest(universeUUID, customer);
    UniverseDefinitionTaskParams taskParams =
        bindFormDataToTaskParams(request, UniverseDefinitionTaskParams.class, universe, confGetter);
    UUID taskUUID = universeCRUDHandler.update(customer, universe, taskParams);
    auditService()
        .createAuditEntryWithReqBody(
            request,
            Audit.TargetType.Universe,
            universeUUID.toString(),
            Audit.ActionType.Update,
            request.body().asJson(),
            taskUUID,
            Json.toJson(universe.getUniverseDetails()));
    return PlatformResults.withData(UniverseResp.create(universe, taskUUID, confGetter));
  }

  /**
   * API that queues a task to create a read-only cluster in an existing universe.
   *
   * @return result of the cluster create operation.
   */
  @Deprecated
  @AuthzPath({
    @RequiredPermissionOnResource(
        requiredPermission =
            @PermissionAttribute(resourceType = ResourceType.UNIVERSE, action = Action.UPDATE),
        resourceLocation = @Resource(path = Util.UNIVERSES, sourceType = SourceType.ENDPOINT))
  })
  public Result clusterCreate(UUID customerUUID, UUID universeUUID, Http.Request request) {
    Customer customer = Customer.getOrBadRequest(customerUUID);
    Universe universe = Universe.getOrBadRequest(universeUUID, customer);

    UUID taskUUID =
        universeCRUDHandler.createCluster(
            customer,
            universe,
            bindFormDataToTaskParams(
                request, UniverseDefinitionTaskParams.class, universe, confGetter));

    auditService()
        .createAuditEntryWithReqBody(
            request,
            Audit.TargetType.Universe,
            universeUUID.toString(),
            Audit.ActionType.CreateCluster,
            taskUUID);
    return PlatformResults.withData(UniverseResp.create(universe, taskUUID, confGetter));
  }

  /**
   * API that queues a task to delete a read-only cluster in an existing universe.
   *
   * @return result of the cluster delete operation.
   */
  @Deprecated
  @AuthzPath({
    @RequiredPermissionOnResource(
        requiredPermission =
            @PermissionAttribute(resourceType = ResourceType.UNIVERSE, action = Action.UPDATE),
        resourceLocation = @Resource(path = Util.UNIVERSES, sourceType = SourceType.ENDPOINT))
  })
  public Result clusterDelete(
      UUID customerUUID,
      UUID universeUUID,
      UUID clusterUUID,
      Boolean isForceDelete,
      Http.Request request) {
    Customer customer = Customer.getOrBadRequest(customerUUID);
    Universe universe = Universe.getOrBadRequest(universeUUID, customer);
    if (universe.getCluster(clusterUUID) == null) {
      throw new PlatformServiceException(BAD_REQUEST, "Cannot find Cluster: " + clusterUUID);
    }

    UUID taskUUID =
        universeCRUDHandler.clusterDelete(customer, universe, clusterUUID, isForceDelete);

    auditService()
        .createAuditEntry(
            request,
            Audit.TargetType.Universe,
            universeUUID.toString(),
            Audit.ActionType.DeleteCluster,
            taskUUID);
    return PlatformResults.withData(UniverseResp.create(universe, taskUUID, confGetter));
  }

  /**
   * API that queues a task to perform an upgrade and a subsequent rolling restart of a universe.
   *
   * @return result of the universe update operation.
   */
  @Deprecated
  @ApiOperation(
      value = "Upgrade a universe",
      notes = "Queues a task to perform an upgrade and a rolling restart in a universe.",
      nickname = "upgradeUniverse",
      response = YBPTask.class,
      hidden = true)
  @ApiImplicitParams(
      @ApiImplicitParam(
          name = "upgrade_params",
          value = "upgrade params",
          dataType = "com.yugabyte.yw.forms.UpgradeParams",
          required = true,
          paramType = "body"))
  @AuthzPath({
    @RequiredPermissionOnResource(
        requiredPermission =
            @PermissionAttribute(resourceType = ResourceType.UNIVERSE, action = Action.UPDATE),
        resourceLocation = @Resource(path = Util.UNIVERSES, sourceType = SourceType.ENDPOINT))
  })
  @BlockOperatorResource(resource = OperatorResourceTypes.UNIVERSE)
  public Result upgrade(UUID customerUUID, UUID universeUUID, Http.Request request) {
    LOG.info("Upgrade {} for {}.", customerUUID, universeUUID);
    Customer customer = Customer.getOrBadRequest(customerUUID);
    Universe universe = Universe.getOrBadRequest(universeUUID, customer);
    // Use universe when binding so gflags come from YBA metadata, not request payload.
    UpgradeParams taskParams =
        bindFormDataToTaskParams(request, UpgradeParams.class, universe, confGetter);

    UUID taskUUID = universeCRUDHandler.upgrade(customer, universe, taskParams);
    auditService()
        .createAuditEntryWithReqBody(
            request,
            Audit.TargetType.Universe,
            universeUUID.toString(),
            Audit.ActionType.Upgrade,
            taskUUID);
    return new YBPTask(taskUUID, universe.getUniverseUUID()).asResult();
  }

  @ApiOperation(
      value = "Update a universe's disk size",
      nickname = "updateDiskSize",
      response = YBPTask.class)
  @ApiImplicitParams(
      @ApiImplicitParam(
          name = "univ_def",
          value = "univ definition",
          dataType = "com.yugabyte.yw.forms.DiskIncreaseFormData",
          paramType = "body",
          required = true))
  @AuthzPath({
    @RequiredPermissionOnResource(
        requiredPermission =
            @PermissionAttribute(resourceType = ResourceType.UNIVERSE, action = Action.UPDATE),
        resourceLocation = @Resource(path = Util.UNIVERSES, sourceType = SourceType.ENDPOINT))
  })
  @BlockOperatorResource(resource = OperatorResourceTypes.UNIVERSE)
  public Result updateDiskSize(UUID customerUUID, UUID universeUUID, Http.Request request) {
    Customer customer = Customer.getOrBadRequest(customerUUID);
    Universe universe = Universe.getOrBadRequest(universeUUID, customer);
    // Use universe when binding so gflags come from YBA metadata, not request payload.
    UUID taskUUID =
        universeCRUDHandler.updateDiskSize(
            customer,
            universe,
            bindFormDataToTaskParams(request, DiskIncreaseFormData.class, universe, confGetter));
    auditService()
        .createAuditEntryWithReqBody(
            request,
            Audit.TargetType.Universe,
            universeUUID.toString(),
            Audit.ActionType.UpdateDiskSize,
            taskUUID);
    return new YBPTask(taskUUID, universe.getUniverseUUID()).asResult();
  }

  /**
   * Wrapper API that performs either TLS toggle or Cert Rotation based on request parameters
   *
   * @return result of the universe update operation.
   */
  @ApiOperation(value = "Update TLS configuration", response = YBPTask.class, hidden = true)
  @ApiImplicitParams(
      @ApiImplicitParam(
          name = "update_tls_params",
          value = "update_tls_params",
          dataType = "com.yugabyte.yw.forms.TlsConfigUpdateParams",
          required = true,
          paramType = "body"))
  @AuthzPath({
    @RequiredPermissionOnResource(
        requiredPermission =
            @PermissionAttribute(resourceType = ResourceType.UNIVERSE, action = Action.UPDATE),
        resourceLocation = @Resource(path = Util.UNIVERSES, sourceType = SourceType.ENDPOINT))
  })
  @BlockOperatorResource(resource = OperatorResourceTypes.UNIVERSE)
  public Result tlsConfigUpdate(UUID customerUUID, UUID universeUUID, Http.Request request) {
    LOG.info("TLS config update: {} for {}.", customerUUID, universeUUID);
    Customer customer = Customer.getOrBadRequest(customerUUID);
    Universe universe = Universe.getOrBadRequest(universeUUID, customer);
    TlsConfigUpdateParams taskParams =
        UniverseControllerRequestBinder.bindFormDataToUpgradeTaskParams(
            request, TlsConfigUpdateParams.class, universe.getUniverseUUID(), confGetter);

    UUID taskUUID = universeCRUDHandler.tlsConfigUpdate(customer, universe, taskParams);
    auditService()
        .createAuditEntryWithReqBody(
            request,
            Audit.TargetType.Universe,
            universeUUID.toString(),
            Audit.ActionType.TlsConfigUpdate,
            taskUUID);
    return new YBPTask(taskUUID, universe.getUniverseUUID()).asResult();
  }

  @AuthzPath({
    @RequiredPermissionOnResource(
        requiredPermission =
            @PermissionAttribute(resourceType = ResourceType.OTHER, action = Action.CREATE),
        resourceLocation = @Resource(path = Util.CUSTOMERS, sourceType = SourceType.ENDPOINT))
  })
  public Result importUniverse(UUID customerUUID, Http.Request request) {
    Customer customer = Customer.getOrBadRequest(customerUUID);
    try {
      ObjectNode formData = (ObjectNode) request.body().asJson();
      ImportUniverseTaskParams taskParams =
          Json.mapper().treeToValue(formData, ImportUniverseTaskParams.class);
      taskParams.creatingUser = CommonUtils.getUserFromContext();
      taskParams.platformUrl = request.host();
      UUID taskUuid = universeCRUDHandler.importUniverse(customer, taskParams);
      auditService()
          .createAuditEntryWithReqBody(
              request,
              Audit.TargetType.Universe,
              Objects.toString(taskParams.universeUuid, null),
              Audit.ActionType.Import,
              taskUuid);
      return new YBPTask(taskUuid, taskParams.universeUuid).asResult();
    } catch (Exception e) {
      throw new PlatformServiceException(BAD_REQUEST, e.getMessage());
    }
  }

  @AuthzPath({
    @RequiredPermissionOnResource(
        requiredPermission =
            @PermissionAttribute(resourceType = ResourceType.UNIVERSE, action = Action.UPDATE),
        resourceLocation = @Resource(path = Util.UNIVERSES, sourceType = SourceType.ENDPOINT))
  })
  public Result migrateUniverse(UUID customerUUID, UUID universeUuid, Http.Request request) {
    // Verify the customer with this universe is present.
    Customer customer = Customer.getOrBadRequest(customerUUID);
    Universe universe = Universe.getOrBadRequest(universeUuid);
    try {
      UpgradeTaskParams taskParams =
          UniverseControllerRequestBinder.bindFormDataToUpgradeTaskParams(
              request, UpgradeTaskParams.class, universe.getUniverseUUID(), confGetter);
      UniverseResp universeResp = universeCRUDHandler.migrateUniverse(customer, taskParams);
      auditService()
          .createAuditEntryWithReqBody(
              request,
              Audit.TargetType.Universe,
              Objects.toString(universeResp.universeUUID, null),
              Audit.ActionType.Update,
              universeResp.taskUUID);
      return PlatformResults.withData(universeResp);
    } catch (Exception e) {
      throw new PlatformServiceException(BAD_REQUEST, e.getMessage());
    }
  }
}
