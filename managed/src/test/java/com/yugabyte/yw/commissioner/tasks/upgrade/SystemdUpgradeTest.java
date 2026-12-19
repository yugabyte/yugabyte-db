// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks.upgrade;

import static com.yugabyte.yw.models.TaskInfo.State.Failure;
import static com.yugabyte.yw.models.TaskInfo.State.Success;
import static org.hamcrest.CoreMatchers.containsString;
import static org.hamcrest.MatcherAssert.assertThat;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.lenient;

import com.fasterxml.jackson.databind.JsonNode;
import com.yugabyte.yw.common.NodeUniverseContext;
import com.yugabyte.yw.common.ShellResponse;
import com.yugabyte.yw.common.backuprestore.ybc.YbcProcessHelper;
import com.yugabyte.yw.forms.SystemdUpgradeParams;
import com.yugabyte.yw.forms.UpgradeTaskParams.UpgradeOption;
import com.yugabyte.yw.models.CustomerTask;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.TaskType;
import java.util.Collections;
import java.util.List;
import java.util.UUID;
import java.util.function.Predicate;
import java.util.stream.Collectors;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.mockito.InjectMocks;
import org.mockito.junit.MockitoJUnitRunner;

@RunWith(MockitoJUnitRunner.class)
public class SystemdUpgradeTest extends UpgradeTaskTest {

  private static final String YB_HOME = "/home/yugabyte";

  @InjectMocks private SystemdUpgrade systemdUpgrade;

