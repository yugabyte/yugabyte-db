// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks.subtasks.xcluster;

import com.fasterxml.jackson.databind.JsonNode;
import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.commissioner.TaskExecutor.TaskCache;
import com.yugabyte.yw.commissioner.tasks.XClusterConfigTaskBase;
import com.yugabyte.yw.common.XClusterUniverseService;
import com.yugabyte.yw.forms.DrConfigSafetimeResp.NamespaceSafetime;
import com.yugabyte.yw.forms.XClusterConfigTaskParams;
import com.yugabyte.yw.models.Universe;
import java.util.Map;
import java.util.Set;
import java.util.stream.Collectors;
import javax.inject.Inject;
import lombok.extern.slf4j.Slf4j;
import org.yb.master.MasterReplicationOuterClass.GetXClusterSafeTimeResponsePB.NamespaceSafeTimePB;

/**
 * Reads the xCluster safetime of each namespace from the target universe and stores it in the task
 * cache for the subtasks that run after it. The safetime advances while the replication is running,
 * so a subtask that needs the final safetime, such as the PITR restore of a failover, must get it
 * from this subtask, run after the replication is paused, not from a value read when the subtasks
 * were created.
 */
@Slf4j
public class FetchXClusterSafetime extends XClusterConfigTaskBase {

  public static final String TASK_CACHE_KEY = "XClusterNamespaceIdSafetimeEpochUsMap";

  @Inject
  protected FetchXClusterSafetime(
      BaseTaskDependencies baseTaskDependencies, XClusterUniverseService xClusterUniverseService) {
    super(baseTaskDependencies, xClusterUniverseService);
  }

  public static class Params extends XClusterConfigTaskParams {
    // The target universe UUID must be stored in universeUUID field.
    // The parent xCluster config must be stored in xClusterConfig field.
    // The IDs of the namespaces on the target universe that must have a safetime.
    public Set<String> namespaceIds;
  }

  @Override
  protected Params taskParams() {
    return (Params) taskParams;
  }

  @Override
  public String getName() {
    return String.format("%s(namespaceIds=%s)", super.getName(), taskParams().namespaceIds);
  }

  @Override
  public void run() {
    log.info("Running {}", getName());

    Universe targetUniverse = Universe.getOrBadRequest(taskParams().getUniverseUUID());
    Map<String, Long> namespaceIdSafetimeEpochUsMap =
        xClusterUniverseService.getNamespaceSafeTimeList(targetUniverse).stream()
            .collect(
                Collectors.toMap(
                    NamespaceSafeTimePB::getNamespaceId,
                    namespaceSafeTime ->
                        NamespaceSafetime.computeSafetimeEpochUsFromSafeTimeHt(
                            namespaceSafeTime.getSafeTimeHt())));
    for (String namespaceId : taskParams().namespaceIds) {
      if (!namespaceIdSafetimeEpochUsMap.containsKey(namespaceId)) {
        throw new RuntimeException(
            String.format(
                "No safetime for namespace %s is found on universe %s",
                namespaceId, targetUniverse.getUniverseUUID()));
      }
    }
    getTaskCache().putObject(TASK_CACHE_KEY, namespaceIdSafetimeEpochUsMap);
    log.info(
        "Fetched the safetime for each namespace from the target universe: {}",
        namespaceIdSafetimeEpochUsMap);

    log.info("Completed {}", getName());
  }

  /**
   * Returns the safetime, in microseconds since the epoch, that a FetchXClusterSafetime subtask of
   * the same task stored for the namespace.
   */
  public static long getSafetimeEpochUs(TaskCache taskCache, String namespaceId) {
    JsonNode namespaceIdSafetimeEpochUsMap = taskCache.get(TASK_CACHE_KEY);
    if (namespaceIdSafetimeEpochUsMap == null
        || !namespaceIdSafetimeEpochUsMap.hasNonNull(namespaceId)) {
      throw new IllegalStateException(
          String.format(
              "No safetime for namespace %s is fetched; a FetchXClusterSafetime subtask must run"
                  + " before this subtask",
              namespaceId));
    }
    return namespaceIdSafetimeEpochUsMap.get(namespaceId).asLong();
  }
}
