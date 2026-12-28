// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.pa;

import static org.hamcrest.MatcherAssert.assertThat;
import static org.hamcrest.Matchers.*;
import static org.junit.Assert.assertThrows;
import static org.mockito.ArgumentMatchers.anyString;
import static org.mockito.ArgumentMatchers.argThat;
import static org.mockito.Mockito.atLeastOnce;
import static org.mockito.Mockito.doAnswer;
import static org.mockito.Mockito.verify;

import com.fasterxml.jackson.databind.node.ObjectNode;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.common.config.impl.SettableRuntimeConfigFactory;
import com.yugabyte.yw.common.operator.utils.KubernetesEnvironmentVariables;
import com.yugabyte.yw.forms.paging.PaUniversePagedApiQuery;
import com.yugabyte.yw.forms.paging.PaUniversePagedApiResponse;
import com.yugabyte.yw.metrics.MetricQueryResponse;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.PACollector;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.filters.PACollectorFilter;
import com.yugabyte.yw.models.helpers.NodeDetails;
import java.io.IOException;
import java.math.BigInteger;
import java.security.KeyPair;
import java.security.KeyPairGenerator;
import java.security.KeyStore;
import java.security.cert.Certificate;
import java.security.cert.X509Certificate;
import java.util.ArrayList;
import java.util.Date;
import java.util.List;
import java.util.Map;
import java.util.UUID;
import java.util.concurrent.TimeUnit;
import javax.net.ssl.KeyManagerFactory;
import javax.net.ssl.SSLContext;
import junitparams.JUnitParamsRunner;
import okhttp3.HttpUrl;
import okhttp3.mockwebserver.MockResponse;
import okhttp3.mockwebserver.MockWebServer;
import okhttp3.mockwebserver.RecordedRequest;
import org.apache.commons.lang3.tuple.ImmutablePair;
import org.bouncycastle.asn1.x500.X500Name;
import org.bouncycastle.asn1.x509.Extension;
import org.bouncycastle.asn1.x509.GeneralName;
import org.bouncycastle.asn1.x509.GeneralNames;
import org.bouncycastle.cert.X509v3CertificateBuilder;
import org.bouncycastle.cert.jcajce.JcaX509CertificateConverter;
import org.bouncycastle.cert.jcajce.JcaX509v3CertificateBuilder;
import org.bouncycastle.operator.jcajce.JcaContentSignerBuilder;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.mockito.MockedStatic;
import org.mockito.Mockito;
import play.libs.Json;

@RunWith(JUnitParamsRunner.class)
public class PerfAdvisorServiceTest extends FakeDBApplication {

  private UUID defaultCustomerUuid;

  private PerfAdvisorService perfAdvisorService;

  @Before
  public void setUp() {
    defaultCustomerUuid = ModelFactory.testCustomer().getUuid();
    perfAdvisorService = app.injector().instanceOf(PerfAdvisorService.class);
  }

  @Test
  public void testCreateAndGet() throws IOException {
    try (MockWebServer server = new MockWebServer()) {
      server.start();
      HttpUrl baseUrl = server.url("/api/customer_metadata/" + defaultCustomerUuid.toString());
      PACollector platform =
          createTestPlatform(baseUrl.scheme() + "://" + baseUrl.host() + ":" + baseUrl.port());
      server.enqueue(new MockResponse().setBody(convertToCustomerMetadata(platform)));
      PACollector updated = perfAdvisorService.save(platform, false);

      assertThat(updated, equalTo(platform));

      PACollector fromDb = perfAdvisorService.get(platform.getCustomerUUID(), platform.getUuid());
      assertThat(fromDb, equalTo(platform));
    }
  }

  @Test
  public void testGetOrBadRequest() {
    // Should raise an exception for random UUID.
    final UUID uuid = UUID.randomUUID();
    PlatformServiceException exception =
        assertThrows(
            PlatformServiceException.class,
            () -> {
              perfAdvisorService.getOrBadRequest(defaultCustomerUuid, uuid);
            });
    assertThat(exception.getMessage(), equalTo("PA Collector not found"));
  }

