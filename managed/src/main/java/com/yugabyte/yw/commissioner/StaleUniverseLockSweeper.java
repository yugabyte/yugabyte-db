// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner;

import com.google.common.annotations.VisibleForTesting;
import com.yugabyte.yw.common.PlatformScheduler;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.Universe;
import io.ebean.DB;
import io.ebean.SqlRow;
import java.time.Duration;
import java.util.Objects;
import java.util.UUID;
import javax.inject.Inject;
import javax.inject.Singleton;
import lombok.extern.slf4j.Slf4j;

/**
 * Releases universe locks whose owning task has finished. A task releases its own lock before it
 * finishes, so such a lock was left behind by a release that failed.
 */
@Singleton
@Slf4j
public class StaleUniverseLockSweeper {

  private final PlatformScheduler platformScheduler;
  private final RuntimeConfGetter confGetter;
  private final TaskExecutor taskExecutor;

  @Inject
  public StaleUniverseLockSweeper(
      PlatformScheduler platformScheduler,
      RuntimeConfGetter confGetter,
      TaskExecutor taskExecutor) {
    this.platformScheduler = platformScheduler;
    this.confGetter = confGetter;
    this.taskExecutor = taskExecutor;
  }

  public void start() {
    Duration interval = confGetter.getGlobalConf(GlobalConfKeys.staleUniverseLockSweepInterval);
    if (interval.isZero()) {
      log.info("Stale universe lock sweep is disabled");
      return;
    }
    platformScheduler.schedule(getClass().getSimpleName(), Duration.ZERO, interval, this::sweep);
  }

  @VisibleForTesting
  void sweep() {
    for (SqlRow row :
        DB.sqlQuery(
                "select universe_uuid,"
                    + " (universe_details_json::json)->>'lockingTaskUUID' as locking_task_uuid"
                    + " from universe"
                    + " where (universe_details_json::json)->>'updateInProgress' = 'true'"
                    + " and (universe_details_json::json)->>'lockingTaskUUID' is not null")
            .findList()) {
      UUID universeUUID = row.getUUID("universe_uuid");
      try {
        UUID lockingTaskUUID = UUID.fromString(row.getString("locking_task_uuid"));
        if (isFinished(lockingTaskUUID)) {
          release(universeUUID, lockingTaskUUID);
        }
      } catch (Exception e) {
        log.error("Failed to check the lock on universe {}", universeUUID, e);
      }
    }
  }

  // A paused task has released its lock, and resuming it reuses its UUID, so Paused does not count
  // as finished. A deleted task record does.
  private boolean isFinished(UUID taskUUID) {
    if (taskExecutor.maybeGetRunnableTask(taskUUID).isPresent()) {
      return false;
    }
    return TaskInfo.maybeGet(taskUUID)
        .map(taskInfo -> TaskInfo.COMPLETED_STATES.contains(taskInfo.getTaskState()))
        .orElse(true);
  }

  private void release(UUID universeUUID, UUID lockingTaskUUID) {
    Universe.saveDetails(
        universeUUID,
        universe -> {
          UniverseDefinitionTaskParams details = universe.getUniverseDetails();
          if (details.updateInProgress
              && Objects.equals(details.lockingTaskUUID, lockingTaskUUID)) {
            details.updateInProgress = false;
            details.lockingTaskUUID = null;
            // Keep the ownership UUIDs, as the unlock API does, so that the task, whose unlock
            // failed, can be retried or rolled back.
            if (Objects.equals(details.updatingTaskUUID, lockingTaskUUID)) {
              details.updatingTask = null;
              details.autoRollbackPerformed = false;
            }
            universe.setUniverseDetails(details);
            log.warn(
                "Released the lock on universe {} left by finished task {}",
                universeUUID,
                lockingTaskUUID);
          }
        },
        false);
  }
}
