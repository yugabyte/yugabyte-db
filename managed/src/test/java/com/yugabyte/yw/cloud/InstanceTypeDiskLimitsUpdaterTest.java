// Copyright (c) YugabyteDB, Inc.
package com.yugabyte.yw.cloud;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyString;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.times;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;

import com.google.common.collect.ImmutableMap;
import com.google.common.collect.ImmutableSet;
import com.yugabyte.yw.cloud.PublicCloudConstants.StorageType;
import com.yugabyte.yw.cloud.aws.AWSCloudImpl;
import com.yugabyte.yw.cloud.azu.AZUCloudImpl;
import com.yugabyte.yw.cloud.gcp.GCPDiskLimits;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.PlatformExecutorFactory;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.config.ProviderConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.InstanceType;
import com.yugabyte.yw.models.InstanceType.BaselineDiskLimit;
import com.yugabyte.yw.models.InstanceType.InstanceTypeDetails;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Region;
import java.util.Collections;
import java.util.List;
import java.util.stream.Collectors;
import org.junit.Before;
import org.junit.Test;
import play.libs.Json;

public class InstanceTypeDiskLimitsUpdaterTest extends FakeDBApplication {

  private Customer customer;
  private InstanceTypeDiskLimitsUpdater updater;

  @Before
  public void setUp() {
    customer = ModelFactory.testCustomer();
    updater = app.injector().instanceOf(InstanceTypeDiskLimitsUpdater.class);
    // The flag is off by default.
    mutableConfigFactory
        .globalRuntimeConf()
        .setValue(ProviderConfKeys.storeInstanceTypeDiskLimits.getKey(), "true");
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
    if (throughputMBps != null || iops != null) {
      details.baselineDiskLimits = Collections.singletonList(limits(null, throughputMBps, iops));
    }
    return details;
  }

  private static BaselineDiskLimit limits(
      StorageType storageType, Double throughputMBps, Integer iops) {
    BaselineDiskLimit limits = new BaselineDiskLimit();
    limits.storageType = storageType;
    limits.throughputMBps = throughputMBps;
    limits.iops = iops;
    return limits;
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
    assertEquals(
        Collections.singletonList(limits(null, 287.5, 12000)),
        load(provider, "m5.2xlarge").baselineDiskLimits);
    assertEquals(
        Collections.singletonList(limits(null, 81.25, 4000)),
        load(provider, "c5.large").baselineDiskLimits);
    assertEquals(
        Collections.singletonList(limits(null, 50.0, 3600)),
        load(provider, "m5.large").baselineDiskLimits);
    // findByProvider fills default AWS volumes in memory; they must not be saved.
    assertTrue(load(provider, "c5.large").volumeDetailsList.isEmpty());
  }

  @Test
  public void testBackfillAwsLooksInOtherRegionsOnlyForUnofferedTypes() {
    Provider provider = awsProviderWithRegions("us-west-2", "us-east-1");
    InstanceType.upsert(provider.getUuid(), "c5.large", 2, 4.0, details(null, null));
    InstanceType.upsert(provider.getUuid(), "m5.large", 2, 8.0, details(null, null));
    List<String> regions = regionCodes(provider);
    // m5.large is offered in both regions without published limits; c5.large only in the second.
    when(mockAWSCloudImpl.getInstanceTypeDiskLimits(any(), eq(regions.get(0)), any()))
        .thenReturn(ImmutableMap.of("m5.large", new AWSCloudImpl.DiskLimits(null, null)));
    when(mockAWSCloudImpl.getInstanceTypeDiskLimits(any(), eq(regions.get(1)), any()))
        .thenReturn(
            ImmutableMap.of(
                "c5.large", new AWSCloudImpl.DiskLimits(81.25, 4000),
                "m5.large", new AWSCloudImpl.DiskLimits(null, null)));

    updater.backfillMissing(provider);

    verify(mockAWSCloudImpl)
        .getInstanceTypeDiskLimits(any(), eq(regions.get(1)), eq(ImmutableSet.of("c5.large")));
    assertEquals(
        Collections.singletonList(limits(null, 81.25, 4000)),
        load(provider, "c5.large").baselineDiskLimits);
    // Offered without published limits, so it is marked as looked up.
    assertEquals(Collections.emptyList(), load(provider, "m5.large").baselineDiskLimits);
  }

