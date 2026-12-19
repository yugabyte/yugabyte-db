// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.models.helpers;

import static org.junit.Assert.assertEquals;

import com.yugabyte.yw.commissioner.Common.CloudType;
import java.util.Map;
import java.util.Set;
import org.junit.Test;

public class CrossCloudFederationDirectionsTest {

  /** Every (node cloud, storage cloud) pair: a node pointed at any other has no credentials. */
  @Test
  public void testExactlyTheServedDirectionsAreSupported() {
    Map<CloudType, Set<CloudType>> served =
        Map.of(
            CloudType.aws, Set.of(CloudType.gcp),
            CloudType.gcp, Set.of(CloudType.aws),
            CloudType.oci, Set.of(CloudType.gcp, CloudType.aws));
    for (CloudType source : CloudType.values()) {
      Set<CloudType> targets = served.getOrDefault(source, Set.of());
      assertEquals(source.name(), targets, CrossCloudFederationDirections.supportedTargets(source));
      assertEquals(
          source.name(), !targets.isEmpty(), CrossCloudFederationDirections.isSource(source));
      for (CloudType target : CloudType.values()) {
        assertEquals(
            source + " -> " + target,
            targets.contains(target),
            CrossCloudFederationDirections.isSupported(source, target));
      }
    }
    assertEquals(Set.of(CloudType.aws, CloudType.gcp), CrossCloudFederationDirections.allTargets());
  }

  /** A cloud provider may name its own cloud and what that cloud reaches; on-prem, any target. */
  @Test
  public void testConfigurableTargets() {
    Set<CloudType> both = Set.of(CloudType.aws, CloudType.gcp);
    Set<CloudType> ociTargets = Set.of(CloudType.aws, CloudType.gcp, CloudType.oci);
    assertEquals(both, CrossCloudFederationDirections.configurableTargets(CloudType.aws));
    assertEquals(both, CrossCloudFederationDirections.configurableTargets(CloudType.gcp));
    assertEquals(both, CrossCloudFederationDirections.configurableTargets(CloudType.onprem));
    assertEquals(
        Set.of(CloudType.azu), CrossCloudFederationDirections.configurableTargets(CloudType.azu));
    assertEquals(ociTargets, CrossCloudFederationDirections.configurableTargets(CloudType.oci));
  }

  private static void assertValidOciIdentityDomainUrl(boolean valid, String... urls) {
    for (String url : urls) {
      assertEquals(
          String.valueOf(url), valid, CrossCloudFederationTarget.isValidOciIdentityDomainUrl(url));
    }
  }

  @Test
  public void testOciIdentityDomainUrl() {
    String host = "idcs-abc123.identity.oraclecloud.com";
    String url = "https://" + host;
    // The OCI console shows the domain URL with the port, so users paste it that way.
    assertValidOciIdentityDomainUrl(true, url, url + ":443", url.replace("cloud", "govcloud"));
    assertValidOciIdentityDomainUrl(false, null, "", "   ", host, "http://" + host);
    assertValidOciIdentityDomainUrl(
        false, url + "/", url + "/oauth2/v1/token", url + ":8443", url + " evil.example");
    assertValidOciIdentityDomainUrl(
        false, url + "?x=1", "https://user@" + host, "https://localhost");
    assertValidOciIdentityDomainUrl(
        false, "https://-" + host, "https://" + "a".repeat(64) + ".oraclecloud.com");
  }
}
