// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks;

import com.google.common.annotations.VisibleForTesting;
import com.google.common.collect.ImmutableMap;
import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.commissioner.TaskExecutor.SubTaskGroup;
import com.yugabyte.yw.commissioner.UpgradeTaskBase;
import com.yugabyte.yw.commissioner.UserTaskDetails;
import com.yugabyte.yw.commissioner.UserTaskDetails.SubTaskGroupType;
import com.yugabyte.yw.commissioner.tasks.subtasks.HandleKubernetesNamespacedServices;
import com.yugabyte.yw.commissioner.tasks.subtasks.KubernetesCheckNumPod;
import com.yugabyte.yw.commissioner.tasks.subtasks.KubernetesCommandExecutor;
import com.yugabyte.yw.commissioner.tasks.subtasks.KubernetesCommandExecutor.CommandType;
import com.yugabyte.yw.commissioner.tasks.subtasks.KubernetesCommandExecutor.FullMoveParams;
import com.yugabyte.yw.commissioner.tasks.subtasks.KubernetesWaitForPod;
import com.yugabyte.yw.commissioner.tasks.subtasks.ValidateNodeDiskSize;
import com.yugabyte.yw.common.KubernetesManagerFactory;
import com.yugabyte.yw.common.KubernetesPartitions;
import com.yugabyte.yw.common.KubernetesUtil;
import com.yugabyte.yw.common.PlacementInfoUtil;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.audit.otel.OtelCollectorUtil;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.common.export.TelemetryConfig;
import com.yugabyte.yw.common.helm.HelmUtils;
import com.yugabyte.yw.common.kms.util.EncryptionAtRestUtil;
import com.yugabyte.yw.forms.RollMaxBatchSize;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.ClusterType;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.models.AvailabilityZone;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.CloudSpecificInfo;
import com.yugabyte.yw.models.helpers.DeviceInfo;
import com.yugabyte.yw.models.helpers.MetricSourceState;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.PlacementInfo;
import com.yugabyte.yw.models.helpers.PlacementInfo.PlacementAZ;
import com.yugabyte.yw.models.helpers.UpgradeDetails.YsqlMajorVersionUpgradeState;
import java.io.IOException;
import java.time.Duration;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collection;
import java.util.Collections;
import java.util.Comparator;
import java.util.HashMap;
import java.util.HashSet;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.Map.Entry;
import java.util.Objects;
import java.util.Set;
import java.util.UUID;
import java.util.function.Function;
import java.util.stream.Collectors;
import java.util.stream.Stream;
import javax.annotation.Nullable;
import javax.inject.Inject;
import lombok.Builder;
import lombok.Getter;
import lombok.Setter;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.collections4.CollectionUtils;
import org.apache.commons.lang3.StringUtils;
import play.libs.Json;

@Slf4j
public abstract class KubernetesTaskBase extends UniverseDefinitionTaskBase {

  protected int leaderBacklistWaitTimeMs;
  protected boolean reconcilePgDataOwnershipToRoot = false;
  // Set when upgradePodsTask queues a tserver roll that adds tservers to the leader blacklist.
  private boolean leaderBlacklistQueued = false;
  public static final String K8S_NODE_YW_DATA_DIR = "/mnt/disk0/yw-data";
  protected final KubernetesManagerFactory kubernetesManagerFactory;

  @Inject
  protected KubernetesTaskBase(BaseTaskDependencies baseTaskDependencies) {
    this(baseTaskDependencies, null /* kubernetesManagerFactory */);
  }

  @Inject
  protected KubernetesTaskBase(
      BaseTaskDependencies baseTaskDependencies,
      KubernetesManagerFactory kubernetesManagerFactory) {
    super(baseTaskDependencies);
    this.kubernetesManagerFactory = kubernetesManagerFactory;
  }

  @Override
  protected boolean isBlacklistLeaders() {
    return false; // TODO: Modify blacklist is disabled by default for k8s now for some reason.
  }

  protected boolean isLeaderBlacklistQueued() {
    return leaderBlacklistQueued;
  }

  protected boolean isSkipPrechecks() {
    return false;
  }

  // Set only while withHelmNamingStyle or createPodInfoBothNamingStylesTask builds subtasks.
  @Nullable private Boolean helmNamingStyleOverride;
  private boolean podInfoBothNamingStyles;

  /**
   * Builds subtasks for a release of the given naming style, for a task that changes an old-style
   * and a new-style release of the same universe. The task params carry that style meanwhile, so
   * the builders name the release, namespace and resources for it. The executor subtasks also carry
   * it, as they otherwise read the style when they run, from the task params or the universe.
   */
  protected void withHelmNamingStyle(boolean newNamingStyle, Runnable buildSubtasks) {
    Boolean previousOverride = helmNamingStyleOverride;
    boolean previousStyle = taskParams().useNewHelmNamingStyle;
    helmNamingStyleOverride = newNamingStyle;
    taskParams().useNewHelmNamingStyle = newNamingStyle;
    try {
      buildSubtasks.run();
    } finally {
      helmNamingStyleOverride = previousOverride;
      taskParams().useNewHelmNamingStyle = previousStyle;
    }
  }

  /**
   * POD_INFO that lists the pods of both the old-style and the new-style release of each AZ in pi,
   * for a task that runs both releases of the same universe at once.
   */
  protected void createPodInfoBothNamingStylesTask(
      String universeName, PlacementInfo pi, boolean isReadOnlyCluster) {
    podInfoBothNamingStyles = true;
    try {
      createSingleKubernetesExecutorTask(
          universeName, KubernetesCommandExecutor.CommandType.POD_INFO, pi, isReadOnlyCluster);
    } finally {
      podInfoBothNamingStyles = false;
    }
  }

  protected TelemetryConfig getDesiredTelemetryConfig() {
    return OtelCollectorUtil.getPersistedTelemetryConfig(taskParams().getUniverseUUID());
  }

  /**
   * A read-replica-only edit carries no primary cluster, and the primary is not edited by it. Adds
   * a copy of the pre-edit primary to {@code target} when it has none, first in the list: the
   * checkpoint delta keeps the target's cluster order, so a rollback restores that order.
   */
  protected static void addPrimaryClusterIfMissing(
      UniverseDefinitionTaskParams target, UniverseDefinitionTaskParams before) {
    Cluster beforePrimary = before.getPrimaryCluster();
    if (target.getPrimaryCluster() == null && beforePrimary != null) {
      target.clusters.add(0, Json.fromJson(Json.toJson(beforePrimary), Cluster.class));
    }
  }

  public static class KubernetesPlacement {
    public PlacementInfo placementInfo;
    public Map<UUID, Integer> masters;
    public Map<UUID, Integer> tservers;
    public Map<UUID, Map<String, String>> configs;

    public KubernetesPlacement(PlacementInfo pi, boolean isReadOnlyCluster) {
      placementInfo = pi;
      masters = isReadOnlyCluster ? new HashMap<>() : PlacementInfoUtil.getNumMasterPerAZ(pi);
      tservers = PlacementInfoUtil.getNumTServerPerAZ(pi);
      // Mapping of the deployment zone and its corresponding Kubeconfig.
      configs = KubernetesUtil.getConfigPerAZ(pi);
    }
  }

  // TODO: move all varargs here PLAT-15007
  @Builder
  public static class PodUpgradeParams {
    public static PodUpgradeParams DEFAULT = PodUpgradeParams.builder().build();
    @Builder.Default public RollMaxBatchSize rollMaxBatchSize = new RollMaxBatchSize();
    @Builder.Default public int delayAfterStartup = 0;
  }

  @Getter
  @Setter
  public static class KubernetesUpgradeCommonParams {
    private String universeName;
    private String masterAddresses;
    private KubernetesPlacement placement;
    private String ybSoftwareVersion;
    private String universeOverrides;
    private Map<String, String> azOverrides;
    private boolean newNamingStyle;
    private boolean enableYbc;
    private String ybcSoftwareVersion;

    public KubernetesUpgradeCommonParams(
        Universe universe, Cluster cluster, RuntimeConfGetter confGetter) {
      UniverseDefinitionTaskParams universeParams = universe.getUniverseDetails();
      Cluster primaryCluster = universeParams.getPrimaryCluster();
      KubernetesPlacement primaryClusterPlacement =
          new KubernetesPlacement(primaryCluster.placementInfo, false /* isReadOnlyCluster */);
      Provider provider = Util.getSingleProvider(primaryCluster);

      this.universeName = universe.getName();
      this.newNamingStyle = universeParams.useNewHelmNamingStyle;
      this.masterAddresses =
          KubernetesUtil.computeMasterAddresses(
              primaryCluster.placementInfo,
              primaryClusterPlacement.masters,
              universeParams.nodePrefix,
              this.universeName,
              provider,
              universeParams.communicationPorts.masterRpcPort,
              this.newNamingStyle);
      this.ybSoftwareVersion = primaryCluster.userIntent.ybSoftwareVersion;
      // Overrides are always taken from the primary cluster
      this.universeOverrides = primaryCluster.userIntent.universeOverrides;
      this.azOverrides = primaryCluster.userIntent.azOverrides;
      if (this.azOverrides == null) {
        this.azOverrides = new HashMap<String, String>();
      }
      this.placement =
          primaryCluster.uuid != cluster.uuid
              ? new KubernetesPlacement(cluster.placementInfo, true /* isReadOnlyCluster */)
              : primaryClusterPlacement;
      this.enableYbc = universe.isYbcEnabled();
      this.ybcSoftwareVersion = confGetter.getGlobalConf(GlobalConfKeys.ybcStableVersion);
    }
  }

  public void createPodsTask(
      String universeName,
      KubernetesPlacement placement,
      String masterAddresses,
      boolean isReadOnlyCluster,
      boolean enableYbc) {
    createPodsTask(
        universeName,
        placement,
        masterAddresses,
        isReadOnlyCluster,
        enableYbc,
        true /* waitForReady */);
  }

  /**
   * @param waitForReady false makes helm install return without waiting for every pod to be Ready;
   *     the pods' containers are then waited for to run before the steps that use them.
   */
  public void createPodsTask(
      String universeName,
      KubernetesPlacement placement,
      String masterAddresses,
      boolean isReadOnlyCluster,
      boolean enableYbc,
      boolean waitForReady) {
    createPodsTask(
        universeName,
        placement,
        masterAddresses,
        null,
        null,
        new PlacementInfo(),
        isReadOnlyCluster,
        enableYbc,
        false /* usePreviousGflagsChecksum */,
        null /* skipAZs */,
        waitForReady);
  }

  public void createPodsTask(
      String universeName,
      KubernetesPlacement newPlacement,
      String masterAddresses,
      KubernetesPlacement currPlacement,
      ServerType serverType,
      PlacementInfo activeZones,
      boolean isReadOnlyCluster,
      boolean enableYbc) {
    createPodsTask(
        universeName,
        newPlacement,
        masterAddresses,
        currPlacement,
        serverType,
        activeZones,
        isReadOnlyCluster,
        enableYbc,
        false /* usePreviousGflagsChecksum */,
        null /* skipAZs */);
  }

  public void createPauseKubernetesUniverseTasks(String universeName) {
    Universe universe = Universe.getOrBadRequest(taskParams().getUniverseUUID());
    Cluster primaryCluster = taskParams().getPrimaryCluster();
    if (primaryCluster == null) {
      primaryCluster = universe.getUniverseDetails().getPrimaryCluster();
    }

    Provider provider = Util.getSingleProvider(primaryCluster);
    boolean isMultiAz = PlacementInfoUtil.isMultiAZ(provider);

    SubTaskGroup pauseGroup = createSubTaskGroup("Pause Kubernetes Universe");
    pauseGroup.setSubTaskGroupType(UserTaskDetails.SubTaskGroupType.Provisioning);

    KubernetesPlacement placement = new KubernetesPlacement(primaryCluster.placementInfo, false);

    for (Entry<UUID, Map<String, String>> entry : placement.configs.entrySet()) {
      UUID azUUID = entry.getKey();
      String azCode = isMultiAz ? AvailabilityZone.get(azUUID).getCode() : null;
      Map<String, String> config = entry.getValue();

      KubernetesCommandExecutor pauseTask =
          createPauseKubernetesUniverseTaskAZ(
              universeName,
              taskParams().nodePrefix,
              azCode,
              config,
              placement.masters.getOrDefault(azUUID, 0),
              false, // isReadOnlyCluster
              taskParams().useNewHelmNamingStyle,
              taskParams().getUniverseUUID());

      pauseGroup.addSubTask(pauseTask);
    }

    if (universe.getUniverseDetails().getReadOnlyClusters().size() > 0) {
      log.info("Creating pause Kubernetes universe tasks for read only cluster");
      Cluster readOnlyCluster = universe.getUniverseDetails().getReadOnlyClusters().get(0);
      KubernetesPlacement readOnlyPlacement =
          new KubernetesPlacement(readOnlyCluster.placementInfo, true);
      for (Entry<UUID, Map<String, String>> entry : readOnlyPlacement.configs.entrySet()) {
        UUID azUUID = entry.getKey();
        String azCode = isMultiAz ? AvailabilityZone.get(azUUID).getCode() : null;
        Map<String, String> config = entry.getValue();
        KubernetesCommandExecutor pauseReadonlyTask =
            createPauseKubernetesUniverseTaskAZ(
                universeName,
                taskParams().nodePrefix,
                azCode,
                config,
                0, // No masters in read only cluster
                true, // isReadOnlyCluster
                taskParams().useNewHelmNamingStyle,
                taskParams().getUniverseUUID());
        pauseGroup.addSubTask(pauseReadonlyTask);
      }
    }

    getRunnableTask().addSubTaskGroup(pauseGroup);
  }

  /**
   * Records whether the node_exporter sidecars serve TLS, as rendered for this DB version. Target
   * writes scrape the sidecars by this record, so only a task whose pods all came back on a newly
   * rendered template adds it.
   */
  protected void createRecordNodeExporterTlsTask(String softwareVersion) {
    createUpdateUniverseFieldsTask(
        u ->
            u.updateConfig(
                ImmutableMap.of(
                    Universe.NODE_EXPORTER_HTTPS,
                    String.valueOf(
                        KubernetesUtil.isNodeExporterSidecarTlsEnabled(
                            softwareVersion, u, confGetter)))));
  }

  public void createResumeKubernetesUniverseTasks() {
    Universe universe = Universe.getOrBadRequest(taskParams().getUniverseUUID());
    String universeName = universe.getName();
    log.info("Creating resume Kubernetes universe tasks for universe {}", universeName);
    Cluster primaryCluster = taskParams().getPrimaryCluster();
    if (primaryCluster == null) {
      primaryCluster = universe.getUniverseDetails().getPrimaryCluster();
    }

    Provider provider = Util.getSingleProvider(primaryCluster);
    boolean isMultiAz = PlacementInfoUtil.isMultiAZ(provider);
    UUID providerUUID = provider.getUuid();

    SubTaskGroup resumeGroup = createSubTaskGroup("Resume Kubernetes Universe");
    resumeGroup.setSubTaskGroupType(UserTaskDetails.SubTaskGroupType.Provisioning);

    KubernetesPlacement placement = new KubernetesPlacement(primaryCluster.placementInfo, false);

    for (Entry<UUID, Map<String, String>> entry : placement.configs.entrySet()) {
      UUID azUUID = entry.getKey();
      String azCode = isMultiAz ? AvailabilityZone.get(azUUID).getCode() : null;
      Map<String, String> config = entry.getValue();

      KubernetesCommandExecutor resumeTask =
          createResumeKubernetesUniverseTaskAZ(
              universeName,
              taskParams().nodePrefix,
              azCode,
              config,
              placement.masters.getOrDefault(azUUID, 0),
              false, // isReadOnlyCluster
              taskParams().useNewHelmNamingStyle,
              taskParams().getUniverseUUID(),
              providerUUID);

      resumeGroup.addSubTask(resumeTask);
    }

    if (universe.getUniverseDetails().getReadOnlyClusters().size() > 0) {
      log.info("Creating resume Kubernetes universe tasks for read only cluster");
      Cluster readOnlyCluster = universe.getUniverseDetails().getReadOnlyClusters().get(0);
      providerUUID = Util.getSingleProviderUUID(readOnlyCluster);
      KubernetesPlacement readOnlyPlacement =
          new KubernetesPlacement(readOnlyCluster.placementInfo, true);
      for (Entry<UUID, Map<String, String>> entry : readOnlyPlacement.configs.entrySet()) {
        UUID azUUID = entry.getKey();
        String azCode = isMultiAz ? AvailabilityZone.get(azUUID).getCode() : null;
        Map<String, String> config = entry.getValue();
        KubernetesCommandExecutor resumeReadonlyTask =
            createResumeKubernetesUniverseTaskAZ(
                universeName,
                taskParams().nodePrefix,
                azCode,
                config,
                0, // No masters in read only cluster
                true, // isReadOnlyCluster
                taskParams().useNewHelmNamingStyle,
                taskParams().getUniverseUUID(),
                providerUUID);
        resumeGroup.addSubTask(resumeReadonlyTask);
      }
    }
    getRunnableTask().addSubTaskGroup(resumeGroup);

    // Wait for nodes to start after resume
    List<NodeDetails> tserverNodeList = universe.getTServers();
    List<NodeDetails> masterNodeList = universe.getMasters();
    createWaitForServersTasks(tserverNodeList, ServerType.TSERVER);
    createWaitForServersTasks(masterNodeList, ServerType.MASTER);
    createWaitForYbcServerTask(tserverNodeList);

    createUnivManageAlertDefinitionsTask(true).setSubTaskGroupType(SubTaskGroupType.ResumeUniverse);

    createSwamperTargetUpdateTask(false);

    createMarkSourceMetricsTask(universe, MetricSourceState.ACTIVE)
        .setSubTaskGroupType(SubTaskGroupType.ResumeUniverse);

    createUpdateUniverseFieldsTask(
        u -> {
          UniverseDefinitionTaskParams details = u.getUniverseDetails();
          details.universePaused = false;
          u.setUniverseDetails(details);
        });
  }

  /**
   * @param skipAZs AZs this call does not touch.
   *     <p>Used by an edit that fully moves serverType in those AZs. The full move builds their new
   *     pods itself, so this call must not add pods to their old StatefulSets.
   *     <p>Example: an edit changes the tserver storage class, which K8s cannot change on an
   *     existing StatefulSet. The AZs are fully moved for tservers and passed here.
   */
  public void createPodsTask(
      String universeName,
      KubernetesPlacement newPlacement,
      String masterAddresses,
      KubernetesPlacement currPlacement,
      ServerType serverType,
      PlacementInfo activeZones,
      boolean isReadOnlyCluster,
      boolean enableYbc,
      boolean usePreviousGflagsChecksum,
      @Nullable Set<UUID> skipAZs) {
    createPodsTask(
        universeName,
        newPlacement,
        masterAddresses,
        currPlacement,
        serverType,
        activeZones,
        isReadOnlyCluster,
        enableYbc,
        usePreviousGflagsChecksum,
        skipAZs,
        true /* waitForReady */);
  }

