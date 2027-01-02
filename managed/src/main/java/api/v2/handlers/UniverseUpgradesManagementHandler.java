// Copyright (c) YugabyteDB, Inc.
package api.v2.handlers;

import static play.mvc.Http.Status.BAD_REQUEST;

import api.v2.mappers.UniverseCertsRotateParamsMapper;
import api.v2.mappers.UniverseDefinitionTaskParamsMapper;
import api.v2.mappers.UniverseEditGFlagsMapper;
import api.v2.mappers.UniverseEditKubernetesOverridesParamsMapper;
import api.v2.mappers.UniverseMetricsExportConfigParamsMapper;
import api.v2.mappers.UniverseQueryLogsExportMapper;
import api.v2.mappers.UniverseResizeNodeParamsMapper;
import api.v2.mappers.UniverseRestartParamsMapper;
import api.v2.mappers.UniverseRollbackUpgradeMapper;
import api.v2.mappers.UniverseSoftwareFinalizeMapper;
import api.v2.mappers.UniverseSoftwareFinalizeRespMapper;
import api.v2.mappers.UniverseSoftwareUpgradePrecheckMapper;
import api.v2.mappers.UniverseSoftwareUpgradeStartMapper;
import api.v2.mappers.UniverseSystemdUpgradeMapper;
import api.v2.mappers.UniverseThirdPartySoftwareUpgradeMapper;
import api.v2.mappers.UniverseTlsToggleParamsMapper;
import api.v2.mappers.UniverseUpdateProxyConfigParamsMapper;
import api.v2.mappers.UniverseVMImageUpgradeMapper;
import api.v2.models.ConfigureMetricsExportSpec;
import api.v2.models.ExportTelemetryConfigSpec;
import api.v2.models.UniverseCertRotateSpec;
import api.v2.models.UniverseEditEncryptionInTransit;
import api.v2.models.UniverseEditGFlags;
import api.v2.models.UniverseEditKubernetesOverrides;
import api.v2.models.UniverseQueryLogsExport;
import api.v2.models.UniverseResizeNodes;
import api.v2.models.UniverseRestart;
import api.v2.models.UniverseResumeCanaryUpgrade;
import api.v2.models.UniverseRollbackUpgradeReq;
import api.v2.models.UniverseSoftwareUpgradeFinalize;
import api.v2.models.UniverseSoftwareUpgradeFinalizeInfo;
import api.v2.models.UniverseSoftwareUpgradePrecheckReq;
import api.v2.models.UniverseSoftwareUpgradePrecheckResp;
import api.v2.models.UniverseSoftwareUpgradeStart;
import api.v2.models.UniverseSystemdEnableStart;
import api.v2.models.UniverseThirdPartySoftwareUpgradeStart;
import api.v2.models.UniverseUpdateProxyConfig;
import api.v2.models.UniverseVMImageUpgradeSpec;
import api.v2.models.YBATask;
import api.v2.utils.ApiControllerUtils;
import com.fasterxml.jackson.core.JsonProcessingException;
import com.google.inject.Inject;
import com.google.inject.Singleton;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.audit.AuditService;
import com.yugabyte.yw.common.audit.otel.OtelCollectorUtil;
import com.yugabyte.yw.common.config.CustomerConfKeys;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.export.ExportTelemetryConfigMapper;
import com.yugabyte.yw.common.export.TelemetryConfig;
import com.yugabyte.yw.controllers.handlers.UpgradeUniverseHandler;
import com.yugabyte.yw.forms.CertsRotateParams;
import com.yugabyte.yw.forms.ExportTelemetryConfigParams;
import com.yugabyte.yw.forms.FinalizeUpgradeParams;
import com.yugabyte.yw.forms.GFlagsUpgradeParams;
import com.yugabyte.yw.forms.KubernetesOverridesUpgradeParams;
import com.yugabyte.yw.forms.MetricsExportConfigParams;
import com.yugabyte.yw.forms.ProxyConfigUpdateParams;
import com.yugabyte.yw.forms.QueryLogConfigParams;
import com.yugabyte.yw.forms.ResizeNodeParams;
import com.yugabyte.yw.forms.RestartTaskParams;
import com.yugabyte.yw.forms.RollbackUpgradeParams;
import com.yugabyte.yw.forms.SoftwareUpgradeParams;
import com.yugabyte.yw.forms.SystemdUpgradeParams;
import com.yugabyte.yw.forms.ThirdpartySoftwareUpgradeParams;
import com.yugabyte.yw.forms.TlsToggleParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UpgradeTaskParams;
import com.yugabyte.yw.forms.VMImageUpgradeParams;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.CustomerTask;
import com.yugabyte.yw.models.Release;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.TelemetryProvider;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.extended.FinalizeUpgradeInfoResponse;
import com.yugabyte.yw.models.extended.SoftwareUpgradeInfoRequest;
import com.yugabyte.yw.models.extended.SoftwareUpgradeInfoResponse;
import com.yugabyte.yw.models.helpers.TelemetryProviderService;
import com.yugabyte.yw.models.helpers.exporters.audit.UniverseLogsExporterConfig;
import com.yugabyte.yw.models.helpers.exporters.metrics.UniverseMetricsExporterConfig;
import com.yugabyte.yw.models.helpers.exporters.query.UniverseQueryLogsExporterConfig;
import com.yugabyte.yw.models.helpers.telemetry.ExportType;
import com.yugabyte.yw.models.helpers.telemetry.ProviderType;
import java.time.Duration;
import java.time.Instant;
import java.util.ArrayList;
import java.util.Collections;
import java.util.EnumSet;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.UUID;
import java.util.stream.Collectors;
import lombok.extern.slf4j.Slf4j;
import play.libs.Json;
import play.mvc.Http.Request;

