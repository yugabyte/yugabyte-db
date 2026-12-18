// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.aeon;

import static com.yugabyte.yw.common.AssertHelper.assertPlatformException;
import static org.hamcrest.MatcherAssert.assertThat;
import static org.hamcrest.Matchers.containsString;
import static org.hamcrest.Matchers.equalTo;
import static org.hamcrest.Matchers.hasSize;
import static org.hamcrest.Matchers.notNullValue;
import static org.hamcrest.Matchers.nullValue;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.doThrow;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.reset;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.verifyNoInteractions;
import static org.mockito.Mockito.when;
import static play.mvc.Http.Status.BAD_REQUEST;
import static play.mvc.Http.Status.CONFLICT;
import static play.mvc.Http.Status.NOT_FOUND;

import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.aeon.YbmServiceClient.ListedKey;
import com.yugabyte.yw.common.aeon.YbmServiceClient.YbmException;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.metrics.MetricService;
import com.yugabyte.yw.common.pa.PerfAdvisorClient;
import com.yugabyte.yw.common.pa.PerfAdvisorClient.ExportAuthType;
import com.yugabyte.yw.common.pa.PerfAdvisorClient.ExportConfig;
import com.yugabyte.yw.models.AeonIntegration;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.PACollector;
import com.yugabyte.yw.models.PerfAdvisorEndpoint;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.aeon.AeonIngestKey;
import com.yugabyte.yw.models.helpers.paendpoint.PaEndpointAuth;
import com.yugabyte.yw.models.helpers.paendpoint.PaEndpointAuthType;
import java.time.Clock;
import java.time.Duration;
import java.time.Instant;
import java.time.ZoneId;
import java.time.ZoneOffset;
import java.util.Date;
import java.util.List;
import java.util.UUID;
import org.junit.Before;
import org.junit.Test;
import play.mvc.Result;

public class AeonIntegrationServiceTest extends FakeDBApplication {

  private static final Duration LIFETIME = Duration.ofDays(30);

  private final UUID account = UUID.randomUUID();
  private final UUID project = UUID.randomUUID();
  private final UUID ybmIntegration = UUID.randomUUID();

  private Customer customer;
  private YbmServiceClient ybm;
  private PerfAdvisorClient paClient;
  private PACollector collector;
  private MutableClock clock;
  private AeonIntegrationService service;

  /** A clock the test moves, so key lifetimes pass on demand. */
  private static class MutableClock extends Clock {
    private Instant now = Instant.parse("2026-12-01T00:00:00Z");

    void advance(Duration duration) {
      now = now.plus(duration);
    }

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
  }

  @Before
  public void setUp() {
    customer = ModelFactory.testCustomer();
    ybm = mock(YbmServiceClient.class);
    paClient = mock(PerfAdvisorClient.class);
    collector = new PACollector();
    collector.setUuid(UUID.randomUUID());
    collector.setCustomerUUID(customer.getUuid());
    clock = new MutableClock();
    service =
        new AeonIntegrationService(
            ybm,
            paClient,
            app.injector().instanceOf(RuntimeConfGetter.class),
            app.injector().instanceOf(MetricService.class),
            clock);
  }

  /** A universe registered in online mode against the integration, on the collector. */
  private Universe sendingThrough(AeonIntegration integration) {
    Universe universe = ModelFactory.createUniverse(customer.getId());
    return Universe.saveDetails(
        universe.getUniverseUUID(),
        u -> {
          u.getUniverseDetails().setPaCollectorUuid(collector.getUuid());
          u.getUniverseDetails().setAeonIntegrationUuid(integration.getUuid());
        });
  }

  private AeonIngestKey key(String token) {
    Instant created = clock.instant();
    return new AeonIngestKey()
        .setId(UUID.randomUUID())
        .setToken(token)
        .setCreateTime(Date.from(created))
        .setExpiryTime(Date.from(created.plus(LIFETIME)));
  }

  private AeonIntegrationService.Spec spec(String name) {
    return new AeonIntegrationService.Spec(
        name,
        "https://cloud.example.com/",
        null,
        AeonTestTokens.serviceKey(account, project, ybmIntegration));
  }

