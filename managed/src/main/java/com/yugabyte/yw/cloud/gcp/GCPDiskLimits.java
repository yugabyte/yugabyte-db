// Copyright (c) YugabyteDB, Inc.
package com.yugabyte.yw.cloud.gcp;

import com.google.common.annotations.VisibleForTesting;
import com.google.common.collect.ImmutableMap;
import com.google.common.collect.ImmutableSet;
import com.yugabyte.yw.cloud.PublicCloudConstants.StorageType;
import com.yugabyte.yw.models.InstanceType.BaselineDiskLimits;
import com.yugabyte.yw.models.InstanceType.InstanceTypeDetails;
import java.util.EnumMap;
import java.util.Map;
import java.util.NavigableMap;
import java.util.Set;
import java.util.TreeMap;
import org.apache.commons.lang3.StringUtils;

/**
 * Per-instance disk limits of GCP machine types, from Google's published tables:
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
 * Google publishes the limits in four shapes, so a lookup tries four tables in order:
 *
 * <ol>
 *   <li>By machine type name, for the accelerator, TPU and memory-optimized families.
 *   <li>By series and exact vCPU count, for bare metal machine types. These are enumerated rather
 *       than given as ranges, and a metal shape can differ from the non-metal shape with the same
 *       vCPU count (c4d-*-384-metal is 10,000 MiB/s against 12,500 for c4d-*-384), so a metal
 *       machine type never falls back to the vCPU tiers.
 *   <li>By series and exact vCPU count, for the families whose table lists one row per vCPU count.
 *       A count Google never published gets no limit.The classification is per storage type and not
 *       per series.
 *   <li>By series and vCPU tier, for the families Google documents as vCPU ranges, such as n2's
 *       "8-15" row and n4's "Custom N4 types with 10 to 14 vCPUs" row. A tier covers the range it
 *       is published for and no more: the ranges of a series do not have to abut, and a count that
 *       falls between two of them gets no limit.
 * </ol>
 */
public final class GCPDiskLimits {

  private static final double BYTES_PER_MIB = 1024 * 1024;
  private static final double BYTES_PER_MB = 1_000_000;

  private static final String METAL_SUFFIX = "-metal";
  private static final int NO_MAX = Integer.MAX_VALUE;

  // Shared-core types with no published limits. e2-medium is excluded on purpose: it is the one
  // shared-core type Google gives a pd-ssd row for, so it is in PD_SSD_LIMITS_BY_NAME instead.
  private static final Set<String> SHARED_CORE_TYPES =
      ImmutableSet.of("e2-micro", "e2-small", "f1-micro", "g1-small");

  // Series -> lowest vCPU count of the tier -> the tier. Only the series the pd-ssd tab gives as
  // vCPU ranges are here; the ones given one row per vCPU count are in PD_SSD_EXACT_LIMITS.
  private static final Map<String, NavigableMap<Integer, Tier>> PD_SSD_TIER_LIMITS =
      ImmutableMap.<String, NavigableMap<Integer, Tier>>builder()
          .put(
              "n1",
              tiers(
                  tier(1, 1, 15_000, 204),
                  tier(2, 7, 15_000, 240),
                  tier(8, 15, 15_000, 800),
                  tier(16, 31, 25_000, 1_200),
                  tier(32, 63, 60_000, 1_200),
                  tier(64, NO_MAX, 100_000, 1_200)))
          .put(
              "n2",
              tiers(
                  tier(2, 7, 15_000, 240),
                  tier(8, 15, 15_000, 800),
                  tier(16, 31, 25_000, 1_200),
                  tier(32, 63, 60_000, 1_200),
                  tier(64, NO_MAX, 100_000, 1_200)))
          .put(
              "n2d",
              tiers(
                  tier(2, 7, 15_000, 240),
                  tier(8, 15, 15_000, 800),
                  tier(16, 31, 25_000, 1_200),
                  tier(32, 63, 60_000, 1_200),
                  tier(64, NO_MAX, 100_000, 1_200)))
          .put(
              "e2",
              tiers(
                  tier(2, 7, 15_000, 240),
                  tier(8, 15, 15_000, 800),
                  tier(16, 31, 25_000, 1_000),
                  tier(32, NO_MAX, 60_000, 1_000)))
          .put(
              "t2d",
              tiers(
                  tier(1, 1, 15_000, 204),
                  tier(2, 7, 15_000, 240),
                  tier(8, 15, 15_000, 800),
                  tier(16, 31, 25_000, 1_200),
                  tier(32, 60, 60_000, 1_200)))
          .put(
              "t2a",
              tiers(
                  tier(1, 1, 20_000, 204),
                  tier(2, 7, 20_000, 240),
                  tier(8, 15, 25_000, 800),
                  tier(16, 31, 25_000, 1_200),
                  tier(32, 47, 60_000, 1_200),
                  tier(48, 48, 80_000, 1_800)))
          .put(
              "z3",
              tiers(
                  tier(8, 14, 15_000, 240),
                  tier(22, 32, 25_000, 800),
                  tier(44, 44, 60_000, 1_200),
                  tier(88, 88, 80_000, 1_200),
                  tier(176, 176, 80_000, 1_200)))
          .build();

