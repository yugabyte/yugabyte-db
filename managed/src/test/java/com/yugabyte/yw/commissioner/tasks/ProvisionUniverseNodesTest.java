// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks;

import static com.yugabyte.yw.common.ModelFactory.createUniverse;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNotEquals;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.argThat;
import static org.mockito.Mockito.lenient;

import com.fasterxml.jackson.databind.JsonNode;
import com.google.common.collect.ImmutableList;
import com.google.common.collect.ImmutableSet;
import com.yugabyte.yw.commissioner.Common;
import com.yugabyte.yw.common.ApiUtils;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.NodeUniverseContext;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.ShellResponse;
import com.yugabyte.yw.common.TestUtils;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.forms.ProvisionUniverseNodesParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.models.AvailabilityZone;
import com.yugabyte.yw.models.CustomerTask;
import com.yugabyte.yw.models.ProviderDetails;
import com.yugabyte.yw.models.Region;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.Users;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.NodeDetails.NodeState;
import com.yugabyte.yw.models.helpers.TaskType;
import java.util.List;
import java.util.Objects;
import java.util.Set;
import java.util.UUID;
import java.util.function.Predicate;
import java.util.stream.Collectors;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.mockito.junit.MockitoJUnitRunner;

@RunWith(MockitoJUnitRunner.class)
public class ProvisionUniverseNodesTest extends CommissionerBaseTest {

  // Verified safe to reuse the application across this class' methods (green strict-stubs + green
  // assertions) despite the strict MockitoJUnitRunner. See reuseAppDespiteStrictMockito().
  @Override
  protected boolean reuseAppDespiteStrictMockito() {
    return true;
  }

  private Universe defaultUniverse;

  @Before
  public void setUp() {
    Region region = Region.create(defaultProvider, "region-1", "Region 1", "yb-image-1");
    AvailabilityZone.createOrThrow(region, "az-1", "AZ 1", "subnet-1");
    UserIntent userIntent = new UserIntent();
    userIntent.numNodes = 3;

    TestUtils.initUserIntent(
        userIntent,
        defaultProvider.getUuid(),
        Common.CloudType.aws,
        ApiUtils.UTIL_INST_TYPE,
        ApiUtils.getDummyDeviceInfo(1, 100),
        "demo-access");

    userIntent.ybSoftwareVersion = "yb-version";
    userIntent.replicationFactor = 3;
    userIntent.regionList = ImmutableList.of(region.getUuid());
    defaultUniverse = createUniverse(defaultCustomer.getId());
    Universe.saveDetails(
        defaultUniverse.getUniverseUUID(),
        ApiUtils.mockUniverseUpdater(userIntent, true /* setMasters */));
    defaultUniverse = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    // Leader blacklist is the default, but set it explicitly so these tests own the contract.
    factory
        .forUniverse(defaultUniverse)
        .setValue(UniverseConfKeys.ybUpgradeBlacklistLeaders.getKey(), "true");
    lenient()
        .when(mockNodeManager.nodeCommand(any(), any()))
        .thenReturn(ShellResponse.create(ShellResponse.ERROR_CODE_SUCCESS, "{}"));
  }

  private TaskInfo submitTask(ProvisionUniverseNodesParams taskParams) {
    try {
      UUID taskUUID = commissioner.submit(TaskType.ProvisionUniverseNodes, taskParams);
      return waitForTask(taskUUID);
    } catch (InterruptedException e) {
      throw new RuntimeException(e);
    }
  }

  private ProvisionUniverseNodesParams createTaskParams() {
    ProvisionUniverseNodesParams params = new ProvisionUniverseNodesParams();
    params.setUniverseUUID(defaultUniverse.getUniverseUUID());
    params.clusters = defaultUniverse.getUniverseDetails().clusters;
    return params;
  }

  private void setupOnPremUniverse(boolean skipProvisioning) {
    Region onPremRegion =
        Region.create(onPremProvider, "onprem-region-1", "OnPrem Region 1", "yb-image-1");
    AvailabilityZone.createOrThrow(onPremRegion, "onprem-az-1", "OnPrem AZ 1", "subnet-1");
    ProviderDetails details = onPremProvider.getDetails();
    details.skipProvisioning = skipProvisioning;
    onPremProvider.setDetails(details);
    onPremProvider.save();
    Universe.saveDetails(
        defaultUniverse.getUniverseUUID(),
        universe -> {
          UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
          UserIntent userIntent = universeDetails.getPrimaryCluster().userIntent;
          TestUtils.existingProviderInitializer(userIntent)
              .setProviderUUID(onPremProvider.getUuid())
              .setProviderType(Common.CloudType.onprem);
          userIntent.regionList = ImmutableList.of(onPremRegion.getUuid());
        });
    defaultUniverse = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
  }

