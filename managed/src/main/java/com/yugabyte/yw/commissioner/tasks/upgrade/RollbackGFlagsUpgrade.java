// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks.upgrade;

import static play.mvc.Http.Status.BAD_REQUEST;

import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.commissioner.ITask.Abortable;
import com.yugabyte.yw.commissioner.ITask.CanRollback;
import com.yugabyte.yw.commissioner.ITask.Retryable;
import com.yugabyte.yw.commissioner.tasks.subtasks.SetFlagInMemory;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.XClusterUniverseService;
import com.yugabyte.yw.common.aeon.AeonMetricsExport;
import com.yugabyte.yw.common.audit.AuditService;
import com.yugabyte.yw.common.gflags.GFlagsUtil;
import com.yugabyte.yw.controllers.handlers.GFlagsAuditHandler;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.forms.UpgradeTaskParams.UpgradeOption;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.StateTransitionDetails;
import java.util.Collection;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.UUID;
import java.util.stream.Collectors;
import javax.inject.Inject;
import lombok.extern.slf4j.Slf4j;
import org.yb.client.YBClientApi;

/**
 * Rolls back a failed {@link GFlagsUpgrade} by running it again toward the {@code before} flags
 * captured in {@code state_transition_details}. The computer builds the params with each cluster's
 * flags set back to {@code before}.
 *
 * <p>Nodes are chosen against the failed task's target, not the universe's intent, which the
 * forward task persists cluster by cluster only after every node is upgraded. A process whose
 * server.conf and in-memory flags already hold {@code before} is skipped, so a retry makes
 * progress. A process the failed run left stopped is restarted, since its in-memory flags can't be
 * read.
 */
@Slf4j
@Abortable
@Retryable
@CanRollback(enabled = false)
public class RollbackGFlagsUpgrade extends GFlagsUpgrade {

  @Inject
  protected RollbackGFlagsUpgrade(
      BaseTaskDependencies baseTaskDependencies,
      XClusterUniverseService xClusterUniverseService,
      AuditService auditService,
      GFlagsAuditHandler gFlagsAuditHandler,
      AeonMetricsExport aeonMetricsExport) {
    super(
        baseTaskDependencies,
        xClusterUniverseService,
        auditService,
        gFlagsAuditHandler,
        aeonMetricsExport);
  }

  /** The failed task's checkpoint has the target this rollback diffs against. */
  @Override
  protected boolean shouldCaptureStateTransitionDelta() {
    return false;
  }

  /**
   * The failed GFlagsUpgrade marks its lock rerunnable, and the forward task then requires a rerun
   * to cover every node the failed one changed. That rule is for reruns, not this rollback.
   */
  @Override
  protected boolean checkSafeToRunOnRestriction(
      Universe universe, TaskInfo previousTaskInfo, AllowedTasks allowedTasks) {
    return true;
  }

  /** Skips the forward checks, such as "No changes in gflags", which a rollback fails. */
  @Override
  protected void verifyGFlagsParams(boolean isFirstTry) {
    requireRollbackableCheckpoint(getUniverse());
  }

  /**
   * Not the forward prechecks: the upfront CheckNodesAreSafeToTakeDown and the flag validation
   * expect a healthy universe, and the failed flags are what this rollback has to remove. The
   * cluster consistency check needs a master leader, which a bad flag may have left the masters
   * without, so it is skipped then; this rollback is what restarts them. That helps a NON_ROLLING
   * rollback only: a rolling one still runs the per-node availability checks, which need a leader.
   * The disk space check stays: a process may not start again on a full disk.
   */
  @Override
  protected void createPrecheckTasks(Universe universe) {
    requireRollbackableCheckpoint(universe);
    if (needsUniverseKeyCheck() && checksUniverseKeyOnThisTry(universe)) {
      createCheckUniverseKeyInKmsTask(universe);
    }
    if (isSkipPrechecks()) {
      return;
    }
    if (mastersHaveNoLeader(universe)) {
      log.info("Skipping the cluster consistency check: found no master leader");
    } else {
      verifyClustersConsistency();
    }
    MastersAndTservers nodes = getNodesToBeRestarted();
    if (!nodes.isEmpty()) {
      createCheckNodeDataDirDiskSpaceTasks(nodes.getAllNodes());
      createCheckNodeCommandExecutionTasks(nodes.getAllNodes());
    }
  }

  /**
   * With a cached key, the key pushes need no KMS call, so a KMS outage must not block this
   * rollback of a started upgrade.
   */
  @Override
  protected boolean finishesStartedTask() {
    return true;
  }

  /**
   * server.conf is built from the baseline's intent. If the failed upgrade got as far as persisting
   * its flags, the universe's intent has fields such as enableYCQL synced from them, so take those
   * from {@code before}.
   */
  @Override
  protected Map<UUID, Cluster> getGFlagsBaselineClusters(Universe universe) {
    Map<UUID, Cluster> clusters = getFailedTaskTargetGFlagsClusters(universe);
    restoreSyncedIntentFields(
        requireRollbackableCheckpoint(universe).getBeforeUniverseDetails(), clusters.values());
    return clusters;
  }

  private static void restoreSyncedIntentFields(
      UniverseDefinitionTaskParams before, Collection<Cluster> clusters) {
    for (Cluster cluster : clusters) {
      Cluster beforeCluster = before.getClusterByUuid(cluster.uuid);
      if (beforeCluster != null) {
        GFlagsUtil.copyGFlagSyncedIntentFields(beforeCluster.userIntent, cluster.userIntent);
      }
    }
  }

