// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks;

import static com.yugabyte.yw.commissioner.tasks.subtasks.KubernetesCheckNumPod.CommandType.WAIT_FOR_PODS;
import static com.yugabyte.yw.commissioner.tasks.subtasks.KubernetesCommandExecutor.CommandType.APPLY_SECRET;
import static com.yugabyte.yw.commissioner.tasks.subtasks.KubernetesCommandExecutor.CommandType.CREATE_NAMESPACE;
import static com.yugabyte.yw.commissioner.tasks.subtasks.KubernetesCommandExecutor.CommandType.HELM_INSTALL;
import static com.yugabyte.yw.commissioner.tasks.subtasks.KubernetesCommandExecutor.CommandType.HELM_UPGRADE;
import static com.yugabyte.yw.commissioner.tasks.subtasks.KubernetesCommandExecutor.CommandType.POD_INFO;
import static com.yugabyte.yw.common.ApiUtils.getTestUserIntent;
import static com.yugabyte.yw.common.AssertHelper.assertJsonEqual;
import static com.yugabyte.yw.common.ModelFactory.createUniverse;
import static com.yugabyte.yw.models.TaskInfo.State.Failure;
import static com.yugabyte.yw.models.TaskInfo.State.Success;
import static org.hamcrest.MatcherAssert.assertThat;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyBoolean;
import static org.mockito.ArgumentMatchers.anyInt;
import static org.mockito.ArgumentMatchers.anyLong;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.ArgumentMatchers.isNull;
import static org.mockito.Mockito.atLeastOnce;
import static org.mockito.Mockito.doAnswer;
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
import com.yugabyte.yw.common.ApiUtils;
import com.yugabyte.yw.common.KubernetesUtil;
import com.yugabyte.yw.common.PlacementInfoUtil;
import com.yugabyte.yw.common.RegexMatcher;
import com.yugabyte.yw.common.ShellResponse;
import com.yugabyte.yw.common.TestHelper;
import com.yugabyte.yw.common.TestUtils;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.certmgmt.CertConfigType;
import com.yugabyte.yw.common.certmgmt.CertificateHelper;
import com.yugabyte.yw.common.certmgmt.RpcClientCert.CertAndKey;
import com.yugabyte.yw.common.certmgmt.RpcClientCertTest;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.ClusterType;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.models.AvailabilityZone;
import com.yugabyte.yw.models.CertificateInfo;
import com.yugabyte.yw.models.InstanceType;
import com.yugabyte.yw.models.Region;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.CloudInfoInterface;
import com.yugabyte.yw.models.helpers.CloudSpecificInfo;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.PlacementInfo;
import com.yugabyte.yw.models.helpers.TaskType;
import com.yugabyte.yw.models.helpers.provider.KubernetesInfo;
import io.fabric8.kubernetes.api.model.ContainerStatusBuilder;
import io.fabric8.kubernetes.api.model.Pod;
import io.fabric8.kubernetes.api.model.PodList;
import java.nio.file.Files;
import java.nio.file.Paths;
import java.time.Duration;
import java.util.ArrayList;
import java.util.Comparator;
import java.util.Date;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.UUID;
import java.util.stream.Collectors;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.mockito.ArgumentCaptor;
import org.mockito.junit.MockitoJUnitRunner;
import org.yb.CommonTypes.TableType;
import org.yb.client.ChangeMasterClusterConfigResponse;
import org.yb.client.IsServerReadyResponse;
import org.yb.client.ListTabletServersResponse;
import org.yb.client.YBClientApi;
import org.yb.client.YBTable;
import play.libs.Json;

@RunWith(MockitoJUnitRunner.class)
public class CreateKubernetesUniverseTest extends CommissionerBaseTest {

  // Verified safe to reuse the application across this class' methods (green strict-stubs + green
  // assertions) despite the strict MockitoJUnitRunner. See reuseAppDespiteStrictMockito().
  @Override
  protected boolean reuseAppDespiteStrictMockito() {
    return true;
  }

  private Universe defaultUniverse;
  private Integer universeVersion = 2;

  private static final String NODE_PREFIX = "demo-universe";
  private static final String YB_SOFTWARE_VERSION = "1.0.0";
  private String nodePrefix1, nodePrefix2, nodePrefix3;
  private String ns, ns1, ns2, ns3;
  private Map<String, String> expectedNodeNameToIP;

  private AvailabilityZone az1, az2, az3;
  private Map<String, String> config = new HashMap<>();
  private Map<String, String> config1 = new HashMap<>();
  private Map<String, String> config2 = new HashMap<>();
  private Map<String, String> config3 = new HashMap<>();

  private String universeName = "TestUniverse";

  private YBClientApi mockClient;

  @Before
  public void setUp() {
    when(mockOperatorStatusUpdaterFactory.create()).thenReturn(mockOperatorStatusUpdater);
    factory.globalRuntimeConf().setValue("yb.kubernetes.operator.wait_for_gflag_sync_sec", "0");
  }

  private void setupUniverseMultiAZ(
      boolean setMasters, boolean enabledYEDIS, boolean setNamespace, boolean newNamingStyle) {
    Region r = Region.create(kubernetesProvider, "region-1", "PlacementRegion-1", "default-image");
    az1 = AvailabilityZone.createOrThrow(r, "az-1", "PlacementAZ-1", "subnet-1");
    az2 = AvailabilityZone.createOrThrow(r, "az-2", "PlacementAZ-2", "subnet-2");
    az3 = AvailabilityZone.createOrThrow(r, "az-3", "PlacementAZ-3", "subnet-3");
    InstanceType i =
        InstanceType.upsert(
            kubernetesProvider.getUuid(),
            "c3.xlarge",
            10,
            5.5,
            new InstanceType.InstanceTypeDetails());
    UniverseDefinitionTaskParams.UserIntent userIntent =
        getTestUserIntent(r, kubernetesProvider, i, 3);
    userIntent.replicationFactor = 3;
    userIntent.masterGFlags = new HashMap<>();
    userIntent.tserverGFlags = new HashMap<>();
    userIntent.universeName = "demo-universe";
    userIntent.ybSoftwareVersion = YB_SOFTWARE_VERSION;
    userIntent.enableYEDIS = enabledYEDIS;
    defaultUniverse = createUniverse(defaultCustomer.getId());
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            ApiUtils.mockUniverseUpdater(userIntent, NODE_PREFIX, setMasters /* setMasters */));
    defaultUniverse.updateConfig(
        ImmutableMap.of(Universe.HELM2_LEGACY, Universe.HelmLegacy.V3.toString()));
    defaultUniverse.save();

    nodePrefix1 = String.format("%s-%s", NODE_PREFIX, az1.getCode());
    nodePrefix2 = String.format("%s-%s", NODE_PREFIX, az2.getCode());
    nodePrefix3 = String.format("%s-%s", NODE_PREFIX, az3.getCode());
    ns1 = nodePrefix1;
    ns2 = nodePrefix2;
    ns3 = nodePrefix3;

