// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks.upgrade;

import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.commissioner.KubernetesUpgradeTaskBase;
import com.yugabyte.yw.commissioner.UserTaskDetails.SubTaskGroupType;
import com.yugabyte.yw.common.aeon.AeonMetricsExport;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.common.operator.OperatorStatusUpdaterFactory;
import com.yugabyte.yw.common.pa.PaRegistrationMode;
import com.yugabyte.yw.forms.UpgradeTaskParams;
import com.yugabyte.yw.models.Universe;
import java.util.UUID;
import javax.inject.Inject;
import lombok.extern.slf4j.Slf4j;

/**
 * Registers a K8s universe with its Perf Advisor collector when that adds, removes or moves the
 * Aeon pipeline. A pod's collector config changes only with the pod, so the pods are rolled once
 * the universe is registered, with the config rendered from the new registration.
 */
@Slf4j
public class KubernetesRegisterUniverseWithPACollector extends KubernetesUpgradeTaskBase {

  private final AeonMetricsExport aeonMetricsExport;

  @Inject
  protected KubernetesRegisterUniverseWithPACollector(
      BaseTaskDependencies baseTaskDependencies,
      OperatorStatusUpdaterFactory operatorStatusUpdaterFactory,
      AeonMetricsExport aeonMetricsExport) {
    super(baseTaskDependencies, operatorStatusUpdaterFactory);
    this.aeonMetricsExport = aeonMetricsExport;
  }

  public static class Params extends UpgradeTaskParams {
    public UUID customerUuid;
    public UUID paCollectorUuid;
    public PaRegistrationMode mode;
    public UUID paEndpointUuid;
    public UUID aeonIntegrationUuid;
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
    if (!confGetter.getConfForScope(universe, UniverseConfKeys.skipOpentelemetryOperatorCheck)) {
      checkOtelOperatorInstallation(universe);
    }
  }

  @Override
  public void run() {
    runUpgrade(
        () -> {
          Universe universe = getUniverse();
          createPaRegistrationTasks(
              taskParams().getUniverseUUID(),
              taskParams().paCollectorUuid,
              taskParams().mode,
              taskParams().paEndpointUuid,
              taskParams().aeonIntegrationUuid);
          if (aeonMetricsExport
              .integrationAfterRegistration(
                  universe, taskParams().mode, taskParams().aeonIntegrationUuid)
              .isPresent()) {
            createUpdateUniverseFieldsTask(u -> u.getUniverseDetails().otelCollectorEnabled = true);
          }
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