@Singleton
@Slf4j
public class UniverseUpgradesManagementHandler extends ApiControllerUtils {
  // Failed export tasks a disable looks back over. A longer run of failures counts as unknown.
  private static final int MAX_FAILED_EXPORT_TASKS = 20;

  private final UpgradeUniverseHandler v1Handler;
  private final RuntimeConfGetter confGetter;
  private final TelemetryProviderService telemetryProviderService;

  @Inject
  public UniverseUpgradesManagementHandler(
      AuditService auditService,
      UpgradeUniverseHandler v1Handler,
      RuntimeConfGetter confGetter,
      TelemetryProviderService telemetryProviderService) {
    super(auditService);
    this.v1Handler = v1Handler;
    this.confGetter = confGetter;
    this.telemetryProviderService = telemetryProviderService;
  }

  public YBATask editGFlags(
      Request request, UUID cUUID, UUID uniUUID, UniverseEditGFlags editGFlags)
      throws JsonProcessingException {
    log.info("Starting v2 edit GFlags with {}", prettyPrint(editGFlags));

    // get universe from db
    Customer customer = Customer.getOrNotFound(cUUID);
    Universe universe = Universe.getOrBadRequest(uniUUID, customer);
    GFlagsUpgradeParams v1Params;
    if (Util.isKubernetesBasedUniverse(universe)) {
      v1Params =
          UniverseDefinitionTaskParamsMapper.INSTANCE.toKubernetesGFlagsUpgradeParams(
              universe.getUniverseDetails(), request);
    } else {
      v1Params =
          UniverseDefinitionTaskParamsMapper.INSTANCE.toGFlagsUpgradeParams(
              universe.getUniverseDetails(), request);
    }
    // fill in SpecificGFlags from universeGFlags params into v1Params
    UniverseEditGFlagsMapper.INSTANCE.copyToV1GFlagsUpgradeParams(editGFlags, v1Params);
    // invoke v1 upgrade api UpgradeUniverseHandler.upgradeGFlags
    UUID taskUuid = v1Handler.upgradeGFlags(v1Params, customer, universe);
    // construct a v2 Task to return from here
    YBATask YBATask = new YBATask().taskUuid(taskUuid).resourceUuid(universe.getUniverseUUID());

    log.info("Started gflags upgrade task {}", mapper.writeValueAsString(YBATask));
    return YBATask;
  }

  public YBATask startSoftwareUpgrade(
      Request request, UUID cUUID, UUID uniUUID, UniverseSoftwareUpgradeStart upgradeStart)
      throws JsonProcessingException {
    Customer customer = Customer.getOrNotFound(cUUID);
    Universe universe = Universe.getOrBadRequest(uniUUID, customer);

    SoftwareUpgradeParams v1Params =
        UniverseDefinitionTaskParamsMapper.INSTANCE.toSoftwareUpgradeParams(
            universe.getUniverseDetails(), request);

    UniverseSoftwareUpgradeStartMapper.INSTANCE.copyToV1SoftwareUpgradeParams(
        upgradeStart, v1Params);

    UUID taskUuid;
    if (upgradeStart.getAllowRollback()) {
      taskUuid = v1Handler.upgradeDBVersion(v1Params, customer, universe);
    } else {
      taskUuid = v1Handler.upgradeSoftware(v1Params, customer, universe);
    }
    // construct a v2 Task to return from here
    YBATask ybaTask = new YBATask().taskUuid(taskUuid).resourceUuid(universe.getUniverseUUID());

    log.info("Started software upgrade task {}", mapper.writeValueAsString(ybaTask));
    return ybaTask;
  }

