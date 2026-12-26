// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks.upgrade;

import static play.mvc.Http.Status.BAD_REQUEST;

import com.fasterxml.jackson.databind.JsonNode;
import com.fasterxml.jackson.databind.ObjectMapper;
import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.commissioner.ITask.Abortable;
import com.yugabyte.yw.commissioner.ITask.CanRollback;
import com.yugabyte.yw.commissioner.ITask.Retryable;
import com.yugabyte.yw.commissioner.UpgradeTaskBase;
import com.yugabyte.yw.commissioner.UserTaskDetails.SubTaskGroupType;
import com.yugabyte.yw.commissioner.tasks.subtasks.AnsibleConfigureServers;
import com.yugabyte.yw.commissioner.tasks.subtasks.CheckNodeDataDirDiskSpace;
import com.yugabyte.yw.commissioner.tasks.subtasks.SetFlagInMemory;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.RedactingService;
import com.yugabyte.yw.common.RedactingService.RedactionTarget;
import com.yugabyte.yw.common.XClusterUniverseService;
import com.yugabyte.yw.common.aeon.AeonMetricsExport;
import com.yugabyte.yw.common.audit.AuditService;
import com.yugabyte.yw.common.audit.otel.OtelCollectorUtil;
import com.yugabyte.yw.common.config.CustomerConfKeys;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.common.gflags.GFlagsUtil;
import com.yugabyte.yw.controllers.handlers.GFlagsAuditHandler;
import com.yugabyte.yw.forms.GFlagsUpgradeParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UpgradeTaskParams;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.CommonUtils;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.NodeDetails.NodeState;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collection;
import java.util.Collections;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Objects;
import java.util.Set;
import java.util.UUID;
import java.util.function.Function;
import java.util.stream.Collectors;
import javax.inject.Inject;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.collections4.CollectionUtils;
import play.libs.Json;

@Slf4j
@Retryable
@Abortable
@CanRollback
public class GFlagsUpgrade extends UpgradeTaskBase {

  private final XClusterUniverseService xClusterUniverseService;
  private final AuditService auditService;
  private final GFlagsAuditHandler gFlagsAuditHandler;
  private final AeonMetricsExport aeonMetricsExport;

  @Inject
  protected GFlagsUpgrade(
      BaseTaskDependencies baseTaskDependencies,
      XClusterUniverseService xClusterUniverseService,
      AuditService auditService,
      GFlagsAuditHandler gFlagsAuditHandler,
      AeonMetricsExport aeonMetricsExport) {
    super(baseTaskDependencies);
    this.xClusterUniverseService = xClusterUniverseService;
    this.auditService = auditService;
    this.gFlagsAuditHandler = gFlagsAuditHandler;
    this.aeonMetricsExport = aeonMetricsExport;
  }

  @Override
  protected GFlagsUpgradeParams taskParams() {
    return (GFlagsUpgradeParams) taskParams;
  }

  @Override
  public SubTaskGroupType getTaskSubGroupType() {
    return SubTaskGroupType.UpdatingGFlags;
  }

  @Override
  public NodeState getNodeState() {
    return NodeState.UpdateGFlags;
  }

  @Override
  public void validateParams(boolean isFirstTry) {
    super.validateParams(isFirstTry);
    verifyGFlagsParams(isFirstTry);
  }

  protected void verifyGFlagsParams(boolean isFirstTry) {
    taskParams().verifyParams(getUniverse(), isFirstTry);
  }

  /**
   * Starts from the universe, not the default target: a v1 request may carry only the legacy
   * top-level maps and no clusters or nodes, and those maps are params fields the default drops.
   */
  @Override
  protected UniverseDefinitionTaskParams getTargetUniverseDetails() {
    Universe universe = getUniverse();
    UniverseDefinitionTaskParams target =
        Json.fromJson(
            Json.toJson(universe.getUniverseDetails()), UniverseDefinitionTaskParams.class);
    Map<UUID, UniverseDefinitionTaskParams.Cluster> newClusters =
        taskParams().getNewVersionsOfClusters(universe);
    target.clusters.forEach(c -> copyGFlags(newClusters.get(c.uuid), c));
    target.updateInProgress = false;
    return target;
  }

