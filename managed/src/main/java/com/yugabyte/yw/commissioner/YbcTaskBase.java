// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner;

import com.google.common.base.Throwables;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.backuprestore.ybc.YbcBackupUtil;
import com.yugabyte.yw.common.services.YbcClientService;
import com.yugabyte.yw.forms.UniverseTaskParams;
import java.time.Duration;
import java.util.concurrent.CancellationException;
import javax.inject.Inject;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.lang3.StringUtils;
import org.apache.commons.lang3.exception.ExceptionUtils;
import org.yb.client.YbcClient;
import org.yb.ybc.BackupServiceTaskProgressRequest;
import org.yb.ybc.BackupServiceTaskProgressResponse;
import org.yb.ybc.ControllerStatus;

@Slf4j
public abstract class YbcTaskBase extends AbstractTaskBase {

  public final YbcClientService ybcService;
  public final YbcBackupUtil ybcBackupUtil;

  // Time to wait (in millisec) between each poll to ybc.
  private final int WAIT_EACH_ATTEMPT_MS = 15000;

  private static final String ABORTED_ON_YBC_MESSAGE = "Task aborted on YB-Controller.";

  @Inject
  public YbcTaskBase(
      BaseTaskDependencies baseTaskDependencies,
      YbcClientService ybcService,
      YbcBackupUtil ybcBackupUtil) {
    super(baseTaskDependencies);
    this.ybcService = ybcService;
    this.ybcBackupUtil = ybcBackupUtil;
  }

  @Override
  public UniverseTaskParams taskParams() {
    return (UniverseTaskParams) taskParams;
  }

  /**
   * Whether this subtask stopped because it was aborted rather than because it failed: by a user,
   * by YBA shutting down, or by its parent after a sibling subtask failed. The parent interrupts a
   * subtask still running when its abort time is reached. YbcClient turns the cancelled RPC into a
   * null response, so only the interrupt flag shows that.
   */
  protected static boolean isCancellation(Throwable t) {
    return ExceptionUtils.hasCause(t, CancellationException.class)
        || ExceptionUtils.hasCause(t, InterruptedException.class)
        || Thread.currentThread().isInterrupted();
  }

  /** Whether t reports that YB-Controller aborted the task itself, leaving nothing to abort. */
  protected static boolean isAbortedOnYbc(Throwable t) {
    return StringUtils.contains(t.getMessage(), ABORTED_ON_YBC_MESSAGE);
  }

  /**
   * Rethrows t, as a CancellationException if the subtask was cancelled, so that the parent records
   * it as aborted rather than failed.
   */
  protected static void rethrow(Throwable t, boolean cancelled) {
    if (cancelled) {
      CancellationException ce = new CancellationException(t.getMessage());
      ce.initCause(t);
      throw ce;
    }
    Throwables.throwIfUnchecked(t);
    throw new RuntimeException(t);
  }

  public void pollTaskProgress(YbcClient ybcClient, String taskId, String nodeIp) {

    BackupServiceTaskProgressRequest backupServiceTaskProgressRequest =
        ybcBackupUtil.createYbcBackupTaskProgressRequest(taskId);
    String baseLogMessage = String.format("Task id %s status:", taskId);
    while (true) {
      BackupServiceTaskProgressResponse backupServiceTaskProgressResponse =
          ybcClient.backupServiceTaskProgress(backupServiceTaskProgressRequest);

      if (backupServiceTaskProgressResponse == null) {
        throw new RuntimeException(
            String.format("%s %s", baseLogMessage, "Got error checking progress on YB-Controller"));
      }
      log.info(
          "{} Number of retries {}",
          baseLogMessage,
          backupServiceTaskProgressResponse.getRetryCount());

      switch (backupServiceTaskProgressResponse.getStage()) {
        case UPLOAD:
        case DOWNLOAD:
          logProgressResponse(baseLogMessage, backupServiceTaskProgressResponse);
          break;
        case TASK_COMPLETE:
          handleTaskCompleteStage(
              baseLogMessage, backupServiceTaskProgressResponse.getTaskStatus(), nodeIp);
          return;
        default:
          log.info(
              "{} Current task stage - {}",
              baseLogMessage,
              backupServiceTaskProgressResponse.getStage().name());
      }
      waitFor(Duration.ofMillis(WAIT_EACH_ATTEMPT_MS));
    }
  }

