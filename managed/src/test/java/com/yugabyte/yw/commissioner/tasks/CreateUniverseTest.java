// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks;

import static com.yugabyte.yw.common.RedactingService.SECRET_REPLACEMENT;
import static com.yugabyte.yw.models.TaskInfo.State.Failure;
import static com.yugabyte.yw.models.TaskInfo.State.Success;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNotNull;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertTrue;
import static org.junit.Assert.fail;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyBoolean;
import static org.mockito.ArgumentMatchers.anyLong;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.atLeastOnce;
import static org.mockito.Mockito.doAnswer;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.times;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;

import com.google.common.collect.ImmutableList;
import com.google.common.collect.ImmutableMap;
import com.google.common.net.HostAndPort;
import com.yugabyte.yw.cloud.InstanceTypeDiskLimitsUpdater;
import com.yugabyte.yw.cloud.PublicCloudConstants.Architecture;
import com.yugabyte.yw.cloud.aws.AWSCloudImpl;
import com.yugabyte.yw.commissioner.tasks.subtasks.AnsibleCreateServer;
import com.yugabyte.yw.commissioner.tasks.subtasks.DoCapacityReservation;
import com.yugabyte.yw.common.ApiUtils;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.NodeManager;
import com.yugabyte.yw.common.PlacementInfoUtil;
import com.yugabyte.yw.common.ShellResponse;
import com.yugabyte.yw.common.TestUtils;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.ProviderConfKeys;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.common.gflags.GFlagsUtil;
import com.yugabyte.yw.common.gflags.SpecificGFlags;
import com.yugabyte.yw.common.utils.ManagedLoadBalancerUtil;
import com.yugabyte.yw.forms.DatabaseSecurityFormData;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.models.AvailabilityZone;
import com.yugabyte.yw.models.CustomerTask;
import com.yugabyte.yw.models.InstanceType;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Region;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.ManagedLoadBalancer;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.NodeID;
import com.yugabyte.yw.models.helpers.PlacementInfo;
import com.yugabyte.yw.models.helpers.StateTransitionDetails;
import com.yugabyte.yw.models.helpers.TaskType;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.Comparator;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.UUID;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.stream.Collectors;
import lombok.extern.slf4j.Slf4j;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.mockito.ArgumentCaptor;
import org.mockito.Mockito;
import org.mockito.junit.MockitoJUnitRunner;
import org.yb.client.ChangeMasterClusterConfigResponse;
import org.yb.client.GetMasterClusterConfigResponse;
import org.yb.client.IsServerReadyResponse;
import org.yb.client.ListTabletServersResponse;
import org.yb.master.CatalogEntityInfo;
import play.libs.Json;

@RunWith(MockitoJUnitRunner.class)
@Slf4j
public class CreateUniverseTest extends UniverseModifyBaseTest {

  private static final List<TaskType> UNIVERSE_CREATE_TASK_SEQUENCE =
      ImmutableList.of(
          TaskType.FreezeUniverse,
          TaskType.PersistUseClockbound,
          TaskType.UpdateUniverseFields,
          TaskType.SetNodeStatus,
          TaskType.AnsibleDestroyServer,
          TaskType.MarkUniverseForHealthScriptReUpload,
          TaskType.AnsibleCreateServer,
          TaskType.AnsibleUpdateNodeInfo,
          TaskType.RunHooks, // PreNodeProvision
          TaskType.SetupYNP,
          TaskType.YNPProvisioning,
          TaskType.InstallNodeAgent,
          TaskType.SetNodeStatus,
          TaskType.RunHooks, // PostNodeProvision
          TaskType.CheckDbNodePortConnectivity,
          TaskType.CheckLocale,
          TaskType.CheckGlibc,
          TaskType.AnsibleConfigureServers,
          TaskType.ValidateGFlags,
          TaskType.AnsibleConfigureServers, // GFlags
          TaskType.AnsibleConfigureServers, // GFlags
          TaskType.SetNodeStatus,
          TaskType.ConfigureNodeExporterTls,
          TaskType.WaitForClockSync, // Ensure clock skew is low enough
          TaskType.AnsibleClusterServerCtl, // master
          TaskType.WaitForServer,
          TaskType.AnsibleClusterServerCtl, // tserver
          TaskType.WaitForServer,
          TaskType.SetNodeState,
          TaskType.WaitForMasterLeader,
          TaskType.AnsibleConfigureServers,
          TaskType.UpdatePlacementInfo,
          TaskType.WaitForServerReady,
          TaskType.WaitForServer, // wait for postgres
          TaskType.WaitForTServerHeartBeats,
          TaskType.SwamperTargetsFileUpdate,
          TaskType.CreateTable,
          TaskType.UpdateConsistencyCheck,
          TaskType.ChangeAdminPassword,
          TaskType.UniverseUpdateSucceeded,
          // CreateAlertDefinitions now runs AFTER UniverseUpdateSucceeded so alert definitions
          // are only produced for universes whose initial creation actually succeeded (the
          // preceding subtask flips creationSucceeded=true which the alert service gates on).
          TaskType.CreateAlertDefinitions);

  private static final List<TaskType> UNIVERSE_CREATE_TASK_RETRY_SEQUENCE =
      ImmutableList.of(
          TaskType.FreezeUniverse,
          TaskType.PersistUseClockbound,
          TaskType.UpdateUniverseFields,
          TaskType.ValidateGFlags,
          TaskType.ConfigureNodeExporterTls,
          TaskType.WaitForClockSync, // Ensure clock skew is low enough
          TaskType.AnsibleClusterServerCtl, // master
          TaskType.WaitForServer,
          TaskType.AnsibleClusterServerCtl, // tserver
          TaskType.WaitForServer,
          TaskType.SetNodeState,
          TaskType.WaitForMasterLeader,
          TaskType.AnsibleConfigureServers,
          TaskType.UpdatePlacementInfo,
          TaskType.WaitForServerReady,
          TaskType.WaitForServer, // wait for postgres
          TaskType.WaitForTServerHeartBeats,
          TaskType.SwamperTargetsFileUpdate,
          TaskType.CreateTable,
          TaskType.UpdateConsistencyCheck,
          TaskType.ChangeAdminPassword,
          TaskType.UniverseUpdateSucceeded,
          // See note above about CreateAlertDefinitions ordering.
          TaskType.CreateAlertDefinitions);

  private void assertTaskSequence(
      List<TaskType> sequence, Map<Integer, List<TaskInfo>> subTasksByPosition) {
    int position = 0;
    assertEquals(sequence.size(), subTasksByPosition.size());
    for (TaskType taskType : sequence) {
      List<TaskInfo> tasks = subTasksByPosition.get(position);
      assertTrue(tasks.size() > 0);
      assertEquals(taskType, tasks.get(0).getTaskType());
      position++;
    }
  }

  @Override
  @Before
  public void setUp() {
    super.setUp();

    CatalogEntityInfo.SysClusterConfigEntryPB.Builder configBuilder =
        CatalogEntityInfo.SysClusterConfigEntryPB.newBuilder().setVersion(1);
    GetMasterClusterConfigResponse mockConfigResponse =
        new GetMasterClusterConfigResponse(1111, "", configBuilder.build(), null);
    ChangeMasterClusterConfigResponse mockMasterChangeConfigResponse =
        new ChangeMasterClusterConfigResponse(1111, "", null);
    // ChangeConfigResponse mockChangeConfigResponse = mock(ChangeConfigResponse.class);
    ListTabletServersResponse mockListTabletServersResponse = mock(ListTabletServersResponse.class);
    when(mockListTabletServersResponse.getTabletServersCount()).thenReturn(10);

    try {
      when(mockClient.waitForMaster(any(), anyLong())).thenReturn(true);
      when(mockClient.getMasterClusterConfig()).thenReturn(mockConfigResponse);
      when(mockClient.changeMasterClusterConfig(any())).thenReturn(mockMasterChangeConfigResponse);
      when(mockClient.listTabletServers()).thenReturn(mockListTabletServersResponse);
      IsServerReadyResponse mockServerReadyResponse = mock(IsServerReadyResponse.class);
      when(mockServerReadyResponse.getNumNotRunningTablets()).thenReturn(0);
      when(mockClient.isServerReady(any(HostAndPort.class), anyBoolean()))
          .thenReturn(mockServerReadyResponse);
      mockClockSyncResponse(mockNodeUniverseManager);
      mockLocaleCheckResponse(mockNodeUniverseManager);
      mockDbNodePortConnectivityResponse(mockNodeUniverseManager);
    } catch (Exception e) {
      fail();
    }
    mockWaits(mockClient);
    when(mockClient.waitForServer(any(), anyLong())).thenReturn(true);
    when(mockYBClient.getUniverseClient(any())).thenReturn(mockClient);
    when(mockYBClient.getClient(any(), any())).thenReturn(mockClient);
    doAnswer(
            inv -> {
              return null;
            })
        .when(mockYcqlQueryExecutor)
        .validateAdminPassword(any(), any());
    doAnswer(
            inv -> {
              return null;
            })
        .when(mockYsqlQueryExecutor)
        .validateAdminPassword(any(), any());
    ShellResponse successResponse = new ShellResponse();
    successResponse.message = "Command output:\nCREATE TABLE";
    when(mockNodeUniverseManager.runYsqlCommand(any(), any(), any(), (any()), anyBoolean()))
        .thenReturn(successResponse);
  }

