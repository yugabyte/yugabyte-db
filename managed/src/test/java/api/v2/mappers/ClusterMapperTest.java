// Copyright (c) YugabyteDB, Inc.

package api.v2.mappers;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertNull;

import api.v2.models.ClusterEditSpec;
import api.v2.models.ClusterPartitionSpec;
import api.v2.models.ClusterPlacementSpec;
import api.v2.models.ClusterSpec;
import api.v2.models.PlacementAZ;
import api.v2.models.PlacementCloud;
import api.v2.models.PlacementRegion;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.PartitionInfo;
import com.yugabyte.yw.models.helpers.PlacementInfo;
import java.util.List;
import java.util.UUID;
import org.junit.Test;

/**
 * default_region is deprecated in favour of the default partition: it must be dropped from
 * partition placements, but kept on the cluster-level placement spec.
 */
public class ClusterMapperTest {

  private static ClusterPlacementSpec placementWithDefaultRegion(UUID cloudUuid, UUID regionUuid) {
    ClusterPlacementSpec placement = new ClusterPlacementSpec();
    PlacementCloud cloud = new PlacementCloud();
    cloud.setUuid(cloudUuid);
    cloud.setCode("aws");
    cloud.setDefaultRegion(regionUuid);
    placement.addCloudListItem(cloud);
    return placement;
  }

  @Test
  public void toV1ClusterClearsDefaultRegionInPartitionsOnly() {
    UUID cloudUuid = UUID.randomUUID();
    UUID regionUuid = UUID.randomUUID();

    ClusterPartitionSpec partition = new ClusterPartitionSpec();
    partition.setName("Default");
    partition.setDefaultPartition(true);
    partition.setReplicationFactor(3);
    partition.setPlacement(placementWithDefaultRegion(cloudUuid, regionUuid));

    ClusterSpec spec = new ClusterSpec();
    spec.setPlacementSpec(placementWithDefaultRegion(cloudUuid, regionUuid));
    spec.addPartitionsSpecItem(partition);

    Cluster cluster = ClusterMapper.INSTANCE.toV1Cluster(spec);

    // Cluster-level placement keeps it (non-partitioned universes still use it).
    assertEquals(regionUuid, cluster.placementInfo.cloudList.get(0).defaultRegion);
    // Partition placement drops it.
    PartitionInfo v1Partition = cluster.getPartitions().get(0);
    assertEquals(cloudUuid, v1Partition.getPlacement().cloudList.get(0).uuid);
    assertNull(v1Partition.getPlacement().cloudList.get(0).defaultRegion);
    assertEquals(3, v1Partition.getReplicationFactor());
  }

  @Test
  public void toV2PartitionSpecClearsDefaultRegionInPartitions() {
    UUID regionUuid = UUID.randomUUID();
    PlacementInfo.PlacementCloud cloud = new PlacementInfo.PlacementCloud();
    cloud.uuid = UUID.randomUUID();
    cloud.code = "aws";
    cloud.defaultRegion = regionUuid;
    PlacementInfo placement = new PlacementInfo();
    placement.cloudList.add(cloud);

    PartitionInfo partition = new PartitionInfo();
    partition.setName("Default");
    partition.setDefaultPartition(true);
    partition.setReplicationFactor(3);
    partition.setPlacement(placement);

    ClusterPartitionSpec v2Partition = ClusterMapper.INSTANCE.toV2PartitionSpec(partition);

    assertEquals(cloud.uuid, v2Partition.getPlacement().getCloudList().get(0).getUuid());
    assertNull(v2Partition.getPlacement().getCloudList().get(0).getDefaultRegion());
    // Source V1 object is not mutated.
    assertEquals(regionUuid, cloud.defaultRegion);
  }

  private static ClusterPartitionSpec partitionWithNodes(boolean isDefault, int numNodes) {
    PlacementAZ az = new PlacementAZ().uuid(UUID.randomUUID()).numNodesInAz(numNodes);
    PlacementRegion region = new PlacementRegion().uuid(UUID.randomUUID()).code("r");
    region.addAzListItem(az);
    PlacementCloud cloud = new PlacementCloud().uuid(UUID.randomUUID()).code("aws");
    cloud.addRegionListItem(region);
    ClusterPartitionSpec partition = new ClusterPartitionSpec();
    partition.setDefaultPartition(isDefault);
    partition.setReplicationFactor(1);
    partition.setPlacement(new ClusterPlacementSpec().cloudList(List.of(cloud)));
    return partition;
  }

  @Test
  public void toV1ClusterTakesNumNodesFromPartitions() {
    ClusterSpec spec = new ClusterSpec();
    spec.setNumNodes(100);
    spec.addPartitionsSpecItem(partitionWithNodes(true, 3));
    spec.addPartitionsSpecItem(partitionWithNodes(false, 2));

    assertEquals(5, ClusterMapper.INSTANCE.toV1Cluster(spec).userIntent.numNodes);
  }

  @Test
  public void toV1ClusterKeepsNumNodesWithoutPartitions() {
    ClusterSpec spec = new ClusterSpec();
    spec.setNumNodes(4);

    assertEquals(4, ClusterMapper.INSTANCE.toV1Cluster(spec).userIntent.numNodes);
  }

  @Test
  public void toV1ClusterFromClusterEditSpecIgnoresNumNodesForPartitionedCluster() {
    ClusterSpec spec = new ClusterSpec();
    spec.addPartitionsSpecItem(partitionWithNodes(true, 3));
    Cluster cluster = ClusterMapper.INSTANCE.toV1Cluster(spec);

    // No partitions_spec in the edit: the stored partitions still define the node count.
    ClusterEditSpec editSpec = new ClusterEditSpec().uuid(cluster.uuid).numNodes(7);
    ClusterMapper.INSTANCE.toV1ClusterFromClusterEditSpec(editSpec, cluster);

    assertEquals(3, cluster.userIntent.numNodes);
  }
}
