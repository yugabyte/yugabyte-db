// Copyright (c) YugabyteDB, Inc.
package com.yugabyte.yw.commissioner.tasks;

import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.commissioner.ITask.Retryable;
import com.yugabyte.yw.commissioner.TaskExecutor.SubTaskGroup;
import com.yugabyte.yw.commissioner.UserTaskDetails.SubTaskGroupType;
import com.yugabyte.yw.common.DrConfigStates.SourceUniverseState;
import com.yugabyte.yw.common.DrConfigStates.State;
import com.yugabyte.yw.common.DrConfigStates.TargetUniverseState;
import com.yugabyte.yw.common.XClusterUniverseService;
import com.yugabyte.yw.common.operator.OperatorStatusUpdater;
import com.yugabyte.yw.common.operator.OperatorStatusUpdaterFactory;
import com.yugabyte.yw.forms.DrConfigSafetimeResp.NamespaceSafetime;
import com.yugabyte.yw.models.DrConfig;
import com.yugabyte.yw.models.PitrConfig;
import com.yugabyte.yw.models.Restore;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.XClusterConfig;
import com.yugabyte.yw.models.XClusterConfig.ConfigType;
import com.yugabyte.yw.models.XClusterConfig.XClusterConfigStatusType;
import com.yugabyte.yw.models.XClusterTableConfig;
import java.util.LinkedHashMap;
import java.util.Map;
import java.util.Objects;
import java.util.Optional;
import java.util.Set;
import java.util.concurrent.TimeUnit;
import java.util.stream.Collectors;
import javax.inject.Inject;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.collections4.MapUtils;
import org.yb.master.MasterReplicationOuterClass.GetXClusterSafeTimeResponsePB.NamespaceSafeTimePB;
import org.yb.master.MasterTypes.NamespaceIdentifierPB;

@Slf4j
@Retryable
public class FailoverDrConfig extends EditDrConfig {

  private final OperatorStatusUpdater kubernetesStatus;

  @Inject
  protected FailoverDrConfig(
      BaseTaskDependencies baseTaskDependencies,
      XClusterUniverseService xClusterUniverseService,
      OperatorStatusUpdaterFactory operatorStatusUpdaterFactory) {
    super(baseTaskDependencies, xClusterUniverseService, operatorStatusUpdaterFactory);
    this.kubernetesStatus = operatorStatusUpdaterFactory.create();
  }

  @Override
  public String getName() {
    return String.format(
        "%s(uuid=%s,universe=%s,drConfig=%s)",
        this.getClass().getSimpleName(),
        taskParams().getDrConfig().getUuid(),
        taskParams().getUniverseUUID(),
        taskParams().getDrConfig());
  }

