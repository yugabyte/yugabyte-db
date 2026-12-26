// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks;

import static com.yugabyte.yw.commissioner.tasks.subtasks.KubernetesCommandExecutor.CommandType.HELM_DELETE;
import static com.yugabyte.yw.commissioner.tasks.subtasks.KubernetesCommandExecutor.CommandType.HELM_INSTALL;
import static com.yugabyte.yw.commissioner.tasks.subtasks.KubernetesCommandExecutor.CommandType.HELM_UPGRADE;
import static com.yugabyte.yw.commissioner.tasks.subtasks.KubernetesCommandExecutor.CommandType.NAMESPACE_DELETE;
import static com.yugabyte.yw.commissioner.tasks.subtasks.KubernetesCommandExecutor.CommandType.POD_INFO;
import static com.yugabyte.yw.commissioner.tasks.subtasks.KubernetesCommandExecutor.CommandType.VOLUME_DELETE;
import static com.yugabyte.yw.common.ApiUtils.getTestUserIntent;
import static com.yugabyte.yw.common.ModelFactory.createUniverse;
import static com.yugabyte.yw.models.TaskInfo.State.Failure;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyBoolean;
import static org.mockito.ArgumentMatchers.anyInt;
import static org.mockito.ArgumentMatchers.anyLong;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.ArgumentMatchers.isNull;
import static org.mockito.Mockito.doAnswer;
import static org.mockito.Mockito.doThrow;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.when;

import com.fasterxml.jackson.databind.JsonNode;
import com.google.common.collect.ImmutableList;
import com.google.common.collect.ImmutableMap;
import com.google.common.collect.ImmutableSet;
import com.google.common.net.HostAndPort;
import com.yugabyte.yw.commissioner.tasks.subtasks.KubernetesCommandExecutor;
import com.yugabyte.yw.common.ApiUtils;
import com.yugabyte.yw.common.KubernetesUtil;
import com.yugabyte.yw.common.PlacementInfoUtil;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.TestUtils;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.forms.MigrateKubernetesNamingStyleParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.MasterMoveStage;
import com.yugabyte.yw.models.AvailabilityZone;
import com.yugabyte.yw.models.CustomerTask;
import com.yugabyte.yw.models.Region;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.PlacementInfo;
import com.yugabyte.yw.models.helpers.TaskType;
import io.fabric8.kubernetes.api.model.PodList;
import java.io.FileInputStream;
import java.io.InputStream;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.Comparator;
import java.util.HashMap;
import java.util.HashSet;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.UUID;
import java.util.concurrent.ConcurrentHashMap;
import java.util.function.BiFunction;
import java.util.function.Consumer;
import java.util.function.Predicate;
import java.util.stream.Collectors;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.mockito.junit.MockitoJUnitRunner;
import org.mockito.stubbing.Answer;
import org.yaml.snakeyaml.Yaml;
import org.yb.client.ChangeMasterClusterConfigResponse;
import org.yb.client.GetLoadMovePercentResponse;
import org.yb.client.ListMasterRaftPeersResponse;
import org.yb.client.YBClientApi;
import org.yb.util.PeerInfo;
import play.libs.Json;

// The tests check the plan the migration builds. Every subtask is saved with its params when the
// plan is built, so failing the first helm call leaves the whole plan to inspect.
@RunWith(MockitoJUnitRunner.class)
public class MigrateKubernetesNamingStyleTest extends CommissionerBaseTest {

  private static final String NODE_PREFIX = "demo-universe";
  private static final String VERSION = "2026.2.2.0-b1";
  private static final Set<String> AZS = ImmutableSet.of("az-1", "az-2", "az-3");

  private Universe defaultUniverse;
  private final List<AvailabilityZone> zones = new ArrayList<>();
  private YBClientApi mockClient;

  @Before
  public void setUp() {
    when(mockOperatorStatusUpdaterFactory.create()).thenReturn(mockOperatorStatusUpdater);
    mockClient = mock(YBClientApi.class);
    when(mockYBClient.getUniverseClient(any())).thenReturn(mockClient);
    when(mockYBClient.getClient(any(), any())).thenReturn(mockClient);
    setFollowerLagMock();
    setUnderReplicatedTabletsMock();
    factory.globalRuntimeConf().setValue("yb.checks.leaderless_tablets.enabled", "false");
    doThrow(new RuntimeException("stop after planning"))
        .when(mockKubernetesManager)
        .helmUpgrade(any(), any(), any(), any(), any(), any(), any(), eq(true));
    doThrow(new RuntimeException("stop after planning"))
        .when(mockKubernetesManager)
        .helmInstall(any(), any(), any(), any(), any(), any(), any(), isNull(), eq(true));
  }