  // Series -> exact vCPU count -> limits. The pd-ssd tab gives these series one row per vCPU count
  // rather than ranges, so a count that is not a row has no published limit.
  private static final Map<String, NavigableMap<Integer, Tier>> PD_SSD_EXACT_LIMITS =
      ImmutableMap.<String, NavigableMap<Integer, Tier>>builder()
          .put(
              "c2",
              shapes(
                  shape(4, 4_000, 240),
                  shape(8, 4_000, 240),
                  shape(16, 4_000, 480),
                  shape(30, 8_000, 480),
                  shape(60, 15_000, 800)))
          .put(
              "c2d",
              shapes(
                  shape(2, 4_080, 245),
                  shape(4, 4_080, 245),
                  shape(8, 4_080, 245),
                  shape(16, 4_590, 245),
                  shape(32, 8_160, 245),
                  shape(56, 8_160, 245),
                  shape(112, 15_300, 408)))
          .put(
              "c3",
              shapes(
                  shape(4, 15_000, 240),
                  shape(8, 15_000, 240),
                  shape(22, 25_000, 800),
                  shape(44, 60_000, 1_200),
                  shape(88, 80_000, 1_200),
                  shape(176, 80_000, 1_200)))
          .put(
              "c3d",
              shapes(
                  shape(4, 15_000, 240),
                  shape(8, 15_000, 800),
                  shape(16, 25_000, 1_200),
                  shape(30, 60_000, 1_200),
                  shape(60, 80_000, 1_200),
                  shape(90, 80_000, 1_200),
                  shape(180, 80_000, 1_200),
                  shape(360, 80_000, 1_200)))
          .build();

  private static final Map<String, Limit> PD_SSD_LIMITS_BY_NAME =
      ImmutableMap.<String, Limit>builder()
          .put("e2-medium", limit(10_000, 200))
          .put("g2-standard-4", limit(15_000, 240))
          .put("g2-standard-8", limit(15_000, 800))
          .put("g2-standard-12", limit(15_000, 800))
          .put("g2-standard-16", limit(25_000, 1_200))
          .put("g2-standard-24", limit(25_000, 1_200))
          .put("g2-standard-32", limit(60_000, 1_200))
          .put("g2-standard-48", limit(60_000, 1_200))
          .put("g2-standard-96", limit(100_000, 1_200))
          .put("m1-megamem-96", limit(100_000, 1_200))
          .put("m1-ultramem-40", limit(60_000, 1_200))
          .put("m1-ultramem-80", limit(70_000, 1_200))
          .put("m1-ultramem-160", limit(70_000, 1_200))
          .put("m2-megamem-416", limit(40_000, 1_200))
          .put("m2-ultramem-208", limit(40_000, 1_200))
          .put("m2-ultramem-416", limit(40_000, 1_200))
          .put("m2-hypermem-416", limit(40_000, 1_200))
          .put("m3-megamem-64", limit(40_000, 1_200))
          .put("m3-megamem-128", limit(80_000, 1_200))
          .put("m3-ultramem-32", limit(40_000, 1_200))
          .put("m3-ultramem-64", limit(40_000, 1_200))
          .put("m3-ultramem-128", limit(80_000, 1_200))
          .put("a2-highgpu-1g", limit(15_000, 800))
          .put("a2-highgpu-2g", limit(25_000, 1_200))
          .put("a2-highgpu-4g", limit(60_000, 1_200))
          .put("a2-highgpu-8g", limit(100_000, 1_200))
          .put("a2-megagpu-16g", limit(100_000, 1_200))
          .put("a2-ultragpu-1g", limit(15_000, 800))
          .put("a2-ultragpu-2g", limit(25_000, 1_200))
          .put("a2-ultragpu-4g", limit(60_000, 1_200))
          .put("a2-ultragpu-8g", limit(100_000, 1_200))
          .put("a3-megagpu-8g", limit(80_000, 1_200))
          .put("a3-highgpu-1g", limit(15_000, 1_200))
          .put("a3-highgpu-2g", limit(30_000, 1_200))
          .put("a3-highgpu-4g", limit(60_000, 1_200))
          .put("a3-highgpu-8g", limit(80_000, 1_200))
          .put("a3-edgegpu-8g", limit(80_000, 1_200))
          .build();

