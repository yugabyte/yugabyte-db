// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.models;

import static com.yugabyte.yw.common.AssertHelper.assertValue;
import static com.yugabyte.yw.common.AssertHelper.assertValueAtPath;
import static org.hamcrest.CoreMatchers.equalTo;
import static org.hamcrest.CoreMatchers.notNullValue;
import static org.hamcrest.MatcherAssert.assertThat;
import static org.hamcrest.core.AllOf.allOf;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNotNull;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;
import static org.mockito.Mockito.when;
import static play.mvc.Http.Status.BAD_REQUEST;

import com.fasterxml.jackson.databind.JsonNode;
import com.fasterxml.jackson.databind.node.ObjectNode;
import com.google.common.collect.ImmutableList;
import com.typesafe.config.Config;
import com.yugabyte.yw.cloud.PublicCloudConstants.Architecture;
import com.yugabyte.yw.cloud.PublicCloudConstants.StorageType;
import com.yugabyte.yw.cloud.PublicCloudConstants.Tenancy;
import com.yugabyte.yw.common.ConfigHelper;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.config.CustomerConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.models.InstanceType.BaselineDiskLimit;
import com.yugabyte.yw.models.InstanceType.InstanceTypeDetails;
import com.yugabyte.yw.models.InstanceType.VolumeType;
import java.util.ArrayList;
import java.util.Collections;
import java.util.HashSet;
import java.util.List;
import java.util.Set;
import org.hamcrest.Matchers;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.mockito.Mock;
import org.mockito.junit.MockitoJUnitRunner;
import play.libs.Json;

@RunWith(MockitoJUnitRunner.class)
public class InstanceTypeTest extends FakeDBApplication {
  private Provider defaultProvider;
  private Provider azuProvider;
  private Provider onpremProvider;
  private Customer defaultCustomer;
  private InstanceType.InstanceTypeDetails defaultDetails;

  @Mock Config mockConfig;
  @Mock ConfigHelper mockConfigHelper;
  @Mock RuntimeConfGetter mockConfGetter;

  @Before
  public void setUp() {
    defaultCustomer = ModelFactory.testCustomer();
    defaultProvider = ModelFactory.awsProvider(defaultCustomer);
    azuProvider = ModelFactory.azuProvider(defaultCustomer);

    onpremProvider = ModelFactory.onpremProvider(defaultCustomer);
    InstanceType.VolumeDetails volumeDetails = new InstanceType.VolumeDetails();
    volumeDetails.volumeSizeGB = 100;
    volumeDetails.volumeType = InstanceType.VolumeType.EBS;
    defaultDetails = new InstanceType.InstanceTypeDetails();
    defaultDetails.volumeDetailsList.add(volumeDetails);
    defaultDetails.setDefaultMountPaths();
    when(mockConfGetter.getConfForScope(defaultCustomer, CustomerConfKeys.cloudEnabled))
        .thenReturn(false);
    when(mockConfGetter.getStaticConf()).thenReturn(mockConfig);
  }

  @Test
  public void testCreate() {
    InstanceType i1 =
        InstanceType.upsert(defaultProvider.getUuid(), "foo", 3, 10.0, defaultDetails);
    assertNotNull(i1);
    assertEquals("foo", i1.getInstanceTypeCode());
  }

  @Test
  public void testGetNonDefaultInstanceTypeDetails() {
    int volumeCount = 3;
    int volumeSizeGB = 100;
    VolumeType volumeType = VolumeType.SSD;
    InstanceType.InstanceTypeDetails itDetails = new InstanceType.InstanceTypeDetails();
    itDetails.setVolumeDetailsList(volumeCount, volumeSizeGB, volumeType);
    assertNotNull(itDetails.volumeDetailsList);
    for (int i = 0; i < volumeCount; i++) {
      InstanceType.VolumeDetails v = itDetails.volumeDetailsList.get(i);
      assertEquals(volumeSizeGB, v.volumeSizeGB.intValue());
      assertEquals(volumeType, v.volumeType);
      assertEquals(String.format("/mnt/d%d", i), v.mountPath);
    }
  }

