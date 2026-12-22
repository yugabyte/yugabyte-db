// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.controllers;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.mockStatic;
import static org.mockito.Mockito.when;
import static play.mvc.Http.Status.BAD_REQUEST;

import com.fasterxml.jackson.databind.node.ObjectNode;
import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.commissioner.tasks.UniverseTaskBase.ServerType;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.TestUtils;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.ClusterType;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.ProviderSpecification;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent.K8SNodeResourceSpec;
import com.yugabyte.yw.models.InstanceType;
import com.yugabyte.yw.models.Universe;
import java.util.ArrayList;
import java.util.List;
import java.util.Map;
import java.util.UUID;
import org.junit.Test;
import org.mockito.MockedStatic;
import play.libs.Json;

public class UniverseControllerRequestBinderProviderSpecTest {

  private static final UUID CLUSTER_UUID = UUID.randomUUID();
  private static final UUID PROVIDER_1 = UUID.randomUUID();
  private static final UUID PROVIDER_2 = UUID.randomUUID();

  private static ProviderSpecification spec(UUID provider, Map<String, String> tags) {
    ProviderSpecification spec = new ProviderSpecification();
    spec.setProviderUUID(provider);
    spec.setProviderType(CloudType.aws);
    spec.setInstanceTags(tags);
    return spec;
  }

  private static UniverseDefinitionTaskParams params(List<ProviderSpecification> specs) {
    UserIntent userIntent = new UserIntent();
    userIntent.providerSpecifications = specs == null ? null : new ArrayList<>(specs);
    Cluster cluster = new Cluster(ClusterType.PRIMARY, userIntent);
    cluster.uuid = CLUSTER_UUID;
    UniverseDefinitionTaskParams params = new UniverseDefinitionTaskParams();
    params.clusters = new ArrayList<>(List.of(cluster));
    return params;
  }

  // Round-trips through JSON, as a stored universe and a v1 request body do.
  private static Universe storedUniverse(List<ProviderSpecification> specs) {
    UniverseDefinitionTaskParams details =
        Json.fromJson(Json.toJson(params(specs)), UniverseDefinitionTaskParams.class);
    Universe universe = mock(Universe.class);
    when(universe.getUniverseDetails()).thenReturn(details);
    return universe;
  }

  private static UniverseDefinitionTaskParams request(List<ProviderSpecification> specs) {
    return Json.fromJson(Json.toJson(params(specs)), UniverseDefinitionTaskParams.class);
  }

  private static void assertRejected(UniverseDefinitionTaskParams request, Universe universe) {
    PlatformServiceException e =
        assertThrows(
            PlatformServiceException.class,
            () ->
                UniverseControllerRequestBinder.rejectProviderSpecificationChanges(
                    request, universe));
    assertEquals(BAD_REQUEST, e.getHttpStatus());
    assertTrue(e.getMessage().contains("only be created or changed through the v2 API"));
  }

  private static List<ProviderSpecification> twoProviders() {
    return List.of(spec(PROVIDER_1, Map.of("a", "1")), spec(PROVIDER_2, Map.of("b", "2")));
  }

  @Test
  public void testAllowsRequestWithoutProviderSpecifications() {
    UniverseControllerRequestBinder.rejectProviderSpecificationChanges(request(null), null);
    UniverseControllerRequestBinder.rejectProviderSpecificationChanges(
        request(null), storedUniverse(twoProviders()));
  }

  @Test
  public void testAllowsUnchangedProviderSpecifications() {
    UniverseControllerRequestBinder.rejectProviderSpecificationChanges(
        request(twoProviders()), storedUniverse(twoProviders()));
  }

  @Test
  public void testRejectsProviderSpecificationsOnCreate() {
    assertRejected(request(twoProviders()), null);
  }

  // An empty list for a cluster with no stored specifications is treated as not sent.
  @Test
  public void testAllowsEmptyProviderSpecificationsWhenNoneStored() {
    Universe[] universes = {null, storedUniverse(null), storedUniverse(List.of())};
    for (Universe universe : universes) {
      UniverseDefinitionTaskParams request = request(List.of());
      UniverseControllerRequestBinder.rejectProviderSpecificationChanges(request, universe);
      assertNull(request.getPrimaryCluster().userIntent.providerSpecifications);
    }
  }

  @Test
  public void testAllowsEmptyProviderSpecificationsOnNewCluster() {
    UniverseDefinitionTaskParams request = newReadReplicaRequest(List.of());
    UniverseControllerRequestBinder.rejectProviderSpecificationChanges(
        request, storedUniverse(twoProviders()));
    assertNull(request.clusters.get(0).userIntent.providerSpecifications);
  }

  // An empty list for a cluster with stored specifications would clear them.
  @Test
  public void testRejectsEmptyProviderSpecificationsWhenStored() {
    assertRejected(request(List.of()), storedUniverse(twoProviders()));
  }

  @Test
  public void testRejectsProviderSpecificationsOnClusterStoredWithout() {
    assertRejected(request(twoProviders()), storedUniverse(null));
  }

