// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks;

import static com.yugabyte.yw.commissioner.tasks.subtasks.KubernetesCheckNumPod.CommandType.WAIT_FOR_PODS;
import static com.yugabyte.yw.commissioner.tasks.subtasks.KubernetesCommandExecutor.CommandType.HELM_UPGRADE;
import static com.yugabyte.yw.commissioner.tasks.subtasks.KubernetesCommandExecutor.CommandType.POD_INFO;
import static com.yugabyte.yw.commissioner.tasks.subtasks.KubernetesWaitForPod.CommandType.WAIT_FOR_POD;
import static com.yugabyte.yw.common.ApiUtils.getTestUserIntent;
import static com.yugabyte.yw.common.AssertHelper.assertJsonEqual;
import static com.yugabyte.yw.common.ModelFactory.createUniverse;
import static com.yugabyte.yw.forms.UniverseConfigureTaskParams.ClusterOperationType.EDIT;
import static com.yugabyte.yw.models.TaskInfo.State.Aborted;
import static com.yugabyte.yw.models.TaskInfo.State.Failure;
import static com.yugabyte.yw.models.TaskInfo.State.Success;
import static org.hamcrest.CoreMatchers.containsString;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNotNull;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertThat;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyBoolean;
import static org.mockito.ArgumentMatchers.anyLong;
import static org.mockito.ArgumentMatchers.contains;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.ArgumentMatchers.isNull;
import static org.mockito.Mockito.atLeastOnce;
import static org.mockito.Mockito.doNothing;
import static org.mockito.Mockito.doReturn;
import static org.mockito.Mockito.doThrow;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.times;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;
import static play.mvc.Http.Status.BAD_REQUEST;

import com.fasterxml.jackson.databind.JsonNode;
import com.fasterxml.jackson.databind.ObjectMapper;
import com.google.common.collect.ImmutableList;
import com.google.common.collect.ImmutableMap;
import com.google.common.collect.ImmutableSet;
import com.google.common.net.HostAndPort;
import com.yugabyte.yw.commissioner.Common;
import com.yugabyte.yw.commissioner.ITask;
import com.yugabyte.yw.commissioner.tasks.UniverseTaskBase.ServerType;
import com.yugabyte.yw.commissioner.tasks.subtasks.KubernetesCommandExecutor;
import com.yugabyte.yw.common.ApiUtils;
import com.yugabyte.yw.common.DeltaEvaluator;
import com.yugabyte.yw.common.KubernetesUtil;
import com.yugabyte.yw.common.NodeDetailsArrayComparator;
import com.yugabyte.yw.common.PlacementInfoUtil;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.ProviderInitializer;
import com.yugabyte.yw.common.RegexMatcher;
import com.yugabyte.yw.common.ShellResponse;
import com.yugabyte.yw.common.TestUtils;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.common.rollback.EditKubernetesUniverseRollbackComputer;
import com.yugabyte.yw.forms.ResizeNodeParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.ExposingServiceState;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent.K8SNodeResourceSpec;
import com.yugabyte.yw.metrics.MetricQueryResponse;
import com.yugabyte.yw.models.AvailabilityZone;
import com.yugabyte.yw.models.CustomerTask;
import com.yugabyte.yw.models.InstanceType;
import com.yugabyte.yw.models.Region;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.DeviceInfo;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.PlacementInfo;
import com.yugabyte.yw.models.helpers.StateTransitionDetails;
import com.yugabyte.yw.models.helpers.TaskType;
import io.fabric8.kubernetes.api.model.Pod;
import io.fabric8.kubernetes.api.model.PodList;
import io.fabric8.kubernetes.api.model.storage.StorageClass;
import io.fabric8.kubernetes.client.utils.Serialization;
import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.util.ArrayList;
import java.util.Collections;
import java.util.Comparator;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.UUID;
import java.util.function.Predicate;
import java.util.stream.Collectors;
import java.util.stream.IntStream;
import javax.annotation.Nullable;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.lang3.tuple.ImmutablePair;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.mockito.ArgumentCaptor;
import org.mockito.junit.MockitoJUnitRunner;
import org.yaml.snakeyaml.Yaml;
import org.yb.client.ChangeMasterClusterConfigResponse;
import org.yb.client.GetLoadMovePercentResponse;
import org.yb.client.IsServerReadyResponse;
import org.yb.client.YBClientApi;
import play.libs.Json;

@RunWith(MockitoJUnitRunner.class)
@Slf4j
public class EditKubernetesUniverseTest extends CommissionerBaseTest {

  private EditKubernetesUniverse editUniverse;

  private Universe defaultUniverse;
  private YBClientApi mockClient;

  private static final String NODE_PREFIX = "demo-universe";
  private static final String YB_SOFTWARE_VERSION = "1.0.0";

  private Map<String, String> config = new HashMap<>();

  @Before
  public void setUp() {
    setFollowerLagMock();
    setUnderReplicatedTabletsMock();
    when(mockOperatorStatusUpdaterFactory.create()).thenReturn(mockOperatorStatusUpdater);
    this.editUniverse =
        new EditKubernetesUniverse(
            mockBaseTaskDependencies, null, mockOperatorStatusUpdaterFactory, mockYbcManager);
  }

  private void setup() {
    try {
      File jsonFile = new File("src/test/resources/testPod.json");
      InputStream jsonStream = new FileInputStream(jsonFile);

      Pod testPod = Serialization.unmarshal(jsonStream, Pod.class);
      when(mockKubernetesManager.getPodObject(any(), any(), any())).thenReturn(testPod);
    } catch (Exception e) {
    }
    mockClient = mock(YBClientApi.class);
    IsServerReadyResponse okReadyResp = new IsServerReadyResponse(0, "", null, 0, 0);
    ChangeMasterClusterConfigResponse ccr = new ChangeMasterClusterConfigResponse(1111, "", null);
    try {
      when(mockClient.changeMasterClusterConfig(any())).thenReturn(ccr);
      when(mockClient.isServerReady(any(), anyBoolean())).thenReturn(okReadyResp);
    } catch (Exception ex) {
    }
    mockWaits(mockClient, 3);
    GetLoadMovePercentResponse gpr = new GetLoadMovePercentResponse(0, "", 100.0, 0, 0, null);
    try {
      when(mockClient.getLoadMoveCompletion()).thenReturn(gpr);
    } catch (Exception e) {
    }
    when(mockClient.waitForServer(any(), anyLong())).thenReturn(true);
    // WaitForServer(YSQLSERVER) calls ysqlQueryExecutor.executeQueryInNodeShell; stub success.
    when(mockYsqlQueryExecutor.executeQueryInNodeShell(
            any(), any(), any(), anyBoolean(), anyBoolean()))
        .thenReturn(Json.newObject());
    when(mockYBClient.getUniverseClient(any())).thenReturn(mockClient);
    when(mockYBClient.getClient(any(), any())).thenReturn(mockClient);
    factory.globalRuntimeConf().setValue("yb.checks.leaderless_tablets.enabled", "true");
    when(mockClient.getLeaderMasterHostAndPort())
        .thenReturn(HostAndPort.fromParts("1.2.3.0", 1234));
  }

  private void setupUniverseSingleAZ(boolean setMasters) {
    setup();

    config.put("KUBECONFIG", "test");
    kubernetesProvider.setConfigMap(config);
    kubernetesProvider.save();
    editUniverse.setUserTaskUUID(UUID.randomUUID());
    Region r = Region.create(kubernetesProvider, "region-1", "PlacementRegion 1", "default-image");
    AvailabilityZone.createOrThrow(r, "az-1", "PlacementAZ 1", "subnet-1");
    InstanceType i =
        InstanceType.upsert(
            kubernetesProvider.getUuid(),
            "c3.xlarge",
            10,
            5.5,
            new InstanceType.InstanceTypeDetails());
    UniverseDefinitionTaskParams.UserIntent userIntent =
        getTestUserIntent(r, kubernetesProvider, i, 3);
    userIntent.replicationFactor = 1;
    ApiUtils.configureDedicatedMasterFields(userIntent);
    userIntent.masterGFlags = new HashMap<>();
    userIntent.tserverGFlags = new HashMap<>();
    userIntent.universeName = "demo-universe";
    userIntent.ybSoftwareVersion = YB_SOFTWARE_VERSION;
    defaultUniverse = createUniverse(defaultCustomer.getId());
    Universe.saveDetails(
        defaultUniverse.getUniverseUUID(),
        ApiUtils.mockUniverseUpdaterForK8sEdit(
            userIntent, NODE_PREFIX, setMasters /* setMasters */, false /* updateInProgress */));
    // Universe.saveDetails(
    //     defaultUniverse.getUniverseUUID(), ApiUtils.mockUniverseUpdaterWithActivePods(1, 3));
    defaultUniverse = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    defaultUniverse.updateConfig(
        ImmutableMap.of(Universe.HELM2_LEGACY, Universe.HelmLegacy.V3.toString()));
    defaultUniverse.save();
    setDumpEntitiesMock(defaultUniverse, "", false);
    log.info("Universe: {}", defaultUniverse.getUniverseDetailsJson());
  }

  private void setupUniverseMultiAZ(boolean setMasters, int numTservers) {
    setup();

    config.put("KUBECONFIG", "test");
    kubernetesProvider.setConfigMap(config);
    kubernetesProvider.save();
    editUniverse.setUserTaskUUID(UUID.randomUUID());
    Region r = Region.create(kubernetesProvider, "region-1", "PlacementRegion 1", "default-image");
    AvailabilityZone.createOrThrow(r, "az-1", "PlacementAZ 1", "subnet-1");
    AvailabilityZone.createOrThrow(r, "az-2", "PlacementAZ 2", "subnet-2");
    AvailabilityZone.createOrThrow(r, "az-3", "PlacementAZ 3", "subnet-3");
    UniverseDefinitionTaskParams.UserIntent userIntent =
        getTestUserIntent(r, kubernetesProvider, null, numTservers, 100, 50);
    userIntent.dedicatedNodes = true;
    userIntent.replicationFactor = 3;
    userIntent.masterGFlags = new HashMap<>();
    userIntent.tserverGFlags = new HashMap<>();
    userIntent.universeName = "demo-universe";
    userIntent.ybSoftwareVersion = YB_SOFTWARE_VERSION;
    defaultUniverse = createUniverse(defaultCustomer.getId());
    Universe.saveDetails(
        defaultUniverse.getUniverseUUID(),
        ApiUtils.mockUniverseUpdaterForK8sEdit(
            userIntent, NODE_PREFIX, setMasters /* setMasters */, false /* updateInProgress */));
    defaultUniverse = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    defaultUniverse.updateConfig(
        ImmutableMap.of(Universe.HELM2_LEGACY, Universe.HelmLegacy.V3.toString()));
    defaultUniverse.save();
    setDumpEntitiesMock(defaultUniverse, "", false);
    log.info("Universe: {}", defaultUniverse.getUniverseDetailsJson());
  }

  private static final List<TaskType> KUBERNETES_ADD_POD_TASKS =
      ImmutableList.of(
          TaskType.CheckLeaderlessTablets,
          TaskType.UpdateConsistencyCheck,
          TaskType.FreezeUniverse,
          TaskType.KubernetesCommandExecutor,
          TaskType.KubernetesCheckNumPod,
          TaskType.KubernetesCommandExecutor,
          TaskType.WaitForServer,
          TaskType.SwamperTargetsFileUpdate,
          TaskType.MarkRollbackUnsafe,
          TaskType.UpdatePlacementInfo,
          TaskType.HandleKubernetesNamespacedServices,
          TaskType.KubernetesCommandExecutor,
          TaskType.InstallingThirdPartySoftware,
          TaskType.UpdateUniverseIntent,
          TaskType.SwamperTargetsFileUpdate,
          TaskType.UniverseUpdateSucceeded);

