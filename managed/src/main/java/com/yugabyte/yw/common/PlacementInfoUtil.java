// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common;

import static com.yugabyte.yw.commissioner.tasks.UniverseDefinitionTaskBase.getNodesInCluster;
import static com.yugabyte.yw.forms.UniverseDefinitionTaskParams.ClusterType.PRIMARY;
import static com.yugabyte.yw.models.helpers.NodeDetails.NodeState.ToBeAdded;
import static play.mvc.Http.Status.BAD_REQUEST;
import static play.mvc.Http.Status.INTERNAL_SERVER_ERROR;

import com.datastax.oss.driver.shaded.guava.common.collect.Sets;
import com.google.common.annotations.VisibleForTesting;
import com.google.common.base.Joiner;
import com.google.common.collect.ArrayListMultimap;
import com.google.common.collect.ImmutableList;
import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.commissioner.tasks.UniverseTaskBase.ServerType;
import com.yugabyte.yw.commissioner.tasks.subtasks.UpdatePlacementInfo;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.inject.StaticInjectorHolder;
import com.yugabyte.yw.common.utils.Pair;
import com.yugabyte.yw.controllers.handlers.UniverseCRUDHandler;
import com.yugabyte.yw.forms.UniverseConfigureTaskParams;
import com.yugabyte.yw.forms.UniverseConfigureTaskParams.ClusterOperationType;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.ClusterType;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.models.AvailabilityZone;
import com.yugabyte.yw.models.NodeInstance;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Region;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.CloudSpecificInfo;
import com.yugabyte.yw.models.helpers.DeviceInfo;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.NodeDetails.NodeState;
import com.yugabyte.yw.models.helpers.PlacementInfo;
import com.yugabyte.yw.models.helpers.PlacementInfo.PlacementAZ;
import com.yugabyte.yw.models.helpers.PlacementInfo.PlacementCloud;
import com.yugabyte.yw.models.helpers.PlacementInfo.PlacementRegion;
import java.util.ArrayList;
import java.util.Collection;
import java.util.Collections;
import java.util.Comparator;
import java.util.HashMap;
import java.util.HashSet;
import java.util.Iterator;
import java.util.LinkedHashMap;
import java.util.LinkedHashSet;
import java.util.LinkedList;
import java.util.List;
import java.util.Map;
import java.util.Map.Entry;
import java.util.Objects;
import java.util.Optional;
import java.util.Queue;
import java.util.Set;
import java.util.SortedSet;
import java.util.TreeSet;
import java.util.UUID;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.function.Consumer;
import java.util.function.Function;
import java.util.function.Predicate;
import java.util.stream.Collectors;
import javax.annotation.Nullable;
import javax.validation.constraints.NotNull;
import lombok.AllArgsConstructor;
import lombok.Data;
import lombok.NonNull;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.collections4.CollectionUtils;
import org.apache.commons.lang3.StringUtils;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;

@Slf4j
public class PlacementInfoUtil {
  public static final Logger LOG = LoggerFactory.getLogger(PlacementInfoUtil.class);

  private static final ImmutableList<Integer> BASE_PRIMARY_SUPPORTED_RFS =
      ImmutableList.of(1, 3, 5, 7);

  /**
   * Method to check whether the affinitized leaders info changed between the old and new
   * placements. If an AZ is present in the new placement but not the old or vice versa, returns
   * false.
   *
   * @param oldPlacementInfo Placement for the previous state of the Cluster.
   * @param newPlacementInfo Desired placement for the Cluster.
   * @return True if the affinitized leader info has changed and there are no new AZs, else false.
   */
  public static boolean didAffinitizedLeadersChange(
      PlacementInfo oldPlacementInfo, PlacementInfo newPlacementInfo) {
    if (oldPlacementInfo == null || newPlacementInfo == null) {
      return false;
    }

    // Map between the old placement's AZs and the affinitized leader info.
    Map<UUID, Boolean> oldAZMap = new HashMap<>();
    oldPlacementInfo.azStream().forEach(oldAZ -> oldAZMap.put(oldAZ.uuid, oldAZ.isAffinitized));

    for (PlacementCloud newCloud : newPlacementInfo.cloudList) {
      for (PlacementRegion newRegion : newCloud.regionList) {
        for (PlacementAZ newAZ : newRegion.azList) {
          if (!oldAZMap.containsKey(newAZ.uuid)) {
            return false;
          }
          if (oldAZMap.get(newAZ.uuid) != newAZ.isAffinitized) {
            // affinitized leader info has changed, return true.
            return true;
          }
        }
      }
    }

    // No affinitized leader info has changed, return false.
    return false;
  }

  public static boolean areReplicasChanged(
      PlacementInfo oldPlacementInfo, PlacementInfo newPlacementInfo) {
    if (oldPlacementInfo == null || newPlacementInfo == null) {
      return false;
    }
    Map<UUID, Integer> replicaCountOld = new HashMap<>();
    oldPlacementInfo
        .azStream()
        .filter(az -> az.numNodesInAZ > 0) // Counting only non-empty zones.
        .forEach(az -> replicaCountOld.put(az.uuid, az.replicationFactor));
    Map<UUID, Integer> replicaCountNew = new HashMap<>();
    newPlacementInfo
        .azStream()
        .filter(az -> az.numNodesInAZ > 0) // Counting only non-empty zones.
        .forEach(az -> replicaCountNew.put(az.uuid, az.replicationFactor));
    return !replicaCountOld.equals(replicaCountNew);
  }

  /**
   * Validates that leader priorities form positive contiguous sequence.
   *
   * @param placementInfo
   */
  public static void validatePriority(PlacementInfo placementInfo) {
    SortedSet<Integer> set = new TreeSet<>();
    placementInfo.azStream().forEach(az -> set.add(az.leaderPreference));
    if (set.first() < 0) {
      throw new PlatformServiceException(BAD_REQUEST, "Expect priorities start from 0");
    }
    Integer prev = null;
    for (Integer val : set) {
      if (prev != null && val - prev > 1) {
        throw new PlatformServiceException(
            BAD_REQUEST, "Found a gap between priorities: between" + prev + " and " + val);
      }
      prev = val;
    }
  }

  /**
   * Returns the PlacementAZ object with the specified UUID if exists in the provided PlacementInfo,
   * else null.
   *
   * @param placementInfo PlacementInfo object to look through for the desired PlacementAZ.
   * @param azUUID UUID of the PlacementAZ to look for.
   * @return The specified PlacementAZ if it exists, else null.
   */
  @VisibleForTesting
  static PlacementAZ findPlacementAzByUuid(PlacementInfo placementInfo, UUID azUUID) {
    return placementInfo.azStream().filter(az -> az.uuid.equals(azUUID)).findFirst().orElse(null);
  }

  // Assumes that there is only single provider across all nodes in a given set.
  private static UUID getProviderUUID(Collection<NodeDetails> nodes, UUID placementUuid) {
    if (nodes == null || nodes.isEmpty()) {
      return null;
    }
    NodeDetails node =
        nodes.stream().filter(n -> n.isInPlacement(placementUuid)).findFirst().orElse(null);

    return (node == null)
        ? null
        : AvailabilityZone.get(node.azUuid).getRegion().getProvider().getUuid();
  }

  /**
   * Checking if current fault tolerance is ok, given current regions/azs. Too many azs is
   * considered as bad (unless allowGeopartitioning is true)
   *
   * @param cluster
   * @param allowGeopartitioning
   * @return
   */
  static boolean checkFaultToleranceCorrect(Cluster cluster, boolean allowGeopartitioning) {
    Map<UUID, PlacementRegion> regionsMap =
        cluster.placementInfo.cloudList.get(0).regionList.stream()
            .collect(Collectors.toMap(r -> r.uuid, r -> r));
    int regionsCount = regionsMap.size();
    int intentRegionsCount = (int) cluster.userIntent.regionList.stream().distinct().count();

    int zonesCount = (int) cluster.placementInfo.azStream().count();
    int rf = cluster.userIntent.replicationFactor;
    if (regionsCount >= rf) {
      // This means that zonesCount >= rf (zoneCount always >= regionCount).
      if (zonesCount > rf) {
        if (!allowGeopartitioning) {
          LOG.debug("Too many zones: {}, should have {}", zonesCount, rf);
        }
        return allowGeopartitioning;
      }
      return true;
    } else { // Not enough regions.
      if (intentRegionsCount > regionsCount) {
        LOG.debug("Too few regions: {} but could have {}", regionsCount, intentRegionsCount);
        // Can have more regions.
        return false;
      }
      if (zonesCount > rf) {
        return allowGeopartitioning;
      }
      if (zonesCount < rf) {
        int maxPossibleZones = 0;
        for (UUID regionUuid : cluster.userIntent.regionList) {
          maxPossibleZones += getAvailabilityZonesByRegion(regionUuid, cluster.userIntent).size();
        }
        // Can have more zones.
        if (maxPossibleZones > zonesCount) {
          LOG.debug("Too few zones: {}, could have {}", zonesCount, Math.min(maxPossibleZones, rf));
        }
        return maxPossibleZones <= zonesCount;
      }
      return true;
    }
  }

  private static List<AvailabilityZone> getAvailabilityZonesByRegion(
      UUID regionUuid, UserIntent userIntent) {
    List<AvailabilityZone> zones = AvailabilityZone.getAZsForRegion(regionUuid);
    if (zones.isEmpty()) {
      return zones;
    }
    Provider provider = zones.get(0).getProvider();
    // Filter out zones which doesn't have enough nodes.
    if (provider.getCloudCode() == CloudType.onprem) {
      zones =
          zones.stream()
              .filter(
                  az -> {
                    String instanceType = userIntent.getInstanceType(az.getUuid());
                    return NodeInstance.listByZone(az.getUuid(), instanceType).size() > 0;
                  })
              .collect(Collectors.toList());
    }
    return zones;
  }

  public static int getNodeCountInPlacement(PlacementInfo placementInfo) {
    return sumByAZs(placementInfo, az -> az.numNodesInAZ);
  }

  // Helper API to catch duplicated node names in the given set of nodes.
  public static void ensureUniqueNodeNames(Collection<NodeDetails> nodes) throws RuntimeException {
    boolean foundDups = false;
    Set<String> nodeNames = new HashSet<>();

    for (NodeDetails node : nodes) {
      if (nodeNames.contains(node.nodeName)) {
        LOG.error("Duplicate nodeName {}.", node.nodeName);
        foundDups = true;
      } else {
        nodeNames.add(node.nodeName);
      }
    }

    if (foundDups) {
      throw new RuntimeException("Found duplicated node names, error info in logs just above.");
    }
  }

  // Helper API to order the read-only clusters for naming purposes.
  public static void populateClusterIndices(UniverseDefinitionTaskParams taskParams) {
    for (Cluster cluster : taskParams.getReadOnlyClusters()) {
      if (cluster.index == 0) {
        // The cluster index isn't set, which means its a new cluster, set the cluster
        // index and increment the global max.
        cluster.index = taskParams.nextClusterIndex++;
      }
    }
  }

  /**
   * Helper API to set some of the non user supplied information in task params.
   *
   * @param taskParams : Universe task params.
   * @param customerId : Current customer's id.
   * @param placementUuid : UUID of the cluster user is working on.
   */
  public static void updateUniverseDefinition(
      UniverseConfigureTaskParams taskParams, Long customerId, UUID placementUuid) {
    updateUniverseDefinition(
        taskParams, getUniverseForParams(taskParams), customerId, placementUuid);
  }

  /**
   * Helper API to set some of the non user supplied information in task params.
   *
   * @param taskParams : Universe task params.
   * @param universe : Universe to config
   * @param customerId : Current customer's id.
   * @param placementUuid : UUID of the cluster user is working on.
   */
  public static void updateUniverseDefinition(
      UniverseConfigureTaskParams taskParams,
      @Nullable Universe universe,
      Long customerId,
      UUID placementUuid) {
    updateUniverseDefinition(
        taskParams,
        universe,
        customerId,
        placementUuid,
        taskParams.clusterOperation,
        taskParams.allowGeoPartitioning,
        taskParams.newUI);
  }

  public static Universe getUniverseForParams(UniverseDefinitionTaskParams taskParams) {
    if (taskParams.getUniverseUUID() != null) {
      return Universe.maybeGet(taskParams.getUniverseUUID())
          .orElseGet(
              () -> {
                LOG.info(
                    "Universe with UUID {} not found, configuring new universe.",
                    taskParams.getUniverseUUID());
                return null;
              });
    }
    return null;
  }

  @VisibleForTesting
  public static void updateUniverseDefinition(
      UniverseDefinitionTaskParams taskParams,
      Long customerId,
      UUID placementUuid,
      ClusterOperationType clusterOpType) {
    updateUniverseDefinition(
        taskParams,
        getUniverseForParams(taskParams),
        customerId,
        placementUuid,
        clusterOpType,
        false /* allowGeoPartitioning */,
        !CollectionUtils.isEmpty(taskParams.getPrimaryCluster().getPartitions()) /* isNewUI */);
  }

  static void updateUniverseDefinition(
      UniverseDefinitionTaskParams taskParams,
      @Nullable Universe universe,
      Long customerId,
      UUID placementUuid,
      ClusterOperationType clusterOpType,
      boolean allowGeoPartitioning,
      boolean isNewUI) {

    // Create node details set if needed.
    if (taskParams.nodeDetailsSet == null) {
      taskParams.nodeDetailsSet = new HashSet<>();
    }

    if (taskParams.getUniverseUUID() == null) {
      taskParams.setUniverseUUID(UUID.randomUUID());
    }

    updateUniverseDefinition(
        universe,
        taskParams,
        customerId,
        placementUuid,
        clusterOpType,
        allowGeoPartitioning,
        isNewUI);
  }

  public static void updateUniverseDefinitionV2(
      Universe universe,
      UniverseDefinitionTaskParams taskParams,
      UUID placementUuid,
      ClusterOperationType clusterOpType) {
    LOG.info("Start update universe definition V2. ");
    Cluster cluster = taskParams.getClusterByUuid(placementUuid);
    // Removing nodes if it is full move (instance type change, etc)
    Function<NodeDetails, Provider> providerGetter = Util.getProviderGetter(taskParams);
    taskParams.getNodesInCluster(cluster.uuid).stream()
        .forEach(
            node -> {
              Provider provider = providerGetter.apply(node);
              boolean shouldReplaceNode =
                  shouldReplaceNode(node, cluster, provider, taskParams, universe, clusterOpType);
              if (node.state == NodeState.ToBeRemoved) {
                if (!shouldReplaceNode) {
                  NodeDetails addedNode =
                      findNodeInAz(
                          n -> n.state == ToBeAdded && n.isInPlacement(cluster.uuid),
                          taskParams.nodeDetailsSet,
                          node.azUuid,
                          true);
                  NodeState prevState = getNodeState(universe, node.getNodeName());
                  if (addedNode != null && prevState != null) {
                    taskParams.nodeDetailsSet.remove(addedNode);
                    node.state = prevState;
                    LOG.debug("Recovering node [{}] state to {}.", node.cloudInfo, prevState);
                  }
                }
              } else if (shouldReplaceNode) {
                if (universe == null || node.state == ToBeAdded) {
                  // Just removing node.
                  taskParams.nodeDetailsSet.remove(node);
                } else {
                  node.state = NodeState.ToBeRemoved;
                }
              }
            });
    if (cluster.getPartitions() != null) {
      for (UniverseDefinitionTaskParams.PartitionInfo partition : cluster.getPartitions()) {
        PlacementInfoUtil.removeUnusedPlacementAZs(partition.getPlacement());
      }
    } else {
      PlacementInfoUtil.removeUnusedPlacementAZs(cluster.placementInfo);
    }
    verifyPlacement(cluster, taskParams.clusters, taskParams.nodeDetailsSet);
    cluster.placementInfo = cluster.getOverallPlacement();
    cluster.userIntent.numNodes = getNodeCountInPlacement(cluster.placementInfo);
    if (cluster.getPartitions() != null) {
      for (UniverseDefinitionTaskParams.PartitionInfo partition : cluster.getPartitions()) {
        checkAndSetPerAZRF(partition.getPlacement(), partition.getReplicationFactor(), null, false);
      }
      cluster.userIntent.replicationFactor = cluster.getDefaultPartition().getReplicationFactor();
    }

    // STEP 5: Sync nodes with placement info
    configureNodesUsingPlacementInfo(
        cluster, taskParams.nodeDetailsSet, taskParams, universe, clusterOpType);
    applyDedicatedModeChanges(universe, cluster, taskParams);

    LOG.info("Set of nodes after node configure: {}.", taskParams.nodeDetailsSet);
    finalSanityCheckConfigure(cluster, taskParams.getNodesInCluster(cluster.uuid));
  }

