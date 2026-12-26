// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks;

import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.commissioner.ITask.Abortable;
import com.yugabyte.yw.commissioner.ITask.CanRollback;
import com.yugabyte.yw.commissioner.ITask.Retryable;
import com.yugabyte.yw.commissioner.tasks.params.NodeTaskParams;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.NodeDetails;
import java.util.Set;
import javax.inject.Inject;
import lombok.extern.slf4j.Slf4j;

/**
 * Rolls back a failed {@link ReplaceNodeInUniverse} until its masters start moving: destroys the
 * new node and returns the replaced node to its state from before the replace. A replace runs the
 * same steps as an edit up to there, so everything else is {@link RollbackEditUniverse}.
 *
 * <p>The replaced node is often down, so no step may depend on it being reachable.
 */
@Slf4j
@Abortable
@Retryable
@CanRollback(enabled = false)
public class RollbackReplaceNodeInUniverse extends RollbackEditUniverse {

  @Inject
  protected RollbackReplaceNodeInUniverse(BaseTaskDependencies baseTaskDependencies) {
    super(baseTaskDependencies);
  }

  @Override
  protected NodeTaskParams taskParams() {
    return (NodeTaskParams) taskParams;
  }

  @Override
  protected void createPrecheckTasks(Universe universe) {
    super.createPrecheckTasks(universe);
    // The cluster consistency check skips the new node, so it wouldn't notice one that serves data.
    Set<NodeDetails> addedNodes = collectAddedNodesToDestroy(universe, before);
    if (!addedNodes.isEmpty()) {
      createCheckNodeSafeToDeleteTasks(universe, addedNodes);
    }
  }
}