  private static final Map<String, NavigableMap<Integer, Tier>> HYPERDISK_BALANCED_TIER_LIMITS =
      ImmutableMap.<String, NavigableMap<Integer, Tier>>builder()
          .put(
              "n4",
              tiers(
                  tier(2, 2, 30_000, 240),
                  tier(4, 4, 30_000, 240),
                  tier(6, 6, 30_000, 240),
                  tier(8, 8, 30_000, 480),
                  tier(10, 14, 30_000, 480),
                  tier(16, 16, 80_000, 1_200),
                  tier(18, 30, 80_000, 1_200),
                  tier(32, 32, 100_000, 1_600),
                  tier(34, 46, 100_000, 1_600),
                  tier(48, 48, 160_000, 2_400),
                  tier(50, 62, 160_000, 2_400),
                  tier(64, 64, 160_000, 2_400),
                  tier(66, 78, 160_000, 2_400),
                  tier(80, 80, 160_000, 2_400)))
          .put(
              "n4a",
              tiers(
                  tier(1, 1, 15_000, 240),
                  tier(2, 7, 30_000, 240),
                  tier(8, 15, 30_000, 480),
                  tier(16, 31, 80_000, 1_200),
                  tier(32, 47, 100_000, 1_600),
                  tier(48, 64, 160_000, 2_400)))
          .build();

