// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.backuprestore;

import com.fasterxml.jackson.databind.JsonNode;
import java.time.Instant;
import java.util.ArrayList;
import java.util.List;
import lombok.extern.slf4j.Slf4j;
import play.libs.Json;

/**
 * Reads what node-agent's {@code federation token-expiry} prints for a node's federation directory:
 * {@code {"tokens":[{"file":"x.jwt","expiresAt":<unix seconds>}]}}. It covers every token file in
 * the directory, so a token source added later is checked without a change here.
 */
@Slf4j
final class FederationTokenFreshness {

  private FederationTokenFreshness() {}

  /** One message per token on {@code nodeName} that had expired by {@code now}. */
  static List<String> expiredTokens(String nodeName, String output, Instant now) {
    List<String> expired = new ArrayList<>();
    JsonNode tokens;
    try {
      tokens = Json.parse(output).path("tokens");
    } catch (RuntimeException e) {
      // Unreadable output says nothing about the token, so it must not fail the backup.
      log.warn(
          "Could not read the federation token expiry of node {}: {}", nodeName, e.getMessage());
      return expired;
    }
    for (JsonNode token : tokens) {
      long expiresAt = token.path("expiresAt").asLong(0);
      if (expiresAt > 0 && !Instant.ofEpochSecond(expiresAt).isAfter(now)) {
        expired.add(
            String.format(
                "the federation token on node %s expired at %s (%s)",
                nodeName, Instant.ofEpochSecond(expiresAt), token.path("file").asText()));
      }
    }
    return expired;
  }
}
