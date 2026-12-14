// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.controllers.handlers;

import static play.mvc.Http.Status.BAD_REQUEST;
import static play.mvc.Http.Status.INTERNAL_SERVER_ERROR;

import com.fasterxml.jackson.databind.JsonNode;
import com.google.common.annotations.VisibleForTesting;
import com.google.inject.Inject;
import com.yugabyte.yw.commissioner.Commissioner;
import com.yugabyte.yw.commissioner.tasks.UniverseTaskBase;
import com.yugabyte.yw.common.CustomerTaskManager;
import com.yugabyte.yw.common.KubernetesManagerFactory;
import com.yugabyte.yw.common.KubernetesOverridesRedactor;
import com.yugabyte.yw.common.KubernetesUtil;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.RedactingService;
import com.yugabyte.yw.common.RedactingService.RedactionTarget;
import com.yugabyte.yw.common.ReleaseContainer;
import com.yugabyte.yw.common.ReleaseManager;
import com.yugabyte.yw.common.SoftwareUpgradeHelper;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.XClusterUniverseService;
import com.yugabyte.yw.common.audit.otel.OtelCollectorUtil;
import com.yugabyte.yw.common.backuprestore.ybc.YbcManager;
import com.yugabyte.yw.common.certmgmt.CertConfigType;
import com.yugabyte.yw.common.certmgmt.CertificateHelper;
import com.yugabyte.yw.common.config.CustomerConfKeys;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.config.RuntimeConfigFactory;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.common.export.TelemetryConfig;
import com.yugabyte.yw.common.gflags.AutoFlagUtil;
import com.yugabyte.yw.common.gflags.GFlagsUtil;
import com.yugabyte.yw.common.gflags.GFlagsValidation;
import com.yugabyte.yw.common.gflags.SpecificGFlags;
import com.yugabyte.yw.controllers.UniverseControllerRequestBinder;
import com.yugabyte.yw.forms.AuditLogConfigParams;
import com.yugabyte.yw.forms.CertsRotateParams;
import com.yugabyte.yw.forms.ExportTelemetryConfigParams;
import com.yugabyte.yw.forms.FinalizeUpgradeParams;
import com.yugabyte.yw.forms.GFlagsUpgradeParams;
import com.yugabyte.yw.forms.KubernetesOverridesUpgradeParams;
import com.yugabyte.yw.forms.KubernetesToggleImmutableYbcParams;
import com.yugabyte.yw.forms.ProvisionUniverseNodesParams;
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
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.PrevYBSoftwareConfig;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.forms.UpgradeTaskParams;
import com.yugabyte.yw.forms.UpgradeWithGFlags;
import com.yugabyte.yw.forms.VMImageUpgradeParams;
import com.yugabyte.yw.models.CertificateInfo;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.CustomerTask;
import com.yugabyte.yw.models.ExportTelemetryConfig;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.TelemetryProvider;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.extended.FinalizeUpgradeInfoResponse;
import com.yugabyte.yw.models.extended.SoftwareUpgradeInfoRequest;
import com.yugabyte.yw.models.extended.SoftwareUpgradeInfoResponse;
import com.yugabyte.yw.models.helpers.CommonUtils;
import com.yugabyte.yw.models.helpers.TaskType;
import com.yugabyte.yw.models.helpers.TelemetryProviderService;
import com.yugabyte.yw.models.helpers.exporters.audit.UniverseLogsExporterConfig;
import com.yugabyte.yw.models.helpers.exporters.query.UniverseQueryLogsExporterConfig;
import com.yugabyte.yw.models.helpers.telemetry.ExportType;
import com.yugabyte.yw.models.helpers.telemetry.ProviderType;
import java.io.IOException;
import java.util.ArrayList;
import java.util.List;
import java.util.Map;
import java.util.Objects;
import java.util.Set;
import java.util.UUID;
import java.util.stream.Collectors;
import javax.inject.Singleton;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.collections4.MapUtils;
import play.libs.Json;

@Slf4j
@Singleton
public class UpgradeUniverseHandler {

  private final Commissioner commissioner;
  private final KubernetesManagerFactory kubernetesManagerFactory;
  private final RuntimeConfigFactory runtimeConfigFactory;
  private final YbcManager ybcManager;
  private final RuntimeConfGetter confGetter;
  private final CertificateHelper certificateHelper;
  private final AutoFlagUtil autoFlagUtil;
  private final XClusterUniverseService xClusterUniverseService;
  private final TelemetryProviderService telemetryProviderService;
  private final SoftwareUpgradeHelper softwareUpgradeHelper;
  private final GFlagsValidation gFlagsValidation;
  private final ReleaseManager releaseManager;

  @Inject
  public UpgradeUniverseHandler(
      Commissioner commissioner,
      KubernetesManagerFactory kubernetesManagerFactory,
      RuntimeConfigFactory runtimeConfigFactory,
      YbcManager ybcManager,
      RuntimeConfGetter confGetter,
      CertificateHelper certificateHelper,
      AutoFlagUtil autoFlagUtil,
      XClusterUniverseService xClusterUniverseService,
      TelemetryProviderService telemetryProviderService,
      SoftwareUpgradeHelper softwareUpgradeHelper,
      GFlagsValidation gFlagsValidation,
      ReleaseManager releaseManager) {
    this.commissioner = commissioner;
    this.kubernetesManagerFactory = kubernetesManagerFactory;
    this.runtimeConfigFactory = runtimeConfigFactory;
    this.ybcManager = ybcManager;
    this.confGetter = confGetter;
    this.certificateHelper = certificateHelper;
    this.autoFlagUtil = autoFlagUtil;
    this.xClusterUniverseService = xClusterUniverseService;
    this.telemetryProviderService = telemetryProviderService;
    this.softwareUpgradeHelper = softwareUpgradeHelper;
    this.gFlagsValidation = gFlagsValidation;
    this.releaseManager = releaseManager;
  }

  public UUID restartUniverse(
      RestartTaskParams requestParams, Customer customer, Universe universe) {
    // Verify request params
    requestParams.verifyParams(universe, true);

    return submitUpgradeTask(
        Util.isKubernetesBasedUniverse(universe)
            ? TaskType.RestartUniverseKubernetesUpgrade
            : TaskType.RestartUniverse,
        CustomerTask.TaskType.RestartUniverse,
        requestParams,
        customer,
        universe);
  }

  private SoftwareUpgradeParams setSoftwareUpgradeRequestParams(
      SoftwareUpgradeParams requestParams, Universe universe, boolean rollbackSupport) {
    // Temporary fix for PLAT-4791 until PLAT-4653 fixed.
    if (universe.getUniverseDetails().getReadOnlyClusters().size() > 0
        && requestParams.getReadOnlyClusters().size() == 0) {
      requestParams.clusters.add(universe.getUniverseDetails().getReadOnlyClusters().get(0));
    }
    // Verify request params
    requestParams.verifyParams(universe, true);
    ReleaseContainer release = releaseManager.getReleaseByVersion(requestParams.ybSoftwareVersion);
    if (release != null) {
      release.raiseIfDisabledOrDeleted();
    }

    UserIntent userIntent = universe.getUniverseDetails().getPrimaryCluster().userIntent;
    requestParams.ybPrevSoftwareVersion = userIntent.ybSoftwareVersion;

    if (Util.isKubernetesBasedUniverse(universe)) {
      checkHelmChartExists(requestParams.ybSoftwareVersion);
      if (confGetter.getConfForScope(universe, UniverseConfKeys.enableYbcForUniverse)
          && Util.compareYbVersions(
                  requestParams.ybSoftwareVersion, Util.K8S_YBC_COMPATIBLE_DB_VERSION, true)
              >= 0
          && !universe.isYbcEnabled()) {
        requestParams.setEnableYbc(true);
        requestParams.setYbcSoftwareVersion(ybcManager.getStableYbcVersion());
        requestParams.installYbc = true;
      } else if (universe.isYbcEnabled()) {
        requestParams.setEnableYbc(true);
        requestParams.installYbc = true;
        requestParams.setYbcSoftwareVersion(ybcManager.getStableYbcVersion());
      } else {
        requestParams.setEnableYbc(false);
        requestParams.installYbc = false;
      }
    } else if (Util.compareYbVersions(
                requestParams.ybSoftwareVersion,
                confGetter.getGlobalConf(GlobalConfKeys.ybcCompatibleDbVersion),
                true)
            > 0
        && !universe.isYbcEnabled()
        && confGetter.getConfForScope(universe, UniverseConfKeys.enableYbcForUniverse)) {
      requestParams.setEnableYbc(true);
      requestParams.setYbcSoftwareVersion(ybcManager.getStableYbcVersion());
      requestParams.installYbc = true;
    } else {
      requestParams.setYbcSoftwareVersion(null /* ybcSoftwareVersion */);
      requestParams.installYbc = false;
      requestParams.setEnableYbc(false);
    }
    requestParams.setYbcInstalled(universe.isYbcEnabled());
    requestParams.rollbackSupport = rollbackSupport;
    return requestParams;
  }