  @Test
  public void testValidateParamsOnpremSkipProvisioningRejected() {
    setupOnPremUniverse(true /* skipProvisioning */);
    ProvisionUniverseNodesParams params = createTaskParams();
    assertThrows(PlatformServiceException.class, () -> submitTask(params));
  }

  @Test
  public void testValidateParamsOnpremNoSkipProvisioningAllowed() {
    setupOnPremUniverse(false /* skipProvisioning */);
    ProvisionUniverseNodesParams params = createTaskParams();
    TaskInfo taskInfo = submitTask(params);
  }

  @Test
  public void testOnpremYugabyteSshUserRejected() {
    setupOnPremUniverse(false /* skipProvisioning */);
    onPremProvider.getDetails().sshUser = "yugabyte";
    onPremProvider.save();
    ProvisionUniverseNodesParams params = createTaskParams();
    params.expectedUniverseVersion = -1;
    TaskInfo taskInfo = submitTask(params);
    assertEquals(TaskInfo.State.Failure, taskInfo.getTaskState());
    assertTrue(
        taskInfo.getErrorMessage(),
        taskInfo.getErrorMessage().contains("SSH user cannot be 'yugabyte'"));
  }

  @Test
  public void testValidateParamsAwsProviderAllowed() {
    ProvisionUniverseNodesParams params = createTaskParams();
    TaskInfo taskInfo = submitTask(params);
  }

  // Stubs the ActiveState the node agent scope precheck reads from the yb user's systemd manager.
  private void stubUserLevelNodeAgentState(String activeState) {
    lenient()
        .when(
            mockNodeUniverseManager.runCommand(
                any(NodeUniverseContext.class),
                argThat(
                    (List<String> cmd) ->
                        cmd != null && cmd.stream().anyMatch(a -> a.contains("ActiveState")))))
        .thenReturn(ShellResponse.create(0, "Command output: " + activeState));
  }

  @Test
  public void testUserScopedNodeAgentRejected() {
    // A node agent under the yb user's systemd was installed by node-agent-provision.sh, not by
    // YBA, so the node is user-provisioned and re-provisioning it must be rejected.
    setupOnPremUniverse(false /* skipProvisioning */);
    stubUserLevelNodeAgentState("active");
    ProvisionUniverseNodesParams params = createTaskParams();
    params.expectedUniverseVersion = -1;
    // The node agent scope precheck runs after the generic ones, which cannot pass in this
    // environment; skipping them leaves this check as the only thing that can fail the task.
    params.skipNodeChecks = true;
    TaskInfo taskInfo = submitTask(params);
    assertEquals(TaskInfo.State.Failure, taskInfo.getTaskState());
    // The parent task only reports that the precheck group failed; the reason is on the subtask.
    Set<String> precheckErrors =
        taskInfo.getSubTasks().stream()
            .filter(t -> t.getTaskType() == TaskType.RunNodeCommand)
            .map(TaskInfo::getErrorMessage)
            .filter(Objects::nonNull)
            .collect(Collectors.toSet());
    assertTrue(
        "Expected the node agent scope precheck to reject the node, got: " + precheckErrors,
        precheckErrors.stream().anyMatch(m -> m.contains("user-level node agent")));
  }

  @Test
  public void testRootScopedNodeAgentAllowed() {
    // No user-scoped unit: `systemctl --user show` reports inactive for a unit it does not know.
    setupOnPremUniverse(false /* skipProvisioning */);
    stubUserLevelNodeAgentState("inactive");
    ProvisionUniverseNodesParams params = createTaskParams();
    params.expectedUniverseVersion = -1;
    params.skipNodeChecks = true;
    TaskInfo taskInfo = submitTask(params);
    // The task may still fail later for unrelated reasons in this environment; all that matters is
    // that the node agent scope precheck is not what stopped it.
    Set<String> precheckErrors =
        taskInfo.getSubTasks().stream()
            .filter(t -> t.getTaskType() == TaskType.RunNodeCommand)
            .map(TaskInfo::getErrorMessage)
            .filter(Objects::nonNull)
            .collect(Collectors.toSet());
    assertTrue(
        "A root-scoped node agent must not be rejected, got: " + precheckErrors,
        precheckErrors.isEmpty());
  }

