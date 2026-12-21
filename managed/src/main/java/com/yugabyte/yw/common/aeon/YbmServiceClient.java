// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.aeon;

import static play.mvc.Http.Status.NOT_FOUND;

import com.fasterxml.jackson.annotation.JsonIgnoreProperties;
import com.fasterxml.jackson.annotation.JsonProperty;
import com.fasterxml.jackson.databind.JsonNode;
import com.yugabyte.yw.common.ApiHelper;
import com.yugabyte.yw.models.helpers.aeon.AeonIngestKey;
import java.time.Duration;
import java.util.Date;
import java.util.List;
import java.util.Map;
import java.util.UUID;
import javax.inject.Inject;
import javax.inject.Singleton;
import lombok.Getter;
import org.apache.commons.lang3.StringUtils;
import play.libs.Json;

/**
 * Calls YBM's agent routes for a YugabyteDB Anywhere integration, with the integration's service
 * key.
 */
@Singleton
public class YbmServiceClient {

  /** The service that accepts the keys, and what they are for. */
  static final String AUDIENCE = "ybm-ingest";

  static final String SCOPE = "pa-ingest";

  static final Duration TIMEOUT = Duration.ofSeconds(30);

  private final ApiHelper apiHelper;

  @Inject
  public YbmServiceClient(ApiHelper apiHelper) {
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

  /** The status YBM lists a key in while it is accepted. */
  static final String ACTIVE = "ACTIVE";

  /** An integration key as YBM lists it. Its token is shown only when it is created. */
  @JsonIgnoreProperties(ignoreUnknown = true)
  public record ListedKey(UUID id, String audience, String status) {
    public boolean isActive() {
      return ACTIVE.equals(status);
    }
  }

  record CreateKeyRequest(
      String audience,
      List<String> scopes,
      @JsonProperty("expire_after_hours") long expireAfterHours) {}

  @JsonIgnoreProperties(ignoreUnknown = true)
  record CreatedKey(
      UUID id,
      @JsonProperty("created_on") Date createdOn,
      @JsonProperty("expiry_time") Date expiryTime) {}

  @JsonIgnoreProperties(ignoreUnknown = true)
  record CreateKeyResponse(CreatedKey data, String jwt) {}

  @JsonIgnoreProperties(ignoreUnknown = true)
  record ListKeysResponse(List<ListedKey> data) {}

  /**
   * How YBM's Perf Advisor stands with a cluster, as YBM answers a push: whether the cluster asks
   * for it, whether it is registered there, and why not when it could not be.
   */
  @JsonIgnoreProperties(ignoreUnknown = true)
  public record PerfAdvisorStatus(boolean wanted, boolean registered, String error) {}

  @JsonIgnoreProperties(ignoreUnknown = true)
  record ClusterStatus(@JsonProperty("perf_advisor") PerfAdvisorStatus perfAdvisor) {}

  @JsonIgnoreProperties(ignoreUnknown = true)
  record ClusterStatusResponse(ClusterStatus data) {}

  @JsonIgnoreProperties(ignoreUnknown = true)
  record ErrorResponse(Error error) {
    @JsonIgnoreProperties(ignoreUnknown = true)
    record Error(String detail) {}
  }

  /** Creates an integration key that expires after {@code lifetime}. */
  public AeonIngestKey create(
      String ybmUrl, String serviceKey, AeonServiceKey claims, Duration lifetime) {
    CreateKeyRequest request =
        new CreateKeyRequest(AUDIENCE, List.of(SCOPE), Math.max(1, lifetime.toHours()));
    CreateKeyResponse response =
        check(
            apiHelper.postHttpRequest(
                keysUrl(ybmUrl, claims), Json.toJson(request), headers(serviceKey), TIMEOUT),
            "create an integration key",
            CreateKeyResponse.class);
    if (response.data() == null || StringUtils.isEmpty(response.jwt())) {
      throw new YbmException(502, "YugabyteDB Aeon returned no integration key");
    }
    return new AeonIngestKey()
        .setId(response.data().id())
        .setToken(response.jwt())
        .setCreateTime(response.data().createdOn())
        .setExpiryTime(response.data().expiryTime());
  }

  /**
   * Revokes a key. YBM answers a key it has already revoked, or that has expired, as it does a key
   * it revokes now; a key it does not have is already gone.
   */
  public void revoke(String ybmUrl, String serviceKey, AeonServiceKey claims, UUID keyId) {
    ApiHelper.HttpResponse response =
        apiHelper.postHttpRequest(
            keysUrl(ybmUrl, claims) + "/" + keyId + "/revoke",
            Json.newObject(),
            headers(serviceKey),
            TIMEOUT);
    if (response.getStatus() == NOT_FOUND) {
      return;
    }
    check(response, "revoke integration key " + keyId, null);
  }

  /** The integration's keys, including revoked and expired ones. */
  public List<ListedKey> list(String ybmUrl, String serviceKey, AeonServiceKey claims) {
    ListKeysResponse response =
        check(
            apiHelper.getHttpRequest(keysUrl(ybmUrl, claims), headers(serviceKey), null, TIMEOUT),
            "list integration keys",
            ListKeysResponse.class);
    return response.data() == null ? List.of() : response.data();
  }

  /**
   * Registers a universe with YBM, or updates its registration. Each call is also the universe's
   * heartbeat: YBM shows a universe it has not heard from in a day as disconnected.
   *
   * @param registration the universe as {@link AeonUniverseExport} describes it
   * @return how YBM's Perf Advisor stands with the universe after the push, or null if YBM did not
   *     say
   */
  public PerfAdvisorStatus register(
      String ybmUrl,
      String serviceKey,
      AeonServiceKey claims,
      UUID universeUuid,
      JsonNode registration) {
    ClusterStatusResponse response =
        check(
            apiHelper.putHttpRequest(
                clustersUrl(ybmUrl, claims) + "/" + universeUuid,
                registration,
                headers(serviceKey),
                TIMEOUT),
            "register universe " + universeUuid,
            ClusterStatusResponse.class);
    return response == null || response.data() == null ? null : response.data().perfAdvisor();
  }

  /** Deregisters a universe; one YBM does not have is already gone. */
  public void deregister(
      String ybmUrl, String serviceKey, AeonServiceKey claims, UUID universeUuid) {
    ApiHelper.HttpResponse response =
        apiHelper.deleteHttpRequest(
            clustersUrl(ybmUrl, claims) + "/" + universeUuid,
            headers(serviceKey),
            null /* params */,
            TIMEOUT);
    if (response.getStatus() == NOT_FOUND) {
      return;
    }
    check(response, "deregister universe " + universeUuid, null);
  }

  static String keysUrl(String ybmUrl, AeonServiceKey claims) {
    return integrationUrl(ybmUrl, claims) + "/integration-keys";
  }

  static String clustersUrl(String ybmUrl, AeonServiceKey claims) {
    return integrationUrl(ybmUrl, claims) + "/external-clusters";
  }

  private static String integrationUrl(String ybmUrl, AeonServiceKey claims) {
    return StringUtils.removeEnd(ybmUrl.trim(), "/")
        + "/api/agent/v1/accounts/"
        + claims.accountId()
        + "/projects/"
        + claims.projectId()
        + "/yba-integrations/"
        + claims.integrationId();
  }

  private static Map<String, String> headers(String serviceKey) {
    return Map.of("Authorization", "Bearer " + serviceKey.trim(), "Accept", "application/json");
  }

  /** The body of a successful answer as {@code type}, or a {@link YbmException} for a refusal. */
  private static <T> T check(ApiHelper.HttpResponse response, String what, Class<T> type) {
    int status = response.getStatus();
    JsonNode body = response.getBody();
    if (status >= 200 && status < 300) {
      return type == null || body == null ? null : Json.fromJson(body, type);
    }
    ErrorResponse error = body == null ? null : Json.fromJson(body, ErrorResponse.class);
    String detail = error == null || error.error() == null ? null : error.error().detail();
    throw new YbmException(
        status,
        "YugabyteDB Aeon refused to "
            + what
            + " (HTTP "
            + status
            + ")"
            + (StringUtils.isEmpty(detail) ? "" : ": " + detail));
  }
}