  private TaskInfo submitTask(UniverseDefinitionTaskParams taskParams) {
    try {
      UUID taskUUID = commissioner.submit(TaskType.CreateUniverse, taskParams);
      return waitForTask(taskUUID);
    } catch (InterruptedException e) {
      assertNull(e.getMessage());
    }
    return null;
  }

  private UniverseDefinitionTaskParams getTaskParams(boolean enableAuth) {
    return getTaskParams(enableAuth, defaultUniverse);
  }

  private UniverseDefinitionTaskParams getTaskParams(boolean enableAuth, Universe universe) {
    Universe result =
        Universe.saveDetails(
            universe.getUniverseUUID(),
            u -> {
              UniverseDefinitionTaskParams universeDetails = u.getUniverseDetails();
              Cluster primaryCluster = universeDetails.getPrimaryCluster();
              primaryCluster.userIntent.enableYCQL = enableAuth;
              primaryCluster.userIntent.enableYCQLAuth = enableAuth;
              primaryCluster.userIntent.ycqlPassword = "Admin@123";
              primaryCluster.userIntent.enableYSQL = enableAuth;
              primaryCluster.userIntent.enableYSQLAuth = enableAuth;
              primaryCluster.userIntent.ysqlPassword = "Admin@123";
              primaryCluster.userIntent.enableYEDIS = false;
              primaryCluster.userIntent.useSystemd = true;
              for (NodeDetails node : universeDetails.nodeDetailsSet) {
                // Reset for creation.
                node.state = NodeDetails.NodeState.ToBeAdded;
                node.isMaster = false;
                node.nodeName = null;
              }
            });
    UniverseDefinitionTaskParams universeDetails = result.getUniverseDetails();
    universeDetails.creatingUser = defaultUser;
    universeDetails.setUniverseUUID(universe.getUniverseUUID());
    universeDetails.setPreviousTaskUUID(null);
    return universeDetails;
  }

  @Test
  public void testCreateUniverseSuccess() {
    UniverseDefinitionTaskParams taskParams = getTaskParams(true);
    TaskInfo taskInfo = submitTask(taskParams);
    assertEquals(Success, taskInfo.getTaskState());
    List<TaskInfo> subTasks = taskInfo.getSubTasks();
    Map<Integer, List<TaskInfo>> subTasksByPosition =
        subTasks.stream().collect(Collectors.groupingBy(TaskInfo::getPosition));
    assertTaskSequence(UNIVERSE_CREATE_TASK_SEQUENCE, subTasksByPosition);
    // YNP lays out only the user-level unit, so every new node is recorded as USER.
    Universe.getOrBadRequest(defaultUniverse.getUniverseUUID())
        .getNodes()
        .forEach(
            n ->
                assertEquals(
                    NodeDetails.NodeExporterSystemdLevel.USER, n.nodeExporterSystemdLevel));
  }

  // Configure writes the master target on a new universe, so the master start must not plan a
  // collector refresh. The install runs during provisioning, not as ManageOtelCollector.
  @Test
  public void testCreateUniverseWithMetricsExportSkipsOtelCollectorRewrite() {
    Universe universe = enableMetricsExport(defaultUniverse.getUniverseUUID());
    UniverseDefinitionTaskParams taskParams = getTaskParams(true);
    taskParams.getPrimaryCluster().userIntent.metricsExportConfig =
        universe.getUniverseDetails().getPrimaryCluster().userIntent.metricsExportConfig;
    taskParams.otelCollectorEnabled = true;
    taskParams.arch = Architecture.x86_64;
    TaskInfo taskInfo = submitTask(taskParams);
    assertEquals(Success, taskInfo.getTaskState());
    List<TaskInfo> otelTasks =
        taskInfo.getSubTasks().stream()
            .filter(t -> t.getTaskType() == TaskType.ManageOtelCollector)
            .collect(Collectors.toList());
    assertEquals(List.of(), otelTasks);
  }

  @Test
  public void testCreateUniverseBackfillsInstanceTypeDiskLimits() throws Exception {
    factory
        .forProvider(defaultProvider)
        .setValue(ProviderConfKeys.storeInstanceTypeDiskLimits.getKey(), "true");
    InstanceType.upsert(
        defaultProvider.getUuid(), "c5.large", 2, 4.0, new InstanceType.InstanceTypeDetails());
    when(mockAWSCloudImpl.getInstanceTypeDiskLimits(any(), eq("region-1"), any()))
        .thenReturn(ImmutableMap.of("c5.large", new AWSCloudImpl.DiskLimits(81.25, 4000)));

    TaskInfo taskInfo = submitTask(getTaskParams(true));
    assertEquals(Success, taskInfo.getTaskState());
    app.injector().instanceOf(InstanceTypeDiskLimitsUpdater.class).awaitBackgroundUpdates();

    List<InstanceType.BaselineDiskLimit> limits =
        InstanceType.get(defaultProvider.getUuid(), "c5.large")
            .getInstanceTypeDetails()
            .baselineDiskLimits;
    assertEquals(1, limits.size());
    assertNull(limits.get(0).storageType);
    assertEquals(81.25, limits.get(0).throughputMBps, 0);
    assertEquals(4000, limits.get(0).iops.intValue());
  }

  @Test
  public void testCreateUniverseSucceedsWhenDiskLimitsFetchFails() throws Exception {
    factory
        .forProvider(defaultProvider)
        .setValue(ProviderConfKeys.storeInstanceTypeDiskLimits.getKey(), "true");
    InstanceType.upsert(
        defaultProvider.getUuid(), "c5.large", 2, 4.0, new InstanceType.InstanceTypeDetails());
    when(mockAWSCloudImpl.getInstanceTypeDiskLimits(any(), any(), any()))
        .thenThrow(new RuntimeException("DescribeInstanceTypes failed"));

    TaskInfo taskInfo = submitTask(getTaskParams(true));
    assertEquals(Success, taskInfo.getTaskState());
    app.injector().instanceOf(InstanceTypeDiskLimitsUpdater.class).awaitBackgroundUpdates();
    assertNull(
        InstanceType.get(defaultProvider.getUuid(), "c5.large")
            .getInstanceTypeDetails()
            .baselineDiskLimits);
  }

  @Test
  public void testCreateUniverseSkipsDiskLimitsWhenDisabled() throws Exception {
    InstanceType.upsert(
        defaultProvider.getUuid(), "c5.large", 2, 4.0, new InstanceType.InstanceTypeDetails());

    TaskInfo taskInfo = submitTask(getTaskParams(true));
    assertEquals(Success, taskInfo.getTaskState());
    app.injector().instanceOf(InstanceTypeDiskLimitsUpdater.class).awaitBackgroundUpdates();

    verify(mockAWSCloudImpl, never()).getInstanceTypeDiskLimits(any(), any(), any());
    assertNull(
        InstanceType.get(defaultProvider.getUuid(), "c5.large")
            .getInstanceTypeDetails()
            .baselineDiskLimits);
  }

  private UniverseDefinitionTaskParams getManagedLbTaskParams() {
    UniverseDefinitionTaskParams taskParams = getTaskParams(true);
    UniverseDefinitionTaskParams.UserIntent.ManagedLoadBalancerConfig lbConfig =
        new UniverseDefinitionTaskParams.UserIntent.ManagedLoadBalancerConfig();
    lbConfig.setEnablePrivate(true);
    taskParams.getPrimaryCluster().userIntent.setManagedLoadBalancer(lbConfig);
    return taskParams;
  }

  private static List<TaskType> subTaskTypes(TaskInfo taskInfo) {
    return taskInfo.getSubTasks().stream()
        .sorted(Comparator.comparing(TaskInfo::getPosition))
        .map(TaskInfo::getTaskType)
        .collect(Collectors.toList());
  }

  @Test
  public void testCreateUniverseCreatesManagedLbBeforeVmsAndRegistersNodes() {
    UniverseDefinitionTaskParams taskParams = getManagedLbTaskParams();
    // A DNS name that the user points at the load balancer.
    taskParams.getPrimaryCluster().placementInfo.cloudList.get(0).regionList.get(0).lbFQDN =
        "db.example.com";
    String lbName = ManagedLoadBalancerUtil.getPrivateName(taskParams.getPrimaryCluster().uuid);
    when(cloudAPI.ensureManagedLoadBalancer(any(), eq("region-1"), any(), any(), any(), any()))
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
        .manageNodeGroup(any(), eq("region-1"), eq(lbName), registered.capture(), any(), any());
    assertEquals(
        taskParams.nodeDetailsSet.size(),
        registered.getValue().values().stream().mapToInt(Set::size).sum());
    Universe universe = Universe.getOrBadRequest(taskParams.getUniverseUUID());
    PlacementInfo.PlacementRegion region =
        universe
            .getUniverseDetails()
            .getPrimaryCluster()
            .placementInfo
            .cloudList
            .get(0)
            .regionList
            .get(0);
    // YBA records the address that AWS gives the load balancer, and leaves lbFQDN to the user.
    assertEquals("db.example.com", region.lbFQDN);
    ManagedLoadBalancer lb =
        universe
            .getUniverseDetails()
            .getManagedLoadBalancerState()
            .find(taskParams.getPrimaryCluster().uuid, region.uuid, lbName)
            .get();
    assertEquals(lbName, lb.getName());
    assertEquals("lbi.elb.example.com", lb.getAddress());
    // Today the load balancer serves every zone of its region.
    assertEquals(
        Region.getOrBadRequest(region.uuid).getZones().stream()
            .map(AvailabilityZone::getUuid)
            .collect(Collectors.toSet()),
        new HashSet<>(lb.getAzUuids()));
  }

