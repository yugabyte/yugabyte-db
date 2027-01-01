// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.api.v2;

import static org.hamcrest.MatcherAssert.assertThat;
import static org.hamcrest.Matchers.containsString;
import static org.hamcrest.Matchers.equalTo;
import static org.hamcrest.Matchers.hasSize;
import static org.hamcrest.Matchers.nullValue;
import static org.junit.Assert.assertThrows;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyMap;
import static org.mockito.ArgumentMatchers.contains;
import static org.mockito.ArgumentMatchers.endsWith;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.reset;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.verifyNoInteractions;
import static org.mockito.Mockito.when;

import com.yugabyte.yba.v2.client.ApiClient;
import com.yugabyte.yba.v2.client.ApiException;
import com.yugabyte.yba.v2.client.Configuration;
import com.yugabyte.yba.v2.client.api.AeonIntegrationApi;
import com.yugabyte.yba.v2.client.models.AeonIntegration;
import com.yugabyte.yba.v2.client.models.AeonIntegrationInfo;
import com.yugabyte.yba.v2.client.models.AeonIntegrationSpec;
import com.yugabyte.yw.common.ApiHelper;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.aeon.AeonTestTokens;
import com.yugabyte.yw.common.config.CustomerConfKeys;
import com.yugabyte.yw.common.config.impl.SettableRuntimeConfigFactory;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.Users;
import java.util.List;
import java.util.UUID;
import org.junit.Before;
import org.junit.Test;
import org.junit.function.ThrowingRunnable;
import play.libs.Json;

public class AeonIntegrationApiTest extends FakeDBApplication {

  private final UUID account = UUID.randomUUID();
  private final UUID project = UUID.randomUUID();
  private final UUID ybmIntegration = UUID.randomUUID();

  private Customer customer;
  private AeonIntegrationApi api;

  @Before
  public void setUp() {
    customer = ModelFactory.testCustomer();
    Users user = ModelFactory.testUser(customer);
    ApiClient v2Client = Configuration.getDefaultApiClient();
    String basePath = String.format("http://localhost:%d/api/v2", port);
    v2Client =
        v2Client.setBasePath(basePath).addDefaultHeader("X-AUTH-TOKEN", user.createAuthToken());
    Configuration.setDefaultApiClient(v2Client);
    api = new AeonIntegrationApi();
    setOnlineMode(true);
  }

  private void setOnlineMode(boolean enabled) {
    app.injector()
        .instanceOf(SettableRuntimeConfigFactory.class)
        .forCustomer(customer)
        .setValue(CustomerConfKeys.enablePaOnlineMode.getKey(), Boolean.toString(enabled));
  }

  /** YBM answers the next key it is asked for with this id and token. */
  private void ybmMints(UUID keyId, String token) {
    ApiHelper.HttpResponse response = mock(ApiHelper.HttpResponse.class);
    when(response.getStatus()).thenReturn(200);
    when(response.getBody())
        .thenReturn(
            Json.parse(
                "{\"data\":{\"id\":\""
                    + keyId
                    + "\",\"created_on\":\"2026-12-01T00:00:00Z\","
                    + "\"expiry_time\":\"2026-12-31T00:00:00Z\"},\"jwt\":\""
                    + token
                    + "\"}"));
    when(mockApiHelper.postHttpRequest(endsWith("/integration-keys"), any(), anyMap(), any()))
        .thenReturn(response);
  }

  private void ybmRevokes() {
    ApiHelper.HttpResponse response = mock(ApiHelper.HttpResponse.class);
    when(response.getStatus()).thenReturn(200);
    when(response.getBody()).thenReturn(Json.newObject());
    when(mockApiHelper.postHttpRequest(contains("/revoke"), any(), anyMap(), any()))
        .thenReturn(response);
  }

  private AeonIntegrationSpec spec(String name) {
    return new AeonIntegrationSpec()
        .name(name)
        .ybmUrl("https://cloud.example.com")
        .serviceKey(AeonTestTokens.serviceKey(account, project, ybmIntegration));
  }

  @Test
  public void testCreateReturnsTheIntegrationWithoutItsSecrets() throws ApiException {
    UUID keyId = UUID.randomUUID();
    ybmMints(keyId, "ingest-token");

    AeonIntegration created =
        api.createAeonIntegration(customer.getUuid(), spec("aeon-prod"), null);

    assertThat(created.getSpec().getName(), equalTo("aeon-prod"));
    assertThat(created.getSpec().getServiceKey(), nullValue());
    assertThat(created.getInfo().getYbmProjectId(), equalTo(project));
    assertThat(created.getInfo().getYbmIntegrationId(), equalTo(ybmIntegration));
    // Left out of the request, so YBM's own ingest endpoint, which is also what reads back.
    assertThat(created.getSpec().getIngestUrl(), equalTo("https://ingest.cloud.example.com"));
    assertThat(created.getSpec().getMetricsScrapeIntervalSec(), equalTo(30));
    assertThat(created.getInfo().getUniverseUuids(), hasSize(0));
    assertThat(created.getInfo().getIngestKeys(), hasSize(1));
    assertThat(created.getInfo().getIngestKeys().get(0).getId(), equalTo(keyId));
    assertThat(created.getInfo().getIngestKeys().get(0).getCurrent(), equalTo(true));
    assertThat(created.getInfo().getState(), equalTo(AeonIntegrationInfo.StateEnum.ACTIVE));

    assertThat(api.listAeonIntegrations(customer.getUuid()), hasSize(1));
  }