  private void setupUniverse(int numTservers) {
    setupUniverse(numTservers, false /* kubeNamespace */);
  }

  /**
   * RF3 universe of the old naming style with one master and numTservers tservers per AZ.
   *
   * @param kubeNamespace give each AZ its own KUBENAMESPACE, with the kubeconfig on the AZs: the
   *     legacy test provider ignores AZ configs when the provider has one.
   */
  private void setupUniverse(int numTservers, boolean kubeNamespace) {
    setupUniverse(numTservers, kubeNamespace, AZS);
  }

  private void setupUniverse(int numTservers, boolean kubeNamespace, Set<String> azs) {
    if (!kubeNamespace) {
      kubernetesProvider.setConfigMap(ImmutableMap.of("KUBECONFIG", "test"));
      kubernetesProvider.save();
    }
    Region r = Region.create(kubernetesProvider, "region-1", "PlacementRegion 1", "default-image");
    for (String code : azs) {
      AvailabilityZone az =
          AvailabilityZone.createOrThrow(r, code, "PlacementAZ " + code, "subnet-" + code);
      if (kubeNamespace) {
        az.updateConfig(ImmutableMap.of("KUBECONFIG", "test", "KUBENAMESPACE", "ns-" + code));
        az.save();
      }
      zones.add(az);
    }
    UniverseDefinitionTaskParams.UserIntent userIntent =
        getTestUserIntent(r, kubernetesProvider, null, 3 * numTservers, 100, 50);
    userIntent.dedicatedNodes = true;
    userIntent.replicationFactor = 3;
    userIntent.masterGFlags = new HashMap<>();
    userIntent.tserverGFlags = new HashMap<>();
    userIntent.universeName = "demo-universe";
    userIntent.ybSoftwareVersion = VERSION;
    defaultUniverse = createUniverse(defaultCustomer.getId());
    Universe.saveDetails(
        defaultUniverse.getUniverseUUID(),
        ApiUtils.mockUniverseUpdaterForK8sEdit(
            userIntent, NODE_PREFIX, true /* setMasters */, false /* updateInProgress */));
    defaultUniverse = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    defaultUniverse.updateConfig(
        ImmutableMap.of(Universe.HELM2_LEGACY, Universe.HelmLegacy.V3.toString()));
    defaultUniverse.save();
    setDumpEntitiesMock(defaultUniverse, "", false);
  }

  private MigrateKubernetesNamingStyleParams newParams() {
    MigrateKubernetesNamingStyleParams params = new MigrateKubernetesNamingStyleParams();
    params.setUniverseUUID(defaultUniverse.getUniverseUUID());
    params.expectedUniverseVersion = -1;
    return params;
  }

  private TaskInfo submit(MigrateKubernetesNamingStyleParams params) {
    try {
      TaskInfo taskInfo =
          waitForTask(commissioner.submit(TaskType.MigrateKubernetesNamingStyle, params));
      assertEquals(Failure, taskInfo.getTaskState());
      return taskInfo;
    } catch (InterruptedException e) {
      throw new RuntimeException(e);
    }
  }

  /** Retries the migration with the task params the earlier attempt saved, changed by change. */
  private TaskInfo retry(TaskInfo previous, Consumer<MigrateKubernetesNamingStyleParams> change) {
    MigrateKubernetesNamingStyleParams params =
        Json.fromJson(
            TaskInfo.getOrBadRequest(previous.getUuid()).getTaskParams(),
            MigrateKubernetesNamingStyleParams.class);
    params.setPreviousTaskUUID(previous.getUuid());
    change.accept(params);
    return submit(params);
  }

  private static List<TaskInfo> plan(TaskInfo taskInfo) {
    return taskInfo.getSubTasks().stream()
        .sorted(Comparator.comparingInt(TaskInfo::getPosition))
        .collect(Collectors.toList());
  }