  private void createPodsTask(
      String universeName,
      KubernetesPlacement newPlacement,
      String masterAddresses,
      KubernetesPlacement currPlacement,
      ServerType serverType,
      PlacementInfo activeZones,
      boolean isReadOnlyCluster,
      boolean enableYbc,
      boolean usePreviousGflagsChecksum,
      @Nullable Set<UUID> skipAZs,
      boolean waitForReady) {
    String ybSoftwareVersion;
    Cluster primaryCluster;

    Universe universe = Universe.getOrBadRequest(taskParams().getUniverseUUID());
    if (isReadOnlyCluster) {
      ybSoftwareVersion = taskParams().getReadOnlyClusters().get(0).userIntent.ybSoftwareVersion;
      primaryCluster = taskParams().getPrimaryCluster();
      if (primaryCluster == null) {
        primaryCluster = universe.getUniverseDetails().getPrimaryCluster();
      }
      String primaryClusterVersion = primaryCluster.userIntent.ybSoftwareVersion;
      if (!primaryClusterVersion.equals(ybSoftwareVersion)) {
        String msg =
            String.format(
                "Read cluster software version %s is not matching with"
                    + " primary cluster software version %s",
                ybSoftwareVersion, primaryClusterVersion);
        throw new IllegalArgumentException(msg);
      }
    } else {
      primaryCluster = taskParams().getPrimaryCluster();
      ybSoftwareVersion = primaryCluster.userIntent.ybSoftwareVersion;
    }

    boolean edit = currPlacement != null;

    Provider provider =
        isReadOnlyCluster
            ? Util.getSingleProvider(taskParams().getReadOnlyClusters().get(0))
            : Util.getSingleProvider(taskParams().getPrimaryCluster());
    boolean isMultiAz = PlacementInfoUtil.isMultiAZ(provider);
    Map<UUID, Map<String, String>> activeDeploymentConfigs =
        KubernetesUtil.getConfigPerAZ(activeZones);
    // Only used for new deployments, so maybe empty.
    SubTaskGroup createNamespaces =
        createSubTaskGroup(
            KubernetesCommandExecutor.CommandType.CREATE_NAMESPACE.getSubTaskGroupName());
    createNamespaces.setSubTaskGroupType(SubTaskGroupType.Provisioning);

    SubTaskGroup applySecrets =
        createSubTaskGroup(
            KubernetesCommandExecutor.CommandType.APPLY_SECRET.getSubTaskGroupName());
    applySecrets.setSubTaskGroupType(SubTaskGroupType.Provisioning);

    SubTaskGroup helmInstalls =
        createSubTaskGroup(
            KubernetesCommandExecutor.CommandType.HELM_INSTALL.getSubTaskGroupName());
    helmInstalls.setSubTaskGroupType(SubTaskGroupType.Provisioning);

    SubTaskGroup podsWait =
        createSubTaskGroup(KubernetesCheckNumPod.CommandType.WAIT_FOR_PODS.getSubTaskGroupName());
    podsWait.setSubTaskGroupType(SubTaskGroupType.Provisioning);

    Map<String, Object> universeOverrides =
        HelmUtils.convertYamlToMap(primaryCluster.userIntent.universeOverrides);
    Map<String, String> azsOverrides = primaryCluster.userIntent.azOverrides;
    if (azsOverrides == null) {
      azsOverrides = new HashMap<>();
    }

    Set<UUID> namespaceServiceOwners;
    try {
      namespaceServiceOwners =
          KubernetesUtil.getNSScopedServiceOwners(
              taskParams(),
              universe.getConfig(),
              isReadOnlyCluster ? ClusterType.ASYNC : ClusterType.PRIMARY);
    } catch (IOException e) {
      throw new RuntimeException("Parsing overrides failed!", e.getCause());
    }

    // The AZs that deploy into each AZ's namespace, which the AZs in one Kubernetes cluster share
    // with the new naming style. The namespace and pull secret subtasks of all of them then apply
    // the same labels. AZs in other clusters have their own namespace of the same name.
    Map<String, PlacementInfo> placementPerNamespace = new HashMap<>();
    Map<UUID, PlacementInfo> namespacePlacementPerAZ = new HashMap<>();
    for (Entry<UUID, Map<String, String>> entry : newPlacement.configs.entrySet()) {
      String clusterNamespace =
          KubernetesUtil.getKubernetesNamespace(
              isMultiAz,
              taskParams().nodePrefix,
              isMultiAz ? AvailabilityZone.get(entry.getKey()).getCode() : null,
              entry.getValue(),
              taskParams().useNewHelmNamingStyle,
              isReadOnlyCluster,
              true /* addKubeClusterPrefix */);
      PlacementInfo namespacePlacement =
          placementPerNamespace.computeIfAbsent(clusterNamespace, ns -> new PlacementInfo());
      PlacementInfoUtil.addPlacementZone(entry.getKey(), namespacePlacement);
      namespacePlacementPerAZ.put(entry.getKey(), namespacePlacement);
    }

    for (Entry<UUID, Map<String, String>> entry : newPlacement.configs.entrySet()) {
      UUID azUUID = entry.getKey();
      String azCode = isMultiAz ? AvailabilityZone.get(azUUID).getCode() : null;

      if (CollectionUtils.isNotEmpty(skipAZs) && skipAZs.contains(azUUID)) {
        log.debug("Skipping create pods task for AZ {}", azUUID);
        continue;
      }

      if (!newPlacement.masters.containsKey(azUUID) && serverType == ServerType.MASTER) {
        continue;
      }

      // If set of owners contains this azUUID, make this the namespaced scope services owner
      boolean namespacedServiceReleaseOwner = namespaceServiceOwners.contains(azUUID);

      Map<String, String> config = entry.getValue();

      PlacementInfo tempPI = new PlacementInfo();
      PlacementInfoUtil.addPlacementZone(azUUID, tempPI);

      int currNumTservers = 0, currNumMasters = 0;
      int newNumMasters = newPlacement.masters.getOrDefault(azUUID, 0);
      int newNumTservers = newPlacement.tservers.getOrDefault(azUUID, 0);

      PlacementAZ newPlacementAZ = newPlacement.placementInfo.findByAZUUID(azUUID);
      tempPI.cloudList.get(0).regionList.get(0).azList.get(0).numNodesInAZ = newNumTservers;
      tempPI.cloudList.get(0).regionList.get(0).azList.get(0).replicationFactor = newNumMasters;
      tempPI.cloudList.get(0).regionList.get(0).azList.get(0).masterStsIndex =
          newPlacementAZ.masterStsIndex;
      tempPI.cloudList.get(0).regionList.get(0).azList.get(0).tsStsIndex =
          newPlacementAZ.tsStsIndex;

      if (edit) {
        currNumMasters = currPlacement.masters.getOrDefault(azUUID, 0);
        currNumTservers = currPlacement.tservers.getOrDefault(azUUID, 0);
        // If the num pods are now less, we do not want to add anything,
        // so we skip.
        if (serverType == ServerType.MASTER) {
          if (newNumMasters <= currNumMasters) {
            continue;
          }
          // When adding new masters, we want to not increase the number of tservers
          // in the same operation.
          tempPI.cloudList.get(0).regionList.get(0).azList.get(0).numNodesInAZ = currNumTservers;
        } else {
          if (newNumTservers <= currNumTservers) {
            continue;
          }
        }
      }

      String azOverridesStr =
          azsOverrides.get(PlacementInfoUtil.getAZNameFromUUID(provider, azUUID));
      Map<String, Object> azOverrides = HelmUtils.convertYamlToMap(azOverridesStr);

      // This will always be false in the case of a new universe.
      if (activeDeploymentConfigs.containsKey(azUUID)) {
        // Helm Upgrade
        // This is a scale operation that should only bring up the newly added pods; it must not
        // roll any existing pod. Never set partition to 0 here: a prior non-restart change may
        // have advanced the StatefulSet template without rolling pods, and partition 0 would make
        // the controller reconcile (restart) all existing pods at once. So always set partition to
        // the count of pods that must be protected (new pods come up via the replica increase
        // regardless of partition):
        // 1) Adding masters: protect existing masters/tservers; new masters start in shell mode.
        // 2) Adding tservers: protect existing tservers and all masters (master addresses are
        //    unchanged when only tservers are added).
        int tserverPartition = currNumTservers;
        int masterPartition = serverType == ServerType.MASTER ? currNumMasters : newNumMasters;
        // Tservers are added after every master step, so the master StatefulSets already have the
        // target disk spec, which can differ from the saved one after a full move of masters. An
        // AZ that had no masters has no master StatefulSet yet, so its masters start with the
        // target spec too.
        helmInstalls.addSubTask(
            createKubernetesExecutorTaskForServerType(
                universeName,
                CommandType.HELM_UPGRADE,
                tempPI,
                azCode,
                masterAddresses,
                ybSoftwareVersion,
                serverType,
                config,
                masterPartition,
                tserverPartition,
                universeOverrides,
                azOverrides,
                isReadOnlyCluster,
                enableYbc,
                usePreviousGflagsChecksum,
                false /* namespacedServiceReleaseOwner */,
                null /* ysqlMajorVersionUpgradeState */,
                null /* moveParams */,
                null /* oldMasterDiskSize */,
                null /* oldTserverDiskSize */,
                serverType == ServerType.TSERVER
                    || currNumMasters == 0 /* useNewMasterDeviceInfo */,
                false /* useNewTserverDeviceInfo */));

        // When adding masters, the number of tservers will be still the same as before.
        // They get added later.
        int podsToWaitFor =
            serverType == ServerType.MASTER
                ? newNumMasters + currNumTservers
                : newNumMasters + newNumTservers;
        podsWait.addSubTask(
            createKubernetesCheckPodNumTask(
                universeName,
                KubernetesCheckNumPod.CommandType.WAIT_FOR_PODS,
                azCode,
                config,
                podsToWaitFor,
                isReadOnlyCluster));
      } else {
        // Don't create the namespace if user has provided
        // KUBENAMESPACE value, as we might not have access to list or
        // create namespaces in such cases.
        if (config.get("KUBENAMESPACE") == null) {
          // Create the namespaces of the deployment.
          createNamespaces.addSubTask(
              createKubernetesExecutorTask(
                  universeName,
                  KubernetesCommandExecutor.CommandType.CREATE_NAMESPACE,
                  namespacePlacementPerAZ.get(azUUID),
                  azCode,
                  config,
                  isReadOnlyCluster));
        }

        // Apply the necessary pull secret to each namespace.
        applySecrets.addSubTask(
            createKubernetesExecutorTask(
                universeName,
                KubernetesCommandExecutor.CommandType.APPLY_SECRET,
                namespacePlacementPerAZ.get(azUUID),
                azCode,
                config,
                isReadOnlyCluster));

        // Create the helm deployments.
        helmInstalls.addSubTask(
            createKubernetesExecutorTask(
                universeName,
                KubernetesCommandExecutor.CommandType.HELM_INSTALL,
                tempPI,
                azCode,
                // A helm install with a master list starts masters that create a new universe
                // (master_join_existing_universe=false). The masters an edit adds must join the
                // existing one. The new AZ has no tservers yet, so the chart's own list reaches
                // none.
                edit && serverType == ServerType.MASTER ? "" : masterAddresses,
                ybSoftwareVersion,
                config,
                universeOverrides,
                azOverrides,
                isReadOnlyCluster,
                enableYbc,
                false /* usePreviousGflagsChecksum */,
                namespacedServiceReleaseOwner,
                waitForReady));
        // Without helm's wait, the steps after the install would read and copy into pods that may
        // not exist or run yet.
        if (!waitForReady) {
          podsWait.addSubTask(
              createKubernetesCheckPodNumTask(
                  universeName,
                  KubernetesCheckNumPod.CommandType.WAIT_FOR_RUNNING_PODS,
                  azCode,
                  config,
                  newNumMasters + newNumTservers,
                  isReadOnlyCluster));
        }

        // Add zone to active configs.
        PlacementInfoUtil.addPlacementZone(azUUID, activeZones);
      }
    }

    getRunnableTask().addSubTaskGroup(createNamespaces);
    getRunnableTask().addSubTaskGroup(applySecrets);
    getRunnableTask().addSubTaskGroup(helmInstalls);
    getRunnableTask().addSubTaskGroup(podsWait);
  }

  /*
  Performs the updates to the helm charts to modify the master addresses as well as
  update the instance type.
  */
  public void upgradePodsTask(
      String universeName,
      KubernetesPlacement newPlacement,
      String masterAddresses,
      KubernetesPlacement currPlacement,
      ServerType serverType,
      String softwareVersion,
      int waitTime,
      String universeOverridesStr,
      Map<String, String> azsOverrides,
      boolean newNamingStyle,
      boolean isReadOnlyCluster) {
    upgradePodsTask(
        universeName,
        newPlacement,
        masterAddresses,
        currPlacement,
        serverType,
        softwareVersion,
        waitTime,
        universeOverridesStr,
        azsOverrides,
        newNamingStyle,
        isReadOnlyCluster,
        CommandType.HELM_UPGRADE);
  }

  public void upgradePodsTask(
      String universeName,
      KubernetesPlacement newPlacement,
      String masterAddresses,
      KubernetesPlacement currPlacement,
      ServerType serverType,
      String softwareVersion,
      int waitTime,
      String universeOverridesStr,
      Map<String, String> azsOverrides,
      boolean newNamingStyle,
      boolean isReadOnlyCluster,
      CommandType commandType) {
    upgradePodsTask(
        universeName,
        newPlacement,
        masterAddresses,
        currPlacement,
        serverType,
        softwareVersion,
        universeOverridesStr,
        azsOverrides,
        newNamingStyle,
        isReadOnlyCluster,
        commandType,
        false,
        null,
        PodUpgradeParams.DEFAULT,
        null /* ysqlMajorVersionUpgradeState */,
        null /* rootCAUUID */,
        null /* skipAZs */);
  }

