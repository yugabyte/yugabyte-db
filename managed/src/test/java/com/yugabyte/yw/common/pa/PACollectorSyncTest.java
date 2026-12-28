// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.pa;

import static org.hamcrest.MatcherAssert.assertThat;
import static org.hamcrest.Matchers.containsString;
import static org.hamcrest.Matchers.equalTo;
import static org.hamcrest.Matchers.notNullValue;
import static org.hamcrest.Matchers.nullValue;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyMap;
import static org.mockito.ArgumentMatchers.contains;
import static org.mockito.ArgumentMatchers.endsWith;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.times;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;

import com.fasterxml.jackson.databind.JsonNode;
import com.yugabyte.yw.common.ApiHelper;
import com.yugabyte.yw.common.ApiUtils;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.config.CustomerConfKeys;
import com.yugabyte.yw.common.config.impl.SettableRuntimeConfigFactory;
import com.yugabyte.yw.common.pa.PerfAdvisorClient.ExportMetricsType;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.models.AeonIntegration;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.HighAvailabilityConfig;
import com.yugabyte.yw.models.PACollector;
import com.yugabyte.yw.models.PerfAdvisorEndpoint;
import com.yugabyte.yw.models.PlatformInstance;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.NodeDetails.NodeState;
import com.yugabyte.yw.models.helpers.aeon.AeonIngestKey;
import com.yugabyte.yw.models.helpers.paendpoint.PaEndpointAuth;
import com.yugabyte.yw.models.helpers.paendpoint.PaEndpointAuthType;
import com.yugabyte.yw.models.helpers.paendpoint.PerfAdvisorEndpointType;
import java.time.Duration;
import java.time.Instant;
import java.util.ArrayList;
import java.util.Date;
import java.util.List;
import java.util.UUID;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicInteger;
import okhttp3.HttpUrl;
import okhttp3.mockwebserver.Dispatcher;
import okhttp3.mockwebserver.MockResponse;
import okhttp3.mockwebserver.MockWebServer;
import okhttp3.mockwebserver.RecordedRequest;
import org.junit.Before;
import org.junit.Test;
import play.libs.Json;

/**
 * Covers what {@link PACollectorSync} does with export configs, which is the part that decides how
 * much traffic the loop makes: a full pass on the first tick and then nothing until something
 * changes.
 */
public class PACollectorSyncTest extends FakeDBApplication {

  private static final String EMPTY_LIST = "{\"entities\":[],\"has_next\":false}";

  private Customer customer;
  private PACollectorSync sync;
  private PerfAdvisorService perfAdvisorService;
  private Provider provider;
  private UserIntent userIntent;

  @Before
  public void setUp() {
    customer = ModelFactory.testCustomer();
    sync = app.injector().instanceOf(PACollectorSync.class);
    perfAdvisorService = app.injector().instanceOf(PerfAdvisorService.class);
    app.injector()
        .instanceOf(SettableRuntimeConfigFactory.class)
        .forCustomer(customer)
        .setValue(CustomerConfKeys.enablePaOnlineMode.getKey(), "true");
    // YBM takes every universe registration; tests that care stub it again.
    ApiHelper.HttpResponse registered = mock(ApiHelper.HttpResponse.class);
    when(registered.getStatus()).thenReturn(200);
    when(registered.getBody()).thenReturn(Json.newObject());
    when(mockApiHelper.putHttpRequest(contains("/external-clusters/"), any(), anyMap(), any()))
        .thenReturn(registered);
  }

  @Test
  public void testFirstTickPushesEveryEndpointInUseAndThenGoesQuiet() throws Exception {
    try (MockWebServer server = new MockWebServer()) {
      server.start();
      PACollector collector = registerCollector(server);
      int baseline = server.getRequestCount();
      PerfAdvisorEndpoint endpoint = createEndpoint("byoc-prod");
      registerUniverse(collector, endpoint);

      // The push, then the reconciliation listing.
      server.enqueue(new MockResponse().setBody("{}"));
      server.enqueue(new MockResponse().setBody(EMPTY_LIST));
      sync.initialize(customer);

      RecordedRequest push = server.takeRequest();
      assertThat(push.getMethod(), equalTo("PUT"));
      assertThat(push.getPath(), containsString("/api/v2/export-configs/" + endpoint.getUuid()));
      // The endpoint's own uuid is the collector's export config id, so the two sides never
      // need reconciling by name.

      RecordedRequest reconcile = server.takeRequest();
      assertThat(reconcile.getMethod(), equalTo("GET"));
      assertThat(reconcile.getPath(), containsString("/api/v2/export-configs"));

      // Second tick with nothing changed: no export config traffic at all. Every push makes the
      // collector dial the destination, so a quiet tick has to stay quiet.
      sync.initialize(customer);
      assertThat(server.getRequestCount() - baseline, equalTo(2));
    }
  }