  private static List<TaskInfo> subtasks(
      List<TaskInfo> plan, TaskType type, Predicate<JsonNode> paramsFilter) {
    return plan.stream()
        .filter(t -> t.getTaskType() == type && paramsFilter.test(t.getTaskParams()))
        .collect(Collectors.toList());
  }

  private static List<TaskInfo> executors(
      List<TaskInfo> plan,
      KubernetesCommandExecutor.CommandType commandType,
      Predicate<JsonNode> paramsFilter) {
    return subtasks(
        plan,
        TaskType.KubernetesCommandExecutor,
        p -> commandType.name().equals(p.path("commandType").asText()) && paramsFilter.test(p));
  }

  private static Predicate<JsonNode> newStyle(boolean newNamingStyle) {
    return p ->
        p.path("newNamingStyle").isBoolean()
            && p.path("newNamingStyle").asBoolean() == newNamingStyle;
  }

  private static List<TaskInfo> changeMasterConfigs(List<TaskInfo> plan, String opType) {
    return subtasks(
        plan, TaskType.ChangeMasterConfig, p -> opType.equals(p.path("opType").asText()));
  }

  private static JsonNode helmAZ(TaskInfo task) {
    return task.getTaskParams()
        .path("placementInfo")
        .path("cloudList")
        .get(0)
        .path("regionList")
        .get(0)
        .path("azList")
        .get(0);
  }

  private static int firstPosition(List<TaskInfo> tasks) {
    return tasks.stream().mapToInt(TaskInfo::getPosition).min().getAsInt();
  }

  private static int lastPosition(List<TaskInfo> tasks) {
    return tasks.stream().mapToInt(TaskInfo::getPosition).max().getAsInt();
  }

  private static List<TaskInfo> between(List<TaskInfo> tasks, int afterPos, int beforePos) {
    return tasks.stream()
        .filter(t -> t.getPosition() > afterPos && t.getPosition() < beforePos)
        .collect(Collectors.toList());
  }

  private static Set<String> nodeNames(List<TaskInfo> tasks) {
    return tasks.stream()
        .map(t -> t.getTaskParams().path("nodeName").asText())
        .collect(Collectors.toSet());
  }

  private static Set<String> addressSet(String list) {
    return Arrays.stream(list.split(",")).filter(a -> !a.isEmpty()).collect(Collectors.toSet());
  }

  private String masterAddresses(boolean newNamingStyle) {
    PlacementInfo pi =
        Json.fromJson(
            Json.toJson(defaultUniverse.getUniverseDetails().getPrimaryCluster().placementInfo),
            PlacementInfo.class);
    if (newNamingStyle) {
      pi.azStream()
          .forEach(
              az -> {
                az.masterStsIndex++;
                az.tsStsIndex++;
              });
    }
    return KubernetesUtil.computeMasterAddresses(
        pi,
        PlacementInfoUtil.getNumMasterPerAZ(pi),
        NODE_PREFIX,
        defaultUniverse.getName(),
        kubernetesProvider,
        defaultUniverse.getUniverseDetails().communicationPorts.masterRpcPort,
        newNamingStyle);
  }

