// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.aeon;

import static com.yugabyte.yw.common.AssertHelper.assertPlatformException;
import static org.hamcrest.MatcherAssert.assertThat;
import static org.hamcrest.Matchers.containsString;
import static org.hamcrest.Matchers.equalTo;
import static org.hamcrest.Matchers.hasSize;
import static org.hamcrest.Matchers.notNullValue;
import static org.hamcrest.Matchers.nullValue;
import static org.junit.Assert.assertThrows;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.doThrow;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.reset;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.verifyNoInteractions;
import static org.mockito.Mockito.when;
import static play.mvc.Http.Status.BAD_GATEWAY;
import static play.mvc.Http.Status.BAD_REQUEST;
import static play.mvc.Http.Status.CONFLICT;
import static play.mvc.Http.Status.NOT_FOUND;

import com.yugabyte.yw.common.AssertHelper;
import com.yugabyte.yw.common.BeanValidator;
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
import com.yugabyte.yw.models.MetricKey;
import com.yugabyte.yw.models.PACollector;
import com.yugabyte.yw.models.PerfAdvisorEndpoint;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.PlatformMetrics;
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
    collector = newCollector("http://collector-1:8080");
    clock = new MutableClock();
    service =
        new AeonIntegrationService(
            ybm,
            paClient,
            app.injector().instanceOf(RuntimeConfGetter.class),
            app.injector().instanceOf(MetricService.class),
            app.injector().instanceOf(BeanValidator.class),
            clock);
  }

  /** A universe registered in connected mode against the integration, on the collector. */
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
        AeonTestTokens.serviceKey(account, project, ybmIntegration),
        null);
  }

  /** A new integration whose first key YBM mints as {@code first}. */
  private AeonIntegration create(AeonIngestKey first) {
    when(ybm.create(any(), any(), any(), any())).thenReturn(first);
    AeonIntegration integration = service.create(customer.getUuid(), spec("aeon-prod"));
    reset(ybm);
    return reload(integration);
  }

  private AeonIntegration reload(AeonIntegration integration) {
    return AeonIntegration.get(customer.getUuid(), integration.getUuid()).orElse(null);
  }

  /** Create mints the first key, so a service key YBM does not take fails here. */
  @Test
  public void testCreateMintsTheFirstKey() {
    AeonIngestKey first = key("key-1");
    when(ybm.create(any(), any(), any(), any())).thenReturn(first);

    AeonIntegration integration = service.create(customer.getUuid(), spec("aeon-prod"));

    AeonIntegration stored = reload(integration);
    assertThat(stored.getYbmAccountId(), equalTo(account));
    assertThat(stored.getYbmProjectId(), equalTo(project));
    assertThat(stored.getYbmIntegrationId(), equalTo(ybmIntegration));
    assertThat(stored.getYbmUrl(), equalTo("https://cloud.example.com"));
    // Left out, so YBM's own ingest endpoint.
    assertThat(stored.getIngestUrl(), equalTo("https://ingest.cloud.example.com"));
    assertThat(stored.currentKey().get().getId(), equalTo(first.getId()));
    assertThat(stored.getState(), equalTo(AeonIntegration.State.ACTIVE));
    verify(ybm)
        .create(
            eq("https://cloud.example.com"),
            any(),
            eq(new AeonServiceKey(account, project, ybmIntegration)),
            eq(LIFETIME));
    // Collectors only hear about it from the sync loop.
    verifyNoInteractions(paClient);
  }

  @Test
  public void testAServiceKeyYbmRefusesStoresNothing() {
    when(ybm.create(any(), any(), any(), any())).thenThrow(new YbmException(401, "unauthorized"));

    PlatformServiceException e =
        assertThrows(
            PlatformServiceException.class,
            () -> service.create(customer.getUuid(), spec("aeon-prod")));

    assertThat(e.getHttpStatus(), equalTo(BAD_REQUEST));
    assertThat(e.getUserVisibleMessage(), containsString("serviceKey"));
    assertThat(AeonIntegration.list(customer.getUuid()), hasSize(0));
  }

  /** BYOC reaches YBM through its own ingest endpoint, set through the API. */
  @Test
  public void testAnIngestUrlSetIsKept() {
    when(ybm.create(any(), any(), any(), any())).thenReturn(key("key-1"));

    AeonIntegration integration =
        service.create(
            customer.getUuid(),
            new AeonIntegrationService.Spec(
                "aeon-byoc",
                "https://cloud.example.com",
                "https://ingest.byoc.example.com/",
                AeonTestTokens.serviceKey(account, project, ybmIntegration),
                null));

    assertThat(reload(integration).getIngestUrl(), equalTo("https://ingest.byoc.example.com"));
  }

  @Test
  public void testCreateRefusesATakenName() {
    create(key("key-1"));

    PlatformServiceException e =
        assertThrows(
            PlatformServiceException.class,
            () -> service.create(customer.getUuid(), spec("aeon-prod")));

    assertThat(e.getHttpStatus(), equalTo(BAD_REQUEST));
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

    PlatformServiceException e =
        assertThrows(
            PlatformServiceException.class,
            () -> service.create(customer.getUuid(), spec("aeon-prod")));

    assertThat(e.getHttpStatus(), equalTo(BAD_REQUEST));
    assertThat(e.getUserVisibleMessage(), containsString("Perf Advisor Endpoint"));
    verifyNoInteractions(ybm);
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

  /** "Rotate now" mints the replacement; the sync loop gives it out and revokes the old key. */
  @Test
  public void testRotateNowMintsAReplacement() {
    AeonIntegration integration = create(key("key-1"));
    AeonIngestKey second = key("key-2");
    when(ybm.create(any(), any(), any(), any())).thenReturn(second);

    AeonIntegration rotated = service.rotateNow(customer.getUuid(), integration.getUuid());

    assertThat(rotated.getIngestKeys(), hasSize(2));
    assertThat(rotated.currentKey().get().getId(), equalTo(second.getId()));
    verify(ybm, never()).revoke(any(), any(), any(), any());
    verifyNoInteractions(paClient);
  }

  /**
   * YBM refuses a third active key. For a stored integration, one it does not hold can only be left
   * from a mint whose result was lost - no other row connects the same YBM integration - so it is
   * revoked to make room; the keys the integration holds are not touched.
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

    AeonIntegration rotated = service.rotateNow(customer.getUuid(), integration.getUuid());

    verify(ybm).revoke(any(), any(), any(), eq(orphan));
    verify(ybm, never()).revoke(any(), any(), any(), eq(revoked));
    verify(ybm, never()).revoke(any(), any(), any(), eq(first.getId()));
    assertThat(rotated.currentKey().get().getId(), equalTo(second.getId()));
  }

  /** One YBM integration is connected once, so no row revokes another's keys as orphans. */
  @Test
  public void testASecondIntegrationForTheSameYbmIntegrationIsRefused() {
    create(key("key-1"));

    PlatformServiceException e =
        assertThrows(
            PlatformServiceException.class,
            () -> service.create(customer.getUuid(), spec("aeon-prod-2")));

    assertThat(e.getHttpStatus(), equalTo(BAD_REQUEST));
    assertThat(e.getUserVisibleMessage(), containsString("serviceKey"));
    assertThat(e.getUserVisibleMessage(), containsString("already connected"));
    verifyNoInteractions(ybm);
    assertThat(AeonIntegration.list(customer.getUuid()), hasSize(1));
  }

  /**
   * A new integration holds no keys, so when YBM refuses a third it cannot tell a key left by an
   * earlier attempt from one in use: it revokes nothing and says so.
   */
  @Test
  public void testACreateYbmRefusesForTwoActiveKeysRevokesNothing() {
    when(ybm.create(any(), any(), any(), any()))
        .thenThrow(new YbmException(CONFLICT, "two active keys"));

    PlatformServiceException e =
        assertThrows(
            PlatformServiceException.class,
            () -> service.create(customer.getUuid(), spec("aeon-prod")));

    assertThat(e.getHttpStatus(), equalTo(CONFLICT));
    assertThat(e.getUserVisibleMessage(), containsString("Revoke them in YugabyteDB Aeon"));
    verify(ybm, never()).list(any(), any(), any());
    verify(ybm, never()).revoke(any(), any(), any(), any());
    assertThat(AeonIntegration.list(customer.getUuid()), hasSize(0));
  }

  /**
   * Two creates with one name at once: the one that stores second revokes the key it minted and
   * gets the name error, not a 500.
   */
  @Test
  public void testACreateThatLosesTheRaceForItsNameRevokesItsKey() {
    AeonIngestKey minted = key("key-1");
    when(ybm.create(any(), any(), any(), any()))
        .thenAnswer(
            invocation -> {
              // The other create stores its row while this one is minting.
              AeonIntegration other = new AeonIntegration();
              other.setUuid(UUID.randomUUID());
              other.setCustomerUUID(customer.getUuid());
              other.setName("aeon-prod");
              other.setYbmUrl("https://cloud.example.com");
              other.setIngestUrl("https://ingest.cloud.example.com");
              other.setServiceKey(AeonTestTokens.serviceKey(account, project, UUID.randomUUID()));
              other.setYbmAccountId(account);
              other.setYbmProjectId(project);
              other.setYbmIntegrationId(UUID.randomUUID());
              other.setCreateTime(new Date());
              other.setUpdateTime(new Date());
              other.save();
              return minted;
            });

    PlatformServiceException e =
        assertThrows(
            PlatformServiceException.class,
            () -> service.create(customer.getUuid(), spec("aeon-prod")));

    assertThat(e.getHttpStatus(), equalTo(BAD_REQUEST));
    assertThat(e.getUserVisibleMessage(), containsString("name"));
    verify(ybm).revoke(any(), any(), any(), eq(minted.getId()));
  }

  /** The revoke uses the service key as stored, not the one in the tick's copy. */
  @Test
  public void testRetiredKeysAreRevokedWithTheStoredServiceKey() {
    AeonIngestKey first = key("key-1");
    AeonIntegration integration = create(first);
    when(ybm.create(any(), any(), any(), any())).thenReturn(key("key-2"));
    AeonIntegration stale = service.rotateNow(customer.getUuid(), integration.getUuid());
    String newServiceKey = AeonTestTokens.serviceKey(account, project, ybmIntegration);
    service.update(
        customer.getUuid(),
        integration.getUuid(),
        new AeonIntegrationService.Spec(
            "aeon-prod", "https://cloud.example.com", null, newServiceKey, null));

    service.revokeRetiredKeys(stale);

    verify(ybm).revoke(any(), eq(newServiceKey), any(), eq(first.getId()));
    assertThat(reload(integration).getIngestKeys(), hasSize(1));
  }

  /**
   * "Rotate now" between the tick's push and its revoke: the key the collectors hold is no longer
   * current, so nothing is revoked until the next tick has pushed the newest one.
   */
  @Test
  public void testNothingIsRevokedWhenAKeyWasMintedSinceThePush() {
    AeonIntegration integration = create(key("key-1"));
    when(ybm.create(any(), any(), any(), any())).thenReturn(key("key-2"));
    AeonIntegration pushed = service.rotateNow(customer.getUuid(), integration.getUuid());
    when(ybm.create(any(), any(), any(), any())).thenReturn(key("key-3"));
    service.rotateNow(customer.getUuid(), integration.getUuid());

    service.revokeRetiredKeys(pushed);

    verify(ybm, never()).revoke(any(), any(), any(), any());
    assertThat(reload(integration).getIngestKeys(), hasSize(3));
  }

  /** A tick that listed the integration before it was deleted gets the deleting row back. */
  @Test
  public void testRotateIfDueReturnsAnIntegrationDeletedSinceTheTickReadIt() {
    AeonIntegration integration = create(key("key-1"));
    service.delete(customer.getUuid(), integration.getUuid(), false);

    AeonIntegration returned = service.rotateIfDue(integration);

    assertThat(returned.getState(), equalTo(AeonIntegration.State.DELETING));
  }

  @Test
  public void testAFailedMintChangesNothing() {
    AeonIntegration integration = create(key("key-1"));
    clock.advance(LIFETIME.dividedBy(2));
    when(ybm.create(any(), any(), any(), any()))
        .thenThrow(new YbmException(503, "YugabyteDB Aeon is down"));

    assertThat(
        assertThrows(YbmException.class, () -> service.rotateIfDue(integration)).getStatus(),
        equalTo(503));

    assertThat(reload(integration).getIngestKeys(), hasSize(1));
  }

  @Test
  public void testTheTicksOutcomeIsRecordedAsLastError() {
    AeonIntegration integration = create(key("key-1"));

    service.reportStatus(integration, "collector down");

    AeonIntegration stored = reload(integration);
    assertThat(stored.getLastError(), equalTo("collector down"));
    assertThat(stored.getLastErrorTime().toInstant(), equalTo(clock.instant()));
    // What AEON_INTEGRATION_ERROR fires on.
    assertStatusMetric(integration, 0.0);

    service.reportStatus(stored, null);

    stored = reload(integration);
    assertThat(stored.getLastError(), nullValue());
    assertThat(stored.getLastErrorTime(), nullValue());
    assertStatusMetric(integration, 1.0);
  }

  private void assertStatusMetric(AeonIntegration integration, double value) {
    AssertHelper.assertMetricValue(
        app.injector().instanceOf(MetricService.class),
        MetricKey.builder()
            .customerUuid(customer.getUuid())
            .name(PlatformMetrics.AEON_INTEGRATION_STATUS.getMetricName())
            .sourceUuid(integration.getUuid())
            .build(),
        value);
  }

  @Test
  public void testAServiceKeyOfAnotherIntegrationIsRefused() {
    AeonIntegration integration = create(key("key-1"));
    AeonIntegrationService.Spec other =
        new AeonIntegrationService.Spec(
            "aeon-prod",
            "https://cloud.example.com",
            null,
            AeonTestTokens.serviceKey(account, project, UUID.randomUUID()),
            null);

    PlatformServiceException e =
        assertThrows(
            PlatformServiceException.class,
            () -> service.update(customer.getUuid(), integration.getUuid(), other));

    assertThat(e.getHttpStatus(), equalTo(BAD_REQUEST));
    assertThat(e.getUserVisibleMessage(), containsString("serviceKey"));
  }

  @Test
  public void testANewYbmUrlIsCheckedWithYbm() {
    AeonIntegration integration = create(key("key-1"));
    when(ybm.list(any(), any(), any())).thenThrow(new YbmException(404, "not found"));
    AeonIntegrationService.Spec moved =
        new AeonIntegrationService.Spec(
            "aeon-prod", "https://cloud.other.example.com", null, null, null);

    assertThat(
        assertThrows(
                PlatformServiceException.class,
                () -> service.update(customer.getUuid(), integration.getUuid(), moved))
            .getHttpStatus(),
        equalTo(BAD_REQUEST));

    assertThat(reload(integration).getYbmUrl(), equalTo("https://cloud.example.com"));
  }

  @Test
  public void testTheScrapeIntervalDefaultsTo30Seconds() {
    AeonIntegration integration = create(key("key-1"));

    assertThat(reload(integration).getMetricsScrapeIntervalSec(), equalTo(30));
  }

  /** An edit that leaves the interval out keeps it; one that sets it stores it. */
  @Test
  public void testAnEditSetsTheScrapeIntervalOnlyWhenGiven() {
    AeonIntegration integration = create(key("key-1"));
    AeonIntegrationService.Spec faster =
        new AeonIntegrationService.Spec("aeon-prod", "https://cloud.example.com", null, null, 15);
    service.update(customer.getUuid(), integration.getUuid(), faster);
    assertThat(reload(integration).getMetricsScrapeIntervalSec(), equalTo(15));

    AeonIntegrationService.Spec renamed =
        new AeonIntegrationService.Spec("aeon-main", "https://cloud.example.com", null, null, null);
    service.update(customer.getUuid(), integration.getUuid(), renamed);

    AeonIntegration stored = reload(integration);
    assertThat(stored.getName(), equalTo("aeon-main"));
    assertThat(stored.getMetricsScrapeIntervalSec(), equalTo(15));
  }

  @Test
  public void testAScrapeIntervalOutOfRangeIsRefused() {
    AeonIntegration integration = create(key("key-1"));
    for (int interval : new int[] {9, 301}) {
      AeonIntegrationService.Spec spec =
          new AeonIntegrationService.Spec(
              "aeon-prod", "https://cloud.example.com", null, null, interval);

      Result result =
          assertPlatformException(
              () -> service.update(customer.getUuid(), integration.getUuid(), spec));

      assertThat(result.status(), equalTo(BAD_REQUEST));
      assertThat(
          play.test.Helpers.contentAsString(result), containsString("metricsScrapeIntervalSec"));
    }
    assertThat(reload(integration).getMetricsScrapeIntervalSec(), equalTo(30));
  }

  /** An edit is stored with a new update time, which is what makes the sync loop push it. */
  @Test
  public void testAnEditIsStoredForTheSyncLoopToPush() {
    AeonIntegration integration = create(key("key-1"));
    clock.advance(Duration.ofMinutes(5));
    AeonIntegrationService.Spec moved =
        new AeonIntegrationService.Spec(
            "aeon-prod",
            "https://cloud.example.com",
            "https://ingest.private.example.com",
            null,
            null);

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

    assertThat(
        assertThrows(
                PlatformServiceException.class,
                () -> service.delete(customer.getUuid(), integration.getUuid(), false))
            .getHttpStatus(),
        equalTo(CONFLICT));

    assertThat(reload(integration).getState(), equalTo(AeonIntegration.State.ACTIVE));
    verifyNoInteractions(ybm);
  }

  /**
   * Delete revokes the keys and marks the integration; the sync loop takes it off the collectors.
   * Rotations and registrations are refused from then.
   */
  @Test
  public void testDeleteRevokesTheKeysAndMarksTheIntegration() {
    AeonIngestKey first = key("key-1");
    AeonIntegration integration = create(first);

    service.delete(customer.getUuid(), integration.getUuid(), false);

    AeonIntegration stored = reload(integration);
    assertThat(stored.getState(), equalTo(AeonIntegration.State.DELETING));
    assertThat(stored.getIngestKeys(), hasSize(0));
    verify(ybm).revoke(any(), any(), any(), eq(first.getId()));
    verifyNoInteractions(paClient);
    assertThat(
        assertThrows(
                PlatformServiceException.class,
                () -> service.rotateNow(customer.getUuid(), integration.getUuid()))
            .getHttpStatus(),
        equalTo(CONFLICT));
    assertThat(
        assertThrows(
                PlatformServiceException.class,
                () -> service.getForRegistration(customer.getUuid(), integration.getUuid()))
            .getHttpStatus(),
        equalTo(BAD_REQUEST));
  }

  /** A service key YBM no longer takes cannot revoke anything: only a forced delete goes ahead. */
  @Test
  public void testADeleteYbmRefusesNeedsForce() {
    AeonIntegration integration = create(key("key-1"));
    doThrow(new YbmException(401, "unauthorized")).when(ybm).revoke(any(), any(), any(), any());

    PlatformServiceException e =
        assertThrows(
            PlatformServiceException.class,
            () -> service.delete(customer.getUuid(), integration.getUuid(), false));

    assertThat(e.getHttpStatus(), equalTo(BAD_REQUEST));
    assertThat(e.getUserVisibleMessage(), containsString("force"));
    assertThat(reload(integration).getState(), equalTo(AeonIntegration.State.ACTIVE));

    service.delete(customer.getUuid(), integration.getUuid(), true);

    assertThat(reload(integration).getState(), equalTo(AeonIntegration.State.DELETING));
  }

  @Test
  public void testFinishingADeleteRemovesTheExportConfigAndTheIntegration() {
    AeonIntegration integration = create(key("key-1"));
    service.delete(customer.getUuid(), integration.getUuid(), false);
    reset(ybm);
    // A collector that never had it.
    doThrow(new PlatformServiceException(NOT_FOUND, "not found"))
        .when(paClient)
        .deleteExportConfig(any(), any());

    service.finishDelete(reload(integration), List.of(collector));

    assertThat(reload(integration), nullValue());
    verify(paClient).deleteExportConfig(collector, integration.getUuid());
    verifyNoInteractions(ybm);
  }

  private PACollector newCollector(String url) {
    PACollector result = new PACollector();
    result.setUuid(UUID.randomUUID());
    result.setCustomerUUID(customer.getUuid());
    result.setPaUrl(url);
    return result;
  }

  private PACollector otherCollector() {
    return newCollector("http://collector-2:8080");
  }

  /**
   * A collector that can't be reached keeps the integration until it is back: nothing would remove
   * the export config it holds once the row is gone. The other collectors are still tried.
   */
  @Test
  public void testADeleteWaitsForACollectorItCannotReach() {
    AeonIntegration integration = create(key("key-1"));
    service.delete(customer.getUuid(), integration.getUuid(), false);
    PACollector other = otherCollector();
    doThrow(new PlatformServiceException(BAD_GATEWAY, "collector down"))
        .when(paClient)
        .deleteExportConfig(eq(collector), any());

    PlatformServiceException e =
        assertThrows(
            PlatformServiceException.class,
            () -> service.finishDelete(reload(integration), List.of(collector, other)));

    assertThat(e.getMessage(), containsString(collector.getPaUrl() + ": collector down"));
    assertThat(reload(integration).getState(), equalTo(AeonIntegration.State.DELETING));
    verify(paClient).deleteExportConfig(other, integration.getUuid());

    // Back: the next tick finishes the delete.
    reset(paClient);
    service.finishDelete(reload(integration), List.of(collector, other));
    assertThat(reload(integration), nullValue());
  }

  /** A collector that answers and refuses keeps the integration until it takes the delete. */
  @Test
  public void testADeleteWaitsForACollectorThatRefusesIt() {
    AeonIntegration integration = create(key("key-1"));
    service.delete(customer.getUuid(), integration.getUuid(), false);
    doThrow(new PlatformServiceException(CONFLICT, "still in use"))
        .when(paClient)
        .deleteExportConfig(any(), any());

    PlatformServiceException e =
        assertThrows(
            PlatformServiceException.class,
            () -> service.finishDelete(reload(integration), List.of(collector)));

    assertThat(e.getMessage(), containsString("still in use"));
    assertThat(reload(integration), notNullValue());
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
    assertThat(config.isVerifyTls(), equalTo(true));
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
}
