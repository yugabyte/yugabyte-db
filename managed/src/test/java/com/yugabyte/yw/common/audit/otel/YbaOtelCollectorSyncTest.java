// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.audit.otel;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertTrue;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.when;

import com.fasterxml.jackson.databind.JsonNode;
import com.google.common.collect.ImmutableMap;
import com.typesafe.config.Config;
import com.typesafe.config.ConfigFactory;
import com.yugabyte.yw.common.ApiUtils;
import com.yugabyte.yw.common.AssertHelper;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.TestUtils;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.aeon.AeonIntegrationService;
import com.yugabyte.yw.common.aeon.AeonMetricsExport;
import com.yugabyte.yw.common.config.CustomerConfKeys;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.common.config.impl.SettableRuntimeConfigFactory;
import com.yugabyte.yw.common.export.YbaLogSource;
import com.yugabyte.yw.common.export.YbaLogsExportConfig;
import com.yugabyte.yw.common.metrics.MetricService;
import com.yugabyte.yw.metrics.MetricUrlProvider;
import com.yugabyte.yw.models.AeonIntegration;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.MetricKey;
import com.yugabyte.yw.models.TelemetryProvider;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.YbaTelemetryConfig;
import com.yugabyte.yw.models.helpers.CloudSpecificInfo;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.PlatformMetrics;
import com.yugabyte.yw.models.helpers.TelemetryProviderService;
import com.yugabyte.yw.models.helpers.aeon.AeonIngestKey;
import com.yugabyte.yw.models.helpers.exporters.UniverseExporterConfig;
import com.yugabyte.yw.models.helpers.telemetry.AuthCredentials;
import com.yugabyte.yw.models.helpers.telemetry.AuthCredentials.AuthType;
import com.yugabyte.yw.models.helpers.telemetry.OTLPConfig;
import com.yugabyte.yw.models.helpers.telemetry.ProviderType;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.attribute.PosixFilePermissions;
import java.util.ArrayList;
import java.util.Date;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.UUID;
import java.util.stream.Collectors;
import java.util.stream.StreamSupport;
import org.junit.Before;
import org.junit.Rule;
import org.junit.Test;
import org.junit.rules.TemporaryFolder;
import org.yaml.snakeyaml.Yaml;
import play.libs.Json;

public class YbaOtelCollectorSyncTest extends FakeDBApplication {

  @Rule public TemporaryFolder folder = new TemporaryFolder();

  private Customer customer;
  private AeonIntegration integration;
  private Path dir;
  private MetricUrlProvider metricUrlProvider;
  private SettableRuntimeConfigFactory runtimeConfigFactory;
  private YbaOtelCollectorSync sync;

  @Before
  public void setUp() throws Exception {
    customer = ModelFactory.testCustomer();
    runtimeConfigFactory = app.injector().instanceOf(SettableRuntimeConfigFactory.class);
    runtimeConfigFactory
        .forCustomer(customer)
        .setValue(CustomerConfKeys.enablePaOnlineMode.getKey(), "true");
    integration = integration("ingest-token");
    dir = folder.getRoot().toPath().resolve("otel-collector");
    metricUrlProvider = mock(MetricUrlProvider.class);
    when(metricUrlProvider.getMetricsInternalUrl()).thenReturn("http://prometheus:9090");
    sync = sync(dir.toString());
  }

  private YbaOtelCollectorSync sync(String configDir) {
    Config config =
        ConfigFactory.parseMap(ImmutableMap.of(YbaOtelCollectorSync.CONFIG_DIR_KEY, configDir))
            .withFallback(app.config());
    return sync(config);
  }

  private YbaOtelCollectorSync sync(Config config) {
    return new YbaOtelCollectorSync(
        config,
        app.injector().instanceOf(RuntimeConfGetter.class),
        metricUrlProvider,
        app.injector().instanceOf(OtelCollectorConfigGenerator.class),
        app.injector().instanceOf(AeonIntegrationService.class),
        app.injector().instanceOf(AeonMetricsExport.class),
        app.injector().instanceOf(MetricService.class),
        new TelemetryProviderService());
  }

