// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks.upgrade;

import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.commissioner.KubernetesUpgradeTaskBase;
import com.yugabyte.yw.commissioner.UserTaskDetails.SubTaskGroupType;
import com.yugabyte.yw.common.operator.OperatorStatusUpdaterFactory;
import com.yugabyte.yw.forms.UpgradeTaskParams;
import com.yugabyte.yw.models.Universe;
import java.util.UUID;
import javax.inject.Inject;
import lombok.extern.slf4j.Slf4j;

/**
 * Unregisters a K8s universe whose pods run the Aeon pipeline from its Perf Advisor collector, then
 * rolls the pods, whose collectors drop the pipeline with the new config.
 */
@Slf4j
public class KubernetesUnregisterUniverseFromPACollector extends KubernetesUpgradeTaskBase {

  @Inject
  protected KubernetesUnregisterUniverseFromPACollector(
      BaseTaskDependencies baseTaskDependencies,
      OperatorStatusUpdaterFactory operatorStatusUpdaterFactory) {
    super(baseTaskDependencies, operatorStatusUpdaterFactory);
  }

  public static class Params extends UpgradeTaskParams {
    public UUID customerUuid;
    public UUID paCollectorUuid;
  }

  @Override
  protected Params taskParams() {
    return (Params) taskParams;
  }

  @Override
  public SubTaskGroupType getTaskSubGroupType() {
    return SubTaskGroupType.ConfigureUniverse;
  }

  @Override
  protected void createPrecheckTasks(Universe universe) {
    super.createPrecheckTasks(universe);
    addBasicPrecheckTasks();
  }

  @Override
  public void run() {
    runUpgrade(
        () -> {
          Universe universe = getUniverse();
          createPaUnregistrationTasks(taskParams().getUniverseUUID(), true);
          createUpgradeTask(
              universe,
              universe.getUniverseDetails().getPrimaryCluster().userIntent.ybSoftwareVersion,
              /* upgradeMasters */ true,
              /* upgradeTservers */ true,
              universe.isYbcEnabled(),
              universe.getUniverseDetails().getYbcSoftwareVersion());
          createSwamperTargetUpdateTask(false /* removeFile */);
        });
  }
}
