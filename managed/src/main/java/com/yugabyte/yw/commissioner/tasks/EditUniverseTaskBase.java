// Copyright (c) YugabyteDB, Inc.
package com.yugabyte.yw.commissioner.tasks;

import static play.mvc.Http.Status.BAD_REQUEST;

import com.google.common.annotations.VisibleForTesting;
import com.google.common.collect.ImmutableList;
import com.google.common.collect.Sets;
import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.commissioner.TaskExecutor.SubTaskGroup;
import com.yugabyte.yw.commissioner.UpgradeTaskBase;
import com.yugabyte.yw.commissioner.UserTaskDetails.SubTaskGroupType;
import com.yugabyte.yw.commissioner.tasks.subtasks.AnsibleConfigureServers;
import com.yugabyte.yw.commissioner.tasks.subtasks.ChangeMasterConfig;
import com.yugabyte.yw.commissioner.tasks.subtasks.CheckServiceLiveness;
import com.yugabyte.yw.commissioner.tasks.subtasks.ConfirmEditRollbackMembership;
import com.yugabyte.yw.commissioner.tasks.subtasks.UpdatePlacementInfo.ModifyUniverseConfig;
import com.yugabyte.yw.common.DnsManager;
import com.yugabyte.yw.common.PlacementInfoUtil;
import com.yugabyte.yw.common.PlacementInfoUtil.SelectMastersResult;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.TableSpaceStructures;
import com.yugabyte.yw.common.TableSpaceUtil;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.common.gflags.GFlagsUtil;
import com.yugabyte.yw.common.utils.ManagedLoadBalancerUtil;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.ClusterType;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.forms.UpgradeTaskParams;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.ManagedLoadBalancer;
import com.yugabyte.yw.models.helpers.ManagedLoadBalancerState;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.NodeDetails.MasterState;
import com.yugabyte.yw.models.helpers.NodeDetails.NodeState;
import java.util.ArrayList;
import java.util.Collection;
import java.util.Collections;
import java.util.EnumSet;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Objects;
import java.util.Set;
import java.util.UUID;
import java.util.function.BiConsumer;
import java.util.function.Function;
import java.util.function.Predicate;
import java.util.stream.Collectors;
import java.util.stream.Stream;
import javax.inject.Inject;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.lang3.StringUtils;
import org.yb.CommonNet.PlacementInfoPB;

@Slf4j
public abstract class EditUniverseTaskBase extends UniverseDefinitionTaskBase {

  protected UniverseDefinitionTaskParams prevState;

  // Whether an editCluster call above queued the placement push, which carries every cluster.
  protected boolean placementPushQueued;

  @Inject
  public EditUniverseTaskBase(BaseTaskDependencies baseTaskDependencies) {
    super(baseTaskDependencies);
  }

  // Configure the task params in memory. These changes are committed in freeze callback.
  protected void configureTaskParams(Universe universe, boolean moveMastersFirst) {
    // Set all the node names.
    setNodeNames(universe);
    // Set non on-prem node UUIDs.
    setCloudNodeUuids(universe);
    setCommunicationPortsForNodes(false);
    // Update on-prem node UUIDs in task params but do not commit yet.
    updateOnPremNodeUuidsOnTaskParams(false);
    // Select master nodes, if needed. Changes in masters are not automatically
    // applied.
    SelectMastersResult selection = selectMasters(universe.getMasterLeaderHostText());
    verifyMastersSelection(selection);

    // Applying changes to master flags for added masters only.
    // We are not clearing this flag according to selection.removedMasters in case
    // the master leader is to be changed and until the master leader is switched to
    // the new one.
    selection.addedMasters.forEach(
        n -> {
          n.isMaster = true;
          n.masterState = MasterState.ToStart;
        });
    selection.removedMasters.forEach(
        n -> {
          n.masterState = MasterState.ToStop;
        });
    if (moveMastersFirst
        && selection.removedMasters.size()
            > universe.getUniverseDetails().getPrimaryCluster().userIntent.replicationFactor / 2) {
      // A simple check to ensure that the 'ToBeRemoved' nodes have the majority of the surviving
      // masters in case masters are moved first because new master addresses are updated first to
      // only the surviving nodes (non ToBeRemoved) to avoid update failures. This is generally
      // applicable for only one node removal or replacement.
      log.error("Cannot move masters first when more than half of the masters are being removed");
      throw new PlatformServiceException(
          BAD_REQUEST,
          "Cannot move masters first when more than half of the masters are being removed");
    }
    for (Cluster cluster : taskParams().clusters) {
      createValidateDiskSizeOnNodeRemovalTasks(
          universe, cluster, taskParams().getNodesInCluster(cluster.uuid));
    }
    Set<NodeDetails> existingNodesToStartMaster =
        selection.addedMasters.stream()
            .filter(n -> n.state != NodeState.ToBeAdded)
            .collect(Collectors.toSet());
    if (existingNodesToStartMaster.size() > 0) {
      createCheckProcessStateTask(
          universe,
          existingNodesToStartMaster,
          ServerType.MASTER,
          false /* ensureRunning */,
          null /* throw exception on conflict */);
    }
    createPreflightNodeCheckTasks(universe, taskParams().clusters);

    createCheckCertificateConfigTask(universe, taskParams().clusters);
  }

  protected void freezeUniverseInTxn(Universe universe) {
    // Perform pre-task actions.
    preTaskActions(universe);
    // Confirm the nodes on hold.
    commitReservedNodes();

    // Set the prepared data to universe in-memory.
    updateUniverseNodesAndSettings(universe, taskParams(), false);

    // Task params contain the exact blueprint of what is desired.
    // There is a rare possibility that this succeeds and
    // saving the Universe fails. It is ok because the retry
    // will just fail.
    updateTaskDetailsInDB(taskParams());
  }