  @Test
  public void testListByCustomerUuid() throws IOException {
    try (MockWebServer server = new MockWebServer()) {
      server.start();
      HttpUrl baseUrl = server.url("/api/customer_metadata/" + defaultCustomerUuid.toString());
      PACollector platform =
          createTestPlatform(baseUrl.scheme() + "://" + baseUrl.host() + ":" + baseUrl.port());
      server.enqueue(new MockResponse().setBody(convertToCustomerMetadata(platform)));
      perfAdvisorService.save(platform, false);

      PACollector platform2 =
          createTestPlatform(baseUrl.scheme() + "://127.0.0.1:" + baseUrl.port());
      server.enqueue(new MockResponse().setBody(convertToCustomerMetadata(platform2)));
      perfAdvisorService.save(platform2, false);

      UUID newCustomerUUID = ModelFactory.testCustomer().getUuid();
      PACollector otherCustomerPlatform =
          createTestPlatform(
              newCustomerUUID, baseUrl.scheme() + "://" + baseUrl.host() + ":" + baseUrl.port());
      server.enqueue(new MockResponse().setBody(convertToCustomerMetadata(otherCustomerPlatform)));
      perfAdvisorService.save(otherCustomerPlatform, false);

      PACollectorFilter filter =
          PACollectorFilter.builder().customerUuid(defaultCustomerUuid).build();
      List<PACollector> platforms = perfAdvisorService.list(filter);
      assertThat(platforms, containsInAnyOrder(platform, platform2));
    }
  }

  @Test
  public void testValidateDuplicateUrl() throws IOException {
    try (MockWebServer server = new MockWebServer()) {
      server.start();
      HttpUrl baseUrl = server.url("/api/customer_metadata/" + defaultCustomerUuid.toString());
      PACollector platform =
          createTestPlatform(baseUrl.scheme() + "://" + baseUrl.host() + ":" + baseUrl.port());
      server.enqueue(new MockResponse().setBody(convertToCustomerMetadata(platform)));
      perfAdvisorService.save(platform, false);

      PACollector duplicate =
          createTestPlatform(baseUrl.scheme() + "://" + baseUrl.host() + ":" + baseUrl.port());
      PlatformServiceException exception =
          assertThrows(
              PlatformServiceException.class,
              () -> {
                perfAdvisorService.save(duplicate, false);
              });
      assertThat(
          exception.getMessage(),
          equalTo("errorJson: {\"paUrl\":[\"collector with such url already exists.\"]}"));
    }
  }

  @Test
  public void testListByEmbeddedFlag() throws IOException {
    // The embedded flag is how PACollectorSync identifies "its" collector
    // after an HA restore (paUrl still points at the old active's PA and can't be used).
    // Verify the filter picks up only the embedded row.
    try (MockWebServer server = new MockWebServer()) {
      server.start();
      HttpUrl baseUrl = server.url("/api/customer_metadata/" + defaultCustomerUuid.toString());
      PACollector embeddedPlatform =
          createTestPlatform(baseUrl.scheme() + "://" + baseUrl.host() + ":" + baseUrl.port());
      embeddedPlatform.setEmbedded(true);
      server.enqueue(new MockResponse().setBody(convertToCustomerMetadata(embeddedPlatform)));
      perfAdvisorService.save(embeddedPlatform, false);

      PACollector externalPlatform =
          createTestPlatform(baseUrl.scheme() + "://127.0.0.1:" + baseUrl.port());
      server.enqueue(new MockResponse().setBody(convertToCustomerMetadata(externalPlatform)));
      perfAdvisorService.save(externalPlatform, false);

      PACollectorFilter filter =
          PACollectorFilter.builder().customerUuid(defaultCustomerUuid).embedded(true).build();
      List<PACollector> platforms = perfAdvisorService.list(filter);
      assertThat(platforms, contains(embeddedPlatform));

      PACollectorFilter nonEmbeddedFilter =
          PACollectorFilter.builder().customerUuid(defaultCustomerUuid).embedded(false).build();
      List<PACollector> nonEmbeddedPlatforms = perfAdvisorService.list(nonEmbeddedFilter);
      assertThat(nonEmbeddedPlatforms, contains(externalPlatform));
    }
  }

