// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks;

import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.commissioner.ITask.CanRollback;
import com.yugabyte.yw.commissioner.TaskExecutor.SubTaskGroup;
import com.yugabyte.yw.commissioner.UserTaskDetails.SubTaskGroupType;
import com.yugabyte.yw.commissioner.tasks.subtasks.InstallThirdPartySoftwareK8s;
import com.yugabyte.yw.commissioner.tasks.subtasks.KubernetesCheckNumPod;
import com.yugabyte.yw.commissioner.tasks.subtasks.KubernetesCommandExecutor;
import com.yugabyte.yw.commissioner.tasks.subtasks.KubernetesCommandExecutor.CommandType;
import com.yugabyte.yw.common.KubernetesFullMoveReplicas;
import com.yugabyte.yw.common.KubernetesFullMoveReplicas.KubernetesFullMoveReplica;
import com.yugabyte.yw.common.KubernetesManagerFactory;
import com.yugabyte.yw.common.KubernetesUtil;
import com.yugabyte.yw.common.PlacementInfoUtil;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.backuprestore.ybc.YbcManager;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.common.gflags.GFlagsUtil;
import com.yugabyte.yw.common.helm.HelmUtils;
import com.yugabyte.yw.common.operator.OperatorStatusUpdaterFactory;
import com.yugabyte.yw.forms.MigrateKubernetesNamingStyleParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.ClusterType;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.MasterMoveStage;
import com.yugabyte.yw.models.AvailabilityZone;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.CloudInfoInterface;
import com.yugabyte.yw.models.helpers.CloudSpecificInfo;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.PlacementInfo;
import com.yugabyte.yw.models.helpers.PlacementInfo.PlacementAZ;
import java.time.Duration;
import java.util.ArrayList;
import java.util.Collections;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Optional;
import java.util.TreeMap;
import java.util.UUID;
import java.util.stream.Collectors;
import javax.inject.Inject;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.collections4.CollectionUtils;
import play.libs.Json;

/**
 * Moves a Kubernetes universe from the old Helm naming style to the new one, without downtime: it
 * installs a new-style release next to each old-style one, moves the masters and then the tservers
 * into them the way a full move does, and deletes the old releases.
 *
 * <p>The new releases put their StatefulSets at the next index, so their pods' node names differ
 * from the old pods' (yb-tserver-1-0_az1 next to yb-tserver-0_az1) and both can be universe nodes
 * at once. The universe keeps the old style and placement until the old releases are gone; then one
 * update switches both.
 *
 * <p>Pods of the two releases share a namespace when the AZ sets KUBENAMESPACE, and for the primary
 * cluster on a single-AZ provider (see KubernetesUtil.namingStylesShareNamespace). There the new
 * pods also get the old style's app label, so the old release's Services, which clients use, serve
 * from them too until the old release is deleted. Elsewhere the new release goes into the new
 * style's namespace, and clients must move to it.
 *
 * <p>A retry resumes from the master move stage and the tserver batch the task params record. The
 * task cannot be rolled back: once a master is moved, only a retry finishes the migration.
 */
@Slf4j
@CanRollback(enabled = false)
public class MigrateKubernetesNamingStyle extends EditKubernetesUniverse {

  private final YbcManager ybcManager;

  @Inject
  protected MigrateKubernetesNamingStyle(
      BaseTaskDependencies baseTaskDependencies,
      KubernetesManagerFactory kubernetesManagerFactory,
      OperatorStatusUpdaterFactory operatorStatusUpdaterFactory,
      YbcManager ybcManager) {
    super(baseTaskDependencies, kubernetesManagerFactory, operatorStatusUpdaterFactory, ybcManager);
    this.ybcManager = ybcManager;
  }

  @Override
  protected MigrateKubernetesNamingStyleParams taskParams() {
    return (MigrateKubernetesNamingStyleParams) taskParams;
  }

  @Override
  protected boolean validatesEdit() {
    // The params describe no edit. The API handler checked them (see verifyParams).
    return false;
  }

  @Override
  protected void createPrecheckTasks(Universe universe) {
    addBasicPrecheckTasks();
  }

