// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.cloud.oci;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertThrows;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyString;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.doNothing;
import static org.mockito.Mockito.doReturn;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.spy;
import static org.mockito.Mockito.times;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;
import static play.mvc.Http.Status.CONFLICT;
import static play.mvc.Http.Status.NOT_FOUND;

import com.oracle.bmc.core.ComputeClient;
import com.oracle.bmc.core.ComputePaginators;
import com.oracle.bmc.core.model.CapacityReservationInstanceSummary;
import com.oracle.bmc.core.model.ComputeCapacityReservation;
import com.oracle.bmc.core.model.ComputeCapacityReservation.LifecycleState;
import com.oracle.bmc.core.model.ComputeCapacityReservationInstanceShapeSummary;
import com.oracle.bmc.core.model.ComputeCapacityReservationSummary;
import com.oracle.bmc.core.model.InstanceReservationConfig;
import com.oracle.bmc.core.model.InstanceReservationShapeConfigDetails;
import com.oracle.bmc.core.model.UpdateInstanceDetails;
import com.oracle.bmc.core.requests.CreateComputeCapacityReservationRequest;
import com.oracle.bmc.core.requests.DeleteComputeCapacityReservationRequest;
import com.oracle.bmc.core.requests.GetComputeCapacityReservationRequest;
import com.oracle.bmc.core.requests.ListComputeCapacityReservationInstanceShapesRequest;
import com.oracle.bmc.core.requests.ListComputeCapacityReservationInstancesRequest;
import com.oracle.bmc.core.requests.ListComputeCapacityReservationsRequest;
import com.oracle.bmc.core.requests.UpdateInstanceRequest;
import com.oracle.bmc.core.responses.CreateComputeCapacityReservationResponse;
import com.oracle.bmc.core.responses.GetComputeCapacityReservationResponse;
import com.oracle.bmc.core.responses.ListComputeCapacityReservationInstanceShapesResponse;
import com.oracle.bmc.core.responses.ListComputeCapacityReservationInstancesResponse;
import com.oracle.bmc.core.responses.ListComputeCapacityReservationsResponse;
import com.oracle.bmc.identity.IdentityClient;
import com.oracle.bmc.identity.model.AvailabilityDomain;
import com.oracle.bmc.identity.requests.ListAvailabilityDomainsRequest;
import com.oracle.bmc.identity.responses.ListAvailabilityDomainsResponse;
import com.oracle.bmc.model.BmcException;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.models.InstanceType;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.ProviderDetails;
import com.yugabyte.yw.models.ProviderDetails.CloudInfo;
import com.yugabyte.yw.models.helpers.provider.OCICloudInfo;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.UUID;
import org.junit.Before;
import org.junit.Test;
import org.mockito.ArgumentCaptor;

public class OCICloudImplCapacityReservationTest extends FakeDBApplication {

  private static final String REGION = "us-ashburn-1";
  private static final String COMPARTMENT = "ocid1.compartment.oc1..example";
  private static final String AD_1 = "Uocm:US-ASHBURN-AD-1";
  private static final String AD_2 = "Uocm:US-ASHBURN-AD-2";
  private static final String SHAPE = "VM.Standard2.4";
  private static final String NAME = "VM.Standard2.4-ad-1-universe-PRIMARY";
  private static final String RESERVATION_ID = "ocid1.capacityreservation.oc1..res1";

  private OCICloudImpl ociCloudImpl;
  private Provider provider;
  private ComputeClient computeClient;

  @Before
  public void setup() {
    // From the injector so that runtime config is available for the poll deadline.
    ociCloudImpl = spy(app.injector().instanceOf(OCICloudImpl.class));
    doNothing().when(ociCloudImpl).sleepBetweenPolls();

    provider = ModelFactory.ociProvider(ModelFactory.testCustomer());
    ProviderDetails details = new ProviderDetails();
    CloudInfo cloudInfo = new CloudInfo();
    cloudInfo.oci = OCICloudInfo.builder().ociCompartmentId(COMPARTMENT).ociRegion(REGION).build();
    details.setCloudInfo(cloudInfo);
    provider.setDetails(details);

    computeClient = mock(ComputeClient.class);
    doReturn(computeClient).when(ociCloudImpl).getComputeClient(provider, REGION);
    when(computeClient.getPaginators()).thenReturn(new ComputePaginators(computeClient));

    IdentityClient identityClient = mock(IdentityClient.class);
    doReturn(identityClient).when(ociCloudImpl).getIdentityClient(provider, REGION);
    when(identityClient.listAvailabilityDomains(any(ListAvailabilityDomainsRequest.class)))
        .thenReturn(
            ListAvailabilityDomainsResponse.builder()
                .items(
                    List.of(
                        AvailabilityDomain.builder().name(AD_1).build(),
                        AvailabilityDomain.builder().name(AD_2).build()))
                .build());
  }

