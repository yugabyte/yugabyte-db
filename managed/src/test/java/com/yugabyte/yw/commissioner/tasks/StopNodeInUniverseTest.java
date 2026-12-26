// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks;

import static com.yugabyte.yw.common.AssertHelper.assertJsonEqual;
import static com.yugabyte.yw.common.ModelFactory.createUniverse;
import static com.yugabyte.yw.models.TaskInfo.State.Success;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;
import static org.junit.Assert.fail;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyBoolean;
import static org.mockito.ArgumentMatchers.anyLong;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.doNothing;
import static org.mockito.Mockito.lenient;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.times;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;

import com.fasterxml.jackson.databind.JsonNode;
import com.google.common.collect.ImmutableList;
import com.google.common.collect.ImmutableMap;
import com.google.common.net.HostAndPort;
import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.commissioner.tasks.params.NodeTaskParams;
import com.yugabyte.yw.common.ApiUtils;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.NodeManager;
import com.yugabyte.yw.common.NodeUniverseContext;
import com.yugabyte.yw.common.PlacementInfoUtil;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.ShellResponse;
import com.yugabyte.yw.common.TestUtils;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.controllers.UniverseControllerRequestBinder;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.ClusterType;
import com.yugabyte.yw.models.AvailabilityZone;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.CustomerTask;
import com.yugabyte.yw.models.Region;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.PlacementInfo;
import com.yugabyte.yw.models.helpers.TaskType;
import java.util.Arrays;
import java.util.Collections;
import java.util.List;
import java.util.Map;
import java.util.UUID;
import java.util.concurrent.atomic.AtomicReference;
import java.util.stream.Collectors;
import lombok.extern.slf4j.Slf4j;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.mockito.junit.MockitoJUnitRunner;
import org.yb.client.ChangeMasterClusterConfigResponse;
import org.yb.client.GetLoadMovePercentResponse;
import org.yb.client.GetMasterClusterConfigResponse;
import org.yb.client.ListMasterRaftPeersResponse;
import org.yb.client.YBClientApi;
import org.yb.master.CatalogEntityInfo;
import play.libs.Json;

@RunWith(MockitoJUnitRunner.class)
@Slf4j
public class StopNodeInUniverseTest extends CommissionerBaseTest {

  private Universe defaultUniverse;

  private YBClientApi mockClient = mock(YBClientApi.class);

  private Region region;

