// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks;

import static com.yugabyte.yw.commissioner.tasks.UniverseTaskBase.VersionCheckMode.HA_ONLY;
import static com.yugabyte.yw.common.AssertHelper.assertJsonEqual;
import static com.yugabyte.yw.common.ModelFactory.createUniverse;
import static com.yugabyte.yw.models.TaskInfo.State.Failure;
import static com.yugabyte.yw.models.TaskInfo.State.Success;
import static org.hamcrest.CoreMatchers.containsString;
import static org.hamcrest.MatcherAssert.assertThat;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;
import static org.junit.Assert.fail;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyBoolean;
import static org.mockito.ArgumentMatchers.anyInt;
import static org.mockito.ArgumentMatchers.anyLong;
import static org.mockito.ArgumentMatchers.anyString;
import static org.mockito.Mockito.atLeastOnce;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.times;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;

import com.fasterxml.jackson.databind.JsonNode;
import com.google.common.collect.ImmutableList;
import com.google.common.collect.ImmutableMap;
import com.google.common.collect.ImmutableSet;
import com.google.common.net.HostAndPort;
import com.yugabyte.yw.commissioner.Commissioner;
import com.yugabyte.yw.commissioner.tasks.UniverseTaskBase.ServerType;
import com.yugabyte.yw.commissioner.tasks.params.NodeTaskParams;
import com.yugabyte.yw.common.ApiUtils;
import com.yugabyte.yw.common.NodeActionType;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.TestUtils;
import com.yugabyte.yw.common.config.impl.SettableRuntimeConfigFactory;
import com.yugabyte.yw.controllers.UniverseControllerRequestBinder;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.models.AvailabilityZone;
import com.yugabyte.yw.models.CustomerTask;
import com.yugabyte.yw.models.HighAvailabilityConfig;
import com.yugabyte.yw.models.NodeInstance;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.NodeDetails.NodeState;
import com.yugabyte.yw.models.helpers.TaskType;
import com.yugabyte.yw.nodeagent.ConfigureNodeExporterInput;
import java.util.ArrayList;
import java.util.Collections;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.UUID;
import java.util.function.Consumer;
import java.util.stream.Collectors;
import junitparams.JUnitParamsRunner;
import junitparams.Parameters;
import org.junit.Before;
import org.junit.Rule;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.mockito.ArgumentCaptor;
import org.mockito.junit.MockitoJUnit;
import org.mockito.junit.MockitoRule;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;
import org.yb.client.ChangeMasterClusterConfigResponse;
import org.yb.client.ListMasterRaftPeersResponse;
import org.yb.client.ListTabletServersResponse;
import play.libs.Json;

@RunWith(JUnitParamsRunner.class)
public class AddNodeToUniverseTest extends UniverseModifyBaseTest {
  public static final Logger LOG = LoggerFactory.getLogger(AddNodeToUniverseTest.class);

  @Rule public MockitoRule rule = MockitoJUnit.rule();

  private static final String DEFAULT_NODE_NAME = "host-n1";

  @Override
  @Before
  public void setUp() {
    super.setUp();

    ChangeMasterClusterConfigResponse ccr = new ChangeMasterClusterConfigResponse(1111, "", null);

    // Change one of the nodes' state to removed.
    setDefaultNodeState(defaultUniverse, NodeState.Removed, DEFAULT_NODE_NAME);
    setDefaultNodeState(onPremUniverse, NodeState.Removed, DEFAULT_NODE_NAME);

    // WaitForTServerHeartBeats mock.
    ListTabletServersResponse mockResponse = mock(ListTabletServersResponse.class);
    when(mockResponse.getTabletServersCount()).thenReturn(7);

    try {
      when(mockClient.waitForMaster(any(), anyLong())).thenReturn(true);
      when(mockClient.changeMasterClusterConfig(any())).thenReturn(ccr);
      when(mockClient.setFlag(any(), anyString(), anyString(), anyBoolean())).thenReturn(true);
      when(mockClient.listTabletServers()).thenReturn(mockResponse);
      ListMasterRaftPeersResponse listMastersResponse = mock(ListMasterRaftPeersResponse.class);
      when(listMastersResponse.getPeersList()).thenReturn(Collections.emptyList());
      when(mockClient.listMasterRaftPeers()).thenReturn(listMastersResponse);
      mockClockSyncResponse(mockNodeUniverseManager);
      mockLocaleCheckResponse(mockNodeUniverseManager);
      mockDbNodePortConnectivityResponse(mockNodeUniverseManager);
      when(mockClient.getLeaderMasterHostAndPort()).thenReturn(HostAndPort.fromHost("10.0.0.1"));
    } catch (Exception e) {
      fail();
    }

    mockWaits(mockClient, 4);
    when(mockClient.waitForLoadBalance(anyLong(), anyInt())).thenReturn(true);
    when(mockYBClient.getClientWithConfig(any())).thenReturn(mockClient);

    setFollowerLagMock();
    setLeaderlessTabletsMock();
  }

