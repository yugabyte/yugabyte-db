// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks.upgrade;

import static play.mvc.Http.Status.BAD_REQUEST;

import com.yugabyte.yw.cloud.CloudAPI;
import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.commissioner.ITask.Abortable;
import com.yugabyte.yw.commissioner.ITask.CanRollback;
import com.yugabyte.yw.commissioner.ITask.Retryable;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.rollback.ResizeNodeRollbackComputer;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.DeviceInfo;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.StateTransitionDetails;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.Objects;
import java.util.Set;
import java.util.UUID;
import java.util.function.Function;
import java.util.stream.Collectors;
import javax.inject.Inject;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.lang3.StringUtils;

/**
 * Rolls back a failed {@link ResizeNode} by reversing instance type / cgroup / gflags / IOPS /
 * throughput toward the {@code before} intent captured in {@code state_transition_details}. Never
 * decreases {@code volumeSize} - cloud disk grow is not reversible; the computer already picked
 * {@code max(before, current universe intent)} for the cluster-level size, kept the {@code before}
 * per-AZ overrides, and refused the rollback if that would set a node below its current-intent or
 * cloud data-disk size.
 *
 * <p>Reuses {@link ResizeNode#run} which classifies nodes vs the params intent (now {@code
 * before}): nodes still at the failed target instance/cgroup become {@code instanceChangingNodes}
 * toward before; IOPS/throughput-only nodes take the non-restart {@code Disk_Update} path;
 * already-before nodes are skipped so rollback retry can make progress. Classification and the
 * ChangeInstanceType skip also consult the cloud so a modify that aborted before YBA persist is
 * still reverted. A node a failed batch may have left stopped is taken through the batch even when
 * already at before, so its VM and processes are started again. A resize that changed the cgroup is
 * different: nodes record no cgroup, so an already-before node can't be told apart, and every node
 * in the cluster is re-applied (a rolling restart of each node) on every rollback attempt. See
 * {@link #isCgroupChanging}.
 *
 * <p>Freeze must not recapture {@code state_transition_details} - the failed ResizeNode's delta is
 * the source of truth for the before intent. {@link
 * com.yugabyte.yw.commissioner.tasks.subtasks.PersistResizeNode} writes the overlaid intent (old
 * instance + kept volumeSize + restored IOPS/throughput). Successful unlock clears {@code
 * state_transition_details} in {@link
 * com.yugabyte.yw.commissioner.tasks.UniverseTaskBase#unlockUniverseForUpdate(java.util.UUID,
 * String)}.
 */
@Slf4j
@Abortable
@Retryable
@CanRollback(enabled = false)
public class RollbackResizeNode extends ResizeNode {

  private final ResizeNodeRollbackComputer rollbackComputer;
  private Map<String, CloudAPI.NodeDiskSpec> cloudByNode;
  private UniverseDefinitionTaskParams failedResizeTarget;

  @Inject
  protected RollbackResizeNode(
      BaseTaskDependencies baseTaskDependencies, ResizeNodeRollbackComputer rollbackComputer) {
    super(baseTaskDependencies);
    this.rollbackComputer = rollbackComputer;
  }

  /**
   * Preserve the failed {@link ResizeNode} delta. Re-capturing on freeze would diff the already
   * partially-resized universe against the rollback's {@code before} intent and lose the original
   * target snapshot.
   */
  @Override
  protected boolean shouldCaptureStateTransitionDelta() {
    return false;
  }

