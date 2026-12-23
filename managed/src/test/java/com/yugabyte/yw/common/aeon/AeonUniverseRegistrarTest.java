// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.aeon;

import static org.hamcrest.MatcherAssert.assertThat;
import static org.hamcrest.Matchers.containsString;
import static org.hamcrest.Matchers.equalTo;
import static org.hamcrest.Matchers.notNullValue;
import static org.hamcrest.Matchers.nullValue;
import static org.junit.Assert.assertThrows;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.doThrow;
import static org.mockito.Mockito.inOrder;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.reset;
import static org.mockito.Mockito.times;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.verifyNoInteractions;
import static org.mockito.Mockito.when;
import static play.mvc.Http.Status.INTERNAL_SERVER_ERROR;

import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.aeon.AeonUniverseRegistrar.AeonRegistrationException;
import com.yugabyte.yw.common.aeon.YbmServiceClient.PerfAdvisorStatus;
import com.yugabyte.yw.common.aeon.YbmServiceClient.YbmException;
import com.yugabyte.yw.models.AeonIntegration;
import com.yugabyte.yw.models.AeonRegisteredUniverse;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.Universe;
import java.time.Clock;
import java.time.Duration;
import java.time.Instant;
import java.time.ZoneId;
import java.time.ZoneOffset;
import java.util.Date;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.UUID;
import org.junit.Before;
import org.junit.Test;
import org.mockito.InOrder;
import play.libs.Json;

public class AeonUniverseRegistrarTest extends FakeDBApplication {

  private Customer customer;
  private YbmServiceClient ybm;
  private AeonUniverseExport export;
  private MutableClock clock;
  private AeonUniverseRegistrar registrar;
  private AeonIntegration integration;
  private Universe universe;
  private Map<UUID, String> errors;

  private static class MutableClock extends Clock {
    private Instant now = Instant.parse("2026-12-01T00:00:00Z");

    @Override
    public ZoneId getZone() {
      return ZoneOffset.UTC;
    }

    @Override
    public Clock withZone(ZoneId zone) {
      return this;
    }

    @Override
    public Instant instant() {
      return now;
    }

    void advance(Duration duration) {
      now = now.plus(duration);
    }
  }

  @Before
  public void setUp() {
    customer = ModelFactory.testCustomer();
    ybm = mock(YbmServiceClient.class);
    export = mock(AeonUniverseExport.class);
    when(export.registration(any())).thenReturn(Json.newObject());
    clock = new MutableClock();
    registrar = new AeonUniverseRegistrar(ybm, export, clock);
    integration = integration("aeon-prod");
    universe = ModelFactory.createUniverse("u1", customer.getId());
    universe = use(universe, integration);
    errors = new HashMap<>();
  }

  private AeonIntegration integration(String name) {
    AeonIntegration result = new AeonIntegration();
    result.setUuid(UUID.randomUUID());
    result.setCustomerUUID(customer.getUuid());
    result.setName(name);
    result.setYbmUrl("https://cloud.example.com");
    result.setIngestUrl("https://ingest.cloud.example.com");
    UUID account = UUID.randomUUID();
    UUID project = UUID.randomUUID();
    UUID ybmIntegration = UUID.randomUUID();
    result.setServiceKey(AeonTestTokens.serviceKey(account, project, ybmIntegration));
    result.setYbmAccountId(account);
    result.setYbmProjectId(project);
    result.setYbmIntegrationId(ybmIntegration);
    result.setCreateTime(new Date());
    result.setUpdateTime(new Date());
    result.save();
    return result;
  }

  private static Universe use(Universe universe, AeonIntegration integration) {
    return Universe.saveDetails(
        universe.getUniverseUUID(),
        u ->
            u.getUniverseDetails()
                .setAeonIntegrationUuid(integration == null ? null : integration.getUuid()));
  }

  private void tick(AeonIntegration... integrations) {
    registrar.sync(List.of(integrations), Universe.getAllWithoutResources(customer), errors);
  }