  private YbaOtelCollectorSync logsSync() {
    Config config =
        ConfigFactory.parseMap(
                ImmutableMap.of(
                    YbaOtelCollectorSync.CONFIG_DIR_KEY,
                    dir.toString(),
                    YbaOtelCollectorSync.LOG_FILES_KEY,
                    Map.of(
                        "YBA", "/opt/yugabyte/data/logs/*application.log",
                        "YBA_CTL", "/opt/yba-ctl/yba-ctl.log",
                        "BYOC_API_PROXY", "/opt/yugabyte/data/logs/byoc-api-proxy.log",
                        "PERF_ADVISOR", "/opt/yugabyte/data/logs/perf-advisor.log")))
            .withFallback(app.config());
    return sync(config);
  }

  private void exportLogs(String password, YbaLogSource... sources) {
    AuthCredentials.BasicAuthCredentials auth = new AuthCredentials.BasicAuthCredentials();
    auth.setUsername("user");
    auth.setPassword(password);
    OTLPConfig otlp = new OTLPConfig();
    otlp.setType(ProviderType.OTLP);
    otlp.setProtocol(OTLPConfig.Protocol.HTTP);
    otlp.setEndpoint("https://logs.example.com");
    otlp.setLogsEndpoint("https://logs.example.com/v1/logs");
    otlp.setAuthType(AuthType.BasicAuth);
    otlp.setBasicAuth(auth);
    TelemetryProvider provider = new TelemetryProvider();
    provider.setUuid(UUID.randomUUID());
    provider.setCustomerUUID(customer.getUuid());
    provider.setName("logs-" + provider.getUuid());
    provider.setConfig(otlp);
    provider.setTags(Map.of("ddtags", "cloud:aws,region:us-west-2"));
    provider.save();
    exportLogs(provider.getUuid(), sources);
  }

  private void exportLogs(UUID providerUuid, YbaLogSource... sources) {
    UniverseExporterConfig exporter = new UniverseExporterConfig();
    exporter.setExporterUuid(providerUuid);
    YbaLogsExportConfig logs = new YbaLogsExportConfig();
    logs.setSources(List.of(sources));
    logs.setExporters(List.of(exporter));
    YbaTelemetryConfig config = YbaTelemetryConfig.get();
    config.setLogsExportConfig(logs);
    config.save();
  }

  private AeonIntegration integration(String token) {
    Date now = new Date();
    AeonIntegration integration = new AeonIntegration();
    integration.setUuid(UUID.randomUUID());
    integration.setCustomerUUID(customer.getUuid());
    integration.setName("aeon-" + integration.getUuid());
    integration.setYbmUrl("https://cloud.example.com");
    integration.setIngestUrl("https://ingest.cloud.example.com");
    integration.setServiceKey("service-key");
    integration.setYbmAccountId(UUID.randomUUID());
    integration.setYbmProjectId(UUID.randomUUID());
    integration.setYbmIntegrationId(UUID.randomUUID());
    integration.setMetricsScrapeIntervalSec(15);
    integration.setCreateTime(now);
    integration.setUpdateTime(now);
    integration.setIngestKeys(
        new ArrayList<>(
            List.of(
                new AeonIngestKey()
                    .setId(UUID.randomUUID())
                    .setToken(token)
                    .setCreateTime(now)
                    .setExpiryTime(new Date(now.getTime() + 86_400_000L)))));
    integration.save();
    return integration;
  }

  private Universe vmUniverse(AeonIntegration integration) {
    Universe universe = ModelFactory.createUniverse("vm-" + UUID.randomUUID(), customer.getId());
    Universe.saveDetails(universe.getUniverseUUID(), ApiUtils.mockUniverseUpdater());
    return Universe.saveDetails(
        universe.getUniverseUUID(),
        u -> u.getUniverseDetails().setAeonIntegrationUuid(integration.getUuid()));
  }

