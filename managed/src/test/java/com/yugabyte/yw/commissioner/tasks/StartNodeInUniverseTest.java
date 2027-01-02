// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks;

import static com.yugabyte.yw.common.AssertHelper.assertJsonEqual;
import static com.yugabyte.yw.common.ModelFactory.createUniverse;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;
import static org.junit.Assert.fail;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyBoolean;
import static org.mockito.ArgumentMatchers.anyLong;
import static org.mockito.ArgumentMatchers.anyString;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.doAnswer;
import static org.mockito.Mockito.lenient;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.times;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;

import com.fasterxml.jackson.databind.JsonNode;
import com.fasterxml.jackson.databind.node.ObjectNode;
import com.google.common.collect.ImmutableList;
import com.google.common.collect.ImmutableMap;
import com.google.common.net.HostAndPort;
import com.yugabyte.yw.commissioner.tasks.UniverseTaskBase.ServerType;
import com.yugabyte.yw.commissioner.tasks.params.NodeTaskParams;
import com.yugabyte.yw.common.ApiUtils;
import com.yugabyte.yw.common.NodeManager;
import com.yugabyte.yw.common.NodeUniverseContext;
import com.yugabyte.yw.common.PlacementInfoUtil;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.ShellResponse;
import com.yugabyte.yw.common.TestUtils;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.ClusterType;
import com.yugabyte.yw.models.AvailabilityZone;
import com.yugabyte.yw.models.CustomerTask;
import com.yugabyte.yw.models.Region;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.NodeDetails.NodeState;
import com.yugabyte.yw.models.helpers.PlacementInfo;
import com.yugabyte.yw.models.helpers.TaskType;
import java.util.Arrays;
import java.util.Collections;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.UUID;
import java.util.stream.Collectors;
import junitparams.JUnitParamsRunner;
import junitparams.Parameters;
import org.junit.Before;
import org.junit.Rule;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.mockito.junit.MockitoJUnit;
import org.mockito.junit.MockitoRule;
import org.yb.client.ChangeMasterClusterConfigResponse;
import org.yb.client.GetMasterClusterConfigResponse;
import org.yb.client.ListMasterRaftPeersResponse;
import org.yb.client.YBClientApi;
import org.yb.master.CatalogEntityInfo;
import play.libs.Json;

@RunWith(JUnitParamsRunner.class)
public class StartNodeInUniverseTest extends CommissionerBaseTest {

  @Rule public MockitoRule rule = MockitoJUnit.rule();

  private Universe defaultUniverse;

  private YBClientApi mockClient;

  private Region region;

  @Before
  public void setUp() {
    mockClient = mock(YBClientApi.class);
    when(mockClient.waitForServer(any(), anyLong())).thenReturn(true);
    try {
      when(mockClient.waitForMaster(any(), anyLong())).thenReturn(true);
      when(mockClient.setFlag(any(), anyString(), anyString(), anyBoolean())).thenReturn(true);

      ListMasterRaftPeersResponse listMastersResponse = mock(ListMasterRaftPeersResponse.class);
      when(listMastersResponse.getPeersList()).thenReturn(Collections.emptyList());
      when(mockClient.listMasterRaftPeers()).thenReturn(listMastersResponse);
      CatalogEntityInfo.SysClusterConfigEntryPB.Builder configBuilder =
          CatalogEntityInfo.SysClusterConfigEntryPB.newBuilder().setVersion(1);
      lenient()
          .when(mockClient.getMasterClusterConfig())
          .thenReturn(new GetMasterClusterConfigResponse(1111, "", configBuilder.build(), null));
      lenient()
          .when(mockClient.changeMasterClusterConfig(any()))
          .thenReturn(new ChangeMasterClusterConfigResponse(1112, "", null));
      mockClockSyncResponse(mockNodeUniverseManager);
    } catch (Exception e) {
      fail();
    }
    when(mockYBClient.getUniverseClient(any())).thenReturn(mockClient);
    when(mockYBClient.getClient(any(), any())).thenReturn(mockClient);
    when(mockYBClient.getClientWithConfig(any())).thenReturn(mockClient);
    region = Region.create(defaultProvider, "region-1", "Region 1", "yb-image-1");
    AvailabilityZone.createOrThrow(region, "az-1", "AZ 1", "subnet-1");
    // create default universe
    UniverseDefinitionTaskParams.UserIntent userIntent =
        new UniverseDefinitionTaskParams.UserIntent();
    userIntent.numNodes = 3;
    userIntent.ybSoftwareVersion = "yb-version";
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
        ApiUtils.mockUniverseUpdater(userIntent, true /* setMasters */));

