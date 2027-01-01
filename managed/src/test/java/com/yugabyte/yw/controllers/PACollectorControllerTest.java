/*
 * Copyright 2021 YugabyteDB, Inc. and Contributors
 *
 * Licensed under the Polyform Free Trial License 1.0.0 (the "License"); you
 * may not use this file except in compliance with the License. You
 * may obtain a copy of the License at
 *
 *
https://github.com/YugaByte/yugabyte-db/blob/master/licenses/POLYFORM-FREE-TRIAL-LICENSE-1.0.0.txt
 */

package com.yugabyte.yw.controllers;

import static com.yugabyte.yw.common.AssertHelper.assertPlatformException;
import static org.hamcrest.MatcherAssert.assertThat;
import static org.hamcrest.Matchers.*;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;
import static play.mvc.Http.Status.BAD_REQUEST;
import static play.mvc.Http.Status.OK;
import static play.test.Helpers.contentAsString;

import com.fasterxml.jackson.databind.JsonNode;
import com.google.common.collect.ImmutableList;
import com.yugabyte.yw.commissioner.Common;
import com.yugabyte.yw.commissioner.tasks.RegisterUniverseWithPACollector;
import com.yugabyte.yw.commissioner.tasks.UnregisterUniverseFromPACollector;
import com.yugabyte.yw.commissioner.tasks.upgrade.KubernetesRegisterUniverseWithPACollector;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.KubernetesUtil;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.config.CustomerConfKeys;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.impl.SettableRuntimeConfigFactory;
import com.yugabyte.yw.common.pa.PaRegistrationMode;
import com.yugabyte.yw.common.pa.PerfAdvisorService;
import com.yugabyte.yw.common.pa.PerfAdvisorServiceTest;
import com.yugabyte.yw.forms.PACollectorExt;
import com.yugabyte.yw.models.AeonIntegration;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.CustomerTask;
import com.yugabyte.yw.models.PACollector;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.Users;
import com.yugabyte.yw.models.helpers.TaskType;
import com.yugabyte.yw.models.helpers.aeon.AeonIngestKey;
import java.io.IOException;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Date;
import java.util.List;
import java.util.UUID;
import okhttp3.HttpUrl;
import okhttp3.mockwebserver.MockResponse;
import okhttp3.mockwebserver.MockWebServer;
import org.junit.Before;
import org.junit.Test;
import org.mockito.ArgumentCaptor;
import org.mockito.InjectMocks;
import play.libs.Json;
import play.mvc.Result;

public class PACollectorControllerTest extends FakeDBApplication {

  private Customer customer;
  private String authToken;
  private Users user;
  private PerfAdvisorService perfAdvisorService;
  private PACollectorController paCollectorController;

  @InjectMocks private PACollectorController controller;

  @Before
  public void setup() {
    customer = ModelFactory.testCustomer();
    user = ModelFactory.testUser(customer);
    authToken = user.createAuthToken();

    perfAdvisorService = app.injector().instanceOf(PerfAdvisorService.class);
    paCollectorController = app.injector().instanceOf(PACollectorController.class);
  }

  @Test
  public void testListPACollectors() throws IOException {
    try (MockWebServer server = new MockWebServer()) {
      server.start();
      HttpUrl baseUrl = server.url("/api/customer/" + customer.toString() + "/metadata");
      PACollector platform1 =
          PerfAdvisorServiceTest.createTestPlatform(
              customer.getUuid(), baseUrl.scheme() + "://" + baseUrl.host() + ":" + baseUrl.port());
      PACollector platform2 =
          PerfAdvisorServiceTest.createTestPlatform(
              customer.getUuid(), baseUrl.scheme() + "://127.0.0.1:" + baseUrl.port());
      server.enqueue(
          new MockResponse().setBody(PerfAdvisorServiceTest.convertToCustomerMetadata(platform1)));
      server.enqueue(
          new MockResponse().setBody(PerfAdvisorServiceTest.convertToCustomerMetadata(platform2)));
      perfAdvisorService.save(platform1, false);
      perfAdvisorService.save(platform2, false);

      server.enqueue(new MockResponse().setBody("{\"entities\":[],\"has_next\":false}"));
      server.enqueue(new MockResponse().setBody("{\"entities\":[{},{}],\"has_next\":false}"));
      Result result =
          doRequestWithAuthToken(
              "GET", "/api/customers/" + customer.getUuid() + "/pa_collector", authToken);
      assertThat(result.status(), equalTo(OK));
      JsonNode platformsJson = Json.parse(contentAsString(result));
      List<PACollectorExt> platforms =
          Arrays.asList(Json.fromJson(platformsJson, PACollectorExt[].class));
      assertThat(platforms, hasSize(2));
      platform1.setApiToken("to*en");
      platform2.setApiToken("to*en");
      List<PACollectorExt> expected =
          ImmutableList.of(
              new PACollectorExt()
                  .setPaCollector(platform1)
                  .setInUseStatus(PACollectorExt.InUseStatus.NOT_IN_USE),
              new PACollectorExt()
                  .setPaCollector(platform2)
                  .setInUseStatus(PACollectorExt.InUseStatus.IN_USE));
      assertThat(platforms, containsInAnyOrder(expected.toArray()));
    }
  }