  /** An integration as the sync loop leaves it after its first tick: holding {@code first}. */
  private AeonIntegration create(AeonIngestKey first) {
    AeonIntegration integration = service.create(customer.getUuid(), spec("aeon-prod"));
    when(ybm.create(any(), any(), any(), any())).thenReturn(first);
    service.rotateIfDue(integration);
    reset(ybm);
    return reload(integration);
  }

  private AeonIntegration reload(AeonIntegration integration) {
    return AeonIntegration.get(customer.getUuid(), integration.getUuid()).orElse(null);
  }

  /** Creating an integration only stores it: the first key is the sync loop's job. */
  @Test
  public void testCreateStoresTheIntegrationWithoutCallingOut() {
    AeonIntegration integration = service.create(customer.getUuid(), spec("aeon-prod"));

    AeonIntegration stored = reload(integration);
    assertThat(stored.getYbmAccountId(), equalTo(account));
    assertThat(stored.getYbmProjectId(), equalTo(project));
    assertThat(stored.getYbmIntegrationId(), equalTo(ybmIntegration));
    assertThat(stored.getYbmUrl(), equalTo("https://cloud.example.com"));
    // Left out, so YBM's own ingest endpoint.
    assertThat(stored.getIngestUrl(), equalTo("https://ingest.cloud.example.com"));
    assertThat(stored.getIngestKeys(), hasSize(0));
    assertThat(stored.getState(), equalTo(AeonIntegration.State.ACTIVE));
    verifyNoInteractions(ybm, paClient);
  }

  /** BYOC reaches YBM through its own ingest endpoint, set through the API. */
  @Test
  public void testAnIngestUrlSetIsKept() {
    AeonIntegration integration =
        service.create(
            customer.getUuid(),
            new AeonIntegrationService.Spec(
                "aeon-byoc",
                "https://cloud.example.com",
                "https://ingest.byoc.example.com/",
                AeonTestTokens.serviceKey(account, project, ybmIntegration)));

    assertThat(reload(integration).getIngestUrl(), equalTo("https://ingest.byoc.example.com"));
  }

  @Test
  public void testCreateRefusesATakenName() {
    service.create(customer.getUuid(), spec("aeon-prod"));

    Result result =
        assertPlatformException(() -> service.create(customer.getUuid(), spec("aeon-prod")));

    assertThat(result.status(), equalTo(BAD_REQUEST));
  }

  /** Collectors hold endpoints and integrations side by side, under their names. */
  @Test
  public void testCreateRefusesAPerfAdvisorEndpointsName() {
    PaEndpointAuth auth = new PaEndpointAuth();
    auth.setType(PaEndpointAuthType.BASIC);
    auth.setUsername("writer");
    auth.setPassword("s3cret");
    PerfAdvisorEndpoint endpoint = new PerfAdvisorEndpoint();
    endpoint.generateUUID();
    endpoint.setCustomerUUID(customer.getUuid());
    endpoint.setName("aeon-prod");
    endpoint.setCollectionEndpoint("https://byoc.example.com");
    endpoint.setMetricsEndpoint("https://byoc.example.com/api/v1/otlp/metrics");
    endpoint.setCollectionAuth(auth);
    endpoint.setMetricsAuth(auth);
    endpoint.setCreateTime(new Date());
    endpoint.setUpdateTime(new Date());
    endpoint.save();

    Result result =
        assertPlatformException(() -> service.create(customer.getUuid(), spec("aeon-prod")));

    assertThat(result.status(), equalTo(BAD_REQUEST));
    assertThat(play.test.Helpers.contentAsString(result), containsString("Perf Advisor Endpoint"));
  }

  @Test
  public void testTheFirstKeyIsMintedOnTheFirstTick() {
    AeonIntegration integration = service.create(customer.getUuid(), spec("aeon-prod"));
    AeonIngestKey first = key("key-1");
    when(ybm.create(any(), any(), any(), any())).thenReturn(first);

    AeonIntegration minted = service.rotateIfDue(integration);

    assertThat(minted.currentKey().get().getId(), equalTo(first.getId()));
    assertThat(reload(integration).getIngestKeys(), hasSize(1));
    verify(ybm)
        .create(
            eq("https://cloud.example.com"),
            any(),
            eq(new AeonServiceKey(account, project, ybmIntegration)),
            eq(LIFETIME));
  }