  @Test
  public void testRegistersAUniverseThatUsesTheIntegration() {
    tick(integration);

    verify(ybm)
        .register(
            eq("https://cloud.example.com"),
            eq(integration.getServiceKey()),
            eq(AeonIntegrationService.claims(integration)),
            eq(universe.getUniverseUUID()),
            any());
    AeonRegisteredUniverse registered = AeonRegisteredUniverse.get(universe.getUniverseUUID());
    assertThat(registered.getIntegrationUuid(), equalTo(integration.getUuid()));
    assertThat(errors.isEmpty(), equalTo(true));
  }

  /** An unchanged universe is pushed again only as a heartbeat, once an hour. */
  @Test
  public void testPushesAgainOnlyWhenTheUniverseChangesOrTheHeartbeatIsDue() {
    tick(integration);
    tick(integration);
    verify(ybm, times(1)).register(any(), any(), any(), any(), any());

    Universe.saveDetails(universe.getUniverseUUID(), u -> u.getUniverseDetails().nodePrefix = "x");
    tick(integration);
    verify(ybm, times(2)).register(any(), any(), any(), any(), any());

    clock.advance(Duration.ofMinutes(59));
    tick(integration);
    verify(ybm, times(2)).register(any(), any(), any(), any(), any());

    clock.advance(Duration.ofMinutes(2));
    tick(integration);
    verify(ybm, times(3)).register(any(), any(), any(), any(), any());
  }

  @Test
  public void testARefusedRegistrationIsReportedAndRetried() {
    doThrow(new YbmException(400, "YugabyteDB Aeon refused to register universe (HTTP 400)"))
        .when(ybm)
        .register(any(), any(), any(), any(), any());

    tick(integration);

    assertThat(AeonRegisteredUniverse.get(universe.getUniverseUUID()), nullValue());
    assertThat(errors.get(integration.getUuid()), containsString("Could not register universe u1"));

    reset(ybm);
    tick(integration);
    verify(ybm).register(any(), any(), any(), any(), any());
    assertThat(AeonRegisteredUniverse.get(universe.getUniverseUUID()), notNullValue());
  }

  @Test
  public void testDeregistersAUniverseThatNoLongerUsesTheIntegration() {
    tick(integration);
    use(universe, null);

    tick(integration);

    verify(ybm)
        .deregister(
            eq("https://cloud.example.com"),
            eq(integration.getServiceKey()),
            eq(AeonIntegrationService.claims(integration)),
            eq(universe.getUniverseUUID()));
    assertThat(AeonRegisteredUniverse.get(universe.getUniverseUUID()), nullValue());
  }

  @Test
  public void testDeregistersADeletedUniverse() {
    tick(integration);
    Universe.delete(universe.getUniverseUUID());

    tick(integration);

    verify(ybm).deregister(any(), any(), any(), eq(universe.getUniverseUUID()));
    assertThat(AeonRegisteredUniverse.get(universe.getUniverseUUID()), nullValue());
  }

  @Test
  public void testAFailedDeregistrationIsKeptAndRetried() {
    tick(integration);
    use(universe, null);
    doThrow(new YbmException(502, "unreachable")).when(ybm).deregister(any(), any(), any(), any());

    tick(integration);

    assertThat(AeonRegisteredUniverse.get(universe.getUniverseUUID()), notNullValue());
    assertThat(errors.get(integration.getUuid()), containsString("Could not deregister universe"));

    reset(ybm);
    tick(integration);
    verify(ybm).deregister(any(), any(), any(), eq(universe.getUniverseUUID()));
    assertThat(AeonRegisteredUniverse.get(universe.getUniverseUUID()), nullValue());
  }

  /** Deleting an integration does not wait on YBM; YBM drops what it stops hearing from. */
  @Test
  public void testAnIntegrationBeingDeletedDropsWhatYbmWillNotDeregister() {
    tick(integration);
    use(universe, null);
    integration.setState(AeonIntegration.State.DELETING);
    integration.update();
    doThrow(new YbmException(401, "unauthorized")).when(ybm).deregister(any(), any(), any(), any());

    tick(integration);

    assertThat(AeonRegisteredUniverse.get(universe.getUniverseUUID()), nullValue());
    assertThat(errors.isEmpty(), equalTo(true));
  }

