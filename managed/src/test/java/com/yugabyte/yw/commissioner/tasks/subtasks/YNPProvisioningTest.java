// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks.subtasks;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNotNull;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyString;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.lenient;
import static org.mockito.Mockito.when;
import static play.inject.Bindings.bind;

import com.fasterxml.jackson.core.type.TypeReference;
import com.fasterxml.jackson.databind.JsonNode;
import com.fasterxml.jackson.databind.ObjectMapper;
import com.typesafe.config.Config;
import com.typesafe.config.ConfigFactory;
import com.typesafe.config.ConfigValueFactory;
import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.commissioner.tasks.payload.YNPConfigGenerator;
import com.yugabyte.yw.common.ApiUtils;
import com.yugabyte.yw.common.CustomWsClientFactoryProvider;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ImageBundleUtil;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.NodeUniverseManager;
import com.yugabyte.yw.common.TestUtils;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.config.CustomerConfKeys;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.ProviderConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.CloudSpecificInfo;
import com.yugabyte.yw.models.helpers.CommonUtils;
import com.yugabyte.yw.models.helpers.DeviceInfo;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.PlacementInfo;
import java.lang.reflect.Field;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.time.Duration;
import java.util.ArrayList;
import java.util.Collections;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.UUID;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.mockito.Mock;
import org.mockito.junit.MockitoJUnitRunner;
import play.Application;

@RunWith(MockitoJUnitRunner.class)
public class YNPProvisioningTest extends FakeDBApplication {

  @Mock private BaseTaskDependencies baseTaskDependencies;

  @Mock private NodeUniverseManager nodeUniverseManager;

  @Mock private RuntimeConfGetter confGetter;
  private YNPConfigGenerator ynpConfigGenerator;

  @Mock ImageBundleUtil mockImageBundleUtil;

  private Customer customer;
  private Provider provider;
  private YNPProvisioning ynpProvisioning;
  private ObjectMapper objectMapper;

  @Before
  public void setUp() {
    customer = ModelFactory.testCustomer();
    provider = ModelFactory.awsProvider(customer);
    objectMapper = new ObjectMapper();

    // Set up mock behavior for CloudQueryHelper from FakeDBApplication
    lenient()
        .when(
            mockCloudQueryHelper.getDeviceNames(
                any(), any(), anyString(), any(), any(), anyString()))
        .thenReturn(List.of("/dev/sdb", "/dev/sdc"));
    when(baseTaskDependencies.getConfGetter()).thenReturn(confGetter);
    when(confGetter.getConfForScope(any(Provider.class), eq(ProviderConfKeys.ybUserHomeOverride)))
        .thenReturn("");
    when(confGetter.getGlobalConf(GlobalConfKeys.nodeAgentServerRequestLogLevel)).thenReturn(0);
    setYbaFipsEnabled(false);
    ynpConfigGenerator =
        new YNPConfigGenerator(
            confGetter, mockCloudQueryHelper, mockImageBundleUtil, mockFileHelperService);
    ynpProvisioning = new YNPProvisioning(baseTaskDependencies, ynpConfigGenerator);
  }

  private void setYbaFipsEnabled(boolean fipsEnabled) {
    Config staticConf = ConfigFactory.parseMap(Map.of(CommonUtils.FIPS_ENABLED, fipsEnabled));
    lenient().when(confGetter.getStaticConf()).thenReturn(staticConf);
  }

  private void setTaskParams(YNPProvisioning.Params params) throws Exception {
    // taskParams is in AbstractTaskBase, which is 3 levels up in the hierarchy:
    // YNPProvisioning -> NodeTaskBase -> UniverseDefinitionTaskBase -> UniverseTaskBase ->
    // AbstractTaskBase
    Class<?> clazz = ynpProvisioning.getClass();
    while (clazz != null && !clazz.getSimpleName().equals("AbstractTaskBase")) {
      clazz = clazz.getSuperclass();
    }
    if (clazz != null) {
      Field taskParamsField = clazz.getDeclaredField("taskParams");
      taskParamsField.setAccessible(true);
      taskParamsField.set(ynpProvisioning, params);
    } else {
      throw new RuntimeException("Could not find AbstractTaskBase class");
    }
  }

  @Override
  protected Application provideApplication() {
    // Set up mocks before building the application (provideApplication is called before @Before)
    // Use lenient() to avoid strict stubbing issues during application initialization
    // Mock getConfForScope calls - typed per key since getConfForScope is generic and a blanket
    // any() stub would return the wrong type for Boolean/Integer-typed keys.
    lenient()
        .when(
            confGetter.getConfForScope(
                any(Provider.class), eq(ProviderConfKeys.enableCgroupConfiguration)))
        .thenReturn(false);
    lenient()
        .when(
            confGetter.getConfForScope(
                any(Provider.class), eq(ProviderConfKeys.remoteTmpDirectory)))
        .thenReturn("/tmp");
    lenient()
        .when(
            confGetter.getConfForScope(
                any(Provider.class), eq(ProviderConfKeys.useSystemLevelSystemd)))
        .thenReturn(false);
    lenient()
        .when(
            confGetter.getConfForScope(any(Provider.class), eq(ProviderConfKeys.minHomeDirSpaceGb)))
        .thenReturn(5);
    lenient()
        .when(
            confGetter.getConfForScope(
                any(Provider.class), eq(ProviderConfKeys.minMountPointDirSpaceGb)))
        .thenReturn(5);
    lenient()
        .when(
            confGetter.getConfForScope(any(Provider.class), eq(ProviderConfKeys.minTempDirSpaceGb)))
        .thenReturn(5);
    lenient()
        .when(
            confGetter.getConfForScope(
                any(Provider.class), eq(ProviderConfKeys.minPrometheusSpaceGb)))
        .thenReturn(5);
    lenient()
        .when(
            confGetter.getConfForScope(
                any(Customer.class), eq(CustomerConfKeys.enableEarlyoomFeature)))
        .thenReturn(false);

    // Mock getGlobalConf calls needed by NodeAgentClient and other classes
    lenient()
        .when(confGetter.getGlobalConf(eq(GlobalConfKeys.nodeAgentConnectionCacheSize)))
        .thenReturn(100);
    lenient()
        .when(confGetter.getGlobalConf(eq(GlobalConfKeys.nodeAgentIgnoreConnectionCacheSize)))
        .thenReturn(false);
    lenient()
        .when(confGetter.getGlobalConf(eq(GlobalConfKeys.nodeAgentTokenLifetime)))
        .thenReturn(Duration.ofHours(1));
    lenient()
        .when(confGetter.getGlobalConf(eq(GlobalConfKeys.nodeAgentEnableMessageCompression)))
        .thenReturn(false);
    lenient()
        .when(confGetter.getGlobalConf(eq(GlobalConfKeys.nodeAgentConnectTimeout)))
        .thenReturn(Duration.ofSeconds(30));
    lenient()
        .when(confGetter.getGlobalConf(eq(GlobalConfKeys.nodeAgentIdleConnectionTimeout)))
        .thenReturn(Duration.ofMinutes(5));
    lenient()
        .when(confGetter.getGlobalConf(eq(GlobalConfKeys.nodeAgentConnectionKeepAliveTime)))
        .thenReturn(Duration.ofSeconds(10));
    lenient()
        .when(confGetter.getGlobalConf(eq(GlobalConfKeys.nodeAgentConnectionKeepAliveTimeout)))
        .thenReturn(Duration.ofSeconds(10));
    lenient()
        .when(confGetter.getGlobalConf(eq(GlobalConfKeys.nodeAgentDescribePollDeadline)))
        .thenReturn(Duration.ofSeconds(2));
    lenient()
        .when(confGetter.getGlobalConf(eq(GlobalConfKeys.accessLogExcludeRegex)))
        .thenReturn(Collections.emptyList());
    lenient()
        .when(confGetter.getGlobalConf(eq(GlobalConfKeys.pitrListSnapshotSchedulesCacheTtlMs)))
        .thenReturn(60_000);
    lenient()
        .when(
            confGetter.getGlobalConf(eq(GlobalConfKeys.pitrListSnapshotSchedulesCacheMaxUniverses)))
        .thenReturn(100);

    // Mock getGlobalConf() without parameters - needed by QueryHelper
    // Create a real Config with the required value to avoid ClassCastException
    Config realConfig =
        ConfigFactory.empty()
            .withValue(
                Util.LIVE_QUERY_TIMEOUTS,
                ConfigValueFactory.fromMap(
                    java.util.Map.of(
                        "timeout", "30s",
                        "requestTimeout", "30s",
                        "connectionTimeout", "30s")));
    lenient().doReturn(realConfig).when(confGetter).getGlobalConf();

    // Use FakeDBApplication's provideApplication which already mocks YbcUpgrade, HealthChecker,
    // etc.
    // and add our specific overrides
    // Note: CloudQueryHelper and FileHelperService are already bound by FakeDBApplication
    return super.provideApplication(
        app ->
            app.overrides(bind(RuntimeConfGetter.class).toInstance(confGetter))
                .overrides(
                    bind(com.yugabyte.yw.common.CustomWsClientFactory.class)
                        .toProvider(CustomWsClientFactoryProvider.class)));
  }

