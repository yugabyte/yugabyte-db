// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks.upgrade;

import static com.yugabyte.yw.models.TaskInfo.State.Success;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertThat;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyBoolean;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.ArgumentMatchers.isNull;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.times;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;

import com.fasterxml.jackson.databind.JsonNode;
import com.google.common.collect.ImmutableList;
import com.google.common.collect.ImmutableMap;
import com.yugabyte.yw.commissioner.tasks.UniverseTaskBase.ServerType;
import com.yugabyte.yw.commissioner.tasks.subtasks.KubernetesCommandExecutor;
import com.yugabyte.yw.commissioner.tasks.subtasks.KubernetesWaitForPod;
import com.yugabyte.yw.common.RegexMatcher;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.common.gflags.SpecificGFlags;
import com.yugabyte.yw.forms.KubernetesGFlagsUpgradeParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UpgradeTaskParams.UpgradeOption;
import com.yugabyte.yw.models.CustomerTask;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.TaskType;
import java.util.Comparator;
import java.util.List;
import java.util.Map;
import java.util.UUID;
import java.util.stream.Collectors;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.mockito.ArgumentCaptor;
import org.mockito.junit.MockitoJUnitRunner;
import play.libs.Json;

@RunWith(MockitoJUnitRunner.class)
public class GFlagsKubernetesUpgradeTest extends KubernetesUpgradeTaskTest {

  private GFlagsKubernetesUpgrade gFlagsKubernetesUpgrade;

  private static final List<TaskType> UPGRADE_TASK_SEQUENCE =
      ImmutableList.of(
          TaskType.CheckNodesAreSafeToTakeDown,
          TaskType.UpdateConsistencyCheck,
          TaskType.FreezeUniverse,
          TaskType.KubernetesCommandExecutor,
          TaskType.MasterLeaderStepdown,
          TaskType.CheckNodesAreSafeToTakeDown,
          TaskType.KubernetesCommandExecutor,
          TaskType.KubernetesWaitForPod,
          TaskType.WaitForServer,
          TaskType.WaitForServerReady,
          TaskType.WaitStartingFromTime,
          TaskType.CheckFollowerLag,
          TaskType.MasterLeaderStepdown,
          TaskType.CheckNodesAreSafeToTakeDown,
          TaskType.KubernetesCommandExecutor,
          TaskType.KubernetesWaitForPod,
          TaskType.WaitForServer,
          TaskType.WaitForServerReady,
          TaskType.WaitStartingFromTime,
          TaskType.CheckFollowerLag,
          TaskType.MasterLeaderStepdown,
          TaskType.CheckNodesAreSafeToTakeDown,
          TaskType.KubernetesCommandExecutor,
          TaskType.KubernetesWaitForPod,
          TaskType.WaitForServer,
          TaskType.WaitForServerReady,
          TaskType.WaitStartingFromTime,
          TaskType.CheckFollowerLag,
          TaskType.ModifyBlackList,
          TaskType.CheckUnderReplicatedTablets,
          TaskType.CheckNodesAreSafeToTakeDown,
          TaskType.ModifyBlackList,
          TaskType.WaitForLeaderBlacklistCompletion,
          TaskType.KubernetesCommandExecutor,
          TaskType.KubernetesWaitForPod,
          TaskType.WaitForServer,
          TaskType.WaitForServerReady,
          TaskType.WaitStartingFromTime,
          TaskType.ModifyBlackList,
          TaskType.CheckFollowerLag,
          TaskType.CheckUnderReplicatedTablets,
          TaskType.CheckNodesAreSafeToTakeDown,
          TaskType.ModifyBlackList,
          TaskType.WaitForLeaderBlacklistCompletion,
          TaskType.KubernetesCommandExecutor,
          TaskType.KubernetesWaitForPod,
          TaskType.WaitForServer,
          TaskType.WaitForServerReady,
          TaskType.WaitStartingFromTime,
          TaskType.ModifyBlackList,
          TaskType.CheckFollowerLag,
          TaskType.CheckUnderReplicatedTablets,
          TaskType.CheckNodesAreSafeToTakeDown,
          TaskType.ModifyBlackList,
          TaskType.WaitForLeaderBlacklistCompletion,
          TaskType.KubernetesCommandExecutor,
          TaskType.KubernetesWaitForPod,
          TaskType.WaitForServer,
          TaskType.WaitForServerReady,
          TaskType.WaitStartingFromTime,
          TaskType.ModifyBlackList,
          TaskType.CheckFollowerLag,
          TaskType.LoadBalancerStateChange,
          TaskType.UpdateUniverseFields,
          TaskType.SwamperTargetsFileUpdate,
          TaskType.InstallingThirdPartySoftware,
          TaskType.UpdateAndPersistGFlags,
          TaskType.UniverseUpdateSucceeded,
          TaskType.ModifyBlackList);