  @Before
  public void setUp() {
    region = Region.create(defaultProvider, "region-1", "Region 1", "yb-image-1");
    AvailabilityZone.createOrThrow(region, "az-1", "AZ 1", "subnet-1");
    // create default universe
    UniverseDefinitionTaskParams.UserIntent userIntent =
        new UniverseDefinitionTaskParams.UserIntent();
    userIntent.numNodes = 4;
    userIntent.ybSoftwareVersion = "yb-version";
    userIntent.regionList = ImmutableList.of(region.getUuid());

    TestUtils.initUserIntent(
        userIntent,
        defaultProvider,
        ApiUtils.UTIL_INST_TYPE,
        ApiUtils.getDummyDeviceInfo(1, 100),
        "demo-access");

    defaultUniverse = createUniverse(defaultCustomer.getId());
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            ApiUtils.mockUniverseUpdater(userIntent, true /* setMasters */));
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> {
              NodeDetails node1 = u.getNode("host-n1");
              NodeDetails node2 = u.getNode("host-n4");
              node2.cloudInfo.az = node1.cloudInfo.az;
              node2.cloudInfo.region = node1.cloudInfo.region;
            });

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
    lenient()
        .when(
            mockNodeUniverseManager.runCommand(
                any(NodeUniverseContext.class),
                eq(Arrays.asList("echo", "command-execution-test"))))
        .thenReturn(ShellResponse.create(0, "Command output:\ncommand-execution-test"));
    try {
      doNothing().when(mockClient).waitForMasterLeader(anyLong());
    } catch (Exception e) {
      fail();
    }

    CatalogEntityInfo.SysClusterConfigEntryPB.Builder configBuilder =
        CatalogEntityInfo.SysClusterConfigEntryPB.newBuilder().setVersion(1);
    GetMasterClusterConfigResponse mockConfigResponse =
        new GetMasterClusterConfigResponse(1111, "", configBuilder.build(), null);
    ChangeMasterClusterConfigResponse mockMasterChangeConfigResponse =
        new ChangeMasterClusterConfigResponse(1112, "", null);
    GetLoadMovePercentResponse mockGetLoadMovePercentResponse =
        new GetLoadMovePercentResponse(0, "", 100.0, 0, 0, null);
    try {
      when(mockYBClient.getUniverseClient(any())).thenReturn(mockClient);
      when(mockYBClient.getClient(any(), any())).thenReturn(mockClient);
      when(mockYBClient.getClientWithConfig(any())).thenReturn(mockClient);
      when(mockClient.getMasterClusterConfig()).thenReturn(mockConfigResponse);
      when(mockClient.changeMasterClusterConfig(any())).thenReturn(mockMasterChangeConfigResponse);
      when(mockClient.getLeaderBlacklistCompletion()).thenReturn(mockGetLoadMovePercentResponse);
      ListMasterRaftPeersResponse listMastersResponse = mock(ListMasterRaftPeersResponse.class);
      when(listMastersResponse.getPeersList()).thenReturn(Collections.emptyList());
      when(mockClient.listMasterRaftPeers()).thenReturn(listMastersResponse);
      when(mockClient.setFlag(any(), any(), any(), anyBoolean())).thenReturn(true);
      when(mockClient.waitForMaster(any(), anyLong())).thenReturn(true);
    } catch (Exception e) {
      fail();
    }

    setFollowerLagMock();
    setUnderReplicatedTabletsMock();
    setLeaderlessTabletsMock();
    setCheckNodesAreSafeToTakeDown(mockClient);
    setMockLiveTabletServers(mockClient, defaultUniverse);
    when(mockClient.getLeaderMasterHostAndPort()).thenReturn(HostAndPort.fromHost("10.0.0.1"));

    // Comprehensive prechecks add CheckNodeCommandExecution + an extra instance-exists List call;
    // this test class asserts exact task sequences and nodeCommand counts from the legacy flow.
    factory
        .globalRuntimeConf()
        .setValue(UniverseConfKeys.enableComprehensivePrechecks.getKey(), "false");
  }

  private void mockListMastersForChangeConfig() {
    List<String> masters =
        defaultUniverse.getUniverseDetails().nodeDetailsSet.stream()
            .filter(n -> !n.nodeName.equals("host-n1"))
            .filter(n -> n.isMaster || n.nodeName.equals("host-n4"))
            .map(n -> n.cloudInfo.private_ip)
            .collect(Collectors.toList());

    UniverseModifyBaseTest.mockMasterAndPeerRoles(mockClient, masters);
  }

  private TaskInfo submitTask(NodeTaskParams taskParams, String nodeName) {
    taskParams.expectedUniverseVersion = -1;
    taskParams.nodeName = nodeName;
    try {
      UUID taskUUID = commissioner.submit(TaskType.StopNodeInUniverse, taskParams);
      return waitForTask(taskUUID);
    } catch (InterruptedException e) {
      assertNull(e.getMessage());
    }
    return null;
  }

  private static final List<TaskType> STOP_NODE_TASK_SEQUENCE =
      ImmutableList.of(
          TaskType.CheckUnderReplicatedTablets,
          TaskType.CheckNodesAreSafeToTakeDown,
          TaskType.CheckLeaderlessTablets,
          TaskType.UpdateConsistencyCheck,
          TaskType.FreezeUniverse,
          TaskType.ModifyBlackList,
          TaskType.SetNodeState,
          TaskType.ModifyBlackList,
          TaskType.WaitForLeaderBlacklistCompletion,
          TaskType.AnsibleClusterServerCtl,
          TaskType.ModifyBlackList,
          TaskType.UpdateNodeProcess,
          TaskType.SetNodeState,
          TaskType.SwamperTargetsFileUpdate,
          TaskType.UniverseUpdateSucceeded);

  private static final List<JsonNode> STOP_NODE_TASK_EXPECTED_RESULTS =
      ImmutableList.of(
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of("state", "Stopping")),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of("process", "tserver", "command", "stop")),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of("processType", "TSERVER", "isAdd", false)),
          Json.toJson(ImmutableMap.of("state", "Stopped")),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()));

  private static final List<TaskType> STOP_NODE_WITH_YBC_TASK_SEQUENCE =
      ImmutableList.of(
          TaskType.CheckUnderReplicatedTablets,
          TaskType.CheckNodesAreSafeToTakeDown,
          TaskType.CheckLeaderlessTablets,
          TaskType.UpdateConsistencyCheck,
          TaskType.FreezeUniverse,
          TaskType.ModifyBlackList,
          TaskType.SetNodeState,
          TaskType.ModifyBlackList,
          TaskType.WaitForLeaderBlacklistCompletion,
          TaskType.AnsibleClusterServerCtl,
          TaskType.ModifyBlackList,
          TaskType.AnsibleClusterServerCtl,
          TaskType.UpdateNodeProcess,
          TaskType.SetNodeState,
          TaskType.SwamperTargetsFileUpdate,
          TaskType.UniverseUpdateSucceeded);

  private static final List<JsonNode> STOP_NODE_WITH_YBC_TASK_EXPECTED_RESULTS =
      ImmutableList.of(
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of("state", "Stopping")),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of("process", "tserver", "command", "stop")),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of("process", "controller", "command", "stop")),
          Json.toJson(ImmutableMap.of("processType", "TSERVER", "isAdd", false)),
          Json.toJson(ImmutableMap.of("state", "Stopped")),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()));

  private static final List<TaskType> STOP_NODE_TASK_SEQUENCE_MASTER =
      ImmutableList.of(
          TaskType.CheckUnderReplicatedTablets,
          TaskType.CheckNodesAreSafeToTakeDown,
          TaskType.CheckLeaderlessTablets,
          TaskType.UpdateConsistencyCheck,
          TaskType.FreezeUniverse,
          TaskType.ModifyBlackList,
          TaskType.SetNodeState,
          TaskType.ModifyBlackList,
          TaskType.WaitForLeaderBlacklistCompletion,
          TaskType.AnsibleClusterServerCtl,
          TaskType.ModifyBlackList,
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

  private static final List<JsonNode> STOP_NODE_TASK_SEQUENCE_MASTER_RESULTS =
      ImmutableList.of(
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of("state", "Stopping")),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of("process", "tserver", "command", "stop")),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of("processType", "TSERVER", "isAdd", false)),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of("opType", "RemoveMaster")),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of("process", "master", "command", "stop")),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of("processType", "MASTER", "isAdd", false)),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of("state", "Stopped")),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()));

  private static final List<TaskType> STOP_NODE_TASK_SEQUENCE_MASTER_REPLACE =
      ImmutableList.of(
          TaskType.CheckUnderReplicatedTablets,
          TaskType.CheckNodesAreSafeToTakeDown,
          TaskType.CheckLeaderlessTablets,
          TaskType.UpdateConsistencyCheck,
          TaskType.FreezeUniverse,
          TaskType.ModifyBlackList,
          TaskType.SetNodeState,
          TaskType.ModifyBlackList,
          TaskType.WaitForLeaderBlacklistCompletion,
          TaskType.AnsibleClusterServerCtl,
          TaskType.ModifyBlackList,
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

  private static final List<JsonNode> STOP_NODE_TASK_SEQUENCE_MASTER_REPLACE_RESULTS =
      ImmutableList.of(
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of("state", "Stopping")),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of("process", "tserver", "command", "stop")),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of("isAdd", false, "processType", "TSERVER")),
          Json.toJson(ImmutableMap.of("state", "Starting")),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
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
          Json.toJson(ImmutableMap.of("state", "Stopped")),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()));

  private static final List<TaskType> STOP_NODE_WITH_YBC_TASK_SEQUENCE_MASTER =
      ImmutableList.of(
          TaskType.CheckUnderReplicatedTablets,
          TaskType.CheckNodesAreSafeToTakeDown,
          TaskType.CheckLeaderlessTablets,
          TaskType.UpdateConsistencyCheck,
          TaskType.FreezeUniverse,
          TaskType.ModifyBlackList,
          TaskType.SetNodeState,
          TaskType.ModifyBlackList,
          TaskType.WaitForLeaderBlacklistCompletion,
          TaskType.AnsibleClusterServerCtl,
          TaskType.ModifyBlackList,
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

  private static final List<JsonNode> STOP_NODE_WITH_YBC_TASK_SEQUENCE_MASTER_RESULTS =
      ImmutableList.of(
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of("state", "Stopping")),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of("process", "tserver", "command", "stop")),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of("process", "controller", "command", "stop")),
          Json.toJson(ImmutableMap.of("processType", "TSERVER", "isAdd", false)),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of("opType", "RemoveMaster")),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of("process", "master", "command", "stop")),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of("processType", "MASTER", "isAdd", false)),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of("state", "Stopped")),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()));

  private static final List<TaskType> STOP_NODE_TASK_SEQUENCE_DEDICATED_MASTER =
      ImmutableList.of(
          TaskType.CheckNodesAreSafeToTakeDown,
          TaskType.CheckLeaderlessTablets,
          TaskType.UpdateConsistencyCheck,
          TaskType.FreezeUniverse,
          TaskType.SetNodeState,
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

  private static final List<JsonNode> STOP_NODE_DEDICATED_MASTER_EXPECTED_RESULTS =
      ImmutableList.of(
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of("state", "Stopping")),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of("opType", "RemoveMaster")),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of("process", "master", "command", "stop")),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of("processType", "MASTER", "isAdd", false)),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of("state", "Stopped")),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()));

  private void assertStopNodeSequence(
      Map<Integer, List<TaskInfo>> subTasksByPosition,
      boolean isMaster,
      boolean isYbcConfigured,
      boolean isReplaceMaster) {
    if (!isYbcConfigured) {
      if (isMaster) {
        if (isReplaceMaster) {
          assertTasks(
              STOP_NODE_TASK_SEQUENCE_MASTER_REPLACE,
              STOP_NODE_TASK_SEQUENCE_MASTER_REPLACE_RESULTS,
              subTasksByPosition);
        } else {
          assertTasks(
              STOP_NODE_TASK_SEQUENCE_MASTER,
              STOP_NODE_TASK_SEQUENCE_MASTER_RESULTS,
              subTasksByPosition);
        }
      } else {
        assertTasks(STOP_NODE_TASK_SEQUENCE, STOP_NODE_TASK_EXPECTED_RESULTS, subTasksByPosition);
      }
    } else {
      if (isMaster) {
        assertTasks(
            STOP_NODE_WITH_YBC_TASK_SEQUENCE_MASTER,
            STOP_NODE_WITH_YBC_TASK_SEQUENCE_MASTER_RESULTS,
            subTasksByPosition);
      } else {
        assertTasks(
            STOP_NODE_WITH_YBC_TASK_SEQUENCE,
            STOP_NODE_WITH_YBC_TASK_EXPECTED_RESULTS,
            subTasksByPosition);
      }
    }
  }

  private void assertTasks(
      List<TaskType> sequence,
      List<JsonNode> details,
      Map<Integer, List<TaskInfo>> subTasksByPosition) {
    if (subTasksByPosition.size() != sequence.size()) {
      log.debug("Expected:");
      for (TaskType taskType : sequence) {
        log.debug("" + taskType);
      }
      log.debug("Actual:");
      subTasksByPosition.keySet().stream()
          .sorted()
          .forEach(
              position -> {
                log.debug("" + subTasksByPosition.get(position).get(0).getTaskType());
              });
    }
    assertEquals(subTasksByPosition.size(), sequence.size());
    int position = 0;
    for (TaskType taskType : sequence) {
      List<TaskInfo> tasks = subTasksByPosition.get(position);
      assertEquals(taskType, tasks.get(0).getTaskType());
      JsonNode expectedResults = details.get(position);
      List<JsonNode> taskDetails =
          tasks.stream().map(TaskInfo::getTaskParams).collect(Collectors.toList());
      assertJsonEqual("Params check failed for " + taskType, expectedResults, taskDetails.get(0));
      position++;
    }
  }

  @Test
  public void testStopNodeSkipsCheckNodeCommandExecutionOnRetryWhenComprehensivePrechecksEnabled() {
    NodeTaskParams taskParams1 =
        UniverseControllerRequestBinder.deepCopy(
            defaultUniverse.getUniverseDetails(), NodeTaskParams.class);
    taskParams1.setUniverseUUID(defaultUniverse.getUniverseUUID());
    TaskInfo taskInfo1 = submitTask(taskParams1, "host-n4");
    assertEquals(Success, taskInfo1.getTaskState());
    assertFalse(
        taskInfo1.getSubTasks().stream()
            .anyMatch(t -> t.getTaskType() == TaskType.CheckNodeCommandExecution));

    factory
        .forUniverse(defaultUniverse)
        .setValue(UniverseConfKeys.enableComprehensivePrechecks.getKey(), "true");
    defaultUniverse = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    NodeTaskParams taskParams2 =
        UniverseControllerRequestBinder.deepCopy(
            defaultUniverse.getUniverseDetails(), NodeTaskParams.class);
    taskParams2.setUniverseUUID(defaultUniverse.getUniverseUUID());
    taskParams2.setPreviousTaskUUID(taskInfo1.getUuid());
    taskParams2.setRunOnlyPrechecks(true);
    TaskInfo taskInfo2 = submitTask(taskParams2, "host-n3");
    assertEquals(Success, taskInfo2.getTaskState());
    assertFalse(
        taskInfo2.getSubTasks().stream()
            .anyMatch(t -> t.getTaskType() == TaskType.CheckNodeCommandExecution));
  }

  @Test
  public void testStopNodeRunsCheckNodeCommandExecutionWhenComprehensivePrechecksEnabled() {
    factory
        .forUniverse(defaultUniverse)
        .setValue(UniverseConfKeys.enableComprehensivePrechecks.getKey(), "true");
    NodeTaskParams taskParams =
        UniverseControllerRequestBinder.deepCopy(
            defaultUniverse.getUniverseDetails(), NodeTaskParams.class);
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    TaskInfo taskInfo = submitTask(taskParams, "host-n4");
    assertEquals(Success, taskInfo.getTaskState());
    assertTrue(
        taskInfo.getSubTasks().stream()
            .anyMatch(t -> t.getTaskType() == TaskType.CheckNodeCommandExecution));
  }

  @Test
  public void testStopMasterNode() {
    mockListMastersForChangeConfig();
    NodeTaskParams taskParams =
        UniverseControllerRequestBinder.deepCopy(
            defaultUniverse.getUniverseDetails(), NodeTaskParams.class);
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    TaskInfo taskInfo = submitTask(taskParams, "host-n1");
    assertEquals(Success, taskInfo.getTaskState());

    NodeDetails node =
        Universe.getOrBadRequest(defaultUniverse.getUniverseUUID()).getNode("host-n1");
    assertFalse(node.isTserver);
    assertFalse(node.isMaster);

    verify(mockNodeManager, times(2)).nodeCommand(any(), any());
    List<TaskInfo> subTasks = taskInfo.getSubTasks();

    Map<Integer, List<TaskInfo>> subTasksByPosition =
        subTasks.stream().collect(Collectors.groupingBy(TaskInfo::getPosition));
    assertStopNodeSequence(subTasksByPosition, true, false, true);
  }

  @Test
  public void testStopMasterNodeWithYbc() {
    Customer customer = ModelFactory.testCustomer("tc3", "Test Customer 3");
    Universe universe =
        createUniverse(
            "Test Universe 2",
            UUID.randomUUID(),
            customer.getId(),
            CloudType.aws,
            null,
            null,
            true);
    UniverseDefinitionTaskParams.UserIntent userIntent =
        new UniverseDefinitionTaskParams.UserIntent();
    userIntent.numNodes = 3;
    userIntent.replicationFactor = 3;
    userIntent.ybSoftwareVersion = "2.16.7.0-b1";
    userIntent.regionList = ImmutableList.of(region.getUuid());

    TestUtils.initUserIntent(
        userIntent,
        defaultProvider,
        ApiUtils.UTIL_INST_TYPE,
        ApiUtils.getDummyDeviceInfo(1, 100),
        "demo-access");

    PlacementInfo placementInfo =
        PlacementInfoUtil.getPlacementInfo(
            ClusterType.PRIMARY,
            userIntent,
            userIntent.replicationFactor,
            null,
            Collections.emptyList());
    universe =
        Universe.saveDetails(
            universe.getUniverseUUID(),
            ApiUtils.mockUniverseUpdater(
                userIntent,
                "host",
                true /* setMasters */,
                false /* updateInProgress */,
                placementInfo,
                true /* enableYbc */));
    NodeTaskParams taskParams =
        UniverseControllerRequestBinder.deepCopy(
            universe.getUniverseDetails(), NodeTaskParams.class);
    taskParams.setUniverseUUID(universe.getUniverseUUID());
    TaskInfo taskInfo = submitTask(taskParams, "host-n1");
    assertEquals(Success, taskInfo.getTaskState());

    NodeDetails node = Universe.getOrBadRequest(universe.getUniverseUUID()).getNode("host-n1");
    assertFalse(node.isTserver);
    assertFalse(node.isMaster);

    verify(mockNodeManager, times(1)).nodeCommand(any(), any());
    List<TaskInfo> subTasks = taskInfo.getSubTasks();
    Map<Integer, List<TaskInfo>> subTasksByPosition =
        subTasks.stream().collect(Collectors.groupingBy(TaskInfo::getPosition));
    assertStopNodeSequence(subTasksByPosition, true, true, false);
  }

  @Test
  public void testStopNonMasterNode() {
    Customer customer = ModelFactory.testCustomer("tc4", "Test Customer 4");
    Universe universe = createUniverse(customer.getId());
    UniverseDefinitionTaskParams.UserIntent userIntent =
        new UniverseDefinitionTaskParams.UserIntent();
    userIntent.numNodes = 5;
    userIntent.replicationFactor = 3;
    userIntent.ybSoftwareVersion = "2.16.7.0-b1";
    userIntent.regionList = ImmutableList.of(region.getUuid());

    TestUtils.initUserIntent(
        userIntent,
        defaultProvider,
        ApiUtils.UTIL_INST_TYPE,
        ApiUtils.getDummyDeviceInfo(1, 100),
        "demo-access");
    universe =
        Universe.saveDetails(
            universe.getUniverseUUID(),
            ApiUtils.mockUniverseUpdater(userIntent, true /* setMasters */));

    NodeTaskParams taskParams =
        UniverseControllerRequestBinder.deepCopy(
            universe.getUniverseDetails(), NodeTaskParams.class);
    taskParams.setUniverseUUID(universe.getUniverseUUID());

    TaskInfo taskInfo = submitTask(taskParams, "host-n4");
    assertEquals(Success, taskInfo.getTaskState());

    NodeDetails node = Universe.getOrBadRequest(universe.getUniverseUUID()).getNode("host-n4");
    assertFalse(node.isTserver);
    assertFalse(node.isMaster);

    verify(mockNodeManager, times(1)).nodeCommand(any(), any());
    List<TaskInfo> subTasks = taskInfo.getSubTasks();
    Map<Integer, List<TaskInfo>> subTasksByPosition =
        subTasks.stream().collect(Collectors.groupingBy(TaskInfo::getPosition));
    assertStopNodeSequence(subTasksByPosition, false, false, false);
  }

  @Test
  public void testStopNonMasterNodeWithYBC() {
    Customer customer = ModelFactory.testCustomer("tc2", "Test Customer 2");
    Universe universe =
        createUniverse(
            "Test Universe", UUID.randomUUID(), customer.getId(), CloudType.aws, null, null, true);
    UniverseDefinitionTaskParams.UserIntent userIntent =
        new UniverseDefinitionTaskParams.UserIntent();
    userIntent.numNodes = 5;
    userIntent.replicationFactor = 3;
    userIntent.ybSoftwareVersion = "2.16.7.0-b1";
    userIntent.regionList = ImmutableList.of(region.getUuid());
    TestUtils.initUserIntent(
        userIntent,
        defaultProvider,
        ApiUtils.UTIL_INST_TYPE,
        ApiUtils.getDummyDeviceInfo(1, 100),
        "demo-access");

    PlacementInfo placementInfo =
        PlacementInfoUtil.getPlacementInfo(
            ClusterType.PRIMARY,
            userIntent,
            userIntent.replicationFactor,
            null,
            Collections.emptyList());
    universe =
        Universe.saveDetails(
            universe.getUniverseUUID(),
            ApiUtils.mockUniverseUpdater(
                userIntent,
                "host",
                true /* setMasters */,
                false /* updateInProgress */,
                placementInfo,
                true /* enableYbc */));

    NodeTaskParams taskParams =
        UniverseControllerRequestBinder.deepCopy(
            universe.getUniverseDetails(), NodeTaskParams.class);
    taskParams.setUniverseUUID(universe.getUniverseUUID());

    TaskInfo taskInfo = submitTask(taskParams, "host-n4");
    assertEquals(Success, taskInfo.getTaskState());

    NodeDetails node = Universe.getOrBadRequest(universe.getUniverseUUID()).getNode("host-n4");
    assertFalse(node.isTserver);
    assertFalse(node.isMaster);

    verify(mockNodeManager, times(1)).nodeCommand(any(), any());
    List<TaskInfo> subTasks = taskInfo.getSubTasks();
    Map<Integer, List<TaskInfo>> subTasksByPosition =
        subTasks.stream().collect(Collectors.groupingBy(TaskInfo::getPosition));
    assertStopNodeSequence(subTasksByPosition, false, true, false);
  }

  @Test
  public void testStopUnknownNode() {
    NodeTaskParams taskParams =
        UniverseControllerRequestBinder.deepCopy(
            defaultUniverse.getUniverseDetails(), NodeTaskParams.class);
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    // Throws at validateParams check.
    assertThrows(PlatformServiceException.class, () -> submitTask(taskParams, "host-n9"));
  }

  @Test
  public void testStopDedicatedMasterNode() {
    AtomicReference<String> nodeName = new AtomicReference<>();
    Universe universe =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> {
              u.getUniverseDetails().getPrimaryCluster().userIntent.ybSoftwareVersion =
                  "2.16.7.0-b1";
              NodeDetails node =
                  u.getUniverseDetails().nodeDetailsSet.stream()
                      .filter(n -> n.isMaster)
                      .findFirst()
                      .get();
              node.dedicatedTo = UniverseDefinitionTaskBase.ServerType.MASTER;
              node.isMaster = true;
              node.isTserver = false;
              nodeName.set(node.getNodeName());
            },
            false);

    NodeTaskParams taskParams =
        UniverseControllerRequestBinder.deepCopy(
            universe.getUniverseDetails(), NodeTaskParams.class);
    taskParams.setUniverseUUID(universe.getUniverseUUID());

    TaskInfo taskInfo = submitTask(taskParams, nodeName.get());
    assertEquals(Success, taskInfo.getTaskState());

    NodeDetails node =
        Universe.getOrBadRequest(defaultUniverse.getUniverseUUID()).getNode(nodeName.get());
    assertFalse(node.isTserver);
    assertFalse(node.isMaster);

    verify(mockNodeManager, times(1)).nodeCommand(any(), any());
    List<TaskInfo> subTasks = taskInfo.getSubTasks();
    Map<Integer, List<TaskInfo>> subTasksByPosition =
        subTasks.stream().collect(Collectors.groupingBy(TaskInfo::getPosition));
    assertTasks(
        STOP_NODE_TASK_SEQUENCE_DEDICATED_MASTER,
        STOP_NODE_DEDICATED_MASTER_EXPECTED_RESULTS,
        subTasksByPosition);
  }

  @Test
  public void testStopNodeInUniverseRetries() {
    Customer customer = ModelFactory.testCustomer("tc3", "Test Customer 3");
    Universe universe =
        createUniverse(
            "Test Universe 2",
            UUID.randomUUID(),
            customer.getId(),
            CloudType.aws,
            null,
            null,
            true);
    UniverseDefinitionTaskParams.UserIntent userIntent =
        new UniverseDefinitionTaskParams.UserIntent();
    userIntent.numNodes = 3;
    userIntent.replicationFactor = 3;
    userIntent.ybSoftwareVersion = "2.16.7.0-b1";
    userIntent.regionList = ImmutableList.of(region.getUuid());
    TestUtils.initUserIntent(
        userIntent,
        defaultProvider,
        ApiUtils.UTIL_INST_TYPE,
        ApiUtils.getDummyDeviceInfo(1, 100),
        "demo-access");
    PlacementInfo placementInfo =
        PlacementInfoUtil.getPlacementInfo(
            ClusterType.PRIMARY,
            userIntent,
            userIntent.replicationFactor,
            null,
            Collections.emptyList());
    universe =
        Universe.saveDetails(
            universe.getUniverseUUID(),
            ApiUtils.mockUniverseUpdater(
                userIntent,
                "host",
                true /* setMasters */,
                false /* updateInProgress */,
                placementInfo,
                true /* enableYbc */));
    NodeTaskParams taskParams =
        UniverseControllerRequestBinder.deepCopy(
            universe.getUniverseDetails(), NodeTaskParams.class);
    taskParams.setUniverseUUID(universe.getUniverseUUID());
    taskParams.nodeName = "host-n1";
    super.verifyTaskRetries(
        customer,
        CustomerTask.TaskType.Stop,
        CustomerTask.TargetType.Universe,
        universe.getUniverseUUID(),
        TaskType.StopNodeInUniverse,
        taskParams);
  }

  // Stopping a master node starts a replacement master, which gets the universe key from YBA.
  @Test
  public void testStopMasterNodeFailsKmsCheckBeforeStop() {
    mockListMastersForChangeConfig();
    setUpUniverseKeyInKms(defaultUniverse.getUniverseUUID(), false /* kmsWorks */);
    NodeTaskParams taskParams =
        UniverseControllerRequestBinder.deepCopy(
            defaultUniverse.getUniverseDetails(), NodeTaskParams.class);
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    TaskInfo taskInfo = submitTask(taskParams, "host-n1");
    assertEquals(TaskInfo.State.Failure, taskInfo.getTaskState());
    assertKmsCheckFailed(taskInfo);
    verify(mockNodeManager, never()).nodeCommand(eq(NodeManager.NodeCommandType.Control), any());
  }
}
