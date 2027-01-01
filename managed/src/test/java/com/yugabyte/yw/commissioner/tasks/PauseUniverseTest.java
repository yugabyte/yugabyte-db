// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks;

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
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.Mockito.lenient;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.verify;

import com.fasterxml.jackson.databind.JsonNode;
import com.google.common.collect.ImmutableList;
import com.google.common.collect.ImmutableMap;
import com.google.common.util.concurrent.Uninterruptibles;
import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.commissioner.tasks.params.NodeTaskParams;
import com.yugabyte.yw.common.ApiUtils;
import com.yugabyte.yw.common.NodeManager;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.ShellResponse;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.common.kms.KmsKeyCheckRunner;
import com.yugabyte.yw.common.kms.services.EncryptionAtRestService;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.models.AvailabilityZone;
import com.yugabyte.yw.models.CustomerTask;
import com.yugabyte.yw.models.InstanceType;
import com.yugabyte.yw.models.KmsHistory;
import com.yugabyte.yw.models.KmsHistoryId;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Region;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.TaskType;
import java.time.Duration;
import java.util.Collections;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.UUID;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeoutException;
import java.util.stream.Collectors;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.mockito.junit.MockitoJUnitRunner;
import play.libs.Json;

@RunWith(MockitoJUnitRunner.class)
public class PauseUniverseTest extends CommissionerBaseTest {
  private Universe defaultUniverse;

  @Before
  public void setUp() {
    mockNodeCommands(Collections.emptySet());
  }

  // The List command returns no instance for the nodes in missingNodeNames.
  private void mockNodeCommands(Set<String> missingNodeNames) {
    lenient()
        .doAnswer(
            invocation -> {
              if (invocation.getArgument(0).equals(NodeManager.NodeCommandType.List)) {
                ShellResponse listResponse = new ShellResponse();
                NodeTaskParams params = invocation.getArgument(1);
                if (missingNodeNames.contains(params.nodeName)) {
                  return listResponse;
                }
                if (params.nodeUuid == null) {
                  listResponse.message = "{\"universe_uuid\":\"" + params.getUniverseUUID() + "\"}";
                } else {
                  listResponse.message =
                      "{\"universe_uuid\":\""
                          + params.getUniverseUUID()
                          + "\", "
                          + "\"node_uuid\": \""
                          + params.nodeUuid
                          + "\"}";
                }
                return listResponse;
              }
              return ShellResponse.create(ShellResponse.ERROR_CODE_SUCCESS, "true");
            })
        .when(mockNodeManager)
        .nodeCommand(any(), any());
  }

  private void setupUniverse(boolean updateInProgress) {
    setupUniverse(updateInProgress, defaultProvider);
  }

  private void setupUniverse(boolean updateInProgress, Provider provider) {
    Region r = Region.create(provider, "region-1", "PlacementRegion 1", "default-image");
    AvailabilityZone.createOrThrow(r, "az-1", "PlacementAZ 1", "subnet-1");
    InstanceType i =
        InstanceType.upsert(
            provider.getUuid(), "c3.xlarge", 10, 5.5, new InstanceType.InstanceTypeDetails());
    UniverseDefinitionTaskParams.UserIntent userIntent = getTestUserIntent(r, provider, i, 1);
    userIntent.replicationFactor = 1;
    userIntent.masterGFlags = new HashMap<>();
    userIntent.tserverGFlags = new HashMap<>();
    userIntent.universeName = "demo-universe";

    defaultUniverse = createUniverse(defaultCustomer.getId());
    String nodePrefix = "demo-universe";
    Universe.saveDetails(
        defaultUniverse.getUniverseUUID(),
        ApiUtils.mockUniverseUpdater(
            userIntent, nodePrefix, true /* setMasters */, updateInProgress));
  }

  private static final List<TaskType> PAUSE_UNIVERSE_TASKS =
      ImmutableList.of(
          TaskType.UpdateConsistencyCheck,
          TaskType.FreezeUniverse,
          TaskType.SetNodeState,
          TaskType.AnsibleClusterServerCtl,
          TaskType.AnsibleClusterServerCtl,
          TaskType.SetNodeState,
          TaskType.PauseServer,
          TaskType.SwamperTargetsFileUpdate,
          TaskType.ManageAlertDefinitions,
          TaskType.MarkSourceMetric,
          TaskType.UpdateUniverseFields,
          TaskType.UniverseUpdateSucceeded);