  @Test
  public void testBackfillAwsContinuesPastFailedRegion() {
    Provider provider = awsProviderWithRegions("us-west-2", "us-east-1");
    InstanceType.upsert(provider.getUuid(), "c5.large", 2, 4.0, details(null, null));
    InstanceType.upsert(provider.getUuid(), "m5.large", 2, 8.0, details(null, null));
    List<String> regions = regionCodes(provider);
    when(mockAWSCloudImpl.getInstanceTypeDiskLimits(any(), eq(regions.get(0)), any()))
        .thenThrow(new RuntimeException("RequestLimitExceeded"));
    when(mockAWSCloudImpl.getInstanceTypeDiskLimits(any(), eq(regions.get(1)), any()))
        .thenReturn(ImmutableMap.of("c5.large", new AWSCloudImpl.DiskLimits(81.25, 4000)));

    updater.backfillMissing(provider);

    assertEquals(
        Collections.singletonList(limits(null, 81.25, 4000)),
        load(provider, "c5.large").baselineDiskLimits);
    // The failed region may offer it, so it is not marked and the next backfill asks again.
    assertNull(load(provider, "m5.large").baselineDiskLimits);

    updater.backfillMissing(provider);

    verify(mockAWSCloudImpl)
        .getInstanceTypeDiskLimits(any(), eq(regions.get(1)), eq(ImmutableSet.of("m5.large")));
  }

  @Test
  public void testBackfillAwsMarksTypesNoRegionOffers() {
    Provider provider = awsProviderWithRegions("us-west-2");
    InstanceType.upsert(provider.getUuid(), "c5.large", 2, 4.0, details(null, null));
    InstanceType.upsert(provider.getUuid(), "m5.large", 2, 8.0, details(null, null));
    when(mockAWSCloudImpl.getInstanceTypeDiskLimits(any(), eq("us-west-2"), any()))
        .thenReturn(ImmutableMap.of("c5.large", new AWSCloudImpl.DiskLimits(81.25, 4000)));

    updater.backfillMissing(provider);
    // A new updater, as after a YBA restart, does not ask the cloud about the marked type again.
    newUpdater(mock(AZUCloudImpl.class)).backfillMissing(provider);

    verify(mockAWSCloudImpl, times(1)).getInstanceTypeDiskLimits(any(), any(), any());
    assertEquals(Collections.emptyList(), load(provider, "m5.large").baselineDiskLimits);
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
    assertNull(load(provider, "c5.large").baselineDiskLimits);
  }

  @Test
  public void testBackfillWithNothingMissingCountsAsFinished() {
    Provider provider = awsProviderWithRegions("us-west-2");
    InstanceType.upsert(provider.getUuid(), "m5.large", 2, 8.0, details(50.0, 3600));

    updater.backfillMissing(provider);
    InstanceType.upsert(provider.getUuid(), "c5.large", 2, 4.0, details(null, null));
    updater.backfillMissing(provider);

    verify(mockAWSCloudImpl, never()).getInstanceTypeDiskLimits(any(), any(), any());
    assertNull(load(provider, "c5.large").baselineDiskLimits);
  }

  @Test
  public void testBackfillWithNoInstanceTypesCountsAsFinished() {
    Provider provider = awsProviderWithRegions("us-west-2");

    updater.backfillMissing(provider);
    InstanceType.upsert(provider.getUuid(), "c5.large", 2, 4.0, details(null, null));
    updater.backfillMissing(provider);

    verify(mockAWSCloudImpl, never()).getInstanceTypeDiskLimits(any(), any(), any());
    assertNull(load(provider, "c5.large").baselineDiskLimits);
  }

