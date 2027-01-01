// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.controllers;

import com.google.inject.Inject;
import com.yugabyte.yw.commissioner.Commissioner;
import com.yugabyte.yw.commissioner.tasks.RegisterUniverseWithPACollector;
import com.yugabyte.yw.commissioner.tasks.UnregisterUniverseFromPACollector;
import com.yugabyte.yw.commissioner.tasks.upgrade.KubernetesRegisterUniverseWithPACollector;
import com.yugabyte.yw.commissioner.tasks.upgrade.KubernetesUnregisterUniverseFromPACollector;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.aeon.AeonIntegrationService;
import com.yugabyte.yw.common.aeon.AeonMetricsExport;
import com.yugabyte.yw.common.pa.PaRegistrationMode;
import com.yugabyte.yw.common.pa.PerfAdvisorEndpointService;
import com.yugabyte.yw.common.pa.PerfAdvisorService;
import com.yugabyte.yw.common.rbac.PermissionInfo.Action;
import com.yugabyte.yw.common.rbac.PermissionInfo.ResourceType;
import com.yugabyte.yw.forms.PACollectorExt;
import com.yugabyte.yw.forms.PaRegistrationStatusResponse;
import com.yugabyte.yw.forms.PlatformResults;
import com.yugabyte.yw.forms.PlatformResults.YBPSuccess;
import com.yugabyte.yw.forms.PlatformResults.YBPTask;
import com.yugabyte.yw.forms.paging.PaUniversePagedApiQuery;
import com.yugabyte.yw.forms.paging.PaUniversePagedApiResponse;
import com.yugabyte.yw.models.AeonIntegration;
import com.yugabyte.yw.models.Audit;
import com.yugabyte.yw.models.Audit.ActionType;
import com.yugabyte.yw.models.Audit.TargetType;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.CustomerTask;
import com.yugabyte.yw.models.PACollector;
import com.yugabyte.yw.models.PerfAdvisorEndpoint;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.common.YbaApi;
import com.yugabyte.yw.models.filters.PACollectorFilter;
import com.yugabyte.yw.models.helpers.CommonUtils;
import com.yugabyte.yw.models.helpers.TaskType;
import com.yugabyte.yw.rbac.annotations.AuthzPath;
import com.yugabyte.yw.rbac.annotations.PermissionAttribute;
import com.yugabyte.yw.rbac.annotations.RequiredPermissionOnResource;
import com.yugabyte.yw.rbac.annotations.Resource;
import com.yugabyte.yw.rbac.enums.SourceType;
import io.swagger.annotations.*;
import java.util.Arrays;
import java.util.List;
import java.util.Optional;
import java.util.UUID;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.collections4.CollectionUtils;
import org.apache.commons.lang3.StringUtils;
import play.mvc.Http;
import play.mvc.Result;

@Api(
    value = "PA Collector",
    authorizations = @Authorization(AbstractPlatformController.API_KEY_AUTH))
@Slf4j
public class PACollectorController extends AuthenticatedController {

  @Inject private PerfAdvisorService perfAdvisorService;
  @Inject private PerfAdvisorEndpointService perfAdvisorEndpointService;
  @Inject private AeonIntegrationService aeonIntegrationService;
  @Inject private AeonMetricsExport aeonMetricsExport;
  @Inject private Commissioner commissioner;

  @ApiOperation(
      notes = "YbaApi Internal.",
      value = "Get PA Collector",
      response = PACollectorExt.class)
  @YbaApi(visibility = YbaApi.YbaApiVisibility.INTERNAL, sinceYBAVersion = "2.29.0.0")
  @AuthzPath({
    @RequiredPermissionOnResource(
        requiredPermission =
            @PermissionAttribute(resourceType = ResourceType.OTHER, action = Action.READ),
        resourceLocation = @Resource(path = Util.CUSTOMERS, sourceType = SourceType.ENDPOINT))
  })
  public Result getPACollector(UUID customerUUID, UUID collectorUUID) {
    Customer.getOrBadRequest(customerUUID);
    PACollector collector = perfAdvisorService.getOrBadRequest(customerUUID, collectorUUID);
    return PlatformResults.withData(enrich(collector));
  }

