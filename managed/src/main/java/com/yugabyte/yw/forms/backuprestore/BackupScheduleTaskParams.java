// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.forms.backuprestore;

import static play.mvc.Http.Status.BAD_REQUEST;

import com.fasterxml.jackson.annotation.JsonIgnoreProperties;
import com.fasterxml.jackson.databind.annotation.JsonDeserialize;
import com.yugabyte.yw.common.KubernetesUtil;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.backuprestore.BackupHelper;
import com.yugabyte.yw.common.customer.config.CustomerConfigService;
import com.yugabyte.yw.forms.BackupRequestParams;
import com.yugabyte.yw.forms.UpgradeTaskParams;
import com.yugabyte.yw.models.Schedule;
import com.yugabyte.yw.models.ScheduleTask;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.TaskType;
import io.ebean.DuplicateKeyException;
import io.ebean.Model;
import java.util.Optional;
import java.util.UUID;
import javax.annotation.Nullable;
import lombok.Getter;
import lombok.Setter;
import lombok.extern.slf4j.Slf4j;
import org.yb.CommonTypes;

@Slf4j
@JsonIgnoreProperties(ignoreUnknown = true)
@JsonDeserialize(converter = BackupScheduleTaskParams.Converter.class)
@Getter
@Setter
public class BackupScheduleTaskParams extends UpgradeTaskParams {
  public UUID scheduleUUID;
  public UUID customerUUID;
  public BackupRequestParams scheduleParams;

  /**
   * Create only (the v2 create): the UUID the request picked for the schedule, which the task
   * creates with it once it holds the universe lock. Null for v1, where the task picks one. Never
   * taken from a v1 request body; see {@link #clearV2CreateParams}.
   */
  public UUID newScheduleUUID;

  /**
   * Create only: check the storage config from YBA in a precheck subtask rather than when the task
   * is submitted, which runs in the request (the v2 create).
   */
  public boolean validateStorageConfigInTask;

  @Override
  public boolean isKubernetesUpgradeSupported() {
    return true;
  }

  @Override
  public void verifyParams(Universe universe, boolean isFirstTry) {
    super.verifyParams(universe, isFirstTry);
    if (this.scheduleParams.enablePointInTimeRestore
        && Util.isKubernetesBasedUniverse(universe.getUniverseDetails())) {
      String softwareVersion =
          universe.getUniverseDetails().getPrimaryCluster().userIntent.ybSoftwareVersion;
      if (!KubernetesUtil.isNonRestartGflagsUpgradeSupported(softwareVersion)) {
        throw new PlatformServiceException(
            BAD_REQUEST,
            String.format(
                "Software version %s does not support Point In Time Recovery enabled backup"
                    + " schedules",
                softwareVersion));
      }
    }
    verifyDbAPIsRunning(universe.getUniverseDetails().getPrimaryCluster().userIntent);
  }

  private void verifyDbAPIsRunning(UserIntent userIntent) {
    if (this.scheduleParams.backupType != null) {
      if (this.scheduleParams.backupType.equals(CommonTypes.TableType.PGSQL_TABLE_TYPE)
          && !userIntent.enableYSQL) {
        throw new PlatformServiceException(
            BAD_REQUEST, "Cannot take backups on YSQL tables if API is disabled");
      }
      if (this.scheduleParams.backupType.equals(CommonTypes.TableType.YQL_TABLE_TYPE)
          && !userIntent.enableYCQL) {
        throw new PlatformServiceException(
            BAD_REQUEST, "Cannot take backups on YCQL tables if API is disabled");
      }
    }
  }