  @Test
  public void testCreateOverTlsWithCertificateForAnotherHost() throws Exception {
    // As yba-installer: PA at localhost, serving a certificate issued for the YBA host.
    try (MockWebServer server = new MockWebServer()) {
      server.useHttps(sslContextFor("yba.example.com").getSocketFactory(), false);
      server.start();
      PACollector platform = createTestPlatform("https://localhost:" + server.getPort());
      server.enqueue(new MockResponse().setBody(convertToCustomerMetadata(platform)));

      perfAdvisorService.save(platform, false);

      assertThat(server.takeRequest().getMethod(), equalTo("PUT"));
    }
  }

  @Test
  public void testDelete() throws IOException {
    try (MockWebServer server = new MockWebServer()) {
      server.start();
      HttpUrl baseUrl = server.url("/api/customer_metadata/" + defaultCustomerUuid.toString());
      PACollector platform =
          createTestPlatform(baseUrl.scheme() + "://" + baseUrl.host() + ":" + baseUrl.port());
      server.enqueue(new MockResponse().setBody(convertToCustomerMetadata(platform)));
      perfAdvisorService.save(platform, false);

      server.enqueue(new MockResponse());
      perfAdvisorService.delete(platform.getCustomerUUID(), platform.getUuid(), true);

      PACollector fromDb = perfAdvisorService.get(platform.getCustomerUUID(), platform.getUuid());
      assertThat(fromDb, nullValue());
    }
  }

  @Test
  public void testSyncActiveTableMetricsSendsTheUniversesSetting() throws Exception {
    try (MockWebServer server = new MockWebServer()) {
      server.start();
      Universe universe = registeredUniverse(server);
      // PA has it on; the universe's runtime flag is at its default, off.
      server.enqueue(new MockResponse().setBody(universeMetadataJson(universe, true)));
      server.enqueue(new MockResponse().setBody(universeMetadataJson(universe, false)));

      perfAdvisorService.syncActiveTableMetrics(universe);

      server.takeRequest(); // registering the collector
      assertThat(server.takeRequest().getMethod(), equalTo("GET"));
      RecordedRequest put = server.takeRequest();
      assertThat(put.getMethod(), equalTo("PUT"));
      assertThat(
          Json.parse(put.getBody().readUtf8()).get("active_table_metrics_enabled").asBoolean(),
          equalTo(false));
    }
  }

  @Test
  public void testSyncActiveTableMetricsSkipsAnUnchangedSetting() throws Exception {
    try (MockWebServer server = new MockWebServer()) {
      server.start();
      Universe universe = registeredUniverse(server);
      server.enqueue(new MockResponse().setBody(universeMetadataJson(universe, false)));

      perfAdvisorService.syncActiveTableMetrics(universe);

      assertThat(server.getRequestCount(), equalTo(2));
    }
  }

  @Test
  public void testSyncActiveTableMetricsIgnoresUnregisteredUniverses() {
    perfAdvisorService.syncActiveTableMetrics(ModelFactory.createUniverse());
  }

