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
            // The cron stop only stops the PID-file process. Stop every other yb-controller-server
            // too (a copy from the cron start race, or one that ignored the stop), so none is left
            // to run next to the systemd one.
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
            // Configure starts YBC under systemd. Fail the upgrade if more than one is running.
            createYbcProcessCommandTasks(
                "CheckSingleYbcProcess",
                nodes.tserversList,
                YbcProcessHelper.waitForSingleCommand(false /* exactlyOne */),
                (node, response) ->
                    YbcProcessHelper.checkSingle(node, response, false /* exactlyOne */));
          }

          // Persist useSystemd changes
          createPersistSystemdUpgradeTask(true).setSubTaskGroupType(getTaskSubGroupType());
        });
  }

  // Runs a YbcProcessHelper command on each node in its own subtask group. Not
  // createRunNodeCommandTask: that one puts the group with the prechecks in a prechecks-only run,
  // and these commands stop processes.
  private void createYbcProcessCommandTasks(
      String name,
      List<NodeDetails> nodes,
      List<String> command,
      BiConsumer<NodeDetails, ShellResponse> check) {
    SubTaskGroup subTaskGroup = createSubTaskGroup(name, getTaskSubGroupType());
    for (NodeDetails node : nodes) {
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
