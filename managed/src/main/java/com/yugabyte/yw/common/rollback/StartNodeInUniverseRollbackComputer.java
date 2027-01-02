// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.rollback;

import static play.mvc.Http.Status.BAD_REQUEST;

import com.google.inject.Inject;
import com.yugabyte.yw.commissioner.tasks.params.NodeTaskParams;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.models.CustomerTask;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.NodeDetails.NodeState;
import com.yugabyte.yw.models.helpers.StateTransitionDetails;
import com.yugabyte.yw.models.helpers.TaskType;
import javax.inject.Singleton;
import play.libs.Json;

/**
 * Builds a {@link com.yugabyte.yw.commissioner.tasks.RollbackStartNodeInUniverse} submission for a
 * failed {@link TaskType#StartNodeInUniverse}. Gated behind {@code
 * yb.task.allow_start_node_rollback}.
 */
@Singleton
public class StartNodeInUniverseRollbackComputer implements TaskRollbackComputer {

  public static final TaskType ROLLBACK_TASK_TYPE = TaskType.RollbackStartNodeInUniverse;

  private final RuntimeConfGetter confGetter;

  @Inject
  public StartNodeInUniverseRollbackComputer(RuntimeConfGetter confGetter) {
    this.confGetter = confGetter;
  }

  @Override
  public boolean isEnabled() {
    return confGetter.getGlobalConf(GlobalConfKeys.allowStartNodeRollback);
  }

  @Override
  public TaskType rollbackTaskType() {
    return ROLLBACK_TASK_TYPE;
  }

  @Override
  public boolean requiresStateTransitionDetails() {
    return true;
  }

  @Override
  public RollbackSubmission compute(RollbackContext context) {
    if (!isEnabled()) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          "Rollback of StartNodeInUniverse tasks is not enabled. Set"
              + " yb.task.allow_start_node_rollback to enable it.");
    }
    NodeTaskParams params = Json.fromJson(context.getOldTaskParams(), NodeTaskParams.class);
    Universe universe = Universe.getOrBadRequest(params.getUniverseUUID());
    requireRollbackable(universe, params.nodeName);
    params.expectedUniverseVersion = -1;
    return new RollbackSubmission(
        ROLLBACK_TASK_TYPE,
        params,
        CustomerTask.TaskType.RollbackStartNodeInUniverse,
        false /* setPreviousTaskUUID */);
  }

  /** Returns the checkpoint of the failed start, or throws if it can't be rolled back. */
  public static StateTransitionDetails requireRollbackable(Universe universe, String nodeName) {
    StateTransitionDetails details = universe.getStateTransitionDetails();
    if (details == null) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          "Cannot roll back start node: state_transition_details is missing (no delta was captured"
              + " on freeze)");
    }
    details.requireRollbackable();
    details.requireRollbackSupported();
    // Start node also accepts a node in Starting, whose processes may have been serving before the
    // start. Only a node that was Stopped is known to be safe to stop again.
    boolean wasStopped =
        details.getBeforeUniverseDetails().nodeDetailsSet.stream()
            .anyMatch(n -> n.getNodeName().equals(nodeName) && n.state == NodeState.Stopped);
    if (!wasStopped) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          String.format(
              "Cannot roll back start node: node %s was not Stopped before the start", nodeName));
    }
    return details;
  }
}