  private static final Map<String, NavigableMap<Integer, Tier>> HYPERDISK_BALANCED_EXACT_LIMITS =
      ImmutableMap.<String, NavigableMap<Integer, Tier>>builder()
          .put(
              "c3",
              shapes(
                  shape(4, 25_000, 400),
                  shape(8, 50_000, 800),
                  shape(22, 120_000, 1_800),
                  shape(44, 160_000, 2_400),
                  shape(88, 160_000, 4_800),
                  shape(176, 160_000, 10_000)))
          .put(
              "c3d",
              shapes(
                  shape(4, 25_000, 400),
                  shape(8, 50_000, 800),
                  shape(16, 75_000, 1_200),
                  shape(30, 75_000, 1_200),
                  shape(60, 160_000, 2_400),
                  shape(90, 160_000, 2_400),
                  shape(180, 160_000, 2_400),
                  shape(360, 160_000, 2_400)))
          .put(
              "c4",
              shapes(
                  shape(2, 50_000, 400),
                  shape(4, 50_000, 400),
                  shape(8, 50_000, 800),
                  shape(16, 100_000, 1_600),
                  shape(24, 100_000, 1_600),
                  shape(32, 100_000, 1_600),
                  shape(48, 160_000, 2_400),
                  shape(96, 240_000, 4_800),
                  shape(144, 240_000, 6_250),
                  shape(192, 320_000, 10_000),
                  shape(288, 320_000, 12_500)))
          .put(
              "c4a",
              shapes(
                  shape(1, 25_000, 400),
                  shape(2, 50_000, 800),
                  shape(4, 50_000, 800),
                  shape(8, 50_000, 1_000),
                  shape(16, 80_000, 1_600),
                  shape(32, 120_000, 2_400),
                  shape(48, 160_000, 3_300),
                  shape(64, 240_000, 4_400),
                  shape(72, 240_000, 5_000)))
          .put(
              "c4d",
              shapes(
                  shape(2, 22_500, 400),
                  shape(4, 50_000, 400),
                  shape(8, 50_000, 800),
                  shape(16, 75_000, 1_200),
                  shape(32, 75_000, 1_600),
                  shape(48, 75_000, 1_600),
                  shape(64, 160_000, 2_400),
                  shape(96, 160_000, 3_125),
                  shape(192, 240_000, 6_250),
                  shape(384, 320_000, 12_500)))
          .put(
              "c4n",
              shapes(
                  shape(2, 50_000, 800),
                  shape(4, 50_000, 800),
                  shape(8, 100_000, 1_600),
                  shape(16, 150_000, 2_800),
                  shape(24, 180_000, 3_200),
                  shape(48, 280_000, 6_250),
                  shape(96, 320_000, 10_000),
                  shape(192, 640_000, 20_000)))
          .put("h4d", shapes(shape(192, 15_000, 240)))
          .put("m2", shapes(shape(208, 100_000, 2_400), shape(416, 100_000, 4_000)))
          .put(
              "m3",
              shapes(
                  shape(32, 160_000, 2_400), shape(64, 160_000, 4_800), shape(128, 160_000, 4_800)))
          .put(
              "m4",
              shapes(
                  shape(16, 100_000, 1_600),
                  shape(28, 100_000, 1_600),
                  shape(32, 120_000, 1_800),
                  shape(56, 160_000, 3_125),
                  shape(64, 180_000, 3_600),
                  shape(112, 240_000, 5_000),
                  shape(224, 320_000, 10_000)))
          .put(
              "m4n",
              shapes(
                  shape(2, 50_000, 800),
                  shape(4, 50_000, 800),
                  shape(8, 100_000, 900),
                  shape(16, 120_000, 1_800),
                  shape(28, 125_000, 3_125),
                  shape(32, 144_000, 3_600),
                  shape(56, 200_000, 6_250),
                  shape(64, 280_000, 7_200),
                  shape(112, 320_000, 10_000),
                  shape(224, 640_000, 20_000)))
          .put(
              "n4d",
              shapes(
                  shape(2, 30_000, 240),
                  shape(4, 30_000, 240),
                  shape(8, 30_000, 480),
                  shape(16, 80_000, 1_200),
                  shape(32, 100_000, 1_600),
                  shape(48, 160_000, 2_400),
                  shape(64, 160_000, 2_400),
                  shape(80, 160_000, 2_400),
                  shape(96, 160_000, 2_400)))
          .put(
              "z3",
              shapes(
                  shape(8, 50_000, 800),
                  shape(14, 100_000, 1_600),
                  shape(16, 100_000, 1_600),
                  shape(22, 120_000, 1_800),
                  shape(32, 160_000, 2_400),
                  shape(44, 160_000, 2_400),
                  shape(88, 160_000, 4_800),
                  shape(176, 160_000, 4_800)))
          .put(
              "z4d",
              shapes(
                  shape(8, 50_000, 800),
                  shape(16, 75_000, 1_200),
                  shape(32, 100_000, 2_100),
                  shape(48, 125_000, 3_200),
                  shape(64, 160_000, 4_200),
                  shape(96, 160_000, 6_250),
                  shape(192, 320_000, 12_500),
                  shape(384, 640_000, 25_000)))
          .put(
              "z4m",
              shapes(
                  shape(16, 75_000, 1_600),
                  shape(32, 100_000, 2_100),
                  shape(48, 125_000, 3_125),
                  shape(192, 320_000, 12_500)))
          .build();

  private static final Map<String, Limit> HYPERDISK_BALANCED_LIMITS_BY_NAME =
      ImmutableMap.<String, Limit>builder()
          .put("a3-edgegpu-8g", limit(160_000, 4_800))
          .put("a3-highgpu-1g", limit(120_000, 1_800))
          .put("a3-highgpu-2g", limit(160_000, 2_400))
          .put("a3-highgpu-4g", limit(160_000, 4_800))
          .put("a3-highgpu-8g", limit(160_000, 4_800))
          .put("a3-megagpu-8g", limit(160_000, 4_800))
          .put("a3-ultragpu-8g", limit(320_000, 10_000))
          .put("a4-highgpu-8g", limit(320_000, 10_000))
          .put("a4x-highgpu-4g", limit(320_000, 10_000))
          .put("a4x-maxgpu-4g-metal", limit(320_000, 12_500))
          .put("ct6e-standard-1t", limit(75_000, 1_200))
          .put("ct6e-standard-4t", limit(160_000, 2_400))
          .put("ct6e-standard-8t", limit(160_000, 2_400))
          .put("tpu7x-standard-4t", limit(320_000, 6_000))
          .put("g4-standard-6", limit(50_000, 400))
          .put("g4-standard-12", limit(50_000, 800))
          .put("g4-standard-24", limit(75_000, 1_200))
          .put("g4-standard-48", limit(75_000, 1_600))
          .put("g4-standard-96", limit(160_000, 2_800))
          .put("g4-standard-192", limit(240_000, 4_800))
          .put("g4-standard-384", limit(320_000, 10_000))
          .put("h3-standard-88", limit(15_000, 240))
          .put("m1-megamem-96", limit(100_000, 4_000))
          .put("m1-ultramem-40", limit(60_000, 1_200))
          .put("m1-ultramem-80", limit(100_000, 2_400))
          .put("m1-ultramem-160", limit(100_000, 4_000))
          .put("x4-24t-1440-metal", limit(160_000, 4_800))
          .put("x4-32t-1920-metal", limit(160_000, 4_800))
          .build();

