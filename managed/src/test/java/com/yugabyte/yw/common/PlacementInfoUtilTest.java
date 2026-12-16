// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common;

import static com.yugabyte.yw.commissioner.Common.CloudType.aws;
import static com.yugabyte.yw.commissioner.Common.CloudType.onprem;
import static com.yugabyte.yw.commissioner.tasks.UniverseDefinitionTaskBase.getNodesInCluster;
import static com.yugabyte.yw.common.ApiUtils.getTestUserIntent;
import static com.yugabyte.yw.common.ModelFactory.createFromConfig;
import static com.yugabyte.yw.common.ModelFactory.createUniverse;
import static com.yugabyte.yw.common.ModelFactory.getOrCreatePlacementAZ;
import static com.yugabyte.yw.common.PlacementInfoUtil.removeNodeByName;
import static com.yugabyte.yw.forms.UniverseConfigureTaskParams.ClusterOperationType.CREATE;
import static com.yugabyte.yw.forms.UniverseConfigureTaskParams.ClusterOperationType.EDIT;
import static com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UpdateOptions.*;
import static com.yugabyte.yw.models.helpers.NodeDetails.NodeState.Live;
import static com.yugabyte.yw.models.helpers.NodeDetails.NodeState.Stopped;
import static com.yugabyte.yw.models.helpers.NodeDetails.NodeState.ToBeAdded;
import static com.yugabyte.yw.models.helpers.NodeDetails.NodeState.ToBeRemoved;
import static org.hamcrest.CoreMatchers.allOf;
import static org.hamcrest.CoreMatchers.containsString;
import static org.hamcrest.CoreMatchers.equalTo;
import static org.hamcrest.CoreMatchers.notNullValue;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNotEquals;
import static org.junit.Assert.assertNotNull;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertThat;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;
import static org.junit.Assert.fail;
import static org.mockito.Mockito.when;
import static play.mvc.Http.Status.BAD_REQUEST;

import com.fasterxml.jackson.databind.JsonNode;
import com.google.common.collect.ImmutableList;
import com.google.common.collect.ImmutableMap;
import com.google.common.net.HostAndPort;
import com.yugabyte.yw.cloud.PublicCloudConstants;
import com.yugabyte.yw.commissioner.Common;
import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.commissioner.tasks.UniverseTaskBase;
import com.yugabyte.yw.common.PlacementInfoUtil.SelectMastersResult;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.utils.Pair;
import com.yugabyte.yw.controllers.handlers.UniverseCRUDHandler;
import com.yugabyte.yw.forms.NodeInstanceFormData;
import com.yugabyte.yw.forms.UniverseConfigureTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.ClusterType;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.models.AvailabilityZone;
import com.yugabyte.yw.models.AvailabilityZoneDetails;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.InstanceType;
import com.yugabyte.yw.models.NodeInstance;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.ProviderDetails;
import com.yugabyte.yw.models.Region;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.Universe.UniverseUpdater;
import com.yugabyte.yw.models.helpers.CloudInfoInterface;
import com.yugabyte.yw.models.helpers.CloudSpecificInfo;
import com.yugabyte.yw.models.helpers.DeviceInfo;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.NodeDetails.NodeState;
import com.yugabyte.yw.models.helpers.PlacementInfo;
import com.yugabyte.yw.models.helpers.PlacementInfo.PlacementAZ;
import com.yugabyte.yw.models.helpers.PlacementInfo.PlacementCloud;
import com.yugabyte.yw.models.helpers.PlacementInfo.PlacementRegion;
import com.yugabyte.yw.models.helpers.provider.KubernetesInfo;
import com.yugabyte.yw.models.helpers.provider.region.KubernetesRegionInfo;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collection;
import java.util.Collections;
import java.util.HashMap;
import java.util.HashSet;
import java.util.Iterator;
import java.util.LinkedHashMap;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Map;
import java.util.Map.Entry;
import java.util.Objects;
import java.util.Optional;
import java.util.Random;
import java.util.Set;
import java.util.UUID;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicReference;
import java.util.function.BiConsumer;
import java.util.function.Consumer;
import java.util.function.Function;
import java.util.function.Predicate;
import java.util.stream.Collectors;
import java.util.stream.IntStream;
import java.util.stream.Stream;
import javax.annotation.Nullable;
import junitparams.JUnitParamsRunner;
import junitparams.Parameters;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.lang3.StringUtils;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.mockito.Mockito;
import org.yb.client.YBClientApi;
import play.libs.Json;

@RunWith(JUnitParamsRunner.class)
@Slf4j
public class PlacementInfoUtilTest extends FakeDBApplication {
  private static final int REPLICATION_FACTOR = 3;
  private static final int INITIAL_NUM_NODES = REPLICATION_FACTOR * 3;
  private static final UUID DEFAULT_IMAGE_BUNDLE_UUID =
      UUID.fromString("00000000-0000-0000-0000-000000000000");
  private static final UUID NEW_IMAGE_BUNDLE_UUID = UUID.randomUUID();

  Random customerIdx = new Random();

  private class TestData {
    public Customer customer;
    public Universe universe;
    public Provider provider;
    public String univName;
    public UUID univUuid;
    public AvailabilityZone az1;
    public AvailabilityZone az2;
    public AvailabilityZone az3;
    public CloudType cloudType;

    public TestData(Common.CloudType cloud, int replFactor, int numNodes) {
      cloudType = cloud;
      String customerCode = String.valueOf(customerIdx.nextInt(99999));
      customer =
          ModelFactory.testCustomer(customerCode, String.format("Test Customer %s", customerCode));
      provider = ModelFactory.newProvider(customer, cloud);

      // Set up base Universe
      univName = "Test Universe" + provider.getCode();
      universe = createUniverse(univName, customer.getId());
      univUuid = universe.getUniverseUUID();

      // Create Regions/AZs for the cloud
      Region r1 = Region.create(provider, "region-1", "Region 1", "yb-image-1");
      Region r2 = Region.create(provider, "region-2", "Region 2", "yb-image-1");
      az1 = createAZ(r1, 1, 4);
      az2 = createAZ(r1, 2, 4);
      az3 = createAZ(r2, 3, 4);
      List<UUID> regionList = new ArrayList<>();
      regionList.add(r1.getUuid());
      regionList.add(r2.getUuid());

      // Update userIntent for Universe
      UserIntent userIntent = new UserIntent();
      userIntent.universeName = univName;
      userIntent.replicationFactor = replFactor;
      userIntent.numNodes = numNodes;
      userIntent.regionList = regionList;
      userIntent.ybSoftwareVersion = "0.0.1";
      userIntent.preferredRegion = r1.getUuid();

      ProviderInitializer providerInitializer =
          TestUtils.intentProviderInitializer(userIntent, provider);
      providerInitializer.setInstanceType(ApiUtils.UTIL_INST_TYPE);
      providerInitializer.setAccessCode("akc");
      DeviceInfo deviceInfo = new DeviceInfo();
      deviceInfo.volumeSize = 100;
      deviceInfo.numVolumes = 1;
      providerInitializer.setDeviceInfo(deviceInfo);

      Universe.saveDetails(univUuid, ApiUtils.mockUniverseUpdater(userIntent));
      universe = Universe.getOrBadRequest(univUuid);
      final Collection<NodeDetails> nodes = universe.getNodes();

      selectMasters(null, nodes, replFactor);
      UniverseUpdater updater =
          universe -> {
            UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
            universeDetails.nodeDetailsSet = (Set<NodeDetails>) nodes;
            setClusterUUID(
                universeDetails.nodeDetailsSet, universeDetails.getPrimaryCluster().uuid);
          };
      universe = Universe.saveDetails(univUuid, updater);
    }

    public TestData(Common.CloudType cloud) {
      this(cloud, REPLICATION_FACTOR, INITIAL_NUM_NODES);
    }

    public void setAzUUIDs(Set<NodeDetails> nodes) {
      for (NodeDetails node : nodes) {
        switch (node.cloudInfo.az) {
          case "az-1":
          case "az-4":
          case "az-7":
          case "az-10":
            node.azUuid = az1.getUuid();
            break;
          case "az-2":
          case "az-5":
          case "az-8":
            node.azUuid = az2.getUuid();
            break;
          case "az-3":
          case "az-6":
          case "az-9":
          default:
            node.azUuid = az3.getUuid();
            break;
        }
      }
    }

    public void setClusterUUID(Set<NodeDetails> nodes, UUID placementUuid) {
      for (NodeDetails node : nodes) {
        node.placementUuid = placementUuid;
      }
    }

    public void setAzUUIDs(UniverseDefinitionTaskParams taskParams) {
      setAzUUIDs(taskParams.nodeDetailsSet);
    }

    public Universe.UniverseUpdater setAzUUIDs() {
      return universe -> {
        UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
        setAzUUIDs(universeDetails.nodeDetailsSet);
        universe.setUniverseDetails(universeDetails);
      };
    }

    private void removeNodeFromUniverse(final NodeDetails node) {
      // Persist the desired node information into the DB.
      Universe.UniverseUpdater updater =
          universe -> {
            UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
            Set<NodeDetails> nodes = universeDetails.nodeDetailsSet;
            NodeDetails nodeToRemove = null;
            for (NodeDetails univNode : nodes) {
              if (node.nodeName.equals(univNode.nodeName)) {
                nodeToRemove = univNode;
                break;
              }
            }
            universeDetails.nodeDetailsSet.remove(nodeToRemove);
            universeDetails.getPrimaryCluster().userIntent.numNodes--;
            universe.setUniverseDetails(universeDetails);
          };

      Universe.saveDetails(univUuid, updater);
    }

    private int sum(List<Integer> a) {
      int sum = 0;
      for (Integer i : a) {
        sum += i;
      }
      return sum;
    }

    private double mean(List<Integer> a) {
      return sum(a) / (a.size() * 1.0);
    }

    private double standardDeviation(List<Integer> a) {
      int sum = 0;
      double mean = mean(a);

      for (Integer i : a) {
        sum += Math.pow((i - mean), 2);
      }
      return Math.sqrt(sum / (a.size() - 1));
    }

    public void removeNodesAndVerify(Set<NodeDetails> nodes) {
      // Simulate an actual shrink operation completion.
      for (NodeDetails node : nodes) {
        if (node.state == NodeDetails.NodeState.ToBeRemoved) {
          removeNodeFromUniverse(node);
        }
      }
      List<Integer> numNodes =
          new ArrayList<>(PlacementInfoUtil.getAzUuidToNumNodes(nodes).values());
      assertEquals(0, standardDeviation(numNodes), 0.0);
    }

    public AvailabilityZone createAZ(Region r, Integer azIndex, Integer numNodes) {
      AvailabilityZone az =
          AvailabilityZone.createOrThrow(
              r, "PlacementAZ " + azIndex, "az-" + azIndex, "subnet-" + azIndex);
      addNodes(az, numNodes, ApiUtils.UTIL_INST_TYPE);
      return az;
    }
  }

  public void addNodes(AvailabilityZone az, int numNodes, String instanceType) {
    int azIndex = 0;
    try {
      azIndex = Integer.parseInt(az.getName().replace("az-", ""));
    } catch (NumberFormatException nfe) {
    }
    int currentNodes = NodeInstance.listByZone(az.getUuid(), instanceType).size();
    for (int i = currentNodes; i < currentNodes + numNodes; ++i) {
      NodeInstanceFormData.NodeInstanceData details = new NodeInstanceFormData.NodeInstanceData();
      details.ip = "10.255." + azIndex + "." + i;
      details.region = az.getRegion().getCode();
      details.zone = az.getCode();
      details.instanceType = instanceType;
      details.nodeName = "test_name";
      NodeInstance.create(az.getUuid(), details);
    }
  }

  private final List<TestData> testData = new ArrayList<>();

  private void increaseEachAZsNodesByOne(PlacementInfo placementInfo) {
    changeEachAZsNodesByOne(placementInfo, true);
  }

  private void reduceEachAZsNodesByOne(PlacementInfo placementInfo) {
    changeEachAZsNodesByOne(placementInfo, false);
  }

  private void changeEachAZsNodesByOne(PlacementInfo placementInfo, boolean isAdd) {
    for (PlacementCloud cloud : placementInfo.cloudList) {
      for (PlacementRegion region : cloud.regionList) {
        for (PlacementAZ element : region.azList) {
          PlacementAZ az = element;
          if (isAdd) {
            az.numNodesInAZ = az.numNodesInAZ + 1;
          } else if (az.numNodesInAZ > 1) {
            az.numNodesInAZ = az.numNodesInAZ - 1;
          }
        }
      }
    }
  }

  private UserIntent getReadReplicaUserIntent(TestData t, int rf) {
    UserIntent userIntent = new UserIntent();
    Optional<Region> optional =
        t.provider.getAllRegions().stream().filter(r -> r.getCode().equals("region-2")).findFirst();
    Region region =
        optional.isPresent()
            ? optional.get()
            : Region.create(t.provider, "region-2", "Region 2", "yb-image-1");
    AvailabilityZone.createOrThrow(region, "az-2", "AZ 2", "subnet-2");
    userIntent.numNodes = rf;
    userIntent.replicationFactor = rf;
    userIntent.ybSoftwareVersion = "yb-version";
    userIntent.regionList = ImmutableList.of(region.getUuid());
    userIntent.universeName = t.univName;

    TestUtils.initUserIntent(
        userIntent,
        t.provider.getUuid(),
        t.cloudType,
        ApiUtils.UTIL_INST_TYPE,
        ApiUtils.getDummyDeviceInfo(1, 100),
        "demo-access");
    return userIntent;
  }

  void setPerAZCounts(PlacementInfo placementInfo, Collection<NodeDetails> nodeDetailsSet) {
    Map<UUID, Integer> azUuidToNumNodes = PlacementInfoUtil.getAzUuidToNumNodes(nodeDetailsSet);
    for (PlacementCloud cloud : placementInfo.cloudList) {
      for (PlacementRegion region : cloud.regionList) {
        for (PlacementAZ element : region.azList) {
          PlacementAZ az = element;
          if (azUuidToNumNodes.containsKey(az.uuid)) {
            az.numNodesInAZ = azUuidToNumNodes.get(az.uuid);
          }
        }
      }
    }
  }

  @Before
  public void setUp() {
    testData.add(new TestData(Common.CloudType.aws));
    testData.add(new TestData(onprem));
    YBClientApi mockYbClient = Mockito.mock(YBClientApi.class);
    when(mockService.getClient(Mockito.any(), Mockito.any())).thenReturn(mockYbClient);
    when(mockYbClient.getLeaderMasterHostAndPort())
        .thenReturn(HostAndPort.fromString("some").withDefaultPort(11));
  }

  @Test
  public void testExpandPlacement() {
    for (TestData t : testData) {
      Universe universe = t.universe;
      UUID univUuid = t.univUuid;
      UniverseDefinitionTaskParams udtp = universe.getUniverseDetails();
      Cluster primaryCluster = udtp.getPrimaryCluster();
      udtp.setUniverseUUID(univUuid);
      Universe.saveDetails(univUuid, t.setAzUUIDs());
      t.setAzUUIDs(udtp);
      setPerAZCounts(primaryCluster.placementInfo, udtp.nodeDetailsSet);
      primaryCluster.userIntent.numNodes = INITIAL_NUM_NODES + 2;
      PlacementInfoUtil.updateUniverseDefinition(
          udtp, t.customer.getId(), primaryCluster.uuid, CREATE);
      Set<NodeDetails> nodes = udtp.nodeDetailsSet;
      assertEquals(0, PlacementInfoUtil.getMastersToBeRemoved(nodes).size());
      assertEquals(0, PlacementInfoUtil.getTserversToBeRemoved(nodes).size());
      assertEquals(2, PlacementInfoUtil.getTserversToProvision(nodes).size());
    }
  }

  @Test
  public void testExpandRRWithRF() {
    Customer customer = ModelFactory.testCustomer("Test Customer");
    Provider provider = ModelFactory.newProvider(customer, aws);

    Universe universe = createFromConfig(provider, "Existing", "r1-az1-1-1;r1-az2-1-1;r1-az3-1-1");
    Region region = Region.getByCode(provider, "r1");

    UniverseDefinitionTaskParams params = universe.getUniverseDetails();
    params.setUniverseUUID(universe.getUniverseUUID());
    params.currentClusterType = ClusterType.ASYNC;
    params.clusters = new ArrayList<>(universe.getUniverseDetails().clusters);
    params.nodeDetailsSet = new HashSet<>(universe.getUniverseDetails().nodeDetailsSet);

    UserIntent rrIntent = new UserIntent();
    rrIntent.replicationFactor = 1;
    rrIntent.numNodes = 1;
    rrIntent.universeName = universe.getName();
    rrIntent.regionList = Collections.singletonList(region.getUuid());

    TestUtils.initUserIntent(
            rrIntent,
            provider,
            ApiUtils.UTIL_INST_TYPE,
            ApiUtils.getDummyDeviceInfo(1, 100),
            "demo-access")
        .setImageBundleUUID(UUID.randomUUID());

    UniverseDefinitionTaskParams.Cluster asyncCluster =
        new UniverseDefinitionTaskParams.Cluster(
            UniverseDefinitionTaskParams.ClusterType.ASYNC, rrIntent);
    params.clusters.add(asyncCluster);

    PlacementInfoUtil.updateUniverseDefinition(params, customer.getId(), asyncCluster.uuid, CREATE);

    universe =
        Universe.saveDetails(
            universe.getUniverseUUID(),
            u -> {
              u.setUniverseDetails(params);
              params.nodeDetailsSet.forEach(n -> n.state = Live);
            });

    UniverseDefinitionTaskParams taskParams = universe.getUniverseDetails();
    taskParams.setUniverseUUID(universe.getUniverseUUID());
    taskParams.currentClusterType = ClusterType.ASYNC;
    taskParams.getReadOnlyClusters().get(0).userIntent.numNodes += 1;

    PlacementInfoUtil.updateUniverseDefinition(
        taskParams, customer.getId(), asyncCluster.uuid, EDIT);

    taskParams.getReadOnlyClusters().get(0).userIntent.replicationFactor += 1;
    PlacementInfoUtil.updateUniverseDefinition(
        taskParams, customer.getId(), asyncCluster.uuid, EDIT);

    Set<NodeDetails> nodesInAsync =
        params.nodeDetailsSet.stream()
            .filter(n -> n.isInPlacement(asyncCluster.uuid))
            .collect(Collectors.toSet());

    assertEquals(
        1l,
        nodesInAsync.stream()
            .filter(n -> n.state == Live)
            .count()); // Verify that current Live node is untouched

    Set<UUID> azs = nodesInAsync.stream().map(n -> n.getAzUuid()).collect(Collectors.toSet());
    // Check that now we have 2 azs
    assertEquals(2, azs.size());
  }

  @Test
  public void testEditPlacement() {
    for (TestData t : testData) {
      Universe universe = t.universe;
      UUID univUuid = t.univUuid;
      UniverseDefinitionTaskParams udtp = universe.getUniverseDetails();
      Cluster primaryCluster = udtp.getPrimaryCluster();
      udtp.setUniverseUUID(univUuid);
      Universe.saveDetails(univUuid, t.setAzUUIDs());
      Provider p = t.provider;
      Region r3 = Region.create(p, "region-3", "Region 3", "yb-image-3");
      // Create a new AZ with index 4 and 4 nodes.
      t.createAZ(r3, 4, 4);
      primaryCluster.userIntent.regionList.add(r3.getUuid());
      t.setAzUUIDs(udtp);
      setPerAZCounts(primaryCluster.placementInfo, udtp.nodeDetailsSet);
      for (Cluster cluster : udtp.clusters) {
        fixClusterPlacementInfo(cluster, getNodesInCluster(cluster.uuid, udtp.nodeDetailsSet));
      }
      PlacementInfoUtil.updateUniverseDefinition(
          udtp, t.customer.getId(), primaryCluster.uuid, EDIT);
      // No room for improvement.
      assertEquals(0, PlacementInfoUtil.getTserversToBeRemoved(udtp.nodeDetailsSet).size());
      assertEquals(0, PlacementInfoUtil.getTserversToProvision(udtp.nodeDetailsSet).size());
      // At first - remove az, so that we have ability to expand.
      PlacementAZ placementAZ =
          udtp.getPrimaryCluster()
              .placementInfo
              .azStream()
              .filter(az -> az.uuid.equals(t.az1.getUuid()))
              .findFirst()
              .get();
      int removedNodes = placementAZ.numNodesInAZ;
      placementAZ.numNodesInAZ = 0;
      udtp.userAZSelected = true;
      PlacementInfoUtil.updateUniverseDefinition(
          udtp, t.customer.getId(), primaryCluster.uuid, EDIT);
      assertEquals(
          removedNodes, PlacementInfoUtil.getTserversToBeRemoved(udtp.nodeDetailsSet).size());
      udtp.getPrimaryCluster().userIntent.numNodes += 2;
      udtp.userAZSelected = false;
      PlacementInfoUtil.updateUniverseDefinition(
          udtp, t.customer.getId(), primaryCluster.uuid, EDIT);
      assertEquals(
          removedNodes, PlacementInfoUtil.getTserversToBeRemoved(udtp.nodeDetailsSet).size());
      assertEquals(2, PlacementInfoUtil.getTserversToProvision(udtp.nodeDetailsSet).size());
      assertTrue(
          PlacementInfoUtil.getTserversToProvision(udtp.nodeDetailsSet).stream()
              .map(n -> n.cloudInfo.az)
              .filter(az -> az.equals("az-4"))
              .findFirst()
              .isPresent());
    }
  }

  @Test
  public void testUpdatePlacementAddRegion() {
    for (TestData t : testData) {
      Universe universe = t.universe;
      UUID univUuid = t.univUuid;
      UniverseDefinitionTaskParams udtp = universe.getUniverseDetails();
      Cluster primaryCluster = udtp.getPrimaryCluster();
      udtp.setUniverseUUID(univUuid);
      Universe.saveDetails(univUuid, t.setAzUUIDs());
      Provider p = t.provider;
      Region r3 = Region.create(p, "region-3", "Region 3", "yb-image-3");

      // Create a new AZ with index 4 and INITIAL_NUM_NODES nodes.
      t.createAZ(r3, 4, INITIAL_NUM_NODES);
      primaryCluster.userIntent.regionList.clear();
      primaryCluster.userIntent.preferredRegion = null;
      // Switching to single-az region.
      primaryCluster.userIntent.regionList.add(r3.getUuid());
      fixClusterPlacementInfo(udtp.getPrimaryCluster(), udtp.nodeDetailsSet);
      PlacementInfoUtil.updateUniverseDefinition(
          udtp, t.customer.getId(), primaryCluster.uuid, EDIT);
      Set<NodeDetails> nodes = udtp.nodeDetailsSet;
      assertEquals(INITIAL_NUM_NODES, PlacementInfoUtil.getTserversToBeRemoved(nodes).size());
      assertEquals(INITIAL_NUM_NODES, PlacementInfoUtil.getTserversToProvision(nodes).size());
      assertEquals(1, udtp.getPrimaryCluster().placementInfo.azStream().count());
      udtp.getPrimaryCluster().userIntent.regionList.add(Region.getByCode(p, "region-1").getUuid());
      PlacementInfoUtil.updateUniverseDefinition(
          udtp, t.customer.getId(), primaryCluster.uuid, EDIT);
      // Now we should have RF zones.
      assertEquals(REPLICATION_FACTOR, udtp.getPrimaryCluster().placementInfo.azStream().count());
    }
  }

  @Test
  public void testEditInstanceType() {
    for (TestData t : testData) {
      Universe universe = t.universe;
      UUID univUuid = t.univUuid;
      UniverseDefinitionTaskParams udtp = universe.getUniverseDetails();
      Cluster primaryCluster = udtp.getPrimaryCluster();
      udtp.setUniverseUUID(univUuid);
      Universe.saveDetails(univUuid, t.setAzUUIDs());
      t.setAzUUIDs(udtp);
      setPerAZCounts(primaryCluster.placementInfo, udtp.nodeDetailsSet);
      TestUtils.updateInstanceType(primaryCluster.userIntent, "m4.medium");

      // In case of onprem we need to add nodes.
      if (t.cloudType.equals(onprem)) {
        addNodes(t.az2, 4, "m4.medium");
        addNodes(t.az3, 4, "m4.medium");
        addNodes(t.az1, 4, "m4.medium");
      }

      PlacementInfoUtil.updateUniverseDefinition(
          udtp, t.customer.getId(), primaryCluster.uuid, EDIT);
      Set<NodeDetails> nodes = udtp.nodeDetailsSet;
      assertEquals(REPLICATION_FACTOR, PlacementInfoUtil.getMastersToBeRemoved(nodes).size());
      assertEquals(INITIAL_NUM_NODES, PlacementInfoUtil.getTserversToBeRemoved(nodes).size());
      assertEquals(INITIAL_NUM_NODES, PlacementInfoUtil.getTserversToProvision(nodes).size());
      assertEquals(0, PlacementInfoUtil.getMastersToProvision(nodes).size());
    }
  }

  @Test
  public void testPerAZShrinkPlacement() {
    for (TestData t : testData) {
      Universe universe = t.universe;
      UUID univUuid = t.univUuid;
      UniverseDefinitionTaskParams udtp = universe.getUniverseDetails();
      Cluster primaryCluster = udtp.getPrimaryCluster();
      udtp.setUniverseUUID(univUuid);
      t.setAzUUIDs(udtp);
      setPerAZCounts(primaryCluster.placementInfo, udtp.nodeDetailsSet);
      Universe.saveDetails(univUuid, t.setAzUUIDs());
      reduceEachAZsNodesByOne(primaryCluster.placementInfo);
      primaryCluster.userIntent.numNodes =
          PlacementInfoUtil.getNodeCountInPlacement(primaryCluster.placementInfo);
      PlacementInfoUtil.updateUniverseDefinition(
          udtp, t.customer.getId(), primaryCluster.uuid, CREATE);
      Set<NodeDetails> nodes = udtp.nodeDetailsSet;
      assertEquals(0, PlacementInfoUtil.getMastersToBeRemoved(nodes).size());
      assertEquals(0, PlacementInfoUtil.getMastersToProvision(nodes).size());
      assertEquals(3, PlacementInfoUtil.getTserversToBeRemoved(nodes).size());
      assertEquals(0, PlacementInfoUtil.getTserversToProvision(nodes).size());
      t.removeNodesAndVerify(nodes);
    }
  }

  @Test
  public void testPerAZExpandPlacement() {
    for (TestData t : testData) {
      Universe universe = t.universe;
      UUID univUuid = t.univUuid;
      UniverseDefinitionTaskParams udtp = universe.getUniverseDetails();
      Cluster primaryCluster = udtp.getPrimaryCluster();
      udtp.setUniverseUUID(univUuid);
      t.setAzUUIDs(udtp);
      setPerAZCounts(primaryCluster.placementInfo, udtp.nodeDetailsSet);
      Universe.saveDetails(univUuid, t.setAzUUIDs());
      increaseEachAZsNodesByOne(primaryCluster.placementInfo);
      primaryCluster.userIntent.numNodes =
          PlacementInfoUtil.getNodeCountInPlacement(primaryCluster.placementInfo);
      PlacementInfoUtil.updateUniverseDefinition(
          udtp, t.customer.getId(), primaryCluster.uuid, CREATE);
      Set<NodeDetails> nodes = udtp.nodeDetailsSet;
      assertEquals(0, PlacementInfoUtil.getMastersToBeRemoved(nodes).size());
      assertEquals(0, PlacementInfoUtil.getMastersToProvision(nodes).size());
      assertEquals(0, PlacementInfoUtil.getTserversToBeRemoved(nodes).size());
      assertEquals(3, PlacementInfoUtil.getTserversToProvision(nodes).size());
      t.removeNodesAndVerify(nodes);
    }
  }

  @Test
  public void testShrinkPlacement() {
    for (TestData t : testData) {
      Universe universe = t.universe;
      UUID univUuid = t.univUuid;
      UniverseDefinitionTaskParams udtp = universe.getUniverseDetails();
      Cluster primaryCluster = udtp.getPrimaryCluster();
      Universe.saveDetails(univUuid, t.setAzUUIDs());
      udtp.setUniverseUUID(univUuid);
      primaryCluster.userIntent.numNodes = INITIAL_NUM_NODES - 2;
      TestUtils.updateInstanceType(primaryCluster.userIntent, ApiUtils.UTIL_INST_TYPE);
      primaryCluster.userIntent.ybSoftwareVersion = "0.0.1";
      t.setAzUUIDs(udtp);
      setPerAZCounts(primaryCluster.placementInfo, udtp.nodeDetailsSet);
      PlacementInfoUtil.updateUniverseDefinition(
          udtp, t.customer.getId(), primaryCluster.uuid, CREATE);
      Set<NodeDetails> nodes = udtp.nodeDetailsSet;
      assertEquals(0, PlacementInfoUtil.getMastersToBeRemoved(nodes).size());
      assertEquals(0, PlacementInfoUtil.getMastersToProvision(nodes).size());
      assertEquals(2, PlacementInfoUtil.getTserversToBeRemoved(nodes).size());
      assertEquals(0, PlacementInfoUtil.getTserversToProvision(nodes).size());
      t.removeNodesAndVerify(nodes);

      udtp = Universe.getOrBadRequest(univUuid).getUniverseDetails();
      udtp.setUniverseUUID(univUuid);
      primaryCluster = udtp.getPrimaryCluster();
      primaryCluster.userIntent.numNodes -= 2;
      PlacementInfoUtil.updateUniverseDefinition(
          udtp, t.customer.getId(), primaryCluster.uuid, EDIT);
      nodes = udtp.nodeDetailsSet;
      assertEquals(0, PlacementInfoUtil.getMastersToBeRemoved(nodes).size());
      assertEquals(0, PlacementInfoUtil.getMastersToProvision(nodes).size());
      assertEquals(2, PlacementInfoUtil.getTserversToBeRemoved(nodes).size());
      assertEquals(0, PlacementInfoUtil.getTserversToProvision(nodes).size());
      t.removeNodesAndVerify(nodes);
    }
  }

  private void updateNodeCountInAZ(
      UniverseDefinitionTaskParams udtp,
      int cloudIndex,
      int change,
      Predicate<PlacementAZ> filter) {
    Optional<PlacementAZ> zone =
        udtp.getPrimaryCluster().placementInfo.cloudList.get(cloudIndex).regionList.stream()
            .flatMap(r -> r.azList.stream())
            .filter(filter)
            .findFirst();
    assertTrue(zone.isPresent());
    zone.get().numNodesInAZ += change;
  }

  /**
   * Tests what happens to universe taskParams when removing a node from the AZ selector, changing
   * the placementInfo. We first subtract node from `placementInfo` before CREATE operation to avoid
   * setting the mode to NEW_CONFIG, which would decommission all nodes and create new ones, adding
   * extra overhead to the setup operation. Change `userAZSelected` to indicate the AZ selector was
   * modified.
   */
  @Test
  public void testEditAZShrinkPlacement() {
    for (TestData t : testData) {
      Universe universe = t.universe;
      UUID univUuid = t.univUuid;
      UniverseDefinitionTaskParams udtp = universe.getUniverseDetails();
      Cluster primaryCluster = udtp.getPrimaryCluster();
      Universe.saveDetails(univUuid, t.setAzUUIDs());
      udtp.setUniverseUUID(univUuid);
      primaryCluster.userIntent.numNodes = INITIAL_NUM_NODES - 1;
      TestUtils.updateInstanceType(primaryCluster.userIntent, ApiUtils.UTIL_INST_TYPE);
      primaryCluster.userIntent.ybSoftwareVersion = "0.0.1";
      t.setAzUUIDs(udtp);
      setPerAZCounts(primaryCluster.placementInfo, udtp.nodeDetailsSet);
      PlacementInfoUtil.updateUniverseDefinition(
          udtp, t.customer.getId(), primaryCluster.uuid, CREATE);
      Set<NodeDetails> nodes = udtp.nodeDetailsSet;
      int oldSize = nodes.size();
      assertEquals(0, PlacementInfoUtil.getMastersToBeRemoved(nodes).size());
      assertEquals(0, PlacementInfoUtil.getMastersToProvision(nodes).size());
      assertEquals(1, PlacementInfoUtil.getTserversToBeRemoved(nodes).size());
      assertEquals(0, PlacementInfoUtil.getTserversToProvision(nodes).size());
      t.removeNodesAndVerify(nodes);

      udtp = universe.getUniverseDetails();

      // Don't remove node from the same availability zone, otherwise
      // updateUniverseDefinition will rebuild a lot of nodes (by unknown reason).
      List<UUID> zonesWithRemovedServers =
          nodes.stream()
              .filter(node -> !node.isActive())
              .map(node -> node.azUuid)
              .collect(Collectors.toList());
      updateNodeCountInAZ(udtp, 0, -1, p -> !zonesWithRemovedServers.contains(p.uuid));

      // Requires this flag to associate correct mode with update operation
      udtp.userAZSelected = true;
      primaryCluster = udtp.getPrimaryCluster();
      primaryCluster.userIntent.numNodes -= 1;
      PlacementInfoUtil.updateUniverseDefinition(
          udtp, t.customer.getId(), primaryCluster.uuid, EDIT);
      nodes = udtp.nodeDetailsSet;

      udtp = universe.getUniverseDetails();

      assertEquals(0, PlacementInfoUtil.getMastersToBeRemoved(nodes).size());
      assertEquals(0, PlacementInfoUtil.getMastersToProvision(nodes).size());
      assertEquals(2, PlacementInfoUtil.getTserversToBeRemoved(nodes).size());
      assertEquals(0, PlacementInfoUtil.getTserversToProvision(nodes).size());
      assertEquals(oldSize, nodes.size());
      t.removeNodesAndVerify(nodes);
    }
  }

  @Test
  public void testReplicationFactor() {
    for (TestData t : testData) {
      UUID univUuid = t.univUuid;
      UniverseDefinitionTaskParams ud = t.universe.getUniverseDetails();
      Universe.saveDetails(univUuid, t.setAzUUIDs());
      t.setAzUUIDs(ud);
      Set<NodeDetails> nodes = ud.nodeDetailsSet;
      assertEquals(0, PlacementInfoUtil.getMastersToBeRemoved(nodes).size());
      assertEquals(REPLICATION_FACTOR, t.universe.getMasters().size());
      assertEquals(REPLICATION_FACTOR, PlacementInfoUtil.getNumActiveMasters(nodes));
      assertEquals(INITIAL_NUM_NODES, nodes.size());
    }
  }

  @Test
  public void testPerAzReplicationFactor() {
    testData.clear();
    testData.add(new TestData(Common.CloudType.aws, 5, 5));
    TestData t = testData.get(0);
    UniverseDefinitionTaskParams ud = t.universe.getUniverseDetails();
    UUID univUuid = t.univUuid;
    Universe.saveDetails(univUuid, t.setAzUUIDs());
    t.setAzUUIDs(ud);
    int numAzs =
        t.universe.getUniverseDetails().getPrimaryCluster().placementInfo.cloudList.stream()
            .flatMap(cloud -> cloud.regionList.stream())
            .map(region -> region.azList.size())
            .reduce(0, Integer::sum);
    List<PlacementAZ> placementAZS =
        t.universe.getUniverseDetails().getPrimaryCluster().placementInfo.cloudList.stream()
            .flatMap(cloud -> cloud.regionList.stream())
            .flatMap(region -> region.azList.stream())
            .collect(Collectors.toList());
    Set<NodeDetails> nodes = ud.nodeDetailsSet;
    assertEquals(3, numAzs);
    assertEquals(0, PlacementInfoUtil.getMastersToBeRemoved(nodes).size());
    assertEquals(5, t.universe.getMasters().size());
    assertEquals(5, PlacementInfoUtil.getNumActiveMasters(nodes));
    assertEquals(5, nodes.size());

    for (PlacementAZ az : placementAZS) {
      if (az.numNodesInAZ == 2) {
        assertEquals(2, az.replicationFactor);
      } else if (az.numNodesInAZ == 1) {
        assertEquals(1, az.replicationFactor);
      } else {
        fail();
      }
    }
  }

