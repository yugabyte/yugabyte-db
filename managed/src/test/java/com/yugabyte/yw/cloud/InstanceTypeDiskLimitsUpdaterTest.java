// Copyright (c) YugabyteDB, Inc.
package com.yugabyte.yw.cloud;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertNull;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyString;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.times;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;

import com.google.common.collect.ImmutableMap;
import com.google.common.collect.ImmutableSet;
import com.yugabyte.yw.cloud.PublicCloudConstants.StorageType;
import com.yugabyte.yw.cloud.aws.AWSCloudImpl;
import com.yugabyte.yw.cloud.gcp.GCPDiskLimits;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.InstanceType;
import com.yugabyte.yw.models.InstanceType.BaselineDiskLimits;
import com.yugabyte.yw.models.InstanceType.InstanceTypeDetails;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Region;
import java.util.Collections;
import java.util.List;
import org.junit.Before;
import org.junit.Test;
import org.mockito.ArgumentCaptor;
import play.libs.Json;

public class InstanceTypeDiskLimitsUpdaterTest extends FakeDBApplication {

  private Customer customer;
  private InstanceTypeDiskLimitsUpdater updater;

  @Before
  public void setUp() {
    customer = ModelFactory.testCustomer();
    updater = app.injector().instanceOf(InstanceTypeDiskLimitsUpdater.class);
  }

  private Provider awsProviderWithRegions(String... regionCodes) {
    Provider provider = ModelFactory.awsProvider(customer);
    for (String regionCode : regionCodes) {
      Region.create(provider, regionCode, regionCode, "default-image");
    }
    return Provider.getOrBadRequest(provider.getUuid());
  }

  private static InstanceTypeDetails details(Double throughputMBps, Integer iops) {
    InstanceTypeDetails details = new InstanceTypeDetails();
    details.baselineDiskThroughputMBps = throughputMBps;
    details.baselineDiskIops = iops;
    return details;
  }

  private static InstanceTypeDetails load(Provider provider, String code) {
    return InstanceType.get(provider.getUuid(), code).getInstanceTypeDetails();
  }

  @Test
  public void testBackfillAwsFillsOnlyMissingTypesOnce() {
    Provider provider = awsProviderWithRegions("us-west-2");
    InstanceType.upsert(provider.getUuid(), "c5.large", 2, 4.0, details(null, null));
    InstanceType.upsert(provider.getUuid(), "m5.2xlarge", 8, 32.0, details(null, null));
    InstanceType.upsert(provider.getUuid(), "m5.large", 2, 8.0, details(50.0, 3600));
    when(mockAWSCloudImpl.getInstanceTypeDiskLimits(any(), eq("us-west-2"), any()))
        .thenReturn(
            ImmutableMap.of(
                "c5.large", new AWSCloudImpl.DiskLimits(81.25, 4000),
                "m5.2xlarge", new AWSCloudImpl.DiskLimits(287.5, 12000)));

    updater.backfillMissing(provider);
    updater.backfillMissing(provider);

    verify(mockAWSCloudImpl, times(1))
        .getInstanceTypeDiskLimits(
            any(), eq("us-west-2"), eq(ImmutableSet.of("c5.large", "m5.2xlarge")));
    assertEquals(287.5, load(provider, "m5.2xlarge").baselineDiskThroughputMBps, 0);
    assertEquals(12000, load(provider, "m5.2xlarge").baselineDiskIops.intValue());
    assertEquals(81.25, load(provider, "c5.large").baselineDiskThroughputMBps, 0);
    assertEquals(50.0, load(provider, "m5.large").baselineDiskThroughputMBps, 0);
  }

  @Test
  public void testBackfillAwsLooksInOtherRegionsOnlyForUnofferedTypes() {
    Provider provider = awsProviderWithRegions("us-west-2", "us-east-1");
    InstanceType.upsert(provider.getUuid(), "c5.large", 2, 4.0, details(null, null));
    InstanceType.upsert(provider.getUuid(), "m5.large", 2, 8.0, details(null, null));
    // m5.large is offered in both regions without published limits; c5.large only in us-east-1.
    when(mockAWSCloudImpl.getInstanceTypeDiskLimits(any(), eq("us-west-2"), any()))
        .thenReturn(ImmutableMap.of("m5.large", new AWSCloudImpl.DiskLimits(null, null)));
    when(mockAWSCloudImpl.getInstanceTypeDiskLimits(any(), eq("us-east-1"), any()))
        .thenReturn(
            ImmutableMap.of(
                "c5.large", new AWSCloudImpl.DiskLimits(81.25, 4000),
                "m5.large", new AWSCloudImpl.DiskLimits(null, null)));

    updater.backfillMissing(provider);

    assertEquals(81.25, load(provider, "c5.large").baselineDiskThroughputMBps, 0);
    assertEquals(4000, load(provider, "c5.large").baselineDiskIops.intValue());
    assertNull(load(provider, "m5.large").baselineDiskThroughputMBps);
    assertNull(load(provider, "m5.large").baselineDiskIops);
  }

  @Test
  public void testBackfillAwsFailureIsSwallowed() {
    Provider provider = awsProviderWithRegions("us-west-2");
    InstanceType.upsert(provider.getUuid(), "c5.large", 2, 4.0, details(null, null));
    when(mockAWSCloudImpl.getInstanceTypeDiskLimits(any(), any(), any()))
        .thenThrow(new RuntimeException("UnauthorizedOperation"));

    updater.backfillMissing(provider);
    updater.backfillMissing(provider);

    verify(mockAWSCloudImpl, times(2)).getInstanceTypeDiskLimits(any(), any(), any());
    assertNull(load(provider, "c5.large").baselineDiskThroughputMBps);
    assertNull(load(provider, "c5.large").baselineDiskIops);
  }