  private static void updateUniverseDefinition(
      Universe universe,
      UniverseDefinitionTaskParams taskParams,
      Long customerId,
      UUID placementUuid,
      ClusterOperationType clusterOpType,
      boolean allowGeoPartitioning,
      boolean isNewUI) {
    Cluster cluster = taskParams.getClusterByUuid(placementUuid);
    LOG.info(
        "Start update universe definition: Placement={}, numNodes={}, AZ={} OpType={}.",
        cluster.placementInfo,
        taskParams.nodeDetailsSet.size(),
        taskParams.userAZSelected,
        clusterOpType);

    // STEP 1: Validate
    validateAndInitParams(customerId, taskParams, cluster, clusterOpType, universe);

    if (isNewUI) {
      updateUniverseDefinitionV2(universe, taskParams, placementUuid, clusterOpType);
      return;
    } else if (cluster.isGeoPartitioned()) {
      throw new PlatformServiceException(
          BAD_REQUEST, "Universe is geo partitioned, cannot use old UI");
    }
    UUID defaultRegionUUID = cluster.clusterType == PRIMARY ? getDefaultRegion(taskParams) : null;

    // STEP 2: Reset placement if needed

    // Reset the config and AZ configuration
    if (taskParams.resetAZConfig) {
      // Set this flag to false to avoid continuous resetting of the form
      taskParams.resetAZConfig = false;
      if (clusterOpType.equals(UniverseConfigureTaskParams.ClusterOperationType.EDIT)) {
        UniverseDefinitionTaskParams details = universe.getUniverseDetails();
        // Set AZ and clusters to original values prior to editing
        taskParams.clusters = details.clusters;
        taskParams.nodeDetailsSet = details.nodeDetailsSet;
        return;
      } else if (clusterOpType.equals(UniverseConfigureTaskParams.ClusterOperationType.CREATE)) {
        taskParams.nodeDetailsSet.removeIf(n -> n.isInPlacement(placementUuid));
        cluster.placementInfo = null; // will be initialized later.
        cluster.userIntent.numNodes = cluster.userIntent.replicationFactor;
      }
    }
    boolean keepPlacement =
        taskParams.userAZSelected
            || shouldKeepCurrentPlacement(cluster, taskParams.nodeDetailsSet, universe);

    Set<UUID> removedZones = new HashSet<>();
    int deltaNodesToApplyToPlacement = 0;
    boolean recalculatePlacement = false;
    int intentZoneCount = getTargetZoneCount(cluster, allowGeoPartitioning);
    if (cluster.placementInfo != null) {
      Map<UUID, Integer> azUuidToNumNodes = getAzUuidToNumNodes(taskParams.nodeDetailsSet);
      // If we have added empty zones - it is a case of adding zone at creation time.
      // For that case we should rebalance nodes.
      boolean hasAddedZones =
          cluster
              .placementInfo
              .azStream()
              .filter(az -> az.numNodesInAZ == 0 && !azUuidToNumNodes.containsKey(az.uuid))
              .findFirst()
              .isPresent();
      AtomicInteger delta = new AtomicInteger();
      if (hasAddedZones) {
        LOG.debug("There are added zones, need to rebalance nodes");
        // Setting all the counts to 1.
        cluster
            .placementInfo
            .azStream()
            .forEach(
                az -> {
                  delta.addAndGet(az.numNodesInAZ - 1);
                  az.numNodesInAZ = 1;
                });
        deltaNodesToApplyToPlacement = delta.get();
        LOG.debug("deltaNodesToApplyToPlacement = {}", deltaNodesToApplyToPlacement);
      }

      // This is used to avoid adding removed zones again if regenerating placement.
      removedZones = removeUnusedPlacementAZs(cluster.placementInfo);
      removeUnusedRegions(cluster.placementInfo, cluster.userIntent.regionList);
      UUID nodeProvider = getProviderUUID(taskParams.nodeDetailsSet, cluster.uuid);
      UUID placementProvider = cluster.placementInfo.cloudList.get(0).uuid;
      boolean providerChanged =
          nodeProvider != null && !Objects.equals(placementProvider, nodeProvider);
      if ((!keepPlacement && !checkFaultToleranceCorrect(cluster, allowGeoPartitioning))
          || providerChanged) {
        recalculatePlacement = true;
      }
    }
    // STEP 3: Remove nodes.
    // Removing unnecessary nodes (full/part move or dedicated switch)
    Function<NodeDetails, Provider> providerGetter = Util.getProviderGetter(taskParams);
    taskParams.getNodesInCluster(cluster.uuid).stream()
        .forEach(
            node -> {
              Provider provider = providerGetter.apply(node);
              boolean shouldReplaceNode =
                  shouldReplaceNode(node, cluster, provider, taskParams, universe, clusterOpType);
              if (node.state == NodeState.ToBeRemoved) {
                if (!shouldReplaceNode) {
                  NodeDetails addedNode =
                      findNodeInAz(
                          n -> n.state == ToBeAdded && n.isInPlacement(cluster.uuid),
                          taskParams.nodeDetailsSet,
                          node.azUuid,
                          true);
                  NodeState prevState = getNodeState(universe, node.getNodeName());
                  if (addedNode != null && prevState != null) {
                    taskParams.nodeDetailsSet.remove(addedNode);
                    node.state = prevState;
                    LOG.debug("Recovering node [{}] state to {}.", node.cloudInfo, prevState);
                  }
                }
              } else if (shouldReplaceNode) {
                if (universe == null || node.state == ToBeAdded) {
                  // Just removing node.
                  taskParams.nodeDetailsSet.remove(node);
                } else {
                  node.state = NodeState.ToBeRemoved;
                }
              }
            });

    // STEP 4: Modify or generate placement info.
    // Assure node count is not less than rf.
    cluster.userIntent.numNodes =
        Math.max(cluster.userIntent.replicationFactor, cluster.userIntent.numNodes);

    // Modifying placementInfo if needed.
    if (cluster.placementInfo == null || recalculatePlacement) {
      if (clusterOpType == ClusterOperationType.CREATE) {
        int intentZones = cluster.userIntent.replicationFactor;
        int intentRegionsCount = (int) cluster.userIntent.regionList.stream().distinct().count();
        RuntimeConfGetter confGetter =
            StaticInjectorHolder.injector().instanceOf(RuntimeConfGetter.class);
        CloudType cloudType = cluster.userIntent.providerType;

        if (confGetter.getGlobalConf(GlobalConfKeys.useSingleZone)
            && intentRegionsCount == 1
            && !(cloudType == CloudType.onprem || cloudType == CloudType.kubernetes)) {
          intentZones = 1;
        }
        List<NodeDetails> otherClustersNodes =
            taskParams.nodeDetailsSet.stream()
                .filter(n -> !Objects.equals(n.placementUuid, cluster.uuid))
                .collect(Collectors.toList());
        cluster.placementInfo =
            getPlacementInfo(
                cluster.clusterType,
                cluster.userIntent,
                intentZones,
                defaultRegionUUID,
                removedZones,
                new AvailableNodeTracker(cluster.uuid, taskParams.clusters, otherClustersNodes));
        LOG.debug("Generated new placement {}", cluster.placementInfo);
      } else {
        modifyCurrentPlacement(
            cluster, intentZoneCount, removedZones, taskParams.clusters, taskParams.nodeDetailsSet);
        LOG.debug("Modified current placement {}", cluster.placementInfo);
      }
    }

    // userAZSelected means user provided placement info -> so considering placement as a point of
    // truth. Otherwise - need to update placement according to the difference in number of nodes.
    if (!taskParams.userAZSelected) {
      deltaNodesToApplyToPlacement =
          cluster.userIntent.numNodes
              - getNodeCountInPlacement(cluster.placementInfo)
              - deltaNodesToApplyToPlacement;
    }

    if (deltaNodesToApplyToPlacement != 0) {
      AvailableNodeTracker availableNodeTracker =
          new AvailableNodeTracker(cluster.uuid, taskParams.clusters, taskParams.nodeDetailsSet);
      // For some az's we could have more occupied nodes than needed by placement.
      availableNodeTracker.markExcessiveAsFree(cluster.placementInfo);
      applyDeltaNodes(
          deltaNodesToApplyToPlacement,
          cluster.placementInfo,
          cluster.userIntent,
          availableNodeTracker,
          allowGeoPartitioning);
    }

    verifyPlacement(cluster, taskParams.clusters, taskParams.nodeDetailsSet);
    removeUnusedPlacementAZs(cluster.placementInfo);
    cluster.userIntent.numNodes = getNodeCountInPlacement(cluster.placementInfo);

    // Support old UI for universes saved through new UI but not geo-partitioned.
    // For geo-partitioned case the exception is already thrown.
    if (cluster.getPartitions() != null && cluster.getPartitions().size() == 1) {
      UniverseDefinitionTaskParams.PartitionInfo partitionInfo = cluster.getPartitions().get(0);
      partitionInfo.setPlacement(cluster.placementInfo);
      partitionInfo.setReplicationFactor(cluster.userIntent.replicationFactor);
    }

    // STEP 5: Sync nodes with placement info
    configureNodesUsingPlacementInfo(
        cluster, taskParams.nodeDetailsSet, taskParams, universe, clusterOpType);
    applyDedicatedModeChanges(universe, cluster, taskParams);

    LOG.info("Set of nodes after node configure: {}.", taskParams.nodeDetailsSet);
    if (clusterOpType == ClusterOperationType.CREATE) {
      setPerAZRF(cluster.placementInfo, cluster.userIntent.replicationFactor, defaultRegionUUID);
    } else {
      checkAndSetPerAZRF(
          cluster.placementInfo, cluster.userIntent.replicationFactor, defaultRegionUUID, false);
    }
    LOG.info("Final Placement info: {}.", cluster.placementInfo);

    finalSanityCheckConfigure(cluster, taskParams.getNodesInCluster(cluster.uuid));
  }

  private static int getTargetZoneCount(Cluster cluster, boolean allowGeopartitioning) {
    int rf = cluster.userIntent.replicationFactor;
    if (cluster.placementInfo == null) {
      return rf;
    }
    int result = (int) cluster.placementInfo.azStream().count();
    if (result > rf && !allowGeopartitioning) {
      return rf;
    }
    return Math.max(rf, result);
  }

  public static Set<UUID> findNewlyAddedAZs(PlacementInfo newPi, PlacementInfo savedPi) {
    return Sets.difference(newPi.getAllAZUUIDs(), savedPi.getAllAZUUIDs());
  }

  public static Set<UUID> findRetainedAZs(PlacementInfo newPi, PlacementInfo savedPi) {
    return Sets.intersection(newPi.getAllAZUUIDs(), savedPi.getAllAZUUIDs());
  }

  /**
   * Modify cluster's placementInfo stsIndex perAZ for K8s full move case.
   *
   * @param cluster
   * @param nodeDetailsSet
   */
  public static void applyK8sStsIndexIncrement(Cluster cluster, Set<NodeDetails> nodeDetailsSet) {
    if (Util.isKubernetesBased(cluster)) {
      cluster
          .placementInfo
          .azStream()
          .forEach(
              pAz -> {
                List<NodeDetails> toBeAddedNodes =
                    nodeDetailsSet.stream()
                        .filter(
                            nD ->
                                nD.getAzUuid().equals(pAz.uuid) && nD.state == NodeState.ToBeAdded)
                        .collect(Collectors.toList());
                boolean toBeAddedMasters =
                    toBeAddedNodes.stream().filter(nD -> nD.isMaster).findAny().isPresent();
                boolean toBeAddedTservers =
                    toBeAddedNodes.stream().filter(nD -> nD.isTserver).findAny().isPresent();
                List<NodeDetails> toBeDeletedNodes =
                    nodeDetailsSet.stream()
                        .filter(
                            nD ->
                                nD.getAzUuid().equals(pAz.uuid)
                                    && nD.state == NodeState.ToBeRemoved)
                        .collect(Collectors.toList());
                boolean toBeDeletedMasters =
                    toBeDeletedNodes.stream().filter(nD -> nD.isMaster).findAny().isPresent();
                boolean toBeDeletedTservers =
                    toBeDeletedNodes.stream().filter(nD -> nD.isTserver).findAny().isPresent();

                if (toBeAddedMasters && toBeDeletedMasters) {
                  pAz.masterStsIndex = pAz.masterStsIndex > 8 ? 0 : pAz.masterStsIndex + 1;
                }
                if (toBeAddedTservers && toBeDeletedTservers) {
                  pAz.tsStsIndex = pAz.tsStsIndex > 8 ? 0 : pAz.tsStsIndex + 1;
                }
              });
      // The per-partition placements are the source of truth for getOverallPlacement(), which is
      // used to compute master addresses and pod names (e.g. during a K8s full move). Propagate the
      // updated statefulset indices from the cluster placement into every partition placement, so
      // they don't retain stale indices and generate incorrect master addresses.
      syncK8sStsIndicesToPartitions(cluster);
    }
  }

  /**
   * Copies the master/tserver statefulset indices from the cluster's placementInfo into each
   * partition's placement. AZs are disjoint across partitions, so each AZ maps to exactly one
   * partition placement entry. This keeps getOverallPlacement() (rebuilt from partitions) in sync
   * with the incremented cluster placement.
   *
   * @param cluster the cluster whose partition placements should be synced
   */
  public static void syncK8sStsIndicesToPartitions(Cluster cluster) {
    if (cluster.placementInfo == null || CollectionUtils.isEmpty(cluster.getPartitions())) {
      return;
    }
    for (UniverseDefinitionTaskParams.PartitionInfo partition : cluster.getPartitions()) {
      PlacementInfo partitionPlacement = partition.getPlacement();
      if (partitionPlacement == null) {
        continue;
      }
      partitionPlacement
          .azStream()
          .forEach(
              partAz -> {
                PlacementAZ clusterAz = cluster.placementInfo.findByAZUUID(partAz.uuid);
                if (clusterAz != null) {
                  partAz.masterStsIndex = clusterAz.masterStsIndex;
                  partAz.tsStsIndex = clusterAz.tsStsIndex;
                }
              });
    }
  }

  /**
   * Determines whether we should replace particular node (either because of new instance type or
   * new device specification). Note that this logic ignores the possibility of smart resize,
   * because smart resize is handled separately.
   *
   * @param node
   * @param cluster modified cluster
   * @param provider Provider for current node
   * @param taskParams task params from request
   * @param universe current universe state
   * @param clusterOpType cluster operation being performed
   * @return {@code true} if node should be replaced
   */
  private static boolean shouldReplaceNode(
      NodeDetails node,
      Cluster cluster,
      Provider provider,
      UniverseDefinitionTaskParams taskParams,
      Universe universe,
      ClusterOperationType clusterOpType) {
    if (provider == null) {
      return true;
    }
    if (!Objects.equals(
            node.cloudInfo.instance_type, cluster.userIntent.getInstanceTypeForNode(node))
        && !(provider.getCloudCode() == CloudType.kubernetes)) {
      return true;
    }
    if (!cluster.userIntent.dedicatedNodes
        && node.isMaster
        && node.dedicatedTo == ServerType.MASTER) {
      return true;
    }
    if (clusterOpType == UniverseConfigureTaskParams.ClusterOperationType.EDIT) {
      Cluster currentCluster = universe.getUniverseDetails().getClusterByUuid(cluster.uuid);
      DeviceInfo newDeviceInfo = cluster.userIntent.evaluateDeviceInfoForNode(node);
      DeviceInfo currentDeviceInfo = currentCluster.userIntent.evaluateDeviceInfoForNode(node);
      if (!Objects.equals(newDeviceInfo, currentDeviceInfo)
          && newDeviceInfo != null
          && !(provider.getCloudCode() == CloudType.kubernetes
              && currentDeviceInfo.onlyVolumeSizeChanged(newDeviceInfo))) {
        LOG.debug("Device info has changed from {} to {}", currentDeviceInfo, newDeviceInfo);
        return true;
      }
      if (UniverseCRUDHandler.areNodeSettingsChanged(
          taskParams, universe, cluster, currentCluster, provider)) {
        return true;
      }
    }
    return false;
  }

  /**
   * Checks whether user modified something that should affect placement.
   *
   * @param cluster modified cluster
   * @param nodeDetailsSet current nodes
   * @param universe current universe state
   * @return
   */
  private static boolean shouldKeepCurrentPlacement(
      Cluster cluster, Set<NodeDetails> nodeDetailsSet, @Nullable Universe universe) {
    if (CollectionUtils.isEmpty(nodeDetailsSet) || cluster.placementInfo == null) {
      return false;
    }
    Set<NodeDetails> nodesInCluster = getNodesInCluster(cluster.uuid, nodeDetailsSet);
    // Checking all the fields that should affect placement.
    Map<UUID, Integer> mapFromNodes = getAzUuidToNumNodes(nodesInCluster, true);
    Map<UUID, Integer> mapFromDetails = getAzUuidToNumNodes(cluster.placementInfo);
    if (!mapFromDetails.equals(mapFromNodes)) {
      return false;
    }
    Set<UUID> nodeRegionSet = getAllRegionUUIDs(nodesInCluster);
    if (!Objects.equals(nodeRegionSet, new HashSet<>(cluster.userIntent.regionList))) {
      return false;
    }
    int currentRF = sumByAZs(cluster.placementInfo, az -> az.replicationFactor);
    if (currentRF != cluster.userIntent.replicationFactor) {
      return false;
    }
    if (universe != null) {
      Cluster oldCluster = universe.getCluster(cluster.uuid);
      if (oldCluster != null
          && !Objects.equals(
              cluster.userIntent.preferredRegion, oldCluster.userIntent.preferredRegion)) {
        return false;
      }
    }
    return true;
  }

  private static Set<UUID> getAllRegionUUIDs(Collection<NodeDetails> nodes) {
    Map<UUID, AvailabilityZone> azMap = new HashMap<>();
    return nodes.stream()
        .map(
            n ->
                azMap.computeIfAbsent(n.azUuid, azUuid -> AvailabilityZone.getOrBadRequest(azUuid)))
        .map(az -> az.getRegion().getUuid())
        .collect(Collectors.toSet());
  }

