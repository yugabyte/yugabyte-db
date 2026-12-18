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
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.verify;

import com.yugabyte.yba.v2.client.ApiClient;
import com.yugabyte.yba.v2.client.ApiException;
import com.yugabyte.yba.v2.client.Configuration;
import com.yugabyte.yba.v2.client.api.AeonIntegrationApi;
import com.yugabyte.yba.v2.client.models.AeonIntegration;
import com.yugabyte.yba.v2.client.models.AeonIntegrationInfo;
import com.yugabyte.yba.v2.client.models.AeonIntegrationSpec;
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

  /** The API only records what is wanted; YBM is called by the sync loop, never from here. */
  private void assertYbmNotCalled() {
    verify(mockApiHelper, never()).postHttpRequest(any(), any(), anyMap(), any());
    verify(mockApiHelper, never()).getHttpRequest(any(), anyMap(), any(), any());
  }

  private AeonIntegrationSpec spec(String name) {
    return new AeonIntegrationSpec()
        .name(name)
        .ybmUrl("https://cloud.example.com")
        .serviceKey(AeonTestTokens.serviceKey(account, project, ybmIntegration));
  }

  @Test
  public void testCreateReturnsTheIntegrationWithoutItsSecrets() throws ApiException {
    AeonIntegration created =
        api.createAeonIntegration(customer.getUuid(), spec("aeon-prod"), null);

    assertThat(created.getSpec().getName(), equalTo("aeon-prod"));
    assertThat(created.getSpec().getServiceKey(), nullValue());
    assertThat(created.getInfo().getYbmProjectId(), equalTo(project));
    assertThat(created.getInfo().getYbmIntegrationId(), equalTo(ybmIntegration));
    // Left out of the request, so YBM's own ingest endpoint, which is also what reads back.
    assertThat(created.getSpec().getIngestUrl(), equalTo("https://ingest.cloud.example.com"));
    assertThat(created.getInfo().getUniverseUuids(), hasSize(0));
    // Minted by the sync loop's next tick.
    assertThat(created.getInfo().getIngestKeys(), hasSize(0));
    assertThat(created.getInfo().getState(), equalTo(AeonIntegrationInfo.StateEnum.ACTIVE));
    assertYbmNotCalled();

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
  public void testRotateIsRequestedForTheSyncLoop() throws ApiException {
    AeonIntegration created =
        api.createAeonIntegration(customer.getUuid(), spec("aeon-prod"), null);

    AeonIntegration rotated =
        api.rotateAeonIntegrationKey(customer.getUuid(), created.getInfo().getUuid());

    assertThat(rotated.getInfo().getRotationRequested(), equalTo(true));
    assertYbmNotCalled();
  }

  @Test
  public void testTheUniversesSendingThroughItAreListed() throws ApiException {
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
            () -> api.deleteAeonIntegration(customer.getUuid(), created.getInfo().getUuid()));
    assertThat(e.getCode(), equalTo(409));
  }

  @Test
  public void testDeleteMarksTheIntegrationForTheSyncLoop() throws ApiException {
    AeonIntegration created =
        api.createAeonIntegration(customer.getUuid(), spec("aeon-prod"), null);

    api.deleteAeonIntegration(customer.getUuid(), created.getInfo().getUuid());

    AeonIntegration read = api.getAeonIntegration(customer.getUuid(), created.getInfo().getUuid());
    assertThat(read.getInfo().getState(), equalTo(AeonIntegrationInfo.StateEnum.DELETING));
    assertYbmNotCalled();
    ApiException e =
        assertThrows(
            ApiException.class,
            () ->
                api.editAeonIntegration(
                    customer.getUuid(), created.getInfo().getUuid(), spec("x")));
    assertThat(e.getCode(), equalTo(409));
  }

  @Test
  public void testEverythingIsRefusedWhileOnlineModeIsOff() {
    setOnlineMode(false);

    ApiException e =
        assertThrows(ApiException.class, () -> api.listAeonIntegrations(customer.getUuid()));

    assertThat(e.getCode(), equalTo(400));
  }
}
