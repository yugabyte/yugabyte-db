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
import static org.mockito.Mockito.atLeast;
import static org.mockito.Mockito.doThrow;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.never;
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
import com.yugabyte.yw.common.pa.PerfAdvisorClient;
import com.yugabyte.yw.common.pa.PerfAdvisorClient.ExportAuthType;
import com.yugabyte.yw.common.pa.PerfAdvisorClient.ExportConfig;
import com.yugabyte.yw.common.pa.PerfAdvisorClient.ExportConfigValidationCheck;
import com.yugabyte.yw.common.pa.PerfAdvisorClient.ExportConfigValidationReport;
import com.yugabyte.yw.common.pa.PerfAdvisorService;
import com.yugabyte.yw.models.AeonIntegration;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.PACollector;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.aeon.AeonIngestKey;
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
import org.mockito.ArgumentCaptor;
import play.mvc.Result;

public class AeonIntegrationServiceTest extends FakeDBApplication {

  private static final Duration LIFETIME = Duration.ofDays(30);

  private final UUID account = UUID.randomUUID();
  private final UUID project = UUID.randomUUID();
  private final UUID ybmIntegration = UUID.randomUUID();

  private Customer customer;
  private YbmIntegrationKeyClient ybm;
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
    ybm = mock(YbmIntegrationKeyClient.class);
    paClient = mock(PerfAdvisorClient.class);
    collector = new PACollector();
    collector.setUuid(UUID.randomUUID());
    collector.setCustomerUUID(customer.getUuid());
    PerfAdvisorService perfAdvisorService = mock(PerfAdvisorService.class);
    when(perfAdvisorService.list(any())).thenReturn(List.of(collector));
    clock = new MutableClock();
    service =
        new AeonIntegrationService(
            ybm,
            paClient,
            perfAdvisorService,
            app.injector().instanceOf(RuntimeConfGetter.class),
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

  private static ExportConfigValidationReport refused(String field, String message) {
    return new ExportConfigValidationReport()
        .setChecks(
            List.of(
                new ExportConfigValidationCheck()
                    .setField(field)
                    .setOk(false)
                    .setMessage(message)));
  }

  /** The export configs pushed to the collector, in order. */
  private List<ExportConfig> pushed() {
    ArgumentCaptor<ExportConfig> captor = ArgumentCaptor.forClass(ExportConfig.class);
    verify(paClient, atLeast(0)).updateExportConfig(eq(collector), captor.capture());
    return captor.getAllValues();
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
  public void testCreateMintsAKeyAndProbesTheIngestEndpointWithIt() {
    AeonIngestKey first = key("key-1");

    AeonIntegration integration = create(first);

    AeonIntegration stored = reload(integration);
    assertThat(stored.getYbmAccountId(), equalTo(account));
    assertThat(stored.getYbmProjectId(), equalTo(project));
    assertThat(stored.getYbmIntegrationId(), equalTo(ybmIntegration));
    assertThat(stored.getYbmUrl(), equalTo("https://cloud.example.com"));
    // Left out, so YBM's own ingest endpoint.
    assertThat(stored.getIngestUrl(), equalTo("https://ingest.cloud.example.com"));
    assertThat(stored.getIngestKeys(), hasSize(1));
    verify(ybm)
        .create(
            eq("https://cloud.example.com"),
            any(),
            eq(new AeonServiceKey(account, project, ybmIntegration)),
            eq(LIFETIME));

    ArgumentCaptor<ExportConfig> probed = ArgumentCaptor.forClass(ExportConfig.class);
    verify(paClient).validateExportConfig(eq(collector), probed.capture());
    ExportConfig config = probed.getValue();
    assertThat(config.getId(), equalTo(stored.getUuid()));
    assertThat(config.getName(), equalTo("aeon:aeon-prod"));
    assertThat(config.getCollectionEndpoint(), equalTo("https://ingest.cloud.example.com"));
    assertThat(
        config.getMetricsEndpoint(),
        equalTo("https://ingest.cloud.example.com/api/v1/otlp/metrics"));
    assertThat(config.getCollectionAuth().getType(), equalTo(ExportAuthType.token));
    assertThat(config.getCollectionAuth().getPassword(), equalTo("key-1"));
    assertThat(config.getMetricsAuth().getPassword(), equalTo("key-1"));
    assertThat(config.getYbmAccountId(), equalTo(account.toString()));
    assertThat(config.getYbmProjectId(), equalTo(project.toString()));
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
                AeonTestTokens.serviceKey(account, project, ybmIntegration)));

    assertThat(reload(integration).getIngestUrl(), equalTo("https://ingest.byoc.example.com"));
  }

