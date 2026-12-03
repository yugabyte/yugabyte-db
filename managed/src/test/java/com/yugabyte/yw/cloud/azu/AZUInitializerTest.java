// Copyright (c) YugabyteDB, Inc.
package com.yugabyte.yw.cloud.azu;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertNull;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyString;
import static org.mockito.Mockito.when;

import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.config.ProviderConfKeys;
import com.yugabyte.yw.models.AvailabilityZone;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.InstanceType;
import com.yugabyte.yw.models.InstanceType.BaselineDiskLimit;
import com.yugabyte.yw.models.InstanceType.InstanceTypeDetails;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Region;
import java.util.List;
import org.junit.Before;
import org.junit.Test;
import play.libs.Json;

public class AZUInitializerTest extends FakeDBApplication {

  private Customer customer;
  private Provider provider;

  @Before
  public void setUp() {
    customer = ModelFactory.testCustomer();
    provider = ModelFactory.azuProvider(customer);
    Region region = Region.create(provider, "westus2", "West US 2", "default-image");
    AvailabilityZone.createOrThrow(region, "westus2-1", "westus2-1", "subnet-1");
    // The flag is off by default.
    mutableConfigFactory
        .globalRuntimeConf()
        .setValue(ProviderConfKeys.storeInstanceTypeDiskLimits.getKey(), "true");
  }

  @Test
  public void testInitializeSavesDiskLimits() {
    when(mockCloudQueryHelper.getInstanceTypes(any(), anyString()))
        .thenReturn(
            Json.parse(
                "{"
                    + "\"Standard_D4s_v3\": {\"numCores\": 4, \"memSizeGb\": 16.0,"
                    + " \"uncachedDiskBytesPerSecond\": 100663296, \"uncachedDiskIops\": 6400,"
                    + " \"prices\": {\"westus2\": 0.2}},"
                    + "\"Standard_E4s_v3\": {\"numCores\": 4, \"memSizeGb\": 32.0,"
                    + " \"prices\": {\"westus2\": 0.3}}"
                    + "}"));

    app.injector()
        .instanceOf(AZUInitializer.class)
        .initialize(customer.getUuid(), provider.getUuid());

    List<BaselineDiskLimit> withLimits =
        InstanceType.get(provider.getUuid(), "Standard_D4s_v3")
            .getInstanceTypeDetails()
            .baselineDiskLimits;
    assertEquals(1, withLimits.size());
    assertNull(withLimits.get(0).storageType);
    assertEquals(100.663296, withLimits.get(0).throughputMBps, 1e-9);
    assertEquals(6400, withLimits.get(0).iops.intValue());

    // Instance types without the capabilities still load, with no limits.
    InstanceType withoutLimits = InstanceType.get(provider.getUuid(), "Standard_E4s_v3");
    assertEquals(4, withoutLimits.getNumCores().intValue());
    assertNull(withoutLimits.getInstanceTypeDetails().baselineDiskLimits);
  }

  @Test
  public void testSetDiskLimitsIgnoresInvalidValues() {
    InstanceTypeDetails details = new InstanceTypeDetails();
    AZUInitializer.setDiskLimits(
        "Standard_X",
        Json.parse("{\"uncachedDiskBytesPerSecond\": \"abc\", \"uncachedDiskIops\": 0}"),
        details);
    assertNull(details.baselineDiskLimits);
  }

  @Test
  public void testSetDiskLimitsKeepsTheValidValue() {
    InstanceTypeDetails details = new InstanceTypeDetails();
    AZUInitializer.setDiskLimits("Standard_X", Json.parse("{\"uncachedDiskIops\": 6400}"), details);
    assertEquals(1, details.baselineDiskLimits.size());
    assertNull(details.baselineDiskLimits.get(0).throughputMBps);
    assertEquals(6400, details.baselineDiskLimits.get(0).iops.intValue());
  }
}