  @Test
  public void testReplicationFactorFive() {
    testData.clear();
    testData.add(new TestData(Common.CloudType.aws, 5, 10));
    TestData t = testData.get(0);
    UniverseDefinitionTaskParams ud = t.universe.getUniverseDetails();
    UUID univUuid = t.univUuid;
    Universe.saveDetails(univUuid, t.setAzUUIDs());
    t.setAzUUIDs(ud);
    Set<NodeDetails> nodes = ud.nodeDetailsSet;
    assertEquals(0, PlacementInfoUtil.getMastersToBeRemoved(nodes).size());
    assertEquals(5, t.universe.getMasters().size());
    assertEquals(5, PlacementInfoUtil.getNumActiveMasters(nodes));
    assertEquals(10, nodes.size());
  }

  @Test
  public void testReplicationFactorOne() {
    testData.clear();
    testData.add(new TestData(Common.CloudType.aws, 1, 1));
    TestData t = testData.get(0);
    UniverseDefinitionTaskParams ud = t.universe.getUniverseDetails();
    UUID univUuid = t.univUuid;
    Universe.saveDetails(univUuid, t.setAzUUIDs());
    t.setAzUUIDs(ud);
    Set<NodeDetails> nodes = ud.nodeDetailsSet;
    assertEquals(0, PlacementInfoUtil.getMastersToBeRemoved(nodes).size());
    assertEquals(1, t.universe.getMasters().size());
    assertEquals(1, PlacementInfoUtil.getNumActiveMasters(nodes));
    assertEquals(1, nodes.size());
  }

  @Test
  public void testReplicationFactorNotAllowed() {
    testData.clear();
    try {
      testData.add(new TestData(Common.CloudType.aws, 4, 10));
    } catch (UnsupportedOperationException e) {
      assertTrue(e.getMessage().contains("Replication factor 4 not allowed"));
    }
  }

  @Test
  public void testPrimaryReplicationFactorNineRequiresRuntimeConfig() {
    mutableConfigFactory
        .globalRuntimeConf()
        .setValue(GlobalConfKeys.enablePrimaryRf9.getKey(), "false");

    UnsupportedOperationException disabledEx =
        assertThrows(
            UnsupportedOperationException.class,
            () -> PlacementInfoUtil.verifyNumNodesAndRF(ClusterType.PRIMARY, 9, 9));
    assertTrue(disabledEx.getMessage().contains("Replication factor 9 not allowed"));

    try {
      mutableConfigFactory
          .globalRuntimeConf()
          .setValue(GlobalConfKeys.enablePrimaryRf9.getKey(), "true");
      PlacementInfoUtil.verifyNumNodesAndRF(ClusterType.PRIMARY, 9, 9);
    } finally {
      mutableConfigFactory
          .globalRuntimeConf()
          .setValue(GlobalConfKeys.enablePrimaryRf9.getKey(), "false");
    }
  }

  @Test
  public void testPrimaryReplicationFactorNineAllowedOnlyForExistingRf9WhenDisabled() {
    mutableConfigFactory
        .globalRuntimeConf()
        .setValue(GlobalConfKeys.enablePrimaryRf9.getKey(), "false");

    PlacementInfoUtil.verifyNumNodesAndRF(
        ClusterType.PRIMARY, 9, 9, 9 /* currentReplicationFactor */);

    UnsupportedOperationException increaseEx =
        assertThrows(
            UnsupportedOperationException.class,
            () ->
                PlacementInfoUtil.verifyNumNodesAndRF(
                    ClusterType.PRIMARY, 9, 9, 7 /* currentReplicationFactor */));
    assertTrue(increaseEx.getMessage().contains("Replication factor 9 not allowed"));
  }

  @Test
  public void testReplicationFactorAllowedForReadOnly() {
    for (TestData t : testData) {
      Universe universe = t.universe;
      UniverseDefinitionTaskParams udtp = universe.getUniverseDetails();
      UUID clusterUUID = UUID.randomUUID();
      udtp.setUniverseUUID(t.univUuid);
      UserIntent userIntent = getReadReplicaUserIntent(t, 4);
      udtp.upsertCluster(userIntent, null, null, clusterUUID);
      universe.setUniverseDetails(udtp);
      PlacementInfoUtil.updateUniverseDefinition(udtp, t.customer.getId(), clusterUUID, CREATE);
    }
  }

  @Test
  public void testReplicationFactorAndNodesMismatch() {
    testData.clear();
    try {
      testData.add(new TestData(Common.CloudType.aws, 7, 3));
    } catch (UnsupportedOperationException e) {
      assertTrue(e.getMessage().contains("Number of nodes 3 cannot be less than the replication"));
    }
  }

  @Test
  public void testCreateInstanceType() {
    int numMasters = 3;
    int numTservers = 3;
    String newType = "m4.medium";
    TestData t = new TestData(Common.CloudType.aws, numMasters, numTservers);
    t.customer = ModelFactory.testCustomer("Test Customer 1");
    UniverseDefinitionTaskParams ud = t.universe.getUniverseDetails();
    t.setAzUUIDs(ud);
    Cluster primaryCluster = ud.getPrimaryCluster();
    PlacementInfoUtil.updateUniverseDefinition(ud, t.customer.getId(), primaryCluster.uuid, CREATE);
    Set<NodeDetails> nodes = ud.getNodesInCluster(ud.getPrimaryCluster().uuid);
    for (NodeDetails node : nodes) {
      assertEquals(ApiUtils.UTIL_INST_TYPE, node.cloudInfo.instance_type);
    }
    assertEquals(0, PlacementInfoUtil.getMastersToBeRemoved(nodes).size());
    assertEquals(3, nodes.size());
    TestUtils.updateInstanceType(primaryCluster.userIntent, newType);
    PlacementInfoUtil.updateUniverseDefinition(ud, t.customer.getId(), primaryCluster.uuid, CREATE);
    nodes = ud.getNodesInCluster(primaryCluster.uuid);
    assertEquals(0, PlacementInfoUtil.getMastersToProvision(nodes).size());
    assertEquals(numTservers, PlacementInfoUtil.getTserversToProvision(nodes).size());
    for (NodeDetails node : nodes) {
      assertEquals(newType, node.cloudInfo.instance_type);
    }
  }

  @Test
  public void testRemoveNodeByName() {
    testData.clear();
    testData.add(new TestData(Common.CloudType.aws, 5, 10));
    TestData t = testData.get(0);
    UniverseDefinitionTaskParams ud = t.universe.getUniverseDetails();
    UUID univUuid = t.univUuid;
    Universe.saveDetails(univUuid, t.setAzUUIDs());
    t.setAzUUIDs(ud);
    Set<NodeDetails> nodes = ud.nodeDetailsSet;
    Iterator<NodeDetails> nodeIter = nodes.iterator();
    NodeDetails nodeToBeRemoved = nodeIter.next();
    removeNodeByName(nodeToBeRemoved.nodeName, nodes);
    // Assert that node no longer exists
    Iterator<NodeDetails> newNodeIter = ud.nodeDetailsSet.iterator();
    boolean nodeFound = false;
    while (newNodeIter.hasNext()) {
      NodeDetails newNode = newNodeIter.next();
      if (newNode.nodeName.equals(nodeToBeRemoved.nodeName)) {
        nodeFound = true;
      }
    }
    assertFalse(nodeFound);
    assertEquals(nodes.size(), 9);
  }

  @Test
  public void testUpdateUniverseDefinitionForCreate() {
    Customer customer = ModelFactory.testCustomer();
    createUniverse(customer.getId());
    Provider p =
        testData.stream()
            .filter(t -> t.provider.getCode().equals(onprem.name()))
            .findFirst()
            .get()
            .provider;
    Optional<Region> optional =
        p.getAllRegions().stream().filter(r -> r.getCode().equals("region-1")).findFirst();
    Region r =
        optional.isPresent()
            ? optional.get()
            : Region.create(p, "region-1", "PlacementRegion 1", "default-image");
    AvailabilityZone az1 = AvailabilityZone.createOrThrow(r, "az-1", "PlacementAZ 1", "subnet-1");
    AvailabilityZone az2 = AvailabilityZone.createOrThrow(r, "az-2", "PlacementAZ 2", "subnet-2");
    AvailabilityZone az3 = AvailabilityZone.createOrThrow(r, "az-3", "PlacementAZ 3", "subnet-3");
    InstanceType i =
        InstanceType.upsert(
            p.getUuid(), "type.small", 10, 5.5, new InstanceType.InstanceTypeDetails());
    for (String ip : ImmutableList.of("1.2.3.4", "2.3.4.5", "3.4.5.6")) {
      NodeInstanceFormData.NodeInstanceData node = new NodeInstanceFormData.NodeInstanceData();
      node.ip = ip;
      node.instanceType = i.getInstanceTypeCode();
      node.sshUser = "centos";
      node.region = r.getCode();
      node.zone = az1.getCode();
      NodeInstance.create(az1.getUuid(), node);
    }
    UniverseDefinitionTaskParams utd = new UniverseDefinitionTaskParams();
    UserIntent userIntent = getTestUserIntent(r, p, i, 3);
    userIntent.providerType = onprem;
    utd.upsertPrimaryCluster(userIntent, null, null);

    PlacementInfoUtil.updateUniverseDefinition(
        utd, customer.getId(), utd.getPrimaryCluster().uuid, CREATE);
    Set<UUID> azUUIDSet =
        utd.nodeDetailsSet.stream().map(node -> node.azUuid).collect(Collectors.toSet());
    assertTrue(azUUIDSet.contains(az1.getUuid()));
    assertFalse(azUUIDSet.contains(az2.getUuid()));
    assertFalse(azUUIDSet.contains(az3.getUuid()));
  }

  @Test
  public void testUpdateUniverseDefinitionForEdit() {
    Customer customer = ModelFactory.testCustomer();
    Universe universe = createUniverse(customer.getId());
    Provider p =
        testData.stream()
            .filter(t -> t.provider.getCode().equals(onprem.name()))
            .findFirst()
            .get()
            .provider;
    Optional<Region> optional =
        p.getAllRegions().stream().filter(r -> r.getCode().equals("region-1")).findFirst();
    Region r =
        optional.isPresent()
            ? optional.get()
            : Region.create(p, "region-1", "PlacementRegion 1", "default-image");
    AvailabilityZone az1 = AvailabilityZone.createOrThrow(r, "az-1", "PlacementAZ 1", "subnet-1");
    AvailabilityZone az2 = AvailabilityZone.createOrThrow(r, "az-2", "PlacementAZ 2", "subnet-2");
    AvailabilityZone az3 = AvailabilityZone.createOrThrow(r, "az-3", "PlacementAZ 3", "subnet-3");
    InstanceType i =
        InstanceType.upsert(
            p.getUuid(), "type.small", 10, 5.5, new InstanceType.InstanceTypeDetails());

    addNodes(az1, 4, i.getInstanceTypeCode());
    UniverseDefinitionTaskParams utd = new UniverseDefinitionTaskParams();
    UserIntent userIntent = getTestUserIntent(r, p, i, 3);
    utd.setUniverseUUID(universe.getUniverseUUID());
    userIntent.universeName = universe.getName();
    userIntent.providerType = CloudType.onprem;
    userIntent.preferredRegion = userIntent.regionList.get(0);
    userIntent.ybSoftwareVersion = "1.1";

    utd.upsertPrimaryCluster(userIntent, null, null);
    PlacementInfoUtil.updateUniverseDefinition(
        utd, customer.getId(), utd.getPrimaryCluster().uuid, CREATE);

    UniverseUpdater updater = universe1 -> universe1.setUniverseDetails(utd);
    Universe.saveDetails(universe.getUniverseUUID(), updater);
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());

    UniverseDefinitionTaskParams editTestUTD = universe.getUniverseDetails();
    PlacementInfo testPlacement = editTestUTD.getPrimaryCluster().placementInfo;
    editTestUTD.getPrimaryCluster().userIntent.numNodes = 4;
    PlacementInfoUtil.updateUniverseDefinition(
        editTestUTD, customer.getId(), editTestUTD.getPrimaryCluster().uuid, EDIT);
    Set<UUID> azUUIDSet =
        editTestUTD.nodeDetailsSet.stream().map(node -> node.azUuid).collect(Collectors.toSet());
    assertTrue(azUUIDSet.contains(az1.getUuid()));
    assertFalse(azUUIDSet.contains(az2.getUuid()));
    assertFalse(azUUIDSet.contains(az3.getUuid()));

    // Add new placement zone
    PlacementInfoUtil.addPlacementZone(az2.getUuid(), testPlacement);
    addNodes(az2, 1, i.getInstanceTypeCode());
    assertEquals(2, testPlacement.azStream().count());
    PlacementInfoUtil.updateUniverseDefinition(
        editTestUTD, customer.getId(), editTestUTD.getPrimaryCluster().uuid, EDIT);
    Map<UUID, Integer> azUuidToNumNodes =
        PlacementInfoUtil.getAzUuidToNumNodes(editTestUTD.nodeDetailsSet);
    assertEquals(1, (int) azUuidToNumNodes.get(az2.getUuid()));
    assertEquals(3, (int) azUuidToNumNodes.get(az1.getUuid()));

