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
        Map.of(CloudType.aws, Set.of(CloudType.gcp), CloudType.gcp, Set.of(CloudType.aws));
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
    assertEquals(both, CrossCloudFederationDirections.configurableTargets(CloudType.aws));
    assertEquals(both, CrossCloudFederationDirections.configurableTargets(CloudType.gcp));
    assertEquals(both, CrossCloudFederationDirections.configurableTargets(CloudType.onprem));
    assertEquals(
        Set.of(CloudType.azu), CrossCloudFederationDirections.configurableTargets(CloudType.azu));
  }
}