  @Test
  public void testResolveAvailabilityDomainAcceptsYbopsFormats() {
    assertEquals("ocid1.ad.x", resolve("ocid1.ad.x"));
    assertEquals(AD_1, resolve("uocm:us-ashburn-ad-1"));
    assertEquals(AD_2, resolve("Availability Domain 2"));
    assertEquals(AD_2, resolve("us-ashburn-AD-2"));
    assertThrows(PlatformServiceException.class, () -> resolve("us-ashburn-ad-3"));
  }

  @Test
  public void testFlexShapeConfigUsesInstanceTypeCoresAndMemory() {
    assertNull(OCICloudImpl.getFlexShapeConfig(provider, SHAPE));
    assertThrows(
        PlatformServiceException.class,
        () -> OCICloudImpl.getFlexShapeConfig(provider, "VM.Standard.E4.Flex"));

    InstanceType.upsert(provider.getUuid(), "VM.Standard.E4.Flex", 2, 16.0, null);
    InstanceReservationShapeConfigDetails config =
        OCICloudImpl.getFlexShapeConfig(provider, "VM.Standard.E4.Flex");
    assertEquals(Float.valueOf(2), config.getOcpus());
    assertEquals(Float.valueOf(16), config.getMemoryInGBs());
  }

  @Test
  public void testReservedCountPrefersPerConfigCount() {
    // The top-level count stays 0 until the create work request finishes.
    assertEquals(3, OCICloudImpl.reservedCount(reservation(LifecycleState.Active, 3, 0L)));
    assertEquals(3, OCICloudImpl.reservedCount(reservation(LifecycleState.Active, 0, 3L)));
  }

  @Test
  public void testCreateWaitsUntilActiveAndReturnsId() {
    stubListReservations();
    when(computeClient.createComputeCapacityReservation(
            any(CreateComputeCapacityReservationRequest.class)))
        .thenReturn(
            CreateComputeCapacityReservationResponse.builder()
                .computeCapacityReservation(reservation(LifecycleState.Creating, 0, 0L))
                .build());
    stubGetReservation(
        reservation(LifecycleState.Creating, 0, 0L),
        reservation(LifecycleState.Active, 0, 0L),
        reservation(LifecycleState.Active, 3, 3L));

    assertEquals(RESERVATION_ID, create(3));

    ArgumentCaptor<CreateComputeCapacityReservationRequest> request =
        ArgumentCaptor.forClass(CreateComputeCapacityReservationRequest.class);
    verify(computeClient).createComputeCapacityReservation(request.capture());
    var details = request.getValue().getCreateComputeCapacityReservationDetails();
    assertEquals(AD_1, details.getAvailabilityDomain());
    assertEquals(NAME, details.getDisplayName());
    assertEquals(
        Long.valueOf(3), details.getInstanceReservationConfigs().get(0).getReservedCount());
    assertEquals("u1", details.getFreeformTags().get("universe-uuid"));
  }

  @Test
  public void testCreateDeletesReservationThatReservesTooFew() {
    stubListReservations();
    when(computeClient.createComputeCapacityReservation(
            any(CreateComputeCapacityReservationRequest.class)))
        .thenReturn(
            CreateComputeCapacityReservationResponse.builder()
                .computeCapacityReservation(reservation(LifecycleState.Creating, 0, 0L))
                .build());
    stubGetReservation(reservation(LifecycleState.Active, 1, 1L));
    doNothing().when(ociCloudImpl).deleteCapacityReservation(provider, REGION, RESERVATION_ID);

    assertThrows(PlatformServiceException.class, () -> create(3));
    verify(ociCloudImpl).deleteCapacityReservation(provider, REGION, RESERVATION_ID);
  }

