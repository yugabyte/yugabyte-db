// Copyright (c) YugabyteDB, Inc.

package api.v2.mappers;

import static play.mvc.Http.Status.BAD_REQUEST;
import static play.mvc.Http.Status.NOT_FOUND;

import api.v2.models.ClusterAddSpec;
import api.v2.models.ClusterEditSpec;
import api.v2.models.ClusterInfo;
import api.v2.models.ClusterPartitionSpec;
import api.v2.models.ClusterPlacementSpec;
import api.v2.models.ClusterSpec;
import api.v2.models.PlacementAZ;
import api.v2.models.UniverseResizeNodesCluster;
import api.v2.models.UniverseUpdateProxyConfigClustersInner;
import com.yugabyte.yw.common.PlacementInfoUtil;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.models.helpers.PlacementInfo;
import java.util.List;
import java.util.UUID;
import org.apache.commons.collections4.CollectionUtils;
import org.mapstruct.AfterMapping;
import org.mapstruct.BeanMapping;
import org.mapstruct.InheritInverseConfiguration;
import org.mapstruct.Mapper;
import org.mapstruct.Mapping;
import org.mapstruct.MappingTarget;
import org.mapstruct.Named;
import org.mapstruct.NullValueCheckStrategy;
import org.mapstruct.ValueMapping;
import org.mapstruct.ValueMappings;
import org.mapstruct.factory.Mappers;

@Mapper(
    config = CentralConfig.class,
    uses = {UserIntentMapper.class})
public interface ClusterMapper {
  public static ClusterMapper INSTANCE = Mappers.getMapper(ClusterMapper.class);

  @Mapping(target = ".", source = "userIntent")
  @Mapping(target = "nodeSpec", source = "userIntent")
  @Mapping(target = "dedicatedNodes", source = "userIntent.dedicatedNodes")
  @Mapping(target = "networkingSpec", source = "userIntent")
  @Mapping(target = "providerSpec", source = "userIntent")
  @Mapping(target = "placementSpec", source = "placementInfo")
  @Mapping(target = "useSpotInstance", source = "userIntent.useSpotInstance")
  @Mapping(target = "gflags", source = "userIntent")
  @Mapping(target = "partitionsSpec", source = "partitions")
  ClusterSpec toV2ClusterSpec(Cluster v1Cluster);

  @AfterMapping
  default void setProviderSpecs(Cluster v1Cluster, @MappingTarget ClusterSpec clusterSpec) {
    if (v1Cluster.userIntent != null && v1Cluster.userIntent.isMulticloudSupport()) {
      // Legacy providerSpec is built from userIntent.provider, which is unset in this schema.
      clusterSpec.setProviderSpec(null);
      clusterSpec.setProviderSpecs(
          UserIntentMapper.INSTANCE.providerSpecificationsToClusterPerProviderSpecs(
              v1Cluster.userIntent.providerSpecifications));
    }
  }

  @Mapping(target = "userIntent", source = ".")
  @Mapping(target = "placementInfo", source = "placementSpec")
  @Mapping(target = "partitions", source = "partitionsSpec")
  // null check is required here to avoid overwriting the auto generated uuid with null
  @Mapping(target = "uuid", nullValueCheckStrategy = NullValueCheckStrategy.ALWAYS)
  Cluster toV1Cluster(ClusterSpec clusterSpec);

  @Mapping(target = ".", source = "userIntent")
  ClusterInfo toV2ClusterInfo(Cluster v1Cluster);

  @Mapping(target = "userIntent", source = ".")
  @Mapping(target = "placementInfo", source = "placementSpec")
  @Mapping(target = "partitions", source = "partitionsSpec")
  Cluster toV1ClusterFromClusterEditSpec(
      ClusterEditSpec clusterEditSpec, @MappingTarget Cluster v1Cluster);

  default List<Cluster> toV1ClusterFromClusterEditSpecList(
      List<ClusterEditSpec> clusterEditSpecList, @MappingTarget List<Cluster> v1Clusters) {
    if (clusterEditSpecList == null) {
      return v1Clusters;
    }
    for (ClusterEditSpec clusterEditSpec : clusterEditSpecList) {
      Cluster v1Cluster =
          v1Clusters.stream()
              .filter(c -> c.uuid.equals(clusterEditSpec.getUuid()))
              .findAny()
              .orElseThrow();
      toV1ClusterFromClusterEditSpec(clusterEditSpec, v1Cluster);
      verifyNoPlacementInRemovedProviders(clusterEditSpec, v1Cluster);
    }
    return v1Clusters;
  }

  // Checked here rather than in the user intent mapping, since only the cluster holds both the
  // edited provider specs and the edited placement. Validation later assumes that every provider in
  // the placement has a provider spec.
  default void verifyNoPlacementInRemovedProviders(
      ClusterEditSpec clusterEditSpec, Cluster v1Cluster) {
    List<UUID> removed = clusterEditSpec.getRemoveProviderSpecs();
    PlacementInfo placement = v1Cluster.getOverallPlacement();
    if (removed == null || removed.isEmpty() || placement == null) {
      return;
    }
    for (PlacementInfo.PlacementCloud cloud : placement.cloudList) {
      if (removed.contains(cloud.uuid)
          && cloud.regionList.stream().anyMatch(r -> !CollectionUtils.isEmpty(r.azList))) {
        throw new PlatformServiceException(
            BAD_REQUEST,
            "Cannot remove the provider spec of provider "
                + cloud.uuid
                + ": the placement of cluster "
                + v1Cluster.uuid
                + " still uses its zones");
      }
    }
  }

