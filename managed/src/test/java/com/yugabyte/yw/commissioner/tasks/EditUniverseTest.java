// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks;

import static com.yugabyte.yw.common.TestHelper.createTempFile;
import static com.yugabyte.yw.forms.UniverseConfigureTaskParams.ClusterOperationType.EDIT;
import static com.yugabyte.yw.models.TaskInfo.State.Aborted;
import static com.yugabyte.yw.models.TaskInfo.State.Failure;
import static com.yugabyte.yw.models.TaskInfo.State.Success;
import static org.hamcrest.CoreMatchers.containsString;
import static org.hamcrest.MatcherAssert.assertThat;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNotEquals;
import static org.junit.Assert.assertNotNull;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;
import static org.junit.Assert.fail;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyBoolean;
import static org.mockito.ArgumentMatchers.anyInt;
import static org.mockito.ArgumentMatchers.anyList;
import static org.mockito.ArgumentMatchers.anyLong;
import static org.mockito.ArgumentMatchers.anyString;
import static org.mockito.ArgumentMatchers.contains;
import static org.mockito.ArgumentMatchers.endsWith;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.atLeastOnce;
import static org.mockito.Mockito.clearInvocations;
import static org.mockito.Mockito.doAnswer;
import static org.mockito.Mockito.doReturn;
import static org.mockito.Mockito.doThrow;
import static org.mockito.Mockito.lenient;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;
import static play.mvc.Http.Status.BAD_REQUEST;

import com.fasterxml.jackson.core.JsonProcessingException;
import com.fasterxml.jackson.databind.JsonNode;
import com.fasterxml.jackson.databind.node.ArrayNode;
import com.fasterxml.jackson.databind.node.ObjectNode;
import com.google.common.collect.ImmutableList;
import com.google.common.collect.ImmutableMap;
import com.google.common.collect.ImmutableSet;
import com.google.common.collect.Iterables;
import com.google.common.net.HostAndPort;
import com.yugabyte.yw.cloud.PublicCloudConstants;
import com.yugabyte.yw.commissioner.Commissioner;
import com.yugabyte.yw.commissioner.Common;
import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.commissioner.UserTaskDetails.SubTaskGroupType;
import com.yugabyte.yw.commissioner.tasks.local.LocalProviderUniverseTestBase;
import com.yugabyte.yw.commissioner.tasks.params.NodeTaskParams;
import com.yugabyte.yw.commissioner.tasks.subtasks.AnsibleConfigureServers;
import com.yugabyte.yw.commissioner.tasks.subtasks.AnsibleCreateServer;
import com.yugabyte.yw.commissioner.tasks.subtasks.DoCapacityReservation;
import com.yugabyte.yw.commissioner.tasks.subtasks.InstanceActions;
import com.yugabyte.yw.commissioner.tasks.subtasks.ModifyBlackList;
import com.yugabyte.yw.common.ApiUtils;
import com.yugabyte.yw.common.DeltaEvaluator;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.NodeDetailsArrayComparator;
import com.yugabyte.yw.common.NodeManager;
import com.yugabyte.yw.common.NodeUniverseContext;
import com.yugabyte.yw.common.PlacementInfoUtil;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.ShellResponse;
import com.yugabyte.yw.common.TestUtils;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.certmgmt.CertConfigType;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.ProviderConfKeys;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.common.gflags.GFlagsUtil;
import com.yugabyte.yw.common.gflags.SpecificGFlags;
import com.yugabyte.yw.common.utils.ManagedLoadBalancerUtil;
import com.yugabyte.yw.controllers.handlers.UniverseCRUDHandler;
import com.yugabyte.yw.forms.CertsRotateParams.CertRotationType;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.forms.UpgradeTaskParams;
import com.yugabyte.yw.forms.YbcThrottleParameters;
import com.yugabyte.yw.forms.YbcThrottleTaskParams;
import com.yugabyte.yw.metrics.MetricQueryResponse;
import com.yugabyte.yw.models.AvailabilityZone;
import com.yugabyte.yw.models.CertificateInfo;
import com.yugabyte.yw.models.CustomerTask;
import com.yugabyte.yw.models.ImageBundle;
import com.yugabyte.yw.models.ImageBundleDetails;
import com.yugabyte.yw.models.NodeAgent;
import com.yugabyte.yw.models.NodeInstance;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Region;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.DeviceInfo;
import com.yugabyte.yw.models.helpers.ManagedLoadBalancer;
import com.yugabyte.yw.models.helpers.ManagedLoadBalancerState;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.NodeDetails.NodeState;
import com.yugabyte.yw.models.helpers.PlacementInfo;
import com.yugabyte.yw.models.helpers.PlacementInfo.PlacementRegion;
import com.yugabyte.yw.models.helpers.StateTransitionDetails;
import com.yugabyte.yw.models.helpers.TaskType;
import com.yugabyte.yw.nodeagent.ServerControlInput;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.Comparator;
import java.util.HashMap;
import java.util.HashSet;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.Objects;
import java.util.Optional;
import java.util.Set;
import java.util.TreeMap;
import java.util.UUID;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicReference;
import java.util.function.Consumer;
import java.util.function.Function;
import java.util.stream.Collectors;
import java.util.stream.Stream;
import org.apache.commons.lang3.tuple.ImmutablePair;
import org.apache.pekko.japi.function.Predicate;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.mockito.ArgumentCaptor;
import org.mockito.ArgumentMatchers;
import org.mockito.Mockito;
import org.mockito.junit.MockitoJUnitRunner;
import org.slf4j.LoggerFactory;
import org.yb.client.ChangeConfigResponse;
import org.yb.client.ChangeMasterClusterConfigResponse;
import org.yb.client.GetLoadMovePercentResponse;
import org.yb.client.GetMasterClusterConfigResponse;
import org.yb.client.IsServerReadyResponse;
import org.yb.client.LeaderStepDownResponse;
import org.yb.client.ListLiveTabletServersResponse;
import org.yb.client.ListMasterRaftPeersResponse;
import org.yb.client.ListTabletServersResponse;
import org.yb.client.RemoveTabletServerResponse;
import org.yb.master.CatalogEntityInfo;
import org.yb.util.PeerInfo;
import org.yb.util.ServerInfo;
import org.yb.util.TabletServerInfo;
import play.libs.Json;

@RunWith(MockitoJUnitRunner.class)
public class EditUniverseTest extends UniverseModifyBaseTest {

  private static final List<TaskType> UNIVERSE_EXPAND_TASK_SEQUENCE =
      ImmutableList.of(
          TaskType.CheckLeaderlessTablets,
          TaskType.UpdateConsistencyCheck,
          TaskType.FreezeUniverse,
          TaskType.SetNodeStatus, // ToBeAdded to Adding
          TaskType.AnsibleDestroyServer,
          TaskType.MarkUniverseForHealthScriptReUpload,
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
          TaskType.AnsibleConfigureServers,
          TaskType.AnsibleConfigureServers, // GFlags
          TaskType.AnsibleConfigureServers, // GFlags
          TaskType.SetNodeStatus,
          TaskType.WaitForClockSync, // Ensure clock skew is low enough
          TaskType.SwamperTargetsFileUpdate,
          TaskType.ModifyBlackList,
          TaskType.WaitForClockSync, // Ensure clock skew is low enough
          TaskType.AnsibleClusterServerCtl,
          TaskType.WaitForServer,
          TaskType.WaitForServer, // check if postgres is up
          TaskType.SwamperTargetsFileUpdate,
          TaskType.MarkRollbackUnsafe,
          TaskType.ModifyBlackList,
          TaskType.UpdatePlacementInfo,
          TaskType.WaitForLeadersOnPreferredOnly,
          TaskType.AnsibleClusterServerCtl,
          TaskType.WaitForServer,
          TaskType.ChangeMasterConfig, // Add
          TaskType.CheckFollowerLag, // Add
          TaskType.WaitForMasterLeader,
          TaskType.AnsibleConfigureServers, // Tservers
          TaskType.AnsibleConfigureServers, // Masters
          TaskType.SetFlagInMemory,
          TaskType.SetFlagInMemory,
          TaskType.ChangeMasterConfig, // Remove
          TaskType.WaitForMasterLeader,
          TaskType.UpdateNodeProcess,
          TaskType.AnsibleConfigureServers, // Tservers
          TaskType.AnsibleConfigureServers, // Masters
          TaskType.SetFlagInMemory,
          TaskType.SetFlagInMemory,
          TaskType.AnsibleClusterServerCtl, // Stop master
          TaskType.SetNodeState,
          TaskType.SwamperTargetsFileUpdate,
          TaskType.UpdateUniverseIntent,
          TaskType.WaitForTServerHeartBeats,
          TaskType.UniverseUpdateSucceeded);

  private static final List<TaskType> UNIVERSE_EXPAND_TASK_SEQUENCE_ON_PREM =
      ImmutableList.of(
          TaskType.CheckLeaderlessTablets,
          TaskType.PreflightNodeCheck,
          TaskType.UpdateConsistencyCheck,
          TaskType.FreezeUniverse,
          TaskType.SetNodeStatus, // ToBeAdded to Adding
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
          TaskType.AnsibleConfigureServers,
          TaskType.AnsibleConfigureServers, // GFlags
          TaskType.AnsibleConfigureServers, // GFlags
          TaskType.SetNodeStatus,
          TaskType.WaitForClockSync, // Ensure clock skew is low enough
          TaskType.SwamperTargetsFileUpdate,
          TaskType.ModifyBlackList,
          TaskType.WaitForClockSync, // Ensure clock skew is low enough
          TaskType.AnsibleClusterServerCtl,
          TaskType.WaitForServer,
          TaskType.WaitForServer, // check if postgres is up
          TaskType.SwamperTargetsFileUpdate,
          TaskType.MarkRollbackUnsafe,
          TaskType.ModifyBlackList,
          TaskType.UpdatePlacementInfo,
          TaskType.WaitForLeadersOnPreferredOnly,
          TaskType.AnsibleClusterServerCtl,
          TaskType.WaitForServer,
          TaskType.ChangeMasterConfig, // Add
          TaskType.CheckFollowerLag, // Add
          TaskType.WaitForMasterLeader,
          TaskType.AnsibleConfigureServers, // Tservers
          TaskType.AnsibleConfigureServers, // Masters
          TaskType.SetFlagInMemory,
          TaskType.SetFlagInMemory,
          TaskType.ChangeMasterConfig, // Remove
          TaskType.WaitForMasterLeader,
          TaskType.UpdateNodeProcess,
          TaskType.AnsibleConfigureServers, // Tservers
          TaskType.AnsibleConfigureServers, // Masters
          TaskType.SetFlagInMemory,
          TaskType.SetFlagInMemory,
          TaskType.AnsibleClusterServerCtl, // Stop master
          TaskType.SetNodeState,
          TaskType.SwamperTargetsFileUpdate,
          TaskType.UpdateUniverseIntent,
          TaskType.WaitForTServerHeartBeats,
          TaskType.UniverseUpdateSucceeded);

  private void assertTaskSequence(
      List<TaskType> sequence, Map<Integer, List<TaskInfo>> subTasksByPosition) {
    int position = 0;
    assertEquals(sequence.size(), subTasksByPosition.size());
    for (TaskType taskType : sequence) {
      List<TaskInfo> tasks = subTasksByPosition.get(position);
      assertTrue(tasks.size() > 0);
      assertEquals("at position " + position, taskType, tasks.get(0).getTaskType());
      position++;
    }
  }

  @Override
  @Before
  public void setUp() {
    super.setUp();
    // Disable comprehensive prechecks (CheckNodeCommandExecution, CheckServiceLiveness) so task
    // sequence
    // assertions remain valid. Tests verify core EditUniverse behavior.
    factory
        .forUniverse(defaultUniverse)
        .setValue(UniverseConfKeys.enableComprehensivePrechecks.getKey(), "false");
    factory
        .forUniverse(onPremUniverse)
        .setValue(UniverseConfKeys.enableComprehensivePrechecks.getKey(), "false");

    CatalogEntityInfo.SysClusterConfigEntryPB.Builder configBuilder =
        CatalogEntityInfo.SysClusterConfigEntryPB.newBuilder().setVersion(1);
    GetMasterClusterConfigResponse mockConfigResponse =
        new GetMasterClusterConfigResponse(1111, "", configBuilder.build(), null);
    ChangeMasterClusterConfigResponse mockMasterChangeConfigResponse =
        new ChangeMasterClusterConfigResponse(1111, "", null);
    ChangeConfigResponse mockChangeConfigResponse = mock(ChangeConfigResponse.class);
    ListTabletServersResponse mockListTabletServersResponse = mock(ListTabletServersResponse.class);
    when(mockListTabletServersResponse.getTabletServersCount()).thenReturn(10);

    try {
      when(mockClient.waitForMaster(any(), anyLong())).thenReturn(true);
      when(mockClient.getMasterClusterConfig()).thenReturn(mockConfigResponse);
      when(mockClient.changeMasterClusterConfig(any())).thenReturn(mockMasterChangeConfigResponse);
      when(mockClient.changeMasterConfig(
              anyString(), anyInt(), anyBoolean(), anyBoolean(), anyString()))
          .thenReturn(mockChangeConfigResponse);
      when(mockClient.setFlag(any(), anyString(), anyString(), anyBoolean()))
          .thenReturn(Boolean.TRUE);
      when(mockClient.listTabletServers()).thenReturn(mockListTabletServersResponse);
      ListMasterRaftPeersResponse listMastersResponse = mock(ListMasterRaftPeersResponse.class);
      lenient().when(listMastersResponse.getPeersList()).thenReturn(Collections.emptyList());
      lenient().when(mockClient.listMasterRaftPeers()).thenReturn(listMastersResponse);
      when(mockClient.waitForAreLeadersOnPreferredOnlyCondition(anyLong())).thenReturn(true);
      mockClockSyncResponse(mockNodeUniverseManager);
      mockLocaleCheckResponse(mockNodeUniverseManager);
      mockDbNodePortConnectivityResponse(mockNodeUniverseManager);
      when(mockClient.getLoadMoveCompletion())
          .thenReturn(new GetLoadMovePercentResponse(0, "", 100.0, 0, 0, null));
      ListLiveTabletServersResponse mockListLiveTabletServersResponse =
          mock(ListLiveTabletServersResponse.class);
      lenient()
          .when(mockListLiveTabletServersResponse.getTabletServers())
          .thenReturn(new ArrayList<>());
      lenient()
          .when(mockClient.listLiveTabletServers())
          .thenReturn(mockListLiveTabletServersResponse);
    } catch (Exception e) {
      fail(e.getMessage());
    }
    mockWaits(mockClient);
    when(mockClient.waitForServer(any(), anyLong())).thenReturn(true);
    when(mockYBClient.getUniverseClient(any())).thenReturn(mockClient);
    when(mockYBClient.getClient(any(), any())).thenReturn(mockClient);
    when(mockYBClient.getClientWithConfig(any())).thenReturn(mockClient);
    setFollowerLagMock();
    setLeaderlessTabletsMock();
    when(mockClient.getLeaderMasterHostAndPort()).thenReturn(HostAndPort.fromHost("10.0.0.1"));
  }

  private TaskInfo submitTask(UniverseDefinitionTaskParams taskParams) {
    try {
      UUID taskUUID = commissioner.submit(TaskType.EditUniverse, taskParams);
      return waitForTask(taskUUID);
    } catch (InterruptedException e) {
      assertNull(e.getMessage());
    }
    return null;
  }

  @Test
  public void testComprehensivePrechecksSkippedOnRetryForEditUniverse() {
    Universe universe = defaultUniverse;
    universe =
        Universe.saveDetails(
            universe.getUniverseUUID(),
            univ -> {
              univ.getUniverseDetails().getPrimaryCluster().userIntent.instanceTags =
                  ImmutableMap.of("q", "v", "q1", "v1", "q3", "v3");
            });
    factory.forUniverse(universe).setValue("yb.checks.node_disk_size.target_usage_percentage", "0");
    factory
        .forUniverse(universe)
        .setValue(UniverseConfKeys.enableComprehensivePrechecks.getKey(), "true");
    when(mockNodeUniverseManager.runCommand(any(NodeUniverseContext.class), anyList()))
        .thenAnswer(
            inv -> {
              List<String> cmd = inv.getArgument(1);
              if (cmd != null && cmd.toString().contains("command-execution-test")) {
                return ShellResponse.create(
                    0, ShellResponse.RUN_COMMAND_OUTPUT_PREFIX + " command-execution-test");
              }
              return ShellResponse.create(0, "Command output:\nLinux x86_64");
            });
    UniverseDefinitionTaskParams taskParams1 = universe.getUniverseDetails();
    taskParams1.setUniverseUUID(universe.getUniverseUUID());
    TestUtils.existingProviderInitializer(taskParams1.getPrimaryCluster().userIntent)
        .setInstanceTags(ImmutableMap.of("q", "vq", "q2", "v2"));
    taskParams1.setRunOnlyPrechecks(true);

    TaskInfo taskInfo1 = submitTask(taskParams1);
    assertEquals(Success, taskInfo1.getTaskState());
    assertTrue(
        taskInfo1.getSubTasks().stream()
            .anyMatch(t -> t.getTaskType() == TaskType.CheckNodeCommandExecution));
    assertTrue(
        taskInfo1.getSubTasks().stream()
            .anyMatch(t -> t.getTaskType() == TaskType.CheckServiceLiveness));

    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    UniverseDefinitionTaskParams taskParams2 = universe.getUniverseDetails();
    taskParams2.setUniverseUUID(universe.getUniverseUUID());

    TestUtils.existingProviderInitializer(taskParams2.getPrimaryCluster().userIntent)
        .setInstanceTags(ImmutableMap.of("q", "vq2", "q2", "v2b"));
    taskParams2.setRunOnlyPrechecks(true);
    taskParams2.setPreviousTaskUUID(taskInfo1.getUuid());

    TaskInfo taskInfo2 = submitTask(taskParams2);
    assertEquals(Success, taskInfo2.getTaskState());
    assertFalse(
        taskInfo2.getSubTasks().stream()
            .anyMatch(t -> t.getTaskType() == TaskType.CheckNodeCommandExecution));
    assertFalse(
        taskInfo2.getSubTasks().stream()
            .anyMatch(t -> t.getTaskType() == TaskType.CheckServiceLiveness));
  }

  @Test
  public void testEditTags() throws JsonProcessingException {
    Universe universe = defaultUniverse;
    universe =
        Universe.saveDetails(
            universe.getUniverseUUID(),
            univ -> {
              TestUtils.existingProviderInitializer(
                      univ.getUniverseDetails().getPrimaryCluster().userIntent)
                  .setInstanceTags(ImmutableMap.of("q", "v", "q1", "v1", "q3", "v3"));
            });
    factory.forUniverse(universe).setValue("yb.checks.node_disk_size.target_usage_percentage", "0");
    UniverseDefinitionTaskParams taskParams = universe.getUniverseDetails();
    taskParams.setUniverseUUID(universe.getUniverseUUID());
    Map<String, String> newTags = ImmutableMap.of("q", "vq", "q2", "v2");
    TestUtils.existingProviderInitializer(taskParams.getPrimaryCluster().userIntent)
        .setInstanceTags(newTags);
    TaskInfo taskInfo = submitTask(taskParams);
    assertEquals(Success, taskInfo.getTaskState());
    List<TaskInfo> subTasks = taskInfo.getSubTasks();
    Map<Integer, List<TaskInfo>> subTasksByPosition =
        subTasks.stream().collect(Collectors.groupingBy(TaskInfo::getPosition));

    List<TaskInfo> instanceActions = subTasksByPosition.get(3);
    assertEquals(
        new ArrayList<>(
            Arrays.asList(
                TaskType.InstanceActions, TaskType.InstanceActions, TaskType.InstanceActions)),
        instanceActions.stream()
            .map(t -> t.getTaskType())
            .collect(Collectors.toCollection(ArrayList::new)));
    JsonNode details = instanceActions.get(0).getTaskParams();
    assertEquals(Json.toJson(newTags), details.get("tags"));
    assertEquals("q1,q3", details.get("deleteTags").asText());

    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertEquals(
        new HashMap<>(newTags),
        new HashMap<>(universe.getUniverseDetails().getPrimaryCluster().userIntent.instanceTags));
  }

  @Test
  public void testEditTagsUnsupportedProvider() {
    Universe universe = defaultUniverse;
    universe =
        Universe.saveDetails(
            universe.getUniverseUUID(),
            univ -> {
              TestUtils.existingProviderInitializer(
                      univ.getUniverseDetails().getPrimaryCluster().userIntent)
                  .setProviderType(Common.CloudType.onprem)
                  .setInstanceTags(ImmutableMap.of("q", "v"));
            });
    factory.forUniverse(universe).setValue("yb.checks.node_disk_size.target_usage_percentage", "0");
    UniverseDefinitionTaskParams taskParams = universe.getUniverseDetails();
    taskParams.setUniverseUUID(universe.getUniverseUUID());
    Map<String, String> newTags = ImmutableMap.of("q1", "v1");
    TestUtils.existingProviderInitializer(taskParams.getPrimaryCluster().userIntent)
        .setInstanceTags(newTags);
    TaskInfo taskInfo = submitTask(taskParams);
    assertEquals(Success, taskInfo.getTaskState());
    List<TaskInfo> subTasks = taskInfo.getSubTasks();
    assertEquals(
        0, subTasks.stream().filter(t -> t.getTaskType() == TaskType.InstanceActions).count());
  }

  @Test
  public void testExpandSuccess() {
    Universe universe = defaultUniverse;
    factory.forUniverse(universe).setValue("yb.checks.node_disk_size.target_usage_percentage", "0");
    UniverseDefinitionTaskParams taskParams = performExpand(universe, true /* move master */);
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
    TaskInfo taskInfo = submitTask(taskParams);
    assertEquals(Success, taskInfo.getTaskState());
    List<TaskInfo> subTasks = taskInfo.getSubTasks();
    Map<Integer, List<TaskInfo>> subTasksByPosition =
        subTasks.stream().collect(Collectors.groupingBy(TaskInfo::getPosition));
    assertTaskSequence(UNIVERSE_EXPAND_TASK_SEQUENCE, subTasksByPosition);
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertEquals(5, universe.getUniverseDetails().nodeDetailsSet.size());
  }

