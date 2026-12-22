// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks;

import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.commissioner.TaskExecutor.SubTaskGroup;
import com.yugabyte.yw.commissioner.UserTaskDetails.SubTaskGroupType;
import com.yugabyte.yw.commissioner.tasks.subtasks.PushPaExportConfig;
import com.yugabyte.yw.commissioner.tasks.subtasks.RegisterUniverseWithAeon;
import com.yugabyte.yw.commissioner.tasks.subtasks.RegisterUniverseWithPaCollector;
import com.yugabyte.yw.common.aeon.AeonMetricsExport;
import com.yugabyte.yw.common.pa.PaRegistrationMode;
import com.yugabyte.yw.forms.UniverseTaskParams;
import com.yugabyte.yw.models.AeonIntegration;
import com.yugabyte.yw.models.Customer;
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

      // YBM hears of the universe before its collector is told to send YBM anything, and what YBM
      // refuses fails the task here.
      if (taskParams().mode != null
          && taskParams().mode.requiresExportConfig()
          && taskParams().aeonIntegrationUuid != null) {
        SubTaskGroup aeonGroup =
            createSubTaskGroup("RegisterUniverseWithAeon", SubTaskGroupType.ConfigureUniverse);
        RegisterUniverseWithAeon.Params aeonParams = new RegisterUniverseWithAeon.Params();
        aeonParams.setUniverseUUID(taskParams().getUniverseUUID());
        aeonParams.aeonIntegrationUuid = taskParams().aeonIntegrationUuid;
        RegisterUniverseWithAeon aeonTask = createTask(RegisterUniverseWithAeon.class);
        aeonTask.initialize(aeonParams);
        aeonTask.setUserTaskUUID(getUserTaskUUID());
        aeonGroup.addSubTask(aeonTask);
        getRunnableTask().addSubTaskGroup(aeonGroup);
      }

      // The destination has to exist on the collector before a universe can name it, so this runs
      // as its own group ahead of the registration rather than inside it.
      if (taskParams().mode != null && taskParams().mode.requiresExportConfig()) {
        SubTaskGroup pushGroup =
            createSubTaskGroup("PushPaExportConfig", SubTaskGroupType.ConfigureUniverse);
        PushPaExportConfig.Params pushParams = new PushPaExportConfig.Params();
        pushParams.setUniverseUUID(taskParams().getUniverseUUID());
        pushParams.paCollectorUuid = taskParams().paCollectorUuid;
        pushParams.paEndpointUuid = taskParams().paEndpointUuid;
        pushParams.aeonIntegrationUuid = taskParams().aeonIntegrationUuid;
        PushPaExportConfig pushTask = createTask(PushPaExportConfig.class);
        pushTask.initialize(pushParams);
        pushTask.setUserTaskUUID(getUserTaskUUID());
        pushGroup.addSubTask(pushTask);
        getRunnableTask().addSubTaskGroup(pushGroup);
      }

      SubTaskGroup subTaskGroup =
          createSubTaskGroup("RegisterUniverseWithPaCollector", SubTaskGroupType.ConfigureUniverse);
      RegisterUniverseWithPaCollector.Params subtaskParams =
          new RegisterUniverseWithPaCollector.Params();
      subtaskParams.setUniverseUUID(taskParams().getUniverseUUID());
      subtaskParams.paCollectorUuid = taskParams().paCollectorUuid;
      subtaskParams.mode = taskParams().mode;
      subtaskParams.paEndpointUuid = taskParams().paEndpointUuid;
      subtaskParams.aeonIntegrationUuid = taskParams().aeonIntegrationUuid;
      RegisterUniverseWithPaCollector task = createTask(RegisterUniverseWithPaCollector.class);
      task.initialize(subtaskParams);
      task.setUserTaskUUID(getUserTaskUUID());
      subTaskGroup.addSubTask(task);
      getRunnableTask().addSubTaskGroup(subTaskGroup);

      // The nodes' collectors follow the registration: they gain the Aeon pipeline, lose it, or
      // move it to another integration.
      Universe universe = getUniverse();
      AeonIntegration sendingTo =
          taskParams().mode != null
                  && taskParams().mode.requiresExportConfig()
                  && taskParams().aeonIntegrationUuid != null
                  && aeonMetricsExport.allowed(universe)
              ? AeonIntegration.get(
                      Customer.get(universe.getCustomerId()).getUuid(),
                      taskParams().aeonIntegrationUuid)
                  .filter(i -> i.currentKey().isPresent())
                  .orElse(null)
              : null;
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