  // Updates one of the nodes using a passed consumer.
  private Universe.UniverseUpdater getNodeUpdater(String nodeName, Consumer<NodeDetails> consumer) {
    return universe -> {
      UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
      Set<NodeDetails> nodes = universeDetails.nodeDetailsSet;
      for (NodeDetails node : nodes) {
        if (node.nodeName.equals(nodeName)) {
          consumer.accept(node);
          break;
        }
      }
      universe.setUniverseDetails(universeDetails);
    };
  }

  private void setDefaultNodeState(
      Universe universe, final NodeState desiredState, String nodeName) {
    Universe.saveDetails(
        universe.getUniverseUUID(), getNodeUpdater(nodeName, node -> node.state = desiredState));
  }

  private void decomissionOnPremNode(String nodeName) {
    Universe.saveDetails(
        onPremUniverse.getUniverseUUID(),
        u -> {
          NodeDetails node = u.getNode(nodeName);
          node.state = NodeState.Decommissioned;
          NodeInstance.maybeGetByName(nodeName, node.nodeUuid)
              .ifPresent(
                  nodeInstance -> {
                    nodeInstance.setState(NodeInstance.State.FREE);
                    nodeInstance.setNodeName("");
                    nodeInstance.save();
                  });
        });
  }

  private TaskInfo submitTask(UUID universeUUID, String nodeName, int version) {
    return submitTask(universeUUID, defaultProvider, nodeName, version);
  }

  private TaskInfo submitTask(UUID universeUUID, Provider provider, String nodeName, int version) {
    Universe universe = Universe.getOrBadRequest(universeUUID);
    NodeTaskParams taskParams =
        UniverseControllerRequestBinder.deepCopy(
            universe.getUniverseDetails(), NodeTaskParams.class);
    taskParams.expectedUniverseVersion = version;
    taskParams.nodeName = nodeName;
    taskParams.setUniverseUUID(universe.getUniverseUUID());
    taskParams.azUuid = AvailabilityZone.getByCode(provider, AZ_CODE).getUuid();
    taskParams.creatingUser = defaultUser;
    try {
      UUID taskUUID = commissioner.submit(TaskType.AddNodeToUniverse, taskParams);
      // Set http context
      TestUtils.setFakeHttpContext(defaultUser);

      CustomerTask.create(
          defaultCustomer,
          universe.getUniverseUUID(),
          taskUUID,
          CustomerTask.TargetType.Universe,
          CustomerTask.TaskType.Add,
          DEFAULT_NODE_NAME);
      return waitForTask(taskUUID);
    } catch (InterruptedException e) {
      assertNull(e.getMessage());
    }
    return null;
  }

  private static final List<TaskType> ADD_NODE_TASK_SEQUENCE =
      ImmutableList.of(
          TaskType.InstanceExistCheck, // only if it wasn't decommissioned.
          TaskType.CheckLeaderlessTablets,
          TaskType.UpdateConsistencyCheck,
          TaskType.FreezeUniverse,
          TaskType.AnsibleUpdateNodeInfo,
          TaskType.RunHooks,
          TaskType.SetupYNP,
          TaskType.YNPProvisioning,
          TaskType.InstallNodeAgent,
          TaskType.SetNodeStatus, // to ServerSetup
          TaskType.RunHooks,
          TaskType.CheckDbNodePortConnectivity,
          TaskType.CheckLocale,
          TaskType.CheckGlibc,
          TaskType.AnsibleConfigureServers, // Gflags - master
          TaskType.AnsibleConfigureServers, // Gflags - tServer
          TaskType.SetNodeStatus, // ToJoinCluster
          TaskType.WaitForClockSync, // Ensure clock skew is low enough
          TaskType.MarkRollbackUnsafe,
          TaskType.AnsibleClusterServerCtl, // start process
          TaskType.UpdateNodeProcess,
          TaskType.WaitForServer,
          TaskType.WaitForServer, // wait for postgres to be up
          TaskType.SwamperTargetsFileUpdate,
          TaskType.ModifyBlackList, // unblacklist
          TaskType.WaitForTServerHeartBeats,
          TaskType.SetNodeState,
          TaskType.UniverseUpdateSucceeded);