  @Test
  public void testCreateUniverseCreatesYbStorageDb() {
    factory.globalRuntimeConf().setValue(GlobalConfKeys.createYbStorageDb.getKey(), "true");
    when(mockYsqlQueryExecutor.executeQueryInNodeShell(any(), any(), any()))
        .thenReturn(Json.newObject().put("result", "CREATE DATABASE"));
    TaskInfo taskInfo = submitTask(getTaskParams(true));
    assertEquals(Success, taskInfo.getTaskState());
    List<TaskType> expected = new ArrayList<>(UNIVERSE_CREATE_TASK_SEQUENCE);
    expected.add(
        expected.indexOf(TaskType.UpdateConsistencyCheck) + 1, TaskType.CreateYbStorageDatabase);
    assertTaskSequence(
        expected,
        taskInfo.getSubTasks().stream().collect(Collectors.groupingBy(TaskInfo::getPosition)));
    verify(mockYsqlQueryExecutor, times(1)).executeQueryInNodeShell(any(), any(), any());
  }

  @Test
  public void testCreateFipsUniverseRebootsEachNodeOnce() {
    UniverseDefinitionTaskParams taskParams = getTaskParams(true);
    Universe.saveDetails(
        defaultUniverse.getUniverseUUID(), u -> u.getUniverseDetails().fipsEnabled = true);
    taskParams.fipsEnabled = true;
    int numNodes = taskParams.nodeDetailsSet.size();
    assertTrue(numNodes > 1);

    TaskInfo taskInfo = submitTask(taskParams);
    assertEquals(Success, taskInfo.getTaskState());
    List<TaskInfo> subTasks = taskInfo.getSubTasks();
    List<TaskInfo> reboots =
        subTasks.stream()
            .filter(t -> t.getTaskType() == TaskType.RebootServer)
            .collect(Collectors.toList());
    assertEquals(numNodes, reboots.size());
    assertEquals(1, reboots.stream().map(TaskInfo::getPosition).distinct().count());
    // A group added once per node used to leave duplicate subtasks behind in Created.
    assertTrue(subTasks.stream().allMatch(t -> t.getTaskState() == Success));
  }

  @Test
  public void testCreateUniverseWithCRAzureSuccess() {
    factory
        .globalRuntimeConf()
        .setValue(ProviderConfKeys.enableCapacityReservationAzure.getKey(), "true");

    Region region1 = Region.create(azuProvider, "region-1", "region-1", "yb-image");
    AvailabilityZone zone1 = AvailabilityZone.getOrCreate(region1, "zone-1", "zone-1", "subnet");
    Region region2 = Region.create(azuProvider, "region-2", "region-2", "yb-image");
    AvailabilityZone zone2 = AvailabilityZone.getOrCreate(region2, "zone-2", "zone-2", "subnet");
    AvailabilityZone zone3 = AvailabilityZone.getOrCreate(region2, "zone-3", "zone-3", "subnet");
    Universe universe = createUniverseForProvider("universe-test", azuProvider);
    List<AvailabilityZone> zones = Arrays.asList(zone1, zone2, zone3);
    UniverseDefinitionTaskParams taskParams = getTaskParams(false, universe);
    PlacementInfo placementInfo = new PlacementInfo();
    for (AvailabilityZone zone : zones) {
      PlacementInfoUtil.addPlacementZone(zone.getUuid(), placementInfo);
    }
    taskParams.getPrimaryCluster().placementInfo = placementInfo;
    int i = 0;
    for (NodeDetails nodeDetails : taskParams.nodeDetailsSet) {
      AvailabilityZone zone = zones.get(i++ % zones.size());
      nodeDetails.cloudInfo.az = zone.getCode();
      nodeDetails.azUuid = zone.getUuid();
    }
    String overridenInstanceType = "Standard_D8as_v4";
    UniverseDefinitionTaskParams.UserIntentOverrides userIntentOverrides =
        new UniverseDefinitionTaskParams.UserIntentOverrides();
    UniverseDefinitionTaskParams.AZOverrides azOverrides =
        new UniverseDefinitionTaskParams.AZOverrides();
    azOverrides.setInstanceType(overridenInstanceType);
    userIntentOverrides.setAzOverrides(new HashMap<>());
    userIntentOverrides.getAzOverrides().put(zone2.getUuid(), azOverrides);
    userIntentOverrides.getAzOverrides().put(zone3.getUuid(), azOverrides);
    taskParams.getPrimaryCluster().userIntent.setUserIntentOverrides(userIntentOverrides);
    UUID universeUUID = taskParams.getUniverseUUID();
    TaskInfo taskInfo = submitTask(taskParams);
    assertEquals(Success, taskInfo.getTaskState());
    universe = Universe.getOrBadRequest(universeUUID);

    Map<UUID, List<String>> nodesByAZ = new HashMap<>();
    universe
        .getNodes()
        .forEach(
            n -> {
              nodesByAZ.computeIfAbsent(n.azUuid, x -> new ArrayList<>()).add(n.nodeName);
            });
    verifyCapacityReservationAZU(
        universe.getUniverseUUID(),
        AzureReservationGroup.of(
            region1,
            Map.of(
                universe
                    .getUniverseDetails()
                    .getPrimaryCluster()
                    .userIntent
                    .getBaseInstanceType(azuProvider.getUuid()),
                Map.of("1", nodesByAZ.get(zone1.getUuid())))),
        AzureReservationGroup.of(
            region2,
            Map.of(
                overridenInstanceType,
                Map.of("2", nodesByAZ.get(zone2.getUuid()), "3", nodesByAZ.get(zone3.getUuid())))));

    List<String> nonZ1Nodes = new ArrayList<>();
    nonZ1Nodes.addAll(nodesByAZ.get(zone2.getUuid()));
    nonZ1Nodes.addAll(nodesByAZ.get(zone3.getUuid()));

    verifyNodeInteractionsCapacityReservation(
        30,
        NodeManager.NodeCommandType.Create,
        param -> ((AnsibleCreateServer.Params) param).capacityReservation,
        Map.of(
            DoCapacityReservation.getCapacityReservationGroupName(
                universeUUID,
                UniverseDefinitionTaskParams.ClusterType.PRIMARY.name(),
                region1.getCode()),
            nodesByAZ.get(zone1.getUuid()),
            DoCapacityReservation.getCapacityReservationGroupName(
                universeUUID,
                UniverseDefinitionTaskParams.ClusterType.PRIMARY.name(),
                region2.getCode()),
            nonZ1Nodes));
  }

  @Test
  public void testCreateUniverseWithCRAzureSameZoneN() {
    factory
        .globalRuntimeConf()
        .setValue(ProviderConfKeys.enableCapacityReservationAzure.getKey(), "true");

    Region region1 = Region.create(azuProvider, "us-west", "us-west", "yb-image");
    AvailabilityZone zone1 =
        AvailabilityZone.getOrCreate(region1, "us-west-1", "us-west1", "subnet");
    Region region2 = Region.create(azuProvider, "us-east", "us-east", "yb-image");
    AvailabilityZone zone2 =
        AvailabilityZone.getOrCreate(region2, "us-east-1", "us-east1", "subnet");
    Universe universe = createUniverseForProvider("universe-test", azuProvider);
    List<AvailabilityZone> zones = Arrays.asList(zone1, zone2);
    UniverseDefinitionTaskParams taskParams = getTaskParams(false, universe);
    PlacementInfo placementInfo = new PlacementInfo();
    AtomicInteger idx = new AtomicInteger();
    for (AvailabilityZone zone : zones) {
      PlacementInfoUtil.addPlacementZone(
          zone.getUuid(), placementInfo, idx.incrementAndGet(), idx.get());
    }
    taskParams.getPrimaryCluster().placementInfo = placementInfo;
    int i = 0;
    for (NodeDetails nodeDetails : taskParams.nodeDetailsSet) {
      AvailabilityZone zone = zones.get(i++ % zones.size());
      nodeDetails.cloudInfo.az = zone.getCode();
      nodeDetails.azUuid = zone.getUuid();
    }
    UUID universeUUID = taskParams.getUniverseUUID();
    TaskInfo taskInfo = submitTask(taskParams);
    assertEquals(Success, taskInfo.getTaskState());
    universe = Universe.getOrBadRequest(universeUUID);

    Map<UUID, List<String>> nodesByAZ = new HashMap<>();
    universe
        .getNodes()
        .forEach(
            n -> {
              nodesByAZ.computeIfAbsent(n.azUuid, x -> new ArrayList<>()).add(n.nodeName);
            });
    verifyCapacityReservationAZU(
        universe.getUniverseUUID(),
        AzureReservationGroup.of(
            region1,
            Map.of(
                universe
                    .getUniverseDetails()
                    .getPrimaryCluster()
                    .userIntent
                    .getBaseInstanceType(azuProvider.getUuid()),
                Map.of("1", nodesByAZ.get(zone1.getUuid())))),
        AzureReservationGroup.of(
            region2,
            Map.of(
                universe
                    .getUniverseDetails()
                    .getPrimaryCluster()
                    .userIntent
                    .getBaseInstanceType(azuProvider.getUuid()),
                Map.of("1", nodesByAZ.get(zone2.getUuid())))));

    verifyNodeInteractionsCapacityReservation(
        30,
        NodeManager.NodeCommandType.Create,
        param -> ((AnsibleCreateServer.Params) param).capacityReservation,
        Map.of(
            DoCapacityReservation.getCapacityReservationGroupName(
                universeUUID,
                UniverseDefinitionTaskParams.ClusterType.PRIMARY.name(),
                region1.getCode()),
            nodesByAZ.get(zone1.getUuid()),
            DoCapacityReservation.getCapacityReservationGroupName(
                universeUUID,
                UniverseDefinitionTaskParams.ClusterType.PRIMARY.name(),
                region2.getCode()),
            nodesByAZ.get(zone2.getUuid())));
  }