  protected void createComprehensivePrecheckTasks(Universe universe) {
    if (!isFirstTry()) {
      log.debug("Comprehensive prechecks are skipped on retry.");
      return;
    }
    if (!confGetter.getConfForScope(universe, UniverseConfKeys.enableComprehensivePrechecks)) {
      log.debug("Comprehensive prechecks are disabled, skipping.");
      return;
    }
    createCheckDuplicateInstances(universe, taskParams().nodeDetailsSet);
    Set<NodeDetails> liveNodes = PlacementInfoUtil.getLiveNodes(taskParams().nodeDetailsSet);
    if (liveNodes.isEmpty()) {
      log.debug("No live nodes found, skipping comprehensive prechecks.");
      return;
    }

    log.info("Running comprehensive prechecks on {} live nodes", liveNodes.size());

    long checkServiceLivenessTimeoutMs =
        confGetter
            .getConfForScope(
                universe, UniverseConfKeys.comprehensivePrecheckCheckServiceLivenessTimeout)
            .toMillis();

    doInPrecheckSubTaskGroup(
        "CheckServiceLiveness",
        subTaskGroup -> {
          for (NodeDetails node : liveNodes) {
            CheckServiceLiveness.Params params = new CheckServiceLiveness.Params();
            params.setUniverseUUID(taskParams().getUniverseUUID());
            params.nodeName = node.nodeName;
            params.timeoutMs = checkServiceLivenessTimeoutMs;
            CheckServiceLiveness task = createTask(CheckServiceLiveness.class);
            task.initialize(params);
            subTaskGroup.addSubTask(task);
          }
        });

    createCheckNodeCommandExecutionTasks(liveNodes);
  }

  /** YBA pushes the universe key to each master the edit starts, so check it first. */
  protected void createCheckUniverseKeyForAddedMasters(Universe universe) {
    if (!getAddedMasters().isEmpty() && checksUniverseKeyOnThisTry(universe)) {
      createCheckUniverseKeyInKmsTask(universe);
    }
  }

  protected Set<NodeDetails> getAddedMasters() {
    return taskParams().nodeDetailsSet.stream()
        .filter(n -> n.masterState == MasterState.ToStart)
        .collect(Collectors.toSet());
  }

  protected Set<NodeDetails> getRemovedMasters() {
    return taskParams().nodeDetailsSet.stream()
        .filter(n -> n.masterState == MasterState.ToStop)
        .collect(Collectors.toSet());
  }