  private TaskType getSoftwareUpgradeTaskType(
      Universe universe, SoftwareUpgradeParams requestParams) {

    TaskType taskType =
        Util.isKubernetesBasedUniverse(universe)
            ? TaskType.SoftwareKubernetesUpgrade
            : TaskType.SoftwareUpgrade;

    String currentVersion =
        universe.getUniverseDetails().getPrimaryCluster().userIntent.ybSoftwareVersion;
    if (CommonUtils.isReleaseEqualOrAfter(
            Util.YBDB_ROLLBACK_DB_VERSION, requestParams.ybSoftwareVersion)
        && CommonUtils.isReleaseEqualOrAfter(Util.YBDB_ROLLBACK_DB_VERSION, currentVersion)) {
      taskType =
          taskType.equals(TaskType.SoftwareUpgrade)
              ? TaskType.SoftwareUpgradeYB
              : TaskType.SoftwareKubernetesUpgradeYB;
    }
    return taskType;
  }

  /** Upgrades yugabyte DB software on a universe without rollback capabilities. */
  public UUID upgradeSoftware(
      SoftwareUpgradeParams requestParams, Customer customer, Universe universe) {

    requestParams = setSoftwareUpgradeRequestParams(requestParams, universe, false);
    TaskType taskType = getSoftwareUpgradeTaskType(universe, requestParams);

    return submitUpgradeTask(
        taskType, CustomerTask.TaskType.SoftwareUpgrade, requestParams, customer, universe);
  }

  /**
   * Upgrades yugabyte DB software on a version with rollback capabilities on supported versions.
   */
  public UUID upgradeDBVersion(
      SoftwareUpgradeParams requestParams, Customer customer, Universe universe) {

    if (requestParams.canaryUpgradeConfig != null) {
      ensureCanaryUpgradeEnabled(universe);
    }
    requestParams =
        setSoftwareUpgradeRequestParams(requestParams, universe, requestParams.rollbackSupport);
    TaskType taskType = getSoftwareUpgradeTaskType(universe, requestParams);

    return submitUpgradeTask(
        taskType, CustomerTask.TaskType.SoftwareUpgrade, requestParams, customer, universe);
  }

  public UUID finalizeUpgrade(
      FinalizeUpgradeParams requestParams, Customer customer, Universe universe) {
    requestParams.verifyParams(universe, true);
    // update prev software version to track version in the task details.
    requestParams.ybPrevSoftwareVersion =
        universe.getUniverseDetails().getPrimaryCluster().userIntent.ybSoftwareVersion;
    TaskType taskType =
        Util.isKubernetesBasedUniverse(universe)
            ? TaskType.FinalizeKubernetesUpgrade
            : TaskType.FinalizeUpgrade;
    return submitUpgradeTask(
        taskType, CustomerTask.TaskType.FinalizeUpgrade, requestParams, customer, universe);
  }

  public UUID rollbackUpgrade(
      RollbackUpgradeParams requestParams, Customer customer, Universe universe) {
    TaskType taskType = prepareRollbackUpgrade(requestParams, universe);
    return submitUpgradeTask(
        taskType, CustomerTask.TaskType.RollbackUpgrade, requestParams, customer, universe);
  }

  /**
   * Validates and fills {@link RollbackUpgradeParams} for a software-upgrade downgrade, and returns
   * the VM or Kubernetes rollback task type. Shared by the upgrade UI path and the task-rollback
   * registry.
   */
  public TaskType prepareRollbackUpgrade(RollbackUpgradeParams requestParams, Universe universe) {
    UserIntent userIntent = universe.getUniverseDetails().getPrimaryCluster().userIntent;
    TaskType taskType =
        Util.isKubernetesBasedUniverse(universe)
            ? TaskType.RollbackKubernetesUpgrade
            : TaskType.RollbackUpgrade;

    requestParams.verifyParams(universe, true);
    requestParams.ybPrevSoftwareVersion = userIntent.ybSoftwareVersion;
    PrevYBSoftwareConfig prevYBSoftwareConfig = universe.getUniverseDetails().prevYBSoftwareConfig;
    if (prevYBSoftwareConfig != null) {
      requestParams.ybSoftwareVersion = prevYBSoftwareConfig.getSoftwareVersion();
    } else {
      requestParams.ybSoftwareVersion = userIntent.ybSoftwareVersion;
    }
    return taskType;
  }

  private void mergeSensitiveMasterTserverGFlagsForRequestClusters(
      UpgradeWithGFlags requestParams, Universe universe) {
    if (!RedactingService.isGFlagsSensitiveDataApiRedactionEnabled()) {
      return;
    }
    if (requestParams.clusters == null) {
      return;
    }
    for (UniverseDefinitionTaskParams.Cluster clusterParam : requestParams.clusters) {
      if (clusterParam.userIntent == null || clusterParam.uuid == null) {
        continue;
      }
      UniverseDefinitionTaskParams.Cluster universeCluster = universe.getCluster(clusterParam.uuid);
      if (universeCluster == null || universeCluster.userIntent == null) {
        continue;
      }
      String ybSoftwareVersion = universeCluster.userIntent.ybSoftwareVersion;
      clusterParam.userIntent.masterGFlags =
          mergeSensitiveLegacyGFlags(
              universeCluster.userIntent.masterGFlags,
              clusterParam.userIntent.masterGFlags,
              ybSoftwareVersion);
      clusterParam.userIntent.tserverGFlags =
          mergeSensitiveLegacyGFlags(
              universeCluster.userIntent.tserverGFlags,
              clusterParam.userIntent.tserverGFlags,
              ybSoftwareVersion);
    }
  }

  // A Kubernetes resize runs the edit's check that overrides are unchanged and applies the
  // request's
  // overrides, and the binder skips copyGFlagsFromUniverseDetails, which restores them, for
  // UpgradeWithGFlags.
  private void restoreKubernetesOverridesForRequestClusters(
      ResizeNodeParams requestParams, Universe universe) {
    if (!RedactingService.isGFlagsSensitiveDataApiRedactionEnabled()
        || requestParams.clusters == null) {
      return;
    }
    for (UniverseDefinitionTaskParams.Cluster clusterParam : requestParams.clusters) {
      if (clusterParam.userIntent == null) {
        continue;
      }
      UniverseDefinitionTaskParams.Cluster universeCluster =
          clusterParam.uuid == null ? null : universe.getCluster(clusterParam.uuid);
      UserIntent stored = universeCluster == null ? null : universeCluster.userIntent;
      clusterParam.userIntent.universeOverrides =
          KubernetesOverridesRedactor.restore(
              stored == null ? null : stored.universeOverrides,
              clusterParam.userIntent.universeOverrides,
              "Kubernetes universe overrides");
      clusterParam.userIntent.azOverrides =
          KubernetesOverridesRedactor.restoreAz(
              stored == null ? null : stored.azOverrides, clusterParam.userIntent.azOverrides);
    }
  }

  // UniverseControllerRequestBinder fills legacy maps the client omitted (the UI sends only
  // specificGFlags) from the stored cluster, so an unchanged map is not client input. Checking it
  // would block every edit once a stored value is REDACTED. When a stored or requested cluster has
  // specificGFlags, the task applies those and UpdateAndPersistGFlags rebuilds these maps from
  // them; checkGFlagsProvidedInOldSchema, which builds specificGFlags from these maps, checks the
  // result itself. Otherwise the task applies and persists these maps as they are, so an unchanged
  // map holding REDACTED passes unchecked. Universe creation and the V315 migration always set
  // specificGFlags.
  private Map<String, String> mergeSensitiveLegacyGFlags(
      Map<String, String> stored, Map<String, String> requested, String ybSoftwareVersion) {
    if (requested == null
        || (stored != null
            && GFlagsUtil.trimFlags(stored).equals(GFlagsUtil.trimFlags(requested)))) {
      return requested;
    }
    return GFlagsUtil.mergeSensitiveGFlags(stored, requested, gFlagsValidation, ybSoftwareVersion);
  }

