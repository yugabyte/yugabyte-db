// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.ArgumentMatchers.isNull;
import static org.mockito.ArgumentMatchers.nullable;
import static org.mockito.Mockito.doThrow;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.times;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;

import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.forms.BackupRequestParams;
import com.yugabyte.yw.forms.BackupTableParams;
import com.yugabyte.yw.forms.RestoreBackupParams;
import com.yugabyte.yw.models.Backup;
import com.yugabyte.yw.models.Backup.BackupCategory;
import com.yugabyte.yw.models.Backup.BackupState;
import com.yugabyte.yw.models.Backup.BackupVersion;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.TaskType;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.UUID;
import java.util.concurrent.TimeUnit;
import java.util.stream.Collectors;
import org.apache.commons.collections4.CollectionUtils;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.mockito.ArgumentCaptor;
import org.mockito.Mock;
import org.mockito.junit.MockitoJUnitRunner;
import org.yb.CommonTypes.YQLDatabase;
import org.yb.client.ListSnapshotSchedulesResponse;
import org.yb.client.ListSnapshotsResponse;
import org.yb.client.SnapshotInfo;
import org.yb.client.SnapshotScheduleInfo;
import org.yb.client.YBClientApi;
import org.yb.master.CatalogEntityInfo.SysSnapshotEntryPB.State;
import play.libs.Json;

@RunWith(MockitoJUnitRunner.class)
public class SnapshotCleanupTest extends FakeDBApplication {
  @Mock RuntimeConfGetter mockConfGetter;

  private SnapshotCleanup mockSnapshotCleanup;
  private Customer testCustomer;
  private Universe testUniverse;
  private YBClientApi mockYBClient = null;

  @Before
  public void setup() {
    mockSnapshotCleanup = new SnapshotCleanup(mockService, mockConfGetter);
    testCustomer = ModelFactory.testCustomer();
    testUniverse = ModelFactory.createUniverse(testCustomer.getId());
    when(mockConfGetter.getConfForScope(
            testUniverse, UniverseConfKeys.deleteOrphanSnapshotOnStartup))
        .thenReturn(true);
    mockYBClient = mock(YBClientApi.class);
    when(mockService.getUniverseClient(nullable(Universe.class))).thenReturn(mockYBClient);
  }

  @Test
  public void testGetNonScheduledSnapshots() throws Exception {
    UUID testScheduledSnapshotInfo_1_UUID = UUID.randomUUID();
    UUID testScheduledSnapshotInfo_2_UUID = UUID.randomUUID();
    SnapshotInfo testScheduledSnapshotInfo_1 =
        new SnapshotInfo(testScheduledSnapshotInfo_1_UUID, 3600, 0, State.COMPLETE);
    SnapshotInfo testScheduledSnapshotInfo_2 =
        new SnapshotInfo(testScheduledSnapshotInfo_2_UUID, 7200, 3600, State.COMPLETE);
    List<SnapshotInfo> testScheduledSnapshotInfoList = new ArrayList<>();
    testScheduledSnapshotInfoList.add(testScheduledSnapshotInfo_1);
    testScheduledSnapshotInfoList.add(testScheduledSnapshotInfo_2);

    UUID testSchedule_UUID = UUID.randomUUID();
    SnapshotScheduleInfo testScheduleInfo =
        new SnapshotScheduleInfo(
            testSchedule_UUID,
            3600,
            3600,
            testScheduledSnapshotInfoList,
            null,
            null,
            YQLDatabase.YQL_DATABASE_PGSQL);
    ListSnapshotSchedulesResponse mockSchedulesResponse = mock(ListSnapshotSchedulesResponse.class);
    when(mockYBClient.listSnapshotSchedules(isNull())).thenReturn(mockSchedulesResponse);
    when(mockSchedulesResponse.getSnapshotScheduleInfoList())
        .thenReturn(Arrays.asList(testScheduleInfo));

    UUID testNonScheduledSnapshotInfo_1_UUID = UUID.randomUUID();
    SnapshotInfo testNonScheduledSnapshotInfo =
        new SnapshotInfo(testNonScheduledSnapshotInfo_1_UUID, 3600, 0, State.COMPLETE);

    List<SnapshotInfo> allSnapshotInfos = new ArrayList<>();
    allSnapshotInfos.addAll(testScheduledSnapshotInfoList);
    allSnapshotInfos.add(testNonScheduledSnapshotInfo);
    ListSnapshotsResponse mockListResponse = mock(ListSnapshotsResponse.class);
    when(mockListResponse.getSnapshotInfoList()).thenReturn(allSnapshotInfos);
    when(mockYBClient.listSnapshots(isNull(), eq(false))).thenReturn(mockListResponse);

    List<SnapshotInfo> filterResponseList =
        mockSnapshotCleanup.getNonScheduledSnapshotList(testUniverse);
    assertTrue(filterResponseList.size() == 1);
    assertEquals(filterResponseList.get(0).getSnapshotUUID(), testNonScheduledSnapshotInfo_1_UUID);
  }