  @Test
  public void testCreateUniverseWithCRAzureFail() {
    factory
        .globalRuntimeConf()
        .setValue(ProviderConfKeys.enableCapacityReservationAzure.getKey(), "true");
    failsOnCapacityReservation = 1;

    Region region1 = Region.create(azuProvider, "region-1", "region-1", "yb-image");
    AvailabilityZone zone1 = AvailabilityZone.getOrCreate(region1, "zone-1", "zone-1", "subnet");
    Universe universe = createUniverseForProvider("universe-test", azuProvider);
    UniverseDefinitionTaskParams taskParams = getTaskParams(false, universe);
    TaskInfo taskInfo = submitTask(taskParams);
    assertEquals(Failure, taskInfo.getTaskState());

    factory
        .globalRuntimeConf()
        .setValue(GlobalConfKeys.capacityReservationMaxRetries.getKey(), "2");

    taskInfo = TaskInfo.getOrBadRequest(taskInfo.getUuid());
    taskParams = Json.fromJson(taskInfo.getTaskParams(), UniverseDefinitionTaskParams.class);
    taskParams.setPreviousTaskUUID(taskInfo.getUuid());
    // Retry the task.
    taskInfo = submitTask(taskParams);
    assertEquals(Success, taskInfo.getTaskState());
  }

  @Test
  public void testCreateUniverseWithCRAzureUnsupportedTypeSuccess() {
    factory
        .globalRuntimeConf()
        .setValue(ProviderConfKeys.enableCapacityReservationAzure.getKey(), "true");

    Region region1 = Region.create(azuProvider, "region-1", "region-1", "yb-image");
    AvailabilityZone zone1 = AvailabilityZone.getOrCreate(region1, "zone-1", "zone-1", "subnet");
    Region region2 = Region.create(azuProvider, "region-2", "region-2", "yb-image");
    AvailabilityZone zone2 = AvailabilityZone.getOrCreate(region2, "zone-2", "zone-2", "subnet");
    AvailabilityZone zone3 = AvailabilityZone.getOrCreate(region2, "zone-3", "zone-3", "subnet");
    Universe universe = createUniverseForProvider("universe-test", azuProvider);
    List<AvailabilityZone> zones = Arrays.asList(zone1, zone2, zone3);
    UniverseDefinitionTaskParams taskParams = getTaskParams(false, universe);
    PlacementInfo placementInfo = new PlacementInfo();
    for (AvailabilityZone zone : zones) {
      PlacementInfoUtil.addPlacementZone(zone.getUuid(), placementInfo);
    }
    taskParams.getPrimaryCluster().placementInfo = placementInfo;
    int i = 0;
    for (NodeDetails nodeDetails : taskParams.nodeDetailsSet) {
      AvailabilityZone zone = zones.get(i++ % zones.size());
      nodeDetails.cloudInfo.az = zone.getCode();
      nodeDetails.azUuid = zone.getUuid();
    }
    String overridenInstanceType = "Standard_D2"; // Unsupported type.
    UniverseDefinitionTaskParams.UserIntentOverrides userIntentOverrides =
        new UniverseDefinitionTaskParams.UserIntentOverrides();
    UniverseDefinitionTaskParams.AZOverrides azOverrides =
        new UniverseDefinitionTaskParams.AZOverrides();
    azOverrides.setInstanceType(overridenInstanceType);
    userIntentOverrides.setAzOverrides(new HashMap<>());
    userIntentOverrides.getAzOverrides().put(zone2.getUuid(), azOverrides);
    userIntentOverrides.getAzOverrides().put(zone3.getUuid(), azOverrides);
    taskParams.getPrimaryCluster().userIntent.setUserIntentOverrides(userIntentOverrides);
    UUID universeUUID = taskParams.getUniverseUUID();
    TaskInfo taskInfo = submitTask(taskParams);
    assertEquals(Success, taskInfo.getTaskState());
    universe = Universe.getOrBadRequest(universeUUID);

    Map<UUID, List<String>> nodesByAZ = new HashMap<>();
    universe
        .getNodes()
        .forEach(
            n -> {
              nodesByAZ.computeIfAbsent(n.azUuid, x -> new ArrayList<>()).add(n.nodeName);
            });
    verifyCapacityReservationAZU(
        universe.getUniverseUUID(),
        AzureReservationGroup.of(
            region1,
            Map.of(
                universe
                    .getUniverseDetails()
                    .getPrimaryCluster()
                    .userIntent
                    .getBaseInstanceType(azuProvider.getUuid()),
                Map.of("1", nodesByAZ.get(zone1.getUuid())))));

    String region2Group =
        DoCapacityReservation.getCapacityReservationGroupName(
            universeUUID,
            UniverseDefinitionTaskParams.ClusterType.PRIMARY.name(),
            region2.getCode());
    verify(azuResourceGroupApiClient, times(0))
        .createCapacityReservation(
            Mockito.eq(region2Group),
            Mockito.eq(region2.getCode()),
            Mockito.anyString(),
            Mockito.anyString(),
            Mockito.anyString(),
            Mockito.anyInt(),
            Mockito.anyMap());

    verifyNodeInteractionsCapacityReservation(
        30,
        NodeManager.NodeCommandType.Create,
        param -> ((AnsibleCreateServer.Params) param).capacityReservation,
        Map.of(
            DoCapacityReservation.getCapacityReservationGroupName(
                universeUUID,
                UniverseDefinitionTaskParams.ClusterType.PRIMARY.name(),
                region1.getCode()),
            nodesByAZ.get(zone1.getUuid())));
  }

