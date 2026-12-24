/*
 * Copyright 2019 YugabyteDB, Inc. and Contributors
 *
 * Licensed under the Polyform Free Trial License 1.0.0 (the "License"); you
 * may not use this file except in compliance with the License. You
 * may obtain a copy of the License at
 *
 *     https://github.com/YugaByte/yugabyte-db/blob/master/licenses/POLYFORM-FREE-TRIAL-LICENSE-1.0.0.txt
 */

package com.yugabyte.yw.commissioner.tasks;

import static com.yugabyte.yw.common.Util.areMastersUnderReplicated;

import com.google.common.collect.ImmutableList;
import com.google.common.collect.ImmutableSet;
import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.commissioner.ITask.Abortable;
import com.yugabyte.yw.commissioner.ITask.CanRollback;
import com.yugabyte.yw.commissioner.ITask.Retryable;
import com.yugabyte.yw.commissioner.UserTaskDetails.SubTaskGroupType;
import com.yugabyte.yw.commissioner.tasks.params.NodeTaskParams;
import com.yugabyte.yw.common.DnsManager;
import com.yugabyte.yw.common.PlacementInfoUtil;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.NodeDetails.MasterState;
import com.yugabyte.yw.models.helpers.NodeDetails.NodeState;
import com.yugabyte.yw.models.helpers.NodeStatus;
import java.util.Collections;
import java.util.List;
import java.util.Set;
import javax.inject.Inject;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.collections4.CollectionUtils;
import org.apache.commons.lang3.StringUtils;
import play.libs.Json;

/**
 * Class contains the tasks to start a node in a given universe. It starts the tserver process and
 * the master process if needed.
 */
@Slf4j
@Abortable
@Retryable
@CanRollback
public class StartNodeInUniverse extends UniverseDefinitionTaskBase {

  @Inject
  protected StartNodeInUniverse(BaseTaskDependencies baseTaskDependencies) {
    super(baseTaskDependencies);
  }

  @Override
  protected NodeTaskParams taskParams() {
    return (NodeTaskParams) taskParams;
  }

  @Override
  public void validateParams(boolean isFirstTry) {
    super.validateParams(isFirstTry);
    Universe universe = getUniverse();
    NodeDetails currentNode = universe.getNode(taskParams().nodeName);
    if (currentNode == null) {
      String msg = "No node " + taskParams().nodeName + " found in universe " + universe.getName();
      log.error(msg);
      throw new RuntimeException(msg);
    }
  }

  @Override
  protected void createPrecheckTasks(Universe universe) {
    // Check again after locking.
    NodeDetails currentNode = universe.getNode(taskParams().nodeName);
    if (currentNode == null) {
      String msg = "No node " + taskParams().nodeName + " found in universe " + universe.getName();
      log.error(msg);
      throw new RuntimeException(msg);
    }
    taskParams().azUuid = currentNode.azUuid;
    taskParams().placementUuid = currentNode.placementUuid;
    if (!instanceExists(taskParams())) {
      String msg = "No instance exists for " + taskParams().nodeName;
      log.error(msg);
      throw new RuntimeException(msg);
    }
    if (isFirstTry()) {
      verifyClustersConsistency(Set.of(taskParams().nodeName));
      // instanceExists() is true for a stopped cloud VM, so check the node is reachable before
      // the universe is frozen.
      if (confGetter.getConfForScope(universe, UniverseConfKeys.enableComprehensivePrechecks)) {
        createCheckNodeCommandExecutionTasks(Collections.singletonList(currentNode))
            .setSubTaskGroupType(SubTaskGroupType.PreflightChecks);
      }
    }
    // A started master gets the universe key from YBA.
    if (startsMaster(universe, currentNode) && checksUniverseKeyOnThisTry(universe)) {
      createCheckUniverseKeyInKmsTask(universe);
    }
  }

