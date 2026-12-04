// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks;

import com.google.inject.Inject;
import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.commissioner.UserTaskDetails;
import com.yugabyte.yw.common.DrConfigStates.State;
import com.yugabyte.yw.common.XClusterUniverseService;
import com.yugabyte.yw.forms.DrConfigTaskParams;
import com.yugabyte.yw.models.DrConfig;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.XClusterConfig;
import com.yugabyte.yw.models.XClusterConfig.ConfigType;
import com.yugabyte.yw.models.XClusterConfig.XClusterConfigStatusType;
import java.util.Collections;
import java.util.List;
import java.util.Set;
import java.util.TreeSet;
import java.util.stream.Collectors;
import lombok.extern.slf4j.Slf4j;
import org.yb.master.MasterTypes;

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

  /** Returns the names of the databases that the xCluster config replicates. */
  private Set<String> getReplicatedDbNames(XClusterConfig xClusterConfig, Universe sourceUniverse) {
    Set<MasterTypes.NamespaceIdentifierPB> namespaces;
    if (xClusterConfig.getType() == ConfigType.Db) {
      Set<String> dbIds = xClusterConfig.getDbIds();
      // An empty filter would return all the databases of the universe.
      namespaces =
          dbIds.isEmpty()
              ? Collections.emptySet()
              : getNamespaces(ybService, sourceUniverse, dbIds);
    } else {
      namespaces =
          getNamespaces(getTableInfoList(ybService, sourceUniverse, xClusterConfig.getTableIds()));
    }
    // Sort the names to add the subtasks in a deterministic order.
    return namespaces.stream()
        .map(MasterTypes.NamespaceIdentifierPB::getName)
        .collect(Collectors.toCollection(TreeSet::new));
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

            createXClusterConfigSetStatusTask(xClusterConfig, XClusterConfigStatusType.Updating);

            if (taskParams().getPitrParams() != null) {
              // Bring the PITR config of every replicated database, on both universes, to the
              // requested parameters. This is derived from the databases in replication rather
              // than the PITR configs that currently exist, so that running the edit again after
              // it failed between deleting and recreating a PITR config recreates that one too.
              if (!xClusterConfig.isSkipSnapshotSchedules()) {
                for (String dbName : getReplicatedDbNames(xClusterConfig, sourceUniverse)) {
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

              // Record the new parameters on the DR config only after all the PITR configs have
              // them, so that the DR config does not claim parameters that were not applied and
              // the same edit can be requested again after a failure.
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

            createSetDrStatesTask(
                    xClusterConfig,
                    State.Replicating,
                    null /* sourceUniverseState */,
                    null /* targetUniverseState */,
                    null /* keyspacePending */)
                .setSubTaskGroupType(UserTaskDetails.SubTaskGroupType.ConfigureUniverse);

            createXClusterConfigSetStatusTask(xClusterConfig, XClusterConfigStatusType.Running)
                .setSubTaskGroupType(UserTaskDetails.SubTaskGroupType.ConfigureUniverse);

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
      xClusterConfig.updateStatus(XClusterConfigStatusType.Failed);
      throw new RuntimeException(e);
    } finally {
      // Unlock the source universe.
      unlockUniverseForUpdate(sourceUniverse.getUniverseUUID());
    }
  }
}