  @Test
  public void testInstallNodeAgentAlwaysReinstalls() {
    ProvisionUniverseNodesParams params = createTaskParams();
    params.expectedUniverseVersion = -1;
    params.sleepAfterMasterRestartMillis = 5;
    params.sleepAfterTServerRestartMillis = 5;
    params.skipNodeChecks = true;
    TaskInfo taskInfo = submitTask(params);
    Set<TaskInfo> installTasks =
        taskInfo.getSubTasks().stream()
            .filter(t -> t.getTaskType() == TaskType.InstallNodeAgent)
            .collect(Collectors.toSet());
    assertFalse("InstallNodeAgent subtasks should be created", installTasks.isEmpty());
    assertTrue(
        "Re-provisioning must reinstall the node agent regardless of its recorded state",
        installTasks.stream().allMatch(t -> getBooleanParam(t, "reinstall")));
  }

  @Test
  public void testRunIneligibleNodeNameRejected() {
    // An unknown node name is rejected up front during params validation.
    ProvisionUniverseNodesParams params = createTaskParams();
    params.nodeNames = ImmutableSet.of("nonexistent-node");
    assertThrows(PlatformServiceException.class, () -> submitTask(params));
  }

  @Test
  public void testRunSpecificNodeNameAccepted() {
    // Only the explicitly requested node must be re-provisioned.
    String firstNodeName = defaultUniverse.getNodes().iterator().next().getNodeName();
    ProvisionUniverseNodesParams params = createTaskParams();
    params.nodeNames = ImmutableSet.of(firstNodeName);
    params.expectedUniverseVersion = -1;
    params.sleepAfterMasterRestartMillis = 5;
    params.sleepAfterTServerRestartMillis = 5;
    params.skipNodeChecks = true;
    TaskInfo taskInfo = submitTask(params);
    assertEquals(ImmutableSet.of(firstNodeName), provisionedNodeNames(taskInfo));
  }

  @Test
  public void testRunEmptyNodeNamesProvisionsAllNodes() {
    // An empty nodeNames set keeps the "all nodes" behavior.
    ProvisionUniverseNodesParams params = createTaskParams();
    params.expectedUniverseVersion = -1;
    params.sleepAfterMasterRestartMillis = 5;
    params.sleepAfterTServerRestartMillis = 5;
    params.skipNodeChecks = true;
    TaskInfo taskInfo = submitTask(params);
    Set<String> allNodeNames =
        defaultUniverse.getNodes().stream()
            .map(NodeDetails::getNodeName)
            .collect(Collectors.toSet());
    assertEquals(allNodeNames, provisionedNodeNames(taskInfo));
  }

  @Test
  public void testRetryAfterAbortSucceeds() throws InterruptedException {
    Users defaultUser = ModelFactory.testUser(defaultCustomer);
    ProvisionUniverseNodesParams params = createTaskParams();
    params.expectedUniverseVersion = -1;
    params.creatingUser = defaultUser;
    params.sleepAfterMasterRestartMillis = 5;
    params.sleepAfterTServerRestartMillis = 5;
    params.skipNodeChecks = true;
    TestUtils.setFakeHttpContext(defaultUser);
    setPausePosition(2);
    UUID taskUUID = commissioner.submit(TaskType.ProvisionUniverseNodes, params);
    CustomerTask.create(
        defaultCustomer,
        defaultUniverse.getUniverseUUID(),
        taskUUID,
        CustomerTask.TargetType.Universe,
        CustomerTask.TaskType.ProvisionUniverseNodes,
        "fake-name");
    waitForTaskPaused(taskUUID);
    setAbortPosition(2);
    commissioner.resumeTask(taskUUID);
    TaskInfo taskInfo = waitForTask(taskUUID);
    assertEquals(TaskInfo.State.Aborted, taskInfo.getTaskState());
    clearAbortOrPausePositions();
    CustomerTask retryTask =
        customerTaskManager.retryCustomerTask(defaultCustomer.getUuid(), taskUUID);
    UUID retryTaskUUID = retryTask.getTaskUUID();
    assertNotEquals(taskUUID, retryTaskUUID);
    waitForTask(retryTaskUUID);
  }