  /** Always, so nodes the failed run never reached, or an earlier attempt fixed, are skipped. */
  @Override
  protected boolean verifyGFlagsOnNodes() {
    return true;
  }

  /**
   * Sets each flag to its value in server.conf, where YBA adds its own part to some of the user's
   * values, such as the history retention that a backup schedule needs. A flag can't be unset in
   * memory, so each one that the failed upgrade added goes back to the value it has without the
   * user setting it: the one YBA generates, if any, or else its default.
   */
  @Override
  protected void customizeSetFlagInMemory(
      Universe universe,
      NodeDetails node,
      UserIntent userIntent,
      Cluster curCluster,
      Collection<Cluster> curClusters,
      SetFlagInMemory.Params params) {
    Map<String, String> confGFlags =
        getFinalTargetGFlags(universe, node, userIntent, params.serverType);
    params.gflags = new HashMap<>(params.gflags);
    params.gflags.replaceAll(confGFlags::getOrDefault);
    Set<String> added =
        GFlagsUtil.getDroppedGFlags(
            GFlagsUtil.getGFlagsForNode(node, params.serverType, curCluster, curClusters),
            params.gflags);
    if (added.isEmpty()) {
      return;
    }
    Map<String, String> toReset =
        GFlagsUtil.getInMemoryDefaults(
            gFlagsValidation, userIntent.ybSoftwareVersion, params.serverType, added);
    toReset.replaceAll(confGFlags::getOrDefault);
    // The server refuses it while a preview flag that it leaves out is not at its default.
    if (toReset.containsKey(GFlagsUtil.ALLOWED_PREVIEW_FLAGS_CSV)) {
      params.gflags.put(
          GFlagsUtil.ALLOWED_PREVIEW_FLAGS_CSV,
          toReset.remove(GFlagsUtil.ALLOWED_PREVIEW_FLAGS_CSV));
    }
    params.gflagsToReset = toReset;
  }

  /** The failed run may have stopped a node it left mid-update. */
  @Override
  protected boolean isIgnoreStopError(UpgradeContext upgradeContext, NodeDetails nodeDetails) {
    return super.isIgnoreStopError(upgradeContext, nodeDetails)
        || nodeDetails.state == getNodeState();
  }

  /**
   * Persisting the flags syncs intent fields such as enableYSQL from them, but never resets one
   * whose flag the rollback removes, so restore those fields from {@code before}. Restore the flags
   * fields too, for a universe that the failed upgrade moved from the legacy maps to specific
   * gflags.
   */
  @Override
  protected void createPostPersistTasks(Universe universe) {
    UniverseDefinitionTaskParams before =
        requireRollbackableCheckpoint(universe).getBeforeUniverseDetails();
    createUpdateUniverseFieldsTask(
            u -> {
              List<Cluster> clusters = u.getUniverseDetails().clusters;
              restoreSyncedIntentFields(before, clusters);
              for (Cluster cluster : clusters) {
                Cluster beforeCluster = before.getClusterByUuid(cluster.uuid);
                if (beforeCluster != null) {
                  copyGFlags(beforeCluster, cluster);
                }
              }
            })
        .setSubTaskGroupType(getTaskSubGroupType());
    // A process the failed run left stopped is restarted, since its in-memory flags can't be read.
    // A node left mid-update with every process already on "before" needs no restart, but an
    // earlier
    // attempt of this rollback may have failed before it started yb-controller again.
    Set<String> restarted =
        getNodesToBeRestarted().getAllNodes().stream()
            .map(NodeDetails::getNodeName)
            .collect(Collectors.toSet());
    List<NodeDetails> leftMidUpdate =
        universe.getNodes().stream()
            .filter(n -> n.state == getNodeState() && !restarted.contains(n.nodeName))
            .collect(Collectors.toList());
    if (!leftMidUpdate.isEmpty()) {
      if (taskParams().isYbcInstalled()
          && taskParams().upgradeOption != UpgradeOption.NON_RESTART_UPGRADE) {
        createServerControlTasks(leftMidUpdate, ServerType.CONTROLLER, "start")
            .setSubTaskGroupType(getTaskSubGroupType());
        createWaitForYbcServerTask(leftMidUpdate).setSubTaskGroupType(getTaskSubGroupType());
      }
      createSetNodeStateTasks(leftMidUpdate, NodeDetails.NodeState.Live)
          .setSubTaskGroupType(getTaskSubGroupType());
    }
  }

  private static StateTransitionDetails requireRollbackableCheckpoint(Universe universe) {
    StateTransitionDetails details = universe.getStateTransitionDetails();
    if (details == null) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          "Cannot roll back gflags upgrade: state_transition_details is missing (no delta was"
              + " captured on freeze)");
    }
    details.requireRollbackable();
    details.requireRollbackSupported();
    return details;
  }

  /**
   * Also true when no master answers, as the lookup returns null then too. A bad flag may have
   * taken every master down, and this rollback is what brings them back.
   */
  private boolean mastersHaveNoLeader(Universe universe) {
    try (YBClientApi client = ybService.getUniverseClient(universe)) {
      return client.getLeaderMasterHostAndPort() == null;
    } catch (Exception e) {
      log.warn("Failed to look up the master leader of universe {}", universe.getUniverseUUID(), e);
      return false;
    }
  }
}