  private static final Map<String, NavigableMap<Integer, Tier>> HYPERDISK_BALANCED_METAL_LIMITS =
      ImmutableMap.<String, NavigableMap<Integer, Tier>>builder()
          .put("c3", shapes(shape(192, 160_000, 10_000)))
          .put("c4", shapes(shape(288, 320_000, 12_500)))
          .put("c4a", shapes(shape(96, 240_000, 5_000)))
          .put("c4d", shapes(shape(384, 320_000, 10_000)))
          .put("x4", shapes(shape(480, 160_000, 4_800), shape(960, 160_000, 4_800)))
          .put(
              "x5",
              shapes(
                  shape(688, 640_000, 20_000),
                  shape(1376, 640_000, 20_000),
                  shape(2064, 640_000, 20_000)))
          .put("z3", shapes(shape(192, 160_000, 4_800)))
          .put("z4d", shapes(shape(384, 640_000, 25_000)))
          .put("z4m", shapes(shape(192, 320_000, 12_500)))
          .build();

  // Hyperdisk Extreme is only offered on the larger machine types of most series. The table gives
  // every series one row per vCPU count, so there is no tier map for this storage type.
  private static final Map<String, NavigableMap<Integer, Tier>> HYPERDISK_EXTREME_EXACT_LIMITS =
      ImmutableMap.<String, NavigableMap<Integer, Tier>>builder()
          .put("c3", shapes(shape(88, 350_000, 5_000), shape(176, 500_000, 10_000)))
          .put(
              "c3d",
              shapes(
                  shape(60, 350_000, 5_000),
                  shape(90, 350_000, 5_000),
                  shape(180, 350_000, 5_000),
                  shape(360, 350_000, 5_000)))
          .put(
              "c4",
              shapes(
                  shape(96, 350_000, 5_000),
                  shape(144, 350_000, 5_000),
                  shape(192, 500_000, 10_000),
                  shape(288, 500_000, 10_000)))
          .put("c4a", shapes(shape(64, 350_000, 5_000), shape(72, 350_000, 5_000)))
          .put(
              "c4d",
              shapes(
                  shape(64, 350_000, 5_000),
                  shape(96, 350_000, 5_000),
                  shape(192, 350_000, 5_000),
                  shape(384, 500_000, 10_000)))
          .put(
              "c4n",
              shapes(
                  shape(2, 80_000, 1_000),
                  shape(4, 100_000, 1_000),
                  shape(8, 120_000, 1_800),
                  shape(16, 160_000, 3_000),
                  shape(24, 240_000, 4_000),
                  shape(48, 380_000, 8_000),
                  shape(96, 500_000, 12_500),
                  shape(192, 1_000_000, 25_000)))
          .put("m2", shapes(shape(208, 100_000, 3_815), shape(416, 100_000, 3_815)))
          .put("m3", shapes(shape(64, 350_000, 5_000), shape(128, 450_000, 6_870)))
          .put(
              "m4",
              shapes(
                  shape(64, 200_000, 3_600),
                  shape(112, 350_000, 5_000),
                  shape(224, 500_000, 10_000)))
          .put(
              "m4n",
              shapes(
                  shape(2, 80_000, 1_000),
                  shape(4, 100_000, 1_000),
                  shape(8, 120_000, 1_600),
                  shape(16, 160_000, 3_000),
                  shape(28, 280_000, 5_000),
                  shape(32, 320_000, 6_000),
                  shape(56, 400_000, 10_000),
                  shape(64, 420_000, 11_500),
                  shape(112, 500_000, 12_500),
                  shape(224, 1_000_000, 25_000)))
          .put(
              "n2",
              shapes(
                  shape(80, 160_000, 5_000), shape(96, 160_000, 5_000), shape(128, 160_000, 5_000)))
          .put("z3", shapes(shape(88, 350_000, 5_000), shape(176, 350_000, 5_000)))
          .put(
              "z4d",
              shapes(
                  shape(64, 200_000, 5_000),
                  shape(96, 250_000, 6_250),
                  shape(192, 500_000, 12_500),
                  shape(384, 1_000_000, 25_000)))
          .put("z4m", shapes(shape(48, 125_000, 3_125), shape(192, 500_000, 12_500)))
          .build();