  @Test
  public void testStopSubtasksCreatedWhenNodesLive() {
    // Nodes start Live, so the stop block (stop process and marking the node Stopped) must be
    // created before re-provisioning.
    ProvisionUniverseNodesParams params = createTaskParams();
    params.expectedUniverseVersion = -1;
    params.sleepAfterMasterRestartMillis = 5;
    params.sleepAfterTServerRestartMillis = 5;
    params.skipNodeChecks = true;
    TaskInfo taskInfo = submitTask(params);

    assertTrue(
        "A stop AnsibleClusterServerCtl should be created when nodes are Live",
        taskInfo.getSubTasks().stream()
            .anyMatch(
                t ->
                    t.getTaskType() == TaskType.AnsibleClusterServerCtl
                        && "stop".equals(getStringParam(t, "command"))));
    assertTrue(
        "Nodes should be marked Stopped before re-provisioning",
        taskInfo.getSubTasks().stream()
            .anyMatch(
                t ->
                    t.getTaskType() == TaskType.SetNodeState
                        && NodeState.Stopped.name().equals(getStringParam(t, "state"))));
  }

  @Test
  public void testStopSubtasksSkippedWhenNodesNotLive() {
    // Simulate a retry where a previous attempt already moved the nodes past Live and removed the
    // node agent as part of re-provisioning. The stop block must be skipped so the task stays
    // idempotent (the node agent is mandatory and re-issuing the stop would fail).
    Universe.saveDetails(
        defaultUniverse.getUniverseUUID(),
        universe -> {
          for (NodeDetails node : universe.getNodes()) {
            node.state = NodeState.Reprovisioning;
          }
        });

    ProvisionUniverseNodesParams params = createTaskParams();
    params.expectedUniverseVersion = -1;
    params.sleepAfterMasterRestartMillis = 5;
    params.sleepAfterTServerRestartMillis = 5;
    params.skipNodeChecks = true;
    TaskInfo taskInfo = submitTask(params);

    assertFalse(
        "A stop AnsibleClusterServerCtl should be skipped when nodes are not Live",
        taskInfo.getSubTasks().stream()
            .anyMatch(
                t ->
                    t.getTaskType() == TaskType.AnsibleClusterServerCtl
                        && "stop".equals(getStringParam(t, "command"))));
    assertFalse(
        "Nodes should not be re-marked Stopped when they are not Live",
        taskInfo.getSubTasks().stream()
            .anyMatch(
                t ->
                    t.getTaskType() == TaskType.SetNodeState
                        && NodeState.Stopped.name().equals(getStringParam(t, "state"))));
    // Re-provisioning must still proceed for the node.
    assertTrue(
        "Re-provisioning (SetupYNP) should still be created",
        taskInfo.getSubTasks().stream().anyMatch(t -> t.getTaskType() == TaskType.SetupYNP));
  }

  @Test
  public void testLeaderBlacklistAddedBeforeStopAndRemovedAfterKeyInMemory() {
    // Live nodes: stopProcessesOnNodes must leader-blacklist before stopping tserver, and the
    // start path must clear the blacklist only after WaitForEncryptionKeyInMemory.
    String nodeName = defaultUniverse.getNodes().iterator().next().getNodeName();
    ProvisionUniverseNodesParams params = createTaskParams();
    params.nodeNames = ImmutableSet.of(nodeName);
    params.expectedUniverseVersion = -1;
    params.sleepAfterMasterRestartMillis = 5;
    params.sleepAfterTServerRestartMillis = 5;
    params.skipNodeChecks = true;
    TaskInfo taskInfo = submitTask(params);
    List<TaskInfo> subTasks = taskInfo.getSubTasks();

    int addIdx = indexOfFirst(subTasks, ProvisionUniverseNodesTest::isLeaderBlacklistAdd);
    int waitIdx =
        indexOfFirst(subTasks, t -> t.getTaskType() == TaskType.WaitForLeaderBlacklistCompletion);
    int stopIdx =
        indexOfFirst(
            subTasks,
            t ->
                t.getTaskType() == TaskType.AnsibleClusterServerCtl
                    && "stop".equals(getStringParam(t, "command"))
                    && "tserver".equals(getStringParam(t, "process")));
    int keyInMemoryIdx =
        indexOfFirst(subTasks, t -> t.getTaskType() == TaskType.WaitForEncryptionKeyInMemory);
    int removeIdx = indexOfFirst(subTasks, ProvisionUniverseNodesTest::isLeaderBlacklistRemove);

    assertTrue("Leader blacklist add should be created for Live nodes", addIdx >= 0);
    assertTrue("Wait for leader blacklist completion should follow the add", waitIdx >= 0);
    assertTrue("Tserver stop should be created", stopIdx >= 0);
    assertTrue("WaitForEncryptionKeyInMemory should be created", keyInMemoryIdx >= 0);
    assertTrue("Leader blacklist remove should be created after start", removeIdx >= 0);

    assertTrue("Leader blacklist add must run before wait-for-completion", addIdx < waitIdx);
    assertTrue("Wait-for-completion must run before tserver stop", waitIdx < stopIdx);
    assertTrue(
        "Leader blacklist remove must run after WaitForEncryptionKeyInMemory",
        keyInMemoryIdx < removeIdx);
  }