  private JsonNode generateYnpConfig(
      Universe universe,
      NodeDetails node,
      Provider testProvider,
      boolean isSoftwarePresent,
      boolean isDataPresent)
      throws Exception {
    YNPProvisioning.Params params = new YNPProvisioning.Params();
    params.setUniverseUUID(universe.getUniverseUUID());
    params.nodeName = node.nodeName;
    params.deviceInfo = new DeviceInfo();
    params.deviceInfo.numVolumes = 1;
    params.isSoftwarePresent = isSoftwarePresent;
    params.isDataPresent = isDataPresent;
    setTaskParams(params);

    Path tempFile = Files.createTempFile("ynp-test-precheck-", ".json");
    Path nodeAgentHome = Paths.get("/tmp/node-agent");
    when(mockFileHelperService.createTempFile(anyString(), anyString())).thenReturn(tempFile);
    ynpProvisioning.generateProvisionConfig(universe, node, testProvider, nodeAgentHome, null);

    JsonNode rootNode = objectMapper.readTree(Files.readAllBytes(tempFile));
    Files.deleteIfExists(tempFile);
    return rootNode.get("ynp");
  }

  private void verifyCommunicationPorts(JsonNode primaryRoot, Map<String, Integer> expectedPorts) {
    JsonNode portsNode = primaryRoot.get("ynp").get("communication_ports");
    for (Map.Entry<String, Integer> entry : expectedPorts.entrySet()) {
      assertEquals(
          String.valueOf(expectedPorts.get(entry.getKey())), portsNode.get(entry.getKey()));
    }
  }

  @Test
  public void testNodeExporterPortComesFromNodeDuringPortChangingEdit() throws Exception {
    Universe universe = ModelFactory.createUniverse("test-universe-ne-port", customer.getId());
    Universe.saveDetails(
        universe.getUniverseUUID(), ApiUtils.mockUniverseUpdater("host", CloudType.aws));
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    // The universe still holds the old port, as it does until UpdateUniverseCommunicationPorts
    // runs at the end of an Edit Universe that changes the port.
    assertEquals(9300, universe.getUniverseDetails().communicationPorts.nodeExporterPort);

    NodeDetails node = universe.getNodes().iterator().next();
    // The new node is provisioned with the new port.
    node.nodeExporterPort = 9302;
    node.cloudInfo = new CloudSpecificInfo();
    node.cloudInfo.cloud = "aws";
    node.cloudInfo.private_ip = "10.0.0.1";
    node.cloudInfo.region = "us-west-2";
    node.cloudInfo.instance_type = "m5.large";

    UserIntent userIntent = universe.getUniverseDetails().getPrimaryCluster().userIntent;
    DeviceInfo deviceInfo = new DeviceInfo();
    deviceInfo.numVolumes = 2;
    TestUtils.getProviderInitializerForTests(userIntent, provider.getUuid())
        .setProviderType(CloudType.aws)
        .setDeviceInfo(deviceInfo);

    JsonNode ynpNode = generateYnpConfig(universe, node, provider, false, false);
    assertEquals("9302", ynpNode.get("node_exporter_port").asText());
  }

