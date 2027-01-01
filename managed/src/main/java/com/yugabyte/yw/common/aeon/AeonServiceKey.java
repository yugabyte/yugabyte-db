// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.aeon;

import com.fasterxml.jackson.databind.JsonNode;
import java.nio.charset.StandardCharsets;
import java.util.Base64;
import java.util.UUID;
import play.libs.Json;

/**
 * What a YugabyteDB Anywhere integration's service key says about itself, read from its token.
 *
 * <p>The token is not verified here: YBM verifies it on every call, and these claims only tell YBA
 * which URLs to call it on. A token that lies about them gets a 401 or 404 from YBM.
 */
public record AeonServiceKey(UUID accountId, UUID projectId, UUID integrationId) {

  /** The {@code integrationType} claim of a YugabyteDB Anywhere integration's service key. */
  static final String YBA_INTEGRATION = "YBA_INTEGRATION";

  /**
   * @throws IllegalArgumentException if the token is not a YugabyteDB Anywhere integration's
   *     service key, with a message for the user
   */
  public static AeonServiceKey parse(String token) {
    String[] parts = token == null ? new String[0] : token.trim().split("\\.");
    if (parts.length != 3) {
      throw new IllegalArgumentException("is not a YugabyteDB Aeon service key");
    }
    JsonNode claims;
    try {
      claims =
          Json.parse(new String(Base64.getUrlDecoder().decode(parts[1]), StandardCharsets.UTF_8));
    } catch (RuntimeException e) {
      throw new IllegalArgumentException("is not a YugabyteDB Aeon service key");
    }
    UUID accountId = uuid(claims.path("accountId").asText(null));
    if (accountId == null) {
      throw new IllegalArgumentException("is not a YugabyteDB Aeon service key");
    }
    UUID projectId = uuid(claims.path("projectId").asText(null));
    // YBM names the one integration a service key belongs to in two claims; a key of another kind
    // of integration carries another type.
    UUID integrationId =
        YBA_INTEGRATION.equals(claims.path("integrationType").asText(null))
            ? uuid(claims.path("integrationId").asText(null))
            : null;
    if (projectId == null || integrationId == null) {
      throw new IllegalArgumentException(
          "is not the service key of a YugabyteDB Anywhere integration. Create the integration in"
              + " YugabyteDB Aeon, or a new service key for it, and paste the key it shows");
    }
    return new AeonServiceKey(accountId, projectId, integrationId);
  }

  private static UUID uuid(String value) {
    if (value == null) {
      return null;
    }
    try {
      return UUID.fromString(value);
    } catch (IllegalArgumentException e) {
      return null;
    }
  }
}
