// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.aeon;

import com.fasterxml.jackson.databind.node.ObjectNode;
import java.nio.charset.StandardCharsets;
import java.util.Base64;
import java.util.UUID;
import play.libs.Json;

/**
 * Unsigned tokens shaped like YBM's service keys. YBA reads their claims and never verifies them.
 */
public final class AeonTestTokens {

  private AeonTestTokens() {}

  public static String serviceKey(UUID accountId, UUID projectId, UUID integrationId) {
    ObjectNode claims = Json.newObject();
    claims.put("aud", "API_JWT");
    claims.put("accountId", accountId.toString());
    claims.put("projectId", projectId.toString());
    claims.put("integrationType", "YBA_INTEGRATION");
    claims.put("integrationId", integrationId.toString());
    return token(claims);
  }

  public static String token(ObjectNode claims) {
    Base64.Encoder encoder = Base64.getUrlEncoder().withoutPadding();
    return encoder.encodeToString("{\"alg\":\"ES384\"}".getBytes(StandardCharsets.UTF_8))
        + "."
        + encoder.encodeToString(claims.toString().getBytes(StandardCharsets.UTF_8))
        + ".signature";
  }
}