  /**
   * Whether to skip nodes whose server.conf and in-memory flags already hold the target flags.
   * Forward upgrades read the global setting.
   */
  protected boolean verifyGFlagsOnNodes() {
    return confGetter.getGlobalConf(GlobalConfKeys.verifyGFlagsOnNodeDuringUpgrade);
  }

  /** Runs after the flags are persisted to the universe. */
  protected void createPostPersistTasks(Universe universe) {}

  /** For a NON_RESTART upgrade. A forward one can't remove flags, so it has none to reset. */
  protected void customizeSetFlagInMemory(
      Universe universe,
      NodeDetails node,
      UniverseDefinitionTaskParams.UserIntent userIntent,
      UniverseDefinitionTaskParams.Cluster curCluster,
      Collection<UniverseDefinitionTaskParams.Cluster> curClusters,
      SetFlagInMemory.Params params) {}

  @Override
  protected boolean checkSafeToRunOnRestriction(
      Universe universe, TaskInfo previousTaskInfo, AllowedTasks allowedTasks) {
    if (!allowedTasks.isRerun()) {
      return true;
    }
    // Validate rerun task parameters against the old parameters from the previous task.
    GFlagsUpgradeParams prevTaskParams =
        Json.fromJson(previousTaskInfo.getTaskParams(), GFlagsUpgradeParams.class);
    // Cluster with GFlags from the previous task params.
    Map<UUID, UniverseDefinitionTaskParams.Cluster> prevClusters =
        taskParams().getVersionsOfClusters(universe, prevTaskParams);
    Map<UUID, UniverseDefinitionTaskParams.Cluster> curClusters =
        universe.getUniverseDetails().clusters.stream()
            .collect(Collectors.toMap(c -> c.uuid, Function.identity()));
    // Cluster with GFlags from the current task params.
    Map<UUID, UniverseDefinitionTaskParams.Cluster> newClusters =
        taskParams().getNewVersionsOfClusters(universe);

    Set<NodeDetails> prevAffectedNodes =
        universe.getNodes().stream()
            .filter(n -> n.isMaster || n.isTserver)
            .filter(
                n -> {
                  UniverseDefinitionTaskParams.Cluster prevCluster =
                      prevClusters.get(n.placementUuid);
                  UniverseDefinitionTaskParams.Cluster curCluster =
                      curClusters.get(n.placementUuid);
                  return GFlagsUpgradeParams.nodeHasGflagsChanges(
                      n,
                      n.isMaster ? ServerType.MASTER : ServerType.TSERVER,
                      prevCluster,
                      prevClusters.values(),
                      curCluster,
                      curClusters.values());
                })
            .collect(Collectors.toSet());

    Set<NodeDetails> currAffectedNodes =
        universe.getNodes().stream()
            .filter(n -> n.isMaster || n.isTserver)
            .filter(
                n -> {
                  UniverseDefinitionTaskParams.Cluster curCluster =
                      curClusters.get(n.placementUuid);
                  UniverseDefinitionTaskParams.Cluster newCluster =
                      newClusters.get(n.placementUuid);
                  return GFlagsUpgradeParams.nodeHasGflagsChanges(
                      n,
                      n.isMaster ? ServerType.MASTER : ServerType.TSERVER,
                      curCluster,
                      curClusters.values(),
                      newCluster,
                      newClusters.values());
                })
            .collect(Collectors.toSet());

    if (CollectionUtils.isNotEmpty(prevAffectedNodes)
        && !currAffectedNodes.containsAll(prevAffectedNodes)) {
      List<String> prevAffectedNodeNames =
          prevAffectedNodes.stream().map(NodeDetails::getNodeName).collect(Collectors.toList());
      List<String> currAffectedNodeNames =
          currAffectedNodes.stream().map(NodeDetails::getNodeName).collect(Collectors.toList());
      log.error(
          "Currently affected nodes {} must contain the previously affected nodes {}, ",
          currAffectedNodeNames,
          prevAffectedNodeNames);
      throw new PlatformServiceException(
          BAD_REQUEST,
          "Gflags upgrade rerun must affect all server types and nodes changed by the previously"
              + " failed gflags operation");
    }
    return true;
  }

