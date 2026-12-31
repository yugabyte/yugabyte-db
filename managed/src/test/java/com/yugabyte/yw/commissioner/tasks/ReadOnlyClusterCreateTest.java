// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks;

import static com.yugabyte.yw.common.AssertHelper.assertJsonEqual;
import static com.yugabyte.yw.models.TaskInfo.State.Failure;
import static com.yugabyte.yw.models.TaskInfo.State.Success;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNotNull;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.times;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;

import com.fasterxml.jackson.databind.JsonNode;
import com.google.common.collect.ImmutableList;
import com.google.common.collect.ImmutableMap;
import com.google.common.net.HostAndPort;
import com.yugabyte.yw.commissioner.tasks.subtasks.AnsibleCreateServer;
import com.yugabyte.yw.commissioner.tasks.subtasks.DoCapacityReservation;
import com.yugabyte.yw.common.ApiUtils;
import com.yugabyte.yw.common.NodeManager;
import com.yugabyte.yw.common.PlacementInfoUtil;
import com.yugabyte.yw.common.TestUtils;
import com.yugabyte.yw.common.config.ProviderConfKeys;
import com.yugabyte.yw.common.utils.ManagedLoadBalancerUtil;
import com.yugabyte.yw.forms.UniverseConfigureTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.ClusterType;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent.ManagedLoadBalancerConfig;
import com.yugabyte.yw.models.AvailabilityZone;
import com.yugabyte.yw.models.CustomerTask;
import com.yugabyte.yw.models.Region;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.NodeID;
import com.yugabyte.yw.models.helpers.TaskType;
import java.util.Arrays;
import java.util.Comparator;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.UUID;
import java.util.stream.Collectors;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.mockito.ArgumentCaptor;
import org.mockito.junit.MockitoJUnitRunner;
import org.yb.client.ChangeMasterClusterConfigResponse;
import org.yb.client.GetMasterClusterConfigResponse;
import org.yb.master.CatalogEntityInfo;
import play.libs.Json;

@RunWith(MockitoJUnitRunner.class)
public class ReadOnlyClusterCreateTest extends UniverseModifyBaseTest {

  @Override
  @Before
  public void setUp() {
    super.setUp();

    CatalogEntityInfo.SysClusterConfigEntryPB.Builder configBuilder =
        CatalogEntityInfo.SysClusterConfigEntryPB.newBuilder().setVersion(1);
    GetMasterClusterConfigResponse mockConfigResponse =
        new GetMasterClusterConfigResponse(1111, "", configBuilder.build(), null);
    ChangeMasterClusterConfigResponse mockChangeConfigResponse =
        new ChangeMasterClusterConfigResponse(1111, "", null);

    try {
      when(mockClient.getMasterClusterConfig()).thenReturn(mockConfigResponse);
      when(mockClient.changeMasterClusterConfig(any())).thenReturn(mockChangeConfigResponse);
      mockClockSyncResponse(mockNodeUniverseManager);
      mockLocaleCheckResponse(mockNodeUniverseManager);
      mockDbNodePortConnectivityResponse(mockNodeUniverseManager);
      when(mockClient.getLeaderMasterHostAndPort()).thenReturn(HostAndPort.fromHost("10.0.0.1"));
    } catch (Exception e) {
    }
    mockWaits(mockClient);
    setLeaderlessTabletsMock();
  }

  private TaskInfo submitTask(UniverseDefinitionTaskParams taskParams) {
    taskParams.expectedUniverseVersion = 2;
    taskParams.creatingUser = defaultUser;
    try {
      UUID taskUUID = commissioner.submit(TaskType.ReadOnlyClusterCreate, taskParams);
      return waitForTask(taskUUID);
    } catch (InterruptedException e) {
      assertNull(e.getMessage());
    }
    return null;
  }

  private static final List<TaskType> CLUSTER_CREATE_TASK_SEQUENCE =
      ImmutableList.of(
          TaskType.CheckLeaderlessTablets,
          TaskType.UpdateConsistencyCheck,
          TaskType.FreezeUniverse,
          TaskType.SetNodeStatus,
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
          TaskType.ValidateGFlags,
          TaskType.AnsibleConfigureServers,
          TaskType.SetNodeStatus,
          TaskType.WaitForClockSync, // Ensure clock skew is low enough
          TaskType.AnsibleClusterServerCtl,
          TaskType.WaitForServer,
          TaskType.WaitForServer, // check if postgres is up
          TaskType.SetNodeState,
          TaskType.UpdatePlacementInfo,
          TaskType.SwamperTargetsFileUpdate,
          TaskType.UniverseUpdateSucceeded);