  @Test
  public void testBackfillGcpUsesTable() {
    Provider provider = ModelFactory.gcpProvider(customer);
    InstanceType.upsert(provider.getUuid(), "n2-standard-8", 8, 32.0, details(null, null));
    InstanceType.upsert(provider.getUuid(), "c4-standard-8", 8, 30.0, details(null, null));
    InstanceType.upsert(provider.getUuid(), "e2-micro", 2, 1.0, details(null, null));

    updater.backfillMissing(provider);

    assertEquals(
        GCPDiskLimits.getBaselineDiskLimits("n2-standard-8", 8),
        load(provider, "n2-standard-8").baselineDiskLimits);
    assertEquals(
        GCPDiskLimits.getBaselineDiskLimits("c4-standard-8", 8),
        load(provider, "c4-standard-8").baselineDiskLimits);
    // No published limits on GCP keeps null rather than an empty marker.
    assertNull(load(provider, "e2-micro").baselineDiskLimits);
    verify(mockAWSCloudImpl, never()).getInstanceTypeDiskLimits(any(), any(), any());
  }

  @Test
  public void testBackfillGcpSkipsTypesWithStorageTypeLimits() {
    Provider provider = ModelFactory.gcpProvider(customer);
    InstanceTypeDetails known = new InstanceTypeDetails();
    List<BaselineDiskLimit> stored =
        Collections.singletonList(limits(StorageType.Hyperdisk_Balanced, 1.0, 1));
    known.baselineDiskLimits = stored;
    InstanceType.upsert(provider.getUuid(), "c4-standard-8", 8, 30.0, known);

    updater.backfillMissing(provider);

    assertEquals(stored, load(provider, "c4-standard-8").baselineDiskLimits);
  }

  private InstanceTypeDiskLimitsUpdater newUpdater(AZUCloudImpl azuCloudImpl) {
    return new InstanceTypeDiskLimitsUpdater(
        app.injector().instanceOf(RuntimeConfGetter.class),
        azuCloudImpl,
        mockAWSCloudImpl,
        app.injector().instanceOf(PlatformExecutorFactory.class));
  }

  private Provider azuProviderWithRegions(String... regionCodes) {
    Provider provider = ModelFactory.azuProvider(customer);
    for (String regionCode : regionCodes) {
      Region.create(provider, regionCode, regionCode, "default-image");
    }
    return Provider.getOrBadRequest(provider.getUuid());
  }

  // In the order the updater visits them for this provider object.
  private static List<String> regionCodes(Provider provider) {
    return provider.getRegions().stream().map(Region::getCode).collect(Collectors.toList());
  }

  @Test
  public void testBackfillAzureLooksInOtherRegionsOnlyForMissingSizes() {
    Provider provider = azuProviderWithRegions("westus2", "eastus");
    InstanceType.upsert(provider.getUuid(), "Standard_D4s_v3", 4, 16.0, details(null, null));
    InstanceType.upsert(provider.getUuid(), "Standard_E4s_v3", 4, 32.0, details(null, null));
    InstanceType.upsert(provider.getUuid(), "Standard_D8s_v3", 8, 32.0, details(200.0, 12800));
    List<String> regions = regionCodes(provider);
    AZUCloudImpl azuCloudImpl = mock(AZUCloudImpl.class);
    // The first region does not offer Standard_E4s_v3.
    when(azuCloudImpl.getInstanceTypeDiskLimits(any(), eq(regions.get(0)), any()))
        .thenReturn(ImmutableMap.of("Standard_D4s_v3", limits(null, 100.663296, 6400)));
    when(azuCloudImpl.getInstanceTypeDiskLimits(any(), eq(regions.get(1)), any()))
        .thenReturn(ImmutableMap.of("Standard_E4s_v3", limits(null, 201.326592, 12800)));
    InstanceTypeDiskLimitsUpdater azureUpdater = newUpdater(azuCloudImpl);

    azureUpdater.backfillMissing(provider);
    azureUpdater.backfillMissing(provider);

    verify(azuCloudImpl, times(1))
        .getInstanceTypeDiskLimits(
            any(), eq(regions.get(0)), eq(ImmutableSet.of("Standard_D4s_v3", "Standard_E4s_v3")));
    verify(azuCloudImpl, times(1))
        .getInstanceTypeDiskLimits(
            any(), eq(regions.get(1)), eq(ImmutableSet.of("Standard_E4s_v3")));
    assertEquals(
        Collections.singletonList(limits(null, 100.663296, 6400)),
        load(provider, "Standard_D4s_v3").baselineDiskLimits);
    assertEquals(
        Collections.singletonList(limits(null, 201.326592, 12800)),
        load(provider, "Standard_E4s_v3").baselineDiskLimits);
    assertEquals(
        Collections.singletonList(limits(null, 200.0, 12800)),
        load(provider, "Standard_D8s_v3").baselineDiskLimits);
    verify(mockCloudQueryHelper, never()).getInstanceTypes(any(), anyString());
    verify(mockAWSCloudImpl, never()).getInstanceTypeDiskLimits(any(), any(), any());
  }