  @Test
  public void testRegisterUniverseRejectsOnlineWithoutEndpoint() throws IOException {
    // The collector rejects this too, but failing here keeps the user out of a task that can only
    // fail, and out of the memory precheck that would run first.
    try (MockWebServer server = new MockWebServer()) {
      server.start();
      PACollector collector = registerCollector(server);
      Universe universe = ModelFactory.createUniverse(customer.getId());

      Result result =
          assertPlatformException(
              () ->
                  doRequestWithAuthToken(
                      "PUT", registerUrl(universe, collector) + "?mode=ONLINE", authToken));
      assertThat(result.status(), equalTo(BAD_REQUEST));
      assertThat(
          contentAsString(result),
          containsString("Perf Advisor Endpoint or an Aeon integration is required"));
    }
  }

  @Test
  public void testRegisterUniverseRejectsEndpointOutsideOnline() throws IOException {
    try (MockWebServer server = new MockWebServer()) {
      server.start();
      PACollector collector = registerCollector(server);
      Universe universe = ModelFactory.createUniverse(customer.getId());

      Result result =
          assertPlatformException(
              () ->
                  doRequestWithAuthToken(
                      "PUT",
                      registerUrl(universe, collector)
                          + "?mode=ADVANCED&paEndpointUUID="
                          + UUID.randomUUID(),
                      authToken));
      assertThat(result.status(), equalTo(BAD_REQUEST));
      assertThat(contentAsString(result), containsString("only applies to ONLINE mode"));
    }
  }

  @Test
  public void testRegisterUniverseRejectsTwoDestinations() throws IOException {
    try (MockWebServer server = new MockWebServer()) {
      server.start();
      PACollector collector = registerCollector(server);
      Universe universe = ModelFactory.createUniverse(customer.getId());

      Result result =
          assertPlatformException(
              () ->
                  doRequestWithAuthToken(
                      "PUT",
                      registerUrl(universe, collector)
                          + "?mode=ONLINE&paEndpointUUID="
                          + UUID.randomUUID()
                          + "&aeonIntegrationUUID="
                          + UUID.randomUUID(),
                      authToken));
      assertThat(result.status(), equalTo(BAD_REQUEST));
      assertThat(contentAsString(result), containsString("not both"));
    }
  }

  @Test
  public void testRegisterUniverseRejectsAnUnknownAeonIntegration() throws IOException {
    app.injector()
        .instanceOf(SettableRuntimeConfigFactory.class)
        .forCustomer(customer)
        .setValue(CustomerConfKeys.enablePaOnlineMode.getKey(), "true");
    try (MockWebServer server = new MockWebServer()) {
      server.start();
      PACollector collector = registerCollector(server);
      Universe universe = ModelFactory.createUniverse(customer.getId());
      UUID unknown = UUID.randomUUID();

      Result result =
          assertPlatformException(
              () ->
                  doRequestWithAuthToken(
                      "PUT",
                      registerUrl(universe, collector)
                          + "?mode=ONLINE&aeonIntegrationUUID="
                          + unknown,
                      authToken));
      assertThat(result.status(), equalTo(BAD_REQUEST));
      assertThat(
          contentAsString(result), containsString("Aeon integration " + unknown + " does not"));
    }
  }

