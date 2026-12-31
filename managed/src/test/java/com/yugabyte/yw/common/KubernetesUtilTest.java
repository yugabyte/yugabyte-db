// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNotNull;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.lenient;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.when;

import ch.qos.logback.classic.Level;
import ch.qos.logback.classic.Logger;
import ch.qos.logback.classic.spi.ILoggingEvent;
import ch.qos.logback.core.read.ListAppender;
import com.fasterxml.jackson.databind.node.ObjectNode;
import com.google.common.collect.ImmutableMap;
import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.commissioner.tasks.UniverseTaskBase.ServerType;
import com.yugabyte.yw.common.config.CustomerConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.common.helm.HelmUtils;
import com.yugabyte.yw.common.utils.Pair;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.AZOverrides;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.ClusterType;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.PerProcessDetails;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntentOverrides;
import com.yugabyte.yw.models.AvailabilityZone;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Region;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.CloudInfoInterface;
import com.yugabyte.yw.models.helpers.CloudSpecificInfo;
import com.yugabyte.yw.models.helpers.DeviceInfo;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.PlacementInfo;
import java.io.IOException;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.UUID;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.mockito.junit.MockitoJUnitRunner;
import org.slf4j.LoggerFactory;
import org.yaml.snakeyaml.Yaml;
import play.libs.Json;

@RunWith(MockitoJUnitRunner.class)
public class KubernetesUtilTest extends FakeDBApplication {

  private Customer customer;

  @Before
  public void setup() {
    customer = ModelFactory.testCustomer();
  }

  private Pair<UniverseDefinitionTaskParams, List<AvailabilityZone>> addClusterAndNodeDetailsK8s(
      String ybVersion, boolean createRR) {
    DeviceInfo deviceInfo = new DeviceInfo();
    ObjectNode deviceInfoObjectNode = Json.toJson(deviceInfo).deepCopy();
    Pair<ObjectNode, List<AvailabilityZone>> universeDetailsPair =
        ModelFactory.addClusterAndNodeDetailsK8s(
            ybVersion, createRR, customer, deviceInfoObjectNode);
    UniverseDefinitionTaskParams universeParams =
        Json.fromJson(universeDetailsPair.getFirst(), UniverseDefinitionTaskParams.class);
    universeParams.useNewHelmNamingStyle = true;
    universeParams.getPrimaryCluster().userIntent.defaultServiceScopeAZ = false;
    return new Pair<>(universeParams, universeDetailsPair.getSecond());
  }

  private Map<String, String> universeConfig() {
    Map<String, String> universeConfig = new HashMap<>();
    universeConfig.put(Universe.LABEL_K8S_RESOURCES, "true");
    return universeConfig;
  }

  @Test
  public void testIsMCSEnabled() {
    // AWS universe: user intent is not kubernetes, so this returns false
    // without looking up a provider.
    Universe vmUniverse = ModelFactory.createUniverse("vm-universe", customer.getId());
    assertFalse(KubernetesUtil.isMCSEnabled(vmUniverse));

    Pair<UniverseDefinitionTaskParams, List<AvailabilityZone>> pair =
        addClusterAndNodeDetailsK8s("2024.2.0.0-b2", false /* createRR */);
    UniverseDefinitionTaskParams params = pair.getFirst();
    params.setUniverseUUID(UUID.randomUUID());
    Universe k8sUniverse = Universe.create(params, customer.getId());

    // Zones exist, but none has a pod address template.
    assertFalse(KubernetesUtil.isMCSEnabled(k8sUniverse));

    pair.getSecond()
        .get(0)
        .updateConfig(
            ImmutableMap.of(
                "KUBE_POD_ADDRESS_TEMPLATE", "{pod_name}.{namespace}.svc.{cluster_domain}"));
    pair.getSecond().get(0).save();
    assertTrue(KubernetesUtil.isMCSEnabled(k8sUniverse));
  }

  @Test
  public void testExtraNSScopedServiceToRemoveRRDeleteDifferentNS() throws IOException {
    Pair<UniverseDefinitionTaskParams, List<AvailabilityZone>> pair =
        addClusterAndNodeDetailsK8s("2024.2.0.0-b2", true /* createRR */);
    Map<String, String> universeConfig = universeConfig();
    String serviceEndpoint = TestUtils.readResource("kubernetes/service_endpoint_overrides.yaml");
    Map<String, String> azConfig = new HashMap<>();

    // All primary AZs in one NS "ns-1"
    azConfig.put("OVERRIDES", serviceEndpoint);
    azConfig.put("KUBENAMESPACE", "ns-1");
    List<AvailabilityZone> zones = pair.getSecond();
    CloudInfoInterface.setCloudProviderInfoFromConfig(zones.get(0), azConfig);
    zones.get(0).save();
    CloudInfoInterface.setCloudProviderInfoFromConfig(zones.get(1), azConfig);
    zones.get(1).save();
    CloudInfoInterface.setCloudProviderInfoFromConfig(zones.get(2), azConfig);
    zones.get(2).save();

    // RR in az-4
    azConfig.put("KUBENAMESPACE", "ns-2");
    CloudInfoInterface.setCloudProviderInfoFromConfig(zones.get(3), azConfig);
    zones.get(3).save();

    Map<UUID, Set<String>> svcsToRemove =
        KubernetesUtil.getExtraNSScopeServicesToRemove(
            null /* taskParams */,
            pair.getFirst(),
            universeConfig,
            ClusterType.ASYNC,
            true /* deleteCluster */);
    assertEquals(1, svcsToRemove.size());
    Map.Entry<UUID, Set<String>> entry = svcsToRemove.entrySet().iterator().next();
    assertEquals(zones.get(3).getUuid(), entry.getKey());
    // delete all this NS has
    assertNull(entry.getValue());
  }

  @Test
  public void testExtraNSScopedServiceToRemoveRRDeleteSameNS() throws IOException {
    Pair<UniverseDefinitionTaskParams, List<AvailabilityZone>> pair =
        addClusterAndNodeDetailsK8s("2024.2.0.0-b2", true /* createRR */);
    Map<String, String> universeConfig = universeConfig();
    String serviceEndpoint = TestUtils.readResource("kubernetes/service_endpoint_overrides.yaml");
    Map<String, String> azConfig = new HashMap<>();

    // All AZs in one NS "ns-1"
    azConfig.put("OVERRIDES", serviceEndpoint);
    azConfig.put("KUBENAMESPACE", "ns-1");
    List<AvailabilityZone> zones = pair.getSecond();
    CloudInfoInterface.setCloudProviderInfoFromConfig(zones.get(0), azConfig);
    zones.get(0).save();
    CloudInfoInterface.setCloudProviderInfoFromConfig(zones.get(1), azConfig);
    zones.get(1).save();
    CloudInfoInterface.setCloudProviderInfoFromConfig(zones.get(2), azConfig);
    zones.get(2).save();

    // RR in az-4
    CloudInfoInterface.setCloudProviderInfoFromConfig(zones.get(3), azConfig);
    zones.get(3).save();

    Map<UUID, Set<String>> svcsToRemove =
        KubernetesUtil.getExtraNSScopeServicesToRemove(
            null /* taskParams */,
            pair.getFirst(),
            universeConfig,
            ClusterType.ASYNC,
            true /* deleteCluster */);
    assertEquals(0, svcsToRemove.size());
  }