  /** The params are a copy of the universe plus a node name, so mark the change on that node. */
  @Override
  protected UniverseDefinitionTaskParams getTargetUniverseDetails() {
    Universe universe = getUniverse();
    NodeDetails currentNode = universe.getNode(taskParams().nodeName);
    boolean startMaster = startsMaster(universe, currentNode);
    boolean startTserver = startsTserver(universe, currentNode);
    UniverseDefinitionTaskParams target =
        Json.fromJson(
            Json.toJson(universe.getUniverseDetails()), UniverseDefinitionTaskParams.class);
    for (NodeDetails node : target.nodeDetailsSet) {
      if (taskParams().nodeName.equals(node.getNodeName())) {
        node.state = NodeState.Live;
        node.isMaster = startMaster;
        node.isTserver = startTserver;
        node.masterState = null;
      }
    }
    target.updateInProgress = false;
    return target;
  }

  private static boolean startsTserver(Universe universe, NodeDetails currentNode) {
    return !universe.getCluster(currentNode.placementUuid).userIntent.dedicatedNodes
        || currentNode.dedicatedTo == ServerType.TSERVER;
  }

  /** Whether starting the node starts a master on it. */
  private boolean startsMaster(Universe universe, NodeDetails currentNode) {
    UniverseDefinitionTaskParams.Cluster cluster = universe.getCluster(currentNode.placementUuid);
    if (cluster.userIntent.dedicatedNodes) {
      return currentNode.dedicatedTo != ServerType.TSERVER;
    }
    // Bring up any masters, as needed:
    // - Masters should be under replicated;
    // - currentNode should be in a zone that can host masters: the default partition's zones
    // for clusters with partitions, otherwise the default region (if defined).
    UniverseDefinitionTaskParams.Cluster primaryCluster =
        universe.getUniverseDetails().getPrimaryCluster();
    boolean canHostMaster;
    if (!CollectionUtils.isEmpty(primaryCluster.getPartitions())) {
      canHostMaster =
          PlacementInfoUtil.getZonesForMasters(primaryCluster).contains(currentNode.azUuid);
    } else {
      String defaultRegionCode = PlacementInfoUtil.getDefaultRegionCode(taskParams());
      canHostMaster =
          defaultRegionCode == null
              || StringUtils.equals(defaultRegionCode, currentNode.cloudInfo.region);
    }
    boolean startMaster = areMastersUnderReplicated(currentNode, universe) && canHostMaster;

    if (!startMaster
        && (currentNode.masterState == MasterState.ToStart
            || currentNode.masterState == MasterState.Configured)) {
      // Make sure that the non under-replicated case is caused by this master.
      startMaster = currentNode.isMaster;
    }
    return startMaster;
  }