  public YBATask finalizeSoftwareUpgrade(
      Request request, UUID cUUID, UUID uniUUID, UniverseSoftwareUpgradeFinalize upgradeStart)
      throws JsonProcessingException {
    Customer customer = Customer.getOrNotFound(cUUID);
    Universe universe = Universe.getOrBadRequest(uniUUID, customer);

    FinalizeUpgradeParams v1Params =
        UniverseDefinitionTaskParamsMapper.INSTANCE.toFinalizeUpgradeParams(
            universe.getUniverseDetails(), request);
    UniverseSoftwareFinalizeMapper.INSTANCE.copyToV1FinalizeUpgradeParams(upgradeStart, v1Params);

    UUID taskUuid = v1Handler.finalizeUpgrade(v1Params, customer, universe);
    // construct a v2 Task to return from here
    YBATask ybaTask = new YBATask().taskUuid(taskUuid).resourceUuid(universe.getUniverseUUID());

    log.info("Started finalize software upgrade task {}", mapper.writeValueAsString(ybaTask));
    return ybaTask;
  }

  public UniverseSoftwareUpgradeFinalizeInfo getSoftwareUpgradeFinalizeInfo(
      UUID cUUID, UUID uniUUID) {
    Customer customer = Customer.getOrNotFound(cUUID);
    Universe.getOrBadRequest(uniUUID, customer);

    FinalizeUpgradeInfoResponse v1Resp = v1Handler.finalizeUpgradeInfo(cUUID, uniUUID);

    return UniverseSoftwareFinalizeRespMapper.INSTANCE.toV2UniverseSoftwareFinalizeInfo(v1Resp);
  }

  public YBATask startThirdPartySoftwareUpgrade(
      Request request,
      UUID cUUID,
      UUID uniUUID,
      UniverseThirdPartySoftwareUpgradeStart upgradeStart)
      throws JsonProcessingException {
    Customer customer = Customer.getOrNotFound(cUUID);
    Universe universe = Universe.getOrBadRequest(uniUUID, customer);

    ThirdpartySoftwareUpgradeParams v1Params =
        UniverseDefinitionTaskParamsMapper.INSTANCE.toThirdpartySoftwareUpgradeParams(
            universe.getUniverseDetails(), request);

    UniverseThirdPartySoftwareUpgradeMapper.INSTANCE.copyToV1ThirdpartySoftwareUpgradeParams(
        upgradeStart, v1Params);

    UUID taskUuid = v1Handler.thirdpartySoftwareUpgrade(v1Params, customer, universe);
    // construct a v2 Task to return from here
    YBATask ybaTask = new YBATask().taskUuid(taskUuid).resourceUuid(universe.getUniverseUUID());

    log.info("Started thirdparty software upgrade task {}", mapper.writeValueAsString(ybaTask));
    return ybaTask;
  }

  public YBATask rollbackSoftwareUpgrade(
      Request request, UUID cUUID, UUID uniUUID, UniverseRollbackUpgradeReq req) throws Exception {
    Customer customer = Customer.getOrNotFound(cUUID);
    Universe universe = Universe.getOrBadRequest(uniUUID, customer);

    RollbackUpgradeParams v1Params =
        UniverseDefinitionTaskParamsMapper.INSTANCE.toRollbackUpgradeParams(
            universe.getUniverseDetails(), request);
    UniverseRollbackUpgradeMapper.INSTANCE.copyToV1RollbackUpgradeParams(req, v1Params);
    UUID taskUuid = v1Handler.rollbackUpgrade(v1Params, customer, universe);
    // construct a v2 Task to return from here
    YBATask ybaTask = new YBATask().taskUuid(taskUuid).resourceUuid(universe.getUniverseUUID());

    log.info("Started software rollback task {}", mapper.writeValueAsString(ybaTask));
    return ybaTask;
  }

  public YBATask resumeCanarySoftwareUpgrade(
      UUID cUUID, UUID uniUUID, UniverseResumeCanaryUpgrade req) {
    Customer customer = Customer.getOrNotFound(cUUID);
    Universe universe = Universe.getOrBadRequest(uniUUID, customer);
    UUID taskUuid = v1Handler.resumeCanarySoftwareUpgrade(cUUID, uniUUID, req.getTaskUuid());
    return new YBATask().taskUuid(taskUuid).resourceUuid(universe.getUniverseUUID());
  }