  @Test
  public void testMastersMoveIntoNewReleasesBeforeTservers() {
    setupUniverse(1);
    // The install fails, so let the plan reach it: everything is planned up front.
    List<TaskInfo> plan = plan(submit(newParams()));

    // Every AZ gets a new-style release at the next StatefulSet index, with its master only. No
    // master list: the new masters join the existing universe.
    List<TaskInfo> installs = executors(plan, HELM_INSTALL, p -> true);
    assertEquals(3, installs.size());
    for (TaskInfo t : installs) {
      assertTrue(newStyle(true).test(t.getTaskParams()));
      assertEquals("", t.getTaskParams().path("masterAddresses").asText());
      JsonNode az = helmAZ(t);
      assertEquals(1, az.path("masterStsIndex").asInt());
      assertEquals(1, az.path("tsStsIndex").asInt());
      assertEquals(1, az.path("replicationFactor").asInt());
      assertEquals(0, az.path("numNodesInAZ").asInt());
    }

    List<TaskInfo> adds = changeMasterConfigs(plan, "AddMaster");
    List<TaskInfo> removes = changeMasterConfigs(plan, "RemoveMaster");
    assertEquals(
        ImmutableSet.of("yb-master-1-0_az-1", "yb-master-1-0_az-2", "yb-master-1-0_az-3"),
        nodeNames(adds));
    assertEquals(
        ImmutableSet.of("yb-master-0_az-1", "yb-master-0_az-2", "yb-master-0_az-3"),
        nodeNames(removes));
    assertTrue(lastPosition(installs) < firstPosition(adds));
    assertTrue(lastPosition(adds) < firstPosition(removes));

    // Before the adds, every old and new release renders the old and new masters, and after the
    // removes the new ones, without restarting a pod.
    String oldMasters = masterAddresses(false);
    String newMasters = masterAddresses(true);
    List<TaskInfo> helm = executors(plan, HELM_UPGRADE, p -> true);
    List<TaskInfo> beforeAdds = between(helm, lastPosition(installs), firstPosition(adds));
    assertEquals(6, beforeAdds.size());
    Set<String> bothMasters = addressSet(oldMasters);
    bothMasters.addAll(addressSet(newMasters));
    for (TaskInfo t : beforeAdds) {
      assertEquals(bothMasters, addressSet(t.getTaskParams().path("masterAddresses").asText()));
      assertTrue(t.getTaskParams().path("usePreviousGflagsChecksum").asBoolean());
      JsonNode az = helmAZ(t);
      assertEquals(
          az.path("replicationFactor").asInt(), t.getTaskParams().path("masterPartition").asInt());
      assertEquals(
          az.path("numNodesInAZ").asInt(), t.getTaskParams().path("tserverPartition").asInt());
    }
    assertEquals(
        3, beforeAdds.stream().filter(t -> newStyle(true).test(t.getTaskParams())).count());

    List<TaskInfo> afterRemoves = between(helm, lastPosition(removes), Integer.MAX_VALUE);
    for (TaskInfo t : afterRemoves) {
      assertEquals(newMasters, t.getTaskParams().path("masterAddresses").asText());
    }
    // Then the old releases' masters scale to 0, before any tserver moves.
    List<TaskInfo> oldMastersRemoved =
        afterRemoves.stream()
            .filter(t -> newStyle(false).test(t.getTaskParams()))
            .filter(t -> helmAZ(t).path("replicationFactor").asInt() == 0)
            .filter(t -> helmAZ(t).path("numNodesInAZ").asInt() == 1)
            .collect(Collectors.toList());
    assertEquals(3, oldMastersRemoved.size());
    List<TaskInfo> tserverAdds =
        afterRemoves.stream()
            .filter(t -> newStyle(true).test(t.getTaskParams()))
            .filter(t -> helmAZ(t).path("numNodesInAZ").asInt() == 1)
            .collect(Collectors.toList());
    assertEquals(3, tserverAdds.size());
    assertTrue(lastPosition(oldMastersRemoved) < firstPosition(tserverAdds));
    for (TaskInfo t : tserverAdds) {
      // The master keeps its revision, and the new tserver is above the partition.
      assertEquals(1, t.getTaskParams().path("masterPartition").asInt());
      assertEquals(0, t.getTaskParams().path("tserverPartition").asInt());
    }

    // The POD_INFOs during the move list both releases' pods.
    int switchPosition = firstPosition(subtasks(plan, TaskType.UpdateUniverseFields, p -> true));
    List<TaskInfo> movePodInfos = between(executors(plan, POD_INFO, p -> true), -1, switchPosition);
    assertFalse(movePodInfos.isEmpty());
    for (TaskInfo t : movePodInfos) {
      assertTrue(t.getTaskParams().path("podInfoBothNamingStyles").asBoolean());
    }
  }