  @Override
  public void run() {
    if (maybeRunOnlyPrechecks()) {
      return;
    }
    checkUniverseVersion();
    Universe universe =
        lockAndFreezeUniverseForUpdate(
            taskParams().expectedUniverseVersion, null /* Txn callback */);
    try {
      UniverseDefinitionTaskParams details = universe.getUniverseDetails();
      if (taskParams().nodePrefix == null) {
        taskParams().nodePrefix = details.nodePrefix;
      }
      if (CollectionUtils.isEmpty(taskParams().clusters)) {
        // Copies: the task records its progress in them (see createMasterMoveStageTask).
        taskParams().clusters =
            details.clusters.stream()
                .map(c -> Json.fromJson(Json.toJson(c), Cluster.class))
                .collect(Collectors.toList());
      }
      // Each subtask is given the naming style of the release it acts on; see withHelmNamingStyle.
      // The other subtasks use the universe's until the migration switches it.
      taskParams().useNewHelmNamingStyle = details.useNewHelmNamingStyle;
      preTaskActions();
      if (!details.useNewHelmNamingStyle) {
        if (taskParams().getPrimaryCluster().getMasterMoveStage() == null) {
          taskParams().getPrimaryCluster().setMasterMoveStage(MasterMoveStage.STARTED);
          TaskInfo.updateInTxn(getUserTaskUUID(), tf -> tf.setTaskParams(taskParamsForStorage()));
        }
        createMigrationTasks(universe);
      }
      // After the switch, also on a retry that finds it done.
      withHelmNamingStyle(true, () -> createPostMigrationTasks(universe));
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

  /** The releases of one cluster, before and after the migration. */
  private static class ClusterMove {
    final Cluster cluster;
    final boolean isReadOnlyCluster;
    final KubernetesPlacement oldPlacement;
    final KubernetesPlacement newPlacement;

    ClusterMove(Cluster cluster) {
      this.cluster = cluster;
      this.isReadOnlyCluster = cluster.clusterType == ClusterType.ASYNC;
      this.oldPlacement = new KubernetesPlacement(cluster.placementInfo, isReadOnlyCluster);
      PlacementInfo newPI = Json.fromJson(Json.toJson(cluster.placementInfo), PlacementInfo.class);
      newPI
          .azStream()
          .forEach(
              az -> {
                az.masterStsIndex++;
                az.tsStsIndex++;
              });
      this.newPlacement = new KubernetesPlacement(newPI, isReadOnlyCluster);
    }
  }

  private void createMigrationTasks(Universe universe) {
    UniverseDefinitionTaskParams details = universe.getUniverseDetails();
    String universeName = universe.getName();
    List<ClusterMove> moves = new ArrayList<>();
    moves.add(new ClusterMove(details.getPrimaryCluster()));
    details.getReadOnlyClusters().forEach(c -> moves.add(new ClusterMove(c)));
    ClusterMove primary = moves.get(0);
    Provider provider = Util.getSingleProvider(primary.cluster);
    boolean isMultiAz = PlacementInfoUtil.isMultiAZ(provider);
    int masterRpcPort = details.communicationPorts.masterRpcPort;

    String oldMasterAddrs =
        KubernetesUtil.computeMasterAddresses(
            primary.oldPlacement.placementInfo,
            primary.oldPlacement.masters,
            taskParams().nodePrefix,
            universeName,
            provider,
            masterRpcPort,
            false /* newNamingStyle */);
    String newMasterAddrs =
        KubernetesUtil.computeMasterAddresses(
            primary.newPlacement.placementInfo,
            primary.newPlacement.masters,
            taskParams().nodePrefix,
            universeName,
            provider,
            masterRpcPort,
            true /* newNamingStyle */);
    List<NodeDetails> oldMasters = new ArrayList<>();
    List<NodeDetails> newMasters = new ArrayList<>();
    primary.oldPlacement.masters.forEach(
        (az, count) -> {
          String azCode = isMultiAz ? AvailabilityZone.getOrBadRequest(az).getCode() : null;
          int oldIndex = primary.oldPlacement.placementInfo.findByAZUUID(az).masterStsIndex;
          for (int i = 0; i < count; i++) {
            oldMasters.add(
                KubernetesUtil.getKubernetesNodeName(
                    i, azCode, ServerType.MASTER, isMultiAz, false, oldIndex));
            newMasters.add(
                KubernetesUtil.getKubernetesNodeName(
                    i, azCode, ServerType.MASTER, isMultiAz, false, oldIndex + 1));
          }
        });

    MasterMoveStage stage = taskParams().getPrimaryCluster().getMasterMoveStage();
    if (stage.compareTo(MasterMoveStage.FULL_MOVE_MASTERS_RUNNING) < 0) {
      // Every AZ gets its new release now, with the masters only: the tservers move in batches.
      for (ClusterMove move : moves) {
        createNewReleaseInstallTasks(universe, move);
      }
      for (ClusterMove move : moves) {
        createPodInfoBothNamingStylesTask(
            universeName, move.cluster.placementInfo, move.isReadOnlyCluster);
      }
      createTransferXClusterCertsCopyTasks(
          newMasters, getUniverse(), SubTaskGroupType.ConfigureUniverse);
      createWaitForServersTasks(newMasters, ServerType.MASTER)
          .setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);
      createSwamperTargetUpdateTask(false /* removeFile */);
      createMasterMoveStageTask(MasterMoveStage.FULL_MOVE_MASTERS_RUNNING);
    }
    if (stage.compareTo(MasterMoveStage.OLD_MASTERS_REMOVED) < 0) {
      // A tserver that restarts during the move boots with a list that resolves and includes the
      // master leader: first the old and new masters, then once the old ones are out of the Raft
      // config, the new ones. See masterAddrsAt in EditKubernetesUniverse.
      createMasterAddressesRenderTasks(
          universeName,
          moves,
          GFlagsUtil.mergeCSVs(oldMasterAddrs, newMasterAddrs, false /* mergeKeyValues */));
      createGflagsSyncWaitTask();
      createMoveMasterTasks(
          newMasters,
          oldMasters,
          newMasters /* masterPushTargets */,
          Collections.emptySet() /* bestEffortTservers */,
          true /* propagateMasterAddrs */,
          null /* beforeAdds */,
          () -> {
            createMasterAddressesRenderTasks(universeName, moves, newMasterAddrs);
            createGflagsSyncWaitTask();
          });
      createMasterMoveStageTask(MasterMoveStage.OLD_MASTERS_REMOVED);
    }
    if (stage.compareTo(MasterMoveStage.MASTERS_SETTLED) < 0) {
      createOldMastersRemoveTasks(universeName, primary, newMasterAddrs);
      createPodInfoBothNamingStylesTask(
          universeName, primary.cluster.placementInfo, false /* isReadOnlyCluster */);
      createSwamperTargetUpdateTask(false /* removeFile */);
      createXClusterConfigUpdateMasterAddressesTask();
      createMasterMoveStageTask(MasterMoveStage.MASTERS_SETTLED);
    }

    int batchSize =
        taskParams().batchSize != null
            ? taskParams().batchSize
            : confGetter
                .getConfForScope(universe, UniverseConfKeys.fullMoveRollBatchSize)
                .intValue();
    for (ClusterMove move : moves) {
      createTserverMoveTasks(universe, move, newMasterAddrs, batchSize, isMultiAz);
    }

    createClearTserverBlacklistTasks(universe, oldTservers(universe, moves, isMultiAz));
    createOldReleasesDeleteTasks(universeName, moves, isMultiAz);

    Map<UUID, Map<UUID, int[]>> newStsIndices = new HashMap<>();
    for (ClusterMove move : moves) {
      Map<UUID, int[]> perAZ = new HashMap<>();
      move.newPlacement
          .placementInfo
          .azStream()
          .forEach(az -> perAZ.put(az.uuid, new int[] {az.masterStsIndex, az.tsStsIndex}));
      newStsIndices.put(move.cluster.uuid, perAZ);
    }
    createUpdateUniverseFieldsTask(
            u -> {
              UniverseDefinitionTaskParams d = u.getUniverseDetails();
              d.useNewHelmNamingStyle = true;
              for (Cluster cluster : d.clusters) {
                Map<UUID, int[]> perAZ = newStsIndices.get(cluster.uuid);
                cluster
                    .placementInfo
                    .azStream()
                    .forEach(
                        az -> {
                          int[] indices = perAZ.get(az.uuid);
                          az.masterStsIndex = indices[0];
                          az.tsStsIndex = indices[1];
                        });
                PlacementInfoUtil.syncK8sStsIndicesToPartitions(cluster);
              }
              u.setUniverseDetails(d);
            })
        .setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);
  }