  @Test
  public void testPagedListHidesOffRegistrations() throws Exception {
    // OFF universes are registered by YBA for PA metrics; the list is of the opted-in ones.
    try (MockWebServer server = new MockWebServer()) {
      server.start();
      Universe off = registeredUniverse(server);
      Universe basic =
          ModelFactory.createUniverse("basic", Customer.get(defaultCustomerUuid).getId());
      PACollector collector =
          perfAdvisorService.get(
              defaultCustomerUuid, off.getUniverseDetails().getPaCollectorUuid());
      server.enqueue(
          new MockResponse()
              .setHeader("Content-Type", "application/json")
              .setBody(
                  "{\"entities\": ["
                      + universeJson(off, "OFF")
                      + ", "
                      + universeJson(basic, "LOCAL")
                      + "], \"has_next\": false}"));

      PaUniversePagedApiResponse response =
          perfAdvisorService.pagedListRegisteredUniverses(collector, new PaUniversePagedApiQuery());

      assertThat(response.getTotalCount(), equalTo(1));
      assertThat(response.getEntities(), hasSize(1));
      assertThat(response.getEntities().get(0).getUniverseUuid(), equalTo(basic.getUniverseUUID()));
      assertThat(response.getEntities().get(0).getMode(), equalTo(PaRegistrationMode.BASIC));
    }
  }

  @Test
  public void testPutUniverseInOffLeavesTheDbQueryApiOff() throws Exception {
    // Collection is what needs the DB query API; OFF only keeps universe details for PA metrics.
    try (MockWebServer server = new MockWebServer()) {
      server.start();
      Universe universe = registeredUniverse(server);
      PACollector collector =
          perfAdvisorService.get(
              defaultCustomerUuid, universe.getUniverseDetails().getPaCollectorUuid());
      server.enqueue(
          new MockResponse()
              .setHeader("Content-Type", "application/json")
              .setBody(universeJson(universe, "OFF")));

      perfAdvisorService.putUniverse(collector, universe, PaRegistrationMode.OFF, null);

      server.takeRequest(); // registering the collector
      RecordedRequest put = server.takeRequest();
      assertThat(put.getMethod(), equalTo("PUT"));
      assertThat(
          Json.parse(put.getBody().readUtf8()).get("collection_mode").asText(), equalTo("OFF"));
      assertThat(
          app.injector()
              .instanceOf(SettableRuntimeConfigFactory.class)
              .forUniverse(universe)
              .getBoolean(UniverseConfKeys.enableDbQueryApi.getKey()),
          equalTo(false));
    }
  }

  @Test
  public void testOffNeedsNoPerfAdvisorMemory() {
    // So switching a universe from OFF to a collecting mode is checked for its full budget.
    assertThat(
        PerfAdvisorService.toMemoryMode(PaRegistrationMode.OFF),
        equalTo(PerfAdvisorService.PaMemoryMode.NONE));
  }

  /** The universe as the collector's v2 API returns it, registered in the given mode. */
  private String universeJson(Universe universe, String collectionMode) {
    ObjectNode universeJson = Json.newObject();
    universeJson.putObject("info").put("universe_uuid", universe.getUniverseUUID().toString());
    universeJson
        .putObject("spec")
        .put("customer_uuid", defaultCustomerUuid.toString())
        .put("collection_mode", collectionMode);
    return Json.stringify(universeJson);
  }

  /** A universe registered with a collector served by {@code server}. */
  private Universe registeredUniverse(MockWebServer server) {
    HttpUrl baseUrl = server.url("/");
    PACollector platform =
        createTestPlatform(baseUrl.scheme() + "://" + baseUrl.host() + ":" + baseUrl.port());
    server.enqueue(new MockResponse().setBody(convertToCustomerMetadata(platform)));
    perfAdvisorService.save(platform, false);
    Universe universe = ModelFactory.createUniverse(Customer.get(defaultCustomerUuid).getId());
    return Universe.saveDetails(
        universe.getUniverseUUID(),
        u -> u.getUniverseDetails().setPaCollectorUuid(platform.getUuid()));
  }

  /** PA's answer to a metadata lookup: a list with the universe's record. */
  /** The universe as the collector's v2 API returns it. */
  private String universeMetadataJson(Universe universe, boolean activeTableMetricsEnabled) {
    ObjectNode universeJson = Json.newObject();
    universeJson.putObject("info").put("universe_uuid", universe.getUniverseUUID().toString());
    universeJson
        .putObject("spec")
        .put("customer_uuid", defaultCustomerUuid.toString())
        .put("active_table_metrics_enabled", activeTableMetricsEnabled);
    return Json.stringify(universeJson);
  }

