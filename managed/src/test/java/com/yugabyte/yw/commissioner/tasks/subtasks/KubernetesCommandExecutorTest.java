// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks.subtasks;

import static com.yugabyte.yw.common.ApiUtils.getTestUserIntent;
import static com.yugabyte.yw.common.TestHelper.testDatabase;
import static com.yugabyte.yw.forms.UniverseDefinitionTaskParams.ExposingServiceState;
import static org.hamcrest.Matchers.containsString;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNotNull;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertThat;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyBoolean;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.ArgumentMatchers.isNull;
import static org.mockito.Mockito.doReturn;
import static org.mockito.Mockito.doThrow;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.spy;
import static org.mockito.Mockito.times;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;
import static play.inject.Bindings.bind;

import ch.qos.logback.classic.Level;
import ch.qos.logback.classic.Logger;
import ch.qos.logback.classic.spi.ILoggingEvent;
import ch.qos.logback.core.read.ListAppender;
import com.fasterxml.jackson.databind.node.ObjectNode;
import com.google.common.collect.ImmutableList;
import com.google.common.collect.ImmutableMap;
import com.google.common.collect.ImmutableSet;
import com.typesafe.config.Config;
import com.yugabyte.operator.OperatorConfig;
import com.yugabyte.yw.commissioner.AbstractTaskBase;
import com.yugabyte.yw.commissioner.tasks.NodeExporterSidecarTestUtil;
import com.yugabyte.yw.commissioner.tasks.UniverseTaskBase.ServerType;
import com.yugabyte.yw.common.ApiUtils;
import com.yugabyte.yw.common.KubernetesUtil;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.PlacementInfoUtil;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.RegexMatcher;
import com.yugabyte.yw.common.ShellKubernetesManager;
import com.yugabyte.yw.common.TestUtils;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.alerts.AlertConfigurationWriter;
import com.yugabyte.yw.common.certmgmt.CertificateHelper;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.gflags.GFlagsUtil;
import com.yugabyte.yw.common.gflags.SpecificGFlags;
import com.yugabyte.yw.common.helm.HelmUtils;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.ExposingServiceState;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent.K8SNodeResourceSpec;
import com.yugabyte.yw.models.AvailabilityZone;
import com.yugabyte.yw.models.CertificateInfo;
import com.yugabyte.yw.models.InstanceType;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Region;
import com.yugabyte.yw.models.RuntimeConfigEntry;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.CloudInfoInterface;
import com.yugabyte.yw.models.helpers.DeviceInfo;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.PlacementInfo;
import com.yugabyte.yw.models.helpers.PlacementInfo.PlacementAZ;
import com.yugabyte.yw.models.helpers.exporters.metrics.ScrapeConfigTargetType;
import com.yugabyte.yw.models.helpers.provider.KubernetesInfo;
import io.fabric8.kubernetes.api.model.Pod;
import io.fabric8.kubernetes.api.model.PodList;
import io.fabric8.kubernetes.api.model.Service;
import io.fabric8.kubernetes.api.model.ServiceList;
import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.Charset;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.EnumSet;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.Optional;
import java.util.UUID;
import java.util.function.Function;
import java.util.stream.Collectors;
import kamon.instrumentation.play.GuiceModule;
import org.apache.commons.io.FileUtils;
import org.junit.After;
import org.junit.Before;
import org.junit.Test;
import org.mockito.ArgumentCaptor;
import org.pac4j.core.context.session.SessionStore;
import org.pac4j.play.CallbackController;
import org.pac4j.play.store.PlayCacheSessionStore;
import org.slf4j.LoggerFactory;
import org.yaml.snakeyaml.Yaml;
import play.Application;
import play.inject.guice.GuiceApplicationBuilder;
import play.libs.Json;

public class KubernetesCommandExecutorTest extends SubTaskBaseTest {
  private static final String CERTS_DIR = "/tmp/yugaware_tests/kcet_certs";

  ShellKubernetesManager kubernetesManager;
  Provider defaultProvider;
  Universe defaultUniverse;
  Region defaultRegion;
  AvailabilityZone defaultAZ;
  CertificateInfo defaultCert;
  CertificateHelper certificateHelper;
  RuntimeConfGetter runtimeConfGetter;
  UniverseDefinitionTaskParams.UserIntent defaultUserIntent;
  InstanceType instanceType;
  String ybSoftwareVersion = "1.0.0";
  int numNodes = 3;
  String namespace = "demo-ns";
  Map<String, String> config = new HashMap<>();

  protected CallbackController mockCallbackController;
  protected PlayCacheSessionStore mockSessionStore;
  protected AlertConfigurationWriter mockAlertConfigurationWriter;

  @Override
  protected Application provideApplication() {
    kubernetesManager = mock(ShellKubernetesManager.class);
    mockCallbackController = mock(CallbackController.class);
    mockSessionStore = mock(PlayCacheSessionStore.class);
    mockAlertConfigurationWriter = mock(AlertConfigurationWriter.class);
    return new GuiceApplicationBuilder()
        .disable(GuiceModule.class)
        .configure(testDatabase())
        .overrides(bind(ShellKubernetesManager.class).toInstance(kubernetesManager))
        .overrides(bind(CallbackController.class).toInstance(mockCallbackController))
        .overrides(bind(SessionStore.class).toInstance(mockSessionStore))
        .overrides(bind(AlertConfigurationWriter.class).toInstance(mockAlertConfigurationWriter))
        .build();
  }

  @Before
  public void setUp() {
    super.setUp();
    defaultProvider = ModelFactory.kubernetesProvider(defaultCustomer);
    defaultRegion =
        Region.create(defaultProvider, "region-1", "PlacementRegion 1", "default-image");
    defaultAZ = AvailabilityZone.createOrThrow(defaultRegion, "az-1", "PlacementAZ 1", "subnet-1");
    config.put("KUBECONFIG", "test");
    defaultAZ.updateConfig(config);
    defaultAZ.save();
    defaultUniverse = ModelFactory.createUniverse("demo-universe", defaultCustomer.getId());
    defaultUniverse = updateUniverseDetails("small");
    new File(CERTS_DIR).mkdirs();
    Config spyConf = spy(app.config());
    doReturn(CERTS_DIR).when(spyConf).getString("yb.storage.path");
    runtimeConfGetter = app.injector().instanceOf(RuntimeConfGetter.class);
    certificateHelper = new CertificateHelper(app.injector().instanceOf(RuntimeConfGetter.class));
    defaultCert =
        CertificateInfo.get(
            certificateHelper.createRootCA(
                spyConf,
                defaultUniverse.getUniverseDetails().nodePrefix,
                defaultProvider.getCustomerUUID()));
    defaultUniverse.updateConfig(
        ImmutableMap.of(Universe.HELM2_LEGACY, Universe.HelmLegacy.V3.toString()));
    defaultUniverse.save();
  }

  @After
  public void tearDown() throws IOException {
    FileUtils.deleteDirectory(new File(CERTS_DIR));
  }

