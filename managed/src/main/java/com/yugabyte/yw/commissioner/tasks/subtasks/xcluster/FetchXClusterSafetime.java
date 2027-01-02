// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks.subtasks.xcluster;

import com.fasterxml.jackson.databind.JsonNode;
import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.commissioner.TaskExecutor.TaskCache;
import com.yugabyte.yw.commissioner.tasks.XClusterConfigTaskBase;
import com.yugabyte.yw.common.XClusterUniverseService;
import com.yugabyte.yw.common.XClusterUtil;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.forms.DrConfigSafetimeResp.NamespaceSafetime;
import com.yugabyte.yw.forms.XClusterConfigTaskParams;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.XClusterConfig;
import java.time.Duration;
import java.util.Map;
import java.util.Set;
import java.util.TreeSet;
import java.util.concurrent.atomic.AtomicReference;
import java.util.function.Function;
import java.util.stream.Collectors;
import javax.inject.Inject;
import lombok.extern.slf4j.Slf4j;
import org.yb.CommonTypes.ReplicationErrorPb;
import org.yb.cdc.CdcConsumer.ProducerEntryPB;
import org.yb.client.GetReplicationStatusResponse;
import org.yb.client.YBClientApi;
import org.yb.master.MasterReplicationOuterClass.GetXClusterSafeTimeResponsePB.NamespaceSafeTimePB;
import org.yb.master.MasterReplicationOuterClass.ReplicationStatusPB;

/**
 * Reads the xCluster safetime of each namespace from the target universe and stores it in the task
 * cache for the subtasks that run after it. The safetime advances while the replication is running,
 * so a subtask that needs the final safetime, such as the PITR restore of a failover, must get it
 * from this subtask, run after the replication is paused, not from a value read when the subtasks
 * were created. The subtask waits for the pollers of the paused replication to stop before it reads
 * the safetime.
 */
@Slf4j
public class FetchXClusterSafetime extends XClusterConfigTaskBase {

  public static final String TASK_CACHE_KEY = "XClusterNamespaceIdSafetimeEpochUsMap";

  private static final long REPLICATION_PAUSED_POLL_DELAY_MS = 1000;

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
    waitForPollersToStop(getXClusterConfigFromTaskParams(), targetUniverse);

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
   * Waits until every stream of the paused replication group reports that its pollers have stopped.
   *
   * <p>A successful pause RPC does not guarantee this. The master waits for the pollers only in the
   * RPC that marks the group as paused. If that RPC times out, the group stays marked, and the next
   * pause RPC returns at once while a poller can still be applying changes, for example a DDL in
   * automatic mode. The safetime is final only after the pollers stop.
   *
   * <p>GetReplicationStatus reports per table, and leaves out the tablets whose poller is healthy.
   * A table with several tablets thus shows as paused as soon as one of its pollers has stopped and
   * none reports an error. The check is exact for a table with one tablet, such as the DDL queue of
   * automatic mode.
   *
   * <p>If the pollers do not stop before the timeout, the subtask fails only on a YBDB version
   * where every poller of a paused group reports that it stopped. On an older version, a tablet
   * whose leader moved to a tserver that has no connection to an unreachable source universe never
   * gets a poller and never reports, so the wait cannot tell it from a poller that is still
   * running; there the subtask logs a warning and reads the safetime.
   */
  private void waitForPollersToStop(XClusterConfig xClusterConfig, Universe targetUniverse) {
    Duration timeout =
        confGetter.getConfForScope(
            targetUniverse, UniverseConfKeys.xclusterReplicationPausedWaitTimeout);
    if (timeout.isZero()) {
      log.warn(
          "Not waiting for the pollers of {} to stop because {} is zero; the safetime may not be"
              + " final",
          xClusterConfig,
          UniverseConfKeys.xclusterReplicationPausedWaitTimeout.getKey());
      return;
    }
    if (!XClusterUtil.supportsReplicationPausedStatus(targetUniverse)) {
      log.warn(
          "Not waiting for the pollers of {} to stop because the YBDB version of universe {} does"
              + " not report it",
          xClusterConfig,
          targetUniverse.getUniverseUUID());
      return;
    }

    AtomicReference<Set<String>> streamIdsNotPaused = new AtomicReference<>(Set.of());
    try (YBClientApi client = ybService.getUniverseClient(targetUniverse)) {
      boolean paused =
          doWithConstTimeout(
              REPLICATION_PAUSED_POLL_DELAY_MS,
              timeout.toMillis(),
              () -> {
                streamIdsNotPaused.set(getStreamIdsNotPaused(client, xClusterConfig));
                if (!streamIdsNotPaused.get().isEmpty()) {
                  log.info(
                      "Waiting for the pollers of streams {} of {} to stop",
                      streamIdsNotPaused.get(),
                      xClusterConfig);
                }
                return streamIdsNotPaused.get().isEmpty();
              });
      if (!paused) {
        if (!XClusterUtil.supportsPausingWithUnreachableSource(targetUniverse)) {
          // Failing here would block every retry of a failover from a source that is down.
          log.warn(
              "The pollers of streams {} of {} did not stop in {} after the replication was"
                  + " paused. Continuing because on the YBDB version of universe {} a stream may"
                  + " never report that it stopped while the source universe is unreachable; the"
                  + " safetime may not be final",
              streamIdsNotPaused.get(),
              xClusterConfig,
              timeout,
              targetUniverse.getUniverseUUID());
          return;
        }
        throw new RuntimeException(
            String.format(
                "The pollers of streams %s of %s did not stop in %s after the replication was"
                    + " paused, so the xCluster safetime is not final. Retry the task after they"
                    + " stop. To fail over without waiting for them, set %s to zero.",
                streamIdsNotPaused.get(),
                xClusterConfig,
                timeout,
                UniverseConfKeys.xclusterReplicationPausedWaitTimeout.getKey()));
      }
    } catch (RuntimeException e) {
      throw e;
    } catch (Exception e) {
      throw new RuntimeException(e);
    }
    log.info("The pollers of all streams of {} have stopped", xClusterConfig);
  }