  @ApiOperation(
      notes = "YbaApi Internal.",
      value = "List All PA Collectors",
      response = PACollectorExt.class,
      responseContainer = "List",
      nickname = "listAllPACollectors")
  @YbaApi(visibility = YbaApi.YbaApiVisibility.INTERNAL, sinceYBAVersion = "2.29.0.0")
  @AuthzPath({
    @RequiredPermissionOnResource(
        requiredPermission =
            @PermissionAttribute(resourceType = ResourceType.OTHER, action = Action.READ),
        resourceLocation = @Resource(path = Util.CUSTOMERS, sourceType = SourceType.ENDPOINT))
  })
  public Result listPACollectors(UUID customerUUID) {
    Customer.getOrBadRequest(customerUUID);
    PACollectorFilter filter = PACollectorFilter.builder().customerUuid(customerUUID).build();
    List<PACollector> collectors = perfAdvisorService.list(filter);
    List<PACollectorExt> collectorExtList = collectors.stream().map(this::enrich).toList();
    return PlatformResults.withData(collectorExtList);
  }

  @ApiOperation(
      notes = "YbaApi Internal.",
      value = "Create PA Collector",
      response = PACollector.class,
      nickname = "createPACollector")
  @ApiImplicitParams(
      @ApiImplicitParam(
          name = "collectorData",
          dataType = "com.yugabyte.yw.models.PACollector",
          required = true,
          paramType = "body"))
  @YbaApi(visibility = YbaApi.YbaApiVisibility.INTERNAL, sinceYBAVersion = "2.29.0.0")
  @AuthzPath({
    @RequiredPermissionOnResource(
        requiredPermission =
            @PermissionAttribute(resourceType = ResourceType.OTHER, action = Action.CREATE),
        resourceLocation = @Resource(path = Util.CUSTOMERS, sourceType = SourceType.ENDPOINT))
  })
  public Result createPACollector(UUID customerUUID, Http.Request request) {
    Customer.getOrBadRequest(customerUUID);
    PACollector collector = parseJson(request, PACollector.class);
    if (collector.getUuid() != null) {
      throw new PlatformServiceException(BAD_REQUEST, "Can't create collector with uuid set");
    }
    if (collector.isEmbedded()) {
      throw new PlatformServiceException(
          BAD_REQUEST, "Can't create embedded collector via API - it is managed by YBA");
    }
    collector.setCustomerUUID(customerUUID);
    collector = perfAdvisorService.save(collector, false);
    auditService()
        .createAuditEntryWithReqBody(
            request,
            TargetType.PACollector,
            customerUUID.toString(),
            ActionType.CreatePACollectorConfig);
    return PlatformResults.withData(collector);
  }

  @ApiOperation(
      notes = "YbaApi Internal.",
      value = "Edit PA Collector",
      response = PACollector.class,
      nickname = "editPACollector")
  @ApiImplicitParams(
      @ApiImplicitParam(
          name = "collectorData",
          dataType = "com.yugabyte.yw.models.PACollector",
          required = true,
          paramType = "body"))
  @YbaApi(visibility = YbaApi.YbaApiVisibility.INTERNAL, sinceYBAVersion = "2.23.0.0")
  @AuthzPath({
    @RequiredPermissionOnResource(
        requiredPermission =
            @PermissionAttribute(resourceType = ResourceType.OTHER, action = Action.UPDATE),
        resourceLocation = @Resource(path = Util.CUSTOMERS, sourceType = SourceType.ENDPOINT))
  })
  public Result editPACollector(
      UUID customerUUID, UUID paUUID, boolean force, Http.Request request) {
    Customer.getOrBadRequest(customerUUID);
    PACollector collector = parseJson(request, PACollector.class);
    if (collector.getUuid() == null) {
      throw new PlatformServiceException(BAD_REQUEST, "Can't edit collector without uuid");
    }
    if (!collector.getUuid().equals(paUUID)) {
      throw new PlatformServiceException(BAD_REQUEST, "Platform uuids do not match");
    }
    collector.setCustomerUUID(customerUUID);
    PACollector currentPlatform = perfAdvisorService.getOrBadRequest(customerUUID, paUUID);
    if (currentPlatform.isEmbedded()) {
      throw new PlatformServiceException(
          BAD_REQUEST, "Can't edit embedded collector via API - it is managed by YBA");
    }
    if (collector.isEmbedded()) {
      throw new PlatformServiceException(
          BAD_REQUEST, "Can't set embedded flag via API - it is managed by YBA");
    }
    collector = CommonUtils.unmaskObject(currentPlatform, collector);
    collector = perfAdvisorService.save(collector, force);
    auditService()
        .createAuditEntryWithReqBody(
            request,
            Audit.TargetType.PACollector,
            customerUUID.toString(),
            ActionType.EditPACollectorConfig);
    return PlatformResults.withData(collector);
  }