  @Test
  public void testTserversMoveInBatchesThenOldReleasesGo() {
    setupUniverse(2);
    factory
        .forUniverse(defaultUniverse)
        .setValue(UniverseConfKeys.k8sNamingStyleMigrationDnsWait.getKey(), "1m");
    MigrateKubernetesNamingStyleParams params = newParams();
    params.batchSize = 1;
    List<TaskInfo> plan = plan(submit(params));

    List<TaskInfo> helm = executors(plan, HELM_UPGRADE, p -> true);
    List<TaskInfo> newTserverAdds =
        helm.stream()
            .filter(t -> newStyle(true).test(t.getTaskParams()))
            .filter(t -> helmAZ(t).path("numNodesInAZ").asInt() > 0)
            .collect(Collectors.toList());
    List<TaskInfo> oldTserverRemoves =
        helm.stream()
            .filter(t -> newStyle(false).test(t.getTaskParams()))
            .filter(t -> helmAZ(t).path("replicationFactor").asInt() == 0)
            .filter(t -> helmAZ(t).path("numNodesInAZ").asInt() < 2)
            .collect(Collectors.toList());
    // Two batches of one tserver per AZ.
    assertEquals(6, newTserverAdds.size());
    assertEquals(6, oldTserverRemoves.size());
    assertEquals(
        2, newTserverAdds.stream().map(TaskInfo::getPosition).collect(Collectors.toSet()).size());

    // In each batch the new pods serve, clients get time to look up the addresses again, the old
    // pods' data moves, and only then do the old pods go.
    List<TaskInfo> blacklists = subtasks(plan, TaskType.UpdatePlacementInfo, p -> true);
    List<TaskInfo> batchRecords = subtasks(plan, TaskType.UpdateParentTaskParams, p -> true);
    int firstOldRemove = firstPosition(oldTserverRemoves);
    assertTrue(firstPosition(newTserverAdds) < firstPosition(blacklists));
    assertFalse(
        between(
                subtasks(plan, TaskType.WaitForDuration, p -> true),
                firstPosition(newTserverAdds),
                firstPosition(blacklists))
            .isEmpty());
    assertTrue(firstPosition(blacklists) < firstOldRemove);
    assertFalse(between(batchRecords, firstOldRemove, Integer.MAX_VALUE).isEmpty());

    // The old releases go with their volumes and namespaces once every tserver has moved, and the
    // old tservers leave the blacklist by the addresses they had.
    List<TaskInfo> blacklistClears =
        subtasks(plan, TaskType.ModifyBlackList, p -> p.path("removeNodes").size() > 0);
    assertEquals(1, blacklistClears.size());
    JsonNode removed = blacklistClears.get(0).getTaskParams().path("removeNodes");
    assertEquals(6, removed.size());
    for (JsonNode node : removed) {
      String ip = node.path("cloudInfo").path("private_ip").asText();
      assertTrue(ip, ip.startsWith("yb-tserver-") && ip.contains(".yb-tservers.demo-universe-az-"));
    }
    for (KubernetesCommandExecutor.CommandType type :
        Arrays.asList(HELM_DELETE, VOLUME_DELETE, NAMESPACE_DELETE)) {
      List<TaskInfo> deletes = executors(plan, type, p -> true);
      assertEquals(type.name(), 3, deletes.size());
      for (TaskInfo t : deletes) {
        assertTrue(newStyle(false).test(t.getTaskParams()));
        assertTrue(t.getPosition() > lastPosition(oldTserverRemoves));
      }
    }

    // Then one update switches the universe to the new style and placement.
    List<TaskInfo> switches = subtasks(plan, TaskType.UpdateUniverseFields, p -> true);
    assertEquals(1, switches.size());
    assertTrue(
        switches.get(0).getPosition() > lastPosition(executors(plan, NAMESPACE_DELETE, p -> true)));
    List<TaskInfo> finalPodInfos =
        between(
            executors(plan, POD_INFO, p -> true), switches.get(0).getPosition(), Integer.MAX_VALUE);
    assertEquals(1, finalPodInfos.size());
    assertFalse(finalPodInfos.get(0).getTaskParams().path("podInfoBothNamingStyles").asBoolean());
    assertTrue(newStyle(true).test(finalPodInfos.get(0).getTaskParams()));
  }

  @Test
  public void testSharedNamespaceIsLeftAlone() {
    setupUniverse(1, true /* kubeNamespace */);
    List<TaskInfo> plan = plan(submit(newParams()));

    // YBA did not create the namespaces, so it leaves them.
    assertTrue(
        executors(plan, KubernetesCommandExecutor.CommandType.CREATE_NAMESPACE, p -> true)
            .isEmpty());
    assertTrue(executors(plan, NAMESPACE_DELETE, p -> true).isEmpty());
  }

