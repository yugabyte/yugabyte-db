// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common;

import com.google.common.annotations.VisibleForTesting;
import com.google.common.collect.Sets;
import com.google.inject.Inject;
import com.google.inject.Singleton;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.common.services.YBClientService;
import com.yugabyte.yw.forms.BackupRequestParams;
import com.yugabyte.yw.forms.RestoreBackupParams;
import com.yugabyte.yw.forms.UniverseTaskParams;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.TaskType;
import java.util.ArrayList;
import java.util.Date;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.Optional;
import java.util.Set;
import java.util.UUID;
import java.util.concurrent.TimeUnit;
import java.util.stream.Collectors;
import org.apache.commons.collections4.CollectionUtils;
import org.apache.commons.collections4.Equator;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;
import org.yb.client.ListSnapshotSchedulesResponse;
import org.yb.client.SnapshotInfo;
import org.yb.client.SnapshotScheduleInfo;
import org.yb.client.YBClientApi;
import org.yb.master.CatalogEntityInfo.SysSnapshotEntryPB.State;
import play.libs.Json;

@Singleton
public class SnapshotCleanup {
  public static final Logger LOG = LoggerFactory.getLogger(SnapshotCleanup.class);
  public static final Set<State> RESTORE_STATES =
      Sets.immutableEnumSet(State.RESTORED, State.RESTORING, State.DELETING);

  // Snapshot times use the DB clock; the pass start and task create times use YBA's. Allows YBA to
  // run up to this far ahead; with more skew, a snapshot taken early in the pass can be deleted.
  @VisibleForTesting static final long CLOCK_SKEW_MARGIN_MS = TimeUnit.MINUTES.toMillis(1);

  // Tasks that hold a snapshot while running and are resumed after a YBA restart.
  private static final Set<TaskType> SNAPSHOT_HOLDING_TASK_TYPES =
      Sets.immutableEnumSet(TaskType.CreateBackup, TaskType.RestoreBackup);

  private final YBClientService ybService;
  private final RuntimeConfGetter confGetter;

  @Inject
  public SnapshotCleanup(YBClientService ybService, RuntimeConfGetter confGetter) {
    this.ybService = ybService;
    this.confGetter = confGetter;
  }

  public List<SnapshotInfo> getNonScheduledSnapshotList(Universe universe) {
    List<SnapshotInfo> listWithoutRestoreSnapshots = new ArrayList<>();
    if (!universe.getUniverseDetails().universePaused) {
      try (YBClientApi ybClient = ybService.getUniverseClient(universe)) {
        ListSnapshotSchedulesResponse snapshotScheduleResponse =
            ybClient.listSnapshotSchedules(null);
        List<SnapshotScheduleInfo> snapshotScheduleInfosList = new ArrayList<>();
        if (snapshotScheduleResponse != null
            && CollectionUtils.isNotEmpty(snapshotScheduleResponse.getSnapshotScheduleInfoList())) {
          snapshotScheduleInfosList = snapshotScheduleResponse.getSnapshotScheduleInfoList();
        }
        List<SnapshotInfo> scheduledSnapshotsInfos = new ArrayList<>();
        if (CollectionUtils.isNotEmpty(snapshotScheduleInfosList)) {
          scheduledSnapshotsInfos =
              snapshotScheduleInfosList.stream()
                  .filter(sSI -> CollectionUtils.isNotEmpty(sSI.getSnapshotInfoList()))
                  .flatMap(sSI -> sSI.getSnapshotInfoList().stream())
                  .collect(Collectors.toList());
        }
        List<SnapshotInfo> snapshotInfosList = new ArrayList<>();
        Optional.ofNullable(ybClient.listSnapshots(null, false).getSnapshotInfoList())
            .ifPresent(snapshotInfosList::addAll);
        listWithoutRestoreSnapshots =
            snapshotInfosList.stream()
                .filter(sI -> !RESTORE_STATES.contains(sI.getState()))
                .collect(Collectors.toList());
        return (List<SnapshotInfo>)
            CollectionUtils.removeAll(
                listWithoutRestoreSnapshots,
                scheduledSnapshotsInfos,
                new Equator<SnapshotInfo>() {

                  @Override
                  public boolean equate(SnapshotInfo o1, SnapshotInfo o2) {
                    return o1.getSnapshotUUID().equals(o2.getSnapshotUUID());
                  }

                  @Override
                  public int hash(SnapshotInfo o) {
                    return 0;
                  }
                });
      } catch (Exception e) {
        LOG.error(
            "Error fetching Orphan snapshots for Universe: {}: {}",
            universe.getUniverseUUID(),
            e.getMessage());
        // The list may still hold PITR snapshots (e.g. close() threw), so skip the universe.
        return new ArrayList<>();
      }
    }
    return listWithoutRestoreSnapshots;
  }