  private void createPostMigrationTasks(Universe universe) {
    for (Cluster cluster : universe.getUniverseDetails().clusters) {
      createSingleKubernetesExecutorTask(
          universe.getName(),
          CommandType.POD_INFO,
          cluster.placementInfo,
          cluster.clusterType == ClusterType.ASYNC);
    }
    installThirdPartyPackagesTaskK8s(
        universe, InstallThirdPartySoftwareK8s.SoftwareUpgradeType.JWT_JWKS, taskParams());
    // Only a single-AZ old release had a PodDisruptionBudget, the chart's, which went with it.
    // New-style universes get YBA's.
    createPodDisruptionBudgetPolicyTask(false /* deletePDB */, true /* reCreatePDB */);
    createSwamperTargetUpdateTask(false /* removeFile */);
  }

  /**
   * Installs the new-style release of every AZ of the cluster, with its masters and no tservers.
   * The masters start in shell mode: an install without a master list lets them join the existing
   * universe.
   */
  private void createNewReleaseInstallTasks(Universe universe, ClusterMove move) {
    PlacementInfo mastersOnly =
        Json.fromJson(Json.toJson(move.newPlacement.placementInfo), PlacementInfo.class);
    mastersOnly.azStream().forEach(az -> az.numNodesInAZ = 0);
    withHelmNamingStyle(
        true,
        () ->
            createPodsTask(
                universe.getName(),
                new KubernetesPlacement(mastersOnly, move.isReadOnlyCluster),
                "" /* masterAddresses */,
                move.isReadOnlyCluster,
                universe.isYbcEnabled()));
  }