  /**
   * For the case of onprem provider we need to verify if each zone has enough nodes.
   *
   * @param cluster Current cluster
   * @param clusters All clusters
   * @param nodes All nodes
   */
  private static void verifyPlacement(
      Cluster cluster, List<Cluster> clusters, Set<NodeDetails> nodes) {
    AvailableNodeTracker availableNodeTracker =
        new AvailableNodeTracker(cluster.uuid, clusters, nodes);
    List<String> errors = new ArrayList<>();
    if (cluster.userIntent.getAllCloudTypes().contains(CloudType.onprem)) {
      PlacementInfo placementInfo = cluster.getOverallPlacement();
      Map<UUID, Integer> nodeCountByAz = PlacementInfoUtil.getAzUuidToNumNodes(placementInfo);
      for (Cluster otherCluster : clusters) {
        PlacementInfo otherClusterPlacement = otherCluster.getOverallPlacement();
        if (!cluster.uuid.equals(otherCluster.uuid)
            && otherClusterPlacement != null
            && otherCluster.userIntent != null) {
          otherClusterPlacement
              .azStream()
              .filter(az -> nodeCountByAz.containsKey(az.uuid))
              .forEach(
                  az -> {
                    if (Objects.equals(
                        otherCluster.userIntent.getInstanceType(az.uuid),
                        cluster.userIntent.getInstanceType(az.uuid))) {
                      nodeCountByAz.merge(az.uuid, az.numNodesInAZ, Integer::sum);
                    }
                  });
        }
      }
      // Non-onprem zones are unlimited so skip them.
      cluster
          .getOverallPlacement()
          .azStream()
          .filter(az -> availableNodeTracker.isOnpremZone(az.uuid))
          .forEach(
              az -> {
                int available = availableNodeTracker.getFreeInDB(az.uuid);
                int occupied = availableNodeTracker.getOccupiedByZone(az.uuid);
                int willBeFreed = availableNodeTracker.getWillBeFreed(az.uuid);
                AvailabilityZone availabilityZone = AvailabilityZone.getOrBadRequest(az.uuid);
                int requiredNumber = nodeCountByAz.get(az.uuid);
                if (available + occupied + willBeFreed < requiredNumber) {
                  errors.add(
                      String.format(
                          "Couldn't find %d node(s) of type %s in %s zone "
                              + "(%d free and %d currently occupied)",
                          requiredNumber,
                          cluster.userIntent.getInstanceType(az.uuid),
                          availabilityZone.getName(),
                          available,
                          occupied + willBeFreed));
                }
              });
    }
    if (errors.size() > 0) {
      throw new IllegalStateException(String.join(",\n", errors));
    }
  }

  private static void removeUnusedZonesAndRegions(
      PlacementInfo placementInfo, List<UUID> regionList) {
    removeUnusedRegions(placementInfo, regionList);
    removeUnusedPlacementAZs(placementInfo);
  }

  private static void applyDeltaNodes(
      int deltaNodes,
      PlacementInfo placementInfo,
      UserIntent userIntent,
      AvailableNodeTracker availableNodeTracker,
      boolean allowAddingZones) {
    int existing = getNodeCountInPlacement(placementInfo);
    if (deltaNodes < 0 && -deltaNodes > existing) {
      throw new IllegalStateException(
          "Cannot remove " + (-deltaNodes) + " from existing " + existing);
    }
    Map<UUID, PlacementAZ> placementAZMap = getPlacementAZMap(placementInfo);
    // If adding - add to zones with lowest size, opposite for removing.
    Collection<PlacementAZ> zonesList =
        getAZsSortedByNumNodes(placementInfo, deltaNodes > 0 ? true : false);
    int delta = deltaNodes / Math.abs(deltaNodes);
    boolean changed = false;
    boolean allZonesUsed = !allowAddingZones;
    LOG.debug(
        "Apply "
            + deltaNodes
            + " delta nodes, currently present "
            + getNodeCountInPlacement(placementInfo));
    while (deltaNodes != 0) {
      for (PlacementAZ placementAZ : zonesList) {
        if ((delta > 0 && availableNodeTracker.getAvailableForZone(placementAZ.uuid) > 0)
            || (delta < 0 && placementAZ.numNodesInAZ > 0)) {
          placementAZ.numNodesInAZ += delta;
          if (delta > 0) {
            availableNodeTracker.acquire(placementAZ.uuid);
          }
          deltaNodes -= delta;
          changed = true;
        }
        if (deltaNodes == 0) {
          break;
        }
      }
      if (!changed) { // This could be only for adding nodes.
        if (!allZonesUsed) { // Trying to add some more zones if any possible.
          allZonesUsed = true;
          // Adding more zones to the end of the list.
          userIntent.regionList.stream()
              .flatMap(regionUUID -> getAvailabilityZonesByRegion(regionUUID, userIntent).stream())
              .map(zone -> zone.getUuid())
              .filter(zoneUUID -> !placementAZMap.containsKey(zoneUUID))
              .forEach(
                  zoneUUID -> {
                    PlacementAZ placementAZ =
                        addPlacementZone(zoneUUID, placementInfo, userIntent.replicationFactor, 0);
                    zonesList.add(placementAZ);
                  });
        } else {
          // This code path should be accessible for single provider only.
          UUID providerUUID = userIntent.maybeGetSingleProviderUUID().get();
          throw new IllegalStateException(
              "Couldn't find "
                  + deltaNodes
                  + " node(s) of type "
                  + userIntent.getBaseInstanceType(providerUUID));
        }
      }
      changed = false;
    }
  }

  public static boolean shouldChangeTablespace(
      @NotNull PlacementInfo oldPlacement, @NotNull PlacementInfo newPlacement) {
    return !Objects.equals(getReplicasMap(oldPlacement), getReplicasMap(newPlacement));
  }

  private static Map<UUID, Integer> getReplicasMap(PlacementInfo placement) {
    return placement
        .azStream()
        .filter(az -> az.replicationFactor > 0)
        .collect(Collectors.toMap(az -> az.uuid, az -> az.replicationFactor));
  }

  public static void validatePartition(
      UniverseDefinitionTaskParams.PartitionInfo p,
      boolean geoPartitioned,
      ClusterType clusterType) {
    validatePartition(p, geoPartitioned, clusterType, null);
  }

  private static void validatePartition(
      UniverseDefinitionTaskParams.PartitionInfo p,
      boolean geoPartitioned,
      ClusterType clusterType,
      @Nullable Integer currentReplicationFactor) {
    if (geoPartitioned) {
      if (StringUtils.isEmpty(p.getName())) {
        throw new PlatformServiceException(BAD_REQUEST, "Name for partition should be defined");
      }
      if (!TableSpaceUtil.isValidTablespaceName(p.getTablespaceName())) {
        throw new PlatformServiceException(
            BAD_REQUEST, "Invalid tablespace name. Use alphanumeric symbols and underscores");
      }
    }
    if (p.getPlacement() == null || p.getPlacement().getAllAZUUIDs().isEmpty()) {
      throw new PlatformServiceException(
          BAD_REQUEST, "Placement for partition " + p.getName() + " should be defined");
    }
    if (p.getPlacement().azStream().count() == 0) {
      throw new PlatformServiceException(
          BAD_REQUEST, "Placement for partition " + p.getName() + " should be defined");
    }
    if (p.getReplicationFactor() <= 0) {
      throw new PlatformServiceException(
          BAD_REQUEST, "Incorrect replicas for partition " + p.getName() + ": should be non-zero");
    }

    verifyNumNodesAndRF(
        clusterType,
        getNodeCountInPlacement(p.getPlacement()),
        p.getReplicationFactor(),
        currentReplicationFactor);

    int numberOfReplicas =
        p.getPlacement()
            .azStream()
            .peek(
                az -> {
                  if (az.replicationFactor > az.numNodesInAZ) {
                    throw new PlatformServiceException(
                        BAD_REQUEST,
                        p.getName()
                            + ": cannot have "
                            + az.replicationFactor
                            + " replicas in zone "
                            + az.name
                            + " (there are only "
                            + az.numNodesInAZ
                            + " nodes)");
                  }
                })
            .mapToInt(az -> az.replicationFactor)
            .sum();
    PlacementInfoUtil.checkAndSetPerAZRF(
        p.getPlacement(),
        p.getReplicationFactor(),
        null,
        numberOfReplicas > 0 // Means that user tried to place replicas.
        );
    if (p.getPlacement().hasRankOrdering()) {
      PlacementInfoUtil.validatePriority(p.getPlacement());
    }
  }

  public static void validatePartitions(Cluster cluster) {
    validatePartitions(cluster, null);
  }

  /**
   * @param currentCluster the cluster being edited, or null on create.
   */
  public static void validatePartitions(Cluster cluster, @Nullable Cluster currentCluster) {
    Map<UUID, Integer> currentPartitionRFs = new HashMap<>();
    if (currentCluster != null && currentCluster.getPartitions() != null) {
      currentCluster
          .getPartitions()
          .forEach(p -> currentPartitionRFs.put(p.getUuid(), p.getReplicationFactor()));
    }
    if (!cluster.isGeoPartitioned()
        && cluster.getPartitions() != null
        && cluster.getPartitions().size() > 1) {
      LOG.info("Marking cluster {} as geo partitioned", cluster.uuid);
      cluster.setGeoPartitioned(true);
    }
    if (!CollectionUtils.isEmpty(cluster.getPartitions())) {
      Set<UUID> zoneUUIDs = new HashSet<>();
      Set<String> tablespaceNames = new HashSet<>();
      Set<String> names = new HashSet<>();
      List<UniverseDefinitionTaskParams.PartitionInfo> defaultPartitions =
          cluster.getPartitions().stream()
              .peek(
                  p -> {
                    PlacementInfoUtil.validatePartition(
                        p,
                        cluster.isGeoPartitioned(),
                        cluster.clusterType,
                        currentPartitionRFs.get(p.getUuid()));
                    if (cluster.isGeoPartitioned()) {
                      if (!names.add(p.getName())) {
                        throw new PlatformServiceException(
                            BAD_REQUEST, "Found duplicate name for partition: " + p.getName());
                      }
                      if (!tablespaceNames.add(p.getTablespaceName())) {
                        throw new PlatformServiceException(
                            BAD_REQUEST,
                            "Found duplicate tablespace name for partition: " + p.getName());
                      }
                    }
                    for (UUID azUUID : p.getPlacement().getAllAZUUIDs()) {
                      if (!zoneUUIDs.add(azUUID)) {
                        throw new PlatformServiceException(
                            BAD_REQUEST,
                            "Found duplicate zone " + azUUID + " for partition: " + p.getName());
                      }
                    }
                  })
              .filter(p -> p.isDefaultPartition())
              .collect(Collectors.toList());
      if (defaultPartitions.size() > 1) {
        throw new PlatformServiceException(
            BAD_REQUEST, "Should be the only default partition, found " + defaultPartitions.size());
      }
      if (defaultPartitions.size() == 0 && cluster.getPartitions().size() == 1) {
        UniverseDefinitionTaskParams.PartitionInfo single = cluster.getPartitions().get(0);
        LOG.debug("Marking partition {} as default", single.getName());
        single.setDefaultPartition(true);
      }
    }
  }

  private static void validateAndInitParams(
      Long customerId,
      UniverseDefinitionTaskParams taskParams,
      Cluster cluster,
      ClusterOperationType clusterOpType,
      Universe universe) {
    Cluster oldCluster = null;
    if (clusterOpType == ClusterOperationType.EDIT) {
      if (universe == null) {
        throw new IllegalArgumentException(
            "Cannot perform edit operation on " + cluster.clusterType + " without universe.");
      }
      oldCluster =
          cluster.clusterType.equals(PRIMARY)
              ? universe.getUniverseDetails().getPrimaryCluster()
              : universe.getUniverseDetails().getReadOnlyClusters().get(0);
    }

    validatePartitions(cluster, oldCluster);
    if (clusterOpType == ClusterOperationType.EDIT) {
      if (!oldCluster.uuid.equals(cluster.uuid)) {
        throw new IllegalArgumentException(
            "Mismatched uuid between existing cluster "
                + oldCluster.uuid
                + " and requested "
                + cluster.uuid
                + " for "
                + cluster.clusterType
                + " cluster in universe "
                + universe.getUniverseUUID());
      }
      verifyEditParams(oldCluster, cluster, taskParams, universe);
    }
    // Create node details set if needed.
    if (taskParams.nodeDetailsSet == null) {
      taskParams.nodeDetailsSet = new HashSet<>();
    }
    if (taskParams.getUniverseUUID() == null) {
      taskParams.setUniverseUUID(UUID.randomUUID());
    }
    if (cluster.placementInfo != null && CollectionUtils.isEmpty(cluster.placementInfo.cloudList)) {
      // Erasing empty placement.
      cluster.placementInfo = null;
    }
    // Compose a default prefix for the nodes. This can be overwritten by instance tags (on AWS).
    String universeName =
        universe == null
            ? taskParams.getPrimaryCluster().userIntent.universeName
            : universe.getUniverseDetails().getPrimaryCluster().userIntent.universeName;
    taskParams.nodePrefix =
        universe == null
            ? Util.getNodePrefix(customerId, universeName)
            : universe.getUniverseDetails().nodePrefix;
  }

  /**
   * True on the first configure of an edit that turns a colocated primary dedicated. Nodes without
   * dedicatedTo alone are not enough: in a universe stored as dedicated they are bad data that
   * dedicateNodes() repairs, and treating them as a switch would stop every master and select new
   * dedicated ones. Later configure calls of the same edit see the dedicatedTo the first one set.
   */
  private static boolean isSwitchingToDedicated(
      Universe universe, Cluster cluster, Set<NodeDetails> clusterNodes) {
    Cluster storedCluster = universe.getUniverseDetails().getClusterByUuid(cluster.uuid);
    return storedCluster != null
        && !storedCluster.userIntent.dedicatedNodes
        && isDedicatedModeChanged(cluster, clusterNodes);
  }

  private static boolean isDedicatedModeChanged(Cluster cluster, Set<NodeDetails> nodeDetailsSet) {
    boolean dedicatedInNodes =
        nodeDetailsSet.stream()
            .filter(node -> cluster.uuid.equals(node.placementUuid))
            .filter(node -> node.dedicatedTo != null)
            .findFirst()
            .isPresent();
    return dedicatedInNodes != cluster.userIntent.dedicatedNodes;
  }

  /**
   * Validates that replicas are placed correctly: 1) Each zone has replicas (unless it is old
   * geo-partitioning case) 2) Number of replicas in AZ doesn't exceed the number of nodes 3) Total
   * sum of all replicas is equal to RF (unless it is special case RF3 2AZ)
   *
   * @param placementInfo Placement to check
   * @param rf Total replication factor for placement
   * @param defaultRegionUUID Default region UUID (old geo-partitioning flow)
   * @param throwInIncorrect Whether to throw an exception in case of incorrect distribution.
   * @return whether the distribution is correct
   */
  public static boolean checkReplicasDistributionIsCorrect(
      PlacementInfo placementInfo, int rf, UUID defaultRegionUUID, boolean throwInIncorrect) {
    AtomicInteger zoneCount = new AtomicInteger();
    AtomicInteger zonesWithExcessiveNodes = new AtomicInteger();
    Set<String> zeroZones = new HashSet<>();
    Set<String> incorrectlyPlacedReplicas = new HashSet<>();
    AtomicInteger totalReplicas = new AtomicInteger();
    AtomicBoolean result = new AtomicBoolean(true);
    placementInfo
        .azInfoStream()
        .forEach(
            azInfo -> {
              PlacementAZ az = azInfo.placementAZ;
              zoneCount.incrementAndGet();
              if (az.replicationFactor < 0) {
                String message = "Cannot have negative number of replicas: " + az.replicationFactor;
                LOG.error(message);
                if (throwInIncorrect) {
                  throw new IllegalStateException(message);
                } else {
                  result.set(false);
                }
              }
              if (az.replicationFactor > az.numNodesInAZ) {
                String message =
                    "Cannot have number of replicas "
                        + az.replicationFactor
                        + " greater than the number of nodes "
                        + az.numNodesInAZ
                        + " in "
                        + az.name;
                LOG.error(message);
                if (throwInIncorrect) {
                  throw new IllegalStateException(message);
                } else {
                  result.set(false);
                }
              }
              if (az.replicationFactor == 0) {
                if (defaultRegionUUID == null) {
                  zeroZones.add(az.name);
                }
              } else if (defaultRegionUUID != null
                  && !azInfo.region.uuid.equals(defaultRegionUUID)) {
                incorrectlyPlacedReplicas.add(az.name);
              }
              if (az.replicationFactor > 0 && az.numNodesInAZ > az.replicationFactor) {
                zonesWithExcessiveNodes.incrementAndGet();
              }
              totalReplicas.addAndGet(az.replicationFactor);
            });
    if (!result.get()) {
      return false;
    }
    // Allowing replicas only in default region (if exist)
    if (!incorrectlyPlacedReplicas.isEmpty()) {
      String message =
          "Incorrectly placed replicas in zones: "
              + incorrectlyPlacedReplicas
              + ", should be in default region only";
      LOG.error(message);
      if (throwInIncorrect) {
        throw new IllegalStateException(message);
      }
      return false;
    }
    if (rf == 3
        && zoneCount.get() == 2
        && totalReplicas.get() == 2
        && zonesWithExcessiveNodes.get() == 2) {
      LOG.debug("Special case when RF=3 and number of zones=2, allowing 1-1 distribution");
      return true;
    }
    if (!zeroZones.isEmpty() && zoneCount.get() <= rf) {
      String message = "Some zones " + zeroZones + " has zero replicas";
      LOG.error(message);
      if (throwInIncorrect) {
        throw new IllegalStateException(message);
      }
      return false;
    }
    if (totalReplicas.get() != rf) {
      String message =
          "Illegal number of replicas: current " + totalReplicas.get() + " but should be " + rf;
      LOG.error(message);
      if (throwInIncorrect) {
        throw new IllegalStateException(message);
      }
      return false;
    }
    return true;
  }

  /**
   * Checks if current placement has predefined number of replicas, if not or incorrect - setting RF
   * by algorithm.
   *
   * @param placementInfo Placement information.
   * @param rf Target replication factor.
   * @param defaultRegionUUID Default region UUID (old geo partition approach).
   * @param throwIfIncorrect Whether to throw exception if replicas placement is not correct.
   */
  public static void checkAndSetPerAZRF(
      PlacementInfo placementInfo, int rf, UUID defaultRegionUUID, boolean throwIfIncorrect) {
    if (!checkReplicasDistributionIsCorrect(
        placementInfo, rf, defaultRegionUUID, throwIfIncorrect)) {
      setPerAZRF(placementInfo, rf, defaultRegionUUID);
    }
  }