  @Before
  public void setUp() {
    super.setUp();
    setUnderReplicatedTabletsMock();
    setFollowerLagMock();
    this.gFlagsKubernetesUpgrade =
        new GFlagsKubernetesUpgrade(
            mockBaseTaskDependencies, null, mockOperatorStatusUpdaterFactory, null, null, null);
  }

  private TaskInfo submitTask(KubernetesGFlagsUpgradeParams taskParams) {
    return submitTask(taskParams, TaskType.GFlagsKubernetesUpgrade, commissioner);
  }

  private static List<JsonNode> createUpgradeResult(boolean isSingleAZ) {
    String namespace = isSingleAZ ? "demo-universe" : "demo-universe-az-2";
    return ImmutableList.of(
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(
            ImmutableMap.of("commandType", KubernetesCommandExecutor.CommandType.POD_INFO.name())),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(
            ImmutableMap.of(
                "commandType", KubernetesCommandExecutor.CommandType.HELM_UPGRADE.name())),
        Json.toJson(
            ImmutableMap.of("commandType", KubernetesWaitForPod.CommandType.WAIT_FOR_POD.name())),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(
            ImmutableMap.of(
                "commandType", KubernetesCommandExecutor.CommandType.HELM_UPGRADE.name())),
        Json.toJson(
            ImmutableMap.of("commandType", KubernetesWaitForPod.CommandType.WAIT_FOR_POD.name())),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(
            ImmutableMap.of(
                "commandType", KubernetesCommandExecutor.CommandType.HELM_UPGRADE.name())),
        Json.toJson(
            ImmutableMap.of("commandType", KubernetesWaitForPod.CommandType.WAIT_FOR_POD.name())),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(
            ImmutableMap.of(
                "commandType",
                KubernetesCommandExecutor.CommandType.HELM_UPGRADE.name(),
                "namespace",
                namespace)),
        Json.toJson(
            ImmutableMap.of("commandType", KubernetesWaitForPod.CommandType.WAIT_FOR_POD.name())),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(
            ImmutableMap.of(
                "commandType", KubernetesCommandExecutor.CommandType.HELM_UPGRADE.name())),
        Json.toJson(
            ImmutableMap.of("commandType", KubernetesWaitForPod.CommandType.WAIT_FOR_POD.name())),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(
            ImmutableMap.of(
                "commandType", KubernetesCommandExecutor.CommandType.HELM_UPGRADE.name())),
        Json.toJson(
            ImmutableMap.of("commandType", KubernetesWaitForPod.CommandType.WAIT_FOR_POD.name())),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(
            ImmutableMap.of(
                "masterGFlags", Json.parse("{\"master-flag\":\"m1\"}"),
                "tserverGFlags", Json.parse("{\"tserver-flag\":\"t1\"}"))),
        Json.toJson(ImmutableMap.of()),
        Json.toJson(ImmutableMap.of()));
  }