  @Test
  public void testGetDefaultInstanceTypeDetails() {
    InstanceType.InstanceTypeDetails itDetails =
        InstanceType.InstanceTypeDetails.createGCPDefault();
    assertNotNull(itDetails);
    assertNotNull(itDetails.volumeDetailsList);
    for (int i = 0; i < InstanceType.InstanceTypeDetails.DEFAULT_VOLUME_COUNT; i++) {
      InstanceType.VolumeDetails v = itDetails.volumeDetailsList.get(i);
      assertEquals(
          InstanceType.InstanceTypeDetails.DEFAULT_GCP_VOLUME_SIZE_GB, v.volumeSizeGB.intValue());
      assertEquals(InstanceType.VolumeType.SSD, v.volumeType);
      assertEquals(String.format("/mnt/d%d", i), v.mountPath);
    }
  }

  @Test
  public void testFindByProvider() {
    Provider newProvider = ModelFactory.gcpProvider(defaultCustomer);
    InstanceType.upsert(defaultProvider.getUuid(), "c3.medium", 3, 10.0, defaultDetails);
    InstanceType.upsert(defaultProvider.getUuid(), "c3.large", 3, 10.0, defaultDetails);
    InstanceType.upsert(defaultProvider.getUuid(), "c3.xlarge", 3, 10.0, defaultDetails);
    InstanceType instanceType = InstanceType.get(defaultProvider.getUuid(), "c3.xlarge");
    instanceType.setActive(false);
    instanceType.save();
    InstanceType.upsert(newProvider.getUuid(), "bar", 2, 10.0, defaultDetails);
    List<InstanceType> instanceTypeList =
        InstanceType.findByProvider(defaultProvider, mockConfGetter);
    assertNotNull(instanceTypeList);
    assertEquals(2, instanceTypeList.size());
    Set<String> possibleTypes = new HashSet<>();
    possibleTypes.add("c3.medium");
    possibleTypes.add("c3.large");
    for (InstanceType it : instanceTypeList) {
      assertTrue(possibleTypes.contains(it.getInstanceTypeCode()));
      assertNotNull(it.getInstanceTypeDetails());
    }
  }

  @Test
  public void testFindByProviderOnprem() {
    InstanceType.upsert(onpremProvider.getUuid(), "bar", 2, 10.0, defaultDetails);
    List<InstanceType> instanceTypeList =
        InstanceType.findByProvider(onpremProvider, mockConfGetter);
    assertEquals(1, instanceTypeList.size());

    InstanceType it = instanceTypeList.get(0);
    assertTrue(it.getInstanceTypeCode().equals("bar"));
    assertNotNull(it.getInstanceTypeDetails());
  }

  @Test
  public void testFindByProviderWithUnSupportedInstances() {
    InstanceType.upsert(defaultProvider.getUuid(), "t2.medium", 3, 10.0, defaultDetails);
    InstanceType.upsert(defaultProvider.getUuid(), "c3.medium", 2, 10.0, defaultDetails);
    List<InstanceType> instanceTypeList =
        InstanceType.findByProvider(defaultProvider, mockConfGetter);
    assertNotNull(instanceTypeList);
    assertEquals(1, instanceTypeList.size());
    assertThat(
        instanceTypeList.get(0).getInstanceTypeCode(), allOf(notNullValue(), equalTo("c3.medium")));
  }

  @Test
  public void testFindByProviderWithEmptyInstanceTypeDetails() {
    InstanceType.upsert(
        defaultProvider.getUuid(), "c5.medium", 3, 10.0, new InstanceType.InstanceTypeDetails());
    when(mockConfig.getInt(InstanceType.YB_AWS_DEFAULT_VOLUME_COUNT_KEY)).thenReturn(1);
    when(mockConfig.getInt(InstanceType.YB_AWS_DEFAULT_VOLUME_SIZE_GB_KEY)).thenReturn(250);
    List<InstanceType> instanceTypeList =
        InstanceType.findByProvider(defaultProvider, mockConfGetter);
    assertNotNull(instanceTypeList);
    InstanceType.VolumeDetails volumeDetails =
        instanceTypeList.get(0).getInstanceTypeDetails().volumeDetailsList.get(0);
    assertEquals(250, volumeDetails.volumeSizeGB.intValue());
    assertEquals(InstanceType.VolumeType.EBS, volumeDetails.volumeType);
    assertEquals(String.format("/mnt/d%d", 0), volumeDetails.mountPath);
    assertThat(
        instanceTypeList.get(0).getInstanceTypeDetails().volumeDetailsList.size(),
        allOf(notNullValue(), equalTo(1)));
  }

