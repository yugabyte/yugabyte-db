// Copyright (c) YugaByte, Inc.

package com.yugabyte.yw.common;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNotEquals;
import static org.junit.Assert.assertNotNull;
import static org.junit.Assert.assertNotSame;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;
import static org.junit.Assert.fail;
import static org.mockito.Mockito.when;
import static play.mvc.Http.Status.BAD_REQUEST;

import com.yugabyte.yw.cloud.PublicCloudConstants;
import com.yugabyte.yw.commissioner.Common;
import com.yugabyte.yw.commissioner.tasks.UniverseTaskBase.ServerType;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.forms.HierarchicalNodesSpec;
import com.yugabyte.yw.forms.HierarchicalNodesSpec.AzNodesSpec;
import com.yugabyte.yw.forms.HierarchicalNodesSpec.RegionNodesSpec;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.models.AvailabilityZone;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Region;
import com.yugabyte.yw.models.helpers.CloudVolumeEncryption;
import com.yugabyte.yw.models.helpers.DeviceInfo;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.PlacementInfo;
import com.yugabyte.yw.models.helpers.ProxyConfig;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.UUID;
import org.junit.Before;
import org.junit.Test;
import org.mockito.Mockito;

public class ProviderSpecificationTest extends FakeDBApplication {

  private Customer customer;
  private Provider provider;
  private UUID imageBundleUUID = UUID.randomUUID();
  private Map<String, String> tags = Map.of("a", "b");
  private DeviceInfo deviceInfo;
  private ProxyConfig proxyConfig;

  @Before
  public void init() {
    customer = ModelFactory.testCustomer();
    provider = ModelFactory.newProvider(customer, Common.CloudType.gcp);

    deviceInfo = new DeviceInfo();
    deviceInfo.storageType = PublicCloudConstants.StorageType.GP2;
    deviceInfo.diskIops = 1000;
    deviceInfo.numVolumes = 3;
    deviceInfo.throughput = 5;
    deviceInfo.volumeSize = 1500;

    proxyConfig = new ProxyConfig();
    proxyConfig.setHttpsProxy("https proxy");
  }

  @Test
  public void testSingleProviderSpec() {
    Region region = Region.create(provider, "default-region", "Default Region", "yb-image");
    AvailabilityZone az =
        AvailabilityZone.createOrThrow(region, "default-az", "Default AZ", "subnet");

    UniverseDefinitionTaskParams.UserIntent userIntent =
        new UniverseDefinitionTaskParams.UserIntent();
    UniverseDefinitionTaskParams.ProviderSpecification providerSpecification =
        new UniverseDefinitionTaskParams.ProviderSpecification();
    providerSpecification.setProviderUUID(provider.getUuid());
    providerSpecification.setProviderType(Common.CloudType.gcp);
    providerSpecification.setInstanceTags(tags);
    providerSpecification.setImageBundleUUID(imageBundleUUID);
    providerSpecification.setHelmOverrides("Helm overrides");
    providerSpecification.setAccessKeyCode("accessKey");
    providerSpecification.setAwsInstanceProfile("aws profile");

    providerSpecification.setNodesSpecs(
        HierarchicalNodesSpec.RootNodesSpec.builder()
            .tserverSpecification(
                HierarchicalNodesSpec.NodeSpec.builder()
                    .backupProxyConfig(proxyConfig)
                    .instanceType("tserverType")
                    .cgroupSize(10)
                    .deviceInfo(deviceInfo)
                    .build())
            .build());

    userIntent.providerSpecifications = Collections.singletonList(providerSpecification);

    NodeDetails nodeDetails = new NodeDetails();
    nodeDetails.azUuid = az.getUuid();

    assertEquals(Set.of(provider.getUuid()), userIntent.getAllProviderUUIDs());
    assertEquals(Arrays.asList(Common.CloudType.gcp), userIntent.getAllCloudTypes());
    assertEquals(providerSpecification, userIntent.getProviderSpecification(provider.getUuid()));
    assertEquals(List.of(imageBundleUUID), userIntent.getAllImageBundles());
    assertEquals(imageBundleUUID, userIntent.getImageBundleUUIDForProvider(provider.getUuid()));
    assertEquals("accessKey", userIntent.getAccessKeyCodeForProvider(provider.getUuid()));
    assertEquals(10, userIntent.getCGroupSize(nodeDetails).intValue());
    assertEquals("tserverType", userIntent.getInstanceTypeForNode(nodeDetails));
    assertEquals(deviceInfo, userIntent.evaluateDeviceInfoForNode(nodeDetails));
    assertEquals(proxyConfig, userIntent.getProxyConfig(nodeDetails.azUuid));
  }