  /**
   * A universe can send through an Aeon integration rather than an endpoint. The integration is
   * pushed under its own uuid, with its current ingest key as a bearer token, which Perf Advisor
   * knows as TOKEN.
   */
  @Test
  public void testAnIntegrationInUseIsPushedWithItsKeyAsTokenCredentials() throws Exception {
    try (MockWebServer server = new MockWebServer()) {
      server.start();
      PACollector collector = registerCollector(server);
      AeonIntegration integration = createIntegration("aeon-prod");
      Universe universe = registerUniverse(collector, integration);

      server.enqueue(new MockResponse().setBody("{}"));
      server.enqueue(new MockResponse().setBody(EMPTY_LIST));
      sync.initialize(customer);

      // The universe is registered with YBM too, with the integration's service key.
      verify(mockApiHelper)
          .putHttpRequest(
              endsWith("/external-clusters/" + universe.getUniverseUUID()),
              any(),
              anyMap(),
              eq(Duration.ofSeconds(30)));
      RecordedRequest push = server.takeRequest();
      assertThat(push.getMethod(), equalTo("PUT"));
      assertThat(push.getPath(), containsString("/api/v2/export-configs/" + integration.getUuid()));
      JsonNode spec = Json.parse(push.getBody().readUtf8());
      assertThat(spec.at("/name").asText(), equalTo("aeon-prod"));
      assertThat(spec.at("/collection/credentials/type").asText(), equalTo("TOKEN"));
      assertThat(spec.at("/collection/credentials/token").asText(), equalTo("integration-key"));
      assertThat(spec.at("/metrics/credentials/type").asText(), equalTo("TOKEN"));
      assertThat(spec.at("/metrics/credentials/token").asText(), equalTo("integration-key"));
    }
  }

  /** The boot pass removes an integration's export config once no universe sends through it. */
  @Test
  public void testAnIntegrationNoUniverseUsesIsRemovedFromTheCollector() throws Exception {
    try (MockWebServer server = new MockWebServer()) {
      server.start();
      PACollector collector = registerCollector(server);
      int baseline = server.getRequestCount();
      AeonIntegration integration = createIntegration("aeon-prod");

      server.enqueue(
          new MockResponse()
              .setBody(
                  "{\"entities\":[{\"info\":{\"export_config_uuid\":\""
                      + integration.getUuid()
                      + "\"},\"spec\":{\"name\":\"aeon-prod\"}}],\"has_next\":false}"));
      server.enqueue(new MockResponse().setResponseCode(204));
      sync.initialize(customer);

      assertThat(server.takeRequest().getMethod(), equalTo("GET"));
      RecordedRequest delete = server.takeRequest();
      assertThat(delete.getMethod(), equalTo("DELETE"));
      assertThat(
          delete.getPath(), containsString("/api/v2/export-configs/" + integration.getUuid()));
      assertThat(server.getRequestCount() - baseline, equalTo(2));
    }
  }