  @VisibleForTesting
  static void setPerAZRF(PlacementInfo placementInfo, int rf, UUID defaultRegionUUID) {
    LOG.info("Setting per AZ replication factor. Default region {}", defaultRegionUUID);
    List<PlacementAZ> sortedAZs = getAZsSortedByNumNodes(placementInfo);

    // Reset per-AZ RF to 0
    placementInfo.azStream().forEach(az -> az.replicationFactor = 0);

    if (defaultRegionUUID != null) {
      // If default region is set, placing replicas only in its zones (removing all
      // other zones).
      placementInfo.cloudList.stream()
          .flatMap(cloud -> cloud.regionList.stream())
          .filter(region -> !defaultRegionUUID.equals(region.uuid))
          .flatMap(region -> region.azList.stream())
          .forEach(az -> sortedAZs.remove(az));
      LOG.info("AZs left after applying default region {}", sortedAZs.size());
    }
    if (sortedAZs.size() == 0) {
      throw new IllegalArgumentException("Unable to place replicas, no zones available.");
    }

    // Converting sortedAZs to list of pairs <region UUID, PlacementAZ from
    // placementInfo>. Zones order remains the same.
    List<Pair<UUID, PlacementAZ>> sortedAZPlacements = new ArrayList<>();
    for (PlacementAZ az : sortedAZs) {
      for (PlacementCloud cloud : placementInfo.cloudList) {
        for (PlacementRegion region : cloud.regionList) {
          for (PlacementAZ placementAZ : region.azList) {
            if (placementAZ.uuid.equals(az.uuid)) {
              sortedAZPlacements.add(new Pair<>(region.uuid, placementAZ));
            }
          }
        }
      }
    }

    // Placing replicas in each region at first.
    int placedReplicas = 0;
    Set<UUID> regionsWithReplicas = new HashSet<>();
    for (Pair<UUID, PlacementAZ> az : sortedAZPlacements) {
      if (placedReplicas >= rf) {
        break;
      }
      if (!regionsWithReplicas.contains(az.getFirst())) {
        az.getSecond().replicationFactor++;
        placedReplicas++;
        regionsWithReplicas.add(az.getFirst());
      }
    }

    // Filling zero gaps.
    for (Pair<UUID, PlacementAZ> az : sortedAZPlacements) {
      if (placedReplicas >= rf) {
        break;
      }
      if (az.getSecond().replicationFactor == 0) {
        az.getSecond().replicationFactor++;
        placedReplicas++;
      }
    }
    int zonesWithExcessiveNodes =
        (int) sortedAZs.stream().filter(az -> az.numNodesInAZ > az.replicationFactor).count();
    if (rf == 3 && sortedAZs.size() == 2 && placedReplicas == 2 && zonesWithExcessiveNodes == 2) {
      LOG.debug("Special case when RF=3 and number of zones= 2, using 1-1 distribution");
      return;
    }

    sortedAZPlacements.removeIf(
        az -> az.getSecond().replicationFactor >= az.getSecond().numNodesInAZ);
    // Set per-AZ RF according to node distribution across AZs.
    // We already have one replica in each region. Now placing other.
    int i = 0;
    while ((placedReplicas < rf) && sortedAZPlacements.size() > 0) {
      Pair<UUID, PlacementAZ> az = sortedAZPlacements.get(i % sortedAZPlacements.size());
      az.getSecond().replicationFactor++;
      placedReplicas++;
      if (az.getSecond().replicationFactor == az.getSecond().numNodesInAZ) {
        sortedAZPlacements.remove(az);
      } else {
        i++;
      }
    }

    if (placedReplicas < rf) {
      throw new IllegalArgumentException("Unable to place replicas, not enough nodes in zones.");
    }
  }

  // Returns a list of zones sorted in descending order by the number of nodes in each zone
  public static List<PlacementAZ> getAZsSortedByNumNodes(PlacementInfo placementInfo) {
    return getAZsSortedByNumNodes(placementInfo, false);
  }

  // Returns a list of zones sorted in specified order by the number of nodes in each zone
  public static List<PlacementAZ> getAZsSortedByNumNodes(PlacementInfo placementInfo, boolean asc) {
    return placementInfo
        .azStream()
        .sorted(
            Comparator.<PlacementAZ>comparingInt(az -> az.numNodesInAZ * (asc ? 1 : -1))
                .thenComparing(az -> Optional.ofNullable(az.name).orElse("")))
        .collect(Collectors.toList());
  }

  public static void updatePlacementInfo(Collection<NodeDetails> nodes, Cluster cluster) {
    if (nodes == null) {
      return;
    }
    if (!CollectionUtils.isEmpty(cluster.getPartitions())) {
      for (UniverseDefinitionTaskParams.PartitionInfo partition : cluster.getPartitions()) {
        // This will remove AZs that are not present in nodes.
        updatePlacementInfo(nodes, partition.getPlacement());
      }
    } else {
      updatePlacementInfo(nodes, cluster.placementInfo);
    }
  }

  // Given accurate node details, updates placement info to match.
  private static void updatePlacementInfo(
      Collection<NodeDetails> nodes, PlacementInfo placementInfo) {
    if (nodes == null || placementInfo == null) {
      LOG.debug(
          "updatePlacementInfo: ignoring null values for nodes {}, placementInfo {}",
          nodes,
          placementInfo);
      return;
    }

    // get AZ -> node count map from nodeDetails
    Map<UUID, Integer> azUuidToNumNodes = getAzUuidToNumNodes(nodes, true);

    // update placement info structures based on this map
    for (int cIdx = 0; cIdx < placementInfo.cloudList.size(); cIdx++) {
      PlacementCloud cloud = placementInfo.cloudList.get(cIdx);
      for (int rIdx = 0; rIdx < cloud.regionList.size(); rIdx++) {
        PlacementRegion region = cloud.regionList.get(rIdx);
        for (int azIdx = 0; azIdx < region.azList.size(); azIdx++) {
          PlacementAZ az = region.azList.get(azIdx);
          Integer azNumNodes = azUuidToNumNodes.get(az.uuid);
          if (azNumNodes != null) {
            if (LOG.isTraceEnabled()) {
              LOG.trace("Update {} {} {}.", az.name, az.numNodesInAZ, azNumNodes);
            }
            az.numNodesInAZ = azNumNodes;
          } else {
            region.azList.remove(az);
            azIdx--;
          }
        }

        if (region.azList.isEmpty()) {
          cloud.regionList.remove(region);
          rIdx--;
        }
      }
    }
  }

  public static Set<NodeDetails> getMastersToBeRemoved(Set<NodeDetails> nodeDetailsSet) {
    return getServersToBeRemoved(nodeDetailsSet, ServerType.MASTER);
  }

  public static Set<NodeDetails> getTserversToBeRemoved(Set<NodeDetails> nodeDetailsSet) {
    return getServersToBeRemoved(nodeDetailsSet, ServerType.TSERVER);
  }

  private static Set<NodeDetails> getServersToBeRemoved(
      Set<NodeDetails> nodeDetailsSet, ServerType serverType) {
    Set<NodeDetails> servers = new HashSet<>();

    for (NodeDetails node : nodeDetailsSet) {
      if (node.state == NodeDetails.NodeState.ToBeRemoved
          && (serverType == ServerType.MASTER && node.isMaster
              || serverType == ServerType.TSERVER && node.isTserver)) {
        servers.add(node);
      }
    }

    return servers;
  }

  public static Set<NodeDetails> getNodesToBeRemoved(Set<NodeDetails> nodeDetailsSet) {
    return nodeDetailsSet.stream()
        .filter(node -> node.state == NodeState.ToBeRemoved)
        .collect(Collectors.toSet());
  }

  public static Set<NodeDetails> getLiveNodes(Set<NodeDetails> nodeDetailsSet) {
    return nodeDetailsSet.stream()
        .filter(n -> n.state.equals(NodeDetails.NodeState.Live))
        .collect(Collectors.toSet());
  }

  public static Set<NodeDetails> getNodesToProvision(Set<NodeDetails> nodeDetailsSet) {
    return getServersToProvision(nodeDetailsSet, ServerType.EITHER);
  }

  public static Set<NodeDetails> getMastersToProvision(Set<NodeDetails> nodeDetailsSet) {
    return getServersToProvision(nodeDetailsSet, ServerType.MASTER);
  }

  public static Set<NodeDetails> getTserversToProvision(Set<NodeDetails> nodeDetailsSet) {
    return getServersToProvision(nodeDetailsSet, ServerType.TSERVER);
  }

  private static Set<NodeDetails> getServersToProvision(
      Set<NodeDetails> nodeDetailsSet, ServerType serverType) {
    return nodeDetailsSet.stream()
        .filter(
            n ->
                n.state == ToBeAdded
                    && (serverType == ServerType.EITHER
                        || serverType == ServerType.MASTER && n.isMaster
                        || serverType == ServerType.TSERVER && n.isTserver))
        .collect(Collectors.toSet());
  }

  /**
   * Mirrors the duplicate check in {@code CatalogManagerUtil::IsPlacementInfoValid} (yb-master), so
   * that a placement the master would reject is refused up front with a clear error instead of
   * failing later in the universe task. Only the duplicate check is mirrored; the master's prefix
   * and overlap checks are not.
   *
   * <p>A zone is identified the way the master does it: {@code cloud code:region code:zone code}.
   * The zone code is read from the DB by the AZ uuid, because {@link PlacementAZ#name} is not the
   * code the master sees.
   *
   * @param placementInfo placement to validate; {@code null} is accepted and not validated.
   * @throws PlatformServiceException with {@code BAD_REQUEST} if the same cloud/region/zone appears
   *     more than once, or if a zone in the placement does not exist.
   */
  public static void validateNoZoneDuplicates(PlacementInfo placementInfo) {
    if (placementInfo == null) {
      return;
    }
    Set<String> allZones = new HashSet<>();
    UpdatePlacementInfo.ModifyUniverseConfig.mapToCloudInfoPB(
        placementInfo,
        (az, block) -> {
          String zoneId =
              String.format(
                  "%s:%s:%s",
                  block.getPlacementCloud(), block.getPlacementRegion(), block.getPlacementZone());
          if (!allZones.add(zoneId)) {
            throw new PlatformServiceException(
                BAD_REQUEST,
                String.format(
                    "Found duplicate zone: %s in region %s in cloud %s",
                    block.getPlacementZone(),
                    block.getPlacementRegion(),
                    block.getPlacementCloud()));
          }
        });
  }

  @Data
  @AllArgsConstructor
  private static class AZInfo {
    public boolean isAffinitized;
    public int numNodes;
    public int leaderPreference;
  }

  // Helper function to check if the old placement and new placement after edit
  // are the same.
  public static boolean isSamePlacement(
      PlacementInfo oldPlacementInfo, PlacementInfo newPlacementInfo) {
    if (oldPlacementInfo == null || newPlacementInfo == null) {
      return false;
    }
    Map<UUID, AZInfo> oldAZMap = new HashMap<>();
    for (PlacementCloud oldCloud : oldPlacementInfo.cloudList) {
      for (PlacementRegion oldRegion : oldCloud.regionList) {
        for (PlacementAZ oldAZ : oldRegion.azList) {
          oldAZMap.put(
              oldAZ.uuid,
              new AZInfo(oldAZ.isAffinitized, oldAZ.numNodesInAZ, oldAZ.leaderPreference));
        }
      }
    }

    for (PlacementCloud newCloud : newPlacementInfo.cloudList) {
      for (PlacementRegion newRegion : newCloud.regionList) {
        for (PlacementAZ newAZ : newRegion.azList) {
          if (!oldAZMap.containsKey(newAZ.uuid)) {
            return false;
          }
          AZInfo azInfo = oldAZMap.get(newAZ.uuid);
          if (!Objects.equals(
              azInfo,
              new AZInfo(newAZ.isAffinitized, newAZ.numNodesInAZ, newAZ.leaderPreference))) {
            return false;
          }
        }
      }
    }

    return true;
  }

  /**
   * Verify that the planned changes for an Edit Universe operation are allowed.
   *
   * @param oldCluster The current (soon to be old) version of a cluster.
   * @param newCluster The intended next version of the same cluster.
   * @param taskParams
   * @param universe
   */
  private static void verifyEditParams(
      Cluster oldCluster,
      Cluster newCluster,
      UniverseDefinitionTaskParams taskParams,
      Universe universe) {
    UserIntent existingIntent = oldCluster.userIntent;
    UserIntent userIntent = newCluster.userIntent;
    LOG.info("old intent: {}", existingIntent.toString());
    LOG.info("new intent: {}", userIntent.toString());

    // Rule out some of the universe changes that we do not allow (they can be enabled as needed).
    if (oldCluster.clusterType != newCluster.clusterType) {
      LOG.error(
          "Cluster type cannot be changed from {} to {}",
          oldCluster.clusterType,
          newCluster.clusterType);
      throw new UnsupportedOperationException("Cluster type cannot be modified.");
    }

    if (oldCluster.clusterType == PRIMARY
        && existingIntent.replicationFactor != userIntent.replicationFactor) {
      if (existingIntent.replicationFactor > userIntent.replicationFactor) {
        LOG.error(
            "Replication factor for primary cluster cannot be decreased from {} to {}",
            existingIntent.replicationFactor,
            userIntent.replicationFactor);
        throw new UnsupportedOperationException("Replication factor cannot be decreased.");
      }

      boolean deviceChanged = false;
      boolean instanceTypeChanged = false;
      for (NodeDetails nodeDetails : taskParams.nodeDetailsSet) {
        DeviceInfo oldDevice = oldCluster.userIntent.evaluateDeviceInfoForNode(nodeDetails);
        DeviceInfo newDevice = newCluster.userIntent.evaluateDeviceInfoForNode(nodeDetails);
        deviceChanged = deviceChanged || !Objects.equals(oldDevice, newDevice);
        String oldInstanceType = oldCluster.userIntent.getInstanceTypeForNode(nodeDetails);
        String newInstanceType = newCluster.userIntent.getInstanceTypeForNode(nodeDetails);
        instanceTypeChanged =
            instanceTypeChanged || !Objects.equals(oldInstanceType, newInstanceType);
      }

      if (!newCluster.areTagsSame(oldCluster)
          || deviceChanged
          || instanceTypeChanged
          || UniverseCRUDHandler.isKubernetesNodeSpecUpdate(oldCluster, newCluster)
          || UniverseCRUDHandler.areNodeSettingsChanged(taskParams, universe, newCluster)) {
        throw new UnsupportedOperationException(
            "Cannot change anything but placement if replication factor is altered.");
      }
    }

    if (!existingIntent.universeName.equals(userIntent.universeName)) {
      LOG.error(
          "universeName cannot be changed from {} to {}",
          existingIntent.universeName,
          userIntent.universeName);
      throw new UnsupportedOperationException("Universe name cannot be modified.");
    }

    for (NodeDetails nodeDetails : taskParams.nodeDetailsSet) {
      if (nodeDetails.state != ToBeAdded) {
        UUID oldProviderUUID = oldCluster.getProviderUUIDForNode(nodeDetails);
        UUID newProviderUUID = newCluster.getProviderUUIDForNode(nodeDetails);
        if (!Objects.equals(newProviderUUID, oldProviderUUID)) {
          LOG.error("Provider cannot be changed from {} to {}", newProviderUUID, oldProviderUUID);
          throw new UnsupportedOperationException("Provider cannot be modified.");
        }
      }
    }
    if (CollectionUtils.isEmpty(newCluster.getPartitions())) {
      verifyNumNodesAndRF(
          oldCluster.clusterType,
          userIntent.numNodes,
          userIntent.replicationFactor,
          existingIntent.replicationFactor);
    }
  }

  // RF 9 stays valid for a cluster that is already at RF 9, so turning the flag off does not
  // block edits of existing RF 9 universes.
  private static List<Integer> supportedPrimaryReplicationFactors(
      @Nullable Integer currentReplicationFactor) {
    RuntimeConfGetter confGetter =
        StaticInjectorHolder.injector().instanceOf(RuntimeConfGetter.class);
    if (confGetter.getGlobalConf(GlobalConfKeys.enablePrimaryRf9)
        || Objects.equals(currentReplicationFactor, 9)) {
      return ImmutableList.<Integer>builder().addAll(BASE_PRIMARY_SUPPORTED_RFS).add(9).build();
    }
    return BASE_PRIMARY_SUPPORTED_RFS;
  }

  // Helper API to verify number of nodes and replication factor requirements.
  public static void verifyNumNodesAndRF(
      ClusterType clusterType, int numNodes, int replicationFactor) {
    verifyNumNodesAndRF(clusterType, numNodes, replicationFactor, null);
  }

  /**
   * @param currentReplicationFactor replication factor of the cluster (or partition) being edited,
   *     or null on create.
   */
  public static void verifyNumNodesAndRF(
      ClusterType clusterType,
      int numNodes,
      int replicationFactor,
      @Nullable Integer currentReplicationFactor) {
    if (replicationFactor < 1) {
      throw new UnsupportedOperationException(
          "Replication factor " + replicationFactor + " is not allowed, should be more than 1");
    }
    if (clusterType == PRIMARY) {
      List<Integer> supportedRFs = supportedPrimaryReplicationFactors(currentReplicationFactor);
      if (!supportedRFs.contains(replicationFactor)) {
        String errMsg =
            String.format(
                "Replication factor %d not allowed, must be one of %s.",
                replicationFactor, Joiner.on(',').join(supportedRFs));
        LOG.error(errMsg);
        throw new UnsupportedOperationException(errMsg);
      }
    }

    // If not a fresh create, must have at least as many nodes as the replication factor.
    if (numNodes > 0 && numNodes < replicationFactor) {
      String errMsg =
          String.format(
              "Number of nodes %d cannot be less than the replication factor %d.",
              numNodes, replicationFactor);
      LOG.error(errMsg);
      throw new UnsupportedOperationException(errMsg);
    }
  }