  @ApiOperation(notes = "YbaApi Internal.", value = "Delete PA Collector", response = Boolean.class)
  @YbaApi(visibility = YbaApi.YbaApiVisibility.INTERNAL, sinceYBAVersion = "2.23.0.0")
  @AuthzPath({
    @RequiredPermissionOnResource(
        requiredPermission =
            @PermissionAttribute(resourceType = ResourceType.OTHER, action = Action.DELETE),
        resourceLocation = @Resource(path = Util.CUSTOMERS, sourceType = SourceType.ENDPOINT))
  })
  public Result deletePACollector(
      UUID customerUUID, UUID collectorUUID, boolean force, Http.Request request) {
    Customer.getOrBadRequest(customerUUID);
    PACollector collector = perfAdvisorService.getOrBadRequest(customerUUID, collectorUUID);
    if (collector.isEmbedded()) {
      // The embedded collector is fully owned by PACollectorSync - deleting it
      // via the API would just leave it half-configured until the next initializer tick
      // recreates it. Force users to disable it via runtime config (yb.pa.url) instead.
      throw new PlatformServiceException(
          BAD_REQUEST, "Can't delete embedded collector via API - it is managed by YBA");
    }

    perfAdvisorService.delete(customerUUID, collectorUUID, force);
    auditService()
        .createAuditEntryWithReqBody(
            request,
            Audit.TargetType.PACollector,
            collectorUUID.toString(),
            ActionType.DeletePACollectorConfig);
    return YBPSuccess.empty();
  }

  @ApiOperation(
      notes = "YbaApi Internal.",
      value = "Check if universe is registered with PA Collector",
      response = PaRegistrationStatusResponse.class)
  @YbaApi(visibility = YbaApi.YbaApiVisibility.INTERNAL, sinceYBAVersion = "2.23.0.0")
  @AuthzPath({
    @RequiredPermissionOnResource(
        requiredPermission =
            @PermissionAttribute(resourceType = ResourceType.UNIVERSE, action = Action.READ),
        resourceLocation = @Resource(path = Util.UNIVERSES, sourceType = SourceType.ENDPOINT))
  })
  public Result checkRegistered(UUID customerUUID, UUID universeUUID) {
    Customer.getOrBadRequest(customerUUID);
    Universe universe = Universe.getOrBadRequest(universeUUID);

    UUID paCollectorUuid = universe.getUniverseDetails().getPaCollectorUuid();
    if (paCollectorUuid == null) {
      throw new PlatformServiceException(NOT_FOUND, "Universe is not registered with PA Collector");
    }

    PACollector collector = perfAdvisorService.getOrBadRequest(customerUUID, paCollectorUuid);

    var metadata = perfAdvisorService.getUniverseMetadata(collector, universe);
    if (metadata == null) {
      throw new PlatformServiceException(NOT_FOUND, "Universe is not registered with PA Collector");
    }

    PaRegistrationMode mode = PaRegistrationMode.of(metadata);
    // The collector reports its own export config ids, which are the uuids of Perf Advisor
    // Endpoints or Aeon integrations by construction. Resolved to a local record so callers see
    // which kind it is, and a name rather than a bare uuid.
    UUID destinationUuid =
        CollectionUtils.isEmpty(metadata.getExportConfigIds())
            ? null
            : metadata.getExportConfigIds().get(0);
    PaRegistrationStatusResponse response = new PaRegistrationStatusResponse();
    // OFF reports success=false: there is no collection to disable.
    response.setSuccess(mode.collects());
    response.setAdvancedObservability(metadata.isMetricsExportToPrometheusEnabled());
    response.setMode(mode);
    if (destinationUuid != null) {
      Optional<AeonIntegration> integration = AeonIntegration.get(customerUUID, destinationUuid);
      if (integration.isPresent()) {
        response.setAeonIntegrationUuid(destinationUuid);
        response.setAeonIntegrationName(integration.get().getName());
      } else {
        response.setPaEndpointUuid(destinationUuid);
        response.setPaEndpointName(
            Optional.ofNullable(perfAdvisorEndpointService.get(customerUUID, destinationUuid))
                .map(PerfAdvisorEndpoint::getName)
                .orElse(null));
      }
    }
    return PlatformResults.withData(response);
  }