  /**
   * A universe registers in connected mode through an Aeon integration, and unregisters again: each
   * a task, the register one carrying the integration.
   */
  @Test
  public void testRegisterAndUnregisterThroughAnAeonIntegration() throws IOException {
    SettableRuntimeConfigFactory configFactory =
        app.injector().instanceOf(SettableRuntimeConfigFactory.class);
    configFactory
        .forCustomer(customer)
        .setValue(CustomerConfKeys.enablePaOnlineMode.getKey(), "true");
    // The memory precheck reads the host's free memory, which a test cannot rely on.
    configFactory
        .globalRuntimeConf()
        .setValue(GlobalConfKeys.skipPaMemoryValidation.getKey(), "true");
    try (MockWebServer server = new MockWebServer()) {
      server.start();
      PACollector collector = registerCollector(server);
      Universe universe = ModelFactory.createUniverse(customer.getId());
      AeonIntegration integration = createIntegration();
      UUID registerTask = buildTaskInfo(null, TaskType.RegisterUniverseWithPACollector);
      when(mockCommissioner.submit(eq(TaskType.RegisterUniverseWithPACollector), any()))
          .thenReturn(registerTask);

      Result registered =
          doRequestWithAuthToken(
              "PUT",
              registerUrl(universe, collector)
                  + "?mode=ONLINE&aeonIntegrationUUID="
                  + integration.getUuid(),
              authToken);

      assertThat(registered.status(), equalTo(OK));
      assertThat(
          Json.parse(contentAsString(registered)).get("taskUUID").asText(),
          equalTo(registerTask.toString()));
      ArgumentCaptor<RegisterUniverseWithPACollector.Params> params =
          ArgumentCaptor.forClass(RegisterUniverseWithPACollector.Params.class);
      verify(mockCommissioner)
          .submit(eq(TaskType.RegisterUniverseWithPACollector), params.capture());
      assertThat(params.getValue().mode, equalTo(PaRegistrationMode.ONLINE));
      assertThat(params.getValue().aeonIntegrationUuid, equalTo(integration.getUuid()));
      assertThat(params.getValue().paEndpointUuid, nullValue());
      assertThat(params.getValue().paCollectorUuid, equalTo(collector.getUuid()));

      // What the register task leaves behind.
      Universe.saveDetails(
          universe.getUniverseUUID(),
          u -> {
            u.getUniverseDetails().setPaCollectorUuid(collector.getUuid());
            u.getUniverseDetails().setAeonIntegrationUuid(integration.getUuid());
          });
      UUID unregisterTask = buildTaskInfo(null, TaskType.UnregisterUniverseFromPACollector);
      when(mockCommissioner.submit(eq(TaskType.UnregisterUniverseFromPACollector), any()))
          .thenReturn(unregisterTask);
      server.enqueue(universeMetadata(universe, "ONLINE"));

      Result unregistered =
          doRequestWithAuthToken(
              "DELETE",
              "/api/customers/"
                  + customer.getUuid()
                  + "/universes/"
                  + universe.getUniverseUUID()
                  + "/pa_collector",
              authToken);

      assertThat(unregistered.status(), equalTo(OK));
      assertThat(
          Json.parse(contentAsString(unregistered)).get("taskUUID").asText(),
          equalTo(unregisterTask.toString()));
      ArgumentCaptor<UnregisterUniverseFromPACollector.Params> unregisterParams =
          ArgumentCaptor.forClass(UnregisterUniverseFromPACollector.Params.class);
      verify(mockCommissioner)
          .submit(eq(TaskType.UnregisterUniverseFromPACollector), unregisterParams.capture());
      assertThat(unregisterParams.getValue().paCollectorUuid, equalTo(collector.getUuid()));
    }
  }