  @Test
  public void testRegionLevelInstanceTypeOverride() {
    Region r1 = Region.create(provider, "r1", "Region 1", "yb-image");
    Region r2 = Region.create(provider, "r2", "Region 2", "yb-image");
    AvailabilityZone r1Az =
        AvailabilityZone.createOrThrow(r1, "r1z1", "Region 1 AZ 1", "subnet-r1z1");
    AvailabilityZone r2Az =
        AvailabilityZone.createOrThrow(r2, "r2z1", "Region 2 AZ 1", "subnet-r2z1");

    UniverseDefinitionTaskParams.ProviderSpecification providerSpecification =
        new UniverseDefinitionTaskParams.ProviderSpecification();
    providerSpecification.setProviderUUID(provider.getUuid());
    providerSpecification.setNodesSpecs(
        HierarchicalNodesSpec.RootNodesSpec.builder()
            .tserverSpecification(
                HierarchicalNodesSpec.NodeSpec.builder().instanceType("default-type").build())
            .build()
            .addRegion(
                RegionNodesSpec.builder()
                    .regionCode("r1")
                    .tserverSpecification(
                        HierarchicalNodesSpec.NodeSpec.builder()
                            .instanceType("region-r1-type")
                            .build())
                    .build()));

    UniverseDefinitionTaskParams.UserIntent userIntent =
        new UniverseDefinitionTaskParams.UserIntent();
    userIntent.providerSpecifications = Collections.singletonList(providerSpecification);

    NodeDetails r1Node = new NodeDetails();
    r1Node.azUuid = r1Az.getUuid();
    NodeDetails r2Node = new NodeDetails();
    r2Node.azUuid = r2Az.getUuid();

    assertEquals("region-r1-type", userIntent.getInstanceTypeForNode(r1Node));
    assertEquals("default-type", userIntent.getInstanceTypeForNode(r2Node));
  }

  @Test
  public void testAzLevelInstanceTypeOverride() {
    Region r1 = Region.create(provider, "r1", "Region 1", "yb-image");
    AvailabilityZone r1z1 =
        AvailabilityZone.createOrThrow(r1, "r1z1", "Region 1 AZ 1", "subnet-r1z1");

    Region r2 = Region.create(provider, "r2", "Region 2", "yb-image");
    AvailabilityZone r2z1 =
        AvailabilityZone.createOrThrow(r2, "r2z1", "Region 2 AZ 1", "subnet-r2z1");
    AvailabilityZone r2z2 =
        AvailabilityZone.createOrThrow(r2, "r2z2", "Region 2 AZ 2", "subnet-r2z2");

    UniverseDefinitionTaskParams.ProviderSpecification providerSpecification =
        new UniverseDefinitionTaskParams.ProviderSpecification();
    providerSpecification.setProviderUUID(provider.getUuid());
    providerSpecification.setNodesSpecs(
        HierarchicalNodesSpec.RootNodesSpec.builder()
            .tserverSpecification(
                HierarchicalNodesSpec.NodeSpec.builder().instanceType("default-type").build())
            .build()
            .addRegion(
                RegionNodesSpec.builder()
                    .regionCode("r2")
                    .tserverSpecification(
                        HierarchicalNodesSpec.NodeSpec.builder().instanceType("az-r2-type").build())
                    .build()
                    .addZone(
                        AzNodesSpec.builder()
                            .azCode("r2z2")
                            .tserverSpecification(
                                HierarchicalNodesSpec.NodeSpec.builder()
                                    .instanceType("az-r2z2-type")
                                    .build())
                            .build())));

    UniverseDefinitionTaskParams.UserIntent userIntent =
        new UniverseDefinitionTaskParams.UserIntent();
    userIntent.providerSpecifications = Collections.singletonList(providerSpecification);

    NodeDetails r1Node = new NodeDetails();
    r1Node.azUuid = r1z1.getUuid();

    NodeDetails r2z1Node = new NodeDetails();
    r2z1Node.azUuid = r2z1.getUuid();
    NodeDetails r2z2Node = new NodeDetails();
    r2z2Node.azUuid = r2z2.getUuid();

    assertEquals("default-type", userIntent.getInstanceTypeForNode(r1Node));
    assertEquals("az-r2-type", userIntent.getInstanceTypeForNode(r2z1Node));
    assertEquals("az-r2z2-type", userIntent.getInstanceTypeForNode(r2z2Node));
  }

  @Test
  public void testMulticloudDeviceInfoKeepsCloudVolumeEncryption() {
    Provider awsProvider = ModelFactory.awsProvider(customer);
    Region region = Region.create(awsProvider, "us-west-2", "US West 2", "yb-image");
    AvailabilityZone az1 = AvailabilityZone.createOrThrow(region, "az1", "AZ 1", "subnet-1");
    AvailabilityZone az2 = AvailabilityZone.createOrThrow(region, "az2", "AZ 2", "subnet-2");

    UUID kmsConfigUUID = UUID.randomUUID();
    UniverseDefinitionTaskParams.UserIntent userIntent =
        multicloudIntentWithVolumeEncryption(awsProvider, kmsConfigUUID);
    DeviceInfo azOverride = new DeviceInfo();
    azOverride.volumeSize = 2000;
    userIntent
        .providerSpecifications
        .get(0)
        .getNodesSpecs()
        .addRegion(
            RegionNodesSpec.builder()
                .regionCode("us-west-2")
                .build()
                .addZone(
                    AzNodesSpec.builder()
                        .azCode("az2")
                        .tserverSpecification(
                            HierarchicalNodesSpec.NodeSpec.builder().deviceInfo(azOverride).build())
                        .build()));

    for (AvailabilityZone az : List.of(az1, az2)) {
      NodeDetails node = new NodeDetails();
      node.azUuid = az.getUuid();
      CloudVolumeEncryption encryption =
          userIntent.evaluateDeviceInfoForNode(node).cloudVolumeEncryption;
      assertNotNull("cloudVolumeEncryption dropped for " + az.getCode(), encryption);
      assertTrue(encryption.enableVolumeEncryption);
      assertEquals(kmsConfigUUID, encryption.kmsConfigUUID);
    }
  }