  /**
   * Returns the IDs of the streams of the replication group on the target universe that do not
   * report all of their pollers as stopped for a pause.
   */
  private static Set<String> getStreamIdsNotPaused(
      YBClientApi client, XClusterConfig xClusterConfig) {
    String replicationGroupName = xClusterConfig.getReplicationGroupName();
    ProducerEntryPB replicationGroup;
    GetReplicationStatusResponse replicationStatusResp;
    try {
      replicationGroup =
          getClusterConfig(client, xClusterConfig.getTargetUniverseUUID())
              .getConsumerRegistry()
              .getProducerMapMap()
              .get(replicationGroupName);
      replicationStatusResp = client.getReplicationStatus(replicationGroupName);
    } catch (Exception e) {
      throw new RuntimeException(e);
    }
    if (replicationGroup == null) {
      throw new IllegalStateException(
          String.format(
              "Replication group %s does not exist on universe %s",
              replicationGroupName, xClusterConfig.getTargetUniverseUUID()));
    }
    if (!replicationGroup.getDisableStream()) {
      throw new IllegalStateException(
          String.format(
              "Replication group %s is not paused on universe %s, so its xCluster safetime is"
                  + " not final",
              replicationGroupName, xClusterConfig.getTargetUniverseUUID()));
    }
    if (replicationStatusResp.hasError()) {
      throw new RuntimeException(
          String.format(
              "Failed to get the replication status of %s: %s",
              xClusterConfig, replicationStatusResp.errorMessage()));
    }

    Map<String, ReplicationStatusPB> streamIdStatusMap =
        replicationStatusResp.getStatuses().stream()
            .collect(
                Collectors.toMap(
                    status -> status.getStreamId().toStringUtf8(),
                    Function.identity(),
                    (status1, status2) -> status1));
    Set<String> streamIdsNotPaused = new TreeSet<>();
    replicationGroup
        .getStreamMapMap()
        .forEach(
            (streamId, stream) -> {
              // The master tracks no poller for a stream that has no tablet.
              if (stream.getConsumerProducerTabletMapMap().isEmpty()) {
                return;
              }
              ReplicationStatusPB status = streamIdStatusMap.get(streamId);
              if (status == null
                  || status.getErrorsCount() != 1
                  || status.getErrors(0).getError() != ReplicationErrorPb.REPLICATION_PAUSED) {
                streamIdsNotPaused.add(streamId);
              }
            });
    return streamIdsNotPaused;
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