  @Test
  public void testFilterRestoreSnapshots() throws Exception {
    UUID testNonScheduledSnapshotInfo_1_UUID = UUID.randomUUID();
    SnapshotInfo testNonScheduledSnapshotInfo =
        new SnapshotInfo(testNonScheduledSnapshotInfo_1_UUID, 3600, 0, State.COMPLETE);
    UUID testRestoreTypeSnapshot_UUID = UUID.randomUUID();
    SnapshotInfo testRestoreTypeSnapshotInfo =
        new SnapshotInfo(testRestoreTypeSnapshot_UUID, 3600, 0, State.RESTORING);

    List<SnapshotInfo> allSnapshotInfos = new ArrayList<>();
    allSnapshotInfos.add(testNonScheduledSnapshotInfo);
    allSnapshotInfos.add(testRestoreTypeSnapshotInfo);

    ListSnapshotsResponse mockListResponse = mock(ListSnapshotsResponse.class);
    when(mockListResponse.getSnapshotInfoList()).thenReturn(allSnapshotInfos);
    when(mockYBClient.listSnapshots(isNull(), eq(false))).thenReturn(mockListResponse);

    List<SnapshotInfo> filterResponseList =
        mockSnapshotCleanup.getNonScheduledSnapshotList(testUniverse);
    assertTrue(filterResponseList.size() == 1);
    assertEquals(filterResponseList.get(0).getSnapshotUUID(), testNonScheduledSnapshotInfo_1_UUID);
  }

  @Test
  public void testInProgressBackupFilter() throws Exception {
    Backup backup = new Backup();
    backup.setBackupUUID(UUID.randomUUID());
    backup.setCustomerUUID(testCustomer.getUuid());
    backup.setUniverseUUID(testUniverse.getUniverseUUID());
    backup.setState(BackupState.InProgress);
    backup.setStorageConfigUUID(UUID.randomUUID());
    backup.setCategory(BackupCategory.YB_CONTROLLER);
    backup.setVersion(BackupVersion.V2);
    backup.setBaseBackupUUID(backup.getBackupUUID());
    backup.setBackupInfo(new BackupTableParams());
    backup.save();
    TaskInfo taskInfo = new TaskInfo(TaskType.CreateBackup, null);
    BackupRequestParams bParams = new BackupRequestParams();
    bParams.backupUUID = backup.getBackupUUID();
    bParams.setUniverseUUID(testUniverse.getUniverseUUID());
    taskInfo.setTaskParams(Json.toJson(bParams));
    taskInfo.setOwner("unknown");
    taskInfo.save();

    long taskCreateTimeMs = taskInfo.getCreateTime().getTime();
    // Looks older than its task when YBA's clock runs ahead of the DB's.
    SnapshotInfo testInProgressBackupSnapshot =
        new SnapshotInfo(
            UUID.randomUUID(),
            taskCreateTimeMs - SnapshotCleanup.CLOCK_SKEW_MARGIN_MS / 2,
            0,
            State.COMPLETE);
    SnapshotInfo testOrphanSnapshot = new SnapshotInfo(UUID.randomUUID(), 3600, 0, State.COMPLETE);
    List<SnapshotInfo> allSnapshotInfos = new ArrayList<>();
    allSnapshotInfos.add(testInProgressBackupSnapshot);
    allSnapshotInfos.add(testOrphanSnapshot);

    ListSnapshotsResponse mockListResponse = mock(ListSnapshotsResponse.class);
    when(mockListResponse.getSnapshotInfoList()).thenReturn(allSnapshotInfos);
    when(mockYBClient.listSnapshots(isNull(), eq(false))).thenReturn(mockListResponse);
    when(mockYBClient.listSnapshotSchedules(isNull())).thenReturn(null);
    when(mockYBClient.deleteSnapshot(any())).thenReturn(null);
    // The pass starts well after the snapshot, so only the running task can keep it.
    mockSnapshotCleanup.deleteOrphanSnapshots(taskCreateTimeMs + TimeUnit.MINUTES.toMillis(10));
    ArgumentCaptor<UUID> uuidCaptor = ArgumentCaptor.forClass(UUID.class);
    verify(mockYBClient, times(1)).deleteSnapshot(uuidCaptor.capture());
    assertTrue(uuidCaptor.getAllValues().size() == 1);
    assertEquals(uuidCaptor.getAllValues().get(0), testOrphanSnapshot.getSnapshotUUID());
  }