  @Test
  public void testGFlagUpgradeSingleAZ() {
    setupUniverseSingleAZ(false, false);
    gFlagsKubernetesUpgrade.setUserTaskUUID(UUID.randomUUID());

    ArgumentCaptor<String> expectedYbSoftwareVersion = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<String> expectedNodePrefix = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<String> expectedNamespace = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<String> expectedOverrideFile = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<String> expectedPodName = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<Map<String, String>> expectedConfig = ArgumentCaptor.forClass(Map.class);
    ArgumentCaptor<UUID> expectedUniverseUUID = ArgumentCaptor.forClass(UUID.class);

    String overrideFileRegex = "(.*)" + defaultUniverse.getUniverseUUID() + "(.*).yml";

    KubernetesGFlagsUpgradeParams taskParams = new KubernetesGFlagsUpgradeParams();
    taskParams.masterGFlags = ImmutableMap.of("master-flag", "m1");
    taskParams.tserverGFlags = ImmutableMap.of("tserver-flag", "t1");
    TaskInfo taskInfo = submitTask(taskParams);

    verify(mockKubernetesManager, times(6))
        .helmUpgrade(
            expectedUniverseUUID.capture(),
            expectedYbSoftwareVersion.capture(),
            expectedConfig.capture(),
            expectedNodePrefix.capture(),
            expectedNamespace.capture(),
            expectedOverrideFile.capture(),
            isNull(),
            eq(true));
    verify(mockKubernetesManager, times(6))
        .getPodObject(
            expectedConfig.capture(), expectedNodePrefix.capture(), expectedPodName.capture());
    verify(mockKubernetesManager, times(1))
        .getPodInfos(
            expectedConfig.capture(), expectedNodePrefix.capture(), expectedNamespace.capture());

    assertEquals(YB_SOFTWARE_VERSION_OLD, expectedYbSoftwareVersion.getValue());
    assertEquals(config, expectedConfig.getValue());
    assertEquals(NODE_PREFIX, expectedNodePrefix.getValue());
    assertEquals(NODE_PREFIX, expectedNamespace.getValue());
    assertThat(expectedOverrideFile.getValue(), RegexMatcher.matchesRegex(overrideFileRegex));

    List<TaskInfo> subTasks = taskInfo.getSubTasks();
    Map<Integer, List<TaskInfo>> subTasksByPosition =
        subTasks.stream().collect(Collectors.groupingBy(TaskInfo::getPosition));
    assertTaskSequence(subTasksByPosition, UPGRADE_TASK_SEQUENCE, createUpgradeResult(true));
    assertEquals(Success, taskInfo.getTaskState());
  }

  private TaskInfo submitMasterAndTserverGFlags() {
    KubernetesGFlagsUpgradeParams taskParams = new KubernetesGFlagsUpgradeParams();
    taskParams.masterGFlags = ImmutableMap.of("master-flag", "m1");
    taskParams.tserverGFlags = ImmutableMap.of("tserver-flag", "t1");
    TaskInfo taskInfo = submitTask(taskParams);
    assertEquals(Success, taskInfo.getTaskState());
    return taskInfo;
  }

  @Test
  public void testGFlagUpgradeStepsDownMasterLeaderBeforeItsPod() throws Exception {
    setupUniverseSingleAZ(true /* setMasters */, true /* mockGetLeaderMaster */);
    TaskInfo taskInfo = submitMasterAndTserverGFlags();
    List<String> stepdownNodes =
        taskInfo.getSubTasks().stream()
            .filter(t -> t.getTaskType() == TaskType.MasterLeaderStepdown)
            .sorted(Comparator.comparing(TaskInfo::getPosition))
            .map(t -> t.getTaskParams().get("nodeName").asText())
            .collect(Collectors.toList());
    assertEquals(List.of("yb-master-2", "yb-master-1", "yb-master-0"), stepdownNodes);
    // Only the pod hosting the leader (yb-master-0) steps it down.
    verify(mockClient, times(1)).masterLeaderStepDown();
  }

  @Test
  public void testGFlagUpgradeWithoutMasterLeaderStepdown() throws Exception {
    setupUniverseSingleAZ(true /* setMasters */, true /* mockGetLeaderMaster */);
    factory
        .forUniverse(defaultUniverse)
        .setValue(UniverseConfKeys.ybUpgradeStepDownMasterLeader.getKey(), "false");
    TaskInfo taskInfo = submitMasterAndTserverGFlags();
    assertTrue(
        taskInfo.getSubTasks().stream()
            .noneMatch(t -> t.getTaskType() == TaskType.MasterLeaderStepdown));
    verify(mockClient, never()).masterLeaderStepDown();
  }

  @Test
  public void testGFlagUpgradeSavesReadReplicaGFlags() throws Exception {
    setupUniverseSingleAZ(false, false);
    addReadReplicaCluster();
    // The read replica node is a YSQL server: WaitForServer(YSQLSERVER) queries it.
    when(mockYsqlQueryExecutor.executeQueryInNodeShell(
            any(), any(), any(), anyBoolean(), anyBoolean()))
        .thenReturn(Json.newObject());
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> {
              UniverseDefinitionTaskParams details = u.getUniverseDetails();
              details.getPrimaryCluster().userIntent.specificGFlags =
                  SpecificGFlags.construct(Map.of(), Map.of());
              details.getReadOnlyClusters().get(0).userIntent.specificGFlags =
                  SpecificGFlags.constructInherited();
              u.setUniverseDetails(details);
            });