  @Test
  public void testMulticloudValidateRejectsVolumeEncryptionWhenNotAllowed() {
    // yb.universe.allow_cloud_volume_encryption defaults to false.
    Provider awsProvider = ModelFactory.awsProvider(customer);
    Region region = Region.create(awsProvider, "us-west-2", "US West 2", "yb-image");
    AvailabilityZone az = AvailabilityZone.createOrThrow(region, "az1", "AZ 1", "subnet-1");

    UniverseDefinitionTaskParams.UserIntent userIntent =
        multicloudIntentWithVolumeEncryption(awsProvider, UUID.randomUUID());
    userIntent.enableYSQL = true;
    UniverseDefinitionTaskParams.Cluster cluster =
        new UniverseDefinitionTaskParams.Cluster(
            UniverseDefinitionTaskParams.ClusterType.PRIMARY, userIntent);
    cluster.placementInfo = new PlacementInfo();
    PlacementInfoUtil.addPlacementZone(az.getUuid(), cluster.placementInfo);

    NodeDetails node = new NodeDetails();
    node.azUuid = az.getUuid();
    node.placementUuid = cluster.uuid;

    PlatformServiceException e =
        assertThrows(
            PlatformServiceException.class,
            () -> cluster.validate(false, false, false, false, Set.of(node)));
    assertEquals(BAD_REQUEST, e.getHttpStatus());
    assertTrue(
        e.getMessage(), e.getMessage().contains("yb.universe.allow_cloud_volume_encryption"));
  }

  @Test
  public void testMulticloudAzOverrideWithOnlyCloudVolumeEncryption() {
    Provider awsProvider = ModelFactory.awsProvider(customer);
    Region region = Region.create(awsProvider, "us-west-2", "US West 2", "yb-image");
    AvailabilityZone az1 = AvailabilityZone.createOrThrow(region, "az1", "AZ 1", "subnet-1");
    AvailabilityZone az2 = AvailabilityZone.createOrThrow(region, "az2", "AZ 2", "subnet-2");

    UUID kmsConfigUUID = UUID.randomUUID();
    UniverseDefinitionTaskParams.UserIntent userIntent =
        multicloudIntentWithVolumeEncryption(awsProvider, kmsConfigUUID);
    HierarchicalNodesSpec.RootNodesSpec rootSpec =
        userIntent.providerSpecifications.get(0).getNodesSpecs();
    rootSpec.getTserverSpecification().getDeviceInfo().cloudVolumeEncryption = null;
    DeviceInfo azOverride = new DeviceInfo();
    azOverride.cloudVolumeEncryption = volumeEncryption(true, kmsConfigUUID);
    rootSpec.addRegion(
        RegionNodesSpec.builder()
            .regionCode("us-west-2")
            .build()
            .addZone(
                AzNodesSpec.builder()
                    .azCode("az2")
                    .tserverSpecification(
                        HierarchicalNodesSpec.NodeSpec.builder().deviceInfo(azOverride).build())
                    .build()));

    NodeDetails node1 = new NodeDetails();
    node1.azUuid = az1.getUuid();
    assertNull(userIntent.evaluateDeviceInfoForNode(node1).cloudVolumeEncryption);

    NodeDetails node2 = new NodeDetails();
    node2.azUuid = az2.getUuid();
    DeviceInfo az2DeviceInfo = userIntent.evaluateDeviceInfoForNode(node2);
    assertEquals(volumeEncryption(true, kmsConfigUUID), az2DeviceInfo.cloudVolumeEncryption);
    assertEquals(Integer.valueOf(100), az2DeviceInfo.volumeSize);
  }

  @Test
  public void testDeviceInfoAllNullConsidersCloudVolumeEncryption() {
    DeviceInfo info = new DeviceInfo();
    assertTrue(info.allNull());
    info.cloudVolumeEncryption = volumeEncryption(true, UUID.randomUUID());
    assertFalse(info.allNull());
  }

  @Test
  public void testDeviceInfoMergeCopiesCloudVolumeEncryption() {
    UUID kmsConfigUUID = UUID.randomUUID();
    DeviceInfo target = new DeviceInfo();
    target.cloudVolumeEncryption = volumeEncryption(true, kmsConfigUUID);

    // An override without encryption settings keeps the target's.
    target.mergeDeviceInfo(new DeviceInfo());
    assertEquals(volumeEncryption(true, kmsConfigUUID), target.cloudVolumeEncryption);

    UUID otherKmsConfigUUID = UUID.randomUUID();
    DeviceInfo other = new DeviceInfo();
    other.cloudVolumeEncryption = volumeEncryption(true, otherKmsConfigUUID);
    target.mergeDeviceInfo(other);
    assertEquals(volumeEncryption(true, otherKmsConfigUUID), target.cloudVolumeEncryption);
    assertNotSame(other.cloudVolumeEncryption, target.cloudVolumeEncryption);
  }

