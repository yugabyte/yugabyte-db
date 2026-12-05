// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.fail;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.doAnswer;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.when;

import com.fasterxml.jackson.databind.node.ObjectNode;
import com.yugabyte.yw.commissioner.tasks.params.NodeTaskParams;
import com.yugabyte.yw.commissioner.tasks.subtasks.CheckDuplicateInstance;
import com.yugabyte.yw.common.NodeManager.NodeCommandType;
import com.yugabyte.yw.common.ShellResponse;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.controllers.UniverseControllerRequestBinder;
import com.yugabyte.yw.models.CustomerTask;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.TaskType;
import java.util.UUID;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.mockito.junit.MockitoJUnitRunner;
import org.yb.client.ListTabletServersResponse;
import play.libs.Json;

@RunWith(MockitoJUnitRunner.class)
public class ReplaceNodeInUniverseTest extends UniverseModifyBaseTest {

  @Override
  @Before
  public void setUp() {
    super.setUp();
    factory
        .forUniverse(defaultUniverse)
        .setValue(UniverseConfKeys.enableComprehensivePrechecks.getKey(), "false");
    mockCommonForEditUniverseBasedTasks(defaultUniverse);
    doAnswer(
            invocation -> {
              if (invocation.getArgument(1) instanceof CheckDuplicateInstance.Params) {
                CheckDuplicateInstance.Params params =
                    (CheckDuplicateInstance.Params) invocation.getArgument(1);
                if (params.nodeState == NodeDetails.NodeState.ToBeAdded) {
                  return ShellResponse.create(0, "[]");
                }
              }
              // For the rest of the List commands.
              ObjectNode obj = Json.newObject();
              obj.put("private_ip", "10.20.30.40");
              ShellResponse shellResponse = new ShellResponse();
              shellResponse.code = 0;
              shellResponse.message = obj.toString();
              return shellResponse;
            })
        .when(mockNodeManager)
        .nodeCommand(eq(NodeCommandType.List), any());
    try {
      ListTabletServersResponse mockListTabletServersResponse =
          mock(ListTabletServersResponse.class);
      when(mockListTabletServersResponse.getTabletServersCount()).thenReturn(10);
      when(mockClient.listTabletServers()).thenReturn(mockListTabletServersResponse);
      setCheckNodesAreSafeToTakeDown(mockClient);
    } catch (Exception e) {
      fail(e.getMessage());
    }
  }

  @Test
  public void testReplaceNodeInUniverseRetries() {
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
    factory
        .forUniverse(defaultUniverse)
        .setValue("yb.checks.node_disk_size.target_usage_percentage", "0");

    NodeTaskParams taskParams =
        UniverseControllerRequestBinder.deepCopy(
            defaultUniverse.getUniverseDetails(), NodeTaskParams.class);
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    taskParams.expectedUniverseVersion = -1;
    NodeDetails nodeDetails =
        defaultUniverse.getNodes().stream()
            .filter(n -> n.isMaster)
            .findFirst()
            .orElseThrow(() -> new RuntimeException("No master node found in universe"));
    taskParams.nodeName = nodeDetails.getNodeName();
    taskParams.creatingUser = defaultUser;
    super.verifyTaskRetries(
        defaultCustomer,
        CustomerTask.TaskType.Replace,
        CustomerTask.TargetType.Node,
        taskParams.getUniverseUUID(),
        TaskType.ReplaceNodeInUniverse,
        taskParams);
    checkUniverseNodesStates(taskParams.getUniverseUUID());
  }

  @Test
  public void testReplaceNodePersistsPlacementForRetry() throws InterruptedException {
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
    factory
        .forUniverse(defaultUniverse)
        .setValue("yb.checks.node_disk_size.target_usage_percentage", "0");

    NodeTaskParams taskParams =
        UniverseControllerRequestBinder.deepCopy(
            defaultUniverse.getUniverseDetails(), NodeTaskParams.class);
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    taskParams.expectedUniverseVersion = -1;
    NodeDetails nodeDetails = defaultUniverse.getNodes().iterator().next();
    taskParams.nodeName = nodeDetails.getNodeName();
    taskParams.creatingUser = defaultUser;
    UUID taskUUID = commissioner.submit(TaskType.ReplaceNodeInUniverse, taskParams);
    waitForTask(taskUUID);
    // A retry rebuilds the params from the persisted ones, and resolves the cluster from them.
    TaskInfo taskInfo = TaskInfo.getOrBadRequest(taskUUID);
    assertEquals(
        nodeDetails.placementUuid.toString(),
        taskInfo.getTaskParams().get("placementUuid").asText());
    assertEquals(nodeDetails.azUuid.toString(), taskInfo.getTaskParams().get("azUuid").asText());
  }

  // Replacing a master node starts a new master, which gets the universe key from YBA.
  @Test
  public void testReplaceMasterNodeFailsKmsCheckBeforeChange() throws InterruptedException {
    setUpUniverseKeyInKms(defaultUniverse.getUniverseUUID(), false /* kmsWorks */);
    NodeTaskParams taskParams =
        UniverseControllerRequestBinder.deepCopy(
            defaultUniverse.getUniverseDetails(), NodeTaskParams.class);
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    taskParams.expectedUniverseVersion = -1;
    taskParams.nodeName =
        defaultUniverse.getNodes().stream().filter(n -> n.isMaster).findFirst().get().getNodeName();
    taskParams.creatingUser = defaultUser;
    TaskInfo taskInfo =
        waitForTask(commissioner.submit(TaskType.ReplaceNodeInUniverse, taskParams));
    assertEquals(TaskInfo.State.Failure, taskInfo.getTaskState());
    assertKmsCheckFailed(taskInfo);
    assertFalse(
        Universe.getOrBadRequest(defaultUniverse.getUniverseUUID())
            .getUniverseDetails()
            .updateInProgress);
  }

  @Test
  public void testFederatedReplaceNodeSkipsTheReplacedNode() throws InterruptedException {
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
    factory
        .forUniverse(defaultUniverse)
        .setValue("yb.checks.node_disk_size.target_usage_percentage", "0");
    Universe universe = enableFederatedIam(defaultUniverse);
    NodeTaskParams taskParams =
        UniverseControllerRequestBinder.deepCopy(
            universe.getUniverseDetails(), NodeTaskParams.class);
    taskParams.setUniverseUUID(universe.getUniverseUUID());
    taskParams.expectedUniverseVersion = -1;
    NodeDetails replaced =
        universe.getNodes().stream().filter(n -> n.isMaster).findFirst().orElseThrow();
    taskParams.nodeName = replaced.getNodeName();
    taskParams.creatingUser = defaultUser;
    TaskInfo taskInfo =
        waitForTask(commissioner.submit(TaskType.ReplaceNodeInUniverse, taskParams));
    assertEquals(TaskInfo.State.Success, taskInfo.getTaskState());
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertEquals(
        sortedNodeNames(universe.getNodesInCluster(replaced.placementUuid)),
        federatedNodeNames(taskInfo));
  }
}