  private void mergeSensitiveSpecificGFlagsForRequestClusters(
      UpgradeWithGFlags requestParams, Universe universe) {
    if (!RedactingService.isGFlagsSensitiveDataApiRedactionEnabled()) {
      return;
    }
    if (requestParams.clusters == null) {
      return;
    }
    for (UniverseDefinitionTaskParams.Cluster clusterParam : requestParams.clusters) {
      if (clusterParam.userIntent == null
          || clusterParam.userIntent.specificGFlags == null
          || clusterParam.uuid == null) {
        continue;
      }
      UniverseDefinitionTaskParams.Cluster universeCluster = universe.getCluster(clusterParam.uuid);
      if (universeCluster == null || universeCluster.userIntent == null) {
        continue;
      }
      UserIntent stored = universeCluster.userIntent;
      if (stored.specificGFlags != null && stored.specificGFlags.isInheritFromPrimary()) {
        // The read replica runs with the primary's gflags, and the UI sends the primary's
        // (redacted) gflags as the read replica's own when it stops inheriting.
        stored = universe.getUniverseDetails().getPrimaryCluster().userIntent;
      }
      SpecificGFlags storedGFlags = stored.specificGFlags;
      if (storedGFlags == null) {
        // Defensive: create and the V315 migration always set specificGFlags. Without this, a
        // cluster stored without them would get a 400 for a value its deprecated maps hold.
        storedGFlags =
            SpecificGFlags.construct(
                MapUtils.emptyIfNull(stored.masterGFlags),
                MapUtils.emptyIfNull(stored.tserverGFlags));
      }
      clusterParam.userIntent.specificGFlags =
          GFlagsUtil.mergeSensitiveSpecificGFlags(
              storedGFlags,
              clusterParam.userIntent.specificGFlags,
              gFlagsValidation,
              stored.ybSoftwareVersion);
    }
  }

  private static void trimGFlags(UserIntent userIntent) {
    GFlagsUtil.trimFlags(userIntent.specificGFlags);
    userIntent.masterGFlags = trimFlagsIfSet(userIntent.masterGFlags);
    userIntent.tserverGFlags = trimFlagsIfSet(userIntent.tserverGFlags);
  }

  private static Map<String, String> trimFlagsIfSet(Map<String, String> gflags) {
    return gflags == null ? null : GFlagsUtil.trimFlags(gflags);
  }

  // The merges restore stored values, which may be untrimmed, into every request cluster. Only the
  // gflags that differ from the stored ones are trimmed: the others must stay equal to them, or
  // the task treats them as changed, and a resize without gflags changes restarts its nodes.
  private void mergeSensitiveGFlagsForRequestClusters(
      UpgradeWithGFlags requestParams, Universe universe) {
    mergeSensitiveMasterTserverGFlagsForRequestClusters(requestParams, universe);
    mergeSensitiveSpecificGFlagsForRequestClusters(requestParams, universe);
    if (!RedactingService.isGFlagsSensitiveDataApiRedactionEnabled()
        || requestParams.clusters == null) {
      return;
    }
    for (UniverseDefinitionTaskParams.Cluster cluster : requestParams.clusters) {
      UserIntent userIntent = cluster.userIntent;
      if (userIntent == null) {
        continue;
      }
      UniverseDefinitionTaskParams.Cluster storedCluster = universe.getCluster(cluster.uuid);
      UserIntent stored = storedCluster != null ? storedCluster.userIntent : null;
      if (stored == null || !Objects.equals(userIntent.specificGFlags, stored.specificGFlags)) {
        GFlagsUtil.trimFlags(userIntent.specificGFlags);
      }
      if (stored == null || !Objects.equals(userIntent.masterGFlags, stored.masterGFlags)) {
        userIntent.masterGFlags = trimFlagsIfSet(userIntent.masterGFlags);
      }
      if (stored == null || !Objects.equals(userIntent.tserverGFlags, stored.tserverGFlags)) {
        userIntent.tserverGFlags = trimFlagsIfSet(userIntent.tserverGFlags);
      }
    }
  }

  public UUID upgradeGFlags(
      GFlagsUpgradeParams requestParams, Customer customer, Universe universe) {
    UserIntent userIntent;
    if (MapUtils.isEmpty(requestParams.masterGFlags)
        && MapUtils.isEmpty(requestParams.tserverGFlags)
        && requestParams.getPrimaryCluster() != null) {
      // If user hasn't provided gflags in the top level params, get from primary cluster
      userIntent = requestParams.getPrimaryCluster().userIntent;
      trimGFlags(userIntent);

      mergeSensitiveGFlagsForRequestClusters(requestParams, universe);
      // The merges replace the cluster maps, so copy them only now:
      // checkGFlagsProvidedInOldSchema rebuilds specificGFlags from these top-level maps.
      requestParams.masterGFlags = userIntent.masterGFlags;
      requestParams.tserverGFlags = userIntent.tserverGFlags;
    } else {
      if (requestParams.masterGFlags == null && requestParams.tserverGFlags == null) {
        // No PRIMARY in clusters and both top-level maps omitted.
        // Would NPE in trimFlags.
        throw new PlatformServiceException(
            BAD_REQUEST, UpgradeWithGFlags.MISSING_PRIMARY_CLUSTER_GFLAGS_ERROR);
      }
      if (requestParams.masterGFlags == null || requestParams.tserverGFlags == null) {
        throw new PlatformServiceException(
            BAD_REQUEST, UpgradeWithGFlags.PARTIAL_TOP_LEVEL_GFLAGS_ERROR);
      }
      userIntent = universe.getUniverseDetails().getPrimaryCluster().userIntent;
      GFlagsUtil.trimFlags(userIntent.specificGFlags);
      requestParams.masterGFlags = GFlagsUtil.trimFlags(requestParams.masterGFlags);
      requestParams.tserverGFlags = GFlagsUtil.trimFlags((requestParams.tserverGFlags));

      // Merge sensitive gflags to preserve actual values when REDACTED is received
      if (RedactingService.isGFlagsSensitiveDataApiRedactionEnabled()) {
        UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
        UniverseDefinitionTaskParams.Cluster primaryUniverseCluster =
            universeDetails != null ? universeDetails.getPrimaryCluster() : null;
        if (primaryUniverseCluster != null && primaryUniverseCluster.userIntent != null) {
          // The merges restore stored values, which may be untrimmed.
          requestParams.masterGFlags =
              GFlagsUtil.trimFlags(
                  GFlagsUtil.mergeSensitiveGFlags(
                      primaryUniverseCluster.userIntent.masterGFlags,
                      requestParams.masterGFlags,
                      gFlagsValidation,
                      primaryUniverseCluster.userIntent.ybSoftwareVersion));
          requestParams.tserverGFlags =
              GFlagsUtil.trimFlags(
                  GFlagsUtil.mergeSensitiveGFlags(
                      primaryUniverseCluster.userIntent.tserverGFlags,
                      requestParams.tserverGFlags,
                      gFlagsValidation,
                      primaryUniverseCluster.userIntent.ybSoftwareVersion));
        }
      }
      mergeSensitiveGFlagsForRequestClusters(requestParams, universe);
    }

    // Temporary fix for PLAT-4791 until PLAT-4653 fixed.
    if (universe.getUniverseDetails().getReadOnlyClusters().size() > 0
        && requestParams.getReadOnlyClusters().size() == 0) {
      requestParams.clusters.add(universe.getUniverseDetails().getReadOnlyClusters().get(0));
    }
    // Verify request params
    try {
      requestParams.verifyParams(universe, true);
    } catch (PlatformServiceException p) {
      boolean oldChemaPossible =
          p.getMessage().equals(UpgradeWithGFlags.SPECIFIC_GFLAGS_NO_CHANGES_ERROR)
              || p.getMessage().equals(UpgradeWithGFlags.EMPTY_SPECIFIC_GFLAGS);
      if (!oldChemaPossible || !checkGFlagsProvidedInOldSchema(universe, requestParams)) {
        throw p;
      } else { // Used old maps to upgrade cluster in new scheme.
        // Verify params again (to check for other errors)
        requestParams.verifyParams(universe, true);
      }
    }
    if (Util.isKubernetesBasedUniverse(universe)) {
      // Gflags upgrade does not change universe version. Check for current version of helm chart.
      checkHelmChartExists(
          universe.getUniverseDetails().getPrimaryCluster().userIntent.ybSoftwareVersion);
    }
    return submitUpgradeTask(
        Util.isKubernetesBasedUniverse(universe)
            ? TaskType.GFlagsKubernetesUpgrade
            : TaskType.GFlagsUpgrade,
        CustomerTask.TaskType.GFlagsUpgrade,
        requestParams,
        customer,
        universe);
  }