  /**
   * A rotation, start to end in one tick: the new key is minted, given to the collector using the
   * integration, and only then is the old key revoked.
   */
  @Test
  public void testARotationReachesTheCollectorBeforeTheOldKeyIsRevoked() throws Exception {
    try (MockWebServer server = new MockWebServer()) {
      server.start();
      PACollector collector = registerCollector(server);
      AeonIntegration integration = createIntegration("aeon-prod");
      UUID oldKey = integration.currentKey().get().getId();
      // Created 20 days ago with a 30-day lifetime: past half, so the tick replaces it.
      integration
          .getIngestKeys()
          .get(0)
          .setCreateTime(Date.from(Instant.now().minus(Duration.ofDays(20))))
          .setExpiryTime(Date.from(Instant.now().plus(Duration.ofDays(10))));
      integration.update();
      registerUniverse(collector, integration);
      UUID newKey = UUID.randomUUID();
      ybmMints(newKey, "integration-key-2");
      int baseline = server.getRequestCount();
      // What the collector had been sent when the revoke went out.
      AtomicInteger collectorRequestsAtRevoke = new AtomicInteger(-1);
      ApiHelper.HttpResponse revoked = mock(ApiHelper.HttpResponse.class);
      when(revoked.getStatus()).thenReturn(200);
      when(revoked.getBody()).thenReturn(Json.newObject());
      when(mockApiHelper.postHttpRequest(contains("/revoke"), any(), anyMap(), any()))
          .thenAnswer(
              invocation -> {
                collectorRequestsAtRevoke.set(server.getRequestCount() - baseline);
                return revoked;
              });

      server.enqueue(new MockResponse().setBody("{}"));
      server.enqueue(new MockResponse().setBody(EMPTY_LIST));
      sync.initialize(customer);

      RecordedRequest push = server.takeRequest(10, TimeUnit.SECONDS);
      assertThat(push.getMethod(), equalTo("PUT"));
      JsonNode spec = Json.parse(push.getBody().readUtf8());
      assertThat(spec.at("/collection/credentials/token").asText(), equalTo("integration-key-2"));
      verify(mockApiHelper).postHttpRequest(contains(oldKey + "/revoke"), any(), anyMap(), any());
      // The push, the first request the collector got, had been made when the revoke went out.
      assertThat(collectorRequestsAtRevoke.get() >= 1, equalTo(true));

      AeonIntegration stored = AeonIntegration.get(customer.getUuid(), integration.getUuid()).get();
      assertThat(stored.getIngestKeys().size(), equalTo(1));
      assertThat(stored.currentKey().get().getId(), equalTo(newKey));
      assertThat(stored.getLastError(), nullValue());
    }
  }

  /**
   * YBM refusing a universe is reported on the integration, but does not hold back revoking the old
   * key: that waits only on the collectors having the new one.
   */
  @Test
  public void testARefusedUniverseRegistrationDoesNotHoldBackTheRevoke() throws Exception {
    try (MockWebServer server = new MockWebServer()) {
      server.start();
      PACollector collector = registerCollector(server);
      AeonIntegration integration = createIntegration("aeon-prod");
      UUID oldKey = integration.currentKey().get().getId();
      integration
          .getIngestKeys()
          .get(0)
          .setCreateTime(Date.from(Instant.now().minus(Duration.ofDays(20))))
          .setExpiryTime(Date.from(Instant.now().plus(Duration.ofDays(10))));
      integration.update();
      registerUniverse(collector, integration);
      ybmMints(UUID.randomUUID(), "integration-key-2");
      ybmRevokes();
      ApiHelper.HttpResponse refused = mock(ApiHelper.HttpResponse.class);
      when(refused.getStatus()).thenReturn(400);
      when(refused.getBody())
          .thenReturn(Json.parse("{\"error\":{\"detail\":\"Malformed universe\"}}"));
      when(mockApiHelper.putHttpRequest(contains("/external-clusters/"), any(), anyMap(), any()))
          .thenReturn(refused);

      server.enqueue(new MockResponse().setBody("{}"));
      server.enqueue(new MockResponse().setBody(EMPTY_LIST));
      sync.initialize(customer);

      verify(mockApiHelper).postHttpRequest(contains(oldKey + "/revoke"), any(), anyMap(), any());
      AeonIntegration stored = AeonIntegration.get(customer.getUuid(), integration.getUuid()).get();
      assertThat(stored.getIngestKeys().size(), equalTo(1));
      assertThat(stored.getLastError(), containsString("Malformed universe"));
    }
  }

