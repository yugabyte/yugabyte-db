// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks;

import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.commissioner.UserTaskDetails.SubTaskGroupType;
import com.yugabyte.yw.common.aeon.AeonMetricsExport;
import com.yugabyte.yw.common.pa.PaRegistrationMode;
import com.yugabyte.yw.forms.UniverseTaskParams;
import com.yugabyte.yw.models.AeonIntegration;
import com.yugabyte.yw.models.Universe;
import java.util.UUID;
import javax.inject.Inject;
import lombok.extern.slf4j.Slf4j;

@Slf4j
public class RegisterUniverseWithPACollector extends UniverseTaskBase {

  private final AeonMetricsExport aeonMetricsExport;

  @Inject
  protected RegisterUniverseWithPACollector(
      BaseTaskDependencies baseTaskDependencies, AeonMetricsExport aeonMetricsExport) {
    super(baseTaskDependencies);
    this.aeonMetricsExport = aeonMetricsExport;
  }

  public static class Params extends UniverseTaskParams {
    public UUID customerUuid;
    public UUID paCollectorUuid;
    public PaRegistrationMode mode;

    /** The destination, for ONLINE only: a Perf Advisor Endpoint or an Aeon integration. */
    public UUID paEndpointUuid;

    public UUID aeonIntegrationUuid;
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

      createPaRegistrationTasks(
          taskParams().getUniverseUUID(),
          taskParams().paCollectorUuid,
          taskParams().mode,
          taskParams().paEndpointUuid,
          taskParams().aeonIntegrationUuid);

      // The nodes' collectors follow the registration: they gain the Aeon pipeline, lose it, or
      // move it to another integration. A K8s universe's pods follow it in
      // KubernetesRegisterUniverseWithPACollector instead.
      Universe universe = getUniverse();
      AeonIntegration sendingTo =
          aeonMetricsExport
              .integrationAfterRegistration(
                  universe, taskParams().mode, taskParams().aeonIntegrationUuid)
              .orElse(null);
      if (sendingTo != null || aeonMetricsExport.isOn(universe)) {
        createAeonPipelineTasks(universe, sendingTo);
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
