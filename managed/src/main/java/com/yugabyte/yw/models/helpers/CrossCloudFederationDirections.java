// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.models.helpers;

import com.google.common.collect.ImmutableMap;
import com.google.common.collect.ImmutableSet;
import com.google.common.collect.Sets;
import com.yugabyte.yw.commissioner.Common.CloudType;
import java.util.Collection;
import java.util.Collections;
import java.util.Map;
import java.util.Set;

/**
 * The (node cloud -> storage cloud) pairs cross-cloud federated IAM can serve on DB nodes. Every
 * node-side check of which clouds can federate reads this; node-agent mirrors it in
 * validateFederationDirection. YBA's own access to a bucket (its host cloud to the bucket's cloud,
 * BackupHelper.canPresentFederatedIdentity) is a separate check that this list does not cover.
 *
 * <p>An entry here only opens the checks. A new node cloud also needs its CloudProvider value in
 * node-agent's yb.proto and NodeAgentRpcPayload.toProto, and detection in NodeCloudDetector for
 * on-prem nodes. A new storage cloud also needs its credential cases in NodeAgentRpcPayload and in
 * node-agent's configure_cloud_federation.go, and BackupHelper's checks for YBA's own access.
 */
public final class CrossCloudFederationDirections {

  private static final Map<CloudType, Set<CloudType>> DIRECTIONS =
      ImmutableMap.of(
          // GCS-on-AWS: the node presents its AWS identity to GCP Workload Identity Federation.
          CloudType.aws, ImmutableSet.of(CloudType.gcp),
          // S3-on-GCP: the node exchanges its GCE token for AWS credentials.
          CloudType.gcp, ImmutableSet.of(CloudType.aws),
          // GCS-on-OCI, S3-on-OCI: the node exchanges its instance principal for an identity-domain
          // JWT, which GCP workload identity federation or AWS STS then accepts.
          CloudType.oci, ImmutableSet.of(CloudType.gcp, CloudType.aws));

  private static final Set<CloudType> ALL_TARGETS =
      DIRECTIONS.values().stream()
          .flatMap(Collection::stream)
          .collect(ImmutableSet.toImmutableSet());

  private CrossCloudFederationDirections() {}

  /** Whether a node on {@code source} can federate to a bucket on {@code target}. */
  public static boolean isSupported(CloudType source, CloudType target) {
    return supportedTargets(source).contains(target);
  }

  /**
   * Whether a node on {@code source} keeps its identity token in a file a refresher rewrites, so
   * that the token can go stale. Add a source here when its refresher lands; YBA then checks the
   * file before a backup.
   */
  public static boolean writesTokenFile(CloudType source) {
    return source == CloudType.oci;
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

  /**
   * The target clouds a provider of {@code providerCloud} may configure. An on-prem provider's
   * nodes may run on any cloud, so it may name any target. A cloud provider's nodes run on its own
   * cloud, so it may name only what that cloud reaches, plus its own cloud, whose entry only YBA
   * reads.
   */
  public static Set<CloudType> configurableTargets(CloudType providerCloud) {
    if (providerCloud == CloudType.onprem) {
      return ALL_TARGETS;
    }
    return Sets.union(supportedTargets(providerCloud), ImmutableSet.of(providerCloud))
        .immutableCopy();
  }
}