  @Test
  public void testFindByProviderWithNullInstanceTypeDetails() {
    InstanceType.upsert(defaultProvider.getUuid(), "c5.medium", 3, 10.0, null);
    when(mockConfig.getInt(InstanceType.YB_AWS_DEFAULT_VOLUME_COUNT_KEY)).thenReturn(1);
    when(mockConfig.getInt(InstanceType.YB_AWS_DEFAULT_VOLUME_SIZE_GB_KEY)).thenReturn(250);
    List<InstanceType> instanceTypeList =
        InstanceType.findByProvider(defaultProvider, mockConfGetter);
    assertNotNull(instanceTypeList);
    InstanceType.VolumeDetails volumeDetails =
        instanceTypeList.get(0).getInstanceTypeDetails().volumeDetailsList.get(0);
    assertEquals(250, volumeDetails.volumeSizeGB.intValue());
    assertEquals(InstanceType.VolumeType.EBS, volumeDetails.volumeType);
    assertEquals(String.format("/mnt/d%d", 0), volumeDetails.mountPath);
    assertThat(
        instanceTypeList.get(0).getInstanceTypeDetails().volumeDetailsList.size(),
        allOf(notNullValue(), equalTo(1)));
  }

  @Test
  public void testFindByKeys() {
    InstanceType medium =
        InstanceType.upsert(defaultProvider.getUuid(), "c5.medium", 3, 10.0, null);
    InstanceType large = InstanceType.upsert(defaultProvider.getUuid(), "c5.large", 3, 10.0, null);
    InstanceType xlarge =
        InstanceType.upsert(defaultProvider.getUuid(), "c5.xlarge", 3, 10.0, null);
    List<InstanceType> instanceTypeList =
        InstanceType.findByKeys(
            ImmutableList.of(
                new InstanceTypeKey()
                    .setProviderUuid(defaultProvider.getUuid())
                    .setInstanceTypeCode("c5.medium"),
                new InstanceTypeKey()
                    .setProviderUuid(defaultProvider.getUuid())
                    .setInstanceTypeCode("c5.large")));
    assertNotNull(instanceTypeList);
    assertThat(instanceTypeList, Matchers.containsInAnyOrder(medium, large));
  }

  @Test
  public void testDeleteByProvider() {
    Provider newProvider = ModelFactory.gcpProvider(defaultCustomer);
    InstanceType.upsert(newProvider.getUuid(), "bar", 2, 10.0, defaultDetails);
    InstanceType.deleteInstanceTypesForProvider(newProvider, mockConfGetter);
    List<InstanceType> instanceTypeList = InstanceType.findByProvider(newProvider, mockConfGetter);
    assertEquals(0, instanceTypeList.size());
  }

  @Test
  public void testGravitonProvider() {
    InstanceType.upsert(defaultProvider.getUuid(), "t2.medium", 3, 10.0, defaultDetails);
    InstanceType.upsert(defaultProvider.getUuid(), "m6g.small", 2, 10.0, defaultDetails);
    List<InstanceType> instanceTypeList =
        InstanceType.findByProvider(defaultProvider, mockConfGetter);
    assertNotNull(instanceTypeList);
    assertEquals(1, instanceTypeList.size());
    assertThat(
        instanceTypeList.get(0).getInstanceTypeCode(), allOf(notNullValue(), equalTo("m6g.small")));
  }

  @Test
  public void testFindByProviderM9gGraviton() {
    InstanceType.upsert(defaultProvider.getUuid(), "m9g.large", 2, 8.0, defaultDetails);
    // m9gd is a separate family with local NVMe storage. Supporting m9g must not enable it.
    InstanceType.upsert(defaultProvider.getUuid(), "m9gd.large", 2, 8.0, defaultDetails);
    List<InstanceType> instanceTypeList =
        InstanceType.findByProvider(defaultProvider, mockConfGetter);
    assertNotNull(instanceTypeList);
    assertEquals(1, instanceTypeList.size());
    assertEquals("m9g.large", instanceTypeList.get(0).getInstanceTypeCode());
  }

