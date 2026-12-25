// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.pa;

import static org.hamcrest.MatcherAssert.assertThat;
import static org.hamcrest.Matchers.containsString;
import static org.hamcrest.Matchers.equalTo;
import static org.hamcrest.Matchers.notNullValue;
import static org.hamcrest.Matchers.nullValue;

import com.google.common.collect.ImmutableMap;
import com.yugabyte.yw.commissioner.tasks.subtasks.UnregisterUniverseFromPaCollector;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfService;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.HighAvailabilityConfig;
import com.yugabyte.yw.models.PlatformInstance;
import com.yugabyte.yw.models.ScopedRuntimeConfig;
import com.yugabyte.yw.models.Universe;
import java.io.IOException;
import java.util.Map;
import java.util.UUID;
import java.util.concurrent.TimeUnit;
import okhttp3.mockwebserver.MockResponse;
import okhttp3.mockwebserver.MockWebServer;
import okhttp3.mockwebserver.RecordedRequest;
import org.junit.AfterClass;
import org.junit.Before;
import org.junit.Rule;
import org.junit.Test;
import org.junit.rules.Timeout;
import play.Application;

/**
 * Covers how often {@link PACollectorSync} pushes customer_metadata to the embedded collector,
 * which is what decides whether a collector that stopped answering raises
 * PA_EMBEDDED_COLLECTOR_ERROR ahead of PA_COLLECTOR_DOWN.
 *
 * <p>Separate from {@link PACollectorSyncTest} because the embedded path needs yb.pa.url in the
 * static config, so the collector's address has to be known before the application is built.
 */
public class PACollectorSyncEmbeddedTest extends FakeDBApplication {

  private static MockWebServer embeddedPa;

  @Rule public Timeout perTestTimeout = Timeout.builder().withTimeout(2, TimeUnit.MINUTES).build();

  private Customer customer;
  private PACollectorSync sync;

  @Override
  protected Application provideApplication() {
    // Started here, not in setUp: the URL has to go into the config the application is built with.
    embeddedPa = new MockWebServer();
    try {
      embeddedPa.start();
    } catch (IOException e) {
      throw new RuntimeException("Could not start the embedded PA stand-in", e);
    }
    Map<String, Object> config =
        ImmutableMap.of(
            "yb.pa.url",
            "http://" + embeddedPa.getHostName() + ":" + embeddedPa.getPort(),
            "yb.pa.api_token",
            "test-pa-token");
    return provideApplication(config);
  }

  @Before
  public void setUp() {
    customer = ModelFactory.testCustomer();
    sync = app.injector().instanceOf(PACollectorSync.class);
  }

  @AfterClass
  public static void tearDownClass() throws IOException {
    embeddedPa.shutdown();
  }

  @Test
  public void testTheCollectorIsCreatedOnceAndThenLeftAlone() throws Exception {
    // One response only: the create. If a later tick pushes anything, it finds nothing enqueued
    // and blocks until the client gives up, so a regression here shows as a slow failure.
    embeddedPa.enqueue(new MockResponse().setBody("{}"));
    sync.initialize(customer);

    RecordedRequest create = embeddedPa.takeRequest();
    assertThat(create.getMethod(), equalTo("PUT"));
    assertThat(create.getPath(), containsString("/api/v2/customers/" + customer.getUuid()));

    int afterCreate = embeddedPa.getRequestCount();
    sync.initialize(customer);
    sync.initialize(customer);
    assertThat(embeddedPa.getRequestCount() - afterCreate, equalTo(0));
  }

  @Test
  public void testAChangedValueIsPushedAgain() throws Exception {
    embeddedPa.enqueue(new MockResponse().setBody("{}"));
    sync.initialize(customer);
    embeddedPa.takeRequest();
    int afterCreate = embeddedPa.getRequestCount();

    // collection_enabled is in the body and follows this YBA's HA role, so becoming a follower
    // has to be pushed.
    HighAvailabilityConfig haConfig = HighAvailabilityConfig.create("test-cluster-key");
    PlatformInstance.create(haConfig, "http://local.yba.example.com", false, true);
    // Guards the lever itself: if the role is not visible to the code that builds the body, the
    // rest of this test would pass for the wrong reason.
    assertThat(HighAvailabilityConfig.isFollower(), equalTo(true));

    embeddedPa.enqueue(new MockResponse().setBody("{}"));
    sync.initialize(customer);
    assertThat(embeddedPa.getRequestCount() - afterCreate, equalTo(1));

    RecordedRequest update = embeddedPa.takeRequest();
    assertThat(update.getMethod(), equalTo("PUT"));
    assertThat(update.getBody().readUtf8(), containsString("\"collection_enabled\":false"));
  }

  @Test
  public void testAFailedPushIsRetriedOnTheNextTick() throws Exception {
    // Nothing is recorded until the collector accepts the push, so the tick after a failure has
    // to send it again.
    embeddedPa.enqueue(new MockResponse().setResponseCode(503));
    sync.initialize(customer);
    embeddedPa.takeRequest();

    embeddedPa.enqueue(new MockResponse().setBody("{}"));
    sync.initialize(customer);
    RecordedRequest retry = embeddedPa.takeRequest();
    assertThat(retry.getMethod(), equalTo("PUT"));

    // And once accepted, it stops.
    int afterRetry = embeddedPa.getRequestCount();
    sync.initialize(customer);
    assertThat(embeddedPa.getRequestCount() - afterRetry, equalTo(0));
  }

