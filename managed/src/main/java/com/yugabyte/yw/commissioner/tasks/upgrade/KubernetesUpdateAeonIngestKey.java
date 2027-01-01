// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks.upgrade;

import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.commissioner.KubernetesUpgradeTaskBase;
import com.yugabyte.yw.commissioner.UpgradeTaskBase.MastersAndTservers;
import com.yugabyte.yw.commissioner.UserTaskDetails.SubTaskGroupType;
import com.yugabyte.yw.common.operator.OperatorStatusUpdaterFactory;
import com.yugabyte.yw.forms.UpgradeTaskParams;
import java.util.Collections;
import javax.inject.Inject;
import lombok.extern.slf4j.Slf4j;

/**
 * Gives a K8s universe's collectors the Aeon integration's current ingest key. The helm upgrade
 * rewrites the collector's Secret and restarts no pod: the collectors read the key from the
 * Secret's file, which kubelet refreshes in place.
 */
@Slf4j
public class KubernetesUpdateAeonIngestKey extends KubernetesUpgradeTaskBase {

  @Inject
  protected KubernetesUpdateAeonIngestKey(
      BaseTaskDependencies baseTaskDependencies,
      OperatorStatusUpdaterFactory operatorStatusUpdaterFactory) {
    super(baseTaskDependencies, operatorStatusUpdaterFactory);
  }

  @Override
  protected UpgradeTaskParams taskParams() {
    return (UpgradeTaskParams) taskParams;
  }

  @Override
  public SubTaskGroupType getTaskSubGroupType() {
    return SubTaskGroupType.ConfigureUniverse;
  }

  // The helm upgrade restarts no pod, so no node is taken down.
  @Override
  protected MastersAndTservers calculateNodesToBeRestarted() {
    return new MastersAndTservers(Collections.emptyList(), Collections.emptyList());
  }

  @Override
  public void run() {
    runUpgrade(() -> createNonRestartUpgradeTask(getUniverse()));
  }
}
