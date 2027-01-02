// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.metrics;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertTrue;

import com.fasterxml.jackson.databind.JsonNode;
import com.fasterxml.jackson.databind.node.ObjectNode;
import com.google.common.collect.ImmutableSet;
import com.yugabyte.yw.cloud.PublicCloudConstants.StorageType;
import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.commissioner.tasks.UniverseTaskBase.ServerType;
import com.yugabyte.yw.common.ApiUtils;
import com.yugabyte.yw.common.DeltaEvaluator;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.KubernetesUtil;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.NodeDetailsArrayComparator;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.kms.util.KeyProvider;
import com.yugabyte.yw.common.kms.util.hashicorpvault.HashicorpVaultConfigParams;
import com.yugabyte.yw.common.utils.Pair;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.models.AvailabilityZone;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.InstanceType;
import com.yugabyte.yw.models.InstanceType.BaselineDiskLimit;
import com.yugabyte.yw.models.InstanceType.InstanceTypeDetails;
import com.yugabyte.yw.models.KmsConfig;
import com.yugabyte.yw.models.KmsHistory;
import com.yugabyte.yw.models.KmsHistoryId;
import com.yugabyte.yw.models.Metric;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Region;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.DeviceInfo;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.PlatformMetrics;
import com.yugabyte.yw.models.helpers.StateTransitionDetails;
import java.util.Arrays;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.UUID;
import java.util.concurrent.TimeUnit;
import java.util.function.Function;
import java.util.function.Predicate;
import java.util.stream.Collectors;
import org.junit.Test;
import play.libs.Json;

public class UniverseMetricProviderTest extends FakeDBApplication {

  @Test
  public void testReadReplicaZonesGetThePrimaryOverrides() throws Exception {
    Customer customer = ModelFactory.testCustomer();
    Pair<ObjectNode, List<AvailabilityZone>> details =
        ModelFactory.addClusterAndNodeDetailsK8s(
            "2024.2.0.0-b2",
            true /* createRR */,
            customer,
            Json.toJson(new DeviceInfo()).deepCopy());
    UniverseDefinitionTaskParams params =
        Json.fromJson(details.getFirst(), UniverseDefinitionTaskParams.class);
    UserIntent primaryIntent = params.getPrimaryCluster().userIntent;
    primaryIntent.universeOverrides = "resource:\n  tserver:\n    requests:\n      cpu: 3\n";
    Universe universe = ModelFactory.createUniverse("rr-zones", customer.getId());
    universe = Universe.saveDetails(universe.getUniverseUUID(), u -> u.setUniverseDetails(params));

    Map<UUID, Map<String, Object>> overrides =
        UniverseMetricProvider.getFinalOverridesForAllZones(universe, primaryIntent);

    NodeDetails readReplicaTserver =
        params.nodeDetailsSet.stream()
            .filter(
                n ->
                    n.isTserver && n.placementUuid.equals(params.getReadOnlyClusters().get(0).uuid))
            .findFirst()
            .get();
    assertTrue(overrides.containsKey(readReplicaTserver.azUuid));
    assertEquals(
        3.0,
        KubernetesUtil.getCoreCountForUniverseForServer(
            params.getReadOnlyClusters().get(0).userIntent, overrides, readReplicaTserver),
        0);
  }