  @Override
  protected MastersAndTservers calculateNodesToBeRestarted() {
    Universe universe = getUniverse();
    List<UniverseDefinitionTaskParams.Cluster> curClusters =
        new ArrayList<>(getGFlagsBaselineClusters(universe).values());
    Map<UUID, UniverseDefinitionTaskParams.Cluster> newClusters =
        taskParams().getNewVersionsOfClusters(universe);

    // Fetch master and tserver nodes if there is change in gflags
    List<NodeDetails> masterNodes = fetchMasterNodes(taskParams().upgradeOption);
    List<NodeDetails> tServerNodes = fetchTServerNodes(taskParams().upgradeOption);

    boolean checkActualState = verifyGFlagsOnNodes();
    boolean cloudEnabled =
        confGetter.getConfForScope(
            Customer.get(universe.getCustomerId()), CustomerConfKeys.cloudEnabled);

    for (UniverseDefinitionTaskParams.Cluster curCluster : curClusters) {
      UniverseDefinitionTaskParams.UserIntent userIntent = curCluster.userIntent;
      UniverseDefinitionTaskParams.UserIntent prevIntent = userIntent.clone();
      UniverseDefinitionTaskParams.Cluster newCluster = newClusters.get(curCluster.uuid);
      Map<String, String> masterGflags =
          GFlagsUtil.getBaseGFlags(ServerType.MASTER, newCluster, newClusters.values());
      Map<String, String> tserverGflags =
          GFlagsUtil.getBaseGFlags(ServerType.TSERVER, newCluster, newClusters.values());
      log.debug(
          "Cluster {} master: new flags {} old flags {}",
          curCluster.clusterType,
          redactGFlags(masterGflags),
          redactGFlags(GFlagsUtil.getBaseGFlags(ServerType.MASTER, curCluster, curClusters)));
      log.debug(
          "Cluster {} tserver: new flags {} old flags {}",
          curCluster.clusterType,
          redactGFlags(tserverGflags),
          redactGFlags(GFlagsUtil.getBaseGFlags(ServerType.TSERVER, curCluster, curClusters)));
      boolean changedByMasterFlags =
          curCluster.clusterType == UniverseDefinitionTaskParams.ClusterType.PRIMARY
              && GFlagsUtil.syncGflagsToIntent(masterGflags, userIntent);
      boolean changedByTserverFlags =
          curCluster.clusterType == UniverseDefinitionTaskParams.ClusterType.PRIMARY
              && GFlagsUtil.syncGflagsToIntent(tserverGflags, userIntent);
      log.debug(
          "Intent changed by master {} by tserver {}", changedByMasterFlags, changedByTserverFlags);

      boolean applyToAllNodes =
          (changedByMasterFlags || changedByTserverFlags)
              && verifyIntentReallyChanged(curCluster, curClusters, prevIntent, userIntent);

      masterNodes.removeIf(
          n -> {
            if (n.placementUuid.equals(curCluster.uuid) && !applyToAllNodes) {
              return (!GFlagsUpgradeParams.nodeHasGflagsChanges(
                      n,
                      ServerType.MASTER,
                      curCluster,
                      curClusters,
                      newCluster,
                      newClusters.values())
                  || checkActualState
                      && !hasChangesOnNode(
                          universe,
                          n,
                          userIntent,
                          ServerType.MASTER,
                          curCluster,
                          curClusters,
                          cloudEnabled));
            }
            return false;
          });
      tServerNodes.removeIf(
          n -> {
            if (n.placementUuid.equals(curCluster.uuid) && !applyToAllNodes) {
              return (!GFlagsUpgradeParams.nodeHasGflagsChanges(
                      n,
                      ServerType.TSERVER,
                      curCluster,
                      curClusters,
                      newCluster,
                      newClusters.values())
                  || checkActualState
                      && !hasChangesOnNode(
                          universe,
                          n,
                          userIntent,
                          ServerType.TSERVER,
                          curCluster,
                          curClusters,
                          cloudEnabled));
            }
            return false;
          });
    }
    return new MastersAndTservers(masterNodes, tServerNodes);
  }

  @Override
  protected boolean isSkipPrechecks() {
    return super.isSkipPrechecks() || skipPrechecksForNonRollingGFlagsUpgrade();
  }

  @Override
  protected boolean isSkipUpdateConsistencyCheck() {
    return skipPrechecksForNonRollingGFlagsUpgrade();
  }