  private static final Map<String, Limit> HYPERDISK_EXTREME_LIMITS_BY_NAME =
      ImmutableMap.<String, Limit>builder()
          .put("a3-edgegpu-8g", limit(400_000, 8_000))
          .put("a3-highgpu-4g", limit(350_000, 5_000))
          .put("a3-highgpu-8g", limit(400_000, 8_000))
          .put("a3-megagpu-8g", limit(400_000, 8_000))
          .put("a3-ultragpu-8g", limit(500_000, 10_000))
          .put("a4-highgpu-8g", limit(500_000, 10_000))
          .put("a4x-highgpu-4g", limit(500_000, 12_500))
          .put("a4x-maxgpu-4g-metal", limit(500_000, 12_500))
          .put("g4-standard-96", limit(350_000, 5_000))
          .put("g4-standard-192", limit(350_000, 5_000))
          .put("g4-standard-384", limit(500_000, 10_000))
          .put("x4-1440-24t-metal", limit(400_000, 10_000))
          .put("x4-1920-32t-metal", limit(400_000, 10_000))
          .build();

  private static final Map<String, NavigableMap<Integer, Tier>> HYPERDISK_EXTREME_METAL_LIMITS =
      ImmutableMap.<String, NavigableMap<Integer, Tier>>builder()
          .put("c3", shapes(shape(192, 500_000, 10_000)))
          .put("c4", shapes(shape(288, 500_000, 10_000)))
          .put("c4a", shapes(shape(96, 350_000, 5_000)))
          .put("x4", shapes(shape(480, 400_000, 10_000), shape(960, 400_000, 10_000)))
          .put(
              "x5",
              shapes(
                  shape(688, 1_000_000, 25_000),
                  shape(1376, 1_000_000, 25_000),
                  shape(2064, 1_000_000, 25_000)))
          .put("z3", shapes(shape(192, 500_000, 10_000)))
          .put("z4d", shapes(shape(384, 1_000_000, 25_000)))
          .put("z4m", shapes(shape(192, 500_000, 12_500)))
          .build();

  @VisibleForTesting
  static final Map<StorageType, Map<String, Limit>> LIMITS_BY_NAME =
      ImmutableMap.of(
          StorageType.Persistent, PD_SSD_LIMITS_BY_NAME,
          StorageType.Hyperdisk_Balanced, HYPERDISK_BALANCED_LIMITS_BY_NAME,
          StorageType.Hyperdisk_Extreme, HYPERDISK_EXTREME_LIMITS_BY_NAME);

  @VisibleForTesting
  static final Map<StorageType, Map<String, NavigableMap<Integer, Tier>>> METAL_LIMITS =
      ImmutableMap.of(
          StorageType.Persistent, ImmutableMap.of(),
          StorageType.Hyperdisk_Balanced, HYPERDISK_BALANCED_METAL_LIMITS,
          StorageType.Hyperdisk_Extreme, HYPERDISK_EXTREME_METAL_LIMITS);

  @VisibleForTesting
  static final Map<StorageType, Map<String, NavigableMap<Integer, Tier>>> EXACT_VCPU_LIMITS =
      ImmutableMap.of(
          StorageType.Persistent, PD_SSD_EXACT_LIMITS,
          StorageType.Hyperdisk_Balanced, HYPERDISK_BALANCED_EXACT_LIMITS,
          StorageType.Hyperdisk_Extreme, HYPERDISK_EXTREME_EXACT_LIMITS);