  @Test
  public void testDeviceInfoUnsetFieldsClearsCloudVolumeEncryption() {
    DeviceInfo info = new DeviceInfo();
    info.cloudVolumeEncryption = volumeEncryption(true, UUID.randomUUID());

    info.unsetFields(new DeviceInfo());
    assertNotNull(info.cloudVolumeEncryption);

    DeviceInfo base = new DeviceInfo();
    base.cloudVolumeEncryption = volumeEncryption(true, UUID.randomUUID());
    info.unsetFields(base);
    assertNull(info.cloudVolumeEncryption);
  }

  @Test
  public void testDeviceInfoEqualsComparesCloudVolumeEncryption() {
    UUID kmsConfigUUID = UUID.randomUUID();
    DeviceInfo enabled = deviceInfo.clone();
    enabled.cloudVolumeEncryption = volumeEncryption(true, kmsConfigUUID);
    DeviceInfo sameEnabled = deviceInfo.clone();
    sameEnabled.cloudVolumeEncryption = volumeEncryption(true, kmsConfigUUID);
    assertEquals(enabled, sameEnabled);
    assertEquals(enabled.hashCode(), sameEnabled.hashCode());

    DeviceInfo otherKms = deviceInfo.clone();
    otherKms.cloudVolumeEncryption = volumeEncryption(true, UUID.randomUUID());
    assertNotEquals(enabled, otherKms);

    DeviceInfo none = deviceInfo.clone();
    assertNotEquals(enabled, none);
    assertNotEquals(none, enabled);

    // Disabled encryption is the same as no encryption settings, whatever the KMS config.
    for (UUID kms : Arrays.asList(null, kmsConfigUUID)) {
      DeviceInfo disabled = deviceInfo.clone();
      disabled.cloudVolumeEncryption = volumeEncryption(false, kms);
      assertEquals(none, disabled);
      assertEquals(disabled, none);
      assertEquals(none.hashCode(), disabled.hashCode());
      assertNotEquals(enabled, disabled);
    }
  }

  private static CloudVolumeEncryption volumeEncryption(boolean enabled, UUID kmsConfigUUID) {
    CloudVolumeEncryption encryption = new CloudVolumeEncryption();
    encryption.enableVolumeEncryption = enabled;
    encryption.kmsConfigUUID = kmsConfigUUID;
    return encryption;
  }

  private UniverseDefinitionTaskParams.UserIntent multicloudIntentWithVolumeEncryption(
      Provider awsProvider, UUID kmsConfigUUID) {
    DeviceInfo encryptedDeviceInfo = new DeviceInfo();
    encryptedDeviceInfo.storageType = PublicCloudConstants.StorageType.GP2;
    encryptedDeviceInfo.numVolumes = 1;
    encryptedDeviceInfo.volumeSize = 100;
    encryptedDeviceInfo.cloudVolumeEncryption = new CloudVolumeEncryption();
    encryptedDeviceInfo.cloudVolumeEncryption.enableVolumeEncryption = true;
    encryptedDeviceInfo.cloudVolumeEncryption.kmsConfigUUID = kmsConfigUUID;

    UniverseDefinitionTaskParams.ProviderSpecification providerSpecification =
        new UniverseDefinitionTaskParams.ProviderSpecification();
    providerSpecification.setProviderUUID(awsProvider.getUuid());
    providerSpecification.setProviderType(Common.CloudType.aws);
    providerSpecification.setNodesSpecs(
        HierarchicalNodesSpec.RootNodesSpec.builder()
            .tserverSpecification(
                HierarchicalNodesSpec.NodeSpec.builder()
                    .instanceType("c5.large")
                    .deviceInfo(encryptedDeviceInfo)
                    .build())
            .build());

    UniverseDefinitionTaskParams.UserIntent userIntent =
        new UniverseDefinitionTaskParams.UserIntent();
    userIntent.providerSpecifications = new ArrayList<>(List.of(providerSpecification));
    return userIntent;
  }

  private UniverseDefinitionTaskParams.ProviderSpecification specWithTserverSettings() {
    UniverseDefinitionTaskParams.ProviderSpecification spec =
        new UniverseDefinitionTaskParams.ProviderSpecification();
    spec.setProviderUUID(provider.getUuid());
    spec.setProviderType(Common.CloudType.gcp);
    spec.setNodesSpecs(
        HierarchicalNodesSpec.RootNodesSpec.builder()
            .tserverSpecification(
                HierarchicalNodesSpec.NodeSpec.builder()
                    .instanceType("tserverType")
                    .deviceInfo(new DeviceInfo())
                    .build())
            .build());
    return spec;
  }

