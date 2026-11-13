// Copyright (c) YugabyteDB, Inc.
package com.yugabyte.yw.cloud.gcp;

import static java.util.stream.Collectors.toSet;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertTrue;

import com.google.common.collect.ImmutableSet;
import com.yugabyte.yw.cloud.PublicCloudConstants.StorageType;
import com.yugabyte.yw.models.InstanceType.BaselineDiskLimit;
import com.yugabyte.yw.models.InstanceType.InstanceTypeDetails;
import java.util.Collections;
import java.util.Map;
import java.util.NavigableMap;
import java.util.Set;
import org.junit.Test;

public class GCPDiskLimitsTest {

  private static final double MIB_TO_MB = 1.048576;

  private static BaselineDiskLimit forStorageType(
      String instanceType, int numCores, StorageType storageType) {
    return GCPDiskLimits.forAllStorageTypes(instanceType, numCores).stream()
        .filter(limits -> limits.storageType == storageType)
        .findFirst()
        .orElse(null);
  }

  private static Set<StorageType> storageTypesOf(String instanceType, int numCores) {
    return GCPDiskLimits.forAllStorageTypes(instanceType, numCores).stream()
        .map(limits -> limits.storageType)
        .collect(toSet());
  }

  private static void assertLimits(
      String instanceType,
      int numCores,
      StorageType storageType,
      int expectedIops,
      int expectedMiBps) {
    BaselineDiskLimit limits = forStorageType(instanceType, numCores, storageType);
    assertEquals(instanceType, expectedIops, limits.iops.intValue());
    assertEquals(instanceType, expectedMiBps * MIB_TO_MB, limits.throughputMBps, 1e-9);
  }

  private static void assertNoLimits(String instanceType, int numCores, StorageType storageType) {
    assertNull(instanceType, forStorageType(instanceType, numCores, storageType));
  }

  @Test
  public void testPersistentN2Tiers() {
    assertLimits("n2-standard-2", 2, StorageType.Persistent, 15_000, 240);
    assertLimits("n2-standard-4", 4, StorageType.Persistent, 15_000, 240);
    assertLimits("n2-standard-8", 8, StorageType.Persistent, 15_000, 800);
    assertLimits("n2-highmem-16", 16, StorageType.Persistent, 25_000, 1_200);
    assertLimits("n2-standard-32", 32, StorageType.Persistent, 60_000, 1_200);
    assertLimits("n2-standard-128", 128, StorageType.Persistent, 100_000, 1_200);
  }

  @Test
  public void testPersistentOtherSeries() {
    assertLimits("n1-standard-1", 1, StorageType.Persistent, 15_000, 204);
    assertLimits("n2d-standard-48", 48, StorageType.Persistent, 60_000, 1_200);
    assertLimits("e2-standard-16", 16, StorageType.Persistent, 25_000, 1_000);
    assertLimits("c2d-standard-8", 8, StorageType.Persistent, 4_080, 245);
    assertLimits("c2-standard-60", 60, StorageType.Persistent, 15_000, 800);
    assertLimits("c3-standard-22", 22, StorageType.Persistent, 25_000, 800);
    assertLimits("c3d-standard-8", 8, StorageType.Persistent, 15_000, 800);
    assertLimits("t2d-standard-60", 60, StorageType.Persistent, 60_000, 1_200);
  }

  @Test
  public void testPersistentAcceleratorFamilies() {
    assertLimits("a2-ultragpu-1g", 12, StorageType.Persistent, 15_000, 800);
    assertLimits("a2-ultragpu-8g", 96, StorageType.Persistent, 100_000, 1_200);
    assertLimits("a2-highgpu-4g", 48, StorageType.Persistent, 60_000, 1_200);
    assertLimits("a2-megagpu-16g", 96, StorageType.Persistent, 100_000, 1_200);
    assertLimits("a3-megagpu-8g", 208, StorageType.Persistent, 80_000, 1_200);
    assertLimits("a3-highgpu-1g", 26, StorageType.Persistent, 15_000, 1_200);
    assertLimits("a3-highgpu-8g", 208, StorageType.Persistent, 80_000, 1_200);
    assertLimits("a3-edgegpu-8g", 208, StorageType.Persistent, 80_000, 1_200);
    assertLimits("a3-highgpu-8g", 208, StorageType.Hyperdisk_Balanced, 160_000, 4_800);
  }

