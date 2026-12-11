// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.models.helpers;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.fail;
import static org.mockito.Mockito.CALLS_REAL_METHODS;
import static org.mockito.Mockito.mock;

import com.google.common.collect.ImmutableSet;
import com.yugabyte.yw.commissioner.ITask;
import com.yugabyte.yw.commissioner.ITask.SupportsRunOnlyPrechecks;
import com.yugabyte.yw.common.utils.Pair;
import com.yugabyte.yw.models.CustomerTask;
import java.util.Arrays;
import java.util.Set;
import java.util.stream.Collectors;
import org.junit.Test;

public class TaskTypeTest {

  private static final Set<TaskType> SKIP_CUSTOMER_TASK_ID_CHECK_TASKS =
      ImmutableSet.of(TaskType.UpgradeUniverse, TaskType.AddGFlagMetadata);

  @Test
  // A simple test to enforce parent tasks to be defined together first.
  // It also ensures that the customer task IDs are not missed out.
  public void TestTaskOrderAndOperationIds() {
    boolean isInParentTask = true;
    for (TaskType taskType : TaskType.values()) {
      if (taskType.getTaskClass() == null) {
        fail(String.format("Task class must be set for %s", taskType.name()));
      }
      String packageName = taskType.getTaskClass().getPackageName();
      boolean isSubtaskPackage =
          packageName.endsWith(".subtasks") || packageName.contains(".subtasks.");
      if (isSubtaskPackage) {
        isInParentTask = false;
      } else if (!isInParentTask) {
        fail(
            String.format(
                "Task %s defined at wrong position. Parent tasks must be defined together in the"
                    + " beginning",
                taskType.name()));
      } else if (!SKIP_CUSTOMER_TASK_ID_CHECK_TASKS.contains(taskType)) {
        Set<Pair<CustomerTask.TaskType, CustomerTask.TargetType>> taskIds =
            taskType.getCustomerTaskIds();
        if (taskIds.isEmpty()) {
          fail(
              String.format(
                  "Parent task %s must have a customer task ID at least", taskType.name()));
        }
      }
    }
  }

  // A task that starts supporting runOnlyPrechecks must be added here deliberately.
  private static final Set<TaskType> RUN_ONLY_PRECHECKS_TASKS =
      ImmutableSet.of(
          TaskType.AddNodeToUniverse,
          TaskType.CertsRotate,
          TaskType.CertsRotateKubernetesUpgrade,
          TaskType.ConfigureDBApis,
          TaskType.ConfigureDBApisKubernetes,
          TaskType.ConfigureExportTelemetryConfig,
          TaskType.DecommissionNode,
          TaskType.EditKubernetesUniverse,
          TaskType.EditUniverse,
          TaskType.FinalizeKubernetesUpgrade,
          TaskType.FinalizeUpgrade,
          TaskType.GFlagsKubernetesUpgrade,
          TaskType.GFlagsUpgrade,
          TaskType.KubernetesConfigureExportTelemetryConfig,
          TaskType.KubernetesOverridesUpgrade,
          TaskType.KubernetesToggleImmutableYbc,
          TaskType.MigrateUniverse,
          TaskType.ModifyAuditLoggingConfig,
          TaskType.ModifyKubernetesAuditLoggingConfig,
          TaskType.ModifyKubernetesQueryLoggingConfig,
          TaskType.ModifyMetricsExportConfig,
          TaskType.ModifyQueryLoggingConfig,
          TaskType.ProvisionUniverseNodes,
          TaskType.ReadOnlyClusterCreate,
          TaskType.RebootUniverse,
          TaskType.ReplaceNodeInUniverse,
          TaskType.ResizeNode,
          TaskType.RestartUniverse,
          TaskType.RestartUniverseKubernetesUpgrade,
          TaskType.RollbackAddNodeToUniverse,
          TaskType.RollbackEditKubernetesUniverse,
          TaskType.RollbackEditUniverse,
          TaskType.RollbackKubernetesUpgrade,
          TaskType.RollbackResizeNode,
          TaskType.RollbackUpgrade,
          TaskType.SoftwareKubernetesUpgrade,
          TaskType.SoftwareKubernetesUpgradeYB,
          TaskType.SoftwareUpgrade,
          TaskType.SoftwareUpgradeYB,
          TaskType.StartNodeInUniverse,
          TaskType.StopNodeInUniverse,
          TaskType.SystemdUpgrade,
          TaskType.ThirdpartySoftwareUpgrade,
          TaskType.TlsToggle,
          TaskType.TlsToggleKubernetes,
          TaskType.UpdateK8sYbcThrottleFlags,
          TaskType.UpgradeKubernetesUniverse,
          TaskType.UpgradeKubernetesYbcGFlags,
          TaskType.VMImageUpgrade);

  @Test
  public void testRunOnlyPrechecksTasks() {
    Set<TaskType> actual =
        Arrays.stream(TaskType.values())
            .filter(t -> supportsRunOnlyPrechecks(t.getTaskClass()))
            .collect(Collectors.toSet());
    assertEquals(RUN_ONLY_PRECHECKS_TASKS, actual);
  }

  private static boolean supportsRunOnlyPrechecks(Class<? extends ITask> taskClass) {
    return SupportsRunOnlyPrechecks.class.isAssignableFrom(taskClass)
        && ((SupportsRunOnlyPrechecks) mock(taskClass, CALLS_REAL_METHODS))
            .supportsRunOnlyPrechecks();
  }
}