    if (setNamespace) {
      ns1 = "demo-ns-1";
      ns2 = "demons2";

      config1.put("KUBECONFIG", "test-kc-" + 1);
      config2.put("KUBECONFIG", "test-kc-" + 2);
      config3.put("KUBECONFIG", "test-kc-" + 3);

      config1.put("KUBENAMESPACE", ns1);
      config2.put("KUBENAMESPACE", ns2);

      az1.updateConfig(config1);
      az1.save();
      az2.updateConfig(config2);
      az2.save();
      az3.updateConfig(config3);
      az3.save();

    } else {
      config.put("KUBECONFIG", "test");
      kubernetesProvider.setConfigMap(config);
      kubernetesProvider.save();

      // Copying provider config
      config1.putAll(config);
      config2.putAll(config);
      config3.putAll(config);
    }

    String helmNameSuffix1 = "";
    String helmNameSuffix2 = "";
    String helmNameSuffix3 = "";
    if (newNamingStyle) {
      ns1 = NODE_PREFIX;
      ns2 = NODE_PREFIX;
      ns3 = NODE_PREFIX;

      helmNameSuffix1 = nodePrefix1 + "-yugabyte-";
      helmNameSuffix2 = nodePrefix2 + "-yugabyte-";
      helmNameSuffix3 = nodePrefix3 + "-yugabyte-";
    }

    // <helm suffix>yb-<server>-<id>_<az>
    String nodeNameFormat = "yb-%s-%d_%s";
    // <helm suffix>yb-<server>-<id>.<helm suffix>yb-<server>s.<namespace>.svc.cluster.local
    String privateIPFormat = "%syb-%s-%d.%1$syb-%2$ss.%s.svc.cluster.local";
    expectedNodeNameToIP =
        ImmutableMap.<String, String>builder()
            .put(
                String.format(nodeNameFormat, "master", 0, az1.getCode()),
                String.format(privateIPFormat, helmNameSuffix1, "master", 0, ns1))
            .put(
                String.format(nodeNameFormat, "tserver", 0, az1.getCode()),
                String.format(privateIPFormat, helmNameSuffix1, "tserver", 0, ns1))
            .put(
                String.format(nodeNameFormat, "master", 0, az2.getCode()),
                String.format(privateIPFormat, helmNameSuffix2, "master", 0, ns2))
            .put(
                String.format(nodeNameFormat, "tserver", 0, az2.getCode()),
                String.format(privateIPFormat, helmNameSuffix2, "tserver", 0, ns2))
            .put(
                String.format(nodeNameFormat, "master", 0, az3.getCode()),
                String.format(privateIPFormat, helmNameSuffix3, "master", 0, ns3))
            .put(
                String.format(nodeNameFormat, "tserver", 0, az3.getCode()),
                String.format(privateIPFormat, helmNameSuffix3, "tserver", 0, ns3))
            .build();

    String podInfosMessage =
        "{\"items\": [{\"status\": {\"startTime\": \"1234\", \"phase\": \"Running\","
            + " \"podIP\": \"123.456.78.90\"}, \"spec\": {\"hostname\": \"%1$syb-master-0\"},"
            + " \"metadata\": {\"namespace\": \"%2$s\"}},"
            + "{\"status\": {\"startTime\": \"1234\", \"phase\": \"Running\", "
            + "\"podIP\": \"123.456.78.91\"}, \"spec\": {\"hostname\": \"%1$syb-tserver-0\"},"
            + " \"metadata\": {\"namespace\": \"%2$s\"}}]}";

