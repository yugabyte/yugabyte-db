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
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.clearInvocations;
import static org.mockito.Mockito.doAnswer;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.mockingDetails;
import static org.mockito.Mockito.when;

import com.fasterxml.jackson.databind.JsonNode;
import com.google.common.net.HostAndPort;
import com.yugabyte.yw.commissioner.Commissioner;
import com.yugabyte.yw.commissioner.tasks.params.NodeTaskParams;
import com.yugabyte.yw.commissioner.tasks.subtasks.CheckDuplicateInstance;
import com.yugabyte.yw.common.NodeManager.NodeCommandType;
import com.yugabyte.yw.common.NodeUniverseContext;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.ShellResponse;
import com.yugabyte.yw.common.TestUtils;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.controllers.UniverseControllerRequestBinder;
import com.yugabyte.yw.models.AvailabilityZone;
import com.yugabyte.yw.models.CustomerTask;
import com.yugabyte.yw.models.NodeInstance;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.NodeDetails.NodeState;
import com.yugabyte.yw.models.helpers.TaskType;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.Objects;
import java.util.Set;
import java.util.UUID;
import java.util.stream.Collectors;
import java.util.stream.Stream;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.mockito.junit.MockitoJUnitRunner;
import org.yb.client.ListLiveTabletServersResponse;
import org.yb.client.ListTabletServersResponse;
import org.yb.util.TabletServerInfo;
import play.libs.Json;

/** Tests of {@link RollbackReplaceNodeInUniverse}, submitted through the rollback API's manager. */
@RunWith(MockitoJUnitRunner.Silent.class)
public class RollbackReplaceNodeInUniverseTest extends UniverseModifyBaseTest {

  private static final String NODE_NAME = "host-n1";
  private static final String NEW_NODE_IP = "192.0.2.40";

  private Universe universe;

  @Override
  @Before
  public void setUp() {
    super.setUp();
    TestUtils.setFakeHttpContext(defaultUser);
    factory.globalRuntimeConf().setValue("yb.task.allow_replace_node_rollback", "true");
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
    factory
        .globalRuntimeConf()
        .setValue(UniverseConfKeys.clusterMembershipCheckTimeout.getKey(), "1s");
    factory
        .globalRuntimeConf()
        .setValue(UniverseConfKeys.enableComprehensivePrechecks.getKey(), "false");
    factory.globalRuntimeConf().setValue("yb.checks.node_disk_size.target_usage_percentage", "0");
    use(defaultUniverse);
  }

  private void use(Universe universeToChange) {
    universe = universeToChange;
    mockCommonForEditUniverseBasedTasks(universe);
    setCheckNodesAreSafeToTakeDown(mockClient);
    mockNodeListCommands();
    try {
      ListTabletServersResponse tabletServers = mock(ListTabletServersResponse.class);
      when(tabletServers.getTabletServersCount()).thenReturn(10);
      when(mockClient.listTabletServers()).thenReturn(tabletServers);
    } catch (Exception e) {
      throw new RuntimeException(e);
    }
  }

  private void mockNodeListCommands() {
    doAnswer(
            invocation -> {
              if (invocation.getArgument(1) instanceof CheckDuplicateInstance.Params params
                  && params.nodeState == NodeState.ToBeAdded) {
                return ShellResponse.create(0, "[]");
              }
              return ShellResponse.create(
                  0, Json.newObject().put("private_ip", NEW_NODE_IP).toString());
            })
        .when(mockNodeManager)
        .nodeCommand(eq(NodeCommandType.List), any());
  }

  private Universe reload() {
    return Universe.getOrBadRequest(universe.getUniverseUUID());
  }

  private NodeDetails newNode() {
    return reload().getNodes().stream()
        .filter(n -> n.state != NodeState.ToBeRemoved)
        .filter(n -> universe.getNode(n.nodeName) == null)
        .findFirst()
        .orElseThrow();
  }

  private UUID submitPausedReplace() throws InterruptedException {
    return submitPausedReplace(NODE_NAME);
  }