  @Test
  public void testExpandKeepsUniverseYbcFlags() {
    // PLAT-23216: a retry reuses its first params, so the edit must not use the ybcFlags they carry
    // over a throttle update made since, in the universe or on the nodes it configures.
    Map<String, String> throttleFlags = Map.of("max_concurrent_uploads", "8");
    Universe universe =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> u.getUniverseDetails().getPrimaryCluster().userIntent.ybcFlags = throttleFlags,
            false);
    factory.forUniverse(universe).setValue("yb.checks.node_disk_size.target_usage_percentage", "0");
    UniverseDefinitionTaskParams taskParams = performExpand(universe, true /* move master */);
    taskParams.getPrimaryCluster().userIntent.ybcFlags = Map.of("max_concurrent_uploads", "2");
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
    TaskInfo taskInfo = submitTask(taskParams);
    assertEquals(Success, taskInfo.getTaskState());
    List<JsonNode> configuredYbcFlags =
        taskInfo.getSubTasks().stream()
            .filter(t -> t.getTaskType() == TaskType.AnsibleConfigureServers)
            .map(t -> t.getTaskParams().get("ybcGflags"))
            .filter(Objects::nonNull)
            .collect(Collectors.toList());
    assertTrue(configuredYbcFlags.contains(Json.toJson(throttleFlags)));
    assertFalse(configuredYbcFlags.contains(Json.toJson(Map.of("max_concurrent_uploads", "2"))));
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertEquals(
        throttleFlags, universe.getUniverseDetails().getPrimaryCluster().userIntent.ybcFlags);
  }

  @Test
  public void testExpandWithCapacityReservationAzureSuccess() {
    factory
        .globalRuntimeConf()
        .setValue(ProviderConfKeys.enableCapacityReservationAzure.getKey(), "true");
    Region region = Region.create(azuProvider, "region-1", "region-1", "yb-image");
    Universe universe = createUniverseForProvider("universe-test", azuProvider);
    factory
        .forUniverse(universe)
        .setValue(UniverseConfKeys.enableComprehensivePrechecks.getKey(), "false");

    UniverseDefinitionTaskParams taskParams = universe.getUniverseDetails();
    taskParams.creatingUser = defaultUser;
    taskParams.setUniverseUUID(universe.getUniverseUUID());
    taskParams.getPrimaryCluster().userIntent.numNodes += 2;
    taskParams.getPrimaryCluster().placementInfo.azStream().findFirst().get().numNodesInAZ += 2;
    taskParams.userAZSelected = true;
    PlacementInfoUtil.updateUniverseDefinition(
        taskParams, defaultCustomer.getId(), taskParams.getPrimaryCluster().uuid, EDIT);
    updateIPs(taskParams);
    taskParams.expectedUniverseVersion = 2;
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
    TaskInfo taskInfo = submitTask(taskParams);

    assertEquals(Success, taskInfo.getTaskState());
    universe = Universe.getOrBadRequest(taskParams.getUniverseUUID());

    verifyCapacityReservationAZU(
        universe.getUniverseUUID(),
        AzureReservationGroup.of(
            region,
            Map.of(
                universe
                    .getUniverseDetails()
                    .getPrimaryCluster()
                    .userIntent
                    .getBaseInstanceType(azuProvider.getUuid()),
                Map.of("1", Arrays.asList("host-n4", "host-n5")))));

    verifyNodeInteractionsCapacityReservation(
        20,
        NodeManager.NodeCommandType.Create,
        params -> ((AnsibleCreateServer.Params) params).capacityReservation,
        Map.of(
            DoCapacityReservation.getCapacityReservationGroupName(
                universe.getUniverseUUID(),
                UniverseDefinitionTaskParams.ClusterType.PRIMARY.name(),
                region.getCode()),
            Arrays.asList("host-n4", "host-n5")));
  }

  @Test
  public void testExpandWithCapacityReservationAwsSuccess() {
    factory
        .globalRuntimeConf()
        .setValue(ProviderConfKeys.enableCapacityReservationAws.getKey(), "true");
    Region.create(defaultProvider, "region-2", "region-2", "yb-image");
    Universe universe = createUniverseForProvider("universe-test", defaultProvider);
    factory
        .forUniverse(universe)
        .setValue(UniverseConfKeys.enableComprehensivePrechecks.getKey(), "false");
    UniverseDefinitionTaskParams taskParams = performExpand(universe, false /* move master */);
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
    TaskInfo taskInfo = submitTask(taskParams);

    assertEquals(Success, taskInfo.getTaskState());
    universe = Universe.getOrBadRequest(taskParams.getUniverseUUID());

    verifyCapacityReservationAws(
        universe.getUniverseUUID(),
        Map.of(
            universe
                .getUniverseDetails()
                .getPrimaryCluster()
                .userIntent
                .getBaseInstanceType(defaultProvider.getUuid()),
            Map.of("1", new ZoneData("region-1", Arrays.asList("host-n4", "host-n5")))));

    verifyNodeInteractionsCapacityReservation(
        18,
        NodeManager.NodeCommandType.Create,
        params -> ((AnsibleCreateServer.Params) params).capacityReservation,
        Map.of(
            DoCapacityReservation.getZoneInstanceCapacityReservationName(
                universe.getUniverseUUID(),
                UniverseDefinitionTaskParams.ClusterType.PRIMARY.name(),
                "1",
                universe
                    .getUniverseDetails()
                    .getPrimaryCluster()
                    .userIntent
                    .getBaseInstanceType(defaultProvider.getUuid())),
            Arrays.asList("host-n4", "host-n5")));
  }

  @Test
  public void testExpandWithCapacityReservationGcpSuccess() throws Exception {
    factory
        .globalRuntimeConf()
        .setValue(ProviderConfKeys.enableCapacityReservationGcp.getKey(), "true");
    Region.create(gcpProvider, "region-2", "region-2", "yb-image");
    Universe universe = createUniverseForProvider("universe-test", gcpProvider);
    factory
        .forUniverse(universe)
        .setValue(UniverseConfKeys.enableComprehensivePrechecks.getKey(), "false");
    UniverseDefinitionTaskParams taskParams = performExpand(universe, false /* move master */);
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
    TaskInfo taskInfo = submitTask(taskParams);

    assertEquals(Success, taskInfo.getTaskState());
    universe = Universe.getOrBadRequest(taskParams.getUniverseUUID());

    verifyCapacityReservationGcp(
        universe.getUniverseUUID(),
        Map.of(
            universe
                .getUniverseDetails()
                .getPrimaryCluster()
                .userIntent
                .getBaseInstanceType(gcpProvider.getUuid()),
            Map.of("1", new ZoneData("region-1", Arrays.asList("host-n4", "host-n5")))));

    // GCP reservation names are random "r-<uuid>"; capture them to map by zone.
    ArgumentCaptor<String> nameCaptor = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<String> zoneCaptor = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<String> typeCaptor = ArgumentCaptor.forClass(String.class);
    verify(gcpProjectApiClient, org.mockito.Mockito.atLeast(0))
        .createCapacityReservation(
            nameCaptor.capture(),
            zoneCaptor.capture(),
            typeCaptor.capture(),
            org.mockito.Mockito.anyInt(),
            org.mockito.Mockito.anyMap());

    Map<String, String> zoneToName = new HashMap<>();
    for (int idx = 0; idx < nameCaptor.getAllValues().size(); idx++) {
      zoneToName.put(zoneCaptor.getAllValues().get(idx), nameCaptor.getAllValues().get(idx));
    }

    verifyNodeInteractionsCapacityReservation(
        18,
        NodeManager.NodeCommandType.Create,
        params -> ((AnsibleCreateServer.Params) params).capacityReservation,
        Map.of(zoneToName.get("az-1"), Arrays.asList("host-n4", "host-n5")));
  }

  @Test
  public void testExpandOnPremSuccess() {
    AvailabilityZone zone = AvailabilityZone.getByCode(onPremProvider, AZ_CODE);
    createOnpremInstance(zone);
    createOnpremInstance(zone);
    Universe universe = onPremUniverse;
    factory.forUniverse(universe).setValue("yb.checks.node_disk_size.target_usage_percentage", "0");
    UniverseDefinitionTaskParams taskParams = performExpand(universe, true /* move master */);
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
    factory
        .forUniverse(universe)
        .setValue(UniverseConfKeys.enableComprehensivePrechecks.getKey(), "false");
    TaskInfo taskInfo = submitTask(taskParams);
    assertEquals(Success, taskInfo.getTaskState());
    List<TaskInfo> subTasks = taskInfo.getSubTasks();
    Map<Integer, List<TaskInfo>> subTasksByPosition =
        subTasks.stream().collect(Collectors.groupingBy(TaskInfo::getPosition));
    assertTaskSequence(UNIVERSE_EXPAND_TASK_SEQUENCE_ON_PREM, subTasksByPosition);
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertEquals(5, universe.getUniverseDetails().nodeDetailsSet.size());
  }

  @Test
  public void testExpandOnPremFailNoNodes() {
    Universe universe = onPremUniverse;
    factory.forUniverse(universe).setValue("yb.checks.node_disk_size.target_usage_percentage", "0");
    AvailabilityZone zone = AvailabilityZone.getByCode(onPremProvider, AZ_CODE);
    List<NodeInstance> added = new ArrayList<>();
    added.add(createOnpremInstance(zone));
    added.add(createOnpremInstance(zone));
    UniverseDefinitionTaskParams taskParams = performExpand(universe, false /* move master */);
    added.forEach(
        nodeInstance -> {
          nodeInstance.setState(NodeInstance.State.USED);
          nodeInstance.save();
        });
    TaskInfo taskInfo = submitTask(taskParams);
    assertEquals(Failure, taskInfo.getTaskState());
  }

  @Test
  public void testExpandOnPremFailProvision() {
    AvailabilityZone zone = AvailabilityZone.getByCode(onPremProvider, AZ_CODE);
    createOnpremInstance(zone);
    createOnpremInstance(zone);
    Universe universe = onPremUniverse;
    factory.forUniverse(universe).setValue("yb.checks.node_disk_size.target_usage_percentage", "0");
    UniverseDefinitionTaskParams taskParams = performExpand(universe, false /* move master */);
    preflightResponse.message = "{\"test\": false}";
    TaskInfo taskInfo = submitTask(taskParams);
    assertEquals(Failure, taskInfo.getTaskState());
  }

  @Test
  public void testEditUniverseRetries() {
    Universe universe = defaultUniverse;
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
    factory.forUniverse(universe).setValue("yb.checks.node_disk_size.target_usage_percentage", "0");
    UniverseDefinitionTaskParams taskParams = performExpand(universe, true /* move master */);
    super.verifyTaskRetries(
        defaultCustomer,
        CustomerTask.TaskType.Edit,
        CustomerTask.TargetType.Universe,
        taskParams.getUniverseUUID(),
        TaskType.EditUniverse,
        taskParams);
    checkUniverseNodesStates(taskParams.getUniverseUUID());
    universe = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    taskParams = performShrink(universe);
    // It may not be a master but works as long as it in the universe.
    NodeDetails liveNode =
        taskParams.nodeDetailsSet.stream()
            .filter(n -> n.state != NodeState.ToBeRemoved)
            .findFirst()
            .get();
    setDumpEntitiesMock(universe, "", false);
    when(mockClient.getLeaderMasterHostAndPort())
        .thenReturn(HostAndPort.fromHost(liveNode.cloudInfo.private_ip));
    super.verifyTaskRetries(
        defaultCustomer,
        CustomerTask.TaskType.Edit,
        CustomerTask.TargetType.Universe,
        taskParams.getUniverseUUID(),
        TaskType.EditUniverse,
        taskParams);
    checkUniverseNodesStates(taskParams.getUniverseUUID());
  }

  @Test
  public void testVolumeSizeValidationIncNum() {
    Universe universe = defaultUniverse;
    factory
        .forUniverse(universe)
        .setValue(UniverseConfKeys.targetNodeDiskUsagePercentage.getKey(), "0");
    UniverseDefinitionTaskParams taskParams = performFullMove(universe);
    TestUtils.updateDeviceInfo(
        taskParams.getPrimaryCluster().userIntent,
        UniverseTaskBase.ServerType.TSERVER,
        deviceInfo -> {
          deviceInfo.volumeSize--;
          deviceInfo.numVolumes++;
          // Provisioning validates that mount points match the volume count.
          deviceInfo.mountPoints = ApiUtils.getDummyMountPoints(deviceInfo.numVolumes);
        });
    setDumpEntitiesMock(defaultUniverse, "", false);
    TaskInfo taskInfo = submitTask(taskParams);
    assertEquals(Success, taskInfo.getTaskState());
  }

  @Test
  public void testFederatedFullMoveConfiguresOnlyTheNodesItKeeps() {
    Universe universe = enableFederatedIam(defaultUniverse);
    factory
        .forUniverse(universe)
        .setValue(UniverseConfKeys.targetNodeDiskUsagePercentage.getKey(), "0");
    UniverseDefinitionTaskParams taskParams = performFullMove(universe);
    taskParams.expectedUniverseVersion = -1;
    setDumpEntitiesMock(universe, "", false);
    TaskInfo taskInfo = submitTask(taskParams);
    assertEquals(Success, taskInfo.getTaskState());
    // The removed nodes are gone from the universe, so only the new ones are configured.
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertEquals(sortedNodeNames(universe.getNodes()), federatedNodeNames(taskInfo));
  }

  @Test
  public void testEditReplacesSingleAzWithNewProvider() {
    ImageBundleDetails originalDetails = new ImageBundleDetails();
    originalDetails.setGlobalYbImage("original-ami");
    ImageBundle originalBundle =
        ImageBundle.create(defaultProvider, "original-ib", originalDetails, true);
    Universe universe =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> {
              UniverseDefinitionTaskParams.UserIntent intent =
                  u.getUniverseDetails().getPrimaryCluster().userIntent;
              TestUtils.specificationProviderInitializer(intent, defaultProvider.getUuid())
                  .setProviderType(defaultProvider.getCloudCode())
                  .setInstanceType(intent.instanceType)
                  .setDeviceInfo(intent.deviceInfo)
                  .setAccessCode(intent.accessKeyCode)
                  .setImageBundleUUID(originalBundle.getUuid());
            });
    UniverseDefinitionTaskParams.UserIntent savedIntent =
        universe.getUniverseDetails().getPrimaryCluster().userIntent;
    assertTrue(savedIntent.isMulticloudSupport());
    assertEquals(1, savedIntent.providerSpecifications.size());
    assertEquals(
        defaultProvider.getUuid(), savedIntent.providerSpecifications.get(0).getProviderUUID());

    Provider newProvider = ModelFactory.newProvider(defaultCustomer, CloudType.azu, "azu");
    Region newRegion = Region.create(newProvider, "region-2", "Region 2", "yb-image-2");
    AvailabilityZone newZone =
        AvailabilityZone.createOrThrow(newRegion, "az-new", "AZ new", "subnet-new");
    createAccessKeyForProvider("default-key-azu", newProvider);
    ImageBundleDetails newDetails = new ImageBundleDetails();
    newDetails.setGlobalYbImage("new-provider-ami");
    ImageBundle newBundle = ImageBundle.create(newProvider, "new-ib", newDetails, true);

    factory
        .forUniverse(universe)
        .setValue(UniverseConfKeys.targetNodeDiskUsagePercentage.getKey(), "0");
    UniverseDefinitionTaskParams taskParams = new UniverseDefinitionTaskParams();
    taskParams.setUniverseUUID(universe.getUniverseUUID());
    taskParams.expectedUniverseVersion = -1;
    taskParams.nodePrefix = universe.getUniverseDetails().nodePrefix;
    taskParams.nodeDetailsSet = universe.getUniverseDetails().nodeDetailsSet;
    taskParams.clusters = universe.getUniverseDetails().clusters;
    taskParams.creatingUser = defaultUser;
    Cluster primaryCluster = taskParams.getPrimaryCluster();
    UniverseDefinitionTaskParams.UserIntent newIntent = primaryCluster.userIntent.clone();
    taskParams.getPrimaryCluster().userIntent = newIntent;

    DeviceInfo deviceInfo = new DeviceInfo();
    deviceInfo.numVolumes = 2;
    deviceInfo.volumeSize = 100;
    deviceInfo.storageType = PublicCloudConstants.StorageType.Premium_LRS;

    TestUtils.specificationProviderInitializer(newIntent, newProvider.getUuid())
        .setProviderType(newProvider.getCloudCode())
        .setInstanceType("azu_instance_type")
        .setDeviceInfo(deviceInfo)
        .setAccessCode("default-key-azu")
        .setImageBundleUUID(newBundle.getUuid());
    newIntent.regionList = ImmutableList.of(newRegion.getUuid());
    newIntent.numNodes = 3;
    PlacementInfo placementInfo = new PlacementInfo();
    PlacementInfoUtil.addPlacementZone(newZone.getUuid(), placementInfo, 3, 3, true);
    primaryCluster.placementInfo = placementInfo;
    PlacementInfoUtil.updateUniverseDefinition(
        taskParams, defaultCustomer.getId(), primaryCluster.uuid, EDIT);
    assertTrue(
        taskParams.nodeDetailsSet.stream()
            .anyMatch(n -> n.state == NodeState.ToBeAdded && newZone.getUuid().equals(n.azUuid)));
    updateIPs(taskParams);
    List<String> newIps = new ArrayList<>();
    for (NodeDetails node : taskParams.nodeDetailsSet) {
      if (node.state == NodeState.ToBeAdded) {
        newIps.add(node.cloudInfo.private_ip);
      }
    }
    UniverseModifyBaseTest.mockMasterAndPeerRoles(mockClient, newIps);
    setDumpEntitiesMock(universe, "", false);
    clearInvocations(mockNodeManager);

    TaskInfo taskInfo = submitTask(taskParams);
    if (taskInfo.getTaskState() == TaskInfo.State.Failure) {
      throw new IllegalStateException(
          "Task failed " + LocalProviderUniverseTestBase.getAllErrorsStr(taskInfo));
    }

    ArgumentCaptor<NodeTaskParams> createParamsCaptor =
        ArgumentCaptor.forClass(NodeTaskParams.class);
    // The List mock reports the instance as already present, so AnsibleCreateServer waits for
    // SSH instead of issuing Create. The params are the ones Create would have used.
    verify(mockNodeManager, atLeastOnce()).nodeCommand(any(), createParamsCaptor.capture());
    NodeManager nodeManager = mock(NodeManager.class, Mockito.CALLS_REAL_METHODS);
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    boolean sawNewProviderCreate = false;
    for (NodeTaskParams nodeTaskParams : createParamsCaptor.getAllValues()) {
      if (!(nodeTaskParams instanceof AnsibleCreateServer.Params)) {
        continue;
      }
      AnsibleCreateServer.Params createParams = (AnsibleCreateServer.Params) nodeTaskParams;
      if (!newZone.getUuid().equals(createParams.azUuid)) {
        continue;
      }
      sawNewProviderCreate = true;
      UniverseDefinitionTaskParams.UserIntent resolved =
          nodeManager.getUserIntentFromParams(universe, createParams);
      UUID imageBundle =
          Util.retreiveImageBundleUUID(
              universe.getUniverseDetails().arch, resolved, createParams.getProvider());
      assertEquals(newBundle.getUuid(), imageBundle);
      assertEquals(newProvider.getUuid(), createParams.getProvider().getUuid());
    }
    assertTrue(sawNewProviderCreate);
  }

  @Test
  public void testRollbackOfFailedEditDestroysNodesOfAddedProvider() throws InterruptedException {
    // An edit that adds a provider and fails before UpdateUniverseIntent leaves the stored intent
    // without that provider. The rollback must still destroy the nodes it added there.
    Universe universe =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> {
              UniverseDefinitionTaskParams.UserIntent intent =
                  u.getUniverseDetails().getPrimaryCluster().userIntent;
              TestUtils.specificationProviderInitializer(intent, defaultProvider.getUuid())
                  .setProviderType(defaultProvider.getCloudCode())
                  .setInstanceType(intent.instanceType)
                  .setDeviceInfo(intent.deviceInfo)
                  .setAccessCode(intent.accessKeyCode);
            });
    Provider newProvider = ModelFactory.newProvider(defaultCustomer, CloudType.azu, "azu");
    Region newRegion = Region.create(newProvider, "region-2", "Region 2", "yb-image-2");
    AvailabilityZone newZone =
        AvailabilityZone.createOrThrow(newRegion, "az-new", "AZ new", "subnet-new");
    createAccessKeyForProvider("default-key-azu", newProvider);
    enableManualEditRollback(universe);

    UniverseDefinitionTaskParams taskParams = new UniverseDefinitionTaskParams();
    taskParams.setUniverseUUID(universe.getUniverseUUID());
    taskParams.expectedUniverseVersion = -1;
    taskParams.nodePrefix = universe.getUniverseDetails().nodePrefix;
    taskParams.nodeDetailsSet = universe.getUniverseDetails().nodeDetailsSet;
    taskParams.clusters = universe.getUniverseDetails().clusters;
    taskParams.creatingUser = defaultUser;
    Cluster primaryCluster = taskParams.getPrimaryCluster();
    UniverseDefinitionTaskParams.UserIntent newIntent = primaryCluster.userIntent.clone();
    primaryCluster.userIntent = newIntent;
    DeviceInfo deviceInfo = new DeviceInfo();
    deviceInfo.numVolumes = 2;
    deviceInfo.volumeSize = 100;
    deviceInfo.storageType = PublicCloudConstants.StorageType.Premium_LRS;
    TestUtils.specificationProviderInitializer(newIntent, newProvider.getUuid())
        .setProviderType(newProvider.getCloudCode())
        .setInstanceType("azu_instance_type")
        .setDeviceInfo(deviceInfo)
        .setAccessCode("default-key-azu");
    newIntent.regionList = ImmutableList.of(newRegion.getUuid());
    newIntent.numNodes = 3;
    PlacementInfo placementInfo = new PlacementInfo();
    PlacementInfoUtil.addPlacementZone(newZone.getUuid(), placementInfo, 3, 3, true);
    primaryCluster.placementInfo = placementInfo;
    PlacementInfoUtil.updateUniverseDefinition(
        taskParams, defaultCustomer.getId(), primaryCluster.uuid, EDIT);
    updateIPs(taskParams);
    setDumpEntitiesMock(universe, "", false);

    // Create fails, so the edit stops before UpdateUniverseIntent.
    doAnswer(
            invocation -> {
              ShellResponse response = new ShellResponse();
              response.message = "";
              if (!NodeManager.NodeCommandType.List.equals(invocation.getArgument(0))) {
                response.code = 100;
                response.message = "Nope";
              }
              return response;
            })
        .when(mockNodeManager)
        .nodeCommand(any(), any());
    TaskInfo failedEdit = submitTask(taskParams);
    assertEquals(Failure, failedEdit.getTaskState());
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    UniverseDefinitionTaskParams.UserIntent storedIntent =
        universe.getUniverseDetails().getPrimaryCluster().userIntent;
    assertNull(storedIntent.getProviderSpecification(newProvider.getUuid()));
    assertTrue(universe.getNodes().stream().anyMatch(n -> newZone.getUuid().equals(n.azUuid)));

    stubNodeManagerOkWithInstancesPresent();
    clearInvocations(mockNodeManager);
    TaskInfo rollbackInfo = submitRollbackEditUniverse(failedEdit, universe);
    assertEquals(
        LocalProviderUniverseTestBase.getAllErrorsStr(rollbackInfo),
        Success,
        rollbackInfo.getTaskState());

    ArgumentCaptor<NodeManager.NodeCommandType> typeCaptor =
        ArgumentCaptor.forClass(NodeManager.NodeCommandType.class);
    ArgumentCaptor<NodeTaskParams> paramsCaptor = ArgumentCaptor.forClass(NodeTaskParams.class);
    verify(mockNodeManager, atLeastOnce())
        .nodeCommand(typeCaptor.capture(), paramsCaptor.capture());
    NodeManager nodeManager = mock(NodeManager.class, Mockito.CALLS_REAL_METHODS);
    int newProviderDestroys = 0;
    for (int i = 0; i < typeCaptor.getAllValues().size(); i++) {
      NodeTaskParams params = paramsCaptor.getAllValues().get(i);
      if (typeCaptor.getAllValues().get(i) != NodeManager.NodeCommandType.Destroy
          || !newZone.getUuid().equals(params.azUuid)) {
        continue;
      }
      newProviderDestroys++;
      // NodeManager takes the access key of the node's provider from this intent.
      assertEquals(
          "default-key-azu",
          nodeManager
              .getUserIntentFromParams(universe, params)
              .getAccessKeyCodeForProvider(newProvider.getUuid()));
    }
    assertEquals(3, newProviderDestroys);
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertTrue(universe.getNodes().stream().noneMatch(n -> newZone.getUuid().equals(n.azUuid)));
    assertNull(universe.getStateTransitionDetails());
  }

  @Test
  public void testRollbackDestroyIntentForProviderMissingFromStoredIntent() {
    Provider newProvider = ModelFactory.newProvider(defaultCustomer, CloudType.azu, "azu");
    // Stored intent without provider specifications: it knows only its own provider.
    UniverseDefinitionTaskParams.UserIntent stored =
        defaultUniverse.getUniverseDetails().getPrimaryCluster().userIntent.clone();
    stored.provider = defaultProvider.getUuid().toString();
    stored.providerSpecifications = null;
    UniverseDefinitionTaskParams.UserIntent target = stored.clone();
    TestUtils.specificationProviderInitializer(target, defaultProvider.getUuid())
        .setProviderType(defaultProvider.getCloudCode())
        .setAccessCode(stored.accessKeyCode);
    TestUtils.specificationProviderInitializer(target, newProvider.getUuid())
        .setProviderType(newProvider.getCloudCode())
        .setAccessCode("default-key-azu");

    assertTrue(
        target
            == RollbackEditUniverse.chooseDestroyUserIntent(stored, target, newProvider.getUuid()));
    assertTrue(
        stored
            == RollbackEditUniverse.chooseDestroyUserIntent(
                stored, target, defaultProvider.getUuid()));
    // Neither knows the provider: keep the stored intent, as before.
    assertTrue(
        stored == RollbackEditUniverse.chooseDestroyUserIntent(stored, target, UUID.randomUUID()));
    assertTrue(
        stored
            == RollbackEditUniverse.chooseDestroyUserIntent(
                stored, null /* target */, newProvider.getUuid()));
    assertTrue(
        target
            == RollbackEditUniverse.chooseDestroyUserIntent(
                null /* stored */, target, newProvider.getUuid()));
  }

  @Test
  public void testCloudShrinkNodesInvalidDiskSize() {
    UniverseDefinitionTaskParams taskParams = getTaskParamsForDiskSizeValidation(defaultUniverse);
    // 80GB used per node on average with a total of 400GB for 5 nodes. Distribute the additional
    // 160GB (2 nodes removed) into 3 nodes with each getting 53.33GB on average.
    mockMetrics(
        taskParams,
        taskParams.nodeDetailsSet,
        n -> n.state != NodeState.ToBeAdded,
        80.0 /* Used */,
        20.0 /* Free */);
    TaskInfo taskInfo = submitTask(taskParams);
    assertEquals(Failure, taskInfo.getTaskState());
    TaskInfo subTaskInfo =
        taskInfo.getSubTasks().stream()
            .filter(st -> st.getTaskType() == TaskType.ValidateNodeDiskSize)
            .findFirst()
            .get();
    String expectedMsg =
        "Additional disk size of 160.00 GB is needed, but only 60.00 GB is available";
    assertThat(subTaskInfo.getErrorMessage(), containsString(expectedMsg));
  }

  @Test
  public void testCloudShrinkNodesValidDiskSize() {
    UniverseDefinitionTaskParams taskParams = getTaskParamsForDiskSizeValidation(defaultUniverse);
    // 60GB used per node on average with a total of 300GB for 5 nodes. Distribute the additional
    // 120GB (2 nodes removed) into 3 nodes with each getting 40GB on average.
    mockMetrics(
        taskParams,
        taskParams.nodeDetailsSet,
        n -> n.state != NodeState.ToBeAdded,
        60.0 /* Used */,
        40.0 /* Free */);
    TaskInfo taskInfo = submitTask(taskParams);
    assertEquals(Success, taskInfo.getTaskState());
  }

  @Test
  public void testOnpremShrinkNodesInvalidDiskSize() {
    UniverseDefinitionTaskParams taskParams = getTaskParamsForDiskSizeValidation(onPremUniverse);
    // 90GB used per node on average with a total of 450GB for 5 nodes. Distribute the additional
    // 180GB (2 nodes removed) into 3 nodes with each getting 60GB on average.
    mockMetrics(
        taskParams,
        taskParams.nodeDetailsSet,
        n -> n.state != NodeState.ToBeAdded,
        90.0 /* Used */,
        59.0 /* Free */);
    TaskInfo taskInfo = submitTask(taskParams);
    assertEquals(Failure, taskInfo.getTaskState());
    TaskInfo subTaskInfo =
        taskInfo.getSubTasks().stream()
            .filter(st -> st.getTaskType() == TaskType.ValidateNodeDiskSize)
            .findFirst()
            .get();
    String expectedMsg =
        "Additional disk size of 180.00 GB is needed, but only 177.00 GB is available";
    assertThat(subTaskInfo.getErrorMessage(), containsString(expectedMsg));
  }

  @Test
  public void testOnpremShrinkNodesValidDiskSize() {
    UniverseDefinitionTaskParams taskParams = getTaskParamsForDiskSizeValidation(onPremUniverse);
    // 90GB used per node on average with a total of 450GB for 5 nodes. Distribute the additional
    // 180GB (2 nodes removed) into 3 nodes with each getting 60GB on average.
    mockMetrics(
        taskParams,
        taskParams.nodeDetailsSet,
        n -> n.state != NodeState.ToBeAdded,
        90.0 /* Used */,
        61.0 /* Free */);
    TaskInfo taskInfo = submitTask(taskParams);
    assertEquals(Success, taskInfo.getTaskState());
  }

  @Test
  public void testStateTransitionDeltaClearedOnSuccessfulExpand() {
    Universe universe = defaultUniverse;
    factory
        .forUniverse(universe)
        .setValue(UniverseConfKeys.enableComprehensivePrechecks.getKey(), "false");
    UniverseDefinitionTaskParams taskParams = performExpand(universe, false /* move master */);
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
    TaskInfo taskInfo = submitTask(taskParams);
    assertEquals(Success, taskInfo.getTaskState());
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertNull(universe.getStateTransitionDetails());
  }

  @Test
  public void testStateTransitionDeltaCapturedOnFailedExpand() {
    doAnswer(
            invocation -> {
              if (NodeManager.NodeCommandType.List.equals(invocation.getArgument(0))) {
                ShellResponse listResponse = new ShellResponse();
                listResponse.message = "";
                return listResponse;
              }
              ShellResponse shellResponse = new ShellResponse();
              shellResponse.code = 100;
              shellResponse.message = "Nope";
              return shellResponse;
            })
        .when(mockNodeManager)
        .nodeCommand(any(), any());
    Universe universe = defaultUniverse;
    factory.globalRuntimeConf().setValue("yb.task.enable_edit_auto_rollback", "false");
    factory
        .forUniverse(universe)
        .setValue(UniverseConfKeys.enableComprehensivePrechecks.getKey(), "false");
    factory.forUniverse(universe).setValue("yb.checks.node_disk_size.target_usage_percentage", "0");
    UniverseDefinitionTaskParams taskParams = performExpand(universe, false /* move master */);
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
    TaskInfo taskInfo = submitTask(taskParams);
    assertEquals(Failure, taskInfo.getTaskState());
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertNotNull(universe.getStateTransitionDetails());
    assertTrue(universe.getStateTransitionDetails().isRollbackSafe());
    // EditUniverse's rollback restores this checkpoint.
    assertEquals(Boolean.TRUE, universe.getStateTransitionDetails().getRollbackSupported());
    assertNotNull(universe.getStateTransitionDetails().getDelta());
    JsonNode nodeDetailsDelta =
        universe.getStateTransitionDetails().getDelta().get("nodeDetailsSet");
    assertNotNull(nodeDetailsDelta);
    boolean hasAdd = false;
    for (JsonNode node : nodeDetailsDelta) {
      if (node.has("$deltaType") && "ADD".equals(node.get("$deltaType").asText())) {
        hasAdd = true;
        assertEquals(NodeState.Live.name(), node.get("$newValue").get("state").asText());
      }
    }
    assertTrue(hasAdd);
    assertNoMasterStateInNodeDetailsDelta(nodeDetailsDelta);
  }

  @Test
  public void testStateTransitionDeltaRollbackUnsafeAfterCheckpoint() {
    Universe universe = defaultUniverse;
    factory.globalRuntimeConf().setValue("yb.task.enable_edit_auto_rollback", "false");
    factory
        .forUniverse(universe)
        .setValue(UniverseConfKeys.enableComprehensivePrechecks.getKey(), "false");
    factory.forUniverse(universe).setValue("yb.checks.node_disk_size.target_usage_percentage", "0");
    UniverseDefinitionTaskParams taskParams = performExpand(universe, false /* move master */);
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
    int markRollbackUnsafePosition =
        UNIVERSE_EXPAND_TASK_SEQUENCE.indexOf(TaskType.MarkRollbackUnsafe);
    assertTrue(markRollbackUnsafePosition >= 0);
    // Abort before the next subtask so MarkRollbackUnsafe has already committed.
    setAbortPosition(markRollbackUnsafePosition + 1);
    try {
      TaskInfo taskInfo = submitTask(taskParams);
      assertEquals(Aborted, taskInfo.getTaskState());
      boolean sawMarkRollbackUnsafe =
          taskInfo.getSubTasks().stream()
              .anyMatch(
                  t ->
                      t.getTaskType() == TaskType.MarkRollbackUnsafe
                          && t.getTaskState() == Success);
      assertTrue(sawMarkRollbackUnsafe);
      universe = Universe.getOrBadRequest(universe.getUniverseUUID());
      assertNotNull(universe.getStateTransitionDetails());
      assertFalse(universe.getStateTransitionDetails().isRollbackSafe());
    } finally {
      clearAbortOrPausePositions();
    }
  }

  // The request carries the unchanged primary too, as the UI and V2 send it.
  private UniverseDefinitionTaskParams prepareReadReplicaFullMove(Universe universe) {
    factory
        .forUniverse(universe)
        .setValue(UniverseConfKeys.enableComprehensivePrechecks.getKey(), "false");
    factory.forUniverse(universe).setValue("yb.checks.node_disk_size.target_usage_percentage", "0");
    factory.globalRuntimeConf().setValue("yb.task.enable_edit_auto_rollback", "false");
    UniverseDefinitionTaskParams taskParams = new UniverseDefinitionTaskParams();
    taskParams.setUniverseUUID(universe.getUniverseUUID());
    taskParams.expectedUniverseVersion = -1;
    taskParams.nodePrefix = universe.getUniverseDetails().nodePrefix;
    taskParams.nodeDetailsSet = universe.getUniverseDetails().nodeDetailsSet;
    taskParams.clusters = universe.getUniverseDetails().clusters;
    taskParams.creatingUser = defaultUser;
    Cluster readReplica = taskParams.getReadOnlyClusters().get(0);
    UniverseDefinitionTaskParams.UserIntent newUserIntent = readReplica.userIntent.clone();
    TestUtils.existingProviderInitializer(newUserIntent).setInstanceType("c10.large");
    readReplica.userIntent = newUserIntent;
    PlacementInfoUtil.updateUniverseDefinition(
        taskParams, defaultCustomer.getId(), readReplica.uuid, EDIT);
    assertTrue(
        taskParams.getNodesInCluster(taskParams.getPrimaryCluster().uuid).stream()
            .allMatch(n -> n.state == NodeState.Live));
    assertTrue(
        taskParams.getNodesInCluster(readReplica.uuid).stream()
            .anyMatch(n -> n.state == NodeState.ToBeAdded));
    updateIPs(taskParams);
    return taskParams;
  }

  @Test
  public void testReadReplicaFullMoveMarksRollbackUnsafeAfterCreatingVms() {
    Universe universe = createUniverseForProviderWithReadReplica("rr-full-move", defaultProvider);
    UniverseDefinitionTaskParams taskParams = prepareReadReplicaFullMove(universe);
    factory
        .forUniverse(universe)
        .setValue(UniverseConfKeys.clusterMembershipCheckEnabled.getKey(), "false");
    TaskInfo taskInfo = submitTask(taskParams);
    assertEquals(taskInfo.getErrorMessage(), Success, taskInfo.getTaskState());
    List<TaskType> subTasks = subTaskTypes(taskInfo);
    assertTrue(
        subTasks.toString(),
        subTasks.lastIndexOf(TaskType.AnsibleCreateServer)
            < subTasks.indexOf(TaskType.MarkRollbackUnsafe));
    assertEquals(
        subTasks.toString(),
        1,
        subTasks.stream().filter(t -> t == TaskType.UpdatePlacementInfo).count());
  }

  @Test
  public void testReadReplicaFullMoveStaysRollbackSafeWhenVmCreateFails() {
    Universe universe = createUniverseForProviderWithReadReplica("rr-full-move", defaultProvider);
    assertReadReplicaFullMoveStaysRollbackSafeWhenVmCreateFails(
        universe, prepareReadReplicaFullMove(universe));
  }

  private void assertReadReplicaFullMoveStaysRollbackSafeWhenVmCreateFails(
      Universe universe, UniverseDefinitionTaskParams taskParams) {
    doAnswer(
            invocation -> {
              ShellResponse response = new ShellResponse();
              if (NodeManager.NodeCommandType.Create.equals(invocation.getArgument(0))) {
                response.code = 100;
                response.message = "Insufficient capacity";
              } else {
                response.message = "";
              }
              return response;
            })
        .when(mockNodeManager)
        .nodeCommand(any(), any());
    TaskInfo taskInfo = submitTask(taskParams);
    assertEquals(Failure, taskInfo.getTaskState());
    assertTrue(
        taskInfo.getSubTasks().stream()
            .noneMatch(
                t ->
                    t.getTaskType() == TaskType.MarkRollbackUnsafe && t.getTaskState() == Success));
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertTrue(universe.getStateTransitionDetails().isRollbackSafe());
  }

  @Test
  public void testReadReplicaFullMoveNextToPrimaryLoadBalancerStaysRollbackSafe() {
    allowManagedLoadBalancer();
    Universe universe =
        withPrimaryManagedLoadBalancer(
            createUniverseForProviderWithReadReplica("rr-full-move-lb", defaultProvider));
    when(cloudAPI.ensureManagedLoadBalancer(any(), any(), any(), any(), any(), any()))
        .thenReturn("lbi-0123.elb.us-west-2.amazonaws.com");
    assertReadReplicaFullMoveStaysRollbackSafeWhenVmCreateFails(
        universe, prepareReadReplicaFullMove(universe));
  }

  @Test
  public void testTurningOffPrimaryLoadBalancerNextToReadReplicaDeletesAfterCheckpoint() {
    allowManagedLoadBalancer();
    Universe universe = createUniverseForProviderWithReadReplica("rr-lb-off", defaultProvider);
    factory
        .forUniverse(universe)
        .setValue(UniverseConfKeys.enableComprehensivePrechecks.getKey(), "false");
    factory.forUniverse(universe).setValue("yb.checks.node_disk_size.target_usage_percentage", "0");
    universe = withPrimaryManagedLoadBalancer(universe);
    // The request carries the unchanged read replica after the primary.
    TaskInfo taskInfo = submitTask(flipManagedLoadBalancer(universe, false));
    assertEquals(taskInfo.getErrorMessage(), Success, taskInfo.getTaskState());
    List<TaskType> subTasks = subTaskTypes(taskInfo);
    // Rollback can't recreate a deleted load balancer.
    assertTrue(
        subTasks.toString(),
        subTasks.indexOf(TaskType.MarkRollbackUnsafe) >= 0
            && subTasks.indexOf(TaskType.MarkRollbackUnsafe)
                < subTasks.indexOf(TaskType.DeleteManagedLoadBalancer));
  }

  // Gives the primary a private managed load balancer, with its state saved.
  private Universe withPrimaryManagedLoadBalancer(Universe universe) {
    UUID primaryUUID = universe.getUniverseDetails().getPrimaryCluster().uuid;
    return Universe.saveDetails(
        universe.getUniverseUUID(),
        u -> {
          UniverseDefinitionTaskParams details = u.getUniverseDetails();
          details.getPrimaryCluster().userIntent.setManagedLoadBalancer(privateLb());
          ManagedLoadBalancerState state = new ManagedLoadBalancerState();
          state.put(
              new ManagedLoadBalancer(
                  primaryUUID,
                  Region.getByCode(defaultProvider, "region-1").getUuid(),
                  ManagedLoadBalancer.Scheme.PRIVATE,
                  ImmutableList.of(),
                  ManagedLoadBalancerUtil.getPrivateName(primaryUUID),
                  "lbi-0123.elb.us-west-2.amazonaws.com"));
          details.setManagedLoadBalancerState(state);
        });
  }

  @Test
  public void testTakeoverNextToReadReplicaMarksBeforeRegisteringNodes() {
    allowManagedLoadBalancer();
    Universe universe = createUniverseForProviderWithReadReplica("rr-takeover", defaultProvider);
    factory
        .forUniverse(universe)
        .setValue(UniverseConfKeys.enableComprehensivePrechecks.getKey(), "false");
    factory.forUniverse(universe).setValue("yb.checks.node_disk_size.target_usage_percentage", "0");
    universe =
        Universe.saveDetails(
            universe.getUniverseUUID(),
            u -> {
              Cluster primary = u.getUniverseDetails().getPrimaryCluster();
              primary.userIntent.enableLB = true;
              primary.placementInfo.azStream().forEach(az -> az.lbName = "byo-lb");
            });
    when(cloudAPI.ensureManagedLoadBalancer(any(), any(), any(), any(), any(), any()))
        .thenReturn("byo-lb.elb");
    // The request carries the unchanged read replica after the primary.
    TaskInfo taskInfo = submitTask(flipManagedLoadBalancer(universe, true));
    assertEquals(taskInfo.getErrorMessage(), Success, taskInfo.getTaskState());
    List<TaskType> subTasks = subTaskTypes(taskInfo);
    // Once the names are cleared, a rollback would treat byo-lb as ours.
    int mark = subTasks.indexOf(TaskType.MarkRollbackUnsafe);
    assertTrue(
        subTasks.toString(),
        mark >= 0
            && mark < subTasks.indexOf(TaskType.ManageLoadBalancerGroup)
            && mark < subTasks.indexOf(TaskType.UpdateUniverseFields));
  }

  @Test
  public void testEditChangingNoClusterMarksAndPushesOnceAfterTheClusters() {
    Universe universe = createUniverseForProviderWithReadReplica("rr-no-change", defaultProvider);
    factory
        .forUniverse(universe)
        .setValue(UniverseConfKeys.enableComprehensivePrechecks.getKey(), "false");
    factory.forUniverse(universe).setValue("yb.checks.node_disk_size.target_usage_percentage", "0");
    // Both clusters, unchanged.
    TaskInfo taskInfo = submitTask(flipManagedLoadBalancer(universe, false));
    assertEquals(taskInfo.getErrorMessage(), Success, taskInfo.getTaskState());
    List<TaskType> subTasks = subTaskTypes(taskInfo);
    assertEquals(
        subTasks.toString(),
        1,
        subTasks.stream().filter(t -> t == TaskType.MarkRollbackUnsafe).count());
    assertEquals(
        subTasks.toString(),
        1,
        subTasks.stream().filter(t -> t == TaskType.UpdatePlacementInfo).count());
    int mark = subTasks.indexOf(TaskType.MarkRollbackUnsafe);
    assertTrue(
        subTasks.toString(),
        subTasks.lastIndexOf(TaskType.UpdateUniverseIntent) < mark
            && mark < subTasks.indexOf(TaskType.UpdatePlacementInfo));
  }

  @Test
  public void testIsPushedPlacementSameSeesEachPushedField() {
    Universe universe = createUniverseForProviderWithReadReplica("rr-pushed", defaultProvider);
    Cluster primary = universe.getUniverseDetails().getPrimaryCluster();
    Cluster readReplica = universe.getUniverseDetails().getReadOnlyClusters().get(0);
    UUID unusedAz = readReplica.placementInfo.azStream().findFirst().get().uuid;
    Map<String, Consumer<Cluster>> pushedChanges = new LinkedHashMap<>();
    pushedChanges.put("zone", c -> firstAz(c).uuid = unusedAz);
    pushedChanges.put("min replicas", c -> firstAz(c).replicationFactor += 1);
    pushedChanges.put("replication factor", c -> c.userIntent.replicationFactor += 2);
    pushedChanges.put("leader rank", c -> firstAz(c).leaderPreference += 1);
    pushedChanges.put("affinitized zone", c -> firstAz(c).isAffinitized ^= true);
    assertTrue(EditUniverseTaskBase.isPushedPlacementSame(primary, copyOf(primary)));
    pushedChanges.forEach(
        (field, change) -> {
          Cluster changed = copyOf(primary);
          change.accept(changed);
          assertFalse(field, EditUniverseTaskBase.isPushedPlacementSame(primary, changed));
        });
    // The node count isn't pushed.
    Cluster moreNodes = copyOf(primary);
    firstAz(moreNodes).numNodesInAZ += 1;
    assertTrue(EditUniverseTaskBase.isPushedPlacementSame(primary, moreNodes));
    // Leader zones are pushed only for the primary.
    Cluster affinitizedReadReplica = copyOf(readReplica);
    firstAz(affinitizedReadReplica).isAffinitized ^= true;
    assertTrue(EditUniverseTaskBase.isPushedPlacementSame(readReplica, affinitizedReadReplica));
  }

  private static Cluster copyOf(Cluster cluster) {
    return Json.fromJson(Json.toJson(cluster), Cluster.class);
  }

  private static PlacementInfo.PlacementAZ firstAz(Cluster cluster) {
    return cluster.placementInfo.azStream().findFirst().get();
  }

  @Test
  public void testStateTransitionDeltaCapturedOnFailedShrink() {
    doAnswer(
            invocation -> {
              if (NodeManager.NodeCommandType.List.equals(invocation.getArgument(0))) {
                ShellResponse listResponse = new ShellResponse();
                listResponse.message = "";
                return listResponse;
              }
              ShellResponse shellResponse = new ShellResponse();
              shellResponse.code = 100;
              shellResponse.message = "Nope";
              return shellResponse;
            })
        .when(mockNodeManager)
        .nodeCommand(any(), any());
    Universe universe = defaultUniverse;
    factory.globalRuntimeConf().setValue("yb.task.enable_edit_auto_rollback", "false");
    factory
        .forUniverse(universe)
        .setValue(UniverseConfKeys.enableComprehensivePrechecks.getKey(), "false");
    factory.forUniverse(universe).setValue("yb.checks.node_disk_size.target_usage_percentage", "0");
    UniverseDefinitionTaskParams taskParams = performShrink(universe);
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
    TaskInfo taskInfo = submitTask(taskParams);
    assertEquals(Failure, taskInfo.getTaskState());
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertNotNull(universe.getStateTransitionDetails());
    JsonNode nodeDetailsDelta =
        universe.getStateTransitionDetails().getDelta().get("nodeDetailsSet");
    assertNotNull(nodeDetailsDelta);
    boolean hasDelete = false;
    for (JsonNode node : nodeDetailsDelta) {
      if (node.has("$deltaType") && "DELETE".equals(node.get("$deltaType").asText())) {
        hasDelete = true;
        break;
      }
    }
    assertTrue(hasDelete);
    assertNoMasterStateInNodeDetailsDelta(nodeDetailsDelta);
  }

  @Test
  public void testStateTransitionDeltaNotCapturedOnPrecheckFailure() {
    UniverseDefinitionTaskParams taskParams = getTaskParamsForDiskSizeValidation(onPremUniverse);
    mockMetrics(
        taskParams,
        taskParams.nodeDetailsSet,
        n -> n.state != NodeState.ToBeAdded,
        90.0 /* Used */,
        59.0 /* Free */);
    TaskInfo taskInfo = submitTask(taskParams);
    assertEquals(Failure, taskInfo.getTaskState());
    Universe universe = Universe.getOrBadRequest(taskParams.getUniverseUUID());
    assertNull(universe.getStateTransitionDetails());
  }

  @Test
  public void testExpandRollback() {
    doAnswer(
            invocation -> {
              if (NodeManager.NodeCommandType.List.equals(invocation.getArgument(0))) {
                ShellResponse listResponse = new ShellResponse();
                listResponse.message = "";
                return listResponse;
              }
              ShellResponse shellResponse = new ShellResponse();
              shellResponse.code = 100;
              shellResponse.message = "Nope";
              return shellResponse;
            })
        .when(mockNodeManager)
        .nodeCommand(any(), any());
    Universe universe = defaultUniverse;
    int nodes = universe.getUniverseDetails().nodeDetailsSet.size();
    factory.globalRuntimeConf().setValue("yb.task.enable_edit_auto_rollback", "true");
    factory.forUniverse(universe).setValue("yb.checks.node_disk_size.target_usage_percentage", "0");
    UniverseDefinitionTaskParams taskParams = performExpand(universe, false /* move master */);
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
    TaskInfo taskInfo = submitTask(taskParams);
    assertEquals(Failure, taskInfo.getTaskState());
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertEquals(nodes, universe.getUniverseDetails().nodeDetailsSet.size());
    assertTrue(universe.getUniverseDetails().autoRollbackPerformed);
    assertNotNull(universe.getUniverseDetails().updatingTaskUUID);
    assertNull(universe.getUniverseDetails().placementModificationTaskUuid);
    assertNull(universe.getStateTransitionDetails());
  }

  @Test
  public void testFullMoveRollback() {
    doAnswer(
            invocation -> {
              if (NodeManager.NodeCommandType.List.equals(invocation.getArgument(0))) {
                ShellResponse listResponse = new ShellResponse();
                listResponse.message = "";
                return listResponse;
              }
              ShellResponse shellResponse = new ShellResponse();
              shellResponse.code = 100;
              shellResponse.message = "Nope";
              return shellResponse;
            })
        .when(mockNodeManager)
        .nodeCommand(any(), any());
    Universe universe = defaultUniverse;
    int nodes = universe.getUniverseDetails().nodeDetailsSet.size();
    factory.globalRuntimeConf().setValue("yb.task.enable_edit_auto_rollback", "true");
    factory.forUniverse(universe).setValue("yb.checks.node_disk_size.target_usage_percentage", "0");
    UniverseDefinitionTaskParams taskParams = performFullMove(universe);
    assertEquals(nodes * 2, taskParams.nodeDetailsSet.size());
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
    TaskInfo taskInfo = submitTask(taskParams);
    assertEquals(Failure, taskInfo.getTaskState());
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertEquals(nodes, universe.getUniverseDetails().nodeDetailsSet.size());
    assertTrue(universe.getUniverseDetails().autoRollbackPerformed);
    assertNotNull(universe.getUniverseDetails().updatingTaskUUID);
    assertNull(universe.getUniverseDetails().placementModificationTaskUuid);
  }

  @Test
  public void testManualRollbackNotOfferedAfterAutoRollback() {
    // PLAT-22827: auto-rollback already restored the universe, so there is nothing to roll back.
    doAnswer(
            invocation -> {
              if (NodeManager.NodeCommandType.List.equals(invocation.getArgument(0))) {
                ShellResponse listResponse = new ShellResponse();
                listResponse.message = "";
                return listResponse;
              }
              ShellResponse shellResponse = new ShellResponse();
              shellResponse.code = 100;
              shellResponse.message = "Nope";
              return shellResponse;
            })
        .when(mockNodeManager)
        .nodeCommand(any(), any());
    Universe universe = defaultUniverse;
    factory.globalRuntimeConf().setValue("yb.task.enable_edit_auto_rollback", "true");
    // Manual rollback must be enabled, or the button is hidden for an unrelated reason.
    factory.globalRuntimeConf().setValue("yb.task.allow_edit_universe_rollback", "true");
    factory.forUniverse(universe).setValue("yb.checks.node_disk_size.target_usage_percentage", "0");
    UniverseDefinitionTaskParams taskParams = performFullMove(universe);
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
    TaskInfo taskInfo = submitTask(taskParams);
    assertEquals(Failure, taskInfo.getTaskState());
    CustomerTask editCustomerTask =
        CustomerTask.create(
            defaultCustomer,
            universe.getUniverseUUID(),
            taskInfo.getUuid(),
            CustomerTask.TargetType.Universe,
            CustomerTask.TaskType.Edit,
            universe.getName());
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    // The edit keeps updatingTaskUUID (so it stays retryable) but no longer holds the placement
    // lock or a checkpoint.
    assertTrue(universe.getUniverseDetails().autoRollbackPerformed);
    assertEquals(taskInfo.getUuid(), universe.getUniverseDetails().updatingTaskUUID);
    assertNull(universe.getUniverseDetails().placementModificationTaskUuid);
    assertNull(universe.getStateTransitionDetails());
    assertFalse(commissioner.canTaskRollbackDetailed(taskInfo));
    assertFalse(listingCanRollback(editCustomerTask, taskInfo, universe));
  }

  @Test
  public void testRollbackOfferedOnRetryAfterAutoRollback() {
    // PLAT-23111: the first attempt auto-rolls back before any VM exists, which clears the
    // checkpoint. The retry re-runs the edit, creates VMs and fails in the rollback-safe window.
    AtomicBoolean retrying = new AtomicBoolean(false);
    doAnswer(
            invocation -> {
              NodeManager.NodeCommandType type = invocation.getArgument(0);
              ShellResponse response = new ShellResponse();
              response.message = "";
              // First attempt: everything but List fails, so it fails before any VM exists.
              // Retry: VMs get created and it fails at configure, before MarkRollbackUnsafe.
              boolean fail =
                  retrying.get()
                      ? NodeManager.NodeCommandType.Configure.equals(type)
                      : !NodeManager.NodeCommandType.List.equals(type);
              if (fail) {
                response.code = 100;
                response.message = "Nope";
              }
              return response;
            })
        .when(mockNodeManager)
        .nodeCommand(any(), any());
    Universe universe = defaultUniverse;
    factory.globalRuntimeConf().setValue("yb.task.enable_edit_auto_rollback", "true");
    factory.globalRuntimeConf().setValue("yb.task.allow_edit_universe_rollback", "true");
    factory.forUniverse(universe).setValue("yb.checks.node_disk_size.target_usage_percentage", "0");
    UniverseDefinitionTaskParams taskParams = performFullMove(universe);
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
    TaskInfo taskInfo = submitTask(taskParams);
    assertEquals(Failure, taskInfo.getTaskState());
    CustomerTask.create(
        defaultCustomer,
        universe.getUniverseUUID(),
        taskInfo.getUuid(),
        CustomerTask.TargetType.Universe,
        CustomerTask.TaskType.Edit,
        universe.getName());
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertTrue(universe.getUniverseDetails().autoRollbackPerformed);
    assertNull(universe.getStateTransitionDetails());

    retrying.set(true);
    CustomerTask retryCustomerTask =
        customerTaskManager.retryCustomerTask(defaultCustomer.getUuid(), taskInfo.getUuid());
    TaskInfo retryTaskInfo;
    try {
      retryTaskInfo = waitForTask(retryCustomerTask.getTaskUUID());
    } catch (InterruptedException e) {
      throw new RuntimeException(e);
    }
    assertEquals(Failure, retryTaskInfo.getTaskState());
    assertTrue(
        "retry should fail after creating VMs: "
            + retryTaskInfo.getSubTasks().stream()
                .filter(t -> t.getTaskState() != Success)
                .map(t -> t.getTaskType() + "=" + t.getTaskState())
                .collect(Collectors.toList())
            + " error: "
            + retryTaskInfo.getErrorMessage(),
        retryTaskInfo.getSubTasks().stream()
            .anyMatch(
                t ->
                    t.getTaskType() == TaskType.AnsibleCreateServer
                        && t.getTaskState() == Success));
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    // The retry created VMs, so it did not auto-roll back, and it holds the placement lock.
    assertFalse(universe.getUniverseDetails().autoRollbackPerformed);
    assertEquals(
        retryTaskInfo.getUuid(), universe.getUniverseDetails().placementModificationTaskUuid);
    // Listing offers Rollback; submit must agree and accept it.
    assertTrue(listingCanRollback(retryCustomerTask, retryTaskInfo, universe));
    assertNotNull(
        "retry after auto-rollback must capture a checkpoint",
        universe.getStateTransitionDetails());
    assertTrue(commissioner.canTaskRollbackDetailed(retryTaskInfo));
  }

  @Test
  public void testRetryKeepsFirstCheckpointWithoutAutoRollback() {
    // Without an auto-rollback the retry continues from where the first attempt stopped, so it
    // must keep the first attempt's checkpoint rather than capture the half-edited universe.
    doAnswer(
            invocation -> {
              ShellResponse response = new ShellResponse();
              response.message = "";
              if (NodeManager.NodeCommandType.Configure.equals(invocation.getArgument(0))) {
                response.code = 100;
                response.message = "Nope";
              }
              return response;
            })
        .when(mockNodeManager)
        .nodeCommand(any(), any());
    Universe universe = defaultUniverse;
    factory.globalRuntimeConf().setValue("yb.task.enable_edit_auto_rollback", "false");
    factory.globalRuntimeConf().setValue("yb.task.allow_edit_universe_rollback", "true");
    factory.forUniverse(universe).setValue("yb.checks.node_disk_size.target_usage_percentage", "0");
    UniverseDefinitionTaskParams taskParams = performFullMove(universe);
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
    TaskInfo taskInfo = submitTask(taskParams);
    assertEquals(Failure, taskInfo.getTaskState());
    CustomerTask.create(
        defaultCustomer,
        universe.getUniverseUUID(),
        taskInfo.getUuid(),
        CustomerTask.TargetType.Universe,
        CustomerTask.TaskType.Edit,
        universe.getName());
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertFalse(universe.getUniverseDetails().autoRollbackPerformed);
    assertNotNull(universe.getStateTransitionDetails());
    JsonNode firstCheckpoint = Json.toJson(universe.getStateTransitionDetails());

    CustomerTask retryCustomerTask =
        customerTaskManager.retryCustomerTask(defaultCustomer.getUuid(), taskInfo.getUuid());
    TaskInfo retryTaskInfo;
    try {
      retryTaskInfo = waitForTask(retryCustomerTask.getTaskUUID());
    } catch (InterruptedException e) {
      throw new RuntimeException(e);
    }
    assertEquals(Failure, retryTaskInfo.getTaskState());
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertEquals(
        retryTaskInfo.getUuid(), universe.getUniverseDetails().placementModificationTaskUuid);
    assertEquals(firstCheckpoint, Json.toJson(universe.getStateTransitionDetails()));
    assertTrue(commissioner.canTaskRollbackDetailed(retryTaskInfo));
  }

  @Test
  public void testFullMoveNoRollback() {
    ShellResponse badShellResponse = new ShellResponse();
    badShellResponse.code = 100;
    badShellResponse.message = "No way!";
    ShellResponse okShellResponse = new ShellResponse();
    okShellResponse.message = "";
    doAnswer(
            invocation -> {
              if (NodeManager.NodeCommandType.Create.equals(invocation.getArgument(0))) {
                AnsibleCreateServer.Params params = invocation.getArgument(1);
                if (params.nodeName.contains("n2")) {
                  return badShellResponse;
                }
              }
              return okShellResponse;
            })
        .when(mockNodeManager)
        .nodeCommand(any(), any());
    Universe universe = defaultUniverse;
    int nodes = universe.getUniverseDetails().nodeDetailsSet.size();
    factory.globalRuntimeConf().setValue("yb.task.enable_edit_auto_rollback", "true");
    factory.forUniverse(universe).setValue("yb.checks.node_disk_size.target_usage_percentage", "0");
    UniverseDefinitionTaskParams taskParams = performFullMove(universe);
    assertEquals(nodes * 2, taskParams.nodeDetailsSet.size());
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
    TaskInfo taskInfo = submitTask(taskParams);
    assertEquals(Failure, taskInfo.getTaskState());
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertNotEquals(nodes, universe.getUniverseDetails().nodeDetailsSet.size());
    assertFalse(universe.getUniverseDetails().autoRollbackPerformed);
    assertNotNull(universe.getUniverseDetails().updatingTaskUUID);
    assertNotNull(universe.getUniverseDetails().placementModificationTaskUuid);
  }

  // Moves all nodes of the primary cluster to the zone, which is in another region.
  private UniverseDefinitionTaskParams moveToZone(Universe universe, AvailabilityZone zone) {
    UniverseDefinitionTaskParams taskParams = new UniverseDefinitionTaskParams();
    taskParams.setUniverseUUID(universe.getUniverseUUID());
    taskParams.expectedUniverseVersion = -1;
    taskParams.nodePrefix = universe.getUniverseDetails().nodePrefix;
    taskParams.nodeDetailsSet = universe.getUniverseDetails().nodeDetailsSet;
    taskParams.clusters = universe.getUniverseDetails().clusters;
    taskParams.creatingUser = defaultUser;
    Cluster primaryCluster = taskParams.getPrimaryCluster();
    UniverseDefinitionTaskParams.UserIntent newUserIntent = primaryCluster.userIntent.clone();
    newUserIntent.regionList = ImmutableList.of(zone.getRegion().getUuid());
    primaryCluster.userIntent = newUserIntent;
    PlacementInfo placementInfo = new PlacementInfo();
    PlacementInfoUtil.addPlacementZone(
        zone.getUuid(), placementInfo, newUserIntent.replicationFactor, newUserIntent.numNodes);
    primaryCluster.placementInfo = placementInfo;
    taskParams.userAZSelected = true;
    PlacementInfoUtil.updateUniverseDefinition(
        taskParams, defaultCustomer.getId(), primaryCluster.uuid, EDIT);
    List<String> newIps = new ArrayList<>();
    int iter = 1;
    for (NodeDetails node : taskParams.nodeDetailsSet) {
      node.cloudInfo.private_ip = "10.9.22." + iter++;
      if (node.state == NodeState.ToBeAdded) {
        newIps.add(node.cloudInfo.private_ip);
      }
    }
    UniverseModifyBaseTest.mockMasterAndPeerRoles(mockClient, newIps);
    return taskParams;
  }

  @Test
  public void testEditMovingToNewRegionCreatesItsLoadBalancerAndDeletesTheOldOne() {
    UUID clusterUUID = defaultUniverse.getUniverseDetails().getPrimaryCluster().uuid;
    String lbName = ManagedLoadBalancerUtil.getPrivateName(clusterUUID);
    UUID oldRegionUUID = Region.getByCode(defaultProvider, "region-1").getUuid();
    Region newRegion = Region.create(defaultProvider, "region-2", "Region 2", "yb-image-1");
    AvailabilityZone newZone =
        AvailabilityZone.createOrThrow(newRegion, "az-3", "AZ 3", "subnet-3");
    Universe universe =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> {
              UniverseDefinitionTaskParams details = u.getUniverseDetails();
              UniverseDefinitionTaskParams.UserIntent.ManagedLoadBalancerConfig lbConfig =
                  new UniverseDefinitionTaskParams.UserIntent.ManagedLoadBalancerConfig();
              lbConfig.setEnablePrivate(true);
              details.getPrimaryCluster().userIntent.setManagedLoadBalancer(lbConfig);
              ManagedLoadBalancerState state = new ManagedLoadBalancerState();
              state.put(
                  new ManagedLoadBalancer(
                      clusterUUID,
                      oldRegionUUID,
                      ManagedLoadBalancer.Scheme.PRIVATE,
                      ImmutableList.of(),
                      lbName,
                      "old.elb"));
              details.setManagedLoadBalancerState(state);
            });
    when(cloudAPI.ensureManagedLoadBalancer(any(), eq("region-2"), any(), any(), any(), any()))
        .thenReturn("new.elb");
    factory.forUniverse(universe).setValue("yb.checks.node_disk_size.target_usage_percentage", "0");
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
    setDumpEntitiesMock(universe, "", false);
    UniverseDefinitionTaskParams taskParams = moveToZone(universe, newZone);

    TaskInfo taskInfo = submitTask(taskParams);

    assertEquals(
        taskInfo.getSubTasks().stream()
            .filter(t -> t.getTaskState() == Failure)
            .map(t -> t.getTaskType() + ": " + t.getErrorMessage())
            .collect(Collectors.toList())
            .toString(),
        Success,
        taskInfo.getTaskState());
    List<TaskType> subTasks =
        taskInfo.getSubTasks().stream()
            .sorted(Comparator.comparing(TaskInfo::getPosition))
            .map(TaskInfo::getTaskType)
            .collect(Collectors.toList());
    int ensure = subTasks.indexOf(TaskType.EnsureManagedLoadBalancer);
    assertTrue(
        subTasks.toString(),
        0 <= ensure && ensure < subTasks.indexOf(TaskType.AnsibleCreateServer));
    assertTrue(
        subTasks.toString(),
        subTasks.lastIndexOf(TaskType.AnsibleDestroyServer)
            < subTasks.indexOf(TaskType.DeleteManagedLoadBalancer));
    verify(cloudAPI).deleteManagedLoadBalancer(any(), eq("region-1"), eq(lbName));
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    PlacementRegion region =
        universe
            .getUniverseDetails()
            .getPrimaryCluster()
            .placementInfo
            .cloudList
            .get(0)
            .regionList
            .get(0);
    assertEquals(newRegion.getUuid(), region.uuid);
    List<ManagedLoadBalancer> lbs =
        universe.getUniverseDetails().getManagedLoadBalancerState().getLoadBalancers();
    assertEquals(
        ImmutableSet.of(newRegion.getUuid()),
        lbs.stream().map(ManagedLoadBalancer::getRegionUuid).collect(Collectors.toSet()));
    // Later subtasks that write the universe details must keep the state.
    assertEquals("new.elb", lbs.get(0).getAddress());
    assertEquals(ImmutableList.of(newZone.getUuid()), lbs.get(0).getAzUuids());
  }

  @Test
  public void testEditChangingPortsReconcilesManagedLoadBalancerWithNewPorts() {
    Universe universe =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> {
              UniverseDefinitionTaskParams.UserIntent.ManagedLoadBalancerConfig lbConfig =
                  new UniverseDefinitionTaskParams.UserIntent.ManagedLoadBalancerConfig();
              lbConfig.setEnablePrivate(true);
              u.getUniverseDetails()
                  .getPrimaryCluster()
                  .userIntent
                  .setManagedLoadBalancer(lbConfig);
            });
    factory.forUniverse(universe).setValue("yb.checks.node_disk_size.target_usage_percentage", "0");
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
    UniverseDefinitionTaskParams taskParams = performExpand(universe, false /* move master */);
    taskParams.expectedUniverseVersion = -1;
    taskParams.communicationPorts.ysqlServerRpcPort = 5434;

    TaskInfo taskInfo = submitTask(taskParams);

    assertEquals(Success, taskInfo.getTaskState());
    List<TaskType> subTasks =
        taskInfo.getSubTasks().stream()
            .sorted(Comparator.comparing(TaskInfo::getPosition))
            .map(TaskInfo::getTaskType)
            .collect(Collectors.toList());
    assertTrue(
        subTasks.toString(),
        subTasks.indexOf(TaskType.UpdateUniverseCommunicationPorts)
            < subTasks.lastIndexOf(TaskType.EnsureManagedLoadBalancer));
    // Before the VMs with the stored ports, and again after the edit stores the new ones.
    verify(cloudAPI)
        .ensureManagedLoadBalancer(
            any(), eq("region-1"), any(), any(), eq(List.of(5433, 9042)), any());
    verify(cloudAPI)
        .ensureManagedLoadBalancer(
            any(), eq("region-1"), any(), any(), eq(List.of(5434, 9042)), any());
  }

  private void allowManagedLoadBalancer() {
    factory
        .forUniverse(defaultUniverse)
        .setValue("yb.checks.node_disk_size.target_usage_percentage", "0");
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
    factory
        .forProvider(defaultProvider)
        .setValue("yb.universe.managed_load_balancer_enabled", "true");
    when(cloudAPI.supportsManagedLoadBalancer()).thenReturn(true);
  }

  private Universe givenUserLoadBalancer() {
    allowManagedLoadBalancer();
    return Universe.saveDetails(
        defaultUniverse.getUniverseUUID(),
        u -> {
          Cluster primary = u.getUniverseDetails().getPrimaryCluster();
          primary.userIntent.enableLB = true;
          primary.placementInfo.azStream().forEach(az -> az.lbName = "byo-lb");
        });
  }

  private static UniverseDefinitionTaskParams.UserIntent.ManagedLoadBalancerConfig privateLb() {
    UniverseDefinitionTaskParams.UserIntent.ManagedLoadBalancerConfig config =
        new UniverseDefinitionTaskParams.UserIntent.ManagedLoadBalancerConfig();
    config.setEnablePrivate(true);
    return config;
  }

  private static UniverseDefinitionTaskParams flipManagedLoadBalancer(
      Universe universe, boolean enablePrivate) {
    UniverseDefinitionTaskParams taskParams = universe.getUniverseDetails();
    taskParams.setUniverseUUID(universe.getUniverseUUID());
    taskParams.expectedUniverseVersion = -1;
    taskParams
        .getPrimaryCluster()
        .userIntent
        .setManagedLoadBalancer(enablePrivate ? privateLb() : null);
    return taskParams;
  }

  private TaskInfo retry(TaskInfo failed) throws InterruptedException {
    Universe universe =
        Universe.getOrBadRequest(
            Json.fromJson(failed.getTaskParams(), UniverseDefinitionTaskParams.class)
                .getUniverseUUID());
    // A retried task already has one.
    if (CustomerTask.maybeGet(failed.getUuid()).isEmpty()) {
      CustomerTask.create(
          defaultCustomer,
          universe.getUniverseUUID(),
          failed.getUuid(),
          CustomerTask.TargetType.Universe,
          CustomerTask.TaskType.Edit,
          universe.getName());
    }
    return waitForTask(
        customerTaskManager
            .retryCustomerTask(defaultCustomer.getUuid(), failed.getUuid())
            .getTaskUUID());
  }

  private static List<TaskType> subTaskTypes(TaskInfo taskInfo) {
    return taskInfo.getSubTasks().stream()
        .sorted(Comparator.comparing(TaskInfo::getPosition))
        .map(TaskInfo::getTaskType)
        .collect(Collectors.toList());
  }

  @Test
  public void testEditTurningOnManagedLoadBalancerTakesOverTheZonesLoadBalancer()
      throws InterruptedException {
    Universe universe = givenUserLoadBalancer();
    UniverseDefinitionTaskParams taskParams = flipManagedLoadBalancer(universe, true);
    // The flip alone must count as an edit.
    assertTrue(
        UniverseCRUDHandler.getUpdateOptions(
                taskParams,
                EDIT,
                taskParams.getPrimaryCluster(),
                Universe.getOrBadRequest(universe.getUniverseUUID()))
            .getUpdateOptions()
            .contains(UniverseDefinitionTaskParams.UpdateOptions.UPDATE));
    when(cloudAPI.ensureManagedLoadBalancer(any(), any(), any(), any(), any(), any()))
        .thenThrow(new RuntimeException("quota exceeded"))
        .thenReturn("byo-lb.elb");

    TaskInfo failed = submitTask(taskParams);
    assertEquals(Failure, failed.getTaskState());
    TaskInfo retried = retry(failed);

    assertEquals(Success, retried.getTaskState());
    List<TaskType> subTasks = subTaskTypes(retried);
    // A failure after the registration or the lbName clear can only be retried, never rolled back.
    assertTrue(
        subTasks.toString(),
        subTasks.indexOf(TaskType.EnsureManagedLoadBalancer)
                < subTasks.indexOf(TaskType.MarkRollbackUnsafe)
            && subTasks.indexOf(TaskType.MarkRollbackUnsafe)
                < subTasks.indexOf(TaskType.ManageLoadBalancerGroup)
            && subTasks.indexOf(TaskType.ManageLoadBalancerGroup)
                < subTasks.indexOf(TaskType.UpdateUniverseIntent)
            && subTasks.indexOf(TaskType.UpdateUniverseIntent)
                < subTasks.indexOf(TaskType.UpdateUniverseFields));
    verify(cloudAPI, Mockito.times(2))
        .ensureManagedLoadBalancer(any(), eq("region-1"), eq("byo-lb"), any(), any(), any());
    verify(cloudAPI)
        .manageNodeGroup(
            any(),
            eq("region-1"),
            eq("byo-lb"),
            ArgumentMatchers.argThat(
                azNodes -> azNodes.values().stream().mapToInt(Set::size).sum() == 3),
            any(),
            any());
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    Cluster primary = universe.getUniverseDetails().getPrimaryCluster();
    assertTrue(primary.userIntent.getManagedLoadBalancer().isEnablePrivate());
    assertFalse(primary.userIntent.enableLB);
    primary.placementInfo.azStream().forEach(az -> assertNull(az.lbName));
    List<ManagedLoadBalancer> lbs =
        universe.getUniverseDetails().getManagedLoadBalancerState().getLoadBalancers();
    assertEquals(1, lbs.size());
    assertEquals("byo-lb", lbs.get(0).getName());
    assertEquals("byo-lb.elb", lbs.get(0).getAddress());
  }

  private static List<TaskType> failedSubTaskTypes(TaskInfo taskInfo) {
    return taskInfo.getSubTasks().stream()
        .filter(t -> t.getTaskState() == Failure)
        .map(TaskInfo::getTaskType)
        .collect(Collectors.toList());
  }

  private static long countRunSubTasks(TaskInfo taskInfo, TaskType type) {
    return taskInfo.getSubTasks().stream()
        .filter(t -> t.getTaskType() == type)
        .filter(t -> t.getTaskState() == Success || t.getTaskState() == Failure)
        .count();
  }

  private static ObjectNode proxyFlags(String bindIp) {
    ObjectNode varz = Json.newObject();
    ArrayNode flags = varz.putArray("flags");
    flags
        .addObject()
        .put("name", GFlagsUtil.PSQL_PROXY_BIND_ADDRESS)
        .put("value", bindIp + ":5433");
    flags
        .addObject()
        .put("name", GFlagsUtil.CSQL_PROXY_BIND_ADDRESS)
        .put("value", bindIp + ":9042");
    return varz;
  }

  @Test
  public void testGcpTurnOnRestartsTserversAfterEnsureAndRetriesFinishTheRebind() throws Exception {
    createAccessKeyForProvider("default-key", gcpProvider);
    setCheckNodesAreSafeToTakeDown(mockClient);
    Universe universe = createUniverseForProvider("GCP Universe", gcpProvider);
    factory
        .forUniverse(universe)
        .setValue(UniverseConfKeys.enableComprehensivePrechecks.getKey(), "false");
    factory.forUniverse(universe).setValue("yb.checks.node_disk_size.target_usage_percentage", "0");
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
    factory.globalRuntimeConf().setValue("yb.task.allow_edit_universe_rollback", "true");
    factory.forProvider(gcpProvider).setValue("yb.universe.managed_load_balancer_enabled", "true");
    when(cloudAPI.supportsManagedLoadBalancer()).thenReturn(true);
    when(mockClient.getLeaderBlacklistCompletion())
        .thenReturn(new GetLoadMovePercentResponse(0, "", 100.0, 0, 0, null));
    when(mockClient.isServerReady(any(HostAndPort.class), anyBoolean()))
        .thenReturn(new IsServerReadyResponse(0, "", null, 0, 0));
    when(cloudAPI.ensureManagedLoadBalancer(any(), any(), any(), any(), any(), any()))
        .thenThrow(new PlatformServiceException(BAD_REQUEST, "permission denied"))
        .thenReturn("10.150.0.5");
    // The first restarted tserver comes back on 0.0.0.0, but too late for its restart to finish.
    AtomicReference<String> stuckIp = new AtomicReference<>();
    when(mockClient.waitForServer(any(), anyLong()))
        .thenAnswer(
            invocation ->
                !stuckIp.compareAndSet(null, ((HostAndPort) invocation.getArgument(0)).getHost()));
    // The other proxies listen on the private IP, so a GCP load balancer can't reach them.
    when(mockNodeUIApiHelper.getRequest(endsWith("/api/v1/varz")))
        .thenAnswer(
            invocation ->
                proxyFlags(
                    stuckIp.get() != null
                            && ((String) invocation.getArgument(0)).contains(stuckIp.get() + ":")
                        ? "0.0.0.0"
                        : "10.0.0.1"));

    TaskInfo ensureFailed = submitTask(flipManagedLoadBalancer(universe, true));
    assertEquals(List.of(TaskType.EnsureManagedLoadBalancer), failedSubTaskTypes(ensureFailed));
    // The cloud refused before any tserver restarted, so the edit can still be rolled back.
    assertEquals(0, countRunSubTasks(ensureFailed, TaskType.AnsibleClusterServerCtl));
    assertTrue(commissioner.canTaskRollbackDetailed(ensureFailed));
    TaskInfo rebindFailed = retry(ensureFailed);
    assertEquals(List.of(TaskType.WaitForServer), failedSubTaskTypes(rebindFailed));
    // A rollback can't undo a restart.
    assertFalse(commissioner.canTaskRollbackDetailed(rebindFailed));
    TaskInfo succeeded = retry(rebindFailed);

    assertEquals(List.of(), failedSubTaskTypes(succeeded));
    assertEquals(Success, succeeded.getTaskState());
    // The load balancer exists by now; the retry still restarts the other two tservers...
    assertEquals(2, countRunSubTasks(succeeded, TaskType.AnsibleConfigureServers));
    // ...and takes the stuck one, which it skips, off the leader blacklist.
    assertTrue(
        succeeded.getSubTasks().stream()
            .filter(t -> t.getTaskType() == TaskType.ModifyBlackList)
            .map(t -> Json.fromJson(t.getTaskParams(), ModifyBlackList.Params.class))
            .filter(p -> p.isLeaderBlacklist && p.removeNodes != null)
            .flatMap(p -> p.removeNodes.stream())
            .anyMatch(n -> n.cloudInfo.private_ip.equals(stuckIp.get())));
  }

  private Universe givenSelfSignedClientTls(Universe universe) throws Exception {
    CertificateInfo ca =
        ModelFactory.createCertificateInfo(
            defaultCustomer.getUuid(),
            createTempFile("edit_universe_test", "ca.crt", "test content"),
            CertConfigType.SelfSigned);
    when(mockClient.getLeaderBlacklistCompletion())
        .thenReturn(new GetLoadMovePercentResponse(0, "", 100.0, 0, 0, null));
    when(mockClient.isServerReady(any(HostAndPort.class), anyBoolean()))
        .thenReturn(new IsServerReadyResponse(0, "", null, 0, 0));
    // The agent's IP tells serverCommandsRun the node.
    when(mockNodeAgentClient.getAndUpgradeOrThrow(any()))
        .thenAnswer(
            invocation -> {
              NodeAgent agent = new NodeAgent();
              agent.setIp(invocation.getArgument(0));
              return agent;
            });
    setCheckNodesAreSafeToTakeDown(mockClient);
    return Universe.saveDetails(
        universe.getUniverseUUID(),
        u -> {
          UniverseDefinitionTaskParams details = u.getUniverseDetails();
          details.rootCA = ca.getUuid();
          details.rootAndClientRootCASame = true;
          details.getPrimaryCluster().userIntent.enableNodeToNodeEncrypt = true;
          details.getPrimaryCluster().userIntent.enableClientToNodeEncrypt = true;
          recordCertNames(details);
        });
  }

  // As NodeManager records them when it signs the certs.
  private static void recordCertNames(UniverseDefinitionTaskParams details) {
    ManagedLoadBalancerState state = details.getManagedLoadBalancerState();
    if (state == null) {
      return;
    }
    details.nodeDetailsSet.stream()
        .filter(n -> n.isTserver)
        .forEach(
            n ->
                state
                    .getCertNames()
                    .put(
                        n.nodeName,
                        ManagedLoadBalancerUtil.getCertNames(details, n).keySet().stream()
                            .map(name -> name.toLowerCase(Locale.ROOT))
                            .collect(Collectors.toSet())));
  }

  @Test
  public void testTurningOffKeepsTheCertsAndRestartsNoTserver() throws Exception {
    givenManagedLoadBalancer(List.of("db.example.com"));
    Universe universe = givenSelfSignedClientTls(defaultUniverse);

    TaskInfo taskInfo = submitTask(flipManagedLoadBalancer(universe, false));

    assertEquals(Success, taskInfo.getTaskState());
    assertEquals(Set.of(), certCopiesRun());
    assertEquals(Map.of(), serverCommandsRun());
  }

  @Test
  public void testCertRestartTakesEachTserverOffTheLeaderBlacklistWithoutTheFollowerLagCheck()
      throws Exception {
    givenManagedLoadBalancer(List.of("db.example.com"));
    Universe universe = givenSelfSignedClientTls(defaultUniverse);
    factory.forUniverse(universe).setValue("yb.checks.follower_lag.enabled", "false");
    when(cloudAPI.ensureManagedLoadBalancer(any(), any(), any(), any(), any(), any()))
        .thenReturn("lbi-0123.elb.us-west-2.amazonaws.com");
    // The masters keep the blacklist that the last change wrote.
    AtomicReference<CatalogEntityInfo.SysClusterConfigEntryPB> config =
        new AtomicReference<>(
            CatalogEntityInfo.SysClusterConfigEntryPB.newBuilder().setVersion(1).build());
    Set<String> everBlacklisted = ConcurrentHashMap.newKeySet();
    when(mockClient.getMasterClusterConfig())
        .thenAnswer(i -> new GetMasterClusterConfigResponse(1111, "", config.get(), null));
    when(mockClient.changeMasterClusterConfig(any()))
        .thenAnswer(
            i -> {
              CatalogEntityInfo.SysClusterConfigEntryPB changed = i.getArgument(0);
              config.set(changed);
              changed
                  .getLeaderBlacklist()
                  .getHostsList()
                  .forEach(h -> everBlacklisted.add(h.getHost()));
              return new ChangeMasterClusterConfigResponse(1111, "", null);
            });
    UniverseDefinitionTaskParams taskParams = unchangedEdit(universe);
    taskParams
        .getPrimaryCluster()
        .userIntent
        .getManagedLoadBalancer()
        .setDnsNames(List.of("db.example.com", "*.db.example.com"));

    assertEquals(Success, submitTask(taskParams).getTaskState());

    assertEquals(
        universe.getTServers().stream()
            .map(n -> n.cloudInfo.private_ip)
            .collect(Collectors.toSet()),
        everBlacklisted);
    assertEquals(0, config.get().getLeaderBlacklist().getHostsCount());
  }

  // NodeTaskParams JSON reads back as the base class, so read the subtask params as JSON.
  private static String param(TaskInfo subTask, String field) {
    return subTask.getTaskParams().path(field).asText();
  }

  private static List<TaskInfo> loadBalancerCertCopies(TaskInfo taskInfo) {
    return taskInfo.getSubTasks().stream()
        .filter(t -> t.getTaskType() == TaskType.AnsibleConfigureServers)
        .filter(t -> param(t, "type").equals(UpgradeTaskParams.UpgradeTaskType.Certs.name()))
        .collect(Collectors.toList());
  }

  // A skipped subtask ends in Success too, so ask the mocks what ran.
  private Set<String> certCopiesRun() {
    return Mockito.mockingDetails(mockNodeManager).getInvocations().stream()
        .filter(i -> i.getMethod().getName().equals("nodeCommand"))
        .filter(i -> i.getArgument(0) == NodeManager.NodeCommandType.Configure)
        .map(i -> i.getArgument(1))
        .filter(p -> p instanceof AnsibleConfigureServers.Params)
        .map(p -> (AnsibleConfigureServers.Params) p)
        .filter(p -> p.type == UpgradeTaskParams.UpgradeTaskType.Certs)
        .map(p -> p.nodeName)
        .collect(Collectors.toSet());
  }

  /** Per node, in order: "<server> <command>". Runs through the node agent on AWS and GCP. */
  private Map<String, List<String>> serverCommandsRun() {
    Map<String, String> nodeNameByIp =
        Universe.getOrBadRequest(defaultUniverse.getUniverseUUID()).getNodes().stream()
            .collect(Collectors.toMap(n -> n.cloudInfo.private_ip, n -> n.nodeName));
    return Mockito.mockingDetails(mockNodeAgentClient).getInvocations().stream()
        .filter(i -> i.getMethod().getName().equals("runServerControl"))
        .collect(
            Collectors.groupingBy(
                i -> nodeNameByIp.get(((NodeAgent) i.getArgument(0)).getIp()),
                Collectors.mapping(
                    i -> {
                      ServerControlInput input = i.getArgument(1);
                      return input.getServerName() + " " + input.getControlType();
                    },
                    Collectors.toList())));
  }

  private Universe givenManagedLoadBalancer(List<String> dnsNames) {
    allowManagedLoadBalancer();
    UUID clusterUUID = defaultUniverse.getUniverseDetails().getPrimaryCluster().uuid;
    return Universe.saveDetails(
        defaultUniverse.getUniverseUUID(),
        u -> {
          UniverseDefinitionTaskParams details = u.getUniverseDetails();
          UniverseDefinitionTaskParams.UserIntent.ManagedLoadBalancerConfig lbConfig = privateLb();
          lbConfig.setDnsNames(dnsNames);
          details.getPrimaryCluster().userIntent.setManagedLoadBalancer(lbConfig);
          ManagedLoadBalancerState state = new ManagedLoadBalancerState();
          state.put(
              new ManagedLoadBalancer(
                  clusterUUID,
                  Region.getByCode(defaultProvider, "region-1").getUuid(),
                  ManagedLoadBalancer.Scheme.PRIVATE,
                  u.getNodes().stream().map(n -> n.azUuid).distinct().collect(Collectors.toList()),
                  ManagedLoadBalancerUtil.getPrivateName(clusterUUID),
                  "lbi-0123.elb.us-west-2.amazonaws.com"));
          details.setManagedLoadBalancerState(state);
        });
  }

  private static UniverseDefinitionTaskParams unchangedEdit(Universe universe) {
    UniverseDefinitionTaskParams taskParams =
        Universe.getOrBadRequest(universe.getUniverseUUID()).getUniverseDetails();
    taskParams.setUniverseUUID(universe.getUniverseUUID());
    taskParams.expectedUniverseVersion = -1;
    return taskParams;
  }

  @Test
  public void testEditReissuesTheCertsOnlyWhenEnsureGivesTheLoadBalancerANewAddress()
      throws Exception {
    givenManagedLoadBalancer(List.of("db.example.com"));
    Universe universe = givenSelfSignedClientTls(defaultUniverse);
    Set<String> tservers =
        universe.getTServers().stream().map(n -> n.nodeName).collect(Collectors.toSet());
    when(cloudAPI.ensureManagedLoadBalancer(any(), any(), any(), any(), any(), any()))
        .thenReturn("lbi-0123.elb.us-west-2.amazonaws.com");

    assertEquals(Success, submitTask(unchangedEdit(universe)).getTaskState());
    assertEquals(Set.of(), certCopiesRun());
    assertEquals(Map.of(), serverCommandsRun());

    // Deleted outside YBA, so ensure recreates it under a new name.
    when(cloudAPI.ensureManagedLoadBalancer(any(), any(), any(), any(), any(), any()))
        .thenReturn("lbi-4567.elb.us-west-2.amazonaws.com");
    assertEquals(Success, submitTask(unchangedEdit(universe)).getTaskState());

    assertEquals(tservers, certCopiesRun());
    Map<String, List<String>> commands = serverCommandsRun();
    assertEquals(tservers, commands.keySet());
    commands.values().forEach(c -> assertEquals(List.of("yb-tserver STOP", "yb-tserver START"), c));
  }

  @Test
  public void testTurningOnWithDnsNamesReissuesClientCertsThenRestartsEachTserverOnce()
      throws Exception {
    allowManagedLoadBalancer();
    Universe universe = givenSelfSignedClientTls(defaultUniverse);
    when(cloudAPI.ensureManagedLoadBalancer(any(), any(), any(), any(), any(), any()))
        .thenReturn("lbi-0123.elb.us-west-2.amazonaws.com");
    UniverseDefinitionTaskParams taskParams = flipManagedLoadBalancer(universe, true);
    taskParams
        .getPrimaryCluster()
        .userIntent
        .getManagedLoadBalancer()
        .setDnsNames(List.of("*.db.example.com"));

    TaskInfo taskInfo = submitTask(taskParams);

    assertEquals(Success, taskInfo.getTaskState());
    Set<String> tservers =
        universe.getTServers().stream().map(n -> n.nodeName).collect(Collectors.toSet());
    List<TaskInfo> copies = loadBalancerCertCopies(taskInfo);
    // Client-facing cert only, same CA.
    for (TaskInfo copy : copies) {
      assertEquals("ROTATE_CERTS", param(copy, "certRotateAction"));
      assertEquals(CertRotationType.None.name(), param(copy, "rootCARotationType"));
      assertEquals(CertRotationType.ServerCert.name(), param(copy, "clientRootCARotationType"));
    }
    assertEquals(tservers, certCopiesRun());
    // The copy needs the address that ensure saves; a tserver loads the new cert when it restarts.
    List<TaskType> subTasks = subTaskTypes(taskInfo);
    int firstCopy = copies.stream().mapToInt(TaskInfo::getPosition).min().getAsInt();
    int lastCopy = copies.stream().mapToInt(TaskInfo::getPosition).max().getAsInt();
    assertTrue(
        subTasks.toString(), subTasks.indexOf(TaskType.EnsureManagedLoadBalancer) < firstCopy);
    assertTrue(subTasks.toString(), lastCopy < subTasks.indexOf(TaskType.AnsibleClusterServerCtl));
    // One tserver down at a time, each once, and no master: masters don't serve the clients.
    Map<String, List<String>> commands = serverCommandsRun();
    assertEquals(tservers, commands.keySet());
    commands.values().forEach(c -> assertEquals(List.of("yb-tserver STOP", "yb-tserver START"), c));
    assertEquals(tservers.size(), countRunSubTasks(taskInfo, TaskType.CheckFollowerLag));
    // Each stop waits until its tserver is safe to take down.
    List<String> checksAndStops =
        taskInfo.getSubTasks().stream()
            .sorted(Comparator.comparing(TaskInfo::getPosition))
            .flatMap(
                t -> {
                  if (t.getTaskType() == TaskType.CheckNodesAreSafeToTakeDown) {
                    return Stream.of(
                        "check "
                            + t.getTaskParams()
                                .path("nodesToCheck")
                                .path(0)
                                .path("tserversList")
                                .path(0)
                                .path("nodeName")
                                .asText());
                  }
                  if (t.getTaskType() == TaskType.AnsibleClusterServerCtl
                      && param(t, "command").equals("stop")) {
                    return Stream.of("stop " + param(t, "nodeName"));
                  }
                  return Stream.empty();
                })
            .collect(Collectors.toList());
    assertEquals(
        checksAndStops.stream()
            .filter(s -> s.startsWith("stop "))
            .flatMap(s -> Stream.of("check " + s.substring(5), s))
            .collect(Collectors.toList()),
        checksAndStops);
    assertEquals(tservers.size() * 2, checksAndStops.size());
  }

  @Test
  public void testRetryOfAnEditThatChangesOnlyDnsNamesReissuesTheCertsOfTserversNotYetRestarted()
      throws Exception {
    givenManagedLoadBalancer(List.of("db.example.com"));
    Universe universe = givenSelfSignedClientTls(defaultUniverse);
    when(cloudAPI.ensureManagedLoadBalancer(any(), any(), any(), any(), any(), any()))
        .thenReturn("lbi-0123.elb.us-west-2.amazonaws.com");
    // The second restarted tserver doesn't come back in time.
    AtomicInteger waits = new AtomicInteger();
    when(mockClient.waitForServer(any(), anyLong()))
        .thenAnswer(invocation -> waits.incrementAndGet() != 2);
    UniverseDefinitionTaskParams taskParams = universe.getUniverseDetails();
    taskParams.setUniverseUUID(universe.getUniverseUUID());
    taskParams.expectedUniverseVersion = -1;
    taskParams
        .getPrimaryCluster()
        .userIntent
        .getManagedLoadBalancer()
        .setDnsNames(List.of("db.example.com", "*.db.example.com"));
    // The names alone must count as an edit.
    assertTrue(
        UniverseCRUDHandler.getUpdateOptions(
                taskParams,
                EDIT,
                taskParams.getPrimaryCluster(),
                Universe.getOrBadRequest(universe.getUniverseUUID()))
            .getUpdateOptions()
            .contains(UniverseDefinitionTaskParams.UpdateOptions.UPDATE));

    TaskInfo failed = submitTask(taskParams);
    assertEquals(List.of(TaskType.WaitForServer), failedSubTaskTypes(failed));
    Set<String> restarted =
        failed.getSubTasks().stream()
            .filter(t -> t.getTaskType() == TaskType.WaitForServer)
            .filter(t -> t.getTaskState() == Success)
            .map(t -> param(t, "nodeName"))
            .collect(Collectors.toSet());
    assertEquals(1, restarted.size());
    // The first attempt saved the new names, so a retry can no longer see that they changed.
    clearInvocations(mockNodeManager, mockNodeAgentClient);
    TaskInfo retried = retry(failed);

    assertEquals(Success, retried.getTaskState());
    Set<String> notRestarted =
        universe.getTServers().stream()
            .map(n -> n.nodeName)
            .filter(name -> !restarted.contains(name))
            .collect(Collectors.toSet());
    assertEquals(notRestarted, certCopiesRun());
    assertEquals(notRestarted, serverCommandsRun().keySet());
  }

  @Test
  public void testGcpTurnOnWithDnsNamesRestartsEachTserverOnceForTheRebindAndTheCert()
      throws Exception {
    createAccessKeyForProvider("default-key", gcpProvider);
    Universe universe =
        givenSelfSignedClientTls(createUniverseForProvider("GCP Universe", gcpProvider));
    factory
        .forUniverse(universe)
        .setValue(UniverseConfKeys.enableComprehensivePrechecks.getKey(), "false");
    factory.forUniverse(universe).setValue("yb.checks.node_disk_size.target_usage_percentage", "0");
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
    factory.forProvider(gcpProvider).setValue("yb.universe.managed_load_balancer_enabled", "true");
    when(cloudAPI.supportsManagedLoadBalancer()).thenReturn(true);
    when(cloudAPI.ensureManagedLoadBalancer(any(), any(), any(), any(), any(), any()))
        .thenReturn("10.150.0.5");
    // The proxies listen on the private IP, so every tserver needs the rebind too.
    when(mockNodeUIApiHelper.getRequest(endsWith("/api/v1/varz")))
        .thenReturn(proxyFlags("10.0.0.1"));
    UniverseDefinitionTaskParams taskParams = flipManagedLoadBalancer(universe, true);
    taskParams
        .getPrimaryCluster()
        .userIntent
        .getManagedLoadBalancer()
        .setDnsNames(List.of("*.db.example.com"));

    TaskInfo taskInfo = submitTask(taskParams);

    assertEquals(Success, taskInfo.getTaskState());
    Set<String> tservers =
        universe.getTServers().stream().map(n -> n.nodeName).collect(Collectors.toSet());
    assertEquals(tservers, certCopiesRun());
    Map<String, List<String>> commands = serverCommandsRun();
    assertEquals(tservers, commands.keySet());
    commands.values().forEach(c -> assertEquals(List.of("yb-tserver STOP", "yb-tserver START"), c));
  }

  private TaskInfo rollback(TaskInfo failed) throws InterruptedException {
    UniverseDefinitionTaskParams params =
        Json.fromJson(failed.getTaskParams(), UniverseDefinitionTaskParams.class);
    params.expectedUniverseVersion = -1;
    return waitForTask(commissioner.submit(TaskType.RollbackEditUniverse, params));
  }

  private UniverseDefinitionTaskParams takeOverAndExpand(Universe universe) {
    UniverseDefinitionTaskParams taskParams = performExpand(universe, false /* move master */);
    taskParams.expectedUniverseVersion = -1;
    taskParams.getPrimaryCluster().userIntent.setManagedLoadBalancer(privateLb());
    return taskParams;
  }

  @Test
  public void testTakeOverThatAlsoAddsNodesRollsBackFullyAndRunsAgain() throws Exception {
    factory.globalRuntimeConf().setValue("yb.task.enable_edit_auto_rollback", "true");
    factory.globalRuntimeConf().setValue("yb.task.allow_edit_universe_rollback", "true");
    Universe universe = givenUserLoadBalancer();
    when(cloudAPI.ensureManagedLoadBalancer(any(), any(), any(), any(), any(), any()))
        .thenReturn("byo-lb.elb");
    // No new VM gets created, which lets the edit's own rollback run.
    doAnswer(
            invocation ->
                NodeManager.NodeCommandType.List.equals(invocation.getArgument(0))
                    ? ShellResponse.create(ShellResponse.ERROR_CODE_SUCCESS, "")
                    : ShellResponse.create(100, "Nope"))
        .when(mockNodeManager)
        .nodeCommand(any(), any());

    TaskInfo failed = submitTask(takeOverAndExpand(universe));
    assertEquals(Failure, failed.getTaskState());
    UniverseDefinitionTaskParams failedDetails =
        Universe.getOrBadRequest(universe.getUniverseUUID()).getUniverseDetails();
    // The edit's own rollback restores only nodes, and the setting was saved at freeze.
    assertFalse(failedDetails.autoRollbackPerformed);
    assertEquals(
        "byo-lb", failedDetails.getManagedLoadBalancerState().getLoadBalancers().get(0).getName());
    mockNodeCommands();
    TaskInfo rolledBack = rollback(failed);

    assertEquals(List.of(), failedSubTaskTypes(rolledBack));
    assertEquals(Success, rolledBack.getTaskState());
    verify(cloudAPI, never()).deleteManagedLoadBalancer(any(), any(), any());
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    Cluster primary = universe.getUniverseDetails().getPrimaryCluster();
    assertNull(primary.userIntent.getManagedLoadBalancer());
    primary.placementInfo.azStream().forEach(az -> assertEquals("byo-lb", az.lbName));
    assertNull(universe.getUniverseDetails().getManagedLoadBalancerState());
    assertEquals(3, universe.getNodes().size());

    TaskInfo succeeded = submitTask(takeOverAndExpand(universe));

    assertEquals(List.of(), failedSubTaskTypes(succeeded));
    assertEquals(Success, succeeded.getTaskState());
    verify(cloudAPI)
        .manageNodeGroup(
            any(),
            eq("region-1"),
            eq("byo-lb"),
            ArgumentMatchers.argThat(
                azNodes -> azNodes.values().stream().mapToInt(Set::size).sum() == 5),
            any(),
            any());
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    primary = universe.getUniverseDetails().getPrimaryCluster();
    assertTrue(primary.userIntent.getManagedLoadBalancer().isEnablePrivate());
    primary.placementInfo.azStream().forEach(az -> assertNull(az.lbName));
    assertEquals(
        "byo-lb",
        universe
            .getUniverseDetails()
            .getManagedLoadBalancerState()
            .getLoadBalancers()
            .get(0)
            .getName());
  }

  @Test
  public void testTakenOverLoadBalancerSurvivesLaterEditsUntilTurnedOff() throws Exception {
    factory
        .forUniverse(defaultUniverse)
        .setValue("yb.checks.node_disk_size.target_usage_percentage", "0");
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
    factory.globalRuntimeConf().setValue("yb.task.enable_edit_auto_rollback", "false");
    factory.globalRuntimeConf().setValue("yb.task.allow_edit_universe_rollback", "true");
    UUID clusterUUID = defaultUniverse.getUniverseDetails().getPrimaryCluster().uuid;
    Universe universe =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> {
              UniverseDefinitionTaskParams details = u.getUniverseDetails();
              details.getPrimaryCluster().userIntent.setManagedLoadBalancer(privateLb());
              ManagedLoadBalancerState state = new ManagedLoadBalancerState();
              state.put(
                  new ManagedLoadBalancer(
                      clusterUUID,
                      Region.getByCode(defaultProvider, "region-1").getUuid(),
                      ManagedLoadBalancer.Scheme.PRIVATE,
                      ImmutableList.of(),
                      "byo-lb",
                      "byo-lb.elb"));
              details.setManagedLoadBalancerState(state);
            });
    // A port change that the user's forwarding rules don't cover fails before anything changes.
    doThrow(new PlatformServiceException(BAD_REQUEST, "add port 5434"))
        .when(cloudAPI)
        .validateManagedLoadBalancerPorts(any(), eq("region-1"), eq("byo-lb"), any());
    UniverseDefinitionTaskParams portChange = flipManagedLoadBalancer(universe, true);
    portChange.communicationPorts.ysqlServerRpcPort = 5434;
    assertEquals(
        "add port 5434",
        assertThrows(
                PlatformServiceException.class,
                () -> commissioner.submit(TaskType.EditUniverse, portChange))
            .getMessage());

    // A later edit that fails before the rollback checkpoint and is rolled back keeps it.
    doAnswer(
            invocation ->
                NodeManager.NodeCommandType.List.equals(invocation.getArgument(0))
                    ? ShellResponse.create(ShellResponse.ERROR_CODE_SUCCESS, "")
                    : ShellResponse.create(100, "Nope"))
        .when(mockNodeManager)
        .nodeCommand(any(), any());
    UniverseDefinitionTaskParams expand = performExpand(universe, false /* move master */);
    expand.expectedUniverseVersion = -1;
    TaskInfo expandFailed = submitTask(expand);
    assertEquals(Failure, expandFailed.getTaskState());
    mockNodeCommands();
    assertEquals(Success, rollback(expandFailed).getTaskState());
    verify(cloudAPI, never()).deleteManagedLoadBalancer(any(), any(), any());
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertEquals(
        "byo-lb",
        universe
            .getUniverseDetails()
            .getManagedLoadBalancerState()
            .getLoadBalancers()
            .get(0)
            .getName());

    doThrow(new RuntimeException("target group in use"))
        .doNothing()
        .when(cloudAPI)
        .deleteManagedLoadBalancer(any(), any(), any());
    // Handing the load balancer back as the universe's own: turning off would delete it.
    UniverseDefinitionTaskParams handBack = flipManagedLoadBalancer(universe, false);
    handBack.getPrimaryCluster().userIntent.enableLB = true;
    handBack.getPrimaryCluster().placementInfo.azStream().forEach(az -> az.lbName = "byo-lb");
    PlatformServiceException e =
        assertThrows(
            PlatformServiceException.class,
            () -> commissioner.submit(TaskType.EditUniverse, handBack));
    assertEquals(
        "Turning off the managed load balancer deletes byo-lb, so lbName can't name it",
        e.getMessage());

    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    TaskInfo failed = submitTask(flipManagedLoadBalancer(universe, false));
    assertEquals(Failure, failed.getTaskState());
    // The delete runs after the rollback checkpoint: nothing can bring it back, so only a retry.
    assertFalse(commissioner.canTaskRollbackDetailed(failed));
    TaskInfo retried = retry(failed);

    assertEquals(Success, retried.getTaskState());
    List<TaskType> subTasks = subTaskTypes(retried);
    assertTrue(
        subTasks.toString(),
        subTasks.indexOf(TaskType.DeleteManagedLoadBalancer)
            < subTasks.indexOf(TaskType.UpdateUniverseIntent));
    verify(cloudAPI, Mockito.times(2))
        .deleteManagedLoadBalancer(any(), eq("region-1"), eq("byo-lb"));
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertNull(
        universe.getUniverseDetails().getPrimaryCluster().userIntent.getManagedLoadBalancer());
    assertNull(universe.getUniverseDetails().getManagedLoadBalancerState());
  }

  @Test
  public void testRollbackOfFailedTakeOverLeavesTheUsersLoadBalancer() throws InterruptedException {
    factory.globalRuntimeConf().setValue("yb.task.allow_edit_universe_rollback", "true");
    Universe universe = givenUserLoadBalancer();
    // A removed read replica's load balancer whose forced delete failed: an edit's to retry.
    ManagedLoadBalancer removedReadReplicaLb =
        new ManagedLoadBalancer(
            UUID.randomUUID(),
            universe
                .getUniverseDetails()
                .getPrimaryCluster()
                .placementInfo
                .azStream()
                .findFirst()
                .map(az -> AvailabilityZone.getOrBadRequest(az.uuid).getRegion().getUuid())
                .get(),
            ManagedLoadBalancer.Scheme.PRIVATE,
            List.of(),
            "lbi-removed",
            null);
    // Only the edit names the user's load balancer; the universe never used it.
    universe =
        Universe.saveDetails(
            universe.getUniverseUUID(),
            u -> {
              Cluster primary = u.getUniverseDetails().getPrimaryCluster();
              primary.userIntent.enableLB = false;
              primary.placementInfo.azStream().forEach(az -> az.lbName = null);
              u.getUniverseDetails()
                  .updateManagedLoadBalancerState(state -> state.put(removedReadReplicaLb));
            });
    UniverseDefinitionTaskParams takeOver = flipManagedLoadBalancer(universe, true);
    takeOver.getPrimaryCluster().placementInfo.azStream().forEach(az -> az.lbName = "byo-lb");
    when(cloudAPI.ensureManagedLoadBalancer(any(), any(), any(), any(), any(), any()))
        .thenThrow(new RuntimeException("quota exceeded"));
    TaskInfo failed = submitTask(takeOver);
    assertEquals(Failure, failed.getTaskState());
    // The state lists the user's load balancer, which the rollback must leave.
    assertEquals(
        List.of("lbi-removed", "byo-lb"),
        Universe.getOrBadRequest(universe.getUniverseUUID())
            .getUniverseDetails()
            .getManagedLoadBalancerState()
            .getLoadBalancers()
            .stream()
            .map(ManagedLoadBalancer::getName)
            .collect(Collectors.toList()));

    TaskInfo rolledBack = rollback(failed);

    assertEquals(List.of(), failedSubTaskTypes(rolledBack));
    assertEquals(Success, rolledBack.getTaskState());
    verify(cloudAPI, never()).deleteManagedLoadBalancer(any(), any(), any());
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    Cluster primary = universe.getUniverseDetails().getPrimaryCluster();
    assertNull(primary.userIntent.getManagedLoadBalancer());
    primary.placementInfo.azStream().forEach(az -> assertNull(az.lbName));
    assertEquals(
        List.of(removedReadReplicaLb),
        universe.getUniverseDetails().getManagedLoadBalancerState().getLoadBalancers());
  }

  private UniverseDefinitionTaskParams getTaskParamsForDiskSizeValidation(Universe universe) {
    Cluster primayCluster = universe.getUniverseDetails().getPrimaryCluster();
    if (primayCluster.userIntent.getAllCloudTypes().iterator().next() == CloudType.onprem) {
      NodeDetails firstNode = Iterables.get(universe.getNodesInCluster(primayCluster.uuid), 0);
      AvailabilityZone zone = AvailabilityZone.getOrBadRequest(firstNode.getAzUuid());
      // Create two more nods.
      createOnpremInstance(zone);
      createOnpremInstance(zone);
    }
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
    factory
        .forUniverse(universe)
        .setValue("yb.checks.node_disk_size.target_usage_percentage", "100");
    UniverseDefinitionTaskParams taskParams =
        editClusterSize(universe, ApiUtils.UTIL_INST_TYPE, 5, false /* move master */);
    setDumpEntitiesMock(universe, "", false);
    TaskInfo taskInfo = submitTask(taskParams);
    assertEquals(Success, taskInfo.getTaskState());
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    when(mockClient.getLeaderMasterHostAndPort())
        .thenReturn(HostAndPort.fromHost(universe.getMasters().get(0).cloudInfo.private_ip));
    return editClusterSize(universe, ApiUtils.UTIL_INST_TYPE, 3, false /* move master */);
  }

  private UniverseDefinitionTaskParams performFullMove(Universe universe) {
    UniverseDefinitionTaskParams taskParams = new UniverseDefinitionTaskParams();
    taskParams.setUniverseUUID(universe.getUniverseUUID());
    taskParams.expectedUniverseVersion = 2;
    taskParams.nodePrefix = universe.getUniverseDetails().nodePrefix;
    taskParams.nodeDetailsSet = universe.getUniverseDetails().nodeDetailsSet;
    taskParams.clusters = universe.getUniverseDetails().clusters;
    taskParams.creatingUser = defaultUser;
    Cluster primaryCluster = taskParams.getPrimaryCluster();
    UniverseDefinitionTaskParams.UserIntent newUserIntent = primaryCluster.userIntent.clone();
    taskParams.getPrimaryCluster().userIntent = newUserIntent;
    TestUtils.existingProviderInitializer(newUserIntent).setInstanceType("c10.large");
    PlacementInfoUtil.updateUniverseDefinition(
        taskParams, defaultCustomer.getId(), primaryCluster.uuid, EDIT);

    int iter = 1;
    List<String> newIps = new ArrayList<>();
    for (NodeDetails node : taskParams.nodeDetailsSet) {
      node.cloudInfo.private_ip = "10.9.22." + iter;
      if (node.state == NodeDetails.NodeState.ToBeAdded) {
        newIps.add(node.cloudInfo.private_ip);
      }
      node.tserverRpcPort = 3333;
      iter++;
    }

    UniverseModifyBaseTest.mockMasterAndPeerRoles(mockClient, newIps);

    return taskParams;
  }

  /** Primary RF=1 with 3 Live nodes so RF-only increase 1->3 adds no ToBeAdded/ToBeRemoved. */
  private Universe prepareUniverseForRfIncrease() {
    return Universe.saveDetails(
        defaultUniverse.getUniverseUUID(),
        u -> {
          Cluster primary = u.getUniverseDetails().getPrimaryCluster();
          primary.userIntent.replicationFactor = 1;
          UUID defaultRegion = primary.userIntent.regionList.get(0);
          PlacementInfoUtil.checkAndSetPerAZRF(
              primary.placementInfo, 1, defaultRegion, false /* throwIfIncorrect */);
        });
  }

  private UniverseDefinitionTaskParams performIncreaseRf(Universe universe, int newRf) {
    UniverseDefinitionTaskParams taskParams = new UniverseDefinitionTaskParams();
    taskParams.setUniverseUUID(universe.getUniverseUUID());
    taskParams.expectedUniverseVersion = -1;
    taskParams.nodePrefix = universe.getUniverseDetails().nodePrefix;
    taskParams.nodeDetailsSet = universe.getUniverseDetails().nodeDetailsSet;
    taskParams.clusters = universe.getUniverseDetails().clusters;
    taskParams.creatingUser = defaultUser;
    Cluster primaryCluster = taskParams.getPrimaryCluster();
    UniverseDefinitionTaskParams.UserIntent newUserIntent = primaryCluster.userIntent.clone();
    newUserIntent.replicationFactor = newRf;
    taskParams.getPrimaryCluster().userIntent = newUserIntent;
    PlacementInfoUtil.updateUniverseDefinition(
        taskParams, defaultCustomer.getId(), primaryCluster.uuid, EDIT);
    assertEquals(
        0, taskParams.nodeDetailsSet.stream().filter(n -> n.state == NodeState.ToBeAdded).count());
    assertEquals(
        0,
        taskParams.nodeDetailsSet.stream().filter(n -> n.state == NodeState.ToBeRemoved).count());
    updateIPs(taskParams);
    when(mockClient.getLeaderMasterHostAndPort())
        .thenReturn(HostAndPort.fromHost(universe.getMasters().get(0).cloudInfo.private_ip));
    return taskParams;
  }

  private UniverseDefinitionTaskParams performExpand(Universe universe, boolean moveMaster) {
    UniverseDefinitionTaskParams taskParams =
        editClusterSize(universe, ApiUtils.UTIL_INST_TYPE, 5, moveMaster);
    taskParams.expectedUniverseVersion = 2;
    return taskParams;
  }

  private UniverseDefinitionTaskParams performShrink(Universe universe) {
    UniverseDefinitionTaskParams taskParams = editClusterSize(universe, "m4.medium", 3, false);
    return taskParams;
  }

  private UniverseDefinitionTaskParams editClusterSize(
      Universe universe, String instanceType, int numNodes, boolean moveMasters) {
    UniverseDefinitionTaskParams taskParams = new UniverseDefinitionTaskParams();
    taskParams.setUniverseUUID(universe.getUniverseUUID());
    taskParams.expectedUniverseVersion = -1;
    taskParams.nodePrefix = universe.getUniverseDetails().nodePrefix;
    taskParams.nodeDetailsSet = universe.getUniverseDetails().nodeDetailsSet;
    taskParams.clusters = universe.getUniverseDetails().clusters;
    taskParams.creatingUser = defaultUser;
    Cluster primaryCluster = taskParams.getPrimaryCluster();
    UniverseDefinitionTaskParams.UserIntent newUserIntent = primaryCluster.userIntent.clone();
    PlacementInfo pi = universe.getUniverseDetails().getPrimaryCluster().placementInfo;
    PlacementRegion placementRegion = pi.cloudList.get(0).regionList.get(0);
    if (moveMasters) {
      // Add another AZ to move one master to it.
      Region region = Region.getOrBadRequest(placementRegion.uuid);
      AvailabilityZone zone = AvailabilityZone.createOrThrow(region, AZ_CODE1, "AZ 2", "subnet-1");
      PlacementInfoUtil.addPlacementZone(zone.getUuid(), pi);
      placementRegion.azList.get(0).numNodesInAZ = numNodes - 1;
      placementRegion.azList.get(1).numNodesInAZ = 1;
      if (primaryCluster.userIntent.getAllCloudTypes().iterator().next() == CloudType.onprem) {
        createOnpremInstance(zone);
      }
    } else {
      placementRegion.azList.get(0).numNodesInAZ = numNodes;
    }
    newUserIntent.numNodes = numNodes;
    TestUtils.existingProviderInitializer(newUserIntent).setInstanceType(instanceType);
    taskParams.getPrimaryCluster().userIntent = newUserIntent;
    PlacementInfoUtil.updateUniverseDefinition(
        taskParams, defaultCustomer.getId(), primaryCluster.uuid, EDIT);
    updateIPs(taskParams);
    return taskParams;
  }

  private void updateIPs(UniverseDefinitionTaskParams taskParams) {
    int iter = 1;
    for (NodeDetails node : taskParams.nodeDetailsSet) {
      node.cloudInfo.private_ip = "10.9.22." + iter;
      node.tserverRpcPort = 3333;
      iter++;
    }
  }

  private void mockMetrics(
      UniverseDefinitionTaskParams taskParams,
      Set<NodeDetails> nodeDetails,
      Predicate<NodeDetails> predicate,
      double usedSizeGb,
      double freeSizeGb) {
    List<MetricQueryResponse.Entry> sizeResponseList = new ArrayList<>();
    nodeDetails.stream()
        .filter(n -> predicate.test(n))
        .forEach(
            n -> {
              MetricQueryResponse.Entry entry = new MetricQueryResponse.Entry();
              entry.labels = new HashMap<>();
              entry.values = new ArrayList<>();
              entry.values.add(ImmutablePair.of(0.1, usedSizeGb));
              sizeResponseList.add(entry);
            });
    doReturn(sizeResponseList)
        .when(mockMetricQueryHelper)
        .queryDirect(contains("rocksdb_current_version_sst_files_size"));
    List<MetricQueryResponse.Entry> freeResponseList = new ArrayList<>();
    nodeDetails.stream()
        .filter(n -> predicate.test(n))
        .forEach(
            n -> {
              MetricQueryResponse.Entry entry = new MetricQueryResponse.Entry();
              entry.labels = new HashMap<>();
              entry.labels.put("exported_instance", n.getNodeName());
              entry.labels.put("mountpoint", "/mnt/d0");
              entry.values = new ArrayList<>();
              entry.values.add(ImmutablePair.of(0.1, freeSizeGb));
              freeResponseList.add(entry);
            });
    doReturn(freeResponseList)
        .when(mockMetricQueryHelper)
        .queryDirect(contains("node_filesystem_free_bytes"));
  }

  private void assertNoMasterStateInNodeDetailsDelta(JsonNode nodeDetailsDelta) {
    for (JsonNode node : nodeDetailsDelta) {
      assertFalse("Delta must not contain masterState", nodeDeltaContainsMasterState(node));
    }
  }

  private boolean nodeDeltaContainsMasterState(JsonNode node) {
    if (node == null || node.isNull()) {
      return false;
    }
    // DELETE entries reflect the pre-task node; transient masterState on old values is expected.
    if (node.has("$deltaType") && "DELETE".equals(node.get("$deltaType").asText())) {
      return false;
    }
    if (node.has("masterState") && !node.get("masterState").isNull()) {
      return true;
    }
    if (node.has("$deltaType")) {
      String deltaType = node.get("$deltaType").asText();
      if ("ADD".equals(deltaType) && node.has("$newValue")) {
        return containsNonNullMasterState(node.get("$newValue"));
      }
    }
    java.util.Iterator<Map.Entry<String, JsonNode>> fields = node.fields();
    while (fields.hasNext()) {
      Map.Entry<String, JsonNode> entry = fields.next();
      if (entry.getKey().startsWith("$")) {
        continue;
      }
      if ("masterState".equals(entry.getKey())) {
        JsonNode masterStateDelta = entry.getValue();
        if (masterStateDelta.has("$deltaType")
            && masterStateDelta.has("$newValue")
            && !masterStateDelta.get("$newValue").isNull()) {
          return true;
        }
        continue;
      }
      if (nodeDeltaContainsMasterState(entry.getValue())) {
        return true;
      }
    }
    return false;
  }

  private boolean containsNonNullMasterState(JsonNode node) {
    return node != null && node.has("masterState") && !node.get("masterState").isNull();
  }

  @Test
  public void testCanTaskRollbackTrueAfterFailedExpandBeforeCheckpoint() {
    TaskInfo taskInfo = failExpandBeforeCheckpoint();
    Universe universe = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    CustomerTask editCustomerTask =
        CustomerTask.create(
            defaultCustomer,
            universe.getUniverseUUID(),
            taskInfo.getUuid(),
            CustomerTask.TargetType.Universe,
            CustomerTask.TaskType.Edit,
            universe.getName());
    assertTrue(universe.getStateTransitionDetails().isRollbackSafe());
    assertEquals(taskInfo.getUuid(), universe.getUniverseDetails().placementModificationTaskUuid);
    assertTrue(commissioner.canTaskRollbackDetailed(taskInfo));
    // Listing canRollback: ownership still on the failed edit.
    assertTrue(listingCanRollback(editCustomerTask, taskInfo, universe));
  }

  @Test
  public void testTaskOnBrokenUniverseKeepsEditCheckpointWhenItSucceeds() throws Exception {
    assertTaskOnBrokenUniverseKeepsEditCheckpoint(false /* otherTaskFails */);
  }

  @Test
  public void testTaskOnBrokenUniverseKeepsEditCheckpointWhenItFails() throws Exception {
    assertTaskOnBrokenUniverseKeepsEditCheckpoint(true /* otherTaskFails */);
  }

  /**
   * PLAT-23213: a task allowed on a universe broken by a failed edit must neither overwrite the
   * edit's rollback checkpoint at its freeze nor clear it at its unlock.
   */
  private void assertTaskOnBrokenUniverseKeepsEditCheckpoint(boolean otherTaskFails)
      throws Exception {
    TaskInfo editTask = failExpandBeforeCheckpoint();
    Universe universe = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    JsonNode editCheckpoint = Json.toJson(universe.getStateTransitionDetails());
    if (otherTaskFails) {
      doThrow(new RuntimeException("YBC is down"))
          .when(mockYbcManager)
          .setThrottleParamsOnYbcServers(any(), any(), any());
    }
    YbcThrottleTaskParams params = new YbcThrottleTaskParams();
    params.setUniverseUUID(universe.getUniverseUUID());
    params.expectedUniverseVersion = -1;
    params.setYbcThrottleParameters(new YbcThrottleParameters());
    TaskInfo ybcTask = waitForTask(commissioner.submit(TaskType.UpdateYbcThrottleFlags, params));

    assertEquals(otherTaskFails ? Failure : Success, ybcTask.getTaskState());
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertEquals(editTask.getUuid(), universe.getUniverseDetails().placementModificationTaskUuid);
    assertEquals(editCheckpoint, Json.toJson(universe.getStateTransitionDetails()));
    assertTrue(commissioner.canTaskRollbackDetailed(editTask));
  }

  /** Runs an expand that fails on node commands before its rollback-unsafe checkpoint. */
  private TaskInfo failExpandBeforeCheckpoint() {
    clearAbortOrPausePositions();
    doAnswer(
            invocation -> {
              if (NodeManager.NodeCommandType.List.equals(invocation.getArgument(0))) {
                ShellResponse listResponse = new ShellResponse();
                listResponse.message = "";
                return listResponse;
              }
              ShellResponse shellResponse = new ShellResponse();
              shellResponse.code = 100;
              shellResponse.message = "Nope";
              return shellResponse;
            })
        .when(mockNodeManager)
        .nodeCommand(any(), any());
    Universe universe = defaultUniverse;
    enableManualEditRollback(universe);
    UniverseDefinitionTaskParams taskParams = performExpand(universe, false /* move master */);
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
    TaskInfo taskInfo = submitTask(taskParams);
    assertEquals(Failure, taskInfo.getTaskState());
    return taskInfo;
  }

  /**
   * Fails an expand before the rollback checkpoint, so it can be rolled back, and records its
   * customer task with the given target type.
   */
  private TaskInfo failExpandRecordedAs(CustomerTask.TargetType targetType) {
    clearAbortOrPausePositions();
    doAnswer(
            invocation -> {
              if (NodeManager.NodeCommandType.List.equals(invocation.getArgument(0))) {
                ShellResponse listResponse = new ShellResponse();
                listResponse.message = "";
                return listResponse;
              }
              ShellResponse shellResponse = new ShellResponse();
              shellResponse.code = 100;
              shellResponse.message = "Nope";
              return shellResponse;
            })
        .when(mockNodeManager)
        .nodeCommand(any(), any());
    Universe universe = defaultUniverse;
    enableManualEditRollback(universe);
    UniverseDefinitionTaskParams taskParams = performExpand(universe, false /* move master */);
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
    TaskInfo taskInfo = submitTask(taskParams);
    assertEquals(Failure, taskInfo.getTaskState());
    CustomerTask.create(
        defaultCustomer,
        universe.getUniverseUUID(),
        taskInfo.getUuid(),
        targetType,
        CustomerTask.TaskType.Edit,
        universe.getName());
    return taskInfo;
  }

  private void markOperatorOwned(UUID universeUuid) {
    Universe.saveDetails(
        universeUuid, u -> u.getUniverseDetails().isKubernetesOperatorControlled = true);
  }

  private CustomerTask customerTaskFor(CustomerTask.TargetType targetType) {
    return CustomerTask.create(
        defaultCustomer,
        defaultUniverse.getUniverseUUID(),
        FakeDBApplication.buildTaskInfo(null, TaskType.EditUniverse),
        targetType,
        CustomerTask.TaskType.Edit,
        defaultUniverse.getName());
  }

  private boolean canRollbackInStatus(TaskInfo taskInfo) {
    return commissioner
        .mayGetStatus(taskInfo.getUuid())
        .orElseThrow(() -> new AssertionError("expected task status"))
        .get("canRollback")
        .asBoolean();
  }

  @Test
  public void testTaskStatusNoRollbackForOperatorOwnedUniverse() {
    TaskInfo taskInfo = failExpandRecordedAs(CustomerTask.TargetType.Universe);
    CustomerTask task = CustomerTask.getOrBadRequest(defaultCustomer.getUuid(), taskInfo.getUuid());
    Universe universe = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    // The predicate: the same failed edit is offered a rollback unless its universe is rollback
    // blocked for the operator.
    assertTrue(listingCanRollback(task, taskInfo, universe, false /* blocked */));
    assertFalse(listingCanRollback(task, taskInfo, universe, true /* blocked */));

    // The single-task status, with the real queries: the universe has to be marked as owned.
    assertTrue(canRollbackInStatus(taskInfo));
    markOperatorOwned(universe.getUniverseUUID());
    assertFalse(canRollbackInStatus(taskInfo));
    factory
        .globalRuntimeConf()
        .setValue("yb.kubernetes.operator.block_api_operator_owned_resources", "false");
    assertTrue(canRollbackInStatus(taskInfo));
  }

  @Test
  public void testTaskStatusKeepsRollbackForDrConfigTaskOnOperatorOwnedUniverse() {
    // A DR config task has its source universe as the target. The failed edit stands in for one,
    // recorded with that target type.
    TaskInfo taskInfo = failExpandRecordedAs(CustomerTask.TargetType.DrConfig);
    markOperatorOwned(defaultUniverse.getUniverseUUID());
    CustomerTask task = CustomerTask.getOrBadRequest(defaultCustomer.getUuid(), taskInfo.getUuid());
    Universe universe = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());

    // It is not an edit of the operator's universe, so the operator's ownership does not hide it.
    assertTrue(listingCanRollback(task, taskInfo, universe, true /* blocked */));
    assertTrue(canRollbackInStatus(taskInfo));
  }

  @Test
  public void testRollbackBlockedByOperatorFollowsOwnershipOfTheTargetUniverse() {
    UUID universeUuid = defaultUniverse.getUniverseUUID();
    Long customerId = defaultCustomer.getId();
    CustomerTask universeTask = customerTaskFor(CustomerTask.TargetType.Universe);
    assertFalse(commissioner.isRollbackBlockedByOperator(universeTask));
    assertTrue(commissioner.getRollbackBlockedUniverseUUIDs(customerId, null).isEmpty());

    markOperatorOwned(universeUuid);
    assertTrue(commissioner.isRollbackBlockedByOperator(universeTask));
    // An edit of one of its clusters follows its ownership as well.
    assertTrue(
        commissioner.isRollbackBlockedByOperator(customerTaskFor(CustomerTask.TargetType.Cluster)));
    // A node action has the universe as the target, but is not an edit the operator re-applies.
    assertFalse(
        commissioner.isRollbackBlockedByOperator(customerTaskFor(CustomerTask.TargetType.Node)));
    // A DR config task has its source universe as the target, but is not an edit of it.
    assertFalse(
        commissioner.isRollbackBlockedByOperator(
            customerTaskFor(CustomerTask.TargetType.DrConfig)));

    assertEquals(
        Set.of(universeUuid), commissioner.getRollbackBlockedUniverseUUIDs(customerId, null));
    assertEquals(
        Set.of(universeUuid),
        commissioner.getRollbackBlockedUniverseUUIDs(customerId, universeUuid));
    assertTrue(
        commissioner.getRollbackBlockedUniverseUUIDs(customerId, UUID.randomUUID()).isEmpty());
  }

  @Test
  public void testCanTaskRollbackFalseWhenAbortedAtPrecheck() {
    // PLAT-22685: an edit aborted before the freeze/checkpoint captures no state_transition_details
    // (and never took placement ownership), so submit eligibility must be false - matching listing
    // - even though @CanRollback + error state + the feature flag all hold.
    Universe universe = defaultUniverse;
    enableManualEditRollback(universe);
    UniverseDefinitionTaskParams params = universe.getUniverseDetails();
    params.setUniverseUUID(universe.getUniverseUUID());
    TaskInfo taskInfo = new TaskInfo(TaskType.EditUniverse, null);
    taskInfo.setUuid(UUID.randomUUID());
    taskInfo.setTaskParams(Json.toJson(params));
    taskInfo.setTaskState(Aborted);
    assertNull(universe.getStateTransitionDetails());
    // Type is rollbackable in general; the missing checkpoint is what makes it ineligible.
    assertTrue(Commissioner.canTaskTypeRollback(TaskType.EditUniverse));
    assertFalse(commissioner.canTaskRollbackDetailed(taskInfo));
  }

  @Test
  public void testCanTaskRollbackListingFollowsEditUniverseFlag() {
    clearAbortOrPausePositions();
    doAnswer(
            invocation -> {
              if (NodeManager.NodeCommandType.List.equals(invocation.getArgument(0))) {
                ShellResponse listResponse = new ShellResponse();
                listResponse.message = "";
                return listResponse;
              }
              ShellResponse shellResponse = new ShellResponse();
              shellResponse.code = 100;
              shellResponse.message = "Nope";
              return shellResponse;
            })
        .when(mockNodeManager)
        .nodeCommand(any(), any());
    Universe universe = defaultUniverse;
    factory.globalRuntimeConf().setValue("yb.task.enable_edit_auto_rollback", "false");
    factory.globalRuntimeConf().setValue("yb.task.allow_edit_universe_rollback", "false");
    factory
        .forUniverse(universe)
        .setValue(UniverseConfKeys.enableComprehensivePrechecks.getKey(), "false");
    factory.forUniverse(universe).setValue("yb.checks.node_disk_size.target_usage_percentage", "0");
    UniverseDefinitionTaskParams taskParams = performExpand(universe, false /* move master */);
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
    TaskInfo taskInfo = submitTask(taskParams);
    assertEquals(Failure, taskInfo.getTaskState());
    CustomerTask editCustomerTask =
        CustomerTask.create(
            defaultCustomer,
            universe.getUniverseUUID(),
            taskInfo.getUuid(),
            CustomerTask.TargetType.Universe,
            CustomerTask.TaskType.Edit,
            universe.getName());
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertTrue(universe.getStateTransitionDetails().isRollbackSafe());
    assertEquals(taskInfo.getUuid(), universe.getUniverseDetails().placementModificationTaskUuid);
    // Same failed-before-checkpoint task: listing hides Rollback while the flag is off.
    assertFalse(commissioner.canTaskRollback(taskInfo));
    assertFalse(commissioner.canTaskRollbackDetailed(taskInfo));
    assertFalse(listingCanRollback(editCustomerTask, taskInfo, universe));

    factory.globalRuntimeConf().setValue("yb.task.allow_edit_universe_rollback", "true");
    assertTrue(commissioner.canTaskRollback(taskInfo));
    assertTrue(commissioner.canTaskRollbackDetailed(taskInfo));
    assertTrue(listingCanRollback(editCustomerTask, taskInfo, universe));
  }

  @Test
  public void testCanTaskRollbackFalseAfterCheckpoint() {
    clearAbortOrPausePositions();
    Universe universe = defaultUniverse;
    enableManualEditRollback(universe);
    UniverseDefinitionTaskParams taskParams = performExpand(universe, false /* move master */);
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
    int markRollbackUnsafePosition =
        UNIVERSE_EXPAND_TASK_SEQUENCE.indexOf(TaskType.MarkRollbackUnsafe);
    setAbortPosition(markRollbackUnsafePosition + 1);
    try {
      TaskInfo taskInfo = submitTask(taskParams);
      assertEquals(Aborted, taskInfo.getTaskState());
      CustomerTask editCustomerTask =
          CustomerTask.create(
              defaultCustomer,
              universe.getUniverseUUID(),
              taskInfo.getUuid(),
              CustomerTask.TargetType.Universe,
              CustomerTask.TaskType.Edit,
              universe.getName());
      universe = Universe.getOrBadRequest(universe.getUniverseUUID());
      assertFalse(universe.getStateTransitionDetails().isRollbackSafe());
      // Listing hint stays optimistic for rollbackSafe; submit gate uses detailed check.
      // Placement still owned by the failed edit, so listing ownership AND stays true.
      assertTrue(commissioner.canTaskRollback(taskInfo));
      assertFalse(commissioner.canTaskRollbackDetailed(taskInfo));
      assertTrue(listingCanRollback(editCustomerTask, taskInfo, universe));
    } finally {
      clearAbortOrPausePositions();
    }
  }

  @Test
  public void testCanTaskRollbackFalseAfterRollbackOwnsPlacement() {
    clearAbortOrPausePositions();
    // Once RollbackEditUniverse freezes, placement ownership moves off the failed edit.
    // Submit detailed check and listing canRollback must both become false for the edit.
    doAnswer(
            invocation -> {
              if (NodeManager.NodeCommandType.List.equals(invocation.getArgument(0))) {
                ShellResponse listResponse = new ShellResponse();
                listResponse.message = "";
                return listResponse;
              }
              ShellResponse shellResponse = new ShellResponse();
              shellResponse.code = 100;
              shellResponse.message = "Nope";
              return shellResponse;
            })
        .when(mockNodeManager)
        .nodeCommand(any(), any());

    Universe universe = defaultUniverse;
    enableManualEditRollback(universe);
    UniverseDefinitionTaskParams taskParams = performExpand(universe, false /* move master */);
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
    TaskInfo failedEdit = submitTask(taskParams);
    assertEquals(Failure, failedEdit.getTaskState());
    CustomerTask editCustomerTask =
        CustomerTask.create(
            defaultCustomer,
            universe.getUniverseUUID(),
            failedEdit.getUuid(),
            CustomerTask.TargetType.Universe,
            CustomerTask.TaskType.Edit,
            universe.getName());
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertTrue(universe.getStateTransitionDetails().isRollbackSafe());
    assertTrue(commissioner.canTaskRollbackDetailed(failedEdit));
    assertTrue(listingCanRollback(editCustomerTask, failedEdit, universe));

    // Simulate freeze of RollbackEditUniverse: both updating and placement ownership move.
    UUID rollbackUuid = UUID.randomUUID();
    Universe.saveDetails(
        universe.getUniverseUUID(),
        univ -> {
          univ.getUniverseDetails().placementModificationTaskUuid = rollbackUuid;
          univ.getUniverseDetails().updatingTaskUUID = rollbackUuid;
        });
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertEquals(rollbackUuid, universe.getUniverseDetails().placementModificationTaskUuid);
    assertTrue(universe.getStateTransitionDetails().isRollbackSafe());

    // Cheap hint may still be true; detailed + listing ownership must be false.
    assertTrue(commissioner.canTaskRollback(failedEdit));
    assertFalse(commissioner.canTaskRollbackDetailed(failedEdit));
    assertFalse(listingCanRollback(editCustomerTask, failedEdit, universe));
  }

  @Test
  public void testRollbackEditUniverseNotRollbackable() {
    assertFalse(Commissioner.canTaskTypeRollback(TaskType.RollbackEditUniverse));
  }

  @Test
  public void testRollbackEditUniverseHappyPathAfterFailedExpand() throws InterruptedException {
    doAnswer(
            invocation -> {
              if (NodeManager.NodeCommandType.List.equals(invocation.getArgument(0))) {
                ShellResponse listResponse = new ShellResponse();
                listResponse.message = "";
                return listResponse;
              }
              ShellResponse shellResponse = new ShellResponse();
              shellResponse.code = 100;
              shellResponse.message = "Nope";
              return shellResponse;
            })
        .when(mockNodeManager)
        .nodeCommand(any(), any());
    Universe universe = defaultUniverse;
    int nodesBefore = universe.getUniverseDetails().nodeDetailsSet.size();
    Set<String> beforeNames =
        universe.getNodes().stream().map(NodeDetails::getNodeName).collect(Collectors.toSet());
    factory.globalRuntimeConf().setValue("yb.task.enable_edit_auto_rollback", "false");
    factory.globalRuntimeConf().setValue("yb.task.allow_edit_universe_rollback", "true");
    factory
        .forUniverse(universe)
        .setValue(UniverseConfKeys.enableComprehensivePrechecks.getKey(), "false");
    factory.forUniverse(universe).setValue("yb.checks.node_disk_size.target_usage_percentage", "0");
    UniverseDefinitionTaskParams taskParams = performExpand(universe, false /* move master */);
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
    TaskInfo failedEdit = submitTask(taskParams);
    assertEquals(Failure, failedEdit.getTaskState());
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertTrue(commissioner.canTaskRollbackDetailed(failedEdit));
    assertTrue(universe.getUniverseDetails().nodeDetailsSet.size() > nodesBefore);
    Set<String> addIps =
        universe.getNodes().stream()
            .filter(n -> n.getNodeName() != null && !beforeNames.contains(n.getNodeName()))
            .map(n -> n.cloudInfo == null ? null : n.cloudInfo.private_ip)
            .filter(ip -> ip != null && !ip.isBlank())
            .collect(Collectors.toSet());
    Set<String> beforeIps =
        universe.getNodes().stream()
            .filter(n -> n.getNodeName() != null && beforeNames.contains(n.getNodeName()))
            .map(n -> n.cloudInfo == null ? null : n.cloudInfo.private_ip)
            .filter(ip -> ip != null && !ip.isBlank())
            .collect(Collectors.toSet());

    factory
        .forUniverse(universe)
        .setValue(UniverseConfKeys.verifyClusterStateBeforeTask.getKey(), "true");

    // PLAT-23216: a YBC throttle update while the edit is failed must survive the rollback.
    Map<String, String> throttleFlags = Map.of("max_concurrent_uploads", "8");
    Universe.saveDetails(
        universe.getUniverseUUID(),
        u -> u.getUniverseDetails().getPrimaryCluster().userIntent.ybcFlags = throttleFlags,
        false);

    // Instances were never created (Create failed); List still empty. Stub Destroy/List to succeed
    // for rollback, and report instances present so destroy is attempted for ADD nodes.
    ShellResponse ok = new ShellResponse();
    ok.message = "";
    ShellResponse listWithInstance = new ShellResponse();
    listWithInstance.message = "[{\"id\":\"i-mock\"}]";
    doAnswer(
            invocation -> {
              if (NodeManager.NodeCommandType.List.equals(invocation.getArgument(0))) {
                return listWithInstance;
              }
              return ok;
            })
        .when(mockNodeManager)
        .nodeCommand(any(), any());

    UniverseDefinitionTaskParams rollbackParams =
        Json.fromJson(failedEdit.getTaskParams(), UniverseDefinitionTaskParams.class);
    rollbackParams.setUniverseUUID(universe.getUniverseUUID());
    rollbackParams.expectedUniverseVersion = -1;
    UUID rollbackUuid = commissioner.submit(TaskType.RollbackEditUniverse, rollbackParams);
    TaskInfo rollbackInfo = waitForTask(rollbackUuid);
    assertEquals(Success, rollbackInfo.getTaskState());

    // Destroy ADDs before blacklist clear; swamper rewrite must follow details restore.
    List<TaskType> rollbackTypes =
        rollbackInfo.getSubTasks().stream().map(TaskInfo::getTaskType).collect(Collectors.toList());
    int consistencyIdx = rollbackTypes.indexOf(TaskType.CheckForClusterServers);
    int destroyIdx = rollbackTypes.indexOf(TaskType.AnsibleDestroyServer);
    int blacklistIdx = rollbackTypes.indexOf(TaskType.ModifyBlackList);
    int membershipIdx = rollbackTypes.indexOf(TaskType.ConfirmEditRollbackMembership);
    int restoreIdx = rollbackTypes.indexOf(TaskType.RestoreUniverseDetailsFromDelta);
    int swamperIdx = rollbackTypes.indexOf(TaskType.SwamperTargetsFileUpdate);
    assertTrue(consistencyIdx >= 0);
    assertTrue(destroyIdx > consistencyIdx);
    assertTrue(blacklistIdx > destroyIdx);
    assertTrue(membershipIdx > blacklistIdx);
    assertTrue(restoreIdx > membershipIdx);
    assertTrue(swamperIdx > restoreIdx);
    Set<String> removeIps = privateIpsFromModifyBlackListRemoveNodes(rollbackInfo);
    assertFalse(addIps.isEmpty());
    assertTrue(removeIps.containsAll(addIps));
    assertTrue(removeIps.containsAll(beforeIps));
    // No CR state left after failed edit catch cleanup => no ReleaseCapacityReservation.
    assertFalse(rollbackTypes.contains(TaskType.DeleteCapacityReservation));
    verify(mockSwamperHelper, atLeastOnce()).writeUniverseTargetJson(universe.getUniverseUUID());

    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertEquals(nodesBefore, universe.getUniverseDetails().nodeDetailsSet.size());
    assertEquals(
        throttleFlags, universe.getUniverseDetails().getPrimaryCluster().userIntent.ybcFlags);
    assertTrue(universe.getUniverseDetails().updateSucceeded);
    assertNull(universe.getUniverseDetails().placementModificationTaskUuid);
    assertNull(universe.getStateTransitionDetails());
    verify(mockNodeManager, atLeastOnce())
        .nodeCommand(eq(NodeManager.NodeCommandType.Destroy), any());
  }

  @Test
  public void testRollbackEditUniverseReleasesCapacityReservationBeforeRestore()
      throws InterruptedException {
    doAnswer(
            invocation -> {
              if (NodeManager.NodeCommandType.List.equals(invocation.getArgument(0))) {
                ShellResponse listResponse = new ShellResponse();
                listResponse.message = "";
                return listResponse;
              }
              ShellResponse shellResponse = new ShellResponse();
              shellResponse.code = 100;
              shellResponse.message = "Nope";
              return shellResponse;
            })
        .when(mockNodeManager)
        .nodeCommand(any(), any());
    Universe universe = defaultUniverse;
    int nodesBefore = universe.getUniverseDetails().nodeDetailsSet.size();
    factory.globalRuntimeConf().setValue("yb.task.enable_edit_auto_rollback", "false");
    factory.globalRuntimeConf().setValue("yb.task.allow_edit_universe_rollback", "true");
    factory
        .forUniverse(universe)
        .setValue(UniverseConfKeys.enableComprehensivePrechecks.getKey(), "false");
    factory.forUniverse(universe).setValue("yb.checks.node_disk_size.target_usage_percentage", "0");
    UniverseDefinitionTaskParams taskParams = performExpand(universe, false /* move master */);
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
    TaskInfo failedEdit = submitTask(taskParams);
    assertEquals(Failure, failedEdit.getTaskState());

    ShellResponse ok = new ShellResponse();
    ok.message = "";
    ShellResponse listWithInstance = new ShellResponse();
    listWithInstance.message = "[{\"id\":\"i-mock\"}]";
    doAnswer(
            invocation -> {
              if (NodeManager.NodeCommandType.List.equals(invocation.getArgument(0))) {
                return listWithInstance;
              }
              return ok;
            })
        .when(mockNodeManager)
        .nodeCommand(any(), any());

    // Simulate abort/crash leaving CapacityReservationState after the failed edit.
    UUID providerUuid = defaultProvider.getUuid();
    Universe.saveDetails(
        universe.getUniverseUUID(),
        u -> {
          UniverseDefinitionTaskParams.CapacityReservationState crState =
              new UniverseDefinitionTaskParams.CapacityReservationState();
          crState
              .getAwsReservationInfos()
              .put(providerUuid, new UniverseDefinitionTaskParams.AwsReservationInfo());
          u.getUniverseDetails().setCapacityReservationState(crState);
        });

    UniverseDefinitionTaskParams rollbackParams =
        Json.fromJson(failedEdit.getTaskParams(), UniverseDefinitionTaskParams.class);
    rollbackParams.setUniverseUUID(universe.getUniverseUUID());
    rollbackParams.expectedUniverseVersion = -1;
    UUID rollbackUuid = commissioner.submit(TaskType.RollbackEditUniverse, rollbackParams);
    TaskInfo rollbackInfo = waitForTask(rollbackUuid);
    assertEquals(Success, rollbackInfo.getTaskState());

    List<TaskType> rollbackTypes =
        rollbackInfo.getSubTasks().stream().map(TaskInfo::getTaskType).collect(Collectors.toList());
    int crIdx = rollbackTypes.indexOf(TaskType.DeleteCapacityReservation);
    int restoreIdx = rollbackTypes.indexOf(TaskType.RestoreUniverseDetailsFromDelta);
    assertTrue(crIdx >= 0);
    assertTrue(restoreIdx > crIdx);

    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertEquals(nodesBefore, universe.getUniverseDetails().nodeDetailsSet.size());
    assertNull(universe.getUniverseDetails().getCapacityReservationState());
  }

  @Test
  public void testRollbackEditUniverseIdempotentRetry() throws InterruptedException {
    doAnswer(
            invocation -> {
              if (NodeManager.NodeCommandType.List.equals(invocation.getArgument(0))) {
                ShellResponse listResponse = new ShellResponse();
                listResponse.message = "";
                return listResponse;
              }
              ShellResponse shellResponse = new ShellResponse();
              shellResponse.code = 100;
              shellResponse.message = "Nope";
              return shellResponse;
            })
        .when(mockNodeManager)
        .nodeCommand(any(), any());
    Universe universe = defaultUniverse;
    int nodesBefore = universe.getUniverseDetails().nodeDetailsSet.size();
    factory.globalRuntimeConf().setValue("yb.task.enable_edit_auto_rollback", "false");
    factory.globalRuntimeConf().setValue("yb.task.allow_edit_universe_rollback", "true");
    factory
        .forUniverse(universe)
        .setValue(UniverseConfKeys.enableComprehensivePrechecks.getKey(), "false");
    factory.forUniverse(universe).setValue("yb.checks.node_disk_size.target_usage_percentage", "0");
    UniverseDefinitionTaskParams taskParams = performExpand(universe, false /* move master */);
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
    TaskInfo failedEdit = submitTask(taskParams);
    assertEquals(Failure, failedEdit.getTaskState());

    ShellResponse ok = new ShellResponse();
    ok.message = "";
    // First rollback pass: List empty => skip destroy; restore details. Then retry should also
    // succeed with no instances.
    doAnswer(invocation -> ok).when(mockNodeManager).nodeCommand(any(), any());

    UniverseDefinitionTaskParams rollbackParams =
        Json.fromJson(failedEdit.getTaskParams(), UniverseDefinitionTaskParams.class);
    rollbackParams.setUniverseUUID(universe.getUniverseUUID());
    rollbackParams.expectedUniverseVersion = -1;
    UUID rollbackUuid = commissioner.submit(TaskType.RollbackEditUniverse, rollbackParams);
    assertEquals(Success, waitForTask(rollbackUuid).getTaskState());

    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertEquals(nodesBefore, universe.getUniverseDetails().nodeDetailsSet.size());
    assertNull(universe.getStateTransitionDetails());
  }

  @Test
  public void testRollbackEditUniverseAfterMidProvisionAbort() throws InterruptedException {
    // U1: abort after Create succeeded (at SetupYNP) - still pre-checkpoint.
    Universe universe = defaultUniverse;
    int nodesBefore = universe.getUniverseDetails().nodeDetailsSet.size();
    enableManualEditRollback(universe);
    UniverseDefinitionTaskParams taskParams = performExpand(universe, false /* move master */);
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
    int setupYnpPosition = UNIVERSE_EXPAND_TASK_SEQUENCE.indexOf(TaskType.SetupYNP);
    assertTrue(
        setupYnpPosition > UNIVERSE_EXPAND_TASK_SEQUENCE.indexOf(TaskType.AnsibleCreateServer));
    setAbortPosition(setupYnpPosition);
    try {
      TaskInfo failedEdit = submitTask(taskParams);
      assertEquals(Aborted, failedEdit.getTaskState());
      universe = Universe.getOrBadRequest(universe.getUniverseUUID());
      assertTrue(universe.getStateTransitionDetails().isRollbackSafe());
      assertTrue(commissioner.canTaskRollbackDetailed(failedEdit));
      assertTrue(universe.getUniverseDetails().nodeDetailsSet.size() > nodesBefore);

      stubNodeManagerOkWithInstancesPresent();
      // Abort position was set for EditUniverse (SetupYNP). Clear before rollback so the longer
      // rollback graph (tags/blacklist/destroy/restore) is not aborted by the same position.
      clearAbortOrPausePositions();
      assertEquals(Success, submitRollbackEditUniverse(failedEdit, universe).getTaskState());
      universe = Universe.getOrBadRequest(universe.getUniverseUUID());
      assertEquals(nodesBefore, universe.getUniverseDetails().nodeDetailsSet.size());
      assertNull(universe.getStateTransitionDetails());
      verify(mockNodeManager, atLeastOnce())
          .nodeCommand(eq(NodeManager.NodeCommandType.Destroy), any());
    } finally {
      clearAbortOrPausePositions();
    }
  }

  @Test
  public void testRollbackEditUniverseRemovesAddedTserversFromMaster() throws Exception {
    Universe universe = defaultUniverse;
    Set<String> beforeNames =
        universe.getNodes().stream().map(NodeDetails::getNodeName).collect(Collectors.toSet());
    enableManualEditRollback(universe);
    factory
        .forUniverse(universe)
        .setValue(UniverseConfKeys.ybEditRemoveDeadTservers.getKey(), "true");
    UniverseDefinitionTaskParams taskParams = performExpand(universe, false /* move master */);
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
    setAbortPosition(UNIVERSE_EXPAND_TASK_SEQUENCE.indexOf(TaskType.SetupYNP));
    try {
      TaskInfo failedEdit = submitTask(taskParams);
      assertEquals(Aborted, failedEdit.getTaskState());
      universe = Universe.getOrBadRequest(universe.getUniverseUUID());
      List<ServerInfo> addedTservers = new ArrayList<>();
      for (NodeDetails node : universe.getNodes()) {
        if (!beforeNames.contains(node.getNodeName())) {
          addedTservers.add(
              new ServerInfo(
                  "ts-" + node.getNodeName(), node.cloudInfo.private_ip, 9100, false, ""));
        }
      }
      assertFalse(addedTservers.isEmpty());
      ListTabletServersResponse listResponse = mock(ListTabletServersResponse.class);
      when(listResponse.getTabletServersList()).thenReturn(addedTservers);
      when(mockClient.listTabletServers()).thenReturn(listResponse);
      when(mockClient.removeTabletServer(anyString()))
          .thenReturn(new RemoveTabletServerResponse(0, ""));
      stubNodeManagerOkWithInstancesPresent();
      clearAbortOrPausePositions();

      TaskInfo rollbackInfo = submitRollbackEditUniverse(failedEdit, universe);

      assertEquals(Success, rollbackInfo.getTaskState());
      List<TaskType> types =
          rollbackInfo.getSubTasks().stream()
              .sorted(Comparator.comparing(TaskInfo::getPosition))
              .map(TaskInfo::getTaskType)
              .collect(Collectors.toList());
      int removeIdx = types.indexOf(TaskType.RemoveTabletServers);
      assertTrue(removeIdx > types.indexOf(TaskType.AnsibleDestroyServer));
      assertTrue(removeIdx < types.lastIndexOf(TaskType.ModifyBlackList));
      for (ServerInfo tserver : addedTservers) {
        verify(mockClient).removeTabletServer(tserver.getUuid());
      }
    } finally {
      clearAbortOrPausePositions();
    }
  }

  @Test
  public void testShrinkRemovesTserversFromMaster() throws Exception {
    Universe universe = defaultUniverse;
    factory
        .forUniverse(universe)
        .setValue(UniverseConfKeys.ybEditRemoveDeadTservers.getKey(), "true");
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
    factory.forUniverse(universe).setValue("yb.checks.node_disk_size.target_usage_percentage", "0");
    UniverseDefinitionTaskParams taskParams = performShrink(universe);
    List<ServerInfo> removedTservers = new ArrayList<>();
    for (NodeDetails node : taskParams.nodeDetailsSet) {
      if (node.state == NodeState.ToBeRemoved) {
        removedTservers.add(
            new ServerInfo("ts-" + node.getNodeName(), node.cloudInfo.private_ip, 9100, false, ""));
      }
    }
    assertFalse(removedTservers.isEmpty());
    ListTabletServersResponse listResponse = mock(ListTabletServersResponse.class);
    when(listResponse.getTabletServersList()).thenReturn(removedTservers);
    // For the heartbeat wait, which counts entries.
    when(listResponse.getTabletServersCount()).thenReturn(taskParams.nodeDetailsSet.size());
    when(mockClient.listTabletServers()).thenReturn(listResponse);
    when(mockClient.removeTabletServer(anyString()))
        .thenReturn(new RemoveTabletServerResponse(0, ""));
    NodeDetails liveNode =
        taskParams.nodeDetailsSet.stream()
            .filter(n -> n.state != NodeState.ToBeRemoved)
            .findFirst()
            .get();
    setDumpEntitiesMock(universe, "", false);
    when(mockClient.getLeaderMasterHostAndPort())
        .thenReturn(HostAndPort.fromHost(liveNode.cloudInfo.private_ip));

    TaskInfo taskInfo = submitTask(taskParams);

    assertEquals(Success, taskInfo.getTaskState());
    for (ServerInfo tserver : removedTservers) {
      verify(mockClient).removeTabletServer(tserver.getUuid());
    }
  }

  @Test
  public void testRollbackEditUniverseAfterPartialCreateFailure() throws InterruptedException {
    // U4: some Creates succeed, one fails - manual rollback destroys surviving ADD instances.
    ShellResponse bad = new ShellResponse();
    bad.code = 100;
    bad.message = "Nope";
    ShellResponse ok = new ShellResponse();
    ok.message = "";
    AtomicInteger createCount = new AtomicInteger();
    doAnswer(
            invocation -> {
              if (NodeManager.NodeCommandType.Create.equals(invocation.getArgument(0))) {
                // Fail the second ADD create so the first ADD may have succeeded.
                if (createCount.incrementAndGet() >= 2) {
                  return bad;
                }
              }
              return ok;
            })
        .when(mockNodeManager)
        .nodeCommand(any(), any());

    Universe universe = defaultUniverse;
    int nodesBefore = universe.getUniverseDetails().nodeDetailsSet.size();
    enableManualEditRollback(universe);
    UniverseDefinitionTaskParams taskParams = performExpand(universe, false /* move master */);
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
    TaskInfo failedEdit = submitTask(taskParams);
    assertEquals(Failure, failedEdit.getTaskState());
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertTrue(universe.getStateTransitionDetails().isRollbackSafe());
    assertTrue(commissioner.canTaskRollbackDetailed(failedEdit));
    // Auto-rollback would refuse after partial Create; manual path must still be eligible.
    assertFalse(universe.getUniverseDetails().autoRollbackPerformed);
    assertTrue(universe.getUniverseDetails().nodeDetailsSet.size() > nodesBefore);

    clearInvocations(mockNodeManager);
    stubNodeManagerOkWithInstancesPresent();
    assertEquals(Success, submitRollbackEditUniverse(failedEdit, universe).getTaskState());
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertEquals(nodesBefore, universe.getUniverseDetails().nodeDetailsSet.size());
    assertNull(universe.getStateTransitionDetails());
    verify(mockNodeManager, atLeastOnce())
        .nodeCommand(eq(NodeManager.NodeCommandType.Destroy), any());
  }

  @Test
  public void testDedicatedNodesChangeKeepsPerAZTserverGFlags() throws Exception {
    when(mockClient.getLeaderBlacklistCompletion())
        .thenReturn(new GetLoadMovePercentResponse(0, "", 100.0, 0, 0, null));
    when(mockClient.isServerReady(any(HostAndPort.class), anyBoolean()))
        .thenReturn(new IsServerReadyResponse(0, "", null, 0, 0));
    Universe universe = defaultUniverse;
    UUID azUuid = universe.getNodes().iterator().next().azUuid;
    universe =
        Universe.saveDetails(
            universe.getUniverseUUID(),
            u -> {
              UniverseDefinitionTaskParams.UserIntent userIntent =
                  u.getUniverseDetails().getPrimaryCluster().userIntent;
              SpecificGFlags specificGFlags =
                  SpecificGFlags.construct(userIntent.masterGFlags, userIntent.tserverGFlags);
              specificGFlags.setPerAZ(
                  Map.of(
                      azUuid,
                      new SpecificGFlags.PerProcessFlags(
                          Map.of(
                              UniverseTaskBase.ServerType.TSERVER,
                              Map.of("log_min_seconds_to_retain", "1234")))));
              userIntent.specificGFlags = specificGFlags;
            });
    Set<String> tserverNames =
        universe.getNodes().stream()
            .filter(n -> n.isTserver)
            .map(n -> n.nodeName)
            .collect(Collectors.toSet());

    UniverseDefinitionTaskParams taskParams = new UniverseDefinitionTaskParams();
    taskParams.setUniverseUUID(universe.getUniverseUUID());
    taskParams.expectedUniverseVersion = -1;
    taskParams.nodePrefix = universe.getUniverseDetails().nodePrefix;
    taskParams.nodeDetailsSet = universe.getUniverseDetails().nodeDetailsSet;
    taskParams.clusters = universe.getUniverseDetails().clusters;
    taskParams.creatingUser = defaultUser;
    Cluster primaryCluster = taskParams.getPrimaryCluster();
    ApiUtils.configureDedicatedMasterFields(primaryCluster.userIntent);
    PlacementInfoUtil.updateUniverseDefinition(
        taskParams, defaultCustomer.getId(), primaryCluster.uuid, EDIT);
    updateIPs(taskParams);
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");

    TaskInfo taskInfo = submitTask(taskParams);
    assertEquals(Success, taskInfo.getTaskState());

    List<TaskInfo> tserverRestartConfigs =
        taskInfo.getSubTasks().stream()
            .filter(t -> t.getTaskType() == TaskType.AnsibleConfigureServers)
            .filter(t -> t.getSubTaskGroupType() == SubTaskGroupType.UpdatingGFlags)
            .filter(t -> !t.getTaskParams().get("updateMasterAddrsOnly").asBoolean())
            .filter(
                t ->
                    t.getTaskParams()
                        .get("properties")
                        .get("processType")
                        .asText()
                        .equals(UniverseTaskBase.ServerType.TSERVER.toString()))
            .filter(t -> tserverNames.contains(t.getTaskParams().get("nodeName").asText()))
            .collect(Collectors.toList());
    assertEquals(tserverNames.size(), tserverRestartConfigs.size());
    for (TaskInfo configTask : tserverRestartConfigs) {
      Map<String, String> gflags =
          Json.fromJson(configTask.getTaskParams().get("gflags"), Map.class);
      assertEquals("bar", gflags.get("foo"));
      assertEquals("1234", gflags.get("log_min_seconds_to_retain"));
    }
  }

  @Test
  public void testCanTaskRollbackFalseWhenDedicatedNodesChanged() throws InterruptedException {
    // Match auto-rollback: dedicatedNodes flips rewrite Live tserver gflags before the checkpoint.
    doAnswer(
            invocation -> {
              if (NodeManager.NodeCommandType.List.equals(invocation.getArgument(0))) {
                ShellResponse listResponse = new ShellResponse();
                listResponse.message = "";
                return listResponse;
              }
              ShellResponse shellResponse = new ShellResponse();
              shellResponse.code = 100;
              shellResponse.message = "Nope";
              return shellResponse;
            })
        .when(mockNodeManager)
        .nodeCommand(any(), any());
    Universe universe = defaultUniverse;
    enableManualEditRollback(universe);
    UniverseDefinitionTaskParams taskParams = performExpand(universe, false /* move master */);
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
    TaskInfo failedEdit = submitTask(taskParams);
    assertEquals(Failure, failedEdit.getTaskState());
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertTrue(commissioner.canTaskRollbackDetailed(failedEdit));

    Universe.saveDetails(
        universe.getUniverseUUID(),
        u -> {
          StateTransitionDetails details = u.getStateTransitionDetails();
          UniverseDefinitionTaskParams before = details.getBeforeUniverseDetails();
          UniverseDefinitionTaskParams target = details.getTargetUniverseDetails();
          target.getPrimaryCluster().userIntent.dedicatedNodes =
              !before.getPrimaryCluster().userIntent.dedicatedNodes;
          JsonNode delta =
              DeltaEvaluator.buildDeltaJsonTree(before, target, new NodeDetailsArrayComparator());
          u.setStateTransitionDetails(new StateTransitionDetails(true /* rollbackSafe */, delta));
        });
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertTrue(universe.getStateTransitionDetails().isDedicatedNodesChanged());
    assertTrue(universe.getStateTransitionDetails().isRollbackSafe());
    assertFalse(commissioner.canTaskRollbackDetailed(failedEdit));

    TaskInfo rollbackInfo = submitRollbackEditUniverse(failedEdit, universe);
    assertEquals(Failure, rollbackInfo.getTaskState());
  }

  @Test
  public void testRollbackEditUniverseRejectedWhenUnsafe() throws InterruptedException {
    // U5: past MarkRollbackUnsafe - submit RollbackEditUniverse and expect BAD_REQUEST failure.
    // Failure now happens post-lock in createPrecheckTasks; unlock must leave the universe clean.
    Universe universe = defaultUniverse;
    enableManualEditRollback(universe);
    UniverseDefinitionTaskParams taskParams = performExpand(universe, false /* move master */);
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
    int markRollbackUnsafePosition =
        UNIVERSE_EXPAND_TASK_SEQUENCE.indexOf(TaskType.MarkRollbackUnsafe);
    setAbortPosition(markRollbackUnsafePosition + 1);
    try {
      TaskInfo failedEdit = submitTask(taskParams);
      assertEquals(Aborted, failedEdit.getTaskState());
      universe = Universe.getOrBadRequest(universe.getUniverseUUID());
      assertFalse(universe.getStateTransitionDetails().isRollbackSafe());
      assertTrue(commissioner.canTaskRollback(failedEdit));
      assertFalse(commissioner.canTaskRollbackDetailed(failedEdit));

      TaskInfo rollbackInfo = submitRollbackEditUniverse(failedEdit, universe);
      assertEquals(Failure, rollbackInfo.getTaskState());
      assertThat(rollbackInfo.getErrorMessage(), containsString("rollback checkpoint was crossed"));
      universe = Universe.getOrBadRequest(universe.getUniverseUUID());
      // Unlock-on-precheck-failure must not wipe the failed edit's ownership or delta.
      assertFalse(universe.getUniverseDetails().updateInProgress);
      assertEquals(
          failedEdit.getUuid(), universe.getUniverseDetails().placementModificationTaskUuid);
      assertNotNull(universe.getStateTransitionDetails());
      assertFalse(universe.getStateTransitionDetails().isRollbackSafe());
    } finally {
      clearAbortOrPausePositions();
    }
  }

  @Test
  public void testRollbackEditUniverseRejectedWhenDeltaMissing() throws InterruptedException {
    // Missing delta after a failed expand - createPrecheckTasks must reject and unlock cleanly.
    doAnswer(
            invocation -> {
              if (NodeManager.NodeCommandType.List.equals(invocation.getArgument(0))) {
                ShellResponse listResponse = new ShellResponse();
                listResponse.message = "";
                return listResponse;
              }
              ShellResponse shellResponse = new ShellResponse();
              shellResponse.code = 100;
              shellResponse.message = "Nope";
              return shellResponse;
            })
        .when(mockNodeManager)
        .nodeCommand(any(), any());

    Universe universe = defaultUniverse;
    enableManualEditRollback(universe);
    UniverseDefinitionTaskParams taskParams = performExpand(universe, false /* move master */);
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
    TaskInfo failedEdit = submitTask(taskParams);
    assertEquals(Failure, failedEdit.getTaskState());
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertTrue(universe.getStateTransitionDetails().isRollbackSafe());

    Universe.saveDetails(universe.getUniverseUUID(), univ -> univ.setStateTransitionDetails(null));

    TaskInfo rollbackInfo = submitRollbackEditUniverse(failedEdit, universe);
    assertEquals(Failure, rollbackInfo.getTaskState());
    assertThat(rollbackInfo.getErrorMessage(), containsString("delta is missing"));
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertFalse(universe.getUniverseDetails().updateInProgress);
    assertEquals(failedEdit.getUuid(), universe.getUniverseDetails().placementModificationTaskUuid);
    assertNull(universe.getStateTransitionDetails());
  }

  @Test
  public void testRollbackEditUniverseRejectedWithoutBeforeTopology() throws InterruptedException {
    // PLAT-23215: with no before nodes every node would count as added. The precheck must refuse
    // before anything is stopped or destroyed.
    doAnswer(
            invocation -> {
              ShellResponse response = new ShellResponse();
              response.message = "";
              if (!NodeManager.NodeCommandType.List.equals(invocation.getArgument(0))) {
                response.code = 100;
                response.message = "Nope";
              }
              return response;
            })
        .when(mockNodeManager)
        .nodeCommand(any(), any());
    Universe universe = defaultUniverse;
    enableManualEditRollback(universe);
    UniverseDefinitionTaskParams taskParams = performExpand(universe, false /* move master */);
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
    TaskInfo failedEdit = submitTask(taskParams);
    assertEquals(Failure, failedEdit.getTaskState());
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    int nodes = universe.getNodes().size();
    UniverseDefinitionTaskParams current =
        Json.fromJson(
            Json.toJson(universe.getUniverseDetails()), UniverseDefinitionTaskParams.class);
    UniverseDefinitionTaskParams emptyBefore =
        Json.fromJson(
            Json.toJson(universe.getUniverseDetails()), UniverseDefinitionTaskParams.class);
    emptyBefore.nodeDetailsSet = new HashSet<>();
    JsonNode delta = DeltaEvaluator.buildDeltaJsonTree(emptyBefore, current);
    Universe.saveDetails(
        universe.getUniverseUUID(),
        u -> u.setStateTransitionDetails(new StateTransitionDetails(true, delta)));

    stubNodeManagerOkWithInstancesPresent();
    TaskInfo rollbackInfo = submitRollbackEditUniverse(failedEdit, universe);
    assertEquals(Failure, rollbackInfo.getTaskState());
    assertThat(rollbackInfo.getErrorMessage(), containsString("no before topology"));
    assertTrue(
        rollbackInfo.getSubTasks().stream()
            .noneMatch(
                t ->
                    t.getTaskType() == TaskType.AnsibleDestroyServer
                        || t.getTaskType() == TaskType.AnsibleClusterServerCtl));
    assertEquals(nodes, Universe.getOrBadRequest(universe.getUniverseUUID()).getNodes().size());
  }

  @Test
  public void testRollbackEditUniverseRunOnlyPrechecksSafe() throws InterruptedException {
    // Precheck-only on a rollback-safe universe must succeed without destroying nodes.
    doAnswer(
            invocation -> {
              if (NodeManager.NodeCommandType.List.equals(invocation.getArgument(0))) {
                ShellResponse listResponse = new ShellResponse();
                listResponse.message = "";
                return listResponse;
              }
              ShellResponse shellResponse = new ShellResponse();
              shellResponse.code = 100;
              shellResponse.message = "Nope";
              return shellResponse;
            })
        .when(mockNodeManager)
        .nodeCommand(any(), any());

    Universe universe = defaultUniverse;
    enableManualEditRollback(universe);
    UniverseDefinitionTaskParams taskParams = performExpand(universe, false /* move master */);
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
    TaskInfo failedEdit = submitTask(taskParams);
    assertEquals(Failure, failedEdit.getTaskState());
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertTrue(universe.getStateTransitionDetails().isRollbackSafe());

    clearInvocations(mockNodeManager);
    stubNodeManagerOkWithInstancesPresent();
    UniverseDefinitionTaskParams precheckParams =
        Json.fromJson(failedEdit.getTaskParams(), UniverseDefinitionTaskParams.class);
    precheckParams.setUniverseUUID(universe.getUniverseUUID());
    precheckParams.expectedUniverseVersion = -1;
    precheckParams.setRunOnlyPrechecks(true);
    TaskInfo precheckInfo =
        waitForTask(commissioner.submit(TaskType.RollbackEditUniverse, precheckParams));
    assertEquals(Success, precheckInfo.getTaskState());
    verify(mockNodeManager, never()).nodeCommand(eq(NodeManager.NodeCommandType.Destroy), any());
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    // Precheck-only must not restore details or clear the failed-edit delta.
    assertNotNull(universe.getStateTransitionDetails());
    assertTrue(universe.getStateTransitionDetails().isRollbackSafe());
  }

  @Test
  public void testRollbackEditUniverseRunOnlyPrechecksUnsafe() throws InterruptedException {
    // Precheck-only must still reject when the rollback checkpoint was crossed.
    Universe universe = defaultUniverse;
    enableManualEditRollback(universe);
    UniverseDefinitionTaskParams taskParams = performExpand(universe, false /* move master */);
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
    int markRollbackUnsafePosition =
        UNIVERSE_EXPAND_TASK_SEQUENCE.indexOf(TaskType.MarkRollbackUnsafe);
    setAbortPosition(markRollbackUnsafePosition + 1);
    try {
      TaskInfo failedEdit = submitTask(taskParams);
      assertEquals(Aborted, failedEdit.getTaskState());
      universe = Universe.getOrBadRequest(universe.getUniverseUUID());
      assertFalse(universe.getStateTransitionDetails().isRollbackSafe());

      UniverseDefinitionTaskParams precheckParams =
          Json.fromJson(failedEdit.getTaskParams(), UniverseDefinitionTaskParams.class);
      precheckParams.setUniverseUUID(universe.getUniverseUUID());
      precheckParams.expectedUniverseVersion = -1;
      precheckParams.setRunOnlyPrechecks(true);
      TaskInfo precheckInfo =
          waitForTask(commissioner.submit(TaskType.RollbackEditUniverse, precheckParams));
      assertEquals(Failure, precheckInfo.getTaskState());
      assertThat(precheckInfo.getErrorMessage(), containsString("rollback checkpoint was crossed"));
      universe = Universe.getOrBadRequest(universe.getUniverseUUID());
      assertFalse(universe.getUniverseDetails().updateInProgress);
      assertNotNull(universe.getStateTransitionDetails());
      assertFalse(universe.getStateTransitionDetails().isRollbackSafe());
    } finally {
      clearAbortOrPausePositions();
    }
  }

  @Test
  public void testRollbackEditUniverseAfterWaitForServerAbort() throws InterruptedException {
    // U2: abort at WaitForServer on new nodes - still before MarkRollbackUnsafe.
    // Live tservers include ADD IPs (still ToBeAdded in YBA); CCC must skip those names.
    Universe universe = defaultUniverse;
    int nodesBefore = universe.getUniverseDetails().nodeDetailsSet.size();
    enableManualEditRollback(universe);
    factory
        .forUniverse(universe)
        .setValue(UniverseConfKeys.verifyClusterStateBeforeTask.getKey(), "true");
    UniverseDefinitionTaskParams taskParams = performExpand(universe, false /* move master */);
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
    int waitForServerPosition = UNIVERSE_EXPAND_TASK_SEQUENCE.indexOf(TaskType.WaitForServer);
    int markUnsafePosition = UNIVERSE_EXPAND_TASK_SEQUENCE.indexOf(TaskType.MarkRollbackUnsafe);
    assertTrue(waitForServerPosition > 0 && waitForServerPosition < markUnsafePosition);
    setAbortPosition(waitForServerPosition);
    try {
      TaskInfo failedEdit = submitTask(taskParams);
      assertEquals(Aborted, failedEdit.getTaskState());
      universe = Universe.getOrBadRequest(universe.getUniverseUUID());
      assertTrue(universe.getStateTransitionDetails().isRollbackSafe());
      assertTrue(commissioner.canTaskRollbackDetailed(failedEdit));
      assertTrue(universe.getUniverseDetails().nodeDetailsSet.size() > nodesBefore);

      // Master still reports ADD tservers (not in Live-before). Use ADD IPs only so CCC must
      // skip those names, while membership still matches Live-before + destroyedNodeIps.
      // Full mid-edit setMockLiveTabletServers would also report remapped survivor IPs that
      // differ from before (test UpdateNodeInfo artifact) and fail ConfirmEditRollbackMembership.
      try {
        Set<String> beforeNames =
            universe.getStateTransitionDetails().getBeforeUniverseDetails().nodeDetailsSet.stream()
                .map(NodeDetails::getNodeName)
                .filter(Objects::nonNull)
                .collect(Collectors.toSet());
        ListLiveTabletServersResponse liveTs = mock(ListLiveTabletServersResponse.class);
        List<org.yb.util.TabletServerInfo> addServers = new ArrayList<>();
        for (NodeDetails n : universe.getNodes()) {
          if (n.getNodeName() == null
              || beforeNames.contains(n.getNodeName())
              || n.cloudInfo == null
              || n.cloudInfo.private_ip == null) {
            continue;
          }
          org.yb.util.TabletServerInfo info = new org.yb.util.TabletServerInfo();
          info.setPrivateRpcAddress(
              HostAndPort.fromParts(n.cloudInfo.private_ip, n.tserverRpcPort));
          addServers.add(info);
        }
        assertFalse("expected ADD nodes with IPs after WaitForServer", addServers.isEmpty());
        lenient().when(liveTs.getTabletServers()).thenReturn(addServers);
        lenient().when(mockClient.listLiveTabletServers()).thenReturn(liveTs);
      } catch (Exception e) {
        fail(e.getMessage());
      }

      stubNodeManagerOkWithInstancesPresent();
      clearAbortOrPausePositions();
      TaskInfo rollbackInfo = submitRollbackEditUniverse(failedEdit, universe);
      assertEquals(Success, rollbackInfo.getTaskState());
      List<TaskType> rollbackTypes =
          rollbackInfo.getSubTasks().stream()
              .map(TaskInfo::getTaskType)
              .collect(Collectors.toList());
      assertTrue(rollbackTypes.contains(TaskType.CheckForClusterServers));
      assertTrue(rollbackTypes.contains(TaskType.ConfirmEditRollbackMembership));
      universe = Universe.getOrBadRequest(universe.getUniverseUUID());
      assertEquals(nodesBefore, universe.getUniverseDetails().nodeDetailsSet.size());
      assertNull(universe.getStateTransitionDetails());
    } finally {
      clearAbortOrPausePositions();
    }
  }

  @Test
  public void testRollbackEditUniverseWithSecondaryIps() throws InterruptedException {
    Universe universe = defaultUniverse;
    int nodesBefore = universe.getUniverseDetails().nodeDetailsSet.size();
    TaskInfo failedEdit = abortExpandWithSecondaryIps(universe);
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    mockDualNicMembership(universe, Collections.emptySet());

    TaskInfo rollbackInfo = submitRollbackEditUniverse(failedEdit, universe);
    TaskInfo membership = getSubTask(rollbackInfo, TaskType.ConfirmEditRollbackMembership);
    assertEquals(membership.getErrorMessage(), Success, membership.getTaskState());
    assertEquals(Success, rollbackInfo.getTaskState());
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertEquals(nodesBefore, universe.getUniverseDetails().nodeDetailsSet.size());
    assertNull(universe.getStateTransitionDetails());
  }

  @Test
  public void testRollbackEditUniverseRejectsUnknownSecondaryIp() throws InterruptedException {
    Universe universe = defaultUniverse;
    TaskInfo failedEdit = abortExpandWithSecondaryIps(universe);
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    String unknownIp = "203.0.113.99";
    mockDualNicMembership(universe, Set.of(unknownIp));

    TaskInfo rollbackInfo = submitRollbackEditUniverse(failedEdit, universe);
    assertEquals(Failure, rollbackInfo.getTaskState());
    TaskInfo membership = getSubTask(rollbackInfo, TaskType.ConfirmEditRollbackMembership);
    assertEquals(Failure, membership.getTaskState());
    // Only the unknown server is flagged; secondary IPs of Live-before and ADD nodes are allowed.
    assertThat(
        membership.getErrorMessage(), containsString("unexpected servers [\"" + unknownIp + "\"]"));
  }

  @Test
  public void testRollbackEditUniverseAfterModifyBlackListAbort() throws InterruptedException {
    // U3: abort at first ModifyBlackList (new-node blacklist) - still pre-checkpoint.
    // Rollback clears orphaned server_blacklist for Live survivors and ADD nodes.
    Universe universe = defaultUniverse;
    int nodesBefore = universe.getUniverseDetails().nodeDetailsSet.size();
    Set<String> beforeNames =
        universe.getNodes().stream().map(NodeDetails::getNodeName).collect(Collectors.toSet());
    enableManualEditRollback(universe);
    UniverseDefinitionTaskParams taskParams = performExpand(universe, false /* move master */);
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
    int modifyBlackListPosition = UNIVERSE_EXPAND_TASK_SEQUENCE.indexOf(TaskType.ModifyBlackList);
    int markUnsafePosition = UNIVERSE_EXPAND_TASK_SEQUENCE.indexOf(TaskType.MarkRollbackUnsafe);
    assertTrue(modifyBlackListPosition > 0 && modifyBlackListPosition < markUnsafePosition);
    setAbortPosition(modifyBlackListPosition);
    try {
      TaskInfo failedEdit = submitTask(taskParams);
      assertEquals(Aborted, failedEdit.getTaskState());
      universe = Universe.getOrBadRequest(universe.getUniverseUUID());
      assertTrue(universe.getStateTransitionDetails().isRollbackSafe());
      assertTrue(commissioner.canTaskRollbackDetailed(failedEdit));
      Set<String> addIps =
          universe.getNodes().stream()
              .filter(n -> n.getNodeName() != null && !beforeNames.contains(n.getNodeName()))
              .map(n -> n.cloudInfo == null ? null : n.cloudInfo.private_ip)
              .filter(ip -> ip != null && !ip.isBlank())
              .collect(Collectors.toSet());
      Set<String> beforeIps =
          universe.getNodes().stream()
              .filter(n -> n.getNodeName() != null && beforeNames.contains(n.getNodeName()))
              .map(n -> n.cloudInfo == null ? null : n.cloudInfo.private_ip)
              .filter(ip -> ip != null && !ip.isBlank())
              .collect(Collectors.toSet());
      assertFalse(addIps.isEmpty());

      stubNodeManagerOkWithInstancesPresent();
      clearAbortOrPausePositions();
      clearInvocations(mockClient);
      TaskInfo rollbackInfo = submitRollbackEditUniverse(failedEdit, universe);
      assertEquals(Success, rollbackInfo.getTaskState());
      Set<String> removeIps = privateIpsFromModifyBlackListRemoveNodes(rollbackInfo);
      assertTrue(removeIps.containsAll(addIps));
      assertTrue(removeIps.containsAll(beforeIps));
      try {
        // Precheck reads config; clear-blacklist path updates master cluster config.
        verify(mockClient, atLeastOnce()).getMasterClusterConfig();
        verify(mockClient, atLeastOnce()).changeMasterClusterConfig(any());
      } catch (Exception e) {
        fail(e.getMessage());
      }
      universe = Universe.getOrBadRequest(universe.getUniverseUUID());
      assertEquals(nodesBefore, universe.getUniverseDetails().nodeDetailsSet.size());
      assertNull(universe.getStateTransitionDetails());
    } finally {
      clearAbortOrPausePositions();
    }
  }

  @Test
  public void testRollbackEditUniverseRejectedAfterBlacklistSwapAbort()
      throws InterruptedException {
    // Unblacklisting ADDs is past MarkRollbackUnsafe; abort at the swap and expect rejection.
    Universe universe = defaultUniverse;
    enableManualEditRollback(universe);
    UniverseDefinitionTaskParams taskParams = performExpand(universe, false /* move master */);
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
    int swapBlackListPosition = UNIVERSE_EXPAND_TASK_SEQUENCE.lastIndexOf(TaskType.ModifyBlackList);
    int markUnsafePosition = UNIVERSE_EXPAND_TASK_SEQUENCE.indexOf(TaskType.MarkRollbackUnsafe);
    assertTrue(markUnsafePosition > 0 && markUnsafePosition < swapBlackListPosition);
    setAbortPosition(swapBlackListPosition + 1);
    try {
      TaskInfo failedEdit = submitTask(taskParams);
      assertEquals(Aborted, failedEdit.getTaskState());
      universe = Universe.getOrBadRequest(universe.getUniverseUUID());
      assertFalse(universe.getStateTransitionDetails().isRollbackSafe());
      assertTrue(commissioner.canTaskRollback(failedEdit));
      assertFalse(commissioner.canTaskRollbackDetailed(failedEdit));

      TaskInfo rollbackInfo = submitRollbackEditUniverse(failedEdit, universe);
      assertEquals(Failure, rollbackInfo.getTaskState());
      assertThat(rollbackInfo.getErrorMessage(), containsString("rollback checkpoint was crossed"));
      universe = Universe.getOrBadRequest(universe.getUniverseUUID());
      assertFalse(universe.getUniverseDetails().updateInProgress);
      assertEquals(
          failedEdit.getUuid(), universe.getUniverseDetails().placementModificationTaskUuid);
      assertNotNull(universe.getStateTransitionDetails());
      assertFalse(universe.getStateTransitionDetails().isRollbackSafe());
    } finally {
      clearAbortOrPausePositions();
    }
  }

  @Test
  public void testRollbackEditUniverseRetryAfterDestroyFailure() throws InterruptedException {
    // U6: abort after Destroy (before Restore); retry restores details (idempotent).
    doAnswer(
            invocation -> {
              if (NodeManager.NodeCommandType.List.equals(invocation.getArgument(0))) {
                ShellResponse listResponse = new ShellResponse();
                listResponse.message = "";
                return listResponse;
              }
              ShellResponse shellResponse = new ShellResponse();
              shellResponse.code = 100;
              shellResponse.message = "Nope";
              return shellResponse;
            })
        .when(mockNodeManager)
        .nodeCommand(any(), any());

    Universe universe = defaultUniverse;
    int nodesBefore = universe.getUniverseDetails().nodeDetailsSet.size();
    enableManualEditRollback(universe);
    UniverseDefinitionTaskParams taskParams = performExpand(universe, false /* move master */);
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
    TaskInfo failedEdit = submitTask(taskParams);
    assertEquals(Failure, failedEdit.getTaskState());
    assertTrue(commissioner.canTaskRollbackDetailed(failedEdit));

    stubNodeManagerOkWithInstancesPresent();
    UniverseDefinitionTaskParams rollbackParams =
        Json.fromJson(failedEdit.getTaskParams(), UniverseDefinitionTaskParams.class);
    rollbackParams.setUniverseUUID(universe.getUniverseUUID());
    rollbackParams.expectedUniverseVersion = -1;
    // Rollback subtask positions (no tag revert): ConsistencyCheck=0, Freeze=1, SetNodeState=2,
    // Destroy=3, MarkUniverseForHealthScriptReUpload=4. The blacklist clear, membership check and
    // restore come after it.
    setAbortPosition(4);
    UUID rollbackUuid;
    try {
      rollbackUuid = commissioner.submit(TaskType.RollbackEditUniverse, rollbackParams);
      CustomerTask.create(
          defaultCustomer,
          universe.getUniverseUUID(),
          rollbackUuid,
          CustomerTask.TargetType.Universe,
          CustomerTask.TaskType.RollbackEditUniverse,
          universe.getName());
      assertEquals(Aborted, waitForTask(rollbackUuid).getTaskState());
      universe = Universe.getOrBadRequest(universe.getUniverseUUID());
      assertNotNull(universe.getStateTransitionDetails());
      assertTrue(universe.getStateTransitionDetails().isRollbackSafe());
    } finally {
      clearAbortOrPausePositions();
    }

    CustomerTask retryTask =
        customerTaskManager.retryCustomerTask(defaultCustomer.getUuid(), rollbackUuid);
    assertEquals(Success, waitForTask(retryTask.getTaskUUID()).getTaskState());
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertEquals(nodesBefore, universe.getUniverseDetails().nodeDetailsSet.size());
    assertNull(universe.getStateTransitionDetails());
  }

  @Test
  public void testRollbackEditUniverseRetryClearsBlacklistOfAlreadyDestroyedNodes()
      throws InterruptedException {
    doAnswer(
            invocation -> {
              if (NodeManager.NodeCommandType.List.equals(invocation.getArgument(0))) {
                ShellResponse listResponse = new ShellResponse();
                listResponse.message = "";
                return listResponse;
              }
              ShellResponse shellResponse = new ShellResponse();
              shellResponse.code = 100;
              shellResponse.message = "Nope";
              return shellResponse;
            })
        .when(mockNodeManager)
        .nodeCommand(any(), any());

    Universe universe = defaultUniverse;
    Set<String> beforeNames =
        universe.getNodes().stream().map(NodeDetails::getNodeName).collect(Collectors.toSet());
    enableManualEditRollback(universe);
    UniverseDefinitionTaskParams taskParams = performExpand(universe, false /* move master */);
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
    TaskInfo failedEdit = submitTask(taskParams);
    assertEquals(Failure, failedEdit.getTaskState());
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    Set<String> addedNames =
        universe.getNodes().stream()
            .map(NodeDetails::getNodeName)
            .filter(name -> name != null && !beforeNames.contains(name))
            .collect(Collectors.toSet());
    Set<String> addIps =
        universe.getNodes().stream()
            .filter(n -> addedNames.contains(n.getNodeName()))
            .map(n -> n.cloudInfo == null ? null : n.cloudInfo.private_ip)
            .filter(ip -> ip != null && !ip.isBlank())
            .collect(Collectors.toSet());
    assertFalse(addedNames.isEmpty());
    assertFalse(addIps.isEmpty());

    stubNodeManagerOkWithInstancesPresent();
    UniverseDefinitionTaskParams rollbackParams =
        Json.fromJson(failedEdit.getTaskParams(), UniverseDefinitionTaskParams.class);
    rollbackParams.setUniverseUUID(universe.getUniverseUUID());
    rollbackParams.expectedUniverseVersion = -1;
    // Abort after the ADD nodes are destroyed and before ModifyBlackList clears their IPs.
    setAbortPosition(5);
    UUID rollbackUuid;
    try {
      rollbackUuid = commissioner.submit(TaskType.RollbackEditUniverse, rollbackParams);
      CustomerTask.create(
          defaultCustomer,
          universe.getUniverseUUID(),
          rollbackUuid,
          CustomerTask.TargetType.Universe,
          CustomerTask.TaskType.RollbackEditUniverse,
          universe.getName());
      TaskInfo aborted = waitForTask(rollbackUuid);
      String sequence =
          aborted.getSubTasks().stream()
              .map(t -> t.getTaskType() + ":" + t.getTaskState())
              .collect(Collectors.joining(", "));
      assertEquals(sequence, Aborted, aborted.getTaskState());
      assertTrue(
          sequence,
          aborted.getSubTasks().stream()
              .anyMatch(
                  t ->
                      t.getTaskType() == TaskType.AnsibleDestroyServer
                          && t.getTaskState() == Success));
      assertTrue(
          sequence,
          aborted.getSubTasks().stream()
              .noneMatch(
                  t -> t.getTaskType() == TaskType.ModifyBlackList && t.getTaskState() == Success));
    } finally {
      clearAbortOrPausePositions();
    }
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertTrue(
        "ADD nodes should be gone from the universe details after destroy",
        universe.getNodes().stream().noneMatch(n -> addedNames.contains(n.getNodeName())));

    CustomerTask retryTask =
        customerTaskManager.retryCustomerTask(defaultCustomer.getUuid(), rollbackUuid);
    TaskInfo retryInfo = waitForTask(retryTask.getTaskUUID());
    assertEquals(Success, retryInfo.getTaskState());
    // The retry cannot find the destroyed nodes in the universe details any more.
    assertTrue(privateIpsFromModifyBlackListRemoveNodes(retryInfo).containsAll(addIps));
    Set<String> confirmedDestroyedIps =
        retryInfo.getSubTasks().stream()
            .filter(t -> t.getTaskType() == TaskType.ConfirmEditRollbackMembership)
            .flatMap(
                t ->
                    com.google.common.collect.Streams.stream(
                        t.getTaskParams().path("destroyedNodeIps").elements()))
            .map(JsonNode::asText)
            .collect(Collectors.toSet());
    assertTrue(confirmedDestroyedIps.containsAll(addIps));
  }

  @Test
  public void testRollbackEditUniverseFailsWhenCloudDestroyFails() throws InterruptedException {
    // PLAT-23215: a failed cloud terminate fails the rollback instead of dropping a VM that may
    // still run. The added nodes stay tracked and blacklisted, and a retry finishes the rollback.
    doAnswer(
            invocation -> {
              ShellResponse response = new ShellResponse();
              response.message = "";
              if (!NodeManager.NodeCommandType.List.equals(invocation.getArgument(0))) {
                response.code = 100;
                response.message = "Nope";
              }
              return response;
            })
        .when(mockNodeManager)
        .nodeCommand(any(), any());
    Universe universe = defaultUniverse;
    Set<String> beforeNames =
        universe.getNodes().stream().map(NodeDetails::getNodeName).collect(Collectors.toSet());
    enableManualEditRollback(universe);
    UniverseDefinitionTaskParams taskParams = performExpand(universe, false /* move master */);
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
    TaskInfo failedEdit = submitTask(taskParams);
    assertEquals(Failure, failedEdit.getTaskState());
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    Map<String, String> addedIps =
        universe.getNodes().stream()
            .filter(n -> !beforeNames.contains(n.getNodeName()))
            .filter(n -> n.cloudInfo != null && n.cloudInfo.private_ip != null)
            .collect(Collectors.toMap(NodeDetails::getNodeName, n -> n.cloudInfo.private_ip));
    assertFalse(addedIps.isEmpty());

    stubNodeManagerOkWithInstancesPresent(NodeManager.NodeCommandType.Destroy);
    UniverseDefinitionTaskParams rollbackParams =
        Json.fromJson(failedEdit.getTaskParams(), UniverseDefinitionTaskParams.class);
    rollbackParams.setUniverseUUID(universe.getUniverseUUID());
    rollbackParams.expectedUniverseVersion = -1;
    UUID rollbackUuid = commissioner.submit(TaskType.RollbackEditUniverse, rollbackParams);
    CustomerTask.create(
        defaultCustomer,
        universe.getUniverseUUID(),
        rollbackUuid,
        CustomerTask.TargetType.Universe,
        CustomerTask.TaskType.RollbackEditUniverse,
        universe.getName());
    TaskInfo rollbackInfo = waitForTask(rollbackUuid);
    assertEquals(Failure, rollbackInfo.getTaskState());

    TaskInfo destroy = getSubTask(rollbackInfo, TaskType.AnsibleDestroyServer);
    assertFalse(destroy.getTaskParams().path("isForceDelete").asBoolean());
    assertTrue(
        rollbackInfo.getSubTasks().stream()
            .noneMatch(
                t -> t.getTaskType() == TaskType.ModifyBlackList && t.getTaskState() == Success));
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    for (Map.Entry<String, String> added : addedIps.entrySet()) {
      NodeDetails node = universe.getNode(added.getKey());
      assertNotNull("added node is still tracked", node);
      assertEquals(added.getValue(), node.cloudInfo.private_ip);
    }
    assertNotNull(universe.getStateTransitionDetails());

    stubNodeManagerOkWithInstancesPresent();
    CustomerTask retryTask =
        customerTaskManager.retryCustomerTask(defaultCustomer.getUuid(), rollbackUuid);
    assertEquals(Success, waitForTask(retryTask.getTaskUUID()).getTaskState());
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertTrue(universe.getNodes().stream().noneMatch(n -> addedIps.containsKey(n.getNodeName())));
    assertNull(universe.getStateTransitionDetails());
  }

  @Test
  public void testRollbackEditUniverseRevertsInstanceTagsAfterFailedTagsEdit()
      throws InterruptedException {
    Map<String, String> beforeTags = ImmutableMap.of("q", "v", "q1", "v1", "q3", "v3");
    Map<String, String> newTags = ImmutableMap.of("q", "vq", "q2", "v2");
    Universe universe =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            univ -> {
              univ.getUniverseDetails().getPrimaryCluster().userIntent.instanceTags =
                  new HashMap<>(beforeTags);
            });
    enableManualEditRollback(universe);

    doAnswer(
            invocation -> {
              if (NodeManager.NodeCommandType.Tags.equals(invocation.getArgument(0))) {
                ShellResponse bad = new ShellResponse();
                bad.code = 100;
                bad.message = "tag update failed";
                return bad;
              }
              ShellResponse ok = new ShellResponse();
              ok.message = "";
              return ok;
            })
        .when(mockNodeManager)
        .nodeCommand(any(), any());

    UniverseDefinitionTaskParams taskParams = universe.getUniverseDetails();
    taskParams.setUniverseUUID(universe.getUniverseUUID());
    taskParams.getPrimaryCluster().userIntent.instanceTags = new HashMap<>(newTags);
    TaskInfo failedEdit = submitTask(taskParams);
    assertEquals(Failure, failedEdit.getTaskState());
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertTrue(commissioner.canTaskRollbackDetailed(failedEdit));
    assertTrue(universe.getStateTransitionDetails().isRollbackSafe());

    clearInvocations(mockNodeManager);
    ShellResponse ok = new ShellResponse();
    ok.message = "";
    doAnswer(invocation -> ok).when(mockNodeManager).nodeCommand(any(), any());

    assertEquals(Success, submitRollbackEditUniverse(failedEdit, universe).getTaskState());

    ArgumentCaptor<NodeTaskParams> tagsCaptor = ArgumentCaptor.forClass(NodeTaskParams.class);
    verify(mockNodeManager, atLeastOnce())
        .nodeCommand(eq(NodeManager.NodeCommandType.Tags), tagsCaptor.capture());
    InstanceActions.Params tagsParams = (InstanceActions.Params) tagsCaptor.getValue();
    assertEquals(beforeTags, tagsParams.tags);
    assertEquals("q2", tagsParams.deleteTags);

    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertEquals(
        beforeTags,
        new HashMap<>(universe.getUniverseDetails().getPrimaryCluster().userIntent.instanceTags));
    assertTrue(universe.getUniverseDetails().updateSucceeded);
    assertNull(universe.getUniverseDetails().placementModificationTaskUuid);
    assertNull(universe.getStateTransitionDetails());
  }

  @Test
  public void testRollbackEditUniverseRevertsTagsAndDestroysNodesAfterFailedExpand()
      throws InterruptedException {
    Map<String, String> beforeTags = ImmutableMap.of("env", "prod");
    Map<String, String> newTags = ImmutableMap.of("env", "staging", "owner", "platform");
    Universe universe =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            univ -> {
              univ.getUniverseDetails().getPrimaryCluster().userIntent.instanceTags =
                  new HashMap<>(beforeTags);
            });
    int nodesBefore = universe.getUniverseDetails().nodeDetailsSet.size();
    enableManualEditRollback(universe);

    doAnswer(
            invocation -> {
              NodeManager.NodeCommandType type = invocation.getArgument(0);
              if (NodeManager.NodeCommandType.List.equals(type)) {
                ShellResponse listResponse = new ShellResponse();
                listResponse.message = "";
                return listResponse;
              }
              if (NodeManager.NodeCommandType.Tags.equals(type)) {
                ShellResponse okTags = new ShellResponse();
                okTags.message = "";
                return okTags;
              }
              ShellResponse shellResponse = new ShellResponse();
              shellResponse.code = 100;
              shellResponse.message = "Nope";
              return shellResponse;
            })
        .when(mockNodeManager)
        .nodeCommand(any(), any());

    UniverseDefinitionTaskParams taskParams = performExpand(universe, false /* move master */);
    taskParams.expectedUniverseVersion = -1;
    taskParams.getPrimaryCluster().userIntent.instanceTags = new HashMap<>(newTags);
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
    TaskInfo failedEdit = submitTask(taskParams);
    assertEquals(Failure, failedEdit.getTaskState());
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertTrue(commissioner.canTaskRollbackDetailed(failedEdit));

    clearInvocations(mockNodeManager);
    stubNodeManagerOkWithInstancesPresent();

    assertEquals(Success, submitRollbackEditUniverse(failedEdit, universe).getTaskState());

    ArgumentCaptor<NodeTaskParams> tagsCaptor = ArgumentCaptor.forClass(NodeTaskParams.class);
    verify(mockNodeManager, atLeastOnce())
        .nodeCommand(eq(NodeManager.NodeCommandType.Tags), tagsCaptor.capture());
    InstanceActions.Params tagsParams = (InstanceActions.Params) tagsCaptor.getValue();
    assertEquals(beforeTags, tagsParams.tags);
    assertEquals("owner", tagsParams.deleteTags);
    // Tags only applied to pre-edit Live survivors (not ADDs).
    Set<String> taggedNodes =
        tagsCaptor.getAllValues().stream().map(p -> p.nodeName).collect(Collectors.toSet());
    for (String tagged : taggedNodes) {
      assertTrue(tagged.matches("host-n[123]"));
    }
    verify(mockNodeManager, atLeastOnce())
        .nodeCommand(eq(NodeManager.NodeCommandType.Destroy), any());

    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertEquals(nodesBefore, universe.getUniverseDetails().nodeDetailsSet.size());
    assertEquals(
        beforeTags,
        new HashMap<>(universe.getUniverseDetails().getPrimaryCluster().userIntent.instanceTags));
    assertNull(universe.getStateTransitionDetails());
  }

  @Test
  public void testRollbackEditUniverseOnPremSkipsInstanceTagActions() throws InterruptedException {
    Map<String, String> beforeTags = ImmutableMap.of("q", "v");
    Map<String, String> newTags = ImmutableMap.of("q1", "v1");
    AvailabilityZone zone = AvailabilityZone.getByCode(onPremProvider, AZ_CODE);
    createOnpremInstance(zone);
    createOnpremInstance(zone);
    Universe universe =
        Universe.saveDetails(
            onPremUniverse.getUniverseUUID(),
            univ -> {
              univ.getUniverseDetails().getPrimaryCluster().userIntent.instanceTags =
                  new HashMap<>(beforeTags);
            });
    int nodesBefore = universe.getUniverseDetails().nodeDetailsSet.size();
    enableManualEditRollback(universe);

    UniverseDefinitionTaskParams taskParams = performExpand(universe, false /* move master */);
    taskParams.expectedUniverseVersion = -1;
    taskParams.getPrimaryCluster().userIntent.instanceTags = new HashMap<>(newTags);
    int freezePosition = UNIVERSE_EXPAND_TASK_SEQUENCE_ON_PREM.indexOf(TaskType.FreezeUniverse);
    assertTrue(freezePosition >= 0);
    setAbortPosition(freezePosition + 1);
    try {
      TaskInfo failedEdit = submitTask(taskParams);
      assertEquals(Aborted, failedEdit.getTaskState());
      universe = Universe.getOrBadRequest(universe.getUniverseUUID());
      assertTrue(commissioner.canTaskRollbackDetailed(failedEdit));

      // Abort position was for EditUniverse (right after Freeze). Clear before rollback.
      clearAbortOrPausePositions();

      clearInvocations(mockNodeManager);
      ShellResponse ok = new ShellResponse();
      ok.message = "";
      // Abort is right after Freeze, so rollback may not invoke nodeCommand (no destroy/tags).
      lenient().doAnswer(invocation -> ok).when(mockNodeManager).nodeCommand(any(), any());

      assertEquals(Success, submitRollbackEditUniverse(failedEdit, universe).getTaskState());

      verify(mockNodeManager, never()).nodeCommand(eq(NodeManager.NodeCommandType.Tags), any());
      universe = Universe.getOrBadRequest(universe.getUniverseUUID());
      assertEquals(nodesBefore, universe.getUniverseDetails().nodeDetailsSet.size());
      assertEquals(
          beforeTags,
          new HashMap<>(universe.getUniverseDetails().getPrimaryCluster().userIntent.instanceTags));
      assertNull(universe.getStateTransitionDetails());
    } finally {
      clearAbortOrPausePositions();
    }
  }

  @Test
  public void testAbortRollbackMatrixCloudExpand() throws Exception {
    Map<String, String> beforeTags =
        new HashMap<>(
            defaultUniverse.getUniverseDetails().getPrimaryCluster().userIntent.instanceTags);
    runPreCheckpointAbortRollbackMatrix(
        "cloudExpand",
        defaultUniverse,
        u -> {
          enableManualEditRollback(u);
          factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
          UniverseDefinitionTaskParams params = performExpand(u, false /* move master */);
          params.expectedUniverseVersion = -1;
          return params;
        },
        beforeTags,
        true /* assertExpandMarkVsMblOrder */,
        null /* beforeReplicationFactor */);
  }

  @Test
  public void testAbortRollbackMatrixTagsOnly() throws Exception {
    Map<String, String> beforeTags = ImmutableMap.of("q", "v", "q1", "v1", "q3", "v3");
    Map<String, String> newTags = ImmutableMap.of("q", "vq", "q2", "v2");
    Universe universe =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            univ -> {
              univ.getUniverseDetails().getPrimaryCluster().userIntent.instanceTags =
                  new HashMap<>(beforeTags);
            });
    runPreCheckpointAbortRollbackMatrix(
        "tagsOnly",
        universe,
        u -> {
          enableManualEditRollback(u);
          factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
          UniverseDefinitionTaskParams params = u.getUniverseDetails();
          params.setUniverseUUID(u.getUniverseUUID());
          params.expectedUniverseVersion = -1;
          params.getPrimaryCluster().userIntent.instanceTags = new HashMap<>(newTags);
          return params;
        },
        beforeTags,
        false /* assertExpandMarkVsMblOrder */,
        null /* beforeReplicationFactor */);
  }

  @Test
  public void testAbortRollbackMatrixTagsAndExpand() throws Exception {
    Map<String, String> beforeTags = ImmutableMap.of("env", "prod");
    Map<String, String> newTags = ImmutableMap.of("env", "staging", "owner", "platform");
    Universe universe =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            univ -> {
              univ.getUniverseDetails().getPrimaryCluster().userIntent.instanceTags =
                  new HashMap<>(beforeTags);
            });
    runPreCheckpointAbortRollbackMatrix(
        "tagsAndExpand",
        universe,
        u -> {
          enableManualEditRollback(u);
          factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
          UniverseDefinitionTaskParams params = performExpand(u, false /* move master */);
          params.expectedUniverseVersion = -1;
          params.getPrimaryCluster().userIntent.instanceTags = new HashMap<>(newTags);
          return params;
        },
        beforeTags,
        true /* assertExpandMarkVsMblOrder */,
        null /* beforeReplicationFactor */);
  }

  @Test
  public void testAbortRollbackMatrixOnPremExpand() throws Exception {
    Map<String, String> beforeTags =
        new HashMap<>(
            onPremUniverse.getUniverseDetails().getPrimaryCluster().userIntent.instanceTags);
    AvailabilityZone zone = AvailabilityZone.getByCode(onPremProvider, AZ_CODE);
    String instanceType =
        onPremUniverse.getUniverseDetails().getPrimaryCluster().userIntent.instanceType;
    runPreCheckpointAbortRollbackMatrix(
        "onPremExpand",
        onPremUniverse,
        u -> {
          enableManualEditRollback(u);
          factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
          // Expand needs 2 free hosts; replenish each cycle in case prior abort left USED rows.
          while (NodeInstance.listByZone(zone.getUuid(), instanceType).size() < 2) {
            createOnpremInstance(zone);
          }
          UniverseDefinitionTaskParams params = performExpand(u, false /* move master */);
          params.expectedUniverseVersion = -1;
          return params;
        },
        beforeTags,
        true /* assertExpandMarkVsMblOrder */,
        null /* beforeReplicationFactor */);
  }

  @Test
  public void testAbortRollbackMatrixFullMove() throws Exception {
    Map<String, String> beforeTags =
        new HashMap<>(
            defaultUniverse.getUniverseDetails().getPrimaryCluster().userIntent.instanceTags);
    runPreCheckpointAbortRollbackMatrix(
        "fullMove",
        defaultUniverse,
        u -> {
          enableManualEditRollback(u);
          factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
          setDumpEntitiesMock(u, "", false);
          UniverseDefinitionTaskParams params = performFullMove(u);
          params.expectedUniverseVersion = -1;
          // performFullMove mocks ADD master peers; membership check expects Live-before or empty.
          resetEmptyMasterMembershipMocks();
          when(mockClient.getLeaderMasterHostAndPort())
              .thenReturn(HostAndPort.fromHost(u.getMasters().get(0).cloudInfo.private_ip));
          return params;
        },
        beforeTags,
        true /* assertExpandMarkVsMblOrder */,
        null /* beforeReplicationFactor */);
  }

  // PLAT-23125: an RF increase starts masters on existing nodes. Their configure step only updates
  // gflags, so their collector config has no master target until it is rewritten.
  @Test
  public void testIncreaseRfRewritesOtelCollectorOnNewMasters() {
    prepareUniverseForRfIncrease();
    enableMetricsExport(defaultUniverse.getUniverseUUID());
    Universe universe =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> {
              // RF 1: one master, so the RF increase starts masters on the other two nodes.
              int firstIdx =
                  u.getUniverseDetails().nodeDetailsSet.stream()
                      .mapToInt(n -> n.nodeIdx)
                      .min()
                      .getAsInt();
              u.getUniverseDetails()
                  .nodeDetailsSet
                  .forEach(n -> n.isMaster = n.nodeIdx == firstIdx);
            });
    factory.globalRuntimeConf().setValue(GlobalConfKeys.enableRFChange.getKey(), "true");
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
    Set<String> oldMasters =
        universe.getMasters().stream().map(n -> n.nodeName).collect(Collectors.toSet());
    // The RF change steps the master leader down and waits for a different leader.
    try {
      LeaderStepDownResponse stepDownResponse = mock(LeaderStepDownResponse.class);
      when(stepDownResponse.hasError()).thenReturn(false);
      when(mockClient.masterLeaderStepDown()).thenReturn(stepDownResponse);
      when(mockClient.getLeaderMasterUUID()).thenReturn("leader-1", "leader-2");
    } catch (Exception e) {
      throw new RuntimeException(e);
    }

    TaskInfo taskInfo = submitTask(performIncreaseRf(universe, 3));
    assertEquals(
        taskInfo.getErrorMessage()
            + taskInfo.getSubTasks().stream()
                .filter(t -> t.getTaskState() == Failure)
                .map(t -> t.getTaskType() + ": " + t.getErrorMessage())
                .collect(Collectors.toList()),
        Success,
        taskInfo.getTaskState());

    Set<String> newMasters =
        Universe.getOrBadRequest(universe.getUniverseUUID()).getMasters().stream()
            .map(n -> n.nodeName)
            .filter(n -> !oldMasters.contains(n))
            .collect(Collectors.toSet());
    assertEquals(2, newMasters.size());
    Set<String> refreshed =
        taskInfo.getSubTasks().stream()
            .filter(t -> t.getTaskType() == TaskType.ManageOtelCollector)
            .map(t -> t.getTaskParams().get("nodeName").asText())
            .collect(Collectors.toSet());
    assertEquals(newMasters, refreshed);
    // The refreshes run after the master quorum changes and address updates, so a slow node
    // cannot delay them.
    int firstRefresh =
        taskInfo.getSubTasks().stream()
            .filter(t -> t.getTaskType() == TaskType.ManageOtelCollector)
            .mapToInt(TaskInfo::getPosition)
            .min()
            .getAsInt();
    int lastMasterChange =
        taskInfo.getSubTasks().stream()
            .filter(
                t ->
                    t.getTaskType() == TaskType.ChangeMasterConfig
                        || (t.getTaskType() == TaskType.AnsibleConfigureServers
                            && t.getTaskParams().path("updateMasterAddrsOnly").asBoolean()))
            .mapToInt(TaskInfo::getPosition)
            .max()
            .getAsInt();
    assertTrue(firstRefresh > lastMasterChange);
    assertOtelRewritesRunLast(taskInfo);
  }

  // PLAT-23125: an expand that moves a master leaves the old master node in the universe as a
  // tserver. Its collector config still has the master target, so the edit must rewrite it.
  private Universe setUpMetricsExportForEdit() {
    Universe universe = enableMetricsExport(defaultUniverse.getUniverseUUID());
    factory.forUniverse(universe).setValue("yb.checks.node_disk_size.target_usage_percentage", "0");
    return universe;
  }

  @Test
  public void testMoveMasterRewritesOtelCollectorOnDemotedMaster() {
    Universe universe = setUpMetricsExportForEdit();
    Set<String> oldMasters =
        universe.getMasters().stream().map(n -> n.nodeName).collect(Collectors.toSet());
    UniverseDefinitionTaskParams taskParams = performExpand(universe, true /* move master */);
    // The setup above bumped the universe version.
    taskParams.expectedUniverseVersion = -1;
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");

    TaskInfo taskInfo = submitTask(taskParams);
    assertEquals(
        taskInfo.getErrorMessage()
            + taskInfo.getSubTasks().stream()
                .filter(t -> t.getTaskState() == Failure)
                .map(t -> t.getTaskType() + ": " + t.getErrorMessage())
                .collect(Collectors.toList()),
        Success,
        taskInfo.getTaskState());

    Universe after = Universe.getOrBadRequest(universe.getUniverseUUID());
    Set<String> demoted =
        oldMasters.stream()
            .filter(n -> after.getNode(n) != null && !after.getNode(n).isMaster)
            .collect(Collectors.toSet());
    assertEquals(1, demoted.size());
    Set<String> refreshed =
        taskInfo.getSubTasks().stream()
            .filter(t -> t.getTaskType() == TaskType.ManageOtelCollector)
            .map(t -> t.getTaskParams().get("nodeName").asText())
            .collect(Collectors.toSet());
    // The new master is a new node: configure already wrote its master target, so only the
    // demoted node is refreshed.
    assertEquals(demoted, refreshed);
    // A failed refresh can leave the collector stopped, so edit universe must fail, not ignore it.
    assertTrue(
        taskInfo.getSubTasks().stream()
            .filter(t -> t.getTaskType() == TaskType.ManageOtelCollector)
            .noneMatch(t -> t.getTaskParams().get("ignoreErrors").asBoolean()));
    // The refresh runs after the master address update that follows the demotion, so a slow
    // node cannot delay it.
    String demotedNode = demoted.iterator().next();
    int demotion =
        taskInfo.getSubTasks().stream()
            .filter(
                t ->
                    t.getTaskType() == TaskType.UpdateNodeProcess
                        && demotedNode.equals(t.getTaskParams().path("nodeName").asText())
                        && !t.getTaskParams().path("isAdd").asBoolean())
            .mapToInt(TaskInfo::getPosition)
            .min()
            .getAsInt();
    int addressUpdate =
        taskInfo.getSubTasks().stream()
            .filter(
                t ->
                    t.getTaskType() == TaskType.AnsibleConfigureServers
                        && t.getTaskParams().path("updateMasterAddrsOnly").asBoolean()
                        && t.getPosition() > demotion)
            .mapToInt(TaskInfo::getPosition)
            .min()
            .getAsInt();
    int refresh =
        taskInfo.getSubTasks().stream()
            .filter(t -> t.getTaskType() == TaskType.ManageOtelCollector)
            .mapToInt(TaskInfo::getPosition)
            .min()
            .getAsInt();
    assertTrue(refresh + " > " + addressUpdate, refresh > addressUpdate);
  }

  // A full move removes the old masters (ToBeRemoved) and starts new ones (ToBeAdded, configured
  // with the master target), so no node needs a collector refresh.
  @Test
  public void testFullMoveDoesNotRewriteOtelCollector() {
    Universe universe = setUpMetricsExportForEdit();
    UniverseDefinitionTaskParams taskParams = performFullMove(universe);
    taskParams.expectedUniverseVersion = -1;
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
    setDumpEntitiesMock(universe, "", false);
    TaskInfo taskInfo = submitTask(taskParams);
    assertEquals(
        taskInfo.getErrorMessage()
            + taskInfo.getSubTasks().stream()
                .filter(t -> t.getTaskState() == Failure)
                .map(t -> t.getTaskType() + ": " + t.getErrorMessage())
                .collect(Collectors.toList()),
        Success,
        taskInfo.getTaskState());
    assertEquals(
        List.of(),
        taskInfo.getSubTasks().stream()
            .filter(t -> t.getTaskType() == TaskType.ManageOtelCollector)
            .map(t -> t.getTaskParams().get("nodeName").asText())
            .collect(Collectors.toList()));
  }

  @Test
  public void testAbortRollbackMatrixIncreaseRf() throws Exception {
    Universe universe = prepareUniverseForRfIncrease();
    Map<String, String> beforeTags =
        new HashMap<>(universe.getUniverseDetails().getPrimaryCluster().userIntent.instanceTags);
    int beforeRf = universe.getUniverseDetails().getPrimaryCluster().userIntent.replicationFactor;
    runPreCheckpointAbortRollbackMatrix(
        "increaseRf",
        universe,
        u -> {
          enableManualEditRollback(u);
          factory.globalRuntimeConf().setValue(GlobalConfKeys.enableRFChange.getKey(), "true");
          factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
          UniverseDefinitionTaskParams params = performIncreaseRf(u, 3);
          params.expectedUniverseVersion = -1;
          return params;
        },
        beforeTags,
        false /* assertExpandMarkVsMblOrder */,
        beforeRf);
  }

  /**
   * Captures runtime EditUniverse subtask types (pause past Freeze), then aborts that capture run
   * and rolls it back so the universe is clean for the abort matrix.
   */
  private List<TaskType> captureEditSubTaskTypes(
      Universe universe, UniverseDefinitionTaskParams taskParams) throws Exception {
    setPausePosition(0);
    UUID taskUuid = commissioner.submit(TaskType.EditUniverse, taskParams);
    try {
      waitForTaskPaused(taskUuid);
      TaskInfo taskInfo = TaskInfo.getOrBadRequest(taskUuid);
      Optional<Integer> freezeOpt =
          taskInfo.getSubTasks().stream()
              .filter(t -> t.getTaskType() == TaskType.FreezeUniverse)
              .map(TaskInfo::getPosition)
              .findFirst();
      int abortAfterCapture = 0;
      if (freezeOpt.isPresent()) {
        abortAfterCapture = freezeOpt.get() + 1;
        setPausePosition(abortAfterCapture);
        commissioner.resumeTask(taskUuid);
        waitForTaskPaused(taskUuid);
        taskInfo = TaskInfo.getOrBadRequest(taskUuid);
      }
      Map<Integer, List<TaskInfo>> byPosition =
          taskInfo.getSubTasks().stream()
              .collect(
                  Collectors.groupingBy(TaskInfo::getPosition, TreeMap::new, Collectors.toList()));
      List<TaskType> types =
          byPosition.values().stream()
              .map(tasks -> tasks.get(0).getTaskType())
              .collect(Collectors.toList());
      // Abort via resume+abort-position (same pattern as verifyTaskRetries).
      setAbortPosition(abortAfterCapture);
      commissioner.resumeTask(taskUuid);
      TaskInfo aborted = waitForTask(taskUuid);
      assertEquals(
          "capture edit must abort cleanly after Freeze; error=" + aborted.getErrorMessage(),
          Aborted,
          aborted.getTaskState());
      // Freeze already captured delta; roll back so the matrix starts from a clean universe.
      universe = Universe.getOrBadRequest(universe.getUniverseUUID());
      if (universe.getStateTransitionDetails() != null
          && universe.getStateTransitionDetails().isRollbackSafe()) {
        stubNodeManagerOkWithInstancesPresent();
        clearAbortOrPausePositions();
        TaskInfo captureRollback = submitRollbackEditUniverse(aborted, universe);
        assertEquals(
            "capture rollback failed: " + captureRollback.getErrorMessage(),
            Success,
            captureRollback.getTaskState());
      }
      return types;
    } finally {
      clearAbortOrPausePositions();
    }
  }

  private void runPreCheckpointAbortRollbackMatrix(
      String actionName,
      Universe universe,
      Function<Universe, UniverseDefinitionTaskParams> paramsBuilder,
      Map<String, String> beforeTags,
      boolean assertExpandMarkVsMblOrder,
      Integer beforeReplicationFactor)
      throws Exception {
    // Abort x rollback loops spam logs; mirror verifyTaskRetries to avoid OOM in CI.
    ch.qos.logback.classic.Logger rootLogger =
        (ch.qos.logback.classic.Logger)
            LoggerFactory.getLogger(ch.qos.logback.classic.Logger.ROOT_LOGGER_NAME);
    rootLogger.detachAppender("ASYNCSTDOUT");

    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    int nodesBefore = universe.getUniverseDetails().nodeDetailsSet.size();
    UniverseDefinitionTaskParams captureParams = paramsBuilder.apply(universe);
    List<TaskType> subTaskTypes = captureEditSubTaskTypes(universe, captureParams);

    int freezeIdx = subTaskTypes.indexOf(TaskType.FreezeUniverse);
    int markIdx = subTaskTypes.indexOf(TaskType.MarkRollbackUnsafe);
    assertTrue(actionName + ": FreezeUniverse must be present", freezeIdx >= 0);
    assertTrue(actionName + ": MarkRollbackUnsafe must be present", markIdx > freezeIdx);
    if (assertExpandMarkVsMblOrder) {
      int firstMbl = subTaskTypes.indexOf(TaskType.ModifyBlackList);
      int swapMbl = subTaskTypes.lastIndexOf(TaskType.ModifyBlackList);
      assertTrue(actionName + ": expected ADD blacklist before Mark", firstMbl >= 0);
      assertTrue(actionName + ": ADD blacklist must be before Mark", firstMbl < markIdx);
      assertTrue(actionName + ": swap ModifyBlackList must be after Mark", swapMbl > markIdx);
    }

    int startPos = freezeIdx + 1;
    for (int pos = startPos; pos < markIdx; pos++) {
      TaskType atPos = subTaskTypes.get(pos);
      String label = actionName + "@" + pos + ":" + atPos;
      universe = Universe.getOrBadRequest(universe.getUniverseUUID());
      assertNull(
          label + ": universe must be clean before abort", universe.getStateTransitionDetails());
      assertEquals(
          label + ": node count before abort",
          nodesBefore,
          universe.getUniverseDetails().nodeDetailsSet.size());

      UniverseDefinitionTaskParams params = paramsBuilder.apply(universe);
      setAbortPosition(pos);
      TaskInfo failedEdit;
      try {
        failedEdit = submitTask(params);
      } finally {
        clearAbortOrPausePositions();
      }
      assertEquals(
          label + ": edit aborted; error=" + failedEdit.getErrorMessage(),
          Aborted,
          failedEdit.getTaskState());
      universe = Universe.getOrBadRequest(universe.getUniverseUUID());
      assertNotNull(label + ": delta present", universe.getStateTransitionDetails());
      assertTrue(
          label + ": still rollbackSafe", universe.getStateTransitionDetails().isRollbackSafe());
      assertTrue(
          label + ": canTaskRollbackDetailed", commissioner.canTaskRollbackDetailed(failedEdit));

      stubNodeManagerOkWithInstancesPresent();
      TaskInfo rollbackInfo = submitRollbackEditUniverse(failedEdit, universe);
      assertEquals(label + ": rollback success", Success, rollbackInfo.getTaskState());
      universe = Universe.getOrBadRequest(universe.getUniverseUUID());
      assertEquals(
          label + ": nodes restored",
          nodesBefore,
          universe.getUniverseDetails().nodeDetailsSet.size());
      assertEquals(
          label + ": tags restored",
          new HashMap<>(beforeTags),
          new HashMap<>(universe.getUniverseDetails().getPrimaryCluster().userIntent.instanceTags));
      if (beforeReplicationFactor != null) {
        assertEquals(
            label + ": RF restored",
            (int) beforeReplicationFactor,
            universe.getUniverseDetails().getPrimaryCluster().userIntent.replicationFactor);
      }
      assertTrue(label + ": updateSucceeded", universe.getUniverseDetails().updateSucceeded);
      assertNull(label + ": delta cleared", universe.getStateTransitionDetails());
    }

    // Post-checkpoint sample: abort after MarkRollbackUnsafe has committed.
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    UniverseDefinitionTaskParams unsafeParams = paramsBuilder.apply(universe);
    setAbortPosition(markIdx + 1);
    TaskInfo unsafeEdit;
    try {
      unsafeEdit = submitTask(unsafeParams);
    } finally {
      clearAbortOrPausePositions();
    }
    assertEquals(actionName + ": post-Mark aborted", Aborted, unsafeEdit.getTaskState());
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertFalse(
        actionName + ": post-Mark not rollbackSafe",
        universe.getStateTransitionDetails().isRollbackSafe());
    assertFalse(
        actionName + ": post-Mark detailed canRollback",
        commissioner.canTaskRollbackDetailed(unsafeEdit));
    TaskInfo rejected = submitRollbackEditUniverse(unsafeEdit, universe);
    assertEquals(actionName + ": post-Mark rollback rejected", Failure, rejected.getTaskState());
    assertThat(rejected.getErrorMessage(), containsString("rollback checkpoint was crossed"));
    // Leave universe unlocked but with unsafe delta ownership from failed edit; clear for
    // isolation.
    Universe.saveDetails(
        universe.getUniverseUUID(),
        u -> {
          u.getUniverseDetails().updateInProgress = false;
          u.getUniverseDetails().updatingTaskUUID = null;
          u.getUniverseDetails().placementModificationTaskUuid = null;
          u.setStateTransitionDetails(null);
        });
  }

  private void enableManualEditRollback(Universe universe) {
    factory.globalRuntimeConf().setValue("yb.task.enable_edit_auto_rollback", "false");
    factory.globalRuntimeConf().setValue("yb.task.allow_edit_universe_rollback", "true");
    factory
        .forUniverse(universe)
        .setValue(UniverseConfKeys.enableComprehensivePrechecks.getKey(), "false");
    factory.forUniverse(universe).setValue("yb.checks.node_disk_size.target_usage_percentage", "0");
  }

  /**
   * Mirrors listing {@code canRollback}: builds the ownership sets from the in-memory universe
   * details and calls {@code buildTaskStatus} directly, without the queries that fill them in
   * production.
   */
  private boolean listingCanRollback(
      CustomerTask customerTask, TaskInfo taskInfo, Universe universe) {
    return listingCanRollback(customerTask, taskInfo, universe, false /* operatorOwned */);
  }

  private boolean listingCanRollback(
      CustomerTask customerTask, TaskInfo taskInfo, Universe universe, boolean operatorOwned) {
    // Re-fetch so the OneToOne TaskInfo join is populated (create() does not load it).
    CustomerTask loaded =
        CustomerTask.getOrBadRequest(customerTask.getCustomerUUID(), customerTask.getTaskUUID());
    Map<UUID, Set<String>> updatingTasks = new HashMap<>();
    Map<UUID, Set<String>> placementLockTasks = new HashMap<>();
    Set<String> ids = new java.util.HashSet<>();
    Set<String> lockIds = new java.util.HashSet<>();
    if (universe.getUniverseDetails().updatingTaskUUID != null) {
      ids.add(universe.getUniverseDetails().updatingTaskUUID.toString());
    }
    if (universe.getUniverseDetails().placementModificationTaskUuid != null) {
      ids.add(universe.getUniverseDetails().placementModificationTaskUuid.toString());
      lockIds.add(universe.getUniverseDetails().placementModificationTaskUuid.toString());
    }
    updatingTasks.put(loaded.getTargetUUID(), ids);
    placementLockTasks.put(loaded.getTargetUUID(), lockIds);
    Map<UUID, CustomerTask> lastTaskByTarget = new HashMap<>();
    lastTaskByTarget.put(loaded.getTargetUUID(), loaded);
    ObjectNode status =
        commissioner
            .buildTaskStatus(
                loaded,
                taskInfo.getSubTasks(),
                updatingTasks,
                placementLockTasks,
                operatorOwned ? Set.of(loaded.getTargetUUID()) : Set.of(),
                lastTaskByTarget)
            .orElseThrow(() -> new AssertionError("expected task status"));
    return status.get("canRollback").asBoolean();
  }

  private Set<String> privateIpsFromModifyBlackListRemoveNodes(TaskInfo taskInfo) {
    return taskInfo.getSubTasks().stream()
        .filter(t -> t.getTaskType() == TaskType.ModifyBlackList)
        .map(TaskInfo::getTaskParams)
        .map(params -> params.path("removeNodes"))
        .filter(JsonNode::isArray)
        .flatMap(arr -> com.google.common.collect.Streams.stream(arr.elements()))
        .map(node -> node.path("cloudInfo").path("private_ip").asText(null))
        .filter(Objects::nonNull)
        .filter(ip -> !ip.isBlank())
        .collect(Collectors.toCollection(HashSet::new));
  }

  private void resetEmptyMasterMembershipMocks() {
    try {
      ListMasterRaftPeersResponse emptyPeers = mock(ListMasterRaftPeersResponse.class);
      lenient().when(emptyPeers.getPeersList()).thenReturn(Collections.emptyList());
      lenient().when(mockClient.listMasterRaftPeers()).thenReturn(emptyPeers);
      ListLiveTabletServersResponse emptyTs = mock(ListLiveTabletServersResponse.class);
      lenient().when(emptyTs.getTabletServers()).thenReturn(new ArrayList<>());
      lenient().when(mockClient.listLiveTabletServers()).thenReturn(emptyTs);
    } catch (Exception e) {
      fail(e.getMessage());
    }
  }

  private void stubNodeManagerOkWithInstancesPresent() {
    stubNodeManagerOkWithInstancesPresent(null /* failingCommand */);
  }

  /** Like {@link #stubNodeManagerOkWithInstancesPresent()}, but {@code failingCommand} fails. */
  private void stubNodeManagerOkWithInstancesPresent(NodeManager.NodeCommandType failingCommand) {
    ShellResponse ok = new ShellResponse();
    ok.message = "";
    ShellResponse listWithInstance = new ShellResponse();
    listWithInstance.message = "[{\"id\":\"i-mock\"}]";
    ShellResponse failed = new ShellResponse();
    failed.code = 100;
    failed.message = "Nope";
    doAnswer(
            invocation -> {
              if (invocation.getArgument(0).equals(failingCommand)) {
                return failed;
              }
              // Keep Precheck working so subsequent matrix edit cycles (esp. on-prem) can run.
              if (NodeManager.NodeCommandType.Precheck.equals(invocation.getArgument(0))) {
                return preflightResponse;
              }
              if (NodeManager.NodeCommandType.List.equals(invocation.getArgument(0))) {
                return listWithInstance;
              }
              return ok;
            })
        .when(mockNodeManager)
        .nodeCommand(any(), any());
  }

  private TaskInfo submitRollbackEditUniverse(TaskInfo failedEdit, Universe universe)
      throws InterruptedException {
    UniverseDefinitionTaskParams rollbackParams =
        Json.fromJson(failedEdit.getTaskParams(), UniverseDefinitionTaskParams.class);
    rollbackParams.setUniverseUUID(universe.getUniverseUUID());
    rollbackParams.expectedUniverseVersion = -1;
    return waitForTask(commissioner.submit(TaskType.RollbackEditUniverse, rollbackParams));
  }

  private TaskInfo getSubTask(TaskInfo taskInfo, TaskType subTaskType) {
    return taskInfo.getSubTasks().stream()
        .filter(t -> t.getTaskType() == subTaskType)
        .findFirst()
        .orElseThrow(() -> new AssertionError("no " + subTaskType + " subtask"));
  }

  /**
   * Gives every node a secondary IP, then aborts an expand at WaitForServer (before
   * MarkRollbackUnsafe), when the ADD servers are already running.
   */
  private TaskInfo abortExpandWithSecondaryIps(Universe universe) {
    int nodesBefore = universe.getUniverseDetails().nodeDetailsSet.size();
    universe = setSecondaryIps(universe);
    enableManualEditRollback(universe);
    UniverseDefinitionTaskParams taskParams = performExpand(universe, false /* move master */);
    // setSecondaryIps bumped the universe version.
    taskParams.expectedUniverseVersion = -1;
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
    setAbortPosition(UNIVERSE_EXPAND_TASK_SEQUENCE.indexOf(TaskType.WaitForServer));
    TaskInfo failedEdit;
    try {
      failedEdit = submitTask(taskParams);
    } finally {
      clearAbortOrPausePositions();
    }
    assertEquals(Aborted, failedEdit.getTaskState());
    // Dual-NIC provisioning assigns ADD nodes a secondary IP too.
    universe = setSecondaryIps(Universe.getOrBadRequest(universe.getUniverseUUID()));
    assertTrue(universe.getStateTransitionDetails().isRollbackSafe());
    assertTrue(universe.getUniverseDetails().nodeDetailsSet.size() > nodesBefore);
    stubNodeManagerOkWithInstancesPresent();
    return failedEdit;
  }

  private Universe setSecondaryIps(Universe universe) {
    return Universe.saveDetails(
        universe.getUniverseUUID(),
        u ->
            u.getNodes().stream()
                .filter(n -> n.cloudInfo != null && n.cloudInfo.secondary_private_ip == null)
                .forEach(n -> n.cloudInfo.secondary_private_ip = "198.51.100." + n.nodeIdx));
  }

  /**
   * Mocks master membership as a cluster in secondary-IP mode reports it: servers bind {@code
   * <secondary>,<private>}, so master peers list both IPs and live tservers report the secondary.
   * Live-before servers come from the before snapshot, since survivor IPs in current details can
   * differ from it (see testRollbackEditUniverseAfterWaitForServerAbort).
   */
  private void mockDualNicMembership(Universe universe, Set<String> extraTserverIps) {
    UniverseDefinitionTaskParams before =
        universe.getStateTransitionDetails().getBeforeUniverseDetails();
    Set<String> beforeNames =
        before.nodeDetailsSet.stream().map(NodeDetails::getNodeName).collect(Collectors.toSet());
    List<PeerInfo> masters = new ArrayList<>();
    List<TabletServerInfo> tservers = new ArrayList<>();
    for (NodeDetails node : before.nodeDetailsSet) {
      if (node.state != NodeState.Live) {
        continue;
      }
      if (node.isMaster) {
        PeerInfo peer = new PeerInfo();
        peer.setLastKnownPrivateIps(
            List.of(
                HostAndPort.fromParts(node.cloudInfo.secondary_private_ip, node.masterRpcPort),
                HostAndPort.fromParts(node.cloudInfo.private_ip, node.masterRpcPort)));
        masters.add(peer);
      }
      if (node.isTserver) {
        tservers.add(liveTserver(node.cloudInfo.secondary_private_ip, node.tserverRpcPort));
      }
    }
    for (NodeDetails node : universe.getNodes()) {
      if (!beforeNames.contains(node.getNodeName())) {
        tservers.add(liveTserver(node.cloudInfo.secondary_private_ip, node.tserverRpcPort));
      }
    }
    extraTserverIps.forEach(ip -> tservers.add(liveTserver(ip, 9100)));
    try {
      ListMasterRaftPeersResponse peersResponse = mock(ListMasterRaftPeersResponse.class);
      lenient().when(peersResponse.getPeersList()).thenReturn(masters);
      lenient().when(mockClient.listMasterRaftPeers()).thenReturn(peersResponse);
      ListLiveTabletServersResponse tserversResponse = mock(ListLiveTabletServersResponse.class);
      lenient().when(tserversResponse.getTabletServers()).thenReturn(tservers);
      lenient().when(mockClient.listLiveTabletServers()).thenReturn(tserversResponse);
    } catch (Exception e) {
      fail(e.getMessage());
    }
  }

  private static TabletServerInfo liveTserver(String ip, int rpcPort) {
    TabletServerInfo info = new TabletServerInfo();
    info.setPrivateRpcAddress(HostAndPort.fromParts(ip, rpcPort));
    return info;
  }

  // A full move starts new masters, which get the universe key from YBA.
  @Test
  public void testFullMoveFailsKmsCheckBeforeNodeCreate() {
    factory
        .forUniverse(defaultUniverse)
        .setValue("yb.checks.node_disk_size.target_usage_percentage", "0");
    setUpUniverseKeyInKms(defaultUniverse.getUniverseUUID(), false /* kmsWorks */);
    TaskInfo taskInfo = submitTask(performFullMove(defaultUniverse));
    assertEquals(Failure, taskInfo.getTaskState());
    assertKmsCheckFailed(taskInfo);
    verify(mockNodeManager, never()).nodeCommand(eq(NodeManager.NodeCommandType.Create), any());
  }

  // An expand that keeps the masters starts no master, so it needs no KMS.
  @Test
  public void testExpandWithoutMasterMoveSkipsKmsCheck() {
    factory
        .forUniverse(defaultUniverse)
        .setValue("yb.checks.node_disk_size.target_usage_percentage", "0");
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
    setUpUniverseKeyInKms(defaultUniverse.getUniverseUUID(), false /* kmsWorks */);
    TaskInfo taskInfo = submitTask(performExpand(defaultUniverse, false /* moveMaster */));
    assertEquals(Success, taskInfo.getTaskState());
    assertNoKmsCheck(taskInfo);
  }
}
