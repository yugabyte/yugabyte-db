package com.yugabyte.yw.commissioner.tasks;

import com.google.common.collect.ImmutableList;
import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.commissioner.ITask.Abortable;
import com.yugabyte.yw.commissioner.ITask.Retryable;
import com.yugabyte.yw.commissioner.tasks.subtasks.xcluster.FetchXClusterSafetime;
import com.yugabyte.yw.common.RedactingService;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.common.operator.OperatorStatusUpdater;
import com.yugabyte.yw.common.operator.OperatorStatusUpdaterFactory;
import com.yugabyte.yw.common.services.config.YbClientConfig;
import com.yugabyte.yw.common.services.config.YbClientConfigFactory;
import com.yugabyte.yw.forms.RestoreSnapshotScheduleParams;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.Universe;
import java.time.Duration;
import java.util.List;
import java.util.UUID;
import java.util.concurrent.TimeUnit;
import javax.inject.Inject;
import lombok.extern.slf4j.Slf4j;
import org.yb.client.ListSnapshotRestorationsResponse;
import org.yb.client.RestoreSnapshotScheduleResponse;
import org.yb.client.SnapshotRestorationInfo;
import org.yb.client.YBClientApi;
import org.yb.master.CatalogEntityInfo.SysSnapshotEntryPB.State;

@Slf4j
@Retryable
@Abortable
public class RestoreSnapshotSchedule extends UniverseTaskBase {
  public static final List<State> RESTORATION_VALID_STATES =
      ImmutableList.of(State.RESTORING, State.RESTORED);

  private final OperatorStatusUpdater kubernetesStatus;
  private final YbClientConfigFactory ybClientConfigFactory;

  @Inject
  protected RestoreSnapshotSchedule(
      BaseTaskDependencies baseTaskDependencies,
      OperatorStatusUpdaterFactory operatorStatusUpdaterFactory,
      YbClientConfigFactory ybClientConfigFactory) {
    super(baseTaskDependencies);
    this.kubernetesStatus = operatorStatusUpdaterFactory.create();
    this.ybClientConfigFactory = ybClientConfigFactory;
  }

  @Override
  protected RestoreSnapshotScheduleParams taskParams() {
    return (RestoreSnapshotScheduleParams) taskParams;
  }

  @Override
  public String getName() {
    return String.format(
        "%s(universeUuid=%s, pitrConfigUUID=%s, restoreTimeInMillis=%s)",
        super.getName(),
        taskParams().getUniverseUUID(),
        taskParams().pitrConfigUUID,
        taskParams().restoreTimeInMillis);
  }

  @Override
  public void run() {
    log.info("Running {}", getName());

    if (taskParams().xClusterSafetimeNamespaceId != null) {
      taskParams().restoreTimeInMillis =
          TimeUnit.MICROSECONDS.toMillis(
              FetchXClusterSafetime.getSafetimeEpochUs(
                  getTaskCache(), taskParams().xClusterSafetimeNamespaceId));
      log.info(
          "Restoring to the xCluster safetime of namespace {}: {}",
          taskParams().xClusterSafetimeNamespaceId,
          taskParams().restoreTimeInMillis);
      // The subtask was saved when it was created, before the safetime was fetched. Save it again
      // for its stored params to show the time it restores to.
      TaskInfo.updateInTxn(
          getTaskUUID(),
          tf -> tf.setTaskParams(RedactingService.filterSecretFieldsForStorage(getTaskParams())));
    }

    Universe universe = Universe.getOrBadRequest(taskParams().getUniverseUUID());
    try (YBClientApi client = getClientToRestoreSnapshotSchedule(universe)) {

      UUID restorationUuid = null;

      // First, check if a restoration matching the schedule ID and restore time already exists.
      ListSnapshotRestorationsResponse restorationsResponse =
          client.listSnapshotRestorations(null /* restorationUUID */);

      List<SnapshotRestorationInfo> restorations =
          restorationsResponse.getSnapshotRestorationInfoList();
      for (SnapshotRestorationInfo restoration : restorations) {
        // Find restoration matching schedule UUID and restore time.
        if (restoration.getScheduleUUID().equals(taskParams().pitrConfigUUID)) {
          long restoreAtMillis = restoration.getRestoreTime();
          if (restoreAtMillis == taskParams().restoreTimeInMillis) {
            restorationUuid = restoration.getRestorationUUID();
            break;
          }
        }
      }

      if (restorationUuid == null) {
        // Start a new restoration since no matching restoration was found.
        RestoreSnapshotScheduleResponse resp =
            client.restoreSnapshotSchedule(
                taskParams().pitrConfigUUID, taskParams().restoreTimeInMillis);
        if (resp.hasError()) {
          String errorMsg = getName() + " failed due to error: " + resp.errorMessage();
          log.error(errorMsg);
          throw new RuntimeException(errorMsg);
        }
        restorationUuid = resp.getRestorationUUID();
        log.info(
            "Restoration matching schedule UUID {} and restore time {} created. "
                + "Restoration UUID: {}",
            taskParams().pitrConfigUUID,
            taskParams().restoreTimeInMillis,
            restorationUuid);
      } else {
        log.info(
            "Restoration matching schedule UUID {} and restore time {} already exists. "
                + "Restoration UUID: {}",
            taskParams().pitrConfigUUID,
            taskParams().restoreTimeInMillis,
            restorationUuid);
      }

      // Ensure that the restoration reaches the RESTORED state.
      ensureStateIsRestored(client, universe, restorationUuid);
    } catch (Exception e) {
      log.error("{} hit exception: {}", getName(), e.getMessage());
      kubernetesStatus.updatePitrRestoreStatus(
          "The PITR restore task failed: " + e.getMessage(), getUserTaskUUID(), universe);
      throw new RuntimeException(e);
    }

    kubernetesStatus.updatePitrRestoreStatus(
        "The PITR restore task finished successfully", getUserTaskUUID(), universe);
    log.info("Completed {}", getName());
  }

