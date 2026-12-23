/*
 * Copyright 2019 YugabyteDB, Inc. and Contributors
 *
 * Licensed under the Polyform Free Trial License 1.0.0 (the "License"); you
 * may not use this file except in compliance with the License. You
 * may obtain a copy of the License at
 *
 *     https://github.com/YugaByte/yugabyte-db/blob/master/licenses/POLYFORM-FREE-TRIAL-LICENSE-1.0.0.txt
 */

package com.yugabyte.yw.commissioner.tasks.subtasks;

import static play.mvc.Http.Status.BAD_REQUEST;

import com.fasterxml.jackson.databind.JsonNode;
import com.fasterxml.jackson.databind.ObjectMapper;
import com.fasterxml.jackson.databind.node.ObjectNode;
import com.google.common.annotations.VisibleForTesting;
import com.google.common.collect.ImmutableMap;
import com.google.inject.Inject;
import com.nimbusds.oauth2.sdk.util.MapUtils;
import com.yugabyte.operator.OperatorConfig;
import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.commissioner.UserTaskDetails;
import com.yugabyte.yw.commissioner.tasks.UniverseTaskBase;
import com.yugabyte.yw.commissioner.tasks.XClusterConfigTaskBase;
import com.yugabyte.yw.common.FileHelperService;
import com.yugabyte.yw.common.KubernetesManagerFactory;
import com.yugabyte.yw.common.KubernetesUtil;
import com.yugabyte.yw.common.PlacementInfoUtil;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.ProviderInitializer;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.aeon.AeonMetricsExport;
import com.yugabyte.yw.common.audit.otel.OtelCollectorConfigGenerator;
import com.yugabyte.yw.common.audit.otel.OtelCollectorUtil;
import com.yugabyte.yw.common.backuprestore.ybc.YbcManager;
import com.yugabyte.yw.common.certmgmt.CertConfigType;
import com.yugabyte.yw.common.certmgmt.CertificateDetails;
import com.yugabyte.yw.common.certmgmt.CertificateHelper;
import com.yugabyte.yw.common.certmgmt.EncryptionInTransitUtil;
import com.yugabyte.yw.common.certmgmt.RpcClientCert;
import com.yugabyte.yw.common.certmgmt.providers.CertificateProviderInterface;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.common.export.TelemetryConfig;
import com.yugabyte.yw.common.gflags.GFlagsUtil;
import com.yugabyte.yw.common.helm.HelmUtils;
import com.yugabyte.yw.common.helm.PgDataOwnershipPostRenderer;
import com.yugabyte.yw.common.yaml.SkipNullRepresenter;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.ExposingServiceState;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.forms.UniverseTaskParams;
import com.yugabyte.yw.models.AeonIntegration;
import com.yugabyte.yw.models.AvailabilityZone;
import com.yugabyte.yw.models.CertificateInfo;
import com.yugabyte.yw.models.InstanceType;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Region;
import com.yugabyte.yw.models.Schedule;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.CloudInfoInterface;
import com.yugabyte.yw.models.helpers.DeviceInfo;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.PlacementInfo;
import com.yugabyte.yw.models.helpers.PlacementInfo.PlacementAZ;
import com.yugabyte.yw.models.helpers.UpgradeDetails;
import com.yugabyte.yw.models.helpers.UpgradeDetails.YsqlMajorVersionUpgradeState;
import com.yugabyte.yw.models.helpers.aeon.AeonIngestKey;
import com.yugabyte.yw.models.helpers.provider.region.WellKnownIssuerKind;
import io.fabric8.kubernetes.api.model.Pod;
import io.fabric8.kubernetes.api.model.Service;
import java.io.BufferedWriter;
import java.io.FileWriter;
import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.Path;
import java.time.Duration;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Base64;
import java.util.Collections;
import java.util.HashMap;
import java.util.HashSet;
import java.util.Iterator;
import java.util.List;
import java.util.Map;
import java.util.Map.Entry;
import java.util.Objects;
import java.util.Optional;
import java.util.Set;
import java.util.UUID;
import java.util.concurrent.CancellationException;
import java.util.regex.Pattern;
import java.util.stream.Collectors;
import javax.annotation.Nullable;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.collections4.CollectionUtils;
import org.apache.commons.lang3.StringUtils;
import org.bouncycastle.asn1.x509.GeneralName;
import org.yaml.snakeyaml.Yaml;
import play.libs.Json;

@Slf4j
public class KubernetesCommandExecutor extends UniverseTaskBase {

  private static final List<CommandType> skipNamespaceCommands =
      Arrays.asList(CommandType.POD_INFO, CommandType.COPY_PACKAGE, CommandType.YBC_ACTION);

  public static final int DEFAULT_YSQL_SERVER_RPC_PORT = 5433;
  public static final int DEFAULT_INTERNAL_YSQL_SERVER_RPC_PORT = 6433;

  public enum CommandType {
    CREATE_NAMESPACE,
    APPLY_SECRET,
    HELM_INIT,
    HELM_INSTALL,
    HELM_UPGRADE,
    // TODO(bhavin192): should we just deprecate this? It is not used
    // anywhere in the code, and we use Helm operations to modify the
    // number of TServer nodes. The code which was using it has been
    // removed 3 years back in
    // 6c757362e4ba55921963e34c01e382f48843d959.
    UPDATE_NUM_NODES,
    HELM_DELETE,
    VOLUME_DELETE,
    VOLUME_DELETE_SHELL_MODE_MASTER,
    NAMESPACE_DELETE,
    POD_DELETE,
    DELETE_ALL_SERVER_TYPE_PODS,
    POD_INFO,
    STS_DELETE,
    PVC_EXPAND_SIZE,
    COPY_PACKAGE,
    YBC_ACTION,
    NAMESPACED_SVC_DELETE,
    PAUSE_AZ,
    RESUME_AZ,
    // The following flag is deprecated.
    INIT_YSQL;

    public String getSubTaskGroupName() {
      switch (this) {
        case CREATE_NAMESPACE:
          return UserTaskDetails.SubTaskGroupType.CreateNamespace.name();
        case APPLY_SECRET:
          return UserTaskDetails.SubTaskGroupType.ApplySecret.name();
        case HELM_INSTALL:
          return UserTaskDetails.SubTaskGroupType.HelmInstall.name();
        case HELM_UPGRADE:
          return UserTaskDetails.SubTaskGroupType.HelmUpgrade.name();
        case UPDATE_NUM_NODES:
          return UserTaskDetails.SubTaskGroupType.UpdateNumNodes.name();
        case HELM_DELETE:
          return UserTaskDetails.SubTaskGroupType.HelmDelete.name();
        case VOLUME_DELETE_SHELL_MODE_MASTER:
          return UserTaskDetails.SubTaskGroupType.KubernetesVolumeDeleteMasterShellMode.name();
        case VOLUME_DELETE:
          return UserTaskDetails.SubTaskGroupType.KubernetesVolumeDelete.name();
        case NAMESPACE_DELETE:
          return UserTaskDetails.SubTaskGroupType.KubernetesNamespaceDelete.name();
        case POD_DELETE:
          return UserTaskDetails.SubTaskGroupType.RebootingNode.name();
        case DELETE_ALL_SERVER_TYPE_PODS:
          return UserTaskDetails.SubTaskGroupType.DeleteAllServerTypePods.name();
        case POD_INFO:
          return UserTaskDetails.SubTaskGroupType.KubernetesPodInfo.name();
        case COPY_PACKAGE:
          return UserTaskDetails.SubTaskGroupType.KubernetesCopyPackage.name();
        case YBC_ACTION:
          return UserTaskDetails.SubTaskGroupType.KubernetesYbcAction.name();
        case INIT_YSQL:
          return UserTaskDetails.SubTaskGroupType.KubernetesInitYSQL.name();
        case STS_DELETE:
        case PVC_EXPAND_SIZE:
          return UserTaskDetails.SubTaskGroupType.ResizingDisk.name();
        case NAMESPACED_SVC_DELETE:
          return UserTaskDetails.SubTaskGroupType.KubernetesNamespacedServiceDelete.name();
      }
      return null;
    }
  }

  public enum UpdateStrategy {
    RollingUpdate("RollingUpdate"),
    OnDelete("OnDelete");

    public final String value;

    UpdateStrategy(String value) {
      this.value = value;
    }

    public String toString() {
      return this.value;
    }
  }

  private final KubernetesManagerFactory kubernetesManagerFactory;
  private final FileHelperService fileHelperService;
  private final YbcManager ybcManager;
  private final OtelCollectorConfigGenerator otelCollectorConfigGenerator;
  private final PgDataOwnershipPostRenderer pgDataOwnershipPostRenderer;
  private final AeonMetricsExport aeonMetricsExport;

  @Inject
  protected KubernetesCommandExecutor(
      BaseTaskDependencies baseTaskDependencies,
      KubernetesManagerFactory kubernetesManagerFactory,
      FileHelperService fileHelperService,
      YbcManager ybcManager,
      OtelCollectorConfigGenerator otelCollectorConfigGenerator,
      PgDataOwnershipPostRenderer pgDataOwnershipPostRenderer,
      AeonMetricsExport aeonMetricsExport) {
    super(baseTaskDependencies);
    this.kubernetesManagerFactory = kubernetesManagerFactory;
    this.fileHelperService = fileHelperService;
    this.ybcManager = ybcManager;
    this.otelCollectorConfigGenerator = otelCollectorConfigGenerator;
    this.pgDataOwnershipPostRenderer = pgDataOwnershipPostRenderer;
    this.aeonMetricsExport = aeonMetricsExport;
  }

  static final Pattern nodeNamePattern = Pattern.compile(".*-n(\\d+)+");

  // Added constant to compute CPU burst limit
  static final double burstVal = 1.2;

  public static class Params extends UniverseTaskParams {
    public UUID providerUUID;
    // False makes helm install and upgrade return without waiting for every pod to be Ready.
    public boolean waitForReady = true;
    public String universeName;
    // universe details from user task params used to generate helm overrides
    public UniverseDefinitionTaskParams universeDetails;
    // Universe config is used for generating helm overrides.
    public Map<String, String> universeConfig;
    public CommandType commandType;
    public String helmReleaseName;
    // VOLUME_DELETE only: the releases whose storage is deleted, in place of helmReleaseName.
    public Set<String> helmReleaseNames;
    // VOLUME_DELETE only: a failed delete is logged and skipped.
    public boolean isForceDelete;
    public String namespace;
    // Helm naming style of the release this command acts on, for a task that changes an old-style
    // and a new-style release of the same universe. Null: the universe's naming style.
    public Boolean newNamingStyle = null;
    // POD_INFO only: list the pods of both the old-style and the new-style release of each AZ.
    public boolean podInfoBothNamingStyles = false;
    public boolean isReadOnlyCluster;
    public String ybSoftwareVersion = null;
    public UUID rootCA = null;
    public ServerType serverType = ServerType.EITHER;
    public int tserverPartition = 0;
    public int masterPartition = 0;
    public Map<String, Object> universeOverrides;
    public Map<String, Object> azOverrides;
    public String podName;
    public String serviceName;
    public String newDiskSize;
    public YsqlMajorVersionUpgradeState ysqlMajorVersionUpgradeState;
    // If true, we'll use the existing server cert instead of a new one. Used for cert-manager cert
    // rotate task.
    public boolean useExistingServerCert = false;

    // Master addresses in multi-az case (to have control over different deployments).
    public String masterAddresses = null;

    // PlacementInfo to correctly set the placement details on the servers at start
    // as well as to control the replicas for each deployment.
    public PlacementInfo placementInfo = null;

    // RollingUpdate vs OnDelete upgrade strategy for K8s statefulset.
    public UpdateStrategy updateStrategy = KubernetesCommandExecutor.UpdateStrategy.RollingUpdate;

    // The target cluster's config.
    public Map<String, String> config = null;

    // YBC server name (NodeDetails.nodeName at the time this params was built).
    // Kept for backward compatibility and for logging (getTaskDetails). Prefer
    // resolving the target NodeDetails via {@link #nodeUuid} below, which stays
    // stable across processNodeInfo re-runs even when nodeName changes (e.g.
    // after a provider mod that flips PlacementInfoUtil.isMultiAZ(provider)).
    public String ybcServerName = null;
    // Stable NodeDetails identifier used by COPY_PACKAGE / YBC_ACTION lookups.
    // Populated alongside ybcServerName by callers in UniverseTaskBase. When
    // set, the subtask resolves the node by UUID first and only falls back to
    // ybcServerName for legacy subtasks queued before this field existed.
    public UUID nodeUuid = null;
    public Map<String, String> ybcGflags = new HashMap<>();
    public String command = null;
    public String azCode = null;
    public String pvcName = null;
    // VOLUME_DELETE_SHELL_MODE_MASTER: pods of serverType that keep their PVCs.
    public int newPlacementAzMasterCount = 0;
    public Map<ServerType, String> previousGflagsChecksumMap = new HashMap<>();
    public boolean usePreviousGflagsChecksum = false;
    public String previousCertChecksum = null;
    public boolean usePreviousCertChecksum = false;
    public boolean createNamespacedService = false;
    public Set<String> deleteServiceNames;
    // Telemetry export state to render into the otel collector overrides, populated via
    // KubernetesTaskBase.getDesiredTelemetryConfig: the persisted export_telemetry_config row for
    // regular helm flows, or the desired state while the export-telemetry configure task runs.
    // When null (no persisted row yet), helm overrides render no telemetry export.
    public TelemetryConfig telemetryConfig = null;
    // Only set false for create universe case initially
    public boolean masterJoinExistingCluster = true;

    // For full move case
    public boolean useNewMasterDeviceInfo = false;
    public boolean useNewTserverDeviceInfo = false;
    public FullMoveParams fullMoveParams = null;
    // Use if populated
    public Integer oldTsDiskSize, oldMasterDiskSize;
    public boolean reconcilePgDataOwnershipToRoot = false;

    public String getTaskDetails() {
      String details = String.format("Command: %s", commandType);
      switch (commandType) {
        case CREATE_NAMESPACE:
        case APPLY_SECRET:
          details += String.format(", Namespace: %s", namespace);
          break;
        case HELM_INIT:
        case HELM_INSTALL:
        case HELM_UPGRADE:
        case HELM_DELETE:
          details += String.format(", Helm Release: %s, Namespace: %s", helmReleaseName, namespace);
          break;
        case COPY_PACKAGE:
          details += String.format(", YBC Server: %s", ybcServerName);
          break;
        case YBC_ACTION:
          details += String.format(", action: %s, YBC Server: %s", command, ybcServerName);
          break;
        default:
          break;
      }
      return details;
    }
  }

  // A full move counts the new StatefulSet's masters. Read replicas never run masters.
  static boolean releaseHasMasters(
      boolean isReadOnlyCluster, int masterReplicas, FullMoveParams fullMoveParams) {
    if (isReadOnlyCluster) {
      return false;
    }
    return masterReplicas > 0 || (fullMoveParams != null && fullMoveParams.masterReplicas > 0);
  }

