// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks.upgrade;

import static play.mvc.Http.Status.BAD_REQUEST;
import static play.mvc.Http.Status.INTERNAL_SERVER_ERROR;

import com.fasterxml.jackson.annotation.JsonProperty;
import com.google.common.collect.ImmutableMap;
import com.google.common.collect.ImmutableSet;
import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.commissioner.ITask.Abortable;
import com.yugabyte.yw.commissioner.ITask.Retryable;
import com.yugabyte.yw.commissioner.TaskExecutor.SubTaskGroup;
import com.yugabyte.yw.commissioner.UpgradeTaskBase;
import com.yugabyte.yw.commissioner.UserTaskDetails.SubTaskGroupType;
import com.yugabyte.yw.commissioner.tasks.UpdateOOMServiceState;
import com.yugabyte.yw.commissioner.tasks.subtasks.CreateRootVolumes;
import com.yugabyte.yw.commissioner.tasks.subtasks.RemoveLaunchSshKey;
import com.yugabyte.yw.commissioner.tasks.subtasks.ReplaceRootVolume;
import com.yugabyte.yw.commissioner.tasks.subtasks.RunNodeCommand;
import com.yugabyte.yw.commissioner.tasks.subtasks.check.CheckOCIImageEligibility;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.ShellProcessContext;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.XClusterUniverseService;
import com.yugabyte.yw.common.config.ProviderConfKeys;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.common.utils.CapacityReservationUtil;
import com.yugabyte.yw.common.utils.Pair;
import com.yugabyte.yw.forms.AdditionalServicesStateData;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.forms.VMImageUpgradeParams;
import com.yugabyte.yw.forms.VMImageUpgradeParams.VmUpgradeTaskType;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.HookScope.TriggerType;
import com.yugabyte.yw.models.ImageBundle;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.CommonUtils;
import com.yugabyte.yw.models.helpers.DeviceInfo;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.NodeDetails.NodeState;
import com.yugabyte.yw.models.helpers.NodeStatus;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collection;
import java.util.Collections;
import java.util.HashMap;
import java.util.HashSet;
import java.util.LinkedHashMap;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Map;
import java.util.Optional;
import java.util.Set;
import java.util.UUID;
import java.util.concurrent.ConcurrentHashMap;
import java.util.function.Function;
import java.util.stream.Collectors;
import javax.inject.Inject;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.lang3.StringUtils;
import play.libs.Json;

@Slf4j
@Retryable
@Abortable
public class VMImageUpgrade extends UpgradeTaskBase {

  // AZ to node name to volume ID. The name to volume ID assignment makes sure that it is
  // deterministic on retry after a partial failure.
  private final Map<UUID, Map<String, String>> replacementRootVolumes = new ConcurrentHashMap<>();
  private final Map<UUID, String> replacementRootDevices = new ConcurrentHashMap<>();
  // Node UUID -> (mount path -> disk UUID), from the mapping saved on the node or from
  // CaptureFstab. Shared with YNPProvisioning params so CaptureFstab can populate it before
  // provisioning runs in the same task execution.
  private final Map<UUID, Map<String, String>> deviceMappingByNode = new ConcurrentHashMap<>();

  // States a node goes through in this upgrade before it is set Live.
  private static final Set<NodeState> UNFINISHED_NODE_STATES =
      ImmutableSet.of(NodeState.VMImageUpgrade, NodeState.ServerSetup, NodeState.SoftwareInstalled);

  private final XClusterUniverseService xClusterUniverseService;

  private volatile RuntimeInfo runtimeInfo;

  private volatile boolean enableEarlyoom;
  private volatile UpdateOOMServiceState.EarlyoomEnablementState enablementState;

  @Inject
  protected VMImageUpgrade(
      BaseTaskDependencies baseTaskDependencies, XClusterUniverseService xClusterUniverseService) {
    super(baseTaskDependencies);
    this.xClusterUniverseService = xClusterUniverseService;
  }

  /** Task runtime progress info. */
  public static class RuntimeInfo {
    @JsonProperty("volumesCreated")
    boolean volumesCreated;

    @JsonProperty("replacementRootVolumes")
    // AZ to node name to volume ID.
    Map<UUID, Map<String, String>> replacementRootVolumes = new ConcurrentHashMap<>();

    @JsonProperty("replacementRootDevices")
    Map<UUID, String> replacementRootDevices = new ConcurrentHashMap<>();

    @JsonProperty("volumeReplacedNodes")
    Set<UUID> volumeReplacedNodes = ConcurrentHashMap.newKeySet();

    @JsonProperty("replacementCompletedNodes")
    Set<UUID> replacementCompletedNodes = ConcurrentHashMap.newKeySet();

    // Node UUID -> (mount path -> disk UUID), where older YBA versions kept the fstab mapping. Read
    // but never written: a retry inherits it, so a retry of such a task can still remount the data
    // disks of a node already on its new root volume. The retry saves it on the node for reruns.
    @JsonProperty("deviceMappingByNode")
    Map<UUID, Map<String, String>> legacyDeviceMappingByNode = new ConcurrentHashMap<>();
  }

  @Override
  protected VMImageUpgradeParams taskParams() {
    return (VMImageUpgradeParams) taskParams;
  }

  @Override
  public SubTaskGroupType getTaskSubGroupType() {
    return SubTaskGroupType.OSPatching;
  }

  @Override
  public NodeState getNodeState() {
    return NodeState.VMImageUpgrade;
  }

