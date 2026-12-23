// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks;

import static com.yugabyte.yw.common.AssertHelper.assertJsonEqual;
import static com.yugabyte.yw.common.ModelFactory.createUniverse;
import static com.yugabyte.yw.models.TaskInfo.State.Aborted;
import static com.yugabyte.yw.models.TaskInfo.State.Failure;
import static com.yugabyte.yw.models.TaskInfo.State.Success;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;
import static org.junit.Assert.fail;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.doThrow;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.times;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;

import com.fasterxml.jackson.databind.JsonNode;
import com.google.common.collect.ImmutableList;
import com.google.common.collect.ImmutableMap;
import com.google.common.net.HostAndPort;
import com.yugabyte.yw.common.ApiUtils;
import com.yugabyte.yw.common.DeltaEvaluator;
import com.yugabyte.yw.common.NodeDetailsArrayComparator;
import com.yugabyte.yw.common.PlacementInfoUtil;
import com.yugabyte.yw.common.ProviderInitializer;
import com.yugabyte.yw.common.ShellResponse;
import com.yugabyte.yw.common.TestUtils;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.utils.ManagedLoadBalancerUtil;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.models.AvailabilityZone;
import com.yugabyte.yw.models.CustomerTask;
import com.yugabyte.yw.models.Region;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.DeviceInfo;
import com.yugabyte.yw.models.helpers.ManagedLoadBalancer;
import com.yugabyte.yw.models.helpers.ManagedLoadBalancerState;
import com.yugabyte.yw.models.helpers.PlacementInfo;
import com.yugabyte.yw.models.helpers.StateTransitionDetails;
import com.yugabyte.yw.models.helpers.TaskType;
import java.util.Comparator;
import java.util.List;
import java.util.Map;
import java.util.UUID;
import java.util.stream.Collectors;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.mockito.junit.MockitoJUnitRunner;
import org.yb.client.ChangeMasterClusterConfigResponse;
import org.yb.client.GetMasterClusterConfigResponse;
import org.yb.client.YBClientApi;
import org.yb.master.CatalogEntityInfo.SysClusterConfigEntryPB;
import play.libs.Json;

@RunWith(MockitoJUnitRunner.class)
public class ReadOnlyClusterDeleteTest extends CommissionerBaseTest {

  private Universe defaultUniverse;
  private Cluster readOnlyCluster;

  private TaskInfo submitTask(
      UniverseDefinitionTaskParams taskParams, TaskType type, int expectedVersion) {
    taskParams.expectedUniverseVersion = expectedVersion;
    try {
      UUID taskUUID = commissioner.submit(type, taskParams);
      return waitForTask(taskUUID);
    } catch (InterruptedException e) {
      assertNull(e.getMessage());
    }
    return null;
  }

  @Before
  public void setUp() {
    Region region = Region.create(defaultProvider, "region-1", "Region 1", "yb-image-1");
    AvailabilityZone.createOrThrow(region, "az-1", "AZ 1", "subnet-1");
    // create default universe
    UserIntent userIntent = new UserIntent();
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
    YBClientApi mockClient = mock(YBClientApi.class);
    when(mockYBClient.getUniverseClient(any())).thenReturn(mockClient);
    ShellResponse dummyShellResponse = new ShellResponse();
    dummyShellResponse.message = "true";
    when(mockNodeManager.nodeCommand(any(), any())).thenReturn(dummyShellResponse);
    try {
      ChangeMasterClusterConfigResponse changeMasterConfigResp =
          mock(ChangeMasterClusterConfigResponse.class);
      when(mockClient.changeMasterClusterConfig(any())).thenReturn(changeMasterConfigResp);
      GetMasterClusterConfigResponse gcr =
          new GetMasterClusterConfigResponse(
              0, "", SysClusterConfigEntryPB.newBuilder().build(), null);
      when(mockClient.getMasterClusterConfig()).thenReturn(gcr);
    } catch (Exception e) {
      fail();
    }
    region = Region.create(defaultProvider, "region-2", "Region 2", "yb-image-1");
    AvailabilityZone.createOrThrow(region, "az-2", "AZ 2", "subnet-2");
    readOnlyCluster = addReadReplica(region);
    setLeaderlessTabletsMock();
    when(mockClient.getLeaderMasterHostAndPort()).thenReturn(HostAndPort.fromHost("10.0.0.1"));
  }