  @Test
  public void testMemoryRequestsAndLimitsFollowTheOverrides() throws Exception {
    Customer customer = ModelFactory.testCustomer();
    Pair<ObjectNode, List<AvailabilityZone>> details =
        ModelFactory.addClusterAndNodeDetailsK8s(
            "2024.2.0.0-b2",
            false /* createRR */,
            customer,
            Json.toJson(new DeviceInfo()).deepCopy());
    UniverseDefinitionTaskParams params =
        Json.fromJson(details.getFirst(), UniverseDefinitionTaskParams.class);
    UserIntent intent = params.getPrimaryCluster().userIntent;
    intent.universeOverrides =
        "resource:\n  tserver:\n    requests:\n      memory: 6Gi\n    limits:\n      memory: 8Gi\n";
    intent.masterK8SNodeResourceSpec = new UserIntent.K8SNodeResourceSpec();
    intent.masterK8SNodeResourceSpec.memoryGib = 2.0;
    Universe universe = ModelFactory.createUniverse("memory", customer.getId());
    universe = Universe.saveDetails(universe.getUniverseUUID(), u -> u.setUniverseDetails(params));
    Map<UUID, Map<String, Object>> overrides =
        UniverseMetricProvider.getFinalOverridesForAllZones(universe, intent);

    UUID azUuid = params.nodeDetailsSet.iterator().next().azUuid;
    NodeDetails tserver = new NodeDetails();
    tserver.isTserver = true;
    tserver.azUuid = azUuid;
    NodeDetails master = new NodeDetails();
    master.isMaster = true;
    master.isTserver = false;
    master.azUuid = azUuid;
    double gib = 1024 * 1024 * 1024;
    assertEquals(
        6 * gib,
        KubernetesUtil.getMemoryBytesForUniverseForServer(intent, overrides, tserver, false),
        0);
    assertEquals(
        8 * gib,
        KubernetesUtil.getMemoryBytesForUniverseForServer(intent, overrides, tserver, true),
        0);
    // Without an override, the pod spec's memory is both the request and the limit.
    assertEquals(
        2 * gib,
        KubernetesUtil.getMemoryBytesForUniverseForServer(intent, overrides, master, false),
        0);
    assertEquals(
        2 * gib,
        KubernetesUtil.getMemoryBytesForUniverseForServer(intent, overrides, master, true),
        0);
  }

  @Test
  public void testMountPointsAreTheOnesYbaGraphsFilterOn() {
    Customer customer = ModelFactory.testCustomer();
    Universe universe = ModelFactory.createUniverse("mounts", customer.getId());
    UniverseMetricProvider provider = app.injector().instanceOf(UniverseMetricProvider.class);

    List<Metric> metrics = provider.mountPointMetrics(customer, universe);

    // The data disks, and the provider's monitored mount roots, "/" by default.
    assertEquals(2, metrics.size());
    Metric data = metrics.get(0);
    assertEquals("ybp_universe_mount_point", data.getName());
    assertEquals("/mnt/d[0-9]+", data.getLabelValue("mountpoint"));
    assertEquals("data", data.getLabelValue("mount_type"));
    assertEquals(universe.getUniverseUUID().toString(), data.getLabelValue("universe_uuid"));
    assertEquals(1.0, data.getValue(), 0);
    Metric other = metrics.get(1);
    assertEquals("/", other.getLabelValue("mountpoint"));
    assertEquals("other", other.getLabelValue("mount_type"));
  }

  @Test
  public void testEncryptionKeyExpiryDaysWithConfigsListedWithoutAuthConfig() {
    UUID customerUuid = UUID.randomUUID();
    long expiryMillis = System.currentTimeMillis() + TimeUnit.DAYS.toMillis(10) + 60_000;
    KmsConfig vaultConfig =
        KmsConfig.createKMSConfig(
            customerUuid,
            KeyProvider.HASHICORP,
            Json.newObject()
                .put(HashicorpVaultConfigParams.HC_VAULT_TTL, 3600L)
                .put(HashicorpVaultConfigParams.HC_VAULT_TTL_EXPIRY, expiryMillis),
            "vault");
    KmsConfig awsConfig =
        KmsConfig.createKMSConfig(
            customerUuid, KeyProvider.AWS, Json.newObject().put("key", "value"), "aws");
    Map<UUID, KmsConfig> configMap =
        KmsConfig.listAllKMSConfigsWithoutAuthConfig().stream()
            .collect(Collectors.toMap(KmsConfig::getConfigUUID, Function.identity()));

    KmsHistory vaultKey =
        KmsHistory.createKmsHistory(
            vaultConfig.getConfigUUID(),
            UUID.randomUUID(),
            KmsHistoryId.TargetType.UNIVERSE_KEY,
            "vault-key-ref",
            "vault-db-key-id");
    KmsHistory awsKey =
        KmsHistory.createKmsHistory(
            awsConfig.getConfigUUID(),
            UUID.randomUUID(),
            KmsHistoryId.TargetType.UNIVERSE_KEY,
            "aws-key-ref",
            "aws-db-key-id");

    assertEquals(10.0, UniverseMetricProvider.getEncryptionKeyExpiryDays(vaultKey, configMap), 0);
    // Only HashiCorp keys expire.
    assertNull(UniverseMetricProvider.getEncryptionKeyExpiryDays(awsKey, configMap));
  }

  private static BaselineDiskLimit baseline(StorageType storageType, Double mbps, Integer iops) {
    BaselineDiskLimit limit = new BaselineDiskLimit();
    limit.storageType = storageType;
    limit.throughputMBps = mbps;
    limit.iops = iops;
    return limit;
  }

