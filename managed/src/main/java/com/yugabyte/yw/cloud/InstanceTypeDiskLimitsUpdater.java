// Copyright (c) YugabyteDB, Inc.
package com.yugabyte.yw.cloud;

import static play.mvc.Http.Status.INTERNAL_SERVER_ERROR;

import com.google.common.annotations.VisibleForTesting;
import com.google.common.util.concurrent.ThreadFactoryBuilder;
import com.yugabyte.yw.cloud.aws.AWSCloudImpl;
import com.yugabyte.yw.cloud.azu.AZUCloudImpl;
import com.yugabyte.yw.cloud.gcp.GCPDiskLimits;
import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.common.PlatformExecutorFactory;
import com.yugabyte.yw.common.PlatformServiceException;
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
 * Fetches baseline disk limits of instance types and saves them. {@link #updateAws} throws when it
 * could not look up every type; the backfill never throws.
 */
@Slf4j
@Singleton
public class InstanceTypeDiskLimitsUpdater {

  // Failed lookups in a row after which a provider is skipped until YBA restarts, whatever
  // triggered them, so obsolete providers are not queried forever.
  @VisibleForTesting static final int MAX_FAILED_ATTEMPTS = 3;

  private final RuntimeConfGetter confGetter;
  private final AZUCloudImpl azuCloudImpl;
  private final AWSCloudImpl awsCloudImpl;

  // One thread, so backfills for several providers do not hit the cloud APIs at the same time.
  private final ExecutorService executor;

  // Providers whose backfill finished. A backfill that left types unanswered because a region
  // failed
  // is not recorded, so the next universe creation tries again for those types.
  private final Set<UUID> backfillAttempted = ConcurrentHashMap.newKeySet();

  // Providers with a backfill waiting or running, so a burst of creates queues only one.
  private final Set<UUID> backfillQueued = ConcurrentHashMap.newKeySet();

  // Failed lookups in a row per provider. A lookup that answers for every type resets it.
  private final Map<UUID, Integer> failedAttempts = new ConcurrentHashMap<>();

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
   * Fetches and saves the limits of the given AWS instance types. Throws if a region failed and
   * some types are still unanswered, unless the provider failed too many times in a row. Callers
   * check {@link ProviderConfKeys#storeInstanceTypeDiskLimits} first.
   */
  public void updateAws(Provider provider, Set<String> instanceTypeCodes) {
    UUID providerUuid = provider.getUuid();
    if (instanceTypeCodes.isEmpty()
        || failedAttempts.getOrDefault(providerUuid, 0) >= MAX_FAILED_ATTEMPTS) {
      return;
    }
    boolean fetchCompleted;
    try {
      fetchCompleted =
          saveAwsLimits(provider, InstanceType.getInstanceTypes(providerUuid, instanceTypeCodes));
    } catch (RuntimeException e) {
      recordFailure(providerUuid);
      throw e;
    }
    if (!fetchCompleted) {
      recordFailure(providerUuid);
      throw new PlatformServiceException(
          INTERNAL_SERVER_ERROR,
          "Failed to fetch disk limits of instance types for provider "
              + providerUuid
              + ". Turn off "
              + ProviderConfKeys.storeInstanceTypeDiskLimits.getKey()
              + " to skip them.");
    }
    failedAttempts.remove(providerUuid);
  }

  /**
   * Runs {@link #backfillMissing} on a background thread, so the cloud calls do not add to the
   * caller's latency. Skips a provider whose backfill is already queued or finished. Callers check
   * {@link ProviderConfKeys#storeInstanceTypeDiskLimits} first.
   */
  public void backfillMissingInBackground(Provider provider) {
    UUID providerUuid = provider.getUuid();
    if (backfillAttempted.contains(providerUuid)
        || failedAttempts.getOrDefault(providerUuid, 0) >= MAX_FAILED_ATTEMPTS
        || !backfillQueued.add(providerUuid)) {
      return;
    }
    try {
      executor.execute(
          () -> {
            try {
              Provider.maybeGet(providerUuid).ifPresent(this::backfillMissing);
            } catch (Exception e) {
              log.warn(
                  "Failed to backfill disk limits of instance types for provider {}",
                  providerUuid,
                  e);
            } finally {
              backfillQueued.remove(providerUuid);
            }
          });
    } catch (RejectedExecutionException e) {
      log.warn("Failed to queue backfill of disk limits for provider {}", providerUuid, e);
      backfillQueued.remove(providerUuid);
    }
  }

  /** Waits for the updates and backfills queued so far to finish. */
  @VisibleForTesting
  public void awaitBackgroundUpdates() throws Exception {
    executor.submit(() -> {}).get(1, TimeUnit.MINUTES);
  }

  /**
   * Fills in limits for the provider's instance types that have not been looked up yet. Runs only
   * for READY providers. A finished attempt runs once per provider per process. A failed one is
   * retried on the next universe creation, until the provider fails too many times in a row.
   */
  @VisibleForTesting
  void backfillMissing(Provider provider) {
    UUID providerUuid = provider.getUuid();
    if (backfillAttempted.contains(providerUuid)
        || failedAttempts.getOrDefault(providerUuid, 0) >= MAX_FAILED_ATTEMPTS) {
      return;
    }
    if (provider.getUsabilityState() != Provider.UsabilityState.READY) {
      log.debug("Skipping disk limits backfill for provider {}: not READY", providerUuid);
      return;
    }
    boolean fetchCompleted = false;
    try {
      fetchCompleted = fillMissing(provider);
    } catch (Exception e) {
      log.warn("Failed to backfill disk limits of instance types for provider {}", providerUuid, e);
    }
    if (fetchCompleted) {
      backfillAttempted.add(providerUuid);
      failedAttempts.remove(providerUuid);
    } else {
      recordFailure(providerUuid);
    }
  }

  private void recordFailure(UUID providerUuid) {
    int failures = failedAttempts.merge(providerUuid, 1, Integer::sum);
    if (failures == MAX_FAILED_ATTEMPTS) {
      log.warn(
          "Disk limit lookups failed {} times in a row for provider {}; skipping them until YBA"
              + " restarts",
          failures,
          providerUuid);
    }
  }

  /** Returns false if a region failed and some types are still unanswered. */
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

  /** Returns false if a region failed and some types are still unanswered. */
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
      remaining.clear();
    }
    return remaining.isEmpty();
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

  /** Returns false if a region failed and some sizes are still unanswered. */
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
      remaining.clear();
    }
    return remaining.isEmpty();
  }
}