  private Cluster addReadReplica(Region region) {
    UserIntent curIntent = defaultUniverse.getUniverseDetails().getPrimaryCluster().userIntent;
    UniverseDefinitionTaskParams.UserIntent userIntent =
        new UniverseDefinitionTaskParams.UserIntent();
    userIntent.numNodes = 3;
    UUID providerUUID = curIntent.maybeGetSingleProviderUUID().get();
    ProviderInitializer providerInitializer =
        Util.newProviderInitializer(
                userIntent,
                providerUUID,
                curIntent.getAllCloudTypes().iterator().next(),
                confGetter)
            .setAccessCode(curIntent.getAccessKeyCodeForProvider(providerUUID));

    DeviceInfo deviceInfo = curIntent.getBaseDeviceInfo(providerUUID).clone();
    deviceInfo.numVolumes = 2;
    providerInitializer.setDeviceInfo(deviceInfo);

    userIntent.ybSoftwareVersion = curIntent.ybSoftwareVersion;
    userIntent.regionList = ImmutableList.of(region.getUuid());

    PlacementInfo pi = new PlacementInfo();
    for (AvailabilityZone az : region.getAllZones()) {
      PlacementInfoUtil.addPlacementZone(az.getUuid(), pi, 1, 1, false);
    }
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            ApiUtils.mockUniverseUpdaterWithReadReplica(userIntent, pi));
    return defaultUniverse.getUniverseDetails().getReadOnlyClusters().get(0);
  }

  private static final List<TaskType> CLUSTER_DELETE_TASK_SEQUENCE =
      ImmutableList.of(
          TaskType.CheckLeaderlessTablets,
          TaskType.FreezeUniverse,
          TaskType.SetNodeState,
          TaskType.AnsibleDestroyServer,
          TaskType.MarkUniverseForHealthScriptReUpload,
          TaskType.DeleteClusterFromUniverse,
          TaskType.UpdatePlacementInfo,
          TaskType.SwamperTargetsFileUpdate,
          TaskType.UniverseUpdateSucceeded);

  private static final List<JsonNode> CLUSTER_DELETE_TASK_EXPECTED_RESULTS =
      ImmutableList.of(
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()));

  private void assertClusterDeleteSequence(Map<Integer, List<TaskInfo>> subTasksByPosition) {
    int position = 0;
    for (TaskType taskType : CLUSTER_DELETE_TASK_SEQUENCE) {
      List<TaskInfo> tasks = subTasksByPosition.get(position);
      assertEquals(taskType, tasks.get(0).getTaskType());
      JsonNode expectedResults = CLUSTER_DELETE_TASK_EXPECTED_RESULTS.get(position);
      List<JsonNode> taskDetails =
          tasks.stream().map(TaskInfo::getTaskParams).collect(Collectors.toList());
      assertJsonEqual(expectedResults, taskDetails.get(0));
      position++;
    }
  }

  @Test
  public void testClusterDeleteSuccess() {
    UniverseDefinitionTaskParams univUTP =
        Universe.getOrBadRequest(defaultUniverse.getUniverseUUID()).getUniverseDetails();
    assertEquals(2, univUTP.clusters.size());
    assertEquals(6, univUTP.nodeDetailsSet.size());
    ReadOnlyClusterDelete.Params taskParams = new ReadOnlyClusterDelete.Params();
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    taskParams.clusterUUID = readOnlyCluster.uuid;
    TaskInfo taskInfo = submitTask(taskParams, TaskType.ReadOnlyClusterDelete, -1);
    assertEquals(Success, taskInfo.getTaskState());
    verify(mockNodeManager, times(6)).nodeCommand(any(), any());
    List<TaskInfo> subTasks = taskInfo.getSubTasks();
    Map<Integer, List<TaskInfo>> subTasksByPosition =
        subTasks.stream().collect(Collectors.groupingBy(TaskInfo::getPosition));
    assertClusterDeleteSequence(subTasksByPosition);
    univUTP = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID()).getUniverseDetails();
    assertEquals(1, univUTP.clusters.size());
    assertEquals(3, univUTP.nodeDetailsSet.size());
  }

  private ManagedLoadBalancer managedLb(Cluster cluster, String regionCode, String name) {
    return new ManagedLoadBalancer(
        cluster.uuid,
        Region.getByCode(defaultProvider, regionCode).getUuid(),
        ManagedLoadBalancer.Scheme.PRIVATE,
        List.of(),
        name,
        name + ".elb.example.com");
  }

  private TaskInfo deleteReadReplica(boolean forceDelete) {
    ReadOnlyClusterDelete.Params taskParams = new ReadOnlyClusterDelete.Params();
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    taskParams.clusterUUID = readOnlyCluster.uuid;
    taskParams.isForceDelete = forceDelete;
    return submitTask(taskParams, TaskType.ReadOnlyClusterDelete, -1);
  }

  @Test
  public void testClusterDeleteDeletesOnlyItsManagedLoadBalancersAfterNodes() {
    Cluster primary = defaultUniverse.getUniverseDetails().getPrimaryCluster();
    String readReplicaLb = ManagedLoadBalancerUtil.getPrivateName(readOnlyCluster.uuid);
    String primaryLb = ManagedLoadBalancerUtil.getPrivateName(primary.uuid);
    Universe.saveDetails(
        defaultUniverse.getUniverseUUID(),
        u -> {
          ManagedLoadBalancerState state = new ManagedLoadBalancerState();
          state.put(managedLb(readOnlyCluster, "region-2", readReplicaLb));
          // A takeover that did not finish: the zone still names the user's load balancer.
          state.put(managedLb(readOnlyCluster, "region-2", "byo-lb"));
          state.put(managedLb(primary, "region-1", primaryLb));
          u.getUniverseDetails().setManagedLoadBalancerState(state);
          u.getUniverseDetails()
              .getClusterByUuid(readOnlyCluster.uuid)
              .placementInfo
              .azStream()
              .forEach(az -> az.lbName = "byo-lb");
        });

    TaskInfo taskInfo = deleteReadReplica(false);

    assertEquals(Success, taskInfo.getTaskState());
    verify(cloudAPI).deleteManagedLoadBalancer(any(), eq("region-2"), eq(readReplicaLb));
    verify(cloudAPI, times(1)).deleteManagedLoadBalancer(any(), any(), any());
    List<TaskType> subTasks =
        taskInfo.getSubTasks().stream()
            .sorted(Comparator.comparing(TaskInfo::getPosition))
            .map(TaskInfo::getTaskType)
            .collect(Collectors.toList());
    int destroyServer = subTasks.lastIndexOf(TaskType.AnsibleDestroyServer);
    int deleteLb = subTasks.indexOf(TaskType.DeleteManagedLoadBalancer);
    int deleteCluster = subTasks.indexOf(TaskType.DeleteClusterFromUniverse);
    assertTrue(subTasks.toString(), destroyServer < deleteLb && deleteLb < deleteCluster);
    // The user's load balancer leaves the state with its cluster, so a destroy can't delete it.
    assertEquals(
        List.of(primaryLb),
        Universe.getOrBadRequest(defaultUniverse.getUniverseUUID())
            .getUniverseDetails()
            .getManagedLoadBalancerState()
            .getLoadBalancers()
            .stream()
            .map(ManagedLoadBalancer::getName)
            .collect(Collectors.toList()));
  }

  @Test
  public void testForceClusterDeleteKeepsALoadBalancerWhoseDeleteFailedForTheDestroy() {
    ManagedLoadBalancer lb =
        managedLb(
            readOnlyCluster,
            "region-2",
            ManagedLoadBalancerUtil.getPrivateName(readOnlyCluster.uuid));
    Universe.saveDetails(
        defaultUniverse.getUniverseUUID(),
        u -> {
          ManagedLoadBalancerState state = new ManagedLoadBalancerState();
          state.put(lb);
          u.getUniverseDetails().setManagedLoadBalancerState(state);
        });
    doThrow(new RuntimeException("DependencyViolation"))
        .when(cloudAPI)
        .deleteManagedLoadBalancer(any(), any(), any());

    TaskInfo taskInfo = deleteReadReplica(true);

    assertEquals(Success, taskInfo.getTaskState());
    UniverseDefinitionTaskParams details =
        Universe.getOrBadRequest(defaultUniverse.getUniverseUUID()).getUniverseDetails();
    assertEquals(1, details.clusters.size());
    // A universe destroy deletes every entry, so the load balancer isn't stranded in the cloud.
    assertEquals(List.of(lb), details.getManagedLoadBalancerState().getLoadBalancers());
  }

  @Test
  public void testClusterDeleteFailure() {
    UniverseDefinitionTaskParams univUTP =
        Universe.getOrBadRequest(defaultUniverse.getUniverseUUID()).getUniverseDetails();
    assertEquals(2, univUTP.clusters.size());
    assertEquals(6, univUTP.nodeDetailsSet.size());
    ReadOnlyClusterDelete.Params taskParams = new ReadOnlyClusterDelete.Params();
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    taskParams.clusterUUID = UUID.randomUUID();
    TaskInfo taskInfo = submitTask(taskParams, TaskType.ReadOnlyClusterDelete, -1);
    assertEquals(Failure, taskInfo.getTaskState());
    assertEquals(6, univUTP.nodeDetailsSet.size());
  }

  private void freezeWithFailedTask(TaskType failedTaskType) {
    TaskInfo failed = new TaskInfo(failedTaskType, null);
    failed.setOwner("test");
    failed.setTaskState(Failure);
    failed.setTaskParams(Json.newObject());
    failed.save();
    Universe.saveDetails(
        defaultUniverse.getUniverseUUID(),
        u -> {
          UniverseDefinitionTaskParams details = u.getUniverseDetails();
          details.updatingTaskUUID = failed.getUuid();
          details.placementModificationTaskUuid = failed.getUuid();
          details.updateSucceeded = false;
          u.setUniverseDetails(details);
        });
  }

  private ReadOnlyClusterDelete.Params readReplicaDeleteParams() {
    ReadOnlyClusterDelete.Params taskParams = new ReadOnlyClusterDelete.Params();
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    taskParams.clusterUUID = readOnlyCluster.uuid;
    return taskParams;
  }

  @Test
  public void testClusterDeleteAfterFailedCreate() {
    freezeWithFailedTask(TaskType.ReadOnlyClusterCreate);
    TaskInfo taskInfo = submitTask(readReplicaDeleteParams(), TaskType.ReadOnlyClusterDelete, -1);
    assertEquals(Success, taskInfo.getTaskState());
    // The basic prechecks are skipped on a universe broken by the failed create.
    assertTrue(
        taskInfo.getSubTasks().stream()
            .noneMatch(t -> t.getTaskType() == TaskType.CheckLeaderlessTablets));
    UniverseDefinitionTaskParams details =
        Universe.getOrBadRequest(defaultUniverse.getUniverseUUID()).getUniverseDetails();
    assertEquals(1, details.clusters.size());
    assertEquals(3, details.nodeDetailsSet.size());
    assertNull(details.placementModificationTaskUuid);
    assertNull(details.updatingTaskUUID);
  }

  /** Taking over a failed create's lock is not a rerun, so the delete captures its own state. */
  @Test
  public void testClusterDeleteAfterFailedCreateCapturesItsOwnCheckpoint() {
    freezeWithFailedTask(TaskType.ReadOnlyClusterCreate);
    UniverseDefinitionTaskParams current =
        Universe.getOrBadRequest(defaultUniverse.getUniverseUUID()).getUniverseDetails();
    UniverseDefinitionTaskParams createBefore =
        Json.fromJson(Json.toJson(current), UniverseDefinitionTaskParams.class);
    createBefore.clusters.removeIf(c -> c.uuid.equals(readOnlyCluster.uuid));
    createBefore.nodeDetailsSet.removeIf(n -> n.placementUuid.equals(readOnlyCluster.uuid));
    JsonNode createDelta =
        DeltaEvaluator.buildDeltaJsonTree(
            Json.toJson(createBefore), Json.toJson(current), new NodeDetailsArrayComparator());
    Universe.saveDetails(
        defaultUniverse.getUniverseUUID(),
        u -> u.setStateTransitionDetails(new StateTransitionDetails(true, createDelta, false)));

    // Position 0 is the freeze.
    setAbortPosition(1);
    TaskInfo taskInfo = submitTask(readReplicaDeleteParams(), TaskType.ReadOnlyClusterDelete, -1);
    clearAbortOrPausePositions();
    assertEquals(Aborted, taskInfo.getTaskState());
    StateTransitionDetails checkpoint =
        Universe.getOrBadRequest(defaultUniverse.getUniverseUUID()).getStateTransitionDetails();
    assertEquals(2, checkpoint.getBeforeUniverseDetails().clusters.size());
    assertTrue(checkpoint.isRollbackSafe());
    assertEquals(Boolean.FALSE, checkpoint.getRollbackSupported());
  }

  @Test
  public void testClusterDeleteRefusedAfterOtherFailedPlacementTask() {
    freezeWithFailedTask(TaskType.ReplaceNodeInUniverse);
    RuntimeException e =
        assertThrows(
            RuntimeException.class,
            () -> submitTask(readReplicaDeleteParams(), TaskType.ReadOnlyClusterDelete, -1));
    assertTrue(e.getMessage().contains("Please retry the previous task first"));
  }

  @Test
  public void testClusterDeleteRetries() {
    UniverseDefinitionTaskParams universeDetails =
        Universe.getOrBadRequest(defaultUniverse.getUniverseUUID()).getUniverseDetails();
    assertEquals(2, universeDetails.clusters.size());
    assertEquals(6, universeDetails.nodeDetailsSet.size());
    ReadOnlyClusterDelete.Params taskParams = new ReadOnlyClusterDelete.Params();
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    taskParams.clusterUUID = readOnlyCluster.uuid;
    taskParams.expectedUniverseVersion = -1;
    super.verifyTaskRetries(
        defaultCustomer,
        CustomerTask.TaskType.Delete,
        CustomerTask.TargetType.Cluster,
        defaultUniverse.getUniverseUUID(),
        TaskType.ReadOnlyClusterDelete,
        taskParams);
    checkUniverseNodesStates(taskParams.getUniverseUUID());
  }
}