  public static class FullMoveParams {
    public int tsReplicas = 0;
    public int masterReplicas = 0;
    public int tsPartition = 0;
    public int masterPartition = 0;
    public int tsStsStartIndex = 0, tsStsEndIndex = 0;
    public int masterStsStartIndex = 0, masterStsEndIndex = 0;
  }

  protected KubernetesCommandExecutor.Params taskParams() {
    return (KubernetesCommandExecutor.Params) taskParams;
  }

  @Override
  public String getName() {
    return super.getName() + "(" + taskParams().getTaskDetails() + ")";
  }

  protected Map<String, String> getConfig() {
    // In case no config is provided, assume it is at the provider level
    // (for backwards compatibility).
    Map<String, String> config = taskParams().config;
    if (config == null) {
      Provider provider = Provider.getOrBadRequest(taskParams().providerUUID);
      config = CloudInfoInterface.fetchEnvVars(provider);
    }
    return config;
  }

  public static String getPodCommandDateKey(String podName, CommandType commandType) {
    return podName + "_" + commandType + "_started";
  }

  /**
   * Resolves the target NodeDetails for COPY_PACKAGE / YBC_ACTION subtasks.
   *
   * <p>Prefers a lookup by the stable {@link Params#nodeUuid} so it survives a rename of {@link
   * NodeDetails#nodeName} between subtask queuing and execution (for example, a provider edit that
   * adds a region flips {@code PlacementInfoUtil.isMultiAZ(provider)} to true, which causes {@code
   * processNodeInfo} to rebuild the node set with new names). Falls back to {@link
   * Params#ybcServerName} for backward compatibility with subtasks queued before {@code nodeUuid}
   * was populated. May return {@code null} if neither lookup succeeds; callers are expected to
   * handle that as they did before this helper existed.
   */
  private NodeDetails resolveTargetNode(Universe universe) {
    if (taskParams().nodeUuid != null) {
      NodeDetails byUuid = universe.getNodeByUuid(taskParams().nodeUuid);
      if (byUuid != null) {
        return byUuid;
      }
    }
    return universe.getNode(taskParams().ybcServerName);
  }

  @Override
  public void run() {
    if (getTaskUUID() != null) {
      putDateIntoCache(getPodCommandDateKey(taskParams().podName, taskParams().commandType));
    }
    String overridesFile;

    Map<String, String> config;
    if (taskParams().commandType.equals(CommandType.COPY_PACKAGE)
        || taskParams().commandType.equals(CommandType.YBC_ACTION)) {
      Universe universe = Universe.getOrBadRequest(taskParams().getUniverseUUID());
      PlacementInfo pi = taskParams().placementInfo;
      if (pi == null) {
        if (taskParams().isReadOnlyCluster) {
          pi = universe.getUniverseDetails().getReadOnlyClusters().get(0).placementInfo;
        } else {
          pi = universe.getUniverseDetails().getPrimaryCluster().placementInfo;
        }
      }
      NodeDetails targetNode = resolveTargetNode(universe);
      config = null;
      if (targetNode != null) {
        Map<String, Map<String, String>> k8sConfigMap =
            KubernetesUtil.getKubernetesConfigPerPodName(pi, Collections.singleton(targetNode));
        config = k8sConfigMap.get(targetNode.nodeName);
      }
      if (config == null) {
        config = getConfig();
      }
    } else {
      config = getConfig();
    }

    if (!skipNamespaceCommands.contains(taskParams().commandType)
        && taskParams().namespace == null) {
      throw new IllegalArgumentException("namespace can be null only in case of POD_INFO");
    }
    boolean newNamingStyle = false;
    // TODO: add checks for the shell process handler return values.
    switch (taskParams().commandType) {
      case CREATE_NAMESPACE:
        kubernetesManagerFactory
            .getManager()
            .createNamespace(config, taskParams().namespace, getHelmCommonLabels());
        break;
      case APPLY_SECRET:
        String pullSecret = this.getPullSecret();
        if (pullSecret != null) {
          kubernetesManagerFactory
              .getManager()
              .applySecret(config, taskParams().namespace, pullSecret, getHelmCommonLabels());
        } else {
          log.debug("Pull secret is missing, skipping the pull secret creation.");
        }
        break;
      case HELM_INSTALL:
        overridesFile = this.generateHelmOverride();
        if (!taskParams().waitForReady) {
          log.info(
              "Installing release {} without waiting for its pods to be Ready",
              taskParams().helmReleaseName);
        }
        kubernetesManagerFactory
            .getManager()
            .helmInstall(
                taskParams().getUniverseUUID(),
                taskParams().ybSoftwareVersion,
                config,
                taskParams().providerUUID,
                taskParams().helmReleaseName,
                taskParams().namespace,
                overridesFile,
                null /* postRendererPath */,
                taskParams().waitForReady);
        recordAeonPipeline();
        break;
      case HELM_UPGRADE:
        handleHelmUpgradeAutoRecovery();
        overridesFile = this.generateHelmOverride();
        // Only required for specific upgrade rollback task
        PgDataOwnershipPostRenderer.PostRenderer postRenderer =
            maybeCreatePgDataOwnershipPostRenderer(overridesFile);
        if (!taskParams().waitForReady) {
          log.info(
              "Upgrading release {} without waiting for its pods to be Ready",
              taskParams().helmReleaseName);
        }
        try {
          kubernetesManagerFactory
              .getManager()
              .helmUpgrade(
                  taskParams().getUniverseUUID(),
                  taskParams().ybSoftwareVersion,
                  config,
                  taskParams().helmReleaseName,
                  taskParams().namespace,
                  overridesFile,
                  postRenderer != null ? postRenderer.getScriptPath() : null,
                  taskParams().waitForReady);
        } finally {
          if (postRenderer != null) {
            postRenderer.cleanup();
          }
        }
        recordAeonPipeline();
        break;
      case UPDATE_NUM_NODES:
        int numNodes = this.getNumNodes();
        if (numNodes > 0) {
          newNamingStyle =
              newNamingStyle(
                  Universe.getOrBadRequest(taskParams().getUniverseUUID())
                      .getUniverseDetails()
                      .useNewHelmNamingStyle);
          kubernetesManagerFactory
              .getManager()
              .updateNumNodes(
                  config,
                  taskParams().helmReleaseName,
                  taskParams().namespace,
                  numNodes,
                  newNamingStyle);
        }
        break;
      case HELM_DELETE:
        kubernetesManagerFactory
            .getManager()
            .helmDelete(config, taskParams().helmReleaseName, taskParams().namespace);
        break;
      case VOLUME_DELETE_SHELL_MODE_MASTER:
        // Deletes the PVCs no pod of the server type uses; master unless serverType is TSERVER.
        Universe universe = Universe.getOrBadRequest(taskParams().getUniverseUUID());
        String appLabelValue =
            taskParams().serverType == ServerType.TSERVER ? "yb-tserver" : "yb-master";
        kubernetesManagerFactory
            .getManager()
            .deleteUnusedPVCs(
                config,
                taskParams().namespace,
                taskParams().helmReleaseName,
                appLabelValue,
                newNamingStyle(universe.getUniverseDetails().useNewHelmNamingStyle),
                taskParams().newPlacementAzMasterCount, // ReplicaCount to Assert.
                confGetter.getConfForScope(universe, UniverseConfKeys.k8sMasterPvcGcReadyTimeout));
        break;
      case VOLUME_DELETE:
        try {
          kubernetesManagerFactory
              .getManager()
              .deleteStorage(
                  taskParams().getUniverseUUID(),
                  config,
                  CollectionUtils.isNotEmpty(taskParams().helmReleaseNames)
                      ? taskParams().helmReleaseNames
                      : Collections.singleton(taskParams().helmReleaseName),
                  taskParams().namespace);
        } catch (CancellationException e) {
          throw e;
        } catch (RuntimeException e) {
          if (!taskParams().isForceDelete) {
            throw e;
          }
          log.warn(
              "Ignoring error deleting storage in namespace {} due to isForceDelete being set.",
              taskParams().namespace,
              e);
        }
        break;
      case NAMESPACE_DELETE:
        kubernetesManagerFactory.getManager().deleteNamespace(config, taskParams().namespace);
        break;
      case POD_DELETE:
        kubernetesManagerFactory
            .getManager()
            .deletePod(config, taskParams().namespace, taskParams().podName);
        break;
      case NAMESPACED_SVC_DELETE:
        kubernetesManagerFactory
            .getManager()
            .deleteNamespacedService(
                config,
                taskParams().namespace,
                taskParams().universeName,
                taskParams().deleteServiceNames);
        break;
      case DELETE_ALL_SERVER_TYPE_PODS:
        Universe u = Universe.getOrBadRequest(taskParams().getUniverseUUID());
        kubernetesManagerFactory
            .getManager()
            .deleteAllServerTypePods(
                config,
                taskParams().namespace,
                taskParams().serverType,
                taskParams().helmReleaseName,
                newNamingStyle(u.getUniverseDetails().useNewHelmNamingStyle));
        break;
      case POD_INFO:
        processNodeInfo();
        break;
      case STS_DELETE:
        u = Universe.getOrBadRequest(taskParams().getUniverseUUID());
        newNamingStyle = newNamingStyle(u.getUniverseDetails().useNewHelmNamingStyle);
        String appType = taskParams().serverType == ServerType.TSERVER ? "yb-tserver" : "yb-master";
        // Resolve the actual StatefulSet via release name + app type and delete it. The name can
        // carry a non-zero STS index suffix (e.g. after a full move), so the manager fetches the
        // matching StatefulSet(s) and deletes them, ignoring if none are found.
        kubernetesManagerFactory
            .getManager()
            .deleteStatefulSet(
                config,
                taskParams().namespace,
                taskParams().helmReleaseName,
                appType,
                newNamingStyle);
        break;
      case PVC_EXPAND_SIZE:
        try {
          u = Universe.getOrBadRequest(taskParams().getUniverseUUID());
          kubernetesManagerFactory
              .getManager()
              .expandPVC(
                  taskParams().getUniverseUUID(),
                  config,
                  taskParams().namespace,
                  taskParams().helmReleaseName,
                  taskParams().serverType == ServerType.TSERVER
                      ? "yb-tserver"
                      : "yb-master" /* appName */,
                  taskParams().newDiskSize,
                  newNamingStyle(u.getUniverseDetails().useNewHelmNamingStyle));
        } catch (Throwable e) {
          // Ignore exception from the actual expand task and handle it later in
          // KubernetesPostExpansionCheckVolume since we want to run the subsequent task
          // that re-creates the STS, and only then handle any errors.
          log.error("Orginal failure to expand volume: ", e);
        }
        break;
      case COPY_PACKAGE:
        u = Universe.getOrBadRequest(taskParams().getUniverseUUID());
        NodeDetails nodeDetails = resolveTargetNode(u);
        ybcManager.copyYbcPackagesOnK8s(
            config, u, nodeDetails, taskParams().getYbcSoftwareVersion(), taskParams().ybcGflags);
        break;
      case YBC_ACTION:
        u = Universe.getOrBadRequest(taskParams().getUniverseUUID());
        nodeDetails = resolveTargetNode(u);
        List<String> commandArgs =
            Arrays.asList(
                "/bin/bash",
                "-c",
                String.format("/home/yugabyte/tools/k8s_ybc_parent.py %s", taskParams().command));
        ybcManager.performActionOnYbcK8sNode(config, nodeDetails, commandArgs);
        break;
      case PAUSE_AZ:
        newNamingStyle =
            newNamingStyle(
                Universe.getOrBadRequest(taskParams().getUniverseUUID())
                    .getUniverseDetails()
                    .useNewHelmNamingStyle);
        kubernetesManagerFactory
            .getManager()
            .PauseAllPodsInRelease(
                config, taskParams().helmReleaseName, taskParams().namespace, newNamingStyle);

        break;
      case RESUME_AZ:
        kubernetesManagerFactory
            .getManager()
            .helmResume(
                taskParams().getUniverseUUID(),
                taskParams().ybSoftwareVersion,
                config,
                taskParams().helmReleaseName,
                taskParams().namespace);

        break;
    }
  }

  private Map<String, String> getClusterIpForLoadBalancer() {
    PlacementInfo pi = taskParams().placementInfo;

    Map<UUID, Map<String, String>> azToConfig = KubernetesUtil.getConfigPerAZ(pi);

    Map<String, String> serviceToIP = new HashMap<String, String>();

    for (Entry<UUID, Map<String, String>> entry : azToConfig.entrySet()) {
      Map<String, String> config = entry.getValue();

      // TODO(bhavin192): we seem to be iterating over all the AZs
      // here, and still selecting services for only one AZ governed
      // by the taskParams().nodePrefix. Is it even required to
      // iterate in that case?
      List<Service> services =
          kubernetesManagerFactory
              .getManager()
              .getServices(config, taskParams().helmReleaseName, taskParams().namespace);

      services.forEach(
          service -> {
            serviceToIP.put(service.getMetadata().getName(), service.getSpec().getClusterIP());
          });
    }

    return serviceToIP;
  }

  private boolean newNamingStyle(boolean universeNamingStyle) {
    return taskParams().newNamingStyle != null ? taskParams().newNamingStyle : universeNamingStyle;
  }

  /**
   * Whether this is a new-style release of a universe that a naming-style migration hasn't switched
   * yet, in the namespace of the old-style release (see KubernetesUtil.namingStylesShareNamespace).
   * Its pods then also get the old style's app label, which the old release's Services select on,
   * so the Services that clients use serve from them too until the old release is deleted.
   */
  private boolean isNewReleaseInOldNamespace() {
    if (!Boolean.TRUE.equals(taskParams().newNamingStyle)) {
      return false;
    }
    UniverseDefinitionTaskParams details =
        Universe.getOrBadRequest(taskParams().getUniverseUUID()).getUniverseDetails();
    return !details.useNewHelmNamingStyle
        && KubernetesUtil.namingStylesShareNamespace(
            details.nodePrefix,
            taskParams().azCode,
            taskParams().config,
            taskParams().isReadOnlyCluster);
  }