  private static final List<JsonNode> ADD_NODE_TASK_EXPECTED_RESULTS =
      ImmutableList.of(
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()), // provisioned
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()), // CheckDbNodePortConnectivity
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()), // MarkRollbackUnsafe
          Json.toJson(ImmutableMap.of("process", "tserver", "command", "start")),
          Json.toJson(ImmutableMap.of("processType", "TSERVER", "isAdd", true)),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()), // unblacklist
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of("state", "Live")),
          Json.toJson(ImmutableMap.of()));

  // On-prem skips CheckDbNodePortConnectivity when a live node exists in the AZ.
  private static final List<TaskType> ADD_NODE_TASK_SEQUENCE_ON_PREM =
      ImmutableList.of(
          TaskType.InstanceExistCheck,
          TaskType.CheckLeaderlessTablets,
          TaskType.UpdateConsistencyCheck,
          TaskType.FreezeUniverse,
          TaskType.AnsibleUpdateNodeInfo,
          TaskType.RunHooks,
          TaskType.SetupYNP,
          TaskType.YNPProvisioning,
          TaskType.InstallNodeAgent,
          TaskType.SetNodeStatus, // to ServerSetup
          TaskType.RunHooks,
          TaskType.CheckLocale,
          TaskType.CheckGlibc,
          TaskType.AnsibleConfigureServers, // Gflags - master
          TaskType.AnsibleConfigureServers, // Gflags - tServer
          TaskType.SetNodeStatus, // ToJoinCluster
          TaskType.WaitForClockSync, // Ensure clock skew is low enough
          TaskType.MarkRollbackUnsafe,
          TaskType.AnsibleClusterServerCtl, // start process
          TaskType.UpdateNodeProcess,
          TaskType.WaitForServer,
          TaskType.WaitForServer, // wait for postgres to be up
          TaskType.SwamperTargetsFileUpdate,
          TaskType.ModifyBlackList, // unblacklist
          TaskType.WaitForTServerHeartBeats,
          TaskType.SetNodeState,
          TaskType.UniverseUpdateSucceeded);

  private static final List<JsonNode> ADD_NODE_TASK_ON_PREM_EXPECTED_RESULTS =
      ImmutableList.of(
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()), // provisioned
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()), // MarkRollbackUnsafe
          Json.toJson(ImmutableMap.of("process", "tserver", "command", "start")),
          Json.toJson(ImmutableMap.of("processType", "TSERVER", "isAdd", true)),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()), // unblacklist
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of("state", "Live")),
          Json.toJson(ImmutableMap.of()));

  private static final List<TaskType> ADD_NODE_TASK_DECOMISSIONED_NODE_SEQUENCE =
      ImmutableList.of(
          TaskType.CheckLeaderlessTablets,
          TaskType.PreflightNodeCheck,
          TaskType.UpdateConsistencyCheck,
          TaskType.FreezeUniverse,
          TaskType.SetNodeStatus,
          TaskType.AnsibleCreateServer,
          TaskType.AnsibleUpdateNodeInfo,
          TaskType.RunHooks,
          TaskType.SetupYNP,
          TaskType.YNPProvisioning,
          TaskType.InstallNodeAgent,
          TaskType.SetNodeStatus,
          TaskType.RunHooks,
          TaskType.CheckLocale,
          TaskType.CheckGlibc,
          TaskType.AnsibleConfigureServers, // Gflags - master
          TaskType.AnsibleConfigureServers, // Gflags - tServer
          TaskType.SetNodeStatus, // ToJoinCluster
          TaskType.WaitForClockSync, // Ensure clock skew is low enough
          TaskType.MarkRollbackUnsafe,
          TaskType.AnsibleClusterServerCtl, // start process (master/tServer)
          TaskType.UpdateNodeProcess, // update process name in DB
          TaskType.WaitForServer, // wait for process to come up
          TaskType.WaitForServer, // wait for postgres to be up
          TaskType.SwamperTargetsFileUpdate,
          TaskType.ModifyBlackList, // unblacklist
          TaskType.WaitForTServerHeartBeats,
          TaskType.SetNodeState, // Live
          TaskType.UniverseUpdateSucceeded);

  private static final List<JsonNode> ADD_NODE_TASK_DECOMISSIONED_NODE_EXPECTED_RESULTS =
      ImmutableList.of(
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()), // MarkRollbackUnsafe
          Json.toJson(ImmutableMap.of("process", "tserver", "command", "start")),
          Json.toJson(ImmutableMap.of("processType", "TSERVER", "isAdd", true)),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()), // unblacklist
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of("state", "Live")),
          Json.toJson(ImmutableMap.of()));

  private static final List<TaskType> WITH_MASTER_UNDER_REPLICATED =
      ImmutableList.of(
          TaskType.InstanceExistCheck,
          TaskType.CheckLeaderlessTablets,
          TaskType.UpdateConsistencyCheck,
          TaskType.FreezeUniverse,
          TaskType.AnsibleUpdateNodeInfo,
          TaskType.RunHooks,
          TaskType.SetupYNP,
          TaskType.YNPProvisioning,
          TaskType.InstallNodeAgent,
          TaskType.SetNodeStatus, // provisioned
          TaskType.RunHooks,
          TaskType.CheckDbNodePortConnectivity,
          TaskType.CheckLocale,
          TaskType.CheckGlibc,
          TaskType.AnsibleConfigureServers, // install software, under-replicated
          TaskType.AnsibleConfigureServers, // GFlags master
          TaskType.AnsibleConfigureServers, // Gflags tServer
          TaskType.SetNodeStatus, // To join cluster
          TaskType.WaitForClockSync, // Ensure clock skew is low enough
          TaskType.AnsibleClusterServerCtl,
          TaskType.MarkRollbackUnsafe, // before ChangeMasterConfig
          TaskType.ChangeMasterConfig, // master done
          TaskType.CheckFollowerLag, // master done
          TaskType.WaitForServer,
          TaskType.UpdateNodeProcess,
          TaskType.AnsibleClusterServerCtl,
          TaskType.UpdateNodeProcess,
          TaskType.WaitForServer, // tServer
          TaskType.WaitForServer, // wait for postgres to be up
          TaskType.SwamperTargetsFileUpdate,
          TaskType.ModifyBlackList, // unblacklist (MarkRollbackUnsafe already done)
          TaskType.WaitForTServerHeartBeats,
          TaskType.AnsibleConfigureServers, // add Master
          TaskType.AnsibleConfigureServers,
          TaskType.SetFlagInMemory,
          TaskType.SetFlagInMemory,
          TaskType.SetNodeState,
          TaskType.UniverseUpdateSucceeded);

  private static final List<JsonNode> WITH_MASTER_UNDER_REPLICATED_RESULTS =
      ImmutableList.of(
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()), // CheckDbNodePortConnectivity
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of("process", "master", "command", "start")),
          Json.toJson(ImmutableMap.of()), // MarkRollbackUnsafe
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of("processType", "MASTER", "isAdd", true)),
          Json.toJson(ImmutableMap.of("process", "tserver", "command", "start")),
          Json.toJson(ImmutableMap.of("processType", "TSERVER", "isAdd", true)),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()), // unblacklist
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of("state", "Live")),
          Json.toJson(ImmutableMap.of()));

  private void assertAddNodeSequence(
      Map<Integer, List<TaskInfo>> subTasksByPosition,
      boolean isNodeDecomissioned,
      boolean masterUnderReplicated,
      boolean isOnPrem) {
    assertAddNodeSequence(
        subTasksByPosition, isNodeDecomissioned, masterUnderReplicated, isOnPrem, true);
  }

  private void assertAddNodeSequence(
      Map<Integer, List<TaskInfo>> subTasksByPosition,
      boolean isNodeDecomissioned,
      boolean masterUnderReplicated,
      boolean isOnPrem,
      boolean hasConnectivityCheck) {
    int position = 0;
    List<TaskType> expectedTaskSequence = ADD_NODE_TASK_SEQUENCE;
    List<JsonNode> taskExpectedResults = ADD_NODE_TASK_EXPECTED_RESULTS;
    if (isNodeDecomissioned) {
      expectedTaskSequence = ADD_NODE_TASK_DECOMISSIONED_NODE_SEQUENCE;
      taskExpectedResults = ADD_NODE_TASK_DECOMISSIONED_NODE_EXPECTED_RESULTS;
    } else if (masterUnderReplicated) {
      expectedTaskSequence = WITH_MASTER_UNDER_REPLICATED;
      taskExpectedResults = WITH_MASTER_UNDER_REPLICATED_RESULTS;
    } else if (isOnPrem) {
      expectedTaskSequence = ADD_NODE_TASK_SEQUENCE_ON_PREM;
      taskExpectedResults = ADD_NODE_TASK_ON_PREM_EXPECTED_RESULTS;
    }
    if (!hasConnectivityCheck) {
      List<TaskType> filtered = new ArrayList<>();
      List<JsonNode> filteredResults = new ArrayList<>();
      for (int i = 0; i < expectedTaskSequence.size(); i++) {
        if (expectedTaskSequence.get(i) != TaskType.CheckDbNodePortConnectivity) {
          filtered.add(expectedTaskSequence.get(i));
          filteredResults.add(taskExpectedResults.get(i));
        }
      }
      expectedTaskSequence = filtered;
      taskExpectedResults = filteredResults;
    }
    for (TaskType expectedTaskType : expectedTaskSequence) {
      List<TaskInfo> tasks = subTasksByPosition.get(position);
      assertEquals("At position: " + position, expectedTaskType, tasks.get(0).getTaskType());
      JsonNode expectedResults = taskExpectedResults.get(position);
      List<JsonNode> taskDetails =
          tasks.stream().map(TaskInfo::getTaskParams).collect(Collectors.toList());
      assertJsonEqual(
          "At position: " + position + " taskType " + expectedTaskType,
          expectedResults,
          taskDetails.get(0));
      position++;
    }
  }

  private void verifyMasterAddressUpdateAffectedNodes(
      Map<Integer, List<TaskInfo>> subTasksByPosition, int expectedTotalNodes) {
    int expectedSubTaskMatchCount = 2;
    for (Map.Entry<Integer, List<TaskInfo>> entry : subTasksByPosition.entrySet()) {
      if (entry.getValue().stream().anyMatch(t -> t.getTaskType() == TaskType.SetFlagInMemory)) {
        JsonNode node = entry.getValue().get(0).getTaskParams().get("serverType");
        assertTrue(node != null && !node.isNull());
        if (node.asText().equalsIgnoreCase("TSERVER")) {
          assertEquals(expectedTotalNodes, entry.getValue().size());
          expectedSubTaskMatchCount--;
        } else if (node.asText().equalsIgnoreCase("MASTER")) {
          assertEquals(expectedTotalNodes, entry.getValue().size());
          expectedSubTaskMatchCount--;
        }
      }
    }
    assertEquals(0, expectedSubTaskMatchCount);
  }

  @Test
  @Parameters({"true", "false"})
  public void testAddNodeSuccess(boolean isHAConfig) throws Exception {

    if (isHAConfig) {
      SettableRuntimeConfigFactory factory =
          app.injector().instanceOf(SettableRuntimeConfigFactory.class);
      factory.globalRuntimeConf().setValue("yb.universe_version_check_mode", HA_ONLY.name());
      HighAvailabilityConfig.create("clusterKey");
    }
    mockWaits(mockClient, 3);
    when(mockYBClient.getUniverseClient(any())).thenReturn(mockClient);
    when(mockYBClient.getClient(any(), any())).thenReturn(mockClient);
    when(mockYBClient.getClientWithConfig(any())).thenReturn(mockClient);
    TaskInfo taskInfo = submitTask(defaultUniverse.getUniverseUUID(), DEFAULT_NODE_NAME, 3);
    assertEquals(Success, taskInfo.getTaskState());

    verify(mockNodeManager, times(7)).nodeCommand(any(), any());
    List<TaskInfo> subTasks = taskInfo.getSubTasks();
    Map<Integer, List<TaskInfo>> subTasksByPosition =
        subTasks.stream().collect(Collectors.groupingBy(TaskInfo::getPosition));
    assertAddNodeSequence(subTasksByPosition, false, false, false);
    // The universe serves node_exporter over plain HTTP, which the new node already does.
    verify(mockNodeAgentClient, never()).runConfigureNodeExporter(any(), any(), any());

    if (isHAConfig) {
      // In HA config mode, we expect any save of universe details to result in
      // a bump on the cluster config version. The actual number depends on the
      // number of invocations of saveUniverseDetails, so it can vary but the
      // important thing is that it is much more than the other case.
      verify(mockClient, times(14)).changeMasterClusterConfig(any());
    } else {
      verify(mockClient, times(1)).changeMasterClusterConfig(any());
    }
  }

  @Test
  public void testAddNodeToNodeExporterTlsUniverse() {
    mockWaits(mockClient, 3);
    when(mockYBClient.getUniverseClient(any())).thenReturn(mockClient);
    when(mockYBClient.getClient(any(), any())).thenReturn(mockClient);
    when(mockYBClient.getClientWithConfig(any())).thenReturn(mockClient);
    Universe.saveDetails(
        defaultUniverse.getUniverseUUID(),
        u -> u.updateConfig(ImmutableMap.of(Universe.NODE_EXPORTER_HTTPS, "true")));
    TaskInfo taskInfo = submitTask(defaultUniverse.getUniverseUUID(), DEFAULT_NODE_NAME, 4);
    assertEquals(Success, taskInfo.getTaskState());
    // The configure step points the new node's exporter at the certs it placed.
    ArgumentCaptor<ConfigureNodeExporterInput> input =
        ArgumentCaptor.forClass(ConfigureNodeExporterInput.class);
    verify(mockNodeAgentClient, atLeastOnce())
        .runConfigureNodeExporter(any(), input.capture(), any());
    assertTrue(input.getValue().getTlsEnabled());
    assertTrue(input.getValue().getCertFile().endsWith(".crt"));
  }

  @Test
  public void testAddNodeOnPremSuccess() throws Exception {
    mockWaits(mockClient, 3);
    TaskInfo taskInfo =
        submitTask(onPremUniverse.getUniverseUUID(), onPremProvider, DEFAULT_NODE_NAME, 3);
    assertEquals(Success, taskInfo.getTaskState());

    verify(mockNodeManager, times(7)).nodeCommand(any(), any());
    List<TaskInfo> subTasks = taskInfo.getSubTasks();
    Map<Integer, List<TaskInfo>> subTasksByPosition =
        subTasks.stream().collect(Collectors.groupingBy(TaskInfo::getPosition));
    assertAddNodeSequence(subTasksByPosition, false, false, true);
  }

  @Test
  public void testAddNodeOnPremYugabyteSshUserRejected() {
    onPremProvider.getDetails().sshUser = "yugabyte";
    onPremProvider.save();
    PlatformServiceException e =
        assertThrows(
            PlatformServiceException.class,
            () ->
                submitTask(onPremUniverse.getUniverseUUID(), onPremProvider, DEFAULT_NODE_NAME, 3));
    assertThat(e.getMessage(), containsString("SSH user cannot be 'yugabyte'"));
  }

  @Test
  public void testAddNodeOnPremSuccessForDecommissionedNode() throws Exception {
    mockWaits(mockClient, 4);
    decomissionOnPremNode(DEFAULT_NODE_NAME);
    TaskInfo taskInfo =
        submitTask(onPremUniverse.getUniverseUUID(), onPremProvider, DEFAULT_NODE_NAME, 4);
    assertEquals(Success, taskInfo.getTaskState());

    verify(mockNodeManager, times(8)).nodeCommand(any(), any());
    List<TaskInfo> subTasks = taskInfo.getSubTasks();
    Map<Integer, List<TaskInfo>> subTasksByPosition =
        subTasks.stream().collect(Collectors.groupingBy(TaskInfo::getPosition));
    assertAddNodeSequence(subTasksByPosition, true, false, false);
  }

  /** The re-added node gets a new machine, so the cloud recorded for its old one is dropped. */
  @Test
  public void testAddNodeOnPremForDecommissionedNodeClearsRecordedCloud() throws Exception {
    mockWaits(mockClient, 4);
    decomissionOnPremNode(DEFAULT_NODE_NAME);
    // A node decommissioned by an earlier YBA version still has its old machine's cloud.
    Universe universe =
        Universe.saveDetails(
            onPremUniverse.getUniverseUUID(),
            getNodeUpdater(DEFAULT_NODE_NAME, node -> node.cloudInfo.physicalCloud = "aws"));
    TaskInfo taskInfo =
        submitTask(
            universe.getUniverseUUID(), onPremProvider, DEFAULT_NODE_NAME, universe.getVersion());
    assertEquals(Success, taskInfo.getTaskState());

    NodeDetails node =
        Universe.getOrBadRequest(onPremUniverse.getUniverseUUID()).getNode(DEFAULT_NODE_NAME);
    assertNull(node.cloudInfo.physicalCloud);
  }

  @Test
  public void testAddNodeOnPrem_FailedPreflightCheck() throws Exception {
    mockWaits(mockClient, 4);
    preflightResponse.message = "{\"test\": false}";
    decomissionOnPremNode(DEFAULT_NODE_NAME);
    TaskInfo taskInfo =
        submitTask(onPremUniverse.getUniverseUUID(), onPremProvider, DEFAULT_NODE_NAME, 4);
    assertEquals(Failure, taskInfo.getTaskState());

    verify(mockNodeManager, times(1)).nodeCommand(any(), any());
    assertThat(
        taskInfo.getSubTasks().stream()
            .filter(t -> t.getTaskType() == TaskType.PreflightNodeCheck)
            .findFirst()
            .get()
            .getErrorMessage(),
        containsString(
            "Failed preflight checks for node host-n1. Code: 1. Output: {\"test\": false}"));

    // Node must not be reserved on failure.
    assertFalse(NodeInstance.maybeGetByName(DEFAULT_NODE_NAME).isPresent());
  }

  @Test
  public void testAddNodeWithUnderReplicatedMaster() {
    UniverseModifyBaseTest.mockMasterAndPeerRoles(
        mockClient, ImmutableList.of("10.0.0.1", "10.0.0.2", "10.0.0.3"));

    verify(mockNodeManager, never()).nodeCommand(any(), any());
    Universe.saveDetails(
        defaultUniverse.getUniverseUUID(),
        getNodeUpdater(
            DEFAULT_NODE_NAME,
            node -> {
              node.isMaster = false;
              node.isTserver = false;
            }));

    TaskInfo taskInfo = submitTask(defaultUniverse.getUniverseUUID(), DEFAULT_NODE_NAME, 4);
    assertEquals(Success, taskInfo.getTaskState());

    // 5 calls for setting up the server and then 6 calls for setting the conf files.
    verify(mockNodeManager, times(7)).nodeCommand(any(), any());
    List<TaskInfo> subTasks = taskInfo.getSubTasks();
    Map<Integer, List<TaskInfo>> subTasksByPosition =
        subTasks.stream().collect(Collectors.groupingBy(TaskInfo::getPosition));
    assertAddNodeSequence(subTasksByPosition, false, true, false);
    verifyMasterAddressUpdateAffectedNodes(subTasksByPosition, 3);
  }

  // PLAT-23125: a node that gains a master gets one fail-fast refresh, after the address updates.
  @Test
  public void testAddNodeWithUnderReplicatedMasterRewritesOtelCollector() {
    UniverseModifyBaseTest.mockMasterAndPeerRoles(
        mockClient, ImmutableList.of("10.0.0.1", "10.0.0.2", "10.0.0.3"));
    Universe.saveDetails(
        defaultUniverse.getUniverseUUID(),
        getNodeUpdater(
            DEFAULT_NODE_NAME,
            node -> {
              node.isMaster = false;
              node.isTserver = false;
            }));
    Universe universe = enableMetricsExport(defaultUniverse.getUniverseUUID());

    TaskInfo taskInfo =
        submitTask(universe.getUniverseUUID(), DEFAULT_NODE_NAME, universe.getVersion());
    assertEquals(Success, taskInfo.getTaskState());

    List<TaskInfo> refreshes =
        taskInfo.getSubTasks().stream()
            .filter(t -> t.getTaskType() == TaskType.ManageOtelCollector)
            .collect(Collectors.toList());
    assertEquals(1, refreshes.size());
    assertEquals(DEFAULT_NODE_NAME, refreshes.get(0).getTaskParams().get("nodeName").asText());
    assertFalse(refreshes.get(0).getTaskParams().get("ignoreErrors").asBoolean());
    int lastAddressUpdate =
        taskInfo.getSubTasks().stream()
            .filter(
                t ->
                    t.getTaskType() == TaskType.AnsibleConfigureServers
                        && t.getTaskParams().path("updateMasterAddrsOnly").asBoolean())
            .mapToInt(TaskInfo::getPosition)
            .max()
            .getAsInt();
    assertTrue(refreshes.get(0).getPosition() > lastAddressUpdate);
    assertOtelRewritesRunLast(taskInfo);
  }

  @Test
  public void testAddDedicatedMasterNodeIsNotLoadBalancerTarget() {
    // PLAT-23221: a master-only node must not be registered with the load balancer.
    UniverseModifyBaseTest.mockMasterAndPeerRoles(
        mockClient, ImmutableList.of("10.0.0.1", "10.0.0.2", "10.0.0.3"));
    Universe.saveDetails(
        defaultUniverse.getUniverseUUID(),
        u -> {
          Cluster primary = u.getUniverseDetails().getPrimaryCluster();
          ApiUtils.configureDedicatedMasterFields(primary.userIntent);
          primary.userIntent.enableLB = true;
          primary.placementInfo.azStream().forEach(az -> az.lbName = "lb1");
          NodeDetails node = u.getNode(DEFAULT_NODE_NAME);
          node.dedicatedTo = ServerType.MASTER;
          node.isMaster = false;
          node.isTserver = false;
        });

    TaskInfo taskInfo = submitTask(defaultUniverse.getUniverseUUID(), DEFAULT_NODE_NAME, -1);
    assertEquals(Success, taskInfo.getTaskState());

    assertTrue(
        taskInfo.getSubTasks().stream()
            .noneMatch(t -> t.getTaskType() == TaskType.ManageLoadBalancerGroup));
    verify(cloudAPI, never()).manageNodeGroup(any(), any(), any(), any(), any(), any());
  }

  @Test
  public void testAddUnknownNode() {
    PlatformServiceException exception =
        assertThrows(
            PlatformServiceException.class,
            () -> submitTask(defaultUniverse.getUniverseUUID(), "host-n9", 3));
    assertEquals("No node host-n9 is found in universe Test Universe", exception.getMessage());
    verify(mockNodeManager, times(0)).nodeCommand(any(), any());
  }

  @Test
  public void testAddNodeWithUnderReplicatedMaster_WithReadOnlyCluster_NodeFromPrimary() {
    Universe universe = createUniverse("Demo");
    // No masters.
    universe =
        Universe.saveDetails(
            universe.getUniverseUUID(),
            ApiUtils.mockUniverseUpdaterWithInactiveAndReadReplicaNodes(false, 1));
    setDefaultGFlags(universe);

    // Change one of the nodes' state to removed.
    setDefaultNodeState(universe, NodeState.Removed, DEFAULT_NODE_NAME);

    TaskInfo taskInfo = submitTask(universe.getUniverseUUID(), DEFAULT_NODE_NAME, 4);
    assertEquals(Failure, taskInfo.getTaskState());
    verify(mockNodeManager, times(7)).nodeCommand(any(), any());
    List<TaskInfo> subTasks = taskInfo.getSubTasks();
    Map<Integer, List<TaskInfo>> subTasksByPosition =
        subTasks.stream().collect(Collectors.groupingBy(TaskInfo::getPosition));
    assertAddNodeSequence(
        subTasksByPosition, false, true, false, false /* no AZ setup, skip connectivity check */);
  }

  @Test
  public void testAddNodeWithUnderReplicatedMaster_WithReadOnlyCluster_NodeFromReadReplica() {
    Universe universe = createUniverse("Demo");
    universe =
        Universe.saveDetails(
            universe.getUniverseUUID(),
            univ -> {
              univ.getUniverseDetails().getPrimaryCluster().userIntent.replicationFactor = 5;
            });
    universe =
        Universe.saveDetails(
            universe.getUniverseUUID(),
            ApiUtils.mockUniverseUpdaterWithInactiveAndReadReplicaNodes(true, 1));
    setDefaultGFlags(universe);

    // Change one of the nodes' state to removed.
    setDefaultNodeState(universe, NodeState.Removed, "yb-tserver-0");

    TaskInfo taskInfo = submitTask(universe.getUniverseUUID(), "yb-tserver-0", 5);
    assertEquals(Success, taskInfo.getTaskState());
    verify(mockNodeManager, times(7)).nodeCommand(any(), any());
    List<TaskInfo> subTasks = taskInfo.getSubTasks();
    Map<Integer, List<TaskInfo>> subTasksByPosition =
        subTasks.stream().collect(Collectors.groupingBy(TaskInfo::getPosition));
    assertAddNodeSequence(
        subTasksByPosition, false, false, false, false /* no AZ setup, skip connectivity check */);
  }

  private void setDefaultGFlags(Universe universe) {
    Universe.UniverseUpdater updater =
        universe1 -> {
          UniverseDefinitionTaskParams universeDetails = universe1.getUniverseDetails();
          Map<String, String> gflags = new HashMap<>();
          gflags.put("foo", "bar");

          Cluster primaryCluster = universeDetails.getPrimaryCluster();
          primaryCluster.userIntent.masterGFlags = gflags;
          primaryCluster.userIntent.tserverGFlags = gflags;

          List<Cluster> readOnlyClusters = universeDetails.getReadOnlyClusters();
          if (readOnlyClusters.size() > 0) {
            readOnlyClusters.get(0).userIntent.masterGFlags = gflags;
            readOnlyClusters.get(0).userIntent.tserverGFlags = gflags;
          }
        };
    Universe.saveDetails(universe.getUniverseUUID(), updater);
  }

  @Test
  public void testAddNodeAllowedState() {
    Set<NodeState> allowedStates = NodeState.allowedStatesForAction(NodeActionType.ADD);
    Set<NodeState> expectedStates =
        ImmutableSet.of(
            NodeState.Removed,
            NodeState.Decommissioned,
            NodeState.ToBeAdded,
            NodeState.InstanceCreated,
            NodeState.ServerSetup,
            NodeState.ToJoinCluster,
            NodeState.Provisioned,
            NodeState.SoftwareInstalled,
            NodeState.Adding);
    assertEquals(expectedStates, allowedStates);
  }

  @Test
  public void testAddNodeRetries() {
    // This is set up with under-replicated master to execute master addition flow.
    UniverseModifyBaseTest.mockMasterAndPeerRoles(
        mockClient, ImmutableList.of("10.0.0.1", "10.0.0.2", "10.0.0.3"));
    verify(mockNodeManager, never()).nodeCommand(any(), any());
    Universe universe =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            getNodeUpdater(DEFAULT_NODE_NAME, node -> node.isMaster = false));

    NodeTaskParams taskParams = new NodeTaskParams();
    taskParams.clusters.addAll(universe.getUniverseDetails().clusters);
    taskParams.nodeDetailsSet = new HashSet<>(universe.getUniverseDetails().nodeDetailsSet);
    taskParams.expectedUniverseVersion = universe.getVersion();
    taskParams.nodeName = DEFAULT_NODE_NAME;
    taskParams.setUniverseUUID(universe.getUniverseUUID());
    taskParams.azUuid = AvailabilityZone.getByCode(defaultProvider, AZ_CODE).getUuid();
    taskParams.creatingUser = defaultUser;
    TestUtils.setFakeHttpContext(defaultUser);
    super.verifyTaskRetries(
        defaultCustomer,
        CustomerTask.TaskType.Add,
        CustomerTask.TargetType.Universe,
        universe.getUniverseUUID(),
        TaskType.AddNodeToUniverse,
        taskParams);
    checkUniverseNodesStates(taskParams.getUniverseUUID());
  }

  // A retry re-reads isMaster=true, so addMaster is false; the refresh must still be planned.
  @Test
  public void testAddNodeRetriesWithMetricsExport() {
    UniverseModifyBaseTest.mockMasterAndPeerRoles(
        mockClient, ImmutableList.of("10.0.0.1", "10.0.0.2", "10.0.0.3"));
    Universe.saveDetails(
        defaultUniverse.getUniverseUUID(),
        getNodeUpdater(DEFAULT_NODE_NAME, node -> node.isMaster = false));
    Universe universe = enableMetricsExport(defaultUniverse.getUniverseUUID());

    NodeTaskParams taskParams = new NodeTaskParams();
    taskParams.clusters.addAll(universe.getUniverseDetails().clusters);
    taskParams.nodeDetailsSet = new HashSet<>(universe.getUniverseDetails().nodeDetailsSet);
    taskParams.expectedUniverseVersion = universe.getVersion();
    taskParams.nodeName = DEFAULT_NODE_NAME;
    taskParams.setUniverseUUID(universe.getUniverseUUID());
    taskParams.azUuid = AvailabilityZone.getByCode(defaultProvider, AZ_CODE).getUuid();
    taskParams.creatingUser = defaultUser;
    TestUtils.setFakeHttpContext(defaultUser);
    super.verifyTaskRetries(
        defaultCustomer,
        CustomerTask.TaskType.Add,
        CustomerTask.TargetType.Universe,
        universe.getUniverseUUID(),
        TaskType.AddNodeToUniverse,
        taskParams);
  }

  @Test
  public void testAddNodeIsAbortable() {
    // The task list reports abortable from the @Abortable annotation, which gates the Abort button.
    assertTrue(Commissioner.isTaskTypeAbortable(TaskType.AddNodeToUniverse));
    assertTrue(Commissioner.isTaskTypeAbortable(TaskType.RollbackAddNodeToUniverse));
  }
}