  @Test
  public void testRejectsChangedProviderSpecifications() {
    assertRejected(
        request(List.of(spec(PROVIDER_1, Map.of("a", "changed")), spec(PROVIDER_2, Map.of()))),
        storedUniverse(twoProviders()));
  }

  // A new read replica, as a v1 client builds from a copy of the primary's userIntent.
  private static UniverseDefinitionTaskParams newReadReplicaRequest(
      List<ProviderSpecification> specs) {
    UniverseDefinitionTaskParams params = params(null);
    params.clusters.clear();
    UserIntent userIntent = new UserIntent();
    userIntent.providerSpecifications = new ArrayList<>(specs);
    Cluster cluster = new Cluster(ClusterType.ASYNC, userIntent);
    cluster.uuid = UUID.randomUUID();
    params.clusters.add(cluster);
    return Json.fromJson(Json.toJson(params), UniverseDefinitionTaskParams.class);
  }

  // Each cluster has its own provider specifications, so a new one can't take the primary's.
  @Test
  public void testRejectsNewClusterWithPrimarySpecifications() {
    assertRejected(newReadReplicaRequest(twoProviders()), storedUniverse(twoProviders()));
  }

  @Test
  public void testRejectsNewClusterWithOtherSpecifications() {
    assertRejected(
        newReadReplicaRequest(List.of(spec(PROVIDER_1, Map.of("a", "1")))),
        storedUniverse(twoProviders()));
  }

  // A cluster sent without a uuid gets a random one on binding, so a read replica is matched by
  // type against the stored read replica rather than the primary.
  @Test
  public void testAllowsReadReplicaWithoutUuidSendingItsStoredSpecifications() {
    List<ProviderSpecification> replicaSpecs = List.of(spec(PROVIDER_2, Map.of("rr", "1")));
    UniverseDefinitionTaskParams details = params(twoProviders());
    UserIntent replicaIntent = new UserIntent();
    replicaIntent.providerSpecifications = new ArrayList<>(replicaSpecs);
    Cluster storedReplica = new Cluster(ClusterType.ASYNC, replicaIntent);
    storedReplica.uuid = UUID.randomUUID();
    details.clusters.add(storedReplica);
    Universe universe = mock(Universe.class);
    when(universe.getUniverseDetails())
        .thenReturn(Json.fromJson(Json.toJson(details), UniverseDefinitionTaskParams.class));

    ObjectNode requestJson = (ObjectNode) Json.toJson(newReadReplicaRequest(replicaSpecs));
    ((ObjectNode) requestJson.get("clusters").get(0)).remove("uuid");
    RuntimeConfGetter confGetter = mock(RuntimeConfGetter.class);
    when(confGetter.getGlobalConf(eq(GlobalConfKeys.usek8sCustomResources))).thenReturn(false);
    UniverseControllerRequestBinder.bindJsonToTaskParams(
        requestJson, UniverseDefinitionTaskParams.class, p -> universe, confGetter);
  }

  @Test
  public void testRejectsAddedProvider() {
    assertRejected(
        request(twoProviders()), storedUniverse(List.of(spec(PROVIDER_1, Map.of("a", "1")))));
  }

  private static K8SNodeResourceSpec resourceSpec(double cpu, double memoryGib) {
    K8SNodeResourceSpec spec = new K8SNodeResourceSpec();
    spec.cpuCoreCount = cpu;
    spec.memoryGib = memoryGib;
    return spec;
  }

  // With custom k8s resources, binding derives the resource specs from the instance type. A stored
  // spec whose resources differ from the instance type must still match when sent back unchanged.
  @Test
  public void testAllowsUnchangedKubernetesSpecificationWithCustomResources() {
    UserIntent userIntent = new UserIntent();
    TestUtils.specificationProviderInitializer(userIntent, PROVIDER_1)
        .setProviderType(CloudType.kubernetes)
        .setInstanceType("small")
        .setNodeResourceSpec(resourceSpec(5.0, 6.0), ServerType.TSERVER)
        .setNodeResourceSpec(resourceSpec(5.0, 6.0), ServerType.MASTER);
    Cluster cluster = new Cluster(ClusterType.PRIMARY, userIntent);
    cluster.uuid = CLUSTER_UUID;
    UniverseDefinitionTaskParams params = new UniverseDefinitionTaskParams();
    params.clusters = new ArrayList<>(List.of(cluster));
    UniverseDefinitionTaskParams details =
        Json.fromJson(Json.toJson(params), UniverseDefinitionTaskParams.class);
    Universe universe = mock(Universe.class);
    when(universe.getUniverseDetails()).thenReturn(details);
    RuntimeConfGetter confGetter = mock(RuntimeConfGetter.class);
    when(confGetter.getGlobalConf(eq(GlobalConfKeys.usek8sCustomResources))).thenReturn(true);
    InstanceType instanceType = mock(InstanceType.class);
    when(instanceType.getNumCores()).thenReturn(1.0);
    when(instanceType.getMemSizeGB()).thenReturn(2.0);

    try (MockedStatic<InstanceType> instanceTypes = mockStatic(InstanceType.class)) {
      instanceTypes
          .when(() -> InstanceType.getOrBadRequest(PROVIDER_1, "small"))
          .thenReturn(instanceType);
      UniverseDefinitionTaskParams bound =
          UniverseControllerRequestBinder.bindJsonToTaskParams(
              (ObjectNode) Json.toJson(params),
              UniverseDefinitionTaskParams.class,
              p -> universe,
              confGetter);

      // The resource specs are still derived, after the comparison.
      assertEquals(
          1.0,
          bound
              .getPrimaryCluster()
              .userIntent
              .getTserverK8SNodeResourceSpec(PROVIDER_1)
              .cpuCoreCount,
          0.001);
    }
  }