  /**
   * Skip forward ResizeNode's {@code verifyParams}, which would reject the reverse path with
   * "Nothing changed!" when some nodes already reached the failed target and could flag other
   * forward-only constraints. Generic universe checks still run via {@code super.validateParams}.
   * Rollback-eligibility is also re-checked in {@link #createPrecheckTasks}; feature-flag and
   * initial cooldown gates ran in the computer before submit.
   */
  @Override
  protected void verifyResizeParams(boolean isFirstTry) {
    Universe universe = getUniverse();
    if (ResizeNodeRollbackComputer.rejectKubernetes(universe)) {
      throw new PlatformServiceException(
          BAD_REQUEST, "Rollback of Kubernetes resize node is not supported");
    }
    if (!isRetryOfPlacementLockHolder(universe)) {
      // A rollback that already holds the placement lock has started changing the universe and
      // must be able to finish; refusing it would leave the universe locked with nothing to run.
      ResizeNodeRollbackComputer.rejectCloudWithoutSnapshot(universe, taskParams().clusters);
    }
    requireStateTransitionDetails(universe).requireRollbackable();
  }

  /**
   * Re-runs eligibility and the shared disk-modify cooldown gate after lock/freeze. A retry can
   * still land inside the cloud window, and this is the last chance to fail before the rolling
   * instance-change subtasks fire. Skips {@code super.createPrecheckTasks}: the forward resize's
   * node safety and comprehensive prechecks expect a healthy universe, and its OCI volume check is
   * for the forward type change.
   *
   * <p>Runs the cluster consistency check on every attempt, like the edit and add node rollbacks,
   * so an unknown master or tserver refuses the rollback. The check is not strict, so a server the
   * failed resize left stopped doesn't fail it, but it does fail with no master leader. It is
   * skipped when {@link #mastersMayHaveLeader} is false, and unknown servers are then not refused.
   */
  @Override
  protected void createPrecheckTasks(Universe universe) {
    requireStateTransitionDetails(universe).requireRollbackable();
    cloudByNode = rollbackComputer.describeCloudNodes(universe, taskParams().clusters);
    rollbackComputer.checkCooldownGate(
        taskParams(), universe, taskParams().getFailedTaskCreateTime(), cloudByNode);
    if (mastersMayHaveLeader(universe)) {
      verifyClustersConsistency();
    } else {
      log.info(
          "Skipping the cluster consistency check: the masters this rollback restarts may be"
              + " stopped and leave no master leader");
    }
  }

  /**
   * False when the masters this rollback may have to start again are not outnumbered by the rest,
   * for example the only master on RF1. The consistency check would then fail for lack of a master
   * leader, blocking the rollback that brings the masters back. A master may be stopped if it is
   * still Resizing and this rollback restarts it: a batch of the failed resize, through its
   * instance flow or its gflags restart, or of an earlier attempt of this rollback, stopped it and
   * failed before setting it Live. Disk-only nodes are also Resizing but are not restarted.
   */
  private boolean mastersMayHaveLeader(Universe universe) {
    Set<String> restartedMasters =
        getNodesToBeRestarted().mastersList.stream()
            .map(n -> n.nodeName)
            .collect(Collectors.toSet());
    List<NodeDetails> masters = universe.getMasters();
    long mayBeStopped =
        masters.stream()
            .filter(n -> n.state == NodeDetails.NodeState.Resizing)
            .filter(n -> restartedMasters.contains(n.nodeName))
            .count();
    return (masters.size() - mayBeStopped) * 2 > masters.size();
  }

  @Override
  protected boolean isInstanceChanging(
      NodeDetails node,
      UniverseDefinitionTaskParams.UserIntent newIntent,
      UniverseDefinitionTaskParams.UserIntent currentIntent) {
    if (super.isInstanceChanging(node, newIntent, currentIntent)) {
      return true;
    }
    if (mayBeLeftStopped(node)) {
      return true;
    }
    CloudAPI.NodeDiskSpec cloud = cloudState(node);
    if (cloud == null || StringUtils.isBlank(cloud.getInstanceType())) {
      return false;
    }
    return !cloud.getInstanceType().equals(newIntent.getInstanceTypeForNode(node));
  }