  private static final List<JsonNode> CLUSTER_CREATE_TASK_EXPECTED_RESULTS =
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
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of("process", "tserver", "command", "start")),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()));

  private void assertClusterCreateSequence(Map<Integer, List<TaskInfo>> subTasksByPosition) {
    int position = 0;
    for (TaskType taskType : CLUSTER_CREATE_TASK_SEQUENCE) {
      List<TaskInfo> tasks = subTasksByPosition.get(position);
      assertEquals(1, tasks.size());
      assertEquals(taskType, tasks.get(0).getTaskType());
      JsonNode expectedResults = CLUSTER_CREATE_TASK_EXPECTED_RESULTS.get(position);
      List<JsonNode> taskDetails =
          tasks.stream().map(TaskInfo::getTaskParams).collect(Collectors.toList());
      assertJsonEqual(expectedResults, taskDetails.get(0));
      position++;
    }
  }

  @Test
  public void testClusterCreateSuccess() {
    UniverseConfigureTaskParams taskParams = new UniverseConfigureTaskParams();
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    taskParams.currentClusterType = ClusterType.ASYNC;
    UserIntent userIntent = new UserIntent();
    Region region = Region.create(defaultProvider, "region-2", "Region 2", "yb-image-1");
    AvailabilityZone.createOrThrow(region, "az-2", "AZ 2", "subnet-2");
    userIntent.numNodes = 1;
    userIntent.replicationFactor = 1;
    userIntent.ybSoftwareVersion = "yb-version";
    userIntent.regionList = ImmutableList.of(region.getUuid());
    userIntent.universeName = defaultUniverse.getName();
    TestUtils.initUserIntent(
        userIntent,
        defaultProvider,
        ApiUtils.UTIL_INST_TYPE,
        ApiUtils.getDummyDeviceInfo(1, 100),
        "demo-access");

    taskParams.clusters.add(defaultUniverse.getUniverseDetails().getPrimaryCluster());
    Cluster asyncCluster = new Cluster(ClusterType.ASYNC, userIntent);
    taskParams.clusters.add(asyncCluster);
    taskParams.clusterOperation = UniverseConfigureTaskParams.ClusterOperationType.CREATE;
    PlacementInfoUtil.updateUniverseDefinition(
        taskParams, defaultCustomer.getId(), asyncCluster.uuid);
    int iter = 1;
    for (NodeDetails node : taskParams.nodeDetailsSet) {
      node.cloudInfo.private_ip = "10.9.22." + iter;
      node.tserverRpcPort = 3333;
      iter++;
    }
    TaskInfo taskInfo = submitTask(taskParams);
    assertNotNull(taskInfo);
    assertEquals(Success, taskInfo.getTaskState());

    verify(mockNodeManager, times(9)).nodeCommand(any(), any());
    List<TaskInfo> subTasks = taskInfo.getSubTasks();

    Map<Integer, List<TaskInfo>> subTasksByPosition =
        subTasks.stream().collect(Collectors.groupingBy(TaskInfo::getPosition));
    assertClusterCreateSequence(subTasksByPosition);

    UniverseDefinitionTaskParams univUTP =
        Universe.getOrBadRequest(defaultUniverse.getUniverseUUID()).getUniverseDetails();
    assertEquals(2, univUTP.clusters.size());
  }

  // A one-node read replica in region-2 of the default universe.
  private UniverseConfigureTaskParams readReplicaParams() {
    UniverseConfigureTaskParams taskParams = new UniverseConfigureTaskParams();
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    taskParams.currentClusterType = ClusterType.ASYNC;
    UserIntent userIntent = new UserIntent();
    Region region = Region.create(defaultProvider, "region-2", "Region 2", "yb-image-1");
    AvailabilityZone.createOrThrow(region, "az-2", "AZ 2", "subnet-2");
    userIntent.numNodes = 1;
    userIntent.replicationFactor = 1;
    userIntent.ybSoftwareVersion = "yb-version";
    userIntent.regionList = ImmutableList.of(region.getUuid());
    userIntent.universeName = defaultUniverse.getName();
    TestUtils.initUserIntent(
        userIntent,
        defaultProvider,
        ApiUtils.UTIL_INST_TYPE,
        ApiUtils.getDummyDeviceInfo(1, 100),
        "demo-access");
    taskParams.clusters.add(defaultUniverse.getUniverseDetails().getPrimaryCluster());
    Cluster asyncCluster = new Cluster(ClusterType.ASYNC, userIntent);
    taskParams.clusters.add(asyncCluster);
    taskParams.clusterOperation = UniverseConfigureTaskParams.ClusterOperationType.CREATE;
    PlacementInfoUtil.updateUniverseDefinition(
        taskParams, defaultCustomer.getId(), asyncCluster.uuid);
    int iter = 1;
    for (NodeDetails node : taskParams.nodeDetailsSet) {
      node.cloudInfo.private_ip = "10.9.22." + iter;
      node.tserverRpcPort = 3333;
      iter++;
    }
    return taskParams;
  }

  private static List<TaskType> subTaskTypes(TaskInfo taskInfo) {
    return taskInfo.getSubTasks().stream()
        .sorted(Comparator.comparing(TaskInfo::getPosition))
        .map(TaskInfo::getTaskType)
        .collect(Collectors.toList());
  }

  @Test
  public void testCreateReadReplicaCreatesManagedLbBeforeVmsAndRegistersOnlyItsNodes() {
    UniverseConfigureTaskParams taskParams = readReplicaParams();
    Cluster readReplica = taskParams.getReadOnlyClusters().get(0);
    ManagedLoadBalancerConfig lbConfig = new ManagedLoadBalancerConfig();
    lbConfig.setEnablePrivate(true);
    readReplica.userIntent.setManagedLoadBalancer(lbConfig);
    String lbName = ManagedLoadBalancerUtil.getPrivateName(readReplica.uuid);
    when(cloudAPI.ensureManagedLoadBalancer(any(), eq("region-2"), eq(lbName), any(), any(), any()))
        .thenReturn("lbi.elb.example.com");

    TaskInfo taskInfo = submitTask(taskParams);

    assertEquals(Success, taskInfo.getTaskState());
    List<TaskType> subTasks = subTaskTypes(taskInfo);
    int ensure = subTasks.indexOf(TaskType.EnsureManagedLoadBalancer);
    int firstVm = subTasks.indexOf(TaskType.AnsibleCreateServer);
    int register = subTasks.indexOf(TaskType.ManageLoadBalancerGroup);
    assertTrue(subTasks.toString(), 0 <= ensure && ensure < firstVm && firstVm < register);
    ArgumentCaptor<Map<AvailabilityZone, Set<NodeID>>> registered =
        ArgumentCaptor.forClass(Map.class);
    verify(cloudAPI)
        .manageNodeGroup(any(), eq("region-2"), eq(lbName), registered.capture(), any(), any());
    assertEquals(
        taskParams.getNodesInCluster(readReplica.uuid).size(),
        registered.getValue().values().stream().mapToInt(Set::size).sum());
    UUID regionUuid = Region.getByCode(defaultProvider, "region-2").getUuid();
    assertEquals(
        "lbi.elb.example.com",
        Universe.getOrBadRequest(defaultUniverse.getUniverseUUID())
            .getUniverseDetails()
            .getManagedLoadBalancerState()
            .find(readReplica.uuid, regionUuid, lbName)
            .get()
            .getAddress());
  }

  @Test
  public void testCreateReadReplicaLeavesNodesOutOfALoadBalancerThatTheUserNamed() {
    UniverseConfigureTaskParams taskParams = readReplicaParams();
    Cluster readReplica = taskParams.getReadOnlyClusters().get(0);
    readReplica.userIntent.enableLB = true;
    readReplica.placementInfo.azStream().forEach(az -> az.lbName = "user-lb");

    TaskInfo taskInfo = submitTask(taskParams);

    assertEquals(Success, taskInfo.getTaskState());
    assertFalse(subTaskTypes(taskInfo).contains(TaskType.ManageLoadBalancerGroup));
    verify(cloudAPI, never()).manageNodeGroup(any(), any(), any(), any(), any(), any());
  }

  @Test
  public void testCreateRRWithCapacityReservationAzureSuccess() {
    factory
        .globalRuntimeConf()
        .setValue(ProviderConfKeys.enableCapacityReservationAzure.getKey(), "true");
    String rrInstanceType = "Standard_D4as_v4";
    Region region = Region.create(azuProvider, "region-1", "region-1", "yb-image");
    Universe universe = createUniverseForProvider("universe-test", azuProvider);
    UniverseConfigureTaskParams taskParams = new UniverseConfigureTaskParams();
    taskParams.setUniverseUUID(universe.getUniverseUUID());
    taskParams.currentClusterType = ClusterType.ASYNC;
    UserIntent userIntent = new UserIntent();
    userIntent.numNodes = 2;
    userIntent.replicationFactor = 2;
    userIntent.ybSoftwareVersion = "yb-version";
    userIntent.regionList = ImmutableList.of(region.getUuid());
    userIntent.universeName = universe.getName();
    TestUtils.initUserIntent(
        userIntent,
        azuProvider,
        rrInstanceType,
        ApiUtils.getDummyDeviceInfo(1, 100),
        "demo-access");

    taskParams.clusters.add(universe.getUniverseDetails().getPrimaryCluster());
    Cluster asyncCluster = new Cluster(ClusterType.ASYNC, userIntent);
    taskParams.clusters.add(asyncCluster);
    taskParams.clusterOperation = UniverseConfigureTaskParams.ClusterOperationType.CREATE;
    PlacementInfoUtil.updateUniverseDefinition(
        taskParams, defaultCustomer.getId(), asyncCluster.uuid);
    int iter = 1;
    for (NodeDetails node : taskParams.nodeDetailsSet) {
      node.cloudInfo.private_ip = "10.9.22." + iter;
      node.tserverRpcPort = 3333;
      iter++;
    }

    TaskInfo taskInfo = submitTask(taskParams);

    assertEquals(Success, taskInfo.getTaskState());
    universe = Universe.getOrBadRequest(taskParams.getUniverseUUID());

    verifyCapacityReservationAZU(
        universe.getUniverseUUID(),
        AzureReservationGroup.of(
            region,
            Map.of(
                rrInstanceType,
                Map.of("1", Arrays.asList("host-readonly1-n1", "host-readonly1-n2")))));

    verifyNodeInteractionsCapacityReservation(
        20,
        NodeManager.NodeCommandType.Create,
        params -> ((AnsibleCreateServer.Params) params).capacityReservation,
        Map.of(
            DoCapacityReservation.getCapacityReservationGroupName(
                universe.getUniverseUUID(),
                DoCapacityReservation.getProviderStr(region.getProvider(), universe),
                region.getCode()),
            Arrays.asList("host-readonly1-n1", "host-readonly1-n2")));
  }

  @Test
  public void testCreateRRWithCapacityReservationAwsSuccess() {
    factory
        .globalRuntimeConf()
        .setValue(ProviderConfKeys.enableCapacityReservationAws.getKey(), "true");
    String rrInstanceType = "m5.superlarge";
    Region region = Region.getByCode(defaultProvider, "region-1");
    Universe universe = createUniverseForProvider("universe-test", defaultProvider);
    UniverseConfigureTaskParams taskParams = new UniverseConfigureTaskParams();
    taskParams.setUniverseUUID(universe.getUniverseUUID());
    taskParams.currentClusterType = ClusterType.ASYNC;
    UserIntent userIntent = new UserIntent();
    userIntent.numNodes = 2;
    userIntent.replicationFactor = 2;
    userIntent.ybSoftwareVersion = "yb-version";
    userIntent.regionList = ImmutableList.of(region.getUuid());
    userIntent.universeName = universe.getName();
    TestUtils.initUserIntent(
        userIntent,
        defaultProvider,
        rrInstanceType,
        ApiUtils.getDummyDeviceInfo(1, 100),
        "demo-access");

    taskParams.clusters.add(universe.getUniverseDetails().getPrimaryCluster());
    Cluster asyncCluster = new Cluster(ClusterType.ASYNC, userIntent);
    taskParams.clusters.add(asyncCluster);
    taskParams.clusterOperation = UniverseConfigureTaskParams.ClusterOperationType.CREATE;
    PlacementInfoUtil.updateUniverseDefinition(
        taskParams, defaultCustomer.getId(), asyncCluster.uuid);
    int iter = 1;
    for (NodeDetails node : taskParams.nodeDetailsSet) {
      node.cloudInfo.private_ip = "10.9.22." + iter;
      node.tserverRpcPort = 3333;
      iter++;
    }

    TaskInfo taskInfo = submitTask(taskParams);

    assertEquals(Success, taskInfo.getTaskState());
    universe = Universe.getOrBadRequest(taskParams.getUniverseUUID());

    verifyCapacityReservationAws(
        universe.getUniverseUUID(),
        Map.of(
            rrInstanceType,
            Map.of(
                "1",
                new ZoneData(
                    "region-1", Arrays.asList("host-readonly1-n1", "host-readonly1-n2")))));

    verifyNodeInteractionsCapacityReservation(
        18,
        NodeManager.NodeCommandType.Create,
        params -> ((AnsibleCreateServer.Params) params).capacityReservation,
        Map.of(
            DoCapacityReservation.getZoneInstanceCapacityReservationName(
                universe.getUniverseUUID(),
                DoCapacityReservation.getProviderStr(defaultProvider, universe),
                "az-1",
                rrInstanceType),
            Arrays.asList("host-readonly1-n1", "host-readonly1-n2")));
  }

  @Test
  public void testCreateReadReplicaOnFederatedUniverseConfiguresItsNodes()
      throws InterruptedException {
    defaultUniverse = enableFederatedIam(defaultUniverse);
    UniverseConfigureTaskParams taskParams = readReplicaParams();
    taskParams.expectedUniverseVersion = -1;
    taskParams.creatingUser = defaultUser;
    TaskInfo taskInfo =
        waitForTask(commissioner.submit(TaskType.ReadOnlyClusterCreate, taskParams));
    assertEquals(Success, taskInfo.getTaskState());
    Universe universe = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    Cluster readReplica = universe.getUniverseDetails().getReadOnlyClusters().get(0);
    assertEquals(
        sortedNodeNames(universe.getNodesInCluster(readReplica.uuid)),
        federatedNodeNames(taskInfo));
    // Marked, so its provider's federation settings cannot change under its nodes.
    assertTrue(readReplica.userIntent.isFederationConfigured());
  }

  /**
   * Checks the predicate that sets a checkpoint's rollbackSupported. The create's rollback is a
   * ReadOnlyClusterDelete that ignores the checkpoint, and the create never marks it unsafe.
   */
  @Test
  public void testCreateRollbackDoesNotRestoreTheCheckpoint() {
    assertFalse(
        commissioner.rollbackRequiresStateTransitionDetails(TaskType.ReadOnlyClusterCreate));
    assertFalse(
        commissioner.rollbackRequiresStateTransitionDetails(
            TaskType.ReadOnlyKubernetesClusterCreate));
    assertFalse(commissioner.rollbackRequiresStateTransitionDetails(TaskType.SoftwareUpgradeYB));
    assertTrue(commissioner.rollbackRequiresStateTransitionDetails(TaskType.EditUniverse));
  }

  @Test
  public void testClusterCreateFailure() {
    UniverseDefinitionTaskParams univUTP =
        Universe.getOrBadRequest(defaultUniverse.getUniverseUUID()).getUniverseDetails();
    assertEquals(1, univUTP.clusters.size());
    UniverseDefinitionTaskParams taskParams = new UniverseDefinitionTaskParams();
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    TaskInfo taskInfo = submitTask(taskParams);
    assertEquals(Failure, taskInfo.getTaskState());
  }

  @Test
  public void testClusterOnPremCreateSuccess() {
    UniverseConfigureTaskParams taskParams = new UniverseConfigureTaskParams();
    taskParams.setUniverseUUID(onPremUniverse.getUniverseUUID());
    taskParams.currentClusterType = ClusterType.ASYNC;

    AvailabilityZone zone = AvailabilityZone.getByCode(onPremProvider, AZ_CODE);
    createOnpremInstance(zone);

    UserIntent userIntent = new UserIntent();
    userIntent.numNodes = 1;
    userIntent.replicationFactor = 1;
    userIntent.ybSoftwareVersion = "yb-version";
    userIntent.regionList = ImmutableList.of(zone.getRegion().getUuid());
    userIntent.universeName = onPremUniverse.getName();
    TestUtils.initUserIntent(
        userIntent,
        onPremProvider,
        ApiUtils.UTIL_INST_TYPE,
        ApiUtils.getDummyDeviceInfo(1, 100),
        "demo-access");

    taskParams.clusters.add(defaultUniverse.getUniverseDetails().getPrimaryCluster());
    Cluster asyncCluster = new Cluster(ClusterType.ASYNC, userIntent);
    taskParams.clusters.add(asyncCluster);
    taskParams.clusterOperation = UniverseConfigureTaskParams.ClusterOperationType.CREATE;
    PlacementInfoUtil.updateUniverseDefinition(
        taskParams, defaultCustomer.getId(), asyncCluster.uuid);

    int iter = 1;
    for (NodeDetails node : taskParams.nodeDetailsSet) {
      node.cloudInfo.private_ip = "10.9.22." + iter;
      node.tserverRpcPort = 3333;
      iter++;
    }

    TaskInfo taskInfo = submitTask(taskParams);

    verify(mockNodeManager, times(8)).nodeCommand(any(), any());

    UniverseDefinitionTaskParams univUTP =
        Universe.getOrBadRequest(onPremUniverse.getUniverseUUID()).getUniverseDetails();
    assertEquals(2, univUTP.clusters.size());
    assertNotNull(taskInfo);
    assertEquals(Success, taskInfo.getTaskState());
  }

  @Test
  public void testClusterOnPremCreateFailIfPreflightFails() {
    UniverseConfigureTaskParams taskParams = new UniverseConfigureTaskParams();
    taskParams.setUniverseUUID(onPremUniverse.getUniverseUUID());
    taskParams.currentClusterType = ClusterType.ASYNC;

    AvailabilityZone zone = AvailabilityZone.getByCode(onPremProvider, AZ_CODE);
    createOnpremInstance(zone);

    UserIntent userIntent = new UserIntent();
    userIntent.numNodes = 1;
    userIntent.replicationFactor = 1;
    userIntent.ybSoftwareVersion = "yb-version";
    userIntent.regionList = ImmutableList.of(zone.getRegion().getUuid());
    userIntent.universeName = onPremUniverse.getName();
    TestUtils.initUserIntent(
        userIntent,
        onPremProvider,
        ApiUtils.UTIL_INST_TYPE,
        ApiUtils.getDummyDeviceInfo(1, 100),
        "demo-access");

    taskParams.clusters.add(defaultUniverse.getUniverseDetails().getPrimaryCluster());
    Cluster asyncCluster = new Cluster(ClusterType.ASYNC, userIntent);
    taskParams.clusters.add(asyncCluster);
    taskParams.clusterOperation = UniverseConfigureTaskParams.ClusterOperationType.CREATE;
    PlacementInfoUtil.updateUniverseDefinition(
        taskParams, defaultCustomer.getId(), asyncCluster.uuid);
    int iter = 1;
    for (NodeDetails node : taskParams.nodeDetailsSet) {
      node.cloudInfo.private_ip = "10.9.22." + iter;
      node.tserverRpcPort = 3333;
      iter++;
    }
    preflightResponse.message = "{\"test\": false}";
    TaskInfo taskInfo = submitTask(taskParams);
    assertNotNull(taskInfo);
    assertEquals(Failure, taskInfo.getTaskState());
  }

  @Test
  public void testClusterOnPremCreateRetries() {
    UniverseConfigureTaskParams taskParams = new UniverseConfigureTaskParams();
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    taskParams.currentClusterType = ClusterType.ASYNC;
    UserIntent userIntent = new UserIntent();
    Region region = Region.create(defaultProvider, "region-2", "Region 2", "yb-image-1");
    AvailabilityZone.createOrThrow(region, "az-2", "AZ 2", "subnet-2");
    userIntent.numNodes = 1;
    userIntent.replicationFactor = 1;
    userIntent.ybSoftwareVersion = "yb-version";
    userIntent.regionList = ImmutableList.of(region.getUuid());
    userIntent.universeName = defaultUniverse.getName();
    TestUtils.initUserIntent(
        userIntent,
        defaultProvider,
        ApiUtils.UTIL_INST_TYPE,
        ApiUtils.getDummyDeviceInfo(1, 100),
        "demo-access");
    taskParams.clusters.add(defaultUniverse.getUniverseDetails().getPrimaryCluster());
    Cluster asyncCluster = new Cluster(ClusterType.ASYNC, userIntent);
    taskParams.clusters.add(asyncCluster);
    taskParams.clusterOperation = UniverseConfigureTaskParams.ClusterOperationType.CREATE;
    taskParams.expectedUniverseVersion = -1;
    taskParams.creatingUser = defaultUser;
    PlacementInfoUtil.updateUniverseDefinition(
        taskParams, defaultCustomer.getId(), asyncCluster.uuid);
    int iter = 1;
    for (NodeDetails node : taskParams.nodeDetailsSet) {
      node.cloudInfo.private_ip = "10.9.22." + iter;
      node.tserverRpcPort = 3333;
      iter++;
    }
    super.verifyTaskRetries(
        defaultCustomer,
        CustomerTask.TaskType.Create,
        CustomerTask.TargetType.Cluster,
        defaultUniverse.getUniverseUUID(),
        TaskType.ReadOnlyClusterCreate,
        taskParams);
    checkUniverseNodesStates(taskParams.getUniverseUUID());
  }
}