  /** A K8s universe with two pods in ns-a, one with a dot in its name, and one in ns-b. */
  private Universe k8sUniverse(AeonIntegration integration) {
    Universe universe = ModelFactory.createUniverse("k8s-" + UUID.randomUUID(), customer.getId());
    Universe.saveDetails(universe.getUniverseUUID(), ApiUtils.mockUniverseUpdater());
    return Universe.saveDetails(
        universe.getUniverseUUID(),
        u -> {
          u.getUniverseDetails().setAeonIntegrationUuid(integration.getUuid());
          u.getUniverseDetails().getPrimaryCluster().userIntent.providerType =
              com.yugabyte.yw.commissioner.Common.CloudType.kubernetes;
          String[][] pods = {
            {"ns-a", "rel-yb-tserver-0"},
            {"ns-a", "rel.x-yb-master-0"},
            {"ns-b", "rel-yb-tserver-1"}
          };
          u.getUniverseDetails().nodeDetailsSet.clear();
          for (String[] pod : pods) {
            NodeDetails node = new NodeDetails();
            node.nodeName = pod[1];
            node.cloudInfo = new CloudSpecificInfo();
            node.cloudInfo.private_ip = pod[1] + ".svc";
            node.cloudInfo.kubernetesNamespace = pod[0];
            node.cloudInfo.kubernetesPodName = pod[1];
            u.getUniverseDetails().nodeDetailsSet.add(node);
          }
        });
  }

  private Map<String, Object> config() throws Exception {
    return new Yaml().load(Files.readString(dir.resolve("config.yml")));
  }

  @SuppressWarnings("unchecked")
  private static <T> T at(Object node, String... path) {
    Object current = node;
    for (String key : path) {
      current = ((Map<String, Object>) current).get(key);
    }
    return (T) current;
  }

  private List<JsonNode> targets(AeonIntegration integration) throws Exception {
    JsonNode json =
        Json.parse(Files.readString(dir.resolve("targets/" + integration.getUuid() + ".json")));
    return StreamSupport.stream(json.spliterator(), false).toList();
  }

  private static List<String> selectors(List<JsonNode> targets) {
    return targets.stream()
        .map(t -> t.get("labels").get("__param_match[]").asText())
        .collect(Collectors.toList());
  }

  @Test
  public void aPipelinePerIntegrationFederatesItsUniverses() throws Exception {
    Universe vm = vmUniverse(integration);

    sync.sync(false);

    String name = "aeon_" + integration.getUuid();
    Map<String, Object> config = config();
    Map<String, Object> scrape =
        ((List<Map<String, Object>>)
                at(config, "receivers", "prometheus/" + name, "config", "scrape_configs"))
            .get(0);
    assertEquals("/federate", scrape.get("metrics_path"));
    assertEquals("http", scrape.get("scheme"));
    assertEquals(true, scrape.get("honor_labels"));
    assertFalse(scrape.containsKey("basic_auth"));
    assertEquals(
        List.of(dir.resolve("targets/" + integration.getUuid() + ".json").toString()),
        at(((List<Object>) scrape.get("file_sd_configs")).get(0), "files"));
    assertEquals(
        "https://ingest.cloud.example.com" + AeonIntegrationService.METRICS_PATH,
        at(config, "exporters", "otlphttp/" + name, "metrics_endpoint"));
    assertEquals(
        "bearertokenauth/" + name,
        at(config, "exporters", "otlphttp/" + name, "auth", "authenticator"));
    assertEquals(
        dir.resolve("secrets/" + integration.getUuid() + ".token").toString(),
        at(config, "extensions", "bearertokenauth/" + name, "filename"));
    assertEquals(
        List.of("prometheus/" + name),
        at(config, "service", "pipelines", "metrics/" + name, "receivers"));
    List<Object> readers = at(config, "service", "telemetry", "metrics", "readers");
    Map<String, Object> telemetry = at(readers.get(0), "pull", "exporter", "prometheus");
    assertEquals("127.0.0.1", telemetry.get("host"));
    assertEquals(8890, telemetry.get("port"));
    assertExpected(1);
    assertEquals(
        OtelCollectorConfigGenerator.YBA_COLLECTOR_MEMORY_LIMIT_MIB,
        (int) at(config, "processors", "memory_limiter/" + name, "limit_mib"));

    Path token = dir.resolve("secrets/" + integration.getUuid() + ".token");
    assertEquals("ingest-token", Files.readString(token));
    assertEquals("rw-------", PosixFilePermissions.toString(Files.getPosixFilePermissions(token)));

    List<JsonNode> targets = targets(integration);
    assertEquals(1, targets.size());
    JsonNode target = targets.get(0);
    assertEquals("prometheus:9090", target.get("targets").get(0).asText());
    assertEquals("15s", target.get("labels").get("__scrape_interval__").asText());
    assertEquals("15s", target.get("labels").get("__scrape_timeout__").asText());
    assertEquals(
        vm.getUniverseUUID().toString(), target.get("labels").get("universe_uuid").asText());
    assertEquals(
        "{__name__=~\"ybp_.+|yb_node_.+\",__name__!=\"ybp_xcluster_table_status\","
            + "universe_uuid=\""
            + vm.getUniverseUUID()
            + "\"}",
        target.get("labels").get("__param_match[]").asText());
  }