  public void upgradePodsNonRolling(
      String universeName,
      KubernetesPlacement placement,
      String masterAddresses,
      ServerType serverType,
      String softwareVersion,
      String universeOverridesStr,
      Map<String, String> azsOverrides,
      boolean newNamingStyle,
      boolean isReadOnlyCluster,
      boolean enableYbc,
      String ybcSoftwareVersion,
      YsqlMajorVersionUpgradeState ysqlMajorVersionUpgradeState,
      UUID rootCAUUID) {
    Cluster primaryCluster = taskParams().getPrimaryCluster();
    if (primaryCluster == null) {
      primaryCluster =
          Universe.getOrBadRequest(taskParams().getUniverseUUID())
              .getUniverseDetails()
              .getPrimaryCluster();
    }
    Provider provider =
        isReadOnlyCluster
            ? Util.getSingleProvider(taskParams().getReadOnlyClusters().get(0))
            : Util.getSingleProvider(primaryCluster);
    boolean isMultiAz = PlacementInfoUtil.isMultiAZ(provider);
    String nodePrefix = taskParams().nodePrefix;

    Map<UUID, ServerType> serversToUpdate = getServersToUpdateAzMap(placement, serverType);

    Map<String, Object> universeOverrides = HelmUtils.convertYamlToMap(universeOverridesStr);
    SubTaskGroup helmUpgrade =
        createSubTaskGroup(CommandType.HELM_UPGRADE.getSubTaskGroupName(), true);
    SubTaskGroup allPodsDelete =
        createSubTaskGroup(CommandType.DELETE_ALL_SERVER_TYPE_PODS.getSubTaskGroupName(), true);
    SubTaskGroup waitForPodsLive =
        createSubTaskGroup(
            KubernetesWaitForPod.CommandType.WAIT_FOR_POD.getSubTaskGroupName(), true);
    SubTaskGroup restoreUpdateStrategy =
        createSubTaskGroup(CommandType.HELM_UPGRADE.getSubTaskGroupName(), true);
    List<NodeDetails> tserverNodes = new ArrayList<>();
    List<NodeDetails> masterNodes = new ArrayList<>();
    serversToUpdate.entrySet().stream()
        .forEach(
            serverEntry -> {
              UUID azUUID = serverEntry.getKey();
              ServerType sType = serverEntry.getValue();
              PlacementInfo tempPI = new PlacementInfo();
              PlacementInfoUtil.addPlacementZone(azUUID, tempPI);
              String azCode = isMultiAz ? AvailabilityZone.get(azUUID).getCode() : null;
              PlacementAZ placementAZ = placement.placementInfo.findByAZUUID(azUUID);

              int numTservers = placement.tservers.getOrDefault(azUUID, 0);
              int numMasters = placement.masters.getOrDefault(azUUID, 0);
              tempPI.cloudList.get(0).regionList.get(0).azList.get(0).numNodesInAZ = numTservers;
              tempPI.cloudList.get(0).regionList.get(0).azList.get(0).replicationFactor =
                  numMasters;
              tempPI.cloudList.get(0).regionList.get(0).azList.get(0).masterStsIndex =
                  placementAZ.masterStsIndex;
              tempPI.cloudList.get(0).regionList.get(0).azList.get(0).tsStsIndex =
                  placementAZ.tsStsIndex;

              Map<String, String> config = placement.configs.get(azUUID);
              String azOverridesStr =
                  azsOverrides.get(PlacementInfoUtil.getAZNameFromUUID(provider, azUUID));
              Map<String, Object> azOverrides = HelmUtils.convertYamlToMap(azOverridesStr);
              helmUpgrade.addSubTask(
                  getSingleNonRollingKubernetesExecutorTaskForServerTypeTask(
                      universeName,
                      CommandType.HELM_UPGRADE,
                      tempPI,
                      azCode,
                      masterAddresses,
                      softwareVersion,
                      sType,
                      config,
                      universeOverrides,
                      azOverrides,
                      isReadOnlyCluster,
                      enableYbc,
                      ysqlMajorVersionUpgradeState,
                      rootCAUUID));
              allPodsDelete.addSubTask(
                  getSingleKubernetesExecutorTaskForServerTypeTask(
                      universeName,
                      CommandType.DELETE_ALL_SERVER_TYPE_PODS,
                      null,
                      azCode,
                      masterAddresses,
                      null,
                      sType,
                      config,
                      0,
                      0,
                      null,
                      null,
                      isReadOnlyCluster,
                      null,
                      null,
                      false,
                      null,
                      false /* usePreviousGflagsChecksum */,
                      null /* previousGflagsChecksumMap */,
                      false /* usePreviousCertChecksum */,
                      null /* previousCertChecksum */,
                      false, /* useNewMasterDeviceInfo */
                      false /* useNewTserverDeviceInfo */,
                      ysqlMajorVersionUpgradeState,
                      null /* rootCAUUID */));

              if (sType.equals(ServerType.EITHER)) {
                waitForAllServerTypePodsTask(
                    tserverNodes,
                    waitForPodsLive,
                    numTservers,
                    ServerType.TSERVER,
                    azCode,
                    nodePrefix,
                    isMultiAz,
                    newNamingStyle,
                    universeName,
                    isReadOnlyCluster,
                    config,
                    placementAZ.tsStsIndex);
                waitForAllServerTypePodsTask(
                    masterNodes,
                    waitForPodsLive,
                    numMasters,
                    ServerType.MASTER,
                    azCode,
                    nodePrefix,
                    isMultiAz,
                    newNamingStyle,
                    universeName,
                    isReadOnlyCluster,
                    config,
                    placementAZ.masterStsIndex);
              } else if (sType.equals(ServerType.MASTER)) {
                waitForAllServerTypePodsTask(
                    masterNodes,
                    waitForPodsLive,
                    numMasters,
                    ServerType.MASTER,
                    azCode,
                    nodePrefix,
                    isMultiAz,
                    newNamingStyle,
                    universeName,
                    isReadOnlyCluster,
                    config,
                    placementAZ.masterStsIndex);
              } else if (sType.equals(ServerType.TSERVER)) {
                waitForAllServerTypePodsTask(
                    tserverNodes,
                    waitForPodsLive,
                    numTservers,
                    ServerType.TSERVER,
                    azCode,
                    nodePrefix,
                    isMultiAz,
                    newNamingStyle,
                    universeName,
                    isReadOnlyCluster,
                    config,
                    placementAZ.tsStsIndex);
              }
              // When changing strategy back to Rolling, we need to keep partition for
              // server which was "not" upgraded to num_pods, as keeping partition to 0
              // will lead to unexpected restarts for server types for which we don't need
              // restarts. For eg. Setting Immutable YBC after non-restart gflags upgrade on
              // master.
              int masterPartition =
                  Arrays.asList(
                              UniverseTaskBase.ServerType.MASTER,
                              UniverseTaskBase.ServerType.EITHER)
                          .contains(sType)
                      ? 0
                      : numMasters;
              int tserverPartition =
                  Arrays.asList(
                              UniverseTaskBase.ServerType.EITHER,
                              UniverseTaskBase.ServerType.TSERVER)
                          .contains(sType)
                      ? 0
                      : numTservers;
              restoreUpdateStrategy.addSubTask(
                  getSingleKubernetesExecutorTaskForServerTypeTask(
                      universeName,
                      CommandType.HELM_UPGRADE,
                      tempPI,
                      azCode,
                      masterAddresses,
                      softwareVersion,
                      sType,
                      config,
                      masterPartition,
                      tserverPartition,
                      universeOverrides,
                      azOverrides,
                      isReadOnlyCluster,
                      null,
                      null,
                      enableYbc,
                      null,
                      false /* usePreviousGflagsChecksum */,
                      null /* previousGflagsChecksumMap */,
                      false /* usePreviousCertChecksum */,
                      null /* previousCertChecksum */,
                      false, /* useNewMasterDeviceInfo */
                      false /* useNewTserverDeviceInfo */,
                      ysqlMajorVersionUpgradeState,
                      null /* rootCAUUID */));
            });
    getRunnableTask().addSubTaskGroup(helmUpgrade);
    getRunnableTask().addSubTaskGroup(allPodsDelete);
    getRunnableTask().addSubTaskGroup(waitForPodsLive);
    getRunnableTask().addSubTaskGroup(restoreUpdateStrategy);
    createTransferXClusterCertsCopyTasks(
        Stream.concat(tserverNodes.stream(), masterNodes.stream()).collect(Collectors.toList()),
        getUniverse(),
        SubTaskGroupType.ConfigureUniverse);
    if (serverType.equals(ServerType.EITHER)) {
      createWaitForServersTasks(masterNodes, ServerType.MASTER)
          .setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);
      SubTaskGroup setEncKeys =
          createSetActiveUniverseKeysTask().setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);
      getRunnableTask().addSubTaskGroup(setEncKeys);
      createWaitForServersTasks(tserverNodes, ServerType.TSERVER)
          .setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);
    } else if (serverType.equals(ServerType.TSERVER)) {
      createWaitForServersTasks(tserverNodes, ServerType.TSERVER)
          .setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);
    } else if (serverType.equals(ServerType.MASTER)) {
      createWaitForServersTasks(masterNodes, ServerType.MASTER)
          .setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);
      SubTaskGroup setEncKeys =
          createSetActiveUniverseKeysTask().setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);
      getRunnableTask().addSubTaskGroup(setEncKeys);
    }
  }

  /**
   * @param waitForReady false makes the helm upgrades skip waiting for the pods to be Ready, as
   *     universe create needs while a tserver readiness probe can't pass yet.
   */
  public void upgradePodsNonRestart(
      String universeName,
      KubernetesPlacement placement,
      String masterAddresses,
      ServerType serverType,
      String softwareVersion,
      String universeOverridesStr,
      Map<String, String> azsOverrides,
      boolean newNamingStyle,
      boolean isReadOnlyCluster,
      boolean enableYbc,
      String ybcSoftwareVersion,
      boolean waitForReady) {
    upgradePodsNonRestart(
        universeName,
        placement,
        masterAddresses,
        serverType,
        softwareVersion,
        universeOverridesStr,
        azsOverrides,
        newNamingStyle,
        isReadOnlyCluster,
        enableYbc,
        ybcSoftwareVersion,
        null /* ysqlMajorVersionUpgradeState */,
        null /* rootCAUUID */,
        new HashSet<>() /* skipMasterAZs */,
        new HashSet<>() /* skipTserverAZs */,
        Collections.emptyMap() /* keepDiskSpecAZs */,
        Collections.emptySet() /* newMasterSpecAZs */,
        waitForReady);
  }

  public void upgradePodsNonRestart(
      String universeName,
      KubernetesPlacement placement,
      String masterAddresses,
      ServerType serverType,
      String softwareVersion,
      String universeOverridesStr,
      Map<String, String> azsOverrides,
      boolean newNamingStyle,
      boolean isReadOnlyCluster,
      boolean enableYbc,
      String ybcSoftwareVersion) {
    upgradePodsNonRestart(
        universeName,
        placement,
        masterAddresses,
        serverType,
        softwareVersion,
        universeOverridesStr,
        azsOverrides,
        newNamingStyle,
        isReadOnlyCluster,
        enableYbc,
        ybcSoftwareVersion,
        null /* ysqlMajorVersionUpgradeState */);
  }

  public void upgradePodsNonRestart(
      String universeName,
      KubernetesPlacement placement,
      String masterAddresses,
      ServerType serverType,
      String softwareVersion,
      String universeOverridesStr,
      Map<String, String> azsOverrides,
      boolean newNamingStyle,
      boolean isReadOnlyCluster,
      boolean enableYbc,
      String ybcSoftwareVersion,
      YsqlMajorVersionUpgradeState ysqlMajorVersionUpgradeState) {
    upgradePodsNonRestart(
        universeName,
        placement,
        masterAddresses,
        serverType,
        softwareVersion,
        universeOverridesStr,
        azsOverrides,
        newNamingStyle,
        isReadOnlyCluster,
        enableYbc,
        ybcSoftwareVersion,
        ysqlMajorVersionUpgradeState,
        null /* rootCAUUID */);
  }

  public void upgradePodsNonRestart(
      String universeName,
      KubernetesPlacement placement,
      String masterAddresses,
      ServerType serverType,
      String softwareVersion,
      String universeOverridesStr,
      Map<String, String> azsOverrides,
      boolean newNamingStyle,
      boolean isReadOnlyCluster,
      boolean enableYbc,
      String ybcSoftwareVersion,
      YsqlMajorVersionUpgradeState ysqlMajorVersionUpgradeState,
      UUID rootCAUUID) {
    upgradePodsNonRestart(
        universeName,
        placement,
        masterAddresses,
        serverType,
        softwareVersion,
        universeOverridesStr,
        azsOverrides,
        newNamingStyle,
        isReadOnlyCluster,
        enableYbc,
        ybcSoftwareVersion,
        ysqlMajorVersionUpgradeState,
        rootCAUUID,
        new HashSet<>() /* skipMasterAZs */,
        new HashSet<>() /* skipTserverAZs */);
  }

  public void upgradePodsNonRestart(
      String universeName,
      KubernetesPlacement placement,
      String masterAddresses,
      ServerType serverType,
      String softwareVersion,
      String universeOverridesStr,
      Map<String, String> azsOverrides,
      boolean newNamingStyle,
      boolean isReadOnlyCluster,
      boolean enableYbc,
      String ybcSoftwareVersion,
      YsqlMajorVersionUpgradeState ysqlMajorVersionUpgradeState,
      UUID rootCAUUID,
      Set<UUID> skipMasterAZs,
      Set<UUID> skipTserverAZs) {
    upgradePodsNonRestart(
        universeName,
        placement,
        masterAddresses,
        serverType,
        softwareVersion,
        universeOverridesStr,
        azsOverrides,
        newNamingStyle,
        isReadOnlyCluster,
        enableYbc,
        ybcSoftwareVersion,
        ysqlMajorVersionUpgradeState,
        rootCAUUID,
        skipMasterAZs,
        skipTserverAZs,
        Collections.emptyMap() /* keepDiskSpecAZs */,
        Collections.emptySet() /* newMasterSpecAZs */);
  }

  /**
   * @param skipMasterAZs AZs this call does not render. Read when serverType is MASTER or EITHER.
   *     Each AZ is one helm release holding both its master and tserver StatefulSets, so a skipped
   *     AZ is not rendered at all.
   *     <p>Callers pass the AZs that another step of the edit renders. Example: in an edit that
   *     changes the master storage class, the full move renders the AZs it moves, so the other
   *     renders of that edit skip them.
   * @param skipTserverAZs AZs this call does not render. Read instead of skipMasterAZs when
   *     serverType is TSERVER, as for a read replica.
   * @param keepDiskSpecAZs AZs to render with the disk spec their StatefulSets run with now, not
   *     the edit's new spec. Pass the AZs whose StatefulSets the edit has not resized or replaced
   *     yet when this render runs: K8s rejects a render that changes their volumeClaimTemplates.
   *     <p>Storage class and volume count then come from the universe, and so does disk size by
   *     default. If a disk resize earlier in the edit has already saved the new size there, the map
   *     value holds the original size per server type; otherwise it is empty.
   *     <p>Example: an edit replaces az-3 with az-4 and changes the storage class. The render
   *     before the master removes still updates az-3, which the edit never moves, so az-3 is passed
   *     here and keeps its current storage class.
   * @param newMasterSpecAZs AZs of keepDiskSpecAZs that render the edit's master disk spec: AZs
   *     that had no masters, whose master StatefulSet the edit creates with that spec.
   */
  public void upgradePodsNonRestart(
      String universeName,
      KubernetesPlacement placement,
      String masterAddresses,
      ServerType serverType,
      String softwareVersion,
      String universeOverridesStr,
      Map<String, String> azsOverrides,
      boolean newNamingStyle,
      boolean isReadOnlyCluster,
      boolean enableYbc,
      String ybcSoftwareVersion,
      YsqlMajorVersionUpgradeState ysqlMajorVersionUpgradeState,
      UUID rootCAUUID,
      Set<UUID> skipMasterAZs,
      Set<UUID> skipTserverAZs,
      Map<UUID, Map<ServerType, Integer>> keepDiskSpecAZs,
      Set<UUID> newMasterSpecAZs) {
    upgradePodsNonRestart(
        universeName,
        placement,
        masterAddresses,
        serverType,
        softwareVersion,
        universeOverridesStr,
        azsOverrides,
        newNamingStyle,
        isReadOnlyCluster,
        enableYbc,
        ybcSoftwareVersion,
        ysqlMajorVersionUpgradeState,
        rootCAUUID,
        skipMasterAZs,
        skipTserverAZs,
        keepDiskSpecAZs,
        newMasterSpecAZs,
        true /* waitForReady */);
  }

  /**
   * @param waitForReady false makes the helm upgrades skip waiting for the pods to be Ready.
   */
  public void upgradePodsNonRestart(
      String universeName,
      KubernetesPlacement placement,
      String masterAddresses,
      ServerType serverType,
      String softwareVersion,
      String universeOverridesStr,
      Map<String, String> azsOverrides,
      boolean newNamingStyle,
      boolean isReadOnlyCluster,
      boolean enableYbc,
      String ybcSoftwareVersion,
      YsqlMajorVersionUpgradeState ysqlMajorVersionUpgradeState,
      UUID rootCAUUID,
      Set<UUID> skipMasterAZs,
      Set<UUID> skipTserverAZs,
      Map<UUID, Map<ServerType, Integer>> keepDiskSpecAZs,
      Set<UUID> newMasterSpecAZs,
      boolean waitForReady) {
    Cluster primaryCluster = taskParams().getPrimaryCluster();
    if (primaryCluster == null) {
      primaryCluster =
          Universe.getOrBadRequest(taskParams().getUniverseUUID())
              .getUniverseDetails()
              .getPrimaryCluster();
    }
    // An edit of the primary alone also renders the read replica's Secrets, and its task params
    // have no read replica cluster.
    List<Cluster> readOnlyClusters =
        readOnlyClustersOrUniverse(Universe.getOrBadRequest(taskParams().getUniverseUUID()));
    Provider provider =
        isReadOnlyCluster
            ? Util.getSingleProvider(readOnlyClusters.get(0))
            : Util.getSingleProvider(primaryCluster);
    boolean isMultiAz = PlacementInfoUtil.isMultiAZ(provider);

    SubTaskGroup helmUpgrade = createSubTaskGroup(CommandType.HELM_UPGRADE.getSubTaskGroupName());
    helmUpgrade.setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);

    Map<UUID, ServerType> serversToUpdate = getServersToUpdateAzMap(placement, serverType);
    Map<String, Object> universeOverrides = HelmUtils.convertYamlToMap(universeOverridesStr);
    serversToUpdate.entrySet().stream()
        .forEach(
            serverEntry -> {
              UUID azUUID = serverEntry.getKey();
              ServerType sType = serverEntry.getValue();
              Set<UUID> skipAZs =
                  new HashSet<>(serverType == ServerType.TSERVER ? skipTserverAZs : skipMasterAZs);
              if (CollectionUtils.isNotEmpty(skipAZs) && skipAZs.contains(azUUID)) {
                log.debug("Skipping upgrade pods task for AZ {}", azUUID);
                return;
              }
              PlacementInfo tempPI = new PlacementInfo();
              PlacementInfoUtil.addPlacementZone(azUUID, tempPI);
              PlacementAZ placementAZ = placement.placementInfo.findByAZUUID(azUUID);

              int numTservers = placement.tservers.getOrDefault(azUUID, 0);
              int numMasters = placement.masters.getOrDefault(azUUID, 0);
              tempPI.cloudList.get(0).regionList.get(0).azList.get(0).numNodesInAZ = numTservers;
              tempPI.cloudList.get(0).regionList.get(0).azList.get(0).replicationFactor =
                  numMasters;
              tempPI.cloudList.get(0).regionList.get(0).azList.get(0).masterStsIndex =
                  placementAZ.masterStsIndex;
              tempPI.cloudList.get(0).regionList.get(0).azList.get(0).tsStsIndex =
                  placementAZ.tsStsIndex;
              String azCode = isMultiAz ? AvailabilityZone.get(azUUID).getCode() : null;
              Map<String, String> config = placement.configs.get(azUUID);
              String azOverridesStr =
                  azsOverrides.get(PlacementInfoUtil.getAZNameFromUUID(provider, azUUID));
              Map<String, Object> azOverrides = HelmUtils.convertYamlToMap(azOverridesStr);
              // Master and Tserver partition are equal to num_pods for non-restart helm upgrade.
              // They will be reset on next rolling upgrade for both server types.
              // This is to prevent unexpected restarts due to diverged values.
              helmUpgrade.addSubTask(
                  getSingleNonRestartKubernetesExecutorTaskForServerTypeTask(
                      universeName,
                      tempPI,
                      azCode,
                      masterAddresses,
                      softwareVersion,
                      sType,
                      numMasters /* masterPartition */,
                      numTservers /* tserverPartition */,
                      config,
                      universeOverrides,
                      azOverrides,
                      isReadOnlyCluster,
                      enableYbc,
                      ysqlMajorVersionUpgradeState,
                      rootCAUUID,
                      keepDiskSpecAZs.get(azUUID),
                      newMasterSpecAZs.contains(azUUID),
                      waitForReady));
            });
    getRunnableTask().addSubTaskGroup(helmUpgrade);
    createGflagsSyncWaitTask();
  }

  /** Waits for kubelet to sync the rendered gflags Secrets into the running pods. */
  protected void createGflagsSyncWaitTask() {
    createWaitForDurationSubtask(
            taskParams().getUniverseUUID(),
            Duration.ofSeconds(confGetter.getGlobalConf(GlobalConfKeys.waitForK8sGFlagSyncSec)))
        .setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);
  }

  /** The task params' read-only clusters, or the universe's when the params have none. */
  private List<Cluster> readOnlyClustersOrUniverse(Universe universe) {
    List<Cluster> readOnlyClusters = taskParams().getReadOnlyClusters();
    return readOnlyClusters.isEmpty()
        ? universe.getUniverseDetails().getReadOnlyClusters()
        : readOnlyClusters;
  }

  private Map<UUID, ServerType> getServersToUpdateAzMap(
      KubernetesPlacement placement, ServerType serverType) {
    Map<UUID, ServerType> serversToUpdate = new HashMap<>();
    if (serverType.equals(ServerType.EITHER)) {
      placement.masters.keySet().stream()
          .forEach(azUUID -> serversToUpdate.put(azUUID, ServerType.MASTER));
      placement.tservers.keySet().stream()
          .forEach(
              azUUID -> {
                if (serversToUpdate.containsKey(azUUID)) {
                  serversToUpdate.put(azUUID, ServerType.EITHER);
                } else {
                  serversToUpdate.put(azUUID, ServerType.TSERVER);
                }
              });
    } else if (serverType.equals(ServerType.MASTER)) {
      placement.masters.keySet().stream()
          .forEach(azUUID -> serversToUpdate.put(azUUID, ServerType.MASTER));
    } else {
      placement.tservers.keySet().stream()
          .forEach(azUUID -> serversToUpdate.put(azUUID, ServerType.TSERVER));
    }
    return serversToUpdate;
  }

  /**
   * For releases installed without helm's Ready wait, waits for what helm would have checked: the
   * master and tserver StatefulSets reporting all replicas ready, and every LoadBalancer service
   * addressed.
   */
  public void createWaitForReadyReleasesTask(
      String universeName, KubernetesPlacement placement, boolean isReadOnlyCluster) {
    Cluster cluster =
        isReadOnlyCluster
            ? taskParams().getReadOnlyClusters().get(0)
            : taskParams().getPrimaryCluster();
    boolean isMultiAz = PlacementInfoUtil.isMultiAZ(Util.getSingleProvider(cluster));
    SubTaskGroup waitForReleases =
        createSubTaskGroup(
            KubernetesCheckNumPod.CommandType.WAIT_FOR_READY_RELEASE.getSubTaskGroupName(),
            SubTaskGroupType.ConfigureUniverse);
    placement.configs.forEach(
        (azUUID, config) ->
            waitForReleases.addSubTask(
                createKubernetesReadyReleaseTask(
                    universeName,
                    isMultiAz ? AvailabilityZone.getOrBadRequest(azUUID).getCode() : null,
                    config,
                    placement.masters.getOrDefault(azUUID, 0),
                    placement.tservers.getOrDefault(azUUID, 0),
                    isReadOnlyCluster)));
    getRunnableTask().addSubTaskGroup(waitForReleases);
  }

  private void waitForAllServerTypePodsTask(
      List<NodeDetails> nodes,
      SubTaskGroup waitForPodsLive,
      int numPods,
      ServerType serverType,
      String azCode,
      String nodePrefix,
      boolean isMultiAz,
      boolean newNamingStyle,
      String universeName,
      boolean isReadOnlyCluster,
      Map<String, String> config,
      int stsIndex) {
    for (int podIndex = 0; podIndex <= numPods - 1; podIndex++) {
      String podName =
          KubernetesUtil.getPodName(
              podIndex,
              azCode,
              serverType,
              nodePrefix,
              isMultiAz,
              newNamingStyle,
              universeName,
              isReadOnlyCluster,
              stsIndex);
      NodeDetails node =
          KubernetesUtil.getKubernetesNodeName(
              podIndex, azCode, serverType, isMultiAz, isReadOnlyCluster, stsIndex);
      waitForPodsLive.addSubTask(
          getKubernetesWaitForPodTask(
              universeName,
              KubernetesWaitForPod.CommandType.WAIT_FOR_POD,
              podName,
              azCode,
              config,
              isReadOnlyCluster));
      nodes.add(node);
    }
  }

  public void upgradePodsTask(
      String universeName,
      KubernetesPlacement newPlacement,
      String masterAddresses,
      KubernetesPlacement currPlacement,
      ServerType serverType,
      String softwareVersion,
      String universeOverridesStr,
      Map<String, String> azsOverrides,
      boolean newNamingStyle,
      boolean isReadOnlyCluster,
      CommandType commandType,
      boolean enableYbc,
      String ybcSoftwareVersion,
      PodUpgradeParams podUpgradeParams,
      YsqlMajorVersionUpgradeState ysqlMajorVersionUpgradeState,
      UUID rootCAUUID,
      Set<UUID> skipAZs) {
    upgradePodsTask(
        universeName,
        newPlacement,
        masterAddresses,
        currPlacement,
        serverType,
        softwareVersion,
        universeOverridesStr,
        azsOverrides,
        newNamingStyle,
        isReadOnlyCluster,
        commandType,
        enableYbc,
        ybcSoftwareVersion,
        podUpgradeParams,
        ysqlMajorVersionUpgradeState,
        rootCAUUID,
        false /* useExistingServerCert */,
        skipAZs,
        null /* targetUniverseState */,
        false /* useNewMasterDeviceInfo */,
        false /* useNewTserverDeviceInfo */);
  }

  /**
   * Same as the overload above, but allows the caller to control whether the Helm overrides use the
   * target (new) device info for the master/tserver StatefulSets. This is needed by edit-universe
   * flows: a HELM_UPGRADE re-renders the whole release (both master and tserver StatefulSets), so
   * the storage stanza must reflect what the cluster has already converged to (e.g. after a disk
   * resize). Otherwise the still-stale persisted intent would be rendered and Kubernetes rejects
   * the immutable volumeClaimTemplates update on the StatefulSet.
   */
  public void upgradePodsTask(
      String universeName,
      KubernetesPlacement newPlacement,
      String masterAddresses,
      KubernetesPlacement currPlacement,
      ServerType serverType,
      String softwareVersion,
      String universeOverridesStr,
      Map<String, String> azsOverrides,
      boolean newNamingStyle,
      boolean isReadOnlyCluster,
      CommandType commandType,
      boolean enableYbc,
      String ybcSoftwareVersion,
      PodUpgradeParams podUpgradeParams,
      YsqlMajorVersionUpgradeState ysqlMajorVersionUpgradeState,
      UUID rootCAUUID,
      Set<UUID> skipAZs,
      boolean useNewMasterDeviceInfo,
      boolean useNewTserverDeviceInfo) {
    upgradePodsTask(
        universeName,
        newPlacement,
        masterAddresses,
        currPlacement,
        serverType,
        softwareVersion,
        universeOverridesStr,
        azsOverrides,
        newNamingStyle,
        isReadOnlyCluster,
        commandType,
        enableYbc,
        ybcSoftwareVersion,
        podUpgradeParams,
        ysqlMajorVersionUpgradeState,
        rootCAUUID,
        false /* useExistingServerCert */,
        skipAZs,
        null /* targetUniverseState */,
        useNewMasterDeviceInfo,
        useNewTserverDeviceInfo);
  }

  /**
   * The AZ whose single master is the only one in the zone the DB prefers most for master
   * leadership, or null. The DB's sys catalog affinity pass hands leadership back to such a master
   * within seconds, so a stepdown off it never sticks.
   */
  @VisibleForTesting
  @Nullable
  static UUID onlyMasterInBestLeaderZone(PlacementInfo placementInfo, Map<UUID, Integer> masters) {
    boolean ranked = placementInfo.hasRankOrdering();
    Map<UUID, Integer> scores =
        masters.entrySet().stream()
            .filter(e -> e.getValue() > 0)
            .collect(
                Collectors.toMap(
                    Entry::getKey,
                    e -> leaderZoneScore(placementInfo.findByAZUUID(e.getKey()), ranked)));
    if (scores.isEmpty()) {
      return null;
    }
    int best = Collections.min(scores.values());
    List<UUID> bestAZs =
        scores.keySet().stream().filter(az -> scores.get(az) == best).collect(Collectors.toList());
    return bestAZs.size() == 1 && masters.get(bestAZs.get(0)) == 1 ? bestAZs.get(0) : null;
  }

  /**
   * Lower is preferred, as in the DB's GetMoreEligibleSysCatalogLeaders. Scores zones the way YBA
   * configures them: by leaderPreference rank when any zone has one, otherwise preferred
   * (isAffinitized) ahead of the rest.
   */
  private static int leaderZoneScore(@Nullable PlacementAZ az, boolean ranked) {
    if (ranked) {
      return az != null && az.leaderPreference > 0 ? az.leaderPreference : Integer.MAX_VALUE;
    }
    return az != null && az.isAffinitized ? 0 : 1;
  }

  public void upgradePodsTask(
      String universeName,
      KubernetesPlacement newPlacement,
      String masterAddresses,
      KubernetesPlacement currPlacement,
      ServerType serverType,
      String softwareVersion,
      String universeOverridesStr,
      Map<String, String> azsOverrides,
      boolean newNamingStyle,
      boolean isReadOnlyCluster,
      CommandType commandType,
      boolean enableYbc,
      String ybcSoftwareVersion,
      PodUpgradeParams podUpgradeParams,
      YsqlMajorVersionUpgradeState ysqlMajorVersionUpgradeState,
      UUID rootCAUUID,
      boolean useExistingServerCert,
      Set<UUID> skipAZs,
      @Nullable Universe targetUniverseState,
      boolean useNewMasterDeviceInfo,
      boolean useNewTserverDeviceInfo) {
    Cluster primaryCluster = taskParams().getPrimaryCluster();
    if (primaryCluster == null) {
      primaryCluster =
          Universe.getOrBadRequest(taskParams().getUniverseUUID())
              .getUniverseDetails()
              .getPrimaryCluster();
    }
    boolean edit = currPlacement != null;
    Provider provider =
        isReadOnlyCluster
            ? Util.getSingleProvider(taskParams().getReadOnlyClusters().get(0))
            : Util.getSingleProvider(primaryCluster);
    boolean isMultiAz = PlacementInfoUtil.isMultiAZ(provider);
    String nodePrefix = taskParams().nodePrefix;

    Map<UUID, Integer> serversToUpdate =
        serverType == ServerType.MASTER ? newPlacement.masters : newPlacement.tservers;

    if (serverType == ServerType.TSERVER) {
      Map<UUID, PlacementInfo.PlacementAZ> placementAZMap =
          PlacementInfoUtil.getPlacementAZMap(newPlacement.placementInfo);

      List<UUID> sortedZonesToUpdate =
          serversToUpdate.keySet().stream()
              .sorted(Comparator.comparing(zoneUUID -> !placementAZMap.get(zoneUUID).isAffinitized))
              .collect(Collectors.toList());

      // Put isAffinitized availability zones first
      serversToUpdate =
          sortedZonesToUpdate.stream()
              .collect(
                  Collectors.toMap(
                      Function.identity(), serversToUpdate::get, (a, b) -> a, LinkedHashMap::new));
    }

    if (serverType == ServerType.TSERVER) {
      // clear blacklist
      clearLeaderBlacklistIfAvailable(SubTaskGroupType.ConfigureUniverse);
    }

    // With a single master there is nowhere to move leadership.
    boolean stepDownMasterLeader =
        serverType == ServerType.MASTER
            && !isReadOnlyCluster
            && newPlacement.masters.values().stream().mapToInt(Integer::intValue).sum() > 1
            && confGetter.getConfForScope(
                getUniverse(), UniverseConfKeys.ybUpgradeStepDownMasterLeader);
    UUID noStepDownAz =
        stepDownMasterLeader
            ? onlyMasterInBestLeaderZone(newPlacement.placementInfo, newPlacement.masters)
            : null;

    Map<String, Object> universeOverrides = HelmUtils.convertYamlToMap(universeOverridesStr);
    for (Entry<UUID, Integer> entry : serversToUpdate.entrySet()) {
      UUID azUUID = entry.getKey();
      String azCode = isMultiAz ? AvailabilityZone.get(azUUID).getCode() : null;

      if (CollectionUtils.isNotEmpty(skipAZs) && skipAZs.contains(azUUID)) {
        log.debug("Skipping upgrade pods task for AZ {}", azUUID);
        continue;
      }

      boolean stepDownInAz = stepDownMasterLeader && !azUUID.equals(noStepDownAz);
      if (stepDownMasterLeader && !stepDownInAz) {
        log.info("Skipping master leader stepdown in AZ {}: leadership would return", azUUID);
      }

      PlacementInfo tempPI = new PlacementInfo();
      PlacementInfoUtil.addPlacementZone(azUUID, tempPI);

      int currNumMasters = 0, currNumTservers = 0;
      int newNumMasters = newPlacement.masters.getOrDefault(azUUID, 0);
      int newNumTservers = newPlacement.tservers.getOrDefault(azUUID, 0);

      int numPods = serverType == ServerType.MASTER ? newNumMasters : newNumTservers;

      if (edit) {
        currNumMasters = currPlacement.masters.getOrDefault(azUUID, 0);
        currNumTservers = currPlacement.tservers.getOrDefault(azUUID, 0);
        if (serverType == ServerType.TSERVER) {
          // Since we only want to roll the old pods and not the new ones.
          numPods = Math.min(newNumTservers, currNumTservers);
          if (currNumTservers == 0) {
            continue;
          }
        }
      }

      PlacementAZ newPlacementAZ = newPlacement.placementInfo.findByAZUUID(azUUID);
      tempPI.cloudList.get(0).regionList.get(0).azList.get(0).numNodesInAZ = newNumTservers;
      tempPI.cloudList.get(0).regionList.get(0).azList.get(0).replicationFactor = newNumMasters;
      tempPI.cloudList.get(0).regionList.get(0).azList.get(0).masterStsIndex =
          newPlacementAZ.masterStsIndex;
      tempPI.cloudList.get(0).regionList.get(0).azList.get(0).tsStsIndex =
          newPlacementAZ.tsStsIndex;

      Map<String, String> config = newPlacement.configs.get(azUUID);
      String azOverridesStr =
          azsOverrides.get(PlacementInfoUtil.getAZNameFromUUID(provider, azUUID));
      Map<String, Object> azOverrides = HelmUtils.convertYamlToMap(azOverridesStr);
      Set<ServerType> serverTypes = Collections.singleton(serverType);
      int stsIndex =
          serverType == ServerType.TSERVER
              ? newPlacementAZ.tsStsIndex
              : newPlacementAZ.masterStsIndex;

      for (KubernetesPartitions.KubernetesPartition partition :
          KubernetesPartitions.iterable(
              numPods,
              serverType,
              isReadOnlyCluster,
              edit ? currNumMasters : newNumMasters,
              edit ? currNumTservers : newNumTservers,
              podUpgradeParams,
              (part) ->
                  KubernetesUtil.getPodName(
                      part,
                      azCode,
                      serverType,
                      nodePrefix,
                      isMultiAz,
                      newNamingStyle,
                      universeName,
                      isReadOnlyCluster,
                      stsIndex),
              (part) ->
                  KubernetesUtil.getKubernetesNodeName(
                      part, azCode, serverType, isMultiAz, isReadOnlyCluster, stsIndex))) {

        final List<NodeDetails> nodeList = partition.nodeList;
        final List<String> podNames = partition.podNames;
        for (NodeDetails node : nodeList) {
          if (!isSkipPrechecks()) {
            createNodePrecheckTasks(
                node, serverTypes, SubTaskGroupType.ConfigureUniverse, true, softwareVersion);
          }
        }
        if (stepDownInAz) {
          // Not a check, so it runs even when prechecks are skipped. Without it the pod restart
          // takes the leader down and the other masters wait out failure detection to elect one.
          for (NodeDetails node : nodeList) {
            createMasterLeaderStepdownTask(node.nodeName)
                .setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);
          }
        }
        if (!isReadOnlyCluster && !isSkipPrechecks()) {
          createCheckNodesAreSafeToTakeDownTask(
              Collections.singletonList(
                  UpgradeTaskBase.MastersAndTservers.from(nodeList, serverTypes)),
              softwareVersion,
              false);
        }
        if (serverType == ServerType.TSERVER) {
          leaderBlacklistQueued |=
              addLeaderBlackListIfAvailable(nodeList, SubTaskGroupType.ConfigureUniverse);
        }
        if (commandType == CommandType.POD_DELETE) {
          addParallelTasks(
              podNames,
              podName ->
                  getSingleKubernetesExecutorTaskForServerTypeTask(
                      universeName,
                      commandType,
                      tempPI,
                      azCode,
                      masterAddresses,
                      softwareVersion,
                      serverType,
                      config,
                      0, // Don't need partitions for pod delete.
                      0, // Don't need partitions for pod delete.
                      universeOverrides,
                      azOverrides,
                      isReadOnlyCluster,
                      podName,
                      null,
                      enableYbc,
                      ybcSoftwareVersion,
                      false /* usePreviousGflagsChecksum */,
                      null /* previousGflagsChecksumMap */,
                      false /* usePreviousCertChecksum */,
                      null /* previousCertChecksum */,
                      false /* useNewMasterDeviceInfo */,
                      false /* useNewTserverDeviceInfo */,
                      ysqlMajorVersionUpgradeState,
                      null /* rootCAUUID */),
              commandType.getSubTaskGroupName(),
              UserTaskDetails.SubTaskGroupType.Provisioning,
              false);
        } else {
          createSingleKubernetesExecutorTaskForServerType(
              universeName,
              commandType,
              tempPI,
              azCode,
              masterAddresses,
              softwareVersion,
              serverType,
              config,
              partition.masterPartition,
              partition.tserverPartition,
              universeOverrides,
              azOverrides,
              isReadOnlyCluster,
              podNames.get(0),
              null,
              false,
              enableYbc,
              ybcSoftwareVersion,
              false /* usePreviousGflagsChecksum */,
              null /* previousGflagsChecksumMap */,
              ysqlMajorVersionUpgradeState,
              rootCAUUID,
              useExistingServerCert,
              useNewMasterDeviceInfo,
              useNewTserverDeviceInfo);
        }

        addParallelTasks(
            podNames,
            podName ->
                getKubernetesWaitForPodTask(
                    universeName,
                    KubernetesWaitForPod.CommandType.WAIT_FOR_POD,
                    podName,
                    azCode,
                    config,
                    isReadOnlyCluster),
            commandType.getSubTaskGroupName(),
            UserTaskDetails.SubTaskGroupType.Provisioning);

        // Copy the source root certificate to the pods.
        createTransferXClusterCertsCopyTasks(
            nodeList, getUniverse(), SubTaskGroupType.ConfigureUniverse);

        createWaitForServersTasks(nodeList, serverType)
            .setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);

        // Only wait for YSQLSERVER when the node exists in the universe (so WaitForServer can
        // resolve it), has isYsqlServer true, and YSQL is enabled. Partition nodeList is built from
        // getKubernetesNodeName() so node names may not match universe nodes in some test setups.
        if (serverType.equals(ServerType.TSERVER) && !nodeList.isEmpty()) {
          // During API toggles (e.g. disabling connection pooling) the just-restarted node already
          // reflects the target user intent, while the persisted universe still holds the
          // pre-toggle intent until the end of the task. The YSQL readiness probe selects its port
          // from enableConnectionPooling (internalYsqlServerRpcPort 6433 when on, ysqlServerRpcPort
          // 5433 when off) and socket-vs-ip from enableYSQLAuth, so it must use the target universe
          // state when one is supplied (PLAT-21282).
          Universe ysqlWaitUniverse =
              targetUniverseState != null ? targetUniverseState : getUniverse();
          NodeDetails universeNode = ysqlWaitUniverse.getNode(nodeList.iterator().next().nodeName);
          boolean waitForYsql =
              universeNode != null
                  && universeNode.isYsqlServer
                  && ysqlWaitUniverse
                      .getUniverseDetails()
                      .getPrimaryCluster()
                      .userIntent
                      .enableYSQL;
          if (waitForYsql) {
            createWaitForServersTasks(nodeList, ServerType.YSQLSERVER, ysqlWaitUniverse)
                .setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);
          }
        }

        addParallelTasks(
            nodeList,
            node -> getWaitForServerReadyTask(node, serverType),
            "WaitForServerReady",
            UserTaskDetails.SubTaskGroupType.ConfigureUniverse);

        if (podUpgradeParams.delayAfterStartup > 0) {
          createSleepAfterStartupTask(
              taskParams().getUniverseUUID(),
              Collections.singletonList(serverType),
              KubernetesCommandExecutor.getPodCommandDateKey(podNames.get(0), commandType),
              podUpgradeParams.delayAfterStartup);
        }

        // If there are no universe keys on the universe, it will have no effect.
        if (serverType == ServerType.MASTER
            && EncryptionAtRestUtil.getNumUniverseKeys(taskParams().getUniverseUUID()) > 0) {
          createSetActiveUniverseKeysTask().setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);
        }

        if (serverType == ServerType.TSERVER) {
          removeFromLeaderBlackListIfAvailable(nodeList, SubTaskGroupType.ConfigureUniverse);
        }
        // Create post upgrade subtasks
        createPostUpgradeChecks(serverType, nodeList);
      }
    }
  }

  public void deletePodsTask(
      String universeName,
      KubernetesPlacement currPlacement,
      String masterAddresses,
      KubernetesPlacement newPlacement,
      boolean instanceTypeChanged,
      boolean isMultiAz,
      Provider provider,
      boolean isReadOnlyCluster,
      boolean newNamingStyle,
      boolean enableYbc) {
    deletePodsTask(
        universeName,
        currPlacement,
        masterAddresses,
        newPlacement,
        instanceTypeChanged,
        isMultiAz,
        provider,
        isReadOnlyCluster,
        newNamingStyle,
        enableYbc,
        false /* usePreviousGflagsChecksum */,
        null /* skipAZs */);
  }

  public void deletePodsTask(
      String universeName,
      KubernetesPlacement currPlacement,
      String masterAddresses,
      KubernetesPlacement newPlacement,
      boolean instanceTypeChanged,
      boolean isMultiAz,
      Provider provider,
      boolean isReadOnlyCluster,
      boolean newNamingStyle,
      boolean enableYbc,
      boolean usePreviousGflagsChecksum,
      Set<UUID> skipAZs) {
    deletePodsTask(
        universeName,
        currPlacement,
        masterAddresses,
        newPlacement,
        instanceTypeChanged,
        isMultiAz,
        provider,
        isReadOnlyCluster,
        newNamingStyle,
        enableYbc,
        usePreviousGflagsChecksum,
        skipAZs,
        false /* useNewMasterDeviceInfo */);
  }

  /**
   * Deletes the PVCs of the tservers a scale-down of the AZ removes. K8s keeps them, those tservers
   * are drained, and a later scale-up would reattach a PVC with the removed tserver's data and
   * UUID. The cleanup waits for the AZ's tservers to be ready, so it runs only where tservers drop.
   */
  private void addTserverPvcDeletes(
      SubTaskGroup tserverPvcDeletes,
      String universeName,
      String azCode,
      Map<String, String> config,
      KubernetesPlacement currPlacement,
      KubernetesPlacement newPlacement,
      UUID azUUID,
      boolean isReadOnlyCluster) {
    int newNumTservers = newPlacement.tservers.getOrDefault(azUUID, 0);
    if (newNumTservers >= currPlacement.tservers.getOrDefault(azUUID, 0)) {
      return;
    }
    tserverPvcDeletes.addSubTask(
        garbageCollectVolumes(
            universeName,
            taskParams().nodePrefix,
            azCode,
            config,
            ServerType.TSERVER,
            newNumTservers,
            isReadOnlyCluster,
            taskParams().useNewHelmNamingStyle,
            taskParams().getUniverseUUID()));
  }

  // Pod deletion subtasks for non-full move edit oprations
  // Note: Pods delete for K8s full move case is handled separately in its own set of subtasks
  /**
   * @param skipAZs AZs this call does not touch.
   *     <p>Used by an edit that fully moves tservers in those AZs. The full move deletes their old
   *     StatefulSets itself.
   * @param useNewMasterDeviceInfo true to render the master disk spec from the edit, false to
   *     render the saved one.
   *     <p>Pass true only where the edit's master disk spec is what every master StatefulSet runs.
   *     That holds after any edit: a size change is resized in place and saved, and any other
   *     master disk change fully moves every AZ that keeps masters. K8s rejects changing a
   *     StatefulSet's disk spec.
   *     <p>Example: an edit changes the master storage class and removes tservers.
   */
  public void deletePodsTask(
      String universeName,
      KubernetesPlacement currPlacement,
      String masterAddresses,
      KubernetesPlacement newPlacement,
      boolean instanceTypeChanged,
      boolean isMultiAz,
      Provider provider,
      boolean isReadOnlyCluster,
      boolean newNamingStyle,
      boolean enableYbc,
      boolean usePreviousGflagsChecksum,
      Set<UUID> skipAZs,
      boolean useNewMasterDeviceInfo) {
    Cluster primaryCluster = taskParams().getPrimaryCluster();
    Universe universe = Universe.getOrBadRequest(taskParams().getUniverseUUID());
    if (primaryCluster == null) {
      primaryCluster = universe.getUniverseDetails().getPrimaryCluster();
    }
    String ybSoftwareVersion = primaryCluster.userIntent.ybSoftwareVersion;

    boolean edit = newPlacement != null;

    // If no config in new placement, delete deployment.
    SubTaskGroup helmDeletes =
        createSubTaskGroup(KubernetesCommandExecutor.CommandType.HELM_DELETE.getSubTaskGroupName());
    helmDeletes.setSubTaskGroupType(SubTaskGroupType.RemovingUnusedServers);

    SubTaskGroup volumeDeletes =
        createSubTaskGroup(
            KubernetesCommandExecutor.CommandType.VOLUME_DELETE.getSubTaskGroupName());
    volumeDeletes.setSubTaskGroupType(SubTaskGroupType.RemovingUnusedServers);

    SubTaskGroup namespaceDeletes =
        createSubTaskGroup(
            KubernetesCommandExecutor.CommandType.NAMESPACE_DELETE.getSubTaskGroupName());
    namespaceDeletes.setSubTaskGroupType(SubTaskGroupType.RemovingUnusedServers);
    // In case we are keeping deployment and reducing the number of masters, we need to remove the
    // PVCs for masters.
    SubTaskGroup pvcDeletes =
        createSubTaskGroup(
            KubernetesCommandExecutor.CommandType.VOLUME_DELETE_SHELL_MODE_MASTER
                .getSubTaskGroupName());
    pvcDeletes.setSubTaskGroupType(SubTaskGroupType.RemovingUnusedServers);
    SubTaskGroup tserverPvcDeletes =
        createSubTaskGroup(
            KubernetesCommandExecutor.CommandType.VOLUME_DELETE_SHELL_MODE_MASTER
                .getSubTaskGroupName());
    tserverPvcDeletes.setSubTaskGroupType(SubTaskGroupType.RemovingUnusedServers);
    SubTaskGroup podsWait =
        createSubTaskGroup(KubernetesCheckNumPod.CommandType.WAIT_FOR_PODS.getSubTaskGroupName());
    podsWait.setSubTaskGroupType(SubTaskGroupType.RemovingUnusedServers);

    Map<String, Object> universeOverrides =
        HelmUtils.convertYamlToMap(primaryCluster.userIntent.universeOverrides);
    Map<String, String> azsOverrides = primaryCluster.userIntent.azOverrides;
    if (azsOverrides == null) {
      azsOverrides = new HashMap<>();
    }

    for (Entry<UUID, Map<String, String>> entry : currPlacement.configs.entrySet()) {
      UUID azUUID = entry.getKey();
      String azCode = isMultiAz ? AvailabilityZone.get(azUUID).getCode() : null;
      Map<String, String> config = entry.getValue();

      if (CollectionUtils.isNotEmpty(skipAZs) && skipAZs.contains(azUUID)) {
        log.debug("Skipping delete pods task for AZ {}", azUUID);
        continue;
      }

      // If the new placement also has the AZ, we need to scale down. But if there
      // was a change in the instance type, the updateRemainingPod itself would have taken care
      // of the deployments' scale down.
      boolean keepDeployment = false;
      if (edit) {
        keepDeployment = newPlacement.configs.containsKey(azUUID);
        if (keepDeployment && instanceTypeChanged) {
          // With a resource change, the rolling upgrade has already scaled this AZ down. Only the
          // PVC cleanup is left.
          addTserverPvcDeletes(
              tserverPvcDeletes,
              universeName,
              azCode,
              config,
              currPlacement,
              newPlacement,
              azUUID,
              isReadOnlyCluster);
          continue;
        }
      }

      if (keepDeployment) {
        PlacementInfo tempPI = new PlacementInfo();
        PlacementInfoUtil.addPlacementZone(azUUID, tempPI);

        PlacementAZ newPlacementAZ = newPlacement.placementInfo.findByAZUUID(azUUID);
        tempPI.cloudList.get(0).regionList.get(0).azList.get(0).numNodesInAZ =
            newPlacement.tservers.get(azUUID);
        tempPI.cloudList.get(0).regionList.get(0).azList.get(0).replicationFactor =
            newPlacement.masters.getOrDefault(azUUID, 0);
        tempPI.cloudList.get(0).regionList.get(0).azList.get(0).masterStsIndex =
            newPlacementAZ.masterStsIndex;
        tempPI.cloudList.get(0).regionList.get(0).azList.get(0).tsStsIndex =
            newPlacementAZ.tsStsIndex;

        String azOverridesStr =
            azsOverrides.get(PlacementInfoUtil.getAZNameFromUUID(provider, azUUID));
        Map<String, Object> azOverrides = HelmUtils.convertYamlToMap(azOverridesStr);

        // This scale-down helm upgrade only reduces the replica count; it must not roll any
        // surviving pod. Set partition to the post-scale-down pod counts (never 0) so a prior
        // non-restart template change cannot trigger a simultaneous restart of remaining pods.
        int masterPartition = newPlacement.masters.getOrDefault(azUUID, 0);
        int tserverPartition = newPlacement.tservers.getOrDefault(azUUID, 0);
        helmDeletes.addSubTask(
            createKubernetesExecutorTaskForServerType(
                universeName,
                CommandType.HELM_UPGRADE,
                tempPI,
                azCode,
                masterAddresses,
                ybSoftwareVersion,
                ServerType.EITHER,
                config,
                masterPartition,
                tserverPartition,
                universeOverrides,
                azOverrides,
                isReadOnlyCluster,
                enableYbc,
                usePreviousGflagsChecksum,
                false /* namespacedServiceReleaseOwner */,
                null /* ysqlMajorVersionUpgradeState */,
                null /* moveParams */,
                null /* oldMasterDiskSize */,
                null /* oldTserverDiskSize */,
                useNewMasterDeviceInfo,
                false /* useNewTserverDeviceInfo */));

        podsWait.addSubTask(
            createKubernetesCheckPodNumTask(
                universeName,
                KubernetesCheckNumPod.CommandType.WAIT_FOR_PODS,
                azCode,
                config,
                newPlacement.tservers.get(azUUID) + newPlacement.masters.getOrDefault(azUUID, 0),
                isReadOnlyCluster));
        addTserverPvcDeletes(
            tserverPvcDeletes,
            universeName,
            azCode,
            config,
            currPlacement,
            newPlacement,
            azUUID,
            isReadOnlyCluster);
        // New Masters are up, garbage colllect the extra master volumes now.
        // Read-only clusters have no master StatefulSets/PVCs, so skip master volume GC there.
        if (!isReadOnlyCluster) {
          pvcDeletes.addSubTask(
              garbageCollectMasterVolumes(
                  universeName,
                  taskParams().nodePrefix,
                  azCode,
                  config,
                  newPlacement.masters.getOrDefault(azUUID, 0),
                  isReadOnlyCluster,
                  taskParams().useNewHelmNamingStyle,
                  taskParams().getUniverseUUID()));
        }
      } else {
        // Delete the helm deployments.
        helmDeletes.addSubTask(
            createKubernetesExecutorTask(
                universeName,
                KubernetesCommandExecutor.CommandType.HELM_DELETE,
                azCode,
                config,
                isReadOnlyCluster));

        // Delete the PVs created for the deployments.
        volumeDeletes.addSubTask(
            createKubernetesExecutorTask(
                universeName,
                KubernetesCommandExecutor.CommandType.VOLUME_DELETE,
                azCode,
                config,
                isReadOnlyCluster));

        // If the namespace is configured at the AZ, we don't delete
        // it, as it is not created by us.
        // In case of new naming style other AZs also run in the same namespace so skip deleting
        // namespace.
        if (config.get("KUBENAMESPACE") == null && !newNamingStyle) {
          // Delete the namespaces of the deployments.
          namespaceDeletes.addSubTask(
              createKubernetesExecutorTask(
                  universeName,
                  KubernetesCommandExecutor.CommandType.NAMESPACE_DELETE,
                  azCode,
                  config,
                  isReadOnlyCluster));
        }
      }
    }
    getRunnableTask().addSubTaskGroup(helmDeletes);
    getRunnableTask().addSubTaskGroup(volumeDeletes);
    getRunnableTask().addSubTaskGroup(namespaceDeletes);
    getRunnableTask().addSubTaskGroup(podsWait);
    getRunnableTask().addSubTaskGroup(pvcDeletes);
    getRunnableTask().addSubTaskGroup(tserverPvcDeletes);
  }

  /**
   * The given tservers to add (named as {@link #getPodsToAdd} names them), each with the address
   * and RPC port its pod will have, as POD_INFO records them. The server blacklist needs addresses,
   * and these pods may not exist yet.
   */
  protected Set<NodeDetails> withPodAddresses(
      Universe universe,
      UUID clusterUuid,
      PlacementInfo pi,
      Map<UUID, Set<NodeDetails>> tserversToAddAzMap,
      boolean isMultiAz,
      boolean isReadOnlyCluster) {
    // The namespace comes from the config the pods are created with, which can be set above the
    // zone. The zone's own config is not enough.
    Map<UUID, Map<String, String>> azToConfig = KubernetesUtil.getConfigPerAZ(pi);
    Map<UUID, String> azToDomain = KubernetesUtil.getDomainPerAZ(pi);
    int tserverRpcPort = universe.getUniverseDetails().communicationPorts.tserverRpcPort;
    Set<NodeDetails> tservers = new HashSet<>();
    tserversToAddAzMap.forEach(
        (azUuid, pods) -> {
          AvailabilityZone az = AvailabilityZone.getOrBadRequest(azUuid);
          String namespace =
              KubernetesUtil.getKubernetesNamespace(
                  isMultiAz,
                  taskParams().nodePrefix,
                  az.getCode(),
                  azToConfig.get(azUuid),
                  taskParams().useNewHelmNamingStyle,
                  isReadOnlyCluster);
          String helmFullName =
              KubernetesUtil.getHelmFullNameWithSuffix(
                  isMultiAz,
                  taskParams().nodePrefix,
                  universe.getName(),
                  az.getCode(),
                  taskParams().useNewHelmNamingStyle,
                  isReadOnlyCluster);
          for (NodeDetails pod : pods) {
            String hostname = KubernetesUtil.getPodHostname(pod.nodeName, helmFullName);
            NodeDetails tserver = new NodeDetails();
            tserver.nodeName = pod.nodeName;
            tserver.azUuid = azUuid;
            tserver.placementUuid = clusterUuid;
            tserver.tserverRpcPort = tserverRpcPort;
            tserver.cloudInfo = new CloudSpecificInfo();
            tserver.cloudInfo.private_ip =
                KubernetesUtil.getPodAddress(
                    az,
                    hostname,
                    helmFullName,
                    ServerType.TSERVER,
                    namespace,
                    azToDomain.get(azUuid));
            tservers.add(tserver);
          }
        });
    return tservers;
  }

  /*
  Sends a Map of all the pods that need to be added.
  */
  public static Map<UUID, Set<NodeDetails>> getPodsToAdd(
      KubernetesPlacement newPlacement,
      KubernetesPlacement currPlacement,
      ServerType serverType,
      boolean isMultiAz,
      boolean isReadCluster) {

    Map<UUID, Set<NodeDetails>> podsToAdd = new HashMap<>();
    Map<UUID, Integer> newAzToReplicasMap =
        (serverType == ServerType.TSERVER) ? newPlacement.tservers : newPlacement.masters;
    Map<UUID, Integer> oldAzToReplicasMap = null;
    if (currPlacement != null) {
      oldAzToReplicasMap =
          (serverType == ServerType.TSERVER) ? currPlacement.tservers : currPlacement.masters;
    }
    for (Entry<UUID, Integer> entry : newAzToReplicasMap.entrySet()) {
      UUID azUUID = entry.getKey();
      String azCode = AvailabilityZone.get(azUUID).getCode();
      int numNewReplicas = entry.getValue();
      int numCurrReplicas = 0;
      if (oldAzToReplicasMap != null) {
        numCurrReplicas = oldAzToReplicasMap.getOrDefault(azUUID, 0);
      }
      int startPartition = numCurrReplicas;
      int endPartition = numNewReplicas;
      PlacementAZ newPlacementAZ = newPlacement.placementInfo.findByAZUUID(azUUID);
      int newStsIndex =
          serverType == ServerType.TSERVER
              ? newPlacementAZ.tsStsIndex
              : newPlacementAZ.masterStsIndex;
      if (oldAzToReplicasMap != null && oldAzToReplicasMap.containsKey(azUUID)) {
        PlacementAZ oldPlacementAZ = currPlacement.placementInfo.findByAZUUID(azUUID);
        int oldStsIndex =
            serverType == ServerType.TSERVER
                ? oldPlacementAZ.tsStsIndex
                : oldPlacementAZ.masterStsIndex;
        // For full move case, all new pods are to be added
        if (newStsIndex != oldStsIndex) {
          startPartition = 0;
        }
      }
      Set<NodeDetails> azNodes = new HashSet<>();
      for (int i = startPartition; i < endPartition; i++) {
        NodeDetails node =
            KubernetesUtil.getKubernetesNodeName(
                i, azCode, serverType, isMultiAz, isReadCluster, newStsIndex);
        azNodes.add(node);
      }
      if (CollectionUtils.isNotEmpty(azNodes)) {
        podsToAdd.put(azUUID, azNodes);
      }
    }
    return podsToAdd;
  }

  /*
  Sends a collection of all the pods that need to be removed.
  */
  public static Map<UUID, Set<NodeDetails>> getPodsToRemove(
      KubernetesPlacement newPlacement,
      KubernetesPlacement currPlacement,
      ServerType serverType,
      Universe universe,
      boolean isMultiAz,
      boolean isReadCluster) {
    Map<UUID, Set<NodeDetails>> podsToRemove = new HashMap<>();
    Map<UUID, Integer> newAzToReplicasMap =
        (serverType == ServerType.TSERVER) ? newPlacement.tservers : newPlacement.masters;
    Map<UUID, Integer> oldAzToReplicasMap =
        (serverType == ServerType.TSERVER) ? currPlacement.tservers : currPlacement.masters;
    for (Entry<UUID, Integer> entry : oldAzToReplicasMap.entrySet()) {
      UUID azUUID = entry.getKey();
      String azCode = AvailabilityZone.get(azUUID).getCode();
      int numCurrReplicas = entry.getValue();
      int numNewReplicas = 0;
      if (newAzToReplicasMap != null) {
        numNewReplicas = newAzToReplicasMap.getOrDefault(azUUID, 0);
      }
      int startPartition = numCurrReplicas;
      int endPartition = numNewReplicas;
      PlacementAZ oldPlacementAZ = currPlacement.placementInfo.findByAZUUID(azUUID);
      int oldStsIndex =
          serverType == ServerType.TSERVER
              ? oldPlacementAZ.tsStsIndex
              : oldPlacementAZ.masterStsIndex;
      if (newAzToReplicasMap.containsKey(azUUID)) {
        PlacementAZ newPlacementAZ = newPlacement.placementInfo.findByAZUUID(azUUID);
        int newStsIndex =
            serverType == ServerType.TSERVER
                ? newPlacementAZ.tsStsIndex
                : newPlacementAZ.masterStsIndex;
        // For full move case, all current pods are removed
        if (newStsIndex != oldStsIndex) {
          endPartition = 0;
        }
      }
      Set<NodeDetails> azNodes = new HashSet<>();
      for (int i = startPartition - 1; i >= endPartition; i--) {
        NodeDetails node =
            KubernetesUtil.getKubernetesNodeName(
                i, azCode, serverType, isMultiAz, isReadCluster, oldStsIndex);
        NodeDetails universeNode = universe.getNode(node.nodeName);
        // This node can be null if we are coming here on a retry.
        // This means node has already been removed from the universe so we will not find in
        // podInfos that we have collected the last time round.
        if (universeNode != null) {
          azNodes.add(universeNode);
        }
      }
      if (CollectionUtils.isNotEmpty(azNodes)) {
        podsToRemove.put(azUUID, azNodes);
      }
    }
    return podsToRemove;
  }

  public KubernetesCommandExecutor createKubernetesExecutorTask(
      String universeName,
      KubernetesCommandExecutor.CommandType commandType,
      String az,
      Map<String, String> config,
      boolean isReadOnlyCluster) {
    return createKubernetesExecutorTask(
        universeName, commandType, null, az, config, isReadOnlyCluster);
  }

  // Create Kubernetes Executor task for creating the namespaces and pull secrets. pi holds the AZs
  // that deploy into the namespace, whose helm commonLabels the namespace and pull secret get.
  public KubernetesCommandExecutor createKubernetesExecutorTask(
      String universeName,
      KubernetesCommandExecutor.CommandType commandType,
      PlacementInfo pi,
      String az,
      Map<String, String> config,
      boolean isReadOnlyCluster) {
    return createKubernetesExecutorTask(
        universeName, commandType, pi, az, null, null, config, null, null, isReadOnlyCluster);
  }

  public KubernetesCommandExecutor createKubernetesExecutorTask(
      String universeName,
      CommandType commandType,
      PlacementInfo pi,
      String az,
      String masterAddresses,
      String ybSoftwareVersion,
      Map<String, String> config,
      Map<String, Object> universeOverrides,
      Map<String, Object> azOverrides,
      boolean isReadOnlyCluster) {
    return createKubernetesExecutorTask(
        universeName,
        commandType,
        pi,
        az,
        masterAddresses,
        ybSoftwareVersion,
        config,
        universeOverrides,
        azOverrides,
        isReadOnlyCluster,
        false /* enableYbc */);
  }

  public KubernetesCommandExecutor createKubernetesExecutorTask(
      String universeName,
      CommandType commandType,
      PlacementInfo pi,
      String az,
      String masterAddresses,
      String ybSoftwareVersion,
      Map<String, String> config,
      Map<String, Object> universeOverrides,
      Map<String, Object> azOverrides,
      boolean isReadOnlyCluster,
      boolean enableYbc) {
    return createKubernetesExecutorTask(
        universeName,
        commandType,
        pi,
        az,
        masterAddresses,
        ybSoftwareVersion,
        config,
        universeOverrides,
        azOverrides,
        isReadOnlyCluster,
        enableYbc,
        false /* usePreviousGflagsChecksum */,
        false /* namespacedServiceReleaseOwner */);
  }

  // Create the Kubernetes Executor task for the helm deployments. (USED)
  public KubernetesCommandExecutor createKubernetesExecutorTask(
      String universeName,
      CommandType commandType,
      PlacementInfo pi,
      String az,
      String masterAddresses,
      String ybSoftwareVersion,
      Map<String, String> config,
      Map<String, Object> universeOverrides,
      Map<String, Object> azOverrides,
      boolean isReadOnlyCluster,
      boolean enableYbc,
      boolean usePreviousGflagsChecksum,
      boolean namespacedServiceReleaseOwner) {
    return createKubernetesExecutorTask(
        universeName,
        commandType,
        pi,
        az,
        masterAddresses,
        ybSoftwareVersion,
        config,
        universeOverrides,
        azOverrides,
        isReadOnlyCluster,
        enableYbc,
        usePreviousGflagsChecksum,
        namespacedServiceReleaseOwner,
        true /* waitForReady */);
  }

  public KubernetesCommandExecutor createKubernetesExecutorTask(
      String universeName,
      CommandType commandType,
      PlacementInfo pi,
      String az,
      String masterAddresses,
      String ybSoftwareVersion,
      Map<String, String> config,
      Map<String, Object> universeOverrides,
      Map<String, Object> azOverrides,
      boolean isReadOnlyCluster,
      boolean enableYbc,
      boolean usePreviousGflagsChecksum,
      boolean namespacedServiceReleaseOwner,
      boolean waitForReady) {
    return createKubernetesExecutorTaskForServerType(
        universeName,
        commandType,
        pi,
        az,
        masterAddresses,
        ybSoftwareVersion,
        ServerType.EITHER,
        config,
        0 /* master partition */,
        0 /* tserver partition */,
        universeOverrides,
        azOverrides,
        isReadOnlyCluster,
        enableYbc,
        usePreviousGflagsChecksum,
        namespacedServiceReleaseOwner,
        null /* ysqlMajorVersionUpgradeState */,
        null /* moveParams */,
        null /* oldMasterDiskSize */,
        null /* oldTserverDiskSize */,
        false /* useNewMasterDeviceInfo */,
        false /* useNewTserverDeviceInfo */,
        waitForReady);
  }

  public void installYbcOnThePods(
      Set<NodeDetails> servers,
      boolean isReadOnlyCluster,
      String ybcSoftwareVersion,
      Map<String, String> ybcGflags) {
    installYbcOnThePods(
        servers, isReadOnlyCluster, ybcSoftwareVersion, ybcGflags, null /* placement */);
  }

  public void installYbcOnThePods(
      Set<NodeDetails> servers,
      boolean isReadOnlyCluster,
      String ybcSoftwareVersion,
      Map<String, String> ybcGflags,
      @Nullable KubernetesPlacement placement) {
    SubTaskGroup ybcUpload =
        createSubTaskGroup(KubernetesCommandExecutor.CommandType.COPY_PACKAGE.getSubTaskGroupName())
            .setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);
    createKubernetesYbcCopyPackageTask(
        ybcUpload, servers, isReadOnlyCluster, ybcSoftwareVersion, ybcGflags, placement);
    getRunnableTask().addSubTaskGroup(ybcUpload);
  }

  public void performYbcAction(
      Set<NodeDetails> servers, boolean isReadOnlyCluster, String command) {
    performYbcAction(servers, isReadOnlyCluster, command, null /* placement */);
  }

  public void performYbcAction(
      Set<NodeDetails> servers,
      boolean isReadOnlyCluster,
      String command,
      @Nullable KubernetesPlacement placement) {
    SubTaskGroup ybcAction =
        createSubTaskGroup(KubernetesCommandExecutor.CommandType.YBC_ACTION.getSubTaskGroupName())
            .setSubTaskGroupType(SubTaskGroupType.StartingNodeProcesses);
    createKubernetesYbcActionTask(ybcAction, servers, isReadOnlyCluster, command, placement);
    getRunnableTask().addSubTaskGroup(ybcAction);
  }

  // Create Kubernetes Executor task for copying YBC package and conf file to the pod
  // If this task should not be performed on a universe, eg: Universe using inbuilt
  // YBC, check for that in callsite.
  public void createKubernetesYbcCopyPackageTask(
      SubTaskGroup subTaskGroup,
      Set<NodeDetails> servers,
      boolean isReadOnlyCluster,
      String ybcSoftwareVersion,
      Map<String, String> ybcGflags,
      @Nullable KubernetesPlacement placement) {
    Universe universe = Universe.getOrBadRequest(taskParams().getUniverseUUID());
    for (NodeDetails node : servers) {
      Cluster primaryCluster = taskParams().getPrimaryCluster();
      if (primaryCluster == null) {
        primaryCluster = universe.getUniverseDetails().getPrimaryCluster();
      }
      List<Cluster> readOnlyClusters = taskParams().getReadOnlyClusters();
      if (isReadOnlyCluster && readOnlyClusters.size() == 0) {
        readOnlyClusters = universe.getUniverseDetails().getReadOnlyClusters();
      }
      UUID providerUUID =
          isReadOnlyCluster
              ? Util.getSingleProviderUUID(readOnlyClusters.get(0))
              : Util.getSingleProviderUUID(primaryCluster);
      createKubernetesYbcCopyPackageSubTask(
          subTaskGroup, node, providerUUID, ybcSoftwareVersion, ybcGflags, placement);
    }
  }

  public KubernetesCommandExecutor createPauseKubernetesUniverseTaskAZ(
      String universeName,
      String nodePrefix,
      String azCode,
      Map<String, String> config,
      int newPlacementAzMasterCount,
      boolean isReadOnlyCluster,
      boolean useNewHelmNamingStyle,
      UUID universeUUID) {
    KubernetesCommandExecutor.Params params = new KubernetesCommandExecutor.Params();
    params.newNamingStyle = helmNamingStyleOverride;
    params.universeName = universeName;
    params.commandType = KubernetesCommandExecutor.CommandType.PAUSE_AZ;
    params.azCode = azCode;
    params.helmReleaseName =
        KubernetesUtil.getHelmReleaseName(
            taskParams().nodePrefix,
            universeName,
            azCode,
            isReadOnlyCluster,
            useNewHelmNamingStyle);
    params.config = config;
    String namespace =
        KubernetesUtil.getKubernetesNamespace(
            nodePrefix, azCode, config, useNewHelmNamingStyle, isReadOnlyCluster);
    params.namespace = namespace;
    params.setUniverseUUID(universeUUID);
    KubernetesCommandExecutor task = createTask(KubernetesCommandExecutor.class);
    task.initialize(params);
    task.setUserTaskUUID(getUserTaskUUID());
    return task;
  }

  public KubernetesCommandExecutor createResumeKubernetesUniverseTaskAZ(
      String universeName,
      String nodePrefix,
      String azCode,
      Map<String, String> config,
      int newPlacementAzMasterCount,
      boolean isReadOnlyCluster,
      boolean useNewHelmNamingStyle,
      UUID universeUUID,
      UUID providerUUID) {
    KubernetesCommandExecutor.Params params = new KubernetesCommandExecutor.Params();
    params.newNamingStyle = helmNamingStyleOverride;
    Universe universe = Universe.getOrBadRequest(taskParams().getUniverseUUID());
    Provider provider = Provider.getOrBadRequest(providerUUID);
    params.universeName = universeName;
    params.commandType = KubernetesCommandExecutor.CommandType.RESUME_AZ;
    params.azCode = azCode;
    params.providerUUID = providerUUID;
    params.universeDetails = taskParams();
    params.telemetryConfig = getDesiredTelemetryConfig();
    params.helmReleaseName =
        KubernetesUtil.getHelmReleaseName(
            taskParams().nodePrefix,
            universeName,
            azCode,
            isReadOnlyCluster,
            useNewHelmNamingStyle);
    params.config = config;
    String namespace =
        KubernetesUtil.getKubernetesNamespace(
            nodePrefix, azCode, config, useNewHelmNamingStyle, isReadOnlyCluster);
    params.namespace = namespace;
    params.setUniverseUUID(universeUUID);
    params.universeConfig = universe.getConfig();
    params.ybSoftwareVersion =
        universe.getUniverseDetails().getPrimaryCluster().userIntent.ybSoftwareVersion;
    KubernetesCommandExecutor task = createTask(KubernetesCommandExecutor.class);
    task.initialize(params);
    task.setUserTaskUUID(getUserTaskUUID());
    return task;
  }

  public KubernetesCommandExecutor garbageCollectMasterVolumes(
      String universeName,
      String nodePrefix,
      String azCode,
      Map<String, String> config,
      int newPlacementAzMasterCount,
      boolean isReadOnlyCluster,
      boolean useNewHelmNamingStyle,
      UUID universeUUID) {
    return garbageCollectVolumes(
        universeName,
        nodePrefix,
        azCode,
        config,
        ServerType.MASTER,
        newPlacementAzMasterCount,
        isReadOnlyCluster,
        useNewHelmNamingStyle,
        universeUUID);
  }

  /**
   * Deletes the PVCs of serverType in the AZ that no running pod uses.
   *
   * @param serverType the server type whose PVCs to delete.
   *     <p>TSERVER is used after tservers are removed. K8s keeps a removed pod's PVC, and a later
   *     scale-up reuses it.
   *     <p>Example: az-1 goes from 3 tservers to 2. If az-1 later goes back to 3, the new pod
   *     mounts the removed tserver's PVC and comes up with its old data and UUID.
   * @param podCount how many pods of serverType the AZ has after the edit. The task first waits for
   *     that many pods, so a pod that is still starting cannot make its PVC look unused.
   */
  public KubernetesCommandExecutor garbageCollectVolumes(
      String universeName,
      String nodePrefix,
      String azCode,
      Map<String, String> config,
      ServerType serverType,
      int podCount,
      boolean isReadOnlyCluster,
      boolean useNewHelmNamingStyle,
      UUID universeUUID) {
    KubernetesCommandExecutor.Params params = new KubernetesCommandExecutor.Params();
    params.newNamingStyle = helmNamingStyleOverride;
    params.universeName = universeName;
    params.commandType = KubernetesCommandExecutor.CommandType.VOLUME_DELETE_SHELL_MODE_MASTER;
    params.serverType = serverType;
    params.azCode = azCode;
    params.helmReleaseName =
        KubernetesUtil.getHelmReleaseName(
            taskParams().nodePrefix,
            universeName,
            azCode,
            isReadOnlyCluster,
            useNewHelmNamingStyle);
    params.config = config;
    params.newPlacementAzMasterCount = podCount;
    String namespace =
        KubernetesUtil.getKubernetesNamespace(
            nodePrefix, azCode, config, useNewHelmNamingStyle, isReadOnlyCluster);
    params.namespace = namespace;
    params.setUniverseUUID(universeUUID);
    KubernetesCommandExecutor task = createTask(KubernetesCommandExecutor.class);
    task.initialize(params);
    task.setUserTaskUUID(getUserTaskUUID());
    return task;
  }

  // Create Kubernetes Executor task for perform ybc
  public void createKubernetesYbcActionTask(
      SubTaskGroup subTaskGroup,
      Set<NodeDetails> servers,
      boolean isReadOnlyCluster,
      String command,
      @Nullable KubernetesPlacement placement) {
    for (NodeDetails node : servers) {
      Cluster primaryCluster = taskParams().getPrimaryCluster();
      List<Cluster> readOnlyClusters = taskParams().getReadOnlyClusters();
      Universe universe = Universe.getOrBadRequest(taskParams().getUniverseUUID());
      if (primaryCluster == null) {
        primaryCluster = universe.getUniverseDetails().getPrimaryCluster();
      }
      if (isReadOnlyCluster && readOnlyClusters.size() == 0) {
        readOnlyClusters = universe.getUniverseDetails().getReadOnlyClusters();
      }
      UUID providerUUID =
          isReadOnlyCluster
              ? Util.getSingleProviderUUID(readOnlyClusters.get(0))
              : Util.getSingleProviderUUID(primaryCluster);
      createKubernetesYbcActionSubTask(
          subTaskGroup, node, providerUUID, isReadOnlyCluster, command, placement);
    }
  }

  public KubernetesCommandExecutor createKubernetesExecutorTaskForServerType(
      String universeName,
      KubernetesCommandExecutor.CommandType commandType,
      PlacementInfo pi,
      String az,
      String masterAddresses,
      String ybSoftwareVersion,
      ServerType serverType,
      Map<String, String> config,
      int masterPartition,
      int tserverPartition,
      Map<String, Object> universeOverrides,
      Map<String, Object> azOverrides,
      boolean isReadOnlyCluster,
      boolean enableYbc,
      boolean usePreviousGflagsChecksum) {
    return createKubernetesExecutorTaskForServerType(
        universeName,
        commandType,
        pi,
        az,
        masterAddresses,
        ybSoftwareVersion,
        serverType,
        config,
        masterPartition,
        tserverPartition,
        universeOverrides,
        azOverrides,
        isReadOnlyCluster,
        enableYbc,
        usePreviousGflagsChecksum,
        false /* namespacedServiceReleaseOwner */);
  }

  public KubernetesCommandExecutor createKubernetesExecutorTaskForServerType(
      String universeName,
      KubernetesCommandExecutor.CommandType commandType,
      PlacementInfo pi,
      String az,
      String masterAddresses,
      String ybSoftwareVersion,
      ServerType serverType,
      Map<String, String> config,
      int masterPartition,
      int tserverPartition,
      Map<String, Object> universeOverrides,
      Map<String, Object> azOverrides,
      boolean isReadOnlyCluster,
      boolean enableYbc,
      boolean usePreviousGflagsChecksum,
      boolean namespacedServiceReleaseOwner) {
    return createKubernetesExecutorTaskForServerType(
        universeName,
        commandType,
        pi,
        az,
        masterAddresses,
        ybSoftwareVersion,
        serverType,
        config,
        masterPartition,
        tserverPartition,
        universeOverrides,
        azOverrides,
        isReadOnlyCluster,
        enableYbc,
        usePreviousGflagsChecksum,
        namespacedServiceReleaseOwner,
        null /* ysqlMajorVersionUpgradeState */,
        null /* moveParams */,
        null /* oldMasterDiskSize */,
        null /* oldTserverDiskSize */,
        false /* useNewMasterDeviceInfo */,
        false /* useNewTserverDeviceInfo */);
  }

  // Create and return the Kubernetes Executor task for deployment of a k8s universe.
  public KubernetesCommandExecutor createKubernetesExecutorTaskForServerType(
      String universeName,
      KubernetesCommandExecutor.CommandType commandType,
      PlacementInfo pi,
      String az,
      String masterAddresses,
      String ybSoftwareVersion,
      ServerType serverType,
      Map<String, String> config,
      int masterPartition,
      int tserverPartition,
      Map<String, Object> universeOverrides,
      Map<String, Object> azOverrides,
      boolean isReadOnlyCluster,
      boolean enableYbc,
      boolean usePreviousGflagsChecksum,
      boolean namespacedServiceReleaseOwner,
      YsqlMajorVersionUpgradeState ysqlMajorVersionUpgradeState,
      FullMoveParams moveParams,
      @Nullable Integer oldMasterDiskSize,
      @Nullable Integer oldTserverDiskSize,
      boolean useNewMasterDeviceInfo,
      boolean useNewTserverDeviceInfo) {
    return createKubernetesExecutorTaskForServerType(
        universeName,
        commandType,
        pi,
        az,
        masterAddresses,
        ybSoftwareVersion,
        serverType,
        config,
        masterPartition,
        tserverPartition,
        universeOverrides,
        azOverrides,
        isReadOnlyCluster,
        enableYbc,
        usePreviousGflagsChecksum,
        namespacedServiceReleaseOwner,
        ysqlMajorVersionUpgradeState,
        moveParams,
        oldMasterDiskSize,
        oldTserverDiskSize,
        useNewMasterDeviceInfo,
        useNewTserverDeviceInfo,
        true /* waitForReady */);
  }

  /**
   * @param waitForReady false makes a helm install or upgrade skip waiting for pods to be Ready.
   */
  public KubernetesCommandExecutor createKubernetesExecutorTaskForServerType(
      String universeName,
      KubernetesCommandExecutor.CommandType commandType,
      PlacementInfo pi,
      String az,
      String masterAddresses,
      String ybSoftwareVersion,
      ServerType serverType,
      Map<String, String> config,
      int masterPartition,
      int tserverPartition,
      Map<String, Object> universeOverrides,
      Map<String, Object> azOverrides,
      boolean isReadOnlyCluster,
      boolean enableYbc,
      boolean usePreviousGflagsChecksum,
      boolean namespacedServiceReleaseOwner,
      YsqlMajorVersionUpgradeState ysqlMajorVersionUpgradeState,
      FullMoveParams moveParams,
      @Nullable Integer oldMasterDiskSize,
      @Nullable Integer oldTserverDiskSize,
      boolean useNewMasterDeviceInfo,
      boolean useNewTserverDeviceInfo,
      boolean waitForReady) {
    KubernetesCommandExecutor.Params params = new KubernetesCommandExecutor.Params();
    params.newNamingStyle = helmNamingStyleOverride;
    Universe universe = Universe.getOrBadRequest(taskParams().getUniverseUUID());
    Cluster primaryCluster = taskParams().getPrimaryCluster();
    if (primaryCluster == null) {
      primaryCluster = universe.getUniverseDetails().getPrimaryCluster();
    }
    List<Cluster> readonlyClusters = readOnlyClustersOrUniverse(universe);
    params.providerUUID =
        isReadOnlyCluster
            ? Util.getSingleProviderUUID(readonlyClusters.get(0))
            : Util.getSingleProviderUUID(primaryCluster);

    params.commandType = commandType;
    params.setUniverseUUID(taskParams().getUniverseUUID());
    params.azCode = az;
    params.waitForReady = waitForReady;
    params.helmReleaseName =
        KubernetesUtil.getHelmReleaseName(
            taskParams().nodePrefix,
            universeName,
            az,
            isReadOnlyCluster,
            taskParams().useNewHelmNamingStyle);
    params.universeOverrides = universeOverrides;
    params.azOverrides = azOverrides;

    if (masterAddresses != null) {
      params.masterAddresses = masterAddresses;
    }
    if (ybSoftwareVersion != null) {
      params.ybSoftwareVersion = ybSoftwareVersion;
    }
    if (pi != null) {
      params.placementInfo = pi;
    }
    if (config != null) {
      params.config = config;
      // This assumes that the config is az config.
      // params.namespace remains null if config is not passed.
      params.namespace =
          KubernetesUtil.getKubernetesNamespace(
              taskParams().nodePrefix,
              az,
              config,
              taskParams().useNewHelmNamingStyle,
              isReadOnlyCluster);
    }
    // sending in the entire taskParams only for selected commandTypes that need it
    if (commandType == CommandType.HELM_INSTALL || commandType == CommandType.HELM_UPGRADE) {
      params.universeDetails = taskParams();
      params.universeConfig = universe.getConfig();
      params.telemetryConfig = getDesiredTelemetryConfig();
    }
    // Case when new Universe is being created, we set the gflag "master_join_existing_cluster"
    // to 'false'.
    if ((commandType == CommandType.HELM_INSTALL) && StringUtils.isNotEmpty(masterAddresses)) {
      params.masterJoinExistingCluster = false;
    }
    if (ysqlMajorVersionUpgradeState != null) {
      params.ysqlMajorVersionUpgradeState = ysqlMajorVersionUpgradeState;
    }
    params.masterPartition = masterPartition;
    params.tserverPartition = tserverPartition;
    params.serverType = serverType;
    params.isReadOnlyCluster = isReadOnlyCluster;
    params.setEnableYbc(enableYbc);
    params.usePreviousGflagsChecksum = usePreviousGflagsChecksum;
    // pg_data only lives on the tserver pods, so the master StatefulSet never needs the reconcile.
    params.reconcilePgDataOwnershipToRoot =
        reconcilePgDataOwnershipToRoot && serverType == ServerType.TSERVER;
    // full move for AZs runs after disk resize, set params accordingly
    if (oldMasterDiskSize != null) {
      params.oldMasterDiskSize = oldMasterDiskSize;
    }
    if (oldTserverDiskSize != null) {
      params.oldTsDiskSize = oldTserverDiskSize;
    }
    params.fullMoveParams = moveParams;
    params.useNewMasterDeviceInfo = useNewMasterDeviceInfo;
    params.useNewTserverDeviceInfo = useNewTserverDeviceInfo;

    // Since create universe is running helm installs in parallel
    // we need to make sure only one enables namespaced service to prevent
    // race.
    if (namespacedServiceReleaseOwner && commandType == CommandType.HELM_INSTALL) {
      params.createNamespacedService = true;
    }
    KubernetesCommandExecutor task = createTask(KubernetesCommandExecutor.class);
    task.initialize(params);
    return task;
  }

  protected KubernetesCommandExecutor createFullMoveSubTask(
      boolean isReadOnlyCluster,
      UUID providerUUID,
      String az,
      String universeName,
      Map<String, Object> universeOverrides,
      Map<String, Object> azOverrides,
      String masterAddresses,
      String ybSoftwareVersion,
      Map<String, String> config,
      PlacementInfo pi,
      int masterPartition,
      int tserverPartition,
      ServerType serverType,
      boolean enableYbc,
      String ybcSoftwareVersion,
      @Nullable Integer oldMasterDiskSize,
      @Nullable Integer oldTserverDiskSize,
      boolean useNewMasterDeviceInfo,
      boolean useNewTserverDeviceInfo,
      FullMoveParams fullMoveParams) {
    KubernetesCommandExecutor.Params params = new KubernetesCommandExecutor.Params();
    params.newNamingStyle = helmNamingStyleOverride;
    Universe universe = Universe.getOrBadRequest(taskParams().getUniverseUUID());
    params.providerUUID = providerUUID;
    params.commandType = CommandType.HELM_UPGRADE;
    params.universeDetails = taskParams();
    params.universeConfig = universe.getConfig();
    params.telemetryConfig = getDesiredTelemetryConfig();
    params.setUniverseUUID(taskParams().getUniverseUUID());
    params.azCode = az;
    params.helmReleaseName =
        KubernetesUtil.getHelmReleaseName(
            taskParams().nodePrefix,
            universeName,
            az,
            isReadOnlyCluster,
            taskParams().useNewHelmNamingStyle);
    params.universeOverrides = universeOverrides;
    params.azOverrides = azOverrides;
    params.universeName = universeName;

    if (masterAddresses != null) {
      params.masterAddresses = masterAddresses;
    }
    if (ybSoftwareVersion != null) {
      params.ybSoftwareVersion = ybSoftwareVersion;
    }
    if (pi != null) {
      params.placementInfo = pi;
    }
    if (config != null) {
      params.config = config;
      // This assumes that the config is az config.
      // params.namespace remains null if config is not passed.
      params.namespace =
          KubernetesUtil.getKubernetesNamespace(
              taskParams().nodePrefix,
              az,
              config,
              taskParams().useNewHelmNamingStyle,
              isReadOnlyCluster);
    }
    // master and tserver partition for active AZ
    params.masterPartition = masterPartition;
    params.tserverPartition = tserverPartition;
    params.serverType = serverType;
    params.isReadOnlyCluster = isReadOnlyCluster;
    params.setEnableYbc(enableYbc);
    params.setYbcSoftwareVersion(ybcSoftwareVersion);
    params.usePreviousGflagsChecksum = false;
    params.usePreviousCertChecksum = false;
    params.useNewMasterDeviceInfo = useNewMasterDeviceInfo;
    params.useNewTserverDeviceInfo = useNewTserverDeviceInfo;
    // full move for AZs runs after disk resize, set params accordingly
    if (oldMasterDiskSize != null) {
      params.oldMasterDiskSize = oldMasterDiskSize;
    }
    if (oldTserverDiskSize != null) {
      params.oldTsDiskSize = oldTserverDiskSize;
    }
    params.fullMoveParams = fullMoveParams;
    KubernetesCommandExecutor task = createTask(KubernetesCommandExecutor.class);
    task.initialize(params);
    return task;
  }

  public void createSingleKubernetesExecutorTask(
      String universeName,
      KubernetesCommandExecutor.CommandType commandType,
      boolean isReadCluster) {
    createSingleKubernetesExecutorTask(universeName, commandType, null, isReadCluster);
  }

  // Create a single Kubernetes Executor task in case we cannot execute tasks in parallel.
  public void createSingleKubernetesExecutorTask(
      String universeName,
      KubernetesCommandExecutor.CommandType commandType,
      PlacementInfo pi,
      boolean isReadOnlyCluster) {
    createSingleKubernetesExecutorTaskForServerType(
        universeName,
        commandType,
        pi,
        null,
        null,
        null,
        ServerType.EITHER,
        null,
        0 /* master partition */,
        0 /* tserver partition */,
        null, /* universeOverrides */
        null, /* azOverrides */
        isReadOnlyCluster,
        null,
        null);
  }

  public void createSingleKubernetesExecutorTaskForServerType(
      String universeName,
      KubernetesCommandExecutor.CommandType commandType,
      PlacementInfo pi,
      String az,
      String masterAddresses,
      String ybSoftwareVersion,
      ServerType serverType,
      Map<String, String> config,
      int masterPartition,
      int tserverPartition,
      Map<String, Object> universeOverrides,
      Map<String, Object> azOverrides,
      boolean isReadOnlyCluster,
      String podName,
      String newDiskSize) {
    createSingleKubernetesExecutorTaskForServerType(
        universeName,
        commandType,
        pi,
        az,
        masterAddresses,
        ybSoftwareVersion,
        serverType,
        config,
        masterPartition,
        tserverPartition,
        universeOverrides,
        azOverrides,
        isReadOnlyCluster,
        podName,
        newDiskSize,
        false,
        false,
        null);
  }

  // Create a single Kubernetes Executor task in case we cannot execute tasks in parallel.
  public void createSingleKubernetesExecutorTaskForServerType(
      String universeName,
      KubernetesCommandExecutor.CommandType commandType,
      PlacementInfo pi,
      String az,
      String masterAddresses,
      String ybSoftwareVersion,
      ServerType serverType,
      Map<String, String> config,
      int masterPartition,
      int tserverPartition,
      Map<String, Object> universeOverrides,
      Map<String, Object> azOverrides,
      boolean isReadOnlyCluster,
      String podName,
      String newDiskSize,
      boolean ignoreErrors) {
    createSingleKubernetesExecutorTaskForServerType(
        universeName,
        commandType,
        pi,
        az,
        masterAddresses,
        ybSoftwareVersion,
        serverType,
        config,
        masterPartition,
        tserverPartition,
        universeOverrides,
        azOverrides,
        isReadOnlyCluster,
        podName,
        newDiskSize,
        ignoreErrors,
        false,
        null);
  }

  // Create a single Kubernetes Executor task in case we cannot execute tasks in parallel.
  public void createSingleKubernetesExecutorTaskForServerType(
      String universeName,
      KubernetesCommandExecutor.CommandType commandType,
      PlacementInfo pi,
      String az,
      String masterAddresses,
      String ybSoftwareVersion,
      ServerType serverType,
      Map<String, String> config,
      int masterPartition,
      int tserverPartition,
      Map<String, Object> universeOverrides,
      Map<String, Object> azOverrides,
      boolean isReadOnlyCluster,
      String podName,
      String newDiskSize,
      boolean ignoreErrors,
      boolean enableYbc,
      String ybcSoftwareVersion) {
    createSingleKubernetesExecutorTaskForServerType(
        universeName,
        commandType,
        pi,
        az,
        masterAddresses,
        ybSoftwareVersion,
        serverType,
        config,
        masterPartition,
        tserverPartition,
        universeOverrides,
        azOverrides,
        isReadOnlyCluster,
        podName,
        newDiskSize,
        ignoreErrors,
        enableYbc,
        ybcSoftwareVersion,
        false /* usePreviousGflagsChecksum */,
        null /* previousGflagsChecksumMap */,
        null /* ysqlMajorVersionUpgradeState */,
        null /* rootCAUUID */);
  }

  public void createSingleKubernetesExecutorTaskForServerType(
      String universeName,
      KubernetesCommandExecutor.CommandType commandType,
      PlacementInfo pi,
      String az,
      String masterAddresses,
      String ybSoftwareVersion,
      ServerType serverType,
      Map<String, String> config,
      int masterPartition,
      int tserverPartition,
      Map<String, Object> universeOverrides,
      Map<String, Object> azOverrides,
      boolean isReadOnlyCluster,
      String podName,
      String newDiskSize,
      boolean ignoreErrors,
      boolean enableYbc,
      String ybcSoftwareVersion,
      boolean usePreviousGflagsChecksum,
      Map<ServerType, String> previousGflagsChecksumMap,
      YsqlMajorVersionUpgradeState ysqlMajorVersionUpgradeState,
      UUID rootCAUUID) {
    createSingleKubernetesExecutorTaskForServerType(
        universeName,
        commandType,
        pi,
        az,
        masterAddresses,
        ybSoftwareVersion,
        serverType,
        config,
        masterPartition,
        tserverPartition,
        universeOverrides,
        azOverrides,
        isReadOnlyCluster,
        podName,
        newDiskSize,
        ignoreErrors,
        enableYbc,
        ybcSoftwareVersion,
        usePreviousGflagsChecksum,
        previousGflagsChecksumMap,
        ysqlMajorVersionUpgradeState,
        rootCAUUID,
        false /* useExistingServerCert */);
  }

  // Create a single Kubernetes Executor task in case we cannot execute tasks in parallel.
  public void createSingleKubernetesExecutorTaskForServerType(
      String universeName,
      KubernetesCommandExecutor.CommandType commandType,
      PlacementInfo pi,
      String az,
      String masterAddresses,
      String ybSoftwareVersion,
      ServerType serverType,
      Map<String, String> config,
      int masterPartition,
      int tserverPartition,
      Map<String, Object> universeOverrides,
      Map<String, Object> azOverrides,
      boolean isReadOnlyCluster,
      String podName,
      String newDiskSize,
      boolean ignoreErrors,
      boolean enableYbc,
      String ybcSoftwareVersion,
      boolean usePreviousGflagsChecksum,
      Map<ServerType, String> previousGflagsChecksumMap,
      YsqlMajorVersionUpgradeState ysqlMajorVersionUpgradeState,
      UUID rootCAUUID,
      boolean useExistingServerCert) {
    createSingleKubernetesExecutorTaskForServerType(
        universeName,
        commandType,
        pi,
        az,
        masterAddresses,
        ybSoftwareVersion,
        serverType,
        config,
        masterPartition,
        tserverPartition,
        universeOverrides,
        azOverrides,
        isReadOnlyCluster,
        podName,
        newDiskSize,
        ignoreErrors,
        enableYbc,
        ybcSoftwareVersion,
        usePreviousGflagsChecksum,
        previousGflagsChecksumMap,
        ysqlMajorVersionUpgradeState,
        rootCAUUID,
        useExistingServerCert,
        false /* useNewMasterDeviceInfo */,
        false /* useNewTserverDeviceInfo */);
  }

  public void createSingleKubernetesExecutorTaskForServerType(
      String universeName,
      KubernetesCommandExecutor.CommandType commandType,
      PlacementInfo pi,
      String az,
      String masterAddresses,
      String ybSoftwareVersion,
      ServerType serverType,
      Map<String, String> config,
      int masterPartition,
      int tserverPartition,
      Map<String, Object> universeOverrides,
      Map<String, Object> azOverrides,
      boolean isReadOnlyCluster,
      String podName,
      String newDiskSize,
      boolean ignoreErrors,
      boolean enableYbc,
      String ybcSoftwareVersion,
      boolean usePreviousGflagsChecksum,
      Map<ServerType, String> previousGflagsChecksumMap,
      YsqlMajorVersionUpgradeState ysqlMajorVersionUpgradeState,
      UUID rootCAUUID,
      boolean useExistingServerCert,
      boolean useNewMasterDeviceInfo,
      boolean useNewTserverDeviceInfo) {
    SubTaskGroup subTaskGroup = createSubTaskGroup(commandType.getSubTaskGroupName(), ignoreErrors);
    subTaskGroup.addSubTask(
        getSingleKubernetesExecutorTaskForServerTypeTask(
            universeName,
            commandType,
            pi,
            az,
            masterAddresses,
            ybSoftwareVersion,
            serverType,
            config,
            masterPartition,
            tserverPartition,
            universeOverrides,
            azOverrides,
            isReadOnlyCluster,
            podName,
            newDiskSize,
            enableYbc,
            ybcSoftwareVersion,
            usePreviousGflagsChecksum,
            previousGflagsChecksumMap,
            false /* usePreviousCertChecksum */,
            null /* previousCertChecksum */,
            useNewMasterDeviceInfo,
            useNewTserverDeviceInfo,
            ysqlMajorVersionUpgradeState,
            rootCAUUID,
            useExistingServerCert));
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    subTaskGroup.setSubTaskGroupType(UserTaskDetails.SubTaskGroupType.Provisioning);
  }

  public KubernetesCommandExecutor getSingleKubernetesExecutorTaskForServerTypeTask(
      String universeName,
      KubernetesCommandExecutor.CommandType commandType,
      PlacementInfo pi,
      String az,
      String masterAddresses,
      String ybSoftwareVersion,
      ServerType serverType,
      Map<String, String> config,
      int masterPartition,
      int tserverPartition,
      Map<String, Object> universeOverrides,
      Map<String, Object> azOverrides,
      boolean isReadOnlyCluster,
      String podName,
      String newDiskSize,
      boolean enableYbc,
      String ybcSoftwareVersion) {
    return getSingleKubernetesExecutorTaskForServerTypeTask(
        universeName,
        commandType,
        pi,
        az,
        masterAddresses,
        ybSoftwareVersion,
        serverType,
        config,
        masterPartition,
        tserverPartition,
        universeOverrides,
        azOverrides,
        isReadOnlyCluster,
        podName,
        newDiskSize,
        enableYbc,
        ybcSoftwareVersion,
        false /* usePreviousGflagsChecksum */,
        null /* previousGflagsChecksumMap */,
        false /* usePreviousCertChecksum */,
        null /* previousCertChecksum */,
        false, /* useNewMasterDeviceInfo */
        false /* useNewTserverDeviceInfo */,
        null /* ysqlMajorVersionUpgradeState */,
        null /* rootCAUUID */);
  }

  public KubernetesCommandExecutor getSingleKubernetesExecutorTaskForServerTypeTask(
      String universeName,
      KubernetesCommandExecutor.CommandType commandType,
      PlacementInfo pi,
      String az,
      String masterAddresses,
      String ybSoftwareVersion,
      ServerType serverType,
      Map<String, String> config,
      int masterPartition,
      int tserverPartition,
      Map<String, Object> universeOverrides,
      Map<String, Object> azOverrides,
      boolean isReadOnlyCluster,
      String podName,
      String newDiskSize,
      boolean enableYbc,
      String ybcSoftwareVersion,
      boolean usePreviousGflagsChecksum,
      Map<ServerType, String> previousGflagsChecksumMap,
      boolean usePreviousCertChecksum,
      String previousCertChecksum,
      boolean useNewMasterDeviceInfo,
      boolean useNewTserverDeviceInfo,
      YsqlMajorVersionUpgradeState ysqlMajorVersionUpgradeState,
      UUID rootCAUUID) {
    return getSingleKubernetesExecutorTaskForServerTypeTask(
        universeName,
        commandType,
        pi,
        az,
        masterAddresses,
        ybSoftwareVersion,
        serverType,
        config,
        masterPartition,
        tserverPartition,
        universeOverrides,
        azOverrides,
        isReadOnlyCluster,
        podName,
        newDiskSize,
        enableYbc,
        ybcSoftwareVersion,
        usePreviousGflagsChecksum,
        previousGflagsChecksumMap,
        usePreviousCertChecksum,
        previousCertChecksum,
        useNewMasterDeviceInfo,
        useNewTserverDeviceInfo,
        ysqlMajorVersionUpgradeState,
        rootCAUUID,
        false /* useExistingServerCert */);
  }

  public KubernetesCommandExecutor getSingleKubernetesExecutorTaskForServerTypeTask(
      String universeName,
      KubernetesCommandExecutor.CommandType commandType,
      PlacementInfo pi,
      String az,
      String masterAddresses,
      String ybSoftwareVersion,
      ServerType serverType,
      Map<String, String> config,
      int masterPartition,
      int tserverPartition,
      Map<String, Object> universeOverrides,
      Map<String, Object> azOverrides,
      boolean isReadOnlyCluster,
      String podName,
      String newDiskSize,
      boolean enableYbc,
      String ybcSoftwareVersion,
      boolean usePreviousGflagsChecksum,
      Map<ServerType, String> previousGflagsChecksumMap,
      boolean usePreviousCertChecksum,
      String previousCertChecksum,
      boolean useNewMasterDeviceInfo,
      boolean useNewTserverDeviceInfo,
      YsqlMajorVersionUpgradeState ysqlMajorVersionUpgradeState,
      UUID rootCAUUID,
      boolean useExistingServerCert) {
    KubernetesCommandExecutor.Params params = new KubernetesCommandExecutor.Params();
    params.newNamingStyle = helmNamingStyleOverride;
    params.podInfoBothNamingStyles = podInfoBothNamingStyles;
    Universe universe = Universe.getOrBadRequest(taskParams().getUniverseUUID());
    Cluster primaryCluster = taskParams().getPrimaryCluster();
    if (primaryCluster == null) {
      primaryCluster = universe.getUniverseDetails().getPrimaryCluster();
    }
    List<Cluster> readonlyClusters = readOnlyClustersOrUniverse(universe);
    params.providerUUID =
        isReadOnlyCluster
            ? Util.getSingleProviderUUID(readonlyClusters.get(0))
            : Util.getSingleProviderUUID(primaryCluster);
    params.commandType = commandType;
    params.setUniverseUUID(taskParams().getUniverseUUID());
    params.azCode = az;
    params.helmReleaseName =
        KubernetesUtil.getHelmReleaseName(
            taskParams().nodePrefix,
            universeName,
            az,
            isReadOnlyCluster,
            taskParams().useNewHelmNamingStyle);
    params.universeOverrides = universeOverrides;
    params.azOverrides = azOverrides;
    params.universeName = universeName;
    params.telemetryConfig = getDesiredTelemetryConfig();
    // sending in the entire taskParams only for selected commandTypes that need it
    if (commandType == CommandType.HELM_INSTALL) {
      params.universeDetails = taskParams();
      params.universeConfig = universe.getConfig();
    } else if (commandType == CommandType.HELM_UPGRADE) {
      params.universeConfig = universe.getConfig();
      if (useNewMasterDeviceInfo || useNewTserverDeviceInfo) {
        // Only update the deviceInfo all other things remain same
        params.universeDetails = universe.getUniverseDetails();
        // Carry over the target instance type / node resource spec from the task params.
        // Rendering the storage stanza from the new device info (below) requires switching the
        // base universeDetails to the persisted (DB) copy, which still holds the pre-edit instance
        // type. Callers that also change the instance type (edit-universe) would otherwise have
        // their resource change silently dropped by this Helm upgrade. This is a no-op for callers
        // that do not change the instance type (e.g. disk resize / full move), since the copied
        // values are identical to what is already persisted.
        Cluster taskDeviceCluster =
            isReadOnlyCluster
                ? taskParams().getReadOnlyClusters().get(0)
                : taskParams().getPrimaryCluster();
        Cluster paramsDeviceCluster =
            isReadOnlyCluster
                ? params.universeDetails.getReadOnlyClusters().get(0)
                : params.universeDetails.getPrimaryCluster();
        if (taskDeviceCluster != null && paramsDeviceCluster != null) {
          paramsDeviceCluster.userIntent.instanceType = taskDeviceCluster.userIntent.instanceType;
          paramsDeviceCluster.userIntent.masterInstanceType =
              taskDeviceCluster.userIntent.masterInstanceType;
          paramsDeviceCluster.userIntent.tserverK8SNodeResourceSpec =
              taskDeviceCluster.userIntent.tserverK8SNodeResourceSpec;
          paramsDeviceCluster.userIntent.masterK8SNodeResourceSpec =
              taskDeviceCluster.userIntent.masterK8SNodeResourceSpec;
        }
        // Every release renders the primary cluster's expose service setting.
        params.universeDetails.getPrimaryCluster().userIntent.enableExposingService =
            primaryCluster.userIntent.enableExposingService;
        if (useNewTserverDeviceInfo) {
          if (isReadOnlyCluster) {
            params.universeDetails.getReadOnlyClusters().get(0).userIntent.deviceInfo =
                taskParams().getReadOnlyClusters().get(0).userIntent.deviceInfo;
            params
                .universeDetails
                .getReadOnlyClusters()
                .get(0)
                .userIntent
                .setUserIntentOverrides(
                    taskParams().getReadOnlyClusters().get(0).userIntent.getUserIntentOverrides());
          } else {
            params.universeDetails.getPrimaryCluster().userIntent.deviceInfo =
                taskParams().getPrimaryCluster().userIntent.deviceInfo;
            params
                .universeDetails
                .getPrimaryCluster()
                .userIntent
                .setUserIntentOverrides(
                    taskParams().getPrimaryCluster().userIntent.getUserIntentOverrides());
          }
        }
        if (useNewMasterDeviceInfo) {
          params.universeDetails.getPrimaryCluster().userIntent.masterDeviceInfo =
              taskParams().getPrimaryCluster().userIntent.masterDeviceInfo;
          params
              .universeDetails
              .getPrimaryCluster()
              .userIntent
              .setUserIntentOverrides(
                  taskParams().getPrimaryCluster().userIntent.getUserIntentOverrides());
        }
      } else {
        params.universeDetails = taskParams();
      }
    }

    if (masterAddresses != null) {
      params.masterAddresses = masterAddresses;
    }
    if (ybSoftwareVersion != null) {
      params.ybSoftwareVersion = ybSoftwareVersion;
    }
    if (pi != null) {
      params.placementInfo = pi;
    }
    if (config != null) {
      params.config = config;
      // This assumes that the config is az config.
      // params.namespace remains null if config is not passed.
      params.namespace =
          KubernetesUtil.getKubernetesNamespace(
              taskParams().nodePrefix,
              az,
              config,
              taskParams().useNewHelmNamingStyle,
              isReadOnlyCluster);
    }
    if (ysqlMajorVersionUpgradeState != null) {
      params.ysqlMajorVersionUpgradeState = ysqlMajorVersionUpgradeState;
    }
    params.masterPartition = masterPartition;
    params.tserverPartition = tserverPartition;
    params.serverType = serverType;
    params.isReadOnlyCluster = isReadOnlyCluster;
    params.podName = podName;
    params.newDiskSize = newDiskSize;
    // pg_data only lives on the tserver pods, so the master StatefulSet never needs the reconcile.
    params.reconcilePgDataOwnershipToRoot =
        reconcilePgDataOwnershipToRoot && serverType == ServerType.TSERVER;
    params.setEnableYbc(enableYbc);
    params.setYbcSoftwareVersion(ybcSoftwareVersion);
    params.usePreviousGflagsChecksum = usePreviousGflagsChecksum;
    params.previousGflagsChecksumMap = previousGflagsChecksumMap;
    params.usePreviousCertChecksum = usePreviousCertChecksum;
    params.previousCertChecksum = previousCertChecksum;
    params.useNewMasterDeviceInfo = useNewMasterDeviceInfo;
    params.useNewTserverDeviceInfo = useNewTserverDeviceInfo;
    params.rootCA = rootCAUUID;
    params.useExistingServerCert = useExistingServerCert;
    KubernetesCommandExecutor task = createTask(KubernetesCommandExecutor.class);
    task.initialize(params);
    return task;
  }

  public KubernetesCommandExecutor getSingleNonRollingKubernetesExecutorTaskForServerTypeTask(
      String universeName,
      KubernetesCommandExecutor.CommandType commandType,
      PlacementInfo pi,
      String az,
      String masterAddresses,
      String ybSoftwareVersion,
      ServerType serverType,
      Map<String, String> config,
      Map<String, Object> universeOverrides,
      Map<String, Object> azOverrides,
      boolean isReadOnlyCluster,
      boolean enableYbc,
      YsqlMajorVersionUpgradeState ysqlMajorVersionUpgradeState,
      UUID rootCAUUID) {
    KubernetesCommandExecutor.Params params = new KubernetesCommandExecutor.Params();
    params.newNamingStyle = helmNamingStyleOverride;
    Universe universe = Universe.getOrBadRequest(taskParams().getUniverseUUID());
    Cluster primaryCluster = taskParams().getPrimaryCluster();
    if (primaryCluster == null) {
      primaryCluster = universe.getUniverseDetails().getPrimaryCluster();
    }
    List<Cluster> readonlyClusters = readOnlyClustersOrUniverse(universe);
    params.providerUUID =
        isReadOnlyCluster
            ? Util.getSingleProviderUUID(readonlyClusters.get(0))
            : Util.getSingleProviderUUID(primaryCluster);
    params.commandType = commandType;
    params.setUniverseUUID(taskParams().getUniverseUUID());
    params.azCode = az;
    params.helmReleaseName =
        KubernetesUtil.getHelmReleaseName(
            taskParams().nodePrefix,
            universeName,
            az,
            isReadOnlyCluster,
            taskParams().useNewHelmNamingStyle);
    params.universeOverrides = universeOverrides;
    params.azOverrides = azOverrides;
    params.universeName = universeName;
    params.rootCA = rootCAUUID;

    // sending in the entire taskParams only for selected commandTypes that need it
    if (commandType == CommandType.HELM_INSTALL || commandType == CommandType.HELM_UPGRADE) {
      params.universeDetails = taskParams();
      params.universeConfig = universe.getConfig();
      params.telemetryConfig = getDesiredTelemetryConfig();
    }
    if (masterAddresses != null) {
      params.masterAddresses = masterAddresses;
    }
    if (ybSoftwareVersion != null) {
      params.ybSoftwareVersion = ybSoftwareVersion;
    }
    if (pi != null) {
      params.placementInfo = pi;
    }
    if (config != null) {
      params.config = config;
      // This assumes that the config is az config.
      // params.namespace remains null if config is not passed.
      params.namespace =
          KubernetesUtil.getKubernetesNamespace(
              taskParams().nodePrefix,
              az,
              config,
              taskParams().useNewHelmNamingStyle,
              isReadOnlyCluster);
    }
    if (ysqlMajorVersionUpgradeState != null) {
      params.ysqlMajorVersionUpgradeState = ysqlMajorVersionUpgradeState;
    }
    params.serverType = serverType;
    params.isReadOnlyCluster = isReadOnlyCluster;
    params.updateStrategy = KubernetesCommandExecutor.UpdateStrategy.OnDelete;
    // pg_data only lives on the tserver pods, so the master StatefulSet never needs the reconcile.
    params.reconcilePgDataOwnershipToRoot =
        reconcilePgDataOwnershipToRoot && serverType == ServerType.TSERVER;
    params.setEnableYbc(enableYbc);
    KubernetesCommandExecutor task = createTask(KubernetesCommandExecutor.class);
    task.initialize(params);
    return task;
  }

  public KubernetesCommandExecutor getSingleNonRestartKubernetesExecutorTaskForServerTypeTask(
      String universeName,
      PlacementInfo pi,
      String az,
      String masterAddresses,
      String ybSoftwareVersion,
      ServerType serverType,
      int masterPartition,
      int tserverPartition,
      Map<String, String> config,
      Map<String, Object> universeOverrides,
      Map<String, Object> azOverrides,
      boolean isReadOnlyCluster,
      boolean enableYbc,
      YsqlMajorVersionUpgradeState ysqlMajorVersionUpgradeState,
      UUID rootCAUUID) {
    return getSingleNonRestartKubernetesExecutorTaskForServerTypeTask(
        universeName,
        pi,
        az,
        masterAddresses,
        ybSoftwareVersion,
        serverType,
        masterPartition,
        tserverPartition,
        config,
        universeOverrides,
        azOverrides,
        isReadOnlyCluster,
        enableYbc,
        ysqlMajorVersionUpgradeState,
        rootCAUUID,
        null /* keptDiskSizes */,
        false /* newMasterSpec */,
        true /* waitForReady */);
  }

  /**
   * @param keptDiskSizes null to render the edit's new disk spec. Non-null to render the spec the
   *     StatefulSets run with now: storage class and volume count from the universe, and disk size
   *     from this map per server type, or from the universe when the map has none. See
   *     keepDiskSpecAZs in upgradePodsNonRestart.
   * @param newMasterSpec with keptDiskSizes, render the edit's master disk spec and keep only the
   *     tserver's. See newMasterSpecAZs in upgradePodsNonRestart.
   */
  public KubernetesCommandExecutor getSingleNonRestartKubernetesExecutorTaskForServerTypeTask(
      String universeName,
      PlacementInfo pi,
      String az,
      String masterAddresses,
      String ybSoftwareVersion,
      ServerType serverType,
      int masterPartition,
      int tserverPartition,
      Map<String, String> config,
      Map<String, Object> universeOverrides,
      Map<String, Object> azOverrides,
      boolean isReadOnlyCluster,
      boolean enableYbc,
      YsqlMajorVersionUpgradeState ysqlMajorVersionUpgradeState,
      UUID rootCAUUID,
      @Nullable Map<ServerType, Integer> keptDiskSizes,
      boolean newMasterSpec,
      boolean waitForReady) {
    KubernetesCommandExecutor.Params params = new KubernetesCommandExecutor.Params();
    params.newNamingStyle = helmNamingStyleOverride;
    Universe universe = Universe.getOrBadRequest(taskParams().getUniverseUUID());
    Cluster primaryCluster = taskParams().getPrimaryCluster();
    if (primaryCluster == null) {
      primaryCluster = universe.getUniverseDetails().getPrimaryCluster();
    }
    List<Cluster> readonlyClusters = readOnlyClustersOrUniverse(universe);
    params.providerUUID =
        isReadOnlyCluster
            ? Util.getSingleProviderUUID(readonlyClusters.get(0))
            : Util.getSingleProviderUUID(primaryCluster);
    params.commandType = CommandType.HELM_UPGRADE;
    params.setUniverseUUID(taskParams().getUniverseUUID());
    params.azCode = az;
    params.waitForReady = waitForReady;
    params.helmReleaseName =
        KubernetesUtil.getHelmReleaseName(
            taskParams().nodePrefix,
            universeName,
            az,
            isReadOnlyCluster,
            taskParams().useNewHelmNamingStyle);
    params.universeOverrides = universeOverrides;
    params.azOverrides = azOverrides;
    params.universeName = universeName;
    params.universeDetails = taskParams();
    if (isReadOnlyCluster && taskParams().getReadOnlyClusters().isEmpty()) {
      // The executor reads the read replica from these details. An edit of the primary alone
      // renders the read replica's Secrets too, and its params lack the read replica.
      UniverseDefinitionTaskParams details =
          Json.fromJson(Json.toJson(taskParams()), UniverseDefinitionTaskParams.class);
      Cluster readReplica = readonlyClusters.get(0);
      details.upsertCluster(
          readReplica.userIntent,
          readReplica.getPartitions(),
          readReplica.placementInfo,
          readReplica.uuid,
          readReplica.clusterType);
      params.universeDetails = details;
    }
    params.universeConfig = universe.getConfig();
    params.telemetryConfig = getDesiredTelemetryConfig();
    if (masterAddresses != null) {
      params.masterAddresses = masterAddresses;
    }
    if (ybSoftwareVersion != null) {
      params.ybSoftwareVersion = ybSoftwareVersion;
    }
    if (pi != null) {
      params.placementInfo = pi;
    }
    if (config != null) {
      params.config = config;
      // This assumes that the config is az config.
      // params.namespace remains null if config is not passed.
      params.namespace =
          KubernetesUtil.getKubernetesNamespace(
              taskParams().nodePrefix,
              az,
              config,
              taskParams().useNewHelmNamingStyle,
              isReadOnlyCluster);
    }
    if (ysqlMajorVersionUpgradeState != null) {
      params.ysqlMajorVersionUpgradeState = ysqlMajorVersionUpgradeState;
    }
    params.serverType = serverType;
    params.masterPartition = masterPartition;
    params.tserverPartition = tserverPartition;
    params.isReadOnlyCluster = isReadOnlyCluster;
    params.setEnableYbc(enableYbc);
    params.usePreviousGflagsChecksum = true; /* using true always */
    params.usePreviousCertChecksum = true /* use true always */;
    params.useNewMasterDeviceInfo = true;
    params.useNewTserverDeviceInfo = true;
    params.useNewTserverDeviceInfo = true;
    params.useNewMasterDeviceInfo = true;
    if (keptDiskSizes != null) {
      params.useNewMasterDeviceInfo = newMasterSpec;
      params.useNewTserverDeviceInfo = false;
      params.oldMasterDiskSize = keptDiskSizes.get(ServerType.MASTER);
      params.oldTsDiskSize = keptDiskSizes.get(ServerType.TSERVER);
    }
    params.rootCA = rootCAUUID;
    KubernetesCommandExecutor task = createTask(KubernetesCommandExecutor.class);
    task.initialize(params);
    return task;
  }

  public KubernetesWaitForPod getKubernetesWaitForPodTask(
      String universeName,
      KubernetesWaitForPod.CommandType commandType,
      String podName,
      String az,
      Map<String, String> config,
      boolean isReadOnlyCluster) {
    KubernetesWaitForPod.Params params = new KubernetesWaitForPod.Params();
    Cluster primaryCluster = taskParams().getPrimaryCluster();
    if (primaryCluster == null) {
      primaryCluster =
          Universe.getOrBadRequest(taskParams().getUniverseUUID())
              .getUniverseDetails()
              .getPrimaryCluster();
    }
    params.providerUUID = Util.getSingleProviderUUID(primaryCluster);
    params.commandType = commandType;
    params.helmReleaseName =
        KubernetesUtil.getHelmReleaseName(
            taskParams().nodePrefix,
            universeName,
            az,
            isReadOnlyCluster,
            taskParams().useNewHelmNamingStyle);
    if (config != null) {
      params.config = config;
      // This assumes that the config is az config.
      // params.namespace remains null if config is not passed.
      params.namespace =
          KubernetesUtil.getKubernetesNamespace(
              taskParams().nodePrefix,
              az,
              config,
              taskParams().useNewHelmNamingStyle,
              isReadOnlyCluster);
    }
    params.universeUUID = taskParams().getUniverseUUID();
    params.podName = podName;
    KubernetesWaitForPod task = createTask(KubernetesWaitForPod.class);
    task.initialize(params);
    return task;
  }

  public void createKubernetesWaitForPodTask(
      String universeName,
      KubernetesWaitForPod.CommandType commandType,
      String podName,
      String az,
      Map<String, String> config,
      boolean isReadOnlyCluster) {
    SubTaskGroup subTaskGroup = createSubTaskGroup(commandType.getSubTaskGroupName());
    subTaskGroup.addSubTask(
        getKubernetesWaitForPodTask(
            universeName, commandType, podName, az, config, isReadOnlyCluster));
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    subTaskGroup.setSubTaskGroupType(UserTaskDetails.SubTaskGroupType.KubernetesWaitForPod);
  }

  /** Waits for the release's StatefulSets to be ready and its LoadBalancers addressed. */
  private KubernetesCheckNumPod createKubernetesReadyReleaseTask(
      String universeName,
      String az,
      Map<String, String> config,
      int numMasters,
      int numTservers,
      boolean isReadOnlyCluster) {
    KubernetesCheckNumPod.Params params =
        getKubernetesCheckPodNumParams(
            universeName,
            KubernetesCheckNumPod.CommandType.WAIT_FOR_READY_RELEASE,
            az,
            config,
            numMasters + numTservers,
            isReadOnlyCluster);
    params.masterNum = numMasters;
    params.tserverNum = numTservers;
    params.newNamingStyle = taskParams().useNewHelmNamingStyle;
    KubernetesCheckNumPod task = createTask(KubernetesCheckNumPod.class);
    task.initialize(params);
    return task;
  }

  public KubernetesCheckNumPod createKubernetesCheckPodNumTask(
      String universeName,
      KubernetesCheckNumPod.CommandType commandType,
      String az,
      Map<String, String> config,
      int numPods,
      boolean isReadOnlyCluster) {
    KubernetesCheckNumPod task = createTask(KubernetesCheckNumPod.class);
    task.initialize(
        getKubernetesCheckPodNumParams(
            universeName, commandType, az, config, numPods, isReadOnlyCluster));
    return task;
  }

  private KubernetesCheckNumPod.Params getKubernetesCheckPodNumParams(
      String universeName,
      KubernetesCheckNumPod.CommandType commandType,
      String az,
      Map<String, String> config,
      int numPods,
      boolean isReadOnlyCluster) {
    KubernetesCheckNumPod.Params params = new KubernetesCheckNumPod.Params();
    Cluster primaryCluster = taskParams().getPrimaryCluster();
    if (primaryCluster == null) {
      primaryCluster =
          Universe.getOrBadRequest(taskParams().getUniverseUUID())
              .getUniverseDetails()
              .getPrimaryCluster();
    }
    params.providerUUID = Util.getSingleProviderUUID(primaryCluster);
    params.commandType = commandType;
    params.helmReleaseName =
        KubernetesUtil.getHelmReleaseName(
            taskParams().nodePrefix,
            universeName,
            az,
            isReadOnlyCluster,
            taskParams().useNewHelmNamingStyle);

    if (config != null) {
      params.config = config;
      // This assumes that the config is az config.
      // params.namespace remains null if config is not passed.
      params.namespace =
          KubernetesUtil.getKubernetesNamespace(
              taskParams().nodePrefix,
              az,
              config,
              taskParams().useNewHelmNamingStyle,
              isReadOnlyCluster);
    }
    params.universeUUID = taskParams().getUniverseUUID();
    params.podNum = numPods;
    return params;
  }

  protected void createPostUpgradeChecks(
      ServerType serverType, Collection<NodeDetails> nodeDetailsCollection) {
    if (isFollowerLagCheckEnabled()) {
      nodeDetailsCollection.stream()
          .forEach(
              nD ->
                  createCheckFollowerLagTask(nD, serverType)
                      .setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse));
    }
  }

  protected SubTaskGroup addHandleKubernetesNamespacedServices(
      boolean readReplicaDelete,
      @Nullable UniverseDefinitionTaskParams universeParams,
      UUID universeUUID,
      boolean handleOwnershipChanges) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("HandleKubernetesNamespacedServices");
    HandleKubernetesNamespacedServices.Params params =
        new HandleKubernetesNamespacedServices.Params();
    params.setUniverseUUID(universeUUID);
    params.universeParams = universeParams;
    params.handleOwnershipChanges = handleOwnershipChanges;
    params.deleteReadReplica = readReplicaDelete;
    HandleKubernetesNamespacedServices task = createTask(HandleKubernetesNamespacedServices.class);
    task.initialize(params);
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  protected void createValidateDiskSizeOnEdit(Universe universe) {
    int targetDiskUsagePercentage =
        confGetter.getConfForScope(universe, UniverseConfKeys.targetNodeDiskUsagePercentage);
    if (targetDiskUsagePercentage <= 0) {
      log.info(
          "Downsize disk size validation is disabled (usageMultiplierPercentage = {})",
          targetDiskUsagePercentage);
      return;
    }

    UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
    for (Cluster newCluster : taskParams().clusters) {
      boolean isReadOnlyCluster = newCluster.clusterType == ClusterType.ASYNC;

      Cluster currCluster = universe.getCluster(newCluster.uuid);
      UserIntent newIntent = newCluster.userIntent;
      PlacementInfo newPI = newCluster.placementInfo, curPI = currCluster.placementInfo;
      Provider provider = Util.getSingleProvider(newCluster);
      boolean isMultiAZ = PlacementInfoUtil.isMultiAZ(provider);

      KubernetesPlacement newPlacement = new KubernetesPlacement(newPI, isReadOnlyCluster),
          curPlacement = new KubernetesPlacement(curPI, isReadOnlyCluster);

      boolean masterChanged = true;
      boolean tserverChanged = true;

      Set<NodeDetails> tserversToDelete =
          getPodsToRemove(
                  newPlacement,
                  curPlacement,
                  ServerType.TSERVER,
                  universe,
                  isMultiAZ,
                  isReadOnlyCluster)
              .values()
              .stream()
              .flatMap(nDSet -> nDSet.stream())
              .collect(Collectors.toSet());

      Set<NodeDetails> mastersToDelete =
          getPodsToRemove(
                  newPlacement,
                  curPlacement,
                  ServerType.MASTER,
                  universe,
                  isMultiAZ,
                  isReadOnlyCluster)
              .values()
              .stream()
              .flatMap(nDSet -> nDSet.stream())
              .collect(Collectors.toSet());

      if (CollectionUtils.isEmpty(tserversToDelete) && CollectionUtils.isEmpty(mastersToDelete)) {
        log.debug("No pods to be removed");
      }

      boolean masterVolumeChanged = false, tserverVolumeChanged = false;
      for (Entry<UUID, Map<String, String>> entry : newPlacement.configs.entrySet()) {
        DeviceInfo taskDeviceInfo =
            newCluster.userIntent.evaluateDeviceInfoForAz(entry.getKey(), ServerType.TSERVER);
        DeviceInfo existingDeviceInfo =
            currCluster.userIntent.evaluateDeviceInfoForAz(entry.getKey(), ServerType.TSERVER);
        if (taskDeviceInfo != null
            && existingDeviceInfo != null
            && !(Objects.equals(taskDeviceInfo.numVolumes, existingDeviceInfo.numVolumes)
                && Objects.equals(taskDeviceInfo.volumeSize, existingDeviceInfo.volumeSize))) {
          log.debug("Volume config changed for AZ {} for tserver", entry.getKey());
          tserverVolumeChanged = true;
        }
        DeviceInfo taskMasterDeviceInfo =
            newCluster.userIntent.evaluateDeviceInfoForAz(entry.getKey(), ServerType.MASTER);
        DeviceInfo existingMasterDeviceInfo =
            currCluster.userIntent.evaluateDeviceInfoForAz(entry.getKey(), ServerType.MASTER);
        if (taskMasterDeviceInfo != null
            && existingMasterDeviceInfo != null
            && !(Objects.equals(
                    taskMasterDeviceInfo.numVolumes, existingMasterDeviceInfo.numVolumes)
                && Objects.equals(
                    taskMasterDeviceInfo.volumeSize, existingMasterDeviceInfo.volumeSize))) {
          log.debug("Volume config changed for AZ {} for master", entry.getKey());
          masterVolumeChanged = true;
        }
      }
      masterChanged = masterVolumeChanged || CollectionUtils.isNotEmpty(mastersToDelete);
      tserverChanged = tserverVolumeChanged || CollectionUtils.isNotEmpty(tserversToDelete);

      if (!masterChanged && !tserverChanged) {
        return;
      }

      // Gather all namespaces
      Set<String> namespaces = new HashSet<>();
      for (Entry<UUID, Map<String, String>> entry : newPlacement.configs.entrySet()) {
        UUID azUUID = entry.getKey();
        String azCode = isMultiAZ ? AvailabilityZone.get(azUUID).getCode() : null;
        Map<String, String> config = entry.getValue();
        String namespace =
            KubernetesUtil.getKubernetesNamespace(
                universeDetails.nodePrefix,
                azCode,
                config,
                universeDetails.useNewHelmNamingStyle,
                isReadOnlyCluster);
        namespaces.add(namespace);
      }

      SubTaskGroup validateSubTaskGroup =
          createSubTaskGroup(
              ValidateNodeDiskSize.class.getSimpleName(), SubTaskGroupType.ValidateConfigurations);
      ValidateNodeDiskSize.Params params =
          Json.fromJson(Json.toJson(taskParams()), ValidateNodeDiskSize.Params.class);
      params.clusterUuid = newCluster.uuid;
      params.namespaces = namespaces;
      params.tserversChanged = tserverChanged;
      params.mastersChanged = masterChanged;
      params.targetDiskUsagePercentage = targetDiskUsagePercentage;
      ValidateNodeDiskSize task = createTask(ValidateNodeDiskSize.class);
      task.initialize(params);
      validateSubTaskGroup.addSubTask(task);
      getRunnableTask().addSubTaskGroup(validateSubTaskGroup);
    }
  }

  protected void validateStorageClassesOnEdit() {
    for (Cluster newCluster : taskParams().clusters) {
      PlacementInfo newPI = newCluster.placementInfo;
      boolean isReadOnlyCluster = newCluster.clusterType == ClusterType.ASYNC;
      KubernetesPlacement newPlacement = new KubernetesPlacement(newPI, isReadOnlyCluster);

      for (Entry<UUID, Map<String, String>> entry : newPlacement.configs.entrySet()) {
        UUID azUUID = entry.getKey();
        Map<String, String> azConfig = entry.getValue();

        for (ServerType serverType : new ServerType[] {ServerType.TSERVER, ServerType.MASTER}) {
          DeviceInfo deviceInfo = newCluster.userIntent.evaluateDeviceInfoForAz(azUUID, serverType);
          if (deviceInfo == null || StringUtils.isBlank(deviceInfo.storageClass)) {
            continue;
          }
          String storageClassName = deviceInfo.storageClass;
          try {
            kubernetesManagerFactory.getManager().getStorageClass(azConfig, storageClassName);
          } catch (RuntimeException e) {
            String serverLabel = serverType.name().toLowerCase();
            throw new RuntimeException(
                String.format(
                    "Storage class '%s' for %s in AZ %s does not exist: %s",
                    storageClassName, serverLabel, azUUID, e.getMessage()),
                e);
          }
        }
      }
    }
  }

  protected Map<UUID, Map<ServerType, String>> getPerAZGflagsChecksumMap(
      String universeName, Cluster cluster) {
    Map<UUID, Map<ServerType, String>> perAZServerTypeGflagsChecksumMap = new HashMap<>();
    UserIntent userIntent = cluster.userIntent;
    PlacementInfo pI = cluster.placementInfo;
    boolean isReadOnlyCluster = cluster.clusterType == ClusterType.ASYNC;
    KubernetesPlacement newPlacement = new KubernetesPlacement(pI, isReadOnlyCluster);
    Provider provider = Util.getSingleProvider(cluster);
    boolean isMultiAZ = PlacementInfoUtil.isMultiAZ(provider);
    boolean newNamingStyle = taskParams().useNewHelmNamingStyle;
    for (Entry<UUID, Map<String, String>> entry : newPlacement.configs.entrySet()) {
      UUID azUUID = entry.getKey();
      String azName =
          PlacementInfoUtil.isMultiAZ(provider)
              ? AvailabilityZone.getOrBadRequest(azUUID).getCode()
              : null;

      Map<String, String> azConfig = entry.getValue();
      String namespace =
          KubernetesUtil.getKubernetesNamespace(
              isMultiAZ,
              taskParams().nodePrefix,
              azName,
              azConfig,
              newNamingStyle,
              isReadOnlyCluster);

      String helmReleaseName =
          KubernetesUtil.getHelmReleaseName(
              isMultiAZ,
              taskParams().nodePrefix,
              universeName,
              azName,
              isReadOnlyCluster,
              newNamingStyle);
      Map<ServerType, String> previousGflagsChecksum =
          kubernetesManagerFactory
              .getManager()
              .getServerTypeGflagsChecksumMap(namespace, helmReleaseName, azConfig, newNamingStyle);
      perAZServerTypeGflagsChecksumMap.put(azUUID, previousGflagsChecksum);
    }
    return perAZServerTypeGflagsChecksumMap;
  }

  protected String getCertChecksum(Universe universe) {
    String certChecksum = null;
    if (universe.getUniverseDetails().getPrimaryCluster().getCertChecksum() != null) {
      return universe.getUniverseDetails().getPrimaryCluster().getCertChecksum();
    }
    // If cert checksum is not available in universe details, retrieve it from Kubernetes
    UserIntent userIntent = universe.getUniverseDetails().getPrimaryCluster().userIntent;
    PlacementInfo pI = universe.getUniverseDetails().getPrimaryCluster().placementInfo;
    boolean isReadOnlyCluster =
        universe.getUniverseDetails().getPrimaryCluster().clusterType == ClusterType.ASYNC;
    KubernetesPlacement placement = new KubernetesPlacement(pI, isReadOnlyCluster);
    Provider provider = Util.getSingleProvider(universe.getUniverseDetails().getPrimaryCluster());
    boolean isMultiAZ = PlacementInfoUtil.isMultiAZ(provider);
    boolean newNamingStyle = universe.getUniverseDetails().useNewHelmNamingStyle;

    // Get the first AZ config to retrieve cert checksum
    Entry<UUID, Map<String, String>> firstEntry = placement.configs.entrySet().iterator().next();
    if (firstEntry != null) {
      UUID azUUID = firstEntry.getKey();
      String azName = isMultiAZ ? AvailabilityZone.getOrBadRequest(azUUID).getCode() : null;
      Map<String, String> azConfig = firstEntry.getValue();

      String namespace =
          KubernetesUtil.getKubernetesNamespace(
              isMultiAZ,
              universe.getUniverseDetails().nodePrefix,
              azName,
              azConfig,
              newNamingStyle,
              isReadOnlyCluster);

      String helmReleaseName =
          KubernetesUtil.getHelmReleaseName(
              isMultiAZ,
              universe.getUniverseDetails().nodePrefix,
              universe.getName(),
              azName,
              isReadOnlyCluster,
              newNamingStyle);

      certChecksum =
          kubernetesManagerFactory
              .getManager()
              .getCertChecksum(namespace, helmReleaseName, azConfig);
    }
    return certChecksum;
  }
}