  /** The key was minted before the probe failed, and nothing will ever use it. */
  @Test
  public void testAFailedProbeLeavesNothingBehind() {
    AeonIngestKey first = key("key-1");
    when(paClient.validateExportConfig(any(), any()))
        .thenReturn(refused("collectionEndpoint", "cannot reach the Collection API"));

    Result result = assertPlatformException(() -> create(first));

    assertThat(result.status(), equalTo(BAD_REQUEST));
    assertThat(play.test.Helpers.contentAsString(result), containsString("ingestUrl"));
    assertThat(AeonIntegration.list(customer.getUuid()), hasSize(0));
    verify(ybm).revoke(any(), any(), any(), eq(first.getId()));
  }

  @Test
  public void testCreateRefusesATakenName() {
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
    verify(ybm).revoke(any(), any(), any(), eq(first.getId()));
  }

  @Test
  public void testANewKeyIsPushedToTheCollectorsUsingTheIntegration() {
    AeonIngestKey first = key("key-1");
    AeonIntegration integration = create(first);
    sendingThrough(integration);
    AeonIngestKey second = key("key-2");
    when(ybm.create(any(), any(), any(), any())).thenReturn(second);

    service.maintain(integration, true);

    List<ExportConfig> pushed = pushed();
    assertThat(pushed, hasSize(1));
    assertThat(pushed.get(0).getId(), equalTo(integration.getUuid()));
    assertThat(pushed.get(0).getCollectionAuth().getPassword(), equalTo("key-2"));
    verify(ybm).revoke(any(), any(), any(), eq(first.getId()));
  }

  @Test
  public void testTheOldKeyIsKeptUntilEveryCollectorHasTheNewOne() {
    AeonIngestKey first = key("key-1");
    AeonIntegration integration = create(first);
    sendingThrough(integration);
    AeonIngestKey second = key("key-2");
    when(ybm.create(any(), any(), any(), any())).thenReturn(second);
    when(paClient.updateExportConfig(any(), any()))
        .thenThrow(new RuntimeException("collector down"))
        .thenReturn(new ExportConfig());

    service.maintain(integration, true);

    AeonIntegration stored = reload(integration);
    assertThat(stored.getIngestKeys(), hasSize(2));
    assertThat(stored.getLastError(), containsString("Not every Perf Advisor Collector"));
    verify(ybm, never()).revoke(any(), any(), any(), any());

    // The collector is back: the next tick pushes again and finishes the rotation, without
    // minting another key.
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
  public void testAnEditTheCollectorCannotSendWithChangesNothing() {
    AeonIntegration integration = create(key("key-1"));
    when(paClient.validateExportConfig(any(), any()))
        .thenReturn(refused("collectionEndpoint", "cannot reach the Collection API"));
    AeonIntegrationService.Spec moved =
        new AeonIntegrationService.Spec(
            "aeon-prod", "https://cloud.example.com", "https://ingest.private.example.com", null);

    assertThrowsStatus(
        BAD_REQUEST, () -> service.update(customer.getUuid(), integration.getUuid(), moved));

    assertThat(reload(integration).getIngestUrl(), equalTo("https://ingest.cloud.example.com"));
  }

  @Test
  public void testAnEditIsPushedToTheCollectorsUsingTheIntegration() {
    AeonIntegration integration = create(key("key-1"));
    sendingThrough(integration);
    AeonIntegrationService.Spec moved =
        new AeonIntegrationService.Spec(
            "aeon-prod", "https://cloud.example.com", "https://ingest.private.example.com", null);

    service.update(customer.getUuid(), integration.getUuid(), moved);

    assertThat(reload(integration).getIngestUrl(), equalTo("https://ingest.private.example.com"));
    List<ExportConfig> pushed = pushed();
    assertThat(pushed, hasSize(1));
    assertThat(
        pushed.get(0).getCollectionEndpoint(), equalTo("https://ingest.private.example.com"));
  }

  @Test
  public void testDeleteIsRefusedWhileAUniverseSendsThroughIt() {
    AeonIntegration integration = create(key("key-1"));
    sendingThrough(integration);

    assertThrowsStatus(CONFLICT, () -> service.delete(customer.getUuid(), integration.getUuid()));

    assertThat(reload(integration), notNullValue());
    verify(ybm, never()).revoke(any(), any(), any(), any());
  }

  @Test
  public void testDeleteRemovesTheExportConfigAndRevokesTheKeys() {
    AeonIngestKey first = key("key-1");
    AeonIntegration integration = create(first);
    doThrow(new RuntimeException("collector down")).when(paClient).deleteExportConfig(any(), any());

    service.delete(customer.getUuid(), integration.getUuid());

    assertThat(reload(integration), nullValue());
    verify(paClient).deleteExportConfig(collector, integration.getUuid());
    verify(ybm).revoke(any(), any(), any(), eq(first.getId()));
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
}