  @Test
  public void testFindByProviderM9gGravitonCloudEnabled() {
    when(mockConfGetter.getConfForScope(defaultCustomer, CustomerConfKeys.cloudEnabled))
        .thenReturn(true);
    InstanceType.upsert(defaultProvider.getUuid(), "m9g.large", 2, 8.0, defaultDetails);
    InstanceType.upsert(defaultProvider.getUuid(), "m9gd.large", 2, 8.0, defaultDetails);
    // m6g is supported only when cloud is not enabled, so this shows the cloud list is in use.
    InstanceType.upsert(defaultProvider.getUuid(), "m6g.large", 2, 8.0, defaultDetails);
    List<InstanceType> instanceTypeList =
        InstanceType.findByProvider(defaultProvider, mockConfGetter);
    assertNotNull(instanceTypeList);
    assertEquals(1, instanceTypeList.size());
    assertEquals("m9g.large", instanceTypeList.get(0).getInstanceTypeCode());
  }

  @Test
  public void testCreateWithValidMetadata() {
    ObjectNode metaData = Json.newObject();
    metaData.put("numCores", 4);
    metaData.put("memSizeGB", 300);
    InstanceType.InstanceTypeDetails instanceTypeDetails = new InstanceType.InstanceTypeDetails();
    instanceTypeDetails.volumeDetailsList = new ArrayList<>();
    InstanceType.VolumeDetails volumeDetails = new InstanceType.VolumeDetails();
    volumeDetails.volumeSizeGB = 20;
    volumeDetails.volumeType = InstanceType.VolumeType.SSD;
    instanceTypeDetails.volumeDetailsList.add(volumeDetails);

    metaData.put("longitude", -119.417932);
    metaData.put("ybImage", "yb-image-1");
    metaData.set("instanceTypeDetails", Json.toJson(instanceTypeDetails));
    InstanceType it = InstanceType.createWithMetadata(defaultProvider.getUuid(), "it-1", metaData);
    assertNotNull(it);
    JsonNode itJson = Json.toJson(it);
    assertValueAtPath(itJson, "/idKey/providerUuid", defaultProvider.getUuid().toString());
    assertValueAtPath(itJson, "/idKey/instanceTypeCode", "it-1");
    assertValue(itJson, "numCores", "4.0");
    assertValue(itJson, "memSizeGB", "300.0");
    JsonNode volumeDetailsList = itJson.get("instanceTypeDetails").get("volumeDetailsList");
    assertTrue(volumeDetailsList.isArray());
    assertEquals(1, volumeDetailsList.size());
    assertValue(volumeDetailsList.get(0), "volumeSizeGB", "20");
    assertValue(volumeDetailsList.get(0), "volumeType", "SSD");
  }

  @Test
  public void testValidateInstanceTypeNonExistingType() {
    InstanceTypeDetails details = new InstanceTypeDetails();
    details.cloudInstanceTypeCodes = new ArrayList<>();
    details.cloudInstanceTypeCodes.add("s1");
    details.cloudInstanceTypeCodes.add("s2");
    InstanceType instanceType = new InstanceType();
    instanceType.setIdKey(InstanceTypeKey.create("logical-instance-type1", azuProvider.getUuid()));
    instanceType.setNumCores(2.0);
    instanceType.setMemSizeGB(12.0);
    instanceType.setInstanceTypeDetails(details);
    PlatformServiceException exception =
        assertThrows(
            PlatformServiceException.class,
            () -> InstanceType.validateInstanceType(azuProvider.getUuid(), instanceType));
    assertEquals(BAD_REQUEST, exception.getHttpStatus());
    assertEquals("Non-existing instance type codes - s1, s2", exception.getMessage());
  }

  @Test
  public void testValidateInstanceTypeDiffCores() {
    InstanceTypeDetails details = new InstanceTypeDetails();
    InstanceType instanceType = new InstanceType();
    instanceType.setIdKey(InstanceTypeKey.create("s1", azuProvider.getUuid()));
    instanceType.setNumCores(2.0);
    instanceType.setMemSizeGB(12.0);
    instanceType.setInstanceTypeDetails(details);
    instanceType.save();

    details = new InstanceTypeDetails();
    instanceType = new InstanceType();
    instanceType.setIdKey(InstanceTypeKey.create("s2", azuProvider.getUuid()));
    instanceType.setNumCores(4.0);
    instanceType.setMemSizeGB(12.0);
    instanceType.setInstanceTypeDetails(details);
    instanceType.save();

    details = new InstanceTypeDetails();
    InstanceType logicalInstanceType = new InstanceType();
    details.cloudInstanceTypeCodes = new ArrayList<>();
    details.cloudInstanceTypeCodes.add("s1");
    details.cloudInstanceTypeCodes.add("s2");
    logicalInstanceType.setIdKey(
        InstanceTypeKey.create("logical-instance-type1", azuProvider.getUuid()));
    logicalInstanceType.setNumCores(2.0);
    logicalInstanceType.setMemSizeGB(12.0);
    logicalInstanceType.setInstanceTypeDetails(details);
    PlatformServiceException exception =
        assertThrows(
            PlatformServiceException.class,
            () -> InstanceType.validateInstanceType(azuProvider.getUuid(), logicalInstanceType));
    assertEquals(BAD_REQUEST, exception.getHttpStatus());
    assertEquals(
        "Invalid instance type codes - s2(cores=4, memory=12GB, volumeDetails=[])",
        exception.getMessage());
  }