  private static void upsertInstanceType(
      Provider provider, String code, BaselineDiskLimit... limits) {
    InstanceTypeDetails details = new InstanceTypeDetails();
    details.baselineDiskLimits = limits.length == 0 ? null : Arrays.asList(limits);
    InstanceType.upsert(provider.getUuid(), code, 8, 32.0, details);
  }

  private static DeviceInfo deviceInfo(StorageType storageType) {
    DeviceInfo deviceInfo = ApiUtils.getDummyDeviceInfo(1, 100);
    deviceInfo.storageType = storageType;
    return deviceInfo;
  }

  private static Universe createUniverse(Customer customer, UserIntent userIntent) {
    userIntent.numNodes = 3;
    userIntent.replicationFactor = 3;
    Universe universe =
        ModelFactory.createUniverse("baseline-" + UUID.randomUUID(), customer.getId());
    return Universe.saveDetails(
        universe.getUniverseUUID(),
        ApiUtils.mockUniverseUpdater(
            userIntent, "host", false /* setMasters */, false /* updateInProgress */, null));
  }

  private static Map<String, Metric> baselineMetrics(
      Customer customer, Universe universe, NodeDetails node) {
    return new UniverseMetricProvider()
            .createBaselineDiskMetrics(
                customer, universe, node, null, Util.getProviderGetter(universe), new HashMap<>())
            .stream()
            .collect(Collectors.toMap(Metric::getName, Function.identity()));
  }

  private static NodeDetails anyNode(Universe universe, Predicate<NodeDetails> filter) {
    return universe.getUniverseDetails().nodeDetailsSet.stream().filter(filter).findFirst().get();
  }

  @Test
  public void testBaselineDiskMetricsAws() {
    Customer customer = ModelFactory.testCustomer();
    Provider provider = ModelFactory.awsProvider(customer);
    upsertInstanceType(provider, "m5.2xlarge", baseline(null, 287.5, 12000));
    Universe universe =
        createUniverse(
            customer,
            ApiUtils.getDummyUserIntent(deviceInfo(StorageType.GP3), provider, "m5.2xlarge"));

    Map<String, Metric> metrics = baselineMetrics(customer, universe, anyNode(universe, n -> true));

    Metric throughput =
        metrics.get(PlatformMetrics.UNIVERSE_NODE_DISK_BASELINE_THROUGHPUT.getMetricName());
    assertEquals(287_500_000.0, throughput.getValue(), 0);
    assertEquals(
        "m5.2xlarge", throughput.getLabelValue(UniverseMetricProvider.INSTANCE_TYPE_LABEL));
    Metric iops = metrics.get(PlatformMetrics.UNIVERSE_NODE_DISK_BASELINE_IOPS.getMetricName());
    assertEquals(12000.0, iops.getValue(), 0);
    assertEquals("m5.2xlarge", iops.getLabelValue(UniverseMetricProvider.INSTANCE_TYPE_LABEL));
  }

  @Test
  public void testBaselineDiskMetricsGcpUsesStorageTypeEntry() {
    Customer customer = ModelFactory.testCustomer();
    Provider provider = ModelFactory.gcpProvider(customer);
    upsertInstanceType(
        provider,
        "n4-standard-8",
        baseline(StorageType.Persistent, 240.0, 15000),
        baseline(StorageType.Hyperdisk_Balanced, 1200.0, 80000));
    Universe universe =
        createUniverse(
            customer,
            ApiUtils.getDummyUserIntent(
                deviceInfo(StorageType.Hyperdisk_Balanced), provider, "n4-standard-8"));

    Map<String, Metric> metrics = baselineMetrics(customer, universe, anyNode(universe, n -> true));

    assertEquals(
        1_200_000_000.0,
        metrics
            .get(PlatformMetrics.UNIVERSE_NODE_DISK_BASELINE_THROUGHPUT.getMetricName())
            .getValue(),
        0);
    assertEquals(
        80000.0,
        metrics.get(PlatformMetrics.UNIVERSE_NODE_DISK_BASELINE_IOPS.getMetricName()).getValue(),
        0);
  }

