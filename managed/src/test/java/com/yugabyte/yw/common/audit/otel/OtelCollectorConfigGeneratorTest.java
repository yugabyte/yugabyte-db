// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.audit.otel;

import static org.hamcrest.MatcherAssert.assertThat;
import static org.hamcrest.Matchers.containsString;
import static org.hamcrest.Matchers.equalTo;
import static org.hamcrest.Matchers.hasItem;
import static org.hamcrest.Matchers.not;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNotNull;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyInt;
import static org.mockito.ArgumentMatchers.contains;
import static org.mockito.Mockito.doAnswer;
import static org.mockito.Mockito.doNothing;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.when;

import com.google.common.collect.ImmutableList;
import com.google.common.collect.ImmutableMap;
import com.google.common.collect.ImmutableSet;
import com.yugabyte.yw.cloud.PublicCloudConstants.Architecture;
import com.yugabyte.yw.commissioner.tasks.UniverseTaskBase.ServerType;
import com.yugabyte.yw.commissioner.tasks.params.NodeTaskParams;
import com.yugabyte.yw.commissioner.tasks.payload.NodeAgentRpcPayload;
import com.yugabyte.yw.commissioner.tasks.subtasks.ManageOtelCollector;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.NodeAgentClient;
import com.yugabyte.yw.common.NodeManager;
import com.yugabyte.yw.common.RedactingService;
import com.yugabyte.yw.common.RedactingService.RedactionTarget;
import com.yugabyte.yw.common.TestUtils;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.export.TelemetryConfig;
import com.yugabyte.yw.common.utils.Pair;
import com.yugabyte.yw.common.yaml.SkipNullRepresenter;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.models.AeonIntegration;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.NodeAgent;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.TelemetryProvider;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.Universe.UniverseUpdater;
import com.yugabyte.yw.models.helpers.DeviceInfo;
import com.yugabyte.yw.models.helpers.MetricCollectionLevel;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.aeon.AeonIngestKey;
import com.yugabyte.yw.models.helpers.exporters.audit.AuditLogConfig;
import com.yugabyte.yw.models.helpers.exporters.audit.UniverseLogsExporterConfig;
import com.yugabyte.yw.models.helpers.exporters.audit.YCQLAuditConfig;
import com.yugabyte.yw.models.helpers.exporters.audit.YSQLAuditConfig;
import com.yugabyte.yw.models.helpers.exporters.metrics.MetricsExportConfig;
import com.yugabyte.yw.models.helpers.exporters.metrics.ScrapeConfigTargetType;
import com.yugabyte.yw.models.helpers.exporters.metrics.UniverseMetricsExporterConfig;
import com.yugabyte.yw.models.helpers.exporters.query.QueryLogConfig;
import com.yugabyte.yw.models.helpers.exporters.query.UniverseQueryLogsExporterConfig;
import com.yugabyte.yw.models.helpers.exporters.query.YSQLQueryLogConfig;
import com.yugabyte.yw.models.helpers.exporters.server.ControllerLogConfig;
import com.yugabyte.yw.models.helpers.exporters.server.MasterLogConfig;
import com.yugabyte.yw.models.helpers.exporters.server.NodeAgentLogConfig;
import com.yugabyte.yw.models.helpers.exporters.server.ServerLogLevel;
import com.yugabyte.yw.models.helpers.exporters.server.TServerLogConfig;
import com.yugabyte.yw.models.helpers.exporters.server.UniverseServerLogsExporterConfig;
import com.yugabyte.yw.models.helpers.exporters.server.YnpLogConfig;
import com.yugabyte.yw.models.helpers.exporters.server.YsqlConnMgrLogConfig;
import com.yugabyte.yw.models.helpers.telemetry.*;
import com.yugabyte.yw.models.helpers.telemetry.AuthCredentials.AuthType;
import com.yugabyte.yw.models.helpers.telemetry.TelemetryProviderConfig;
import com.yugabyte.yw.nodeagent.InstallOtelCollectorInput;
import java.io.BufferedWriter;
import java.io.File;
import java.io.FileWriter;
import java.io.IOException;
import java.nio.charset.Charset;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Paths;
import java.util.ArrayList;
import java.util.Base64;
import java.util.Date;
import java.util.EnumSet;
import java.util.HashMap;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.UUID;
import java.util.regex.Matcher;
import java.util.regex.Pattern;
import org.apache.commons.io.FileUtils;
import org.apache.commons.lang3.StringUtils;
import org.junit.After;
import org.junit.Before;
import org.junit.Test;
import org.yaml.snakeyaml.Yaml;
import play.libs.Json;

public class OtelCollectorConfigGeneratorTest extends FakeDBApplication {

  private static String OTEL_COL_TMP_PATH = "/tmp/otel/";

  private OtelCollectorConfigGenerator generator;
  private Customer customer;
  private Provider provider;
  private Universe universe;
  private NodeTaskParams nodeTaskParams;

  @Before
  public void setUp() {
    new File(OTEL_COL_TMP_PATH).mkdir();
    generator = app.injector().instanceOf(OtelCollectorConfigGenerator.class);

    // Configure mockTelemetryProviderService with proper behavior
    doNothing().when(mockTelemetryProviderService).validateBean(any());

    // Configure save to return the input provider (like a real save would)
    when(mockTelemetryProviderService.save(any(TelemetryProvider.class)))
        .thenAnswer(invocation -> invocation.getArgument(0));

    customer = ModelFactory.testCustomer();
    provider = ModelFactory.awsProvider(customer);
    universe =
        ModelFactory.createUniverse(
            "test-universe", UUID.fromString("00000000-0000-0000-0000-000000000000"));
    universe = ModelFactory.addNodesToUniverse(universe.getUniverseUUID(), 1);
    // update the node name and set ports
    universe =
        Universe.saveDetails(
            universe.getUniverseUUID(),
            new UniverseUpdater() {
              @Override
              public void run(Universe universe) {
                UniverseDefinitionTaskParams params = universe.getUniverseDetails();
                for (NodeDetails node : params.nodeDetailsSet) {
                  node.nodeName = "test-node";
                  node.isMaster = true;
                  node.masterHttpPort = 7000;
                  node.tserverHttpPort = 9000;
                  node.ysqlServerHttpPort = 13000;
                  node.yqlServerHttpPort = 12000;
                  node.nodeExporterPort = 9300;
                  node.otelCollectorMetricsPort = 8889;
                  node.cloudInfo.region = "";
                  node.cloudInfo.az = "";
                  node.azUuid = null;
                }
                universe.setUniverseDetails(params);
              }
            },
            false);
    // create nodeTaskParams
    nodeTaskParams = new NodeTaskParams();
    nodeTaskParams.setUniverseUUID(universe.getUniverseUUID());
    nodeTaskParams.nodeName = "test-node";
  }

  @After
  public void tearDown() throws IOException {
    File file = new File(OTEL_COL_TMP_PATH);
    FileUtils.deleteDirectory(file);
  }

  // Helper method to create and save a TelemetryProvider
  private TelemetryProvider createTelemetryProvider(
      UUID uuid, String name, Map<String, String> tags, TelemetryProviderConfig config) {
    TelemetryProvider telemetryProvider = new TelemetryProvider();
    telemetryProvider.setUuid(uuid);
    telemetryProvider.setCustomerUUID(customer.getUuid());
    telemetryProvider.setName(name);
    telemetryProvider.setTags(tags);
    telemetryProvider.setConfig(config);
    mockTelemetryProviderService.save(telemetryProvider);

    // Mock getOrBadRequest to return this provider when requested by UUID
    when(mockTelemetryProviderService.getOrBadRequest(uuid)).thenReturn(telemetryProvider);

    return telemetryProvider;
  }

  // Helper method to create AuditLogConfig with YSQL configuration
  private AuditLogConfig createAuditLogConfigWithYSQL(
      UUID exporterUuid, Map<String, String> additionalTags) {
    AuditLogConfig auditLogConfig = new AuditLogConfig();
    YSQLAuditConfig ysqlAuditConfig = new YSQLAuditConfig();
    ysqlAuditConfig.setEnabled(true);
    auditLogConfig.setYsqlAuditConfig(ysqlAuditConfig);

    UniverseLogsExporterConfig logsExporterConfig = new UniverseLogsExporterConfig();
    logsExporterConfig.setExporterUuid(exporterUuid);
    logsExporterConfig.setAdditionalTags(additionalTags);
    auditLogConfig.setUniverseLogsExporterConfig(ImmutableList.of(logsExporterConfig));

    return auditLogConfig;
  }

  // Helper method to create AuditLogConfig with YCQL configuration
  private AuditLogConfig createAuditLogConfigWithYCQL(
      UUID exporterUuid,
      Map<String, String> additionalTags,
      YCQLAuditConfig.YCQLAuditLogLevel logLevel) {
    AuditLogConfig auditLogConfig = new AuditLogConfig();
    YCQLAuditConfig ycqlAuditConfig = new YCQLAuditConfig();
    ycqlAuditConfig.setEnabled(true);
    ycqlAuditConfig.setLogLevel(logLevel);
    auditLogConfig.setYcqlAuditConfig(ycqlAuditConfig);

    UniverseLogsExporterConfig logsExporterConfig = new UniverseLogsExporterConfig();
    logsExporterConfig.setExporterUuid(exporterUuid);
    logsExporterConfig.setAdditionalTags(additionalTags);
    auditLogConfig.setUniverseLogsExporterConfig(ImmutableList.of(logsExporterConfig));

    return auditLogConfig;
  }

  // Helper method to create QueryLogConfig with YSQL configuration
  private QueryLogConfig createQueryLogConfig(
      UUID exporterUuid,
      Map<String, String> additionalTags,
      YSQLQueryLogConfig.YSQLLogStatement logStatement,
      YSQLQueryLogConfig.YSQlLogMinErrorStatement logMinErrorStatement,
      YSQLQueryLogConfig.YSQLLogErrorVerbosity logErrorVerbosity,
      boolean logDuration,
      boolean debugPrintPlan,
      boolean logConnections,
      boolean logDisconnections,
      int logMinDurationStatement) {
    QueryLogConfig queryLogConfig = new QueryLogConfig();
    YSQLQueryLogConfig ysqlQueryLogConfig = new YSQLQueryLogConfig();
    ysqlQueryLogConfig.setEnabled(true);
    ysqlQueryLogConfig.setLogStatement(logStatement);
    ysqlQueryLogConfig.setLogMinErrorStatement(logMinErrorStatement);
    ysqlQueryLogConfig.setLogErrorVerbosity(logErrorVerbosity);
    ysqlQueryLogConfig.setLogDuration(logDuration);
    ysqlQueryLogConfig.setDebugPrintPlan(debugPrintPlan);
    ysqlQueryLogConfig.setLogConnections(logConnections);
    ysqlQueryLogConfig.setLogDisconnections(logDisconnections);
    ysqlQueryLogConfig.setLogMinDurationStatement(logMinDurationStatement);
    queryLogConfig.setYsqlQueryLogConfig(ysqlQueryLogConfig);

    UniverseQueryLogsExporterConfig logsExporterConfig = new UniverseQueryLogsExporterConfig();
    logsExporterConfig.setExporterUuid(exporterUuid);
    logsExporterConfig.setAdditionalTags(additionalTags);
    queryLogConfig.setUniverseLogsExporterConfig(ImmutableList.of(logsExporterConfig));

    return queryLogConfig;
  }

  // Helper method to create MetricsExportConfig
  private MetricsExportConfig createMetricsExportConfig(
      UUID exporterUuid,
      Map<String, String> additionalTags,
      int scrapeIntervalSeconds,
      int scrapeTimeoutSeconds,
      MetricCollectionLevel collectionLevel) {
    MetricsExportConfig metricsExportConfig = new MetricsExportConfig();
    metricsExportConfig.setScrapeIntervalSeconds(scrapeIntervalSeconds);
    metricsExportConfig.setScrapeTimeoutSeconds(scrapeTimeoutSeconds);
    metricsExportConfig.setCollectionLevel(collectionLevel);

    UniverseMetricsExporterConfig metricsExporterConfig = new UniverseMetricsExporterConfig();
    metricsExporterConfig.setExporterUuid(exporterUuid);
    metricsExporterConfig.setAdditionalTags(additionalTags);
    metricsExportConfig.setUniverseMetricsExporterConfig(ImmutableList.of(metricsExporterConfig));

    return metricsExportConfig;
  }

  // Helper method to create MasterLogConfig with a single exporter.
  private MasterLogConfig createMasterLogConfig(
      UUID exporterUuid, Map<String, String> additionalTags) {
    MasterLogConfig masterLogConfig = new MasterLogConfig();
    UniverseServerLogsExporterConfig exporter = new UniverseServerLogsExporterConfig();
    exporter.setExporterUuid(exporterUuid);
    exporter.setAdditionalTags(additionalTags);
    masterLogConfig.setUniverseLogsExporterConfig(ImmutableList.of(exporter));
    return masterLogConfig;
  }

  // Asserts master-log routing: the filelog/master receiver is generated, feeds only the master
  // pipeline, and never leaks into the audit pipeline (the bucketing the registry refactor fixed).
  @Test
  public void masterLogReceiverRoutedToOwnPipelineNotAudit() throws IOException {
    AWSCloudWatchConfig awsConfig = new AWSCloudWatchConfig();
    awsConfig.setType(ProviderType.AWS_CLOUDWATCH);
    awsConfig.setEndpoint("endpoint");
    awsConfig.setAccessKey("access_key");
    awsConfig.setSecretKey("secret_key");
    awsConfig.setLogGroup("logGroup");
    awsConfig.setLogStream("logStream");
    awsConfig.setRegion("us-west2");

    // Distinct exporters so audit and master get distinct pipeline keys.
    UUID auditExporterUuid = new UUID(0, 1);
    UUID masterExporterUuid = new UUID(0, 2);
    createTelemetryProvider(auditExporterUuid, "audit-dest", ImmutableMap.of(), awsConfig);
    createTelemetryProvider(masterExporterUuid, "master-dest", ImmutableMap.of(), awsConfig);

    AuditLogConfig auditLogConfig =
        createAuditLogConfigWithYSQL(auditExporterUuid, ImmutableMap.of());
    MasterLogConfig masterLogConfig = createMasterLogConfig(masterExporterUuid, ImmutableMap.of());

    File file = new File(OTEL_COL_TMP_PATH + "config.yml");
    file.createNewFile();
    generator.generateConfigFile(
        nodeTaskParams,
        provider,
        null,
        TelemetryConfig.builder()
            .auditLogConfig(auditLogConfig)
            .masterLogConfig(masterLogConfig)
            .build(),
        "%t | %u%d : ",
        file.toPath(),
        NodeManager.getOtelColMetricsPort(nodeTaskParams),
        null,
        true);

    // The generator dumps typed beans, so SnakeYAML emits "!!<ClassName>" tags. Strip them to
    // parse the structure as a plain map (a default Yaml().load rejects global tags).
    String contents =
        FileUtils.readFileToString(file, Charset.defaultCharset()).replaceAll("!!\\S+", "");
    Map<String, Object> root = new Yaml().load(contents);

    @SuppressWarnings("unchecked")
    Map<String, Object> receivers = (Map<String, Object>) root.get("receivers");
    assertTrue("filelog/master receiver missing", receivers.containsKey("filelog/master"));
    assertTrue("filelog/ysql receiver missing", receivers.containsKey("filelog/ysql"));

    @SuppressWarnings("unchecked")
    Map<String, Object> pipelines =
        (Map<String, Object>) ((Map<String, Object>) root.get("service")).get("pipelines");

    // Audit pipeline is keyed by the bare exporter UUID; master by master_logs_<uuid>.
    @SuppressWarnings("unchecked")
    List<String> auditReceivers =
        (List<String>)
            ((Map<String, Object>) pipelines.get("logs/" + auditExporterUuid)).get("receivers");
    assertThat(auditReceivers, hasItem("filelog/ysql"));
    assertThat(auditReceivers, not(hasItem("filelog/master")));

    @SuppressWarnings("unchecked")
    List<String> masterReceivers =
        (List<String>)
            ((Map<String, Object>) pipelines.get("logs/master_logs_" + masterExporterUuid))
                .get("receivers");
    assertThat(masterReceivers, hasItem("filelog/master"));
    assertThat(masterReceivers, not(hasItem("filelog/ysql")));
  }

