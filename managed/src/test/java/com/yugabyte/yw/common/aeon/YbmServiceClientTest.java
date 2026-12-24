// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.aeon;

import static org.hamcrest.MatcherAssert.assertThat;
import static org.hamcrest.Matchers.containsString;
import static org.hamcrest.Matchers.equalTo;
import static org.junit.Assert.assertThrows;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyMap;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.ArgumentMatchers.isNull;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;

import com.fasterxml.jackson.databind.JsonNode;
import com.yugabyte.yw.common.ApiHelper;
import com.yugabyte.yw.common.aeon.YbmServiceClient.ListedKey;
import com.yugabyte.yw.common.aeon.YbmServiceClient.PerfAdvisorStatus;
import com.yugabyte.yw.common.aeon.YbmServiceClient.YbmException;
import com.yugabyte.yw.models.helpers.aeon.AeonIngestKey;
import java.time.Duration;
import java.util.List;
import java.util.Map;
import java.util.UUID;
import org.junit.Test;
import org.mockito.ArgumentCaptor;
import play.libs.Json;

public class YbmServiceClientTest {

  private static final String YBM = "https://cloud.example.com/";

  private final AeonServiceKey claims =
      new AeonServiceKey(UUID.randomUUID(), UUID.randomUUID(), UUID.randomUUID());
  private final ApiHelper apiHelper = mock(ApiHelper.class);
  private final YbmServiceClient client = new YbmServiceClient(apiHelper);

  private String keysUrl() {
    return "https://cloud.example.com/api/agent/v1/accounts/"
        + claims.accountId()
        + "/projects/"
        + claims.projectId()
        + "/yba-integrations/"
        + claims.integrationId()
        + "/integration-keys";
  }

  static ApiHelper.HttpResponse response(int status, String body) {
    ApiHelper.HttpResponse response = mock(ApiHelper.HttpResponse.class);
    when(response.getStatus()).thenReturn(status);
    when(response.getBody()).thenReturn(Json.parse(body));
    return response;
  }

  @Test
  @SuppressWarnings("unchecked")
  public void testCreateAsksForAnIngestKeyWithTheServiceKey() {
    UUID id = UUID.randomUUID();
    ApiHelper.HttpResponse created =
        response(
            200,
            "{\"data\":{\"id\":\""
                + id
                + "\",\"created_on\":\"2026-12-01T00:00:00Z\","
                + "\"expiry_time\":\"2026-12-31T00:00:00Z\"},\"jwt\":\"ingest-token\"}");
    when(apiHelper.postHttpRequest(eq(keysUrl()), any(), anyMap(), any())).thenReturn(created);

    AeonIngestKey key = client.create(YBM, "service-key", claims, Duration.ofDays(30));

    assertThat(key.getId(), equalTo(id));
    assertThat(key.getToken(), equalTo("ingest-token"));
    assertThat(key.getExpiryTime().toInstant().toString(), equalTo("2026-12-31T00:00:00Z"));
    ArgumentCaptor<JsonNode> body = ArgumentCaptor.forClass(JsonNode.class);
    ArgumentCaptor<Map<String, String>> headers = ArgumentCaptor.forClass(Map.class);
    verify(apiHelper).postHttpRequest(eq(keysUrl()), body.capture(), headers.capture(), any());
    assertThat(body.getValue().get("audience").asText(), equalTo("ybm-ingest"));
    assertThat(body.getValue().get("scopes").get(0).asText(), equalTo("pa-ingest"));
    assertThat(body.getValue().get("expire_after_hours").asLong(), equalTo(720L));
    assertThat(headers.getValue().get("Authorization"), equalTo("Bearer service-key"));
  }

  @Test
  public void testARefusalCarriesYbmsStatusAndDetail() {
    ApiHelper.HttpResponse refused =
        response(409, "{\"error\":{\"detail\":\"already has 2 active keys\"}}");
    when(apiHelper.postHttpRequest(eq(keysUrl()), any(), anyMap(), any())).thenReturn(refused);

    YbmException e =
        assertThrows(
            YbmException.class,
            () -> client.create(YBM, "service-key", claims, Duration.ofDays(30)));

    assertThat(e.getStatus(), equalTo(409));
    assertThat(e.getMessage(), containsString("already has 2 active keys"));
  }

  /**
   * YBM answers a revoke of an already revoked or expired key with 200 and the key as it is, and
   * 404 for a key it does not have: both are as good as revoked.
   */
  @Test
  public void testRevokingAKeyThatIsAlreadyGoneSucceeds() {
    UUID id = UUID.randomUUID();
    ApiHelper.HttpResponse alreadyRevoked =
        response(200, "{\"data\":{\"id\":\"" + id + "\",\"status\":\"REVOKED\"}}");
    ApiHelper.HttpResponse notFound = response(404, "{}");
    when(apiHelper.postHttpRequest(eq(keysUrl() + "/" + id + "/revoke"), any(), anyMap(), any()))
        .thenReturn(alreadyRevoked, notFound);

    client.revoke(YBM, "service-key", claims, id);
    client.revoke(YBM, "service-key", claims, id);
  }

