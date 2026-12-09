// Copyright (c) YugabyteDB, Inc.
package com.yugabyte.yw.cloud;

import com.google.common.annotations.VisibleForTesting;
import com.google.common.util.concurrent.ThreadFactoryBuilder;
import com.yugabyte.yw.cloud.aws.AWSCloudImpl;
import com.yugabyte.yw.cloud.azu.AZUCloudImpl;
import com.yugabyte.yw.cloud.gcp.GCPDiskLimits;
import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.common.PlatformExecutorFactory;
import com.yugabyte.yw.common.config.ProviderConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.models.InstanceType;
import com.yugabyte.yw.models.InstanceType.BaselineDiskLimit;
import com.yugabyte.yw.models.InstanceType.InstanceTypeDetails;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Region;
import java.util.Collections;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.UUID;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.RejectedExecutionException;
import java.util.concurrent.TimeUnit;
import java.util.stream.Collectors;
import javax.inject.Inject;
import javax.inject.Singleton;
import lombok.extern.slf4j.Slf4j;

/**
 * Fetches baseline disk limits of instance types and saves them. The update and backfill methods
 * never throw.
 */
@Slf4j
@Singleton
public class InstanceTypeDiskLimitsUpdater {

  private final RuntimeConfGetter confGetter;
  private final AZUCloudImpl azuCloudImpl;
  private final AWSCloudImpl awsCloudImpl;

  // One thread, so backfills for several providers do not hit the cloud APIs at the same time.
  private final ExecutorService executor;

  // Providers whose backfill finished. A backfill that failed in any region is not recorded, so the
  // next universe creation tries again for the types still missing limits.
  private final Set<UUID> backfillAttempted = ConcurrentHashMap.newKeySet();

  // Providers with a backfill waiting or running, so a burst of creates queues only one.
  private final Set<UUID> backfillQueued = ConcurrentHashMap.newKeySet();

  @Inject
  public InstanceTypeDiskLimitsUpdater(
      RuntimeConfGetter confGetter,
      AZUCloudImpl azuCloudImpl,
      AWSCloudImpl awsCloudImpl,
      PlatformExecutorFactory platformExecutorFactory) {
    this.confGetter = confGetter;
    this.azuCloudImpl = azuCloudImpl;
    this.awsCloudImpl = awsCloudImpl;
    this.executor =
        platformExecutorFactory.createFixedExecutor(
            "InstanceTypeDiskLimits",
            1,
            new ThreadFactoryBuilder().setNameFormat("InstanceTypeDiskLimits-%d").build());
  }

  /**
   * Fetches and saves the limits of the given AWS instance types. Callers check {@link
   * ProviderConfKeys#storeInstanceTypeDiskLimits} first.
   */
  public void updateAws(Provider provider, Set<String> instanceTypeCodes) {
    if (instanceTypeCodes.isEmpty()) {
      return;
    }
    try {
      saveAwsLimits(provider, InstanceType.getInstanceTypes(provider.getUuid(), instanceTypeCodes));
    } catch (Exception e) {
      log.warn(
          "Failed to update disk limits of instance types for provider {}", provider.getUuid(), e);
    }
  }

  /**
   * Runs {@link #backfillMissing} on a background thread, so the cloud calls do not add to the
   * caller's latency. Skips a provider whose backfill is already queued or finished. Callers check
   * {@link ProviderConfKeys#storeInstanceTypeDiskLimits} first.
   */
  public void backfillMissingInBackground(Provider provider) {
    UUID providerUuid = provider.getUuid();
    if (backfillAttempted.contains(providerUuid) || !backfillQueued.add(providerUuid)) {
      return;
    }
    boolean queued =
        enqueue(
            "backfill",
            providerUuid,
            () -> {
              try {
                Provider.maybeGet(providerUuid).ifPresent(this::backfillMissing);
              } finally {
                backfillQueued.remove(providerUuid);
              }
            });
    if (!queued) {
      backfillQueued.remove(providerUuid);
    }
  }

  /** Queues the work on the executor. Returns false if the executor rejected it. */
  private boolean enqueue(String action, UUID providerUuid, Runnable work) {
    try {
      executor.execute(
          () -> {
            try {
              work.run();
            } catch (Exception e) {
              log.warn(
                  "Failed to {} disk limits of instance types for provider {}",
                  action,
                  providerUuid,
                  e);
            }
          });
      return true;
    } catch (RejectedExecutionException e) {
      log.warn("Failed to queue {} of disk limits for provider {}", action, providerUuid, e);
      return false;
    }
  }

  /** Waits for the updates and backfills queued so far to finish. */
  @VisibleForTesting
  public void awaitBackgroundUpdates() throws Exception {
    executor.submit(() -> {}).get(1, TimeUnit.MINUTES);
  }

  /**
   * Fills in limits for the provider's instance types that have not been looked up yet. A finished
   * attempt runs once per provider per process. A failed one is retried on the next universe
   * creation.
   */
  @VisibleForTesting
  void backfillMissing(Provider provider) {
    if (backfillAttempted.contains(provider.getUuid())) {
      return;
    }
    try {
      if (fillMissing(provider)) {
        backfillAttempted.add(provider.getUuid());
      }
    } catch (Exception e) {
      log.warn(
          "Failed to backfill disk limits of instance types for provider {}",
          provider.getUuid(),
          e);
    }
  }

