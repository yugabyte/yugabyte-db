package com.yugabyte.yw.commissioner.tasks;

import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.commissioner.UserTaskDetails.SubTaskGroupType;
import com.yugabyte.yw.common.DrConfigStates;
import com.yugabyte.yw.common.XClusterUniverseService;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.XClusterConfig;
import javax.inject.Inject;
import lombok.extern.slf4j.Slf4j;

@Slf4j
public class PauseXClusterUniverses extends XClusterConfigTaskBase {

  @Inject
  protected PauseXClusterUniverses(
      BaseTaskDependencies baseTaskDependencies, XClusterUniverseService xClusterUniverseService) {
    super(baseTaskDependencies, xClusterUniverseService);
  }

  // The source is locked first. Check both keys then, so a target KMS failure does not leave the
  // source frozen.
  @Override
  protected void createPrecheckTasks(Universe universe) {
    super.createPrecheckTasks(universe);
    XClusterConfig xClusterConfig = getXClusterConfigFromTaskParams();
    // As in PauseUniverse, a retry only finishes stopping processes, which needs no key.
    if (!universe.getUniverseUUID().equals(xClusterConfig.getSourceUniverseUUID())
        || !isFirstTry()) {
      return;
    }
    createCheckUniverseKeyInKmsTask(universe);
    createCheckUniverseKeyInKmsTask(
        Universe.getOrBadRequest(xClusterConfig.getTargetUniverseUUID()));
  }

  @Override
  public void run() {
    log.info("Running {}", getName());

    XClusterConfig xClusterConfig = getXClusterConfigFromTaskParams();
    Universe sourceUniverse = Universe.getOrBadRequest(xClusterConfig.getSourceUniverseUUID());
    Universe targetUniverse = Universe.getOrBadRequest(xClusterConfig.getTargetUniverseUUID());

    try {
      // Lock the source universe.
      lockAndFreezeUniverseForUpdate(
          sourceUniverse.getUniverseUUID(), sourceUniverse.getVersion(), null /* Txn callback */);
      try {
        // Lock the target universe.
        lockAndFreezeUniverseForUpdate(
            targetUniverse.getUniverseUUID(), targetUniverse.getVersion(), null /* Txn callback */);

        // Used in createUpdateWalRetentionTasks.
        taskParams().setUniverseUUID(sourceUniverse.getUniverseUUID());
        taskParams().clusters = sourceUniverse.getUniverseDetails().clusters;
        createUpdateWalRetentionTasks(sourceUniverse, XClusterUniverseAction.PAUSE);

        createSetReplicationPausedTask(xClusterConfig, true /* pause */);

        if (xClusterConfig.isUsedForDr()) {
          createSetDrStatesTask(
              xClusterConfig,
              DrConfigStates.State.Paused,
              DrConfigStates.SourceUniverseState.ReplicationPaused,
              DrConfigStates.TargetUniverseState.ReplicationPaused,
              null /* keyspacePending */);
        }

        createPauseUniverseTasks(
            sourceUniverse, Customer.get(sourceUniverse.getCustomerId()).getUuid());

        taskParams().setUniverseUUID(targetUniverse.getUniverseUUID());
        createPauseUniverseTasks(
            targetUniverse, Customer.get(targetUniverse.getCustomerId()).getUuid());

        createMarkUniverseUpdateSuccessTasks(sourceUniverse.getUniverseUUID())
            .setSubTaskGroupType(SubTaskGroupType.PauseUniverse);

        createMarkUniverseUpdateSuccessTasks(targetUniverse.getUniverseUUID())
            .setSubTaskGroupType(SubTaskGroupType.PauseUniverse);

        getRunnableTask().runSubTasks();

      } finally {
        // Unlock the target universe.
        unlockUniverseForUpdate(targetUniverse.getUniverseUUID());
      }
    } catch (Throwable t) {
      log.error("{} hit error : {}", getName(), t.getMessage());
      throw t;
    } finally {
      // Unlock the source universe.
      unlockUniverseForUpdate(sourceUniverse.getUniverseUUID());
    }
    log.info("Completed {}", getName());
  }
}