  @Test
  public void testGetProvisionArgumentsWithPrimaryCluster() throws Exception {
    // Create universe with primary cluster
    Universe universe = ModelFactory.createUniverse("test-universe", customer.getId());
    Universe.saveDetails(
        universe.getUniverseUUID(), ApiUtils.mockUniverseUpdater("host", CloudType.aws));
    Map<String, Integer> expectedCommunicationPorts = new HashMap<>();
    expectedCommunicationPorts.put("master_http_port", 1);
    expectedCommunicationPorts.put("master_rpc_port", 2);
    expectedCommunicationPorts.put("tserver_http_port", 3);
    expectedCommunicationPorts.put("tserver_rpc_port", 4);
    expectedCommunicationPorts.put("yb_controller_http_port", 5);
    expectedCommunicationPorts.put("yb_controller_rpc_port", 6);
    expectedCommunicationPorts.put("ycql_server_http_port", 7);
    expectedCommunicationPorts.put("ycql_server_rpc_port", 8);
    expectedCommunicationPorts.put("ysql_server_http_port", 9);
    expectedCommunicationPorts.put("ysql_server_rpc_port", 10);
    expectedCommunicationPorts.put("node_exporter_port", 11);
    Universe.saveDetails(
        universe.getUniverseUUID(),
        u -> {
          UniverseDefinitionTaskParams details = u.getUniverseDetails();
          details.communicationPorts.masterHttpPort =
              expectedCommunicationPorts.get("master_http_port");
          details.communicationPorts.masterRpcPort =
              expectedCommunicationPorts.get("master_rpc_port");
          details.communicationPorts.tserverHttpPort =
              expectedCommunicationPorts.get("tserver_http_port");
          details.communicationPorts.tserverRpcPort =
              expectedCommunicationPorts.get("tserver_rpc_port");
          details.communicationPorts.ybControllerHttpPort =
              expectedCommunicationPorts.get("yb_controller_http_port");
          details.communicationPorts.ybControllerrRpcPort =
              expectedCommunicationPorts.get("yb_controller_rpc_port");
          details.communicationPorts.yqlServerHttpPort =
              expectedCommunicationPorts.get("ycql_server_http_port");
          details.communicationPorts.ysqlServerRpcPort =
              expectedCommunicationPorts.get("ycql_server_rpc_port");
          details.communicationPorts.ysqlServerHttpPort =
              expectedCommunicationPorts.get("ysql_server_http_port");
          details.communicationPorts.ysqlServerRpcPort =
              expectedCommunicationPorts.get("ysql_server_rpc_port");
          details.communicationPorts.nodeExporterPort =
              expectedCommunicationPorts.get("node_exporter_port");
        });

    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();

    // Get a node from primary cluster
    NodeDetails primaryNode = universe.getNodes().iterator().next();
    UUID primaryClusterUuid = universeDetails.getPrimaryCluster().uuid;
    assertEquals(primaryClusterUuid, primaryNode.placementUuid);

    // Set up task params
    YNPProvisioning.Params params = new YNPProvisioning.Params();
    params.setUniverseUUID(universe.getUniverseUUID());
    params.nodeName = primaryNode.nodeName;
    params.isYbPrebuiltImage = false;
    params.deviceInfo = new DeviceInfo();
    params.deviceInfo.numVolumes = 2;
    setTaskParams(params);

    // Set up node with cloud info
    primaryNode.cloudInfo = new CloudSpecificInfo();
    primaryNode.cloudInfo.cloud = "aws";
    primaryNode.cloudInfo.private_ip = "10.0.0.1";
    primaryNode.cloudInfo.region = "us-west-2";
    primaryNode.cloudInfo.instance_type = "m5.large";

    // Set primary cluster user intent with clockbound
    UserIntent primaryUserIntent = universeDetails.getPrimaryCluster().userIntent;
    primaryUserIntent.setUseClockbound(true);
    // Set device info on user intent (required for getDeviceInfoForNode)
    DeviceInfo deviceInfo = new DeviceInfo();
    deviceInfo.numVolumes = 2;
    TestUtils.getProviderInitializerForTests(primaryUserIntent, provider.getUuid())
        .setProviderType(CloudType.aws)
        .setDeviceInfo(deviceInfo);

    // Create temp file for output
    Path tempFile = Files.createTempFile("ynp-test-primary-", ".json");
    Path nodeAgentHome = Paths.get("/tmp/node-agent");
    when(mockFileHelperService.createTempFile(anyString(), anyString())).thenReturn(tempFile);
    // Call the method
    ynpProvisioning.generateProvisionConfig(universe, primaryNode, provider, nodeAgentHome, null);

    // Verify the JSON file was created and contains expected data
    assertTrue(Files.exists(tempFile));
    JsonNode rootNode = objectMapper.readTree(Files.readAllBytes(tempFile));

    // Verify ynp node
    JsonNode ynpNode = rootNode.get("ynp");
    assertNotNull(ynpNode);
    assertEquals("10.0.0.1", ynpNode.get("node_ip").asText());
    assertEquals(false, ynpNode.get("is_install_node_agent").asBoolean());
    assertEquals(true, ynpNode.get("is_configure_clockbound").asBoolean());
    assertEquals(false, ynpNode.get("is_yb_prebuilt_image").asBoolean());

    // Verify extra node
    JsonNode extraNode = rootNode.get("extra");
    assertNotNull(extraNode);
    assertEquals("aws", extraNode.get("cloud_type").asText());
    assertEquals("/tmp/node-agent/thirdparty", extraNode.get("package_path").asText());
    assertTrue(extraNode.path("path_to_uuid_mapping").isMissingNode());

    // Clean up
    Files.deleteIfExists(tempFile);
  }

  @Test
  public void testPathToUuidMappingIncludedInConfig() throws Exception {
    Universe universe = ModelFactory.createUniverse("test-universe", customer.getId());
    Universe.saveDetails(
        universe.getUniverseUUID(), ApiUtils.mockUniverseUpdater("host", CloudType.aws));
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    NodeDetails primaryNode = universe.getNodes().iterator().next();

    Map<String, String> pathToUuid = new HashMap<>();
    pathToUuid.put("/mnt/d0", "11111111-1111-1111-1111-111111111111");
    pathToUuid.put("/mnt/d1", "22222222-2222-2222-2222-222222222222");

    YNPProvisioning.Params params = new YNPProvisioning.Params();
    params.setUniverseUUID(universe.getUniverseUUID());
    params.nodeName = primaryNode.nodeName;
    params.isYbPrebuiltImage = false;
    params.deviceInfo = new DeviceInfo();
    params.deviceInfo.numVolumes = 2;
    params.pathToUUIDMapping = pathToUuid;
    setTaskParams(params);

    primaryNode.cloudInfo = new CloudSpecificInfo();
    primaryNode.cloudInfo.cloud = "aws";
    primaryNode.cloudInfo.private_ip = "10.0.0.1";
    primaryNode.cloudInfo.region = "us-west-2";
    primaryNode.cloudInfo.instance_type = "m5.large";

    UserIntent primaryUserIntent = universe.getUniverseDetails().getPrimaryCluster().userIntent;
    primaryUserIntent.providerType = CloudType.aws;
    primaryUserIntent.provider = provider.getUuid().toString();
    primaryUserIntent.deviceInfo = new DeviceInfo();
    primaryUserIntent.deviceInfo.numVolumes = 2;

    Path tempFile = Files.createTempFile("ynp-test-mapping-", ".json");
    Path nodeAgentHome = Paths.get("/tmp/node-agent");
    when(mockFileHelperService.createTempFile(anyString(), anyString())).thenReturn(tempFile);

    ynpProvisioning.generateProvisionConfig(universe, primaryNode, provider, nodeAgentHome, null);

    JsonNode rootNode = objectMapper.readTree(Files.readAllBytes(tempFile));
    String encoded = rootNode.get("extra").get("path_to_uuid_mapping").asText();
    assertTrue(encoded.contains("/mnt/d0=11111111-1111-1111-1111-111111111111"));
    assertTrue(encoded.contains("/mnt/d1=22222222-2222-2222-2222-222222222222"));

    Files.deleteIfExists(tempFile);
  }