  private void processNodeInfo() {
    ObjectNode pods = Json.newObject();
    Universe u = Universe.getOrBadRequest(taskParams().getUniverseUUID());
    UUID placementUuid =
        taskParams().isReadOnlyCluster
            ? u.getUniverseDetails().getReadOnlyClusters().get(0).uuid
            : u.getUniverseDetails().getPrimaryCluster().uuid;
    PlacementInfo pi = taskParams().placementInfo;
    String universename = taskParams().universeName;
    Map<UUID, Map<String, String>> azToConfig = KubernetesUtil.getConfigPerAZ(pi);
    Map<UUID, String> azToDomain = KubernetesUtil.getDomainPerAZ(pi);
    Provider provider = Provider.get(taskParams().providerUUID);
    boolean isMultiAz = PlacementInfoUtil.isMultiAZ(provider);
    String nodePrefix = u.getUniverseDetails().nodePrefix;
    for (Entry<UUID, Map<String, String>> entry : azToConfig.entrySet()) {
      UUID azUUID = entry.getKey();
      String azName = AvailabilityZone.get(azUUID).getCode();
      String regionName = AvailabilityZone.get(azUUID).getRegion().getCode();
      Map<String, String> config = entry.getValue();

      // Pods of the two releases don't collide on nodeName: a naming-style migration puts the new
      // release at another StatefulSet index.
      List<Boolean> namingStyles =
          taskParams().podInfoBothNamingStyles
              ? List.of(false, true)
              : List.of(newNamingStyle(u.getUniverseDetails().useNewHelmNamingStyle));
      List<Pod> podInfos = new ArrayList<>();
      for (boolean newNamingStyle : namingStyles) {
        String helmReleaseName =
            KubernetesUtil.getHelmReleaseName(
                isMultiAz,
                nodePrefix,
                universename,
                azName,
                taskParams().isReadOnlyCluster,
                newNamingStyle);
        String namespace =
            KubernetesUtil.getKubernetesNamespace(
                isMultiAz,
                nodePrefix,
                azName,
                // TODO(bhavin192): it is not guaranteed that the config
                // we get here is an azConfig.
                config,
                newNamingStyle,
                taskParams().isReadOnlyCluster);
        podInfos.addAll(
            kubernetesManagerFactory.getManager().getPodInfos(config, helmReleaseName, namespace));
      }

      for (Pod podInfo : podInfos) {
        ObjectNode pod = Json.newObject();
        pod.put("startTime", podInfo.getStatus().getStartTime());
        pod.put("status", podInfo.getStatus().getPhase());
        pod.put("az_uuid", azUUID.toString());
        pod.put("az_name", azName);
        pod.put("region_name", regionName);
        String hostname = podInfo.getSpec().getHostname();
        pod.put("hostname", hostname);

        int ybIdx = hostname.lastIndexOf("yb-");
        // The Helm full name is added to all the pods by the Helm
        // chart as a prefix, we are removing the yb-<server>-N part
        // from it. It is blank in case of old naming style.
        pod.put("helmFullNameWithSuffix", hostname.substring(0, ybIdx));
        // We leave out the Helm name prefix from the pod hostname and use the name
        // yb-<server>-N_<az-name> (e.g. yb-master-0_az1) as nodeName in
        // multi-AZ case, yb-<server>-N (e.g. yb-master-0) as nodeName in single-AZ case.
        String nodeName = hostname.substring(ybIdx, hostname.length());
        nodeName = isMultiAz ? String.format("%s_%s", nodeName, azName) : nodeName;

        String podNamespace = podInfo.getMetadata().getNamespace();
        if (StringUtils.isBlank(podNamespace)) {
          throw new IllegalArgumentException(
              "metadata.namespace of pod " + hostname + " is empty. This shouldn't happen");
        }
        pod.put("namespace", podNamespace);

        pods.set(nodeName, pod);
      }
    }

    Universe.UniverseUpdater updater =
        universe -> {
          UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
          Set<NodeDetails> defaultNodes =
              universeDetails.getNodesInCluster(
                  taskParams().isReadOnlyCluster
                      ? universe.getUniverseDetails().getReadOnlyClusters().get(0).uuid
                      : universe.getUniverseDetails().getPrimaryCluster().uuid);
          NodeDetails defaultNode = defaultNodes.iterator().next();
          // Preserve the existing nodeUuid across processNodeInfo re-runs so that
          // subtasks captured by UUID (KubernetesCommandExecutor.Params.nodeUuid)
          // still resolve after a rename (e.g. after a provider mod that flips
          // PlacementInfoUtil.isMultiAZ(provider) - which would rebuild
          // NodeDetails.nodeName from scratch below). Key on the pod hostname,
          // which is derived from the immutable statefulset ordinal + AZ.
          Map<String, UUID> podNameToExistingNodeUuid = new HashMap<>();
          for (NodeDetails existing : defaultNodes) {
            if (existing.cloudInfo != null
                && StringUtils.isNotBlank(existing.cloudInfo.kubernetesPodName)
                && existing.nodeUuid != null) {
              podNameToExistingNodeUuid.put(
                  existing.cloudInfo.kubernetesPodName, existing.nodeUuid);
            }
          }
          Set<NodeDetails> nodeDetailsSet = new HashSet<>();
          Iterator<Map.Entry<String, JsonNode>> iter = pods.fields();
          Map<String, String> azConfig;
          Map<String, String> regionConfig;
          while (iter.hasNext()) {
            NodeDetails nodeDetail = defaultNode.clone();
            Map.Entry<String, JsonNode> pod = iter.next();
            String nodeName = pod.getKey();
            JsonNode podVals = pod.getValue();
            String hostname = podVals.get("hostname").asText();
            String namespace = podVals.get("namespace").asText();
            String helmFullNameWithSuffix = podVals.get("helmFullNameWithSuffix").asText();
            UUID azUUID = UUID.fromString(podVals.get("az_uuid").asText());
            String domain = azToDomain.get(azUUID);
            AvailabilityZone az = AvailabilityZone.getOrBadRequest(azUUID);
            Region region = az.getRegion();
            azConfig = CloudInfoInterface.fetchEnvVars(az);
            regionConfig = CloudInfoInterface.fetchEnvVars(region);
            String podAddressTemplate =
                KubernetesUtil.getK8sPropertyFromConfigOrDefault(
                    null,
                    regionConfig,
                    azConfig,
                    "KUBE_POD_ADDRESS_TEMPLATE",
                    Util.K8S_POD_FQDN_TEMPLATE);
            if (nodeName.contains("master")) {
              nodeDetail.isTserver = false;
              nodeDetail.isMaster = true;
              nodeDetail.dedicatedTo = ServerType.MASTER;
              nodeDetail.cloudInfo.private_ip =
                  KubernetesUtil.formatPodAddress(
                      podAddressTemplate,
                      hostname,
                      helmFullNameWithSuffix + "yb-masters",
                      namespace,
                      domain);
            } else {
              nodeDetail.isMaster = false;
              nodeDetail.isTserver = true;
              nodeDetail.dedicatedTo = ServerType.TSERVER;
              nodeDetail.cloudInfo.private_ip =
                  KubernetesUtil.formatPodAddress(
                      podAddressTemplate,
                      hostname,
                      helmFullNameWithSuffix + "yb-tservers",
                      namespace,
                      domain);
            }
            nodeDetail.cloudInfo.kubernetesNamespace = namespace;
            nodeDetail.cloudInfo.kubernetesPodName = hostname;
            if (isMultiAz) {
              nodeDetail.cloudInfo.az = podVals.get("az_name").asText();
              nodeDetail.cloudInfo.region = podVals.get("region_name").asText();
            }
            if (!confGetter.getGlobalConf(GlobalConfKeys.usek8sCustomResources)) {
              UserIntent userIntent =
                  taskParams().isReadOnlyCluster
                      ? u.getUniverseDetails().getReadOnlyClusters().get(0).userIntent
                      : u.getUniverseDetails().getPrimaryCluster().userIntent;
              nodeDetail.cloudInfo.instance_type = userIntent.getInstanceTypeForNode(nodeDetail);
            }
            nodeDetail.azUuid = azUUID;
            nodeDetail.placementUuid = placementUuid;
            nodeDetail.state = NodeDetails.NodeState.Live;
            // If read cluster is deployed in same AZ as primary, node names will be same. To make
            // them unique, append readonly tag.
            nodeDetail.nodeName =
                taskParams().isReadOnlyCluster
                    ? String.format("%s%s", nodeName, Universe.READONLY)
                    : nodeName;
            // Prefer the previously-assigned UUID so subtask lookups by
            // nodeUuid keep working even after a rename; only generate a fresh
            // one for pods we haven't seen before. Deriving from
            // (universeUuid, initial nodeName) mirrors setCloudNodeUuids for
            // non-K8s clouds - stable and reproducible.
            UUID preservedUuid = podNameToExistingNodeUuid.get(hostname);
            nodeDetail.nodeUuid =
                preservedUuid != null
                    ? preservedUuid
                    : Util.generateNodeUUID(u.getUniverseUUID(), nodeDetail.nodeName);
            nodeDetailsSet.add(nodeDetail);
          }
          // Remove existing cluster nodes and add nodeDetailsSet
          // Don't remove all as we might delete other cluster nodes.
          universeDetails.nodeDetailsSet.removeAll(defaultNodes);
          universeDetails.nodeDetailsSet.addAll(nodeDetailsSet);
          universe.setUniverseDetails(universeDetails);
        };
    saveUniverseDetails(updater);
  }

  // The labels for the namespace and pull secret. placementInfo holds every AZ that deploys into
  // the namespace; subtasks queued before it was set have none, and get no labels.
  private Map<String, String> getHelmCommonLabels() {
    if (taskParams().placementInfo == null) {
      return Collections.emptyMap();
    }
    Universe universe = Universe.getOrBadRequest(taskParams().getUniverseUUID());
    return KubernetesUtil.getHelmCommonLabels(
        universe.getUniverseDetails().getPrimaryCluster().userIntent,
        universe.getConfig(),
        taskParams().placementInfo.azStream().map(az -> az.uuid).collect(Collectors.toList()));
  }

  private String getPullSecret() {
    // Since the pull secret will always be the same across clusters,
    // it is always at the provider level.
    Provider provider = Provider.getOrBadRequest(taskParams().providerUUID);
    if (provider != null) {
      Map<String, String> config = CloudInfoInterface.fetchEnvVars(provider);
      if (config.containsKey("KUBECONFIG_IMAGE_PULL_SECRET_NAME")) {
        return config.get("KUBECONFIG_PULL_SECRET");
      }
    }
    return null;
  }

  private int getNumNodes() {
    Provider provider = Provider.get(taskParams().providerUUID);
    if (provider != null) {
      Universe u = Universe.getOrBadRequest(taskParams().getUniverseUUID());
      UniverseDefinitionTaskParams.UserIntent userIntent =
          u.getUniverseDetails().getPrimaryCluster().userIntent;
      return userIntent.numNodes;
    }
    return -1;
  }

  private void populatePreviousGflagsChecksum(boolean newNamingStyle) {
    if (taskParams().usePreviousGflagsChecksum
        && MapUtils.isEmpty(taskParams().previousGflagsChecksumMap)) {
      taskParams().previousGflagsChecksumMap =
          kubernetesManagerFactory
              .getManager()
              .getServerTypeGflagsChecksumMap(
                  taskParams().namespace,
                  taskParams().helmReleaseName,
                  taskParams().config,
                  newNamingStyle);
    }
  }

  private void populatePreviousCertChecksum() {
    if (taskParams().usePreviousCertChecksum && taskParams().previousCertChecksum == null) {
      taskParams().previousCertChecksum =
          kubernetesManagerFactory
              .getManager()
              .getCertChecksum(
                  taskParams().namespace, taskParams().helmReleaseName, taskParams().config);
    }
  }

  @SuppressWarnings("unchecked")
  private static Map<String, Object> getOrCreateMap(Map<String, Object> parent, String key) {
    Object value = parent.get(key);
    if (!(value instanceof Map)) {
      value = new HashMap<String, Object>();
      parent.put(key, value);
    }
    return (Map<String, Object>) value;
  }

  /**
   * Records the Aeon ingest key and scrape interval the release now has, once helm has written it.
   * The key is in the collector's Secret, whose file the pods' collectors reread, so it counts at
   * once. The interval is in the collector config, which a pod only takes when it is restarted, so
   * it counts once the release's pods are: on install, or at the last step of a rolling upgrade,
   * which releases the tserver partition after the masters have rolled. A non-restart upgrade keeps
   * the tserver partition at the pod count.
   */
  private void recordAeonPipeline() {
    Universe universe = Universe.getOrBadRequest(taskParams().getUniverseUUID());
    Optional<AeonIntegration> integration = aeonMetricsExport.integration(universe);
    UUID keyId =
        integration.flatMap(AeonIntegration::currentKey).map(AeonIngestKey::getId).orElse(null);
    Integer interval = integration.map(AeonIntegration::getMetricsScrapeIntervalSec).orElse(null);
    boolean podsRestarted =
        taskParams().commandType == CommandType.HELM_INSTALL || taskParams().tserverPartition == 0;
    UniverseDefinitionTaskParams details = universe.getUniverseDetails();
    if (Objects.equals(keyId, details.getAeonIngestKeyId())
        && (!podsRestarted || Objects.equals(interval, details.getPaMetricsScrapeIntervalSec()))) {
      return;
    }
    Universe.saveDetails(
        universe.getUniverseUUID(),
        u -> {
          u.getUniverseDetails().setAeonIngestKeyId(keyId);
          if (podsRestarted) {
            u.getUniverseDetails().setPaMetricsScrapeIntervalSec(interval);
          }
        },
        false);
  }