  /**
   * Performs the edit cluster operation by creating the necessary subtasks in the right order.
   *
   * @param universe the universe being edited.
   * @param clusters all the clusters in this universe from the task params.
   * @param cluster the cluster being edited from the task params.
   * @param newMasters the set of new master nodes in the cluster being edited.
   * @param mastersToStop the set of master nodes to stop in the cluster being edited.
   * @param forceDestroyServers whether to force destroy servers that are removed in this edit
   *     operation.
   * @param moveMastersFirst whether to move masters first before tserver data migration.
   */
  protected void editCluster(
      Universe universe,
      List<Cluster> clusters,
      Cluster cluster,
      Set<NodeDetails> newMasters,
      Set<NodeDetails> mastersToStop,
      Function<NodeDetails, Boolean> forceDestroyServers,
      boolean moveMastersFirst) {
    UserIntent userIntent = cluster.userIntent;
    Set<NodeDetails> nodes = taskParams().getNodesInCluster(cluster.uuid);
    log.info(
        "Configure numNodes={}, Replication factor={}",
        userIntent.numNodes,
        userIntent.replicationFactor);

    // Set the current DB master addresses.
    getOrCreateExecutionContext().setMasterNodes(getRemoteMasterNodes(universe));

    Set<NodeDetails> nodesToBeRemoved = PlacementInfoUtil.getNodesToBeRemoved(nodes);

    Set<NodeDetails> nodesToProvision = PlacementInfoUtil.getNodesToProvision(nodes);

    Set<NodeDetails> removeMasters = PlacementInfoUtil.getMastersToBeRemoved(nodes);

    Set<NodeDetails> tserversToBeRemoved = PlacementInfoUtil.getTserversToBeRemoved(nodes);

    Set<NodeDetails> existingNodesToStartMaster =
        newMasters.stream().filter(n -> n.state != NodeState.ToBeAdded).collect(Collectors.toSet());

    removeMasters.addAll(mastersToStop);

    log.info(
        "editCluster: nodesToBeRemoved {}, removeMasters: {}, tserversToBeRemoved: {}, newMasters:"
            + " {}, existingNodesToStartMasters: {}, mastersToStop: {}",
        nodesToBeRemoved,
        removeMasters,
        tserversToBeRemoved,
        newMasters,
        existingNodesToStartMaster,
        mastersToStop);

    boolean isWaitForLeadersOnPreferred =
        confGetter.getConfForScope(universe, UniverseConfKeys.ybEditWaitForLeadersOnPreferred);

    // Set the old nodes' state to to-be-removed.
    if (!nodesToBeRemoved.isEmpty()) {
      if (nodesToBeRemoved.size() == nodes.size()) {
        // Cluster must be deleted via cluster delete task.
        String errMsg = "All nodes cannot be removed for cluster " + cluster.uuid;
        log.error(errMsg);
        throw new IllegalStateException(errMsg);
      }
      createSetNodeStateTasks(nodesToBeRemoved, NodeDetails.NodeState.ToBeRemoved)
          .setSubTaskGroupType(SubTaskGroupType.Provisioning);
    }

    Set<NodeDetails> liveNodes = PlacementInfoUtil.getLiveNodes(nodes);

    // Update any tags on nodes that are not going to be removed and not being added.
    Cluster existingCluster = getUniverse().getCluster(cluster.uuid);
    for (UUID providerUUID : existingCluster.userIntent.getAllProviderUUIDs()) {
      if (!existingCluster.areTagsChanged(cluster, providerUUID)) {
        continue;
      }
      Map<String, String> newTags =
          nullSafeTags(cluster.userIntent.getInstanceTagsForProvider(providerUUID));
      Map<String, String> oldTags =
          nullSafeTags(existingCluster.userIntent.getInstanceTagsForProvider(providerUUID));
      log.info("Tags changed from '{}' to '{}' for provider {}.", oldTags, newTags, providerUUID);
      Set<NodeDetails> providerNodes =
          liveNodes.stream()
              .filter(n -> n.isInPlacement(cluster.uuid))
              .filter(n -> providerUUID.equals(cluster.getProviderUUIDForNode(n)))
              .collect(Collectors.toSet());
      if (!providerNodes.isEmpty()) {
        createUpdateInstanceTagsTasks(
            providerNodes, newTags, Util.getKeysNotPresent(oldTags, newTags));
      }
    }

    boolean ignoreUseCustomImageConfig =
        !taskParams().nodeDetailsSet.stream().allMatch(n -> n.ybPrebuiltAmi);

    if (!nodesToProvision.isEmpty()) {
      // Provision the nodes.
      // State checking is enabled because the subtasks are not idempotent.
      createProvisionNodeTasks(
          universe,
          nodesToProvision,
          false /* ignore node status check */,
          false /* do validation of gflags */,
          setupServerParams -> {
            setupServerParams.ignoreUseCustomImageConfig = ignoreUseCustomImageConfig;
            setupServerParams.rebootNodeAllowed = true;
          },
          installSoftwareParams -> {
            installSoftwareParams.isMasterInShellMode = true;
            installSoftwareParams.ignoreUseCustomImageConfig = ignoreUseCustomImageConfig;
            installSoftwareParams.masterAddrsOverride =
                getOrCreateExecutionContext().getMasterAddrsSupplier();
          },
          gFlagsParams -> {
            gFlagsParams.isMasterInShellMode = true;
            gFlagsParams.resetMasterState = true;
            gFlagsParams.ignoreUseCustomImageConfig = ignoreUseCustomImageConfig;
            gFlagsParams.masterAddrsOverride =
                getOrCreateExecutionContext().getMasterAddrsSupplier();
          });
      // Copy the source root certificate to the provisioned nodes.
      createTransferXClusterCertsCopyTasks(
          nodesToProvision, universe, SubTaskGroupType.Provisioning);
    }

    if (!newMasters.isEmpty()) {
      if (cluster.clusterType == ClusterType.ASYNC) {
        String errMsg = "Read-only cluster " + cluster.uuid + " should not have masters.";
        log.error(errMsg);
        throw new IllegalStateException(errMsg);
      }
      if (!existingNodesToStartMaster.isEmpty()) {
        // This changes the state of Master to Configured.
        // State check is done for these tasks because this is modified after the
        // master is started. It will reset the later change otherwise.
        // RollbackEditUniverse deconfigures these survivors (delete master conf) when rolling
        // back before MarkRollbackUnsafe so customers cannot manually start a leftover master.
        createConfigureMasterTasks(
            universe,
            existingNodesToStartMaster,
            true /* shell mode */,
            false /* ignore node status check */,
            ignoreUseCustomImageConfig);
      }

      // Make sure clock skew is low enough.
      createWaitForClockSyncTasks(universe, newMasters)
          .setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);

      // Update swamper target files to fetch metrics from new masters.
      createSwamperTargetUpdateTask(false /* removeFile */);
    }

    Set<NodeDetails> newTservers = PlacementInfoUtil.getTserversToProvision(nodes);
    if (!newTservers.isEmpty()) {
      Set<NodeDetails> nonLiveNewTservers =
          isFirstTry()
              ? newTservers
              : new HashSet<>(Sets.difference(newTservers, getLiveTserverNodes(universe)));
      if (!nonLiveNewTservers.isEmpty()) {
        // Blacklist all the new stopped tservers before starting so that they do not join.
        // Idempotent as same set of servers are blacklisted.
        createModifyBlackListTask(
                nonLiveNewTservers /* addNodes */,
                null /* removeNodes */,
                false /* isLeaderBlacklist */)
            .setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);
      }