  @Test
  public void testValidateInstanceTypDiffMem() {
    InstanceTypeDetails details = new InstanceTypeDetails();
    InstanceType instanceType = new InstanceType();
    instanceType.setIdKey(InstanceTypeKey.create("s1", azuProvider.getUuid()));
    instanceType.setNumCores(2.0);
    instanceType.setMemSizeGB(16.0);
    instanceType.setInstanceTypeDetails(details);
    instanceType.save();

    details = new InstanceTypeDetails();
    instanceType = new InstanceType();
    instanceType.setIdKey(InstanceTypeKey.create("s2", azuProvider.getUuid()));
    instanceType.setNumCores(2.0);
    instanceType.setMemSizeGB(12.0);
    instanceType.setInstanceTypeDetails(details);
    instanceType.save();

    details = new InstanceTypeDetails();
    InstanceType logicalInstanceType = new InstanceType();
    details.cloudInstanceTypeCodes = new ArrayList<>();
    details.cloudInstanceTypeCodes.add("s1");
    details.cloudInstanceTypeCodes.add("s2");
    logicalInstanceType.setIdKey(
        InstanceTypeKey.create("logical-instance-type1", azuProvider.getUuid()));
    logicalInstanceType.setNumCores(2.0);
    logicalInstanceType.setMemSizeGB(12.0);
    logicalInstanceType.setInstanceTypeDetails(details);
    PlatformServiceException exception =
        assertThrows(
            PlatformServiceException.class,
            () -> InstanceType.validateInstanceType(azuProvider.getUuid(), logicalInstanceType));
    assertEquals(BAD_REQUEST, exception.getHttpStatus());
    assertEquals(
        "Invalid instance type codes - s1(cores=2, memory=16GB, volumeDetails=[])",
        exception.getMessage());
  }

  @Test
  public void testValidateInstanceTypeDiffVolDetails() {
    InstanceTypeDetails details = new InstanceTypeDetails();
    details.setVolumeDetailsList(2, 200, VolumeType.EBS);
    InstanceType instanceType = new InstanceType();
    instanceType.setIdKey(InstanceTypeKey.create("s1", azuProvider.getUuid()));
    instanceType.setNumCores(2.0);
    instanceType.setMemSizeGB(12.0);
    instanceType.setInstanceTypeDetails(details);
    instanceType.save();

    details = new InstanceTypeDetails();
    details.setVolumeDetailsList(2, 100, VolumeType.EBS);
    instanceType = new InstanceType();
    instanceType.setIdKey(InstanceTypeKey.create("s2", azuProvider.getUuid()));
    instanceType.setNumCores(2.0);
    instanceType.setMemSizeGB(12.0);
    instanceType.setInstanceTypeDetails(details);
    instanceType.save();

    details = new InstanceTypeDetails();
    details.setVolumeDetailsList(2, 100, VolumeType.EBS);
    InstanceType logicalInstanceType = new InstanceType();
    details.cloudInstanceTypeCodes = new ArrayList<>();
    details.cloudInstanceTypeCodes.add("s1");
    details.cloudInstanceTypeCodes.add("s2");
    logicalInstanceType.setIdKey(
        InstanceTypeKey.create("logical-instance-type1", azuProvider.getUuid()));
    logicalInstanceType.setNumCores(2.0);
    logicalInstanceType.setMemSizeGB(12.0);
    logicalInstanceType.setInstanceTypeDetails(details);
    PlatformServiceException exception =
        assertThrows(
            PlatformServiceException.class,
            () -> InstanceType.validateInstanceType(azuProvider.getUuid(), logicalInstanceType));
    assertEquals(BAD_REQUEST, exception.getHttpStatus());
    assertEquals(
        "Invalid instance type codes - s1(cores=2, memory=12GB, "
            + "volumeDetails=[InstanceType.VolumeDetails(volumeSizeGB=200, "
            + "volumeType=EBS, mountPath=/mnt/d0), InstanceType.VolumeDetails(volumeSizeGB=200, "
            + "volumeType=EBS, mountPath=/mnt/d1)])",
        exception.getMessage());
  }