  private boolean skipPrechecksForNonRollingGFlagsUpgrade() {
    return taskParams().upgradeOption == UpgradeTaskParams.UpgradeOption.NON_ROLLING_UPGRADE
        && confGetter.getConfForScope(
            getUniverse(), UniverseConfKeys.skipPrechecksForNonRollingGFlagsUpgrade);
  }

  @Override
  protected void createPrecheckTasks(Universe universe) {
    super.createPrecheckTasks(universe);
    String softwareVersion =
        universe.getUniverseDetails().getPrimaryCluster().userIntent.ybSoftwareVersion;
    if (CommonUtils.isAutoFlagSupported(softwareVersion)) {
      // Verify auto flags compatibility.
      taskParams().checkXClusterAutoFlags(universe, gFlagsValidation, xClusterUniverseService);
    }
    boolean checkForbiddenToOverride =
        !config.getBoolean("yb.cloud.enabled")
            && !confGetter.getConfForScope(universe, UniverseConfKeys.gflagsAllowUserOverride);

    MastersAndTservers mastersAndTservers = getNodesToBeRestarted();

    if (checkForbiddenToOverride) {
      List<UniverseDefinitionTaskParams.Cluster> curClusters =
          universe.getUniverseDetails().clusters;
      Map<UUID, UniverseDefinitionTaskParams.Cluster> newClusters =
          taskParams().getNewVersionsOfClusters(universe);

      for (UniverseDefinitionTaskParams.Cluster curCluster : curClusters) {
        UniverseDefinitionTaskParams.UserIntent userIntent = curCluster.userIntent;
        UniverseDefinitionTaskParams.Cluster newCluster = newClusters.get(curCluster.uuid);

        MastersAndTservers forCluster = mastersAndTservers.getForCluster(newCluster.uuid);

        forCluster.mastersList.forEach(
            node ->
                checkForbiddenToOverrideGFlags(
                    node,
                    userIntent,
                    universe,
                    ServerType.MASTER,
                    GFlagsUtil.getGFlagsForNode(
                        node, ServerType.MASTER, newCluster, newClusters.values())));
        forCluster.tserversList.forEach(
            node ->
                checkForbiddenToOverrideGFlags(
                    node,
                    userIntent,
                    universe,
                    ServerType.TSERVER,
                    GFlagsUtil.getGFlagsForNode(
                        node, ServerType.TSERVER, newCluster, newClusters.values())));
      }
    }

    createValidateGFlagsTaskInGFlagsUpgrades(
        new ArrayList<>(taskParams().getNewVersionsOfClusters(universe).values()),
        softwareVersion,
        skipPrechecksForNonRollingGFlagsUpgrade());

    taskParams().verifyPreviewGFlagsSettings(universe);

    if (!isSkipPrechecks()) {
      createCheckNodeDataDirDiskSpaceTasks(mastersAndTservers.getAllNodes());
    }

    addBasicPrecheckTasks();
  }

  protected void createCheckNodeDataDirDiskSpaceTasks(Collection<NodeDetails> nodes) {
    doInPrecheckSubTaskGroup(
        "CheckNodeDataDirDiskSpace",
        subTaskGroup -> {
          for (NodeDetails node : nodes) {
            CheckNodeDataDirDiskSpace.Params params = new CheckNodeDataDirDiskSpace.Params();
            params.setUniverseUUID(taskParams().getUniverseUUID());
            params.nodeName = node.nodeName;
            CheckNodeDataDirDiskSpace checkNodeDataDirDiskSpace =
                createTask(CheckNodeDataDirDiskSpace.class);
            checkNodeDataDirDiskSpace.initialize(params);
            subTaskGroup.addSubTask(checkNodeDataDirDiskSpace);
          }
        });
  }

