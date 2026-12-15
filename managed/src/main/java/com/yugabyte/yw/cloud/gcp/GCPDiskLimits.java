// Copyright (c) YugabyteDB, Inc.
package com.yugabyte.yw.cloud.gcp;

import com.fasterxml.jackson.databind.JsonNode;
import com.google.common.annotations.VisibleForTesting;
import com.google.common.collect.ImmutableMap;
import com.google.common.collect.ImmutableSet;
import com.yugabyte.yw.cloud.PublicCloudConstants.StorageType;
import com.yugabyte.yw.models.InstanceType.BaselineDiskLimit;
import com.yugabyte.yw.models.InstanceType.InstanceTypeDetails;
import java.io.InputStream;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;
import java.util.Map;
import java.util.NavigableMap;
import java.util.Set;
import java.util.TreeMap;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.lang3.StringUtils;
import play.libs.Json;

/**
 * Per-instance disk limits of GCP machine types. GCP has no API for them, so they are read from the
 * resource gcp_disk_limits.json, which managed/utils/generate_gcp_disk_limits.py generates from
 * Google's published tables:
 *
 * <ul>
 *   <li>Persistent (zonal pd-ssd): https://cloud.google.com/compute/docs/disks/performance. Read
 *       and write limits are published separately; each entry keeps the lower of the two, so the
 *       value holds for any mix of reads and writes.
 *   <li>Hyperdisk Balanced and Extreme:
 *       https://cloud.google.com/compute/docs/disks/hyperdisk-perf-limits. Hyperdisk is
 *       half-duplex, so one limit is shared by reads and writes.
 * </ul>
 *
 * A lookup tries three tables in order:
 *
 * <ol>
 *   <li>By machine type name ({@code by_name}), for the accelerator, TPU and memory-optimized
 *       families.
 *   <li>By series and vCPU count ({@code metal}), for bare metal machine types. A metal shape can
 *       differ from the non-metal shape with the same vCPU count, so a bare metal machine type
 *       never falls back to the vCPU table.
 *   <li>By series and vCPU count ({@code vcpu}). A series' rows are the single vCPU counts and the
 *       vCPU ranges Google publishes for it. A row covers what it is published for and no more: a
 *       count that falls between two rows gets no limit. Which series are listed is per storage
 *       type.
 * </ol>
 *
 * A machine type for Cluster Director ends in {@code -cd}. Google publishes its own row for some of
 * them, and that row can one day carry different limits from the machine type it is built on, so
 * those rows get their own copy of the three tables, under {@code cluster_director} and keyed
 * without the suffix. A {@code -cd} machine type is looked up there first, and takes the limits of
 * the machine type it is built on when Google publishes no row of its own.
 */
@Slf4j
public final class GCPDiskLimits {

  private static final String RESOURCE = "gcp_disk_limits.json";

  private static final double BYTES_PER_MIB = 1024 * 1024;
  private static final double BYTES_PER_MB = 1_000_000;

  private static final String METAL_SUFFIX = "-metal";
  private static final String CLUSTER_DIRECTOR_SUFFIX = "-cd";
  private static final String CLUSTER_DIRECTOR_TABLES = "cluster_director";
  private static final int NO_MAX = Integer.MAX_VALUE;

  // Shared-core types with no published limits. e2-medium is excluded from this set on purpose
  // as it is the one shared-core type Google gives a pd-ssd row for.
  private static final Set<String> SHARED_CORE_TYPES =
      ImmutableSet.of("e2-micro", "e2-small", "f1-micro", "g1-small");

  private static final Set<StorageType> STORAGE_TYPES =
      ImmutableSet.of(
          StorageType.Persistent, StorageType.Hyperdisk_Balanced, StorageType.Hyperdisk_Extreme);

  @VisibleForTesting static final Tables TABLES = Tables.load();

  @VisibleForTesting
  static final Map<StorageType, Map<String, Limit>> LIMITS_BY_NAME = TABLES.byName;