  @Test
  public void testAKeyThatIsNotAnIntegrationsServiceKeyIsRefused() {
    AeonIntegrationSpec spec = spec("aeon-prod").serviceKey("not-a-token");

    ApiException e =
        assertThrows(
            ApiException.class, () -> api.createAeonIntegration(customer.getUuid(), spec, null));

    assertThat(e.getCode(), equalTo(400));
    assertThat(e.getResponseBody(), containsString("serviceKey"));
  }

  @Test
  public void testAMissingIntegrationIs404() {
    ApiException e =
        assertThrows(
            ApiException.class,
            () -> api.getAeonIntegration(customer.getUuid(), UUID.randomUUID()));

    assertThat(e.getCode(), equalTo(404));
  }

  @Test
  public void testRotateMintsANewKey() throws ApiException {
    ybmMints(UUID.randomUUID(), "token-1");
    AeonIntegration created =
        api.createAeonIntegration(customer.getUuid(), spec("aeon-prod"), null);
    UUID second = UUID.randomUUID();
    ybmMints(second, "token-2");

    AeonIntegration rotated =
        api.rotateAeonIntegrationKey(customer.getUuid(), created.getInfo().getUuid());

    // The old key stays until the sync loop has given the new one to every collector.
    assertThat(rotated.getInfo().getIngestKeys(), hasSize(2));
    assertThat(rotated.getInfo().getIngestKeys().get(1).getId(), equalTo(second));
    assertThat(rotated.getInfo().getIngestKeys().get(1).getCurrent(), equalTo(true));
  }

  @Test
  public void testTheUniversesSendingThroughItAreListed() throws ApiException {
    ybmMints(UUID.randomUUID(), "token-1");
    AeonIntegration created =
        api.createAeonIntegration(customer.getUuid(), spec("aeon-prod"), null);
    Universe universe = ModelFactory.createUniverse(customer.getId());
    Universe.saveDetails(
        universe.getUniverseUUID(),
        u -> u.getUniverseDetails().setAeonIntegrationUuid(created.getInfo().getUuid()));

    AeonIntegration read = api.getAeonIntegration(customer.getUuid(), created.getInfo().getUuid());

    assertThat(read.getInfo().getUniverseUuids(), equalTo(List.of(universe.getUniverseUUID())));
    ApiException e =
        assertThrows(
            ApiException.class,
            () -> api.deleteAeonIntegration(customer.getUuid(), created.getInfo().getUuid(), null));
    assertThat(e.getCode(), equalTo(409));
  }

  @Test
  public void testDeleteRevokesTheKeysAndLeavesTheRestToTheSyncLoop() throws ApiException {
    ybmMints(UUID.randomUUID(), "token-1");
    ybmRevokes();
    AeonIntegration created =
        api.createAeonIntegration(customer.getUuid(), spec("aeon-prod"), null);

    api.deleteAeonIntegration(customer.getUuid(), created.getInfo().getUuid(), null);

    AeonIntegration read = api.getAeonIntegration(customer.getUuid(), created.getInfo().getUuid());
    assertThat(read.getInfo().getState(), equalTo(AeonIntegrationInfo.StateEnum.DELETING));
    assertThat(read.getInfo().getIngestKeys(), hasSize(0));
    verify(mockApiHelper).postHttpRequest(contains("/revoke"), any(), anyMap(), any());
    ApiException e =
        assertThrows(
            ApiException.class,
            () ->
                api.editAeonIntegration(
                    customer.getUuid(), created.getInfo().getUuid(), spec("x")));
    assertThat(e.getCode(), equalTo(409));
  }

  @Test
  public void testEverythingIsRefusedWhileOnlineModeIsOff() throws ApiException {
    ybmMints(UUID.randomUUID(), "token-1");
    AeonIntegration created =
        api.createAeonIntegration(customer.getUuid(), spec("aeon-prod"), null);
    setOnlineMode(false);
    reset(mockApiHelper);

    List<ThrowingRunnable> calls =
        List.of(
            () -> api.listAeonIntegrations(customer.getUuid()),
            () -> api.createAeonIntegration(customer.getUuid(), spec("aeon-other"), null),
            () -> api.rotateAeonIntegrationKey(customer.getUuid(), created.getInfo().getUuid()));
    for (ThrowingRunnable call : calls) {
      ApiException e = assertThrows(ApiException.class, call);
      assertThat(e.getCode(), equalTo(400));
    }
    // Refused before YBM is asked for anything.
    verifyNoInteractions(mockApiHelper);
  }
}