  @Override
  public void run() {
    runUpgrade(
        () -> {
          Universe universe = getUniverse();
          JsonNode additionalDetails =
              gFlagsAuditHandler.constructGFlagAuditPayload(
                  taskParams(), getGFlagsBaselineClusters(universe));
          auditService.updateAdditionalDetails(getTaskUUID(), additionalDetails);

          List<UniverseDefinitionTaskParams.Cluster> curClusters =
              new ArrayList<>(getGFlagsBaselineClusters(universe).values());
          Map<UUID, UniverseDefinitionTaskParams.Cluster> newClusters =
              taskParams().getNewVersionsOfClusters(universe);
          MastersAndTservers mastersAndTservers = getNodesToBeRestarted();

          for (UniverseDefinitionTaskParams.Cluster curCluster : curClusters) {
            UniverseDefinitionTaskParams.UserIntent userIntent = curCluster.userIntent;
            UniverseDefinitionTaskParams.Cluster newCluster = newClusters.get(curCluster.uuid);

            MastersAndTservers forCluster = mastersAndTservers.getForCluster(curCluster.uuid);
            // Upgrade GFlags in all nodes.
            createGFlagUpgradeTasks(
                universe,
                userIntent,
                forCluster.mastersList,
                forCluster.tserversList,
                curCluster,
                curClusters,
                newCluster,
                newClusters.values());
          }
          for (UniverseDefinitionTaskParams.Cluster curCluster : curClusters) {
            UniverseDefinitionTaskParams.Cluster newCluster = newClusters.get(curCluster.uuid);
            // Update the list of parameter key/values in the universe with the new ones.
            if (hasUpdatedGFlags(newCluster.userIntent, curCluster.userIntent)) {
              updateGFlagsPersistTasks(
                      curCluster,
                      newCluster.userIntent.masterGFlags,
                      newCluster.userIntent.tserverGFlags,
                      newCluster.userIntent.specificGFlags)
                  .setSubTaskGroupType(getTaskSubGroupType());
            }
          }
          createPostPersistTasks(universe);
        });
  }

  private boolean verifyIntentReallyChanged(
      UniverseDefinitionTaskParams.Cluster curCluster,
      Collection<UniverseDefinitionTaskParams.Cluster> curClusters,
      UniverseDefinitionTaskParams.UserIntent oldIntent,
      UniverseDefinitionTaskParams.UserIntent newIntent) {
    // In ybm while creating universe userIntent and gflags are not synchronized.
    // So it could look like new gflags are changing userIntent, but in fact - they don't.
    Map<String, String> oldMasterGFlags =
        GFlagsUtil.getBaseGFlags(ServerType.MASTER, curCluster, curClusters);
    Map<String, String> oldTserverGFlags =
        GFlagsUtil.getBaseGFlags(ServerType.TSERVER, curCluster, curClusters);
    GFlagsUtil.syncGflagsToIntent(oldMasterGFlags, oldIntent);
    GFlagsUtil.syncGflagsToIntent(oldTserverGFlags, oldIntent);
    return GFlagsUtil.checkGFlagsByIntentChange(oldIntent, newIntent);
  }

  private boolean hasUpdatedGFlags(
      UniverseDefinitionTaskParams.UserIntent newIntent,
      UniverseDefinitionTaskParams.UserIntent curIntent) {
    return !Objects.equals(newIntent.specificGFlags, curIntent.specificGFlags)
        || !Objects.equals(newIntent.masterGFlags, curIntent.masterGFlags)
        || !Objects.equals(newIntent.tserverGFlags, curIntent.tserverGFlags);
  }

  private void createGFlagUpgradeTasks(
      Universe universe,
      UniverseDefinitionTaskParams.UserIntent userIntent,
      List<NodeDetails> masterNodes,
      List<NodeDetails> tServerNodes,
      UniverseDefinitionTaskParams.Cluster curCluster,
      List<UniverseDefinitionTaskParams.Cluster> curClusters,
      UniverseDefinitionTaskParams.Cluster newCluster,
      Collection<UniverseDefinitionTaskParams.Cluster> newClusters) {
    Universe targetUniverseState = getUniverse();
    // Updating gflags in target universe state.
    newClusters.forEach(cl -> targetUniverseState.getCluster(cl.uuid).userIntent = cl.userIntent);
    UpgradeContext context =
        UpgradeContext.builder()
            .runBeforeStopping(true)
            .targetUniverseState(targetUniverseState)
            .build();
    switch (taskParams().upgradeOption) {
      case ROLLING_UPGRADE:
        createRollingUpgradeTaskFlow(
            (nodes, processTypes) ->
                createNodeSubtasks(
                    universe,
                    userIntent,
                    nodes,
                    processTypes,
                    curCluster,
                    curClusters,
                    newCluster,
                    newClusters),
            masterNodes,
            tServerNodes,
            context,
            taskParams().isYbcInstalled());
        break;
      case NON_ROLLING_UPGRADE:
        createNonRollingUpgradeTaskFlow(
            (nodes, processTypes) ->
                createNodeSubtasks(
                    universe,
                    userIntent,
                    nodes,
                    processTypes,
                    curCluster,
                    curClusters,
                    newCluster,
                    newClusters),
            masterNodes,
            tServerNodes,
            context,
            taskParams().isYbcInstalled());
        break;
      case NON_RESTART_UPGRADE:
        createNonRestartUpgradeTaskFlow(
            (List<NodeDetails> nodeList, Set<ServerType> processTypes) -> {
              ServerType processType = getSingle(processTypes);
              createNodeSubtasks(
                  universe,
                  userIntent,
                  nodeList,
                  processTypes,
                  curCluster,
                  curClusters,
                  newCluster,
                  newClusters);
              createSetFlagInMemoryTasks(
                      nodeList,
                      processType,
                      (node, params) -> {
                        params.force = true;
                        params.gflags =
                            GFlagsUtil.getGFlagsForNode(node, processType, newCluster, newClusters);
                        customizeSetFlagInMemory(
                            universe, node, userIntent, curCluster, curClusters, params);
                      })
                  .setSubTaskGroupType(getTaskSubGroupType());
            },
            masterNodes,
            tServerNodes,
            UpgradeContext.builder().targetUniverseState(targetUniverseState).build());
        break;
    }
  }