  /** Any other refusal is an error, so a revoke that did not happen is never taken as done. */
  @Test
  public void testARevokeYbmRefusesThrows() {
    UUID id = UUID.randomUUID();
    ApiHelper.HttpResponse refused = response(400, "{\"error\":{\"detail\":\"bad request\"}}");
    when(apiHelper.postHttpRequest(eq(keysUrl() + "/" + id + "/revoke"), any(), anyMap(), any()))
        .thenReturn(refused);

    YbmException e =
        assertThrows(YbmException.class, () -> client.revoke(YBM, "service-key", claims, id));

    assertThat(e.getStatus(), equalTo(400));
  }

  @Test
  public void testListReadsEveryKey() {
    UUID id = UUID.randomUUID();
    ApiHelper.HttpResponse listed =
        response(
            200,
            "{\"data\":[{\"id\":\""
                + id
                + "\",\"audience\":\"ybm-ingest\",\"status\":\"ACTIVE\",\"name\":\"k1\"}]}");
    when(apiHelper.getHttpRequest(eq(keysUrl()), anyMap(), any(), any())).thenReturn(listed);

    List<ListedKey> keys = client.list(YBM, "service-key", claims);

    assertThat(keys, equalTo(List.of(new ListedKey(id, "ybm-ingest", "ACTIVE"))));
  }

  private String clusterUrl(UUID universeUuid) {
    return keysUrl().replace("/integration-keys", "/external-clusters/" + universeUuid);
  }

  @Test
  @SuppressWarnings("unchecked")
  public void testRegisterPutsTheUniverseWithTheServiceKey() {
    UUID universeUuid = UUID.randomUUID();
    ApiHelper.HttpResponse ok = response(200, "{\"data\":{}}");
    when(apiHelper.putHttpRequest(
            eq(clusterUrl(universeUuid)), any(), anyMap(), eq(YbmServiceClient.TIMEOUT)))
        .thenReturn(ok);
    JsonNode registration = Json.parse("{\"services\":[\"PA_ONLINE\"]}");

    client.register(YBM, "service-key", claims, universeUuid, registration);

    ArgumentCaptor<Map<String, String>> headers = ArgumentCaptor.forClass(Map.class);
    verify(apiHelper)
        .putHttpRequest(
            eq(clusterUrl(universeUuid)),
            eq(registration),
            headers.capture(),
            eq(YbmServiceClient.TIMEOUT));
    assertThat(headers.getValue().get("Authorization"), equalTo("Bearer service-key"));
  }

  @Test
  public void testRegisterReturnsWhatYbmSaysOfItsPerfAdvisor() {
    UUID universeUuid = UUID.randomUUID();
    ApiHelper.HttpResponse ok =
        response(
            200,
            "{\"data\":{\"state\":\"ACTIVE\",\"perf_advisor\":{\"wanted\":true,"
                + "\"registered\":false,\"error\":\"no metrics\"}}}");
    when(apiHelper.putHttpRequest(
            eq(clusterUrl(universeUuid)), any(), anyMap(), eq(YbmServiceClient.TIMEOUT)))
        .thenReturn(ok);

    PerfAdvisorStatus status =
        client.register(YBM, "service-key", claims, universeUuid, Json.newObject());

    assertThat(status, equalTo(new PerfAdvisorStatus(true, false, "no metrics")));
  }

  @Test
  public void testARefusedRegistrationThrows() {
    UUID universeUuid = UUID.randomUUID();
    ApiHelper.HttpResponse refused =
        response(400, "{\"error\":{\"detail\":\"Malformed universe\"}}");
    when(apiHelper.putHttpRequest(
            eq(clusterUrl(universeUuid)), any(), anyMap(), eq(YbmServiceClient.TIMEOUT)))
        .thenReturn(refused);

    YbmException e =
        assertThrows(
            YbmException.class,
            () -> client.register(YBM, "service-key", claims, universeUuid, Json.newObject()));

    assertThat(e.getStatus(), equalTo(400));
    assertThat(e.getMessage(), containsString("Malformed universe"));
  }

  /** A universe YBM does not have is already deregistered; anything else it refuses is an error. */
  @Test
  public void testDeregisteringAUniverseYbmDoesNotHaveSucceeds() {
    UUID universeUuid = UUID.randomUUID();
    ApiHelper.HttpResponse notFound = response(404, "{}");
    ApiHelper.HttpResponse deleted = response(204, "{}");
    ApiHelper.HttpResponse failed = response(500, "{}");
    when(apiHelper.deleteHttpRequest(
            eq(clusterUrl(universeUuid)), anyMap(), isNull(), eq(YbmServiceClient.TIMEOUT)))
        .thenReturn(notFound, deleted, failed);

    client.deregister(YBM, "service-key", claims, universeUuid);
    client.deregister(YBM, "service-key", claims, universeUuid);
    YbmException e =
        assertThrows(
            YbmException.class, () -> client.deregister(YBM, "service-key", claims, universeUuid));

    assertThat(e.getStatus(), equalTo(500));
  }
}
