package com.yugabyte.yw.commissioner.tasks.subtasks;

import com.yugabyte.yw.commissioner.AbstractTaskBase;
import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.common.backuprestore.BackupUtil;
import com.yugabyte.yw.forms.AbstractTaskParams;
import com.yugabyte.yw.forms.BackupTableParams;
import com.yugabyte.yw.models.Backup;
import com.yugabyte.yw.models.Backup.BackupState;
import com.yugabyte.yw.models.configs.CustomerConfig;
import java.util.HashSet;
import java.util.Set;
import java.util.UUID;
import javax.inject.Inject;
import lombok.extern.slf4j.Slf4j;

@Slf4j
public class DeleteBackupYb extends AbstractTaskBase {

  @Inject
  public DeleteBackupYb(BaseTaskDependencies baseTaskDependencies) {
    super(baseTaskDependencies);
  }

  public static class Params extends AbstractTaskParams {
    public UUID customerUUID;
    public UUID backupUUID;
    public boolean deleteForcefully;
    // Do not fail the subtask if the backup does not exist or cannot be queued for deletion.
    public boolean ignoreErrors;
    // Deletes the files with this storage config instead of the backup's, and the task records it
    // in the backups it leaves queued (v1 deleteYb also writes it into the named backup before
    // submitting the task).
    public UUID storageConfigUUID;
  }

  public Params params() {
    return (Params) taskParams;
  }

  @Override
  public void run() {
    Backup backup;
    try {
      backup = Backup.getOrBadRequest(params().customerUUID, params().backupUUID);
    } catch (Exception e) {
      if (params().ignoreErrors) {
        log.warn(
            "Ignoring the error fetching backup {} for deletion: {}",
            params().backupUUID,
            e.getMessage());
        return;
      }
      throw e;
    }
    if (Backup.IN_PROGRESS_STATES.contains(backup.getState())) {
      log.error("Cannot delete backup that are in {} state", backup.getState());
      return;
    }
    boolean updateState = true;
    try {
      CustomerConfig override = null;
      if (params().storageConfigUUID != null) {
        override = CustomerConfig.get(params().customerUUID, params().storageConfigUUID);
        if (override == null) {
          throw new RuntimeException("No storage config " + params().storageConfigUUID);
        }
        backupHelper.validateStorageConfigOnBackup(override, backup);
      } else {
        backupHelper.validateStorageConfigOnBackup(backup);
      }
      Set<Backup> backupsToDelete = new HashSet<>();
      if (backup.isParentBackup()) {
        if (BackupUtil.checkInProgressIncrementalBackup(backup)) {
          updateState = false;
          throw new RuntimeException(
              "Cannot delete backup "
                  + backup.getBackupUUID()
                  + " as a incremental/full backup is in progress.");
        }
        backupsToDelete.addAll(
            Backup.fetchAllBackupsByBaseBackupUUID(
                backup.getCustomerUUID(), backup.getBackupUUID(), null /* state */));
      }
      backupsToDelete.add(backup);
      for (Backup backupToBeDeleted : backupsToDelete) {
        // The override goes into every backup this task leaves queued, including one an earlier
        // delete queued, and before queuing it, so that the garbage collector deletes its files
        // with the new config, unless a collector pass already picked up a backup queued earlier.
        if (override != null) {
          backupToBeDeleted.refresh();
          if (backupToBeDeleted.getState() == BackupState.QueuedForDeletion
              || backupToBeDeleted.canTransitionTo(BackupState.QueuedForDeletion)) {
            BackupTableParams info = backupToBeDeleted.getBackupInfo();
            info.storageConfigUUID = override.getConfigUUID();
            // Script-based NFS deletes resolve the config of each keyspace's entry.
            if (info.backupList != null) {
              for (BackupTableParams entry : info.backupList) {
                entry.storageConfigUUID = override.getConfigUUID();
              }
            }
            backupToBeDeleted.updateBackupInfo(info);
          }
        }
        backupToBeDeleted.transitionState(BackupState.QueuedForDeletion);
      }
      if (params().deleteForcefully) {
        backupsToDelete.forEach(
            (backupToBeDeleted) ->
                backupToBeDeleted.transitionState(BackupState.QueuedForForcedDeletion));
      }
    } catch (Exception e) {
      log.error("Errored out with: " + e);
      if (updateState) {
        backup.transitionState(BackupState.FailedToDelete);
      }
      if (params().ignoreErrors) {
        log.warn(
            "Ignoring the error queueing backup {} for deletion: {}",
            params().backupUUID,
            e.getMessage());
        return;
      }
      throw new RuntimeException(e.getMessage());
    }
  }
}