  // Asserts the customer-configurable knobs on MasterLogConfig translate into filelog/master
  // operators: the noise-sampling drop_ratio is honored (and the noise filter is dropped entirely
  // at 0.0), and minLevel injects a drop-below-severity filter (INFO = keep all = no such filter).
  @Test
  public void masterLogConfigurableFiltersApplied() throws IOException {
    UUID masterExporterUuid = new UUID(0, 2);
    createTelemetryProvider(masterExporterUuid, "master-dest", ImmutableMap.of(), awsCloudWatch());

    // Defaults: minLevel INFO -> no min-level filter; noise drop_ratio 0.99.
    List<Map<String, Object>> defaults =
        masterReceiverOperators(createMasterLogConfig(masterExporterUuid, ImmutableMap.of()));
    assertNull(
        "INFO minLevel must not add a severity filter",
        findFilterByExprContains(defaults, "attributes.log_level =="));
    assertEquals(
        0.99, dropRatio(findFilterByExprContains(defaults, "Found uninitialized path")), 0.0);

    // minLevel ERROR + noise 0.5: noise filter uses 0.5, min-level filter drops I and W (not E/F).
    MasterLogConfig tuned = createMasterLogConfig(masterExporterUuid, ImmutableMap.of());
    tuned.setMinLevel(ServerLogLevel.ERROR);
    tuned.setNoiseSampleDropRatio(0.5);
    List<Map<String, Object>> tunedOps = masterReceiverOperators(tuned);
    assertEquals(
        0.5, dropRatio(findFilterByExprContains(tunedOps, "Found uninitialized path")), 0.0);
    Map<String, Object> minLevelFilter =
        findFilterByExprContains(tunedOps, "attributes.log_level ==");
    assertNotNull("ERROR minLevel must add a severity filter", minLevelFilter);
    String expr = (String) minLevelFilter.get("expr");
    assertThat(expr, containsString("attributes.log_level == \"I\""));
    assertThat(expr, containsString("attributes.log_level == \"W\""));
    assertThat(expr, not(containsString("attributes.log_level == \"E\"")));
    assertThat(expr, not(containsString("attributes.log_level == \"F\"")));
    assertEquals("severity filter must drop all matches", 1.0, dropRatio(minLevelFilter), 0.0);

    // noise 0.0: the noise filter is omitted entirely; redaction filter still present.
    MasterLogConfig noNoise = createMasterLogConfig(masterExporterUuid, ImmutableMap.of());
    noNoise.setNoiseSampleDropRatio(0.0);
    List<Map<String, Object>> noNoiseOps = masterReceiverOperators(noNoise);
    assertNull(
        "noiseSampleDropRatio 0.0 must omit the noise filter",
        findFilterByExprContains(noNoiseOps, "Found uninitialized path"));
    assertNotNull(
        "redaction filter must always be present",
        findFilterByExprContains(noNoiseOps, "Writing version edit"));
  }

  private AWSCloudWatchConfig awsCloudWatch() {
    AWSCloudWatchConfig awsConfig = new AWSCloudWatchConfig();
    awsConfig.setType(ProviderType.AWS_CLOUDWATCH);
    awsConfig.setEndpoint("endpoint");
    awsConfig.setAccessKey("access_key");
    awsConfig.setSecretKey("secret_key");
    awsConfig.setLogGroup("logGroup");
    awsConfig.setLogStream("logStream");
    awsConfig.setRegion("us-west2");
    return awsConfig;
  }

  // Generate a config for a master-only TelemetryConfig and return the filelog/master operators.
  @SuppressWarnings("unchecked")
  private List<Map<String, Object>> masterReceiverOperators(MasterLogConfig masterLogConfig)
      throws IOException {
    File file = new File(OTEL_COL_TMP_PATH + "config.yml");
    file.createNewFile();
    generator.generateConfigFile(
        nodeTaskParams,
        provider,
        null,
        TelemetryConfig.builder().masterLogConfig(masterLogConfig).build(),
        "%t | %u%d : ",
        file.toPath(),
        NodeManager.getOtelColMetricsPort(nodeTaskParams),
        null,
        true);
    String contents =
        FileUtils.readFileToString(file, Charset.defaultCharset()).replaceAll("!!\\S+", "");
    Map<String, Object> root = new Yaml().load(contents);
    Map<String, Object> receivers = (Map<String, Object>) root.get("receivers");
    Map<String, Object> masterReceiver = (Map<String, Object>) receivers.get("filelog/master");
    return (List<Map<String, Object>>) masterReceiver.get("operators");
  }

  // Helper method to create TServerLogConfig with a single exporter.
  private TServerLogConfig createTserverLogConfig(
      UUID exporterUuid, Map<String, String> additionalTags) {
    TServerLogConfig tserverLogConfig = new TServerLogConfig();
    UniverseServerLogsExporterConfig exporter = new UniverseServerLogsExporterConfig();
    exporter.setExporterUuid(exporterUuid);
    exporter.setAdditionalTags(additionalTags);
    tserverLogConfig.setUniverseLogsExporterConfig(ImmutableList.of(exporter));
    return tserverLogConfig;
  }

  // Generate a config for a tserver-only TelemetryConfig and return the filelog/tserver operators.
  @SuppressWarnings("unchecked")
  private List<Map<String, Object>> tserverReceiverOperators(TServerLogConfig tserverLogConfig)
      throws IOException {
    File file = new File(OTEL_COL_TMP_PATH + "config.yml");
    file.createNewFile();
    generator.generateConfigFile(
        nodeTaskParams,
        provider,
        null,
        TelemetryConfig.builder().tserverLogConfig(tserverLogConfig).build(),
        "%t | %u%d : ",
        file.toPath(),
        NodeManager.getOtelColMetricsPort(nodeTaskParams),
        null,
        true);
    String contents =
        FileUtils.readFileToString(file, Charset.defaultCharset()).replaceAll("!!\\S+", "");
    Map<String, Object> root = new Yaml().load(contents);
    Map<String, Object> receivers = (Map<String, Object>) root.get("receivers");
    Map<String, Object> tserverReceiver = (Map<String, Object>) receivers.get("filelog/tserver");
    return (List<Map<String, Object>>) tserverReceiver.get("operators");
  }

  // Asserts tserver-log routing: the filelog/tserver receiver feeds only the tserver pipeline and
  // never leaks into the audit pipeline.
  @Test
  public void tserverLogReceiverRoutedToOwnPipelineNotAudit() throws IOException {
    UUID auditExporterUuid = new UUID(0, 1);
    UUID tserverExporterUuid = new UUID(0, 2);
    createTelemetryProvider(auditExporterUuid, "audit-dest", ImmutableMap.of(), awsCloudWatch());
    createTelemetryProvider(
        tserverExporterUuid, "tserver-dest", ImmutableMap.of(), awsCloudWatch());

    AuditLogConfig auditLogConfig =
        createAuditLogConfigWithYSQL(auditExporterUuid, ImmutableMap.of());
    TServerLogConfig tserverLogConfig =
        createTserverLogConfig(tserverExporterUuid, ImmutableMap.of());

    File file = new File(OTEL_COL_TMP_PATH + "config.yml");
    file.createNewFile();
    generator.generateConfigFile(
        nodeTaskParams,
        provider,
        null,
        TelemetryConfig.builder()
            .auditLogConfig(auditLogConfig)
            .tserverLogConfig(tserverLogConfig)
            .build(),
        "%t | %u%d : ",
        file.toPath(),
        NodeManager.getOtelColMetricsPort(nodeTaskParams),
        null,
        true);

    String contents =
        FileUtils.readFileToString(file, Charset.defaultCharset()).replaceAll("!!\\S+", "");
    Map<String, Object> root = new Yaml().load(contents);

    @SuppressWarnings("unchecked")
    Map<String, Object> receivers = (Map<String, Object>) root.get("receivers");
    assertTrue("filelog/tserver receiver missing", receivers.containsKey("filelog/tserver"));
    assertTrue("filelog/ysql receiver missing", receivers.containsKey("filelog/ysql"));

    @SuppressWarnings("unchecked")
    Map<String, Object> pipelines =
        (Map<String, Object>) ((Map<String, Object>) root.get("service")).get("pipelines");

    @SuppressWarnings("unchecked")
    List<String> auditReceivers =
        (List<String>)
            ((Map<String, Object>) pipelines.get("logs/" + auditExporterUuid)).get("receivers");
    assertThat(auditReceivers, hasItem("filelog/ysql"));
    assertThat(auditReceivers, not(hasItem("filelog/tserver")));

    @SuppressWarnings("unchecked")
    List<String> tserverReceivers =
        (List<String>)
            ((Map<String, Object>) pipelines.get("logs/tserver_logs_" + tserverExporterUuid))
                .get("receivers");
    assertThat(tserverReceivers, hasItem("filelog/tserver"));
    assertThat(tserverReceivers, not(hasItem("filelog/ysql")));
  }

  // Asserts the tserver knobs: default minLevel WARNING drops INFO; INFO keeps all (no severity
  // filter); both hardcoded noise tiers (0.999, 0.75) are present; redaction includes DETAIL.
  @Test
  public void tserverLogConfigurableFiltersApplied() throws IOException {
    UUID tserverExporterUuid = new UUID(0, 2);
    createTelemetryProvider(
        tserverExporterUuid, "tserver-dest", ImmutableMap.of(), awsCloudWatch());

    // Defaults: minLevel WARNING -> severity filter drops "I" only. Both noise tiers present.
    List<Map<String, Object>> defaults =
        tserverReceiverOperators(createTserverLogConfig(tserverExporterUuid, ImmutableMap.of()));
    Map<String, Object> defaultMinLevel =
        findFilterByExprContains(defaults, "attributes.log_level ==");
    assertNotNull("WARNING minLevel must add a severity filter", defaultMinLevel);
    String defaultExpr = (String) defaultMinLevel.get("expr");
    assertThat(defaultExpr, containsString("attributes.log_level == \"I\""));
    assertThat(defaultExpr, not(containsString("attributes.log_level == \"W\"")));
    assertEquals(1.0, dropRatio(defaultMinLevel), 0.0);
    assertEquals(
        0.999,
        dropRatio(findFilterByExprContains(defaults, "Time spent Fsync log took a long time")),
        0.0);
    assertEquals(
        0.75,
        dropRatio(
            findFilterByExprContains(defaults, "Increasing compaction threads because we have")),
        0.0);
    assertNotNull(
        "tserver redaction must include DETAIL:", findFilterByExprContains(defaults, "DETAIL:"));

    // minLevel INFO -> keep all, no severity filter (noise tiers still present).
    TServerLogConfig keepAll = createTserverLogConfig(tserverExporterUuid, ImmutableMap.of());
    keepAll.setMinLevel(ServerLogLevel.INFO);
    List<Map<String, Object>> keepAllOps = tserverReceiverOperators(keepAll);
    assertNull(
        "INFO minLevel must not add a severity filter",
        findFilterByExprContains(keepAllOps, "attributes.log_level =="));
    assertNotNull(
        "noise tiers must remain when INFO is kept",
        findFilterByExprContains(keepAllOps, "Time spent Fsync log took a long time"));

    // minLevel ERROR -> severity filter drops I and W (not E/F).
    TServerLogConfig errorOnly = createTserverLogConfig(tserverExporterUuid, ImmutableMap.of());
    errorOnly.setMinLevel(ServerLogLevel.ERROR);
    Map<String, Object> errorFilter =
        findFilterByExprContains(tserverReceiverOperators(errorOnly), "attributes.log_level ==");
    assertNotNull(errorFilter);
    String errorExpr = (String) errorFilter.get("expr");
    assertThat(errorExpr, containsString("attributes.log_level == \"I\""));
    assertThat(errorExpr, containsString("attributes.log_level == \"W\""));
    assertThat(errorExpr, not(containsString("attributes.log_level == \"E\"")));
  }

  // First filter operator whose expr contains the needle, or null if none.
  private Map<String, Object> findFilterByExprContains(
      List<Map<String, Object>> operators, String needle) {
    for (Map<String, Object> op : operators) {
      if ("filter".equals(op.get("type"))) {
        Object expr = op.get("expr");
        if (expr != null && expr.toString().contains(needle)) {
          return op;
        }
      }
    }
    return null;
  }

  private double dropRatio(Map<String, Object> filterOperator) {
    return ((Number) filterOperator.get("drop_ratio")).doubleValue();
  }

  // Helper method to generate config file and assert result

  @Test
  public void generateOtelColConfigDropsLegacyAttributesWhenFlagIsOff() {
    mutableConfigFactory
        .forUniverse(universe)
        .setValue("yb.universe.telemetry.emit_legacy_export_attributes", "false");

    DataDogConfig config = new DataDogConfig();
    config.setType(ProviderType.DATA_DOG);
    config.setSite("ddsite");
    config.setApiKey("apikey");
    TelemetryProvider telemetryProvider =
        createTelemetryProvider(new UUID(0, 0), "DataDog", ImmutableMap.of(), config);
    when(mockTelemetryProviderService.getOrBadRequest(telemetryProvider.getUuid()))
        .thenReturn(telemetryProvider);

    MetricsExportConfig metricsExportConfig =
        createMetricsExportConfig(
            telemetryProvider.getUuid(), ImmutableMap.of(), 15, 10, MetricCollectionLevel.NORMAL);

    String result = generateConfig(null, null, metricsExportConfig);

    for (ExportLabel label : ExportLabel.values()) {
      // node_identifier is onprem-only and this universe is on AWS.
      if (label != ExportLabel.NODE_IDENTIFIER) {
        assertThat(result, containsString("key: " + label.getAttributeName()));
      }
      if (label.getLegacyAttributeName() != null) {
        assertThat(result, not(containsString("key: " + label.getLegacyAttributeName())));
      }
    }
  }

  @Test
  public void generateOtelColConfigEmitsBothSetsByDefault() {
    DataDogConfig config = new DataDogConfig();
    config.setType(ProviderType.DATA_DOG);
    config.setSite("ddsite");
    config.setApiKey("apikey");
    TelemetryProvider telemetryProvider =
        createTelemetryProvider(new UUID(0, 0), "DataDog", ImmutableMap.of(), config);
    when(mockTelemetryProviderService.getOrBadRequest(telemetryProvider.getUuid()))
        .thenReturn(telemetryProvider);

    MetricsExportConfig metricsExportConfig =
        createMetricsExportConfig(
            telemetryProvider.getUuid(), ImmutableMap.of(), 15, 10, MetricCollectionLevel.NORMAL);

    String result = generateConfig(null, null, metricsExportConfig);

    for (ExportLabel label : ExportLabel.values()) {
      // node_identifier is onprem-only and this universe is on AWS.
      if (label != ExportLabel.NODE_IDENTIFIER) {
        assertThat(result, containsString("key: " + label.getAttributeName()));
      }
      if (label.getLegacyAttributeName() != null) {
        assertThat(result, containsString("key: " + label.getLegacyAttributeName()));
      }
    }
  }

  // PLAT-21847: a YSQL-only node must not get a cql_export scrape target, even though the
  // default scrapeConfigTargets requests every target.
  @Test
  public void generateOtelColConfigMetricsSkipsCqlTargetOnYsqlOnlyNode() {
    universe =
        Universe.saveDetails(
            universe.getUniverseUUID(),
            u -> u.getUniverseDetails().nodeDetailsSet.forEach(n -> n.isYqlServer = false),
            false);

    DataDogConfig config = new DataDogConfig();
    config.setType(ProviderType.DATA_DOG);
    config.setSite("ddsite");
    config.setApiKey("apikey");
    TelemetryProvider telemetryProvider =
        createTelemetryProvider(new UUID(0, 0), "DataDog", ImmutableMap.of(), config);

    MetricsExportConfig metricsExportConfig =
        createMetricsExportConfig(
            telemetryProvider.getUuid(), ImmutableMap.of(), 15, 10, MetricCollectionLevel.NORMAL);

    String result = generateConfig(null, null, metricsExportConfig);

    assertThat(result, containsString("export_type: ysql_export"));
    assertThat(result, not(containsString("export_type: cql_export")));
    assertThat(result, not(containsString("127.0.0.1:12000")));
  }

