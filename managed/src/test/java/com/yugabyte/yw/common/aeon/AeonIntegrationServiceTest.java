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
import static org.mockito.Mockito.doReturn;
import static org.mockito.Mockito.doThrow;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.spy;
import static org.mockito.Mockito.times;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;
import static play.mvc.Http.Status.BAD_REQUEST;
import static play.mvc.Http.Status.CONFLICT;

import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.aeon.YbmIntegrationKeyClient.ListedKey;
import com.yugabyte.yw.common.aeon.YbmIntegrationKeyClient.YbmException;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.pa.PerfAdvisorEndpointService;
import com.yugabyte.yw.models.AeonIntegration;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.PerfAdvisorEndpoint;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.aeon.AeonIngestKey;
import com.yugabyte.yw.models.helpers.paendpoint.PaEndpointAuthType;
import com.yugabyte.yw.models.helpers.paendpoint.PerfAdvisorEndpointType;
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
  private YbmIntegrationKeyClient ybm;
  private PerfAdvisorEndpointService endpoints;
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
    ybm = mock(YbmIntegrationKeyClient.class);
    endpoints = spy(app.injector().instanceOf(PerfAdvisorEndpointService.class));
    clock = new MutableClock();
    service =
        new AeonIntegrationService(
            ybm, endpoints, app.injector().instanceOf(RuntimeConfGetter.class), clock);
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

  private AeonIntegration create(AeonIngestKey first) {
    when(ybm.create(any(), any(), any(), any())).thenReturn(first);
    return service.create(customer.getUuid(), spec("aeon-prod"));
  }

  private AeonIntegration reload(AeonIntegration integration) {
    return AeonIntegration.get(customer.getUuid(), integration.getUuid()).orElse(null);
  }

  @Test
  public void testCreateMintsAKeyAndMaintainsAnEndpointCarryingIt() {
    AeonIngestKey first = key("key-1");

    AeonIntegration integration = create(first);

    AeonIntegration stored = reload(integration);
    assertThat(stored.getYbmAccountId(), equalTo(account));
    assertThat(stored.getYbmProjectId(), equalTo(project));
    assertThat(stored.getYbmIntegrationId(), equalTo(ybmIntegration));
    assertThat(stored.getYbmUrl(), equalTo("https://cloud.example.com"));
    assertThat(stored.getIngestKeys(), hasSize(1));
    verify(ybm)
        .create(
            eq("https://cloud.example.com"),
            any(),
            eq(new AeonServiceKey(account, project, ybmIntegration)),
            eq(LIFETIME));

    PerfAdvisorEndpoint endpoint = service.endpointOf(stored);
    assertThat(endpoint.getType(), equalTo(PerfAdvisorEndpointType.PA_ONLINE));
    assertThat(endpoint.getName(), equalTo("aeon-prod"));
    assertThat(endpoint.getCollectionEndpoint(), equalTo("https://ingest.cloud.example.com"));
    assertThat(
        endpoint.getMetricsEndpoint(),
        equalTo("https://ingest.cloud.example.com/api/v1/otlp/metrics"));
    assertThat(endpoint.getCollectionAuth().getType(), equalTo(PaEndpointAuthType.TOKEN));
    assertThat(endpoint.getCollectionAuth().getPassword(), equalTo("key-1"));
    assertThat(endpoint.getMetricsAuth().getPassword(), equalTo("key-1"));
    assertThat(endpoint.getYbmAccountId(), equalTo(account.toString()));
  }

  /** The key was minted before the endpoint failed, and nothing will ever use it. */
  @Test
  public void testAFailedCreateLeavesNothingBehind() {
    AeonIngestKey first = key("key-1");
    doThrow(new PlatformServiceException(BAD_REQUEST, "probe failed"))
        .when(endpoints)
        .createManaged(any());

    assertThrowsStatus(BAD_REQUEST, () -> create(first));

    assertThat(AeonIntegration.list(customer.getUuid()), hasSize(0));
    verify(ybm).revoke(any(), any(), any(), eq(first.getId()));
  }

  @Test
  public void testCreateRefusesANameAnEndpointHas() {
    create(key("key-1"));

    Result result =
        assertPlatformException(() -> service.create(customer.getUuid(), spec("aeon-prod")));

    assertThat(result.status(), equalTo(BAD_REQUEST));
  }

  @Test
  public void testAKeyIsKeptUntilHalfItsLifetimeHasPassed() {
    AeonIntegration integration = create(key("key-1"));
    clock.advance(LIFETIME.dividedBy(2).minusMinutes(1));

    service.maintain(integration, false);

    verify(ybm, times(1)).create(any(), any(), any(), any());
    assertThat(reload(integration).getIngestKeys(), hasSize(1));
  }

  @Test
  public void testADueKeyIsReplacedAndRevokedOnceEveryCollectorHasTheNewOne() {
    AeonIngestKey first = key("key-1");
    AeonIntegration integration = create(first);
    clock.advance(LIFETIME.dividedBy(2));
    AeonIngestKey second = key("key-2");
    when(ybm.create(any(), any(), any(), any())).thenReturn(second);

    service.maintain(integration, false);

    AeonIntegration stored = reload(integration);
    assertThat(stored.getIngestKeys(), hasSize(1));
    assertThat(stored.getIngestKeys().get(0).getId(), equalTo(second.getId()));
    assertThat(stored.getLastError(), nullValue());
    assertThat(service.endpointOf(stored).getCollectionAuth().getPassword(), equalTo("key-2"));
    verify(ybm).revoke(any(), any(), any(), eq(first.getId()));
  }

  @Test
  public void testTheOldKeyIsKeptUntilEveryCollectorHasTheNewOne() {
    AeonIngestKey first = key("key-1");
    AeonIntegration integration = create(first);
    AeonIngestKey second = key("key-2");
    when(ybm.create(any(), any(), any(), any())).thenReturn(second);
    doReturn(false).when(endpoints).pushToAllCollectorsUsing(any());

    service.maintain(integration, true);

    AeonIntegration stored = reload(integration);
    assertThat(stored.getIngestKeys(), hasSize(2));
    assertThat(stored.getLastError(), containsString("Not every Perf Advisor Collector"));
    verify(ybm, never()).revoke(any(), any(), any(), any());

    // The collector is back: the next tick pushes again and finishes the rotation, without
    // minting another key.
    doReturn(true).when(endpoints).pushToAllCollectorsUsing(any());
    service.maintain(stored, false);

    stored = reload(integration);
    assertThat(stored.getIngestKeys(), hasSize(1));
    assertThat(stored.currentKey().get().getId(), equalTo(second.getId()));
    assertThat(stored.getLastError(), nullValue());
    verify(ybm, times(2)).create(any(), any(), any(), any());
    verify(ybm).revoke(any(), any(), any(), eq(first.getId()));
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

    service.maintain(integration, true);

    verify(ybm).revoke(any(), any(), any(), eq(orphan));
    verify(ybm, never()).revoke(any(), any(), any(), eq(revoked));
    // first is revoked as the retiring key, once the new one is out.
    verify(ybm).revoke(any(), any(), any(), eq(first.getId()));
    assertThat(reload(integration).currentKey().get().getId(), equalTo(second.getId()));
  }

  @Test
  public void testAFailedMintIsRecordedAndTheKeyKept() {
    AeonIngestKey first = key("key-1");
    AeonIntegration integration = create(first);
    when(ybm.create(any(), any(), any(), any()))
        .thenThrow(new YbmException(503, "YugabyteDB Aeon is down"));

    service.maintainAll();

    AeonIntegration stored = reload(integration);
    assertThat(stored.getIngestKeys(), hasSize(1));
    assertThat(stored.getLastError(), nullValue());

    clock.advance(LIFETIME.dividedBy(2));
    service.maintainAll();

    stored = reload(integration);
    assertThat(stored.getIngestKeys(), hasSize(1));
    assertThat(stored.getLastError(), containsString("YugabyteDB Aeon is down"));
    assertThat(stored.getLastErrorTime(), notNullValue());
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

  @Test
  public void testAnEditTheEndpointRefusesChangesNothing() {
    AeonIntegration integration = create(key("key-1"));
    doThrow(new PlatformServiceException(BAD_REQUEST, "cannot reach the Collection API"))
        .when(endpoints)
        .updateManaged(any());
    AeonIntegrationService.Spec moved =
        new AeonIntegrationService.Spec(
            "aeon-prod", "https://cloud.example.com", "https://ingest.private.example.com", null);

    assertThrowsStatus(
        BAD_REQUEST, () -> service.update(customer.getUuid(), integration.getUuid(), moved));

    assertThat(reload(integration).getIngestUrl(), nullValue());
    assertThat(
        service.endpointOf(integration).getCollectionEndpoint(),
        equalTo("https://ingest.cloud.example.com"));
  }

  @Test
  public void testDeleteIsRefusedWhileAUniverseSendsThroughIt() {
    AeonIntegration integration = create(key("key-1"));
    PerfAdvisorEndpoint endpoint = service.endpointOf(integration);
    Universe universe = ModelFactory.createUniverse(customer.getId());
    Universe.saveDetails(
        universe.getUniverseUUID(),
        u -> u.getUniverseDetails().setPaEndpointUuid(endpoint.getUuid()));

    assertThrowsStatus(CONFLICT, () -> service.delete(customer.getUuid(), integration.getUuid()));

    assertThat(reload(integration), notNullValue());
    verify(ybm, never()).revoke(any(), any(), any(), any());
  }

  @Test
  public void testDeleteRemovesTheEndpointAndRevokesTheKeys() {
    AeonIngestKey first = key("key-1");
    AeonIntegration integration = create(first);
    UUID endpointUuid = service.endpointOf(integration).getUuid();

    service.delete(customer.getUuid(), integration.getUuid());

    assertThat(reload(integration), nullValue());
    assertThat(PerfAdvisorEndpoint.createQuery().idEq(endpointUuid).findOne(), nullValue());
    verify(ybm).revoke(any(), any(), any(), eq(first.getId()));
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
}