    List<Pod> pods1 =
        TestUtils.deserialize(String.format(podInfosMessage, helmNameSuffix1, ns1), PodList.class)
            .getItems();
    when(mockKubernetesManager.getPodInfos(
            any(),
            eq(
                (newNamingStyle
                    ? "yb"
                        + universeName.toLowerCase().substring(0, 11)
                        + "-"
                        + az1.getCode()
                        + "-"
                        + Util.base36hash(nodePrefix1)
                    : nodePrefix1)),
            eq(ns1)))
        .thenReturn(pods1);
    List<Pod> pods2 =
        TestUtils.deserialize(String.format(podInfosMessage, helmNameSuffix2, ns2), PodList.class)
            .getItems();
    when(mockKubernetesManager.getPodInfos(
            any(),
            eq(
                (newNamingStyle
                    ? "yb"
                        + universeName.toLowerCase().substring(0, 11)
                        + "-"
                        + az2.getCode()
                        + "-"
                        + Util.base36hash(nodePrefix2)
                    : nodePrefix2)),
            eq(ns2)))
        .thenReturn(pods2);
    List<Pod> pods3 =
        TestUtils.deserialize(String.format(podInfosMessage, helmNameSuffix3, ns3), PodList.class)
            .getItems();
    when(mockKubernetesManager.getPodInfos(
            any(),
            eq(
                (newNamingStyle
                    ? "yb"
                        + universeName.toLowerCase().substring(0, 11)
                        + "-"
                        + az3.getCode()
                        + "-"
                        + Util.base36hash(nodePrefix3)
                    : nodePrefix3)),
            eq(ns3)))
        .thenReturn(pods3);
  }

  private void setupUniverse(boolean setMasters, boolean enabledYEDIS, boolean setNamespace) {
    Region r = Region.create(kubernetesProvider, "region-1", "PlacementRegion-1", "default-image");
    AvailabilityZone az = AvailabilityZone.createOrThrow(r, "az-1", "PlacementAZ-1", "subnet-1");
    InstanceType i =
        InstanceType.upsert(
            kubernetesProvider.getUuid(),
            "c3.xlarge",
            10,
            5.5,
            new InstanceType.InstanceTypeDetails());
    UniverseDefinitionTaskParams.UserIntent userIntent =
        getTestUserIntent(r, kubernetesProvider, i, 3);
    userIntent.replicationFactor = 3;
    userIntent.masterGFlags = new HashMap<>();
    userIntent.tserverGFlags = new HashMap<>();
    userIntent.universeName = "demo-universe";
    userIntent.ybSoftwareVersion = YB_SOFTWARE_VERSION;
    userIntent.enableYEDIS = enabledYEDIS;
    defaultUniverse = createUniverse(defaultCustomer.getId());
    Universe.saveDetails(
        defaultUniverse.getUniverseUUID(),
        ApiUtils.mockUniverseUpdater(userIntent, NODE_PREFIX, setMasters /* setMasters */));
    defaultUniverse = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    defaultUniverse.updateConfig(
        ImmutableMap.of(Universe.HELM2_LEGACY, Universe.HelmLegacy.V3.toString()));
    defaultUniverse.save();

    ns = NODE_PREFIX;
    if (setNamespace) {
      ns = "demo-ns";
      config.put("KUBECONFIG", "test-kc");
      config.put("KUBENAMESPACE", ns);
      az.updateConfig(config);
      az.save();
    } else {
      config.put("KUBECONFIG", "test");
      kubernetesProvider.setConfigMap(config);
      kubernetesProvider.save();
    }

    String podsString =
        "{\"items\": [{\"status\": {\"startTime\": \"1234\", \"phase\": \"Running\", "
            + "\"podIP\": \"1.2.3.1\"}, \"spec\": {\"hostname\": \"yb-master-0\"},"
            + " \"metadata\": {\"namespace\": \""
            + ns
            + "\"}},"
            + "{\"status\": {\"startTime\": \"1234\", \"phase\": \"Running\", "
            + "\"podIP\": \"1.2.3.2\"}, \"spec\": {\"hostname\": \"yb-tserver-0\"},"
            + " \"metadata\": {\"namespace\": \""
            + ns
            + "\"}},"
            + "{\"status\": {\"startTime\": \"1234\", \"phase\": \"Running\", "
            + "\"podIP\": \"1.2.3.3\"}, \"spec\": {\"hostname\": \"yb-master-1\"},"
            + " \"metadata\": {\"namespace\": \""
            + ns
            + "\"}},"
            + "{\"status\": {\"startTime\": \"1234\", \"phase\": \"Running\", "
            + "\"podIP\": \"1.2.3.4\"}, \"spec\": {\"hostname\": \"yb-tserver-1\"},"
            + " \"metadata\": {\"namespace\": \""
            + ns
            + "\"}},"
            + "{\"status\": {\"startTime\": \"1234\", \"phase\": \"Running\", "
            + "\"podIP\": \"1.2.3.5\"}, \"spec\": {\"hostname\": \"yb-master-2\"},"
            + " \"metadata\": {\"namespace\": \""
            + ns
            + "\"}},"
            + "{\"status\": {\"startTime\": \"1234\", \"phase\": \"Running\", "
            + "\"podIP\": \"1.2.3.6\"}, \"spec\": {\"hostname\": \"yb-tserver-2\"},"
            + " \"metadata\": {\"namespace\": \""
            + ns
            + "\"}}]}";
    List<Pod> pods = TestUtils.deserialize(podsString, PodList.class).getItems();
    when(mockKubernetesManager.getPodInfos(any(), any(), any())).thenReturn(pods);
  }

  private void setupCommon() {
    // Table RPCs.
    mockClient = mock(YBClientApi.class);
    // WaitForTServerHeartBeats mock.
    ListTabletServersResponse mockResponse = mock(ListTabletServersResponse.class);
    when(mockResponse.getTabletServersCount()).thenReturn(3);
    when(mockClient.waitForServer(any(), anyLong())).thenReturn(true);
    when(mockYBClient.getUniverseClient(any())).thenReturn(mockClient);
    when(mockYBClient.getClient(any(), any())).thenReturn(mockClient);
    YBTable mockTable = mock(YBTable.class);
    when(mockTable.getName()).thenReturn("redis");
    when(mockTable.getTableType()).thenReturn(TableType.REDIS_TABLE_TYPE);
    ChangeMasterClusterConfigResponse ccr = new ChangeMasterClusterConfigResponse(1111, "", null);
    try {
      when(mockClient.changeMasterClusterConfig(any())).thenReturn(ccr);
      when(mockClient.listTabletServers()).thenReturn(mockResponse);
      when(mockClient.createRedisTable(any(), anyBoolean())).thenReturn(mockTable);
      IsServerReadyResponse mockServerReadyResponse = mock(IsServerReadyResponse.class);
      when(mockServerReadyResponse.getNumNotRunningTablets()).thenReturn(0);
      when(mockClient.isServerReady(any(HostAndPort.class), anyBoolean()))
          .thenReturn(mockServerReadyResponse);
    } catch (Exception e) {
    }
    when(mockNodeUniverseManager.runYsqlCommand(any(), any(), any(), any(), anyBoolean()))
        .thenReturn(
            ShellResponse.create(ShellResponse.ERROR_CODE_SUCCESS, "Command output: CREATE TABLE"));
    doAnswer(
            inv -> {
              ObjectNode res = Json.mapper().createObjectNode();
              res.put("response", "success");
              return res;
            })
        .when(mockYsqlQueryExecutor)
        .executeQueryInNodeShell(any(), any(), any(), anyBoolean(), anyBoolean());
    // WaitForServer mock.
    mockWaits(mockClient);
  }

  private static final List<TaskType> KUBERNETES_CREATE_UNIVERSE_TASKS =
      ImmutableList.of(
          TaskType.FreezeUniverse,
          TaskType.KubernetesCommandExecutor,
          TaskType.KubernetesCommandExecutor,
          TaskType.KubernetesCommandExecutor,
          TaskType.KubernetesCheckNumPod,
          TaskType.KubernetesCommandExecutor,
          TaskType.InstallingThirdPartySoftware,
          TaskType.WaitForServer,
          TaskType.UpdateUniverseFields,
          TaskType.WaitForMasterLeader,
          TaskType.KubernetesCommandExecutor,
          TaskType.WaitForDuration,
          TaskType.UpdatePlacementInfo,
          TaskType.WaitForServerReady,
          TaskType.WaitForServer,
          TaskType.WaitForTServerHeartBeats,
          TaskType.SwamperTargetsFileUpdate,
          TaskType.CreateTable,
          TaskType.CreateTable,
          TaskType.UpdateConsistencyCheck,
          TaskType.PodDisruptionBudgetPolicy,
          TaskType.UniverseUpdateSucceeded,
          // CreateAlertDefinitions now runs AFTER UniverseUpdateSucceeded so alert definitions
          // are only produced for universes whose initial creation actually succeeded (the
          // preceding subtask flips creationSucceeded=true which the alert service gates on).
          TaskType.CreateAlertDefinitions);

  private static final ImmutableMap<String, String> EXPECTED_RESULT_FOR_CREATE_TABLE_TASK =
      ImmutableMap.of("tableType", "REDIS_TABLE_TYPE", "tableName", "redis");

  // Cannot use defaultUniverse.universeUUID in a class field.
  private List<JsonNode> getExpectedCreateUniverseTaskResults() {
    return ImmutableList.of(
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of("commandType", CREATE_NAMESPACE.name())),
        Json.toJson(ImmutableMap.of("commandType", APPLY_SECRET.name())),
        Json.toJson(ImmutableMap.of("commandType", HELM_INSTALL.name())),
        Json.toJson(ImmutableMap.of("commandType", WAIT_FOR_PODS.name())),
        Json.toJson(ImmutableMap.of("commandType", POD_INFO.name())),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of("commandType", HELM_UPGRADE.name())),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of("removeFile", false)),
        Json.toJson(EXPECTED_RESULT_FOR_CREATE_TABLE_TASK),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()));
  }

  private List<Integer> getTaskPositionsToSkip(boolean skipNamespace, boolean skipPDBTask) {
    // 4 is WAIT_FOR_PODS of type KubernetesCheckNumPod task.
    // 1 is CREATE_NAMESPACE of type KubernetesCommandExecutor
    // 0 is FreezeUniverse
    // 18 is PodDisruptionBudgetPolicy
    List<Integer> taskPositionsToSkip = new ArrayList<>();
    taskPositionsToSkip.add(4);
    if (skipNamespace) {
      taskPositionsToSkip.add(1);
    }
    if (skipPDBTask) {
      taskPositionsToSkip.add(
          KUBERNETES_CREATE_UNIVERSE_TASKS.indexOf(TaskType.PodDisruptionBudgetPolicy));
    }
    return taskPositionsToSkip;
  }

  private List<Integer> getTaskCountPerPosition(int namespaceTasks, int parallelTasks) {
    return ImmutableList.of(
        1,
        namespaceTasks,
        parallelTasks,
        parallelTasks,
        0,
        1,
        1,
        3,
        1,
        1,
        parallelTasks,
        1,
        1,
        3,
        3,
        1,
        1,
        1,
        1,
        1,
        1,
        1,
        1);
  }

  private void assertTaskSequence(
      Map<Integer, List<TaskInfo>> subTasksByPosition,
      List<TaskType> expectedTasks,
      List<JsonNode> expectedTasksResult,
      List<Integer> taskPositionsToSkip,
      List<Integer> taskCountPerPosition) {
    int position = 0;
    for (int i = 0; i < expectedTasks.size(); i++) {
      if (taskPositionsToSkip.contains(i)) {
        // Skip subtask from the expected ones as they are not run for some cases.
        continue;
      }
      TaskType taskType = expectedTasks.get(i);
      JsonNode expectedResults = expectedTasksResult.get(i);
      int expectedSize = taskCountPerPosition.get(i);
      List<TaskInfo> tasks = subTasksByPosition.get(position);
      List<JsonNode> taskDetails =
          tasks.stream().map(TaskInfo::getTaskParams).collect(Collectors.toList());
      assertEquals(expectedSize, tasks.size());
      assertEquals(taskType, tasks.get(0).getTaskType());
      assertJsonEqual(expectedResults, taskDetails.get(0));
      position++;
    }
  }

  private TaskInfo submitTask(UniverseDefinitionTaskParams taskParams) {
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    taskParams.nodePrefix = "demo-universe";
    taskParams.expectedUniverseVersion = universeVersion;
    taskParams.clusters = defaultUniverse.getUniverseDetails().clusters;
    taskParams.nodeDetailsSet = defaultUniverse.getUniverseDetails().nodeDetailsSet;
    try {
      UUID taskUUID = commissioner.submit(TaskType.CreateKubernetesUniverse, taskParams);
      return waitForTask(taskUUID);
    } catch (InterruptedException e) {
      assertNull(e.getMessage());
    }
    return null;
  }

  @Test
  public void testCreateKubernetesUniverseSuccessMultiAZ() {
    testCreateKubernetesUniverseSuccessMultiAZBase(false, false);
  }

  @Test
  public void testCreateKubernetesUniverseSuccessMultiAZWithNamespace() {
    testCreateKubernetesUniverseSuccessMultiAZBase(true, false);
  }

  @Test
  public void testCreateKubernetesUniverseSuccessMultiAZNewNaming() {
    testCreateKubernetesUniverseSuccessMultiAZBase(false, true);
  }

  private void testCreateKubernetesUniverseSuccessMultiAZBase(
      boolean setNamespace, boolean newNamingStyle) {
    setupUniverseMultiAZ(
        /* Create Masters */ false, /* YEDIS/REDIS enabled */ true, setNamespace, newNamingStyle);
    setupCommon();

    ArgumentCaptor<String> expectedOverrideFile = ArgumentCaptor.forClass(String.class);
    UniverseDefinitionTaskParams taskParams = new UniverseDefinitionTaskParams();
    if (newNamingStyle) {
      taskParams.useNewHelmNamingStyle = true;
    }
    TaskInfo taskInfo = submitTask(taskParams);
    if (newNamingStyle) {
      verify(mockKubernetesManager, times(3)).createNamespace(eq(config1), eq(ns1), any());
    } else if (setNamespace) {
      verify(mockKubernetesManager, times(0)).createNamespace(eq(config1), eq(ns1), any());
      verify(mockKubernetesManager, times(0)).createNamespace(eq(config2), eq(ns2), any());
      verify(mockKubernetesManager, times(1)).createNamespace(eq(config3), eq(ns3), any());
    } else {
      verify(mockKubernetesManager, times(1)).createNamespace(eq(config1), eq(ns1), any());
      verify(mockKubernetesManager, times(1)).createNamespace(eq(config2), eq(ns2), any());
      verify(mockKubernetesManager, times(1)).createNamespace(eq(config3), eq(ns3), any());
    }

    verify(mockKubernetesManager, times(1))
        .helmInstall(
            eq(defaultUniverse.getUniverseUUID()),
            eq(YB_SOFTWARE_VERSION),
            eq(config1),
            eq(kubernetesProvider.getUuid()),
            eq(
                (newNamingStyle
                    ? "yb"
                        + universeName.toLowerCase().substring(0, 11)
                        + "-"
                        + az1.getCode()
                        + "-"
                        + Util.base36hash(nodePrefix1)
                    : nodePrefix1)),
            eq(newNamingStyle ? NODE_PREFIX : ns1),
            expectedOverrideFile.capture(),
            isNull(),
            eq(true));
    verify(mockKubernetesManager, times(1))
        .helmInstall(
            eq(defaultUniverse.getUniverseUUID()),
            eq(YB_SOFTWARE_VERSION),
            eq(config2),
            eq(kubernetesProvider.getUuid()),
            eq(
                (newNamingStyle
                    ? "yb"
                        + universeName.toLowerCase().substring(0, 11)
                        + "-"
                        + az2.getCode()
                        + "-"
                        + Util.base36hash(nodePrefix2)
                    : nodePrefix2)),
            eq(newNamingStyle ? NODE_PREFIX : ns2),
            expectedOverrideFile.capture(),
            isNull(),
            eq(true));
    verify(mockKubernetesManager, times(1))
        .helmInstall(
            eq(defaultUniverse.getUniverseUUID()),
            eq(YB_SOFTWARE_VERSION),
            eq(config3),
            eq(kubernetesProvider.getUuid()),
            eq(
                (newNamingStyle
                    ? "yb"
                        + universeName.toLowerCase().substring(0, 11)
                        + "-"
                        + az3.getCode()
                        + "-"
                        + Util.base36hash(nodePrefix3)
                    : nodePrefix3)),
            eq(newNamingStyle ? NODE_PREFIX : ns3),
            expectedOverrideFile.capture(),
            isNull(),
            eq(true));

    String overrideFileRegex = "(.*)" + defaultUniverse.getUniverseUUID() + "(.*).yml";
    assertThat(expectedOverrideFile.getValue(), RegexMatcher.matchesRegex(overrideFileRegex));

    verify(mockKubernetesManager, times(1))
        .getPodInfos(
            config1,
            newNamingStyle
                ? "yb"
                    + universeName.toLowerCase().substring(0, 11)
                    + "-"
                    + az1.getCode()
                    + "-"
                    + Util.base36hash(nodePrefix1)
                : nodePrefix1,
            newNamingStyle ? NODE_PREFIX : ns1);
    verify(mockKubernetesManager, times(1))
        .getPodInfos(
            config2,
            newNamingStyle
                ? "yb"
                    + universeName.toLowerCase().substring(0, 11)
                    + "-"
                    + az2.getCode()
                    + "-"
                    + Util.base36hash(nodePrefix2)
                : nodePrefix2,
            newNamingStyle ? NODE_PREFIX : ns2);
    verify(mockKubernetesManager, times(1))
        .getPodInfos(
            config3,
            newNamingStyle
                ? "yb"
                    + universeName.toLowerCase().substring(0, 11)
                    + "-"
                    + az3.getCode()
                    + "-"
                    + Util.base36hash(nodePrefix3)
                : nodePrefix3,
            newNamingStyle ? NODE_PREFIX : ns3);
    verify(mockSwamperHelper, times(1)).writeUniverseTargetJson(defaultUniverse.getUniverseUUID());

    if (newNamingStyle) {
      verify(mockKubernetesManager, times(1)).createPodDisruptionBudget(defaultUniverse);
    }

    Universe u = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    Map<String, String> nodeNameToIP =
        u.getUniverseDetails().nodeDetailsSet.stream()
            .collect(Collectors.toMap(n -> n.nodeName, n -> n.cloudInfo.private_ip));
    assertEquals(expectedNodeNameToIP, nodeNameToIP);
    assertEquals(newNamingStyle, u.getUniverseDetails().useNewHelmNamingStyle);

    List<TaskInfo> subTasks = taskInfo.getSubTasks();
    Map<Integer, List<TaskInfo>> subTasksByPosition =
        subTasks.stream().collect(Collectors.groupingBy(TaskInfo::getPosition));
    int numNamespaces = setNamespace ? 1 : 3;
    assertTaskSequence(
        subTasksByPosition,
        KUBERNETES_CREATE_UNIVERSE_TASKS,
        getExpectedCreateUniverseTaskResults(),
        getTaskPositionsToSkip(false /* skip namespace task */, !newNamingStyle),
        getTaskCountPerPosition(numNamespaces, 3));
    assertEquals(Success, taskInfo.getTaskState());
  }

  @Test
  public void testCreateKubernetesUniverseSuccessSingleAZ() {
    testCreateKubernetesUniverseSuccessSingleAZBase(false);
  }

  @Test
  public void testCreateKubernetesUniverseSuccessSingleAZWithNamespace() {
    testCreateKubernetesUniverseSuccessSingleAZBase(true);
  }

  private void testCreateKubernetesUniverseSuccessSingleAZBase(boolean setNamespace) {
    setupUniverse(/* Create Masters */ false, /* YEDIS/REDIS enabled */ true, setNamespace);
    setupCommon();
    ArgumentCaptor<String> expectedOverrideFile = ArgumentCaptor.forClass(String.class);
    UniverseDefinitionTaskParams taskParams = new UniverseDefinitionTaskParams();
    TaskInfo taskInfo = submitTask(taskParams);

    if (setNamespace) {
      verify(mockKubernetesManager, times(0)).createNamespace(eq(config), eq(ns), any());
    } else {
      verify(mockKubernetesManager, times(1)).createNamespace(eq(config), eq(ns), any());
    }

    verify(mockKubernetesManager, times(1))
        .helmInstall(
            eq(defaultUniverse.getUniverseUUID()),
            eq(YB_SOFTWARE_VERSION),
            eq(config),
            eq(kubernetesProvider.getUuid()),
            eq(NODE_PREFIX),
            eq(ns),
            expectedOverrideFile.capture(),
            isNull(),
            eq(true));

    String overrideFileRegex = "(.*)" + defaultUniverse.getUniverseUUID() + "(.*).yml";
    assertThat(expectedOverrideFile.getValue(), RegexMatcher.matchesRegex(overrideFileRegex));

    verify(mockKubernetesManager, times(1)).getPodInfos(config, NODE_PREFIX, ns);
    verify(mockSwamperHelper, times(1)).writeUniverseTargetJson(defaultUniverse.getUniverseUUID());

    List<TaskInfo> subTasks = taskInfo.getSubTasks();
    Map<Integer, List<TaskInfo>> subTasksByPosition =
        subTasks.stream().collect(Collectors.groupingBy(TaskInfo::getPosition));
    int numNamespaces = setNamespace ? 0 : 1;
    assertTaskSequence(
        subTasksByPosition,
        KUBERNETES_CREATE_UNIVERSE_TASKS,
        getExpectedCreateUniverseTaskResults(),
        getTaskPositionsToSkip(setNamespace /* skip namespace task */, true /* skipPDBTask */),
        getTaskCountPerPosition(numNamespaces, 1));
    assertEquals(Success, taskInfo.getTaskState());
  }

  @Test
  public void testCreateKubernetesUniverseLabelsNamespaceAndPullSecret() {
    setupUniverse(/* Create Masters */ false, /* YEDIS/REDIS enabled */ true, false);
    setupCommon();
    config.put("KUBECONFIG_IMAGE_PULL_SECRET_NAME", "registry");
    config.put("KUBECONFIG_PULL_SECRET", "/path/to/pull-secret.yml");
    kubernetesProvider.setConfigMap(config);
    kubernetesProvider.save();
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> {
              UniverseDefinitionTaskParams details = u.getUniverseDetails();
              details.getPrimaryCluster().userIntent.universeOverrides =
                  "commonLabels:\n  team: db\n";
              u.setUniverseDetails(details);
            },
            false);

    TaskInfo taskInfo = submitTask(new UniverseDefinitionTaskParams());

    assertEquals(Success, taskInfo.getTaskState());
    Map<String, String> labels = ImmutableMap.of("team", "db");
    verify(mockKubernetesManager, times(1)).createNamespace(any(), eq(ns), eq(labels));
    verify(mockKubernetesManager, times(1))
        .applySecret(any(), eq(ns), eq("/path/to/pull-secret.yml"), eq(labels));
  }

  @Test
  public void testCreateKubernetesUniverseTserverReadinessProbeWaitsAfterPlacement()
      throws Exception {
    setupUniverse(/* Create Masters */ false, /* YEDIS/REDIS enabled */ true, false);
    setupCommon();
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> {
              UniverseDefinitionTaskParams details = u.getUniverseDetails();
              details.getPrimaryCluster().userIntent.universeOverrides =
                  "tserver:\n  readinessProbe:\n    enabled: true\n";
              u.setUniverseDetails(details);
            },
            false);
    when(mockKubernetesManager.helmShowValues(any(), any()))
        .thenReturn("tserver:\n  readinessProbe:\n    enabled: false\n");
    mockReleasesComeUp();

    TaskInfo taskInfo = submitTask(new UniverseDefinitionTaskParams());

    assertEquals(taskInfo.getErrorMessage(), Success, taskInfo.getTaskState());
    verify(mockKubernetesManager, times(0))
        .helmInstall(any(), any(), any(), any(), any(), any(), any(), isNull(), eq(true));
    verify(mockKubernetesManager, times(1))
        .helmInstall(
            eq(defaultUniverse.getUniverseUUID()),
            eq(YB_SOFTWARE_VERSION),
            eq(config),
            eq(kubernetesProvider.getUuid()),
            eq(NODE_PREFIX),
            eq(ns),
            any(),
            isNull(),
            eq(false));
    List<TaskType> taskTypes =
        taskInfo.getSubTasks().stream()
            .collect(Collectors.groupingBy(TaskInfo::getPosition))
            .entrySet()
            .stream()
            .sorted(Map.Entry.comparingByKey())
            .map(e -> e.getValue().get(0).getTaskType())
            .collect(Collectors.toList());
    // The running-pods wait comes before the placement write, the ready-release wait after it.
    int placement = taskTypes.indexOf(TaskType.UpdatePlacementInfo);
    assertTrue(taskTypes.indexOf(TaskType.KubernetesCheckNumPod) < placement);
    assertTrue(taskTypes.lastIndexOf(TaskType.KubernetesCheckNumPod) > placement);
    verify(mockKubernetesManager, times(1)).getServices(any(), eq(NODE_PREFIX), eq(ns));
  }

  // The install skips helm's wait, so the task itself waits for the pods' containers to run and
  // then for the StatefulSets to be ready: make both true at once.
  private void mockReleasesComeUp() {
    when(mockKubernetesManager.getTimeoutSecs(any())).thenReturn(0L);
    when(mockKubernetesManager.checkStatefulSetStatus(any(), any(), any(), anyInt()))
        .thenReturn(true);
    mockKubernetesManager.getPodInfos(config, NODE_PREFIX, ns).forEach(this::markRunning);
  }

  private void markRunning(Pod pod) {
    pod.getStatus()
        .setContainerStatuses(
            List.of(
                new ContainerStatusBuilder()
                    .withName("yb-tserver")
                    .withNewState()
                    .withNewRunning()
                    .endRunning()
                    .endState()
                    .build()));
  }

  private List<TaskType> taskTypesInOrder(TaskInfo taskInfo) {
    return taskInfo.getSubTasks().stream()
        .collect(Collectors.groupingBy(TaskInfo::getPosition))
        .entrySet()
        .stream()
        .sorted(Map.Entry.comparingByKey())
        .map(e -> e.getValue().get(0).getTaskType())
        .collect(Collectors.toList());
  }

  // A chart create can't read counts as having the probe: the create still finishes, with the
  // install skipping helm's wait and both of the task's own waits planned around the placement.
  @Test
  public void testCreateKubernetesUniverseUnreadableChartCountsAsProbe() {
    setupUniverse(/* Create Masters */ false, /* YEDIS/REDIS enabled */ true, false);
    setupCommon();
    // Planning's read fails; the helm install subtask's own read of the chart then works.
    when(mockKubernetesManager.helmShowValues(any(), any()))
        .thenThrow(new RuntimeException("helm show values failed"))
        .thenReturn("tserver:\n  readinessProbe:\n    enabled: false\n");
    mockReleasesComeUp();

    TaskInfo taskInfo = submitTask(new UniverseDefinitionTaskParams());

    assertEquals(taskInfo.getErrorMessage(), Success, taskInfo.getTaskState());
    verify(mockKubernetesManager, times(1))
        .helmInstall(
            any(), any(), any(), any(), eq(NODE_PREFIX), any(), any(), isNull(), eq(false));
    List<TaskType> taskTypes = taskTypesInOrder(taskInfo);
    int placement = taskTypes.indexOf(TaskType.UpdatePlacementInfo);
    assertTrue(taskTypes.indexOf(TaskType.KubernetesCheckNumPod) < placement);
    assertTrue(taskTypes.lastIndexOf(TaskType.KubernetesCheckNumPod) > placement);
  }

  // A read replica created with the universe gets the same treatment: its own install without
  // helm's wait, its own running-pods wait, and a ready-release wait on its own release, which has
  // a tserver StatefulSet and no master one.
  @Test
  public void testCreateKubernetesUniverseReadReplicaWithReadinessProbe() {
    setupUniverse(/* Create Masters */ false, /* YEDIS/REDIS enabled */ true, false);
    setupCommon();
    // The master hears from the 3 primary tservers and the read replica's one.
    ListTabletServersResponse fourTservers = mock(ListTabletServersResponse.class);
    when(fourTservers.getTabletServersCount()).thenReturn(4);
    try {
      when(mockClient.listTabletServers()).thenReturn(fourTservers);
    } catch (Exception e) {
      throw new RuntimeException(e);
    }
    Cluster primary = defaultUniverse.getUniverseDetails().getPrimaryCluster();
    UserIntent rrIntent = primary.userIntent.clone();
    rrIntent.numNodes = 1;
    rrIntent.replicationFactor = 1;
    PlacementInfo rrPlacement = new PlacementInfo();
    PlacementInfoUtil.addPlacementZone(
        primary.placementInfo.cloudList.get(0).regionList.get(0).azList.get(0).uuid,
        rrPlacement,
        1,
        1,
        false);
    Cluster readReplica = new Cluster(ClusterType.ASYNC, rrIntent);
    readReplica.placementInfo = rrPlacement;
    // POD_INFO builds the read replica's nodes from one it already has, as in
    // KubernetesUpgradeTaskTest.addReadReplicaCluster.
    AvailabilityZone zone =
        AvailabilityZone.getOrBadRequest(
            primary.placementInfo.cloudList.get(0).regionList.get(0).azList.get(0).uuid);
    NodeDetails rrNode =
        KubernetesUtil.getKubernetesNodeName(
            0, zone.getCode(), ServerType.TSERVER, false, true /* isReadCluster */, 0);
    rrNode.nodeUuid = UUID.randomUUID();
    rrNode.placementUuid = readReplica.uuid;
    rrNode.azUuid = zone.getUuid();
    rrNode.cloudInfo = new CloudSpecificInfo();
    rrNode.cloudInfo.cloud = zone.getProviderCloudCode().name();
    rrNode.cloudInfo.region = zone.getRegion().getCode();
    rrNode.cloudInfo.az = zone.getCode();
    rrNode.cloudInfo.private_ip = rrNode.nodeName + ".svc.cluster.local";
    rrNode.isTserver = true;
    rrNode.isMaster = false;
    rrNode.isYsqlServer = true;
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> {
              UniverseDefinitionTaskParams details = u.getUniverseDetails();
              details.getPrimaryCluster().userIntent.universeOverrides =
                  "tserver:\n  readinessProbe:\n    enabled: true\n";
              details.clusters.add(readReplica);
              details.nodeDetailsSet.add(rrNode);
              u.setUniverseDetails(details);
            },
            false);
    when(mockKubernetesManager.helmShowValues(any(), any()))
        .thenReturn("tserver:\n  readinessProbe:\n    enabled: false\n");
    mockReleasesComeUp();
    String rrRelease =
        KubernetesUtil.getHelmReleaseName(
            "demo-universe", "demo-universe", null, true /* isReadOnlyCluster */, false);
    List<Pod> primaryPods = mockKubernetesManager.getPodInfos(config, NODE_PREFIX, ns);
    Pod rrPod =
        TestUtils.deserialize(
            "{\"status\": {\"startTime\": \"1234\", \"phase\": \"Running\", \"podIP\":"
                + " \"1.2.3.7\"}, \"spec\": {\"hostname\": \"yb-tserver-0\"}, \"metadata\":"
                + " {\"namespace\": \""
                + rrRelease
                + "\"}}",
            Pod.class);
    markRunning(rrPod);
    when(mockKubernetesManager.getPodInfos(any(), any(), any()))
        .thenAnswer(inv -> rrRelease.equals(inv.getArgument(1)) ? List.of(rrPod) : primaryPods);

    TaskInfo taskInfo = submitTask(new UniverseDefinitionTaskParams());

    assertEquals(taskInfo.getErrorMessage(), Success, taskInfo.getTaskState());
    verify(mockKubernetesManager, times(1))
        .helmInstall(any(), any(), any(), any(), eq(rrRelease), any(), any(), isNull(), eq(false));
    verify(mockKubernetesManager, atLeastOnce())
        .checkStatefulSetStatus(any(), any(), eq("app=yb-tserver,release=" + rrRelease), eq(1));
    verify(mockKubernetesManager, never())
        .checkStatefulSetStatus(any(), any(), eq("app=yb-master,release=" + rrRelease), anyInt());
  }

  // A three-AZ universe with the new naming style and the AZs' overrides giving them different
  // commonLabels.
  private void setupUniverseMultiAZWithLabels() {
    setupUniverseMultiAZ(
        false /* setMasters */,
        true /* enabledYEDIS */,
        false /* setNamespace */,
        true /* newNamingStyle */);
    setupCommon();
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> {
              UniverseDefinitionTaskParams details = u.getUniverseDetails();
              UniverseDefinitionTaskParams.UserIntent intent =
                  details.getPrimaryCluster().userIntent;
              intent.universeOverrides = "commonLabels:\n  team: db\n";
              intent.azOverrides =
                  ImmutableMap.of(
                      "PlacementAZ-1", "commonLabels:\n  tier: one\n",
                      "PlacementAZ-2", "commonLabels:\n  tier: two\n  rack: r2\n",
                      "PlacementAZ-3", "commonLabels:\n  rack: r3\n");
              u.setUniverseDetails(details);
            },
            false);
  }

  private TaskInfo submitTaskWithNewNamingStyle() {
    UniverseDefinitionTaskParams taskParams = new UniverseDefinitionTaskParams();
    taskParams.useNewHelmNamingStyle = true;
    return submitTask(taskParams);
  }

  @Test
  public void testCreateKubernetesUniverseLabelsSharedNamespaceTheSameForEachAZ() {
    setupUniverseMultiAZWithLabels();

    TaskInfo taskInfo = submitTaskWithNewNamingStyle();

    assertEquals(Success, taskInfo.getTaskState());
    // The AZs share the namespace, and each AZ's subtask gives it the labels of all of them, the
    // first AZ by code winning a conflict.
    verify(mockKubernetesManager, times(3))
        .createNamespace(
            any(), eq(ns1), eq(ImmutableMap.of("team", "db", "tier", "one", "rack", "r2")));
  }

  @Test
  public void testCreateKubernetesUniverseLabelsNamespaceOfEachKubernetesCluster() {
    setupUniverseMultiAZWithLabels();
    // AZ 1 is in one Kubernetes cluster, and AZs 2 and 3 in another. Each cluster has its own
    // namespace of the same name. A legacy provider's kubeconfig would override the zones'.
    KubernetesInfo providerInfo = CloudInfoInterface.get(kubernetesProvider);
    providerInfo.setKubeConfig(null);
    kubernetesProvider.save();
    az1.updateConfig(ImmutableMap.of("KUBECONFIG", createKubeConfig("cluster-1")));
    az1.save();
    String kubeConfig2 = createKubeConfig("cluster-2");
    az2.updateConfig(ImmutableMap.of("KUBECONFIG", kubeConfig2));
    az2.save();
    az3.updateConfig(ImmutableMap.of("KUBECONFIG", kubeConfig2));
    az3.save();

    TaskInfo taskInfo = submitTaskWithNewNamingStyle();

    assertEquals(Success, taskInfo.getTaskState());
    verify(mockKubernetesManager, times(1))
        .createNamespace(any(), eq(ns1), eq(ImmutableMap.of("team", "db", "tier", "one")));
    verify(mockKubernetesManager, times(2))
        .createNamespace(
            any(), eq(ns1), eq(ImmutableMap.of("team", "db", "tier", "two", "rack", "r2")));
  }

  // A kubeconfig whose current context is in the given cluster.
  private static String createKubeConfig(String clusterName) {
    return TestHelper.createTempFile(
        String.join(
            "\n",
            "apiVersion: v1",
            "kind: Config",
            "current-context: ctx",
            "contexts:",
            "- name: ctx",
            "  context:",
            "    cluster: " + clusterName,
            "clusters:",
            "- name: " + clusterName,
            "  cluster:",
            "    server: https://192.0.2.1",
            ""));
  }

  @Test
  public void testCreateKubernetesUniverseCreatesYbStorageDb() {
    setupUniverse(/* Create Masters */ false, /* YEDIS/REDIS enabled */ true, false);
    setupCommon();
    factory.globalRuntimeConf().setValue(GlobalConfKeys.createYbStorageDb.getKey(), "true");
    when(mockYsqlQueryExecutor.executeQueryInNodeShell(any(), any(), any()))
        .thenReturn(Json.newObject().put("result", "CREATE DATABASE"));
    TaskInfo taskInfo = submitTask(new UniverseDefinitionTaskParams());
    assertEquals(Success, taskInfo.getTaskState());
    List<TaskType> taskTypes =
        taskInfo.getSubTasks().stream()
            .collect(Collectors.groupingBy(TaskInfo::getPosition))
            .entrySet()
            .stream()
            .sorted(Map.Entry.comparingByKey())
            .map(e -> e.getValue().get(0).getTaskType())
            .collect(Collectors.toList());
    assertEquals(
        TaskType.CreateYbStorageDatabase,
        taskTypes.get(taskTypes.indexOf(TaskType.UpdateConsistencyCheck) + 1));
    verify(mockYsqlQueryExecutor, times(1)).executeQueryInNodeShell(any(), any(), any());
  }

  @Test
  public void testCreateKubernetesUniverseWaitsForClientCert() throws Exception {
    setupUniverse(/* Create Masters */ false, /* YEDIS/REDIS enabled */ true, false);
    setupCommon();
    String caCertFile =
        TestHelper.createTempFile(
            TestHelper.TMP_PATH + "/" + UUID.randomUUID(),
            "ca.root.crt",
            CertificateHelper.getAsPemString(RpcClientCertTest.ROOT_CA.getRight()));
    UUID rootCA = UUID.randomUUID();
    CertificateInfo.create(
        rootCA,
        defaultCustomer.getUuid(),
        "cert-manager-ca",
        new Date(),
        new Date(),
        "",
        caCertFile,
        CertConfigType.K8SCertManager);
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> {
              UniverseDefinitionTaskParams details = u.getUniverseDetails();
              details.rootCA = rootCA;
              details.getPrimaryCluster().userIntent.enableNodeToNodeEncrypt = true;
              details.getPrimaryCluster().userIntent.useNodeToNodeClientCerts = true;
              u.setUniverseDetails(details);
            });
    universeVersion = defaultUniverse.getVersion();
    CertAndKey pem = RpcClientCertTest.newCertPem(Duration.ofDays(90));
    when(mockKubernetesManager.getSecret(any(), any(), any()))
        .thenReturn(RpcClientCertTest.secret(pem));
    UniverseDefinitionTaskParams taskParams = new UniverseDefinitionTaskParams();
    taskParams.rootCA = rootCA;
    TaskInfo taskInfo = submitTask(taskParams);
    assertEquals(taskInfo.getErrorMessage(), Success, taskInfo.getTaskState());
    List<TaskType> taskTypes =
        taskInfo.getSubTasks().stream()
            .collect(Collectors.groupingBy(TaskInfo::getPosition))
            .entrySet()
            .stream()
            .sorted(Map.Entry.comparingByKey())
            .map(e -> e.getValue().get(0).getTaskType())
            .collect(Collectors.toList());
    assertEquals(
        TaskType.WaitForRpcClientCert,
        taskTypes.get(taskTypes.indexOf(TaskType.WaitForServer) - 1));
    assertEquals(
        pem.cert(), Files.readString(Paths.get(CertificateHelper.getClientCertFile(rootCA))));
  }

  @Test
  public void testCreateKubernetesUniverseFailure() {
    setupUniverse(
        /* Create Masters */ true, /* YEDIS/REDIS enabled */ true, /* set namespace */ false);
    UniverseDefinitionTaskParams taskParams = new UniverseDefinitionTaskParams();
    TaskInfo taskInfo = submitTask(taskParams);
    assertEquals(Failure, taskInfo.getTaskState());
  }

  @Test
  public void testCreateKubernetesUniverseMultiAZWithoutYedis() {
    setupUniverseMultiAZ(
        /* Create Masters */ false, /* YEDIS/REDIS disabled */
        false, /* set namespace */
        false, /* new naming */
        false);
    testCreateKubernetesUniverseSubtasksWithoutYedis(3);
  }

  @Test
  public void testCreateKubernetesUniverseSingleAZWithoutYedis() {
    setupUniverse(
        /* Create Masters */ false, /* YEDIS/REDIS disabled */ false, /* set namespace */ false);
    testCreateKubernetesUniverseSubtasksWithoutYedis(1);
  }

  @Test
  public void testCreateKubernetesUniverseWithPaAutoRegistration() {
    setupUniverse(
        /* Create Masters */ false, /* YEDIS/REDIS enabled */ true, /* set namespace */ false);
    setupCommon();
    factory.forCustomer(defaultCustomer).setValue("yb.pa.auto_registration.enabled", "true");
    TaskInfo taskInfo = submitTask(new UniverseDefinitionTaskParams());
    assertEquals(Success, taskInfo.getTaskState());

    List<TaskType> subTaskTypes =
        taskInfo.getSubTasks().stream()
            .sorted(Comparator.comparingInt(TaskInfo::getPosition))
            .map(TaskInfo::getTaskType)
            .collect(Collectors.toList());
    int registerIndex = subTaskTypes.indexOf(TaskType.RegisterUniverseWithPaCollector);
    assertTrue(registerIndex >= 0);
    assertTrue(registerIndex < subTaskTypes.indexOf(TaskType.UniverseUpdateSucceeded));
  }

  private void testCreateKubernetesUniverseSubtasksWithoutYedis(int tasksNum) {
    setupCommon();
    TaskInfo taskInfo = submitTask(new UniverseDefinitionTaskParams());

    List<TaskType> createUniverseTasks = new ArrayList<>(KUBERNETES_CREATE_UNIVERSE_TASKS);
    int createTableTaskIndex = createUniverseTasks.indexOf(TaskType.CreateTable);
    createUniverseTasks.remove(TaskType.CreateTable);

    int pdbTaskIndex = createUniverseTasks.indexOf(TaskType.PodDisruptionBudgetPolicy);
    createUniverseTasks.remove(TaskType.PodDisruptionBudgetPolicy);

    List<JsonNode> expectedResults = new ArrayList<>(getExpectedCreateUniverseTaskResults());
    expectedResults.remove(Json.toJson(EXPECTED_RESULT_FOR_CREATE_TABLE_TASK));
    expectedResults.remove(pdbTaskIndex);

    List<Integer> taskCountPerPosition =
        new ArrayList<>(getTaskCountPerPosition(tasksNum, tasksNum));
    taskCountPerPosition.remove(createTableTaskIndex);
    taskCountPerPosition.remove(pdbTaskIndex);

    List<TaskInfo> subTasks = taskInfo.getSubTasks();
    Map<Integer, List<TaskInfo>> subTasksByPosition =
        subTasks.stream().collect(Collectors.groupingBy(TaskInfo::getPosition));
    assertTaskSequence(
        subTasksByPosition,
        createUniverseTasks,
        expectedResults,
        getTaskPositionsToSkip(false /* skip namespace task */, false /* skipPDBTask */),
        taskCountPerPosition);
    assertEquals(Success, taskInfo.getTaskState());
  }

  @Test
  public void testCreateKubernetesUniverseWithPodAddrTemplate() {
    setupUniverseMultiAZ(
        false /* Create Masters */,
        true /* YEDIS/REDIS enabled */,
        false /* set namespace */,
        false /* new naming */);
    Map<String, String> azConfig =
        ImmutableMap.of("KUBE_POD_ADDRESS_TEMPLATE", "{pod_name}.{namespace}.svc.{cluster_domain}");
    az1.updateConfig(azConfig);
    az1.save();
    az2.updateConfig(azConfig);
    az2.save();
    az3.updateConfig(azConfig);
    az3.save();

    setupCommon();

    UniverseDefinitionTaskParams taskParams = new UniverseDefinitionTaskParams();
    TaskInfo taskInfo = submitTask(taskParams);

    long timeout = 300000;
    verify(mockClient, times(1))
        .waitForServer(
            HostAndPort.fromParts("yb-tserver-0." + ns1 + ".svc.cluster.local", 9100), timeout);
    verify(mockClient, times(1))
        .waitForServer(
            HostAndPort.fromParts("yb-tserver-0." + ns2 + ".svc.cluster.local", 9100), timeout);
    verify(mockClient, times(1))
        .waitForServer(
            HostAndPort.fromParts("yb-tserver-0." + ns3 + ".svc.cluster.local", 9100), timeout);

    List<TaskInfo> subTasks = taskInfo.getSubTasks();
    Map<Integer, List<TaskInfo>> subTasksByPosition =
        subTasks.stream().collect(Collectors.groupingBy(TaskInfo::getPosition));
    assertTaskSequence(
        subTasksByPosition,
        KUBERNETES_CREATE_UNIVERSE_TASKS,
        getExpectedCreateUniverseTaskResults(),
        getTaskPositionsToSkip(false /* skip namespace task */, true /* skipPDBTask */),
        getTaskCountPerPosition(3, 3));
    assertEquals(Success, taskInfo.getTaskState());
  }
}
