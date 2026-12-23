// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.config.impl;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;

import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import org.junit.Test;

public class NodeAgentAllowedTlsCiphersValidatorTest {
  private final NodeAgentAllowedTlsCiphersValidator validator =
      new NodeAgentAllowedTlsCiphersValidator();
  private final String key = GlobalConfKeys.nodeAgentServerAllowedTlsCiphers.getKey();

  @Test
  public void testValidLists() {
    assertEquals(key, validator.getKeyPath());
    validator.validateAny(key, "[]");
    validator.validateAny(
        key,
        "[\"TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256\", \"TLS_ECDHE_RSA_WITH_AES_256_GCM_SHA384\"]");
    // HOCON list without quotes, as the UI may send it.
    validator.validateAny(key, "[TLS_ECDHE_ECDSA_WITH_CHACHA20_POLY1305_SHA256]");
  }

  @Test
  public void testUnsupportedNames() {
    for (String value :
        new String[] {
          // Typo.
          "[\"TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA\"]",
          // Insecure in Go.
          "[\"TLS_RSA_WITH_AES_128_GCM_SHA256\"]",
          // TLS 1.3 suites are not configurable.
          "[\"TLS_AES_128_GCM_SHA256\"]",
          // OpenSSL name instead of the IANA name.
          "[\"ECDHE-RSA-AES128-GCM-SHA256\"]",
        }) {
      PlatformServiceException e =
          assertThrows(
              value, PlatformServiceException.class, () -> validator.validateAny(key, value));
      assertTrue(e.getMessage(), e.getMessage().contains("Unsupported TLS cipher suites"));
    }
  }

  @Test
  public void testNotAList() {
    PlatformServiceException e =
        assertThrows(
            PlatformServiceException.class,
            () -> validator.validateAny(key, "TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256"));
    assertTrue(e.getMessage(), e.getMessage().contains("must be a list"));
  }
}