  @Test
  public void testNoBackupInProgress() throws Exception {
    SnapshotInfo testOrphanSnapshot_1 =
        new SnapshotInfo(UUID.randomUUID(), 3600, 0, State.COMPLETE);
    SnapshotInfo testOrphanSnapshot_2 =
        new SnapshotInfo(UUID.randomUUID(), 3600, 0, State.COMPLETE);
    List<SnapshotInfo> allSnapshotInfos = new ArrayList<>();
    allSnapshotInfos.add(testOrphanSnapshot_1);
    allSnapshotInfos.add(testOrphanSnapshot_2);

    ListSnapshotsResponse mockListResponse = mock(ListSnapshotsResponse.class);
    when(mockListResponse.getSnapshotInfoList()).thenReturn(allSnapshotInfos);
    when(mockYBClient.listSnapshots(isNull(), eq(false))).thenReturn(mockListResponse);
    when(mockYBClient.listSnapshotSchedules(isNull())).thenReturn(null);
    when(mockYBClient.deleteSnapshot(any())).thenReturn(null);
    mockSnapshotCleanup.deleteOrphanSnapshots();
    ArgumentCaptor<UUID> uuidCaptor = ArgumentCaptor.forClass(UUID.class);
    verify(mockYBClient, times(2)).deleteSnapshot(uuidCaptor.capture());
    assertTrue(uuidCaptor.getAllValues().size() == 2);
    assertTrue(
        CollectionUtils.isEqualCollection(
            uuidCaptor.getAllValues(),
            allSnapshotInfos.stream()
                .map(sI -> sI.getSnapshotUUID())
                .collect(Collectors.toList())));
  }

  @Test
  public void testRuntimeConfDisableSnapshotCleanup() throws Exception {
    when(mockConfGetter.getConfForScope(
            testUniverse, UniverseConfKeys.deleteOrphanSnapshotOnStartup))
        .thenReturn(false);
    mockSnapshotCleanup.deleteOrphanSnapshots();
    verify(mockYBClient, times(0)).listSnapshotSchedules(isNull());
    verify(mockYBClient, times(0)).listSnapshots(isNull(), eq(false));
  }

  // PLAT-23942: snapshots newer than the pass start minus the skew margin are kept.
  @Test
  public void testSnapshotCreatedAfterPassStartNotDeleted() throws Exception {
    long passStartTimeMs = System.currentTimeMillis();
    SnapshotInfo testOrphanSnapshot = new SnapshotInfo(UUID.randomUUID(), 3600, 0, State.COMPLETE);
    SnapshotInfo testSnapshotCreatedDuringPass =
        new SnapshotInfo(
            UUID.randomUUID(), passStartTimeMs + TimeUnit.MINUTES.toMillis(4), 0, State.COMPLETE);
    SnapshotInfo testSnapshotWithinSkewMargin =
        new SnapshotInfo(
            UUID.randomUUID(),
            passStartTimeMs - SnapshotCleanup.CLOCK_SKEW_MARGIN_MS / 2,
            0,
            State.COMPLETE);
    List<SnapshotInfo> allSnapshotInfos =
        Arrays.asList(
            testOrphanSnapshot, testSnapshotCreatedDuringPass, testSnapshotWithinSkewMargin);

    ListSnapshotsResponse mockListResponse = mock(ListSnapshotsResponse.class);
    when(mockListResponse.getSnapshotInfoList()).thenReturn(allSnapshotInfos);
    when(mockYBClient.listSnapshots(isNull(), eq(false))).thenReturn(mockListResponse);
    when(mockYBClient.listSnapshotSchedules(isNull())).thenReturn(null);
    when(mockYBClient.deleteSnapshot(any())).thenReturn(null);
    mockSnapshotCleanup.deleteOrphanSnapshots(passStartTimeMs);
    ArgumentCaptor<UUID> uuidCaptor = ArgumentCaptor.forClass(UUID.class);
    verify(mockYBClient, times(1)).deleteSnapshot(uuidCaptor.capture());
    assertEquals(testOrphanSnapshot.getSnapshotUUID(), uuidCaptor.getValue());
  }