  private static SSLContext sslContextFor(String host) throws Exception {
    KeyPairGenerator generator = KeyPairGenerator.getInstance("RSA");
    generator.initialize(2048);
    KeyPair keyPair = generator.generateKeyPair();
    long now = System.currentTimeMillis();
    X509v3CertificateBuilder builder =
        new JcaX509v3CertificateBuilder(
            new X500Name("CN=" + host),
            BigInteger.valueOf(now),
            new Date(now - TimeUnit.HOURS.toMillis(1)),
            new Date(now + TimeUnit.DAYS.toMillis(1)),
            new X500Name("CN=" + host),
            keyPair.getPublic());
    builder.addExtension(
        Extension.subjectAlternativeName,
        false,
        new GeneralNames(new GeneralName(GeneralName.dNSName, host)));
    X509Certificate cert =
        new JcaX509CertificateConverter()
            .getCertificate(
                builder.build(
                    new JcaContentSignerBuilder("SHA256withRSA").build(keyPair.getPrivate())));
    KeyStore keyStore = KeyStore.getInstance(KeyStore.getDefaultType());
    keyStore.load(null, null);
    keyStore.setKeyEntry("server", keyPair.getPrivate(), new char[0], new Certificate[] {cert});
    KeyManagerFactory keyManagers =
        KeyManagerFactory.getInstance(KeyManagerFactory.getDefaultAlgorithm());
    keyManagers.init(keyStore, new char[0]);
    SSLContext context = SSLContext.getInstance("TLS");
    context.init(keyManagers.getKeyManagers(), null, null);
    return context;
  }

  private PACollector createTestPlatform(String name) {
    return createTestPlatform(defaultCustomerUuid, name);
  }

  public static PACollector createTestPlatform(UUID customerUUID, String tpUrl) {
    PACollector platform = new PACollector();
    platform.setCustomerUUID(customerUUID);
    platform.setPaUrl(tpUrl);
    platform.setYbaUrl("http://localhost:9000");
    platform.setMetricsUrl("http://localhost:9090");
    platform.setApiToken("token");
    platform.setMetricsScrapePeriodSecs(10L);
    return platform;
  }

  public static String convertToCustomerMetadata(PACollector platform) {
    return Json.stringify(
        Json.toJson(
            new PerfAdvisorClient.CustomerMetadata()
                .setId(platform.getCustomerUUID())
                .setApiToken(platform.getApiToken())
                .setPlatformUrl(platform.getYbaUrl())
                .setMetricsUrl(platform.getMetricsUrl())
                .setMetricsScrapePeriodSec(platform.getMetricsScrapePeriodSecs())));
  }

  private Universe universeWithTservers(int count) {
    Universe universe = ModelFactory.createUniverse();
    return Universe.saveDetails(
        universe.getUniverseUUID(),
        u -> {
          u.getUniverseDetails().nodeDetailsSet.clear();
          for (int i = 0; i < count; i++) {
            NodeDetails node = new NodeDetails();
            node.nodeName = "n" + i;
            node.isTserver = true;
            u.getUniverseDetails().nodeDetailsSet.add(node);
          }
        });
  }

  /** Answers each Prometheus query with the byte value of the first matching container. */
  private void mockContainerMemory(Map<String, long[]> limitAndUsedByContainer) {
    doAnswer(
            invocation -> {
              String query = invocation.getArgument(0);
              for (Map.Entry<String, long[]> e : limitAndUsedByContainer.entrySet()) {
                if (query.contains("container_name=\"" + e.getKey() + "\"")) {
                  long bytes = query.contains("working_set") ? e.getValue()[1] : e.getValue()[0];
                  MetricQueryResponse.Entry entry = new MetricQueryResponse.Entry();
                  entry.values = new ArrayList<>(List.of(ImmutablePair.of(0.0, (double) bytes)));
                  return new ArrayList<>(List.of(entry));
                }
              }
              return new ArrayList<>();
            })
        .when(mockMetricQueryHelper)
        .queryDirect(anyString());
  }