  /** A universe moved to another integration leaves the first before it registers with the next. */
  @Test
  public void testAUniverseMovedToAnotherIntegrationMovesInOneTick() {
    AeonIntegration other = integration("aeon-other");
    tick(integration, other);
    use(universe, other);

    tick(integration, other);

    InOrder order = inOrder(ybm);
    order
        .verify(ybm)
        .deregister(any(), eq(integration.getServiceKey()), any(), eq(universe.getUniverseUUID()));
    order
        .verify(ybm)
        .register(any(), eq(other.getServiceKey()), any(), eq(universe.getUniverseUUID()), any());
    assertThat(
        AeonRegisteredUniverse.get(universe.getUniverseUUID()).getIntegrationUuid(),
        equalTo(other.getUuid()));
  }

  @Test
  public void testUniversesWithoutAnIntegrationAreLeftAlone() {
    use(universe, null);

    tick(integration);

    verifyNoInteractions(ybm);
    verify(export, never()).registration(any());
  }

  @Test
  public void testRegisterNowPushesAndRecordsTheUniverse() {
    when(ybm.register(any(), any(), any(), any(), any()))
        .thenReturn(new PerfAdvisorStatus(true, true, null));

    registrar.registerNow(integration, universe);

    verify(ybm)
        .register(
            any(), eq(integration.getServiceKey()), any(), eq(universe.getUniverseUUID()), any());
    assertThat(
        AeonRegisteredUniverse.get(universe.getUniverseUUID()).getIntegrationUuid(),
        equalTo(integration.getUuid()));

    // The sync loop does not push the same universe again before the heartbeat is due.
    reset(ybm);
    tick(integration);
    verify(ybm, never()).register(any(), any(), any(), any(), any());
  }

  @Test
  public void testRegisterNowThrowsWhatYbmRefused() {
    doThrow(new YbmException(400, "YugabyteDB Aeon refused to register universe (HTTP 400): bad"))
        .when(ybm)
        .register(any(), any(), any(), any(), any());

    AeonRegistrationException e =
        assertThrows(
            AeonRegistrationException.class, () -> registrar.registerNow(integration, universe));

    assertThat(e.getMessage(), containsString("Could not register universe u1"));
    assertThat(e.getMessage(), containsString("bad"));
    assertThat(AeonRegisteredUniverse.get(universe.getUniverseUUID()), nullValue());
  }

  /**
   * YBM has the universe even when its Perf Advisor turns it down, so the registration is recorded,
   * for the sync loop to deregister if the task fails.
   */
  @Test
  public void testRegisterNowThrowsWhenYbmsPerfAdvisorCannotTakeTheUniverse() {
    when(ybm.register(any(), any(), any(), any(), any()))
        .thenReturn(new PerfAdvisorStatus(true, false, "The universe exports no metrics"));

    AeonRegistrationException e =
        assertThrows(
            AeonRegistrationException.class, () -> registrar.registerNow(integration, universe));

    assertThat(e.getMessage(), containsString("its Perf Advisor cannot take it"));
    assertThat(e.getMessage(), containsString("The universe exports no metrics"));
    assertThat(AeonRegisteredUniverse.get(universe.getUniverseUUID()), notNullValue());
  }

  @Test
  public void testRegisterNowMovesAUniverseFromItsPreviousIntegration() {
    AeonIntegration other = integration("aeon-other");
    tick(integration);

    Universe.saveDetails(
        universe.getUniverseUUID(), u -> u.getUniverseDetails().updateInProgress = true);
    registrar.registerNow(other, universe);
    // The task has not yet switched the universe over; the sync loop leaves it alone meanwhile.
    clock.advance(AeonUniverseRegistrar.HEARTBEAT);
    tick(integration, other);

    verify(ybm, times(1))
        .register(
            any(), eq(integration.getServiceKey()), any(), eq(universe.getUniverseUUID()), any());
    verify(ybm, never())
        .deregister(any(), eq(other.getServiceKey()), any(), eq(universe.getUniverseUUID()));
    InOrder order = inOrder(ybm);
    order
        .verify(ybm)
        .deregister(any(), eq(integration.getServiceKey()), any(), eq(universe.getUniverseUUID()));
    order
        .verify(ybm)
        .register(any(), eq(other.getServiceKey()), any(), eq(universe.getUniverseUUID()), any());
    assertThat(
        AeonRegisteredUniverse.get(universe.getUniverseUUID()).getIntegrationUuid(),
        equalTo(other.getUuid()));
  }