  /**
   * To support old API for UI users, we can check if user provided gflags in old manner, and sync
   * them into specificGFlags
   *
   * @param universe
   * @param requestParams
   * @return true if successfully synchronized old fields into specificGFlags.
   */
  private boolean checkGFlagsProvidedInOldSchema(
      Universe universe, UpgradeWithGFlags requestParams) {
    boolean cloudEnabled =
        confGetter.getConfForScope(
            Customer.get(universe.getCustomerId()), CustomerConfKeys.cloudEnabled);
    Map<String, String> oldMasterGFlags =
        universe.getUniverseDetails().getPrimaryCluster().userIntent.masterGFlags;
    Map<String, String> oldTserverGFlags =
        universe.getUniverseDetails().getPrimaryCluster().userIntent.tserverGFlags;

    if (!cloudEnabled
        && requestParams.masterGFlags != null
        && requestParams.tserverGFlags != null
        && (!Objects.equals(requestParams.masterGFlags, oldMasterGFlags)
            || !Objects.equals(requestParams.tserverGFlags, oldTserverGFlags))) {
      UniverseDefinitionTaskParams.Cluster primaryCluster =
          universe.getUniverseDetails().getPrimaryCluster();
      Map<String, String> prevMasterGFlags =
          GFlagsUtil.getBaseGFlags(
              UniverseTaskBase.ServerType.MASTER,
              primaryCluster,
              universe.getUniverseDetails().clusters);
      Map<String, String> prevTserverGFlags =
          GFlagsUtil.getBaseGFlags(
              UniverseTaskBase.ServerType.TSERVER,
              primaryCluster,
              universe.getUniverseDetails().clusters);
      SpecificGFlags primarySpecificGFlags =
          universe.getUniverseDetails().getPrimaryCluster().userIntent.specificGFlags;
      if (!Objects.equals(requestParams.masterGFlags, prevMasterGFlags)
          || !Objects.equals(requestParams.tserverGFlags, prevTserverGFlags)) {
        if (primarySpecificGFlags.hasPerAZOverrides()) {
          throw new PlatformServiceException(
              BAD_REQUEST,
              "Cannot upgrade gflags using old fields because there are overrides per az"
                  + " in primary cluster. Please modify specificGFlags to do upgrade.");
        }
        if (!universe.getUniverseDetails().getReadOnlyClusters().isEmpty()) {
          SpecificGFlags specificGFlagsForRR =
              universe.getUniverseDetails().getReadOnlyClusters().get(0).userIntent.specificGFlags;
          if (specificGFlagsForRR != null && specificGFlagsForRR.hasPerAZOverrides()) {
            throw new PlatformServiceException(
                BAD_REQUEST,
                "Cannot upgrade gflags using old fields because there are overrides per az"
                    + " in readonly cluster. Please modify specificGFlags to do upgrade.");
          }
          if (specificGFlagsForRR != null && !specificGFlagsForRR.isInheritFromPrimary()) {
            throw new PlatformServiceException(
                BAD_REQUEST,
                "Cannot upgrade gflags using old fields because read replica has overriden "
                    + "gflags. Please modify specificGFlags to do upgrade.");
          }
        }
        UniverseDefinitionTaskParams.Cluster requestParamsCluster =
            requestParams.getPrimaryCluster();
        log.warn(
            "GFlag request params are specified in old manner: specificGFlags: {}, masterGFlags:"
                + " {}, tserverGFlags: {}",
            redactForLog(requestParamsCluster.userIntent.specificGFlags),
            redactForLog(requestParams.masterGFlags),
            redactForLog(requestParams.tserverGFlags));
        requestParamsCluster.userIntent.specificGFlags =
            SpecificGFlags.construct(requestParams.masterGFlags, requestParams.tserverGFlags);
        if (RedactingService.isGFlagsSensitiveDataApiRedactionEnabled()) {
          // Runs after the sensitive gflags merges; the legacy maps can still hold a stored
          // REDACTED value that mergeSensitiveLegacyGFlags skipped as unchanged.
          requestParamsCluster.userIntent.specificGFlags =
              GFlagsUtil.mergeSensitiveSpecificGFlags(
                  primarySpecificGFlags,
                  requestParamsCluster.userIntent.specificGFlags,
                  gFlagsValidation,
                  primaryCluster.userIntent.ybSoftwareVersion);
          GFlagsUtil.trimFlags(requestParamsCluster.userIntent.specificGFlags);
        }
        return true;
      }
    }
    return false;
  }

  // These maps hold real values: the client's, or the stored ones the sensitive gflags merge put
  // back for REDACTED.
  private static JsonNode redactForLog(Object gflags) {
    return gflags == null
        ? null
        : RedactingService.filterSecretFields(Json.toJson(gflags), RedactionTarget.LOGS);
  }

  public UUID upgradeKubernetesOverrides(
      KubernetesOverridesUpgradeParams requestParams, Customer customer, Universe universe) {
    // Temporary fix for PLAT-4791 until PLAT-4653 fixed.
    if (universe.getUniverseDetails().getReadOnlyClusters().size() > 0
        && requestParams.getReadOnlyClusters().size() == 0) {
      requestParams.clusters.add(universe.getUniverseDetails().getReadOnlyClusters().get(0));
    }
    // Before verifyParams, which rejects overrides that equal the stored ones.
    if (RedactingService.isGFlagsSensitiveDataApiRedactionEnabled()) {
      UserIntent stored = universe.getUniverseDetails().getPrimaryCluster().userIntent;
      requestParams.universeOverrides =
          KubernetesOverridesRedactor.restore(
              stored.universeOverrides,
              requestParams.universeOverrides,
              "Kubernetes universe overrides");
      requestParams.azOverrides =
          KubernetesOverridesRedactor.restoreAz(stored.azOverrides, requestParams.azOverrides);
    }
    requestParams.verifyParams(universe, true);
    return submitUpgradeTask(
        TaskType.KubernetesOverridesUpgrade,
        CustomerTask.TaskType.KubernetesOverridesUpgrade,
        requestParams,
        customer,
        universe);
  }

  public UUID rotateCerts(CertsRotateParams requestParams, Customer customer, Universe universe) {
    return rotateCerts(requestParams, customer, universe, false, false);
  }