  @Test
  public void testExtraNSScopedServiceToRemoveOverridesChange() throws IOException {
    Pair<UniverseDefinitionTaskParams, List<AvailabilityZone>> pair =
        addClusterAndNodeDetailsK8s("2024.2.0.0-b2", false /* createRR */);
    Map<String, String> universeConfig = universeConfig();
    String serviceEndpoint = TestUtils.readResource("kubernetes/service_endpoint_overrides.yaml");
    String serviceEndpointsOverriden =
        TestUtils.readResource("kubernetes/modified_service_endpoint_overrides.yaml");
    UniverseDefinitionTaskParams universeParams = pair.getFirst();
    universeParams.getPrimaryCluster().userIntent.universeOverrides = serviceEndpoint;

    UniverseDefinitionTaskParams taskParams =
        Json.fromJson(Json.toJson(universeParams), UniverseDefinitionTaskParams.class);
    taskParams.getPrimaryCluster().userIntent.universeOverrides = serviceEndpointsOverriden;

    Map<UUID, Set<String>> svcsToRemove =
        KubernetesUtil.getExtraNSScopeServicesToRemove(
            taskParams,
            universeParams,
            universeConfig,
            ClusterType.PRIMARY /* clusterType */,
            false /* deleteCluster */);
    assertEquals(1, svcsToRemove.size());
    Map.Entry<UUID, Set<String>> entry = svcsToRemove.entrySet().iterator().next();
    assertEquals(1, entry.getValue().size());
    assertTrue(entry.getValue().contains("yb-master-service"));
  }

  @Test
  public void testExtraNSScopedServiceToRemoveDeleteAZMultiNS() throws IOException {
    Pair<UniverseDefinitionTaskParams, List<AvailabilityZone>> pair =
        addClusterAndNodeDetailsK8s("2024.2.0.0-b2", false /* createRR */);
    Map<String, String> universeConfig = universeConfig();
    String serviceEndpoint = TestUtils.readResource("kubernetes/service_endpoint_overrides.yaml");
    Map<String, String> azConfig = new HashMap<>();

    // 2 primary AZs in one NS "ns-1"
    azConfig.put("OVERRIDES", serviceEndpoint);
    azConfig.put("KUBENAMESPACE", "ns-1");
    List<AvailabilityZone> zones = pair.getSecond();
    CloudInfoInterface.setCloudProviderInfoFromConfig(zones.get(0), azConfig);
    zones.get(0).save();
    CloudInfoInterface.setCloudProviderInfoFromConfig(zones.get(1), azConfig);
    zones.get(1).save();

    // Third primary AZ in separate NS
    azConfig.put("KUBENAMESPACE", "ns-2");
    CloudInfoInterface.setCloudProviderInfoFromConfig(zones.get(2), azConfig);
    zones.get(2).save();

    UniverseDefinitionTaskParams universeParams = pair.getFirst();
    UniverseDefinitionTaskParams taskParams =
        Json.fromJson(Json.toJson(universeParams), UniverseDefinitionTaskParams.class);
    // New placement info
    Map<UUID, Integer> azToNumNodesMap = new HashMap<>();
    azToNumNodesMap.put(zones.get(0).getUuid(), 2);
    azToNumNodesMap.put(zones.get(1).getUuid(), 1);
    PlacementInfo pi = ModelFactory.constructPlacementInfoObject(azToNumNodesMap);
    taskParams.getPrimaryCluster().placementInfo = pi;
    String instanceType = taskParams.nodeDetailsSet.iterator().next().cloudInfo.instance_type;

    // New node details
    NodeDetails node1 = new NodeDetails();
    node1.cloudInfo = new CloudSpecificInfo();
    node1.cloudInfo.instance_type = instanceType;
    node1.cloudInfo.az = zones.get(0).getName();
    node1.azUuid = zones.get(0).getUuid();
    node1.nodeName = "demo-pod-1";
    node1.placementUuid = taskParams.getPrimaryCluster().uuid;
    NodeDetails node2 = new NodeDetails();
    node2.cloudInfo = new CloudSpecificInfo();
    node2.cloudInfo.instance_type = instanceType;
    node2.cloudInfo.az = zones.get(0).getName();
    node2.azUuid = zones.get(0).getUuid();
    node2.nodeName = "demo-pod-2";
    node2.placementUuid = taskParams.getPrimaryCluster().uuid;
    NodeDetails node3 = new NodeDetails();
    node3.cloudInfo = new CloudSpecificInfo();
    node3.cloudInfo.instance_type = instanceType;
    node3.cloudInfo.az = zones.get(1).getName();
    node3.azUuid = zones.get(1).getUuid();
    node3.nodeName = "demo-pod-3";
    node3.placementUuid = taskParams.getPrimaryCluster().uuid;
    taskParams.nodeDetailsSet = Set.of(node1, node2, node3);

    Map<UUID, Set<String>> svcsToRemove =
        KubernetesUtil.getExtraNSScopeServicesToRemove(
            taskParams,
            universeParams,
            universeConfig,
            ClusterType.PRIMARY /* clusterType */,
            false /* deleteCluster */);
    assertEquals(1, svcsToRemove.size());
    Map.Entry<UUID, Set<String>> entry = svcsToRemove.entrySet().iterator().next();
    // delete all this NS has
    assertNull(entry.getValue());
  }

