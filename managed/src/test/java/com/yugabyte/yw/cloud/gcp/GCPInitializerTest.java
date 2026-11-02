// Copyright (c) YugabyteDB, Inc.
package com.yugabyte.yw.cloud.gcp;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertNull;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyString;
import static org.mockito.Mockito.when;

import com.google.common.collect.ImmutableSet;
import com.yugabyte.yw.cloud.PublicCloudConstants.StorageType;
import com.yugabyte.yw.cloud.PublicCloudConstants.Tenancy;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.models.AvailabilityZone;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.InstanceType;
import com.yugabyte.yw.models.InstanceType.BaselineDiskLimits;
import com.yugabyte.yw.models.InstanceType.InstanceTypeDetails;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Region;
import org.junit.Before;
import org.junit.Test;
import play.libs.Json;

public class GCPInitializerTest extends FakeDBApplication {

  private Customer customer;
  private Provider provider;

  @Before
  public void setUp() {
    customer = ModelFactory.testCustomer();
    provider = ModelFactory.gcpProvider(customer);
    Region region = Region.create(provider, "us-west1", "US West 1", "default-image");
    AvailabilityZone.createOrThrow(region, "us-west1-a", "us-west1-a", "subnet-1");
  }

  private static String instanceTypeJson(int numCores, boolean isShared) {
    return String.format(
        "{\"numCores\": %d, \"memSizeGb\": 16.0, \"isShared\": %b, \"description\": \"test\","
            + " \"prices\": {\"us-west1\": [{\"price\": 0.2, \"os\": \"Linux\"}]}}",
        numCores, isShared);
  }

  @Test
  public void testInitializeSavesDiskLimits() {
    when(mockCloudQueryHelper.getInstanceTypes(any(), anyString()))
        .thenReturn(
            Json.parse(
                "{"
                    + "\"n2-standard-8\": "
                    + instanceTypeJson(8, false)
                    + ", \"c4-standard-8\": "
                    + instanceTypeJson(8, false)
                    + ", \"e2-micro\": "
                    + instanceTypeJson(2, true)
                    + "}"));

    app.injector()
        .instanceOf(GCPInitializer.class)
        .initialize(customer.getUuid(), provider.getUuid());

    InstanceTypeDetails n2 =
        InstanceType.get(provider.getUuid(), "n2-standard-8").getInstanceTypeDetails();
    assertNull(n2.baselineDiskThroughputMBps);
    assertNull(n2.baselineDiskIops);
    assertEquals(
        GCPDiskLimits.forAllStorageTypes("n2-standard-8", 8), n2.baselineDiskLimitsByStorageType);
    assertEquals(Tenancy.Dedicated, n2.tenancy);

    InstanceTypeDetails c4 =
        InstanceType.get(provider.getUuid(), "c4-standard-8").getInstanceTypeDetails();
    assertNull(c4.baselineDiskThroughputMBps);
    assertNull(c4.baselineDiskIops);
    assertEquals(
        ImmutableSet.of(StorageType.Hyperdisk_Balanced),
        c4.baselineDiskLimitsByStorageType.keySet());
    BaselineDiskLimits c4Balanced =
        c4.baselineDiskLimitsByStorageType.get(StorageType.Hyperdisk_Balanced);
    assertEquals(800 * 1.048576, c4Balanced.throughputMBps, 1e-9);
    assertEquals(50_000, c4Balanced.iops.intValue());

    // Shared-core types still load, with no limits.
    InstanceTypeDetails e2 =
        InstanceType.get(provider.getUuid(), "e2-micro").getInstanceTypeDetails();
    assertNull(e2.baselineDiskThroughputMBps);
    assertNull(e2.baselineDiskIops);
    assertNull(e2.baselineDiskLimitsByStorageType);
    assertEquals(Tenancy.Shared, e2.tenancy);
  }
}
