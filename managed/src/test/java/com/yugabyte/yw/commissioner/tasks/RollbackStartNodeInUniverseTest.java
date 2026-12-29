// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks;

import static com.yugabyte.yw.models.TaskInfo.State.Aborted;
import static com.yugabyte.yw.models.TaskInfo.State.Failure;
import static com.yugabyte.yw.models.TaskInfo.State.Success;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNotNull;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyLong;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.doReturn;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.when;

import com.fasterxml.jackson.databind.JsonNode;
import com.yugabyte.yw.commissioner.Commissioner;
import com.yugabyte.yw.commissioner.tasks.UniverseTaskBase.ServerType;
import com.yugabyte.yw.commissioner.tasks.params.NodeTaskParams;
import com.yugabyte.yw.common.NodeManager;
import com.yugabyte.yw.common.NodeUniverseContext;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.ShellResponse;
import com.yugabyte.yw.common.TestUtils;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.common.config.impl.SettableRuntimeConfigFactory;
import com.yugabyte.yw.controllers.UniverseControllerRequestBinder;
import com.yugabyte.yw.models.CustomerTask;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.NodeDetails.NodeState;
import com.yugabyte.yw.models.helpers.TaskType;
import java.util.Collection;
import java.util.List;
import java.util.UUID;
import java.util.stream.Collectors;
import org.junit.Before;
import org.junit.Test;
import org.yb.client.AreNodesSafeToTakeDownResponse;
import org.yb.client.GetLoadMovePercentResponse;
import play.libs.Json;

/** Tests of {@link RollbackStartNodeInUniverse}, submitted through the rollback API's manager. */
public class RollbackStartNodeInUniverseTest extends UniverseModifyBaseTest {

  private static final String NODE_NAME = "host-n1";

  private SettableRuntimeConfigFactory factory;

  @Override
  @Before
  public void setUp() {
    super.setUp();
    factory = app.injector().instanceOf(SettableRuntimeConfigFactory.class);
    factory.globalRuntimeConf().setValue("yb.task.allow_start_node_rollback", "true");
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
    TestUtils.setFakeHttpContext(defaultUser);
  }