  public void run() {
    if (maybeRunOnlyPrechecks()) {
      return;
    }
    log.info(
        "Start Node with name {} from universe uuid={}",
        taskParams().nodeName,
        taskParams().getUniverseUUID());
    checkUniverseVersion();
    Universe universe =
        lockAndFreezeUniverseForUpdate(
            taskParams().expectedUniverseVersion, null /* Txn callback */);

    try {
      NodeDetails currentNode = universe.getNode(taskParams().nodeName);
      UniverseDefinitionTaskParams.Cluster cluster = universe.getCluster(currentNode.placementUuid);
      boolean followerLagCheckEnabled =
          confGetter.getConfForScope(universe, UniverseConfKeys.followerLagCheckEnabled);

      // Set again just in case not populated in validateParams().
      taskParams().azUuid = currentNode.azUuid;
      taskParams().placementUuid = currentNode.placementUuid;

      preTaskActions();

      // Update node state to Starting.
      createSetNodeStateTask(currentNode, NodeState.Starting)
          .setSubTaskGroupType(SubTaskGroupType.StartingNodeProcesses);

      boolean startMaster = startsMaster(universe, currentNode);
      boolean startTserver = startsTserver(universe, currentNode);
      boolean canHaveMaster =
          cluster.clusterType == UniverseDefinitionTaskParams.ClusterType.PRIMARY
              && currentNode.dedicatedTo != ServerType.TSERVER;

      final Set<NodeDetails> nodeCollection = ImmutableSet.of(currentNode);

      // Make sure clock skew is low enough on the node.
      createWaitForClockSyncTasks(universe, nodeCollection)
          .setSubTaskGroupType(SubTaskGroupType.StartingNodeProcesses);

      if (startMaster && currentNode.masterState == null) {
        saveNodeStatus(
            taskParams().nodeName, NodeStatus.builder().masterState(MasterState.ToStart).build());
      }
      if (canHaveMaster && (!startMaster || currentNode.masterState != MasterState.Configured)) {
        // A rollback of an earlier start that couldn't reach the node leaves its master enabled,
        // and the node agent refuses to reset the state of such a master. That would fail the
        // master start below or, if another node has taken over the master since, a later one.
        // Skipped if yb.universe.allow_disable_master_on_non_master_node_subtask is off.
        createDisableMasterOnNonMasterNodesTasks(
            List.of(currentNode), SubTaskGroupType.StartingNodeProcesses);
      }
      if (startMaster) {
        createStartMasterOnNodeTasks(
            universe, currentNode, null, false /* stoppable */, false /* ignoreStopError */);
      }

      if (startTserver) {
        // Update master addresses for tservers.
        createConfigureServerTasks(nodeCollection, params -> params.updateMasterAddrsOnly = true)
            .setSubTaskGroupType(SubTaskGroupType.StartingNodeProcesses);
        // Start tservers on tserver nodes.
        createStartTserverProcessTasks(nodeCollection, cluster.userIntent.enableYSQL);

        if (followerLagCheckEnabled) {
          createCheckFollowerLagTask(currentNode, ServerType.TSERVER)
              .setSubTaskGroupType(SubTaskGroupType.StartingNodeProcesses);
        }
      }

      // Start yb-controller process
      if (universe.isYbcEnabled()) {
        createStartYbcTasks(nodeCollection)
            .setSubTaskGroupType(SubTaskGroupType.StartingNodeProcesses);

        // Wait for yb-controller to be responsive on each node.
        createWaitForYbcServerTask(nodeCollection)
            .setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);
      }

      // Update node state to running
      createSetNodeStateTask(currentNode, NodeDetails.NodeState.Live)
          .setSubTaskGroupType(SubTaskGroupType.StartingNode);

      if (startTserver) {
        // Add node to load balancer. Only tservers are load balancer targets.
        createManageLoadBalancerTasks(
            createLoadBalancerMap(
                universe.getUniverseDetails(),
                ImmutableList.of(cluster),
                null,
                ImmutableSet.of(currentNode)));
        // Update the DNS entry for this universe.
        createDnsManipulationTask(DnsManager.DnsCommandType.Edit, false, universe)
            .setSubTaskGroupType(SubTaskGroupType.StartingNode);
      }

      // Update the swamper target file.
      // It is required because the node could be removed from the swamper file
      // between the Stop/Start actions as Inactive.
      createSwamperTargetUpdateTask(false /* removeFile */);

      // The node may have lost its master while stopped; a master start rewrites it on its own.
      if (!startMaster && canHaveMaster) {
        queueOtelCollectorConfigRewrite(nodeCollection, false /* ignoreErrors */);
      }

      // Mark universe update success to true
      createMarkUniverseUpdateSuccessTasks().setSubTaskGroupType(SubTaskGroupType.StartingNode);

      getRunnableTask().runSubTasks();
    } catch (Throwable t) {
      log.error("Error executing task {}, error='{}'", getName(), t.getMessage(), t);
      throw t;
    } finally {
      unlockUniverseForUpdate();
    }
    log.info("Finished {} task.", getName());
  }
}