  @Test
  public void yugabyteScrapeTargetsFilteredByNodeServers() {
    Set<ScrapeConfigTargetType> all = EnumSet.allOf(ScrapeConfigTargetType.class);

    // A master and tserver with both APIs keeps every target.
    NodeDetails tserver = new NodeDetails();
    tserver.isMaster = true;
    assertEquals(all, OtelCollectorConfigGenerator.getYugabyteScrapeTargetsForNode(tserver, all));

    // YCQL-only tserver drops YSQL.
    NodeDetails ycqlOnly = new NodeDetails();
    ycqlOnly.isMaster = true;
    ycqlOnly.isYsqlServer = false;
    Set<ScrapeConfigTargetType> ycqlTargets =
        OtelCollectorConfigGenerator.getYugabyteScrapeTargetsForNode(ycqlOnly, all);
    assertFalse(ycqlTargets.contains(ScrapeConfigTargetType.YSQL_EXPORT));
    assertTrue(ycqlTargets.contains(ScrapeConfigTargetType.CQL_EXPORT));

    // A dedicated master runs no tserver, so it drops TSERVER, YSQL and CQL, but keeps MASTER
    // and the non-yugabyte targets.
    NodeDetails dedicatedMaster = new NodeDetails();
    dedicatedMaster.isMaster = true;
    dedicatedMaster.isTserver = false;
    dedicatedMaster.dedicatedTo = ServerType.MASTER;
    assertEquals(
        EnumSet.complementOf(
            EnumSet.of(
                ScrapeConfigTargetType.TSERVER_EXPORT,
                ScrapeConfigTargetType.YSQL_EXPORT,
                ScrapeConfigTargetType.CQL_EXPORT)),
        OtelCollectorConfigGenerator.getYugabyteScrapeTargetsForNode(dedicatedMaster, all));

    // A removed or stopped node has isTserver=false stored while add/start node writes its
    // collector config. It must keep the tserver targets, because the tserver starts after.
    NodeDetails beingReAdded = new NodeDetails();
    beingReAdded.isMaster = true;
    beingReAdded.isTserver = false;
    assertEquals(
        all, OtelCollectorConfigGenerator.getYugabyteScrapeTargetsForNode(beingReAdded, all));

    // A tserver-only node drops MASTER_EXPORT.
    NodeDetails tserverOnly = new NodeDetails();
    tserverOnly.dedicatedTo = ServerType.TSERVER;
    assertEquals(
        EnumSet.complementOf(EnumSet.of(ScrapeConfigTargetType.MASTER_EXPORT)),
        OtelCollectorConfigGenerator.getYugabyteScrapeTargetsForNode(tserverOnly, all));
  }

  // PLAT-23125: a tserver-only node must not get a master_export scrape target.
  @Test
  public void generateOtelColConfigMetricsSkipsMasterTargetOnTserverOnlyNode() {
    universe =
        Universe.saveDetails(
            universe.getUniverseUUID(),
            u -> u.getUniverseDetails().nodeDetailsSet.forEach(n -> n.isMaster = false),
            false);

    DataDogConfig config = new DataDogConfig();
    config.setType(ProviderType.DATA_DOG);
    config.setSite("ddsite");
    config.setApiKey("apikey");
    TelemetryProvider telemetryProvider =
        createTelemetryProvider(new UUID(0, 0), "DataDog", ImmutableMap.of(), config);

    MetricsExportConfig metricsExportConfig =
        createMetricsExportConfig(
            telemetryProvider.getUuid(), ImmutableMap.of(), 15, 10, MetricCollectionLevel.NORMAL);

    String result = generateConfig(null, null, metricsExportConfig);

    assertThat(result, containsString("export_type: tserver_export"));
    assertThat(result, not(containsString("export_type: master_export")));
    assertThat(result, not(containsString("127.0.0.1:7000")));
  }

  // A receiver with no scrape jobs is invalid, so when the node runs none of the requested
  // servers the unfiltered yugabyte job stays.
  @Test
  public void generateOtelColConfigMetricsKeepsYugabyteJobWhenNoTargetApplies() {
    universe =
        Universe.saveDetails(
            universe.getUniverseUUID(),
            u -> u.getUniverseDetails().nodeDetailsSet.forEach(n -> n.isMaster = false),
            false);

    DataDogConfig config = new DataDogConfig();
    config.setType(ProviderType.DATA_DOG);
    config.setSite("ddsite");
    config.setApiKey("apikey");
    TelemetryProvider telemetryProvider =
        createTelemetryProvider(new UUID(0, 0), "DataDog", ImmutableMap.of(), config);
    MetricsExportConfig metricsExportConfig =
        createMetricsExportConfig(
            telemetryProvider.getUuid(), ImmutableMap.of(), 15, 10, MetricCollectionLevel.NORMAL);
    metricsExportConfig.setScrapeConfigTargets(EnumSet.of(ScrapeConfigTargetType.MASTER_EXPORT));

    String result = generateConfig(null, null, metricsExportConfig);

    assertThat(result, containsString("export_type: master_export"));
  }

  // PLAT-24303: showHelp=false must reach every yugabyte target.
  @Test
  public void generateOtelColConfigMetricsShowHelpFalse() {
    DataDogConfig config = new DataDogConfig();
    config.setType(ProviderType.DATA_DOG);
    config.setSite("ddsite");
    config.setApiKey("apikey");
    TelemetryProvider telemetryProvider =
        createTelemetryProvider(new UUID(0, 0), "DataDog", ImmutableMap.of(), config);
    MetricsExportConfig metricsExportConfig =
        createMetricsExportConfig(
            telemetryProvider.getUuid(), ImmutableMap.of(), 15, 10, MetricCollectionLevel.NORMAL);
    metricsExportConfig.setShowHelp(false);

    String result = generateConfig(null, null, metricsExportConfig);

    // master, tserver, ysql and cql targets.
    assertEquals(4, StringUtils.countMatches(result, "__param_show_help: 'false'"));
    assertThat(result, not(containsString("__param_show_help: 'true'")));
  }

  private String generateConfig(
      AuditLogConfig auditLogConfig,
      QueryLogConfig queryLogConfig,
      MetricsExportConfig metricsExportConfig) {
    try {
      File file = new File(OTEL_COL_TMP_PATH + "config.yml");
      file.createNewFile();
      generator.generateConfigFile(
          nodeTaskParams,
          provider,
          null,
          TelemetryConfig.of(auditLogConfig, queryLogConfig, metricsExportConfig),
          "%t | %u%d : ",
          file.toPath(),
          NodeManager.getOtelColMetricsPort(nodeTaskParams),
          null,
          true);
      return FileUtils.readFileToString(file, Charset.defaultCharset());
    } catch (IOException e) {
      throw new RuntimeException(e);
    }
  }

  private void generateAndAssertConfig(
      AuditLogConfig auditLogConfig,
      QueryLogConfig queryLogConfig,
      MetricsExportConfig metricsExportConfig,
      String expectedResource) {
    try {
      File file = new File(OTEL_COL_TMP_PATH + "config.yml");
      file.createNewFile();
      generator.generateConfigFile(
          nodeTaskParams,
          provider,
          null,
          TelemetryConfig.of(auditLogConfig, queryLogConfig, metricsExportConfig),
          "%t | %u%d : ",
          file.toPath(),
          NodeManager.getOtelColMetricsPort(nodeTaskParams),
          null,
          true);

      String result = FileUtils.readFileToString(file, Charset.defaultCharset());
      String expected = TestUtils.readResource(expectedResource);
      assertThat(result, equalTo(expected));
    } catch (IOException e) {
      throw new RuntimeException(e);
    }
  }

  // Golden-file assertion for an arbitrary TelemetryConfig (e.g. master logs, which the of(...)
  // helper above does not cover).
  private void generateAndAssertConfig(TelemetryConfig telemetryConfig, String expectedResource) {
    try {
      File file = new File(OTEL_COL_TMP_PATH + "config.yml");
      file.createNewFile();
      generator.generateConfigFile(
          nodeTaskParams,
          provider,
          null,
          telemetryConfig,
          "%t | %u%d : ",
          file.toPath(),
          NodeManager.getOtelColMetricsPort(nodeTaskParams),
          null,
          true);

      String result = FileUtils.readFileToString(file, Charset.defaultCharset());
      String expected = TestUtils.readResource(expectedResource);
      assertThat(result, equalTo(expected));
    } catch (IOException e) {
      throw new RuntimeException(e);
    }
  }

  @Test
  public void generateOtelColConfigMasterLogsPlusDatadog() {
    DataDogConfig config = new DataDogConfig();
    config.setType(ProviderType.DATA_DOG);
    config.setSite("ddsite");
    config.setApiKey("apikey");

    TelemetryProvider telemetryProvider =
        createTelemetryProvider(new UUID(0, 0), "DD", ImmutableMap.of("tag", "value"), config);

    MasterLogConfig masterLogConfig =
        createMasterLogConfig(
            telemetryProvider.getUuid(), ImmutableMap.of("additionalTag", "otherValue"));

    generateAndAssertConfig(
        TelemetryConfig.builder().masterLogConfig(masterLogConfig).build(),
        "audit/dd_master_log_config.yml");
  }

  @Test
  public void generateOtelColConfigTserverLogsPlusDatadog() {
    DataDogConfig config = new DataDogConfig();
    config.setType(ProviderType.DATA_DOG);
    config.setSite("ddsite");
    config.setApiKey("apikey");

    TelemetryProvider telemetryProvider =
        createTelemetryProvider(new UUID(0, 0), "DD", ImmutableMap.of("tag", "value"), config);

    TServerLogConfig tserverLogConfig =
        createTserverLogConfig(
            telemetryProvider.getUuid(), ImmutableMap.of("additionalTag", "otherValue"));

    generateAndAssertConfig(
        TelemetryConfig.builder().tserverLogConfig(tserverLogConfig).build(),
        "audit/dd_tserver_log_config.yml");
  }

  // --- Internal-only diagnostic log sources (conn-mgr, node-agent, YNP, YB-Controller). ---

  private UniverseServerLogsExporterConfig singleServerExporter(
      UUID exporterUuid, Map<String, String> additionalTags) {
    UniverseServerLogsExporterConfig exporter = new UniverseServerLogsExporterConfig();
    exporter.setExporterUuid(exporterUuid);
    exporter.setAdditionalTags(additionalTags);
    return exporter;
  }

  private TelemetryProvider datadogProvider() {
    DataDogConfig config = new DataDogConfig();
    config.setType(ProviderType.DATA_DOG);
    config.setSite("ddsite");
    config.setApiKey("apikey");
    return createTelemetryProvider(new UUID(0, 0), "DD", ImmutableMap.of("tag", "value"), config);
  }

  @Test
  public void generateOtelColConfigYsqlConnMgrLogsPlusDatadog() {
    TelemetryProvider tp = datadogProvider();
    YsqlConnMgrLogConfig cfg = new YsqlConnMgrLogConfig();
    cfg.setUniverseLogsExporterConfig(
        ImmutableList.of(
            singleServerExporter(tp.getUuid(), ImmutableMap.of("additionalTag", "otherValue"))));
    generateAndAssertConfig(
        TelemetryConfig.builder().ysqlConnMgrLogConfig(cfg).build(),
        "audit/dd_ysql_conn_mgr_log_config.yml");
  }

  @Test
  public void generateOtelColConfigNodeAgentLogsPlusDatadog() {
    TelemetryProvider tp = datadogProvider();
    NodeAgentLogConfig cfg = new NodeAgentLogConfig();
    cfg.setUniverseLogsExporterConfig(
        ImmutableList.of(
            singleServerExporter(tp.getUuid(), ImmutableMap.of("additionalTag", "otherValue"))));
    generateAndAssertConfig(
        TelemetryConfig.builder().nodeAgentLogConfig(cfg).build(),
        "audit/dd_node_agent_log_config.yml");
  }

  @Test
  public void generateOtelColConfigYnpLogsPlusDatadog() {
    TelemetryProvider tp = datadogProvider();
    YnpLogConfig cfg = new YnpLogConfig();
    cfg.setUniverseLogsExporterConfig(
        ImmutableList.of(
            singleServerExporter(tp.getUuid(), ImmutableMap.of("additionalTag", "otherValue"))));
    generateAndAssertConfig(
        TelemetryConfig.builder().ynpLogConfig(cfg).build(), "audit/dd_ynp_log_config.yml");
  }

  @Test
  public void generateOtelColConfigControllerLogsPlusDatadog() {
    TelemetryProvider tp = datadogProvider();
    ControllerLogConfig cfg = new ControllerLogConfig();
    cfg.setUniverseLogsExporterConfig(
        ImmutableList.of(
            singleServerExporter(tp.getUuid(), ImmutableMap.of("additionalTag", "otherValue"))));
    generateAndAssertConfig(
        TelemetryConfig.builder().controllerLogConfig(cfg).build(),
        "audit/dd_controller_log_config.yml");
  }

  // conn-mgr + YB-Controller are pod-local on K8s (yb-tserver pod); assert they render receivers on
  // the K8s mount paths with their own pipelines.
  @Test
  public void getOtelColConfigK8sYsqlConnMgrAndController() {
    TelemetryProvider tp = datadogProvider();
    YsqlConnMgrLogConfig connMgr = new YsqlConnMgrLogConfig();
    connMgr.setUniverseLogsExporterConfig(
        ImmutableList.of(singleServerExporter(tp.getUuid(), ImmutableMap.of())));
    ControllerLogConfig controller = new ControllerLogConfig();
    controller.setUniverseLogsExporterConfig(
        ImmutableList.of(singleServerExporter(tp.getUuid(), ImmutableMap.of())));

    OtelCollectorConfigGenerator.K8sOtelConfig result =
        generator.getOtelColConfigK8s(
            provider,
            universe,
            TelemetryConfig.builder()
                .ysqlConnMgrLogConfig(connMgr)
                .controllerLogConfig(controller)
                .build(),
            null,
            "%m [%p] ");

    assertTrue("config should be enabled", result.isEnabled());
    String config = result.getConfig();
    // Receivers rendered on the K8s pod mount paths.
    assertThat(config, containsString("filelog/ysql_conn_mgr"));
    assertThat(config, containsString("/mnt/disk0/yb-data/tserver/logs/ysql-conn-mgr-*"));
    assertThat(config, containsString("filelog/controller"));
    assertThat(
        config, containsString("/mnt/disk0/ybc-data/controller/logs/yb-controller-server.INFO"));
    // Each gets its own pipeline keyed by export-type prefix + exporter UUID.
    assertThat(config, containsString("logs/ysql_conn_mgr_logs_" + tp.getUuid()));
    assertThat(config, containsString("logs/controller_logs_" + tp.getUuid()));
    assertThat(config, not(containsString("!!com.yugabyte")));
  }

  // node-agent and YNP are node-only: getOtelColConfigK8s must not render them even if configured.
  @Test
  public void getOtelColConfigK8sSkipsNodeAgentAndYnp() {
    TelemetryProvider tp = datadogProvider();
    NodeAgentLogConfig nodeAgent = new NodeAgentLogConfig();
    nodeAgent.setUniverseLogsExporterConfig(
        ImmutableList.of(singleServerExporter(tp.getUuid(), ImmutableMap.of())));
    YnpLogConfig ynp = new YnpLogConfig();
    ynp.setUniverseLogsExporterConfig(
        ImmutableList.of(singleServerExporter(tp.getUuid(), ImmutableMap.of())));

    OtelCollectorConfigGenerator.K8sOtelConfig result =
        generator.getOtelColConfigK8s(
            provider,
            universe,
            TelemetryConfig.builder().nodeAgentLogConfig(nodeAgent).ynpLogConfig(ynp).build(),
            null,
            "%m [%p] ");

    // No pod-local source enabled -> nothing to render on K8s.
    assertFalse("node-agent/YNP must not enable a K8s collector", result.isEnabled());
    assertThat(result.getConfig(), not(containsString("filelog/node_agent")));
    assertThat(result.getConfig(), not(containsString("filelog/ynp")));
  }

  @Test
  public void generateOtelColConfigYsqlPlusLoki() {
    LokiConfig config = new LokiConfig();
    config.setType(ProviderType.LOKI);
    config.setEndpoint("http://loki:3100");
    config.setAuthType(AuthType.NoAuth);

    TelemetryProvider telemetryProvider =
        createTelemetryProvider(new UUID(0, 0), "Loki", ImmutableMap.of("tag", "value"), config);

    AuditLogConfig auditLogConfig =
        createAuditLogConfigWithYSQL(
            telemetryProvider.getUuid(), ImmutableMap.of("additionalTag", "otherValue"));

    generateAndAssertConfig(auditLogConfig, null, null, "audit/loki_config.yml");
  }

  @Test
  public void generateOtelColConfigYsqlQueryLogPlusLoki() {
    LokiConfig config = new LokiConfig();
    config.setType(ProviderType.LOKI);
    config.setEndpoint("http://loki:3100");
    config.setAuthType(AuthType.NoAuth);

    TelemetryProvider telemetryProvider =
        createTelemetryProvider(new UUID(0, 0), "Loki", ImmutableMap.of("tag", "value"), config);

    QueryLogConfig queryLogConfig =
        createQueryLogConfig(
            telemetryProvider.getUuid(),
            ImmutableMap.of("additionalTag", "otherValue"),
            YSQLQueryLogConfig.YSQLLogStatement.ALL,
            YSQLQueryLogConfig.YSQlLogMinErrorStatement.ERROR,
            YSQLQueryLogConfig.YSQLLogErrorVerbosity.VERBOSE,
            true,
            true,
            true,
            true,
            1000);

    generateAndAssertConfig(null, queryLogConfig, null, "audit/loki_query_log_config.yml");
  }