  public UniverseSoftwareUpgradePrecheckResp precheckSoftwareUpgrade(
      UUID cUUID, UUID uniUUID, UniverseSoftwareUpgradePrecheckReq precheckReq) throws Exception {
    if (confGetter.getGlobalConf(GlobalConfKeys.enableReleasesRedesign)) {
      Release.getByVersionOrBadRequest(precheckReq.getYbSoftwareVersion());
    }
    SoftwareUpgradeInfoRequest v1Params =
        UniverseSoftwareUpgradePrecheckMapper.INSTANCE.toSoftwareUpgradeInfoRequest(precheckReq);
    SoftwareUpgradeInfoResponse v1Resp = v1Handler.softwareUpgradeInfo(cUUID, uniUUID, v1Params);
    return UniverseSoftwareUpgradePrecheckMapper.INSTANCE.toUniverseSoftwareUpgradePrecheckResp(
        v1Resp);
  }

  public YBATask restartUniverse(
      Request request, UUID cUUID, UUID uniUUID, UniverseRestart uniRestart)
      throws JsonProcessingException {
    Customer customer = Customer.getOrNotFound(cUUID);
    Universe universe = Universe.getOrBadRequest(uniUUID, customer);
    UUID taskUuid;
    if (uniRestart == null) {
      uniRestart = new UniverseRestart();
    }
    // Kubernetes services only can do a service level restart.
    if (Util.isKubernetesBasedUniverse(universe)
        || uniRestart.getRestartType().equals(UniverseRestart.RestartTypeEnum.SERVICE)) {
      log.debug("performing universe restart (service only)");
      RestartTaskParams v1Params =
          UniverseDefinitionTaskParamsMapper.INSTANCE.toRestartTaskParams(
              universe.getUniverseDetails(), request);
      UniverseRestartParamsMapper.INSTANCE.copyToV1RestartTaskParams(uniRestart, v1Params);
      taskUuid = v1Handler.restartUniverse(v1Params, customer, universe);
    } else if (uniRestart.getRestartType().equals(UniverseRestart.RestartTypeEnum.OS)) {
      // Soft reboot can use the v1 handler still
      log.debug("performing universe reboot (SOFT)");
      UpgradeTaskParams v1Params =
          UniverseDefinitionTaskParamsMapper.INSTANCE.toUpgradeTaskParams(
              universe.getUniverseDetails(), request);
      UniverseRestartParamsMapper.INSTANCE.copyToV1UpgradeTaskParams(uniRestart, v1Params);
      taskUuid = v1Handler.rebootUniverse(v1Params, customer, universe);
    } else {
      log.debug("performing universe reboot (HARD)");
      throw new UnsupportedOperationException("HARD reboots are not supported in v2");
    }
    YBATask ybaTask = new YBATask().taskUuid(taskUuid).resourceUuid(universe.getUniverseUUID());
    log.info("Started universe restart task {}", mapper.writeValueAsString(ybaTask));
    return ybaTask;
  }

  public YBATask systemdEnable(
      Request request, UUID cUUID, UUID uniUUID, UniverseSystemdEnableStart systemd)
      throws JsonProcessingException {
    Customer customer = Customer.getOrNotFound(cUUID);
    Universe universe = Universe.getOrBadRequest(uniUUID, customer);

    if (universe.getUniverseDetails().getPrimaryCluster().userIntent.useSystemd) {
      throw new PlatformServiceException(BAD_REQUEST, "universe already using systemd services");
    }

    SystemdUpgradeParams v1Params =
        UniverseDefinitionTaskParamsMapper.INSTANCE.toSystemdUpgradeParams(
            universe.getUniverseDetails(), request);
    UniverseSystemdUpgradeMapper.INSTANCE.copToV1SystemdUpgradeParams(systemd, v1Params);

    UUID taskUUID = v1Handler.upgradeSystemd(v1Params, customer, universe);
    YBATask ybaTask = new YBATask().taskUuid(taskUUID).resourceUuid(uniUUID);
    log.info("Started systemd enable task {}", mapper.writeValueAsString(ybaTask));
    return ybaTask;
  }

  public YBATask tlsToggle(
      Request request, UUID cUUID, UUID uniUUID, UniverseEditEncryptionInTransit spec)
      throws JsonProcessingException {

    Customer customer = Customer.getOrNotFound(cUUID);
    Universe universe = Universe.getOrBadRequest(uniUUID, customer);

    TlsToggleParams v1Params =
        UniverseDefinitionTaskParamsMapper.INSTANCE.toTlsToggleParams(
            universe.getUniverseDetails(), request);
    UniverseTlsToggleParamsMapper.INSTANCE.copyToV1TlsToggleParams(spec, v1Params);

    UUID taskUUID = v1Handler.toggleTls(v1Params, customer, universe);
    YBATask ybaTask = new YBATask().taskUuid(taskUUID).resourceUuid(uniUUID);
    log.info("Started tls toggle task {}", mapper.writeValueAsString(ybaTask));
    return ybaTask;
  }

