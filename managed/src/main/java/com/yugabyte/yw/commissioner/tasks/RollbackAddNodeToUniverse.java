// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks;

import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.commissioner.ITask.Abortable;
import com.yugabyte.yw.commissioner.ITask.CanRollback;
import com.yugabyte.yw.commissioner.ITask.Retryable;
import com.yugabyte.yw.commissioner.UserTaskDetails.SubTaskGroupType;
import com.yugabyte.yw.commissioner.tasks.params.NodeTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.NodeDetails.NodeState;
import com.yugabyte.yw.models.helpers.StateTransitionDetails;
import java.util.Collections;
import java.util.Objects;
import java.util.Set;
import javax.inject.Inject;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.lang3.StringUtils;

/**
 * Rolls back a failed {@link AddNodeToUniverse} within the safe window by stopping/deconfiguring
 * processes on the re-added node, destroying the VM when the add creates a new one for the node's
 * starting state (see {@link #addCreatesNewInstance}), restoring {@code universe_details_json} from
 * {@code state_transition_details}, and regenerating swamper targets.
 *
 * <p>Prechecks run {@code CheckClusterConsistency} with the adding node name in {@code
 * skipMayBeRunning}. Full {@link #addBasicPrecheckTasks()} is skipped. Feature flag is enforced by
 * {@code AddNodeToUniverseRollbackComputer} before submit.
 */
@Slf4j
@Abortable
@Retryable
@CanRollback(enabled = false)
public class RollbackAddNodeToUniverse extends UniverseDefinitionTaskBase {

  private StateTransitionDetails stateTransitionDetails;
  private UniverseDefinitionTaskParams before;

  @Inject
  protected RollbackAddNodeToUniverse(BaseTaskDependencies baseTaskDependencies) {
    super(baseTaskDependencies);
  }

  @Override
  protected NodeTaskParams taskParams() {
    return (NodeTaskParams) taskParams;
  }

  /**
   * Preserve the failed {@link AddNodeToUniverse} delta. Re-capturing on freeze would overwrite it.
   */
  @Override
  protected boolean shouldCaptureStateTransitionDelta() {
    return false;
  }

  @Override
  protected void createPrecheckTasks(Universe universe) {
    super.createPrecheckTasks(universe);
    StateTransitionDetails details = universe.getStateTransitionDetails();
    if (details == null) {
      details = new StateTransitionDetails();
    }
    details.requireRollbackable();
    confirmMasterServerBlacklistReadable(universe);
    stateTransitionDetails = details;
    before = details.getBeforeUniverseDetails();
    Set<String> skipMaybeRunning =
        taskParams().nodeName == null ? Set.of() : Collections.singleton(taskParams().nodeName);
    verifyClustersConsistency(skipMaybeRunning);
  }