  private UUID submitPausedReplace(String nodeName) throws InterruptedException {
    // Built as NodeInstanceController does.
    NodeTaskParams params =
        UniverseControllerRequestBinder.deepCopy(
            reload().getUniverseDetails(), NodeTaskParams.class);
    params.setUniverseUUID(universe.getUniverseUUID());
    params.expectedUniverseVersion = -1;
    params.nodeName = nodeName;
    params.creatingUser = defaultUser;
    setPausePosition(0);
    UUID taskUuid = commissioner.submit(TaskType.ReplaceNodeInUniverse, params);
    CustomerTask.create(
        defaultCustomer,
        universe.getUniverseUUID(),
        taskUuid,
        CustomerTask.TargetType.Node,
        CustomerTask.TaskType.Replace,
        nodeName);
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

  private UUID retryPausedReplace(TaskInfo failedReplace) throws InterruptedException {
    setPausePosition(0);
    UUID taskUuid =
        customerTaskManager
            .retryCustomerTask(defaultCustomer.getUuid(), failedReplace.getUuid())
            .getTaskUUID();
    pauseAfterFreeze(taskUuid);
    return taskUuid;
  }

  private TaskInfo abortAt(UUID taskUuid, int position) throws InterruptedException {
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

  /** Aborts with the new node's tserver running, right before the first change to the masters. */
  private TaskInfo abortReplaceBeforeCheckpoint(String nodeName) throws InterruptedException {
    UUID taskUuid = submitPausedReplace(nodeName);
    return abortAt(taskUuid, firstSubTaskPosition(taskUuid, TaskType.MarkRollbackUnsafe));
  }

  private TaskInfo abortReplaceBeforeCheckpoint() throws InterruptedException {
    return abortReplaceBeforeCheckpoint(NODE_NAME);
  }

  private TaskInfo rollBack(TaskInfo failedReplace) throws InterruptedException {
    CustomerTask rollback =
        customerTaskManager.rollbackCustomerTask(
            defaultCustomer.getUuid(), failedReplace.getUuid());
    assertEquals(CustomerTask.TaskType.RollbackReplaceNodeInUniverse, rollback.getType());
    return waitForTask(rollback.getTaskUUID());
  }

  private void assertRolledBack(TaskInfo rollback, JsonNode nodesBefore) {
    assertEquals(rollback.getErrorMessage(), Success, rollback.getTaskState());
    Universe rolledBack = reload();
    assertEquals(nodesBefore, nodesByName(rolledBack));
    assertNull(rolledBack.getStateTransitionDetails());
    assertNull(rolledBack.getUniverseDetails().placementModificationTaskUuid);
    assertFalse(rolledBack.getUniverseDetails().updateInProgress);
    assertTrue(rolledBack.getUniverseDetails().updateSucceeded);
  }

  /** The replace failed, was refused a rollback, and is otherwise as the failure left it. */
  private void assertRefusedByCheck(TaskInfo rollback, String message, JsonNode nodesAfterReplace) {
    assertEquals(Failure, rollback.getTaskState());
    String error = subTasks(rollback, TaskType.CheckNodeSafeToDelete).get(0).getErrorMessage();
    assertTrue(error, error.contains(message));
    assertTrue(subTasks(rollback, TaskType.AnsibleDestroyServer).isEmpty());
    assertEquals(nodesAfterReplace, nodesByName(reload()));
    assertNotNull(reload().getStateTransitionDetails());
  }

  private JsonNode nodesByName(Universe universe) {
    return Json.toJson(
        universe.getNodes().stream().collect(Collectors.toMap(n -> n.nodeName, n -> n)));
  }

  private List<TaskInfo> subTasks(TaskInfo task, TaskType taskType) {
    return task.getSubTasks().stream()
        .filter(t -> t.getTaskType() == taskType)
        .collect(Collectors.toList());
  }

  private List<String> destroyedNodes(TaskInfo rollback) {
    return subTasks(rollback, TaskType.AnsibleDestroyServer).stream()
        .map(t -> t.getTaskParams().get("nodeName").asText())
        .collect(Collectors.toList());
  }

  /** Reports the tservers of the universe's nodes that have an IP, except the given nodes'. */
  private void mockLiveTservers(Set<String> downNodes) throws Exception {
    List<TabletServerInfo> servers = new ArrayList<>();
    for (NodeDetails node : reload().getNodes()) {
      if (node.cloudInfo.private_ip != null && !downNodes.contains(node.nodeName)) {
        TabletServerInfo server = new TabletServerInfo();
        server.setPrivateRpcAddress(
            HostAndPort.fromParts(node.cloudInfo.private_ip, node.tserverRpcPort));
        servers.add(server);
      }
    }
    ListLiveTabletServersResponse response = mock(ListLiveTabletServersResponse.class);
    when(response.getTabletServers()).thenReturn(servers);
    when(mockClient.listLiveTabletServers()).thenReturn(response);
  }

  private Universe addTserverOnlyNode(Universe target, String name, int index) {
    return Universe.saveDetails(
        target.getUniverseUUID(),
        u -> {
          NodeDetails node = Json.fromJson(Json.toJson(u.getNode("host-n3")), NodeDetails.class);
          node.nodeUuid = UUID.randomUUID();
          node.nodeName = name;
          node.nodeIdx = index;
          node.cloudInfo.private_ip = "10.0.0." + index;
          node.isMaster = false;
          u.getUniverseDetails().nodeDetailsSet.add(node);
          u.getUniverseDetails().getPrimaryCluster().userIntent.numNodes++;
          u.getUniverseDetails()
              .getPrimaryCluster()
              .placementInfo
              .azStream()
              .findFirst()
              .orElseThrow()
              .numNodesInAZ++;
        });
  }

  @Test
  public void testRollbackIsNotRollbackable() {
    assertTrue(Commissioner.canTaskTypeRollback(TaskType.ReplaceNodeInUniverse));
    assertFalse(Commissioner.canTaskTypeRollback(TaskType.RollbackReplaceNodeInUniverse));
  }

  @Test
  public void testRollbackFromEveryStepUntilMastersMove() throws Exception {
    JsonNode nodesBefore = nodesByName(universe);
    assertTrue(universe.getNode(NODE_NAME).isMaster);
    int position = -1;
    int checkpoint;
    do {
      UUID taskUuid = submitPausedReplace();
      checkpoint = firstSubTaskPosition(taskUuid, TaskType.MarkRollbackUnsafe);
      assertTrue(checkpoint < firstSubTaskPosition(taskUuid, TaskType.ChangeMasterConfig));
      if (position < 0) {
        position = firstSubTaskPosition(taskUuid, TaskType.FreezeUniverse) + 1;
      }
      TaskInfo failedReplace = abortAt(taskUuid, position);
      assertTrue(commissioner.canTaskRollbackDetailed(failedReplace));
      String newNode = newNode().nodeName;
      mockLiveTservers(Set.of());
      TaskInfo rollback = rollBack(failedReplace);
      assertRolledBack(rollback, nodesBefore);
      assertEquals(List.of(newNode), destroyedNodes(rollback));
      position++;
    } while (position <= checkpoint);

    UUID taskUuid = submitPausedReplace();
    TaskInfo failedReplace = abortAt(taskUuid, checkpoint + 1);
    assertFalse(reload().getStateTransitionDetails().isRollbackSafe());
    assertFalse(commissioner.canTaskRollbackDetailed(failedReplace));
    assertThrows(PlatformServiceException.class, () -> rollBack(failedReplace));
  }

  @Test
  public void testRollbackAfterRetriedReplace() throws Exception {
    JsonNode nodesBefore = nodesByName(universe);
    UUID taskUuid = submitPausedReplace();
    TaskInfo failedReplace =
        abortAt(taskUuid, firstSubTaskPosition(taskUuid, TaskType.AnsibleCreateServer) + 1);
    String newNode = newNode().nodeName;

    taskUuid = retryPausedReplace(failedReplace);
    TaskInfo failedRetry =
        abortAt(taskUuid, firstSubTaskPosition(taskUuid, TaskType.MarkRollbackUnsafe));
    assertEquals(newNode, newNode().nodeName);
    mockLiveTservers(Set.of());
    TaskInfo rollback = rollBack(failedRetry);
    assertRolledBack(rollback, nodesBefore);
    assertEquals(List.of(newNode), destroyedNodes(rollback));
  }

  @Test
  public void testRefusedWhenRetryFailsAfterMastersMoved() throws Exception {
    UUID taskUuid = submitPausedReplace();
    int mastersMoved = firstSubTaskPosition(taskUuid, TaskType.ChangeMasterConfig) + 1;
    TaskInfo failedReplace = abortAt(taskUuid, mastersMoved);

    // The retry fails before it reaches its own MarkRollbackUnsafe.
    taskUuid = retryPausedReplace(failedReplace);
    int position = firstSubTaskPosition(taskUuid, TaskType.FreezeUniverse) + 1;
    assertTrue(position < firstSubTaskPosition(taskUuid, TaskType.MarkRollbackUnsafe));
    TaskInfo failedRetry = abortAt(taskUuid, position);
    assertFalse(commissioner.canTaskRollbackDetailed(failedRetry));
    assertThrows(PlatformServiceException.class, () -> rollBack(failedRetry));
  }

  @Test
  public void testRollbackWhenReplacedNodeIsDown() throws Exception {
    JsonNode nodesBefore = nodesByName(universe);
    TaskInfo failedReplace = abortReplaceBeforeCheckpoint();
    mockLiveTservers(Set.of(NODE_NAME));
    clearInvocations(mockNodeManager, mockNodeUniverseManager);
    String newNode = newNode().nodeName;
    assertRolledBack(rollBack(failedReplace), nodesBefore);
    assertTrue(commandedNodes().contains(newNode));
    assertFalse(commandedNodes().contains(NODE_NAME));
  }

  /** Names of the nodes that node commands were run against or for. */
  private Set<String> commandedNodes() {
    return Stream.of(mockNodeManager, mockNodeUniverseManager)
        .flatMap(manager -> mockingDetails(manager).getInvocations().stream())
        .flatMap(invocation -> Arrays.stream(invocation.getArguments()))
        .map(
            arg -> {
              if (arg instanceof NodeTaskParams params) {
                return params.nodeName;
              }
              if (arg instanceof NodeUniverseContext context) {
                return context.getNode().nodeName;
              }
              return arg instanceof NodeDetails node ? node.nodeName : null;
            })
        .filter(Objects::nonNull)
        .collect(Collectors.toSet());
  }

  @Test
  public void testRollbackOfStoppedNodeReplace() throws Exception {
    addTserverOnlyNode(universe, "host-n4", 4);
    use(
        Universe.saveDetails(
            universe.getUniverseUUID(),
            u -> {
              // Stopping a master node moves its master to another node.
              u.getNode("host-n4").isMaster = true;
              NodeDetails node = u.getNode(NODE_NAME);
              node.state = NodeState.Stopped;
              node.isMaster = false;
              node.isTserver = false;
            }));
    JsonNode nodesBefore = nodesByName(universe);
    TaskInfo failedReplace = abortReplaceBeforeCheckpoint();
    mockLiveTservers(Set.of(NODE_NAME));
    assertRolledBack(rollBack(failedReplace), nodesBefore);
    assertEquals(NodeState.Stopped, reload().getNode(NODE_NAME).state);
  }

  @Test
  public void testRollbackOfTserverOnlyNodeReplace() throws Exception {
    addTserverOnlyNode(universe, "host-n4", 4);
    use(
        Universe.saveDetails(
            universe.getUniverseUUID(),
            u -> {
              u.getNode("host-n4").isMaster = true;
              u.getNode(NODE_NAME).isMaster = false;
            }));
    JsonNode nodesBefore = nodesByName(universe);
    TaskInfo failedReplace = abortReplaceBeforeCheckpoint();
    assertFalse(newNode().isMaster);
    mockLiveTservers(Set.of());
    assertRolledBack(rollBack(failedReplace), nodesBefore);
  }

  @Test
  public void testRollbackOfReadReplicaNodeReplace() throws Exception {
    Universe withReplica =
        createUniverseForProviderWithReadReplica("Test Universe with RR", defaultProvider);
    use(withReplica);
    NodeDetails replica =
        universe
            .getNodesInCluster(universe.getUniverseDetails().getReadOnlyClusters().get(0).uuid)
            .stream()
            .findFirst()
            .orElseThrow();
    JsonNode nodesBefore = nodesByName(universe);
    TaskInfo failedReplace = abortReplaceBeforeCheckpoint(replica.nodeName);
    assertEquals(replica.placementUuid, newNode().placementUuid);
    mockLiveTservers(Set.of());
    assertRolledBack(rollBack(failedReplace), nodesBefore);
  }

  @Test
  public void testRollbackFreesOnPremNode() throws Exception {
    NodeInstance spare =
        createOnpremInstance(
            AvailabilityZone.getOrBadRequest(onPremUniverse.getNode(NODE_NAME).azUuid));
    use(onPremUniverse);
    JsonNode nodesBefore = nodesByName(universe);
    TaskInfo failedReplace = abortReplaceBeforeCheckpoint();
    assertTrue(NodeInstance.getOrBadRequest(spare.getNodeUuid()).isUsed());
    mockLiveTservers(Set.of());
    assertRolledBack(rollBack(failedReplace), nodesBefore);
    assertFalse(NodeInstance.getOrBadRequest(spare.getNodeUuid()).isUsed());
  }

  @Test
  public void testRefusedWhenNewMasterIsInQuorum() throws Exception {
    JsonNode nodesBefore = nodesByName(universe);
    TaskInfo failedReplace = abortReplaceBeforeCheckpoint();
    JsonNode nodesAfterReplace = nodesByName(reload());
    mockLiveTservers(Set.of());
    List<String> masters =
        universe.getMasters().stream()
            .map(n -> n.cloudInfo.private_ip)
            .collect(Collectors.toCollection(ArrayList::new));
    masters.add(NEW_NODE_IP);
    mockMasterAndPeerRoles(mockClient, masters);
    assertRefusedByCheck(
        rollBack(failedReplace), "is not part of the master quorum", nodesAfterReplace);

    masters.remove(NEW_NODE_IP);
    assertRolledBack(rollBack(failedReplace), nodesBefore);
  }

  @Test
  public void testRefusedWhenNewTserverHoldsTablets() throws Exception {
    JsonNode nodesBefore = nodesByName(universe);
    TaskInfo failedReplace = abortReplaceBeforeCheckpoint();
    JsonNode nodesAfterReplace = nodesByName(reload());
    mockLiveTservers(Set.of());
    setDumpEntitiesMock(reload(), newNode().nodeName, true /* hasTablets */);
    assertRefusedByCheck(rollBack(failedReplace), "has 0 tablets", nodesAfterReplace);

    setDumpEntitiesMock(reload(), newNode().nodeName, false /* hasTablets */);
    assertRolledBack(rollBack(failedReplace), nodesBefore);
  }

  @Test
  public void testRollbackRetriesFromEveryStep() throws Exception {
    JsonNode nodesBefore = nodesByName(universe);
    int position = -1;
    int end;
    do {
      TaskInfo failedReplace = abortReplaceBeforeCheckpoint();
      mockLiveTservers(Set.of());
      setPausePosition(0);
      UUID taskUuid =
          customerTaskManager
              .rollbackCustomerTask(defaultCustomer.getUuid(), failedReplace.getUuid())
              .getTaskUUID();
      pauseAfterFreeze(taskUuid);
      if (position < 0) {
        position = firstSubTaskPosition(taskUuid, TaskType.FreezeUniverse) + 1;
      }
      end = firstSubTaskPosition(taskUuid, TaskType.UniverseUpdateSucceeded);
      TaskInfo failedRollback = abortAt(taskUuid, position);
      assertFalse(commissioner.canTaskRollbackDetailed(failedReplace));

      TaskInfo retry =
          waitForTask(
              customerTaskManager
                  .retryCustomerTask(defaultCustomer.getUuid(), failedRollback.getUuid())
                  .getTaskUUID());
      assertRolledBack(retry, nodesBefore);
      // The new node is gone from the universe by then, but not from the masters' blacklist.
      TaskInfo blacklist = subTasks(retry, TaskType.ModifyBlackList).get(0);
      assertTrue(blacklist.getTaskParams().get("removeNodes").toString().contains(NEW_NODE_IP));
      position++;
    } while (position <= end);
  }
}