  private Universe updateUniverseDetails(String instanceTypeCode) {
    instanceType =
        InstanceType.upsert(
            defaultProvider.getUuid(),
            instanceTypeCode,
            10,
            5.5,
            new InstanceType.InstanceTypeDetails());
    defaultUserIntent = getTestUserIntent(defaultRegion, defaultProvider, instanceType, numNodes);
    defaultUserIntent.replicationFactor = 3;
    ApiUtils.configureDedicatedMasterFields(defaultUserIntent);
    defaultUserIntent.masterGFlags = new HashMap<>();
    defaultUserIntent.tserverGFlags = new HashMap<>();
    defaultUserIntent.universeName = "demo-universe";
    defaultUserIntent.ybSoftwareVersion = ybSoftwareVersion;
    defaultUserIntent.enableYSQL = true;
    Universe u =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            ApiUtils.mockUniverseUpdater(defaultUserIntent, "host", true));
    return u;
  }

  private KubernetesCommandExecutor createExecutor(
      KubernetesCommandExecutor.CommandType commandType, boolean setNamespace) {
    return createExecutor(commandType, setNamespace, null /* telemetryConfig */);
  }

  private KubernetesCommandExecutor createExecutor(
      KubernetesCommandExecutor.CommandType commandType,
      boolean setNamespace,
      com.yugabyte.yw.common.export.TelemetryConfig telemetryConfig) {
    KubernetesCommandExecutor kubernetesCommandExecutor =
        AbstractTaskBase.createTask(KubernetesCommandExecutor.class);
    KubernetesCommandExecutor.Params params = new KubernetesCommandExecutor.Params();
    params.ybSoftwareVersion = ybSoftwareVersion;
    params.providerUUID = defaultProvider.getUuid();
    params.commandType = commandType;
    params.config = config;
    params.universeName = defaultUniverse.getName();
    params.helmReleaseName = defaultUniverse.getUniverseDetails().nodePrefix;
    params.setUniverseUUID(defaultUniverse.getUniverseUUID());
    params.universeConfig = defaultUniverse.getConfig();
    params.universeDetails = defaultUniverse.getUniverseDetails();
    params.telemetryConfig = telemetryConfig;
    if (setNamespace) {
      params.namespace = namespace;
    }
    kubernetesCommandExecutor.initialize(params);
    return kubernetesCommandExecutor;
  }

  private KubernetesCommandExecutor createExecutor(
      KubernetesCommandExecutor.CommandType commandType, PlacementInfo placementInfo) {
    KubernetesCommandExecutor kubernetesCommandExecutor =
        AbstractTaskBase.createTask(KubernetesCommandExecutor.class);
    KubernetesCommandExecutor.Params params = new KubernetesCommandExecutor.Params();
    params.ybSoftwareVersion = ybSoftwareVersion;
    params.providerUUID = defaultProvider.getUuid();
    params.commandType = commandType;
    params.helmReleaseName = defaultUniverse.getUniverseDetails().nodePrefix;
    params.setUniverseUUID(defaultUniverse.getUniverseUUID());
    params.config = config;
    params.universeName = defaultUniverse.getName();
    params.universeConfig = defaultUniverse.getConfig();
    params.universeDetails = defaultUniverse.getUniverseDetails();
    params.placementInfo = placementInfo;
    kubernetesCommandExecutor.initialize(params);
    return kubernetesCommandExecutor;
  }

  private Map<String, Object> getExpectedOverrides(boolean exposeAll) {
    return getExpectedOverrides(exposeAll, true /* masterJoinExistingCluster */);
  }

  private Map<String, Object> getExpectedOverrides(
      boolean exposeAll, boolean masterJoinExistingCluster) {
    Yaml yaml = new Yaml();
    Map<String, Object> expectedOverrides = new HashMap<>();
    if (exposeAll) {
      expectedOverrides = yaml.load(app.environment().resourceAsStream("k8s-expose-all.yml"));
    }
    double burstVal = 1.2;
    Map<String, String> config = CloudInfoInterface.fetchEnvVars(defaultProvider);

    expectedOverrides.put(
        "replicas",
        ImmutableMap.of("tserver", numNodes, "master", defaultUserIntent.replicationFactor));

    Map<String, Object> resourceOverrides = new HashMap<>();

    Map<String, Object> tserverResource = new HashMap<>();
    Map<String, Object> tserverLimit = new HashMap<>();
    Map<String, Object> masterResource = new HashMap<>();
    Map<String, Object> masterLimit = new HashMap<>();

    if (!runtimeConfGetter.getGlobalConf(GlobalConfKeys.usek8sCustomResources)) {
      tserverResource.put("cpu", instanceType.getNumCores());
      tserverResource.put("memory", String.format("%.2fGi", instanceType.getMemSizeGB()));
      tserverLimit.put("cpu", instanceType.getNumCores() * burstVal);
      tserverLimit.put("memory", String.format("%.2fGi", instanceType.getMemSizeGB()));
      resourceOverrides.put(
          "tserver", ImmutableMap.of("requests", tserverResource, "limits", tserverLimit));

      if (!instanceType.getInstanceTypeCode().equals("xsmall")
          && !instanceType.getInstanceTypeCode().equals("dev")) {
        masterResource.put("cpu", 2);
        masterResource.put("memory", "4Gi");
        masterLimit.put("cpu", 2 * burstVal);
        masterLimit.put("memory", "4Gi");
        resourceOverrides.put(
            "master", ImmutableMap.of("requests", masterResource, "limits", masterLimit));
      }

      if (instanceType.getInstanceTypeCode().equals("dev")) {
        masterResource.put("cpu", 0.5);
        masterResource.put("memory", "0.5Gi");
        masterLimit.put("cpu", 0.5);
        masterLimit.put("memory", "0.5Gi");
        resourceOverrides.put(
            "master", ImmutableMap.of("requests", masterResource, "limits", masterLimit));
      }
    } else {
      // Instantiate the default and get values from it.
      K8SNodeResourceSpec k8sResourceSpec = new K8SNodeResourceSpec();
      masterResource.put("memory", String.format("%.2f%s", k8sResourceSpec.memoryGib, "Gi"));
      masterResource.put("cpu", String.format("%.2f", k8sResourceSpec.cpuCoreCount));
      tserverResource.put("memory", String.format("%.2f%s", k8sResourceSpec.memoryGib, "Gi"));
      tserverResource.put("cpu", String.format("%.2f", k8sResourceSpec.cpuCoreCount));
      masterLimit.put("memory", String.format("%.2f%s", k8sResourceSpec.memoryGib, "Gi"));
      masterLimit.put("cpu", String.format("%.2f", k8sResourceSpec.cpuCoreCount));
      tserverLimit.put("memory", String.format("%.2f%s", k8sResourceSpec.memoryGib, "Gi"));
      tserverLimit.put("cpu", String.format("%.2f", k8sResourceSpec.cpuCoreCount));
      resourceOverrides.put(
          "master", ImmutableMap.of("requests", masterResource, "limits", masterLimit));
      resourceOverrides.put(
          "tserver", ImmutableMap.of("requests", tserverResource, "limits", tserverLimit));
    }
    expectedOverrides.put("resource", resourceOverrides);

    expectedOverrides.put("Image", ImmutableMap.of("tag", ybSoftwareVersion));
    if (defaultUserIntent.enableNodeToNodeEncrypt || defaultUserIntent.enableClientToNodeEncrypt) {
      Map<String, Object> tlsInfo = new HashMap<>();
      tlsInfo.put("enabled", true);
      tlsInfo.put("nodeToNode", defaultUserIntent.enableNodeToNodeEncrypt);
      tlsInfo.put("clientToServer", defaultUserIntent.enableClientToNodeEncrypt);
      tlsInfo.put("insecure", true);
      Map<String, Object> rootCA = new HashMap<>();
      rootCA.put("cert", CertificateHelper.getCertPEM(defaultCert));
      rootCA.put("key", CertificateHelper.getKeyPEM(defaultCert));
      tlsInfo.put("rootCA", rootCA);
      expectedOverrides.put("tls", tlsInfo);
    }
    if (defaultUserIntent.enableIPV6) {
      expectedOverrides.put("ip_version_support", "v6_only");
    }

    Map<String, Object> partition = new HashMap<>();
    partition.put("tserver", 0);
    partition.put("master", 0);
    expectedOverrides.put("partition", partition);

    // All flags as overrides.
    Map<String, Object> gflagOverrides = new HashMap<>();
    // Master flags.
    Map<String, Object> masterGFlags = new HashMap<>(defaultUserIntent.masterGFlags);
    masterGFlags.put("placement_cloud", defaultProvider.getCode());
    masterGFlags.put("placement_region", defaultRegion.getCode());
    masterGFlags.put("placement_zone", defaultAZ.getCode());
    masterGFlags.put(
        "placement_uuid", defaultUniverse.getUniverseDetails().getPrimaryCluster().uuid.toString());
    if (masterJoinExistingCluster) {
      masterGFlags.put("master_join_existing_universe", "true");
    }
    gflagOverrides.put("master", masterGFlags);

    // Tserver flags.
    Map<String, Object> tserverGFlags = new HashMap<>(defaultUserIntent.tserverGFlags);
    tserverGFlags.put("placement_cloud", defaultProvider.getCode());
    tserverGFlags.put("placement_region", defaultRegion.getCode());
    tserverGFlags.put("placement_zone", defaultAZ.getCode());
    tserverGFlags.put(
        "placement_uuid", defaultUniverse.getUniverseDetails().getPrimaryCluster().uuid.toString());
    tserverGFlags.put("start_redis_proxy", String.valueOf(defaultUserIntent.enableYEDIS));
    gflagOverrides.put("tserver", tserverGFlags);
    // Put all the flags together.
    expectedOverrides.put("gflags", gflagOverrides);

    Map<String, String> universeConfig = defaultUniverse.getConfig();
    if (universeConfig.getOrDefault(Universe.LABEL_K8S_RESOURCES, "false").equals("true")) {
      expectedOverrides.put(
          "commonLabels",
          ImmutableMap.of(
              "yugabyte.io/universe-name", "demo-universe",
              "app.kubernetes.io/part-of", "demo-universe",
              "yugabyte.io/zone", "az-1"));
    }

    Map<String, String> regionConfig = CloudInfoInterface.fetchEnvVars(defaultRegion);
    Map<String, String> azConfig = CloudInfoInterface.fetchEnvVars(defaultAZ);

    String providerOverridesYAML = null;
    if (!azConfig.containsKey("OVERRIDES")) {
      if (!regionConfig.containsKey("OVERRIDES")) {
        if (config.containsKey("OVERRIDES")) {
          providerOverridesYAML = config.get("OVERRIDES");
        }
      } else {
        providerOverridesYAML = regionConfig.get("OVERRIDES");
      }
    } else {
      providerOverridesYAML = azConfig.get("OVERRIDES");
    }

    if (providerOverridesYAML != null) {
      Map<String, Object> providerOverrides = yaml.load(providerOverridesYAML);
      if (providerOverrides != null) {
        expectedOverrides.putAll(providerOverrides);
      }
    }
    expectedOverrides.put("disableYsql", !defaultUserIntent.enableYSQL);

    // For all tests but 1, value should default to true.
    if (defaultUserIntent.enableExposingService == ExposingServiceState.UNEXPOSED) {
      expectedOverrides.put("enableLoadBalancer", false);
    } else {
      expectedOverrides.put("enableLoadBalancer", true);
    }

    boolean helmLegacy =
        Universe.HelmLegacy.valueOf(universeConfig.get(Universe.HELM2_LEGACY))
            == Universe.HelmLegacy.V2TO3;
    if (helmLegacy) {
      expectedOverrides.put("helm2Legacy", helmLegacy);
    }
    if (defaultUniverse.getUniverseDetails().useNewHelmNamingStyle) {
      expectedOverrides.put("oldNamingStyle", false);
      expectedOverrides.put("fullnameOverride", "host");
      expectedOverrides.put("useOldPodDisruptionBudget", false);
    }
    Map<String, Object> yugabytedUiInfo = new HashMap<>();
    Map<String, Object> metricsSnapshotterInfo = new HashMap<>();
    boolean COMMUNITY_OP_ENABLED = OperatorConfig.getOssMode();
    metricsSnapshotterInfo.put("enabled", COMMUNITY_OP_ENABLED);
    yugabytedUiInfo.put("enabled", COMMUNITY_OP_ENABLED);
    yugabytedUiInfo.put("metricsSnapshotter", metricsSnapshotterInfo);
    expectedOverrides.put("yugabytedUi", yugabytedUiInfo);

    Map<String, Object> ybcOverrides = new HashMap<>();
    ybcOverrides.put("enabled", false);
    ybcOverrides.put("useYBDBImage", defaultUserIntent.isUseYbdbInbuiltYbc());
    expectedOverrides.put("ybc", ybcOverrides);

    UUID providerUUID = defaultUserIntent.maybeGetSingleProviderUUID().get();
    DeviceInfo defaultDeviceInfo = defaultUserIntent.getBaseDeviceInfo(providerUUID);

    Map<String, Object> storageOverrides =
        (Map<String, Object>) expectedOverrides.getOrDefault("storage", new HashMap<>());
    if (defaultDeviceInfo != null) {
      Map<String, Object> tserverDiskSpecs =
          (Map<String, Object>) storageOverrides.getOrDefault("tserver", new HashMap<>());
      Map<String, Object> masterDiskSpecs =
          (Map<String, Object>) storageOverrides.getOrDefault("master", new HashMap<>());

      if (defaultDeviceInfo.numVolumes != null) {
        tserverDiskSpecs.put("count", defaultDeviceInfo.numVolumes);
      }
      if (defaultDeviceInfo.volumeSize != null) {
        tserverDiskSpecs.put("size", String.format("%dGi", defaultDeviceInfo.volumeSize));
      }
      if (defaultDeviceInfo.storageClass != null) {
        tserverDiskSpecs.put("storageClass", defaultDeviceInfo.storageClass);
      }

      DeviceInfo defaultMasterDeviceInfo =
          defaultUserIntent.getBaseDeviceInfo(providerUUID, ServerType.MASTER);
      // For master
      if (defaultMasterDeviceInfo.numVolumes != null) {
        masterDiskSpecs.put("count", defaultMasterDeviceInfo.numVolumes);
      }
      if (defaultMasterDeviceInfo.volumeSize != null) {
        masterDiskSpecs.put("size", String.format("%dGi", defaultMasterDeviceInfo.volumeSize));
      }
      if (defaultUserIntent.masterDeviceInfo.storageClass != null) {
        masterDiskSpecs.put("storageClass", defaultUserIntent.masterDeviceInfo.storageClass);
      }
      storageOverrides.put("tserver", tserverDiskSpecs);
      storageOverrides.put("master", masterDiskSpecs);
    }

    Map<String, Map<String, Integer>> stsIndex = new HashMap<>();
    stsIndex.put("tserver", ImmutableMap.of("start", 0, "end", 0));
    stsIndex.put("master", ImmutableMap.of("start", 0, "end", 0));
    expectedOverrides.put("stsIndex", stsIndex);

    // YB_METRIC_NODE_NAME_SUFFIX is injected on every helm apply so k8s_parent.py
    // emits EXPORTED_INSTANCE matching NodeDetails.nodeName in YBA. Value is
    // "" for single-AZ primary (the default test setup). See
    // KubernetesCommandExecutor.generateHelmOverrides.
    List<Map<String, String>> metricSuffixExtraEnv =
        ImmutableList.of(ImmutableMap.of("name", "YB_METRIC_NODE_NAME_SUFFIX", "value", ""));
    expectedOverrides.put("tserver", ImmutableMap.of("extraEnv", metricSuffixExtraEnv));
    expectedOverrides.put("master", ImmutableMap.of("extraEnv", metricSuffixExtraEnv));

    expectedOverrides.put("defaultServiceScope", "AZ");
    // Both keys default to on, and the version gates, like KubernetesUtil's others, treat an
    // unparsable version such as "1.0.0" as supported, so TLS follows node-to-node encryption.
    expectedOverrides.put(
        "nodeExporter",
        ImmutableMap.of(
            "enabled",
            true,
            "port",
            9300,
            "tls",
            ImmutableMap.of("enabled", defaultUserIntent.enableNodeToNodeEncrypt)));
    return expectedOverrides;
  }

  @Test
  public void testHelmInstall() throws IOException {
    KubernetesCommandExecutor kubernetesCommandExecutor =
        createExecutor(
            KubernetesCommandExecutor.CommandType.HELM_INSTALL, /* set namespace */ true);
    kubernetesCommandExecutor.run();

    ArgumentCaptor<String> expectedYbSoftwareVersion = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<UUID> expectedProviderUUID = ArgumentCaptor.forClass(UUID.class);
    ArgumentCaptor<String> expectedNodePrefix = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<String> expectedNamespace = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<String> expectedOverrideFile = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<Map<String, String>> expectedConfig = ArgumentCaptor.forClass(Map.class);
    ArgumentCaptor<UUID> expectedUniverseUUID = ArgumentCaptor.forClass(UUID.class);
    verify(kubernetesManager, times(1))
        .helmInstall(
            expectedUniverseUUID.capture(),
            expectedYbSoftwareVersion.capture(),
            expectedConfig.capture(),
            expectedProviderUUID.capture(),
            expectedNodePrefix.capture(),
            expectedNamespace.capture(),
            expectedOverrideFile.capture(),
            isNull(),
            eq(true));
    assertEquals(ybSoftwareVersion, expectedYbSoftwareVersion.getValue());
    assertEquals(config, expectedConfig.getValue());
    assertEquals(defaultProvider.getUuid(), expectedProviderUUID.getValue());
    assertEquals(defaultUniverse.getUniverseDetails().nodePrefix, expectedNodePrefix.getValue());
    assertEquals(namespace, expectedNamespace.getValue());
    String overrideFileRegex = "(.*)" + defaultUniverse.getUniverseUUID() + "(.*).yml";
    assertThat(expectedOverrideFile.getValue(), RegexMatcher.matchesRegex(overrideFileRegex));
    Yaml yaml = new Yaml();
    InputStream is = new FileInputStream(new File(expectedOverrideFile.getValue()));
    Map<String, Object> overrides = yaml.loadAs(is, Map.class);

    // TODO implement exposeAll false case
    assertEquals(getExpectedOverrides(true), overrides);
  }

  // A naming-style migration sets the naming style on the subtasks of the new releases, which get
  // the new-style overrides although the universe is still old-style. A new release in the old
  // one's namespace also gives its pods the old style's app label, next to the overrides' own.
  @Test
  @SuppressWarnings("unchecked")
  public void testHelmInstallNamingStyleOverride() throws IOException {
    assertFalse(defaultUniverse.getUniverseDetails().useNewHelmNamingStyle);
    Map<String, String> kubeNamespaceConfig = new HashMap<>(config);
    kubeNamespaceConfig.put("KUBENAMESPACE", namespace);
    // Single AZ: the old style's namespace has no AZ suffix either, so the releases share it.
    KubernetesCommandExecutor executor =
        createExecutor(KubernetesCommandExecutor.CommandType.HELM_INSTALL, true);
    executor.taskParams().newNamingStyle = true;
    executor.run();
    // An AZ with KUBENAMESPACE shares it too, and its overrides set podLabels.
    executor = createExecutor(KubernetesCommandExecutor.CommandType.HELM_INSTALL, true);
    executor.taskParams().newNamingStyle = true;
    executor.taskParams().azCode = defaultAZ.getCode();
    executor.taskParams().config = kubeNamespaceConfig;
    executor.taskParams().universeOverrides =
        Map.of("tserver", Map.of("podLabels", Map.of("team", "db")));
    executor.run();
    // An AZ without KUBENAMESPACE has its own old-style namespace.
    executor = createExecutor(KubernetesCommandExecutor.CommandType.HELM_INSTALL, true);
    executor.taskParams().newNamingStyle = true;
    executor.taskParams().azCode = defaultAZ.getCode();
    executor.run();

    ArgumentCaptor<String> overrideFiles = ArgumentCaptor.forClass(String.class);
    verify(kubernetesManager, times(3))
        .helmInstall(
            any(), any(), any(), any(), any(), any(), overrideFiles.capture(), isNull(), eq(true));
    List<Map<String, Object>> overrides = new ArrayList<>();
    for (String file : overrideFiles.getAllValues()) {
      overrides.add(new Yaml().loadAs(new FileInputStream(file), Map.class));
    }
    Map<String, Object> expected = getExpectedOverrides(true);
    expected.put("oldNamingStyle", false);
    expected.put("fullnameOverride", defaultUniverse.getUniverseDetails().nodePrefix);
    expected.put("useOldPodDisruptionBudget", false);
    for (String server : ImmutableList.of("master", "tserver")) {
      Map<String, Object> serverOverrides =
          new HashMap<>((Map<String, Object>) expected.get(server));
      serverOverrides.put("podLabels", ImmutableMap.of("app", "yb-" + server));
      expected.put(server, serverOverrides);
    }
    assertEquals(expected, overrides.get(0));
    Function<Map<String, Object>, Object> tserverLabels =
        o -> ((Map<String, Object>) o.get("tserver")).get("podLabels");
    assertEquals(
        ImmutableMap.of("app", "yb-tserver", "team", "db"), tserverLabels.apply(overrides.get(1)));
    assertNull(tserverLabels.apply(overrides.get(2)));
  }

  // A naming style migration scales a single-AZ old release to 0 masters before moving its
  // tservers, so the release's masters come from the placement, not the replication factor.
  @Test
  public void testSingleAZNamingStyleOverrideTakesMastersFromPlacement() throws IOException {
    PlacementInfo pi = new PlacementInfo();
    PlacementInfoUtil.addPlacementZone(defaultAZ.getUuid(), pi);
    PlacementAZ placementAZ = pi.cloudList.get(0).regionList.get(0).azList.get(0);
    placementAZ.numNodesInAZ = 3;
    placementAZ.replicationFactor = 0;
    for (Boolean newNamingStyle : Arrays.asList(null, false)) {
      KubernetesCommandExecutor executor =
          createExecutor(KubernetesCommandExecutor.CommandType.HELM_INSTALL, pi);
      executor.taskParams().namespace = namespace;
      // With master addresses, the executor reads the task's placement, not the universe's.
      executor.taskParams().masterAddresses = "yb-master-0:7100";
      executor.taskParams().newNamingStyle = newNamingStyle;
      executor.run();
    }
    ArgumentCaptor<String> overrideFiles = ArgumentCaptor.forClass(String.class);
    verify(kubernetesManager, times(2))
        .helmInstall(
            any(), any(), any(), any(), any(), any(), overrideFiles.capture(), isNull(), eq(true));
    List<Object> replicas = new ArrayList<>();
    for (String file : overrideFiles.getAllValues()) {
      replicas.add(new Yaml().loadAs(new FileInputStream(file), Map.class).get("replicas"));
    }
    assertEquals(
        ImmutableList.of(
            ImmutableMap.of("tserver", 3, "master", 3), ImmutableMap.of("tserver", 3, "master", 0)),
        replicas);
  }

  @SuppressWarnings("unchecked")
  private static Map<String, Object> imageOverrides(Map<String, Object> overrides) {
    return (Map<String, Object>) overrides.get("Image");
  }

  // A provider needs no pull secret: universes on one without it neither get a secret applied to
  // their namespace nor reference one from their pods.
  @Test
  public void testNoPullSecretIsNotAppliedOrPassedToHelm() throws IOException {
    createExecutor(KubernetesCommandExecutor.CommandType.APPLY_SECRET, /* set namespace */ true)
        .run();
    verify(kubernetesManager, never()).applySecret(any(), any(), any(), any());
    assertFalse(imageOverrides(runHelmInstallAndReadOverrides(null)).containsKey("pullSecretName"));
  }

  @Test
  public void testPullSecretIsAppliedAndPassedToHelm() throws IOException {
    KubernetesInfo k8sInfo = CloudInfoInterface.get(defaultProvider);
    k8sInfo.setKubernetesImagePullSecretName("pull-sec");
    k8sInfo.setKubernetesPullSecret("/keys/pull-sec");
    defaultProvider.save();

    createExecutor(KubernetesCommandExecutor.CommandType.APPLY_SECRET, /* set namespace */ true)
        .run();
    verify(kubernetesManager, times(1))
        .applySecret(any(), eq(namespace), eq("/keys/pull-sec"), any());
    assertEquals(
        "pull-sec", imageOverrides(runHelmInstallAndReadOverrides(null)).get("pullSecretName"));
  }

  // The key defaults to on.
  @Test
  public void testNodeExporterRenderedAtSupportedVersion() throws IOException {
    ybSoftwareVersion = NodeExporterSidecarTestUtil.SUPPORTED_VERSION;

    assertEquals(
        ImmutableMap.of("enabled", true, "port", 9300, "tls", ImmutableMap.of("enabled", false)),
        runHelmInstallAndReadOverrides(null).get("nodeExporter"));
  }

  @Test
  public void testNodeExporterOffWithKeyOff() throws IOException {
    ybSoftwareVersion = NodeExporterSidecarTestUtil.SUPPORTED_VERSION;
    RuntimeConfigEntry.upsert(defaultUniverse, "yb.kubernetes.node_exporter.enabled", "false");

    assertEquals(
        ImmutableMap.of("enabled", false, "tls", ImmutableMap.of("enabled", false)),
        runHelmInstallAndReadOverrides(null).get("nodeExporter"));
  }

  @Test
  public void testNodeExporterTlsOnWithSidecarTlsKeyAndNodeToNode() throws IOException {
    ybSoftwareVersion = KubernetesUtil.MIN_VERSION_NODE_EXPORTER_SIDECAR_STABLE;
    UniverseDefinitionTaskParams details = defaultUniverse.getUniverseDetails();
    defaultUserIntent.enableNodeToNodeEncrypt = true;
    details.upsertPrimaryCluster(defaultUserIntent, null, null);
    details.rootCA = defaultCert.getUuid();
    defaultUniverse.setUniverseDetails(details);
    defaultUniverse.save();
    RuntimeConfigEntry.upsert(defaultUniverse, "yb.kubernetes.node_exporter.enabled", "true");
    RuntimeConfigEntry.upsert(defaultUniverse, "yb.node_exporter.tls.enabled", "true");

    assertEquals(ImmutableMap.of("enabled", true), nodeExporterTls(null));
  }

  @Test
  public void testNodeExporterTlsUserOverridesCannotTurnItOn() throws IOException {
    ybSoftwareVersion = KubernetesUtil.MIN_VERSION_NODE_EXPORTER_SIDECAR_STABLE;

    assertEquals(
        ImmutableMap.of("enabled", false),
        nodeExporterTls(
            ImmutableMap.of(
                "nodeExporter", ImmutableMap.of("tls", ImmutableMap.of("enabled", true)))));
  }

  private Object nodeExporterTls(Map<String, Object> universeOverrides) throws IOException {
    return ((Map<String, Object>)
            runHelmInstallAndReadOverrides(universeOverrides).get("nodeExporter"))
        .get("tls");
  }

  @Test
  public void testNodeExporterUserOverridesCannotTurnItOn() throws IOException {
    ybSoftwareVersion = NodeExporterSidecarTestUtil.SUPPORTED_VERSION;
    RuntimeConfigEntry.upsert(defaultUniverse, "yb.kubernetes.node_exporter.enabled", "false");

    Map<String, Object> overrides =
        runHelmInstallAndReadOverrides(
            ImmutableMap.of("nodeExporter", ImmutableMap.of("enabled", true)));

    assertEquals(false, ((Map<String, Object>) overrides.get("nodeExporter")).get("enabled"));
  }

  @Test
  public void testNodeExporterUserOverridesCannotTurnItOff() throws IOException {
    ybSoftwareVersion = NodeExporterSidecarTestUtil.SUPPORTED_VERSION;

    Map<String, Object> overrides =
        runHelmInstallAndReadOverrides(
            ImmutableMap.of("nodeExporter", ImmutableMap.of("enabled", false, "port", 9400)));

    assertEquals(
        ImmutableMap.of("enabled", true, "port", 9300, "tls", ImmutableMap.of("enabled", false)),
        overrides.get("nodeExporter"));
  }

  @Test
  public void testNodeExporterScrapedWhenSidecarRendered() throws IOException {
    ybSoftwareVersion = NodeExporterSidecarTestUtil.SUPPORTED_VERSION;

    Map<String, Object> job = nodeScrapeJob(runHelmInstallWithNodeMetricsExport());
    assertEquals("http", job.get("scheme"));
    assertEquals(
        ImmutableList.of("127.0.0.1:9300"),
        ((List<Map<String, Object>>) job.get("static_configs")).get(0).get("targets"));
  }

  @Test
  public void testNodeExporterScrapedOverHttpsWhenSidecarTlsRendered() throws IOException {
    ybSoftwareVersion = KubernetesUtil.MIN_VERSION_NODE_EXPORTER_SIDECAR_STABLE;
    UniverseDefinitionTaskParams details = defaultUniverse.getUniverseDetails();
    defaultUserIntent.enableNodeToNodeEncrypt = true;
    details.upsertPrimaryCluster(defaultUserIntent, null, null);
    details.rootCA = defaultCert.getUuid();
    defaultUniverse.setUniverseDetails(details);
    defaultUniverse.save();
    RuntimeConfigEntry.upsert(defaultUniverse, "yb.node_exporter.tls.enabled", "true");

    Map<String, Object> overrides = runHelmInstallWithNodeMetricsExport();
    assertEquals(
        ImmutableMap.of("enabled", true),
        ((Map<String, Object>) overrides.get("nodeExporter")).get("tls"));
    assertEquals("https", nodeScrapeJob(overrides).get("scheme"));
  }

  // The image tag falls back to the universe's version, but the sidecar does not.
  @Test
  public void testNodeExporterNotScrapedWithoutTaskVersion() throws IOException {
    ybSoftwareVersion = null;
    defaultUserIntent.ybSoftwareVersion = NodeExporterSidecarTestUtil.SUPPORTED_VERSION;
    UniverseDefinitionTaskParams details = defaultUniverse.getUniverseDetails();
    details.upsertPrimaryCluster(defaultUserIntent, null, null);
    defaultUniverse.setUniverseDetails(details);
    defaultUniverse.save();

    Map<String, Object> overrides = runHelmInstallWithNodeMetricsExport();
    assertEquals(false, ((Map<String, Object>) overrides.get("nodeExporter")).get("enabled"));
    assertNull(nodeScrapeJob(overrides));
  }

  /**
   * Runs a HELM_INSTALL exporting tserver and node metrics to a Datadog provider, and returns the
   * rendered overrides.
   */
  private Map<String, Object> runHelmInstallWithNodeMetricsExport() throws IOException {
    com.yugabyte.yw.models.helpers.telemetry.DataDogConfig dataDogConfig =
        new com.yugabyte.yw.models.helpers.telemetry.DataDogConfig();
    dataDogConfig.setType(com.yugabyte.yw.models.helpers.telemetry.ProviderType.DATA_DOG);
    dataDogConfig.setSite("ddsite");
    dataDogConfig.setApiKey("apikey");
    com.yugabyte.yw.models.TelemetryProvider tp = new com.yugabyte.yw.models.TelemetryProvider();
    tp.setUuid(UUID.randomUUID());
    tp.setCustomerUUID(defaultCustomer.getUuid());
    tp.setName("dd-tp");
    tp.setConfig(dataDogConfig);
    tp.setTags(ImmutableMap.of());
    tp.save();
    com.yugabyte.yw.models.helpers.exporters.metrics.UniverseMetricsExporterConfig exporter =
        new com.yugabyte.yw.models.helpers.exporters.metrics.UniverseMetricsExporterConfig();
    exporter.setExporterUuid(tp.getUuid());
    com.yugabyte.yw.models.helpers.exporters.metrics.MetricsExportConfig metricsExportConfig =
        new com.yugabyte.yw.models.helpers.exporters.metrics.MetricsExportConfig();
    metricsExportConfig.setUniverseMetricsExporterConfig(ImmutableList.of(exporter));
    metricsExportConfig.setScrapeConfigTargets(
        EnumSet.of(ScrapeConfigTargetType.TSERVER_EXPORT, ScrapeConfigTargetType.NODE_EXPORT));

    createExecutor(
            KubernetesCommandExecutor.CommandType.HELM_INSTALL,
            true,
            com.yugabyte.yw.common.export.TelemetryConfig.builder()
                .metricsExportConfig(metricsExportConfig)
                .build())
        .run();
    ArgumentCaptor<String> overrideFile = ArgumentCaptor.forClass(String.class);
    verify(kubernetesManager, times(1))
        .helmInstall(
            any(),
            any(),
            any(),
            any(),
            any(),
            any(),
            overrideFile.capture(),
            isNull(),
            anyBoolean());
    // The secret env entries carry Java type tags that a plain Yaml can't construct.
    return new Yaml()
        .loadAs(
            FileUtils.readFileToString(new File(overrideFile.getValue()), Charset.defaultCharset())
                .replaceAll("!!\\S+", ""),
            Map.class);
  }

  /** The collector's node_exporter scrape job in the rendered overrides, or null. */
  private static Map<String, Object> nodeScrapeJob(Map<String, Object> overrides) {
    Map<String, Object> receiver =
        (Map<String, Object>)
            ((Map<String, Object>)
                    new Yaml()
                        .<Map<String, Object>>load(
                            (String)
                                ((Map<String, Object>) overrides.get("otelCollector"))
                                    .get("config"))
                        .get("receivers"))
                .get("prometheus/yugabyte");
    return ((List<Map<String, Object>>)
            ((Map<String, Object>) receiver.get("config")).get("scrape_configs"))
        .stream().filter(j -> "node".equals(j.get("job_name"))).findFirst().orElse(null);
  }

  /** Runs a HELM_INSTALL with the given universe overrides and returns the rendered overrides. */
  private Map<String, Object> runHelmInstallAndReadOverrides(Map<String, Object> universeOverrides)
      throws IOException {
    KubernetesCommandExecutor kubernetesCommandExecutor =
        createExecutor(
            KubernetesCommandExecutor.CommandType.HELM_INSTALL, /* set namespace */ true);
    kubernetesCommandExecutor.taskParams().universeOverrides = universeOverrides;
    kubernetesCommandExecutor.run();
    ArgumentCaptor<String> expectedOverrideFile = ArgumentCaptor.forClass(String.class);
    verify(kubernetesManager, times(1))
        .helmInstall(
            any(),
            any(),
            any(),
            any(),
            any(),
            any(),
            expectedOverrideFile.capture(),
            isNull(),
            eq(true));
    try (InputStream is = new FileInputStream(new File(expectedOverrideFile.getValue()))) {
      return new Yaml().loadAs(is, Map.class);
    }
  }

  @Test
  public void testHelmInstallReadReplicaWithCustomResourcesHasNoMasterResources()
      throws IOException {
    RuntimeConfigEntry.upsertGlobal(GlobalConfKeys.usek8sCustomResources.getKey(), "true");
    UniverseDefinitionTaskParams.UserIntent rrIntent =
        getTestUserIntent(defaultRegion, defaultProvider, instanceType, numNodes);
    rrIntent.replicationFactor = 1;
    rrIntent.ybSoftwareVersion = ybSoftwareVersion;
    rrIntent.masterK8SNodeResourceSpec = null;
    rrIntent.tserverK8SNodeResourceSpec = new K8SNodeResourceSpec();
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            ApiUtils.mockUniverseUpdaterWithReadReplica(
                rrIntent, defaultUniverse.getUniverseDetails().getPrimaryCluster().placementInfo));

    KubernetesCommandExecutor kubernetesCommandExecutor =
        createExecutor(
            KubernetesCommandExecutor.CommandType.HELM_INSTALL, /* set namespace */ true);
    kubernetesCommandExecutor.taskParams().isReadOnlyCluster = true;
    kubernetesCommandExecutor.run();

    ArgumentCaptor<String> expectedOverrideFile = ArgumentCaptor.forClass(String.class);
    verify(kubernetesManager, times(1))
        .helmInstall(
            any(),
            any(),
            any(),
            any(),
            any(),
            any(),
            expectedOverrideFile.capture(),
            isNull(),
            eq(true));
    Map<String, Object> overrides;
    try (InputStream is = new FileInputStream(new File(expectedOverrideFile.getValue()))) {
      overrides = new Yaml().loadAs(is, Map.class);
    }
    Map<String, Object> resourceOverrides = (Map<String, Object>) overrides.get("resource");
    assertFalse(resourceOverrides.containsKey("master"));
    assertTrue(resourceOverrides.containsKey("tserver"));
    assertNull(
        kubernetesCommandExecutor
            .taskParams()
            .universeDetails
            .getReadOnlyClusters()
            .get(0)
            .userIntent
            .getMasterK8SNodeResourceSpec(defaultProvider.getUuid()));
  }

  @Test
  public void testHelmInstallNewUniverseOmitsMasterJoinExistingUniverseGflag() throws IOException {
    KubernetesCommandExecutor kubernetesCommandExecutor =
        createExecutor(
            KubernetesCommandExecutor.CommandType.HELM_INSTALL, /* set namespace */ true);
    kubernetesCommandExecutor.taskParams().masterJoinExistingCluster = false;
    kubernetesCommandExecutor.run();

    ArgumentCaptor<String> expectedYbSoftwareVersion = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<UUID> expectedProviderUUID = ArgumentCaptor.forClass(UUID.class);
    ArgumentCaptor<String> expectedNodePrefix = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<String> expectedNamespace = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<String> expectedOverrideFile = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<Map<String, String>> expectedConfig = ArgumentCaptor.forClass(Map.class);
    ArgumentCaptor<UUID> expectedUniverseUUID = ArgumentCaptor.forClass(UUID.class);
    verify(kubernetesManager, times(1))
        .helmInstall(
            expectedUniverseUUID.capture(),
            expectedYbSoftwareVersion.capture(),
            expectedConfig.capture(),
            expectedProviderUUID.capture(),
            expectedNodePrefix.capture(),
            expectedNamespace.capture(),
            expectedOverrideFile.capture(),
            isNull(),
            eq(true));
    assertEquals(ybSoftwareVersion, expectedYbSoftwareVersion.getValue());
    assertEquals(config, expectedConfig.getValue());
    assertEquals(defaultProvider.getUuid(), expectedProviderUUID.getValue());
    assertEquals(defaultUniverse.getUniverseDetails().nodePrefix, expectedNodePrefix.getValue());
    assertEquals(namespace, expectedNamespace.getValue());
    String overrideFileRegex = "(.*)" + defaultUniverse.getUniverseUUID() + "(.*).yml";
    assertThat(expectedOverrideFile.getValue(), RegexMatcher.matchesRegex(overrideFileRegex));
    Yaml yaml = new Yaml();
    InputStream is = new FileInputStream(new File(expectedOverrideFile.getValue()));
    Map<String, Object> overrides = yaml.loadAs(is, Map.class);

    // TODO implement exposeAll false case
    assertEquals(getExpectedOverrides(true, false /* masterJoinExistingCluster */), overrides);
  }

  private void saveNewInstallGFlags(boolean applyNewInstallGFlags) {
    Map<String, String> newInstallFlags =
        ImmutableMap.of(
            "yb_enable_read_committed_isolation",
            "true",
            GFlagsUtil.YSQL_PG_CONF_CSV,
            "yb_enable_cbo=on");
    SpecificGFlags.PerProcessFlags newInstallGFlags = new SpecificGFlags.PerProcessFlags();
    newInstallGFlags.value.put(ServerType.MASTER, newInstallFlags);
    newInstallGFlags.value.put(ServerType.TSERVER, newInstallFlags);
    defaultUniverse.setNewInstallGFlags(newInstallGFlags);
    if (applyNewInstallGFlags) {
      defaultUniverse.updateConfig(
          ImmutableMap.of(Universe.K8S_APPLY_NEW_INSTALL_GFLAGS, Boolean.toString(true)));
    }
    defaultUniverse.save();
  }

  private Map<String, Object> runHelmInstallAndGetOverrides() throws IOException {
    createExecutor(KubernetesCommandExecutor.CommandType.HELM_INSTALL, /* set namespace */ true)
        .run();
    ArgumentCaptor<String> overrideFile = ArgumentCaptor.forClass(String.class);
    verify(kubernetesManager, times(1))
        .helmInstall(
            any(UUID.class),
            any(String.class),
            any(Map.class),
            any(UUID.class),
            any(String.class),
            any(String.class),
            overrideFile.capture(),
            isNull(),
            eq(true));
    try (InputStream is = new FileInputStream(overrideFile.getValue())) {
      return new Yaml().loadAs(is, Map.class);
    }
  }

  @SuppressWarnings("unchecked")
  private static Map<String, Object> getGFlagOverrides(
      Map<String, Object> overrides, String serverType) {
    return (Map<String, Object>) ((Map<String, Object>) overrides.get("gflags")).get(serverType);
  }

  @Test
  public void testHelmInstallAppliesNewInstallGFlags() throws IOException {
    saveNewInstallGFlags(true /* applyNewInstallGFlags */);

    Map<String, Object> overrides = runHelmInstallAndGetOverrides();

    Map<String, Object> expectedOverrides = getExpectedOverrides(true);
    for (String serverType : ImmutableList.of("master", "tserver")) {
      Map<String, Object> expectedGFlags = getGFlagOverrides(expectedOverrides, serverType);
      expectedGFlags.put("yb_enable_read_committed_isolation", "true");
      expectedGFlags.put(GFlagsUtil.YSQL_PG_CONF_CSV, "yb_enable_cbo=on");
    }
    assertEquals(expectedOverrides, overrides);
  }

  @Test
  public void testHelmInstallNewInstallGFlagsKeepUserValues() throws IOException {
    defaultUserIntent.masterGFlags =
        new HashMap<>(
            ImmutableMap.of(
                "yb_enable_read_committed_isolation",
                "false",
                GFlagsUtil.YSQL_PG_CONF_CSV,
                "yb_enable_cbo=off"));
    defaultUserIntent.tserverGFlags =
        new HashMap<>(ImmutableMap.of(GFlagsUtil.YSQL_PG_CONF_CSV, "log_statement=ddl"));
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            ApiUtils.mockUniverseUpdater(defaultUserIntent, "host", true));
    saveNewInstallGFlags(true /* applyNewInstallGFlags */);

    Map<String, Object> overrides = runHelmInstallAndGetOverrides();

    // The master keeps the user's values, including yb_enable_cbo inside ysql_pg_conf_csv. The
    // tserver's ysql_pg_conf_csv gets the new install entry appended to the user's.
    Map<String, Object> expectedOverrides = getExpectedOverrides(true);
    Map<String, Object> expectedTserverGFlags = getGFlagOverrides(expectedOverrides, "tserver");
    expectedTserverGFlags.put("yb_enable_read_committed_isolation", "true");
    expectedTserverGFlags.put(GFlagsUtil.YSQL_PG_CONF_CSV, "log_statement=ddl,yb_enable_cbo=on");
    assertEquals(expectedOverrides, overrides);
  }

  @Test
  public void testHelmInstallSkipsNewInstallGFlagsWithoutApplyConfig() throws IOException {
    saveNewInstallGFlags(false /* applyNewInstallGFlags */);

    assertEquals(getExpectedOverrides(true), runHelmInstallAndGetOverrides());
  }

  @Test
  public void testHelmUpgradeAppliesNewInstallGFlags() throws IOException {
    saveNewInstallGFlags(true /* applyNewInstallGFlags */);
    KubernetesCommandExecutor kubernetesCommandExecutor =
        createExecutor(
            KubernetesCommandExecutor.CommandType.HELM_UPGRADE,
            defaultUniverse.getUniverseDetails().getPrimaryCluster().placementInfo);
    kubernetesCommandExecutor.taskParams().namespace = namespace;
    kubernetesCommandExecutor.run();

    ArgumentCaptor<String> overrideFile = ArgumentCaptor.forClass(String.class);
    verify(kubernetesManager, times(1))
        .helmUpgrade(
            any(UUID.class),
            any(String.class),
            any(Map.class),
            any(String.class),
            any(String.class),
            overrideFile.capture(),
            isNull(),
            eq(true));
    Map<String, Object> overrides;
    try (InputStream is = new FileInputStream(overrideFile.getValue())) {
      overrides = new Yaml().loadAs(is, Map.class);
    }
    for (String serverType : ImmutableList.of("master", "tserver")) {
      Map<String, Object> gflags = getGFlagOverrides(overrides, serverType);
      assertEquals("true", gflags.get("yb_enable_read_committed_isolation"));
      assertEquals("yb_enable_cbo=on", gflags.get(GFlagsUtil.YSQL_PG_CONF_CSV));
    }
  }

  private KubernetesCommandExecutor executorWaitingForReady(
      KubernetesCommandExecutor.CommandType commandType, boolean waitForReady) {
    KubernetesCommandExecutor executor =
        createExecutor(
            commandType, defaultUniverse.getUniverseDetails().getPrimaryCluster().placementInfo);
    executor.taskParams().namespace = namespace;
    executor.taskParams().waitForReady = waitForReady;
    return executor;
  }

  @Test
  public void testHelmInstallWithoutReadyWait() {
    executorWaitingForReady(KubernetesCommandExecutor.CommandType.HELM_INSTALL, false).run();
    verify(kubernetesManager, times(1))
        .helmInstall(any(), any(), any(), any(), any(), any(), any(), isNull(), eq(false));
    verify(kubernetesManager, times(0))
        .helmInstall(any(), any(), any(), any(), any(), any(), any(), isNull(), eq(true));
  }

  @Test
  public void testHelmUpgradeWithoutReadyWait() {
    executorWaitingForReady(KubernetesCommandExecutor.CommandType.HELM_UPGRADE, false).run();
    verify(kubernetesManager, times(1))
        .helmUpgrade(any(), any(), any(), any(), any(), any(), isNull(), eq(false));
    verify(kubernetesManager, times(0))
        .helmUpgrade(any(), any(), any(), any(), any(), any(), any(), eq(true));
  }

  // Params saved by a YBA without this field must keep helm's wait: read stored task JSON that has
  // no waitForReady key, as a retry after an upgrade does.
  @Test
  public void testHelmUpgradeWaitsForReadyByDefault() {
    KubernetesCommandExecutor executor =
        createExecutor(
            KubernetesCommandExecutor.CommandType.HELM_UPGRADE,
            defaultUniverse.getUniverseDetails().getPrimaryCluster().placementInfo);
    executor.taskParams().namespace = namespace;
    ObjectNode storedParams = (ObjectNode) Json.toJson(executor.taskParams());
    storedParams.remove("waitForReady");
    executor.initialize(Json.fromJson(storedParams, KubernetesCommandExecutor.Params.class));
    assertTrue(executor.taskParams().waitForReady);
    executor.run();
    verify(kubernetesManager, times(1))
        .helmUpgrade(any(), any(), any(), any(), any(), any(), isNull(), eq(true));
  }

  @Test
  public void testHelmUpgradeProcessesMasterHbaConfWithOidcEnhancements() throws IOException {
    String hbaConf = "host all all 0.0.0.0/0 jwt jwks={\"keys\":[]}";
    defaultUserIntent.enableYSQLAuth = true;
    defaultUserIntent.masterGFlags =
        new HashMap<>(ImmutableMap.of(GFlagsUtil.YSQL_HBA_CONF_CSV, hbaConf));
    defaultUserIntent.tserverGFlags =
        new HashMap<>(ImmutableMap.of(GFlagsUtil.YSQL_HBA_CONF_CSV, hbaConf));
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            ApiUtils.mockUniverseUpdater(defaultUserIntent, "host", true));
    RuntimeConfigEntry.upsertGlobal(GlobalConfKeys.oidcFeatureEnhancements.getKey(), "true");

    UUID clusterUUID = defaultUniverse.getUniverseDetails().getPrimaryCluster().uuid;
    File jwksDir =
        new File(
            runtimeConfGetter.getGlobalConf(GlobalConfKeys.ybTmpDirectoryPath),
            clusterUUID.toString());
    try {
      KubernetesCommandExecutor kubernetesCommandExecutor =
          createExecutor(
              KubernetesCommandExecutor.CommandType.HELM_UPGRADE,
              defaultUniverse.getUniverseDetails().getPrimaryCluster().placementInfo);
      kubernetesCommandExecutor.taskParams().namespace = namespace;
      kubernetesCommandExecutor
          .taskParams()
          .universeDetails
          .setUniverseUUID(defaultUniverse.getUniverseUUID());
      kubernetesCommandExecutor.run();

      ArgumentCaptor<String> overrideFile = ArgumentCaptor.forClass(String.class);
      verify(kubernetesManager, times(1))
          .helmUpgrade(
              any(UUID.class),
              any(String.class),
              any(Map.class),
              any(String.class),
              any(String.class),
              overrideFile.capture(),
              isNull(),
              eq(true));
      Map<String, Object> overrides;
      try (InputStream is = new FileInputStream(overrideFile.getValue())) {
        overrides = new Yaml().loadAs(is, Map.class);
      }

      String[] jwksFiles = jwksDir.list();
      assertNotNull(jwksFiles);
      assertEquals(1, jwksFiles.length);
      String remoteJwksPath = "/mnt/disk0/yw-data/conf/gflag_files/" + jwksFiles[0];
      for (String serverType : ImmutableList.of("master", "tserver")) {
        String processedHbaConf =
            (String) getGFlagOverrides(overrides, serverType).get(GFlagsUtil.YSQL_HBA_CONF_CSV);
        assertThat(processedHbaConf, containsString("jwt_jwks_path="));
        assertThat(processedHbaConf, containsString(remoteJwksPath));
        assertFalse(processedHbaConf.contains("jwks={"));
      }
    } finally {
      FileUtils.deleteDirectory(jwksDir);
    }
  }

  @Test
  public void testHelmInstallIPV6() throws IOException {
    defaultUserIntent.enableIPV6 = true;
    Universe u =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            ApiUtils.mockUniverseUpdater(defaultUserIntent, "host", true));

    KubernetesCommandExecutor kubernetesCommandExecutor =
        createExecutor(
            KubernetesCommandExecutor.CommandType.HELM_INSTALL, /* set namespace */ true);
    kubernetesCommandExecutor.run();

    ArgumentCaptor<String> expectedYbSoftwareVersion = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<UUID> expectedProviderUUID = ArgumentCaptor.forClass(UUID.class);
    ArgumentCaptor<String> expectedNodePrefix = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<String> expectedNamespace = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<String> expectedOverrideFile = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<Map<String, String>> expectedConfig = ArgumentCaptor.forClass(Map.class);
    ArgumentCaptor<UUID> expectedUniverseUUID = ArgumentCaptor.forClass(UUID.class);
    verify(kubernetesManager, times(1))
        .helmInstall(
            expectedUniverseUUID.capture(),
            expectedYbSoftwareVersion.capture(),
            expectedConfig.capture(),
            expectedProviderUUID.capture(),
            expectedNodePrefix.capture(),
            expectedNamespace.capture(),
            expectedOverrideFile.capture(),
            isNull(),
            eq(true));
    assertEquals(ybSoftwareVersion, expectedYbSoftwareVersion.getValue());
    assertEquals(config, expectedConfig.getValue());
    assertEquals(defaultProvider.getUuid(), expectedProviderUUID.getValue());
    assertEquals(defaultUniverse.getUniverseDetails().nodePrefix, expectedNodePrefix.getValue());
    assertEquals(namespace, expectedNamespace.getValue());

    String overrideFileRegex = "(.*)" + defaultUniverse.getUniverseUUID() + "(.*).yml";
    assertThat(expectedOverrideFile.getValue(), RegexMatcher.matchesRegex(overrideFileRegex));
    Yaml yaml = new Yaml();
    InputStream is = new FileInputStream(new File(expectedOverrideFile.getValue()));
    Map<String, Object> overrides = yaml.loadAs(is, Map.class);

    assertEquals(getExpectedOverrides(true), overrides);
  }

  @Test
  public void testHelmInstallWithoutLoadbalancer() throws IOException {
    defaultUserIntent.enableExposingService = ExposingServiceState.UNEXPOSED;
    Universe u =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            ApiUtils.mockUniverseUpdater(defaultUserIntent, "host", true));

    KubernetesCommandExecutor kubernetesCommandExecutor =
        createExecutor(
            KubernetesCommandExecutor.CommandType.HELM_INSTALL, /* set namespace */ true);
    kubernetesCommandExecutor.run();

    ArgumentCaptor<String> expectedYbSoftwareVersion = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<UUID> expectedProviderUUID = ArgumentCaptor.forClass(UUID.class);
    ArgumentCaptor<String> expectedNodePrefix = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<String> expectedNamespace = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<String> expectedOverrideFile = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<Map<String, String>> expectedConfig = ArgumentCaptor.forClass(Map.class);
    ArgumentCaptor<UUID> expectedUniverseUUID = ArgumentCaptor.forClass(UUID.class);
    verify(kubernetesManager, times(1))
        .helmInstall(
            expectedUniverseUUID.capture(),
            expectedYbSoftwareVersion.capture(),
            expectedConfig.capture(),
            expectedProviderUUID.capture(),
            expectedNodePrefix.capture(),
            expectedNamespace.capture(),
            expectedOverrideFile.capture(),
            isNull(),
            eq(true));
    assertEquals(ybSoftwareVersion, expectedYbSoftwareVersion.getValue());
    assertEquals(config, expectedConfig.getValue());
    assertEquals(defaultProvider.getUuid(), expectedProviderUUID.getValue());
    assertEquals(defaultUniverse.getUniverseDetails().nodePrefix, expectedNodePrefix.getValue());
    assertEquals(namespace, expectedNamespace.getValue());
    String overrideFileRegex = "(.*)" + defaultUniverse.getUniverseUUID() + "(.*).yml";
    assertThat(expectedOverrideFile.getValue(), RegexMatcher.matchesRegex(overrideFileRegex));
    Yaml yaml = new Yaml();
    InputStream is = new FileInputStream(new File(expectedOverrideFile.getValue()));
    Map<String, Object> overrides = yaml.loadAs(is, Map.class);

    assertEquals(getExpectedOverrides(true), overrides);
  }

  @Test
  public void testHelmInstallWithGflags() throws IOException {
    defaultUserIntent.masterGFlags = new HashMap<>(ImmutableMap.of("yb-master-flag", "demo-flag"));
    defaultUserIntent.tserverGFlags =
        new HashMap<>(ImmutableMap.of("yb-tserver-flag", "demo-flag"));
    defaultUserIntent.ybSoftwareVersion = ybSoftwareVersion;
    Universe u =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            ApiUtils.mockUniverseUpdater(defaultUserIntent, "host", true));

    KubernetesCommandExecutor kubernetesCommandExecutor =
        createExecutor(
            KubernetesCommandExecutor.CommandType.HELM_INSTALL, /* set namespace */ true);
    kubernetesCommandExecutor.run();

    ArgumentCaptor<String> expectedYbSoftwareVersion = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<UUID> expectedProviderUUID = ArgumentCaptor.forClass(UUID.class);
    ArgumentCaptor<String> expectedNodePrefix = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<String> expectedNamespace = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<String> expectedOverrideFile = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<Map<String, String>> expectedConfig = ArgumentCaptor.forClass(Map.class);
    ArgumentCaptor<UUID> expectedUniverseUUID = ArgumentCaptor.forClass(UUID.class);
    verify(kubernetesManager, times(1))
        .helmInstall(
            expectedUniverseUUID.capture(),
            expectedYbSoftwareVersion.capture(),
            expectedConfig.capture(),
            expectedProviderUUID.capture(),
            expectedNodePrefix.capture(),
            expectedNamespace.capture(),
            expectedOverrideFile.capture(),
            isNull(),
            eq(true));
    assertEquals(ybSoftwareVersion, expectedYbSoftwareVersion.getValue());
    assertEquals(defaultProvider.getUuid(), expectedProviderUUID.getValue());
    assertEquals(config, expectedConfig.getValue());
    assertEquals(defaultUniverse.getUniverseDetails().nodePrefix, expectedNodePrefix.getValue());
    assertEquals(namespace, expectedNamespace.getValue());

    String overrideFileRegex = "(.*)" + defaultUniverse.getUniverseUUID() + "(.*).yml";
    assertThat(expectedOverrideFile.getValue(), RegexMatcher.matchesRegex(overrideFileRegex));
    Yaml yaml = new Yaml();
    InputStream is = new FileInputStream(new File(expectedOverrideFile.getValue()));
    Map<String, Object> overrides = yaml.loadAs(is, Map.class);
    // TODO implement exposeAll false case
    assertEquals(getExpectedOverrides(true), overrides);
  }

  @Test
  public void testHelmInstallWithTLS() throws IOException {
    UniverseDefinitionTaskParams details = defaultUniverse.getUniverseDetails();
    defaultUserIntent.masterGFlags = new HashMap<>(ImmutableMap.of("yb-master-flag", "demo-flag"));
    defaultUserIntent.tserverGFlags =
        new HashMap<>(ImmutableMap.of("yb-tserver-flag", "demo-flag"));
    defaultUserIntent.ybSoftwareVersion = ybSoftwareVersion;
    defaultUserIntent.enableNodeToNodeEncrypt = true;
    defaultUserIntent.enableClientToNodeEncrypt = true;
    details.upsertPrimaryCluster(defaultUserIntent, null, null);
    details.rootCA = defaultCert.getUuid();
    defaultUniverse.setUniverseDetails(details);
    defaultUniverse.save();

    KubernetesCommandExecutor kubernetesCommandExecutor =
        createExecutor(
            KubernetesCommandExecutor.CommandType.HELM_INSTALL, /* set namespace */ true);
    kubernetesCommandExecutor.run();

    ArgumentCaptor<String> expectedYbSoftwareVersion = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<UUID> expectedProviderUUID = ArgumentCaptor.forClass(UUID.class);
    ArgumentCaptor<String> expectedNodePrefix = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<String> expectedNamespace = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<String> expectedOverrideFile = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<Map<String, String>> expectedConfig = ArgumentCaptor.forClass(Map.class);
    ArgumentCaptor<UUID> expectedUniverseUUID = ArgumentCaptor.forClass(UUID.class);
    verify(kubernetesManager, times(1))
        .helmInstall(
            expectedUniverseUUID.capture(),
            expectedYbSoftwareVersion.capture(),
            expectedConfig.capture(),
            expectedProviderUUID.capture(),
            expectedNodePrefix.capture(),
            expectedNamespace.capture(),
            expectedOverrideFile.capture(),
            isNull(),
            eq(true));
    assertEquals(ybSoftwareVersion, expectedYbSoftwareVersion.getValue());
    assertEquals(defaultProvider.getUuid(), expectedProviderUUID.getValue());
    assertEquals(config, expectedConfig.getValue());
    assertEquals(defaultUniverse.getUniverseDetails().nodePrefix, expectedNodePrefix.getValue());
    assertEquals(namespace, expectedNamespace.getValue());

    String overrideFileRegex = "(.*)" + defaultUniverse.getUniverseUUID() + "(.*).yml";
    assertThat(expectedOverrideFile.getValue(), RegexMatcher.matchesRegex(overrideFileRegex));
    Yaml yaml = new Yaml();
    InputStream is = new FileInputStream(new File(expectedOverrideFile.getValue()));
    Map<String, Object> overrides = yaml.loadAs(is, Map.class);

    // TODO implement exposeAll false case
    assertEquals(getExpectedOverrides(true), overrides);
  }

  @Test
  public void testHelmInstallWithTLSNodeToNode() throws IOException {
    UniverseDefinitionTaskParams details = defaultUniverse.getUniverseDetails();
    defaultUserIntent.masterGFlags = new HashMap<>(ImmutableMap.of("yb-master-flag", "demo-flag"));
    defaultUserIntent.tserverGFlags =
        new HashMap<>(ImmutableMap.of("yb-tserver-flag", "demo-flag"));
    defaultUserIntent.ybSoftwareVersion = ybSoftwareVersion;
    defaultUserIntent.enableNodeToNodeEncrypt = true;
    defaultUserIntent.enableClientToNodeEncrypt = false;
    details.upsertPrimaryCluster(defaultUserIntent, null, null);
    details.rootCA = defaultCert.getUuid();
    defaultUniverse.setUniverseDetails(details);
    defaultUniverse.save();
    KubernetesCommandExecutor kubernetesCommandExecutor =
        createExecutor(
            KubernetesCommandExecutor.CommandType.HELM_INSTALL, /* set namespace */ true);
    kubernetesCommandExecutor.run();

    ArgumentCaptor<String> expectedYbSoftwareVersion = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<UUID> expectedProviderUUID = ArgumentCaptor.forClass(UUID.class);
    ArgumentCaptor<String> expectedNodePrefix = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<String> expectedNamespace = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<String> expectedOverrideFile = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<Map<String, String>> expectedConfig = ArgumentCaptor.forClass(Map.class);
    ArgumentCaptor<UUID> expectedUniverseUUID = ArgumentCaptor.forClass(UUID.class);
    verify(kubernetesManager, times(1))
        .helmInstall(
            expectedUniverseUUID.capture(),
            expectedYbSoftwareVersion.capture(),
            expectedConfig.capture(),
            expectedProviderUUID.capture(),
            expectedNodePrefix.capture(),
            expectedNamespace.capture(),
            expectedOverrideFile.capture(),
            isNull(),
            eq(true));
    assertEquals(ybSoftwareVersion, expectedYbSoftwareVersion.getValue());
    assertEquals(defaultProvider.getUuid(), expectedProviderUUID.getValue());
    assertEquals(config, expectedConfig.getValue());
    assertEquals(defaultUniverse.getUniverseDetails().nodePrefix, expectedNodePrefix.getValue());
    assertEquals(namespace, expectedNamespace.getValue());

    String overrideFileRegex = "(.*)" + defaultUniverse.getUniverseUUID() + "(.*).yml";
    assertThat(expectedOverrideFile.getValue(), RegexMatcher.matchesRegex(overrideFileRegex));
    Yaml yaml = new Yaml();
    InputStream is = new FileInputStream(new File(expectedOverrideFile.getValue()));
    Map<String, Object> overrides = yaml.loadAs(is, Map.class);

    // TODO implement exposeAll false case
    assertEquals(getExpectedOverrides(true), overrides);
  }

  @Test
  public void testHelmInstallWithTLSClientToServer() throws IOException {
    UniverseDefinitionTaskParams details = defaultUniverse.getUniverseDetails();
    defaultUserIntent.masterGFlags = new HashMap<>(ImmutableMap.of("yb-master-flag", "demo-flag"));
    defaultUserIntent.tserverGFlags =
        new HashMap<>(ImmutableMap.of("yb-tserver-flag", "demo-flag"));
    defaultUserIntent.ybSoftwareVersion = ybSoftwareVersion;
    defaultUserIntent.enableNodeToNodeEncrypt = false;
    defaultUserIntent.enableClientToNodeEncrypt = true;
    details.upsertPrimaryCluster(defaultUserIntent, null, null);
    details.rootCA = defaultCert.getUuid();
    defaultUniverse.setUniverseDetails(details);
    defaultUniverse.save();
    KubernetesCommandExecutor kubernetesCommandExecutor =
        createExecutor(
            KubernetesCommandExecutor.CommandType.HELM_INSTALL, /* set namespace */ true);
    kubernetesCommandExecutor.run();

    ArgumentCaptor<String> expectedYbSoftwareVersion = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<UUID> expectedProviderUUID = ArgumentCaptor.forClass(UUID.class);
    ArgumentCaptor<String> expectedNodePrefix = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<String> expectedNamespace = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<String> expectedOverrideFile = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<Map<String, String>> expectedConfig = ArgumentCaptor.forClass(Map.class);
    ArgumentCaptor<UUID> expectedUniverseUUID = ArgumentCaptor.forClass(UUID.class);
    verify(kubernetesManager, times(1))
        .helmInstall(
            expectedUniverseUUID.capture(),
            expectedYbSoftwareVersion.capture(),
            expectedConfig.capture(),
            expectedProviderUUID.capture(),
            expectedNodePrefix.capture(),
            expectedNamespace.capture(),
            expectedOverrideFile.capture(),
            isNull(),
            eq(true));
    assertEquals(ybSoftwareVersion, expectedYbSoftwareVersion.getValue());
    assertEquals(defaultProvider.getUuid(), expectedProviderUUID.getValue());
    assertEquals(config, expectedConfig.getValue());
    assertEquals(defaultUniverse.getUniverseDetails().nodePrefix, expectedNodePrefix.getValue());
    assertEquals(namespace, expectedNamespace.getValue());

    String overrideFileRegex = "(.*)" + defaultUniverse.getUniverseUUID() + "(.*).yml";
    assertThat(expectedOverrideFile.getValue(), RegexMatcher.matchesRegex(overrideFileRegex));
    Yaml yaml = new Yaml();
    InputStream is = new FileInputStream(new File(expectedOverrideFile.getValue()));
    Map<String, Object> overrides = yaml.loadAs(is, Map.class);

    // TODO implement exposeAll false case
    assertEquals(getExpectedOverrides(true), overrides);
  }

  private void testHelmInstallForInstanceType(String instanceType) throws IOException {
    defaultUniverse = updateUniverseDetails(instanceType);
    KubernetesCommandExecutor kubernetesCommandExecutor =
        createExecutor(
            KubernetesCommandExecutor.CommandType.HELM_INSTALL, /* set namespace */ true);
    kubernetesCommandExecutor.run();

    ArgumentCaptor<String> expectedYbSoftwareVersion = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<UUID> expectedProviderUUID = ArgumentCaptor.forClass(UUID.class);
    ArgumentCaptor<String> expectedNodePrefix = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<String> expectedNamespace = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<String> expectedOverrideFile = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<Map<String, String>> expectedConfig = ArgumentCaptor.forClass(Map.class);
    ArgumentCaptor<UUID> expectedUniverseUUID = ArgumentCaptor.forClass(UUID.class);
    verify(kubernetesManager, times(1))
        .helmInstall(
            expectedUniverseUUID.capture(),
            expectedYbSoftwareVersion.capture(),
            expectedConfig.capture(),
            expectedProviderUUID.capture(),
            expectedNodePrefix.capture(),
            expectedNamespace.capture(),
            expectedOverrideFile.capture(),
            isNull(),
            eq(true));
    assertEquals(ybSoftwareVersion, expectedYbSoftwareVersion.getValue());
    assertEquals(defaultProvider.getUuid(), expectedProviderUUID.getValue());
    assertEquals(config, expectedConfig.getValue());
    assertEquals(defaultUniverse.getUniverseDetails().nodePrefix, expectedNodePrefix.getValue());
    assertEquals(namespace, expectedNamespace.getValue());

    String overrideFileRegex = "(.*)" + defaultUniverse.getUniverseUUID() + "(.*).yml";
    assertThat(expectedOverrideFile.getValue(), RegexMatcher.matchesRegex(overrideFileRegex));
    Yaml yaml = new Yaml();
    InputStream is = new FileInputStream(new File(expectedOverrideFile.getValue()));
    Map<String, Object> overrides = yaml.loadAs(is, Map.class);
    Map<String, Object> resourceOverrides = (Map<String, Object>) overrides.get("resource");
    if (!runtimeConfGetter.getGlobalConf(GlobalConfKeys.usek8sCustomResources)) {
      if (instanceType.equals("dev")) {
        assertTrue(resourceOverrides.containsKey("master"));
      } else {
        assertFalse(resourceOverrides.containsKey("master"));
      }
    } else {
      // We are adding master to resource overrides default values
      assertTrue(resourceOverrides.containsKey("master"));
    }

    assertTrue(resourceOverrides.containsKey("tserver"));
    assertEquals(getExpectedOverrides(true), overrides);
  }

  @Test
  public void testHelmInstallForXSmallInstance() throws IOException {
    testHelmInstallForInstanceType("xsmall");
  }

  @Test
  public void testHelmInstallForDevInstance() throws IOException {
    testHelmInstallForInstanceType("dev");
  }

  @Test
  public void testHelmInstallForAnnotations() throws IOException {
    Map<String, String> defaultAnnotations = new HashMap<>();
    defaultAnnotations.put(
        "OVERRIDES",
        "serviceEndpoints:\n"
            + "  - name: yb-master-service\n"
            + "    type: LoadBalancer\n"
            + "    app: yb-master\n"
            + "    annotations:\n"
            + "      annotation-1: foo\n"
            + "    ports:\n"
            + "      ui: 7000\n\n"
            + "  - name: yb-tserver-service\n"
            + "    type: LoadBalancer\n"
            + "    app: yb-tserver\n"
            + "    ports:\n"
            + "      ycql-port: 9042\n"
            + "      yedis-port: 6379");
    defaultProvider.setConfigMap(defaultAnnotations);
    defaultProvider.save();
    KubernetesCommandExecutor kubernetesCommandExecutor =
        createExecutor(
            KubernetesCommandExecutor.CommandType.HELM_INSTALL, /* set namespace */ true);
    kubernetesCommandExecutor.run();

    ArgumentCaptor<String> expectedYbSoftwareVersion = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<UUID> expectedProviderUUID = ArgumentCaptor.forClass(UUID.class);
    ArgumentCaptor<String> expectedNodePrefix = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<String> expectedNamespace = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<String> expectedOverrideFile = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<Map<String, String>> expectedConfig = ArgumentCaptor.forClass(Map.class);
    ArgumentCaptor<UUID> expectedUniverseUUID = ArgumentCaptor.forClass(UUID.class);
    verify(kubernetesManager, times(1))
        .helmInstall(
            expectedUniverseUUID.capture(),
            expectedYbSoftwareVersion.capture(),
            expectedConfig.capture(),
            expectedProviderUUID.capture(),
            expectedNodePrefix.capture(),
            expectedNamespace.capture(),
            expectedOverrideFile.capture(),
            isNull(),
            eq(true));
    assertEquals(ybSoftwareVersion, expectedYbSoftwareVersion.getValue());
    assertEquals(config, expectedConfig.getValue());
    assertEquals(defaultProvider.getUuid(), expectedProviderUUID.getValue());
    assertEquals(defaultUniverse.getUniverseDetails().nodePrefix, expectedNodePrefix.getValue());
    assertEquals(namespace, expectedNamespace.getValue());

    String overrideFileRegex = "(.*)" + defaultUniverse.getUniverseUUID() + "(.*).yml";
    assertThat(expectedOverrideFile.getValue(), RegexMatcher.matchesRegex(overrideFileRegex));
    Yaml yaml = new Yaml();
    InputStream is = new FileInputStream(new File(expectedOverrideFile.getValue()));
    Map<String, Object> overrides = yaml.loadAs(is, Map.class);

    // TODO implement exposeAll false case
    assertEquals(getExpectedOverrides(true), overrides);
  }

  @Test
  public void testHelmInstallForAnnotationsRegion() throws IOException {
    Map<String, String> defaultAnnotations = new HashMap<>();
    defaultAnnotations.put(
        "OVERRIDES",
        "serviceEndpoints:\n"
            + "  - name: yb-master-service\n"
            + "    type: LoadBalancer\n"
            + "    app: yb-master\n"
            + "    annotations:\n"
            + "      annotation-1: bar\n"
            + "    ports:\n"
            + "      ui: 7000\n\n"
            + "  - name: yb-tserver-service\n"
            + "    type: LoadBalancer\n"
            + "    app: yb-tserver\n"
            + "    ports:\n"
            + "      ycql-port: 9042\n"
            + "      yedis-port: 6379");
    defaultRegion.setConfig(defaultAnnotations);
    defaultRegion.save();
    KubernetesCommandExecutor kubernetesCommandExecutor =
        createExecutor(
            KubernetesCommandExecutor.CommandType.HELM_INSTALL, /* set namespace */ true);
    kubernetesCommandExecutor.run();

    ArgumentCaptor<String> expectedYbSoftwareVersion = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<UUID> expectedProviderUUID = ArgumentCaptor.forClass(UUID.class);
    ArgumentCaptor<String> expectedNodePrefix = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<String> expectedNamespace = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<String> expectedOverrideFile = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<Map<String, String>> expectedConfig = ArgumentCaptor.forClass(Map.class);
    ArgumentCaptor<UUID> expectedUniverseUUID = ArgumentCaptor.forClass(UUID.class);
    verify(kubernetesManager, times(1))
        .helmInstall(
            expectedUniverseUUID.capture(),
            expectedYbSoftwareVersion.capture(),
            expectedConfig.capture(),
            expectedProviderUUID.capture(),
            expectedNodePrefix.capture(),
            expectedNamespace.capture(),
            expectedOverrideFile.capture(),
            isNull(),
            eq(true));
    assertEquals(ybSoftwareVersion, expectedYbSoftwareVersion.getValue());
    assertEquals(config, expectedConfig.getValue());
    assertEquals(defaultProvider.getUuid(), expectedProviderUUID.getValue());
    assertEquals(defaultUniverse.getUniverseDetails().nodePrefix, expectedNodePrefix.getValue());
    assertEquals(namespace, expectedNamespace.getValue());

    String overrideFileRegex = "(.*)" + defaultUniverse.getUniverseUUID() + "(.*).yml";
    assertThat(expectedOverrideFile.getValue(), RegexMatcher.matchesRegex(overrideFileRegex));
    Yaml yaml = new Yaml();
    InputStream is = new FileInputStream(new File(expectedOverrideFile.getValue()));
    Map<String, Object> overrides = yaml.loadAs(is, Map.class);

    // TODO implement exposeAll false case
    assertEquals(getExpectedOverrides(true), overrides);
  }

  @Test
  public void testHelmInstallForAnnotationsAZ() throws IOException {
    Map<String, String> defaultAnnotations = new HashMap<>();
    defaultAnnotations.put(
        "OVERRIDES",
        "serviceEndpoints:\n"
            + "  - name: yb-master-service\n"
            + "    type: LoadBalancer\n"
            + "    app: yb-master\n"
            + "    annotations:\n"
            + "      annotation-1: bar\n"
            + "    ports:\n"
            + "      ui: 7000\n\n"
            + "  - name: yb-tserver-service\n"
            + "    type: LoadBalancer\n"
            + "    app: yb-tserver\n"
            + "    ports:\n"
            + "      ycql-port: 9042\n"
            + "      yedis-port: 6379");
    defaultAZ.updateConfig(defaultAnnotations);
    defaultAZ.save();
    KubernetesCommandExecutor kubernetesCommandExecutor =
        createExecutor(
            KubernetesCommandExecutor.CommandType.HELM_INSTALL, /* set namespace */ true);
    kubernetesCommandExecutor.run();

    ArgumentCaptor<String> expectedYbSoftwareVersion = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<UUID> expectedProviderUUID = ArgumentCaptor.forClass(UUID.class);
    ArgumentCaptor<String> expectedNodePrefix = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<String> expectedNamespace = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<String> expectedOverrideFile = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<Map<String, String>> expectedConfig = ArgumentCaptor.forClass(Map.class);
    ArgumentCaptor<UUID> expectedUniverseUUID = ArgumentCaptor.forClass(UUID.class);
    verify(kubernetesManager, times(1))
        .helmInstall(
            expectedUniverseUUID.capture(),
            expectedYbSoftwareVersion.capture(),
            expectedConfig.capture(),
            expectedProviderUUID.capture(),
            expectedNodePrefix.capture(),
            expectedNamespace.capture(),
            expectedOverrideFile.capture(),
            isNull(),
            eq(true));
    assertEquals(ybSoftwareVersion, expectedYbSoftwareVersion.getValue());
    assertEquals(config, expectedConfig.getValue());
    assertEquals(defaultProvider.getUuid(), expectedProviderUUID.getValue());
    assertEquals(defaultUniverse.getUniverseDetails().nodePrefix, expectedNodePrefix.getValue());
    assertEquals(namespace, expectedNamespace.getValue());

    String overrideFileRegex = "(.*)" + defaultUniverse.getUniverseUUID() + "(.*).yml";
    assertThat(expectedOverrideFile.getValue(), RegexMatcher.matchesRegex(overrideFileRegex));
    Yaml yaml = new Yaml();
    InputStream is = new FileInputStream(new File(expectedOverrideFile.getValue()));
    Map<String, Object> overrides = yaml.loadAs(is, Map.class);

    // TODO implement exposeAll false case
    assertEquals(getExpectedOverrides(true), overrides);
  }

  @Test
  public void testHelmInstallForAnnotationsPrecendence() throws IOException {
    Map<String, String> defaultAnnotations = new HashMap<>();
    defaultAnnotations.put("OVERRIDES", "foo: bar");
    defaultProvider.setConfigMap(defaultAnnotations);
    defaultProvider.save();
    defaultAnnotations.put("OVERRIDES", "bar: foo");
    defaultAZ.updateConfig(defaultAnnotations);
    defaultAZ.save();

    KubernetesCommandExecutor kubernetesCommandExecutor =
        createExecutor(
            KubernetesCommandExecutor.CommandType.HELM_INSTALL, /* set namespace */ true);
    kubernetesCommandExecutor.run();

    ArgumentCaptor<String> expectedYbSoftwareVersion = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<UUID> expectedProviderUUID = ArgumentCaptor.forClass(UUID.class);
    ArgumentCaptor<String> expectedNodePrefix = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<String> expectedNamespace = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<String> expectedOverrideFile = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<Map<String, String>> expectedConfig = ArgumentCaptor.forClass(Map.class);
    ArgumentCaptor<UUID> expectedUniverseUUID = ArgumentCaptor.forClass(UUID.class);
    verify(kubernetesManager, times(1))
        .helmInstall(
            expectedUniverseUUID.capture(),
            expectedYbSoftwareVersion.capture(),
            expectedConfig.capture(),
            expectedProviderUUID.capture(),
            expectedNodePrefix.capture(),
            expectedNamespace.capture(),
            expectedOverrideFile.capture(),
            isNull(),
            eq(true));
    assertEquals(ybSoftwareVersion, expectedYbSoftwareVersion.getValue());
    assertEquals(config, expectedConfig.getValue());
    assertEquals(defaultProvider.getUuid(), expectedProviderUUID.getValue());
    assertEquals(defaultUniverse.getUniverseDetails().nodePrefix, expectedNodePrefix.getValue());
    assertEquals(namespace, expectedNamespace.getValue());

    String overrideFileRegex = "(.*)" + defaultUniverse.getUniverseUUID() + "(.*).yml";
    assertThat(expectedOverrideFile.getValue(), RegexMatcher.matchesRegex(overrideFileRegex));
    Yaml yaml = new Yaml();
    InputStream is = new FileInputStream(new File(expectedOverrideFile.getValue()));
    Map<String, Object> overrides = yaml.loadAs(is, Map.class);
    assertEquals(overrides.get("bar"), "foo");
    // TODO implement exposeAll false case
    assertEquals(getExpectedOverrides(true), overrides);
  }

  @Test
  public void testHelmInstallRejectsCertManagerKeyFipsDoesNotAllow() throws IOException {
    // Chart defaults with a cert-manager setup the other checks accept.
    when(kubernetesManager.helmShowValues(any(), any()))
        .thenReturn(
            "tls:\n  enabled: false\n  certManager:\n    enabled: false\n"
                + "    bootstrapSelfsigned: false\n    useClusterIssuer: true\n"
                + "    clusterIssuer: cluster-ca\n"
                + "    certificates:\n      algorithm: RSA\n      keySize: 2048\n");
    defaultUniverse = updateUniverseDetails("dev");
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(), u -> u.getUniverseDetails().fipsEnabled = true);
    KubernetesCommandExecutor kubernetesCommandExecutor =
        AbstractTaskBase.createTask(KubernetesCommandExecutor.class);
    KubernetesCommandExecutor.Params params = new KubernetesCommandExecutor.Params();
    params.ybSoftwareVersion = ybSoftwareVersion;
    params.providerUUID = defaultProvider.getUuid();
    params.commandType = KubernetesCommandExecutor.CommandType.HELM_INSTALL;
    params.config = config;
    params.universeName = defaultUniverse.getName();
    params.helmReleaseName = defaultUniverse.getUniverseDetails().nodePrefix;
    params.setUniverseUUID(defaultUniverse.getUniverseUUID());
    params.universeConfig = defaultUniverse.getConfig();
    params.universeDetails = defaultUniverse.getUniverseDetails();
    params.namespace = namespace;
    params.universeOverrides =
        HelmUtils.convertYamlToMap(
            "tls:\n  enabled: true\n  certManager:\n    enabled: true\n"
                + "    certificates:\n      algorithm: Ed25519\n");
    kubernetesCommandExecutor.initialize(params);
    PlatformServiceException e =
        assertThrows(PlatformServiceException.class, kubernetesCommandExecutor::run);
    assertTrue(e.getMessage(), e.getMessage().contains("algorithm Ed25519"));
    verify(kubernetesManager, never())
        .helmInstall(any(), any(), any(), any(), any(), any(), any(), isNull(), eq(true));
  }

  @Test
  public void testHelmInstallOverridesCannotDisableFipsOnFipsUniverse() throws IOException {
    // Overrides saved before the API rejected them are still in the database, so the generated
    // values must put the FIPS gflag back regardless of where the override came from.
    Map<String, String> azConfig = new HashMap<>();
    azConfig.put("OVERRIDES", "gflags:\n  master:\n    openssl_require_fips: false");
    defaultAZ.updateConfig(azConfig);
    defaultAZ.save();
    defaultUniverse = updateUniverseDetails("dev");
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> {
              UniverseDefinitionTaskParams details = u.getUniverseDetails();
              details.fipsEnabled = true;
              u.setUniverseDetails(details);
            });
    KubernetesCommandExecutor kubernetesCommandExecutor =
        AbstractTaskBase.createTask(KubernetesCommandExecutor.class);
    KubernetesCommandExecutor.Params params = new KubernetesCommandExecutor.Params();
    params.ybSoftwareVersion = ybSoftwareVersion;
    params.providerUUID = defaultProvider.getUuid();
    params.commandType = KubernetesCommandExecutor.CommandType.HELM_INSTALL;
    params.config = config;
    params.universeName = defaultUniverse.getName();
    params.helmReleaseName = defaultUniverse.getUniverseDetails().nodePrefix;
    params.setUniverseUUID(defaultUniverse.getUniverseUUID());
    params.universeConfig = defaultUniverse.getConfig();
    params.universeDetails = defaultUniverse.getUniverseDetails();
    params.namespace = namespace;
    params.universeOverrides =
        HelmUtils.convertYamlToMap("gflags:\n  tserver:\n    openssl_require_fips: \"false\"");
    kubernetesCommandExecutor.initialize(params);
    kubernetesCommandExecutor.run();

    ArgumentCaptor<String> expectedOverrideFile = ArgumentCaptor.forClass(String.class);
    verify(kubernetesManager, times(1))
        .helmInstall(
            any(),
            any(),
            any(),
            any(),
            any(),
            any(),
            expectedOverrideFile.capture(),
            isNull(),
            eq(true));
    Yaml yaml = new Yaml();
    InputStream is = new FileInputStream(new File(expectedOverrideFile.getValue()));
    Map<String, Object> overrides = yaml.loadAs(is, Map.class);
    Map<String, Object> gflags = (Map<String, Object>) overrides.get("gflags");
    assertEquals("true", ((Map<String, Object>) gflags.get("master")).get("openssl_require_fips"));
    assertEquals("true", ((Map<String, Object>) gflags.get("tserver")).get("openssl_require_fips"));
  }

  private static final String LDAP_OVERRIDES =
      "gflags:\n  tserver:\n    ycql_ldap_bind_passwd: dummy-bind-pass\n";

  private KubernetesCommandExecutor helmInstallTask(Map<String, Object> universeOverrides) {
    when(kubernetesManager.helmShowValues(any(), any())).thenReturn("tls:\n  enabled: false\n");
    defaultUniverse = updateUniverseDetails("dev");
    KubernetesCommandExecutor kubernetesCommandExecutor =
        AbstractTaskBase.createTask(KubernetesCommandExecutor.class);
    KubernetesCommandExecutor.Params params = new KubernetesCommandExecutor.Params();
    params.ybSoftwareVersion = ybSoftwareVersion;
    params.providerUUID = defaultProvider.getUuid();
    params.commandType = KubernetesCommandExecutor.CommandType.HELM_INSTALL;
    params.config = config;
    params.universeName = defaultUniverse.getName();
    params.helmReleaseName = defaultUniverse.getUniverseDetails().nodePrefix;
    params.setUniverseUUID(defaultUniverse.getUniverseUUID());
    params.universeConfig = defaultUniverse.getConfig();
    params.universeDetails = defaultUniverse.getUniverseDetails();
    params.namespace = namespace;
    params.universeOverrides = universeOverrides;
    kubernetesCommandExecutor.initialize(params);
    return kubernetesCommandExecutor;
  }

  private static List<ILoggingEvent> captureTraceLogs(Runnable runnable) {
    Logger logger = (Logger) LoggerFactory.getLogger(KubernetesCommandExecutor.class);
    Level level = logger.getLevel();
    ListAppender<ILoggingEvent> appender = new ListAppender<>();
    appender.start();
    logger.addAppender(appender);
    logger.setLevel(Level.TRACE);
    try {
      runnable.run();
    } finally {
      logger.detachAppender(appender);
      logger.setLevel(level);
    }
    return appender.list;
  }

  private static void assertNoLogMentions(List<ILoggingEvent> events, String secret) {
    for (ILoggingEvent event : events) {
      assertFalse(event.getFormattedMessage(), event.getFormattedMessage().contains(secret));
    }
  }

  @Test
  public void testHelmInstallTraceLogsNoOverrideSecrets() {
    KubernetesCommandExecutor task = helmInstallTask(HelmUtils.convertYamlToMap(LDAP_OVERRIDES));
    List<ILoggingEvent> events = captureTraceLogs(task::run);
    verify(kubernetesManager, times(1))
        .helmInstall(any(), any(), any(), any(), any(), any(), any(), isNull(), eq(true));
    assertTrue(
        events.stream()
            .anyMatch(e -> e.getFormattedMessage().startsWith("Running validations on merged")));
    assertNoLogMentions(events, "dummy-bind-pass");
  }

  @Test
  public void testUnserializableOverridesErrorLogsNoOverrideSecrets() {
    Map<String, Object> universeOverrides =
        new HashMap<>(HelmUtils.convertYamlToMap(LDAP_OVERRIDES));
    // Jackson can't serialize a plain Object, so the overrides fail to convert.
    universeOverrides.put("unserializable", new Object());
    KubernetesCommandExecutor task = helmInstallTask(universeOverrides);
    List<ILoggingEvent> events =
        captureTraceLogs(() -> assertThrows(RuntimeException.class, task::run));
    verify(kubernetesManager, never())
        .helmInstall(any(), any(), any(), any(), any(), any(), any(), isNull(), eq(true));
    assertTrue(
        events.stream()
            .anyMatch(e -> e.getFormattedMessage().startsWith("Error in writing overrides map")));
    assertNoLogMentions(events, "dummy-bind-pass");
  }

  @Test
  public void testHelmInstallOverridesCannotDisableClientCerts() throws IOException {
    // Provider overrides aren't validated, so the generated values must put the client cert
    // gflag back and drop the identity checks YBA's client cert can't pass.
    Map<String, String> azConfig = new HashMap<>();
    azConfig.put(
        "OVERRIDES",
        "gflags:\n  master:\n    node_to_node_encryption_use_client_certificates: false\n"
            + "  tserver:\n    node_to_node_encryption_required_uid: yugabyte\n"
            + "    verify_client_endpoint: true");
    defaultAZ.updateConfig(azConfig);
    defaultAZ.save();
    defaultUniverse = updateUniverseDetails("dev");
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> {
              UniverseDefinitionTaskParams details = u.getUniverseDetails();
              details.getPrimaryCluster().userIntent.useNodeToNodeClientCerts = true;
              u.setUniverseDetails(details);
            });
    KubernetesCommandExecutor kubernetesCommandExecutor =
        AbstractTaskBase.createTask(KubernetesCommandExecutor.class);
    KubernetesCommandExecutor.Params params = new KubernetesCommandExecutor.Params();
    params.ybSoftwareVersion = ybSoftwareVersion;
    params.providerUUID = defaultProvider.getUuid();
    params.commandType = KubernetesCommandExecutor.CommandType.HELM_INSTALL;
    params.config = config;
    params.universeName = defaultUniverse.getName();
    params.helmReleaseName = defaultUniverse.getUniverseDetails().nodePrefix;
    params.setUniverseUUID(defaultUniverse.getUniverseUUID());
    params.universeConfig = defaultUniverse.getConfig();
    params.universeDetails = defaultUniverse.getUniverseDetails();
    params.namespace = namespace;
    kubernetesCommandExecutor.initialize(params);
    kubernetesCommandExecutor.run();

    ArgumentCaptor<String> expectedOverrideFile = ArgumentCaptor.forClass(String.class);
    verify(kubernetesManager, times(1))
        .helmInstall(
            any(),
            any(),
            any(),
            any(),
            any(),
            any(),
            expectedOverrideFile.capture(),
            isNull(),
            eq(true));
    Yaml yaml = new Yaml();
    InputStream is = new FileInputStream(new File(expectedOverrideFile.getValue()));
    Map<String, Object> overrides = yaml.loadAs(is, Map.class);
    Map<String, Object> gflags = (Map<String, Object>) overrides.get("gflags");
    for (String server : List.of("master", "tserver")) {
      Map<String, Object> serverGFlags = (Map<String, Object>) gflags.get(server);
      assertEquals("true", serverGFlags.get(GFlagsUtil.USE_CLIENT_CERTIFICATES));
      assertFalse(serverGFlags.containsKey(GFlagsUtil.NODE_TO_NODE_REQUIRED_UID));
      assertFalse(serverGFlags.containsKey(GFlagsUtil.VERIFY_CLIENT_ENDPOINT));
    }
  }

  @Test
  public void testHelmInstallOverridesCannotRequireClientCertsWithoutSetting() throws IOException {
    // YBA presents no client cert without the setting, so an override can't make servers require
    // one; without such an override the gflag isn't added, so the gflags checksum is unchanged.
    Map<String, String> azConfig = new HashMap<>();
    azConfig.put(
        "OVERRIDES",
        "gflags:\n  master:\n    node_to_node_encryption_use_client_certificates: true");
    defaultAZ.updateConfig(azConfig);
    defaultAZ.save();
    defaultUniverse = updateUniverseDetails("dev");
    KubernetesCommandExecutor kubernetesCommandExecutor =
        AbstractTaskBase.createTask(KubernetesCommandExecutor.class);
    KubernetesCommandExecutor.Params params = new KubernetesCommandExecutor.Params();
    params.ybSoftwareVersion = ybSoftwareVersion;
    params.providerUUID = defaultProvider.getUuid();
    params.commandType = KubernetesCommandExecutor.CommandType.HELM_INSTALL;
    params.config = config;
    params.universeName = defaultUniverse.getName();
    params.helmReleaseName = defaultUniverse.getUniverseDetails().nodePrefix;
    params.setUniverseUUID(defaultUniverse.getUniverseUUID());
    params.universeConfig = defaultUniverse.getConfig();
    params.universeDetails = defaultUniverse.getUniverseDetails();
    params.namespace = namespace;
    kubernetesCommandExecutor.initialize(params);
    kubernetesCommandExecutor.run();

    ArgumentCaptor<String> expectedOverrideFile = ArgumentCaptor.forClass(String.class);
    verify(kubernetesManager, times(1))
        .helmInstall(
            any(),
            any(),
            any(),
            any(),
            any(),
            any(),
            expectedOverrideFile.capture(),
            isNull(),
            eq(true));
    Yaml yaml = new Yaml();
    InputStream is = new FileInputStream(new File(expectedOverrideFile.getValue()));
    Map<String, Object> overrides = yaml.loadAs(is, Map.class);
    Map<String, Object> gflags = (Map<String, Object>) overrides.get("gflags");
    assertEquals(
        "false",
        ((Map<String, Object>) gflags.get("master")).get(GFlagsUtil.USE_CLIENT_CERTIFICATES));
    assertFalse(
        ((Map<String, Object>) gflags.getOrDefault("tserver", Map.of()))
            .containsKey(GFlagsUtil.USE_CLIENT_CERTIFICATES));
  }

  private Map<String, Object> getInbuiltYbcGFlags(boolean clientCerts) throws IOException {
    defaultUniverse = updateUniverseDetails("dev");
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> {
              UniverseDefinitionTaskParams details = u.getUniverseDetails();
              details.getPrimaryCluster().userIntent.setUseYbdbInbuiltYbc(true);
              details.getPrimaryCluster().userIntent.useNodeToNodeClientCerts = clientCerts;
              u.setUniverseDetails(details);
            });
    KubernetesCommandExecutor kubernetesCommandExecutor =
        createExecutor(
            KubernetesCommandExecutor.CommandType.HELM_UPGRADE,
            defaultUniverse.getUniverseDetails().getPrimaryCluster().placementInfo);
    kubernetesCommandExecutor.taskParams().namespace = namespace;
    kubernetesCommandExecutor.run();

    ArgumentCaptor<String> overrideFile = ArgumentCaptor.forClass(String.class);
    verify(kubernetesManager, times(1))
        .helmUpgrade(any(), any(), any(), any(), any(), overrideFile.capture(), isNull(), eq(true));
    Map<String, Object> overrides;
    try (InputStream is = new FileInputStream(overrideFile.getValue())) {
      overrides = new Yaml().loadAs(is, Map.class);
    }
    return (Map<String, Object>) ((Map<String, Object>) overrides.get("gflags")).get("ybc");
  }

  @Test
  public void testInbuiltYbcRequiresClientCerts() throws IOException {
    assertEquals("true", getInbuiltYbcGFlags(true).get(GFlagsUtil.YBC_REQUIRE_CLIENT_CERTIFICATES));
  }

  @Test
  public void testInbuiltYbcNoRequireClientCertsWithoutSetting() throws IOException {
    assertFalse(getInbuiltYbcGFlags(false).containsKey(GFlagsUtil.YBC_REQUIRE_CLIENT_CERTIFICATES));
  }

  @Test
  public void testHelmInstallRejectsInjectedGFlags() throws IOException {
    // Overrides saved before the API rejected them are still in the database.
    defaultUniverse = updateUniverseDetails("dev");
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(), u -> u.getUniverseDetails().fipsEnabled = true);
    for (String universeOverrides :
        List.of(
            "gflags:\n  tserver:\n    tmp_dir: \"/tmp\\n--openssl_require_fips=false\"",
            "gflags:\n  tserver:\n    tryfromenv: openssl_require_fips\n",
            "tserver:\n  extraEnv:\n  - name: FLAGS_openssl_require_fips\n    value: \"false\"")) {
      KubernetesCommandExecutor kubernetesCommandExecutor =
          AbstractTaskBase.createTask(KubernetesCommandExecutor.class);
      KubernetesCommandExecutor.Params params = new KubernetesCommandExecutor.Params();
      params.ybSoftwareVersion = ybSoftwareVersion;
      params.providerUUID = defaultProvider.getUuid();
      params.commandType = KubernetesCommandExecutor.CommandType.HELM_INSTALL;
      params.config = config;
      params.universeName = defaultUniverse.getName();
      params.helmReleaseName = defaultUniverse.getUniverseDetails().nodePrefix;
      params.setUniverseUUID(defaultUniverse.getUniverseUUID());
      params.universeConfig = defaultUniverse.getConfig();
      params.universeDetails = defaultUniverse.getUniverseDetails();
      params.namespace = namespace;
      params.universeOverrides = HelmUtils.convertYamlToMap(universeOverrides);
      kubernetesCommandExecutor.initialize(params);
      assertThrows(PlatformServiceException.class, kubernetesCommandExecutor::run);
    }
    verify(kubernetesManager, never())
        .helmInstall(any(), any(), any(), any(), any(), any(), any(), isNull(), eq(true));
  }

  @Test
  public void testHelmInstallResourceOverrideMerge() throws IOException {
    Map<String, String> defaultAnnotations = new HashMap<>();
    defaultAnnotations.put("OVERRIDES", "resource:\n  master:\n    limits:\n      cpu: 650m");
    defaultAZ.updateConfig(defaultAnnotations);
    defaultAZ.save();
    defaultUniverse = updateUniverseDetails("dev");
    KubernetesCommandExecutor kubernetesCommandExecutor =
        createExecutor(
            KubernetesCommandExecutor.CommandType.HELM_INSTALL, /* set namespace */ true);
    kubernetesCommandExecutor.run();

    ArgumentCaptor<String> expectedYbSoftwareVersion = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<UUID> expectedProviderUUID = ArgumentCaptor.forClass(UUID.class);
    ArgumentCaptor<String> expectedNodePrefix = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<String> expectedNamespace = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<String> expectedOverrideFile = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<Map<String, String>> expectedConfig = ArgumentCaptor.forClass(Map.class);
    ArgumentCaptor<UUID> expectedUniverseUUID = ArgumentCaptor.forClass(UUID.class);
    verify(kubernetesManager, times(1))
        .helmInstall(
            expectedUniverseUUID.capture(),
            expectedYbSoftwareVersion.capture(),
            expectedConfig.capture(),
            expectedProviderUUID.capture(),
            expectedNodePrefix.capture(),
            expectedNamespace.capture(),
            expectedOverrideFile.capture(),
            isNull(),
            eq(true));
    assertEquals(ybSoftwareVersion, expectedYbSoftwareVersion.getValue());
    assertEquals(config, expectedConfig.getValue());
    assertEquals(defaultProvider.getUuid(), expectedProviderUUID.getValue());
    assertEquals(defaultUniverse.getUniverseDetails().nodePrefix, expectedNodePrefix.getValue());
    assertEquals(namespace, expectedNamespace.getValue());

    String overrideFileRegex = "(.*)" + defaultUniverse.getUniverseUUID() + "(.*).yml";
    assertThat(expectedOverrideFile.getValue(), RegexMatcher.matchesRegex(overrideFileRegex));
    Yaml yaml = new Yaml();
    InputStream is = new FileInputStream(new File(expectedOverrideFile.getValue()));
    Map<String, Object> overrides = yaml.loadAs(is, Map.class);

    Map<String, Object> expectedOverrides = getExpectedOverrides(true);
    Map<String, Object> resourceOverrides = new HashMap<>();
    Map<String, Object> tserverResource = new HashMap<>();
    Map<String, Object> tserverLimit = new HashMap<>();
    Map<String, Object> masterResource = new HashMap<>();
    Map<String, Object> masterLimit = new HashMap<>();
    double burstVal = 1.2;

    if (!runtimeConfGetter.getGlobalConf(GlobalConfKeys.usek8sCustomResources)) {
      tserverResource.put("cpu", instanceType.getNumCores());
      tserverResource.put("memory", String.format("%.2fGi", instanceType.getMemSizeGB()));
      tserverLimit.put("cpu", instanceType.getNumCores() * burstVal);
      tserverLimit.put("memory", String.format("%.2fGi", instanceType.getMemSizeGB()));

      masterResource.put("cpu", 0.5);
      masterResource.put("memory", "0.5Gi");
      masterLimit.put("cpu", "650m");
      masterLimit.put("memory", "0.5Gi");
    } else {
      // Get Defaults form k8sResourceSpec
      K8SNodeResourceSpec k8sResourceSpec = new K8SNodeResourceSpec();
      masterResource.put("memory", String.format("%.2f%s", k8sResourceSpec.memoryGib, "Gi"));
      masterResource.put("cpu", String.format("%.2f", k8sResourceSpec.cpuCoreCount));
      tserverResource.put("memory", String.format("%.2f%s", k8sResourceSpec.memoryGib, "Gi"));
      tserverResource.put("cpu", String.format("%.2f", k8sResourceSpec.cpuCoreCount));
      masterLimit.put("memory", String.format("%.2f%s", k8sResourceSpec.memoryGib, "Gi"));
      // Verify that master limit for CPU is what we set above in overrides
      masterLimit.put("cpu", "650m");
      tserverLimit.put("memory", String.format("%.2f%s", k8sResourceSpec.memoryGib, "Gi"));
      tserverLimit.put("cpu", String.format("%.2f", k8sResourceSpec.cpuCoreCount));
    }
    resourceOverrides.put(
        "master", ImmutableMap.of("requests", masterResource, "limits", masterLimit));
    resourceOverrides.put(
        "tserver",
        ImmutableMap.of(
            "requests", tserverResource,
            "limits", tserverLimit));

    expectedOverrides.put("resource", resourceOverrides);

    // TODO implement exposeAll false case
    assertEquals(expectedOverrides, overrides);
  }

  @Test
  public void testHelmInstallWithStorageClass() throws IOException {
    DeviceInfo deviceInfo = new DeviceInfo();
    deviceInfo.storageClass = "foo";
    TestUtils.existingProviderInitializer(defaultUserIntent).setDeviceInfo(deviceInfo);
    Universe u =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            ApiUtils.mockUniverseUpdater(defaultUserIntent, "host", true));
    KubernetesCommandExecutor kubernetesCommandExecutor =
        createExecutor(
            KubernetesCommandExecutor.CommandType.HELM_INSTALL, /* set namespace */ true);
    kubernetesCommandExecutor.run();

    ArgumentCaptor<String> expectedYbSoftwareVersion = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<UUID> expectedProviderUUID = ArgumentCaptor.forClass(UUID.class);
    ArgumentCaptor<String> expectedNodePrefix = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<String> expectedNamespace = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<String> expectedOverrideFile = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<Map<String, String>> expectedConfig = ArgumentCaptor.forClass(Map.class);
    ArgumentCaptor<UUID> expectedUniverseUUID = ArgumentCaptor.forClass(UUID.class);
    verify(kubernetesManager, times(1))
        .helmInstall(
            expectedUniverseUUID.capture(),
            expectedYbSoftwareVersion.capture(),
            expectedConfig.capture(),
            expectedProviderUUID.capture(),
            expectedNodePrefix.capture(),
            expectedNamespace.capture(),
            expectedOverrideFile.capture(),
            isNull(),
            eq(true));
    assertEquals(ybSoftwareVersion, expectedYbSoftwareVersion.getValue());
    assertEquals(defaultProvider.getUuid(), expectedProviderUUID.getValue());
    assertEquals(config, expectedConfig.getValue());
    assertEquals(defaultUniverse.getUniverseDetails().nodePrefix, expectedNodePrefix.getValue());
    assertEquals(namespace, expectedNamespace.getValue());

    String overrideFileRegex = "(.*)" + defaultUniverse.getUniverseUUID() + "(.*).yml";
    assertThat(expectedOverrideFile.getValue(), RegexMatcher.matchesRegex(overrideFileRegex));
    Yaml yaml = new Yaml();
    InputStream is = new FileInputStream(new File(expectedOverrideFile.getValue()));
    Map<String, Object> overrides = yaml.loadAs(is, Map.class);

    // TODO implement exposeAll false case
    assertEquals(getExpectedOverrides(true), overrides);
  }

  @Test
  public void testHelmInstallNewNaming() throws IOException {
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            ApiUtils.mockUniverseUpdaterWithHelmNamingStyle(true));

    KubernetesCommandExecutor kubernetesCommandExecutor =
        createExecutor(
            KubernetesCommandExecutor.CommandType.HELM_INSTALL, /* set namespace */ true);
    kubernetesCommandExecutor.run();

    ArgumentCaptor<String> expectedYbSoftwareVersion = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<UUID> expectedProviderUUID = ArgumentCaptor.forClass(UUID.class);
    ArgumentCaptor<String> expectedNodePrefix = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<String> expectedNamespace = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<String> expectedOverrideFile = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<Map<String, String>> expectedConfig = ArgumentCaptor.forClass(Map.class);
    ArgumentCaptor<UUID> expectedUniverseUUID = ArgumentCaptor.forClass(UUID.class);
    verify(kubernetesManager, times(1))
        .helmInstall(
            expectedUniverseUUID.capture(),
            expectedYbSoftwareVersion.capture(),
            expectedConfig.capture(),
            expectedProviderUUID.capture(),
            expectedNodePrefix.capture(),
            expectedNamespace.capture(),
            expectedOverrideFile.capture(),
            isNull(),
            eq(true));
    assertEquals(ybSoftwareVersion, expectedYbSoftwareVersion.getValue());
    assertEquals(config, expectedConfig.getValue());
    assertEquals(defaultProvider.getUuid(), expectedProviderUUID.getValue());
    assertEquals(defaultUniverse.getUniverseDetails().nodePrefix, expectedNodePrefix.getValue());
    assertEquals(namespace, expectedNamespace.getValue());

    String overrideFileRegex = "(.*)" + defaultUniverse.getUniverseUUID() + "(.*).yml";
    assertThat(expectedOverrideFile.getValue(), RegexMatcher.matchesRegex(overrideFileRegex));
    Yaml yaml = new Yaml();
    InputStream is = new FileInputStream(new File(expectedOverrideFile.getValue()));
    Map<String, Object> overrides = yaml.loadAs(is, Map.class);

    assertEquals(getExpectedOverrides(true), overrides);
  }

  @Test
  public void testHelmInstallResourceLabels() throws IOException {
    defaultUniverse.updateConfig(ImmutableMap.of(Universe.LABEL_K8S_RESOURCES, "true"));
    KubernetesCommandExecutor kubernetesCommandExecutor =
        createExecutor(
            KubernetesCommandExecutor.CommandType.HELM_INSTALL, /* set namespace */ true);
    kubernetesCommandExecutor.run();

    ArgumentCaptor<String> expectedYbSoftwareVersion = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<UUID> expectedProviderUUID = ArgumentCaptor.forClass(UUID.class);
    ArgumentCaptor<String> expectedNodePrefix = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<String> expectedNamespace = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<String> expectedOverrideFile = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<Map<String, String>> expectedConfig = ArgumentCaptor.forClass(Map.class);
    ArgumentCaptor<UUID> expectedUniverseUUID = ArgumentCaptor.forClass(UUID.class);
    verify(kubernetesManager, times(1))
        .helmInstall(
            expectedUniverseUUID.capture(),
            expectedYbSoftwareVersion.capture(),
            expectedConfig.capture(),
            expectedProviderUUID.capture(),
            expectedNodePrefix.capture(),
            expectedNamespace.capture(),
            expectedOverrideFile.capture(),
            isNull(),
            eq(true));
    assertEquals(ybSoftwareVersion, expectedYbSoftwareVersion.getValue());
    assertEquals(config, expectedConfig.getValue());
    assertEquals(defaultProvider.getUuid(), expectedProviderUUID.getValue());
    assertEquals(defaultUniverse.getUniverseDetails().nodePrefix, expectedNodePrefix.getValue());
    assertEquals(namespace, expectedNamespace.getValue());
    String overrideFileRegex = "(.*)" + defaultUniverse.getUniverseUUID() + "(.*).yml";
    assertThat(expectedOverrideFile.getValue(), RegexMatcher.matchesRegex(overrideFileRegex));
    Yaml yaml = new Yaml();
    InputStream is = new FileInputStream(new File(expectedOverrideFile.getValue()));
    Map<String, Object> overrides = yaml.loadAs(is, Map.class);

    // TODO implement exposeAll false case
    assertEquals(getExpectedOverrides(true), overrides);
  }

  @Test
  public void testHelmInstallNewlyAddedAZUsesNewDeviceInfo() throws IOException {
    // Saved universe is single AZ (defaultAZ in defaultRegion). Add a new
    // region/AZ to the provider that simulates the multi-AZ migration target.
    AvailabilityZone newAZ =
        AvailabilityZone.createOrThrow(defaultRegion, "az-2", "PlacementAZ 2", "subnet-2");
    Map<String, String> newAzConfig = new HashMap<>();
    newAzConfig.put("KUBECONFIG", "test");
    newAZ.updateConfig(newAzConfig);
    newAZ.save();

    // Build the new (task) UniverseDetails that contains:
    //  - a new userIntent with per-AZ deviceInfo overrides for the newly added AZ
    //  - a placementInfo containing both AZs
    UniverseDefinitionTaskParams taskUniverseDetails =
        Json.fromJson(
            Json.toJson(defaultUniverse.getUniverseDetails()), UniverseDefinitionTaskParams.class);
    UniverseDefinitionTaskParams.UserIntent newUserIntent =
        taskUniverseDetails.getPrimaryCluster().userIntent;
    newUserIntent.regionList = ImmutableList.of(defaultRegion.getUuid());

    DeviceInfo newAzTserverDeviceInfo = new DeviceInfo();
    newAzTserverDeviceInfo.numVolumes = 3;
    newAzTserverDeviceInfo.volumeSize = 200;
    newAzTserverDeviceInfo.storageClass = "new-tserver-sc";

    DeviceInfo newAzMasterDeviceInfo = new DeviceInfo();
    newAzMasterDeviceInfo.numVolumes = 2;
    newAzMasterDeviceInfo.volumeSize = 150;
    newAzMasterDeviceInfo.storageClass = "new-master-sc";

    newUserIntent.updateUserIntentOverrides(
        uIO ->
            uIO.updateAZOverride(
                newAZ.getUuid(),
                azO -> {
                  azO.updatePerProcess(
                      ServerType.TSERVER, perProc -> perProc.setDeviceInfo(newAzTserverDeviceInfo));
                  azO.updatePerProcess(
                      ServerType.MASTER, perProc -> perProc.setDeviceInfo(newAzMasterDeviceInfo));
                }));

    PlacementInfo newPi = new PlacementInfo();
    PlacementInfoUtil.addPlacementZone(defaultAZ.getUuid(), newPi);
    PlacementInfoUtil.addPlacementZone(newAZ.getUuid(), newPi);
    taskUniverseDetails.getPrimaryCluster().placementInfo = newPi;

    // Initialize the executor targeted at the newly added AZ.
    KubernetesCommandExecutor kubernetesCommandExecutor =
        AbstractTaskBase.createTask(KubernetesCommandExecutor.class);
    KubernetesCommandExecutor.Params params = new KubernetesCommandExecutor.Params();
    params.ybSoftwareVersion = ybSoftwareVersion;
    params.providerUUID = defaultProvider.getUuid();
    params.commandType = KubernetesCommandExecutor.CommandType.HELM_INSTALL;
    params.config = config;
    params.universeName = defaultUniverse.getName();
    params.helmReleaseName = defaultUniverse.getUniverseDetails().nodePrefix + "-az-2";
    params.setUniverseUUID(defaultUniverse.getUniverseUUID());
    params.universeConfig = defaultUniverse.getConfig();
    params.universeDetails = taskUniverseDetails;
    params.placementInfo = newPi;
    params.azCode = newAZ.getCode();
    params.namespace = "demo-ns-az-2";
    // Non-empty masterAddresses signals an AZ-scoped (multi-AZ) deployment.
    params.masterAddresses = "fake-master:7100";
    kubernetesCommandExecutor.initialize(params);
    kubernetesCommandExecutor.run();

    ArgumentCaptor<String> expectedOverrideFile = ArgumentCaptor.forClass(String.class);
    verify(kubernetesManager, times(1))
        .helmInstall(
            any(UUID.class),
            any(String.class),
            any(Map.class),
            any(UUID.class),
            any(String.class),
            any(String.class),
            expectedOverrideFile.capture(),
            isNull(),
            eq(true));

    Yaml yaml = new Yaml();
    InputStream is = new FileInputStream(new File(expectedOverrideFile.getValue()));
    Map<String, Object> overrides = yaml.loadAs(is, Map.class);

    // The storage block must reflect the new userIntent overrides for the
    // newly added AZ, NOT the saved userIntent's defaults.
    Map<String, Object> storage = (Map<String, Object>) overrides.get("storage");
    assertNotNull(storage);
    Map<String, Object> tserverDiskSpecs = (Map<String, Object>) storage.get("tserver");
    Map<String, Object> masterDiskSpecs = (Map<String, Object>) storage.get("master");

    assertEquals(newAzTserverDeviceInfo.numVolumes, tserverDiskSpecs.get("count"));
    assertEquals(
        String.format("%dGi", newAzTserverDeviceInfo.volumeSize), tserverDiskSpecs.get("size"));
    assertEquals(newAzTserverDeviceInfo.storageClass, tserverDiskSpecs.get("storageClass"));

    assertEquals(newAzMasterDeviceInfo.numVolumes, masterDiskSpecs.get("count"));
    assertEquals(
        String.format("%dGi", newAzMasterDeviceInfo.volumeSize), masterDiskSpecs.get("size"));
    assertEquals(newAzMasterDeviceInfo.storageClass, masterDiskSpecs.get("storageClass"));
  }

  @Test
  public void testHelmDelete() {
    KubernetesCommandExecutor kubernetesCommandExecutor =
        createExecutor(KubernetesCommandExecutor.CommandType.HELM_DELETE, /* set namespace */ true);
    kubernetesCommandExecutor.run();
    verify(kubernetesManager, times(1))
        .helmDelete(config, defaultUniverse.getUniverseDetails().nodePrefix, namespace);
  }

  @Test
  public void testVolumeDelete() {
    KubernetesCommandExecutor kubernetesCommandExecutor =
        createExecutor(
            KubernetesCommandExecutor.CommandType.VOLUME_DELETE, /* set namespace */ true);
    kubernetesCommandExecutor.run();
    verify(kubernetesManager, times(1))
        .deleteStorage(
            defaultUniverse.getUniverseUUID(),
            config,
            ImmutableSet.of(defaultUniverse.getUniverseDetails().nodePrefix),
            namespace);
  }

  @Test
  public void testVolumeDeleteForReleaseNames() {
    KubernetesCommandExecutor kubernetesCommandExecutor =
        createExecutor(
            KubernetesCommandExecutor.CommandType.VOLUME_DELETE, /* set namespace */ true);
    kubernetesCommandExecutor.taskParams().helmReleaseNames = ImmutableSet.of("rel-a", "rel-b");
    kubernetesCommandExecutor.run();
    verify(kubernetesManager, times(1))
        .deleteStorage(
            defaultUniverse.getUniverseUUID(),
            config,
            ImmutableSet.of("rel-a", "rel-b"),
            namespace);
  }

  @Test
  public void testVolumeDeleteErrorFailsTheStep() {
    doThrow(new RuntimeException("Unable to delete PVCs"))
        .when(kubernetesManager)
        .deleteStorage(any(), any(), any(), any());
    KubernetesCommandExecutor kubernetesCommandExecutor =
        createExecutor(
            KubernetesCommandExecutor.CommandType.VOLUME_DELETE, /* set namespace */ true);
    assertThrows(RuntimeException.class, kubernetesCommandExecutor::run);
  }

  @Test
  public void testVolumeDeleteErrorIgnoredOnForceDelete() {
    doThrow(new RuntimeException("Unable to delete PVCs"))
        .when(kubernetesManager)
        .deleteStorage(any(), any(), any(), any());
    KubernetesCommandExecutor kubernetesCommandExecutor =
        createExecutor(
            KubernetesCommandExecutor.CommandType.VOLUME_DELETE, /* set namespace */ true);
    kubernetesCommandExecutor.taskParams().isForceDelete = true;
    kubernetesCommandExecutor.run();
    verify(kubernetesManager, times(1)).deleteStorage(any(), any(), any(), any());
  }

  @Test
  public void testNamespaceDelete() {
    KubernetesCommandExecutor kubernetesCommandExecutor =
        createExecutor(
            KubernetesCommandExecutor.CommandType.NAMESPACE_DELETE, /* set namespace */ true);
    kubernetesCommandExecutor.run();
    verify(kubernetesManager, times(1)).deleteNamespace(config, namespace);
  }

  @Test
  public void testPodInfo() {
    testPodInfoBase(false, false);
  }

  @Test
  public void testPodInfoWithNamespace() {
    testPodInfoBase(true, false);
  }

  @Test
  public void testPodInfoWithNewNaming() {
    testPodInfoBase(false, true);
  }

  private void testPodInfoBase(boolean setNamespace, boolean newNamingStyle) {
    String nodePrefix = defaultUniverse.getUniverseDetails().nodePrefix;
    String namespace = nodePrefix;
    Map<String, String> azConfig = new HashMap();
    azConfig.putAll(config);

    if (setNamespace) {
      namespace = "test-ns";
      azConfig.put("KUBECONFIG", "test-kc");
      azConfig.put("KUBENAMESPACE", namespace);
    }
    defaultAZ.updateConfig(azConfig);
    defaultAZ.save();

    String helmNameSuffix = "";
    if (newNamingStyle) {
      helmNameSuffix = nodePrefix + "-yugabyte-";
    }

    String podsString =
        "{\"items\": [{\"status\": {\"startTime\": \"1234\", \"phase\": \"Running\","
            + " \"podIP\": \"123.456.78.90\"}, \"spec\": {\"hostname\": \"%1$syb-master-0\"},"
            + " \"metadata\": {\"namespace\": \"%2$s\"}},"
            + "{\"status\": {\"startTime\": \"1234\", \"phase\": \"Running\", "
            + "\"podIP\": \"123.456.78.91\"}, \"spec\": {\"hostname\": \"%1$syb-tserver-0\"},"
            + " \"metadata\": {\"namespace\": \"%2$s\"}},"
            + "{\"status\": {\"startTime\": \"1234\", \"phase\": \"Running\", "
            + "\"podIP\": \"123.456.78.92\"}, \"spec\": {\"hostname\": \"%1$syb-master-1\"},"
            + " \"metadata\": {\"namespace\": \"%2$s\"}},"
            + "{\"status\": {\"startTime\": \"1234\", \"phase\": \"Running\","
            + " \"podIP\": \"123.456.78.93\"}, \"spec\": {\"hostname\": \"%1$syb-tserver-1\"},"
            + " \"metadata\": {\"namespace\": \"%2$s\"}},"
            + "{\"status\": {\"startTime\": \"1234\", \"phase\": \"Running\", "
            + "\"podIP\": \"123.456.78.94\"}, \"spec\": {\"hostname\": \"%1$syb-master-2\"},"
            + " \"metadata\": {\"namespace\": \"%2$s\"}},"
            + "{\"status\": {\"startTime\": \"1234\", \"phase\": \"Running\", "
            + "\"podIP\": \"123.456.78.95\"}, \"spec\": {\"hostname\": \"%1$syb-tserver-2\"},"
            + " \"metadata\": {\"namespace\": \"%2$s\"}}]}";
    List<Pod> podList =
        TestUtils.deserialize(String.format(podsString, helmNameSuffix, namespace), PodList.class)
            .getItems();
    when(kubernetesManager.getPodInfos(any(), any(), any())).thenReturn(podList);
    KubernetesCommandExecutor kubernetesCommandExecutor =
        createExecutor(
            KubernetesCommandExecutor.CommandType.POD_INFO,
            defaultUniverse.getUniverseDetails().getPrimaryCluster().placementInfo);
    assertEquals(6, defaultUniverse.getNodes().size());
    kubernetesCommandExecutor.run();
    verify(kubernetesManager, times(1)).getPodInfos(azConfig, nodePrefix, namespace);
    defaultUniverse = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    ImmutableList<String> nodeNames =
        ImmutableList.of(
            "yb-master-0",
            "yb-master-1",
            "yb-master-2",
            "yb-tserver-0",
            "yb-tserver-1",
            "yb-tserver-2");
    for (String nodeName : nodeNames) {
      NodeDetails node = defaultUniverse.getNode(nodeName);
      assertNotNull(node);
      String podName = helmNameSuffix + nodeName;
      String serviceName = podName.contains("master") ? "yb-masters" : "yb-tservers";
      assertTrue(podName.contains("master") ? node.isMaster : node.isTserver);
      assertEquals(
          node.cloudInfo.private_ip,
          String.format(
              "%s.%s%s.%s.%s",
              podName, helmNameSuffix, serviceName, namespace, "svc.cluster.local"));
      // Every K8s NodeDetails must carry a stable nodeUuid derived from
      // (universeUuid, nodeName) so subtasks captured by UUID can resolve them
      // even after a later processNodeInfo re-run that might change nodeName
      // (see KubernetesCommandExecutor.resolveTargetNode).
      assertEquals(
          Util.generateNodeUUID(defaultUniverse.getUniverseUUID(), nodeName), node.nodeUuid);
    }
  }

  // While a naming-style migration runs, POD_INFO lists the old-style and the new-style release of
  // each AZ, so no node of either release is dropped from the universe.
  @Test
  public void testPodInfoBothNamingStyles() {
    assertFalse(defaultUniverse.getUniverseDetails().useNewHelmNamingStyle);
    String nodePrefix = defaultUniverse.getUniverseDetails().nodePrefix;
    String namespace = "test-ns";
    Map<String, String> azConfig = new HashMap<>(config);
    azConfig.put("KUBECONFIG", "test-kc");
    azConfig.put("KUBENAMESPACE", namespace);
    defaultAZ.updateConfig(azConfig);
    defaultAZ.save();
    String newRelease =
        KubernetesUtil.getHelmReleaseName(
            false, nodePrefix, defaultUniverse.getName(), defaultAZ.getCode(), false, true);
    String newFullName = KubernetesUtil.getHelmFullName(newRelease) + "-";
    String podJson =
        "{\"items\": [{\"status\": {\"startTime\": \"1234\", \"phase\": \"Running\"},"
            + " \"spec\": {\"hostname\": \"%syb-tserver-%s0\"},"
            + " \"metadata\": {\"namespace\": \"test-ns\"}}]}";
    when(kubernetesManager.getPodInfos(any(), eq(nodePrefix), eq(namespace)))
        .thenReturn(
            TestUtils.deserialize(String.format(podJson, "", ""), PodList.class).getItems());
    when(kubernetesManager.getPodInfos(any(), eq(newRelease), eq(namespace)))
        .thenReturn(
            TestUtils.deserialize(String.format(podJson, newFullName, "1-"), PodList.class)
                .getItems());

    KubernetesCommandExecutor executor =
        createExecutor(
            KubernetesCommandExecutor.CommandType.POD_INFO,
            defaultUniverse.getUniverseDetails().getPrimaryCluster().placementInfo);
    executor.taskParams().podInfoBothNamingStyles = true;
    executor.run();

    defaultUniverse = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    assertEquals(2, defaultUniverse.getNodes().size());
    assertEquals(
        "yb-tserver-0.yb-tservers.test-ns.svc.cluster.local",
        defaultUniverse.getNode("yb-tserver-0").cloudInfo.private_ip);
    assertEquals(
        String.format("%1$syb-tserver-1-0.%1$syb-tservers.test-ns.svc.cluster.local", newFullName),
        defaultUniverse.getNode("yb-tserver-1-0").cloudInfo.private_ip);
  }

  @Test
  public void testPodInfoPreservesNodeUuidAcrossReruns() {
    // Simulate the sequence that used to strand K8s subtasks after a rename:
    // 1) Initial POD_INFO establishes NodeDetails with fresh, deterministic UUIDs.
    // 2) A subsequent POD_INFO re-run (e.g. after an isMultiAZ(provider) flip
    //    would have rebuilt the node set) must preserve the same nodeUuid so
    //    subtasks captured by UUID (KubernetesCommandExecutor.Params.nodeUuid)
    //    still resolve. Preservation is keyed on cloudInfo.kubernetesPodName,
    //    which processNodeInfo writes from the immutable pod hostname.
    String nodePrefix = defaultUniverse.getUniverseDetails().nodePrefix;
    String namespace = nodePrefix;
    defaultAZ.updateConfig(config);
    defaultAZ.save();

    String podsString =
        "{\"items\": [{\"status\": {\"startTime\": \"1234\", \"phase\": \"Running\","
            + " \"podIP\": \"123.456.78.90\"}, \"spec\": {\"hostname\": \"yb-master-0\"},"
            + " \"metadata\": {\"namespace\": \"%1$s\"}},"
            + "{\"status\": {\"startTime\": \"1234\", \"phase\": \"Running\", "
            + "\"podIP\": \"123.456.78.91\"}, \"spec\": {\"hostname\": \"yb-tserver-0\"},"
            + " \"metadata\": {\"namespace\": \"%1$s\"}}]}";
    List<Pod> podList =
        TestUtils.deserialize(String.format(podsString, namespace), PodList.class).getItems();
    when(kubernetesManager.getPodInfos(any(), any(), any())).thenReturn(podList);

    KubernetesCommandExecutor firstRun =
        createExecutor(
            KubernetesCommandExecutor.CommandType.POD_INFO,
            defaultUniverse.getUniverseDetails().getPrimaryCluster().placementInfo);
    firstRun.run();
    defaultUniverse = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    NodeDetails afterFirst = defaultUniverse.getNode("yb-tserver-0");
    assertNotNull(afterFirst);
    UUID initialUuid = afterFirst.nodeUuid;
    assertNotNull(initialUuid);
    // First run derives the UUID from (universeUuid, nodeName).
    assertEquals(
        Util.generateNodeUUID(defaultUniverse.getUniverseUUID(), "yb-tserver-0"), initialUuid);
    assertEquals("yb-tserver-0", afterFirst.cloudInfo.kubernetesPodName);

    // Second POD_INFO must reuse the previously-assigned nodeUuid for the pod
    // with the same hostname (kubernetesPodName), even if some other code path
    // would try to regenerate it - protecting subtasks that captured the UUID.
    KubernetesCommandExecutor secondRun =
        createExecutor(
            KubernetesCommandExecutor.CommandType.POD_INFO,
            defaultUniverse.getUniverseDetails().getPrimaryCluster().placementInfo);
    secondRun.run();
    defaultUniverse = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    NodeDetails afterSecond = defaultUniverse.getNode("yb-tserver-0");
    assertNotNull(afterSecond);
    assertEquals(initialUuid, afterSecond.nodeUuid);
  }

  @Test
  public void testPodInfoMultiAZ() {
    testPodInfoMultiAZBase(false);
  }

  @Test
  public void testPodInfoMultiAZWithNamespace() {
    testPodInfoMultiAZBase(true);
  }

  private void testPodInfoMultiAZBase(boolean setNamespace) {
    Optional<Region> optional =
        defaultProvider.getAllRegions().stream()
            .filter(r -> r.getCode().equals("region-1"))
            .findFirst();
    Region r1 =
        optional.isPresent()
            ? optional.get()
            : Region.create(defaultProvider, "region-1", "region-1", "yb-image-1");
    Region r2 = Region.create(defaultProvider, "region-2", "region-2", "yb-image-1");
    AvailabilityZone az1 = AvailabilityZone.createOrThrow(r1, "az-" + 1, "az-" + 1, "subnet-" + 1);
    AvailabilityZone az2 = AvailabilityZone.createOrThrow(r1, "az-" + 2, "az-" + 2, "subnet-" + 2);
    AvailabilityZone az3 = AvailabilityZone.createOrThrow(r2, "az-" + 3, "az-" + 3, "subnet-" + 3);
    PlacementInfo pi = new PlacementInfo();
    PlacementInfoUtil.addPlacementZone(az1.getUuid(), pi);
    PlacementInfoUtil.addPlacementZone(az2.getUuid(), pi);
    PlacementInfoUtil.addPlacementZone(az3.getUuid(), pi);

    String nodePrefix1 =
        String.format("%s-%s", defaultUniverse.getUniverseDetails().nodePrefix, "az-1");
    String nodePrefix2 =
        String.format("%s-%s", defaultUniverse.getUniverseDetails().nodePrefix, "az-2");
    String nodePrefix3 =
        String.format("%s-%s", defaultUniverse.getUniverseDetails().nodePrefix, "az-3");

    String ns1 = nodePrefix1;
    String ns2 = nodePrefix2;
    String ns3 = nodePrefix3;

    Map<String, String> config1 = new HashMap();
    Map<String, String> config2 = new HashMap();
    Map<String, String> config3 = new HashMap();
    config1.put("KUBECONFIG", "test-kc-" + 1);
    config2.put("KUBECONFIG", "test-kc-" + 2);
    config3.put("KUBECONFIG", "test-kc-" + 3);

    if (setNamespace) {
      ns1 = "demo-ns-1";
      ns2 = "demons2";

      config1.put("KUBENAMESPACE", ns1);
      config2.put("KUBENAMESPACE", ns2);
    }

    az1.updateConfig(config1);
    az1.save();
    az2.updateConfig(config2);
    az2.save();
    az3.updateConfig(config3);
    az3.save();

    String podInfosMessage =
        "{\"items\": [{\"status\": {\"startTime\": \"1234\", \"phase\": \"Running\","
            + " \"podIP\": \"123.456.78.90\"}, \"spec\": {\"hostname\": \"yb-master-0\"},"
            + " \"metadata\": {\"namespace\": \"%1$s\"}},"
            + "{\"status\": {\"startTime\": \"1234\", \"phase\": \"Running\", "
            + "\"podIP\": \"123.456.78.91\"}, \"spec\": {\"hostname\": \"yb-tserver-0\"},"
            + " \"metadata\": {\"namespace\": \"%1$s\"}}]}";
    List<Pod> pods1 =
        TestUtils.deserialize(String.format(podInfosMessage, ns1), PodList.class).getItems();
    when(kubernetesManager.getPodInfos(any(), eq(nodePrefix1), eq(ns1))).thenReturn(pods1);
    List<Pod> pods2 =
        TestUtils.deserialize(String.format(podInfosMessage, ns2), PodList.class).getItems();
    when(kubernetesManager.getPodInfos(any(), eq(nodePrefix2), eq(ns2))).thenReturn(pods2);
    List<Pod> pods3 =
        TestUtils.deserialize(String.format(podInfosMessage, ns3), PodList.class).getItems();
    when(kubernetesManager.getPodInfos(any(), eq(nodePrefix3), eq(ns3))).thenReturn(pods3);

    KubernetesCommandExecutor kubernetesCommandExecutor =
        createExecutor(KubernetesCommandExecutor.CommandType.POD_INFO, pi);
    kubernetesCommandExecutor.run();

    verify(kubernetesManager, times(1)).getPodInfos(config1, nodePrefix1, ns1);
    verify(kubernetesManager, times(1)).getPodInfos(config2, nodePrefix2, ns2);
    verify(kubernetesManager, times(1)).getPodInfos(config3, nodePrefix3, ns3);
    defaultUniverse = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());

    Map<String, String> podToNamespace = new HashMap();
    podToNamespace.put("yb-master-0_az-1", ns1);
    podToNamespace.put("yb-master-0_az-2", ns2);
    podToNamespace.put("yb-master-0_az-3", ns3);
    podToNamespace.put("yb-tserver-0_az-1", ns1);
    podToNamespace.put("yb-tserver-0_az-2", ns2);
    podToNamespace.put("yb-tserver-0_az-3", ns3);

    Map<String, String> azToRegion = new HashMap();
    azToRegion.put("az-1", "region-1");
    azToRegion.put("az-2", "region-1");
    azToRegion.put("az-3", "region-2");

    for (Map.Entry<String, String> entry : podToNamespace.entrySet()) {
      String podName = entry.getKey();
      String namespace = entry.getValue();
      NodeDetails node = defaultUniverse.getNode(podName);
      assertNotNull(node);
      String serviceName = podName.contains("master") ? "yb-masters" : "yb-tservers";

      assertTrue(podName.contains("master") ? node.isMaster : node.isTserver);

      String az = podName.split("_")[1];
      String podK8sName = podName.split("_")[0];
      assertEquals(
          node.cloudInfo.private_ip,
          String.format("%s.%s.%s.%s", podK8sName, serviceName, namespace, "svc.cluster.local"));
      assertEquals(node.cloudInfo.az, az);
      assertEquals(node.cloudInfo.region, azToRegion.get(az));
    }
  }

  @Test
  public void testHelmInstallLegacy() throws IOException {
    String servicesString =
        "{\"items\": [{\"metadata\": {\"name\": \"test\"}, \"spec\": {\"clusterIP\": \"None\","
            + "\"type\":\"clusterIP\"}}]}";
    List<Service> services = TestUtils.deserialize(servicesString, ServiceList.class).getItems();
    when(kubernetesManager.getServices(any(), any(), any())).thenReturn(services);
    defaultUniverse.updateConfig(
        ImmutableMap.of(Universe.HELM2_LEGACY, Universe.HelmLegacy.V2TO3.toString()));
    KubernetesCommandExecutor kubernetesCommandExecutor =
        createExecutor(
            KubernetesCommandExecutor.CommandType.HELM_INSTALL,
            defaultUniverse.getUniverseDetails().getPrimaryCluster().placementInfo);
    kubernetesCommandExecutor.taskParams().namespace = namespace;
    kubernetesCommandExecutor.run();

    ArgumentCaptor<String> expectedYbSoftwareVersion = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<UUID> expectedProviderUUID = ArgumentCaptor.forClass(UUID.class);
    ArgumentCaptor<String> expectedNodePrefix = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<String> expectedNamespace = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<String> expectedOverrideFile = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<Map<String, String>> expectedConfig = ArgumentCaptor.forClass(Map.class);
    ArgumentCaptor<UUID> expectedUniverseUUID = ArgumentCaptor.forClass(UUID.class);
    verify(kubernetesManager, times(1))
        .helmInstall(
            expectedUniverseUUID.capture(),
            expectedYbSoftwareVersion.capture(),
            expectedConfig.capture(),
            expectedProviderUUID.capture(),
            expectedNodePrefix.capture(),
            expectedNamespace.capture(),
            expectedOverrideFile.capture(),
            isNull(),
            eq(true));
    verify(kubernetesManager, times(1))
        .getServices(
            expectedConfig.capture(), expectedNodePrefix.capture(), expectedNamespace.capture());
    assertEquals(ybSoftwareVersion, expectedYbSoftwareVersion.getValue());
    assertEquals(config, expectedConfig.getValue());
    assertEquals(defaultProvider.getUuid(), expectedProviderUUID.getValue());
    assertEquals(defaultUniverse.getUniverseDetails().nodePrefix, expectedNodePrefix.getValue());
    assertEquals(namespace, expectedNamespace.getValue());
    String overrideFileRegex = "(.*)" + defaultUniverse.getUniverseUUID() + "(.*).yml";
    assertThat(expectedOverrideFile.getValue(), RegexMatcher.matchesRegex(overrideFileRegex));
    Yaml yaml = new Yaml();
    InputStream is = new FileInputStream(new File(expectedOverrideFile.getValue()));
    Map<String, Object> overrides = yaml.loadAs(is, Map.class);

    // TODO implement exposeAll false case
    assertEquals(getExpectedOverrides(true), overrides);
  }

  @Test
  public void testNullNamespaceParameter() {
    KubernetesCommandExecutor kubernetesCommandExecutor =
        createExecutor(
            KubernetesCommandExecutor.CommandType.HELM_DELETE, /* set namespace */ false);
    try {
      kubernetesCommandExecutor.run();
    } catch (IllegalArgumentException e) {
      assertEquals("namespace can be null only in case of POD_INFO", e.getMessage());
    }
  }

  @Test
  public void testHelmUpgradeWithoutStuckRelease() {
    KubernetesCommandExecutor kubernetesCommandExecutor =
        createExecutor(
            KubernetesCommandExecutor.CommandType.HELM_UPGRADE,
            defaultUniverse.getUniverseDetails().getPrimaryCluster().placementInfo);
    kubernetesCommandExecutor.taskParams().namespace = namespace;
    kubernetesCommandExecutor.run();

    // Verify that checkAndRecoverFromHelmPendingState was called
    verify(kubernetesManager, times(1))
        .checkAndRecoverFromHelmPendingState(
            eq(config), eq(defaultUniverse.getUniverseDetails().nodePrefix), eq(namespace));

    // Verify that handleStuckHelmUpgrade was NOT called
    verify(kubernetesManager, times(0))
        .handleStuckHelmUpgrade(
            any(Map.class), any(String.class), any(String.class), any(String.class));

    // Verify that helmUpgrade was still called
    verify(kubernetesManager, times(1))
        .helmUpgrade(
            eq(defaultUniverse.getUniverseUUID()),
            eq(ybSoftwareVersion),
            eq(config),
            eq(defaultUniverse.getUniverseDetails().nodePrefix),
            eq(namespace),
            any(String.class),
            isNull(),
            eq(true));
  }

  @Test
  public void testHelmInstallRendersOtelCollectorForAuditAndQueryLogs() throws IOException {
    // Persist a TelemetryProvider so the AWS exporter UUID referenced by the configs resolves
    // through TelemetryProviderService.getOrBadRequest at render time.
    com.yugabyte.yw.models.helpers.telemetry.AWSCloudWatchConfig awsConfig =
        new com.yugabyte.yw.models.helpers.telemetry.AWSCloudWatchConfig();
    awsConfig.setType(com.yugabyte.yw.models.helpers.telemetry.ProviderType.AWS_CLOUDWATCH);
    awsConfig.setAccessKey("ak");
    awsConfig.setSecretKey("sk");
    awsConfig.setLogGroup("lg");
    awsConfig.setLogStream("ls");
    awsConfig.setRegion("us-west-2");
    com.yugabyte.yw.models.TelemetryProvider tp = new com.yugabyte.yw.models.TelemetryProvider();
    tp.setUuid(UUID.randomUUID());
    tp.setCustomerUUID(defaultCustomer.getUuid());
    tp.setName("aws-tp");
    tp.setConfig(awsConfig);
    tp.setTags(ImmutableMap.of());
    tp.save();

    // ybSoftwareVersion must clear the config-passthrough threshold so the chart receives the full
    // collector config (correct "receivers" spelling, full "filelog/<x>" receiver names).
    defaultUserIntent.ybSoftwareVersion = "2026.1.2.0-b1";

    com.yugabyte.yw.models.helpers.exporters.audit.AuditLogConfig auditLogConfig =
        new com.yugabyte.yw.models.helpers.exporters.audit.AuditLogConfig();
    com.yugabyte.yw.models.helpers.exporters.audit.YSQLAuditConfig ysqlAudit =
        new com.yugabyte.yw.models.helpers.exporters.audit.YSQLAuditConfig();
    ysqlAudit.setEnabled(true);
    auditLogConfig.setYsqlAuditConfig(ysqlAudit);
    com.yugabyte.yw.models.helpers.exporters.audit.UniverseLogsExporterConfig auditExporter =
        new com.yugabyte.yw.models.helpers.exporters.audit.UniverseLogsExporterConfig();
    auditExporter.setExporterUuid(tp.getUuid());
    auditLogConfig.setUniverseLogsExporterConfig(ImmutableList.of(auditExporter));

    com.yugabyte.yw.models.helpers.exporters.query.QueryLogConfig queryLogConfig =
        new com.yugabyte.yw.models.helpers.exporters.query.QueryLogConfig();
    com.yugabyte.yw.models.helpers.exporters.query.YSQLQueryLogConfig ysqlQuery =
        new com.yugabyte.yw.models.helpers.exporters.query.YSQLQueryLogConfig();
    ysqlQuery.setEnabled(true);
    queryLogConfig.setYsqlQueryLogConfig(ysqlQuery);
    com.yugabyte.yw.models.helpers.exporters.query.UniverseQueryLogsExporterConfig queryExporter =
        new com.yugabyte.yw.models.helpers.exporters.query.UniverseQueryLogsExporterConfig();
    queryExporter.setExporterUuid(tp.getUuid());
    queryLogConfig.setUniverseLogsExporterConfig(ImmutableList.of(queryExporter));

    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            ApiUtils.mockUniverseUpdater(defaultUserIntent, "host", true));

    // The telemetry state reaches the executor explicitly via its params
    // (KubernetesTaskBase.getDesiredTelemetryConfig), not via the userIntent copies.
    KubernetesCommandExecutor executor =
        createExecutor(
            KubernetesCommandExecutor.CommandType.HELM_INSTALL,
            true,
            com.yugabyte.yw.common.export.TelemetryConfig.builder()
                .auditLogConfig(auditLogConfig)
                .queryLogConfig(queryLogConfig)
                .build());
    executor.run();

    ArgumentCaptor<String> overrideFile = ArgumentCaptor.forClass(String.class);
    verify(kubernetesManager, times(1))
        .helmInstall(
            any(UUID.class),
            any(String.class),
            any(Map.class),
            any(UUID.class),
            any(String.class),
            any(String.class),
            overrideFile.capture(),
            isNull(),
            eq(true));

    // The override YAML uses snakeyaml java-type tags for exporter classes that the default Yaml
    // ctor can't resolve, so assert on the raw text instead of parsing the document.
    String overridesYaml =
        FileUtils.readFileToString(new File(overrideFile.getValue()), Charset.defaultCharset());
    assertTrue(
        "otelCollector block must be rendered, yaml=" + overridesYaml,
        overridesYaml.contains("otelCollector"));
    assertTrue(
        "audit receiver 'filelog/ysql' must be present, yaml=" + overridesYaml,
        overridesYaml.contains("filelog/ysql"));
    assertTrue(
        "query receiver 'filelog/query_logs_ysql' must be present, yaml=" + overridesYaml,
        overridesYaml.contains("filelog/query_logs_ysql"));
  }

  @Test
  public void testHelmInstallQueryLogPgConfWinsOverUserPgConf() throws IOException {
    defaultUserIntent.tserverGFlags =
        new HashMap<>(ImmutableMap.of(GFlagsUtil.YSQL_PG_CONF_CSV, "log_statement=ddl"));
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            ApiUtils.mockUniverseUpdater(defaultUserIntent, "host", true));
    com.yugabyte.yw.models.helpers.telemetry.AWSCloudWatchConfig awsConfig =
        new com.yugabyte.yw.models.helpers.telemetry.AWSCloudWatchConfig();
    awsConfig.setType(com.yugabyte.yw.models.helpers.telemetry.ProviderType.AWS_CLOUDWATCH);
    awsConfig.setAccessKey("ak");
    awsConfig.setSecretKey("sk");
    awsConfig.setLogGroup("lg");
    awsConfig.setLogStream("ls");
    awsConfig.setRegion("us-west-2");
    com.yugabyte.yw.models.TelemetryProvider tp = new com.yugabyte.yw.models.TelemetryProvider();
    tp.setUuid(UUID.randomUUID());
    tp.setCustomerUUID(defaultCustomer.getUuid());
    tp.setName("aws-tp");
    tp.setConfig(awsConfig);
    tp.setTags(ImmutableMap.of());
    tp.save();

    com.yugabyte.yw.models.helpers.exporters.query.YSQLQueryLogConfig ysqlQueryLogConfig =
        new com.yugabyte.yw.models.helpers.exporters.query.YSQLQueryLogConfig();
    ysqlQueryLogConfig.setEnabled(true);
    ysqlQueryLogConfig.setLogStatement(
        com.yugabyte.yw.models.helpers.exporters.query.YSQLQueryLogConfig.YSQLLogStatement.MOD);
    com.yugabyte.yw.models.helpers.exporters.query.QueryLogConfig queryLogConfig =
        new com.yugabyte.yw.models.helpers.exporters.query.QueryLogConfig();
    queryLogConfig.setYsqlQueryLogConfig(ysqlQueryLogConfig);
    com.yugabyte.yw.models.helpers.exporters.query.UniverseQueryLogsExporterConfig queryExporter =
        new com.yugabyte.yw.models.helpers.exporters.query.UniverseQueryLogsExporterConfig();
    queryExporter.setExporterUuid(tp.getUuid());
    queryLogConfig.setUniverseLogsExporterConfig(ImmutableList.of(queryExporter));

    createExecutor(
            KubernetesCommandExecutor.CommandType.HELM_INSTALL,
            true,
            com.yugabyte.yw.common.export.TelemetryConfig.builder()
                .queryLogConfig(queryLogConfig)
                .build())
        .run();

    ArgumentCaptor<String> overrideFile = ArgumentCaptor.forClass(String.class);
    verify(kubernetesManager, times(1))
        .helmInstall(
            any(UUID.class),
            any(String.class),
            any(Map.class),
            any(UUID.class),
            any(String.class),
            any(String.class),
            overrideFile.capture(),
            isNull(),
            eq(true));
    String overridesYaml =
        FileUtils.readFileToString(new File(overrideFile.getValue()), Charset.defaultCharset());
    List<String> pgConfLines =
        overridesYaml
            .lines()
            .filter(line -> line.contains(GFlagsUtil.YSQL_PG_CONF_CSV))
            .collect(Collectors.toList());
    assertTrue(
        "tserver ysql_pg_conf_csv must take log_statement from the query log config, yaml="
            + overridesYaml,
        pgConfLines.stream().anyMatch(line -> line.contains("log_statement=MOD")));
    assertTrue(
        "user log_statement must be replaced, yaml=" + overridesYaml,
        pgConfLines.stream().noneMatch(line -> line.contains("log_statement=ddl")));
  }

  @Test
  public void testHelmInstallMergesNewInstallGFlagsWithAuditLogPgConf() throws IOException {
    com.yugabyte.yw.models.helpers.telemetry.AWSCloudWatchConfig awsConfig =
        new com.yugabyte.yw.models.helpers.telemetry.AWSCloudWatchConfig();
    awsConfig.setType(com.yugabyte.yw.models.helpers.telemetry.ProviderType.AWS_CLOUDWATCH);
    awsConfig.setAccessKey("ak");
    awsConfig.setSecretKey("sk");
    awsConfig.setLogGroup("lg");
    awsConfig.setLogStream("ls");
    awsConfig.setRegion("us-west-2");
    com.yugabyte.yw.models.TelemetryProvider tp = new com.yugabyte.yw.models.TelemetryProvider();
    tp.setUuid(UUID.randomUUID());
    tp.setCustomerUUID(defaultCustomer.getUuid());
    tp.setName("aws-tp");
    tp.setConfig(awsConfig);
    tp.setTags(ImmutableMap.of());
    tp.save();

    com.yugabyte.yw.models.helpers.exporters.audit.AuditLogConfig auditLogConfig =
        new com.yugabyte.yw.models.helpers.exporters.audit.AuditLogConfig();
    com.yugabyte.yw.models.helpers.exporters.audit.YSQLAuditConfig ysqlAudit =
        new com.yugabyte.yw.models.helpers.exporters.audit.YSQLAuditConfig();
    ysqlAudit.setEnabled(true);
    auditLogConfig.setYsqlAuditConfig(ysqlAudit);
    com.yugabyte.yw.models.helpers.exporters.audit.UniverseLogsExporterConfig auditExporter =
        new com.yugabyte.yw.models.helpers.exporters.audit.UniverseLogsExporterConfig();
    auditExporter.setExporterUuid(tp.getUuid());
    auditLogConfig.setUniverseLogsExporterConfig(ImmutableList.of(auditExporter));
    saveNewInstallGFlags(true /* applyNewInstallGFlags */);

    createExecutor(
            KubernetesCommandExecutor.CommandType.HELM_INSTALL,
            true,
            com.yugabyte.yw.common.export.TelemetryConfig.builder()
                .auditLogConfig(auditLogConfig)
                .build())
        .run();

    ArgumentCaptor<String> overrideFile = ArgumentCaptor.forClass(String.class);
    verify(kubernetesManager, times(1))
        .helmInstall(
            any(UUID.class),
            any(String.class),
            any(Map.class),
            any(UUID.class),
            any(String.class),
            any(String.class),
            overrideFile.capture(),
            isNull(),
            eq(true));
    // Exporter classes carry java-type tags the default Yaml ctor can't resolve, so match the raw
    // text. Only tservers get pgaudit entries, so a line with both values shows they were merged.
    String overridesYaml =
        FileUtils.readFileToString(new File(overrideFile.getValue()), Charset.defaultCharset());
    assertTrue(
        "tserver ysql_pg_conf_csv must keep yb_enable_cbo=on next to pgaudit, yaml="
            + overridesYaml,
        overridesYaml
            .lines()
            .anyMatch(
                line ->
                    line.contains(GFlagsUtil.YSQL_PG_CONF_CSV)
                        && line.contains("yb_enable_cbo=on")
                        && line.contains("pgaudit.")));
  }

  @Test
  public void testHelmInstallRendersOtelCollectorForMetricsExport() throws IOException {
    // Persist a TelemetryProvider so the Datadog exporter UUID referenced by the config resolves
    // through TelemetryProviderService.getOrBadRequest at render time.
    com.yugabyte.yw.models.helpers.telemetry.DataDogConfig ddConfig =
        new com.yugabyte.yw.models.helpers.telemetry.DataDogConfig();
    ddConfig.setType(com.yugabyte.yw.models.helpers.telemetry.ProviderType.DATA_DOG);
    ddConfig.setSite("datadoghq.com");
    ddConfig.setApiKey("apiKey");
    com.yugabyte.yw.models.TelemetryProvider tp = new com.yugabyte.yw.models.TelemetryProvider();
    tp.setUuid(UUID.randomUUID());
    tp.setCustomerUUID(defaultCustomer.getUuid());
    tp.setName("dd-tp");
    tp.setConfig(ddConfig);
    tp.setTags(ImmutableMap.of());
    tp.save();

    // ybSoftwareVersion must clear the config-passthrough threshold: metrics export is only
    // expressible in the full-collector-config chart contract.
    defaultUserIntent.ybSoftwareVersion = "2026.1.2.0-b1";

    com.yugabyte.yw.models.helpers.exporters.metrics.MetricsExportConfig metricsExportConfig =
        new com.yugabyte.yw.models.helpers.exporters.metrics.MetricsExportConfig();
    com.yugabyte.yw.models.helpers.exporters.metrics.UniverseMetricsExporterConfig metricsExporter =
        new com.yugabyte.yw.models.helpers.exporters.metrics.UniverseMetricsExporterConfig();
    metricsExporter.setExporterUuid(tp.getUuid());
    metricsExportConfig.setUniverseMetricsExporterConfig(ImmutableList.of(metricsExporter));

    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            ApiUtils.mockUniverseUpdater(defaultUserIntent, "host", true));

    // The desired config reaches the executor explicitly via its params (the export-telemetry
    // configure task's channel), not via the userIntent copies.
    KubernetesCommandExecutor executor =
        createExecutor(
            KubernetesCommandExecutor.CommandType.HELM_INSTALL,
            true,
            com.yugabyte.yw.common.export.TelemetryConfig.builder()
                .metricsExportConfig(metricsExportConfig)
                .build());
    executor.run();

    ArgumentCaptor<String> overrideFile = ArgumentCaptor.forClass(String.class);
    verify(kubernetesManager, times(1))
        .helmInstall(
            any(UUID.class),
            any(String.class),
            any(Map.class),
            any(UUID.class),
            any(String.class),
            any(String.class),
            overrideFile.capture(),
            isNull(),
            eq(true));

    String overridesYaml =
        FileUtils.readFileToString(new File(overrideFile.getValue()), Charset.defaultCharset());
    assertTrue(
        "otelCollector block must be rendered, yaml=" + overridesYaml,
        overridesYaml.contains("otelCollector"));
    assertTrue(
        "pod-local prometheus receiver must be present, yaml=" + overridesYaml,
        overridesYaml.contains("prometheus/yugabyte"));
    assertTrue(
        "metrics pipeline must be present, yaml=" + overridesYaml,
        overridesYaml.contains("metrics/metrics_" + tp.getUuid()));
    // Metrics scraping is pod-local, so the chart must inject the sidecar into master pods too.
    assertTrue(
        "runOnMaster must be set for metrics export, yaml=" + overridesYaml,
        overridesYaml.contains("runOnMaster: true"));
  }

  // The collector config is shared by every pod in the release, so it keeps the master target
  // when either the current or the full-move StatefulSet runs masters.
  @Test
  public void testReleaseHasMasters() {
    assertTrue(KubernetesCommandExecutor.releaseHasMasters(false, 1, null));
    assertFalse(KubernetesCommandExecutor.releaseHasMasters(false, 0, null));
    KubernetesCommandExecutor.FullMoveParams fullMove =
        new KubernetesCommandExecutor.FullMoveParams();
    fullMove.masterReplicas = 1;
    assertTrue(KubernetesCommandExecutor.releaseHasMasters(false, 0, fullMove));
    // A read replica full move sets masterReplicas from the placement, but runs no masters.
    assertFalse(KubernetesCommandExecutor.releaseHasMasters(true, 0, fullMove));
    fullMove.masterReplicas = 0;
    assertFalse(KubernetesCommandExecutor.releaseHasMasters(false, 0, fullMove));
  }
}