  /** Returns false if the lookup failed in a region, so some types may still lack limits. */
  private boolean fillMissing(Provider provider) {
    boolean allowUnsupported =
        confGetter.getConfForScope(provider, ProviderConfKeys.allowUnsupportedInstances);
    List<InstanceType> missing =
        InstanceType.findByProvider(provider, confGetter, allowUnsupported).stream()
            .filter(InstanceTypeDiskLimitsUpdater::notLookedUp)
            .collect(Collectors.toList());
    if (missing.isEmpty()) {
      return true;
    }
    if (CloudType.gcp.toString().equals(provider.getCode())) {
      saveGcpLimits(missing);
    } else if (CloudType.aws.toString().equals(provider.getCode())) {
      return saveAwsLimits(provider, missing);
    } else if (CloudType.azu.toString().equals(provider.getCode())) {
      return saveAzureLimits(provider, missing);
    }
    return true;
  }

  private static boolean notLookedUp(InstanceType instanceType) {
    InstanceTypeDetails details = instanceType.getInstanceTypeDetails();
    return details != null && details.baselineDiskLimits == null;
  }

  private static void saveLimits(
      UUID providerUuid, String instanceTypeCode, List<BaselineDiskLimit> limits) {
    if (!InstanceType.updateBaselineDiskLimits(providerUuid, instanceTypeCode, limits)) {
      log.debug(
          "Did not save disk limits of instance type {} for provider {}: the type is gone or has"
              + " no details",
          instanceTypeCode,
          providerUuid);
    }
  }

  /** Returns false if the lookup failed in a region, so some types may still lack limits. */
  private boolean saveAwsLimits(Provider provider, List<InstanceType> instanceTypes) {
    if (provider.getRegions().isEmpty()) {
      return true;
    }
    Set<String> remaining =
        instanceTypes.stream()
            .filter(instanceType -> instanceType.getInstanceTypeDetails() != null)
            .map(InstanceType::getInstanceTypeCode)
            .collect(Collectors.toCollection(HashSet::new));
    boolean regionFailed = false;
    // Limits do not vary by region. Later regions only cover types the earlier ones lack.
    for (Region region : provider.getRegions()) {
      if (remaining.isEmpty()) {
        break;
      }
      Map<String, AWSCloudImpl.DiskLimits> limits;
      try {
        limits =
            awsCloudImpl.getInstanceTypeDiskLimits(
                provider, region.getCode(), new HashSet<>(remaining));
      } catch (Exception e) {
        log.warn(
            "Failed to fetch disk limits of instance types for provider {} in region {}",
            provider.getUuid(),
            region.getCode(),
            e);
        regionFailed = true;
        continue;
      }
      for (Map.Entry<String, AWSCloudImpl.DiskLimits> entry : limits.entrySet()) {
        if (!remaining.remove(entry.getKey())) {
          continue;
        }
        AWSCloudImpl.DiskLimits diskLimits = entry.getValue();
        // A type the region offers without published limits gets an empty list.
        List<BaselineDiskLimit> baselineLimits = Collections.emptyList();
        if (!diskLimits.isEmpty()) {
          BaselineDiskLimit baseline = new BaselineDiskLimit();
          baseline.throughputMBps = diskLimits.getThroughputMBps();
          baseline.iops = diskLimits.getIops();
          baselineLimits = Collections.singletonList(baseline);
        }
        saveLimits(provider.getUuid(), entry.getKey(), baselineLimits);
      }
    }

    if (!regionFailed) {
      for (String code : remaining) {
        saveLimits(provider.getUuid(), code, Collections.emptyList());
      }
    }
    return !regionFailed;
  }

  private void saveGcpLimits(List<InstanceType> instanceTypes) {
    for (InstanceType instanceType : instanceTypes) {
      if (instanceType.getNumCores() == null) {
        continue;
      }
      List<BaselineDiskLimit> limits =
          GCPDiskLimits.getBaselineDiskLimits(
              instanceType.getInstanceTypeCode(), instanceType.getNumCores().intValue());
      if (limits.isEmpty()) {
        continue;
      }
      saveLimits(
          instanceType.getIdKey().getProviderUuid(), instanceType.getInstanceTypeCode(), limits);
    }
  }

  /** Returns false if the lookup failed in a region, so some sizes may still lack limits. */
  private boolean saveAzureLimits(Provider provider, List<InstanceType> instanceTypes) {
    if (provider.getRegions().isEmpty()) {
      return true;
    }
    Set<String> remaining =
        instanceTypes.stream()
            .filter(instanceType -> instanceType.getInstanceTypeDetails() != null)
            .map(InstanceType::getInstanceTypeCode)
            .collect(Collectors.toCollection(HashSet::new));
    boolean regionFailed = false;
    // Later regions only cover sizes the earlier ones lack.
    for (Region region : provider.getRegions()) {
      if (remaining.isEmpty()) {
        break;
      }
      Map<String, BaselineDiskLimit> limits;
      try {
        limits =
            azuCloudImpl.getInstanceTypeDiskLimits(
                provider, region.getCode(), new HashSet<>(remaining));
      } catch (Exception e) {
        log.warn(
            "Failed to fetch disk limits of instance types for provider {} in region {}",
            provider.getUuid(),
            region.getCode(),
            e);
        regionFailed = true;
        continue;
      }
      for (Map.Entry<String, BaselineDiskLimit> entry : limits.entrySet()) {
        if (remaining.remove(entry.getKey())) {
          saveLimits(
              provider.getUuid(), entry.getKey(), Collections.singletonList(entry.getValue()));
        }
      }
    }

    if (!regionFailed) {
      for (String code : remaining) {
        saveLimits(provider.getUuid(), code, Collections.emptyList());
      }
    }
    return !regionFailed;
  }
}