  private List<JsonNode> getExpectedAddPodTaskResults() {
    return ImmutableList.of(
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of("commandType", HELM_UPGRADE.name())),
        Json.toJson(ImmutableMap.of("commandType", WAIT_FOR_PODS.name())),
        Json.toJson(ImmutableMap.of("commandType", POD_INFO.name())),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of("commandType", POD_INFO.name())),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()));
  }

  private static final List<TaskType> KUBERNETES_REMOVE_POD_TASKS =
      ImmutableList.of(
          TaskType.CheckLeaderlessTablets,
          TaskType.UpdateConsistencyCheck,
          TaskType.FreezeUniverse,
          TaskType.MarkRollbackUnsafe,
          TaskType.UpdatePlacementInfo,
          TaskType.WaitForDataMove,
          TaskType.HandleKubernetesNamespacedServices,
          TaskType.CheckNodeSafeToDelete,
          TaskType.KubernetesCommandExecutor,
          TaskType.KubernetesCheckNumPod,
          TaskType.KubernetesCommandExecutor,
          TaskType.WaitForDuration,
          TaskType.ModifyBlackList,
          TaskType.KubernetesCommandExecutor,
          TaskType.UpdateUniverseIntent,
          TaskType.SwamperTargetsFileUpdate,
          TaskType.UniverseUpdateSucceeded);

  private List<JsonNode> getExpectedRemovePodTaskResults() {
    return ImmutableList.of(
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of("commandType", HELM_UPGRADE.name())),
        Json.toJson(ImmutableMap.of("commandType", WAIT_FOR_PODS.name())),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of("commandType", POD_INFO.name())),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()));
  }

  private static final List<TaskType> KUBERNETES_CHANGE_INSTANCE_TYPE_TASKS =
      ImmutableList.of(
          TaskType.CheckLeaderlessTablets,
          TaskType.UpdateConsistencyCheck,
          TaskType.FreezeUniverse,
          TaskType.MarkRollbackUnsafe,
          TaskType.UpdatePlacementInfo,
          TaskType.HandleKubernetesNamespacedServices,
          TaskType.CheckUnderReplicatedTablets,
          TaskType.CheckNodesAreSafeToTakeDown,
          TaskType.KubernetesCommandExecutor,
          TaskType.KubernetesWaitForPod,
          TaskType.WaitForServer,
          TaskType.WaitForServer,
          TaskType.WaitForServerReady,
          TaskType.CheckFollowerLag,
          TaskType.CheckUnderReplicatedTablets,
          TaskType.CheckNodesAreSafeToTakeDown,
          TaskType.KubernetesCommandExecutor,
          TaskType.KubernetesWaitForPod,
          TaskType.WaitForServer,
          TaskType.WaitForServer,
          TaskType.WaitForServerReady,
          TaskType.CheckFollowerLag,
          TaskType.CheckUnderReplicatedTablets,
          TaskType.CheckNodesAreSafeToTakeDown,
          TaskType.KubernetesCommandExecutor,
          TaskType.KubernetesWaitForPod,
          TaskType.WaitForServer,
          TaskType.WaitForServer,
          TaskType.WaitForServerReady,
          TaskType.CheckFollowerLag,
          TaskType.KubernetesCommandExecutor,
          TaskType.UpdateUniverseIntent,
          TaskType.SwamperTargetsFileUpdate,
          TaskType.UniverseUpdateSucceeded);

  private List<JsonNode> getExpectedChangeInstaceTypeResults() {
    return ImmutableList.of(
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of("commandType", HELM_UPGRADE.name())),
        Json.toJson(ImmutableMap.of("commandType", WAIT_FOR_POD.name())),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of("commandType", HELM_UPGRADE.name())),
        Json.toJson(ImmutableMap.of("commandType", WAIT_FOR_POD.name())),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of("commandType", HELM_UPGRADE.name())),
        Json.toJson(ImmutableMap.of("commandType", WAIT_FOR_POD.name())),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of("commandType", POD_INFO.name())),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()));
  }

  private void assertTaskSequence(
      Map<Integer, List<TaskInfo>> subTasksByPosition,
      List<TaskType> taskList,
      List<JsonNode> resultList,
      String type) {
    int position = 0;
    for (TaskType task : taskList) {
      List<TaskInfo> tasks = subTasksByPosition.get(position);
      // In the case of adding and wait for server, we need to ensure that
      // there are two waits queued (one for each added server).
      if (task == TaskType.WaitForServer && type.equals("add")) {
        assertEquals(2, tasks.size());
      } else {
        assertEquals(1, tasks.size());
      }

      assertEquals(task, tasks.get(0).getTaskType());
      JsonNode expectedResults = resultList.get(position);
      List<JsonNode> taskDetails =
          tasks.stream().map(TaskInfo::getTaskParams).collect(Collectors.toList());
      assertJsonEqual(expectedResults, taskDetails.get(0));
      position++;
    }
  }

  private TaskInfo submitTask(
      UniverseDefinitionTaskParams taskParams,
      UniverseDefinitionTaskParams.UserIntent userIntent,
      PlacementInfo pi) {
    taskParams.upsertPrimaryCluster(userIntent, null, pi);
    taskParams.nodePrefix = NODE_PREFIX;
    taskParams.getPrimaryCluster().uuid =
        defaultUniverse.getUniverseDetails().getPrimaryCluster().uuid;
    try {
      UUID taskUUID = commissioner.submit(TaskType.EditKubernetesUniverse, taskParams);
      return waitForTask(taskUUID);
    } catch (InterruptedException e) {
      assertNull(e.getMessage());
    }
    return null;
  }

  public JsonNode parseShellResponseAsJson(ShellResponse response) {
    ObjectMapper mapper = new ObjectMapper();
    try {
      return mapper.readTree(response.message);
    } catch (IOException e) {
      throw new RuntimeException("Shell Response message is not a valid Json.");
    }
  }

  // Reads the "partition" map from the helm override file that was passed to helmUpgrade(...).
  @SuppressWarnings("unchecked")
  private Map<String, Object> readPartitionOverrides(String overrideFilePath) {
    try (InputStream is = new FileInputStream(new File(overrideFilePath))) {
      Map<String, Object> overrides = new Yaml().loadAs(is, Map.class);
      return (Map<String, Object>) overrides.get("partition");
    } catch (IOException e) {
      throw new RuntimeException("Could not read helm override file: " + overrideFilePath, e);
    }
  }

  @Test
  public void testAddNode() {
    setupUniverseSingleAZ(/* Create Masters */ true);
    factory
        .forUniverse(defaultUniverse)
        .setValue("yb.checks.node_disk_size.target_usage_percentage", "0");
    ArgumentCaptor<String> expectedYbSoftwareVersion = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<String> expectedNodePrefix = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<String> expectedNamespace = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<String> expectedOverrideFile = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<UUID> expectedUniverseUUID = ArgumentCaptor.forClass(UUID.class);
    ArgumentCaptor<Map<String, String>> expectedConfig = ArgumentCaptor.forClass(Map.class);

    String overrideFileRegex = "(.*)" + defaultUniverse.getUniverseUUID() + "(.*).yml";

    // After changing to 5 tservers.
    String podsString =
        "{\"items\": [{\"status\": {\"startTime\": \"1234\", \"phase\": \"Running\", "
            + "\"podIP\": \"1.2.3.1\"}, \"spec\": {\"hostname\": \"yb-master-0\"},"
            + " \"metadata\": {\"namespace\": \""
            + NODE_PREFIX
            + "\"}},"
            + "{\"status\": {\"startTime\": \"1234\", \"phase\": \"Running\", "
            + "\"podIP\": \"1.2.3.2\"}, \"spec\": {\"hostname\": \"yb-tserver-0\"},"
            + " \"metadata\": {\"namespace\": \""
            + NODE_PREFIX
            + "\"}},"
            + "{\"status\": {\"startTime\": \"1234\", \"phase\": \"Running\", "
            + "\"podIP\": \"1.2.3.3\"}, \"spec\": {\"hostname\": \"yb-tserver-1\"},"
            + " \"metadata\": {\"namespace\": \""
            + NODE_PREFIX
            + "\"}},"
            + "{\"status\": {\"startTime\": \"1234\", \"phase\": \"Running\", "
            + "\"podIP\": \"1.2.3.4\"}, \"spec\": {\"hostname\": \"yb-tserver-2\"},"
            + " \"metadata\": {\"namespace\": \""
            + NODE_PREFIX
            + "\"}},"
            + "{\"status\": {\"startTime\": \"1234\", \"phase\": \"Running\", "
            + "\"podIP\": \"1.2.3.5\"}, \"spec\": {\"hostname\": \"yb-tserver-3\"},"
            + " \"metadata\": {\"namespace\": \""
            + NODE_PREFIX
            + "\"}},"
            + "{\"status\": {\"startTime\": \"1234\", \"phase\": \"Running\", "
            + "\"podIP\": \"1.2.3.6\"}, \"spec\": {\"hostname\": \"yb-tserver-4\"},"
            + " \"metadata\": {\"namespace\": \""
            + NODE_PREFIX
            + "\"}}]}";
    List<Pod> pods = TestUtils.deserialize(podsString, PodList.class).getItems();
    when(mockKubernetesManager.getPodInfos(any(), any(), any())).thenReturn(pods);

    // PLAT-23216: params carrying ybcFlags older than the universe's (as a retry's would) must not
    // reach the helm values or the universe.
    Map<String, String> throttleFlags = Map.of("max_concurrent_uploads", "8");
    Universe.saveDetails(
        defaultUniverse.getUniverseUUID(),
        u -> u.getUniverseDetails().getPrimaryCluster().userIntent.ybcFlags = throttleFlags,
        false);

    UniverseDefinitionTaskParams taskParams = new UniverseDefinitionTaskParams();
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    taskParams.expectedUniverseVersion = 2;
    taskParams.nodeDetailsSet = defaultUniverse.getUniverseDetails().nodeDetailsSet;
    UniverseDefinitionTaskParams.UserIntent newUserIntent =
        defaultUniverse.getUniverseDetails().getPrimaryCluster().userIntent.clone();
    newUserIntent.numNodes = 5;
    newUserIntent.tserverK8SNodeResourceSpec = new K8SNodeResourceSpec();
    newUserIntent.masterK8SNodeResourceSpec = new K8SNodeResourceSpec();
    newUserIntent.ybcFlags = Map.of("max_concurrent_uploads", "2");
    PlacementInfo pi = defaultUniverse.getUniverseDetails().getPrimaryCluster().placementInfo;
    pi.cloudList.get(0).regionList.get(0).azList.get(0).numNodesInAZ = 5;
    TaskInfo taskInfo = submitTask(taskParams, newUserIntent, pi);
    assertEquals(Success, taskInfo.getTaskState());
    List<KubernetesCommandExecutor.Params> helmUpgrades =
        taskInfo.getSubTasks().stream()
            .filter(t -> t.getTaskType() == TaskType.KubernetesCommandExecutor)
            .map(t -> Json.fromJson(t.getTaskParams(), KubernetesCommandExecutor.Params.class))
            .filter(p -> p.commandType == HELM_UPGRADE)
            .collect(Collectors.toList());
    assertFalse(helmUpgrades.isEmpty());
    for (KubernetesCommandExecutor.Params p : helmUpgrades) {
      assertEquals(throttleFlags, p.universeDetails.getPrimaryCluster().userIntent.ybcFlags);
    }
    assertEquals(
        throttleFlags,
        Universe.getOrBadRequest(defaultUniverse.getUniverseUUID())
            .getUniverseDetails()
            .getPrimaryCluster()
            .userIntent
            .ybcFlags);

    verify(mockKubernetesManager, times(1))
        .helmUpgrade(
            expectedUniverseUUID.capture(),
            expectedYbSoftwareVersion.capture(),
            expectedConfig.capture(),
            expectedNodePrefix.capture(),
            expectedNamespace.capture(),
            expectedOverrideFile.capture(),
            isNull(),
            eq(true));
    verify(mockKubernetesManager, times(3))
        .getPodInfos(
            expectedConfig.capture(), expectedNodePrefix.capture(), expectedNamespace.capture());

    assertEquals(YB_SOFTWARE_VERSION, expectedYbSoftwareVersion.getValue());
    assertEquals(config, expectedConfig.getValue());
    assertEquals(NODE_PREFIX, expectedNodePrefix.getValue());
    assertEquals(NODE_PREFIX, expectedNamespace.getValue());
    assertThat(expectedOverrideFile.getValue(), RegexMatcher.matchesRegex(overrideFileRegex));

    // Tserver scale-up (master count unchanged) is a non-rolling operation: it must not set
    // partition to 0, otherwise a prior non-restart template change would roll all existing
    // master/tserver pods at once. Partition must protect the existing pods.
    Map<String, Object> partition = readPartitionOverrides(expectedOverrideFile.getValue());
    assertEquals(1, partition.get("master"));
    assertEquals(3, partition.get("tserver"));

    List<TaskInfo> subTasks = taskInfo.getSubTasks();
    Map<Integer, List<TaskInfo>> subTasksByPosition =
        subTasks.stream().collect(Collectors.groupingBy(TaskInfo::getPosition));
    assertTaskSequence(
        subTasksByPosition, KUBERNETES_ADD_POD_TASKS, getExpectedAddPodTaskResults(), "add");
  }

  @Test
  public void testRemoveNode() {
    setupUniverseSingleAZ(/* Create Masters */ true);
    factory
        .forUniverse(defaultUniverse)
        .setValue("yb.checks.node_disk_size.target_usage_percentage", "0");
    ArgumentCaptor<String> expectedYbSoftwareVersion = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<String> expectedNodePrefix = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<String> expectedNamespace = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<String> expectedOverrideFile = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<Map<String, String>> expectedConfig = ArgumentCaptor.forClass(Map.class);
    ArgumentCaptor<UUID> expectedUniverseUUID = ArgumentCaptor.forClass(UUID.class);

    String overrideFileRegex = "(.*)" + defaultUniverse.getUniverseUUID() + "(.*).yml";
    String podsString =
        "{\"items\": [{\"status\": {\"startTime\": \"1234\", \"phase\": \"Running\", "
            + "\"podIP\": \"1.2.3.0\"}, \"spec\": {\"hostname\": \"yb-master-0\"},"
            + " \"metadata\": {\"namespace\": \""
            + NODE_PREFIX
            + "\"}},"
            + "{\"status\": {\"startTime\": \"1234\", \"phase\": \"Running\", "
            + "\"podIP\": \"1.2.3.2\"}, \"spec\": {\"hostname\": \"yb-tserver-0\"},"
            + " \"metadata\": {\"namespace\": \""
            + NODE_PREFIX
            + "\"}},"
            + "{\"status\": {\"startTime\": \"1234\", \"phase\": \"Running\", "
            + "\"podIP\": \"1.2.3.3\"}, \"spec\": {\"hostname\": \"yb-tserver-1\"},"
            + " \"metadata\": {\"namespace\": \""
            + NODE_PREFIX
            + "\"}}]}";
    List<Pod> pods = TestUtils.deserialize(podsString, PodList.class).getItems();
    when(mockKubernetesManager.getPodInfos(any(), any(), any())).thenReturn(pods);
    when(mockClient.getLeaderMasterHostAndPort())
        .thenReturn(HostAndPort.fromParts("yb-master-0.svc.cluster.local", 1234));
    setDumpEntitiesMock(defaultUniverse, "yb-tserver-2", false);
    factory
        .forUniverse(defaultUniverse)
        .setValue(UniverseConfKeys.ybEditWaitDurationBeforeBlacklistClear.getKey(), "1 ms");
    UniverseDefinitionTaskParams taskParams = new UniverseDefinitionTaskParams();
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    taskParams.expectedUniverseVersion = 2;
    taskParams.nodeDetailsSet = defaultUniverse.getUniverseDetails().nodeDetailsSet;
    UniverseDefinitionTaskParams.UserIntent newUserIntent =
        defaultUniverse.getUniverseDetails().getPrimaryCluster().userIntent.clone();
    newUserIntent.numNodes = 2;
    newUserIntent.tserverK8SNodeResourceSpec = new K8SNodeResourceSpec();
    newUserIntent.masterK8SNodeResourceSpec = new K8SNodeResourceSpec();
    PlacementInfo pi = defaultUniverse.getUniverseDetails().getPrimaryCluster().placementInfo;
    pi.cloudList.get(0).regionList.get(0).azList.get(0).numNodesInAZ = 2;
    TaskInfo taskInfo = submitTask(taskParams, newUserIntent, pi);
    assertEquals(Success, taskInfo.getTaskState());

    verify(mockKubernetesManager, times(1))
        .helmUpgrade(
            expectedUniverseUUID.capture(),
            expectedYbSoftwareVersion.capture(),
            expectedConfig.capture(),
            expectedNodePrefix.capture(),
            expectedNamespace.capture(),
            expectedOverrideFile.capture(),
            isNull(),
            eq(true));
    verify(mockKubernetesManager, times(2))
        .getPodInfos(
            expectedConfig.capture(), expectedNodePrefix.capture(), expectedNamespace.capture());

    assertEquals(YB_SOFTWARE_VERSION, expectedYbSoftwareVersion.getValue());
    assertEquals(config, expectedConfig.getValue());
    assertEquals(NODE_PREFIX, expectedNodePrefix.getValue());
    assertEquals(NODE_PREFIX, expectedNamespace.getValue());
    assertThat(expectedOverrideFile.getValue(), RegexMatcher.matchesRegex(overrideFileRegex));

    // Tserver scale-down (keepDeployment) is a non-rolling operation: it must not set partition
    // to 0, otherwise a prior non-restart template change would roll all surviving master/tserver
    // pods at once. Partition must equal the post-scale-down pod counts.
    Map<String, Object> partition = readPartitionOverrides(expectedOverrideFile.getValue());
    assertEquals(1, partition.get("master"));
    assertEquals(2, partition.get("tserver"));

    List<TaskInfo> subTasks = taskInfo.getSubTasks();
    Map<Integer, List<TaskInfo>> subTasksByPosition =
        subTasks.stream().collect(Collectors.groupingBy(TaskInfo::getPosition));
    assertTaskSequence(
        subTasksByPosition,
        KUBERNETES_REMOVE_POD_TASKS,
        getExpectedRemovePodTaskResults(),
        "remove");
  }

  @Test
  public void testChangeInstanceType() {
    setupUniverseSingleAZ(/* Create Masters */ true);
    factory
        .forUniverse(defaultUniverse)
        .setValue("yb.checks.node_disk_size.target_usage_percentage", "0");
    ArgumentCaptor<String> expectedYbSoftwareVersion = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<String> expectedNodePrefix = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<String> expectedNamespace = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<String> expectedOverrideFile = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<String> expectedPodName = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<Map<String, String>> expectedConfig = ArgumentCaptor.forClass(Map.class);
    ArgumentCaptor<UUID> expectedUniverseUUID = ArgumentCaptor.forClass(UUID.class);

    String overrideFileRegex = "(.*)" + defaultUniverse.getUniverseUUID() + "(.*).yml";
    String podsString =
        "{\"items\": [{\"status\": {\"startTime\": \"1234\", \"phase\": \"Running\", "
            + "\"podIP\": \"1.2.3.0\"}, \"spec\": {\"hostname\": \"yb-master-0\"},"
            + " \"metadata\": {\"namespace\": \""
            + NODE_PREFIX
            + "\"}},"
            + "{\"status\": {\"startTime\": \"1234\", \"phase\": \"Running\", "
            + "\"podIP\": \"1.2.2.0\"}, \"spec\": {\"hostname\": \"yb-tserver-0\"},"
            + " \"metadata\": {\"namespace\": \""
            + NODE_PREFIX
            + "\"}},"
            + "{\"status\": {\"startTime\": \"1234\", \"phase\": \"Running\", "
            + "\"podIP\": \"1.2.2.1\"}, \"spec\": {\"hostname\": \"yb-tserver-1\"},"
            + " \"metadata\": {\"namespace\": \""
            + NODE_PREFIX
            + "\"}},"
            + "{\"status\": {\"startTime\": \"1234\", \"phase\": \"Running\", "
            + "\"podIP\": \"1.2.2.2\"}, \"spec\": {\"hostname\": \"yb-tserver-2\"},"
            + " \"metadata\": {\"namespace\": \""
            + NODE_PREFIX
            + "\"}}]}";
    List<Pod> pods = TestUtils.deserialize(podsString, PodList.class).getItems();
    when(mockKubernetesManager.getPodInfos(any(), any(), any())).thenReturn(pods);

    UniverseDefinitionTaskParams taskParams = new UniverseDefinitionTaskParams();
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    taskParams.expectedUniverseVersion = 2;
    taskParams.nodeDetailsSet = defaultUniverse.getUniverseDetails().nodeDetailsSet;
    InstanceType.upsert(
        kubernetesProvider.getUuid(), "c5.xlarge", 10, 5.5, new InstanceType.InstanceTypeDetails());
    UniverseDefinitionTaskParams.UserIntent newUserIntent =
        defaultUniverse.getUniverseDetails().getPrimaryCluster().userIntent.clone();
    TestUtils.updateInstanceType(newUserIntent, "c5.xlarge");
    newUserIntent.tserverK8SNodeResourceSpec = new K8SNodeResourceSpec();
    newUserIntent.tserverK8SNodeResourceSpec.cpuCoreCount = 4.0;
    newUserIntent.masterK8SNodeResourceSpec = new K8SNodeResourceSpec();
    PlacementInfo pi = defaultUniverse.getUniverseDetails().getPrimaryCluster().placementInfo;
    TaskInfo taskInfo = submitTask(taskParams, newUserIntent, pi);
    assertEquals(Success, taskInfo.getTaskState());

    verify(mockKubernetesManager, times(3))
        .helmUpgrade(
            expectedUniverseUUID.capture(),
            expectedYbSoftwareVersion.capture(),
            expectedConfig.capture(),
            expectedNodePrefix.capture(),
            expectedNamespace.capture(),
            expectedOverrideFile.capture(),
            isNull(),
            eq(true));
    verify(mockKubernetesManager, times(3))
        .getPodObject(
            expectedConfig.capture(), expectedNodePrefix.capture(), expectedPodName.capture());
    verify(mockKubernetesManager, times(1))
        .getPodInfos(
            expectedConfig.capture(), expectedNodePrefix.capture(), expectedNamespace.capture());

    assertEquals(YB_SOFTWARE_VERSION, expectedYbSoftwareVersion.getValue());
    assertEquals(config, expectedConfig.getValue());
    assertEquals(NODE_PREFIX, expectedNodePrefix.getValue());
    assertEquals(NODE_PREFIX, expectedNamespace.getValue());
    assertThat(expectedOverrideFile.getValue(), RegexMatcher.matchesRegex(overrideFileRegex));

    List<TaskInfo> subTasks = taskInfo.getSubTasks();
    Map<Integer, List<TaskInfo>> subTasksByPosition =
        subTasks.stream().collect(Collectors.groupingBy(TaskInfo::getPosition));
    assertTaskSequence(
        subTasksByPosition,
        KUBERNETES_CHANGE_INSTANCE_TYPE_TASKS,
        getExpectedChangeInstaceTypeResults(),
        "change");
  }

  private Object readEnableLoadBalancer(String overrideFilePath) {
    try (InputStream is = new FileInputStream(new File(overrideFilePath))) {
      Map<String, Object> overrides = new Yaml().loadAs(is, Map.class);
      return overrides.get("enableLoadBalancer");
    } catch (IOException e) {
      throw new RuntimeException("Could not read helm override file: " + overrideFilePath, e);
    }
  }

  private void saveExposingService(
      ExposingServiceState primary, @Nullable ExposingServiceState readReplica) {
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> {
              UniverseDefinitionTaskParams details = u.getUniverseDetails();
              details.getPrimaryCluster().userIntent.enableExposingService = primary;
              if (readReplica != null) {
                details.getReadOnlyClusters().get(0).userIntent.enableExposingService = readReplica;
              }
              u.setUniverseDetails(details);
            });
  }

  /** Adds a one-pod read replica in az-1 to the single-AZ universe. */
  private void addReadReplica() {
    UniverseDefinitionTaskParams.UserIntent rrIntent =
        new UniverseDefinitionTaskParams.UserIntent();
    rrIntent.numNodes = 1;
    rrIntent.replicationFactor = 1;
    ProviderInitializer providerInitializer =
        TestUtils.getProviderInitializerForTests(rrIntent, kubernetesProvider.getUuid());
    providerInitializer.setProviderType(Common.CloudType.kubernetes);
    providerInitializer.setAccessCode("demo-access");
    providerInitializer.setDeviceInfo(ApiUtils.getDummyDeviceInfo(1, 100));
    UniverseDefinitionTaskParams.UserIntent primaryIntent =
        defaultUniverse.getUniverseDetails().getPrimaryCluster().userIntent;
    rrIntent.ybSoftwareVersion = primaryIntent.ybSoftwareVersion;
    rrIntent.tserverK8SNodeResourceSpec = primaryIntent.tserverK8SNodeResourceSpec;
    rrIntent.masterK8SNodeResourceSpec = primaryIntent.masterK8SNodeResourceSpec;
    rrIntent.regionList =
        Collections.singletonList(Region.getByCode(kubernetesProvider, "region-1").getUuid());
    PlacementInfo rrPlacement = new PlacementInfo();
    PlacementInfoUtil.addPlacementZone(
        AvailabilityZone.getByCode(kubernetesProvider, "az-1").getUuid(), rrPlacement, 1, 1, true);
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            ApiUtils.mockUniverseUpdaterWithReadReplica(rrIntent, rrPlacement));
    when(mockKubernetesManager.getPodInfos(any(), any(), any()))
        .thenAnswer(
            invocation ->
                String.valueOf(invocation.<String>getArgument(1)).contains("-rr")
                    ? tserverPods(1)
                    : rollbackPods(3));
  }

  /** Edits the primary cluster's expose service setting and nothing else. */
  private TaskInfo submitExposingServiceEdit(ExposingServiceState exposingService) {
    UniverseDefinitionTaskParams taskParams = new UniverseDefinitionTaskParams();
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    taskParams.expectedUniverseVersion = -1;
    taskParams.nodeDetailsSet = defaultUniverse.getUniverseDetails().nodeDetailsSet;
    UniverseDefinitionTaskParams.UserIntent newUserIntent =
        defaultUniverse.getUniverseDetails().getPrimaryCluster().userIntent.clone();
    newUserIntent.enableExposingService = exposingService;
    return submitTask(
        taskParams,
        newUserIntent,
        defaultUniverse.getUniverseDetails().getPrimaryCluster().placementInfo);
  }

  private Map<String, String> captureHelmUpgradeOverrideFiles(int times) {
    ArgumentCaptor<String> releaseName = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<String> overrideFile = ArgumentCaptor.forClass(String.class);
    verify(mockKubernetesManager, times(times))
        .helmUpgrade(
            any(),
            any(),
            any(),
            releaseName.capture(),
            any(),
            overrideFile.capture(),
            isNull(),
            eq(true));
    Map<String, String> result = new HashMap<>();
    for (int i = 0; i < times; i++) {
      result.put(releaseName.getAllValues().get(i), overrideFile.getAllValues().get(i));
    }
    return result;
  }

  @Test
  public void testExposingServiceChangeUpgradesWithoutRestart() {
    setupUniverseSingleAZ(/* Create Masters */ true);
    saveExposingService(ExposingServiceState.UNEXPOSED, null);
    when(mockKubernetesManager.getPodInfos(any(), any(), any())).thenReturn(rollbackPods(3));

    TaskInfo taskInfo = submitExposingServiceEdit(ExposingServiceState.EXPOSED);
    assertEquals(describeFailure(taskInfo), Success, taskInfo.getTaskState());

    String overrideFile = captureHelmUpgradeOverrideFiles(1).get(NODE_PREFIX);
    assertEquals(true, readEnableLoadBalancer(overrideFile));
    // The partitions stay at the pod counts, so no pod is replaced.
    Map<String, Object> partition = readPartitionOverrides(overrideFile);
    assertEquals(1, partition.get("master"));
    assertEquals(3, partition.get("tserver"));
    verify(mockKubernetesManager, times(0)).deletePod(any(), any(), any());
    Universe universe = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    assertEquals(
        ExposingServiceState.EXPOSED,
        universe.getUniverseDetails().getPrimaryCluster().userIntent.enableExposingService);
  }

  @Test
  public void testExposingServiceChangeWithInstanceTypeChange() {
    setupUniverseSingleAZ(/* Create Masters */ true);
    saveExposingService(ExposingServiceState.UNEXPOSED, null);
    factory
        .forUniverse(defaultUniverse)
        .setValue("yb.checks.node_disk_size.target_usage_percentage", "0");
    when(mockKubernetesManager.getPodInfos(any(), any(), any())).thenReturn(rollbackPods(3));

    UniverseDefinitionTaskParams taskParams = new UniverseDefinitionTaskParams();
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    taskParams.expectedUniverseVersion = -1;
    taskParams.nodeDetailsSet = defaultUniverse.getUniverseDetails().nodeDetailsSet;
    InstanceType.upsert(
        kubernetesProvider.getUuid(), "c5.xlarge", 10, 5.5, new InstanceType.InstanceTypeDetails());
    UniverseDefinitionTaskParams.UserIntent newUserIntent =
        defaultUniverse.getUniverseDetails().getPrimaryCluster().userIntent.clone();
    TestUtils.updateInstanceType(newUserIntent, "c5.xlarge");
    newUserIntent.tserverK8SNodeResourceSpec = new K8SNodeResourceSpec();
    newUserIntent.tserverK8SNodeResourceSpec.cpuCoreCount = 4.0;
    newUserIntent.masterK8SNodeResourceSpec = new K8SNodeResourceSpec();
    newUserIntent.enableExposingService = ExposingServiceState.EXPOSED;
    TaskInfo taskInfo =
        submitTask(
            taskParams,
            newUserIntent,
            defaultUniverse.getUniverseDetails().getPrimaryCluster().placementInfo);
    assertEquals(describeFailure(taskInfo), Success, taskInfo.getTaskState());

    // The tserver roll applies the new setting; no separate upgrade is added.
    ArgumentCaptor<String> overrideFile = ArgumentCaptor.forClass(String.class);
    verify(mockKubernetesManager, times(3))
        .helmUpgrade(any(), any(), any(), any(), any(), overrideFile.capture(), isNull(), eq(true));
    for (String file : overrideFile.getAllValues()) {
      assertEquals(true, readEnableLoadBalancer(file));
    }
  }

  @Test
  public void testExposingServiceChangeUpgradesReadReplica() {
    setupUniverseSingleAZ(/* Create Masters */ true);
    addReadReplica();
    saveExposingService(ExposingServiceState.UNEXPOSED, ExposingServiceState.UNEXPOSED);

    TaskInfo taskInfo = submitExposingServiceEdit(ExposingServiceState.EXPOSED);
    assertEquals(describeFailure(taskInfo), Success, taskInfo.getTaskState());

    Map<String, String> overrideFiles = captureHelmUpgradeOverrideFiles(2);
    assertEquals(true, readEnableLoadBalancer(overrideFiles.get(NODE_PREFIX)));
    assertEquals(true, readEnableLoadBalancer(overrideFiles.get(NODE_PREFIX + "-rr")));
    Universe universe = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    assertEquals(
        ExposingServiceState.EXPOSED,
        universe
            .getUniverseDetails()
            .getReadOnlyClusters()
            .get(0)
            .userIntent
            .enableExposingService);
  }

  @Test
  public void testReadReplicaExposingServiceBroughtInStepWithPrimary() {
    // As left by an edit that saved the primary cluster and failed before the read replica.
    setupUniverseSingleAZ(/* Create Masters */ true);
    addReadReplica();
    saveExposingService(ExposingServiceState.EXPOSED, ExposingServiceState.UNEXPOSED);

    TaskInfo taskInfo = submitExposingServiceEdit(ExposingServiceState.EXPOSED);
    assertEquals(describeFailure(taskInfo), Success, taskInfo.getTaskState());

    Map<String, String> overrideFiles = captureHelmUpgradeOverrideFiles(1);
    assertEquals(true, readEnableLoadBalancer(overrideFiles.get(NODE_PREFIX + "-rr")));
    Universe universe = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    assertEquals(
        ExposingServiceState.EXPOSED,
        universe
            .getUniverseDetails()
            .getReadOnlyClusters()
            .get(0)
            .userIntent
            .enableExposingService);
  }

  @Test
  public void testReadReplicaExposingServiceChangeRejected() {
    setupUniverseSingleAZ(/* Create Masters */ true);
    addReadReplica();
    saveExposingService(ExposingServiceState.UNEXPOSED, ExposingServiceState.UNEXPOSED);

    Cluster readReplica = defaultUniverse.getUniverseDetails().getReadOnlyClusters().get(0);
    readReplica.userIntent.enableExposingService = ExposingServiceState.EXPOSED;
    UniverseDefinitionTaskParams taskParams = new UniverseDefinitionTaskParams();
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    taskParams.expectedUniverseVersion = -1;
    taskParams.nodeDetailsSet = defaultUniverse.getUniverseDetails().nodeDetailsSet;
    taskParams.clusters = new ArrayList<>(Collections.singletonList(readReplica));
    taskParams.nodePrefix = NODE_PREFIX;

    PlatformServiceException e =
        assertThrows(
            PlatformServiceException.class,
            () -> commissioner.submit(TaskType.EditKubernetesUniverse, taskParams));
    assertEquals(BAD_REQUEST, e.getHttpStatus());
    assertThat(e.getMessage(), containsString("expose service setting follows the primary"));
  }

  @Test
  public void testAzOverridesChangeRejectedWithoutTheirSecrets() {
    setupUniverseSingleAZ(/* Create Masters */ true);
    String stored = "gflags:\n  tserver:\n    ycql_ldap_bind_passwd: dummy-stored-pass\n";
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u ->
                u.getUniverseDetails().getPrimaryCluster().userIntent.azOverrides =
                    new HashMap<>(Map.of("az-1", stored)));

    Cluster primary = defaultUniverse.getUniverseDetails().getPrimaryCluster();
    primary.userIntent.azOverrides =
        new HashMap<>(Map.of("az-1", stored.replace("dummy-stored-pass", "dummy-new-pass")));
    UniverseDefinitionTaskParams taskParams = new UniverseDefinitionTaskParams();
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    taskParams.expectedUniverseVersion = -1;
    taskParams.nodeDetailsSet = defaultUniverse.getUniverseDetails().nodeDetailsSet;
    taskParams.clusters = new ArrayList<>(Collections.singletonList(primary));
    taskParams.nodePrefix = NODE_PREFIX;

    PlatformServiceException e =
        assertThrows(
            PlatformServiceException.class,
            () -> commissioner.submit(TaskType.EditKubernetesUniverse, taskParams));
    assertEquals(BAD_REQUEST, e.getHttpStatus());
    String redacted = "gflags:\n  tserver:\n    ycql_ldap_bind_passwd: REDACTED\n";
    assertThat(
        e.getMessage(),
        containsString("previous overrides: " + redacted + ", new overrides: " + redacted));
  }

  //   @Test
  public void testEditKubernetesUniverseRetry() {
    setupUniverseSingleAZ(/* Create Masters */ true);
    factory
        .forUniverse(defaultUniverse)
        .setValue("yb.checks.node_disk_size.target_usage_percentage", "0");
    String podsString =
        "{\"items\": [{\"status\": {\"startTime\": \"1234\", \"phase\": \"Running\", "
            + "\"podIP\": \"1.2.3.1\"}, \"spec\": {\"hostname\": \"yb-master-0\"},"
            + " \"metadata\": {\"namespace\": \""
            + NODE_PREFIX
            + "\"}},"
            + "{\"status\": {\"startTime\": \"1234\", \"phase\": \"Running\", "
            + "\"podIP\": \"1.2.3.2\"}, \"spec\": {\"hostname\": \"yb-tserver-0\"},"
            + " \"metadata\": {\"namespace\": \""
            + NODE_PREFIX
            + "\"}},"
            + "{\"status\": {\"startTime\": \"1234\", \"phase\": \"Running\", "
            + "\"podIP\": \"1.2.3.3\"}, \"spec\": {\"hostname\": \"yb-tserver-1\"},"
            + " \"metadata\": {\"namespace\": \""
            + NODE_PREFIX
            + "\"}},"
            + "{\"status\": {\"startTime\": \"1234\", \"phase\": \"Running\", "
            + "\"podIP\": \"1.2.3.3\"}, \"spec\": {\"hostname\": \"yb-master-1\"},"
            + " \"metadata\": {\"namespace\": \""
            + NODE_PREFIX
            + "\"}},"
            + "{\"status\": {\"startTime\": \"1234\", \"phase\": \"Running\", "
            + "\"podIP\": \"1.2.3.3\"}, \"spec\": {\"hostname\": \"yb-master-2\"},"
            + " \"metadata\": {\"namespace\": \""
            + NODE_PREFIX
            + "\"}},"
            + "{\"status\": {\"startTime\": \"1234\", \"phase\": \"Running\", "
            + "\"podIP\": \"1.2.3.4\"}, \"spec\": {\"hostname\": \"yb-tserver-2\"},"
            + " \"metadata\": {\"namespace\": \""
            + NODE_PREFIX
            + "\"}}]}";
    List<Pod> pods = TestUtils.deserialize(podsString, PodList.class).getItems();
    when(mockKubernetesManager.getPodInfos(any(), any(), any())).thenReturn(pods);

    UniverseDefinitionTaskParams taskParams = new UniverseDefinitionTaskParams();
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    taskParams.expectedUniverseVersion = 2;
    taskParams.nodeDetailsSet = defaultUniverse.getUniverseDetails().nodeDetailsSet;
    UniverseDefinitionTaskParams.UserIntent newUserIntent =
        defaultUniverse.getUniverseDetails().getPrimaryCluster().userIntent.clone();
    newUserIntent.tserverK8SNodeResourceSpec = new K8SNodeResourceSpec();
    newUserIntent.masterK8SNodeResourceSpec = new K8SNodeResourceSpec();

    PlacementInfo pi = defaultUniverse.getUniverseDetails().getPrimaryCluster().placementInfo;
    pi.cloudList.get(0).regionList.get(0).azList.get(0).numNodesInAZ = 3;
    taskParams.upsertPrimaryCluster(newUserIntent, null, pi);
    taskParams.nodePrefix = NODE_PREFIX;
    taskParams.getPrimaryCluster().uuid =
        defaultUniverse.getUniverseDetails().getPrimaryCluster().uuid;
    super.verifyTaskRetries(
        defaultCustomer,
        CustomerTask.TaskType.Edit,
        CustomerTask.TargetType.Universe,
        defaultUniverse.getUniverseUUID(),
        TaskType.EditKubernetesUniverse,
        taskParams);
    checkUniverseNodesStates(taskParams.getUniverseUUID());
  }

  @Test
  public void testCheckEditKubernetesRerunDisallowedVolumeSizeChange() throws IOException {
    setupUniverseSingleAZ(true /*set masters */);
    ObjectMapper mapper = new ObjectMapper();
    UniverseDefinitionTaskParams taskParams =
        mapper.readValue(
            defaultUniverse.getUniverseDetailsJson(), UniverseDefinitionTaskParams.class);
    TestUtils.existingProviderInitializer(taskParams.clusters.get(0).userIntent)
        .updateDeviceInfo(
            deviceInfo -> deviceInfo.volumeSize = 150); /* Changed volume size 100 -> 150 */
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    TaskInfo taskInfo = new TaskInfo(TaskType.EditKubernetesUniverse, UUID.randomUUID());
    taskInfo.setTaskParams(Json.toJson(taskParams));
    boolean canRerun = EditKubernetesUniverse.checkEditKubernetesRerunAllowed(taskInfo);
    assertFalse(canRerun);
  }

  @Test
  public void testCheckEditKubernetesRerunDisallowedNumNodesChange() throws IOException {
    setupUniverseSingleAZ(true /*set masters */);
    ObjectMapper mapper = new ObjectMapper();
    UniverseDefinitionTaskParams taskParams =
        mapper.readValue(
            defaultUniverse.getUniverseDetailsJson(), UniverseDefinitionTaskParams.class);
    taskParams
            .clusters
            .get(0)
            .placementInfo
            .cloudList
            .get(0)
            .regionList
            .get(0)
            .azList
            .get(0)
            .numNodesInAZ +=
        1; /* Changed num nodes */
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    TaskInfo taskInfo = new TaskInfo(TaskType.EditKubernetesUniverse, UUID.randomUUID());
    taskInfo.setTaskParams(Json.toJson(taskParams));
    boolean canRerun = EditKubernetesUniverse.checkEditKubernetesRerunAllowed(taskInfo);
    assertFalse(canRerun);
  }

  @Test
  public void testCheckEditKubernetesRerunAllowedResourceSpecChange() throws IOException {
    setupUniverseSingleAZ(true /*set masters */);
    ObjectMapper mapper = new ObjectMapper();
    UniverseDefinitionTaskParams taskParams =
        mapper.readValue(
            defaultUniverse.getUniverseDetailsJson(), UniverseDefinitionTaskParams.class);
    taskParams.clusters.get(0).userIntent.masterK8SNodeResourceSpec.memoryGib += 1.0;
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    TaskInfo taskInfo = new TaskInfo(TaskType.EditKubernetesUniverse, UUID.randomUUID());
    taskInfo.setTaskParams(Json.toJson(taskParams));
    boolean canRerun = EditKubernetesUniverse.checkEditKubernetesRerunAllowed(taskInfo);
    assertTrue(canRerun);
  }

  @Test
  public void testShrinkUniverseDiskCheckTaskFails() {
    setupUniverseMultiAZ(true, 6);
    factory.globalRuntimeConf().setValue("yb.checks.leaderless_tablets.enabled", "false");
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
    factory
        .forUniverse(defaultUniverse)
        .setValue("yb.checks.node_disk_size.target_usage_percentage", "100");
    UniverseDefinitionTaskParams taskParams = new UniverseDefinitionTaskParams();
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    taskParams.expectedUniverseVersion = -1;
    taskParams.nodePrefix = defaultUniverse.getUniverseDetails().nodePrefix;
    taskParams.nodeDetailsSet = defaultUniverse.getUniverseDetails().nodeDetailsSet;
    taskParams.clusters = defaultUniverse.getUniverseDetails().clusters;
    Cluster primaryCluster = taskParams.getPrimaryCluster();
    UniverseDefinitionTaskParams.UserIntent newUserIntent = primaryCluster.userIntent.clone();
    PlacementInfo pi = defaultUniverse.getUniverseDetails().getPrimaryCluster().placementInfo;
    pi.cloudList.get(0).regionList.get(0).azList.get(0).numNodesInAZ = 1;
    pi.cloudList.get(0).regionList.get(0).azList.get(1).numNodesInAZ = 1;
    pi.cloudList.get(0).regionList.get(0).azList.get(2).numNodesInAZ = 1;
    newUserIntent.numNodes = 3;
    taskParams.getPrimaryCluster().userIntent = newUserIntent;
    PlacementInfoUtil.updateUniverseDefinition(
        taskParams, defaultCustomer.getId(), primaryCluster.uuid, EDIT);
    mockMetrics(taskParams.nodeDetailsSet, ServerType.TSERVER, 546.0);
    TaskInfo taskInfo = submitTask(taskParams, newUserIntent, pi);
    assertEquals(Failure, taskInfo.getTaskState());
    TaskInfo subTaskInfo =
        taskInfo.getSubTasks().stream()
            .filter(st -> st.getTaskType() == TaskType.ValidateNodeDiskSize)
            .findFirst()
            .get();
    String expectedMsg =
        "Additional disk size of 273.00 GB is needed, but only 27.00 GB is available";
    assertTrue(subTaskInfo.getErrorMessage().contains(expectedMsg));
  }

  @Test
  public void testShrinkUniverseDiskCheckTaskSuccess() {
    setupUniverseMultiAZ(true, 6);
    factory.globalRuntimeConf().setValue("yb.checks.leaderless_tablets.enabled", "false");
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
    factory
        .forUniverse(defaultUniverse)
        .setValue("yb.checks.node_disk_size.target_usage_percentage", "100");
    UniverseDefinitionTaskParams taskParams = new UniverseDefinitionTaskParams();
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    taskParams.expectedUniverseVersion = -1;
    taskParams.nodePrefix = defaultUniverse.getUniverseDetails().nodePrefix;
    taskParams.nodeDetailsSet = defaultUniverse.getUniverseDetails().nodeDetailsSet;
    taskParams.clusters = defaultUniverse.getUniverseDetails().clusters;
    Cluster primaryCluster = taskParams.getPrimaryCluster();
    UniverseDefinitionTaskParams.UserIntent newUserIntent = primaryCluster.userIntent.clone();
    PlacementInfo pi = defaultUniverse.getUniverseDetails().getPrimaryCluster().placementInfo;
    pi.cloudList.get(0).regionList.get(0).azList.get(0).numNodesInAZ = 1;
    pi.cloudList.get(0).regionList.get(0).azList.get(1).numNodesInAZ = 1;
    pi.cloudList.get(0).regionList.get(0).azList.get(2).numNodesInAZ = 1;
    newUserIntent.numNodes = 3;
    taskParams.getPrimaryCluster().userIntent = newUserIntent;
    PlacementInfoUtil.updateUniverseDefinition(
        taskParams, defaultCustomer.getId(), primaryCluster.uuid, EDIT);
    mockMetrics(taskParams.nodeDetailsSet, ServerType.TSERVER, 285.0);
    when(mockClient.getLeaderMasterHostAndPort())
        .thenReturn(HostAndPort.fromParts("yb-master-0_az-1.svc.cluster.local", 1234));
    String podsString_z1 =
        "{\"items\": [{\"status\": {\"startTime\": \"1234\", \"phase\": \"Running\", "
            + "\"podIP\": \"1.2.3.0\"}, \"spec\": {\"hostname\": \"yb-master-0\"},"
            + " \"metadata\": {\"namespace\": \""
            + "demo-universe-az-1"
            + "\"}},"
            + "{\"status\": {\"startTime\": \"1234\", \"phase\": \"Running\", "
            + "\"podIP\": \"1.2.2.0\"}, \"spec\": {\"hostname\": \"yb-tserver-0\"},"
            + " \"metadata\": {\"namespace\": \""
            + "demo-universe-az-1"
            + "\"}}]}";
    String podsString_z2 =
        "{\"items\": [{\"status\": {\"startTime\": \"1234\", \"phase\": \"Running\", "
            + "\"podIP\": \"1.2.3.0\"}, \"spec\": {\"hostname\": \"yb-master-0\"},"
            + " \"metadata\": {\"namespace\": \""
            + "demo-universe-az-2"
            + "\"}},"
            + "{\"status\": {\"startTime\": \"1234\", \"phase\": \"Running\", "
            + "\"podIP\": \"1.2.2.0\"}, \"spec\": {\"hostname\": \"yb-tserver-0\"},"
            + " \"metadata\": {\"namespace\": \""
            + "demo-universe-az-2"
            + "\"}}]}";
    String podsString_z3 =
        "{\"items\": [{\"status\": {\"startTime\": \"1234\", \"phase\": \"Running\", "
            + "\"podIP\": \"1.2.3.0\"}, \"spec\": {\"hostname\": \"yb-master-0\"},"
            + " \"metadata\": {\"namespace\": \""
            + "demo-universe-az-3"
            + "\"}},"
            + "{\"status\": {\"startTime\": \"1234\", \"phase\": \"Running\", "
            + "\"podIP\": \"1.2.2.0\"}, \"spec\": {\"hostname\": \"yb-tserver-0\"},"
            + " \"metadata\": {\"namespace\": \""
            + "demo-universe-az-3"
            + "\"}}]}";
    List<Pod> pods_z1 = TestUtils.deserialize(podsString_z1, PodList.class).getItems();
    List<Pod> pods_z2 = TestUtils.deserialize(podsString_z2, PodList.class).getItems();
    List<Pod> pods_z3 = TestUtils.deserialize(podsString_z3, PodList.class).getItems();
    when(mockKubernetesManager.getPodInfos(any(), any(), eq("demo-universe-az-1")))
        .thenReturn(pods_z1);
    when(mockKubernetesManager.getPodInfos(any(), any(), eq("demo-universe-az-2")))
        .thenReturn(pods_z2);
    when(mockKubernetesManager.getPodInfos(any(), any(), eq("demo-universe-az-3")))
        .thenReturn(pods_z3);
    TaskInfo taskInfo = submitTask(taskParams, newUserIntent, pi);
    assertEquals(Success, taskInfo.getTaskState());
  }

  @Test
  public void testShrinkUniverseDiskCheckTaskFailsModifiedTargetUsage() {
    setupUniverseMultiAZ(true, 6);
    factory.globalRuntimeConf().setValue("yb.checks.leaderless_tablets.enabled", "false");
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
    factory
        .forUniverse(defaultUniverse)
        .setValue("yb.checks.node_disk_size.target_usage_percentage", "120");
    UniverseDefinitionTaskParams taskParams = new UniverseDefinitionTaskParams();
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    taskParams.expectedUniverseVersion = -1;
    taskParams.nodePrefix = defaultUniverse.getUniverseDetails().nodePrefix;
    taskParams.nodeDetailsSet = defaultUniverse.getUniverseDetails().nodeDetailsSet;
    taskParams.clusters = defaultUniverse.getUniverseDetails().clusters;
    Cluster primaryCluster = taskParams.getPrimaryCluster();
    UniverseDefinitionTaskParams.UserIntent newUserIntent = primaryCluster.userIntent.clone();
    PlacementInfo pi = defaultUniverse.getUniverseDetails().getPrimaryCluster().placementInfo;
    pi.cloudList.get(0).regionList.get(0).azList.get(0).numNodesInAZ = 1;
    pi.cloudList.get(0).regionList.get(0).azList.get(1).numNodesInAZ = 1;
    pi.cloudList.get(0).regionList.get(0).azList.get(2).numNodesInAZ = 1;
    newUserIntent.numNodes = 3;
    taskParams.getPrimaryCluster().userIntent = newUserIntent;
    PlacementInfoUtil.updateUniverseDefinition(
        taskParams, defaultCustomer.getId(), primaryCluster.uuid, EDIT);
    mockMetrics(taskParams.nodeDetailsSet, ServerType.TSERVER, 285.0);
    TaskInfo taskInfo = submitTask(taskParams, newUserIntent, pi);
    assertEquals(Failure, taskInfo.getTaskState());
    TaskInfo subTaskInfo =
        taskInfo.getSubTasks().stream()
            .filter(st -> st.getTaskType() == TaskType.ValidateNodeDiskSize)
            .findFirst()
            .get();
    String expectedMsg =
        "Additional disk size of 199.50 GB is needed, but only 157.50 GB is available";
    assertTrue(subTaskInfo.getErrorMessage().contains(expectedMsg));
  }

  @Test
  public void testVolumeDecreaseForRRIsForbidden() {
    setupUniverseSingleAZ(/* Create Masters */ true);
    UniverseDefinitionTaskParams.UserIntent userIntent =
        new UniverseDefinitionTaskParams.UserIntent();
    userIntent.numNodes = 1;
    userIntent.replicationFactor = 1;

    ProviderInitializer providerInitializer =
        TestUtils.getProviderInitializerForTests(userIntent, kubernetesProvider.getUuid());
    providerInitializer.setProviderType(Common.CloudType.kubernetes);
    providerInitializer.setAccessCode("demo-access");
    providerInitializer.setDeviceInfo(ApiUtils.getDummyDeviceInfo(1, 100));

    userIntent.ybSoftwareVersion = "2.28.0.0";
    defaultUniverse = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    userIntent.regionList =
        Collections.singletonList(Region.getByCode(kubernetesProvider, "region-1").getUuid());
    PlacementInfo pi = new PlacementInfo();
    PlacementInfoUtil.addPlacementZone(
        AvailabilityZone.getByCode(kubernetesProvider, "az-1").getUuid(), pi, 1, 1, true);
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            ApiUtils.mockUniverseUpdaterWithReadReplica(userIntent, pi));

    UniverseDefinitionTaskParams taskParams = new UniverseDefinitionTaskParams();
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    taskParams.expectedUniverseVersion = defaultUniverse.getVersion();
    taskParams.nodeDetailsSet = defaultUniverse.getUniverseDetails().nodeDetailsSet;
    taskParams.clusters =
        Collections.singletonList(
            defaultUniverse.getUniverseDetails().getReadOnlyClusters().get(0));
    TestUtils.updateDeviceInfo(
        taskParams.getReadOnlyClusters().get(0).userIntent,
        ServerType.TSERVER,
        deviceInfo -> deviceInfo.volumeSize--);

    taskParams.nodePrefix = NODE_PREFIX;
    Exception expected = null;
    try {
      UUID taskUUID = commissioner.submit(TaskType.EditKubernetesUniverse, taskParams);
      waitForTask(taskUUID);
    } catch (Exception e) {
      expected = e;
    }
    assertNotNull(expected);
    assertTrue(
        expected.getMessage().contains("Cannot perform full move in this Kubernetes cluster"));
  }

  @Test
  public void testFullMoveNotSupportedFailsValidation() {
    // Universe with old DB version that does not support full move
    setupUniverseSingleAZ(/* setMasters */ true);
    defaultUniverse = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    Universe.saveDetails(
        defaultUniverse.getUniverseUUID(),
        u -> {
          u.getUniverseDetails().getPrimaryCluster().userIntent.ybSoftwareVersion = "2.28.0.0";
        });
    defaultUniverse = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());

    UniverseDefinitionTaskParams taskParams = new UniverseDefinitionTaskParams();
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    taskParams.expectedUniverseVersion = defaultUniverse.getVersion();
    taskParams.nodePrefix = NODE_PREFIX;
    taskParams.nodeDetailsSet = defaultUniverse.getUniverseDetails().nodeDetailsSet;
    taskParams.clusters = defaultUniverse.getUniverseDetails().clusters;
    Cluster primaryCluster = taskParams.getPrimaryCluster();
    UniverseDefinitionTaskParams.UserIntent newUserIntent = primaryCluster.userIntent.clone();
    // Change storage class to trigger full move (not just volume size change)
    TestUtils.updateDeviceInfo(
        newUserIntent, ServerType.TSERVER, deviceInfo -> deviceInfo.storageClass = "fast");
    PlacementInfo pi = defaultUniverse.getUniverseDetails().getPrimaryCluster().placementInfo;
    taskParams.upsertPrimaryCluster(newUserIntent, null, pi);
    taskParams.getPrimaryCluster().uuid = primaryCluster.uuid;

    Exception expected = null;
    try {
      UUID taskUUID = commissioner.submit(TaskType.EditKubernetesUniverse, taskParams);
      waitForTask(taskUUID);
    } catch (Exception e) {
      expected = e;
    }
    assertNotNull(expected);
    assertTrue(
        expected.getMessage().contains("Cannot perform full move in this Kubernetes cluster"));
  }

  @Test
  public void testFullMoveSupportedPassesValidation() {
    // Universe with DB version that supports full move - only volume size increase (no full move
    // needed) to verify we don't block normal edits. validateParams runs synchronously in submit().
    setupUniverseSingleAZ(/* setMasters */ true);
    defaultUniverse = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    Universe.saveDetails(
        defaultUniverse.getUniverseUUID(),
        u -> {
          u.getUniverseDetails().getPrimaryCluster().userIntent.ybSoftwareVersion =
              KubernetesUtil.MIN_VERSION_FULL_MOVE_SUPPORT_STABLE;
        });
    defaultUniverse = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());

    UniverseDefinitionTaskParams taskParams = new UniverseDefinitionTaskParams();
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    taskParams.expectedUniverseVersion = defaultUniverse.getVersion();
    taskParams.nodePrefix = NODE_PREFIX;
    taskParams.nodeDetailsSet = defaultUniverse.getUniverseDetails().nodeDetailsSet;
    taskParams.clusters = defaultUniverse.getUniverseDetails().clusters;
    Cluster primaryCluster = taskParams.getPrimaryCluster();
    UniverseDefinitionTaskParams.UserIntent newUserIntent = primaryCluster.userIntent.clone();
    DeviceInfo deviceInfo =
        newUserIntent.getBaseDeviceInfo(newUserIntent.maybeGetSingleProviderUUID().get());
    // Only increase volume size - does not need full move
    if (deviceInfo.volumeSize != null) {
      deviceInfo.volumeSize = deviceInfo.volumeSize + 10;
    } else {
      deviceInfo.volumeSize = 100;
      deviceInfo.numVolumes = 1;
    }
    PlacementInfo pi = defaultUniverse.getUniverseDetails().getPrimaryCluster().placementInfo;
    taskParams.upsertPrimaryCluster(newUserIntent, null, pi);
    taskParams.getPrimaryCluster().uuid = primaryCluster.uuid;
    // submit() calls validateParams synchronously; should not throw for volume-only increase
    UUID taskUUID = commissioner.submit(TaskType.EditKubernetesUniverse, taskParams);
    assertNotNull(taskUUID);
  }

  @Test
  public void testEditCannotTurnOnManagedLoadBalancer() {
    setupUniverseSingleAZ(/* setMasters */ true);
    defaultUniverse = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    UniverseDefinitionTaskParams taskParams = defaultUniverse.getUniverseDetails();
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    taskParams.expectedUniverseVersion = defaultUniverse.getVersion();
    UniverseDefinitionTaskParams.UserIntent.ManagedLoadBalancerConfig lbConfig =
        new UniverseDefinitionTaskParams.UserIntent.ManagedLoadBalancerConfig();
    lbConfig.setEnablePrivate(true);
    taskParams.getPrimaryCluster().userIntent.setManagedLoadBalancer(lbConfig);

    PlatformServiceException e =
        assertThrows(
            PlatformServiceException.class,
            () -> commissioner.submit(TaskType.EditKubernetesUniverse, taskParams));

    assertEquals(
        "Managed load balancers are not supported for Kubernetes universes", e.getMessage());
  }

  private void mockMetrics(
      Set<NodeDetails> nodeDetails, ServerType serverType, double totalUsedSizeGb) {
    List<MetricQueryResponse.Entry> sizeResponseList = new ArrayList<>();
    MetricQueryResponse.Entry entry = new MetricQueryResponse.Entry();
    entry.labels = new HashMap<>();
    entry.values = new ArrayList<>();
    entry.values.add(ImmutablePair.of(0.1, totalUsedSizeGb));
    sizeResponseList.add(entry);
    doReturn(sizeResponseList)
        .when(mockMetricQueryHelper)
        .queryDirect(contains(serverType.equals(ServerType.TSERVER) ? "yb-tserver" : "yb-master"));
  }

  private EditKubernetesUniverse createTaskWithParams(UniverseDefinitionTaskParams taskParams) {
    EditKubernetesUniverse task =
        new EditKubernetesUniverse(
            mockBaseTaskDependencies,
            mockKubernetesManagerFactory,
            mockOperatorStatusUpdaterFactory,
            mockYbcManager);
    task.initialize(taskParams);
    return task;
  }

  @Test
  public void testValidateStorageClassesOnEditSuccess() {
    setupUniverseSingleAZ(true);
    UniverseDefinitionTaskParams taskParams = new UniverseDefinitionTaskParams();
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    taskParams.nodeDetailsSet = defaultUniverse.getUniverseDetails().nodeDetailsSet;
    UniverseDefinitionTaskParams.UserIntent newUserIntent =
        defaultUniverse.getUniverseDetails().getPrimaryCluster().userIntent.clone();
    TestUtils.updateDeviceInfo(
        newUserIntent, ServerType.TSERVER, deviceInfo -> deviceInfo.storageClass = "standard");
    PlacementInfo pi = defaultUniverse.getUniverseDetails().getPrimaryCluster().placementInfo;
    taskParams.upsertPrimaryCluster(newUserIntent, null, pi);
    taskParams.getPrimaryCluster().uuid =
        defaultUniverse.getUniverseDetails().getPrimaryCluster().uuid;

    when(mockKubernetesManager.getStorageClass(any(), eq("standard")))
        .thenReturn(mock(StorageClass.class));

    EditKubernetesUniverse task = createTaskWithParams(taskParams);
    task.validateStorageClassesOnEdit();
  }

  @Test
  public void testValidateStorageClassesOnEditFailure() {
    setupUniverseSingleAZ(true);
    UniverseDefinitionTaskParams taskParams = new UniverseDefinitionTaskParams();
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    taskParams.nodeDetailsSet = defaultUniverse.getUniverseDetails().nodeDetailsSet;
    UniverseDefinitionTaskParams.UserIntent newUserIntent =
        defaultUniverse.getUniverseDetails().getPrimaryCluster().userIntent.clone();
    TestUtils.updateDeviceInfo(
        newUserIntent,
        ServerType.TSERVER,
        deviceInfo -> deviceInfo.storageClass = "nonexistent-sc");
    PlacementInfo pi = defaultUniverse.getUniverseDetails().getPrimaryCluster().placementInfo;
    taskParams.upsertPrimaryCluster(newUserIntent, null, pi);
    taskParams.getPrimaryCluster().uuid =
        defaultUniverse.getUniverseDetails().getPrimaryCluster().uuid;

    when(mockKubernetesManager.getStorageClass(any(), eq("nonexistent-sc")))
        .thenThrow(new RuntimeException("storage class not found"));

    EditKubernetesUniverse task = createTaskWithParams(taskParams);
    Exception thrown = null;
    try {
      task.validateStorageClassesOnEdit();
    } catch (RuntimeException e) {
      thrown = e;
    }
    assertNotNull(thrown);
    assertTrue(thrown.getMessage().contains("does not exist"));
    assertTrue(thrown.getMessage().contains("nonexistent-sc"));
    assertTrue(thrown.getMessage().contains("tserver"));
  }

  @Test
  public void testEditKubernetesUniverseIsRollbackable() {
    // @CanRollback wiring: the K8s edit is rollbackable, the rollback task itself is not.
    assertTrue(
        com.yugabyte.yw.commissioner.Commissioner.canTaskTypeRollback(
            TaskType.EditKubernetesUniverse));
    assertFalse(
        com.yugabyte.yw.commissioner.Commissioner.canTaskTypeRollback(
            TaskType.RollbackEditKubernetesUniverse));
  }

  // Builds a pod list of 1 master + numTservers tservers in the single-AZ namespace.
  private List<Pod> rollbackPods(int numTservers) {
    StringBuilder sb = new StringBuilder("{\"items\": [");
    sb.append(rollbackPodJson("yb-master-0", "1.2.3.0"));
    for (int i = 0; i < numTservers; i++) {
      sb.append(",").append(rollbackPodJson("yb-tserver-" + i, "1.2.3." + (i + 1)));
    }
    sb.append("]}");
    return TestUtils.deserialize(sb.toString(), PodList.class).getItems();
  }

  private List<Pod> tserverPods(int numTservers) {
    StringBuilder sb = new StringBuilder("{\"items\": [");
    for (int i = 0; i < numTservers; i++) {
      sb.append(i == 0 ? "" : ",").append(rollbackPodJson("yb-tserver-" + i, "1.2.3." + (i + 1)));
    }
    sb.append("]}");
    return TestUtils.deserialize(sb.toString(), PodList.class).getItems();
  }

  private String rollbackPodJson(String hostname, String ip) {
    return "{\"status\": {\"startTime\": \"1234\", \"phase\": \"Running\", \"podIP\": \""
        + ip
        + "\"}, \"spec\": {\"hostname\": \""
        + hostname
        + "\"}, \"metadata\": {\"namespace\": \""
        + NODE_PREFIX
        + "\"}}";
  }

  @Test
  public void testRollbackEditKubernetesUniverseHappyPathAfterFailedExpand()
      throws InterruptedException {
    setupUniverseSingleAZ(/* Create Masters */ true);
    factory.globalRuntimeConf().setValue("yb.task.enable_edit_auto_rollback", "false");
    factory.globalRuntimeConf().setValue("yb.task.allow_edit_universe_rollback", "true");
    factory
        .forUniverse(defaultUniverse)
        .setValue("yb.checks.node_disk_size.target_usage_percentage", "0");

    Universe universe = defaultUniverse;
    int tserversBefore = universe.getUniverseDetails().getPrimaryCluster().userIntent.numNodes;

    // Report the target (5-tserver) pod set for the expand attempt.
    when(mockKubernetesManager.getPodInfos(any(), any(), any())).thenReturn(rollbackPods(5));
    // Fail the edit in the safe window (scale-up helm upgrade, before the MarkRollbackUnsafe
    // checkpoint). The freeze already captured the delta with rollbackSafe=true.
    doThrow(new RuntimeException("helm boom"))
        .when(mockKubernetesManager)
        .helmUpgrade(any(), any(), any(), any(), any(), any(), isNull(), eq(true));

    UniverseDefinitionTaskParams taskParams = new UniverseDefinitionTaskParams();
    taskParams.setUniverseUUID(universe.getUniverseUUID());
    taskParams.expectedUniverseVersion = 2;
    taskParams.nodeDetailsSet = universe.getUniverseDetails().nodeDetailsSet;
    UniverseDefinitionTaskParams.UserIntent newUserIntent =
        universe.getUniverseDetails().getPrimaryCluster().userIntent.clone();
    newUserIntent.numNodes = 5;
    newUserIntent.tserverK8SNodeResourceSpec = new K8SNodeResourceSpec();
    newUserIntent.masterK8SNodeResourceSpec = new K8SNodeResourceSpec();
    PlacementInfo pi = universe.getUniverseDetails().getPrimaryCluster().placementInfo;
    pi.cloudList.get(0).regionList.get(0).azList.get(0).numNodesInAZ = 5;
    TaskInfo failedEdit = submitTask(taskParams, newUserIntent, pi);
    assertEquals(Failure, failedEdit.getTaskState());

    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertNotNull(universe.getStateTransitionDetails());
    assertTrue(universe.getStateTransitionDetails().isRollbackSafe());
    assertTrue(commissioner.canTaskRollback(failedEdit));
    assertTrue(commissioner.canTaskRollbackDetailed(failedEdit));
    // With the flag off, neither listing nor submit offers rollback of the same failed edit.
    EditKubernetesUniverseRollbackComputer rollbackComputer =
        app.injector().instanceOf(EditKubernetesUniverseRollbackComputer.class);
    assertTrue(rollbackComputer.isEnabled());
    factory.globalRuntimeConf().setValue("yb.task.allow_edit_universe_rollback", "false");
    assertFalse(rollbackComputer.isEnabled());
    assertFalse(commissioner.canTaskRollback(failedEdit));
    assertFalse(commissioner.canTaskRollbackDetailed(failedEdit));
    factory.globalRuntimeConf().setValue("yb.task.allow_edit_universe_rollback", "true");

    // Scale-back-down rollback: helm succeeds, pods report the restored pre-edit set.
    doNothing()
        .when(mockKubernetesManager)
        .helmUpgrade(any(), any(), any(), any(), any(), any(), isNull(), eq(true));
    when(mockKubernetesManager.getPodInfos(any(), any(), any()))
        .thenReturn(rollbackPods(tserversBefore));

    // PLAT-23216: a YBC throttle update while the edit is failed must survive the rollback, in
    // both the restored details and the helm values the rollback renders.
    Map<String, String> throttleFlags = Map.of("max_concurrent_uploads", "8");
    Universe.saveDetails(
        universe.getUniverseUUID(),
        u -> u.getUniverseDetails().getPrimaryCluster().userIntent.ybcFlags = throttleFlags,
        false);

    UniverseDefinitionTaskParams rollbackParams =
        Json.fromJson(failedEdit.getTaskParams(), UniverseDefinitionTaskParams.class);
    rollbackParams.setUniverseUUID(universe.getUniverseUUID());
    rollbackParams.expectedUniverseVersion = -1;
    UUID rollbackUuid =
        commissioner.submit(TaskType.RollbackEditKubernetesUniverse, rollbackParams);
    TaskInfo rollbackInfo = waitForTask(rollbackUuid);
    assertEquals(Success, rollbackInfo.getTaskState());

    // Rollback scales the StatefulSet back down (helm) then restores details, in that order.
    List<TaskType> rollbackTypes =
        rollbackInfo.getSubTasks().stream().map(TaskInfo::getTaskType).collect(Collectors.toList());
    int helmIdx = rollbackTypes.indexOf(TaskType.KubernetesCommandExecutor);
    int restoreIdx = rollbackTypes.indexOf(TaskType.RestoreUniverseDetailsFromDelta);
    int successIdx = rollbackTypes.indexOf(TaskType.UniverseUpdateSucceeded);
    // The edit failed before POD_INFO recorded any new pod, so there is nothing to drain.
    assertFalse(rollbackTypes.contains(TaskType.ModifyBlackList));
    assertFalse(rollbackTypes.contains(TaskType.WaitForDataMove));
    assertTrue("expected a helm/kubernetes command", helmIdx >= 0);
    assertTrue("details restored after scale-down", restoreIdx > helmIdx);
    assertTrue("update marked successful last", successIdx > restoreIdx);

    // A scale-down helm upgrade was issued to shrink the StatefulSet back to the pre-edit size.
    verify(mockKubernetesManager, atLeastOnce())
        .helmUpgrade(any(), any(), any(), any(), any(), any(), isNull(), eq(true));

    List<KubernetesCommandExecutor.Params> helmUpgrades =
        rollbackInfo.getSubTasks().stream()
            .filter(t -> t.getTaskType() == TaskType.KubernetesCommandExecutor)
            .map(t -> Json.fromJson(t.getTaskParams(), KubernetesCommandExecutor.Params.class))
            .filter(p -> p.commandType == HELM_UPGRADE)
            .collect(Collectors.toList());
    assertFalse(helmUpgrades.isEmpty());
    for (KubernetesCommandExecutor.Params p : helmUpgrades) {
      assertEquals(throttleFlags, p.universeDetails.getPrimaryCluster().userIntent.ybcFlags);
    }

    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertEquals(
        tserversBefore, universe.getUniverseDetails().getPrimaryCluster().userIntent.numNodes);
    assertEquals(
        throttleFlags, universe.getUniverseDetails().getPrimaryCluster().userIntent.ybcFlags);
    assertTrue(universe.getUniverseDetails().updateSucceeded);
    assertNull(universe.getUniverseDetails().placementModificationTaskUuid);
    assertNull(universe.getStateTransitionDetails());
  }

  // A tserver memory-only edit of the single-AZ universe. It adds no pods, so the K8s edit allows a
  // fresh rerun of it on the failed universe.
  private UUID submitTserverMemoryEdit(double addMemoryGib) throws InterruptedException {
    Universe universe = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    UniverseDefinitionTaskParams taskParams = new UniverseDefinitionTaskParams();
    taskParams.setUniverseUUID(universe.getUniverseUUID());
    taskParams.expectedUniverseVersion = -1;
    taskParams.nodePrefix = NODE_PREFIX;
    taskParams.nodeDetailsSet = universe.getUniverseDetails().nodeDetailsSet;
    UniverseDefinitionTaskParams.UserIntent newUserIntent =
        universe.getUniverseDetails().getPrimaryCluster().userIntent.clone();
    newUserIntent.tserverK8SNodeResourceSpec = new K8SNodeResourceSpec();
    newUserIntent.tserverK8SNodeResourceSpec.memoryGib += addMemoryGib;
    newUserIntent.masterK8SNodeResourceSpec = new K8SNodeResourceSpec();
    taskParams.upsertPrimaryCluster(
        newUserIntent, null, universe.getUniverseDetails().getPrimaryCluster().placementInfo);
    taskParams.getPrimaryCluster().uuid = universe.getUniverseDetails().getPrimaryCluster().uuid;
    return commissioner.submit(TaskType.EditKubernetesUniverse, taskParams);
  }

  // Runs the memory edit and aborts it right after its freeze, before its MarkRollbackUnsafe.
  private TaskInfo memoryEditAbortedAfterFreeze(double addMemoryGib) throws InterruptedException {
    try {
      setPausePosition(0);
      UUID taskUuid = submitTserverMemoryEdit(addMemoryGib);
      waitForTaskPaused(taskUuid);
      setAbortPosition(firstSubTaskPosition(taskUuid, TaskType.FreezeUniverse) + 1);
      commissioner.resumeTask(taskUuid);
      TaskInfo taskInfo = waitForTask(taskUuid);
      assertEquals(Aborted, taskInfo.getTaskState());
      return taskInfo;
    } finally {
      clearAbortOrPausePositions();
    }
  }

  // The pre-edit state captured by the first attempt of the edit rerun below.
  private UniverseDefinitionTaskParams firstAttemptBefore;

  /**
   * Fails a tserver memory edit, after or inside its rollback-safe window, then reruns the same
   * edit and aborts the rerun right after its freeze. Returns the rerun.
   */
  private TaskInfo rerunMemoryEditAbortedAfterFreeze(boolean firstAttemptCrossesCheckpoint)
      throws InterruptedException {
    setupUniverseSingleAZ(/* Create Masters */ true);
    enableManualEditRollback();
    if (firstAttemptCrossesCheckpoint) {
      // The pod roll is the first helm upgrade, and it runs after MarkRollbackUnsafe.
      doThrow(new RuntimeException("helm boom"))
          .when(mockKubernetesManager)
          .helmUpgrade(any(), any(), any(), any(), any(), any(), isNull(), eq(true));
      TaskInfo firstEdit = waitForTask(submitTserverMemoryEdit(1.0));
      assertEquals(describeFailure(firstEdit), Failure, firstEdit.getTaskState());
    } else {
      memoryEditAbortedAfterFreeze(1.0);
    }
    Universe universe = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    assertNotNull(universe.getStateTransitionDetails());
    assertEquals(
        !firstAttemptCrossesCheckpoint, universe.getStateTransitionDetails().isRollbackSafe());
    firstAttemptBefore = universe.getStateTransitionDetails().getBeforeUniverseDetails();

    // The rerun asks for a different memory value than the first attempt.
    TaskInfo rerun = memoryEditAbortedAfterFreeze(2.0);
    universe = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    assertEquals(rerun.getUuid(), universe.getUniverseDetails().placementModificationTaskUuid);
    assertNotNull(universe.getStateTransitionDetails());
    return rerun;
  }

  @Test
  public void testRerunAfterUnsafeEditFailureStaysNonRollbackable() throws InterruptedException {
    TaskInfo rerun = rerunMemoryEditAbortedAfterFreeze(/* firstAttemptCrossesCheckpoint */ true);
    // The first attempt rolled pods past its rollback checkpoint, so the rerun must not be
    // rollbackable even though its own freeze captures a new checkpoint.
    Universe universe = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    assertFalse(universe.getStateTransitionDetails().isRollbackSafe());
    // "before" is the pre-edit state and "target" is the rerun's own spec. (This attempt fails
    // before the new intent is saved, so the rerun's own snapshot also matches "before" here.)
    StateTransitionDetails details = universe.getStateTransitionDetails();
    assertEquals(
        Json.toJson(firstAttemptBefore.getPrimaryCluster().userIntent),
        Json.toJson(details.getBeforeUniverseDetails().getPrimaryCluster().userIntent));
    assertEquals(
        new K8SNodeResourceSpec().memoryGib + 2.0,
        details
            .getTargetUniverseDetails()
            .getPrimaryCluster()
            .userIntent
            .tserverK8SNodeResourceSpec
            .memoryGib,
        0);
    assertFalse(commissioner.canTaskRollbackDetailed(rerun));
  }

  @Test
  public void testRerunAfterSafeWindowEditFailureStaysRollbackable() throws InterruptedException {
    TaskInfo rerun = rerunMemoryEditAbortedAfterFreeze(/* firstAttemptCrossesCheckpoint */ false);
    Universe universe = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    assertTrue(universe.getStateTransitionDetails().isRollbackSafe());
    assertTrue(commissioner.canTaskRollbackDetailed(rerun));
  }

  /**
   * Expands the single-AZ universe from 3 to 5 tservers, aborts the edit just before
   * MarkRollbackUnsafe (after the new pods were recorded), and rolls it back. The master leader
   * reports no tablets on the drained tservers, so they are safe to delete.
   */
  private TaskInfo rollBackExpandWithRecordedNewPods() throws InterruptedException {
    setupUniverseSingleAZ(/* Create Masters */ true);
    enableManualEditRollback();
    Universe universe = defaultUniverse;
    int tserversBefore = universe.getUniverseDetails().getPrimaryCluster().userIntent.numNodes;
    // The scale-up and its POD_INFO succeed, so the universe records the two new pods.
    when(mockKubernetesManager.getPodInfos(any(), any(), any())).thenReturn(rollbackPods(5));

    UniverseDefinitionTaskParams taskParams = new UniverseDefinitionTaskParams();
    taskParams.setUniverseUUID(universe.getUniverseUUID());
    taskParams.expectedUniverseVersion = -1;
    taskParams.nodeDetailsSet = universe.getUniverseDetails().nodeDetailsSet;
    UniverseDefinitionTaskParams.UserIntent newUserIntent =
        universe.getUniverseDetails().getPrimaryCluster().userIntent.clone();
    newUserIntent.numNodes = 5;
    newUserIntent.tserverK8SNodeResourceSpec = new K8SNodeResourceSpec();
    newUserIntent.masterK8SNodeResourceSpec = new K8SNodeResourceSpec();
    PlacementInfo pi = universe.getUniverseDetails().getPrimaryCluster().placementInfo;
    pi.cloudList.get(0).regionList.get(0).azList.get(0).numNodesInAZ = 5;
    taskParams.upsertPrimaryCluster(newUserIntent, null, pi);
    taskParams.nodePrefix = NODE_PREFIX;
    taskParams.getPrimaryCluster().uuid =
        defaultUniverse.getUniverseDetails().getPrimaryCluster().uuid;

    // Abort the edit just before MarkRollbackUnsafe: the new pods run, the edit stays rollbackable.
    TaskInfo failedEdit;
    try {
      setPausePosition(0);
      UUID taskUuid = commissioner.submit(TaskType.EditKubernetesUniverse, taskParams);
      waitForTaskPaused(taskUuid);
      setPausePosition(firstSubTaskPosition(taskUuid, TaskType.FreezeUniverse) + 1);
      commissioner.resumeTask(taskUuid);
      waitForTaskPaused(taskUuid);
      setAbortPosition(firstSubTaskPosition(taskUuid, TaskType.MarkRollbackUnsafe));
      commissioner.resumeTask(taskUuid);
      failedEdit = waitForTask(taskUuid);
    } finally {
      clearAbortOrPausePositions();
    }
    assertEquals(Aborted, failedEdit.getTaskState());
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertEquals(5, universe.getTServers().size());
    assertTrue(universe.getStateTransitionDetails().isRollbackSafe());

    when(mockKubernetesManager.getPodInfos(any(), any(), any()))
        .thenReturn(rollbackPods(tserversBefore));
    factory
        .forUniverse(universe)
        .setValue(UniverseConfKeys.ybEditWaitDurationBeforeBlacklistClear.getKey(), "1 ms");
    when(mockClient.getLeaderMasterHostAndPort())
        .thenReturn(HostAndPort.fromParts(universe.getMasters().get(0).cloudInfo.private_ip, 1234));
    setDumpEntitiesMock(universe, "", false);
    TaskInfo rollbackInfo = submitRollbackEditKubernetesUniverse(failedEdit, universe);
    assertEquals(describeFailure(rollbackInfo), Success, rollbackInfo.getTaskState());
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertEquals(tserversBefore, universe.getTServers().size());
    assertNull(universe.getStateTransitionDetails());
    return rollbackInfo;
  }

  @Test
  public void testRollbackEditKubernetesUniverseDrainsAddedTserversBeforeRemovingThem()
      throws InterruptedException {
    TaskInfo rollbackInfo = rollBackExpandWithRecordedNewPods();
    int tserversBefore =
        defaultUniverse.getUniverseDetails().getPrimaryCluster().userIntent.numNodes;
    // The added tservers are blacklisted and drained before the scale-down, then unblacklisted.
    List<TaskInfo> subTasks = rollbackInfo.getSubTasks();
    List<TaskType> types =
        subTasks.stream().map(TaskInfo::getTaskType).collect(Collectors.toList());
    int waitForServersIdx = types.indexOf(TaskType.WaitForServer);
    int blacklistIdx = types.indexOf(TaskType.ModifyBlackList);
    int dataMoveIdx = types.indexOf(TaskType.WaitForDataMove);
    int scaleDownIdx =
        IntStream.range(0, subTasks.size())
            .filter(
                i ->
                    types.get(i) == TaskType.KubernetesCommandExecutor
                        && HELM_UPGRADE
                            .name()
                            .equals(subTasks.get(i).getTaskParams().path("commandType").asText()))
            .findFirst()
            .orElse(-1);
    int waitIdx = types.lastIndexOf(TaskType.WaitForDuration);
    int unblacklistIdx = types.lastIndexOf(TaskType.ModifyBlackList);
    assertTrue("blacklist added tservers", blacklistIdx >= 0);
    assertTrue("wait for the surviving tservers first", waitForServersIdx >= 0);
    assertTrue("wait for the surviving tservers first", waitForServersIdx < blacklistIdx);
    assertTrue("wait for data move after blacklist", dataMoveIdx > blacklistIdx);
    assertTrue("scale down after data move", scaleDownIdx > dataMoveIdx);
    assertTrue("wait before clearing the blacklist", waitIdx > scaleDownIdx);
    assertTrue("unblacklist after the wait", unblacklistIdx > waitIdx);
    JsonNode blacklisted = subTasks.get(blacklistIdx).getTaskParams().get("addNodes");
    assertEquals(5 - tserversBefore, blacklisted.size());
  }

  private static String describeFailure(TaskInfo taskInfo) {
    java.util.function.Function<String, String> tail =
        m -> m == null ? "null" : m.substring(Math.max(0, m.lastIndexOf("hit error:")));
    return tail.apply(taskInfo.getErrorMessage())
        + " | failed subtasks: "
        + taskInfo.getSubTasks().stream()
            .filter(t -> t.getTaskState() == Failure)
            .map(t -> t.getTaskType() + ": " + tail.apply(t.getErrorMessage()))
            .collect(Collectors.joining("; "));
  }

  private void enableManualEditRollback() {
    factory.globalRuntimeConf().setValue("yb.task.enable_edit_auto_rollback", "false");
    factory.globalRuntimeConf().setValue("yb.task.allow_edit_universe_rollback", "true");
    factory
        .forUniverse(defaultUniverse)
        .setValue("yb.checks.node_disk_size.target_usage_percentage", "0");
  }

  private TaskInfo submitRollbackEditKubernetesUniverse(TaskInfo failedEdit, Universe universe)
      throws InterruptedException {
    UniverseDefinitionTaskParams rollbackParams =
        Json.fromJson(failedEdit.getTaskParams(), UniverseDefinitionTaskParams.class);
    rollbackParams.setUniverseUUID(universe.getUniverseUUID());
    rollbackParams.expectedUniverseVersion = -1;
    return waitForTask(
        commissioner.submit(TaskType.RollbackEditKubernetesUniverse, rollbackParams));
  }

  /**
   * Adds a one-pod read replica to the single-AZ universe, then fails a read-replica-only edit that
   * adds a pod, in the safe window (before the MarkRollbackUnsafe checkpoint). Like the API, the
   * edit carries only the read replica cluster.
   */
  private TaskInfo failReadReplicaOnlyEdit() throws InterruptedException {
    setupUniverseSingleAZ(/* Create Masters */ true);
    enableManualEditRollback();
    UniverseDefinitionTaskParams.UserIntent rrIntent =
        new UniverseDefinitionTaskParams.UserIntent();
    rrIntent.numNodes = 1;
    rrIntent.replicationFactor = 1;
    ProviderInitializer providerInitializer =
        TestUtils.getProviderInitializerForTests(rrIntent, kubernetesProvider.getUuid());
    providerInitializer.setProviderType(Common.CloudType.kubernetes);
    providerInitializer.setAccessCode("demo-access");
    providerInitializer.setDeviceInfo(ApiUtils.getDummyDeviceInfo(1, 100));
    UniverseDefinitionTaskParams.UserIntent primaryIntent =
        defaultUniverse.getUniverseDetails().getPrimaryCluster().userIntent;
    rrIntent.ybSoftwareVersion = primaryIntent.ybSoftwareVersion;
    rrIntent.tserverK8SNodeResourceSpec = primaryIntent.tserverK8SNodeResourceSpec;
    rrIntent.masterK8SNodeResourceSpec = primaryIntent.masterK8SNodeResourceSpec;
    rrIntent.regionList =
        Collections.singletonList(Region.getByCode(kubernetesProvider, "region-1").getUuid());
    PlacementInfo rrPlacement = new PlacementInfo();
    PlacementInfoUtil.addPlacementZone(
        AvailabilityZone.getByCode(kubernetesProvider, "az-1").getUuid(), rrPlacement, 1, 1, true);
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            ApiUtils.mockUniverseUpdaterWithReadReplica(rrIntent, rrPlacement));

    Cluster readReplica = defaultUniverse.getUniverseDetails().getReadOnlyClusters().get(0);
    readReplica.userIntent.numNodes = 2;
    readReplica.placementInfo.cloudList.get(0).regionList.get(0).azList.get(0).numNodesInAZ = 2;
    UniverseDefinitionTaskParams taskParams = new UniverseDefinitionTaskParams();
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    taskParams.expectedUniverseVersion = defaultUniverse.getVersion();
    taskParams.nodeDetailsSet = defaultUniverse.getUniverseDetails().nodeDetailsSet;
    taskParams.clusters = new ArrayList<>(Collections.singletonList(readReplica));
    taskParams.nodePrefix = NODE_PREFIX;

    when(mockKubernetesManager.getPodInfos(any(), any(), any())).thenReturn(rollbackPods(3));
    doThrow(new RuntimeException("helm boom"))
        .when(mockKubernetesManager)
        .helmUpgrade(any(), any(), any(), any(), any(), any(), isNull(), eq(true));
    TaskInfo failedEdit =
        waitForTask(commissioner.submit(TaskType.EditKubernetesUniverse, taskParams));
    assertEquals(describeFailure(failedEdit), Failure, failedEdit.getTaskState());
    verify(mockKubernetesManager, atLeastOnce())
        .helmUpgrade(any(), any(), any(), any(), any(), any(), isNull(), eq(true));
    return failedEdit;
  }

  /** Rolls back the failed read-replica-only edit and checks the universe is restored. */
  private void rollBackReadReplicaOnlyEdit(TaskInfo failedEdit) throws InterruptedException {
    doNothing()
        .when(mockKubernetesManager)
        .helmUpgrade(any(), any(), any(), any(), any(), any(), isNull(), eq(true));
    // The rollback waits for the pre-edit pod count of each cluster: the primary's masters and
    // tservers, and the read replica's single tserver (its helm release name ends in "-rr").
    when(mockKubernetesManager.getPodInfos(any(), any(), any()))
        .thenAnswer(
            invocation ->
                String.valueOf(invocation.<String>getArgument(1)).contains("-rr")
                    ? tserverPods(1)
                    : rollbackPods(3));
    Universe universe = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    TaskInfo rollbackInfo = submitRollbackEditKubernetesUniverse(failedEdit, universe);
    assertEquals(describeFailure(rollbackInfo), Success, rollbackInfo.getTaskState());

    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertEquals(1, universe.getUniverseDetails().getReadOnlyClusters().get(0).userIntent.numNodes);
    // Code that reads clusters.get(0) as the primary must still get the primary.
    assertEquals(
        UniverseDefinitionTaskParams.ClusterType.PRIMARY,
        universe.getUniverseDetails().clusters.get(0).clusterType);
    assertTrue(universe.getUniverseDetails().updateSucceeded);
    assertNull(universe.getUniverseDetails().placementModificationTaskUuid);
    assertNull(universe.getStateTransitionDetails());
  }

  @Test
  public void testRollbackEditKubernetesUniverseOfReadReplicaOnlyEdit()
      throws InterruptedException {
    TaskInfo failedEdit = failReadReplicaOnlyEdit();
    Universe universe = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    StateTransitionDetails details = universe.getStateTransitionDetails();
    assertNotNull(details);
    assertTrue(details.isRollbackSafe());
    // The primary is not edited, so the checkpoint keeps it as part of the target, first.
    assertEquals(
        UniverseDefinitionTaskParams.ClusterType.PRIMARY,
        details.getTargetUniverseDetails().clusters.get(0).clusterType);
    assertTrue(commissioner.canTaskRollbackDetailed(failedEdit));

    rollBackReadReplicaOnlyEdit(failedEdit);
  }

  @Test
  public void testRollbackEditKubernetesUniverseOfReadReplicaOnlyEditWithPrimaryLastCheckpoint()
      throws InterruptedException {
    TaskInfo failedEdit = failReadReplicaOnlyEdit();
    Universe universe = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    // A checkpoint whose target lists the primary after the read replica, as an older build wrote
    // it. The rollback must still restore the primary first.
    StateTransitionDetails details = universe.getStateTransitionDetails();
    UniverseDefinitionTaskParams target = details.getTargetUniverseDetails();
    target.clusters.sort(
        Comparator.comparing(
            c -> c.clusterType == UniverseDefinitionTaskParams.ClusterType.PRIMARY));
    JsonNode primaryLastDelta =
        DeltaEvaluator.buildDeltaJsonTree(
            details.getBeforeUniverseDetails(), target, new NodeDetailsArrayComparator());
    Universe.saveDetails(
        universe.getUniverseUUID(),
        u -> u.setStateTransitionDetails(new StateTransitionDetails(true, primaryLastDelta)));

    rollBackReadReplicaOnlyEdit(failedEdit);
  }

  @Test
  public void testRollbackEditKubernetesUniverseOfReadReplicaOnlyEditWithOlderCheckpoint()
      throws InterruptedException {
    TaskInfo failedEdit = failReadReplicaOnlyEdit();
    Universe universe = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    // A checkpoint without the primary cluster, as an older build wrote it. The rollback must use
    // the pre-edit primary instead of crashing after the freeze.
    StateTransitionDetails details = universe.getStateTransitionDetails();
    UniverseDefinitionTaskParams target = details.getTargetUniverseDetails();
    target.clusters.removeIf(
        c -> c.clusterType == UniverseDefinitionTaskParams.ClusterType.PRIMARY);
    JsonNode olderDelta =
        DeltaEvaluator.buildDeltaJsonTree(
            details.getBeforeUniverseDetails(), target, new NodeDetailsArrayComparator());
    Universe.saveDetails(
        universe.getUniverseUUID(),
        u -> u.setStateTransitionDetails(new StateTransitionDetails(true, olderDelta)));
    assertNull(
        Universe.getOrBadRequest(universe.getUniverseUUID())
            .getStateTransitionDetails()
            .getTargetUniverseDetails()
            .getPrimaryCluster());

    rollBackReadReplicaOnlyEdit(failedEdit);
  }

  @Test
  public void testRollbackEditKubernetesUniverseOfZoneReplaceEdit() throws InterruptedException {
    setupUniverseMultiAZ(/* Create Masters */ true, 3);
    enableManualEditRollback();
    factory.globalRuntimeConf().setValue("yb.checks.leaderless_tablets.enabled", "false");
    Universe universe = defaultUniverse;
    Region region = Region.getByCode(kubernetesProvider, "region-1");
    AvailabilityZone az3 = AvailabilityZone.getByCode(kubernetesProvider, "az-3");
    AvailabilityZone az4 =
        AvailabilityZone.createOrThrow(region, "az-4", "PlacementAZ 4", "subnet-4");
    Set<UUID> zonesBefore =
        universe
            .getUniverseDetails()
            .getPrimaryCluster()
            .placementInfo
            .azStream()
            .map(az -> az.uuid)
            .collect(Collectors.toSet());

    UniverseDefinitionTaskParams taskParams = new UniverseDefinitionTaskParams();
    taskParams.setUniverseUUID(universe.getUniverseUUID());
    taskParams.expectedUniverseVersion = universe.getVersion();
    taskParams.nodeDetailsSet = universe.getUniverseDetails().nodeDetailsSet;
    UniverseDefinitionTaskParams.UserIntent newUserIntent =
        universe.getUniverseDetails().getPrimaryCluster().userIntent.clone();
    // Replace az-3 with az-4: still RF3 with one master and one tserver per zone.
    PlacementInfo pi = universe.getUniverseDetails().getPrimaryCluster().placementInfo;
    pi.cloudList.get(0).regionList.get(0).azList.removeIf(az -> az.uuid.equals(az3.getUuid()));
    PlacementInfoUtil.addPlacementZone(az4.getUuid(), pi, 1, 1, true);

    // Fail the edit when the new zone's pods start, before the MarkRollbackUnsafe checkpoint.
    doThrow(new RuntimeException("helm boom"))
        .when(mockKubernetesManager)
        .helmInstall(any(), any(), any(), any(), any(), any(), any(), isNull(), eq(true));
    TaskInfo failedEdit = submitTask(taskParams, newUserIntent, pi);
    assertEquals(describeFailure(failedEdit), Failure, failedEdit.getTaskState());
    verify(mockKubernetesManager, atLeastOnce())
        .helmInstall(any(), any(), any(), any(), any(), any(), any(), isNull(), eq(true));
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertTrue(universe.getStateTransitionDetails().isRollbackSafe());
    assertTrue(commissioner.canTaskRollbackDetailed(failedEdit));

    // The scale-down waits for one master and one tserver in each pre-edit zone.
    when(mockKubernetesManager.getPodInfos(any(), any(), any())).thenReturn(rollbackPods(1));
    TaskInfo rollbackInfo = submitRollbackEditKubernetesUniverse(failedEdit, universe);
    assertEquals(describeFailure(rollbackInfo), Success, rollbackInfo.getTaskState());

    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertEquals(
        zonesBefore,
        universe
            .getUniverseDetails()
            .getPrimaryCluster()
            .placementInfo
            .azStream()
            .map(az -> az.uuid)
            .collect(Collectors.toSet()));
    assertTrue(universe.getUniverseDetails().updateSucceeded);
    assertNull(universe.getUniverseDetails().placementModificationTaskUuid);
    assertNull(universe.getStateTransitionDetails());
  }

  private static final String PRE_NON_RESTART_VERSION = "2024.1.0.0-b1";

  // A master resource change rolls every master pod, so the KMS check runs before any helm call.
  @Test
  public void testMasterResourceEditFailsKmsCheckBeforeHelm() {
    UniverseDefinitionTaskParams.UserIntent newIntent = resourceEditWithKmsDown(FULL_MOVE_VERSION);
    newIntent.masterK8SNodeResourceSpec.cpuCoreCount += 1;
    TaskInfo taskInfo = submitEdit(newIntent, currentPlacement(), null);
    assertKmsCheckFailed(taskInfo);
    verify(mockKubernetesManager, never())
        .helmUpgrade(any(), any(), any(), any(), any(), any(), any());
  }

  // A null master spec means the default resources, so setting one is a master resource change.
  @Test
  public void testMasterResourceEditFromNullSpecFailsKmsCheck() {
    resourceEditWithKmsDown(FULL_MOVE_VERSION);
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u ->
                u.getUniverseDetails().getPrimaryCluster().userIntent.masterK8SNodeResourceSpec =
                    null);
    UniverseDefinitionTaskParams.UserIntent newIntent = currentIntent();
    newIntent.masterK8SNodeResourceSpec = new K8SNodeResourceSpec();
    newIntent.masterK8SNodeResourceSpec.cpuCoreCount += 1;
    TaskInfo taskInfo = submitEdit(newIntent, currentPlacement(), null);
    assertKmsCheckFailed(taskInfo);
    verify(mockKubernetesManager, never())
        .helmUpgrade(any(), any(), any(), any(), any(), any(), any());
  }

  // A tserver-only resource change leaves the masters running, so it needs no KMS.
  @Test
  public void testTserverResourceEditSkipsKmsCheck() {
    UniverseDefinitionTaskParams.UserIntent newIntent = resourceEditWithKmsDown(FULL_MOVE_VERSION);
    newIntent.tserverK8SNodeResourceSpec.cpuCoreCount += 1;
    TaskInfo taskInfo = submitEdit(newIntent, currentPlacement(), null);
    assertSkippedKmsCheck(taskInfo);
  }

  // On this version a master move rolls every pod, and only the plan knows if masters move.
  @Test
  public void testEditBeforeNonRestartSupportRunsKmsCheck() {
    UniverseDefinitionTaskParams.UserIntent newIntent =
        resourceEditWithKmsDown(PRE_NON_RESTART_VERSION);
    newIntent.tserverK8SNodeResourceSpec.cpuCoreCount += 1;
    TaskInfo taskInfo = submitEdit(newIntent, currentPlacement(), null);
    assertKmsCheckFailed(taskInfo);
    verify(mockKubernetesManager, never())
        .helmUpgrade(any(), any(), any(), any(), any(), any(), any());
  }

  // The operator reruns a failed edit with skipMatchWithUserIntent. With the key cached it skips
  // the check, as an upgrade retry does.
  @Test
  public void testOperatorEditRerunWithCachedKeySkipsKmsCheck() {
    UniverseDefinitionTaskParams.UserIntent newIntent = resourceEditWithKmsDown(FULL_MOVE_VERSION);
    cacheUniverseKey(defaultUniverse.getUniverseUUID());
    newIntent.masterK8SNodeResourceSpec.cpuCoreCount += 1;
    UniverseDefinitionTaskParams taskParams = new UniverseDefinitionTaskParams();
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    taskParams.expectedUniverseVersion = -1;
    taskParams.nodeDetailsSet = defaultUniverse.getUniverseDetails().nodeDetailsSet;
    taskParams.skipMatchWithUserIntent = true;
    TaskInfo taskInfo = submitTask(taskParams, newIntent, currentPlacement());
    assertSkippedKmsCheck(taskInfo);
  }

  // A disk resize pushes no universe key, so it has no KMS check, even on a version where an
  // edit checks.
  @Test
  public void testDiskResizeSkipsKmsCheck() throws InterruptedException {
    UniverseDefinitionTaskParams.UserIntent newIntent =
        resourceEditWithKmsDown(PRE_NON_RESTART_VERSION);
    newIntent.deviceInfo.volumeSize += 10;
    ResizeNodeParams taskParams = new ResizeNodeParams();
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    taskParams.expectedUniverseVersion = -1;
    taskParams.nodeDetailsSet = defaultUniverse.getUniverseDetails().nodeDetailsSet;
    taskParams.nodePrefix = NODE_PREFIX;
    taskParams.upsertPrimaryCluster(newIntent, null, currentPlacement());
    taskParams.getPrimaryCluster().uuid =
        defaultUniverse.getUniverseDetails().getPrimaryCluster().uuid;
    TaskInfo taskInfo =
        waitForTask(commissioner.submit(TaskType.UpdateKubernetesDiskSize, taskParams));
    assertSkippedKmsCheck(taskInfo);
  }

  /** Asserts that the task ran no KMS check and froze the universe, which the prechecks precede. */
  private void assertSkippedKmsCheck(TaskInfo taskInfo) {
    assertNoKmsCheck(taskInfo);
    assertTrue(
        taskInfo.getSubTasks().stream()
            .anyMatch(
                t ->
                    t.getTaskType() == TaskType.FreezeUniverse
                        && t.getTaskState() == TaskInfo.State.Success));
  }

  /** Universe with custom pod resources and the KMS down; returns its intent to edit. */
  private UniverseDefinitionTaskParams.UserIntent resourceEditWithKmsDown(String version) {
    setupMasterMoveUniverse(version);
    factory.globalRuntimeConf().setValue(GlobalConfKeys.usek8sCustomResources.getKey(), "true");
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> {
              UniverseDefinitionTaskParams.UserIntent intent =
                  u.getUniverseDetails().getPrimaryCluster().userIntent;
              intent.masterK8SNodeResourceSpec = new K8SNodeResourceSpec();
              intent.tserverK8SNodeResourceSpec = new K8SNodeResourceSpec();
            });
    setUpUniverseKeyInKms(defaultUniverse.getUniverseUUID(), false /* kmsWorks */);
    return currentIntent();
  }

  @Test
  public void testMasterResourceChangeStepsDownMasterLeaderBeforeEachMaster() {
    setupMasterMoveUniverse(FULL_MOVE_VERSION);
    UniverseDefinitionTaskParams.UserIntent newIntent = currentIntent();
    K8SNodeResourceSpec spec = new K8SNodeResourceSpec();
    spec.cpuCoreCount = newIntent.masterK8SNodeResourceSpec.cpuCoreCount + 1;
    spec.memoryGib = newIntent.masterK8SNodeResourceSpec.memoryGib;
    newIntent.masterK8SNodeResourceSpec = spec;
    List<TaskInfo> plan =
        planEdit(newIntent, defaultUniverse.getUniverseDetails().getPrimaryCluster().placementInfo);

    // A master resource change restarts every pod, rolling the masters through the same roll as
    // an upgrade, so each master pod is preceded by a stepdown of the leader if it is there.
    assertEquals(
        ImmutableSet.of("yb-master-0_az-1", "yb-master-0_az-2", "yb-master-0_az-3"),
        subtasks(plan, TaskType.MasterLeaderStepdown, p -> true).stream()
            .map(t -> t.getTaskParams().path("nodeName").asText())
            .collect(Collectors.toSet()));
  }

  @Test
  public void testMasterResourceChangeSkipsStepdownForOnlyMasterInPreferredZone() {
    setupMasterMoveUniverse(FULL_MOVE_VERSION);
    UniverseDefinitionTaskParams.UserIntent newIntent = currentIntent();
    K8SNodeResourceSpec spec = new K8SNodeResourceSpec();
    spec.cpuCoreCount = newIntent.masterK8SNodeResourceSpec.cpuCoreCount + 1;
    spec.memoryGib = newIntent.masterK8SNodeResourceSpec.memoryGib;
    newIntent.masterK8SNodeResourceSpec = spec;
    PlacementInfo pi = currentPlacement();
    UUID az1 = AvailabilityZone.getByCode(kubernetesProvider, "az-1").getUuid();
    pi.azStream().forEach(az -> az.isAffinitized = az.uuid.equals(az1));
    List<TaskInfo> plan = planEdit(newIntent, pi);

    // The DB moves leadership straight back to the only master in the only preferred zone, so
    // that master's pod restarts without a stepdown; the others still get one.
    assertEquals(
        ImmutableSet.of("yb-master-0_az-2", "yb-master-0_az-3"),
        subtasks(plan, TaskType.MasterLeaderStepdown, p -> true).stream()
            .map(t -> t.getTaskParams().path("nodeName").asText())
            .collect(Collectors.toSet()));
  }

  /** Adds a one-tserver read replica in az-1 to the multi-AZ universe. */
  private void addReadReplicaToMultiAZUniverse() {
    UniverseDefinitionTaskParams.UserIntent rrIntent =
        new UniverseDefinitionTaskParams.UserIntent();
    rrIntent.numNodes = 1;
    rrIntent.replicationFactor = 1;
    ProviderInitializer providerInitializer =
        TestUtils.getProviderInitializerForTests(rrIntent, kubernetesProvider.getUuid());
    providerInitializer.setProviderType(Common.CloudType.kubernetes);
    providerInitializer.setAccessCode("demo-access");
    providerInitializer.setDeviceInfo(ApiUtils.getDummyDeviceInfo(1, 100));
    UniverseDefinitionTaskParams.UserIntent primaryIntent =
        defaultUniverse.getUniverseDetails().getPrimaryCluster().userIntent;
    rrIntent.ybSoftwareVersion = primaryIntent.ybSoftwareVersion;
    rrIntent.tserverK8SNodeResourceSpec = primaryIntent.tserverK8SNodeResourceSpec;
    rrIntent.masterK8SNodeResourceSpec = primaryIntent.masterK8SNodeResourceSpec;
    rrIntent.regionList =
        Collections.singletonList(Region.getByCode(kubernetesProvider, "region-1").getUuid());
    PlacementInfo rrPlacement = new PlacementInfo();
    PlacementInfoUtil.addPlacementZone(
        AvailabilityZone.getByCode(kubernetesProvider, "az-1").getUuid(), rrPlacement, 1, 1, true);
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            ApiUtils.mockUniverseUpdaterWithReadReplica(rrIntent, rrPlacement));
  }

  /**
   * Builds an edit request with the given primary placement. Like the UI, it also carries the
   * unchanged read replica when includeReadReplica is set; API clients may leave it out.
   */
  private UniverseDefinitionTaskParams editParams(PlacementInfo pi, boolean includeReadReplica) {
    UniverseDefinitionTaskParams taskParams = new UniverseDefinitionTaskParams();
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    taskParams.expectedUniverseVersion = defaultUniverse.getVersion();
    taskParams.nodeDetailsSet = defaultUniverse.getUniverseDetails().nodeDetailsSet;
    taskParams.upsertPrimaryCluster(
        defaultUniverse.getUniverseDetails().getPrimaryCluster().userIntent.clone(), null, pi);
    taskParams.nodePrefix = NODE_PREFIX;
    taskParams.getPrimaryCluster().uuid =
        defaultUniverse.getUniverseDetails().getPrimaryCluster().uuid;
    if (includeReadReplica) {
      taskParams.clusters.add(defaultUniverse.getUniverseDetails().getReadOnlyClusters().get(0));
    }
    return taskParams;
  }

  /**
   * Submits the edit, pauses it once all its subtasks are queued, then aborts it. Returns the
   * aborted task, whose subtasks are the queued ones.
   */
  private TaskInfo queueAndAbortEdit(UniverseDefinitionTaskParams taskParams)
      throws InterruptedException {
    setPausePosition(0);
    UUID taskUUID = commissioner.submit(TaskType.EditKubernetesUniverse, taskParams);
    waitForEditPaused(taskUUID);
    TaskInfo taskInfo = TaskInfo.getOrBadRequest(taskUUID);
    int freezePosition =
        taskInfo.getSubTasks().stream()
            .filter(t -> t.getTaskType() == TaskType.FreezeUniverse)
            .map(TaskInfo::getPosition)
            .findFirst()
            .orElseThrow();
    setPausePosition(freezePosition + 1);
    commissioner.resumeTask(taskUUID);
    waitForEditPaused(taskUUID);
    clearAbortOrPausePositions();
    setAbortPosition(freezePosition + 1);
    commissioner.resumeTask(taskUUID);
    taskInfo = waitForTask(taskUUID);
    clearAbortOrPausePositions();
    return taskInfo;
  }

  /** Waits for the edit to pause, and reports the task's own failure if it ended instead. */
  private void waitForEditPaused(UUID taskUUID) throws InterruptedException {
    try {
      waitForTaskPaused(taskUUID);
    } catch (RuntimeException e) {
      clearAbortOrPausePositions();
      throw new AssertionError(describeFailure(waitForTask(taskUUID)), e);
    }
  }

  /** The read replica helm upgrades queued after the primary cluster is saved, as task params. */
  private List<JsonNode> readReplicaHelmUpgrades(TaskInfo taskInfo) {
    List<TaskInfo> subTasks =
        taskInfo.getSubTasks().stream()
            .sorted(Comparator.comparing(TaskInfo::getPosition))
            .collect(Collectors.toList());
    int primaryIntentPosition =
        subTasks.stream()
            .filter(t -> t.getTaskType() == TaskType.UpdateUniverseIntent)
            .map(TaskInfo::getPosition)
            .findFirst()
            .orElseThrow();
    return subTasks.stream()
        .filter(t -> t.getPosition() > primaryIntentPosition)
        .filter(t -> t.getTaskType() == TaskType.KubernetesCommandExecutor)
        .map(TaskInfo::getTaskParams)
        .filter(
            p ->
                HELM_UPGRADE.name().equals(p.path("commandType").asText())
                    && p.path("isReadOnlyCluster").asBoolean())
        .collect(Collectors.toList());
  }

  /** Asserts that the read replica is upgraded with master addresses that include newMasterAz. */
  private void assertReadReplicaGetsNewMasters(TaskInfo taskInfo, String newMasterAz) {
    List<JsonNode> upgrades = readReplicaHelmUpgrades(taskInfo);
    assertFalse("no read replica helm upgrade queued", upgrades.isEmpty());
    for (JsonNode upgrade : upgrades) {
      String masterAddresses = upgrade.path("masterAddresses").asText();
      assertTrue(masterAddresses, masterAddresses.contains(newMasterAz));
    }
  }

  /**
   * Records a failed earlier attempt of the edit that already saved the primary cluster, as the
   * last task of the universe.
   */
  private TaskInfo createFailedEarlierEdit() {
    TaskInfo previousTask = new TaskInfo(TaskType.EditKubernetesUniverse, UUID.randomUUID());
    previousTask.setOwner("test");
    previousTask.setTaskParams(Json.newObject());
    previousTask.setTaskVersion(ITask.DEFAULT_TASK_VERSION);
    previousTask.save();
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> {
              UniverseDefinitionTaskParams details = u.getUniverseDetails();
              details.updatingTask = TaskType.EditKubernetesUniverse;
              details.updatingTaskUUID = previousTask.getUuid();
              details.placementModificationTaskUuid = previousTask.getUuid();
              details.updateInProgress = false;
              details.updateSucceeded = false;
              u.setUniverseDetails(details);
            });
    return previousTask;
  }

  private void verifyRetryAfterPrimarySavedUpdatesReadReplica(boolean includeReadReplica)
      throws InterruptedException {
    setupUniverseMultiAZ(/* Create Masters */ true, 3);
    addReadReplicaToMultiAZUniverse();
    factory.globalRuntimeConf().setValue("yb.checks.leaderless_tablets.enabled", "false");
    Region region = Region.getByCode(kubernetesProvider, "region-1");
    AvailabilityZone az3 = AvailabilityZone.getByCode(kubernetesProvider, "az-3");
    AvailabilityZone az4 =
        AvailabilityZone.createOrThrow(region, "az-4", "PlacementAZ 4", "subnet-4");
    // Replace az-3 with az-4, which moves a master.
    PlacementInfo pi = defaultUniverse.getUniverseDetails().getPrimaryCluster().placementInfo;
    pi.cloudList.get(0).regionList.get(0).azList.removeIf(az -> az.uuid.equals(az3.getUuid()));
    PlacementInfoUtil.addPlacementZone(az4.getUuid(), pi, 1, 1, true);

    TaskInfo firstAttempt = queueAndAbortEdit(editParams(pi, includeReadReplica));
    assertTrue(firstAttempt.getRuntimeInfo().path("masterAddressesChanged").asBoolean());
    assertReadReplicaGetsNewMasters(firstAttempt, "az-4");

    // The first attempt saved the primary cluster before it failed.
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> {
              UniverseDefinitionTaskParams details = u.getUniverseDetails();
              details.getPrimaryCluster().placementInfo = pi;
              u.setUniverseDetails(details);
            });
    // Retry with the stored params, as CustomerTaskManager#retryCustomerTask does.
    UniverseDefinitionTaskParams retryParams =
        Json.fromJson(firstAttempt.getTaskParams(), UniverseDefinitionTaskParams.class);
    retryParams.setPreviousTaskUUID(firstAttempt.getUuid());
    TaskInfo retry = queueAndAbortEdit(retryParams);

    assertReadReplicaGetsNewMasters(retry, "az-4");
  }

  @Test
  public void testRetryAfterPrimarySavedUpdatesReadReplicaMasterAddresses()
      throws InterruptedException {
    verifyRetryAfterPrimarySavedUpdatesReadReplica(true /* includeReadReplica */);
  }

  @Test
  public void testPrimaryOnlyRetryAfterPrimarySavedUpdatesReadReplicaMasterAddresses()
      throws InterruptedException {
    verifyRetryAfterPrimarySavedUpdatesReadReplica(false /* includeReadReplica */);
  }

  @Test
  public void testRetryWithoutMasterAddressChangeLeavesReadReplica() throws InterruptedException {
    setupUniverseMultiAZ(/* Create Masters */ true, 3);
    addReadReplicaToMultiAZUniverse();
    factory.globalRuntimeConf().setValue("yb.checks.leaderless_tablets.enabled", "false");
    TaskInfo earlierEdit = createFailedEarlierEdit();
    UniverseDefinitionTaskParams taskParams =
        editParams(
            defaultUniverse.getUniverseDetails().getPrimaryCluster().placementInfo,
            true /* includeReadReplica */);
    taskParams.setPreviousTaskUUID(earlierEdit.getUuid());

    TaskInfo taskInfo = queueAndAbortEdit(taskParams);

    assertTrue(readReplicaHelmUpgrades(taskInfo).isEmpty());
  }

  // The tests below check the plan an edit builds rather than its execution. Every subtask is saved
  // with its params when the plan is built, so failing the first helm call leaves the whole plan
  // to inspect: what each helm call renders.

  private static final String FULL_MOVE_VERSION = "2026.1.0.0-b1";

  /** RF3 universe with one master and one tserver in each of az-1..az-3. */
  private void setupMasterMoveUniverse(String ybSoftwareVersion) {
    setupUniverseMultiAZ(/* setMasters */ true, 3);
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u ->
                u.getUniverseDetails().getPrimaryCluster().userIntent.ybSoftwareVersion =
                    ybSoftwareVersion);
    factory.globalRuntimeConf().setValue("yb.task.enable_edit_auto_rollback", "false");
    factory.globalRuntimeConf().setValue("yb.checks.leaderless_tablets.enabled", "false");
    factory
        .forUniverse(defaultUniverse)
        .setValue("yb.checks.node_disk_size.target_usage_percentage", "0");
    when(mockKubernetesManager.getStorageClass(any(), any())).thenReturn(mock(StorageClass.class));
    doThrow(new RuntimeException("stop after planning"))
        .when(mockKubernetesManager)
        .helmUpgrade(any(), any(), any(), any(), any(), any(), any(), eq(true));
  }

  private UniverseDefinitionTaskParams.UserIntent currentIntent() {
    return defaultUniverse.getUniverseDetails().getPrimaryCluster().userIntent.clone();
  }

  private PlacementInfo currentPlacement() {
    return defaultUniverse.getUniverseDetails().getPrimaryCluster().placementInfo;
  }

  /** Submits the edit, which fails at its first helm call once its plan is saved. */
  private TaskInfo submitEdit(
      UniverseDefinitionTaskParams.UserIntent userIntent, PlacementInfo pi) {
    return submitEdit(userIntent, pi, null /* previousTaskUUID */);
  }

  private TaskInfo submitEdit(
      UniverseDefinitionTaskParams.UserIntent userIntent,
      PlacementInfo pi,
      @javax.annotation.Nullable UUID previousTaskUUID) {
    UniverseDefinitionTaskParams taskParams = new UniverseDefinitionTaskParams();
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    taskParams.expectedUniverseVersion = -1;
    taskParams.nodeDetailsSet = defaultUniverse.getUniverseDetails().nodeDetailsSet;
    taskParams.setPreviousTaskUUID(previousTaskUUID);
    TaskInfo taskInfo = submitTask(taskParams, userIntent, pi);
    assertEquals(Failure, taskInfo.getTaskState());
    return taskInfo;
  }

  /** Subtasks of the edit in plan order. */
  private static List<TaskInfo> plan(TaskInfo taskInfo) {
    return taskInfo.getSubTasks().stream()
        .sorted(Comparator.comparingInt(TaskInfo::getPosition))
        .collect(Collectors.toList());
  }

  private List<TaskInfo> planEdit(
      UniverseDefinitionTaskParams.UserIntent userIntent, PlacementInfo pi) {
    return plan(submitEdit(userIntent, pi));
  }

  private static List<TaskInfo> subtasks(
      List<TaskInfo> plan, TaskType type, Predicate<JsonNode> paramsFilter) {
    return plan.stream()
        .filter(t -> t.getTaskType() == type && paramsFilter.test(t.getTaskParams()))
        .collect(Collectors.toList());
  }

  @Test
  public void testMasterFullMoveKeepsYbcEnabled() {
    setupMasterMoveUniverse(FULL_MOVE_VERSION);
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> {
              u.getUniverseDetails().setYbcInstalled(true);
              u.getUniverseDetails().getPrimaryCluster().userIntent.setUseYbdbInbuiltYbc(true);
            });
    UniverseDefinitionTaskParams.UserIntent newIntent = currentIntent();
    newIntent.ybSoftwareVersion = FULL_MOVE_VERSION;
    TestUtils.updateDeviceInfo(newIntent, ServerType.MASTER, d -> d.storageClass = "fast");
    PlacementInfo pi = currentPlacement();
    pi.azStream().forEach(az -> az.masterStsIndex = 1);

    List<TaskInfo> helm =
        subtasks(
            planEdit(newIntent, pi),
            TaskType.KubernetesCommandExecutor,
            p ->
                ImmutableSet.of("HELM_INSTALL", "HELM_UPGRADE")
                    .contains(p.path("commandType").asText()));
    assertFalse(helm.isEmpty());
    for (TaskInfo t : helm) {
      assertTrue(t.getTaskParams().path("enableYbc").asBoolean());
    }
  }
}