  private MockedStatic<KubernetesEnvironmentVariables> mockYugawarePod() {
    MockedStatic<KubernetesEnvironmentVariables> env =
        Mockito.mockStatic(KubernetesEnvironmentVariables.class);
    env.when(KubernetesEnvironmentVariables::isYbaRunningInKubernetes).thenReturn(true);
    env.when(KubernetesEnvironmentVariables::getPodName).thenReturn("yb-demo-yugaware-0");
    env.when(KubernetesEnvironmentVariables::getPodNamespace).thenReturn("yb-platform");
    return env;
  }

  @Test
  public void testK8sCollectorBudgetCheckedOnPerfAdvisorContainer() {
    Universe universe = universeWithTservers(3);
    long mb = 1024 * 1024;
    mockContainerMemory(Map.of("perf-advisor", new long[] {512 * mb, 400 * mb}));
    try (MockedStatic<KubernetesEnvironmentVariables> env = mockYugawarePod()) {
      PlatformServiceException e =
          assertThrows(
              PlatformServiceException.class,
              () ->
                  perfAdvisorService.validatePerfAdvisorMemory(
                      universe,
                      PerfAdvisorService.PaMemoryMode.NONE,
                      PerfAdvisorService.PaMemoryMode.COLLECTOR_ONLY,
                      "Cannot register"));
      assertThat(e.getMessage(), containsString("in container perf-advisor"));
    }
    verify(mockMetricQueryHelper, atLeastOnce())
        .queryDirect(
            argThat(
                q ->
                    q.contains("pod_name=~\"yb-demo-main-.*\"")
                        && q.contains("container_name=\"perf-advisor\"")
                        && q.contains("namespace=\"yb-platform\"")));
  }

  /** Answers each Prometheus query with the value keyed by its metric and container name. */
  private void mockSeries(Map<String, Long> valueByMetricAndContainer) {
    doAnswer(
            invocation -> {
              String query = invocation.getArgument(0);
              for (Map.Entry<String, Long> e : valueByMetricAndContainer.entrySet()) {
                String[] metricAndContainer = e.getKey().split("/", -1);
                if (query.contains(metricAndContainer[0] + "{")
                    && (metricAndContainer[1].isEmpty()
                        || query.contains("container_name=\"" + metricAndContainer[1] + "\""))) {
                  MetricQueryResponse.Entry entry = new MetricQueryResponse.Entry();
                  entry.values =
                      new ArrayList<>(List.of(ImmutablePair.of(0.0, (double) e.getValue())));
                  return new ArrayList<>(List.of(entry));
                }
              }
              return new ArrayList<>();
            })
        .when(mockMetricQueryHelper)
        .queryDirect(anyString());
  }

  private void validateAdvanced(Universe universe) {
    perfAdvisorService.validatePerfAdvisorMemory(
        universe,
        PerfAdvisorService.PaMemoryMode.NONE,
        PerfAdvisorService.PaMemoryMode.ADVANCED,
        "Cannot register");
  }

  // Without kube-state-metrics, the limit comes from cAdvisor.
  @Test
  public void testK8sLimitFromCadvisorWithoutKubeStateMetrics() {
    Universe universe = universeWithTservers(3);
    long mb = 1024 * 1024;
    mockSeries(
        Map.of(
            "container_spec_memory_limit_bytes/prometheus", 1024 * mb,
            "container_memory_working_set_bytes/prometheus", 900 * mb,
            "container_spec_memory_limit_bytes/perf-advisor", 4096 * mb,
            "container_memory_working_set_bytes/perf-advisor", 100 * mb));
    try (MockedStatic<KubernetesEnvironmentVariables> env = mockYugawarePod()) {
      PlatformServiceException e =
          assertThrows(PlatformServiceException.class, () -> validateAdvanced(universe));
      assertThat(e.getMessage(), containsString("in container prometheus"));
    }
  }