  // On a single-AZ provider the old style's namespace has no AZ suffix, so the new release goes
  // into
  // it too: deleting it would delete the migrated pods.
  @Test
  public void testSingleAZNamespaceIsKept() {
    setupUniverse(1, false /* kubeNamespace */, ImmutableSet.of("az-1"));
    List<TaskInfo> plan = plan(submit(newParams()));

    assertEquals(1, executors(plan, HELM_DELETE, p -> true).size());
    assertTrue(executors(plan, NAMESPACE_DELETE, p -> true).isEmpty());
  }

  @Test
  public void testRetryResumesWithTheTserverBatchAfterTheLastOneDone() {
    setupUniverse(2);
    MigrateKubernetesNamingStyleParams params = newParams();
    params.batchSize = 1;
    TaskInfo first = submit(params);
    TaskInfo retry =
        retry(
            first,
            p -> {
              p.getPrimaryCluster().setMasterMoveStage(MasterMoveStage.MASTERS_SETTLED);
              p.getPrimaryCluster().setCurrentTsFullMoveBatchIndex(0);
            });
    List<TaskInfo> plan = plan(retry);

    assertTrue(executors(plan, HELM_INSTALL, p -> true).isEmpty());
    assertTrue(subtasks(plan, TaskType.ChangeMasterConfig, p -> true).isEmpty());
    List<TaskInfo> newTserverAdds =
        executors(plan, HELM_UPGRADE, newStyle(true)).stream()
            .filter(t -> helmAZ(t).path("numNodesInAZ").asInt() > 0)
            .collect(Collectors.toList());
    // Only the second batch: the new releases grow to two tservers, the first one kept.
    assertEquals(3, newTserverAdds.size());
    for (TaskInfo t : newTserverAdds) {
      assertEquals(2, helmAZ(t).path("numNodesInAZ").asInt());
      assertEquals(1, t.getTaskParams().path("tserverPartition").asInt());
    }
  }

  @Test
  public void testRetryAfterTheSwitchOnlyFinishes() {
    setupUniverse(1);
    TaskInfo first = submit(newParams());
    Universe.saveDetails(
        defaultUniverse.getUniverseUUID(),
        u -> u.getUniverseDetails().useNewHelmNamingStyle = true);
    when(mockKubernetesManager.getPodInfos(any(), any(), any()))
        .thenThrow(new RuntimeException("stop after planning"));
    List<TaskInfo> plan = plan(retry(first, p -> {}));

    assertTrue(executors(plan, HELM_INSTALL, p -> true).isEmpty());
    assertTrue(executors(plan, HELM_UPGRADE, p -> true).isEmpty());
    assertTrue(executors(plan, HELM_DELETE, p -> true).isEmpty());
    assertTrue(subtasks(plan, TaskType.UpdateUniverseFields, p -> true).isEmpty());
    assertFalse(executors(plan, POD_INFO, p -> true).isEmpty());
    assertFalse(subtasks(plan, TaskType.PodDisruptionBudgetPolicy, p -> true).isEmpty());
  }

  /**
   * A fake cluster: each helm install or upgrade sets its release's pods from the overrides, as the
   * chart does, a delete drops them, and the pod listings return them. Pods are keyed by namespace
   * and release, as the new releases of all AZs share one namespace. Each AZ starts with its old
   * release's master and tserver. Returns the pods.
   */
  private Map<String, List<String>> fakeK8sCluster() {
    Map<String, List<String>> releasePods = new ConcurrentHashMap<>();
    for (String az : AZS) {
      String release = NODE_PREFIX + "-" + az;
      releasePods.put(release + "/" + release, ImmutableList.of("yb-master-0", "yb-tserver-0"));
    }
    BiFunction<Integer, Integer, Answer<Void>> applyOverrides =
        (releaseArg, nsArg) ->
            inv -> {
              Map<String, Object> overrides;
              try (InputStream is = new FileInputStream(inv.<String>getArgument(nsArg + 1))) {
                overrides = new Yaml().loadAs(is, Map.class);
              }
              String release = inv.getArgument(releaseArg);
              releasePods.put(
                  inv.getArgument(nsArg) + "/" + release, chartPods(release, overrides));
              return null;
            };
    doAnswer(applyOverrides.apply(4, 5))
        .when(mockKubernetesManager)
        .helmInstall(any(), any(), any(), any(), any(), any(), any(), isNull(), eq(true));
    doAnswer(applyOverrides.apply(3, 4))
        .when(mockKubernetesManager)
        .helmUpgrade(any(), any(), any(), any(), any(), any(), any(), eq(true));
    doAnswer(
            inv -> {
              releasePods.remove(inv.getArgument(2) + "/" + inv.getArgument(1));
              return null;
            })
        .when(mockKubernetesManager)
        .helmDelete(any(), any(), any());
    when(mockKubernetesManager.getPodInfos(any(), any(), any()))
        .thenAnswer(
            inv -> {
              String ns = inv.getArgument(2);
              String pods =
                  releasePods.getOrDefault(ns + "/" + inv.getArgument(1), List.of()).stream()
                      .map(
                          hostname ->
                              String.format(
                                  "{\"status\": {\"startTime\": \"1234\", \"phase\": \"Running\","
                                      + " \"podIP\": \"192.0.2.1\"}, \"spec\": {\"hostname\":"
                                      + " \"%s\"}, \"metadata\": {\"namespace\": \"%s\"}}",
                                  hostname, ns))
                      .collect(Collectors.joining(","));
              return TestUtils.deserialize("{\"items\": [" + pods + "]}", PodList.class).getItems();
            });
    return releasePods;
  }