  @Test
  public void testBackfillAzureStopsOnceAllSizesAreFilled() {
    Provider provider = azuProviderWithRegions("westus2", "eastus");
    InstanceType.upsert(provider.getUuid(), "Standard_D4s_v3", 4, 16.0, details(null, null));
    List<String> regions = regionCodes(provider);
    AZUCloudImpl azuCloudImpl = mock(AZUCloudImpl.class);
    when(azuCloudImpl.getInstanceTypeDiskLimits(any(), eq(regions.get(0)), any()))
        .thenReturn(ImmutableMap.of("Standard_D4s_v3", limits(null, 100.663296, 6400)));
    InstanceTypeDiskLimitsUpdater azureUpdater = newUpdater(azuCloudImpl);

    azureUpdater.backfillMissing(provider);

    verify(azuCloudImpl, times(1)).getInstanceTypeDiskLimits(any(), any(), any());
    assertEquals(
        Collections.singletonList(limits(null, 100.663296, 6400)),
        load(provider, "Standard_D4s_v3").baselineDiskLimits);
  }

  @Test
  public void testBackfillAzureFailureIsSwallowed() {
    Provider provider = ModelFactory.azuProvider(customer);
    Region.create(provider, "westus2", "westus2", "default-image");
    InstanceType.upsert(provider.getUuid(), "Standard_D4s_v3", 4, 16.0, details(null, null));
    AZUCloudImpl azuCloudImpl = mock(AZUCloudImpl.class);
    when(azuCloudImpl.getInstanceTypeDiskLimits(any(), any(), any()))
        .thenThrow(new RuntimeException("SKU listing failed"));
    InstanceTypeDiskLimitsUpdater azureUpdater = newUpdater(azuCloudImpl);

    Provider reloaded = Provider.getOrBadRequest(provider.getUuid());
    azureUpdater.backfillMissing(reloaded);
    azureUpdater.backfillMissing(reloaded);

    verify(azuCloudImpl, times(2)).getInstanceTypeDiskLimits(any(), any(), any());
    assertNull(load(provider, "Standard_D4s_v3").baselineDiskLimits);
    verify(mockCloudQueryHelper, never()).getInstanceTypes(any(), anyString());
  }

  @Test
  public void testBackfillAzureContinuesPastFailedRegion() {
    Provider provider = azuProviderWithRegions("westus2", "eastus");
    InstanceType.upsert(provider.getUuid(), "Standard_D4s_v3", 4, 16.0, details(null, null));
    InstanceType.upsert(provider.getUuid(), "Standard_E4s_v3", 4, 32.0, details(null, null));
    List<String> regions = regionCodes(provider);
    AZUCloudImpl azuCloudImpl = mock(AZUCloudImpl.class);
    when(azuCloudImpl.getInstanceTypeDiskLimits(any(), eq(regions.get(0)), any()))
        .thenThrow(new RuntimeException("SKU listing failed"));
    when(azuCloudImpl.getInstanceTypeDiskLimits(any(), eq(regions.get(1)), any()))
        .thenReturn(ImmutableMap.of("Standard_D4s_v3", limits(null, 100.663296, 6400)));

    newUpdater(azuCloudImpl).backfillMissing(provider);

    assertEquals(
        Collections.singletonList(limits(null, 100.663296, 6400)),
        load(provider, "Standard_D4s_v3").baselineDiskLimits);
    assertNull(load(provider, "Standard_E4s_v3").baselineDiskLimits);
  }