  private String generateHelmOverride() {
    Map<String, Object> overrides = new HashMap<String, Object>();
    Yaml yaml = new Yaml(new SkipNullRepresenter());

    // TODO: decide if the user wants to expose all the services or just master.
    overrides = yaml.load(environment.resourceAsStream("k8s-expose-all.yml"));

    Provider provider = Provider.get(taskParams().providerUUID);
    Map<String, String> config = CloudInfoInterface.fetchEnvVars(provider);
    Map<String, String> azConfig = new HashMap<String, String>();
    Map<String, String> regionConfig = new HashMap<String, String>();

    // Assert that universeDetails is provided to generate helm overrides.
    if (taskParams().universeDetails == null) {
      throw new RuntimeException("Universe details not provided to generate helm overrides");
    }
    UniverseDefinitionTaskParams taskUniverseDetails = taskParams().universeDetails;

    UniverseDefinitionTaskParams.Cluster cluster =
        taskParams().isReadOnlyCluster
            ? taskUniverseDetails.getReadOnlyClusters().get(0)
            : taskUniverseDetails.getPrimaryCluster();
    UniverseDefinitionTaskParams.UserIntent userIntent = cluster.userIntent;

    // TODO Support overriden instance types

    InstanceType instanceType =
        InstanceType.get(provider.getUuid(), userIntent.getBaseInstanceType(provider.getUuid()));
    if (instanceType == null && !confGetter.getGlobalConf(GlobalConfKeys.usek8sCustomResources)) {
      log.info(
          "Config parameter {}", confGetter.getGlobalConf(GlobalConfKeys.usek8sCustomResources));
      log.error(
          "Unable to fetch InstanceType for {}, {}",
          provider.getUuid(),
          userIntent.getBaseInstanceType(provider.getUuid()));
      throw new RuntimeException(
          "Unable to fetch InstanceType "
              + provider.getUuid()
              + ": "
              + userIntent.getBaseInstanceType(provider.getUuid()));
    }

    int numNodes = 0, replicationFactorZone = 0, replicationFactor = 0;
    String placementCloud = null;
    String placementRegion = null;
    String placementZone = null;
    AvailabilityZone azByCode =
        (taskParams().azCode != null)
            ? AvailabilityZone.getByCode(provider, taskParams().azCode)
            : null;

    // This is true always now.
    boolean isMultiAz = (taskParams().masterAddresses != null) ? true : false;

    PlacementInfo pi;
    if (taskParams().isReadOnlyCluster) {
      pi =
          isMultiAz
              ? taskParams().placementInfo
              : taskUniverseDetails.getReadOnlyClusters().get(0).placementInfo;
    } else {
      pi =
          isMultiAz
              ? taskParams().placementInfo
              : taskUniverseDetails.getPrimaryCluster().placementInfo;
    }

    // To maintain backward compatability with old helm charts,
    // for Read cluster we need to pass isMultiAz=true. (By default isMultiAz is set to true as
    // masterAddr is never null at this point).
    // For primary cluster we still have to pass isMultiAz=false for single AZ so that we can create
    // PDB.
    // isMultiAz actually tells us if what we are deploying is partial universe.
    // Ex: If we want to deploy a universe in multiple AZs, each AZ is partial deployment.
    // If we want to deploy universe with both primary and read replicas in only one AZ each cluster
    // deployment is partial universe.
    if (!taskParams().isReadOnlyCluster) {
      isMultiAz = PlacementInfoUtil.isMultiAZ(provider);
    }
    if (pi != null) {
      if (pi.cloudList.size() != 0) {
        PlacementInfo.PlacementCloud cloud = pi.cloudList.get(0);
        placementCloud = cloud.code;
        if (cloud.regionList.size() != 0) {
          PlacementInfo.PlacementRegion region = cloud.regionList.get(0);
          placementRegion = region.code;
          if (region.azList.size() != 0) {
            PlacementInfo.PlacementAZ zone = null;
            if (isMultiAz && taskParams().azCode != null) {
              if (azByCode == null) {
                throw new PlatformServiceException(
                    BAD_REQUEST,
                    String.format("Specified zone code %s does not exist.", taskParams().azCode));
              }
              Optional<PlacementInfo.PlacementAZ> pZone =
                  region.azList.stream()
                      .filter(azs -> azs.uuid.equals(azByCode.getUuid()))
                      .findFirst();
              if (!pZone.isPresent()) {
                throw new PlatformServiceException(
                    BAD_REQUEST,
                    String.format(
                        "Specified zone code %s does not exist in the placement config",
                        taskParams().azCode));
              }
              zone = pZone.get();
              placementZone = taskParams().azCode;
            } else {
              zone = region.azList.get(0);
              placementZone = AvailabilityZone.get(zone.uuid).getCode();
            }
            numNodes = zone.numNodesInAZ;
            replicationFactorZone = zone.replicationFactor;
            replicationFactor = userIntent.replicationFactor;
            Region r = Region.getOrBadRequest(region.uuid);
            regionConfig = CloudInfoInterface.fetchEnvVars(r);
            AvailabilityZone az = AvailabilityZone.getOrBadRequest(zone.uuid);
            azConfig = CloudInfoInterface.fetchEnvVars(az);
          }
        }
      }
    }

    // Fetch universe again for Certs
    // For Certs rotate task, we're updating the certs in the Universe details as a subtask
    Universe universeFromDB = Universe.getOrBadRequest(taskParams().getUniverseUUID());
    UniverseDefinitionTaskParams universeFromDBParams = universeFromDB.getUniverseDetails();
    UserIntent userIntentFromDB =
        taskParams().isReadOnlyCluster
            ? universeFromDBParams.getReadOnlyClusters().get(0).userIntent
            : universeFromDBParams.getPrimaryCluster().userIntent;

    PlacementInfo savedPi =
        taskParams().isReadOnlyCluster
            ? universeFromDBParams.getReadOnlyClusters().get(0).getOverallPlacement()
            : universeFromDBParams.getPrimaryCluster().getOverallPlacement();

    if (taskParams().masterAddresses != null && !taskParams().masterAddresses.isEmpty()) {
      overrides.put("masterAddresses", taskParams().masterAddresses);
    }
    int masterReplicas;
    if (isMultiAz) {
      // Don't want to use the AZ tag on minikube since there are no AZ tags
      if (!environment.isDev()) {
        overrides.put("AZ", placementZone);
      }
      overrides.put("isMultiAz", true);
      if (taskParams().isReadOnlyCluster) {
        masterReplicas = 0;
        overrides.put("replicas", ImmutableMap.of("tserver", numNodes, "master", 0));
      } else {
        masterReplicas = replicationFactorZone;
        overrides.put(
            "replicas",
            ImmutableMap.of(
                "tserver",
                numNodes,
                "master",
                replicationFactorZone,
                "totalMasters",
                replicationFactor));
      }
    } else {
      if (taskParams().isReadOnlyCluster) {
        masterReplicas = 0;
        overrides.put("replicas", ImmutableMap.of("tserver", numNodes, "master", 0));
      } else {
        // During a full move or a naming style migration (newNamingStyle set), the placement has
        // this release's masters, which can differ from the replication factor: an old release
        // scaled down has none.
        masterReplicas =
            taskParams().fullMoveParams != null || taskParams().newNamingStyle != null
                ? replicationFactorZone
                : replicationFactor;
        overrides.put("replicas", ImmutableMap.of("tserver", numNodes, "master", masterReplicas));
      }
    }

    // Override resource request and limit.
    Map<String, Object> tserverResource = new HashMap<>();
    Map<String, Object> tserverLimit = new HashMap<>();
    Map<String, Object> masterResource = new HashMap<>();
    Map<String, Object> masterLimit = new HashMap<>();

    if (!confGetter.getGlobalConf(GlobalConfKeys.usek8sCustomResources)) {
      // InstanceType should be defined here in this case.
      String instanceTypeCode = instanceType.getInstanceTypeCode();

      tserverResource.put("cpu", instanceType.getNumCores());
      tserverResource.put("memory", String.format("%.2fGi", instanceType.getMemSizeGB()));
      tserverLimit.put("cpu", instanceType.getNumCores() * burstVal);
      tserverLimit.put("memory", String.format("%.2fGi", instanceType.getMemSizeGB()));

      // If the instance type is not xsmall or dev, we would bump the master resource.
      if (!instanceTypeCode.equals("xsmall") && !instanceTypeCode.equals("dev")) {
        masterResource.put("cpu", 2);
        masterResource.put("memory", "4Gi");
        masterLimit.put("cpu", 2 * burstVal);
        masterLimit.put("memory", "4Gi");
      }
      // For testing with multiple deployments locally.
      if (instanceTypeCode.equals("dev")) {
        masterResource.put("cpu", 0.5);
        masterResource.put("memory", "0.5Gi");
        masterLimit.put("cpu", 0.5);
        masterLimit.put("memory", "0.5Gi");
      }
      // For cloud deployments, we want bigger bursts in CPU if available for better performance.
      // Memory should not be burstable as memory consumption above requests can lead to pods being
      // killed if the nodes is running out of resources.
      if (instanceTypeCode.equals("cloud")) {
        tserverLimit.put("cpu", instanceType.getNumCores() * 2);
        masterResource.put("cpu", 0.3);
        masterResource.put("memory", "1Gi");
        masterLimit.put("cpu", 0.6);
        masterLimit.put("memory", "1Gi");
      }
    } else {
      ProviderInitializer initializer =
          Util.providerInitializerForExistingIntent(userIntent, provider.getUuid());
      UserIntent.K8SNodeResourceSpec tserverK8SNodeResourceSpec =
          userIntent.getTserverK8SNodeResourceSpec(provider.getUuid());
      // A read replica runs no masters and has no master spec; with masterResource left empty
      // no master resource override is passed to helm.
      if (!taskParams().isReadOnlyCluster) {
        UserIntent.K8SNodeResourceSpec masterK8SNodeResourceSpec =
            userIntent.getMasterK8SNodeResourceSpec(provider.getUuid());
        // Use defaults in case we don't find anythihng,
        if (masterK8SNodeResourceSpec == null) {
          log.warn(
              "master k8s node resources (cpu/memory) passed as null for universe: "
                  + taskUniverseDetails.getUniverseUUID()
                  + " Using default values.");
          masterK8SNodeResourceSpec = new UserIntent.K8SNodeResourceSpec();
          initializer.setNodeResourceSpec(masterK8SNodeResourceSpec, ServerType.MASTER);
        }
        masterResource.put(
            "memory", String.format("%.2f%s", masterK8SNodeResourceSpec.memoryGib, "Gi"));
        masterResource.put("cpu", String.format("%.2f", masterK8SNodeResourceSpec.cpuCoreCount));
        // We are keeping requests and limits same.
        masterLimit.put(
            "memory", String.format("%.2f%s", masterK8SNodeResourceSpec.memoryGib, "Gi"));
        masterLimit.put("cpu", String.format("%.2f", masterK8SNodeResourceSpec.cpuCoreCount));
      }
      if (tserverK8SNodeResourceSpec == null) {
        log.warn(
            "tserver k8s node resources (cpu/memory) passed as null for universe: "
                + taskUniverseDetails.getUniverseUUID()
                + " readcluster: "
                + taskParams().isReadOnlyCluster
                + " Using default values.");
        tserverK8SNodeResourceSpec = new UserIntent.K8SNodeResourceSpec();
        initializer.setNodeResourceSpec(tserverK8SNodeResourceSpec, ServerType.TSERVER);
      }
      tserverResource.put(
          "memory", String.format("%.2f%s", tserverK8SNodeResourceSpec.memoryGib, "Gi"));
      tserverResource.put("cpu", String.format("%.2f", tserverK8SNodeResourceSpec.cpuCoreCount));
      tserverLimit.put(
          "memory", String.format("%.2f%s", tserverK8SNodeResourceSpec.memoryGib, "Gi"));
      tserverLimit.put("cpu", String.format("%.2f", tserverK8SNodeResourceSpec.cpuCoreCount));
    }

    Map<String, Object> resourceOverrides = new HashMap();
    if (!masterResource.isEmpty() && !masterLimit.isEmpty()) {
      resourceOverrides.put(
          "master",
          ImmutableMap.of(
              "requests", masterResource,
              "limits", masterLimit));
    }
    resourceOverrides.put(
        "tserver",
        ImmutableMap.of(
            "requests", tserverResource,
            "limits", tserverLimit));

    overrides.put("resource", resourceOverrides);

    Map<String, Object> imageInfo = new HashMap<>();
    // Override image tag based on ybsoftwareversion.
    String imageTag =
        taskParams().ybSoftwareVersion == null
            ? userIntent.ybSoftwareVersion
            : taskParams().ybSoftwareVersion;
    imageInfo.put("tag", imageTag);

    boolean isOpenShift =
        config.containsKey("KUBECONFIG_PROVIDER")
            && config.get("KUBECONFIG_PROVIDER").equals("openshift");
    // Since the image registry will remain the same across differnet clusters,
    // it will always be at the provider level.
    if (config.containsKey("KUBECONFIG_IMAGE_REGISTRY")) {
      String imageRegistry = config.get("KUBECONFIG_IMAGE_REGISTRY");
      imageInfo.put("repository", imageRegistry);
      // If the image is a UBI image and we are not on OpenShift, we need to set the security
      // context.
      if (KubernetesUtil.isUbiImage(imageRegistry) && !isOpenShift) {
        overrides.put("podSecurityContext", KubernetesUtil.getSecurityContextForUbiImage());
      }
    }
    if (config.containsKey("KUBECONFIG_IMAGE_PULL_SECRET_NAME")) {
      imageInfo.put("pullSecretName", config.get("KUBECONFIG_IMAGE_PULL_SECRET_NAME"));
    }
    overrides.put("Image", imageInfo);

    // Override for openshift
    if (isOpenShift) {
      Map<String, Object> ocpCompatibility = new HashMap<>();
      ocpCompatibility.put("enabled", true);
      overrides.put("ocpCompatibility", ocpCompatibility);
    }

    // Use primary cluster intent to read gflags, tls settings.
    UniverseDefinitionTaskParams.UserIntent primaryClusterIntent =
        taskUniverseDetails.getPrimaryCluster().userIntent;

    if (primaryClusterIntent.enableClientToNodeEncrypt
        || primaryClusterIntent.enableNodeToNodeEncrypt) {
      Map<String, Object> tlsInfo = new HashMap<>();
      tlsInfo.put("enabled", true);
      tlsInfo.put("nodeToNode", primaryClusterIntent.enableNodeToNodeEncrypt);
      tlsInfo.put("clientToServer", primaryClusterIntent.enableClientToNodeEncrypt);
      tlsInfo.put("insecure", taskUniverseDetails.allowInsecure);
      // Certificate checksum override
      if (taskParams().usePreviousCertChecksum) {
        if (taskParams().previousCertChecksum == null) {
          populatePreviousCertChecksum();
        }
        String certChecksum =
            taskParams().previousCertChecksum != null ? taskParams().previousCertChecksum : "";
        if (StringUtils.isNotEmpty(certChecksum)) {
          tlsInfo.put("rootCAChecksum", certChecksum);
        }
      }
      String rootCert;
      String rootKey;

      UUID rootCAUUID =
          taskParams().rootCA == null ? taskUniverseDetails.rootCA : taskParams().rootCA;

      UUID clientRootCAUUID =
          (taskUniverseDetails.rootAndClientRootCASame
              ? (rootCAUUID != null ? rootCAUUID : taskUniverseDetails.getClientRootCA())
              : taskUniverseDetails.getClientRootCA());
      if (rootCAUUID != null) {
        rootCert = CertificateHelper.getCertPEM(rootCAUUID);
        rootKey = CertificateHelper.getKeyPEM(rootCAUUID);
      } else {
        rootCert = CertificateHelper.getCertPEM(clientRootCAUUID);
        rootKey = CertificateHelper.getKeyPEM(clientRootCAUUID);
      }

      if (rootKey != null && !rootKey.isEmpty()) {
        Map<String, Object> rootCA = new HashMap<>();
        rootCA.put("cert", rootCert);
        rootCA.put("key", rootKey);
        tlsInfo.put("rootCA", rootCA);
      } else {
        // In case root cert key is null which will be the case with Hashicorp Vault certificates
        // Generate wildcard node cert and client cert and set them in override file
        CertificateInfo certInfo;
        if (rootCAUUID != null) {
          certInfo = CertificateInfo.get(rootCAUUID);
        } else {
          certInfo = CertificateInfo.get(clientRootCAUUID);
        }

        Map<String, Object> rootCA = new HashMap<>();
        rootCA.put("cert", rootCert);
        rootCA.put("key", "");
        tlsInfo.put("rootCA", rootCA);

        if (certInfo.getCertType() == CertConfigType.K8SCertManager) {
          tlsInfo.put(
              "certManager", getCertManagerHelmValues(universeFromDB, regionConfig, azConfig));
        } else {
          CertificateProviderInterface certProvider =
              EncryptionInTransitUtil.getCertificateProviderInstance(
                  certInfo, runtimeConfigFactory.staticApplicationConf());
          // Generate node cert from cert provider and set nodeCert param
          // As we are using same node cert for all nodes, set wildcard commonName
          boolean newNamingStyle = newNamingStyle(taskUniverseDetails.useNewHelmNamingStyle);
          String kubeDomain =
              KubernetesUtil.getK8sPropertyFromConfigOrDefault(
                  null, regionConfig, azConfig, "KUBE_DOMAIN", "cluster.local");
          List<String> dnsNames = getDnsNamesForSAN(newNamingStyle, kubeDomain);
          Map<String, Integer> subjectAltNames = new HashMap<>(dnsNames.size());
          for (String dnsName : dnsNames) {
            subjectAltNames.put(dnsName, GeneralName.dNSName);
          }
          CertificateDetails nodeCertDetails =
              certProvider.createCertificate(
                  null, dnsNames.get(0), null, null, null, null, subjectAltNames);
          Map<String, Object> nodeCert = new HashMap<>();
          nodeCert.put(
              "cert", Base64.getEncoder().encodeToString(nodeCertDetails.getCrt().getBytes()));
          nodeCert.put(
              "key", Base64.getEncoder().encodeToString(nodeCertDetails.getKey().getBytes()));
          tlsInfo.put("nodeCert", nodeCert);

          // Generate client cert from cert provider and set clientCert value
          CertificateDetails clientCertDetails =
              certProvider.createCertificate(null, "yugabyte", null, null, null, null, null);
          Map<String, Object> clientCert = new HashMap<>();
          clientCert.put(
              "cert", Base64.getEncoder().encodeToString(clientCertDetails.getCrt().getBytes()));
          clientCert.put(
              "key", Base64.getEncoder().encodeToString(clientCertDetails.getKey().getBytes()));
          tlsInfo.put("clientCert", clientCert);
        }
      }

      overrides.put("tls", tlsInfo);
    }
    if (primaryClusterIntent.enableIPV6) {
      overrides.put("ip_version_support", "v6_only");
    }

    UpdateStrategy updateStrategyParam = taskParams().updateStrategy;
    if (updateStrategyParam.equals(UpdateStrategy.RollingUpdate)) {
      Map<String, Object> partition = new HashMap<>();
      partition.put("tserver", taskParams().tserverPartition);
      partition.put("master", taskParams().masterPartition);
      overrides.put("partition", partition);
    } else if (updateStrategyParam.equals(UpdateStrategy.OnDelete)) {
      Map<String, Object> updateStrategy = new HashMap<>();
      updateStrategy.put("type", KubernetesCommandExecutor.UpdateStrategy.OnDelete.toString());
      overrides.put("updateStrategy", updateStrategy);
    }

    if (taskParams().ybSoftwareVersion != null) {
      // GFlags groups may depend on software version, so need to calculate them using fresh one.
      for (UniverseDefinitionTaskParams.Cluster curCluster : taskUniverseDetails.clusters) {
        curCluster.userIntent.ybSoftwareVersion = taskParams().ybSoftwareVersion;
      }
    }
    UUID placementUuid = cluster.uuid;
    UUID azUUID = azByCode != null ? azByCode.getUuid() : null;
    Map<String, Object> gflagOverrides = new HashMap<>();
    boolean applyNewInstallGFlags = GFlagsUtil.areNewInstallGFlagsApplied(universeFromDB);
    // Go over master flags.
    Map<String, String> masterGFlags =
        GFlagsUtil.getGFlagsForAZ(azUUID, ServerType.MASTER, cluster, taskUniverseDetails.clusters);
    if (applyNewInstallGFlags) {
      GFlagsUtil.mergeNewInstallGFlags(masterGFlags, universeFromDB, ServerType.MASTER);
    }
    if (universeFromDBParams.fipsEnabled) {
      masterGFlags.put(GFlagsUtil.OPENSSL_REQUIRE_FIPS, "true");
    }
    if (placementCloud != null && masterGFlags.get("placement_cloud") == null) {
      masterGFlags.put("placement_cloud", placementCloud);
    }
    if (placementRegion != null && masterGFlags.get("placement_region") == null) {
      masterGFlags.put("placement_region", placementRegion);
    }
    if (placementZone != null && masterGFlags.get("placement_zone") == null) {
      masterGFlags.put("placement_zone", placementZone);
    }
    if (placementUuid != null && masterGFlags.get("placement_uuid") == null) {
      masterGFlags.put("placement_uuid", placementUuid.toString());
    }
    if (taskUniverseDetails.xClusterInfo.isSourceRootCertDirPathGflagConfigured()) {
      masterGFlags.put(
          XClusterConfigTaskBase.XCLUSTER_ROOT_CERTS_DIR_GFLAG,
          taskUniverseDetails.xClusterInfo.sourceRootCertDirPath);
    }
    if (taskParams().masterJoinExistingCluster) {
      masterGFlags.put(GFlagsUtil.MASTER_JOIN_EXISTING_UNIVERSE, "true");
    }
    if (primaryClusterIntent.useNodeToNodeClientCerts) {
      masterGFlags.put(GFlagsUtil.USE_CLIENT_CERTIFICATES, "true");
    }
    if (primaryClusterIntent.enableYSQL) {
      if (primaryClusterIntent.enableYSQLAuth) {
        masterGFlags.put("ysql_enable_auth", "true");
        if (masterGFlags.containsKey(GFlagsUtil.YSQL_HBA_CONF_CSV)
            && confGetter.getGlobalConf(GlobalConfKeys.oidcFeatureEnhancements)) {
          /*
           * Preprocess the ysql_hba_conf_csv flag for IdP specific use case.
           * Refer Design Doc:
           * https://docs.google.com/document/d/1SJzZJrAqc0wkXTCuMS7UKi1-5xEuYQKCOOa3QWYpMeM/edit
           */
          GFlagsUtil.processHbaConfFlagIfRequired(
              null, masterGFlags, confGetter, taskUniverseDetails.getUniverseUUID(), placementUuid);
        }
        GFlagsUtil.mergeCSVs(
            masterGFlags,
            Collections.singletonMap(GFlagsUtil.YSQL_HBA_CONF_CSV, "local all yugabyte trust"),
            GFlagsUtil.YSQL_HBA_CONF_CSV,
            false);
        masterGFlags.putIfAbsent(GFlagsUtil.YSQL_HBA_CONF_CSV, "local all yugabyte trust");
      }
      if (taskParams().ysqlMajorVersionUpgradeState != null
          && UpgradeDetails.ALLOWED_UPGRADE_STATE_TO_SET_COMPATIBILITY_FLAG.contains(
              taskParams().ysqlMajorVersionUpgradeState)) {
        masterGFlags.put(GFlagsUtil.YB_MAJOR_VERSION_UPGRADE_COMPATIBILITY, "11");
      }
    }
    if (!masterGFlags.isEmpty()) {
      gflagOverrides.put("master", masterGFlags);
    }

    // Go over tserver flags.
    Map<String, String> tserverGFlags =
        GFlagsUtil.getGFlagsForAZ(
            azUUID, ServerType.TSERVER, cluster, taskUniverseDetails.clusters);
    if (applyNewInstallGFlags) {
      GFlagsUtil.mergeNewInstallGFlags(tserverGFlags, universeFromDB, ServerType.TSERVER);
    }
    if (!primaryClusterIntent
        .enableYSQL) { // In the UI, we can choose not to show these entries for read replica.
      tserverGFlags.put("enable_ysql", "false");
    }
    if (universeFromDBParams.fipsEnabled) {
      tserverGFlags.put(GFlagsUtil.OPENSSL_REQUIRE_FIPS, "true");
    }
    if (primaryClusterIntent.enableYSQL) {
      // For now, set a default value for the ysql server rpc port.
      // TO DO:
      // If the user passed in a custom value, use it as an override.
      int ysqlServerRpcPort = DEFAULT_YSQL_SERVER_RPC_PORT;
      if (primaryClusterIntent.enableConnectionPooling) {
        // For now, set a default value for the internal ysql server rpc port.
        // TO DO:
        // Check if the user passed in a value for the internal ysql server rpc port.
        // If given, use it as an override.
        int internalYsqlServerRpcPort = DEFAULT_INTERNAL_YSQL_SERVER_RPC_PORT;
        tserverGFlags.put("enable_ysql_conn_mgr", "true");
        String ybdbVersion = userIntent.ybSoftwareVersion;
        if (Util.compareYBVersions(
                ybdbVersion,
                Util.CONNECTION_POOLING_DB_PREVIEW_FLAG_STABLE_VERSION,
                Util.CONNECTION_POOLING_DB_PREVIEW_FLAG_PREVIEW_VERSION,
                true)
            < 0) {
          tserverGFlags.put("allowed_preview_flags_csv", "enable_ysql_conn_mgr");
        }
        tserverGFlags.put("ysql_conn_mgr_port", String.valueOf(ysqlServerRpcPort));
        tserverGFlags.put(
            "pgsql_proxy_bind_address",
            (primaryClusterIntent.enableIPV6 ? "[::]:" : "0.0.0.0:")
                + String.valueOf(internalYsqlServerRpcPort));
      }
      if (taskParams().ysqlMajorVersionUpgradeState != null
          && UpgradeDetails.ALLOWED_UPGRADE_STATE_TO_SET_COMPATIBILITY_FLAG.contains(
              taskParams().ysqlMajorVersionUpgradeState)) {
        tserverGFlags.put(GFlagsUtil.YB_MAJOR_VERSION_UPGRADE_COMPATIBILITY, "11");
      }
    }

    if (!primaryClusterIntent.enableYCQL) {
      tserverGFlags.put("start_cql_proxy", "false");
    }
    tserverGFlags.put("start_redis_proxy", String.valueOf(primaryClusterIntent.enableYEDIS));
    if (primaryClusterIntent.enableYSQL && primaryClusterIntent.enableYSQLAuth) {
      tserverGFlags.put("ysql_enable_auth", "true");
      if (tserverGFlags.containsKey(GFlagsUtil.YSQL_HBA_CONF_CSV)
          && confGetter.getGlobalConf(GlobalConfKeys.oidcFeatureEnhancements)) {
        /*
         * Preprocess the ysql_hba_conf_csv flag for IdP specific use case.
         * Refer Design Doc:
         * https://docs.google.com/document/d/1SJzZJrAqc0wkXTCuMS7UKi1-5xEuYQKCOOa3QWYpMeM/edit
         */
        GFlagsUtil.processHbaConfFlagIfRequired(
            null,
            tserverGFlags,
            confGetter,
            taskUniverseDetails.getUniverseUUID(),
            taskParams().isReadOnlyCluster
                ? taskUniverseDetails.getReadOnlyClusters().get(0).uuid
                : taskUniverseDetails.getPrimaryCluster().uuid);
      }
      GFlagsUtil.mergeCSVs(
          tserverGFlags,
          Collections.singletonMap(GFlagsUtil.YSQL_HBA_CONF_CSV, "local all yugabyte trust"),
          GFlagsUtil.YSQL_HBA_CONF_CSV,
          false);
      tserverGFlags.putIfAbsent(GFlagsUtil.YSQL_HBA_CONF_CSV, "local all yugabyte trust");
    }
    if (primaryClusterIntent.enableYCQL && primaryClusterIntent.enableYCQLAuth) {
      tserverGFlags.put("use_cassandra_authentication", "true");
    }
    if (primaryClusterIntent.useNodeToNodeClientCerts) {
      tserverGFlags.put(GFlagsUtil.USE_CLIENT_CERTIFICATES, "true");
    }
    if (placementCloud != null && tserverGFlags.get("placement_cloud") == null) {
      tserverGFlags.put("placement_cloud", placementCloud);
    }
    if (placementRegion != null && tserverGFlags.get("placement_region") == null) {
      tserverGFlags.put("placement_region", placementRegion);
    }
    if (placementZone != null && tserverGFlags.get("placement_zone") == null) {
      tserverGFlags.put("placement_zone", placementZone);
    }
    if (placementUuid != null && tserverGFlags.get("placement_uuid") == null) {
      tserverGFlags.put("placement_uuid", placementUuid.toString());
    }
    if (taskUniverseDetails.xClusterInfo.isSourceRootCertDirPathGflagConfigured()) {
      tserverGFlags.put(
          XClusterConfigTaskBase.XCLUSTER_ROOT_CERTS_DIR_GFLAG,
          taskUniverseDetails.xClusterInfo.sourceRootCertDirPath);
    }
    // timestamp_history_retention_sec gflag final value
    Duration timestampHistoryRetentionPlatform =
        Schedule.getMaxBackupIntervalInUniverseForPITRestore(
            universeFromDB.getUniverseUUID(),
            true /* includeIntermediate */,
            null /* excludeScheduleUUID */);
    if (timestampHistoryRetentionPlatform.toSeconds() > 0L) {
      long historyRetentionBufferSecs =
          confGetter.getConfForScope(
              universeFromDB, UniverseConfKeys.pitEnabledBackupsRetentionBufferTimeSecs);
      Map<String, String> TIMESTAMP_HISTORY_RETENTION_GFLAG_MAP =
          Collections.singletonMap(
              GFlagsUtil.TIMESTAMP_HISTORY_RETENTION_INTERVAL_SEC,
              Long.toString(
                  timestampHistoryRetentionPlatform.toSeconds() + historyRetentionBufferSecs));
      GFlagsUtil.processTimestampHistoryRetentionSecGflagIfRequired(
          tserverGFlags, TIMESTAMP_HISTORY_RETENTION_GFLAG_MAP);
    }

    // The sidecar the pods run, set in the nodeExporter overrides below. The collector's
    // node_exporter scrape job is built from the same value.
    OtelCollectorConfigGenerator.K8sNodeExporterSidecar nodeExporterSidecar =
        KubernetesUtil.isNodeExporterSidecarEnabled(
                taskParams().ybSoftwareVersion, universeFromDB, confGetter)
            ? new OtelCollectorConfigGenerator.K8sNodeExporterSidecar(
                universeFromDBParams.communicationPorts.nodeExporterPort,
                KubernetesUtil.isNodeExporterSidecarTlsEnabled(
                    taskParams().ybSoftwareVersion, universeFromDB, confGetter))
            : null;

    // Add overrides for OpenTelemetry. The telemetry state arrives in the subtask params
    // (KubernetesTaskBase.getDesiredTelemetryConfig): the persisted export_telemetry_config row
    // for regular helm flows, or the full desired state while the export-telemetry configure task
    // runs. Null means no telemetry has been configured for the universe yet.
    TelemetryConfig telemetryConfig =
        taskParams().telemetryConfig != null ? taskParams().telemetryConfig : new TelemetryConfig();
    // The Aeon pipeline alone needs the collector too. It is only allowed on charts that take the
    // full collector config.
    boolean aeonPipeline = aeonMetricsExport.isOn(universeFromDB);
    if (telemetryConfig.hasAnyConfig() || aeonPipeline) {
      // Only audit/query logging contribute PostgreSQL settings; don't touch the gflag for
      // metrics-only or log-only (master/tserver glog) configs.
      if (telemetryConfig.requiresYsqlPgConfCsv()) {
        tserverGFlags.put(
            GFlagsUtil.YSQL_PG_CONF_CSV,
            GFlagsUtil.overrideWithTelemetryYsqlPgConfCsv(
                tserverGFlags.get(GFlagsUtil.YSQL_PG_CONF_CSV),
                GFlagsUtil.getYsqlPgConfCsv(
                    telemetryConfig.getAuditLogConfig(), telemetryConfig.getQueryLogConfig())));
      }
      String logLinePrefix =
          GFlagsUtil.getLogLinePrefix(
              telemetryConfig.getQueryLogConfig(), tserverGFlags.get(GFlagsUtil.YSQL_PG_CONF_CSV));
      Map<String, Object> otelOverrides;
      if (OtelCollectorUtil.supportsOtelConfigPassthrough(imageTag)) {
        // Newer charts accept the full collector config rendered by YBA via spec.config.
        OtelCollectorConfigGenerator.K8sPodPlacement podPlacement =
            new OtelCollectorConfigGenerator.K8sPodPlacement(
                placementCloud,
                placementRegion,
                placementZone,
                taskParams().isReadOnlyCluster
                    ? UniverseDefinitionTaskParams.ClusterType.ASYNC
                    : UniverseDefinitionTaskParams.ClusterType.PRIMARY,
                releaseHasMasters(
                    taskParams().isReadOnlyCluster, masterReplicas, taskParams().fullMoveParams));
        OtelCollectorConfigGenerator.K8sOtelConfig otelConfig =
            otelCollectorConfigGenerator.getOtelColConfigK8s(
                provider,
                universeFromDB,
                telemetryConfig,
                podPlacement,
                logLinePrefix,
                primaryClusterIntent,
                nodeExporterSidecar);
        otelOverrides = new HashMap<>();
        otelOverrides.put("enabled", otelConfig.isEnabled());
        otelOverrides.put("config", otelConfig.getConfig());
        otelOverrides.put("secretEnv", otelConfig.getSecretEnv());
        // Metrics are scraped pod-locally and yb-master glog lives in the yb-master pod, so the
        // chart must also inject the collector sidecar into yb-master pods when either metrics
        // export or master log export is active.
        // The Aeon pipeline scrapes the masters too.
        otelOverrides.put(
            "runOnMaster",
            aeonPipeline || OtelCollectorUtil.isOtelSidecarNeededOnK8sMasterPods(telemetryConfig));
      } else {
        // Older charts assemble the config themselves from structured Helm values.
        otelOverrides =
            otelCollectorConfigGenerator.getOtelHelmValues(
                telemetryConfig.getAuditLogConfig(), logLinePrefix);
      }
      if (otelOverrides != null) {
        Map<String, Object> otelResources = getOtelCollectorResources(universeFromDB);
        if (otelResources != null) {
          otelOverrides.put("resources", otelResources);
        }
      }
      overrides.put("otelCollector", otelOverrides);
    }

    if (!tserverGFlags.isEmpty()) {
      gflagOverrides.put("tserver", tserverGFlags);
    }

    if (primaryClusterIntent.isUseYbdbInbuiltYbc()) {
      Map<String, String> ybcGflags = new HashMap<>();
      String hardwareConcurrencyStr =
          Long.toString(
              (long) Math.ceil(Double.parseDouble(tserverResource.get("cpu").toString())));
      ybcGflags.putAll(
          GFlagsUtil.getCommonYbcGflags(confGetter, universeFromDB, hardwareConcurrencyStr));
      if (RpcClientCert.isClientCertRequired(universeFromDB)) {
        ybcGflags.put(GFlagsUtil.YBC_REQUIRE_CLIENT_CERTIFICATES, "true");
      }
      ybcGflags.putAll(primaryClusterIntent.ybcFlags);
      gflagOverrides.put("ybc", ybcGflags);
    }

    if (!gflagOverrides.isEmpty()) {
      overrides.put("gflags", gflagOverrides);
    }

    Map<String, Object> masterOverrides = new HashMap<>();
    Map<String, Object> tserverOverrides = new HashMap<>();

    // Gflags checksum override
    if (taskParams().usePreviousGflagsChecksum) {
      if (MapUtils.isEmpty(taskParams().previousGflagsChecksumMap)) {
        populatePreviousGflagsChecksum(newNamingStyle(taskUniverseDetails.useNewHelmNamingStyle));
      }
      String masterGflagsChecksum =
          taskParams().previousGflagsChecksumMap.getOrDefault(ServerType.MASTER, "");
      masterOverrides.put("gflagsChecksum", masterGflagsChecksum);
      String tserverGflagsChecksum =
          taskParams().previousGflagsChecksumMap.getOrDefault(ServerType.TSERVER, "");
      tserverOverrides.put("gflagsChecksum", tserverGflagsChecksum);
    }

    if (taskParams().ysqlMajorVersionUpgradeState != null
        && taskParams()
            .ysqlMajorVersionUpgradeState
            .equals(YsqlMajorVersionUpgradeState.IN_PROGRESS)) {
      List<Object> masterExtraEnv = new ArrayList<>();
      masterExtraEnv.add(
          ImmutableMap.of(
              "name",
              "PGPASSFILE",
              "value",
              Util.getDataDirectoryPath(
                      universeFromDB, universeFromDB.getMasterLeaderNodeOrThrow(), this.config)
                  + "/yw-data/.pgpass"));
      masterOverrides.put("extraEnv", masterExtraEnv);
    }

    // Tell k8s_parent.py the exact suffix that YBA puts after "yb-<server>-N" in
    // NodeDetails.nodeName, so the pod's EXPORTED_INSTANCE / --metric_node_name
    // matches the YBA node name used for Prometheus filtering:
    //   ""                single-AZ primary
    //   "_<az>"           multi-AZ  primary
    //   "-readonly"       single-AZ RR
    //   "_<az>-readonly"  multi-AZ RR
    // We use PlacementInfoUtil.isMultiAZ(provider) (the same call site
    // processNodeInfo uses to decide whether to append "_<az>" to nodeName),
    // NOT the local isMultiAz variable above which is forced true for RR
    // clusters at line ~851 for helm/partial-universe reasons.
    String metricSuffixAzPart =
        PlacementInfoUtil.isMultiAZ(provider) && StringUtils.isNotBlank(placementZone)
            ? "_" + placementZone
            : "";
    String metricSuffixRrPart = taskParams().isReadOnlyCluster ? Universe.READONLY : "";
    String metricNodeNameSuffix = metricSuffixAzPart + metricSuffixRrPart;
    Map<String, String> metricSuffixEnv =
        ImmutableMap.of("name", "YB_METRIC_NODE_NAME_SUFFIX", "value", metricNodeNameSuffix);
    @SuppressWarnings("unchecked")
    List<Object> tserverExtraEnvForMetricSuffix =
        (List<Object>) tserverOverrides.computeIfAbsent("extraEnv", k -> new ArrayList<>());
    tserverExtraEnvForMetricSuffix.add(metricSuffixEnv);
    // RR K8s deployments have no masters, but keeping this on masterOverrides
    // for primary clusters keeps master pods' EXPORTED_INSTANCE aligned too.
    @SuppressWarnings("unchecked")
    List<Object> masterExtraEnvForMetricSuffix =
        (List<Object>) masterOverrides.computeIfAbsent("extraEnv", k -> new ArrayList<>());
    masterExtraEnvForMetricSuffix.add(metricSuffixEnv);

    if (isNewReleaseInOldNamespace()) {
      // Mutable: the overrides merged in below can add podLabels of their own.
      masterOverrides.put("podLabels", new HashMap<>(Map.of("app", "yb-master")));
      tserverOverrides.put("podLabels", new HashMap<>(Map.of("app", "yb-tserver")));
    }

    if (!masterOverrides.isEmpty()) {
      overrides.put("master", masterOverrides);
    }
    if (!tserverOverrides.isEmpty()) {
      overrides.put("tserver", tserverOverrides);
    }

    String kubeDomain =
        KubernetesUtil.getK8sPropertyFromConfigOrDefault(
            null, regionConfig, azConfig, "KUBE_DOMAIN", null);
    if (StringUtils.isNotBlank(kubeDomain)) {
      overrides.put("domainName", kubeDomain);
    }

    overrides.put("disableYsql", !primaryClusterIntent.enableYSQL);

    // If the value is anything else, that means the loadbalancer service by
    // default needed to be exposed.
    // NOTE: Will still be overriden from the provider level overrides.
    if (primaryClusterIntent.enableExposingService == ExposingServiceState.UNEXPOSED) {
      overrides.put("enableLoadBalancer", false);
    } else {
      // Even though the helm chart default is true, doing this from platform
      // just to make it explicit.
      overrides.put("enableLoadBalancer", true);
    }

    // Universe and zone name label on all the  resources
    if (taskParams()
        .universeConfig
        .getOrDefault(Universe.LABEL_K8S_RESOURCES, "false")
        .equals("true")) {
      overrides.put(
          "commonLabels",
          KubernetesUtil.getUniverseResourceLabels(
              taskParams().universeDetails.getPrimaryCluster().userIntent.universeName,
              placementZone));
    }

    // Conditionally enable yugabyteDUI if running in community mode.
    boolean COMMUNITY_OP_ENABLED = OperatorConfig.getOssMode();
    Map<String, Object> yugabytedUiInfo = new HashMap<>();
    Map<String, Object> metricsSnapshotterInfo = new HashMap<>();
    metricsSnapshotterInfo.put("enabled", COMMUNITY_OP_ENABLED);
    yugabytedUiInfo.put("enabled", COMMUNITY_OP_ENABLED);
    yugabytedUiInfo.put("metricsSnapshotter", metricsSnapshotterInfo);

    overrides.put("yugabytedUi", yugabytedUiInfo);

    // YBC overrides
    Map<String, Object> ybcOverrides = new HashMap<>();
    ybcOverrides.put("enabled", taskParams().isEnableYbc());
    ybcOverrides.put("useYBDBImage", primaryClusterIntent.isUseYbdbInbuiltYbc());
    if (taskParams().usePreviousGflagsChecksum) {
      // Map is already populated from above where master/tserver gflags checksums
      // are added to overrides.
      String ybcGflagsChecksum =
          taskParams().previousGflagsChecksumMap.getOrDefault(ServerType.CONTROLLER, "");
      ybcOverrides.put("gflagsChecksum", ybcGflagsChecksum);
    }
    overrides.put("ybc", ybcOverrides);

    // The overrides specified in the provider. These can be at
    // provider, region, or zone level. There is no merging of these
    // overrides. Precedence: zone > region > provider.
    Map<String, Object> providerOverrides;
    String providerOverridesYAML =
        KubernetesUtil.getK8sPropertyFromConfigOrDefault(
            config, regionConfig, azConfig, "OVERRIDES", null);
    if (providerOverridesYAML != null) {
      providerOverrides = yaml.load(providerOverridesYAML);
      if (providerOverrides != null) {
        HelmUtils.mergeYaml(overrides, providerOverrides);
      }
    }

    // Overrides specified by the user during universe creation. Can
    // include overrides which apply to all AZs as well as specific
    // AZs.
    ObjectMapper mapper = new ObjectMapper();
    String universeOverridesString = "", azOverridesString = "";
    try {
      if (taskParams().universeOverrides != null) {
        universeOverridesString = mapper.writeValueAsString(taskParams().universeOverrides);
        Map<String, Object> universeOverrides =
            mapper.readValue(universeOverridesString, Map.class);
        HelmUtils.mergeYaml(overrides, universeOverrides);
      }
      if (taskParams().azOverrides != null) {
        azOverridesString = mapper.writeValueAsString(taskParams().azOverrides);
        Map<String, Object> azOverrides = mapper.readValue(azOverridesString, Map.class);
        HelmUtils.mergeYaml(overrides, azOverrides);
      }
    } catch (IOException e) {
      // The overrides can hold secrets, so they are not logged.
      log.error("Error in writing overrides map to string or string to map", e);
      throw new RuntimeException("Error in writing overrides map to string.");
    }
    // The provider, universe and AZ overrides were merged over the generated gflags, so they can
    // have turned the FIPS gflag off again. The API rejects such overrides, but ones saved before
    // that check existed are still in the database. Leaves gflags.master.openssl_require_fips and
    // gflags.tserver.openssl_require_fips at "true" in the rendered values.
    if (universeFromDBParams.fipsEnabled) {
      Map<String, Object> gflags = getOrCreateMap(overrides, "gflags");
      for (String server : List.of("master", "tserver")) {
        getOrCreateMap(gflags, server).put(GFlagsUtil.OPENSSL_REQUIRE_FIPS, "true");
      }
    }
    // Likewise for client certs, where provider overrides are never validated: the setting decides,
    // since YBA presents a client cert only when it is on. While on, also drop the identity checks
    // YBA's client cert can't pass. While off, only an override that set the gflag is changed, so
    // other universes' gflags checksum, and with it their pods, stay as they were.
    for (String server : List.of("master", "tserver")) {
      if (primaryClusterIntent.useNodeToNodeClientCerts) {
        Map<String, Object> serverGFlags =
            getOrCreateMap(getOrCreateMap(overrides, "gflags"), server);
        serverGFlags.put(GFlagsUtil.USE_CLIENT_CERTIFICATES, "true");
        serverGFlags.remove(GFlagsUtil.NODE_TO_NODE_REQUIRED_UID);
        serverGFlags.remove(GFlagsUtil.VERIFY_CLIENT_ENDPOINT);
      } else {
        // No instanceof patterns: pr-lint runs google-java-format on Java 11.
        Object gflags = overrides.get("gflags");
        Object serverGFlags = gflags instanceof Map ? ((Map<?, ?>) gflags).get(server) : null;
        if (serverGFlags instanceof Map
            && ((Map<?, ?>) serverGFlags).containsKey(GFlagsUtil.USE_CLIENT_CERTIFICATES)) {
          ((Map<String, Object>) serverGFlags).put(GFlagsUtil.USE_CLIENT_CERTIFICATES, "false");
        }
      }
    }
    // Done after all overrides, so none can turn the sidecar or its TLS on or off or move its port.
    Map<String, Object> nodeExporter = getOrCreateMap(overrides, "nodeExporter");
    if (nodeExporterSidecar != null) {
      nodeExporter.put("enabled", true);
      nodeExporter.put("port", nodeExporterSidecar.getPort());
      getOrCreateMap(nodeExporter, "tls").put("enabled", nodeExporterSidecar.isHttps());
    } else {
      nodeExporter.put("enabled", false);
      getOrCreateMap(nodeExporter, "tls").put("enabled", false);
    }

    // For single AZ azUUID may be null, use non-null values
    UUID azUuid =
        azUUID != null ? azUUID : AvailabilityZone.getByCode(provider, placementZone).getUuid();
    // Handle STS index overrides
    handleStsIndexOverrides(overrides, pi, savedPi, azUuid);
    // Handle volume overrides
    handleVolumeOverrides(overrides, userIntent, userIntentFromDB, pi, savedPi, azUuid);
    // Handle full move overrides
    handleFullMoveOverrides(overrides, userIntent, pi, azUuid);

    validateOverrides(overrides);
    // Overrides stored before the API checks existed must not reach the pods either.
    GFlagsUtil.validateHelmValuesGFlags(
        HelmUtils.flattenMap(overrides), universeFromDBParams.fipsEnabled, "Kubernetes overrides");

    boolean helmLegacy =
        Universe.HelmLegacy.valueOf(taskParams().universeConfig.get(Universe.HELM2_LEGACY))
            == Universe.HelmLegacy.V2TO3;
    if (helmLegacy) {
      overrides.put("helm2Legacy", helmLegacy);
      Map<String, String> serviceToIP = getClusterIpForLoadBalancer();
      ArrayList<Object> serviceEndpoints = (ArrayList) overrides.get("serviceEndpoints");
      for (Object serviceEndpoint : serviceEndpoints) {
        Map<String, Object> endpoint = mapper.convertValue(serviceEndpoint, Map.class);
        String endpointName = (String) endpoint.get("name");
        if (serviceToIP.containsKey(endpointName)) {
          // With the newNamingStyle, the serviceToIP map will have
          // service names containing helmFullNameWithSuffix in
          // them. NOT making any changes to this code, as we have
          // deprecated Helm 2. And the newNamingStyle will be used
          // for newly created universes using Helm 3.
          endpoint.put("clusterIP", serviceToIP.get(endpointName));
        }
      }
    }

    // TODO(bhavin192): we can save universeDetails at the top, we use
    // this call a couple of times throughout this method.
    if (newNamingStyle(taskUniverseDetails.useNewHelmNamingStyle)) {
      overrides.put("oldNamingStyle", false);
      overrides.put("fullnameOverride", taskParams().helmReleaseName);
      overrides.put("useOldPodDisruptionBudget", false);
    }

    String defaultScope = "AZ";
    if (!universeFromDBParams.getPrimaryCluster().userIntent.defaultServiceScopeAZ) {
      defaultScope = "Namespaced";
    }
    // Add default service scope
    overrides.put("defaultServiceScope", defaultScope);
    // If Helm_Install and current release is not the owner,
    // remove the Namespaced service endpoint entries from the list.
    if (KubernetesUtil.shouldConfigureNamespacedService(
            newNamingStyle(taskUniverseDetails.useNewHelmNamingStyle),
            taskUniverseDetails,
            universeFromDB.getConfig())
        && taskParams().commandType == CommandType.HELM_INSTALL
        && !taskParams().createNamespacedService) {
      removeNamespacedServiceOverrides(overrides, defaultScope);
    }

    try {
      Path tempFile =
          fileHelperService.createTempFile(taskParams().getUniverseUUID().toString(), ".yml");
      try (BufferedWriter bw = new BufferedWriter(new FileWriter(tempFile.toFile())); ) {
        yaml.dump(overrides, bw);
        return tempFile.toAbsolutePath().toString();
      }
    } catch (IOException e) {
      log.error(e.getMessage());
      throw new RuntimeException("Error writing Helm Override file!");
    }
  }