  /**
   * The forward resize applies the cgroup node by node, but saves it to the universe only after
   * every node is done (nodes have no cgroup of their own). After a partial cgroup resize, the
   * universe intent still matches {@code before}, so compare with the failed target instead: if the
   * target changed this node's cgroup, re-apply the {@code before} cgroup. Nodes record no cgroup,
   * so this can't tell which nodes the forward run (or an earlier rollback attempt) reached: every
   * node in the cluster is re-applied, which stops and restarts each node in turn, on every
   * attempt. That is the same rolling restart a forward cgroup-only resize does.
   */
  @Override
  protected boolean isCgroupChanging(
      NodeDetails node,
      UniverseDefinitionTaskParams.UserIntent newIntent,
      UniverseDefinitionTaskParams.UserIntent currentIntent) {
    return super.isCgroupChanging(node, newIntent, currentIntent)
        || failedResizeChangesCgroup(node, newIntent);
  }

  private UniverseDefinitionTaskParams failedResizeTarget() {
    if (failedResizeTarget == null) {
      failedResizeTarget = requireStateTransitionDetails(getUniverse()).getTargetUniverseDetails();
    }
    return failedResizeTarget;
  }

  /** Whether the failed resize targeted a different cgroup for this node than {@code before}. */
  private boolean failedResizeChangesCgroup(
      NodeDetails node, UniverseDefinitionTaskParams.UserIntent before) {
    Cluster target = failedResizeTarget().getClusterByUuid(node.placementUuid);
    return target != null
        && !Objects.equals(before.getCGroupSize(node), target.userIntent.getCGroupSize(node));
  }

  /**
   * Whether a batch of the failed resize, or of an earlier attempt of this rollback, may have
   * stopped this node's processes, and possibly its VM, and failed before setting it Live. Its type
   * may already be the target, so nothing else would bring it back. Only nodes whose instance type
   * or cgroup the failed resize changes go through the rolling stop, or every node if it was
   * forced; disk-only nodes are also set Resizing but keep running.
   */
  private boolean mayBeLeftStopped(NodeDetails node) {
    if (node.state != NodeDetails.NodeState.Resizing) {
      return false;
    }
    if (taskParams().isFailedResizeForced()) {
      return true;
    }
    Cluster before = taskParams().getClusterByUuid(node.placementUuid);
    Cluster target = failedResizeTarget().getClusterByUuid(node.placementUuid);
    if (before == null || target == null) {
      return false;
    }
    return !Objects.equals(
            before.userIntent.getInstanceTypeForNode(node),
            target.userIntent.getInstanceTypeForNode(node))
        || failedResizeChangesCgroup(node, before.userIntent);
  }

  /** ybops then only starts the VM when its type already matches. */
  @Override
  protected boolean mustRunChangeInstanceType(NodeDetails node) {
    return mayBeLeftStopped(node);
  }

  /**
   * A disk-only resize sets every node Resizing before Disk_Update and keeps its processes up. A
   * node whose disk the failed resize never changed matches {@code before} in YBA and the cloud, so
   * no flow picks it up; without this it stays Resizing and blocks edits and upgrades. Nodes the
   * failed resize may have stopped are not passed here: its instance flow's nodes are restarted as
   * instance-changing nodes (see {@link #mayBeLeftStopped}), and its gflags restart's nodes are
   * restarted by this rollback's gflags restart, which sets them Live after starting them.
   */
  @Override
  protected List<NodeDetails> untouchedNodesToSetLive(List<NodeDetails> untouchedNodes) {
    return untouchedNodes.stream()
        .filter(n -> n.state == NodeDetails.NodeState.Resizing)
        .collect(Collectors.toList());
  }

  /**
   * The stop runs before the same-type ChangeInstanceType that starts the VM, and fails if the VM
   * is off. The base only tolerates that on a retry, but the rollback's first attempt can meet it.
   */
  @Override
  protected boolean isIgnoreStopError(UpgradeContext upgradeContext, NodeDetails nodeDetails) {
    return super.isIgnoreStopError(upgradeContext, nodeDetails) || mayBeLeftStopped(nodeDetails);
  }

  @Override
  protected boolean isModifyingDevice(
      NodeDetails node, DeviceInfo currentDeviceInfo, DeviceInfo newDeviceInfo) {
    return super.isModifyingDevice(node, currentDeviceInfo, newDeviceInfo)
        || cloudIopsOrThroughputDiffers(node, newDeviceInfo);
  }

