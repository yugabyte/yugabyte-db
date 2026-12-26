// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks;

import static com.yugabyte.yw.commissioner.tasks.subtasks.KubernetesCommandExecutor.CommandType.HELM_DELETE;
import static com.yugabyte.yw.commissioner.tasks.subtasks.KubernetesCommandExecutor.CommandType.NAMESPACE_DELETE;
import static com.yugabyte.yw.commissioner.tasks.subtasks.KubernetesCommandExecutor.CommandType.VOLUME_DELETE;
import static com.yugabyte.yw.common.ApiUtils.getTestUserIntent;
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
import static org.mockito.ArgumentMatchers.anyString;
import static org.mockito.Mockito.doThrow;
import static org.mockito.Mockito.lenient;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.times;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;

import com.fasterxml.jackson.databind.JsonNode;
import com.google.common.collect.ImmutableList;
import com.google.common.collect.ImmutableMap;
import com.google.common.collect.ImmutableSet;
import com.yugabyte.yw.commissioner.tasks.subtasks.KubernetesCommandExecutor.CommandType;
import com.yugabyte.yw.common.ApiUtils;
import com.yugabyte.yw.common.KubernetesUtil;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.TestHelper;
import com.yugabyte.yw.common.gflags.GFlagsValidation;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.models.AvailabilityZone;
import com.yugabyte.yw.models.CustomerTask;
import com.yugabyte.yw.models.InstanceType;
import com.yugabyte.yw.models.Region;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.XClusterConfig;
import com.yugabyte.yw.models.helpers.TaskType;
import java.util.ArrayList;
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
import org.yb.cdc.CdcConsumer;
import org.yb.client.DeleteUniverseReplicationResponse;
import org.yb.client.GetMasterClusterConfigResponse;
import org.yb.client.PromoteAutoFlagsResponse;
import org.yb.client.YBClientApi;
import org.yb.master.CatalogEntityInfo;
import org.yb.master.MasterClusterOuterClass;
import play.libs.Json;

@RunWith(MockitoJUnitRunner.class)
public class DestroyKubernetesUniverseTest extends CommissionerBaseTest {

  private Universe defaultUniverse;

  private static final String NODE_PREFIX = "demo-universe";

  private Map<String, String> config = new HashMap<>();

  private AvailabilityZone az1, az2, az3;

  private YBClientApi mockClient;

  @Before
  public void setUp() {
    when(mockOperatorStatusUpdaterFactory.create()).thenReturn(mockOperatorStatusUpdater);
  }

  private void setupUniverse(boolean updateInProgress) {
    config.put("KUBECONFIG", "test");
    kubernetesProvider.setConfigMap(config);
    kubernetesProvider.save();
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
    userIntent.replicationFactor = 3;
    userIntent.masterGFlags = new HashMap<>();
    userIntent.tserverGFlags = new HashMap<>();
    userIntent.universeName = "demo-universe";
    userIntent.ybSoftwareVersion = "2.17.0.0-b1";
    defaultUniverse = createUniverse(defaultCustomer.getId());
    Universe.saveDetails(
        defaultUniverse.getUniverseUUID(),
        ApiUtils.mockUniverseUpdater(
            userIntent, NODE_PREFIX, true /* setMasters */, updateInProgress));
  }

  private void setUpdateInProgress(boolean updateInProgress) {
    Universe.saveDetails(
        defaultUniverse.getUniverseUUID(), ApiUtils.mockUniverseUpdater(updateInProgress));
  }

  private void setupUniverseMultiAZ(boolean updateInProgress, boolean skipProviderConfig) {
    if (!skipProviderConfig) {
      config.put("KUBECONFIG", "test");
      kubernetesProvider.setConfigMap(config);
      kubernetesProvider.save();
    }

    Region r = Region.create(kubernetesProvider, "region-1", "PlacementRegion 1", "default-image");
    az1 = AvailabilityZone.createOrThrow(r, "az-1", "PlacementAZ 1", "subnet-1");
    az2 = AvailabilityZone.createOrThrow(r, "az-2", "PlacementAZ 2", "subnet-2");
    az3 = AvailabilityZone.createOrThrow(r, "az-3", "PlacementAZ 3", "subnet-3");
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
    userIntent.ybSoftwareVersion = "2.17.0.0-b1";
    defaultUniverse = createUniverse(defaultCustomer.getId());
    Universe.saveDetails(
        defaultUniverse.getUniverseUUID(),
        ApiUtils.mockUniverseUpdater(
            userIntent, NODE_PREFIX, true /* setMasters */, updateInProgress));
  }