  @Test
  public void k8sPodAndVolumeSeriesAreSelectedByNamespace() throws Exception {
    Universe k8s = k8sUniverse(integration);

    sync.sync(false);

    List<String> selectors = selectors(targets(integration));
    assertEquals(
        List.of(
            "{__name__=~\"ybp_.+|yb_node_.+\",__name__!=\"ybp_xcluster_table_status\","
                + "universe_uuid=\""
                + k8s.getUniverseUUID()
                + "\"}",
            "{__name__=~\"container_.+\",namespace=\"ns-a\","
                + "pod_name=~\"rel-yb-tserver-0|rel[.]x-yb-master-0\"}",
            "{__name__=~\"kubelet_volume_stats_.+\",namespace=\"ns-a\","
                + "persistentvolumeclaim=~\"(.+-)?datadir[0-9]+-(rel-yb-tserver-0|rel[.]x-yb-master-0)\"}",
            "{__name__=~\"container_.+\",namespace=\"ns-b\",pod_name=~\"rel-yb-tserver-1\"}",
            "{__name__=~\"kubelet_volume_stats_.+\",namespace=\"ns-b\","
                + "persistentvolumeclaim=~\"(.+-)?datadir[0-9]+-(rel-yb-tserver-1)\"}"),
        selectors);
  }

  @Test
  public void prometheusBasicAuthReadsItsPasswordFromAFile() throws Exception {
    vmUniverse(integration);
    runtimeConfigFactory.globalRuntimeConf().setValue(GlobalConfKeys.metricsAuth.getKey(), "true");
    runtimeConfigFactory
        .globalRuntimeConf()
        .setValue(GlobalConfKeys.metricsAuthUsername.getKey(), "prom-user");
    runtimeConfigFactory
        .globalRuntimeConf()
        .setValue(GlobalConfKeys.metricsAuthPassword.getKey(), "prom-password");
    when(metricUrlProvider.getMetricsInternalUrl()).thenReturn("https://yba.example.com:9091");

    sync.sync(false);

    Map<String, Object> scrape =
        ((List<Map<String, Object>>)
                at(
                    config(),
                    "receivers",
                    "prometheus/aeon_" + integration.getUuid(),
                    "config",
                    "scrape_configs"))
            .get(0);
    assertEquals("https", scrape.get("scheme"));
    assertEquals(true, at(scrape, "tls_config", "insecure_skip_verify"));
    assertEquals("prom-user", at(scrape, "basic_auth", "username"));
    Path password = dir.resolve("secrets/prometheus.password");
    assertEquals(password.toString(), at(scrape, "basic_auth", "password_file"));
    assertEquals("prom-password", Files.readString(password));
    assertEquals(
        "rw-------", PosixFilePermissions.toString(Files.getPosixFilePermissions(password)));
    // The password is in its file only.
    assertFalse(Files.readString(dir.resolve("config.yml")).contains("prom-password"));
    assertEquals(
        "yba.example.com:9091", targets(integration).get(0).get("targets").get(0).asText());
  }

