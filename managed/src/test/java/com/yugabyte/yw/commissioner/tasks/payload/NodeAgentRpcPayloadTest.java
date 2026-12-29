// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks.payload;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyBoolean;
import static org.mockito.ArgumentMatchers.anyInt;
import static org.mockito.ArgumentMatchers.anyString;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.times;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;

import com.typesafe.config.Config;
import com.yugabyte.yw.cloud.PublicCloudConstants.Architecture;
import com.yugabyte.yw.commissioner.tasks.params.NodeTaskParams;
import com.yugabyte.yw.commissioner.tasks.subtasks.AnsibleConfigureServers;
import com.yugabyte.yw.commissioner.tasks.subtasks.ManageOtelCollector;
import com.yugabyte.yw.common.ApiUtils;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.FileHelperService;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.NodeAgentClient;
import com.yugabyte.yw.common.NodeManager;
import com.yugabyte.yw.common.NodeUniverseManager;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.ReleaseManager;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.audit.otel.OtelCollectorConfigGenerator;
import com.yugabyte.yw.common.audit.otel.OtelCollectorUtil;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.common.export.TelemetryConfig;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.models.AvailabilityZone;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.InstanceType;
import com.yugabyte.yw.models.NodeAgent;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Region;
import com.yugabyte.yw.models.RuntimeConfigEntry;
import com.yugabyte.yw.models.TelemetryProvider;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.CloudInfoInterface;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.TelemetryProviderService;
import com.yugabyte.yw.models.helpers.exporters.audit.AuditLogConfig;
import com.yugabyte.yw.models.helpers.exporters.audit.UniverseLogsExporterConfig;
import com.yugabyte.yw.models.helpers.exporters.audit.YCQLAuditConfig;
import com.yugabyte.yw.models.helpers.exporters.audit.YSQLAuditConfig;
import com.yugabyte.yw.models.helpers.exporters.metrics.MetricsExportConfig;
import com.yugabyte.yw.models.helpers.exporters.metrics.UniverseMetricsExporterConfig;
import com.yugabyte.yw.models.helpers.provider.OCICloudInfo;
import com.yugabyte.yw.models.helpers.telemetry.DataDogConfig;
import com.yugabyte.yw.models.helpers.telemetry.ProviderType;
import com.yugabyte.yw.nodeagent.InstallOtelCollectorInput;
import com.yugabyte.yw.nodeagent.RefreshLogPurgeInput;
import java.nio.file.Paths;
import java.util.Collections;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.UUID;
import org.junit.After;
import org.junit.Before;
import org.junit.Test;
import org.mockito.ArgumentCaptor;

public class NodeAgentRpcPayloadTest extends FakeDBApplication {
  private static final Map<String, String> SECRET_ENV =
      Collections.singletonMap("YB_OTEL_A_DD_API_KEY", "k");

  private NodeAgentClient mockNodeAgentClient;
  private OtelCollectorConfigGenerator mockConfigGenerator;
  private TelemetryProviderService mockTelemetryProviderService;
  private NodeAgentRpcPayload payload;
  private Universe universe;
  private NodeDetails node;
  private UserIntent userIntent;
  private NodeAgent nodeAgent;
  private String savedYbaVersion;