  /**
   * A K8s universe's pods roll only when the registration adds, removes or moves the Aeon pipeline:
   * that takes the K8s task. Any other registration takes the same task as a VM.
   */
  @Test
  public void testKubernetesUniverseTakesTheKubernetesTaskWhenThePipelineChanges()
      throws IOException {
    SettableRuntimeConfigFactory configFactory =
        app.injector().instanceOf(SettableRuntimeConfigFactory.class);
    configFactory
        .forCustomer(customer)
        .setValue(CustomerConfKeys.enablePaOnlineMode.getKey(), "true");
    // The memory precheck reads the host's free memory, which a test cannot rely on.
    configFactory
        .globalRuntimeConf()
        .setValue(GlobalConfKeys.skipPaMemoryValidation.getKey(), "true");
    try (MockWebServer server = new MockWebServer()) {
      server.start();
      PACollector collector = registerCollector(server);
      AeonIntegration integration = createIntegration();
      Universe universe =
          ModelFactory.createUniverse(
              "k8s-universe", customer.getId(), Common.CloudType.kubernetes);
      universe =
          Universe.saveDetails(
              universe.getUniverseUUID(),
              u ->
                  u.getUniverseDetails().getPrimaryCluster().userIntent.ybSoftwareVersion =
                      KubernetesUtil.MIN_VERSION_OTEL_SECRET_FILES_PREVIEW);
      when(mockCommissioner.submit(eq(TaskType.RegisterUniverseWithPACollector), any()))
          .thenReturn(buildTaskInfo(null, TaskType.RegisterUniverseWithPACollector));
      when(mockCommissioner.submit(eq(TaskType.KubernetesRegisterUniverseWithPACollector), any()))
          .thenReturn(buildTaskInfo(null, TaskType.KubernetesRegisterUniverseWithPACollector));
      when(mockCommissioner.submit(eq(TaskType.KubernetesUnregisterUniverseFromPACollector), any()))
          .thenReturn(buildTaskInfo(null, TaskType.KubernetesUnregisterUniverseFromPACollector));

      // BASIC sends nothing to Aeon, so the pods keep their collector config.
      Result basic =
          doRequestWithAuthToken(
              "PUT", registerUrl(universe, collector) + "?mode=BASIC", authToken);
      assertThat(basic.status(), equalTo(OK));
      verify(mockCommissioner).submit(eq(TaskType.RegisterUniverseWithPACollector), any());
      verify(mockCommissioner, never())
          .submit(eq(TaskType.KubernetesRegisterUniverseWithPACollector), any());

      // Connected mode through an integration adds the pipeline.
      Result online =
          doRequestWithAuthToken(
              "PUT",
              registerUrl(universe, collector)
                  + "?mode=ONLINE&aeonIntegrationUUID="
                  + integration.getUuid(),
              authToken);
      assertThat(online.status(), equalTo(OK));
      ArgumentCaptor<KubernetesRegisterUniverseWithPACollector.Params> params =
          ArgumentCaptor.forClass(KubernetesRegisterUniverseWithPACollector.Params.class);
      verify(mockCommissioner)
          .submit(eq(TaskType.KubernetesRegisterUniverseWithPACollector), params.capture());
      assertThat(params.getValue().mode, equalTo(PaRegistrationMode.ONLINE));
      assertThat(params.getValue().aeonIntegrationUuid, equalTo(integration.getUuid()));
      assertThat(params.getValue().paCollectorUuid, equalTo(collector.getUuid()));
      assertThat(params.getValue().expectedUniverseVersion, equalTo(universe.getVersion()));

      // What the register task leaves behind: unregistering removes the pipeline again.
      Universe.saveDetails(
          universe.getUniverseUUID(),
          u -> {
            u.getUniverseDetails().setPaCollectorUuid(collector.getUuid());
            u.getUniverseDetails().setAeonIntegrationUuid(integration.getUuid());
          });
      server.enqueue(universeMetadata(universe, "ONLINE"));
      Result unregistered =
          doRequestWithAuthToken(
              "DELETE",
              "/api/customers/"
                  + customer.getUuid()
                  + "/universes/"
                  + universe.getUniverseUUID()
                  + "/pa_collector",
              authToken);
      assertThat(unregistered.status(), equalTo(OK));
      verify(mockCommissioner)
          .submit(eq(TaskType.KubernetesUnregisterUniverseFromPACollector), any());
      verify(mockCommissioner, never())
          .submit(eq(TaskType.UnregisterUniverseFromPACollector), any());
    }
  }