  @Test
  public void testBackfillAzureMarksSizesWithoutLimits() {
    Provider provider = azuProviderWithRegions("westus2");
    InstanceType.upsert(provider.getUuid(), "Standard_D4s_v3", 4, 16.0, details(null, null));
    InstanceType.upsert(provider.getUuid(), "Standard_B2s", 2, 4.0, details(null, null));
    AZUCloudImpl azuCloudImpl = mock(AZUCloudImpl.class);
    when(azuCloudImpl.getInstanceTypeDiskLimits(any(), any(), any()))
        .thenReturn(ImmutableMap.of("Standard_D4s_v3", limits(null, 100.663296, 6400)));

    newUpdater(azuCloudImpl).backfillMissing(provider);
    newUpdater(azuCloudImpl).backfillMissing(provider);

    verify(azuCloudImpl, times(1)).getInstanceTypeDiskLimits(any(), any(), any());
    assertEquals(Collections.emptyList(), load(provider, "Standard_B2s").baselineDiskLimits);
  }

  @Test
  public void testDetailsWithoutLimitsLoadAndAreBackfilled() {
    Provider provider = awsProviderWithRegions("us-west-2");
    // Details stored before the fields existed.
    InstanceTypeDetails oldDetails =
        Json.fromJson(Json.parse("{\"tenancy\": \"Shared\"}"), InstanceTypeDetails.class);
    InstanceType.upsert(provider.getUuid(), "c5.large", 2, 4.0, oldDetails);
    assertNull(load(provider, "c5.large").baselineDiskLimits);
    when(mockAWSCloudImpl.getInstanceTypeDiskLimits(any(), any(), any()))
        .thenReturn(ImmutableMap.of("c5.large", new AWSCloudImpl.DiskLimits(81.25, 4000)));

    updater.backfillMissing(provider);

    InstanceTypeDetails details = load(provider, "c5.large");
    assertEquals(Collections.singletonList(limits(null, 81.25, 4000)), details.baselineDiskLimits);
    assertEquals(PublicCloudConstants.Tenancy.Shared, details.tenancy);
  }

  @Test
  public void testUpdateAwsEmptyTypesSkipsCloudCall() {
    Provider provider = awsProviderWithRegions("us-west-2");
    updater.updateAws(provider, Collections.emptySet());
    verify(mockAWSCloudImpl, never()).getInstanceTypeDiskLimits(any(), any(), any());
  }

  @Test
  public void testUpdateAwsFailureThrows() {
    Provider provider = awsProviderWithRegions("us-west-2");
    InstanceType.upsert(provider.getUuid(), "c5.large", 2, 4.0, details(null, null));
    when(mockAWSCloudImpl.getInstanceTypeDiskLimits(any(), any(), any()))
        .thenThrow(new RuntimeException("UnauthorizedOperation"));

    assertThrows(
        PlatformServiceException.class,
        () -> updater.updateAws(provider, ImmutableSet.of("c5.large")));
    assertNull(load(provider, "c5.large").baselineDiskLimits);
  }

  @Test
  public void testUpdateAwsSucceedsWhenAnotherRegionAnswersEveryType() {
    Provider provider = awsProviderWithRegions("us-west-2", "us-east-1");
    InstanceType.upsert(provider.getUuid(), "c5.large", 2, 4.0, details(null, null));
    List<String> regions = regionCodes(provider);
    when(mockAWSCloudImpl.getInstanceTypeDiskLimits(any(), eq(regions.get(0)), any()))
        .thenThrow(new RuntimeException("RequestLimitExceeded"));
    when(mockAWSCloudImpl.getInstanceTypeDiskLimits(any(), eq(regions.get(1)), any()))
        .thenReturn(ImmutableMap.of("c5.large", new AWSCloudImpl.DiskLimits(81.25, 4000)));

    updater.updateAws(provider, ImmutableSet.of("c5.large"));

    assertEquals(
        Collections.singletonList(limits(null, 81.25, 4000)),
        load(provider, "c5.large").baselineDiskLimits);
  }