  @Before
  public void setUp() {
    savedYbaVersion = Util.getYbaVersion();
    Util.setYbaVersion("2026.2.0.0-b10");
    Customer customer = ModelFactory.testCustomer();
    Provider provider = ModelFactory.awsProvider(customer);
    Region region = Region.create(provider, "us-west-2", "US West 2", "yb-image");
    AvailabilityZone.createOrThrow(region, "az-1", "AZ 1", "subnet-1");
    InstanceType instanceType =
        InstanceType.upsert(
            provider.getUuid(), "c5.large", 2, 4.0, new InstanceType.InstanceTypeDetails());
    userIntent = ApiUtils.getTestUserIntent(region, provider, instanceType, 3);
    universe = ModelFactory.createUniverse("otel-payload", customer.getId());
    universe =
        Universe.saveDetails(universe.getUniverseUUID(), ApiUtils.mockUniverseUpdater(userIntent));
    // The package file name depends on the universe architecture.
    universe =
        Universe.saveDetails(
            universe.getUniverseUUID(),
            u -> {
              UniverseDefinitionTaskParams details = u.getUniverseDetails();
              details.arch = Architecture.x86_64;
              u.setUniverseDetails(details);
            });
    node = universe.getUniverseDetails().nodeDetailsSet.iterator().next();
    nodeAgent = new NodeAgent();
    nodeAgent.setVersion(Util.getYbaVersion());

    mockNodeAgentClient = mock(NodeAgentClient.class);
    mockConfigGenerator = mock(OtelCollectorConfigGenerator.class);
    mockTelemetryProviderService = mock(TelemetryProviderService.class);
    when(mockConfigGenerator.generateAuditLineStartEre(any())).thenReturn("");
    when(mockConfigGenerator.generateConfigFile(
            any(), any(), any(), any(), any(), anyInt(), any(), anyBoolean()))
        .thenReturn(Paths.get("/tmp/otel-collector-config.yml"));
    // No Aeon pipeline here: the collector is needed exactly when an export is active.
    when(mockConfigGenerator.needsCollector(any(), any()))
        .thenAnswer(
            invocation ->
                OtelCollectorUtil.isAnyExportEnabledInUniverse(invocation.getArgument(1)));
    payload =
        new NodeAgentRpcPayload(
            mock(ReleaseManager.class),
            mock(Config.class),
            app.injector().instanceOf(RuntimeConfGetter.class),
            mockConfigGenerator,
            mockTelemetryProviderService,
            mock(FileHelperService.class),
            mockNodeAgentClient,
            mock(NodeUniverseManager.class),
            mock(NodeManager.class));
  }

  @After
  public void tearDown() {
    Util.setYbaVersion(savedYbaVersion);
  }

  private static NodeAgent nodeAgent(String version) {
    NodeAgent nodeAgent = new NodeAgent();
    nodeAgent.setIp("10.0.0.1");
    nodeAgent.setVersion(version);
    return nodeAgent;
  }

  private ManageOtelCollector.Params params(
      boolean otelCollectorEnabled, TelemetryConfig telemetryConfig) {
    ManageOtelCollector.Params params = new ManageOtelCollector.Params();
    params.nodeName = node.nodeName;
    params.setUniverseUUID(universe.getUniverseUUID());
    params.azUuid = node.azUuid;
    params.otelCollectorEnabled = otelCollectorEnabled;
    params.telemetryConfig = telemetryConfig;
    params.deviceInfo = userIntent.deviceInfo;
    params.gflags = new HashMap<>();
    return params;
  }

  private TelemetryConfig metricsExportTelemetryConfig() {
    UUID exporterUuid = UUID.randomUUID();
    DataDogConfig ddConfig = new DataDogConfig();
    ddConfig.setType(ProviderType.DATA_DOG);
    ddConfig.setApiKey("apiKey");
    TelemetryProvider telemetryProvider = new TelemetryProvider();
    telemetryProvider.setUuid(exporterUuid);
    telemetryProvider.setConfig(ddConfig);
    when(mockTelemetryProviderService.get(exporterUuid)).thenReturn(telemetryProvider);
    when(mockTelemetryProviderService.getOrBadRequest(exporterUuid)).thenReturn(telemetryProvider);
    UniverseMetricsExporterConfig exporterConfig = new UniverseMetricsExporterConfig();
    exporterConfig.setExporterUuid(exporterUuid);
    MetricsExportConfig metricsExportConfig = new MetricsExportConfig();
    metricsExportConfig.setUniverseMetricsExporterConfig(List.of(exporterConfig));
    TelemetryConfig telemetryConfig = new TelemetryConfig();
    telemetryConfig.setMetricsExportConfig(metricsExportConfig);
    return telemetryConfig;
  }

