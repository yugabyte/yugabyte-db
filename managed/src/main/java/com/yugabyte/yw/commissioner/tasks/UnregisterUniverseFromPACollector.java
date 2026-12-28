// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks;

import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.commissioner.UserTaskDetails.SubTaskGroupType;
import com.yugabyte.yw.common.aeon.AeonMetricsExport;
import com.yugabyte.yw.forms.UniverseTaskParams;
import com.yugabyte.yw.models.Universe;
import java.util.UUID;
import javax.inject.Inject;
import lombok.extern.slf4j.Slf4j;

@Slf4j
public class UnregisterUniverseFromPACollector extends UniverseTaskBase {

  private final AeonMetricsExport aeonMetricsExport;

  @Inject
  protected UnregisterUniverseFromPACollector(
      BaseTaskDependencies baseTaskDependencies, AeonMetricsExport aeonMetricsExport) {
    super(baseTaskDependencies);
    this.aeonMetricsExport = aeonMetricsExport;
  }

  public static class Params extends UniverseTaskParams {
    public UUID customerUuid;
    public UUID paCollectorUuid;
  }

  @Override
  protected Params taskParams() {
    return (Params) taskParams;
  }

  @Override
  public void run() {
    log.info("Started {} task.", getName());
    try {
      lockAndFreezeUniverseForUpdate(-1, null);

      createPaUnregistrationTasks(taskParams().getUniverseUUID(), true);

      // Rendered after the registration is gone, so the nodes' collectors drop the Aeon pipeline. A
      // K8s universe's pods drop it in KubernetesUnregisterUniverseFromPACollector instead.
      Universe universe = getUniverse();
      if (aeonMetricsExport.isOn(universe)) {
        createAeonPipelineTasks(universe, null);
      }

      createMarkUniverseUpdateSuccessTasks()
          .setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);
      getRunnableTask().runSubTasks();
    } catch (Throwable t) {
      log.error("Error executing task {}, error='{}'", getName(), t.getMessage(), t);
      throw t;
    } finally {
      unlockUniverseForUpdate();
    }
    log.info("Finished {} task.", getName());
  }
}