  /** The chart's pods: a new-style release prefixes them with its name. */
  @SuppressWarnings("unchecked")
  private static List<String> chartPods(String release, Map<String, Object> overrides) {
    boolean newNamingStyle = Boolean.FALSE.equals(overrides.get("oldNamingStyle"));
    Map<String, Object> replicas =
        (Map<String, Object>) overrides.getOrDefault("replicas", Map.of());
    Map<String, Object> stsIndex =
        (Map<String, Object>) overrides.getOrDefault("stsIndex", Map.of());
    List<String> pods = new ArrayList<>();
    for (String server : List.of("master", "tserver")) {
      Map<String, Object> serverIndex =
          (Map<String, Object>) stsIndex.getOrDefault(server, Map.of());
      int index = ((Number) serverIndex.getOrDefault("start", 0)).intValue();
      int count = ((Number) replicas.getOrDefault(server, 0)).intValue();
      for (int i = 0; i < count; i++) {
        pods.add(
            String.format(
                "%syb-%s%s-%d",
                newNamingStyle ? release + "-" : "", server, index > 0 ? "-" + index : "", i));
      }
    }
    return pods;
  }

  /**
   * A fake master quorum that follows the config changes. It is seeded on the first change with the
   * old masters, which by then carry their POD_INFO addresses. Returns the voters.
   */
  private Map<String, Integer> fakeMasterQuorum() throws Exception {
    Map<String, Integer> voters = Collections.synchronizedMap(new LinkedHashMap<>());
    UUID universeUUID = defaultUniverse.getUniverseUUID();
    when(mockClient.changeMasterConfig(any(), anyInt(), anyBoolean(), anyBoolean(), any()))
        .thenAnswer(
            inv -> {
              if (voters.isEmpty()) {
                Universe.getOrBadRequest(universeUUID).getMasters().stream()
                    .filter(n -> n.nodeName.startsWith("yb-master-0_"))
                    .forEach(n -> voters.put(n.cloudInfo.private_ip, n.masterRpcPort));
              }
              if (inv.<Boolean>getArgument(2)) {
                voters.put(inv.getArgument(0), inv.getArgument(1));
              } else {
                voters.remove(inv.<String>getArgument(0));
              }
              return null;
            });
    when(mockClient.listMasterRaftPeers())
        .thenAnswer(
            inv -> {
              List<PeerInfo> peers = new ArrayList<>();
              synchronized (voters) {
                voters.forEach(
                    (host, port) -> {
                      PeerInfo peer = new PeerInfo();
                      peer.setLastKnownPrivateIps(
                          ImmutableList.of(HostAndPort.fromParts(host, port)));
                      peers.add(peer);
                    });
              }
              ListMasterRaftPeersResponse response = mock(ListMasterRaftPeersResponse.class);
              when(response.getPeersList()).thenReturn(peers);
              return response;
            });
    when(mockClient.getLeaderMasterHostAndPort())
        .thenAnswer(
            inv -> {
              synchronized (voters) {
                if (!voters.isEmpty()) {
                  Map.Entry<String, Integer> leader = voters.entrySet().iterator().next();
                  return HostAndPort.fromParts(leader.getKey(), leader.getValue());
                }
              }
              NodeDetails master = Universe.getOrBadRequest(universeUUID).getMasters().get(0);
              return HostAndPort.fromParts(master.cloudInfo.private_ip, master.masterRpcPort);
            });
    when(mockClient.waitForMaster(any(), anyLong())).thenReturn(true);
    when(mockClient.waitForServer(any(), anyLong())).thenReturn(true);
    when(mockClient.setFlag(any(), any(), any(), anyBoolean())).thenReturn(true);
    when(mockYBClient.getClientWithConfig(any())).thenReturn(mockClient);
    return voters;
  }