  @Test
  public void testUpdateAwsMarksTypesNoRegionOffers() {
    Provider provider = awsProviderWithRegions("us-west-2");
    InstanceType.upsert(provider.getUuid(), "c5.large", 2, 4.0, details(null, null));
    InstanceType.upsert(provider.getUuid(), "m5.large", 2, 8.0, details(null, null));
    when(mockAWSCloudImpl.getInstanceTypeDiskLimits(any(), eq("us-west-2"), any()))
        .thenReturn(ImmutableMap.of("c5.large", new AWSCloudImpl.DiskLimits(81.25, 4000)));

    updater.updateAws(provider, ImmutableSet.of("c5.large", "m5.large"));

    assertEquals(Collections.emptyList(), load(provider, "m5.large").baselineDiskLimits);
  }

  @Test
  public void testUpdateAwsGivesUpAfterMaxFailures() {
    Provider provider = awsProviderWithRegions("us-west-2");
    InstanceType.upsert(provider.getUuid(), "c5.large", 2, 4.0, details(null, null));
    when(mockAWSCloudImpl.getInstanceTypeDiskLimits(any(), any(), any()))
        .thenThrow(new RuntimeException("UnauthorizedOperation"));

    for (int i = 0; i < InstanceTypeDiskLimitsUpdater.MAX_FAILED_ATTEMPTS; i++) {
      assertThrows(
          PlatformServiceException.class,
          () -> updater.updateAws(provider, ImmutableSet.of("c5.large")));
    }
    updater.updateAws(provider, ImmutableSet.of("c5.large"));

    verify(mockAWSCloudImpl, times(InstanceTypeDiskLimitsUpdater.MAX_FAILED_ATTEMPTS))
        .getInstanceTypeDiskLimits(any(), any(), any());
  }

  @Test
  public void testFailuresAreCountedAcrossUpdateAndBackfill() {
    Provider provider = awsProviderWithRegions("us-west-2");
    InstanceType.upsert(provider.getUuid(), "c5.large", 2, 4.0, details(null, null));
    when(mockAWSCloudImpl.getInstanceTypeDiskLimits(any(), any(), any()))
        .thenThrow(new RuntimeException("UnauthorizedOperation"));

    for (int i = 0; i < InstanceTypeDiskLimitsUpdater.MAX_FAILED_ATTEMPTS - 1; i++) {
      assertThrows(
          PlatformServiceException.class,
          () -> updater.updateAws(provider, ImmutableSet.of("c5.large")));
    }
    updater.backfillMissing(provider);
    updater.backfillMissing(provider);
    updater.updateAws(provider, ImmutableSet.of("c5.large"));

    verify(mockAWSCloudImpl, times(InstanceTypeDiskLimitsUpdater.MAX_FAILED_ATTEMPTS))
        .getInstanceTypeDiskLimits(any(), any(), any());
  }

  @Test
  public void testSuccessResetsFailures() {
    Provider provider = awsProviderWithRegions("us-west-2");
    InstanceType.upsert(provider.getUuid(), "c5.large", 2, 4.0, details(null, null));
    when(mockAWSCloudImpl.getInstanceTypeDiskLimits(any(), any(), any()))
        .thenThrow(new RuntimeException("RequestLimitExceeded"))
        .thenThrow(new RuntimeException("RequestLimitExceeded"))
        .thenReturn(ImmutableMap.of("c5.large", new AWSCloudImpl.DiskLimits(81.25, 4000)))
        .thenThrow(new RuntimeException("RequestLimitExceeded"));

    assertThrows(
        PlatformServiceException.class,
        () -> updater.updateAws(provider, ImmutableSet.of("c5.large")));
    assertThrows(
        PlatformServiceException.class,
        () -> updater.updateAws(provider, ImmutableSet.of("c5.large")));
    updater.updateAws(provider, ImmutableSet.of("c5.large"));
    // The count was reset, so two more failures still throw instead of skipping the lookup.
    assertThrows(
        PlatformServiceException.class,
        () -> updater.updateAws(provider, ImmutableSet.of("c5.large")));
    assertThrows(
        PlatformServiceException.class,
        () -> updater.updateAws(provider, ImmutableSet.of("c5.large")));
  }

