// Copyright (c) YugaByte, Inc.

package com.yugabyte.yw.common;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;
import static org.junit.Assert.fail;
import static org.mockito.Mockito.when;
import static play.mvc.Http.Status.BAD_REQUEST;

import com.fasterxml.jackson.databind.JsonNode;
import com.yugabyte.yw.cloud.PublicCloudConstants;
import com.yugabyte.yw.commissioner.Common;
import com.yugabyte.yw.commissioner.tasks.UniverseTaskBase;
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
import com.yugabyte.yw.models.helpers.DeviceInfo;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.ProxyConfig;
import java.util.Arrays;
import java.util.Collections;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.UUID;
import org.junit.Before;
import org.junit.Test;
import org.mockito.Mockito;
import play.libs.Json;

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
    providerSpecification.setEnableLoadBalancer(true);
    providerSpecification.setHelmOverrides("Helm overrides");
    providerSpecification.setAccessKeyCode("accessKey");
    providerSpecification.setEnableLoadBalancer(true);
    providerSpecification.setExposingServiceState(
        UniverseDefinitionTaskParams.ExposingServiceState.UNEXPOSED);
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
    providerSpecification.setEnableLoadBalancer(true);
    providerSpecification.setExposingServiceState(
        UniverseDefinitionTaskParams.ExposingServiceState.EXPOSED);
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
    JsonNode original = Json.toJson(providerSpecification);
    assertTrue(providerSpecification.isRepresentableAsLegacyFields());
    assertFalse(userIntent.isProviderSpecsOnly());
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
    assertEquals(true, userIntent.enableLB);
    assertEquals(
        UniverseDefinitionTaskParams.ExposingServiceState.EXPOSED,
        userIntent.enableExposingService);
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
    assertEquals(true, roundTrip.isEnableLoadBalancer());
    assertEquals(
        UniverseDefinitionTaskParams.ExposingServiceState.EXPOSED,
        roundTrip.getExposingServiceState());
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
    assertEquals(original, Json.toJson(roundTrip));
  }

  @Test
  public void testNotRepresentableSpecIsNotConvertedToOldSchema() {
    Region region = Region.create(provider, "r1", "Region 1", "yb-image");
    AvailabilityZone az = AvailabilityZone.createOrThrow(region, "z1", "Zone 1", "subnet");
    RuntimeConfGetter confGetter = Mockito.mock(RuntimeConfGetter.class);
    when(confGetter.getGlobalConf(GlobalConfKeys.multicloudEnabled)).thenReturn(true);
    UniverseDefinitionTaskParams.UserIntent.K8SNodeResourceSpec k8sSpec =
        new UniverseDefinitionTaskParams.UserIntent.K8SNodeResourceSpec();

    List<HierarchicalNodesSpec.RootNodesSpec> notRepresentable =
        List.of(
            rootSpec(HierarchicalNodesSpec.NodeSpec.builder().cgroupSize(5).build()),
            rootSpec(
                HierarchicalNodesSpec.NodeSpec.builder().backupProxyConfig(proxyConfig).build()),
            rootSpec(null)
                .addRegion(
                    RegionNodesSpec.builder()
                        .regionCode(region.getCode())
                        .tserverSpecification(
                            HierarchicalNodesSpec.NodeSpec.builder().instanceType("r").build())
                        .build()),
            rootSpec(null)
                .addRegion(
                    RegionNodesSpec.builder()
                        .regionCode(region.getCode())
                        .build()
                        .addZone(
                            AzNodesSpec.builder()
                                .azCode(az.getCode())
                                .tserverSpecification(
                                    HierarchicalNodesSpec.NodeSpec.builder()
                                        .k8SNodeResourceSpec(k8sSpec)
                                        .build())
                                .build())),
            rootSpec(null)
                .addRegion(
                    RegionNodesSpec.builder()
                        .regionCode(region.getCode())
                        .build()
                        .addZone(
                            AzNodesSpec.builder()
                                .azCode(az.getCode())
                                .masterSpecification(
                                    HierarchicalNodesSpec.NodeSpec.builder().cgroupSize(5).build())
                                .build())));
    for (HierarchicalNodesSpec.RootNodesSpec nodesSpecs : notRepresentable) {
      UniverseDefinitionTaskParams.ProviderSpecification spec =
          new UniverseDefinitionTaskParams.ProviderSpecification();
      spec.setProviderUUID(provider.getUuid());
      spec.setProviderType(Common.CloudType.gcp);
      spec.setNodesSpecs(nodesSpecs);
      UniverseDefinitionTaskParams.UserIntent userIntent =
          new UniverseDefinitionTaskParams.UserIntent();
      userIntent.dedicatedNodes = true;
      userIntent.providerSpecifications = List.of(spec);
      JsonNode original = Json.toJson(spec);

      assertFalse(spec.isRepresentableAsLegacyFields());
      assertTrue(userIntent.isProviderSpecsOnly());
      Util.convertSingleProviderSpecToOldSchema(confGetter, userIntent);
      assertNull(userIntent.provider);
      assertEquals(original, Json.toJson(userIntent.providerSpecifications.get(0)));
      assertThrows(
          IllegalStateException.class,
          () -> Util.doConvertSingleProviderSpecToOldSchema(userIntent));
    }
  }

  @Test
  public void testDedicatedMasterCgroupSizeFallsBackToTserver() {
    Region region = Region.create(provider, "r1", "Region 1", "yb-image");
    AvailabilityZone az = AvailabilityZone.createOrThrow(region, "z1", "Zone 1", "subnet");
    UniverseDefinitionTaskParams.ProviderSpecification spec =
        new UniverseDefinitionTaskParams.ProviderSpecification();
    spec.setProviderUUID(provider.getUuid());
    spec.setProviderType(Common.CloudType.gcp);
    spec.setNodesSpecs(
        HierarchicalNodesSpec.RootNodesSpec.builder()
            .tserverSpecification(HierarchicalNodesSpec.NodeSpec.builder().cgroupSize(10).build())
            .masterSpecification(
                HierarchicalNodesSpec.NodeSpec.builder().instanceType("masterType").build())
            .build());
    UniverseDefinitionTaskParams.UserIntent userIntent =
        new UniverseDefinitionTaskParams.UserIntent();
    userIntent.dedicatedNodes = true;
    userIntent.providerSpecifications = List.of(spec);

    assertEquals(
        Integer.valueOf(10),
        userIntent.getCGroupSize(az.getUuid(), UniverseTaskBase.ServerType.MASTER));

    spec.getNodesSpecs().getMasterSpecification().setCgroupSize(5);
    assertEquals(
        Integer.valueOf(5),
        userIntent.getCGroupSize(az.getUuid(), UniverseTaskBase.ServerType.MASTER));
    assertEquals(
        Integer.valueOf(10),
        userIntent.getCGroupSize(az.getUuid(), UniverseTaskBase.ServerType.TSERVER));

    // A cluster moved to provider_specs may hold a specification converted from the legacy
    // fields, so its masters fall back too.
    spec.getNodesSpecs().getMasterSpecification().setCgroupSize(null);
    userIntent.useProviderSpecs = true;
    assertEquals(
        Integer.valueOf(10),
        userIntent.getCGroupSize(az.getUuid(), UniverseTaskBase.ServerType.MASTER));
    assertEquals(
        Integer.valueOf(10),
        userIntent.getCGroupSize(az.getUuid(), UniverseTaskBase.ServerType.TSERVER));
  }

  @Test
  public void testAzSpecKeepsUnsetOverrideFields() {
    Region region = Region.create(provider, "r1", "Region 1", "yb-image");
    AvailabilityZone az = AvailabilityZone.createOrThrow(region, "z1", "Zone 1", "subnet");
    DeviceInfo azDeviceInfo = new DeviceInfo();
    azDeviceInfo.volumeSize = 200;
    UniverseDefinitionTaskParams.ProviderSpecification spec =
        new UniverseDefinitionTaskParams.ProviderSpecification();
    spec.setProviderUUID(provider.getUuid());
    spec.setProviderType(Common.CloudType.gcp);
    spec.setNodesSpecs(
        HierarchicalNodesSpec.RootNodesSpec.builder()
            .tserverSpecification(
                HierarchicalNodesSpec.NodeSpec.builder()
                    .instanceType("tserverType")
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
                                    .deviceInfo(azDeviceInfo)
                                    .build())
                            .build())));
    UniverseDefinitionTaskParams.UserIntent userIntent =
        new UniverseDefinitionTaskParams.UserIntent();
    userIntent.providerSpecifications = List.of(spec);
    // An override already there, as the legacy fields of a request can carry one.
    UniverseDefinitionTaskParams.UserIntentOverrides overrides =
        new UniverseDefinitionTaskParams.UserIntentOverrides();
    overrides.updateAZOverride(
        az.getUuid(),
        azOverride -> {
          azOverride.setInstanceType("az-type");
          azOverride.setDeviceInfo(deviceInfo.clone());
        });
    userIntent.setUserIntentOverrides(overrides);

    Util.doConvertSingleProviderSpecToOldSchema(userIntent);

    UniverseDefinitionTaskParams.AZOverrides azOverrides =
        userIntent.getUserIntentOverrides().getAzOverrides().get(az.getUuid());
    assertEquals("az-type", azOverrides.getInstanceType());
    assertEquals(Integer.valueOf(200), azOverrides.getDeviceInfo().volumeSize);
    assertEquals(deviceInfo.numVolumes, azOverrides.getDeviceInfo().numVolumes);
  }

  private HierarchicalNodesSpec.RootNodesSpec rootSpec(HierarchicalNodesSpec.NodeSpec master) {
    return HierarchicalNodesSpec.RootNodesSpec.builder()
        .tserverSpecification(
            HierarchicalNodesSpec.NodeSpec.builder()
                .instanceType("tserverType")
                .deviceInfo(deviceInfo)
                .build())
        .masterSpecification(
            master == null
                ? HierarchicalNodesSpec.NodeSpec.builder()
                    .instanceType("masterType")
                    .deviceInfo(deviceInfo)
                    .build()
                : master.toBuilder().instanceType("masterType").deviceInfo(deviceInfo).build())
        .build();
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
    userIntent.enableLB = true;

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
    assertEquals(true, spec.isEnableLoadBalancer());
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