  @Test
  public void testCreateUniverseWithCapacityReservationAwsSuccess() {

    factory
        .globalRuntimeConf()
        .setValue(ProviderConfKeys.enableCapacityReservationAws.getKey(), "true");
    Region region1 = Region.getByCode(defaultProvider, "region-1");
    AvailabilityZone zone1 = AvailabilityZone.getOrCreate(region1, "az-1", "az 1", "subnet");
    Region region2 = Region.create(defaultProvider, "region-2", "region-2", "yb-image");
    AvailabilityZone zone2 = AvailabilityZone.getOrCreate(region2, "az-4", "az 4", "subnet");
    AvailabilityZone zone3 = AvailabilityZone.getOrCreate(region2, "az-5", "az 5", "subnet");
    Universe universe = createUniverseForProvider("universe-test", defaultProvider);
    List<AvailabilityZone> zones = Arrays.asList(zone1, zone2, zone3);
    UniverseDefinitionTaskParams taskParams = getTaskParams(false, universe);
    PlacementInfo placementInfo = new PlacementInfo();
    for (AvailabilityZone zone : zones) {
      PlacementInfoUtil.addPlacementZone(zone.getUuid(), placementInfo);
    }
    taskParams.getPrimaryCluster().placementInfo = placementInfo;
    int i = 0;
    for (NodeDetails nodeDetails : taskParams.nodeDetailsSet) {
      AvailabilityZone zone = zones.get(i++ % zones.size());
      nodeDetails.cloudInfo.az = zone.getCode();
      nodeDetails.azUuid = zone.getUuid();
    }
    String overridenInstanceType = "m5.large";
    UniverseDefinitionTaskParams.UserIntentOverrides userIntentOverrides =
        new UniverseDefinitionTaskParams.UserIntentOverrides();
    UniverseDefinitionTaskParams.AZOverrides azOverrides =
        new UniverseDefinitionTaskParams.AZOverrides();
    azOverrides.setInstanceType(overridenInstanceType);
    userIntentOverrides.setAzOverrides(new HashMap<>());
    userIntentOverrides.getAzOverrides().put(zone2.getUuid(), azOverrides);
    userIntentOverrides.getAzOverrides().put(zone3.getUuid(), azOverrides);
    taskParams.getPrimaryCluster().userIntent.setUserIntentOverrides(userIntentOverrides);
    UUID universeUUID = taskParams.getUniverseUUID();
    TaskInfo taskInfo = submitTask(taskParams);
    assertEquals(Success, taskInfo.getTaskState());
    universe = Universe.getOrBadRequest(universeUUID);

    Map<UUID, List<String>> nodesByAZ = new HashMap<>();
    universe
        .getNodes()
        .forEach(
            n -> {
              nodesByAZ.computeIfAbsent(n.azUuid, x -> new ArrayList<>()).add(n.nodeName);
            });

    verifyCapacityReservationAws(
        universe.getUniverseUUID(),
        Map.of(
            universe
                .getUniverseDetails()
                .getPrimaryCluster()
                .userIntent
                .getBaseInstanceType(defaultProvider.getUuid()),
            Map.of("1", new ZoneData("region-1", nodesByAZ.get(zone1.getUuid())))),
        Map.of(
            overridenInstanceType,
            Map.of(
                "4", new ZoneData("region-2", nodesByAZ.get(zone2.getUuid())),
                "5", new ZoneData("region-2", nodesByAZ.get(zone3.getUuid())))));

    verifyNodeInteractionsCapacityReservation(
        27,
        NodeManager.NodeCommandType.Create,
        param -> ((AnsibleCreateServer.Params) param).capacityReservation,
        Map.of(
            DoCapacityReservation.getZoneInstanceCapacityReservationName(
                universe.getUniverseUUID(),
                UniverseDefinitionTaskParams.ClusterType.PRIMARY.name(),
                "az-1",
                universe
                    .getUniverseDetails()
                    .getPrimaryCluster()
                    .userIntent
                    .getBaseInstanceType(defaultProvider.getUuid())),
            nodesByAZ.get(zone1.getUuid()),
            DoCapacityReservation.getZoneInstanceCapacityReservationName(
                universe.getUniverseUUID(),
                UniverseDefinitionTaskParams.ClusterType.PRIMARY.name(),
                "az-4",
                universe
                    .getUniverseDetails()
                    .getPrimaryCluster()
                    .userIntent
                    .getBaseInstanceType(defaultProvider.getUuid())),
            nodesByAZ.get(zone2.getUuid()),
            DoCapacityReservation.getZoneInstanceCapacityReservationName(
                universe.getUniverseUUID(),
                UniverseDefinitionTaskParams.ClusterType.PRIMARY.name(),
                "az-5",
                universe
                    .getUniverseDetails()
                    .getPrimaryCluster()
                    .userIntent
                    .getBaseInstanceType(defaultProvider.getUuid())),
            nodesByAZ.get(zone3.getUuid())));
  }

  @Test
  public void testCreateUniverseWithCapacityReservationOciSuccess() {
    factory
        .globalRuntimeConf()
        .setValue(ProviderConfKeys.enableCapacityReservationOci.getKey(), "true");
    Provider ociProvider = ModelFactory.ociProvider(defaultCustomer);
    Region region = Region.create(ociProvider, "region-1", "region-1", "yb-image");
    List<AvailabilityZone> zones =
        Arrays.asList(
            AvailabilityZone.getOrCreate(region, "ad-1", "AD 1", "subnet"),
            AvailabilityZone.getOrCreate(region, "ad-2", "AD 2", "subnet"));
    Universe universe = createUniverseForProvider("universe-test", ociProvider);
    UniverseDefinitionTaskParams taskParams = getTaskParams(false, universe);
    PlacementInfo placementInfo = new PlacementInfo();
    zones.forEach(zone -> PlacementInfoUtil.addPlacementZone(zone.getUuid(), placementInfo));
    taskParams.getPrimaryCluster().placementInfo = placementInfo;
    int i = 0;
    for (NodeDetails nodeDetails : taskParams.nodeDetailsSet) {
      AvailabilityZone zone = zones.get(i++ % zones.size());
      nodeDetails.cloudInfo.az = zone.getCode();
      nodeDetails.azUuid = zone.getUuid();
    }
    TaskInfo taskInfo = submitTask(taskParams);
    assertEquals(Success, taskInfo.getTaskState());

    universe = Universe.getOrBadRequest(taskParams.getUniverseUUID());
    String instanceType =
        universe
            .getUniverseDetails()
            .getPrimaryCluster()
            .userIntent
            .getBaseInstanceType(ociProvider.getUuid());
    String providerStr = DoCapacityReservation.getProviderStr(ociProvider, universe);
    for (AvailabilityZone zone : zones) {
      long nodesInZone =
          universe.getNodes().stream().filter(n -> zone.getUuid().equals(n.azUuid)).count();
      String reservationName =
          DoCapacityReservation.getZoneInstanceCapacityReservationName(
              universe.getUniverseUUID(), providerStr, zone.getCode(), instanceType);
      verify(cloudAPI)
          .createCapacityReservation(
              eq(ociProvider),
              eq(reservationName),
              eq("region-1"),
              eq(zone.getCode()),
              eq(instanceType),
              eq((int) nodesInZone),
              eq(
                  Map.of(
                      "universe-name",
                      "universe-test",
                      "universe-uuid",
                      universe.getUniverseUUID().toString())));
      // The mock returns the name as the reservation ID; it is released once the nodes exist.
      verify(cloudAPI).deleteCapacityReservation(ociProvider, "region-1", reservationName);
    }
  }

  @Test
  public void testCreateUniverseRRWithCRAzureSuccess() {
    factory
        .globalRuntimeConf()
        .setValue(ProviderConfKeys.enableCapacityReservationAzure.getKey(), "true");

    Region region1 = Region.create(azuProvider, "region-1", "region-1", "yb-image");
    AvailabilityZone zone1 = AvailabilityZone.getOrCreate(region1, "zone-1", "zone-1", "subnet");
    Region region2 = Region.create(azuProvider, "region-2", "region-2", "yb-image");
    AvailabilityZone zone2 = AvailabilityZone.getOrCreate(region2, "zone-2", "zone-2", "subnet");
    AvailabilityZone zone3 = AvailabilityZone.getOrCreate(region2, "zone-3", "zone-3", "subnet");
    AvailabilityZone zone4 = AvailabilityZone.getOrCreate(region2, "zone-4", "zone-4", "subnet");

    Universe universe = createUniverseForProvider("universe-test", azuProvider);
    String rrInstanceType = "Standard_D4as_v4";

    UniverseDefinitionTaskParams.UserIntent rrIntent =
        universe.getUniverseDetails().getPrimaryCluster().userIntent.clone();
    TestUtils.existingProviderInitializer(rrIntent).setInstanceType(rrInstanceType);
    PlacementInfo pi = new PlacementInfo();
    PlacementInfoUtil.addPlacementZone(zone2.getUuid(), pi, 1, 1, false);
    PlacementInfoUtil.addPlacementZone(zone3.getUuid(), pi, 1, 1, true);
    PlacementInfoUtil.addPlacementZone(zone4.getUuid(), pi, 1, 1, false);

    universe =
        Universe.saveDetails(
            universe.getUniverseUUID(), ApiUtils.mockUniverseUpdaterWithReadReplica(rrIntent, pi));

    UniverseDefinitionTaskParams taskParams = getTaskParams(false, universe);
    UUID universeUUID = taskParams.getUniverseUUID();
    TaskInfo taskInfo = submitTask(taskParams);
    assertEquals(Success, taskInfo.getTaskState());
    universe = Universe.getOrBadRequest(universeUUID);

    Map<String, String> readonlyNodes = new HashMap<>();
    UUID rrClusterID = universe.getUniverseDetails().getReadOnlyClusters().get(0).uuid;

    universe
        .getNodesInCluster(rrClusterID)
        .forEach(
            n -> {
              String zoneID =
                  String.valueOf(
                      DoCapacityReservation.extractZoneNumber(
                          AvailabilityZone.getOrBadRequest(n.azUuid).getCode()));
              readonlyNodes.put(zoneID, n.nodeName);
            });

    verifyCapacityReservationAZU(
        universe.getUniverseUUID(),
        AzureReservationGroup.of(
            region1,
            Map.of(
                universe
                    .getUniverseDetails()
                    .getPrimaryCluster()
                    .userIntent
                    .getBaseInstanceType(azuProvider.getUuid()),
                Map.of("1", Arrays.asList("host-n1", "host-n2", "host-n3")))),
        AzureReservationGroup.of(
            region2,
            Map.of(
                rrInstanceType,
                Map.of(
                    "2", Arrays.asList(readonlyNodes.get("2")),
                    "3", Arrays.asList(readonlyNodes.get("3")),
                    "4", Arrays.asList(readonlyNodes.get("4"))))));

    verifyNodeInteractionsCapacityReservation(
        60,
        NodeManager.NodeCommandType.Create,
        params -> ((AnsibleCreateServer.Params) params).capacityReservation,
        Map.of(
            DoCapacityReservation.getCapacityReservationGroupName(
                universeUUID,
                UniverseDefinitionTaskParams.ClusterType.PRIMARY.name(),
                region1.getCode()),
            Arrays.asList("host-n1", "host-n2", "host-n3"),
            DoCapacityReservation.getCapacityReservationGroupName(
                universeUUID,
                UniverseDefinitionTaskParams.ClusterType.PRIMARY.name(),
                region2.getCode()),
            Arrays.asList("host-readonly1-n1", "host-readonly1-n2", "host-readonly1-n3")));
  }

