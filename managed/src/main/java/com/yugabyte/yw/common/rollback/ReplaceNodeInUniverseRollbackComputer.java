// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.rollback;

import static play.mvc.Http.Status.BAD_REQUEST;

import com.yugabyte.yw.commissioner.tasks.params.NodeTaskParams;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.models.CustomerTask;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.StateTransitionDetails;
import com.yugabyte.yw.models.helpers.TaskType;
import javax.inject.Inject;
import javax.inject.Singleton;
import play.libs.Json;

/**
 * Builds a {@link com.yugabyte.yw.commissioner.tasks.RollbackReplaceNodeInUniverse} submission for
 * a failed {@link TaskType#ReplaceNodeInUniverse}. Gated behind {@code
 * yb.task.allow_replace_node_rollback}.
 */
@Singleton
public class ReplaceNodeInUniverseRollbackComputer implements TaskRollbackComputer {

  public static final TaskType ROLLBACK_TASK_TYPE = TaskType.RollbackReplaceNodeInUniverse;

  private final RuntimeConfGetter confGetter;

  @Inject
  public ReplaceNodeInUniverseRollbackComputer(RuntimeConfGetter confGetter) {
    this.confGetter = confGetter;
  }

  @Override
  public boolean isEnabled() {
    return confGetter.getGlobalConf(GlobalConfKeys.allowReplaceNodeRollback);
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
          "Rollback of ReplaceNodeInUniverse tasks is not enabled. Set"
              + " yb.task.allow_replace_node_rollback to enable it.");
    }
    NodeTaskParams params = Json.fromJson(context.getOldTaskParams(), NodeTaskParams.class);
    Universe universe = Universe.getOrBadRequest(params.getUniverseUUID());
    StateTransitionDetails details = universe.getStateTransitionDetails();
    if (details == null) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          "Cannot roll back replace node: state_transition_details is missing (no delta was"
              + " captured on freeze)");
    }
    details.requireRollbackable();
    details.requireRollbackSupported();
    params.expectedUniverseVersion = -1;
    return new RollbackSubmission(
        ROLLBACK_TASK_TYPE,
        params,
        CustomerTask.TaskType.RollbackReplaceNodeInUniverse,
        false /* setPreviousTaskUUID */);
  }
}