  @Test
  public void testDisableAllExportStopsCollectorWithoutPackage() {
    InstallOtelCollectorInput input =
        payload.setupInstallOtelCollectorBits(
            universe, node, params(true, new TelemetryConfig()), nodeAgent);

    assertTrue(input.getDisableCollector());
    assertEquals("", input.getOtelColPackagePath());
    assertEquals("", input.getOtelColConfigFile());
    assertTrue(input.getOtelColSecretEnvMap().isEmpty());
    assertTrue(input.getStopRootCollector());
    verify(mockNodeAgentClient, never()).uploadFile(any(), any(), any(), any(), anyInt(), any());
  }

  // An older node agent fails the call before it changes the collector; the retry upgrades it.
  @Test
  public void testDisableAllExportOnOlderNodeAgentSkipsPackage() {
    nodeAgent.setVersion("2.20.0.0-b1");
    InstallOtelCollectorInput input =
        payload.setupInstallOtelCollectorBits(
            universe, node, params(true, new TelemetryConfig()), nodeAgent);

    assertTrue(input.getDisableCollector());
    assertEquals("", input.getOtelColPackagePath());
    verify(mockNodeAgentClient, never()).uploadFile(any(), any(), any(), any(), anyInt(), any());
  }

  @Test
  public void testDisableAllExportWithFastDisableOffUsesFullInstall() {
    RuntimeConfigEntry.upsert(
        universe, UniverseConfKeys.otelCollectorFastDisable.getKey(), "false");
    InstallOtelCollectorInput input =
        payload.setupInstallOtelCollectorBits(
            universe, node, params(true, new TelemetryConfig()), nodeAgent);

    assertFalse(input.getDisableCollector());
    assertFalse(input.getOtelColPackagePath().isEmpty());
    verify(mockNodeAgentClient, times(1))
        .uploadFile(eq(nodeAgent), any(), anyString(), any(), anyInt(), any());
  }

  // The kill switch reaches node agent from every caller, not only from the disable.
  @Test
  public void testStopRootUnitOffSkipsRootStopForEveryCaller() {
    RuntimeConfigEntry.upsert(
        universe, UniverseConfKeys.otelCollectorStopRootUnit.getKey(), "false");
    AnsibleConfigureServers.Params ansibleParams = new AnsibleConfigureServers.Params();
    ansibleParams.nodeName = node.nodeName;
    ansibleParams.setUniverseUUID(universe.getUniverseUUID());
    ansibleParams.azUuid = node.azUuid;
    ansibleParams.deviceInfo = userIntent.deviceInfo;
    ansibleParams.otelCollectorEnabled = true;
    // Disable, full install with an export, and the full install of add node or a gflags change.
    for (NodeTaskParams taskParams :
        List.of(
            params(true, new TelemetryConfig()),
            params(true, metricsExportTelemetryConfig()),
            ansibleParams)) {
      InstallOtelCollectorInput input =
          payload.setupInstallOtelCollectorBits(universe, node, taskParams, nodeAgent);
      assertFalse(input.getStopRootCollector());
    }
  }

  // The Aeon pipeline alone keeps the collector running: it gets its config, and is not stopped.
  @Test
  public void testAeonPipelineAloneInstallsPackageAndConfig() {
    when(mockConfigGenerator.needsCollector(any(), any())).thenReturn(true);
    InstallOtelCollectorInput input =
        payload.setupInstallOtelCollectorBits(
            universe, node, params(true, new TelemetryConfig()), nodeAgent);

    assertFalse(input.getDisableCollector());
    assertFalse(input.getRefreshScriptOnly());
    assertFalse(input.getOtelColPackagePath().isEmpty());
    assertTrue(input.getOtelColConfigFile().endsWith("otel-collector-config.yml"));
    verify(mockConfigGenerator)
        .generateConfigFile(any(), any(), any(), any(), any(), anyInt(), any(), eq(true));
  }

