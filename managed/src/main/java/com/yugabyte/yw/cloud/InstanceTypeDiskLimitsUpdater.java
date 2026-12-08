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
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.UUID;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.RejectedExecutionException;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.stream.Collectors;
import javax.inject.Inject;
import javax.inject.Singleton;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.collections4.CollectionUtils;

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

  // One thread, so lookups for several providers do not hit the cloud APIs at the same time.
  private final ExecutorService executor;

  // Providers whose backfill finished. A failed cloud call is not recorded, so the next universe
  // creation tries again. A type with no published limits still counts as finished.
  private final Set<UUID> backfillAttempted = ConcurrentHashMap.newKeySet();

  // Providers with a backfill waiting or running, so a burst of creates queues only one.
  private final Set<UUID> backfillQueued = ConcurrentHashMap.newKeySet();

  // Codes waiting for an update, by provider, so repeated refreshes queue one job each.
  private final Map<UUID, Set<String>> pendingUpdates = new ConcurrentHashMap<>();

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
   * Fetches and saves the limits of the given AWS instance types on a background thread, so the
   * cloud calls do not add to the caller's latency. Callers check {@link
   * ProviderConfKeys#storeInstanceTypeDiskLimits} first.
   */
  public void updateAwsInBackground(Provider provider, Set<String> instanceTypeCodes) {
    if (instanceTypeCodes.isEmpty()) {
      return;
    }
    UUID providerUuid = provider.getUuid();
    // Set when no update was pending for the provider. Otherwise the codes join the queued job.
    AtomicBoolean firstPending = new AtomicBoolean();
    pendingUpdates.compute(
        providerUuid,
        (k, pending) -> {
          if (pending == null) {
            firstPending.set(true);
            return new HashSet<>(instanceTypeCodes);
          }
          pending.addAll(instanceTypeCodes);
          return pending;
        });
    if (!firstPending.get()) {
      return;
    }
    boolean queued =
        enqueue(
            "update",
            providerUuid,
            () -> {
              Set<String> codes = pendingUpdates.remove(providerUuid);
              if (codes != null) {
                Provider.maybeGet(providerUuid)
                    .ifPresent(
                        p ->
                            saveAwsLimits(
                                p, InstanceType.getInstanceTypes(providerUuid, codes), true));
              }
            });
    if (!queued) {
      pendingUpdates.remove(providerUuid);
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
   * Fills in limits for the provider's instance types that have none yet. A finished attempt runs
   * once per provider per process. A failed cloud call is retried on the next universe creation.
   */
  @VisibleForTesting
  void backfillMissing(Provider provider) {
    if (backfillAttempted.contains(provider.getUuid())) {
      return;
    }
    try {
      boolean allowUnsupported =
          confGetter.getConfForScope(provider, ProviderConfKeys.allowUnsupportedInstances);
      List<InstanceType> missing =
          InstanceType.findByProvider(provider, confGetter, allowUnsupported).stream()
              .filter(InstanceTypeDiskLimitsUpdater::hasNoLimits)
              .collect(Collectors.toList());
      if (!missing.isEmpty()) {
        if (CloudType.gcp.toString().equals(provider.getCode())) {
          saveGcpLimits(missing);
        } else if (CloudType.aws.toString().equals(provider.getCode())) {
          saveAwsLimits(provider, missing, false);
        } else if (CloudType.azu.toString().equals(provider.getCode())) {
          saveAzureLimits(provider, missing);
        }
      }
      backfillAttempted.add(provider.getUuid());
    } catch (Exception e) {
      log.warn(
          "Failed to backfill disk limits of instance types for provider {}",
          provider.getUuid(),
          e);
    }
  }

  private static boolean hasNoLimits(InstanceType instanceType) {
    InstanceTypeDetails details = instanceType.getInstanceTypeDetails();
    return details != null && CollectionUtils.isEmpty(details.baselineDiskLimits);
  }

  /**
   * Loads the row again right before the limits are set on it, so an edit made to the instance type
   * since it was first loaded is kept. Returns null if the row or its details are gone.
   */
  private static InstanceType reload(InstanceType instanceType) {
    InstanceType current =
        InstanceType.get(
            instanceType.getIdKey().getProviderUuid(), instanceType.getInstanceTypeCode());
    return current == null || current.getInstanceTypeDetails() == null ? null : current;
  }

  /**
   * @param skipResetRows true for types from a pricing refresh. Every completed refresh sets
   *     tenancy on the types it stores, so a null tenancy means another refresh has reset the row
   *     and not yet rewritten it. That refresh queues its own update.
   */
  private void saveAwsLimits(
      Provider provider, List<InstanceType> instanceTypes, boolean skipResetRows) {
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
        if (instanceType == null || entry.getValue().isEmpty()) {
          continue;
        }
        InstanceType current = reload(instanceType);
        if (current == null
            || (skipResetRows && current.getInstanceTypeDetails().tenancy == null)) {
          continue;
        }
        AWSCloudImpl.DiskLimits diskLimits = entry.getValue();
        BaselineDiskLimit baseline = new BaselineDiskLimit();
        baseline.throughputMBps = diskLimits.getThroughputMBps();
        baseline.iops = diskLimits.getIops();
        current.getInstanceTypeDetails().baselineDiskLimits = Collections.singletonList(baseline);
        current.save();
      }
    }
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
      InstanceType current = reload(instanceType);
      if (current != null) {
        current.getInstanceTypeDetails().baselineDiskLimits = limits;
        current.save();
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
        InstanceType current = instanceType == null ? null : reload(instanceType);
        if (current != null) {
          current.getInstanceTypeDetails().baselineDiskLimits =
              Collections.singletonList(entry.getValue());
          current.save();
        }
      }
    }
  }
}