  @Test
  public void generateOtelColConfigYsqlPlusOTLP() {
    OTLPConfig config = new OTLPConfig();
    config.setType(ProviderType.OTLP);
    config.setEndpoint("http://otlp:3100");
    config.setAuthType(AuthType.BasicAuth);

    AuthCredentials.BasicAuthCredentials authCredentials =
        new AuthCredentials.BasicAuthCredentials();
    authCredentials.setUsername("username");
    authCredentials.setPassword("password");
    config.setBasicAuth(authCredentials);

    Map<String, String> headers = new HashMap<>();
    headers.put("header1", "value1");
    headers.put("header2", "value2");
    config.setHeaders(headers);

    TelemetryProvider telemetryProvider =
        createTelemetryProvider(new UUID(0, 0), "OTLP", ImmutableMap.of("tag", "value"), config);

    AuditLogConfig auditLogConfig =
        createAuditLogConfigWithYSQL(
            telemetryProvider.getUuid(), ImmutableMap.of("additionalTag", "otherValue"));

    generateAndAssertConfig(auditLogConfig, null, null, "audit/otlp_config.yml");
  }

  @Test
  public void generateOtelColConfigYsqlQueryLogPlusOTLP() {
    OTLPConfig config = new OTLPConfig();
    config.setType(ProviderType.OTLP);
    config.setEndpoint("http://otlp:3100");
    config.setAuthType(AuthType.NoAuth);
    config.setTimeoutSeconds(10);

    TelemetryProvider telemetryProvider =
        createTelemetryProvider(new UUID(0, 0), "OTLP", ImmutableMap.of("tag", "value"), config);

    QueryLogConfig queryLogConfig =
        createQueryLogConfig(
            telemetryProvider.getUuid(),
            ImmutableMap.of("additionalTag", "otherValue"),
            YSQLQueryLogConfig.YSQLLogStatement.ALL,
            YSQLQueryLogConfig.YSQlLogMinErrorStatement.ERROR,
            YSQLQueryLogConfig.YSQLLogErrorVerbosity.VERBOSE,
            true,
            true,
            true,
            true,
            1000);

    generateAndAssertConfig(null, queryLogConfig, null, "audit/otlp_query_log_config.yml");
  }

  @Test
  public void generateOtelColConfigYsqlPlusDatadog() {
    DataDogConfig config = new DataDogConfig();
    config.setType(ProviderType.DATA_DOG);
    config.setSite("ddsite");
    config.setApiKey("apikey");

    TelemetryProvider telemetryProvider =
        createTelemetryProvider(new UUID(0, 0), "DD", ImmutableMap.of("tag", "value"), config);

    AuditLogConfig auditLogConfig =
        createAuditLogConfigWithYSQL(
            telemetryProvider.getUuid(), ImmutableMap.of("additionalTag", "otherValue"));

    generateAndAssertConfig(auditLogConfig, null, null, "audit/dd_config.yml");
  }

  @Test
  public void generateOtelColConfigAuditAndQueryLogPlusAWS() {
    AWSCloudWatchConfig awsConfig = new AWSCloudWatchConfig();
    awsConfig.setType(ProviderType.AWS_CLOUDWATCH);
    awsConfig.setEndpoint("endpoint");
    awsConfig.setAccessKey("access_key");
    awsConfig.setSecretKey("secret_key");
    awsConfig.setLogGroup("logGroup");
    awsConfig.setLogStream("logStream");
    awsConfig.setRegion("us-west2");

    TelemetryProvider awsTelemetryProvider =
        createTelemetryProvider(new UUID(0, 0), "AWS", ImmutableMap.of("tag", "value"), awsConfig);

    // Create audit log config
    AuditLogConfig auditLogConfig =
        createAuditLogConfigWithYSQL(
            awsTelemetryProvider.getUuid(), ImmutableMap.of("additionalTag", "auditValue"));

    // Create query log config
    QueryLogConfig queryLogConfig =
        createQueryLogConfig(
            awsTelemetryProvider.getUuid(),
            ImmutableMap.of("additionalTag", "queryValue"),
            YSQLQueryLogConfig.YSQLLogStatement.MOD,
            YSQLQueryLogConfig.YSQlLogMinErrorStatement.ERROR,
            YSQLQueryLogConfig.YSQLLogErrorVerbosity.TERSE,
            true,
            false,
            true,
            false,
            500);

    generateAndAssertConfig(
        auditLogConfig, queryLogConfig, null, "audit/aws_audit_and_query_log_config.yml");
  }

  @Test
  public void generateOtelColConfigAuditAndQueryLogPlusS3() {
    S3Config s3Config = new S3Config();
    s3Config.setType(ProviderType.S3);
    s3Config.setBucket("bucket");
    s3Config.setAccessKey("access_key");
    s3Config.setSecretKey("secret_key");
    s3Config.setRegion("us-west2");

    TelemetryProvider s3TelemetryProvider =
        createTelemetryProvider(new UUID(0, 0), "S3", ImmutableMap.of("tag", "value"), s3Config);

    // Create audit log config
    AuditLogConfig auditLogConfig =
        createAuditLogConfigWithYSQL(
            s3TelemetryProvider.getUuid(), ImmutableMap.of("additionalTag", "auditValue"));

    // Create query log config
    QueryLogConfig queryLogConfig =
        createQueryLogConfig(
            s3TelemetryProvider.getUuid(),
            ImmutableMap.of("additionalTag", "queryValue"),
            YSQLQueryLogConfig.YSQLLogStatement.MOD,
            YSQLQueryLogConfig.YSQlLogMinErrorStatement.ERROR,
            YSQLQueryLogConfig.YSQLLogErrorVerbosity.TERSE,
            true,
            false,
            true,
            false,
            500);

    generateAndAssertConfig(
        auditLogConfig, queryLogConfig, null, "audit/s3_audit_and_query_log_config.yml");
  }

  @Test
  public void generateOtelColConfigAuditLogPlusS3WithUniverseNodePrefix() {
    S3Config s3Config = new S3Config();
    s3Config.setType(ProviderType.S3);
    s3Config.setBucket("bucket");
    s3Config.setAccessKey("access_key");
    s3Config.setSecretKey("secret_key");
    s3Config.setRegion("us-west2");
    s3Config.setIncludeUniverseAndNodeInPrefix(true);

    TelemetryProvider s3TelemetryProvider =
        createTelemetryProvider(new UUID(0, 0), "S3", ImmutableMap.of("tag", "value"), s3Config);

    // Create audit log config
    AuditLogConfig auditLogConfig =
        createAuditLogConfigWithYSQL(
            s3TelemetryProvider.getUuid(), ImmutableMap.of("additionalTag", "auditValue"));

    generateAndAssertConfig(
        auditLogConfig, null, null, "audit/s3_audit_with_universe_node_prefix_config.yml");
  }

  @Test
  public void generateOtelColConfigYsqlQueryLogPlusDatadog() {
    DataDogConfig config = new DataDogConfig();
    config.setType(ProviderType.DATA_DOG);
    config.setSite("ddsite");
    config.setApiKey("apikey");

    TelemetryProvider telemetryProvider =
        createTelemetryProvider(new UUID(0, 0), "DD", ImmutableMap.of("tag", "value"), config);

    QueryLogConfig queryLogConfig =
        createQueryLogConfig(
            telemetryProvider.getUuid(),
            ImmutableMap.of("additionalTag", "otherValue"),
            YSQLQueryLogConfig.YSQLLogStatement.DDL,
            YSQLQueryLogConfig.YSQlLogMinErrorStatement.ERROR,
            YSQLQueryLogConfig.YSQLLogErrorVerbosity.DEFAULT,
            false,
            false,
            false,
            false,
            -1);

    generateAndAssertConfig(null, queryLogConfig, null, "audit/dd_query_log_config.yml");
  }

  @Test
  public void generateOtelColConfigYcqlPlusSplunk() {
    SplunkConfig config = new SplunkConfig();
    config.setType(ProviderType.SPLUNK);
    config.setEndpoint("endpoint");
    config.setIndex("index");
    config.setSource("source");
    config.setToken("apitoken");
    config.setSourceType("some_type");

    TelemetryProvider telemetryProvider =
        createTelemetryProvider(new UUID(0, 0), "Splunk", ImmutableMap.of("tag", "value"), config);

    AuditLogConfig auditLogConfig =
        createAuditLogConfigWithYCQL(
            telemetryProvider.getUuid(),
            ImmutableMap.of("additionalTag", "otherValue"),
            YCQLAuditConfig.YCQLAuditLogLevel.WARNING);

    generateAndAssertConfig(auditLogConfig, null, null, "audit/splunk_config.yml");
  }

  @Test
  public void generateOtelColConfigYsqlQueryLogPlusSplunk() {
    SplunkConfig config = new SplunkConfig();
    config.setType(ProviderType.SPLUNK);
    config.setEndpoint("endpoint");
    config.setIndex("index");
    config.setSource("source");
    config.setToken("apitoken");
    config.setSourceType("some_type");

    TelemetryProvider telemetryProvider =
        createTelemetryProvider(new UUID(0, 0), "Splunk", ImmutableMap.of("tag", "value"), config);

    QueryLogConfig queryLogConfig =
        createQueryLogConfig(
            telemetryProvider.getUuid(),
            ImmutableMap.of("additionalTag", "otherValue"),
            YSQLQueryLogConfig.YSQLLogStatement.MOD,
            YSQLQueryLogConfig.YSQlLogMinErrorStatement.ERROR,
            YSQLQueryLogConfig.YSQLLogErrorVerbosity.TERSE,
            true,
            false,
            true,
            false,
            500);

    generateAndAssertConfig(null, queryLogConfig, null, "audit/splunk_query_log_config.yml");
  }

  @Test
  public void generateMultiConfig() {
    AWSCloudWatchConfig awsConfig = new AWSCloudWatchConfig();
    awsConfig.setType(ProviderType.AWS_CLOUDWATCH);
    awsConfig.setEndpoint("endpoint");
    awsConfig.setAccessKey("access_key");
    awsConfig.setSecretKey("secret_key");
    awsConfig.setLogGroup("logGroup");
    awsConfig.setLogStream("logStream");
    awsConfig.setRegion("us-west2");

    TelemetryProvider awsTelemetryProvider =
        createTelemetryProvider(new UUID(0, 0), "AWS", ImmutableMap.of("tag", "value"), awsConfig);

    GCPCloudMonitoringConfig gcpConfig = new GCPCloudMonitoringConfig();
    gcpConfig.setType(ProviderType.GCP_CLOUD_MONITORING);
    gcpConfig.setProject("project");
    gcpConfig.setCredentials(Json.parse("{\"creds\": \"some_creds\"}"));

    TelemetryProvider gcpTelemetryProvider =
        createTelemetryProvider(
            UUID.fromString("11111111-1111-1111-1111-111111111111"),
            "GCP",
            ImmutableMap.of("tag", "value1"),
            gcpConfig);

    // Create audit log config with both YCQL and YSQL, and multiple exporters
    AuditLogConfig auditLogConfig = new AuditLogConfig();
    YCQLAuditConfig ycqlAuditConfig = new YCQLAuditConfig();
    ycqlAuditConfig.setEnabled(true);
    ycqlAuditConfig.setLogLevel(YCQLAuditConfig.YCQLAuditLogLevel.WARNING);
    auditLogConfig.setYcqlAuditConfig(ycqlAuditConfig);

    YSQLAuditConfig ysqlAuditConfig = new YSQLAuditConfig();
    ysqlAuditConfig.setEnabled(true);
    auditLogConfig.setYsqlAuditConfig(ysqlAuditConfig);

    UniverseLogsExporterConfig logsExporterConfigAws = new UniverseLogsExporterConfig();
    logsExporterConfigAws.setExporterUuid(awsTelemetryProvider.getUuid());
    logsExporterConfigAws.setAdditionalTags(ImmutableMap.of("additionalTag", "otherValue"));

    UniverseLogsExporterConfig logsExporterConfigGcp = new UniverseLogsExporterConfig();
    logsExporterConfigGcp.setExporterUuid(gcpTelemetryProvider.getUuid());
    logsExporterConfigGcp.setAdditionalTags(ImmutableMap.of("additionalTag", "yetAnotherValue"));

    auditLogConfig.setUniverseLogsExporterConfig(
        ImmutableList.of(logsExporterConfigAws, logsExporterConfigGcp));

    generateAndAssertConfig(auditLogConfig, null, null, "audit/multi_config.yml");
  }

  @Test
  public void generateOtelColConfigYsqlQueryLogPlusAWS() {
    AWSCloudWatchConfig awsConfig = new AWSCloudWatchConfig();
    awsConfig.setType(ProviderType.AWS_CLOUDWATCH);
    awsConfig.setEndpoint("endpoint");
    awsConfig.setAccessKey("access_key");
    awsConfig.setSecretKey("secret_key");
    awsConfig.setLogGroup("logGroup");
    awsConfig.setLogStream("logStream");
    awsConfig.setRegion("us-west2");

    TelemetryProvider awsTelemetryProvider =
        createTelemetryProvider(new UUID(0, 0), "AWS", ImmutableMap.of("tag", "value"), awsConfig);

    QueryLogConfig queryLogConfig =
        createQueryLogConfig(
            awsTelemetryProvider.getUuid(),
            ImmutableMap.of("additionalTag", "queryValue"),
            YSQLQueryLogConfig.YSQLLogStatement.ALL,
            YSQLQueryLogConfig.YSQlLogMinErrorStatement.ERROR,
            YSQLQueryLogConfig.YSQLLogErrorVerbosity.VERBOSE,
            true,
            true,
            true,
            true,
            100);

    generateAndAssertConfig(null, queryLogConfig, null, "audit/aws_query_log_config.yml");
  }

  // Charts below the passthrough version read exporters and secretEnv as separate values.
  @Test
  @SuppressWarnings("unchecked")
  public void generateOtelHelmValuesDataDogUsesSecretEnv() {
    DataDogConfig config = new DataDogConfig();
    config.setType(ProviderType.DATA_DOG);
    config.setSite("ddsite");
    config.setApiKey("apikey123");
    TelemetryProvider dd = createTelemetryProvider(new UUID(0, 1), "dd", ImmutableMap.of(), config);

    Map<String, Object> overrides =
        generator.getOtelHelmValues(
            createAuditLogConfigWithYSQL(dd.getUuid(), ImmutableMap.of()), "%m [%p] ");

    String exporters = new Yaml().dump(overrides.get("exporters"));
    assertFalse(exporters.contains("apikey123"));
    List<Map<String, String>> secretEnv = (List<Map<String, String>>) overrides.get("secretEnv");
    assertEquals(1, secretEnv.size());
    assertThat(exporters, containsString("${env:" + secretEnv.get(0).get("envName") + "}"));
    assertEquals(
        "apikey123",
        new String(
            Base64.getDecoder().decode(secretEnv.get(0).get("envValue")), StandardCharsets.UTF_8));
  }

  @Test
  public void generateOtelHelmValuesYsqlPlusAWS() {
    AWSCloudWatchConfig awsConfig = new AWSCloudWatchConfig();
    awsConfig.setType(ProviderType.AWS_CLOUDWATCH);
    awsConfig.setEndpoint("endpoint");
    awsConfig.setAccessKey("access_key");
    awsConfig.setSecretKey("secret_key");
    awsConfig.setLogGroup("logGroup");
    awsConfig.setLogStream("logStream");
    awsConfig.setRegion("us-west2");

    TelemetryProvider awsTelemetryProvider =
        createTelemetryProvider(new UUID(0, 0), "AWS", ImmutableMap.of("tag", "value"), awsConfig);

    AuditLogConfig auditLogConfig =
        createAuditLogConfigWithYSQL(awsTelemetryProvider.getUuid(), ImmutableMap.of());

    String logLinePrefix = "%m [%p] ";

    try {
      Map<String, Object> overrides = generator.getOtelHelmValues(auditLogConfig, logLinePrefix);
      Yaml yaml = new Yaml(new SkipNullRepresenter());
      File file = new File(OTEL_COL_TMP_PATH + "k8_config.yml");
      file.createNewFile();
      try (BufferedWriter bw = new BufferedWriter(new FileWriter(file)); ) {
        yaml.dump(overrides, bw);
      }
      String result = FileUtils.readFileToString(file, Charset.defaultCharset());

      String expected = TestUtils.readResource("audit/k8s_helm_values.yml");
      assertThat(result, equalTo(expected));
    } catch (IOException e) {
      throw new RuntimeException(e);
    }
  }