  @ApiOperation(
      notes = "YbaApi Internal.",
      value = "Register universe with PA Collector",
      response = YBPTask.class)
  @YbaApi(visibility = YbaApi.YbaApiVisibility.INTERNAL, sinceYBAVersion = "2.23.0.0")
  @AuthzPath({
    @RequiredPermissionOnResource(
        requiredPermission =
            @PermissionAttribute(resourceType = ResourceType.UNIVERSE, action = Action.UPDATE),
        resourceLocation = @Resource(path = Util.UNIVERSES, sourceType = SourceType.ENDPOINT))
  })
  public Result registerUniverse(
      UUID customerUUID,
      UUID universeUUID,
      UUID collectorUUID,
      Boolean advancedObservability,
      String mode,
      UUID paEndpointUUID,
      UUID aeonIntegrationUUID,
      Http.Request request) {
    Customer customer = Customer.getOrBadRequest(customerUUID);
    PACollector collector = perfAdvisorService.getOrBadRequest(customerUUID, collectorUUID);
    Universe universe = Universe.getOrBadRequest(universeUUID);

    PaRegistrationMode targetRegistrationMode =
        resolveRegistrationMode(mode, advancedObservability, paEndpointUUID, aeonIntegrationUUID);
    if (targetRegistrationMode.requiresExportConfig()) {
      // Gated here rather than inside the task: connected mode is off by default, and a task that
      // can only fail is a worse answer than a rejected request. Resolving the destination now
      // also turns an unknown uuid into a bad request instead of a failed subtask.
      perfAdvisorEndpointService.checkEnabled(customerUUID);
      if (aeonIntegrationUUID != null) {
        aeonIntegrationService.getForRegistration(customerUUID, aeonIntegrationUUID);
      } else {
        perfAdvisorEndpointService.getOrBadRequest(customerUUID, paEndpointUUID);
      }
    }

    PaRegistrationMode currentRegistrationMode = currentRegistrationMode(universe, collector);
    PerfAdvisorService.PaMemoryMode currentMode =
        currentRegistrationMode == null
            ? PerfAdvisorService.PaMemoryMode.NONE
            : PerfAdvisorService.toMemoryMode(currentRegistrationMode);
    PerfAdvisorService.PaMemoryMode targetMode =
        PerfAdvisorService.toMemoryMode(targetRegistrationMode);
    perfAdvisorService.validatePerfAdvisorMemory(
        universe,
        currentMode,
        targetMode,
        "Cannot register universe with Performance Advisor Collector");

    UUID taskUUID;
    // A K8s pod's collector config changes only with the pod, so a registration that changes the
    // Aeon pipeline rolls the pods.
    if (Util.isKubernetesBasedUniverse(universe)
        && aeonMetricsExport.registrationChangesPipeline(
            universe, targetRegistrationMode, aeonIntegrationUUID)) {
      KubernetesRegisterUniverseWithPACollector.Params params =
          new KubernetesRegisterUniverseWithPACollector.Params();
      params.setUniverseUUID(universeUUID);
      params.expectedUniverseVersion = universe.getVersion();
      params.customerUuid = customerUUID;
      params.paCollectorUuid = collectorUUID;
      params.mode = targetRegistrationMode;
      params.paEndpointUuid = paEndpointUUID;
      params.aeonIntegrationUuid = aeonIntegrationUUID;
      taskUUID = commissioner.submit(TaskType.KubernetesRegisterUniverseWithPACollector, params);
    } else {
      RegisterUniverseWithPACollector.Params params = new RegisterUniverseWithPACollector.Params();
      params.setUniverseUUID(universeUUID);
      params.customerUuid = customerUUID;
      params.paCollectorUuid = collectorUUID;
      params.mode = targetRegistrationMode;
      params.paEndpointUuid = paEndpointUUID;
      params.aeonIntegrationUuid = aeonIntegrationUUID;
      taskUUID = commissioner.submit(TaskType.RegisterUniverseWithPACollector, params);
    }
    CustomerTask.create(
        customer,
        universeUUID,
        taskUUID,
        CustomerTask.TargetType.Universe,
        CustomerTask.TaskType.RegisterWithPACollector,
        universe.getName(),
        registrationTaskDescription(currentRegistrationMode, targetRegistrationMode));
    auditService()
        .createAuditEntryWithReqBody(
            request,
            Audit.TargetType.Universe,
            universeUUID.toString(),
            Audit.ActionType.PACollectorRegister);
    return new YBPTask(taskUUID, universeUUID).asResult();
  }