  @Test
  public void testAKeyIsKeptUntilHalfItsLifetimeHasPassed() {
    AeonIntegration integration = create(key("key-1"));
    clock.advance(LIFETIME.dividedBy(2).minusMinutes(1));

    service.rotateIfDue(integration);

    verify(ybm, never()).create(any(), any(), any(), any());
    assertThat(reload(integration).getIngestKeys(), hasSize(1));
  }

  @Test
  public void testADueKeyGetsAReplacementAndIsKeptUntilRevoked() {
    AeonIngestKey first = key("key-1");
    AeonIntegration integration = create(first);
    clock.advance(LIFETIME.dividedBy(2));
    AeonIngestKey second = key("key-2");
    when(ybm.create(any(), any(), any(), any())).thenReturn(second);

    AeonIntegration rotated = service.rotateIfDue(integration);

    assertThat(rotated.getIngestKeys(), hasSize(2));
    assertThat(rotated.currentKey().get().getId(), equalTo(second.getId()));
    assertThat(rotated.getUpdateTime().toInstant(), equalTo(clock.instant()));
    verify(ybm, never()).revoke(any(), any(), any(), any());

    service.revokeRetiredKeys(rotated);

    AeonIntegration stored = reload(integration);
    assertThat(stored.getIngestKeys(), hasSize(1));
    assertThat(stored.currentKey().get().getId(), equalTo(second.getId()));
    verify(ybm).revoke(any(), any(), any(), eq(first.getId()));
  }

  /** "Rotate now" only asks; the next tick mints, and clears the request. */
  @Test
  public void testARotationAskedForIsDoneOnTheNextTick() {
    AeonIntegration integration = create(key("key-1"));

    AeonIntegration requested = service.rotateNow(customer.getUuid(), integration.getUuid());

    assertThat(requested.isRotationRequested(), equalTo(true));
    verifyNoInteractions(ybm, paClient);

    AeonIngestKey second = key("key-2");
    when(ybm.create(any(), any(), any(), any())).thenReturn(second);
    AeonIntegration rotated = service.rotateIfDue(reload(integration));

    assertThat(rotated.isRotationRequested(), equalTo(false));
    assertThat(rotated.currentKey().get().getId(), equalTo(second.getId()));
  }

  /**
   * YBM refuses a third active key. One YBA does not hold can only be left from a mint whose result
   * was lost, so it is revoked to make room; the keys YBA holds are not touched.
   */
  @Test
  public void testAKeyYbaDoesNotHoldIsRevokedWhenYbmRefusesAnother() {
    AeonIngestKey first = key("key-1");
    AeonIntegration integration = create(first);
    UUID orphan = UUID.randomUUID();
    UUID revoked = UUID.randomUUID();
    AeonIngestKey second = key("key-2");
    when(ybm.create(any(), any(), any(), any()))
        .thenThrow(new YbmException(CONFLICT, "two active keys"))
        .thenReturn(second);
    when(ybm.list(any(), any(), any()))
        .thenReturn(
            List.of(
                new ListedKey(first.getId(), "ybm-ingest", "ACTIVE"),
                new ListedKey(orphan, "ybm-ingest", "ACTIVE"),
                new ListedKey(revoked, "ybm-ingest", "REVOKED")));
    service.rotateNow(customer.getUuid(), integration.getUuid());

    AeonIntegration rotated = service.rotateIfDue(reload(integration));

    verify(ybm).revoke(any(), any(), any(), eq(orphan));
    verify(ybm, never()).revoke(any(), any(), any(), eq(revoked));
    verify(ybm, never()).revoke(any(), any(), any(), eq(first.getId()));
    assertThat(rotated.currentKey().get().getId(), equalTo(second.getId()));
  }