  @Test
  public void testTurningAdvancedMetricsOnRegistersUniverses() throws Exception {
    Universe universe = ModelFactory.createUniverse("plain", customer.getId());
    Universe paused = ModelFactory.createUniverse("paused", customer.getId());
    Universe.saveDetails(
        paused.getUniverseUUID(), u -> u.getUniverseDetails().universePaused = true);
    embeddedPa.enqueue(new MockResponse().setBody("{}"));
    embeddedPa.enqueue(new MockResponse().setBody("{}"));

    // No explicit sync: the flag's listener runs one.
    enableAdvancedMetrics();
    assertThat(embeddedPa.takeRequest(30, TimeUnit.SECONDS), notNullValue());

    RecordedRequest register = embeddedPa.takeRequest(30, TimeUnit.SECONDS);
    assertThat(register.getMethod(), equalTo("PUT"));
    assertThat(register.getPath(), containsString("/universes/" + universe.getUniverseUUID()));
    assertThat(register.getBody().readUtf8(), containsString("\"collection_mode\":\"OFF\""));
    awaitCollector(universe);
    assertThat(
        Universe.getOrBadRequest(universe.getUniverseUUID())
            .getUniverseDetails()
            .getPaCollectorUuid(),
        equalTo(customer.getUuid()));
    assertThat(
        Universe.getOrBadRequest(paused.getUniverseUUID())
            .getUniverseDetails()
            .getPaCollectorUuid(),
        nullValue());

    // Registered now, so the next tick sends nothing.
    int afterRegister = embeddedPa.getRequestCount();
    sync.initialize(customer);
    assertThat(embeddedPa.getRequestCount() - afterRegister, equalTo(0));
  }

  @Test
  public void testDisablingPaWithAdvancedMetricsOnSwitchesCollectionOff() throws Exception {
    Universe universe = ModelFactory.createUniverse("plain", customer.getId());
    embeddedPa.enqueue(new MockResponse().setBody("{}"));
    embeddedPa.enqueue(new MockResponse().setBody("{}"));
    enableAdvancedMetrics();
    embeddedPa.takeRequest(30, TimeUnit.SECONDS);
    embeddedPa.takeRequest(30, TimeUnit.SECONDS);
    awaitCollector(universe);

    // The user disabling PA keeps the universe on the collector, with collection off.
    embeddedPa.enqueue(new MockResponse().setBody("{}"));
    unregister(universe, true);
    RecordedRequest off = embeddedPa.takeRequest(30, TimeUnit.SECONDS);
    assertThat(off.getMethod(), equalTo("PUT"));
    assertThat(off.getBody().readUtf8(), containsString("\"collection_mode\":\"OFF\""));
    assertThat(
        Universe.getOrBadRequest(universe.getUniverseUUID())
            .getUniverseDetails()
            .getPaCollectorUuid(),
        equalTo(customer.getUuid()));

    // Destroying the universe still deletes it.
    embeddedPa.enqueue(new MockResponse().setBody("{}"));
    unregister(universe, false);
    assertThat(embeddedPa.takeRequest(30, TimeUnit.SECONDS).getMethod(), equalTo("DELETE"));
    assertThat(
        Universe.getOrBadRequest(universe.getUniverseUUID())
            .getUniverseDetails()
            .getPaCollectorUuid(),
        nullValue());
  }

  @Test
  public void testTurningAdvancedMetricsOffRemovesTheOffRegistrations() throws Exception {
    Universe universe = ModelFactory.createUniverse("plain", customer.getId());
    registerForAdvancedMetrics(universe);

    enqueueOffRemoval(universe);
    setAdvancedMetrics(false);

    expectOffRemoval(universe);
  }

  @Test
  public void testRemovingAnOffRegistrationWaitsForTheUniverseTask() throws Exception {
    Universe universe = ModelFactory.createUniverse("plain", customer.getId());
    registerForAdvancedMetrics(universe);
    Universe.saveDetails(
        universe.getUniverseUUID(), u -> u.getUniverseDetails().updateInProgress = true);

    embeddedPa.enqueue(offList(universe));
    setAdvancedMetrics(false);
    assertThat(embeddedPa.takeRequest(30, TimeUnit.SECONDS).getMethod(), equalTo("GET"));
    // Still pending: the next sync lists again, and still leaves the busy universe alone.
    embeddedPa.enqueue(offList(universe));
    sync.initialize(customer);
    assertThat(embeddedPa.takeRequest(30, TimeUnit.SECONDS).getMethod(), equalTo("GET"));
    assertThat(embeddedPa.takeRequest(1, TimeUnit.SECONDS), nullValue());

    Universe.saveDetails(
        universe.getUniverseUUID(), u -> u.getUniverseDetails().updateInProgress = false);
    enqueueOffRemoval(universe);
    sync.initialize(customer);

    expectOffRemoval(universe);
  }

