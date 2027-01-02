// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner;

import static play.mvc.Http.Status.BAD_REQUEST;

import com.yugabyte.yw.commissioner.TaskExecutor.SubTaskGroup;
import com.yugabyte.yw.commissioner.UserTaskDetails.SubTaskGroupType;
import com.yugabyte.yw.commissioner.tasks.UniverseDefinitionTaskBase;
import com.yugabyte.yw.commissioner.tasks.subtasks.AnsibleConfigureServers;
import com.yugabyte.yw.commissioner.tasks.subtasks.CheckNodeCommandExecution;
import com.yugabyte.yw.commissioner.tasks.subtasks.CheckServiceLiveness;
import com.yugabyte.yw.commissioner.tasks.subtasks.DoCapacityReservation;
import com.yugabyte.yw.commissioner.tasks.subtasks.SetNodeState;
import com.yugabyte.yw.commissioner.tasks.subtasks.UpdateClusterUserIntent;
import com.yugabyte.yw.commissioner.tasks.upgrade.SoftwareUpgrade;
import com.yugabyte.yw.commissioner.tasks.upgrade.SoftwareUpgradeYB;
import com.yugabyte.yw.common.PlacementInfoUtil;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.common.gflags.GFlagsUtil;
import com.yugabyte.yw.common.kms.util.EncryptionAtRestUtil;
import com.yugabyte.yw.forms.RollMaxBatchSize;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseTaskParams;
import com.yugabyte.yw.forms.UpgradeTaskParams;
import com.yugabyte.yw.forms.UpgradeTaskParams.UpgradeOption;
import com.yugabyte.yw.forms.UpgradeTaskParams.UpgradeTaskSubType;
import com.yugabyte.yw.forms.UpgradeTaskParams.UpgradeTaskType;
import com.yugabyte.yw.forms.VMImageUpgradeParams;
import com.yugabyte.yw.models.HookScope.TriggerType;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.NodeDetails.NodeState;
import com.yugabyte.yw.models.helpers.PlacementInfo.PlacementAZ;
import com.yugabyte.yw.models.helpers.StateTransitionDetails;
import com.yugabyte.yw.models.helpers.UpgradeDetails.YsqlMajorVersionUpgradeState;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collection;
import java.util.Collections;
import java.util.Comparator;
import java.util.HashMap;
import java.util.HashSet;
import java.util.LinkedHashMap;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Map;
import java.util.Objects;
import java.util.Optional;
import java.util.Set;
import java.util.UUID;
import java.util.function.Consumer;
import java.util.function.Function;
import java.util.stream.Collectors;
import java.util.stream.Stream;
import javax.annotation.Nullable;
import lombok.Builder;
import lombok.Value;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.collections4.CollectionUtils;
import org.apache.commons.lang3.tuple.Pair;

@Slf4j
public abstract class UpgradeTaskBase extends UniverseDefinitionTaskBase {

  private List<ServerType> canBeIgnoredServerTypes = Arrays.asList(ServerType.CONTROLLER);

  public static final String SPLIT_FALLBACK = "SPLIT_FALLBACK";

  public static final UpgradeContext DEFAULT_CONTEXT =
      UpgradeContext.builder()
          .reconfigureMaster(false)
          .runBeforeStopping(false)
          .processInactiveMaster(false)
          .build();
  public static final UpgradeContext RUN_BEFORE_STOPPING =
      UpgradeContext.builder()
          .reconfigureMaster(false)
          .runBeforeStopping(true)
          .processInactiveMaster(false)
          .build();

  // Variable to mark if the loadbalancer state was changed.
  protected boolean isLoadBalancerOn = true;
  protected boolean hasRollingUpgrade = false;
  private MastersAndTservers nodesToBeRestarted;

  public static class MastersAndTservers {
    public final List<NodeDetails> mastersList;
    public final List<NodeDetails> tserversList;

    public MastersAndTservers(List<NodeDetails> mastersList, List<NodeDetails> tserversList) {
      this.mastersList = mastersList == null ? Collections.emptyList() : mastersList;
      this.tserversList = tserversList == null ? Collections.emptyList() : tserversList;
    }

    public static MastersAndTservers from(NodeDetails node, Set<ServerType> processTypes) {
      return from(Collections.singletonList(node), processTypes);
    }

    public static MastersAndTservers from(
        Collection<NodeDetails> nodes, Set<ServerType> processTypes) {
      List<NodeDetails> masters = new ArrayList<>();
      List<NodeDetails> tservers = new ArrayList<>();
      if (processTypes.contains(ServerType.MASTER)) {
        masters.addAll(nodes);
      }
      if (processTypes.contains(ServerType.TSERVER)) {
        tservers.addAll(nodes);
      }
      return new MastersAndTservers(masters, tservers);
    }

    public Pair<List<NodeDetails>, List<NodeDetails>> asPair() {
      return Pair.of(new ArrayList<>(mastersList), new ArrayList<>(tserversList));
    }

    public MastersAndTservers getForCluster(UUID clusterUUID) {
      return new MastersAndTservers(
          mastersList.stream()
              .filter(n -> n.isInPlacement(clusterUUID))
              .collect(Collectors.toList()),
          tserversList.stream()
              .filter(n -> n.isInPlacement(clusterUUID))
              .collect(Collectors.toList()));
    }

    @Override
    public String toString() {
      return "{" + "mastersList=" + mastersList + ", tserversList=" + tserversList + '}';
    }

    public boolean isEmpty() {
      return CollectionUtils.isEmpty(mastersList) && CollectionUtils.isEmpty(tserversList);
    }

    public Set<NodeDetails> getAllNodes() {
      return Stream.concat(mastersList.stream(), tserversList.stream())
          .collect(Collectors.toCollection(LinkedHashSet::new));
    }

    public List<MastersAndTservers> splitToSingle() {
      List<MastersAndTservers> split = new ArrayList<>();
      mastersList.stream()
          .forEach(
              n ->
                  split.add(
                      new MastersAndTservers(
                          Collections.singletonList(n), Collections.emptyList())));
      tserversList.stream()
          .forEach(
              n ->
                  split.add(
                      new MastersAndTservers(
                          Collections.emptyList(), Collections.singletonList(n))));
      return split;
    }
  }

  protected final MastersAndTservers getNodesToBeRestarted() {
    if (nodesToBeRestarted == null) {
      nodesToBeRestarted = calculateNodesToBeRestarted();
    }
    return nodesToBeRestarted;
  }

  protected abstract MastersAndTservers calculateNodesToBeRestarted();

  protected UpgradeTaskBase(BaseTaskDependencies baseTaskDependencies) {
    super(baseTaskDependencies);
  }

  /**
   * True if the upgrade stops or restarts at least one master process. Some tasks (ResizeNode) also
   * put tserver-only nodes in mastersList, so only nodes with a master count.
   */
  public static boolean restartsMasters(
      UpgradeOption upgradeOption, @Nullable MastersAndTservers nodesToBeRestarted) {
    return upgradeOption != UpgradeOption.NON_RESTART_UPGRADE
        && nodesToBeRestarted != null
        && nodesToBeRestarted.mastersList.stream().anyMatch(n -> n.isMaster);
  }

  /**
   * True if the task needs the KMS universe key precheck. A task whose nodesToBeRestarted lists
   * masters that it never restarts overrides this to return false.
   */
  protected boolean needsUniverseKeyCheck() {
    return restartsMasters(taskParams().upgradeOption, getNodesToBeRestarted());
  }

