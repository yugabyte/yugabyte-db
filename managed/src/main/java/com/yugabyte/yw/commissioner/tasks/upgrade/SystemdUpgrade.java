// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks.upgrade;

import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.commissioner.ITask.Abortable;
import com.yugabyte.yw.commissioner.ITask.Retryable;
import com.yugabyte.yw.commissioner.TaskExecutor.SubTaskGroup;
import com.yugabyte.yw.commissioner.UpgradeTaskBase;
import com.yugabyte.yw.commissioner.UserTaskDetails.SubTaskGroupType;
import com.yugabyte.yw.commissioner.tasks.subtasks.RunNodeCommand;
import com.yugabyte.yw.common.ShellResponse;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.backuprestore.ybc.YbcProcessHelper;
import com.yugabyte.yw.forms.SystemdUpgradeParams;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.NodeDetails.NodeState;
import java.util.List;
import java.util.function.BiConsumer;
import javax.inject.Inject;

@Abortable
@Retryable
public class SystemdUpgrade extends UpgradeTaskBase {

  @Inject
  protected SystemdUpgrade(BaseTaskDependencies baseTaskDependencies) {
    super(baseTaskDependencies);
  }

  @Override
  protected SystemdUpgradeParams taskParams() {
    return (SystemdUpgradeParams) taskParams;
  }

  @Override
  public SubTaskGroupType getTaskSubGroupType() {
    return SubTaskGroupType.SystemdUpgrade;
  }

  @Override
  public NodeState getNodeState() {
    return NodeState.SystemdUpgrade;
  }

  @Override
  public void validateParams(boolean isFirstTry) {
    super.validateParams(isFirstTry);
    taskParams().verifyParams(getUniverse(), getNodeState(), isFirstTry);
  }

  @Override
  protected void createPrecheckTasks(Universe universe) {
    super.createPrecheckTasks(universe);
    addBasicPrecheckTasks();
    if (Util.isOnPremManualProvisioning(universe)) {
      createRunEnableLingerTask(universe, universe.getNodes(), null /* shellContext */);
    }
  }

  @Override
  protected MastersAndTservers calculateNodesToBeRestarted() {
    return fetchNodes(taskParams().upgradeOption);
  }

  @Override
  public void run() {
    runUpgrade(
        () -> {
          // Fetch node lists
          MastersAndTservers nodes = getNodesToBeRestarted();

          if (taskParams().isYbcInstalled()) {
            createStopServerTasks(nodes.tserversList, ServerType.CONTROLLER, false)
                .setSubTaskGroupType(getTaskSubGroupType());
            // The stop reaches only the unit's cgroup (node agent) or the PID-file process
            // (yb-server-ctl.sh), so a cron-started YBC or a copy from the cron start race survives
            // it. Stop every yb-controller-server, so none is left to run next to the systemd one.
            createYbcProcessCommandTasks(
                "StopLeftoverYbcProcesses",
                nodes.tserversList,
                YbcProcessHelper.killAllCommand(),
                YbcProcessHelper::checkKillAll);
          }
          // Rolling Upgrade Systemd
          createRollingUpgradeTaskFlow(
              (nodes1, processTypes) -> createSystemdUpgradeTasks(nodes1, getSingle(processTypes)),
              nodes,
              UpgradeContext.builder()
                  .reconfigureMaster(false)
                  .runBeforeStopping(false)
                  .processInactiveMaster(false)
                  .skipStartingProcesses(true)
                  .build(),
              false);

          if (taskParams().isYbcInstalled()) {
            // Nothing above starts YBC: configure only rewrites its unit, and the rolling flow
            // skips
            // starting processes. Start it under systemd, then require exactly one.
            createServerControlTasks(
                    nodes.tserversList,
                    ServerType.CONTROLLER,
                    "start",
                    params -> params.useSystemd = true)
                .setSubTaskGroupType(getTaskSubGroupType());
            createWaitForYbcServerTask(nodes.tserversList)
                .setSubTaskGroupType(getTaskSubGroupType());
            createYbcProcessCommandTasks(
                "CheckSingleYbcProcess",
                nodes.tserversList,
                YbcProcessHelper.waitForSingleCommand(true /* exactlyOne */),
                (node, response) ->
                    YbcProcessHelper.checkSingle(node, response, true /* exactlyOne */));
          }

          // Persist useSystemd changes
          createPersistSystemdUpgradeTask(true).setSubTaskGroupType(getTaskSubGroupType());
        });
  }

  // Not createRunNodeCommandTask, which labels its group as preflight checks: these commands stop
  // processes and check the result of the upgrade.
  private void createYbcProcessCommandTasks(
      String name,
      List<NodeDetails> nodes,
      List<String> command,
      BiConsumer<NodeDetails, ShellResponse> check) {
    Universe universe = getUniverse();
    SubTaskGroup subTaskGroup = createSubTaskGroup(name, getTaskSubGroupType());
    for (NodeDetails node : nodes) {
      if (!YbcProcessHelper.canRunOnNode(universe, node)) {
        continue;
      }
      RunNodeCommand.Params params = new RunNodeCommand.Params();
      params.setUniverseUUID(taskParams().getUniverseUUID());
      params.nodeName = node.getNodeName();
      params.command = command;
      params.responseConsumer = response -> check.accept(node, response);
      params.shellContext = YbcProcessHelper.shellContext();
      RunNodeCommand task = createTask(RunNodeCommand.class);
      task.initialize(params);
      subTaskGroup.addSubTask(task);
    }
    getRunnableTask().addSubTaskGroup(subTaskGroup);
  }

  private void createSystemdUpgradeTasks(List<NodeDetails> nodes, ServerType processType) {
    if (nodes.isEmpty()) {
      return;
    }

    // Needed for read replica details
    taskParams().clusters = getUniverse().getUniverseDetails().clusters;

    // Conditional Provisioning
    createSetupServerTasks(nodes, p -> p.isSystemdUpgrade = true)
        .setSubTaskGroupType(SubTaskGroupType.Provisioning);

    // Conditional Configuring
    createConfigureServerTasks(nodes, params -> params.isSystemdUpgrade = true)
        .setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);

    // Start using SystemD
    createServerControlTasks(nodes, processType, "start", params -> params.useSystemd = true);
  }
}