  @Test
  public void testDetachedNodeConfigTakesFipsFromYba() {
    // A node checked without a universe (adding it to an on-prem provider) has only YBA's own FIPS
    // mode to go by, and a FIPS YBA allows nothing but FIPS universes.
    YNPConfigGenerator.ConfigParams params =
        YNPConfigGenerator.ConfigParams.builder()
            .nodeAgentHome(Paths.get("/tmp/node-agent"))
            .provider(provider)
            .build();

    assertEquals(
        false,
        ynpConfigGenerator.generateConfig(params).get("ynp").get("is_fips_enabled").asBoolean());

    setYbaFipsEnabled(true);
    assertEquals(
        true,
        ynpConfigGenerator.generateConfig(params).get("ynp").get("is_fips_enabled").asBoolean());
  }

  @Test
  public void testConfigTakesNodeAgentTlsCipherSuitesFromYba() {
    YNPConfigGenerator.ConfigParams params =
        YNPConfigGenerator.ConfigParams.builder()
            .nodeAgentHome(Paths.get("/tmp/node-agent"))
            .provider(provider)
            .build();
    // Empty means the default.
    when(confGetter.getGlobalConf(GlobalConfKeys.nodeAgentServerAllowedTlsCiphers))
        .thenReturn(List.of());
    JsonNode ciphers =
        ynpConfigGenerator.generateConfig(params).get("ynp").get("node_agent_tls_cipher_suites");
    assertTrue(ciphers.isArray());
    assertEquals(0, ciphers.size());

    when(confGetter.getGlobalConf(GlobalConfKeys.nodeAgentServerAllowedTlsCiphers))
        .thenReturn(
            List.of(
                "TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256", " TLS_ECDHE_RSA_WITH_AES_256_GCM_SHA384"));
    ciphers =
        ynpConfigGenerator.generateConfig(params).get("ynp").get("node_agent_tls_cipher_suites");
    assertEquals(
        List.of("TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256", "TLS_ECDHE_RSA_WITH_AES_256_GCM_SHA384"),
        Util.OBJECT_MAPPER.convertValue(ciphers, new TypeReference<List<String>>() {}));
  }

  @Test
  public void testUniverseConfigTakesFipsFromUniverse() {
    Universe universe = ModelFactory.createUniverse("fips-universe", customer.getId());
    universe =
        Universe.saveDetails(
            universe.getUniverseUUID(),
            u -> {
              UniverseDefinitionTaskParams details = u.getUniverseDetails();
              details.fipsEnabled = true;
              u.setUniverseDetails(details);
            });
    YNPConfigGenerator.ConfigParams params =
        YNPConfigGenerator.ConfigParams.builder()
            .nodeAgentHome(Paths.get("/tmp/node-agent"))
            .provider(provider)
            .universe(universe)
            .build();

    assertEquals(
        true,
        ynpConfigGenerator.generateConfig(params).get("ynp").get("is_fips_enabled").asBoolean());
  }

  @Test
  public void testConfigureCgroupUsesPersistedFieldNotProviderConfig() throws Exception {
    // Legacy universe re-provisioning scenario: the universe was created on an older YBA before
    // cpu cgroup support, so isCpuCgroupConfigured is false, but the provider-level
    // enableCgroupConfiguration runtime config is true (the default). The generated config must
    // NOT enable configure_cgroup, otherwise YNP writes a systemd unit that references the
    // yb-tserver-cgroup-exec.sh wrapper which the ConfigureServer step never ships, and the DB
    // process fails to start.
    Universe universe = ModelFactory.createUniverse("test-universe", customer.getId());
    Universe.saveDetails(
        universe.getUniverseUUID(), ApiUtils.mockUniverseUpdater("host", CloudType.aws));
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();

    NodeDetails primaryNode = universe.getNodes().iterator().next();

    UserIntent primaryUserIntent = universeDetails.getPrimaryCluster().userIntent;
    primaryUserIntent.providerType = CloudType.aws;
    primaryUserIntent.provider = provider.getUuid().toString();
    primaryUserIntent.deviceInfo = new DeviceInfo();
    primaryUserIntent.deviceInfo.numVolumes = 1;
    // Legacy universe: field was never persisted.
    primaryUserIntent.setCpuCgroupConfigured(false);

    // Provider config wants cgroup, but it must be ignored for an existing universe.
    when(confGetter.getConfForScope(
            any(Provider.class), eq(ProviderConfKeys.enableCgroupConfiguration)))
        .thenReturn(true);

    primaryNode.cloudInfo = new CloudSpecificInfo();
    primaryNode.cloudInfo.cloud = "aws";
    primaryNode.cloudInfo.private_ip = "10.0.0.1";
    primaryNode.cloudInfo.region = "us-west-2";
    primaryNode.cloudInfo.instance_type = "m5.large";

    YNPProvisioning.Params params = new YNPProvisioning.Params();
    params.setUniverseUUID(universe.getUniverseUUID());
    params.nodeName = primaryNode.nodeName;
    params.deviceInfo = new DeviceInfo();
    params.deviceInfo.numVolumes = 1;
    // Existing universe node: not greenfield provisioning.
    params.isDataPresent = true;
    setTaskParams(params);

    Path tempFile = Files.createTempFile("ynp-test-cgroup-off-", ".json");
    Path nodeAgentHome = Paths.get("/tmp/node-agent");
    when(mockFileHelperService.createTempFile(anyString(), anyString())).thenReturn(tempFile);
    ynpProvisioning.generateProvisionConfig(universe, primaryNode, provider, nodeAgentHome, null);

    JsonNode rootNode = objectMapper.readTree(Files.readAllBytes(tempFile));
    assertEquals(false, rootNode.get("ynp").get("configure_cgroup").asBoolean());

    Files.deleteIfExists(tempFile);
  }