  @Test
  public void testExtraNSScopedServiceToRemoveDeleteAZSingleNS() throws IOException {
    Pair<UniverseDefinitionTaskParams, List<AvailabilityZone>> pair =
        addClusterAndNodeDetailsK8s("2024.2.0.0-b2", false /* createRR */);
    Map<String, String> universeConfig = universeConfig();
    String serviceEndpoint = TestUtils.readResource("kubernetes/service_endpoint_overrides.yaml");
    Map<String, String> azConfig = new HashMap<>();

    // 2 primary AZs in one NS "ns-1"
    azConfig.put("OVERRIDES", serviceEndpoint);
    azConfig.put("KUBENAMESPACE", "ns-1");
    List<AvailabilityZone> zones = pair.getSecond();
    CloudInfoInterface.setCloudProviderInfoFromConfig(zones.get(0), azConfig);
    zones.get(0).save();
    CloudInfoInterface.setCloudProviderInfoFromConfig(zones.get(1), azConfig);
    zones.get(1).save();
    CloudInfoInterface.setCloudProviderInfoFromConfig(zones.get(2), azConfig);
    zones.get(2).save();

    UniverseDefinitionTaskParams universeParams = pair.getFirst();
    UniverseDefinitionTaskParams taskParams =
        Json.fromJson(Json.toJson(universeParams), UniverseDefinitionTaskParams.class);
    // New placement info
    Map<UUID, Integer> azToNumNodesMap = new HashMap<>();
    azToNumNodesMap.put(zones.get(0).getUuid(), 2);
    azToNumNodesMap.put(zones.get(1).getUuid(), 1);
    PlacementInfo pi = ModelFactory.constructPlacementInfoObject(azToNumNodesMap);
    taskParams.getPrimaryCluster().placementInfo = pi;
    String instanceType = taskParams.nodeDetailsSet.iterator().next().cloudInfo.instance_type;

    // New node details
    NodeDetails node1 = new NodeDetails();
    node1.cloudInfo = new CloudSpecificInfo();
    node1.cloudInfo.instance_type = instanceType;
    node1.cloudInfo.az = zones.get(0).getName();
    node1.azUuid = zones.get(0).getUuid();
    node1.nodeName = "demo-pod-1";
    node1.placementUuid = taskParams.getPrimaryCluster().uuid;
    NodeDetails node2 = new NodeDetails();
    node2.cloudInfo = new CloudSpecificInfo();
    node2.cloudInfo.instance_type = instanceType;
    node2.cloudInfo.az = zones.get(0).getName();
    node2.azUuid = zones.get(0).getUuid();
    node2.nodeName = "demo-pod-2";
    node2.placementUuid = taskParams.getPrimaryCluster().uuid;
    NodeDetails node3 = new NodeDetails();
    node3.cloudInfo = new CloudSpecificInfo();
    node3.cloudInfo.instance_type = instanceType;
    node3.cloudInfo.az = zones.get(1).getName();
    node3.azUuid = zones.get(1).getUuid();
    node3.nodeName = "demo-pod-3";
    node3.placementUuid = taskParams.getPrimaryCluster().uuid;
    taskParams.nodeDetailsSet = Set.of(node1, node2, node3);

    Map<UUID, Set<String>> svcsToRemove =
        KubernetesUtil.getExtraNSScopeServicesToRemove(
            taskParams,
            universeParams,
            universeConfig,
            ClusterType.PRIMARY /* clusterType */,
            false /* deleteCluster */);
    // Nothing to be deleted
    assertEquals(0, svcsToRemove.size());
  }

  @Test
  public void testCoreCountForUniverseWithoutOverrides() throws IOException {
    Pair<UniverseDefinitionTaskParams, List<AvailabilityZone>> pair =
        addClusterAndNodeDetailsK8s("2024.2.0.0-b2", false /* createRR */);
    UniverseDefinitionTaskParams universeParams = pair.getFirst();
    double tserverCoreCount = 8.0;
    double masterCoreCount = 4.0;
    UserIntent.K8SNodeResourceSpec tserverSpec = new UserIntent.K8SNodeResourceSpec();
    tserverSpec.setCpuCoreCount(tserverCoreCount);
    UserIntent.K8SNodeResourceSpec masterSpec = new UserIntent.K8SNodeResourceSpec();
    masterSpec.setCpuCoreCount(masterCoreCount);
    UserIntent userIntent = universeParams.getPrimaryCluster().userIntent;
    userIntent.tserverK8SNodeResourceSpec = tserverSpec;
    userIntent.masterK8SNodeResourceSpec = masterSpec;
    for (NodeDetails node : universeParams.nodeDetailsSet) {
      double coreCount = KubernetesUtil.getCoreCountForUniverseForServer(userIntent, null, node);
      assertEquals(node.isTserver ? tserverCoreCount : masterCoreCount, coreCount, 0.1);
    }
  }

  @Test
  public void testCoreCountForUniverseWithOverrides() throws IOException {
    Pair<UniverseDefinitionTaskParams, List<AvailabilityZone>> pair =
        addClusterAndNodeDetailsK8s("2024.2.0.0-b2", false /* createRR */);
    UniverseDefinitionTaskParams universeParams = pair.getFirst();
    String overrides = TestUtils.readResource("kubernetes/universe_cpu_overrides.yaml");
    universeParams.getPrimaryCluster().userIntent.tserverK8SNodeResourceSpec =
        new UserIntent.K8SNodeResourceSpec();
    universeParams.getPrimaryCluster().userIntent.masterK8SNodeResourceSpec =
        new UserIntent.K8SNodeResourceSpec();
    Map<UUID, Map<String, Object>> azOverridesMap =
        KubernetesUtil.getFinalOverrides(
            universeParams.getPrimaryCluster(),
            overrides,
            universeParams.getPrimaryCluster().userIntent.azOverrides);
    for (NodeDetails node : universeParams.nodeDetailsSet) {
      double coreCount =
          KubernetesUtil.getCoreCountForUniverseForServer(
              universeParams.getPrimaryCluster().userIntent, azOverridesMap, node);
      assertEquals(node.isTserver ? 16 : 8, coreCount, 0.1);
    }
  }

  @Test
  public void testCoreCountForUniverseWithAZOverrides() throws IOException {
    Pair<UniverseDefinitionTaskParams, List<AvailabilityZone>> pair =
        addClusterAndNodeDetailsK8s("2024.2.0.0-b2", false /* createRR */);
    UniverseDefinitionTaskParams universeParams = pair.getFirst();
    Yaml yaml = new Yaml();
    Map<String, String> azOverridesMap =
        yaml.load(TestUtils.readResource("kubernetes/az_cpu_overrides.yaml"));
    universeParams.getPrimaryCluster().userIntent.tserverK8SNodeResourceSpec =
        new UserIntent.K8SNodeResourceSpec();
    universeParams.getPrimaryCluster().userIntent.masterK8SNodeResourceSpec =
        new UserIntent.K8SNodeResourceSpec();
    Map<UUID, Map<String, Object>> finalAzOverrides =
        KubernetesUtil.getFinalOverrides(universeParams.getPrimaryCluster(), "", azOverridesMap);

    Map<String, Map<String, Double>> expectedCpuValues =
        Map.of(
            "PlacementAZ 1", Map.of("master", 2.0, "tserver", 10.0),
            "PlacementAZ 2", Map.of("master", 6.0, "tserver", 2.0),
            "PlacementAZ 3", Map.of("master", 2.0, "tserver", 2.0));

    for (NodeDetails node : universeParams.nodeDetailsSet) {
      double expected =
          expectedCpuValues.get(node.getZone()).get(node.isTserver ? "tserver" : "master");
      double coreCount =
          KubernetesUtil.getCoreCountForUniverseForServer(
              universeParams.getPrimaryCluster().userIntent, finalAzOverrides, node);
      assertEquals(expected, coreCount, 0.1);
    }
  }