  @Override
  public void run() {
    log.info("Running {}", getName());

    XClusterConfig currentXClusterConfig = taskParams().getOldXClusterConfig();
    // Either the task is created which means the old xCluster config exists or the task is retry-ed
    //  which means the old xCluster config can potentially be deleted.
    if (isFirstTry() && Objects.isNull(currentXClusterConfig)) {
      throw new IllegalStateException(
          "The old xCluster config does not exist and cannot do a failover");
    } else if (!isFirstTry() && Objects.isNull(currentXClusterConfig)) {
      log.warn("The old xCluster config got deleted in the previous run");
    }
    XClusterConfig failoverXClusterConfig = getXClusterConfigFromTaskParams();
    // In failoverXClusterConfig, the source and target universes are swapped.
    Universe sourceUniverse =
        Universe.getOrBadRequest(failoverXClusterConfig.getTargetUniverseUUID());
    Universe targetUniverse =
        Universe.getOrBadRequest(failoverXClusterConfig.getSourceUniverseUUID());
    Map<String, Long> namespaceIdSafetimeEpochUsMap =
        taskParams().getNamespaceIdSafetimeEpochUsMap();
    boolean taskSucceeded = false;
    try {
      // Lock the source universe.
      lockAndFreezeUniverseForUpdate(
          sourceUniverse.getUniverseUUID(), sourceUniverse.getVersion(), null /* Txn callback */);
      try {
        // Lock the target universe.
        lockAndFreezeUniverseForUpdate(
            targetUniverse.getUniverseUUID(), targetUniverse.getVersion(), null /* Txn callback */);

        if (Objects.nonNull(currentXClusterConfig)) {
          // We rely on what was recorded on the xCluster config when it was created rather than
          // the runtime flag or whether it has PITR configs: a config that is expected to have
          // PITR configs but has lost them must fail the PITR path, not silently fail over with
          // on-demand snapshots.
          boolean useOnDemandFailover = currentXClusterConfig.isSkipSnapshotSchedules();
          if (!currentXClusterConfig.isPaused()) {
            createSetDrStatesTask(
                    currentXClusterConfig,
                    State.FailoverInProgress,
                    SourceUniverseState.DrFailed,
                    TargetUniverseState.SwitchingToDrPrimary,
                    null /* keyspacePending */)
                .setSubTaskGroupType(SubTaskGroupType.PauseReplication);

            // The source and target universes are swapped in `failoverXClusterConfig`, so set the
            // target universe state of that config which the source universe of the main config to
            // `DrFailed`.
            createSetDrStatesTask(
                    failoverXClusterConfig,
                    null /* drConfigState */,
                    null /* sourceUniverseState */,
                    TargetUniverseState.DrFailed,
                    null /* keyspacePending */)
                .setSubTaskGroupType(SubTaskGroupType.PauseReplication);

            if (!useOnDemandFailover) {
              // The PITR path pauses replication explicitly. The on-demand path skips this
              // step because the DB-side failover task handles pausing internally.
              createSetReplicationPausedTask(currentXClusterConfig, true /* pause */)
                  .setSubTaskGroupType(SubTaskGroupType.PauseReplication);
            }
          }

          if (useOnDemandFailover) {
            // The DB-side XClusterFailover RPC handles the full failover lifecycle including
            // on-demand snapshot creation and restoration to safe time.
            createXClusterFailoverWithOnDemandSnapshotTask(currentXClusterConfig)
                .setSubTaskGroupType(SubTaskGroupType.XClusterFailover);

            // The DB already deleted the replication group. Clean up the YBA-side entry.
            createDeleteXClusterConfigEntryTask(currentXClusterConfig)
                .setSubTaskGroupType(SubTaskGroupType.DeleteXClusterReplication);
          } else {
            // PITR failover path.
            Set<NamespaceIdentifierPB> namespaces;
            if (failoverXClusterConfig.getType().equals(ConfigType.Db)) {
              namespaces = getNamespaces(this.ybService, targetUniverse, taskParams().getDbs());
            } else {
              namespaces = getNamespaces(taskParams().getTableInfoList());
            }

            // Find the PITR config of each DB before any subtask runs, so that a failover that
            // cannot be done fails before it pauses the replication.
            Map<NamespaceIdentifierPB, PitrConfig> namespacePitrConfigMap = new LinkedHashMap<>();
            for (NamespaceIdentifierPB namespace : namespaces) {
              Optional<PitrConfig> pitrConfigOptional =
                  PitrConfig.maybeGet(
                      targetUniverse.getUniverseUUID(),
                      failoverXClusterConfig.getTableTypeAsCommonType(),
                      namespace.getName());
              if (pitrConfigOptional.isEmpty()) {
                throw new IllegalStateException(
                    String.format(
                        "No PITR config for database %s.%s found on universe %s",
                        failoverXClusterConfig.getTableTypeAsCommonType(),
                        namespace.getName(),
                        targetUniverse.getUniverseUUID()));
              }
              namespacePitrConfigMap.put(namespace, pitrConfigOptional.get());
            }

            boolean fetchSafetime = MapUtils.isEmpty(namespaceIdSafetimeEpochUsMap);
            if (fetchSafetime) {
              // This read is only to fail before the replication is paused when a DB has no
              // safetime; the safetime to restore to is read by a subtask after the pause.
              verifySafetimeExistsForNamespaces(
                  namespaces, fetchNamespaceIdSafetimeEpochUsMap(targetUniverse));

              // The safetime advances while the replication is running, and the restore does not
              // roll back the DDLs that an automatic mode target has already replayed. A safetime
              // read here can thus be older than such a DDL, and restoring to it keeps the DDL
              // but drops its data. So the safetime to restore to is read by a subtask that runs
              // after the replication is paused. That subtask also waits for the pollers to stop,
              // because a pause RPC that follows one that timed out returns before they do. The
              // master recomputes the safetime on each read.
              createFetchXClusterSafetimeTask(
                      currentXClusterConfig,
                      namespaces.stream()
                          .map(namespace -> namespace.getId().toStringUtf8())
                          .collect(Collectors.toSet()))
                  .setSubTaskGroupType(SubTaskGroupType.PITRRestore);
            } else {
              log.warn(
                  "Using the safetime from the task params; this behavior is deprecated and you"
                      + " should not pass in namespaceIdSafetimeEpochUsMap in the api call");
              verifySafetimeExistsForNamespaces(namespaces, namespaceIdSafetimeEpochUsMap);
            }

            // Use pitr to restore to the safetime for all DBs.
            for (Map.Entry<NamespaceIdentifierPB, PitrConfig> entry :
                namespacePitrConfigMap.entrySet()) {
              String namespaceId = entry.getKey().getId().toStringUtf8();
              SubTaskGroup restoreSubTaskGroup =
                  fetchSafetime
                      ? createRestoreSnapshotScheduleToXClusterSafetimeTask(
                          targetUniverse, entry.getValue(), namespaceId)
                      : createRestoreSnapshotScheduleTask(
                          targetUniverse,
                          entry.getValue(),
                          TimeUnit.MICROSECONDS.toMillis(
                              namespaceIdSafetimeEpochUsMap.get(namespaceId)));
              restoreSubTaskGroup.setSubTaskGroupType(SubTaskGroupType.PITRRestore);
            }

            // Delete the main replication config.
            // MUST skip deleting pitr configs here, otherwise we will not be able to restore to
            // safetime.
            createDeleteXClusterConfigSubtasks(
                currentXClusterConfig,
                false /* keepEntry */,
                true /* forceDelete */,
                false /* deleteSourcePitrConfigs */,
                false /* deleteTargetPitrConfigs */);
          }
        }
        createDrConfigWebhookCallTask(failoverXClusterConfig.getDrConfig());

        createSetDrStatesTask(
                failoverXClusterConfig,
                State.Halted,
                null /* sourceUniverseState */,
                null /* targetUniverseState */,
                null /* keyspacePending */)
            .setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);

        createMarkUniverseUpdateSuccessTasks(targetUniverse.getUniverseUUID())
            .setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);

        createMarkUniverseUpdateSuccessTasks(sourceUniverse.getUniverseUUID())
            .setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);