  /**
   * An HA follower's tick leaves integrations alone: the leader rotates the keys and gives them to
   * the collectors, and a follower minting or revoking too would race it over YBM's two-key limit.
   */
  @Test
  public void testAnHaFollowerMakesNoYbmOrCollectorCalls() throws Exception {
    try (MockWebServer server = new MockWebServer()) {
      server.start();
      PACollector collector = registerCollector(server);
      int baseline = server.getRequestCount();
      AeonIntegration integration = createIntegration("aeon-prod");
      // Past half its lifetime, so a leader would rotate it.
      integration
          .getIngestKeys()
          .get(0)
          .setCreateTime(Date.from(Instant.now().minus(Duration.ofDays(20))))
          .setExpiryTime(Date.from(Instant.now().plus(Duration.ofDays(10))));
      integration.update();
      registerUniverse(collector, integration);
      HighAvailabilityConfig haConfig = HighAvailabilityConfig.create("test-cluster-key");
      PlatformInstance.create(haConfig, "http://local.yba.example.com", false, true);

      sync.initialize(customer);

      verify(mockApiHelper, never())
          .postHttpRequest(contains("/integration-keys"), any(), anyMap(), any());
      verify(mockApiHelper, never())
          .getHttpRequest(contains("/integration-keys"), anyMap(), any(), any());
      assertThat(server.getRequestCount() - baseline, equalTo(0));
      AeonIntegration stored = AeonIntegration.get(customer.getUuid(), integration.getUuid()).get();
      assertThat(stored.getIngestKeys().size(), equalTo(1));
    }
  }

  /** The old key stays valid until every collector using the integration has the new one. */
  @Test
  public void testTheOldKeyStaysWhileACollectorLacksTheNewOne() throws Exception {
    try (MockWebServer server = new MockWebServer()) {
      server.start();
      PACollector collector = registerCollector(server);
      AeonIntegration integration = createIntegration("aeon-prod");
      UUID oldKey = integration.currentKey().get().getId();
      // Created 20 days ago with a 30-day lifetime: past half, so the tick replaces it.
      integration
          .getIngestKeys()
          .get(0)
          .setCreateTime(Date.from(Instant.now().minus(Duration.ofDays(20))))
          .setExpiryTime(Date.from(Instant.now().plus(Duration.ofDays(10))));
      integration.update();
      registerUniverse(collector, integration);
      ybmMints(UUID.randomUUID(), "integration-key-2");
      ybmRevokes();

      server.enqueue(new MockResponse().setResponseCode(502).setBody("{}"));
      server.enqueue(new MockResponse().setBody(EMPTY_LIST));
      sync.initialize(customer);

      AeonIntegration stored = AeonIntegration.get(customer.getUuid(), integration.getUuid()).get();
      assertThat(stored.getIngestKeys().size(), equalTo(2));
      assertThat(stored.getLastError(), containsString("Could not give the Aeon integration"));
      verify(mockApiHelper, never()).postHttpRequest(contains("/revoke"), any(), anyMap(), any());

      // The collector is back: the next tick pushes again and finishes the rotation, without
      // minting another key.
      server.enqueue(new MockResponse().setBody("{}"));
      sync.initialize(customer);

      verify(mockApiHelper, times(1))
          .postHttpRequest(endsWith("/integration-keys"), any(), anyMap(), any());
      verify(mockApiHelper).postHttpRequest(contains(oldKey + "/revoke"), any(), anyMap(), any());
      stored = AeonIntegration.get(customer.getUuid(), integration.getUuid()).get();
      assertThat(stored.getIngestKeys().size(), equalTo(1));
      assertThat(stored.getLastError(), nullValue());
    }
  }