  private static final List<JsonNode> PAUSE_UNIVERSE_EXPECTED_RESULTS =
      ImmutableList.of(
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of("process", "tserver", "command", "stop")),
          Json.toJson(ImmutableMap.of("process", "master", "command", "stop")),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()),
          Json.toJson(ImmutableMap.of()));

  private void assertTaskSequence(Map<Integer, List<TaskInfo>> subTasksByPosition) {
    int position = 0;
    for (TaskType taskType : PAUSE_UNIVERSE_TASKS) {
      JsonNode expectedResults = PAUSE_UNIVERSE_EXPECTED_RESULTS.get(position);
      List<TaskInfo> tasks = subTasksByPosition.get(position);
      assertEquals(taskType, tasks.get(0).getTaskType());
      List<JsonNode> taskDetails =
          tasks.stream().map(TaskInfo::getTaskParams).collect(Collectors.toList());
      assertJsonEqual(expectedResults, taskDetails.get(0));
      position++;
    }
  }

  private TaskInfo submitTask(PauseUniverse.Params taskParams) {
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    taskParams.expectedUniverseVersion = 2;
    try {
      UUID taskUUID = commissioner.submit(TaskType.PauseUniverse, taskParams);
      return waitForTask(taskUUID);
    } catch (InterruptedException e) {
      assertNull(e.getMessage());
    }
    return null;
  }

  @Test
  public void testPauseUniverseSuccess() {
    setupUniverse(false);
    PauseUniverse.Params taskParams = new PauseUniverse.Params();
    taskParams.customerUUID = defaultCustomer.getUuid();
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    TaskInfo taskInfo = submitTask(taskParams);
    List<TaskInfo> subTasks = taskInfo.getSubTasks();
    Map<Integer, List<TaskInfo>> subTasksByPosition =
        subTasks.stream().collect(Collectors.groupingBy(TaskInfo::getPosition));
    assertTaskSequence(subTasksByPosition);
    assertEquals(Success, taskInfo.getTaskState());
    assertTrue(defaultCustomer.getUniverseUUIDs().contains(defaultUniverse.getUniverseUUID()));
  }

  @Test
  public void testPauseUniverseWithUpdateInProgress() {
    setupUniverse(true);
    PauseUniverse.Params taskParams = new PauseUniverse.Params();
    taskParams.customerUUID = defaultCustomer.getUuid();
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    PlatformServiceException thrown =
        assertThrows(PlatformServiceException.class, () -> submitTask(taskParams));
    assertThat(thrown.getMessage(), containsString("is already being updated"));
  }

  @Test
  public void testPauseUniverseRejectedForOnprem() {
    setupUniverse(false, onPremProvider);
    PauseUniverse.Params taskParams = new PauseUniverse.Params();
    taskParams.customerUUID = defaultCustomer.getUuid();
    PlatformServiceException thrown =
        assertThrows(PlatformServiceException.class, () -> submitTask(taskParams));
    assertThat(thrown.getMessage(), containsString("not supported for onprem providers"));
    verify(mockNodeManager, never()).nodeCommand(any(), any());
  }

  @Test
  public void testCheckCloudSupportsPauseAllowsLocal() {
    // Imported universes are stored with the local cloud; their pause only stops processes.
    UniverseTaskBase.checkCloudSupportsPause(
        createUniverse("imported", defaultCustomer.getId(), CloudType.local));
  }

  @Test
  public void testPauseUniverseSuccessWithNodesAlreadyStopped() {
    setupUniverse(false);
    PauseUniverse.Params taskParams = new PauseUniverse.Params();
    taskParams.customerUUID = defaultCustomer.getUuid();
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    for (NodeDetails node : defaultUniverse.getNodes()) {
      node.state = NodeDetails.NodeState.Stopped;
      defaultUniverse.save();
    }
    TaskInfo taskInfo = submitTask(taskParams);
    List<TaskInfo> subTasks = taskInfo.getSubTasks();
    Map<Integer, List<TaskInfo>> subTasksByPosition =
        subTasks.stream().collect(Collectors.groupingBy(TaskInfo::getPosition));
    assertTaskSequence(subTasksByPosition);
    assertEquals(Success, taskInfo.getTaskState());
    assertTrue(defaultCustomer.getUniverseUUIDs().contains(defaultUniverse.getUniverseUUID()));
  }

  @Test
  public void testPauseUniverseBlockedWhenSomeNodesNotLive() {
    setupUniverse(false);
    PauseUniverse.Params taskParams = new PauseUniverse.Params();
    taskParams.customerUUID = defaultCustomer.getUuid();
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());

    // Change node states to InstanceStopped
    Universe.saveDetails(
        defaultUniverse.getUniverseUUID(),
        universe -> {
          UniverseDefinitionTaskParams details = universe.getUniverseDetails();
          for (NodeDetails node : details.nodeDetailsSet) {
            node.state = NodeDetails.NodeState.InstanceStopped;
          }
          universe.setUniverseDetails(details);
        });

    // Assert that submitting the task now throws the expected exception
    PlatformServiceException thrown =
        assertThrows(PlatformServiceException.class, () -> submitTask(taskParams));

    assertThat(
        thrown.getMessage(),
        containsString("Pause Universe task requires all nodes to be in a live state"));
  }

  @Test
  public void testPauseUniverseRetries() {
    setupUniverse(false);
    PauseUniverse.Params taskParams = new PauseUniverse.Params();
    taskParams.customerUUID = defaultCustomer.getUuid();
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    verifyTaskRetries(
        defaultCustomer,
        CustomerTask.TaskType.Pause,
        CustomerTask.TargetType.Universe,
        taskParams.getUniverseUUID(),
        TaskType.PauseUniverse,
        taskParams);
  }

  // Pause must fail before it stops any process when KMS cannot return the universe key.
  @Test
  public void testPauseUniverseFailsWhenKmsKeyUnavailable() {
    setupUniverse(false);
    setUpUniverseKeyInKms(defaultUniverse.getUniverseUUID(), false /* kmsWorks */);
    PauseUniverse.Params taskParams = new PauseUniverse.Params();
    taskParams.customerUUID = defaultCustomer.getUuid();
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    TaskInfo taskInfo = submitTask(taskParams);
    assertEquals(TaskInfo.State.Failure, taskInfo.getTaskState());
    assertKmsCheckFailed(taskInfo);
    assertTrue(
        taskInfo.getSubTasks().stream()
            .noneMatch(t -> t.getTaskType() == TaskType.AnsibleClusterServerCtl));
  }

  // A pause that fails in the KMS check never froze the universe, so YBA refuses a retry. A new
  // pause runs the check again.
  @Test
  public void testPauseFailedInKmsCheckIsNotRetryable() {
    setupUniverse(false);
    setUpUniverseKeyInKms(defaultUniverse.getUniverseUUID(), false /* kmsWorks */);
    PauseUniverse.Params taskParams = new PauseUniverse.Params();
    taskParams.customerUUID = defaultCustomer.getUuid();
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    TaskInfo taskInfo = submitTask(taskParams);
    assertKmsCheckFailed(taskInfo);
    CustomerTask customerTask =
        CustomerTask.create(
            defaultCustomer,
            defaultUniverse.getUniverseUUID(),
            taskInfo.getUuid(),
            CustomerTask.TargetType.Universe,
            CustomerTask.TaskType.Pause,
            defaultUniverse.getName());
    assertFalse(customerTaskManager.isTaskRetryable(customerTask, taskInfo));
  }

  // A hung KMS call fails the check at the universe timeout (1s), not the global one (1 minute).
  @Test(timeout = 30000)
  public void testPauseFailsWhenKmsHangs() throws Exception {
    setupUniverse(false);
    EncryptionAtRestService<?> keyService =
        setUpUniverseKeyInKms(defaultUniverse.getUniverseUUID(), true /* kmsWorks */);
    CountDownLatch release = new CountDownLatch(1);
    lenient()
        .when(keyService.retrieveKeyFromKms(any(), any(), any(), any()))
        .thenAnswer(
            inv -> {
              release.await();
              return "some_key_val".getBytes();
            });
    factory
        .forUniverse(defaultUniverse)
        .setValue(UniverseConfKeys.kmsUniverseKeyPrecheckTimeout.getKey(), "1s");
    try {
      PauseUniverse.Params taskParams = new PauseUniverse.Params();
      taskParams.customerUUID = defaultCustomer.getUuid();
      TaskInfo taskInfo = submitTask(taskParams);
      assertEquals(Failure, taskInfo.getTaskState());
      TaskInfo check = getKmsCheck(taskInfo);
      assertEquals(Failure, check.getTaskState());
      assertThat(
          check.getErrorMessage(),
          containsString("did not return the universe key within 1 second"));
      assertTrue(
          taskInfo.getSubTasks().stream()
              .noneMatch(t -> t.getTaskType() == TaskType.AnsibleClusterServerCtl));
      assertFalse(
          Universe.getOrBadRequest(defaultUniverse.getUniverseUUID())
              .getUniverseDetails()
              .updateInProgress);
    } finally {
      release.countDown();
    }
  }

  // A KMS config with 2 hung calls fails new checks at once, before they wait for the timeout.
  @Test(timeout = 30000)
  public void testPauseFailsAtOnceWhenKmsHasHungCalls() throws Exception {
    setupUniverse(false);
    setUpUniverseKeyInKms(defaultUniverse.getUniverseUUID(), true /* kmsWorks */);
    UUID configUuid =
        KmsHistory.getActiveHistory(
                defaultUniverse.getUniverseUUID(), KmsHistoryId.TargetType.UNIVERSE_KEY)
            .getConfigUuid();
    KmsKeyCheckRunner runner = app.injector().instanceOf(KmsKeyCheckRunner.class);
    CountDownLatch release = new CountDownLatch(1);
    try {
      for (int i = 0; i < 2; i++) {
        assertThrows(
            TimeoutException.class,
            () ->
                runner.call(
                    configUuid,
                    () -> {
                      // Like a socket read, ignores the interrupt of the timed-out wait.
                      Uninterruptibles.awaitUninterruptibly(release);
                      return null;
                    },
                    Duration.ofMillis(100)));
      }
      PauseUniverse.Params taskParams = new PauseUniverse.Params();
      taskParams.customerUUID = defaultCustomer.getUuid();
      TaskInfo taskInfo = submitTask(taskParams);
      assertEquals(Failure, taskInfo.getTaskState());
      assertThat(
          getKmsCheck(taskInfo).getErrorMessage(),
          containsString("is not answering: 2 earlier calls have not returned"));
    } finally {
      release.countDown();
    }
  }

  // PLAT-24083: a node whose instance was terminated outside YBA must fail Pause before the
  // universe is frozen, so the node can still be replaced or removed.
  @Test
  public void testPauseUniverseFailsBeforeFreezeWhenInstanceMissing() {
    setupUniverse(false);
    String missingNodeName =
        Universe.getOrBadRequest(defaultUniverse.getUniverseUUID())
            .getNodes()
            .iterator()
            .next()
            .nodeName;
    mockNodeCommands(Set.of(missingNodeName));
    PauseUniverse.Params taskParams = new PauseUniverse.Params();
    taskParams.customerUUID = defaultCustomer.getUuid();
    TaskInfo taskInfo = submitTask(taskParams);
    assertEquals(Failure, taskInfo.getTaskState());
    assertThat(taskInfo.getErrorMessage(), containsString("no cloud instance found"));
    assertThat(taskInfo.getErrorMessage(), containsString(missingNodeName));
    assertTrue(taskInfo.getSubTasks().isEmpty());

    Universe universe = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    UniverseDefinitionTaskParams details = universe.getUniverseDetails();
    assertFalse(details.universePaused);
    assertFalse(details.updateInProgress);
    assertNull(details.updatingTaskUUID);
    assertNull(details.placementModificationTaskUuid);
    for (NodeDetails node : universe.getNodes()) {
      assertEquals(NodeDetails.NodeState.Live, node.state);
    }

    // The universe doesn't point at the failed task, so it can't be retried past the check; the
    // user has to submit a new Pause, which runs the check again.
    CustomerTask.create(
        defaultCustomer,
        universe.getUniverseUUID(),
        taskInfo.getUuid(),
        CustomerTask.TargetType.Universe,
        CustomerTask.TaskType.Pause,
        universe.getName());
    PlatformServiceException e =
        assertThrows(
            PlatformServiceException.class,
            () ->
                customerTaskManager.retryCustomerTask(
                    defaultCustomer.getUuid(), taskInfo.getUuid()));
    assertThat(e.getMessage(), containsString("cannot be retried"));
  }
}