  @Test
  public void testIsAzureDiskless_WithLocalDisk_ReturnsFalse() {
    // Sizes with local temporary disk (resource disk) - not diskless.
    assertFalse(InstanceType.isAzureDiskless("Standard_DS3_v2"));
    assertFalse(InstanceType.isAzureDiskless("Standard_D2s_v3"));
    assertFalse(InstanceType.isAzureDiskless("Standard_E48_v3"));
    // Suffix containing 'd' (e.g. ds, ads) indicates local disk per Azure naming convention.
    assertFalse(InstanceType.isAzureDiskless("Standard_D4ds_v5"));
  }

  @Test
  public void testIsAzureDiskless_NoLocalDisk_ReturnsTrue() {
    // Sizes with no local temporary disk (diskless).
    assertTrue(InstanceType.isAzureDiskless("Standard_D8ls_v5"));
    assertTrue(InstanceType.isAzureDiskless("Standard_D8s_v5"));
    assertTrue(InstanceType.isAzureDiskless("Standard_D4as_v5"));
    assertTrue(InstanceType.isAzureDiskless("Standard_D4_v5"));
    assertTrue(InstanceType.isAzureDiskless("Standard_E4s_v5"));
    assertTrue(InstanceType.isAzureDiskless("Standard_D4s_v4"));
    assertTrue(InstanceType.isAzureDiskless("Standard_E16bds_v5")); // Ebdsv5 diskless
    assertTrue(InstanceType.isAzureDiskless("Standard_F4s_v5")); // F-series diskless
  }

  @Test
  public void testValidateInstanceTypeSuccess() {
    InstanceTypeDetails details = new InstanceTypeDetails();
    details.setVolumeDetailsList(2, 100, VolumeType.EBS);
    InstanceType instanceType = new InstanceType();
    instanceType.setIdKey(InstanceTypeKey.create("s1", azuProvider.getUuid()));
    instanceType.setNumCores(2.0);
    instanceType.setMemSizeGB(12.0);
    instanceType.setInstanceTypeDetails(details);
    instanceType.save();

    details = new InstanceTypeDetails();
    details.setVolumeDetailsList(2, 100, VolumeType.EBS);
    instanceType = new InstanceType();
    instanceType.setIdKey(InstanceTypeKey.create("s2", azuProvider.getUuid()));
    instanceType.setNumCores(2.0);
    instanceType.setMemSizeGB(12.0);
    instanceType.setInstanceTypeDetails(details);
    instanceType.save();

    details = new InstanceTypeDetails();
    details.setVolumeDetailsList(2, 100, VolumeType.EBS);
    InstanceType logicalInstanceType = new InstanceType();
    details.cloudInstanceTypeCodes = new ArrayList<>();
    details.cloudInstanceTypeCodes.add("s1");
    details.cloudInstanceTypeCodes.add("s2");
    logicalInstanceType.setIdKey(
        InstanceTypeKey.create("logical-instance-type1", azuProvider.getUuid()));
    logicalInstanceType.setNumCores(2.0);
    logicalInstanceType.setMemSizeGB(12.0);
    logicalInstanceType.setInstanceTypeDetails(details);
    InstanceType.validateInstanceType(azuProvider.getUuid(), logicalInstanceType);
  }

  private static List<BaselineDiskLimit> diskLimits(Double throughputMBps, Integer iops) {
    BaselineDiskLimit limit = new BaselineDiskLimit();
    limit.throughputMBps = throughputMBps;
    limit.iops = iops;
    return Collections.singletonList(limit);
  }

  private InstanceTypeDetails loadDetails(String code) {
    return InstanceType.get(defaultProvider.getUuid(), code).getInstanceTypeDetails();
  }