  private static int sumByAZs(PlacementInfo info, Function<PlacementAZ, Integer> extractor) {
    return info.azStream().map(extractor).reduce(0, Integer::sum);
  }

  public enum Action {
    NONE, // Just for initial/defaut value.
    ADD, // A node has to be added at this placement indices combination.
    REMOVE // Remove the node at this placement indices combination.
  }

  // Structure for tracking the calculated placement indexes on cloud/region/az.
  static class PlacementIndexes {
    public final int cloudIdx;
    public final int regionIdx;
    public final int azIdx;
    public final Action action;

    public PlacementIndexes(int aIdx, int rIdx, int cIdx) {
      this(aIdx, rIdx, cIdx, Action.NONE);
    }

    public PlacementIndexes(int aIdx, int rIdx, int cIdx, boolean isAdd) {
      this(aIdx, rIdx, cIdx, isAdd ? Action.ADD : Action.REMOVE);
    }

    public PlacementIndexes(int aIdx, int rIdx, int cIdx, Action action) {
      this.cloudIdx = cIdx;
      this.regionIdx = rIdx;
      this.azIdx = aIdx;
      this.action = action;
    }

    public PlacementIndexes copy() {
      return new PlacementIndexes(azIdx, regionIdx, cloudIdx, action);
    }

    @Override
    public String toString() {
      return "[" + cloudIdx + ":" + regionIdx + ":" + azIdx + ":" + action + "]";
    }
  }

  /**
   * Returns a map of the AZ UUID's to number of nodes in each AZ taken from the Universe placement
   * info, the desired setup the user intends to place each AZ.
   *
   * @param placement Structure containing list of cloud providers, regions, and zones
   * @return HashMap of UUID to number of nodes
   */
  public static Map<UUID, Integer> getAzUuidToNumNodes(PlacementInfo placement) {
    Map<UUID, Integer> azUuidToNumNodes =
        placement.azStream().collect(Collectors.toMap(az -> az.uuid, az -> az.numNodesInAZ));
    if (LOG.isTraceEnabled()) {
      LOG.trace("Az placement map {}", azUuidToNumNodes);
    }

    return azUuidToNumNodes;
  }

  /**
   * Returns a map of the AZ UUID's to total number of nodes in each AZ, active and inactive.
   *
   * @param nodeDetailsSet Set of NodeDetails for a Universe
   * @return HashMap of UUID to total number of nodes
   */
  public static Map<UUID, Integer> getAzUuidToNumNodes(Collection<NodeDetails> nodeDetailsSet) {
    return getAzUuidToNumNodes(nodeDetailsSet, false /* skipToBeRemoved */);
  }

  public static void dedicateNodes(Collection<NodeDetails> nodes) {
    nodes.forEach(
        node -> node.dedicatedTo = node.isTserver ? ServerType.TSERVER : ServerType.MASTER);
  }

  public static Map<UUID, Integer> getAzUuidToNumNodes(
      Collection<NodeDetails> nodeDetailsSet, boolean skipToBeRemoved) {
    // Get node count per azUuid in the current universe.
    Map<UUID, Integer> azUuidToNumNodes = new HashMap<>();
    for (NodeDetails node : nodeDetailsSet) {
      if ((skipToBeRemoved && node.state == NodeState.ToBeRemoved)
          || (node.isMaster && !node.isTserver)) {
        continue;
      }

      UUID azUuid = node.azUuid;
      if (!azUuidToNumNodes.containsKey(azUuid)) {
        azUuidToNumNodes.put(azUuid, 0);
      }

      azUuidToNumNodes.put(azUuid, azUuidToNumNodes.get(azUuid) + 1);
    }
    if (LOG.isTraceEnabled()) {
      LOG.trace("Az Map {}", azUuidToNumNodes);
    }

    return azUuidToNumNodes;
  }

  // Count number of active tserver-only nodes in the given AZ.
  private static int findCountActiveTServerOnlyInAZ(
      Collection<NodeDetails> nodeDetailsSet, UUID targetAZUuid) {
    int numActiveServers = 0;
    for (NodeDetails node : nodeDetailsSet) {
      if (node.isActive() && !node.isMaster && node.isTserver && node.azUuid.equals(targetAZUuid)) {
        numActiveServers++;
      }
    }

    return numActiveServers;
  }

  /**
   * Find a node in the given AZ according to passed filter. Then items are sorted according to the
   * next criteria: tservers only go at first, then go masters, each group is sorted by descending
   * of node index.
   *
   * @param nodeFilter
   * @param nodes
   * @param targetAZUuid
   * @param mastersPreferable For the remove operation we prefer tserver only nodes, to revert the
   *     removal (ToBeRemoved -> old state) we prefer master nodes.
   * @return
   */
  public static NodeDetails findNodeInAz(
      Predicate<NodeDetails> nodeFilter,
      Collection<NodeDetails> nodes,
      UUID targetAZUuid,
      boolean mastersPreferable) {
    List<NodeDetails> items =
        nodes.stream()
            .filter(node -> Objects.equals(node.azUuid, targetAZUuid) && nodeFilter.test(node))
            .collect(Collectors.toList());
    items.sort(
        Comparator.comparing((NodeDetails node) -> node.isMaster == mastersPreferable)
            .thenComparing(NodeDetails::getNodeIdx)
            .reversed());

    return items.isEmpty() ? null : items.get(0);
  }

  /**
   * Get new nodes per AZ that need to be added or removed for custom AZ placement scenarios. Assign
   * nodes as per AZ distribution delta between placementInfo and existing nodes and save order of
   * those indices.
   *
   * @param placementInfo has the distribution of Nodes in each AZ.
   * @param nodes Set of currently allocated nodes.
   * @return set of indexes in which to provision the nodes.
   */
  private static LinkedHashSet<PlacementIndexes> getDeltaPlacementIndices(
      PlacementInfo placementInfo, Collection<NodeDetails> nodes) {
    LinkedHashSet<PlacementIndexes> placements = new LinkedHashSet<>();
    Map<UUID, Integer> azUuidToNumNodes = getAzUuidToNumNodes(nodes, true);
    Map<UUID, List<PlacementIndexes>> piByAzUUID = new LinkedHashMap<>();

    int generated = 0;
    for (int cIdx = 0; cIdx < placementInfo.cloudList.size(); cIdx++) {
      PlacementCloud cloud = placementInfo.cloudList.get(cIdx);
      for (int rIdx = 0; rIdx < cloud.regionList.size(); rIdx++) {
        PlacementRegion region = cloud.regionList.get(rIdx);
        for (int azIdx = 0; azIdx < region.azList.size(); azIdx++) {
          PlacementAZ az = region.azList.get(azIdx);
          int numDesired = az.numNodesInAZ;
          int numPresent = azUuidToNumNodes.getOrDefault(az.uuid, 0);
          int numChange = Math.abs(numDesired - numPresent);
          while (numChange > 0) {
            piByAzUUID
                .computeIfAbsent(az.uuid, (x) -> new ArrayList<>())
                .add(new PlacementIndexes(azIdx, rIdx, cIdx, numDesired > numPresent));
            generated++;
            numChange--;
          }
        }
      }
    }
    // Setting round-robin order.
    while (generated > 0) {
      for (Entry<UUID, List<PlacementIndexes>> entry : piByAzUUID.entrySet()) {
        if (entry.getValue().size() > 0) {
          generated--;
          placements.add(entry.getValue().remove(0));
        }
      }
    }

    LOG.debug("Delta placement indexes {}.", placements);

    return placements;
  }

  /**
   * Remove a tserver-only node that belongs to the given AZ from the collection of nodes.
   *
   * @param nodes the list of nodes from which to choose the victim.
   * @param clusterUUID filter nodes by cluster UUID.
   * @param targetAZUuid AZ in which the node should be present.
   */
  private static void removeNodeInAZ(
      Collection<NodeDetails> nodes, UUID clusterUUID, UUID targetAZUuid) {
    Iterator<NodeDetails> nodeIter = nodes.iterator();
    while (nodeIter.hasNext()) {
      NodeDetails currentNode = nodeIter.next();
      if (currentNode.isInPlacement(clusterUUID)
          && currentNode.azUuid.equals(targetAZUuid)
          && currentNode.state == ToBeAdded
          && !currentNode.isMaster) {
        nodeIter.remove();

        return;
      }
    }
  }

  public static Map<UUID, PlacementAZ> getPlacementAZMap(PlacementInfo placementInfo) {
    return placementInfo.azStream().collect(Collectors.toMap(az -> az.uuid, Function.identity()));
  }

  public static Map<UUID, Map<UUID, PlacementAZ>> getPlacementAZMapPerCluster(Universe universe) {
    return universe.getUniverseDetails().clusters.stream()
        .collect(
            Collectors.toMap(
                cluster -> cluster.uuid, cluster -> getPlacementAZMap(cluster.placementInfo)));
  }

  /**
   * Configuring nodes according to the passed set of nodes + placement information from the
   * cluster. Here are some details:<br>
   * 1. If count of nodes in PI (placementInfo) is greater than we already have in the passed
   * collection of nodes (i.e. we need to increase a count of nodes in this AZ), all the necessary
   * nodes are added with state ToBeAdded;<br>
   * 2. If we need to add a node to AZ and it has a node marked as ToBeRemoved at the same time, the
   * last node will be recovered to the previous state taken from the stored universe;<br>
   * 3. If count of nodes in PI is less than the actual count of nodes (i.e. we need to decrease a
   * count of nodes in this AZ), some nodes from the passed collection are marked as ToBeRemoved. At
   * first it will be tserver nodes only, then tserver + master;<br>
   * 4. If we need to remove a node from AZ and it has a node in state ToBeAdded at the same time,
   * the last node will be simply removed from the collection of nodes;<br>
   * A special case:<br>
   * 5. We can have nodes (in the collection of nodes) for AZs which aren't mentioned in PI anymore.
   * Marking all such nodes as ToBeRemoved (except of nodes which are in some intermediate states
   * and can't be simply removed).
   *
   * @param cluster
   * @param nodes
   * @param taskParams
   * @param universe
   * @param clusterOpType
   */
  private static void configureNodesUsingPlacementInfo(
      Cluster cluster,
      Collection<NodeDetails> nodes,
      UniverseDefinitionTaskParams taskParams,
      Universe universe,
      ClusterOperationType clusterOpType) {
    Collection<NodeDetails> nodesInCluster =
        nodes.stream().filter(n -> n.isInPlacement(cluster.uuid)).collect(Collectors.toSet());
    PlacementInfo placementInfo = cluster.getOverallPlacement();
    LinkedHashSet<PlacementIndexes> indexes =
        getDeltaPlacementIndices(
            placementInfo,
            nodesInCluster.stream()
                .filter(n -> n.placementUuid.equals(cluster.uuid))
                .collect(Collectors.toSet()));
    Set<NodeDetails> deltaNodesSet = new HashSet<>();
    int startIndex = getNextIndexToConfigure(nodesInCluster);
    int iter = 0;
    Map<UUID, Provider> providerMap = new HashMap<>();
    Map<UUID, AvailabilityZone> zoneMap = new HashMap<>();
    for (PlacementIndexes index : indexes) {
      PlacementCloud placementCloud = placementInfo.cloudList.get(index.cloudIdx);
      PlacementRegion placementRegion = placementCloud.regionList.get(index.regionIdx);
      PlacementAZ placementAZ = placementRegion.azList.get(index.azIdx);
      Provider provider =
          providerMap.computeIfAbsent(
              placementCloud.uuid, puuid -> Provider.getOrBadRequest(puuid));

      if (index.action == Action.ADD) {
        boolean added = false;
        // We can have some nodes in ToBeRemoved state, in such case, if it has the same instance
        // type, we can simply revert their state back to the state from the stored universe.
        if (universe != null) {
          NodeDetails nodeDetails =
              findNodeInAz(
                  node ->
                      node.state == NodeState.ToBeRemoved
                          && node.isTserver
                          && !shouldReplaceNode(
                              node, cluster, provider, taskParams, universe, clusterOpType),
                  nodesInCluster,
                  placementAZ.uuid,
                  true);
          if (nodeDetails != null) {
            NodeState prevState = getNodeState(universe, nodeDetails.getNodeName());
            if ((prevState != null) && (prevState != NodeState.ToBeRemoved)) {
              nodeDetails.state = prevState;
              LOG.debug("Recovering node [{}] state to {}.", nodeDetails.getNodeName(), prevState);
              added = true;
            }
          }
        }
        if (!added) {
          NodeDetails nodeDetails =
              createNodeDetailsWithPlacementIndex(
                  cluster, nodesInCluster, index, startIndex + iter, zoneMap);
          deltaNodesSet.add(nodeDetails);
        }
      } else if (index.action == Action.REMOVE) {
        boolean removed = false;
        if (universe != null) {
          NodeDetails nodeDetails =
              findNodeInAz(
                  node -> node.isActive() && node.isTserver,
                  nodesInCluster,
                  placementAZ.uuid,
                  false);
          if (nodeDetails == null || !nodeDetails.state.equals(ToBeAdded)) {
            decommissionNodeInAZ(nodesInCluster, placementAZ.uuid);
            removed = true;
          }
        }
        if (!removed) {
          removeNodeInAZ(nodes, cluster.uuid, placementAZ.uuid);
        }
      }
      iter++;
    }

    nodes.addAll(deltaNodesSet);

    Set<UUID> existingAZs = placementInfo.getAllAZUUIDs();
    for (Iterator<NodeDetails> it = nodes.iterator(); it.hasNext(); ) {
      NodeDetails node = it.next();
      if (node.isInPlacement(cluster.uuid) && !existingAZs.contains(node.azUuid)) {
        if (universe == null || node.state == ToBeAdded) {
          // Just removing it - it doesn't still exist.
          it.remove();
        } else {
          if (node.isActive() && !node.isInTransit()) {
            node.state = NodeState.ToBeRemoved;
            if (LOG.isTraceEnabled()) {
              LOG.trace("Removing node from removed AZ [{}].", node);
            }
          } else if (node.state != NodeState.ToBeRemoved) {
            throw new PlatformServiceException(
                BAD_REQUEST,
                String.format(
                    "Cannot remove AZ: it has inactive node %s in state %s",
                    node.nodeName, node.state));
          }
        }
      }
    }
  }

  private static NodeState getNodeState(Universe universe, String nodeName) {
    NodeDetails node = universe.getNode(nodeName);
    return node == null ? null : node.state;
  }

  private static long getNumTserverNodes(Collection<NodeDetails> nodeDetailsSet) {
    return nodeDetailsSet.stream().filter(n -> n.isTserver).count();
  }

  /**
   * This function helps to remove not intended regions in the placement.
   *
   * @param placementInfo The cluster placement info.
   * @param intentRegions Intended regions.
   */
  private static void removeUnusedRegions(
      PlacementInfo placementInfo, Collection<UUID> intentRegions) {
    for (PlacementCloud cloud : placementInfo.cloudList) {
      for (Iterator<PlacementRegion> regionIter = cloud.regionList.iterator();
          regionIter.hasNext(); ) {
        PlacementRegion region = regionIter.next();
        if (intentRegions != null && !intentRegions.contains(region.uuid)) {
          regionIter.remove();
        }
      }
    }
  }

  /**
   * This function helps to remove zones in the placement with zero nodes.
   *
   * @param placementInfo The cluster placement info.
   */
  static Set<UUID> removeUnusedPlacementAZs(PlacementInfo placementInfo) {
    if (placementInfo == null) {
      return Collections.emptySet();
    }
    Set<UUID> result = new HashSet<>();
    for (PlacementCloud cloud : placementInfo.cloudList) {
      Iterator<PlacementRegion> regionIterator = cloud.regionList.iterator();

      while (regionIterator.hasNext()) {
        PlacementRegion region = regionIterator.next();
        Iterator<PlacementAZ> azIter = region.azList.iterator();
        while (azIter.hasNext()) {
          PlacementAZ az = azIter.next();
          if (az.numNodesInAZ == 0) {
            LOG.info("Removing placement AZ {}", az.name);
            azIter.remove();
            result.add(az.uuid);
          }
        }
        if (region.azList.isEmpty()) {
          LOG.info("Removing region without AZs {}", region.name);
          regionIterator.remove();
        }
      }
    }
    return result;
  }