  @Test
  public void testHyperdiskBalanced() {
    assertLimits("c3-standard-8", 8, StorageType.Hyperdisk_Balanced, 50_000, 800);
    assertLimits("c3-standard-176", 176, StorageType.Hyperdisk_Balanced, 160_000, 10_000);
    assertLimits("c4-standard-2", 2, StorageType.Hyperdisk_Balanced, 50_000, 400);
    assertLimits("c4-highmem-24", 24, StorageType.Hyperdisk_Balanced, 100_000, 1_600);
    assertLimits("n4-standard-4", 4, StorageType.Hyperdisk_Balanced, 30_000, 240);
    assertLimits("n4-standard-16", 16, StorageType.Hyperdisk_Balanced, 80_000, 1_200);
    assertLimits("c4d-standard-2", 2, StorageType.Hyperdisk_Balanced, 22_500, 400);
  }

  @Test
  public void testHyperdiskExtreme() {
    assertLimits("c3-standard-88", 88, StorageType.Hyperdisk_Extreme, 350_000, 5_000);
    assertLimits("c3-highmem-176", 176, StorageType.Hyperdisk_Extreme, 500_000, 10_000);
    assertLimits("n2-standard-80", 80, StorageType.Hyperdisk_Extreme, 160_000, 5_000);
    assertNoLimits("c3-standard-44", 44, StorageType.Hyperdisk_Extreme);
  }

  @Test
  public void testExactVcpuSeriesRejectUnpublishedCounts() {
    assertNoLimits("c2d-standard-3", 3, StorageType.Persistent);
    assertNoLimits("c2d-standard-64", 64, StorageType.Persistent);
    assertNoLimits("c2-standard-5", 5, StorageType.Persistent);
    assertNoLimits("c3-standard-100", 100, StorageType.Persistent);
    assertNoLimits("c3d-standard-45", 45, StorageType.Persistent);
    assertNoLimits("c3d-standard-120", 120, StorageType.Hyperdisk_Extreme);
    assertNoLimits("n2-standard-100", 100, StorageType.Hyperdisk_Extreme);
    assertNoLimits("c4-standard-64", 64, StorageType.Hyperdisk_Balanced);
  }