  // With no collector, the install would upload the package. Only the purge refresh may run.
  @Test
  public void testCollectorNotInstalledRejectsInstall() {
    assertThrows(
        IllegalArgumentException.class,
        () ->
            payload.setupInstallOtelCollectorBits(
                universe, node, params(false, new TelemetryConfig()), nodeAgent));
    verify(mockNodeAgentClient, never()).uploadFile(any(), any(), any(), any(), anyInt(), any());
  }

  private TelemetryConfig auditTelemetryConfig() {
    YSQLAuditConfig ysqlAuditConfig = new YSQLAuditConfig();
    ysqlAuditConfig.setLogRetentionDays(7);
    YCQLAuditConfig ycqlAuditConfig = new YCQLAuditConfig();
    ycqlAuditConfig.setLogLevel(YCQLAuditConfig.YCQLAuditLogLevel.WARNING);
    ycqlAuditConfig.setLogRetentionDays(3);
    AuditLogConfig auditLogConfig = new AuditLogConfig();
    auditLogConfig.setYsqlAuditConfig(ysqlAuditConfig);
    auditLogConfig.setYcqlAuditConfig(ycqlAuditConfig);
    TelemetryConfig telemetryConfig = new TelemetryConfig();
    telemetryConfig.setAuditLogConfig(auditLogConfig);
    return telemetryConfig;
  }

  // The refresh carries the audit settings with or without a collector, and from every caller.
  @Test
  public void testRefreshLogPurgeCarriesAuditSettings() {
    when(mockConfigGenerator.generateAuditLineStartEre(any())).thenReturn("^[0-9]{4}");
    AnsibleConfigureServers.Params ansibleParams = new AnsibleConfigureServers.Params();
    ansibleParams.nodeName = node.nodeName;
    ansibleParams.setUniverseUUID(universe.getUniverseUUID());
    ansibleParams.azUuid = node.azUuid;
    ansibleParams.otelCollectorEnabled = true;
    ansibleParams.telemetryConfig = auditTelemetryConfig();
    for (NodeTaskParams taskParams :
        List.of(
            params(false, auditTelemetryConfig()),
            params(true, auditTelemetryConfig()),
            ansibleParams)) {
      RefreshLogPurgeInput input = payload.setupRefreshLogPurgeBits(universe, node, taskParams);
      assertEquals(
          Util.getProviderForNode(node, universe.getUniverseDetails().getPrimaryCluster())
              .getYbHome(),
          input.getYbHomeDir());
      assertEquals("WARNING", input.getYcqlAuditLogLevel());
      assertEquals(7, input.getYsqlAuditLogRetentionDays());
      assertEquals(3, input.getYcqlAuditLogRetentionDays());
      assertEquals("^[0-9]{4}", input.getYsqlAuditLineStartRegex());
    }
    verify(mockNodeAgentClient, never()).uploadFile(any(), any(), any(), any(), anyInt(), any());
  }

  // A node agent not on the YBA version refreshes the purge script in the install, from these.
  @Test
  public void testInstallCarriesAuditSettingsOnlyForOlderNodeAgent() {
    InstallOtelCollectorInput older =
        payload.setupInstallOtelCollectorBits(
            universe, node, params(true, auditTelemetryConfig()), nodeAgent("2025.2.0.0-b1"));
    assertFalse(older.getRefreshScriptOnly());
    assertEquals("WARNING", older.getYcqlAuditLogLevel());
    assertEquals(7, older.getYsqlAuditLogRetentionDays());
    assertEquals(3, older.getYcqlAuditLogRetentionDays());
    // A current agent refreshes through RefreshLogPurge; set fields would refresh twice.
    InstallOtelCollectorInput current =
        payload.setupInstallOtelCollectorBits(
            universe, node, params(true, auditTelemetryConfig()), nodeAgent);
    assertEquals("", current.getYcqlAuditLogLevel());
    assertEquals(0, current.getYsqlAuditLogRetentionDays());
    assertEquals(0, current.getYcqlAuditLogRetentionDays());
    assertEquals("", current.getYsqlAuditLineStartRegex());
  }

