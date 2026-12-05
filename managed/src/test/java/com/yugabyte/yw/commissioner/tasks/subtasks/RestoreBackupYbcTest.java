// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks.subtasks;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyBoolean;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.doReturn;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.spy;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;

import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.commissioner.TaskExecutor;
import com.yugabyte.yw.commissioner.TaskExecutor.RunnableTask;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.backuprestore.ybc.YbcBackupUtil;
import com.yugabyte.yw.forms.RestoreBackupParams;
import com.yugabyte.yw.forms.RestoreBackupParams.BackupStorageInfo;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.Restore;
import com.yugabyte.yw.models.RestoreKeyspace;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.TaskType;
import java.util.Collections;
import java.util.UUID;
import java.util.concurrent.CancellationException;
import org.junit.After;
import org.junit.Before;
import org.junit.Test;
import org.yb.CommonTypes.TableType;
import org.yb.client.YbcClient;
import org.yb.ybc.BackupServiceTaskProgressResponse;
import org.yb.ybc.BackupServiceTaskStage;
import org.yb.ybc.ControllerStatus;
import play.libs.Json;

public class RestoreBackupYbcTest extends FakeDBApplication {

  private static final String NODE_IP = "127.0.0.1";
  private static final String YBC_TASK_ID = "ybc-task-id";
  private static final String KEYSPACE = "foo";
  private static final String STORAGE_LOCATION = "s3://bucket/ybc_backup/ysql/foo";

  private final TaskExecutor mockTaskExecutor = mock(TaskExecutor.class);
  private final YbcClient mockYbcClient = mock(YbcClient.class);
  private Universe universe;
  private RestoreBackupParams restoreParams;
  private RestoreBackupYbc task;

  @Before
  public void setUp() {
    Customer customer = ModelFactory.testCustomer();
    universe = ModelFactory.createUniverse(customer.getId());
    when(mockYbcManager.getYbcClient(any(UUID.class), eq(NODE_IP))).thenReturn(mockYbcClient);

    restoreParams = new RestoreBackupParams();
    restoreParams.setUniverseUUID(universe.getUniverseUUID());
    restoreParams.customerUUID = customer.getUuid();
    restoreParams.prefixUUID = UUID.randomUUID();
    BackupStorageInfo storageInfo = new BackupStorageInfo();
    storageInfo.backupType = TableType.PGSQL_TABLE_TYPE;
    storageInfo.keyspace = KEYSPACE;
    storageInfo.storageLocation = STORAGE_LOCATION;
    restoreParams.backupStorageInfoList = Collections.singletonList(storageInfo);
    // As on a resumed restore: the YB-Controller task exists, so run() goes straight to polling.
    restoreParams.currentYbcTaskId = YBC_TASK_ID;
    restoreParams.nodeIp = NODE_IP;

    TaskInfo restoreTaskInfo = createTaskInfo(TaskType.RestoreBackup, null);
    TaskInfo subTaskInfo = createTaskInfo(TaskType.RestoreBackupYbc, restoreTaskInfo.getUuid());
    Restore.create(restoreTaskInfo.getUuid(), restoreParams);

    // The parent task's state comes from mockTaskExecutor, so a test can mark it as shutting down.
    BaseTaskDependencies baseTaskDependencies =
        spy(app.injector().instanceOf(BaseTaskDependencies.class));
    doReturn(mockTaskExecutor).when(baseTaskDependencies).getTaskExecutor();
    task =
        new RestoreBackupYbc(
            baseTaskDependencies,
            mockYbcClientService,
            mock(YbcBackupUtil.class),
            mockYbcManager,
            mockTaskExecutor);
    task.initialize(new RestoreBackupYbc.Params(restoreParams));
    task.setUserTaskUUID(restoreTaskInfo.getUuid());
    task.setTaskUUID(subTaskInfo.getUuid());
  }

  @After
  public void clearInterrupt() {
    // The mocked stopYbcTask doesn't clear the interrupt a test sets on the JUnit thread.
    Thread.interrupted();
  }

  private TaskInfo createTaskInfo(TaskType taskType, UUID parentUuid) {
    TaskInfo taskInfo = new TaskInfo(taskType, UUID.randomUUID());
    taskInfo.setTaskParams(Json.toJson(restoreParams));
    taskInfo.setOwner("");
    if (parentUuid != null) {
      taskInfo.setParentUuid(parentUuid);
      taskInfo.setPosition(0);
    }
    taskInfo.save();
    return taskInfo;
  }

  private RestoreKeyspace.State keyspaceState() {
    return RestoreKeyspace.fetchRestoreKeyspace(
            restoreParams.prefixUUID, KEYSPACE, STORAGE_LOCATION)
        .get()
        .getState();
  }

  private void progressRpcReturns(ControllerStatus taskStatus) {
    when(mockYbcClient.backupServiceTaskProgress(any()))
        .thenReturn(
            BackupServiceTaskProgressResponse.newBuilder()
                .setStage(BackupServiceTaskStage.TASK_COMPLETE)
                .setTaskStatus(taskStatus)
                .build());
  }

  private void progressRpcInterrupted() {
    // The parent interrupts a subtask still running 30s after an abort. gRPC cancels the RPC the
    // subtask is blocked in and leaves the interrupt flag set, and YbcClient returns null.
    when(mockYbcClient.backupServiceTaskProgress(any()))
        .thenAnswer(
            invocation -> {
              Thread.currentThread().interrupt();
              return null;
            });
  }

  @Test
  public void testInterruptedRpcIsAnAbort() {
    progressRpcInterrupted();

    CancellationException ce = assertThrows(CancellationException.class, task::run);

    assertTrue("interrupt flag is kept", Thread.interrupted());
    assertTrue(ce.getCause().getMessage().contains("Got error checking progress"));
    verify(mockYbcManager).stopYbcTask(universe.getUniverseUUID(), NODE_IP, YBC_TASK_ID, true);
    assertEquals(RestoreKeyspace.State.Aborted, keyspaceState());
  }

  @Test
  public void testFailureOnlyDeletesTask() {
    progressRpcReturns(ControllerStatus.YSQL_DUMP_COMMAND_FAILED);

    RuntimeException e = assertThrows(RuntimeException.class, task::run);

    assertFalse(e instanceof CancellationException);
    verify(mockYbcManager).stopYbcTask(universe.getUniverseUUID(), NODE_IP, YBC_TASK_ID, false);
    assertEquals(RestoreKeyspace.State.Failed, keyspaceState());
  }

  @Test
  public void testInterruptedOnShutdownLeavesTaskForResume() {
    when(mockTaskExecutor.isShutdown()).thenReturn(true);
    RunnableTask mockRunnableTask = mock(RunnableTask.class);
    when(mockTaskExecutor.getRunnableTask(any())).thenReturn(mockRunnableTask);
    when(mockRunnableTask.getTaskInfo()).thenReturn(new TaskInfo(TaskType.RestoreBackup, null));
    progressRpcInterrupted();

    assertThrows(CancellationException.class, task::run);

    assertTrue("interrupt flag is kept", Thread.interrupted());
    verify(mockYbcManager, never()).stopYbcTask(any(), any(), any(), anyBoolean());
    assertEquals(RestoreKeyspace.State.InProgress, keyspaceState());
  }
}