  // The chart's default: prometheus has a request but no limit, and kube-state-metrics isn't
  // deployed, so the request comes from the Downward API variable.
  @Test
  public void testK8sPrometheusRequestFromEnvWithoutKubeStateMetrics() {
    Universe universe = universeWithTservers(3);
    long mb = 1024 * 1024;
    mockSeries(
        Map.of(
            "container_spec_memory_limit_bytes/prometheus",
            0L,
            "container_memory_working_set_bytes/prometheus",
            900 * mb));
    try (MockedStatic<KubernetesEnvironmentVariables> env = mockYugawarePod()) {
      env.when(KubernetesEnvironmentVariables::getPrometheusMemoryRequestBytes)
          .thenReturn(1024 * mb);
      PlatformServiceException e =
          assertThrows(PlatformServiceException.class, () -> validateAdvanced(universe));
      assertThat(e.getMessage(), containsString("in container prometheus"));
    }
  }

  // The collector has a request but no limit, and kube-state-metrics isn't deployed, so the request
  // comes from the chart's values.
  @Test
  public void testK8sCollectorRequestFromEnvWithoutKubeStateMetrics() {
    Universe universe = universeWithTservers(3);
    long mb = 1024 * 1024;
    mockSeries(
        Map.of(
            "container_spec_memory_limit_bytes/perf-advisor",
            0L,
            "container_memory_working_set_bytes/perf-advisor",
            300 * mb));
    try (MockedStatic<KubernetesEnvironmentVariables> env = mockYugawarePod()) {
      env.when(KubernetesEnvironmentVariables::getPaCollectorMemoryRequestBytes)
          .thenReturn(512 * mb);
      PlatformServiceException e =
          assertThrows(PlatformServiceException.class, () -> validateAdvanced(universe));
      assertThat(e.getMessage(), containsString("in container perf-advisor"));
    }
  }

  // Without cAdvisor either (scrapeKubernetesNodes off), prometheus' own RSS stands in for usage.
  @Test
  public void testK8sPrometheusUsageFromSelfScrapeWithoutClusterMetrics() {
    Universe universe = universeWithTservers(3);
    long mb = 1024 * 1024;
    mockSeries(Map.of("process_resident_memory_bytes/", 900 * mb));
    try (MockedStatic<KubernetesEnvironmentVariables> env = mockYugawarePod()) {
      env.when(KubernetesEnvironmentVariables::getPrometheusMemoryRequestBytes)
          .thenReturn(1024 * mb);
      PlatformServiceException e =
          assertThrows(PlatformServiceException.class, () -> validateAdvanced(universe));
      assertThat(e.getMessage(), containsString("in container prometheus"));
    }
  }

  // cgroup v1 reports an unset limit as close to 2^63; with no request either there's no budget.
  @Test
  public void testK8sUnlimitedCadvisorLimitSkipsCheck() {
    Universe universe = universeWithTservers(3);
    mockSeries(
        Map.of(
            "container_spec_memory_limit_bytes/prometheus",
            9223372036854771712L,
            "container_memory_working_set_bytes/prometheus",
            900L * 1024 * 1024));
    try (MockedStatic<KubernetesEnvironmentVariables> env = mockYugawarePod()) {
      validateAdvanced(universe);
    }
  }

  // No limit, request or usage for either container: both checks are skipped.
  @Test
  public void testK8sChecksSkippedWithoutMetrics() {
    Universe universe = universeWithTservers(3);
    mockSeries(Map.of());
    try (MockedStatic<KubernetesEnvironmentVariables> env = mockYugawarePod()) {
      validateAdvanced(universe);
    }
  }
}