  // PLAT-21847 on K8s: drop the YSQL/CQL targets when the universe does not run that API. The
  // target intent wins over the persisted universe, because ConfigureDBApisKubernetes stores the
  // new API flags only after the helm upgrade that renders this config.
  @Test
  public void getOtelColConfigK8sMetricsGatesApiTargetsOnIntent() {
    DataDogConfig config = new DataDogConfig();
    config.setType(ProviderType.DATA_DOG);
    config.setSite("ddsite");
    config.setApiKey("apikey");
    TelemetryProvider telemetryProvider =
        createTelemetryProvider(new UUID(0, 0), "DataDog", ImmutableMap.of(), config);
    TelemetryConfig telemetryConfig =
        TelemetryConfig.builder()
            .metricsExportConfig(
                createMetricsExportConfig(
                    telemetryProvider.getUuid(),
                    ImmutableMap.of(),
                    15,
                    10,
                    MetricCollectionLevel.NORMAL))
            .build();

    UniverseDefinitionTaskParams.UserIntent ysqlOnly =
        new UniverseDefinitionTaskParams.UserIntent();
    ysqlOnly.enableYSQL = true;
    ysqlOnly.enableYCQL = false;
    String ysqlOnlyConfig =
        generator
            .getOtelColConfigK8s(
                provider, universe, telemetryConfig, null, "%m [%p] ", ysqlOnly, null)
            .getConfig();
    assertThat(ysqlOnlyConfig, containsString("export_type: ysql_export"));
    assertThat(ysqlOnlyConfig, not(containsString("export_type: cql_export")));

    UniverseDefinitionTaskParams.UserIntent ycqlOnly =
        new UniverseDefinitionTaskParams.UserIntent();
    ycqlOnly.enableYSQL = false;
    ycqlOnly.enableYCQL = true;
    String ycqlOnlyConfig =
        generator
            .getOtelColConfigK8s(
                provider, universe, telemetryConfig, null, "%m [%p] ", ycqlOnly, null)
            .getConfig();
    assertThat(ycqlOnlyConfig, containsString("export_type: cql_export"));
    assertThat(ycqlOnlyConfig, not(containsString("export_type: ysql_export")));
    // Master and tserver pods share this config, so both server targets stay.
    assertThat(ycqlOnlyConfig, containsString("export_type: master_export"));
    assertThat(ycqlOnlyConfig, containsString("export_type: tserver_export"));
  }

  // A helm release with no master pods (read replica, or an AZ with no masters) must not scrape
  // the master port: every pod in it would fail that scrape on each interval.
  @Test
  public void getOtelColConfigK8sMetricsDropsMasterTargetWithoutMasterPods() {
    DataDogConfig config = new DataDogConfig();
    config.setType(ProviderType.DATA_DOG);
    config.setSite("ddsite");
    config.setApiKey("apikey");
    TelemetryProvider telemetryProvider =
        createTelemetryProvider(new UUID(0, 0), "DataDog", ImmutableMap.of(), config);
    TelemetryConfig telemetryConfig =
        TelemetryConfig.builder()
            .metricsExportConfig(
                createMetricsExportConfig(
                    telemetryProvider.getUuid(),
                    ImmutableMap.of(),
                    15,
                    10,
                    MetricCollectionLevel.NORMAL))
            .build();
    UniverseDefinitionTaskParams.UserIntent intent = new UniverseDefinitionTaskParams.UserIntent();
    intent.enableYSQL = true;

    String tserverOnlyConfig =
        generator
            .getOtelColConfigK8s(
                provider,
                universe,
                telemetryConfig,
                new OtelCollectorConfigGenerator.K8sPodPlacement(
                    "kubernetes",
                    "us-west1",
                    "us-west1-b",
                    UniverseDefinitionTaskParams.ClusterType.ASYNC,
                    false /* hasMasters */),
                "%m [%p] ",
                intent,
                null /* nodeExporterSidecar */)
            .getConfig();
    assertThat(tserverOnlyConfig, not(containsString("export_type: master_export")));
    assertThat(tserverOnlyConfig, containsString("export_type: tserver_export"));

    String withMastersConfig =
        generator
            .getOtelColConfigK8s(
                provider,
                universe,
                telemetryConfig,
                new OtelCollectorConfigGenerator.K8sPodPlacement(
                    "kubernetes",
                    "us-west1",
                    "us-west1-a",
                    UniverseDefinitionTaskParams.ClusterType.PRIMARY,
                    true /* hasMasters */),
                "%m [%p] ",
                intent,
                null /* nodeExporterSidecar */)
            .getConfig();
    assertThat(withMastersConfig, containsString("export_type: master_export"));
  }

  // A receiver with no scrape jobs is invalid, so when the release runs none of the requested
  // servers the unfiltered yugabyte job stays.
  @Test
  public void getOtelColConfigK8sMetricsKeepsYugabyteJobWhenNoTargetApplies() {
    DataDogConfig config = new DataDogConfig();
    config.setType(ProviderType.DATA_DOG);
    config.setSite("ddsite");
    config.setApiKey("apikey");
    TelemetryProvider telemetryProvider =
        createTelemetryProvider(new UUID(0, 0), "DataDog", ImmutableMap.of(), config);
    MetricsExportConfig metricsExportConfig =
        createMetricsExportConfig(
            telemetryProvider.getUuid(), ImmutableMap.of(), 15, 10, MetricCollectionLevel.NORMAL);
    metricsExportConfig.setScrapeConfigTargets(EnumSet.of(ScrapeConfigTargetType.MASTER_EXPORT));
    TelemetryConfig telemetryConfig =
        TelemetryConfig.builder().metricsExportConfig(metricsExportConfig).build();

    String result =
        generator
            .getOtelColConfigK8s(
                provider,
                universe,
                telemetryConfig,
                new OtelCollectorConfigGenerator.K8sPodPlacement(
                    "kubernetes",
                    "us-west1",
                    "us-west1-b",
                    UniverseDefinitionTaskParams.ClusterType.ASYNC,
                    false /* hasMasters */),
                "%m [%p] ",
                new UniverseDefinitionTaskParams.UserIntent(),
                null /* nodeExporterSidecar */)
            .getConfig();
    assertThat(result, containsString("export_type: master_export"));
  }

  @SuppressWarnings("unchecked")
  @Test
  public void getOtelColConfigK8sMetricsScrapesNodeExporterSidecar() {
    String config =
        k8sMetricsConfig(
            EnumSet.of(ScrapeConfigTargetType.TSERVER_EXPORT, ScrapeConfigTargetType.NODE_EXPORT),
            new OtelCollectorConfigGenerator.K8sNodeExporterSidecar(9300, false));

    Map<String, Object> job = scrapeJob(config, "node");
    assertEquals("http", job.get("scheme"));
    assertEquals("/metrics", job.get("metrics_path"));
    assertEquals(ImmutableMap.of("insecure_skip_verify", true), job.get("tls_config"));
    Map<String, Object> staticConfig =
        ((List<Map<String, Object>>) job.get("static_configs")).get(0);
    assertEquals(ImmutableList.of("127.0.0.1:9300"), staticConfig.get("targets"));
    assertEquals(
        ImmutableMap.of("export_type", "node_export", "service", "node-exporter"),
        staticConfig.get("labels"));
    List<Map<String, Object>> relabels =
        (List<Map<String, Object>>) job.get("metric_relabel_configs");
    assertTrue(relabels.stream().anyMatch(r -> "saved_name".equals(r.get("target_label"))));
    // The sidecar's read-only mounts would make every data volume report read-only.
    assertEquals(
        ImmutableMap.of(
            "source_labels", ImmutableList.of("__name__"),
            "regex", "node_filesystem_readonly",
            "action", "drop"),
        relabels.get(relabels.size() - 1));
    // The node job shares the receiver, and with it the pod identity, of the yugabyte job.
    assertNotNull(scrapeJob(config, "yugabyte"));
  }

  @SuppressWarnings("unchecked")
  @Test
  public void getOtelColConfigK8sMetricsScrapesNodeExporterSidecarOverHttps() {
    Map<String, Object> job =
        scrapeJob(
            k8sMetricsConfig(
                EnumSet.of(ScrapeConfigTargetType.NODE_EXPORT, ScrapeConfigTargetType.OTEL_EXPORT),
                new OtelCollectorConfigGenerator.K8sNodeExporterSidecar(9301, true)),
            "node");
    assertEquals("https", job.get("scheme"));
    assertEquals(ImmutableMap.of("insecure_skip_verify", true), job.get("tls_config"));
    assertEquals(
        ImmutableList.of("127.0.0.1:9301"),
        ((List<Map<String, Object>>) job.get("static_configs")).get(0).get("targets"));
  }

  // Without the sidecar, NODE_EXPORT adds nothing: the config is exactly the one rendered without
  // it, so asking for it changes no pod.
  @Test
  public void getOtelColConfigK8sMetricsSkipsNodeExporterWithoutSidecar() {
    String withNodeExport =
        k8sMetricsConfig(
            EnumSet.of(ScrapeConfigTargetType.TSERVER_EXPORT, ScrapeConfigTargetType.NODE_EXPORT),
            null);
    assertNull(scrapeJob(withNodeExport, "node"));
    assertEquals(
        k8sMetricsConfig(EnumSet.of(ScrapeConfigTargetType.TSERVER_EXPORT), null), withNodeExport);
  }

  // The fallback to the unfiltered targets keeps the master job on a release without masters, and
  // adds no node job for pods without the sidecar.
  @Test
  public void getOtelColConfigK8sMetricsFallbackAddsNoNodeJobWithoutSidecar() {
    String withNodeExport =
        k8sMetricsConfig(
            EnumSet.of(ScrapeConfigTargetType.MASTER_EXPORT, ScrapeConfigTargetType.NODE_EXPORT),
            null,
            false /* hasMasters */);
    assertNull(scrapeJob(withNodeExport, "node"));
    assertEquals(
        k8sMetricsConfig(EnumSet.of(ScrapeConfigTargetType.MASTER_EXPORT), null, false),
        withNodeExport);
  }

  // A receiver with no scrape jobs is invalid, so NODE_EXPORT alone keeps the node job even when
  // the pods run no sidecar.
  @SuppressWarnings("unchecked")
  @Test
  public void getOtelColConfigK8sMetricsKeepsNodeJobWhenOnlyTargetWithoutSidecar() {
    Map<String, Object> job =
        scrapeJob(k8sMetricsConfig(EnumSet.of(ScrapeConfigTargetType.NODE_EXPORT), null), "node");
    assertEquals("http", job.get("scheme"));
    assertEquals(
        ImmutableList.of(
            "127.0.0.1:" + universe.getUniverseDetails().communicationPorts.nodeExporterPort),
        ((List<Map<String, Object>>) job.get("static_configs")).get(0).get("targets"));
  }

  private String k8sMetricsConfig(
      Set<ScrapeConfigTargetType> targets,
      OtelCollectorConfigGenerator.K8sNodeExporterSidecar nodeExporterSidecar) {
    return k8sMetricsConfig(targets, nodeExporterSidecar, true /* hasMasters */);
  }

  private String k8sMetricsConfig(
      Set<ScrapeConfigTargetType> targets,
      OtelCollectorConfigGenerator.K8sNodeExporterSidecar nodeExporterSidecar,
      boolean hasMasters) {
    DataDogConfig config = new DataDogConfig();
    config.setType(ProviderType.DATA_DOG);
    config.setSite("ddsite");
    config.setApiKey("apikey");
    TelemetryProvider telemetryProvider =
        createTelemetryProvider(new UUID(0, 0), "DataDog", ImmutableMap.of(), config);
    MetricsExportConfig metricsExportConfig =
        createMetricsExportConfig(
            telemetryProvider.getUuid(), ImmutableMap.of(), 15, 10, MetricCollectionLevel.NORMAL);
    metricsExportConfig.setScrapeConfigTargets(EnumSet.copyOf(targets));
    UniverseDefinitionTaskParams.UserIntent intent = new UniverseDefinitionTaskParams.UserIntent();
    intent.enableYSQL = true;
    return generator
        .getOtelColConfigK8s(
            provider,
            universe,
            TelemetryConfig.builder().metricsExportConfig(metricsExportConfig).build(),
            new OtelCollectorConfigGenerator.K8sPodPlacement(
                "kubernetes",
                "us-west1",
                "us-west1-b",
                UniverseDefinitionTaskParams.ClusterType.PRIMARY,
                hasMasters),
            "%m [%p] ",
            intent,
            nodeExporterSidecar)
        .getConfig();
  }

  /** The scrape job with the given name in the shared prometheus receiver, or null. */
  @SuppressWarnings("unchecked")
  private Map<String, Object> scrapeJob(String config, String jobName) {
    Map<String, Object> receiver =
        (Map<String, Object>)
            ((Map<String, Object>) new Yaml().<Map<String, Object>>load(config).get("receivers"))
                .get("prometheus/yugabyte");
    return ((List<Map<String, Object>>)
            ((Map<String, Object>) receiver.get("config")).get("scrape_configs"))
        .stream().filter(j -> jobName.equals(j.get("job_name"))).findFirst().orElse(null);
  }

  @Test
  public void getOtelColConfigK8sAuditAndQueryPlusAWS() {
    AWSCloudWatchConfig awsConfig = new AWSCloudWatchConfig();
    awsConfig.setType(ProviderType.AWS_CLOUDWATCH);
    awsConfig.setEndpoint("endpoint");
    awsConfig.setAccessKey("access_key");
    awsConfig.setSecretKey("secret_key");
    awsConfig.setLogGroup("logGroup");
    awsConfig.setLogStream("logStream");
    awsConfig.setRegion("us-west2");

    TelemetryProvider awsTp =
        createTelemetryProvider(
            new UUID(0, 0), "AWS", ImmutableMap.of("provTag", "provVal"), awsConfig);
    AuditLogConfig auditLogConfig =
        createAuditLogConfigWithYSQL(awsTp.getUuid(), ImmutableMap.of());
    QueryLogConfig queryLogConfig =
        createQueryLogConfig(
            awsTp.getUuid(),
            ImmutableMap.of("qTag", "qVal"),
            YSQLQueryLogConfig.YSQLLogStatement.ALL,
            YSQLQueryLogConfig.YSQlLogMinErrorStatement.ERROR,
            YSQLQueryLogConfig.YSQLLogErrorVerbosity.DEFAULT,
            true,
            false,
            true,
            false,
            500);

    OtelCollectorConfigGenerator.K8sOtelConfig result =
        generator.getOtelColConfigK8s(
            provider,
            universe,
            TelemetryConfig.builder()
                .auditLogConfig(auditLogConfig)
                .queryLogConfig(queryLogConfig)
                .build(),
            null,
            "%m [%p] ");

    assertTrue("config should be enabled", result.isEnabled());
    String config = result.getConfig();

    // Both receivers, on the K8s mount path.
    assertThat(config, containsString("filelog/ysql"));
    assertThat(config, containsString("filelog/query_logs_ysql"));
    assertThat(config, containsString("/mnt/disk0/yb-data/tserver/logs/postgresql-*.log"));
    // Extensions the chart no longer assembles.
    assertThat(config, containsString("file_storage/queue"));
    assertThat(config, containsString("health_check"));
    // Both pipelines + transform + K8s host attribute.
    assertThat(config, containsString("logs/" + awsTp.getUuid()));
    assertThat(config, containsString("logs/query_logs_" + awsTp.getUuid()));
    assertThat(config, containsString("transform/replace"));
    assertThat(config, containsString("${POD_NAME}"));
    // addCommonAdditionalAttributes merges provider tags and per-exporter additionalTags into the
    // attributes processor (parity with the VM path).
    assertThat(config, containsString("provTag"));
    assertThat(config, containsString("qTag"));
    // K8s audit receiver emits BOTH the legacy un-prefixed "audit_log_type" (for existing K8s
    // consumers) and the VM-parity "yugabyte.audit_log_type". Strip the prefixed key first, then
    // assert the bare one still remains (so this passes only if the un-prefixed key is present).
    assertThat(config, containsString("yugabyte.audit_log_type"));
    assertThat(
        "K8s audit receiver must keep the legacy un-prefixed audit_log_type",
        config.replace("yugabyte.audit_log_type", ""),
        containsString("audit_log_type"));
    // Query logs are new on K8s (no legacy consumer) -> only the prefixed key, no bare one.
    assertThat(
        "query receiver should not carry a bare query_log_type",
        config.replace("yugabyte.query_log_type", ""),
        not(containsString("query_log_type")));
    // PLAT-22327: attributes the receiver parses out of the log line (pgaudit CSV fields, log
    // level, log_line_prefix tokens) must reach the exporter namespaced under "yugabyte." here
    // too, with the bare key deleted - same as the VM path.
    for (String parsedAttr :
        ImmutableList.of(
            "log.file.name",
            "log_level",
            "audit_type",
            "statement_id",
            "substatement_id",
            "class",
            "command",
            "object_type",
            "object_name",
            "statement",
            "timestamp_with_ms",
            "process_id")) {
      assertThat(
          parsedAttr + " must be namespaced under yugabyte.",
          config,
          containsString("key: yugabyte." + parsedAttr));
      assertThat(
          "the bare " + parsedAttr + " must be deleted after the rename",
          config,
          containsString("{key: " + parsedAttr + ", action: delete}"));
    }
    // file_storage queue dir must be auto-created, else the collector crash-loops on startup.
    assertThat(config, containsString("create_directory: true"));
    // Clean YAML: no SnakeYAML Java class tags leaking into the collector config.
    assertThat(config, not(containsString("!!com.yugabyte")));
    // AWS credentials surfaced as secretEnv for the chart to wire into the sidecar env. The same
    // provider backs both the audit and query pipelines, so the entries must be deduplicated:
    // exactly one AWS_ACCESS_KEY_ID and one AWS_SECRET_ACCESS_KEY.
    assertEquals(
        "secretEnv must carry each env var exactly once, got: " + result.getSecretEnv(),
        2,
        result.getSecretEnv().size());
  }