  @Test
  public void testCoreCountParsesMilliCoresAndDefaultsAMissingSpec() throws IOException {
    Pair<UniverseDefinitionTaskParams, List<AvailabilityZone>> pair =
        addClusterAndNodeDetailsK8s("2024.2.0.0-b2", false /* createRR */);
    UniverseDefinitionTaskParams universeParams = pair.getFirst();
    UserIntent userIntent = universeParams.getPrimaryCluster().userIntent;
    userIntent.tserverK8SNodeResourceSpec = null;
    userIntent.masterK8SNodeResourceSpec = null;
    Map<UUID, Map<String, Object>> milliCoreOverrides =
        KubernetesUtil.getFinalOverrides(
            universeParams.getPrimaryCluster(),
            "resource:\n  tserver:\n    requests:\n      cpu: 500m\n",
            userIntent.azOverrides);
    double defaultCores = new UserIntent.K8SNodeResourceSpec().cpuCoreCount;
    for (NodeDetails node : universeParams.nodeDetailsSet) {
      assertEquals(
          defaultCores, KubernetesUtil.getCoreCountForUniverseForServer(userIntent, null, node), 0);
      assertEquals(
          node.isTserver ? 0.5 : defaultCores,
          KubernetesUtil.getCoreCountForUniverseForServer(userIntent, milliCoreOverrides, node),
          0.001);
    }
  }

  @Test
  public void testCoreCountFailureLogsNoOverrideSecrets() throws IOException {
    Pair<UniverseDefinitionTaskParams, List<AvailabilityZone>> pair =
        addClusterAndNodeDetailsK8s("2024.2.0.0-b2", false /* createRR */);
    UniverseDefinitionTaskParams universeParams = pair.getFirst();
    UserIntent userIntent = universeParams.getPrimaryCluster().userIntent;
    userIntent.tserverK8SNodeResourceSpec = null;
    Map<UUID, Map<String, Object>> overrides =
        KubernetesUtil.getFinalOverrides(
            universeParams.getPrimaryCluster(),
            "resource:\n  tserver:\n    requests:\n      cpu: not-a-quantity\n"
                + "gflags:\n  tserver:\n    ycql_ldap_bind_passwd: dummy-bind-pass\n",
            userIntent.azOverrides);
    double defaultCores = new UserIntent.K8SNodeResourceSpec().cpuCoreCount;
    Logger logger = (Logger) LoggerFactory.getLogger(KubernetesUtil.class);
    Level level = logger.getLevel();
    ListAppender<ILoggingEvent> appender = new ListAppender<>();
    appender.start();
    logger.addAppender(appender);
    logger.setLevel(Level.WARN);
    try {
      for (NodeDetails node : universeParams.nodeDetailsSet) {
        if (node.isTserver) {
          assertEquals(
              defaultCores,
              KubernetesUtil.getCoreCountForUniverseForServer(userIntent, overrides, node),
              0);
        }
      }
    } finally {
      logger.detachAppender(appender);
      logger.setLevel(level);
    }
    assertTrue(
        appender.list.stream()
            .anyMatch(e -> e.getFormattedMessage().startsWith("Failed to get core count")));
    for (ILoggingEvent event : appender.list) {
      assertFalse(
          event.getFormattedMessage(), event.getFormattedMessage().contains("dummy-bind-pass"));
    }
  }

  @Test
  public void testNeedsFullMoveSameDeviceInfo() throws IOException {
    Pair<UniverseDefinitionTaskParams, List<AvailabilityZone>> pair =
        addClusterAndNodeDetailsK8s("2024.2.0.0-b2", false);
    UniverseDefinitionTaskParams params = pair.getFirst();
    Cluster currCluster = params.getPrimaryCluster();
    Cluster newCluster = Json.fromJson(Json.toJson(currCluster), Cluster.class);
    assertFalse(KubernetesUtil.needsFullMove(currCluster, newCluster));
  }

  @Test
  public void testNeedsFullMoveOnlyVolumeSizeIncreased() throws IOException {
    Pair<UniverseDefinitionTaskParams, List<AvailabilityZone>> pair =
        addClusterAndNodeDetailsK8s("2024.2.0.0-b2", false);
    UniverseDefinitionTaskParams params = pair.getFirst();
    Cluster currCluster = params.getPrimaryCluster();
    if (currCluster.userIntent.deviceInfo.volumeSize == null) {
      currCluster.userIntent.deviceInfo.volumeSize = 100;
      currCluster.userIntent.deviceInfo.numVolumes = 1;
    }
    Cluster newCluster = Json.fromJson(Json.toJson(currCluster), Cluster.class);
    // Only increase volume size - allowed without full move
    newCluster.userIntent.deviceInfo.volumeSize = currCluster.userIntent.deviceInfo.volumeSize + 10;
    assertFalse(KubernetesUtil.needsFullMove(currCluster, newCluster));
  }

  @Test
  public void testNeedsFullMoveStorageClassChanged() throws IOException {
    Pair<UniverseDefinitionTaskParams, List<AvailabilityZone>> pair =
        addClusterAndNodeDetailsK8s("2024.2.0.0-b2", false);
    UniverseDefinitionTaskParams params = pair.getFirst();
    Cluster currCluster = params.getPrimaryCluster();
    currCluster.userIntent.deviceInfo.volumeSize = 100;
    Cluster newCluster = Json.fromJson(Json.toJson(currCluster), Cluster.class);
    newCluster.userIntent.deviceInfo.storageClass = "fast";
    assertTrue(KubernetesUtil.needsFullMove(currCluster, newCluster));
  }

  @Test
  public void testNeedsFullMoveNumVolumesChanged() throws IOException {
    Pair<UniverseDefinitionTaskParams, List<AvailabilityZone>> pair =
        addClusterAndNodeDetailsK8s("2024.2.0.0-b2", false);
    UniverseDefinitionTaskParams params = pair.getFirst();
    Cluster currCluster = params.getPrimaryCluster();
    currCluster.userIntent.deviceInfo.volumeSize = 100;
    Cluster newCluster = Json.fromJson(Json.toJson(currCluster), Cluster.class);
    if (newCluster.userIntent.deviceInfo.numVolumes == null) {
      newCluster.userIntent.deviceInfo.numVolumes = 1;
    }
    currCluster.userIntent.deviceInfo.numVolumes = 1;
    newCluster.userIntent.deviceInfo.numVolumes = 2;
    assertTrue(KubernetesUtil.needsFullMove(currCluster, newCluster));
  }

  @Test
  public void testNeedsFullMoveVolumeSizeDecreased() throws IOException {
    Pair<UniverseDefinitionTaskParams, List<AvailabilityZone>> pair =
        addClusterAndNodeDetailsK8s("2024.2.0.0-b2", false);
    UniverseDefinitionTaskParams params = pair.getFirst();
    Cluster currCluster = params.getPrimaryCluster();
    if (currCluster.userIntent.deviceInfo.volumeSize == null) {
      currCluster.userIntent.deviceInfo.volumeSize = 100;
      currCluster.userIntent.deviceInfo.numVolumes = 1;
    }
    Cluster newCluster = Json.fromJson(Json.toJson(currCluster), Cluster.class);
    newCluster.userIntent.deviceInfo.volumeSize = 50;
    // Decreasing volume size is a device change (not only volume size increase)
    assertTrue(KubernetesUtil.needsFullMove(currCluster, newCluster));
  }