  @Override
  public void run() {
    log.info("Running {}", getName());
    Universe universe = null;
    String errorMessage = null;
    try {
      if (maybeRunOnlyPrechecks()) {
        return;
      }

      taskParams().expectedUniverseVersion = -1;
      universe =
          lockAndFreezeUniverseForUpdate(
              taskParams().expectedUniverseVersion, null /* Txn callback */);

      NodeDetails currentNode = universe.getNode(taskParams().nodeName);
      if (currentNode == null) {
        throw new IllegalStateException(
            "Node " + taskParams().nodeName + " not found in universe " + universe.getName());
      }
      NodeDetails beforeNode =
          before.nodeDetailsSet == null
              ? null
              : before.nodeDetailsSet.stream()
                  .filter(n -> Objects.equals(taskParams().nodeName, n.getNodeName()))
                  .findFirst()
                  .orElse(null);
      if (beforeNode == null) {
        throw new IllegalStateException(
            "Node " + taskParams().nodeName + " not found in before universe details");
      }
      boolean addCreatesNewInstance = addCreatesNewInstance(universe, beforeNode);
      Set<NodeDetails> nodeSet = Collections.singleton(currentNode);

      // Process cleanup: stop with deconfigure so leftover conf cannot be started by hand.
      if (universe.isYbcEnabled()) {
        createStopYbControllerTasks(nodeSet, true /* isIgnoreError */)
            .setSubTaskGroupType(SubTaskGroupType.StoppingNodeProcesses);
      }
      createStopServerTasks(
              nodeSet,
              ServerType.TSERVER,
              params -> {
                params.isIgnoreError = true;
                params.deconfigure = true;
              })
          .setSubTaskGroupType(SubTaskGroupType.StoppingNodeProcesses);
      createStopServerTasks(
              nodeSet,
              ServerType.MASTER,
              params -> {
                params.isIgnoreError = true;
                params.deconfigure = true;
              })
          .setSubTaskGroupType(SubTaskGroupType.StoppingNodeProcesses);

      if (addCreatesNewInstance) {
        log.info(
            "RollbackAddNodeToUniverse for {}: destroying the instance of node {}, which the add"
                + " creates from its starting state {}",
            universe.getUniverseUUID(),
            taskParams().nodeName,
            beforeNode.state);
        createSetNodeStateTask(currentNode, NodeState.Terminating)
            .setSubTaskGroupType(SubTaskGroupType.ReleasingInstance);
        createDestroyServerTasks(
                universe,
                nodeSet,
                forceDestroyOnlyOnOnprem(universe),
                false /* deleteNode */,
                true /* deleteRootVolumes */,
                true /* skipDestroyPrecheck */)
            .setSubTaskGroupType(SubTaskGroupType.ReleasingInstance);
        // Match Release: clear blacklist for the IP that Add may have registered.
        // No tserver registry removal here, unlike Release: rollback is allowed only before the
        // add starts this tserver, so it never registered. An entry left by the node's earlier
        // tserver, before it was released, is removed by the release.
        if (currentNode.cloudInfo != null
            && StringUtils.isNotBlank(currentNode.cloudInfo.private_ip)) {
          createModifyBlackListTask(
                  null /* addNodes */, nodeSet /* removeNodes */, false /* isLeaderBlacklist */)
              .setSubTaskGroupType(SubTaskGroupType.ReleasingInstance);
        }
      } else {
        log.info(
            "RollbackAddNodeToUniverse for {}: keeping the existing instance for node {} (was {},"
                + " stop + deconfigure only)",
            universe.getUniverseUUID(),
            taskParams().nodeName,
            beforeNode.state);
      }

      createRestoreUniverseDetailsFromDeltaTask(stateTransitionDetails)
          .setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);
      createSwamperTargetUpdateTask(false /* removeFile */);
      createMarkUniverseUpdateSuccessTasks()
          .setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);
      getRunnableTask().runSubTasks();
    } catch (Throwable t) {
      errorMessage = t.getMessage();
      log.error("Error executing task {} with error='{}'.", getName(), t.getMessage(), t);
      throw t;
    } finally {
      releaseReservedNodes();
      if (universe != null) {
        unlockUniverseForUpdate(taskParams().getUniverseUUID(), errorMessage);
      }
    }
    log.info("Finished {} task.", getName());
  }

  /**
   * Whether the add creates a new instance for the node, so rollback destroys whatever instance the
   * node has. Decided from the node's state before the add, not from how far the add got. A
   * Decommissioned node has none, so the add creates one. On a public cloud a node in ToBeAdded or
   * Adding also gets a new VM: createCreateNodeTasks destroys an Adding node's leftover instance,
   * which can't be trusted, and creates again. Any other state keeps the instance it already had.
   */
  private static boolean addCreatesNewInstance(Universe universe, NodeDetails beforeNode) {
    if (beforeNode.state == NodeState.Decommissioned) {
      return true;
    }
    return (beforeNode.state == NodeState.ToBeAdded || beforeNode.state == NodeState.Adding)
        && isCloudInstanceNode(universe, beforeNode);
  }
}