  /** The old key also stays while a universe's own collectors still send with it. */
  @Test
  public void testTheOldKeyStaysWhileAUniversesNodesHoldIt() throws Exception {
    try (MockWebServer server = new MockWebServer()) {
      server.start();
      PACollector collector = registerCollector(server);
      AeonIntegration integration = createIntegration("aeon-prod");
      UUID oldKey = integration.currentKey().get().getId();
      // Created 20 days ago with a 30-day lifetime: past half, so the tick replaces it.
      integration
          .getIngestKeys()
          .get(0)
          .setCreateTime(Date.from(Instant.now().minus(Duration.ofDays(20))))
          .setExpiryTime(Date.from(Instant.now().plus(Duration.ofDays(10))));
      integration.update();
      Universe universe = registerUniverse(collector, integration);
      Universe.saveDetails(
          universe.getUniverseUUID(), u -> u.getUniverseDetails().setAeonIngestKeyId(oldKey));
      UUID newKey = UUID.randomUUID();
      ybmMints(newKey, "integration-key-2");
      ybmRevokes();

      server.enqueue(new MockResponse().setBody("{}"));
      server.enqueue(new MockResponse().setBody(EMPTY_LIST));
      sync.initialize(customer);

      AeonIntegration stored = AeonIntegration.get(customer.getUuid(), integration.getUuid()).get();
      assertThat(stored.getIngestKeys().size(), equalTo(2));
      verify(mockApiHelper, never()).postHttpRequest(contains("/revoke"), any(), anyMap(), any());

      // Its nodes have the new key now: the next tick revokes the old one.
      Universe.saveDetails(
          universe.getUniverseUUID(), u -> u.getUniverseDetails().setAeonIngestKeyId(newKey));
      sync.initialize(customer);

      verify(mockApiHelper).postHttpRequest(contains(oldKey + "/revoke"), any(), anyMap(), any());
      stored = AeonIntegration.get(customer.getUuid(), integration.getUuid()).get();
      assertThat(stored.getIngestKeys().size(), equalTo(1));
    }
  }

  /**
   * A paused universe's nodes send nothing, and they come back with the key they had, which the
   * refresher then replaces. So the key it records does not keep a replaced key from being revoked.
   */
  @Test
  public void testAPausedUniverseDoesNotHoldBackTheOldKey() throws Exception {
    try (MockWebServer server = new MockWebServer()) {
      server.start();
      PACollector collector = registerCollector(server);
      AeonIntegration integration = createIntegration("aeon-prod");
      UUID oldKey = integration.currentKey().get().getId();
      // Created 20 days ago with a 30-day lifetime: past half, so the tick replaces it.
      integration
          .getIngestKeys()
          .get(0)
          .setCreateTime(Date.from(Instant.now().minus(Duration.ofDays(20))))
          .setExpiryTime(Date.from(Instant.now().plus(Duration.ofDays(10))));
      integration.update();
      Universe universe = registerUniverse(collector, integration);
      Universe.saveDetails(
          universe.getUniverseUUID(),
          u -> {
            u.getUniverseDetails().setAeonIngestKeyId(oldKey);
            u.getUniverseDetails().universePaused = true;
            u.getUniverseDetails().nodeDetailsSet.forEach(n -> n.state = NodeState.Stopped);
          });
      ybmMints(UUID.randomUUID(), "integration-key-2");
      ybmRevokes();

      server.enqueue(new MockResponse().setBody("{}"));
      server.enqueue(new MockResponse().setBody(EMPTY_LIST));
      sync.initialize(customer);

      verify(mockApiHelper).postHttpRequest(contains(oldKey + "/revoke"), any(), anyMap(), any());
      AeonIntegration stored = AeonIntegration.get(customer.getUuid(), integration.getUuid()).get();
      assertThat(stored.getIngestKeys().size(), equalTo(1));
    }
  }

  /** A delete is finished by the tick: off the collectors, then gone. */
  @Test
  public void testADeletedIntegrationIsCleanedUpAndRemoved() throws Exception {
    try (MockWebServer server = new MockWebServer()) {
      server.start();
      registerCollector(server);
      AeonIntegration integration = createIntegration("aeon-prod");
      // As the API leaves it: keys revoked, marked DELETING.
      integration.getIngestKeys().clear();
      integration.setState(AeonIntegration.State.DELETING);
      integration.update();

      server.enqueue(new MockResponse().setBody(EMPTY_LIST));
      server.enqueue(new MockResponse().setResponseCode(204));
      sync.initialize(customer);

      assertThat(server.takeRequest(10, TimeUnit.SECONDS).getMethod(), equalTo("GET"));
      RecordedRequest delete = server.takeRequest(10, TimeUnit.SECONDS);
      assertThat(delete.getMethod(), equalTo("DELETE"));
      assertThat(
          delete.getPath(), containsString("/api/v2/export-configs/" + integration.getUuid()));
      verify(mockApiHelper, never()).postHttpRequest(any(), any(), anyMap(), any());
      assertTrue(AeonIntegration.get(customer.getUuid(), integration.getUuid()).isEmpty());
    }
  }