  /** A task changing the universe may be registering it right now; it is left until it is done. */
  @Test
  public void testAUniverseBeingUpdatedIsNotDeregistered() {
    tick(integration);
    use(universe, null);
    Universe.saveDetails(
        universe.getUniverseUUID(), u -> u.getUniverseDetails().updateInProgress = true);

    tick(integration);

    verify(ybm, never()).deregister(any(), any(), any(), any());
    assertThat(AeonRegisteredUniverse.get(universe.getUniverseUUID()), notNullValue());
  }

  @Test
  public void testAPerfAdvisorErrorIsReportedUntilTheNextPushClearsIt() {
    when(ybm.register(any(), any(), any(), any(), any()))
        .thenReturn(new PerfAdvisorStatus(true, false, "no metrics"));

    tick(integration);
    assertThat(
        errors.get(integration.getUuid()), containsString("cannot take universe u1: no metrics"));

    // Not pushed again yet: still reported.
    errors.clear();
    tick(integration);
    assertThat(errors.get(integration.getUuid()), containsString("no metrics"));

    when(ybm.register(any(), any(), any(), any(), any()))
        .thenReturn(new PerfAdvisorStatus(true, true, null));
    clock.advance(AeonUniverseRegistrar.HEARTBEAT);
    errors.clear();
    tick(integration);
    assertThat(errors.isEmpty(), equalTo(true));
  }

  /** An unreachable YBM is not called again for the integration's other universes that tick. */
  @Test
  public void testAnUnreachableYbmIsNotCalledAgainInTheSameTick() {
    Universe second = use(ModelFactory.createUniverse("u2", customer.getId()), integration);
    doThrow(new PlatformServiceException(INTERNAL_SERVER_ERROR, "connection timed out"))
        .when(ybm)
        .register(any(), any(), any(), any(), any());

    tick(integration);

    verify(ybm, times(1)).register(any(), any(), any(), any(), any());
    assertThat(errors.get(integration.getUuid()), containsString("connection timed out"));

    reset(ybm);
    errors.clear();
    tick(integration);
    verify(ybm, times(2)).register(any(), any(), any(), any(), any());
    assertThat(AeonRegisteredUniverse.get(second.getUniverseUUID()), notNullValue());
  }

  /** A refusal is about one universe; the others are still pushed. */
  @Test
  public void testARefusalDoesNotStopTheOtherUniverses() {
    use(ModelFactory.createUniverse("u2", customer.getId()), integration);
    doThrow(new YbmException(400, "bad universe"))
        .when(ybm)
        .register(any(), any(), any(), any(), any());

    tick(integration);

    verify(ybm, times(2)).register(any(), any(), any(), any(), any());
  }

  /** While the old integration will not let a universe go, the new one says why it lacks it. */
  @Test
  public void testAMoveWaitingOnADeregistrationIsReportedOnTheNewIntegration() {
    AeonIntegration other = integration("aeon-other");
    tick(integration, other);
    use(universe, other);
    doThrow(new YbmException(401, "unauthorized")).when(ybm).deregister(any(), any(), any(), any());
    errors.clear();

    tick(integration, other);

    assertThat(
        errors.get(other.getUuid()),
        containsString(
            "Universe u1 is waiting to be deregistered from Aeon integration 'aeon-prod'"));
    verify(ybm, never())
        .register(any(), eq(other.getServiceKey()), any(), eq(universe.getUniverseUUID()), any());
  }
}