  /**
   * Rotates certs. The newSelfSigned arguments are for callers that resolved a new self-signed CA
   * themselves in prechecks-only mode; request bodies bind straight into CertsRotateParams, so the
   * params' own values for these fields are never trusted.
   */
  public UUID rotateCerts(
      CertsRotateParams requestParams,
      Customer customer,
      Universe universe,
      boolean newSelfSignedRootCA,
      boolean newSelfSignedClientRootCA) {
    requestParams.newSelfSignedRootCA = newSelfSignedRootCA;
    requestParams.newSelfSignedClientRootCA = newSelfSignedClientRootCA;

    // Restore explicitly set null values for rootCA and clientRootCA
    // This ensures that when a user explicitly sets these to null, they are preserved
    // instead of being overridden by the universe's existing values during binding
    if (requestParams.rootCAExplicitlyNull) {
      requestParams.rootCA = null;
    }
    if (requestParams.clientRootCAExplicitlyNull) {
      requestParams.setClientRootCA(null);
    }

    log.debug(
        "rootCAExplicitlyNull: {}, clientRootCAExplicitlyNull: {}",
        requestParams.rootCAExplicitlyNull,
        requestParams.clientRootCAExplicitlyNull);

    log.debug(
        "rotateCerts called with rootCA: {}, clientRootCA: {}",
        (requestParams.rootCA != null) ? requestParams.rootCA.toString() : "NULL",
        (requestParams.getRawClientRootCA() != null)
            ? requestParams.getRawClientRootCA().toString()
            : "NULL");

    UserIntent userIntent = universe.getUniverseDetails().getPrimaryCluster().userIntent;
    // A prechecks-only run must not leave new certificates behind. Instead of generating a CA it
    // marks it as new, which CertsRotateParams validates as a rotation to a new self-signed CA.
    // No node check is lost: only user-supplied CustomCertHostPath certs are checked on nodes, and
    // CertsRotate skips that check for a CA marked as new.
    boolean createCerts = !requestParams.isRunOnlyPrechecks();

    if (userIntent.enableNodeToNodeEncrypt) {
      if (requestParams.rootCA == null) {
        if (createCerts) {
          requestParams.rootCA =
              certificateHelper.createRootCA(
                  runtimeConfigFactory.staticApplicationConf(),
                  universe.getUniverseDetails().nodePrefix,
                  customer.getUuid());
          log.info(
              "Created rootCA: {} for universe {}",
              requestParams.rootCA,
              universe.getUniverseUUID());
        } else {
          // The generated CA would differ from the requested clientRootCA. Reject it here, since
          // rootCA is set to clientRootCA below and CertsRotateParams would find them equal. A
          // caller that passed newSelfSignedRootCA gets the new CA as its clientRootCA too.
          if (!newSelfSignedRootCA
              && requestParams.rootAndClientRootCASame
              && requestParams.getRawClientRootCA() != null) {
            throw new PlatformServiceException(
                BAD_REQUEST,
                "RootCA and ClientRootCA cannot be different when rootAndClientRootCASame is"
                    + " true.");
          }
          requestParams.newSelfSignedRootCA = true;
        }
      }
    }
    boolean hasRootCA = requestParams.rootCA != null || requestParams.newSelfSignedRootCA;

    if (userIntent.enableClientToNodeEncrypt) {
      boolean isKubernetes = Util.isKubernetesBasedUniverse(universe);
      // For Kubernetes, clientRootCA must be same as rootCA
      // For non-Kubernetes, check rootAndClientRootCASame flag
      boolean useSameAsRootCA =
          isKubernetes || (requestParams.rootAndClientRootCASame && hasRootCA);

      if (requestParams.getRawClientRootCA() == null) {
        if (useSameAsRootCA && hasRootCA) {
          if (requestParams.rootCA != null) {
            requestParams.setClientRootCA(requestParams.rootCA);
            log.info(
                "Using clientRootCA is same as rootCA: {} for universe {}",
                requestParams.getClientRootCA(),
                universe.getUniverseUUID());
          } else {
            requestParams.newSelfSignedClientRootCA = true;
          }
        } else if (createCerts) {
          requestParams.setClientRootCA(
              certificateHelper.createClientRootCA(
                  runtimeConfigFactory.staticApplicationConf(),
                  universe.getUniverseDetails().nodePrefix,
                  customer.getUuid()));
          log.info(
              "Created clientRootCA: {} for universe {}",
              requestParams.getClientRootCA(),
              universe.getUniverseUUID());
        } else {
          requestParams.newSelfSignedClientRootCA = true;
        }
      }
    }

    // Set rootCA to clientRootCA if rootCA is not provided
    if (requestParams.rootCA == null && requestParams.getClientRootCA() != null) {
      if (requestParams.rootAndClientRootCASame) {
        requestParams.rootCA = requestParams.getClientRootCA();
      } else {
        requestParams.rootCA = universe.getUniverseDetails().rootCA;
      }
    } else if (requestParams.rootCA == null
        && requestParams.newSelfSignedClientRootCA
        && requestParams.rootAndClientRootCASame) {
      requestParams.newSelfSignedRootCA = true;
    }

    log.info(
        "Rotating certs for universe {} with rootCA: {} and clientRootCA: {}",
        universe.getUniverseUUID(),
        requestParams.rootCA != null ? requestParams.rootCA.toString() : "NULL",
        requestParams.getRawClientRootCA() != null
            ? requestParams.getRawClientRootCA().toString()
            : "NULL");

    // Temporary fix for PLAT-4791 until PLAT-4653 fixed.
    if (universe.getUniverseDetails().getReadOnlyClusters().size() > 0
        && requestParams.getReadOnlyClusters().size() == 0) {
      requestParams.clusters.add(universe.getUniverseDetails().getReadOnlyClusters().get(0));
    }
    // Verify request params
    requestParams.verifyParams(universe, true);

    // Generate client certs if rootAndClientRootCASame is true and rootCA is self-signed.
    // This is there only for legacy support, no need if rootCA and clientRootCA are different.
    if (userIntent.enableClientToNodeEncrypt
        && requestParams.rootAndClientRootCASame
        && createCerts) {
      CertificateInfo rootCert = CertificateInfo.get(requestParams.getClientRootCA());
      if (rootCert.getCertType() == CertConfigType.SelfSigned
          || rootCert.getCertType() == CertConfigType.HashicorpVault) {
        CertificateHelper.createClientCertificate(
            runtimeConfigFactory.staticApplicationConf(),
            customer.getUuid(),
            requestParams.getClientRootCA());
      }
    }

    if (Util.isKubernetesBasedUniverse(universe)) {
      // Certs rotate does not change universe version. Check for current version of helm chart.
      checkHelmChartExists(
          universe.getUniverseDetails().getPrimaryCluster().userIntent.ybSoftwareVersion);
    }

    return submitUpgradeTask(
        Util.isKubernetesBasedUniverse(universe)
            ? TaskType.CertsRotateKubernetesUpgrade
            : TaskType.CertsRotate,
        CustomerTask.TaskType.CertsRotate,
        requestParams,
        customer,
        universe);
  }

  public UUID resizeNode(ResizeNodeParams requestParams, Customer customer, Universe universe) {
    // Verify request params
    requestParams.verifyParams(universe, true);

    if (RedactingService.isGFlagsSensitiveDataApiRedactionEnabled()) {
      UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
      UniverseDefinitionTaskParams.Cluster primaryUniverseCluster =
          universeDetails != null ? universeDetails.getPrimaryCluster() : null;
      if (primaryUniverseCluster != null && primaryUniverseCluster.userIntent != null) {
        // verifyParams trimmed and checked these maps, and the merges restore stored values, which
        // may be untrimmed. Both maps are null for a resize without gflags changes.
        requestParams.masterGFlags =
            trimFlagsIfSet(
                GFlagsUtil.mergeSensitiveGFlags(
                    primaryUniverseCluster.userIntent.masterGFlags,
                    requestParams.masterGFlags,
                    gFlagsValidation,
                    primaryUniverseCluster.userIntent.ybSoftwareVersion));
        requestParams.tserverGFlags =
            trimFlagsIfSet(
                GFlagsUtil.mergeSensitiveGFlags(
                    primaryUniverseCluster.userIntent.tserverGFlags,
                    requestParams.tserverGFlags,
                    gFlagsValidation,
                    primaryUniverseCluster.userIntent.ybSoftwareVersion));
      }
    }
    mergeSensitiveGFlagsForRequestClusters(requestParams, universe);
    restoreKubernetesOverridesForRequestClusters(requestParams, universe);

    return submitUpgradeTask(
        Util.isKubernetesBasedUniverse(universe)
            ? TaskType.UpdateKubernetesDiskSize
            : TaskType.ResizeNode,
        CustomerTask.TaskType.ResizeNode,
        requestParams,
        customer,
        universe);
  }

  public UUID thirdpartySoftwareUpgrade(
      ThirdpartySoftwareUpgradeParams requestParams, Customer customer, Universe universe) {
    // Verify request params
    requestParams.verifyParams(universe, true);
    return submitUpgradeTask(
        TaskType.ThirdpartySoftwareUpgrade,
        CustomerTask.TaskType.ThirdpartySoftwareUpgrade,
        requestParams,
        customer,
        universe);
  }

