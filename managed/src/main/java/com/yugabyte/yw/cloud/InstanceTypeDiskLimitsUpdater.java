// Copyright (c) YugabyteDB, Inc.
package com.yugabyte.yw.cloud;

import com.yugabyte.yw.cloud.aws.AWSCloudImpl;
import com.yugabyte.yw.cloud.azu.AZUCloudImpl;
import com.yugabyte.yw.cloud.gcp.GCPDiskLimits;
import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.models.InstanceType;
import com.yugabyte.yw.models.InstanceType.BaselineDiskLimit;
import com.yugabyte.yw.models.InstanceType.InstanceTypeDetails;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Region;
import java.util.Collections;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.UUID;
import java.util.concurrent.ConcurrentHashMap;
import java.util.stream.Collectors;
import javax.inject.Inject;
import javax.inject.Singleton;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.collections4.CollectionUtils;

/** Fetches baseline disk limits of instance types and saves them. Never throws. */
@Slf4j
@Singleton
public class InstanceTypeDiskLimitsUpdater {

  private final RuntimeConfGetter confGetter;
  private final AZUCloudImpl azuCloudImpl;
  private final AWSCloudImpl awsCloudImpl;

  // Providers whose backfill finished. A failed cloud call is not recorded, so the next universe
  // creation tries again. A type with no published limits still counts as finished.
  private final Set<UUID> backfillAttempted = ConcurrentHashMap.newKeySet();

  @Inject
  public InstanceTypeDiskLimitsUpdater(
      RuntimeConfGetter confGetter, AZUCloudImpl azuCloudImpl, AWSCloudImpl awsCloudImpl) {
    this.confGetter = confGetter;
    this.azuCloudImpl = azuCloudImpl;
    this.awsCloudImpl = awsCloudImpl;
  }

  public void updateAws(Provider provider, Set<String> instanceTypeCodes) {
    try {
      saveAwsLimits(provider, InstanceType.getInstanceTypes(provider.getUuid(), instanceTypeCodes));
    } catch (Exception e) {
      log.warn(
          "Failed to fetch disk limits of instance types for provider {}", provider.getUuid(), e);
    }
  }

  /**
   * Fills in limits for the provider's instance types that have none yet. A finished attempt runs
   * once per provider per process. A failed cloud call is retried on the next universe creation.
   */
  public void backfillMissing(Provider provider) {
    if (backfillAttempted.contains(provider.getUuid())) {
      return;
    }
    try {
      fillMissing(provider);
      backfillAttempted.add(provider.getUuid());
    } catch (Exception e) {
      log.warn(
          "Failed to backfill disk limits of instance types for provider {}",
          provider.getUuid(),
          e);
    }
  }

  private void fillMissing(Provider provider) {
    Set<String> codes =
        InstanceType.findByProvider(provider, confGetter).stream()
            .map(InstanceType::getInstanceTypeCode)
            .collect(Collectors.toSet());
    if (codes.isEmpty()) {
      return;
    }
    // Reloaded because findByProvider fills default AWS volume details in memory, which must not
    // be saved.
    List<InstanceType> missing =
        InstanceType.getInstanceTypes(provider.getUuid(), codes).stream()
            .filter(InstanceTypeDiskLimitsUpdater::hasNoLimits)
            .collect(Collectors.toList());
    if (missing.isEmpty()) {
      return;
    }
    if (CloudType.gcp.toString().equals(provider.getCode())) {
      saveGcpLimits(missing);
    } else if (CloudType.aws.toString().equals(provider.getCode())) {
      saveAwsLimits(provider, missing);
    } else if (CloudType.azu.toString().equals(provider.getCode())) {
      saveAzureLimits(provider, missing);
    }
  }

  private static boolean hasNoLimits(InstanceType instanceType) {
    InstanceTypeDetails details = instanceType.getInstanceTypeDetails();
    return details != null && CollectionUtils.isEmpty(details.baselineDiskLimits);
  }

  private void saveAwsLimits(Provider provider, List<InstanceType> instanceTypes) {
    Map<String, InstanceType> remaining = new HashMap<>();
    for (InstanceType instanceType : instanceTypes) {
      if (instanceType.getInstanceTypeDetails() != null) {
        remaining.put(instanceType.getInstanceTypeCode(), instanceType);
      }
    }
    if (remaining.isEmpty()) {
      return;
    }
    // Limits do not vary by region. Later regions only cover types the earlier ones lack.
    for (Region region : provider.getRegions()) {
      if (remaining.isEmpty()) {
        break;
      }
      Map<String, AWSCloudImpl.DiskLimits> limits =
          awsCloudImpl.getInstanceTypeDiskLimits(
              provider, region.getCode(), new HashSet<>(remaining.keySet()));
      for (Map.Entry<String, AWSCloudImpl.DiskLimits> entry : limits.entrySet()) {
        InstanceType instanceType = remaining.remove(entry.getKey());
        if (instanceType != null && !entry.getValue().isEmpty()) {
          AWSCloudImpl.DiskLimits diskLimits = entry.getValue();
          BaselineDiskLimit baseline = new BaselineDiskLimit();
          baseline.throughputMBps = diskLimits.getThroughputMBps();
          baseline.iops = diskLimits.getIops();
          instanceType.getInstanceTypeDetails().baselineDiskLimits =
              Collections.singletonList(baseline);
          instanceType.save();
        }
      }
    }
  }

  private void saveGcpLimits(List<InstanceType> instanceTypes) {
    for (InstanceType instanceType : instanceTypes) {
      if (instanceType.getNumCores() != null
          && GCPDiskLimits.setLimits(
              instanceType.getInstanceTypeDetails(),
              instanceType.getInstanceTypeCode(),
              instanceType.getNumCores().intValue())) {
        instanceType.save();
      }
    }
  }

  private void saveAzureLimits(Provider provider, List<InstanceType> instanceTypes) {
    Map<String, InstanceType> remaining = new HashMap<>();
    for (InstanceType instanceType : instanceTypes) {
      if (instanceType.getInstanceTypeDetails() != null) {
        remaining.put(instanceType.getInstanceTypeCode(), instanceType);
      }
    }
    if (remaining.isEmpty()) {
      return;
    }
    // Disk caps do not vary by region, but a region may not offer every size. Later regions only
    // cover sizes the earlier ones lack.
    for (Region region :
        Region.fetchValidRegions(provider.getCustomerUUID(), provider.getUuid(), 0)) {
      if (remaining.isEmpty()) {
        break;
      }
      Map<String, BaselineDiskLimit> limits =
          azuCloudImpl.getInstanceTypeDiskLimits(
              provider, region.getCode(), new HashSet<>(remaining.keySet()));
      for (Map.Entry<String, BaselineDiskLimit> entry : limits.entrySet()) {
        InstanceType instanceType = remaining.remove(entry.getKey());
        if (instanceType != null) {
          instanceType.getInstanceTypeDetails().baselineDiskLimits =
              Collections.singletonList(entry.getValue());
          instanceType.save();
        }
      }
    }
  }
}
