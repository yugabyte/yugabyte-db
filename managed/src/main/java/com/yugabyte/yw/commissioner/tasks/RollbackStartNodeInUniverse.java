// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks;

import static play.mvc.Http.Status.BAD_REQUEST;

import com.google.common.collect.ImmutableList;
import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.commissioner.ITask.Abortable;
import com.yugabyte.yw.commissioner.ITask.CanRollback;
import com.yugabyte.yw.commissioner.ITask.Retryable;
import com.yugabyte.yw.commissioner.UpgradeTaskBase.MastersAndTservers;
import com.yugabyte.yw.commissioner.UserTaskDetails.SubTaskGroupType;
import com.yugabyte.yw.commissioner.tasks.params.NodeTaskParams;
import com.yugabyte.yw.common.DnsManager;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.rollback.StartNodeInUniverseRollbackComputer;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.NodeDetails.NodeState;
import com.yugabyte.yw.models.helpers.StateTransitionDetails;
import java.util.Collections;
import java.util.List;
import java.util.Set;
import javax.inject.Inject;
import lombok.extern.slf4j.Slf4j;

/**
 * Rolls back a failed {@link StartNodeInUniverse}: stops whatever it started and returns the node
 * to Stopped, from where it can be started again, reprovisioned or replaced.
 *
 * <p>It doesn't reuse {@link StopNodeInUniverse}, which may move a master to another node and whose
 * prechecks expect a healthy node. A master the failed start brought up never joined the quorum:
 * the join ends the rollback-safe window.
 */
@Slf4j
@Abortable
@Retryable
@CanRollback(enabled = false)
public class RollbackStartNodeInUniverse extends UniverseDefinitionTaskBase {

  private StateTransitionDetails stateTransitionDetails;
  private boolean tserverAlive;

  @Inject
  protected RollbackStartNodeInUniverse(BaseTaskDependencies baseTaskDependencies) {
    super(baseTaskDependencies);
  }

  @Override
  protected NodeTaskParams taskParams() {
    return (NodeTaskParams) taskParams;
  }

  /** Keeps the failed start's checkpoint, which this task restores. */
  @Override
  protected boolean shouldCaptureStateTransitionDelta() {
    return false;
  }

  @Override
  protected void createPrecheckTasks(Universe universe) {
    super.createPrecheckTasks(universe);
    String nodeName = taskParams().nodeName;
    stateTransitionDetails =
        StartNodeInUniverseRollbackComputer.requireRollbackable(universe, nodeName);
    NodeDetails currentNode = universe.getNodeOrBadRequest(nodeName);
    taskParams().azUuid = currentNode.azUuid;
    taskParams().placementUuid = currentNode.placementUuid;
    if (nodeInMasterConfig(universe, currentNode)) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          String.format(
              "Cannot roll back start node: the master on node %s is in the master quorum",
              nodeName));
    }
    verifyClustersConsistency(Set.of(nodeName));
    // YBA may be cut off from a tserver that still serves, so also ask the master. It keeps a dead
    // tserver in its live list for tserver_unresponsive_timeout_ms (60s by default), so a rollback
    // right after the node goes down may be refused until that passes.
    tserverAlive =
        isTserverAliveOnNode(currentNode, universe.getMasterAddresses())
            || getLiveTserverNodes(universe).stream().anyMatch(n -> n.nodeName.equals(nodeName));
    if (tserverAlive) {
      // Marking the node Stopped would hide a serving tserver that YBA can't stop.
      createCheckNodeCommandExecutionTasks(List.of(currentNode));
      // The tserver may have caught up and be needed for quorum if another node went down since.
      createCheckNodesAreSafeToTakeDownTask(
          List.of(MastersAndTservers.from(currentNode, Set.of(ServerType.TSERVER))),
          null /* targetSoftwareVersion */,
          false /* fallbackToSingleSplits */);
    }
  }

  @Override
  public void run() {
    if (maybeRunOnlyPrechecks()) {
      return;
    }
    log.info(
        "Started {} task for node {} in universe {}",
        getName(),
        taskParams().nodeName,
        taskParams().getUniverseUUID());
    checkUniverseVersion();
    Universe universe =
        lockAndFreezeUniverseForUpdate(
            taskParams().expectedUniverseVersion, null /* Txn callback */);
    String errorMessage = null;
    try {
      preTaskActions();
      NodeDetails currentNode = universe.getNode(taskParams().nodeName);
      Cluster cluster = universe.getCluster(currentNode.placementUuid);
      Set<NodeDetails> nodeSet = Collections.singleton(currentNode);

      createSetNodeStateTask(currentNode, NodeState.Stopping)
          .setSubTaskGroupType(SubTaskGroupType.StoppingNodeProcesses);

      // An imported universe can have master-only nodes without dedicatedNodes. The start brings up
      // a tserver on those too.
      if (!cluster.userIntent.dedicatedNodes || currentNode.dedicatedTo != ServerType.MASTER) {
        createDnsManipulationTask(
                DnsManager.DnsCommandType.Edit,
                false /* isForceDelete */,
                universe,
                Collections.singleton(currentNode.cloudInfo.private_ip))
            .setSubTaskGroupType(SubTaskGroupType.StoppingNode);
        if (tserverAlive) {
          addLeaderBlackListIfAvailable(nodeSet, SubTaskGroupType.StoppingNodeProcesses);
        }
        createManageLoadBalancerTasks(
            createLoadBalancerMap(
                universe.getUniverseDetails(), ImmutableList.of(cluster), nodeSet, null));
        createStopTasks(nodeSet, ServerType.TSERVER);
        // Also after an earlier attempt that failed with the node still blacklisted.
        removeFromLeaderBlackListIfAvailable(nodeSet, SubTaskGroupType.StoppingNodeProcesses);
      }
      if (universe.isYbcEnabled()) {
        createStopTasks(nodeSet, ServerType.CONTROLLER);
      }
      if (currentNode.isMaster || currentNode.masterState != null) {
        createStopTasks(nodeSet, ServerType.MASTER);
      }

      createRestoreUniverseDetailsFromDeltaTask(stateTransitionDetails)
          .setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);
      createSwamperTargetUpdateTask(false /* removeFile */);
      createMarkUniverseUpdateSuccessTasks().setSubTaskGroupType(SubTaskGroupType.StoppingNode);

      getRunnableTask().runSubTasks();
    } catch (Throwable t) {
      errorMessage = t.getMessage();
      log.error("Error executing task {} with error='{}'.", getName(), t.getMessage(), t);
      throw t;
    } finally {
      unlockUniverseForUpdate(taskParams().getUniverseUUID(), errorMessage);
    }
    log.info("Finished {} task.", getName());
  }

  /**
   * Best effort unless the tserver is serving: the node may be unreachable or broken, and a stop
   * that must succeed there would leave the universe locked.
   *
   * <p>A server that couldn't be stopped comes back with the node. The next start stops such a
   * master, unless yb.universe.allow_disable_master_on_non_master_node_subtask is off. A tserver,
   * left only by a start without a master, rejoins the cluster: health checks and the cluster state
   * check of most tasks report it until the node is started again.
   */
  private void createStopTasks(Set<NodeDetails> nodes, ServerType serverType) {
    createStopServerTasks(
            nodes,
            serverType,
            params -> {
              params.isIgnoreError = !tserverAlive;
              params.deconfigure = serverType != ServerType.CONTROLLER;
            })
        .setSubTaskGroupType(SubTaskGroupType.StoppingNodeProcesses);
  }
}