  @Test
  public void testExactVcpuSeriesPublishedRows() {
    assertLimits("c2-standard-8", 8, StorageType.Persistent, 4_000, 240);
    assertLimits("c2d-standard-4", 4, StorageType.Persistent, 4_080, 245);
    assertLimits("c2d-standard-56", 56, StorageType.Persistent, 8_160, 245);
    assertLimits("c3-standard-8", 8, StorageType.Persistent, 15_000, 240);
    assertLimits("c3-standard-176", 176, StorageType.Persistent, 80_000, 1_200);
    assertLimits("c3d-standard-90", 90, StorageType.Persistent, 80_000, 1_200);
    assertLimits("c3d-standard-180", 180, StorageType.Persistent, 80_000, 1_200);
    assertLimits("c3d-standard-360", 360, StorageType.Persistent, 80_000, 1_200);

    assertLimits("c3d-standard-30", 30, StorageType.Hyperdisk_Balanced, 75_000, 1_200);
    assertLimits("c3d-standard-360", 360, StorageType.Hyperdisk_Balanced, 160_000, 2_400);
    assertLimits("c4-standard-4", 4, StorageType.Hyperdisk_Balanced, 50_000, 400);
    assertLimits("c4-standard-24", 24, StorageType.Hyperdisk_Balanced, 100_000, 1_600);
    assertLimits("c4-standard-32", 32, StorageType.Hyperdisk_Balanced, 100_000, 1_600);
    assertLimits("c4a-standard-4", 4, StorageType.Hyperdisk_Balanced, 50_000, 800);
    assertLimits("c4d-standard-48", 48, StorageType.Hyperdisk_Balanced, 75_000, 1_600);
    assertLimits("c4n-standard-4", 4, StorageType.Hyperdisk_Balanced, 50_000, 800);
    assertLimits("m3-ultramem-128", 128, StorageType.Hyperdisk_Balanced, 160_000, 4_800);
    assertLimits("m4-megamem-28", 28, StorageType.Hyperdisk_Balanced, 100_000, 1_600);
    assertLimits("m4n-standard-4", 4, StorageType.Hyperdisk_Balanced, 50_000, 800);
    assertLimits("n4d-standard-4", 4, StorageType.Hyperdisk_Balanced, 30_000, 240);
    assertLimits("n4d-standard-64", 64, StorageType.Hyperdisk_Balanced, 160_000, 2_400);
    assertLimits("n4d-standard-96", 96, StorageType.Hyperdisk_Balanced, 160_000, 2_400);
    assertLimits("z3-highmem-16", 16, StorageType.Hyperdisk_Balanced, 100_000, 1_600);
    assertLimits("z3-highmem-44", 44, StorageType.Hyperdisk_Balanced, 160_000, 2_400);
    assertLimits("z3-highmem-176", 176, StorageType.Hyperdisk_Balanced, 160_000, 4_800);

    assertLimits("c3d-standard-90", 90, StorageType.Hyperdisk_Extreme, 350_000, 5_000);
    assertLimits("c3d-standard-360", 360, StorageType.Hyperdisk_Extreme, 350_000, 5_000);
    assertLimits("c4-standard-144", 144, StorageType.Hyperdisk_Extreme, 350_000, 5_000);
    assertLimits("c4-standard-288", 288, StorageType.Hyperdisk_Extreme, 500_000, 10_000);
    assertLimits("c4a-standard-72", 72, StorageType.Hyperdisk_Extreme, 350_000, 5_000);
    assertLimits("c4d-standard-96", 96, StorageType.Hyperdisk_Extreme, 350_000, 5_000);
    assertLimits("c4d-standard-192", 192, StorageType.Hyperdisk_Extreme, 350_000, 5_000);
    assertLimits("m2-ultramem-416", 416, StorageType.Hyperdisk_Extreme, 100_000, 3_815);
    assertLimits("n2-standard-96", 96, StorageType.Hyperdisk_Extreme, 160_000, 5_000);
    assertLimits("n2-standard-128", 128, StorageType.Hyperdisk_Extreme, 160_000, 5_000);
    assertLimits("z3-highmem-176", 176, StorageType.Hyperdisk_Extreme, 350_000, 5_000);
  }

  @Test
  public void testTierSeriesMatchOnTheRange() {
    assertLimits("n2-custom-6-30720", 6, StorageType.Persistent, 15_000, 240);
    assertLimits("e2-standard-20", 20, StorageType.Persistent, 25_000, 1_000);
    assertLimits("n1-standard-1", 1, StorageType.Persistent, 15_000, 204);
    assertLimits("t2a-standard-48", 48, StorageType.Persistent, 80_000, 1_800);
    assertLimits("z3-highmem-14", 14, StorageType.Persistent, 15_000, 240);
    assertLimits("n4-custom-12-65536", 12, StorageType.Hyperdisk_Balanced, 30_000, 480);
    assertLimits("n4a-standard-3", 3, StorageType.Hyperdisk_Balanced, 30_000, 240);
  }