  @Test
  public void testBackfillGcpUsesTable() {
    Provider provider = ModelFactory.gcpProvider(customer);
    InstanceType.upsert(provider.getUuid(), "n2-standard-8", 8, 32.0, details(null, null));
    InstanceType.upsert(provider.getUuid(), "c4-standard-8", 8, 30.0, details(null, null));

    updater.backfillMissing(provider);

    InstanceTypeDetails n2 = load(provider, "n2-standard-8");
    assertNull(n2.baselineDiskThroughputMBps);
    assertNull(n2.baselineDiskIops);
    assertEquals(
        GCPDiskLimits.forAllStorageTypes("n2-standard-8", 8), n2.baselineDiskLimitsByStorageType);
    InstanceTypeDetails c4 = load(provider, "c4-standard-8");
    assertNull(c4.baselineDiskThroughputMBps);
    assertEquals(
        GCPDiskLimits.forAllStorageTypes("c4-standard-8", 8), c4.baselineDiskLimitsByStorageType);
    verify(mockAWSCloudImpl, never()).getInstanceTypeDiskLimits(any(), any(), any());
  }

  @Test
  public void testBackfillGcpSkipsTypesWithStorageTypeLimits() {
    Provider provider = ModelFactory.gcpProvider(customer);
    InstanceTypeDetails known = details(null, null);
    BaselineDiskLimits limits = new BaselineDiskLimits();
    limits.throughputMBps = 1.0;
    limits.iops = 1;
    known.baselineDiskLimitsByStorageType = ImmutableMap.of(StorageType.Hyperdisk_Balanced, limits);
    InstanceType.upsert(provider.getUuid(), "c4-standard-8", 8, 30.0, known);

    updater.backfillMissing(provider);

    assertEquals(
        ImmutableMap.of(StorageType.Hyperdisk_Balanced, limits),
        load(provider, "c4-standard-8").baselineDiskLimitsByStorageType);
  }

  @Test
  public void testBackfillAzureFillsMissingFromSkuListing() {
    Provider provider = ModelFactory.azuProvider(customer);
    Region.create(provider, "westus2", "westus2", "default-image");
    Region.create(provider, "eastus", "eastus", "default-image");
    InstanceType.upsert(provider.getUuid(), "Standard_D4s_v3", 4, 16.0, details(null, null));
    when(mockCloudQueryHelper.getInstanceTypes(any(), anyString()))
        .thenReturn(
            Json.parse(
                "{\"Standard_D4s_v3\": {\"uncachedDiskBytesPerSecond\": 100663296,"
                    + " \"uncachedDiskIops\": 6400}}"));

    Provider reloaded = Provider.getOrBadRequest(provider.getUuid());
    updater.backfillMissing(reloaded);
    updater.backfillMissing(reloaded);

    InstanceTypeDetails details = load(provider, "Standard_D4s_v3");
    assertEquals(100.663296, details.baselineDiskThroughputMBps, 1e-9);
    assertEquals(6400, details.baselineDiskIops.intValue());
    @SuppressWarnings("unchecked")
    ArgumentCaptor<List<Region>> regionsCaptor = ArgumentCaptor.forClass(List.class);
    verify(mockCloudQueryHelper, times(1)).getInstanceTypes(regionsCaptor.capture(), anyString());
    assertEquals(1, regionsCaptor.getValue().size());
    verify(mockAWSCloudImpl, never()).getInstanceTypeDiskLimits(any(), any(), any());
  }

  @Test
  public void testBackfillAzureFailureIsSwallowed() {
    Provider provider = ModelFactory.azuProvider(customer);
    Region.create(provider, "westus2", "westus2", "default-image");
    InstanceType.upsert(provider.getUuid(), "Standard_D4s_v3", 4, 16.0, details(null, null));
    when(mockCloudQueryHelper.getInstanceTypes(any(), anyString()))
        .thenThrow(new RuntimeException("SKU listing failed"));

    Provider reloaded = Provider.getOrBadRequest(provider.getUuid());
    updater.backfillMissing(reloaded);
    updater.backfillMissing(reloaded);

    verify(mockCloudQueryHelper, times(2)).getInstanceTypes(any(), anyString());
    assertNull(load(provider, "Standard_D4s_v3").baselineDiskThroughputMBps);
    assertNull(load(provider, "Standard_D4s_v3").baselineDiskIops);
  }

  @Test
  public void testDetailsWithoutLimitsLoadAndAreBackfilled() {
    Provider provider = awsProviderWithRegions("us-west-2");
    // Details stored before the fields existed.
    InstanceTypeDetails oldDetails =
        Json.fromJson(Json.parse("{\"tenancy\": \"Shared\"}"), InstanceTypeDetails.class);
    InstanceType.upsert(provider.getUuid(), "c5.large", 2, 4.0, oldDetails);
    assertNull(load(provider, "c5.large").baselineDiskThroughputMBps);
    assertNull(load(provider, "c5.large").baselineDiskIops);
    when(mockAWSCloudImpl.getInstanceTypeDiskLimits(any(), any(), any()))
        .thenReturn(ImmutableMap.of("c5.large", new AWSCloudImpl.DiskLimits(81.25, 4000)));

    updater.backfillMissing(provider);

    InstanceTypeDetails details = load(provider, "c5.large");
    assertEquals(81.25, details.baselineDiskThroughputMBps, 0);
    assertEquals(PublicCloudConstants.Tenancy.Shared, details.tenancy);
  }

  @Test
  public void testUpdateAwsEmptyTypesSkipsCloudCall() {
    Provider provider = awsProviderWithRegions("us-west-2");
    updater.updateAws(provider, Collections.emptySet());
    verify(mockAWSCloudImpl, never()).getInstanceTypeDiskLimits(any(), any(), any());
  }
}