  /** Handle Controller status on task stage TASK_COMPLETE */
  private void handleTaskCompleteStage(
      String baseLogMessage, ControllerStatus taskStatus, String nodeIp) {
    // Base log message for statuses that require checking logs on orchestrator YBC node.
    String nodeLogsErr =
        String.format("Please check YB-Controller logs on node %s for more details", nodeIp);
    switch (taskStatus) {
      case COMPLETE:
      case OK:
        log.info(String.format("%s Task complete.", baseLogMessage));
        return;
      case ABORT:
        log.info(String.format("%s Task aborted on YB-Controller.", baseLogMessage));
        throw new CancellationException(ABORTED_ON_YBC_MESSAGE);
      case NOT_FOUND:
        throw new RuntimeException(
            String.format("%s %s", baseLogMessage, "Task not found on YB-Controller"));
      case CREATE_SNAPSHOT_RPC_TIMEOUT:
      case EXPORT_SNAPSHOT_RPC_TIMEOUT:
      case IMPORT_SNAPSHOT_RPC_TIMEOUT:
      case RESTORE_SNAPSHOT_RPC_TIMEOUT:
      case DELETE_SNAPSHOT_RPC_TIMEOUT:
      case WAIT_FOR_TABLETS_SPLIT_RPC_TIMEOUT:
      case LIST_TABLETS_RPC_TIMEOUT:
      case DISABLE_TABLET_SPLITTING_RPC_TIMEOUT:
        throw new RuntimeException(
            String.format(
                "%s Task failed due to RPC timeout status %s. %s",
                baseLogMessage, taskStatus.name(), nodeLogsErr));
      case CREATE_SNAPSHOT_RPC_FAILED:
      case EXPORT_SNAPSHOT_RPC_FAILED:
      case IMPORT_SNAPSHOT_RPC_FAILED:
      case RESTORE_SNAPSHOT_RPC_FAILED:
      case DELETE_SNAPSHOT_RPC_FAILED:
      case WAIT_FOR_TABLETS_SPLIT_RPC_FAILED:
      case LIST_TABLETS_RPC_FAILED:
        throw new RuntimeException(
            String.format(
                "%s Task failed due to failed RPC status %s. %s",
                baseLogMessage, taskStatus.name(), nodeLogsErr));
      case TOO_MANY_CATALOG_VERSION_CHANGES:
        throw new RuntimeException(
            String.format(
                "%s Task failed trying to get a consistent YSQL Dump with status %s. There were too"
                    + " many DDL changes. %s",
                baseLogMessage, taskStatus.name(), nodeLogsErr));
      case YSQL_DUMP_COMMAND_FAILED:
      case MODIFY_YSQL_DUMP_FAILED:
      case CATALOG_VERSION_COMMAND_FAILED:
        throw new RuntimeException(
            String.format(
                "%s Task failed during YSQL Dump phase with status %s. %s",
                baseLogMessage, taskStatus.name(), nodeLogsErr));
      case FETCH_TABLESPACES_COMMAND_FAILED:
        throw new RuntimeException(
            String.format(
                "%s Task failed when trying to fetch Tablespaces info with status %s. %s",
                baseLogMessage, taskStatus.name(), nodeLogsErr));
      default:
        throw new PlatformServiceException(
            taskStatus.getNumber(),
            String.format(
                "%s Failed with status %s. Please check YB-Controller logs for more details.",
                baseLogMessage, taskStatus.name()));
    }
  }

  /**
   * Logging progress response for UPLOAD/DOWNLOAD stage
   *
   * @param progressResponse
   */
  private void logProgressResponse(
      String baseLogMessage, BackupServiceTaskProgressResponse progressResponse) {
    log.info("{} Current task stage - {}", baseLogMessage, progressResponse.getStage());
    log.info(
        "{} {} ops completed out of {} total",
        baseLogMessage,
        progressResponse.getCompletedOps(),
        progressResponse.getTotalOps());
    log.info("{} {} bytes transferred", baseLogMessage, progressResponse.getBytesTransferred());
  }
}