  @Test
  public void testTierSeriesRejectCountsBetweenTheRanges() {
    assertNoLimits("n4-standard-9", 9, StorageType.Hyperdisk_Balanced);
    assertNoLimits("n4-custom-15-65536", 15, StorageType.Hyperdisk_Balanced);
    assertNoLimits("n4-standard-17", 17, StorageType.Hyperdisk_Balanced);
    assertNoLimits("n4-standard-47", 47, StorageType.Hyperdisk_Balanced);
    assertNoLimits("n4-standard-79", 79, StorageType.Hyperdisk_Balanced);
    assertNoLimits("n4-standard-96", 96, StorageType.Hyperdisk_Balanced);
    assertNoLimits("n4a-standard-80", 80, StorageType.Hyperdisk_Balanced);
    assertNoLimits("t2a-standard-60", 60, StorageType.Persistent);
    assertNoLimits("z3-highmem-16", 16, StorageType.Persistent);
    assertNoLimits("z3-highmem-45", 45, StorageType.Persistent);
  }

  @Test
  public void testTierSeriesMatchTheRangeEdges() {
    assertLimits("n4-standard-8", 8, StorageType.Hyperdisk_Balanced, 30_000, 480);
    assertLimits("n4-custom-10-65536", 10, StorageType.Hyperdisk_Balanced, 30_000, 480);
    assertLimits("n4-custom-14-65536", 14, StorageType.Hyperdisk_Balanced, 30_000, 480);
    assertLimits("n4-standard-80", 80, StorageType.Hyperdisk_Balanced, 160_000, 2_400);
    assertLimits("n4a-standard-64", 64, StorageType.Hyperdisk_Balanced, 160_000, 2_400);
    assertLimits("n4a-custom-15-65536", 15, StorageType.Hyperdisk_Balanced, 30_000, 480);
    assertLimits("z3-highmem-32", 32, StorageType.Persistent, 25_000, 800);
    assertLimits("z3-highmem-176", 176, StorageType.Persistent, 80_000, 1_200);
    assertLimits("n2-standard-128", 128, StorageType.Persistent, 100_000, 1_200);
  }

  @Test
  public void testLookupByMachineTypeName() {
    assertLimits("m1-ultramem-40", 40, StorageType.Persistent, 60_000, 1_200);
    assertLimits("m1-megamem-96", 96, StorageType.Persistent, 100_000, 1_200);
    assertLimits("m2-ultramem-208", 208, StorageType.Persistent, 40_000, 1_200);
    assertLimits("m3-ultramem-128", 128, StorageType.Persistent, 80_000, 1_200);
    assertLimits("g2-standard-16", 16, StorageType.Persistent, 25_000, 1_200);
    assertLimits("a3-highgpu-8g", 208, StorageType.Hyperdisk_Balanced, 160_000, 4_800);
    assertLimits("a3-highgpu-8g", 208, StorageType.Hyperdisk_Extreme, 400_000, 8_000);
    assertLimits("g4-standard-96", 96, StorageType.Hyperdisk_Balanced, 160_000, 2_800);
    assertLimits("h3-standard-88", 88, StorageType.Hyperdisk_Balanced, 15_000, 240);
    assertLimits("ct6e-standard-4t", 180, StorageType.Hyperdisk_Balanced, 160_000, 2_400);

    assertLimits("m1-ultramem-80", 80, StorageType.Persistent, 70_000, 1_200);
    assertLimits("m1-ultramem-80", 80, StorageType.Hyperdisk_Balanced, 100_000, 2_400);
    assertLimits("m3-ultramem-64", 64, StorageType.Persistent, 40_000, 1_200);
    assertLimits("m3-ultramem-64", 64, StorageType.Hyperdisk_Balanced, 160_000, 4_800);

    assertLimits("m1-ultramem-40", 999, StorageType.Persistent, 60_000, 1_200);
  }