  @Test
  public void testAnEditedEndpointIsPushedAgain() throws Exception {
    try (MockWebServer server = new MockWebServer()) {
      server.start();
      PACollector collector = registerCollector(server);
      PerfAdvisorEndpoint endpoint = createEndpoint("byoc-prod");
      registerUniverse(collector, endpoint);

      server.enqueue(new MockResponse().setBody("{}"));
      server.enqueue(new MockResponse().setBody(EMPTY_LIST));
      sync.initialize(customer);
      server.takeRequest();
      server.takeRequest();

      // The collector returns passwords masked, so a field comparison cannot see this change -
      // updateTime is what makes it detectable.
      endpoint.setUpdateTime(new Date(endpoint.getUpdateTime().getTime() + 1000));
      endpoint.update();

      server.enqueue(new MockResponse().setBody("{}"));
      sync.initialize(customer);

      RecordedRequest rePush = server.takeRequest();
      assertThat(rePush.getMethod(), equalTo("PUT"));
      assertThat(rePush.getPath(), containsString("/api/v2/export-configs/" + endpoint.getUuid()));
    }
  }

  @Test
  public void testAFailedPushIsRetriedOnTheNextTick() throws Exception {
    try (MockWebServer server = new MockWebServer()) {
      server.start();
      PACollector collector = registerCollector(server);
      PerfAdvisorEndpoint endpoint = createEndpoint("byoc-prod");
      registerUniverse(collector, endpoint);

      // Push rejected, so it must not be recorded as synced.
      server.enqueue(new MockResponse().setResponseCode(502).setBody("{}"));
      server.enqueue(new MockResponse().setBody(EMPTY_LIST));
      sync.initialize(customer);
      server.takeRequest();
      server.takeRequest();

      server.enqueue(new MockResponse().setBody("{}"));
      sync.initialize(customer);

      RecordedRequest retry = server.takeRequest();
      assertThat(retry.getMethod(), equalTo("PUT"));
      assertThat(retry.getPath(), containsString("/api/v2/export-configs/" + endpoint.getUuid()));
    }
  }

  @Test
  public void testReconciliationLeavesAnUnknownExportConfigAlone() throws Exception {
    try (MockWebServer server = new MockWebServer()) {
      server.start();
      PACollector collector = registerCollector(server);
      int baseline = server.getRequestCount();
      PerfAdvisorEndpoint endpoint = createEndpoint("byoc-prod");
      registerUniverse(collector, endpoint);

      // The collector also holds a config a Perf Advisor operator added by hand. Sync must not
      // treat that as garbage: only ids matching a YBA endpoint are ever removed.
      UUID foreign = UUID.randomUUID();
      server.enqueue(new MockResponse().setBody("{}"));
      server.enqueue(
          new MockResponse()
              .setBody(
                  "{\"entities\":[{\"info\":{\"export_config_uuid\":\""
                      + foreign
                      + "\"},\"spec\":{\"name\":\"hand-made\"}}],\"has_next\":false}"));
      sync.initialize(customer);

      server.takeRequest();
      server.takeRequest();
      // Nothing else: no DELETE for the foreign config, and the wanted one is in use.
      assertThat(server.getRequestCount() - baseline, equalTo(2));
    }
  }

  /**
   * The flag gates setting up connected mode, not serving what is registered: it cannot be turned
   * off while an endpoint exists (EnablePaOnlineModeValidator), and the loop does not read it.
   */
  @Test
  public void testTheConnectedModeFlagDoesNotStopPushes() throws Exception {
    app.injector()
        .instanceOf(SettableRuntimeConfigFactory.class)
        .forCustomer(customer)
        .setValue(CustomerConfKeys.enablePaOnlineMode.getKey(), "false");

    try (MockWebServer server = new MockWebServer()) {
      server.start();
      PACollector collector = registerCollector(server);
      PerfAdvisorEndpoint endpoint = createEndpoint("byoc-prod");
      registerUniverse(collector, endpoint);

      server.enqueue(new MockResponse().setBody("{}"));
      server.enqueue(new MockResponse().setBody(EMPTY_LIST));
      sync.initialize(customer);

      RecordedRequest push = server.takeRequest();
      assertThat(push.getMethod(), equalTo("PUT"));
      assertThat(push.getPath(), containsString("/api/v2/export-configs/" + endpoint.getUuid()));
    }
  }