  // Same cap the VM path applies as MemoryMax in the otel-collector systemd unit. CPU is left
  // unset to match the VM unit. 0 means uncapped, as on VMs.
  private Map<String, Object> getOtelCollectorResources(Universe universe) {
    int maxMemoryMib =
        confGetter.getConfForScope(universe, UniverseConfKeys.otelCollectorMaxMemory);
    if (maxMemoryMib <= 0) {
      return null;
    }
    return ImmutableMap.of("limits", ImmutableMap.of("memory", maxMemoryMib + "Mi"));
  }

  @SuppressWarnings("unchecked")
  private void handleStsIndexOverrides(
      Map<String, Object> overrides, PlacementInfo newPi, PlacementInfo savedPi, UUID azUUID) {
    Map<String, Object> stsIndexOverrides =
        (HashMap) overrides.getOrDefault("stsIndex", new HashMap<>());
    Map<String, Object> tsStsIndexOverrides =
        (HashMap) stsIndexOverrides.getOrDefault("tserver", new HashMap<>());
    Map<String, Object> masterStsIndexOverrides =
        (HashMap) stsIndexOverrides.getOrDefault("master", new HashMap<>());

    // Populate saved stsIndex
    if (savedPi != null) {
      PlacementAZ savedPlacementAZ = savedPi.findByAZUUID(azUUID);
      if (savedPlacementAZ != null) {
        tsStsIndexOverrides.put("start", savedPlacementAZ.tsStsIndex);
        tsStsIndexOverrides.put("end", savedPlacementAZ.tsStsIndex);
        masterStsIndexOverrides.put("start", savedPlacementAZ.masterStsIndex);
        masterStsIndexOverrides.put("end", savedPlacementAZ.masterStsIndex);
      }
    }
    if (newPi != null) {
      PlacementAZ newPlacementAZ = newPi.findByAZUUID(azUUID);
      if (newPlacementAZ != null) {
        tsStsIndexOverrides.put("start", newPlacementAZ.tsStsIndex);
        tsStsIndexOverrides.put("end", newPlacementAZ.tsStsIndex);
        masterStsIndexOverrides.put("start", newPlacementAZ.masterStsIndex);
        masterStsIndexOverrides.put("end", newPlacementAZ.masterStsIndex);
      }
    }
    FullMoveParams params = taskParams().fullMoveParams;
    if (params != null) {
      tsStsIndexOverrides.put("start", params.tsStsStartIndex);
      tsStsIndexOverrides.put("end", params.tsStsEndIndex);
      masterStsIndexOverrides.put("start", params.masterStsStartIndex);
      masterStsIndexOverrides.put("end", params.masterStsEndIndex);
    }

    // Add back to overrides
    if (MapUtils.isNotEmpty(tsStsIndexOverrides)) {
      stsIndexOverrides.put("tserver", tsStsIndexOverrides);
    }
    if (MapUtils.isNotEmpty(masterStsIndexOverrides)) {
      stsIndexOverrides.put("master", masterStsIndexOverrides);
    }
    if (MapUtils.isNotEmpty(stsIndexOverrides)) {
      overrides.put("stsIndex", stsIndexOverrides);
    }
  }

