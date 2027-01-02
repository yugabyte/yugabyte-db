// Copyright (c) YugabyteDB, Inc.
package com.yugabyte.yw.api.v2;

import static com.yugabyte.yw.common.AssertHelper.assertOk;
import static org.hamcrest.MatcherAssert.assertThat;
import static org.hamcrest.Matchers.containsString;
import static org.hamcrest.Matchers.hasItem;
import static org.hamcrest.Matchers.hasSize;
import static org.hamcrest.Matchers.is;
import static org.hamcrest.Matchers.notNullValue;
import static org.hamcrest.Matchers.nullValue;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNotNull;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;
import static play.test.Helpers.contentAsString;

import api.v2.handlers.UniverseManagementHandler;
import api.v2.models.UniverseValidateKubernetesOverrides;
import api.v2.models.YBAValidationResponse;
import com.fasterxml.jackson.databind.JsonNode;
import com.fasterxml.jackson.databind.node.ObjectNode;
import com.yugabyte.yba.v2.client.ApiException;
import com.yugabyte.yba.v2.client.api.UniverseApi;
import com.yugabyte.yba.v2.client.models.AvailabilityZoneGFlags;
import com.yugabyte.yba.v2.client.models.AvailabilityZoneNodeSpec;
import com.yugabyte.yba.v2.client.models.ClusterAddSpec;
import com.yugabyte.yba.v2.client.models.ClusterEditSpec;
import com.yugabyte.yba.v2.client.models.ClusterGFlags;
import com.yugabyte.yba.v2.client.models.ClusterNetworkingEditSpec;
import com.yugabyte.yba.v2.client.models.ClusterNodeSpec;
import com.yugabyte.yba.v2.client.models.ClusterPartitionSpec;
import com.yugabyte.yba.v2.client.models.ClusterPerProviderSpec;
import com.yugabyte.yba.v2.client.models.ClusterPlacementSpec;
import com.yugabyte.yba.v2.client.models.ClusterProviderEditSpec;
import com.yugabyte.yba.v2.client.models.ClusterSpec;
import com.yugabyte.yba.v2.client.models.ClusterSpec.ClusterTypeEnum;
import com.yugabyte.yba.v2.client.models.ClusterStorageSpec;
import com.yugabyte.yba.v2.client.models.ClusterStorageType;
import com.yugabyte.yba.v2.client.models.CommunicationPortsSpec;
import com.yugabyte.yba.v2.client.models.ExposingServiceState;
import com.yugabyte.yba.v2.client.models.ManagedLoadBalancerSpec;
import com.yugabyte.yba.v2.client.models.PlacementAZ;
import com.yugabyte.yba.v2.client.models.PlacementCloud;
import com.yugabyte.yba.v2.client.models.PlacementRegion;
import com.yugabyte.yba.v2.client.models.ProviderNodeSpec;
import com.yugabyte.yba.v2.client.models.ProviderRegionNodesSpec;
import com.yugabyte.yba.v2.client.models.ProviderRootNodesSpec;
import com.yugabyte.yba.v2.client.models.UniverseCreateSpec;
import com.yugabyte.yba.v2.client.models.UniverseEditSpec;
import com.yugabyte.yba.v2.client.models.UniverseNetworkingSpec;
import com.yugabyte.yba.v2.client.models.UniverseSettings;
import com.yugabyte.yba.v2.client.models.UniverseSpec;
import com.yugabyte.yba.v2.client.models.YBATask;
import com.yugabyte.yw.cloud.PublicCloudConstants.Architecture;
import com.yugabyte.yw.commissioner.Common;
import com.yugabyte.yw.commissioner.tasks.ReadOnlyClusterDelete;
import com.yugabyte.yw.commissioner.tasks.UniverseTaskBase.ServerType;
import com.yugabyte.yw.common.ApiUtils;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.KubernetesManager;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.PlacementInfoUtil;
import com.yugabyte.yw.common.TestUtils;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.ProviderConfKeys;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.common.gflags.GFlagsUtil;
import com.yugabyte.yw.common.gflags.SpecificGFlags;
import com.yugabyte.yw.forms.HierarchicalNodesSpec;
import com.yugabyte.yw.forms.UniverseConfigureTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.AZOverrides;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.ClusterType;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.PartitionInfo;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.PerProcessDetails;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.ProviderSpecification;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent.ManagedLoadBalancerConfig;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntentOverrides;
import com.yugabyte.yw.models.AvailabilityZone;
import com.yugabyte.yw.models.ImageBundle;
import com.yugabyte.yw.models.ImageBundleDetails;
import com.yugabyte.yw.models.InstanceType;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Region;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.DeviceInfo;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.NodeDetails.NodeState;
import com.yugabyte.yw.models.helpers.PlacementInfo;
import com.yugabyte.yw.models.helpers.ProxyConfig;
import com.yugabyte.yw.models.helpers.TaskType;
import java.io.IOException;
import java.util.ArrayList;
import java.util.Collections;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.UUID;
import java.util.stream.Collectors;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.collections4.CollectionUtils;
import org.apache.commons.collections4.MapUtils;
import org.junit.Before;
import org.junit.Test;
import org.mockito.ArgumentCaptor;
import play.libs.Json;
import play.mvc.Result;

/** Tests for Edit Universe using v2.UniverseApiControllerImp. */
@Slf4j
public class UniverseApiControllerEditTest extends UniverseTestBase {

  @Before
  public void setupUniverse() throws ApiException, IOException {
    universeUuid = setupUniverse(false);
  }

  // increment number of nodes by given incNumNodesBy evenly across AZs of first region
  private PlacementCloud expandNumNodes(PlacementCloud placementCloud, int incNumNodesBy) {
    Region region = Region.getByProvider(providerUuid).get(0);
    PlacementRegion pr = getOrCreatePlacementRegion(placementCloud, region);
    int numPlacedNodes = 0;
    while (numPlacedNodes < incNumNodesBy) {
      List<AvailabilityZone> zones = AvailabilityZone.getAZsForRegion(region.getUuid());
      for (AvailabilityZone zone : zones) {
        PlacementAZ pAz = getOrCreatePlacementAz(pr, zone);
        int numNodesInAz = pAz.getNumNodesInAz() != null ? pAz.getNumNodesInAz() : 0;
        pAz.numNodesInAz(numNodesInAz + 1);
        numPlacedNodes++;
        if (numPlacedNodes >= incNumNodesBy) {
          break;
        }
      }
    }
    return placementCloud;
  }

  // pass the edit payload to invoke the edit api and verify result
  private UniverseConfigureTaskParams runEditUniverseV2(UniverseEditSpec universeEditSpec)
      throws ApiException {
    return runEditUniverseV2(universeUuid, universeEditSpec);
  }

  private UniverseConfigureTaskParams runEditUniverseV2(
      UUID targetUniverseUuid, UniverseEditSpec universeEditSpec) throws ApiException {
    UniverseApi api = new UniverseApi();
    // setup mocks for edit universe
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.EditUniverse);
    when(mockCommissioner.submit(any(TaskType.class), any(UniverseDefinitionTaskParams.class)))
        .thenReturn(fakeTaskUUID);
    when(mockRuntimeConfig.getInt("yb.universe.otel_collector_metrics_port")).thenReturn(8889);

    // call the edit universe
    YBATask editTask = api.editUniverse(customer.getUuid(), targetUniverseUuid, universeEditSpec);
    assertThat(editTask.getResourceUuid(), is(targetUniverseUuid));
    ArgumentCaptor<UniverseConfigureTaskParams> v1EditParamsCapture =
        ArgumentCaptor.forClass(UniverseConfigureTaskParams.class);
    verify(mockCommissioner).submit(eq(TaskType.EditUniverse), v1EditParamsCapture.capture());
    UniverseConfigureTaskParams v1EditParams = v1EditParamsCapture.getValue();