    KubernetesGFlagsUpgradeParams taskParams = new KubernetesGFlagsUpgradeParams();
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    taskParams.clusters = defaultUniverse.getUniverseDetails().clusters;
    taskParams.getReadOnlyClusters().get(0).userIntent.specificGFlags =
        SpecificGFlags.construct(Map.of(), Map.of("tserver-flag", "t1"));
    taskParams.nodePrefix = NODE_PREFIX;
    // Adding the read replica bumped the universe version past what submitTask expects.
    taskParams.expectedUniverseVersion = -1;
    taskParams.sleepAfterMasterRestartMillis = 5;
    taskParams.sleepAfterTServerRestartMillis = 5;
    TaskInfo taskInfo =
        waitForTask(commissioner.submit(TaskType.GFlagsKubernetesUpgrade, taskParams));

    assertEquals(taskInfo.getErrorMessage(), Success, taskInfo.getTaskState());
    SpecificGFlags readReplicaGFlags =
        Universe.getOrBadRequest(defaultUniverse.getUniverseUUID())
            .getUniverseDetails()
            .getReadOnlyClusters()
            .get(0)
            .userIntent
            .specificGFlags;
    assertFalse(readReplicaGFlags.isInheritFromPrimary());
    assertEquals(
        Map.of("tserver-flag", "t1"), readReplicaGFlags.getGFlags(null, ServerType.TSERVER));
  }

  // Every pod rolled onto the new template, so the sidecar's TLS is recorded as rendered: off
  // without node-to-node encryption.
  @Test
  public void testGFlagUpgradeRecordsSidecarTls() {
    setupUniverseSingleAZ(false, false);
    recordNodeExporterHttps();
    gFlagsKubernetesUpgrade.setUserTaskUUID(UUID.randomUUID());
    KubernetesGFlagsUpgradeParams taskParams = new KubernetesGFlagsUpgradeParams();
    taskParams.masterGFlags = ImmutableMap.of("master-flag", "m1");
    taskParams.tserverGFlags = ImmutableMap.of("tserver-flag", "t1");
    TaskInfo taskInfo = submitTask(taskParams);
    assertEquals(Success, taskInfo.getTaskState());
    assertFalse(isNodeExporterHttpsRecorded());
  }

  @Test
  public void testGflagsUpgradeRetries() {
    setupUniverseMultiAZ(false, false);
    gFlagsKubernetesUpgrade.setUserTaskUUID(UUID.randomUUID());
    KubernetesGFlagsUpgradeParams taskParams = new KubernetesGFlagsUpgradeParams();
    taskParams.masterGFlags = ImmutableMap.of("master-flag", "m1");
    taskParams.tserverGFlags = ImmutableMap.of("tserver-flag", "t1");
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    taskParams.expectedUniverseVersion = 2;
    taskParams.sleepAfterMasterRestartMillis = 0;
    taskParams.sleepAfterTServerRestartMillis = 0;
    super.verifyTaskRetries(
        defaultCustomer,
        CustomerTask.TaskType.GFlagsUpgrade,
        CustomerTask.TargetType.Universe,
        defaultUniverse.getUniverseUUID(),
        TaskType.GFlagsKubernetesUpgrade,
        taskParams);
    checkUniverseNodesStates(taskParams.getUniverseUUID());
  }

  @Test
  public void testValidateGFlagsSkippedOnRetry() {
    setupUniverseSingleAZ(false, false);
    Universe.saveDetails(
        defaultUniverse.getUniverseUUID(),
        universe ->
            universe.getUniverseDetails().getPrimaryCluster().userIntent.ybSoftwareVersion =
                "2024.2.0.0-b1");
    defaultUniverse = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());

    KubernetesGFlagsUpgradeParams firstTry = newK8sGFlagsPrecheckParams();
    TaskInfo firstInfo = submitTask(firstTry);
    assertEquals(Success, firstInfo.getTaskState());
    assertTrue(
        firstInfo.getSubTasks().stream().anyMatch(t -> t.getTaskType() == TaskType.ValidateGFlags));
    assertTrue(
        firstInfo.getSubTasks().stream()
            .anyMatch(t -> t.getTaskType() == TaskType.CheckNodesAreSafeToTakeDown));

    KubernetesGFlagsUpgradeParams retry = newK8sGFlagsPrecheckParams();
    retry.setPreviousTaskUUID(firstInfo.getUuid());
    TaskInfo retryInfo = submitTask(retry);
    assertEquals(Success, retryInfo.getTaskState());
    assertTrue(
        retryInfo.getSubTasks().stream()
            .noneMatch(t -> t.getTaskType() == TaskType.ValidateGFlags));
    assertTrue(
        retryInfo.getSubTasks().stream()
            .anyMatch(t -> t.getTaskType() == TaskType.CheckNodesAreSafeToTakeDown));
  }

  private KubernetesGFlagsUpgradeParams newK8sGFlagsPrecheckParams() {
    KubernetesGFlagsUpgradeParams taskParams = new KubernetesGFlagsUpgradeParams();
    taskParams.masterGFlags = ImmutableMap.of("master-flag", "m1");
    taskParams.tserverGFlags = ImmutableMap.of("tserver-flag", "t1");
    taskParams.runOnlyPrechecks = true;
    return taskParams;
  }

  @Test
  public void testGFlagUpgradeMultiAZ() {
    setupUniverseMultiAZ(false, false);
    gFlagsKubernetesUpgrade.setUserTaskUUID(UUID.randomUUID());

    ArgumentCaptor<String> expectedYbSoftwareVersion = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<String> expectedNodePrefix = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<String> expectedNamespace = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<String> expectedOverrideFile = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<String> expectedPodName = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<Map<String, String>> expectedConfig = ArgumentCaptor.forClass(Map.class);
    ArgumentCaptor<UUID> expectedUniverseUUID = ArgumentCaptor.forClass(UUID.class);

    String overrideFileRegex = "(.*)" + defaultUniverse.getUniverseUUID() + "(.*).yml";

    KubernetesGFlagsUpgradeParams taskParams = new KubernetesGFlagsUpgradeParams();
    taskParams.masterGFlags = ImmutableMap.of("master-flag", "m1");
    taskParams.tserverGFlags = ImmutableMap.of("tserver-flag", "t1");
    TaskInfo taskInfo = submitTask(taskParams);

    verify(mockKubernetesManager, times(6))
        .helmUpgrade(
            expectedUniverseUUID.capture(),
            expectedYbSoftwareVersion.capture(),
            expectedConfig.capture(),
            expectedNodePrefix.capture(),
            expectedNamespace.capture(),
            expectedOverrideFile.capture(),
            isNull(),
            eq(true));
    verify(mockKubernetesManager, times(6))
        .getPodObject(
            expectedConfig.capture(), expectedNodePrefix.capture(), expectedPodName.capture());
    verify(mockKubernetesManager, times(3))
        .getPodInfos(
            expectedConfig.capture(), expectedNodePrefix.capture(), expectedNamespace.capture());

    assertEquals(YB_SOFTWARE_VERSION_OLD, expectedYbSoftwareVersion.getValue());
    assertEquals(config, expectedConfig.getValue());
    assertTrue(expectedNodePrefix.getValue().contains(NODE_PREFIX));
    assertTrue(expectedNamespace.getValue().contains(NODE_PREFIX));
    assertThat(expectedOverrideFile.getValue(), RegexMatcher.matchesRegex(overrideFileRegex));

    List<TaskInfo> subTasks = taskInfo.getSubTasks();
    Map<Integer, List<TaskInfo>> subTasksByPosition =
        subTasks.stream().collect(Collectors.groupingBy(TaskInfo::getPosition));
    assertTaskSequence(
        withoutMasterLeaderStepdowns(subTasksByPosition),
        withoutMasterLeaderStepdowns(UPGRADE_TASK_SEQUENCE, UPGRADE_TASK_SEQUENCE),
        withoutMasterLeaderStepdowns(UPGRADE_TASK_SEQUENCE, createUpgradeResult(false)));
    assertMultiAzMasterStepdowns(subTasks);
    assertEquals(Success, taskInfo.getTaskState());
  }

  /**
   * Verifies that when the universe has K8s-style node names, YSQL enabled, and isYsqlServer true
   * on nodes, the upgrade creates WaitForServer(YSQLSERVER) tasks (see KubernetesTaskBase
   * createKubernetesWaitForPodTasks around line 1325).
   */
  @Test
  public void testGFlagUpgradeSingleAZWithYSQLCreatesWaitForYSQLServerTasks() {
    setupUniverseK8sSingleAZWithYSQL(false, false);
    gFlagsKubernetesUpgrade.setUserTaskUUID(UUID.randomUUID());

    // WaitForServer(YSQLSERVER) calls ysqlQueryExecutor.executeQueryInNodeShell; stub success.
    when(mockYsqlQueryExecutor.executeQueryInNodeShell(
            any(), any(), any(), anyBoolean(), anyBoolean()))
        .thenReturn(Json.newObject());

    KubernetesGFlagsUpgradeParams taskParams = new KubernetesGFlagsUpgradeParams();
    taskParams.masterGFlags = ImmutableMap.of("master-flag", "m1");
    taskParams.tserverGFlags = ImmutableMap.of("tserver-flag", "t1");
    TaskInfo taskInfo = submitTask(taskParams);

    assertEquals(Success, taskInfo.getTaskState());
    long ysqlWaitCount =
        taskInfo.getSubTasks().stream()
            .filter(t -> t.getTaskType() == TaskType.WaitForServer)
            .filter(
                t ->
                    "YSQLSERVER"
                        .equals(
                            t.getTaskParams().has("serverType")
                                ? t.getTaskParams().get("serverType").asText()
                                : null))
            .count();
    assertTrue(
        "Expected at least one WaitForServer(YSQLSERVER) task when YSQL is enabled and nodes have "
            + "K8s names and isYsqlServer=true",
        ysqlWaitCount >= 1);
  }

  // A tserver-only change still runs the master pass, which pushes the key, so it checks.
  @Test
  public void testTserverOnlyGFlagsRunsKmsCheck() {
    setupUniverseSingleAZ(true /* setMasters */, false);
    setUpUniverseKeyInKms(defaultUniverse.getUniverseUUID(), false /* kmsWorks */);
    gFlagsKubernetesUpgrade.setUserTaskUUID(UUID.randomUUID());
    KubernetesGFlagsUpgradeParams taskParams = new KubernetesGFlagsUpgradeParams();
    taskParams.masterGFlags = ImmutableMap.of();
    taskParams.tserverGFlags = ImmutableMap.of("tserver-flag", "t1");
    TaskInfo taskInfo = submitTask(taskParams);
    assertEquals(TaskInfo.State.Failure, taskInfo.getTaskState());
    assertKmsCheckFailed(taskInfo);
  }

  @Test
  public void testMasterGFlagsChangeRunsKmsCheck() {
    setupUniverseSingleAZ(true /* setMasters */, false);
    setUpUniverseKeyInKms(defaultUniverse.getUniverseUUID(), false /* kmsWorks */);
    gFlagsKubernetesUpgrade.setUserTaskUUID(UUID.randomUUID());
    KubernetesGFlagsUpgradeParams taskParams = new KubernetesGFlagsUpgradeParams();
    taskParams.masterGFlags = ImmutableMap.of("master-flag", "m1");
    taskParams.tserverGFlags = ImmutableMap.of("tserver-flag", "t1");
    TaskInfo taskInfo = submitTask(taskParams);
    assertEquals(TaskInfo.State.Failure, taskInfo.getTaskState());
    assertKmsCheckFailed(taskInfo);
  }

  // A non-rolling upgrade deletes every pod, masters included, so it checks even for tserver flags.
  @Test
  public void testNonRollingTserverOnlyGFlagsRunsKmsCheck() {
    setupUniverseSingleAZ(true /* setMasters */, false);
    setUpUniverseKeyInKms(defaultUniverse.getUniverseUUID(), false /* kmsWorks */);
    gFlagsKubernetesUpgrade.setUserTaskUUID(UUID.randomUUID());
    KubernetesGFlagsUpgradeParams taskParams = new KubernetesGFlagsUpgradeParams();
    taskParams.masterGFlags = ImmutableMap.of();
    taskParams.tserverGFlags = ImmutableMap.of("tserver-flag", "t1");
    taskParams.upgradeOption = UpgradeOption.NON_ROLLING_UPGRADE;
    TaskInfo taskInfo = submitTask(taskParams);
    assertEquals(TaskInfo.State.Failure, taskInfo.getTaskState());
    assertKmsCheckFailed(taskInfo);
  }
}
