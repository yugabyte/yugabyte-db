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

import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.commissioner.ITask.Retryable;
import com.yugabyte.yw.commissioner.UpgradeTaskBase;
import com.yugabyte.yw.commissioner.UserTaskDetails.SubTaskGroupType;
import com.yugabyte.yw.commissioner.tasks.params.NodeTaskParams;
import com.yugabyte.yw.common.DnsManager;
import com.yugabyte.yw.common.NodeActionType;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.forms.NodeActionFormData;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.ClusterType;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.NodeDetails.MasterState;
import com.yugabyte.yw.models.helpers.NodeDetails.NodeState;
import java.util.Arrays;
import java.util.Collections;
import javax.inject.Inject;
import lombok.extern.slf4j.Slf4j;

// Allows the removal of a node from a universe. Ensures the task waits for the right set of
// server data move primitives. And stops using the underlying instance, though YW still owns it.

@Slf4j
@Retryable
public class RemoveNodeFromUniverse extends UniverseDefinitionTaskBase {

  private String replacementMasterName;

  @Inject
  protected RemoveNodeFromUniverse(BaseTaskDependencies baseTaskDependencies) {
    super(baseTaskDependencies);
  }

  @Override
  protected NodeTaskParams taskParams() {
    return (NodeTaskParams) taskParams;
  }

  private String findReplacementMasterIfApplicable(
      Universe universe, NodeDetails currentNode, boolean pickNewNode) {
    boolean startMasterOnRemoveNode =
        confGetter.getGlobalConf(GlobalConfKeys.startMasterOnRemoveNode);
    if (startMasterOnRemoveNode && NodeActionFormData.startMasterOnRemoveNode) {
      return super.findReplacementMaster(universe, currentNode, pickNewNode);
    }
    return null;
  }

  private NodeDetails runBasicChecks(Universe universe) {
    NodeDetails currentNode = universe.getNode(taskParams().nodeName);
    if (currentNode == null) {
      String msg = "No node " + taskParams().nodeName + " found in universe " + universe.getName();
      log.error(msg);
      throw new RuntimeException(msg);
    }

    if (isFirstTry()) {
      currentNode.validateActionOnState(NodeActionType.REMOVE);
    }
    return currentNode;
  }

  @Override
  public void validateParams(boolean isFirstTry) {
    super.validateParams(isFirstTry);
    runBasicChecks(getUniverse());
  }

  // Read Replica (ASYNC) clusters use asynchronous replication from the primary cluster and do
  // not participate in quorum-based tablet replication. Removing a Read Replica node therefore
  // does not require waiting for tablet/data movement off the node, nor does it need the
  // "safe to take down" check that is meant to protect primary-cluster RF guarantees.
  private boolean isReadReplicaNode(Universe universe, NodeDetails node) {
    if (node == null || node.placementUuid == null) {
      return false;
    }
    Cluster cluster = universe.getUniverseDetails().getClusterByUuid(node.placementUuid);
    return cluster != null && cluster.clusterType == ClusterType.ASYNC;
  }

  @Override
  protected void createPrecheckTasks(Universe universe) {
    // Check again after locking.
    NodeDetails currentNode = runBasicChecks(getUniverse());
    boolean isReadReplicaNode = isReadReplicaNode(universe, currentNode);
    boolean alwaysWaitForDataMove =
        confGetter.getConfForScope(getUniverse(), UniverseConfKeys.alwaysWaitForDataMove);
    if (alwaysWaitForDataMove && !isReadReplicaNode) {
      createCheckTabletsMovementAvailableTask(taskParams().nodeName);
    }
    addBasicPrecheckTasks();
    // Skip the "safe to take down" check for Read Replica nodes since RR tservers do not host
    // primary-cluster tablet replicas and their removal cannot violate primary RF.
    if (isFirstTry() && !isReadReplicaNode) {
      createCheckNodesAreSafeToTakeDownTask(
          Collections.singletonList(
              UpgradeTaskBase.MastersAndTservers.from(currentNode, currentNode.getAllProcesses())),
          null,
          false);
    }
    // Pick new only on first try.
    replacementMasterName = findReplacementMasterIfApplicable(universe, currentNode, isFirstTry());
    // YBA pushes the universe key to the replacement master it starts.
    if (replacementMasterName != null && checksUniverseKeyOnThisTry(universe)) {
      createCheckUniverseKeyInKmsTask(universe);
    }
  }

