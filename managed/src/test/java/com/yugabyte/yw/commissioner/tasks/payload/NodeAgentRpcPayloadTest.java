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
import static org.mockito.Mockito.mockStatic;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.times;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;

import com.typesafe.config.Config;
import com.yugabyte.yw.cloud.PublicCloudConstants.Architecture;
import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.commissioner.tasks.params.NodeTaskParams;
import com.yugabyte.yw.commissioner.tasks.subtasks.AnsibleConfigureServers;
import com.yugabyte.yw.commissioner.tasks.subtasks.ManageCloudFederation;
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
import com.yugabyte.yw.models.helpers.CrossCloudFederationDirections;
import com.yugabyte.yw.models.helpers.CrossCloudFederationTarget;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.TelemetryProviderService;
import com.yugabyte.yw.models.helpers.exporters.audit.AuditLogConfig;
import com.yugabyte.yw.models.helpers.exporters.audit.UniverseLogsExporterConfig;
import com.yugabyte.yw.models.helpers.exporters.metrics.MetricsExportConfig;
import com.yugabyte.yw.models.helpers.exporters.metrics.UniverseMetricsExporterConfig;
import com.yugabyte.yw.models.helpers.provider.OCICloudInfo;
import com.yugabyte.yw.models.helpers.telemetry.DataDogConfig;
import com.yugabyte.yw.models.helpers.telemetry.ProviderType;
import com.yugabyte.yw.nodeagent.ConfigureCloudFederationInput;
import com.yugabyte.yw.nodeagent.InstallOtelCollectorInput;
import java.nio.file.Paths;
import java.util.Arrays;
import java.util.Collections;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.UUID;
import org.junit.After;
import org.junit.Before;
import org.junit.Test;
import org.mockito.MockedStatic;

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
    assertFalse(input.getRefreshScriptOnly());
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

  @Test
  public void testCollectorNotInstalledUsesRefreshOnly() {
    InstallOtelCollectorInput input =
        payload.setupInstallOtelCollectorBits(
            universe, node, params(false, new TelemetryConfig()), nodeAgent);

    assertTrue(input.getRefreshScriptOnly());
    assertFalse(input.getDisableCollector());
    verify(mockNodeAgentClient, never()).uploadFile(any(), any(), any(), any(), anyInt(), any());
  }

  @Test
  public void testEnabledExportInstallsPackageAndConfig() {
    InstallOtelCollectorInput input =
        payload.setupInstallOtelCollectorBits(
            universe, node, params(true, metricsExportTelemetryConfig()), nodeAgent);

    assertFalse(input.getDisableCollector());
    assertFalse(input.getRefreshScriptOnly());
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
  public void federationInputRepeatsTheTargetInTheOldFieldsOnlyWhenThereIsOne() {
    String audience = "//iam.googleapis.com/projects/1/providers/a";
    CrossCloudFederationTarget gcs = CrossCloudFederationTarget.of(CloudType.gcp, audience, null);
    CrossCloudFederationTarget s3 =
        CrossCloudFederationTarget.of(CloudType.aws, audience, "arn:aws:iam::123456789012:role/r");
    // No cloud pair in the list gives one node two targets yet.
    try (MockedStatic<CrossCloudFederationDirections> directions =
        mockStatic(CrossCloudFederationDirections.class)) {
      directions
          .when(() -> CrossCloudFederationDirections.isSupported(eq(CloudType.gcp), any()))
          .thenReturn(true);
      ConfigureCloudFederationInput one = federationInput(s3);
      assertEquals(ConfigureCloudFederationInput.CloudProvider.AWS, one.getTargetCloud());
      assertEquals(one.getTargets(0).getS3(), one.getS3());
      ConfigureCloudFederationInput two = federationInput(gcs, s3);
      assertEquals(2, two.getTargetsCount());
      assertEquals(audience, two.getTargets(0).getGcs().getAudience());
      assertEquals(
          ConfigureCloudFederationInput.CloudProvider.CLOUD_PROVIDER_UNSPECIFIED,
          two.getTargetCloud());
      assertEquals(ConfigureCloudFederationInput.ConfigCase.CONFIG_NOT_SET, two.getConfigCase());
    }
  }

  private ConfigureCloudFederationInput federationInput(CrossCloudFederationTarget... targets) {
    return payload.setupConfigureCloudFederationBits(
        universe,
        node,
        new ManageCloudFederation.Params(),
        CloudType.gcp,
        Arrays.asList(targets),
        nodeAgent);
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