  @Test
  public void testCreateUniverseRRWithCRAwsSuccess() {
    factory
        .globalRuntimeConf()
        .setValue(ProviderConfKeys.enableCapacityReservationAws.getKey(), "true");

    Region region1 = Region.getByCode(defaultProvider, "region-1");
    AvailabilityZone zone1 = AvailabilityZone.getOrCreate(region1, "az-1", "az 1", "subnet");
    Region region2 = Region.create(defaultProvider, "region-2", "region-2", "yb-image");
    AvailabilityZone zone2 = AvailabilityZone.getOrCreate(region2, "az-4", "az 4", "subnet");
    AvailabilityZone zone3 = AvailabilityZone.getOrCreate(region2, "az-5", "az 5", "subnet");
    AvailabilityZone zone4 = AvailabilityZone.getOrCreate(region2, "az-6", "az 6", "subnet");

    Universe universe = createUniverseForProvider("universe-test", defaultProvider);
    String rrInstanceType = "m5.large";

    UniverseDefinitionTaskParams.UserIntent rrIntent =
        universe.getUniverseDetails().getPrimaryCluster().userIntent.clone();

    TestUtils.existingProviderInitializer(rrIntent).setInstanceType(rrInstanceType);
    PlacementInfo pi = new PlacementInfo();
    PlacementInfoUtil.addPlacementZone(zone2.getUuid(), pi, 1, 1, false);
    PlacementInfoUtil.addPlacementZone(zone3.getUuid(), pi, 1, 1, true);
    PlacementInfoUtil.addPlacementZone(zone4.getUuid(), pi, 1, 1, false);

    universe =
        Universe.saveDetails(
            universe.getUniverseUUID(), ApiUtils.mockUniverseUpdaterWithReadReplica(rrIntent, pi));

    UniverseDefinitionTaskParams taskParams = getTaskParams(false, universe);
    UUID universeUUID = taskParams.getUniverseUUID();
    TaskInfo taskInfo = submitTask(taskParams);
    assertEquals(Success, taskInfo.getTaskState());
    universe = Universe.getOrBadRequest(universeUUID);

    Map<String, String> readonlyNodes = new HashMap<>();
    UUID rrClusterID = universe.getUniverseDetails().getReadOnlyClusters().get(0).uuid;

    universe
        .getNodesInCluster(rrClusterID)
        .forEach(
            n -> {
              String zoneID =
                  String.valueOf(
                      DoCapacityReservation.extractZoneNumber(
                          AvailabilityZone.getOrBadRequest(n.azUuid).getCode()));
              readonlyNodes.put(zoneID, n.nodeName);
            });

    verifyCapacityReservationAws(
        universe.getUniverseUUID(),
        Map.of(
            universe
                .getUniverseDetails()
                .getPrimaryCluster()
                .userIntent
                .getBaseInstanceType(defaultProvider.getUuid()),
            Map.of("1", new ZoneData("region-1", Arrays.asList("host-n3", "host-n2", "host-n1")))),
        Map.of(
            rrInstanceType,
            Map.of(
                "4", new ZoneData("region-2", Arrays.asList(readonlyNodes.get("4"))),
                "5", new ZoneData("region-2", Arrays.asList(readonlyNodes.get("5"))),
                "6", new ZoneData("region-2", Arrays.asList(readonlyNodes.get("6"))))));

    verifyNodeInteractionsCapacityReservation(
        54,
        NodeManager.NodeCommandType.Create,
        param -> ((AnsibleCreateServer.Params) param).capacityReservation,
        Map.of(
            DoCapacityReservation.getZoneInstanceCapacityReservationName(
                universe.getUniverseUUID(),
                UniverseDefinitionTaskParams.ClusterType.PRIMARY.name(),
                "az-1",
                universe
                    .getUniverseDetails()
                    .getPrimaryCluster()
                    .userIntent
                    .getBaseInstanceType(defaultProvider.getUuid())),
            Arrays.asList("host-n1", "host-n2", "host-n3"),
            DoCapacityReservation.getZoneInstanceCapacityReservationName(
                universe.getUniverseUUID(),
                UniverseDefinitionTaskParams.ClusterType.PRIMARY.name(),
                "az-4",
                rrInstanceType),
            Arrays.asList(readonlyNodes.get("4")),
            DoCapacityReservation.getZoneInstanceCapacityReservationName(
                universe.getUniverseUUID(),
                UniverseDefinitionTaskParams.ClusterType.PRIMARY.name(),
                "az-5",
                rrInstanceType),
            Arrays.asList(readonlyNodes.get("5")),
            DoCapacityReservation.getZoneInstanceCapacityReservationName(
                universe.getUniverseUUID(),
                UniverseDefinitionTaskParams.ClusterType.PRIMARY.name(),
                "az-6",
                rrInstanceType),
            Arrays.asList(readonlyNodes.get("6"))));
  }

  @Test
  public void testCreateUniverseRetrySuccess() {
    // Fail the task for the first run.
    when(mockClient.waitForServer(any(), anyLong()))
        .thenThrow(new RuntimeException())
        .thenReturn(true);
    UniverseDefinitionTaskParams taskParams = getTaskParams(true);
    TaskInfo taskInfo = submitTask(taskParams);
    assertEquals(Failure, taskInfo.getTaskState());
    List<TaskInfo> subTasks = taskInfo.getSubTasks();
    Map<Integer, List<TaskInfo>> subTasksByPosition =
        subTasks.stream().collect(Collectors.groupingBy(TaskInfo::getPosition));
    assertTaskSequence(UNIVERSE_CREATE_TASK_SEQUENCE, subTasksByPosition);
    taskInfo = TaskInfo.getOrBadRequest(taskInfo.getUuid());
    taskParams = Json.fromJson(taskInfo.getTaskParams(), UniverseDefinitionTaskParams.class);
    taskParams.setPreviousTaskUUID(taskInfo.getUuid());
    // Retry the task.
    taskInfo = submitTask(taskParams);
    assertEquals(Success, taskInfo.getTaskState());
    subTasks = taskInfo.getSubTasks();
    subTasksByPosition = subTasks.stream().collect(Collectors.groupingBy(TaskInfo::getPosition));
    assertTaskSequence(UNIVERSE_CREATE_TASK_RETRY_SEQUENCE, subTasksByPosition);
  }

  @Test
  public void testCreateUniverseStoredParamsKeepSensitiveGFlags() {
    factory
        .globalRuntimeConf()
        .setValue(GlobalConfKeys.enableGFlagsSensitiveDataApiRedaction.getKey(), "true");
    String hba =
        "host all all 0.0.0.0/0 ldap ldapserver=ldap.example.com ldapbindpasswd=hba-secret";
    Map<String, String> tserverGFlags =
        Map.of("ycql_ldap_bind_passwd", "ycql-ldap-secret", GFlagsUtil.YSQL_HBA_CONF_CSV, hba);
    UniverseDefinitionTaskParams taskParams = getTaskParams(true);
    taskParams.getPrimaryCluster().userIntent.specificGFlags =
        SpecificGFlags.construct(Map.of(), tserverGFlags);
    TaskInfo taskInfo = submitTask(taskParams);
    assertEquals(Success, taskInfo.getTaskState());

    // CreateUniverse re-saves its params mid-task, and retries and reruns read them back.
    taskInfo = TaskInfo.getOrBadRequest(taskInfo.getUuid());
    UniverseDefinitionTaskParams stored =
        Json.fromJson(taskInfo.getTaskParams(), UniverseDefinitionTaskParams.class);
    Cluster primary = stored.getPrimaryCluster();
    assertEquals(SECRET_REPLACEMENT, primary.userIntent.ysqlPassword);
    assertEquals(SECRET_REPLACEMENT, primary.userIntent.ycqlPassword);
    Map<String, String> storedGFlags =
        GFlagsUtil.getGFlagsForNode(
            null, UniverseTaskBase.ServerType.TSERVER, primary, stored.clusters);
    tserverGFlags.forEach((name, value) -> assertEquals(value, storedGFlags.get(name)));
  }