    // Reset config
    editTestUTD.resetAZConfig = true;
    PlacementInfoUtil.updateUniverseDefinition(
        editTestUTD, customer.getId(), editTestUTD.getPrimaryCluster().uuid, EDIT);
    assertEquals(1, editTestUTD.getPrimaryCluster().placementInfo.azStream().count());
  }

  @Test
  public void testUniverseDefinitionClone() {
    for (TestData t : testData) {
      Universe universe = t.universe;
      UniverseDefinitionTaskParams oldTaskParams = universe.getUniverseDetails();

      UserIntent oldIntent = oldTaskParams.getPrimaryCluster().userIntent;
      oldIntent.preferredRegion = UUID.randomUUID();
      UserIntent newIntent = oldIntent.clone();
      oldIntent.tserverGFlags.put("emulate_redis_responses", "false");
      oldIntent.masterGFlags.put("emulate_redis_responses", "false");
      newIntent.preferredRegion = UUID.randomUUID();

      // Verify that the old userIntent tserverGFlags is non empty and the new tserverGFlags is
      // empty
      assertThat(
          oldIntent.tserverGFlags.toString(),
          allOf(notNullValue(), equalTo("{emulate_redis_responses=false}")));
      assertTrue(newIntent.tserverGFlags.isEmpty());

      // Verify that old userIntent masterGFlags is non empty and new masterGFlags is empty.
      assertThat(
          oldIntent.masterGFlags.toString(),
          allOf(notNullValue(), equalTo("{emulate_redis_responses=false}")));
      assertTrue(newIntent.masterGFlags.isEmpty());

      // Verify that preferred region UUID was not mutated in the clone operation
      assertNotEquals(oldIntent.preferredRegion.toString(), newIntent.preferredRegion.toString());
    }
  }

  @Test
  public void testAffinitizedPlacement() {
    for (TestData t : testData) {
      Universe universe = t.universe;
      UUID univUuid = t.univUuid;
      UniverseDefinitionTaskParams udtp = universe.getUniverseDetails();
      Cluster primaryCluster = udtp.getPrimaryCluster();
      Universe.saveDetails(univUuid, t.setAzUUIDs());
      udtp.setUniverseUUID(univUuid);
      TestUtils.updateInstanceType(primaryCluster.userIntent, ApiUtils.UTIL_INST_TYPE);
      primaryCluster.userIntent.ybSoftwareVersion = "0.0.1";
      t.setAzUUIDs(udtp);
      Map<UUID, Integer> azToNum = PlacementInfoUtil.getAzUuidToNumNodes(udtp.nodeDetailsSet);
      PlacementInfo pi = primaryCluster.placementInfo;
      for (PlacementCloud cloud : pi.cloudList) {
        for (PlacementRegion region : cloud.regionList) {
          int count = 0;
          for (PlacementAZ az : region.azList) {
            az.numNodesInAZ = azToNum.get(az.uuid);
            if (az.isAffinitized && count > 0) {
              az.isAffinitized = false;
            }
            count++;
          }
        }
      }

      PlacementInfoUtil.updateUniverseDefinition(
          udtp, t.customer.getId(), primaryCluster.uuid, EDIT);
      Set<NodeDetails> nodes = udtp.nodeDetailsSet;
      // Should not change process counts or node distribution.
      assertEquals(0, PlacementInfoUtil.getMastersToBeRemoved(nodes).size());
      assertEquals(0, PlacementInfoUtil.getMastersToProvision(nodes).size());
      assertEquals(0, PlacementInfoUtil.getTserversToBeRemoved(nodes).size());
      assertEquals(0, PlacementInfoUtil.getTserversToProvision(nodes).size());
      Map<UUID, Integer> newAZToNum = PlacementInfoUtil.getAzUuidToNumNodes(nodes);
      assertEquals(azToNum, newAZToNum);
    }
  }

  @Test(expected = IllegalArgumentException.class)
  public void testNoChangesLeadToError() {
    for (TestData t : testData) {
      Universe universe = t.universe;
      UniverseDefinitionTaskParams udtp = universe.getUniverseDetails();
      Cluster primaryCluster = udtp.getPrimaryCluster();

      PlacementInfoUtil.updateUniverseDefinition(
          udtp, t.customer.getId(), primaryCluster.uuid, EDIT);
    }
  }

  private void createInstanceType(UUID providerId, String type) {
    InstanceType.InstanceTypeDetails instanceTypeDetails = new InstanceType.InstanceTypeDetails();
    InstanceType.VolumeDetails volumeDetails = new InstanceType.VolumeDetails();
    volumeDetails.volumeType = InstanceType.VolumeType.SSD;
    volumeDetails.volumeSizeGB = 100;
    volumeDetails.mountPath = "/";
    instanceTypeDetails.volumeDetailsList = Collections.singletonList(volumeDetails);
    InstanceType.upsert(providerId, type, 1, 100d, instanceTypeDetails);
  }

  @Test
  public void testPopulateClusterIndices() {
    for (TestData t : testData) {
      Universe universe = t.universe;
      UniverseDefinitionTaskParams udtp = universe.getUniverseDetails();

      UUID readOnlyUuid0 = UUID.randomUUID();
      UUID readOnlyUuid1 = UUID.randomUUID();
      UUID readOnlyUuid2 = UUID.randomUUID();
      UUID readOnlyUuid3 = UUID.randomUUID();

      udtp.upsertCluster(null, null, null, readOnlyUuid0);
      udtp.upsertCluster(null, null, null, readOnlyUuid1);

      PlacementInfoUtil.populateClusterIndices(udtp);

      List<Cluster> readOnlyClusters = udtp.getReadOnlyClusters();
      assertEquals(2, readOnlyClusters.size());
      assertEquals(1, readOnlyClusters.get(0).index);
      assertEquals(2, readOnlyClusters.get(1).index);

      udtp.upsertCluster(null, null, null, readOnlyUuid2);

      PlacementInfoUtil.populateClusterIndices(udtp);

      readOnlyClusters = udtp.getReadOnlyClusters();
      assertEquals(3, readOnlyClusters.size());
      assertEquals(1, readOnlyClusters.get(0).index);
      assertEquals(2, readOnlyClusters.get(1).index);
      assertEquals(3, readOnlyClusters.get(2).index);

      udtp.clusters.clear();

      udtp.upsertCluster(null, null, null, readOnlyUuid3);

      PlacementInfoUtil.populateClusterIndices(udtp);

      readOnlyClusters = udtp.getReadOnlyClusters();
      assertEquals(1, readOnlyClusters.size());
      assertEquals(4, readOnlyClusters.get(0).index);
    }
  }

  @Test
  public void testNumNodesChangeDuringReadOnlyClusterCreate() {
    for (TestData t : testData) {
      Universe universe = t.universe;
      UniverseDefinitionTaskParams udtp = universe.getUniverseDetails();
      UUID clusterUUID = UUID.randomUUID();
      udtp.setUniverseUUID(t.univUuid);
      UserIntent userIntent = getReadReplicaUserIntent(t, 1);
      udtp.upsertCluster(userIntent, null, null, clusterUUID);
      universe.setUniverseDetails(udtp);
      PlacementInfoUtil.updateUniverseDefinition(udtp, t.customer.getId(), clusterUUID, CREATE);
      Cluster readOnlyCluster = udtp.getReadOnlyClusters().get(0);
      assertEquals(readOnlyCluster.uuid, clusterUUID);
      readOnlyCluster.userIntent.numNodes = userIntent.numNodes + 2;
      PlacementInfoUtil.updateUniverseDefinition(udtp, t.customer.getId(), clusterUUID, CREATE);
      Set<NodeDetails> nodes = udtp.nodeDetailsSet;
      assertEquals(0, PlacementInfoUtil.getMastersToBeRemoved(nodes).size());
      Set<NodeDetails> readOnlyTservers = PlacementInfoUtil.getTserversToProvision(nodes);
      assertEquals(3, readOnlyTservers.size());
      for (NodeDetails node : readOnlyTservers) {
        assertEquals(node.placementUuid, clusterUUID);
      }
    }
  }

  private enum TagTest {
    DEFAULT,
    WITH_EXPAND,
    WITH_FULL_MOVE
  }

  @Test
  public void testEditInstanceTags() {
    testEditInstanceTagsHelper(TagTest.DEFAULT);
  }

  @Test
  public void testEditInstanceTagsWithExpand() {
    testEditInstanceTagsHelper(TagTest.WITH_EXPAND);
  }

  @Test
  public void testEditInstanceTagsWithFullMove() {
    testEditInstanceTagsHelper(TagTest.WITH_FULL_MOVE);
  }

  private void testEditInstanceTagsHelper(TagTest mode) {
    for (TestData t : testData) {
      // Edit tags are only applicable for aws
      if (t.cloudType.equals(onprem)) {
        continue;
      }
      Universe universe = t.universe;
      UUID univUuid = t.univUuid;
      UniverseDefinitionTaskParams udtp = universe.getUniverseDetails();
      Cluster primaryCluster = udtp.getPrimaryCluster();
      udtp.setUniverseUUID(univUuid);
      Universe.saveDetails(univUuid, t.setAzUUIDs());
      t.setAzUUIDs(udtp);
      setPerAZCounts(primaryCluster.placementInfo, udtp.nodeDetailsSet);
      Map<String, String> myTags = ImmutableMap.of("MyKey", "MyValue", "Keys", "Values");
      ProviderInitializer pi =
          TestUtils.existingProviderInitializer(primaryCluster.userIntent).setInstanceTags(myTags);
      switch (mode) {
        case WITH_EXPAND:
          primaryCluster.userIntent.numNodes = INITIAL_NUM_NODES + 2;
          break;
        case WITH_FULL_MOVE:
          pi.setInstanceType("m4.medium");
          break;
        case DEFAULT:
          break;
      }
      PlacementInfoUtil.updateUniverseDefinition(
          udtp, t.customer.getId(), primaryCluster.uuid, EDIT);
      Set<NodeDetails> nodes = udtp.nodeDetailsSet;
      assertEquals(
          mode == TagTest.WITH_FULL_MOVE ? REPLICATION_FACTOR : 0,
          PlacementInfoUtil.getMastersToBeRemoved(nodes).size());
      assertEquals(
          mode == TagTest.WITH_FULL_MOVE ? INITIAL_NUM_NODES : 0,
          PlacementInfoUtil.getTserversToBeRemoved(nodes).size());
      assertEquals(
          mode == TagTest.WITH_EXPAND
              ? 2
              : (mode == TagTest.WITH_FULL_MOVE ? INITIAL_NUM_NODES : 0),
          PlacementInfoUtil.getTserversToProvision(nodes).size());
      assertEquals(0, PlacementInfoUtil.getMastersToProvision(nodes).size());

      assertEquals(
          myTags,
          udtp.getPrimaryCluster()
              .userIntent
              .getInstanceTagsForProvider(
                  udtp.getPrimaryCluster().userIntent.maybeGetSingleProviderUUID().get()));
    }
  }

  @Test
  public void testK8sGetDomainPerAZ() {
    String customerCode = String.valueOf(customerIdx.nextInt(99999));
    Customer k8sCustomer =
        ModelFactory.testCustomer(customerCode, String.format("Test Customer %s", customerCode));
    Provider k8sProvider = ModelFactory.newProvider(k8sCustomer, CloudType.kubernetes);
    Region r1 = Region.create(k8sProvider, "region-1", "Region 1", "yb-image-1");
    Region r2 = Region.create(k8sProvider, "region-2", "Region 2", "yb-image-1");
    AvailabilityZone az1 =
        AvailabilityZone.createOrThrow(r1, "PlacementAZ " + 1, "az-" + 1, "subnet-" + 1);
    AvailabilityZone az2 =
        AvailabilityZone.createOrThrow(r1, "PlacementAZ " + 2, "az-" + 2, "subnet-" + 2);
    AvailabilityZone az3 =
        AvailabilityZone.createOrThrow(r2, "PlacementAZ " + 3, "az-" + 3, "subnet-" + 3);
    PlacementInfo pi = new PlacementInfo();
    PlacementInfoUtil.addPlacementZone(az1.getUuid(), pi);
    PlacementInfoUtil.addPlacementZone(az2.getUuid(), pi);
    PlacementInfoUtil.addPlacementZone(az3.getUuid(), pi);
    Map<String, String> config = new HashMap<>();
    config.put("KUBE_DOMAIN", "test");
    az1.updateConfig(config);
    az1.save();
    az2.updateConfig(config);
    az2.save();
    az3.updateConfig(config);
    az3.save();
    Map<UUID, String> expectedDomains = new HashMap<>();
    expectedDomains.put(az1.getUuid(), "test");
    expectedDomains.put(az2.getUuid(), "test");
    expectedDomains.put(az3.getUuid(), "test");
    assertEquals(expectedDomains, KubernetesUtil.getDomainPerAZ(pi));
  }

  @Test
  public void testK8sSelectMastersSingleZone() {
    String customerCode = String.valueOf(customerIdx.nextInt(99999));
    Customer k8sCustomer =
        ModelFactory.testCustomer(customerCode, String.format("Test Customer %s", customerCode));
    Provider k8sProvider = ModelFactory.newProvider(k8sCustomer, CloudType.kubernetes);
    Region r1 = Region.create(k8sProvider, "region-1", "Region 1", "yb-image-1");
    AvailabilityZone az1 =
        AvailabilityZone.createOrThrow(r1, "PlacementAZ " + 1, "az-" + 1, "subnet-" + 1);
    PlacementInfo pi = new PlacementInfo();
    PlacementInfoUtil.addPlacementZone(az1.getUuid(), pi);
    pi.cloudList.get(0).regionList.get(0).azList.get(0).numNodesInAZ = 3;
    PlacementInfoUtil.selectNumMastersAZ(pi, 3, pi.getAllAZUUIDs());
    assertEquals(3, pi.cloudList.get(0).regionList.get(0).azList.get(0).replicationFactor);
  }

  @Test
  @Parameters({
    "1, 1, 1, 3, 1, 1, 1",
    "2, 2, 3, 3, 1, 1, 1",
    "5, 5, 5, 5, 2, 2, 1",
    "3, 3, 3, 7, 3, 2, 2"
  })
  public void testK8sSelectMastersMultiRegion(
      int numNodesInAZ0,
      int numNodesInAZ1,
      int numNodesInAZ2,
      int numRF,
      int expectValAZ0,
      int expectValAZ1,
      int expectValAZ2) {
    String customerCode = String.valueOf(customerIdx.nextInt(99999));
    Customer k8sCustomer =
        ModelFactory.testCustomer(customerCode, String.format("Test Customer %s", customerCode));
    Provider k8sProvider = ModelFactory.newProvider(k8sCustomer, CloudType.kubernetes);
    Region r1 = Region.create(k8sProvider, "region-1", "Region 1", "yb-image-1");
    Region r2 = Region.create(k8sProvider, "region-2", "Region 2", "yb-image-1");
    AvailabilityZone az1 =
        AvailabilityZone.createOrThrow(r1, "PlacementAZ " + 1, "az-" + 1, "subnet-" + 1);
    AvailabilityZone az2 =
        AvailabilityZone.createOrThrow(r2, "PlacementAZ " + 2, "az-" + 2, "subnet-" + 2);
    AvailabilityZone az3 =
        AvailabilityZone.createOrThrow(r2, "PlacementAZ " + 3, "az-" + 3, "subnet-" + 3);
    PlacementInfo pi = new PlacementInfo();
    PlacementInfoUtil.addPlacementZone(az1.getUuid(), pi);
    PlacementInfoUtil.addPlacementZone(az2.getUuid(), pi);
    PlacementInfoUtil.addPlacementZone(az3.getUuid(), pi);
    pi.cloudList.get(0).regionList.get(0).azList.get(0).numNodesInAZ = numNodesInAZ0;
    pi.cloudList.get(0).regionList.get(1).azList.get(0).numNodesInAZ = numNodesInAZ1;
    pi.cloudList.get(0).regionList.get(1).azList.get(1).numNodesInAZ = numNodesInAZ2;
    PlacementInfoUtil.selectNumMastersAZ(pi, numRF, pi.getAllAZUUIDs());
    assertEquals(
        expectValAZ0, pi.cloudList.get(0).regionList.get(0).azList.get(0).replicationFactor);
    assertEquals(
        expectValAZ1, pi.cloudList.get(0).regionList.get(1).azList.get(0).replicationFactor);
    assertEquals(
        expectValAZ2, pi.cloudList.get(0).regionList.get(1).azList.get(1).replicationFactor);
  }

  @Test
  @Parameters({"1, 2, 3, 1, 2", "2, 2, 3, 2, 1", "5, 5, 5, 3, 2", "3, 3, 3, 2, 1"})
  public void testK8sSelectMastersMultiZone(
      int numNodesInAZ0, int numNodesInAZ1, int numRF, int expectValAZ0, int expectValAZ1) {
    String customerCode = String.valueOf(customerIdx.nextInt(99999));
    Customer k8sCustomer =
        ModelFactory.testCustomer(customerCode, String.format("Test Customer %s", customerCode));
    Provider k8sProvider = ModelFactory.newProvider(k8sCustomer, CloudType.kubernetes);
    Region r1 = Region.create(k8sProvider, "region-1", "Region 1", "yb-image-1");
    AvailabilityZone az1 =
        AvailabilityZone.createOrThrow(r1, "PlacementAZ " + 1, "az-" + 1, "subnet-" + 1);
    AvailabilityZone az2 =
        AvailabilityZone.createOrThrow(r1, "PlacementAZ " + 2, "az-" + 2, "subnet-" + 2);
    PlacementInfo pi = new PlacementInfo();
    PlacementInfoUtil.addPlacementZone(az1.getUuid(), pi);
    PlacementInfoUtil.addPlacementZone(az2.getUuid(), pi);
    pi.cloudList.get(0).regionList.get(0).azList.get(0).numNodesInAZ = numNodesInAZ0;
    pi.cloudList.get(0).regionList.get(0).azList.get(1).numNodesInAZ = numNodesInAZ1;
    PlacementInfoUtil.selectNumMastersAZ(pi, numRF, pi.getAllAZUUIDs());
    assertEquals(
        expectValAZ0, pi.cloudList.get(0).regionList.get(0).azList.get(0).replicationFactor);
    assertEquals(
        expectValAZ1, pi.cloudList.get(0).regionList.get(0).azList.get(1).replicationFactor);
  }

  @Test
  public void testK8sGetMastersPerAZ() {
    String customerCode = String.valueOf(customerIdx.nextInt(99999));
    Customer k8sCustomer =
        ModelFactory.testCustomer(customerCode, String.format("Test Customer %s", customerCode));
    Provider k8sProvider = ModelFactory.newProvider(k8sCustomer, CloudType.kubernetes);
    Region r1 = Region.create(k8sProvider, "region-1", "Region 1", "yb-image-1");
    AvailabilityZone az1 =
        AvailabilityZone.createOrThrow(r1, "PlacementAZ " + 1, "az-" + 1, "subnet-" + 1);
    AvailabilityZone az2 =
        AvailabilityZone.createOrThrow(r1, "PlacementAZ " + 2, "az-" + 2, "subnet-" + 2);
    PlacementInfo pi = new PlacementInfo();
    PlacementInfoUtil.addPlacementZone(az1.getUuid(), pi);
    PlacementInfoUtil.addPlacementZone(az2.getUuid(), pi);
    pi.cloudList.get(0).regionList.get(0).azList.get(0).numNodesInAZ = 1;
    pi.cloudList.get(0).regionList.get(0).azList.get(1).numNodesInAZ = 2;
    Map<UUID, Integer> expectedMastersPerAZ = new HashMap<>();
    expectedMastersPerAZ.put(az1.getUuid(), 1);
    expectedMastersPerAZ.put(az2.getUuid(), 2);
    PlacementInfoUtil.selectNumMastersAZ(pi, 3, pi.getAllAZUUIDs());
    Map<UUID, Integer> mastersPerAZ = PlacementInfoUtil.getNumMasterPerAZ(pi);
    assertEquals(expectedMastersPerAZ, mastersPerAZ);
  }

  @Test
  public void testK8sGetTServersPerAZ() {
    String customerCode = String.valueOf(customerIdx.nextInt(99999));
    Customer k8sCustomer =
        ModelFactory.testCustomer(customerCode, String.format("Test Customer %s", customerCode));
    Provider k8sProvider = ModelFactory.newProvider(k8sCustomer, CloudType.kubernetes);
    Region r1 = Region.create(k8sProvider, "region-1", "Region 1", "yb-image-1");
    AvailabilityZone az1 =
        AvailabilityZone.createOrThrow(r1, "PlacementAZ " + 1, "az-" + 1, "subnet-" + 1);
    AvailabilityZone az2 =
        AvailabilityZone.createOrThrow(r1, "PlacementAZ " + 2, "az-" + 2, "subnet-" + 2);
    PlacementInfo pi = new PlacementInfo();
    PlacementInfoUtil.addPlacementZone(az1.getUuid(), pi);
    PlacementInfoUtil.addPlacementZone(az2.getUuid(), pi);
    pi.cloudList.get(0).regionList.get(0).azList.get(0).numNodesInAZ = 1;
    pi.cloudList.get(0).regionList.get(0).azList.get(1).numNodesInAZ = 2;
    Map<UUID, Integer> expectedTServersPerAZ = new HashMap<>();
    expectedTServersPerAZ.put(az1.getUuid(), 1);
    expectedTServersPerAZ.put(az2.getUuid(), 2);
    PlacementInfoUtil.selectNumMastersAZ(pi, 3, pi.getAllAZUUIDs());
    Map<UUID, Integer> tServersPerAZ = PlacementInfoUtil.getNumTServerPerAZ(pi);
    assertEquals(expectedTServersPerAZ, tServersPerAZ);
  }

  @Test
  public void testK8sRF5GeoPartitioned() {
    String customerCode = String.valueOf(customerIdx.nextInt(99999));
    Customer k8sCustomer =
        ModelFactory.testCustomer(customerCode, String.format("Test Customer %s", customerCode));
    Provider k8sProvider = ModelFactory.newProvider(k8sCustomer, CloudType.kubernetes);
    PlacementInfo pi = new PlacementInfo();
    AtomicInteger zoneIdx = new AtomicInteger();
    Consumer<Region> createAZ =
        (region) -> {
          int idx = zoneIdx.incrementAndGet();
          AvailabilityZone az =
              AvailabilityZone.createOrThrow(
                  region, "PlacementAZ " + idx, "az-" + idx, "subnet-" + idx);
          PlacementInfoUtil.addPlacementZone(az.getUuid(), pi);
        };
    Region r1 = Region.create(k8sProvider, "region-1", "Region 1", "yb-image-1");
    createAZ.accept(r1);
    createAZ.accept(r1);
    createAZ.accept(r1);
    Region r2 = Region.create(k8sProvider, "region-2", "Region 2", "yb-image-2");
    createAZ.accept(r2);
    createAZ.accept(r2);
    createAZ.accept(r2);
    Region r3 = Region.create(k8sProvider, "region-3", "Region 3", "yb-image-3");
    createAZ.accept(r3);
    createAZ.accept(r3);
    createAZ.accept(r3);
    assertEquals(9, pi.azStream().count());
    int total = pi.azStream().mapToInt(az -> az.replicationFactor).sum();
    assertEquals(9, total);
    PlacementInfoUtil.selectNumMastersAZ(pi, 5, pi.getAllAZUUIDs());
    assertEquals(9, pi.azStream().count());
    int total2 = pi.azStream().mapToInt(az -> az.replicationFactor).sum();
    assertEquals(5, total2);
  }

  @Test
  public void testK8sGetConfigPerAZ() {
    String customerCode = String.valueOf(customerIdx.nextInt(99999));
    Customer k8sCustomer =
        ModelFactory.testCustomer(customerCode, String.format("Test Customer %s", customerCode));
    Provider k8sProvider = ModelFactory.newProvider(k8sCustomer, CloudType.kubernetes);
    k8sProvider.getDetails().setCloudInfo(new ProviderDetails.CloudInfo());
    k8sProvider.getDetails().getCloudInfo().setKubernetes(new KubernetesInfo());
    k8sProvider.getDetails().getCloudInfo().getKubernetes().setLegacyK8sProvider(false);
    k8sProvider.getDetails().getCloudInfo().getKubernetes().setKubeConfig("k8s-1");
    k8sProvider.save();

    Region r1 = Region.create(k8sProvider, "region-1", "Region 1", "yb-image-1");
    Region r2 = Region.create(k8sProvider, "region-2", "Region 2", "yb-image-1");
    AvailabilityZone az1 =
        AvailabilityZone.createOrThrow(r1, "PlacementAZ " + 1, "az-" + 1, "subnet-" + 1);
    AvailabilityZone az2 =
        AvailabilityZone.createOrThrow(r1, "PlacementAZ " + 2, "az-" + 2, "subnet-" + 2);
    AvailabilityZone az3 =
        AvailabilityZone.createOrThrow(r2, "PlacementAZ " + 3, "az-" + 3, "subnet-" + 3);

    Map<String, String> config = new HashMap<>();
    Map<UUID, Map<String, String>> expectedConfigs = new HashMap<>();
    config.put("KUBECONFIG", "az1");
    az1.updateConfig(config);
    az1.save();
    Map<String, String> envVars = CloudInfoInterface.fetchEnvVars(az1);
    expectedConfigs.put(az1.getUuid(), envVars);
    config.put("KUBECONFIG", "az2");
    az2.updateConfig(config);
    az2.save();
    envVars = CloudInfoInterface.fetchEnvVars(az2);
    expectedConfigs.put(az2.getUuid(), envVars);
    envVars = CloudInfoInterface.fetchEnvVars(k8sProvider);
    expectedConfigs.put(az3.getUuid(), envVars);

    PlacementInfo pi = new PlacementInfo();
    PlacementInfoUtil.addPlacementZone(az1.getUuid(), pi);
    PlacementInfoUtil.addPlacementZone(az2.getUuid(), pi);
    PlacementInfoUtil.addPlacementZone(az3.getUuid(), pi);

    assertEquals(expectedConfigs, KubernetesUtil.getConfigPerAZ(pi));
  }

  @Test
  public void testK8sConfigPerAZLegacyProviders() {
    // Legacy k8s providers are providers created before YBA version 2.18
    String customerCode = String.valueOf(customerIdx.nextInt(99999));
    Customer k8sCustomer =
        ModelFactory.testCustomer(customerCode, String.format("Test Customer %s", customerCode));
    Provider k8sProvider = ModelFactory.newProvider(k8sCustomer, CloudType.kubernetes);
    k8sProvider.getDetails().setCloudInfo(new ProviderDetails.CloudInfo());
    k8sProvider.getDetails().getCloudInfo().setKubernetes(new KubernetesInfo());
    k8sProvider.getDetails().getCloudInfo().getKubernetes().setLegacyK8sProvider(true);
    k8sProvider.getDetails().getCloudInfo().getKubernetes().setKubeConfig("k8s-1");
    k8sProvider.save();

    Region r1 = Region.create(k8sProvider, "region-1", "Region 1", "yb-image-1");
    Region r2 = Region.create(k8sProvider, "region-2", "Region 2", "yb-image-1");
    AvailabilityZone az1 =
        AvailabilityZone.createOrThrow(r1, "PlacementAZ " + 1, "az-" + 1, "subnet-" + 1);
    AvailabilityZone az2 =
        AvailabilityZone.createOrThrow(r1, "PlacementAZ " + 2, "az-" + 2, "subnet-" + 2);
    AvailabilityZone az3 =
        AvailabilityZone.createOrThrow(r2, "PlacementAZ " + 3, "az-" + 3, "subnet-" + 3);

    az1.getDetails().setCloudInfo(new AvailabilityZoneDetails.AZCloudInfo());
    az1.getDetails().getCloudInfo().setKubernetes(new KubernetesRegionInfo());
    az1.getDetails().getCloudInfo().getKubernetes().setKubeNamespace("ns-1");

    az2.getDetails().setCloudInfo(new AvailabilityZoneDetails.AZCloudInfo());
    az2.getDetails().getCloudInfo().setKubernetes(new KubernetesRegionInfo());
    az2.getDetails().getCloudInfo().getKubernetes().setKubeNamespace("ns-2");

    az3.getDetails().setCloudInfo(new AvailabilityZoneDetails.AZCloudInfo());
    az3.getDetails().getCloudInfo().setKubernetes(new KubernetesRegionInfo());
    az3.getDetails().getCloudInfo().getKubernetes().setKubeNamespace("ns-3");

    PlacementInfo pi = new PlacementInfo();
    PlacementInfoUtil.addPlacementZone(az1.getUuid(), pi);
    PlacementInfoUtil.addPlacementZone(az2.getUuid(), pi);
    PlacementInfoUtil.addPlacementZone(az3.getUuid(), pi);

    Map<String, String> envVars = CloudInfoInterface.fetchEnvVars(k8sProvider);
    Map<UUID, Map<String, String>> expectedConfigs = new HashMap<>();
    expectedConfigs.put(az1.getUuid(), envVars);
    expectedConfigs.put(az2.getUuid(), envVars);
    expectedConfigs.put(az3.getUuid(), envVars);

    assertEquals(expectedConfigs, KubernetesUtil.getConfigPerAZ(pi));
  }

  @Test
  public void testIsMultiAz() {
    String customerCode = String.valueOf(customerIdx.nextInt(99999));
    Customer k8sCustomer =
        ModelFactory.testCustomer(customerCode, String.format("Test Customer %s", customerCode));
    Provider k8sProvider = ModelFactory.newProvider(k8sCustomer, CloudType.kubernetes);
    Region r1 = Region.create(k8sProvider, "region-1", "Region 1", "yb-image-1");
    Region r2 = Region.create(k8sProvider, "region-2", "Region 2", "yb-image-1");
    AvailabilityZone.createOrThrow(r1, "PlacementAZ " + 1, "az-" + 1, "subnet-" + 1);
    AvailabilityZone.createOrThrow(r1, "PlacementAZ " + 2, "az-" + 2, "subnet-" + 2);
    AvailabilityZone.createOrThrow(r2, "PlacementAZ " + 3, "az-" + 3, "subnet-" + 3);
    Provider k8sProviderNotMultiAZ =
        ModelFactory.newProvider(k8sCustomer, CloudType.kubernetes, "kubernetes-notAz");
    Region r4 = Region.create(k8sProviderNotMultiAZ, "region-1", "Region 1", "yb-image-1");
    AvailabilityZone.createOrThrow(r4, "PlacementAZ " + 1, "az-" + 1, "subnet-" + 1);
    assertTrue(PlacementInfoUtil.isMultiAZ(k8sProvider));
    assertFalse(PlacementInfoUtil.isMultiAZ(k8sProviderNotMultiAZ));
  }

  @Test
  // @formatter:off
  @Parameters({
    "1, 1, 1, 1",
    "1, 3, 2, 2",
    "3, 3, 2, 2",
    "3, 3, 3, 3",
    "3, 3, 1, 2",
    "3, 3, 1, 3",
    "3, 5, 2, 3",
    "3, 7, 3, 1",
    "3, 7, 3, 2",
    "5, 5, 3, 3",
    "5, 12, 3, 2",
    "5, 12, 3, 3"
  })
  // @formatter:on
  public void testSelectMasters(int rf, int numNodes, int numRegions, int numZonesPerRegion) {
    List<NodeDetails> nodes = new ArrayList<>();

    int region = 0;
    int zone = 0;
    int usedZones = 0;
    for (int i = 0; i < numNodes; i++) {
      String regionName = "region-" + region;
      String zoneName = regionName + "-" + zone;
      NodeDetails node =
          ApiUtils.getDummyNodeDetails(
              i,
              NodeDetails.NodeState.ToBeAdded,
              false,
              true,
              "onprem",
              regionName,
              zoneName,
              null);
      nodes.add(node);

      // Adding by one zone to each region. Second zone is added only when all regions
      // have one zone.
      region++;
      if (region >= numRegions) {
        zone++;
        region = 0;
      }

      usedZones++;
      if (zone == numZonesPerRegion || usedZones == rf) {
        region = 0;
        zone = 0;
        usedZones = 0;
      }
    }

    selectMasters(null, nodes, rf);
    int numMasters = 0;
    Set<String> regions = new HashSet<>();
    Set<String> zones = new HashSet<>();
    for (NodeDetails node : nodes) {
      if (node.isMaster) {
        numMasters++;
        regions.add(node.cloudInfo.region);
        zones.add(node.cloudInfo.az);
      }
    }
    assertEquals(numMasters, rf);
    if (rf > numRegions) {
      assertEquals(regions.size(), numRegions);
    } else {
      assertEquals(regions.size(), rf);
    }
    int totalZones = numRegions * numZonesPerRegion;
    if (totalZones > rf) {
      assertEquals(zones.size(), rf);
    } else {
      assertEquals(zones.size(), totalZones);
    }
  }

  @Test
  public void testActiveTserverSelection() {
    UUID azUUID = UUID.randomUUID();
    List<NodeDetails> nodes = new ArrayList<>();
    for (int i = 1; i <= 5; i++) {
      nodes.add(
          ApiUtils.getDummyNodeDetails(
              i, NodeDetails.NodeState.Live, i < 3, true, "aws", null, null, null, azUUID));
    }
    NodeDetails nodeReturned =
        PlacementInfoUtil.findNodeInAz(NodeDetails::isActive, nodes, azUUID, false);
    assertEquals(nodeReturned.nodeIdx, 5);
    nodeReturned.state = NodeDetails.NodeState.ToBeRemoved;
    nodeReturned = PlacementInfoUtil.findNodeInAz(NodeDetails::isActive, nodes, azUUID, false);
    assertEquals(nodeReturned.nodeIdx, 4);
    nodeReturned.state = NodeDetails.NodeState.ToBeRemoved;
    nodeReturned = PlacementInfoUtil.findNodeInAz(NodeDetails::isActive, nodes, azUUID, false);
    assertEquals(nodeReturned.nodeIdx, 3);
    nodeReturned.state = NodeDetails.NodeState.ToBeRemoved;
    nodeReturned = PlacementInfoUtil.findNodeInAz(NodeDetails::isActive, nodes, azUUID, false);
    assertEquals(nodeReturned.nodeIdx, 2);
    nodeReturned.state = NodeDetails.NodeState.ToBeRemoved;
    nodeReturned = PlacementInfoUtil.findNodeInAz(NodeDetails::isActive, nodes, azUUID, false);
    assertEquals(nodeReturned.nodeIdx, 1);
  }

  @Test
  public void testK8sGetConfigPerNamespace() {
    String customerCode = String.valueOf(customerIdx.nextInt(99999));
    Customer k8sCustomer =
        ModelFactory.testCustomer(customerCode, String.format("Test Customer %s", customerCode));
    Provider k8sProvider = ModelFactory.newProvider(k8sCustomer, CloudType.kubernetes);
    Region r1 = Region.create(k8sProvider, "region-1", "Region 1", "yb-image-1");
    Region r2 = Region.create(k8sProvider, "region-2", "Region 2", "yb-image-1");
    AvailabilityZone az1 =
        AvailabilityZone.createOrThrow(r1, "PlacementAZ " + 1, "az-" + 1, "subnet-" + 1);
    AvailabilityZone az2 =
        AvailabilityZone.createOrThrow(r1, "PlacementAZ " + 2, "az-" + 2, "subnet-" + 2);
    AvailabilityZone az3 =
        AvailabilityZone.createOrThrow(r2, "PlacementAZ " + 3, "az-" + 3, "subnet-" + 3);
    String nodePrefix = "demo-universe";

    Map<String, String> config = new HashMap<>();
    Map<String, String> expectedConfigs = new HashMap<>();
    config.put("KUBECONFIG", "az1");
    config.put("KUBENAMESPACE", "ns-1");
    az1.updateConfig(config);
    az1.save();
    expectedConfigs.put("ns-1", "az1");

    config.put("KUBECONFIG", "az2");
    config.put("KUBENAMESPACE", "ns-2");
    az2.updateConfig(config);
    az2.save();
    expectedConfigs.put("ns-2", "az2");

    config.remove("KUBENAMESPACE");
    config.put("KUBECONFIG", "az3");
    az3.updateConfig(config);
    az3.save();
    expectedConfigs.put(String.format("%s-%s", nodePrefix, az3.getCode()), "az3");

    PlacementInfo pi = new PlacementInfo();
    PlacementInfoUtil.addPlacementZone(az1.getUuid(), pi);
    PlacementInfoUtil.addPlacementZone(az2.getUuid(), pi);
    PlacementInfoUtil.addPlacementZone(az3.getUuid(), pi);

    assertEquals(
        expectedConfigs, KubernetesUtil.getConfigPerNamespace(pi, nodePrefix, k8sProvider, false));
  }

  @Test
  @Parameters({
    "demo-u1-az-1, true, demo-u1, false, false",
    "demo-u1, false, demo-u1, false, false",
    "demo-u1, true, demo-u1, true, false",
    "demo-u1, false, demo-u1, true, false",
    "demo-u1-rr, false, demo-u1, false, true",
    "demo-u1-rr-az-1, true, demo-u1, false, true",
    "demo-u1, true, demo-u1, true, true",
    "demo-u1-bfb45e86, true, Demo-U1, true, false",
    "demo-u1-bfb45e86-az-1, true, Demo-U1, false, false",
    "demo-1234567890-123456789-the-quick-fox-jumps-ove-eec26df6-az-1, "
        + "true, demo-1234567890-123456789-the-quick-fox-jumps-over-the-lazy-dog, false, false",
    "demo-1234567890-123456789-the-quick-fox-jumps-over-the-lazy-dog, "
        + "true, demo-1234567890-123456789-the-quick-fox-jumps-over-the-lazy-dog, true, false"
  })
  public void testGetKubernetesNamespace(
      String namespace,
      boolean isMultiAZ,
      String nodePrefix,
      boolean newNamingStyle,
      boolean isReadCluster) {
    Map<String, String> config = new HashMap<>();
    String az = "az-1";
    String ns = "ns-1";

    assertEquals(
        namespace,
        KubernetesUtil.getKubernetesNamespace(
            isMultiAZ, nodePrefix, az, config, newNamingStyle, isReadCluster));

    config.put("KUBENAMESPACE", ns);
    assertEquals(
        ns,
        KubernetesUtil.getKubernetesNamespace(
            isMultiAZ, nodePrefix, az, config, newNamingStyle, isReadCluster));
  }

  @Test
  @Parameters({
    ", false, demo, az-1, false, false",
    ", false, demo, az-1, false, true",
    "ybdemo-jjk0-, false, demo, az-1, true, false",
    "ybdemo-rr-skje-, false, demo, az-1, true, true",
    "ybdemo-az-1-jdfi-, true, demo, az-1, true, false",
    "ybdemo-node-p-az-1-1zcx-, "
        + "true, demo-node-prefix-which-is-longer-1234567, az-1, true, false",
    "ybdemo-node-p-az-1rr-cvqf-, "
        + "true, demo-node-prefix-which-is-longer-1234567, az-1, true, true",
    "ybdemo-baddns-az-1rr-enly-, true, demo-badDNS-check--abc----------------------z,"
        + " az-1, true, true",
  })
  public void testGetHelmFullNameWithSuffix(
      String helmName,
      boolean isMultiAZ,
      String nodePrefix,
      String azName,
      boolean newNamingStyle,
      boolean isReadOnlyCluster) {
    assertEquals(
        helmName,
        KubernetesUtil.getHelmFullNameWithSuffix(
            isMultiAZ,
            nodePrefix,
            /* universename */ nodePrefix,
            azName,
            newNamingStyle,
            isReadOnlyCluster));
  }

  @Test
  @Parameters({
    "demo, false, demo, demo, null, false, false",
    "demo-az-1, true, demo, demouniverse, az-1, false, false",
    "demo-rr, false, demo, demo, az-1, true, false",
    "demo-rr-5ab8da4a, false, deMo, demouniverse, az-1, true, false",
    "demo-rr-az-1, true, demo, demo, az-1, true, false",
    "ybdemomorethan11chars-lwg0, false, yb-admin-demo, demomorethan11chars, null, false, true",
    "ybdemomoretha-az-1-tvks, true, yb-admin-demo, demomorethan11chars, az-1, false, true",
    "ybdemomoretha-az-1rr-yovk, true, yb-admin-demo, demomorethan11chars, az-1, true, true",
    "ybdemo-az-1-ybgi, true, yb-15-demo, demo, az-1, false, true",
    "ybdemo-az-1rr-njvc, true, yb-15-demo, demo, az-1, true, true",
    "ybdemo-rr-awuk, false, yb-user-deMo, deMo, az-1, true, true",
    "ybdemo-az-1rr-yovk, true, yb-admin-demo, demo, az-1, true, true",
    "ybdemo--------n-long-azname-jvrv, true, "
        + "yb-admin-demo--------longstring-abcdefghijklmnopqrstuvwxyz,"
        + "demo------------longstring-abcdefghijklmnopqrstuvwxyz, again-long-azname, false, true",
    "ybdemo--------long-aznamerr-otni, true, "
        + "yb-admin-demo--------longstring-abcdefghijklmnopqrstuvwxyz,"
        + "demo------------longstring-abcdefghijklmnopqrstuvwxyz, again-long-azname, true, true",
  })
  public void testGetHelmReleaseName(
      String releaseName,
      boolean isMultiAZ,
      String nodePrefix,
      String universeName,
      String azName,
      boolean isReadOnlyCluster,
      boolean newNamingStyle) {
    assertEquals(
        releaseName,
        KubernetesUtil.getHelmReleaseName(
            isMultiAZ, nodePrefix, universeName, azName, isReadOnlyCluster, newNamingStyle));
  }

  @Test
  @Parameters({
    "yb-master-0.yb-masters.%s-%s.svc.cluster.local:1234" + ", demo-universe, demo-universe, false",
    "ybdemo-univer-%s-%s-yb-master-0.ybdemo-univer-%1$s-%2$s-yb-masters.demo-universe."
        + "svc.cluster.local:1234,"
        + " demo-universe, test-uni verse, true",
  })
  public void testK8sComputeMasterAddressesMultiAZ(
      String masterAddressFormat, String nodePrefix, String universeName, boolean newNamingStyle) {
    String customerCode = String.valueOf(customerIdx.nextInt(99999));
    Customer k8sCustomer =
        ModelFactory.testCustomer(customerCode, String.format("Test Customer %s", customerCode));
    Provider k8sProvider = ModelFactory.newProvider(k8sCustomer, CloudType.kubernetes);
    Region r1 = Region.create(k8sProvider, "region-1", "Region 1", "yb-image-1");
    Region r2 = Region.create(k8sProvider, "region-2", "Region 2", "yb-image-1");
    AvailabilityZone az1 = AvailabilityZone.createOrThrow(r1, "az-" + 1, "az-" + 1, "subnet-" + 1);
    AvailabilityZone az2 = AvailabilityZone.createOrThrow(r1, "az-" + 2, "az-" + 2, "subnet-" + 2);
    AvailabilityZone az3 = AvailabilityZone.createOrThrow(r2, "az-" + 3, "az-" + 3, "subnet-" + 3);
    PlacementInfo pi = new PlacementInfo();
    PlacementInfoUtil.addPlacementZone(az1.getUuid(), pi);
    PlacementInfoUtil.addPlacementZone(az2.getUuid(), pi);
    PlacementInfoUtil.addPlacementZone(az3.getUuid(), pi);
    Map<UUID, Integer> azToNumMasters =
        ImmutableMap.of(az1.getUuid(), 1, az2.getUuid(), 1, az3.getUuid(), 1);
    String expectedMasterAddresses = "";
    if (newNamingStyle) {
      expectedMasterAddresses =
          String.format(
                  masterAddressFormat,
                  az1.getCode(),
                  Util.base36hash(String.format("%s-%s", nodePrefix, az1.getCode())))
              + ","
              + String.format(
                  masterAddressFormat,
                  az2.getCode(),
                  Util.base36hash(String.format("%s-%s", nodePrefix, az2.getCode())))
              + ","
              + String.format(
                  masterAddressFormat,
                  az3.getCode(),
                  Util.base36hash(String.format("%s-%s", nodePrefix, az3.getCode())));
    } else {
      expectedMasterAddresses =
          String.format(masterAddressFormat, nodePrefix, az1.getCode())
              + ","
              + String.format(masterAddressFormat, nodePrefix, az2.getCode())
              + ","
              + String.format(masterAddressFormat, nodePrefix, az3.getCode());
    }
    String masterAddresses =
        KubernetesUtil.computeMasterAddresses(
            pi,
            azToNumMasters,
            nodePrefix, /*universeName*/
            nodePrefix,
            k8sProvider,
            1234,
            newNamingStyle);
    assertEquals(expectedMasterAddresses, masterAddresses);
  }

  @Test
  @Parameters({
    "yb-master-0.yb-masters.demo-universe.svc.cluster.local:1234, demo-universe, demo-universe, "
        + "false",
    "ybdemo-universe-vyss-yb-master-0.ybdemo-universe-vyss-yb-masters.demo-universe.svc."
        + "cluster.local:1234, demo-universe, demo-universe, true",
    "ybdemo-universe-vyss-yb-master-0.ybdemo-universe-vyss-yb-masters.demo-universe.svc."
        + "cluster.local:1234, demo-universe, de mo-universe, true", // space in the universe name.
  })
  public void testK8sComputeMasterAddressesSingleAZ(
      String expectedMasterAddress,
      String nodePrefix,
      String universeName,
      boolean newNamingStyle) {
    String customerCode = String.valueOf(customerIdx.nextInt(99999));
    Customer k8sCustomer =
        ModelFactory.testCustomer(customerCode, String.format("Test Customer %s", customerCode));
    Provider k8sProvider = ModelFactory.newProvider(k8sCustomer, CloudType.kubernetes);
    Region r1 = Region.create(k8sProvider, "region-1", "Region 1", "yb-image-1");
    AvailabilityZone az1 = AvailabilityZone.createOrThrow(r1, "az-" + 1, "az-" + 1, "subnet-" + 1);
    PlacementInfo pi = new PlacementInfo();
    PlacementInfoUtil.addPlacementZone(az1.getUuid(), pi);
    Map<UUID, Integer> azToNumMasters = ImmutableMap.of(az1.getUuid(), 1);

    String masterAddresses =
        KubernetesUtil.computeMasterAddresses(
            pi,
            azToNumMasters,
            nodePrefix,
            universeName, // Universe name
            k8sProvider,
            1234,
            newNamingStyle);
    assertEquals(expectedMasterAddress, masterAddresses);
  }

  @Test
  public void testGetKubernetesConfigPerPod() {
    testData.clear();
    testData.add(new TestData(Common.CloudType.kubernetes));
    PlacementInfo pi = new PlacementInfo();
    List<AvailabilityZone> azs =
        ImmutableList.of(testData.get(0).az1, testData.get(0).az2, testData.get(0).az3);
    Set<NodeDetails> nodeDetailsSet = new HashSet<>();
    int idx = 1;
    for (AvailabilityZone az : azs) {
      az.updateConfig(ImmutableMap.of("KUBECONFIG", "az-" + idx));
      az.save();
      PlacementInfoUtil.addPlacementZone(az.getUuid(), pi);

      NodeDetails node = ApiUtils.getDummyNodeDetails(idx);
      node.azUuid = az.getUuid();
      node.cloudInfo.kubernetesNamespace = "ns" + idx;
      node.cloudInfo.kubernetesPodName = "pod" + idx;
      nodeDetailsSet.add(node);
      idx++;
    }
    Map<String, Map<String, String>> expectedConfigPerPod =
        ImmutableMap.of(
            "10.0.0.1",
            ImmutableMap.of("podName", "pod1", "namespace", "ns1", "KUBECONFIG", "az-1"),
            "10.0.0.2",
            ImmutableMap.of("podName", "pod2", "namespace", "ns2", "KUBECONFIG", "az-2"),
            "10.0.0.3",
            ImmutableMap.of("podName", "pod3", "namespace", "ns3", "KUBECONFIG", "az-3"));

    assertEquals(
        expectedConfigPerPod, KubernetesUtil.getKubernetesConfigPerPod(pi, nodeDetailsSet));
  }

  @Test
  // @formatter:off
  @Parameters({
    // The parameter format is:
    //   region - zone - nodes in zone - existing masters in zone - expected count of masters

    // rf >= count of zones
    // --------------------
    // rf=3, 3 zones, 1-1-1 -> masters 1-1-1
    "Case 1, 3, r1-az1-1-0-1;r1-az2-1-0-1;r1-az3-1-0-1, 0",
    // rf=3, 3 zones, 3-3-3 -> masters 1-1-1
    "Case 2, 3, r1-az1-3-0-1;r1-az2-3-0-1;r1-az3-3-0-1, 0",
    // rf=5, 3 zones, 1-3-1 -> masters 1-3-1
    "Case 3, 5, r1-az1-1-0-1;r1-az2-3-0-3;r1-az3-1-0-1, 0",
    // rf=5, 3 zones, 14-14-7 -> masters 2-2-1
    "Case 4, 5, r1-az1-14-0-2;r1-az2-14-0-2;r1-az3-7-0-1, 0",
    // rf=5, 3 zones, 14-7-14 -> masters 2-1-2
    "Case 5, 5, r1-az1-14-0-2;r1-az2-7-0-1;r1-az3-14-0-2, 0",
    // rf=5, 3 zones, 7-14-14 -> masters 1-2-2
    "Case 6, 5, r1-az1-7-0-1;r1-az2-14-0-2;r1-az3-14-0-2, 0",
    // rf=7, 3 zones, 14-7-7 -> masters 3-2-2
    "Case 7, 7, r1-az1-14-0-3;r1-az2-7-1-2;r1-az3-7-1-2, 0",
    // rf=7, 3 zones, 7-14-7 -> masters 2-3-2
    "Case 8, 7, r1-az1-7-1-2;r1-az2-14-0-3;r1-az3-7-1-2, 0",
    // rf=7, 3 zones, 7-7-14 -> masters 3-2-2
    "Case 9, 7, r1-az1-7-1-2;r1-az2-7-1-2;r1-az3-14-0-3, 0",

    // rf < count of zones
    // -------------------
    // rf=3, 4 zones in 2 regions, r1:3-2-3, r2:3 -> 1-0-1, 1
    "Case 10, 3, r1-az1-3-0-1;r1-az2-2-0-0;r1-az3-3-0-1;r2-az4-3-0-1, 0",
    // rf=5, 4 zones in 2 regions, r1:4-2-3, r2:3 -> 2-1-1, 1
    "Case 11, 5, r1-az1-4-0-2;r1-az2-2-0-1;r1-az3-3-0-1;r2-az4-3-0-1, 0",
    // rf=5, 6 zones in 2 regions, r1:5-4-3, r2:2-2-1 -> 1-1-1, 1-1-0
    "Case 12, 5, r1-az1-5-0-1;r1-az2-4-0-1;r1-az3-3-0-1;r2-az4-2-0-1;r2-az5-2-0-1;r2-az6-1-0-0, 0",
    // rf=5, 6 zones in 3 regions, r1:5-4, r2:3-2, r3:1-1 -> 1-1, 1-1, 1-0
    "Case 13, 5, r1-az1-5-0-1;r1-az2-4-0-1;r2-az3-3-0-1;r2-az4-2-0-1;r3-az5-1-0-1;r3-az6-1-0-0, 0",

    // Checking that zones with already existing master are preferred in case of the same nodes
    // count.
    // rf=3, 6 zones in 2 regions, r1:3-1-1, r2:3-1-1 -> 1-0-0, 1-0-1
    "Case 14, 3, r1-az1-3-0-1;r1-az2-1-0-0;r1-az3-1-0-0;r2-az4-3-0-1;r2-az5-1-0-0;r2-az6-1-1-1, 0",
    "Case 15, 5, r1-az1-4-1-2;r1-az2-3-3-1;r1-az3-4-1-2, 2",

    // Checking proportional masters seeding.
    "Case 16, 6, r1-az1-15-1-3;r1-az2-10-2-2;r1-az3-5-3-1, 2",
    "Case 17, 6, r1-az1-15-1-1;r1-az2-30-2-2;r1-az3-45-3-3, 0",

    // Checking default region logic. Region with name ended as 'd' is treated in this test
    // as default region. As example, 'r1d' - is a default region, 'r1' - isn't.
    // Use the same region name for all AZs in this region. If you have r1d-az1,
    // you need to use r1d-az2 and r1d-az3 as well.
    // Case when RF < nodes count in the default region, only one zone in this region.
    "Case 18, 3, r1d-az1-3-0-3;r2-az1-5-0-0, 0",
    // Case when RF < nodes count in the default region, three zones in this region.
    "Case 19, 5, r1d-az1-3-0-2;r1d-az2-3-0-2;r1d-az3-3-0-1;r2-az1-5-0-0, 0",
    // The same as previous + check that larger zones get more masters.
    "Case 20, 5, r1d-az1-2-0-1;r1d-az2-2-0-1;r1d-az3-4-0-3;r2-az1-5-0-0, 0",

    // Some additional tests for raised problems.
    "Case 21, 1, r1-az1-1-1-0;r1-az2-3-0-1, 1",
    "Case 22, 5, r1-az1-3-0-3;r2-az2-3-0-2, 0",

    // rf=9, 6 zones, 5 regions, 13 nodes (3 in az1, 2 in each other zone).
    // After one master per zone, 3 remain and 7 nodes are free (share 3/7).
    // az1 rounds to 1; the other zones round to 0. Both masters lost to
    // rounding still have to be placed: 3-2-1-1-1-1.
    "Case 23, 9, r1-az1-3-0-3;r2-az2-2-0-2;r2-az3-2-0-1;r3-az4-2-0-1;r4-az5-2-0-1;r5-az6-2-0-1, 0",
  })
  // @formatter:on
  public void testSelectMasters_Extended(String name, int rf, String zones, int removedCount) {
    String defaultRegion = getDefaultRegionCode(zones);
    List<NodeDetails> nodes = configureNodesByDescriptor(aws, zones, null);

    Map<String, Integer> expected = parseExpected(zones);
    UserIntent userIntent = new UserIntent();
    userIntent.replicationFactor = rf;
    SelectMastersResult selection = selectMasters(null, nodes, defaultRegion, true, userIntent);
    verifyMasters(selection, nodes, rf, removedCount, expected);
  }

  private Map<String, Integer> parseExpected(String zones) {
    String[] zoneDescr = zones.split(";");
    Map<String, Integer> expected = new HashMap<>();
    for (String descriptor : zoneDescr) {
      String[] parts = descriptor.split("-");
      String region = parts[0];
      String zone = parts[1];
      expected.put(region + "-" + zone, Integer.parseInt(parts[parts.length - 1]));
    }
    return expected;
  }

  @Test
  // @formatter:off
  @Parameters({
    // The parameter format is:
    //   region - zone - nodes in zone - existing masters in zone - expected count of masters

    // rf >= count of zones
    // --------------------
    // rf=3, 3 zones, 1-1-1 -> masters 1-1-1
    "Case 1, 3, r1-az1-1-0-1;r1-az2-1-0-1;r1-az3-1-0-1, 0",
    // rf=3, 3 zones, 3-3-3 -> masters 1-1-1
    "Case 2, 3, r1-az1-3-0-1;r1-az2-3-0-1;r1-az3-3-0-1, 0",
    // rf=5, 3 zones, 1-3-1 -> masters 1-3-1
    "Case 3, 5, r1-az1-1-0-1;r1-az2-3-0-3;r1-az3-1-0-1, 0",
    // rf=5, 3 zones, 14-14-7 -> masters 2-2-1
    "Case 4, 5, r1-az1-14-0-2;r1-az2-14-0-2;r1-az3-7-0-1, 0",
    // rf=5, 3 zones, 14-7-14 -> masters 2-1-2
    "Case 5, 5, r1-az1-14-0-2;r1-az2-7-0-1;r1-az3-14-0-2, 0",
    // rf=5, 3 zones, 7-14-14 -> masters 1-2-2
    "Case 6, 5, r1-az1-7-0-1;r1-az2-14-0-2;r1-az3-14-0-2, 0",
    // rf=7, 3 zones, 14-7-7 -> masters 3-2-2
    "Case 7, 7, r1-az1-14-0-3;r1-az2-7-1-2;r1-az3-7-1-2, 0",
    // rf=7, 3 zones, 7-14-7 -> masters 2-3-2
    "Case 8, 7, r1-az1-7-1-2;r1-az2-14-0-3;r1-az3-7-1-2, 0",
    // rf=7, 3 zones, 7-7-14 -> masters 3-2-2
    "Case 9, 7, r1-az1-7-1-2;r1-az2-7-1-2;r1-az3-14-0-3, 0",

    // rf < count of zones
    // -------------------
    // rf=3, 4 zones in 2 regions, r1:3-2-3, r2:3 -> 1-0-1, 1
    "Case 10, 3, r1-az1-3-0-1;r1-az2-2-0-0;r1-az3-3-0-1;r2-az4-3-0-1, 0",
    // rf=5, 4 zones in 2 regions, r1:4-2-3, r2:3 -> 2-1-1, 1
    "Case 11, 5, r1-az1-4-0-2;r1-az2-2-0-1;r1-az3-3-0-1;r2-az4-3-0-1, 0",
    // rf=5, 6 zones in 2 regions, r1:5-4-3, r2:2-2-1 -> 1-1-1, 1-1-0
    "Case 12, 5, r1-az1-5-0-1;r1-az2-4-0-1;r1-az3-3-0-1;r2-az4-2-0-1;r2-az5-2-0-1;r2-az6-1-0-0, 0",
    // rf=5, 6 zones in 3 regions, r1:5-4, r2:3-2, r3:1-1 -> 1-1, 1-1, 1-0
    "Case 13, 5, r1-az1-5-0-1;r1-az2-4-0-1;r2-az3-3-0-1;r2-az4-2-0-1;r3-az5-1-0-1;r3-az6-1-0-0, 0",

    // Checking that zones with already existing master are preferred in case of the same nodes
    // count.
    // rf=3, 6 zones in 2 regions, r1:3-1-1, r2:3-1-1 -> 1-0-0, 1-0-1
    "Case 14, 3, r1-az1-3-0-1;r1-az2-1-0-0;r1-az3-1-0-0;r2-az4-3-0-1;r2-az5-1-0-0;r2-az6-1-1-1, 0",
    "Case 15, 5, r1-az1-4-1-2;r1-az2-3-3-1;r1-az3-4-1-2, 2",

    // Checking proportional masters seeding.
    "Case 16, 6, r1-az1-15-1-3;r1-az2-10-2-2;r1-az3-5-3-1, 2",
    "Case 17, 6, r1-az1-15-1-1;r1-az2-30-2-2;r1-az3-45-3-3, 0",

    // Checking default region logic. Region with name ended as 'd' is treated in this test
    // as default region. As example, 'r1d' - is a default region, 'r1' - isn't.
    // Use the same region name for all AZs in this region. If you have r1d-az1,
    // you need to use r1d-az2 and r1d-az3 as well.
    // Case when RF < nodes count in the default region, only one zone in this region.
    "Case 18, 3, r1d-az1-3-0-3;r2-az1-5-0-0, 0",
    // Case when RF < nodes count in the default region, three zones in this region.
    "Case 19, 5, r1d-az1-3-0-2;r1d-az2-3-0-2;r1d-az3-3-0-1;r2-az1-5-0-0, 0",
    // The same as previous + check that larger zones get more masters.
    "Case 20, 5, r1d-az1-2-0-1;r1d-az2-2-0-1;r1d-az3-4-0-3;r2-az1-5-0-0, 0",

    // Some additional tests for raised problems.
    "Case 21, 1, r1-az1-1-1-0;r1-az2-3-0-1, 1",
  })
  // @formatter:on
  public void testSelectMastersForDedicatedAws(
      String name, int rf, String zones, int removedCount) {
    UserIntent userIntent = new UserIntent();
    userIntent.replicationFactor = rf;
    userIntent.dedicatedNodes = true;
    String defaultRegion = getDefaultRegionCode(zones);
    List<NodeDetails> nodes = configureNodesByDescriptor(aws, zones, null);
    makeDedicated(nodes, new Cluster(ClusterType.PRIMARY, userIntent));
    SelectMastersResult selection = selectMasters(null, nodes, defaultRegion, true, userIntent);
    verifyMasters(
        selection, nodes, userIntent.replicationFactor, removedCount, parseExpected(zones));
  }

  @Test
  // @formatter:off
  @Parameters({
    // The parameter format is:
    // region - zone - nodes - existing masters - free master nodes - expected count of masters
    // Case 1a. No changes.
    "Case 1a, 3, r1-az1-1-1-0-1;r1-az2-1-1-0-1;r1-az3-1-1-0-1, 0",
    // Case 2a. Starting masters.
    "Case 2a, 3, r1-az1-1-0-1-1;r1-az2-1-0-1-1;r1-az3-1-0-1-1, 0",
    // Case 3a. GP. Not enough free nodes in az2 -> starting in other zone.
    "Case 3a, 3, r1-az1-1-1-1-2;r1-az2-2-0-0-0;r1-az3-1-0-2-1;r1-az4-1-0-0-0, 0",
    // Case 4a. Moving master to other zone.
    "Case 4a, 3, r1-az1-2-2-0-1;r1-az2-2-0-1-1;r1-az3-1-0-2-1, 1",
    // Case 5a. Master without tserver.
    "Case 5a, 3, r1-az1-2-0-1-1;r1-az2-0-1-0-1;r1-az3-1-0-1-1, 0",
    // Fewer tservers than masters. Spare onprem nodes in the zone cover the gap.
    "Case 6a, 5, r1-az1-1-0-3-3;r1-az2-1-0-1-1;r1-az3-1-0-1-1, 0",
    "Case 7a, 3, r1-az1-1-1-2-3, 0",
    // Zone with no tserver: extra masters are cloned from the existing master.
    "Case 8a, 3, r1-az1-1-0-1-1;r1-az2-0-1-1-2, 0",
  })
  // @formatter:on
  public void testSelectMastersForDedicatedOnprem(
      String name, int rf, String zones, int removedCount) {
    UserIntent userIntent = new UserIntent();
    userIntent.replicationFactor = rf;
    userIntent.dedicatedNodes = true;
    String masterInstanceType = "m4.medium";

    TestUtils.initUserIntent(
            userIntent,
            UUID.randomUUID(),
            onprem,
            ApiUtils.UTIL_INST_TYPE,
            ApiUtils.getDummyDeviceInfo(1, 100),
            "demo-access")
        .setMasterInstanceType(masterInstanceType);

    String defaultRegion = getDefaultRegionCode(zones);
    List<NodeDetails> nodes =
        configureNodesByDescriptor(
            onprem, zones, (descr) -> new Pair<>(masterInstanceType, Integer.parseInt(descr[4])));
    makeDedicated(nodes, new Cluster(ClusterType.PRIMARY, userIntent));
    SelectMastersResult selection = selectMasters(null, nodes, defaultRegion, true, userIntent);
    verifyMasters(
        selection, nodes, userIntent.replicationFactor, removedCount, parseExpected(zones));
  }

  @Test
  // @formatter:off
  @Parameters({
    // The parameter format is:
    // region - zone - nodes - existing masters - free master nodes
    // Failed Case 6a. Not enough nodes.
    "Failed Case 1a, 3, r1-az1-1-0-1;r1-az2-1-0-0;r1-az3-1-1-0, 0",
    // Failed Case 7a. Cannot place masters in every zone.
    "Failed Case 2a, 3, r1-az1-1-1-5;r1-az2-1-0-0;r1-az3-1-1-0, 1",
  })
  // @formatter:on
  public void testSelectMastersForDedicatedOnpremFailed(
      String name, int rf, String zones, int errorIndex) {
    UserIntent userIntent = new UserIntent();
    userIntent.replicationFactor = rf;
    userIntent.dedicatedNodes = true;
    String masterInstanceType = "m4.medium";

    TestUtils.initUserIntent(
            userIntent,
            UUID.randomUUID(),
            onprem,
            ApiUtils.UTIL_INST_TYPE,
            ApiUtils.getDummyDeviceInfo(1, 100),
            "demo-access")
        .setMasterInstanceType(masterInstanceType);

    String defaultRegion = getDefaultRegionCode(zones);
    List<NodeDetails> nodes =
        configureNodesByDescriptor(
            onprem, zones, (descr) -> new Pair<>(masterInstanceType, Integer.parseInt(descr[4])));
    makeDedicated(nodes, new Cluster(ClusterType.PRIMARY, userIntent));
    String errorMessage =
        assertThrows(
                RuntimeException.class,
                () -> {
                  selectMasters(null, nodes, defaultRegion, true, userIntent);
                })
            .getMessage();
    String errors[] =
        new String[] {
          "Could not pick 3 masters, only 2 nodes available",
          "Could not create 3 masters in 3 zones, only 2 zones with masters available"
        };
    String expectedMessage = errors[errorIndex];
    assertTrue(
        errorMessage + " doesn't start with " + expectedMessage,
        errorMessage.startsWith(expectedMessage));
  }

  private void verifyMasters(
      SelectMastersResult selection,
      List<NodeDetails> nodes,
      int rf,
      int removedCount,
      Map<String, Integer> expected) {
    PlacementInfoUtil.verifyMastersSelection(nodes, rf, selection);

    Set<NodeDetails> allNodes = new HashSet<>(nodes);
    // For the case of dedicated nodes, addedMasters are not added to the list automatically.
    selection.addedMasters.forEach(allNodes::add);

    List<NodeDetails> masters =
        allNodes.stream()
            .filter(
                node ->
                    node.state != ToBeRemoved
                        && node.isMaster
                        && node.masterState != NodeDetails.MasterState.ToStop)
            .collect(Collectors.toList());
    assertEquals(rf, masters.size());
    assertEquals(removedCount, selection.removedMasters.size());

    for (NodeDetails node : masters) {
      String key = node.cloudInfo.region + "-" + node.cloudInfo.az;
      Integer value = expected.get(key);
      if (value == null || value == 0) {
        fail("Unexpected master found in " + key);
      }
      expected.put(key, value - 1);
    }

    for (Entry<String, Integer> entry : expected.entrySet()) {
      if (entry.getValue() > 0) {
        fail("Expected master not found in " + entry.getKey());
      }
    }
  }

  private static final String SELECT_MASTERS_ERRORS[] = {
    "Could not pick 5 masters, only 3 nodes available. Nodes",
    "Could not pick 7 masters, only 3 nodes available. Nodes",
    "Could not pick 7 masters, only 2 nodes available. Nodes",
    "Could not pick 7 masters, only 6 nodes available. Nodes"
  };

  @Test
  // @formatter:off
  @Parameters({
    // The parameter format is:
    //   region - zone - nodes in zone - existing masters in zone

    // Default region doesn't have enough nodes.
    "Case 1, 5, r1d-az1-1-0;r1d-az2-1-0;r1d-az3-1-1;r2-az1-5-0;r2-az2-3-0, 0",
    "Case 2, 7, r1d-az1-1-0;r1d-az2-1-0;r1d-az3-1-0;r2-az1-6-0;r2-az2-2-0, 1",
    "Case 3, 7, r1d-az1-1-0;r1d-az2-1-0;r2-az1-6-0;r2-az2-2-0;r3-az1-6-0, 2",

    // No default region, not enough nodes.
    "Case 4, 7, r1-az1-1-0;r1-az2-1-0;r2-az1-1-0;r2-az2-2-0;r3-az1-1-0, 3",
  })
  // @formatter:on
  public void testSelectMasters_ExceptionThrown(
      String name, int rf, String zones, int expectedMessageIndex) {
    String defaultRegion = getDefaultRegionCode(zones);
    List<NodeDetails> nodes = configureNodesByDescriptor(aws, zones, null);
    UserIntent userIntent = new UserIntent();
    userIntent.replicationFactor = rf;
    String errorMessage =
        assertThrows(
                RuntimeException.class,
                () -> selectMasters(null, nodes, defaultRegion, true, userIntent))
            .getMessage();
    String expectedMessage = SELECT_MASTERS_ERRORS[expectedMessageIndex];
    assertTrue(
        errorMessage + " doesn't start with " + expectedMessage,
        errorMessage.startsWith(expectedMessage));
  }

  private String getDefaultRegionCode(String zonesDescriptor) {
    return Arrays.stream(zonesDescriptor.split(";"))
        .map(z -> z.split("-")[0])
        .filter(regCode -> regCode.endsWith("d"))
        .findFirst()
        .orElse(null);
  }

  private void makeDedicated(List<NodeDetails> nodes, Cluster cluster) {
    AtomicInteger cnt = new AtomicInteger(nodes.size());
    new ArrayList<>(nodes)
        .forEach(
            node -> {
              if (node.isMaster && node.isTserver) {
                node.isMaster = false;
                NodeDetails newMaster =
                    PlacementInfoUtil.createDedicatedMasterNode(node, cluster.userIntent);
                newMaster.nodeName = "host-n" + cnt.getAndIncrement();
                newMaster.cloudInfo.private_ip = "10.0.0." + cnt.get();
                newMaster.cloudInfo.instance_type =
                    cluster.userIntent.getInstanceType(
                        UniverseTaskBase.ServerType.MASTER, node.getAzUuid());
                newMaster.state = Live;
                newMaster.masterState = null;
                nodes.add(newMaster);
              }
              node.cloudInfo.instance_type =
                  cluster.userIntent.getInstanceType(
                      UniverseTaskBase.ServerType.TSERVER, node.getAzUuid());
              node.state = Live;
            });
    PlacementInfoUtil.dedicateNodes(nodes);
  }

  private List<NodeDetails> configureNodesByDescriptor(
      CloudType cloudType,
      String zondesDescriptor,
      @Nullable Function<String[], Pair<String, Integer>> dbInstancesProvider) {
    boolean createZones = dbInstancesProvider != null;
    String customerCode = String.valueOf(customerIdx.nextInt(99999));
    Customer customer =
        ModelFactory.testCustomer(customerCode, String.format("Test Customer %s", customerCode));
    Provider provider = ModelFactory.newProvider(customer, cloudType);

    String[] zoneDescr = zondesDescriptor.split(";");
    List<NodeDetails> nodes = new ArrayList<>();
    int index = 0;
    Map<String, Region> regionsMap = new HashMap<>();
    Map<String, AvailabilityZone> zoneMap = new HashMap<>();

    for (String descriptor : zoneDescr) {
      String[] parts = descriptor.split("-");
      String region = parts[0];
      Region currentRegion = null;
      // Default region should exist.
      if (createZones || (region.endsWith("d") && !regionsMap.containsKey(region))) {
        currentRegion =
            regionsMap.computeIfAbsent(
                region, (r) -> Region.create(provider, region, region, "yb-image-1"));
      }
      String zone = parts[1];
      AvailabilityZone currentZone = null;
      if (createZones) {
        Region currentRegionVal = currentRegion;
        currentZone =
            zoneMap.computeIfAbsent(
                zone, z -> AvailabilityZone.createOrThrow(currentRegionVal, zone, zone, null));
      }
      int tserverCount = Integer.parseInt(parts[2]);
      int mastersCount = Integer.parseInt(parts[3]);
      for (int i = 0; i < Math.max(tserverCount, mastersCount); i++) {
        NodeDetails nodeDetails =
            ApiUtils.getDummyNodeDetails(
                index++,
                NodeDetails.NodeState.ToBeAdded,
                mastersCount-- > 0,
                true,
                cloudType.toString(),
                region,
                zone,
                null);
        if (i + 1 > tserverCount) {
          nodeDetails.isTserver = false;
        }
        if (currentZone != null) {
          nodeDetails.azUuid = currentZone.getUuid();
        }
        nodes.add(nodeDetails);
      }
      if (dbInstancesProvider != null) {
        Pair<String, Integer> instanceTypeAndCount = dbInstancesProvider.apply(parts);
        if (instanceTypeAndCount.getSecond() > 0) {
          addNodes(currentZone, instanceTypeAndCount.getSecond(), instanceTypeAndCount.getFirst());
        }
      }
    }

    return nodes;
  }

  @Test
  // @formatter:off
  @Parameters({
    "1, 1, 1, 1",
    "1, 3, 2, 2",
    "3, 3, 2, 2",
    "3, 3, 3, 3",
    "3, 3, 1, 2",
    "3, 3, 1, 3",
    "3, 5, 2, 3",
    "3, 7, 3, 1",
    "3, 7, 3, 2",
    "5, 5, 3, 3",
    "5, 12, 3, 2",
    "5, 12, 3, 3"
  })
  // @formatter:on
  public void testVerifyMastersSelection_WrongMastersCount_ExceptionIsThrown(
      int rf, int numNodes, int numRegions, int numZonesPerRegion) {
    List<NodeDetails> nodes = new ArrayList<>();

    int region = 0;
    int zone = 0;
    int usedZones = 0;
    for (int i = 0; i < numNodes; i++) {
      String regionName = "region-" + region;
      String zoneName = regionName + "-" + zone;
      NodeDetails node =
          ApiUtils.getDummyNodeDetails(
              i,
              i % 2 == 0 ? NodeDetails.NodeState.ToBeAdded : NodeDetails.NodeState.Live,
              false,
              true,
              "onprem",
              regionName,
              zoneName,
              null);
      nodes.add(node);

      // Adding by one zone to each region. Second zone is added only when all regions
      // have one zone.
      region++;
      if (region >= numRegions) {
        zone++;
        region = 0;
      }

      usedZones++;
      if (zone == numZonesPerRegion || usedZones == rf) {
        region = 0;
        zone = 0;
        usedZones = 0;
      }
    }

    selectMasters(null, nodes, rf);
    PlacementInfoUtil.verifyMastersSelection(nodes, rf);

    // Updating node with state ToBeAdded.
    nodes.get(0).isMaster = !nodes.get(0).isMaster;
    assertThrows(RuntimeException.class, () -> PlacementInfoUtil.verifyMastersSelection(nodes, rf));
    nodes.get(0).isMaster = !nodes.get(0).isMaster;

    if (numNodes > 1) {
      // Updating node with state Live.
      nodes.get(1).isMaster = !nodes.get(1).isMaster;
      assertThrows(
          RuntimeException.class, () -> PlacementInfoUtil.verifyMastersSelection(nodes, rf));
      nodes.get(1).isMaster = !nodes.get(1).isMaster;
    }
  }

  @Test
  public void testGetPlacementInfo_WithDefaultRegion() {
    Common.CloudType cloud = Common.CloudType.aws;
    Customer customer = ModelFactory.testCustomer("1", "Test Customer");
    Provider provider = ModelFactory.newProvider(customer, cloud);

    // Create Regions/AZs for the cloud
    Region r1 = Region.create(provider, "region-1", "Region 1", "yb-image-1");
    AvailabilityZone.createOrThrow(r1, "PlacementAZ1", "az-1", "subnet-1");
    AvailabilityZone.createOrThrow(r1, "PlacementAZ2", "az-2", "subnet-2");
    AvailabilityZone.createOrThrow(r1, "PlacementAZ3", "az-3", "subnet-3");

    // Next region is default.
    Region r2 = Region.create(provider, "region-2", "Region 2", "yb-image-1");
    Set<UUID> defaultAZs = new HashSet<>();
    defaultAZs.add(
        AvailabilityZone.createOrThrow(r2, "PlacementAZ1", "az-1", "subnet-1").getUuid());
    defaultAZs.add(
        AvailabilityZone.createOrThrow(r2, "PlacementAZ2", "az-2", "subnet-2").getUuid());
    defaultAZs.add(
        AvailabilityZone.createOrThrow(r2, "PlacementAZ3", "az-3", "subnet-3").getUuid());

    List<UUID> regionList = new ArrayList<>();
    regionList.add(r1.getUuid());
    regionList.add(r2.getUuid());

    // Update userIntent for the universe/cluster.
    UserIntent userIntent = new UserIntent();
    userIntent.universeName = "Testuniverse";
    userIntent.replicationFactor = 3;
    userIntent.numNodes = 5;
    userIntent.regionList = regionList;
    userIntent.ybSoftwareVersion = "0.0.1";
    userIntent.providerType = cloud;
    userIntent.preferredRegion = r1.getUuid();

    TestUtils.initUserIntent(
        userIntent,
        provider.getUuid(),
        cloud,
        ApiUtils.UTIL_INST_TYPE,
        ApiUtils.getDummyDeviceInfo(1, 100),
        "akc");

    // Using default region. Only AZs from the default region should have
    // replicationFactor = 1.
    PlacementInfo pi =
        PlacementInfoUtil.getPlacementInfo(
            ClusterType.PRIMARY, userIntent, 5, r2.getUuid(), Collections.emptyList());
    assertNotNull(pi);

    List<PlacementAZ> placementAZs =
        pi.cloudList.stream()
            .flatMap(c -> c.regionList.stream())
            .flatMap(region -> region.azList.stream())
            .collect(Collectors.toList());
    for (PlacementAZ placement : placementAZs) {
      assertEquals(defaultAZs.contains(placement.uuid) ? 1 : 0, placement.replicationFactor);
    }

    // Old logic - without default region.
    // Zones from different regions are alternated - so at least one zone from both
    // r1 and r2 regions should have replicationFactor = 1.
    pi =
        PlacementInfoUtil.getPlacementInfo(
            ClusterType.PRIMARY, userIntent, 5, null, Collections.emptyList());
    assertNotNull(pi);

    placementAZs =
        pi.cloudList.stream()
            .flatMap(c -> c.regionList.stream())
            .flatMap(region -> region.azList.stream())
            .collect(Collectors.toList());
    assertTrue(
        placementAZs.stream()
                .filter(p -> defaultAZs.contains(p.uuid) && p.replicationFactor > 0)
                .count()
            > 0);
    assertTrue(
        placementAZs.stream()
                .filter(p -> !defaultAZs.contains(p.uuid) && p.replicationFactor > 0)
                .count()
            > 0);
  }

  @Test
  public void testSelectMasters_MasterLeaderChanged() {
    List<NodeDetails> nodes = new ArrayList<>();

    nodes.add(
        ApiUtils.getDummyNodeDetails(
            1, NodeDetails.NodeState.Live, true, true, "onprem", "reg-1", "az1", null));
    nodes.add(
        ApiUtils.getDummyNodeDetails(
            2, NodeDetails.NodeState.ToBeRemoved, false, true, "onprem", "reg-1", "az1", null));
    nodes.add(
        ApiUtils.getDummyNodeDetails(
            3, NodeDetails.NodeState.ToBeRemoved, false, true, "onprem", "reg-1", "az1", null));

    nodes.add(
        ApiUtils.getDummyNodeDetails(
            4, NodeDetails.NodeState.Live, false, true, "onprem", "reg-1", "az2", null));
    nodes.add(
        ApiUtils.getDummyNodeDetails(
            5, NodeDetails.NodeState.ToBeAdded, false, true, "onprem", "reg-1", "az2", null));
    nodes.add(
        ApiUtils.getDummyNodeDetails(
            6, NodeDetails.NodeState.ToBeAdded, false, true, "onprem", "reg-1", "az2", null));

    selectMasters("10.0.0.1", nodes, 1);
    PlacementInfoUtil.verifyMastersSelection(nodes, 1);
  }

  @Test
  public void testSelectMasters_MasterLeaderChanged_2() {
    List<NodeDetails> nodes = new ArrayList<>();

    // @formatter:off
    // Was: RF = 3
    //   az1 - 3 nodes - 2 masters, second master - leader
    //   az2 - 1 node - 1 master.
    // Required:
    //   az1 - 2 nodes - 1 master, leader;
    //   az2 - 4 nodes - 2 masters
    // @formatter:on
    nodes.add(
        ApiUtils.getDummyNodeDetails(
            1, NodeDetails.NodeState.Live, true, true, "onprem", "reg-1", "az1", null));
    nodes.add(
        ApiUtils.getDummyNodeDetails(
            2, NodeDetails.NodeState.Live, true, true, "onprem", "reg-1", "az1", null));
    nodes.add(
        ApiUtils.getDummyNodeDetails(
            3, NodeDetails.NodeState.ToBeRemoved, false, true, "onprem", "reg-1", "az1", null));

    nodes.add(
        ApiUtils.getDummyNodeDetails(
            4, NodeDetails.NodeState.Live, true, true, "onprem", "reg-1", "az2", null));
    nodes.add(
        ApiUtils.getDummyNodeDetails(
            5, NodeDetails.NodeState.ToBeAdded, false, true, "onprem", "reg-1", "az2", null));
    nodes.add(
        ApiUtils.getDummyNodeDetails(
            6, NodeDetails.NodeState.ToBeAdded, false, true, "onprem", "reg-1", "az2", null));
    nodes.add(
        ApiUtils.getDummyNodeDetails(
            7, NodeDetails.NodeState.ToBeAdded, false, true, "onprem", "reg-1", "az2", null));

    selectMasters("10.0.0.1", nodes, 3);
    PlacementInfoUtil.verifyMastersSelection(nodes, 3);

    // Master-leader (host-n1) should be left as the leader, the second master
    // should become non master.
    assertTrue(nodes.get(0).isMaster);
    assertFalse(nodes.get(1).isMaster);
    assertTrue(nodes.get(3).isMaster);
  }

  // @formatter:off
  @Parameters({
    // First parameter - configuration string for the existing universe:
    // config = zone1 descr; zone2 descr; ...; zoneK descr,
    // where zone descr = region - zone - nodes in zone - masters in zone.
    // (Pay attention, here zone should be unique across different regions.)
    //
    // Second parameter - string of modifications to be applied to the existing universe:
    // modification = zone1 mod; zone2 mod; ...; zoneK mod,
    // where zone mod = region - zone - modifier,
    // modifier = <a|d> number of nodes    (a = add, d = delete)
    //
    // Example 1:
    //   r1-az1-4-1;r1-az2-3-3;r1-az3-4-1, r1-az1-d1;r1-az3-a1
    //
    // Initially we have one region r1, with 3 zones - az1 (4 nodes), az2 (3 nodes), az3 (4 nodes).
    // Then we are removing one node from az1 and adding one node to az3.
    //
    // Example 2:
    //   r1-r1/az1-4-1;r1-r1/az2-3-3;r1-r1/az3-4-1;r2-r2/az1-0-0, r1-r1/az1-d4;r2-r2/az1-a1
    //
    // Initially we have one region r1 with nodes (zone "r1/az1" - 4 nodes, "r1/az2" - 3 nodes,
    // "r1/az3" - 4 nodes) and one region r2 with one zone ("r2/az1") which doesn't have nodes
    // but reserved for the usage. Then we are removing all nodes from "r1/az1" and adding one
    // node to "r2/az1".
    "r1-r1/az1-4-1;r1-r1/az2-3-3;r1-r1/az3-4-1, r1-r1/az1-d1;r1-r1/az3-d1, 0, 2",
    "r1-r1/az1-4-1;r1-r1/az2-3-3;r1-r1/az3-4-1, r1-r1/az2-d3, 0, 3",
    "r1-r1/az1-4-1;r1-r1/az2-3-3;r1-r1/az3-4-1;r2-r2/az1-0-0, r1-r1/az2-d3;r2-r2/az1-a1, 1, 3",
    "r1-r1/az1-3-1;r1-r1/az2-3-2;r2-r2/az1-0-0;r2-r2/az2-0-0, "
        + "r1-r1/az1-d3;r1-r1/az2-d3;r2-r2/az1-a3;r2-r2/az2-a3, 6, 6",
    "r1-r1/az1-4-1;r1-r1/az2-3-3;r1-r1/az3-4-1;r2-r2/az1-0-0, r1-r1/az1-d4;r2-r2/az1-a1, 1, 4"
  })
  // @formatter:on
  public void testConfigureNodeEditUsingPlacementInfo_IsFullMove(
      String existingConfig, String modification, int toBeAdded, int toBeRemoved) {

    // How to detect it is a full move? Nodes count in the nodes list is equal to
    // nodes count in the universe + nodes count in the required configuration?
    Customer customer = ModelFactory.testCustomer("Test Customer");
    Provider provider = ModelFactory.newProvider(customer, CloudType.onprem);

    Universe existing = createFromConfig(provider, "Existing", existingConfig);
    Universe required = applyModification(provider, existing.getUniverseUUID(), modification);

    UniverseDefinitionTaskParams params = new UniverseDefinitionTaskParams();
    params.setUniverseUUID(existing.getUniverseUUID());
    params.currentClusterType = ClusterType.PRIMARY;
    params.clusters = required.getUniverseDetails().clusters;
    params.nodeDetailsSet = new HashSet<>(required.getUniverseDetails().nodeDetailsSet);

    PlacementInfoUtil.updateUniverseDefinition(
        params, customer.getId(), required.getUniverseDetails().getPrimaryCluster().uuid, EDIT);

    assertEquals(
        toBeRemoved,
        params.nodeDetailsSet.stream().filter(n -> n.state == NodeState.ToBeRemoved).count());
    assertEquals(
        toBeAdded,
        params.nodeDetailsSet.stream().filter(n -> n.state == NodeState.ToBeAdded).count());
  }

  // Modify universe w/o saving it.
  private Universe applyModification(
      Provider provider, UUID existingUniverse, String modification) {
    Universe universe = Universe.getOrBadRequest(existingUniverse);
    Cluster primary = universe.getUniverseDetails().getPrimaryCluster();
    String[] actions = modification.split(";");
    for (String action : actions) {
      String[] parts = action.split("-");
      String regionCode = parts[0];
      Region region = Region.getByCode(provider, regionCode);
      if (region == null) {
        fail("Unable to find region " + regionCode + " to modify the configuration.");
      }

      String zoneCode = parts[1];
      Optional<AvailabilityZone> azOpt = AvailabilityZone.maybeGetByCode(provider, zoneCode);
      if (!azOpt.isPresent()) {
        fail(
            "Unable to find zone "
                + zoneCode
                + " in region "
                + regionCode
                + " to modify the configuration.");
      }
      AvailabilityZone zone = azOpt.get();

      String modifier = parts[2];
      int count = Integer.valueOf(modifier.substring(1));

      PlacementAZ zonePlacement = getOrCreatePlacementAZ(primary.placementInfo, region, zone);
      if (modifier.startsWith("a")) {
        primary.userIntent.numNodes += count;
        zonePlacement.numNodesInAZ += count;
      } else if (modifier.startsWith("d")) {
        if (primary.userIntent.numNodes >= count) {
          primary.userIntent.numNodes -= count;
        }
        if (zonePlacement.numNodesInAZ < count) {
          fail(
              String.format(
                  "Unable to remove %d nodes from zone %s in region %s - only %d nodes left",
                  count, zoneCode, regionCode, zonePlacement.numNodesInAZ));
        }
        zonePlacement.numNodesInAZ -= count;
      } else {
        fail("Incorrect modifier found in string '" + modification + "'");
      }
    }

    // Some final checks.
    if (primary.userIntent.numNodes == 0) {
      fail(
          "Incorrect modifier found in string '"
              + modification
              + "' - unable to remove all nodes.");
    }
    return universe;
  }

  // Test scenario is:
  //
  //  1. We have a universe with 1 node. Instance type = A.
  //  2. Changing instance type to B if "changeInstanceType == true".
  //  3. Increasing number of nodes to 2.
  //
  // Expected result:
  //  If changeInstanceType == true:
  //    One node of type A is in state ToBeRemoved;
  //    Two nodes of type B are in state ToBeAdded.   [Full Move]
  //
  //  If changeInstanceType == false:
  //    One node of type A is in state Live;
  //    One node of type A is in state ToBeAdded.     [Simple universe expansion]
  @Parameters({"false, 0, 1", "true, 1, 2"})
  @Test
  public void testConfigureNodeEditUsingPlacementInfo_ChangeInstanceType_Then_AddNode(
      boolean changeInstanceType, int toBeRemoved, int toBeAdded) {
    Customer customer = ModelFactory.testCustomer("Test Customer");
    Provider provider = ModelFactory.newProvider(customer, aws);

    // Creating the universe...
    Universe universe = createFromConfig(provider, "Existing", "r1-r1/az1-1-1");

    // Emulating the `change InstanceType` operation if needed...
    if (changeInstanceType) {
      TestUtils.updateInstanceType(
          universe.getUniverseDetails().getPrimaryCluster().userIntent, "m2.medium");

      NodeDetails node = universe.getNodeOrBadRequest("host-n0");

      // Copying node.
      NodeDetails node2 = Json.fromJson(Json.toJson(node), NodeDetails.class);
      node2.nodeIdx++;
      node2.nodeName = "host-n1";
      node2.state = NodeState.ToBeAdded;
      node2.nodeUuid = UUID.randomUUID();
      node2.cloudInfo.instance_type = "m2.medium";
      universe.getUniverseDetails().nodeDetailsSet.add(node2);

      // Updating state of the source node.
      node.state = NodeState.ToBeRemoved;
    }

    // Requesting one more node to be configured.
    Cluster primary = universe.getUniverseDetails().getPrimaryCluster();
    primary.placementInfo.cloudList.get(0).regionList.get(0).azList.get(0).numNodesInAZ++;

    UniverseDefinitionTaskParams params = new UniverseDefinitionTaskParams();
    params.setUniverseUUID(universe.getUniverseUUID());
    params.currentClusterType = ClusterType.PRIMARY;
    params.clusters = universe.getUniverseDetails().clusters;
    params.userAZSelected = true;
    params.nodeDetailsSet = new HashSet<>(universe.getUniverseDetails().nodeDetailsSet);

    PlacementInfoUtil.updateUniverseDefinition(
        params, customer.getId(), universe.getUniverseDetails().getPrimaryCluster().uuid, EDIT);

    assertEquals(
        toBeRemoved,
        params.nodeDetailsSet.stream().filter(n -> n.state == NodeState.ToBeRemoved).count());
    assertEquals(
        toBeAdded,
        params.nodeDetailsSet.stream().filter(n -> n.state == NodeState.ToBeAdded).count());
  }

  @Test
  @Parameters(method = "parametersForCheckReplicasDistributionIsCorrect")
  public void testCheckReplicasDistributionIsCorrect(
      String caseName,
      String specs,
      @Nullable String defaultRegionCode,
      @Nullable String expectedMessage) {
    Customer customer = ModelFactory.testCustomer("Test Customer");
    Provider provider = ModelFactory.newProvider(customer, aws);

    String[] split = specs.split(":");
    int rf = Integer.parseInt(split[0]);
    String zoneSpecs = split[1];
    PlacementInfo placementInfo = buildPlacementInfoFromZoneSpecs(provider, zoneSpecs);

    Region defaultRegion =
        StringUtils.isEmpty(defaultRegionCode)
            ? null
            : Region.getByCode(provider, defaultRegionCode);
    UUID defaultRegionUUID = defaultRegion == null ? null : defaultRegion.getUuid();

    boolean result =
        PlacementInfoUtil.checkReplicasDistributionIsCorrect(
            placementInfo, rf, defaultRegionUUID, false);

    assertEquals(caseName, expectedMessage == null, result);

    if (expectedMessage != null) {
      IllegalStateException exception =
          assertThrows(
              IllegalStateException.class,
              () ->
                  PlacementInfoUtil.checkReplicasDistributionIsCorrect(
                      placementInfo, rf, defaultRegionUUID, true));

      assertTrue(caseName, exception.getMessage().contains(expectedMessage));
    }
  }

  @SuppressWarnings("unused")
  private Object[] parametersForCheckReplicasDistributionIsCorrect() {
    return new Object[] {
      // Valid distributions
      new Object[] {"valid_3az_equal", "3:r1,1,3|r1,1,3|r1,1,3", null, null},
      new Object[] {"valid_rf3_2regions", "3:r1,1,3|r1,1,3|r2,1,3", null, null},
      new Object[] {"valid_rf5_3regions", "5:r1,2,3|r2,1,3|r3,2,3", null, null},
      new Object[] {"valid_special_rf3_two_zones", "3:r1,1,3|r1,1,3", null, null},
      new Object[] {"valid_replicas_in_default_region_only", "3:r1,2,3|r1,1,3|r2,0,3", "r1", null},
      // Majority-in-region allowed
      new Object[] {"allow_majority_in_single_region", "5:r1,2,3|r1,2,3|r2,1,3", null, null},
      // Incorrect total replicas
      new Object[] {
        "wrong_total_replicas",
        "3:r1,1,3|r1,1,3|r1,2,3",
        null,
        "Illegal number of replicas: current 4 but should be 3"
      },
      // Zero-replica zones when zone count <= RF
      new Object[] {"zero_replica_zone", "3:r1,2,3|r1,0,3|r1,1,3", null, "has zero replicas"},
      // Default region placement
      new Object[] {
        "incorrectly_placed_outside_default_region",
        "3:r1,1,3|r2,1,3",
        "r1",
        "should be in default region only"
      },
      // Negative per-AZ replication factor
      new Object[] {
        "negative_replication_factor",
        "3:r1,-1,3|r1,1,3|r1,1,3",
        null,
        "Cannot have negative number of replicas"
      },
      // Replicas exceed available nodes in zone
      new Object[] {
        "replicas_exceed_nodes_in_zone",
        "3:r1,2,1|r2,1,1",
        null,
        "Cannot have number of replicas 2 greater than the number of nodes 1"
      },
    };
  }

  /** Builds placement info from zone specs encoded as {@code RF:region,rf,numNodes|...}. */
  private PlacementInfo buildPlacementInfoFromZoneSpecs(Provider provider, String zoneSpecs) {
    PlacementInfo pi = new PlacementInfo();
    int azIndex = 1;
    for (String zoneSpec : zoneSpecs.split("\\|")) {
      String[] parts = zoneSpec.split(",");
      Region region = getOrCreate(provider, parts[0]);
      int replicationFactor = Integer.parseInt(parts[1]);
      int numNodesInAZ = Integer.parseInt(parts[2]);
      AvailabilityZone az =
          AvailabilityZone.createOrThrow(
              region, "PlacementAZ " + azIndex, "az-" + azIndex, "subnet-" + azIndex);
      PlacementInfoUtil.addPlacementZone(az.getUuid(), pi, replicationFactor, numNodesInAZ);
      azIndex++;
    }
    return pi;
  }

  @Test
  // @formatter:off
  @Parameters({
    "2, r1, 1, 2, r2, 1, 2, r3, 1, 3,,",
    "2, r1, 1, 3, r2, 2, 3, r3, 2, 5,,",
    "2, r1, 2, 3, r2, 0, 3, r3, 0, 5, r1, Unable to place replicas. not enough nodes in zones.",
    "4, r1, 3, 3, r2, 0, 3, r3, 0, 3, r1,",
    "3, r1, 0, 3, r2, 3, 3, r3, 0, 3, r2,",
    "2, r1, 0, 3, r2, 0, 3, r3, 3, 3, r3,",
    // All zones in one region.
    "2, r1, 1, 3, r1, 1, 3, r1, 1, 3,,",
    "2, r1, 1, 3, r1, 1, 3, r1, 1, 3, r1,",
    // Special case rf3 1-1
    "2, r1, 1, 3, r1, 1, 0, r1, 0, 3,,",
    "2, r1, 2, 1, r1, 1, 0, r1, 0, 3,,", // We cannot have 1-1 replicas if one zone has 1 node.
  })
  // @formatter:on
  public void testSetPerAZRF(
      int numNodesInAZ1,
      String regionCodeForAZ1,
      int expectedRFAZ1,
      int numNodesInAZ2,
      String regionCodeForAZ2,
      int expectedRFAZ2,
      int numNodesInAZ3,
      String regionCodeForAZ3,
      int expectedRFAZ3,
      int numRF,
      @Nullable String defaultRegionCode,
      @Nullable String exceptionMessage) {

    String customerCode = String.valueOf(customerIdx.nextInt(99999));
    Customer customer =
        ModelFactory.testCustomer(customerCode, String.format("Test Customer %s", customerCode));
    Provider provider = ModelFactory.newProvider(customer, CloudType.aws);

    Region r1 = getOrCreate(provider, regionCodeForAZ1);
    Region r2 = getOrCreate(provider, regionCodeForAZ2);
    Region r3 = getOrCreate(provider, regionCodeForAZ3);

    AvailabilityZone az1 =
        AvailabilityZone.createOrThrow(r1, "PlacementAZ " + 1, "az-" + 1, "subnet-" + 1);
    AvailabilityZone az2 =
        AvailabilityZone.createOrThrow(r2, "PlacementAZ " + 2, "az-" + 2, "subnet-" + 2);
    AvailabilityZone az3 =
        AvailabilityZone.createOrThrow(r3, "PlacementAZ " + 3, "az-" + 3, "subnet-" + 3);

    PlacementInfo pi = new PlacementInfo();
    PlacementInfoUtil.addPlacementZone(az1.getUuid(), pi);
    PlacementInfoUtil.addPlacementZone(az2.getUuid(), pi);
    if (numNodesInAZ3 > 0) {
      PlacementInfoUtil.addPlacementZone(az3.getUuid(), pi);
    }

    getPlacementAZ(pi, r1.getUuid(), az1.getUuid()).numNodesInAZ = numNodesInAZ1;
    getPlacementAZ(pi, r2.getUuid(), az2.getUuid()).numNodesInAZ = numNodesInAZ2;
    if (numNodesInAZ3 > 0) {
      getPlacementAZ(pi, r3.getUuid(), az3.getUuid()).numNodesInAZ = numNodesInAZ3;
    }

    Region defaultRegion = Region.getByCode(provider, defaultRegionCode);
    UUID defaultRegionUUID = defaultRegion == null ? null : defaultRegion.getUuid();

    if (StringUtils.isEmpty(exceptionMessage)) {
      PlacementInfoUtil.setPerAZRF(pi, numRF, defaultRegionUUID);
    } else {
      String errorMessage =
          assertThrows(
                  RuntimeException.class,
                  () -> PlacementInfoUtil.setPerAZRF(pi, numRF, defaultRegionUUID))
              .getMessage();
      assertThat(errorMessage, RegexMatcher.matchesRegex(exceptionMessage));
    }

    assertEquals(
        "AZ1 rf differs from expected one",
        expectedRFAZ1,
        getPlacementAZ(pi, r1.getUuid(), az1.getUuid()).replicationFactor);
    assertEquals(
        "AZ2 rf differs from expected one",
        expectedRFAZ2,
        getPlacementAZ(pi, r2.getUuid(), az2.getUuid()).replicationFactor);
    if (numNodesInAZ3 > 0) {
      assertEquals(
          "AZ3 rf differs from expected one",
          expectedRFAZ3,
          getPlacementAZ(pi, r3.getUuid(), az3.getUuid()).replicationFactor);
    }
  }

  /**
   * Generate placementInfo according to zone count per region.
   *
   * @return
   */
  private PlacementInfo generatePlacementInfo(Provider provider, Integer... zoneCount) {
    PlacementInfo pi = new PlacementInfo();
    for (int i = 0; i < zoneCount.length; i++) {
      String regionCode = "r" + (i + 1);
      Region region = getOrCreate(provider, regionCode);
      for (int j = 0; j < zoneCount[i]; j++) {
        String zoneCode = regionCode + "z" + (j + 1);
        AvailabilityZone az =
            AvailabilityZone.maybeGetByCode(provider, zoneCode)
                .orElse(AvailabilityZone.createOrThrow(region, zoneCode, zoneCode, "subnet-" + j));
        PlacementInfoUtil.addPlacementZone(az.getUuid(), pi);
      }
    }
    return pi;
  }

  private Region getOrCreate(Provider provider, String regionCode) {
    Region result = Region.getByCode(provider, regionCode);
    if (result == null) {
      result = Region.create(provider, regionCode, regionCode, "yb-image-1");
    }
    return result;
  }

  private Provider newTestProvider() {
    String customerCode = String.valueOf(customerIdx.nextInt(99999));
    Customer customer =
        ModelFactory.testCustomer(customerCode, String.format("Test Customer %s", customerCode));
    return ModelFactory.newProvider(customer, CloudType.aws);
  }

  private void assertDuplicateZoneRejected(PlacementInfo pi, String zoneCode, String regionCode) {
    PlatformServiceException e =
        assertThrows(
            PlatformServiceException.class, () -> PlacementInfoUtil.validateNoZoneDuplicates(pi));
    assertEquals(BAD_REQUEST, e.getHttpStatus());
    assertThat(
        e.getMessage(),
        RegexMatcher.matchesRegex(
            ".*Found duplicate zone: " + zoneCode + " in region " + regionCode + " in cloud .*"));
  }

  @Test
  public void testFinalSanityCheckRejectsDedicatedNodeWithoutDedicatedTo() {
    UserIntent userIntent = new UserIntent();
    userIntent.replicationFactor = 3;
    userIntent.dedicatedNodes = true;
    Cluster cluster = new Cluster(ClusterType.PRIMARY, userIntent);
    List<NodeDetails> nodes =
        configureNodesByDescriptor(aws, "r1-az1-1-1-0;r1-az2-1-1-0;r1-az3-1-1-0", null);
    makeDedicated(nodes, cluster);
    NodeDetails node = nodes.get(0);
    node.dedicatedTo = null;

    PlatformServiceException e =
        assertThrows(
            PlatformServiceException.class,
            () -> PlacementInfoUtil.finalSanityCheckConfigure(cluster, nodes));
    assertEquals(BAD_REQUEST, e.getHttpStatus());
    assertThat(e.getMessage(), containsString("[" + node.nodeName + "]"));
  }

  @Test
  @Parameters({"true, None", "false, ToStart", "false, Configured"})
  public void testFinalSanityCheckRejectsMasterInReadReplica(
      boolean isMaster, NodeDetails.MasterState masterState) {
    UserIntent userIntent = new UserIntent();
    userIntent.replicationFactor = 1;
    Cluster cluster = new Cluster(ClusterType.ASYNC, userIntent);
    List<NodeDetails> nodes = configureNodesByDescriptor(aws, "r1-az1-2-0-0", null);
    NodeDetails node = nodes.get(0);
    node.isMaster = isMaster;
    node.masterState = masterState;

    PlatformServiceException e =
        assertThrows(
            PlatformServiceException.class,
            () -> PlacementInfoUtil.finalSanityCheckConfigure(cluster, nodes));
    assertEquals(BAD_REQUEST, e.getHttpStatus());
    assertThat(e.getMessage(), containsString("[" + node.nodeName + "]"));
  }

  @Test
  public void testValidateNoZoneDuplicatesNullPlacement() {
    PlacementInfoUtil.validateNoZoneDuplicates(null);
  }

  @Test
  public void testValidateNoZoneDuplicatesEmptyPlacement() {
    PlacementInfoUtil.validateNoZoneDuplicates(new PlacementInfo());
  }

  @Test
  public void testValidateNoZoneDuplicatesDistinctZones() {
    Provider provider = newTestProvider();
    // Zones of the same region, plus a zone with the same code in another region: the master
    // identifies a zone by cloud:region:zone, so those are different zones.
    PlacementInfo pi = generatePlacementInfo(provider, 2, 2);
    Region r2 = Region.getByCode(provider, "r2");
    AvailabilityZone sameCodeInR2 =
        AvailabilityZone.createOrThrow(r2, "r1z1", "Same code", "subnet-same");
    PlacementInfoUtil.addPlacementZone(sameCodeInR2.getUuid(), pi);
    assertEquals(5, pi.azStream().count());

    PlacementInfoUtil.validateNoZoneDuplicates(pi);
  }

  @Test
  public void testValidateNoZoneDuplicatesSameZoneTwiceInRegion() {
    Provider provider = newTestProvider();
    PlacementInfo pi = generatePlacementInfo(provider, 2);
    PlacementRegion region = pi.cloudList.get(0).regionList.get(0);
    PlacementAZ dup = new PlacementAZ();
    dup.uuid = region.azList.get(0).uuid;
    dup.name = region.azList.get(0).name;
    region.azList.add(dup);

    assertDuplicateZoneRejected(pi, "r1z1", "r1");
  }

  @Test
  public void testValidateNoZoneDuplicatesDifferentZonesWithSameCode() {
    Provider provider = newTestProvider();
    PlacementInfo pi = generatePlacementInfo(provider, 2);
    Region r1 = Region.getByCode(provider, "r1");
    // Nothing in the DB forces zone codes to be unique within a region.
    AvailabilityZone sameCode = AvailabilityZone.createOrThrow(r1, "r1z1", "Same code", "subnet-x");
    PlacementInfoUtil.addPlacementZone(sameCode.getUuid(), pi);
    assertEquals(3, pi.azStream().count());

    assertDuplicateZoneRejected(pi, "r1z1", "r1");
  }

  @Test
  public void testValidateNoZoneDuplicatesSameRegionTwice() {
    Provider provider = newTestProvider();
    PlacementInfo pi = generatePlacementInfo(provider, 2);
    PlacementCloud cloud = pi.cloudList.get(0);
    PlacementRegion region = cloud.regionList.get(0);
    PlacementRegion dupRegion = new PlacementRegion();
    dupRegion.uuid = region.uuid;
    dupRegion.code = region.code;
    dupRegion.name = region.name;
    dupRegion.azList.add(region.azList.get(1));
    cloud.regionList.add(dupRegion);

    assertDuplicateZoneRejected(pi, "r1z2", "r1");
  }

  @Test
  public void testValidateNoZoneDuplicatesSameCloudTwice() {
    Provider provider = newTestProvider();
    PlacementInfo pi = generatePlacementInfo(provider, 1);
    pi.cloudList.add(pi.cloudList.get(0));

    assertDuplicateZoneRejected(pi, "r1z1", "r1");
  }

  @Test
  public void testValidateNoZoneDuplicatesUnknownZone() {
    Provider provider = newTestProvider();
    PlacementInfo pi = generatePlacementInfo(provider, 1);
    pi.cloudList.get(0).regionList.get(0).azList.get(0).uuid = UUID.randomUUID();

    PlatformServiceException e =
        assertThrows(
            PlatformServiceException.class, () -> PlacementInfoUtil.validateNoZoneDuplicates(pi));
    assertEquals(BAD_REQUEST, e.getHttpStatus());
  }

  private PlacementAZ getPlacementAZ(PlacementInfo pi, UUID regionUUID, UUID azUUID) {
    for (PlacementRegion region : pi.cloudList.get(0).regionList) {
      for (PlacementAZ az : region.azList) {
        if (azUUID.equals(az.uuid)) {
          return az;
        }
      }
    }
    return null;
  }

  @Test
  public void testChangeAZForPrimaryCluster_ReadReplicaUnchanged() {
    TestData t = testData.get(0);
    Universe universe = t.universe;

    Cluster primaryCluster = universe.getUniverseDetails().getPrimaryCluster();

    // Adding Read Replica cluster.
    UniverseDefinitionTaskParams.UserIntent userIntent =
        new UniverseDefinitionTaskParams.UserIntent();
    userIntent.numNodes = 3;
    userIntent.replicationFactor = 1;
    userIntent.ybSoftwareVersion = "yb-version";
    userIntent.regionList = new ArrayList<>(primaryCluster.userIntent.regionList);
    userIntent.enableYSQL = true;

    ProviderInitializer providerInitializer =
        TestUtils.intentProviderInitializer(
            userIntent, primaryCluster.userIntent.maybeGetSingleProviderUUID().get());
    providerInitializer.setAccessCode("demo-access");
    providerInitializer.setInstanceType(ApiUtils.UTIL_INST_TYPE);

    PlacementInfo pi = new PlacementInfo();
    PlacementInfoUtil.addPlacementZone(t.az1.getUuid(), pi, 1, 1, false);
    PlacementInfoUtil.addPlacementZone(t.az2.getUuid(), pi, 1, 2, true);

    universe =
        Universe.saveDetails(
            universe.getUniverseUUID(),
            ApiUtils.mockUniverseUpdaterWithReadReplica(userIntent, pi));

    UniverseUpdater updater =
        u -> {
          for (Cluster cluster : u.getUniverseDetails().clusters) {
            fixClusterPlacementInfo(cluster, u.getNodes());
          }
        };
    universe = Universe.saveDetails(universe.getUniverseUUID(), updater);

    UniverseDefinitionTaskParams udtp = universe.getUniverseDetails();
    udtp.userAZSelected = true;
    udtp.setUniverseUUID(universe.getUniverseUUID());

    pi = udtp.getPrimaryCluster().placementInfo;
    PlacementAZ azToClean = PlacementInfoUtil.findPlacementAzByUuid(pi, t.az1.getUuid());
    assertNotNull(azToClean);
    int nodesToMove = azToClean.numNodesInAZ;
    azToClean.numNodesInAZ = 0;

    PlacementAZ azToUseInstead = PlacementInfoUtil.findPlacementAzByUuid(pi, t.az2.getUuid());
    assertNotNull(azToUseInstead);
    azToUseInstead.numNodesInAZ += nodesToMove;

    PlacementInfoUtil.updateUniverseDefinition(
        udtp, t.customer.getId(), udtp.getPrimaryCluster().uuid, EDIT);

    Set<NodeDetails> primaryNodes = getNodesInCluster(primaryCluster.uuid, udtp.nodeDetailsSet);
    assertEquals(nodesToMove, PlacementInfoUtil.getTserversToBeRemoved(primaryNodes).size());
    assertEquals(nodesToMove, PlacementInfoUtil.getTserversToProvision(primaryNodes).size());

    Set<NodeDetails> replicaNodes =
        udtp.nodeDetailsSet.stream()
            .filter(n -> !n.isInPlacement(primaryCluster.uuid))
            .collect(Collectors.toSet());
    assertEquals(0, PlacementInfoUtil.getTserversToBeRemoved(replicaNodes).size());
    assertEquals(0, PlacementInfoUtil.getTserversToProvision(replicaNodes).size());
  }

  /**
   * Corrects number of nodes in used AZs in placementInfos of the cluster.
   *
   * @param cluster
   * @param nodes
   */
  private void fixClusterPlacementInfo(Cluster cluster, Collection<NodeDetails> nodes) {
    Collection<NodeDetails> nodesInCluster = getNodesInCluster(cluster.uuid, nodes);
    Map<UUID, Integer> azUuidToNumNodes = PlacementInfoUtil.getAzUuidToNumNodes(nodesInCluster);
    PlacementInfo pi = cluster.placementInfo;
    for (PlacementCloud pc : pi.cloudList) {
      for (PlacementRegion pr : pc.regionList) {
        for (PlacementAZ pa : pr.azList) {
          pa.numNodesInAZ = azUuidToNumNodes.getOrDefault(pa.uuid, 0);
        }
      }
    }
    Map<UUID, String> zoneToNAme = new HashMap<>();
    nodesInCluster.forEach(
        node -> {
          node.cloudInfo.az =
              zoneToNAme.computeIfAbsent(
                  node.azUuid, (azUuid) -> AvailabilityZone.getOrBadRequest(azUuid).getName());
        });
  }

  /**
   * Test scenario:<br>
   * - Creating a universe with 11 nodes - az1:4, az2:3, az3:4;<br>
   * - Taking one AZ (any) - zoneToDecrease; we are going to delete (size - 1) nodes (only one node
   * will be left);<br>
   * - Creating ASYNC cluster in zone 'zoneToDecrease'; number of nodes is (size - 1)*2 (double
   * number of nodes which we are going to delete);<br>
   * - Resorting nodes in NodeDetailsSet so Read Replica nodes go first;<br>
   * - Taking parameters of the universe, erasing universe UUID, setting all nodes state to
   * ToBeAdded and running the action ClusterOperationType.CREATE.<br>
   * This emulates a scenario when we are editing number of nodes on `Create Universe` page. What we
   * should have as a result:<br>
   * - Nodes from the primary cluster are simply removed (as they were in state ToBeAdded);<br>
   * - Nodes in Read Replica are untouched.
   */
  @Test
  public void testDecreaseNodesNumberInAz() {
    Customer customer = ModelFactory.testCustomer("Test Customer");
    Provider provider = ModelFactory.newProvider(customer, aws);

    Universe universe = createFromConfig(provider, "Existing", "r1-az1-4-1;r1-az2-3-1;r1-az3-4-1");
    UniverseDefinitionTaskParams udtp = universe.getUniverseDetails();

    Cluster primaryCluster = udtp.getPrimaryCluster();
    Map<UUID, PlacementAZ> placementMap =
        PlacementInfoUtil.getPlacementAZMap(primaryCluster.placementInfo);
    Entry<UUID, PlacementAZ> zoneToDecrease = placementMap.entrySet().iterator().next();
    int nodesToRemove = zoneToDecrease.getValue().numNodesInAZ - 1;

    // Adding Read Replica cluster.
    UniverseDefinitionTaskParams.UserIntent userIntent =
        new UniverseDefinitionTaskParams.UserIntent();
    userIntent.numNodes = nodesToRemove * 2;
    userIntent.replicationFactor = 1;
    userIntent.ybSoftwareVersion = "yb-version";
    userIntent.regionList = new ArrayList<>(primaryCluster.userIntent.regionList);

    TestUtils.initUserIntent(
        userIntent,
        provider,
        ApiUtils.UTIL_INST_TYPE,
        ApiUtils.getDummyDeviceInfo(1, 100),
        "demo-access");

    PlacementInfo pi = new PlacementInfo();
    PlacementInfoUtil.addPlacementZone(zoneToDecrease.getKey(), pi, 1, nodesToRemove * 2, false);

    universe =
        Universe.saveDetails(
            universe.getUniverseUUID(),
            ApiUtils.mockUniverseUpdaterWithReadReplica(userIntent, pi));

    // Getting updated universe details.
    udtp = universe.getUniverseDetails();

    primaryCluster = udtp.getPrimaryCluster();
    PlacementAZ zoneToUpdate =
        PlacementInfoUtil.findPlacementAzByUuid(
            primaryCluster.placementInfo, zoneToDecrease.getKey());
    zoneToUpdate.numNodesInAZ -= nodesToRemove;
    primaryCluster.userIntent.numNodes -= nodesToRemove;
    udtp.userAZSelected = true;

    // To reproduce the possible issue we should have RR nodes going before nodes of
    // the primary cluster.
    Set<NodeDetails> updatedNodes = new LinkedHashSet<>();
    UUID primaryClusterUUID = primaryCluster.uuid;
    // Adding nodes from Read Replica.
    Set<NodeDetails> replicaNodes =
        udtp.nodeDetailsSet.stream()
            .filter(n -> !n.isInPlacement(primaryClusterUUID))
            .collect(Collectors.toSet());
    updatedNodes.addAll(replicaNodes);
    // Adding nodes from the primary cluster.
    updatedNodes.addAll(
        udtp.nodeDetailsSet.stream()
            .filter(n -> n.isInPlacement(primaryClusterUUID))
            .collect(Collectors.toSet()));
    updatedNodes.forEach(n -> n.state = NodeState.ToBeAdded);
    udtp.nodeDetailsSet = updatedNodes;
    udtp.setUniverseUUID(null);

    PlacementInfoUtil.updateUniverseDefinition(udtp, customer.getId(), primaryCluster.uuid, CREATE);

    assertEquals(11 + nodesToRemove, udtp.nodeDetailsSet.size());
    assertEquals(
        11 - nodesToRemove, getNodesInCluster(primaryClusterUUID, udtp.nodeDetailsSet).size());
  }

  @Test
  public void testConfigureNodesToggleDedicated() {
    Customer customer = ModelFactory.testCustomer("Test Customer");
    Provider provider = ModelFactory.newProvider(customer, CloudType.aws);

    Universe existing = createFromConfig(provider, "Existing", "r1-az1-1-1;r1-az2-1-1;r1-az3-1-1");

    UniverseDefinitionTaskParams params = new UniverseDefinitionTaskParams();
    params.setUniverseUUID(UUID.randomUUID());
    params.currentClusterType = ClusterType.PRIMARY;
    params.clusters = existing.getUniverseDetails().clusters;
    params.nodeDetailsSet =
        existing.getUniverseDetails().nodeDetailsSet.stream()
            .peek(
                node -> {
                  node.isMaster = false;
                  node.state = ToBeAdded;
                })
            .collect(Collectors.toSet());
    JsonNode paramsJson = Json.toJson(params);
    params.getPrimaryCluster().userIntent.dedicatedNodes = true;

    PlacementInfoUtil.updateUniverseDefinition(
        params, customer.getId(), params.getPrimaryCluster().uuid, CREATE);
    assertEquals(
        6, // Starting 3 new masters.
        params.nodeDetailsSet.size());
    params.nodeDetailsSet.forEach(
        node -> {
          assertNotNull(node.dedicatedTo);
        });

    // Changing back.
    params.getPrimaryCluster().userIntent.dedicatedNodes = false;
    PlacementInfoUtil.updateUniverseDefinition(
        params, customer.getId(), params.getPrimaryCluster().uuid, CREATE);

    assertEquals(3, params.nodeDetailsSet.size());
    params.nodeDetailsSet.forEach(
        node -> {
          assertNull(node.dedicatedTo);
        });
    // Check that params are reverted back.
    params.nodePrefix = null;
    assertEquals(paramsJson.toString(), Json.toJson(params).toString());
  }

  @Test
  public void testConfigureNodesEditToggleDedicatedOn() {
    Customer customer = ModelFactory.testCustomer("Test Customer");
    Provider provider = ModelFactory.newProvider(customer, CloudType.aws);

    Universe existing = createFromConfig(provider, "Existing", "r1-az1-2-1;r1-az2-1-1;r1-az3-1-1");

    UniverseDefinitionTaskParams params = new UniverseDefinitionTaskParams();
    params.setUniverseUUID(existing.getUniverseUUID());
    params.currentClusterType = ClusterType.PRIMARY;
    params.clusters = existing.getUniverseDetails().clusters;
    params.getPrimaryCluster().userIntent.dedicatedNodes = true;
    params.nodeDetailsSet = new HashSet<>(existing.getUniverseDetails().nodeDetailsSet);

    PlacementInfoUtil.updateUniverseDefinition(
        params, customer.getId(), params.getPrimaryCluster().uuid, EDIT);

    long cnt =
        params.nodeDetailsSet.stream()
            .filter(n -> n.isTserver)
            .mapToInt(
                node -> {
                  assertEquals(UniverseTaskBase.ServerType.TSERVER, node.dedicatedTo);
                  if (node.isMaster) {
                    assertEquals(NodeDetails.MasterState.ToStop, node.masterState);
                    return 1;
                  }
                  return 0;
                })
            .sum();
    assertEquals(3, cnt); // 3 masters marked to stop.
    cnt =
        params.nodeDetailsSet.stream()
            .filter(n -> n.state == NodeState.ToBeAdded)
            .peek(
                node -> {
                  assertTrue(node.isMaster);
                  assertFalse(node.isTserver);
                  assertEquals(NodeDetails.MasterState.ToStart, node.masterState);
                  assertEquals(UniverseTaskBase.ServerType.MASTER, node.dedicatedTo);
                })
            .count();

    assertEquals(3, cnt); // 3 new masters to start.
    params.nodeDetailsSet.forEach(
        node -> {
          assertNotNull(node.dedicatedTo);
        });
  }

  @Test
  public void testConfigureNodesDedicatedWithoutDedicatedToIsRepaired() {
    Customer customer = ModelFactory.testCustomer("Test Customer");
    Provider provider = ModelFactory.newProvider(customer, CloudType.aws);
    Universe existing = createFromConfig(provider, "Existing", "r1-az1-2-1;r1-az2-1-1;r1-az3-1-1");

    // Switch to dedicated and store the result as the finished edit would.
    UniverseDefinitionTaskParams switchParams = new UniverseDefinitionTaskParams();
    switchParams.setUniverseUUID(existing.getUniverseUUID());
    switchParams.currentClusterType = ClusterType.PRIMARY;
    switchParams.clusters = existing.getUniverseDetails().clusters;
    switchParams.getPrimaryCluster().userIntent.dedicatedNodes = true;
    switchParams.nodeDetailsSet = new HashSet<>(existing.getUniverseDetails().nodeDetailsSet);
    PlacementInfoUtil.updateUniverseDefinition(
        switchParams, customer.getId(), switchParams.getPrimaryCluster().uuid, EDIT);
    AtomicInteger idx = new AtomicInteger(100);
    Universe.saveDetails(
        existing.getUniverseUUID(),
        u -> {
          UniverseDefinitionTaskParams details = u.getUniverseDetails();
          details.clusters = switchParams.clusters;
          details.nodeDetailsSet = switchParams.nodeDetailsSet;
          for (NodeDetails node : details.nodeDetailsSet) {
            if (node.state == ToBeAdded) {
              node.nodeName = "host-n" + idx.incrementAndGet();
            }
            node.state = Live;
            if (node.masterState == NodeDetails.MasterState.ToStop) {
              node.isMaster = false;
            }
            node.masterState = null;
            // Bad data: a dedicated universe whose nodes lost dedicatedTo.
            node.dedicatedTo = null;
          }
        });
    Universe stored = Universe.getOrBadRequest(existing.getUniverseUUID());

    UniverseDefinitionTaskParams params = new UniverseDefinitionTaskParams();
    params.setUniverseUUID(stored.getUniverseUUID());
    params.currentClusterType = ClusterType.PRIMARY;
    params.clusters = stored.getUniverseDetails().clusters;
    params.nodeDetailsSet = new HashSet<>(stored.getUniverseDetails().nodeDetailsSet);
    int nodeCount = params.nodeDetailsSet.size();
    PlacementInfoUtil.updateUniverseDefinition(
        params, customer.getId(), params.getPrimaryCluster().uuid, EDIT);

    // Not treated as a switch to dedicated: no master is stopped and none is added.
    assertEquals(nodeCount, params.nodeDetailsSet.size());
    for (NodeDetails node : params.nodeDetailsSet) {
      assertEquals(node.nodeName, Live, node.state);
      assertNull(node.nodeName, node.masterState);
      assertEquals(
          node.nodeName,
          node.isTserver ? UniverseTaskBase.ServerType.TSERVER : UniverseTaskBase.ServerType.MASTER,
          node.dedicatedTo);
    }
  }

  @Test
  public void testConfigureNodesDedicatedToggleAndExpand() {
    Customer customer = ModelFactory.testCustomer("Test Customer");
    Provider provider = ModelFactory.newProvider(customer, CloudType.aws);

    Universe existing = createFromConfig(provider, "Existing", "r1-az1-2-1;r1-az2-1-1;r1-az3-1-1");

    UniverseDefinitionTaskParams params = new UniverseDefinitionTaskParams();
    params.setUniverseUUID(existing.getUniverseUUID());
    params.currentClusterType = ClusterType.PRIMARY;
    params.clusters = existing.getUniverseDetails().clusters;
    params.getPrimaryCluster().userIntent.dedicatedNodes = true;
    params.nodeDetailsSet = new HashSet<>(existing.getUniverseDetails().nodeDetailsSet);

    PlacementInfoUtil.updateUniverseDefinition(
        params, customer.getId(), params.getPrimaryCluster().uuid, EDIT);

    PlacementAZ placementAZ =
        params
            .getPrimaryCluster()
            .placementInfo
            .azStream()
            .filter(az -> az.name.equals("az2"))
            .findFirst()
            .get();
    placementAZ.numNodesInAZ++;
    params.userAZSelected = true;

    PlacementInfoUtil.updateUniverseDefinition(
        params, customer.getId(), params.getPrimaryCluster().uuid, EDIT);

    AtomicInteger addedMasters = new AtomicInteger();
    AtomicInteger addedTservers = new AtomicInteger();
    params.nodeDetailsSet.stream()
        .filter(n -> n.state == NodeState.ToBeAdded)
        .forEach(
            node -> {
              if (node.isMaster) {
                assertFalse(node.isTserver);
                assertEquals(NodeDetails.MasterState.ToStart, node.masterState);
                assertEquals(UniverseTaskBase.ServerType.MASTER, node.dedicatedTo);
                addedMasters.incrementAndGet();
              } else {
                assertTrue(node.isTserver);
                assertEquals(UniverseTaskBase.ServerType.TSERVER, node.dedicatedTo);
                addedTservers.incrementAndGet();
                assertEquals(placementAZ.uuid, node.azUuid);
              }
            });
    assertEquals(3, addedMasters.get()); // 3 new masters to start.
    assertEquals(1, addedTservers.get()); // 1 new tserver to start.
  }

  @Test
  public void testAvailableNodeTracker() {
    Customer customer =
        ModelFactory.testCustomer("customer", String.format("Test Customer %s", "customer"));
    Provider provider = ModelFactory.newProvider(customer, onprem);

    Region region = getOrCreate(provider, "r1");
    AvailabilityZone z1 = AvailabilityZone.createOrThrow(region, "z1", "z1", "subnet-1");
    AvailabilityZone z2 = AvailabilityZone.createOrThrow(region, "z2", "z2", "subnet-2");
    AvailabilityZone z3 = AvailabilityZone.createOrThrow(region, "z3", "z3", "subnet-3");

    String masterInstanceType = "m4.medium";
    addNodes(z1, 1, ApiUtils.UTIL_INST_TYPE);
    addNodes(z2, 3, ApiUtils.UTIL_INST_TYPE);
    addNodes(z3, 4, masterInstanceType);

    UUID clusterUUID = UUID.randomUUID();

    List<NodeDetails> currentNodes =
        Arrays.asList(z1, z2, z2).stream()
            .map(
                zone -> {
                  NodeDetails details = new NodeDetails();
                  details.azUuid = zone.getUuid();
                  details.state = ToBeAdded;
                  details.cloudInfo = new CloudSpecificInfo();
                  details.cloudInfo.instance_type = ApiUtils.UTIL_INST_TYPE;
                  details.placementUuid = clusterUUID;
                  return details;
                })
            .collect(Collectors.toList());
    currentNodes.get(2).state = Live;

    UserIntent userIntent = new UserIntent();
    ProviderInitializer pi =
        TestUtils.getProviderInitializerForTests(userIntent, UUID.randomUUID())
            .setInstanceType(ApiUtils.UTIL_INST_TYPE)
            .setMasterInstanceType(masterInstanceType);

    Cluster cluster = new Cluster(ClusterType.PRIMARY, userIntent);
    cluster.uuid = clusterUUID;

    // Checking cloud provider - have infinite number nodes. The tracker takes the cloud type from
    // the zone's provider, so the zones have to belong to a real AWS provider.
    Provider awsProvider = ModelFactory.newProvider(customer, aws);
    Region awsRegion = getOrCreate(awsProvider, "aws-r1");
    AvailabilityZone awsZ1 =
        AvailabilityZone.createOrThrow(awsRegion, "aws-z1", "aws-z1", "subnet-a1");
    AvailabilityZone awsZ2 =
        AvailabilityZone.createOrThrow(awsRegion, "aws-z2", "aws-z2", "subnet-a2");
    NodeDetails awsNode = new NodeDetails();
    awsNode.azUuid = awsZ1.getUuid();
    awsNode.state = ToBeAdded;
    awsNode.cloudInfo = new CloudSpecificInfo();
    awsNode.cloudInfo.instance_type = ApiUtils.UTIL_INST_TYPE;
    awsNode.placementUuid = clusterUUID;

    pi.setProviderType(CloudType.aws);
    AvailableNodeTracker awsNodeTracker =
        new AvailableNodeTracker(
            clusterUUID, Collections.singletonList(cluster), Collections.singletonList(awsNode));
    assertEquals(Integer.MAX_VALUE, awsNodeTracker.getAvailableForZone(awsZ1.getUuid()));
    assertEquals(
        Integer.MAX_VALUE,
        awsNodeTracker.getAvailableForZone(awsZ1.getUuid(), UniverseTaskBase.ServerType.MASTER));
    assertEquals(
        Integer.MAX_VALUE,
        awsNodeTracker.getAvailableForZone(awsZ1.getUuid(), UniverseTaskBase.ServerType.TSERVER));
    assertEquals(Integer.MAX_VALUE, awsNodeTracker.getAvailableForZone(awsZ2.getUuid()));
    awsNodeTracker.acquire(awsZ1.getUuid());
    awsNodeTracker.acquire(awsZ1.getUuid(), UniverseTaskBase.ServerType.MASTER);
    awsNodeTracker.acquire(awsZ2.getUuid());
    // Onprem zones stay limited even when the intent names AWS, e.g. while a provider is added.
    assertEquals(0, awsNodeTracker.getAvailableForZone(z3.getUuid()));

    // Checking onprem.
    pi.setProviderType(CloudType.onprem);
    userIntent.dedicatedNodes = true;
    AvailableNodeTracker onpremNodeTracker =
        new AvailableNodeTracker(clusterUUID, Collections.singletonList(cluster), currentNodes);
    assertEquals(0, onpremNodeTracker.getAvailableForZone(z1.getUuid()));
    assertEquals(
        0, onpremNodeTracker.getAvailableForZone(z1.getUuid(), UniverseTaskBase.ServerType.MASTER));
    assertEquals(2, onpremNodeTracker.getAvailableForZone(z2.getUuid()));
    assertEquals(
        0, onpremNodeTracker.getAvailableForZone(z2.getUuid(), UniverseTaskBase.ServerType.MASTER));
    assertEquals(0, onpremNodeTracker.getAvailableForZone(z3.getUuid()));
    assertEquals(
        4, onpremNodeTracker.getAvailableForZone(z3.getUuid(), UniverseTaskBase.ServerType.MASTER));
    assertThrows(
        RuntimeException.class,
        () -> {
          onpremNodeTracker.acquire(z1.getUuid());
        });
    onpremNodeTracker.acquire(z2.getUuid());
    assertEquals(1, onpremNodeTracker.getAvailableForZone(z2.getUuid()));
    onpremNodeTracker.acquire(z2.getUuid());
    assertEquals(0, onpremNodeTracker.getAvailableForZone(z2.getUuid()));
    assertThrows(
        RuntimeException.class,
        () -> {
          onpremNodeTracker.acquire(z2.getUuid());
        });

    onpremNodeTracker.acquire(z3.getUuid(), UniverseTaskBase.ServerType.MASTER);
    assertEquals(
        3, onpremNodeTracker.getAvailableForZone(z3.getUuid(), UniverseTaskBase.ServerType.MASTER));
  }

  @Test
  public void testConfigureNodesOnpremExpand() {
    Customer customer = ModelFactory.testCustomer("Test Customer");
    Provider provider = ModelFactory.newProvider(customer, onprem);

    Universe existing = createFromConfig(provider, "Existing", "r1-az1-1-1;r1-az2-1-1;r1-az3-1-1");

    // Add more nodes in az2
    AvailabilityZone az2 = AvailabilityZone.getByCode(provider, "az2");
    addNodes(az2, 3, ApiUtils.UTIL_INST_TYPE);

    UniverseDefinitionTaskParams params = new UniverseDefinitionTaskParams();
    params.setUniverseUUID(existing.getUniverseUUID());
    params.currentClusterType = ClusterType.PRIMARY;
    params.clusters = existing.getUniverseDetails().clusters;
    params.getPrimaryCluster().userIntent.dedicatedNodes = true;
    params.nodeDetailsSet = new HashSet<>(existing.getUniverseDetails().nodeDetailsSet);
    params.getPrimaryCluster().userIntent.numNodes += 3;

    PlacementInfoUtil.updateUniverseDefinition(
        params, customer.getId(), params.getPrimaryCluster().uuid, EDIT);

    Map<UUID, Integer> azUuidToNumNodes =
        PlacementInfoUtil.getAzUuidToNumNodes(params.nodeDetailsSet);
    // incremented only az2 cause other az's don't have free nodes
    assertEquals(4, (int) azUuidToNumNodes.get(az2.getUuid()));
  }

  @Test
  public void testGeneratePlacementOnprem() {
    Customer customer =
        ModelFactory.testCustomer("customer", String.format("Test Customer %s", "customer"));
    Provider provider = ModelFactory.newProvider(customer, onprem);

    Region region = getOrCreate(provider, "r1");
    AvailabilityZone z1 = AvailabilityZone.createOrThrow(region, "z1", "z1", "subnet-1");
    AvailabilityZone z2 = AvailabilityZone.createOrThrow(region, "z2", "z2", "subnet-2");
    addNodes(z1, 1, ApiUtils.UTIL_INST_TYPE);
    addNodes(z2, 5, ApiUtils.UTIL_INST_TYPE);

    UserIntent userIntent = new UserIntent();
    userIntent.universeName = "aaa";
    userIntent.replicationFactor = 3;
    userIntent.numNodes = 5;
    userIntent.regionList = Collections.singletonList(region.getUuid());
    userIntent.ybSoftwareVersion = "0.0.1";
    userIntent.preferredRegion = null;

    TestUtils.initUserIntent(
        userIntent,
        provider.getUuid(),
        provider.getCloudCode(),
        ApiUtils.UTIL_INST_TYPE,
        ApiUtils.getDummyDeviceInfo(1, 100),
        "akc");

    UniverseDefinitionTaskParams params = new UniverseDefinitionTaskParams();
    params.upsertPrimaryCluster(userIntent, null, null);
    params.currentClusterType = ClusterType.PRIMARY;

    PlacementInfoUtil.updateUniverseDefinition(
        params, customer.getId(), params.getPrimaryCluster().uuid, CREATE);

    Map<UUID, Integer> azUuidToNumNodes =
        PlacementInfoUtil.getAzUuidToNumNodes(params.getPrimaryCluster().placementInfo);
    assertEquals(4, (int) azUuidToNumNodes.get(z2.getUuid()));
    assertEquals(1, (int) azUuidToNumNodes.get(z1.getUuid()));
  }

  @Test
  public void testPassingDefaultRegionForRREdit() {
    Customer customer =
        ModelFactory.testCustomer("customer", String.format("Test Customer %s", "customer"));
    Provider provider = ModelFactory.newProvider(customer, aws);

    Region region = getOrCreate(provider, "r1");
    AvailabilityZone z1 = AvailabilityZone.createOrThrow(region, "z1", "z1", "subnet-1");

    UserIntent userIntent = new UserIntent();
    userIntent.universeName = "aaa";
    userIntent.replicationFactor = 3;
    userIntent.numNodes = 3;
    userIntent.regionList = Collections.singletonList(region.getUuid());
    userIntent.ybSoftwareVersion = "0.0.1";
    userIntent.preferredRegion = null;

    TestUtils.initUserIntent(
        userIntent,
        provider.getUuid(),
        provider.getCloudCode(),
        ApiUtils.UTIL_INST_TYPE,
        ApiUtils.getDummyDeviceInfo(1, 100),
        "akc");

    PlacementInfo placementInfo =
        PlacementInfoUtil.getPlacementInfo(
            ClusterType.PRIMARY, userIntent, 3, region.getUuid(), Collections.emptyList());

    UniverseDefinitionTaskParams params = new UniverseDefinitionTaskParams();
    params.upsertPrimaryCluster(userIntent, null, placementInfo);

    // RR replica has different region
    Region region2 = getOrCreate(provider, "r2");
    AvailabilityZone z2 = AvailabilityZone.createOrThrow(region2, "z2", "z2", "subnet-2");
    UserIntent rrIntent = userIntent.clone();
    rrIntent.regionList = Collections.singletonList(region2.getUuid());
    params.upsertCluster(rrIntent, null, null, UUID.randomUUID());
    params.currentClusterType = ClusterType.ASYNC;

    assertNull(params.getReadOnlyClusters().get(0).placementInfo);
    PlacementInfoUtil.updateUniverseDefinition(
        params, customer.getId(), params.getReadOnlyClusters().get(0).uuid, CREATE);

    assertNotNull(params.getReadOnlyClusters().get(0).placementInfo);
  }

  @Test
  public void testChangeMasterInstanceTypeDedicated() {
    Customer customer =
        ModelFactory.testCustomer("customer", String.format("Test Customer %s", "customer"));
    Provider provider = ModelFactory.newProvider(customer, aws);

    Region region = getOrCreate(provider, "r1");
    AvailabilityZone z1 = AvailabilityZone.createOrThrow(region, "z1", "z1", "subnet-1");
    AvailabilityZone z2 = AvailabilityZone.createOrThrow(region, "z2", "z2", "subnet-2");
    UserIntent userIntent = new UserIntent();
    userIntent.universeName = "aaa";
    userIntent.replicationFactor = 3;
    userIntent.numNodes = 3;
    userIntent.regionList = Collections.singletonList(region.getUuid());
    userIntent.ybSoftwareVersion = "0.0.1";
    userIntent.dedicatedNodes = true;
    userIntent.preferredRegion = null;

    TestUtils.initUserIntent(
        userIntent,
        provider.getUuid(),
        provider.getCloudCode(),
        ApiUtils.UTIL_INST_TYPE,
        ApiUtils.getDummyDeviceInfo(1, 100),
        "akc");

    UniverseDefinitionTaskParams params = new UniverseDefinitionTaskParams();
    params.upsertPrimaryCluster(userIntent, null, null);
    params.currentClusterType = ClusterType.PRIMARY;

    PlacementInfoUtil.updateUniverseDefinition(
        params, customer.getId(), params.getPrimaryCluster().uuid, CREATE);
    assertEquals(6, params.nodeDetailsSet.size()); // 3 master-only and 3 tserver-only

    Universe.create(params, customer.getId());

    params.nodeDetailsSet.forEach(node -> node.state = Live);
    TestUtils.existingProviderInitializer(params.getPrimaryCluster().userIntent)
        .setMasterInstanceType("new_type");

    PlacementInfoUtil.updateUniverseDefinition(
        params, customer.getId(), params.getPrimaryCluster().uuid, EDIT);
    List<NodeDetails> toBeAdded =
        params.nodeDetailsSet.stream()
            .filter(n -> n.state == ToBeAdded)
            .collect(Collectors.toList());
    List<NodeDetails> toBeRemoved =
        params.nodeDetailsSet.stream()
            .filter(n -> n.state == ToBeRemoved)
            .collect(Collectors.toList());
    assertEquals(3, toBeAdded.size());
    assertEquals(3, toBeRemoved.size());
    Stream.concat(toBeAdded.stream(), toBeRemoved.stream())
        .forEach(node -> assertEquals(UniverseTaskBase.ServerType.MASTER, node.dedicatedTo));
  }

  @Test
  public void testNotOptimalExpandExisting() {
    Customer customer = ModelFactory.testCustomer("Test Customer");
    Provider provider = ModelFactory.newProvider(customer, aws);

    Universe existing = createFromConfig(provider, "Existing", "r1-az1-3-3;r1-az2-0-0;r1-az3-0-0");
    AvailabilityZone az1 = AvailabilityZone.getByCode(provider, "az1");

    UniverseDefinitionTaskParams params = new UniverseDefinitionTaskParams();
    params.setUniverseUUID(existing.getUniverseUUID());
    params.currentClusterType = ClusterType.PRIMARY;
    params.clusters = existing.getUniverseDetails().clusters;
    params.nodeDetailsSet = new HashSet<>(existing.getUniverseDetails().nodeDetailsSet);
    params.getPrimaryCluster().userIntent.numNodes += 3;

    PlacementInfoUtil.updateUniverseDefinition(
        params, customer.getId(), params.getPrimaryCluster().uuid, EDIT);

    Map<UUID, Integer> azUuidToNumNodes =
        PlacementInfoUtil.getAzUuidToNumNodes(params.nodeDetailsSet);
    // Keeping current placement
    assertEquals(new HashMap<>(ImmutableMap.of(az1.getUuid(), 6)), azUuidToNumNodes);
  }

  @Test
  public void testNotOptimalExpandCreation() {
    Customer customer = ModelFactory.testCustomer("Test Customer");
    Provider provider = ModelFactory.newProvider(customer, aws);

    Universe existing = createFromConfig(provider, "Existing", "r1-az1-3-3;r1-az2-0-0;r1-az3-0-0");
    AvailabilityZone az1 = AvailabilityZone.getByCode(provider, "az1");

    UniverseDefinitionTaskParams params = new UniverseDefinitionTaskParams();
    params.currentClusterType = ClusterType.PRIMARY;
    params.clusters = existing.getUniverseDetails().clusters;
    params.nodeDetailsSet = existing.getUniverseDetails().nodeDetailsSet;
    params.userAZSelected = true;
    PlacementInfoUtil.updateUniverseDefinition(
        params, customer.getId(), params.getPrimaryCluster().uuid, CREATE);

    params.userAZSelected = false;
    params.getPrimaryCluster().userIntent.numNodes += 3;
    PlacementInfoUtil.updateUniverseDefinition(
        params, customer.getId(), params.getPrimaryCluster().uuid, CREATE);

    Map<UUID, Integer> azUuidToNumNodes =
        PlacementInfoUtil.getAzUuidToNumNodes(params.nodeDetailsSet);

    assertEquals(new HashMap<>(ImmutableMap.of(az1.getUuid(), 6)), azUuidToNumNodes);
  }

  @Test
  public void testRemoveZone() {
    Customer customer = ModelFactory.testCustomer("Test Customer");
    Provider provider = ModelFactory.newProvider(customer, aws);

    Universe existing = createFromConfig(provider, "Existing", "r1-az1-2-1;r1-az2-1-1;r1-az3-1-1");
    AvailabilityZone az1 = AvailabilityZone.getByCode(provider, "az1");
    AvailabilityZone az2 = AvailabilityZone.getByCode(provider, "az2");
    AvailabilityZone az3 = AvailabilityZone.getByCode(provider, "az3");

    UniverseDefinitionTaskParams params = new UniverseDefinitionTaskParams();
    params.setUniverseUUID(existing.getUniverseUUID());
    params.currentClusterType = ClusterType.PRIMARY;
    params.clusters = existing.getUniverseDetails().clusters;
    params.nodeDetailsSet = existing.getUniverseDetails().nodeDetailsSet;
    params
        .getPrimaryCluster()
        .placementInfo
        .azStream()
        .filter(az -> az.uuid.equals(az2.getUuid()))
        .forEach(az -> az.numNodesInAZ = 0);
    params.userAZSelected = true;

    PlacementInfoUtil.updateUniverseDefinition(
        params, customer.getId(), params.getPrimaryCluster().uuid, EDIT);

    Map<UUID, Integer> azUuidToNumNodes =
        PlacementInfoUtil.getAzUuidToNumNodes(params.nodeDetailsSet, true);

    assertEquals(
        new HashMap<>(ImmutableMap.of(az1.getUuid(), 2, az3.getUuid(), 1)), azUuidToNumNodes);
  }

  @Test
  public void testAddZoneCreate() {
    Customer customer = ModelFactory.testCustomer("Test Customer");
    Provider provider = ModelFactory.newProvider(customer, aws);

    Universe existing = createFromConfig(provider, "Existing", "r1-az1-4-3;r1-az2-0-0;r1-az3-0-0");
    AvailabilityZone az1 = AvailabilityZone.getByCode(provider, "az1");
    AvailabilityZone az2 = AvailabilityZone.getByCode(provider, "az2");

    UniverseDefinitionTaskParams params = new UniverseDefinitionTaskParams();
    params.currentClusterType = ClusterType.PRIMARY;
    params.clusters = existing.getUniverseDetails().clusters;
    params.nodeDetailsSet = existing.getUniverseDetails().nodeDetailsSet;
    params.nodeDetailsSet.forEach(
        n -> {
          n.state = ToBeAdded;
          n.isMaster = false;
        });
    PlacementAZ placementAZ = new PlacementAZ();
    placementAZ.uuid = az2.getUuid();
    placementAZ.name = az2.getName();
    params
        .getPrimaryCluster()
        .placementInfo
        .cloudList
        .get(0)
        .regionList
        .get(0)
        .azList
        .add(placementAZ);
    params.userAZSelected = true;

    PlacementInfoUtil.updateUniverseDefinition(
        params, customer.getId(), params.getPrimaryCluster().uuid, CREATE);

    Map<UUID, Integer> azUuidToNumNodes =
        PlacementInfoUtil.getAzUuidToNumNodes(params.nodeDetailsSet, true);

    assertEquals(
        new HashMap<>(ImmutableMap.of(az1.getUuid(), 2, az2.getUuid(), 2)), azUuidToNumNodes);
  }

  @Test
  public void testAddZoneEdit() {
    Customer customer = ModelFactory.testCustomer("Test Customer");
    Provider provider = ModelFactory.newProvider(customer, aws);

    Universe existing = createFromConfig(provider, "Existing", "r1-az1-4-3;r1-az2-0-0;r1-az3-0-0");
    AvailabilityZone az1 = AvailabilityZone.getByCode(provider, "az1");
    AvailabilityZone az2 = AvailabilityZone.getByCode(provider, "az2");
    AvailabilityZone az3 = AvailabilityZone.getByCode(provider, "az3");

    UniverseDefinitionTaskParams params = new UniverseDefinitionTaskParams();
    params.setUniverseUUID(existing.getUniverseUUID());
    params.currentClusterType = ClusterType.PRIMARY;
    params.clusters = existing.getUniverseDetails().clusters;
    params.nodeDetailsSet = existing.getUniverseDetails().nodeDetailsSet;
    params.userAZSelected = true;

    PlacementAZ placementAZ = new PlacementAZ();
    placementAZ.uuid = az2.getUuid();
    placementAZ.name = az2.getName();
    placementAZ.numNodesInAZ = 1;
    params
        .getPrimaryCluster()
        .placementInfo
        .cloudList
        .get(0)
        .regionList
        .get(0)
        .azList
        .add(placementAZ);

    PlacementInfoUtil.updateUniverseDefinition(
        params, customer.getId(), params.getPrimaryCluster().uuid, EDIT);

    Map<UUID, Integer> azUuidToNumNodes =
        PlacementInfoUtil.getAzUuidToNumNodes(params.nodeDetailsSet);

    assertEquals(
        new HashMap<>(ImmutableMap.of(az1.getUuid(), 4, az2.getUuid(), 1)), azUuidToNumNodes);
  }

  @Test
  public void testEditOnpremWithRR() {
    Customer customer =
        ModelFactory.testCustomer("customer", String.format("Test Customer %s", "customer"));
    Provider provider = ModelFactory.newProvider(customer, onprem);

    Region region = getOrCreate(provider, "r1");
    AvailabilityZone z1 = AvailabilityZone.createOrThrow(region, "z1", "z1", "subnet-1");
    AvailabilityZone z2 = AvailabilityZone.createOrThrow(region, "z2", "z2", "subnet-2");
    addNodes(z1, 1, ApiUtils.UTIL_INST_TYPE);
    addNodes(z2, 4, ApiUtils.UTIL_INST_TYPE);

    UserIntent userIntent = new UserIntent();
    userIntent.universeName = "aaa";
    userIntent.replicationFactor = 3;
    userIntent.numNodes = 3;
    userIntent.regionList = Collections.singletonList(region.getUuid());
    userIntent.ybSoftwareVersion = "0.0.1";

    TestUtils.initUserIntent(
        userIntent,
        provider.getUuid(),
        provider.getCloudCode(),
        ApiUtils.UTIL_INST_TYPE,
        ApiUtils.getDummyDeviceInfo(1, 100),
        "akc");

    UniverseDefinitionTaskParams params = new UniverseDefinitionTaskParams();
    params.upsertPrimaryCluster(userIntent, null, null);
    params.currentClusterType = ClusterType.PRIMARY;

    PlacementInfoUtil.updateUniverseDefinition(
        params, customer.getId(), params.getPrimaryCluster().uuid, CREATE);

    Map<UUID, Integer> azUuidToNumNodes =
        PlacementInfoUtil.getAzUuidToNumNodes(params.getPrimaryCluster().placementInfo);
    assertEquals(2, (int) azUuidToNumNodes.get(z2.getUuid()));
    assertEquals(1, (int) azUuidToNumNodes.get(z1.getUuid()));

    UserIntent rrUserIntent = new UserIntent();
    rrUserIntent.replicationFactor = 1;
    rrUserIntent.numNodes = 1;
    rrUserIntent.regionList = Collections.singletonList(region.getUuid());
    rrUserIntent.ybSoftwareVersion = "0.0.1";

    TestUtils.initUserIntent(
        rrUserIntent,
        provider.getUuid(),
        provider.getCloudCode(),
        ApiUtils.UTIL_INST_TYPE,
        ApiUtils.getDummyDeviceInfo(1, 100),
        "akc");

    params.upsertCluster(rrUserIntent, null, null, UUID.randomUUID(), ClusterType.ASYNC);
    Cluster rrCluster = params.getReadOnlyClusters().get(0);
    params.currentClusterType = ClusterType.ASYNC;
    PlacementInfoUtil.updateUniverseDefinition(params, customer.getId(), rrCluster.uuid, CREATE);

    Map<UUID, Integer> rrAzUuidToNumNodes =
        PlacementInfoUtil.getAzUuidToNumNodes(rrCluster.placementInfo);
    assertEquals(1, (int) rrAzUuidToNumNodes.get(z2.getUuid()));

    // This will lead to exception as we dont have enough nodes
    rrUserIntent.numNodes = 3;
    String errorMessage =
        assertThrows(
                RuntimeException.class,
                () ->
                    PlacementInfoUtil.updateUniverseDefinition(
                        params, customer.getId(), rrCluster.uuid, CREATE))
            .getMessage();
    assertEquals("Couldn't find 1 node(s) of type " + ApiUtils.UTIL_INST_TYPE, errorMessage);
  }

  @Test
  public void testEditOnpremWithRRUseSameAZS() {
    Customer customer =
        ModelFactory.testCustomer("customer", String.format("Test Customer %s", "customer"));
    Provider provider = ModelFactory.newProvider(customer, onprem);

    Region r1 = getOrCreate(provider, "r1");
    AvailabilityZone z1 = AvailabilityZone.createOrThrow(r1, "z1r1", "z1", "subnet-1");
    AvailabilityZone z2 = AvailabilityZone.createOrThrow(r1, "z2r1", "z2", "subnet-2");
    addNodes(z1, 2, ApiUtils.UTIL_INST_TYPE);
    addNodes(z2, 1, ApiUtils.UTIL_INST_TYPE);

    Region r2 = getOrCreate(provider, "r2");
    AvailabilityZone z1r2 = AvailabilityZone.createOrThrow(r2, "z2r2", "z2", "subnet-2");
    AvailabilityZone z2r2 = AvailabilityZone.createOrThrow(r2, "z2r2", "z2", "subnet-2");
    addNodes(z1r2, 3, ApiUtils.UTIL_INST_TYPE);
    addNodes(z2r2, 1, ApiUtils.UTIL_INST_TYPE);

    UserIntent userIntent = new UserIntent();
    userIntent.universeName = "aaa";
    userIntent.replicationFactor = 3;
    userIntent.numNodes = 3;
    userIntent.regionList = Collections.singletonList(r1.getUuid());
    userIntent.ybSoftwareVersion = "0.0.1";

    TestUtils.initUserIntent(
        userIntent,
        provider.getUuid(),
        provider.getCloudCode(),
        ApiUtils.UTIL_INST_TYPE,
        ApiUtils.getDummyDeviceInfo(1, 100),
        "akc");

    UniverseDefinitionTaskParams params = new UniverseDefinitionTaskParams();
    params.upsertPrimaryCluster(userIntent, null, null);
    params.currentClusterType = ClusterType.PRIMARY;

    PlacementInfoUtil.updateUniverseDefinition(
        params, customer.getId(), params.getPrimaryCluster().uuid, CREATE);

    Map<UUID, Integer> azUuidToNumNodes =
        PlacementInfoUtil.getAzUuidToNumNodes(params.getPrimaryCluster().placementInfo);

    verifyPlacementNodesMap(
        params.getPrimaryCluster().placementInfo, z1.getUuid(), 2, z2.getUuid(), 1);

    UserIntent rrUserIntent = new UserIntent();
    rrUserIntent.replicationFactor = 2;
    rrUserIntent.numNodes = 2;
    rrUserIntent.regionList = Collections.singletonList(r2.getUuid());
    rrUserIntent.ybSoftwareVersion = "0.0.1";

    TestUtils.initUserIntent(
        rrUserIntent,
        provider.getUuid(),
        provider.getCloudCode(),
        ApiUtils.UTIL_INST_TYPE,
        ApiUtils.getDummyDeviceInfo(1, 100),
        "akc");

    params.upsertCluster(rrUserIntent, null, null, UUID.randomUUID(), ClusterType.ASYNC);
    Cluster rrCluster = params.getReadOnlyClusters().get(0);
    params.currentClusterType = ClusterType.ASYNC;
    PlacementInfoUtil.updateUniverseDefinition(params, customer.getId(), rrCluster.uuid, CREATE);

    Map<UUID, Integer> rrAzUuidToNumNodes =
        PlacementInfoUtil.getAzUuidToNumNodes(rrCluster.placementInfo);
    verifyPlacementNodesMap(rrCluster.placementInfo, z1r2.getUuid(), 1, z2r2.getUuid(), 1);

    // Pretending that universe is saved
    markNodeInstancesAsOccupied(azUuidToNumNodes);
    markNodeInstancesAsOccupied(rrAzUuidToNumNodes);
    params.nodeDetailsSet.stream()
        .forEach(
            n -> {
              n.state = Live;
            });
    Universe universe =
        createUniverse(
            "univName", params.getUniverseUUID(), customer.getId(), provider.getCloudCode());
    universe =
        Universe.saveDetails(
            universe.getUniverseUUID(),
            u -> {
              u.setUniverseDetails(params);
            });

    UniverseDefinitionTaskParams updateParams = universe.getUniverseDetails();
    updateParams.getPrimaryCluster().userIntent.regionList =
        Arrays.asList(r1.getUuid(), r2.getUuid());
    updateParams.userAZSelected = false;
    PlacementInfoUtil.updateUniverseDefinition(
        updateParams, customer.getId(), updateParams.getPrimaryCluster().uuid, EDIT);
    // Verify nothing changed (just added region)
    assertEquals(
        azUuidToNumNodes,
        PlacementInfoUtil.getAzUuidToNumNodes(updateParams.getPrimaryCluster().placementInfo));

    // Replacing z1 with z1r2 - will be ok because z1r2 has 3 nodes overall
    // (2 for primary + 1 for RR)
    replaceZone(updateParams.getPrimaryCluster().placementInfo, z1.getUuid(), z1r2.getUuid());
    updateParams.userAZSelected = true;
    PlacementInfoUtil.updateUniverseDefinition(
        updateParams, customer.getId(), updateParams.getPrimaryCluster().uuid, EDIT);
    verifyPlacementNodesMap(
        updateParams.getPrimaryCluster().placementInfo, z1r2.getUuid(), 2, z2.getUuid(), 1);

    replaceZone(updateParams.getPrimaryCluster().placementInfo, z2.getUuid(), z2r2.getUuid());
    updateParams.userAZSelected = true;
    // This will lead to exception as we dont have enough nodes in z2r2 (1 in RR)
    String errorMessage =
        assertThrows(
                RuntimeException.class,
                () ->
                    PlacementInfoUtil.updateUniverseDefinition(
                        updateParams,
                        customer.getId(),
                        updateParams.getPrimaryCluster().uuid,
                        EDIT))
            .getMessage();
    assertEquals(
        "Couldn't find 2 node(s) of type "
            + ApiUtils.UTIL_INST_TYPE
            + " in z2 zone (0 free and 1 currently occupied)",
        errorMessage);
  }

  private void replaceZone(PlacementInfo placementInfo, UUID azUuidToRemove, UUID azUuidToAdd) {
    AtomicInteger numNodes = new AtomicInteger();
    placementInfo
        .azStream()
        .filter(az -> az.uuid.equals(azUuidToRemove))
        .forEach(
            az -> {
              numNodes.set(az.numNodesInAZ);
              az.numNodesInAZ = 0;
            });
    PlacementInfoUtil.removeUnusedPlacementAZs(placementInfo);
    PlacementInfoUtil.addPlacementZone(azUuidToAdd, placementInfo, numNodes.get(), numNodes.get());
  }

  @Test
  public void testRRExpandRF() {
    for (TestData t : testData) {
      Universe universe = t.universe;
      UniverseDefinitionTaskParams udtp = universe.getUniverseDetails();
      UUID rrClusterUUID = UUID.randomUUID();
      udtp.setUniverseUUID(t.univUuid);
      UserIntent rrUserIntent = udtp.getPrimaryCluster().userIntent.clone();
      rrUserIntent.replicationFactor = 1;
      rrUserIntent.numNodes = 1;
      rrUserIntent.regionList = Collections.singletonList(t.az1.getRegion().getUuid());
      udtp.upsertCluster(rrUserIntent, null, null, rrClusterUUID);
      PlacementInfoUtil.updateUniverseDefinition(udtp, t.customer.getId(), rrClusterUUID, CREATE);
      Set<NodeDetails> nodes = udtp.nodeDetailsSet;
      assertEquals(1, PlacementInfoUtil.getTserversToProvision(nodes).size());
      Set<NodeDetails> addedNodes = PlacementInfoUtil.getTserversToProvision(nodes);
      assertEquals(1, addedNodes.size());
      PlacementAZ placementAZ =
          udtp.getClusterByUuid(rrClusterUUID).getOverallPlacement().azStream().findFirst().get();
      assertEquals(t.az1.getUuid(), placementAZ.uuid);
      // Modifying placement and zones, so that we will have not the originally suggested zone.
      addedNodes.forEach(
          node -> {
            node.cloudInfo.az = t.az2.getName();
            node.azUuid = t.az2.getUuid();
            node.state = Live;
          });
      placementAZ.uuid = t.az2.getUuid();
      t.universe.setUniverseDetails(udtp);
      t.universe.save();

      udtp = t.universe.getUniverseDetails();
      udtp.getClusterByUuid(rrClusterUUID).userIntent.replicationFactor = 2;
      udtp.getClusterByUuid(rrClusterUUID).userIntent.numNodes = 2;
      udtp.getClusterByUuid(rrClusterUUID).userIntent.regionList =
          Arrays.asList(t.az1.getRegion().getUuid(), t.az3.getRegion().getUuid());
      PlacementInfoUtil.updateUniverseDefinition(udtp, t.customer.getId(), rrClusterUUID, EDIT);
      addedNodes = PlacementInfoUtil.getTserversToProvision(udtp.nodeDetailsSet);
      assertEquals(1, addedNodes.size());
      assertEquals(0, PlacementInfoUtil.getTserversToBeRemoved(udtp.nodeDetailsSet).size());
      assertEquals(t.az3.getUuid(), addedNodes.iterator().next().getAzUuid());
    }
  }

  @Test
  public void testOverridenInstanceType() {
    Customer customer =
        ModelFactory.testCustomer("customer", String.format("Test Customer %s", "customer"));
    Provider provider = ModelFactory.newProvider(customer, aws);

    Region region = getOrCreate(provider, "r1");
    AvailabilityZone z1 = AvailabilityZone.createOrThrow(region, "z1", "z1", "subnet-1");
    AvailabilityZone z2 = AvailabilityZone.createOrThrow(region, "z2", "z2", "subnet-2");
    AvailabilityZone z3 = AvailabilityZone.createOrThrow(region, "z3", "z3", "subnet-3");
    UserIntent userIntent = new UserIntent();
    userIntent.universeName = "aaa";
    userIntent.replicationFactor = 3;
    userIntent.numNodes = 3;
    userIntent.regionList = Collections.singletonList(region.getUuid());

    // Here we use overrides so should work for old-fashion style.
    TestUtils.intentProviderInitializer(userIntent, provider.getUuid())
        .setInstanceType(ApiUtils.UTIL_INST_TYPE)
        .setProviderType(provider.getCloudCode())
        .setAccessCode("akc");

    UniverseDefinitionTaskParams.UserIntentOverrides userIntentOverrides =
        new UniverseDefinitionTaskParams.UserIntentOverrides();
    UniverseDefinitionTaskParams.AZOverrides azOverrides =
        new UniverseDefinitionTaskParams.AZOverrides();
    azOverrides.setInstanceType("m4.maximum");
    userIntentOverrides.setAzOverrides(Collections.singletonMap(z1.getUuid(), azOverrides));
    userIntent.setUserIntentOverrides(userIntentOverrides);
    userIntent.ybSoftwareVersion = "0.0.1";
    userIntent.preferredRegion = null;

    UniverseDefinitionTaskParams params = new UniverseDefinitionTaskParams();
    params.upsertPrimaryCluster(userIntent, null, null);
    params.currentClusterType = ClusterType.PRIMARY;
    PlacementInfoUtil.updateUniverseDefinition(
        params, customer.getId(), params.getPrimaryCluster().uuid, CREATE);
    Map<UUID, Integer> azUuidToNumNodes =
        PlacementInfoUtil.getAzUuidToNumNodes(params.nodeDetailsSet);
    assertTrue(azUuidToNumNodes.containsKey(z1.getUuid()));
    params.nodeDetailsSet.forEach(
        node -> {
          if (node.getAzUuid().equals(z1.getUuid())) {
            assertEquals(azOverrides.getInstanceType(), node.cloudInfo.instance_type);
          } else {
            assertEquals(ApiUtils.UTIL_INST_TYPE, node.cloudInfo.instance_type);
          }
        });
  }

  @Test
  public void testEditWithStopped() {
    Customer customer = ModelFactory.testCustomer("Test Customer");
    Provider provider = ModelFactory.newProvider(customer, aws);

    Universe existing = createFromConfig(provider, "Existing", "r1-az1-1-1;r1-az2-1-1;r1-az3-1-1");

    AtomicReference<UUID> azUUID = new AtomicReference<>();
    existing =
        Universe.saveDetails(
            existing.getUniverseUUID(),
            u -> {
              UniverseDefinitionTaskParams details = u.getUniverseDetails();
              NodeDetails node = details.nodeDetailsSet.iterator().next();
              node.state = Stopped;
              azUUID.set(node.azUuid);
              u.setUniverseDetails(details);
            });

    UniverseDefinitionTaskParams params = new UniverseDefinitionTaskParams();
    params.setUniverseUUID(existing.getUniverseUUID());
    params.currentClusterType = ClusterType.PRIMARY;
    params.clusters = existing.getUniverseDetails().clusters;
    params.nodeDetailsSet = existing.getUniverseDetails().nodeDetailsSet;
    params.userAZSelected = false;

    PlacementInfoUtil.updateUniverseDefinition(
        params, customer.getId(), params.getPrimaryCluster().uuid, EDIT);

    assertEquals(Collections.emptySet(), params.updateOptions);

    params
        .getPrimaryCluster()
        .placementInfo
        .azStream()
        .filter(az -> az.uuid.equals(azUUID.get()))
        .forEach(az -> az.numNodesInAZ++);
    params.userAZSelected = true;

    PlacementInfoUtil.updateUniverseDefinition(
        params, customer.getId(), params.getPrimaryCluster().uuid, EDIT);

    Map<UUID, Integer> azUuidToNumNodes =
        PlacementInfoUtil.getAzUuidToNumNodes(params.nodeDetailsSet);
    assertEquals(2, azUuidToNumNodes.get(azUUID.get()).intValue());
  }

  @Test
  public void testModifyDeviceAndRevert() {
    setupAndApplyActions(
        "r1-z1r1-1-1;r1-z2r1-1-1;r1-z3r1-1-1",
        u -> {
          TestUtils.updateDeviceInfo(
              u.getUniverseDetails().getPrimaryCluster().userIntent,
              UniverseTaskBase.ServerType.TSERVER,
              deviceInfo -> deviceInfo.numVolumes = 2);
        },
        Collections.emptyMap(),
        Collections.emptyList(),
        Arrays.asList(
            new Pair(UserAction.CHANGE_DEVICE_DETAILS, 1), // inc volume size
            new Pair(UserAction.CHANGE_DEVICE_DETAILS, 3), // inc num volumes
            new Pair(UserAction.CHANGE_DEVICE_DETAILS, 2), // dec num volumes
            new Pair(UserAction.CHANGE_DEVICE_DETAILS, 0) // dec volume size
            ),
        (idx, params) -> {
          switch (idx) {
            case 0:
              assertEquals(
                  Set.of(SMART_RESIZE_NON_RESTART, FULL_MOVE),
                  UniverseCRUDHandler.getUpdateOptions(params, EDIT));
              assertEquals(6, params.nodeDetailsSet.size());
              break;
            case 1:
              assertEquals(
                  Collections.singleton(FULL_MOVE),
                  UniverseCRUDHandler.getUpdateOptions(params, EDIT));
              assertEquals(6, params.nodeDetailsSet.size());
              break;
            case 2:
              // Same as 0 (we reverted prev change)
              assertEquals(
                  Set.of(SMART_RESIZE_NON_RESTART, FULL_MOVE),
                  UniverseCRUDHandler.getUpdateOptions(params, EDIT));
              assertEquals(6, params.nodeDetailsSet.size());
              break;
            case 3:
              assertEquals(
                  Collections.emptySet(), UniverseCRUDHandler.getUpdateOptions(params, EDIT));
              // No changes in nodes.
              assertEquals(3, params.nodeDetailsSet.size());
              break;
          }
        });
  }

  @Test
  public void testConfigureModifyPlacementAndDevice() {
    setupAndApplyActions(
        "r1-z1r1-1-1;r1-z2r1-1-1;r1-z3r1-1-1",
        null,
        Collections.emptyMap(),
        Collections.emptyList(),
        Arrays.asList(
            new Pair(UserAction.MODIFY_AZ_COUNT, 1),
            new Pair(UserAction.CHANGE_DEVICE_DETAILS, 1) // inc volume size
            ),
        (idx, params) -> {
          switch (idx) {
            case 0:
              assertEquals(Set.of(UPDATE), UniverseCRUDHandler.getUpdateOptions(params, EDIT));
              // 1 new nodes (ToBeAdded), 3 old nodes (Live).
              assertEquals(4, params.nodeDetailsSet.size());
              break;
            case 1:
              assertEquals(Set.of(FULL_MOVE), UniverseCRUDHandler.getUpdateOptions(params, EDIT));
              // 4 new nodes (ToBeAdded), 3 old nodes (ToBeRemoved).
              assertEquals(7, params.nodeDetailsSet.size());
              break;
          }
        });
  }

  @Test
  public void testDedicatedModifyInstanceType() {
    // 4 tservers and 3 masters.
    setupAndApplyActions(
        "r1-z1r1-2-1;r1-z2r1-1-1;r1-z3r1-1-1",
        u -> {
          ApiUtils.mockUniverseUpdaterSetDedicated().run(u);
          //          u.getUniverseDetails().getPrimaryCluster().userIntent.masterInstanceType =
          //              u.getUniverseDetails().getPrimaryCluster().userIntent.instanceType;
          //          u.getUniverseDetails().getPrimaryCluster().userIntent.masterDeviceInfo =
          //              u.getUniverseDetails().getPrimaryCluster().userIntent.deviceInfo.clone();
        },
        Collections.emptyMap(),
        Collections.singletonList("c5.2xlarge"),
        Arrays.asList(
            new Pair(UserAction.CHANGE_DEVICE_DETAILS, 1), // Inc volume size.
            new Pair(UserAction.CHANGE_MASTER_DEVICE_DETAILS, 1), // Inc volume size.
            new Pair(UserAction.CHANGE_MASTER_INSTANCE_TYPE, 0),
            new Pair(UserAction.CHANGE_INSTANCE_TYPE, 0),
            new Pair(UserAction.CHANGE_DEVICE_DETAILS, 3) // Inc num of volumes.
            ),
        (idx, params) -> {
          switch (idx) {
            case 0:
              assertEquals(
                  Set.of(SMART_RESIZE_NON_RESTART, UPDATE),
                  UniverseCRUDHandler.getUpdateOptions(params, EDIT));
              // 4 old tserver 4 new tserver 3 old masters.
              assertEquals(11, params.nodeDetailsSet.size());
              break;
            case 1:
              assertEquals(
                  Set.of(SMART_RESIZE_NON_RESTART, FULL_MOVE),
                  UniverseCRUDHandler.getUpdateOptions(params, EDIT));
              // All 7 nodes are removed and 7 new are added.
              assertEquals(14, params.nodeDetailsSet.size());
              break;
            case 2:
              assertEquals(
                  Set.of(SMART_RESIZE, FULL_MOVE),
                  UniverseCRUDHandler.getUpdateOptions(params, EDIT));
              // All 7 nodes are removed and 7 new are added.
              assertEquals(14, params.nodeDetailsSet.size());
              break;
            case 3:
              assertEquals(
                  Set.of(SMART_RESIZE, FULL_MOVE),
                  UniverseCRUDHandler.getUpdateOptions(params, EDIT));
              // All 7 nodes are removed and 7 new are added.
              assertEquals(14, params.nodeDetailsSet.size());
              break;
            case 4:
              assertEquals(Set.of(FULL_MOVE), UniverseCRUDHandler.getUpdateOptions(params, EDIT));
              // All 7 nodes are removed and 7 new are added.
              assertEquals(14, params.nodeDetailsSet.size());
              break;
          }
        });
  }

  @Test
  public void testConfigureModifyCommPorts() {
    setupAndApplyActions(
        "r1-z1r1-1-1;r1-z2r1-1-1;r1-z3r1-1-1",
        null,
        Collections.emptyMap(),
        Collections.emptyList(),
        Arrays.asList(
            new Pair(UserAction.MODIFY_COMMUNICATION_PORTS, 0), // -> 7001
            new Pair(UserAction.MODIFY_AZ_COUNT, 1), // inc az
            new Pair(UserAction.MODIFY_COMMUNICATION_PORTS, 1) // port -> 7000
            ),
        (idx, params) -> {
          switch (idx) {
            case 0:
              assertEquals(Set.of(FULL_MOVE), UniverseCRUDHandler.getUpdateOptions(params, EDIT));
              assertEquals(6, params.nodeDetailsSet.size());
              break;
            case 1:
              assertEquals(Set.of(FULL_MOVE), UniverseCRUDHandler.getUpdateOptions(params, EDIT));
              // full move + one more node
              assertEquals(7, params.nodeDetailsSet.size());
              break;
            case 2:
              assertEquals(Set.of(UPDATE), UniverseCRUDHandler.getUpdateOptions(params, EDIT));
              // one more added node
              assertEquals(4, params.nodeDetailsSet.size());
              break;
          }
        });
  }

  @Test
  public void testConfigureModifyImageBundleUUID() {
    setupAndApplyActions(
        "r1-z1r1-1-1;r1-z2r1-1-1;r1-z3r1-1-1",
        null,
        Collections.emptyMap(),
        Collections.emptyList(),
        Arrays.asList(
            new Pair(UserAction.MODIFY_IMAGE_BUNDLE_UUID, 0), // -> new ib
            new Pair(UserAction.MODIFY_AZ_COUNT, 1), // inc az
            new Pair(UserAction.MODIFY_IMAGE_BUNDLE_UUID, 1) // -> old ib
            ),
        (idx, params) -> {
          switch (idx) {
            case 0:
              assertEquals(Set.of(FULL_MOVE), UniverseCRUDHandler.getUpdateOptions(params, EDIT));
              assertEquals(6, params.nodeDetailsSet.size());
              break;
            case 1:
              assertEquals(Set.of(FULL_MOVE), UniverseCRUDHandler.getUpdateOptions(params, EDIT));
              // full move + one more node
              assertEquals(7, params.nodeDetailsSet.size());
              break;
            case 2:
              assertEquals(Set.of(UPDATE), UniverseCRUDHandler.getUpdateOptions(params, EDIT));
              // one more added node
              assertEquals(4, params.nodeDetailsSet.size());
              break;
          }
        });
  }

  private static UniverseCRUDHandler.UpdateOptionsState getUpdateOptionsState(
      UniverseDefinitionTaskParams params) {
    return UniverseCRUDHandler.getUpdateOptions(
        params,
        EDIT,
        params.getPrimaryCluster(),
        Universe.getOrBadRequest(params.getUniverseUUID()));
  }

  @Test
  public void testUpdateOptionsNoRestrictionsForDeviceChange() {
    setupAndApplyActions(
        "r1-z1r1-1-1;r1-z2r1-1-1;r1-z3r1-1-1",
        null,
        Collections.emptyMap(),
        Collections.emptyList(),
        // inc volume size
        Collections.singletonList(new Pair(UserAction.CHANGE_DEVICE_DETAILS, 1)),
        (idx, params) -> {
          UniverseCRUDHandler.UpdateOptionsState state = getUpdateOptionsState(params);
          assertEquals(Set.of(SMART_RESIZE_NON_RESTART, FULL_MOVE), state.getUpdateOptions());
          assertEquals(Collections.emptySet(), state.getResizeRestrictions());
        });
  }

  @Test
  public void testUpdateOptionsResizeRestrictions() {
    setupAndApplyActions(
        "r1-z1r1-1-1;r1-z2r1-1-1;r1-z3r1-1-1",
        u ->
            TestUtils.updateDeviceInfo(
                u.getUniverseDetails().getPrimaryCluster().userIntent,
                UniverseTaskBase.ServerType.TSERVER,
                deviceInfo -> deviceInfo.numVolumes = 2),
        Collections.emptyMap(),
        Collections.emptyList(),
        // inc num volumes
        Collections.singletonList(new Pair(UserAction.CHANGE_DEVICE_DETAILS, 3)),
        (idx, params) -> {
          UniverseCRUDHandler.UpdateOptionsState state = getUpdateOptionsState(params);
          assertEquals(Set.of(FULL_MOVE), state.getUpdateOptions());
          assertFalse(state.getResizeRestrictions().isEmpty());
        });
  }

  @Test(expected = UnsupportedOperationException.class)
  public void testConfigureChangeRFAndOther() {
    setupAndApplyActions(
        "r1-z1r1-1-1;r1-z2r1-1-1;r1-z3r1-1-1",
        null,
        Collections.emptyMap(),
        Collections.emptyList(),
        Arrays.asList(
            new Pair(UserAction.UPD_RF, 0), // inc RF
            new Pair(UserAction.MODIFY_AZ_COUNT, 1), // inc az
            new Pair(UserAction.MODIFY_COMMUNICATION_PORTS, 1) // port -> 7000
            ),
        (idx, params) -> {
          switch (idx) {
            case 0:
              assertEquals(Set.of(UPDATE), UniverseCRUDHandler.getUpdateOptions(params, EDIT));
              assertEquals(5, params.getPrimaryCluster().userIntent.replicationFactor);
              assertEquals(5, params.nodeDetailsSet.size());
              break;
            case 1:
              assertEquals(Set.of(UPDATE), UniverseCRUDHandler.getUpdateOptions(params, EDIT));
              // One more node
              assertEquals(6, params.nodeDetailsSet.size());
              break;
          }
        });
  }

  @Test
  public void testConfigureChangeRFAndAssignPublicIP() {
    Customer customer =
        ModelFactory.testCustomer("customer", String.format("Test Customer %s", "customer"));
    Provider provider = ModelFactory.newProvider(customer, aws);
    Universe existing =
        createFromConfig(provider, "Existing", "r1-z1r1-1-1;r1-z2r1-1-1;r1-z3r1-1-1");

    UniverseDefinitionTaskParams params = new UniverseDefinitionTaskParams();
    params.setUniverseUUID(existing.getUniverseUUID());
    params.currentClusterType = ClusterType.PRIMARY;
    params.clusters = existing.getUniverseDetails().clusters;
    params.nodeDetailsSet = existing.getUniverseDetails().nodeDetailsSet;
    UserIntent userIntent = params.getPrimaryCluster().userIntent;
    userIntent.replicationFactor = 5;
    userIntent.numNodes = 5;
    userIntent.assignPublicIP = !userIntent.assignPublicIP;

    UnsupportedOperationException ex =
        assertThrows(
            UnsupportedOperationException.class,
            () ->
                PlacementInfoUtil.updateUniverseDefinition(
                    params, customer.getId(), params.getPrimaryCluster().uuid, EDIT));
    assertEquals(
        "Cannot change anything but placement if replication factor is altered.", ex.getMessage());
  }

  @Test
  public void testChangeReplicasNum() {
    Customer customer =
        ModelFactory.testCustomer("customer", String.format("Test Customer %s", "customer"));
    Provider provider = ModelFactory.newProvider(customer, aws);

    Universe existing =
        createFromConfig(provider, "Existing", "r1-z1r1-3-2;r1-z2r1-2-2;r1-z3r1-2-1");

    UniverseDefinitionTaskParams params = new UniverseDefinitionTaskParams();
    params.setUniverseUUID(existing.getUniverseUUID());
    params.currentClusterType = ClusterType.PRIMARY;
    params.clusters = existing.getUniverseDetails().clusters;
    params.nodeDetailsSet = existing.getUniverseDetails().nodeDetailsSet;
    params
        .getPrimaryCluster()
        .placementInfo
        .azStream()
        .forEach(
            az -> {
              if (az.name.equals("z1r1")) {
                az.replicationFactor = 3;
              } else {
                az.replicationFactor = 1;
              }
            });
    PlacementInfoUtil.updateUniverseDefinition(
        params, customer.getId(), params.getPrimaryCluster().uuid, EDIT);
    Set<UniverseDefinitionTaskParams.UpdateOptions> updateOptions =
        UniverseCRUDHandler.getUpdateOptions(params, EDIT);
    assertEquals(Collections.singleton(UPDATE), updateOptions);
    // Verifying RF is unchanged.
    params
        .getPrimaryCluster()
        .placementInfo
        .azStream()
        .forEach(
            az -> {
              if (az.name.equals("z1r1")) {
                assertEquals(3, az.replicationFactor);
              } else {
                assertEquals(1, az.replicationFactor);
              }
            });
    // RF for z2r1 is 3 which exceeds the number of nodes, so we will rearrange replicas.
    params
        .getPrimaryCluster()
        .placementInfo
        .azStream()
        .forEach(
            az -> {
              if (az.name.equals("z2r1")) {
                az.replicationFactor = 3;
              } else {
                az.replicationFactor = 1;
              }
            });
    // Now as RFs is incorrect, RF distribution will be rolled back to the original.
    PlacementInfoUtil.updateUniverseDefinition(
        params, customer.getId(), params.getPrimaryCluster().uuid, EDIT);
    List<Integer> replicas =
        params
            .getPrimaryCluster()
            .placementInfo
            .azStream()
            .map(az -> az.replicationFactor)
            .sorted()
            .collect(Collectors.toList());
    assertEquals(Arrays.asList(1, 2, 2), replicas);
    updateOptions = UniverseCRUDHandler.getUpdateOptions(params, EDIT);
    assertEquals(Collections.emptySet(), updateOptions);
  }

  @Test
  public void testChaosConfigureEdit() {
    Customer customer =
        ModelFactory.testCustomer("customer", String.format("Test Customer %s", "customer"));
    Provider provider = ModelFactory.newProvider(customer, aws);

    Universe existing =
        createFromConfig(provider, "Existing", "r1-z1r1-1-1;r1-z2r1-1-1;r1-z3r1-1-1");
    existing =
        Universe.saveDetails(
            existing.getUniverseUUID(),
            u -> {
              UniverseDefinitionTaskParams details = u.getUniverseDetails();
              TestUtils.updateDeviceInfo(
                  u.getUniverseDetails().getPrimaryCluster().userIntent,
                  UniverseTaskBase.ServerType.TSERVER,
                  deviceInfo -> {
                    deviceInfo.storageType = PublicCloudConstants.StorageType.GP3;
                    deviceInfo.throughput = 500;
                    deviceInfo.diskIops = 5000;
                  });
              u.setUniverseDetails(details);
            });

    Region r1 = getOrCreate(provider, "r1");
    AvailabilityZone z1r1 = AvailabilityZone.getByCode(provider, "z1r1");
    AvailabilityZone z2r1 = AvailabilityZone.getByCode(provider, "z2r1");
    AvailabilityZone z3r1 = AvailabilityZone.getByCode(provider, "z3r1");
    AvailabilityZone z4r1 = AvailabilityZone.createOrThrow(r1, "z4r1", "z4r1", "subnet-4");

    Region r2 = getOrCreate(provider, "r2");
    AvailabilityZone z1r2 = AvailabilityZone.createOrThrow(r2, "z1r2", "z1r2", "subnet-1");
    AvailabilityZone z2r2 = AvailabilityZone.createOrThrow(r2, "z2r2", "z2r2", "subnet-2");

    Region r3 = getOrCreate(provider, "r3");
    AvailabilityZone z1r3 = AvailabilityZone.createOrThrow(r3, "z1r3", "z1r3", "subnet-1");

    List<String> allInstanceTypes = new ArrayList<>();
    allInstanceTypes.add(
        existing
            .getUniverseDetails()
            .getPrimaryCluster()
            .userIntent
            .getBaseInstanceType(provider.getUuid()));
    InstanceType.upsert(
        provider.getUuid(), "c3.xlarge", 10, 5.5, new InstanceType.InstanceTypeDetails());
    InstanceType.upsert(
        provider.getUuid(), "c4.xlarge", 10, 5.5, new InstanceType.InstanceTypeDetails());
    allInstanceTypes.add("c3.xlarge");
    allInstanceTypes.add("c4.xlarge");

    int seed = new Random().nextInt();
    log.debug("Random seed is {}", seed);
    Random random = new Random(seed);
    int maxInStack = 5;
    // Applying random actions to
    for (int totalCases = 0; totalCases < 1000; totalCases++) {
      log.debug("Starting new case");
      existing = Universe.getOrBadRequest(existing.getUniverseUUID());
      UniverseDefinitionTaskParams params = new UniverseDefinitionTaskParams();
      params.setUniverseUUID(existing.getUniverseUUID());
      params.currentClusterType = ClusterType.PRIMARY;
      params.clusters = existing.getUniverseDetails().clusters;
      params.nodeDetailsSet = existing.getUniverseDetails().nodeDetailsSet;
      Cluster cluster = params.getPrimaryCluster();

      List<Pair<UserAction, String>> stack = new ArrayList<>();
      for (int i = 0; i < maxInStack; i++) {
        int tries = 0;

        while (tries++ < 30) {
          List<UserAction> userActions;
          if (existing.getUniverseDetails().getPrimaryCluster().userIntent.dedicatedNodes) {
            userActions = Arrays.asList(UserAction.values());
          } else {
            userActions =
                Arrays.stream(UserAction.values())
                    .filter(ua -> ua.forDedicated == false)
                    .collect(Collectors.toList());
          }
          // Currently we allow changing RF only with placement changes.
          userActions.remove(UserAction.UPD_RF);
          UserAction chaosAction = userActions.get(random.nextInt(userActions.size()));
          int var = random.nextInt(20);

          String applied =
              applyAction(
                  chaosAction,
                  var,
                  params,
                  cluster,
                  Arrays.asList(z1r1, z2r1, z3r1, z4r1, z1r2, z2r2, z1r3),
                  Arrays.asList(r1, r2, r3),
                  allInstanceTypes);
          if (applied != null) {
            log.debug("Applied {}:{}", chaosAction, applied);
            stack.add(new Pair(chaosAction, applied));
            String stackVals =
                stack.stream()
                    .map(s -> s.getFirst().name() + ":" + s.getSecond())
                    .collect(Collectors.joining(","));
            try {
              PlacementInfoUtil.updateUniverseDefinition(
                  params, customer.getId(), cluster.uuid, EDIT);
            } catch (Exception e) {
              throw new AssertionError(
                  "Seed " + seed + ". Failed during call, cur config " + stackVals, e);
            }
            try {
              verifyConfigureResult(params);
            } catch (AssertionError ae) {
              throw new AssertionError("Seed " + seed + ". Failed with config " + stackVals, ae);
            }
            break;
          }
        }
      }
    }
  }

  private void setupAndApplyActions(
      String universeConfiguration,
      Consumer<Universe> mutator,
      Map<String, List<String>> additionalRegions,
      Collection<String> additionalInstanceTypes,
      List<Pair<UserAction, Integer>> steps,
      BiConsumer<Integer, UniverseDefinitionTaskParams> verification) {
    Customer customer =
        ModelFactory.testCustomer("customer", String.format("Test Customer %s", "customer"));
    Provider provider = ModelFactory.newProvider(customer, aws);

    Universe existing = createFromConfig(provider, "Existing", universeConfiguration);

    existing =
        Universe.saveDetails(
            existing.getUniverseUUID(),
            u -> {
              UniverseDefinitionTaskParams details = u.getUniverseDetails();
              TestUtils.existingProviderInitializer(
                      u.getUniverseDetails().getPrimaryCluster().userIntent)
                  .updateDeviceInfo(
                      deviceInfo -> {
                        deviceInfo.storageType = PublicCloudConstants.StorageType.GP3;
                        deviceInfo.throughput = 500;
                        deviceInfo.diskIops = 5000;
                      })
                  .setImageBundleUUID(DEFAULT_IMAGE_BUNDLE_UUID);
              details.communicationPorts.masterHttpPort = 7000;
              u.setUniverseDetails(details);
              if (mutator != null) {
                mutator.accept(u);
              }
            });

    List<AvailabilityZone> allZones = new ArrayList<>();
    Map<UUID, Region> allRegionsMap = new HashMap<>();
    existing
        .getUniverseDetails()
        .getPrimaryCluster()
        .placementInfo
        .azStream()
        .forEach(
            az -> {
              AvailabilityZone zone = AvailabilityZone.getOrBadRequest(az.uuid);
              allZones.add(zone);
              allRegionsMap.put(zone.getRegion().getUuid(), zone.getRegion());
            });
    for (String regionCode : additionalRegions.keySet()) {
      Region reg = getOrCreate(provider, regionCode);
      allRegionsMap.put(reg.getUuid(), reg);
      for (String azCode : additionalRegions.get(regionCode)) {
        AvailabilityZone az =
            AvailabilityZone.createOrThrow(reg, azCode, azCode, "subnet-" + azCode);
        allZones.add(az);
      }
    }
    Set<String> instanceTypes = new HashSet<>();
    instanceTypes.add(
        existing
            .getUniverseDetails()
            .getPrimaryCluster()
            .userIntent
            .getBaseInstanceType(provider.getUuid()));
    for (String instanceType : additionalInstanceTypes) {
      InstanceType.upsert(
          provider.getUuid(), instanceType, 10, 5.5, new InstanceType.InstanceTypeDetails());
      instanceTypes.add(instanceType);
    }

    boolean originalOrder = true;
    for (Map<Integer, Pair<UserAction, Integer>> permutation : possiblePermutations(steps)) {
      // Reset universe
      existing = Universe.getOrBadRequest(existing.getUniverseUUID());

      UniverseDefinitionTaskParams params = new UniverseDefinitionTaskParams();
      params.setUniverseUUID(existing.getUniverseUUID());
      params.currentClusterType = ClusterType.PRIMARY;
      params.clusters = existing.getUniverseDetails().clusters;
      params.nodeDetailsSet = existing.getUniverseDetails().nodeDetailsSet;
      StringBuilder sb = new StringBuilder();
      int stepNum = 0;
      for (Pair<UserAction, Integer> step : permutation.values()) {
        String res =
            applyAction(
                step.getFirst(),
                step.getSecond(),
                params,
                params.getPrimaryCluster(),
                allZones,
                allRegionsMap.values(),
                instanceTypes);
        if (res == null) {
          throw new IllegalArgumentException(
              "Failed to apply action " + step + " already applied (" + sb + ")");
        }
        PlacementInfoUtil.updateUniverseDefinition(
            params, customer.getId(), params.getPrimaryCluster().uuid, EDIT);
        verifyConfigureResult(params);
        sb.append("Applied: " + step.getFirst() + ":" + res).append(",");
        // Verify only for original order.
        if (originalOrder && stepNum < steps.size() - 1) {
          verification.accept(stepNum, params);
        }
        stepNum++;
      }
      log.debug("Applied these steps: {}", sb.toString());
      log.debug("Result is {} {}", params.getPrimaryCluster().placementInfo, params.nodeDetailsSet);
      log.debug("Update options are {}", UniverseCRUDHandler.getUpdateOptions(params, EDIT));
      // Verify that for all permutations we still have the same result.
      verification.accept(stepNum - 1, params);
      originalOrder = false;
    }
  }

  private void verifyConfigureResult(UniverseDefinitionTaskParams params) {
    Universe universe = Universe.getOrBadRequest(params.getUniverseUUID());
    Cluster oldCluster = universe.getUniverseDetails().getPrimaryCluster();
    Cluster cluster = params.getPrimaryCluster();

    boolean placementIsSame =
        PlacementInfoUtil.isSamePlacement(oldCluster.placementInfo, cluster.placementInfo);
    boolean rfTheSame =
        cluster.userIntent.replicationFactor == oldCluster.userIntent.replicationFactor;
    UUID providerUUID = cluster.userIntent.maybeGetSingleProviderUUID().get();
    boolean instanceTypesUnchanged =
        Objects.equals(
                oldCluster.userIntent.getBaseInstanceType(providerUUID),
                cluster.userIntent.getBaseInstanceType(providerUUID))
            && Objects.equals(
                oldCluster.userIntent.getBaseInstanceType(
                    providerUUID, UniverseTaskBase.ServerType.MASTER),
                cluster.userIntent.getBaseInstanceType(
                    providerUUID, UniverseTaskBase.ServerType.MASTER));
    boolean devicesUnchanged =
        Objects.equals(
                oldCluster.userIntent.getBaseDeviceInfo(providerUUID),
                cluster.userIntent.getBaseDeviceInfo(providerUUID))
            && Objects.equals(
                oldCluster.userIntent.getBaseDeviceInfo(
                    providerUUID, UniverseTaskBase.ServerType.MASTER),
                cluster.userIntent.getBaseDeviceInfo(
                    providerUUID, UniverseTaskBase.ServerType.MASTER));

    List<NodeDetails> toBeRemoved =
        params.nodeDetailsSet.stream()
            .filter(n -> n.state == ToBeRemoved)
            .collect(Collectors.toList());
    List<NodeDetails> liveOrAdded =
        params.nodeDetailsSet.stream()
            .filter(n -> n.state != ToBeRemoved)
            .collect(Collectors.toList());

    assertEquals(getExpectedNumberOfNodes(cluster), liveOrAdded.size());

    Set<String> oldNodes =
        universe.getNodes().stream().map(n -> n.nodeName).collect(Collectors.toSet());
    Set<String> currentNonNewNodes =
        params.nodeDetailsSet.stream()
            .map(n -> n.nodeName)
            .filter(name -> name != null)
            .collect(Collectors.toSet());

    // Verify that no nodes are absent
    assertEquals(oldNodes, currentNonNewNodes);

    int totatReplicationFactor =
        cluster.placementInfo.azStream().mapToInt(az -> az.replicationFactor).sum();

    Set<UUID> curAZs = cluster.placementInfo.getAllAZUUIDs();
    if (curAZs.size() == 2 && cluster.userIntent.replicationFactor == 3) {
      // Special case. Both variants are possible.
      assertTrue(totatReplicationFactor == 2 || totatReplicationFactor == 3);
    } else {
      assertEquals(cluster.userIntent.replicationFactor, totatReplicationFactor);
    }

    Set<UniverseDefinitionTaskParams.UpdateOptions> updateOptions =
        UniverseCRUDHandler.getUpdateOptions(params, EDIT);
    Function<NodeDetails, Provider> providerGetter = Util.getProviderGetter(params);
    for (NodeDetails nodeDetails : toBeRemoved) {
      boolean absentInPlacement = !curAZs.contains(nodeDetails.azUuid);

      DeviceInfo oldDevice = oldCluster.userIntent.evaluateDeviceInfoForNode(nodeDetails);
      DeviceInfo newDevice = cluster.userIntent.evaluateDeviceInfoForNode(nodeDetails);
      boolean sameDevice = oldDevice.equals(newDevice);

      String oldInstanceType = oldCluster.userIntent.getInstanceTypeForNode(nodeDetails);
      String newInstanceType = cluster.userIntent.getInstanceTypeForNode(nodeDetails);
      boolean sameInstanceType = oldInstanceType.equals(newInstanceType);
      boolean instanceConfChanges =
          UniverseCRUDHandler.isAwsArnChanged(
                  cluster, oldCluster, providerGetter.apply(nodeDetails))
              || UniverseCRUDHandler.areCommunicationPortsChanged(params, universe)
              || oldCluster.userIntent.assignPublicIP != cluster.userIntent.assignPublicIP
              || !Objects.equals(
                  oldCluster.userIntent.imageBundleUUID, cluster.userIntent.imageBundleUUID);

      String recap =
          String.format(
              "absentInPlacement %s, sameInstanceType %s, sameDevice %s, instanceConfChanges %s",
              absentInPlacement, sameInstanceType, sameDevice, instanceConfChanges);

      // Should be either removed from placement or modified something related to instance.
      // For instance change we do remove nodes but update option will return SMART_RESIZE.
      assertTrue(
          "Assert " + nodeDetails.nodeName + " removal reason (" + recap + ")",
          absentInPlacement || !sameInstanceType || !sameDevice || instanceConfChanges);
    }

    String overall =
        String.format(
            "Placement the same %s, rf the same %s, device unchanged %s, instance type unchanged"
                + " %s",
            placementIsSame, rfTheSame, devicesUnchanged, instanceTypesUnchanged);

    if (updateOptions.isEmpty()) {
      assertTrue(
          "Verify no changes if no update options: " + overall,
          placementIsSame && rfTheSame && instanceTypesUnchanged && devicesUnchanged);
    } else if (updateOptions.contains(UniverseDefinitionTaskParams.UpdateOptions.SMART_RESIZE)) {
      assertTrue(
          "Assert smart resize: " + overall,
          placementIsSame && rfTheSame && !instanceTypesUnchanged);
    } else if (updateOptions.contains(SMART_RESIZE_NON_RESTART)) {
      assertTrue(
          "Assert smart resize non-restart: " + overall,
          placementIsSame && rfTheSame && instanceTypesUnchanged && !devicesUnchanged);
    } else if (updateOptions.contains(UniverseDefinitionTaskParams.UpdateOptions.FULL_MOVE)) {
      assertEquals(
          "Assert all nodes removed if full move",
          getExpectedNumberOfNodes(oldCluster),
          toBeRemoved.size());
    }
  }

  private int getExpectedNumberOfNodes(Cluster cluster) {
    return cluster.userIntent.dedicatedNodes
        ? cluster.userIntent.numNodes + cluster.userIntent.replicationFactor
        : cluster.userIntent.numNodes;
  }

  @Test
  public void testChangeEphemeralDevice() {
    Customer customer = ModelFactory.testCustomer("Test Customer");
    Provider provider = ModelFactory.newProvider(customer, aws);
    createInstanceType(provider.getUuid(), "i3.instance");
    createInstanceType(provider.getUuid(), "c3.large");

    Universe existing = createFromConfig(provider, "Existing", "r1-az1-1-1;r1-az2-1-1;r1-az3-1-1");
    existing =
        Universe.saveDetails(
            existing.getUniverseUUID(),
            u -> {
              UniverseDefinitionTaskParams details = u.getUniverseDetails();
              UserIntent userIntent = details.getPrimaryCluster().userIntent;
              DeviceInfo deviceInfo = new DeviceInfo();
              deviceInfo.volumeSize = 100;
              deviceInfo.numVolumes = 1;
              deviceInfo.storageClass = "standard";

              TestUtils.existingProviderInitializer(userIntent)
                  .setDeviceInfo(deviceInfo)
                  .setInstanceType("i3.instance");
              u.setUniverseDetails(details);
            });

    UniverseDefinitionTaskParams params = new UniverseDefinitionTaskParams();
    params.setUniverseUUID(existing.getUniverseUUID());
    params.currentClusterType = ClusterType.PRIMARY;
    params.clusters = existing.getUniverseDetails().clusters;
    params.nodeDetailsSet = existing.getUniverseDetails().nodeDetailsSet;
    params.userAZSelected = false;
    TestUtils.updateInstanceType(params.getPrimaryCluster().userIntent, "c3.large");

    PlacementInfoUtil.updateUniverseDefinition(
        params, customer.getId(), params.getPrimaryCluster().uuid, EDIT);

    assertEquals(6, params.nodeDetailsSet.size());
  }

  //  @Test
  //  Right now we don't support decreasing of RF, but our code for VMs can already handle it.
  public void testConfigureNodesDedicatedToggleAndDecreaseRF() {
    Customer customer = ModelFactory.testCustomer("Test Customer");
    Provider provider = ModelFactory.newProvider(customer, CloudType.aws);

    Universe existing = createFromConfig(provider, "Existing", "r1-az1-3-3");

    UniverseDefinitionTaskParams params = new UniverseDefinitionTaskParams();
    params.setUniverseUUID(existing.getUniverseUUID());
    params.currentClusterType = ClusterType.PRIMARY;
    params.clusters = existing.getUniverseDetails().clusters;
    params.getPrimaryCluster().userIntent.dedicatedNodes = true;
    params.nodeDetailsSet = new HashSet<>(existing.getUniverseDetails().nodeDetailsSet);

    PlacementInfoUtil.updateUniverseDefinition(
        params, customer.getId(), params.getPrimaryCluster().uuid, EDIT);

    params.getPrimaryCluster().userIntent.replicationFactor = 1;
    PlacementInfoUtil.updateUniverseDefinition(
        params, customer.getId(), params.getPrimaryCluster().uuid, EDIT);

    AtomicInteger addedMasters = new AtomicInteger();
    AtomicInteger addedTservers = new AtomicInteger();
    AtomicInteger removedTservers = new AtomicInteger();
    AtomicInteger removedMasters = new AtomicInteger();
    AtomicInteger stoppedMasters = new AtomicInteger();

    params.nodeDetailsSet.forEach(
        node -> {
          if (node.state == NodeState.ToBeAdded) {
            if (node.isMaster) {
              addedMasters.incrementAndGet();
            } else {
              removedTservers.incrementAndGet();
            }
          } else if (node.state == ToBeRemoved) {
            if (node.isMaster) {
              removedMasters.incrementAndGet();
            } else {
              removedTservers.incrementAndGet();
            }
          } else {
            if (node.masterState == NodeDetails.MasterState.ToStop) {
              stoppedMasters.incrementAndGet();
            }
          }
        });

    assertEquals(1, addedMasters.get());
    assertEquals(0, addedTservers.get());
    assertEquals(0, removedTservers.get());
    assertEquals(0, removedMasters.get());
    assertEquals(3, stoppedMasters.get());
  }

  //  @Test
  //  Right now we don't support decreasing of RF, but our code for VMs can already handle it.
  public void testDedicatedDecreaseRF() {
    Customer customer = ModelFactory.testCustomer("Test Customer");
    Provider provider = ModelFactory.newProvider(customer, CloudType.aws);

    Universe existing = createFromConfig(provider, "Existing", "r1-az1-3-3");

    UniverseDefinitionTaskParams params = new UniverseDefinitionTaskParams();
    params.setUniverseUUID(existing.getUniverseUUID());
    params.currentClusterType = ClusterType.PRIMARY;
    params.clusters = existing.getUniverseDetails().clusters;
    params.getPrimaryCluster().userIntent.dedicatedNodes = true;
    params.nodeDetailsSet = new HashSet<>(existing.getUniverseDetails().nodeDetailsSet);

    PlacementInfoUtil.updateUniverseDefinition(
        params, customer.getId(), params.getPrimaryCluster().uuid, EDIT);
    existing =
        Universe.saveDetails(
            existing.getUniverseUUID(),
            u -> {
              UniverseDefinitionTaskParams details = u.getUniverseDetails();
              details.nodeDetailsSet = params.nodeDetailsSet;
              details.nodeDetailsSet.forEach(
                  node -> {
                    node.state = Live;
                  });
              details.getPrimaryCluster().userIntent.dedicatedNodes = true;
              u.setUniverseDetails(details);
            });

    assertEquals(6, existing.getNodes().size());

    params.clusters = existing.getUniverseDetails().clusters;
    params.nodeDetailsSet = new HashSet<>(existing.getUniverseDetails().nodeDetailsSet);

    params.getPrimaryCluster().userIntent.replicationFactor = 1;
    PlacementInfoUtil.updateUniverseDefinition(
        params, customer.getId(), params.getPrimaryCluster().uuid, EDIT);

    long removedMasters =
        params.nodeDetailsSet.stream()
            .filter(n -> n.state == ToBeRemoved)
            .peek(
                n -> {
                  assertEquals(n.dedicatedTo, UniverseTaskBase.ServerType.MASTER);
                })
            .count();
    assertEquals(2l, removedMasters);
  }

  @Test
  public void testDedicatedIncreaseRF() {
    Customer customer = ModelFactory.testCustomer("Test Customer");
    Provider provider = ModelFactory.newProvider(customer, CloudType.aws);

    Universe existing = createFromConfig(provider, "Existing", "r1-az1-1-1;r1-az2-1-1;r1-az3-1-1");

    UniverseDefinitionTaskParams params = new UniverseDefinitionTaskParams();
    params.setUniverseUUID(existing.getUniverseUUID());
    params.currentClusterType = ClusterType.PRIMARY;
    params.clusters = existing.getUniverseDetails().clusters;
    params.getPrimaryCluster().userIntent.dedicatedNodes = true;
    params.nodeDetailsSet = new HashSet<>(existing.getUniverseDetails().nodeDetailsSet);

    PlacementInfoUtil.updateUniverseDefinition(
        params, customer.getId(), params.getPrimaryCluster().uuid, EDIT);
    existing =
        Universe.saveDetails(
            existing.getUniverseUUID(),
            u -> {
              UniverseDefinitionTaskParams details = u.getUniverseDetails();
              details.nodeDetailsSet = params.nodeDetailsSet;
              details.nodeDetailsSet.forEach(
                  node -> {
                    node.state = Live;
                  });
              details.getPrimaryCluster().userIntent.dedicatedNodes = true;
              u.setUniverseDetails(details);
            });

    assertEquals(6, existing.getNodes().size());

    params.clusters = existing.getUniverseDetails().clusters;
    params.nodeDetailsSet = new HashSet<>(existing.getUniverseDetails().nodeDetailsSet);

    params.getPrimaryCluster().userIntent.replicationFactor = 5;
    params.getPrimaryCluster().userIntent.numNodes = 5;

    PlacementInfoUtil.updateUniverseDefinition(
        params, customer.getId(), params.getPrimaryCluster().uuid, EDIT);

    AtomicInteger addedTservers = new AtomicInteger();
    AtomicInteger addedMasters = new AtomicInteger();

    params.nodeDetailsSet.stream()
        .filter(n -> n.state == ToBeAdded)
        .forEach(
            n -> {
              if (n.dedicatedTo == UniverseTaskBase.ServerType.MASTER) {
                addedMasters.incrementAndGet();
              } else if (n.dedicatedTo == UniverseTaskBase.ServerType.TSERVER) {
                addedTservers.incrementAndGet();
              }
            });

    assertEquals(2, addedTservers.get());
    assertEquals(2, addedMasters.get());
  }

  @Test
  public void testConfigureUniverseCreatedByNewUI() {
    Customer customer = ModelFactory.testCustomer("Test Customer");
    Provider provider = ModelFactory.newProvider(customer, CloudType.aws);
    Universe existing =
        createFromConfig(provider, "Existing", "r1-az1-1-1;r1-az2-1-1;r1-az3-1-1", true);
    assertNotNull(existing.getUniverseDetails().getPrimaryCluster().getPartitions());
    assertEquals(1, existing.getUniverseDetails().getPrimaryCluster().getPartitions().size());

    UniverseConfigureTaskParams params = new UniverseConfigureTaskParams();
    params.setUniverseUUID(existing.getUniverseUUID());
    params.currentClusterType = ClusterType.PRIMARY;
    params.clusters = existing.getUniverseDetails().clusters;
    params.getPrimaryCluster().userIntent.numNodes += 1;
    params.nodeDetailsSet = new HashSet<>(existing.getUniverseDetails().nodeDetailsSet);
    params.clusterOperation = EDIT;

    // Increasing total num nodes.
    PlacementInfoUtil.updateUniverseDefinition(
        params,
        PlacementInfoUtil.getUniverseForParams(params),
        customer.getId(),
        params.getPrimaryCluster().uuid,
        EDIT,
        false,
        false);

    assertEquals(4, params.nodeDetailsSet.size());
    assertEquals(
        4, PlacementInfoUtil.getNodeCountInPlacement(params.getPrimaryCluster().placementInfo));
    assertTrue(
        PlacementInfoUtil.isSamePlacement(
            params.getPrimaryCluster().placementInfo,
            params.getPrimaryCluster().getPartitions().get(0).getPlacement()));
    assertTrue(
        PlacementInfoUtil.isSamePlacement(
            params.getPrimaryCluster().placementInfo,
            params.getPrimaryCluster().getOverallPlacement()));

    // Increasing num nodes in az.
    params.getPrimaryCluster().placementInfo.azStream().limit(1).forEach(az -> az.numNodesInAZ++);
    params.userAZSelected = true;
    PlacementInfoUtil.updateUniverseDefinition(
        params,
        PlacementInfoUtil.getUniverseForParams(params),
        customer.getId(),
        params.getPrimaryCluster().uuid,
        EDIT,
        false,
        false);

    assertEquals(5, params.nodeDetailsSet.size());
    assertEquals(
        5, PlacementInfoUtil.getNodeCountInPlacement(params.getPrimaryCluster().placementInfo));
    assertTrue(
        PlacementInfoUtil.isSamePlacement(
            params.getPrimaryCluster().placementInfo,
            params.getPrimaryCluster().getPartitions().get(0).getPlacement()));
    assertTrue(
        PlacementInfoUtil.isSamePlacement(
            params.getPrimaryCluster().placementInfo,
            params.getPrimaryCluster().getOverallPlacement()));

    // This will lead to a full move
    TestUtils.updateDeviceInfo(
        params.getPrimaryCluster().userIntent,
        UniverseTaskBase.ServerType.TSERVER,
        deviceInfo -> deviceInfo.numVolumes += 1);

    PlacementInfoUtil.updateUniverseDefinition(
        params,
        PlacementInfoUtil.getUniverseForParams(params),
        customer.getId(),
        params.getPrimaryCluster().uuid,
        EDIT,
        false,
        false);

    Map<NodeState, Integer> counts = new HashMap<>();
    params.nodeDetailsSet.forEach(n -> counts.merge(n.state, 1, Integer::sum));
    assertEquals(Map.of(ToBeRemoved, 3, ToBeAdded, 5), counts);
  }

  @Test
  public void testMergePlacements() {
    assertTrue(PlacementInfoUtil.mergePlacements(null).cloudList.isEmpty());

    UUID cloudUuid = UUID.randomUUID();
    UUID region1Uuid = UUID.randomUUID();
    UUID region2Uuid = UUID.randomUUID();
    UUID az1Uuid = UUID.randomUUID();
    UUID az2Uuid = UUID.randomUUID();
    UUID az3Uuid = UUID.randomUUID();

    PlacementInfo first = placementWithCloud(cloudUuid, "aws", region1Uuid);
    first.cloudList.get(0).defaultRegion = region1Uuid;
    PlacementRegion region1 = first.cloudList.get(0).regionList.get(0);
    region1.lbFQDN = "lb.example.com";
    region1.azList.add(
        placementAz(az1Uuid, "az1", "subnet-1", 1, 2, true, "lb-az1", 1, 2, 3, "subnet-1b"));

    PlacementInfo second = placementWithCloud(cloudUuid, "aws", region2Uuid);
    PlacementRegion region2 = second.cloudList.get(0).regionList.get(0);
    region2.code = "r2";
    region2.name = "region-2";
    region2.azList.add(placementAz(az2Uuid, "az2", "subnet-2", 1, 1, false, null, 2, 4, 5, null));
    PlacementRegion sharedRegion = new PlacementRegion();
    sharedRegion.uuid = region1Uuid;
    sharedRegion.code = region1.code;
    sharedRegion.name = region1.name;
    sharedRegion.azList.add(
        placementAz(az3Uuid, "az3", "subnet-3", 2, 3, false, null, 3, 6, 7, null));

    second.cloudList.get(0).regionList.add(sharedRegion);

    PlacementInfo merged = PlacementInfoUtil.mergePlacements(Arrays.asList(first, second, null));

    assertEquals(1, merged.cloudList.size());
    PlacementCloud mergedCloud = merged.cloudList.get(0);
    assertEquals(cloudUuid, mergedCloud.uuid);
    assertEquals("aws", mergedCloud.code);
    assertNull(mergedCloud.defaultRegion); // Default region is ignored.
    assertEquals(2, mergedCloud.regionList.size());
    assertEquals("lb.example.com", mergedCloud.regionList.get(0).lbFQDN);

    PlacementAZ mergedAz1 = merged.findByAZUUID(az1Uuid);
    assertEquals("az1", mergedAz1.name);
    assertEquals("subnet-1", mergedAz1.subnet);
    assertEquals("subnet-1b", mergedAz1.secondarySubnet);
    assertEquals(1, mergedAz1.replicationFactor);
    assertEquals(2, mergedAz1.numNodesInAZ);
    assertTrue(mergedAz1.isAffinitized);
    assertEquals("lb-az1", mergedAz1.lbName);
    assertEquals(1, mergedAz1.leaderPreference);
    assertEquals(2, mergedAz1.masterStsIndex);
    assertEquals(3, mergedAz1.tsStsIndex);

    PlacementAZ mergedAz2 = merged.findByAZUUID(az2Uuid);
    assertEquals("az2", mergedAz2.name);
    assertEquals("subnet-2", mergedAz2.subnet);
    assertEquals(1, mergedAz2.replicationFactor);
    assertEquals(1, mergedAz2.numNodesInAZ);
    assertFalse(mergedAz2.isAffinitized);
    assertEquals(2, mergedAz2.leaderPreference);
    assertEquals(4, mergedAz2.masterStsIndex);
    assertEquals(5, mergedAz2.tsStsIndex);

    PlacementAZ mergedAz3 = merged.findByAZUUID(az3Uuid);
    assertEquals("az3", mergedAz3.name);
    assertEquals("subnet-3", mergedAz3.subnet);
    assertEquals(2, mergedAz3.replicationFactor);
    assertEquals(3, mergedAz3.numNodesInAZ);
    assertFalse(mergedAz3.isAffinitized);
    assertEquals(3, mergedAz3.leaderPreference);
    assertEquals(6, mergedAz3.masterStsIndex);
    assertEquals(7, mergedAz3.tsStsIndex);

    sharedRegion.azList.add(
        placementAz(az1Uuid, "az1", "subnet-1", 5, 5, true, "lb-az1", 1, 2, 3, "subnet-1b"));

    assertThrows(
        IllegalStateException.class,
        () -> PlacementInfoUtil.mergePlacements(Arrays.asList(first, second)));
  }

  private static PlacementInfo placementWithCloud(UUID cloudUuid, String code, UUID regionUuid) {
    PlacementInfo placementInfo = new PlacementInfo();
    PlacementCloud cloud = new PlacementCloud();
    cloud.uuid = cloudUuid;
    cloud.code = code;
    PlacementRegion region = new PlacementRegion();
    region.uuid = regionUuid;
    region.code = "r1";
    region.name = "region-1";
    cloud.regionList.add(region);
    placementInfo.cloudList.add(cloud);
    return placementInfo;
  }

  private static PlacementAZ placementAz(
      UUID uuid,
      String name,
      String subnet,
      int replicationFactor,
      int numNodes,
      boolean affinitized,
      String lbName,
      int leaderPreference,
      int masterStsIndex,
      int tsStsIndex,
      String secondarySubnet) {
    PlacementAZ az = new PlacementAZ();
    az.uuid = uuid;
    az.name = name;
    az.subnet = subnet;
    az.secondarySubnet = secondarySubnet;
    az.replicationFactor = replicationFactor;
    az.numNodesInAZ = numNodes;
    az.isAffinitized = affinitized;
    az.lbName = lbName;
    az.leaderPreference = leaderPreference;
    az.masterStsIndex = masterStsIndex;
    az.tsStsIndex = tsStsIndex;
    return az;
  }

  // getOverallPlacement() rebuilds the PlacementInfo from partitions. It must carry over the K8s
  // statefulset indices from the partition placement, otherwise master addresses / pod names
  // computed from the overall placement point at the wrong (old) statefulsets during a full move.
  // It must also carry leaderPreference, which addPlacementZone does not set.
  @Test
  public void testGetOverallPlacementCopiesK8sStsIndicesFromPartitions() {
    Customer customer = ModelFactory.testCustomer("Test Customer");
    Provider provider = ModelFactory.newProvider(customer, CloudType.kubernetes);
    Region region = Region.create(provider, "r1", "region-1", "yb-image");
    AvailabilityZone az1 = AvailabilityZone.createOrThrow(region, "az1", "az1", "subnet-1");
    AvailabilityZone az2 = AvailabilityZone.createOrThrow(region, "az2", "az2", "subnet-2");

    PlacementInfo partitionPlacement = new PlacementInfo();
    PlacementAZ pAz1 =
        PlacementInfoUtil.addPlacementZone(az1.getUuid(), partitionPlacement, 1, 1, true);
    PlacementAZ pAz2 =
        PlacementInfoUtil.addPlacementZone(az2.getUuid(), partitionPlacement, 1, 1, true);
    pAz1.masterStsIndex = 2;
    pAz1.tsStsIndex = 3;
    pAz1.leaderPreference = 1;
    pAz2.masterStsIndex = 4;
    pAz2.tsStsIndex = 5;
    pAz2.leaderPreference = 2;

    UserIntent userIntent = new UserIntent();
    userIntent.providerType = CloudType.kubernetes;
    userIntent.provider = provider.getUuid().toString();
    userIntent.replicationFactor = 2;
    Cluster cluster = new Cluster(ClusterType.PRIMARY, userIntent);

    UniverseDefinitionTaskParams.PartitionInfo partition =
        new UniverseDefinitionTaskParams.PartitionInfo();
    partition.setDefaultPartition(true);
    partition.setReplicationFactor(2);
    partition.setPlacement(partitionPlacement);
    cluster.setPartitions(Collections.singletonList(partition));

    PlacementInfo overall = cluster.getOverallPlacement();

    PlacementAZ overallAz1 = overall.findByAZUUID(az1.getUuid());
    PlacementAZ overallAz2 = overall.findByAZUUID(az2.getUuid());
    assertNotNull(overallAz1);
    assertNotNull(overallAz2);
    assertEquals(2, overallAz1.masterStsIndex);
    assertEquals(3, overallAz1.tsStsIndex);
    assertEquals(1, overallAz1.leaderPreference);
    assertEquals(4, overallAz2.masterStsIndex);
    assertEquals(5, overallAz2.tsStsIndex);
    assertEquals(2, overallAz2.leaderPreference);
  }

  // A K8s full move increments the statefulset index on cluster.placementInfo. Those increments
  // must be propagated to the partition placements too, since getOverallPlacement() (and therefore
  // the computed master addresses) is rebuilt from partitions.
  @Test
  public void testApplyK8sStsIndexIncrementSyncsPartitions() {
    Customer customer = ModelFactory.testCustomer("Test Customer");
    Provider provider = ModelFactory.newProvider(customer, CloudType.kubernetes);
    Region region = Region.create(provider, "r1", "region-1", "yb-image");
    AvailabilityZone az1 = AvailabilityZone.createOrThrow(region, "az1", "az1", "subnet-1");

    // cluster.placementInfo and the partition placement are distinct objects, both at index 0,
    // mirroring what the client submits for a partition-based (new UX) universe.
    PlacementInfo clusterPlacement = new PlacementInfo();
    PlacementInfoUtil.addPlacementZone(az1.getUuid(), clusterPlacement, 1, 1, true);

    PlacementInfo partitionPlacement = new PlacementInfo();
    PlacementInfoUtil.addPlacementZone(az1.getUuid(), partitionPlacement, 1, 1, true);

    UserIntent userIntent = new UserIntent();
    userIntent.providerType = CloudType.kubernetes;
    userIntent.provider = provider.getUuid().toString();
    userIntent.replicationFactor = 1;
    Cluster cluster = new Cluster(ClusterType.PRIMARY, userIntent);
    cluster.placementInfo = clusterPlacement;

    UniverseDefinitionTaskParams.PartitionInfo partition =
        new UniverseDefinitionTaskParams.PartitionInfo();
    partition.setDefaultPartition(true);
    partition.setReplicationFactor(1);
    partition.setPlacement(partitionPlacement);
    cluster.setPartitions(Collections.singletonList(partition));

    // Full move for the AZ: an existing master+tserver removed and a new master+tserver added.
    Set<NodeDetails> nodes = new HashSet<>();
    nodes.add(makeK8sMoveNode(az1.getUuid(), ToBeRemoved));
    nodes.add(makeK8sMoveNode(az1.getUuid(), ToBeAdded));

    PlacementInfoUtil.applyK8sStsIndexIncrement(cluster, nodes);

    PlacementAZ clusterAz = cluster.placementInfo.findByAZUUID(az1.getUuid());
    assertEquals(1, clusterAz.masterStsIndex);
    assertEquals(1, clusterAz.tsStsIndex);

    // Partition placement must be synced with the incremented cluster placement.
    PlacementAZ partitionAz = partition.getPlacement().findByAZUUID(az1.getUuid());
    assertEquals(1, partitionAz.masterStsIndex);
    assertEquals(1, partitionAz.tsStsIndex);

    // getOverallPlacement() (rebuilt from partitions) must reflect the new indices.
    PlacementAZ overallAz = cluster.getOverallPlacement().findByAZUUID(az1.getUuid());
    assertEquals(1, overallAz.masterStsIndex);
    assertEquals(1, overallAz.tsStsIndex);
  }

  private NodeDetails makeK8sMoveNode(UUID azUuid, NodeState state) {
    NodeDetails node = new NodeDetails();
    node.azUuid = azUuid;
    node.state = state;
    node.isMaster = true;
    node.isTserver = true;
    return node;
  }

  @Test
  public void testConfigureIncreaseRF6nodes() {
    Customer customer = ModelFactory.testCustomer("Test Customer");
    Provider provider = ModelFactory.newProvider(customer, CloudType.aws);

    Universe existing = createFromConfig(provider, "Existing", "r1-az1-6-3");
    Region region = getOrCreate(provider, "r1");
    AvailabilityZone az1 = AvailabilityZone.getByCode(provider, "az1");

    AvailabilityZone az2 = AvailabilityZone.createOrThrow(region, "az2", "az2", "subnet-az2");

    UniverseDefinitionTaskParams params = new UniverseDefinitionTaskParams();
    params.setUniverseUUID(existing.getUniverseUUID());
    params.currentClusterType = ClusterType.PRIMARY;
    params.clusters = existing.getUniverseDetails().clusters;
    params.getPrimaryCluster().userIntent.numNodes = 7;
    params.getPrimaryCluster().userIntent.replicationFactor = 7;
    params.nodeDetailsSet = new HashSet<>(existing.getUniverseDetails().nodeDetailsSet);

    PlacementInfoUtil.updateUniverseDefinition(
        params, customer.getId(), params.getPrimaryCluster().uuid, EDIT);

    List<NodeDetails> addedNodes =
        params.nodeDetailsSet.stream()
            .filter(n -> n.state == NodeState.ToBeAdded)
            .collect(Collectors.toList());

    assertEquals(1, addedNodes.size());

    assertEquals(7, params.nodeDetailsSet.size());
    assertEquals(az2.getUuid(), addedNodes.get(0).azUuid);
    assertEquals(
        1, params.getPrimaryCluster().placementInfo.findByAZUUID(az2.getUuid()).replicationFactor);
    assertEquals(
        6, params.getPrimaryCluster().placementInfo.findByAZUUID(az1.getUuid()).replicationFactor);
  }

  @Test
  public void testModifyImageBundleForRR() {
    Customer customer = ModelFactory.testCustomer("Test Customer");
    Provider provider = ModelFactory.newProvider(customer, aws);

    Universe universe = createFromConfig(provider, "Existing", "r1-az1-1-1;r1-az2-1-1;r1-az3-1-1");
    Region region = Region.getByCode(provider, "r1");

    UniverseDefinitionTaskParams params = universe.getUniverseDetails();
    params.setUniverseUUID(universe.getUniverseUUID());
    params.currentClusterType = ClusterType.ASYNC;
    params.clusters = new ArrayList<>(universe.getUniverseDetails().clusters);
    params.nodeDetailsSet = new HashSet<>(universe.getUniverseDetails().nodeDetailsSet);

    UserIntent rrIntent = new UserIntent();
    rrIntent.replicationFactor = 1;
    rrIntent.numNodes = 1;
    rrIntent.universeName = universe.getName();
    rrIntent.regionList = Collections.singletonList(region.getUuid());

    TestUtils.initUserIntent(
            rrIntent,
            provider.getUuid(),
            provider.getCloudCode(),
            ApiUtils.UTIL_INST_TYPE,
            ApiUtils.getDummyDeviceInfo(1, 100),
            "akc")
        .setImageBundleUUID(UUID.randomUUID());

    UniverseDefinitionTaskParams.Cluster asyncCluster =
        new UniverseDefinitionTaskParams.Cluster(
            UniverseDefinitionTaskParams.ClusterType.ASYNC, rrIntent);
    params.clusters.add(asyncCluster);

    PlacementInfoUtil.updateUniverseDefinition(params, customer.getId(), asyncCluster.uuid, CREATE);

    universe =
        Universe.saveDetails(
            universe.getUniverseUUID(),
            u -> {
              u.setUniverseDetails(params);
              params.nodeDetailsSet.forEach(n -> n.state = Live);
            });

    UniverseDefinitionTaskParams taskParams = universe.getUniverseDetails();
    taskParams.setUniverseUUID(universe.getUniverseUUID());
    taskParams.currentClusterType = ClusterType.ASYNC;
    TestUtils.existingProviderInitializer(taskParams.getReadOnlyClusters().get(0).userIntent)
        .setImageBundleUUID(UUID.randomUUID());

    PlacementInfoUtil.updateUniverseDefinition(
        taskParams, customer.getId(), asyncCluster.uuid, EDIT);

    Map<NodeDetails.NodeState, Integer> countsForAsync = new HashMap<>();
    for (NodeDetails nodeDetails : params.nodeDetailsSet) {
      if (nodeDetails.isInPlacement(asyncCluster.uuid)) {
        countsForAsync.merge(nodeDetails.state, 1, Integer::sum);
      } else {
        assertEquals(Live, nodeDetails.state);
      }
    }
    assertEquals(new HashMap<>(ImmutableMap.of(ToBeAdded, 1, ToBeRemoved, 1)), countsForAsync);
  }

  private void markNodeInstancesAsOccupied(Map<UUID, Integer> azUuidToNumNodes) {
    Map<UUID, Integer> counts = new HashMap<>(azUuidToNumNodes);
    for (NodeInstance nodeInstance : NodeInstance.getAll()) {
      int cnt = counts.getOrDefault(nodeInstance.getZoneUuid(), 0);
      if (cnt > 0) {
        nodeInstance.setState(NodeInstance.State.USED);
        nodeInstance.save();
        counts.merge(nodeInstance.getZoneUuid(), -1, Integer::sum);
      }
    }
  }

  private void verifyPlacementNodesMap(PlacementInfo placementInfo, Object... expected) {
    Map<UUID, Integer> nodeMap = new HashMap<>();
    for (int i = 0; i < expected.length; i += 2) {
      nodeMap.put((UUID) expected[i], (Integer) expected[i + 1]);
    }
    assertEquals(nodeMap, PlacementInfoUtil.getAzUuidToNumNodes(placementInfo));
  }

  private SelectMastersResult selectMasters(
      String masterLeader, Collection<NodeDetails> nodes, int replicationFactor) {
    UserIntent userIntent = new UserIntent();
    userIntent.replicationFactor = replicationFactor;
    return selectMasters(masterLeader, nodes, null, true, userIntent);
  }

  private SelectMastersResult selectMasters(
      String masterLeader,
      Collection<NodeDetails> nodes,
      String defaultRegion,
      boolean applySelection,
      UserIntent userIntent) {
    Cluster cluster = new Cluster(ClusterType.PRIMARY, userIntent);
    nodes.forEach(node -> node.placementUuid = cluster.uuid);
    return PlacementInfoUtil.selectMasters(
        masterLeader,
        nodes,
        node -> defaultRegion == null || node.cloudInfo.region.equals(defaultRegion),
        defaultRegion != null,
        applySelection,
        Collections.singletonList(cluster));
  }

  private enum UserAction {
    UPD_RF,
    UPD_TOTAL,
    ADD_AZ,
    REMOVE_AZ,
    REPLACE_AZ,
    MODIFY_AZ_COUNT,
    ADD_REGION,
    REMOVE_REGION,
    CHANGE_INSTANCE_TYPE,
    CHANGE_MASTER_INSTANCE_TYPE(true),
    CHANGE_DEVICE_DETAILS,
    CHANGE_MASTER_DEVICE_DETAILS(true),
    MODIFY_AFFINITIZED,
    MODIFY_COMMUNICATION_PORTS,
    MODIFY_IMAGE_BUNDLE_UUID;

    UserAction() {
      this(false);
    }

    UserAction(boolean forDedicated) {
      this.forDedicated = forDedicated;
    }

    private final boolean forDedicated;
  }

  private String applyAction(
      UserAction action,
      int var,
      UniverseDefinitionTaskParams taskParams,
      Cluster cluster,
      Collection<AvailabilityZone> allZones,
      Collection<Region> allRegions,
      Collection<String> allInstanceTypes) {
    List<Integer> rfs =
        cluster.clusterType == ClusterType.PRIMARY
            ? List.of(1, 3, 5, 7)
            : List.of(1, 2, 3, 4, 5, 6, 7);
    taskParams.userAZSelected = false;
    UserIntent userIntent = cluster.userIntent;
    Set<UUID> curZones = cluster.placementInfo.getAllAZUUIDs();
    Set<UUID> curRegions =
        cluster.placementInfo.cloudList.get(0).regionList.stream()
            .map(r -> r.uuid)
            .collect(Collectors.toSet());
    List<AvailabilityZone> notAddedZones =
        allZones.stream()
            .filter(
                az ->
                    !curZones.contains(az.getUuid())
                        && curRegions.contains(az.getRegion().getUuid()))
            .collect(Collectors.toList());
    UUID providerUUID = cluster.userIntent.maybeGetSingleProviderUUID().get();
    switch (action) {
      case MODIFY_IMAGE_BUNDLE_UUID:
        if (Objects.equals(userIntent.imageBundleUUID, DEFAULT_IMAGE_BUNDLE_UUID)) {
          userIntent.imageBundleUUID = NEW_IMAGE_BUNDLE_UUID;
          return "new";
        } else {
          userIntent.imageBundleUUID = DEFAULT_IMAGE_BUNDLE_UUID;
          return "old";
        }
      case UPD_RF:
        int rfIdx = rfs.indexOf(userIntent.replicationFactor);
        if (var % 1 != 0) { // TODO: decrease currently not available
          if (rfIdx == 0) {
            return null;
          }
          userIntent.replicationFactor = rfs.get(rfIdx - 1);
          return "--";
        } else {
          if (rfIdx == rfs.size() - 1) {
            return null;
          }
          userIntent.replicationFactor = rfs.get(rfIdx + 1);
          userIntent.numNodes = Math.max(userIntent.replicationFactor, userIntent.numNodes);
          return "++";
        }
      case UPD_TOTAL:
        if (var % 2 == 0) { // decrease
          if (userIntent.numNodes == userIntent.replicationFactor) {
            return null;
          }
          userIntent.numNodes--;
          return "--";
        } else {
          userIntent.numNodes++;
          return "++";
        }
      case ADD_AZ:
        if (curZones.size() == userIntent.replicationFactor) {
          return null;
        }
        if (notAddedZones.isEmpty()) {
          return null;
        }
        AvailabilityZone zoneToAdd = getFromList(notAddedZones, var);
        PlacementInfoUtil.addPlacementZone(zoneToAdd.getUuid(), cluster.placementInfo);
        taskParams.userAZSelected = true;
        return zoneToAdd.getCode();
      case REMOVE_AZ:
        if (curZones.size() == 1) {
          return null;
        }
        List<PlacementAZ> availableToRemove =
            cluster
                .placementInfo
                .azStream()
                .filter(az -> userIntent.numNodes - az.numNodesInAZ >= userIntent.replicationFactor)
                .collect(Collectors.toList());
        if (availableToRemove.isEmpty()) {
          return null;
        }
        PlacementAZ toRemove = getFromList(availableToRemove, var);
        toRemove.numNodesInAZ = 0;
        PlacementInfoUtil.removeUnusedPlacementAZs(cluster.placementInfo);
        taskParams.userAZSelected = true;
        return toRemove.name;
      case REPLACE_AZ:
        if (notAddedZones.size() == 0) {
          return null;
        }
        AvailabilityZone toReplaceWith = getFromList(notAddedZones, var);
        UUID toReplace = getFromList(curZones, var);
        AvailabilityZone toReplaceAZ =
            allZones.stream().filter(az -> az.getUuid().equals(toReplace)).findFirst().get();
        replaceZone(cluster.placementInfo, toReplace, toReplaceWith.getUuid());
        taskParams.userAZSelected = true;
        return toReplaceAZ.getCode() + " -> " + toReplaceWith.getCode();
      case MODIFY_AZ_COUNT:
        int sign = var % 2;
        int idx = var / 2;
        taskParams.userAZSelected = true;
        if (sign == 0) {
          // Decrement.
          if (cluster.userIntent.numNodes == cluster.userIntent.replicationFactor) {
            return null;
          }
          List<PlacementAZ> available =
              cluster
                  .placementInfo
                  .azStream()
                  .filter(az -> az.numNodesInAZ > 1)
                  .collect(Collectors.toList());
          if (available.isEmpty()) {
            return null;
          }
          PlacementAZ placementAZ = getFromList(available, idx);
          placementAZ.numNodesInAZ--;
          return placementAZ.name + "--";
        } else {
          UUID zoneUUID = getFromList(curZones, idx);
          PlacementAZ placementAZ = cluster.placementInfo.findByAZUUID(zoneUUID);
          placementAZ.numNodesInAZ++;
          return placementAZ.name + "++";
        }
      case ADD_REGION:
        List<Region> possibleRegions =
            allRegions.stream()
                .filter(r -> !curRegions.contains(r.getUuid()))
                .collect(Collectors.toList());
        if (possibleRegions.size() == 0) {
          return null;
        }
        Region toAdd = getFromList(possibleRegions, var);
        userIntent.regionList.add(toAdd.getUuid());
        return toAdd.getCode();
      case REMOVE_REGION:
        if (curRegions.size() == 1) {
          return null;
        }
        UUID toRemoveRegion = getFromList(curRegions, var);
        Region r =
            allRegions.stream()
                .filter(reg -> reg.getUuid().equals(toRemoveRegion))
                .findFirst()
                .get();
        userIntent.regionList.remove(toRemoveRegion);
        return r.getCode();
      case CHANGE_MASTER_INSTANCE_TYPE:
      case CHANGE_INSTANCE_TYPE:
        String curInstanceType;
        if (action == UserAction.CHANGE_MASTER_INSTANCE_TYPE) {
          curInstanceType =
              userIntent.getBaseInstanceType(providerUUID, UniverseTaskBase.ServerType.MASTER);
        } else {
          curInstanceType = userIntent.getBaseInstanceType(providerUUID);
        }
        Set<String> notUsed =
            allInstanceTypes.stream()
                .filter(it -> !curInstanceType.equals(it))
                .collect(Collectors.toSet());
        String newType = getFromList(notUsed, var);
        if (action == UserAction.CHANGE_MASTER_INSTANCE_TYPE) {
          TestUtils.updateInstanceType(userIntent, UniverseTaskBase.ServerType.MASTER, newType);
        } else {
          TestUtils.updateInstanceType(userIntent, UniverseTaskBase.ServerType.TSERVER, newType);
        }
        return newType;
      case CHANGE_DEVICE_DETAILS:
      case CHANGE_MASTER_DEVICE_DETAILS:
        DeviceInfo deviceInfo =
            action == UserAction.CHANGE_DEVICE_DETAILS
                ? userIntent.getBaseDeviceInfo(providerUUID)
                : userIntent.getBaseDeviceInfo(providerUUID, UniverseTaskBase.ServerType.MASTER);
        int p = var % 6;
        if (p == 0) {
          // dec volume size
          deviceInfo.volumeSize--;
          return "volumeSize--";
        } else if (p == 1) {
          // inc volume size
          deviceInfo.volumeSize++;
          return "volumeSize++";
        } else if (p == 2) {
          // dec num volumes
          if (deviceInfo.numVolumes == 1) {
            return null;
          }
          deviceInfo.numVolumes--;
          return "numVolumes--";
        } else if (p == 3) {
          // inc num volumes
          deviceInfo.numVolumes++;
          return "numVolumes++";
        } else if (p == 4) {
          // dec iops
          deviceInfo.diskIops--;
          return "diskIops--";
        } else if (p == 5) {
          // inc iops
          deviceInfo.diskIops++;
          return "diskIops++";
        } else if (p == 6) {
          // dec  throughput
          deviceInfo.throughput--;
          return "throughput--";
        } else if (p == 7) {
          // inc  throughput
          deviceInfo.throughput++;
          return "throughput++";
        }
        break;
      case MODIFY_AFFINITIZED:
        UUID toSwitch = getFromList(curZones, var);
        PlacementAZ placementAZtoSwitch = cluster.placementInfo.findByAZUUID(toSwitch);
        placementAZtoSwitch.isAffinitized = !placementAZtoSwitch.isAffinitized;

        taskParams.userAZSelected = true;
        return placementAZtoSwitch.name + "->" + placementAZtoSwitch.isAffinitized;
      case MODIFY_COMMUNICATION_PORTS:
        int targetVal = 7001 - taskParams.communicationPorts.masterHttpPort;
        taskParams.communicationPorts.masterHttpPort = targetVal;
        return "masterHttpPort -> " + targetVal;
    }
    return null;
  }

  private <T> T getFromList(Collection<T> l, int idx) {
    return new ArrayList<>(l).get(idx % l.size());
  }

  private <T> List<Map<Integer, T>> possiblePermutations(List<T> list) {
    return IntStream.range(0, list.size())
        // represent each list element as a list of permutation maps
        .mapToObj(
            i ->
                IntStream.range(0, list.size())
                    // key - element position, value - element itself
                    .mapToObj(j -> Collections.singletonMap(j, list.get(j)))
                    // Stream<List<Map<Integer,E>>>
                    .collect(Collectors.toList()))
        // reduce a stream of lists to a single list
        .reduce(
            (list1, list2) ->
                list1.stream()
                    .flatMap(
                        map1 ->
                            list2.stream()
                                // filter out those keys that are already present
                                .filter(map2 -> map2.keySet().stream().noneMatch(map1::containsKey))
                                // concatenate entries of two maps, order matters
                                .map(
                                    map2 ->
                                        new LinkedHashMap<Integer, T>() {
                                          {
                                            putAll(map1);
                                            putAll(map2);
                                          }
                                        }))
                    // list of combinations
                    .collect(Collectors.toList()))
        // otherwise an empty collection
        .orElse(Collections.emptyList());
  }

  private UniverseDefinitionTaskParams.PartitionInfo buildPartition(
      AvailabilityZone az, int partitionRf, int azRf, int numNodes, boolean defaultPartition) {
    PlacementInfo placement = new PlacementInfo();
    PlacementInfoUtil.addPlacementZone(az.getUuid(), placement, azRf, numNodes, true);
    UniverseDefinitionTaskParams.PartitionInfo partition =
        new UniverseDefinitionTaskParams.PartitionInfo();
    partition.setDefaultPartition(defaultPartition);
    partition.setReplicationFactor(partitionRf);
    partition.setPlacement(placement);
    return partition;
  }

  @Test
  public void testValidatePartitionRejectsNodesLessThanRf() {
    UniverseDefinitionTaskParams.PartitionInfo partition =
        buildPartition(testData.get(0).az1, 3, 3, 2, true);

    UnsupportedOperationException ex =
        assertThrows(
            UnsupportedOperationException.class,
            () ->
                PlacementInfoUtil.validatePartition(
                    partition, false /* geoPartitioned */, ClusterType.PRIMARY));
    assertTrue(
        ex.getMessage().contains("Number of nodes 2 cannot be less than the replication factor 3"));
  }

  @Test
  public void testValidatePartitionsRFReject() {
    UniverseDefinitionTaskParams.PartitionInfo partition =
        buildPartition(testData.get(0).az1, 4, 4, 4, true);

    UserIntent intent = new UserIntent();
    intent.replicationFactor = 3;
    intent.numNodes = 3;
    Cluster primary = new Cluster(ClusterType.PRIMARY, intent);
    primary.setPartitions(Collections.singletonList(partition));

    UnsupportedOperationException ex =
        assertThrows(
            UnsupportedOperationException.class,
            () -> PlacementInfoUtil.validatePartitions(primary));
    assertTrue(ex.getMessage().contains("Replication factor 4 not allowed"));

    Cluster async = new Cluster(ClusterType.ASYNC, intent);
    async.setPartitions(Collections.singletonList(partition));
    PlacementInfoUtil.validatePartitions(async);
  }

  @Test
  public void testValidatePartitionsKeepsExistingRf9WhenDisabled() {
    mutableConfigFactory
        .globalRuntimeConf()
        .setValue(GlobalConfKeys.enablePrimaryRf9.getKey(), "false");

    UniverseDefinitionTaskParams.PartitionInfo currentPartition =
        buildPartition(testData.get(0).az1, 9, 9, 9, true);
    UniverseDefinitionTaskParams.PartitionInfo editedPartition =
        buildPartition(testData.get(0).az1, 9, 9, 9, true);
    editedPartition.setUuid(currentPartition.getUuid());

    UserIntent intent = new UserIntent();
    intent.replicationFactor = 9;
    intent.numNodes = 9;
    Cluster currentCluster = new Cluster(ClusterType.PRIMARY, intent);
    currentCluster.setPartitions(Collections.singletonList(currentPartition));
    Cluster editedCluster = new Cluster(ClusterType.PRIMARY, intent);
    editedCluster.setPartitions(Collections.singletonList(editedPartition));

    PlacementInfoUtil.validatePartitions(editedCluster, currentCluster);

    Cluster newCluster = new Cluster(ClusterType.PRIMARY, intent);
    newCluster.setPartitions(
        Collections.singletonList(buildPartition(testData.get(0).az1, 9, 9, 9, true)));
    UnsupportedOperationException ex =
        assertThrows(
            UnsupportedOperationException.class,
            () -> PlacementInfoUtil.validatePartitions(newCluster, currentCluster));
    assertTrue(ex.getMessage().contains("Replication factor 9 not allowed"));
  }
}