  @Test
  public void testUpdateBaselineDiskLimitsKeepsOtherDetails() {
    defaultDetails.tenancy = Tenancy.Shared;
    defaultDetails.arch = Architecture.x86_64;
    InstanceType.upsert(defaultProvider.getUuid(), "c5.large", 2, 4.0, defaultDetails);
    InstanceType stale = InstanceType.get(defaultProvider.getUuid(), "c5.large");
    // Another writer changes the row after the caller loaded it.
    InstanceType other = InstanceType.get(defaultProvider.getUuid(), "c5.large");
    other.getInstanceTypeDetails().volumeDetailsList.get(0).volumeSizeGB = 500;
    other.save();

    assertTrue(
        InstanceType.updateBaselineDiskLimits(
            stale.getIdKey().getProviderUuid(),
            stale.getInstanceTypeCode(),
            diskLimits(81.25, 4000)));

    InstanceTypeDetails details = loadDetails("c5.large");
    assertEquals(diskLimits(81.25, 4000), details.baselineDiskLimits);
    assertEquals(500, details.volumeDetailsList.get(0).volumeSizeGB.intValue());
    assertEquals(Tenancy.Shared, details.tenancy);
    assertEquals(Architecture.x86_64, details.arch);
  }

  @Test
  public void testUpdateBaselineDiskLimitsReplacesExistingLimits() {
    defaultDetails.baselineDiskLimits = diskLimits(50.0, 3000);
    InstanceType.upsert(defaultProvider.getUuid(), "c5.large", 2, 4.0, defaultDetails);

    assertTrue(
        InstanceType.updateBaselineDiskLimits(
            defaultProvider.getUuid(), "c5.large", diskLimits(81.25, 4000)));

    assertEquals(diskLimits(81.25, 4000), loadDetails("c5.large").baselineDiskLimits);
  }

  @Test
  public void testUpdateBaselineDiskLimitsMissingRow() {
    assertFalse(
        InstanceType.updateBaselineDiskLimits(
            defaultProvider.getUuid(), "c5.large", diskLimits(81.25, 4000)));
  }

  private static BaselineDiskLimit baseline(StorageType storageType, Double mbps, Integer iops) {
    BaselineDiskLimit limit = new BaselineDiskLimit();
    limit.storageType = storageType;
    limit.throughputMBps = mbps;
    limit.iops = iops;
    return limit;
  }

  @Test
  public void testGetBaselineDiskLimitNoStorageTypeEntryAppliesToAll() {
    InstanceTypeDetails details = new InstanceTypeDetails();
    BaselineDiskLimit limit = baseline(null, 287.5, 12000);
    details.baselineDiskLimits = ImmutableList.of(limit);
    assertEquals(limit, details.getBaselineDiskLimit(StorageType.GP3));
    assertEquals(limit, details.getBaselineDiskLimit(StorageType.Premium_LRS));
    assertEquals(limit, details.getBaselineDiskLimit(null));
  }

  @Test
  public void testGetBaselineDiskLimitByStorageType() {
    InstanceTypeDetails details = new InstanceTypeDetails();
    BaselineDiskLimit persistent = baseline(StorageType.Persistent, 240.0, 15000);
    BaselineDiskLimit hyperdisk = baseline(StorageType.Hyperdisk_Balanced, 1200.0, 80000);
    details.baselineDiskLimits = ImmutableList.of(persistent, hyperdisk);
    assertEquals(persistent, details.getBaselineDiskLimit(StorageType.Persistent));
    assertEquals(hyperdisk, details.getBaselineDiskLimit(StorageType.Hyperdisk_Balanced));
    assertNull(details.getBaselineDiskLimit(StorageType.Scratch));
    assertNull(details.getBaselineDiskLimit(null));
  }

  @Test
  public void testGetBaselineDiskLimitPrefersExactStorageType() {
    InstanceTypeDetails details = new InstanceTypeDetails();
    BaselineDiskLimit any = baseline(null, 100.0, 1000);
    BaselineDiskLimit gp3 = baseline(StorageType.GP3, 200.0, 2000);
    details.baselineDiskLimits = ImmutableList.of(any, gp3);
    assertEquals(gp3, details.getBaselineDiskLimit(StorageType.GP3));
    assertEquals(any, details.getBaselineDiskLimit(StorageType.IO1));
  }

  @Test
  public void testGetBaselineDiskLimitEmpty() {
    InstanceTypeDetails details = new InstanceTypeDetails();
    assertNull(details.getBaselineDiskLimit(StorageType.GP3));
    details.baselineDiskLimits = new ArrayList<>();
    assertNull(details.getBaselineDiskLimit(StorageType.GP3));
  }
}