  @Override
  protected String instanceTypeForChangeDecision(NodeDetails node) {
    CloudAPI.NodeDiskSpec cloud = cloudState(node);
    if (cloud != null && StringUtils.isNotBlank(cloud.getInstanceType())) {
      return cloud.getInstanceType();
    }
    return super.instanceTypeForChangeDecision(node);
  }

  @Override
  protected boolean isNodeAlreadyAtInstanceType(NodeDetails node, String targetInstanceType) {
    if (!super.isNodeAlreadyAtInstanceType(node, targetInstanceType)) {
      return false;
    }
    CloudAPI.NodeDiskSpec cloud = cloudState(node);
    if (cloud == null || StringUtils.isBlank(cloud.getInstanceType())) {
      return true;
    }
    return cloud.getInstanceType().equals(targetInstanceType);
  }

  /**
   * Diff against the failed resize's target gflags from {@code state_transition_details}, not the
   * chain's first task. Conf rewrites use the baseline as the "old" side for {@code
   * gflagsToRemove}, so nodes the forward already updated still get added flags stripped.
   */
  @Override
  protected Map<UUID, Cluster> getGFlagsBaselineClusters(Universe universe) {
    UniverseDefinitionTaskParams target =
        requireStateTransitionDetails(universe).getTargetUniverseDetails();
    Map<UUID, Cluster> baseline = new HashMap<>();
    for (Cluster current : universe.getUniverseDetails().clusters) {
      Cluster cluster = new Cluster(current.clusterType, current.userIntent.clone());
      cluster.uuid = current.uuid;
      Cluster targetCluster = target.getClusterByUuid(current.uuid);
      if (targetCluster != null) {
        cluster.userIntent.specificGFlags = targetCluster.userIntent.specificGFlags;
        cluster.userIntent.masterGFlags = targetCluster.userIntent.masterGFlags;
        cluster.userIntent.tserverGFlags = targetCluster.userIntent.tserverGFlags;
      }
      baseline.put(cluster.uuid, cluster);
    }
    return baseline;
  }

  private StateTransitionDetails requireStateTransitionDetails(Universe universe) {
    StateTransitionDetails details = universe.getStateTransitionDetails();
    if (details == null) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          "Cannot roll back resize node: state_transition_details is missing (no delta was"
              + " captured on freeze)");
    }
    return details;
  }

  private boolean cloudIopsOrThroughputDiffers(NodeDetails node, DeviceInfo desired) {
    CloudAPI.NodeDiskSpec cloud = cloudState(node);
    // An ephemeral-storage node has no cloud disks to compare. YBA's own disk settings still go
    // through super.isModifyingDevice, and forward resize refuses disk changes on these nodes, so
    // those settings match before and after.
    if (cloud == null || desired == null || !cloud.hasDataDisks()) {
      return false;
    }
    return !ResizeNodeRollbackComputer.cloudAlreadyAtDesired(cloud, desired);
  }

  private CloudAPI.NodeDiskSpec cloudState(NodeDetails node) {
    if (cloudByNode == null) {
      cloudByNode = rollbackComputer.describeCloudNodes(getUniverse(), taskParams().clusters);
    }
    CloudAPI.NodeDiskSpec cached = cloudByNode.get(node.nodeName);
    if (cached != null) {
      return cached;
    }
    Function<NodeDetails, Provider> providerGetter = Util.getProviderGetter(getUniverse());
    Provider provider = providerGetter.apply(node);
    if (provider == null
        || !ResizeNodeRollbackComputer.supportsCloudSnapshot(provider.getCloudCode())) {
      return null;
    }
    CloudAPI.NodeDiskSpec described =
        rollbackComputer.describeNodeCloudState(getUniverse(), provider, node);
    if (cloudByNode == null) {
      cloudByNode = new HashMap<>();
    }
    cloudByNode.put(node.nodeName, described);
    return described;
  }
}