    // fetch v2 universe spec for validation
    com.yugabyte.yba.v2.client.models.Universe v2UniverseResp =
        api.getUniverse(customer.getUuid(), targetUniverseUuid);
    validateUniverseEditSpec(universeEditSpec, v1EditParams, v2UniverseResp.getSpec());
    return v1EditParams;
  }

  @Test
  public void testEditUniverseV2ExpandNumNodes() throws ApiException {
    UniverseApi api = new UniverseApi();
    // payload for editing the Universe numNodes and placement
    UniverseSpec universeSpec = api.getUniverse(customer.getUuid(), universeUuid).getSpec();
    ClusterSpec primaryClusterSpec =
        universeSpec.getClusters().stream()
            .filter(c -> c.getClusterType() == ClusterTypeEnum.PRIMARY)
            .findAny()
            .orElseThrow();
    int incNumNodesBy = 3;
    PlacementCloud newPlacementCloud =
        expandNumNodes(primaryClusterSpec.getPlacementSpec().getCloudList().get(0), incNumNodesBy);
    ClusterEditSpec clusterEditSpec =
        new ClusterEditSpec()
            .uuid(primaryClusterSpec.getUuid())
            .numNodes(primaryClusterSpec.getNumNodes() + incNumNodesBy)
            .placementSpec(new ClusterPlacementSpec().cloudList(List.of(newPlacementCloud)));
    UniverseEditSpec universeEditSpec =
        new UniverseEditSpec()
            .expectedUniverseVersion(-1)
            .clusters(List.of(clusterEditSpec))
            .universeSettings(new UniverseSettings().expertMode(true));
    // run the edit universe
    runEditUniverseV2(universeEditSpec);
  }

  @Test
  public void testEditUniverseV2RemovesZoneWithZeroNodes() throws ApiException {
    UniverseApi api = new UniverseApi();
    UniverseSpec universeSpec = api.getUniverse(customer.getUuid(), universeUuid).getSpec();
    ClusterSpec primaryClusterSpec =
        universeSpec.getClusters().stream()
            .filter(c -> c.getClusterType() == ClusterTypeEnum.PRIMARY)
            .findAny()
            .orElseThrow();
    PlacementCloud placementCloud = primaryClusterSpec.getPlacementSpec().getCloudList().get(0);
    List<PlacementAZ> azs = placementCloud.getRegionList().get(0).getAzList();
    assertThat(azs, hasSize(3));
    // Move all nodes and replicas of the last zone to the first one, keeping the zone in the
    // payload with 0 nodes.
    PlacementAZ keptAz = azs.get(0);
    PlacementAZ emptiedAz = azs.get(2);
    keptAz.setNumNodesInAz(keptAz.getNumNodesInAz() + emptiedAz.getNumNodesInAz());
    keptAz.setReplicationFactor(keptAz.getReplicationFactor() + emptiedAz.getReplicationFactor());
    emptiedAz.setNumNodesInAz(0);
    emptiedAz.setReplicationFactor(0);
    UUID emptiedAzUuid = emptiedAz.getUuid();

    ClusterEditSpec clusterEditSpec =
        new ClusterEditSpec()
            .uuid(primaryClusterSpec.getUuid())
            .numNodes(primaryClusterSpec.getNumNodes())
            .placementSpec(new ClusterPlacementSpec().cloudList(List.of(placementCloud)));
    UniverseEditSpec universeEditSpec =
        new UniverseEditSpec()
            .expectedUniverseVersion(-1)
            .clusters(List.of(clusterEditSpec))
            .universeSettings(new UniverseSettings().expertMode(true));

    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.EditUniverse);
    when(mockCommissioner.submit(any(TaskType.class), any(UniverseDefinitionTaskParams.class)))
        .thenReturn(fakeTaskUUID);
    api.editUniverse(customer.getUuid(), universeUuid, universeEditSpec);
    ArgumentCaptor<UniverseConfigureTaskParams> captor =
        ArgumentCaptor.forClass(UniverseConfigureTaskParams.class);
    verify(mockCommissioner).submit(eq(TaskType.EditUniverse), captor.capture());
    UniverseConfigureTaskParams params = captor.getValue();
    Cluster primary = params.getPrimaryCluster();

    Set<UUID> placementAzs =
        primary.placementInfo.azStream().map(az -> az.uuid).collect(Collectors.toSet());
    assertThat(placementAzs, hasSize(2));
    assertFalse(placementAzs.contains(emptiedAzUuid));
    assertThat(primary.userIntent.numNodes, is(primaryClusterSpec.getNumNodes()));
    for (NodeDetails node : params.getNodesInCluster(primary.uuid)) {
      if (node.azUuid.equals(emptiedAzUuid)) {
        assertThat(node.getNodeName(), node.state, is(NodeState.ToBeRemoved));
      }
    }
  }

  // The tests below place the universe in two providers that are copies of each other, so that the
  // placement has the same cloud:region:zone twice. The master would reject that. Unlike v1, the
  // v2 edit submits the task itself, so it must validate this on its own.

  /** A multiprovider universe in the current provider and a copy of it, with no duplicate zones. */
  private UUID setupMultiproviderUniverse(Provider duplicate) throws ApiException, IOException {
    UniverseCreateSpec createSpec = getUniverseCreateSpecV2DuplicateZones(duplicate);
    createSpec
        .getSpec()
        .getClusters()
        .get(0)
        .setPartitionsSpec(geoPartitionsWithDuplicateProvider(duplicate, false));
    return setupUniverse(createSpec, null);
  }

  @Test
  public void testEditUniverseV2MultiproviderDuplicateZones() throws ApiException, IOException {
    setNewUIEnabled();
    UUID multiUniverseUuid = setupUniverse(true);
    Provider duplicate = createDuplicateProvider();
    UniverseApi api = new UniverseApi();
    ClusterSpec primaryClusterSpec =
        api.getUniverse(customer.getUuid(), multiUniverseUuid).getSpec().getClusters().stream()
            .filter(c -> c.getClusterType() == ClusterTypeEnum.PRIMARY)
            .findAny()
            .orElseThrow();
    ClusterEditSpec clusterEditSpec =
        new ClusterEditSpec()
            .uuid(primaryClusterSpec.getUuid())
            .addProviderSpecsItem(
                perProviderSpecFor(primaryClusterSpec.getProviderSpecs().get(0), duplicate))
            .partitionsSpec(geoPartitionsWithDuplicateProvider(duplicate, true));
    UniverseEditSpec universeEditSpec =
        new UniverseEditSpec().expectedUniverseVersion(-1).clusters(List.of(clusterEditSpec));

    ApiException ex =
        assertThrows(
            ApiException.class,
            () -> api.editUniverse(customer.getUuid(), multiUniverseUuid, universeEditSpec));

    assertDuplicateZoneRejected(ex);
    verify(mockCommissioner, never())
        .submit(eq(TaskType.EditUniverse), any(UniverseDefinitionTaskParams.class));
  }

  // Adds a read replica spread over zones of both providers to the universe in the DB. The
  // universe is not edited by the test, so the read replica is the only cluster to validate.
  private UUID addMultiproviderReadReplicaInDB(UUID targetUniverseUuid, Provider duplicate) {
    PlacementInfo pi = new PlacementInfo();
    for (UUID provider : List.of(providerUuid, duplicate.getUuid())) {
      Region.getByProvider(provider).get(0).getAllZones().stream()
          .limit(3)
          .forEach(az -> PlacementInfoUtil.addPlacementZone(az.getUuid(), pi, 1, 1, false));
    }
    PlacementInfoUtil.checkAndSetPerAZRF(pi, 3, null, false);
    Universe universe =
        Universe.saveDetails(
            targetUniverseUuid,
            u -> {
              UniverseDefinitionTaskParams details = u.getUniverseDetails();
              UserIntent rrIntent = details.getPrimaryCluster().userIntent.clone();
              rrIntent.numNodes = (int) pi.azStream().count();
              rrIntent.replicationFactor = 3;
              Cluster rr = details.upsertCluster(rrIntent, null, pi, UUID.randomUUID());
              int idx = details.nodeDetailsSet.size();
              for (PlacementInfo.PlacementAZ az : pi.azStream().collect(Collectors.toList())) {
                NodeDetails node = ApiUtils.getDummyNodeDetails(++idx, NodeState.Live, false);
                node.placementUuid = rr.uuid;
                node.azUuid = az.uuid;
                details.nodeDetailsSet.add(node);
              }
              u.setUniverseDetails(details);
            });
    return universe.getUniverseDetails().getReadOnlyClusters().get(0).uuid;
  }

  @Test
  public void testEditUniverseV2ReadReplicaMultiproviderDuplicateZones()
      throws ApiException, IOException {
    setNewUIEnabled();
    Provider duplicate = createDuplicateProvider();
    UUID multiUniverseUuid = setupMultiproviderUniverse(duplicate);
    UUID rrClusterUuid = addMultiproviderReadReplicaInDB(multiUniverseUuid, duplicate);
    UniverseEditSpec universeEditSpec =
        new UniverseEditSpec()
            .expectedUniverseVersion(-1)
            .addClustersItem(
                new ClusterEditSpec().uuid(rrClusterUuid).instanceTags(Map.of("zone-test", "1")));
    UniverseApi api = new UniverseApi();

    ApiException ex =
        assertThrows(
            ApiException.class,
            () -> api.editUniverse(customer.getUuid(), multiUniverseUuid, universeEditSpec));

    assertDuplicateZoneRejected(ex);
    verify(mockCommissioner, never())
        .submit(eq(TaskType.EditUniverse), any(UniverseDefinitionTaskParams.class));
  }

  @Test
  public void testEditUniverseV2AddReadReplicaMultiproviderDuplicateZones()
      throws ApiException, IOException {
    setNewUIEnabled();
    Provider duplicate = createDuplicateProvider();
    UUID multiUniverseUuid = setupMultiproviderUniverse(duplicate);
    ClusterSpec primaryClusterSpec =
        new UniverseApi()
            .getUniverse(customer.getUuid(), multiUniverseUuid)
            .getSpec()
            .getClusters()
            .get(0);
    List<PlacementCloud> clouds =
        List.of(
            placementFromProvider(providerUuid, 0, 3, 2),
            placementFromProvider(duplicate.getUuid(), 0, 3, 1));
    // replication_factor is required for every AZ, including those holding no replica.
    clouds.stream()
        .flatMap(c -> c.getRegionList().stream())
        .flatMap(r -> r.getAzList().stream())
        .filter(az -> az.getReplicationFactor() == null)
        .forEach(az -> az.setReplicationFactor(0));
    ClusterAddSpec clusterAddSpec =
        getReadReplicaClusterAddSpec()
            .providerSpecs(primaryClusterSpec.getProviderSpecs())
            .addPartitionsSpecItem(
                new ClusterPartitionSpec()
                    .name("default")
                    .defaultPartition(true)
                    .replicationFactor(3)
                    .placement(new ClusterPlacementSpec().cloudList(clouds)));

    ApiException ex =
        assertThrows(
            ApiException.class,
            () ->
                new UniverseApi()
                    .addCluster(customer.getUuid(), multiUniverseUuid, clusterAddSpec));

    assertDuplicateZoneRejected(ex);
    verify(mockCommissioner, never())
        .submit(eq(TaskType.ReadOnlyClusterCreate), any(UniverseConfigureTaskParams.class));
  }

  @Test
  public void testEditUniverseV2_passesWhenInstanceTypeConsistent() throws ApiException {
    Universe.saveDetails(
        universeUuid,
        univ -> {
          UserIntent intent = univ.getUniverseDetails().getPrimaryCluster().userIntent;
          TestUtils.existingProviderInitializer(intent).setInstanceType("c5.4xlarge");
          int nodeIndex = 0;
          for (NodeDetails n : univ.getUniverseDetails().nodeDetailsSet) {
            n.state = NodeState.Live;
            n.nodeName = "host-n" + nodeIndex++;
            if (n.cloudInfo != null) {
              n.cloudInfo.instance_type = "c5.4xlarge";
            }
          }
          univ.setUniverseDetails(univ.getUniverseDetails());
        },
        false);

    UniverseApi api = new UniverseApi();
    UniverseSpec universeSpec = api.getUniverse(customer.getUuid(), universeUuid).getSpec();
    ClusterSpec primaryClusterSpec =
        universeSpec.getClusters().stream()
            .filter(c -> c.getClusterType() == ClusterTypeEnum.PRIMARY)
            .findAny()
            .orElseThrow();
    int incNumNodesBy = 1;
    PlacementCloud newPlacementCloud =
        expandNumNodes(primaryClusterSpec.getPlacementSpec().getCloudList().get(0), incNumNodesBy);
    ClusterEditSpec clusterEditSpec =
        new ClusterEditSpec()
            .uuid(primaryClusterSpec.getUuid())
            .numNodes(primaryClusterSpec.getNumNodes() + incNumNodesBy)
            .placementSpec(new ClusterPlacementSpec().cloudList(List.of(newPlacementCloud)));
    UniverseEditSpec universeEditSpec =
        new UniverseEditSpec().expectedUniverseVersion(-1).clusters(List.of(clusterEditSpec));
    runEditUniverseV2(universeEditSpec);
  }

  @Test
  public void testEditUniverseV2_failsOnInstanceTypeDrift() throws ApiException {
    Universe.saveDetails(
        universeUuid,
        univ -> {
          UserIntent intent = univ.getUniverseDetails().getPrimaryCluster().userIntent;
          TestUtils.existingProviderInitializer(intent).setInstanceType("c5.4xlarge");
          List<NodeDetails> nodes =
              univ.getUniverseDetails().nodeDetailsSet.stream().collect(Collectors.toList());
          for (int i = 0; i < nodes.size(); i++) {
            NodeDetails n = nodes.get(i);
            n.state = NodeState.Live;
            n.nodeName = "host-n" + i;
            if (n.cloudInfo == null) {
              n.cloudInfo = new com.yugabyte.yw.models.helpers.CloudSpecificInfo();
            }
            n.cloudInfo.instance_type = (i == 1) ? "c5.9xlarge" : "c5.4xlarge";
          }
          univ.setUniverseDetails(univ.getUniverseDetails());
        },
        false);

    UniverseApi api = new UniverseApi();
    UniverseSpec universeSpec = api.getUniverse(customer.getUuid(), universeUuid).getSpec();
    ClusterSpec primaryClusterSpec =
        universeSpec.getClusters().stream()
            .filter(c -> c.getClusterType() == ClusterTypeEnum.PRIMARY)
            .findAny()
            .orElseThrow();
    int incNumNodesBy = 1;
    PlacementCloud newPlacementCloud =
        expandNumNodes(primaryClusterSpec.getPlacementSpec().getCloudList().get(0), incNumNodesBy);
    ClusterEditSpec clusterEditSpec =
        new ClusterEditSpec()
            .uuid(primaryClusterSpec.getUuid())
            .numNodes(primaryClusterSpec.getNumNodes() + incNumNodesBy)
            .placementSpec(new ClusterPlacementSpec().cloudList(List.of(newPlacementCloud)));
    UniverseEditSpec universeEditSpec =
        new UniverseEditSpec().expectedUniverseVersion(-1).clusters(List.of(clusterEditSpec));

    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.EditUniverse);
    when(mockCommissioner.submit(any(TaskType.class), any(UniverseDefinitionTaskParams.class)))
        .thenReturn(fakeTaskUUID);

    ApiException ex =
        assertThrows(
            ApiException.class,
            () -> api.editUniverse(customer.getUuid(), universeUuid, universeEditSpec));
    assertEquals(400, ex.getCode());
    assertTrue(ex.getResponseBody().contains("Instance type metadata is inconsistent"));
    assertTrue(ex.getResponseBody().contains("host-n1"));
    verify(mockCommissioner, never())
        .submit(eq(TaskType.EditUniverse), any(UniverseDefinitionTaskParams.class));
  }

  @Test
  public void testEditUniverseV2Storage() throws ApiException {
    UniverseApi api = new UniverseApi();
    // payload for editing the Universe storage spec
    UniverseSpec universeSpec = api.getUniverse(customer.getUuid(), universeUuid).getSpec();
    ClusterSpec primaryClusterSpec =
        universeSpec.getClusters().stream()
            .filter(c -> c.getClusterType() == ClusterTypeEnum.PRIMARY)
            .findAny()
            .orElseThrow();
    ClusterStorageSpec newStorageSpec =
        primaryClusterSpec
            .getNodeSpec()
            .getStorageSpec()
            .numVolumes(3)
            .volumeSize(65432)
            .storageType(ClusterStorageType.GP3)
            .diskIops(16000)
            .throughput(1000);
    ClusterNodeSpec newNodeSpec = primaryClusterSpec.getNodeSpec().storageSpec(newStorageSpec);
    ClusterEditSpec clusterEditSpec =
        new ClusterEditSpec().uuid(primaryClusterSpec.getUuid()).nodeSpec(newNodeSpec);
    UniverseEditSpec universeEditSpec =
        new UniverseEditSpec().expectedUniverseVersion(-1).clusters(List.of(clusterEditSpec));
    // run the edit universe
    runEditUniverseV2(universeEditSpec);
  }

  @Test
  public void testEditUniverseV2MultiproviderStorage() throws ApiException, IOException {
    setNewUIEnabled();
    UUID multicloudUniverseUuid = setupUniverse(true);
    UniverseApi api = new UniverseApi();
    UniverseSpec universeSpec =
        api.getUniverse(customer.getUuid(), multicloudUniverseUuid).getSpec();
    ClusterSpec primaryClusterSpec =
        universeSpec.getClusters().stream()
            .filter(c -> c.getClusterType() == ClusterTypeEnum.PRIMARY)
            .findAny()
            .orElseThrow();
    ClusterPerProviderSpec existingProviderSpec = primaryClusterSpec.getProviderSpecs().get(0);
    ProviderNodeSpec existingTserverSpec =
        existingProviderSpec.getNodesSpecs().getTserverSpecification();
    ClusterStorageSpec newStorageSpec =
        existingTserverSpec
            .getStorageSpec()
            .numVolumes(3)
            .volumeSize(65432)
            .storageType(ClusterStorageType.GP3)
            .diskIops(16000)
            .throughput(1000);
    ProviderNodeSpec updatedTserverSpec =
        new ProviderNodeSpec()
            .instanceType(existingTserverSpec.getInstanceType())
            .storageSpec(newStorageSpec);
    ClusterPerProviderSpec editProviderSpec =
        new ClusterPerProviderSpec()
            .provider(providerUuid)
            .nodesSpecs(new ProviderRootNodesSpec().tserverSpecification(updatedTserverSpec));
    ClusterEditSpec clusterEditSpec =
        new ClusterEditSpec()
            .uuid(primaryClusterSpec.getUuid())
            .addProviderSpecsItem(editProviderSpec);
    UniverseEditSpec universeEditSpec =
        new UniverseEditSpec().expectedUniverseVersion(-1).clusters(List.of(clusterEditSpec));
    runEditUniverseV2(multicloudUniverseUuid, universeEditSpec);
  }

  @Test
  public void testEditUniverseV2MultiproviderAddProviderSpec() throws ApiException, IOException {
    setNewUIEnabled();
    UUID multicloudUniverseUuid = setupUniverse(true);

    // Create a second cloud provider to add via edit.
    Provider secondProvider = ModelFactory.newProvider(customer, Common.CloudType.gcp, "gcp-2");
    Region region = Region.create(secondProvider, "us-central1", "us-central1", "yb-image");
    AvailabilityZone.createOrThrow(region, "gcp-az-1", "GCP AZ 1", "subnet-1");
    ImageBundleDetails imageDetails = new ImageBundleDetails();
    imageDetails.setArch(Architecture.aarch64);
    imageDetails.setGlobalYbImage("yb-image-global");
    ImageBundle imageBundle =
        ImageBundle.create(secondProvider, "centos-image", imageDetails, true);

    UniverseApi api = new UniverseApi();
    UniverseSpec universeSpec =
        api.getUniverse(customer.getUuid(), multicloudUniverseUuid).getSpec();
    ClusterSpec primaryClusterSpec =
        universeSpec.getClusters().stream()
            .filter(c -> c.getClusterType() == ClusterTypeEnum.PRIMARY)
            .findAny()
            .orElseThrow();
    assertThat(primaryClusterSpec.getProviderSpecs(), hasSize(1));

    ClusterStorageSpec storageSpec =
        new ClusterStorageSpec()
            .numVolumes(2)
            .volumeSize(54321)
            .storageType(ClusterStorageType.GP2);
    ProviderNodeSpec tserverSpec =
        new ProviderNodeSpec().instanceType(ApiUtils.UTIL_INST_TYPE).storageSpec(storageSpec);
    ClusterPerProviderSpec newProviderSpec =
        new ClusterPerProviderSpec()
            .provider(secondProvider.getUuid())
            .imageBundleUuid(imageBundle.getUuid())
            .accessKeyCode(ApiUtils.DEFAULT_ACCESS_KEY_CODE)
            .instanceTags(Map.of("itag1", "ival1"))
            .nodesSpecs(new ProviderRootNodesSpec().tserverSpecification(tserverSpec));
    ClusterEditSpec clusterEditSpec =
        new ClusterEditSpec()
            .uuid(primaryClusterSpec.getUuid())
            .addProviderSpecsItem(newProviderSpec);
    UniverseEditSpec universeEditSpec =
        new UniverseEditSpec().expectedUniverseVersion(-1).clusters(List.of(clusterEditSpec));

    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.EditUniverse);
    when(mockCommissioner.submit(any(TaskType.class), any(UniverseDefinitionTaskParams.class)))
        .thenReturn(fakeTaskUUID);
    when(mockRuntimeConfig.getInt("yb.universe.otel_collector_metrics_port")).thenReturn(8889);

    YBATask editTask =
        api.editUniverse(customer.getUuid(), multicloudUniverseUuid, universeEditSpec);
    assertThat(editTask.getResourceUuid(), is(multicloudUniverseUuid));

    ArgumentCaptor<UniverseConfigureTaskParams> v1EditParamsCapture =
        ArgumentCaptor.forClass(UniverseConfigureTaskParams.class);
    verify(mockCommissioner).submit(eq(TaskType.EditUniverse), v1EditParamsCapture.capture());
    UserIntent userIntent = v1EditParamsCapture.getValue().getPrimaryCluster().userIntent;
    assertThat(userIntent.providerSpecifications, hasSize(2));
    assertThat(userIntent.getProviderSpecification(providerUuid), notNullValue());
    ProviderSpecification addedSpec = userIntent.getProviderSpecification(secondProvider.getUuid());
    assertThat(addedSpec, notNullValue());
    assertThat(addedSpec.getProviderType(), is(Common.CloudType.gcp));
    assertThat(addedSpec.getAccessKeyCode(), is(ApiUtils.DEFAULT_ACCESS_KEY_CODE));
    assertThat(addedSpec.getImageBundleUUID(), is(imageBundle.getUuid()));
    assertThat(
        addedSpec.getNodesSpecs().getTserverSpecification().getInstanceType(),
        is(ApiUtils.UTIL_INST_TYPE));

    com.yugabyte.yba.v2.client.models.Universe v2UniverseResp =
        api.getUniverse(customer.getUuid(), multicloudUniverseUuid);
    validateUniverseEditSpec(
        universeEditSpec, v1EditParamsCapture.getValue(), v2UniverseResp.getSpec());
  }

  @Test
  public void testEditUniverseV2MultiproviderAddUnplacedProviderSpec()
      throws ApiException, IOException {
    setNewUIEnabled();
    UUID multicloudUniverseUuid = setupUniverse(true);
    Provider secondProvider = createUnplacedProvider();

    ClusterSpec primaryClusterSpec = getPrimaryClusterSpec(multicloudUniverseUuid);
    ClusterEditSpec clusterEditSpec =
        new ClusterEditSpec()
            .uuid(primaryClusterSpec.getUuid())
            .addProviderSpecsItem(new ClusterPerProviderSpec().provider(secondProvider.getUuid()));
    UniverseEditSpec universeEditSpec =
        new UniverseEditSpec().expectedUniverseVersion(-1).clusters(List.of(clusterEditSpec));

    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.EditUniverse);
    when(mockCommissioner.submit(any(TaskType.class), any(UniverseDefinitionTaskParams.class)))
        .thenReturn(fakeTaskUUID);
    when(mockRuntimeConfig.getInt("yb.universe.otel_collector_metrics_port")).thenReturn(8889);
    new UniverseApi().editUniverse(customer.getUuid(), multicloudUniverseUuid, universeEditSpec);

    ArgumentCaptor<UniverseConfigureTaskParams> captor =
        ArgumentCaptor.forClass(UniverseConfigureTaskParams.class);
    verify(mockCommissioner).submit(eq(TaskType.EditUniverse), captor.capture());
    UserIntent userIntent = captor.getValue().getPrimaryCluster().userIntent;
    assertNoNodeSettings(userIntent.getProviderSpecification(secondProvider.getUuid()));
  }

  // Root-level node settings become required once an edit places nodes in the provider.
  private void assertPlacingProviderWithoutNodeSettingsRejected(
      UUID targetUniverseUuid, ClusterEditSpec clusterEditSpec) {
    assertEditRejected(
        targetUniverseUuid, clusterEditSpec, "nodesSpecs.tserverSpecification must be set");
  }

  private void assertEditRejected(
      UUID targetUniverseUuid, ClusterEditSpec clusterEditSpec, String expectedError) {
    UniverseEditSpec universeEditSpec =
        new UniverseEditSpec().expectedUniverseVersion(-1).clusters(List.of(clusterEditSpec));
    ApiException ex =
        assertThrows(
            ApiException.class,
            () ->
                new UniverseApi()
                    .editUniverse(customer.getUuid(), targetUniverseUuid, universeEditSpec));
    assertEquals(400, ex.getCode());
    assertThat(ex.getResponseBody(), containsString(expectedError));
    verify(mockCommissioner, never())
        .submit(eq(TaskType.EditUniverse), any(UniverseDefinitionTaskParams.class));
  }

  @Test
  public void testEditUniverseV2AddPlacedProviderSpecWithoutNodeSettings()
      throws ApiException, IOException {
    setNewUIEnabled();
    UUID multiUniverseUuid = setupUniverse(true);
    Provider duplicate = createDuplicateProvider();
    ClusterSpec primaryClusterSpec = getPrimaryClusterSpec(multiUniverseUuid);

    assertPlacingProviderWithoutNodeSettingsRejected(
        multiUniverseUuid,
        new ClusterEditSpec()
            .uuid(primaryClusterSpec.getUuid())
            .addProviderSpecsItem(new ClusterPerProviderSpec().provider(duplicate.getUuid()))
            .partitionsSpec(partitionsMovedToProvider(primaryClusterSpec, duplicate)));
  }

  private void assertPlacingProviderWithStorageRejected(
      ClusterStorageSpec storageSpec, String expectedError) throws ApiException, IOException {
    setNewUIEnabled();
    UUID multiUniverseUuid = setupUniverse(true);
    Provider duplicate = createDuplicateProvider();
    ClusterSpec primaryClusterSpec = getPrimaryClusterSpec(multiUniverseUuid);
    ProviderNodeSpec tserverSpec =
        new ProviderNodeSpec().instanceType(ApiUtils.UTIL_INST_TYPE).storageSpec(storageSpec);

    assertEditRejected(
        multiUniverseUuid,
        new ClusterEditSpec()
            .uuid(primaryClusterSpec.getUuid())
            .addProviderSpecsItem(
                new ClusterPerProviderSpec()
                    .provider(duplicate.getUuid())
                    .accessKeyCode(ApiUtils.DEFAULT_ACCESS_KEY_CODE)
                    .nodesSpecs(new ProviderRootNodesSpec().tserverSpecification(tserverSpec)))
            .partitionsSpec(partitionsMovedToProvider(primaryClusterSpec, duplicate)),
        expectedError);
  }

  @Test
  public void testEditUniverseV2AddPlacedProviderSpecWithoutStorageType()
      throws ApiException, IOException {
    assertPlacingProviderWithStorageRejected(
        new ClusterStorageSpec().numVolumes(1).volumeSize(100), "storageType can't be empty");
  }

  @Test
  public void testEditUniverseV2AddPlacedProviderSpecWithOtherCloudStorageType()
      throws ApiException, IOException {
    assertPlacingProviderWithStorageRejected(
        new ClusterStorageSpec()
            .numVolumes(1)
            .volumeSize(100)
            .storageType(ClusterStorageType.PERSISTENT),
        "is not compatible with storage type Persistent");
  }

  // The provider was added without node settings earlier; this edit only changes the placement.
  @Test
  public void testEditUniverseV2PlaceStoredProviderSpecWithoutNodeSettings()
      throws ApiException, IOException {
    Provider duplicate = createDuplicateProvider();
    UUID multiUniverseUuid = setupUniverseWithUnplacedProvider(duplicate);
    ClusterSpec primaryClusterSpec = getPrimaryClusterSpec(multiUniverseUuid);

    assertPlacingProviderWithoutNodeSettingsRejected(
        multiUniverseUuid,
        new ClusterEditSpec()
            .uuid(primaryClusterSpec.getUuid())
            .partitionsSpec(partitionsMovedToProvider(primaryClusterSpec, duplicate)));
  }

  // A universe that runs nodes with a spec that edits accepted before they checked provider specs:
  // tserver settings at the region level only, and no storage type.
  private UUID setupUniverseWithUncheckedProviderSpec() throws ApiException, IOException {
    setNewUIEnabled();
    UUID multiUniverseUuid = setupUniverse(true);
    Universe.saveDetails(
        multiUniverseUuid,
        univ -> {
          UniverseDefinitionTaskParams details = univ.getUniverseDetails();
          HierarchicalNodesSpec.RootNodesSpec root =
              details
                  .getPrimaryCluster()
                  .userIntent
                  .getProviderSpecification(providerUuid)
                  .getNodesSpecs();
          HierarchicalNodesSpec.NodeSpec tserver = root.getTserverSpecification();
          tserver.getDeviceInfo().storageType = null;
          for (Region region : Region.getByProvider(providerUuid)) {
            root.getOrCreateDescendant(region.getCode()).setTserverSpecification(tserver.clone());
          }
          root.setTserverSpecification(null);
          int idx = 0;
          for (NodeDetails node : details.nodeDetailsSet) {
            node.state = NodeState.Live;
            node.nodeName = "host-n" + ++idx;
          }
          univ.setUniverseDetails(details);
        },
        false);
    return multiUniverseUuid;
  }

  @Test
  public void testEditUniverseV2DedicatedMastersWithoutMasterSettings()
      throws ApiException, IOException {
    UUID multiUniverseUuid = setupUniverseWithUncheckedProviderSpec();

    assertEditRejected(
        multiUniverseUuid,
        new ClusterEditSpec()
            .uuid(getPrimaryClusterSpec(multiUniverseUuid).getUuid())
            .dedicatedNodes(true),
        "Specify instance type and device info for master nodes");
  }

  @Test
  public void testEditUniverseV2ExpandProviderWithUncheckedStoredSpec()
      throws ApiException, IOException {
    UUID multiUniverseUuid = setupUniverseWithUncheckedProviderSpec();
    ClusterSpec primaryClusterSpec = getPrimaryClusterSpec(multiUniverseUuid);
    List<ClusterPartitionSpec> partitions = primaryClusterSpec.getPartitionsSpec();
    PlacementAZ az =
        partitions
            .get(0)
            .getPlacement()
            .getCloudList()
            .get(0)
            .getRegionList()
            .get(0)
            .getAzList()
            .get(0);
    az.setNumNodesInAz(az.getNumNodesInAz() + 1);

    UniverseConfigureTaskParams params =
        submitEdit(
            multiUniverseUuid,
            new ClusterEditSpec()
                .uuid(primaryClusterSpec.getUuid())
                .numNodes(primaryClusterSpec.getNumNodes() + 1)
                .partitionsSpec(partitions));

    assertThat(
        params.nodeDetailsSet.stream().filter(n -> n.state == NodeState.ToBeAdded).count(), is(1L));
  }

  @Test
  public void testEditUniverseV2AddPlacedProviderSpecWithRegionSettingsOnly()
      throws ApiException, IOException {
    setNewUIEnabled();
    UUID multiUniverseUuid = setupUniverse(true);
    Provider duplicate = createDuplicateProvider();
    ClusterSpec primaryClusterSpec = getPrimaryClusterSpec(multiUniverseUuid);
    ProviderNodeSpec tserverSpec =
        new ProviderNodeSpec()
            .instanceType(ApiUtils.UTIL_INST_TYPE)
            .storageSpec(
                new ClusterStorageSpec()
                    .numVolumes(1)
                    .volumeSize(100)
                    .storageType(ClusterStorageType.GP2));
    ProviderRootNodesSpec nodesSpecs = new ProviderRootNodesSpec();
    for (Region region : Region.getByProvider(duplicate.getUuid())) {
      nodesSpecs.addRegionNodesSpecsItem(
          new ProviderRegionNodesSpec()
              .regionCode(region.getCode())
              .tserverSpecification(tserverSpec));
    }

    assertPlacingProviderWithoutNodeSettingsRejected(
        multiUniverseUuid,
        new ClusterEditSpec()
            .uuid(primaryClusterSpec.getUuid())
            .addProviderSpecsItem(
                new ClusterPerProviderSpec()
                    .provider(duplicate.getUuid())
                    .accessKeyCode(ApiUtils.DEFAULT_ACCESS_KEY_CODE)
                    .nodesSpecs(nodesSpecs))
            .partitionsSpec(partitionsMovedToProvider(primaryClusterSpec, duplicate)));
  }

  private UniverseConfigureTaskParams submitEdit(
      UUID targetUniverseUuid, ClusterEditSpec clusterEditSpec) throws ApiException {
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.EditUniverse);
    when(mockCommissioner.submit(any(TaskType.class), any(UniverseDefinitionTaskParams.class)))
        .thenReturn(fakeTaskUUID);
    when(mockRuntimeConfig.getInt("yb.universe.otel_collector_metrics_port")).thenReturn(8889);
    new UniverseApi()
        .editUniverse(
            customer.getUuid(),
            targetUniverseUuid,
            new UniverseEditSpec().expectedUniverseVersion(-1).addClustersItem(clusterEditSpec));
    ArgumentCaptor<UniverseConfigureTaskParams> captor =
        ArgumentCaptor.forClass(UniverseConfigureTaskParams.class);
    verify(mockCommissioner).submit(eq(TaskType.EditUniverse), captor.capture());
    return captor.getValue();
  }

  // The partitions of the primary cluster, with the first one moved to the same region of the given
  // provider, a copy of the current one. Any other region would duplicate another partition's
  // zones.
  private List<ClusterPartitionSpec> partitionsMovedToProvider(
      ClusterSpec primaryClusterSpec, Provider target) {
    List<ClusterPartitionSpec> partitions = primaryClusterSpec.getPartitionsSpec();
    ClusterPartitionSpec moved = partitions.get(0);
    moved.setPlacement(
        new ClusterPlacementSpec()
            .cloudList(
                List.of(
                    placementFromProvider(target.getUuid(), 0, 5, moved.getReplicationFactor()))));
    return partitions;
  }

  private ClusterSpec getPrimaryClusterSpec(UUID targetUniverseUuid) throws ApiException {
    return new UniverseApi()
        .getUniverse(customer.getUuid(), targetUniverseUuid).getSpec().getClusters().stream()
            .filter(c -> c.getClusterType() == ClusterTypeEnum.PRIMARY)
            .findAny()
            .orElseThrow();
  }

  // The partitions of the primary cluster, with the partition placed in the removed provider moved
  // to the next region of the remaining provider.
  private List<ClusterPartitionSpec> partitionsWithoutProvider(
      ClusterSpec primaryClusterSpec, Provider removed) {
    List<ClusterPartitionSpec> partitions = primaryClusterSpec.getPartitionsSpec();
    ClusterPartitionSpec moved =
        partitions.stream()
            .filter(
                p ->
                    p.getPlacement().getCloudList().stream()
                        .anyMatch(c -> c.getUuid().equals(removed.getUuid())))
            .findAny()
            .orElseThrow();
    moved.setPlacement(
        new ClusterPlacementSpec()
            .cloudList(
                List.of(placementFromProvider(providerUuid, 1, 6, moved.getReplicationFactor()))));
    return partitions;
  }

  @Test
  public void testEditUniverseV2MultiproviderRemoveProviderSpec() throws ApiException, IOException {
    Provider unplaced = createUnplacedProvider();
    UUID multiUniverseUuid = setupUniverseWithUnplacedProvider(unplaced);
    ClusterSpec primaryClusterSpec = getPrimaryClusterSpec(multiUniverseUuid);
    int specsBefore = primaryClusterSpec.getProviderSpecs().size();
    ClusterEditSpec clusterEditSpec =
        new ClusterEditSpec()
            .uuid(primaryClusterSpec.getUuid())
            .addRemoveProviderSpecsItem(unplaced.getUuid());
    UniverseEditSpec universeEditSpec =
        new UniverseEditSpec().expectedUniverseVersion(-1).clusters(List.of(clusterEditSpec));

    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.EditUniverse);
    when(mockCommissioner.submit(any(TaskType.class), any(UniverseDefinitionTaskParams.class)))
        .thenReturn(fakeTaskUUID);
    new UniverseApi().editUniverse(customer.getUuid(), multiUniverseUuid, universeEditSpec);

    ArgumentCaptor<UniverseConfigureTaskParams> captor =
        ArgumentCaptor.forClass(UniverseConfigureTaskParams.class);
    verify(mockCommissioner).submit(eq(TaskType.EditUniverse), captor.capture());
    UserIntent userIntent = captor.getValue().getPrimaryCluster().userIntent;
    assertThat(userIntent.providerSpecifications, hasSize(specsBefore - 1));
    assertThat(userIntent.getProviderSpecification(unplaced.getUuid()), nullValue());
  }

  // Moving the placement off the provider in the same edit is not enough: the edit task that
  // removes the provider's nodes still needs its spec.
  @Test
  public void testEditUniverseV2RemoveProviderSpecWithNodes() throws ApiException, IOException {
    setNewUIEnabled();
    Provider duplicate = createDuplicateProvider();
    UUID multiUniverseUuid = setupMultiproviderUniverse(duplicate);
    ClusterSpec primaryClusterSpec = getPrimaryClusterSpec(multiUniverseUuid);
    ClusterEditSpec clusterEditSpec =
        new ClusterEditSpec()
            .uuid(primaryClusterSpec.getUuid())
            .addRemoveProviderSpecsItem(duplicate.getUuid())
            .partitionsSpec(partitionsWithoutProvider(primaryClusterSpec, duplicate));
    UniverseEditSpec universeEditSpec =
        new UniverseEditSpec().expectedUniverseVersion(-1).clusters(List.of(clusterEditSpec));

    ApiException ex =
        assertThrows(
            ApiException.class,
            () ->
                new UniverseApi()
                    .editUniverse(customer.getUuid(), multiUniverseUuid, universeEditSpec));
    assertEquals(409, ex.getCode());
    assertThat(ex.getResponseBody(), containsString("still has nodes in it"));
    verify(mockCommissioner, never())
        .submit(eq(TaskType.EditUniverse), any(UniverseDefinitionTaskParams.class));
  }

  @Test
  public void testEditUniverseV2RemoveProviderSpecStillInPlacement()
      throws ApiException, IOException {
    setNewUIEnabled();
    Provider duplicate = createDuplicateProvider();
    UUID multiUniverseUuid = setupMultiproviderUniverse(duplicate);
    // Drop the provider's nodes, so only the placement still uses it.
    Universe.saveDetails(
        multiUniverseUuid,
        u ->
            u.getUniverseDetails()
                .nodeDetailsSet
                .removeIf(
                    n -> Util.getProviderByAz(n.azUuid).getUuid().equals(duplicate.getUuid())));
    ClusterSpec primaryClusterSpec = getPrimaryClusterSpec(multiUniverseUuid);
    ClusterEditSpec clusterEditSpec =
        new ClusterEditSpec()
            .uuid(primaryClusterSpec.getUuid())
            .addRemoveProviderSpecsItem(duplicate.getUuid());
    UniverseEditSpec universeEditSpec =
        new UniverseEditSpec().expectedUniverseVersion(-1).clusters(List.of(clusterEditSpec));

    ApiException ex =
        assertThrows(
            ApiException.class,
            () ->
                new UniverseApi()
                    .editUniverse(customer.getUuid(), multiUniverseUuid, universeEditSpec));
    assertEquals(400, ex.getCode());
    assertThat(ex.getResponseBody(), containsString("still uses its zones"));
    verify(mockCommissioner, never())
        .submit(eq(TaskType.EditUniverse), any(UniverseDefinitionTaskParams.class));
  }

  @Test
  public void testEditUniverseV2RemoveUnknownProviderSpec() throws ApiException, IOException {
    setNewUIEnabled();
    Provider unplaced = createUnplacedProvider();
    UUID multiUniverseUuid = setupMultiproviderUniverse(createDuplicateProvider());
    ClusterSpec primaryClusterSpec = getPrimaryClusterSpec(multiUniverseUuid);
    ClusterEditSpec clusterEditSpec =
        new ClusterEditSpec()
            .uuid(primaryClusterSpec.getUuid())
            .addRemoveProviderSpecsItem(unplaced.getUuid());
    UniverseEditSpec universeEditSpec =
        new UniverseEditSpec().expectedUniverseVersion(-1).clusters(List.of(clusterEditSpec));

    ApiException ex =
        assertThrows(
            ApiException.class,
            () ->
                new UniverseApi()
                    .editUniverse(customer.getUuid(), multiUniverseUuid, universeEditSpec));
    assertEquals(404, ex.getCode());
    assertThat(ex.getResponseBody(), containsString("has no provider spec for provider"));
  }

  @Test
  public void testEditUniverseV2RemoveAllProviderSpecs() throws ApiException, IOException {
    setNewUIEnabled();
    Provider duplicate = createDuplicateProvider();
    UUID multiUniverseUuid = setupMultiproviderUniverse(duplicate);
    ClusterSpec primaryClusterSpec = getPrimaryClusterSpec(multiUniverseUuid);
    ClusterEditSpec clusterEditSpec =
        new ClusterEditSpec()
            .uuid(primaryClusterSpec.getUuid())
            .removeProviderSpecs(List.of(providerUuid, duplicate.getUuid()));
    UniverseEditSpec universeEditSpec =
        new UniverseEditSpec().expectedUniverseVersion(-1).clusters(List.of(clusterEditSpec));

    ApiException ex =
        assertThrows(
            ApiException.class,
            () ->
                new UniverseApi()
                    .editUniverse(customer.getUuid(), multiUniverseUuid, universeEditSpec));
    assertEquals(400, ex.getCode());
    assertThat(ex.getResponseBody(), containsString("Cannot remove every provider spec"));
  }

  @Test
  public void testEditUniverseV2RemoveAndEditSameProviderSpec() throws ApiException, IOException {
    setNewUIEnabled();
    Provider duplicate = createDuplicateProvider();
    UUID multiUniverseUuid = setupMultiproviderUniverse(duplicate);
    ClusterSpec primaryClusterSpec = getPrimaryClusterSpec(multiUniverseUuid);
    ClusterPerProviderSpec duplicateSpec =
        primaryClusterSpec.getProviderSpecs().stream()
            .filter(p -> p.getProvider().equals(duplicate.getUuid()))
            .findAny()
            .orElseThrow();
    ClusterEditSpec clusterEditSpec =
        new ClusterEditSpec()
            .uuid(primaryClusterSpec.getUuid())
            .addProviderSpecsItem(duplicateSpec)
            .addRemoveProviderSpecsItem(duplicate.getUuid());
    UniverseEditSpec universeEditSpec =
        new UniverseEditSpec().expectedUniverseVersion(-1).clusters(List.of(clusterEditSpec));

    ApiException ex =
        assertThrows(
            ApiException.class,
            () ->
                new UniverseApi()
                    .editUniverse(customer.getUuid(), multiUniverseUuid, universeEditSpec));
    assertEquals(400, ex.getCode());
    assertThat(
        ex.getResponseBody(),
        containsString("is both in provider_specs and remove_provider_specs"));
  }

  @Test
  public void testEditUniverseV2Regions() throws ApiException {
    UniverseApi api = new UniverseApi();
    // payload for editing the Universe regions
    UniverseSpec universeSpec = api.getUniverse(customer.getUuid(), universeUuid).getSpec();
    ClusterSpec primaryClusterSpec =
        universeSpec.getClusters().stream()
            .filter(c -> c.getClusterType() == ClusterTypeEnum.PRIMARY)
            .findAny()
            .orElseThrow();

    List<Region> regions = Region.getByProvider(providerUuid);
    List<UUID> allRegionUuids = regions.stream().map(r -> r.getUuid()).collect(Collectors.toList());
    ClusterProviderEditSpec newProviderSpec =
        new ClusterProviderEditSpec().regionList(allRegionUuids);
    ClusterEditSpec clusterEditSpec =
        new ClusterEditSpec().uuid(primaryClusterSpec.getUuid()).providerSpec(newProviderSpec);
    UniverseEditSpec universeEditSpec =
        new UniverseEditSpec().expectedUniverseVersion(-1).clusters(List.of(clusterEditSpec));
    // run the edit universe
    runEditUniverseV2(universeEditSpec);
  }

  @Test
  public void testEditUniverseV2DisableDedicatedNodes() throws ApiException {
    Universe.saveDetails(
        universeUuid,
        univ -> {
          UserIntent intent = univ.getUniverseDetails().getPrimaryCluster().userIntent;
          intent.dedicatedNodes = true;
          intent.masterInstanceType = "m5.large";
          intent.masterDeviceInfo = ApiUtils.getDummyDeviceInfo(1, 100);

          UUID azUUID =
              univ.getUniverseDetails()
                  .getPrimaryCluster()
                  .getOverallPlacement()
                  .azStream()
                  .map(az -> az.uuid)
                  .findFirst()
                  .get();
          UniverseDefinitionTaskParams.UserIntentOverrides o =
              new UniverseDefinitionTaskParams.UserIntentOverrides();
          UniverseDefinitionTaskParams.AZOverrides az =
              new UniverseDefinitionTaskParams.AZOverrides();
          az.updatePerProcess(ServerType.TSERVER, ppd -> ppd.setInstanceType("overriden"));
          o.setAzOverrides(Map.of(azUUID, az));

          UniverseDefinitionTaskParams.PerProcessDetails ppd =
              new UniverseDefinitionTaskParams.PerProcessDetails();
          ppd.setDeviceInfo(intent.masterDeviceInfo);
          o.setPerProcess(
              Map.of(
                  ServerType.TSERVER,
                  new UniverseDefinitionTaskParams.PerProcessDetails(),
                  ServerType.MASTER,
                  ppd));
          intent.setUserIntentOverrides(o);
          univ.setUniverseDetails(univ.getUniverseDetails());
        },
        false);

    UniverseApi api = new UniverseApi();
    UniverseSpec universeSpec = api.getUniverse(customer.getUuid(), universeUuid).getSpec();
    ClusterSpec primaryClusterSpec =
        universeSpec.getClusters().stream()
            .filter(c -> c.getClusterType() == ClusterTypeEnum.PRIMARY)
            .findAny()
            .orElseThrow();

    ClusterNodeSpec nodeSpec = new ClusterNodeSpec().dedicatedNodes(false);
    ClusterEditSpec clusterEditSpec =
        new ClusterEditSpec().uuid(primaryClusterSpec.getUuid()).nodeSpec(nodeSpec);
    UniverseEditSpec universeEditSpec =
        new UniverseEditSpec().expectedUniverseVersion(-1).clusters(List.of(clusterEditSpec));

    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.EditUniverse);
    when(mockCommissioner.submit(any(TaskType.class), any(UniverseDefinitionTaskParams.class)))
        .thenReturn(fakeTaskUUID);
    when(mockRuntimeConfig.getInt("yb.universe.otel_collector_metrics_port")).thenReturn(8889);

    YBATask editTask = api.editUniverse(customer.getUuid(), universeUuid, universeEditSpec);
    assertThat(editTask.getResourceUuid(), is(universeUuid));

    ArgumentCaptor<UniverseConfigureTaskParams> v1EditParamsCapture =
        ArgumentCaptor.forClass(UniverseConfigureTaskParams.class);
    verify(mockCommissioner).submit(eq(TaskType.EditUniverse), v1EditParamsCapture.capture());
    Cluster primaryCluster = v1EditParamsCapture.getValue().getPrimaryCluster();
    assertThat(primaryCluster.userIntent.dedicatedNodes, is(false));
    assertThat(primaryCluster.userIntent.masterInstanceType, is(nullValue()));
    assertThat(primaryCluster.userIntent.masterDeviceInfo, is(nullValue()));
    assertTrue(
        MapUtils.isEmpty(primaryCluster.userIntent.getUserIntentOverrides().getPerProcess()));
  }

  // Makes the primary of a multicloud universe dedicated, with master settings at every level of
  // the provider spec.
  private void setDedicatedWithMasterSpecs(UUID targetUniverseUuid) {
    Region region = Region.getByProvider(providerUuid).get(0);
    Universe.saveDetails(
        targetUniverseUuid,
        univ -> {
          UniverseDefinitionTaskParams details = univ.getUniverseDetails();
          UserIntent intent = details.getPrimaryCluster().userIntent;
          intent.dedicatedNodes = true;
          HierarchicalNodesSpec.RootNodesSpec root =
              intent.getProviderSpecification(providerUuid).getNodesSpecs();
          HierarchicalNodesSpec.NodeSpec master = root.getOrCreateMasterSpec();
          master.setInstanceType(ApiUtils.UTIL_INST_TYPE);
          master.setDeviceInfo(ApiUtils.getDummyDeviceInfo(1, 100));
          master.setCgroupSize(1024);
          ProxyConfig proxyConfig = new ProxyConfig();
          proxyConfig.setHttpProxy("http://proxy:8080");
          master.setBackupProxyConfig(proxyConfig);
          HierarchicalNodesSpec.RegionNodesSpec regionSpec =
              root.getOrCreateDescendant(region.getCode());
          regionSpec.getOrCreateMasterSpec().setCgroupSize(2048);
          regionSpec
              .getOrCreateDescendant(region.getAllZones().get(0).getCode())
              .getOrCreateMasterSpec()
              .setCgroupSize(4096);
          univ.setUniverseDetails(details);
        },
        false);
  }

  private void assertNoMasterSpecs(ProviderSpecification spec) {
    HierarchicalNodesSpec.RootNodesSpec root = spec.getNodesSpecs();
    assertThat(root.getTserverSpecification().getInstanceType(), notNullValue());
    assertThat(root.getMasterSpecification(), nullValue());
    // The region and zone held only master settings.
    assertTrue(root.getRegionNodesSpecs() == null || root.getRegionNodesSpecs().isEmpty());
  }

  @Test
  public void testEditUniverseV2MultiproviderDisableDedicatedNodes()
      throws ApiException, IOException {
    setNewUIEnabled();
    UUID multiUniverseUuid = setupUniverse(true);
    setDedicatedWithMasterSpecs(multiUniverseUuid);
    UserIntent userIntent =
        submitEdit(
                multiUniverseUuid,
                new ClusterEditSpec()
                    .uuid(getPrimaryClusterSpec(multiUniverseUuid).getUuid())
                    .dedicatedNodes(false))
            .getPrimaryCluster()
            .userIntent;
    assertFalse(userIntent.dedicatedNodes);
    assertNoMasterSpecs(userIntent.getProviderSpecification(providerUuid));
  }

  @Test
  public void testAddReadReplicaToMultiproviderDedicatedPrimary() throws ApiException, IOException {
    setNewUIEnabled();
    UUID multiUniverseUuid = setupUniverse(true);
    setDedicatedWithMasterSpecs(multiUniverseUuid);

    ProviderSpecification spec =
        addReadReplicaProviderSpec(
            multiUniverseUuid,
            getReadReplicaClusterAddSpec(),
            Provider.getOrBadRequest(providerUuid));

    assertNoMasterSpecs(spec);
  }

  @Test
  public void testEditUniverseV2InstanceType() throws ApiException {
    UniverseApi api = new UniverseApi();
    // payload for editing the Universe instance type
    UniverseSpec universeSpec = api.getUniverse(customer.getUuid(), universeUuid).getSpec();
    ClusterSpec primaryClusterSpec =
        universeSpec.getClusters().stream()
            .filter(c -> c.getClusterType() == ClusterTypeEnum.PRIMARY)
            .findAny()
            .orElseThrow();

    ClusterNodeSpec newNodeSpec = primaryClusterSpec.getNodeSpec().instanceType("c5.large");
    ClusterEditSpec clusterEditSpec =
        new ClusterEditSpec().uuid(primaryClusterSpec.getUuid()).nodeSpec(newNodeSpec);
    UniverseEditSpec universeEditSpec =
        new UniverseEditSpec().expectedUniverseVersion(-1).clusters(List.of(clusterEditSpec));
    // run the edit universe
    runEditUniverseV2(universeEditSpec);
  }

  @Test
  public void testEditUniverseV2InstanceTags() throws ApiException {
    UniverseApi api = new UniverseApi();
    // payload for editing the Universe instance type
    UniverseSpec universeSpec = api.getUniverse(customer.getUuid(), universeUuid).getSpec();
    ClusterSpec primaryClusterSpec =
        universeSpec.getClusters().stream()
            .filter(c -> c.getClusterType() == ClusterTypeEnum.PRIMARY)
            .findAny()
            .orElseThrow();
    ClusterEditSpec clusterEditSpec =
        new ClusterEditSpec()
            .uuid(primaryClusterSpec.getUuid())
            .instanceTags(Map.of("tag1", "value1", "tag2", "value2"));
    UniverseEditSpec universeEditSpec =
        new UniverseEditSpec().expectedUniverseVersion(-1).clusters(List.of(clusterEditSpec));
    // run the edit universe
    runEditUniverseV2(universeEditSpec);
  }

  @Test
  public void testEditUniverseV2CommunicationPorts() throws ApiException {
    UniverseApi api = new UniverseApi();
    UniverseSpec universeSpec = api.getUniverse(customer.getUuid(), universeUuid).getSpec();
    ClusterSpec primaryClusterSpec =
        universeSpec.getClusters().stream()
            .filter(c -> c.getClusterType() == ClusterTypeEnum.PRIMARY)
            .findAny()
            .orElseThrow();
    ClusterEditSpec clusterEditSpec = new ClusterEditSpec().uuid(primaryClusterSpec.getUuid());
    CommunicationPortsSpec communicationPortsSpec =
        new CommunicationPortsSpec()
            .masterHttpPort(1234)
            .masterRpcPort(1235)
            .tserverHttpPort(5678)
            .tserverRpcPort(5679)
            .nodeExporterPort(9301)
            .otelCollectorMetricsPort(8890)
            .redisServerHttpPort(11001)
            .redisServerRpcPort(6380)
            .ybControllerHttpPort(14001)
            .ybControllerRpcPort(18019)
            .yqlServerHttpPort(12001)
            .yqlServerRpcPort(9043)
            .ysqlServerHttpPort(13001)
            .ysqlServerRpcPort(5434)
            .internalYsqlServerRpcPort(6434);
    UniverseEditSpec universeEditSpec =
        new UniverseEditSpec()
            .expectedUniverseVersion(-1)
            .clusters(List.of(clusterEditSpec))
            .networkingSpec(
                new UniverseNetworkingSpec()
                    .assignPublicIp(universeSpec.getNetworkingSpec().getAssignPublicIp())
                    .assignStaticPublicIp(
                        universeSpec.getNetworkingSpec().getAssignStaticPublicIp())
                    .enableIpv6(universeSpec.getNetworkingSpec().getEnableIpv6())
                    .communicationPorts(communicationPortsSpec));
    runEditUniverseV2(universeEditSpec);
  }

  // Sends raw JSON with one port only, so no client model can fill in the other fields.
  @Test
  public void testEditUniverseV2KeepsPortsTheRequestLeavesOut() throws ApiException {
    runEditKeepsPortsTheRequestLeavesOut(false);
  }

  // A placement edit on a universe with partitions maps the request onto the universe first.
  @Test
  public void testEditUniverseV2PlacementEditKeepsPortsTheRequestLeavesOut() throws ApiException {
    when(mockRuntimeConfig.getBoolean(GlobalConfKeys.editUniverseV2UiEnabled.getKey()))
        .thenReturn(true);
    runEditKeepsPortsTheRequestLeavesOut(true);
  }

  private void runEditKeepsPortsTheRequestLeavesOut(boolean sendPlacement) throws ApiException {
    Universe.saveDetails(
        universeUuid,
        univ -> {
          UniverseDefinitionTaskParams details = univ.getUniverseDetails();
          details.communicationPorts.otelCollectorMetricsPort = 8899;
          details.clusters.forEach(c -> c.userIntent.assignPublicIP = false);
          if (sendPlacement) {
            PartitionInfo partition = new PartitionInfo();
            partition.setDefaultPartition(true);
            partition.setUuid(UUID.randomUUID());
            partition.setName("Default");
            partition.setPlacement(details.getPrimaryCluster().getOverallPlacement());
            partition.setReplicationFactor(
                details.getPrimaryCluster().userIntent.replicationFactor);
            details.getPrimaryCluster().setPartitions(List.of(partition));
          }
          univ.setUniverseDetails(details);
        });
    UniverseSpec universeSpec =
        new UniverseApi().getUniverse(customer.getUuid(), universeUuid).getSpec();
    UUID primaryUuid =
        universeSpec.getClusters().stream()
            .filter(c -> c.getClusterType() == ClusterTypeEnum.PRIMARY)
            .findAny()
            .orElseThrow()
            .getUuid();
    ObjectNode body = Json.newObject().put("expected_universe_version", -1);
    ObjectNode cluster = body.putArray("clusters").addObject().put("uuid", primaryUuid.toString());
    if (sendPlacement) {
      JsonNode current =
          Json.parse(
              contentAsString(
                  doRequestWithAuthToken(
                      "GET",
                      "/api/v2/customers/" + customer.getUuid() + "/universes/" + universeUuid,
                      authToken)));
      for (JsonNode c : current.path("spec").path("clusters")) {
        if (primaryUuid.toString().equals(c.path("uuid").asText())) {
          cluster.set("placement_spec", c.get("placement_spec"));
        }
      }
      assertNotNull(cluster.get("placement_spec"));
    }
    body.putObject("networking_spec")
        .putObject("communication_ports")
        .put("master_http_port", 1234);
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.EditUniverse);
    when(mockCommissioner.submit(any(TaskType.class), any(UniverseDefinitionTaskParams.class)))
        .thenReturn(fakeTaskUUID);

    Result result =
        doRequestWithAuthTokenAndBody(
            "PUT",
            "/api/v2/customers/" + customer.getUuid() + "/universes/" + universeUuid,
            authToken,
            body);
    assertOk(result);
    ArgumentCaptor<UniverseConfigureTaskParams> captor =
        ArgumentCaptor.forClass(UniverseConfigureTaskParams.class);
    verify(mockCommissioner).submit(eq(TaskType.EditUniverse), captor.capture());
    assertEquals(1234, captor.getValue().communicationPorts.masterHttpPort);
    assertEquals(8899, captor.getValue().communicationPorts.otelCollectorMetricsPort);
    assertFalse(captor.getValue().getPrimaryCluster().userIntent.assignPublicIP);
  }

  @Test
  public void testEditUniverseV2EnableExposingService() throws ApiException {
    UniverseApi api = new UniverseApi();
    UniverseSpec universeSpec = api.getUniverse(customer.getUuid(), universeUuid).getSpec();
    ClusterSpec primaryClusterSpec =
        universeSpec.getClusters().stream()
            .filter(c -> c.getClusterType() == ClusterTypeEnum.PRIMARY)
            .findAny()
            .orElseThrow();
    // Create payload sets EXPOSED; edit to UNEXPOSED to verify the field is mutable.
    assertThat(
        primaryClusterSpec.getNetworkingSpec().getEnableExposingService(),
        is(ExposingServiceState.EXPOSED));
    ClusterEditSpec clusterEditSpec =
        new ClusterEditSpec()
            .uuid(primaryClusterSpec.getUuid())
            .networkingSpec(
                new ClusterNetworkingEditSpec()
                    .enableExposingService(ExposingServiceState.UNEXPOSED));
    UniverseEditSpec universeEditSpec =
        new UniverseEditSpec().expectedUniverseVersion(-1).clusters(List.of(clusterEditSpec));
    runEditUniverseV2(universeEditSpec);
  }

  @Test
  public void testEditUniverseV2KeepsTheDnsNamesItLeavesOut() throws ApiException {
    List<String> names = List.of("db.example.com", "*.db.example.com");
    Universe.saveDetails(
        universeUuid,
        u -> {
          UserIntent.ManagedLoadBalancerConfig lb = new UserIntent.ManagedLoadBalancerConfig();
          lb.setEnablePrivate(true);
          lb.setDnsNames(names);
          u.getUniverseDetails().getPrimaryCluster().userIntent.setManagedLoadBalancer(lb);
        });
    UUID clusterUuid =
        Universe.getOrBadRequest(universeUuid).getUniverseDetails().getPrimaryCluster().uuid;
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.EditUniverse);
    when(mockCommissioner.submit(any(TaskType.class), any(UniverseDefinitionTaskParams.class)))
        .thenReturn(fakeTaskUUID);

    // A client that sets only enable_private, which the spec requires.
    new UniverseApi()
        .editUniverse(
            customer.getUuid(),
            universeUuid,
            new UniverseEditSpec()
                .expectedUniverseVersion(-1)
                .clusters(
                    List.of(
                        new ClusterEditSpec()
                            .uuid(clusterUuid)
                            .networkingSpec(
                                new ClusterNetworkingEditSpec()
                                    .managedLoadBalancer(
                                        new ManagedLoadBalancerSpec().enablePrivate(true))))));

    ArgumentCaptor<UniverseDefinitionTaskParams> params =
        ArgumentCaptor.forClass(UniverseDefinitionTaskParams.class);
    verify(mockCommissioner).submit(eq(TaskType.EditUniverse), params.capture());
    assertEquals(
        names,
        params.getValue().getPrimaryCluster().userIntent.getManagedLoadBalancer().getDnsNames());
  }

  @Test
  public void testEditUniverseV2GeoPartitions() throws ApiException {
    UniverseApi api = new UniverseApi();
    // payload for editing the Universe storage spec
    UniverseSpec universeSpec = api.getUniverse(customer.getUuid(), universeUuid).getSpec();
    ClusterSpec primaryClusterSpec =
        universeSpec.getClusters().stream()
            .filter(c -> c.getClusterType() == ClusterTypeEnum.PRIMARY)
            .findAny()
            .orElseThrow();
    when(mockRuntimeConfig.getBoolean(GlobalConfKeys.editUniverseV2UiEnabled.getKey()))
        .thenReturn(true);
    List<ClusterPartitionSpec> geoPartitionSpec =
        getUniverseCreateSpecV2Geo(false).getSpec().getClusters().get(0).getPartitionsSpec();
    ClusterEditSpec clusterEditSpec =
        new ClusterEditSpec().uuid(primaryClusterSpec.getUuid()).partitionsSpec(geoPartitionSpec);
    UniverseEditSpec universeEditSpec =
        new UniverseEditSpec().expectedUniverseVersion(-1).clusters(List.of(clusterEditSpec));
    // run the edit universe
    runEditUniverseV2(universeEditSpec);
  }

  @Test
  public void testEditUniverseV2GeoPrimaryInitsReadReplicaDefaultPartition() throws ApiException {
    Cluster readReplicaCluster = addReadReplicaInDB(Region.getByProvider(providerUuid).get(0));
    assertTrue(CollectionUtils.isEmpty(readReplicaCluster.getPartitions()));
    setNewUIEnabled();
    UniverseSpec universeSpec =
        new UniverseApi().getUniverse(customer.getUuid(), universeUuid).getSpec();
    List<ClusterPartitionSpec> geoPartitionSpec =
        getUniverseCreateSpecV2Geo(false).getSpec().getClusters().get(0).getPartitionsSpec();
    ClusterEditSpec primaryEditSpec =
        new ClusterEditSpec()
            .uuid(getPrimaryClusterSpec(universeSpec).getUuid())
            .partitionsSpec(geoPartitionSpec);
    // The read replica is edited without partitions of its own.
    ClusterEditSpec rrEditSpec =
        new ClusterEditSpec()
            .uuid(readReplicaCluster.uuid)
            .numNodes(readReplicaCluster.userIntent.numNodes);
    UniverseEditSpec universeEditSpec =
        new UniverseEditSpec()
            .expectedUniverseVersion(-1)
            .clusters(List.of(primaryEditSpec, rrEditSpec));
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.EditUniverse);
    when(mockCommissioner.submit(any(TaskType.class), any(UniverseDefinitionTaskParams.class)))
        .thenReturn(fakeTaskUUID);

    new UniverseApi().editUniverse(customer.getUuid(), universeUuid, universeEditSpec);

    ArgumentCaptor<UniverseConfigureTaskParams> captor =
        ArgumentCaptor.forClass(UniverseConfigureTaskParams.class);
    verify(mockCommissioner).submit(eq(TaskType.EditUniverse), captor.capture());
    Cluster readReplica = captor.getValue().getReadOnlyClusters().get(0);
    assertEquals(1, readReplica.getPartitions().size());
    assertTrue(readReplica.getPartitions().get(0).isDefaultPartition());
    assertEquals(3, readReplica.getPartitions().get(0).getReplicationFactor());
  }

  private ClusterSpec getPrimaryClusterSpec(UniverseSpec universeSpec) {
    return universeSpec.getClusters().stream()
        .filter(c -> c.getClusterType() == ClusterTypeEnum.PRIMARY)
        .findAny()
        .orElseThrow();
  }

  @Test
  public void testGetUniverseV2NewUIInitsDefaultPartition() throws ApiException {
    when(mockRuntimeConfig.getBoolean(GlobalConfKeys.editUniverseV2UiEnabled.getKey()))
        .thenReturn(true);
    ClusterSpec primary =
        getPrimaryClusterSpec(
            new UniverseApi().getUniverse(customer.getUuid(), universeUuid).getSpec());

    assertThat(primary.getPartitionsSpec().size(), is(1));
    ClusterPartitionSpec partition = primary.getPartitionsSpec().get(0);
    assertThat(partition.getDefaultPartition(), is(true));
    assertThat(partition.getName(), is("Default"));
    assertThat(
        partition.getPlacement().getCloudList().get(0).getUuid(),
        is(primary.getPlacementSpec().getCloudList().get(0).getUuid()));
    // Not persisted: getUniverse only converts in memory.
    assertTrue(
        CollectionUtils.isEmpty(
            Universe.getOrBadRequest(universeUuid)
                .getUniverseDetails()
                .getPrimaryCluster()
                .getPartitions()));
  }

  @Test
  public void testGetUniverseV2NewUISkipsPartitionsForOldGeoPartitioning() throws ApiException {
    UUID defaultRegionUuid = Region.getByProvider(providerUuid).get(0).getUuid();
    Universe.saveDetails(
        universeUuid,
        univ -> {
          Cluster primary = univ.getUniverseDetails().getPrimaryCluster();
          primary.placementInfo.cloudList.get(0).defaultRegion = defaultRegionUuid;
          Cluster readReplica = new Cluster(ClusterType.ASYNC, primary.userIntent.clone());
          readReplica.setUuid(UUID.randomUUID());
          readReplica.placementInfo = rf3Placement(Region.getByProvider(providerUuid).get(0));
          univ.getUniverseDetails().clusters.add(readReplica);
          univ.setUniverseDetails(univ.getUniverseDetails());
        },
        false);
    when(mockRuntimeConfig.getBoolean(GlobalConfKeys.editUniverseV2UiEnabled.getKey()))
        .thenReturn(true);

    UniverseSpec spec = new UniverseApi().getUniverse(customer.getUuid(), universeUuid).getSpec();
    ClusterSpec primary = getPrimaryClusterSpec(spec);

    assertTrue(CollectionUtils.isEmpty(primary.getPartitionsSpec()));
    assertThat(
        primary.getPlacementSpec().getCloudList().get(0).getDefaultRegion(), is(defaultRegionUuid));
    // Read replicas are converted to a single default partition regardless.
    ClusterSpec readReplica =
        spec.getClusters().stream()
            .filter(c -> c.getClusterType() == ClusterTypeEnum.ASYNC)
            .findAny()
            .orElseThrow();
    assertEquals(1, readReplica.getPartitionsSpec().size());
  }

  private void setOldGeoPartitioning() {
    UUID defaultRegionUuid = Region.getByProvider(providerUuid).get(0).getUuid();
    Universe.saveDetails(
        universeUuid,
        univ -> {
          Cluster primary = univ.getUniverseDetails().getPrimaryCluster();
          primary.placementInfo.cloudList.get(0).defaultRegion = defaultRegionUuid;
          univ.setUniverseDetails(univ.getUniverseDetails());
        },
        false);
  }

  private UniverseEditSpec getOldGeoPartitionedEditSpec(List<ClusterPartitionSpec> partitionsSpec)
      throws ApiException {
    ClusterSpec primary =
        getPrimaryClusterSpec(
            new UniverseApi().getUniverse(customer.getUuid(), universeUuid).getSpec());
    ClusterEditSpec clusterEditSpec =
        new ClusterEditSpec().uuid(primary.getUuid()).partitionsSpec(partitionsSpec);
    return new UniverseEditSpec().expectedUniverseVersion(-1).clusters(List.of(clusterEditSpec));
  }

  // A single default partition turns the universe into a plain (non geo-partitioned) one.
  private UniverseEditSpec getOldGeoPartitionedToPlainEditSpec() throws ApiException {
    ClusterSpec primary =
        getPrimaryClusterSpec(
            new UniverseApi().getUniverse(customer.getUuid(), universeUuid).getSpec());
    // default_region is the old geo-partitioning marker; partition placements never carry it.
    primary.getPlacementSpec().getCloudList().forEach(c -> c.setDefaultRegion(null));
    ClusterPartitionSpec partitionSpec =
        new ClusterPartitionSpec()
            .name("Default")
            .defaultPartition(true)
            .replicationFactor(primary.getReplicationFactor())
            .placement(primary.getPlacementSpec());
    return getOldGeoPartitionedEditSpec(List.of(partitionSpec));
  }

  @Test
  public void testEditUniverseV2OldGeoPartitionedConversionDisabled() throws ApiException {
    setOldGeoPartitioning();
    when(mockRuntimeConfig.getBoolean(GlobalConfKeys.editUniverseV2UiEnabled.getKey()))
        .thenReturn(true);
    UniverseEditSpec universeEditSpec = getOldGeoPartitionedToPlainEditSpec();

    ApiException ex =
        assertThrows(
            ApiException.class,
            () ->
                new UniverseApi().editUniverse(customer.getUuid(), universeUuid, universeEditSpec));
    assertEquals(409, ex.getCode());
    assertThat(ex.getResponseBody(), containsString("cannot be converted to plain universe"));
    assertThat(
        ex.getResponseBody(),
        containsString(UniverseConfKeys.allowOldGeoPartitionedConversion.getKey()));
    verify(mockCommissioner, never())
        .submit(eq(TaskType.EditUniverse), any(UniverseDefinitionTaskParams.class));
  }

  @Test
  public void testEditUniverseV2OldGeoPartitionedConversionEnabled() throws ApiException {
    setOldGeoPartitioning();
    when(mockRuntimeConfig.getBoolean(GlobalConfKeys.editUniverseV2UiEnabled.getKey()))
        .thenReturn(true);
    when(mockRuntimeConfig.getBoolean(UniverseConfKeys.allowOldGeoPartitionedConversion.getKey()))
        .thenReturn(true);
    runEditUniverseV2(getOldGeoPartitionedToPlainEditSpec());
  }

  @Test
  public void testEditUniverseV2OldGeoPartitionedToNewGeoPartitioned() throws ApiException {
    setOldGeoPartitioning();
    when(mockRuntimeConfig.getBoolean(GlobalConfKeys.editUniverseV2UiEnabled.getKey()))
        .thenReturn(true);
    // Conversion to new geo-partitioning is allowed without the runtime config.
    runEditUniverseV2(
        getOldGeoPartitionedEditSpec(
            getUniverseCreateSpecV2Geo(false).getSpec().getClusters().get(0).getPartitionsSpec()));
  }

  @Test
  public void testEditUniverseV2OldGeoPartitionedPrimaryWithPartitionedReadReplica()
      throws ApiException {
    Cluster readReplicaCluster = addReadReplicaInDB(Region.getByProvider(providerUuid).get(0));
    setOldGeoPartitioning();
    when(mockRuntimeConfig.getBoolean(GlobalConfKeys.editUniverseV2UiEnabled.getKey()))
        .thenReturn(true);
    UniverseSpec spec = new UniverseApi().getUniverse(customer.getUuid(), universeUuid).getSpec();
    ClusterSpec rrSpec =
        spec.getClusters().stream()
            .filter(c -> c.getUuid().equals(readReplicaCluster.uuid))
            .findAny()
            .orElseThrow();
    // GET returns a default partition for the read replica only; sending it back must not move
    // the primary off the default-region placement path.
    ClusterEditSpec rrEditSpec =
        new ClusterEditSpec()
            .uuid(rrSpec.getUuid())
            .numNodes(rrSpec.getNumNodes())
            .partitionsSpec(rrSpec.getPartitionsSpec());
    // Add a node outside the default region and give it a replica. The default-region path
    // recomputes per-AZ RF and moves that replica back into the default region.
    ClusterSpec primarySpec = getPrimaryClusterSpec(spec);
    PlacementCloud primaryCloud = primarySpec.getPlacementSpec().getCloudList().get(0);
    PlacementAZ azWithReplica =
        primaryCloud.getRegionList().get(0).getAzList().stream()
            .filter(az -> az.getReplicationFactor() != null && az.getReplicationFactor() > 0)
            .findFirst()
            .orElseThrow();
    azWithReplica.setReplicationFactor(azWithReplica.getReplicationFactor() - 1);
    Region otherRegion = Region.getByProvider(providerUuid).get(1);
    PlacementRegion otherPlacementRegion = getOrCreatePlacementRegion(primaryCloud, otherRegion);
    PlacementAZ otherAz =
        getOrCreatePlacementAz(
            otherPlacementRegion, AvailabilityZone.getAZsForRegion(otherRegion.getUuid()).get(0));
    otherAz.numNodesInAz(1).replicationFactor(1);
    ClusterEditSpec primaryEditSpec =
        new ClusterEditSpec()
            .uuid(primarySpec.getUuid())
            .numNodes(primarySpec.getNumNodes() + 1)
            .placementSpec(new ClusterPlacementSpec().cloudList(List.of(primaryCloud)));
    UniverseEditSpec universeEditSpec =
        new UniverseEditSpec()
            .expectedUniverseVersion(-1)
            .clusters(List.of(primaryEditSpec, rrEditSpec));
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.EditUniverse);
    when(mockCommissioner.submit(any(TaskType.class), any(UniverseDefinitionTaskParams.class)))
        .thenReturn(fakeTaskUUID);

    new UniverseApi().editUniverse(customer.getUuid(), universeUuid, universeEditSpec);

    ArgumentCaptor<UniverseConfigureTaskParams> captor =
        ArgumentCaptor.forClass(UniverseConfigureTaskParams.class);
    verify(mockCommissioner).submit(eq(TaskType.EditUniverse), captor.capture());
    Cluster primary = captor.getValue().getPrimaryCluster();
    assertTrue(CollectionUtils.isEmpty(primary.getPartitions()));
    UUID defaultRegionUuid = Region.getByProvider(providerUuid).get(0).getUuid();
    assertEquals(defaultRegionUuid, primary.placementInfo.cloudList.get(0).defaultRegion);
    primary.placementInfo.cloudList.get(0).regionList.stream()
        .filter(r -> !r.uuid.equals(defaultRegionUuid))
        .flatMap(r -> r.azList.stream())
        .forEach(az -> assertEquals(0, az.replicationFactor));
    assertEquals(1, captor.getValue().getReadOnlyClusters().get(0).getPartitions().size());
    // The read replica used the partitions path; the submitted params reflect the primary's.
    assertFalse(captor.getValue().newUI);
  }

  @Test
  public void testEditUniverseV2PartitionsWithDefaultRegion() throws ApiException {
    ClusterSpec primary =
        getPrimaryClusterSpec(
            new UniverseApi().getUniverse(customer.getUuid(), universeUuid).getSpec());
    PlacementCloud primaryCloud = primary.getPlacementSpec().getCloudList().get(0);
    primaryCloud.setDefaultRegion(Region.getByProvider(providerUuid).get(0).getUuid());
    ClusterEditSpec primaryEditSpec =
        new ClusterEditSpec()
            .uuid(primary.getUuid())
            .placementSpec(new ClusterPlacementSpec().cloudList(List.of(primaryCloud)))
            .partitionsSpec(
                getUniverseCreateSpecV2Geo(false)
                    .getSpec()
                    .getClusters()
                    .get(0)
                    .getPartitionsSpec());
    UniverseEditSpec universeEditSpec =
        new UniverseEditSpec().expectedUniverseVersion(-1).clusters(List.of(primaryEditSpec));

    // A v2 request with partitions takes the partitions path, so the default-region guard of the
    // v1 path does not apply.
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.EditUniverse);
    when(mockCommissioner.submit(any(TaskType.class), any(UniverseDefinitionTaskParams.class)))
        .thenReturn(fakeTaskUUID);
    new UniverseApi().editUniverse(customer.getUuid(), universeUuid, universeEditSpec);
    ArgumentCaptor<UniverseConfigureTaskParams> v1EditParams =
        ArgumentCaptor.forClass(UniverseConfigureTaskParams.class);
    verify(mockCommissioner).submit(eq(TaskType.EditUniverse), v1EditParams.capture());
    assertThat(v1EditParams.getValue().newUI, is(true));
  }

  @Test
  public void testAddClusterV2OldGeoPartitionedWithPartitions() throws ApiException {
    setOldGeoPartitioning();
    when(mockRuntimeConfig.getBoolean(GlobalConfKeys.editUniverseV2UiEnabled.getKey()))
        .thenReturn(true);
    ClusterAddSpec clusterAddSpec = getReadReplicaClusterAddSpec();
    PlacementInfo placement = rf3Placement(Region.getByProvider(providerUuid).get(0));
    clusterAddSpec.setPartitionsSpec(
        Collections.singletonList(
            new ClusterPartitionSpec()
                .name("default")
                .defaultPartition(true)
                .replicationFactor(3)
                .placement(toPlacementSpec(placement))));
    clusterAddSpec.setNumNodes(PlacementInfoUtil.getNodeCountInPlacement(placement));
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.EditUniverse);
    when(mockCommissioner.submit(any(TaskType.class), any(UniverseConfigureTaskParams.class)))
        .thenReturn(fakeTaskUUID);

    // Only converting the primary is gated by the runtime config.
    new UniverseApi().addCluster(customer.getUuid(), universeUuid, clusterAddSpec);
    verify(mockCommissioner)
        .submit(eq(TaskType.ReadOnlyClusterCreate), any(UniverseConfigureTaskParams.class));
  }

  @Test
  public void testEditUniverseV2GeoEditPlacement() throws ApiException {
    when(mockRuntimeConfig.getBoolean(GlobalConfKeys.editUniverseV2UiEnabled.getKey()))
        .thenReturn(true);

    UniverseApi api = new UniverseApi();
    // payload for editing the Universe storage spec
    UniverseSpec universeSpec = api.getUniverse(customer.getUuid(), universeUuid).getSpec();
    ClusterSpec primaryClusterSpec =
        universeSpec.getClusters().stream()
            .filter(c -> c.getClusterType() == ClusterTypeEnum.PRIMARY)
            .findAny()
            .orElseThrow();
    when(mockRuntimeConfig.getBoolean(GlobalConfKeys.editUniverseV2UiEnabled.getKey()))
        .thenReturn(true);
    List<ClusterPartitionSpec> geoPartitionSpec =
        getUniverseCreateSpecV2Geo(false).getSpec().getClusters().get(0).getPartitionsSpec();
    ClusterEditSpec clusterEditSpec =
        new ClusterEditSpec().uuid(primaryClusterSpec.getUuid()).partitionsSpec(geoPartitionSpec);
    UniverseEditSpec universeEditSpec =
        new UniverseEditSpec().expectedUniverseVersion(-1).clusters(List.of(clusterEditSpec));
    // run the edit universe
    runEditUniverseV2(universeEditSpec);
  }

  private ClusterAddSpec getReadReplicaClusterAddSpec() {
    ClusterAddSpec clusterAddSpec = new ClusterAddSpec();
    clusterAddSpec.setClusterType(
        com.yugabyte.yba.v2.client.models.ClusterAddSpec.ClusterTypeEnum.READ_REPLICA);
    // numNodes should be greater than rf=5 inherited from primary
    clusterAddSpec.setNumNodes(6);
    ClusterNodeSpec nodeSpec =
        new ClusterNodeSpec()
            .instanceType("c5.medium")
            .storageSpec(
                new ClusterStorageSpec()
                    .numVolumes(1)
                    .volumeSize(1024)
                    .storageType(ClusterStorageType.GP2)
                    .diskIops(3000)
                    .throughput(250));
    clusterAddSpec.setNodeSpec(nodeSpec);
    ClusterProviderEditSpec clusterProviderSpec = new ClusterProviderEditSpec();
    clusterProviderSpec.addRegionListItem(Region.getByProvider(providerUuid).get(0).getUuid());
    clusterAddSpec.setProviderSpec(clusterProviderSpec);
    return clusterAddSpec;
  }

  @Test
  public void testEditUniverseV2AddReadReplica() throws ApiException {
    UniverseApi api = new UniverseApi();
    ClusterAddSpec clusterAddSpec = getReadReplicaClusterAddSpec();
    // setup mocks for addCluster to universe
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.EditUniverse);
    when(mockCommissioner.submit(any(TaskType.class), any(UniverseConfigureTaskParams.class)))
        .thenReturn(fakeTaskUUID);
    YBATask addTask = api.addCluster(customer.getUuid(), universeUuid, clusterAddSpec);
    UUID newClusterUuid = addTask.getResourceUuid();
    ArgumentCaptor<UniverseConfigureTaskParams> v1AddClusterParamsCapture =
        ArgumentCaptor.forClass(UniverseConfigureTaskParams.class);
    verify(mockCommissioner)
        .submit(eq(TaskType.ReadOnlyClusterCreate), v1AddClusterParamsCapture.capture());
    UniverseConfigureTaskParams v1AddClusterParams = v1AddClusterParamsCapture.getValue();

    Cluster newV1Cluster = v1AddClusterParams.getClusterByUuid(newClusterUuid);
    List<ClusterSpec> allV2Clusters =
        api.getUniverse(customer.getUuid(), universeUuid).getSpec().getClusters();
    ClusterSpec v2PrimaryCluster =
        allV2Clusters.stream()
            .filter(c -> c.getClusterType().equals(ClusterTypeEnum.PRIMARY))
            .findAny()
            .orElse(null);
    validateClusterAddSpec(clusterAddSpec, newV1Cluster, v2PrimaryCluster);
  }

  private static final String YCQL_LDAP_SECRET = "ycql-ldap-lr23812";
  private static final String HBA_WITH_SECRET =
      "host all all 0.0.0.0/0 ldap ldapserver=ldap.example.com ldapbindpasswd=hba-lr23812";

  private UniverseApi apiWithPrimaryLdapGFlags() {
    when(mockRuntimeConfig.getBoolean(
            GlobalConfKeys.enableGFlagsSensitiveDataApiRedaction.getKey()))
        .thenReturn(true);
    Universe.saveDetails(
        universeUuid,
        u ->
            u.getUniverseDetails().getPrimaryCluster().userIntent.specificGFlags =
                SpecificGFlags.construct(
                    Map.of(),
                    Map.of(
                        "ycql_ldap_bind_passwd",
                        YCQL_LDAP_SECRET,
                        GFlagsUtil.YSQL_HBA_CONF_CSV,
                        HBA_WITH_SECRET)));
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.EditUniverse);
    when(mockCommissioner.submit(any(TaskType.class), any(UniverseConfigureTaskParams.class)))
        .thenReturn(fakeTaskUUID);
    return new UniverseApi();
  }

  @Test
  public void testAddReadReplicaRestoresRedactedGFlagsFromPrimary() throws ApiException {
    UniverseApi api = apiWithPrimaryLdapGFlags();
    // The UI sends the primary's gflags from GET as the read replica's own.
    Map<String, String> primaryTserverGFlags =
        api.getUniverse(customer.getUuid(), universeUuid).getSpec().getClusters().stream()
            .filter(c -> c.getClusterType().equals(ClusterTypeEnum.PRIMARY))
            .findAny()
            .get()
            .getGflags()
            .getTserver();
    assertThat(primaryTserverGFlags.get("ycql_ldap_bind_passwd"), is("REDACTED"));
    ClusterAddSpec clusterAddSpec = getReadReplicaClusterAddSpec();
    clusterAddSpec.setGflags(new ClusterGFlags().master(Map.of()).tserver(primaryTserverGFlags));

    YBATask addTask = api.addCluster(customer.getUuid(), universeUuid, clusterAddSpec);
    ArgumentCaptor<UniverseConfigureTaskParams> paramsCapture =
        ArgumentCaptor.forClass(UniverseConfigureTaskParams.class);
    verify(mockCommissioner).submit(eq(TaskType.ReadOnlyClusterCreate), paramsCapture.capture());
    Map<String, String> readReplicaTserverGFlags =
        paramsCapture
            .getValue()
            .getClusterByUuid(addTask.getResourceUuid())
            .userIntent
            .specificGFlags
            .getPerProcessFlags()
            .value
            .get(ServerType.TSERVER);
    assertThat(readReplicaTserverGFlags.get("ycql_ldap_bind_passwd"), is(YCQL_LDAP_SECRET));
    assertThat(readReplicaTserverGFlags.get(GFlagsUtil.YSQL_HBA_CONF_CSV), is(HBA_WITH_SECRET));
  }

  @Test
  public void testAddReadReplicaRestoresRedactedHbaStoredWithSurroundingWhitespace()
      throws ApiException {
    UniverseApi api = apiWithPrimaryLdapGFlags();
    Universe.saveDetails(
        universeUuid,
        u ->
            u.getUniverseDetails().getPrimaryCluster().userIntent.specificGFlags =
                SpecificGFlags.construct(
                    Map.of(), Map.of(GFlagsUtil.YSQL_HBA_CONF_CSV, " " + HBA_WITH_SECRET + " \n")));
    Map<String, String> primaryTserverGFlags =
        api.getUniverse(customer.getUuid(), universeUuid).getSpec().getClusters().stream()
            .filter(c -> c.getClusterType().equals(ClusterTypeEnum.PRIMARY))
            .findAny()
            .get()
            .getGflags()
            .getTserver();
    ClusterAddSpec clusterAddSpec = getReadReplicaClusterAddSpec();
    clusterAddSpec.setGflags(new ClusterGFlags().master(Map.of()).tserver(primaryTserverGFlags));

    YBATask addTask = api.addCluster(customer.getUuid(), universeUuid, clusterAddSpec);
    ArgumentCaptor<UniverseConfigureTaskParams> paramsCapture =
        ArgumentCaptor.forClass(UniverseConfigureTaskParams.class);
    verify(mockCommissioner).submit(eq(TaskType.ReadOnlyClusterCreate), paramsCapture.capture());
    Map<String, String> readReplicaTserverGFlags =
        paramsCapture
            .getValue()
            .getClusterByUuid(addTask.getResourceUuid())
            .userIntent
            .specificGFlags
            .getPerProcessFlags()
            .value
            .get(ServerType.TSERVER);
    assertThat(readReplicaTserverGFlags.get(GFlagsUtil.YSQL_HBA_CONF_CSV), is(HBA_WITH_SECRET));
  }

  @Test
  public void testAddReadReplicaWithTserverGFlagsOnly() throws ApiException {
    UniverseApi api = apiWithPrimaryLdapGFlags();
    UUID azUuid =
        AvailabilityZone.getAZsForRegion(Region.getByProvider(providerUuid).get(0).getUuid())
            .get(0)
            .getUuid();
    ClusterAddSpec clusterAddSpec = getReadReplicaClusterAddSpec();
    clusterAddSpec.setGflags(
        new ClusterGFlags()
            .tserver(Map.of("tflag", "tval"))
            .putAzGflagsItem(
                azUuid.toString(),
                new AvailabilityZoneGFlags().tserver(Map.of("azflag", "azval"))));

    YBATask addTask = api.addCluster(customer.getUuid(), universeUuid, clusterAddSpec);
    ArgumentCaptor<UniverseConfigureTaskParams> paramsCapture =
        ArgumentCaptor.forClass(UniverseConfigureTaskParams.class);
    verify(mockCommissioner).submit(eq(TaskType.ReadOnlyClusterCreate), paramsCapture.capture());
    SpecificGFlags readReplicaGFlags =
        paramsCapture
            .getValue()
            .getClusterByUuid(addTask.getResourceUuid())
            .userIntent
            .specificGFlags;
    assertThat(
        readReplicaGFlags.getPerProcessFlags().value.get(ServerType.TSERVER),
        is(Map.of("tflag", "tval")));
    assertThat(
        readReplicaGFlags.getPerAZ().get(azUuid).value.get(ServerType.TSERVER),
        is(Map.of("azflag", "azval")));
  }

  @Test
  public void testAddReadReplicaRejectsRedactedHbaThatDiffersFromPrimary() {
    UniverseApi api = apiWithPrimaryLdapGFlags();
    ClusterAddSpec clusterAddSpec = getReadReplicaClusterAddSpec();
    clusterAddSpec.setGflags(
        new ClusterGFlags()
            .master(Map.of())
            .tserver(
                Map.of(
                    GFlagsUtil.YSQL_HBA_CONF_CSV,
                    "host all all 192.0.2.0/24 ldap ldapserver=ldap.example.com"
                        + " ldapbindpasswd=REDACTED")));

    ApiException e =
        assertThrows(
            ApiException.class,
            () -> api.addCluster(customer.getUuid(), universeUuid, clusterAddSpec));
    assertEquals(400, e.getCode());
    verify(mockCommissioner, never())
        .submit(eq(TaskType.ReadOnlyClusterCreate), any(UniverseConfigureTaskParams.class));
  }

  @Test
  public void testEditUniverseV2AddReadReplicaInheritsManagedLoadBalancer() throws ApiException {
    when(mockRuntimeConfig.getBoolean(ProviderConfKeys.managedLoadBalancerEnabled.getKey()))
        .thenReturn(true);
    Universe.saveDetails(
        universeUuid,
        u -> {
          ManagedLoadBalancerConfig config = new ManagedLoadBalancerConfig();
          config.setEnablePrivate(true);
          u.getUniverseDetails().getPrimaryCluster().userIntent.setManagedLoadBalancer(config);
        });
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.EditUniverse);
    when(mockCommissioner.submit(any(TaskType.class), any(UniverseConfigureTaskParams.class)))
        .thenReturn(fakeTaskUUID);

    YBATask addTask =
        new UniverseApi()
            .addCluster(customer.getUuid(), universeUuid, getReadReplicaClusterAddSpec());

    ArgumentCaptor<UniverseConfigureTaskParams> v1AddClusterParamsCapture =
        ArgumentCaptor.forClass(UniverseConfigureTaskParams.class);
    verify(mockCommissioner)
        .submit(eq(TaskType.ReadOnlyClusterCreate), v1AddClusterParamsCapture.capture());
    assertTrue(
        v1AddClusterParamsCapture
            .getValue()
            .getClusterByUuid(addTask.getResourceUuid())
            .userIntent
            .isManagedLoadBalancerEnabled());
  }

  @Test
  public void testEditUniverseV2DedicatedAddReadReplica() throws ApiException {
    when(mockCommissioner.submit(any(TaskType.class), any(UniverseConfigureTaskParams.class)))
        .then(
            invokation -> {
              UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.CreateUniverse);
              return fakeTaskUUID;
            });
    UniverseApi api = new UniverseApi();
    UniverseCreateSpec universeCreateSpecGeo = getUniverseCreateSpecV2Dedicated();
    universeCreateSpecGeo.getSpec().name("dedicatedUniverse");
    YBATask createTask = api.createUniverse(customer.getUuid(), universeCreateSpecGeo);
    UUID universeUUID = createTask.getResourceUuid();

    // setup mocks for addCluster to universe
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.EditUniverse);
    when(mockCommissioner.submit(any(TaskType.class), any(UniverseConfigureTaskParams.class)))
        .thenReturn(fakeTaskUUID);

    ClusterAddSpec clusterAddSpec = getReadReplicaClusterAddSpec();
    YBATask addTask = api.addCluster(customer.getUuid(), universeUUID, clusterAddSpec);
    UUID newClusterUuid = addTask.getResourceUuid();
    ArgumentCaptor<UniverseConfigureTaskParams> v1AddClusterParamsCapture =
        ArgumentCaptor.forClass(UniverseConfigureTaskParams.class);
    verify(mockCommissioner)
        .submit(eq(TaskType.ReadOnlyClusterCreate), v1AddClusterParamsCapture.capture());
    UniverseConfigureTaskParams v1AddClusterParams = v1AddClusterParamsCapture.getValue();

    Cluster newV1Cluster = v1AddClusterParams.getClusterByUuid(newClusterUuid);
    assertFalse(newV1Cluster.userIntent.dedicatedNodes);
    assertThat(newV1Cluster.userIntent.masterInstanceType, is(nullValue()));
    assertThat(newV1Cluster.userIntent.masterDeviceInfo, is(nullValue()));
    if (newV1Cluster.userIntent.getUserIntentOverrides() != null
        && newV1Cluster.userIntent.getUserIntentOverrides().getPerProcess() != null) {
      assertThat(
          newV1Cluster.userIntent.getUserIntentOverrides().getPerProcess().get(ServerType.MASTER),
          is(nullValue()));
    }
    assertThat(v1AddClusterParams.getPrimaryCluster().userIntent.dedicatedNodes, is(true));
    List<ClusterSpec> allV2Clusters =
        api.getUniverse(customer.getUuid(), universeUUID).getSpec().getClusters();
    ClusterSpec v2PrimaryCluster =
        allV2Clusters.stream()
            .filter(c -> c.getClusterType().equals(ClusterTypeEnum.PRIMARY))
            .findAny()
            .orElse(null);
    validateClusterAddSpec(clusterAddSpec, newV1Cluster, v2PrimaryCluster);
  }

  // A multi-provider universe whose primary also has a provider without zones in the placement.
  private UUID setupUniverseWithUnplacedProvider(Provider unplaced)
      throws ApiException, IOException {
    setNewUIEnabled();
    UniverseCreateSpec createSpec = getUniverseCreateSpecV2Multicloud();
    createSpec
        .getSpec()
        .getClusters()
        .get(0)
        .addProviderSpecsItem(new ClusterPerProviderSpec().provider(unplaced.getUuid()));
    return setupUniverse(createSpec, null);
  }

  private ProviderSpecification addReadReplicaProviderSpec(
      UUID targetUniverseUuid, ClusterAddSpec clusterAddSpec, Provider provider)
      throws ApiException {
    PlacementInfo placement = rf3Placement(Region.getByProvider(providerUuid).get(0));
    clusterAddSpec
        .nodeSpec(new ClusterNodeSpec())
        .numNodes(PlacementInfoUtil.getNodeCountInPlacement(placement))
        .partitionsSpec(
            List.of(
                new ClusterPartitionSpec()
                    .name("default")
                    .defaultPartition(true)
                    .replicationFactor(3)
                    .placement(toPlacementSpec(placement))));
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.EditUniverse);
    when(mockCommissioner.submit(any(TaskType.class), any(UniverseConfigureTaskParams.class)))
        .thenReturn(fakeTaskUUID);
    UUID newClusterUuid =
        new UniverseApi()
            .addCluster(customer.getUuid(), targetUniverseUuid, clusterAddSpec)
            .getResourceUuid();
    ArgumentCaptor<UniverseConfigureTaskParams> captor =
        ArgumentCaptor.forClass(UniverseConfigureTaskParams.class);
    verify(mockCommissioner).submit(eq(TaskType.ReadOnlyClusterCreate), captor.capture());
    return captor
        .getValue()
        .getClusterByUuid(newClusterUuid)
        .userIntent
        .getProviderSpecification(provider.getUuid());
  }

  @Test
  public void testAddReadReplicaWithUnplacedProviderSpec() throws ApiException, IOException {
    Provider unplaced = createUnplacedProvider();
    UUID multiUniverseUuid = setupUniverseWithUnplacedProvider(unplaced);

    ProviderSpecification spec =
        addReadReplicaProviderSpec(multiUniverseUuid, getReadReplicaClusterAddSpec(), unplaced);

    assertNoNodeSettings(spec);
  }

  @Test
  public void testEditUniverseGeoV2AddReadReplica() throws ApiException {
    when(mockRuntimeConfig.getBoolean(GlobalConfKeys.editUniverseV2UiEnabled.getKey()))
        .thenReturn(true);
    when(mockCommissioner.submit(any(TaskType.class), any(UniverseConfigureTaskParams.class)))
        .then(
            invokation -> {
              UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.CreateUniverse);
              return fakeTaskUUID;
            });
    UniverseApi api = new UniverseApi();
    UniverseCreateSpec universeCreateSpecGeo = getUniverseCreateSpecV2Geo(false);
    universeCreateSpecGeo.getSpec().name("geoUniverse");
    YBATask createTask = api.createUniverse(customer.getUuid(), universeCreateSpecGeo);
    UUID geoUniverseUUID = createTask.getResourceUuid();

    ClusterAddSpec clusterAddSpec = getReadReplicaClusterAddSpec();
    PlacementInfo placement = rf3Placement(Region.getByProvider(providerUuid).get(0));
    ClusterPlacementSpec placementSpec = toPlacementSpec(placement);
    ClusterPartitionSpec partitionSpec =
        new ClusterPartitionSpec()
            .name("default")
            .defaultPartition(true)
            .replicationFactor(3)
            .placement(placementSpec);
    clusterAddSpec.setPartitionsSpec(Collections.singletonList(partitionSpec));
    clusterAddSpec.setNumNodes(PlacementInfoUtil.getNodeCountInPlacement(placement));

    // setup mocks for addCluster to universe
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.EditUniverse);
    when(mockCommissioner.submit(any(TaskType.class), any(UniverseConfigureTaskParams.class)))
        .thenReturn(fakeTaskUUID);
    YBATask addTask = api.addCluster(customer.getUuid(), geoUniverseUUID, clusterAddSpec);
    UUID newClusterUuid = addTask.getResourceUuid();
    ArgumentCaptor<UniverseConfigureTaskParams> v1AddClusterParamsCapture =
        ArgumentCaptor.forClass(UniverseConfigureTaskParams.class);
    verify(mockCommissioner)
        .submit(eq(TaskType.ReadOnlyClusterCreate), v1AddClusterParamsCapture.capture());
    UniverseConfigureTaskParams v1AddClusterParams = v1AddClusterParamsCapture.getValue();

    Cluster newV1Cluster = v1AddClusterParams.getClusterByUuid(newClusterUuid);
    List<ClusterSpec> allV2Clusters =
        api.getUniverse(customer.getUuid(), geoUniverseUUID).getSpec().getClusters();
    ClusterSpec v2PrimaryCluster =
        allV2Clusters.stream()
            .filter(c -> c.getClusterType().equals(ClusterTypeEnum.PRIMARY))
            .findAny()
            .orElse(null);
    validateClusterAddSpec(clusterAddSpec, newV1Cluster, v2PrimaryCluster);
  }

  @Test
  public void testAddClusterV2WithoutPartitionsToGeoPartitionedUniverse() throws ApiException {
    when(mockRuntimeConfig.getBoolean(GlobalConfKeys.editUniverseV2UiEnabled.getKey()))
        .thenReturn(true);
    when(mockCommissioner.submit(any(TaskType.class), any(UniverseConfigureTaskParams.class)))
        .then(invocation -> FakeDBApplication.buildTaskInfo(null, TaskType.CreateUniverse));
    UniverseApi api = new UniverseApi();
    UniverseCreateSpec universeCreateSpecGeo = getUniverseCreateSpecV2Geo(false);
    universeCreateSpecGeo.getSpec().name("geoUniverse");
    UUID geoUniverseUUID =
        api.createUniverse(customer.getUuid(), universeCreateSpecGeo).getResourceUuid();

    // No partitions in the request: the read replica follows the partitioned primary and gets a
    // default partition.
    // The read replica inherits the primary's RF of 5.
    ClusterAddSpec clusterAddSpec = getReadReplicaClusterAddSpec();
    clusterAddSpec.setPlacementSpec(
        new ClusterPlacementSpec().cloudList(List.of(placementFromProvider(6, 5))));
    clusterAddSpec.setNumNodes(6);
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.EditUniverse);
    when(mockCommissioner.submit(any(TaskType.class), any(UniverseConfigureTaskParams.class)))
        .thenReturn(fakeTaskUUID);
    UUID newClusterUuid =
        api.addCluster(customer.getUuid(), geoUniverseUUID, clusterAddSpec).getResourceUuid();

    ArgumentCaptor<UniverseConfigureTaskParams> captor =
        ArgumentCaptor.forClass(UniverseConfigureTaskParams.class);
    verify(mockCommissioner).submit(eq(TaskType.ReadOnlyClusterCreate), captor.capture());
    assertTrue(captor.getValue().newUI);
    List<UniverseDefinitionTaskParams.PartitionInfo> partitions =
        captor.getValue().getClusterByUuid(newClusterUuid).getPartitions();
    assertEquals(1, partitions.size());
    assertTrue(partitions.get(0).isDefaultPartition());
  }

  @Test
  public void testEditUniverseV2ReadReplicaPlacementWithPartitionsAndPlainPrimary()
      throws ApiException {
    Cluster readReplica = addReadReplicaInDB(Region.getByProvider(providerUuid).get(0));
    Universe.saveDetails(
        universeUuid,
        u -> {
          Cluster rr = u.getUniverseDetails().getClusterByUuid(readReplica.uuid);
          UniverseDefinitionTaskParams.PartitionInfo partition =
              new UniverseDefinitionTaskParams.PartitionInfo();
          partition.setName("Default");
          partition.setDefaultPartition(true);
          partition.setReplicationFactor(rr.userIntent.replicationFactor);
          partition.setPlacement(Json.fromJson(Json.toJson(rr.placementInfo), PlacementInfo.class));
          rr.setPartitions(List.of(partition));
        });
    UniverseSpec spec = new UniverseApi().getUniverse(customer.getUuid(), universeUuid).getSpec();
    assertTrue(CollectionUtils.isEmpty(getPrimaryClusterSpec(spec).getPartitionsSpec()));
    ClusterSpec rrSpec =
        spec.getClusters().stream()
            .filter(c -> c.getUuid().equals(readReplica.uuid))
            .findAny()
            .orElseThrow();
    ClusterPlacementSpec placementSpec = rrSpec.getPlacementSpec();
    PlacementAZ firstAz =
        placementSpec.getCloudList().get(0).getRegionList().get(0).getAzList().get(0);
    firstAz.setNumNodesInAz(firstAz.getNumNodesInAz() + 1);
    // placement_spec only, as an older v2 client sends it.
    ClusterEditSpec rrEditSpec =
        new ClusterEditSpec()
            .uuid(rrSpec.getUuid())
            .numNodes(rrSpec.getNumNodes() + 1)
            .placementSpec(placementSpec);
    UniverseEditSpec universeEditSpec =
        new UniverseEditSpec().expectedUniverseVersion(-1).clusters(List.of(rrEditSpec));
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.EditUniverse);
    when(mockCommissioner.submit(any(TaskType.class), any(UniverseDefinitionTaskParams.class)))
        .thenReturn(fakeTaskUUID);

    new UniverseApi().editUniverse(customer.getUuid(), universeUuid, universeEditSpec);

    ArgumentCaptor<UniverseConfigureTaskParams> captor =
        ArgumentCaptor.forClass(UniverseConfigureTaskParams.class);
    verify(mockCommissioner).submit(eq(TaskType.EditUniverse), captor.capture());
    Cluster editedReadReplica = captor.getValue().getClusterByUuid(readReplica.uuid);
    // The requested placement is copied into the stored partition instead of being dropped.
    assertEquals(4, editedReadReplica.userIntent.numNodes);
    assertEquals(1, editedReadReplica.getPartitions().size());
    assertEquals(
        4,
        PlacementInfoUtil.getNodeCountInPlacement(
            editedReadReplica.getPartitions().get(0).getPlacement()));
  }

  private Cluster addReadReplicaInDB(Region region) {
    Universe universe = Universe.getOrBadRequest(universeUuid);
    UserIntent curIntent = universe.getUniverseDetails().getPrimaryCluster().userIntent;
    UniverseDefinitionTaskParams.UserIntent userIntent = curIntent.clone();
    userIntent.numNodes = 3;
    userIntent.replicationFactor = 3;
    TestUtils.updateDeviceInfo(
        userIntent, ServerType.TSERVER, deviceInfo -> deviceInfo.numVolumes = 1);
    PlacementInfo pi = rf3Placement(region);
    universe =
        Universe.saveDetails(
            universeUuid, ApiUtils.mockUniverseUpdaterWithReadReplica(userIntent, pi));
    return universe.getUniverseDetails().getReadOnlyClusters().get(0);
  }

  private PlacementInfo rf3Placement(Region region) {
    PlacementInfo pi = new PlacementInfo();
    region.getAllZones().stream()
        .limit(3)
        .forEach(
            az -> {
              PlacementInfoUtil.addPlacementZone(az.getUuid(), pi, 1, 1, false);
            });
    PlacementInfoUtil.checkAndSetPerAZRF(pi, 3, null, false);
    return pi;
  }

  private ClusterPlacementSpec toPlacementSpec(PlacementInfo placementInfo) {
    ClusterPlacementSpec clusterPlacementSpec = new ClusterPlacementSpec();
    for (PlacementInfo.PlacementCloud placementCloud : placementInfo.cloudList) {
      PlacementCloud pc = new PlacementCloud().code(placementCloud.code).uuid(placementCloud.uuid);
      clusterPlacementSpec.addCloudListItem(pc);
      for (PlacementInfo.PlacementRegion placementRegion : placementCloud.regionList) {
        PlacementRegion pr =
            new PlacementRegion()
                .code(placementRegion.code)
                .uuid(placementRegion.uuid)
                .name(placementRegion.name)
                .lbFqdn(placementRegion.lbFQDN);
        pc.addRegionListItem(pr);
        for (PlacementInfo.PlacementAZ placementAZ : placementRegion.azList) {
          PlacementAZ pz =
              new PlacementAZ()
                  .uuid(placementAZ.uuid)
                  .name(placementAZ.name)
                  .lbName(placementAZ.lbName)
                  .numNodesInAz(placementAZ.numNodesInAZ)
                  .replicationFactor(placementAZ.replicationFactor)
                  .leaderAffinity(placementAZ.isAffinitized)
                  .leaderPreference(placementAZ.leaderPreference);
          pr.addAzListItem(pz);
        }
      }
    }
    return clusterPlacementSpec;
  }

  @Test
  public void testEditUniverseV2EditReadReplica() throws ApiException {
    // First add a read replica so that this test can edit it
    Region region = Region.getByProvider(providerUuid).get(0);
    Cluster readReplicaCluster = addReadReplicaInDB(region);
    UUID rrClusterUuid = readReplicaCluster.uuid;

    // payload for editing the ReadReplica from 3 to 4 nodes
    ClusterEditSpec rrClusterEditSpec = new ClusterEditSpec().uuid(rrClusterUuid).numNodes(4);
    UniverseEditSpec universeEditSpec =
        new UniverseEditSpec().expectedUniverseVersion(-1).addClustersItem(rrClusterEditSpec);

    // run the edit universe
    runEditUniverseV2(universeEditSpec);
  }

  // networking_spec applies to every cluster, so changing a setting that only a node replacement
  // applies must replace the read replica's nodes even with only the primary listed.
  @Test
  public void testEditUniverseV2AssignPublicIpReplacesReadReplicaNodes() throws ApiException {
    boolean assignPublicIp =
        !Universe.getOrBadRequest(universeUuid)
            .getUniverseDetails()
            .getPrimaryCluster()
            .userIntent
            .assignPublicIP;
    UniverseConfigureTaskParams v1EditParams =
        editNetworkingWithReadReplica(new UniverseNetworkingSpec().assignPublicIp(assignPublicIp));
    for (Cluster cluster : v1EditParams.clusters) {
      assertEquals(assignPublicIp, cluster.userIntent.assignPublicIP);
    }
  }

  @Test
  public void testEditUniverseV2CommunicationPortsReplacesReadReplicaNodes() throws ApiException {
    int masterHttpPort =
        Universe.getOrBadRequest(universeUuid)
                .getUniverseDetails()
                .communicationPorts
                .masterHttpPort
            + 1;
    UniverseConfigureTaskParams v1EditParams =
        editNetworkingWithReadReplica(
            new UniverseNetworkingSpec()
                .communicationPorts(new CommunicationPortsSpec().masterHttpPort(masterHttpPort)));
    assertEquals(masterHttpPort, v1EditParams.communicationPorts.masterHttpPort);
  }

  /**
   * Adds a read replica, edits the universe's networking_spec with only the primary listed in
   * clusters, and asserts that the read replica's nodes are all replaced.
   */
  private UniverseConfigureTaskParams editNetworkingWithReadReplica(
      UniverseNetworkingSpec networkingSpec) throws ApiException {
    UUID rrClusterUuid = addReadReplicaInDB(Region.getByProvider(providerUuid).get(0)).uuid;
    UUID primaryClusterUuid =
        Universe.getOrBadRequest(universeUuid).getUniverseDetails().getPrimaryCluster().uuid;
    UniverseEditSpec universeEditSpec =
        new UniverseEditSpec()
            .expectedUniverseVersion(-1)
            .addClustersItem(new ClusterEditSpec().uuid(primaryClusterUuid))
            .networkingSpec(networkingSpec);

    UniverseConfigureTaskParams v1EditParams = runEditUniverseV2(universeEditSpec);

    Set<NodeState> rrNodeStates =
        v1EditParams.getNodesInCluster(rrClusterUuid).stream()
            .map(n -> n.state)
            .collect(Collectors.toSet());
    assertEquals(Set.of(NodeState.ToBeAdded, NodeState.ToBeRemoved), rrNodeStates);
    return v1EditParams;
  }

  // Fields omitted from a read replica edit spec must keep the replica's own values rather than
  // be filled in from the primary.
  @Test
  public void testEditUniverseV2EditReadReplicaDoesNotInheritFromPrimary() throws ApiException {
    List<UUID> primaryRegionList =
        Universe.getOrBadRequest(universeUuid)
            .getUniverseDetails()
            .getPrimaryCluster()
            .userIntent
            .regionList;
    // Place the replica in a region the primary does not use, so region_list differs.
    Region region =
        Region.getByProvider(providerUuid).stream()
            .filter(r -> !primaryRegionList.contains(r.getUuid()))
            .findFirst()
            .orElseThrow();
    UUID rrClusterUuid = addReadReplicaInDB(region).uuid;
    Map<String, String> primaryTags = Map.of("env", "primary");
    Map<String, String> rrTags = Map.of("env", "replica");
    String primaryArn = "arn:aws:iam::123456789012:instance-profile/primary";
    String rrArn = "arn:aws:iam::123456789012:instance-profile/replica";
    ImageBundleDetails rrImageDetails = new ImageBundleDetails();
    rrImageDetails.setArch(Architecture.aarch64);
    rrImageDetails.setGlobalYbImage("yb-image-global-rr");
    ImageBundle rrImageBundle =
        ImageBundle.create(
            Provider.getOrBadRequest(providerUuid), "rr-image", rrImageDetails, false);
    UUID primaryImageBundleUuid =
        Universe.getOrBadRequest(universeUuid)
            .getUniverseDetails()
            .getPrimaryCluster()
            .userIntent
            .getImageBundleUUIDForProvider(providerUuid);
    // Give the replica a value different from the primary's for the single-provider fields that
    // ClusterEditSpec shares with ClusterSpec and that edit used to inherit from the primary:
    // instance tags, networking_spec exposing service, and provider_spec region list, image bundle
    // and AWS instance profile. dedicated_nodes and provider_specs need a dedicated or multicloud
    // primary and are covered by the two tests that follow.
    Universe.saveDetails(
        universeUuid,
        universe -> {
          UniverseDefinitionTaskParams details = universe.getUniverseDetails();
          UserIntent primaryIntent = details.getPrimaryCluster().userIntent;
          UserIntent rrIntent = details.getReadOnlyClusters().get(0).userIntent;
          TestUtils.existingProviderInitializer(rrIntent)
              .setImageBundleUUID(rrImageBundle.getUuid())
              .setInstanceTags(rrTags)
              .setAwsInstanceProfile(rrArn);
          rrIntent.regionList = new ArrayList<>(List.of(region.getUuid()));
          TestUtils.existingProviderInitializer(primaryIntent)
              .setInstanceTags(primaryTags)
              .setAwsInstanceProfile(primaryArn);
          // TODO: will be migrated in PLAT-19849.
          primaryIntent.enableExposingService =
              UniverseDefinitionTaskParams.ExposingServiceState.EXPOSED;
          rrIntent.enableExposingService =
              UniverseDefinitionTaskParams.ExposingServiceState.UNEXPOSED;
          universe.setUniverseDetails(details);
        });

    // only numNodes is specified; every other field is omitted
    ClusterEditSpec rrClusterEditSpec = new ClusterEditSpec().uuid(rrClusterUuid).numNodes(4);
    UniverseEditSpec universeEditSpec =
        new UniverseEditSpec().expectedUniverseVersion(-1).addClustersItem(rrClusterEditSpec);

    UniverseConfigureTaskParams v1EditParams = runEditUniverseV2(universeEditSpec);

    Cluster v1Primary = v1EditParams.getPrimaryCluster();
    Cluster v1Rr =
        v1EditParams.getReadOnlyClusters().stream()
            .filter(c -> c.uuid.equals(rrClusterUuid))
            .findAny()
            .orElseThrow();
    UserIntent rrIntent = v1Rr.userIntent;
    assertThat(rrIntent.numNodes, is(4));
    assertThat(rrIntent.getInstanceTagsForProvider(providerUuid), is(rrTags));
    assertThat(rrIntent.getImageBundleUUIDForProvider(providerUuid), is(rrImageBundle.getUuid()));
    assertThat(rrIntent.getAwsInstanceProfileForProvider(providerUuid), is(rrArn));
    assertThat(rrIntent.regionList, is(List.of(region.getUuid())));
    assertThat(
        rrIntent.enableExposingService,
        is(UniverseDefinitionTaskParams.ExposingServiceState.UNEXPOSED));

    // The primary is untouched.
    UserIntent primaryIntent = v1Primary.userIntent;
    assertThat(primaryIntent.getInstanceTagsForProvider(providerUuid), is(primaryTags));
    assertThat(
        primaryIntent.getImageBundleUUIDForProvider(providerUuid), is(primaryImageBundleUuid));
    assertThat(primaryIntent.getAwsInstanceProfileForProvider(providerUuid), is(primaryArn));
    assertThat(primaryIntent.regionList, is(primaryRegionList));
    assertThat(
        primaryIntent.enableExposingService,
        is(UniverseDefinitionTaskParams.ExposingServiceState.EXPOSED));
  }

  // A non-dedicated read replica of a dedicated primary must stay non-dedicated when its edit spec
  // omits dedicated_nodes. ClusterSpec always carries the primary's dedicated_nodes, so inheriting
  // it would turn the replica dedicated.
  @Test
  public void testEditUniverseV2EditReadReplicaDoesNotInheritDedicatedNodesFromPrimary()
      throws ApiException, IOException {
    UniverseCreateSpec dedicatedSpec = getUniverseCreateSpecV2Dedicated();
    dedicatedSpec.getSpec().name("dedicatedUniverse");
    universeUuid = setupUniverse(dedicatedSpec, null);
    assertTrue(
        Universe.getOrBadRequest(universeUuid)
            .getUniverseDetails()
            .getPrimaryCluster()
            .userIntent
            .dedicatedNodes);
    Region region = Region.getByProvider(providerUuid).get(0);
    UUID rrClusterUuid = addReadReplicaInDB(region).uuid;
    // addReadReplicaInDB clones the primary's intent; make the replica non-dedicated, as addCluster
    // does.
    Universe.saveDetails(
        universeUuid,
        universe -> {
          UniverseDefinitionTaskParams details = universe.getUniverseDetails();
          UserIntent rrIntent = details.getReadOnlyClusters().get(0).userIntent;
          rrIntent.dedicatedNodes = false;
          rrIntent.masterInstanceType = null;
          rrIntent.masterDeviceInfo = null;
          universe.setUniverseDetails(details);
        });

    ClusterEditSpec rrClusterEditSpec = new ClusterEditSpec().uuid(rrClusterUuid).numNodes(4);
    UniverseEditSpec universeEditSpec =
        new UniverseEditSpec().expectedUniverseVersion(-1).addClustersItem(rrClusterEditSpec);

    UniverseConfigureTaskParams v1EditParams = runEditUniverseV2(universeEditSpec);

    Cluster v1Rr = v1EditParams.getClusterByUuid(rrClusterUuid);
    assertThat(v1Rr.userIntent.numNodes, is(4));
    assertFalse(v1Rr.userIntent.dedicatedNodes);
    assertTrue(v1EditParams.getPrimaryCluster().userIntent.dedicatedNodes);
  }

  // On a multicloud universe, provider_specs omitted from a read replica edit spec must keep the
  // replica's own per-provider settings rather than be overwritten with the primary's.
  @Test
  public void testEditUniverseV2EditReadReplicaDoesNotInheritProviderSpecsFromPrimary()
      throws ApiException, IOException {
    setNewUIEnabled();
    universeUuid = setupUniverse(true);
    Region region = Region.getByProvider(providerUuid).get(0);
    Cluster rrCluster = addReadReplicaInDB(region);
    UUID rrClusterUuid = rrCluster.uuid;
    Map<String, String> rrTags = Map.of("env", "replica");
    String primaryArn = "arn:aws:iam::123456789012:instance-profile/primary";
    String rrArn = "arn:aws:iam::123456789012:instance-profile/replica";
    String rrAccessKeyCode = "rr-access-key";
    ImageBundleDetails rrImageDetails = new ImageBundleDetails();
    rrImageDetails.setArch(Architecture.aarch64);
    rrImageDetails.setGlobalYbImage("yb-image-global-rr");
    ImageBundle rrImageBundle =
        ImageBundle.create(
            Provider.getOrBadRequest(providerUuid), "rr-image", rrImageDetails, false);
    // addReadReplicaInDB clones the primary's provider specifications; make each field that
    // applyClusterPerProviderSpecToProviderSpecification would overwrite differ from the primary:
    // access key, image bundle, AWS instance profile, instance tags and nodes specs (tserver volume
    // count).
    Universe.saveDetails(
        universeUuid,
        universe -> {
          UniverseDefinitionTaskParams details = universe.getUniverseDetails();
          details
              .getPrimaryCluster()
              .userIntent
              .getProviderSpecification(providerUuid)
              .setAwsInstanceProfile(primaryArn);
          ProviderSpecification rrSpec =
              details
                  .getReadOnlyClusters()
                  .get(0)
                  .userIntent
                  .getProviderSpecification(providerUuid);
          rrSpec.setAccessKeyCode(rrAccessKeyCode);
          rrSpec.setImageBundleUUID(rrImageBundle.getUuid());
          rrSpec.setInstanceTags(new HashMap<>(rrTags));
          rrSpec.setAwsInstanceProfile(rrArn);
          rrSpec.getNodesSpecs().getTserverSpecification().getDeviceInfo().numVolumes = 1;
          universe.setUniverseDetails(details);
        });
    ProviderSpecification primarySpecBefore =
        Universe.getOrBadRequest(universeUuid)
            .getUniverseDetails()
            .getPrimaryCluster()
            .userIntent
            .getProviderSpecification(providerUuid)
            .clone();
    assertThat(primarySpecBefore.getAccessKeyCode(), is(ApiUtils.DEFAULT_ACCESS_KEY_CODE));
    int primaryNumVolumes =
        Universe.getOrBadRequest(universeUuid)
            .getUniverseDetails()
            .getPrimaryCluster()
            .userIntent
            .getBaseDeviceInfo(providerUuid, ServerType.TSERVER)
            .numVolumes;
    assertThat(primaryNumVolumes, is(2));

    // With the new UI enabled the node count follows the placement, so grow both together.
    PlacementCloud rrPlacementCloud =
        expandNumNodes(toPlacementSpec(rrCluster.placementInfo).getCloudList().get(0), 1);
    ClusterEditSpec rrClusterEditSpec =
        new ClusterEditSpec()
            .uuid(rrClusterUuid)
            .numNodes(4)
            .placementSpec(new ClusterPlacementSpec().cloudList(List.of(rrPlacementCloud)));
    UniverseEditSpec universeEditSpec =
        new UniverseEditSpec().expectedUniverseVersion(-1).addClustersItem(rrClusterEditSpec);

    UniverseConfigureTaskParams v1EditParams = runEditUniverseV2(universeEditSpec);

    UserIntent rrIntent = v1EditParams.getClusterByUuid(rrClusterUuid).userIntent;
    assertThat(rrIntent.numNodes, is(4));
    assertThat(rrIntent.providerSpecifications, hasSize(1));
    ProviderSpecification rrSpec = rrIntent.getProviderSpecification(providerUuid);
    assertThat(rrSpec.getAccessKeyCode(), is(rrAccessKeyCode));
    assertThat(rrSpec.getImageBundleUUID(), is(rrImageBundle.getUuid()));
    assertThat(rrSpec.getInstanceTags(), is(rrTags));
    assertThat(rrSpec.getAwsInstanceProfile(), is(rrArn));
    assertThat(rrIntent.getBaseDeviceInfo(providerUuid, ServerType.TSERVER).numVolumes, is(1));

    // The primary is untouched.
    ProviderSpecification primarySpec =
        v1EditParams.getPrimaryCluster().userIntent.getProviderSpecification(providerUuid);
    assertThat(primarySpec.getAccessKeyCode(), is(ApiUtils.DEFAULT_ACCESS_KEY_CODE));
    assertThat(primarySpec.getImageBundleUUID(), is(primarySpecBefore.getImageBundleUUID()));
    assertThat(primarySpec.getInstanceTags(), is(primarySpecBefore.getInstanceTags()));
    assertThat(primarySpec.getAwsInstanceProfile(), is(primaryArn));
    assertThat(
        v1EditParams
            .getPrimaryCluster()
            .userIntent
            .getBaseDeviceInfo(providerUuid, ServerType.TSERVER)
            .numVolumes,
        is(primaryNumVolumes));
  }

  @Test
  public void testEditUniverseV2DeleteReadReplica() throws ApiException {
    UniverseApi api = new UniverseApi();

    // First add a read replica so that this test can delete it
    Region region = Region.getByProvider(providerUuid).get(0);
    Cluster readReplicaCluster = addReadReplicaInDB(region);
    UUID rrClusterUuid = readReplicaCluster.uuid;

    // setup mocks for deleteCluster
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.ReadOnlyClusterDelete);
    when(mockCommissioner.submit(any(TaskType.class), any(ReadOnlyClusterDelete.Params.class)))
        .thenReturn(fakeTaskUUID);

    YBATask deleteTask = api.deleteCluster(customer.getUuid(), universeUuid, rrClusterUuid, null);
    assertThat(deleteTask.getTaskUuid(), is(fakeTaskUUID));
    assertThat(deleteTask.getResourceUuid(), is(universeUuid));
    ArgumentCaptor<ReadOnlyClusterDelete.Params> v1DeleteClusterParamsCapture =
        ArgumentCaptor.forClass(ReadOnlyClusterDelete.Params.class);
    verify(mockCommissioner)
        .submit(eq(TaskType.ReadOnlyClusterDelete), v1DeleteClusterParamsCapture.capture());
    ReadOnlyClusterDelete.Params v1DeleteClusterParams = v1DeleteClusterParamsCapture.getValue();
    assertThat(v1DeleteClusterParams.clusterUUID, is(rrClusterUuid));
  }

  // Build a dedicated multi-AZ Kubernetes universe directly in the DB (mirrors the setup used by
  // EditKubernetesUniverseTest) so that a v2 edit can exercise the K8s full-move code path.
  private Universe setupKubernetesUniverseInDB() {
    setupProvider(Common.CloudType.kubernetes);
    Provider k8sProvider = Provider.getOrBadRequest(providerUuid);
    Region region = Region.getByProvider(providerUuid).get(0);
    UserIntent userIntent = ApiUtils.getTestUserIntent(region, k8sProvider, null, 3, 100, 50);
    userIntent.replicationFactor = 3;
    userIntent.dedicatedNodes = true;
    userIntent.universeName = "k8s-full-move";
    userIntent.ybSoftwareVersion = "2.20.0.0-b123";

    Universe universe = ModelFactory.createUniverse(customer.getId(), rootCA);
    UUID k8sUuid = universe.getUniverseUUID();
    Universe.saveDetails(
        k8sUuid,
        ApiUtils.mockUniverseUpdaterForK8sEdit(
            userIntent, "k8s-full-move", true /* setMasters */, false /* updateInProgress */));
    // mockUniverseUpdaterForK8sEdit rebuilds the details from scratch and does not carry over the
    // universe UUID, which configure()'s EDIT path needs to look up the existing universe.
    Universe.saveDetails(
        k8sUuid,
        univ -> {
          UniverseDefinitionTaskParams details = univ.getUniverseDetails();
          details.setUniverseUUID(k8sUuid);
          univ.setUniverseDetails(details);
        });
    universe = Universe.getOrBadRequest(k8sUuid);
    universe.updateConfig(Map.of(Universe.HELM2_LEGACY, Universe.HelmLegacy.V3.toString()));
    universe.save();
    return Universe.getOrBadRequest(k8sUuid);
  }

  // Gives every AZ of the K8s universe's primary cluster a tserver per-AZ storage class, as a
  // provider zone's STORAGE_CLASS does when the universe is created.
  private void seedTserverZoneStorageClass(UUID universeUuid, String storageClass) {
    Universe.saveDetails(
        universeUuid,
        univ -> {
          UniverseDefinitionTaskParams details = univ.getUniverseDetails();
          UserIntent userIntent = details.getPrimaryCluster().userIntent;
          Map<UUID, AZOverrides> azOverrides = new HashMap<>();
          for (UUID azUuid : details.getPrimaryCluster().placementInfo.getAllAZUUIDs()) {
            DeviceInfo deviceInfo = new DeviceInfo();
            deviceInfo.storageClass = storageClass;
            PerProcessDetails perProcess = new PerProcessDetails();
            perProcess.setDeviceInfo(deviceInfo);
            AZOverrides azOverride = new AZOverrides();
            azOverride.setPerProcess(new HashMap<>(Map.of(ServerType.TSERVER, perProcess)));
            azOverrides.put(azUuid, azOverride);
          }
          UserIntentOverrides overrides = new UserIntentOverrides();
          overrides.setAzOverrides(azOverrides);
          userIntent.setUserIntentOverrides(overrides);
          univ.setUniverseDetails(details);
        });
  }

  private UniverseEditSpec k8sTserverStorageClassEditSpec(
      UUID universeUuid, String storageClass, boolean alsoSetAzNodeSpec) throws ApiException {
    UniverseSpec universeSpec =
        new UniverseApi().getUniverse(customer.getUuid(), universeUuid).getSpec();
    ClusterSpec primaryClusterSpec =
        universeSpec.getClusters().stream()
            .filter(c -> c.getClusterType() == ClusterTypeEnum.PRIMARY)
            .findAny()
            .orElseThrow();
    ClusterNodeSpec nodeSpec = primaryClusterSpec.getNodeSpec();
    nodeSpec.getStorageSpec().storageClass(storageClass);
    if (nodeSpec.getTserver() != null && nodeSpec.getTserver().getStorageSpec() != null) {
      nodeSpec.getTserver().getStorageSpec().storageClass(storageClass);
    }
    assertTrue("expected per-AZ node specs", MapUtils.isNotEmpty(nodeSpec.getAzNodeSpec()));
    if (alsoSetAzNodeSpec) {
      for (AvailabilityZoneNodeSpec azSpec : nodeSpec.getAzNodeSpec().values()) {
        if (azSpec.getStorageSpec() != null) {
          azSpec.getStorageSpec().storageClass(storageClass);
        }
        if (azSpec.getTserver() != null && azSpec.getTserver().getStorageSpec() != null) {
          azSpec.getTserver().getStorageSpec().storageClass(storageClass);
        }
      }
    }
    return new UniverseEditSpec()
        .expectedUniverseVersion(-1)
        .clusters(
            List.of(new ClusterEditSpec().uuid(primaryClusterSpec.getUuid()).nodeSpec(nodeSpec)))
        .universeSettings(new UniverseSettings().expertMode(true));
  }

  // PLAT-23423: a per-AZ storage class outranks the cluster-level one, so a v2 edit of only the
  // cluster-level class would be recorded but never reach the PVCs.
  @Test
  public void testEditUniverseV2K8sStorageClassRejectedWhenZoneOverrides() throws ApiException {
    UUID k8sUuid = setupKubernetesUniverseInDB().getUniverseUUID();
    seedTserverZoneStorageClass(k8sUuid, "zone-sc");
    UniverseEditSpec universeEditSpec =
        k8sTserverStorageClassEditSpec(k8sUuid, "new-sc", false /* alsoSetAzNodeSpec */);

    ApiException ex =
        assertThrows(
            ApiException.class,
            () -> new UniverseApi().editUniverse(customer.getUuid(), k8sUuid, universeEditSpec));
    assertEquals(400, ex.getCode());
    assertThat(ex.getResponseBody(), containsString("have their own storage class"));
    verify(mockCommissioner, never())
        .submit(eq(TaskType.EditKubernetesUniverse), any(UniverseDefinitionTaskParams.class));
  }

  // The remedy the error names: change the per-AZ storage class in the same edit.
  @Test
  public void testEditUniverseV2K8sStorageClassAllowedWithAzNodeSpec() throws ApiException {
    UUID k8sUuid = setupKubernetesUniverseInDB().getUniverseUUID();
    seedTserverZoneStorageClass(k8sUuid, "zone-sc");
    UniverseEditSpec universeEditSpec =
        k8sTserverStorageClassEditSpec(k8sUuid, "new-sc", true /* alsoSetAzNodeSpec */);
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.EditKubernetesUniverse);
    when(mockCommissioner.submit(any(TaskType.class), any(UniverseDefinitionTaskParams.class)))
        .thenReturn(fakeTaskUUID);

    new UniverseApi().editUniverse(customer.getUuid(), k8sUuid, universeEditSpec);

    ArgumentCaptor<UniverseConfigureTaskParams> captor =
        ArgumentCaptor.forClass(UniverseConfigureTaskParams.class);
    verify(mockCommissioner).submit(eq(TaskType.EditKubernetesUniverse), captor.capture());
    Cluster primary = captor.getValue().getPrimaryCluster();
    for (UUID azUuid : primary.placementInfo.getAllAZUUIDs()) {
      assertEquals(
          "new-sc",
          primary.userIntent.evaluateDeviceInfoForAz(azUuid, ServerType.TSERVER).storageClass);
    }
  }

  // A K8s full move (here triggered by changing the tserver storage volume count) must bump the
  // per-AZ statefulset index in the submitted params. EditKubernetesUniverse relies on that index
  // change to detect and perform the full move; without the v2 edit path applying the increment
  // (see UniverseManagementHandler.applyK8sPlacementFinalization), the full move silently becomes a
  // no-op.
  @Test
  public void testEditUniverseV2KubernetesFullMoveBumpsStsIndex() throws ApiException {
    Universe k8sUniverse = setupKubernetesUniverseInDB();
    UUID k8sUuid = k8sUniverse.getUniverseUUID();

    UniverseApi api = new UniverseApi();
    UniverseSpec universeSpec = api.getUniverse(customer.getUuid(), k8sUuid).getSpec();
    ClusterSpec primaryClusterSpec =
        universeSpec.getClusters().stream()
            .filter(c -> c.getClusterType() == ClusterTypeEnum.PRIMARY)
            .findAny()
            .orElseThrow();

    // Changing the volume count forces every tserver pod to be replaced (a full move).
    ClusterStorageSpec newStorageSpec =
        primaryClusterSpec.getNodeSpec().getStorageSpec().numVolumes(2);
    ClusterNodeSpec newNodeSpec = primaryClusterSpec.getNodeSpec().storageSpec(newStorageSpec);
    ClusterEditSpec clusterEditSpec =
        new ClusterEditSpec().uuid(primaryClusterSpec.getUuid()).nodeSpec(newNodeSpec);
    UniverseEditSpec universeEditSpec =
        new UniverseEditSpec()
            .expectedUniverseVersion(-1)
            .clusters(List.of(clusterEditSpec))
            .universeSettings(new UniverseSettings().expertMode(true));

    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.EditKubernetesUniverse);
    when(mockCommissioner.submit(any(TaskType.class), any(UniverseDefinitionTaskParams.class)))
        .thenReturn(fakeTaskUUID);

    YBATask editTask = api.editUniverse(customer.getUuid(), k8sUuid, universeEditSpec);
    assertThat(editTask.getResourceUuid(), is(k8sUuid));

    ArgumentCaptor<UniverseConfigureTaskParams> v1EditParamsCapture =
        ArgumentCaptor.forClass(UniverseConfigureTaskParams.class);
    verify(mockCommissioner)
        .submit(eq(TaskType.EditKubernetesUniverse), v1EditParamsCapture.capture());
    UniverseConfigureTaskParams v1EditParams = v1EditParamsCapture.getValue();

    // configure() must have marked nodes in each AZ as both ToBeAdded and ToBeRemoved (full move).
    Map<NodeState, Long> stateCounts =
        v1EditParams.getNodesInCluster(v1EditParams.getPrimaryCluster().uuid).stream()
            .collect(Collectors.groupingBy(n -> n.state, Collectors.counting()));
    long toBeAdded = stateCounts.getOrDefault(NodeState.ToBeAdded, 0L);
    long toBeRemoved = stateCounts.getOrDefault(NodeState.ToBeRemoved, 0L);
    assertTrue("expected nodes ToBeAdded for a full move", toBeAdded > 0);
    assertThat("a full move adds and removes equal node counts", toBeAdded, is(toBeRemoved));

    // The full move must have bumped the per-AZ statefulset index. Without the v2 edit path
    // applying applyK8sStsIndexIncrement, these would all remain 0 and EditKubernetesUniverse would
    // treat the edit as a no-op instead of a full move.
    boolean stsIndexBumped =
        v1EditParams
            .getPrimaryCluster()
            .placementInfo
            .azStream()
            .anyMatch(az -> az.tsStsIndex > 0 || az.masterStsIndex > 0);
    assertTrue("Expected a K8s statefulset index bump signalling a full move", stsIndexBumped);
  }

  // A second full move must bump the statefulset index again (1 -> 2). If the persisted index is
  // not restored first, the increment recomputes 1 from a base of 0, the new index equals the
  // deployed one, and getPodsToAdd/getPodsToRemove find nothing to replace: the full move silently
  // degrades into an in-place rolling upgrade instead of failing.
  @Test
  public void testEditUniverseV2KubernetesSecondFullMoveBumpsStsIndexAgain() throws ApiException {
    Universe k8sUniverse = setupKubernetesUniverseInDB();
    UUID k8sUuid = k8sUniverse.getUniverseUUID();
    // Simulate the state left behind by a previous full move: every AZ at statefulset index 1.
    Universe.saveDetails(
        k8sUuid,
        univ -> {
          UniverseDefinitionTaskParams details = univ.getUniverseDetails();
          details
              .getPrimaryCluster()
              .placementInfo
              .azStream()
              .forEach(
                  az -> {
                    az.masterStsIndex = 1;
                    az.tsStsIndex = 1;
                  });
          univ.setUniverseDetails(details);
        });

    UniverseApi api = new UniverseApi();
    UniverseSpec universeSpec = api.getUniverse(customer.getUuid(), k8sUuid).getSpec();
    ClusterSpec primaryClusterSpec =
        universeSpec.getClusters().stream()
            .filter(c -> c.getClusterType() == ClusterTypeEnum.PRIMARY)
            .findAny()
            .orElseThrow();

    // Changing the volume count forces every tserver pod to be replaced (a full move).
    ClusterStorageSpec newStorageSpec =
        primaryClusterSpec.getNodeSpec().getStorageSpec().numVolumes(2);
    ClusterNodeSpec newNodeSpec = primaryClusterSpec.getNodeSpec().storageSpec(newStorageSpec);
    ClusterEditSpec clusterEditSpec =
        new ClusterEditSpec().uuid(primaryClusterSpec.getUuid()).nodeSpec(newNodeSpec);
    UniverseEditSpec universeEditSpec =
        new UniverseEditSpec()
            .expectedUniverseVersion(-1)
            .clusters(List.of(clusterEditSpec))
            .universeSettings(new UniverseSettings().expertMode(true));

    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.EditKubernetesUniverse);
    when(mockCommissioner.submit(any(TaskType.class), any(UniverseDefinitionTaskParams.class)))
        .thenReturn(fakeTaskUUID);

    YBATask editTask = api.editUniverse(customer.getUuid(), k8sUuid, universeEditSpec);
    assertThat(editTask.getResourceUuid(), is(k8sUuid));

    ArgumentCaptor<UniverseConfigureTaskParams> v1EditParamsCapture =
        ArgumentCaptor.forClass(UniverseConfigureTaskParams.class);
    verify(mockCommissioner)
        .submit(eq(TaskType.EditKubernetesUniverse), v1EditParamsCapture.capture());
    UniverseConfigureTaskParams v1EditParams = v1EditParamsCapture.getValue();

    // The index must move away from the deployed generation, otherwise EditKubernetesUniverse
    // finds no pods to replace and the full move becomes a no-op.
    boolean tsStsIndexBumpedPastDeployed =
        v1EditParams
            .getPrimaryCluster()
            .placementInfo
            .azStream()
            .anyMatch(az -> az.tsStsIndex == 2);
    assertTrue(
        "Expected the second full move to bump the tserver statefulset index to 2",
        tsStsIndexBumpedPastDeployed);
  }

  // Regression test for "K8s edit placement fails after a full move". The v2 edit spec is mapped
  // onto dbUniverse.getUniverseDetails() in place (MapStruct @MappingTarget), so by the time the
  // task is submitted that object no longer holds the persisted placement. If the statefulset
  // indices are re-hydrated from it, they silently fall back to 0 while the deployed statefulsets
  // are at 1, and EditKubernetesUniverse then renders an inverted helm range (start=1, end=0):
  // "stsIndex.master: end (0) must be >= start (1)".
  @Test
  public void testEditUniverseV2KubernetesPlacementEditPreservesStsIndex() throws ApiException {
    Universe k8sUniverse = setupKubernetesUniverseInDB();
    UUID k8sUuid = k8sUniverse.getUniverseUUID();
    // Simulate the state left behind by a previous full move: every AZ at statefulset index 1.
    Universe.saveDetails(
        k8sUuid,
        univ -> {
          UniverseDefinitionTaskParams details = univ.getUniverseDetails();
          details
              .getPrimaryCluster()
              .placementInfo
              .azStream()
              .forEach(
                  az -> {
                    az.masterStsIndex = 1;
                    az.tsStsIndex = 1;
                  });
          univ.setUniverseDetails(details);
        });
    Set<UUID> existingAzUuids =
        Universe.getOrBadRequest(k8sUuid)
            .getUniverseDetails()
            .getPrimaryCluster()
            .placementInfo
            .azStream()
            .map(az -> az.uuid)
            .collect(Collectors.toSet());

    UniverseApi api = new UniverseApi();
    UniverseSpec universeSpec = api.getUniverse(customer.getUuid(), k8sUuid).getSpec();
    ClusterSpec primaryClusterSpec =
        universeSpec.getClusters().stream()
            .filter(c -> c.getClusterType() == ClusterTypeEnum.PRIMARY)
            .findAny()
            .orElseThrow();

    // A plain placement edit (scale out), not a full move.
    int incNumNodesBy = 3;
    PlacementCloud newPlacementCloud =
        expandNumNodes(primaryClusterSpec.getPlacementSpec().getCloudList().get(0), incNumNodesBy);
    ClusterEditSpec clusterEditSpec =
        new ClusterEditSpec()
            .uuid(primaryClusterSpec.getUuid())
            .numNodes(primaryClusterSpec.getNumNodes() + incNumNodesBy)
            .placementSpec(new ClusterPlacementSpec().cloudList(List.of(newPlacementCloud)));
    UniverseEditSpec universeEditSpec =
        new UniverseEditSpec()
            .expectedUniverseVersion(-1)
            .clusters(List.of(clusterEditSpec))
            .universeSettings(new UniverseSettings().expertMode(true));

    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.EditKubernetesUniverse);
    when(mockCommissioner.submit(any(TaskType.class), any(UniverseDefinitionTaskParams.class)))
        .thenReturn(fakeTaskUUID);

    YBATask editTask = api.editUniverse(customer.getUuid(), k8sUuid, universeEditSpec);
    assertThat(editTask.getResourceUuid(), is(k8sUuid));

    ArgumentCaptor<UniverseConfigureTaskParams> v1EditParamsCapture =
        ArgumentCaptor.forClass(UniverseConfigureTaskParams.class);
    verify(mockCommissioner)
        .submit(eq(TaskType.EditKubernetesUniverse), v1EditParamsCapture.capture());
    UniverseConfigureTaskParams v1EditParams = v1EditParamsCapture.getValue();
    Cluster editedPrimary = v1EditParams.getPrimaryCluster();

    // A scale out must not look like a full move.
    assertThat(
        "no node should be replaced by a plain placement edit",
        v1EditParams.getNodesInCluster(editedPrimary.uuid).stream()
            .filter(n -> n.state == NodeState.ToBeRemoved)
            .count(),
        is(0L));

    // Every AZ that already existed must keep the statefulset generation that is deployed.
    editedPrimary
        .placementInfo
        .azStream()
        .filter(az -> existingAzUuids.contains(az.uuid))
        .forEach(
            az -> {
              assertThat("masterStsIndex must be preserved", az.masterStsIndex, is(1));
              assertThat("tsStsIndex must be preserved", az.tsStsIndex, is(1));
            });
    if (!CollectionUtils.isEmpty(editedPrimary.getPartitions())) {
      editedPrimary
          .getPartitions()
          .forEach(
              partition ->
                  partition
                      .getPlacement()
                      .azStream()
                      .filter(az -> existingAzUuids.contains(az.uuid))
                      .forEach(
                          az -> {
                            assertThat(
                                "partition masterStsIndex must be preserved",
                                az.masterStsIndex,
                                is(1));
                            assertThat(
                                "partition tsStsIndex must be preserved", az.tsStsIndex, is(1));
                          }));
    }
  }

  // Changing the k8s instance type without resource specs derives them from the new instance type.
  @Test
  public void testEditUniverseV2K8sResourceSpecsDerivedOnInstanceTypeChange() throws ApiException {
    UUID k8sUuid = setupK8sUniverseForResourceSpecEdit();
    UniverseEditSpec universeEditSpec = k8sNodeSpecEditSpec(k8sUuid, "new.type", null, null);
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.EditKubernetesUniverse);
    when(mockCommissioner.submit(any(TaskType.class), any(UniverseDefinitionTaskParams.class)))
        .thenReturn(fakeTaskUUID);

    new UniverseApi().editUniverse(customer.getUuid(), k8sUuid, universeEditSpec);

    ArgumentCaptor<UniverseConfigureTaskParams> v1EditParamsCapture =
        ArgumentCaptor.forClass(UniverseConfigureTaskParams.class);
    verify(mockCommissioner)
        .submit(eq(TaskType.EditKubernetesUniverse), v1EditParamsCapture.capture());
    UserIntent edited = v1EditParamsCapture.getValue().getPrimaryCluster().userIntent;
    UUID providerUuid = Util.getSingleProviderUUID(edited);
    assertEquals("new.type", edited.getBaseInstanceType(providerUuid));
    UserIntent.K8SNodeResourceSpec tserverSpec = edited.getTserverK8SNodeResourceSpec(providerUuid);
    assertEquals(4.0, tserverSpec.cpuCoreCount, 0.001);
    assertEquals(8.0, tserverSpec.memoryGib, 0.001);
    UserIntent.K8SNodeResourceSpec masterSpec = edited.getMasterK8SNodeResourceSpec(providerUuid);
    assertEquals(4.0, masterSpec.cpuCoreCount, 0.001);
    assertEquals(8.0, masterSpec.memoryGib, 0.001);
  }

  // An explicit spec is kept on an instance type change; only the omitted one is derived.
  @Test
  public void testEditUniverseV2K8sResourceSpecPartiallyDerivedOnInstanceTypeChange()
      throws ApiException {
    UUID k8sUuid = setupK8sUniverseForResourceSpecEdit();
    UniverseEditSpec universeEditSpec =
        k8sNodeSpecEditSpec(
            k8sUuid,
            "new.type",
            new com.yugabyte.yba.v2.client.models.K8SNodeResourceSpec()
                .cpuCoreCount(2.0)
                .memoryGib(4.0),
            null);
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.EditKubernetesUniverse);
    when(mockCommissioner.submit(any(TaskType.class), any(UniverseDefinitionTaskParams.class)))
        .thenReturn(fakeTaskUUID);

    new UniverseApi().editUniverse(customer.getUuid(), k8sUuid, universeEditSpec);

    ArgumentCaptor<UniverseConfigureTaskParams> v1EditParamsCapture =
        ArgumentCaptor.forClass(UniverseConfigureTaskParams.class);
    verify(mockCommissioner)
        .submit(eq(TaskType.EditKubernetesUniverse), v1EditParamsCapture.capture());
    UserIntent edited = v1EditParamsCapture.getValue().getPrimaryCluster().userIntent;
    UUID providerUuid = Util.getSingleProviderUUID(edited);
    UserIntent.K8SNodeResourceSpec tserverSpec = edited.getTserverK8SNodeResourceSpec(providerUuid);
    assertEquals(2.0, tserverSpec.cpuCoreCount, 0.001);
    assertEquals(4.0, tserverSpec.memoryGib, 0.001);
    UserIntent.K8SNodeResourceSpec masterSpec = edited.getMasterK8SNodeResourceSpec(providerUuid);
    assertEquals(4.0, masterSpec.cpuCoreCount, 0.001);
    assertEquals(8.0, masterSpec.memoryGib, 0.001);
  }

  @Test
  public void testEditUniverseV2K8sResourceSpecsUsedOnInstanceTypeChange() throws ApiException {
    UUID k8sUuid = setupK8sUniverseForResourceSpecEdit();
    UniverseEditSpec universeEditSpec =
        k8sNodeSpecEditSpec(
            k8sUuid,
            "new.type",
            new com.yugabyte.yba.v2.client.models.K8SNodeResourceSpec()
                .cpuCoreCount(2.0)
                .memoryGib(4.0),
            new com.yugabyte.yba.v2.client.models.K8SNodeResourceSpec()
                .cpuCoreCount(3.0)
                .memoryGib(6.0));
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.EditKubernetesUniverse);
    when(mockCommissioner.submit(any(TaskType.class), any(UniverseDefinitionTaskParams.class)))
        .thenReturn(fakeTaskUUID);

    YBATask editTask =
        new UniverseApi().editUniverse(customer.getUuid(), k8sUuid, universeEditSpec);
    assertThat(editTask.getResourceUuid(), is(k8sUuid));

    ArgumentCaptor<UniverseConfigureTaskParams> v1EditParamsCapture =
        ArgumentCaptor.forClass(UniverseConfigureTaskParams.class);
    verify(mockCommissioner)
        .submit(eq(TaskType.EditKubernetesUniverse), v1EditParamsCapture.capture());
    UserIntent edited = v1EditParamsCapture.getValue().getPrimaryCluster().userIntent;
    UUID providerUuid = Util.getSingleProviderUUID(edited);
    assertEquals("new.type", edited.getBaseInstanceType(providerUuid));
    UserIntent.K8SNodeResourceSpec tserverSpec = edited.getTserverK8SNodeResourceSpec(providerUuid);
    assertNotNull(tserverSpec);
    assertEquals(2.0, tserverSpec.cpuCoreCount, 0.001);
    assertEquals(4.0, tserverSpec.memoryGib, 0.001);
    UserIntent.K8SNodeResourceSpec masterSpec = edited.getMasterK8SNodeResourceSpec(providerUuid);
    assertNotNull(masterSpec);
    assertEquals(3.0, masterSpec.cpuCoreCount, 0.001);
    assertEquals(6.0, masterSpec.memoryGib, 0.001);
  }

  // Rules for an edited cluster with custom resources, relative to its stored instance type
  // (old.type) and specs (tserver 1.5/3.0, master 2.5/5.0).

  // Unchanged instance type without specs keeps the stored specs.
  @Test
  public void testEditUniverseV2K8sSameInstanceTypeKeepsResourceSpecs() throws ApiException {
    UserIntent edited = editK8sNodeSpec("old.type", null, null);
    assertK8sSpecs(edited, 1.5, 3.0, 2.5, 5.0);
  }

  // Neither instance type nor specs keeps both.
  @Test
  public void testEditUniverseV2K8sNoInstanceTypeKeepsResourceSpecs() throws ApiException {
    UserIntent edited = editK8sNodeSpec(null, null, null);
    assertEquals("old.type", edited.getBaseInstanceType(Util.getSingleProviderUUID(edited)));
    assertK8sSpecs(edited, 1.5, 3.0, 2.5, 5.0);
  }

  private UserIntent editK8sNodeSpec(
      String instanceType,
      com.yugabyte.yba.v2.client.models.K8SNodeResourceSpec tserverSpec,
      com.yugabyte.yba.v2.client.models.K8SNodeResourceSpec masterSpec)
      throws ApiException {
    UUID k8sUuid = setupK8sUniverseForResourceSpecEdit();
    UniverseEditSpec universeEditSpec =
        k8sNodeSpecEditSpec(k8sUuid, instanceType, tserverSpec, masterSpec);
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.EditKubernetesUniverse);
    when(mockCommissioner.submit(any(TaskType.class), any(UniverseDefinitionTaskParams.class)))
        .thenReturn(fakeTaskUUID);
    new UniverseApi().editUniverse(customer.getUuid(), k8sUuid, universeEditSpec);
    ArgumentCaptor<UniverseConfigureTaskParams> v1EditParamsCapture =
        ArgumentCaptor.forClass(UniverseConfigureTaskParams.class);
    verify(mockCommissioner)
        .submit(eq(TaskType.EditKubernetesUniverse), v1EditParamsCapture.capture());
    return v1EditParamsCapture.getValue().getPrimaryCluster().userIntent;
  }

  private static void assertK8sSpecs(
      UserIntent userIntent, double tCpu, double tMem, double mCpu, double mMem) {
    UUID providerUuid = Util.getSingleProviderUUID(userIntent);
    UserIntent.K8SNodeResourceSpec tserverSpec =
        userIntent.getTserverK8SNodeResourceSpec(providerUuid);
    assertEquals(tCpu, tserverSpec.cpuCoreCount, 0.001);
    assertEquals(tMem, tserverSpec.memoryGib, 0.001);
    UserIntent.K8SNodeResourceSpec masterSpec =
        userIntent.getMasterK8SNodeResourceSpec(providerUuid);
    assertEquals(mCpu, masterSpec.cpuCoreCount, 0.001);
    assertEquals(mMem, masterSpec.memoryGib, 0.001);
  }

  // With an unchanged instance type, a node_spec that sets only the tserver spec replaces it and
  // keeps the stored master spec.
  @Test
  public void testEditUniverseV2KeepsOmittedK8sResourceSpecs() throws ApiException {
    UUID k8sUuid = setupK8sUniverseForResourceSpecEdit();
    UniverseEditSpec universeEditSpec =
        k8sNodeSpecEditSpec(
            k8sUuid,
            "old.type",
            new com.yugabyte.yba.v2.client.models.K8SNodeResourceSpec()
                .cpuCoreCount(2.0)
                .memoryGib(4.0),
            null);
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.EditKubernetesUniverse);
    when(mockCommissioner.submit(any(TaskType.class), any(UniverseDefinitionTaskParams.class)))
        .thenReturn(fakeTaskUUID);

    new UniverseApi().editUniverse(customer.getUuid(), k8sUuid, universeEditSpec);

    ArgumentCaptor<UniverseConfigureTaskParams> v1EditParamsCapture =
        ArgumentCaptor.forClass(UniverseConfigureTaskParams.class);
    verify(mockCommissioner)
        .submit(eq(TaskType.EditKubernetesUniverse), v1EditParamsCapture.capture());
    UserIntent edited = v1EditParamsCapture.getValue().getPrimaryCluster().userIntent;
    UUID providerUuid = Util.getSingleProviderUUID(edited);
    UserIntent.K8SNodeResourceSpec tserverSpec = edited.getTserverK8SNodeResourceSpec(providerUuid);
    assertNotNull(tserverSpec);
    assertEquals(2.0, tserverSpec.cpuCoreCount, 0.001);
    assertEquals(4.0, tserverSpec.memoryGib, 0.001);
    UserIntent.K8SNodeResourceSpec masterSpec = edited.getMasterK8SNodeResourceSpec(providerUuid);
    assertNotNull(masterSpec);
    assertEquals(2.5, masterSpec.cpuCoreCount, 0.001);
    assertEquals(5.0, masterSpec.memoryGib, 0.001);
  }

  // A node_spec without instance_type keeps the stored one, so changing only the tserver spec
  // is not treated as an instance type change that requires both specs.
  @Test
  public void testEditUniverseV2TserverK8sSpecOnlyKeepsInstanceType() throws ApiException {
    UUID k8sUuid = setupK8sUniverseForResourceSpecEdit();
    UUID primaryUuid =
        Universe.getOrBadRequest(k8sUuid).getUniverseDetails().getPrimaryCluster().uuid;
    ClusterNodeSpec nodeSpec =
        new ClusterNodeSpec()
            .k8sTserverResourceSpec(
                new com.yugabyte.yba.v2.client.models.K8SNodeResourceSpec()
                    .cpuCoreCount(2.0)
                    .memoryGib(4.0));
    UniverseEditSpec universeEditSpec =
        new UniverseEditSpec()
            .expectedUniverseVersion(-1)
            .clusters(List.of(new ClusterEditSpec().uuid(primaryUuid).nodeSpec(nodeSpec)))
            .universeSettings(new UniverseSettings().expertMode(true));
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.EditKubernetesUniverse);
    when(mockCommissioner.submit(any(TaskType.class), any(UniverseDefinitionTaskParams.class)))
        .thenReturn(fakeTaskUUID);

    new UniverseApi().editUniverse(customer.getUuid(), k8sUuid, universeEditSpec);

    ArgumentCaptor<UniverseConfigureTaskParams> v1EditParamsCapture =
        ArgumentCaptor.forClass(UniverseConfigureTaskParams.class);
    verify(mockCommissioner)
        .submit(eq(TaskType.EditKubernetesUniverse), v1EditParamsCapture.capture());
    UserIntent edited = v1EditParamsCapture.getValue().getPrimaryCluster().userIntent;
    UUID providerUuid = Util.getSingleProviderUUID(edited);
    assertEquals("old.type", edited.getBaseInstanceType(providerUuid));
    UserIntent.K8SNodeResourceSpec tserverSpec = edited.getTserverK8SNodeResourceSpec(providerUuid);
    assertEquals(2.0, tserverSpec.cpuCoreCount, 0.001);
    assertEquals(4.0, tserverSpec.memoryGib, 0.001);
    UserIntent.K8SNodeResourceSpec masterSpec = edited.getMasterK8SNodeResourceSpec(providerUuid);
    assertEquals(2.5, masterSpec.cpuCoreCount, 0.001);
    assertEquals(5.0, masterSpec.memoryGib, 0.001);
  }

  // Primary has old.type with tserver spec 1.5/3.0 and master spec 2.5/5.0. A read replica never
  // gets a master spec.

  // A different instance type without a tserver spec derives the spec from that instance type.
  @Test
  public void testAddReadReplicaK8sNewInstanceTypeDerivesResourceSpec() throws ApiException {
    UserIntent replica = addK8sReadReplica("new.type", null);
    assertEquals("new.type", replica.getBaseInstanceType(Util.getSingleProviderUUID(replica)));
    assertReplicaTserverSpec(replica, 4.0, 8.0);
  }

  // The primary's instance type without a tserver spec inherits the primary's spec.
  @Test
  public void testAddReadReplicaK8sSameInstanceTypeInheritsResourceSpec() throws ApiException {
    UserIntent replica = addK8sReadReplica("old.type", null);
    assertReplicaTserverSpec(replica, 1.5, 3.0);
  }

  // An explicit tserver spec is used as is.
  @Test
  public void testAddReadReplicaK8sExplicitResourceSpec() throws ApiException {
    UserIntent replica =
        addK8sReadReplica(
            "new.type",
            new com.yugabyte.yba.v2.client.models.K8SNodeResourceSpec()
                .cpuCoreCount(2.0)
                .memoryGib(4.0));
    assertReplicaTserverSpec(replica, 2.0, 4.0);
  }

  // Neither instance type nor tserver spec inherits both from the primary.
  @Test
  public void testAddReadReplicaK8sInheritsInstanceTypeAndResourceSpec() throws ApiException {
    UserIntent replica = addK8sReadReplica(null, null);
    assertEquals("old.type", replica.getBaseInstanceType(Util.getSingleProviderUUID(replica)));
    assertReplicaTserverSpec(replica, 1.5, 3.0);
  }

  // Without custom resources pods are sized from the instance type, and the replica keeps no
  // resource spec from the primary.
  @Test
  public void testAddReadReplicaK8sWithoutCustomResourcesDropsResourceSpecs() throws ApiException {
    UserIntent replica = addK8sReadReplica(false, "old.type", null);
    UUID providerUuid = Util.getSingleProviderUUID(replica);
    assertNull(replica.getTserverK8SNodeResourceSpec(providerUuid));
    assertNull(replica.getMasterK8SNodeResourceSpec(providerUuid));
  }

  private UserIntent addK8sReadReplica(
      String instanceType, com.yugabyte.yba.v2.client.models.K8SNodeResourceSpec tserverSpec)
      throws ApiException {
    return addK8sReadReplica(true, instanceType, tserverSpec);
  }

  private UserIntent addK8sReadReplica(
      boolean customResources,
      String instanceType,
      com.yugabyte.yba.v2.client.models.K8SNodeResourceSpec tserverSpec)
      throws ApiException {
    UUID k8sUuid = setupK8sUniverseForResourceSpecEdit();
    when(mockRuntimeConfig.getBoolean(GlobalConfKeys.usek8sCustomResources.getKey()))
        .thenReturn(customResources);
    ClusterNodeSpec nodeSpec =
        new ClusterNodeSpec()
            .instanceType(instanceType)
            .k8sTserverResourceSpec(tserverSpec)
            .storageSpec(new ClusterStorageSpec().numVolumes(1).volumeSize(100));
    ClusterAddSpec clusterAddSpec =
        new ClusterAddSpec()
            .clusterType(
                com.yugabyte.yba.v2.client.models.ClusterAddSpec.ClusterTypeEnum.READ_REPLICA)
            .numNodes(3)
            .nodeSpec(nodeSpec)
            .providerSpec(
                new ClusterProviderEditSpec()
                    .addRegionListItem(Region.getByProvider(providerUuid).get(0).getUuid()));
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.EditKubernetesUniverse);
    when(mockCommissioner.submit(any(TaskType.class), any(UniverseDefinitionTaskParams.class)))
        .thenReturn(fakeTaskUUID);

    UUID newClusterUuid =
        new UniverseApi().addCluster(customer.getUuid(), k8sUuid, clusterAddSpec).getResourceUuid();

    ArgumentCaptor<UniverseDefinitionTaskParams> paramsCapture =
        ArgumentCaptor.forClass(UniverseDefinitionTaskParams.class);
    verify(mockCommissioner)
        .submit(eq(TaskType.ReadOnlyKubernetesClusterCreate), paramsCapture.capture());
    return paramsCapture.getValue().getClusterByUuid(newClusterUuid).userIntent;
  }

  private static void assertReplicaTserverSpec(UserIntent replica, double cpu, double memoryGib) {
    UUID providerUuid = Util.getSingleProviderUUID(replica);
    UserIntent.K8SNodeResourceSpec tserverSpec =
        replica.getTserverK8SNodeResourceSpec(providerUuid);
    assertNotNull(tserverSpec);
    assertEquals(cpu, tserverSpec.cpuCoreCount, 0.001);
    assertEquals(memoryGib, tserverSpec.memoryGib, 0.001);
    assertNull(replica.getMasterK8SNodeResourceSpec(providerUuid));
  }

  private UUID setupK8sUniverseForResourceSpecEdit() {
    Universe k8sUniverse = setupKubernetesUniverseInDB();
    UUID k8sUuid = k8sUniverse.getUniverseUUID();
    UUID k8sProviderUuid =
        UUID.fromString(k8sUniverse.getUniverseDetails().getPrimaryCluster().userIntent.provider);
    InstanceType.upsert(
        k8sProviderUuid, "old.type", 1.0, 2.0, new InstanceType.InstanceTypeDetails());
    InstanceType.upsert(
        k8sProviderUuid, "new.type", 4.0, 8.0, new InstanceType.InstanceTypeDetails());
    Universe.saveDetails(
        k8sUuid,
        univ ->
            TestUtils.existingProviderInitializer(
                    univ.getUniverseDetails().getPrimaryCluster().userIntent)
                .setInstanceType("old.type")
                .setNodeResourceSpec(k8sSpec(1.5, 3.0), ServerType.TSERVER)
                .setNodeResourceSpec(k8sSpec(2.5, 5.0), ServerType.MASTER));
    // API tests bind RuntimeConfigFactory to the mock, which is what the handler reads.
    when(mockRuntimeConfig.getBoolean(GlobalConfKeys.usek8sCustomResources.getKey()))
        .thenReturn(true);
    return k8sUuid;
  }

  private static UserIntent.K8SNodeResourceSpec k8sSpec(double cpu, double memoryGib) {
    UserIntent.K8SNodeResourceSpec spec = new UserIntent.K8SNodeResourceSpec();
    spec.cpuCoreCount = cpu;
    spec.memoryGib = memoryGib;
    return spec;
  }

  private UniverseEditSpec k8sNodeSpecEditSpec(
      UUID k8sUuid,
      String instanceType,
      com.yugabyte.yba.v2.client.models.K8SNodeResourceSpec tserverSpec,
      com.yugabyte.yba.v2.client.models.K8SNodeResourceSpec masterSpec)
      throws ApiException {
    UniverseSpec universeSpec =
        new UniverseApi().getUniverse(customer.getUuid(), k8sUuid).getSpec();
    ClusterSpec primaryClusterSpec =
        universeSpec.getClusters().stream()
            .filter(c -> c.getClusterType() == ClusterTypeEnum.PRIMARY)
            .findAny()
            .orElseThrow();
    ClusterNodeSpec nodeSpec = primaryClusterSpec.getNodeSpec();
    nodeSpec.instanceType(instanceType);
    nodeSpec.setK8sTserverResourceSpec(tserverSpec);
    nodeSpec.setK8sMasterResourceSpec(masterSpec);
    ClusterEditSpec clusterEditSpec =
        new ClusterEditSpec().uuid(primaryClusterSpec.getUuid()).nodeSpec(nodeSpec);
    return new UniverseEditSpec()
        .expectedUniverseVersion(-1)
        .clusters(List.of(clusterEditSpec))
        .universeSettings(new UniverseSettings().expertMode(true));
  }

  @Test
  public void testValidateKubernetesOverrides() throws Exception {
    setupProvider(Common.CloudType.kubernetes);
    Provider provider = Provider.get(customer.getUuid(), providerUuid);
    UniverseManagementHandler handler = app.injector().instanceOf(UniverseManagementHandler.class);
    KubernetesManager kubernetesManager = kubernetesManagerFactory.getManager();

    when(kubernetesManager.validateOverrides(any(), any(), any(), any(), any(), any()))
        .thenAnswer(
            invocation -> {
              String azCode = invocation.getArgument(5);
              Map<String, Object> parsedAzOverrides = invocation.getArgument(4);
              if (parsedAzOverrides != null && !parsedAzOverrides.isEmpty()) {
                return Set.of("helm template validation failed for " + azCode);
              }
              return Collections.emptySet();
            });

    Map<String, String> azOverrides = new HashMap<>();
    azOverrides.put("unknown-az", "tserver:\n  podLabels:\n    env: test");
    azOverrides.put("r2-az-1", "tserver:\n  podLabels:\n    env: test");
    azOverrides.put("r1-az-1", "tserver:\n  podLabels:\n    env: test");

    UniverseValidateKubernetesOverrides payload =
        new UniverseValidateKubernetesOverrides()
            .ybSoftwareVersion("2.20.0.0-b123")
            .nodePrefix("test-node-prefix")
            .isReadonlyCluster(false)
            .placementSpec(
                new api.v2.models.ClusterPlacementSpec()
                    .cloudList(
                        List.of(
                            Json.fromJson(
                                Json.toJson(placementFromProvider(3, 3)),
                                api.v2.models.PlacementCloud.class))))
            .overrides("")
            .azOverrides(azOverrides);

    YBAValidationResponse response =
        handler.validateKubernetesOverrides(fakeRequest, customer.getUuid(), payload);

    assertThat(
        response.getErrors(),
        hasItem(
            is(
                String.format(
                    "Provider %s doesn't have following AZs: [unknown-az]. "
                        + "But they are referred in AZ overrides",
                    provider.getName()))));
    assertThat(
        response.getErrors(),
        hasItem(
            containsString(
                "AZ overrides have following AZs for primary cluster: [r2-az-1]."
                    + " But no DB pods assigned to these AZs."
                    + "These overrides are not validated.")));
    assertThat(response.getErrors(), hasItem("helm template validation failed for r1-az-1"));
  }
}