  @Test
  public void testBaselineDiskMetricsOnlyKnownValues() {
    Customer customer = ModelFactory.testCustomer();
    Provider provider = ModelFactory.azuProvider(customer);
    upsertInstanceType(provider, "Standard_D8s_v5", baseline(null, null, 12800));
    Universe universe =
        createUniverse(
            customer,
            ApiUtils.getDummyUserIntent(
                deviceInfo(StorageType.Premium_LRS), provider, "Standard_D8s_v5"));

    Map<String, Metric> metrics = baselineMetrics(customer, universe, anyNode(universe, n -> true));

    assertEquals(1, metrics.size());
    assertTrue(
        metrics.containsKey(PlatformMetrics.UNIVERSE_NODE_DISK_BASELINE_IOPS.getMetricName()));
  }

  @Test
  public void testBaselineDiskMetricsUnknownBaseline() {
    Customer customer = ModelFactory.testCustomer();
    Provider provider = ModelFactory.gcpProvider(customer);
    upsertInstanceType(provider, "n2-standard-8", baseline(StorageType.Persistent, 240.0, 15000));
    upsertInstanceType(provider, "e2-medium");
    Universe noStorageTypeEntry =
        createUniverse(
            customer,
            ApiUtils.getDummyUserIntent(
                deviceInfo(StorageType.Scratch), provider, "n2-standard-8"));
    assertTrue(
        baselineMetrics(customer, noStorageTypeEntry, anyNode(noStorageTypeEntry, n -> true))
            .isEmpty());

    Universe noLimits =
        createUniverse(
            customer,
            ApiUtils.getDummyUserIntent(deviceInfo(StorageType.Persistent), provider, "e2-medium"));
    assertTrue(baselineMetrics(customer, noLimits, anyNode(noLimits, n -> true)).isEmpty());
  }

  @Test
  public void testBaselineDiskMetricsSkippedForAwsInstanceStore() {
    Customer customer = ModelFactory.testCustomer();
    Provider provider = ModelFactory.awsProvider(customer);
    // The no-storage-type entry is the EBS-optimized baseline, which doesn't limit local NVMe.
    upsertInstanceType(provider, "i3.2xlarge", baseline(null, 212.5, 12000));
    upsertInstanceType(provider, "m5d.2xlarge", baseline(null, 287.5, 12000));
    Universe instanceStore =
        createUniverse(
            customer, ApiUtils.getDummyUserIntent(deviceInfo(null), provider, "i3.2xlarge"));
    assertTrue(
        baselineMetrics(customer, instanceStore, anyNode(instanceStore, n -> true)).isEmpty());

    // An instance type with local disks that runs on EBS still gets the EBS baseline.
    Universe ebs =
        createUniverse(
            customer,
            ApiUtils.getDummyUserIntent(deviceInfo(StorageType.GP3), provider, "m5d.2xlarge"));
    assertEquals(2, baselineMetrics(customer, ebs, anyNode(ebs, n -> true)).size());
  }

  @Test
  public void testBaselineDiskMetricsForNodeAddedByEditUseTheTargetIntent() {
    Customer customer = ModelFactory.testCustomer();
    Provider stored = ModelFactory.awsProvider(customer);
    Provider added = ModelFactory.newProvider(customer, CloudType.aws, "aws-added");
    upsertInstanceType(stored, "m5.2xlarge", baseline(null, 287.5, 12000));
    upsertInstanceType(added, "m5.2xlarge", baseline(null, 287.5, 12000));
    upsertInstanceType(added, "i3.2xlarge", baseline(null, 212.5, 12000));
    Region addedRegion = Region.create(added, "us-west-2", "us-west-2", "yb-image");
    AvailabilityZone addedZone =
        AvailabilityZone.createOrThrow(addedRegion, "us-west-2a", "us-west-2a", "subnet-1");
    Universe universe =
        createUniverse(
            customer,
            ApiUtils.getDummyUserIntent(deviceInfo(StorageType.GP3), stored, "m5.2xlarge"));

    // An edit moves the cluster to instance-store nodes in another AWS provider. Until it
    // finishes, the stored intent still describes the old nodes.
    UniverseDefinitionTaskParams before = universe.getUniverseDetails();
    UniverseDefinitionTaskParams target =
        Json.fromJson(Json.toJson(before), UniverseDefinitionTaskParams.class);
    UserIntent targetIntent = target.getPrimaryCluster().userIntent;
    targetIntent.provider = added.getUuid().toString();
    targetIntent.instanceType = "i3.2xlarge";
    targetIntent.deviceInfo = deviceInfo(null);
    JsonNode delta =
        DeltaEvaluator.buildDeltaJsonTree(before, target, new NodeDetailsArrayComparator());
    universe =
        Universe.saveDetails(
            universe.getUniverseUUID(),
            u -> u.setStateTransitionDetails(new StateTransitionDetails(true, delta)));
    NodeDetails addedNode = anyNode(universe, n -> true);
    addedNode.azUuid = addedZone.getUuid();

    // The node is i3.2xlarge on instance store, so it gets no EBS baseline.
    assertTrue(baselineMetrics(customer, universe, addedNode).isEmpty());
  }