  @Test
  public void aRotatedKeyReplacesTheTokenFileOnly() throws Exception {
    vmUniverse(integration);
    sync.sync(false);
    String configBefore = Files.readString(dir.resolve("config.yml"));

    integration
        .getIngestKeys()
        .add(
            new AeonIngestKey()
                .setId(UUID.randomUUID())
                .setToken("rotated-token")
                .setCreateTime(new Date())
                .setExpiryTime(new Date(System.currentTimeMillis() + 86_400_000L)));
    integration.save();
    sync.sync(false);

    assertEquals(
        "rotated-token",
        Files.readString(dir.resolve("secrets/" + integration.getUuid() + ".token")));
    assertEquals(configBefore, Files.readString(dir.resolve("config.yml")));
  }

  @Test
  public void integrationsWithoutUniversesOrKeysGetNoPipeline() throws Exception {
    vmUniverse(integration);
    integration("unused-integration-token");
    AeonIntegration deleting = integration("deleting-token");
    deleting.setState(AeonIntegration.State.DELETING);
    deleting.save();
    vmUniverse(deleting);
    AeonIntegration keyless = integration("keyless-token");
    keyless.getIngestKeys().clear();
    keyless.save();
    vmUniverse(keyless);

    sync.sync(false);

    Map<String, Object> receivers = at(config(), "receivers");
    assertEquals(
        List.of("prometheus/aeon_" + integration.getUuid()), List.copyOf(receivers.keySet()));
    try (var files = Files.list(dir.resolve("secrets"))) {
      assertEquals(
          List.of(integration.getUuid() + ".token"),
          files.map(f -> f.getFileName().toString()).toList());
    }
  }

  @Test
  public void aUniverseYbaCollectsNothingFromIsLeftOut() throws Exception {
    Universe vm = vmUniverse(integration);
    runtimeConfigFactory
        .forUniverse(vm)
        .setValue(UniverseConfKeys.metricsCollectionLevel.getKey(), "OFF");

    sync.sync(false);

    assertFalse(Files.exists(dir.resolve("config.yml")));
  }

  @Test
  public void nothingLeftToExportStopsTheCollectorAndRemovesItsFiles() throws Exception {
    Universe universe = vmUniverse(integration);
    sync.sync(false);
    assertTrue(Files.exists(dir.resolve("config.yml")));

    // Unregistered.
    Universe.saveDetails(
        universe.getUniverseUUID(), u -> u.getUniverseDetails().setAeonIntegrationUuid(null));
    sync.sync(false);

    assertFalse(Files.exists(dir.resolve("config.yml")));
    assertExpected(0);
    try (var files = Files.list(dir.resolve("targets"))) {
      assertEquals(0, files.count());
    }
    try (var files = Files.list(dir.resolve("secrets"))) {
      assertEquals(0, files.count());
    }
  }

  /**
   * The flag gates setting up connected mode, not serving what is registered: it cannot be turned
   * off while an integration exists (EnablePaOnlineModeValidator), and the sync does not read it.
   */
  @Test
  public void theConnectedModeFlagDoesNotStopTheExport() throws Exception {
    vmUniverse(integration);
    runtimeConfigFactory
        .forCustomer(customer)
        .setValue(CustomerConfKeys.enablePaOnlineMode.getKey(), "false");

    sync.sync(false);

    assertTrue(Files.exists(dir.resolve("config.yml")));
    assertExpected(1);
  }

  @Test
  public void anHaStandbyExportsNothing() throws Exception {
    vmUniverse(integration);
    sync.sync(false);

    sync.sync(true);

    assertFalse(Files.exists(dir.resolve("config.yml")));
    assertExpected(0);
  }