  @VisibleForTesting
  static final Map<StorageType, Map<String, NavigableMap<Integer, Tier>>> METAL_LIMITS =
      TABLES.metal;

  @VisibleForTesting
  static final Map<StorageType, Map<String, NavigableMap<Integer, Tier>>> VCPU_LIMITS = TABLES.vcpu;

  private GCPDiskLimits() {}

  public static List<BaselineDiskLimit> getBaselineDiskLimits(
      String instanceTypeCode, int numCores) {
    return getBaselineDiskLimits(TABLES, instanceTypeCode, numCores);
  }

  @VisibleForTesting
  static List<BaselineDiskLimit> getBaselineDiskLimits(
      Tables tables, String instanceTypeCode, int numCores) {
    List<BaselineDiskLimit> result = new ArrayList<>();
    if (StringUtils.isBlank(instanceTypeCode)) {
      return result;
    }
    String code = instanceTypeCode.toLowerCase();
    if (SHARED_CORE_TYPES.contains(code)) {
      return result;
    }
    boolean clusterDirector = code.endsWith(CLUSTER_DIRECTOR_SUFFIX);
    code = StringUtils.removeEnd(code, CLUSTER_DIRECTOR_SUFFIX);
    String series = StringUtils.substringBefore(code, "-");
    for (StorageType storageType : STORAGE_TYPES) {
      Limit limit =
          clusterDirector
              ? tables.clusterDirector.lookup(storageType, code, series, numCores)
              : null;
      if (limit == null) {
        limit = tables.lookup(storageType, code, series, numCores);
      }
      if (limit != null) {
        BaselineDiskLimit baseline = new BaselineDiskLimit();
        baseline.storageType = storageType;
        baseline.throughputMBps = limit.throughputMBps;
        baseline.iops = limit.iops;
        result.add(baseline);
      }
    }
    return result;
  }

  /**
   * Returns the limit from the row whose vCPU range contains numCores, or null when the count is
   * outside every row (including gaps between published sizes).
   */
  private static Limit inRow(NavigableMap<Integer, Tier> rows, int numCores) {
    if (rows == null) {
      return null;
    }
    Map.Entry<Integer, Tier> row = rows.floorEntry(numCores);
    if (row == null || numCores > row.getValue().maxVcpus) {
      return null;
    }
    return row.getValue().limit;
  }

  /**
   * Sets one entry per storage type on the details. There is no entry without a storage type,
   * because a GCP baseline depends on the disk type. Returns false if the instance type has no
   * published limits.
   */
  public static boolean setLimits(
      InstanceTypeDetails details, String instanceTypeCode, int numCores) {
    try {
      List<BaselineDiskLimit> limits = getBaselineDiskLimits(instanceTypeCode, numCores);
      details.baselineDiskLimits = limits.isEmpty() ? null : limits;
      return !limits.isEmpty();
    } catch (Exception e) {
      log.warn("Failed to set disk limits of instance type {}", instanceTypeCode, e);
      return false;
    }
  }

  static class Limit {
    final int iops;
    final double throughputMBps;

    Limit(int iops, double throughputMBps) {
      this.iops = iops;
      this.throughputMBps = throughputMBps;
    }
  }

  /**
   * One entry from the GCP instance disk limit table: {@code numCores} in {@code [minVcpus,
   * maxVcpus]} uses {@code limit}.
   */
  static class Tier {
    final int minVcpus;
    final int maxVcpus;
    final Limit limit;

    Tier(int minVcpus, int maxVcpus, Limit limit) {
      this.minVcpus = minVcpus;
      this.maxVcpus = maxVcpus;
      this.limit = limit;
    }
  }

  /** The lookup tables of every storage type, read from {@link #RESOURCE}. */
  @VisibleForTesting
  static class Tables {
    final Map<StorageType, Map<String, Limit>> byName;
    final Map<StorageType, Map<String, NavigableMap<Integer, Tier>>> metal;
    final Map<StorageType, Map<String, NavigableMap<Integer, Tier>>> vcpu;
    final Tables clusterDirector;