  @Test
  public void testValidateRejectsRegionAndAzMasterSpecsWhenNotDedicated() {
    String error =
        "nodesSpecs.regionNodesSpecs cannot have a masterSpecification for non-dedicated masters"
            + " mode";

    UniverseDefinitionTaskParams.ProviderSpecification regionSpec = specWithTserverSettings();
    HierarchicalNodesSpec.RegionNodesSpec region =
        regionSpec.getNodesSpecs().getOrCreateDescendant("region");
    // An empty master spec is not a setting.
    region.getOrCreateMasterSpec();
    regionSpec.validate(false, false);
    region.getOrCreateMasterSpec().setCgroupSize(1024);
    expectValidationError(false, regionSpec, false, error);
    expectValidationError(false, regionSpec, true, error);

    UniverseDefinitionTaskParams.ProviderSpecification azSpec = specWithTserverSettings();
    azSpec
        .getNodesSpecs()
        .getOrCreateDescendant("region")
        .getOrCreateDescendant("az")
        .getOrCreateMasterSpec()
        .setInstanceType("masterType");
    expectValidationError(false, azSpec, false, error);

    HierarchicalNodesSpec.NodeSpec rootMaster = azSpec.getNodesSpecs().getOrCreateMasterSpec();
    rootMaster.setInstanceType("masterType");
    rootMaster.setDeviceInfo(new DeviceInfo());
    azSpec.validate(true, false);
  }

  @Test
  public void testConvertOldSchemaDropsAzMasterOverridesWhenNotDedicated() {
    Region region = Region.create(provider, "default-region", "Default Region", "yb-image");
    AvailabilityZone az = AvailabilityZone.createOrThrow(region, "az-1", "AZ 1", "subnet-1");
    UniverseDefinitionTaskParams.UserIntent userIntent =
        new UniverseDefinitionTaskParams.UserIntent();
    userIntent.provider = provider.getUuid().toString();
    userIntent.providerType = provider.getCloudCode();
    userIntent.instanceType = "tserverType";
    userIntent.deviceInfo = new DeviceInfo();
    UniverseDefinitionTaskParams.AZOverrides azOverrides =
        new UniverseDefinitionTaskParams.AZOverrides();
    azOverrides.setInstanceType("azTserverType");
    azOverrides.updatePerProcess(ServerType.MASTER, ppd -> ppd.setInstanceType("azMasterType"));
    UniverseDefinitionTaskParams.UserIntentOverrides overrides =
        new UniverseDefinitionTaskParams.UserIntentOverrides();
    overrides.setAzOverrides(new HashMap<>(Map.of(az.getUuid(), azOverrides)));
    userIntent.setUserIntentOverrides(overrides);
    RuntimeConfGetter confGetter = Mockito.mock(RuntimeConfGetter.class);
    when(confGetter.getGlobalConf(GlobalConfKeys.multicloudEnabled)).thenReturn(true);

    Util.convertOldSchemaToProviderSpecification(confGetter, userIntent);

    UniverseDefinitionTaskParams.ProviderSpecification spec =
        userIntent.getProviderSpecification(provider.getUuid());
    spec.validate(false, false);
    assertEquals("azTserverType", userIntent.getInstanceType(az.getUuid()));
  }

  @Test
  public void testConvertOldSchemaDropsRootMasterOverrideWhenNotDedicated() {
    UniverseDefinitionTaskParams.ProviderSpecification spec =
        convertWithRootMasterOverride(false /* dedicatedNodes */, null /* masterInstanceType */);

    spec.validate(false, false);
    assertEquals("tserverType", spec.getNodesSpecs().getTserverSpecification().getInstanceType());
  }

  @Test
  public void testConvertOldSchemaKeepsRootMasterOverrideWhenDedicated() {
    UniverseDefinitionTaskParams.ProviderSpecification spec =
        convertWithRootMasterOverride(true /* dedicatedNodes */, "masterType");

    spec.validate(true, false);
    assertEquals(
        "overrideMasterType", spec.getNodesSpecs().getMasterSpecification().getInstanceType());
  }

  @Test
  public void testConvertOldSchemaKeepsFlatMasterFieldsRejectedWhenNotDedicated() {
    expectValidationError(
        convertWithRootMasterOverride(false /* dedicatedNodes */, "masterType"),
        false,
        "nodesSpecs.masterSpecification cannot be set for non-dedicated masters mode");
  }

  private UniverseDefinitionTaskParams.ProviderSpecification convertWithRootMasterOverride(
      boolean dedicatedNodes, String masterInstanceType) {
    UniverseDefinitionTaskParams.UserIntent userIntent =
        new UniverseDefinitionTaskParams.UserIntent();
    userIntent.provider = provider.getUuid().toString();
    userIntent.providerType = provider.getCloudCode();
    userIntent.dedicatedNodes = dedicatedNodes;
    userIntent.instanceType = "tserverType";
    userIntent.deviceInfo = new DeviceInfo();
    userIntent.masterInstanceType = masterInstanceType;
    UniverseDefinitionTaskParams.PerProcessDetails masterOverride =
        new UniverseDefinitionTaskParams.PerProcessDetails();
    masterOverride.setInstanceType("overrideMasterType");
    masterOverride.setDeviceInfo(deviceInfo);
    UniverseDefinitionTaskParams.UserIntentOverrides overrides =
        new UniverseDefinitionTaskParams.UserIntentOverrides();
    overrides.setPerProcess(new HashMap<>(Map.of(ServerType.MASTER, masterOverride)));
    userIntent.setUserIntentOverrides(overrides);
    RuntimeConfGetter confGetter = Mockito.mock(RuntimeConfGetter.class);
    when(confGetter.getGlobalConf(GlobalConfKeys.multicloudEnabled)).thenReturn(true);

    Util.convertOldSchemaToProviderSpecification(confGetter, userIntent);

    return userIntent.getProviderSpecification(provider.getUuid());
  }