  @Test
  public void testAModeUnknownToYbaDoesNotStopTheOffRemoval() throws Exception {
    Universe universe = ModelFactory.createUniverse("plain", customer.getId());
    registerForAdvancedMetrics(universe);

    String newer =
        "{\"info\": {\"universe_uuid\": \""
            + UUID.randomUUID()
            + "\"}, \"spec\": {\"customer_uuid\": \""
            + customer.getUuid()
            + "\", \"collection_mode\": \"A_NEWER_MODE\"}}";
    embeddedPa.enqueue(
        new MockResponse()
            .setHeader("Content-Type", "application/json")
            .setBody(
                "{\"entities\": ["
                    + newer
                    + ", "
                    + offRegistration(universe)
                    + "], \"has_next\": false}"));
    embeddedPa.enqueue(
        new MockResponse()
            .setHeader("Content-Type", "application/json")
            .setBody(offRegistration(universe)));
    embeddedPa.enqueue(new MockResponse().setBody("{}"));
    setAdvancedMetrics(false);

    expectOffRemoval(universe);
    assertThat(embeddedPa.takeRequest(1, TimeUnit.SECONDS), nullValue());
  }

  private void registerForAdvancedMetrics(Universe universe) throws InterruptedException {
    embeddedPa.enqueue(new MockResponse().setBody("{}"));
    embeddedPa.enqueue(new MockResponse().setBody("{}"));
    enableAdvancedMetrics();
    embeddedPa.takeRequest(30, TimeUnit.SECONDS);
    embeddedPa.takeRequest(30, TimeUnit.SECONDS);
    awaitCollector(universe);
  }

  private String offRegistration(Universe universe) {
    return "{\"info\": {\"universe_uuid\": \""
        + universe.getUniverseUUID()
        + "\"}, \"spec\": {\"customer_uuid\": \""
        + customer.getUuid()
        + "\", \"collection_mode\": \"OFF\"}}";
  }

  private MockResponse offList(Universe universe) {
    return new MockResponse()
        .setHeader("Content-Type", "application/json")
        .setBody("{\"entities\": [" + offRegistration(universe) + "], \"has_next\": false}");
  }

  private void enqueueOffRemoval(Universe universe) {
    embeddedPa.enqueue(offList(universe));
    embeddedPa.enqueue(
        new MockResponse()
            .setHeader("Content-Type", "application/json")
            .setBody(offRegistration(universe)));
    embeddedPa.enqueue(new MockResponse().setBody("{}"));
  }

  private void expectOffRemoval(Universe universe) throws InterruptedException {
    assertThat(embeddedPa.takeRequest(30, TimeUnit.SECONDS).getMethod(), equalTo("GET"));
    assertThat(embeddedPa.takeRequest(30, TimeUnit.SECONDS).getMethod(), equalTo("GET"));
    RecordedRequest delete = embeddedPa.takeRequest(30, TimeUnit.SECONDS);
    assertThat(delete.getMethod(), equalTo("DELETE"));
    assertThat(delete.getPath(), containsString("/universes/" + universe.getUniverseUUID()));
    long deadline = System.currentTimeMillis() + 30_000;
    while (Universe.getOrBadRequest(universe.getUniverseUUID())
                .getUniverseDetails()
                .getPaCollectorUuid()
            != null
        && System.currentTimeMillis() < deadline) {
      Thread.sleep(100);
    }
    assertThat(
        Universe.getOrBadRequest(universe.getUniverseUUID())
            .getUniverseDetails()
            .getPaCollectorUuid(),
        nullValue());
  }

  private void enableAdvancedMetrics() {
    setAdvancedMetrics(true);
  }

  private void setAdvancedMetrics(boolean enabled) {
    // Set the way the API sets it, so the flag's listener runs.
    app.injector()
        .instanceOf(RuntimeConfService.class)
        .setKey(
            customer.getUuid(),
            ScopedRuntimeConfig.GLOBAL_SCOPE_UUID,
            GlobalConfKeys.paAdvancedMetricsEnabled.getKey(),
            String.valueOf(enabled),
            true);
  }

  // Saved after PA answers, on the sync's thread.
  private void awaitCollector(Universe universe) throws InterruptedException {
    long deadline = System.currentTimeMillis() + 30_000;
    while (Universe.getOrBadRequest(universe.getUniverseUUID())
                .getUniverseDetails()
                .getPaCollectorUuid()
            == null
        && System.currentTimeMillis() < deadline) {
      Thread.sleep(100);
    }
  }

  private void unregister(Universe universe, boolean keepForAdvancedMetrics) {
    UnregisterUniverseFromPaCollector.Params params =
        new UnregisterUniverseFromPaCollector.Params();
    params.setUniverseUUID(universe.getUniverseUUID());
    params.keepForAdvancedMetrics = keepForAdvancedMetrics;
    UnregisterUniverseFromPaCollector task =
        app.injector().instanceOf(UnregisterUniverseFromPaCollector.class);
    task.initialize(params);
    task.run();
  }
}