    @VisibleForTesting
    Tables(JsonNode root) {
      this(root, null);
    }

    private Tables(JsonNode root, String subtree) {
      ImmutableMap.Builder<StorageType, Map<String, Limit>> byName = ImmutableMap.builder();
      ImmutableMap.Builder<StorageType, Map<String, NavigableMap<Integer, Tier>>> metal =
          ImmutableMap.builder();
      ImmutableMap.Builder<StorageType, Map<String, NavigableMap<Integer, Tier>>> vcpu =
          ImmutableMap.builder();
      for (StorageType storageType : STORAGE_TYPES) {
        JsonNode tables = root.path(storageType.name());
        if (subtree != null) {
          tables = tables.path(subtree);
        }
        byName.put(storageType, readByName(tables.path("by_name")));
        metal.put(storageType, readRows(tables.path("metal")));
        vcpu.put(storageType, readRows(tables.path("vcpu")));
      }
      this.byName = byName.build();
      this.metal = metal.build();
      this.vcpu = vcpu.build();
      this.clusterDirector = subtree == null ? new Tables(root, CLUSTER_DIRECTOR_TABLES) : null;
    }

    Limit lookup(StorageType storageType, String code, String series, int numCores) {
      Limit limit = byName.get(storageType).get(code);
      if (limit != null) {
        return limit;
      }
      if (code.endsWith(METAL_SUFFIX)) {
        return inRow(metal.get(storageType).get(series), numCores);
      }
      return inRow(vcpu.get(storageType).get(series), numCores);
    }

    /** Never throws: a missing or malformed resource leaves every table empty. */
    static Tables load() {
      try (InputStream in = GCPDiskLimits.class.getClassLoader().getResourceAsStream(RESOURCE)) {
        if (in == null) {
          throw new IllegalStateException(RESOURCE + " is not on the classpath");
        }
        return new Tables(Json.mapper().readTree(in));
      } catch (Exception e) {
        log.error("Failed to load GCP disk limits from {}", RESOURCE, e);
        return new Tables(Json.newObject());
      }
    }

    private static Map<String, Limit> readByName(JsonNode node) {
      ImmutableMap.Builder<String, Limit> result = ImmutableMap.builder();
      node.fields()
          .forEachRemaining(entry -> result.put(entry.getKey(), readLimit(entry.getValue())));
      return result.build();
    }

    private static Map<String, NavigableMap<Integer, Tier>> readRows(JsonNode node) {
      ImmutableMap.Builder<String, NavigableMap<Integer, Tier>> result = ImmutableMap.builder();
      node.fields()
          .forEachRemaining(
              entry -> {
                NavigableMap<Integer, Tier> rows = new TreeMap<>();
                for (JsonNode row : entry.getValue()) {
                  JsonNode max = row.get("max_vcpus");
                  int maxVcpus = max != null && max.isNull() ? NO_MAX : intField(row, "max_vcpus");
                  Tier tier = new Tier(intField(row, "min_vcpus"), maxVcpus, readLimit(row));
                  rows.put(tier.minVcpus, tier);
                }
                result.put(entry.getKey(), Collections.unmodifiableNavigableMap(rows));
              });
      return result.build();
    }

    private static Limit readLimit(JsonNode node) {
      double throughput = intField(node, "throughput");
      String unit = node.path("unit").asText();
      switch (unit) {
        case "MiB/s":
          return new Limit(intField(node, "iops"), throughput * BYTES_PER_MIB / BYTES_PER_MB);
        case "MB/s":
          return new Limit(intField(node, "iops"), throughput);
        default:
          throw new IllegalArgumentException("Unknown throughput unit '" + unit + "' in " + node);
      }
    }

    private static int intField(JsonNode node, String field) {
      JsonNode value = node.get(field);
      if (value == null || !value.isInt()) {
        throw new IllegalArgumentException("Missing or non-integer " + field + " in " + node);
      }
      return value.intValue();
    }
  }
}