  @Test
  public void getOtelColConfigK8sGoldenFile() {
    // Golden file for the K8s collector config. The K8s and VM paths share one generator but pin
    // their collector versions independently - a Java constant here, a Helm image tag in the charts
    // repo - so a change valid on one side can silently be rejected by the other. Only the VM
    // output was golden-tested, which is how the awss3 s3_partition -> s3_partition_format rename
    // reached the K8s path unnoticed. S3 and metrics export are covered here specifically because
    // they carry the keys that moved: s3_partition_format and service::telemetry::metrics::readers.
    S3Config s3Config = new S3Config();
    s3Config.setType(ProviderType.S3);
    s3Config.setBucket("bucket");
    s3Config.setAccessKey("access_key");
    s3Config.setSecretKey("secret_key");
    s3Config.setRegion("us-west2");

    TelemetryProvider s3Tp =
        createTelemetryProvider(new UUID(0, 0), "S3", ImmutableMap.of("tag", "value"), s3Config);
    when(mockTelemetryProviderService.getOrBadRequest(s3Tp.getUuid())).thenReturn(s3Tp);

    AuditLogConfig auditLogConfig =
        createAuditLogConfigWithYSQL(
            s3Tp.getUuid(), ImmutableMap.of("additionalTag", "otherValue"));
    MetricsExportConfig metricsExportConfig =
        createMetricsExportConfig(
            s3Tp.getUuid(), ImmutableMap.of("env", "prod"), 15, 10, MetricCollectionLevel.NORMAL);

    OtelCollectorConfigGenerator.K8sOtelConfig result =
        generator.getOtelColConfigK8s(
            provider,
            universe,
            TelemetryConfig.builder()
                .auditLogConfig(auditLogConfig)
                .metricsExportConfig(metricsExportConfig)
                .build(),
            null,
            "%m [%p] ");

    assertTrue("config should be enabled", result.isEnabled());
    assertThat(result.getConfig(), equalTo(TestUtils.readResource("audit/k8s_otel_config.yml")));
  }

  @Test
  public void exporterCredentialsReachCollectorOnlyThroughEnv() {
    DataDogConfig dataDog = new DataDogConfig();
    dataDog.setType(ProviderType.DATA_DOG);
    dataDog.setSite("datadoghq.com");
    dataDog.setApiKey("dd-0123456789abcdef0123456789abcdef");

    SplunkConfig splunk = new SplunkConfig();
    splunk.setType(ProviderType.SPLUNK);
    splunk.setEndpoint("https://splunk:8088");
    splunk.setToken("splunk-11111111-2222-3333-4444-555555555555");

    DynatraceConfig dynatrace = new DynatraceConfig();
    dynatrace.setType(ProviderType.DYNATRACE);
    dynatrace.setEndpoint("https://test.live.dynatrace.com/api/v2/otlp");
    dynatrace.setApiToken("dt0c01.DYNATRACESECRETAPITOKEN");

    LokiConfig loki = new LokiConfig();
    loki.setType(ProviderType.LOKI);
    loki.setEndpoint("http://loki:3100");
    loki.setAuthType(AuthType.BasicAuth);
    AuthCredentials.BasicAuthCredentials lokiAuth = new AuthCredentials.BasicAuthCredentials();
    lokiAuth.setUsername("loki-user");
    lokiAuth.setPassword("loki-basic-auth-secret");
    loki.setBasicAuth(lokiAuth);

    OTLPConfig otlpBasic = new OTLPConfig();
    otlpBasic.setType(ProviderType.OTLP);
    otlpBasic.setEndpoint("http://otlp:3100");
    otlpBasic.setAuthType(AuthType.BasicAuth);
    AuthCredentials.BasicAuthCredentials otlpAuth = new AuthCredentials.BasicAuthCredentials();
    otlpAuth.setUsername("otlp-user");
    otlpAuth.setPassword("otlp-basic-auth-secret");
    otlpBasic.setBasicAuth(otlpAuth);

    OTLPConfig otlpBearer = new OTLPConfig();
    otlpBearer.setType(ProviderType.OTLP);
    otlpBearer.setEndpoint("http://otlp:3100");
    otlpBearer.setAuthType(AuthType.BearerToken);
    AuthCredentials.BearerToken bearerToken = new AuthCredentials.BearerToken();
    bearerToken.setToken("otlp-bearer-token-secret");
    otlpBearer.setBearerToken(bearerToken);

    // Long enough that the default YAML width would fold it after "Bearer".
    OTLPConfig otlpHeader = new OTLPConfig();
    otlpHeader.setType(ProviderType.OTLP);
    otlpHeader.setEndpoint("http://otlp:3100");
    otlpHeader.setAuthType(AuthType.NoAuth);
    otlpHeader.setHeaders(
        ImmutableMap.of("x-api-key", "Bearer otlp-header-secret-" + "0123456789".repeat(6)));

    Map<TelemetryProviderConfig, String> secretsByConfig = new LinkedHashMap<>();
    secretsByConfig.put(dataDog, dataDog.getApiKey());
    secretsByConfig.put(splunk, splunk.getToken());
    secretsByConfig.put(dynatrace, dynatrace.getApiToken());
    // Loki auth is header-based: the rendered credential is base64("user:password").
    secretsByConfig.put(
        loki,
        Base64.getEncoder()
            .encodeToString(
                (loki.getBasicAuth().getUsername() + ":" + loki.getBasicAuth().getPassword())
                    .getBytes()));
    secretsByConfig.put(otlpBasic, otlpBasic.getBasicAuth().getPassword());
    secretsByConfig.put(otlpBearer, otlpBearer.getBearerToken().getToken());
    secretsByConfig.put(
        otlpHeader, otlpHeader.getHeaders().get("x-api-key").substring("Bearer ".length()));

    int i = 0;
    for (Map.Entry<TelemetryProviderConfig, String> entry : secretsByConfig.entrySet()) {
      TelemetryProviderConfig config = entry.getKey();
      String secret = entry.getValue();
      TelemetryProvider telemetryProvider =
          createTelemetryProvider(
              new UUID(0, i++), config.getType().name(), ImmutableMap.of("tag", "value"), config);
      // Redaction reads the credentials to redact from the DB, not from the mocked service.
      telemetryProvider.save();

      AuditLogConfig auditLogConfig =
          createAuditLogConfigWithYSQL(telemetryProvider.getUuid(), ImmutableMap.of());
      OtelCollectorConfigGenerator.K8sOtelConfig result =
          generator.getOtelColConfigK8s(
              provider,
              universe,
              TelemetryConfig.builder().auditLogConfig(auditLogConfig).build(),
              null,
              "%m [%p] ");
      String vmConfig = generateConfig(auditLogConfig, null, null);

      Map<String, String> credentialEnv =
          OtelCollectorConfigGenerator.getCredentialEnv(telemetryProvider);
      Map<String, String> k8sEnv = new HashMap<>();
      for (Object secretEnvEntry : result.getSecretEnv()) {
        @SuppressWarnings("unchecked")
        Map<String, String> env = (Map<String, String>) secretEnvEntry;
        k8sEnv.put(
            env.get("envName"),
            new String(Base64.getDecoder().decode(env.get("envValue")), StandardCharsets.UTF_8));
        // Helm values carry the Secret data, and support bundles collect them.
        String helmLine = "envValue: " + env.get("envValue");
        assertFalse(
            config.getType() + " Secret data leaked into shell output",
            RedactingService.redactShellProcessOutput(helmLine, RedactionTarget.HELM_VALUES)
                .contains(env.get("envValue")));
      }
      assertEquals(config.getType() + " K8s Secret", credentialEnv, k8sEnv);

      // Kubelet collapses "$$" in the K8s config before the collector reads it.
      for (String rendered : ImmutableList.of(vmConfig, result.getConfig().replace("$$", "$"))) {
        assertFalse(
            config.getType() + " credential inlined in collector config",
            rendered.contains(secret));
        assertThat(
            config.getType() + " credential must reach the exporter",
            resolveEnvRefs(rendered, credentialEnv),
            containsString(secret));
      }
    }
  }

  @Test
  public void vmConfigEnvCoversPausedAuditExporters() {
    DataDogConfig dataDog = new DataDogConfig();
    dataDog.setType(ProviderType.DATA_DOG);
    dataDog.setSite("datadoghq.com");
    dataDog.setApiKey("dd-paused-audit-0123456789abcdef");
    TelemetryProvider auditProvider =
        createTelemetryProvider(new UUID(0, 1), "dd", ImmutableMap.of(), dataDog);

    SplunkConfig splunk = new SplunkConfig();
    splunk.setType(ProviderType.SPLUNK);
    splunk.setEndpoint("https://splunk:8088");
    splunk.setToken("splunk-active-query-token");
    TelemetryProvider queryProvider =
        createTelemetryProvider(new UUID(0, 2), "splunk", ImmutableMap.of(), splunk);

    AuditLogConfig auditLogConfig =
        createAuditLogConfigWithYSQL(auditProvider.getUuid(), ImmutableMap.of());
    auditLogConfig.setExportActive(false);
    QueryLogConfig queryLogConfig =
        createQueryLogConfig(
            queryProvider.getUuid(),
            ImmutableMap.of(),
            YSQLQueryLogConfig.YSQLLogStatement.ALL,
            YSQLQueryLogConfig.YSQlLogMinErrorStatement.ERROR,
            YSQLQueryLogConfig.YSQLLogErrorVerbosity.VERBOSE,
            false,
            false,
            false,
            false,
            -1);
    // Build the payload as the VM install does, and resolve the config it uploads.
    when(mockFileHelperService.createTempFile(any(), any()))
        .thenAnswer(
            i ->
                Files.createTempFile(
                    Paths.get(OTEL_COL_TMP_PATH), i.getArgument(0), i.getArgument(1)));
    NodeAgentClient nodeAgentClient = mock(NodeAgentClient.class);
    List<String> uploaded = new ArrayList<>();
    doAnswer(
            i ->
                uploaded.add(
                    FileUtils.readFileToString(
                        new File((String) i.getArgument(1)), StandardCharsets.UTF_8)))
        .when(nodeAgentClient)
        .uploadFile(any(), contains("otel_collector_config_"), any(), any(), anyInt(), any());
    NodeAgentRpcPayload payload =
        new NodeAgentRpcPayload(
            mockReleaseManager,
            app.config(),
            app.injector().instanceOf(RuntimeConfGetter.class),
            generator,
            mockTelemetryProviderService,
            mockFileHelperService,
            nodeAgentClient,
            null,
            null);
    universe.getUniverseDetails().arch = Architecture.x86_64;
    NodeDetails node = universe.getUniverseDetails().nodeDetailsSet.iterator().next();
    ManageOtelCollector.Params params = new ManageOtelCollector.Params();
    params.setUniverseUUID(universe.getUniverseUUID());
    params.nodeName = node.nodeName;
    params.otelCollectorEnabled = true;
    params.deviceInfo = new DeviceInfo();
    params.deviceInfo.mountPoints = "/mnt/d0";
    params.gflags = new HashMap<>();
    params.telemetryConfig = TelemetryConfig.of(auditLogConfig, queryLogConfig, null);
    NodeAgent nodeAgent = new NodeAgent();
    nodeAgent.setVersion(Util.getYbaVersion());

    InstallOtelCollectorInput input =
        payload.setupInstallOtelCollectorBits(universe, node, params, nodeAgent);

    assertEquals(1, uploaded.size());
    // The paused audit exporter is still rendered.
    assertThat(uploaded.get(0), containsString("_DD_API_KEY}"));
    String resolved = resolveEnvRefs(uploaded.get(0), input.getOtelColSecretEnvMap());
    assertThat(resolved, containsString(dataDog.getApiKey()));
    assertThat(resolved, containsString(splunk.getToken()));
  }

  /** Resolves ${env:NAME} as the collector does; fails on a reference the env does not carry. */
  private static String resolveEnvRefs(String config, Map<String, String> env) {
    Matcher ref = Pattern.compile("(?<!\\$)\\$\\{env:([A-Za-z_][A-Za-z0-9_]*)\\}").matcher(config);
    StringBuilder resolved = new StringBuilder();
    while (ref.find()) {
      assertTrue("unset env reference " + ref.group(1), env.containsKey(ref.group(1)));
      ref.appendReplacement(resolved, Matcher.quoteReplacement(env.get(ref.group(1))));
    }
    ref.appendTail(resolved);
    return resolved.toString();
  }

  // The K8s config reaches the collector through the OTEL_CONFIG env var, and kubelet's $(VAR)
  // expansion collapses "$$" -> "$" in env values before the collector's confmap unescapes once
  // more (PLAT-22313, opentelemetry-operator#3262). The golden file pins the doubled escapes; this
  // covers the metricsPrefix token the golden config lacks, and simulates the kubelet pass to
  // assert nothing the collector would reject as an env reference survives it.
  @Test
  public void getOtelColConfigK8sEscapesDollarsForEnvVarDelivery() {
    DataDogConfig ddConfig = new DataDogConfig();
    ddConfig.setType(ProviderType.DATA_DOG);
    ddConfig.setSite("ddsite");
    ddConfig.setApiKey("apikey");
    TelemetryProvider ddTp =
        createTelemetryProvider(new UUID(0, 0), "DataDog", ImmutableMap.of(), ddConfig);
    when(mockTelemetryProviderService.getOrBadRequest(ddTp.getUuid())).thenReturn(ddTp);

    MetricsExportConfig metricsExportConfig =
        createMetricsExportConfig(
            ddTp.getUuid(), ImmutableMap.of(), 15, 10, MetricCollectionLevel.NORMAL);
    // The prefix renders the metricstransform capture-group reference - the token that crashed
    // the sidecar (and with it the pod) when it reached the collector as ${1}.
    metricsExportConfig.getUniverseMetricsExporterConfig().get(0).setMetricsPrefix("ybdb.");

    String config =
        generator
            .getOtelColConfigK8s(
                provider,
                universe,
                TelemetryConfig.builder().metricsExportConfig(metricsExportConfig).build(),
                null,
                "%m [%p] ")
            .getConfig();

    // Doubled escapes in the CR; the POD_NAME reference stays single-$ so the collector expands
    // it from the pod env.
    assertThat(config, containsString("new_name: ybdb.$$$${1}"));
    assertThat(config, containsString("replacement: $$$$1"));
    assertThat(config, containsString("${POD_NAME}"));
    assertThat(config, not(containsString("$${POD_NAME}")));

    // Kubelet pass: what the collector actually receives in OTEL_CONFIG.
    String atCollector = config.replace("$$", "$");
    assertThat(atCollector, containsString("new_name: ybdb.$${1}"));
    assertThat(atCollector, containsString("replacement: $$1"));
    // Any ${...} still bare after the kubelet pass is resolved by the collector as an env var and
    // must have a valid name, or startup fails with 'environment variable "..." has invalid name'.
    Matcher envRef = Pattern.compile("(?<!\\$)\\$\\{([^}]*)\\}").matcher(atCollector);
    while (envRef.find()) {
      assertTrue(
          "collector would reject env reference ${" + envRef.group(1) + "}",
          envRef.group(1).matches("(env:)?[a-zA-Z_][a-zA-Z0-9_]*"));
    }
  }

