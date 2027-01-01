// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.config.impl;

import static com.yugabyte.yw.common.AssertHelper.assertPlatformException;
import static com.yugabyte.yw.models.ScopedRuntimeConfig.GLOBAL_SCOPE_UUID;

import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.config.CustomerConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfigPreChangeNotifier;
import com.yugabyte.yw.common.pa.PerfAdvisorClient.ExportMetricsType;
import com.yugabyte.yw.models.AeonIntegration;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.PerfAdvisorEndpoint;
import com.yugabyte.yw.models.helpers.aeon.AeonIngestKey;
import com.yugabyte.yw.models.helpers.paendpoint.PaEndpointAuth;
import com.yugabyte.yw.models.helpers.paendpoint.PaEndpointAuthType;
import com.yugabyte.yw.models.helpers.paendpoint.PerfAdvisorEndpointType;
import java.util.ArrayList;
import java.util.Date;
import java.util.List;
import java.util.UUID;
import org.junit.Before;
import org.junit.Test;

public class EnablePaOnlineModeValidatorTest extends FakeDBApplication {

  private static final String KEY = CustomerConfKeys.enablePaOnlineMode.getKey();

  private RuntimeConfigPreChangeNotifier notifier;
  private Customer customer;

  @Before
  public void setUp() {
    notifier = app.injector().instanceOf(RuntimeConfigPreChangeNotifier.class);
    customer = ModelFactory.testCustomer();
  }

  @Test
  public void turningOffIsRefusedWhileAnIntegrationExists() {
    createIntegration();

    assertPlatformException(() -> notifier.notifyListeners(customer.getUuid(), KEY, "false"));
    assertPlatformException(() -> notifier.notifyListenersDeleteConfig(customer.getUuid(), KEY));
    // Customers with no value of their own follow the global one.
    assertPlatformException(() -> notifier.notifyListeners(GLOBAL_SCOPE_UUID, KEY, "false"));
    assertPlatformException(() -> notifier.notifyListenersDeleteConfig(GLOBAL_SCOPE_UUID, KEY));
    // Turning it on is always allowed.
    notifier.notifyListeners(customer.getUuid(), KEY, "true");
  }

  @Test
  public void turningOffIsRefusedWhileAnEndpointExists() {
    createEndpoint();

    assertPlatformException(() -> notifier.notifyListeners(customer.getUuid(), KEY, "false"));
  }

  @Test
  public void turningOffIsAllowedWithNothingToManage() {
    notifier.notifyListeners(customer.getUuid(), KEY, "false");
    notifier.notifyListenersDeleteConfig(customer.getUuid(), KEY);
    notifier.notifyListeners(GLOBAL_SCOPE_UUID, KEY, "false");
  }

  @Test
  public void theGlobalValueIsFreeForCustomersWithTheirOwn() {
    createIntegration();
    app.injector()
        .instanceOf(SettableRuntimeConfigFactory.class)
        .forCustomer(customer)
        .setValue(KEY, "true");

    notifier.notifyListeners(GLOBAL_SCOPE_UUID, KEY, "false");
    // Dropping the customer's own value would leave it with the global one.
    app.injector()
        .instanceOf(SettableRuntimeConfigFactory.class)
        .globalRuntimeConf()
        .setValue(KEY, "false");
    assertPlatformException(() -> notifier.notifyListenersDeleteConfig(customer.getUuid(), KEY));
  }

  private void createIntegration() {
    Date now = new Date();
    AeonIntegration integration = new AeonIntegration();
    integration.setUuid(UUID.randomUUID());
    integration.setCustomerUUID(customer.getUuid());
    integration.setName("aeon-prod");
    integration.setYbmUrl("https://cloud.example.com");
    integration.setIngestUrl("https://ingest.cloud.example.com");
    integration.setServiceKey("service-key");
    integration.setYbmAccountId(UUID.randomUUID());
    integration.setYbmProjectId(UUID.randomUUID());
    integration.setYbmIntegrationId(UUID.randomUUID());
    integration.setIngestKeys(
        new ArrayList<>(
            List.of(
                new AeonIngestKey()
                    .setId(UUID.randomUUID())
                    .setToken("integration-key")
                    .setCreateTime(now)
                    .setExpiryTime(new Date(now.getTime() + 86_400_000L)))));
    integration.setCreateTime(now);
    integration.setUpdateTime(now);
    integration.save();
  }

  private void createEndpoint() {
    PaEndpointAuth auth = new PaEndpointAuth();
    auth.setType(PaEndpointAuthType.BASIC);
    auth.setUsername("writer");
    auth.setPassword("s3cret");
    PerfAdvisorEndpoint endpoint = new PerfAdvisorEndpoint();
    endpoint.generateUUID();
    endpoint.setCustomerUUID(customer.getUuid());
    endpoint.setName("byoc-prod");
    endpoint.setType(PerfAdvisorEndpointType.BYOC);
    endpoint.setCollectionEndpoint("https://byoc.example.com");
    endpoint.setMetricsEndpoint("https://byoc.example.com/api/v1/otlp/metrics");
    endpoint.setMetricsType(ExportMetricsType.otlphttp);
    endpoint.setCollectionAuth(auth);
    endpoint.setMetricsAuth(auth);
    Date now = new Date();
    endpoint.setCreateTime(now);
    endpoint.setUpdateTime(now);
    endpoint.save();
  }
}