  @SuppressWarnings("unchecked")
  private void handleVolumeOverrides(
      Map<String, Object> overrides,
      UserIntent taskUserIntent,
      UserIntent savedUserIntent,
      PlacementInfo newPi,
      PlacementInfo savedPi,
      UUID azUUID) {
    // Override disk count and size for the tserver/master pods according to user intent.
    Map<String, Object> storageOverrides =
        (HashMap) overrides.getOrDefault("storage", new HashMap<>());
    Map<String, Object> tserverDiskSpecs =
        (HashMap) storageOverrides.getOrDefault("tserver", new HashMap<>());
    Map<String, Object> masterDiskSpecs =
        (HashMap) storageOverrides.getOrDefault("master", new HashMap<>());

    boolean newlyAddedAZ = savedPi.findByAZUUID(azUUID) == null;

    // Add old deviceInfo/masterDeviceInfo spec if existing AZ
    if (!newlyAddedAZ) {
      DeviceInfo savedTsDeviceInfo =
          savedUserIntent.evaluateDeviceInfoForAz(azUUID, ServerType.TSERVER);
      DeviceInfo savedMasterDeviceInfo =
          savedUserIntent.evaluateDeviceInfoForAz(azUUID, ServerType.MASTER);

      if (savedTsDeviceInfo != null) {
        if (savedTsDeviceInfo.numVolumes != null) {
          tserverDiskSpecs.put("count", savedTsDeviceInfo.numVolumes);
        }
        if (savedTsDeviceInfo.volumeSize != null) {
          tserverDiskSpecs.put("size", String.format("%dGi", savedTsDeviceInfo.volumeSize));
        }
        // Storage class override applies to both tserver and master.
        if (savedTsDeviceInfo.storageClass != null) {
          tserverDiskSpecs.put("storageClass", savedTsDeviceInfo.storageClass);
        }
      }
      // Override disk count and size for master pods
      if (savedMasterDeviceInfo != null) {
        if (savedMasterDeviceInfo.numVolumes != null) {
          masterDiskSpecs.put("count", savedMasterDeviceInfo.numVolumes);
        }
        if (savedMasterDeviceInfo.volumeSize != null) {
          masterDiskSpecs.put("size", String.format("%dGi", savedMasterDeviceInfo.volumeSize));
        }
        if (savedMasterDeviceInfo.storageClass != null) {
          masterDiskSpecs.put("storageClass", savedMasterDeviceInfo.storageClass);
        }
      }
    }

    DeviceInfo taskTsDeviceInfo =
        taskUserIntent.evaluateDeviceInfoForAz(azUUID, ServerType.TSERVER);
    DeviceInfo taskMasterDeviceInfo =
        taskUserIntent.evaluateDeviceInfoForAz(azUUID, ServerType.MASTER);
    // For cases when resize is combined with full move and new size was persisted in userIntent
    // We need to pass the old size explicitly until all full move AZ nodes are moved.
    if (taskParams().oldMasterDiskSize != null) {
      masterDiskSpecs.put("size", String.format("%dGi", taskParams().oldMasterDiskSize));
    }
    // Use new masterDeviceInfo for newly added AZs or full move
    if (taskParams().useNewMasterDeviceInfo || newlyAddedAZ) {
      if (taskMasterDeviceInfo.numVolumes != null) {
        masterDiskSpecs.put("count", taskMasterDeviceInfo.numVolumes);
      }
      if (taskMasterDeviceInfo.volumeSize != null) {
        masterDiskSpecs.put("size", String.format("%dGi", taskMasterDeviceInfo.volumeSize));
      }
      if (taskMasterDeviceInfo.storageClass != null) {
        masterDiskSpecs.put("storageClass", taskMasterDeviceInfo.storageClass);
      }
    }

    if (taskParams().oldTsDiskSize != null) {
      tserverDiskSpecs.put("size", String.format("%dGi", taskParams().oldTsDiskSize));
    }
    // Use new deviceInfo for newly added AZs or full move
    if (taskParams().useNewTserverDeviceInfo || newlyAddedAZ) {
      if (taskTsDeviceInfo.numVolumes != null) {
        tserverDiskSpecs.put("count", taskTsDeviceInfo.numVolumes);
      }
      if (taskTsDeviceInfo.volumeSize != null) {
        tserverDiskSpecs.put("size", String.format("%dGi", taskTsDeviceInfo.volumeSize));
      }
      if (taskTsDeviceInfo.storageClass != null) {
        tserverDiskSpecs.put("storageClass", taskTsDeviceInfo.storageClass);
      }
    }

    // Add back to overrides
    storageOverrides.put("tserver", tserverDiskSpecs);
    storageOverrides.put("master", masterDiskSpecs);
    overrides.put("storage", storageOverrides);
  }