  @Test
  public void testAFailedMintChangesNothing() {
    AeonIntegration integration = create(key("key-1"));
    clock.advance(LIFETIME.dividedBy(2));
    when(ybm.create(any(), any(), any(), any()))
        .thenThrow(new YbmException(503, "YugabyteDB Aeon is down"));

    assertThrowsYbm(503, () -> service.rotateIfDue(integration));

    assertThat(reload(integration).getIngestKeys(), hasSize(1));
  }

  @Test
  public void testTheTicksOutcomeIsRecordedAsLastError() {
    AeonIntegration integration = create(key("key-1"));

    service.reportStatus(integration, "collector down");

    AeonIntegration stored = reload(integration);
    assertThat(stored.getLastError(), equalTo("collector down"));
    assertThat(stored.getLastErrorTime().toInstant(), equalTo(clock.instant()));

    service.reportStatus(stored, null);

    stored = reload(integration);
    assertThat(stored.getLastError(), nullValue());
    assertThat(stored.getLastErrorTime(), nullValue());
  }

  @Test
  public void testARefusedServiceKeyIsDescribedForTheUser() {
    AeonIntegration integration = create(key("key-1"));

    String described =
        AeonIntegrationService.describe(new YbmException(401, "unauthorized"), integration);

    assertThat(described, containsString("refused the service key"));
  }

  @Test
  public void testAServiceKeyOfAnotherIntegrationIsRefused() {
    AeonIntegration integration = create(key("key-1"));
    AeonIntegrationService.Spec other =
        new AeonIntegrationService.Spec(
            "aeon-prod",
            "https://cloud.example.com",
            null,
            AeonTestTokens.serviceKey(account, project, UUID.randomUUID()));

    Result result =
        assertPlatformException(
            () -> service.update(customer.getUuid(), integration.getUuid(), other));

    assertThat(result.status(), equalTo(BAD_REQUEST));
    assertThat(play.test.Helpers.contentAsString(result), containsString("serviceKey"));
  }

  /** An edit is stored with a new update time, which is what makes the sync loop push it. */
  @Test
  public void testAnEditIsStoredForTheSyncLoopToPush() {
    AeonIntegration integration = create(key("key-1"));
    clock.advance(Duration.ofMinutes(5));
    AeonIntegrationService.Spec moved =
        new AeonIntegrationService.Spec(
            "aeon-prod", "https://cloud.example.com", "https://ingest.private.example.com", null);

    service.update(customer.getUuid(), integration.getUuid(), moved);

    AeonIntegration stored = reload(integration);
    assertThat(stored.getIngestUrl(), equalTo("https://ingest.private.example.com"));
    assertThat(stored.getUpdateTime().toInstant(), equalTo(clock.instant()));
    verifyNoInteractions(ybm, paClient);
  }

  @Test
  public void testDeleteIsRefusedWhileAUniverseSendsThroughIt() {
    AeonIntegration integration = create(key("key-1"));
    sendingThrough(integration);

    assertThrowsStatus(CONFLICT, () -> service.delete(customer.getUuid(), integration.getUuid()));

    assertThat(reload(integration).getState(), equalTo(AeonIntegration.State.ACTIVE));
  }

  /**
   * Delete only marks the integration; edits, rotations and registrations are refused from then.
   */
  @Test
  public void testDeleteMarksTheIntegrationForTheSyncLoop() {
    AeonIntegration integration = create(key("key-1"));

    service.delete(customer.getUuid(), integration.getUuid());

    assertThat(reload(integration).getState(), equalTo(AeonIntegration.State.DELETING));
    verifyNoInteractions(ybm, paClient);
    assertThrowsStatus(
        CONFLICT, () -> service.rotateNow(customer.getUuid(), integration.getUuid()));
    assertThrowsStatus(
        BAD_REQUEST, () -> service.getForRegistration(customer.getUuid(), integration.getUuid()));
  }

  /** Until its first key is minted, there is nothing to give a collector. */
  @Test
  public void testAnIntegrationWithoutAKeyCannotBeRegisteredAgainst() {
    AeonIntegration integration = service.create(customer.getUuid(), spec("aeon-prod"));

    assertThrowsStatus(
        BAD_REQUEST, () -> service.getForRegistration(customer.getUuid(), integration.getUuid()));
  }