  @Test
  public void testCreateReusesMatchingReservation() {
    stubListReservations(summary(RESERVATION_ID, NAME, LifecycleState.Active, null));
    stubGetReservation(reservation(LifecycleState.Active, 3, 3L));

    assertEquals(RESERVATION_ID, create(3));
    verify(computeClient, never()).createComputeCapacityReservation(any());
  }

  @Test
  public void testCreateRejectsReservationWithDifferentCount() {
    stubListReservations(summary(RESERVATION_ID, NAME, LifecycleState.Active, null));
    stubGetReservation(reservation(LifecycleState.Active, 2, 2L));

    assertThrows(PlatformServiceException.class, () -> create(3));
    verify(computeClient, never()).createComputeCapacityReservation(any());
  }

  @Test
  public void testCreateIgnoresReservationWithAnotherName() {
    // The display name filter of the list call can return differently named reservations.
    stubListReservations(
        summary("ocid1.capacityreservation.oc1..other", NAME + "-x", LifecycleState.Active, null));
    when(computeClient.createComputeCapacityReservation(
            any(CreateComputeCapacityReservationRequest.class)))
        .thenReturn(
            CreateComputeCapacityReservationResponse.builder()
                .computeCapacityReservation(reservation(LifecycleState.Creating, 0, 0L))
                .build());
    stubGetReservation(reservation(LifecycleState.Active, 3, 3L));

    assertEquals(RESERVATION_ID, create(3));
  }

  @Test
  public void testDeleteDetachesInstancesThenDeletes() {
    when(computeClient.listComputeCapacityReservationInstances(
            any(ListComputeCapacityReservationInstancesRequest.class)))
        .thenReturn(
            ListComputeCapacityReservationInstancesResponse.builder()
                .items(List.of(CapacityReservationInstanceSummary.builder().id("i1").build()))
                .build())
        .thenReturn(
            ListComputeCapacityReservationInstancesResponse.builder().items(List.of()).build());
    when(computeClient.getComputeCapacityReservation(
            any(GetComputeCapacityReservationRequest.class)))
        .thenReturn(getResponse(reservation(LifecycleState.Active, 3, 3L)))
        .thenThrow(bmcException(NOT_FOUND));

    ociCloudImpl.deleteCapacityReservation(provider, REGION, RESERVATION_ID);

    ArgumentCaptor<UpdateInstanceRequest> update =
        ArgumentCaptor.forClass(UpdateInstanceRequest.class);
    verify(computeClient).updateInstance(update.capture());
    UpdateInstanceDetails details = update.getValue().getUpdateInstanceDetails();
    assertEquals("", details.getCapacityReservationId());
    assertEquals(
        UpdateInstanceDetails.UpdateOperationConstraint.AvoidDowntime,
        details.getUpdateOperationConstraint());
    verify(computeClient)
        .deleteComputeCapacityReservation(any(DeleteComputeCapacityReservationRequest.class));
  }

  @Test
  public void testDeleteRetriesWhileInstancesAreLeaving() {
    stubNoReservationInstances();
    when(computeClient.getComputeCapacityReservation(
            any(GetComputeCapacityReservationRequest.class)))
        .thenReturn(getResponse(reservation(LifecycleState.Active, 3, 3L)))
        .thenReturn(getResponse(reservation(LifecycleState.Active, 3, 3L)))
        .thenReturn(getResponse(reservation(LifecycleState.Deleted, 3, 3L)));
    when(computeClient.deleteComputeCapacityReservation(
            any(DeleteComputeCapacityReservationRequest.class)))
        .thenThrow(bmcException(CONFLICT))
        .thenReturn(null);

    ociCloudImpl.deleteCapacityReservation(provider, REGION, RESERVATION_ID);

    verify(computeClient, times(2))
        .deleteComputeCapacityReservation(any(DeleteComputeCapacityReservationRequest.class));
  }

  @Test
  public void testDeleteOfMissingReservationSucceeds() {
    when(computeClient.getComputeCapacityReservation(
            any(GetComputeCapacityReservationRequest.class)))
        .thenThrow(bmcException(NOT_FOUND));

    ociCloudImpl.deleteCapacityReservation(provider, REGION, RESERVATION_ID);

    verify(computeClient, never()).deleteComputeCapacityReservation(any());
  }

