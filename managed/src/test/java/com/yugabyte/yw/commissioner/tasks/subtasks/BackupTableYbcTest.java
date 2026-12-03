// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks.subtasks;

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
import com.yugabyte.yw.common.backuprestore.ybc.YbcBackupNodeRetriever;
import com.yugabyte.yw.common.backuprestore.ybc.YbcBackupUtil;
import com.yugabyte.yw.forms.BackupTableParams;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.TaskType;
import java.util.UUID;
import java.util.concurrent.CancellationException;
import org.junit.After;
import org.junit.Before;
import org.junit.Test;
import org.yb.client.YbcClient;
import org.yb.ybc.BackupServiceTaskProgressResponse;
import org.yb.ybc.BackupServiceTaskStage;
import org.yb.ybc.ControllerStatus;

public class BackupTableYbcTest extends FakeDBApplication {

  private static final String NODE_IP = "127.0.0.1";
  private static final String YBC_TASK_ID = "ybc-task-id";

  private final TaskExecutor mockTaskExecutor = mock(TaskExecutor.class);
  private final YbcClient mockYbcClient = mock(YbcClient.class);
  private Universe universe;
  private BackupTableYbc task;

  @Before
  public void setUp() {
    Customer customer = ModelFactory.testCustomer();
    universe = ModelFactory.createUniverse(customer.getId());
    when(mockYbcManager.getYbcClient(any(Universe.class), eq(NODE_IP))).thenReturn(mockYbcClient);

    BackupTableParams tableParams = new BackupTableParams();
    tableParams.setUniverseUUID(universe.getUniverseUUID());
    tableParams.customerUuid = customer.getUuid();
    tableParams.backupUuid = UUID.randomUUID();
    tableParams.backupParamsIdentifier = UUID.randomUUID();
    BackupTableYbc.Params params =
        new BackupTableYbc.Params(tableParams, mock(YbcBackupNodeRetriever.class), universe);
    // As on a resumed backup: the YB-Controller task exists, so run() goes straight to polling.
    params.nodeIp = NODE_IP;
    params.taskID = YBC_TASK_ID;

    // The parent task's state comes from mockTaskExecutor, so a test can mark it as shutting down.
    BaseTaskDependencies baseTaskDependencies =
        spy(app.injector().instanceOf(BaseTaskDependencies.class));
    doReturn(mockTaskExecutor).when(baseTaskDependencies).getTaskExecutor();
    task =
        new BackupTableYbc(
            baseTaskDependencies,
            mockYbcClientService,
            mock(YbcBackupUtil.class),
            mockYbcManager,
            mockTaskExecutor);
    task.initialize(params);
  }

  @After
  public void clearInterrupt() {
    // The mocked stopYbcTask doesn't clear the interrupt a test sets on the JUnit thread.
    Thread.interrupted();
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
  }

  @Test
  public void testFailureIsNotAnAbort() {
    progressRpcReturns(ControllerStatus.YSQL_DUMP_COMMAND_FAILED);

    RuntimeException e = assertThrows(RuntimeException.class, task::run);

    assertFalse(e instanceof CancellationException);
    verify(mockYbcManager).stopYbcTask(universe.getUniverseUUID(), NODE_IP, YBC_TASK_ID, true);
  }

  @Test
  public void testTaskAbortedOnYbcIsOnlyDeleted() {
    progressRpcReturns(ControllerStatus.ABORT);

    assertThrows(CancellationException.class, task::run);

    verify(mockYbcManager).stopYbcTask(universe.getUniverseUUID(), NODE_IP, YBC_TASK_ID, false);
  }

  @Test
  public void testInterruptedOnShutdownLeavesTaskForResume() {
    when(mockTaskExecutor.isShutdown()).thenReturn(true);
    RunnableTask mockRunnableTask = mock(RunnableTask.class);
    when(mockTaskExecutor.getRunnableTask(any())).thenReturn(mockRunnableTask);
    when(mockRunnableTask.getTaskInfo()).thenReturn(new TaskInfo(TaskType.CreateBackup, null));
    progressRpcInterrupted();

    assertThrows(CancellationException.class, task::run);

    assertTrue("interrupt flag is kept", Thread.interrupted());
    verify(mockYbcManager, never()).stopYbcTask(any(), any(), any(), anyBoolean());
  }
}