  // An agent built before refreshScriptOnly reads it as a full install with no package. When an
  // install ran, the older agent already refreshed, so nothing more is sent.
  @Test
  public void testRefreshLogPurgeOnOlderNodeAgentAfterInstallSendsNothing() {
    AnsibleConfigureServers.Params ansibleParams = new AnsibleConfigureServers.Params();
    ansibleParams.nodeName = node.nodeName;
    ansibleParams.setUniverseUUID(universe.getUniverseUUID());
    ansibleParams.azUuid = node.azUuid;
    ansibleParams.otelCollectorEnabled = true;
    for (NodeTaskParams taskParams : List.of(params(true, auditTelemetryConfig()), ansibleParams)) {
      payload.runRefreshLogPurge(nodeAgent("2025.2.0.0-b1"), universe, node, taskParams);
    }
    verify(mockNodeAgentClient, never()).runInstallOtelCollector(any(), any(), any());
    verify(mockNodeAgentClient, never()).runRefreshLogPurge(any(), any(), any());
  }

  @Test
  public void testRefreshLogPurgeOnCurrentNodeAgentUsesRefreshTask() {
    payload.runRefreshLogPurge(nodeAgent, universe, node, params(false, auditTelemetryConfig()));
    verify(mockNodeAgentClient).runRefreshLogPurge(eq(nodeAgent), any(), eq("yugabyte"));
    verify(mockNodeAgentClient, never()).runInstallOtelCollector(any(), any(), any());
  }

  // A node agent whose upgrade did not happen lacks the RefreshLogPurge task.
  @Test
  public void testRefreshLogPurgeOnOlderNodeAgentUsesRefreshOnlyInstall() {
    NodeAgent olderNodeAgent = nodeAgent("2026.1.0.0-b5");
    payload.runRefreshLogPurge(
        olderNodeAgent, universe, node, params(false, auditTelemetryConfig()));
    ArgumentCaptor<InstallOtelCollectorInput> input =
        ArgumentCaptor.forClass(InstallOtelCollectorInput.class);
    verify(mockNodeAgentClient)
        .runInstallOtelCollector(eq(olderNodeAgent), input.capture(), eq("yugabyte"));
    verify(mockNodeAgentClient, never()).runRefreshLogPurge(any(), any(), any());
    assertTrue(input.getValue().getRefreshScriptOnly());
    assertEquals("WARNING", input.getValue().getYcqlAuditLogLevel());
    assertEquals(7, input.getValue().getYsqlAuditLogRetentionDays());
    assertEquals(3, input.getValue().getYcqlAuditLogRetentionDays());
    assertEquals("", input.getValue().getOtelColPackagePath());
  }

  // An unknown params type has no telemetry config, so a refresh would turn audit retention off.
  @Test
  public void testUnknownParamsTypeRejectsRefresh() {
    NodeTaskParams params = new NodeTaskParams();
    params.nodeName = node.nodeName;
    assertThrows(
        IllegalArgumentException.class,
        () -> payload.runOtelCollectorAndLogPurge(nodeAgent, universe, node, params));
    verify(mockNodeAgentClient, never()).runRefreshLogPurge(any(), any(), any());
    verify(mockNodeAgentClient, never()).runInstallOtelCollector(any(), any(), any());
  }

  @Test
  public void testRefreshLogPurgeWithoutAuditConfigTurnsAuditOff() {
    RefreshLogPurgeInput input =
        payload.setupRefreshLogPurgeBits(universe, node, params(false, null));
    assertEquals("NONE", input.getYcqlAuditLogLevel());
    assertEquals(0, input.getYsqlAuditLogRetentionDays());
    assertEquals(0, input.getYcqlAuditLogRetentionDays());
  }

