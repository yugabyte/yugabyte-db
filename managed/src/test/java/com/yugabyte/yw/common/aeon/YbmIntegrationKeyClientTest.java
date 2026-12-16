// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.aeon;

import static org.hamcrest.MatcherAssert.assertThat;
import static org.hamcrest.Matchers.containsString;
import static org.hamcrest.Matchers.equalTo;
import static org.hamcrest.Matchers.hasSize;
import static org.hamcrest.Matchers.nullValue;
import static org.junit.Assert.assertThrows;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyMap;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;

import com.fasterxml.jackson.databind.JsonNode;
import com.yugabyte.yw.common.ApiHelper;
import com.yugabyte.yw.common.aeon.YbmIntegrationKeyClient.ListedKey;
import com.yugabyte.yw.common.aeon.YbmIntegrationKeyClient.YbmException;
import com.yugabyte.yw.models.helpers.aeon.AeonIngestKey;
import java.time.Duration;
import java.util.List;
import java.util.Map;
import java.util.UUID;
import org.junit.Test;
import org.mockito.ArgumentCaptor;
import play.libs.Json;

public class YbmIntegrationKeyClientTest {

  private static final String YBM = "https://cloud.example.com/";

  private final AeonServiceKey claims =
      new AeonServiceKey(UUID.randomUUID(), UUID.randomUUID(), UUID.randomUUID());
  private final ApiHelper apiHelper = mock(ApiHelper.class);
  private final YbmIntegrationKeyClient client = new YbmIntegrationKeyClient(apiHelper);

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

  /** A key YBM no longer counts as active is as good as revoked. */
  @Test
  public void testRevokingAKeyThatIsAlreadyGoneSucceeds() {
    UUID id = UUID.randomUUID();
    ApiHelper.HttpResponse notActive = response(400, "{}");
    ApiHelper.HttpResponse notFound = response(404, "{}");
    when(apiHelper.postHttpRequest(eq(keysUrl() + "/" + id + "/revoke"), any(), anyMap(), any()))
        .thenReturn(notActive, notFound);

    client.revoke(YBM, "service-key", claims, id);
    client.revoke(YBM, "service-key", claims, id);
  }

  @Test
  public void testListReadsEveryKey() {
    UUID id = UUID.randomUUID();
    ApiHelper.HttpResponse listed =
        response(
            200,
            "{\"data\":[{\"id\":\""
                + id
                + "\",\"audience\":\"ybm-ingest\",\"status\":\"ACTIVE\"},"
                + "{\"id\":\"not-a-uuid\",\"audience\":\"ybm-ingest\",\"status\":\"REVOKED\"}]}");
    when(apiHelper.getHttpRequest(eq(keysUrl()), anyMap(), any(), any())).thenReturn(listed);

    List<ListedKey> keys = client.list(YBM, "service-key", claims);

    assertThat(keys, hasSize(2));
    assertThat(keys.get(0), equalTo(new ListedKey(id, "ybm-ingest", "ACTIVE")));
    assertThat(keys.get(1).id(), nullValue());
  }
}