  public YBATask certRotate(Request request, UUID cUUID, UUID uniUUID, UniverseCertRotateSpec spec)
      throws JsonProcessingException {

    Customer customer = Customer.getOrNotFound(cUUID);
    Universe universe = Universe.getOrBadRequest(uniUUID, customer);

    CertsRotateParams v1Params =
        UniverseDefinitionTaskParamsMapper.INSTANCE.toCertsRotateParams(
            universe.getUniverseDetails(), request);
    v1Params = UniverseCertsRotateParamsMapper.INSTANCE.copyToV1CertsRotateParams(spec, v1Params);

    UUID taskUUID = v1Handler.rotateCerts(v1Params, customer, universe);
    YBATask ybaTask = new YBATask().taskUuid(taskUUID).resourceUuid(uniUUID);
    log.info("Started cert rotate task {}", mapper.writeValueAsString(ybaTask));
    return ybaTask;
  }

  public YBATask editKubernetesOverrides(
      Request request, UUID cUUID, UUID uniUUID, UniverseEditKubernetesOverrides spec)
      throws JsonProcessingException {
    Customer customer = Customer.getOrNotFound(cUUID);
    Universe universe = Universe.getOrBadRequest(uniUUID, customer);

    KubernetesOverridesUpgradeParams v1Params =
        UniverseDefinitionTaskParamsMapper.INSTANCE.toKubernetesOverridesUpgradeParams(
            universe.getUniverseDetails(), request);
    v1Params =
        UniverseEditKubernetesOverridesParamsMapper.INSTANCE.copyToV1KubernetesOverridesParams(
            spec, v1Params);

    UUID taskUUID = v1Handler.upgradeKubernetesOverrides(v1Params, customer, universe);
    YBATask ybaTask = new YBATask().taskUuid(taskUUID).resourceUuid(uniUUID);
    log.info("Started kubernetes overrides upgrade task {}", mapper.writeValueAsString(ybaTask));
    return ybaTask;
  }

  public YBATask configureQueryLogging(
      Request request, UUID cUUID, UUID uniUUID, UniverseQueryLogsExport req) throws Exception {
    Customer customer = Customer.getOrNotFound(cUUID);
    Universe universe = Universe.getOrBadRequest(uniUUID, customer);
    log.info("Configure query log for universe with v2 spec: {}", prettyPrint(req));

    QueryLogConfigParams v1Params =
        UniverseDefinitionTaskParamsMapper.INSTANCE.toQueryLogConfigParams(
            universe.getUniverseDetails(), request);
    v1Params = UniverseQueryLogsExportMapper.INSTANCE.copyToV1QueryLogConfigParams(req, v1Params);

    UUID taskUUID = v1Handler.modifyQueryLoggingConfig(v1Params, customer, universe);
    YBATask ybaTask = new YBATask().taskUuid(taskUUID).resourceUuid(uniUUID);
    log.info("Started query log configuration task {}", mapper.writeValueAsString(ybaTask));

    return ybaTask;
  }