  @Override
  protected void createPrecheckTasks(Universe universe) {
    MastersAndTservers nodesToBeRestarted = getNodesToBeRestarted();
    log.debug("Nodes to be restarted {}", nodesToBeRestarted);
    if (needsUniverseKeyCheck() && checksUniverseKeyOnThisTry(universe)) {
      createCheckUniverseKeyInKmsTask(universe);
    }
    if (taskParams().upgradeOption == UpgradeOption.ROLLING_UPGRADE
        && nodesToBeRestarted != null
        && !nodesToBeRestarted.isEmpty()
        && !isSkipPrechecks()) {
      Optional<NodeDetails> nonLive =
          nodesToBeRestarted.getAllNodes().stream()
              .filter(n -> n.state != NodeState.Live)
              .findFirst();
      if (nonLive.isEmpty()) {
        if (isFirstTry()
            && confGetter.getConfForScope(
                universe, UniverseConfKeys.enableComprehensivePrechecks)) {
          createComprehensivePrecheckTasks(nodesToBeRestarted);
        }

        RollMaxBatchSize rollMaxBatchSize = getCurrentRollBatchSize(universe);
        // Use only primary nodes
        MastersAndTservers forCluster =
            nodesToBeRestarted.getForCluster(
                universe.getUniverseDetails().getPrimaryCluster().uuid);

        if (!forCluster.isEmpty()) {
          List<MastersAndTservers> split = split(universe, forCluster, rollMaxBatchSize);
          createCheckNodesAreSafeToTakeDownTask(split, getTargetSoftwareVersion(), true);
        }
      }
    }
  }

  // create comprehensive precheck tasks for all nodes to be restarted
  private void createComprehensivePrecheckTasks(MastersAndTservers nodesToBeRestarted) {
    Universe universe = getUniverse();
    long checkServiceLivenessTimeoutMs =
        confGetter
            .getConfForScope(
                universe, UniverseConfKeys.comprehensivePrecheckCheckServiceLivenessTimeout)
            .toMillis();

    // Check service liveness for all nodes
    doInPrecheckSubTaskGroup(
        "CheckServiceLiveness",
        subTaskGroup -> {
          for (NodeDetails node : nodesToBeRestarted.getAllNodes()) {
            CheckServiceLiveness.Params params = new CheckServiceLiveness.Params();
            params.setUniverseUUID(taskParams().getUniverseUUID());
            params.nodeName = node.nodeName;
            params.timeoutMs = checkServiceLivenessTimeoutMs;

            CheckServiceLiveness checkServiceLiveness = createTask(CheckServiceLiveness.class);
            checkServiceLiveness.initialize(params);
            subTaskGroup.addSubTask(checkServiceLiveness);
          }
        });

    // Check command execution capability for all nodes
    doInPrecheckSubTaskGroup(
        "CheckNodeCommandExecution",
        subTaskGroup -> {
          for (NodeDetails node : nodesToBeRestarted.getAllNodes()) {
            CheckNodeCommandExecution.Params params = new CheckNodeCommandExecution.Params();
            params.setUniverseUUID(taskParams().getUniverseUUID());
            params.nodeName = node.nodeName;
            params.timeoutSecs = 10; // Default timeout

            CheckNodeCommandExecution checkNodeCommandExecution =
                createTask(CheckNodeCommandExecution.class);
            checkNodeCommandExecution.initialize(params);
            subTaskGroup.addSubTask(checkNodeCommandExecution);
          }
        });
  }

  protected boolean isSkipPrechecks() {
    return taskParams().skipNodeChecks;
  }

  private RollMaxBatchSize getCurrentRollBatchSize(Universe universe) {
    return getCurrentRollBatchSize(universe, taskParams().rollMaxBatchSize);
  }

  public static List<MastersAndTservers> split(
      Universe universe, MastersAndTservers forCluster, RollMaxBatchSize rollMaxBatchSize) {
    List<MastersAndTservers> result = new ArrayList<>();
    forCluster.mastersList.forEach(
        m -> result.add(MastersAndTservers.from(m, Set.of(ServerType.MASTER))));
    splitNodes(universe, forCluster.tserversList, n -> Set.of(ServerType.TSERVER), rollMaxBatchSize)
        .stream()
        .map(node -> MastersAndTservers.from(node, Set.of(ServerType.TSERVER)))
        .forEach(result::add);

    return result;
  }

  @Override
  protected void addBasicPrecheckTasks() {
    if (isFirstTry() && !isSkipPrechecks()) {
      verifyClustersConsistency();
    }
  }

  protected String getTargetSoftwareVersion() {
    return null;
  }

  @Override
  protected UpgradeTaskParams taskParams() {
    return (UpgradeTaskParams) taskParams;
  }

  @Deprecated
  // TODO This cannot serve all the stages in the upgrade because this gives only one fixed type.
  public abstract SubTaskGroupType getTaskSubGroupType();

  // State set on node while it is being upgraded
  public abstract NodeState getNodeState();

  protected NodeState getNodeState(Set<ServerType> processTypes) {
    return getNodeState();
  }

  public void runUpgrade(Runnable upgradeLambda) {
    runUpgrade(upgradeLambda, null /* Txn callback */);
  }

  public void runUpgrade(Runnable upgradeLambda, @Nullable Consumer<Universe> firstRunTxnCallback) {
    runUpgrade(upgradeLambda, firstRunTxnCallback, null /* onFailureTask */);
  }

  public void runUpgrade(
      Runnable upgradeLambda,
      @Nullable Consumer<Universe> firstRunTxnCallback,
      Runnable onFailureTask) {
    if (maybeRunOnlyPrechecks()) {
      return;
    }
    // A first try that finds the placement lock already held is taking it over from a failed task
    // (a rerun), which may have changed nodes before this run reserves capacity.
    boolean tookOverFailedLock =
        isFirstTry() && getUniverse().getUniverseDetails().placementModificationTaskUuid != null;
    checkUniverseVersion();
    lockAndFreezeUniverseForUpdate(taskParams().expectedUniverseVersion, firstRunTxnCallback);
    boolean rollbackPerformed = false;
    Throwable error = null;
    try {
      Set<NodeDetails> nodeList = fetchAllNodes(taskParams().upgradeOption);

      // Run the pre-upgrade hooks
      createHookTriggerTasks(nodeList, true, false);

      // Execute the lambda which populates subTaskGroupQueue
      upgradeLambda.run();

      // Run the post-upgrade hooks
      createHookTriggerTasks(nodeList, false, false);

      // Marks update of this universe as a success only if all the tasks before it succeeded.
      createMarkUniverseUpdateSuccessTasks()
          .setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);

      // Run all the tasks.
      getRunnableTask().runSubTasks();
    } catch (Throwable t) {
      log.error("Error executing task {} with error: ", getName(), t);
      error = t;
      Universe universe = getUniverse();
      clearCapacityReservationOnError(t, Universe.getOrBadRequest(universe.getUniverseUUID()));
      if (taskParams().getUniverseSoftwareUpgradeStateOnFailure() != null) {
        if (!UniverseDefinitionTaskParams.IN_PROGRESS_UNIV_SOFTWARE_UPGRADE_STATES.contains(
            universe.getUniverseDetails().softwareUpgradeState)) {
          log.debug("Skipping universe upgrade state as actual task was not started.");
        } else {
          universe.updateUniverseSoftwareUpgradeState(
              taskParams().getUniverseSoftwareUpgradeStateOnFailure());
          log.debug(
              "Updated universe {} software upgrade state to  {}.",
              taskParams().getUniverseUUID(),
              taskParams().getUniverseSoftwareUpgradeStateOnFailure());
        }
      }

      // If the task failed, we don't want the loadbalancer to be
      // disabled, so we enable it again in case of errors.
      if (!isLoadBalancerOn) {
        setTaskQueueAndRun(
            error,
            () ->
                createLoadBalancerStateChangeTask(true)
                    .setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse));
      }
      if (onFailureTask != null) {
        log.info("Running on failure upgrade task");
        onFailureTask.run();
        log.info("Finished on failure upgrade task");
      }

