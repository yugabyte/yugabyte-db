// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks.upgrade;

import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.commissioner.ITask.Abortable;
import com.yugabyte.yw.commissioner.ITask.Retryable;
import com.yugabyte.yw.commissioner.UpgradeTaskBase;
import com.yugabyte.yw.commissioner.UserTaskDetails.SubTaskGroupType;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.backuprestore.ybc.YbcProcessHelper;
import com.yugabyte.yw.forms.SystemdUpgradeParams;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.NodeDetails.NodeState;
import java.util.List;
import java.util.stream.Collectors;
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

          // Persist useSystemd changes. Every node runs under systemd by now; the YBC steps below
          // check for stray YBCs, and their failure must not leave the universe marked cron-based.
          createPersistSystemdUpgradeTask(true).setSubTaskGroupType(getTaskSubGroupType());

          if (taskParams().isYbcInstalled()) {
            // The stop above reaches only the unit's cgroup (node agent) or the PID-file process
            // (yb-server-ctl.sh), so a cron-started YBC survives it, and until configure re-renders
            // yb-server-ctl.sh the cron entry can start one again. Stop every yb-controller-server
            // only now.
            Universe universe = getUniverse();
            List<NodeDetails> ybcNodes =
                nodes.tserversList.stream()
                    .filter(n -> YbcProcessHelper.canRunOnNode(universe, n))
                    .collect(Collectors.toList());
            createRunNodeCommandTask(
                "StopLeftoverYbcProcesses",
                getTaskSubGroupType(),
                ybcNodes,
                n -> YbcProcessHelper.killAllCommand(nodeUniverseManager.getYbHomeDir(n, universe)),
                YbcProcessHelper::checkKillAll,
                YbcProcessHelper.shellContext());
            // The rolling flow's configure reinstalls YBC and rewrites its unit but doesn't start
            // it, and the flow runs without YBC (isYbcPresent false), so nothing has started YBC
            // since the stop. Start it under systemd, then require exactly one.
            createServerControlTasks(
                    nodes.tserversList,
                    ServerType.CONTROLLER,
                    "start",
                    params -> params.useSystemd = true)
                .setSubTaskGroupType(getTaskSubGroupType());
            createWaitForYbcServerTask(nodes.tserversList)
                .setSubTaskGroupType(getTaskSubGroupType());
            createRunNodeCommandTask(
                "CheckSingleYbcProcess",
                getTaskSubGroupType(),
                ybcNodes,
                n -> YbcProcessHelper.waitForSingleCommand(true /* exactlyOne */),
                (node, response) ->
                    YbcProcessHelper.checkSingle(node, response, true /* exactlyOne */),
                YbcProcessHelper.shellContext());
          }
        });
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