        getRunnableTask().runSubTasks();
      } catch (Exception e) {
        log.error("{} hit error : {}", getName(), e.getMessage());
        if (Objects.nonNull(currentXClusterConfig)) {
          // Load the xCluster from the DB again because it might be deleted.
          Optional<XClusterConfig> xClusterConfigOptional =
              XClusterConfig.maybeGet(currentXClusterConfig.getUuid());
          if (xClusterConfigOptional.isPresent()
              && !isInMustDeleteStatus(xClusterConfigOptional.get())) {
            xClusterConfigOptional.get().updateStatus(XClusterConfigStatusType.DeletionFailed);
          }
        }
        // Set xCluster config status to failed.
        if (!failoverXClusterConfig.getStatus().equals(XClusterConfigStatusType.Initialized)) {
          failoverXClusterConfig.updateStatus(XClusterConfigStatusType.Failed);
        }
        // Set tables in updating status to failed.
        Set<String> tablesInPendingStatus =
            failoverXClusterConfig.getTableIdsInStatus(
                getTableIds(taskParams().getTableInfoList()),
                X_CLUSTER_TABLE_CONFIG_PENDING_STATUS_LIST);
        failoverXClusterConfig.updateStatusForTables(
            tablesInPendingStatus, XClusterTableConfig.Status.Failed);
        // Set backup and restore status to failed and alter load balanced.
        boolean isLoadBalancerAltered = false;
        for (Restore restore : restoreList) {
          isLoadBalancerAltered = isLoadBalancerAltered || restore.isAlterLoadBalancer();
        }
        handleFailedBackupAndRestore(
            backupList, restoreList, false /* isAbort */, isLoadBalancerAltered);
        throw new RuntimeException(e);
      } finally {
        // Unlock the target universe.
        unlockUniverseForUpdate(targetUniverse.getUniverseUUID());
      }
      taskSucceeded = true;
    } finally {
      // Unlock the source universe.
      unlockUniverseForUpdate(sourceUniverse.getUniverseUUID());
      if (failoverXClusterConfig.isUsedForDr()) {
        DrConfig drConfig = failoverXClusterConfig.getDrConfig();
        drConfig.refresh();
        String message = taskSucceeded ? "Task Succeeded" : "Task Failed";
        kubernetesStatus.updateDrConfigStatus(drConfig, message, getUserTaskUUID());
      }
    }

    log.info("Completed {}", getName());
  }

  private Map<String, Long> fetchNamespaceIdSafetimeEpochUsMap(Universe targetUniverse) {
    return xClusterUniverseService.getNamespaceSafeTimeList(targetUniverse).stream()
        .collect(
            Collectors.toMap(
                NamespaceSafeTimePB::getNamespaceId,
                namespaceSafeTime ->
                    NamespaceSafetime.computeSafetimeEpochUsFromSafeTimeHt(
                        namespaceSafeTime.getSafeTimeHt())));
  }

  private static void verifySafetimeExistsForNamespaces(
      Set<NamespaceIdentifierPB> namespaces, Map<String, Long> namespaceIdSafetimeEpochUsMap) {
    for (NamespaceIdentifierPB namespace : namespaces) {
      if (Objects.isNull(namespaceIdSafetimeEpochUsMap.get(namespace.getId().toStringUtf8()))) {
        throw new IllegalArgumentException(
            String.format("No safetime for namespace %s is found", namespace.getName()));
      }
    }
  }
}