  @Test
  public void testCreateUniverseCheckpointHasNoAdminPasswords() {
    // Fail the first run after the freeze, so the checkpoint stays for the retry.
    when(mockClient.waitForServer(any(), anyLong()))
        .thenThrow(new RuntimeException())
        .thenReturn(true);
    String hba =
        "host all all 0.0.0.0/0 ldap ldapserver=ldap.example.com ldapbindpasswd=hba-secret";
    Map<String, String> tserverGFlags =
        Map.of("ycql_ldap_bind_passwd", "ycql-ldap-secret", GFlagsUtil.YSQL_HBA_CONF_CSV, hba);
    UniverseDefinitionTaskParams taskParams = getTaskParams(true);
    taskParams.getPrimaryCluster().userIntent.specificGFlags =
        SpecificGFlags.construct(Map.of(), tserverGFlags);
    TaskInfo taskInfo = submitTask(taskParams);
    assertEquals(Failure, taskInfo.getTaskState());

    StateTransitionDetails details =
        Universe.getOrBadRequest(defaultUniverse.getUniverseUUID()).getStateTransitionDetails();
    assertNotNull(details);
    String checkpoint = details.getDelta().toString();
    assertFalse(checkpoint, checkpoint.contains("Admin@123"));
    // A rollback restores the gflags from the checkpoint, so they stay real there.
    tserverGFlags.values().forEach(v -> assertTrue(checkpoint, checkpoint.contains(v)));

    taskInfo = TaskInfo.getOrBadRequest(taskInfo.getUuid());
    taskParams = Json.fromJson(taskInfo.getTaskParams(), UniverseDefinitionTaskParams.class);
    taskParams.setPreviousTaskUUID(taskInfo.getUuid());
    taskInfo = submitTask(taskParams);
    assertEquals(Success, taskInfo.getTaskState());
    assertNull(
        Universe.getOrBadRequest(defaultUniverse.getUniverseUUID()).getStateTransitionDetails());
    // The retry sets the real passwords on the DB, not the REDACTED ones it stores.
    ArgumentCaptor<DatabaseSecurityFormData> ysql =
        ArgumentCaptor.forClass(DatabaseSecurityFormData.class);
    verify(mockYsqlQueryExecutor, atLeastOnce()).validateAdminPassword(any(), ysql.capture());
    ArgumentCaptor<DatabaseSecurityFormData> ycql =
        ArgumentCaptor.forClass(DatabaseSecurityFormData.class);
    verify(mockYcqlQueryExecutor, atLeastOnce()).validateAdminPassword(any(), ycql.capture());
    assertTrue(ysql.getAllValues().stream().anyMatch(d -> "Admin@123".equals(d.ysqlAdminPassword)));
    assertTrue(ycql.getAllValues().stream().anyMatch(d -> "Admin@123".equals(d.ycqlAdminPassword)));
    assertTrue(
        ysql.getAllValues().stream()
            .noneMatch(d -> SECRET_REPLACEMENT.equals(d.ysqlAdminPassword)));
    assertTrue(
        ycql.getAllValues().stream()
            .noneMatch(d -> SECRET_REPLACEMENT.equals(d.ycqlAdminPassword)));
  }

  @Test
  public void testCreateUniverseRetryFailure() {
    UniverseDefinitionTaskParams taskParams = getTaskParams(true);
    Cluster primaryCluster = taskParams.getPrimaryCluster();
    TaskInfo taskInfo = submitTask(taskParams);
    assertEquals(Success, taskInfo.getTaskState());
    List<TaskInfo> subTasks = taskInfo.getSubTasks();
    Map<Integer, List<TaskInfo>> subTasksByPosition =
        subTasks.stream().collect(Collectors.groupingBy(TaskInfo::getPosition));
    assertTaskSequence(UNIVERSE_CREATE_TASK_SEQUENCE, subTasksByPosition);
    taskInfo = TaskInfo.getOrBadRequest(taskInfo.getUuid());
    taskParams = Json.fromJson(taskInfo.getTaskParams(), UniverseDefinitionTaskParams.class);
    taskParams.setPreviousTaskUUID(taskInfo.getUuid());
    primaryCluster.userIntent.enableYCQL = true;
    primaryCluster.userIntent.enableYCQLAuth = true;
    primaryCluster.userIntent.ycqlPassword = "Admin@123";
    primaryCluster.userIntent.enableYSQL = true;
    primaryCluster.userIntent.enableYSQLAuth = true;
    primaryCluster.userIntent.ysqlPassword = "Admin@123";
    primaryCluster.userIntent.useSystemd = true;
    taskInfo = submitTask(taskParams);
    // Task is already successful, so the passwords must have been cleared.
    assertEquals(Failure, taskInfo.getTaskState());
  }

  @Test
  public void testCreateDedicatedUniverseSuccess() {
    UniverseDefinitionTaskParams taskParams = getTaskParams(true);
    taskParams.getPrimaryCluster().userIntent.dedicatedNodes = true;
    PlacementInfoUtil.SelectMastersResult selectMastersResult =
        PlacementInfoUtil.selectMasters(
            null, taskParams.nodeDetailsSet, n -> true, true, taskParams.clusters);
    selectMastersResult.addedMasters.forEach(taskParams.nodeDetailsSet::add);
    PlacementInfoUtil.dedicateNodes(taskParams.nodeDetailsSet);
    TaskInfo taskInfo = submitTask(taskParams);
    assertEquals(Success, taskInfo.getTaskState());
    defaultUniverse = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    Map<UniverseTaskBase.ServerType, List<NodeDetails>> byDedicatedType =
        defaultUniverse.getNodes().stream().collect(Collectors.groupingBy(n -> n.dedicatedTo));
    List<NodeDetails> masterNodes = byDedicatedType.get(UniverseTaskBase.ServerType.MASTER);
    List<NodeDetails> tserverNodes = byDedicatedType.get(UniverseTaskBase.ServerType.TSERVER);
    assertEquals(
        defaultUniverse.getUniverseDetails().getPrimaryCluster().userIntent.replicationFactor,
        masterNodes.size());
    assertEquals(
        defaultUniverse.getUniverseDetails().getPrimaryCluster().userIntent.numNodes,
        tserverNodes.size());
    for (NodeDetails masterNode : masterNodes) {
      assertTrue(masterNode.isMaster);
      assertFalse(masterNode.isTserver);
    }
    for (NodeDetails tserverNode : tserverNodes) {
      assertFalse(tserverNode.isMaster);
      assertTrue(tserverNode.isTserver);
    }
  }