  /**
   * An earlier attempt that left the node in this state may have deleted its node agent record,
   * which ReplaceRootVolume does before the swap, so the stop can fail. Any later run that finds
   * the node in this state, a new submission included, is a first try, so the base doesn't tolerate
   * that. The instance is stopped for the swap anyway, and the node gets a new root volume and
   * agent.
   */
  @Override
  protected boolean isIgnoreStopError(UpgradeContext upgradeContext, NodeDetails nodeDetails) {
    return super.isIgnoreStopError(upgradeContext, nodeDetails)
        || nodeDetails.state == NodeState.VMImageUpgrade;
  }

  @Override
  public void validateParams(boolean isFirstTry) {
    super.validateParams(isFirstTry);
    taskParams().verifyParams(getUniverse(), isFirstTry);
  }

  /**
   * Once a rerun succeeds, the failed upgrade can no longer be retried, so the rerun must cover
   * every cluster and provider of the failed one, which may have left their nodes on mixed images.
   * The image bundles themselves may differ.
   */
  @Override
  protected boolean checkSafeToRunOnRestriction(
      Universe universe, TaskInfo previousTaskInfo, AllowedTasks allowedTasks) {
    if (!allowedTasks.isRerun()) {
      return true;
    }
    VMImageUpgradeParams prevTaskParams =
        Json.fromJson(previousTaskInfo.getTaskParams(), VMImageUpgradeParams.class);
    // A rerun may use the deprecated machineImages only if the failed upgrade did: they record no
    // bundle, which would leave the recorded one wrong for nodes the failed upgrade re-imaged.
    boolean allowMachineImages = usesMachineImages(prevTaskParams);
    Set<Pair<UUID, UUID>> missing =
        getClusterProviderPairs(
            universe, prevTaskParams, allowMachineImages, true /* allProvidersIfUnknown */);
    missing.removeAll(
        getClusterProviderPairs(
            universe, taskParams(), allowMachineImages, false /* allProvidersIfUnknown */));
    if (!missing.isEmpty()) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          "VM image upgrade rerun must have imageBundles for all clusters and providers of the"
              + " previously failed VM image upgrade. Missing: "
              + missing.stream()
                  .map(p -> "cluster " + p.getFirst() + " provider " + p.getSecond())
                  .collect(Collectors.joining(", ")));
    }
    return true;
  }

  private static boolean usesMachineImages(VMImageUpgradeParams params) {
    return (params.imageBundles == null || params.imageBundles.isEmpty())
        && params.machineImages != null
        && !params.machineImages.isEmpty();
  }

  /**
   * Cluster UUID and provider UUID pairs that the params upgrade. machineImages, if counted, covers
   * every provider of the clusters in params. An entry whose provider is unknown, because it has no
   * provider UUID and its bundle was deleted, counts as all the cluster's providers if
   * allProvidersIfUnknown is set, and as none otherwise.
   */
  private static Set<Pair<UUID, UUID>> getClusterProviderPairs(
      Universe universe,
      VMImageUpgradeParams params,
      boolean countMachineImages,
      boolean allProvidersIfUnknown) {
    Set<Pair<UUID, UUID>> result = new LinkedHashSet<>();
    // The task leaves alone the clusters that are not in params.
    Set<UUID> clusterUuids = params.clusters.stream().map(c -> c.uuid).collect(Collectors.toSet());
    if (countMachineImages && usesMachineImages(params)) {
      for (UUID clusterUuid : clusterUuids) {
        Cluster cluster = universe.getCluster(clusterUuid);
        if (cluster != null) {
          cluster
              .userIntent
              .getAllProviderUUIDs()
              .forEach(providerUuid -> result.add(new Pair<>(clusterUuid, providerUuid)));
        }
      }
      return result;
    }
    if (params.imageBundles == null) {
      return result;
    }
    for (VMImageUpgradeParams.ImageBundleUpgradeInfo info : params.imageBundles) {
      Cluster cluster = universe.getCluster(info.getClusterUuid());
      if (cluster == null || !clusterUuids.contains(cluster.uuid)) {
        continue;
      }
      if (!cluster.userIntent.isMulticloudSupport()) {
        // findForNode ignores the provider for these.
        cluster
            .userIntent
            .getAllProviderUUIDs()
            .forEach(providerUuid -> result.add(new Pair<>(cluster.uuid, providerUuid)));
        continue;
      }
      UUID providerUuid = info.getProviderUuid();
      if (providerUuid == null) {
        ImageBundle bundle = ImageBundle.get(info.getImageBundleUuid());
        if (bundle == null) {
          log.warn(
              "Image bundle {} of cluster {} no longer exists, its provider is unknown",
              info.getImageBundleUuid(),
              cluster.uuid);
          if (allProvidersIfUnknown) {
            // Only public clouds: verifyParams refuses entries for other providers, so the failed
            // upgrade had none, and a rerun couldn't cover them.
            cluster.userIntent.getAllProviderUUIDs().stream()
                .filter(uuid -> cluster.userIntent.getProviderType(uuid).isPublicCloud())
                .forEach(uuid -> result.add(new Pair<>(cluster.uuid, uuid)));
          }
          continue;
        }
        providerUuid = bundle.getProvider().getUuid();
      }
      result.add(new Pair<>(cluster.uuid, providerUuid));
    }
    return result;
  }

  @Override
  protected void createPrecheckTasks(Universe universe) {
    super.createPrecheckTasks(universe);
    Set<NodeDetails> nodeSet = fetchNodesForCluster();
    String newVersion = taskParams().ybSoftwareVersion;
    if (taskParams().isSoftwareUpdateViaVm) {
      createCheckUpgradeTask(newVersion);
      if (confGetter.getConfForScope(getUniverse(), UniverseConfKeys.promoteAutoFlag)
          && CommonUtils.isAutoFlagSupported(newVersion)) {
        createCheckSoftwareVersionTask(nodeSet, newVersion)
            .setSubTaskGroupType(getTaskSubGroupType());
      }
    }
    addBasicPrecheckTasks();
    createCheckOCIImageEligibilityTask(universe);
    runtimeInfo = getRuntimeInfo(RuntimeInfo.class);
    Customer customer = Customer.get(universe.getCustomerId());

    enablementState =
        UpdateOOMServiceState.getEarlyoomEnablementState(
            confGetter, universe.getUniverseDetails(), customer);
    log.debug("Earlyoom enablement state {}", enablementState);

    AdditionalServicesStateData servicesStateData =
        universe.getUniverseDetails().additionalServicesStateData;
    enableEarlyoom =
        enablementState.isInstallationPossible()
            && (servicesStateData == null
                || (!servicesStateData.isEarlyoomEnabled()
                    && !servicesStateData.isEarlyoomDisabledByUser()))
            && enablementState.isEnableOnUpgrade();

    if (enableEarlyoom) {
      Set<String> nodesWithoutNA =
          universe.getUniverseDetails().nodeDetailsSet.stream()
              .map(n -> new Pair<>(n, nodeUniverseManager.maybeUpgradeAndGetNodeAgent(universe, n)))
              .filter(p -> p.getSecond().isEmpty())
              .map(p -> p.getFirst().nodeName)
              .collect(Collectors.toSet());
      if (!nodesWithoutNA.isEmpty()) {
        log.warn("Cannot install earlyoom: found nodes without node agent: {}", nodesWithoutNA);
        enableEarlyoom = false;
      }
    }
  }

  private void createCheckOCIImageEligibilityTask(Universe universe) {
    Set<NodeDetails> ociNodes =
        toOrderedSet(getNodesToBeRestarted().asPair()).stream()
            .filter(n -> isOciNode(universe, n))
            .collect(Collectors.toCollection(LinkedHashSet::new));
    Map<String, ImageSettings> imageSettingsMap = getImageSettingsForNodes(ociNodes);
    Set<CheckOCIImageEligibility.BundleImage> targetImages = new LinkedHashSet<>();
    Set<CheckOCIImageEligibility.BundleImage> currentImages = new LinkedHashSet<>();
    for (NodeDetails node : ociNodes) {
      ImageSettings imageSettings = imageSettingsMap.get(node.nodeName);
      if (imageSettings == null) {
        continue;
      }
      targetImages.add(
          new CheckOCIImageEligibility.BundleImage(
              imageSettings.imageBundleUUID, node.cloudInfo.region));
      UniverseDefinitionTaskParams.Cluster cluster = universe.getCluster(node.placementUuid);
      UUID currentBundleUuid =
          cluster.userIntent.getImageBundleUUIDForProvider(cluster.getProviderUUIDForNode(node));
      if (currentBundleUuid != null) {
        currentImages.add(
            new CheckOCIImageEligibility.BundleImage(currentBundleUuid, node.cloudInfo.region));
      }
    }
    if (targetImages.isEmpty()) {
      return;
    }
    doInPrecheckSubTaskGroup(
        "CheckOCIImageEligibility",
        subTaskGroup -> {
          CheckOCIImageEligibility.Params params = new CheckOCIImageEligibility.Params();
          params.setUniverseUUID(taskParams().getUniverseUUID());
          params.targetImages = new ArrayList<>(targetImages);
          params.currentImages = new ArrayList<>(currentImages);
          CheckOCIImageEligibility task = createTask(CheckOCIImageEligibility.class);
          task.initialize(params);
          subTaskGroup.addSubTask(task);
        });
  }

  private static boolean isOciNode(Universe universe, NodeDetails node) {
    return universe.getCluster(node.placementUuid).getProviderCloudType(node) == CloudType.oci;
  }

  @Override
  protected MastersAndTservers calculateNodesToBeRestarted() {
    return fetchNodesForClustersInParams();
  }

  @Override
  public void run() {
    runUpgrade(
        () -> {
          MastersAndTservers allNodes = getNodesToBeRestarted();
          LinkedHashSet<NodeDetails> allNodesSet = toOrderedSet(allNodes.asPair());
          Map<String, ImageSettings> imageSettingsMap = getImageSettingsForNodes(allNodesSet);
          LinkedHashSet<NodeDetails> nodeSet =
              allNodesSet.stream()
                  .filter(n -> imageSettingsMap.containsKey(n.nodeName))
                  .filter(n -> !runtimeInfo.replacementCompletedNodes.contains(n.getNodeUuid()))
                  .collect(Collectors.toCollection(LinkedHashSet::new));

          Universe universe = getUniverse();

          boolean deleteCapacityReservation =
              createCapacityReservationsIfNeeded(
                  nodeSet,
                  CapacityReservationUtil.OperationType.OS_UPGRADE,
                  node ->
                      imageSettingsMap.containsKey(node.nodeName)
                          && !runtimeInfo.replacementCompletedNodes.contains(node.getNodeUuid()));

          String newVersion = taskParams().ybSoftwareVersion;
          restoreRuntimeInfoAndPrepareVolumes(nodeSet, imageSettingsMap);

          boolean reconfigureMaster =
              universe.getUniverseDetails().getPrimaryCluster().userIntent.replicationFactor > 1;

          UpgradeContext context =
              UpgradeContext.builder()
                  .runBeforeStopping(false)
                  .processInactiveMaster(false)
                  // Since the update is supposed to be quite long-running.
                  .reconfigureMaster(reconfigureMaster)
                  .nodesAreStopped(true)
                  .preAction(
                      node -> {
                        if (reuseSavedDeviceMapping(universe, node)) {
                          return;
                        }
                        if (isMidUpgrade(universe, node)
                            && runtimeInfo.volumeReplacedNodes.contains(node.getNodeUuid())) {
                          // Already on its new root volume, whose fstab no longer has the data
                          // disks, as when an older YBA that didn't capture fstab swapped it.
                          log.info(
                              "Node {} is on its new root volume with no usable fstab mapping,"
                                  + " provisioning will find its data disks",
                              node.nodeName);
                          return;
                        }
                        // Capture /etc/fstab before the root volume is replaced (old root is
                        // detached after).
                        createCaptureFstabTask(universe, node)
                            .setSubTaskGroupType(getTaskSubGroupType());
                      })
                  .postAction(
                      node -> {
                        createUpdateUniverseFieldsTask(
                                u -> {
                                  NodeDetails nodeDetails = u.getNode(node.nodeName);
                                  if (nodeDetails != null) {
                                    nodeDetails.machineImage = node.machineImage;
                                    nodeDetails.sshUserOverride = node.sshUserOverride;
                                    nodeDetails.sshPortOverride = node.sshPortOverride;
                                    nodeDetails.ybPrebuiltAmi = node.ybPrebuiltAmi;
                                    nodeDetails.pathToUUIDMapping = null;
                                    if (!taskParams().isSoftwareUpdateViaVm) {
                                      u.updateConfig(
                                          ImmutableMap.of(
                                              Universe.USE_CUSTOM_IMAGE,
                                              Boolean.toString(
                                                  u.getUniverseDetails().nodeDetailsSet.stream()
                                                      .allMatch(n -> n.ybPrebuiltAmi))));
                                    }
                                  }
                                })
                            .setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse)
                            .setAfterGroupRunListener(
                                g ->
                                    updateRuntimeInfo(
                                        RuntimeInfo.class,
                                        info ->
                                            info.replacementCompletedNodes.add(
                                                node.getNodeUuid())));
                      })
                  .build();

          createRollingNodesUpgradeTaskFlow(
              (nodes, processTypes) ->
                  createVMImageUpgradeTasks(imageSettingsMap, nodes, processTypes),
              nodeSet,
              context,
              taskParams().isYbcInstalled());
          // A new root volume has none of the node's federation setup. Every node of the upgrade
          // is passed, so nodes an earlier attempt re-imaged are covered on a retry; a node that
          // still has it is left as is.
          if (isUniverseFederationConfigured()) {
            for (Cluster cluster : universe.getUniverseDetails().clusters) {
              createConfigureCloudFederationTasks(
                  cluster.userIntent,
                  allNodesSet.stream()
                      .filter(n -> cluster.uuid.equals(n.placementUuid))
                      .collect(Collectors.toList()),
                  true);
            }
          }
          // Having re-provisioned every node, the upgrade may decide the universe's node_exporter
          // scheme.
          Set<String> upgraded =
              allNodesSet.stream().map(n -> n.nodeName).collect(Collectors.toSet());
          if (universe.getNodes().stream().allMatch(n -> upgraded.contains(n.nodeName))) {
            createUpdateNodeExporterTlsTask(universe);
          }

          createPersistCpuCgroupConfiguredTask(universe);

          // Every node in the clusters in params that has an entry in imageBundles is on its target
          // image by now, including those an earlier attempt or a skip left alone, so the user
          // intent takes the requested bundles as they are. A node with no entry (a multicloud
          // request can leave a provider out) keeps its old image, and nothing is recorded for it.
          // Only the entries findForNode picks are taken: they are the ones the nodes run and
          // verifyParams validated, while any other entry for the cluster (a duplicate for a
          // single-provider cluster) was neither.
          Set<UUID> clusterUuids =
              taskParams().clusters.stream().map(c -> c.uuid).collect(Collectors.toSet());
          List<VMImageUpgradeParams.ImageBundleUpgradeInfo> upgradedBundles =
              allNodesSet.stream()
                  .filter(n -> clusterUuids.contains(n.placementUuid))
                  .map(
                      n -> VMImageUpgradeParams.findForNode(taskParams().imageBundles, universe, n))
                  .flatMap(Optional::stream)
                  .distinct()
                  .collect(Collectors.toList());
          if (!upgradedBundles.isEmpty()) {
            createClusterUserIntentUpdateTask(upgradedBundles)
                .setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);
          }
          // Delete after all the disks are replaced.
          createDeleteRootVolumesTasks(universe, allNodesSet, null /* volume Ids */)
              .setSubTaskGroupType(getTaskSubGroupType());

          if (deleteCapacityReservation) {
            createDeleteCapacityReservationTask();
          }

          if (taskParams().isSoftwareUpdateViaVm) {
            // Promote Auto flags on compatible versions.
            if (confGetter.getConfForScope(getUniverse(), UniverseConfKeys.promoteAutoFlag)
                && CommonUtils.isAutoFlagSupported(newVersion)) {
              createPromoteAutoFlagsAndLockOtherUniversesForUniverseSet(
                  Collections.singleton(taskParams().getUniverseUUID()),
                  Collections.singleton(taskParams().getUniverseUUID()),
                  xClusterUniverseService,
                  new HashSet<>(),
                  getUniverse(),
                  newVersion);
            }

            // Update software version in the universe metadata.
            createUpdateSoftwareVersionTask(newVersion, true /*isSoftwareUpdateViaVm*/)
                .setSubTaskGroupType(getTaskSubGroupType());
          }

          if (enableEarlyoom) {
            AdditionalServicesStateData servicesStateData =
                universe.getUniverseDetails().additionalServicesStateData;
            if (servicesStateData == null) {
              servicesStateData = new AdditionalServicesStateData();
            }
            if (servicesStateData.getEarlyoomConfig() == null) {
              servicesStateData.setEarlyoomConfig(enablementState.getConfig());
            }
            servicesStateData.setEarlyoomEnabled(true);

            createConfigureOOMServiceSubtasks(servicesStateData, universe.getNodes());
            AdditionalServicesStateData finalServicesStateData = servicesStateData;
            createUpdateUniverseFieldsTask(
                u -> u.getUniverseDetails().additionalServicesStateData = finalServicesStateData);
          }

          createMarkUniverseForHealthScriptReUploadTask();
        });
  }

  private static class ImageSettings {
    final String machineImage;
    final String sshUserOverride;
    final Integer sshPortOverride;
    final UUID imageBundleUUID;

    private ImageSettings(
        String machineImage,
        String sshUserOverride,
        Integer sshPortOverride,
        UUID imageBundleUUID) {
      this.machineImage = machineImage;
      this.sshUserOverride = sshUserOverride;
      this.sshPortOverride = sshPortOverride;
      this.imageBundleUUID = imageBundleUUID;
    }
  }

  private void restoreRuntimeInfoAndPrepareVolumes(
      Collection<NodeDetails> nodes, Map<String, ImageSettings> imageSettingsMap) {
    if (runtimeInfo.volumesCreated) {
      replacementRootDevices.putAll(runtimeInfo.replacementRootDevices);
      replacementRootVolumes.putAll(runtimeInfo.replacementRootVolumes);
    } else {
      // OCI creates the new boot volume from the image during ReplaceRootVolume.
      Universe universe = getUniverse();
      List<NodeDetails> nodesNeedingVolumes =
          nodes.stream().filter(n -> !isOciNode(universe, n)).collect(Collectors.toList());
      if (nodesNeedingVolumes.isEmpty()) {
        return;
      }
      createRootVolumeCreationTasks(nodesNeedingVolumes, imageSettingsMap)
          .setSubTaskGroupType(getTaskSubGroupType())
          .setAfterGroupRunListener(
              g ->
                  updateRuntimeInfo(
                      RuntimeInfo.class,
                      info -> {
                        info.replacementRootDevices = replacementRootDevices;
                        info.replacementRootVolumes = replacementRootVolumes;
                        info.volumesCreated = true;
                      }));
    }
  }

  private Map<String, ImageSettings> getImageSettingsForNodes(Set<NodeDetails> nodes) {
    Universe universe = getUniverse();
    Map<String, ImageSettings> result = new LinkedHashMap<>();
    UUID imageBundleUUID;
    for (NodeDetails node : nodes) {
      UUID region = taskParams().nodeToRegion.get(node.nodeUuid);
      String machineImage = "";
      String sshUserOverride = "";
      Integer sshPortOverride = null;
      imageBundleUUID = null;
      if (taskParams().imageBundles != null && taskParams().imageBundles.size() > 0) {
        Optional<VMImageUpgradeParams.ImageBundleUpgradeInfo> imageBundleUpgradeInfo =
            VMImageUpgradeParams.findForNode(taskParams().imageBundles, universe, node);
        if (!imageBundleUpgradeInfo.isPresent()) {
          continue;
        }
        imageBundleUUID = imageBundleUpgradeInfo.get().getImageBundleUuid();
        ImageBundle.NodeProperties toOverwriteNodeProperties =
            imageBundleUtil.getNodePropertiesOrFail(
                imageBundleUUID, node.cloudInfo.region, node.cloudInfo.cloud);
        machineImage = toOverwriteNodeProperties.getMachineImage();
        sshUserOverride = toOverwriteNodeProperties.getSshUser();
        sshPortOverride = toOverwriteNodeProperties.getSshPort();
      } else {
        // Backward compatiblity.
        machineImage = taskParams().machineImages.get(region);
        sshUserOverride = taskParams().sshUserOverrideMap.get(region);
      }
      log.info(
          "Upgrading node {} to use vm image {}, having ssh user {} & port {}",
          node.nodeName,
          machineImage,
          sshUserOverride,
          sshPortOverride);

      if (!taskParams().forceVMImageUpgrade
          && !isLeftUnfinished(universe, node)
          && StringUtils.equals(machineImage, getCurrentMachineImage(node))) {
        log.info(
            "Skipping node {} as it's already running on {} and force flag is not set",
            node.nodeName,
            machineImage);
        continue;
      }
      result.put(
          node.nodeName,
          new ImageSettings(machineImage, sshUserOverride, sshPortOverride, imageBundleUUID));
    }
    return result;
  }

  private void createVMImageUpgradeTasks(
      Map<String, ImageSettings> imageSettingsMap,
      Collection<NodeDetails> nodes,
      Set<ServerType> processTypes) {
    if (nodes.isEmpty()) {
      return;
    }
    Universe universe = getUniverse();
    NodeDetails anyNode = nodes.iterator().next();
    Cluster cluster = universe.getCluster(anyNode.placementUuid);
    boolean isLocal = cluster.getProviderCloudType(anyNode) == CloudType.local;

    Cluster primaryCluster = universe.getUniverseDetails().getPrimaryCluster();
    Function<NodeDetails, Provider> providerGetter = Util.getProviderGetter(universe);

    Set<NodeDetails> nodesToReplaceRootVolume =
        nodes.stream()
            .filter(node -> !runtimeInfo.volumeReplacedNodes.contains(node.getNodeUuid()))
            .collect(Collectors.toSet());
    addParallelTasks(
            nodesToReplaceRootVolume,
            node -> {
              return createRootVolumeReplacementTask(
                  universe, node, imageSettingsMap.get(node.nodeName));
            },
            "ReplaceRootVolume",
            getTaskSubGroupType())
        .setAfterTaskRunHandler(
            (t, e) -> {
              String nodeName = t.getTaskParams().get("nodeName").textValue();
              NodeDetails node = Util.findByName(nodes, nodeName);
              if (node == null) {
                throw new IllegalStateException("Failed to find node by name " + nodeName);
              }
              if (e == null) {
                updateRuntimeInfo(
                    RuntimeInfo.class, info -> info.volumeReplacedNodes.add(node.getNodeUuid()));
              }
              return e;
            });

    // Updating image settings on nodes.
    for (NodeDetails node : nodes) {
      ImageSettings imageSettings = imageSettingsMap.get(node.nodeName);
      final String sshUserOverride = imageSettings.sshUserOverride;
      final Integer sshPortOverride = imageSettings.sshPortOverride;
      final String machineImage = imageSettings.machineImage;

      node.machineImage = machineImage;
      if (StringUtils.isNotBlank(sshUserOverride)) {
        node.sshUserOverride = sshUserOverride;
      }
      if (sshPortOverride != null) {
        node.sshPortOverride = sshPortOverride;
      }

      node.ybPrebuiltAmi =
          taskParams().vmUpgradeTaskType == VmUpgradeTaskType.VmUpgradeWithCustomImages;

      // Persist updated node SSH fields to DB before provisioning subtasks, as subtasks
      // like SetupYNP and YNPProvisioning reload the node from DB and need the target
      // image bundle's SSH port/user to connect to the node after root volume replacement.
      // Note: machineImage is intentionally NOT persisted here -- doing so would cause
      // getImageSettingsForNodes to skip this node on retry (image already matches target).
      createUpdateUniverseFieldsTask(
              u -> {
                NodeDetails nodeDetails = u.getNode(node.nodeName);
                if (nodeDetails != null) {
                  nodeDetails.sshUserOverride = node.sshUserOverride;
                  nodeDetails.sshPortOverride = node.sshPortOverride;
                  nodeDetails.ybPrebuiltAmi = node.ybPrebuiltAmi;
                }
              })
          .setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);
    }

    createHookProvisionTask(nodes, TriggerType.PreNodeProvision);
    if (!isLocal) {
      createSetupYNPTask(universe, nodes).setSubTaskGroupType(SubTaskGroupType.Provisioning);
      boolean isYbPrebuiltImage =
          !shouldInstallDbSoftware(
              universe, false /*ignoreUseCustomImageConfig*/, taskParams().vmUpgradeTaskType);
      createYNPProvisioningTask(
              universe,
              nodes,
              (n, p) -> {
                p.isYbPrebuiltImage = isYbPrebuiltImage;
                p.isDataPresent = true;
                p.pathToUUIDMapping =
                    deviceMappingByNode.computeIfAbsent(
                        n.getNodeUuid(), k -> new ConcurrentHashMap<>());
              })
          .setSubTaskGroupType(SubTaskGroupType.Provisioning);

      if (universe.getUniverseDetails().fipsEnabled) {
        // The root volume was replaced, so this is a fresh OS that provisioning has just put
        // into FIPS mode - which only takes effect on reboot.
        createRebootTasks(nodes, false /* isHardReboot */)
            .setSubTaskGroupType(SubTaskGroupType.Provisioning);
      }
    }
    createInstallNodeAgentTasks(universe, nodes).setSubTaskGroupType(SubTaskGroupType.Provisioning);
    createWaitForNodeAgentTasks(nodes).setSubTaskGroupType(SubTaskGroupType.Provisioning);
    createRemoveLaunchSshKeyTasks(universe, nodes, providerGetter);
    if (isLocal) {
      createSetupServerTasks(
              nodes,
              p -> {
                p.vmUpgradeTaskType = taskParams().vmUpgradeTaskType;
                p.rebootNodeAllowed = true;
              })
          .setSubTaskGroupType(SubTaskGroupType.InstallingSoftware);
    } else {
      createSetNodeStatusTasks(nodes, NodeStatus.builder().nodeState(NodeState.ServerSetup).build())
          .setSubTaskGroupType(SubTaskGroupType.Provisioning);
    }
    createHookProvisionTask(nodes, TriggerType.PostNodeProvision);
    createLocaleCheckTask(nodes).setSubTaskGroupType(SubTaskGroupType.Provisioning);
    createCheckGlibcTask(
            new ArrayList<>(universe.getNodes()), primaryCluster.userIntent.ybSoftwareVersion)
        .setSubTaskGroupType(SubTaskGroupType.Provisioning);

    createConfigureServerTasks(
            nodes,
            params -> {
              NodeDetails node = Util.findByName(nodes, params.nodeName);
              Provider provider = providerGetter.apply(node);
              params.vmUpgradeTaskType = taskParams().vmUpgradeTaskType;
              params.configureCgroupOverride =
                  Util.configureCgroup(cluster.userIntent, provider, true, confGetter);
            })
        .setSubTaskGroupType(SubTaskGroupType.InstallingSoftware);

    // Copy the source root certificate to the node.
    createTransferXClusterCertsCopyTasks(nodes, universe, SubTaskGroupType.InstallingSoftware);

    processTypes.forEach(
        processType -> {
          if (!processType.equals(ServerType.CONTROLLER)) {
            // Todo: remove the following subtask.
            // We have an issue where the tserver gets running once the VM with the new image is
            // up.
            nodes.forEach(
                node ->
                    createServerControlTask(
                        node, processType, "stop", params -> params.isIgnoreError = true));

            createGFlagsOverrideTasks(
                nodes,
                processType,
                false /*isMasterInShellMode*/,
                taskParams().vmUpgradeTaskType,
                false /*ignoreUseCustomImageConfig*/);
          }
        });
  }

  private SubTaskGroup createRootVolumeCreationTasks(
      Collection<NodeDetails> nodes, Map<String, ImageSettings> settingsMap) {
    Map<UUID, List<NodeDetails>> rootVolumesPerAZ =
        nodes.stream().collect(Collectors.groupingBy(n -> n.azUuid));
    SubTaskGroup subTaskGroup = createSubTaskGroup("CreateRootVolumes", getTaskSubGroupType());

    rootVolumesPerAZ.forEach(
        (key, value) -> {
          NodeDetails node = value.get(0);
          ImageSettings imageSettings = settingsMap.get(node.nodeName);

          final String machineImage = imageSettings.machineImage;
          int numVolumes = value.size();

          CreateRootVolumes.Params params = new CreateRootVolumes.Params();
          Cluster cluster = taskParams().getClusterByUuid(node.placementUuid);
          if (cluster == null) {
            throw new IllegalArgumentException(
                "No cluster available with UUID: " + node.placementUuid);
          }
          UserIntent userIntent = cluster.userIntent;
          fillCreateParamsForNode(cluster.getProviderUUIDForNode(node), params, userIntent, node);
          params.numVolumes = numVolumes;
          params.setMachineImage(machineImage);
          // The temporary instance runs the target image, and ybops logs in to it to wait for its
          // first boot, so it needs that image's SSH user and port, not the node's current ones.
          if (StringUtils.isNotBlank(imageSettings.sshUserOverride)) {
            params.sshUserOverride = imageSettings.sshUserOverride;
          }
          if (imageSettings.sshPortOverride != null) {
            params.sshPortOverride = imageSettings.sshPortOverride;
          }
          params.bootDisksPerNodePerZone = this.replacementRootVolumes;
          params.rootDevicePerZone = this.replacementRootDevices;
          params.nodeNames =
              value.stream().map(NodeDetails::getNodeName).collect(Collectors.toList());

          log.info(
              "Creating {} root volumes using {} in AZ {} for nodes {}",
              params.numVolumes,
              params.getMachineImage(),
              node.cloudInfo.az,
              params.nodeNames);

          CreateRootVolumes task = createTask(CreateRootVolumes.class);
          task.initialize(params);
          subTaskGroup.addSubTask(task);
        });

    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  private SubTaskGroup createRemoveLaunchSshKeyTasks(
      Universe universe,
      Collection<NodeDetails> nodes,
      Function<NodeDetails, Provider> providerGetter) {
    // With ignoreErrors, a failure here does not stop the steps after it, so the nodes finish on
    // the new image, but the task still fails with this error.
    SubTaskGroup subTaskGroup =
        createSubTaskGroup(
            RemoveLaunchSshKey.class.getSimpleName(),
            SubTaskGroupType.Provisioning,
            true /* ignoreErrors */);
    for (NodeDetails node : nodes) {
      Provider provider = providerGetter.apply(node);
      CloudType cloudType = provider.getCloudCode();
      // GCP keys come from ssh-keys metadata, which rotation keeps current.
      if ((cloudType != CloudType.aws && cloudType != CloudType.azu)
          || !confGetter.getConfForScope(
              provider, ProviderConfKeys.removeStaleLaunchKeyOnVmImageUpgrade)
          || !nodeAgentClient.isClientEnabled(provider, universe)) {
        continue;
      }
      RemoveLaunchSshKey.Params params = new RemoveLaunchSshKey.Params();
      params.setUniverseUUID(universe.getUniverseUUID());
      params.nodeName = node.nodeName;
      params.azUuid = node.azUuid;
      RemoveLaunchSshKey task = createTask(RemoveLaunchSshKey.class);
      task.initialize(params);
      subTaskGroup.addSubTask(task);
    }
    if (subTaskGroup.getSubTaskCount() > 0) {
      getRunnableTask().addSubTaskGroup(subTaskGroup);
    }
    return subTaskGroup;
  }

  private ReplaceRootVolume createRootVolumeReplacementTask(
      Universe universe, NodeDetails node, ImageSettings imageSettings) {
    ReplaceRootVolume.Params replaceParams = new ReplaceRootVolume.Params();
    replaceParams.nodeName = node.nodeName;
    replaceParams.azUuid = node.azUuid;
    replaceParams.setUniverseUUID(taskParams().getUniverseUUID());
    replaceParams.bootDisksPerNodePerZone = this.replacementRootVolumes;
    replaceParams.rootDevicePerZone = this.replacementRootDevices;
    replaceParams.sshPortOverride = imageSettings.sshPortOverride;
    if (isOciNode(universe, node)) {
      replaceParams.replacementDisk = imageSettings.machineImage;
      replaceParams.forceReplacement = taskParams().forceVMImageUpgrade;
    }

    ReplaceRootVolume replaceDiskTask = createTask(ReplaceRootVolume.class);
    replaceDiskTask.initialize(replaceParams);
    return replaceDiskTask;
  }

  private static Set<String> getMountPoints(Universe universe, NodeDetails node) {
    DeviceInfo deviceInfo =
        universe
            .getUniverseDetails()
            .getClusterByUuid(node.placementUuid)
            .userIntent
            .evaluateDeviceInfoForNode(node);
    return new HashSet<>(Util.getMountPoints(deviceInfo));
  }

  /**
   * Whether an earlier attempt left the node mid-upgrade. Only such a node can be on its new root
   * volume, where /etc/fstab no longer has the data disks.
   */
  private static boolean isMidUpgrade(Universe universe, NodeDetails node) {
    NodeDetails current = universe.getNode(node.nodeName);
    return current != null && current.state == NodeState.VMImageUpgrade;
  }

  /**
   * Whether an earlier attempt started on the node but didn't finish it. The node may then be on
   * that attempt's image, not on the recorded one, which is only updated when the node finishes.
   * The saved mapping is cleared in that same update, so it also tells a node that failed after it
   * was set Live. Some older YBA versions don't save it, so the states are checked too.
   */
  private static boolean isLeftUnfinished(Universe universe, NodeDetails node) {
    NodeDetails current = universe.getNode(node.nodeName);
    return current != null
        && (UNFINISHED_NODE_STATES.contains(current.state) || current.pathToUUIDMapping != null);
  }

  /**
   * Uses the mapping an earlier attempt left for the node if the node is still mid-upgrade and the
   * mapping covers its mount points. Any other node's fstab has the data disks, so a mapping left
   * on it isn't trusted and is captured again.
   */
  private boolean reuseSavedDeviceMapping(Universe universe, NodeDetails node) {
    if (!isMidUpgrade(universe, node)) {
      return false;
    }
    Map<String, String> saved = universe.getNode(node.nodeName).pathToUUIDMapping;
    boolean legacy = saved == null;
    if (legacy) {
      saved = runtimeInfo.legacyDeviceMappingByNode.get(node.getNodeUuid());
    }
    if (saved == null) {
      return false;
    }
    String source = legacy ? "in the runtime info of an older YBA's task" : "saved on the node";
    Set<String> mountPoints = getMountPoints(universe, node);
    if (!saved.keySet().equals(mountPoints)) {
      log.info(
          "Not reusing the fstab mapping {} for node {}: it has mount points {} instead of {}",
          source,
          node.nodeName,
          saved.keySet(),
          mountPoints);
      return false;
    }
    log.info("Reusing the fstab mapping {} for node {}", source, node.nodeName);
    deviceMappingByNode
        .computeIfAbsent(node.getNodeUuid(), k -> new ConcurrentHashMap<>())
        .putAll(saved);
    if (legacy) {
      // Save it on the node too: a rerun doesn't inherit this task's runtime info.
      Map<String, String> mapping = new HashMap<>(saved);
      createUpdateUniverseFieldsTask(
              u -> {
                NodeDetails nodeDetails = u.getNode(node.nodeName);
                if (nodeDetails != null) {
                  nodeDetails.pathToUUIDMapping = mapping;
                }
              })
          .setSubTaskGroupType(getTaskSubGroupType());
    }
    return true;
  }

  private SubTaskGroup createCaptureFstabTask(Universe universe, NodeDetails node) {
    Set<String> mountPoints = getMountPoints(universe, node);
    SubTaskGroup subTaskGroup = createSubTaskGroup("CaptureFstab", getTaskSubGroupType());
    List<String> command = Arrays.asList("cat", "/etc/fstab");
    RunNodeCommand.Params params = new RunNodeCommand.Params();
    params.nodeName = node.nodeName;
    params.setUniverseUUID(taskParams().getUniverseUUID());
    params.command = command;
    params.shellContext = ShellProcessContext.builder().logCmdOutput(true).build();
    params.responseConsumer =
        response -> {
          String output =
              response
                  .processErrors("Failed to read /etc/fstab on node " + node.nodeName)
                  .extractRunCommandOutput();
          Map<String, String> parsed = Util.parseFstabPathToUUID(output);
          parsed.keySet().retainAll(mountPoints);
          if (!parsed.keySet().equals(mountPoints)) {
            throw new PlatformServiceException(
                INTERNAL_SERVER_ERROR,
                "Expected to see mount points "
                    + mountPoints
                    + " on the node, whereas only found in fstab "
                    + parsed.keySet());
          }
          Map<String, String> mapping =
              deviceMappingByNode.computeIfAbsent(
                  node.getNodeUuid(), k -> new ConcurrentHashMap<>());
          mapping.clear();
          mapping.putAll(parsed);
          saveUniverseDetails(
              u -> {
                NodeDetails nodeDetails = u.getNode(node.nodeName);
                if (nodeDetails != null) {
                  nodeDetails.pathToUUIDMapping = new HashMap<>(parsed);
                }
              });
        };

    RunNodeCommand task = createTask(RunNodeCommand.class);
    task.initialize(params);
    subTaskGroup.addSubTask(task);

    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  private String getCurrentMachineImage(NodeDetails node) {
    return StringUtils.isNotBlank(node.machineImage)
        ? node.machineImage
        : retreiveMachineImageForNode(node);
  }

  private String retreiveMachineImageForNode(NodeDetails node) {
    UUID clusterUuid = node.placementUuid;
    UniverseDefinitionTaskParams.Cluster cluster = getUniverse().getCluster(clusterUuid);
    UUID providerUUID = cluster.getProviderUUIDForNode(node);
    UUID imageBundleUUID = cluster.userIntent.getImageBundleUUIDForProvider(providerUUID);
    if (imageBundleUUID != null) {
      ImageBundle.NodeProperties imageBundleProperties =
          imageBundleUtil.getNodePropertiesOrFail(
              imageBundleUUID, node.getRegion(), node.cloudInfo.cloud);
      return imageBundleProperties.getMachineImage();
    }
    return null;
  }
}