  @Test
  public void getOtelColConfigK8sTserverLogs() {
    TelemetryProvider awsTp =
        createTelemetryProvider(new UUID(0, 0), "AWS", ImmutableMap.of(), awsCloudWatch());
    TServerLogConfig tserverLogConfig =
        createTserverLogConfig(awsTp.getUuid(), ImmutableMap.of("tTag", "tVal"));

    OtelCollectorConfigGenerator.K8sOtelConfig result =
        generator.getOtelColConfigK8s(
            provider,
            universe,
            TelemetryConfig.builder().tserverLogConfig(tserverLogConfig).build(),
            null,
            "%m [%p] ");

    assertTrue("config should be enabled", result.isEnabled());
    String config = result.getConfig();
    // Receiver on the K8s mount path, its own pipeline, batch/memory processors (server logs are
    // batched), and no audit/query receivers when only tserver is enabled.
    assertThat(config, containsString("filelog/tserver"));
    assertThat(config, containsString("/mnt/disk0/yb-data/tserver/logs/yb-tserver.*.INFO.*"));
    assertThat(config, containsString("logs/tserver_logs_" + awsTp.getUuid()));
    // K8s keys the batch processor off the full exporter name, which carries the provider prefix.
    assertThat(config, containsString("batch/awscloudwatchlogs/tserver_logs_" + awsTp.getUuid()));
    assertThat(config, not(containsString("filelog/ysql")));
    assertThat(config, containsString("tTag"));
    assertThat(config, not(containsString("!!com.yugabyte")));
  }

  @Test
  public void getOtelColConfigK8sMasterLogs() {
    TelemetryProvider awsTp =
        createTelemetryProvider(new UUID(0, 0), "AWS", ImmutableMap.of(), awsCloudWatch());
    MasterLogConfig masterLogConfig =
        createMasterLogConfig(awsTp.getUuid(), ImmutableMap.of("mTag", "mVal"));

    OtelCollectorConfigGenerator.K8sOtelConfig result =
        generator.getOtelColConfigK8s(
            provider,
            universe,
            TelemetryConfig.builder().masterLogConfig(masterLogConfig).build(),
            null,
            "%m [%p] ");

    assertTrue("config should be enabled", result.isEnabled());
    String config = result.getConfig();
    // Receiver on the yb-master pod mount path, its own pipeline, batch/memory processors (server
    // logs are batched), and no audit/query/tserver receivers when only master is enabled.
    assertThat(config, containsString("filelog/master"));
    assertThat(config, containsString("/mnt/disk0/yb-data/master/logs/yb-master.*.INFO.*"));
    assertThat(config, containsString("logs/master_logs_" + awsTp.getUuid()));
    // K8s keys the batch processor off the full exporter name, which carries the provider prefix.
    assertThat(config, containsString("batch/awscloudwatchlogs/master_logs_" + awsTp.getUuid()));
    assertThat(config, not(containsString("filelog/ysql")));
    assertThat(config, not(containsString("filelog/tserver")));
    assertThat(config, containsString("mTag"));
    assertThat(config, not(containsString("!!com.yugabyte")));
  }

  // K8s log pipelines must carry the same node identity / placement / purpose attributes as the
  // metrics pipelines - downstream consumers filter log records on universe_uuid and purpose.
  @Test
  public void getOtelColConfigK8sLogsCarryCommonRequiredAttributes() {
    TelemetryProvider awsTp =
        createTelemetryProvider(new UUID(0, 0), "AWS", ImmutableMap.of(), awsCloudWatch());
    TServerLogConfig tserverLogConfig =
        createTserverLogConfig(awsTp.getUuid(), ImmutableMap.of("tTag", "tVal"));

    OtelCollectorConfigGenerator.K8sPodPlacement podPlacement =
        new OtelCollectorConfigGenerator.K8sPodPlacement(
            "kubernetes",
            "us-west1",
            "us-west1-a",
            UniverseDefinitionTaskParams.ClusterType.PRIMARY,
            true /* hasMasters */);
    OtelCollectorConfigGenerator.K8sOtelConfig result =
        generator.getOtelColConfigK8s(
            provider,
            universe,
            TelemetryConfig.builder().tserverLogConfig(tserverLogConfig).build(),
            podPlacement,
            "%m [%p] ");

    assertTrue("config should be enabled", result.isEnabled());
    String config = result.getConfig();
    assertThat(config, containsString("{key: host, value: '${POD_NAME}', action: upsert}"));
    assertThat(
        config, containsString("{key: yugabyte.node_name, value: '${POD_NAME}', action: upsert}"));
    assertThat(
        config,
        containsString(
            "{key: yugabyte.universe_uuid, value: "
                + universe.getUniverseUUID()
                + ", action: upsert}"));
    assertThat(config, containsString("{key: yugabyte.cloud, value: kubernetes, action: upsert}"));
    assertThat(config, containsString("{key: yugabyte.region, value: us-west1, action: upsert}"));
    assertThat(config, containsString("{key: yugabyte.zone, value: us-west1-a, action: upsert}"));
    assertThat(config, containsString("{key: yugabyte.node_type, value: PRIMARY, action: upsert}"));
    assertThat(
        config,
        containsString(
            "{key: yugabyte.purpose, value: AWS_CLOUDWATCH_TSERVER_LOG_EXPORT, action: upsert}"));
    // Backward compat: host keeps its pre-existing position after the tag actions, so a tag keyed
    // "host" still loses to ${POD_NAME}.
    assertThat(
        config,
        containsString(
            "- {key: tTag, value: tVal, action: upsert}\n"
                + "    - {key: host, value: '${POD_NAME}', action: upsert}"));
  }

  @Test
  public void getOtelColConfigK8sDisabledWhenNoActiveExport() {
    OtelCollectorConfigGenerator.K8sOtelConfig result =
        generator.getOtelColConfigK8s(provider, universe, null, null, "%m [%p] ");
    assertFalse("no active export -> disabled", result.isEnabled());
    assertTrue("no secretEnv when disabled", result.getSecretEnv().isEmpty());
  }

  @Test
  public void getOtelColConfigK8sMetricsPlusDatadog() {
    DataDogConfig dataDogConfig = new DataDogConfig();
    dataDogConfig.setType(ProviderType.DATA_DOG);
    dataDogConfig.setSite("datadoghq.com");
    dataDogConfig.setApiKey("apiKey");

    TelemetryProvider ddTp =
        createTelemetryProvider(
            new UUID(0, 0), "Datadog", ImmutableMap.of("provTag", "provVal"), dataDogConfig);
    MetricsExportConfig metricsExportConfig =
        createMetricsExportConfig(
            ddTp.getUuid(),
            ImmutableMap.of("metricsTag", "metricsVal"),
            30,
            20,
            MetricCollectionLevel.NORMAL);
    // The K8s-servable target set, as guaranteed by ExportTelemetryConfigParams.verifyParams
    // (node-exporter/node-agent targets are rejected at submission for K8s universes).
    metricsExportConfig.setScrapeConfigTargets(OtelCollectorUtil.K8S_SUPPORTED_SCRAPE_TARGETS);

    OtelCollectorConfigGenerator.K8sPodPlacement podPlacement =
        new OtelCollectorConfigGenerator.K8sPodPlacement(
            "kubernetes",
            "us-west1",
            "us-west1-a",
            UniverseDefinitionTaskParams.ClusterType.PRIMARY,
            true /* hasMasters */);
    OtelCollectorConfigGenerator.K8sOtelConfig result =
        generator.getOtelColConfigK8s(
            provider,
            universe,
            TelemetryConfig.builder().metricsExportConfig(metricsExportConfig).build(),
            podPlacement,
            "%m [%p] ");

    assertTrue("config should be enabled", result.isEnabled());
    String config = result.getConfig();

    // Shared pod-local prometheus receiver with all yugabyte targets plus the collector itself.
    assertThat(config, containsString("prometheus/yugabyte"));
    assertThat(config, containsString("127.0.0.1:7000"));
    assertThat(config, containsString("127.0.0.1:9000"));
    assertThat(config, containsString("127.0.0.1:13000"));
    assertThat(config, containsString("127.0.0.1:12000"));
    assertThat(config, containsString("127.0.0.1:8889"));
    // No node-exporter / node-agent scrape jobs in K8s pods.
    assertThat(config, not(containsString("node-exporter")));
    assertThat(config, not(containsString("node-agent")));
    // Metrics pipeline + processors per exporter.
    assertThat(config, containsString("metrics/metrics_" + ddTp.getUuid()));
    assertThat(config, containsString("attributes/metrics_" + ddTp.getUuid()));
    assertThat(config, containsString("memory_limiter/metrics_" + ddTp.getUuid()));
    assertThat(config, containsString("batch/metrics_" + ddTp.getUuid()));
    assertThat(config, containsString("datadog/metrics_" + ddTp.getUuid()));
    // Pod identity + placement + purpose attributes.
    assertThat(config, containsString("${POD_NAME}"));
    assertThat(config, containsString(universe.getUniverseUUID().toString()));
    assertThat(config, containsString("us-west1-a"));
    assertThat(config, containsString("DATA_DOG_METRICS_EXPORT"));
    // Provider tags and per-exporter additionalTags merged into attributes.
    assertThat(config, containsString("provTag"));
    assertThat(config, containsString("metricsTag"));
    // Log-only components must not leak into a metrics-only config: the body transform and the
    // on-disk queue extension are only referenced by log pipelines. The health check stays (the
    // operator uses it as the sidecar readiness probe).
    assertThat(config, not(containsString("transform/replace")));
    assertThat(config, not(containsString("file_storage/queue")));
    assertThat(config, containsString("health_check"));
    // Clean YAML: no SnakeYAML Java class tags leaking into the collector config.
    assertThat(config, not(containsString("!!com.yugabyte")));
  }

  // --- Aeon pipeline ---

  /** Registers the universe with a new Aeon integration, scraped every 15 s. */
  private AeonIntegration sendToAeon() {
    Date now = new Date();
    AeonIntegration integration = new AeonIntegration();
    integration.setUuid(UUID.fromString("11111111-1111-1111-1111-111111111111"));
    integration.setCustomerUUID(customer.getUuid());
    integration.setName("aeon-prod");
    integration.setYbmUrl("https://cloud.example.com");
    integration.setIngestUrl("https://ingest.cloud.example.com");
    integration.setServiceKey("service-key");
    integration.setMetricsScrapeIntervalSec(15);
    integration.setYbmAccountId(UUID.randomUUID());
    integration.setYbmProjectId(UUID.randomUUID());
    integration.setYbmIntegrationId(UUID.randomUUID());
    integration.setCreateTime(now);
    integration.setUpdateTime(now);
    integration.setIngestKeys(
        new ArrayList<>(
            List.of(
                new AeonIngestKey()
                    .setId(UUID.randomUUID())
                    .setToken("ingest-token")
                    .setCreateTime(now)
                    .setExpiryTime(new Date(now.getTime() + 86_400_000L)))));
    integration.save();
    universe =
        Universe.saveDetails(
            universe.getUniverseUUID(),
            u -> {
              UniverseDefinitionTaskParams details = u.getUniverseDetails();
              details.setAeonIntegrationUuid(integration.getUuid());
              u.setUniverseDetails(details);
            },
            false);
    return integration;
  }

  @Test
  public void generateOtelColConfigAeonMetrics() {
    sendToAeon();
    generateAndAssertConfig(null, null, null, "audit/metrics_aeon_config.yml");
  }

  @Test
  public void generateOtelColConfigAeonMetricsBesideTheCustomersExport() {
    sendToAeon();
    DataDogConfig config = new DataDogConfig();
    config.setType(ProviderType.DATA_DOG);
    config.setSite("ddsite");
    config.setApiKey("apikey");
    TelemetryProvider telemetryProvider =
        createTelemetryProvider(new UUID(0, 0), "DataDog", ImmutableMap.of(), config);
    MetricsExportConfig metricsExportConfig =
        createMetricsExportConfig(
            telemetryProvider.getUuid(), ImmutableMap.of(), 60, 20, MetricCollectionLevel.NORMAL);

    String result = generateConfig(null, null, metricsExportConfig);

    // Each pipeline scrapes on its own schedule, and only Aeon's leaves out HELP and TYPE.
    assertThat(result, containsString("prometheus/yugabyte:"));
    assertThat(result, containsString("prometheus/aeon:"));
    assertThat(result, containsString("scrape_interval: 60s"));
    assertThat(result, containsString("scrape_interval: 15s"));
    assertThat(result, containsString("__param_show_help: 'true'"));
    assertThat(result, containsString("__param_show_help: 'false'"));
    assertThat(result, containsString("metrics/metrics_" + telemetryProvider.getUuid() + ":"));
    assertThat(result, containsString("metrics/aeon:"));
  }

  @Test
  public void generateOtelColConfigAeonScrapeTimeoutIsTheInterval() {
    AeonIntegration integration = sendToAeon();
    integration.setMetricsScrapeIntervalSec(120);
    integration.update();

    String result = generateConfig(null, null, null);

    assertThat(result, containsString("scrape_interval: 120s, scrape_timeout: 120s"));
  }

  @Test
  public void generateOtelColConfigNoAeonMetricsWhileTheIntegrationIsDeleted() {
    AeonIntegration integration = sendToAeon();
    integration.setState(AeonIntegration.State.DELETING);
    integration.update();

    String result = generateConfig(null, null, null);

    assertThat(result, not(containsString("aeon")));
  }

  // Before the first key is minted, the pipeline would have nothing to send with.
  @Test
  public void generateOtelColConfigNoAeonMetricsBeforeTheIntegrationHasAKey() {
    AeonIntegration integration = sendToAeon();
    integration.setIngestKeys(new ArrayList<>());
    integration.update();

    String result = generateConfig(null, null, null);

    assertThat(result, not(containsString("aeon")));
    assertTrue(generator.aeonSecretEnv(universe).isEmpty());
  }

  @Test
  public void generateOtelColConfigAeonKeyIsInTheSecretEnv() {
    sendToAeon();

    assertEquals(
        Map.of(OtelCollectorConfigGenerator.AEON_INGEST_TOKEN_ENV, "ingest-token"),
        generator.aeonSecretEnv(universe));
  }

  @Test
  public void generateOtelColConfigNoAeonMetricsWhenYbaCollectsNone() {
    sendToAeon();
    mutableConfigFactory.forUniverse(universe).setValue("yb.metrics.collection_level", "off");

    String result = generateConfig(null, null, null);

    assertThat(result, not(containsString("aeon")));
  }

  @Test
  public void getOtelColConfigK8sAeonMetrics() {
    sendToAeon();
    OtelCollectorConfigGenerator.K8sPodPlacement podPlacement =
        new OtelCollectorConfigGenerator.K8sPodPlacement(
            "kubernetes",
            "us-west1",
            "us-west1-a",
            UniverseDefinitionTaskParams.ClusterType.PRIMARY,
            true /* hasMasters */);

    OtelCollectorConfigGenerator.K8sOtelConfig result =
        generator.getOtelColConfigK8s(provider, universe, null, podPlacement, "%m [%p] ");

    assertTrue("Aeon alone enables the collector", result.isEnabled());
    String config = result.getConfig();
    assertThat(config, containsString("prometheus/aeon:"));
    assertThat(config, containsString("scrape_interval: 15s"));
    assertThat(config, containsString("scrape_timeout: 15s"));
    assertThat(config, containsString("127.0.0.1:7000"));
    assertThat(config, containsString("127.0.0.1:9000"));
    assertThat(config, containsString("__param_show_help: 'false'"));
    assertThat(config, not(containsString("__param_show_help: 'true'")));
    // Node exporter does not run in the pods.
    assertThat(config, not(containsString("job_name: node")));
    assertThat(config, containsString("filename: /etc/yb-otel-secrets/YB_OTEL_AEON_INGEST_TOKEN"));
    assertThat(
        config,
        containsString("metrics_endpoint: https://ingest.cloud.example.com/api/v1/otlp/metrics"));
    assertThat(config, containsString("AEON_METRICS_EXPORT"));
    assertThat(config, containsString("${POD_NAME}"));
    assertThat(config, containsString("metrics/aeon:"));
    // The key is delivered apart from the config.
    assertTrue(result.getSecretEnv().isEmpty());
  }

  @Test
  public void generateOtelColConfigYsqlQueryLogPlusGCP() {
    GCPCloudMonitoringConfig gcpConfig = new GCPCloudMonitoringConfig();
    gcpConfig.setType(ProviderType.GCP_CLOUD_MONITORING);
    gcpConfig.setProject("project");
    gcpConfig.setCredentials(Json.parse("{\"creds\": \"some_creds\"}"));

    TelemetryProvider gcpTelemetryProvider =
        createTelemetryProvider(
            UUID.fromString("11111111-1111-1111-1111-111111111111"),
            "GCP",
            ImmutableMap.of("tag", "value1"),
            gcpConfig);

    QueryLogConfig queryLogConfig =
        createQueryLogConfig(
            gcpTelemetryProvider.getUuid(),
            ImmutableMap.of("additionalTag", "gcpValue"),
            YSQLQueryLogConfig.YSQLLogStatement.NONE,
            YSQLQueryLogConfig.YSQlLogMinErrorStatement.ERROR,
            YSQLQueryLogConfig.YSQLLogErrorVerbosity.DEFAULT,
            false,
            false,
            false,
            false,
            -1);

    generateAndAssertConfig(null, queryLogConfig, null, "audit/gcp_query_log_config.yml");
  }