  protected void createNodeSubtasks(
      Universe universe,
      UniverseDefinitionTaskParams.UserIntent userIntent,
      List<NodeDetails> nodes,
      Set<ServerType> processTypes,
      UniverseDefinitionTaskParams.Cluster curCluster,
      Collection<UniverseDefinitionTaskParams.Cluster> curClusters,
      UniverseDefinitionTaskParams.Cluster newCluster,
      Collection<UniverseDefinitionTaskParams.Cluster> newClusters) {

    createServerConfFileUpdateTasks(
        userIntent, nodes, processTypes, curCluster, curClusters, newCluster, newClusters);

    // In case audit or query log or metrics export is set up - need to re-configure otel collector.
    // With the Aeon pipeline alone too: a rewrite that left it out would stop the collector.
    if (universe.getUniverseDetails().otelCollectorEnabled) {
      if (curCluster.userIntent.auditLogConfig != null
          || curCluster.userIntent.queryLogConfig != null
          || curCluster.userIntent.metricsExportConfig != null
          || aeonMetricsExport.isOn(universe)) {
        createManageOtelCollectorTasks(
            userIntent,
            nodes,
            false,
            OtelCollectorUtil.getCurrentTelemetryConfig(universe),
            nodeDetails ->
                GFlagsUtil.getGFlagsForNode(
                    nodeDetails, ServerType.TSERVER, newCluster, newClusters));
      }
    }
  }

  protected Map<String, String> getFinalTargetGFlags(
      Universe universe,
      NodeDetails node,
      UniverseDefinitionTaskParams.UserIntent userIntent,
      ServerType serverType) {
    Map<UUID, UniverseDefinitionTaskParams.Cluster> newClusters =
        taskParams().getNewVersionsOfClusters(universe);

    Map<String, String> newGflags =
        GFlagsUtil.getGFlagsForNode(
            node, serverType, newClusters.get(node.placementUuid), newClusters.values());

    AnsibleConfigureServers.Params params =
        getAnsibleConfigureServerParams(
            userIntent,
            node,
            serverType,
            UpgradeTaskParams.UpgradeTaskType.GFlags,
            UpgradeTaskParams.UpgradeTaskSubType.None);

    return GFlagsUtil.calculateFinalGFlags(
        node, params, userIntent, universe, newGflags, config, confGetter);
  }