      boolean isCapacityFail =
          t instanceof DoCapacityReservation.CapacityReservationException
              || t.getCause() instanceof DoCapacityReservation.CapacityReservationException;
      if (isCapacityFail
          && ((isFirstTry() && !tookOverFailedLock)
              || universe.getUniverseDetails().autoRollbackPerformed)) {
        // Capacity reservation is run as a first task, so if we fail we can easily do rollback.
        // If current run is a retry - we need to check if previous run was rolled back
        // (because in prev run execution could go much further). A rerun isn't rolled back
        // either: the unlock would then clear the failed task's checkpoint and release its lock
        // while its changes remain.
        rollbackPerformed = true;
      }
      throw t;
    } finally {
      try {
        boolean isPauseRequested = getRunnableTask().isPaused();
        if (hasRollingUpgrade && !isPauseRequested) {
          setTaskQueueAndRun(
              error, () -> clearLeaderBlacklistIfAvailable(SubTaskGroupType.ConfigureUniverse));
        }
        if (error == null && isPauseRequested) {
          // A canary pause is intentional; mark update as succeeded so the universe is not
          // surfaced as failed/broken while paused. The unlock updater that follows reads it.
          saveUniverseDetails(
              universe -> {
                UniverseDefinitionTaskParams details = universe.getUniverseDetails();
                details.updateSucceeded = true;
                universe.setUniverseDetails(details);
              });
        }
      } finally {
        try {
          unlockXClusterUniverses(lockedXClusterUniversesUuidSet, false /* ignoreErrors */);
        } finally {
          unlockUniverseForUpdate(
              taskParams().getUniverseUUID(),
              error == null ? null : error.getMessage(),
              rollbackPerformed);
        }
      }
    }
    log.info("Finished {} task.", getName());
  }

  public void createUpgradeTaskFlow(
      IUpgradeSubTask lambda,
      MastersAndTservers mastersAndTServers,
      UpgradeContext context,
      boolean isYbcPresent) {
    switch (taskParams().upgradeOption) {
      case ROLLING_UPGRADE:
        createRollingUpgradeTaskFlow(lambda, mastersAndTServers, context, isYbcPresent);
        break;
      case NON_ROLLING_UPGRADE:
        createNonRollingUpgradeTaskFlow(lambda, mastersAndTServers, context, isYbcPresent);
        break;
      case NON_RESTART_UPGRADE:
        createNonRestartUpgradeTaskFlow(lambda, mastersAndTServers, context);
        break;
    }
  }

  public void createRollingUpgradeTaskFlow(
      IUpgradeSubTask rollingUpgradeLambda,
      MastersAndTservers mastersAndTServers,
      UpgradeContext context,
      boolean isYbcPresent) {
    createRollingUpgradeTaskFlow(
        rollingUpgradeLambda,
        mastersAndTServers.mastersList,
        mastersAndTServers.tserversList,
        context,
        isYbcPresent);
  }

  public void createRollingUpgradeTaskFlow(
      IUpgradeSubTask rollingUpgradeLambda,
      List<NodeDetails> masterNodes,
      List<NodeDetails> tServerNodes,
      UpgradeContext context,
      boolean isYbcPresent) {

    if (context.processTServersFirst) {
      createRollingUpgradeTaskFlow(
          rollingUpgradeLambda, tServerNodes, ServerType.TSERVER, context, true, isYbcPresent);
    }

    if (context.processInactiveMaster) {
      createRollingUpgradeTaskFlow(
          rollingUpgradeLambda,
          getNonMasterNodes(masterNodes, tServerNodes),
          ServerType.MASTER,
          context,
          false,
          isYbcPresent);
    }

    createRollingUpgradeTaskFlow(
        rollingUpgradeLambda, masterNodes, ServerType.MASTER, context, true, isYbcPresent);

    if (!context.processTServersFirst) {
      createRollingUpgradeTaskFlow(
          rollingUpgradeLambda, tServerNodes, ServerType.TSERVER, context, true, isYbcPresent);
    }
  }

  /**
   * Used for full node upgrades (for example resize) where all processes are stopped.
   *
   * @param lambda - for performing upgrade actions
   * @param nodeSet - set of nodes sorted in appropriate order.
   */
  public void createRollingNodesUpgradeTaskFlow(
      IUpgradeSubTask lambda,
      LinkedHashSet<NodeDetails> nodeSet,
      UpgradeContext context,
      boolean isYbcPresent) {
    createRollingUpgradeTaskFlow(
        lambda, nodeSet, NodeDetails::getAllProcesses, context, true, isYbcPresent);
  }

  protected void createRollingUpgradeTaskFlow(
      IUpgradeSubTask rollingUpgradeLambda,
      Collection<NodeDetails> nodes,
      ServerType baseProcessType,
      UpgradeContext context,
      boolean activeRole,
      boolean isYbcPresent) {
    createRollingUpgradeTaskFlow(
        rollingUpgradeLambda,
        nodes,
        node -> new HashSet<>(Arrays.asList(baseProcessType)),
        context,
        activeRole,
        isYbcPresent);
  }

  public static RollMaxBatchSize getMaxNodesToRoll(Universe universe) {
    RollMaxBatchSize result = new RollMaxBatchSize();
    for (UniverseDefinitionTaskParams.Cluster cluster : universe.getUniverseDetails().clusters) {
      Map<UUID, Integer> azUuidToNumNodes =
          PlacementInfoUtil.getAzUuidToNumNodes(cluster.getOverallPlacement());
      Integer resultPerCluster = Integer.MAX_VALUE;

      for (Map.Entry<UUID, Integer> entry : azUuidToNumNodes.entrySet()) {
        int nodesInAZ = entry.getValue();
        Integer maxAllowedToStop =
            getMaxAllowedToStop(universe, cluster.uuid, entry.getKey(), nodesInAZ);
        resultPerCluster = Math.min(maxAllowedToStop, resultPerCluster);
      }
      if (cluster.clusterType == UniverseDefinitionTaskParams.ClusterType.PRIMARY) {
        result.setPrimaryBatchSize(resultPerCluster);
      } else {
        result.setReadReplicaBatchSize(resultPerCluster);
      }
    }

    return result;
  }

  public static boolean isBatchRollEnabled(Universe universe, RuntimeConfGetter confGetter) {
    return Util.isKubernetesBasedUniverse(universe)
        ? confGetter.getConfForScope(universe, UniverseConfKeys.upgradeBatchRollK8sEnabled)
        : confGetter.getConfForScope(universe, UniverseConfKeys.upgradeBatchRollEnabled);
  }

  /**
   * Method to split list of nodes into the list of chunks. Nodes in chunk are having the same set
   * of server types and the same az. Also each chunk cannot contain more than one master. Max chunk
   * length is determined by {@code maxNodesPerAZFunc}.
   *
   * @param universe Current universe state.
   * @param nodes
   * @param serverTypeFunction
   * @param rollMaxBatchSize - Setting for number of nodes to roll at a time
   * @return
   */
  static List<List<NodeDetails>> splitNodes(
      Universe universe,
      Collection<NodeDetails> nodes,
      Function<NodeDetails, Set<ServerType>> serverTypeFunction,
      RollMaxBatchSize rollMaxBatchSize) {
    Map<UUID, Integer> maxNodesPerCluster = new HashMap<>();
    maxNodesPerCluster.put(
        universe.getUniverseDetails().getPrimaryCluster().uuid,
        rollMaxBatchSize.getPrimaryBatchSize());
    if (!universe.getUniverseDetails().getReadOnlyClusters().isEmpty()) {
      maxNodesPerCluster.put(
          universe.getUniverseDetails().getReadOnlyClusters().get(0).uuid,
          rollMaxBatchSize.getReadReplicaBatchSize());
    }
    List<List<NodeDetails>> result = new ArrayList<>();
    UUID lastAZUUID = null;
    UUID lastClusterUUID = null;
    Set<ServerType> lastServerTypes = null;
    List<NodeDetails> currentChunk = new ArrayList<>();
    for (NodeDetails node : nodes) {
      if (lastAZUUID != null
          && (!lastAZUUID.equals(node.azUuid)
              || !Objects.equals(lastServerTypes, serverTypeFunction.apply(node))
              || !Objects.equals(lastClusterUUID, node.placementUuid))) {
        result.add(new ArrayList<>(currentChunk));
        currentChunk.clear();
      }
      lastAZUUID = node.azUuid;
      lastClusterUUID = node.placementUuid;
      lastServerTypes = serverTypeFunction.apply(node);
      currentChunk.add(node);
      int nodesToStop = maxNodesPerCluster.getOrDefault(lastClusterUUID, 1);
      if (currentChunk.size() >= nodesToStop || lastServerTypes.contains(ServerType.MASTER)) {
        result.add(new ArrayList<>(currentChunk));
        currentChunk.clear();
        lastAZUUID = null;
        lastClusterUUID = null;
      }
    }
    if (currentChunk.size() > 0) {
      result.add(new ArrayList<>(currentChunk));
    }
    return result;
  }

  /**
   * Calculate maximum number of nodes allowed to stop without breaking fault tolerance. If the
   * total sum of minNumReplicas is less than RF (some replicas are placed randomly) we consider
   * worst case scenario (all the random replicas are placed in the current zone). The result is
   * capped by {@code requestedToStop}.
   *
   * @param universe
   * @param clusterUUID
   * @param azUUID
   * @param requestedToStop Desired number of nodes to stop in az
   * @return
   */
  public static int getMaxAllowedToStop(
      Universe universe, UUID clusterUUID, UUID azUUID, Integer requestedToStop) {
    UniverseDefinitionTaskParams.Cluster cluster = universe.getCluster(clusterUUID);
    int maxReplicasSafeToStop = cluster.userIntent.replicationFactor / 2;
    // This is not likely to happen but still possible in our code
    // (we don't have restrictions to have only odd RF)
    if (cluster.userIntent.replicationFactor % 2 == 0) {
      maxReplicasSafeToStop--;
    }
    maxReplicasSafeToStop = Math.max(1, maxReplicasSafeToStop);
    int sumOfReplicas =
        cluster.getOverallPlacement().azStream().mapToInt(az -> az.replicationFactor).sum();
    PlacementAZ placementAZ =
        cluster
            .getOverallPlacement()
            .azStream()
            .filter(az -> az.uuid.equals(azUUID))
            .findFirst()
            .orElse(null);
    if (placementAZ == null) {
      log.error(
          "Placement {} not found in cluster {}, returning {}",
          azUUID,
          clusterUUID,
          maxReplicasSafeToStop);
      return maxReplicasSafeToStop;
    }
    int replicasInZone = placementAZ.replicationFactor;
    if (sumOfReplicas != cluster.userIntent.replicationFactor) {
      // If there is some unpredictability in replicas placement,
      // we use worst-case scenario (all excessive replicas reside in the current zone).
      replicasInZone += cluster.userIntent.replicationFactor - sumOfReplicas;
      log.debug(
          "Replicas are spread unpredictably (sum of replicas {} rf {}),"
              + " setting replicas in zone to {} ",
          sumOfReplicas,
          cluster.userIntent.replicationFactor,
          replicasInZone);
    }
    if (replicasInZone <= maxReplicasSafeToStop) {
      return requestedToStop;
    }
    return Math.min(maxReplicasSafeToStop, requestedToStop);
  }

  private void createRollingUpgradeTaskFlow(
      IUpgradeSubTask rollingUpgradeLambda,
      Collection<NodeDetails> nodes,
      Function<NodeDetails, Set<ServerType>> processTypesFunction,
      UpgradeContext context,
      boolean activeRole,
      boolean isYbcPresent) {
    if ((nodes == null) || nodes.isEmpty()) {
      return;
    }
    hasRollingUpgrade = true;
    SubTaskGroupType subGroupType = getTaskSubGroupType();
    boolean hasTServer = false;
    for (NodeDetails node : nodes) {
      Set<ServerType> serverTypes = processTypesFunction.apply(node);
      hasTServer = hasTServer || serverTypes.contains(ServerType.TSERVER);
    }
    Universe universe = getUniverse();

    if (hasTServer) {
      if (!isBlacklistLeaders()) {
        // Need load balancer on to perform leader blacklist.
        createLoadBalancerStateChangeTask(false).setSubTaskGroupType(subGroupType);
        isLoadBalancerOn = false;
      } else {
        createModifyBlackListTask(
                Collections.emptyList() /* addNodes */,
                nodes /* removeNodes */,
                true /* isLeaderBlacklist */)
            .setSubTaskGroupType(subGroupType);
      }
    }

    List<List<NodeDetails>> split;
    if (activeRole) {
      RollMaxBatchSize rollMaxBatchSize = getCurrentRollBatchSize(universe);
      split = splitNodes(getUniverse(), nodes, processTypesFunction, rollMaxBatchSize);
    } else {
      // For inactive role (updating master links for tserver-only nodes)
      // we can process all the nodes concurrently.
      split = Collections.singletonList(new ArrayList<>(nodes));
    }

    for (List<NodeDetails> nodeList : split) {
      Map<String, Boolean> ignoreStopErrorByNodeName =
          nodeList.stream()
              .collect(Collectors.toMap(n -> n.nodeName, n -> isIgnoreStopError(context, n)));

      // Nodes are grouped by the same set of server types, so it doesn't matter which node to take.
      Set<ServerType> processTypes = processTypesFunction.apply(nodeList.get(0));

      NodeState nodeState = getNodeState(processTypes);

      if (nodeList.size() > 1) {
        log.debug("Stopping {} nodes simultaneously, processes {}", nodeList.size(), processTypes);
      }
      if (activeRole) {
        createSetNodeStateTasks(nodeList, nodeState).setSubTaskGroupType(subGroupType);
      }
      UUID primaryId = universe.getUniverseDetails().getPrimaryCluster().uuid;
      boolean hasPrimaryNodes = false;
      for (NodeDetails node : nodeList) {
        hasPrimaryNodes = hasPrimaryNodes || node.isInPlacement(primaryId);
        if (!isSkipPrechecks()) {
          createNodePrecheckTasks(
              node, processTypes, subGroupType, true, context.targetSoftwareVersion);
        }
      }
      if (activeRole && hasPrimaryNodes && !isSkipPrechecks()) {
        createCheckNodesAreSafeToTakeDownTask(
            Collections.singletonList(MastersAndTservers.from(nodeList, processTypes)),
            getTargetSoftwareVersion(),
            false);
      }

      // Run pre node upgrade hooks
      createHookTriggerTasks(nodeList, true, true);
      if (context.runBeforeStopping) {
        rollingUpgradeLambda.run(nodeList, processTypes);
      }
      if (context.preAction != null) {
        nodeList.forEach(context.preAction);
      }

      // Stop yb-controller only if master server on node is in active role.
      if (isYbcPresent && activeRole) {
        createStopServerTasks(
                nodeList,
                ServerType.CONTROLLER,
                params -> {
                  params.isIgnoreError =
                      ignoreStopErrorByNodeName.getOrDefault(params.nodeName, false);
                })
            .setSubTaskGroupType(subGroupType);
      }
      stopProcessesOnNodes(
          nodeList,
          processTypes,
          context.reconfigureMaster && activeRole /* remove master from quorum */,
          false /* deconfigure */,
          params -> {
            params.flushTabletsOnStopTserver = isBlacklistLeaders();
            params.isIgnoreError = ignoreStopErrorByNodeName.getOrDefault(params.nodeName, false);
          },
          subGroupType);

      // Also a stop, so it tolerates errors on the same nodes as the stops above.
      createDisableMasterOnNonMasterNodesTasks(
          nodeList,
          subGroupType,
          params ->
              params.isIgnoreError =
                  ignoreStopErrorByNodeName.getOrDefault(params.nodeName, false));

      if (!context.runBeforeStopping) {
        rollingUpgradeLambda.run(nodeList, processTypes);
      }
      // Starting processes
      if (activeRole) {
        for (ServerType processType : processTypes) {
          if (!context.skipStartingProcesses) {
            createServerControlTasks(nodeList, processType, "start")
                .setSubTaskGroupType(subGroupType);
          }
          createWaitForServersTasks(nodeList, processType).setSubTaskGroupType(subGroupType);

          if (processType.equals(ServerType.TSERVER) && nodeList.iterator().next().isYsqlServer) {
            createWaitForServersTasks(
                    nodeList, ServerType.YSQLSERVER, context.getTargetUniverseState())
                .setSubTaskGroupType(subGroupType);
          }

          if (processType == ServerType.MASTER && context.reconfigureMaster) {
            // Add stopped master to the quorum.
            for (NodeDetails node : nodeList) {
              createChangeConfigTasks(node, true /* isAdd */, subGroupType);
            }
          }
          for (NodeDetails node : nodeList) {
            createWaitForServerReady(node, processType).setSubTaskGroupType(subGroupType);
          }

          // If there are no universe keys on the universe, it will have no effect.
          if (processType == ServerType.MASTER
              && EncryptionAtRestUtil.getNumUniverseKeys(taskParams().getUniverseUUID()) > 0) {
            createSetActiveUniverseKeysTask().setSubTaskGroupType(subGroupType);
          }
        }

        createWaitForKeyInMemoryTasks(nodeList).setSubTaskGroupType(subGroupType);

        // remove leader blacklist
        if (processTypes.contains(ServerType.TSERVER)) {
          removeFromLeaderBlackListIfAvailable(nodeList, subGroupType);
        }

        if (isFollowerLagCheckEnabled()) {
          for (ServerType processType : processTypes) {
            createCheckFollowerLagTasks(nodeList, processType).setSubTaskGroupType(subGroupType);
          }
        }

        if (isYbcPresent) {
          if (!context.skipStartingProcesses) {
            createServerControlTasks(nodeList, ServerType.CONTROLLER, "start")
                .setSubTaskGroupType(subGroupType);
          }
          createWaitForYbcServerTask(nodeList).setSubTaskGroupType(subGroupType);
        }
      }

      // Run post node upgrade hooks
      createHookTriggerTasks(nodeList, false, true);
      if (activeRole) {
        createSetNodeStateTasks(nodeList, NodeState.Live).setSubTaskGroupType(subGroupType);
        for (NodeDetails node : nodeList) {
          createSleepAfterStartupTask(
              taskParams().getUniverseUUID(),
              processTypes,
              SetNodeState.getStartKey(node.getNodeName(), nodeState));
        }
      }
      if (context.postAction != null) {
        nodeList.forEach(context.postAction);
      }
    }

    if (!isLoadBalancerOn) {
      createLoadBalancerStateChangeTask(true).setSubTaskGroupType(subGroupType);
      isLoadBalancerOn = true;
    }
  }

  public void createNonRollingUpgradeTaskFlow(
      IUpgradeSubTask nonRollingUpgradeLambda,
      MastersAndTservers mastersAndTServers,
      UpgradeContext context,
      boolean isYbcPresent) {
    createNonRollingUpgradeTaskFlow(
        nonRollingUpgradeLambda,
        mastersAndTServers.mastersList,
        mastersAndTServers.tserversList,
        context,
        isYbcPresent);
  }

  public void createNonRollingUpgradeTaskFlow(
      IUpgradeSubTask nonRollingUpgradeLambda,
      List<NodeDetails> masterNodes,
      List<NodeDetails> tServerNodes,
      UpgradeContext context,
      boolean isYbcPresent) {
    if (context.processInactiveMaster) {
      createNonRollingUpgradeTaskFlow(
          nonRollingUpgradeLambda,
          getNonMasterNodes(masterNodes, tServerNodes),
          ServerType.MASTER,
          context,
          false,
          isYbcPresent);
    }

    if (context.processTServersFirst) {
      createNonRollingUpgradeTaskFlow(
          nonRollingUpgradeLambda, tServerNodes, ServerType.TSERVER, context, true, isYbcPresent);
    }

    createNonRollingUpgradeTaskFlow(
        nonRollingUpgradeLambda, masterNodes, ServerType.MASTER, context, true, isYbcPresent);

    if (!context.processTServersFirst) {
      createNonRollingUpgradeTaskFlow(
          nonRollingUpgradeLambda, tServerNodes, ServerType.TSERVER, context, true, isYbcPresent);
    }
  }

  protected List<NodeDetails> getNonMasterNodes(
      List<NodeDetails> masterNodes, List<NodeDetails> tServerNodes) {
    Universe universe = getUniverse();
    UUID primaryClusterUuid = universe.getUniverseDetails().getPrimaryCluster().uuid;
    return tServerNodes != null
        ? tServerNodes.stream()
            .filter(node -> node.placementUuid.equals(primaryClusterUuid))
            .filter(node -> masterNodes == null || !masterNodes.contains(node))
            // masterNodes is a subset of masters that are yet to be updated in this rolling op.
            .filter(node -> !node.isMaster)
            .collect(Collectors.toList())
        : null;
  }

  protected void createNonRollingUpgradeTaskFlow(
      IUpgradeSubTask nonRollingUpgradeLambda,
      List<NodeDetails> nodes,
      ServerType processType,
      UpgradeContext context,
      boolean activeRole,
      boolean isYbcPresent) {
    if ((nodes == null) || nodes.isEmpty()) {
      return;
    }

    SubTaskGroupType subGroupType = getTaskSubGroupType();
    NodeState nodeState = getNodeState();

    Map<String, Boolean> ignoreStopErrorByNodeName =
        nodes.stream()
            .collect(Collectors.toMap(n -> n.nodeName, n -> isIgnoreStopError(context, n)));

    createSetNodeStateTasks(nodes, nodeState).setSubTaskGroupType(subGroupType);

    if (context.runBeforeStopping) {
      nonRollingUpgradeLambda.run(nodes, Collections.singleton(processType));
    }

    // Stop yb-controller only if master server on node is in active role.
    if (isYbcPresent && activeRole) {
      createStopServerTasks(
              nodes,
              ServerType.CONTROLLER,
              params ->
                  params.isIgnoreError =
                      ignoreStopErrorByNodeName.getOrDefault(params.nodeName, false))
          .setSubTaskGroupType(subGroupType);
    }
    createStopServerTasks(
            nodes,
            processType,
            params ->
                params.isIgnoreError =
                    ignoreStopErrorByNodeName.getOrDefault(params.nodeName, false))
        .setSubTaskGroupType(subGroupType);

    if (!context.runBeforeStopping) {
      nonRollingUpgradeLambda.run(nodes, Collections.singleton(processType));
    }

    if (activeRole) {
      createServerControlTasks(nodes, processType, "start").setSubTaskGroupType(subGroupType);
      createWaitForServersTasks(nodes, processType)
          .setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);
      // As in the rolling flow, the tserver being up does not mean that its postgres already
      // accepts connections, so wait for it too before the upgrade reports success.
      if (processType == ServerType.TSERVER && nodes.iterator().next().isYsqlServer) {
        createWaitForServersTasks(nodes, ServerType.YSQLSERVER, context.getTargetUniverseState())
            .setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);
      }
      if (isYbcPresent) {
        createServerControlTasks(nodes, ServerType.CONTROLLER, "start")
            .setSubTaskGroupType(subGroupType);
        createWaitForYbcServerTask(new HashSet<NodeDetails>(nodes))
            .setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);
      }
      // Only masters get the key from YBA. A tserver gets it from the master leader at start.
      if (processType == ServerType.MASTER
          && EncryptionAtRestUtil.getNumUniverseKeys(taskParams().getUniverseUUID()) > 0) {
        createSetActiveUniverseKeysTask().setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);
      }
    }
    if (context.postAction != null) {
      nodes.forEach(context.postAction);
    }
    createSetNodeStateTasks(nodes, NodeState.Live).setSubTaskGroupType(subGroupType);
  }

  public void createNonRestartUpgradeTaskFlow(
      IUpgradeSubTask nonRestartUpgradeLambda,
      MastersAndTservers mastersAndTServers,
      UpgradeContext context) {
    createNonRestartUpgradeTaskFlow(
        nonRestartUpgradeLambda,
        mastersAndTServers.mastersList,
        mastersAndTServers.tserversList,
        context);
  }

  public void createNonRestartUpgradeTaskFlow(
      IUpgradeSubTask nonRestartUpgradeLambda,
      List<NodeDetails> masterNodes,
      List<NodeDetails> tServerNodes,
      UpgradeContext context) {

    if (context.processTServersFirst) {
      createNonRestartUpgradeTaskFlow(
          nonRestartUpgradeLambda, tServerNodes, ServerType.TSERVER, context);
    }

    createNonRestartUpgradeTaskFlow(
        nonRestartUpgradeLambda, masterNodes, ServerType.MASTER, context);

    if (!context.processTServersFirst) {
      createNonRestartUpgradeTaskFlow(
          nonRestartUpgradeLambda, tServerNodes, ServerType.TSERVER, context);
    }
  }

  protected void createNonRestartUpgradeTaskFlow(
      IUpgradeSubTask nonRestartUpgradeLambda,
      List<NodeDetails> nodes,
      ServerType processType,
      UpgradeContext context) {
    if ((nodes == null) || nodes.isEmpty()) {
      return;
    }

    SubTaskGroupType subGroupType = getTaskSubGroupType();
    NodeState nodeState = getNodeState();
    createSetNodeStateTasks(nodes, nodeState).setSubTaskGroupType(subGroupType);
    nonRestartUpgradeLambda.run(nodes, Collections.singleton(processType));
    if (context.postAction != null) {
      nodes.forEach(context.postAction);
    }
    createSetNodeStateTasks(nodes, NodeState.Live).setSubTaskGroupType(subGroupType);
  }

  public void createRestartTasks(
      MastersAndTservers mastersAndTServers, UpgradeOption upgradeOption, boolean isYbcPresent) {
    createRestartTasks(
        mastersAndTServers.mastersList,
        mastersAndTServers.tserversList,
        upgradeOption,
        isYbcPresent);
  }

  private void createRestartTasks(
      List<NodeDetails> masterNodes,
      List<NodeDetails> tServerNodes,
      UpgradeOption upgradeOption,
      boolean isYbcPresent) {
    if (upgradeOption != UpgradeOption.ROLLING_UPGRADE
        && upgradeOption != UpgradeOption.NON_ROLLING_UPGRADE) {
      throw new IllegalArgumentException("Restart can only be either rolling or non-rolling");
    }

    if (upgradeOption == UpgradeOption.ROLLING_UPGRADE) {
      createRollingUpgradeTaskFlow(
          (nodes, processType) -> {}, masterNodes, tServerNodes, DEFAULT_CONTEXT, isYbcPresent);
    } else {
      createNonRollingUpgradeTaskFlow(
          (nodes, processType) -> {}, masterNodes, tServerNodes, DEFAULT_CONTEXT, isYbcPresent);
    }
  }

  protected SubTaskGroup createClusterUserIntentUpdateTask(
      List<VMImageUpgradeParams.ImageBundleUpgradeInfo> imageBundles) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("UpdateClusterUserIntent");
    UpdateClusterUserIntent.Params updateClusterUserIntentParams =
        new UpdateClusterUserIntent.Params();
    updateClusterUserIntentParams.setUniverseUUID(taskParams().getUniverseUUID());
    updateClusterUserIntentParams.imageBundles = imageBundles;

    UpdateClusterUserIntent updateClusterUserIntentTask = createTask(UpdateClusterUserIntent.class);
    updateClusterUserIntentTask.initialize(updateClusterUserIntentParams);
    updateClusterUserIntentTask.setUserTaskUUID(getUserTaskUUID());
    subTaskGroup.addSubTask(updateClusterUserIntentTask);

    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  protected AnsibleConfigureServers getAnsibleConfigureServerTask(
      UniverseDefinitionTaskParams.UserIntent userIntent,
      NodeDetails node,
      ServerType processType,
      Map<String, String> oldGflags,
      Map<String, String> newGflags,
      UniverseTaskParams.CommunicationPorts communicationPorts) {
    AnsibleConfigureServers.Params params =
        getAnsibleConfigureServerParams(
            userIntent, node, processType, UpgradeTaskType.GFlags, UpgradeTaskSubType.None);
    params.gflags = newGflags;
    params.gflagsToRemove = GFlagsUtil.getDeletedGFlags(oldGflags, newGflags);
    if (communicationPorts != null) {
      params.communicationPorts = communicationPorts;
      params.overrideNodePorts = true;
    }
    AnsibleConfigureServers task = createTask(AnsibleConfigureServers.class);
    task.initialize(params);
    task.setUserTaskUUID(getUserTaskUUID());
    return task;
  }

  protected void createServerConfFileUpdateTasks(
      UniverseDefinitionTaskParams.UserIntent userIntent,
      List<NodeDetails> nodes,
      Set<ServerType> processTypes,
      UniverseDefinitionTaskParams.Cluster curCluster,
      Collection<UniverseDefinitionTaskParams.Cluster> curClusters,
      UniverseDefinitionTaskParams.Cluster newCluster,
      Collection<UniverseDefinitionTaskParams.Cluster> newClusters) {
    createServerConfFileUpdateTasks(
        userIntent,
        nodes,
        processTypes,
        curCluster,
        curClusters,
        newCluster,
        newClusters,
        null /* communicationPorts */);
  }

  /**
   * Create a task to update server conf files on DB nodes.
   *
   * @param userIntent modified user intent of the current cluster.
   * @param nodes set of nodes on which the file needs to be updated.
   * @param processTypes set of processes whose conf files need to be updated.
   * @param curCluster current cluster.
   * @param curClusters set of current clusters.
   * @param newCluster updated new cluster.
   * @param newClusters set of updated new clusters.
   * @param communicationPorts new communication ports on DB nodes.
   */
  protected void createServerConfFileUpdateTasks(
      UniverseDefinitionTaskParams.UserIntent userIntent,
      List<NodeDetails> nodes,
      Set<ServerType> processTypes,
      UniverseDefinitionTaskParams.Cluster curCluster,
      Collection<UniverseDefinitionTaskParams.Cluster> curClusters,
      UniverseDefinitionTaskParams.Cluster newCluster,
      Collection<UniverseDefinitionTaskParams.Cluster> newClusters,
      UniverseTaskParams.CommunicationPorts communicationPorts) {
    // If the node list is empty, we don't need to do anything.
    if (nodes.isEmpty()) {
      return;
    }
    String subGroupDescription =
        String.format(
            "AnsibleConfigureServers (%s) for: %s",
            SubTaskGroupType.UpdatingGFlags, taskParams().nodePrefix);
    TaskExecutor.SubTaskGroup subTaskGroup = createSubTaskGroup(subGroupDescription);
    for (NodeDetails node : nodes) {
      ServerType processType = getSingle(processTypes);
      Map<String, String> newGFlags =
          GFlagsUtil.getGFlagsForNode(node, processType, newCluster, newClusters);
      Map<String, String> oldGFlags =
          GFlagsUtil.getGFlagsForNode(node, processType, curCluster, curClusters);
      subTaskGroup.addSubTask(
          getAnsibleConfigureServerTask(
              userIntent, node, processType, oldGFlags, newGFlags, communicationPorts));
    }
    subTaskGroup.setSubTaskGroupType(SubTaskGroupType.UpdatingGFlags);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
  }

  protected void checkForbiddenToOverrideGFlags(
      NodeDetails node,
      UniverseDefinitionTaskParams.UserIntent userIntent,
      Universe universe,
      ServerType processType,
      Map<String, String> newGFlags) {
    AnsibleConfigureServers.Params params =
        getAnsibleConfigureServerParams(
            userIntent, node, processType, UpgradeTaskType.GFlags, UpgradeTaskSubType.None);

    String errorMsg =
        GFlagsUtil.checkForbiddenToOverride(
            node, params, userIntent, universe, newGFlags, confGetter);
    if (errorMsg != null) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          errorMsg
              + ". It is not advised to set these internal gflags. If you want to do it"
              + " forcefully - set runtime config value for "
              + "'yb.gflags.allow_user_override' to 'true'");
    }
  }

  protected ServerType getSingle(Set<ServerType> processTypes) {
    Set<ServerType> filteredServerTypes = new HashSet<>();
    for (ServerType serverType : processTypes) {
      if (!canBeIgnoredServerTypes.contains(serverType)) {
        filteredServerTypes.add(serverType);
      }
    }
    if (filteredServerTypes.size() != 1) {
      throw new IllegalArgumentException("Expected to have single element, got " + processTypes);
    }
    return filteredServerTypes.iterator().next();
  }

  private List<NodeDetails> filterForClusters(List<NodeDetails> nodes) {
    Set<UUID> clusterUUIDs =
        taskParams().clusters.stream().map(c -> c.uuid).collect(Collectors.toSet());
    return nodes.stream()
        .filter(n -> clusterUUIDs.contains(n.placementUuid))
        .collect(Collectors.toList());
  }

  protected MastersAndTservers fetchNodesForClustersInParams() {
    Universe universe = getUniverse();
    return new MastersAndTservers(
        filterForClusters(fetchMasterNodes(universe, taskParams().upgradeOption)),
        filterForClusters(fetchTServerNodes(universe, taskParams().upgradeOption)));
  }

  public LinkedHashSet<NodeDetails> fetchNodesForCluster() {
    return toOrderedSet(fetchNodesForClustersInParams().asPair());
  }

  public LinkedHashSet<NodeDetails> fetchAllNodes(UpgradeOption upgradeOption) {
    return toOrderedSet(fetchNodes(upgradeOption).asPair());
  }

  protected MastersAndTservers fetchNodes(UpgradeOption upgradeOption) {
    return new MastersAndTservers(
        fetchMasterNodes(upgradeOption), fetchTServerNodes(upgradeOption));
  }

  public List<NodeDetails> fetchMasterNodes(UpgradeOption upgradeOption) {
    return fetchMasterNodes(getUniverse(), upgradeOption);
  }

  private List<NodeDetails> fetchMasterNodes(Universe universe, UpgradeOption upgradeOption) {
    List<NodeDetails> masterNodes = universe.getMasters();
    if (upgradeOption == UpgradeOption.ROLLING_UPGRADE) {
      final String leaderMasterAddress = universe.getMasterLeaderHostText();
      return sortMastersInRestartOrder(universe, leaderMasterAddress, masterNodes);
    }
    return masterNodes;
  }

  public List<NodeDetails> fetchTServerNodes(UpgradeOption upgradeOption) {
    return fetchTServerNodes(getUniverse(), upgradeOption);
  }

  private List<NodeDetails> fetchTServerNodes(Universe universe, UpgradeOption upgradeOption) {
    List<NodeDetails> tServerNodes = universe.getTServers();
    if (upgradeOption == UpgradeOption.ROLLING_UPGRADE) {
      return sortTServersInRestartOrder(universe, tServerNodes);
    }
    return tServerNodes;
  }

  // Find the master leader and move it to the end of the list.
  public static List<NodeDetails> sortMastersInRestartOrder(
      Universe universe, String leaderMasterAddress, List<NodeDetails> nodes) {
    if (nodes.isEmpty()) {
      return nodes;
    }
    List<UUID> azs = sortAZs(universe.getUniverseDetails().getPrimaryCluster(), universe);
    NodeDetails leader =
        nodes.stream()
            .filter(n -> leaderMasterAddress.equals(n.cloudInfo.private_ip))
            .findFirst()
            .orElse(null);
    if (leader != null) {
      azs.remove(leader.azUuid);
      azs.add(leader.azUuid); // Adding at last position
    }
    return nodes.stream()
        .sorted(
            Comparator.<NodeDetails, Boolean>comparing(node -> node.state == NodeState.Live)
                .thenComparing(node -> Objects.equals(node, leader))
                .thenComparing(node -> azs.indexOf(node.azUuid))
                .thenComparing(NodeDetails::getNodeIdx))
        .collect(Collectors.toList());
  }

  protected static List<UUID> sortAZs(
      UniverseDefinitionTaskParams.Cluster cluster, Universe universe) {
    List<UUID> result = new ArrayList<>();
    Map<UUID, Integer> indexByUUID = new HashMap<>();
    universe.getNodesInCluster(cluster.uuid).stream()
        .sorted(Comparator.comparing(NodeDetails::getNodeIdx))
        .forEach(n -> indexByUUID.putIfAbsent(n.getAzUuid(), n.getNodeIdx()));

    cluster
        .getOverallPlacement()
        .azStream()
        .sorted(
            Comparator.<PlacementAZ, Boolean>comparing(az -> !az.isAffinitized)
                .thenComparing(az -> az.numNodesInAZ)
                // To keep predictability in tests, we sort zones by the order of nodes in universe.
                .thenComparing(az -> indexByUUID.getOrDefault(az.uuid, Integer.MAX_VALUE))
                .thenComparing(az -> az.uuid))
        .forEach(az -> result.add(az.uuid));
    return result;
  }

  // Find the master leader and move it to the end of the list.
  public static List<NodeDetails> sortTServersInRestartOrder(
      Universe universe, List<NodeDetails> nodes) {
    if (nodes.isEmpty()) {
      return nodes;
    }
    UUID primaryClusterUuid = universe.getUniverseDetails().getPrimaryCluster().uuid;
    Map<UUID, List<UUID>> sortedAZsByCluster = new HashMap<>();
    sortedAZsByCluster.put(
        primaryClusterUuid, sortAZs(universe.getUniverseDetails().getPrimaryCluster(), universe));
    for (UniverseDefinitionTaskParams.Cluster cl :
        universe.getUniverseDetails().getReadOnlyClusters()) {
      sortedAZsByCluster.put(cl.uuid, sortAZs(cl, universe));
    }
    return nodes.stream()
        .sorted(
            Comparator.<NodeDetails, Boolean>comparing(
                    // Fully upgrade primary cluster first
                    node -> !node.placementUuid.equals(primaryClusterUuid))
                .thenComparing(node -> node.state == NodeState.Live)
                .thenComparing(
                    node -> {
                      Integer azIdx =
                          sortedAZsByCluster.get(node.placementUuid).indexOf(node.azUuid);
                      return azIdx < 0 ? Integer.MAX_VALUE : azIdx;
                    })
                .thenComparing(NodeDetails::getNodeIdx))
        .collect(Collectors.toList());
  }

  // Get the TriggerType for the given situation and trigger the hooks
  private void createHookTriggerTasks(
      Collection<NodeDetails> nodes, boolean isPre, boolean isRolling) {
    String triggerName = getHookTriggerName(isPre, isRolling);
    Optional<TriggerType> optTrigger = TriggerType.maybeResolve(triggerName);
    if (optTrigger.isPresent())
      HookInserter.addHookTrigger(optTrigger.get(), this, taskParams(), nodes);
  }

  protected String getHookTriggerName(boolean isPre, boolean isRolling) {
    String className = getClassNameForHooks();
    String triggerName = (isPre ? "Pre" : "Post") + className;
    if (isRolling) triggerName += "NodeUpgrade";
    return triggerName;
  }

  protected String getClassNameForHooks() {
    String className = this.getClass().getSimpleName();
    if (this.getClass().equals(SoftwareUpgradeYB.class)) {
      // use same hook for new upgrade task which was added for old upgrade task.
      className = SoftwareUpgrade.class.getSimpleName();
    }
    return className;
  }

  /**
   * For a retry case, the node could be already stopped by the original task. In that case, the
   * node agent will be unreachable and AnsibleClusterServerCtl will fail. So we need to ignore stop
   * errors if upgrade could stop the node.
   *
   * @param nodeDetails
   * @return
   */
  protected boolean isIgnoreStopError(UpgradeContext upgradeContext, NodeDetails nodeDetails) {
    return !isFirstTry() && upgradeContext.nodesAreStopped && nodeDetails.state != NodeState.Live;
  }

  /**
   * Clusters used as the "old" side of gflag diffs and conf rewrites, in universe order. Forward
   * tasks use the universe's own. A rollback uses the failed task's target instead (see {@link
   * #getFailedTaskTargetGFlagsClusters}), so nodes the failed task already updated are rewritten
   * back, and the flags it added are removed from their conf.
   */
  protected Map<UUID, UniverseDefinitionTaskParams.Cluster> getGFlagsBaselineClusters(
      Universe universe) {
    Map<UUID, UniverseDefinitionTaskParams.Cluster> clusters = new LinkedHashMap<>();
    universe.getUniverseDetails().clusters.forEach(c -> clusters.put(c.uuid, c));
    return clusters;
  }

  /** The universe's clusters, each with the gflags of the failed task's checkpoint target. */
  protected static Map<UUID, UniverseDefinitionTaskParams.Cluster>
      getFailedTaskTargetGFlagsClusters(Universe universe) {
    StateTransitionDetails details = universe.getStateTransitionDetails();
    if (details == null) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          "Cannot roll back: state_transition_details is missing (no delta was captured on"
              + " freeze)");
    }
    UniverseDefinitionTaskParams target = details.getTargetUniverseDetails();
    Map<UUID, UniverseDefinitionTaskParams.Cluster> baseline = new LinkedHashMap<>();
    for (UniverseDefinitionTaskParams.Cluster current : universe.getUniverseDetails().clusters) {
      UniverseDefinitionTaskParams.Cluster cluster =
          new UniverseDefinitionTaskParams.Cluster(current.clusterType, current.userIntent.clone());
      cluster.uuid = current.uuid;
      UniverseDefinitionTaskParams.Cluster targetCluster = target.getClusterByUuid(current.uuid);
      if (targetCluster != null) {
        copyGFlags(targetCluster, cluster);
      }
      baseline.put(cluster.uuid, cluster);
    }
    return baseline;
  }

  /**
   * Copies every gflags field of the cluster intent. The legacy top-level maps are params fields,
   * not cluster fields, so a task that takes them must copy them into its checkpoint target itself.
   */
  protected static void copyGFlags(
      UniverseDefinitionTaskParams.Cluster from, UniverseDefinitionTaskParams.Cluster to) {
    to.userIntent.specificGFlags = from.userIntent.specificGFlags;
    to.userIntent.masterGFlags = from.userIntent.masterGFlags;
    to.userIntent.tserverGFlags = from.userIntent.tserverGFlags;
  }

  @Value
  @Builder
  public static class UpgradeContext {
    boolean reconfigureMaster;
    boolean runBeforeStopping;
    boolean processInactiveMaster;
    @Builder.Default boolean nodesAreStopped = false; // Whether nodes are phisically stopped.
    @Builder.Default boolean processTServersFirst = false;
    // This is transient universe state to keep track of changes already applied
    // (as actual universe in DB is usually updated at the end of task).
    Universe targetUniverseState;
    @Builder.Default boolean skipStartingProcesses = false;
    String targetSoftwareVersion;
    Consumer<NodeDetails> preAction;
    Consumer<NodeDetails> postAction;
    YsqlMajorVersionUpgradeState ysqlMajorVersionUpgradeState;
    UUID rootCAUUID;
    @Builder.Default boolean useExistingServerCert = false;
    Boolean useYBDBInbuiltYbc;
    @Builder.Default boolean reconcilePgDataOwnershipToRoot = false;
  }
}