  @ApiOperation(
      notes = "YbaApi Internal.",
      value = "Unregister universe from PA Collector",
      response = YBPTask.class)
  @YbaApi(visibility = YbaApi.YbaApiVisibility.INTERNAL, sinceYBAVersion = "2.23.0.0")
  @AuthzPath({
    @RequiredPermissionOnResource(
        requiredPermission =
            @PermissionAttribute(resourceType = ResourceType.UNIVERSE, action = Action.UPDATE),
        resourceLocation = @Resource(path = Util.UNIVERSES, sourceType = SourceType.ENDPOINT))
  })
  public Result unregisterUniverse(UUID customerUUID, UUID universeUUID, Http.Request request) {
    Customer customer = Customer.getOrBadRequest(customerUUID);
    Universe universe = Universe.getOrBadRequest(universeUUID);

    UUID paCollectorUuid = universe.getUniverseDetails().getPaCollectorUuid();
    if (paCollectorUuid == null) {
      return YBPSuccess.empty();
    }

    PACollector collector = perfAdvisorService.getOrBadRequest(customerUUID, paCollectorUuid);
    if (isCollectionOff(universe, collector)) {
      // Nothing to disable, so no task; the request itself is still audited.
      auditService()
          .createAuditEntryWithReqBody(
              request,
              Audit.TargetType.Universe,
              universeUUID.toString(),
              Audit.ActionType.PACollectorUnregister);
      return YBPSuccess.empty();
    }

    UUID taskUUID;
    if (Util.isKubernetesBasedUniverse(universe) && aeonMetricsExport.isOn(universe)) {
      KubernetesUnregisterUniverseFromPACollector.Params params =
          new KubernetesUnregisterUniverseFromPACollector.Params();
      params.setUniverseUUID(universeUUID);
      params.expectedUniverseVersion = universe.getVersion();
      params.customerUuid = customerUUID;
      params.paCollectorUuid = paCollectorUuid;
      taskUUID = commissioner.submit(TaskType.KubernetesUnregisterUniverseFromPACollector, params);
    } else {
      UnregisterUniverseFromPACollector.Params params =
          new UnregisterUniverseFromPACollector.Params();
      params.setUniverseUUID(universeUUID);
      params.customerUuid = customerUUID;
      params.paCollectorUuid = paCollectorUuid;
      taskUUID = commissioner.submit(TaskType.UnregisterUniverseFromPACollector, params);
    }
    CustomerTask.create(
        customer,
        universeUUID,
        taskUUID,
        CustomerTask.TargetType.Universe,
        CustomerTask.TaskType.UnregisterFromPACollector,
        universe.getName(),
        "Disable PA Collector For");
    auditService()
        .createAuditEntryWithReqBody(
            request,
            Audit.TargetType.Universe,
            universeUUID.toString(),
            Audit.ActionType.PACollectorUnregister);
    return new YBPTask(taskUUID, universeUUID).asResult();
  }

  @ApiOperation(
      notes = "YbaApi Internal.",
      value = "List universes registered with PA Collector (paginated)",
      response = PaUniversePagedApiResponse.class,
      nickname = "pageRegisteredUniverses")
  @ApiImplicitParams(
      @ApiImplicitParam(
          name = "PagePaUniverseRequest",
          paramType = "body",
          dataType = "com.yugabyte.yw.forms.paging.PaUniversePagedApiQuery",
          required = true))
  @YbaApi(visibility = YbaApi.YbaApiVisibility.INTERNAL, sinceYBAVersion = "2.29.0.0")
  @AuthzPath({
    @RequiredPermissionOnResource(
        requiredPermission =
            @PermissionAttribute(resourceType = ResourceType.OTHER, action = Action.READ),
        resourceLocation = @Resource(path = Util.CUSTOMERS, sourceType = SourceType.ENDPOINT))
  })
  public Result pageRegisteredUniverses(
      UUID customerUUID, UUID collectorUUID, Http.Request request) {
    Customer.getOrBadRequest(customerUUID);
    PACollector collector = perfAdvisorService.getOrBadRequest(customerUUID, collectorUUID);
    PaUniversePagedApiQuery apiQuery = parseJsonAndValidate(request, PaUniversePagedApiQuery.class);
    PaUniversePagedApiResponse response =
        perfAdvisorService.pagedListRegisteredUniverses(collector, apiQuery);
    return PlatformResults.withData(response);
  }