  @SuppressWarnings("unchecked")
  private void handleFullMoveOverrides(
      Map<String, Object> overrides, UserIntent taskUserIntent, PlacementInfo newPi, UUID azUUID) {

    // Full move case
    FullMoveParams params = taskParams().fullMoveParams;
    if (params != null) {
      Map<String, Object> moveOpOverrides =
          (HashMap) overrides.getOrDefault("moveOp", new HashMap<>());
      Map<String, Object> moveOpStorageOverrides =
          (HashMap) moveOpOverrides.getOrDefault("storage", new HashMap<>());

      Map<String, Object> moveOpTserverDiskSpecs =
          (HashMap) moveOpStorageOverrides.getOrDefault("tserver", new HashMap<>());
      Map<String, Object> moveOpMasterDiskSpecs =
          (HashMap) moveOpStorageOverrides.getOrDefault("master", new HashMap<>());

      DeviceInfo taskTsDeviceInfo =
          taskUserIntent.evaluateDeviceInfoForAz(azUUID, ServerType.TSERVER);
      DeviceInfo taskMasterDeviceInfo =
          taskUserIntent.evaluateDeviceInfoForAz(azUUID, ServerType.MASTER);

      // moveOp storage attributes should use new volume attributes
      if (taskMasterDeviceInfo.numVolumes != null) {
        moveOpMasterDiskSpecs.put("count", taskMasterDeviceInfo.numVolumes);
      }
      if (taskMasterDeviceInfo.volumeSize != null) {
        moveOpMasterDiskSpecs.put("size", String.format("%dGi", taskMasterDeviceInfo.volumeSize));
      }
      if (taskMasterDeviceInfo.storageClass != null) {
        moveOpMasterDiskSpecs.put("storageClass", taskMasterDeviceInfo.storageClass);
      }
      moveOpStorageOverrides.put("master", moveOpMasterDiskSpecs);

      // tserver
      if (taskTsDeviceInfo.numVolumes != null) {
        moveOpTserverDiskSpecs.put("count", taskTsDeviceInfo.numVolumes);
      }
      if (taskTsDeviceInfo.volumeSize != null) {
        moveOpTserverDiskSpecs.put("size", String.format("%dGi", taskTsDeviceInfo.volumeSize));
      }
      if (taskTsDeviceInfo.storageClass != null) {
        moveOpTserverDiskSpecs.put("storageClass", taskTsDeviceInfo.storageClass);
      }
      moveOpStorageOverrides.put("tserver", moveOpTserverDiskSpecs);

      // partition
      Map<String, Object> moveOpPartition =
          (HashMap) moveOpOverrides.getOrDefault("partition", new HashMap<>());
      moveOpPartition.put("tserver", params.tsPartition);
      moveOpPartition.put("master", params.masterPartition);
      moveOpOverrides.put("partition", moveOpPartition);

      // replicas
      Map<String, Object> moveOpReplicas =
          (HashMap) moveOpOverrides.getOrDefault("replicas", new HashMap<>());
      moveOpReplicas.put("tserver", params.tsReplicas);
      moveOpReplicas.put("master", params.masterReplicas);
      moveOpOverrides.put("replicas", moveOpReplicas);

      // Replicas for old STS will be handled by replicas override separately

      // Add back to overrides
      moveOpOverrides.put("storage", moveOpStorageOverrides);
      overrides.put("moveOp", moveOpOverrides);
    }
  }

  /**
   * Remove all namespace scoped services from service endpoint list
   *
   * @param overrides The overrides
   * @param defaultScope For missing scope in service endpoint entry, assume this to be the scope
   */
  private void removeNamespacedServiceOverrides(
      Map<String, Object> overrides, String defaultScope) {
    if (overrides.containsKey("serviceEndpoints")) {
      ObjectMapper mapper = new ObjectMapper();
      List<Map<String, Object>> filterServices = new ArrayList<>();
      ArrayList<Object> serviceEndpoints = (ArrayList) overrides.get("serviceEndpoints");
      for (Object service : serviceEndpoints) {
        Map<String, Object> endpointOverride = mapper.convertValue(service, Map.class);
        String scope = (String) endpointOverride.getOrDefault("scope", defaultScope);
        if (!scope.equals("Namespaced")) {
          filterServices.add(endpointOverride);
        }
      }
      overrides.put("serviceEndpoints", filterServices);
    } else if (defaultScope.equals("Namespaced")) {
      // Insert empty list if service endpoints override absent
      overrides.put("serviceEndpoints", new ArrayList<Object>());
    }
  }