  /*--- Tests for KubernetesUtil.generateVolumeOverridesForUserIntent ---*/

  /**
   * Helper: creates a kubernetes AZ and sets {@code STORAGE_CLASS} on its provider config so that
   * {@code CloudInfoInterface.fetchEnvVars(zone)} surfaces it - this is what the fallback path of
   * {@code generateVolumeOverridesForUserIntent} reads from.
   */
  private AvailabilityZone createK8sAZWithStorageClass(
      Region region, String code, String storageClass) {
    AvailabilityZone az =
        AvailabilityZone.createOrThrow(region, code, code.toUpperCase(), "subnet-" + code);
    if (storageClass != null) {
      Map<String, String> azConfig = new HashMap<>();
      azConfig.put("STORAGE_CLASS", storageClass);
      CloudInfoInterface.setCloudProviderInfoFromConfig(az, azConfig);
      az.save();
    }
    return az;
  }

  /**
   * Helper: builds a UserIntentOverrides with a single tserver per-AZ deviceInfo entry for the
   * given {@code azUuid}.
   */
  private UserIntentOverrides buildExistingTserverOverride(
      UUID azUuid, int volumeSize, String storageClass) {
    UserIntentOverrides overrides = new UserIntentOverrides();
    Map<UUID, AZOverrides> azMap = new HashMap<>();
    AZOverrides azOv = new AZOverrides();
    Map<ServerType, PerProcessDetails> perProcess = new HashMap<>();
    PerProcessDetails ppd = new PerProcessDetails();
    DeviceInfo di = new DeviceInfo();
    di.volumeSize = volumeSize;
    di.numVolumes = 1;
    di.storageClass = storageClass;
    ppd.setDeviceInfo(di);
    perProcess.put(ServerType.TSERVER, ppd);
    azOv.setPerProcess(perProcess);
    azMap.put(azUuid, azOv);
    overrides.setAzOverrides(azMap);
    return overrides;
  }

  @Test
  public void testGenerateVolumeOverridesPopulatedAZOverrideIsPreserved() {
    Provider provider = ModelFactory.kubernetesProvider(customer);
    Region region = Region.create(provider, "region-1", "Region 1", "default-image");
    AvailabilityZone az1 = createK8sAZWithStorageClass(region, "az-1", "provider-az1-sc");
    AvailabilityZone az2 = createK8sAZWithStorageClass(region, "az-2", "provider-az2-sc");

    // Existing override for az1 with a custom storageClass and volumeSize. Even though
    // provider STORAGE_CLASS and a conflicting azOverrides string-map entry are configured for
    // az1, the per-AZ deviceInfo on userIntentOverrides should remain authoritative on a
    // per-field basis - neither source should overwrite values that are already set.
    UserIntentOverrides existing =
        buildExistingTserverOverride(az1.getUuid(), 500, "custom-az1-sc");

    Map<String, String> azOverridesMap = new HashMap<>();
    azOverridesMap.put("az-1", "storage:\n  tserver:\n    storageClass: should-not-overwrite\n");

    UserIntentOverrides result =
        KubernetesUtil.generateVolumeOverridesForUserIntent(
            existing,
            new HashSet<>(Set.of(az1.getUuid(), az2.getUuid())),
            null /* universeOverridesStr */,
            azOverridesMap,
            null /* skipAZs */);

    assertNotNull(result);
    Map<UUID, AZOverrides> azOverrides = result.getAzOverrides();
    assertNotNull(azOverrides);

    // az1 TSERVER: existing override values must be preserved. Provider STORAGE_CLASS and the
    // azOverrides string-map entry for az-1 must NOT override the populated fields.
    AZOverrides az1Ov = azOverrides.get(az1.getUuid());
    assertNotNull(az1Ov);
    assertNotNull(az1Ov.getPerProcess());
    PerProcessDetails az1Tserver = az1Ov.getPerProcess().get(ServerType.TSERVER);
    assertNotNull(az1Tserver);
    DeviceInfo az1Di = az1Tserver.getDeviceInfo();
    assertNotNull(az1Di);
    assertEquals("custom-az1-sc", az1Di.storageClass);
    assertEquals(500, az1Di.volumeSize.intValue());
    assertEquals(1, az1Di.numVolumes.intValue());

    // az2 had no existing override, so it gets a freshly built override from the provider
    // STORAGE_CLASS for both server types.
    AZOverrides az2Ov = azOverrides.get(az2.getUuid());
    assertNotNull(az2Ov);
    assertNotNull(az2Ov.getPerProcess());
    PerProcessDetails az2Tserver = az2Ov.getPerProcess().get(ServerType.TSERVER);
    assertNotNull(az2Tserver);
    assertEquals("provider-az2-sc", az2Tserver.getDeviceInfo().storageClass);
    PerProcessDetails az2Master = az2Ov.getPerProcess().get(ServerType.MASTER);
    assertNotNull(az2Master);
    assertEquals("provider-az2-sc", az2Master.getDeviceInfo().storageClass);
  }

  @Test
  public void testGenerateVolumeOverridesUsesProviderStorageClassAndAzOverridesMap() {
    Provider provider = ModelFactory.kubernetesProvider(customer);
    Region region = Region.create(provider, "region-1", "Region 1", "default-image");
    AvailabilityZone az1 = createK8sAZWithStorageClass(region, "az-1", "provider-az1-sc");
    AvailabilityZone az2 = createK8sAZWithStorageClass(region, "az-2", "provider-az2-sc");

    // The userIntent.azOverrides map is keyed by AZ code (e.g. "az-1"). For az-1 we override
    // the tserver storageClass via a YAML snippet matching the storage.<server>.storageClass
    // structure that fetchDeviceInfo expects. az-2 has no entry, so it should fall through to
    // just the provider STORAGE_CLASS.
    Map<String, String> azOverridesMap = new HashMap<>();
    azOverridesMap.put("az-1", "storage:\n  tserver:\n    storageClass: az1-tserver-special\n");

    UserIntentOverrides result =
        KubernetesUtil.generateVolumeOverridesForUserIntent(
            null /* userIntentOverrides */,
            new HashSet<>(Set.of(az1.getUuid(), az2.getUuid())),
            null /* universeOverridesStr */,
            azOverridesMap,
            null /* skipAZs */);

    assertNotNull(result);
    Map<UUID, AZOverrides> azOverrides = result.getAzOverrides();
    assertNotNull(azOverrides);

    // az1 tserver: azOverrides string-map entry wins over provider STORAGE_CLASS.
    AZOverrides az1Ov = azOverrides.get(az1.getUuid());
    assertNotNull(az1Ov);
    assertNotNull(az1Ov.getPerProcess());
    PerProcessDetails az1Tserver = az1Ov.getPerProcess().get(ServerType.TSERVER);
    assertNotNull(az1Tserver);
    assertEquals("az1-tserver-special", az1Tserver.getDeviceInfo().storageClass);
    // az1 master: no master entry in azOverrides, so provider STORAGE_CLASS is used.
    PerProcessDetails az1Master = az1Ov.getPerProcess().get(ServerType.MASTER);
    assertNotNull(az1Master);
    assertEquals("provider-az1-sc", az1Master.getDeviceInfo().storageClass);

    // az2: not in azOverrides at all - both server types pick up the provider STORAGE_CLASS.
    AZOverrides az2Ov = azOverrides.get(az2.getUuid());
    assertNotNull(az2Ov);
    assertNotNull(az2Ov.getPerProcess());
    PerProcessDetails az2Tserver = az2Ov.getPerProcess().get(ServerType.TSERVER);
    assertNotNull(az2Tserver);
    assertEquals("provider-az2-sc", az2Tserver.getDeviceInfo().storageClass);
    PerProcessDetails az2Master = az2Ov.getPerProcess().get(ServerType.MASTER);
    assertNotNull(az2Master);
    assertEquals("provider-az2-sc", az2Master.getDeviceInfo().storageClass);
  }