  @Test
  public void logsAreExportedWithoutAnyAeonIntegration() throws Exception {
    exportLogs("p'a$s", YbaLogSource.values());

    logsSync().sync(false);

    UUID provider =
        YbaTelemetryConfig.get().getLogsExportConfig().getExporters().get(0).getExporterUuid();
    String envName =
        "YB_OTEL_" + provider.toString().replace('-', '_').toUpperCase() + "_OTLP_PASSWORD";
    assertEquals(
        TestUtils.readResource("audit/yba_collector_logs_config.yml"),
        Files.readString(dir.resolve("config.yml"))
            .replace(dir.toString(), "/opt/yugabyte/data/otel-collector")
            .replace(envName, "PASSWORD_ENV")
            .replace(provider.toString(), "PROVIDER_UUID")
            .replace("host.name: " + Util.getYwHostnameOrIP(), "host.name: HOST"));
    Path env = dir.resolve("secrets/collector.env");
    assertEquals(envName + "='p'\\''a$s'\n", Files.readString(env));
    assertEquals("rw-------", PosixFilePermissions.toString(Files.getPosixFilePermissions(env)));
    assertExpected(1);
  }

  @Test
  public void onlyTheChosenLogsAreExported() throws Exception {
    exportLogs("s3cret", YbaLogSource.YBA_CTL);

    logsSync().sync(false);

    Set<String> receivers = keys(config(), "receivers");
    assertEquals(1, receivers.size());
    assertTrue(receivers.iterator().next().startsWith("filelog/yba-ctl_yba_logs_"));
  }

  @Test
  public void anHaStandbyExportsItsLogsButNoMetrics() throws Exception {
    vmUniverse(integration);
    exportLogs("s3cret", YbaLogSource.YBA);
    logsSync().sync(false);
    assertEquals(2, keys(config(), "service", "pipelines").size());

    logsSync().sync(true);

    Set<String> pipelines = keys(config(), "service", "pipelines");
    assertEquals(1, pipelines.size());
    assertTrue(pipelines.iterator().next().startsWith("logs/yba_logs_"));
  }

  @Test
  public void turningLogExportOffStopsTheCollector() throws Exception {
    exportLogs("s3cret", YbaLogSource.YBA);
    logsSync().sync(false);

    YbaTelemetryConfig config = YbaTelemetryConfig.get();
    config.setLogsExportConfig(null);
    config.save();
    logsSync().sync(false);

    assertFalse(Files.exists(dir.resolve("config.yml")));
    assertFalse(Files.exists(dir.resolve("secrets/collector.env")));
    assertExpected(0);
  }

  @Test
  public void aDeletedProviderDoesNotStopTheOtherExports() throws Exception {
    vmUniverse(integration);
    exportLogs(UUID.randomUUID(), YbaLogSource.YBA);

    logsSync().sync(false);

    assertEquals(
        Set.of("metrics/aeon_" + integration.getUuid()), keys(config(), "service", "pipelines"));
  }

  @Test
  public void withoutLogFilesNoLogsAreExported() {
    exportLogs("s3cret", YbaLogSource.values());

    sync.sync(false);

    assertFalse(Files.exists(dir.resolve("config.yml")));
    assertExpected(0);
  }

  @Test
  public void withoutAConfigDirNothingIsWritten() {
    vmUniverse(integration);
    exportLogs("s3cret", YbaLogSource.values());

    sync("").sync(false);

    assertFalse(Files.exists(dir));
    // A YBA run from source has no collector next to it: the alert must not fire.
    assertExpected(0);
  }

  private static Set<String> keys(Object node, String... path) {
    Map<String, Object> map = at(node, path);
    return map.keySet();
  }

  private void assertExpected(double value) {
    AssertHelper.assertMetricValue(
        app.injector().instanceOf(MetricService.class),
        MetricKey.builder()
            .customerUuid(customer.getUuid())
            .name(PlatformMetrics.YBA_OTEL_COLLECTOR_EXPECTED_UP.getMetricName())
            .sourceUuid(customer.getUuid())
            .build(),
        value);
  }

  @Test
  public void anUnchangedFileIsNotRewritten() throws Exception {
    Path file = folder.newFile("file").toPath();

    assertTrue(YbaOtelCollectorSync.writeIfChanged(file, "a", false));
    assertFalse(YbaOtelCollectorSync.writeIfChanged(file, "a", false));
    assertTrue(YbaOtelCollectorSync.writeIfChanged(file, "b", false));
    assertEquals("b", Files.readString(file));
  }
}
