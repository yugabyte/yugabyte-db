/*
 * Copyright 2026 YugabyteDB, Inc. and Contributors
 *
 * Licensed under the Polyform Free Trial License 1.0.0 (the "License"); you
 * may not use this file except in compliance with the License. You
 * may obtain a copy of the License at
 *
 * http://github.com/YugaByte/yugabyte-db/blob/master/licenses/POLYFORM-FREE-TRIAL-LICENSE-1.0.0.txt
 */
package com.yugabyte.yw.common.config.impl;

import static play.mvc.Http.Status.BAD_REQUEST;

import com.google.common.collect.ImmutableSet;
import com.typesafe.config.Config;
import com.typesafe.config.ConfigFactory;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfigPreChangeValidator;
import com.yugabyte.yw.models.helpers.CommonUtils;
import java.util.List;
import java.util.Set;
import java.util.stream.Collectors;
import javax.inject.Inject;
import javax.inject.Singleton;
import org.apache.commons.lang3.StringUtils;

/**
 * Rejects names in {@code yb.node_agent.server.tls_cipher_suites} that node agents would refuse, so
 * that a typo fails here instead of on every node.
 */
@Singleton
public class NodeAgentAllowedTlsCiphersValidator implements RuntimeConfigPreChangeValidator {

  /**
   * The TLS 1.2 suites that Go considers secure, as returned by {@code tls.CipherSuites()}. Node
   * agents accept only these. Go always enables its TLS 1.3 suites, so they are not listed.
   */
  public static final Set<String> SUPPORTED_CIPHERS =
      ImmutableSet.of(
          "TLS_ECDHE_ECDSA_WITH_AES_128_CBC_SHA",
          "TLS_ECDHE_ECDSA_WITH_AES_256_CBC_SHA",
          "TLS_ECDHE_RSA_WITH_AES_128_CBC_SHA",
          "TLS_ECDHE_RSA_WITH_AES_256_CBC_SHA",
          "TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256",
          "TLS_ECDHE_ECDSA_WITH_AES_256_GCM_SHA384",
          "TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256",
          "TLS_ECDHE_RSA_WITH_AES_256_GCM_SHA384",
          "TLS_ECDHE_RSA_WITH_CHACHA20_POLY1305_SHA256",
          "TLS_ECDHE_ECDSA_WITH_CHACHA20_POLY1305_SHA256");

  /** The suites in SUPPORTED_CIPHERS that a node agent negotiates in FIPS mode. */
  public static final Set<String> FIPS_CIPHERS =
      ImmutableSet.of(
          "TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256",
          "TLS_ECDHE_ECDSA_WITH_AES_256_GCM_SHA384",
          "TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256",
          "TLS_ECDHE_RSA_WITH_AES_256_GCM_SHA384");

  private final Config staticConfig;

  @Inject
  public NodeAgentAllowedTlsCiphersValidator(Config staticConfig) {
    this.staticConfig = staticConfig;
  }

  /**
   * Returns the names trimmed, without blanks or duplicates. Throws BAD_REQUEST for a list that a
   * node agent would refuse, or that leaves it no TLS 1.2 suite for its RSA certificate.
   */
  public static List<String> validate(List<String> ciphers, boolean fipsEnabled) {
    List<String> names =
        ciphers.stream()
            .map(String::trim)
            .filter(StringUtils::isNotEmpty)
            .distinct()
            .collect(Collectors.toList());
    Set<String> allowed = fipsEnabled ? FIPS_CIPHERS : SUPPORTED_CIPHERS;
    List<String> unsupported =
        names.stream().filter(c -> !allowed.contains(c)).collect(Collectors.toList());
    if (!unsupported.isEmpty()) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          String.format(
              "Unsupported TLS cipher suites %s for node agent%s. Supported: %s",
              unsupported, fipsEnabled ? " with FIPS enabled" : "", allowed));
    }
    if (!names.isEmpty() && names.stream().noneMatch(c -> c.startsWith("TLS_ECDHE_RSA_"))) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          "Node agent certificates that YBA generates are RSA, so include a TLS_ECDHE_RSA_ suite");
    }
    return names;
  }

  @Override
  public String getKeyPath() {
    return GlobalConfKeys.nodeAgentServerAllowedTlsCiphers.getKey();
  }

  @Override
  public void validateAny(String path, String newValue) {
    List<String> ciphers;
    try {
      ciphers = ConfigFactory.parseString("key = " + newValue).getStringList("key");
    } catch (Exception e) {
      throw new PlatformServiceException(
          BAD_REQUEST, "Invalid value for " + path + ". It must be a list of cipher suite names");
    }
    validate(ciphers, staticConfig.getBoolean(CommonUtils.FIPS_ENABLED));
  }
}
