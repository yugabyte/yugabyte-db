// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks;

import static com.yugabyte.yw.common.AssertHelper.assertJsonEqual;
import static com.yugabyte.yw.common.ModelFactory.createUniverse;
import static com.yugabyte.yw.models.TaskInfo.State.Failure;
import static com.yugabyte.yw.models.TaskInfo.State.Success;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.fail;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyBoolean;
import static org.mockito.ArgumentMatchers.anyLong;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.doNothing;
import static org.mockito.Mockito.lenient;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;

import com.fasterxml.jackson.databind.JsonNode;
import com.google.common.collect.ImmutableList;
import com.google.common.collect.ImmutableMap;
import com.google.common.collect.ImmutableSet;
import com.google.common.net.HostAndPort;
import com.yugabyte.yw.commissioner.tasks.params.NodeTaskParams;
import com.yugabyte.yw.common.ApiUtils;
import com.yugabyte.yw.common.NodeActionType;
import com.yugabyte.yw.common.NodeManager;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.ShellResponse;
import com.yugabyte.yw.common.TestUtils;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.controllers.UniverseControllerRequestBinder;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.models.AvailabilityZone;
import com.yugabyte.yw.models.CustomerTask;
import com.yugabyte.yw.models.Region;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.NodeDetails.NodeState;
import com.yugabyte.yw.models.helpers.TaskType;
import java.util.Collections;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.UUID;
import java.util.stream.Collectors;
import lombok.extern.slf4j.Slf4j;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.mockito.junit.MockitoJUnitRunner;
import org.yb.client.ChangeMasterClusterConfigResponse;
import org.yb.client.GetLoadMovePercentResponse;
import org.yb.client.ListMasterRaftPeersResponse;
import org.yb.client.YBClientApi;
import play.libs.Json;

@Slf4j
@RunWith(MockitoJUnitRunner.class)
public class RemoveNodeFromUniverseTest extends CommissionerBaseTest {

  private Universe defaultUniverse;

  private YBClientApi mockClient;

  public void setUp(boolean withMaster, int numNodes, int replicationFactor, boolean multiZone) {
    super.setUpBase();

    Region region = Region.create(defaultProvider, "test-region", "Region 1", "yb-image-1");
    AvailabilityZone.createOrThrow(region, "az-1", "az-1", "subnet-1");
    if (multiZone) {
      AvailabilityZone.createOrThrow(region, "az-2", "az-2", "subnet-2");
      AvailabilityZone.createOrThrow(region, "az-3", "az-3", "subnet-3");
    }
    // create default universe
    UserIntent userIntent = new UserIntent();
    userIntent.numNodes = numNodes;
    userIntent.ybSoftwareVersion = "2.8.1.0-b1";
    userIntent.replicationFactor = replicationFactor;
    userIntent.regionList = ImmutableList.of(region.getUuid());
    TestUtils.initUserIntent(
        userIntent,
        defaultProvider,
        ApiUtils.UTIL_INST_TYPE,
        ApiUtils.getDummyDeviceInfo(1, 100),
        "demo-access");

    defaultUniverse = createUniverse(defaultCustomer.getId());
    Universe.saveDetails(
        defaultUniverse.getUniverseUUID(),
        ApiUtils.mockUniverseUpdater(userIntent, withMaster /* setMasters */));
    defaultUniverse = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());