  @Test
  public void testSharedCoreTypes() {
    assertLimits("e2-medium", 2, StorageType.Persistent, 10_000, 200);
    assertNoLimits("e2-medium", 2, StorageType.Hyperdisk_Balanced);
    assertTrue(GCPDiskLimits.forAllStorageTypes("e2-micro", 2).isEmpty());
    assertTrue(GCPDiskLimits.forAllStorageTypes("e2-small", 2).isEmpty());
    assertTrue(GCPDiskLimits.forAllStorageTypes("f1-micro", 1).isEmpty());
    assertTrue(GCPDiskLimits.forAllStorageTypes("g1-small", 1).isEmpty());
  }

  @Test
  public void testMetalMachineTypes() {
    assertLimits("c4d-standard-384-metal", 384, StorageType.Hyperdisk_Balanced, 320_000, 10_000);
    assertLimits("c4d-standard-384", 384, StorageType.Hyperdisk_Balanced, 320_000, 12_500);

    assertLimits("z3-highmem-192-metal", 192, StorageType.Hyperdisk_Extreme, 500_000, 10_000);
    assertLimits("z3-highmem-176", 176, StorageType.Hyperdisk_Extreme, 350_000, 5_000);

    assertLimits("c3-standard-192-metal", 192, StorageType.Hyperdisk_Balanced, 160_000, 10_000);
    assertLimits("x4-24t-1440-metal", 1440, StorageType.Hyperdisk_Balanced, 160_000, 4_800);
    assertLimits("x4-32t-1920-metal", 1920, StorageType.Hyperdisk_Balanced, 160_000, 4_800);
    assertLimits("x4-1440-24t-metal", 1440, StorageType.Hyperdisk_Extreme, 400_000, 10_000);
    assertLimits("x4-1920-32t-metal", 1920, StorageType.Hyperdisk_Extreme, 400_000, 10_000);
    assertLimits("x4-megamem-480-metal", 480, StorageType.Hyperdisk_Balanced, 160_000, 4_800);
    assertLimits("a4x-maxgpu-4g-metal", 140, StorageType.Hyperdisk_Balanced, 320_000, 12_500);

    assertNoLimits("c3-standard-192-metal", 192, StorageType.Persistent);
    assertNoLimits("c4d-standard-384-metal", 384, StorageType.Hyperdisk_Extreme);
    assertNoLimits("c3-standard-999-metal", 999, StorageType.Hyperdisk_Balanced);
  }

  @Test
  public void testStorageTypesOfInstanceType() {
    assertEquals(ImmutableSet.of(StorageType.Persistent), storageTypesOf("n2-standard-8", 8));
    assertEquals(
        ImmutableSet.of(StorageType.Persistent, StorageType.Hyperdisk_Balanced),
        storageTypesOf("c3-standard-8", 8));
    assertEquals(
        ImmutableSet.of(
            StorageType.Persistent, StorageType.Hyperdisk_Balanced, StorageType.Hyperdisk_Extreme),
        storageTypesOf("c3-standard-88", 88));
    assertEquals(
        ImmutableSet.of(StorageType.Hyperdisk_Balanced), storageTypesOf("n4-standard-8", 8));
    assertEquals(
        ImmutableSet.of(
            StorageType.Persistent, StorageType.Hyperdisk_Balanced, StorageType.Hyperdisk_Extreme),
        storageTypesOf("a3-highgpu-8g", 208));
  }

  @Test
  public void testThroughputInMB() {
    // 240 MiB/s.
    assertEquals(
        251.65824, forStorageType("n2-standard-4", 4, StorageType.Persistent).throughputMBps, 1e-9);
  }

  @Test
  public void testNoLimits() {
    assertTrue(GCPDiskLimits.forAllStorageTypes("n2-custom-1", 1).isEmpty());
    assertTrue(GCPDiskLimits.forAllStorageTypes("x9-standard-8", 8).isEmpty());
    assertTrue(GCPDiskLimits.forAllStorageTypes("", 8).isEmpty());
    assertTrue(GCPDiskLimits.forAllStorageTypes(null, 8).isEmpty());
  }

