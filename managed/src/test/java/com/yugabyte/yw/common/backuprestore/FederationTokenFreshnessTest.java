// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.backuprestore;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertTrue;

import java.time.Instant;
import java.util.List;
import org.junit.Test;

public class FederationTokenFreshnessTest {

  private static final Instant NOW = Instant.ofEpochSecond(2_000_000);

  private static List<String> expired(String output) {
    return FederationTokenFreshness.expiredTokens("node-1", output, NOW);
  }

  @Test
  public void testReportsEveryExpiredTokenByNodeAndTime() {
    List<String> messages =
        expired(
            "{\"tokens\":[{\"file\":\"a.jwt\",\"expiresAt\":1999999},"
                + "{\"file\":\"b.jwt\",\"expiresAt\":2000001},"
                + "{\"file\":\"c.jwt\",\"expiresAt\":2000000}]}");
    assertEquals(2, messages.size());
    assertTrue(messages.get(0), messages.get(0).contains("token on node node-1 expired at"));
    assertTrue(messages.get(0), messages.get(0).contains("(a.jwt)"));
    assertTrue(messages.get(1), messages.get(1).contains("(c.jwt)"));
  }

  @Test
  public void testWhatCannotBeReadIsNotExpired() {
    assertTrue(expired("{\"tokens\":[]}").isEmpty());
    assertTrue(expired("{}").isEmpty());
    // A token file with no readable expiry is reported by node-agent with an error and no time.
    assertTrue(expired("{\"tokens\":[{\"file\":\"x.jwt\",\"error\":\"not a JWT\"}]}").isEmpty());
    assertTrue(expired("not json").isEmpty());
  }
}