  // ---------------------------------------------------------------------------------------------
  // Non-root-by-default detection, which gates the pg_data ownership reconcile on a rollback.
  // ---------------------------------------------------------------------------------------------

  @Test
  public void testIsNonRootDbByDefaultStableLine() {
    // The chart started defaulting the DB to a non-root user in 2026.1.2.
    assertTrue(KubernetesUtil.isNonRootDbByDefault("2026.1.2.0-b0"));
    assertTrue(KubernetesUtil.isNonRootDbByDefault("2026.1.2.1-b5"));
    assertTrue(KubernetesUtil.isNonRootDbByDefault("2026.2.0.0-b1"));
    // Everything below it runs the DB as root and has no reconcile of its own.
    assertFalse(KubernetesUtil.isNonRootDbByDefault("2026.1.1.0-b10"));
    assertFalse(KubernetesUtil.isNonRootDbByDefault("2026.1.0.0-b0"));
    assertFalse(KubernetesUtil.isNonRootDbByDefault("2025.2.5.1-b1"));
    assertFalse(KubernetesUtil.isNonRootDbByDefault("2024.2.3.0-b1"));
  }

  @Test
  public void testIsNonRootDbByDefaultPreviewLine() {
    assertTrue(KubernetesUtil.isNonRootDbByDefault("2.31.0.0-b0"));
    assertTrue(KubernetesUtil.isNonRootDbByDefault("2.31.1.0-b7"));
    assertFalse(KubernetesUtil.isNonRootDbByDefault("2.29.0.0-b603"));
  }

  @Test
  public void testGetPodHostnameReversesTheNodeName() {
    for (boolean isMultiAz : new boolean[] {false, true}) {
      for (boolean isReadCluster : new boolean[] {false, true}) {
        for (ServerType serverType : new ServerType[] {ServerType.MASTER, ServerType.TSERVER}) {
          for (int stsIndex : new int[] {0, 1}) {
            String helmFullName =
                KubernetesUtil.getHelmFullNameWithSuffix(
                    isMultiAz, "yb-admin-u1", "u1", "az-1", true, isReadCluster);
            String nodeName =
                KubernetesUtil.getKubernetesNodeName(
                        2, "az-1", serverType, isMultiAz, isReadCluster, stsIndex)
                    .nodeName;
            assertEquals(
                nodeName,
                KubernetesUtil.getPodName(
                    2,
                    "az-1",
                    serverType,
                    "yb-admin-u1",
                    isMultiAz,
                    true,
                    "u1",
                    isReadCluster,
                    stsIndex),
                KubernetesUtil.getPodHostname(nodeName, helmFullName));
          }
        }
      }
    }
  }

  private Map<String, Object> securityContextValues(
      Boolean podEnabled,
      Object podRunAsUser,
      Boolean containerEnabled,
      Object containerRunAsUser,
      Boolean ocpEnabled) {
    Map<String, Object> values = new HashMap<>();
    if (podEnabled != null) {
      Map<String, Object> pod = new HashMap<>();
      pod.put("enabled", podEnabled);
      pod.put("runAsUser", podRunAsUser);
      values.put("podSecurityContext", pod);
    }
    if (containerEnabled != null) {
      Map<String, Object> container = new HashMap<>();
      container.put("enabled", containerEnabled);
      container.put("runAsUser", containerRunAsUser);
      values.put("containerSecurityContext", container);
    }
    if (ocpEnabled != null) {
      values.put("ocpCompatibility", ImmutableMap.of("enabled", ocpEnabled));
    }
    return values;
  }

  @Test
  public void testGetEffectiveDbRunAsUserNonRootChartDefaults() {
    // 2026.1 defaults: pod level enabled, containers inherit 10001.
    assertEquals(
        Integer.valueOf(10001),
        KubernetesUtil.getEffectiveDbRunAsUser(
            securityContextValues(true, 10001, false, 10001, false)));
  }

  @Test
  public void testGetEffectiveDbRunAsUserRootChartDefaults() {
    // Pre-2026.1 defaults: nothing enabled, so the containers run as the image USER, which is root.
    assertEquals(
        Integer.valueOf(0),
        KubernetesUtil.getEffectiveDbRunAsUser(
            securityContextValues(false, 10001, null, null, false)));
  }

  @Test
  public void testGetEffectiveDbRunAsUserContainerContextWins() {
    // containerSecurityContext is applied per container and overrides the pod level one.
    assertEquals(
        Integer.valueOf(12345),
        KubernetesUtil.getEffectiveDbRunAsUser(
            securityContextValues(true, 10001, true, 12345, false)));
  }

  @Test
  public void testGetEffectiveDbRunAsUserOcpIsUnknown() {
    // OpenShift assigns a UID from the namespace range, so the pod level block is not rendered.
    assertNull(
        KubernetesUtil.getEffectiveDbRunAsUser(
            securityContextValues(true, 10001, null, null, true)));
    // containerSecurityContext is not gated on ocpCompatibility, so it still decides.
    assertEquals(
        Integer.valueOf(10001),
        KubernetesUtil.getEffectiveDbRunAsUser(
            securityContextValues(true, 10001, true, 10001, true)));
  }

  @Test
  public void testGetEffectiveDbRunAsUserAcceptsQuotedNumbers() {
    // A quoted number renders into the pod spec as a plain int, so the chart behaves the same way.
    assertEquals(
        Integer.valueOf(10001),
        KubernetesUtil.getEffectiveDbRunAsUser(
            securityContextValues(true, "10001", null, null, false)));
  }

  @Test
  public void testGetEffectiveDbRunAsUserIsNullOnlyWhenTrulyUnknowable() {
    assertNull(KubernetesUtil.getEffectiveDbRunAsUser(new HashMap<>()));
    assertNull(KubernetesUtil.getEffectiveDbRunAsUser(null));
  }

