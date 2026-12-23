// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner;

import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyBoolean;
import static org.mockito.Mockito.atLeastOnce;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.verifyNoMoreInteractions;
import static org.mockito.Mockito.when;

import com.google.api.services.compute.model.AllocationSpecificSKUReservation;
import com.google.api.services.compute.model.Reservation;
import com.yugabyte.yw.cloud.gcp.GCPProjectApiClient;
import com.yugabyte.yw.cloud.gcp.GCPProjectApiClientFactory;
import com.yugabyte.yw.commissioner.tasks.subtasks.DoCapacityReservation;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.PlatformScheduler;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import java.time.Clock;
import java.time.Duration;
import java.time.Instant;
import java.time.OffsetDateTime;
import java.time.ZoneOffset;
import java.util.List;
import java.util.Map;
import java.util.UUID;
import org.junit.Before;
import org.junit.Test;

public class GcpCapacityReservationGCTest extends FakeDBApplication {

  private static final String ZONE = "us-west1-a";

  private GCPProjectApiClient apiClient;
  private GcpCapacityReservationGC gc;
  private Instant now = Instant.now();

  @Before
  public void setUp() {
    ModelFactory.gcpProvider(ModelFactory.testCustomer());
    apiClient = mock(GCPProjectApiClient.class);
    GCPProjectApiClientFactory clientFactory = mock(GCPProjectApiClientFactory.class);
    when(clientFactory.getClient(any())).thenReturn(apiClient);
    RuntimeConfGetter confGetter = mock(RuntimeConfGetter.class);
    when(confGetter.getGlobalConf(GlobalConfKeys.gcpCapacityReservationGcEnabled)).thenReturn(true);
    when(confGetter.getGlobalConf(GlobalConfKeys.gcpCapacityReservationGcEmptyAge))
        .thenReturn(Duration.ofHours(1));
    when(confGetter.getGlobalConf(GlobalConfKeys.gcpCapacityReservationGcFullAge))
        .thenReturn(Duration.ofHours(1));
    Clock clock = mock(Clock.class);
    when(clock.instant()).thenAnswer(i -> now);
    gc =
        new GcpCapacityReservationGC(
            mock(PlatformScheduler.class), confGetter, clientFactory, clock);
  }

  @Test
  public void testDeletesOnlyYbaCreatedReservations() throws Exception {
    Reservation ybaFull = ybaReservation(2L);
    Reservation ybaEmpty = ybaReservation(0L);
    Reservation ybaPartial = ybaReservation(1L);
    Reservation manualFull = reservation("manual-full", null, 2L);
    Reservation manualEmpty = reservation("manual-empty", "reserved for the db team", 0L);
    returnReservations(manualFull, ybaFull, manualEmpty, ybaPartial);
    gc.scheduleRunner();

    advance(Duration.ofHours(1));
    returnReservations(manualFull, ybaFull, manualEmpty, ybaEmpty, ybaPartial);
    gc.scheduleRunner();

    verify(apiClient, atLeastOnce()).listAllCapacityReservations();
    verify(apiClient).deleteCapacityReservation(ybaFull.getName(), ZONE, true);
    verify(apiClient).deleteCapacityReservationIfEmpty(ybaEmpty.getName(), ZONE);
    verifyNoMoreInteractions(apiClient);
  }

  @Test
  public void testFullReservationIsKeptUntilSeenFullForConfiguredTime() throws Exception {
    // Created hours ago, so only the time since it was first seen full can protect it.
    Reservation full = ybaReservation(2L);
    returnReservations(full);

    gc.scheduleRunner();
    advance(Duration.ofMinutes(59));
    gc.scheduleRunner();
    verify(apiClient, never()).deleteCapacityReservation(any(), any(), anyBoolean());

    advance(Duration.ofMinutes(1));
    gc.scheduleRunner();
    verify(apiClient).deleteCapacityReservation(full.getName(), ZONE, true);
  }

  @Test
  public void testFullTimeRestartsWhenReservationStopsBeingFull() throws Exception {
    Reservation reservation = ybaReservation(2L);
    returnReservations(reservation);
    gc.scheduleRunner();

    advance(Duration.ofMinutes(50));
    reservation.getSpecificReservation().setInUseCount(1L);
    gc.scheduleRunner();

    advance(Duration.ofMinutes(50));
    reservation.getSpecificReservation().setInUseCount(2L);
    gc.scheduleRunner();
    verify(apiClient, never()).deleteCapacityReservation(any(), any(), anyBoolean());

    advance(Duration.ofHours(1));
    gc.scheduleRunner();
    verify(apiClient).deleteCapacityReservation(reservation.getName(), ZONE, true);
  }

  private void returnReservations(Reservation... reservations) throws Exception {
    when(apiClient.listAllCapacityReservations()).thenReturn(Map.of(ZONE, List.of(reservations)));
  }

  private void advance(Duration duration) {
    now = now.plus(duration);
  }

  private static Reservation ybaReservation(long inUseCount) {
    return reservation(
        DoCapacityReservation.getGcpZoneInstanceCapacityReservationName(),
        "universe-name=u1\nuniverse-uuid=" + UUID.randomUUID(),
        inUseCount);
  }

  private static Reservation reservation(String name, String description, long inUseCount) {
    return new Reservation()
        .setName(name)
        .setDescription(description)
        .setCreationTimestamp(OffsetDateTime.now(ZoneOffset.UTC).minusHours(4).toString())
        .setSpecificReservation(
            new AllocationSpecificSKUReservation().setCount(2L).setInUseCount(inUseCount));
  }
}