  @Test
  public void testConfigureCgroupEnabledWhenPersistedFieldTrue() throws Exception {
    // A universe created with cpu cgroup support persists isCpuCgroupConfigured=true. The generated
    // config must enable configure_cgroup so the systemd wrapper (shipped by ConfigureServer) is
    // used, independent of the provider-level enableCgroupConfiguration runtime config.
    Universe universe = ModelFactory.createUniverse("test-universe", customer.getId());
    Universe.saveDetails(
        universe.getUniverseUUID(), ApiUtils.mockUniverseUpdater("host", CloudType.aws));
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();

    NodeDetails primaryNode = universe.getNodes().iterator().next();

    UserIntent primaryUserIntent = universeDetails.getPrimaryCluster().userIntent;
    primaryUserIntent.providerType = CloudType.aws;
    primaryUserIntent.provider = provider.getUuid().toString();
    primaryUserIntent.deviceInfo = new DeviceInfo();
    primaryUserIntent.deviceInfo.numVolumes = 1;
    primaryUserIntent.setCpuCgroupConfigured(true);

    // Provider config is disabled (default mock), but the persisted field must still win.
    primaryNode.cloudInfo = new CloudSpecificInfo();
    primaryNode.cloudInfo.cloud = "aws";
    primaryNode.cloudInfo.private_ip = "10.0.0.1";
    primaryNode.cloudInfo.region = "us-west-2";
    primaryNode.cloudInfo.instance_type = "m5.large";

    YNPProvisioning.Params params = new YNPProvisioning.Params();
    params.setUniverseUUID(universe.getUniverseUUID());
    params.nodeName = primaryNode.nodeName;
    params.deviceInfo = new DeviceInfo();
    params.deviceInfo.numVolumes = 1;
    // Existing universe node: not greenfield provisioning.
    params.isDataPresent = true;
    setTaskParams(params);

    Path tempFile = Files.createTempFile("ynp-test-cgroup-on-", ".json");
    Path nodeAgentHome = Paths.get("/tmp/node-agent");
    when(mockFileHelperService.createTempFile(anyString(), anyString())).thenReturn(tempFile);
    ynpProvisioning.generateProvisionConfig(universe, primaryNode, provider, nodeAgentHome, null);

    JsonNode rootNode = objectMapper.readTree(Files.readAllBytes(tempFile));
    assertEquals(true, rootNode.get("ynp").get("configure_cgroup").asBoolean());

    Files.deleteIfExists(tempFile);
  }

  @Test
  public void testConfigureCgroupNewProvisioningFallsBackToProviderConfig() throws Exception {
    // Brand-new node provisioning (not re-provisioning): isCpuCgroupConfigured is not frozen yet,
    // so the decision must fall back to the provider-level enableCgroupConfiguration. This guards
    // against regressing new universe creation when the persisted flag is still false.
    Universe universe = ModelFactory.createUniverse("test-universe", customer.getId());
    Universe.saveDetails(
        universe.getUniverseUUID(), ApiUtils.mockUniverseUpdater("host", CloudType.aws));
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();

    NodeDetails primaryNode = universe.getNodes().iterator().next();

    UserIntent primaryUserIntent = universeDetails.getPrimaryCluster().userIntent;
    primaryUserIntent.providerType = CloudType.aws;
    primaryUserIntent.provider = provider.getUuid().toString();
    primaryUserIntent.deviceInfo = new DeviceInfo();
    primaryUserIntent.deviceInfo.numVolumes = 1;
    // Not frozen yet at provisioning time.
    primaryUserIntent.setCpuCgroupConfigured(false);

    // Provider config enables cgroup; new provisioning must honor it.
    when(confGetter.getConfForScope(
            any(Provider.class), eq(ProviderConfKeys.enableCgroupConfiguration)))
        .thenReturn(true);

    primaryNode.cloudInfo = new CloudSpecificInfo();
    primaryNode.cloudInfo.cloud = "aws";
    primaryNode.cloudInfo.private_ip = "10.0.0.1";
    primaryNode.cloudInfo.region = "us-west-2";
    primaryNode.cloudInfo.instance_type = "m5.large";

    YNPProvisioning.Params params = new YNPProvisioning.Params();
    params.setUniverseUUID(universe.getUniverseUUID());
    params.nodeName = primaryNode.nodeName;
    params.deviceInfo = new DeviceInfo();
    params.deviceInfo.numVolumes = 1;
    setTaskParams(params);

    Path tempFile = Files.createTempFile("ynp-test-cgroup-new-", ".json");
    Path nodeAgentHome = Paths.get("/tmp/node-agent");
    when(mockFileHelperService.createTempFile(anyString(), anyString())).thenReturn(tempFile);
    ynpProvisioning.generateProvisionConfig(universe, primaryNode, provider, nodeAgentHome, null);

    JsonNode rootNode = objectMapper.readTree(Files.readAllBytes(tempFile));
    assertEquals(true, rootNode.get("ynp").get("configure_cgroup").asBoolean());

    Files.deleteIfExists(tempFile);
  }

  @Test
  public void testPrecheckConfigRelaxedBasedOnNodeState() throws Exception {
    Universe universe = ModelFactory.createUniverse("test-universe", customer.getId());
    Universe.saveDetails(
        universe.getUniverseUUID(), ApiUtils.mockUniverseUpdater("host", CloudType.aws));
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());

    NodeDetails node = universe.getNodes().iterator().next();
    UserIntent userIntent = universe.getUniverseDetails().getPrimaryCluster().userIntent;
    userIntent.providerType = CloudType.aws;
    userIntent.provider = provider.getUuid().toString();
    userIntent.deviceInfo = new DeviceInfo();
    userIntent.deviceInfo.numVolumes = 1;

    node.cloudInfo = new CloudSpecificInfo();
    node.cloudInfo.cloud = "aws";
    node.cloudInfo.private_ip = "10.0.0.1";
    node.cloudInfo.region = "us-west-2";
    node.cloudInfo.instance_type = "m5.large";

    JsonNode blankNode = generateYnpConfig(universe, node, provider, false, false);
    assertEquals("5", blankNode.get("min_mount_point_dir_space_gb").asText());
    assertEquals("5", blankNode.get("min_home_dir_space_gb").asText());
    assertEquals("5", blankNode.get("min_tmp_dir_space_gb").asText());
    assertEquals("5", blankNode.get("min_prometheus_space_gb").asText());
    assertFalse(blankNode.get("check_clean_dirs").asBoolean());
    assertFalse(blankNode.get("check_available_ports").asBoolean());

    JsonNode dataPresentOnly = generateYnpConfig(universe, node, provider, false, true);
    assertEquals("0", dataPresentOnly.get("min_mount_point_dir_space_gb").asText());
    assertEquals("5", dataPresentOnly.get("min_home_dir_space_gb").asText());
    assertEquals("5", dataPresentOnly.get("min_tmp_dir_space_gb").asText());
    assertEquals("5", dataPresentOnly.get("min_prometheus_space_gb").asText());
    assertFalse(dataPresentOnly.get("check_clean_dirs").asBoolean());

    JsonNode softwarePresentOnly = generateYnpConfig(universe, node, provider, true, false);
    assertEquals("5", softwarePresentOnly.get("min_mount_point_dir_space_gb").asText());
    assertEquals("0", softwarePresentOnly.get("min_home_dir_space_gb").asText());
    assertEquals("0", softwarePresentOnly.get("min_tmp_dir_space_gb").asText());
    assertEquals("0", softwarePresentOnly.get("min_prometheus_space_gb").asText());
    assertFalse(softwarePresentOnly.get("check_clean_dirs").asBoolean());