  @Test
  public void testFinishingADeleteRemovesTheExportConfigAndRevokesTheKeys() {
    AeonIngestKey first = key("key-1");
    AeonIntegration integration = create(first);
    service.delete(customer.getUuid(), integration.getUuid());
    // A collector that never had it.
    doThrow(new PlatformServiceException(NOT_FOUND, "not found"))
        .when(paClient)
        .deleteExportConfig(any(), any());

    service.finishDelete(reload(integration), List.of(collector));

    assertThat(reload(integration), nullValue());
    verify(paClient).deleteExportConfig(collector, integration.getUuid());
    verify(ybm).revoke(any(), any(), any(), eq(first.getId()));
  }

  @Test
  public void testADeleteWaitsForEveryCollector() {
    AeonIntegration integration = create(key("key-1"));
    service.delete(customer.getUuid(), integration.getUuid());
    doThrow(new PlatformServiceException(502, "collector down"))
        .when(paClient)
        .deleteExportConfig(any(), any());

    assertThrowsStatus(502, () -> service.finishDelete(reload(integration), List.of(collector)));

    assertThat(reload(integration), notNullValue());
    verify(ybm, never()).revoke(any(), any(), any(), any());
  }

  /** A service key YBM no longer accepts cannot revoke anything; the keys expire on their own. */
  @Test
  public void testADeleteFinishesWhenYbmNoLongerTakesTheServiceKey() {
    AeonIntegration integration = create(key("key-1"));
    service.delete(customer.getUuid(), integration.getUuid());
    doThrow(new YbmException(401, "unauthorized")).when(ybm).revoke(any(), any(), any(), any());

    service.finishDelete(reload(integration), List.of(collector));

    assertThat(reload(integration), nullValue());
  }

  @Test
  public void testTheExportConfigCarriesTheNameAndOnlyTheUniversesData() {
    AeonIntegration integration = create(key("key-1"));

    ExportConfig config = AeonIntegrationService.toExportConfig(integration);

    assertThat(config.getId(), equalTo(integration.getUuid()));
    assertThat(config.getName(), equalTo("aeon-prod"));
    assertThat(config.getCollectionEndpoint(), equalTo("https://ingest.cloud.example.com"));
    assertThat(
        config.getMetricsEndpoint(),
        equalTo("https://ingest.cloud.example.com/api/v1/otlp/metrics"));
    assertThat(config.getCollectionAuth().getType(), equalTo(ExportAuthType.token));
    assertThat(config.getCollectionAuth().getPassword(), equalTo("key-1"));
    assertThat(config.getMetricsAuth().getPassword(), equalTo("key-1"));
    assertThat(config.getYbmAccountId(), equalTo(account.toString()));
    assertThat(config.getYbmProjectId(), equalTo(project.toString()));
    assertThat(config.isIncludeGlobalPaMetrics(), equalTo(false));
  }

  @Test
  public void testRemoveIfUnusedKeepsWhatAUniverseOnTheCollectorUses() {
    AeonIntegration integration = create(key("key-1"));
    Universe universe = sendingThrough(integration);

    service.removeIfUnused(collector, integration.getUuid());
    verify(paClient, never()).deleteExportConfig(any(), any());

    Universe.saveDetails(
        universe.getUniverseUUID(), u -> u.getUniverseDetails().setAeonIntegrationUuid(null));
    service.removeIfUnused(collector, integration.getUuid());
    verify(paClient).deleteExportConfig(collector, integration.getUuid());
  }

  private static void assertThrowsStatus(int status, Runnable runnable) {
    try {
      runnable.run();
    } catch (PlatformServiceException e) {
      assertThat(e.getHttpStatus(), equalTo(status));
      return;
    }
    throw new AssertionError("expected a PlatformServiceException with status " + status);
  }

  private static void assertThrowsYbm(int status, Runnable runnable) {
    try {
      runnable.run();
    } catch (YbmException e) {
      assertThat(e.getStatus(), equalTo(status));
      return;
    }
    throw new AssertionError("expected a YbmException with status " + status);
  }
}
