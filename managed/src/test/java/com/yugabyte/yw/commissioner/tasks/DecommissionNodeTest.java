// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.verify;

import com.yugabyte.yw.commissioner.TaskExecutor.RunnableTask;
import com.yugabyte.yw.commissioner.TaskExecutor.TaskParams;
import com.yugabyte.yw.commissioner.tasks.UniverseTaskBase.ServerType;
import com.yugabyte.yw.commissioner.tasks.params.NodeTaskParams;
import com.yugabyte.yw.common.NodeManager;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.controllers.UniverseControllerRequestBinder;
import com.yugabyte.yw.models.AvailabilityZone;
import com.yugabyte.yw.models.CustomerTask;
import com.yugabyte.yw.models.NodeInstance;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.TaskType;
import java.util.Map;
import java.util.Set;
import java.util.UUID;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.TimeUnit;
import junitparams.JUnitParamsRunner;
import junitparams.Parameters;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;

@RunWith(JUnitParamsRunner.class)
public class DecommissionNodeTest extends UniverseModifyBaseTest {

  private Universe testUniverse;

  @Override
  @Before
  public void setUp() {
    super.setUp();
    factory
        .globalRuntimeConf()
        .setValue(UniverseConfKeys.enableComprehensivePrechecks.getKey(), "false");
    testUniverse = createUniverseForProvider("test-decommission-universe", defaultProvider, 6);
    mockCommonForEditUniverseBasedTasks(testUniverse);
  }

  @Parameters({"MASTER", "TSERVER"})
  @Test
  public void testDecommissionDedicatedNodes(ServerType serverType) throws InterruptedException {
    Universe universe =
        Universe.saveDetails(
            testUniverse.getUniverseUUID(),
            u -> {
              u.getUniverseDetails().getPrimaryCluster().userIntent.ybSoftwareVersion =
                  "2.31.0.0-b1";
              u.getUniverseDetails().nodeDetailsSet.stream()
                  .forEach(
                      n -> {
                        n.dedicatedTo = n.isMaster ? ServerType.MASTER : ServerType.TSERVER;
                        n.isTserver = !n.isMaster;
                      });
            },
            false);
    NodeTaskParams taskParams =
        UniverseControllerRequestBinder.deepCopy(
            universe.getUniverseDetails(), NodeTaskParams.class);
    taskParams.setUniverseUUID(universe.getUniverseUUID());
    taskParams.expectedUniverseVersion = -1;
    NodeDetails nodeDetails =
        universe.getNodes().stream()
            .filter(n -> serverType == ServerType.MASTER ? n.isMaster : n.isTserver)
            .findFirst()
            .orElseThrow(
                () -> new RuntimeException("No " + serverType + " node found in universe"));
    taskParams.nodeName = nodeDetails.getNodeName();
    taskParams.creatingUser = defaultUser;
    PlatformServiceException exception =
        assertThrows(
            PlatformServiceException.class,
            () -> commissioner.submit(TaskType.DecommissionNode, taskParams));
    assertTrue(
        exception
            .getMessage()
            .contains(
                serverType == ServerType.MASTER
                    ? "Cannot decommission a dedicated master as it causes under-replicated masters"
                    : "Cannot decommission a dedicated tserver as it causes under-replicated"
                        + " tablets"));
  }

  @Test
  public void testDecommissionNodeRetries() {
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
    factory
        .forUniverse(testUniverse)
        .setValue("yb.checks.node_disk_size.target_usage_percentage", "0");
    NodeTaskParams taskParams =
        UniverseControllerRequestBinder.deepCopy(
            testUniverse.getUniverseDetails(), NodeTaskParams.class);
    taskParams.setUniverseUUID(testUniverse.getUniverseUUID());
    taskParams.expectedUniverseVersion = -1;
    NodeDetails nodeDetails =
        testUniverse.getNodes().stream()
            .filter(n -> n.isMaster)
            .findFirst()
            .orElseThrow(() -> new RuntimeException("No master node found in universe"));
    taskParams.nodeName = nodeDetails.getNodeName();
    taskParams.creatingUser = defaultUser;
    super.verifyTaskRetries(
        defaultCustomer,
        CustomerTask.TaskType.Decommission,
        CustomerTask.TargetType.Universe,
        taskParams.getUniverseUUID(),
        TaskType.DecommissionNode,
        taskParams);
    checkUniverseNodesStates(taskParams.getUniverseUUID());
  }