  @Test
  public void testGetEffectiveDbRunAsUserRejectsMalformedValues() {
    // Enabled but no usable runAsUser - the chart declares it required, so this is malformed input
    // rather than something to silently skip.
    assertThrows(
        IllegalStateException.class,
        () ->
            KubernetesUtil.getEffectiveDbRunAsUser(
                securityContextValues(true, null, null, null, false)));
    assertThrows(
        IllegalStateException.class,
        () ->
            KubernetesUtil.getEffectiveDbRunAsUser(
                securityContextValues(true, "not-a-uid", null, null, false)));
  }

  @Test
  public void testGetEffectiveDbRunAsUserRejectsNonBooleanEnabled() {
    // A quoted "false" is truthy to Go templates but false to Boolean.parseBoolean - coercing it
    // would make us disagree with what the chart actually deployed.
    Map<String, Object> values = new HashMap<>();
    Map<String, Object> pod = new HashMap<>();
    pod.put("enabled", "false");
    pod.put("runAsUser", 10001);
    values.put("podSecurityContext", pod);
    assertThrows(IllegalStateException.class, () -> KubernetesUtil.getEffectiveDbRunAsUser(values));
  }

  private RuntimeConfGetter confGetterWithSidecarKey(boolean enabled) {
    RuntimeConfGetter confGetter = mock(RuntimeConfGetter.class);
    when(confGetter.getConfForScope(
            any(Universe.class), eq(UniverseConfKeys.k8sNodeExporterEnabled)))
        .thenReturn(enabled);
    return confGetter;
  }

  @Test
  public void testIsNodeExporterSidecarEnabled() {
    Universe universe =
        ModelFactory.createUniverse("k8s-sidecar", customer.getId(), CloudType.kubernetes);
    RuntimeConfGetter keyOn = confGetterWithSidecarKey(true);
    assertTrue(KubernetesUtil.isNodeExporterSidecarEnabled("2026.2.0.0-b15", universe, keyOn));
    assertFalse(KubernetesUtil.isNodeExporterSidecarEnabled("2026.2.0.0-b14", universe, keyOn));
    assertTrue(KubernetesUtil.isNodeExporterSidecarEnabled("2026.2.1.0-b5", universe, keyOn));
    assertFalse(KubernetesUtil.isNodeExporterSidecarEnabled("2026.1.2.0-b100", universe, keyOn));
    assertTrue(KubernetesUtil.isNodeExporterSidecarEnabled("2.33.0.0-b58", universe, keyOn));
    assertFalse(KubernetesUtil.isNodeExporterSidecarEnabled("2.33.0.0-b57", universe, keyOn));
    assertFalse(KubernetesUtil.isNodeExporterSidecarEnabled("2.31.0.0-b700", universe, keyOn));
    // A later preview train passes the 2.33 gate from its first build.
    assertTrue(KubernetesUtil.isNodeExporterSidecarEnabled("2.35.0.0-b1", universe, keyOn));
    // A version that does not parse is treated as supported.
    assertTrue(KubernetesUtil.isNodeExporterSidecarEnabled("not-a-version", universe, keyOn));
    assertFalse(KubernetesUtil.isNodeExporterSidecarEnabled(null, universe, keyOn));
    assertFalse(
        KubernetesUtil.isNodeExporterSidecarEnabled(
            "2026.2.0.0-b15", universe, confGetterWithSidecarKey(false)));
  }

  @Test
  public void testIsNodeExporterSidecarEnabledReadsTheKeyForThatUniverse() {
    Universe universe =
        ModelFactory.createUniverse("k8s-sidecar-scope", customer.getId(), CloudType.kubernetes);
    Universe other =
        ModelFactory.createUniverse("k8s-sidecar-other", customer.getId(), CloudType.kubernetes);
    RuntimeConfGetter confGetter = mock(RuntimeConfGetter.class);
    when(confGetter.getConfForScope(eq(universe), eq(UniverseConfKeys.k8sNodeExporterEnabled)))
        .thenReturn(true);
    when(confGetter.getConfForScope(eq(other), eq(UniverseConfKeys.k8sNodeExporterEnabled)))
        .thenReturn(false);
    assertTrue(KubernetesUtil.isNodeExporterSidecarEnabled("2026.2.0.0-b15", universe, confGetter));
    assertFalse(KubernetesUtil.isNodeExporterSidecarEnabled("2026.2.0.0-b15", other, confGetter));
  }

  private RuntimeConfGetter confGetterWithTlsKeys(
      boolean sidecarKey, boolean tlsKey, boolean cloudEnabled) {
    RuntimeConfGetter confGetter = mock(RuntimeConfGetter.class);
    lenient()
        .when(
            confGetter.getConfForScope(
                any(Universe.class), eq(UniverseConfKeys.k8sNodeExporterEnabled)))
        .thenReturn(sidecarKey);
    lenient()
        .when(
            confGetter.getConfForScope(
                any(Universe.class), eq(UniverseConfKeys.nodeExporterTlsEnabled)))
        .thenReturn(tlsKey);
    lenient()
        .when(confGetter.getConfForScope(any(Customer.class), eq(CustomerConfKeys.cloudEnabled)))
        .thenReturn(cloudEnabled);
    return confGetter;
  }

  private Universe k8sUniverseWithNodeToNode(boolean nodeToNode) {
    Universe universe =
        ModelFactory.createUniverse(
            "k8s-tls-" + UUID.randomUUID(), customer.getId(), CloudType.kubernetes);
    return Universe.saveDetails(
        universe.getUniverseUUID(),
        u -> {
          UniverseDefinitionTaskParams details = u.getUniverseDetails();
          details.getPrimaryCluster().userIntent.enableNodeToNodeEncrypt = nodeToNode;
          u.setUniverseDetails(details);
        });
  }

  @Test
  public void testIsNodeExporterSidecarTlsEnabled() {
    Universe nodeToNode = k8sUniverseWithNodeToNode(true);
    RuntimeConfGetter allOn = confGetterWithTlsKeys(true, true, false);
    assertTrue(KubernetesUtil.isNodeExporterSidecarTlsEnabled("2026.2.0.0-b15", nodeToNode, allOn));
    assertFalse(
        KubernetesUtil.isNodeExporterSidecarTlsEnabled("2026.2.0.0-b14", nodeToNode, allOn));
    assertTrue(KubernetesUtil.isNodeExporterSidecarTlsEnabled("2.33.0.0-b58", nodeToNode, allOn));
    assertFalse(KubernetesUtil.isNodeExporterSidecarTlsEnabled("2.33.0.0-b57", nodeToNode, allOn));
    // Each term turns it off on its own.
    assertFalse(
        KubernetesUtil.isNodeExporterSidecarTlsEnabled(
            KubernetesUtil.MIN_VERSION_NODE_EXPORTER_SIDECAR_STABLE,
            nodeToNode,
            confGetterWithTlsKeys(false, true, false)));
    assertFalse(
        KubernetesUtil.isNodeExporterSidecarTlsEnabled(
            KubernetesUtil.MIN_VERSION_NODE_EXPORTER_SIDECAR_STABLE,
            nodeToNode,
            confGetterWithTlsKeys(true, false, false)));
    assertFalse(
        KubernetesUtil.isNodeExporterSidecarTlsEnabled(
            KubernetesUtil.MIN_VERSION_NODE_EXPORTER_SIDECAR_STABLE,
            nodeToNode,
            confGetterWithTlsKeys(true, true, true)));
    assertFalse(
        KubernetesUtil.isNodeExporterSidecarTlsEnabled(
            KubernetesUtil.MIN_VERSION_NODE_EXPORTER_SIDECAR_STABLE,
            k8sUniverseWithNodeToNode(false),
            allOn));
    assertFalse(KubernetesUtil.isNodeExporterSidecarTlsEnabled(null, nodeToNode, allOn));
  }