  @Test
  public void testValidateProviderSpecification() {
    UniverseDefinitionTaskParams.ProviderSpecification providerSpecification =
        new UniverseDefinitionTaskParams.ProviderSpecification();
    providerSpecification.setProviderUUID(provider.getUuid());
    providerSpecification.setProviderType(Common.CloudType.azu);
    providerSpecification.setNodesSpecs(
        HierarchicalNodesSpec.RootNodesSpec.builder()
            .tserverSpecification(
                HierarchicalNodesSpec.NodeSpec.builder()
                    .instanceType("tserverType")
                    .deviceInfo(new DeviceInfo())
                    .build())
            .build());
    // This is correct for non-dedicated.
    providerSpecification.validate(false, false);
    // But incorrect for dedicated.
    expectValidationError(
        true,
        providerSpecification,
        false,
        "nodesSpecs.masterSpecification must be set for dedicated masters mode");

    HierarchicalNodesSpec.NodeSpec tserverSpecification =
        providerSpecification.getNodesSpecs().getTserverSpecification();
    tserverSpecification.setDeviceInfo(null);
    expectValidationError(
        false, providerSpecification, false, "Specify base device info for tserver");
    tserverSpecification.setDeviceInfo(new DeviceInfo());

    tserverSpecification.setInstanceType(null);
    expectValidationError(
        false, providerSpecification, false, "Specify base instance type for tserver");
    tserverSpecification.setInstanceType("tserverType");

    HierarchicalNodesSpec.NodeSpec masterSpecification =
        providerSpecification.getNodesSpecs().getOrCreateMasterSpec();
    masterSpecification.setInstanceType("masterType");
    masterSpecification.setDeviceInfo(new DeviceInfo());

    // This is correct for dedicated.
    providerSpecification.validate(true, false);

    // But incorrect for non-dedicated.
    expectValidationError(
        false,
        providerSpecification,
        false,
        "nodesSpecs.masterSpecification cannot be set for non-dedicated masters mode");
    // for partial update as well.
    expectValidationError(
        false,
        providerSpecification,
        true,
        "nodesSpecs.masterSpecification cannot be set for non-dedicated masters mode");

    masterSpecification.setInstanceType(null);
    expectValidationError(
        true, providerSpecification, false, "Specify base instance type for master");
    masterSpecification.setInstanceType("masterType");

    masterSpecification.setDeviceInfo(null);
    expectValidationError(
        true, providerSpecification, false, "Specify base device info for master");
    masterSpecification.setDeviceInfo(new DeviceInfo());

    providerSpecification.setProviderUUID(null);
    expectValidationError(providerSpecification, false, "providerUUID must be set");
    providerSpecification.setProviderUUID(provider.getUuid());

    providerSpecification.setProviderType(null);
    expectValidationError(providerSpecification, false, "providerType must be set");
    providerSpecification.setProviderType(Common.CloudType.azu);

    providerSpecification.setNodesSpecs(null);
    expectValidationError(providerSpecification, false, "nodesSpecs must be set");
    providerSpecification.setNodesSpecs(HierarchicalNodesSpec.RootNodesSpec.builder().build());
    expectValidationError(
        providerSpecification, false, "nodesSpecs.tserverSpecification must be set");
  }

  @Test
  public void testValidateProviderSpecificationPartialUpdate() {
    UniverseDefinitionTaskParams.ProviderSpecification providerSpecification =
        new UniverseDefinitionTaskParams.ProviderSpecification();
    providerSpecification.setProviderUUID(provider.getUuid());
    providerSpecification.setProviderType(Common.CloudType.gcp);
    providerSpecification.setNodesSpecs(
        HierarchicalNodesSpec.RootNodesSpec.builder()
            .regionNodesSpecs(
                Arrays.asList(
                    RegionNodesSpec.builder()
                        .regionCode("r1")
                        .azNodesSpecs(
                            Arrays.asList(
                                AzNodesSpec.builder()
                                    .azCode("r1z1")
                                    .tserverSpecification(
                                        HierarchicalNodesSpec.NodeSpec.builder()
                                            .backupProxyConfig(proxyConfig)
                                            .build())
                                    .build()))
                        .build()))
            .build());

    // Partial updates (e.g. proxy config) may omit root tserverSpecification.
    providerSpecification.validate(false, true);

    providerSpecification.setProviderUUID(null);
    expectValidationError(providerSpecification, true, "providerUUID must be set");
    providerSpecification.setProviderUUID(provider.getUuid());

    providerSpecification.setProviderType(null);
    expectValidationError(providerSpecification, true, "providerType must be set");
    providerSpecification.setProviderType(Common.CloudType.gcp);

    providerSpecification.setNodesSpecs(null);
    expectValidationError(providerSpecification, true, "nodesSpecs must be set");
  }

