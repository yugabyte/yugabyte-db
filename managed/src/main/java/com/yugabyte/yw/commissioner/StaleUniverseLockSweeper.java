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
import java.util.Optional;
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
        if (taskExecutor.maybeGetRunnableTask(lockingTaskUUID).isPresent()) {
          continue;
        }
        // A paused task has already released its lock, so Paused counts as finished, and so does
        // a deleted task record.
        Optional<TaskInfo.State> state =
            TaskInfo.maybeGet(lockingTaskUUID).map(TaskInfo::getTaskState);
        if (state.map(TaskInfo.TERMINAL_STATES::contains).orElse(true)) {
          release(
              universeUUID,
              lockingTaskUUID,
              state.filter(s -> s == TaskInfo.State.Paused).isPresent());
        }
      } catch (Exception e) {
        log.error("Failed to check the lock on universe {}", universeUUID, e);
      }
    }
  }

  private void release(UUID universeUUID, UUID lockingTaskUUID, boolean paused) {
    Universe.saveDetails(
        universeUUID,
        universe -> {
          UniverseDefinitionTaskParams details = universe.getUniverseDetails();
          if (details.updateInProgress
              && Objects.equals(details.lockingTaskUUID, lockingTaskUUID)) {
            details.updateInProgress = false;
            details.lockingTaskUUID = null;
            if (Objects.equals(details.updatingTaskUUID, lockingTaskUUID)) {
              details.updatingTask = null;
              details.autoRollbackPerformed = false;
              if (paused && details.updateSucceeded) {
                // Do what the paused task's own unlock does, so that resuming it freezes the
                // universe again. Keep placementModificationTaskUuid, which resume matches on.
                details.updatingTaskUUID = null;
                if (details.placementModificationTaskUuid == null
                    || details.placementModificationTaskUuid.equals(lockingTaskUUID)) {
                  universe.setStateTransitionDetails(null);
                }
              }
              // Otherwise keep the ownership UUIDs, as the unlock API does, so that a failed task
              // can be retried or rolled back.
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