  private void freezeUniverseInTxn(Universe universe) {
    NodeDetails node = universe.getNode(taskParams().nodeName);
    if (node == null) {
      String msg = "No node " + taskParams().nodeName + " found in universe " + universe.getName();
      log.error(msg);
      throw new RuntimeException(msg);
    }
    if (node.isMaster) {
      if (replacementMasterName != null) {
        NodeDetails replacementMaster = universe.getNode(replacementMasterName);
        if (replacementMaster.masterState == null) {
          replacementMaster.masterState = MasterState.ToStart;
        }
      }
      node.masterState = MasterState.ToStop;
    }
  }

  @Override
  public void run() {
    log.info(
        "Started {} task for node {} in univ uuid={}",
        getName(),
        taskParams().nodeName,
        taskParams().getUniverseUUID());
    checkUniverseVersion();
    boolean alwaysWaitForDataMove =
        confGetter.getConfForScope(getUniverse(), UniverseConfKeys.alwaysWaitForDataMove);

    Universe universe =
        lockAndFreezeUniverseForUpdate(
            taskParams().expectedUniverseVersion, this::freezeUniverseInTxn);
    try {
      preTaskActions();
      NodeDetails currentNode = universe.getNode(taskParams().nodeName);
      taskParams().azUuid = currentNode.azUuid;
      taskParams().placementUuid = currentNode.placementUuid;

      Cluster currCluster =
          universe.getUniverseDetails().getClusterByUuid(taskParams().placementUuid);
      boolean isReadReplicaNode = isReadReplicaNode(universe, currentNode);
      boolean masterReachable = false;
      // Update Node State to being removed.
      createSetNodeStateTask(currentNode, NodeState.Removing)
          .setSubTaskGroupType(SubTaskGroupType.RemovingNode);

      // Mark the tserver as blacklisted on the master leader.
      createPlacementInfoTask(
              Collections.singleton(currentNode), universe.getUniverseDetails().clusters)
          .setSubTaskGroupType(SubTaskGroupType.WaitForDataMigration);

      // Read Replica tservers do not hold primary-cluster tablet replicas, so there is no data
      // to move off the node when it is being removed. Skip the wait-for-data-move step.
      if (alwaysWaitForDataMove && !isReadReplicaNode) {
        createWaitForDataMoveTask().setSubTaskGroupType(SubTaskGroupType.WaitForDataMigration);
      }

      // Remove node from load balancer.
      createManageLoadBalancerTasks(
          createLoadBalancerMap(
              universe.getUniverseDetails(),
              Arrays.asList(currCluster),
              Collections.singleton(currentNode),
              null));
      createStopServerTasks(
              Collections.singleton(currentNode),
              ServerType.TSERVER,
              params -> {
                params.isIgnoreError = true;
                params.deconfigure = true;
              })
          .setSubTaskGroupType(SubTaskGroupType.StoppingNodeProcesses);
      if (universe.isYbcEnabled()) {
        createStopYbControllerTasks(Collections.singleton(currentNode), true /*isIgnoreErrors*/)
            .setSubTaskGroupType(SubTaskGroupType.StoppingNodeProcesses);
      }
      masterReachable = isMasterAliveOnNode(currentNode, universe.getMasterAddresses());

      // Remove its tserver status in YBA DB.
      createUpdateNodeProcessTask(taskParams().nodeName, ServerType.TSERVER, false)
          .setSubTaskGroupType(SubTaskGroupType.StoppingNodeProcesses);

      // Create the master replacement tasks.
      createMasterReplacementTasks(
          universe,
          currentNode,
          () -> replacementMasterName == null ? null : universe.getNode(replacementMasterName),
          masterReachable,
          true /* ignore stop error */);

      // Update the DNS entry for this universe.
      createDnsManipulationTask(DnsManager.DnsCommandType.Edit, false, universe)
          .setSubTaskGroupType(SubTaskGroupType.RemovingNode);

      // Update Node State to Removed
      createSetNodeStateTask(currentNode, NodeState.Removed)
          .setSubTaskGroupType(SubTaskGroupType.RemovingNode);

      // Update the swamper target file.
      createSwamperTargetUpdateTask(false /* removeFile */);

      // Mark universe task state to success
      createMarkUniverseUpdateSuccessTasks().setSubTaskGroupType(SubTaskGroupType.RemovingNode);

      // Run all the tasks.
      getRunnableTask().runSubTasks();
    } catch (Throwable t) {
      log.error("Error executing task {} with error='{}'.", getName(), t.getMessage(), t);
      throw t;
    } finally {
      // Mark the update of the universe as done. This will allow future edits/updates to the
      // universe to happen.
      unlockUniverseForUpdate();
    }
    log.info("Finished {} task.", getName());
  }
}