    Map<String, String> gflags = new HashMap<>();
    gflags.put("foo", "bar");
    defaultUniverse.getUniverseDetails().getPrimaryCluster().userIntent.masterGFlags = gflags;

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
    UniverseModifyBaseTest.mockGetMasterRegistrationResponse(
        mockClient, ImmutableList.of("10.0.0.1"), Collections.emptyList());

    setFollowerLagMock();
    when(mockClient.getLeaderMasterHostAndPort()).thenReturn(HostAndPort.fromHost("10.0.0.1"));
    doAnswer(
            inv -> {
              ObjectNode res = Json.mapper().createObjectNode();
              res.put("response", "success");
              return res;
            })
        .when(mockYsqlQueryExecutor)
        .executeQueryInNodeShell(any(), any(), any(), anyBoolean(), anyBoolean());
    // Comprehensive prechecks add CheckNodeCommandExecution; this class asserts exact sequences.
    factory
        .globalRuntimeConf()
        .setValue(UniverseConfKeys.enableComprehensivePrechecks.getKey(), "false");
  }

  private void mockNodeCommandExecutionCheck(boolean reachable) {
    lenient()
        .when(
            mockNodeUniverseManager.runCommand(
                any(NodeUniverseContext.class),
                eq(Arrays.asList("echo", "command-execution-test"))))
        .thenReturn(
            reachable
                ? ShellResponse.create(0, "Command output:\ncommand-execution-test")
                : ShellResponse.create(ShellResponse.ERROR_CODE_GENERIC_ERROR, "timed out"));
  }

  private boolean hasCheckNodeCommandExecution(TaskInfo taskInfo) {
    return taskInfo.getSubTasks().stream()
        .anyMatch(t -> t.getTaskType() == TaskType.CheckNodeCommandExecution);
  }

  private TaskInfo submitTask(NodeTaskParams taskParams, String nodeName) {
    taskParams.clusters.addAll(
        Universe.getOrBadRequest(taskParams.getUniverseUUID()).getUniverseDetails().clusters);
    taskParams.expectedUniverseVersion = -1;
    taskParams.nodeName = nodeName;
    try {
      UUID taskUUID = commissioner.submit(TaskType.StartNodeInUniverse, taskParams);
      return waitForTask(taskUUID);
    } catch (InterruptedException e) {
      assertNull(e.getMessage());
    }
    return null;
  }

  private Universe setMasters(Universe universe, String... nodeNames) {
    UUID primaryClusterUuid = universe.getUniverseDetails().getPrimaryCluster().uuid;
    return Universe.saveDetails(
        universe.getUniverseUUID(),
        univ -> {
          Arrays.stream(nodeNames)
              .map(name -> univ.getNode(name))
              .filter(node -> primaryClusterUuid.equals(node.placementUuid))
              .forEach(node -> node.isMaster = true);
        });
  }

  List<TaskType> START_NODE_TASK_SEQUENCE =
      ImmutableList.of(
          TaskType.UpdateConsistencyCheck,
          TaskType.FreezeUniverse,
          TaskType.SetNodeState,
          TaskType.WaitForClockSync, // Ensure clock skew is low enough
          TaskType.AnsibleConfigureServers,
          TaskType.AnsibleClusterServerCtl,
          TaskType.WaitForServer,
          TaskType.WaitForServer,
          TaskType.CheckFollowerLag,
          TaskType.SetNodeState,
          TaskType.SwamperTargetsFileUpdate,
          TaskType.UniverseUpdateSucceeded);

  List<JsonNode> START_NODE_TASK_EXPECTED_RESULTS =
      ImmutableList.of(
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of("state", "Starting")),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of("process", "tserver", "command", "start")),
          Json.toJson(ImmutableMap.of("serverType", "TSERVER")),
          Json.toJson(ImmutableMap.of("serverType", "YSQLSERVER")),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of("state", "Live")),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()));

  List<TaskType> WITH_MASTER_UNDER_REPLICATED =
      ImmutableList.of(
          TaskType.UpdateConsistencyCheck,
          TaskType.FreezeUniverse,
          TaskType.SetNodeState,
          TaskType.WaitForClockSync, // Ensure clock skew is low enough
          TaskType.AnsibleConfigureServers,
          TaskType.AnsibleConfigureServers,
          TaskType.AnsibleConfigureServers,
          // Start master.
          TaskType.AnsibleClusterServerCtl,
          // Set master to true.
          TaskType.UpdateNodeProcess,
          TaskType.WaitForServer,
          TaskType.ModifyBlackList, // clear master leader blacklist before add
          TaskType.ChangeMasterConfig,
          TaskType.CheckFollowerLag,
          // Start of master address update subtasks from MasterInfoUpdateTask.
          TaskType.AnsibleConfigureServers,
          TaskType.AnsibleConfigureServers,
          TaskType.SetFlagInMemory,
          TaskType.SetFlagInMemory,
          // End of master address update subtasks.
          // Update master address in config file for tserver.
          TaskType.AnsibleConfigureServers,
          TaskType.AnsibleClusterServerCtl,
          TaskType.WaitForServer,
          TaskType.WaitForServer,
          TaskType.CheckFollowerLag,
          TaskType.SetNodeState,
          TaskType.SwamperTargetsFileUpdate,
          TaskType.UniverseUpdateSucceeded);

  List<JsonNode> WITH_MASTER_UNDER_REPLICATED_RESULTS =
      ImmutableList.of(
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of("state", "Starting")),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of("process", "master", "command", "start")),
          Json.toJson(ImmutableMap.of("processType", "MASTER", "isAdd", true)),
          Json.toJson(ImmutableMap.of("serverType", "MASTER")),
          Json.toJson(ImmutableMap.of()), // clear master leader blacklist before add
          Json.toJson(ImmutableMap.of("opType", "AddMaster")),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of("serverType", "TSERVER")),
          Json.toJson(ImmutableMap.of("serverType", "MASTER")),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of("process", "tserver", "command", "start")),
          Json.toJson(ImmutableMap.of("serverType", "TSERVER")),
          Json.toJson(ImmutableMap.of("serverType", "YSQLSERVER")),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of("state", "Live")),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()));

  private void assertStartNodeSequence(
      Map<Integer, List<TaskInfo>> subTasksByPosition, boolean masterStartExpected) {
    int position = 0;
    if (masterStartExpected) {
      for (TaskType taskType : WITH_MASTER_UNDER_REPLICATED) {
        List<TaskInfo> tasks = subTasksByPosition.get(position);
        assertEquals("At position: " + position, taskType, tasks.get(0).getTaskType());
        JsonNode expectedResults = WITH_MASTER_UNDER_REPLICATED_RESULTS.get(position);
        List<JsonNode> taskDetails =
            tasks.stream().map(TaskInfo::getTaskParams).collect(Collectors.toList());
        assertJsonEqual(expectedResults, taskDetails.get(0));
        position++;
      }
    } else {
      for (TaskType taskType : START_NODE_TASK_SEQUENCE) {
        List<TaskInfo> tasks = subTasksByPosition.get(position);
        assertEquals(1, tasks.size());
        assertEquals("At position: " + position, taskType, tasks.get(0).getTaskType());
        JsonNode expectedResults = START_NODE_TASK_EXPECTED_RESULTS.get(position);
        List<JsonNode> taskDetails =
            tasks.stream().map(TaskInfo::getTaskParams).collect(Collectors.toList());
        assertJsonEqual(expectedResults, taskDetails.get(0));
        position++;
      }
    }
  }

  @Test
  public void testAddNodeSuccess() {
    NodeTaskParams taskParams = new NodeTaskParams();
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    // Set one master atleast for master addresses to be populated.
    setMasters(defaultUniverse, "host-n2");
    TaskInfo taskInfo = submitTask(taskParams, "host-n1");
    assertEquals(TaskInfo.State.Success, taskInfo.getTaskState());
    verify(mockNodeManager, times(1)).nodeCommand(any(), any());
    List<TaskInfo> subTasks = taskInfo.getSubTasks();
    Map<Integer, List<TaskInfo>> subTasksByPosition =
        subTasks.stream().collect(Collectors.groupingBy(TaskInfo::getPosition));
    assertEquals(START_NODE_TASK_SEQUENCE.size(), subTasksByPosition.size());
    assertStartNodeSequence(subTasksByPosition, false);
  }

  // Starting a node that brings up a master needs the universe key from YBA.
  @Test
  public void testStartNodeWithMasterFailsKmsCheckBeforeStart() {
    Universe universe =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> {
              for (NodeDetails node : u.getUniverseDetails().nodeDetailsSet) {
                node.isMaster = false;
              }
            });
    setMasters(universe, "host-n2");
    setExpectedMasters(universe, "host-n1", "host-n2");
    setUpUniverseKeyInKms(universe.getUniverseUUID(), false /* kmsWorks */);
    NodeTaskParams taskParams = new NodeTaskParams();
    taskParams.setUniverseUUID(universe.getUniverseUUID());
    TaskInfo taskInfo = submitTask(taskParams, "host-n1");
    assertEquals(TaskInfo.State.Failure, taskInfo.getTaskState());
    assertKmsCheckFailed(taskInfo);
    verify(mockNodeManager, never()).nodeCommand(eq(NodeManager.NodeCommandType.Control), any());
  }

  // Starting a node with no master to bring up needs no KMS.
  @Test
  public void testStartNodeWithoutMasterSkipsKmsCheck() {
    setMasters(defaultUniverse, "host-n2");
    setUpUniverseKeyInKms(defaultUniverse.getUniverseUUID(), false /* kmsWorks */);
    NodeTaskParams taskParams = new NodeTaskParams();
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    TaskInfo taskInfo = submitTask(taskParams, "host-n1");
    assertEquals(TaskInfo.State.Success, taskInfo.getTaskState());
    assertNoKmsCheck(taskInfo);
  }

  // PLAT-23125: a node can lose its master while stopped, so start node rewrites its collector
  // config for its current roles.
  @Test
  public void testStartNodeRewritesOtelCollectorWhenMetricsExportEnabled() {
    assertEquals(Map.of("host-n1", false), startNodeWithMetricsExport(false /* startMaster */));
  }

  // The master start refreshes the node, so the later refresh for a lost master must not run
  // again (PLAT-23125).
  @Test
  public void testStartNodeWithMasterStartRewritesOtelCollectorOnce() {
    assertEquals(Map.of("host-n1", false), startNodeWithMetricsExport(true /* startMaster */));
  }

  // A dedicated tserver node never runs a master, so its start must not rewrite the collector.
  @Test
  public void testStartDedicatedTserverNodeSkipsOtelCollectorRewrite() {
    assertEquals(Map.of(), startNodeWithMetricsExport(false, true /* dedicatedTserver */));
  }

  private Map<String, Boolean> startNodeWithMetricsExport(boolean startMaster) {
    return startNodeWithMetricsExport(startMaster, false /* dedicatedTserver */);
  }

  // Returns ignoreErrors of each ManageOtelCollector subtask, by node name.
  private Map<String, Boolean> startNodeWithMetricsExport(
      boolean startMaster, boolean dedicatedTserver) {
    Universe current = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    if (startMaster) {
      current =
          Universe.saveDetails(
              current.getUniverseUUID(),
              u -> u.getUniverseDetails().nodeDetailsSet.forEach(n -> n.isMaster = false));
    }
    setMasters(current, "host-n2");
    if (startMaster) {
      setExpectedMasters(current, "host-n1", "host-n2");
    }
    if (dedicatedTserver) {
      Universe.saveDetails(
          current.getUniverseUUID(),
          u -> u.getNode("host-n1").dedicatedTo = UniverseTaskBase.ServerType.TSERVER);
    }
    Universe universe = enableMetricsExport(defaultUniverse.getUniverseUUID());
    NodeTaskParams taskParams = new NodeTaskParams();
    taskParams.setUniverseUUID(universe.getUniverseUUID());
    TaskInfo taskInfo = submitTask(taskParams, "host-n1");
    assertEquals(
        taskInfo.getErrorMessage()
            + taskInfo.getSubTasks().stream()
                .filter(t -> t.getTaskState() == TaskInfo.State.Failure)
                .map(t -> t.getTaskType() + ": " + t.getErrorMessage())
                .collect(Collectors.toList()),
        TaskInfo.State.Success,
        taskInfo.getTaskState());
    List<TaskInfo> refreshes =
        taskInfo.getSubTasks().stream()
            .filter(t -> t.getTaskType() == TaskType.ManageOtelCollector)
            .collect(Collectors.toList());
    if (!refreshes.isEmpty()) {
      assertOtelRewritesRunLast(taskInfo);
    }
    return refreshes.stream()
        .collect(
            Collectors.toMap(
                t -> t.getTaskParams().get("nodeName").asText(),
                t -> t.getTaskParams().get("ignoreErrors").asBoolean()));
  }

  @Test
  public void testStartNodeWithUnderReplicatedMaster_WithoutReadOnlyCluster_NodeFromPrimary() {
    Universe universe = defaultUniverse;
    universe =
        Universe.saveDetails(
            universe.getUniverseUUID(),
            u -> {
              for (NodeDetails node : u.getUniverseDetails().nodeDetailsSet) {
                node.isMaster = false;
              }
            });
    // Set one master atleast for master addresses to be populated.
    setMasters(universe, "host-n2");
    setExpectedMasters(universe, "host-n1", "host-n2");
    NodeTaskParams taskParams = new NodeTaskParams();
    taskParams.setUniverseUUID(universe.getUniverseUUID());
    TaskInfo taskInfo = submitTask(taskParams, "host-n1");
    assertEquals(TaskInfo.State.Success, taskInfo.getTaskState());
    verify(mockNodeManager, times(2)).nodeCommand(any(), any());
    List<TaskInfo> subTasks = taskInfo.getSubTasks();
    Map<Integer, List<TaskInfo>> subTasksByPosition =
        subTasks.stream().collect(Collectors.groupingBy(TaskInfo::getPosition));
    assertEquals(WITH_MASTER_UNDER_REPLICATED.size(), subTasksByPosition.size());
    assertStartNodeSequence(subTasksByPosition, true);
  }

  @Test
  public void testStartDedicatedMasterNodeIsNotLoadBalancerTarget() {
    // PLAT-23221: a master-only node must not be registered with the load balancer.
    Universe.saveDetails(
        defaultUniverse.getUniverseUUID(),
        u -> {
          Cluster primary = u.getUniverseDetails().getPrimaryCluster();
          ApiUtils.configureDedicatedMasterFields(primary.userIntent);
          primary.userIntent.enableLB = true;
          primary.placementInfo.azStream().forEach(az -> az.lbName = "lb1");
          for (NodeDetails node : u.getUniverseDetails().nodeDetailsSet) {
            boolean dedicatedMaster = node.nodeName.equals("host-n1");
            node.dedicatedTo = dedicatedMaster ? ServerType.MASTER : ServerType.TSERVER;
            node.isMaster = false;
            node.isTserver = !dedicatedMaster;
          }
        });
    // Set one master atleast for master addresses to be populated.
    Universe universe = setMasters(defaultUniverse, "host-n2");
    setExpectedMasters(universe, "host-n1", "host-n2");
    NodeTaskParams taskParams = new NodeTaskParams();
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    TaskInfo taskInfo = submitTask(taskParams, "host-n1");
    assertEquals(TaskInfo.State.Success, taskInfo.getTaskState());

    assertTrue(
        taskInfo.getSubTasks().stream()
            .noneMatch(t -> t.getTaskType() == TaskType.ManageLoadBalancerGroup));
    verify(cloudAPI, never()).manageNodeGroup(any(), any(), any(), any(), any(), any());
  }

  @Test
  public void testStartUnknownNode() {
    NodeTaskParams taskParams = new NodeTaskParams();
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    // Throws at validateParams check.
    assertThrows(PlatformServiceException.class, () -> submitTask(taskParams, "host-n9"));
  }

  @Test
  public void testStartNodeWithUnderReplicatedMaster_WithReadOnlyCluster_NodeFromPrimary() {
    Universe universe = defaultUniverse;
    universe =
        Universe.saveDetails(
            universe.getUniverseUUID(),
            u -> {
              for (NodeDetails node : u.getUniverseDetails().nodeDetailsSet) {
                node.isMaster = false;
              }
            });
    universe =
        Universe.saveDetails(
            universe.getUniverseUUID(),
            ApiUtils.mockUniverseUpdaterWithInactiveAndReadReplicaNodes(false, 3));
    // Set one master atleast for master addresses to be populated.
    setMasters(universe, "host-n2");
    NodeTaskParams taskParams = new NodeTaskParams();
    taskParams.setUniverseUUID(universe.getUniverseUUID());
    setExpectedMasters(universe, "host-n1", "host-n2");
    TaskInfo taskInfo = submitTask(taskParams, "host-n1");
    assertEquals(TaskInfo.State.Success, taskInfo.getTaskState());
    verify(mockNodeManager, times(2)).nodeCommand(any(), any());
    List<TaskInfo> subTasks = taskInfo.getSubTasks();
    Map<Integer, List<TaskInfo>> subTasksByPosition =
        subTasks.stream().collect(Collectors.groupingBy(TaskInfo::getPosition));
    assertEquals(WITH_MASTER_UNDER_REPLICATED.size(), subTasksByPosition.size());
    assertStartNodeSequence(subTasksByPosition, true /* Master start is expected */);
  }

  @Test
  public void testStartNodeWithUnderReplicatedMaster_WithReadOnlyCluster_NodeFromReadReplica() {
    Universe universe = defaultUniverse;
    universe =
        Universe.saveDetails(
            universe.getUniverseUUID(),
            ApiUtils.mockUniverseUpdaterWithInactiveAndReadReplicaNodes(false, 3));
    // Set one master atleast for master addresses to be populated.
    setMasters(universe, "host-n2");
    NodeTaskParams taskParams = new NodeTaskParams();
    taskParams.setUniverseUUID(universe.getUniverseUUID());
    TaskInfo taskInfo = submitTask(taskParams, "yb-tserver-0");
    assertEquals(TaskInfo.State.Success, taskInfo.getTaskState());
    verify(mockNodeManager, times(1)).nodeCommand(any(), any());
    List<TaskInfo> subTasks = taskInfo.getSubTasks();
    Map<Integer, List<TaskInfo>> subTasksByPosition =
        subTasks.stream().collect(Collectors.groupingBy(TaskInfo::getPosition));
    assertEquals(START_NODE_TASK_SEQUENCE.size(), subTasksByPosition.size());
    assertStartNodeSequence(subTasksByPosition, false /* Master start is unexpected */);
  }

  @Test
  // @formatter:off
  @Parameters({"false, region-1, true", "true, region-1, true", "true, test-region, false"})
  // @formatter:on
  public void testStartNodeWithUnderReplicatedMaster_WithDefaultRegion(
      boolean isDefaultRegion, String nodeRegionCode, boolean isMasterStart) {
    // 'test-region' for automatically created nodes.
    Region testRegion = Region.create(defaultProvider, "test-region", "Region 2", "yb-image-1");

    Universe universe = defaultUniverse;
    universe =
        Universe.saveDetails(
            universe.getUniverseUUID(),
            u -> {
              for (NodeDetails node : u.getUniverseDetails().nodeDetailsSet) {
                node.isMaster = false;
              }
            });

    NodeTaskParams taskParams = new NodeTaskParams();
    taskParams.setUniverseUUID(universe.getUniverseUUID());

    universe =
        Universe.saveDetails(
            universe.getUniverseUUID(),
            univ -> {
              univ.getNode("host-n1").cloudInfo.region = nodeRegionCode;
              Cluster cluster = univ.getUniverseDetails().clusters.get(0);
              cluster.userIntent.regionList =
                  ImmutableList.of(region.getUuid(), testRegion.getUuid());
              cluster.placementInfo =
                  PlacementInfoUtil.getPlacementInfo(
                      ClusterType.PRIMARY,
                      cluster.userIntent,
                      cluster.userIntent.replicationFactor,
                      region.getUuid(),
                      Collections.emptyList());
              if (isDefaultRegion) {
                cluster.placementInfo.cloudList.get(0).defaultRegion = region.getUuid();
              }
            });
    // Set one master atleast for master addresses to be populated.
    universe = setMasters(universe, "host-n2");
    setExpectedMasters(universe, "host-n1", "host-n2");
    TaskInfo taskInfo = submitTask(taskParams, "host-n1");
    assertEquals(TaskInfo.State.Success, taskInfo.getTaskState());
    verify(mockNodeManager, times(isMasterStart ? 2 : 1)).nodeCommand(any(), any());
    List<TaskInfo> subTasks = taskInfo.getSubTasks();
    Map<Integer, List<TaskInfo>> subTasksByPosition =
        subTasks.stream().collect(Collectors.groupingBy(TaskInfo::getPosition));
    assertEquals(
        isMasterStart ? WITH_MASTER_UNDER_REPLICATED.size() : START_NODE_TASK_SEQUENCE.size(),
        subTasksByPosition.size());
    assertStartNodeSequence(subTasksByPosition, isMasterStart);
  }

  @Test
  @Parameters({"true", "false"})
  public void testStartNodeWithUnderReplicatedMaster_WithPartitions(boolean inDefaultPartition) {
    Universe universe = setUpPartitionedUniverse(inDefaultPartition);
    NodeTaskParams taskParams = new NodeTaskParams();
    taskParams.setUniverseUUID(universe.getUniverseUUID());
    TaskInfo taskInfo = submitTask(taskParams, "host-n1");
    assertEquals(TaskInfo.State.Success, taskInfo.getTaskState());
    verify(mockNodeManager, times(inDefaultPartition ? 2 : 1)).nodeCommand(any(), any());
    Map<Integer, List<TaskInfo>> subTasksByPosition =
        taskInfo.getSubTasks().stream().collect(Collectors.groupingBy(TaskInfo::getPosition));
    assertEquals(
        inDefaultPartition ? WITH_MASTER_UNDER_REPLICATED.size() : START_NODE_TASK_SEQUENCE.size(),
        subTasksByPosition.size());
    assertStartNodeSequence(subTasksByPosition, inDefaultPartition);
  }

  // The KMS check follows the partition rule for where a master can start.
  @Test
  @Parameters({"true", "false"})
  public void testStartNodeKmsCheckWithPartitions(boolean inDefaultPartition) {
    Universe universe = setUpPartitionedUniverse(inDefaultPartition);
    setUpUniverseKeyInKms(universe.getUniverseUUID(), false /* kmsWorks */);
    NodeTaskParams taskParams = new NodeTaskParams();
    taskParams.setUniverseUUID(universe.getUniverseUUID());
    TaskInfo taskInfo = submitTask(taskParams, "host-n1");
    if (inDefaultPartition) {
      assertEquals(TaskInfo.State.Failure, taskInfo.getTaskState());
      assertKmsCheckFailed(taskInfo);
    } else {
      assertEquals(TaskInfo.State.Success, taskInfo.getTaskState());
      assertNoKmsCheck(taskInfo);
    }
  }

  // host-n1 is in the default partition's zone or in another partition's zone. Masters are
  // under replicated, with one master on host-n2.
  private Universe setUpPartitionedUniverse(boolean inDefaultPartition) {
    AvailabilityZone defaultAz = AvailabilityZone.getByCode(defaultProvider, "az-1");
    Region otherRegion = Region.create(defaultProvider, "region-2", "Region 2", "yb-image-1");
    AvailabilityZone otherAz =
        AvailabilityZone.createOrThrow(otherRegion, "az-2", "AZ 2", "subnet-2");
    AvailabilityZone nodeAz = inDefaultPartition ? defaultAz : otherAz;

    Universe universe =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> {
              for (NodeDetails node : u.getUniverseDetails().nodeDetailsSet) {
                node.isMaster = false;
              }
              NodeDetails node = u.getNode("host-n1");
              node.azUuid = nodeAz.getUuid();
              node.cloudInfo.az = nodeAz.getCode();
              node.cloudInfo.region = nodeAz.getRegion().getCode();
              Cluster cluster = u.getUniverseDetails().getPrimaryCluster();
              cluster.setPartitions(
                  ImmutableList.of(
                      createPartition("Default", true, region, defaultAz),
                      createPartition("Other", false, otherRegion, otherAz)));
            });
    // Set one master atleast for master addresses to be populated.
    universe = setMasters(universe, "host-n2");
    setExpectedMasters(universe, "host-n1", "host-n2");
    return universe;
  }

  private UniverseDefinitionTaskParams.PartitionInfo createPartition(
      String name, boolean isDefault, Region partitionRegion, AvailabilityZone az) {
    PlacementInfo.PlacementAZ placementAZ = new PlacementInfo.PlacementAZ();
    placementAZ.uuid = az.getUuid();
    placementAZ.name = az.getName();
    placementAZ.replicationFactor = 1;
    placementAZ.numNodesInAZ = 1;
    PlacementInfo.PlacementRegion placementRegion = new PlacementInfo.PlacementRegion();
    placementRegion.uuid = partitionRegion.getUuid();
    placementRegion.code = partitionRegion.getCode();
    placementRegion.name = partitionRegion.getName();
    placementRegion.azList.add(placementAZ);
    PlacementInfo.PlacementCloud placementCloud = new PlacementInfo.PlacementCloud();
    placementCloud.uuid = defaultProvider.getUuid();
    placementCloud.code = defaultProvider.getCode();
    placementCloud.regionList.add(placementRegion);
    PlacementInfo placementInfo = new PlacementInfo();
    placementInfo.cloudList.add(placementCloud);

    UniverseDefinitionTaskParams.PartitionInfo partition =
        new UniverseDefinitionTaskParams.PartitionInfo();
    partition.setName(name);
    partition.setDefaultPartition(isDefault);
    partition.setReplicationFactor(1);
    partition.setPlacement(placementInfo);
    return partition;
  }

  private void setExpectedMasters(Universe universe, String... names) {
    UniverseModifyBaseTest.mockMasterAndPeerRoles(
        mockClient,
        Arrays.stream(names)
            .map(name -> universe.getNode(name))
            .map(n -> n.cloudInfo.private_ip)
            .collect(Collectors.toList()));
  }

  @Test
  public void testStartNodeInUniverseRetries() {
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
    Universe universe = defaultUniverse;
    universe =
        Universe.saveDetails(
            universe.getUniverseUUID(),
            ApiUtils.mockUniverseUpdaterWithInactiveAndReadReplicaNodes(false, 3));
    // Set one master atleast for master addresses to be populated.
    setMasters(universe, "host-n2");
    NodeTaskParams taskParams = new NodeTaskParams();
    taskParams.setUniverseUUID(universe.getUniverseUUID());
    taskParams.clusters.addAll(universe.getUniverseDetails().clusters);
    taskParams.expectedUniverseVersion = -1;
    taskParams.nodeName = "host-n1";
    super.verifyTaskRetries(
        defaultCustomer,
        CustomerTask.TaskType.Start,
        CustomerTask.TargetType.Universe,
        universe.getUniverseUUID(),
        TaskType.StartNodeInUniverse,
        taskParams);
  }

  @Test
  public void testStartNodeRunsCheckNodeCommandExecutionWhenComprehensivePrechecksEnabled() {
    factory
        .forUniverse(defaultUniverse)
        .setValue(UniverseConfKeys.enableComprehensivePrechecks.getKey(), "true");
    mockNodeCommandExecutionCheck(true /* reachable */);
    setMasters(defaultUniverse, "host-n2");
    NodeTaskParams taskParams = new NodeTaskParams();
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    TaskInfo taskInfo = submitTask(taskParams, "host-n1");
    assertEquals(TaskInfo.State.Success, taskInfo.getTaskState());
    assertTrue(hasCheckNodeCommandExecution(taskInfo));
  }

  // PLAT-23122: a node whose cloud VM is stopped must fail at precheck, before the universe is
  // frozen and the node is moved to Starting.
  @Test
  public void testStartUnreachableNodeFailsBeforeFreeze() {
    factory
        .forUniverse(defaultUniverse)
        .setValue(UniverseConfKeys.enableComprehensivePrechecks.getKey(), "true");
    mockNodeCommandExecutionCheck(false /* reachable */);
    Universe universe =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(), u -> u.getNode("host-n1").state = NodeState.Stopped);
    setMasters(universe, "host-n2");
    NodeTaskParams taskParams = new NodeTaskParams();
    taskParams.setUniverseUUID(universe.getUniverseUUID());
    TaskInfo taskInfo = submitTask(taskParams, "host-n1");
    assertEquals(TaskInfo.State.Failure, taskInfo.getTaskState());
    assertTrue(
        taskInfo.getSubTasks().stream()
            .anyMatch(
                t ->
                    t.getTaskType() == TaskType.CheckNodeCommandExecution
                        && t.getTaskState() == TaskInfo.State.Failure));
    // FreezeUniverse is queued with the prechecks, so it is present but must not have run.
    assertFalse(
        taskInfo.getSubTasks().stream()
            .anyMatch(
                t ->
                    t.getTaskType() == TaskType.SetNodeState
                        || (t.getTaskType() == TaskType.FreezeUniverse
                            && t.getTaskState() != TaskInfo.State.Created)));

    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertEquals(NodeState.Stopped, universe.getNode("host-n1").state);
    assertFalse(universe.getUniverseDetails().updateInProgress);
    assertNull(universe.getUniverseDetails().updatingTaskUUID);
    assertNull(universe.getUniverseDetails().placementModificationTaskUuid);

    // The universe doesn't point at the failed task, so it can't be retried past the check; the
    // user has to submit a new Start, which runs the check again.
    CustomerTask.create(
        defaultCustomer,
        universe.getUniverseUUID(),
        taskInfo.getUuid(),
        CustomerTask.TargetType.Universe,
        CustomerTask.TaskType.Start,
        "host-n1");
    PlatformServiceException e =
        assertThrows(
            PlatformServiceException.class,
            () ->
                customerTaskManager.retryCustomerTask(
                    defaultCustomer.getUuid(), taskInfo.getUuid()));
    assertTrue(e.getMessage(), e.getMessage().contains("cannot be retried"));
  }

  // Only a task that froze the universe can be retried, so the retry is already past the
  // precheck stage and skips the check.
  @Test
  public void testStartNodeRetrySkipsCheckNodeCommandExecution() throws Exception {
    factory
        .forUniverse(defaultUniverse)
        .setValue(UniverseConfKeys.enableComprehensivePrechecks.getKey(), "true");
    mockNodeCommandExecutionCheck(true /* reachable */);
    // Fail the first Start after the freeze.
    when(mockClient.waitForServer(any(), anyLong())).thenReturn(false);
    setMasters(defaultUniverse, "host-n2");
    NodeTaskParams taskParams = new NodeTaskParams();
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    TaskInfo taskInfo = submitTask(taskParams, "host-n1");
    assertEquals(TaskInfo.State.Failure, taskInfo.getTaskState());
    assertTrue(hasCheckNodeCommandExecution(taskInfo));
    Universe universe = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    assertEquals(taskInfo.getUuid(), universe.getUniverseDetails().updatingTaskUUID);

    mockNodeCommandExecutionCheck(false /* reachable */);
    when(mockClient.waitForServer(any(), anyLong())).thenReturn(true);
    CustomerTask.create(
        defaultCustomer,
        universe.getUniverseUUID(),
        taskInfo.getUuid(),
        CustomerTask.TargetType.Universe,
        CustomerTask.TaskType.Start,
        "host-n1");
    CustomerTask retryTask =
        customerTaskManager.retryCustomerTask(defaultCustomer.getUuid(), taskInfo.getUuid());
    TaskInfo retryTaskInfo = waitForTask(retryTask.getTaskUUID());
    assertEquals(TaskInfo.State.Success, retryTaskInfo.getTaskState());
    assertFalse(hasCheckNodeCommandExecution(retryTaskInfo));
  }
}