  /**
   * Construct the final form of Values file as helm would see it, and run any necessary validations
   * before it is applied.
   */
  private void validateOverrides(Map<String, Object> overrides) {
    // fetch the helm chart default values
    String defaultValuesStr =
        kubernetesManagerFactory
            .getManager()
            .helmShowValues(taskParams().ybSoftwareVersion, getConfig());
    if (defaultValuesStr != null) {
      Yaml defaultValuesYaml = new Yaml();
      Map<String, Object> values = defaultValuesYaml.load(defaultValuesStr);
      // apply overrides on the helm chart default values
      HelmUtils.mergeYaml(values, overrides);
      // The values hold the gflags, overrides and TLS keys, so they are not logged.
      log.trace("Running validations on merged yaml");
      // run any validations against the final values for helm install/upgrade
      // allow K8SCertManager cert type only with override
      allowK8SCertManagerOnlyWithOverride(values);
      // make sure certManager settings are provided
      ensureCertManagerSettings(values);
      // do not allow selfsignedBootstrap to be enabled ever from YBA
      preventBootstrapCA(values);
      ensureFipsCertManagerKey(values);
    }
  }

  /** Fails before the helm install rather than when the DB processes fail to load the cert. */
  @SuppressWarnings("unchecked")
  private void ensureFipsCertManagerKey(Map<String, Object> values) {
    Universe u = Universe.getOrBadRequest(taskParams().getUniverseUUID());
    if (!u.getUniverseDetails().fipsEnabled || !hasCertManagerOverride(values)) {
      return;
    }
    Map<String, Object> tls = (Map<String, Object>) values.get("tls");
    Map<String, Object> certManager = (Map<String, Object>) tls.get("certManager");
    Object certificates = certManager.get("certificates");
    Map<String, Object> certs =
        certificates instanceof Map ? (Map<String, Object>) certificates : Map.of();
    CertificateHelper.verifyFipsCertManagerKey(certs.get("algorithm"), certs.get("keySize"));
  }

  private Map<String, Object> buildMergedHelmValues(String overridesFile) {
    String defaultValuesStr =
        kubernetesManagerFactory
            .getManager()
            .helmShowValues(taskParams().ybSoftwareVersion, getConfig());
    if (defaultValuesStr == null) {
      return null;
    }
    Map<String, Object> values = new Yaml().load(defaultValuesStr);
    try {
      Map<String, Object> overrides =
          HelmUtils.convertYamlToMap(Files.readString(Path.of(overridesFile)));
      if (overrides != null) {
        HelmUtils.mergeYaml(values, overrides);
      }
    } catch (IOException e) {
      log.error("Could not read the generated helm overrides {}", overridesFile, e);
      return null;
    }
    return values;
  }

  @VisibleForTesting
  @Nullable
  PgDataOwnershipPostRenderer.PostRenderer maybeCreatePgDataOwnershipPostRenderer(
      String overridesFile) {
    if (!taskParams().reconcilePgDataOwnershipToRoot) {
      return null;
    }
    // pg_data only exists on the tserver pods, so the master StatefulSet needs nothing.
    if (taskParams().serverType != ServerType.TSERVER) {
      return null;
    }
    Map<String, Object> mergedValues = buildMergedHelmValues(overridesFile);
    if (mergedValues == null) {
      log.warn(
          "Could not read the chart values for {}; skipping the pg_data ownership reconcile."
              + " If the rolled back pods fail to start YSQL, this is why.",
          taskParams().ybSoftwareVersion);
      return null;
    }
    // The remaining skips are logged at info: each is a decision not to fix an ownership mismatch,
    // and a wrong diagnosis only surfaces later as a PostgreSQL FATAL.
    Integer effectiveRunAsUser = KubernetesUtil.getEffectiveDbRunAsUser(mergedValues);
    if (!Integer.valueOf(0).equals(effectiveRunAsUser)) {
      log.info(
          "Rollback target {} runs the DB as {}, not root; skipping the pg_data ownership"
              + " reconcile",
          taskParams().ybSoftwareVersion,
          effectiveRunAsUser);
      return null;
    }
    if (isEphemeralStorage(mergedValues)) {
      log.info("Storage is ephemeral; skipping the pg_data ownership reconcile");
      return null;
    }
    log.info(
        "Injecting the pg_data root ownership reconcile into the yb-tserver pods of release {}",
        taskParams().helmReleaseName);
    boolean newNamingStyle = newNamingStyle(taskParams().universeDetails.useNewHelmNamingStyle);
    return pgDataOwnershipPostRenderer.create(
        newNamingStyle,
        getDbImage(mergedValues),
        getImagePullPolicy(mergedValues),
        KubernetesUtil.getDataVolumeName(taskParams().helmReleaseName, newNamingStyle));
  }

  @SuppressWarnings("unchecked")
  private boolean isEphemeralStorage(Map<String, Object> mergedValues) {
    Object storage = mergedValues.get("storage");
    return storage instanceof Map
        && Boolean.TRUE.equals(((Map<String, Object>) storage).get("ephemeral"));
  }

  // Use the image the rolled back pods will themselves run, so pull secrets and air-gapped
  // registries keep working for the init container.
  private String getDbImage(Map<String, Object> mergedValues) {
    Map<String, Object> image = getImageValues(mergedValues);
    Object repository = image.get("repository");
    Object tag = image.get("tag");
    if (repository == null || tag == null) {
      throw new RuntimeException(
          String.format(
              "Could not resolve the database image for release %s from the %s chart values"
                  + " (Image.repository=%s, Image.tag=%s, Image keys=%s); cannot reconcile pg_data"
                  + " ownership for the rollback.",
              taskParams().helmReleaseName,
              taskParams().ybSoftwareVersion,
              repository,
              tag,
              image.keySet()));
    }
    return String.format("%s:%s", repository, tag);
  }

  private String getImagePullPolicy(Map<String, Object> mergedValues) {
    Object pullPolicy = getImageValues(mergedValues).get("pullPolicy");
    return pullPolicy == null ? "IfNotPresent" : String.valueOf(pullPolicy);
  }

  @SuppressWarnings("unchecked")
  private Map<String, Object> getImageValues(Map<String, Object> mergedValues) {
    Object image = mergedValues.get("Image");
    return image instanceof Map ? (Map<String, Object>) image : Collections.emptyMap();
  }

  /*
   * Do not allow certManager bootstrapSelfsigned, as YBA will not be able to
   * connect to the nodes. Instead, the YBA certificate should be used for TLS.
   */
  @SuppressWarnings("unchecked")
  private void preventBootstrapCA(Map<String, Object> values) {
    if (values.containsKey("tls")) {
      Map<String, Object> tlsInfo = (Map<String, Object>) values.get("tls");
      Boolean tlsEnabled = (Boolean) tlsInfo.getOrDefault("enabled", false);
      if (tlsEnabled && tlsInfo.containsKey("certManager")) {
        Map<String, Object> certManager = (Map<String, Object>) tlsInfo.get("certManager");
        Boolean certManagerEnabled = (Boolean) certManager.getOrDefault("enabled", false);
        Boolean bootstrapSelfsigned =
            (Boolean) certManager.getOrDefault("bootstrapSelfsigned", true);
        if (certManagerEnabled && bootstrapSelfsigned) {
          throw new RuntimeException("bootstrapSelfsigned is not supported");
        }
      }
    }
  }

  /*
   * Allow a K8SCertManager type of certificate to be used on a Universe only if
   * it also has the tls.certManager.enabled=true override. Note that when
   * K8SCertManager type of certificate is used, we automatically set
   * tls.certManager.enabled=true. However, the user could have specified an
   * explicit override setting it to false. This validation makes sure that the
   * user does not end up in such an unsupported configuration.
   */
  private void allowK8SCertManagerOnlyWithOverride(Map<String, Object> values) {
    Universe u = Universe.getOrBadRequest(taskParams().getUniverseUUID());
    if (u.getUniverseDetails().rootCA == null) {
      // nothing to validate on a Universe that does not have TLS enabled
      return;
    }
    CertificateInfo certInfo = CertificateInfo.get(u.getUniverseDetails().rootCA);
    boolean isK8SCertManager = certInfo.getCertType() == CertConfigType.K8SCertManager;
    boolean hasCertManagerOverride = hasCertManagerOverride(values);
    if (isK8SCertManager != hasCertManagerOverride) {
      throw new RuntimeException(
          "Use K8SCertManager type of certificate with the tls.certManager.enabled=true override.");
    }
  }

  @SuppressWarnings("unchecked")
  private boolean hasCertManagerOverride(Map<String, Object> values) {
    Map<String, Object> tlsInfo = (Map<String, Object>) values.getOrDefault("tls", null);
    if (tlsInfo != null) {
      Boolean tlsEnabled = (Boolean) tlsInfo.getOrDefault("enabled", false);
      if (tlsEnabled && tlsInfo.containsKey("certManager")) {
        Map<String, Object> certManager = (Map<String, Object>) tlsInfo.get("certManager");
        return (Boolean) certManager.getOrDefault("enabled", false);
      }
    }
    return false;
  }

  @SuppressWarnings("unchecked")
  private void ensureCertManagerSettings(Map<String, Object> values) {
    if (hasCertManagerOverride(values)) {
      // make sure useClusterIssuer and the appropriate issuer/clusterissuer name is
      // provided
      Map<String, Object> certManager =
          (Map<String, Object>) ((Map<String, Object>) values.get("tls")).get("certManager");

      if (certManager.containsKey("useCustomIssuer")
          && (Boolean) certManager.get("useCustomIssuer")) {
        String ybSoftwareVersion =
            (String) ((Map<String, Object>) values.get("Image")).getOrDefault("tag", "");
        if (!KubernetesUtil.isCustomIssuerSupported(ybSoftwareVersion)) {
          throw new RuntimeException(
              String.format(
                  "Custom Issuer is not supported for this Yugabyte version. "
                      + "Please upgrade to %s or later to use this feature.",
                  KubernetesUtil.MIN_VERSION_CUSTOM_ISSUER_SUPPORT_STABLE));
        }
      }
      if (!certManager.containsKey("useClusterIssuer")) {
        throw new RuntimeException(
            "useClusterIssuer is required when tls.certManager.enabled=true");
      }
      Boolean useClusterIssuer = (Boolean) certManager.get("useClusterIssuer");
      if (useClusterIssuer == null) {
        throw new RuntimeException(
            "useClusterIssuer is required when tls.certManager.enabled=true");
      }
      if (useClusterIssuer) {
        String clusterIssuerName = (String) certManager.getOrDefault("clusterIssuer", "");
        if (clusterIssuerName.isEmpty()) {
          throw new RuntimeException("clusterIssuer is required when useClusterIssuer=true");
        }
      } else {
        String issuerName = (String) certManager.getOrDefault("issuer", "");
        if (issuerName.isEmpty()) {
          throw new RuntimeException("issuer is required when useClusterIssuer=false");
        }
      }
    }
  }

  private List<String> getDnsNamesForSAN(boolean newNamingStyle, String kubeDomain) {
    List<String> dnsNames = new ArrayList<>(4);
    if (newNamingStyle) {
      dnsNames.add(
          String.format(
              "*.%s-yb-tservers.%s", taskParams().helmReleaseName, taskParams().namespace));
      dnsNames.add(
          String.format(
              "*.%s-yb-tservers.%s.svc.%s",
              taskParams().helmReleaseName, taskParams().namespace, kubeDomain));
      dnsNames.add(
          String.format(
              "*.%s-yb-masters.%s", taskParams().helmReleaseName, taskParams().namespace));
      dnsNames.add(
          String.format(
              "*.%s-yb-masters.%s.svc.%s",
              taskParams().helmReleaseName, taskParams().namespace, kubeDomain));
    } else {
      dnsNames.add(String.format("*.yb-tservers.%s", taskParams().namespace));
      dnsNames.add(String.format("*.yb-tservers.%s.svc.%s", taskParams().namespace, kubeDomain));
      dnsNames.add(String.format("*.yb-masters.%s", taskParams().namespace));
      dnsNames.add(String.format("*.yb-masters.%s.svc.%s", taskParams().namespace, kubeDomain));
    }
    return dnsNames;
  }

  /*
   * User configuring a K8SCertManager type of certificate on a Universe and setting
   * the corresponding azConfig enables the cert-manager integration for this
   * Universe. The name of Issuer/ClusterIssuer will come from the azConfig.
   * This method retrieves the necessary Helm values for cert-manager integration.
   */
  private Map<String, Object> getCertManagerHelmValues(
      Universe universe, Map<String, String> regionConfig, Map<String, String> azConfig) {
    Map<String, Object> certManager = new HashMap<>();
    String certManagerIssuerKind =
        KubernetesUtil.getK8sPropertyFromConfigOrDefault(
            null, regionConfig, azConfig, "CERT-MANAGER-ISSUER-KIND", null);
    String certManagerIssuerName =
        KubernetesUtil.getK8sPropertyFromConfigOrDefault(
            null, regionConfig, azConfig, "CERT-MANAGER-ISSUER-NAME", null);
    String certManagerIssuerGroup =
        KubernetesUtil.getK8sPropertyFromConfigOrDefault(
            null, regionConfig, azConfig, "CERT-MANAGER-ISSUER-GROUP", null);

    certManager.put("enabled", true);
    certManager.put("bootstrapSelfsigned", false);
    if (taskParams().useExistingServerCert) {
      certManager.put("useExistingServerCertificate", true);
    }

    if (!StringUtils.isEmpty(certManagerIssuerKind)
        && !StringUtils.isEmpty(certManagerIssuerName)) {

      // ClusterIssuer
      if (StringUtils.equals(certManagerIssuerKind, WellKnownIssuerKind.CLUSTER_ISSUER)) {
        certManager.put("useClusterIssuer", true);
        certManager.put("clusterIssuer", certManagerIssuerName);
      }
      // Issuer
      else if (StringUtils.equals(certManagerIssuerKind, WellKnownIssuerKind.ISSUER)) {
        certManager.put("useClusterIssuer", false);
        certManager.put("issuer", certManagerIssuerName);
      }
      // CustomIssuer
      else {
        certManager.put("useClusterIssuer", false);
        certManager.put("useCustomIssuer", true);
        Map<String, String> customIssuer = new HashMap<>();
        customIssuer.put("kind", certManagerIssuerKind);
        customIssuer.put("name", certManagerIssuerName);
        if (StringUtils.isNotEmpty(certManagerIssuerGroup)) {
          customIssuer.put("group", certManagerIssuerGroup);
        }
        certManager.put("customIssuer", customIssuer);
      }
      // Set commonNameRequired if runtimeConfig is set to true.
      if (confGetter.getConfForScope(universe, UniverseConfKeys.certManagerCommonNameRequired)) {
        certManager.put("certificates", new HashMap<>(Map.of("commonNameRequired", true)));
      }
    }
    return certManager;
  }

  /**
   * Helper method to handle auto-recovery from pending Helm upgrade state. Checks if auto-recovery
   * is enabled for the universe and performs recovery if needed.
   */
  private void handleHelmUpgradeAutoRecovery() {
    Universe helmUniverse = Universe.getOrBadRequest(taskParams().getUniverseUUID());
    if (confGetter.getConfForScope(helmUniverse, UniverseConfKeys.autoRecoverFromPendingUpgrade)) {
      kubernetesManagerFactory
          .getManager()
          .checkAndRecoverFromHelmPendingState(
              getConfig(), taskParams().helmReleaseName, taskParams().namespace);
    }
  }
}
