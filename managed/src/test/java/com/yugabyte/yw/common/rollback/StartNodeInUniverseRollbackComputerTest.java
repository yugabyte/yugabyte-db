// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.rollback;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;

import com.yugabyte.yw.commissioner.tasks.params.NodeTaskParams;
import com.yugabyte.yw.common.ApiUtils;
import com.yugabyte.yw.common.DeltaEvaluator;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.NodeDetailsArrayComparator;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.config.impl.SettableRuntimeConfigFactory;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.CustomerTask;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.NodeDetails.NodeState;
import com.yugabyte.yw.models.helpers.StateTransitionDetails;
import com.yugabyte.yw.models.helpers.TaskType;
import java.util.UUID;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.mockito.junit.MockitoJUnitRunner;
import play.libs.Json;

@RunWith(MockitoJUnitRunner.class)
public class StartNodeInUniverseRollbackComputerTest extends FakeDBApplication {

  private StartNodeInUniverseRollbackComputer computer;
  private SettableRuntimeConfigFactory mutableConfigFactory;
  private Customer customer;
  private Universe universe;

  @Before
  public void setUp() {
    computer = app.injector().instanceOf(StartNodeInUniverseRollbackComputer.class);
    mutableConfigFactory = app.injector().instanceOf(SettableRuntimeConfigFactory.class);
    customer = ModelFactory.testCustomer();
    universe =
        Universe.saveDetails(
            ModelFactory.createUniverse(customer.getId()).getUniverseUUID(),
            ApiUtils.mockUniverseUpdater());
  }

  private void enableFlag() {
    mutableConfigFactory.globalRuntimeConf().setValue("yb.task.allow_start_node_rollback", "true");
  }

  private String nodeName() {
    return universe.getNodes().iterator().next().nodeName;
  }

  private void seedDelta(NodeState beforeState, boolean rollbackSafe, boolean rollbackSupported) {
    String nodeName = nodeName();
    universe =
        Universe.saveDetails(
            universe.getUniverseUUID(), u -> u.getNode(nodeName).state = beforeState);
    UniverseDefinitionTaskParams before = universe.getUniverseDetails();
    UniverseDefinitionTaskParams target =
        Json.fromJson(Json.toJson(before), UniverseDefinitionTaskParams.class);
    target.nodeDetailsSet.stream()
        .filter(n -> n.nodeName.equals(nodeName))
        .forEach(n -> n.state = NodeState.Live);
    var delta = DeltaEvaluator.buildDeltaJsonTree(before, target, new NodeDetailsArrayComparator());
    universe =
        Universe.saveDetails(
            universe.getUniverseUUID(),
            u ->
                u.setStateTransitionDetails(
                    new StateTransitionDetails(rollbackSafe, delta, rollbackSupported)));
  }

  private RollbackContext contextForFailedStart() {
    NodeTaskParams params = new NodeTaskParams();
    params.setUniverseUUID(universe.getUniverseUUID());
    params.clusters.addAll(universe.getUniverseDetails().clusters);
    params.nodeDetailsSet = universe.getUniverseDetails().nodeDetailsSet;
    params.nodeName = universe.getNodes().iterator().next().nodeName;
    TaskInfo taskInfo = new TaskInfo(TaskType.StartNodeInUniverse, null);
    taskInfo.setUuid(UUID.randomUUID());
    taskInfo.setTaskParams(Json.toJson(params));
    taskInfo.setOwner("");
    taskInfo.setTaskState(TaskInfo.State.Failure);
    taskInfo.save();
    CustomerTask customerTask =
        CustomerTask.create(
            customer,
            universe.getUniverseUUID(),
            taskInfo.getUuid(),
            CustomerTask.TargetType.Node,
            CustomerTask.TaskType.Start,
            params.nodeName);
    return new RollbackContext(customer, customerTask, taskInfo, Json.toJson(params));
  }

  private void assertRefused(String message) {
    PlatformServiceException ex =
        assertThrows(
            PlatformServiceException.class, () -> computer.compute(contextForFailedStart()));
    assertTrue(ex.getMessage(), ex.getMessage().contains(message));
  }

  @Test
  public void testDisabledByDefault() {
    assertFalse(computer.isEnabled());
    seedDelta(NodeState.Stopped, true, true);
    assertRefused("not enabled");
    enableFlag();
    assertTrue(computer.isEnabled());
  }

  @Test
  public void testComputeWhenEnabled() {
    enableFlag();
    seedDelta(NodeState.Stopped, true, true);
    RollbackSubmission submission = computer.compute(contextForFailedStart());
    assertEquals(TaskType.RollbackStartNodeInUniverse, submission.getRollbackTaskType());
    assertEquals(
        CustomerTask.TaskType.RollbackStartNodeInUniverse, submission.getCustomerTaskType());
    assertFalse(submission.isSetPreviousTaskUUID());
    NodeTaskParams params = (NodeTaskParams) submission.getParams();
    assertEquals(nodeName(), params.nodeName);
    assertEquals(-1, (int) params.expectedUniverseVersion);
  }

  @Test
  public void testRefuseWithoutDelta() {
    enableFlag();
    assertRefused("state_transition_details is missing");
  }

  @Test
  public void testRefuseWhenUnsafe() {
    enableFlag();
    seedDelta(NodeState.Stopped, false, true);
    assertRefused("rollbackSafe=false");
  }

  @Test
  public void testRefuseWhenStartedWithoutRollbackSupport() {
    enableFlag();
    seedDelta(NodeState.Stopped, true, false);
    assertRefused("started by a YBA version that can't roll it back");
  }

  @Test
  public void testRefuseWhenNodeWasNotStopped() {
    enableFlag();
    seedDelta(NodeState.Starting, true, true);
    assertRefused("was not Stopped before the start");
  }
}