  private static UUID getTaskUniverseUUID(TaskInfo tInfo) {
    Class<? extends UniverseTaskParams> paramsClass =
        tInfo.getTaskType() == TaskType.RestoreBackup
            ? RestoreBackupParams.class
            : BackupRequestParams.class;
    return Json.fromJson(tInfo.getTaskParams(), paramsClass).getUniverseUUID();
  }

  public void start() {
    Thread snapshotCleanerThread =
        new Thread(
            () -> {
              try {
                LOG.info("Started Orphan snapshot cleanup task");
                deleteOrphanSnapshots();
                LOG.info("Orphan snapshot cleanup task complete");
              } catch (Exception e) {
                LOG.warn("Orphan snapshot cleanup task failed", e);
              }
            });
    snapshotCleanerThread.start();
  }

  public void deleteOrphanSnapshots() {
    deleteOrphanSnapshots(System.currentTimeMillis());
  }

  @VisibleForTesting
  void deleteOrphanSnapshots(long passStartTimeMs) {
    // A snapshot created after the pass started can't be left over from a task the restart killed.
    long passCutoffMs = passStartTimeMs - CLOCK_SKEW_MARGIN_MS;
    LOG.info(
        "Orphan snapshot cleanup considers only snapshots created at or before {}",
        new Date(passCutoffMs));

    // A running backup or restore (e.g. resumed after the restart) creates its snapshot after its
    // task, so per universe keep everything newer than the oldest such task.
    Map<UUID, Long> runningTaskCreateTimeMs = new HashMap<>();
    for (TaskInfo tInfo : TaskInfo.getIncompleteTasks(SNAPSHOT_HOLDING_TASK_TYPES)) {
      runningTaskCreateTimeMs.merge(
          getTaskUniverseUUID(tInfo), tInfo.getCreateTime().getTime(), Math::min);
    }

    Customer.getAll()
        .forEach(
            c -> {
              c.getUniverseUUIDs()
                  .forEach(
                      (u) -> {
                        Optional<Universe> uOpt = Universe.maybeGet(u);
                        if (!(uOpt.isPresent()
                            && confGetter.getConfForScope(
                                uOpt.get(), UniverseConfKeys.deleteOrphanSnapshotOnStartup))) {
                          return;
                        }
                        Universe universe = uOpt.get();
                        List<SnapshotInfo> snapshotInfoList = getNonScheduledSnapshotList(universe);
                        if (CollectionUtils.isEmpty(snapshotInfoList)) {
                          return;
                        }
                        long cutoffMs =
                            Math.min(
                                passCutoffMs,
                                runningTaskCreateTimeMs.getOrDefault(
                                        universe.getUniverseUUID(), Long.MAX_VALUE)
                                    - CLOCK_SKEW_MARGIN_MS);
                        List<SnapshotInfo> toDelete =
                            snapshotInfoList.stream()
                                .filter(sI -> sI.getSnapshotTime() <= cutoffMs)
                                .collect(Collectors.toList());
                        int skipped = snapshotInfoList.size() - toDelete.size();
                        if (skipped > 0) {
                          LOG.info(
                              "Skipping {} snapshot(s) created after {} on universe {}",
                              skipped,
                              new Date(cutoffMs),
                              universe.getUniverseUUID());
                        }
                        if (toDelete.isEmpty()) {
                          return;
                        }
                        try (YBClientApi ybClient = ybService.getUniverseClient(universe)) {
                          toDelete.forEach(
                              sI -> {
                                try {
                                  ybClient.deleteSnapshot(sI.getSnapshotUUID());
                                  LOG.info(
                                      "Deleted orphan snapshot {} (created {}) on universe {}",
                                      sI.getSnapshotUUID(),
                                      new Date(sI.getSnapshotTime()),
                                      universe.getUniverseUUID());
                                } catch (Exception e) {
                                  LOG.error(
                                      "Unable to delete snapshot: {}: {}",
                                      sI.getSnapshotUUID(),
                                      e.getMessage());
                                }
                              });
                        } catch (Exception e) {
                          LOG.error(
                              "Got error while deleting snapshots on universe {}: {}",
                              universe.getUniverseUUID(),
                              e.getMessage());
                        }
                      });
            });
  }
}