  @Test
  public void testLeaderBlacklistAddSkippedWhenNotLiveButRemoveStillCreated() {
    // Retry path: stop/blacklist-add is skipped when the node is already past Live, but remove
    // must still run on the start path so a prior attempt's blacklist cannot stick.
    Universe.saveDetails(
        defaultUniverse.getUniverseUUID(),
        universe -> {
          for (NodeDetails node : universe.getNodes()) {
            node.state = NodeState.Reprovisioning;
          }
        });

    String nodeName = defaultUniverse.getNodes().iterator().next().getNodeName();
    ProvisionUniverseNodesParams params = createTaskParams();
    params.nodeNames = ImmutableSet.of(nodeName);
    params.expectedUniverseVersion = -1;
    params.sleepAfterMasterRestartMillis = 5;
    params.sleepAfterTServerRestartMillis = 5;
    params.skipNodeChecks = true;
    TaskInfo taskInfo = submitTask(params);
    List<TaskInfo> subTasks = taskInfo.getSubTasks();

    assertFalse(
        "Leader blacklist add should be skipped when nodes are not Live",
        subTasks.stream().anyMatch(ProvisionUniverseNodesTest::isLeaderBlacklistAdd));
    assertFalse(
        "WaitForLeaderBlacklistCompletion should be skipped when add is skipped",
        subTasks.stream()
            .anyMatch(t -> t.getTaskType() == TaskType.WaitForLeaderBlacklistCompletion));

    int keyInMemoryIdx =
        indexOfFirst(subTasks, t -> t.getTaskType() == TaskType.WaitForEncryptionKeyInMemory);
    int removeIdx = indexOfFirst(subTasks, ProvisionUniverseNodesTest::isLeaderBlacklistRemove);
    assertTrue("WaitForEncryptionKeyInMemory should still be created", keyInMemoryIdx >= 0);
    assertTrue("Leader blacklist remove should still run on the start path", removeIdx >= 0);
    assertTrue(
        "Leader blacklist remove must run after WaitForEncryptionKeyInMemory",
        keyInMemoryIdx < removeIdx);
  }

  private static String getStringParam(TaskInfo taskInfo, String field) {
    JsonNode params = taskInfo.getTaskParams();
    return (params != null && params.hasNonNull(field)) ? params.get(field).textValue() : null;
  }

  private static boolean getBooleanParam(TaskInfo taskInfo, String field) {
    JsonNode params = taskInfo.getTaskParams();
    return params != null && params.hasNonNull(field) && params.get(field).booleanValue();
  }

  private static boolean isLeaderBlacklistAdd(TaskInfo taskInfo) {
    if (taskInfo.getTaskType() != TaskType.ModifyBlackList) {
      return false;
    }
    JsonNode params = taskInfo.getTaskParams();
    return params != null
        && params.path("isLeaderBlacklist").asBoolean(false)
        && params.path("addNodes").isArray()
        && params.path("addNodes").size() > 0;
  }

  private static boolean isLeaderBlacklistRemove(TaskInfo taskInfo) {
    if (taskInfo.getTaskType() != TaskType.ModifyBlackList) {
      return false;
    }
    JsonNode params = taskInfo.getTaskParams();
    return params != null
        && params.path("isLeaderBlacklist").asBoolean(false)
        && params.path("removeNodes").isArray()
        && params.path("removeNodes").size() > 0;
  }

  private static int indexOfFirst(List<TaskInfo> tasks, Predicate<TaskInfo> predicate) {
    for (int i = 0; i < tasks.size(); i++) {
      if (predicate.test(tasks.get(i))) {
        return i;
      }
    }
    return -1;
  }

  // Collects the names of the nodes that the task actually re-provisioned, derived from the
  // per-node SetupYNP subtasks.
  private static Set<String> provisionedNodeNames(TaskInfo taskInfo) {
    return taskInfo.getSubTasks().stream()
        .filter(t -> t.getTaskType() == TaskType.SetupYNP)
        .map(t -> getStringParam(t, "nodeName"))
        .filter(Objects::nonNull)
        .collect(Collectors.toSet());
  }
}