  @Test
  public void testCreateUniverseWithReadReplicaSuccess() {
    UniverseDefinitionTaskParams taskParams = getTaskParams(true);
    UniverseDefinitionTaskParams.UserIntent intent =
        taskParams.getPrimaryCluster().userIntent.clone();
    intent.replicationFactor = 1;
    intent.numNodes = 1;
    PlacementInfo placementInfo =
        PlacementInfoUtil.getPlacementInfo(
            UniverseDefinitionTaskParams.ClusterType.ASYNC,
            intent,
            1,
            null,
            Collections.emptyList());
    Universe updated =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            ApiUtils.mockUniverseUpdaterWithReadReplica(intent, placementInfo));
    taskParams.clusters.add(updated.getUniverseDetails().getReadOnlyClusters().get(0));
    taskParams.nodeDetailsSet = updated.getUniverseDetails().nodeDetailsSet;
    taskParams.nodeDetailsSet.forEach(
        node -> {
          node.nodeName = null;
          node.state = NodeDetails.NodeState.ToBeAdded;
        });
    TaskInfo taskInfo = submitTask(taskParams);
    assertEquals(Success, taskInfo.getTaskState());
    int tserversStarted =
        (int)
            taskInfo.getSubTasks().stream()
                .filter(t -> t.getTaskType() == TaskType.AnsibleClusterServerCtl)
                .map(t -> t.getTaskParams())
                .filter(t -> t.has("process") && t.get("process").asText().equals("tserver"))
                .filter(t -> t.has("command") && t.get("command").asText().equals("start"))
                .count();
    assertEquals(taskParams.getPrimaryCluster().userIntent.numNodes + 1, tserversStarted);
  }

  @Test
  public void testCreateUniverseRetries() {
    factory
        .forUniverse(defaultUniverse)
        .setValue(UniverseConfKeys.enableComprehensivePrechecks.getKey(), "false");
    UniverseDefinitionTaskParams taskParams = getTaskParams(true);
    UniverseDefinitionTaskParams.UserIntent intent =
        taskParams.getPrimaryCluster().userIntent.clone();
    intent.replicationFactor = 1;
    intent.numNodes = 1;
    PlacementInfo placementInfo =
        PlacementInfoUtil.getPlacementInfo(
            UniverseDefinitionTaskParams.ClusterType.ASYNC,
            intent,
            1,
            null,
            Collections.emptyList());
    Universe updated =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            ApiUtils.mockUniverseUpdaterWithReadReplica(intent, placementInfo));
    taskParams.clusters.add(updated.getUniverseDetails().getReadOnlyClusters().get(0));
    taskParams.nodeDetailsSet = updated.getUniverseDetails().nodeDetailsSet;
    taskParams.nodeDetailsSet.forEach(
        node -> {
          node.nodeName = null;
          node.state = NodeDetails.NodeState.ToBeAdded;
        });
    super.verifyTaskRetries(
        defaultCustomer,
        CustomerTask.TaskType.Create,
        CustomerTask.TargetType.Universe,
        updated.getUniverseUUID(),
        TaskType.CreateUniverse,
        taskParams);
    checkUniverseNodesStates(updated.getUniverseUUID());
  }

  @Test
  public void testCreateUniverseWithCapacityReservationGcpSuccess() throws Exception {

    factory
        .globalRuntimeConf()
        .setValue(ProviderConfKeys.enableCapacityReservationGcp.getKey(), "true");
    Region region1 = Region.create(gcpProvider, "region-1", "region-1", "yb-image");
    AvailabilityZone zone1 = AvailabilityZone.getOrCreate(region1, "az-1", "az 1", "subnet");
    Region region2 = Region.create(gcpProvider, "region-2", "region-2", "yb-image");
    AvailabilityZone zone2 = AvailabilityZone.getOrCreate(region2, "az-4", "az 4", "subnet");
    AvailabilityZone zone3 = AvailabilityZone.getOrCreate(region2, "az-5", "az 5", "subnet");
    Universe universe = createUniverseForProvider("universe-test", gcpProvider);
    List<AvailabilityZone> zones = Arrays.asList(zone1, zone2, zone3);
    UniverseDefinitionTaskParams taskParams = getTaskParams(false, universe);
    PlacementInfo placementInfo = new PlacementInfo();
    for (AvailabilityZone zone : zones) {
      PlacementInfoUtil.addPlacementZone(zone.getUuid(), placementInfo);
    }
    taskParams.getPrimaryCluster().placementInfo = placementInfo;
    int i = 0;
    for (NodeDetails nodeDetails : taskParams.nodeDetailsSet) {
      AvailabilityZone zone = zones.get(i++ % zones.size());
      nodeDetails.cloudInfo.az = zone.getCode();
      nodeDetails.azUuid = zone.getUuid();
    }
    String overridenInstanceType = "n2-standard-8";
    UniverseDefinitionTaskParams.UserIntentOverrides userIntentOverrides =
        new UniverseDefinitionTaskParams.UserIntentOverrides();
    UniverseDefinitionTaskParams.AZOverrides azOverrides =
        new UniverseDefinitionTaskParams.AZOverrides();
    azOverrides.setInstanceType(overridenInstanceType);
    userIntentOverrides.setAzOverrides(new HashMap<>());
    userIntentOverrides.getAzOverrides().put(zone2.getUuid(), azOverrides);
    userIntentOverrides.getAzOverrides().put(zone3.getUuid(), azOverrides);
    taskParams.getPrimaryCluster().userIntent.setUserIntentOverrides(userIntentOverrides);
    UUID universeUUID = taskParams.getUniverseUUID();
    TaskInfo taskInfo = submitTask(taskParams);
    assertEquals(Success, taskInfo.getTaskState());
    universe = Universe.getOrBadRequest(universeUUID);

    Map<UUID, List<String>> nodesByAZ = new HashMap<>();
    universe
        .getNodes()
        .forEach(
            n -> {
              nodesByAZ.computeIfAbsent(n.azUuid, x -> new ArrayList<>()).add(n.nodeName);
            });

    verifyCapacityReservationGcp(
        universe.getUniverseUUID(),
        Map.of(
            universe
                .getUniverseDetails()
                .getPrimaryCluster()
                .userIntent
                .getBaseInstanceType(gcpProvider.getUuid()),
            Map.of("1", new ZoneData("region-1", nodesByAZ.get(zone1.getUuid())))),
        Map.of(
            overridenInstanceType,
            Map.of(
                "4", new ZoneData("region-2", nodesByAZ.get(zone2.getUuid())),
                "5", new ZoneData("region-2", nodesByAZ.get(zone3.getUuid())))));

    ArgumentCaptor<String> nameCaptor = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<String> zoneCaptor = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<String> typeCaptor = ArgumentCaptor.forClass(String.class);
    verify(gcpProjectApiClient, Mockito.atLeast(0))
        .createCapacityReservation(
            nameCaptor.capture(),
            zoneCaptor.capture(),
            typeCaptor.capture(),
            Mockito.anyInt(),
            Mockito.anyMap());

    Map<String, String> zoneToName = new HashMap<>();
    for (int idx = 0; idx < nameCaptor.getAllValues().size(); idx++) {
      zoneToName.put(zoneCaptor.getAllValues().get(idx), nameCaptor.getAllValues().get(idx));
    }

    verifyNodeInteractionsCapacityReservation(
        27,
        NodeManager.NodeCommandType.Create,
        param -> ((AnsibleCreateServer.Params) param).capacityReservation,
        Map.of(
            zoneToName.get("az-1"), nodesByAZ.get(zone1.getUuid()),
            zoneToName.get("az-4"), nodesByAZ.get(zone2.getUuid()),
            zoneToName.get("az-5"), nodesByAZ.get(zone3.getUuid())));
  }

  @Test
  public void testCreateUniverseRRWithCRGcpSuccess() throws Exception {
    factory
        .globalRuntimeConf()
        .setValue(ProviderConfKeys.enableCapacityReservationGcp.getKey(), "true");

    Region region1 = Region.create(gcpProvider, "region-1", "region-1", "yb-image");
    AvailabilityZone zone1 = AvailabilityZone.getOrCreate(region1, "az-1", "az 1", "subnet");
    Region region2 = Region.create(gcpProvider, "region-2", "region-2", "yb-image");
    AvailabilityZone zone2 = AvailabilityZone.getOrCreate(region2, "az-4", "az 4", "subnet");
    AvailabilityZone zone3 = AvailabilityZone.getOrCreate(region2, "az-5", "az 5", "subnet");
    AvailabilityZone zone4 = AvailabilityZone.getOrCreate(region2, "az-6", "az 6", "subnet");

    Universe universe = createUniverseForProvider("universe-test", gcpProvider);
    String rrInstanceType = "n2-standard-8";

    UniverseDefinitionTaskParams.UserIntent rrIntent =
        universe.getUniverseDetails().getPrimaryCluster().userIntent.clone();
    TestUtils.existingProviderInitializer(rrIntent).setInstanceType(rrInstanceType);
    PlacementInfo pi = new PlacementInfo();
    PlacementInfoUtil.addPlacementZone(zone2.getUuid(), pi, 1, 1, false);
    PlacementInfoUtil.addPlacementZone(zone3.getUuid(), pi, 1, 1, true);
    PlacementInfoUtil.addPlacementZone(zone4.getUuid(), pi, 1, 1, false);

    universe =
        Universe.saveDetails(
            universe.getUniverseUUID(), ApiUtils.mockUniverseUpdaterWithReadReplica(rrIntent, pi));

    UniverseDefinitionTaskParams taskParams = getTaskParams(false, universe);
    UUID universeUUID = taskParams.getUniverseUUID();
    TaskInfo taskInfo = submitTask(taskParams);
    assertEquals(Success, taskInfo.getTaskState());
    universe = Universe.getOrBadRequest(universeUUID);

    Map<String, String> readonlyNodes = new HashMap<>();
    UUID rrClusterID = universe.getUniverseDetails().getReadOnlyClusters().get(0).uuid;

    universe
        .getNodesInCluster(rrClusterID)
        .forEach(
            n -> {
              String zoneID =
                  String.valueOf(
                      DoCapacityReservation.extractZoneNumber(
                          AvailabilityZone.getOrBadRequest(n.azUuid).getCode()));
              readonlyNodes.put(zoneID, n.nodeName);
            });

    verifyCapacityReservationGcp(
        universe.getUniverseUUID(),
        Map.of(
            universe
                .getUniverseDetails()
                .getPrimaryCluster()
                .userIntent
                .getBaseInstanceType(gcpProvider.getUuid()),
            Map.of("1", new ZoneData("region-1", Arrays.asList("host-n3", "host-n2", "host-n1")))),
        Map.of(
            rrInstanceType,
            Map.of(
                "4", new ZoneData("region-2", Arrays.asList(readonlyNodes.get("4"))),
                "5", new ZoneData("region-2", Arrays.asList(readonlyNodes.get("5"))),
                "6", new ZoneData("region-2", Arrays.asList(readonlyNodes.get("6"))))));

    // GCP reservation names are random "r-<uuid>"; capture them and map by zone.
    ArgumentCaptor<String> nameCaptor = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<String> zoneCaptor = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<String> typeCaptor = ArgumentCaptor.forClass(String.class);
    verify(gcpProjectApiClient, Mockito.atLeast(0))
        .createCapacityReservation(
            nameCaptor.capture(),
            zoneCaptor.capture(),
            typeCaptor.capture(),
            Mockito.anyInt(),
            Mockito.anyMap());

    Map<String, String> zoneToName = new HashMap<>();
    for (int idx = 0; idx < nameCaptor.getAllValues().size(); idx++) {
      zoneToName.put(zoneCaptor.getAllValues().get(idx), nameCaptor.getAllValues().get(idx));
    }

    verifyNodeInteractionsCapacityReservation(
        54,
        NodeManager.NodeCommandType.Create,
        param -> ((AnsibleCreateServer.Params) param).capacityReservation,
        Map.of(
            zoneToName.get("az-1"), Arrays.asList("host-n1", "host-n2", "host-n3"),
            zoneToName.get("az-4"), Arrays.asList(readonlyNodes.get("4")),
            zoneToName.get("az-5"), Arrays.asList(readonlyNodes.get("5")),
            zoneToName.get("az-6"), Arrays.asList(readonlyNodes.get("6"))));
  }
}