  @Override
  @Before
  public void setUp() {
    super.setUp();
    setCheckNodesAreSafeToTakeDown(mockClient);
    systemdUpgrade.setUserTaskUUID(UUID.randomUUID());
    setUnderReplicatedTabletsMock();
    setFollowerLagMock();
    lenient().when(mockNodeUniverseManager.getYbHomeDir(any(), any())).thenReturn(YB_HOME);
    // A cron-based universe, the one this task migrates.
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> u.getUniverseDetails().getPrimaryCluster().userIntent.useSystemd = false);
  }

  private static List<String> killAll() {
    return YbcProcessHelper.killAllCommand(YB_HOME);
  }

  private void mockYbcCommand(List<String> command, String output) {
    lenient()
        .when(mockNodeUniverseManager.runCommand(any(NodeUniverseContext.class), eq(command)))
        .thenReturn(
            ShellResponse.create(0, ShellResponse.RUN_COMMAND_OUTPUT_PREFIX + "\n" + output));
  }

  private TaskInfo submitTask(boolean ybcInstalled) {
    SystemdUpgradeParams taskParams = new SystemdUpgradeParams();
    taskParams.upgradeOption = UpgradeOption.ROLLING_UPGRADE;
    taskParams.setYbcInstalled(ybcInstalled);
    return submitTask(
        taskParams, TaskType.SystemdUpgrade, commissioner, defaultUniverse.getVersion());
  }

  private static List<Integer> positions(TaskInfo taskInfo, Predicate<TaskInfo> filter) {
    return taskInfo.getSubTasks().stream()
        .filter(filter)
        .map(TaskInfo::getPosition)
        .sorted()
        .collect(Collectors.toList());
  }

  private static Predicate<TaskInfo> runs(List<String> command) {
    return t ->
        t.getTaskType() == TaskType.RunNodeCommand
            && command.get(2).equals(t.getTaskParams().path("command").path(2).asText());
  }

  // The task's own message names only the failed group; the check's message is on the subtasks.
  private static String failedSubTaskErrors(TaskInfo taskInfo) {
    return taskInfo.getSubTasks().stream()
        .filter(t -> t.getTaskState() == Failure)
        .map(TaskInfo::getErrorMessage)
        .collect(Collectors.joining("\n"));
  }

  private boolean useSystemd() {
    return Universe.getOrBadRequest(defaultUniverse.getUniverseUUID())
        .getUniverseDetails()
        .getPrimaryCluster()
        .userIntent
        .useSystemd;
  }

  private static boolean isSystemdYbcStart(TaskInfo t) {
    JsonNode params = t.getTaskParams();
    return t.getTaskType() == TaskType.AnsibleClusterServerCtl
        && "controller".equals(params.path("process").asText())
        && "start".equals(params.path("command").asText())
        && params.path("useSystemd").asBoolean();
  }

  @Test
  public void testStopsLeftoverYbcThenStartsOneUnderSystemd() {
    mockYbcCommand(killAll(), "YBC_STOPPED:12\nYBC_LEFT:");
    mockYbcCommand(YbcProcessHelper.waitForSingleCommand(true), "YBC_PIDS:13");
    TaskInfo taskInfo = submitTask(true);
    assertEquals(Success, taskInfo.getTaskState());

    int tservers = defaultUniverse.getTServers().size();
    List<Integer> killAll = positions(taskInfo, runs(killAll()));
    List<Integer> starts = positions(taskInfo, SystemdUpgradeTest::isSystemdYbcStart);
    List<Integer> checks = positions(taskInfo, runs(YbcProcessHelper.waitForSingleCommand(true)));
    assertEquals(tservers, killAll.size());
    assertEquals(tservers, starts.size());
    assertEquals(tservers, checks.size());
    // After the rolling flow's configures, which re-render yb-server-ctl.sh, so that the old
    // script's cron entry can't start a YBC again after the kill-all.
    List<Integer> configures =
        positions(taskInfo, t -> t.getTaskType() == TaskType.AnsibleConfigureServers);
    assertTrue(Collections.max(configures) < Collections.min(killAll));
    List<Integer> persist =
        positions(taskInfo, t -> t.getTaskType() == TaskType.PersistSystemdUpgrade);
    assertEquals(1, persist.size());
    assertTrue(persist.get(0) < Collections.min(killAll));
    assertTrue(Collections.max(killAll) < Collections.min(starts));
    assertTrue(Collections.max(starts) < Collections.min(checks));
  }

  @Test
  public void testFailsWhenYbcSurvivesKillAll() {
    mockYbcCommand(killAll(), "YBC_STOPPED:12\nYBC_LEFT:12");
    assertFalse(useSystemd());
    TaskInfo taskInfo = submitTask(true);
    assertEquals(Failure, taskInfo.getTaskState());
    assertThat(taskInfo.getErrorMessage(), containsString("StopLeftoverYbcProcesses"));
    assertThat(failedSubTaskErrors(taskInfo), containsString("still running"));
    // The migration itself finished, so it is persisted before the YBC steps.
    assertTrue(useSystemd());
  }

  @Test
  public void testFailsWhenTwoYbcRunAfterStart() {
    mockYbcCommand(killAll(), "YBC_STOPPED:\nYBC_LEFT:");
    mockYbcCommand(YbcProcessHelper.waitForSingleCommand(true), "YBC_PIDS:13 14");
    TaskInfo taskInfo = submitTask(true);
    assertEquals(Failure, taskInfo.getTaskState());
    assertThat(taskInfo.getErrorMessage(), containsString("CheckSingleYbcProcess"));
    assertThat(
        failedSubTaskErrors(taskInfo), containsString("Expected exactly one yb-controller-server"));
  }

  @Test
  public void testRetries() {
    mockYbcCommand(killAll(), "YBC_STOPPED:\nYBC_LEFT:");
    mockYbcCommand(YbcProcessHelper.waitForSingleCommand(true), "YBC_PIDS:13");
    SystemdUpgradeParams taskParams = new SystemdUpgradeParams();
    taskParams.upgradeOption = UpgradeOption.ROLLING_UPGRADE;
    taskParams.setYbcInstalled(true);
    taskParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    taskParams.expectedUniverseVersion = -1;
    taskParams.sleepAfterMasterRestartMillis = 0;
    taskParams.sleepAfterTServerRestartMillis = 0;
    taskParams.creatingUser = defaultUser;
    super.verifyTaskRetries(
        defaultCustomer,
        CustomerTask.TaskType.SystemdUpgrade,
        CustomerTask.TargetType.Universe,
        defaultUniverse.getUniverseUUID(),
        TaskType.SystemdUpgrade,
        taskParams,
        false);
  }

  @Test
  public void testNoYbcStepsWithoutYbc() {
    TaskInfo taskInfo = submitTask(false);
    assertEquals(Success, taskInfo.getTaskState());
    assertTrue(positions(taskInfo, runs(killAll())).isEmpty());
    assertTrue(positions(taskInfo, SystemdUpgradeTest::isSystemdYbcStart).isEmpty());
  }
}