  @Test
  public void testRegisterUniverseRejectsUnknownMode() throws IOException {
    try (MockWebServer server = new MockWebServer()) {
      server.start();
      PACollector collector = registerCollector(server);
      Universe universe = ModelFactory.createUniverse(customer.getId());

      Result result =
          assertPlatformException(
              () ->
                  doRequestWithAuthToken(
                      "PUT", registerUrl(universe, collector) + "?mode=SIDEWAYS", authToken));
      assertThat(result.status(), equalTo(BAD_REQUEST));
      assertThat(contentAsString(result), containsString("Unknown registration mode"));
    }
  }

  @Test
  public void testRegisterUniverseRejectsOff() throws IOException {
    // OFF is what YBA registers on its own for PA metrics; a user asking for it would get a
    // registration the PA metrics removal deletes.
    try (MockWebServer server = new MockWebServer()) {
      server.start();
      PACollector collector = registerCollector(server);
      Universe universe = ModelFactory.createUniverse(customer.getId());

      Result result =
          assertPlatformException(
              () ->
                  doRequestWithAuthToken(
                      "PUT", registerUrl(universe, collector) + "?mode=off", authToken));
      assertThat(result.status(), equalTo(BAD_REQUEST));
      assertThat(contentAsString(result), containsString("Unknown registration mode 'off'"));
      assertThat(contentAsString(result), containsString("[BASIC, ADVANCED, ONLINE]"));
    }
  }

  @Test
  public void testCheckRegisteredReportsOffAsNotCollecting() throws IOException {
    try (MockWebServer server = new MockWebServer()) {
      server.start();
      PACollector collector = registerCollector(server);
      Universe universe = registeredUniverse(collector);
      server.enqueue(universeMetadata(universe, "OFF"));

      Result result = doRequestWithAuthToken("GET", universeUrl(universe), authToken);

      assertThat(result.status(), equalTo(OK));
      JsonNode response = Json.parse(contentAsString(result));
      assertThat(response.get("success").asBoolean(), equalTo(false));
      assertThat(response.get("mode").asText(), equalTo("OFF"));
    }
  }

  @Test
  public void testUnregisterUniverseInOffStartsNoTask() throws IOException {
    // Nothing is collected, so there is nothing to disable: no task, and no "Disable PA Collector
    // For" entry in the universe's task list. The request is still audited, which the test
    // application checks for every successful DELETE.
    try (MockWebServer server = new MockWebServer()) {
      server.start();
      PACollector collector = registerCollector(server);
      Universe universe = registeredUniverse(collector);
      server.enqueue(universeMetadata(universe, "OFF"));

      Result result = doRequestWithAuthToken("DELETE", universeUrl(universe), authToken);

      assertThat(result.status(), equalTo(OK));
      assertThat(Json.parse(contentAsString(result)).has("taskUUID"), equalTo(false));
      verify(mockCommissioner, never())
          .submit(eq(TaskType.UnregisterUniverseFromPACollector), any());
      assertThat(CustomerTask.getByCustomerUUID(customer.getUuid()), empty());
      assertThat(
          Universe.getOrBadRequest(universe.getUniverseUUID())
              .getUniverseDetails()
              .getPaCollectorUuid(),
          equalTo(collector.getUuid()));
    }
  }

  private Universe registeredUniverse(PACollector collector) {
    Universe universe = ModelFactory.createUniverse(customer.getId());
    return Universe.saveDetails(
        universe.getUniverseUUID(),
        u -> u.getUniverseDetails().setPaCollectorUuid(collector.getUuid()));
  }

  /** The collector's answer to a lookup of the universe, registered in the given mode. */
  private MockResponse universeMetadata(Universe universe, String collectionMode) {
    return new MockResponse()
        .setHeader("Content-Type", "application/json")
        .setBody(
            "{\"info\": {\"universe_uuid\": \""
                + universe.getUniverseUUID()
                + "\"}, \"spec\": {\"customer_uuid\": \""
                + customer.getUuid()
                + "\", \"collection_mode\": \""
                + collectionMode
                + "\"}}");
  }

