// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.aeon;

import com.fasterxml.jackson.databind.JsonNode;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Base64;
import java.util.List;
import java.util.UUID;
import play.libs.Json;

/**
 * What a YugabyteDB Anywhere integration's service key says about itself, read from its token.
 *
 * <p>The token is not verified here: YBM verifies it on every call, and these claims only tell YBA
 * which URLs to call it on. A token that lies about them gets a 401 or 404 from YBM.
 */
public record AeonServiceKey(UUID accountId, UUID projectId, UUID integrationId) {

  static final String INTEGRATION_PREFIX = "YBA_INTEGRATION:";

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
    List<UUID> integrations = new ArrayList<>();
    claims
        .path("integrations")
        .forEach(
            node -> {
              String value = node.asText("");
              if (value.startsWith(INTEGRATION_PREFIX)) {
                UUID id = uuid(value.substring(INTEGRATION_PREFIX.length()));
                if (id != null) {
                  integrations.add(id);
                }
              }
            });
    if (projectId == null || integrations.size() != 1) {
      throw new IllegalArgumentException(
          "is not the service key of a YugabyteDB Anywhere integration. Create the integration in"
              + " YugabyteDB Aeon, or a new service key for it, and paste the key it shows");
    }
    return new AeonServiceKey(accountId, projectId, integrations.get(0));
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
