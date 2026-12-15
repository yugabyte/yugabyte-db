// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks.upgrade;

import static com.yugabyte.yw.models.TaskInfo.State.Aborted;
import static com.yugabyte.yw.models.TaskInfo.State.Failure;
import static com.yugabyte.yw.models.TaskInfo.State.Success;
import static org.hamcrest.CoreMatchers.containsString;
import static org.hamcrest.MatcherAssert.assertThat;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyLong;
import static org.mockito.ArgumentMatchers.argThat;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.doAnswer;
import static org.mockito.Mockito.lenient;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.times;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;

import com.fasterxml.jackson.databind.JsonNode;
import com.fasterxml.jackson.databind.node.ArrayNode;
import com.google.common.collect.ImmutableMap;
import com.google.common.collect.ImmutableSet;
import com.google.common.net.HostAndPort;
import com.yugabyte.yw.cloud.CloudAPI;
import com.yugabyte.yw.cloud.PublicCloudConstants;
import com.yugabyte.yw.commissioner.Commissioner;
import com.yugabyte.yw.commissioner.Common;
import com.yugabyte.yw.commissioner.tasks.CommissionerBaseTest;
import com.yugabyte.yw.commissioner.tasks.subtasks.ChangeInstanceType;
import com.yugabyte.yw.common.DeltaEvaluator;
import com.yugabyte.yw.common.NodeManager;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.ShellResponse;
import com.yugabyte.yw.common.TestUtils;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.common.gflags.SpecificGFlags;
import com.yugabyte.yw.common.kms.services.EncryptionAtRestService;
import com.yugabyte.yw.forms.ResizeNodeParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.forms.UpgradeTaskParams.UpgradeOption;
import com.yugabyte.yw.models.CustomerTask;
import com.yugabyte.yw.models.InstanceType;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.DeviceInfo;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.StateTransitionDetails;
import com.yugabyte.yw.models.helpers.TaskType;
import java.time.Duration;
import java.time.Instant;
import java.util.ArrayList;
import java.util.Collections;
import java.util.Date;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.Optional;
import java.util.Set;
import java.util.UUID;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.stream.Collectors;
import javax.annotation.Nullable;
import org.apache.commons.lang3.time.DateUtils;
import org.junit.Before;
import org.junit.Test;
import org.yb.client.ListLiveTabletServersResponse;
import org.yb.client.ListMasterRaftPeersResponse;
import org.yb.util.TabletServerInfo;
import play.libs.Json;

/**
 * Commissioner-level tests for {@link RollbackResizeNode}. Computer/API overlay coverage lives in
 * {@code ResizeNodeRollbackComputerTest}; this class runs the task against a universe that looks
 * like a failed ResizeNode (delta captured, instance/disk already mutated).
 */
public class RollbackResizeNodeTest extends UpgradeTaskTest {

  private static final String DEFAULT_INSTANCE_TYPE = "c3.medium";
  private static final String NEW_INSTANCE_TYPE = "c4.medium";
  private static final int DEFAULT_VOLUME_SIZE = 100;
  private static final int NEW_VOLUME_SIZE = 200;
  private static final int DEFAULT_DISK_IOPS = 3000;
  private static final int NEW_DISK_IOPS = 5000;
  private static final int DEFAULT_DISK_THROUGHPUT = 125;
  private static final int NEW_DISK_THROUGHPUT = 250;

  private UUID failedResizeTaskUuid;

  @Override
  @Before
  public void setUp() {
    super.setUp();
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
    factory.globalRuntimeConf().setValue("yb.internal.allow_unsupported_instances", "true");
    setDefaultIntent();
    try {
      when(mockYBClient.getClientWithConfig(any())).thenReturn(mockClient);
      ListMasterRaftPeersResponse listMastersResponse = mock(ListMasterRaftPeersResponse.class);
      when(listMastersResponse.getPeersList()).thenReturn(Collections.emptyList());
      when(mockClient.listMasterRaftPeers()).thenReturn(listMastersResponse);
      setCheckNodesAreSafeToTakeDown(mockClient);
    } catch (Exception ignored) {
    }
    createInstanceType(defaultProvider.getUuid(), DEFAULT_INSTANCE_TYPE);
    createInstanceType(defaultProvider.getUuid(), NEW_INSTANCE_TYPE);
    setUnderReplicatedTabletsMock();
    setFollowerLagMock();
    setLeaderlessTabletsMock();
    // Precheck always describes AWS/GCP/Azure. Default: cloud instance still at the failed
    // target, IOPS already at before (no invented Disk_Update), modify outside the AWS window.
    stubCloudState(
        NEW_INSTANCE_TYPE,
        DEFAULT_DISK_IOPS,
        DEFAULT_DISK_THROUGHPUT,
        DEFAULT_VOLUME_SIZE,
        Instant.now().minus(Duration.ofHours(48)));
  }

  private void stubCloudState(
      String instanceType,
      Integer iops,
      Integer throughput,
      Integer volumeSizeGb,
      Instant lastModificationStart) {
    lenient()
        .when(cloudAPI.describeNodeDataDiskSpec(any(), any()))
        .thenReturn(
            Optional.of(
                new CloudAPI.NodeDiskSpec(
                    instanceType, iops, throughput, volumeSizeGb, lastModificationStart)));
  }

  @Test
  public void testRollbackResizeNodeNotRollbackable() {
    assertFalse(Commissioner.canTaskTypeRollback(TaskType.RollbackResizeNode));
    assertTrue(Commissioner.canTaskTypeRollback(TaskType.ResizeNode));
  }

  @Test
  public void testRollbackReversesInstanceAndKeepsVolumeSize() {
    seedFailedResize(/* changeInstance */ true, /* growVolume */ true, /* changeIops */ false);
    ResizeNodeParams rollbackParams = createRollbackParams();
    TaskInfo taskInfo = submitRollback(rollbackParams);
    assertEquals(Success, taskInfo.getTaskState());

    List<TaskType> types =
        taskInfo.getSubTasks().stream().map(TaskInfo::getTaskType).collect(Collectors.toList());
    assertTrue(types.contains(TaskType.ChangeInstanceType));
    assertTrue(types.contains(TaskType.PersistResizeNode));
    assertFalse(types.contains(TaskType.RestoreUniverseDetailsFromDelta));

    Universe universe = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    UserIntent intent = universe.getUniverseDetails().getPrimaryCluster().userIntent;
    assertEquals(DEFAULT_INSTANCE_TYPE, intent.instanceType);
    assertEquals(NEW_VOLUME_SIZE, intent.deviceInfo.volumeSize.intValue());
    for (NodeDetails node : universe.getNodes()) {
      assertEquals(DEFAULT_INSTANCE_TYPE, node.cloudInfo.instance_type);
      assertEquals(NodeDetails.NodeState.Live, node.state);
    }
    assertNull(universe.getStateTransitionDetails());
    assertNull(universe.getUniverseDetails().placementModificationTaskUuid);
  }

  @Test
  public void testRollbackRevertsSpecificGFlagsWithoutVolumeChange() {
    SpecificGFlags beforeFlags =
        SpecificGFlags.construct(Map.of("master-before", "1"), Map.of("tserver-before", "2"));
    SpecificGFlags targetFlags =
        SpecificGFlags.construct(
            Map.of("master-before", "5", "added-master", "x"), Map.of("added-tserver", "y"));
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u ->
                u.getUniverseDetails().getPrimaryCluster().userIntent.specificGFlags = beforeFlags);

    seedFailedResize(/* changeInstance */ true, /* growVolume */ false, /* changeIops */ false);
    seedFailedResizeTargetGFlags(targetFlags);

    ResizeNodeParams rollbackParams = createRollbackParams();
    rollbackParams.getPrimaryCluster().userIntent.specificGFlags = beforeFlags;
    rollbackParams.masterGFlags = new HashMap<>();
    rollbackParams.tserverGFlags = new HashMap<>();
    TaskInfo taskInfo = submitRollback(rollbackParams);
    assertEquals(Success, taskInfo.getTaskState());

    List<TaskInfo> confUpdates = gflagConfSubtasks(taskInfo);
    assertFalse(confUpdates.isEmpty());
    Set<String> confNodes =
        confUpdates.stream()
            .map(t -> t.getTaskParams().get("nodeName").asText())
            .collect(Collectors.toSet());
    Set<String> universeNodes =
        Universe.getOrBadRequest(defaultUniverse.getUniverseUUID()).getNodes().stream()
            .map(n -> n.nodeName)
            .collect(Collectors.toSet());
    assertEquals(universeNodes, confNodes);
    assertGFlagRevertConfTasks(confUpdates);