    JsonNode softwareAndDataPresent = generateYnpConfig(universe, node, provider, true, true);
    assertEquals("0", softwareAndDataPresent.get("min_mount_point_dir_space_gb").asText());
    assertEquals("0", softwareAndDataPresent.get("min_home_dir_space_gb").asText());
    assertEquals("0", softwareAndDataPresent.get("min_tmp_dir_space_gb").asText());
    assertEquals("0", softwareAndDataPresent.get("min_prometheus_space_gb").asText());
    assertFalse(softwareAndDataPresent.get("check_clean_dirs").asBoolean());

    Provider manualOnPremProvider = ModelFactory.onpremProvider(customer);
    manualOnPremProvider.getDetails().skipProvisioning = true;

    JsonNode manualOnPremBlankNode =
        generateYnpConfig(universe, node, manualOnPremProvider, false, false);
    assertTrue(manualOnPremBlankNode.get("check_clean_dirs").asBoolean());
    assertTrue(manualOnPremBlankNode.get("check_available_ports").asBoolean());

    JsonNode manualOnPremDataPresent =
        generateYnpConfig(universe, node, manualOnPremProvider, false, true);
    assertFalse(manualOnPremDataPresent.get("check_clean_dirs").asBoolean());
    assertFalse(manualOnPremDataPresent.get("check_available_ports").asBoolean());
  }

  @Test
  public void testGetProvisionArgumentsUpdatedUserIntent() throws Exception {
    // Create universe with primary cluster
    Universe universe = ModelFactory.createUniverse("test-universe", customer.getId());
    Universe.saveDetails(
        universe.getUniverseUUID(), ApiUtils.mockUniverseUpdater("host", CloudType.aws));

    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();

    // Get a node from primary cluster
    NodeDetails primaryNode = universe.getNodes().iterator().next();
    UUID primaryClusterUuid = universeDetails.getPrimaryCluster().uuid;
    assertEquals(primaryClusterUuid, primaryNode.placementUuid);

    // Set up task params
    YNPProvisioning.Params params = new YNPProvisioning.Params();
    params.setUniverseUUID(universe.getUniverseUUID());
    params.nodeName = primaryNode.nodeName;
    params.isYbPrebuiltImage = false;
    params.deviceInfo = new DeviceInfo();
    params.deviceInfo.numVolumes = 1;
    setTaskParams(params);

    // Set up node with cloud info
    primaryNode.cloudInfo = new CloudSpecificInfo();
    primaryNode.cloudInfo.cloud = "aws";
    primaryNode.cloudInfo.private_ip = "10.0.0.1";
    primaryNode.cloudInfo.region = "us-west-2";
    primaryNode.cloudInfo.instance_type = "m5.large";

    // Set primary cluster user intent with clockbound
    UserIntent updatedUserIntent = universeDetails.getPrimaryCluster().userIntent.clone();
    // This should not affect.
    updatedUserIntent.setUseClockbound(true);
    // Set device info on user intent (required for getDeviceInfoForNode)
    DeviceInfo deviceInfo = new DeviceInfo();
    deviceInfo.numVolumes = 2; // This differs from the intent in task params;
    TestUtils.getProviderInitializerForTests(updatedUserIntent, provider.getUuid())
        .setProviderType(CloudType.aws)
        .setDeviceInfo(deviceInfo);

    // Create temp file for output
    Path tempFile = Files.createTempFile("ynp-test-primary-", ".json");
    Path nodeAgentHome = Paths.get("/tmp/node-agent");
    when(mockFileHelperService.createTempFile(anyString(), anyString())).thenReturn(tempFile);
    // Call the method
    ynpProvisioning.generateProvisionConfig(
        universe, primaryNode, provider, nodeAgentHome, updatedUserIntent);

    // Verify the JSON file was created and contains expected data
    assertTrue(Files.exists(tempFile));
    JsonNode rootNode = objectMapper.readTree(Files.readAllBytes(tempFile));

    // Verify ynp node
    JsonNode ynpNode = rootNode.get("ynp");
    assertNotNull(ynpNode);
    assertEquals("10.0.0.1", ynpNode.get("node_ip").asText());
    assertEquals(false, ynpNode.get("is_install_node_agent").asBoolean());
    assertEquals(false, ynpNode.get("is_configure_clockbound").asBoolean());
    assertEquals(false, ynpNode.get("is_yb_prebuilt_image").asBoolean());
    assertEquals("/mnt/d0 /mnt/d1", rootNode.get("extra").get("mount_paths").asText());

    // Clean up
    Files.deleteIfExists(tempFile);
  }

  @Test
  public void testGetProvisionArgumentsWithReadReplicaCluster() throws Exception {
    // Create universe with primary cluster
    Universe universe = ModelFactory.createUniverse("test-universe", customer.getId());
    Universe.saveDetails(
        universe.getUniverseUUID(), ApiUtils.mockUniverseUpdater("host", CloudType.aws));

    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();

    // Set up primary cluster user intent
    UserIntent primaryUserIntent = universeDetails.getPrimaryCluster().userIntent;
    primaryUserIntent.setUseClockbound(false); // Different from read replica

    // Set device info on primary user intent
    DeviceInfo deviceInfo = new DeviceInfo();
    deviceInfo.numVolumes = 2;
    TestUtils.existingProviderInitializer(primaryUserIntent)
        .setProviderType(CloudType.aws)
        .setDeviceInfo(deviceInfo);

    // Add read replica cluster
    UserIntent rrUserIntent = primaryUserIntent.clone();
    rrUserIntent.setUseClockbound(true); // Read replica has clockbound enabled
    // Set device info on read replica user intent
    DeviceInfo rrDeviceInfo = new DeviceInfo();
    rrDeviceInfo.numVolumes = 3;
    TestUtils.existingProviderInitializer(rrUserIntent).setDeviceInfo(rrDeviceInfo);

    PlacementInfo placementInfo = new PlacementInfo();
    PlacementInfo.PlacementAZ placementAZ = new PlacementInfo.PlacementAZ();
    placementAZ.uuid = UUID.randomUUID();
    placementAZ.numNodesInAZ = 1;
    placementAZ.replicationFactor = 1;
    List<PlacementInfo.PlacementAZ> azList = new ArrayList<>();
    azList.add(placementAZ);
    PlacementInfo.PlacementRegion placementRegion = new PlacementInfo.PlacementRegion();
    placementRegion.azList = azList;
    List<PlacementInfo.PlacementRegion> regionList = new ArrayList<>();
    regionList.add(placementRegion);
    PlacementInfo.PlacementCloud placementCloud = new PlacementInfo.PlacementCloud();
    placementCloud.uuid = provider.getUuid();
    placementCloud.regionList = regionList;
    List<PlacementInfo.PlacementCloud> cloudList = new ArrayList<>();
    cloudList.add(placementCloud);
    placementInfo.cloudList = cloudList;

    Universe.saveDetails(
        universe.getUniverseUUID(),
        ApiUtils.mockUniverseUpdaterWithReadReplica(rrUserIntent, placementInfo));

    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    universeDetails = universe.getUniverseDetails();

    // Ensure deviceInfo is set on read replica cluster
    DeviceInfo di = new DeviceInfo();
    di.numVolumes = 3;
    TestUtils.existingProviderInitializer(universeDetails.getReadOnlyClusters().get(0).userIntent)
        .setDeviceInfo(di);

    // Verify read replica cluster exists
    List<UniverseDefinitionTaskParams.Cluster> readOnlyClusters =
        universeDetails.getReadOnlyClusters();
    assertTrue("Read replica cluster should exist", readOnlyClusters.size() > 0);
    UUID rrClusterUuid = readOnlyClusters.get(0).uuid;

    // Get a node from read replica cluster
    NodeDetails rrNode = null;
    for (NodeDetails node : universe.getNodes()) {
      if (rrClusterUuid.equals(node.placementUuid)) {
        rrNode = node;
        break;
      }
    }
    assertNotNull("Read replica node should exist", rrNode);

    // Set up task params
    YNPProvisioning.Params params = new YNPProvisioning.Params();
    params.setUniverseUUID(universe.getUniverseUUID());
    params.nodeName = rrNode.nodeName;
    params.isYbPrebuiltImage = true;
    params.deviceInfo = new DeviceInfo();
    params.deviceInfo.numVolumes = 3;
    setTaskParams(params);

    // Set up node with cloud info
    rrNode.cloudInfo = new CloudSpecificInfo();
    rrNode.cloudInfo.cloud = "aws";
    rrNode.cloudInfo.private_ip = "10.0.0.2";
    rrNode.cloudInfo.region = "us-east-1";
    rrNode.cloudInfo.instance_type = "m5.xlarge";

    // Create temp file for output
    Path tempFile = Files.createTempFile("ynp-test-rr-", ".json");
    Path nodeAgentHome = Paths.get("/tmp/node-agent");
    when(mockFileHelperService.createTempFile(anyString(), anyString())).thenReturn(tempFile);
    // Call the method
    ynpProvisioning.generateProvisionConfig(universe, rrNode, provider, nodeAgentHome, null);

    // Verify the JSON file was created and contains expected data
    assertTrue(Files.exists(tempFile));
    JsonNode rootNode = objectMapper.readTree(Files.readAllBytes(tempFile));

    // Verify ynp node - should use read replica cluster's user intent
    JsonNode ynpNode = rootNode.get("ynp");
    assertNotNull(ynpNode);
    assertEquals("10.0.0.2", ynpNode.get("node_ip").asText());
    assertEquals(true, ynpNode.get("is_yb_prebuilt_image").asBoolean());
    // Note: Currently line 84 uses getPrimaryCluster() which is a bug,
    // but the test verifies the actual behavior
    // The clockbound value should come from the read replica cluster's user intent
    // but currently it uses primary cluster's user intent (bug)
    assertEquals(false, ynpNode.get("is_configure_clockbound").asBoolean());

    // Verify extra node
    JsonNode extraNode = rootNode.get("extra");
    assertNotNull(extraNode);
    assertEquals("aws", extraNode.get("cloud_type").asText());

    // Verify mount paths are generated based on read replica cluster's device info
    assertTrue(extraNode.has("mount_paths"));
    String mountPaths = extraNode.get("mount_paths").asText();
    // Should have 3 mount paths for 3 volumes
    assertTrue(mountPaths.contains("/mnt/d0"));
    assertTrue(mountPaths.contains("/mnt/d1"));
    assertTrue(mountPaths.contains("/mnt/d2"));

    // Clean up
    Files.deleteIfExists(tempFile);
  }

  @Test
  public void testGetProvisionArgumentsWithBothClusters() throws Exception {
    // Create universe with primary cluster
    Universe universe = ModelFactory.createUniverse("test-universe", customer.getId());
    Universe.saveDetails(
        universe.getUniverseUUID(), ApiUtils.mockUniverseUpdater("host", CloudType.aws));

    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();

    // Set up primary cluster user intent
    UserIntent primaryUserIntent = universeDetails.getPrimaryCluster().userIntent;
    primaryUserIntent.setUseClockbound(false);
    // Set device info on primary user intent
    DeviceInfo deviceInfo = new DeviceInfo();
    deviceInfo.numVolumes = 2;
    TestUtils.existingProviderInitializer(primaryUserIntent)
        .setProviderType(CloudType.aws)
        .setDeviceInfo(deviceInfo);

    // Add read replica cluster
    UserIntent rrUserIntent = primaryUserIntent.clone();
    rrUserIntent.setUseClockbound(true);
    // Set device info on read replica user intent
    DeviceInfo rrDeviceInfo = new DeviceInfo();
    rrDeviceInfo.numVolumes = 3;
    TestUtils.existingProviderInitializer(rrUserIntent).setDeviceInfo(rrDeviceInfo);

    PlacementInfo placementInfo = new PlacementInfo();
    PlacementInfo.PlacementAZ placementAZ = new PlacementInfo.PlacementAZ();
    placementAZ.uuid = UUID.randomUUID();
    placementAZ.numNodesInAZ = 1;
    placementAZ.replicationFactor = 1;
    List<PlacementInfo.PlacementAZ> azList = new ArrayList<>();
    azList.add(placementAZ);
    PlacementInfo.PlacementRegion placementRegion = new PlacementInfo.PlacementRegion();
    placementRegion.azList = azList;
    List<PlacementInfo.PlacementRegion> regionList = new ArrayList<>();
    regionList.add(placementRegion);
    PlacementInfo.PlacementCloud placementCloud = new PlacementInfo.PlacementCloud();
    placementCloud.uuid = provider.getUuid();
    placementCloud.regionList = regionList;
    List<PlacementInfo.PlacementCloud> cloudList = new ArrayList<>();
    cloudList.add(placementCloud);
    placementInfo.cloudList = cloudList;

    Universe.saveDetails(
        universe.getUniverseUUID(),
        ApiUtils.mockUniverseUpdaterWithReadReplica(rrUserIntent, placementInfo));

    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    universeDetails = universe.getUniverseDetails();

    // Ensure deviceInfo is set on both clusters

    DeviceInfo newDeviceInfo = new DeviceInfo();
    newDeviceInfo.numVolumes = 2;
    TestUtils.existingProviderInitializer(universeDetails.getPrimaryCluster().userIntent)
        .setDeviceInfo(newDeviceInfo);

    DeviceInfo rrNewDeviceInfo = new DeviceInfo();
    rrNewDeviceInfo.numVolumes = 3;
    TestUtils.existingProviderInitializer(universeDetails.getReadOnlyClusters().get(0).userIntent)
        .setDeviceInfo(rrNewDeviceInfo);

    UUID primaryClusterUuid = universeDetails.getPrimaryCluster().uuid;
    UUID rrClusterUuid = universeDetails.getReadOnlyClusters().get(0).uuid;

    // Test with primary cluster node
    NodeDetails primaryNode = null;
    for (NodeDetails node : universe.getNodes()) {
      if (primaryClusterUuid.equals(node.placementUuid)) {
        primaryNode = node;
        break;
      }
    }
    assertNotNull("Primary node should exist", primaryNode);

    primaryNode.cloudInfo = new CloudSpecificInfo();
    primaryNode.cloudInfo.cloud = "aws";
    primaryNode.cloudInfo.private_ip = "10.0.0.10";
    primaryNode.cloudInfo.region = "us-west-2";
    primaryNode.cloudInfo.instance_type = "m5.large";

    YNPProvisioning.Params params = new YNPProvisioning.Params();
    params.setUniverseUUID(universe.getUniverseUUID());
    params.nodeName = primaryNode.nodeName;
    params.isYbPrebuiltImage = false;
    params.deviceInfo = new DeviceInfo();
    params.deviceInfo.numVolumes = 2;
    setTaskParams(params);

    Path tempFilePrimary = Files.createTempFile("ynp-test-primary-", ".json");
    Path nodeAgentHome = Paths.get("/tmp/node-agent");
    when(mockFileHelperService.createTempFile(anyString(), anyString()))
        .thenReturn(tempFilePrimary);

    ynpProvisioning.generateProvisionConfig(universe, primaryNode, provider, nodeAgentHome, null);

    JsonNode primaryRoot = objectMapper.readTree(Files.readAllBytes(tempFilePrimary));
    assertEquals("10.0.0.10", primaryRoot.get("ynp").get("node_ip").asText());
    assertEquals(false, primaryRoot.get("ynp").get("is_configure_clockbound").asBoolean());

    // Test with read replica cluster node
    NodeDetails rrNode = null;
    for (NodeDetails node : universe.getNodes()) {
      if (rrClusterUuid.equals(node.placementUuid)) {
        rrNode = node;
        break;
      }
    }
    assertNotNull("Read replica node should exist", rrNode);

    rrNode.cloudInfo = new CloudSpecificInfo();
    rrNode.cloudInfo.cloud = "aws";
    rrNode.cloudInfo.private_ip = "10.0.0.20";
    rrNode.cloudInfo.region = "us-east-1";
    rrNode.cloudInfo.instance_type = "m5.xlarge";

    params.deviceInfo.numVolumes = 3;
    params.nodeName = rrNode.nodeName;
    setTaskParams(params);

    Path tempFileRR = Files.createTempFile("ynp-test-rr-", ".json");
    when(mockFileHelperService.createTempFile(anyString(), anyString())).thenReturn(tempFileRR);

    ynpProvisioning.generateProvisionConfig(universe, rrNode, provider, nodeAgentHome, null);

    JsonNode rrRoot = objectMapper.readTree(Files.readAllBytes(tempFileRR));
    assertEquals("10.0.0.20", rrRoot.get("ynp").get("node_ip").asText());
    // Note: This currently shows the bug - it uses primary cluster's clockbound setting
    // instead of read replica's setting
    assertEquals(false, rrRoot.get("ynp").get("is_configure_clockbound").asBoolean());

    // Clean up
    Files.deleteIfExists(tempFilePrimary);
    Files.deleteIfExists(tempFileRR);
  }

  @Test
  public void testAzureLunIndexesPreserveAttachmentOrder() throws Exception {
    provider = ModelFactory.azuProvider(customer);
    Universe universe =
        ModelFactory.createUniverse("test-azure-universe", customer.getId(), CloudType.azu);
    Universe.saveDetails(
        universe.getUniverseUUID(), ApiUtils.mockUniverseUpdater("host", CloudType.azu));
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());

    NodeDetails node = universe.getNodes().iterator().next();
    UserIntent userIntent = universe.getUniverseDetails().getPrimaryCluster().userIntent;
    userIntent.providerType = CloudType.azu;
    userIntent.provider = provider.getUuid().toString();
    userIntent.deviceInfo = new DeviceInfo();
    userIntent.deviceInfo.numVolumes = 2;
    userIntent.deviceInfo.mountPoints = "/mnt/custom0, /mnt/custom1";

    node.cloudInfo = new CloudSpecificInfo();
    node.cloudInfo.cloud = "azu";
    node.cloudInfo.private_ip = "10.0.0.30";
    node.cloudInfo.region = "westus";
    node.cloudInfo.instance_type = "Standard_D2ads_v6";
    // The array order is the disk-attachment order and must stay aligned with mount-path order.
    node.cloudInfo.lun_indexes = new Integer[] {3, 4};

    YNPProvisioning.Params params = new YNPProvisioning.Params();
    params.setUniverseUUID(universe.getUniverseUUID());
    params.nodeName = node.nodeName;
    params.deviceInfo = userIntent.deviceInfo;
    setTaskParams(params);

    Path tempFile = Files.createTempFile("ynp-test-azure-luns-", ".json");
    when(mockFileHelperService.createTempFile(anyString(), anyString())).thenReturn(tempFile);
    ynpProvisioning.generateProvisionConfig(
        universe, node, provider, Paths.get("/tmp/node-agent"), null);

    JsonNode extraNode = objectMapper.readTree(Files.readAllBytes(tempFile)).get("extra");
    assertEquals("azu", extraNode.get("cloud_type").asText());
    assertEquals("/mnt/custom0 /mnt/custom1", extraNode.get("mount_paths").asText());
    assertEquals("3 4", extraNode.get("disk_lun_indexes").asText());

    userIntent.deviceInfo.mountPoints = "/mnt/d0;$(touch /tmp/unsafe),/mnt/d1";
    try {
      ynpProvisioning.generateProvisionConfig(
          universe, node, provider, Paths.get("/tmp/node-agent"), null);
      throw new AssertionError("Expected an unsafe mount path to be rejected");
    } catch (IllegalStateException e) {
      assertTrue(e.getMessage().contains("Unsafe mount path"));
    }

    userIntent.deviceInfo.mountPoints = "/mnt/data,/mnt/data/logs";
    try {
      ynpProvisioning.generateProvisionConfig(
          universe, node, provider, Paths.get("/tmp/node-agent"), null);
      throw new AssertionError("Expected overlapping mount paths to be rejected");
    } catch (IllegalStateException e) {
      assertTrue(e.getMessage().contains("Overlapping mount paths"));
    }

    userIntent.deviceInfo.mountPoints = "/mnt/custom0, /mnt/custom1";
    node.cloudInfo.lun_indexes = new Integer[0];
    try {
      ynpProvisioning.generateProvisionConfig(
          universe, node, provider, Paths.get("/tmp/node-agent"), null);
      throw new AssertionError("Expected missing Azure LUN metadata to be rejected");
    } catch (IllegalStateException e) {
      assertTrue(e.getMessage().contains("expected 2 LUNs"));
    }

    Files.deleteIfExists(tempFile);
  }
}
