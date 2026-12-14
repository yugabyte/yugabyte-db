// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks;

import static org.hamcrest.CoreMatchers.containsString;
import static org.hamcrest.MatcherAssert.assertThat;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNull;

import com.yugabyte.yw.commissioner.Common;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.TestUtils;
import com.yugabyte.yw.controllers.UniverseControllerRequestBinder;
import com.yugabyte.yw.forms.BackupRequestParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.backuprestore.BackupScheduleTaskParams;
import com.yugabyte.yw.models.CustomerTask;
import com.yugabyte.yw.models.Schedule;
import com.yugabyte.yw.models.Schedule.State;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.Users;
import com.yugabyte.yw.models.configs.CustomerConfig;
import com.yugabyte.yw.models.helpers.TaskType;
import com.yugabyte.yw.models.helpers.TimeUnit;
import java.util.UUID;
import org.junit.Before;
import org.junit.Test;
import play.libs.Json;

public class DeleteBackupScheduleTest extends CommissionerBaseTest {

  private Universe defaultUniverse;
  private CustomerConfig storageConfig;
  private Users defaultUser;

  @Before
  public void setUp() {
    defaultCustomer = ModelFactory.testCustomer();
    defaultUniverse =
        ModelFactory.createUniverse(
            "test-universe",
            UUID.randomUUID(),
            defaultCustomer.getId(),
            Common.CloudType.aws,
            null,
            null);
    Universe.saveDetails(
        defaultUniverse.getUniverseUUID(),
        universe -> {
          UniverseDefinitionTaskParams params = universe.getUniverseDetails();
          params.setYbcInstalled(true);
          params.setEnableYbc(true);
        });
    ModelFactory.addNodesToUniverse(defaultUniverse.getUniverseUUID(), 3);
    defaultUser = ModelFactory.testUser(defaultCustomer);
    storageConfig = ModelFactory.createS3StorageConfig(defaultCustomer, "S3-config");
  }

  /** Submits the delete task, with a universe lock that fails if {@code failUniverseLock}. */
  private TaskInfo submitTask(
      BackupRequestParams scheduleParams, UUID scheduleUUID, boolean failUniverseLock) {
    try {
      BackupScheduleTaskParams params =
          UniverseControllerRequestBinder.deepCopy(
              Universe.getOrBadRequest(defaultUniverse.getUniverseUUID()).getUniverseDetails(),
              BackupScheduleTaskParams.class);
      params.scheduleParams = scheduleParams;
      params.customerUUID = defaultCustomer.getUuid();
      params.scheduleUUID = scheduleUUID;
      if (failUniverseLock) {
        // The universe lock rejects a retry of any task but the universe's last one, which the
        // submit doesn't check. A universe that's already locked can't stand in: the submit itself
        // rejects it.
        params.setPreviousTaskUUID(createFailedTask().getUuid());
      }
      UUID taskUUID = commissioner.submit(TaskType.DeleteBackupSchedule, params);
      TestUtils.setFakeHttpContext(defaultUser);
      CustomerTask.create(
          defaultCustomer,
          defaultUniverse.getUniverseUUID(),
          taskUUID,
          CustomerTask.TargetType.Schedule,
          CustomerTask.TaskType.Delete,
          defaultUniverse.getName());
      return waitForTask(taskUUID);
    } catch (InterruptedException e) {
      assertNull(e.getMessage());
    }
    return null;
  }

  /** A failed delete task that isn't recorded as the universe's last task. */
  private TaskInfo createFailedTask() {
    TaskInfo taskInfo = new TaskInfo(TaskType.DeleteBackupSchedule, null);
    taskInfo.setOwner("test");
    taskInfo.setTaskState(TaskInfo.State.Failure);
    taskInfo.setTaskParams(Json.newObject());
    taskInfo.save();
    return taskInfo;
  }

  private Schedule createSchedule(boolean pointInTimeRestore) {
    BackupRequestParams backupParams = new BackupRequestParams();
    backupParams.schedulingFrequency = 100000000L;
    backupParams.frequencyTimeUnit = TimeUnit.HOURS;
    backupParams.incrementalBackupFrequency = 86200000L;
    backupParams.incrementalBackupFrequencyTimeUnit = TimeUnit.MINUTES;
    backupParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    backupParams.storageConfigUUID = storageConfig.getConfigUUID();
    backupParams.enablePointInTimeRestore = pointInTimeRestore;
    backupParams.scheduleName = "test-schedule";
    return Schedule.create(
        defaultCustomer.getUuid(), backupParams, TaskType.CreateBackup, 100000000L, null);
  }

  private TaskInfo submitTask(Schedule schedule, boolean failUniverseLock) {
    return submitTask(
        Json.fromJson(schedule.getTaskParams(), BackupRequestParams.class),
        schedule.getScheduleUUID(),
        failUniverseLock);
  }

  @Test
  public void testDeleteReleasesTheScheduleWhenTheUniverseLockFails() {
    Schedule schedule = createSchedule(true /* pointInTimeRestore */);
    UUID scheduleUUID = schedule.getScheduleUUID();

    TaskInfo tInfo = submitTask(schedule, true /* failUniverseLock */);

    assertEquals(TaskInfo.State.Failure, tInfo.getTaskState());
    assertThat(tInfo.getErrorMessage(), containsString("can be retried"));
    schedule = Schedule.getOrBadRequest(defaultCustomer.getUuid(), scheduleUUID);
    // Untouched and released, so that a later delete can run.
    assertEquals(State.Active, schedule.getStatus());
    assertFalse(schedule.isRunningState());
  }
}
