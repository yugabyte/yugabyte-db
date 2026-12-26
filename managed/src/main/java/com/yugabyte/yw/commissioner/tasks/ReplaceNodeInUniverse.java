// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks;

import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.commissioner.ITask.Abortable;
import com.yugabyte.yw.commissioner.ITask.CanRollback;
import com.yugabyte.yw.commissioner.ITask.Retryable;
import com.yugabyte.yw.commissioner.UpgradeTaskBase;
import com.yugabyte.yw.commissioner.UserTaskDetails.SubTaskGroupType;
import com.yugabyte.yw.commissioner.tasks.params.NodeTaskParams;
import com.yugabyte.yw.common.PlacementInfoUtil;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.NodeDetails;
import java.util.Collections;
import java.util.Set;
import java.util.stream.Collectors;
import javax.inject.Inject;
import lombok.extern.slf4j.Slf4j;

@Slf4j
@Abortable
@Retryable
@CanRollback
public class ReplaceNodeInUniverse extends EditUniverseTaskBase {

  @Inject
  protected ReplaceNodeInUniverse(BaseTaskDependencies baseTaskDependencies) {
    super(baseTaskDependencies);
  }

  @Override
  protected NodeTaskParams taskParams() {
    return (NodeTaskParams) taskParams;
  }

  @Override
  public void validateParams(boolean isFirstTry) {
    super.validateParams(isFirstTry);
  }

  @Override
  protected void createPrecheckTasks(Universe universe) {
    addBasicPrecheckTasks();
    if (isFirstTry()) {
      NodeDetails currentNode = universe.getNode(taskParams().nodeName);
      if (currentNode == null) {
        String msg =
            "No node " + taskParams().nodeName + " found in universe " + universe.getName();
        log.error(msg);
        throw new RuntimeException(msg);
      }
      createCheckNodesAreSafeToTakeDownTask(
          Collections.singletonList(
              UpgradeTaskBase.MastersAndTservers.from(currentNode, currentNode.getAllProcesses())),
          null,
          false);

      // Generate new nodeDetails from existing node.
      NodeDetails newNode = PlacementInfoUtil.createToBeAddedNode(universe, currentNode);
      // Set the replacement node to toBeRemoved state.
      setToBeRemovedState(currentNode);

      // Add the new nodeDetails to the universe.
      taskParams().nodeDetailsSet.add(newNode);

      configureTaskParams(universe, true /* moveMastersFirst */);
    }
    createCheckUniverseKeyForAddedMasters(universe);
    createComprehensivePrecheckTasks(universe);
  }

  @Override
  protected void freezeUniverseInTxn(Universe universe) {
    // Set before the parent persists the task params, so that a retry resolves the same cluster.
    NodeDetails currentNode = universe.getNode(taskParams().nodeName);
    taskParams().azUuid = currentNode.azUuid;
    taskParams().placementUuid = currentNode.placementUuid;
    super.freezeUniverseInTxn(universe);
  }

  @Override
  public void run() {
    if (maybeRunOnlyPrechecks()) {
      return;
    }
    log.info("Started {} task for uuid={}", getName(), taskParams().getUniverseUUID());
    checkUniverseVersion();
    String errorString = null;
    Universe universe = null;

    try {
      universe =
          lockAndFreezeUniverseForUpdate(
              taskParams().expectedUniverseVersion, this::freezeUniverseInTxn);
      // On retry, the current node may already be removed from the universe
      //   but task may have failed after destroy subtask, hence need to find by taskParams.
      Cluster taskParamsCluster = universe.getCluster(taskParams().placementUuid);
      log.debug(
          "Replacing node: {} in cluster: {} for universe: {}",
          taskParams().nodeName,
          taskParamsCluster.uuid,
          universe.getUniverseUUID());
      Set<NodeDetails> addedMasters = getAddedMasters();
      Set<NodeDetails> removedMasters = getRemovedMasters();

      // Update the cluster in memory.
      universe
          .getUniverseDetails()
          .upsertCluster(
              taskParamsCluster.userIntent,
              taskParamsCluster.getPartitions(),
              taskParamsCluster.placementInfo,
              taskParamsCluster.uuid);

      // Replace with new node.
      editCluster(
          universe,
          taskParams().clusters,
          taskParamsCluster,
          getNodesInCluster(taskParamsCluster.uuid, addedMasters),
          getNodesInCluster(taskParamsCluster.uuid, removedMasters),
          node -> true /* force */,
          true /* moveMastersFirst */);

      createUpdateUniverseIntentTask(taskParamsCluster);

      // Wait for the master leader to hear from all tservers.
      // NOTE: Universe expansion will fail in the master leader failover scenario - if a node
      // is down externally for >15 minutes and the master leader then marks the node down for
      // real. Then that down TServer will timeout this task and universe expansion will fail.
      createWaitForTServerHeartBeatsTask().setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);

      // Configure cross-cloud federated IAM on the cluster's nodes (so the replacement is set up)
      // only if the universe is already federated.
      if (isUniverseFederationConfigured()) {
        // The replaced node is gone from the universe by the time this runs.
        createConfigureCloudFederationTasks(
            taskParamsCluster.userIntent,
            taskParams().getNodesInCluster(taskParamsCluster.uuid).stream()
                .filter(n -> n.state != NodeDetails.NodeState.ToBeRemoved)
                .collect(Collectors.toList()),
            true);
      }

      // Marks the update of this universe as a success only if all the tasks before it succeeded.
      createMarkUniverseUpdateSuccessTasks()
          .setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);
      // Run all the tasks.
      getRunnableTask().runSubTasks();
    } catch (Throwable t) {
      errorString = t.getMessage();
      log.error("Error executing task {} with error='{}'.", getName(), t.getMessage(), t);
      throw t;
    } finally {
      releaseReservedNodes();
      // Mark the update of the universe as done. This will allow future edits/updates to the
      // universe to happen.
      unlockUniverseForUpdate(taskParams().getUniverseUUID(), errorString);
      log.info("Finished {} task.", getName());
    }
  }
}