  private String universeUrl(Universe universe) {
    return "/api/customers/"
        + customer.getUuid()
        + "/universes/"
        + universe.getUniverseUUID()
        + "/pa_collector";
  }

  private PACollector registerCollector(MockWebServer server) {
    HttpUrl baseUrl = server.url("/api/customer/" + customer.getUuid() + "/metadata");
    PACollector collector =
        PerfAdvisorServiceTest.createTestPlatform(
            customer.getUuid(), baseUrl.scheme() + "://" + baseUrl.host() + ":" + baseUrl.port());
    server.enqueue(
        new MockResponse().setBody(PerfAdvisorServiceTest.convertToCustomerMetadata(collector)));
    return perfAdvisorService.save(collector, false);
  }

  /** Stored directly: creating one through the service mints a key with YBM. */
  private AeonIntegration createIntegration() {
    Date now = new Date();
    AeonIntegration integration = new AeonIntegration();
    integration.setUuid(UUID.randomUUID());
    integration.setCustomerUUID(customer.getUuid());
    integration.setName("aeon-prod");
    integration.setYbmUrl("https://cloud.example.com");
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

  private String registerUrl(Universe universe, PACollector collector) {
    return "/api/customers/"
        + customer.getUuid()
        + "/universes/"
        + universe.getUniverseUUID()
        + "/pa_collector/"
        + collector.getUuid();
  }

  @Test
  public void testCreatePACollector() throws IOException {
    try (MockWebServer server = new MockWebServer()) {
      server.start();
      HttpUrl baseUrl = server.url("/api/customer/" + customer.toString() + "/metadata");
      PACollector platform =
          PerfAdvisorServiceTest.createTestPlatform(
              customer.getUuid(), baseUrl.scheme() + "://" + baseUrl.host() + ":" + baseUrl.port());
      server.enqueue(
          new MockResponse().setBody(PerfAdvisorServiceTest.convertToCustomerMetadata(platform)));
      Result result =
          doRequestWithAuthTokenAndBody(
              "POST",
              "/api/customers/" + customer.getUuid() + "/pa_collector",
              authToken,
              Json.toJson(platform));
      assertThat(result.status(), equalTo(OK));
      JsonNode platformJson = Json.parse(contentAsString(result));
      PACollector queriedPlatform = Json.fromJson(platformJson, PACollector.class);
      assertThat(queriedPlatform.getPaUrl(), equalTo(platform.getPaUrl()));
      assertThat(queriedPlatform.getYbaUrl(), equalTo(platform.getYbaUrl()));
      assertThat(queriedPlatform.getMetricsUrl(), equalTo(platform.getMetricsUrl()));
    }
  }

  @Test
  public void testEditPACollector() throws IOException {
    try (MockWebServer server = new MockWebServer()) {
      server.start();
      HttpUrl baseUrl = server.url("/api/customer/" + customer.toString() + "/metadata");
      PACollector platform =
          PerfAdvisorServiceTest.createTestPlatform(
              customer.getUuid(), baseUrl.scheme() + "://" + baseUrl.host() + ":" + baseUrl.port());
      server.enqueue(
          new MockResponse().setBody(PerfAdvisorServiceTest.convertToCustomerMetadata(platform)));
      perfAdvisorService.save(platform, false);
      platform.setYbaUrl("http://some.host");
      platform.setMetricsUrl("http://metrics.host");

      server.enqueue(
          new MockResponse().setBody(PerfAdvisorServiceTest.convertToCustomerMetadata(platform)));
      Result result =
          doRequestWithAuthTokenAndBody(
              "PUT",
              "/api/customers/" + customer.getUuid() + "/pa_collector/" + platform.getUuid(),
              authToken,
              Json.toJson(platform));
      assertThat(result.status(), equalTo(OK));
      JsonNode platformJson = Json.parse(contentAsString(result));
      PACollector queriedPlatform = Json.fromJson(platformJson, PACollector.class);
      assertThat(queriedPlatform.getPaUrl(), equalTo(platform.getPaUrl()));
      assertThat(queriedPlatform.getYbaUrl(), equalTo(platform.getYbaUrl()));
      assertThat(queriedPlatform.getMetricsUrl(), equalTo(platform.getMetricsUrl()));
    }
  }

  @Test
  public void testCreatePACollectorRejectsEmbeddedFlag() throws IOException {
    // The embedded flag on PACollector marks the collector managed by
    // PACollectorSync. External API callers must not be able to set it -
    // otherwise a client could impersonate the embedded collector and confuse
    // PACollectorSync's lookup after an HA restore.
    try (MockWebServer server = new MockWebServer()) {
      server.start();
      HttpUrl baseUrl = server.url("/api/customer/" + customer.toString() + "/metadata");
      PACollector platform =
          PerfAdvisorServiceTest.createTestPlatform(
              customer.getUuid(), baseUrl.scheme() + "://" + baseUrl.host() + ":" + baseUrl.port());
      platform.setEmbedded(true);
      Result result =
          assertPlatformException(
              () ->
                  doRequestWithAuthTokenAndBody(
                      "POST",
                      "/api/customers/" + customer.getUuid() + "/pa_collector",
                      authToken,
                      Json.toJson(platform)));
      assertThat(result.status(), equalTo(BAD_REQUEST));
    }
  }

  @Test
  public void testEditPACollectorRejectsFlippingEmbeddedFlag() throws IOException {
    try (MockWebServer server = new MockWebServer()) {
      server.start();
      HttpUrl baseUrl = server.url("/api/customer/" + customer.toString() + "/metadata");
      PACollector platform =
          PerfAdvisorServiceTest.createTestPlatform(
              customer.getUuid(), baseUrl.scheme() + "://" + baseUrl.host() + ":" + baseUrl.port());
      server.enqueue(
          new MockResponse().setBody(PerfAdvisorServiceTest.convertToCustomerMetadata(platform)));
      perfAdvisorService.save(platform, false);

      platform.setEmbedded(true);
      Result result =
          assertPlatformException(
              () ->
                  doRequestWithAuthTokenAndBody(
                      "PUT",
                      "/api/customers/"
                          + customer.getUuid()
                          + "/pa_collector/"
                          + platform.getUuid(),
                      authToken,
                      Json.toJson(platform)));
      assertThat(result.status(), equalTo(BAD_REQUEST));
    }
  }

  @Test
  public void testDeletePACollectorRejectsEmbedded() throws IOException {
    // Embedded collector is fully owned by PACollectorSync, so DELETE via the
    // API is blocked (it would just get recreated on the next initializer tick).
    try (MockWebServer server = new MockWebServer()) {
      server.start();
      HttpUrl baseUrl = server.url("/api/customer/" + customer.toString() + "/metadata");
      PACollector platform =
          PerfAdvisorServiceTest.createTestPlatform(
              customer.getUuid(), baseUrl.scheme() + "://" + baseUrl.host() + ":" + baseUrl.port());
      platform.setEmbedded(true);
      server.enqueue(
          new MockResponse().setBody(PerfAdvisorServiceTest.convertToCustomerMetadata(platform)));
      perfAdvisorService.save(platform, false);

      Result result =
          assertPlatformException(
              () ->
                  doRequestWithAuthToken(
                      "DELETE",
                      "/api/customers/"
                          + customer.getUuid()
                          + "/pa_collector/"
                          + platform.getUuid(),
                      authToken));
      assertThat(result.status(), equalTo(BAD_REQUEST));
    }
  }

  @Test
  public void testDeletePACollector() throws IOException {
    try (MockWebServer server = new MockWebServer()) {
      server.start();
      HttpUrl baseUrl = server.url("/api/customer/" + customer.toString() + "/metadata");
      PACollector platform =
          PerfAdvisorServiceTest.createTestPlatform(
              customer.getUuid(), baseUrl.scheme() + "://" + baseUrl.host() + ":" + baseUrl.port());
      server.enqueue(
          new MockResponse().setBody(PerfAdvisorServiceTest.convertToCustomerMetadata(platform)));
      perfAdvisorService.save(platform, false);

      server.enqueue(new MockResponse());
      Result result =
          doRequestWithAuthToken(
              "DELETE",
              "/api/customers/" + customer.getUuid() + "/pa_collector/" + platform.getUuid(),
              authToken);
      assertThat(result.status(), equalTo(OK));
    }
  }
}