  public YBATask configureMetricsExport(
      Request request, UUID cUUID, UUID uniUUID, ConfigureMetricsExportSpec req) throws Exception {
    telemetryProviderService.throwExceptionIfMetricsExportRuntimeFlagDisabled();
    Customer customer = Customer.getOrNotFound(cUUID);
    Universe universe = Universe.getOrBadRequest(uniUUID, customer);
    UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
    log.info("Configure metrics export for universe with v2 spec: {}", prettyPrint(req));

    // Current telemetry config from the export_telemetry_config table (source of truth), falling
    // back to the synced userIntent copies. Used both to detect a no-op and to preserve the audit,
    // query and master-log configs that this metrics-only request must not clobber.
    TelemetryConfig currentTelemetryConfig = OtelCollectorUtil.getCurrentTelemetryConfig(universe);

    MetricsExportConfigParams v1Params =
        UniverseDefinitionTaskParamsMapper.INSTANCE.toMetricsExportConfigParams(
            universeDetails, request);
    v1Params =
        UniverseMetricsExportConfigParamsMapper.INSTANCE.copyToV1MetricsExportConfigParams(
            req, v1Params);

    // Verify if the metrics export payload is same as existing metrics export config.
    if (v1Params.getMetricsExportConfig() != null
        && v1Params
            .getMetricsExportConfig()
            .equals(currentTelemetryConfig.getMetricsExportConfig())) {
      String errorMessage =
          String.format(
              "Metrics export config is same as existing config on universe '%s'.",
              universe.getUniverseUUID());
      log.error(errorMessage);
      throw new PlatformServiceException(BAD_REQUEST, errorMessage);
    }

    if (OtelCollectorUtil.isMetricsExportEnabledInUniverse(v1Params.getMetricsExportConfig())) {
      for (UniverseMetricsExporterConfig exporterConfig :
          v1Params.getMetricsExportConfig().getUniverseMetricsExporterConfig()) {
        UUID exporterUUID = exporterConfig.getExporterUuid();
        if (exporterUUID == null
            || !telemetryProviderService.checkIfExists(customer.getUuid(), exporterUUID)) {
          String errorMessage =
              String.format(
                  "Exporter config UUID '%s' is invalid for universe '%s'.",
                  exporterUUID, universe.getUniverseUUID());
          log.error(errorMessage);
          throw new PlatformServiceException(BAD_REQUEST, errorMessage);
        }

        // Verify if the exporter is allowed for metrics export.
        TelemetryProvider telemetryProvider = telemetryProviderService.get(exporterUUID);
        ProviderType providerType = telemetryProvider.getConfig().getType();
        if (!providerType.isAllowedForMetrics) {
          String errorMessage =
              String.format(
                  "Exporter config provider type '%s' is not allowed for metrics export on universe"
                      + " '%s'.",
                  providerType, universe.getUniverseUUID());
          log.error(errorMessage);
          throw new PlatformServiceException(BAD_REQUEST, errorMessage);
        }
      }

      // Verify if the exporter credentials are consistent on the universe.
      // Applies to AWS and GCP TPs since they are exported as environment variables on the DB
      // nodes.
      Set<UUID> metricsExportExporterUuids =
          v1Params.getMetricsExportConfig().getUniverseMetricsExporterConfig().stream()
              .map(UniverseMetricsExporterConfig::getExporterUuid)
              .collect(Collectors.toSet());
      if (!telemetryProviderService.areTPsCredentialsConsistentOnUniverse(
          universe, null, null, metricsExportExporterUuids)) {
        String errorMessage =
            "Exporter credentials are not consistent on universe '"
                + universe.getUniverseUUID()
                + "'.";
        log.error(errorMessage);
        throw new PlatformServiceException(BAD_REQUEST, errorMessage);
      }
    }
    v1Params.verifyParams(universe, true);

    ExportTelemetryConfigParams exportParams =
        UniverseDefinitionTaskParamsMapper.INSTANCE.toExportTelemetryConfigParams(
            universeDetails, request);
    // Start from the universe's current telemetry config (the ExportTelemetryConfig table is the
    // single source of truth) and override only the metrics section being changed here, preserving
    // the audit/query/master-log sections.
    currentTelemetryConfig.setMetricsExportConfig(v1Params.getMetricsExportConfig());
    exportParams.setTelemetryConfig(currentTelemetryConfig);
    exportParams.upgradeOption = v1Params.upgradeOption;
    UUID taskUUID = v1Handler.submitExportTelemetryConfigs(exportParams, customer, universe);
    log.info(
        "Submitted ConfigureExportTelemetryConfig (metrics) for {} : {}, task uuid = {}.",
        uniUUID,
        universe.getName(),
        taskUUID);
    return new YBATask().resourceUuid(uniUUID).taskUuid(taskUUID);
  }