  // Aborting before each subtask in turn and retrying, against the fake cluster and master quorum:
  // no retry skips a step an earlier attempt had not done, and the last one finishes the migration.
  @Test
  public void testRetries() throws Exception {
    setupUniverse(1);
    factory.globalRuntimeConf().setValue("yb.kubernetes.wait_for_gflag_sync_sec", "0");
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
    factory
        .forUniverse(defaultUniverse)
        .setValue(UniverseConfKeys.k8sNamingStyleMigrationDnsWait.getKey(), "0s");
    Map<String, List<String>> releasePods = fakeK8sCluster();
    Map<String, Integer> voters = fakeMasterQuorum();
    when(mockClient.changeMasterClusterConfig(any()))
        .thenReturn(new ChangeMasterClusterConfigResponse(0, "", null));
    when(mockClient.getLoadMoveCompletion())
        .thenReturn(new GetLoadMovePercentResponse(0, "", 100.0, 0, 0, null));
    mockWaits(mockClient, 3);

    verifyTaskRetries(
        defaultCustomer,
        CustomerTask.TaskType.MigrateKubernetesNamingStyle,
        CustomerTask.TargetType.Universe,
        defaultUniverse.getUniverseUUID(),
        TaskType.MigrateKubernetesNamingStyle,
        newParams());

    Universe universe = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    UniverseDefinitionTaskParams details = universe.getUniverseDetails();
    assertTrue(details.useNewHelmNamingStyle);
    Set<String> newNodes = new HashSet<>();
    for (String az : AZS) {
      newNodes.add("yb-master-1-0_" + az);
      newNodes.add("yb-tserver-1-0_" + az);
    }
    assertEquals(
        newNodes, details.nodeDetailsSet.stream().map(n -> n.nodeName).collect(Collectors.toSet()));
    // Only the new releases are left, in the new namespace, and only their masters vote.
    assertEquals(3, releasePods.size());
    releasePods.keySet().forEach(k -> assertTrue(k, k.startsWith(NODE_PREFIX + "/")));
    assertEquals(
        universe.getMasters().stream().map(n -> n.cloudInfo.private_ip).collect(Collectors.toSet()),
        voters.keySet());
  }

  @Test
  public void testVerifyParams() {
    setupUniverse(1);
    newParams().verifyParams(defaultUniverse, true);

    MigrateKubernetesNamingStyleParams negativeBatch = newParams();
    negativeBatch.batchSize = -1;
    assertThrows(
        PlatformServiceException.class, () -> negativeBatch.verifyParams(defaultUniverse, true));

    Universe oldVersion =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u ->
                u.getUniverseDetails().getPrimaryCluster().userIntent.ybSoftwareVersion =
                    "2026.2.1.0-b1");
    assertThrows(PlatformServiceException.class, () -> newParams().verifyParams(oldVersion, true));
    // A retry finishes what the first attempt started.
    newParams().verifyParams(oldVersion, false);

    Universe newStyle =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> {
              u.getUniverseDetails().getPrimaryCluster().userIntent.ybSoftwareVersion = VERSION;
              u.getUniverseDetails().useNewHelmNamingStyle = true;
            });
    assertThrows(PlatformServiceException.class, () -> newParams().verifyParams(newStyle, true));

    Universe paused =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> {
              u.getUniverseDetails().useNewHelmNamingStyle = false;
              u.getUniverseDetails().universePaused = true;
            });
    assertThrows(PlatformServiceException.class, () -> newParams().verifyParams(paused, true));
  }
}