  // PLAT-23942: a restore still running at the pass (e.g. resumed YBC restore) keeps its snapshot.
  @Test
  public void testInProgressRestoreFilter() throws Exception {
    TaskInfo taskInfo = new TaskInfo(TaskType.RestoreBackup, null);
    RestoreBackupParams rParams = new RestoreBackupParams();
    rParams.category = BackupCategory.YB_CONTROLLER;
    rParams.setUniverseUUID(testUniverse.getUniverseUUID());
    taskInfo.setTaskParams(Json.toJson(rParams));
    taskInfo.setOwner("unknown");
    taskInfo.save();
    long taskCreateTimeMs = taskInfo.getCreateTime().getTime();

    SnapshotInfo testInProgressRestoreSnapshot =
        new SnapshotInfo(UUID.randomUUID(), taskCreateTimeMs + 1, 0, State.COMPLETE);
    SnapshotInfo testOrphanSnapshot = new SnapshotInfo(UUID.randomUUID(), 3600, 0, State.COMPLETE);
    ListSnapshotsResponse mockListResponse = mock(ListSnapshotsResponse.class);
    when(mockListResponse.getSnapshotInfoList())
        .thenReturn(Arrays.asList(testInProgressRestoreSnapshot, testOrphanSnapshot));
    when(mockYBClient.listSnapshots(isNull(), eq(false))).thenReturn(mockListResponse);
    when(mockYBClient.listSnapshotSchedules(isNull())).thenReturn(null);
    when(mockYBClient.deleteSnapshot(any())).thenReturn(null);
    mockSnapshotCleanup.deleteOrphanSnapshots(taskCreateTimeMs + TimeUnit.MINUTES.toMillis(10));
    ArgumentCaptor<UUID> uuidCaptor = ArgumentCaptor.forClass(UUID.class);
    verify(mockYBClient, times(1)).deleteSnapshot(uuidCaptor.capture());
    assertEquals(testOrphanSnapshot.getSnapshotUUID(), uuidCaptor.getValue());
  }

  // PLAT-23942: if the client fails after listing (close() throws), PITR snapshots are kept.
  @Test
  public void testClientErrorSkipsUniverse() throws Exception {
    SnapshotInfo testScheduledSnapshot =
        new SnapshotInfo(UUID.randomUUID(), 3600, 0, State.COMPLETE);
    SnapshotScheduleInfo testScheduleInfo =
        new SnapshotScheduleInfo(
            UUID.randomUUID(),
            3600,
            3600,
            Arrays.asList(testScheduledSnapshot),
            null,
            null,
            YQLDatabase.YQL_DATABASE_PGSQL);
    ListSnapshotSchedulesResponse mockSchedulesResponse = mock(ListSnapshotSchedulesResponse.class);
    when(mockSchedulesResponse.getSnapshotScheduleInfoList())
        .thenReturn(Arrays.asList(testScheduleInfo));
    when(mockYBClient.listSnapshotSchedules(isNull())).thenReturn(mockSchedulesResponse);
    SnapshotInfo testOrphanSnapshot = new SnapshotInfo(UUID.randomUUID(), 3600, 0, State.COMPLETE);
    ListSnapshotsResponse mockListResponse = mock(ListSnapshotsResponse.class);
    when(mockListResponse.getSnapshotInfoList())
        .thenReturn(Arrays.asList(testScheduledSnapshot, testOrphanSnapshot));
    when(mockYBClient.listSnapshots(isNull(), eq(false))).thenReturn(mockListResponse);
    doThrow(new Exception("close timed out")).when(mockYBClient).close();
    mockSnapshotCleanup.deleteOrphanSnapshots();
    verify(mockYBClient, times(0)).deleteSnapshot(any());
  }
}