  // Decommissioning a master node starts a replacement master, which gets the key from YBA.
  @Test
  public void testDecommissionMasterNodeFailsKmsCheckBeforeChange() throws InterruptedException {
    factory.globalRuntimeConf().setValue("yb.checks.change_master_config.enabled", "false");
    factory
        .forUniverse(testUniverse)
        .setValue("yb.checks.node_disk_size.target_usage_percentage", "0");
    setUpUniverseKeyInKms(testUniverse.getUniverseUUID(), false /* kmsWorks */);
    NodeTaskParams taskParams =
        UniverseControllerRequestBinder.deepCopy(
            testUniverse.getUniverseDetails(), NodeTaskParams.class);
    taskParams.setUniverseUUID(testUniverse.getUniverseUUID());
    taskParams.expectedUniverseVersion = -1;
    taskParams.nodeName =
        testUniverse.getNodes().stream()
            .filter(n -> n.isMaster)
            .findFirst()
            .orElseThrow(() -> new RuntimeException("No master node found in universe"))
            .getNodeName();
    taskParams.creatingUser = defaultUser;
    TaskInfo taskInfo = waitForTask(commissioner.submit(TaskType.DecommissionNode, taskParams));
    assertEquals(TaskInfo.State.Failure, taskInfo.getTaskState());
    assertKmsCheckFailed(taskInfo);
    verify(mockNodeManager, never()).nodeCommand(eq(NodeManager.NodeCommandType.Control), any());
  }

  @Test
  public void testFailedLockKeepsReservationOfOtherTask() throws InterruptedException {
    AvailabilityZone zone = AvailabilityZone.getByCode(onPremProvider, AZ_CODE);
    for (int i = 0; i < 3; i++) {
      createOnpremInstance(zone);
    }
    Universe universe = createUniverseForProvider("test-onprem-decommission", onPremProvider, 6);
    NodeInstance freeInstance = createOnpremInstance(zone);
    UUID clusterUuid = universe.getUniverseDetails().getPrimaryCluster().uuid;
    NodeTaskParams taskParams =
        UniverseControllerRequestBinder.deepCopy(
            universe.getUniverseDetails(), NodeTaskParams.class);
    taskParams.setUniverseUUID(universe.getUniverseUUID());
    taskParams.expectedUniverseVersion = -1;
    taskParams.nodeName = universe.getNodes().iterator().next().getNodeName();
    taskParams.creatingUser = defaultUser;

    // Hold the task between its param validation, which rejects a locked universe, and its run.
    CountDownLatch universeLocked = new CountDownLatch(1);
    ExecutorService executor = Executors.newSingleThreadExecutor();
    try {
      executor.submit(() -> universeLocked.await(1, TimeUnit.MINUTES));
      RunnableTask task =
          taskExecutor.createRunnableTask(
              TaskParams.builder()
                  .taskType(TaskType.DecommissionNode)
                  .taskParams(taskParams)
                  .build());
      UUID taskUuid = taskExecutor.submit(task, executor);

      // Another task locks the universe and reserves a node.
      Universe.saveDetails(
          universe.getUniverseUUID(), u -> u.getUniverseDetails().updateInProgress = true, false);
      NodeInstance.reserveNodes(
          clusterUuid,
          Map.of(zone.getUuid(), Set.of("other-task-node")),
          freeInstance.getInstanceTypeCode());
      universeLocked.countDown();

      TaskInfo taskInfo = waitForTask(taskUuid);
      assertEquals(TaskInfo.State.Failure, taskInfo.getTaskState());
      assertTrue(taskInfo.getErrorMessage().contains("is already being updated"));

      Map<String, NodeInstance> committed = NodeInstance.commitReservedNodes(clusterUuid);
      assertEquals(freeInstance.getNodeUuid(), committed.get("other-task-node").getNodeUuid());
    } finally {
      executor.shutdownNow();
      NodeInstance.releaseReservedNodes(clusterUuid);
    }
  }
}