  /**
   * Renders masterAddresses into the gflags Secrets of every old and new release, without
   * restarting pods: the partitions hold every pod.
   */
  private void createMasterAddressesRenderTasks(
      String universeName, List<ClusterMove> moves, String masterAddresses) {
    SubTaskGroup renders =
        createSubTaskGroup(CommandType.HELM_UPGRADE.getSubTaskGroupName())
            .setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);
    for (ClusterMove move : moves) {
      move.oldPlacement.configs.forEach(
          (az, config) -> {
            PlacementAZ oldAZ = move.oldPlacement.placementInfo.findByAZUUID(az);
            int masters = move.oldPlacement.masters.getOrDefault(az, 0);
            int tservers = move.oldPlacement.tservers.getOrDefault(az, 0);
            renders.addSubTask(
                createHelmUpgradeTask(
                    universeName, move, az, false, masters, tservers, oldAZ, masterAddresses));
            PlacementAZ newAZ = move.newPlacement.placementInfo.findByAZUUID(az);
            renders.addSubTask(
                createHelmUpgradeTask(
                    universeName,
                    move,
                    az,
                    true,
                    move.newPlacement.masters.getOrDefault(az, 0),
                    0 /* tservers */,
                    newAZ,
                    masterAddresses));
          });
    }
    getRunnableTask().addSubTaskGroup(renders);
  }

  /** Scales the old releases' masters to 0, once they are out of the Raft config. */
  private void createOldMastersRemoveTasks(
      String universeName, ClusterMove primary, String masterAddresses) {
    SubTaskGroup upgrades =
        createSubTaskGroup(CommandType.HELM_UPGRADE.getSubTaskGroupName())
            .setSubTaskGroupType(SubTaskGroupType.RemovingUnusedServers);
    SubTaskGroup podsWait =
        createSubTaskGroup(KubernetesCheckNumPod.CommandType.WAIT_FOR_PODS.getSubTaskGroupName())
            .setSubTaskGroupType(SubTaskGroupType.RemovingUnusedServers);
    primary.oldPlacement.masters.forEach(
        (az, count) -> {
          if (count == 0) {
            return;
          }
          int tservers = primary.oldPlacement.tservers.getOrDefault(az, 0);
          upgrades.addSubTask(
              createHelmUpgradeTask(
                  universeName,
                  primary,
                  az,
                  false,
                  0 /* masters */,
                  tservers,
                  primary.oldPlacement.placementInfo.findByAZUUID(az),
                  masterAddresses));
          podsWait.addSubTask(createCheckNumPodsTask(universeName, primary, az, false, tservers));
        });
    getRunnableTask().addSubTaskGroup(upgrades);
    getRunnableTask().addSubTaskGroup(podsWait);
    // The old master volumes go with the old releases (see createOldReleasesDeleteTasks).
  }

  /** One batch of the tserver move, across the cluster's AZs. */
  private static class TserverBatch {
    final List<KubernetesCommandExecutor> newPodsAdds = new ArrayList<>();
    final List<KubernetesCheckNumPod> newPodsWaits = new ArrayList<>();
    final List<KubernetesCommandExecutor> oldPodsRemoves = new ArrayList<>();
    final List<KubernetesCheckNumPod> oldPodsWaits = new ArrayList<>();
    final List<NodeDetails> newNodes = new ArrayList<>();
    final List<NodeDetails> oldNodes = new ArrayList<>();
  }

  /**
   * Moves the cluster's tservers from the old releases into the new ones, batchSize pods of each AZ
   * at a time, as a full move does (see EditKubernetesUniverse.createFullMoveTasks).
   */
  private void createTserverMoveTasks(
      Universe universe,
      ClusterMove move,
      String masterAddresses,
      int batchSize,
      boolean isMultiAz) {
    String universeName = universe.getName();
    int savedBatchIndex =
        taskParams().getClusterByUuid(move.cluster.uuid).getCurrentTsFullMoveBatchIndex();
    TreeMap<Integer, TserverBatch> batches = new TreeMap<>();
    move.oldPlacement.configs.forEach(
        (az, config) -> {
          String azCode = isMultiAz ? AvailabilityZone.getOrBadRequest(az).getCode() : null;
          PlacementAZ oldAZ = move.oldPlacement.placementInfo.findByAZUUID(az);
          PlacementAZ newAZ = move.newPlacement.placementInfo.findByAZUUID(az);
          int newMasters = move.newPlacement.masters.getOrDefault(az, 0);
          int index = 0;
          for (KubernetesFullMoveReplica replicas :
              KubernetesFullMoveReplicas.iterable(
                  batchSize,
                  oldAZ,
                  newAZ,
                  ServerType.TSERVER,
                  (part, stsIndex) ->
                      KubernetesUtil.getPodName(
                          part,
                          azCode,
                          ServerType.TSERVER,
                          taskParams().nodePrefix,
                          isMultiAz,
                          stsIndex == newAZ.tsStsIndex /* newNamingStyle */,
                          universeName,
                          move.isReadOnlyCluster,
                          stsIndex),
                  (part, stsIndex) ->
                      KubernetesUtil.getKubernetesNodeName(
                          part,
                          azCode,
                          ServerType.TSERVER,
                          isMultiAz,
                          move.isReadOnlyCluster,
                          stsIndex))) {
            if (index <= savedBatchIndex) {
              index++;
              continue;
            }
            TserverBatch batch = batches.computeIfAbsent(index, i -> new TserverBatch());
            if (!replicas.newNodeList.isEmpty()) {
              int prevNewReplicas = replicas.newReplicas - replicas.newNodeList.size();
              batch.newPodsAdds.add(
                  createHelmUpgradeTask(
                      universeName,
                      move,
                      az,
                      true,
                      newMasters,
                      replicas.newReplicas,
                      newAZ,
                      masterAddresses,
                      newMasters /* masterPartition */,
                      prevNewReplicas /* tserverPartition */));
              batch.newPodsWaits.add(
                  createCheckNumPodsTask(
                      universeName, move, az, true, newMasters + replicas.newReplicas));
              batch.newNodes.addAll(replicas.newNodeList);
            }
            if (!replicas.oldNodeList.isEmpty()) {
              batch.oldPodsRemoves.add(
                  createHelmUpgradeTask(
                      universeName,
                      move,
                      az,
                      false,
                      0 /* masters */,
                      replicas.oldReplicas,
                      oldAZ,
                      masterAddresses));
              batch.oldPodsWaits.add(
                  createCheckNumPodsTask(universeName, move, az, false, replicas.oldReplicas));
              batch.oldNodes.addAll(replicas.oldNodeList);
            }
            index++;
          }
        });

    Duration dnsWait =
        confGetter.getConfForScope(universe, UniverseConfKeys.k8sNamingStyleMigrationDnsWait);
    batches.forEach(
        (index, batch) -> {
          log.debug("Planning naming style migration batch {} of cluster {}", index, move.cluster);
          addSubTaskGroup(
              CommandType.HELM_UPGRADE.getSubTaskGroupName(),
              SubTaskGroupType.Provisioning,
              batch.newPodsAdds);
          addSubTaskGroup(
              KubernetesCheckNumPod.CommandType.WAIT_FOR_PODS.getSubTaskGroupName(),
              SubTaskGroupType.Provisioning,
              batch.newPodsWaits);
          if (!batch.newNodes.isEmpty()) {
            createPodInfoBothNamingStylesTask(
                universeName, move.cluster.placementInfo, move.isReadOnlyCluster);
            createTransferXClusterCertsCopyTasks(
                batch.newNodes, getUniverse(), SubTaskGroupType.ConfigureUniverse);
            createWaitForServersTasks(batch.newNodes, ServerType.TSERVER)
                .setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);
            createSwamperTargetUpdateTask(false /* removeFile */);
            if (universe.isYbcEnabled()) {
              if (!universe
                  .getUniverseDetails()
                  .getPrimaryCluster()
                  .userIntent
                  .isUseYbdbInbuiltYbc()) {
                installYbcOnThePods(
                    new HashSet<>(batch.newNodes),
                    move.isReadOnlyCluster,
                    ybcManager.getStableYbcVersion(),
                    move.cluster.userIntent.ybcFlags,
                    move.newPlacement);
              }
              createWaitForYbcServerTask(batch.newNodes);
            }
            // Clients that cached the old pods' addresses look them up again before those pods
            // stop serving.
            if (!batch.oldNodes.isEmpty() && dnsWait.compareTo(Duration.ZERO) > 0) {
              createWaitForDurationSubtask(universe, dnsWait)
                  .setSubTaskGroupType(SubTaskGroupType.WaitForDataMigration);
            }
          }
          if (!batch.oldNodes.isEmpty()) {
            createPlacementInfoTask(batch.oldNodes, taskParams().clusters)
                .setSubTaskGroupType(SubTaskGroupType.WaitForDataMigration);
            createWaitForDataMoveTask().setSubTaskGroupType(SubTaskGroupType.WaitForDataMigration);
          }
          if (!batch.newNodes.isEmpty()
              && confGetter.getConfForScope(universe, UniverseConfKeys.waitForLbForAddedNodes)) {
            createWaitForLoadBalanceTask()
                .setSubTaskGroupType(SubTaskGroupType.WaitForDataMigration);
          }
          if (!batch.oldNodes.isEmpty()) {
            createCheckNodeSafeToDeleteTasks(
                universe.getUniverseUUID(),
                Collections.emptySet() /* mastersToRemove */,
                new HashSet<>(batch.oldNodes));
            addSubTaskGroup(
                CommandType.HELM_UPGRADE.getSubTaskGroupName(),
                SubTaskGroupType.RemovingUnusedServers,
                batch.oldPodsRemoves);
            addSubTaskGroup(
                KubernetesCheckNumPod.CommandType.WAIT_FOR_PODS.getSubTaskGroupName(),
                SubTaskGroupType.RemovingUnusedServers,
                batch.oldPodsWaits);
            createPodInfoBothNamingStylesTask(
                universeName, move.cluster.placementInfo, move.isReadOnlyCluster);
            createSwamperTargetUpdateTask(false /* removeFile */);
          }
          getRunnableTask()
              .addSubTaskGroup(
                  createPersistFullMoveBatchInTaskParams(
                      index, move.cluster.uuid, ServerType.TSERVER));
        });
  }

  /**
   * Every old tserver, with the address it had, to clear from the blacklist once the universe no
   * longer lists them.
   */
  private List<NodeDetails> oldTservers(
      Universe universe, List<ClusterMove> moves, boolean isMultiAz) {
    UniverseDefinitionTaskParams details = universe.getUniverseDetails();
    List<NodeDetails> nodes = new ArrayList<>();
    for (ClusterMove move : moves) {
      Map<UUID, String> azToDomain = KubernetesUtil.getDomainPerAZ(move.cluster.placementInfo);
      move.oldPlacement.tservers.forEach(
          (az, count) -> {
            AvailabilityZone zone = AvailabilityZone.getOrBadRequest(az);
            String azCode = isMultiAz ? zone.getCode() : null;
            int stsIndex = move.oldPlacement.placementInfo.findByAZUUID(az).tsStsIndex;
            String namespace =
                KubernetesUtil.getKubernetesNamespace(
                    isMultiAz,
                    taskParams().nodePrefix,
                    azCode,
                    move.oldPlacement.configs.get(az),
                    false /* newNamingStyle */,
                    move.isReadOnlyCluster);
            String podAddressTemplate =
                KubernetesUtil.getK8sPropertyFromConfigOrDefault(
                    null,
                    CloudInfoInterface.fetchEnvVars(zone.getRegion()),
                    CloudInfoInterface.fetchEnvVars(zone),
                    "KUBE_POD_ADDRESS_TEMPLATE",
                    Util.K8S_POD_FQDN_TEMPLATE);
            for (int i = 0; i < count; i++) {
              NodeDetails node =
                  KubernetesUtil.getKubernetesNodeName(
                      i, azCode, ServerType.TSERVER, isMultiAz, move.isReadOnlyCluster, stsIndex);
              node.cloudInfo = new CloudSpecificInfo();
              node.cloudInfo.private_ip =
                  KubernetesUtil.formatPodAddress(
                      podAddressTemplate,
                      KubernetesUtil.getPodName(
                          i,
                          azCode,
                          ServerType.TSERVER,
                          taskParams().nodePrefix,
                          isMultiAz,
                          false /* newNamingStyle */,
                          universe.getName(),
                          move.isReadOnlyCluster,
                          stsIndex),
                      "yb-tservers",
                      namespace,
                      azToDomain.get(az));
              node.tserverRpcPort = details.communicationPorts.tserverRpcPort;
              node.azUuid = az;
              node.placementUuid = move.cluster.uuid;
              nodes.add(node);
            }
          });
    }
    return nodes;
  }

  /**
   * Deletes the old releases with their volumes, and their namespaces unless the new releases use
   * them too. A release and its volumes are selected by release name, so the new releases in a
   * shared namespace are left alone.
   */
  private void createOldReleasesDeleteTasks(
      String universeName, List<ClusterMove> moves, boolean isMultiAz) {
    SubTaskGroup helmDeletes =
        createSubTaskGroup(CommandType.HELM_DELETE.getSubTaskGroupName())
            .setSubTaskGroupType(SubTaskGroupType.RemovingUnusedServers);
    SubTaskGroup volumeDeletes =
        createSubTaskGroup(CommandType.VOLUME_DELETE.getSubTaskGroupName())
            .setSubTaskGroupType(SubTaskGroupType.RemovingUnusedServers);
    SubTaskGroup namespaceDeletes =
        createSubTaskGroup(CommandType.NAMESPACE_DELETE.getSubTaskGroupName())
            .setSubTaskGroupType(SubTaskGroupType.RemovingUnusedServers);
    withHelmNamingStyle(
        false,
        () -> {
          for (ClusterMove move : moves) {
            move.oldPlacement.configs.forEach(
                (az, config) -> {
                  String azCode = isMultiAz ? AvailabilityZone.getOrBadRequest(az).getCode() : null;
                  helmDeletes.addSubTask(
                      createKubernetesExecutorTask(
                          universeName,
                          CommandType.HELM_DELETE,
                          azCode,
                          config,
                          move.isReadOnlyCluster));
                  volumeDeletes.addSubTask(
                      createKubernetesExecutorTask(
                          universeName,
                          CommandType.VOLUME_DELETE,
                          azCode,
                          config,
                          move.isReadOnlyCluster));
                  if (!KubernetesUtil.namingStylesShareNamespace(
                      taskParams().nodePrefix, azCode, config, move.isReadOnlyCluster)) {
                    namespaceDeletes.addSubTask(
                        createKubernetesExecutorTask(
                            universeName,
                            CommandType.NAMESPACE_DELETE,
                            azCode,
                            config,
                            move.isReadOnlyCluster));
                  }
                });
          }
        });
    getRunnableTask().addSubTaskGroup(helmDeletes);
    getRunnableTask().addSubTaskGroup(volumeDeletes);
    getRunnableTask().addSubTaskGroup(namespaceDeletes);
  }

  private KubernetesCommandExecutor createHelmUpgradeTask(
      String universeName,
      ClusterMove move,
      UUID az,
      boolean newNamingStyle,
      int masters,
      int tservers,
      PlacementAZ stsIndices,
      String masterAddresses) {
    // Partitions at the pod counts: no pod restarts.
    return createHelmUpgradeTask(
        universeName,
        move,
        az,
        newNamingStyle,
        masters,
        tservers,
        stsIndices,
        masterAddresses,
        masters /* masterPartition */,
        tservers /* tserverPartition */);
  }

  /**
   * A helm upgrade of the AZ's old-style or new-style release to the given pod counts. Pods below
   * the partitions keep their revision.
   */
  private KubernetesCommandExecutor createHelmUpgradeTask(
      String universeName,
      ClusterMove move,
      UUID az,
      boolean newNamingStyle,
      int masters,
      int tservers,
      PlacementAZ stsIndices,
      String masterAddresses,
      int masterPartition,
      int tserverPartition) {
    Cluster primaryCluster = taskParams().getPrimaryCluster();
    Provider provider = Util.getSingleProvider(move.cluster);
    boolean isMultiAz = PlacementInfoUtil.isMultiAZ(provider);
    Map<String, String> config = move.oldPlacement.configs.get(az);
    String azOverrides =
        Optional.ofNullable(primaryCluster.userIntent.azOverrides)
            .orElse(Collections.emptyMap())
            .get(PlacementInfoUtil.getAZNameFromUUID(provider, az));
    PlacementInfo tempPI =
        singleAZPlacement(az, masters, tservers, stsIndices.masterStsIndex, stsIndices.tsStsIndex);
    KubernetesCommandExecutor[] task = new KubernetesCommandExecutor[1];
    withHelmNamingStyle(
        newNamingStyle,
        () ->
            task[0] =
                createKubernetesExecutorTaskForServerType(
                    universeName,
                    CommandType.HELM_UPGRADE,
                    tempPI,
                    isMultiAz ? AvailabilityZone.getOrBadRequest(az).getCode() : null,
                    masterAddresses,
                    move.cluster.userIntent.ybSoftwareVersion,
                    ServerType.EITHER,
                    config,
                    masterPartition,
                    tserverPartition,
                    HelmUtils.convertYamlToMap(primaryCluster.userIntent.universeOverrides),
                    HelmUtils.convertYamlToMap(azOverrides),
                    move.isReadOnlyCluster,
                    getUniverse().isYbcEnabled(),
                    true /* usePreviousGflagsChecksum */,
                    false /* namespacedServiceReleaseOwner */,
                    null /* ysqlMajorVersionUpgradeState */,
                    null /* moveParams */,
                    null /* oldMasterDiskSize */,
                    null /* oldTserverDiskSize */,
                    false /* useNewMasterDeviceInfo */,
                    false /* useNewTserverDeviceInfo */,
                    true /* waitForReady */));
    return task[0];
  }

  private KubernetesCheckNumPod createCheckNumPodsTask(
      String universeName, ClusterMove move, UUID az, boolean newNamingStyle, int numPods) {
    boolean isMultiAz = PlacementInfoUtil.isMultiAZ(Util.getSingleProvider(move.cluster));
    KubernetesCheckNumPod[] task = new KubernetesCheckNumPod[1];
    withHelmNamingStyle(
        newNamingStyle,
        () ->
            task[0] =
                createKubernetesCheckPodNumTask(
                    universeName,
                    KubernetesCheckNumPod.CommandType.WAIT_FOR_PODS,
                    isMultiAz ? AvailabilityZone.getOrBadRequest(az).getCode() : null,
                    move.oldPlacement.configs.get(az),
                    numPods,
                    move.isReadOnlyCluster));
    return task[0];
  }

  private <T extends com.yugabyte.yw.commissioner.ITask> void addSubTaskGroup(
      String name, SubTaskGroupType type, List<T> tasks) {
    if (tasks.isEmpty()) {
      return;
    }
    SubTaskGroup group = createSubTaskGroup(name).setSubTaskGroupType(type);
    tasks.forEach(group::addSubTask);
    getRunnableTask().addSubTaskGroup(group);
  }

  private static PlacementInfo singleAZPlacement(
      UUID az, int masters, int tservers, int masterStsIndex, int tsStsIndex) {
    PlacementInfo pi = new PlacementInfo();
    PlacementInfoUtil.addPlacementZone(az, pi);
    PlacementAZ placementAZ = pi.cloudList.get(0).regionList.get(0).azList.get(0);
    placementAZ.numNodesInAZ = tservers;
    placementAZ.replicationFactor = masters;
    placementAZ.masterStsIndex = masterStsIndex;
    placementAZ.tsStsIndex = tsStsIndex;
    return pi;
  }
}