  /** Stops host-n1. Starting it brings up a master only if {@code masterMissing}. */
  private Universe stopNode(boolean masterMissing) {
    Universe universe =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> {
              if (!masterMissing) {
                NodeDetails replacement =
                    Json.fromJson(Json.toJson(u.getNode("host-n3")), NodeDetails.class);
                replacement.nodeUuid = UUID.randomUUID();
                replacement.nodeName = "host-n4";
                replacement.nodeIdx = 4;
                replacement.cloudInfo.private_ip = "10.0.0.4";
                replacement.isMaster = true;
                u.getUniverseDetails().nodeDetailsSet.add(replacement);
              }
              NodeDetails node = u.getNode(NODE_NAME);
              node.state = NodeState.Stopped;
              node.isMaster = false;
              node.isTserver = false;
            });
    mockCommonForEditUniverseBasedTasks(universe);
    setCheckNodesAreSafeToTakeDown(mockClient);
    try {
      when(mockClient.getLeaderBlacklistCompletion())
          .thenReturn(new GetLoadMovePercentResponse(0, "", 100.0, 0, 0, null));
    } catch (Exception e) {
      throw new RuntimeException(e);
    }
    return universe;
  }

  private Universe dedicateNodes(ServerType stoppedNodeType) {
    return Universe.saveDetails(
        defaultUniverse.getUniverseUUID(),
        u -> {
          u.getUniverseDetails().getPrimaryCluster().userIntent.dedicatedNodes = true;
          u.getNodes().forEach(n -> n.dedicatedTo = ServerType.MASTER);
          u.getNode(NODE_NAME).dedicatedTo = stoppedNodeType;
        });
  }

  private Universe reload() {
    return Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
  }

  private void setServersAlive(boolean alive) {
    when(mockClient.waitForServer(any(), anyLong())).thenReturn(alive);
    setTserverInLiveList(alive);
  }

  private void setTserverInLiveList(boolean live) {
    Universe universe = reload();
    if (!live) {
      universe.getUniverseDetails().nodeDetailsSet.removeIf(n -> n.nodeName.equals(NODE_NAME));
    }
    setMockLiveTabletServers(mockClient, universe);
  }

  private void setNodeCommandsWork(boolean work) {
    ShellResponse failure =
        ShellResponse.create(ShellResponse.ERROR_CODE_GENERIC_ERROR, "timed out");
    doReturn(work ? dummyShellResponse : failure)
        .when(mockNodeManager)
        .nodeCommand(eq(NodeManager.NodeCommandType.Control), any());
    mockCommandExecution(
        work ? ShellResponse.create(0, "Command output:\ncommand-execution-test") : failure);
  }

  private void mockCommandExecution(ShellResponse response) {
    doReturn(response)
        .when(mockNodeUniverseManager)
        .runCommand(any(NodeUniverseContext.class), eq(List.of("echo", "command-execution-test")));
  }

  private UUID submitPausedStart() throws InterruptedException {
    // Built as NodeInstanceController does.
    NodeTaskParams params =
        UniverseControllerRequestBinder.deepCopy(
            reload().getUniverseDetails(), NodeTaskParams.class);
    params.setUniverseUUID(defaultUniverse.getUniverseUUID());
    params.expectedUniverseVersion = -1;
    params.nodeName = NODE_NAME;
    setPausePosition(0);
    UUID taskUuid = commissioner.submit(TaskType.StartNodeInUniverse, params);
    CustomerTask.create(
        defaultCustomer,
        defaultUniverse.getUniverseUUID(),
        taskUuid,
        CustomerTask.TargetType.Node,
        CustomerTask.TaskType.Start,
        NODE_NAME);
    pauseAfterFreeze(taskUuid);
    return taskUuid;
  }

  private void pauseAfterFreeze(UUID taskUuid) throws InterruptedException {
    waitForTaskPaused(taskUuid);
    // Subtasks after FreezeUniverse are only created once the freeze has run.
    setPausePosition(firstSubTaskPosition(taskUuid, TaskType.FreezeUniverse) + 1);
    commissioner.resumeTask(taskUuid);
    waitForTaskPaused(taskUuid);
  }

  private TaskInfo abortStartAt(UUID taskUuid, int position) throws InterruptedException {
    try {
      setAbortPosition(position);
      commissioner.resumeTask(taskUuid);
      TaskInfo taskInfo = waitForTask(taskUuid);
      assertEquals(Aborted, taskInfo.getTaskState());
      return taskInfo;
    } finally {
      clearAbortOrPausePositions();
    }
  }

  private TaskInfo abortStartBefore(TaskType taskType) throws InterruptedException {
    UUID taskUuid = submitPausedStart();
    return abortStartAt(taskUuid, lastSubTaskPosition(taskUuid, taskType));
  }

  private TaskInfo rollBack(TaskInfo failedStart) throws InterruptedException {
    CustomerTask rollback =
        customerTaskManager.rollbackCustomerTask(defaultCustomer.getUuid(), failedStart.getUuid());
    assertEquals(CustomerTask.TaskType.RollbackStartNodeInUniverse, rollback.getType());
    return waitForTask(rollback.getTaskUUID());
  }

  private void assertRolledBack(TaskInfo rollback, JsonNode nodesBefore) {
    assertEquals(rollback.getErrorMessage(), Success, rollback.getTaskState());
    Universe universe = reload();
    assertEquals(nodesBefore, nodesByName(universe));
    assertNull(universe.getStateTransitionDetails());
    assertNull(universe.getUniverseDetails().placementModificationTaskUuid);
    assertFalse(universe.getUniverseDetails().updateInProgress);
    assertTrue(universe.getUniverseDetails().updateSucceeded);
  }

  /** Finishes the paused start and checks that its checkpoint recorded the nodes it ends with. */
  private void assertFinishesAtCheckpointTarget(UUID taskUuid) throws InterruptedException {
    JsonNode target =
        nodesByName(reload().getStateTransitionDetails().getTargetUniverseDetails().nodeDetailsSet);
    clearAbortOrPausePositions();
    commissioner.resumeTask(taskUuid);
    TaskInfo taskInfo = waitForTask(taskUuid);
    assertEquals(taskInfo.getErrorMessage(), Success, taskInfo.getTaskState());
    assertEquals(nodesByName(reload()), target);
  }

  private JsonNode nodesByName(Universe universe) {
    return nodesByName(universe.getNodes());
  }

  private JsonNode nodesByName(Collection<NodeDetails> nodes) {
    return Json.toJson(nodes.stream().collect(Collectors.toMap(n -> n.nodeName, n -> n)));
  }

  private List<TaskInfo> subTasks(TaskInfo task, TaskType taskType) {
    return task.getSubTasks().stream()
        .filter(t -> t.getTaskType() == taskType)
        .collect(Collectors.toList());
  }

  private List<String> masterCommands(TaskInfo start) {
    return subTasks(start, TaskType.AnsibleClusterServerCtl).stream()
        .map(TaskInfo::getTaskParams)
        .filter(params -> params.get("process").asText().equals("master"))
        .map(params -> params.get("command").asText())
        .collect(Collectors.toList());
  }

  private List<String> stoppedProcesses(TaskInfo rollback) {
    return subTasks(rollback, TaskType.AnsibleClusterServerCtl).stream()
        .peek(t -> assertEquals("stop", t.getTaskParams().get("command").asText()))
        .map(t -> t.getTaskParams().get("process").asText())
        .collect(Collectors.toList());
  }

  @Test
  public void testRollbackIsNotRollbackable() {
    assertFalse(Commissioner.canTaskTypeRollback(TaskType.RollbackStartNodeInUniverse));
  }

  @Test
  public void testRollbackFromEveryStepWithoutMasterStart() throws Exception {
    JsonNode nodesBefore = nodesByName(stopNode(false /* masterMissing */));
    int position = -1;
    int end;
    do {
      setServersAlive(true);
      UUID taskUuid = submitPausedStart();
      TaskInfo paused = TaskInfo.getOrBadRequest(taskUuid);
      assertTrue(subTasks(paused, TaskType.MarkRollbackUnsafe).isEmpty());
      if (position < 0) {
        position = firstSubTaskPosition(taskUuid, TaskType.FreezeUniverse) + 1;
      }
      end = firstSubTaskPosition(taskUuid, TaskType.UniverseUpdateSucceeded);
      TaskInfo failedStart = abortStartAt(taskUuid, position);
      assertTrue(commissioner.canTaskRollbackDetailed(failedStart));
      setServersAlive(false);
      TaskInfo rollback = rollBack(failedStart);
      assertRolledBack(rollback, nodesBefore);
      assertEquals(List.of("tserver"), stoppedProcesses(rollback));
      position++;
    } while (position <= end);
  }

  @Test
  public void testRollbackUntilNewMasterJoinsQuorum() throws Exception {
    JsonNode nodesBefore = nodesByName(stopNode(true /* masterMissing */));
    int position = -1;
    int checkpoint;
    do {
      setServersAlive(true);
      UUID taskUuid = submitPausedStart();
      checkpoint = firstSubTaskPosition(taskUuid, TaskType.MarkRollbackUnsafe);
      assertEquals(checkpoint + 1, firstSubTaskPosition(taskUuid, TaskType.ChangeMasterConfig));
      if (position < 0) {
        position = firstSubTaskPosition(taskUuid, TaskType.FreezeUniverse) + 1;
      }
      TaskInfo failedStart = abortStartAt(taskUuid, position);
      setServersAlive(false);
      TaskInfo rollback = rollBack(failedStart);
      assertRolledBack(rollback, nodesBefore);
      assertEquals(List.of("tserver", "master"), stoppedProcesses(rollback));
      position++;
    } while (position <= checkpoint);

    setServersAlive(true);
    TaskInfo failedStart = abortStartBefore(TaskType.ChangeMasterConfig);
    assertFalse(reload().getStateTransitionDetails().isRollbackSafe());
    assertFalse(commissioner.canTaskRollbackDetailed(failedStart));
    assertThrows(PlatformServiceException.class, () -> rollBack(failedStart));
  }

  @Test
  public void testCheckpointTargetWithMasterStart() throws Exception {
    stopNode(true /* masterMissing */);
    assertFinishesAtCheckpointTarget(submitPausedStart());
    assertTrue(reload().getNode(NODE_NAME).isMaster);
  }

  @Test
  public void testCheckpointTargetWithoutMasterStart() throws Exception {
    stopNode(false /* masterMissing */);
    assertFinishesAtCheckpointTarget(submitPausedStart());
    assertFalse(reload().getNode(NODE_NAME).isMaster);
  }

  @Test
  public void testRollbackWhenNodeIsUnreachable() throws Exception {
    JsonNode nodesBefore = nodesByName(stopNode(true /* masterMissing */));
    TaskInfo failedStart = abortStartBefore(TaskType.MarkRollbackUnsafe);
    setServersAlive(false);
    setNodeCommandsWork(false);
    TaskInfo rollback = rollBack(failedStart);
    assertRolledBack(rollback, nodesBefore);
    assertTrue(subTasks(rollback, TaskType.CheckNodeCommandExecution).isEmpty());
    assertTrue(subTasks(rollback, TaskType.CheckNodesAreSafeToTakeDown).isEmpty());

    // The rollback couldn't stop the master, so the next start does, before resetting its state.
    setServersAlive(true);
    setNodeCommandsWork(true);
    TaskInfo start = abortStartBefore(TaskType.MarkRollbackUnsafe);
    assertEquals(List.of("stop", "start"), masterCommands(start));
    assertTrue(
        subTasks(start, TaskType.AnsibleClusterServerCtl).get(0).getPosition()
            < subTasks(start, TaskType.AnsibleConfigureServers).get(0).getPosition());
  }

  @Test
  public void testStartWithoutMasterStopsMasterLeftByRollback() throws Exception {
    stopNode(true /* masterMissing */);
    TaskInfo failedStart = abortStartBefore(TaskType.MarkRollbackUnsafe);
    setServersAlive(false);
    setNodeCommandsWork(false);
    assertEquals(Success, rollBack(failedStart).getTaskState());

    // Another node takes over the master, so the next start brings up only the tserver.
    stopNode(false /* masterMissing */);
    setServersAlive(true);
    setNodeCommandsWork(true);
    UUID startUuid = submitPausedStart();
    clearAbortOrPausePositions();
    commissioner.resumeTask(startUuid);
    TaskInfo start = waitForTask(startUuid);
    assertEquals(start.getErrorMessage(), Success, start.getTaskState());
    assertEquals(List.of("stop"), masterCommands(start));
    assertFalse(reload().getNode(NODE_NAME).isMaster);
  }

  @Test
  public void testRetryKeepsMasterStartedByFailedStart() throws Exception {
    stopNode(true /* masterMissing */);
    TaskInfo failedStart = abortStartBefore(TaskType.MarkRollbackUnsafe);
    setPausePosition(0);
    UUID retryUuid =
        customerTaskManager
            .retryCustomerTask(defaultCustomer.getUuid(), failedStart.getUuid())
            .getTaskUUID();
    pauseAfterFreeze(retryUuid);
    TaskInfo retry =
        abortStartAt(retryUuid, lastSubTaskPosition(retryUuid, TaskType.MarkRollbackUnsafe));
    assertEquals(List.of("start"), masterCommands(retry));
  }

  @Test
  public void testServingTserverIsCheckedAndDrained() throws Exception {
    JsonNode nodesBefore = nodesByName(stopNode(false /* masterMissing */));
    TaskInfo rollback = rollBack(abortStartBefore(TaskType.SetNodeState));
    assertRolledBack(rollback, nodesBefore);
    assertEquals(1, subTasks(rollback, TaskType.CheckNodesAreSafeToTakeDown).size());
    List<TaskInfo> blacklist = subTasks(rollback, TaskType.ModifyBlackList);
    assertEquals(2, blacklist.size());
    int stop = subTasks(rollback, TaskType.AnsibleClusterServerCtl).get(0).getPosition();
    assertTrue(blacklist.get(0).getPosition() < stop);
    assertTrue(blacklist.get(1).getPosition() > stop);
  }

  @Test
  public void testRefusedWhenServingNodeRejectsCommands() throws Exception {
    JsonNode nodesBefore = nodesByName(stopNode(false /* masterMissing */));
    TaskInfo failedStart = abortStartBefore(TaskType.SetNodeState);
    JsonNode nodesAfterStart = nodesByName(reload());
    setNodeCommandsWork(false);
    TaskInfo rollback = rollBack(failedStart);
    assertEquals(Failure, rollback.getTaskState());
    assertTrue(stoppedProcesses(rollback).isEmpty());
    assertEquals(nodesAfterStart, nodesByName(reload()));
    assertNotNull(reload().getStateTransitionDetails());

    // A refusal leaves the failed start as it was, so it can be rolled back later.
    setNodeCommandsWork(true);
    assertRolledBack(rollBack(failedStart), nodesBefore);
  }

  @Test
  public void testRefusedWhileMasterSeesTserverOfUnreachableNode() throws Exception {
    JsonNode nodesBefore = nodesByName(stopNode(false /* masterMissing */));
    TaskInfo failedStart = abortStartBefore(TaskType.SetNodeState);
    JsonNode nodesAfterStart = nodesByName(reload());
    setServersAlive(false);
    setNodeCommandsWork(false);
    setTserverInLiveList(true);
    TaskInfo rollback = rollBack(failedStart);
    assertEquals(Failure, rollback.getTaskState());
    assertEquals(1, subTasks(rollback, TaskType.CheckNodeCommandExecution).size());
    assertTrue(stoppedProcesses(rollback).isEmpty());
    assertEquals(nodesAfterStart, nodesByName(reload()));

    // Once the tserver's heartbeats time out, the node counts as down.
    setTserverInLiveList(false);
    assertRolledBack(rollBack(failedStart), nodesBefore);
  }

  @Test
  public void testRefusedWhenServingTserverIsNeeded() throws Exception {
    stopNode(false /* masterMissing */);
    Universe.saveDetails(
        defaultUniverse.getUniverseUUID(),
        u ->
            u.getUniverseDetails().getPrimaryCluster().userIntent.ybSoftwareVersion =
                "2024.2.0.0-b1");
    factory
        .globalRuntimeConf()
        .setValue(UniverseConfKeys.nodesAreSafeToTakeDownCheckTimeout.getKey(), "1s");
    AreNodesSafeToTakeDownResponse unsafe = mock(AreNodesSafeToTakeDownResponse.class);
    when(unsafe.isSucessful()).thenReturn(false);
    when(unsafe.getErrorMessage()).thenReturn("1 tablet would be under replicated");
    when(mockClient.areNodesSafeToTakeDown(any(), any(), anyLong())).thenReturn(unsafe);
    TaskInfo rollback = rollBack(abortStartBefore(TaskType.SetNodeState));
    assertEquals(Failure, rollback.getTaskState());
    String error =
        subTasks(rollback, TaskType.CheckNodesAreSafeToTakeDown).get(0).getErrorMessage();
    assertTrue(error, error.contains("1 tablet would be under replicated"));
    assertTrue(stoppedProcesses(rollback).isEmpty());
  }

  @Test
  public void testRefusedWhenMasterIsInQuorum() throws Exception {
    Universe universe = stopNode(true /* masterMissing */);
    TaskInfo failedStart = abortStartBefore(TaskType.MarkRollbackUnsafe);
    mockMasterAndPeerRoles(
        mockClient,
        universe.getNodes().stream().map(n -> n.cloudInfo.private_ip).collect(Collectors.toList()));
    TaskInfo rollback = rollBack(failedStart);
    assertEquals(Failure, rollback.getTaskState());
    assertTrue(rollback.getErrorMessage().contains("is in the master quorum"));
    assertTrue(stoppedProcesses(rollback).isEmpty());
  }

  @Test
  public void testDedicatedMasterRollbackLeavesTserverAlone() throws Exception {
    stopNode(true /* masterMissing */);
    JsonNode nodesBefore = nodesByName(dedicateNodes(ServerType.MASTER));
    TaskInfo failedStart = abortStartBefore(TaskType.MarkRollbackUnsafe);
    setServersAlive(false);
    TaskInfo rollback = rollBack(failedStart);
    assertRolledBack(rollback, nodesBefore);
    assertEquals(List.of("master"), stoppedProcesses(rollback));
  }

  @Test
  public void testRollbackStopsTserverOfImportedMasterOnlyNode() throws Exception {
    stopNode(false /* masterMissing */);
    // An import records what each node runs in dedicatedTo, also without dedicatedNodes.
    JsonNode nodesBefore =
        nodesByName(
            Universe.saveDetails(
                defaultUniverse.getUniverseUUID(),
                u -> u.getNode(NODE_NAME).dedicatedTo = ServerType.MASTER));
    TaskInfo rollback = rollBack(abortStartBefore(TaskType.UniverseUpdateSucceeded));
    assertRolledBack(rollback, nodesBefore);
    assertEquals(List.of("tserver"), stoppedProcesses(rollback));
  }

  @Test
  public void testDedicatedTserverRollbackLeavesMasterAlone() throws Exception {
    stopNode(true /* masterMissing */);
    JsonNode nodesBefore = nodesByName(dedicateNodes(ServerType.TSERVER));
    TaskInfo failedStart = abortStartBefore(TaskType.SetNodeState);
    // Without a master to join, the start can be rolled back until its end.
    assertTrue(subTasks(failedStart, TaskType.MarkRollbackUnsafe).isEmpty());
    assertTrue(masterCommands(failedStart).isEmpty());
    setServersAlive(false);
    setNodeCommandsWork(false);
    TaskInfo rollback = rollBack(failedStart);
    assertRolledBack(rollback, nodesBefore);
    assertEquals(List.of("tserver"), stoppedProcesses(rollback));
  }

  @Test
  public void testRollbackRetries() throws Exception {
    JsonNode nodesBefore = nodesByName(stopNode(true /* masterMissing */));
    TaskInfo failedStart = abortStartBefore(TaskType.MarkRollbackUnsafe);
    setServersAlive(false);
    NodeTaskParams params = Json.fromJson(failedStart.getTaskParams(), NodeTaskParams.class);
    params.expectedUniverseVersion = -1;
    super.verifyTaskRetries(
        defaultCustomer,
        CustomerTask.TaskType.RollbackStartNodeInUniverse,
        CustomerTask.TargetType.Node,
        defaultUniverse.getUniverseUUID(),
        TaskType.RollbackStartNodeInUniverse,
        params);
    assertEquals(nodesBefore, nodesByName(reload()));
  }
}