  @Test
  public void testSetLimits() {
    InstanceTypeDetails c3 = new InstanceTypeDetails();
    assertTrue(GCPDiskLimits.setLimits(c3, "c3-standard-88", 88));
    assertEquals(GCPDiskLimits.forAllStorageTypes("c3-standard-88", 88), c3.baselineDiskLimits);
    assertEquals(
        storageTypesOf("c3-standard-88", 88),
        c3.baselineDiskLimits.stream().map(limits -> limits.storageType).collect(toSet()));

    InstanceTypeDetails n4 = new InstanceTypeDetails();
    assertTrue(GCPDiskLimits.setLimits(n4, "n4-standard-8", 8));
    assertEquals(1, n4.baselineDiskLimits.size());
    assertEquals(StorageType.Hyperdisk_Balanced, n4.baselineDiskLimits.get(0).storageType);

    // An entry without a storage type would apply to every GCP disk type, so none is kept.
    InstanceTypeDetails unknown = new InstanceTypeDetails();
    unknown.baselineDiskLimits = Collections.singletonList(new BaselineDiskLimit());
    assertFalse(GCPDiskLimits.setLimits(unknown, "x9-standard-8", 8));
    assertNull(unknown.baselineDiskLimits);
  }

  @Test
  public void testTableKeysAreWellFormed() {
    GCPDiskLimits.LIMITS_BY_NAME.forEach(
        (storageType, limits) ->
            limits
                .keySet()
                .forEach(
                    name -> {
                      assertEquals(name, name.toLowerCase(), name);
                      assertFalse(name, name.contains("*"));
                      assertTrue(name, name.split("-").length >= 2);
                    }));
    GCPDiskLimits.METAL_LIMITS.forEach(
        (storageType, limits) ->
            limits
                .keySet()
                .forEach(
                    series -> {
                      assertEquals(series, series.toLowerCase(), series);
                      assertFalse(series, series.contains("-"));
                    }));
    GCPDiskLimits.EXACT_VCPU_LIMITS.forEach(
        (storageType, limits) ->
            limits
                .keySet()
                .forEach(
                    series -> {
                      assertEquals(series, series.toLowerCase(), series);
                      assertFalse(series, series.contains("-"));
                    }));
    GCPDiskLimits.TIER_LIMITS.forEach(
        (storageType, limits) ->
            limits.keySet().forEach(series -> assertFalse(series, series.contains("-"))));
  }

  @Test
  public void testExactAndTierTablesAreDisjoint() {
    GCPDiskLimits.EXACT_VCPU_LIMITS.forEach(
        (storageType, exact) -> {
          Set<String> tiers = GCPDiskLimits.TIER_LIMITS.get(storageType).keySet();
          exact
              .keySet()
              .forEach(
                  series ->
                      assertFalse(
                          series + " is in both the exact and the tier table of " + storageType,
                          tiers.contains(series)));
        });
  }

  @Test
  public void testNoOverlapBetweenNameAndMetalTables() {
    Set<String> x4LiteralMetalNames =
        ImmutableSet.of(
            "x4-24t-1440-metal", "x4-32t-1920-metal", "x4-1440-24t-metal", "x4-1920-32t-metal");
    GCPDiskLimits.LIMITS_BY_NAME.forEach(
        (storageType, byName) -> {
          Map<String, NavigableMap<Integer, GCPDiskLimits.Tier>> metal =
              GCPDiskLimits.METAL_LIMITS.get(storageType);
          byName.keySet().stream()
              .filter(name -> name.endsWith("-metal"))
              .filter(name -> !x4LiteralMetalNames.contains(name))
              .forEach(
                  name ->
                      assertFalse(
                          name + " is in both the name and the metal table",
                          metal.containsKey(name.split("-")[0])));
        });
  }
}