  // The universe form reads the recorded version and is false for a universe that isn't K8s.
  @Test
  public void testNodeExporterSidecarEnabledForRecordedVersion() {
    RuntimeConfGetter allOn = confGetterWithTlsKeys(true, true, false);
    Universe k8s = withVersionAndNodeToNode(k8sUniverseWithNodeToNode(true));
    Universe vm =
        withVersionAndNodeToNode(ModelFactory.createUniverse("vm-sidecar", customer.getId()));
    assertTrue(KubernetesUtil.isNodeExporterSidecarEnabled(k8s, allOn));
    assertFalse(KubernetesUtil.isNodeExporterSidecarEnabled(vm, allOn));
  }

  private Universe withVersionAndNodeToNode(Universe universe) {
    return Universe.saveDetails(
        universe.getUniverseUUID(),
        u -> {
          UniverseDefinitionTaskParams details = u.getUniverseDetails();
          details.getPrimaryCluster().userIntent.ybSoftwareVersion =
              KubernetesUtil.MIN_VERSION_NODE_EXPORTER_SIDECAR_STABLE;
          details.getPrimaryCluster().userIntent.enableNodeToNodeEncrypt = true;
          u.setUniverseDetails(details);
        });
  }

  @Test
  public void testGetHelmCommonLabelsMergesLikeHelmOverrides() {
    Pair<UniverseDefinitionTaskParams, List<AvailabilityZone>> pair =
        addClusterAndNodeDetailsK8s("2024.2.0.0-b2", false /* createRR */);
    List<AvailabilityZone> zones = pair.getSecond();
    CloudInfoInterface.setCloudProviderInfoFromConfig(
        zones.get(0),
        new HashMap<>(
            ImmutableMap.of("OVERRIDES", "commonLabels:\n  team: db\n  env: provider\n")));
    zones.get(0).save();
    UserIntent primaryIntent = pair.getFirst().getPrimaryCluster().userIntent;
    primaryIntent.universeOverrides = "commonLabels:\n  env: universe\n";
    primaryIntent.azOverrides =
        ImmutableMap.of(zones.get(1).getName(), "commonLabels:\n  tier: gold\n");

    String universeLabel = Util.sanitizeKubernetesNamespace(primaryIntent.universeName, 0);
    assertEquals(
        ImmutableMap.of(
            "yugabyte.io/universe-name",
            universeLabel,
            "app.kubernetes.io/part-of",
            universeLabel,
            "yugabyte.io/zone",
            zones.get(0).getCode(),
            "team",
            "db",
            "env",
            "universe"),
        KubernetesUtil.getHelmCommonLabels(
            primaryIntent, universeConfig(), zones.get(0).getUuid()));
    // Without LABEL_K8S_RESOURCES only the overrides' labels apply.
    assertEquals(
        ImmutableMap.of("env", "universe", "tier", "gold"),
        KubernetesUtil.getHelmCommonLabels(primaryIntent, new HashMap<>(), zones.get(1).getUuid()));
  }

  @Test
  public void testIsTserverReadinessProbeEnabled() {
    assertFalse(isTserverReadinessProbeEnabled(""));
    assertFalse(isTserverReadinessProbeEnabled("tserver:\n  readinessProbe: {}\n"));
    assertFalse(
        isTserverReadinessProbeEnabled("tserver:\n  readinessProbe:\n    enabled: false\n"));
    assertTrue(isTserverReadinessProbeEnabled("tserver:\n  readinessProbe:\n    enabled: true\n"));
    // The chart renders a custom probe whatever readinessProbe.enabled says.
    assertTrue(
        isTserverReadinessProbeEnabled(
            "tserver:\n  customReadinessProbe:\n    tcpSocket:\n      port: 9100\n"
                + "  readinessProbe:\n    enabled: false\n"));
    assertFalse(isTserverReadinessProbeEnabled("tserver:\n  customReadinessProbe: {}\n"));
    // The master probe does not count.
    assertFalse(isTserverReadinessProbeEnabled("master:\n  readinessProbe:\n    enabled: true\n"));
    // Helm's "if" decides: any non-empty string is true, so a quoted "false" renders the probe.
    assertTrue(
        isTserverReadinessProbeEnabled("tserver:\n  readinessProbe:\n    enabled: \"false\"\n"));
    assertFalse(isTserverReadinessProbeEnabled("tserver:\n  readinessProbe:\n    enabled: \"\"\n"));
    assertFalse(isTserverReadinessProbeEnabled("tserver:\n  readinessProbe:\n    enabled: 0\n"));
    assertTrue(isTserverReadinessProbeEnabled("tserver:\n  customReadinessProbe: \"x\"\n"));
  }

  private static boolean isTserverReadinessProbeEnabled(String helmValuesYaml) {
    return KubernetesUtil.isTserverReadinessProbeEnabled(
        HelmUtils.convertYamlToMap(helmValuesYaml));
  }

  @Test
  public void testGetFinalOverridesKeepsAZOverridesToTheirAZ() throws IOException {
    Pair<UniverseDefinitionTaskParams, List<AvailabilityZone>> pair =
        addClusterAndNodeDetailsK8s("2024.2.0.0-b2", false /* createRR */);
    List<AvailabilityZone> zones = pair.getSecond();
    Map<String, String> azOverrides = new HashMap<>();
    for (AvailabilityZone zone : zones) {
      azOverrides.put(zone.getName(), "commonLabels:\n  " + zone.getCode() + ": \"true\"\n");
    }
    Map<UUID, Map<String, Object>> finalOverrides =
        KubernetesUtil.getFinalOverrides(
            pair.getFirst().getPrimaryCluster(), "commonLabels:\n  env: prod\n", azOverrides);
    for (AvailabilityZone zone : zones) {
      assertEquals(
          ImmutableMap.of("env", "prod", zone.getCode(), "true"),
          finalOverrides.get(zone.getUuid()).get("commonLabels"));
    }
  }
}