  @Test
  public void testBaselineDiskMetricsSkipsNonPositiveValues() {
    Customer customer = ModelFactory.testCustomer();
    Provider provider = ModelFactory.awsProvider(customer);
    upsertInstanceType(provider, "m5.2xlarge", baseline(null, 0.0, -1));
    Universe universe =
        createUniverse(
            customer,
            ApiUtils.getDummyUserIntent(deviceInfo(StorageType.GP3), provider, "m5.2xlarge"));

    assertTrue(baselineMetrics(customer, universe, anyNode(universe, n -> true)).isEmpty());
  }

  @Test
  public void testBaselineDiskMetricsDedicatedMasterUsesMasterInstanceType() {
    Customer customer = ModelFactory.testCustomer();
    Provider provider = ModelFactory.awsProvider(customer);
    upsertInstanceType(provider, "m5.2xlarge", baseline(null, 287.5, 12000));
    upsertInstanceType(provider, "c5.large", baseline(null, 81.25, 4000));
    UserIntent userIntent =
        ApiUtils.getDummyUserIntent(deviceInfo(StorageType.GP3), provider, "m5.2xlarge");
    userIntent.dedicatedNodes = true;
    userIntent.masterInstanceType = "c5.large";
    userIntent.masterDeviceInfo = deviceInfo(StorageType.GP3);
    Universe universe = createUniverse(customer, userIntent);

    Map<String, Metric> master =
        baselineMetrics(
            customer, universe, anyNode(universe, n -> n.dedicatedTo == ServerType.MASTER));
    Map<String, Metric> tserver =
        baselineMetrics(
            customer, universe, anyNode(universe, n -> n.dedicatedTo == ServerType.TSERVER));

    String iops = PlatformMetrics.UNIVERSE_NODE_DISK_BASELINE_IOPS.getMetricName();
    assertEquals(4000.0, master.get(iops).getValue(), 0);
    assertEquals(
        "c5.large", master.get(iops).getLabelValue(UniverseMetricProvider.INSTANCE_TYPE_LABEL));
    assertEquals(12000.0, tserver.get(iops).getValue(), 0);
  }

  @Test
  public void testBaselineDiskMetricsSkippedForKubernetes() throws Exception {
    Customer customer = ModelFactory.testCustomer();
    Pair<ObjectNode, List<AvailabilityZone>> details =
        ModelFactory.addClusterAndNodeDetailsK8s(
            "2024.2.0.0-b2",
            false /* createRR */,
            customer,
            Json.toJson(new DeviceInfo()).deepCopy());
    UniverseDefinitionTaskParams params =
        Json.fromJson(details.getFirst(), UniverseDefinitionTaskParams.class);
    Provider provider =
        Provider.getOrBadRequest(UUID.fromString(params.getPrimaryCluster().userIntent.provider));
    upsertInstanceType(
        provider, params.getPrimaryCluster().userIntent.instanceType, baseline(null, 100.0, 1000));
    Universe universe = ModelFactory.createUniverse("k8s-baseline", customer.getId());
    Universe.saveDetails(universe.getUniverseUUID(), u -> u.setUniverseDetails(params));

    Set<String> baselineNames =
        ImmutableSet.of(
            PlatformMetrics.UNIVERSE_NODE_DISK_BASELINE_THROUGHPUT.getMetricName(),
            PlatformMetrics.UNIVERSE_NODE_DISK_BASELINE_IOPS.getMetricName());
    List<Metric> metrics =
        app.injector().instanceOf(UniverseMetricProvider.class).getMetricGroups().stream()
            .flatMap(group -> group.getMetrics().stream())
            .collect(Collectors.toList());
    assertFalse(metrics.isEmpty());
    assertTrue(metrics.stream().noneMatch(metric -> baselineNames.contains(metric.getName())));
  }
}
