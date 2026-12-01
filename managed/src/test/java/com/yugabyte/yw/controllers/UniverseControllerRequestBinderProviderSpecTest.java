// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.controllers;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.when;
import static play.mvc.Http.Status.BAD_REQUEST;

import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.ClusterType;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.ProviderSpecification;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.models.Universe;
import java.util.ArrayList;
import java.util.List;
import java.util.Map;
import java.util.UUID;
import org.junit.Test;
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

  @Test
  public void testRejectsAddedProvider() {
    assertRejected(
        request(twoProviders()), storedUniverse(List.of(spec(PROVIDER_1, Map.of("a", "1")))));
  }
}
