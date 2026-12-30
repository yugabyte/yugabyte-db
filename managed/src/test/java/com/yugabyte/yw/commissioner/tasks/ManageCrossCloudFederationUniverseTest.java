// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks;

import static org.junit.Assert.assertEquals;

import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.NodeDetails.NodeState;
import com.yugabyte.yw.models.helpers.TaskType;
import org.junit.Test;

public class ManageCrossCloudFederationUniverseTest extends UniverseModifyBaseTest {

  @Test
  public void testDisableTearsDownANodeLeftToBeRemoved() throws InterruptedException {
    Universe universe = enableFederatedIam(defaultUniverse);
    String leftOver = universe.getNodes().iterator().next().nodeName;
    // As a failed edit leaves a node it was removing: still running, with its federation setup.
    universe =
        Universe.saveDetails(
            universe.getUniverseUUID(), u -> u.getNode(leftOver).state = NodeState.ToBeRemoved);
    ManageCrossCloudFederationUniverse.Params params =
        new ManageCrossCloudFederationUniverse.Params();
    params.setUniverseUUID(universe.getUniverseUUID());
    params.enabled = false;
    params.creatingUser = defaultUser;
    TaskInfo taskInfo =
        waitForTask(commissioner.submit(TaskType.ManageCrossCloudFederationUniverse, params));
    assertEquals(TaskInfo.State.Success, taskInfo.getTaskState());
    assertEquals(sortedNodeNames(universe.getNodes()), federatedNodeNames(taskInfo));
  }
}
