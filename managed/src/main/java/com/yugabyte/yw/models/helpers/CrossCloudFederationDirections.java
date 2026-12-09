// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.models.helpers;

import com.google.common.collect.ImmutableMap;
import com.google.common.collect.ImmutableSet;
import com.yugabyte.yw.commissioner.Common.CloudType;
import java.util.Collection;
import java.util.Collections;
import java.util.Map;
import java.util.Set;

/**
 * The (node cloud -> storage cloud) pairs cross-cloud federated IAM can serve. Every check of which
 * clouds can federate reads this, so a new pair is enabled here; node-agent mirrors it in
 * validateFederationDirection.
 */
public final class CrossCloudFederationDirections {

  private static final Map<CloudType, Set<CloudType>> DIRECTIONS =
      ImmutableMap.of(
          // GCS-on-AWS: the node presents its AWS identity to GCP Workload Identity Federation.
          CloudType.aws, ImmutableSet.of(CloudType.gcp),
          // S3-on-GCP: the node exchanges its GCE token for AWS credentials.
          CloudType.gcp, ImmutableSet.of(CloudType.aws));

  private static final Set<CloudType> ALL_TARGETS =
      DIRECTIONS.values().stream()
          .flatMap(Collection::stream)
          .collect(ImmutableSet.toImmutableSet());

  private CrossCloudFederationDirections() {}

  /** Whether a node on {@code source} can federate to a bucket on {@code target}. */
  public static boolean isSupported(CloudType source, CloudType target) {
    return supportedTargets(source).contains(target);
  }

  /** Whether {@code cloud} can be the source of any federation direction. */
  public static boolean isSource(CloudType cloud) {
    return DIRECTIONS.containsKey(cloud);
  }

  /** The storage clouds a node on {@code source} can reach by federation; empty when none. */
  public static Set<CloudType> supportedTargets(CloudType source) {
    return DIRECTIONS.getOrDefault(source, Collections.emptySet());
  }

  /** Every storage cloud some node cloud can reach by federation. */
  public static Set<CloudType> allTargets() {
    return ALL_TARGETS;
  }
}