  @VisibleForTesting
  static final Map<StorageType, Map<String, NavigableMap<Integer, Tier>>> TIER_LIMITS =
      ImmutableMap.of(
          StorageType.Persistent, PD_SSD_TIER_LIMITS,
          StorageType.Hyperdisk_Balanced, HYPERDISK_BALANCED_TIER_LIMITS,
          StorageType.Hyperdisk_Extreme, ImmutableMap.of());

  private static final Set<StorageType> STORAGE_TYPES =
      ImmutableSet.of(
          StorageType.Persistent, StorageType.Hyperdisk_Balanced, StorageType.Hyperdisk_Extreme);

  private GCPDiskLimits() {}

  public static Map<StorageType, BaselineDiskLimits> forAllStorageTypes(
      String instanceTypeCode, int numCores) {
    Map<StorageType, BaselineDiskLimits> result = new EnumMap<>(StorageType.class);
    if (StringUtils.isBlank(instanceTypeCode)) {
      return result;
    }
    String code = instanceTypeCode.toLowerCase();
    if (SHARED_CORE_TYPES.contains(code)) {
      return result;
    }
    String series = StringUtils.substringBefore(code, "-");
    for (StorageType storageType : STORAGE_TYPES) {
      Limit limit = lookup(storageType, code, series, numCores);
      if (limit != null) {
        result.put(storageType, limit.toBaselineDiskLimits());
      }
    }
    return result;
  }

  private static Limit lookup(StorageType storageType, String code, String series, int numCores) {
    Limit byName = LIMITS_BY_NAME.get(storageType).get(code);
    if (byName != null) {
      return byName;
    }
    if (code.endsWith(METAL_SUFFIX)) {
      return inRow(METAL_LIMITS.get(storageType).get(series), numCores);
    }
    NavigableMap<Integer, Tier> rows = EXACT_VCPU_LIMITS.get(storageType).get(series);
    return inRow(rows != null ? rows : TIER_LIMITS.get(storageType).get(series), numCores);
  }

  /**
   * Limits of the row that covers the vCPU count, or null when no row does. The rows of a series
   * need not abut: a table written one row per vCPU count leaves every count between two rows
   * uncovered, and even a table of ranges can skip counts, as n4 does between its "Custom N4 types
   * with 10 to 14 vCPUs" and "n4-*-16" rows.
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
   * Sets the limits of each storage type on the details. The instance-wide fields stay null: a GCP
   * baseline depends on the disk type, so readers use baselineDiskLimitsByStorageType. Returns
   * false if the instance type has no published limits.
   */
  public static boolean setLimits(
      InstanceTypeDetails details, String instanceTypeCode, int numCores) {
    Map<StorageType, BaselineDiskLimits> limits = forAllStorageTypes(instanceTypeCode, numCores);
    details.baselineDiskThroughputMBps = null;
    details.baselineDiskIops = null;
    details.baselineDiskLimitsByStorageType = limits.isEmpty() ? null : limits;
    return !limits.isEmpty();
  }

  static class Limit {
    final int iops;
    final int throughputMiBps;

    Limit(int iops, int throughputMiBps) {
      this.iops = iops;
      this.throughputMiBps = throughputMiBps;
    }

    BaselineDiskLimits toBaselineDiskLimits() {
      BaselineDiskLimits limits = new BaselineDiskLimits();
      limits.throughputMBps = throughputMiBps * BYTES_PER_MIB / BYTES_PER_MB;
      limits.iops = iops;
      return limits;
    }
  }

  /**
   * One row of a table, covering the vCPU counts from minVcpus to maxVcpus. A row Google writes as
   * a range, such as n2's "8-15", spans several counts; a row it writes for a single count, such as
   * c4-*-24, has the same value for both bounds.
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

  private static Limit limit(int iops, int throughputMiBps) {
    return new Limit(iops, throughputMiBps);
  }

  private static Tier tier(int minVcpus, int maxVcpus, int iops, int throughputMiBps) {
    return new Tier(minVcpus, maxVcpus, limit(iops, throughputMiBps));
  }

  private static Tier shape(int vcpus, int iops, int throughputMiBps) {
    return tier(vcpus, vcpus, iops, throughputMiBps);
  }

  private static NavigableMap<Integer, Tier> tiers(Tier... rows) {
    NavigableMap<Integer, Tier> result = new TreeMap<>();
    for (Tier row : rows) {
      result.put(row.minVcpus, row);
    }
    return result;
  }

  private static NavigableMap<Integer, Tier> shapes(Tier... rows) {
    return tiers(rows);
  }
}