    Universe universe = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    assertEquals(
        beforeFlags, universe.getUniverseDetails().getPrimaryCluster().userIntent.specificGFlags);
  }

  @Test
  public void testRollbackRevertsGFlagsWithoutOriginalTask() {
    SpecificGFlags beforeFlags =
        SpecificGFlags.construct(Map.of("master-before", "1"), Map.of("tserver-before", "2"));
    SpecificGFlags targetFlags =
        SpecificGFlags.construct(
            Map.of("master-before", "5", "added-master", "x"), Map.of("added-tserver", "y"));
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u ->
                u.getUniverseDetails().getPrimaryCluster().userIntent.specificGFlags = beforeFlags);

    seedFailedResize(/* changeInstance */ true, /* growVolume */ false, /* changeIops */ false);
    seedFailedResizeTargetGFlags(targetFlags);

    ResizeNodeParams rollbackParams = createRollbackParams();
    rollbackParams.setOriginalTaskUUID(UUID.randomUUID());
    rollbackParams.getPrimaryCluster().userIntent.specificGFlags = beforeFlags;
    rollbackParams.masterGFlags = new HashMap<>();
    rollbackParams.tserverGFlags = new HashMap<>();
    TaskInfo taskInfo = submitRollback(rollbackParams);
    assertEquals(Success, taskInfo.getTaskState());
    assertGFlagRevertConfTasks(gflagConfSubtasks(taskInfo));
  }

  /**
   * Legacy top-level gflags: the freeze target carries the forward maps while YBA DB still holds
   * before. Rollback must rewrite every node from that target, not from YBA DB.
   */
  @Test
  public void testRollbackRevertsLegacyGFlagsOnEveryNode() {
    Map<String, String> beforeMaster = new HashMap<>(Map.of("master-before", "1"));
    Map<String, String> beforeTserver = new HashMap<>(Map.of("tserver-before", "2"));
    Map<String, String> targetMaster =
        new HashMap<>(Map.of("master-before", "5", "added-master", "x"));
    Map<String, String> targetTserver = new HashMap<>(Map.of("added-tserver", "y"));
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> {
              UserIntent intent = u.getUniverseDetails().getPrimaryCluster().userIntent;
              intent.specificGFlags = null;
              intent.masterGFlags = beforeMaster;
              intent.tserverGFlags = beforeTserver;
            });

    seedFailedResize(/* changeInstance */ true, /* growVolume */ false, /* changeIops */ false);
    seedFailedResizeTargetLegacyGFlags(targetMaster, targetTserver);

    ResizeNodeParams rollbackParams = createRollbackParams();
    rollbackParams.getPrimaryCluster().userIntent.specificGFlags = null;
    rollbackParams.masterGFlags = new HashMap<>(beforeMaster);
    rollbackParams.tserverGFlags = new HashMap<>(beforeTserver);
    TaskInfo taskInfo = submitRollback(rollbackParams);
    assertEquals(Success, taskInfo.getTaskState());

    List<TaskInfo> confUpdates = gflagConfSubtasks(taskInfo);
    Set<String> confNodes =
        confUpdates.stream()
            .map(t -> t.getTaskParams().get("nodeName").asText())
            .collect(Collectors.toSet());
    Set<String> universeNodes =
        Universe.getOrBadRequest(defaultUniverse.getUniverseUUID()).getNodes().stream()
            .map(n -> n.nodeName)
            .collect(Collectors.toSet());
    assertEquals(universeNodes, confNodes);
    assertGFlagRevertConfTasks(confUpdates);

    Universe universe = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    UserIntent intent = universe.getUniverseDetails().getPrimaryCluster().userIntent;
    assertNull(intent.specificGFlags);
    assertEquals(beforeMaster, intent.masterGFlags);
    assertEquals(beforeTserver, intent.tserverGFlags);
  }

  @Test
  public void testRollbackInstanceOnlyHasNoGFlagsConfUpdates() {
    seedFailedResize(/* changeInstance */ true, /* growVolume */ false, /* changeIops */ false);
    ResizeNodeParams rollbackParams = createRollbackParams();
    rollbackParams.masterGFlags = new HashMap<>();
    rollbackParams.tserverGFlags = new HashMap<>();
    TaskInfo taskInfo = submitRollback(rollbackParams);
    assertEquals(Success, taskInfo.getTaskState());
    assertEquals(0, gflagConfSubtasks(taskInfo).size());
  }

  @Test
  public void testRollbackRevertsGFlagsOnNodeResizeNeverReached() {
    SpecificGFlags beforeFlags =
        SpecificGFlags.construct(Map.of("master-before", "1"), Map.of("tserver-before", "2"));
    SpecificGFlags targetFlags =
        SpecificGFlags.construct(
            Map.of("master-before", "5", "added-master", "x"), Map.of("added-tserver", "y"));
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u ->
                u.getUniverseDetails().getPrimaryCluster().userIntent.specificGFlags = beforeFlags);

    seedFailedResize(/* changeInstance */ true, /* growVolume */ false, /* changeIops */ false);
    seedFailedResizeTargetGFlags(targetFlags);
    String alreadyBefore =
        Universe.getOrBadRequest(defaultUniverse.getUniverseUUID()).getNodes().stream()
            .findFirst()
            .orElseThrow()
            .nodeName;
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> {
              NodeDetails node = u.getNode(alreadyBefore);
              node.cloudInfo.instance_type = DEFAULT_INSTANCE_TYPE;
            });
    lenient()
        .when(cloudAPI.describeNodeDataDiskSpec(any(), any()))
        .thenAnswer(
            invocation -> {
              NodeDetails node = invocation.getArgument(1);
              return Optional.of(
                  new CloudAPI.NodeDiskSpec(
                      node.cloudInfo.instance_type,
                      DEFAULT_DISK_IOPS,
                      DEFAULT_DISK_THROUGHPUT,
                      DEFAULT_VOLUME_SIZE,
                      Instant.now().minus(Duration.ofHours(48))));
            });

    ResizeNodeParams rollbackParams = createRollbackParams();
    rollbackParams.getPrimaryCluster().userIntent.specificGFlags = beforeFlags;
    rollbackParams.masterGFlags = new HashMap<>();
    rollbackParams.tserverGFlags = new HashMap<>();
    TaskInfo taskInfo = submitRollback(rollbackParams);
    assertEquals(Success, taskInfo.getTaskState());

    long changeOnUnreached =
        taskInfo.getSubTasks().stream()
            .filter(t -> t.getTaskType() == TaskType.ChangeInstanceType)
            .filter(t -> alreadyBefore.equals(t.getTaskParams().get("nodeName").asText()))
            .count();
    assertEquals(0, changeOnUnreached);
    List<TaskInfo> gflagsOnUnreached =
        gflagConfSubtasks(taskInfo).stream()
            .filter(t -> alreadyBefore.equals(t.getTaskParams().get("nodeName").asText()))
            .collect(Collectors.toList());
    assertGFlagRevertConfTasks(gflagsOnUnreached);
  }

  @Test
  public void testRollbackSkipsNodesAlreadyAtBeforeInstanceType() {
    seedFailedResize(/* changeInstance */ true, /* growVolume */ false, /* changeIops */ false);
    String alreadyBefore =
        Universe.getOrBadRequest(defaultUniverse.getUniverseUUID()).getNodes().stream()
            .findFirst()
            .orElseThrow()
            .nodeName;
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> {
              NodeDetails node = u.getNode(alreadyBefore);
              node.cloudInfo.instance_type = DEFAULT_INSTANCE_TYPE;
            });
    // Cloud mirrors YBA instance types so the already-before node is not re-driven by persist-abort
    // logic.
    lenient()
        .when(cloudAPI.describeNodeDataDiskSpec(any(), any()))
        .thenAnswer(
            invocation -> {
              NodeDetails node = invocation.getArgument(1);
              return Optional.of(
                  new CloudAPI.NodeDiskSpec(
                      node.cloudInfo.instance_type,
                      DEFAULT_DISK_IOPS,
                      DEFAULT_DISK_THROUGHPUT,
                      DEFAULT_VOLUME_SIZE,
                      Instant.now().minus(Duration.ofHours(48))));
            });

    TaskInfo taskInfo = submitRollback(createRollbackParams());
    assertEquals(Success, taskInfo.getTaskState());

    long changeInstanceCount =
        taskInfo.getSubTasks().stream()
            .filter(t -> t.getTaskType() == TaskType.ChangeInstanceType)
            .count();
    int totalNodes = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID()).getNodes().size();
    assertEquals(totalNodes - 1, changeInstanceCount);

    Universe universe = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    for (NodeDetails node : universe.getNodes()) {
      assertEquals(DEFAULT_INSTANCE_TYPE, node.cloudInfo.instance_type);
    }
  }

  /**
   * A cgroup-only resize from 1024 to 2048 MB failed partway. Its nodes record no cgroup and the
   * universe intent is saved only after the last node, so the intent still says 1024.
   */
  private void seedFailedCgroupOnlyResize() {
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> u.getUniverseDetails().getPrimaryCluster().userIntent.setCgroupSize(1024));
    UniverseDefinitionTaskParams before =
        Json.fromJson(
            Json.toJson(
                Universe.getOrBadRequest(defaultUniverse.getUniverseUUID()).getUniverseDetails()),
            UniverseDefinitionTaskParams.class);
    UniverseDefinitionTaskParams target =
        Json.fromJson(Json.toJson(before), UniverseDefinitionTaskParams.class);
    target.getPrimaryCluster().userIntent.setCgroupSize(2048);
    JsonNode delta = DeltaEvaluator.buildDeltaJsonTree(before, target);
    failedResizeTaskUuid = persistFailedResizeTask();
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> {
              u.setStateTransitionDetails(new StateTransitionDetails(true, delta));
              u.getUniverseDetails().placementModificationTaskUuid = failedResizeTaskUuid;
              u.getUniverseDetails().updateSucceeded = false;
              u.getUniverseDetails().updateInProgress = false;
            });
    // The instance type never changed, in YBA or in the cloud.
    stubCloudState(
        DEFAULT_INSTANCE_TYPE,
        DEFAULT_DISK_IOPS,
        DEFAULT_DISK_THROUGHPUT,
        DEFAULT_VOLUME_SIZE,
        Instant.now().minus(Duration.ofHours(48)));
  }

  @Test
  public void testRollbackReappliesBeforeCgroupAfterPartialCgroupOnlyResize() {
    seedFailedCgroupOnlyResize();
    TaskInfo taskInfo = submitRollback(createRollbackParams());
    assertEquals(Success, taskInfo.getTaskState());

    // Every node gets the before cgroup again, including those the failed resize already changed.
    List<TaskInfo> changeInstance =
        taskInfo.getSubTasks().stream()
            .filter(t -> t.getTaskType() == TaskType.ChangeInstanceType)
            .collect(Collectors.toList());
    Universe universe = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    assertEquals(universe.getNodes().size(), changeInstance.size());
    for (TaskInfo subTask : changeInstance) {
      assertEquals(1024, subTask.getTaskParams().get("cgroupSize").asInt());
      assertEquals(DEFAULT_INSTANCE_TYPE, subTask.getTaskParams().get("instanceType").asText());
    }
    assertEquals(
        1024,
        universe.getUniverseDetails().getPrimaryCluster().userIntent.getCgroupSize().intValue());
  }

  @Test
  public void testRollbackRejectedWhenDeltaMissing() {
    ResizeNodeParams rollbackParams = createRollbackParams();
    PlatformServiceException ex =
        assertThrows(PlatformServiceException.class, () -> submitRollback(rollbackParams));
    assertThat(ex.getMessage(), containsString("state_transition_details"));
  }

  @Test
  public void testRollbackRejectedDuringIopsCooldown() {
    factory.globalRuntimeConf().setValue("yb.aws.disk_resize_cooldown_hours", "6");
    seedFailedResize(/* changeInstance */ true, /* growVolume */ false, /* changeIops */ true);
    Date oneHourAgo = DateUtils.addHours(new Date(), -1);
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> u.getNodes().forEach(n -> n.lastVolumeUpdateTime = oneHourAgo));
    when(cloudAPI.describeNodeDataDiskSpec(any(), any()))
        .thenReturn(
            Optional.of(
                new CloudAPI.NodeDiskSpec(
                    NEW_INSTANCE_TYPE,
                    NEW_DISK_IOPS,
                    NEW_DISK_THROUGHPUT,
                    DEFAULT_VOLUME_SIZE,
                    Instant.now().minus(Duration.ofHours(1)))));

    ResizeNodeParams rollbackParams = createRollbackParams();
    rollbackParams.getPrimaryCluster().userIntent.deviceInfo.diskIops = DEFAULT_DISK_IOPS;
    rollbackParams.getPrimaryCluster().userIntent.deviceInfo.throughput = DEFAULT_DISK_THROUGHPUT;
    TaskInfo taskInfo = submitRollback(rollbackParams);
    assertEquals(Failure, taskInfo.getTaskState());
    assertThat(taskInfo.getErrorMessage(), containsString("cooldown"));
  }

  @Test
  public void testRollbackAllowsInstanceOnlyDuringCooldown() {
    factory.globalRuntimeConf().setValue("yb.aws.disk_resize_cooldown_hours", "6");
    seedFailedResize(/* changeInstance */ true, /* growVolume */ false, /* changeIops */ false);
    Date oneHourAgo = DateUtils.addHours(new Date(), -1);
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> u.getNodes().forEach(n -> n.lastVolumeUpdateTime = oneHourAgo));
    // Cloud IOPS already at before so always-describe does not invent a disk-modify cooldown.
    stubCloudState(
        NEW_INSTANCE_TYPE,
        DEFAULT_DISK_IOPS,
        DEFAULT_DISK_THROUGHPUT,
        DEFAULT_VOLUME_SIZE,
        Instant.now().minus(Duration.ofHours(1)));

    TaskInfo taskInfo = submitRollback(createRollbackParams());
    assertEquals(Success, taskInfo.getTaskState());
    Universe universe = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    assertEquals(
        DEFAULT_INSTANCE_TYPE,
        universe.getUniverseDetails().getPrimaryCluster().userIntent.instanceType);
  }

  @Test
  public void testRollbackResizeNodeRetries() {
    seedFailedResize(/* changeInstance */ true, /* growVolume */ false, /* changeIops */ false);
    ResizeNodeParams rollbackParams = createRollbackParams();
    rollbackParams.expectedUniverseVersion = -1;
    rollbackParams.creatingUser = defaultUser;
    TestUtils.setFakeHttpContext(defaultUser);
    super.verifyTaskRetries(
        defaultCustomer,
        CustomerTask.TaskType.RollbackResizeNode,
        CustomerTask.TargetType.Universe,
        defaultUniverse.getUniverseUUID(),
        TaskType.RollbackResizeNode,
        rollbackParams,
        false);
    checkUniverseNodesStates(rollbackParams.getUniverseUUID());
    Universe universe = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    assertEquals(
        DEFAULT_INSTANCE_TYPE,
        universe.getUniverseDetails().getPrimaryCluster().userIntent.instanceType);
  }

  @Test
  public void testRollbackResizeNodeRetryLastNodeState() throws InterruptedException {
    seedFailedResize(/* changeInstance */ true, /* growVolume */ false, /* changeIops */ false);
    ResizeNodeParams rollbackParams = createRollbackParams();
    TaskInfo taskInfo = abortRollbackAtLastInstanceChange(rollbackParams);

    Date expectedFailedTaskCreateTime = rollbackParams.getFailedTaskCreateTime();
    CustomerTask retryTask =
        customerTaskManager.retryCustomerTask(defaultCustomer.getUuid(), taskInfo.getUuid());
    taskInfo = waitForTask(retryTask.getTaskUUID());
    assertEquals(Success, taskInfo.getTaskState());
    ResizeNodeParams retriedParams =
        Json.fromJson(taskInfo.getTaskParams(), ResizeNodeParams.class);
    assertEquals(
        expectedFailedTaskCreateTime.getTime(), retriedParams.getFailedTaskCreateTime().getTime());
    Universe universe = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    for (NodeDetails node : universe.getNodes()) {
      assertEquals(NodeDetails.NodeState.Live, node.state);
      assertEquals(DEFAULT_INSTANCE_TYPE, node.cloudInfo.instance_type);
    }
    assertNull(universe.getStateTransitionDetails());
  }

  @Test
  public void testRollbackRestartsNodeLeftStoppedByFailedResize() {
    // PLAT-23222: the failed resize stopped the first node, then its type change failed, so the
    // node is back on the before type with its processes down and still Resizing.
    seedFailedResize(/* changeInstance */ true, /* growVolume */ false, /* changeIops */ false);
    String stoppedNode = firstNodeName();
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> {
              NodeDetails node = u.getNode(stoppedNode);
              node.cloudInfo.instance_type = DEFAULT_INSTANCE_TYPE;
              node.state = NodeDetails.NodeState.Resizing;
            });
    Map<String, String> cloudTypes = cloudTypesFromYba();

    TaskInfo taskInfo = submitRollback(createRollbackParams());
    assertEquals(Success, taskInfo.getTaskState());

    // ChangeInstanceType runs at the same type only to start the VM.
    assertTrue(changesInstanceType(taskInfo, stoppedNode));
    assertTrue(startsServer(taskInfo, stoppedNode));
    assertAllNodesLiveAtBeforeType(cloudTypes);
  }

  @Test
  public void testRollbackToleratesStopErrorOnNodeLeftStopped() {
    assertRollbackStartsNodeWithVmOff(/* tserverOnly */ false);
  }

  @Test
  public void testRollbackToleratesStopErrorOnTserverOnlyNodeLeftStopped() {
    // A tserver-only node also gets the disable-master stop before ChangeInstanceType.
    assertRollbackStartsNodeWithVmOff(/* tserverOnly */ true);
  }

  /**
   * PLAT-23222: if the failed resize left the VM off, the stops can't reach the node. They run
   * before the same-type ChangeInstanceType that starts the VM, so the first attempt must not fail
   * on them.
   */
  private void assertRollbackStartsNodeWithVmOff(boolean tserverOnly) {
    if (tserverOnly) {
      updateDefaultUniverseTo5Nodes(true);
      setDefaultIntent();
    }
    seedFailedResize(/* changeInstance */ true, /* growVolume */ false, /* changeIops */ false);
    String stoppedNode =
        Universe.getOrBadRequest(defaultUniverse.getUniverseUUID()).getNodes().stream()
            .filter(n -> n.isMaster != tserverOnly)
            .findFirst()
            .orElseThrow()
            .nodeName;
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> {
              NodeDetails node = u.getNode(stoppedNode);
              node.cloudInfo.instance_type = DEFAULT_INSTANCE_TYPE;
              node.state = NodeDetails.NodeState.Resizing;
            });
    Map<String, String> cloudTypes = cloudTypesFromYba();
    // The node agent is unreachable until ChangeInstanceType starts the VM.
    AtomicBoolean vmStarted = new AtomicBoolean();
    doAnswer(
            invocation -> {
              ChangeInstanceType.Params params = invocation.getArgument(1);
              cloudTypes.put(params.nodeName, params.instanceType);
              if (stoppedNode.equals(params.nodeName)) {
                vmStarted.set(true);
              }
              return new ShellResponse();
            })
        .when(mockNodeManager)
        .nodeCommand(eq(NodeManager.NodeCommandType.Change_Instance_Type), any());
    String stoppedNodeIp =
        Universe.getOrBadRequest(defaultUniverse.getUniverseUUID())
            .getNode(stoppedNode)
            .cloudInfo
            .private_ip;
    when(mockNodeAgentClient.getAndUpgradeOrThrow(eq(stoppedNodeIp)))
        .thenAnswer(
            invocation -> {
              if (!vmStarted.get()) {
                throw new RuntimeException("node agent unreachable");
              }
              return null;
            });

    TaskInfo taskInfo = submitRollback(createRollbackParams());
    assertEquals(Success, taskInfo.getTaskState());

    assertTrue(changesInstanceType(taskInfo, stoppedNode));
    assertTrue(startsServer(taskInfo, stoppedNode));
    assertAllNodesLiveAtBeforeType(cloudTypes);
  }

  @Test
  public void testRollbackRestartsNodeLeftStoppedByForcedResize() {
    // PLAT-23222: a forced resize stops every node, even one whose type and cgroup don't change.
    seedFailedResize(/* changeInstance */ false, /* growVolume */ false, /* changeIops */ false);
    String stoppedNode = firstNodeName();
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> u.getNode(stoppedNode).state = NodeDetails.NodeState.Resizing);
    Map<String, String> cloudTypes = cloudTypesFromYba();

    ResizeNodeParams rollbackParams = createRollbackParams();
    rollbackParams.setFailedResizeForced(true);
    TaskInfo taskInfo = submitRollback(rollbackParams);
    assertEquals(Success, taskInfo.getTaskState());

    assertTrue(startsServer(taskInfo, stoppedNode));
    assertAllNodesLiveAtBeforeType(cloudTypes);
  }

  @Test
  public void testRollbackRestartsStoppedTserverOnlyNodeFirst() {
    // PLAT-23222: masters come first in the rolling order, so a tserver-only node the failed resize
    // left stopped must still be restarted before any running node is stopped.
    updateDefaultUniverseTo5Nodes(true);
    setDefaultIntent();
    seedFailedResize(/* changeInstance */ true, /* growVolume */ false, /* changeIops */ false);
    String stoppedNode =
        Universe.getOrBadRequest(defaultUniverse.getUniverseUUID()).getNodes().stream()
            .filter(n -> !n.isMaster)
            .findFirst()
            .orElseThrow()
            .nodeName;
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> {
              NodeDetails node = u.getNode(stoppedNode);
              node.cloudInfo.instance_type = DEFAULT_INSTANCE_TYPE;
              node.state = NodeDetails.NodeState.Resizing;
            });
    Map<String, String> cloudTypes = cloudTypesFromYba();

    TaskInfo taskInfo = submitRollback(createRollbackParams());
    assertEquals(Success, taskInfo.getTaskState());

    List<TaskInfo> subTasks = taskInfo.getSubTasks();
    int stoppedNodeStart =
        subTasks.stream()
            .filter(t -> isServerCtl(t, stoppedNode, "start"))
            .mapToInt(TaskInfo::getPosition)
            .min()
            .orElseThrow();
    int firstOtherStop =
        subTasks.stream()
            .filter(t -> isServerCtl(t, null, "stop"))
            .filter(t -> !stoppedNode.equals(t.getTaskParams().path("nodeName").asText()))
            .mapToInt(TaskInfo::getPosition)
            .min()
            .orElseThrow();
    assertTrue(stoppedNodeStart < firstOtherStop);
    assertAllNodesLiveAtBeforeType(cloudTypes);
  }

  @Test
  public void testRollbackDoesNotRestartNodeLeftResizingByDiskOnlyResize() {
    // PLAT-23222: a disk-only resize sets the node Resizing around Disk_Update without stopping
    // it, so its rollback must not restart it.
    seedFailedResize(/* changeInstance */ false, /* growVolume */ false, /* changeIops */ true);
    String resizingNode = firstNodeName();
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> u.getNode(resizingNode).state = NodeDetails.NodeState.Resizing);
    // The failed resize reached the new IOPS in the cloud, so the rollback reverts them.
    stubCloudState(
        DEFAULT_INSTANCE_TYPE,
        NEW_DISK_IOPS,
        NEW_DISK_THROUGHPUT,
        DEFAULT_VOLUME_SIZE,
        Instant.now().minus(Duration.ofHours(48)));

    ResizeNodeParams rollbackParams = createRollbackParams();
    rollbackParams.getPrimaryCluster().userIntent.deviceInfo.diskIops = DEFAULT_DISK_IOPS;
    rollbackParams.getPrimaryCluster().userIntent.deviceInfo.throughput = DEFAULT_DISK_THROUGHPUT;
    TaskInfo taskInfo = submitRollback(rollbackParams);
    assertEquals(Success, taskInfo.getTaskState());

    assertFalse(changesInstanceType(taskInfo, resizingNode));
    assertFalse(
        taskInfo.getSubTasks().stream().anyMatch(t -> isServerCtl(t, resizingNode, "stop")));
    assertEquals(
        NodeDetails.NodeState.Live,
        Universe.getOrBadRequest(defaultUniverse.getUniverseUUID()).getNode(resizingNode).state);
  }

  @Test
  public void testRetriedRollbackRestartsNodeChangedBackByFirstAttempt()
      throws InterruptedException {
    // PLAT-23222: the failed resize changed the first node in the cloud only. The rollback's first
    // attempt changes it back and is aborted before restarting it; the retry must still restart
    // it, although YBA and the cloud both have it on the before type by then.
    seedFailedResize(/* changeInstance */ true, /* growVolume */ false, /* changeIops */ false);
    String stoppedNode = firstNodeName();
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> {
              u.getNodes().forEach(n -> n.cloudInfo.instance_type = DEFAULT_INSTANCE_TYPE);
              u.getNode(stoppedNode).state = NodeDetails.NodeState.Resizing;
            });
    Map<String, String> cloudTypes = cloudTypesFromYba();
    cloudTypes.put(stoppedNode, NEW_INSTANCE_TYPE);

    ResizeNodeParams rollbackParams = createRollbackParams();
    rollbackParams.expectedUniverseVersion = -1;
    rollbackParams.creatingUser = defaultUser;
    TestUtils.setFakeHttpContext(defaultUser);
    setPausePosition(5);
    UUID taskUUID = commissioner.submit(TaskType.RollbackResizeNode, rollbackParams);
    CustomerTask.create(
        defaultCustomer,
        defaultUniverse.getUniverseUUID(),
        taskUUID,
        CustomerTask.TargetType.Universe,
        CustomerTask.TaskType.RollbackResizeNode,
        "fake-name");
    CommissionerBaseTest.waitForTaskPaused(taskUUID, commissioner);
    int changePosition =
        TaskInfo.getOrBadRequest(taskUUID).getSubTasks().stream()
            .filter(t -> isChangeInstanceTypeOf(t, stoppedNode))
            .mapToInt(TaskInfo::getPosition)
            .findFirst()
            .orElseThrow();
    setAbortPosition(changePosition + 1);
    commissioner.resumeTask(taskUUID);
    TaskInfo taskInfo = waitForTask(taskUUID);
    assertEquals(Aborted, taskInfo.getTaskState());
    clearAbortOrPausePositions();
    assertEquals(DEFAULT_INSTANCE_TYPE, cloudTypes.get(stoppedNode));

    CustomerTask retryTask =
        customerTaskManager.retryCustomerTask(defaultCustomer.getUuid(), taskUUID);
    taskInfo = waitForTask(retryTask.getTaskUUID());
    assertEquals(Success, taskInfo.getTaskState());
    // ChangeInstanceType runs at the same type only to start the VM.
    assertTrue(changesInstanceType(taskInfo, stoppedNode));
    assertTrue(startsServer(taskInfo, stoppedNode));
    assertAllNodesLiveAtBeforeType(cloudTypes);
  }

  @Test
  public void testRollbackRejectedOnOci() {
    // PLAT-23226: the task refuses a first run on OCI even when submitted without the computer.
    seedFailedResize(/* changeInstance */ true, /* growVolume */ false, /* changeIops */ false);
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u ->
                u.getUniverseDetails().getPrimaryCluster().userIntent.providerType =
                    Common.CloudType.oci);
    PlatformServiceException ex =
        assertThrows(PlatformServiceException.class, () -> submitRollback(createRollbackParams()));
    assertThat(ex.getMessage(), containsString("not supported on oci"));
  }

  @Test
  public void testRollbackRetryAllowedOnOci() throws InterruptedException {
    // PLAT-23226: a rollback that already started must still finish on retry. It owns the
    // universe, so refusing it would leave the universe locked with nothing left to run.
    seedFailedResize(/* changeInstance */ true, /* growVolume */ false, /* changeIops */ false);
    TaskInfo taskInfo = abortRollbackAtLastInstanceChange(createRollbackParams());
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u ->
                u.getUniverseDetails().getPrimaryCluster().userIntent.providerType =
                    Common.CloudType.oci);

    CustomerTask retryTask =
        customerTaskManager.retryCustomerTask(defaultCustomer.getUuid(), taskInfo.getUuid());
    assertEquals(Success, waitForTask(retryTask.getTaskUUID()).getTaskState());
  }

  @Test
  public void testRollbackFailsKmsCheckOnFirstTry() {
    seedFailedResize(/* changeInstance */ true, /* growVolume */ false, /* changeIops */ false);
    setUpUniverseKeyInKms(defaultUniverse.getUniverseUUID(), false);
    TaskInfo taskInfo = submitRollback(createRollbackParams());
    assertEquals(Failure, taskInfo.getTaskState());
    assertKmsCheckFailed(taskInfo);
    assertFalse(
        taskInfo.getSubTasks().stream()
            .anyMatch(t -> t.getTaskType() == TaskType.ChangeInstanceType));
  }

  // A rollback recovers a started resize. With the key cached its pushes need no KMS, so even the
  // first try skips the check during a KMS outage.
  @Test
  public void testRollbackFirstTryWithCachedKeySkipsKmsCheck() {
    seedFailedResize(/* changeInstance */ true, /* growVolume */ false, /* changeIops */ false);
    setUpUniverseKeyInKms(defaultUniverse.getUniverseUUID(), false /* kmsWorks */);
    cacheUniverseKey(defaultUniverse.getUniverseUUID());
    TaskInfo taskInfo = submitRollback(createRollbackParams());
    assertEquals(taskInfo.getErrorMessage(), Success, taskInfo.getTaskState());
    assertFalse(
        taskInfo.getSubTasks().stream()
            .anyMatch(t -> t.getTaskType() == TaskType.CheckUniverseKeyInKms));
  }

  @Test
  public void testRollbackRetrySkipsKmsCheck() throws InterruptedException {
    // A started rollback must finish, so a KMS outage with the key in the cache must not block it.
    TaskInfo retryInfo = retryRollbackWithKmsDown(true /* keyCached */);
    assertEquals(Success, retryInfo.getTaskState());
    assertFalse(
        retryInfo.getSubTasks().stream()
            .anyMatch(t -> t.getTaskType() == TaskType.CheckUniverseKeyInKms));
  }

  @Test
  public void testRollbackRetryWithEmptyKeyCacheRunsKmsCheck() throws InterruptedException {
    // A YBA restart empties the cache, so the retry checks the key before it restarts a node.
    TaskInfo retryInfo = retryRollbackWithKmsDown(false /* keyCached */);
    assertEquals(Failure, retryInfo.getTaskState());
    assertKmsCheckFailed(retryInfo);
  }

  private TaskInfo retryRollbackWithKmsDown(boolean keyCached) throws InterruptedException {
    seedFailedResize(/* changeInstance */ true, /* growVolume */ false, /* changeIops */ false);
    EncryptionAtRestService<?> keyService =
        setUpUniverseKeyInKms(defaultUniverse.getUniverseUUID(), true);
    TaskInfo taskInfo = abortRollbackAtLastInstanceChange(createRollbackParams());
    verify(keyService, times(1)).retrieveKeyFromKms(any(), any(), any(), any());
    when(keyService.retrieveKeyFromKms(any(), any(), any(), any()))
        .thenThrow(new RuntimeException("KMS key disabled"));
    if (keyCached) {
      cacheUniverseKey(defaultUniverse.getUniverseUUID());
    }
    CustomerTask retryTask =
        customerTaskManager.retryCustomerTask(defaultCustomer.getUuid(), taskInfo.getUuid());
    return waitForTask(retryTask.getTaskUUID());
  }

  @Test
  public void testRollbackOnOciSubmitSaysWhy() {
    // PLAT-23226: a failed OCI resize has oci in its own params too. Submit must still give the
    // reason rather than a generic "cannot be rolled back".
    factory.globalRuntimeConf().setValue("yb.task.allow_resize_node_rollback", "true");
    seedFailedResize(/* changeInstance */ true, /* growVolume */ false, /* changeIops */ false);
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u ->
                u.getUniverseDetails().getPrimaryCluster().userIntent.providerType =
                    Common.CloudType.oci);
    TaskInfo failedTask = TaskInfo.getOrBadRequest(failedResizeTaskUuid);
    failedTask.setTaskParams(Json.toJson(createRollbackParams()));
    failedTask.save();
    CustomerTask.create(
        defaultCustomer,
        defaultUniverse.getUniverseUUID(),
        failedResizeTaskUuid,
        CustomerTask.TargetType.Universe,
        CustomerTask.TaskType.ResizeNode,
        "fake-name");

    PlatformServiceException ex =
        assertThrows(
            PlatformServiceException.class,
            () ->
                customerTaskManager.rollbackCustomerTask(
                    defaultCustomer.getUuid(), failedResizeTaskUuid));
    assertThat(ex.getMessage(), containsString("not supported on oci"));
  }

  @Test
  public void testListingHidesRollbackOnOci() {
    factory.globalRuntimeConf().setValue("yb.task.allow_resize_node_rollback", "true");
    ResizeNodeParams ociParams = createRollbackParams();
    ociParams.getPrimaryCluster().userIntent.providerType = Common.CloudType.oci;

    assertTrue(listingCanRollback(Json.toJson(createRollbackParams())));
    assertFalse(listingCanRollback(Json.toJson(ociParams)));
    // Params that don't bind are left to submit rather than breaking the task list.
    assertTrue(listingCanRollback(Json.parse("{\"clusters\": \"not-a-list\"}")));
  }

  /** Lists a failed ResizeNode with these params that owns the universe, as the task list does. */
  private boolean listingCanRollback(JsonNode failedParams) {
    TaskInfo taskInfo = new TaskInfo(TaskType.ResizeNode, null);
    taskInfo.setTaskParams(failedParams);
    taskInfo.setOwner("");
    taskInfo.setYbaVersion(Util.getYbaVersion());
    taskInfo.setTaskState(TaskInfo.State.Failure);
    taskInfo.save();
    UUID universeUuid = defaultUniverse.getUniverseUUID();
    CustomerTask.create(
        defaultCustomer,
        universeUuid,
        taskInfo.getUuid(),
        CustomerTask.TargetType.Universe,
        CustomerTask.TaskType.ResizeNode,
        "fake-name");
    // Re-fetch so the OneToOne TaskInfo join is populated (create() does not load it).
    CustomerTask customerTask =
        CustomerTask.getOrBadRequest(defaultCustomer.getUuid(), taskInfo.getUuid());
    Map<UUID, Set<String>> owners =
        ImmutableMap.of(universeUuid, ImmutableSet.of(taskInfo.getUuid().toString()));
    return commissioner
        .buildTaskStatus(
            customerTask,
            Collections.emptyList(),
            owners,
            owners,
            Collections.emptySet(),
            ImmutableMap.of(universeUuid, customerTask))
        .orElseThrow(() -> new AssertionError("expected task status"))
        .get("canRollback")
        .asBoolean();
  }

  /** Runs a rollback of the seeded failed resize and aborts it at its last instance change. */
  private TaskInfo abortRollbackAtLastInstanceChange(ResizeNodeParams rollbackParams)
      throws InterruptedException {
    rollbackParams.expectedUniverseVersion = -1;
    rollbackParams.creatingUser = defaultUser;
    rollbackParams.sleepAfterMasterRestartMillis = 5;
    rollbackParams.sleepAfterTServerRestartMillis = 5;
    TestUtils.setFakeHttpContext(defaultUser);
    setPausePosition(5);
    UUID taskUUID = commissioner.submit(TaskType.RollbackResizeNode, rollbackParams);
    CustomerTask.create(
        defaultCustomer,
        defaultUniverse.getUniverseUUID(),
        taskUUID,
        CustomerTask.TargetType.Universe,
        CustomerTask.TaskType.RollbackResizeNode,
        "fake-name");
    CommissionerBaseTest.waitForTaskPaused(taskUUID, commissioner);
    TaskInfo taskInfo = TaskInfo.getOrBadRequest(taskUUID);
    int i = 0;
    int lastNodeUpdatePosition = 0;
    for (TaskInfo subTask : taskInfo.getSubTasks()) {
      if (subTask.getTaskType() == TaskType.ChangeInstanceType) {
        lastNodeUpdatePosition = i;
      }
      i++;
    }
    setAbortPosition(lastNodeUpdatePosition);
    commissioner.resumeTask(taskUUID);
    taskInfo = waitForTask(taskUUID);
    assertEquals(Aborted, taskInfo.getTaskState());
    clearAbortOrPausePositions();
    return taskInfo;
  }

  @Test
  public void testRollbackRejectedWhenCheckpointCrossed() {
    seedFailedResize(/* changeInstance */ true, /* growVolume */ true, /* changeIops */ false);
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> {
              StateTransitionDetails details = u.getStateTransitionDetails();
              details.setRollbackSafe(false);
              u.setStateTransitionDetails(details);
            });
    PlatformServiceException ex =
        assertThrows(PlatformServiceException.class, () -> submitRollback(createRollbackParams()));
    assertThat(ex.getMessage(), containsString("rollback checkpoint was crossed"));
  }

  @Test
  public void testRollbackRevertsInstanceWhenCloudChangedButYbaPersistAborted() {
    // ChangeInstanceType succeeded in cloud; UpdateUniverseFields never ran. YBA still at before.
    seedFailedResize(/* changeInstance */ false, /* growVolume */ false, /* changeIops */ false);
    // Delta still captured an instance change intent on freeze.
    UniverseDefinitionTaskParams before =
        Json.fromJson(
            Json.toJson(
                Universe.getOrBadRequest(defaultUniverse.getUniverseUUID()).getUniverseDetails()),
            UniverseDefinitionTaskParams.class);
    // Rebuild delta as if freeze saw an instance-type target while universe never persisted it.
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> {
              UniverseDefinitionTaskParams target =
                  Json.fromJson(
                      Json.toJson(u.getUniverseDetails()), UniverseDefinitionTaskParams.class);
              target.getPrimaryCluster().userIntent.instanceType = NEW_INSTANCE_TYPE;
              JsonNode delta = DeltaEvaluator.buildDeltaJsonTree(before, target);
              u.setStateTransitionDetails(new StateTransitionDetails(true, delta));
            });
    stubCloudState(
        NEW_INSTANCE_TYPE,
        DEFAULT_DISK_IOPS,
        DEFAULT_DISK_THROUGHPUT,
        DEFAULT_VOLUME_SIZE,
        Instant.now().minus(Duration.ofHours(48)));

    TaskInfo taskInfo = submitRollback(createRollbackParams());
    assertEquals(Success, taskInfo.getTaskState());
    long changeInstanceCount =
        taskInfo.getSubTasks().stream()
            .filter(t -> t.getTaskType() == TaskType.ChangeInstanceType)
            .count();
    assertTrue(changeInstanceCount > 0);
  }

  @Test
  public void testRollbackIssuesDiskUpdateWhenCloudIopsDifferButYbaMatchesBefore() {
    // Disk_Update succeeded; PersistResizeNode aborted. YBA IOPS still at before.
    seedFailedResize(/* changeInstance */ false, /* growVolume */ false, /* changeIops */ false);
    UniverseDefinitionTaskParams before =
        Json.fromJson(
            Json.toJson(
                Universe.getOrBadRequest(defaultUniverse.getUniverseUUID()).getUniverseDetails()),
            UniverseDefinitionTaskParams.class);
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> {
              UniverseDefinitionTaskParams target =
                  Json.fromJson(
                      Json.toJson(u.getUniverseDetails()), UniverseDefinitionTaskParams.class);
              target.getPrimaryCluster().userIntent.deviceInfo.diskIops = NEW_DISK_IOPS;
              target.getPrimaryCluster().userIntent.deviceInfo.throughput = NEW_DISK_THROUGHPUT;
              JsonNode delta = DeltaEvaluator.buildDeltaJsonTree(before, target);
              u.setStateTransitionDetails(new StateTransitionDetails(true, delta));
            });
    stubCloudState(
        DEFAULT_INSTANCE_TYPE,
        NEW_DISK_IOPS,
        NEW_DISK_THROUGHPUT,
        DEFAULT_VOLUME_SIZE,
        Instant.now().minus(Duration.ofHours(48)));

    ResizeNodeParams rollbackParams = createRollbackParams();
    rollbackParams.getPrimaryCluster().userIntent.deviceInfo.diskIops = DEFAULT_DISK_IOPS;
    rollbackParams.getPrimaryCluster().userIntent.deviceInfo.throughput = DEFAULT_DISK_THROUGHPUT;
    TaskInfo taskInfo = submitRollback(rollbackParams);
    assertEquals(Success, taskInfo.getTaskState());
    long diskUpdates =
        taskInfo.getSubTasks().stream()
            .filter(t -> t.getTaskType() == TaskType.InstanceActions)
            .filter(t -> "Disk_Update".equals(t.getTaskParams().path("type").asText()))
            .count();
    assertTrue(diskUpdates > 0);
  }

  @Test
  public void testRollbackSetsNodesLiveAfterIopsOnlyResizeFailedBeforeDiskUpdate() {
    TaskInfo taskInfo = rollbackIopsOnlyResizeFailedInDiskUpdate(null);
    assertEquals(Success, taskInfo.getTaskState());
    assertTrue(diskUpdates(taskInfo).isEmpty());
    assertAllNodesLive();
  }

  @Test
  public void testRollbackSetsNodesLiveAfterIopsOnlyResizeFailedOnSomeNodes() {
    String changedNode = firstNodeName();
    TaskInfo taskInfo = rollbackIopsOnlyResizeFailedInDiskUpdate(changedNode);
    assertEquals(Success, taskInfo.getTaskState());
    // Only the node whose disk the failed resize changed gets its old IOPS back.
    assertEquals(
        Collections.singletonList(changedNode),
        diskUpdates(taskInfo).stream()
            .map(t -> t.getTaskParams().path("nodeName").asText())
            .collect(Collectors.toList()));
    assertAllNodesLive();
  }

  @Test
  public void testRollbackLeavesNodeResizingWhenItsTserverIsDown() {
    NodeDetails downNode =
        Universe.getOrBadRequest(defaultUniverse.getUniverseUUID()).getNode(firstNodeName());
    when(mockClient.waitForServer(
            eq(HostAndPort.fromParts(downNode.cloudInfo.private_ip, downNode.tserverRpcPort)),
            anyLong()))
        .thenReturn(false);
    TaskInfo taskInfo = rollbackIopsOnlyResizeFailedInDiskUpdate(null);
    assertEquals(Failure, taskInfo.getTaskState());
    assertEquals(
        NodeDetails.NodeState.Resizing,
        Universe.getOrBadRequest(defaultUniverse.getUniverseUUID())
            .getNode(downNode.nodeName)
            .state);
  }

  @Test
  public void testRollbackStartsNodeLeftStoppedByGFlagsRestartBeforeSettingItLive() {
    // The failed resize's rolling gflags restart stopped this node and left it Resizing. The
    // rollback's own gflags restart must start it before it is set Live.
    SpecificGFlags beforeFlags =
        SpecificGFlags.construct(Map.of("master-before", "1"), Map.of("tserver-before", "2"));
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u ->
                u.getUniverseDetails().getPrimaryCluster().userIntent.specificGFlags = beforeFlags);
    seedFailedResize(/* changeInstance */ false, /* growVolume */ false, /* changeIops */ false);
    seedFailedResizeTargetGFlags(
        SpecificGFlags.construct(Map.of("master-before", "5"), Map.of("added-tserver", "y")));
    String stoppedNode = firstNodeName();
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> u.getNode(stoppedNode).state = NodeDetails.NodeState.Resizing);
    stubCloudState(
        DEFAULT_INSTANCE_TYPE,
        DEFAULT_DISK_IOPS,
        DEFAULT_DISK_THROUGHPUT,
        DEFAULT_VOLUME_SIZE,
        Instant.now().minus(Duration.ofHours(48)));

    ResizeNodeParams rollbackParams = createRollbackParams();
    rollbackParams.getPrimaryCluster().userIntent.specificGFlags = beforeFlags;
    rollbackParams.masterGFlags = new HashMap<>();
    rollbackParams.tserverGFlags = new HashMap<>();
    TaskInfo taskInfo = submitRollback(rollbackParams);
    assertEquals(Success, taskInfo.getTaskState());

    List<TaskInfo> subTasks = taskInfo.getSubTasks();
    int firstStart = -1;
    int firstLive = -1;
    for (int i = 0; i < subTasks.size(); i++) {
      TaskInfo t = subTasks.get(i);
      if (firstStart < 0 && isServerCtl(t, stoppedNode, "start")) {
        firstStart = i;
      }
      if (firstLive < 0
          && t.getTaskType() == TaskType.SetNodeState
          && stoppedNode.equals(t.getTaskParams().path("nodeName").asText())
          && "Live".equals(t.getTaskParams().path("state").asText())) {
        firstLive = i;
      }
    }
    assertTrue("no start for " + stoppedNode, firstStart >= 0);
    assertTrue(stoppedNode + " set Live before it was started", firstLive > firstStart);
    assertAllNodesLive();
  }

  /**
   * PLAT-23888: an IOPS-only resize sets every node Resizing, then fails in Disk_Update before
   * persisting the new intent, so YBA still matches before. The cloud matches before too, except on
   * {@code changedNode} (if any), whose disk the failed resize did change. Rolls it back.
   */
  private TaskInfo rollbackIopsOnlyResizeFailedInDiskUpdate(@Nullable String changedNode) {
    seedFailedResize(/* changeInstance */ false, /* growVolume */ false, /* changeIops */ false);
    UniverseDefinitionTaskParams before =
        Json.fromJson(
            Json.toJson(
                Universe.getOrBadRequest(defaultUniverse.getUniverseUUID()).getUniverseDetails()),
            UniverseDefinitionTaskParams.class);
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> {
              UniverseDefinitionTaskParams target =
                  Json.fromJson(
                      Json.toJson(u.getUniverseDetails()), UniverseDefinitionTaskParams.class);
              target.getPrimaryCluster().userIntent.deviceInfo.diskIops = NEW_DISK_IOPS;
              target.getPrimaryCluster().userIntent.deviceInfo.throughput = NEW_DISK_THROUGHPUT;
              JsonNode delta = DeltaEvaluator.buildDeltaJsonTree(before, target);
              u.setStateTransitionDetails(new StateTransitionDetails(true, delta));
              u.getNodes().forEach(n -> n.state = NodeDetails.NodeState.Resizing);
            });
    Instant lastModification = Instant.now().minus(Duration.ofHours(48));
    stubCloudState(
        DEFAULT_INSTANCE_TYPE,
        DEFAULT_DISK_IOPS,
        DEFAULT_DISK_THROUGHPUT,
        DEFAULT_VOLUME_SIZE,
        lastModification);
    if (changedNode != null) {
      lenient()
          .when(
              cloudAPI.describeNodeDataDiskSpec(
                  any(), argThat(n -> n != null && changedNode.equals(n.nodeName))))
          .thenReturn(
              Optional.of(
                  new CloudAPI.NodeDiskSpec(
                      DEFAULT_INSTANCE_TYPE,
                      NEW_DISK_IOPS,
                      NEW_DISK_THROUGHPUT,
                      DEFAULT_VOLUME_SIZE,
                      lastModification)));
    }

    ResizeNodeParams rollbackParams = createRollbackParams();
    rollbackParams.getPrimaryCluster().userIntent.deviceInfo.diskIops = DEFAULT_DISK_IOPS;
    rollbackParams.getPrimaryCluster().userIntent.deviceInfo.throughput = DEFAULT_DISK_THROUGHPUT;
    return submitRollback(rollbackParams);
  }

  private static List<TaskInfo> diskUpdates(TaskInfo taskInfo) {
    return taskInfo.getSubTasks().stream()
        .filter(t -> t.getTaskType() == TaskType.InstanceActions)
        .filter(t -> "Disk_Update".equals(t.getTaskParams().path("type").asText()))
        .collect(Collectors.toList());
  }

  private void assertAllNodesLive() {
    for (NodeDetails node :
        Universe.getOrBadRequest(defaultUniverse.getUniverseUUID()).getNodes()) {
      assertEquals(node.nodeName, NodeDetails.NodeState.Live, node.state);
    }
  }

  @Test
  public void testRollbackRefusesUnknownTserver() {
    seedFailedResize(/* changeInstance */ true, /* growVolume */ false, /* changeIops */ false);
    enableClusterConsistencyCheck();
    List<String> liveIps = tserverIps();
    liveIps.add("10.9.9.9");
    stubLiveTabletServers(liveIps);

    ResizeNodeParams rollbackParams = createRollbackParams();
    // Precheck-only, so the failing check doesn't retry for its full two minutes.
    rollbackParams.setRunOnlyPrechecks(true);
    TaskInfo taskInfo = submitRollback(rollbackParams);
    assertEquals(Failure, taskInfo.getTaskState());
    TaskInfo check =
        taskInfo.getSubTasks().stream()
            .filter(t -> t.getTaskType() == TaskType.CheckForClusterServers)
            .findFirst()
            .orElseThrow();
    assertEquals(Failure, check.getTaskState());
    assertThat(check.getErrorMessage(), containsString("Unexpected TSERVER: 10.9.9.9"));
  }

  @Test
  public void testRollbackConsistencyCheckAllowsStoppedTserver() {
    // One of three masters left stopped: the others still elect a leader, so the check runs.
    seedFailedResize(/* changeInstance */ true, /* growVolume */ false, /* changeIops */ false);
    String stoppedNode = firstNodeName();
    markLeftStopped(Set.of(stoppedNode));
    enableClusterConsistencyCheck();
    List<String> liveIps = tserverIps();
    liveIps.remove(
        Universe.getOrBadRequest(defaultUniverse.getUniverseUUID())
            .getNode(stoppedNode)
            .cloudInfo
            .private_ip);
    stubLiveTabletServers(liveIps);

    TaskInfo taskInfo = submitRollback(createRollbackParams());
    assertEquals(Success, taskInfo.getTaskState());
    assertTrue(
        taskInfo.getSubTasks().stream()
            .anyMatch(t -> t.getTaskType() == TaskType.CheckForClusterServers));
    assertTrue(startsServer(taskInfo, stoppedNode));
  }

  @Test
  public void testRollbackConsistencyCheckRefusesWithNoMasterLeader() throws Exception {
    // As on RF1, where the only master is left stopped: with no master leader, the consistency
    // check fails and refuses the rollback.
    seedFailedResize(/* changeInstance */ true, /* growVolume */ false, /* changeIops */ false);
    Set<String> stoppedMasters =
        Universe.getOrBadRequest(defaultUniverse.getUniverseUUID()).getMasters().stream()
            .limit(2)
            .map(n -> n.nodeName)
            .collect(Collectors.toSet());
    markLeftStopped(stoppedMasters);
    enableClusterConsistencyCheck();
    when(mockClient.getLeaderMasterHostAndPort()).thenReturn(null);

    ResizeNodeParams rollbackParams = createRollbackParams();
    rollbackParams.setRunOnlyPrechecks(true);
    TaskInfo taskInfo = submitRollback(rollbackParams);
    assertEquals(Failure, taskInfo.getTaskState());
    assertEquals(
        Failure,
        taskInfo.getSubTasks().stream()
            .filter(t -> t.getTaskType() == TaskType.CheckForClusterServers)
            .findFirst()
            .orElseThrow()
            .getTaskState());
  }

  @Test
  public void testRollbackRunsConsistencyCheckAfterIopsAndGFlagsResizeFailedInDiskUpdate() {
    // Disk_Update set every node Resizing with its processes up and failed before the gflags
    // restart. The rollback restarts every master to revert the gflags, but they have a leader.
    SpecificGFlags beforeFlags =
        SpecificGFlags.construct(Map.of("master-before", "1"), Map.of("tserver-before", "2"));
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u ->
                u.getUniverseDetails().getPrimaryCluster().userIntent.specificGFlags = beforeFlags);
    seedFailedResize(/* changeInstance */ false, /* growVolume */ false, /* changeIops */ true);
    seedFailedResizeTargetGFlags(
        SpecificGFlags.construct(Map.of("master-before", "5"), Map.of("added-tserver", "y")));
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> u.getNodes().forEach(n -> n.state = NodeDetails.NodeState.Resizing));
    stubCloudState(
        DEFAULT_INSTANCE_TYPE,
        NEW_DISK_IOPS,
        NEW_DISK_THROUGHPUT,
        DEFAULT_VOLUME_SIZE,
        Instant.now().minus(Duration.ofHours(48)));
    enableClusterConsistencyCheck();
    stubLiveTabletServers(tserverIps());

    ResizeNodeParams rollbackParams = createRollbackParams();
    rollbackParams.getPrimaryCluster().userIntent.specificGFlags = beforeFlags;
    rollbackParams.masterGFlags = new HashMap<>();
    rollbackParams.tserverGFlags = new HashMap<>();
    rollbackParams.getPrimaryCluster().userIntent.deviceInfo.diskIops = DEFAULT_DISK_IOPS;
    rollbackParams.getPrimaryCluster().userIntent.deviceInfo.throughput = DEFAULT_DISK_THROUGHPUT;
    rollbackParams.setRunOnlyPrechecks(true);
    TaskInfo taskInfo = submitRollback(rollbackParams);
    assertEquals(Success, taskInfo.getTaskState());
    assertTrue(
        taskInfo.getSubTasks().stream()
            .anyMatch(t -> t.getTaskType() == TaskType.CheckForClusterServers));
  }

  @Test
  public void testRollbackSkipNodeChecksSkipsConsistencyCheck() {
    seedFailedResize(/* changeInstance */ true, /* growVolume */ false, /* changeIops */ false);
    enableClusterConsistencyCheck();
    List<String> liveIps = tserverIps();
    liveIps.add("10.9.9.9");
    stubLiveTabletServers(liveIps);

    ResizeNodeParams rollbackParams = createRollbackParams();
    rollbackParams.skipNodeChecks = true;
    rollbackParams.setRunOnlyPrechecks(true);
    TaskInfo taskInfo = submitRollback(rollbackParams);
    assertEquals(Success, taskInfo.getTaskState());
    assertTrue(
        taskInfo.getSubTasks().stream()
            .noneMatch(t -> t.getTaskType() == TaskType.CheckForClusterServers));
  }

  @Test
  public void testDiskOnlyRollbackSkipsConsistencyCheck() {
    // The forward disk-only resize skips its prechecks, and so does reverting it.
    seedFailedResize(/* changeInstance */ false, /* growVolume */ false, /* changeIops */ true);
    stubCloudState(
        DEFAULT_INSTANCE_TYPE,
        NEW_DISK_IOPS,
        NEW_DISK_THROUGHPUT,
        DEFAULT_VOLUME_SIZE,
        Instant.now().minus(Duration.ofHours(48)));
    enableClusterConsistencyCheck();
    List<String> liveIps = tserverIps();
    liveIps.add("10.9.9.9");
    stubLiveTabletServers(liveIps);

    ResizeNodeParams rollbackParams = createRollbackParams();
    rollbackParams.getPrimaryCluster().userIntent.deviceInfo.diskIops = DEFAULT_DISK_IOPS;
    rollbackParams.getPrimaryCluster().userIntent.deviceInfo.throughput = DEFAULT_DISK_THROUGHPUT;
    rollbackParams.setRunOnlyPrechecks(true);
    TaskInfo taskInfo = submitRollback(rollbackParams);
    assertEquals(Success, taskInfo.getTaskState());
    assertTrue(
        taskInfo.getSubTasks().stream()
            .noneMatch(t -> t.getTaskType() == TaskType.CheckForClusterServers));
  }

  /** The failed resize stopped these nodes, then failed back on the before type. */
  private void markLeftStopped(Set<String> nodeNames) {
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u ->
                nodeNames.forEach(
                    name -> {
                      NodeDetails node = u.getNode(name);
                      node.cloudInfo.instance_type = DEFAULT_INSTANCE_TYPE;
                      node.state = NodeDetails.NodeState.Resizing;
                    }));
  }

  private void enableClusterConsistencyCheck() {
    factory
        .forUniverse(defaultUniverse)
        .setValue(UniverseConfKeys.verifyClusterStateBeforeTask.getKey(), "true");
  }

  private List<String> tserverIps() {
    return Universe.getOrBadRequest(defaultUniverse.getUniverseUUID()).getNodes().stream()
        .filter(n -> n.isTserver)
        .map(n -> n.cloudInfo.private_ip)
        .sorted()
        .collect(Collectors.toCollection(ArrayList::new));
  }

  private void stubLiveTabletServers(List<String> ips) {
    List<TabletServerInfo> servers = new ArrayList<>();
    for (String ip : ips) {
      TabletServerInfo info = new TabletServerInfo();
      info.setPrivateRpcAddress(HostAndPort.fromParts(ip, 9100));
      servers.add(info);
    }
    ListLiveTabletServersResponse response = mock(ListLiveTabletServersResponse.class);
    when(response.getTabletServers()).thenReturn(servers);
    try {
      when(mockClient.listLiveTabletServers()).thenReturn(response);
    } catch (Exception e) {
      throw new RuntimeException(e);
    }
  }

  /**
   * Snapshot current details as {@code before}, move the universe to the failed-resize target, and
   * write {@code state_transition_details} plus a failed ResizeNode {@code TaskInfo} as the
   * placement-modification owner.
   */
  private void seedFailedResize(boolean changeInstance, boolean growVolume, boolean changeIops) {
    UniverseDefinitionTaskParams before =
        Json.fromJson(
            Json.toJson(
                Universe.getOrBadRequest(defaultUniverse.getUniverseUUID()).getUniverseDetails()),
            UniverseDefinitionTaskParams.class);
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> {
              UserIntent intent = u.getUniverseDetails().getPrimaryCluster().userIntent;
              if (changeInstance) {
                intent.instanceType = NEW_INSTANCE_TYPE;
                u.getNodes().forEach(n -> n.cloudInfo.instance_type = NEW_INSTANCE_TYPE);
              }
              if (growVolume) {
                intent.deviceInfo.volumeSize = NEW_VOLUME_SIZE;
              }
              if (changeIops) {
                intent.deviceInfo.diskIops = NEW_DISK_IOPS;
                intent.deviceInfo.throughput = NEW_DISK_THROUGHPUT;
              }
            });
    UniverseDefinitionTaskParams target =
        Json.fromJson(
            Json.toJson(
                Universe.getOrBadRequest(defaultUniverse.getUniverseUUID()).getUniverseDetails()),
            UniverseDefinitionTaskParams.class);
    JsonNode delta = DeltaEvaluator.buildDeltaJsonTree(before, target);
    failedResizeTaskUuid = persistFailedResizeTask();
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> {
              u.setStateTransitionDetails(new StateTransitionDetails(true, delta));
              u.getUniverseDetails().placementModificationTaskUuid = failedResizeTaskUuid;
              u.getUniverseDetails().updateSucceeded = false;
              u.getUniverseDetails().updateInProgress = false;
            });
  }

  private UUID persistFailedResizeTask() {
    TaskInfo taskInfo = new TaskInfo(TaskType.ResizeNode, null);
    taskInfo.setTaskParams(Json.newObject());
    taskInfo.setOwner("");
    taskInfo.setYbaVersion(Util.getYbaVersion());
    taskInfo.setTaskState(TaskInfo.State.Failure);
    taskInfo.save();
    return taskInfo.getUuid();
  }

  /**
   * Rebuilds the freeze-captured delta so its target carries {@code targetFlags}. Matches what
   * {@link ResizeNode#getTargetUniverseDetails()} records for a specificGFlags resize.
   */
  private void seedFailedResizeTargetGFlags(SpecificGFlags targetFlags) {
    Universe universe = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    StateTransitionDetails details = universe.getStateTransitionDetails();
    UniverseDefinitionTaskParams before = details.getBeforeUniverseDetails();
    UniverseDefinitionTaskParams target = details.getTargetUniverseDetails();
    target.getPrimaryCluster().userIntent.specificGFlags = targetFlags;
    JsonNode delta = DeltaEvaluator.buildDeltaJsonTree(before, target);
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> u.setStateTransitionDetails(new StateTransitionDetails(true, delta)));
  }

  /**
   * Rebuilds the freeze-captured delta so its target carries legacy top-level gflag maps. Matches
   * what {@link ResizeNode#getTargetUniverseDetails()} records for a non-specificGFlags resize.
   */
  private void seedFailedResizeTargetLegacyGFlags(
      Map<String, String> targetMaster, Map<String, String> targetTserver) {
    Universe universe = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    StateTransitionDetails details = universe.getStateTransitionDetails();
    UniverseDefinitionTaskParams before = details.getBeforeUniverseDetails();
    UniverseDefinitionTaskParams target = details.getTargetUniverseDetails();
    UserIntent targetIntent = target.getPrimaryCluster().userIntent;
    targetIntent.specificGFlags = null;
    targetIntent.masterGFlags = targetMaster;
    targetIntent.tserverGFlags = targetTserver;
    JsonNode delta = DeltaEvaluator.buildDeltaJsonTree(before, target);
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> u.setStateTransitionDetails(new StateTransitionDetails(true, delta)));
  }

  private List<TaskInfo> gflagConfSubtasks(TaskInfo taskInfo) {
    return taskInfo.getSubTasks().stream()
        .filter(t -> t.getTaskType() == TaskType.AnsibleConfigureServers)
        .filter(t -> "GFlags".equals(t.getTaskParams().path("type").asText()))
        .collect(Collectors.toList());
  }

  private void assertGFlagRevertConfTasks(List<TaskInfo> confUpdates) {
    assertFalse(confUpdates.isEmpty());
    for (TaskInfo conf : confUpdates) {
      @SuppressWarnings("unchecked")
      Map<String, String> gflags = Json.fromJson(conf.getTaskParams().get("gflags"), Map.class);
      String process = conf.getTaskParams().path("properties").path("processType").asText();
      ArrayNode remove = (ArrayNode) conf.getTaskParams().get("gflagsToRemove");
      assertTrue(remove != null && remove.size() > 0);
      if ("MASTER".equals(process)) {
        assertEquals("1", gflags.get("master-before"));
        assertTrue(remove.toString().contains("added-master"));
      } else {
        assertEquals("TSERVER", process);
        assertEquals("2", gflags.get("tserver-before"));
        assertTrue(remove.toString().contains("added-tserver"));
      }
    }
  }

  private ResizeNodeParams createRollbackParams() {
    Universe universe = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    ResizeNodeParams params = new ResizeNodeParams();
    params.setUniverseUUID(universe.getUniverseUUID());
    params.upgradeOption = UpgradeOption.ROLLING_UPGRADE;
    params.clusters =
        Json.fromJson(
                Json.toJson(universe.getUniverseDetails()), UniverseDefinitionTaskParams.class)
            .clusters;
    UserIntent intent = params.getPrimaryCluster().userIntent;
    intent.instanceType = DEFAULT_INSTANCE_TYPE;
    params.setOriginalTaskUUID(failedResizeTaskUuid);
    if (failedResizeTaskUuid != null) {
      TaskInfo.maybeGet(failedResizeTaskUuid)
          .ifPresent(ti -> params.setFailedTaskCreateTime(ti.getCreateTime()));
    }
    return params;
  }

  private void setDefaultIntent() {
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            universe -> {
              UserIntent userIntent = universe.getUniverseDetails().getPrimaryCluster().userIntent;
              userIntent.deviceInfo = new DeviceInfo();
              userIntent.deviceInfo.numVolumes = 1;
              userIntent.deviceInfo.volumeSize = DEFAULT_VOLUME_SIZE;
              userIntent.deviceInfo.diskIops = DEFAULT_DISK_IOPS;
              userIntent.deviceInfo.throughput = DEFAULT_DISK_THROUGHPUT;
              userIntent.deviceInfo.storageType = PublicCloudConstants.StorageType.GP3;
              userIntent.instanceType = DEFAULT_INSTANCE_TYPE;
              userIntent.provider = defaultProvider.getUuid().toString();
              universe
                  .getNodes()
                  .forEach(node -> node.cloudInfo.instance_type = DEFAULT_INSTANCE_TYPE);
            });
  }

  private String firstNodeName() {
    return Universe.getOrBadRequest(defaultUniverse.getUniverseUUID()).getNodes().stream()
        .findFirst()
        .orElseThrow()
        .nodeName;
  }

  /**
   * Cloud instance types per node, starting from YBA's and following every ChangeInstanceType the
   * test runs.
   */
  private Map<String, String> cloudTypesFromYba() {
    Map<String, String> cloudTypes = new HashMap<>();
    Universe.getOrBadRequest(defaultUniverse.getUniverseUUID())
        .getNodes()
        .forEach(n -> cloudTypes.put(n.nodeName, n.cloudInfo.instance_type));
    lenient()
        .when(cloudAPI.describeNodeDataDiskSpec(any(), any()))
        .thenAnswer(
            invocation -> {
              NodeDetails node = invocation.getArgument(1);
              return Optional.of(
                  new CloudAPI.NodeDiskSpec(
                      cloudTypes.get(node.nodeName),
                      DEFAULT_DISK_IOPS,
                      DEFAULT_DISK_THROUGHPUT,
                      DEFAULT_VOLUME_SIZE,
                      Instant.now().minus(Duration.ofHours(48))));
            });
    doAnswer(
            invocation -> {
              ChangeInstanceType.Params params = invocation.getArgument(1);
              cloudTypes.put(params.nodeName, params.instanceType);
              return new ShellResponse();
            })
        .when(mockNodeManager)
        .nodeCommand(eq(NodeManager.NodeCommandType.Change_Instance_Type), any());
    return cloudTypes;
  }

  private static boolean isChangeInstanceTypeOf(TaskInfo subTask, String nodeName) {
    return subTask.getTaskType() == TaskType.ChangeInstanceType
        && nodeName.equals(subTask.getTaskParams().path("nodeName").asText());
  }

  private static boolean changesInstanceType(TaskInfo taskInfo, String nodeName) {
    return taskInfo.getSubTasks().stream().anyMatch(t -> isChangeInstanceTypeOf(t, nodeName));
  }

  private static boolean startsServer(TaskInfo taskInfo, String nodeName) {
    return taskInfo.getSubTasks().stream().anyMatch(t -> isServerCtl(t, nodeName, "start"));
  }

  /** A server start/stop subtask, on {@code nodeName} or on any node when it is null. */
  private static boolean isServerCtl(TaskInfo subTask, String nodeName, String command) {
    return subTask.getTaskType() == TaskType.AnsibleClusterServerCtl
        && (nodeName == null || nodeName.equals(subTask.getTaskParams().path("nodeName").asText()))
        && command.equals(subTask.getTaskParams().path("command").asText());
  }

  private void assertAllNodesLiveAtBeforeType(Map<String, String> cloudTypes) {
    Universe universe = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    for (NodeDetails node : universe.getNodes()) {
      assertEquals(node.nodeName, NodeDetails.NodeState.Live, node.state);
      assertEquals(DEFAULT_INSTANCE_TYPE, node.cloudInfo.instance_type);
      assertEquals(DEFAULT_INSTANCE_TYPE, cloudTypes.get(node.nodeName));
    }
  }

  private TaskInfo submitRollback(ResizeNodeParams requestParams) {
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
    return submitTask(requestParams, TaskType.RollbackResizeNode, commissioner, -1);
  }

  private void createInstanceType(UUID providerId, String type) {
    InstanceType.InstanceTypeDetails instanceTypeDetails = new InstanceType.InstanceTypeDetails();
    InstanceType.VolumeDetails volumeDetails = new InstanceType.VolumeDetails();
    volumeDetails.volumeType = InstanceType.VolumeType.SSD;
    volumeDetails.volumeSizeGB = 100;
    volumeDetails.mountPath = "/";
    instanceTypeDetails.volumeDetailsList = Collections.singletonList(volumeDetails);
    InstanceType.upsert(providerId, type, 1, 100d, instanceTypeDetails);
  }

  @Test
  public void testRollbackOnInstanceStoreNodesHasNoDiskUpdate() {
    // PLAT-23245: on instance-store nodes the cloud reports no data disks. Rollback still runs and
    // never tries to modify disks the node doesn't have.
    String instanceStoreType = "c5d.large";
    createInstanceType(defaultProvider.getUuid(), instanceStoreType);
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> {
              UserIntent intent = u.getUniverseDetails().getPrimaryCluster().userIntent;
              intent.instanceType = instanceStoreType;
              intent.deviceInfo.storageType = null;
              u.getNodes().forEach(n -> n.cloudInfo.instance_type = instanceStoreType);
            });
    seedFailedResize(/* changeInstance */ false, /* growVolume */ false, /* changeIops */ false);
    lenient()
        .when(cloudAPI.describeNodeDataDiskSpec(any(), any()))
        .thenReturn(Optional.of(CloudAPI.NodeDiskSpec.instanceOnly(instanceStoreType)));

    ResizeNodeParams rollbackParams = createRollbackParams();
    rollbackParams.getPrimaryCluster().userIntent.instanceType = instanceStoreType;
    rollbackParams.getPrimaryCluster().userIntent.deviceInfo.storageType = null;
    TaskInfo taskInfo = submitRollback(rollbackParams);
    assertEquals(Success, taskInfo.getTaskState());
    assertTrue(
        taskInfo.getSubTasks().stream()
            .noneMatch(
                t ->
                    t.getTaskType() == TaskType.ChangeInstanceType
                        || (t.getTaskType() == TaskType.InstanceActions
                            && "Disk_Update".equals(t.getTaskParams().path("type").asText()))));
  }
}