  /**
   * The create task's checks when it is submitted, shared by CreateBackupSchedule and its
   * Kubernetes variant. {@code universe} is needed only on the first try.
   */
  public void validateCreate(
      boolean isFirstTry,
      @Nullable Universe universe,
      BackupHelper backupHelper,
      CustomerConfigService customerConfigService) {
    if (newScheduleUUID == null) {
      scheduleParams.validateExistingSchedule(customerUUID, isFirstTry);
    } else {
      checkNameFree();
    }
    if (isFirstTry) {
      scheduleParams.validateScheduleParams(backupHelper, universe);
      boolean useStorageConfig =
          !validateStorageConfigInTask
              && !backupHelper.isSkipConfigBasedPreflightValidation(universe);
      scheduleParams.validateStorageConfigOnCreate(
          customerConfigService, backupHelper, useStorageConfig /* useConfig */, customerUUID);
    }
  }

  /** v2 create: no schedule other than {@link #newScheduleUUID} may have the name. */
  private void checkNameFree() {
    Schedule.maybeGetScheduleByUniverseWithName(
            scheduleParams.scheduleName, scheduleParams.getUniverseUUID(), customerUUID)
        .filter(existing -> !existing.getScheduleUUID().equals(newScheduleUUID))
        .ifPresent(
            existing -> {
              throw new PlatformServiceException(
                  BAD_REQUEST,
                  String.format(
                      "A backup schedule named %s was created after this request; choose another"
                          + " name",
                      existing.getScheduleName()));
            });
  }

  /**
   * v2 create, run by the task once it holds the universe lock: creates the schedule in Creating
   * with {@link #newScheduleUUID}, or returns it when a retry of the task already created it. Not
   * named get...: the task params are serialized as a bean, which would call it.
   */
  public Schedule findOrCreateNewSchedule() {
    Optional<Schedule> existing = Schedule.maybeGet(customerUUID, newScheduleUUID);
    if (existing.isPresent()) {
      return existing.get();
    }
    checkNameFree();
    // Saved as the schedule's task params, which each scheduled backup runs with.
    scheduleParams.customerUUID = customerUUID;
    try {
      return Schedule.create(
          newScheduleUUID,
          customerUUID,
          scheduleParams.getUniverseUUID(),
          scheduleParams,
          TaskType.CreateBackup,
          scheduleParams.schedulingFrequency,
          scheduleParams.cronExpression,
          scheduleParams.useLocalTimezone,
          scheduleParams.frequencyTimeUnit,
          scheduleParams.scheduleName,
          Schedule.State.Creating);
    } catch (DuplicateKeyException e) {
      // Another create took the name between the check above and the insert.
      checkNameFree();
      throw e;
    }
  }

  /**
   * Removes a schedule the v2 create task created, when the create fails before the schedule is
   * Active, so that its name is free for a retry. The failed task says why. Only a schedule still
   * in Creating is removed. If it can't be removed, it is marked Error, so that it doesn't show as
   * CREATING for good. Never throws: the caller rethrows the create's own error.
   */
  public static void removeCreatingSchedule(UUID customerUUID, UUID scheduleUUID) {
    try {
      Schedule.maybeGet(customerUUID, scheduleUUID)
          .filter(schedule -> schedule.getStatus() == Schedule.State.Creating)
          .ifPresent(
              schedule -> {
                ScheduleTask.getAllTasks(scheduleUUID).forEach(Model::delete);
                schedule.delete();
                log.info("Removed backup schedule {} whose create failed", scheduleUUID);
              });
    } catch (RuntimeException e) {
      log.error("Could not remove backup schedule {} whose create failed", scheduleUUID, e);
      try {
        Schedule.updateStatusAndSave(customerUUID, scheduleUUID, Schedule.State.Error);
      } catch (RuntimeException e2) {
        log.error("Could not mark backup schedule {} Error either", scheduleUUID, e2);
      }
    }
  }

  /**
   * Clears the params only the v2 create sets, for task params bound from a v1 request body, which
   * could otherwise set them.
   */
  public void clearV2CreateParams() {
    newScheduleUUID = null;
    validateStorageConfigInTask = false;
  }

  public static class Converter extends BaseConverter<BackupScheduleTaskParams> {}
}