  private PACollectorExt enrich(PACollector collector) {
    PACollectorExt collectorExt = new PACollectorExt();
    collectorExt.setPaCollector(CommonUtils.maskObject(collector));
    collectorExt.setInUseStatus(perfAdvisorService.getInUseStatus(collector));
    return collectorExt;
  }

  /** Null when the universe isn't registered with the collector. */
  private PaRegistrationMode currentRegistrationMode(Universe universe, PACollector collector) {
    if (universe.getUniverseDetails().getPaCollectorUuid() == null) {
      return null;
    }
    var metadata = perfAdvisorService.getUniverseMetadata(collector, universe);
    // Marked as registered locally but the collector has no record: treat as not registered.
    return metadata == null ? null : PaRegistrationMode.of(metadata);
  }

  /**
   * Whether the universe is registered with collection OFF, which checkRegistered already reports
   * as not registered: there is nothing to disable. A collector that can't be asked falls through
   * to the task, which copes with that.
   */
  private boolean isCollectionOff(Universe universe, PACollector collector) {
    try {
      return currentRegistrationMode(universe, collector) == PaRegistrationMode.OFF;
    } catch (Exception e) {
      log.warn("Could not read the PA registration of universe {}", universe.getUniverseUUID(), e);
      return false;
    }
  }

  /**
   * The mode query parameter supersedes {@code advancedObservability}, which predates connected
   * mode and stays accepted so existing callers keep working.
   */
  private PaRegistrationMode resolveRegistrationMode(
      String mode, Boolean advancedObservability, UUID paEndpointUUID, UUID aeonIntegrationUUID) {
    PaRegistrationMode registrationMode;
    if (StringUtils.isEmpty(mode)) {
      registrationMode = PaRegistrationMode.of(Boolean.TRUE.equals(advancedObservability));
    } else {
      // OFF is YBA's own registration for PA metrics, not a mode a user asks for: a universe
      // registered OFF looks automatic, and is deleted when PA metrics are turned off.
      List<PaRegistrationMode> requestable =
          Arrays.stream(PaRegistrationMode.values()).filter(PaRegistrationMode::collects).toList();
      registrationMode =
          requestable.stream()
              .filter(m -> m.name().equalsIgnoreCase(mode))
              .findFirst()
              .orElseThrow(
                  () ->
                      new PlatformServiceException(
                          BAD_REQUEST,
                          "Unknown registration mode '"
                              + mode
                              + "'. Expected one of "
                              + requestable));
    }
    // PA rejects an ONLINE universe with no destination too, but failing here keeps the user out
    // of a task that can only fail.
    boolean hasDestination = paEndpointUUID != null || aeonIntegrationUUID != null;
    if (paEndpointUUID != null && aeonIntegrationUUID != null) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          "A universe sends its data to a Perf Advisor Endpoint or an Aeon integration, not both");
    }
    if (registrationMode.requiresExportConfig() && !hasDestination) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          "A Perf Advisor Endpoint or an Aeon integration is required to register a universe in"
              + " ONLINE mode");
    }
    if (!registrationMode.requiresExportConfig() && hasDestination) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          "A Perf Advisor Endpoint or an Aeon integration only applies to ONLINE mode, not "
              + registrationMode);
    }
    return registrationMode;
  }

  private static String registrationTaskDescription(
      PaRegistrationMode current, PaRegistrationMode mode) {
    if ((current == null || !current.collects()) && mode.collects()) {
      return "Enable PA Collector For";
    }
    return switch (mode) {
      case ADVANCED -> "Enable Advanced Observability For";
      case BASIC -> "Disable Advanced Observability For";
      case ONLINE -> "Enable Connected Perf Advisor Collection For";
      case OFF -> "Disable PA Collector For";
    };
  }
}