  private static final List<TaskType> KUBERNETES_DESTROY_UNIVERSE_TASKS =
      ImmutableList.of(
          TaskType.UnregisterUniverseFromPaCollector,
          TaskType.DestroyEncryptionAtRest,
          TaskType.KubernetesCommandExecutor,
          TaskType.KubernetesCommandExecutor,
          TaskType.KubernetesCommandExecutor,
          TaskType.KubernetesCommandExecutor,
          TaskType.RemoveUniverseEntry,
          TaskType.SwamperTargetsFileUpdate);

  private static final List<JsonNode> KUBERNETES_DESTROY_UNIVERSE_EXPECTED_RESULTS =
      ImmutableList.of(
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          // This will not be used because currently all tests are old naming based
          Json.toJson(ImmutableMap.of("commandType", CommandType.NAMESPACED_SVC_DELETE.name())),
          Json.toJson(ImmutableMap.of("commandType", HELM_DELETE.name())),
          Json.toJson(ImmutableMap.of("commandType", VOLUME_DELETE.name())),
          Json.toJson(ImmutableMap.of("commandType", NAMESPACE_DELETE.name())),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()));

  private void assertTaskSequence(
      Map<Integer, List<TaskInfo>> subTasksByPosition, int numTasks, boolean oldNamingBased) {
    assertTaskSequence(subTasksByPosition, numTasks, numTasks, oldNamingBased);
  }

  private void assertTaskSequence(
      Map<Integer, List<TaskInfo>> subTasksByPosition,
      int numTasks,
      int numNamespaceDelete,
      boolean oldNamingBased) {
    int position = 0;
    assertEquals(TaskType.FreezeUniverse, subTasksByPosition.get(position++).get(0).getTaskType());
    for (int i = 0; i < KUBERNETES_DESTROY_UNIVERSE_TASKS.size(); i++) {
      TaskType taskType = KUBERNETES_DESTROY_UNIVERSE_TASKS.get(i);
      JsonNode expectedResults = KUBERNETES_DESTROY_UNIVERSE_EXPECTED_RESULTS.get(i);
      List<TaskInfo> tasks = subTasksByPosition.get(position);

      if (expectedResults.equals(
          Json.toJson(ImmutableMap.of("commandType", CommandType.NAMESPACED_SVC_DELETE.name())))) {
        if (oldNamingBased) {
          continue;
        }
        assertEquals(numTasks, tasks.size());
      } else if (expectedResults.equals(
          Json.toJson(ImmutableMap.of("commandType", NAMESPACE_DELETE.name())))) {
        if (numNamespaceDelete == 0) {
          position++;
          continue;
        }
        assertEquals(numNamespaceDelete, tasks.size());
      } else if (expectedResults.equals(
          Json.toJson(ImmutableMap.of("commandType", VOLUME_DELETE.name())))) {
        assertEquals(numTasks, tasks.size());
      } else if (expectedResults.equals(
          Json.toJson(ImmutableMap.of("commandType", HELM_DELETE.name())))) {
        assertEquals(numTasks, tasks.size());
      } else {
        assertEquals(1, tasks.size());
      }

      assertEquals(taskType, tasks.get(0).getTaskType());
      List<JsonNode> taskDetails =
          tasks.stream().map(TaskInfo::getTaskParams).collect(Collectors.toList());
      assertJsonEqual(expectedResults, taskDetails.get(0));
      position++;
    }
  }

  private TaskInfo submitTask(DestroyKubernetesUniverse.Params taskParams) {
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    taskParams.expectedUniverseVersion = 2;
    try {
      UUID taskUUID = commissioner.submit(TaskType.DestroyKubernetesUniverse, taskParams);
      return waitForTask(taskUUID);
    } catch (InterruptedException e) {
      assertNull(e.getMessage());
    }
    return null;
  }

  @Test
  public void testDestroyKubernetesUniverseSuccess() {
    setupUniverse(false);
    defaultUniverse.updateConfig(
        ImmutableMap.of(Universe.HELM2_LEGACY, Universe.HelmLegacy.V3.toString()));
    defaultUniverse.save();
    DestroyKubernetesUniverse.Params taskParams = new DestroyKubernetesUniverse.Params();
    taskParams.isForceDelete = false;
    taskParams.isDeleteBackups = false;
    taskParams.customerUUID = defaultCustomer.getUuid();
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    TaskInfo taskInfo = submitTask(taskParams);
    verify(mockKubernetesManager, times(1)).helmDelete(config, NODE_PREFIX, NODE_PREFIX);
    verify(mockKubernetesManager, times(1))
        .deleteStorage(
            defaultUniverse.getUniverseUUID(), config, ImmutableSet.of(NODE_PREFIX), NODE_PREFIX);
    verify(mockKubernetesManager, times(1)).deleteNamespace(config, NODE_PREFIX);
    List<TaskInfo> subTasks = taskInfo.getSubTasks();
    Map<Integer, List<TaskInfo>> subTasksByPosition =
        subTasks.stream().collect(Collectors.groupingBy(TaskInfo::getPosition));
    assertTaskSequence(subTasksByPosition, 1, true);
    assertEquals(Success, taskInfo.getTaskState());
    assertFalse(defaultCustomer.getUniverseUUIDs().contains(defaultUniverse.getUniverseUUID()));
  }

  @Test
  public void testDestroyKubernetesUniverseSuccessAndPromoteAutoFlagsOnOthers() {
    setupUniverse(false);
    mockClient = mock(YBClientApi.class);
    when(mockYBClient.getUniverseClient(any())).thenReturn(mockClient);
    when(mockYBClient.getClient(any(), any())).thenReturn(mockClient);
    try {
      GFlagsValidation.AutoFlagsPerServer autoFlagsPerServer =
          new GFlagsValidation.AutoFlagsPerServer();
      autoFlagsPerServer.autoFlagDetails = new ArrayList<>();
      when(mockGFlagsValidation.extractAutoFlags(anyString(), anyString()))
          .thenReturn(autoFlagsPerServer);
      lenient()
          .when(mockClient.promoteAutoFlags(anyString(), anyBoolean(), anyBoolean()))
          .thenReturn(
              new PromoteAutoFlagsResponse(
                  0,
                  "uuid",
                  MasterClusterOuterClass.PromoteAutoFlagsResponsePB.getDefaultInstance()));
      DeleteUniverseReplicationResponse mockDeleteResponse =
          new DeleteUniverseReplicationResponse(0, "", null, null);
      when(mockClient.deleteUniverseReplication(anyString(), anyBoolean()))
          .thenReturn(mockDeleteResponse);
    } catch (Exception ignored) {
      fail();
    }
    defaultUniverse.updateConfig(
        ImmutableMap.of(Universe.HELM2_LEGACY, Universe.HelmLegacy.V3.toString()));
    defaultUniverse.save();
    Universe xClusterUniv = ModelFactory.createUniverse("univ-2");
    TestHelper.updateUniverseVersion(xClusterUniv, "2.17.0.0-b1");

    factory.forUniverse(xClusterUniv).setValue("yb.upgrade.auto_flag_update_sleep_time_ms", "0ms");
    XClusterConfig xClusterConfig1 =
        XClusterConfig.create(
            "test-2", defaultUniverse.getUniverseUUID(), xClusterUniv.getUniverseUUID());
    CdcConsumer.ProducerEntryPB.Builder fakeProducerEntry =
        CdcConsumer.ProducerEntryPB.newBuilder();
    CdcConsumer.StreamEntryPB.Builder fakeStreamEntry1 =
        CdcConsumer.StreamEntryPB.newBuilder()
            .setProducerTableId("000030af000030008000000000004000");
    fakeProducerEntry.putStreamMap("fea203ffca1f48349901e0de2b52c416", fakeStreamEntry1.build());
    CdcConsumer.ConsumerRegistryPB.Builder fakeConsumerRegistryBuilder =
        CdcConsumer.ConsumerRegistryPB.newBuilder()
            .putProducerMap(xClusterConfig1.getReplicationGroupName(), fakeProducerEntry.build());
    CatalogEntityInfo.SysClusterConfigEntryPB.Builder fakeClusterConfigBuilder =
        CatalogEntityInfo.SysClusterConfigEntryPB.newBuilder()
            .setConsumerRegistry(fakeConsumerRegistryBuilder.build());
    GetMasterClusterConfigResponse fakeClusterConfigResponse =
        new GetMasterClusterConfigResponse(0, "", fakeClusterConfigBuilder.build(), null);
    try {
      when(mockClient.getMasterClusterConfig()).thenReturn(fakeClusterConfigResponse);
    } catch (Exception ignored) {
    }

    Universe xClusterUniv2 = ModelFactory.createUniverse("univ-3");
    TestHelper.updateUniverseVersion(xClusterUniv2, "2.17.0.0-b1");
    factory.forUniverse(xClusterUniv2).setValue("yb.upgrade.auto_flag_update_sleep_time_ms", "0ms");
    XClusterConfig.create(
        "test-3", xClusterUniv.getUniverseUUID(), xClusterUniv2.getUniverseUUID());
    DestroyKubernetesUniverse.Params taskParams = new DestroyKubernetesUniverse.Params();
    taskParams.isForceDelete = false;
    taskParams.isDeleteBackups = false;
    taskParams.customerUUID = defaultCustomer.getUuid();
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    TaskInfo taskInfo = submitTask(taskParams);
    verify(mockKubernetesManager, times(1)).helmDelete(config, NODE_PREFIX, NODE_PREFIX);
    verify(mockKubernetesManager, times(1))
        .deleteStorage(
            defaultUniverse.getUniverseUUID(), config, ImmutableSet.of(NODE_PREFIX), NODE_PREFIX);
    verify(mockKubernetesManager, times(1)).deleteNamespace(config, NODE_PREFIX);
    List<TaskInfo> subTasks = taskInfo.getSubTasks();
    assertEquals(
        2,
        subTasks.stream()
            .filter(task -> task.getTaskType().equals(TaskType.PromoteAutoFlags))
            .count());
    assertEquals(Success, taskInfo.getTaskState());
    assertFalse(defaultCustomer.getUniverseUUIDs().contains(defaultUniverse.getUniverseUUID()));
  }

  @Test
  public void testDestroyKubernetesUniverseWithUpdateInProgress() {
    setupUniverse(true);
    defaultUniverse.updateConfig(
        ImmutableMap.of(Universe.HELM2_LEGACY, Universe.HelmLegacy.V3.toString()));
    defaultUniverse.save();
    DestroyKubernetesUniverse.Params taskParams = new DestroyKubernetesUniverse.Params();
    taskParams.isForceDelete = false;
    taskParams.isDeleteBackups = false;
    taskParams.customerUUID = defaultCustomer.getUuid();
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    PlatformServiceException thrown =
        assertThrows(PlatformServiceException.class, () -> submitTask(taskParams));
    assertThat(thrown.getMessage(), containsString("is already being updated"));
  }

  @Test
  public void testForceDestroyKubernetesUniverse() {
    // Setting updateInProgress=true without running a task is invalid.
    setupUniverse(false);
    defaultUniverse.updateConfig(
        ImmutableMap.of(Universe.HELM2_LEGACY, Universe.HelmLegacy.V3.toString()));
    defaultUniverse.save();
    DestroyKubernetesUniverse.Params taskParams = new DestroyKubernetesUniverse.Params();
    taskParams.isForceDelete = true;
    taskParams.isDeleteBackups = false;
    taskParams.customerUUID = defaultCustomer.getUuid();
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    TaskInfo taskInfo = submitTask(taskParams);
    verify(mockKubernetesManager, times(1)).helmDelete(config, NODE_PREFIX, NODE_PREFIX);
    verify(mockKubernetesManager, times(1))
        .deleteStorage(
            defaultUniverse.getUniverseUUID(), config, ImmutableSet.of(NODE_PREFIX), NODE_PREFIX);
    verify(mockKubernetesManager, times(1)).deleteNamespace(config, NODE_PREFIX);
    List<TaskInfo> subTasks = taskInfo.getSubTasks();
    Map<Integer, List<TaskInfo>> subTasksByPosition =
        subTasks.stream().collect(Collectors.groupingBy(TaskInfo::getPosition));
    assertTaskSequence(subTasksByPosition, 1, true);
    assertEquals(Success, taskInfo.getTaskState());
    assertFalse(defaultCustomer.getUniverseUUIDs().contains(defaultUniverse.getUniverseUUID()));
  }

  @Test
  public void testDestroyKubernetesUniverseSuccessMultiAZ() {
    setupUniverseMultiAZ(/* update in progress */ false, /* skip provider config */ false);
    defaultUniverse.updateConfig(
        ImmutableMap.of(Universe.HELM2_LEGACY, Universe.HelmLegacy.V3.toString()));
    defaultUniverse.save();
    ArgumentCaptor.forClass(UUID.class);
    ArgumentCaptor.forClass(String.class);

    DestroyKubernetesUniverse.Params taskParams = new DestroyKubernetesUniverse.Params();
    taskParams.isForceDelete = false;
    taskParams.isDeleteBackups = false;
    taskParams.customerUUID = defaultCustomer.getUuid();
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    TaskInfo taskInfo = submitTask(taskParams);
    String nodePrefix1 = String.format("%s-%s", NODE_PREFIX, "az-1");
    String nodePrefix2 = String.format("%s-%s", NODE_PREFIX, "az-2");
    String nodePrefix3 = String.format("%s-%s", NODE_PREFIX, "az-3");
    verify(mockKubernetesManager, times(1)).helmDelete(config, nodePrefix1, nodePrefix1);
    verify(mockKubernetesManager, times(1)).helmDelete(config, nodePrefix2, nodePrefix2);
    verify(mockKubernetesManager, times(1)).helmDelete(config, nodePrefix3, nodePrefix3);
    verify(mockKubernetesManager, times(1))
        .deleteStorage(
            defaultUniverse.getUniverseUUID(), config, ImmutableSet.of(nodePrefix1), nodePrefix1);
    verify(mockKubernetesManager, times(1))
        .deleteStorage(
            defaultUniverse.getUniverseUUID(), config, ImmutableSet.of(nodePrefix2), nodePrefix2);
    verify(mockKubernetesManager, times(1))
        .deleteStorage(
            defaultUniverse.getUniverseUUID(), config, ImmutableSet.of(nodePrefix3), nodePrefix3);
    verify(mockKubernetesManager, times(1)).deleteNamespace(config, nodePrefix1);
    verify(mockKubernetesManager, times(1)).deleteNamespace(config, nodePrefix2);
    verify(mockKubernetesManager, times(1)).deleteNamespace(config, nodePrefix3);
    List<TaskInfo> subTasks = taskInfo.getSubTasks();
    Map<Integer, List<TaskInfo>> subTasksByPosition =
        subTasks.stream().collect(Collectors.groupingBy(TaskInfo::getPosition));
    assertTaskSequence(subTasksByPosition, 3, true);
    assertEquals(Success, taskInfo.getTaskState());
    assertFalse(defaultCustomer.getUniverseUUIDs().contains(defaultUniverse.getUniverseUUID()));
  }

  @Test
  public void testDestroyKubernetesUniverseSuccessMultiAZWithNamespace() {
    setupUniverseMultiAZ(/* update in progress */ false, /* skip provider config */ true);
    defaultUniverse.updateConfig(
        ImmutableMap.of(Universe.HELM2_LEGACY, Universe.HelmLegacy.V3.toString()));
    defaultUniverse.save();

    String nodePrefix1 = String.format("%s-%s", NODE_PREFIX, az1.getCode());
    String nodePrefix2 = String.format("%s-%s", NODE_PREFIX, az2.getCode());
    String nodePrefix3 = String.format("%s-%s", NODE_PREFIX, az3.getCode());

    String ns1 = "demo-ns-1";
    String ns2 = "demons2";
    String ns3 = nodePrefix3;

    Map<String, String> config1 = new HashMap();
    Map<String, String> config2 = new HashMap();
    Map<String, String> config3 = new HashMap();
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

    DestroyKubernetesUniverse.Params taskParams = new DestroyKubernetesUniverse.Params();
    taskParams.isForceDelete = false;
    taskParams.isDeleteBackups = false;
    taskParams.customerUUID = defaultCustomer.getUuid();
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    TaskInfo taskInfo = submitTask(taskParams);

    verify(mockKubernetesManager, times(1)).helmDelete(config1, nodePrefix1, ns1);
    verify(mockKubernetesManager, times(1)).helmDelete(config2, nodePrefix2, ns2);
    verify(mockKubernetesManager, times(1)).helmDelete(config3, nodePrefix3, ns3);

    verify(mockKubernetesManager, times(1))
        .deleteStorage(
            defaultUniverse.getUniverseUUID(), config1, ImmutableSet.of(nodePrefix1), ns1);
    verify(mockKubernetesManager, times(1))
        .deleteStorage(
            defaultUniverse.getUniverseUUID(), config2, ImmutableSet.of(nodePrefix2), ns2);
    verify(mockKubernetesManager, times(1))
        .deleteStorage(
            defaultUniverse.getUniverseUUID(), config3, ImmutableSet.of(nodePrefix3), ns3);

    verify(mockKubernetesManager, times(0)).deleteNamespace(config1, ns1);
    verify(mockKubernetesManager, times(0)).deleteNamespace(config2, ns2);
    verify(mockKubernetesManager, times(1)).deleteNamespace(config3, ns3);
    List<TaskInfo> subTasks = taskInfo.getSubTasks();
    Map<Integer, List<TaskInfo>> subTasksByPosition =
        subTasks.stream().collect(Collectors.groupingBy(TaskInfo::getPosition));
    assertTaskSequence(subTasksByPosition, 3, 1, true);
    assertEquals(Success, taskInfo.getTaskState());
    assertFalse(defaultCustomer.getUniverseUUIDs().contains(defaultUniverse.getUniverseUUID()));
  }

  @Test
  public void testDestroyKubernetesHelm2UniverseSuccess() {
    setupUniverseMultiAZ(/* update in progress */ false, /* skip provider config */ false);
    defaultUniverse.updateConfig(
        ImmutableMap.of(Universe.HELM2_LEGACY, Universe.HelmLegacy.V2TO3.toString()));
    defaultUniverse.save();

    ArgumentCaptor.forClass(UUID.class);
    ArgumentCaptor.forClass(String.class);

    DestroyKubernetesUniverse.Params taskParams = new DestroyKubernetesUniverse.Params();
    taskParams.isForceDelete = false;
    taskParams.isDeleteBackups = false;
    taskParams.customerUUID = defaultCustomer.getUuid();
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    TaskInfo taskInfo = submitTask(taskParams);
    String nodePrefix1 = String.format("%s-%s", NODE_PREFIX, "az-1");
    String nodePrefix2 = String.format("%s-%s", NODE_PREFIX, "az-2");
    String nodePrefix3 = String.format("%s-%s", NODE_PREFIX, "az-3");
    verify(mockKubernetesManager, times(1)).deleteNamespace(config, nodePrefix1);
    verify(mockKubernetesManager, times(1)).deleteNamespace(config, nodePrefix2);
    verify(mockKubernetesManager, times(1)).deleteNamespace(config, nodePrefix3);

    verify(mockKubernetesManager, times(1))
        .deleteStorage(
            defaultUniverse.getUniverseUUID(), config, ImmutableSet.of(nodePrefix1), nodePrefix1);
    verify(mockKubernetesManager, times(1))
        .deleteStorage(
            defaultUniverse.getUniverseUUID(), config, ImmutableSet.of(nodePrefix2), nodePrefix2);
    verify(mockKubernetesManager, times(1))
        .deleteStorage(
            defaultUniverse.getUniverseUUID(), config, ImmutableSet.of(nodePrefix3), nodePrefix3);
    List<TaskInfo> subTasks = taskInfo.getSubTasks();
    Map<Integer, List<TaskInfo>> subTasksByPosition =
        subTasks.stream().collect(Collectors.groupingBy(TaskInfo::getPosition));
    assertTaskSequence(subTasksByPosition, 3, true);
    assertEquals(Success, taskInfo.getTaskState());
    assertFalse(defaultCustomer.getUniverseUUIDs().contains(defaultUniverse.getUniverseUUID()));
  }

  @Test
  public void testDestroyKubernetesUniverseDeletesStorageInProviderNamespacesOutsidePlacement() {
    setupUniverseMultiAZ(/* update in progress */ false, /* skip provider config */ true);
    defaultUniverse.updateConfig(
        ImmutableMap.of(Universe.HELM2_LEGACY, Universe.HelmLegacy.V3.toString()));
    defaultUniverse.save();
    for (AvailabilityZone az : ImmutableList.of(az1, az2, az3)) {
      az.updateConfig(ImmutableMap.of("KUBECONFIG", "test-kc-" + az.getCode()));
      az.save();
    }
    // Zones of the provider that are not in the universe's placement.
    Region r = az1.getRegion();
    AvailabilityZone az4 = AvailabilityZone.createOrThrow(r, "az-4", "PlacementAZ 4", "subnet-4");
    AvailabilityZone az5 = AvailabilityZone.createOrThrow(r, "az-5", "PlacementAZ 5", "subnet-5");
    AvailabilityZone az6 = AvailabilityZone.createOrThrow(r, "az-6", "PlacementAZ 6", "subnet-6");
    Map<String, String> removedConfig = new HashMap<>();
    removedConfig.put("KUBECONFIG", "test-kc-removed");
    removedConfig.put("KUBENAMESPACE", "provider-ns");
    az4.updateConfig(removedConfig);
    az4.save();
    az5.updateConfig(removedConfig);
    az5.save();
    // No namespace set: the namespace delete covers it.
    az6.updateConfig(ImmutableMap.of("KUBECONFIG", "test-kc-6"));
    az6.save();

    DestroyKubernetesUniverse.Params taskParams = new DestroyKubernetesUniverse.Params();
    taskParams.isForceDelete = false;
    taskParams.isDeleteBackups = false;
    taskParams.customerUUID = defaultCustomer.getUuid();
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    TaskInfo taskInfo = submitTask(taskParams);

    assertEquals(Success, taskInfo.getTaskState());
    boolean newNamingStyle = defaultUniverse.getUniverseDetails().useNewHelmNamingStyle;
    verify(mockKubernetesManager, times(1))
        .deleteStorage(
            defaultUniverse.getUniverseUUID(),
            removedConfig,
            ImmutableSet.of(
                KubernetesUtil.getHelmReleaseName(
                    NODE_PREFIX, defaultUniverse.getName(), az4.getCode(), false, newNamingStyle),
                KubernetesUtil.getHelmReleaseName(
                    NODE_PREFIX, defaultUniverse.getName(), az5.getCode(), false, newNamingStyle)),
            "provider-ns");
    // Three zones in the placement, one call for the two removed zones sharing a namespace.
    verify(mockKubernetesManager, times(4)).deleteStorage(any(), any(), any(), any());
  }

  @Test
  public void testDestroyKubernetesUniverseDeletesUnusedNamespacesOutsidePlacement() {
    setupUniverseMultiAZ(/* update in progress */ false, /* skip provider config */ true);
    defaultUniverse.updateConfig(
        ImmutableMap.of(Universe.HELM2_LEGACY, Universe.HelmLegacy.V3.toString()));
    defaultUniverse.save();
    Universe.saveDetails(
        defaultUniverse.getUniverseUUID(),
        u -> u.getUniverseDetails().useNewHelmNamingStyle = true);
    Map<String, String> firstCluster = ImmutableMap.of("KUBECONFIG", "test-kc-1");
    Map<String, String> secondCluster = ImmutableMap.of("KUBECONFIG", "test-kc-2");
    Map<String, String> providerNamespace =
        ImmutableMap.of("KUBECONFIG", "test-kc-3", "KUBENAMESPACE", "provider-ns");
    for (AvailabilityZone az : ImmutableList.of(az1, az2, az3)) {
      az.updateConfig(firstCluster);
      az.save();
    }
    // Zones of the provider that are not in the universe's placement: one in the K8s cluster of the
    // placement, two in a second K8s cluster, and one with its own namespace.
    int zone = 4;
    for (Map<String, String> zoneConfig :
        ImmutableList.of(firstCluster, secondCluster, secondCluster, providerNamespace)) {
      String code = "az-" + zone++;
      AvailabilityZone az =
          AvailabilityZone.createOrThrow(az1.getRegion(), code, "Placement " + code, "subnet");
      az.updateConfig(zoneConfig);
      az.save();
    }
    // An unreachable K8s cluster must not fail the destroy.
    doThrow(new RuntimeException("connection refused"))
        .when(mockKubernetesManager)
        .deleteNamespaceIfUnused(any(), any(), any());

    DestroyKubernetesUniverse.Params taskParams = new DestroyKubernetesUniverse.Params();
    taskParams.isForceDelete = false;
    taskParams.isDeleteBackups = false;
    taskParams.customerUUID = defaultCustomer.getUuid();
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    TaskInfo taskInfo = submitTask(taskParams);

    assertEquals(Success, taskInfo.getTaskState());
    verify(mockKubernetesManager, times(1)).deleteNamespaceIfUnused(any(), any(), any());
    verify(mockKubernetesManager, times(1))
        .deleteNamespaceIfUnused(defaultUniverse.getUniverseUUID(), secondCluster, NODE_PREFIX);
    // The placement's own namespace is deleted whatever is in it, as before.
    verify(mockKubernetesManager, times(3)).deleteNamespace(firstCluster, NODE_PREFIX);
    verify(mockKubernetesManager, times(3)).deleteNamespace(any(), any());
  }

  @Test
  public void testDestroyKubernetesUniverseFailsOnStorageDeleteError() {
    setupUniverse(false);
    defaultUniverse.updateConfig(
        ImmutableMap.of(Universe.HELM2_LEGACY, Universe.HelmLegacy.V3.toString()));
    defaultUniverse.save();
    doThrow(new RuntimeException("Unable to delete PVCs"))
        .when(mockKubernetesManager)
        .deleteStorage(any(), any(), any(), any());
    DestroyKubernetesUniverse.Params taskParams = new DestroyKubernetesUniverse.Params();
    taskParams.isForceDelete = false;
    taskParams.isDeleteBackups = false;
    taskParams.customerUUID = defaultCustomer.getUuid();
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    TaskInfo taskInfo = submitTask(taskParams);
    assertEquals(Failure, taskInfo.getTaskState());
    assertTrue(defaultCustomer.getUniverseUUIDs().contains(defaultUniverse.getUniverseUUID()));
  }

  @Test
  public void testForceDestroyKubernetesUniverseIgnoresStorageDeleteError() {
    setupUniverse(false);
    defaultUniverse.updateConfig(
        ImmutableMap.of(Universe.HELM2_LEGACY, Universe.HelmLegacy.V3.toString()));
    defaultUniverse.save();
    doThrow(new RuntimeException("Unable to delete PVCs"))
        .when(mockKubernetesManager)
        .deleteStorage(any(), any(), any(), any());
    DestroyKubernetesUniverse.Params taskParams = new DestroyKubernetesUniverse.Params();
    taskParams.isForceDelete = true;
    taskParams.isDeleteBackups = false;
    taskParams.customerUUID = defaultCustomer.getUuid();
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    TaskInfo taskInfo = submitTask(taskParams);
    assertEquals(Success, taskInfo.getTaskState());
    verify(mockKubernetesManager, times(1)).deleteNamespace(config, NODE_PREFIX);
    assertFalse(defaultCustomer.getUniverseUUIDs().contains(defaultUniverse.getUniverseUUID()));
  }

  @Test
  public void testDestroyKubernetesUniverseRetries() {
    setupUniverse(false);
    defaultUniverse.updateConfig(
        ImmutableMap.of(Universe.HELM2_LEGACY, Universe.HelmLegacy.V3.toString()));
    defaultUniverse.save();
    DestroyKubernetesUniverse.Params taskParams = new DestroyKubernetesUniverse.Params();
    taskParams.isForceDelete = false;
    taskParams.isDeleteBackups = false;
    taskParams.customerUUID = defaultCustomer.getUuid();
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    super.verifyTaskRetries(
        defaultCustomer,
        CustomerTask.TaskType.Delete,
        CustomerTask.TargetType.Universe,
        defaultUniverse.getUniverseUUID(),
        TaskType.DestroyKubernetesUniverse,
        taskParams,
        false);
    assertFalse(defaultCustomer.getUniverseUUIDs().contains(defaultUniverse.getUniverseUUID()));
  }
}