  @Test
  public void testBackfillSkipsProviderNotReady() {
    Provider provider = awsProviderWithRegions("us-west-2");
    InstanceType.upsert(provider.getUuid(), "c5.large", 2, 4.0, details(null, null));
    provider.setUsabilityState(Provider.UsabilityState.ERROR);
    provider.save();

    updater.backfillMissing(Provider.getOrBadRequest(provider.getUuid()));

    verify(mockAWSCloudImpl, never()).getInstanceTypeDiskLimits(any(), any(), any());
    assertNull(load(provider, "c5.large").baselineDiskLimits);
  }

  @Test
  public void testBackfillInBackground() throws Exception {
    Provider provider = awsProviderWithRegions("us-west-2");
    InstanceType.upsert(provider.getUuid(), "c5.large", 2, 4.0, details(null, null));
    when(mockAWSCloudImpl.getInstanceTypeDiskLimits(any(), eq("us-west-2"), any()))
        .thenReturn(ImmutableMap.of("c5.large", new AWSCloudImpl.DiskLimits(81.25, 4000)));

    updater.backfillMissingInBackground(provider);
    updater.backfillMissingInBackground(provider);
    updater.awaitBackgroundUpdates();

    verify(mockAWSCloudImpl, times(1)).getInstanceTypeDiskLimits(any(), any(), any());
    assertEquals(
        Collections.singletonList(limits(null, 81.25, 4000)),
        load(provider, "c5.large").baselineDiskLimits);
  }

  @Test
  public void testUpdateAws() {
    Provider provider = awsProviderWithRegions("us-west-2");
    InstanceType.upsert(provider.getUuid(), "c5.large", 2, 4.0, details(null, null));
    when(mockAWSCloudImpl.getInstanceTypeDiskLimits(any(), eq("us-west-2"), any()))
        .thenReturn(ImmutableMap.of("c5.large", new AWSCloudImpl.DiskLimits(81.25, 4000)));

    updater.updateAws(provider, ImmutableSet.of("c5.large"));

    assertEquals(
        Collections.singletonList(limits(null, 81.25, 4000)),
        load(provider, "c5.large").baselineDiskLimits);
  }

  @Test
  public void testBackfillAwsIncludesUnsupportedPrefixWhenAllowed() {
    Provider provider = awsProviderWithRegions("us-west-2");
    mutableConfigFactory
        .forProvider(provider)
        .setValue(ProviderConfKeys.allowUnsupportedInstances.getKey(), "true");
    InstanceType.upsert(provider.getUuid(), "x2iedn.xlarge", 4, 128.0, details(null, null));
    when(mockAWSCloudImpl.getInstanceTypeDiskLimits(any(), eq("us-west-2"), any()))
        .thenReturn(ImmutableMap.of("x2iedn.xlarge", new AWSCloudImpl.DiskLimits(150.0, 6000)));

    updater.backfillMissing(provider);

    assertEquals(
        Collections.singletonList(limits(null, 150.0, 6000)),
        load(provider, "x2iedn.xlarge").baselineDiskLimits);
  }

  @Test
  public void testBackfillAwsSkipsUnsupportedPrefixByDefault() {
    Provider provider = awsProviderWithRegions("us-west-2");
    InstanceType.upsert(provider.getUuid(), "x2iedn.xlarge", 4, 128.0, details(null, null));

    updater.backfillMissing(provider);

    verify(mockAWSCloudImpl, never()).getInstanceTypeDiskLimits(any(), any(), any());
    assertNull(load(provider, "x2iedn.xlarge").baselineDiskLimits);
  }
}