  @Test
  public void testAnEndpointNoUniverseUsesIsNeverPushed() throws Exception {
    try (MockWebServer server = new MockWebServer()) {
      server.start();
      registerCollector(server);
      int baseline = server.getRequestCount();
      PerfAdvisorEndpoint endpoint = createEndpoint("unused");
      assertThat(endpoint.getUuid(), notNullValue());

      server.enqueue(new MockResponse().setBody(EMPTY_LIST));
      sync.initialize(customer);

      // Only the reconciliation listing: an endpoint reaches a collector when a universe on it
      // needs it, not because it exists.
      RecordedRequest reconcile = server.takeRequest();
      assertThat(reconcile.getMethod(), equalTo("GET"));
      assertThat(server.getRequestCount() - baseline, equalTo(1));
    }
  }

  @Test
  public void testTwoSyncsNeverRunAtTheSameTime() throws Exception {
    try (MockWebServer server = new MockWebServer()) {
      server.start();
      PACollector collector = registerCollector(server);
      PerfAdvisorEndpoint endpoint = createEndpoint("byoc-prod");
      registerUniverse(collector, endpoint);

      // Holds the first sync inside its first request, so the second one is guaranteed to find
      // it in flight.
      CountDownLatch requestArrived = new CountDownLatch(1);
      CountDownLatch release = new CountDownLatch(1);
      server.setDispatcher(
          new Dispatcher() {
            @Override
            public MockResponse dispatch(RecordedRequest request) throws InterruptedException {
              requestArrived.countDown();
              release.await(30, TimeUnit.SECONDS);
              return new MockResponse()
                  .setBody("GET".equals(request.getMethod()) ? EMPTY_LIST : "{}");
            }
          });

      Thread inFlightSync = new Thread(() -> sync.initialize(customer), "in-flight-sync");
      inFlightSync.start();
      assertTrue(requestArrived.await(30, TimeUnit.SECONDS));
      int requestsSoFar = server.getRequestCount();

      // The recurring tick landing on top of it: it has to give up, not push in parallel and
      // race the in-flight sync over what the collector ends up holding.
      sync.initializeAll();
      assertThat(server.getRequestCount(), equalTo(requestsSoFar));

      release.countDown();
      inFlightSync.join(TimeUnit.SECONDS.toMillis(30));
      assertFalse(inFlightSync.isAlive());
    }
  }

  private PACollector registerCollector(MockWebServer server) {
    HttpUrl baseUrl = server.url("/api/customer/" + customer.getUuid() + "/metadata");
    PACollector collector =
        PerfAdvisorServiceTest.createTestPlatform(
            customer.getUuid(), baseUrl.scheme() + "://" + baseUrl.host() + ":" + baseUrl.port());
    server.enqueue(
        new MockResponse().setBody(PerfAdvisorServiceTest.convertToCustomerMetadata(collector)));
    PACollector saved = perfAdvisorService.save(collector, false);
    try {
      // Drain the customer_metadata PUT the save above made, so the assertions below see only
      // what sync did.
      server.takeRequest();
    } catch (InterruptedException e) {
      Thread.currentThread().interrupt();
    }
    return saved;
  }

  /**
   * Stored directly rather than through the service, whose create path probes the destination -
   * that round trip belongs to the endpoint API's tests, not to these.
   */
  private PerfAdvisorEndpoint createEndpoint(String name) {
    PaEndpointAuth auth = new PaEndpointAuth();
    auth.setType(PaEndpointAuthType.BASIC);
    auth.setUsername("writer");
    auth.setPassword("s3cret");

    PerfAdvisorEndpoint endpoint = new PerfAdvisorEndpoint();
    endpoint.generateUUID();
    endpoint.setCustomerUUID(customer.getUuid());
    endpoint.setName(name);
    endpoint.setType(PerfAdvisorEndpointType.BYOC);
    endpoint.setCollectionEndpoint("https://byoc.example.com");
    endpoint.setMetricsEndpoint("https://byoc.example.com/api/v1/otlp/metrics");
    endpoint.setMetricsType(ExportMetricsType.otlphttp);
    endpoint.setCollectionAuth(auth);
    endpoint.setMetricsAuth(auth);
    Date now = new Date();
    endpoint.setCreateTime(now);
    endpoint.setUpdateTime(now);
    endpoint.save();
    return endpoint;
  }