  /** Only the primary cluster runs masters. */
  private static void checkNoMastersOutsidePrimary(Cluster cluster, Collection<NodeDetails> nodes) {
    if (cluster.clusterType == PRIMARY) {
      return;
    }
    List<String> masters =
        nodes.stream()
            .filter(
                n ->
                    n.isMaster
                        || n.masterState == NodeDetails.MasterState.ToStart
                        || n.masterState == NodeDetails.MasterState.Configured)
            .map(n -> n.nodeName != null ? n.nodeName : "nodeIdx " + n.nodeIdx)
            .sorted()
            .collect(Collectors.toList());
    if (!masters.isEmpty()) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          "Only primary cluster nodes can run a master, found masters in "
              + cluster.clusterType
              + " cluster: "
              + masters);
    }
  }

  /**
   * In dedicated mode a node's processes, instance type and device info are resolved from its
   * dedicatedTo, and a node without one is silently handled as a tserver.
   */
  public static void checkDedicatedToIsSet(Cluster cluster, Collection<NodeDetails> nodes) {
    if (!cluster.hasDedicatedNodes()) {
      return;
    }
    List<String> missing =
        nodes.stream()
            .filter(n -> n.dedicatedTo == null && n.state != NodeState.ToBeRemoved)
            .map(n -> n.nodeName != null ? n.nodeName : "nodeIdx " + n.nodeIdx)
            .sorted()
            .collect(Collectors.toList());
    if (!missing.isEmpty()) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          "dedicatedTo must be set for every node of a dedicated cluster, missing for " + missing);
    }
  }

  /**
   * Check to confirm the following after each configure call: - node AZs and placement AZs match. -
   * instance type of all nodes matches. - each node has a unique name. Replicas are placed
   * correctly.
   *
   * @param cluster The cluster whose placement is checked.
   * @param nodes The nodes in this cluster.
   */
  public static void finalSanityCheckConfigure(Cluster cluster, Collection<NodeDetails> nodes) {
    checkDedicatedToIsSet(cluster, nodes);
    checkNoMastersOutsidePrimary(cluster, nodes);
    PlacementInfo placementInfo = cluster.getOverallPlacement();
    Map<UUID, Integer> placementAZToNodeMap = getAzUuidToNumNodes(placementInfo);
    Map<UUID, Integer> nodesAZToNodeMap = getAzUuidToNumNodes(nodes, true);
    if (!nodesAZToNodeMap.equals(placementAZToNodeMap)) {
      String msg = "Nodes are in different AZs compared to placement";
      LOG.error("{}. PlacementAZ={}, nodesAZ={}", msg, placementAZToNodeMap, nodesAZToNodeMap);
      throw new IllegalStateException(msg);
    }
    if (cluster.isGeoPartitioned()) {
      for (UniverseDefinitionTaskParams.PartitionInfo partition : cluster.getPartitions()) {
        if (partition.isDefaultPartition()) {
          checkReplicasDistributionIsCorrect(
              partition.getPlacement(),
              partition.getReplicationFactor(),
              null,
              true /* throwIfIncorrect */);
        }
      }
    } else {
      checkReplicasDistributionIsCorrect(
          placementInfo,
          cluster.userIntent.replicationFactor,
          getDefaultRegion(cluster),
          true /* throwIfIncorrect */);
    }
    if (Util.isKubernetesBased(cluster)) {
      return;
    }
    for (NodeDetails node : nodes) {
      String nodeType = node.cloudInfo.instance_type;
      String instanceType = cluster.userIntent.getInstanceTypeForNode(node);
      if (instanceType != null
          && node.state != NodeDetails.NodeState.ToBeRemoved
          && !instanceType.equals(nodeType)) {
        String msg =
            "Instance type "
                + instanceType
                + " mismatch for "
                + node.nodeName
                + ", expected type "
                + nodeType
                + ".";
        LOG.error(msg);
        throw new IllegalStateException(msg);
      }
    }
  }

  public static Set<UUID> getZonesForMasters(Cluster cluster) {
    if (cluster == null || cluster.clusterType != PRIMARY) {
      return Collections.emptySet();
    }
    if (!CollectionUtils.isEmpty(cluster.getPartitions())) {
      // New universes
      UniverseDefinitionTaskParams.PartitionInfo defaultPartition = cluster.getDefaultPartition();
      return defaultPartition
          .getPlacement()
          .azStream()
          .map(placementAZ -> placementAZ.uuid)
          .collect(Collectors.toSet());
    } else {
      // Old universes
      if (CollectionUtils.isEmpty(cluster.placementInfo.cloudList)) {
        return Collections.emptySet();
      }
      Set<UUID> result = new HashSet<>();
      for (PlacementCloud placementCloud : cluster.placementInfo.cloudList) {
        UUID defaultRegionUUID = placementCloud.defaultRegion;

        for (PlacementRegion placementRegion : placementCloud.regionList) {
          if (defaultRegionUUID == null || placementRegion.uuid.equals(defaultRegionUUID)) {
            placementRegion.azList.stream().map(az -> az.uuid).forEach(result::add);
          }
        }
      }

      return result;
    }
  }

  private static void applyDedicatedModeChanges(
      Universe universe, Cluster cluster, UniverseDefinitionTaskParams taskParams) {
    if (cluster.clusterType != PRIMARY) {
      return;
    }
    Set<NodeDetails> clusterNodes =
        taskParams.nodeDetailsSet.stream()
            .filter(n -> n.placementUuid.equals(cluster.uuid))
            .collect(Collectors.toSet());
    if (cluster.userIntent.dedicatedNodes) {
      if (universe != null && isSwitchingToDedicated(universe, cluster, clusterNodes)) {
        // Mark current masters to ToStop.
        for (NodeDetails clusterNode : clusterNodes) {
          if (clusterNode.isMaster) {
            clusterNode.masterState = NodeDetails.MasterState.ToStop;
          }
        }
      }
      Set<NodeDetails> ephemeralDedicatedMasters =
          clusterNodes.stream()
              .filter(node -> node.dedicatedTo == ServerType.MASTER)
              .filter(node -> node.state == ToBeAdded)
              .collect(Collectors.toSet());

      String masterLeader = universe == null ? "" : universe.getMasterLeaderHostText();
      Set<UUID> zonesForMasters = getZonesForMasters(cluster);
      SelectMastersResult selectMastersResult =
          selectMasters(
              masterLeader,
              taskParams.nodeDetailsSet,
              node -> zonesForMasters.contains(node.azUuid),
              true,
              taskParams.clusters);
      AtomicInteger maxIdx = new AtomicInteger(clusterNodes.size());
      for (NodeDetails removedMaster : selectMastersResult.removedMasters) {
        if (ephemeralDedicatedMasters.contains(removedMaster)) {
          taskParams.nodeDetailsSet.remove(removedMaster);
          maxIdx.decrementAndGet();
        } else {
          removedMaster.state = NodeState.ToBeRemoved;
        }
      }
      for (NodeDetails addedMaster : selectMastersResult.addedMasters) {
        taskParams.nodeDetailsSet.add(addedMaster);
        addedMaster.nodeIdx = maxIdx.incrementAndGet();
      }
      dedicateNodes(taskParams.nodeDetailsSet);
    } else if (isDedicatedModeChanged(cluster, clusterNodes)) { // from dedicated to co-located.
      for (NodeDetails node : clusterNodes) {
        if (node.dedicatedTo == ServerType.MASTER) {
          if (node.state == ToBeAdded) {
            taskParams.nodeDetailsSet.remove(node);
          } else {
            node.state = NodeState.ToBeRemoved;
          }
        }
        node.dedicatedTo = null;
      }
    }
  }

  /**
   * Find a node to be decommissioned, from the given AZ.
   *
   * @param nodes the list of nodes from which to choose the victim.
   * @param targetAZUuid AZ in which the node should be present.
   */
  private static void decommissionNodeInAZ(Collection<NodeDetails> nodes, UUID targetAZUuid) {
    NodeDetails nodeDetails = findNodeInAz(NodeDetails::isActive, nodes, targetAZUuid, false);
    if (nodeDetails == null) {
      LOG.error("Could not find an active node in AZ {}. All nodes: {}.", targetAZUuid, nodes);
      throw new IllegalStateException("Should find an active running tserver.");
    } else {
      nodeDetails.state = NodeDetails.NodeState.ToBeRemoved;
      if (LOG.isTraceEnabled()) {
        LOG.trace("Removing node [{}].", nodeDetails);
      }
    }
  }

  /**
   * Method takes a placementIndex and returns a NodeDetail object for it in order to add a node.
   *
   * @param cluster The current cluster.
   * @param index The placement index combination.
   * @param nodeIdx Node index to be used in node name.
   * @param zoneMap Per-AZ zone cache.
   * @return a NodeDetails object.
   */
  private static NodeDetails createNodeDetailsWithPlacementIndex(
      Cluster cluster,
      Collection<NodeDetails> nodeDetailsSet,
      PlacementIndexes index,
      int nodeIdx,
      Map<UUID, AvailabilityZone> zoneMap) {
    NodeDetails nodeDetails = new NodeDetails();
    // Note: node name is set during customer task run time.
    // Set the cluster.
    nodeDetails.placementUuid = cluster.uuid;
    // Set the cloud.
    PlacementCloud placementCloud = cluster.placementInfo.cloudList.get(index.cloudIdx);
    nodeDetails.cloudInfo = new CloudSpecificInfo();
    nodeDetails.cloudInfo.cloud = placementCloud.code;
    // Set the region.
    PlacementRegion placementRegion = placementCloud.regionList.get(index.regionIdx);
    nodeDetails.cloudInfo.region = placementRegion.code;
    // Set ybPrebuiltAmi for region
    for (NodeDetails existingNode : nodeDetailsSet) {
      if (existingNode.getRegion().equals(placementRegion.code)) {
        nodeDetails.ybPrebuiltAmi = existingNode.ybPrebuiltAmi;
        break;
      }
    }
    // Set the AZ and the subnet.
    PlacementAZ placementAZ = placementRegion.azList.get(index.azIdx);
    nodeDetails.azUuid = placementAZ.uuid;
    nodeDetails.cloudInfo.az = placementAZ.name;
    nodeDetails.cloudInfo.subnet_id = placementAZ.subnet;
    nodeDetails.cloudInfo.secondary_subnet_id = placementAZ.secondarySubnet;
    // In case placement lacks subnet/secondarySubnet information, we have to get it from zone.
    if (placementAZ.subnet == null) {
      AvailabilityZone zone =
          zoneMap.computeIfAbsent(
              placementAZ.uuid, (uuid) -> AvailabilityZone.getOrBadRequest(uuid));
      nodeDetails.cloudInfo.subnet_id = zone.getSubnet();
    }
    if (placementAZ.secondarySubnet == null) {
      AvailabilityZone zone =
          zoneMap.computeIfAbsent(
              placementAZ.uuid, (uuid) -> AvailabilityZone.getOrBadRequest(uuid));
      nodeDetails.cloudInfo.secondary_subnet_id = zone.getSecondarySubnet();
    }

    nodeDetails.cloudInfo.instance_type = cluster.userIntent.getInstanceTypeForNode(nodeDetails);
    nodeDetails.cloudInfo.assignPublicIP = cluster.userIntent.assignPublicIP;
    nodeDetails.cloudInfo.useTimeSync = cluster.userIntent.useTimeSync;
    // Set the tablet server role to true.
    nodeDetails.isTserver = true;
    // Set the node id.
    nodeDetails.nodeIdx = nodeIdx;
    // We are ready to add this node.
    nodeDetails.state = ToBeAdded;
    nodeDetails.disksAreMountedByUUID = true;
    if (LOG.isTraceEnabled()) {
      LOG.trace(
          "Placed new node [{}] at cloud:{}, region:{}, az:{}. uuid {}.",
          nodeDetails,
          index.cloudIdx,
          index.regionIdx,
          index.azIdx,
          nodeDetails.azUuid);
    }

    return nodeDetails;
  }

  public static NodeDetails createDedicatedMasterNode(
      NodeDetails exampleNode, UserIntent userIntent) {
    String instanceType = userIntent.getInstanceType(ServerType.MASTER, exampleNode.getAzUuid());
    NodeDetails result = exampleNode.clone();
    result.cloudInfo.private_ip = null;
    result.cloudInfo.secondary_private_ip = null;
    result.cloudInfo.public_ip = null;
    result.cloudInfo.instance_type = instanceType;
    result.dedicatedTo = ServerType.MASTER;
    result.isTserver = false;
    result.isMaster = true;
    result.masterState = NodeDetails.MasterState.ToStart;
    result.state = ToBeAdded;
    result.nodeIdx = -1; // Erasing index.
    result.nodeName = null;
    result.nodeUuid = null;
    return result;
  }

  public static NodeDetails createToBeAddedNode(Universe universe, NodeDetails templateNode) {
    NodeDetails newNode = new NodeDetails();
    newNode.cloudInfo = new CloudSpecificInfo();
    newNode.ybPrebuiltAmi = templateNode.ybPrebuiltAmi;
    newNode.placementUuid = templateNode.placementUuid;
    newNode.azUuid = templateNode.azUuid;

    newNode.disksAreMountedByUUID = true;
    newNode.isMaster = templateNode.isMaster;
    newNode.isTserver = templateNode.isTserver;

    if (!newNode.isMaster && !newNode.isTserver) {
      Cluster cluster = universe.getCluster(templateNode.placementUuid);
      if (cluster == null) {
        throw new IllegalStateException(
            "Cluster for " + templateNode.nodeName + " node is not found");
      }
      ServerType dedicatedTo = cluster.getDedicatedTo(templateNode);
      if (dedicatedTo != null) {
        if (dedicatedTo == ServerType.TSERVER) {
          newNode.isTserver = true;
        } else if (dedicatedTo == ServerType.MASTER) {
          newNode.isMaster = true;
        }
      } else {
        newNode.isTserver = true;
      }
    }
    if (newNode.isMaster) {
      newNode.masterState = NodeDetails.MasterState.ToStart;
    }

    newNode.state = ToBeAdded;

    if (templateNode.cloudInfo == null) {
      throw new RuntimeException(
          String.format(
              "Node to be copied is missing cloudInfo. Node template name: %s",
              templateNode.getNodeName()));
    }

    newNode.cloudInfo.region = templateNode.cloudInfo.region;
    newNode.cloudInfo.cloud = templateNode.cloudInfo.cloud;
    newNode.cloudInfo.az = templateNode.cloudInfo.az;
    newNode.cloudInfo.subnet_id = templateNode.cloudInfo.subnet_id;
    newNode.cloudInfo.secondary_subnet_id = templateNode.cloudInfo.secondary_subnet_id;
    newNode.cloudInfo.instance_type = templateNode.cloudInfo.instance_type;
    newNode.cloudInfo.assignPublicIP = templateNode.cloudInfo.assignPublicIP;
    newNode.cloudInfo.useTimeSync = templateNode.cloudInfo.useTimeSync;

    return newNode;
  }

  public static class SelectMastersResult {
    public static final SelectMastersResult NONE = new SelectMastersResult();
    public Set<NodeDetails> addedMasters;
    public Set<NodeDetails> removedMasters;

    public SelectMastersResult() {
      addedMasters = new HashSet<>();
      removedMasters = new HashSet<>();
    }
  }

  public static SelectMastersResult selectMasters(
      String masterLeader,
      Collection<NodeDetails> allNodes,
      @NonNull Predicate<NodeDetails> filterToPutMasters,
      boolean applySelection,
      Collection<Cluster> clusters) {
    boolean geoPartitioned =
        clusters.stream()
            .filter(c -> c.clusterType == PRIMARY)
            .findFirst()
            .get()
            .isGeoPartitioned();
    return selectMasters(
        masterLeader, allNodes, filterToPutMasters, geoPartitioned, applySelection, clusters);
  }

  /**
   * Select masters according to given replication factor, regions and zones.<br>
   * Step 1. Each region should have at least one master (replicationFactor >= number of regions).
   * Placing one master into the biggest zone of each region.<br>
   * Step 2. Trying to place one master into each zone which doesn't have masters yet.<br>
   * Step 3. If some unallocated masters are left, placing them across all the zones proportionally
   * to the number of free nodes in the zone. Step 4. Master-leader is always preserved.
   *
   * @param masterLeader IP-address of the master-leader.
   * @param allNodes List of nodes of a universe.
   * @param filterToPutMasters Filter to choose available nodes for masters.
   * @param isGeoPartitioned Whether cluster is geo partitioned.
   * @param applySelection If we need to apply the changes to the masters flags immediately.
   * @param clusters Clusters of universe
   * @return Instance of type SelectMastersResult with two lists of nodes - where we need to start
   *     and where we need to stop Masters. List of masters to be stopped doesn't include nodes
   *     which are going to be removed completely.
   */
  public static SelectMastersResult selectMasters(
      String masterLeader,
      Collection<NodeDetails> allNodes,
      @NonNull Predicate<NodeDetails> filterToPutMasters,
      boolean isGeoPartitioned,
      boolean applySelection,
      Collection<Cluster> clusters) {
    Cluster cluster = clusters.stream().filter(c -> c.clusterType == PRIMARY).findFirst().get();
    List<NodeDetails> nodes =
        allNodes.stream().filter(n -> n.isInPlacement(cluster.uuid)).collect(Collectors.toList());
    UserIntent userIntent = cluster.userIntent;
    final int replicationFactor = userIntent.replicationFactor;
    final boolean dedicatedNodes = userIntent.dedicatedNodes;
    LOG.info(
        "selectMasters for nodes {}, rf={}, dedicated={}",
        nodes,
        replicationFactor,
        dedicatedNodes);

    Map<RegionWithAz, Integer> tserversByZone = new HashMap<>();
    Map<RegionWithAz, Integer> mastersByZone = new HashMap<>();
    // Mapping nodes to pairs <region, zone>.
    Map<RegionWithAz, List<NodeDetails>> zoneToNodes = new HashMap<>();
    Map<RegionWithAz, Integer> availableForMastersNodes = new HashMap<>();
    AvailableNodeTracker availableNodeTracker =
        new AvailableNodeTracker(cluster.uuid, clusters, allNodes);
    AtomicInteger numCandidates = new AtomicInteger(0);
    nodes.stream()
        .filter(NodeDetails::isActive)
        .filter(n -> n.autoSyncMasterAddrs == false)
        .forEach(
            node -> {
              CloudType cloudType = cluster.getProviderCloudType(node);
              RegionWithAz zone = new RegionWithAz(node.cloudInfo.region, node.cloudInfo.az);
              zoneToNodes.computeIfAbsent(zone, z -> new ArrayList<>()).add(node);
              if (node.isTserver) {
                tserversByZone.merge(zone, 1, Integer::sum);
              }
              if (node.isMaster && node.masterState != NodeDetails.MasterState.ToStop) {
                mastersByZone.merge(zone, 1, Integer::sum);
              }
              if (filterToPutMasters.test(node)) {
                if (dedicatedNodes && cloudType == CloudType.onprem) {
                  // First time meeting this zone.
                  if (!availableForMastersNodes.containsKey(zone)) {
                    // No need more than rf.
                    int available =
                        Math.min(
                            replicationFactor,
                            availableNodeTracker.getAvailableForZone(
                                node.azUuid, ServerType.MASTER));
                    availableForMastersNodes.put(zone, available);
                    numCandidates.addAndGet(available);
                  }
                  // We should treat current master nodes as available for master.
                  // Otherwise these masters could be stopped and moved to another zone.
                  if (node.isMaster) {
                    availableForMastersNodes.merge(zone, 1, Integer::sum);
                    numCandidates.incrementAndGet();
                  }
                } else if (node.isTserver) {
                  availableForMastersNodes.merge(zone, 1, Integer::sum);
                  numCandidates.incrementAndGet();
                }
              }
            });
    new ArrayList<>(availableForMastersNodes.entrySet())
        .stream()
            .filter(e -> e.getValue() == 0)
            .forEach(e -> availableForMastersNodes.remove(e.getKey()));

    if (replicationFactor > numCandidates.get()) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          String.format(
              "Could not pick %d masters, only %d nodes available. Nodes info: %s",
              replicationFactor, numCandidates.get(), nodes));
    }

    if (dedicatedNodes
        && zoneToNodes.keySet().size() <= replicationFactor
        && !isGeoPartitioned) { // Non geo-partitioning
      int minZonesToSpread = Math.min(replicationFactor, zoneToNodes.keySet().size());
      if (availableForMastersNodes.keySet().size() < minZonesToSpread) {
        throw new PlatformServiceException(
            BAD_REQUEST,
            String.format(
                "Could not create %d masters in %d zones, only %d zones with masters"
                    + " available. Nodes info: %s",
                replicationFactor,
                minZonesToSpread,
                availableForMastersNodes.keySet().size(),
                nodes));
      }
    }

    // All pairs region-az.
    List<RegionWithAz> zones = new ArrayList<>(zoneToNodes.keySet());
    // Sorting zones - larger zones are going at first. If two zones have the
    // same size, the priority has a zone which already has a master. This
    // guarantees that initial seeding of masters (one per region) will use a zone
    // which already has the master. If masters counts are the same, then simply
    // sorting zones by name.
    zones.sort(
        Comparator.comparing((RegionWithAz z) -> tserversByZone.getOrDefault(z, 0))
            .thenComparing((RegionWithAz z) -> mastersByZone.getOrDefault(z, 0))
            .reversed()
            .thenComparing(RegionWithAz::getZone));

    Map<RegionWithAz, Integer> allocatedMastersRgAz =
        getIdealMasterAlloc(
            replicationFactor,
            zones.stream()
                .filter(availableForMastersNodes::containsKey)
                .collect(Collectors.toList()),
            availableForMastersNodes,
            numCandidates.get());

    SelectMastersResult result = new SelectMastersResult();
    // Processing allocations - filling the result structure with candidates to add
    // or remove masters.
    for (RegionWithAz zone : zones) {
      processMastersSelection(
          masterLeader,
          zoneToNodes.get(zone),
          allocatedMastersRgAz.getOrDefault(zone, 0),
          dedicatedNodes,
          node -> {
            NodeDetails nodeToAdd = node;
            if (dedicatedNodes) {
              nodeToAdd = createDedicatedMasterNode(node, userIntent);
            } else if (applySelection) {
              nodeToAdd.isMaster = true;
            }
            result.addedMasters.add(nodeToAdd);
          },
          node -> {
            result.removedMasters.add(node);
            if (dedicatedNodes) {
              if (node.dedicatedTo != null) {
                node.state = NodeState.ToBeRemoved;
              } else {
                node.masterState = NodeDetails.MasterState.ToStop;
              }
            } else if (applySelection) {
              node.isMaster = false;
            }
          });
    }

    LOG.info("selectMasters result: master-leader={}, nodes={}", masterLeader, nodes);
    return result;
  }

  /**
   * Makes actual allocation of masters.
   *
   * @param mastersToAllocate How many masters to allocate;
   * @param zones List of <region, zones> pairs sorted by nodes count;
   * @param availableNodes Map of counts of available nodes (to start master) per zone;
   * @param numCandidates Overall count of nodes across all the zones.
   * @return Map of AZs and how many masters to allocate per each zone.
   */
  private static Map<RegionWithAz, Integer> getIdealMasterAlloc(
      int mastersToAllocate,
      List<RegionWithAz> zones,
      Map<RegionWithAz, Integer> availableNodes,
      int numCandidates) {

    // Map with allocations per region+az.
    Map<RegionWithAz, Integer> allocatedMastersRgAz = new HashMap<>();
    if (mastersToAllocate == 0) {
      return allocatedMastersRgAz;
    }

    // Map with allocations per region.
    Set<String> regionsWithMaster = new HashSet<>();

    // 1. Each region should have at least one master.
    int mastersLeft = mastersToAllocate;
    for (RegionWithAz zone : zones) {
      if (!regionsWithMaster.contains(zone.getRegion())) {
        regionsWithMaster.add(zone.getRegion());
        allocatedMastersRgAz.put(zone, 1);
        if (--mastersLeft == 0) break;
      } else {
        allocatedMastersRgAz.put(zone, 0);
      }
    }

    // 2. Each zone should have master if it doesn't.
    for (RegionWithAz zone : zones) {
      if (mastersLeft == 0) break;
      if (allocatedMastersRgAz.get(zone) == 0) {
        allocatedMastersRgAz.put(zone, 1);
        mastersLeft--;
      }
    }

    // 3. Other masters are seeded proportionally.
    if (mastersLeft > 0) {
      // mastersPerNode = mastersLeft / freeNodesLeft
      int mastersAssigned = mastersToAllocate - mastersLeft;
      double mastersPerNode = (double) mastersLeft / (numCandidates - mastersAssigned);
      for (RegionWithAz zone : zones) {
        if (mastersLeft == 0) break;
        int freeNodesInAZ = availableNodes.get(zone) - allocatedMastersRgAz.get(zone);
        if (freeNodesInAZ > 0) {
          int toAllocate = (int) Math.round(freeNodesInAZ * mastersPerNode);
          toAllocate = Math.min(toAllocate, mastersLeft);
          mastersLeft -= toAllocate;
          allocatedMastersRgAz.put(zone, allocatedMastersRgAz.get(zone) + toAllocate);
        }
      }

      // Math.round can leave more than one master unplaced (RF 9 across 6 zones
      // leaves two). Keep seeding, in zone priority order, while a zone has a free node.
      while (mastersLeft > 0) {
        boolean placed = false;
        for (RegionWithAz zone : zones) {
          if (mastersLeft == 0) {
            break;
          }
          if (availableNodes.get(zone) > allocatedMastersRgAz.get(zone)) {
            allocatedMastersRgAz.put(zone, allocatedMastersRgAz.get(zone) + 1);
            mastersLeft--;
            placed = true;
          }
        }
        if (!placed) {
          break;
        }
      }
    }
    return allocatedMastersRgAz;
  }

  /**
   * Checks that we have exactly mastersCount masters in the group. If needed, excessive masters are
   * removed or additional masters are added. States of the nodes are not checked - assumed that all
   * the nodes are active.
   *
   * @param masterLeader
   * @param nodes
   * @param mastersCount
   * @param dedicatedNodes when true, each added master is a new node cloned from one in this zone
   * @param addMasterCallback
   * @param removeMasterCallback
   */
  private static void processMastersSelection(
      String masterLeader,
      List<NodeDetails> nodes,
      int mastersCount,
      boolean dedicatedNodes,
      Consumer<NodeDetails> addMasterCallback,
      Consumer<NodeDetails> removeMasterCallback) {
    Predicate<NodeDetails> isMaster =
        (node) -> node.isMaster && node.masterState != NodeDetails.MasterState.ToStop;
    long existingMastersCount = nodes.stream().filter(isMaster).count();
    for (NodeDetails node : nodes) {
      if (mastersCount == existingMastersCount) {
        break;
      }
      if (existingMastersCount < mastersCount && !isMaster.test(node)) {
        existingMastersCount++;
        addMasterCallback.accept(node);
      } else
      // If the node is a master-leader and we don't need to remove all the masters
      // from the zone, we are going to save it. If (mastersCount == 0) - removing all
      // the masters in this zone.
      if (existingMastersCount > mastersCount
          && isMaster.test(node)
          && (!Objects.equals(masterLeader, node.cloudInfo.private_ip) || (mastersCount == 0))) {
        existingMastersCount--;
        removeMasterCallback.accept(node);
      }
    }
    // Onprem dedicated masters are taken from the free-node pool, which can be larger than the
    // number of tservers (or existing masters) in the zone. The loop above can only emit one new
    // master per node it sees, so reuse one node as a placement template for the rest.
    if (dedicatedNodes && existingMastersCount < mastersCount && !nodes.isEmpty()) {
      NodeDetails templateNode = nodes.get(0);
      while (existingMastersCount < mastersCount) {
        existingMastersCount++;
        addMasterCallback.accept(templateNode);
      }
    }
  }

  @VisibleForTesting
  static void verifyMastersSelection(Collection<NodeDetails> nodes, int replicationFactor) {
    verifyMastersSelection(nodes, replicationFactor, SelectMastersResult.NONE);
  }

  public static void verifyMastersSelection(
      Collection<NodeDetails> nodes, int replicationFactor, SelectMastersResult selection) {
    int allocatedMasters =
        (int)
            nodes.stream()
                .filter(
                    n ->
                        (n.state == NodeState.Live || n.state == ToBeAdded)
                            && n.isMaster
                            && n.masterState != NodeDetails.MasterState.ToStop
                            && !selection.removedMasters.contains(n)
                            && !selection.addedMasters.contains(n))
                .count();
    if (allocatedMasters + selection.addedMasters.size() != replicationFactor) {
      throw new RuntimeException(
          String.format(
              "Wrong masters allocation detected. Expected masters %d, found %d + added %d."
                  + " Nodes are %s",
              replicationFactor, allocatedMasters, selection.addedMasters.size(), nodes));
    }
  }

  // Select the number of masters per AZ (Used in kubernetes).
  public static void selectNumMastersAZ(
      PlacementInfo pi, int numTotalMasters, Set<UUID> zonesForMasters) {
    Queue<PlacementAZ> zones = new LinkedList<>();
    int numRegionsCompleted = 0;
    int idx = 0;
    // We currently only support one cloud per deployment.
    assert pi.cloudList.size() == 1;
    PlacementCloud pc = pi.cloudList.get(0);
    // Ensure RF is first set to 0.
    pi.azStream().forEach(az -> az.replicationFactor = 0);
    // Create a queue of zones for placing masters.
    while (numRegionsCompleted != pc.regionList.size() && zones.size() < numTotalMasters) {
      for (PlacementRegion pr : pc.regionList) {
        if (idx == pr.azList.size()) {
          numRegionsCompleted++;
          continue;
        } else if (idx > pr.azList.size()) {
          continue;
        }
        if (zonesForMasters.contains(pr.azList.get(idx).uuid)) {
          zones.add(pr.azList.get(idx));
        }
      }
      idx++;
    }
    // Now place the masters.
    while (numTotalMasters > 0) {
      if (zones.isEmpty()) {
        throw new IllegalStateException(
            "No zones left to place masters. Not enough tserver nodes selected");
      }
      PlacementAZ az = zones.remove();
      az.replicationFactor++;
      numTotalMasters--;
      // If there are more tservers in the zone, this can take more masters if needed.
      if (az.replicationFactor < az.numNodesInAZ) {
        zones.add(az);
      }
    }
  }

  // Check if there are multiple zones for deployment.
  public static boolean isMultiAZ(PlacementInfo pi) {
    if (pi.cloudList.size() > 1) {
      return true;
    }

    for (PlacementCloud pc : pi.cloudList) {
      if (pc.regionList.size() > 1) {
        return true;
      }

      for (PlacementRegion pr : pc.regionList) {
        if (pr.azList.size() > 1) {
          return true;
        }
      }
    }

    return false;
  }

  // Check if there are multiple zones for deployment in the provider config.
  public static boolean isMultiAZ(Provider provider) {
    List<Region> regionList = Region.getByProvider(provider.getUuid());
    if (regionList.size() > 1) {
      return true;
    }

    Region region = regionList.get(0);
    if (region == null) {
      throw new RuntimeException("No Regions found");
    }

    List<AvailabilityZone> azList = AvailabilityZone.getAZsForRegion(region.getUuid());

    return azList.size() > 1;
  }

  // Get the zones with the number of masters for each zone.
  public static Map<UUID, Integer> getNumMasterPerAZ(PlacementInfo pi) {
    return pi.azStream().collect(Collectors.toMap(pa -> pa.uuid, pa -> pa.replicationFactor));
  }

  // Get the zones with the number of tservers for each zone.
  public static Map<UUID, Integer> getNumTServerPerAZ(PlacementInfo pi) {
    return pi.cloudList.stream()
        .flatMap(pc -> pc.regionList.stream())
        .flatMap(pr -> pr.azList.stream())
        .collect(Collectors.toMap(pa -> pa.uuid, pa -> pa.numNodesInAZ));
  }

  // Returns the start index for provisioning new nodes based on the current maximum node index
  // across existing nodes. If called for a new universe being created, then it will return a
  // start index of 1.
  public static int getStartIndex(Collection<NodeDetails> nodes) {
    int maxNodeIdx = 0;
    for (NodeDetails node : nodes) {
      if (node.state != ToBeAdded && node.nodeIdx > maxNodeIdx) {
        maxNodeIdx = node.nodeIdx;
      }
    }

    return maxNodeIdx + 1;
  }

  // Returns the start index for provisioning new nodes based on the current maximum node index.
  public static int getNextIndexToConfigure(Collection<NodeDetails> existingNodes) {
    int maxNodeIdx = 0;
    if (existingNodes != null) {
      for (NodeDetails node : existingNodes) {
        if (node.nodeIdx > maxNodeIdx) {
          maxNodeIdx = node.nodeIdx;
        }
      }
    }

    return maxNodeIdx + 1;
  }

  /**
   * Modifying current placement according to new user intent. In case of shrink - removing zones
   * with least masters and tservers. In case of expand - keeping all zones with permanent nodes
   * (not ToBeAdded or ToBeRemoved) Placement could be kept unchanged if there is no room for
   * improvement (every zone has at least one permanent node or number of permanent nodes is equal
   * to numNodes).
   *
   * @param cluster
   * @param neededZoneCount
   * @param removedZones
   * @param allClusters
   * @param nodeDetailsSet
   */
  private static void modifyCurrentPlacement(
      Cluster cluster,
      int neededZoneCount,
      Set<UUID> removedZones,
      List<Cluster> allClusters,
      Set<NodeDetails> nodeDetailsSet) {
    AvailableNodeTracker availableNodeTracker =
        new AvailableNodeTracker(cluster.uuid, allClusters, nodeDetailsSet);
    Map<UUID, PlacementAZ> placementAZMap = getPlacementAZMap(cluster.placementInfo);
    Map<UUID, Integer> tserverCount = new HashMap<>();
    Map<UUID, Integer> masterCount = new HashMap<>();
    AtomicInteger liveTserverCount = new AtomicInteger();
    Set<UUID> currentLiveZones = new HashSet<>();
    Set<NodeDetails> currentLiveNodes =
        nodeDetailsSet.stream()
            .filter(n -> Objects.equals(n.placementUuid, cluster.uuid))
            .filter(n -> placementAZMap.containsKey(n.getAzUuid()))
            .filter(n -> n.state != NodeState.ToBeRemoved && !removedZones.contains(n.azUuid))
            .filter(n -> n.state != ToBeAdded)
            .peek(
                n -> {
                  if (n.isMaster) {
                    masterCount.merge(n.getAzUuid(), 1, Integer::sum);
                  }
                  if (n.isTserver) {
                    liveTserverCount.incrementAndGet();
                    tserverCount.merge(n.getAzUuid(), 1, Integer::sum);
                  }
                  currentLiveZones.add(n.getAzUuid());
                })
            .collect(Collectors.toSet());
    if (neededZoneCount >= placementAZMap.size()) {
      // Expand.
      if (liveTserverCount.get() >= cluster.userIntent.numNodes) {
        LOG.debug(
            "Cannot modify current placement, live nodes {} numNodes {}",
            liveTserverCount.get(),
            cluster.userIntent.numNodes);
        return;
      }
      if (currentLiveZones.size() == neededZoneCount) {
        LOG.debug(
            "Cannot modify current placement, already have {} zones", currentLiveZones.size());
        return;
      }
      Set<NodeDetails> nodes =
          nodeDetailsSet.stream()
              .filter(
                  n ->
                      !Objects.equals(n.placementUuid, cluster.uuid)
                          || currentLiveNodes.contains(n))
              .collect(Collectors.toSet());
      availableNodeTracker = new AvailableNodeTracker(cluster.uuid, allClusters, nodes);
      Map<UUID, List<UUID>> availableAZs =
          getAvailableAZsByRegion(cluster.userIntent, removedZones, availableNodeTracker);
      Set<UUID> currentRegionUUIDs = getAllRegionUUIDs(currentLiveNodes);
      // Order doesn't really matter for current nodes.
      LinkedHashSet<UUID> allAZsSet =
          currentLiveNodes.stream()
              .map(az -> az.getAzUuid())
              .collect(Collectors.toCollection(LinkedHashSet::new));
      // Adding zones from other regions.
      appendAZsForRegions(allAZsSet, currentRegionUUIDs, availableAZs);
      // Adding zones from current regions.
      appendAZsForRegions(allAZsSet, Collections.emptySet(), availableAZs);
      // Setting node count to minimal (only live nodes).
      placementAZMap
          .values()
          .forEach(az -> az.numNodesInAZ = tserverCount.getOrDefault(az.uuid, 0));
      List<UUID> targetAZs =
          new ArrayList<>(allAZsSet).subList(0, Math.min(neededZoneCount, allAZsSet.size()));
      int availableCnt = cluster.userIntent.numNodes - liveTserverCount.get();
      for (UUID zoneId : targetAZs) {
        if (availableCnt == 0) {
          break;
        }
        PlacementAZ placementAZ = placementAZMap.get(zoneId);
        if (placementAZ != null) {
          if (placementAZ.numNodesInAZ == 0) {
            placementAZ.numNodesInAZ = 1;
            availableCnt--;
          }
        } else {
          addPlacementZone(zoneId, cluster.placementInfo);
          availableNodeTracker.acquire(zoneId);
          availableCnt--;
        }
      }

    } else {
      // Shrink.
      cluster
          .placementInfo
          .azStream()
          .sorted(
              Comparator.<PlacementAZ>comparingInt(p -> masterCount.getOrDefault(p.uuid, 0))
                  .thenComparingInt(p -> tserverCount.getOrDefault(p.uuid, 0))
                  .thenComparing(p -> p.isAffinitized))
          .limit(placementAZMap.size() - neededZoneCount)
          .forEach(p -> p.numNodesInAZ = 0);
    }
    removeUnusedZonesAndRegions(cluster.placementInfo, cluster.userIntent.regionList);
    availableNodeTracker.markExcessiveAsFree(cluster.placementInfo);
    int countByPlacement = getNodeCountInPlacement(cluster.placementInfo);
    if (countByPlacement != cluster.userIntent.numNodes) {
      applyDeltaNodes(
          cluster.userIntent.numNodes - countByPlacement,
          cluster.placementInfo,
          cluster.userIntent,
          availableNodeTracker,
          false);
    }
  }

  public static PlacementInfo getPlacementInfo(
      ClusterType clusterType,
      UserIntent userIntent,
      int intentZones,
      @Nullable UUID defaultRegionUUID,
      Collection<UUID> skipZones) {
    Cluster cluster = new Cluster(PRIMARY, userIntent);
    return getPlacementInfo(
        clusterType,
        userIntent,
        intentZones,
        defaultRegionUUID,
        skipZones,
        new AvailableNodeTracker(
            cluster.uuid, Collections.singletonList(cluster), Collections.emptyList()));
  }

  // Returns the AZ placement info for the node in the user intent. It chooses a maximum of
  // RF zones for the placement.
  public static PlacementInfo getPlacementInfo(
      ClusterType clusterType,
      UserIntent userIntent,
      int intentZones,
      @Nullable UUID defaultRegionUUID,
      Collection<UUID> skipZones,
      AvailableNodeTracker availableNodeTracker) {
    if (userIntent == null) {
      LOG.info("No placement due to null userIntent.");

      return null;
    } else if (userIntent.regionList == null || userIntent.regionList.isEmpty()) {
      LOG.info("No placement due to null or empty regions.");

      return null;
    }

    verifyNumNodesAndRF(clusterType, userIntent.numNodes, userIntent.replicationFactor);

    // Make sure the preferred region is in the list of user specified regions.
    if (userIntent.preferredRegion != null
        && !userIntent.regionList.contains(userIntent.preferredRegion)) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          "Preferred region " + userIntent.preferredRegion + " not in user region list.");
    }

    Map<UUID, List<UUID>> azByRegionMap =
        getAvailableAZsByRegion(userIntent, skipZones, availableNodeTracker);

    LinkedHashSet<UUID> allAzsInRegions = new LinkedHashSet<>();
    Set<UUID> defaultRegions = Collections.emptySet();
    if (defaultRegionUUID != null) {
      allAzsInRegions.addAll(
          azByRegionMap.getOrDefault(defaultRegionUUID, Collections.emptyList()));
      defaultRegions = Collections.singleton(defaultRegionUUID);
    }
    appendAZsForRegions(allAzsInRegions, defaultRegions, azByRegionMap);

    if (allAzsInRegions.isEmpty()) {
      // This code path should be accessible for a single provider only
      String instanceType =
          userIntent.getBaseInstanceType(userIntent.maybeGetSingleProviderUUID().get());
      throw new PlatformServiceException(
          INTERNAL_SERVER_ERROR,
          String.format(
              "Couldn't find available nodes with type %s for given regions: %s",
              instanceType, userIntent.regionList.toString()));
    }

    int numZones = Math.min(intentZones, userIntent.replicationFactor);
    LOG.info(
        "numRegions={}, numAzsInRegions={}, zonesIntended={}",
        userIntent.regionList.size(),
        allAzsInRegions.size(),
        numZones);

    // Create the placement info object.
    PlacementInfo placementInfo = new PlacementInfo();
    List<UUID> allAzsList = new ArrayList<>(allAzsInRegions);
    for (int i = 0; i < Math.min(numZones, allAzsList.size()); i++) {
      UUID zoneId = allAzsList.get(i);
      addPlacementZone(zoneId, placementInfo);
      availableNodeTracker.acquire(zoneId);
    }
    int delta = userIntent.numNodes - (int) placementInfo.azStream().count();
    if (delta > 0) {
      applyDeltaNodes(delta, placementInfo, userIntent, availableNodeTracker, false);
      setPerAZRF(placementInfo, userIntent.replicationFactor, defaultRegionUUID);
    }

    return placementInfo;
  }

  private static void appendAZsForRegions(
      LinkedHashSet<UUID> azList, Set<UUID> excludedRegions, Map<UUID, List<UUID>> azByRegionMap) {
    ArrayListMultimap<UUID, UUID> multimap = ArrayListMultimap.create();
    azByRegionMap.forEach(
        (regUUID, azs) -> {
          if (!excludedRegions.contains(regUUID)) {
            multimap.putAll(regUUID, azs);
          }
        });
    while (!multimap.isEmpty()) {
      for (UUID regionUUID : new ArrayList<>(multimap.keySet())) {
        List<UUID> regionAzs = multimap.get(regionUUID);
        azList.add(regionAzs.remove(0));
      }
    }
  }

  private static Map<UUID, List<UUID>> getAvailableAZsByRegion(
      UserIntent userIntent,
      Collection<UUID> skipZones,
      AvailableNodeTracker availableNodeTracker) {

    // We would group the zones by region and the corresponding nodes, and use
    // this map for subsequent calls, instead of recomputing the list every time.
    Map<UUID, List<UUID>> azByRegionMap = new HashMap<>();
    Map<UUID, Integer> counts = new HashMap<>();
    for (UUID regionUuid : userIntent.regionList) {
      List<UUID> zones =
          AvailabilityZone.getAZsForRegion(regionUuid).stream()
              .peek(
                  az -> {
                    counts.put(
                        az.getUuid(), availableNodeTracker.getAvailableForZone(az.getUuid()));
                  })
              .filter(
                  az -> {
                    boolean res = counts.get(az.getUuid()) > 0;
                    if (!res) {
                      LOG.debug("Skipping {} as no available nodes", az.getName());
                    }
                    return res;
                  })
              .filter(az -> !skipZones.contains(az.getUuid()))
              .sorted(
                  Comparator.<AvailabilityZone>comparingInt(
                          az -> Integer.MAX_VALUE - counts.get(az.getUuid()))
                      .thenComparing(AvailabilityZone::getName))
              .map(az -> az.getUuid())
              .collect(Collectors.toList());
      if (!zones.isEmpty()) {
        // TODO: sort zones by instance type
        azByRegionMap.put(regionUuid, zones);
      }
    }
    return azByRegionMap;
  }

  public static long getNumMasters(Set<NodeDetails> nodes) {
    return nodes.stream().filter(n -> n.isMaster).count();
  }

  // Return the count of master nodes which are considered active (for ex., not ToBeRemoved).
  public static long getNumActiveMasters(Set<NodeDetails> nodes) {
    return nodes.stream().filter(n -> n.isMaster && n.isActive()).count();
  }

  public static PlacementAZ addPlacementZone(UUID zone, PlacementInfo placementInfo) {
    return addPlacementZone(zone, placementInfo, 1 /* rf */, 1 /* numNodes */);
  }

  public static PlacementAZ addPlacementZone(
      UUID zone, PlacementInfo placementInfo, int rf, int numNodes) {
    return addPlacementZone(zone, placementInfo, rf, numNodes, true);
  }

  // addPlacementZone does not add the stsIndex for master/tserver, callsites using this method
  // should set the stsIndex for master/tserver after calling this method.
  public static PlacementAZ addPlacementZone(
      UUID zone, PlacementInfo placementInfo, int rf, int numNodes, boolean isAffinitized) {
    // Get the zone, region and cloud.
    AvailabilityZone az = AvailabilityZone.get(zone);
    Region region = az.getRegion();
    Provider cloud = region.getProvider();
    if (LOG.isTraceEnabled()) {
      LOG.trace(
          "provider {} ({}), region {} ({}), zone {} ({})",
          cloud.getCode(),
          cloud.getUuid(),
          region.getCode(),
          region.getUuid(),
          az.getCode(),
          az.getUuid());
    }
    // Find the placement cloud if it already exists, or create a new one if one does not exist.
    PlacementCloud placementCloud =
        placementInfo.cloudList.stream()
            .filter(p -> p.uuid.equals(cloud.getUuid()))
            .findFirst()
            .orElseGet(
                () -> {
                  PlacementCloud newPlacementCloud = new PlacementCloud();
                  newPlacementCloud.uuid = cloud.getUuid();
                  newPlacementCloud.code = cloud.getCode();
                  placementInfo.cloudList.add(newPlacementCloud);

                  return newPlacementCloud;
                });

    // Find the placement region if it already exists, or create a new one.
    PlacementRegion placementRegion =
        placementCloud.regionList.stream()
            .filter(p -> p.uuid.equals(region.getUuid()))
            .findFirst()
            .orElseGet(
                () -> {
                  PlacementRegion newPlacementRegion = new PlacementRegion();
                  newPlacementRegion.uuid = region.getUuid();
                  newPlacementRegion.code = region.getCode();
                  newPlacementRegion.name = region.getName();
                  placementCloud.regionList.add(newPlacementRegion);

                  return newPlacementRegion;
                });

    // Find the placement AZ in the region if it already exists, or create a new one.
    PlacementAZ placementAZ =
        placementRegion.azList.stream()
            .filter(p -> p.uuid.equals(az.getUuid()))
            .findFirst()
            .orElseGet(
                () -> {
                  PlacementAZ newPlacementAZ = new PlacementAZ();
                  newPlacementAZ.uuid = az.getUuid();
                  newPlacementAZ.name = az.getName();
                  newPlacementAZ.replicationFactor = 0;
                  newPlacementAZ.subnet = az.getSubnet();
                  newPlacementAZ.secondarySubnet = az.getSecondarySubnet();
                  newPlacementAZ.isAffinitized = isAffinitized;
                  placementRegion.azList.add(newPlacementAZ);

                  return newPlacementAZ;
                });

    placementAZ.replicationFactor += rf;
    if (LOG.isTraceEnabled()) {
      LOG.trace("Incrementing RF for {} to: {}", az.getName(), placementAZ.replicationFactor);
    }
    placementAZ.numNodesInAZ += numNodes;
    if (LOG.isTraceEnabled()) {
      LOG.trace("Number of nodes in {}: {}", az.getName(), placementAZ.numNodesInAZ);
    }
    return placementAZ;
  }

  /**
   * Combine placement trees using only the fields already stored on those trees. Clouds, regions,
   * and AZs are matched by UUID. The default region is ignored. Placements should be disjoint in
   * terms of AZs. The IllegalStateException is thrown when the repeated AZ is encountered.
   */
  public static PlacementInfo mergePlacements(Collection<PlacementInfo> allPlacements) {
    PlacementInfo result = new PlacementInfo();
    if (CollectionUtils.isEmpty(allPlacements)) {
      return result;
    }
    for (PlacementInfo placementInfo : allPlacements) {
      if (placementInfo == null || CollectionUtils.isEmpty(placementInfo.cloudList)) {
        continue;
      }
      for (PlacementCloud srcCloud : placementInfo.cloudList) {
        PlacementCloud cloud = mergeCloud(result, srcCloud);
        if (CollectionUtils.isEmpty(srcCloud.regionList)) {
          continue;
        }
        for (PlacementRegion srcRegion : srcCloud.regionList) {
          PlacementRegion region = mergeRegion(cloud, srcRegion);
          if (CollectionUtils.isEmpty(srcRegion.azList)) {
            continue;
          }
          for (PlacementAZ srcAz : srcRegion.azList) {
            checkAndAddAz(region, srcAz);
          }
        }
      }
    }
    return result;
  }

  private static PlacementCloud mergeCloud(PlacementInfo result, PlacementCloud srcCloud) {
    PlacementCloud cloud =
        result.cloudList.stream()
            .filter(existing -> Objects.equals(existing.uuid, srcCloud.uuid))
            .findFirst()
            .orElseGet(
                () -> {
                  PlacementCloud created = new PlacementCloud();
                  created.uuid = srcCloud.uuid;
                  created.code = srcCloud.code;
                  result.cloudList.add(created);
                  return created;
                });
    if (cloud.code == null) {
      cloud.code = srcCloud.code;
    }
    return cloud;
  }

  private static PlacementRegion mergeRegion(PlacementCloud cloud, PlacementRegion srcRegion) {
    PlacementRegion region =
        cloud.regionList.stream()
            .filter(existing -> Objects.equals(existing.uuid, srcRegion.uuid))
            .findFirst()
            .orElseGet(
                () -> {
                  PlacementRegion created = new PlacementRegion();
                  created.uuid = srcRegion.uuid;
                  created.code = srcRegion.code;
                  created.name = srcRegion.name;
                  created.lbFQDN = srcRegion.lbFQDN;
                  cloud.regionList.add(created);
                  return created;
                });
    if (region.code == null) {
      region.code = srcRegion.code;
    }
    if (region.name == null) {
      region.name = srcRegion.name;
    }
    if (region.lbFQDN == null) {
      region.lbFQDN = srcRegion.lbFQDN;
    }
    return region;
  }

  private static void checkAndAddAz(PlacementRegion region, PlacementAZ srcAz) {
    Optional<PlacementAZ> az =
        region.azList.stream()
            .filter(existing -> Objects.equals(existing.uuid, srcAz.uuid))
            .findFirst();
    if (az.isPresent()) {
      throw new IllegalStateException("Found duplicate AZ: " + srcAz.name + "(" + srcAz.uuid + ")");
    }
    PlacementAZ created = new PlacementAZ();
    created.uuid = srcAz.uuid;
    created.name = srcAz.name;
    created.subnet = srcAz.subnet;
    created.secondarySubnet = srcAz.secondarySubnet;
    created.isAffinitized = srcAz.isAffinitized;
    created.lbName = srcAz.lbName;
    created.tsStsIndex = srcAz.tsStsIndex;
    created.masterStsIndex = srcAz.masterStsIndex;
    created.leaderPreference = srcAz.leaderPreference;
    created.numNodesInAZ = srcAz.numNodesInAZ;
    created.replicationFactor = srcAz.replicationFactor;
    region.azList.add(created);
  }

  // Removes a given node from universe nodeDetailsSet
  public static void removeNodeByName(String nodeName, Set<NodeDetails> nodeDetailsSet) {
    Iterator<NodeDetails> nodeIter = nodeDetailsSet.iterator();
    while (nodeIter.hasNext()) {
      NodeDetails currentNode = nodeIter.next();
      if (currentNode.nodeName.equals(nodeName)) {
        nodeIter.remove();
        return;
      }
    }
  }

  // Checks the status of the node by given name in current universe
  public static boolean isNodeRemovable(String nodeName, Set<NodeDetails> nodeDetailsSet) {
    return nodeDetailsSet.stream().anyMatch(n -> n.nodeName.equals(nodeName) && n.isRemovable());
  }

  private static class RegionWithAz extends Pair<String, String> {
    public RegionWithAz(String first, String second) {
      super(first, second);
    }

    public String getRegion() {
      return getFirst();
    }

    public String getZone() {
      return getSecond();
    }
  }

  /**
   * Get default region (Geo-partitioning) from placementInfo of PRIMARY cluster. Assumed that each
   * placementInfo has only one cloud in the list.
   *
   * @return UUID of the default region or null
   */
  public static UUID getDefaultRegion(UniverseDefinitionTaskParams taskParams) {
    for (Cluster cluster : taskParams.clusters) {
      if (cluster.clusterType == ClusterType.PRIMARY) {
        return getDefaultRegion(cluster);
      }
    }
    return null;
  }

  public static UUID getDefaultRegion(Cluster cluster) {
    if (cluster.clusterType == ClusterType.PRIMARY
        && cluster.placementInfo != null
        && !CollectionUtils.isEmpty(cluster.placementInfo.cloudList)) {
      return cluster.placementInfo.cloudList.get(0).defaultRegion;
    }
    return null;
  }

  public static String getDefaultRegionCode(UniverseDefinitionTaskParams taskParams) {
    UUID regionUUID = getDefaultRegion(taskParams);
    if (regionUUID == null) {
      return null;
    }
    Region region = Region.get(regionUUID);
    if (region == null) {
      throw new PlatformServiceException(BAD_REQUEST, "Invalid default region UUID");
    }
    return region.getCode();
  }

  public static void clearDefaultRegion(PlacementInfo placementInfo) {
    if (placementInfo != null && placementInfo.cloudList != null) {
      placementInfo.cloudList.forEach(cloud -> cloud.defaultRegion = null);
    }
  }

  public static String getAZNameFromUUID(Provider provider, UUID azUUID) {
    for (Region r : provider.getRegions()) {
      for (AvailabilityZone az : r.getZones()) {
        if (az.getUuid().equals(azUUID)) {
          return az.getName();
        }
      }
    }
    throw new IllegalArgumentException(
        String.format("Provider %s doesn't have AZ with UUID %s", provider.getName(), azUUID));
  }
}