  private boolean hasChangesOnNode(
      Universe universe,
      NodeDetails node,
      UniverseDefinitionTaskParams.UserIntent userIntent,
      ServerType serverType,
      UniverseDefinitionTaskParams.Cluster curCluster,
      Collection<UniverseDefinitionTaskParams.Cluster> curClusters,
      boolean cloudEnabled) {
    Map<String, String> targetGFlags = getFinalTargetGFlags(universe, node, userIntent, serverType);
    Map<String, String> diskGFlags =
        GFlagsUtil.getActualGFlags(
            node, serverType, universe, false, nodeUniverseManager, nodeUIApiHelper, cloudEnabled);
    if (!targetGFlags.equals(diskGFlags)) {
      Set<String> allKeys = new HashSet<>(targetGFlags.keySet());
      if (diskGFlags == null) {
        diskGFlags = new HashMap<>();
      }
      allKeys.addAll(diskGFlags.keySet());
      Map<String, String> diff1 = new HashMap<>();
      Map<String, String> diff2 = new HashMap<>();
      for (String key : allKeys) {
        if (!Objects.equals(targetGFlags.get(key), diskGFlags.get(key))) {
          diff1.put(key, targetGFlags.getOrDefault(key, ""));
          diff2.put(key, diskGFlags.getOrDefault(key, ""));
        }
      }
      log.debug(
          "Node {} has {} gflags changes : target {} vs {}",
          node.getNodeName(),
          serverType,
          redactGFlags(diff1),
          redactGFlags(diff2));

      Map<String, String> tmpDiskGflags = new HashMap<>(diskGFlags);
      // Only the appended copy is ignored: a value the user set is still compared.
      for (String key :
          Arrays.asList("transaction_table_num_tablets", "default_memory_limit_to_ram_ratio")) {
        if (!targetGFlags.containsKey(key)) {
          tmpDiskGflags.remove(key);
        }
      }
      if (!tmpDiskGflags.equals(targetGFlags)) {
        return true;
      } else {
        log.debug("The difference is only by gflags automatically appended, skipping");
      }
    }
    Map<String, String> inMemoryGFlags =
        GFlagsUtil.getActualGFlags(
            node, serverType, universe, true, nodeUniverseManager, nodeUIApiHelper, cloudEnabled);
    if (inMemoryGFlags == null) {
      log.debug("No in memory gflags for node {}, assuming needs upgrade", node.nodeName);
      inMemoryGFlags = new HashMap<>();
    }
    Map<UUID, UniverseDefinitionTaskParams.Cluster> newClusters =
        taskParams().getNewVersionsOfClusters(universe);
    Map<String, String> newGFlags =
        GFlagsUtil.getGFlagsForNode(
            node, serverType, newClusters.get(node.placementUuid), newClusters.values());
    Map<String, String> curGFlags =
        GFlagsUtil.getGFlagsForNode(node, serverType, curCluster, curClusters);
    for (Map.Entry<String, String> flagEntry : targetGFlags.entrySet()) {
      String key = flagEntry.getKey();
      String value = flagEntry.getValue();
      // A masked value can't be compared. The process can only run with another one if this change
      // touches the flag, or if an earlier attempt left the node mid-update: the node leaves Live
      // before its server.conf is rewritten.
      if (GFlagsUtil.MASKED_GFLAG_VALUE.equals(inMemoryGFlags.get(key))
          && node.state == NodeState.Live
          && Objects.equals(newGFlags.get(key), curGFlags.get(key))) {
        continue;
      }
      if (!Objects.equals(value, inMemoryGFlags.get(key))) {
        log.debug(
            "In memory gflag {} differs for node {} {}: desired {} vs current {}",
            key,
            node.nodeName,
            serverType,
            redactGFlags(Collections.singletonMap(key, value)),
            redactGFlags(Collections.singletonMap(key, inMemoryGFlags.getOrDefault(key, ""))));
        return true;
      }
    }

    // server.conf is rewritten before the process stops, so an attempt aborted in between leaves
    // the process on a flag that the target drops and server.conf no longer has.
    Set<String> droppedGFlags = GFlagsUtil.getDroppedGFlags(curGFlags, targetGFlags);
    if (droppedGFlags.isEmpty()) {
      return false;
    }
    Set<String> setGFlags =
        GFlagsUtil.getGFlagsSetInMemory(node, serverType, universe, nodeUIApiHelper, cloudEnabled);
    if (setGFlags == null) {
      log.debug("No in memory gflags for node {}, assuming needs upgrade", node.nodeName);
      return true;
    }
    droppedGFlags.retainAll(setGFlags);
    if (!droppedGFlags.isEmpty()) {
      log.debug(
          "Node {} {} still runs with dropped gflags {}", node.nodeName, serverType, droppedGFlags);
      return true;
    }
    return false;
  }

  private Object redactGFlags(Map<String, String> gflags) {
    ObjectMapper mapper = new ObjectMapper();
    return RedactingService.filterSecretFields(mapper.valueToTree(gflags), RedactionTarget.LOGS)
        .toString();
  }
}