  private AeonIntegration createIntegration(String name) {
    return createIntegration(name, "https://cloud.example.com");
  }

  /** YBM, reached through the mocked ApiHelper, mints this key when asked for one. */
  private void ybmMints(UUID id, String token) {
    ApiHelper.HttpResponse response = mock(ApiHelper.HttpResponse.class);
    when(response.getStatus()).thenReturn(200);
    when(response.getBody())
        .thenReturn(
            Json.parse(
                "{\"data\":{\"id\":\""
                    + id
                    + "\",\"created_on\":\""
                    + Instant.now()
                    + "\",\"expiry_time\":\""
                    + Instant.now().plus(Duration.ofDays(30))
                    + "\"},\"jwt\":\""
                    + token
                    + "\"}"));
    when(mockApiHelper.postHttpRequest(endsWith("/integration-keys"), any(), anyMap(), any()))
        .thenReturn(response);
  }

  private void ybmRevokes() {
    ApiHelper.HttpResponse response = mock(ApiHelper.HttpResponse.class);
    when(response.getStatus()).thenReturn(200);
    when(response.getBody()).thenReturn(Json.newObject());
    when(mockApiHelper.postHttpRequest(contains("/revoke"), any(), anyMap(), any()))
        .thenReturn(response);
  }

  private AeonIntegration createIntegration(String name, String ybmUrl) {
    Date now = new Date();
    AeonIntegration integration = new AeonIntegration();
    integration.setUuid(UUID.randomUUID());
    integration.setCustomerUUID(customer.getUuid());
    integration.setName(name);
    integration.setYbmUrl(ybmUrl);
    integration.setIngestUrl("https://ingest.cloud.example.com");
    integration.setServiceKey("service-key");
    integration.setYbmAccountId(UUID.randomUUID());
    integration.setYbmProjectId(UUID.randomUUID());
    integration.setYbmIntegrationId(UUID.randomUUID());
    integration.setIngestKeys(
        new ArrayList<>(
            List.of(
                new AeonIngestKey()
                    .setId(UUID.randomUUID())
                    .setToken("integration-key")
                    .setCreateTime(now)
                    .setExpiryTime(new Date(now.getTime() + 86_400_000L)))));
    integration.setCreateTime(now);
    integration.setUpdateTime(now);
    integration.save();
    return integration;
  }

  private Universe registerUniverse(PACollector collector, AeonIntegration integration) {
    Universe universe = ModelFactory.createUniverse(customer.getId());
    // Placed, as a real universe is: YBM gets the universe as YBA's universe API describes it.
    if (provider == null) {
      provider = ModelFactory.awsProvider(customer);
      userIntent = ApiUtils.getDefaultUserIntent(provider);
    }
    Universe.saveDetails(
        universe.getUniverseUUID(), ApiUtils.mockUniverseUpdater(userIntent, true /* masters */));
    return Universe.saveDetails(
        universe.getUniverseUUID(),
        u -> {
          u.getUniverseDetails().setPaCollectorUuid(collector.getUuid());
          u.getUniverseDetails().setAeonIntegrationUuid(integration.getUuid());
        });
  }

  private Universe registerUniverse(PACollector collector, PerfAdvisorEndpoint endpoint) {
    Universe universe = ModelFactory.createUniverse(customer.getId());
    Universe updated =
        Universe.saveDetails(
            universe.getUniverseUUID(),
            u -> {
              u.getUniverseDetails().setPaCollectorUuid(collector.getUuid());
              u.getUniverseDetails().setPaEndpointUuid(endpoint.getUuid());
            });
    assertThat(updated.getUniverseDetails().getPaEndpointUuid(), equalTo(endpoint.getUuid()));
    assertThat(updated.getUniverseDetails().getPaCollectorUuid(), notNullValue());
    return updated;
  }
}