  public UUID modifyAuditLoggingConfig(
      AuditLogConfigParams requestParams, Customer customer, Universe universe) {
    telemetryProviderService.throwExceptionIfDBAuditLoggingRuntimeFlagDisabled();
    UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
    UserIntent userIntent = universeDetails.getPrimaryCluster().userIntent;

    // Verify if the audit log payload is same as existing audit log config.
    if (requestParams.auditLogConfig != null
        && requestParams.auditLogConfig.equals(userIntent.auditLogConfig)) {
      String errorMessage =
          String.format(
              "Audit log config is same as existing config on universe '%s'.",
              universe.getUniverseUUID());
      log.error(errorMessage);
      throw new PlatformServiceException(BAD_REQUEST, errorMessage);
    }

    if (softwareUpgradeHelper.isYsqlMajorUpgradeIncomplete(universe)) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          "Cannot modify audit log config while YSQL major version upgrade is in progress.");
    }

    if (OtelCollectorUtil.isAuditLogExportEnabledInUniverse(requestParams.auditLogConfig)) {
      for (UniverseLogsExporterConfig exporterConfig :
          requestParams.auditLogConfig.getUniverseLogsExporterConfig()) {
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

        // Verify if the exporter is allowed for logs export.
        TelemetryProvider telemetryProvider = telemetryProviderService.get(exporterUUID);
        ProviderType providerType = telemetryProvider.getConfig().getType();
        if (!providerType.isAllowedForLogs) {
          String errorMessage =
              String.format(
                  "Exporter config provider type '%s' is not allowed for logs export on universe"
                      + " '%s'.",
                  providerType, universe.getUniverseUUID());
          log.error(errorMessage);
          throw new PlatformServiceException(BAD_REQUEST, errorMessage);
        }
      }

      // Verify if the exporter credentials are consistent on the universe.
      // Applies to AWS and GCP TPs since they are exported as environment variables on the DB
      // nodes.
      Set<UUID> auditLogExporterUuids =
          requestParams.auditLogConfig.getUniverseLogsExporterConfig().stream()
              .map(UniverseLogsExporterConfig::getExporterUuid)
              .collect(Collectors.toSet());
      if (!telemetryProviderService.areTPsCredentialsConsistentOnUniverse(
          universe, auditLogExporterUuids, null, null)) {
        String errorMessage =
            "Exporter credentials are not consistent on universe '"
                + universe.getUniverseUUID()
                + "'.";
        log.error(errorMessage);
        throw new PlatformServiceException(BAD_REQUEST, errorMessage);
      }

      // For Kubernetes provider, verify the universe version is compatible with otel exporter.
      if (Util.isKubernetesBasedUniverse(universe)
          && !KubernetesUtil.isExporterSupported(userIntent.ybSoftwareVersion)) {
        String errorMessage =
            String.format(
                "Audit log exporter is not supported for universe '%s' running version '%s'. Please"
                    + " upgrade to version '%s' or '%s'. Alternatively, disable the exporter to"
                    + " only enable audit logs on the universe.",
                universe.getUniverseUUID(),
                userIntent.ybSoftwareVersion,
                KubernetesUtil.MIN_VERSION_OTEL_SUPPORT_STABLE,
                KubernetesUtil.MIN_VERSION_OTEL_SUPPORT_PREVIEW);
        log.error(errorMessage);
        throw new PlatformServiceException(BAD_REQUEST, errorMessage);
      }
    }

    requestParams.verifyParams(universe, true);
    userIntent.auditLogConfig = requestParams.auditLogConfig;
    ExportTelemetryConfigParams exportParams =
        UniverseControllerRequestBinder.deepCopy(requestParams, ExportTelemetryConfigParams.class);
    // Start from the current telemetry config (table is source of truth) and override only audit,
    // preserving the query/metrics/master-log sections this audit-only request is not changing.
    TelemetryConfig telemetryConfig = OtelCollectorUtil.getCurrentTelemetryConfig(universe);
    telemetryConfig.setAuditLogConfig(requestParams.auditLogConfig);
    exportParams.setTelemetryConfig(telemetryConfig);
    return submitExportTelemetryConfigs(exportParams, customer, universe);
  }

  public UUID modifyQueryLoggingConfig(
      QueryLogConfigParams requestParams, Customer customer, Universe universe) {
    telemetryProviderService.throwExceptionIfQueryLoggingRuntimeFlagDisabled();
    UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
    UserIntent userIntent = universeDetails.getPrimaryCluster().userIntent;
    boolean isK8s = Util.isKubernetesBasedUniverse(universe);

    // Verify if the query log payload is same as existing query log config.
    if (requestParams.queryLogConfig != null
        && requestParams.queryLogConfig.equals(userIntent.queryLogConfig)) {
      String errorMessage =
          String.format(
              "Query log config is same as existing config on universe '%s'.",
              universe.getUniverseUUID());
      log.error(errorMessage);
      throw new PlatformServiceException(BAD_REQUEST, errorMessage);
    }

    if (softwareUpgradeHelper.isYsqlMajorUpgradeIncomplete(universe)) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          "Cannot modify query log config while YSQL major version upgrade is in progress.");
    }

    if (OtelCollectorUtil.isQueryLogExportEnabledInUniverse(requestParams.queryLogConfig)) {
      for (UniverseQueryLogsExporterConfig exporterConfig :
          requestParams.queryLogConfig.getUniverseLogsExporterConfig()) {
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

        // Verify if the exporter is allowed for logs export.
        TelemetryProvider telemetryProvider = telemetryProviderService.get(exporterUUID);
        ProviderType providerType = telemetryProvider.getConfig().getType();
        if (!providerType.isAllowedForLogs) {
          String errorMessage =
              String.format(
                  "Exporter config provider type '%s' is not allowed for logs export on universe"
                      + " '%s'.",
                  providerType, universe.getUniverseUUID());
          log.error(errorMessage);
          throw new PlatformServiceException(BAD_REQUEST, errorMessage);
        }
      }

      // Verify if the exporter credentials are consistent on the universe.
      // Applies to AWS and GCP TPs since they are exported as environment variables on the DB
      // nodes.
      Set<UUID> queryLogExporterUuids =
          requestParams.queryLogConfig.getUniverseLogsExporterConfig().stream()
              .map(UniverseQueryLogsExporterConfig::getExporterUuid)
              .collect(Collectors.toSet());
      if (!telemetryProviderService.areTPsCredentialsConsistentOnUniverse(
          universe, null, queryLogExporterUuids, null)) {
        String errorMessage =
            "Exporter credentials are not consistent on universe '"
                + universe.getUniverseUUID()
                + "'.";
        log.error(errorMessage);
        throw new PlatformServiceException(BAD_REQUEST, errorMessage);
      }

      // For Kubernetes provider, verify the universe version is compatible with otel exporter.
      if (isK8s && !KubernetesUtil.isExporterSupported(userIntent.ybSoftwareVersion)) {
        String errorMessage =
            String.format(
                "Query log exporter is not supported for universe '%s' running version '%s'. Please"
                    + " upgrade to version '%s' or '%s'. Alternatively, disable the exporter to"
                    + " only enable query logs on the universe.",
                universe.getUniverseUUID(),
                userIntent.ybSoftwareVersion,
                KubernetesUtil.MIN_VERSION_OTEL_SUPPORT_STABLE,
                KubernetesUtil.MIN_VERSION_OTEL_SUPPORT_PREVIEW);
        log.error(errorMessage);
        throw new PlatformServiceException(BAD_REQUEST, errorMessage);
      }
    }

    requestParams.verifyParams(universe, true);
    userIntent.queryLogConfig = requestParams.queryLogConfig;
    ExportTelemetryConfigParams exportParams =
        UniverseControllerRequestBinder.deepCopy(requestParams, ExportTelemetryConfigParams.class);
    // Start from the current telemetry config (table is source of truth) and override only query,
    // preserving the audit/metrics/master-log sections this query-log-only request is not changing.
    TelemetryConfig telemetryConfig = OtelCollectorUtil.getCurrentTelemetryConfig(universe);
    telemetryConfig.setQueryLogConfig(requestParams.queryLogConfig);
    exportParams.setTelemetryConfig(telemetryConfig);
    return submitExportTelemetryConfigs(exportParams, customer, universe);
  }

  // Enable/Disable TLS on Cluster
  public UUID toggleTls(TlsToggleParams requestParams, Customer customer, Universe universe) {
    UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
    UserIntent userIntent = universeDetails.getPrimaryCluster().userIntent;

    // Verify request params
    requestParams.verifyParams(universe, true);
    requestParams.allowInsecure =
        !(requestParams.enableNodeToNodeEncrypt || requestParams.enableClientToNodeEncrypt);
    // A prechecks-only run must not leave new certificates behind. Prechecks don't need the CAs
    // YBA would generate: only user-supplied CustomCertHostPath certs are checked on nodes.
    boolean createCerts = !requestParams.isRunOnlyPrechecks();

    if (requestParams.enableNodeToNodeEncrypt) {
      // Setting the rootCA to the already existing rootCA as we do not
      // support root certificate rotation through TLS upgrade.
      // There is a check for different new and existing root cert already.
      if (universeDetails.rootCA == null) {
        // Create self-signed rootCA in case it is not provided by the user
        if (requestParams.rootCA == null && createCerts) {
          requestParams.rootCA =
              certificateHelper.createRootCA(
                  runtimeConfigFactory.staticApplicationConf(),
                  universeDetails.nodePrefix,
                  customer.getUuid());
        }
      } else {
        // If certificate already present then use the same as upgrade cannot rotate certs
        requestParams.rootCA = universeDetails.rootCA;
      }
    }

    if (requestParams.enableClientToNodeEncrypt) {
      // Setting the ClientRootCA to the already existing clientRootCA as we do not
      // support root certificate rotation through TLS upgrade.
      // There is a check for different new and existing root cert already.
      if (universeDetails.getClientRootCA() == null) {
        if (requestParams.getClientRootCA() == null) {
          if (requestParams.rootCA != null && requestParams.rootAndClientRootCASame) {
            // Setting ClientRootCA to RootCA in case rootAndClientRootCA is true
            requestParams.setClientRootCA(requestParams.rootCA);
          } else if (createCerts) {
            // Create self-signed clientRootCA in case it is not provided by the user
            // and rootCA and clientRootCA needs to be different
            requestParams.setClientRootCA(
                certificateHelper.createClientRootCA(
                    runtimeConfigFactory.staticApplicationConf(),
                    universeDetails.nodePrefix,
                    customer.getUuid()));
          }
        }
      }

      // Setting rootCA to ClientRootCA in case node to node encryption is disabled.
      // This is necessary to set to ensure backward compatibility as existing parts of
      // codebase uses rootCA for Client to Node Encryption
      if (requestParams.rootCA == null && requestParams.rootAndClientRootCASame) {
        requestParams.rootCA = requestParams.getClientRootCA();
      }

      // Generate client certs if rootAndClientRootCASame is true and rootCA is self-signed.
      // This is there only for legacy support, no need if rootCA and clientRootCA are different.
      if (requestParams.rootAndClientRootCASame && createCerts) {
        CertificateInfo cert = CertificateInfo.get(requestParams.rootCA);
        if (cert.getCertType() == CertConfigType.SelfSigned
            || cert.getCertType() == CertConfigType.HashicorpVault) {
          CertificateHelper.createClientCertificate(
              runtimeConfigFactory.staticApplicationConf(),
              customer.getUuid(),
              requestParams.rootCA);
        }
      }
    }

    String typeName = generateTypeName(userIntent, requestParams);

    return submitUpgradeTask(
        Util.isKubernetesBasedUniverse(universe)
            ? TaskType.TlsToggleKubernetes
            : TaskType.TlsToggle,
        CustomerTask.TaskType.TlsToggle,
        requestParams,
        customer,
        universe,
        typeName);
  }

  public UUID upgradeVMImage(
      VMImageUpgradeParams requestParams, Customer customer, Universe universe) {
    // Verify request params
    requestParams.verifyParams(universe, true);
    return submitUpgradeTask(
        TaskType.VMImageUpgrade,
        CustomerTask.TaskType.VMImageUpgrade,
        requestParams,
        customer,
        universe);
  }

  public UUID upgradeSystemd(
      SystemdUpgradeParams requestParams, Customer customer, Universe universe) {
    // Verify request params
    requestParams.verifyParams(universe, true);

    return submitUpgradeTask(
        TaskType.SystemdUpgrade,
        CustomerTask.TaskType.SystemdUpgrade,
        requestParams,
        customer,
        universe);
  }

  public UUID rebootUniverse(
      UpgradeTaskParams requestParams, Customer customer, Universe universe) {
    // Verify request params
    requestParams.verifyParams(universe, true);

    return submitUpgradeTask(
        TaskType.RebootUniverse,
        CustomerTask.TaskType.RebootUniverse,
        requestParams,
        customer,
        universe);
  }

  public UUID provisionUniverseNodes(
      ProvisionUniverseNodesParams requestParams, Customer customer, Universe universe) {
    requestParams.verifyParams(universe, true);
    return submitUpgradeTask(
        TaskType.ProvisionUniverseNodes,
        CustomerTask.TaskType.ProvisionUniverseNodes,
        requestParams,
        customer,
        universe);
  }

  public SoftwareUpgradeInfoResponse softwareUpgradeInfo(
      UUID customerUUID, UUID universeUUID, SoftwareUpgradeInfoRequest request) {
    Customer.getOrBadRequest(customerUUID);
    Universe universe = Universe.getOrBadRequest(universeUUID);
    String currentVersion =
        universe.getUniverseDetails().getPrimaryCluster().userIntent.ybSoftwareVersion;
    String newVersion = request.getYbSoftwareVersion();
    if (!CommonUtils.isReleaseEqualOrAfter(Util.YBDB_ROLLBACK_DB_VERSION, currentVersion)
        || !CommonUtils.isReleaseEqualOrAfter(Util.YBDB_ROLLBACK_DB_VERSION, newVersion)) {
      throw new PlatformServiceException(
          BAD_REQUEST, "No software upgrade info available for this universe");
    }
    SoftwareUpgradeInfoResponse response = new SoftwareUpgradeInfoResponse();
    try {
      response.setFinalizeRequired(autoFlagUtil.upgradeRequireFinalize(currentVersion, newVersion));
      response.setYsqlMajorVersionUpgrade(
          softwareUpgradeHelper.isYsqlMajorVersionUpgradeRequired(
              universe, currentVersion, newVersion));
    } catch (IOException e) {
      log.error("Error: ", e);
      throw new PlatformServiceException(
          INTERNAL_SERVER_ERROR, "Error while checking auto-finalize for upgrade.");
    }
    return response;
  }

  public FinalizeUpgradeInfoResponse finalizeUpgradeInfo(UUID customerUUID, UUID universeUUID) {
    Customer.getOrBadRequest(customerUUID);
    Universe universe = Universe.getOrBadRequest(universeUUID);
    FinalizeUpgradeInfoResponse response = new FinalizeUpgradeInfoResponse();
    if (!CommonUtils.isReleaseEqualOrAfter(
        Util.YBDB_ROLLBACK_DB_VERSION,
        universe.getUniverseDetails().getPrimaryCluster().userIntent.ybSoftwareVersion)) {
      throw new PlatformServiceException(
          BAD_REQUEST, "No finalize upgrade info available for this universe");
    }
    try {
      List<FinalizeUpgradeInfoResponse.ImpactedXClusterConnectedUniverse> impactedUniverses =
          new ArrayList<>();
      for (UUID uuid :
          xClusterUniverseService.getXClusterTargetUniverseSetToBeImpactedWithUpgradeFinalize(
              universe)) {
        Universe univ = Universe.getOrBadRequest(uuid);
        FinalizeUpgradeInfoResponse.ImpactedXClusterConnectedUniverse details =
            new FinalizeUpgradeInfoResponse.ImpactedXClusterConnectedUniverse();
        details.universeUUID = uuid;
        details.universeName = univ.getName();
        details.ybSoftwareVersion =
            univ.getUniverseDetails().getPrimaryCluster().userIntent.ybSoftwareVersion;
        impactedUniverses.add(details);
      }
      response.setImpactedXClusterConnectedUniverse(impactedUniverses);
    } catch (IOException e) {
      log.error("Error: ", e);
      throw new PlatformServiceException(
          INTERNAL_SERVER_ERROR, "Error while fetching impacted xCluster connected universe set.");
    }
    return response;
  }

  private UUID submitUpgradeTask(
      TaskType taskType,
      CustomerTask.TaskType customerTaskType,
      UpgradeTaskParams upgradeTaskParams,
      Customer customer,
      Universe universe) {
    return submitUpgradeTask(
        taskType, customerTaskType, upgradeTaskParams, customer, universe, null);
  }

  private UUID submitUpgradeTask(
      TaskType taskType,
      CustomerTask.TaskType customerTaskType,
      UpgradeTaskParams upgradeTaskParams,
      Customer customer,
      Universe universe,
      String customTaskName) {
    customTaskName =
        CustomerTaskManager.getCustomTaskName(customerTaskType, upgradeTaskParams, customTaskName);
    UUID taskUUID = commissioner.submit(taskType, upgradeTaskParams);
    log.info(
        "Submitted {} for {} : {}, task uuid = {}.",
        taskType,
        universe.getUniverseUUID(),
        universe.getName(),
        taskUUID);

    CustomerTask.create(
        customer,
        universe.getUniverseUUID(),
        taskUUID,
        CustomerTask.TargetType.Universe,
        customerTaskType,
        universe.getName(),
        customTaskName);
    log.info(
        "Saved task uuid {} in customer tasks table for universe {} : {}.",
        taskUUID,
        universe.getUniverseUUID(),
        universe.getName());
    return taskUUID;
  }

  private void checkHelmChartExists(String ybSoftwareVersion) {
    try {
      kubernetesManagerFactory.getManager().getHelmPackagePath(ybSoftwareVersion);
    } catch (RuntimeException e) {
      throw new PlatformServiceException(BAD_REQUEST, e.getMessage());
    }
  }

  @VisibleForTesting
  static String generateTypeName(UserIntent userIntent, TlsToggleParams requestParams) {
    String baseTaskName = "TLS Toggle ";
    Boolean clientToNode =
        (userIntent.enableClientToNodeEncrypt == requestParams.enableClientToNodeEncrypt)
            ? null
            : requestParams.enableClientToNodeEncrypt;
    Boolean nodeToNode =
        (userIntent.enableNodeToNodeEncrypt == requestParams.enableNodeToNodeEncrypt)
            ? null
            : requestParams.enableNodeToNodeEncrypt;
    if (clientToNode != null && nodeToNode != null && !clientToNode.equals(nodeToNode)) {
      // one is off, other is on
      baseTaskName += "Client " + booleanToStr(clientToNode) + " Node " + booleanToStr(nodeToNode);
    } else {
      baseTaskName += booleanToStr(clientToNode == null ? nodeToNode : clientToNode);
    }
    return baseTaskName;
  }

  public UUID updateProxyConfig(
      ProxyConfigUpdateParams requestParams, Customer customer, Universe universe) {
    // Verify request params
    requestParams.verifyParams(universe, true);
    return submitUpgradeTask(
        TaskType.UpdateProxyConfig,
        CustomerTask.TaskType.UpdateProxyConfig,
        requestParams,
        customer,
        universe);
  }

  public UUID kubernetesToggleImmutableYbc(
      KubernetesToggleImmutableYbcParams requestParams, Customer customer, Universe universe) {
    requestParams.verifyParams(universe, true);
    return submitUpgradeTask(
        TaskType.KubernetesToggleImmutableYbc,
        CustomerTask.TaskType.KubernetesToggleImmutableYbc,
        requestParams,
        customer,
        universe);
  }

  private static String booleanToStr(boolean toggle) {
    return toggle ? "ON" : "OFF";
  }

  private void ensureCanaryUpgradeEnabled(Universe universe) {
    if (!Boolean.TRUE.equals(
        confGetter.getConfForScope(universe, UniverseConfKeys.enableCanaryUpgrade))) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          "Canary upgrade is disabled for this universe. Enable yb.upgrade.enable_canary_upgrade"
              + " to use canary or resume canary APIs.");
    }
  }

  /**
   * Resumes a paused canary software upgrade task. Deletes child {@link TaskInfo} rows with {@code
   * position} strictly greater than the last successful subtask (preview tail from the paused
   * segment), then re-submits the same parent task UUID so execution continues with fresh subtasks
   * for the remaining work.
   */
  public UUID resumeCanarySoftwareUpgrade(UUID customerUUID, UUID universeUUID, UUID taskUUID) {
    Customer.getOrBadRequest(customerUUID);
    Universe universe = Universe.getOrBadRequest(universeUUID);
    ensureCanaryUpgradeEnabled(universe);
    TaskInfo taskInfo = TaskInfo.getOrBadRequest(taskUUID);
    if (taskInfo.getTaskState() != TaskInfo.State.Paused) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          "Task is not in Paused state. Only paused canary upgrade tasks can be resumed.");
    }
    TaskType taskType = taskInfo.getTaskType();
    if (taskType != TaskType.SoftwareUpgradeYB
        && taskType != TaskType.SoftwareKubernetesUpgradeYB) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          "Task is not a software upgrade task. Only SoftwareUpgradeYB or"
              + " SoftwareKubernetesUpgradeYB can be resumed.");
    }
    SoftwareUpgradeParams params =
        Json.fromJson(taskInfo.getTaskParams(), SoftwareUpgradeParams.class);
    if (!universeUUID.equals(params.getUniverseUUID())) {
      throw new PlatformServiceException(
          BAD_REQUEST, "Task does not belong to the specified universe.");
    }
    if (universe.getUniverseDetails().softwareUpgradeState
        != UniverseDefinitionTaskParams.SoftwareUpgradeState.Paused) {
      throw new PlatformServiceException(
          BAD_REQUEST, "Universe is not in Paused software upgrade state.");
    }
    UniverseDefinitionTaskParams details = universe.getUniverseDetails();
    if (!taskUUID.equals(details.placementModificationTaskUuid)) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          "Task does not match the universe's paused canary upgrade"
              + " (placementModificationTaskUuid).");
    }
    TaskInfo.deleteChildrenAfterMaxSuccessPosition(taskUUID);
    log.info(
        "Cleared preview subtask rows past max-success position before resuming canary upgrade {}",
        taskUUID);
    params.setPreviousTaskUUID(taskUUID);
    params.expectedUniverseVersion = -1;
    UUID newTaskUUID = commissioner.submit(taskType, params, taskUUID);
    CustomerTask customerTask = CustomerTask.findByTaskUUID(taskUUID);
    if (customerTask != null) {
      customerTask.updateTaskUUID(newTaskUUID);
      customerTask.resetCompletionTime();
    }
    log.info(
        "Resumed canary software upgrade task {} (new task {}) for universe {}.",
        taskUUID,
        newTaskUUID,
        universe.getUniverseUUID());
    return newTaskUUID;
  }

  public UUID submitExportTelemetryConfigs(
      ExportTelemetryConfigParams params, Customer customer, Universe universe) {
    params.setUniverseUUID(universe.getUniverseUUID());
    if (params.expectedUniverseVersion == null) {
      params.expectedUniverseVersion = universe.getVersion();
    }
    // Record which telemetry config sections this task is actually changing, so the UI can show
    // accurate per-type status on the telemetry cards. The request body carries the full desired
    // state for all sections (null section == disabled), so we diff it against the currently
    // stored config rather than infer from the request alone.
    List<ExportType> modifiedExportTypes = computeModifiedExportTypes(params, universe);
    params.setModifiedExportTypes(modifiedExportTypes);
    boolean isKubernetes = Util.isKubernetesBasedUniverse(universe);
    // Collector-only fast path: when every changed section is handled entirely by the otel
    // collector (metrics, master logs) and no gflag-bearing section (audit/query logs) changed,
    // skip the yb-master/yb-tserver rolling restart. ManageOtelCollector reconfigures the collector
    // independently, so the DB processes do not need to bounce. Honoured only when the caller did
    // not explicitly request an upgrade option. Scoped to non-K8s for now; on K8s the collector is
    // a sidecar container that may require a pod roll (handled when master logs land on K8s).
    if (!isKubernetes
        && !params.isUpgradeOptionExplicitlySet()
        && !modifiedExportTypes.isEmpty()
        && modifiedExportTypes.stream().noneMatch(ExportType::requiresDbRestart)) {
      params.upgradeOption = UpgradeTaskParams.UpgradeOption.NON_RESTART_UPGRADE;
    }
    params.verifyParams(universe, true);
    TaskType taskType =
        isKubernetes
            ? TaskType.KubernetesConfigureExportTelemetryConfig
            : TaskType.ConfigureExportTelemetryConfig;
    return submitUpgradeTask(
        taskType, CustomerTask.TaskType.ConfigureExportTelemetryConfig, params, customer, universe);
  }

  /**
   * Diffs the requested telemetry config (in {@code params}) against the currently configured one
   * and returns the sections that differ. The current config is read from the {@link
   * ExportTelemetryConfig} table (the source of truth); when no row exists yet (first-time config
   * or legacy universe) it falls back to the synced copies in the primary cluster userIntent.
   */
  private List<ExportType> computeModifiedExportTypes(
      ExportTelemetryConfigParams params, Universe universe) {
    return TelemetryConfig.diff(
        params.getTelemetryConfig(), OtelCollectorUtil.getCurrentTelemetryConfig(universe));
  }
}