  @Test
  public void testDeleteUniverseReservationsDeletesOnlyThoseTaggedWithTheUniverse() {
    UUID universeUUID = UUID.randomUUID();
    stubListReservations(
        summary(
            "ours", "a", LifecycleState.Active, Map.of("universe-uuid", universeUUID.toString())),
        summary("theirs", "b", LifecycleState.Active, Map.of("universe-uuid", "other")),
        summary("untagged", "c", LifecycleState.Active, null),
        summary(
            "gone",
            "d",
            LifecycleState.Deleting,
            Map.of("universe-uuid", universeUUID.toString())));
    doNothing().when(ociCloudImpl).deleteCapacityReservation(eq(provider), eq(REGION), anyString());

    assertEquals(
        List.of("ours"),
        ociCloudImpl.deleteUniverseCapacityReservations(provider, REGION, universeUUID));
    verify(ociCloudImpl).deleteCapacityReservation(provider, REGION, "ours");
    verify(ociCloudImpl, times(1)).deleteCapacityReservation(eq(provider), eq(REGION), anyString());
  }

  @Test
  public void testSupportedInstanceTypesListsReservableShapes() {
    when(computeClient.listComputeCapacityReservationInstanceShapes(
            any(ListComputeCapacityReservationInstanceShapesRequest.class)))
        .thenReturn(
            ListComputeCapacityReservationInstanceShapesResponse.builder()
                .items(
                    List.of(
                        ComputeCapacityReservationInstanceShapeSummary.builder()
                            .instanceShape(SHAPE)
                            .build(),
                        ComputeCapacityReservationInstanceShapeSummary.builder()
                            .instanceShape("VM.Standard.E4.Flex")
                            .build()))
                .build());

    assertEquals(
        Set.of(SHAPE, "VM.Standard.E4.Flex"),
        ociCloudImpl.getCapacityReservationSupportedInstanceTypes(
            provider, REGION, "us-ashburn-ad-1"));
  }

  private String resolve(String zone) {
    return ociCloudImpl.resolveAvailabilityDomain(provider, REGION, COMPARTMENT, zone);
  }

  private String create(int count) {
    return ociCloudImpl.createCapacityReservation(
        provider, NAME, REGION, "us-ashburn-ad-1", SHAPE, count, Map.of("universe-uuid", "u1"));
  }

  private void stubListReservations(ComputeCapacityReservationSummary... reservations) {
    when(computeClient.listComputeCapacityReservations(
            any(ListComputeCapacityReservationsRequest.class)))
        .thenReturn(
            ListComputeCapacityReservationsResponse.builder().items(List.of(reservations)).build());
  }

  private void stubGetReservation(
      ComputeCapacityReservation first, ComputeCapacityReservation... rest) {
    var stub =
        when(computeClient.getComputeCapacityReservation(
                any(GetComputeCapacityReservationRequest.class)))
            .thenReturn(getResponse(first));
    for (ComputeCapacityReservation reservation : rest) {
      stub = stub.thenReturn(getResponse(reservation));
    }
  }

  private void stubNoReservationInstances() {
    when(computeClient.listComputeCapacityReservationInstances(
            any(ListComputeCapacityReservationInstancesRequest.class)))
        .thenReturn(
            ListComputeCapacityReservationInstancesResponse.builder().items(List.of()).build());
  }

  private static GetComputeCapacityReservationResponse getResponse(
      ComputeCapacityReservation reservation) {
    return GetComputeCapacityReservationResponse.builder()
        .computeCapacityReservation(reservation)
        .build();
  }

  private static ComputeCapacityReservation reservation(
      LifecycleState state, long configCount, Long topLevelCount) {
    return ComputeCapacityReservation.builder()
        .id(RESERVATION_ID)
        .lifecycleState(state)
        .reservedInstanceCount(topLevelCount)
        .instanceReservationConfigs(
            List.of(
                InstanceReservationConfig.builder()
                    .instanceShape(SHAPE)
                    .reservedCount(configCount)
                    .build()))
        .build();
  }

  private static ComputeCapacityReservationSummary summary(
      String id, String name, LifecycleState state, Map<String, String> tags) {
    return ComputeCapacityReservationSummary.builder()
        .id(id)
        .displayName(name)
        .lifecycleState(state)
        .freeformTags(tags)
        .build();
  }

  private static BmcException bmcException(int status) {
    return new BmcException(status, "Error", "error", "req-id");
  }
}