  @Test
  public void testValidateDuplicateRegionCode() {
    UniverseDefinitionTaskParams.ProviderSpecification providerSpecification =
        new UniverseDefinitionTaskParams.ProviderSpecification();
    providerSpecification.setProviderUUID(provider.getUuid());
    providerSpecification.setProviderType(Common.CloudType.gcp);
    providerSpecification.setNodesSpecs(
        HierarchicalNodesSpec.RootNodesSpec.builder()
            .tserverSpecification(
                HierarchicalNodesSpec.NodeSpec.builder()
                    .instanceType("tserverType")
                    .deviceInfo(new DeviceInfo())
                    .build())
            .regionNodesSpecs(
                Arrays.asList(
                    RegionNodesSpec.builder().regionCode("r1").build(),
                    RegionNodesSpec.builder().regionCode("r1").build()))
            .build());
    expectValidationError(providerSpecification, false, "RootNodesSpec: found duplicate code: r1");
  }

  @Test
  public void testValidateDuplicateAzCode() {
    UniverseDefinitionTaskParams.ProviderSpecification providerSpecification =
        new UniverseDefinitionTaskParams.ProviderSpecification();
    providerSpecification.setProviderUUID(provider.getUuid());
    providerSpecification.setProviderType(Common.CloudType.gcp);
    providerSpecification.setNodesSpecs(
        HierarchicalNodesSpec.RootNodesSpec.builder()
            .tserverSpecification(
                HierarchicalNodesSpec.NodeSpec.builder()
                    .instanceType("tserverType")
                    .deviceInfo(new DeviceInfo())
                    .build())
            .regionNodesSpecs(
                Arrays.asList(
                    RegionNodesSpec.builder()
                        .regionCode("r1")
                        .azNodesSpecs(
                            Arrays.asList(
                                AzNodesSpec.builder().azCode("z1").build(),
                                AzNodesSpec.builder().azCode("z1").build()))
                        .build()))
            .build());
    expectValidationError(
        providerSpecification, false, "RegionNodesSpec(r1): found duplicate code: z1");
  }

  @Test
  public void testConvertSingleProviderSpecToOldSchemaAndBack() {
    Region region = Region.create(provider, "default-region", "Default Region", "yb-image");
    AvailabilityZone az =
        AvailabilityZone.createOrThrow(region, "default-az", "Default AZ", "subnet");

    UniverseDefinitionTaskParams.UserIntent userIntent =
        new UniverseDefinitionTaskParams.UserIntent();
    userIntent.dedicatedNodes = true;
    UniverseDefinitionTaskParams.ProviderSpecification providerSpecification =
        new UniverseDefinitionTaskParams.ProviderSpecification();
    providerSpecification.setProviderUUID(provider.getUuid());
    providerSpecification.setProviderType(Common.CloudType.gcp);
    providerSpecification.setInstanceTags(tags);
    providerSpecification.setImageBundleUUID(imageBundleUUID);
    providerSpecification.setAccessKeyCode("accessKey");
    providerSpecification.setAwsInstanceProfile("aws profile");
    providerSpecification.setHelmOverrides("Helm overrides");
    providerSpecification.setNodesSpecs(
        HierarchicalNodesSpec.RootNodesSpec.builder()
            .tserverSpecification(
                HierarchicalNodesSpec.NodeSpec.builder()
                    .backupProxyConfig(proxyConfig)
                    .instanceType("tserverType")
                    .cgroupSize(10)
                    .deviceInfo(deviceInfo)
                    .build())
            .masterSpecification(
                HierarchicalNodesSpec.NodeSpec.builder()
                    .instanceType("masterType")
                    .deviceInfo(deviceInfo)
                    .build())
            .build()
            .addRegion(
                RegionNodesSpec.builder()
                    .regionCode(region.getCode())
                    .build()
                    .addZone(
                        AzNodesSpec.builder()
                            .azCode(az.getCode())
                            .tserverSpecification(
                                HierarchicalNodesSpec.NodeSpec.builder()
                                    .instanceType("az-tserver")
                                    .cgroupSize(20)
                                    .build())
                            .build())));
    userIntent.providerSpecifications = Collections.singletonList(providerSpecification);
    RuntimeConfGetter confGetter = Mockito.mock(RuntimeConfGetter.class);
    when(confGetter.getGlobalConf(GlobalConfKeys.multicloudEnabled)).thenReturn(true);
    Util.convertSingleProviderSpecToOldSchema(confGetter, userIntent);

    assertEquals(false, userIntent.isMulticloudSupport());
    assertEquals(provider.getUuid().toString(), userIntent.provider);
    assertEquals(Common.CloudType.gcp, userIntent.providerType);
    assertEquals("accessKey", userIntent.accessKeyCode);
    assertEquals("tserverType", userIntent.instanceType);
    assertEquals(Integer.valueOf(10), userIntent.getCgroupSize());
    assertEquals("masterType", userIntent.masterInstanceType);
    assertEquals("aws profile", userIntent.awsArnString);
    assertEquals(imageBundleUUID, userIntent.imageBundleUUID);
    assertEquals(tags, userIntent.instanceTags);
    assertEquals("Helm overrides", userIntent.universeOverrides);
    assertEquals(proxyConfig, userIntent.getProxyConfig());
    assertEquals(deviceInfo, userIntent.deviceInfo);
    assertEquals(deviceInfo, userIntent.masterDeviceInfo);
    assertEquals(
        "az-tserver",
        userIntent.getUserIntentOverrides().getAzOverrides().get(az.getUuid()).getInstanceType());
    assertEquals(
        Integer.valueOf(20),
        userIntent.getUserIntentOverrides().getAzOverrides().get(az.getUuid()).getCgroupSize());

    Util.convertOldSchemaToProviderSpecification(confGetter, userIntent);

    assertEquals(true, userIntent.isMulticloudSupport());
    assertEquals(1, userIntent.providerSpecifications.size());
    UniverseDefinitionTaskParams.ProviderSpecification roundTrip =
        userIntent.getProviderSpecification(provider.getUuid());
    assertEquals(provider.getUuid(), roundTrip.getProviderUUID());
    assertEquals(Common.CloudType.gcp, roundTrip.getProviderType());
    assertEquals("accessKey", roundTrip.getAccessKeyCode());
    assertEquals("aws profile", roundTrip.getAwsInstanceProfile());
    assertEquals(imageBundleUUID, roundTrip.getImageBundleUUID());
    assertEquals(tags, roundTrip.getInstanceTags());
    assertEquals("Helm overrides", roundTrip.getHelmOverrides());
    assertEquals(
        "tserverType", roundTrip.getNodesSpecs().getTserverSpecification().getInstanceType());
    assertEquals(
        Integer.valueOf(10), roundTrip.getNodesSpecs().getTserverSpecification().getCgroupSize());
    assertEquals(
        "masterType", roundTrip.getNodesSpecs().getMasterSpecification().getInstanceType());
    assertEquals(
        "az-tserver",
        roundTrip
            .getNodesSpecs()
            .getRegionNodesSpecs()
            .get(0)
            .getAzNodesSpecs()
            .get(0)
            .getTserverSpecification()
            .getInstanceType());
  }

