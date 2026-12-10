// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertTrue;
import static org.mockito.Mockito.mock;

import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.PlatformScheduler;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.StateTransitionDetails;
import com.yugabyte.yw.models.helpers.TaskType;
import java.util.UUID;
import junitparams.JUnitParamsRunner;
import junitparams.Parameters;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import play.libs.Json;

@RunWith(JUnitParamsRunner.class)
public class StaleUniverseLockSweeperTest extends FakeDBApplication {

  private StaleUniverseLockSweeper sweeper;
  private UUID universeUUID;

  @Before
  public void setUp() {
    Customer customer = ModelFactory.testCustomer();
    universeUUID = ModelFactory.createUniverse("sweep", customer.getId()).getUniverseUUID();
    sweeper =
        new StaleUniverseLockSweeper(
            mock(PlatformScheduler.class),
            mock(RuntimeConfGetter.class),
            app.injector().instanceOf(TaskExecutor.class));
  }

  private UUID createTask(TaskInfo.State state) {
    TaskInfo taskInfo = new TaskInfo(TaskType.CreateBackup, null);
    taskInfo.setOwner("test");
    taskInfo.setTaskState(state);
    taskInfo.setTaskParams(Json.newObject());
    taskInfo.save();
    return taskInfo.getUuid();
  }

  private void lock(UUID lockingTaskUUID) {
    Universe.saveDetails(
        universeUUID,
        u -> {
          UniverseDefinitionTaskParams details = u.getUniverseDetails();
          details.updateInProgress = true;
          details.lockingTaskUUID = lockingTaskUUID;
          u.setUniverseDetails(details);
        });
  }

  private UniverseDefinitionTaskParams details() {
    return Universe.getOrBadRequest(universeUUID).getUniverseDetails();
  }

  @Test
  @Parameters({"Success", "Failure", "Aborted", "Paused"})
  public void testReleasesLockOfFinishedTask(TaskInfo.State state) {
    lock(createTask(state));
    sweeper.sweep();
    assertFalse(details().updateInProgress);
    assertNull(details().lockingTaskUUID);
  }

  @Test
  @Parameters({"Created", "Running", "Abort"})
  public void testKeepsLockOfUnfinishedTask(TaskInfo.State state) {
    UUID taskUUID = createTask(state);
    lock(taskUUID);
    sweeper.sweep();
    assertTrue(details().updateInProgress);
    assertEquals(taskUUID, details().lockingTaskUUID);
  }

  @Test
  public void testKeepsOwnershipOfFrozenTask() {
    UUID taskUUID = createTask(TaskInfo.State.Failure);
    lock(taskUUID);
    Universe.saveDetails(
        universeUUID,
        u -> {
          UniverseDefinitionTaskParams details = u.getUniverseDetails();
          details.updatingTask = TaskType.EditUniverse;
          details.updatingTaskUUID = taskUUID;
          details.placementModificationTaskUuid = taskUUID;
          details.autoRollbackPerformed = true;
          u.setUniverseDetails(details);
        });
    sweeper.sweep();
    assertFalse(details().updateInProgress);
    assertNull(details().updatingTask);
    assertFalse(details().autoRollbackPerformed);
    assertEquals(taskUUID, details().updatingTaskUUID);
    assertEquals(taskUUID, details().placementModificationTaskUuid);
  }

  @Test
  public void testClearsOwnershipOfPausedTask() {
    UUID taskUUID = createTask(TaskInfo.State.Paused);
    lock(taskUUID);
    Universe.saveDetails(
        universeUUID,
        u -> {
          UniverseDefinitionTaskParams details = u.getUniverseDetails();
          details.updatingTask = TaskType.SoftwareUpgrade;
          details.updatingTaskUUID = taskUUID;
          details.placementModificationTaskUuid = taskUUID;
          details.updateSucceeded = true;
          u.setUniverseDetails(details);
          u.setStateTransitionDetails(new StateTransitionDetails());
        });
    sweeper.sweep();
    assertFalse(details().updateInProgress);
    assertNull(details().updatingTask);
    // Resume skips the freeze while updatingTaskUUID still names the paused task.
    assertNull(details().updatingTaskUUID);
    assertEquals(taskUUID, details().placementModificationTaskUuid);
    assertNull(Universe.getOrBadRequest(universeUUID).getStateTransitionDetails());
  }

  @Test
  public void testReleasesLockOfDeletedTask() {
    lock(UUID.randomUUID());
    sweeper.sweep();
    assertFalse(details().updateInProgress);
  }

  @Test
  public void testKeepsLockWithoutOwningTask() {
    lock(null);
    sweeper.sweep();
    assertTrue(details().updateInProgress);
  }
}
