// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks;

import com.google.inject.Inject;
import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.commissioner.UserTaskDetails;
import com.yugabyte.yw.common.XClusterUniverseService;
import com.yugabyte.yw.forms.DrConfigTaskParams;
import com.yugabyte.yw.models.DrConfig;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.XClusterConfig;
import java.util.List;
import lombok.extern.slf4j.Slf4j;

@Slf4j
public class EditDrConfigParams extends XClusterConfigTaskBase {

  @Inject
  protected EditDrConfigParams(
      BaseTaskDependencies baseTaskDependencies, XClusterUniverseService xClusterUniverseService) {
    super(baseTaskDependencies, xClusterUniverseService);
  }

  @Override
  protected DrConfigTaskParams taskParams() {
    return (DrConfigTaskParams) taskParams;
  }

  @Override
  public String getName() {
    return String.format(
        "%s(uuid=%s,universe=%s)",
        this.getClass().getSimpleName(),
        taskParams().getDrConfig().getUuid(),
        taskParams().getUniverseUUID());
  }

  @Override
  public void run() {
    log.info("Running {}", getName());

    DrConfig drConfig = getDrConfigFromTaskParams();
    XClusterConfig xClusterConfig = drConfig.getActiveXClusterConfig();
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
        {
          try {
            // Editing the parameters does not change the replication. So this task, whether it
            // succeeds or fails, leaves the DR config state and the xCluster config status as
            // they are. They describe the replication, and other tasks rely on them to tell
            // what the last task that changed the replication left behind.
            if (taskParams().getPitrParams() != null) {
              // Bring the PITR config of every replicated database, on both universes, to the
              // requested parameters. This is derived from the databases in replication rather
              // than the PITR configs that currently exist, so that running the edit again after
              // it failed between deleting and recreating a PITR config recreates that one too.
              // A halted DR config is left out: the target of its xCluster config is the old
              // primary, which may be down after the failover, and the restart that repairs the
              // DR config brings the PITR configs to the parameters stored below.
              if (!xClusterConfig.isSkipSnapshotSchedules() && !drConfig.isHalted()) {
                for (String dbName :
                    getReplicatedDbNames(ybService, xClusterConfig, sourceUniverse)) {
                  for (Universe universe : List.of(targetUniverse, sourceUniverse)) {
                    createPitrConfigIfRequired(
                        xClusterConfig,
                        universe,
                        xClusterConfig.getTableTypeAsCommonType(),
                        dbName,
                        taskParams().getPitrParams());
                  }
                }
              }

              // Record the new parameters on the DR config only after all the PITR configs that
              // this edit changes have them, so that the DR config does not claim parameters that
              // were not applied and the same edit can be requested again after a failure.
              createUpdateDrConfigParamsTask(
                  drConfig.getUuid(),
                  null /* bootstrapParams */,
                  taskParams().getPitrParams(),
                  null /* webhookUrls */);
            }

            if (taskParams().getBootstrapParams() != null) {
              createUpdateDrConfigParamsTask(
                  drConfig.getUuid(),
                  taskParams().getBootstrapParams(),
                  null /* pitrParams */,
                  null /* webhookUrls */);
            }

            if (taskParams().getWebhookUrls() != null) {
              createUpdateDrConfigParamsTask(
                  drConfig.getUuid(),
                  null /* bootstrapParams */,
                  null /* pitrParams */,
                  taskParams().getWebhookUrls());
            }

            createMarkUniverseUpdateSuccessTasks(targetUniverse.getUniverseUUID())
                .setSubTaskGroupType(UserTaskDetails.SubTaskGroupType.ConfigureUniverse);

            createMarkUniverseUpdateSuccessTasks(sourceUniverse.getUniverseUUID())
                .setSubTaskGroupType(UserTaskDetails.SubTaskGroupType.ConfigureUniverse);

            getRunnableTask().runSubTasks();

          } catch (Exception e) {
            throw e;
          }
        }
      } finally {
        // Unlock the target universe.
        unlockUniverseForUpdate(targetUniverse.getUniverseUUID());
      }
    } catch (Exception e) {
      log.error("{} hit error : {}", getName(), e.getMessage());
      throw new RuntimeException(e);
    } finally {
      // Unlock the source universe.
      unlockUniverseForUpdate(sourceUniverse.getUniverseUUID());
    }
  }
}