  /**
   * Unified API: configure all telemetry export configs (audit logs, query logs, metrics) in one
   * request.
   */
  public YBATask configureExportTelemetryConfig(
      Request request, UUID cUUID, UUID uniUUID, ExportTelemetryConfigSpec reqBody)
      throws Exception {
    log.debug(
        "Configure export telemetry configs for universe with v2 spec: {}", prettyPrint(reqBody));

    // Verify if the request body is valid.
    Customer customer = Customer.getOrNotFound(cUUID);
    Universe universe = Universe.getOrBadRequest(uniUUID, customer);
    if (reqBody == null || reqBody.getTelemetryConfig() == null) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          "Request body is required and must contain 'telemetry_config' (use {} to disable all).");
    }

    // Fill the params from universe details first and then override with the requested config.
    api.v2.models.TelemetryConfig telemetryConfig = reqBody.getTelemetryConfig();
    ExportTelemetryConfigParams params =
        UniverseDefinitionTaskParamsMapper.INSTANCE.toExportTelemetryConfigParams(
            universe.getUniverseDetails(), request);
    ExportTelemetryConfigMapper.fillParams(telemetryConfig, params);
    ExportTelemetryConfigMapper.applyUpgradeOptions(reqBody.getUpgradeOptions(), params);

    TelemetryConfig currentTelemetryConfig = OtelCollectorUtil.getCurrentTelemetryConfig(universe);
    if (TelemetryConfig.diff(params.getTelemetryConfig(), currentTelemetryConfig).isEmpty()) {
      // After a failed or aborted export task, an unchanged config with no export still runs: the
      // task saved nothing but can have left collectors, gflags or sidecars on the nodes.
      List<CustomerTask> exportTasks =
          OtelCollectorUtil.isAnyExportEnabledInUniverse(params.getTelemetryConfig())
              ? List.of()
              : CustomerTask.findCompletedByTargetUuidTaskType(
                  universe.getUniverseUUID(),
                  CustomerTask.TaskType.ConfigureExportTelemetryConfig,
                  MAX_FAILED_EXPORT_TASKS);
      List<TaskInfo> failedTasks = failedTasksUntilSuccess(exportTasks);
      // Task GC can delete the failed task (default 120 days): submit an enable, then the disable.
      if (failedTasks.isEmpty()) {
        throw new PlatformServiceException(
            BAD_REQUEST,
            String.format(
                "Telemetry export config is same as existing config on universe '%s'. No changes"
                    + " to apply.",
                universe.getUniverseUUID()));
      }
      // The disable undoes what the failed tasks changed, which decides whether it restarts.
      boolean listEndsAtSuccess = failedTasks.size() < exportTasks.size();
      params.setModifiedExportTypes(
          listEndsAtSuccess || !olderTasksMayBeCollected(customer, universe)
              ? modifiedExportTypes(failedTasks)
              : List.of());
    }

    // Verify if the exporter credentials are consistent on the universe.
    Set<UUID> auditUuids = extractAuditLogExporterUuids(params);
    Set<UUID> queryUuids = extractQueryLogExporterUuids(params);
    Set<UUID> metricsUuids = extractMetricsExportExporterUuids(params);
    if (!telemetryProviderService.areTPsCredentialsConsistentOnUniverse(
        universe, auditUuids, queryUuids, metricsUuids)) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          "Exporter credentials are not consistent on universe '"
              + universe.getUniverseUUID()
              + "'.");
    }

    UUID taskUUID = v1Handler.submitExportTelemetryConfigs(params, customer, universe);
    log.info(
        "Submitted ConfigureExportTelemetryConfig for {} : {}, task uuid = {}.",
        uniUUID,
        universe.getName(),
        taskUUID);
    return new YBATask().resourceUuid(uniUUID).taskUuid(taskUUID);
  }

  // The failed or aborted tasks before the first other one, newest first. Each can have left
  // changes on the nodes; one that failed there saved no config.
  private static List<TaskInfo> failedTasksUntilSuccess(List<CustomerTask> tasks) {
    Map<UUID, TaskInfo> taskInfos =
        TaskInfo.find(tasks.stream().map(CustomerTask::getTaskUUID).collect(Collectors.toSet()))
            .stream()
            .collect(Collectors.toMap(TaskInfo::getUuid, t -> t));
    List<TaskInfo> failedTasks = new ArrayList<>();
    for (CustomerTask task : tasks) {
      TaskInfo taskInfo = taskInfos.get(task.getTaskUUID());
      if (taskInfo == null || !TaskInfo.ERROR_STATES.contains(taskInfo.getTaskState())) {
        break;
      }
      failedTasks.add(taskInfo);
    }
    return failedTasks;
  }

  // Task GC deletes tasks older than the retention period, so older failed ones can be gone.
  private boolean olderTasksMayBeCollected(Customer customer, Universe universe) {
    Duration retention =
        confGetter.getConfForScope(customer, CustomerConfKeys.taskGcRetentionDuration);
    return universe.getCreationDate() == null
        || universe.getCreationDate().toInstant().isBefore(Instant.now().minus(retention));
  }

  // The sections the tasks changed. Empty, which means a restart, if any task's params cannot be
  // read or the scan may have missed older failed tasks.
  private static List<ExportType> modifiedExportTypes(List<TaskInfo> tasks) {
    if (tasks.size() >= MAX_FAILED_EXPORT_TASKS) {
      return List.of();
    }
    Set<ExportType> modified = EnumSet.noneOf(ExportType.class);
    for (TaskInfo task : tasks) {
      try {
        modified.addAll(
            Json.fromJson(task.getTaskParams(), ExportTelemetryConfigParams.class)
                .getModifiedExportTypes());
      } catch (RuntimeException e) {
        log.warn("Cannot read the params of task {}", task.getUuid(), e);
        return List.of();
      }
    }
    return new ArrayList<>(modified);
  }

  /**
   * Returns the currently configured telemetry export configs for the universe from the
   * ExportTelemetryConfig table (the documented source of truth). Each sub-config is null when that
   * export is disabled. Returns an empty TelemetryConfig (all null) if no row exists for this
   * universe.
   */
  public api.v2.models.TelemetryConfig getExportTelemetryConfig(UUID cUUID, UUID uniUUID) {
    Customer customer = Customer.getOrNotFound(cUUID);
    Universe.getOrBadRequest(uniUUID, customer);
    TelemetryConfig stored = OtelCollectorUtil.getPersistedTelemetryConfig(uniUUID);
    if (stored == null) {
      return new api.v2.models.TelemetryConfig();
    }
    return ExportTelemetryConfigMapper.toGenerated(stored);
  }

  private Set<UUID> extractAuditLogExporterUuids(ExportTelemetryConfigParams params) {
    return params.getAuditLogConfig() != null
            && params.getAuditLogConfig().getUniverseLogsExporterConfig() != null
        ? params.getAuditLogConfig().getUniverseLogsExporterConfig().stream()
            .map(UniverseLogsExporterConfig::getExporterUuid)
            .collect(Collectors.toSet())
        : Collections.emptySet();
  }

  private Set<UUID> extractQueryLogExporterUuids(ExportTelemetryConfigParams params) {
    return params.getQueryLogConfig() != null
            && params.getQueryLogConfig().getUniverseLogsExporterConfig() != null
        ? params.getQueryLogConfig().getUniverseLogsExporterConfig().stream()
            .map(UniverseQueryLogsExporterConfig::getExporterUuid)
            .collect(Collectors.toSet())
        : Collections.emptySet();
  }

  private Set<UUID> extractMetricsExportExporterUuids(ExportTelemetryConfigParams params) {
    return params.getMetricsExportConfig() != null
            && params.getMetricsExportConfig().getUniverseMetricsExporterConfig() != null
        ? params.getMetricsExportConfig().getUniverseMetricsExporterConfig().stream()
            .map(UniverseMetricsExporterConfig::getExporterUuid)
            .collect(Collectors.toSet())
        : Collections.emptySet();
  }

  public YBATask resizeNodes(Request request, UUID cUUID, UUID uniUUID, UniverseResizeNodes spec)
      throws JsonProcessingException {
    Customer customer = Customer.getOrNotFound(cUUID);
    Universe universe = Universe.getOrBadRequest(uniUUID, customer);

    ResizeNodeParams v1Params =
        UniverseDefinitionTaskParamsMapper.INSTANCE.toResizeNodeParams(
            universe.getUniverseDetails(), request);
    UniverseResizeNodeParamsMapper.INSTANCE.copyToV1ResizeNodeParams(spec, v1Params);

    UUID taskUUID = v1Handler.resizeNode(v1Params, customer, universe);
    YBATask ybaTask = new YBATask().taskUuid(taskUUID).resourceUuid(uniUUID);
    log.info("Started resize node upgrade task {}", mapper.writeValueAsString(ybaTask));
    return ybaTask;
  }

  public YBATask updateProxyConfig(
      Request request, UUID cUUID, UUID uniUUID, UniverseUpdateProxyConfig spec)
      throws JsonProcessingException {
    log.info("Starting v2 update proxy config with {}", spec);
    Customer customer = Customer.getOrNotFound(cUUID);
    Universe universe = Universe.getOrNotFound(uniUUID, cUUID);

    ProxyConfigUpdateParams v1Params =
        UniverseDefinitionTaskParamsMapper.INSTANCE.toProxyConfigUpdateParams(
            universe.getUniverseDetails(), request);
    UniverseUpdateProxyConfigParamsMapper.INSTANCE.copyToV1ProxyConfigUpdateParams(spec, v1Params);

    UUID taskUUID = v1Handler.updateProxyConfig(v1Params, customer, universe);
    YBATask ybaTask = new YBATask().taskUuid(taskUUID).resourceUuid(uniUUID);
    log.info("Started update proxy config task {}", mapper.writeValueAsString(ybaTask));
    return ybaTask;
  }

  public YBATask vmImageUpgrade(
      Request request, UUID cUUID, UUID uniUUID, UniverseVMImageUpgradeSpec vmImageUpgradeSpec)
      throws JsonProcessingException {
    log.info("Starting v2 upgrade VM Image with {}", vmImageUpgradeSpec);

    // get universe from db
    Customer customer = Customer.getOrNotFound(cUUID);
    Universe universe = Universe.getOrBadRequest(uniUUID, customer);
    VMImageUpgradeParams v1Params =
        UniverseDefinitionTaskParamsMapper.INSTANCE.toVMImageUpgradeParams(
            universe.getUniverseDetails(), request);
    UniverseVMImageUpgradeMapper.INSTANCE.copyToV1VMImageUpgradeParams(
        vmImageUpgradeSpec, v1Params);

    // invoke v1 upgrade api UpgradeUniverseHandler.upgradeGFlags
    UUID taskUuid = v1Handler.upgradeVMImage(v1Params, customer, universe);
    // construct a v2 Task to return from here
    YBATask YBATask = new YBATask().taskUuid(taskUuid).resourceUuid(universe.getUniverseUUID());

    log.info("Started vm image upgrade task {}", mapper.writeValueAsString(YBATask));
    return YBATask;
  }
}
