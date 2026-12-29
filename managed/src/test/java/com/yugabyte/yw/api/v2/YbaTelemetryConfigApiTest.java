// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.api.v2;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.Mockito.when;

import com.google.common.collect.ImmutableMap;
import com.yugabyte.yba.v2.client.ApiClient;
import com.yugabyte.yba.v2.client.ApiException;
import com.yugabyte.yba.v2.client.api.YbaInstanceApi;
import com.yugabyte.yba.v2.client.models.UniverseExporterConfig;
import com.yugabyte.yba.v2.client.models.YbaLogSource;
import com.yugabyte.yba.v2.client.models.YbaLogsExportSpec;
import com.yugabyte.yba.v2.client.models.YbaTelemetryConfig;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.TelemetryProvider;
import com.yugabyte.yw.models.Users;
import com.yugabyte.yw.models.helpers.telemetry.DataDogConfig;
import com.yugabyte.yw.models.helpers.telemetry.DynatraceConfig;
import com.yugabyte.yw.models.helpers.telemetry.ProviderType;
import com.yugabyte.yw.models.helpers.telemetry.TelemetryProviderConfig;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.UUID;
import org.junit.Before;
import org.junit.Test;
import play.Application;

public class YbaTelemetryConfigApiTest extends FakeDBApplication {

  private Customer customer;
  private YbaInstanceApi api;

  @Override
  protected Application provideApplication() {
    return provideApplication(
        ImmutableMap.of(
            "yb.yba_otel_collector.log_files.YBA", "/logs/application.log",
            "yb.yba_otel_collector.log_files.YBA_CTL", "/logs/yba-ctl.log"));
  }

  @Before
  public void setUp() {
    customer = ModelFactory.testCustomer();
    api = api(ModelFactory.testUser(customer));
    when(mockTelemetryProviderService.getOrBadRequest(any(), any())).thenCallRealMethod();
    when(mockTelemetryProviderService.getOrBadRequest(any())).thenCallRealMethod();
    when(mockTelemetryProviderService.get(any())).thenCallRealMethod();
    when(mockTelemetryProviderService.list(any(Set.class))).thenCallRealMethod();
    when(mockTelemetryProviderService.isProviderInUse(any(), any())).thenCallRealMethod();
  }

  private YbaInstanceApi api(Users user) {
    return new YbaInstanceApi(
        new ApiClient()
            .setBasePath(String.format("http://localhost:%d/api/v2", port))
            .addDefaultHeader("X-AUTH-TOKEN", user.createAuthToken()));
  }

  private UUID provider(TelemetryProviderConfig config, ProviderType type) {
    config.setType(type);
    TelemetryProvider provider = new TelemetryProvider();
    provider.setUuid(UUID.randomUUID());
    provider.setCustomerUUID(customer.getUuid());
    provider.setName("provider-" + provider.getUuid());
    provider.setConfig(config);
    provider.save();
    return provider.getUuid();
  }

  private static YbaTelemetryConfig config(YbaLogSource source, UUID... exporters) {
    YbaLogsExportSpec logs = new YbaLogsExportSpec().addSourcesItem(source);
    for (UUID exporter : exporters) {
      logs.addExportersItem(
          new UniverseExporterConfig()
              .exporterUuid(exporter)
              .additionalTags(Map.of("env", "prod")));
    }
    return new YbaTelemetryConfig().logsExportConfig(logs);
  }

  private void assertRejected(int status, String message, YbaTelemetryConfig config) {
    ApiException e =
        assertThrows(
            ApiException.class, () -> api.setYbaTelemetryConfig(customer.getUuid(), config));
    assertEquals(status, e.getCode());
    assertTrue(e.getResponseBody(), e.getResponseBody().contains(message));
    assertNull(com.yugabyte.yw.models.YbaTelemetryConfig.get().getLogsExportConfig());
  }

  @Test
  public void theConfigIsStoredReplacedAndCleared() throws ApiException {
    UUID provider = provider(new DataDogConfig(), ProviderType.DATA_DOG);
    assertNull(api.getYbaTelemetryConfig(customer.getUuid()).getLogsExportConfig());

    for (YbaLogSource source :
        List.of(YbaLogSource.YBA_LOG_SOURCE_YBA, YbaLogSource.YBA_LOG_SOURCE_YBA_CTL)) {
      YbaTelemetryConfig config = config(source, provider);
      assertEquals(config, api.setYbaTelemetryConfig(customer.getUuid(), config));
      assertEquals(config, api.getYbaTelemetryConfig(customer.getUuid()));
    }

    api.setYbaTelemetryConfig(customer.getUuid(), new YbaTelemetryConfig());
    assertNull(api.getYbaTelemetryConfig(customer.getUuid()).getLogsExportConfig());
  }

  @Test
  public void aProviderInUseIsReported() throws ApiException {
    UUID provider = provider(new DataDogConfig(), ProviderType.DATA_DOG);
    assertFalse(mockTelemetryProviderService.isProviderInUse(customer, provider));

    api.setYbaTelemetryConfig(
        customer.getUuid(), config(YbaLogSource.YBA_LOG_SOURCE_YBA, provider));

    assertTrue(mockTelemetryProviderService.isProviderInUse(customer, provider));
  }

  @Test
  public void configsThatCannotWorkAreRejected() {
    UUID provider = provider(new DataDogConfig(), ProviderType.DATA_DOG);
    UUID dynatrace = provider(new DynatraceConfig(), ProviderType.DYNATRACE);

    assertRejected(
        400, "BYOC_API_PROXY", config(YbaLogSource.YBA_LOG_SOURCE_BYOC_API_PROXY, provider));
    assertRejected(400, "DYNATRACE", config(YbaLogSource.YBA_LOG_SOURCE_YBA, dynatrace));
    assertRejected(400, "Duplicate", config(YbaLogSource.YBA_LOG_SOURCE_YBA, provider, provider));
    assertRejected(
        400, "Invalid Telemetry", config(YbaLogSource.YBA_LOG_SOURCE_YBA, UUID.randomUUID()));
    assertRejected(400, "exporters", config(YbaLogSource.YBA_LOG_SOURCE_YBA));
  }

  @Test
  public void onlyASuperAdminCanReadOrChangeIt() {
    YbaInstanceApi admin =
        api(ModelFactory.testUser(customer, "admin@example.com", Users.Role.Admin));

    ApiException get =
        assertThrows(ApiException.class, () -> admin.getYbaTelemetryConfig(customer.getUuid()));
    ApiException set =
        assertThrows(
            ApiException.class,
            () -> admin.setYbaTelemetryConfig(customer.getUuid(), new YbaTelemetryConfig()));

    assertEquals(401, get.getCode());
    assertEquals(401, set.getCode());
  }
}
