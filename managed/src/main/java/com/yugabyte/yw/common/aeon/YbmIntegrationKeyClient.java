// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.aeon;

import com.fasterxml.jackson.databind.JsonNode;
import com.fasterxml.jackson.databind.node.ObjectNode;
import com.google.inject.Inject;
import com.google.inject.Singleton;
import com.yugabyte.yw.common.ApiHelper;
import com.yugabyte.yw.models.helpers.aeon.AeonIngestKey;
import java.time.Duration;
import java.time.OffsetDateTime;
import java.util.ArrayList;
import java.util.Date;
import java.util.List;
import java.util.Map;
import java.util.UUID;
import lombok.Getter;
import org.apache.commons.lang3.StringUtils;
import play.libs.Json;

/**
 * Calls YBM's agent routes for a YugabyteDB Anywhere integration's integration keys, with the
 * integration's service key.
 */
@Singleton
public class YbmIntegrationKeyClient {

  /** The service that accepts the keys, and what they are for. */
  static final String AUDIENCE = "ybm-ingest";

  static final String SCOPE = "pa-ingest";

  private static final Duration TIMEOUT = Duration.ofSeconds(30);

  private final ApiHelper apiHelper;

  @Inject
  public YbmIntegrationKeyClient(ApiHelper apiHelper) {
    this.apiHelper = apiHelper;
  }

  /** What YBM answered when it refused a call, with its status. */
  @Getter
  public static class YbmException extends RuntimeException {
    private final int status;

    YbmException(int status, String message) {
      super(message);
      this.status = status;
    }
  }

  /** An integration key as YBM lists it. Its token is shown only when it is created. */
  public record ListedKey(UUID id, String audience, String status) {}

  /** Creates an integration key that expires after {@code lifetime}. */
  public AeonIngestKey create(
      String ybmUrl, String serviceKey, AeonServiceKey claims, Duration lifetime) {
    ObjectNode body = Json.newObject();
    body.put("audience", AUDIENCE);
    body.putArray("scopes").add(SCOPE);
    body.put("expire_after_hours", Math.max(1, lifetime.toHours()));
    JsonNode response =
        check(
            apiHelper.postHttpRequest(keysUrl(ybmUrl, claims), body, headers(serviceKey), TIMEOUT),
            "create an integration key");
    JsonNode data = response.path("data");
    String token = response.path("jwt").asText(null);
    UUID id = uuidOrNull(data.path("id").asText(null));
    if (id == null || StringUtils.isEmpty(token)) {
      throw new YbmException(502, "YugabyteDB Aeon returned no integration key");
    }
    return new AeonIngestKey()
        .setId(id)
        .setToken(token)
        .setCreateTime(date(data.path("created_on").asText(null), new Date()))
        .setExpiryTime(date(data.path("expiry_time").asText(null), null));
  }

  /** Revokes a key. A key YBM no longer has, or no longer counts as active, is already gone. */
  public void revoke(String ybmUrl, String serviceKey, AeonServiceKey claims, UUID keyId) {
    ApiHelper.HttpResponse response =
        apiHelper.postHttpRequest(
            keysUrl(ybmUrl, claims) + "/" + keyId + "/revoke",
            Json.newObject(),
            headers(serviceKey),
            TIMEOUT);
    if (response.getStatus() == 404 || response.getStatus() == 400) {
      return;
    }
    check(response, "revoke integration key " + keyId);
  }

  /** The integration's keys, including revoked and expired ones. */
  public List<ListedKey> list(String ybmUrl, String serviceKey, AeonServiceKey claims) {
    JsonNode response =
        check(
            apiHelper.getHttpRequest(keysUrl(ybmUrl, claims), headers(serviceKey), null, TIMEOUT),
            "list integration keys");
    List<ListedKey> keys = new ArrayList<>();
    response
        .path("data")
        .forEach(
            key ->
                keys.add(
                    new ListedKey(
                        uuidOrNull(key.path("id").asText(null)),
                        key.path("audience").asText(null),
                        key.path("status").asText(null))));
    return keys;
  }

  static String keysUrl(String ybmUrl, AeonServiceKey claims) {
    return StringUtils.removeEnd(ybmUrl.trim(), "/")
        + "/api/agent/v1/accounts/"
        + claims.accountId()
        + "/projects/"
        + claims.projectId()
        + "/yba-integrations/"
        + claims.integrationId()
        + "/integration-keys";
  }

  private static Map<String, String> headers(String serviceKey) {
    return Map.of("Authorization", "Bearer " + serviceKey.trim(), "Accept", "application/json");
  }

  private static JsonNode check(ApiHelper.HttpResponse response, String what) {
    int status = response.getStatus();
    if (status >= 200 && status < 300) {
      return response.getBody();
    }
    JsonNode error = response.getBody() == null ? null : response.getBody().path("error");
    String detail = error == null ? null : error.path("detail").asText(null);
    throw new YbmException(
        status,
        "YugabyteDB Aeon refused to "
            + what
            + " (HTTP "
            + status
            + ")"
            + (StringUtils.isEmpty(detail) ? "" : ": " + detail));
  }

  private static UUID uuidOrNull(String value) {
    try {
      return value == null ? null : UUID.fromString(value);
    } catch (IllegalArgumentException e) {
      return null;
    }
  }

  private static Date date(String value, Date fallback) {
    if (StringUtils.isEmpty(value)) {
      return fallback;
    }
    try {
      return Date.from(OffsetDateTime.parse(value).toInstant());
    } catch (RuntimeException e) {
      return fallback;
    }
  }
}