  @Test
  public void generateOtelColConfigMetricsPlusDataDog() {
    DataDogConfig config = new DataDogConfig();
    config.setType(ProviderType.DATA_DOG);
    config.setSite("ddsite");
    config.setApiKey("apikey");

    TelemetryProvider telemetryProvider =
        createTelemetryProvider(new UUID(0, 0), "DataDog", ImmutableMap.of("tag", "value"), config);

    // Mock the getOrBadRequest method to return our telemetry provider
    when(mockTelemetryProviderService.getOrBadRequest(telemetryProvider.getUuid()))
        .thenReturn(telemetryProvider);

    MetricsExportConfig metricsExportConfig =
        createMetricsExportConfig(
            telemetryProvider.getUuid(),
            ImmutableMap.of("env", "prod", "region", "us-west"),
            15,
            10,
            MetricCollectionLevel.NORMAL);

    // Set additional metrics-specific properties
    UniverseMetricsExporterConfig metricsExporterConfig =
        (UniverseMetricsExporterConfig)
            metricsExportConfig.getUniverseMetricsExporterConfig().get(0);
    metricsExporterConfig.setSendBatchSize(500);
    metricsExporterConfig.setSendBatchMaxSize(1000);
    metricsExporterConfig.setSendBatchTimeoutSeconds(5);
    metricsExporterConfig.setMetricsPrefix("");

    generateAndAssertConfig(null, null, metricsExportConfig, "audit/metrics_datadog_config.yml");
  }

  @Test
  public void generateOtelColConfigMetricsPlusOTLP() {
    OTLPConfig config = new OTLPConfig();
    config.setType(ProviderType.OTLP);
    config.setEndpoint("http://otlp:3100");
    config.setAuthType(AuthType.NoAuth);
    // Per-signal endpoints are HTTP-only - the gRPC exporter has no logs_endpoint/metrics_endpoint
    // fields and rejects a config carrying them. OTLPConfig#validateConfigFields enforces this, so
    // leaving the default gRPC protocol here would build a combination the API cannot produce.
    config.setProtocol(OTLPConfig.Protocol.HTTP);
    config.setLogsEndpoint("http://otlp:3000/logs");
    config.setMetricsEndpoint("http://otlp:3000/metrics");

    TelemetryProvider telemetryProvider =
        createTelemetryProvider(new UUID(0, 0), "OTLP", ImmutableMap.of("tag", "value"), config);

    when(mockTelemetryProviderService.getOrBadRequest(telemetryProvider.getUuid()))
        .thenReturn(telemetryProvider);

    MetricsExportConfig metricsExportConfig =
        createMetricsExportConfig(
            telemetryProvider.getUuid(),
            ImmutableMap.of("env", "prod", "region", "us-west"),
            15,
            10,
            MetricCollectionLevel.NORMAL);

    UniverseMetricsExporterConfig metricsExporterConfig =
        (UniverseMetricsExporterConfig)
            metricsExportConfig.getUniverseMetricsExporterConfig().get(0);
    metricsExporterConfig.setSendBatchSize(500);
    metricsExporterConfig.setSendBatchMaxSize(1000);
    metricsExporterConfig.setSendBatchTimeoutSeconds(5);
    metricsExporterConfig.setMetricsPrefix("");

    generateAndAssertConfig(null, null, metricsExportConfig, "audit/metrics_otlp_config.yml");
  }

  @Test
  public void generateOtelColConfigAuditAndQueryLogPlusMultiProvider() {
    AWSCloudWatchConfig awsConfig = new AWSCloudWatchConfig();
    awsConfig.setType(ProviderType.AWS_CLOUDWATCH);
    awsConfig.setEndpoint("endpoint");
    awsConfig.setAccessKey("access_key");
    awsConfig.setSecretKey("secret_key");
    awsConfig.setLogGroup("logGroup");
    awsConfig.setLogStream("logStream");
    awsConfig.setRegion("us-west2");

    TelemetryProvider awsTelemetryProvider =
        createTelemetryProvider(new UUID(0, 0), "AWS", ImmutableMap.of("tag", "value"), awsConfig);

    GCPCloudMonitoringConfig gcpConfig = new GCPCloudMonitoringConfig();
    gcpConfig.setType(ProviderType.GCP_CLOUD_MONITORING);
    gcpConfig.setProject("project");
    gcpConfig.setCredentials(Json.parse("{\"creds\": \"some_creds\"}"));

    TelemetryProvider gcpTelemetryProvider =
        createTelemetryProvider(
            UUID.fromString("11111111-1111-1111-1111-111111111111"),
            "GCP",
            ImmutableMap.of("tag", "value1"),
            gcpConfig);

    // Create audit log config with AWS
    AuditLogConfig auditLogConfig =
        createAuditLogConfigWithYSQL(
            awsTelemetryProvider.getUuid(), ImmutableMap.of("additionalTag", "auditValue"));

    // Create query log config with GCP
    QueryLogConfig queryLogConfig =
        createQueryLogConfig(
            gcpTelemetryProvider.getUuid(),
            ImmutableMap.of("additionalTag", "queryValue"),
            YSQLQueryLogConfig.YSQLLogStatement.MOD,
            YSQLQueryLogConfig.YSQlLogMinErrorStatement.ERROR,
            YSQLQueryLogConfig.YSQLLogErrorVerbosity.TERSE,
            true,
            false,
            true,
            false,
            500);

    generateAndAssertConfig(
        auditLogConfig,
        queryLogConfig,
        null,
        "audit/multi_provider_audit_and_query_log_config.yml");
  }

  @Test
  public void generateOtelColConfigMetricsWithSpecificScrapeTargets() {
    DataDogConfig config = new DataDogConfig();
    config.setType(ProviderType.DATA_DOG);
    config.setSite("test");
    config.setApiKey("test");

    TelemetryProvider telemetryProvider =
        createTelemetryProvider(
            new UUID(0, 0), "Prometheus", ImmutableMap.of("tag", "value"), config);

    // Mock the getOrBadRequest method to return our telemetry provider
    when(mockTelemetryProviderService.getOrBadRequest(telemetryProvider.getUuid()))
        .thenReturn(telemetryProvider);

    MetricsExportConfig metricsExportConfig =
        createMetricsExportConfig(
            telemetryProvider.getUuid(),
            ImmutableMap.of("test", "specific_targets"),
            45,
            25,
            MetricCollectionLevel.ALL);

    // Only enable specific scrape targets
    metricsExportConfig.setScrapeConfigTargets(
        ImmutableSet.of(
            ScrapeConfigTargetType.MASTER_EXPORT,
            ScrapeConfigTargetType.TSERVER_EXPORT,
            ScrapeConfigTargetType.OTEL_EXPORT));

    generateAndAssertConfig(
        null, null, metricsExportConfig, "audit/metrics_specific_targets_config.yml");
  }

  @Test
  public void generateOtelColConfigMetricsWithMinimalCollectionLevel() {
    DataDogConfig config = new DataDogConfig();
    config.setType(ProviderType.DATA_DOG);
    config.setSite("test");
    config.setApiKey("test");

    TelemetryProvider telemetryProvider =
        createTelemetryProvider(
            new UUID(0, 0), "Minimal Metrics", ImmutableMap.of("tag", "value"), config);

    // Mock the getOrBadRequest method to return our telemetry provider
    when(mockTelemetryProviderService.getOrBadRequest(telemetryProvider.getUuid()))
        .thenReturn(telemetryProvider);

    MetricsExportConfig metricsExportConfig = new MetricsExportConfig();
    metricsExportConfig.setCollectionLevel(MetricCollectionLevel.MINIMAL);

    UniverseMetricsExporterConfig metricsExporterConfig = new UniverseMetricsExporterConfig();
    metricsExporterConfig.setExporterUuid(telemetryProvider.getUuid());
    metricsExportConfig.setUniverseMetricsExporterConfig(ImmutableList.of(metricsExporterConfig));

    generateAndAssertConfig(
        null, null, metricsExportConfig, "audit/metrics_minimal_level_config.yml");
  }

  @Test
  public void generateOtelColConfigMetricsWithDynatrace() {
    TelemetryProvider telemetryProvider = new TelemetryProvider();
    telemetryProvider.setUuid(new UUID(0, 0));
    telemetryProvider.setCustomerUUID(customer.getUuid());
    telemetryProvider.setName("Dynatrace");
    telemetryProvider.setTags(ImmutableMap.of("tag", "value"));
    DynatraceConfig config = new DynatraceConfig();
    config.setType(ProviderType.DYNATRACE);
    config.setEndpoint("https://test.live.dynatrace.com");
    config.setApiToken("dynatrace-api-token");
    telemetryProvider.setConfig(config);
    mockTelemetryProviderService.save(telemetryProvider);

    // Mock the getOrBadRequest method to return our telemetry provider
    when(mockTelemetryProviderService.getOrBadRequest(telemetryProvider.getUuid()))
        .thenReturn(telemetryProvider);

    MetricsExportConfig metricsExportConfig = new MetricsExportConfig();
    metricsExportConfig.setScrapeIntervalSeconds(15);
    metricsExportConfig.setScrapeTimeoutSeconds(10);
    metricsExportConfig.setCollectionLevel(MetricCollectionLevel.NORMAL);

    UniverseMetricsExporterConfig metricsExporterConfig = new UniverseMetricsExporterConfig();
    metricsExporterConfig.setExporterUuid(telemetryProvider.getUuid());
    metricsExporterConfig.setAdditionalTags(ImmutableMap.of("env", "prod", "region", "us-west"));
    metricsExporterConfig.setSendBatchSize(500);
    metricsExporterConfig.setSendBatchMaxSize(1000);
    metricsExporterConfig.setSendBatchTimeoutSeconds(5);
    metricsExporterConfig.setMetricsPrefix("ybdb.");

    metricsExportConfig.setUniverseMetricsExporterConfig(ImmutableList.of(metricsExporterConfig));

    generateAndAssertConfig(null, null, metricsExportConfig, "audit/dt_config.yml");
  }

  @Test
  public void testDynatraceEndpointTrailingSlashHandling() {
    // Test that trailing slashes are handled correctly
    DynatraceConfig config = new DynatraceConfig();
    config.setEndpoint("https://test.live.dynatrace.com/");

    // Should return endpoint without trailing slash
    assertThat(config.getCleanEndpoint(), equalTo("https://test.live.dynatrace.com"));

    // Test with no trailing slash
    config.setEndpoint("https://test.live.dynatrace.com");
    assertThat(config.getCleanEndpoint(), equalTo("https://test.live.dynatrace.com"));

    // Test with multiple trailing slashes
    config.setEndpoint("https://test.live.dynatrace.com///");
    assertThat(config.getCleanEndpoint(), equalTo("https://test.live.dynatrace.com"));

    // Test with null endpoint
    config.setEndpoint(null);
    assertThat(config.getCleanEndpoint(), equalTo(null));
  }

  // The generated pattern is POSIX ERE for awk, so it is asserted as text rather than compiled
  // here: java.util.regex is a different dialect and rejects the portable "[[]" spelling of a
  // literal '[' outright, treating the inner bracket as a nested character class. Whether the
  // pattern actually splits records is checked where awk evaluates it, in node-agent's
  // TestArchiveKeepsMultiLineYsqlAuditRecords / ...ForACustomLogLinePrefix.
  @Test
  public void generateAuditLineStartEreForDefaultPrefix() {
    // "%m [%p] " - the built-in log_line_prefix.
    String ere = generator.generateAuditLineStartEre("%m [%p] ");
    assertEquals(
        "^([A-Z][0-9]+)|^(([0-9]+-[0-9]+-[0-9]+ [0-9]+:[0-9]+:[0-9]+[.][0-9]+ [A-Za-z0-9_]+)"
            + "[ ][[]([0-9]+)[]][ ])",
        ere);
    assertPortablePosixEre(ere);
  }

  @Test
  public void generateAuditLineStartEreForCustomPrefix() {
    // A non-default prefix (the gflag case) must still yield a usable boundary.
    String ere = generator.generateAuditLineStartEre("%t [%p] %u@%d ");
    assertEquals(
        "^([A-Z][0-9]+)|^(([0-9]+-[0-9]+-[0-9]+ [0-9]+:[0-9]+:[0-9]+ [A-Za-z0-9_]+)"
            + "[ ][[]([0-9]+)[]][ ]([^@]+)[@]([^ ]+)[ ])",
        ere);
    assertPortablePosixEre(ere);
  }

  // POSIX ERE only: no PCRE named groups, no \\d/\\w, no {n} intervals (kept portable across
  // mawk and gawk), anchored on a YB glog header or the prefix, mirroring the collector.
  private void assertPortablePosixEre(String ere) {
    assertFalse("no PCRE named groups", ere.contains("(?P<"));
    assertFalse("no \\d", ere.contains("\\d"));
    assertFalse("no \\w", ere.contains("\\w"));
    assertFalse("no interval quantifiers", ere.matches("(?s).*\\{[0-9].*"));
    assertTrue(ere.startsWith("^([A-Z][0-9]+)|^("));
  }

  @Test
  public void re2ToPosixEreTranslatesPcreConstructs() {
    assertEquals("[0-9]+ [A-Za-z0-9_]+", OtelCollectorConfigGenerator.re2ToPosixEre("\\d{3} \\w+"));
    assertEquals("(x)", OtelCollectorConfigGenerator.re2ToPosixEre("(?P<foo>x)"));
  }

  @Test
  public void credentialTrailingLineBreakIsStripped() {
    DataDogConfig ddConfig = new DataDogConfig();
    ddConfig.setType(ProviderType.DATA_DOG);
    ddConfig.setApiKey("apikey123\r\n");
    TelemetryProvider dd =
        createTelemetryProvider(new UUID(0, 1), "dd", ImmutableMap.of(), ddConfig);
    assertEquals(
        List.of("apikey123"),
        new ArrayList<>(OtelCollectorConfigGenerator.getCredentialEnv(dd).values()));

    S3Config s3Config = new S3Config();
    s3Config.setType(ProviderType.S3);
    s3Config.setAccessKey("access\n");
    s3Config.setSecretKey("secret");
    TelemetryProvider s3 =
        createTelemetryProvider(new UUID(0, 2), "s3", ImmutableMap.of(), s3Config);
    Pair<String, String> keys = OtelCollectorConfigGenerator.getAwsKeys(s3);
    assertEquals("access", keys.getFirst());
    assertEquals("secret", keys.getSecond());
  }

  @Test
  public void credentialOfOnlyLineBreakIsNotReferenced() throws IOException {
    DataDogConfig config = new DataDogConfig();
    config.setType(ProviderType.DATA_DOG);
    config.setSite("ddsite");
    config.setApiKey("\r\n");
    TelemetryProvider dd = createTelemetryProvider(new UUID(0, 1), "dd", ImmutableMap.of(), config);
    assertTrue(OtelCollectorConfigGenerator.getCredentialEnv(dd).isEmpty());
    String vmConfig =
        generateConfig(createAuditLogConfigWithYSQL(dd.getUuid(), ImmutableMap.of()), null, null);
    assertThat(vmConfig, not(containsString("${env:")));
  }

  // A line break inside a credential is removed too, on VM and K8s, so no task fails on it.
  @Test
  public void credentialInnerLineBreakIsRemoved() {
    DataDogConfig ddConfig = new DataDogConfig();
    ddConfig.setType(ProviderType.DATA_DOG);
    ddConfig.setSite("ddsite");
    ddConfig.setApiKey("apikey\ncredential_process=x\n");
    TelemetryProvider dd =
        createTelemetryProvider(new UUID(0, 1), "dd", ImmutableMap.of(), ddConfig);
    assertEquals(
        List.of("apikeycredential_process=x"),
        new ArrayList<>(OtelCollectorConfigGenerator.getCredentialEnv(dd).values()));
    AuditLogConfig auditLogConfig = createAuditLogConfigWithYSQL(dd.getUuid(), ImmutableMap.of());
    generateConfig(auditLogConfig, null, null);
    OtelCollectorConfigGenerator.K8sOtelConfig k8sConfig =
        generator.getOtelColConfigK8s(
            provider,
            universe,
            TelemetryConfig.builder().auditLogConfig(auditLogConfig).build(),
            null,
            "%m [%p] ");
    assertEquals(1, k8sConfig.getSecretEnv().size());

    AWSCloudWatchConfig awsConfig = new AWSCloudWatchConfig();
    awsConfig.setType(ProviderType.AWS_CLOUDWATCH);
    awsConfig.setAccessKey("access");
    awsConfig.setSecretKey("sec\rret");
    TelemetryProvider aws =
        createTelemetryProvider(new UUID(0, 2), "aws", ImmutableMap.of(), awsConfig);
    assertEquals("secret", OtelCollectorConfigGenerator.getAwsKeys(aws).getSecond());
  }
}