  // v1 requests can't set or clear the flag the v2 API sets.
  @Test
  public void testKeepsStoredUseProviderSpecs() {
    Universe universe = storedUniverse(twoProviders());
    universe.getUniverseDetails().getPrimaryCluster().userIntent.useProviderSpecs = true;
    UniverseDefinitionTaskParams request = request(twoProviders());

    UniverseControllerRequestBinder.keepStoredUseProviderSpecs(request, universe);

    assertTrue(request.getPrimaryCluster().userIntent.useProviderSpecs);
  }

  @Test
  public void testIgnoresRequestedUseProviderSpecs() {
    UniverseDefinitionTaskParams create = request(null);
    create.getPrimaryCluster().userIntent.useProviderSpecs = true;

    UniverseControllerRequestBinder.keepStoredUseProviderSpecs(create, null);

    assertFalse(create.getPrimaryCluster().userIntent.useProviderSpecs);
  }

  // A new read replica doesn't take the primary's value.
  @Test
  public void testNewClusterIsOffProviderSpecs() {
    Universe universe = storedUniverse(twoProviders());
    universe.getUniverseDetails().getPrimaryCluster().userIntent.useProviderSpecs = true;
    UniverseDefinitionTaskParams request = request(twoProviders());
    Cluster readReplica = new Cluster(ClusterType.ASYNC, new UserIntent());
    request.clusters.add(readReplica);

    UniverseControllerRequestBinder.keepStoredUseProviderSpecs(request, universe);

    assertTrue(request.getPrimaryCluster().userIntent.useProviderSpecs);
    assertFalse(readReplica.userIntent.useProviderSpecs);
  }

  private static UserIntent singleProviderIntent(String instanceType) {
    UserIntent userIntent = new UserIntent();
    userIntent.provider = PROVIDER_1.toString();
    userIntent.providerType = CloudType.aws;
    userIntent.instanceType = instanceType;
    return userIntent;
  }

  private static RuntimeConfGetter multicloudEnabled() {
    RuntimeConfGetter confGetter = mock(RuntimeConfGetter.class);
    when(confGetter.getGlobalConf(GlobalConfKeys.multicloudEnabled)).thenReturn(true);
    return confGetter;
  }

  @Test
  public void testConvertsOnlyClustersStoredWithProviderSpecifications() {
    UniverseDefinitionTaskParams stored = params(List.of(spec(PROVIDER_1, Map.of())));
    Cluster storedReadReplica = new Cluster(ClusterType.ASYNC, singleProviderIntent("c5.large"));
    stored.clusters.add(storedReadReplica);
    UniverseDefinitionTaskParams request = params(null);
    request.getPrimaryCluster().userIntent = singleProviderIntent("c5.xlarge");
    Cluster readReplica = new Cluster(ClusterType.ASYNC, singleProviderIntent("c5.xlarge"));
    readReplica.uuid = storedReadReplica.uuid;
    request.clusters.add(readReplica);

    Util.convertOldSchemaToProviderSpecifications(
        multicloudEnabled(), request, Util.isStoredWithProviderSpecifications(stored));

    UserIntent primaryIntent = request.getPrimaryCluster().userIntent;
    assertEquals(1, primaryIntent.providerSpecifications.size());
    assertNull(primaryIntent.instanceType);
    assertNull(readReplica.userIntent.providerSpecifications);
    assertEquals("c5.xlarge", readReplica.userIntent.instanceType);
  }

  @Test
  public void testConvertsNewClusterAsStoredPrimary() {
    UniverseDefinitionTaskParams stored = params(List.of(spec(PROVIDER_1, Map.of())));
    UniverseDefinitionTaskParams request = params(List.of(spec(PROVIDER_1, Map.of())));
    Cluster readReplica = new Cluster(ClusterType.ASYNC, singleProviderIntent("c5.large"));
    request.clusters.add(readReplica);

    Util.convertOldSchemaToProviderSpecifications(
        multicloudEnabled(), request, Util.isStoredWithProviderSpecifications(stored));

    assertEquals(1, readReplica.userIntent.providerSpecifications.size());
  }
}