  @Mapping(target = "userIntent", source = ".")
  Cluster toV1ClusterFromUniverseResizeNodesCluster(
      UniverseResizeNodesCluster source, @MappingTarget Cluster v1Cluster);

  default List<Cluster> toV1ClustersFromUniverseResizeNodesCluster(
      List<UniverseResizeNodesCluster> resizeClusters, @MappingTarget List<Cluster> v1Clusters) {
    if (resizeClusters == null) {
      return v1Clusters;
    }
    for (UniverseResizeNodesCluster resizeCluster : resizeClusters) {
      Cluster v1Cluster =
          v1Clusters.stream()
              .filter(c -> c.uuid.equals(resizeCluster.getUuid()))
              .findAny()
              .orElseThrow();
      toV1ClusterFromUniverseResizeNodesCluster(resizeCluster, v1Cluster);
    }
    return v1Clusters;
  }

  @Mapping(target = "userIntent", source = ".")
  Cluster toV1ClusterFromUniverseUpdateProxyConfigClustersInner(
      UniverseUpdateProxyConfigClustersInner source, @MappingTarget Cluster v1Cluster);

  default List<Cluster> toV1ClustersFromUniverseUpdateProxyConfigClustersInner(
      List<UniverseUpdateProxyConfigClustersInner> updateClusters,
      @MappingTarget List<Cluster> v1Clusters) {
    if (updateClusters == null) {
      return v1Clusters;
    }
    for (UniverseUpdateProxyConfigClustersInner updateCluster : updateClusters) {
      Cluster v1Cluster = findCluster(v1Clusters, updateCluster.getUuid());
      toV1ClusterFromUniverseUpdateProxyConfigClustersInner(updateCluster, v1Cluster);
    }
    return v1Clusters;
  }

  // Used when RR/async clusters inherit unset fields from primary. Placement, partitions, and
  // nodeSpec (incl. AZ instance-type overrides) stay cluster-specific and must not be copied.
  @BeanMapping(nullValueCheckStrategy = NullValueCheckStrategy.ALWAYS)
  @Mapping(target = "placementSpec", ignore = true)
  @Mapping(target = "partitionsSpec", ignore = true)
  @Mapping(target = "nodeSpec", ignore = true)
  // These two fields are related to placement.
  @Mapping(target = "replicationFactor", ignore = true)
  @Mapping(target = "numNodes", ignore = true)
  ClusterSpec deepCopyInheritableClusterSpec(ClusterSpec source, @MappingTarget ClusterSpec target);

  @BeanMapping(nullValueCheckStrategy = NullValueCheckStrategy.ALWAYS)
  ClusterSpec deepCopyClusterSpec(ClusterSpec source, @MappingTarget ClusterSpec target);

  @Mapping(target = "userIntent", source = ".")
  @Mapping(target = "placementInfo", source = "placementSpec")
  @Mapping(target = "partitions", source = "partitionsSpec")
  Cluster overwriteClusterAddSpec(
      ClusterAddSpec clusterAddSpec, @MappingTarget Cluster newReadReplica);

  // used implicitly in above mapping
  @Mapping(target = "numNodesInAZ", source = "numNodesInAz")
  @Mapping(target = "isAffinitized", source = "leaderAffinity")
  PlacementInfo.PlacementAZ toV1PlacementAZ(PlacementAZ placementAZ);

  @InheritInverseConfiguration
  PlacementAZ toV2PlacementAZ(PlacementInfo.PlacementAZ placementAZ);

  PlacementInfo toV1PlacementInfo(ClusterPlacementSpec clusterPlacementSpec);

  ClusterPlacementSpec toV2PlacementSpec(PlacementInfo placementInfo);

  @Mapping(target = "uuid", nullValueCheckStrategy = NullValueCheckStrategy.ALWAYS)
  @Mapping(target = "placement", qualifiedByName = "toV1PartitionPlacement")
  UniverseDefinitionTaskParams.PartitionInfo toV1PartitionInfo(ClusterPartitionSpec partitionSpec);

  @Mapping(target = "placement", qualifiedByName = "toV2PartitionPlacement")
  ClusterPartitionSpec toV2PartitionSpec(UniverseDefinitionTaskParams.PartitionInfo partitionInfo);

  @Named("toV1PartitionPlacement")
  default PlacementInfo toV1PartitionPlacement(ClusterPlacementSpec placementSpec) {
    PlacementInfo placementInfo = toV1PlacementInfo(placementSpec);
    // Clearing default regions because default region is old geo-partitioning approach,
    // and it is meaningless inside a partition placement.
    PlacementInfoUtil.clearDefaultRegion(placementInfo);
    return placementInfo;
  }

  @Named("toV2PartitionPlacement")
  default ClusterPlacementSpec toV2PartitionPlacement(PlacementInfo placementInfo) {
    ClusterPlacementSpec placementSpec = toV2PlacementSpec(placementInfo);
    if (placementSpec != null && placementSpec.getCloudList() != null) {
      placementSpec.getCloudList().forEach(cloud -> cloud.setDefaultRegion(null));
    }
    return placementSpec;
  }

  @ValueMappings(@ValueMapping(target = "ASYNC", source = "READ_REPLICA"))
  UniverseDefinitionTaskParams.ClusterType toV1ClusterType(
      ClusterAddSpec.ClusterTypeEnum v2ClusterType);

  default Cluster findCluster(List<Cluster> v1Clusters, UUID clusterUUID) {
    return v1Clusters.stream()
        .filter(c -> c.uuid.equals(clusterUUID))
        .findAny()
        .orElseThrow(
            () ->
                new PlatformServiceException(
                    NOT_FOUND, "Cluster " + clusterUUID + " is not found"));
  }
}