    Universe.UniverseUpdater updater =
        universe -> {
          UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
          Set<NodeDetails> nodes = universeDetails.nodeDetailsSet;
          int count = 0;
          int numZones = 1;
          if (multiZone) {
            numZones = 3;
          }
          for (NodeDetails node : nodes) {
            node.cloudInfo.az = "az-" + (count++ % numZones + 1);
            AvailabilityZone az = AvailabilityZone.getByCode(defaultProvider, node.cloudInfo.az);
            node.azUuid = az.getUuid();
            node.cloudInfo.region = az.getRegion().getCode();
            nodes.add(node);
          }
          universeDetails.nodeDetailsSet = nodes;
          universe.setUniverseDetails(universeDetails);
        };
    Universe.saveDetails(defaultUniverse.getUniverseUUID(), updater);
    defaultUniverse = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());

    mockClient = mock(YBClientApi.class);
    when(mockNodeManager.nodeCommand(any(), any()))
        .then(
            invocation -> {
              if (invocation.getArgument(0).equals(NodeManager.NodeCommandType.List)) {
                ShellResponse listResponse = new ShellResponse();
                NodeTaskParams params = invocation.getArgument(1);
                if (params.nodeUuid == null) {
                  listResponse.message = "{\"universe_uuid\":\"" + params.getUniverseUUID() + "\"}";
                } else {
                  listResponse.message =
                      "{\"universe_uuid\":\""
                          + params.getUniverseUUID()
                          + "\", "
                          + "\"node_uuid\": \""
                          + params.nodeUuid
                          + "\"}";
                }
                return listResponse;
              }
              return ShellResponse.create(ShellResponse.ERROR_CODE_SUCCESS, "true");
            });
    when(mockNodeUniverseManager.runCommand(any(), any(), any()))
        .thenReturn(ShellResponse.create(ShellResponse.ERROR_CODE_SUCCESS, "true"));
    when(mockClient.waitForServer(any(), anyLong())).thenReturn(true);

    ChangeMasterClusterConfigResponse ccr = new ChangeMasterClusterConfigResponse(1111, "", null);
    GetLoadMovePercentResponse gpr = new GetLoadMovePercentResponse(0, "", 100.0, 0, 0, null);
    try {
      when(mockYBClient.getClientWithConfig(any())).thenReturn(mockClient);
      // WaitForTServerHeartBeats mock.
      doNothing().when(mockClient).waitForMasterLeader(anyLong());
      when(mockClient.changeMasterClusterConfig(any())).thenReturn(ccr);
      when(mockClient.getLoadMoveCompletion()).thenReturn(gpr);
      ListMasterRaftPeersResponse listMastersResponse = mock(ListMasterRaftPeersResponse.class);
      when(listMastersResponse.getPeersList()).thenReturn(Collections.emptyList());
      when(mockClient.listMasterRaftPeers()).thenReturn(listMastersResponse);
      when(mockClient.setFlag(any(), any(), any(), anyBoolean())).thenReturn(true);
      when(mockClient.waitForMaster(any(), anyLong())).thenReturn(true);
      when(mockClient.getLeaderMasterHostAndPort())
          .thenReturn(HostAndPort.fromParts("10.0.0.1", 1234));
      setMockLiveTabletServers(mockClient, defaultUniverse);
    } catch (Exception e) {
      fail();
    }
    setDumpEntitiesMock(defaultUniverse, "", false);
    when(mockYBClient.getUniverseClient(any())).thenReturn(mockClient);
    when(mockYBClient.getClient(any(), any())).thenReturn(mockClient);
    mockWaits(mockClient, 3);
    UniverseModifyBaseTest.mockGetMasterRegistrationResponse(
        mockClient, ImmutableList.of("10.0.0.4", "10.0.0.6"), Collections.emptyList());

    setFollowerLagMock();
    setLeaderlessTabletsMock();
    factory
        .globalRuntimeConf()
        .setValue(GlobalConfKeys.tabletsMovementVerificationTimeoutSec.getKey(), "1");
  }

  private TaskInfo submitTask(NodeTaskParams taskParams, String nodeName) {
    taskParams.nodeName = nodeName;
    try {
      UUID taskUUID = commissioner.submit(TaskType.RemoveNodeFromUniverse, taskParams);
      return waitForTask(taskUUID);
    } catch (InterruptedException e) {
      assertNull(e.getMessage());
    }
    return null;
  }

  private static final List<TaskType> REMOVE_NODE_TASK_SEQUENCE =
      ImmutableList.of(
          TaskType.CheckTabletsMovementAvailableForNode,
          TaskType.CheckLeaderlessTablets,
          TaskType.CheckNodesAreSafeToTakeDown,
          TaskType.UpdateConsistencyCheck,
          TaskType.FreezeUniverse,
          TaskType.SetNodeState,
          TaskType.UpdatePlacementInfo,
          TaskType.WaitForDataMove,
          TaskType.AnsibleClusterServerCtl,
          TaskType.UpdateNodeProcess,
          TaskType.SetNodeState,
          TaskType.SwamperTargetsFileUpdate,
          TaskType.UniverseUpdateSucceeded);

  private static final List<JsonNode> REMOVE_NODE_TASK_EXPECTED_RESULTS =
      ImmutableList.of(
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of("state", "Removing")),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of("process", "tserver", "command", "stop")),
          Json.toJson(ImmutableMap.of("processType", "TSERVER", "isAdd", false)),
          Json.toJson(ImmutableMap.of("state", "Removed")),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()));

  private static final List<TaskType> REMOVE_NODE_WITH_MASTER_REPLACE =
      ImmutableList.of(
          TaskType.CheckTabletsMovementAvailableForNode,
          TaskType.CheckLeaderlessTablets,
          TaskType.CheckNodesAreSafeToTakeDown,
          TaskType.UpdateConsistencyCheck,
          TaskType.FreezeUniverse,
          TaskType.SetNodeState,
          TaskType.UpdatePlacementInfo,
          TaskType.WaitForDataMove,
          TaskType.AnsibleClusterServerCtl,
          TaskType.UpdateNodeProcess,
          TaskType.SetNodeState,
          TaskType.AnsibleConfigureServers,
          TaskType.AnsibleConfigureServers,
          TaskType.AnsibleConfigureServers,
          TaskType.AnsibleClusterServerCtl,
          TaskType.UpdateNodeProcess,
          TaskType.WaitForServer,
          TaskType.ModifyBlackList,
          TaskType.ChangeMasterConfig,
          TaskType.CheckFollowerLag,
          TaskType.ModifyBlackList,
          TaskType.ChangeMasterConfig,
          TaskType.ModifyBlackList,
          TaskType.AnsibleClusterServerCtl,
          TaskType.WaitForMasterLeader,
          TaskType.UpdateNodeProcess,
          TaskType.AnsibleConfigureServers,
          TaskType.AnsibleConfigureServers,
          TaskType.SetFlagInMemory,
          TaskType.SetFlagInMemory,
          TaskType.SetNodeState,
          TaskType.SetNodeState,
          TaskType.SwamperTargetsFileUpdate,
          TaskType.UniverseUpdateSucceeded);

  private static final List<JsonNode> REMOVE_NODE_WITH_MASTER_REPLACE_RESULTS =
      ImmutableList.of(
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of("state", "Removing")),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of("process", "tserver", "command", "stop")),
          Json.toJson(ImmutableMap.of("isAdd", false, "processType", "TSERVER")),
          Json.toJson(ImmutableMap.of("state", "Starting")),
          Json.toJson(ImmutableMap.of("type", "Software")),
          Json.toJson(ImmutableMap.of("type", "GFlags")),
          Json.toJson(ImmutableMap.of("type", "GFlags")),
          Json.toJson(ImmutableMap.of("process", "master", "command", "start")),
          Json.toJson(ImmutableMap.of("isAdd", true, "processType", "MASTER")),
          Json.toJson(ImmutableMap.of("serverType", "MASTER")),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of("opType", "AddMaster")),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of("opType", "RemoveMaster")),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of("process", "master", "command", "stop")),
          // Wait for master leader.
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of("isAdd", false, "processType", "MASTER")),
          // Tserver.
          Json.toJson(ImmutableMap.of("type", "GFlags")),
          // Master.
          Json.toJson(ImmutableMap.of("type", "GFlags")),
          Json.toJson(ImmutableMap.of("serverType", "TSERVER")),
          Json.toJson(ImmutableMap.of("serverType", "MASTER")),
          Json.toJson(ImmutableMap.of("state", "Live")),
          Json.toJson(ImmutableMap.of("state", "Removed")),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()));

  private static final List<TaskType> REMOVE_NODE_WITH_MASTER =
      ImmutableList.of(
          TaskType.CheckTabletsMovementAvailableForNode,
          TaskType.CheckLeaderlessTablets,
          TaskType.CheckNodesAreSafeToTakeDown,
          TaskType.UpdateConsistencyCheck,
          TaskType.FreezeUniverse,
          TaskType.SetNodeState,
          TaskType.UpdatePlacementInfo,
          TaskType.WaitForDataMove,
          TaskType.AnsibleClusterServerCtl,
          TaskType.UpdateNodeProcess,
          TaskType.ModifyBlackList,
          TaskType.ChangeMasterConfig,
          TaskType.ModifyBlackList,
          TaskType.AnsibleClusterServerCtl,
          TaskType.WaitForMasterLeader,
          TaskType.UpdateNodeProcess,
          TaskType.AnsibleConfigureServers,
          TaskType.AnsibleConfigureServers,
          TaskType.SetFlagInMemory,
          TaskType.SetFlagInMemory,
          TaskType.SetNodeState,
          TaskType.SwamperTargetsFileUpdate,
          TaskType.UniverseUpdateSucceeded);

  private static final List<JsonNode> REMOVE_NODE_WITH_MASTER_RESULTS =
      ImmutableList.of(
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of("state", "Removing")),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of("process", "tserver", "command", "stop")),
          Json.toJson(ImmutableMap.of("isAdd", false, "processType", "TSERVER")),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of("opType", "RemoveMaster")),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of("process", "master", "command", "stop")),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of("isAdd", false, "processType", "MASTER")),
          // Tserver.
          Json.toJson(ImmutableMap.of("type", "GFlags")),
          // Master.
          Json.toJson(ImmutableMap.of("type", "GFlags")),
          Json.toJson(ImmutableMap.of("serverType", "TSERVER")),
          Json.toJson(ImmutableMap.of("serverType", "MASTER")),
          Json.toJson(ImmutableMap.of("state", "Removed")),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()));

  private enum RemoveType {
    WITH_MASTER,
    ONLY_TSERVER
  }

  private void assertRemoveNodeSequence(
      Map<Integer, List<TaskInfo>> subTasksByPosition,
      RemoveType type,
      boolean moveData,
      boolean replaceMaster) {
    int position = 0;
    int taskPosition = 0;

    switch (type) {
      case WITH_MASTER:
        List<TaskType> taskSequence =
            replaceMaster ? REMOVE_NODE_WITH_MASTER_REPLACE : REMOVE_NODE_WITH_MASTER;
        List<JsonNode> taskParams =
            replaceMaster
                ? REMOVE_NODE_WITH_MASTER_REPLACE_RESULTS
                : REMOVE_NODE_WITH_MASTER_RESULTS;
        for (TaskType taskType : taskSequence) {
          if (taskType.equals(TaskType.WaitForDataMove) && !moveData) {
            position++;
            continue;
          }

          List<TaskInfo> tasks = subTasksByPosition.get(taskPosition);
          assertEquals("At position " + taskPosition, taskType, tasks.get(0).getTaskType());
          JsonNode expectedResults = taskParams.get(position);
          List<JsonNode> taskDetails =
              tasks.stream().map(TaskInfo::getTaskParams).collect(Collectors.toList());
          assertJsonEqual(expectedResults, taskDetails.get(0));
          position++;
          taskPosition++;
        }
        break;
      case ONLY_TSERVER:
        for (TaskType taskType : REMOVE_NODE_TASK_SEQUENCE) {
          List<TaskInfo> tasks = subTasksByPosition.get(position);
          assertEquals(1, tasks.size());
          assertEquals(taskType, tasks.get(0).getTaskType());
          JsonNode expectedResults = REMOVE_NODE_TASK_EXPECTED_RESULTS.get(position);
          List<JsonNode> taskDetails =
              tasks.stream().map(TaskInfo::getTaskParams).collect(Collectors.toList());
          assertJsonEqual(expectedResults, taskDetails.get(0));
          position++;
          taskPosition++;
        }
        break;
    }
  }

  @Test
  public void testRemoveNodeSuccess() {
    setUp(false, 4, 3, false);
    NodeTaskParams taskParams =
        UniverseControllerRequestBinder.deepCopy(
            defaultUniverse.getUniverseDetails(), NodeTaskParams.class);
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    taskParams.expectedUniverseVersion = 3;

    TaskInfo taskInfo = submitTask(taskParams, "host-n1");
    assertEquals(Success, taskInfo.getTaskState());

    List<TaskInfo> subTasks = taskInfo.getSubTasks();
    Map<Integer, List<TaskInfo>> subTasksByPosition =
        subTasks.stream().collect(Collectors.groupingBy(TaskInfo::getPosition));
    assertRemoveNodeSequence(subTasksByPosition, RemoveType.ONLY_TSERVER, true, false);
  }

  @Test
  public void testRemoveNodeWithMaster() {
    setUp(true, 4, 3, false);
    NodeTaskParams taskParams =
        UniverseControllerRequestBinder.deepCopy(
            defaultUniverse.getUniverseDetails(), NodeTaskParams.class);
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    taskParams.expectedUniverseVersion = 3;

    List<String> masters =
        defaultUniverse.getUniverseDetails().nodeDetailsSet.stream()
            .filter(n -> !n.nodeName.equals("host-n1"))
            .filter(n -> n.isMaster || n.nodeName.equals("host-n4"))
            .map(n -> n.cloudInfo.private_ip)
            .collect(Collectors.toList());

    UniverseModifyBaseTest.mockMasterAndPeerRoles(mockClient, masters);

    TaskInfo taskInfo = submitTask(taskParams, "host-n1");
    assertEquals(Success, taskInfo.getTaskState());

    List<TaskInfo> subTasks = taskInfo.getSubTasks();
    Map<Integer, List<TaskInfo>> subTasksByPosition =
        subTasks.stream().collect(Collectors.groupingBy(TaskInfo::getPosition));
    assertRemoveNodeSequence(subTasksByPosition, RemoveType.WITH_MASTER, true, true);
  }

  @Test
  public void testRemoveUnknownNode() {
    setUp(false, 4, 3, false);
    NodeTaskParams taskParams =
        UniverseControllerRequestBinder.deepCopy(
            defaultUniverse.getUniverseDetails(), NodeTaskParams.class);
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    taskParams.expectedUniverseVersion = 3;
    assertThrows(PlatformServiceException.class, () -> submitTask(taskParams, "host-n9"));
  }

  @Test
  public void testRemoveNonExistentNode() {
    setUp(false, 4, 3, false);
    NodeTaskParams taskParams =
        UniverseControllerRequestBinder.deepCopy(
            defaultUniverse.getUniverseDetails(), NodeTaskParams.class);
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    taskParams.expectedUniverseVersion = 3;
    TaskInfo taskInfo = submitTask(taskParams, "host-n1");
    assertEquals(Success, taskInfo.getTaskState());
    List<TaskInfo> subTasks = taskInfo.getSubTasks();
    Map<Integer, List<TaskInfo>> subTasksByPosition =
        subTasks.stream().collect(Collectors.groupingBy(TaskInfo::getPosition));
    assertRemoveNodeSequence(subTasksByPosition, RemoveType.ONLY_TSERVER, true, false);
  }

  @Test
  /*
   * Do not allow removal of a healthy node with tablets assigned to it
   *   when there is no place to move tablets to.
   */
  public void testRemoveNodeHealthyNode() {
    setUp(true, 3, 3, false);
    String nodeToRemove = "host-n1";
    NodeDetails node = defaultUniverse.getNode(nodeToRemove);
    when(mockClient.getLeaderMasterHostAndPort())
        .thenReturn(HostAndPort.fromParts(node.cloudInfo.private_ip, node.masterRpcPort));
    setDumpEntitiesMock(defaultUniverse, nodeToRemove, true);
    NodeTaskParams taskParams =
        UniverseControllerRequestBinder.deepCopy(
            defaultUniverse.getUniverseDetails(), NodeTaskParams.class);
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    taskParams.expectedUniverseVersion = 3;

    TaskInfo taskInfo = submitTask(taskParams, nodeToRemove);
    assertEquals(Failure, taskInfo.getTaskState());
  }

  @Test
  /*
   * Similar to testRemoveNodeHealthyNode test.
   */
  public void testRemoveNodeHealthyNodeRF5() { // This should fail now.
    setUp(true, 5, 5, true);
    String nodeToRemove = "host-n1";
    NodeDetails node = defaultUniverse.getNode(nodeToRemove);
    when(mockClient.getLeaderMasterHostAndPort())
        .thenReturn(HostAndPort.fromParts(node.cloudInfo.private_ip, node.masterRpcPort));
    setDumpEntitiesMock(defaultUniverse, nodeToRemove, true);
    NodeTaskParams taskParams =
        UniverseControllerRequestBinder.deepCopy(
            defaultUniverse.getUniverseDetails(), NodeTaskParams.class);
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    taskParams.expectedUniverseVersion = 3;

    TaskInfo taskInfo = submitTask(taskParams, nodeToRemove);
    assertEquals(Failure, taskInfo.getTaskState());
  }

  @Test
  /*
   * We allow removing a node when there is no place to move the tablets
   *  (ex: number of node equals RF) if the node is unhealhy (no tablets assigned to it)
   */
  public void testRemoveNodeUnhealthyNode() {
    setUp(true, 3, 3, true);
    String nodeToRemove = "host-n1";
    NodeDetails node = defaultUniverse.getNode(nodeToRemove);
    when(mockClient.getLeaderMasterHostAndPort())
        .thenReturn(HostAndPort.fromParts(node.cloudInfo.private_ip, node.masterRpcPort));
    setDumpEntitiesMock(defaultUniverse, nodeToRemove, false);

    NodeTaskParams taskParams =
        UniverseControllerRequestBinder.deepCopy(
            defaultUniverse.getUniverseDetails(), NodeTaskParams.class);
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    taskParams.expectedUniverseVersion = 3;

    TaskInfo taskInfo = submitTask(taskParams, nodeToRemove);
    assertEquals(Success, taskInfo.getTaskState());

    List<TaskInfo> subTasks = taskInfo.getSubTasks();
    Map<Integer, List<TaskInfo>> subTasksByPosition =
        subTasks.stream().collect(Collectors.groupingBy(TaskInfo::getPosition));
    assertRemoveNodeSequence(subTasksByPosition, RemoveType.WITH_MASTER, true, false);
  }

  @Test
  public void testRemoveNodeRF5() {
    setUp(true, 6, 5, true);
    NodeTaskParams taskParams =
        UniverseControllerRequestBinder.deepCopy(
            defaultUniverse.getUniverseDetails(), NodeTaskParams.class);
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    taskParams.expectedUniverseVersion = 3;

    // There should be a single node without master
    NodeDetails masterReplacementNode =
        defaultUniverse.getUniverseDetails().nodeDetailsSet.stream()
            .filter(n -> !n.isMaster)
            .findFirst()
            .get();

    NodeDetails currentNode =
        defaultUniverse.getUniverseDetails().nodeDetailsSet.stream()
            .filter(n -> n.azUuid.equals(masterReplacementNode.azUuid))
            .filter(n -> n != masterReplacementNode)
            .findFirst()
            .get();

    List<String> masters =
        defaultUniverse.getUniverseDetails().nodeDetailsSet.stream()
            .filter(n -> !n.nodeName.equals(currentNode.getNodeName()))
            .filter(n -> n.isMaster || n.nodeName.equals(masterReplacementNode.getNodeName()))
            .map(n -> n.cloudInfo.private_ip)
            .collect(Collectors.toList());

    UniverseModifyBaseTest.mockMasterAndPeerRoles(mockClient, masters);
    TaskInfo taskInfo = submitTask(taskParams, currentNode.nodeName);
    assertEquals(taskInfo.getErrorMessage(), Success, taskInfo.getTaskState());

    List<TaskInfo> subTasks = taskInfo.getSubTasks();
    Map<Integer, List<TaskInfo>> subTasksByPosition =
        subTasks.stream().collect(Collectors.groupingBy(TaskInfo::getPosition));
    assertRemoveNodeSequence(subTasksByPosition, RemoveType.WITH_MASTER, true, true);
  }

  @Test
  public void testRemoveNodeAllowedState() {
    Set<NodeState> allowedStates = NodeState.allowedStatesForAction(NodeActionType.REMOVE);
    Set<NodeState> expectedStates =
        ImmutableSet.of(
            NodeState.Adding,
            NodeState.Live,
            NodeState.ToBeRemoved,
            NodeState.ToJoinCluster,
            NodeState.Stopped,
            NodeState.Starting,
            NodeState.Stopping,
            NodeState.Removing);
    assertEquals(expectedStates, allowedStates);
  }

  @Test
  public void testRemoveNodeRetries() {
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
    setUp(true, 4, 3, false);
    String nodeToRemove = "host-n1";
    NodeDetails node = defaultUniverse.getNode(nodeToRemove);
    lenient()
        .when(mockClient.getLeaderMasterHostAndPort())
        .thenReturn(HostAndPort.fromParts(node.cloudInfo.private_ip, node.masterRpcPort));
    setDumpEntitiesMock(defaultUniverse, nodeToRemove, true);
    NodeTaskParams taskParams =
        UniverseControllerRequestBinder.deepCopy(
            defaultUniverse.getUniverseDetails(), NodeTaskParams.class);
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    taskParams.expectedUniverseVersion = 3;
    taskParams.nodeName = nodeToRemove;
    super.verifyTaskRetries(
        defaultCustomer,
        CustomerTask.TaskType.Remove,
        CustomerTask.TargetType.Universe,
        defaultUniverse.getUniverseUUID(),
        TaskType.RemoveNodeFromUniverse,
        taskParams);
  }

  // Removing a master node starts a replacement master, which gets the universe key from YBA.
  @Test
  public void testRemoveMasterNodeFailsKmsCheckBeforeRemove() {
    setUp(true, 4, 3, false);
    setUpUniverseKeyInKms(defaultUniverse.getUniverseUUID(), false /* kmsWorks */);
    NodeTaskParams taskParams =
        UniverseControllerRequestBinder.deepCopy(
            defaultUniverse.getUniverseDetails(), NodeTaskParams.class);
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    taskParams.expectedUniverseVersion = 3;
    TaskInfo taskInfo = submitTask(taskParams, "host-n1");
    assertEquals(Failure, taskInfo.getTaskState());
    assertKmsCheckFailed(taskInfo);
    verify(mockNodeManager, never()).nodeCommand(eq(NodeManager.NodeCommandType.Control), any());
  }
}