      // Make sure clock skew is low enough.
      createWaitForClockSyncTasks(universe, newTservers)
          .setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);

      // Start tservers on all nodes.
      createStartTserverProcessTasks(newTservers, userIntent.enableYSQL);

      if (universe.isYbcEnabled()) {
        createStartYbcProcessTasks(newTservers);
      }

      // Update swamper target files to fetch metrics from new tservers.
      createSwamperTargetUpdateTask(false /* removeFile */);
    }

    if (moveMastersFirst) {
      // Example tasks are like ReplaceNode, DecommissionNode where there is only one node
      // removal.safe.
      createMarkRollbackUnsafeTaskOnce();
      maybeMoveMasters(
          universe,
          clusters,
          liveNodes,
          newMasters,
          existingNodesToStartMaster,
          newTservers,
          mastersToStop,
          removeMasters);
    }
    if (!newTservers.isEmpty() || !tserversToBeRemoved.isEmpty()) {
      // Unblacklisting ADDs can allow tablet placement; end the rollback-safe window first.
      // Idempotent as same set of servers are either blacklisted or removed.
      createMarkRollbackUnsafeTaskOnce();
      createModifyBlackListTask(
              tserversToBeRemoved /* addNodes */,
              newTservers /* removeNodes */,
              false /* isLeaderBlacklist */)
          .setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);
    }
    // The push carries every cluster's target placement, so it ends the rollback-safe window for
    // all of them. A cluster that changes neither its nodes nor its pushed placement leaves it to
    // one that does, or to the caller after the cluster loop: the unchanged primary of a read
    // replica edit would otherwise push before the read replica creates its VMs. A cluster that
    // changes nodes still pushes here, ahead of its master moves and node destroys.
    boolean changesNodes =
        !nodesToProvision.isEmpty()
            || !nodesToBeRemoved.isEmpty()
            || !newMasters.isEmpty()
            || !removeMasters.isEmpty()
            || !newTservers.isEmpty()
            || !tserversToBeRemoved.isEmpty();
    // On a retry, existingCluster is the saved cluster, which reads the same once this cluster's
    // UpdateUniverseIntent ran. Its push ran before that in the earlier attempt.
    if (moveMastersFirst || changesNodes || !isPushedPlacementSame(existingCluster, cluster)) {
      createMarkRollbackUnsafeTaskOnce();
      createPlacementInfoTask(null /* additional blacklist */, taskParams().clusters)
          .setSubTaskGroupType(SubTaskGroupType.WaitForDataMigration);
      placementPushQueued = true;
    }

    if (cluster.isGeoPartitioned() && cluster.userIntent.enableYSQL) {
      boolean autoTablespaceUpdate =
          confGetter.getGlobalConf(GlobalConfKeys.automaticTablespaceUpdate);
      Universe oldUniverse = getUniverse();
      Map<UUID, UniverseDefinitionTaskParams.PartitionInfo> oldPartitions =
          oldUniverse.getCluster(cluster.uuid).getPartitions().stream()
              .collect(Collectors.toMap(p -> p.getUuid(), p -> p));
      List<UniverseDefinitionTaskParams.PartitionInfo> toMove = new ArrayList<>();
      List<UniverseDefinitionTaskParams.PartitionInfo> newPartitions = new ArrayList<>();
      for (UniverseDefinitionTaskParams.PartitionInfo partition : cluster.getPartitions()) {
        UniverseDefinitionTaskParams.PartitionInfo old = oldPartitions.get(partition.getUuid());
        if (old == null) {
          newPartitions.add(partition);
        } else if (autoTablespaceUpdate) {
          TableSpaceStructures.TableSpaceInfo tableSpaceInfo =
              TableSpaceUtil.partitionToTablespace(partition);
          TableSpaceStructures.TableSpaceInfo oldTableSpaceInfo =
              TableSpaceUtil.partitionToTablespace(old);
          if (!tableSpaceInfo.equals(oldTableSpaceInfo)) {
            toMove.add(partition);
          }
        }
      }
      if (!newPartitions.isEmpty() || !toMove.isEmpty()) {
        // A tablespace change can come without a placement push from this cluster.
        createMarkRollbackUnsafeTaskOnce();
      }
      if (!newPartitions.isEmpty()) {
        createTablespacesTasks(newPartitions, false);
      }
      if (!toMove.isEmpty()) {
        createMoveTablesTasks(toMove);
      }
    }

    if (!nodesToBeRemoved.isEmpty()) {
      // Wait for %age completion of the tablet move from master.
      createWaitForDataMoveTask().setSubTaskGroupType(SubTaskGroupType.WaitForDataMigration);
    } else {
      if (!tserversToBeRemoved.isEmpty()) {
        String errMsg = "Universe shrink should have been handled using node decommission.";
        log.error(errMsg);
        throw new IllegalStateException(errMsg);
      }
      if (confGetter.getConfForScope(universe, UniverseConfKeys.waitForLbForAddedNodes)
          && !newTservers.isEmpty()) {
        // If only tservers are added, wait for load to balance across all tservers.
        createWaitForLoadBalanceTask().setSubTaskGroupType(SubTaskGroupType.WaitForDataMigration);
      }
    }
    if (!nodesToProvision.isEmpty()) {
      // Update the DNS entry for this universe to add new tservers.
      createDnsManipulationTask(DnsManager.DnsCommandType.Edit, false, universe)
          .setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);
    }

    if (ManagedLoadBalancerUtil.isEnabled(cluster)
        && ManagedLoadBalancerUtil.usesOwnLoadBalancer(cluster)) {
      // A takeover registers the nodes in the user's load balancer and then clears its names, so
      // a rollback would treat it as ours and could delete it.
      createMarkRollbackUnsafeTaskOnce();
    }
    // Add new nodes to load balancer.
    createManageLoadBalancerTasks(
        createLoadBalancerMap(taskParams(), ImmutableList.of(cluster), null, null));

    if (cluster.clusterType == ClusterType.PRIMARY && isWaitForLeadersOnPreferred) {
      createWaitForLeadersOnPreferredOnlyTask();
    }
    if (!moveMastersFirst) {
      // An example task is EditUniverse where multiple nodes are moved including full-move.
      maybeMoveMasters(
          universe,
          clusters,
          liveNodes,
          newMasters,
          existingNodesToStartMaster,
          newTservers,
          mastersToStop,
          removeMasters);
    }
    if (!nodesToProvision.isEmpty()) {
      // Set the new nodes' state to live after the processes are running.
      createSetNodeStateTasks(nodesToProvision, NodeDetails.NodeState.Live)
          .setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);
    }
    if (!tserversToBeRemoved.isEmpty()) {
      // Update the DNS entry for this universe to remove tservers.
      createDnsManipulationTask(
              DnsManager.DnsCommandType.Edit,
              false,
              universe,
              tserversToBeRemoved.stream()
                  .map(t -> t.cloudInfo.private_ip)
                  .collect(Collectors.toSet()))
          .setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);
    }
    // Finally send destroy to the old set of nodes and remove them from this universe.
    if (!nodesToBeRemoved.isEmpty()) {
      // Remove nodes from load balancer.
      createManageLoadBalancerTasks(
          createLoadBalancerMap(taskParams(), ImmutableList.of(cluster), nodesToBeRemoved, null));

      // Set the node states to Removing.
      createSetNodeStateTasks(nodesToBeRemoved, NodeDetails.NodeState.Terminating)
          .setSubTaskGroupType(SubTaskGroupType.RemovingUnusedServers);
      createDestroyServerTasks(
              universe,
              nodesToBeRemoved,
              forceDestroyServers /* isForceDelete */,
              true /* deleteNode */,
              true /* deleteRootVolumes */,
              false /* skipDestroyPrecheck */)
          .setSubTaskGroupType(SubTaskGroupType.RemovingUnusedServers);
    }

    // Delete the load balancers of the cluster that the new placement does not call for, after
    // their nodes are gone. This also cleans up a load balancer left by an edit that was rolled
    // back.
    ManagedLoadBalancerState lbState = universe.getUniverseDetails().getManagedLoadBalancerState();
    List<ManagedLoadBalancer> plannedLbs =
        ManagedLoadBalancerUtil.planLoadBalancers(cluster, lbState);
    Predicate<ManagedLoadBalancer> isUnplannedLb =
        lb ->
            lb.getClusterUuid().equals(cluster.uuid) && plannedLbs.stream().noneMatch(lb::matches);
    if (!getManagedLoadBalancersToDelete(isUnplannedLb).isEmpty()) {
      // Rollback can't recreate a deleted load balancer.
      createMarkRollbackUnsafeTaskOnce();
    }
    createDeleteManagedLoadBalancerTasks(isUnplannedLb, false /* ignoreErrors */);

    // Stop scrapping metrics from TServers that is set to be removed
    if (!newTservers.isEmpty()
        || !newMasters.isEmpty()
        || !tserversToBeRemoved.isEmpty()
        || !removeMasters.isEmpty()
        || !nodesToBeRemoved.isEmpty()) {
      // Update the swamper target file.
      createSwamperTargetUpdateTask(false /* removeFile */);
    }

    if (!tserversToBeRemoved.isEmpty()) {
      createClearTserverBlacklistTasks(universe, tserversToBeRemoved);
    }
  }

  /**
   * Whether UpdatePlacementInfo would push the same placement for this cluster before and after the
   * edit: its replicas per zone and replication factor, and for the primary the leader zones.
   */
  @VisibleForTesting
  static boolean isPushedPlacementSame(Cluster before, Cluster after) {
    PlacementInfoPB.Builder beforePB = PlacementInfoPB.newBuilder();
    PlacementInfoPB.Builder afterPB = PlacementInfoPB.newBuilder();
    ModifyUniverseConfig.generatePlacementInfoPB(beforePB, before);
    ModifyUniverseConfig.generatePlacementInfoPB(afterPB, after);
    if (!beforePB.build().equals(afterPB.build())) {
      return false;
    }
    return after.clusterType != ClusterType.PRIMARY
        || leaderZones(before).equals(leaderZones(after));
  }

  // UpdatePlacementInfo takes the leader ranks from placementInfo and the affinitized zones from
  // the overall placement.
  private static List<Map<UUID, List<Object>>> leaderZones(Cluster cluster) {
    return Stream.of(cluster.placementInfo, cluster.getOverallPlacement())
        .map(
            placement ->
                placement
                    .azStream()
                    .collect(
                        Collectors.toMap(
                            az -> az.uuid,
                            az -> List.<Object>of(az.isAffinitized, az.leaderPreference),
                            (a, b) -> a)))
        .collect(Collectors.toList());
  }

  protected void updateGFlagsForTservers(Cluster cluster, Universe universe) {
    List<NodeDetails> tservers =
        getNodesInCluster(cluster.uuid, taskParams().nodeDetailsSet).stream()
            .filter(t -> t.isTserver)
            .filter(t -> t.state == NodeState.Live)
            .collect(Collectors.toList());
    UpgradeTaskBase.sortTServersInRestartOrder(universe, tservers);
    removeFromLeaderBlackListIfAvailable(tservers, SubTaskGroupType.UpdatingGFlags);
    for (NodeDetails nodeDetails : tservers) {
      stopProcessesOnNodes(
          Collections.singletonList(nodeDetails),
          EnumSet.of(ServerType.TSERVER),
          false /* remove master from quorum */,
          false /* deconfigure */,
          false /* flushTablets */,
          false /* ignoreStopError */,
          SubTaskGroupType.UpdatingGFlags);

      AnsibleConfigureServers.Params params =
          getAnsibleConfigureServerParams(
              cluster.userIntent,
              nodeDetails,
              ServerType.TSERVER,
              UpgradeTaskParams.UpgradeTaskType.GFlags,
              UpgradeTaskParams.UpgradeTaskSubType.None);
      // getAnsibleConfigureServerParams reads the DB copy, which does not have this edit's intent.
      params.gflags =
          GFlagsUtil.getGFlagsForNode(
              nodeDetails, ServerType.TSERVER, cluster, universe.getUniverseDetails().clusters);
      SubTaskGroup subTaskGroup =
          createSubTaskGroup("AnsibleConfigureServers", SubTaskGroupType.UpdatingGFlags);
      AnsibleConfigureServers task = createTask(AnsibleConfigureServers.class);
      task.initialize(params);
      task.setUserTaskUUID(getUserTaskUUID());
      subTaskGroup.addSubTask(task);
      getRunnableTask().addSubTaskGroup(subTaskGroup);

      startProcessesOnNode(
          nodeDetails,
          EnumSet.of(ServerType.TSERVER),
          SubTaskGroupType.UpdatingGFlags,
          false,
          true,
          true);
    }
  }

  /**
   * Fills in the series of steps needed to move the masters using the node names. The actual node
   * details (such as ip addresses) are found at runtime by querying the database.
   */
  protected void createMoveMastersTasks(
      SubTaskGroupType subTaskGroupType,
      Set<NodeDetails> newMasters,
      Set<NodeDetails> removeMasters,
      BiConsumer<ChangeMasterConfig.OpType, NodeDetails> postCreateChangeConfigTask) {

    // Get the list of node names to add as masters.
    List<NodeDetails> mastersToAdd = new ArrayList<>(newMasters);
    // Get the list of node names to remove as masters.
    List<NodeDetails> mastersToRemove = new ArrayList<>(removeMasters);

    // Find the minimum number of master changes where we can perform an add followed by a remove.
    int numIters = Math.min(mastersToAdd.size(), mastersToRemove.size());
    // Perform a master add followed by a remove if possible. Need not remove the (current) master
    // leader last - even if we get current leader, it might change by the time we run the actual
    // task. So we might do multiple leader stepdown's, which happens automatically in the
    // client code during the task's run.
    for (int idx = 0; idx < numIters; idx++) {
      createChangeConfigTasks(mastersToAdd.get(idx), true, subTaskGroupType);
      postCreateChangeConfigTask.accept(ChangeMasterConfig.OpType.AddMaster, mastersToAdd.get(idx));
      createChangeConfigTasks(mastersToRemove.get(idx), false, subTaskGroupType);
      postCreateChangeConfigTask.accept(
          ChangeMasterConfig.OpType.RemoveMaster, mastersToRemove.get(idx));
    }

    // Perform any additions still left.
    for (int idx = numIters; idx < mastersToAdd.size(); idx++) {
      createChangeConfigTasks(mastersToAdd.get(idx), true, subTaskGroupType);
      postCreateChangeConfigTask.accept(ChangeMasterConfig.OpType.AddMaster, mastersToAdd.get(idx));
    }

    // Perform any removals still left.
    for (int idx = numIters; idx < mastersToRemove.size(); idx++) {
      createChangeConfigTasks(mastersToRemove.get(idx), false, subTaskGroupType);
      postCreateChangeConfigTask.accept(
          ChangeMasterConfig.OpType.RemoveMaster, mastersToRemove.get(idx));
    }
  }

  protected void setToBeRemovedState(NodeDetails currentNode) {
    Set<NodeDetails> nodes = taskParams().nodeDetailsSet;
    for (NodeDetails node : nodes) {
      if (node.getNodeName() != null && node.getNodeName().equals(currentNode.getNodeName())) {
        node.state = NodeState.ToBeRemoved;
        return;
      }
    }
    throw new RuntimeException(
        String.format(
            "Error setting node %s to ToBeRemoved state as node was not found",
            currentNode.getNodeName()));
  }

  protected void maybeMoveMasters(
      Universe universe,
      Collection<Cluster> clusters,
      Set<NodeDetails> liveNodes,
      Set<NodeDetails> newMasters,
      Set<NodeDetails> existingNodesToStartMaster,
      Set<NodeDetails> newTservers,
      Set<NodeDetails> mastersToStop,
      Set<NodeDetails> removeMasters) {
    if (!newMasters.isEmpty()) {
      // Start masters. If it is already started, it has no effect.
      createStartMasterProcessTasks(newMasters);
    }
    // Filter out nodes which are not in the universe.
    Set<NodeDetails> removeUniverseMasters =
        filterUniverseNodes(universe, removeMasters, n -> true);
    if (!newMasters.isEmpty() || !removeUniverseMasters.isEmpty()) {
      // Update both primary and async clusters such that every master move is reflected in the conf
      // file. So, even if any tserver restarts in case of full move, all the master addresses are
      // present.
      Set<NodeDetails> allLiveTservers =
          Stream.concat(
                  newTservers.stream(),
                  clusters.stream()
                      .flatMap(c -> taskParams().getNodesInCluster(c.uuid).stream())
                      .filter(n -> n.state == NodeState.Live && n.isTserver))
              .collect(Collectors.toSet());
      Set<NodeDetails> currentLiveMasters =
          liveNodes.stream().filter(n -> n.isMaster).collect(Collectors.toSet());
      // Task params, since a retry can see removed nodes past ToBeRemoved in the DB.
      Set<String> leavingNodes =
          PlacementInfoUtil.getNodesToBeRemoved(taskParams().nodeDetailsSet).stream()
              .map(n -> n.nodeName)
              .collect(Collectors.toSet());
      Set<NodeDetails> demotedStayingNodes = new HashSet<>();
      // Now finalize the master quorum change tasks.
      createMoveMastersTasks(
          SubTaskGroupType.ConfigureUniverse,
          newMasters,
          removeUniverseMasters,
          (opType, node) -> {
            // Wait for a master leader to be elected.
            createWaitForMasterLeaderTask().setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);
            if (opType == ChangeMasterConfig.OpType.RemoveMaster) {
              // Set isMaster to false before updating the addresses.
              createUpdateNodeProcessTasks(Collections.singleton(node), ServerType.MASTER, false)
                  .setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);
              // Remove this node from subsequent address update as it's no longer a master.
              currentLiveMasters.remove(node);
              getOrCreateExecutionContext().removeMasterNode(node);
            } else {
              // Include the new master in address update.
              currentLiveMasters.add(node);
              getOrCreateExecutionContext().addMasterNode(node);
            }
            createMasterAddressUpdateTask(
                universe, currentLiveMasters, allLiveTservers, false /* ignore error */);
            if (opType == ChangeMasterConfig.OpType.RemoveMaster
                && !leavingNodes.contains(node.nodeName)) {
              demotedStayingNodes.add(node);
            }
          });
      if (!mastersToStop.isEmpty()) {
        createStopServerTasks(
                mastersToStop,
                ServerType.MASTER,
                params -> {
                  params.isIgnoreError = false;
                  params.deconfigure = true;
                })
            .setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);
      }
      // Do this once after all the master addresses are frozen as this is expensive.
      createXClusterConfigUpdateMasterAddressesTask();
      // Existing nodes whose master role changed.
      queueOtelCollectorConfigRewrite(
          Sets.union(existingNodesToStartMaster, demotedStayingNodes), false /* ignoreErrors */);
    }
  }

  /**
   * Re-apply pre-edit instance tags on nodes that were Live before the failed edit and are still
   * Live now. Mirrors {@link #editCluster} / {@code areTagsSame}: no-op for providers that do not
   * support tag modification (e.g. on-prem) or when tags did not change. ADD nodes are excluded
   * because they were not Live before.
   *
   * <p>Always enqueues CSP Tags when the edit changed tags: {@code createUpdateInstanceTagsTasks}
   * does not skip when desired tags already match cloud state. Postgres {@code instanceTags} may
   * lag the provider, so re-applying {@code before} tags is intentional.
   */
  protected void createRevertInstanceTagsTasks(
      Universe universe, UniverseDefinitionTaskParams before, UniverseDefinitionTaskParams target) {
    if (before.clusters == null || target.clusters == null) {
      return;
    }
    Set<String> beforeLiveNames =
        before.nodeDetailsSet == null
            ? Set.of()
            : before.nodeDetailsSet.stream()
                .filter(n -> n.state == NodeDetails.NodeState.Live)
                .map(NodeDetails::getNodeName)
                .filter(Objects::nonNull)
                .collect(Collectors.toSet());

    for (Cluster beforeCluster : before.clusters) {
      if (beforeCluster.clusterType != ClusterType.PRIMARY
          && beforeCluster.clusterType != ClusterType.ASYNC) {
        continue;
      }
      Cluster targetCluster = target.getClusterByUuid(beforeCluster.uuid);
      if (targetCluster == null) {
        continue;
      }
      for (UUID providerUUID : beforeCluster.userIntent.getAllProviderUUIDs()) {
        // areTagsSame is true when tags match OR the provider does not support tag modification.
        if (!beforeCluster.areTagsChanged(targetCluster, providerUUID)) {
          continue;
        }
        Map<String, String> targetTags =
            nullSafeTags(targetCluster.userIntent.getInstanceTagsForProvider(providerUUID));
        Map<String, String> beforeTags =
            nullSafeTags(beforeCluster.userIntent.getInstanceTagsForProvider(providerUUID));
        Set<NodeDetails> nodesToTag =
            PlacementInfoUtil.getLiveNodes(
                    getNodesInCluster(beforeCluster.uuid, universe.getNodes()))
                .stream()
                .filter(n -> n.getNodeName() != null)
                .filter(n -> beforeLiveNames.contains(n.getNodeName()))
                .filter(n -> providerUUID.equals(beforeCluster.getProviderUUIDForNode(n)))
                .collect(Collectors.toSet());
        if (nodesToTag.isEmpty()) {
          log.info(
              "No Live-before/Live-after nodes to revert tags for cluster {}", beforeCluster.uuid);
          continue;
        }
        log.info(
            "Reverting instance tags on {} node(s) for cluster {}",
            nodesToTag.size(),
            beforeCluster.uuid);
        createUpdateInstanceTagsTasks(
            nodesToTag, beforeTags, Util.getKeysNotPresent(targetTags, beforeTags));
      }
    }
  }

  protected static Map<String, String> nullSafeTags(Map<String, String> tags) {
    if (tags == null) {
      return new HashMap<>();
    }
    return new HashMap<>(tags);
  }

  /**
   * Nodes present in the current universe but absent from {@code before} (by name) are the ones the
   * failed edit added. Always enqueue them for destroy. On a cloud a missing instance is fine
   * because destroy succeeds when it is already gone; onprem destroys are forced. Universe details
   * converge via restore of {@code before}. A checkpoint with no before nodes is refused, since
   * every node would then count as added. The precheck calls this, so nothing is destroyed.
   */
  protected Set<NodeDetails> collectAddedNodesToDestroy(
      Universe universe, UniverseDefinitionTaskParams before) {
    if (before == null || before.nodeDetailsSet == null || before.nodeDetailsSet.isEmpty()) {
      throw new PlatformServiceException(
          BAD_REQUEST, "Cannot roll back edit universe: the checkpoint has no before topology");
    }
    Set<String> beforeNames =
        before.nodeDetailsSet.stream()
            .map(NodeDetails::getNodeName)
            .filter(Objects::nonNull)
            .collect(Collectors.toSet());

    Set<NodeDetails> toDestroy = new HashSet<>();
    for (NodeDetails node : universe.getNodes()) {
      String name = node.getNodeName();
      if (name == null || name.isEmpty()) {
        log.info("Skipping destroy for node with no name (uuid={})", node.nodeUuid);
        continue;
      }
      if (beforeNames.contains(name)) {
        continue;
      }
      toDestroy.add(node);
    }
    return toDestroy;
  }

  /**
   * Clears master {@code server_blacklist} for Live-before survivors and destroyed ADD nodes.
   * Captured ADD {@link NodeDetails} keep their IPs after {@code deleteNode}. On-prem nodes left
   * {@code DECOMMISSIONED} (failed cleanup / network partition) stay blacklisted via {@link
   * com.yugabyte.yw.commissioner.tasks.subtasks.ModifyBlackList}. Hosts without an IP are omitted.
   */
  protected void createClearOrphanedServerBlacklistTasks(
      Universe universe, UniverseDefinitionTaskParams before, Set<NodeDetails> nodesToDestroy) {
    Set<String> beforeLiveNames =
        before.nodeDetailsSet == null
            ? Set.of()
            : before.nodeDetailsSet.stream()
                .filter(n -> n.state == NodeDetails.NodeState.Live)
                .map(NodeDetails::getNodeName)
                .filter(Objects::nonNull)
                .collect(Collectors.toSet());
    Set<NodeDetails> mblNodes = new HashSet<>();
    for (NodeDetails node : universe.getNodes()) {
      String name = node.getNodeName();
      if (name == null || !beforeLiveNames.contains(name)) {
        continue;
      }
      if (node.cloudInfo != null && StringUtils.isNotBlank(node.cloudInfo.private_ip)) {
        mblNodes.add(node);
      }
    }
    // Include destroyed ADD IPs so they can be reused. ModifyBlackList skips on-prem
    // DECOMMISSIONED instances that may still have servers running.
    if (nodesToDestroy != null) {
      for (NodeDetails node : nodesToDestroy) {
        if (node.cloudInfo != null && StringUtils.isNotBlank(node.cloudInfo.private_ip)) {
          mblNodes.add(node);
        }
      }
    }
    if (mblNodes.isEmpty()) {
      log.info(
          "No nodes with IPs to remove from server_blacklist during rollback for universe {}",
          universe.getUniverseUUID());
      return;
    }

    log.info(
        "Clearing server_blacklist for {} node(s) during RollbackEditUniverse for universe {}",
        mblNodes.size(),
        universe.getUniverseUUID());
    createModifyBlackListTask(
            null /* addNodes */, mblNodes /* removeNodes */, false /* isLeaderBlacklist */)
        .setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);
  }

  /**
   * Existing Live nodes that the failed edit would shell-configure as masters ({@code ToStart} /
   * master in target, not masters in before, not brand-new ADDs). Rollback stops them with {@code
   * deconfigure=true} so leftover master conf cannot be started manually.
   */
  protected Set<NodeDetails> collectExistingNodesConfiguredAsMasters(
      Universe universe, UniverseDefinitionTaskParams before, UniverseDefinitionTaskParams target) {
    if (before.nodeDetailsSet == null || target.nodeDetailsSet == null) {
      return Set.of();
    }
    Map<String, NodeDetails> beforeByName =
        before.nodeDetailsSet.stream()
            .filter(n -> n.getNodeName() != null)
            .collect(Collectors.toMap(NodeDetails::getNodeName, n -> n, (a, b) -> a));
    Set<NodeDetails> result = new HashSet<>();
    for (NodeDetails targetNode : target.nodeDetailsSet) {
      String name = targetNode.getNodeName();
      if (name == null || targetNode.state == NodeDetails.NodeState.ToBeAdded) {
        continue;
      }
      NodeDetails beforeNode = beforeByName.get(name);
      if (beforeNode == null || beforeNode.state != NodeDetails.NodeState.Live) {
        continue;
      }
      if (beforeNode.isMaster) {
        continue;
      }
      boolean becomingMaster = targetNode.isMaster || targetNode.masterState == MasterState.ToStart;
      if (!becomingMaster) {
        continue;
      }
      NodeDetails current = universe.getNode(name);
      if (current != null) {
        result.add(current);
      }
    }
    return result;
  }

  protected void createDeconfigureShellConfiguredMasterTasks(Set<NodeDetails> nodes) {
    if (nodes == null || nodes.isEmpty()) {
      return;
    }
    log.info(
        "Deconfiguring master on {} existing node(s) during RollbackEditUniverse", nodes.size());
    createStopServerTasks(
            nodes,
            ServerType.MASTER,
            params -> {
              params.isIgnoreError = true;
              params.deconfigure = true;
            })
        .setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);
  }

  protected void createConfirmBeforeLiveMembershipTasks(
      UniverseDefinitionTaskParams before, Set<NodeDetails> nodesToDestroy) {
    SubTaskGroup subTaskGroup =
        createSubTaskGroup("ConfirmEditRollbackMembership", SubTaskGroupType.ConfigureUniverse);
    ConfirmEditRollbackMembership.Params params = new ConfirmEditRollbackMembership.Params();
    params.setUniverseUUID(taskParams().getUniverseUUID());
    params.beforeUniverseDetails = before;
    // Capture ADD IPs before destroy removes nodes from YBA details.
    params.destroyedNodeIps =
        nodesToDestroy.stream()
            .flatMap(n -> Util.getNodeIps(n).stream())
            .collect(Collectors.toSet());
    ConfirmEditRollbackMembership task = createTask(ConfirmEditRollbackMembership.class);
    task.initialize(params);
    task.setUserTaskUUID(getUserTaskUUID());
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
  }
}