  @Test
  public void testEnabledExportInstallsPackageAndConfig() {
    InstallOtelCollectorInput input =
        payload.setupInstallOtelCollectorBits(
            universe, node, params(true, metricsExportTelemetryConfig()), nodeAgent);

    assertFalse(input.getDisableCollector());
    assertFalse(input.getOtelColPackagePath().isEmpty());
    assertTrue(input.getOtelColConfigFile().endsWith("otel-collector-config.yml"));
    assertTrue(input.getOtelColSecretEnvMap().containsValue("apiKey"));
    // One upload for the package, one for the config file.
    verify(mockNodeAgentClient, times(2))
        .uploadFile(eq(nodeAgent), any(), anyString(), any(), anyInt(), any());
  }

  @Test
  public void oldNodeAgentWithSecretEnvFails() {
    assertThrows(
        IllegalStateException.class,
        () ->
            NodeAgentRpcPayload.checkNodeAgentReadsSecretEnv(
                nodeAgent("2026.1.0.0-b5"), SECRET_ENV));
  }

  @Test
  public void nodeAgentWithoutVersionWithSecretEnvFails() {
    assertThrows(
        IllegalStateException.class,
        () -> NodeAgentRpcPayload.checkNodeAgentReadsSecretEnv(nodeAgent(null), SECRET_ENV));
  }

  @Test
  public void oldNodeAgentWithoutSecretEnvPasses() {
    NodeAgentRpcPayload.checkNodeAgentReadsSecretEnv(
        nodeAgent("2026.1.0.0-b5"), Collections.emptyMap());
  }

  @Test
  public void upgradedNodeAgentWithSecretEnvPasses() {
    NodeAgentRpcPayload.checkNodeAgentReadsSecretEnv(nodeAgent("2026.2.0.0-b10"), SECRET_ENV);
  }

  @Test
  public void ociSourceCarriesTheProviderIdentityDomain() {
    String url = "https://idcs-abc123.identity.oraclecloud.com";
    Provider provider = ModelFactory.ociProvider(ModelFactory.testCustomer());
    OCICloudInfo info = CloudInfoInterface.get(provider);
    info.ociIdentityDomainUrl = url;
    assertEquals(url, NodeAgentRpcPayload.ociSource(provider).getIdentityDomainUrl());
    // Without the domain a node on OCI cannot get an identity.
    info.ociIdentityDomainUrl = " ";
    assertThrows(RuntimeException.class, () -> NodeAgentRpcPayload.ociSource(provider));
  }

  @Test
  public void unknownExporterFailsWithBadRequest() {
    TelemetryProviderService telemetryProviderService = mock(TelemetryProviderService.class);
    when(telemetryProviderService.getOrBadRequest(any(UUID.class))).thenCallRealMethod();
    NodeAgentRpcPayload payload =
        new NodeAgentRpcPayload(
            null, null, null, null, telemetryProviderService, null, null, null, null);
    UUID exporterUUID = UUID.randomUUID();
    UniverseLogsExporterConfig exporterConfig = new UniverseLogsExporterConfig();
    exporterConfig.setExporterUuid(exporterUUID);
    AuditLogConfig auditLogConfig = new AuditLogConfig();
    auditLogConfig.setUniverseLogsExporterConfig(List.of(exporterConfig));
    TelemetryConfig telemetryConfig = new TelemetryConfig();
    telemetryConfig.setAuditLogConfig(auditLogConfig);
    PlatformServiceException e =
        assertThrows(PlatformServiceException.class, () -> payload.getVmExporters(telemetryConfig));
    assertEquals("Invalid Telemetry Provider UUID: " + exporterUUID, e.getMessage());
  }
}