  @Test
  public void testConvertOldSchemaToProviderSpecificationFromFlatFields() {
    RuntimeConfGetter confGetter = Mockito.mock(RuntimeConfGetter.class);
    when(confGetter.getGlobalConf(GlobalConfKeys.multicloudEnabled)).thenReturn(true);
    UniverseDefinitionTaskParams.UserIntent userIntent =
        new UniverseDefinitionTaskParams.UserIntent();
    userIntent.provider = provider.getUuid().toString();
    userIntent.providerType = Common.CloudType.gcp;
    userIntent.accessKeyCode = "key";
    userIntent.instanceType = "n1-standard-8";
    userIntent.deviceInfo = deviceInfo;
    userIntent.setCgroupSize(5);
    userIntent.setProxyConfig(proxyConfig);
    userIntent.imageBundleUUID = imageBundleUUID;
    userIntent.instanceTags = tags;
    userIntent.awsArnString = "arn";

    Util.convertOldSchemaToProviderSpecification(confGetter, userIntent);

    assertEquals(true, userIntent.isMulticloudSupport());
    UniverseDefinitionTaskParams.ProviderSpecification spec =
        userIntent.getProviderSpecification(provider.getUuid());
    assertEquals("key", spec.getAccessKeyCode());
    assertEquals("n1-standard-8", spec.getNodesSpecs().getTserverSpecification().getInstanceType());
    assertEquals(deviceInfo, spec.getNodesSpecs().getTserverSpecification().getDeviceInfo());
    assertEquals(
        Integer.valueOf(5), spec.getNodesSpecs().getTserverSpecification().getCgroupSize());
    assertEquals(
        proxyConfig, spec.getNodesSpecs().getTserverSpecification().getBackupProxyConfig());
    assertEquals("arn", spec.getAwsInstanceProfile());
  }

  private void expectValidationError(
      UniverseDefinitionTaskParams.ProviderSpecification providerSpecification,
      boolean isPartialUpdate,
      String expectedMessage) {
    expectValidationError(false, providerSpecification, isPartialUpdate, expectedMessage);
  }

  private void expectValidationError(
      boolean isDedicatedNodes,
      UniverseDefinitionTaskParams.ProviderSpecification providerSpecification,
      boolean isPartialUpdate,
      String expectedMessage) {
    try {
      providerSpecification.validate(isDedicatedNodes, isPartialUpdate);
      fail("Expected PlatformServiceException");
    } catch (PlatformServiceException e) {
      assertEquals(BAD_REQUEST, e.getHttpStatus());
      assertEquals(expectedMessage, e.getMessage());
    }
  }
}