  protected YBClientApi getClientToRestoreSnapshotSchedule(Universe universe) {
    long timeoutMs =
        confGetter
            .getConfForScope(universe, UniverseConfKeys.restoreSnapshotScheduleTimeout)
            .toMillis();
    YbClientConfig clientConfig =
        ybClientConfigFactory.create(
            universe.getMasterAddresses(),
            universe.getCertificateNodetoNode(),
            timeoutMs,
            timeoutMs);
    return ybService.getClientWithConfig(clientConfig.withClientCertOf(universe));
  }

  private void ensureStateIsRestored(YBClientApi client, Universe universe, UUID restorationUuid) {
    Duration pitrRestorePollDelay =
        confGetter.getConfForScope(universe, UniverseConfKeys.pitrRestorePollDelay);
    long pitrRestorePollDelayMs = pitrRestorePollDelay.toMillis();
    long pitrRestoreTimeoutMs =
        confGetter.getConfForScope(universe, UniverseConfKeys.pitrRestoreTimeout).toMillis();
    long startTime = System.currentTimeMillis();
    long remainingTimeoutMs = pitrRestoreTimeoutMs - (System.currentTimeMillis() - startTime);

    doWithConstTimeout(
        pitrRestorePollDelayMs,
        remainingTimeoutMs,
        () -> {
          try {
            ListSnapshotRestorationsResponse listSnapshotRestorationsResponse =
                client.listSnapshotRestorations(restorationUuid);

            List<SnapshotRestorationInfo> snapshotRestorationInfoList =
                listSnapshotRestorationsResponse.getSnapshotRestorationInfoList();
            SnapshotRestorationInfo snapshotRestorationInfo =
                snapshotRestorationInfoList.stream()
                    .filter(sri -> restorationUuid.equals(sri.getRestorationUUID()))
                    .findFirst()
                    .orElseThrow(
                        () ->
                            new RuntimeException(
                                String.format(
                                    "Restore snapshot response for restore UUID %s not found",
                                    restorationUuid)));

            State currentState = snapshotRestorationInfo.getState();
            if (State.RESTORED.equals(currentState)) {
              // Restoration is complete.
              return;
            }
            if (State.RESTORING.equals(currentState)) {
              // Restoration is still in progress; continue polling.
              throw new RuntimeException("Snapshot is still in RESTORING state");
            }
            throw new RuntimeException(
                String.format(
                    "Restoration is in an invalid state: %s. Valid states are: %s",
                    currentState, RESTORATION_VALID_STATES));
          } catch (Exception e) {
            throw new RuntimeException(e);
          }
        });
  }
}
