// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks.subtasks;

import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.commissioner.tasks.params.NodeTaskParams;
import com.yugabyte.yw.commissioner.tasks.payload.NodeAgentRpcPayload;
import com.yugabyte.yw.common.NodeAgentClient;
import com.yugabyte.yw.common.NodeCloudDetector;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.models.NodeAgent;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.CloudInfoInterface;
import com.yugabyte.yw.models.helpers.CrossCloudFederationDirections;
import com.yugabyte.yw.models.helpers.CrossCloudFederationTarget;
import com.yugabyte.yw.models.helpers.NodeDetails;
import java.util.Collections;
import java.util.List;
import java.util.concurrent.CancellationException;
import java.util.stream.Collectors;
import javax.annotation.Nullable;
import javax.inject.Inject;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.lang3.StringUtils;
import org.apache.commons.lang3.exception.ExceptionUtils;

/**
 * Configures (or tears down) cross-cloud federated IAM on a DB node via node-agent. Mirrors {@link
 * ManageOtelCollector}: the node-agent RPC does the on-node work.
 */
@Slf4j
public class ManageCloudFederation extends NodeTaskBase {

  private final NodeAgentRpcPayload nodeAgentRpcPayload;
  private final NodeCloudDetector nodeCloudDetector;

  @Inject
  protected ManageCloudFederation(
      BaseTaskDependencies baseTaskDependencies,
      NodeAgentRpcPayload nodeAgentRpcPayload,
      NodeCloudDetector nodeCloudDetector) {
    super(baseTaskDependencies);
    this.nodeAgentRpcPayload = nodeAgentRpcPayload;
    this.nodeCloudDetector = nodeCloudDetector;
  }

  /**
   * Carries every storage cloud the provider is configured for: which of them this node needs
   * depends on the cloud it runs on, which for an on-prem provider is only known once {@link
   * #run()} has probed the node.
   */
  public static class Params extends NodeTaskParams {
    public List<CrossCloudFederationTarget> targets;
    // When false, federation artifacts on this node are torn down.
    public boolean enabled = true;
  }

  @Override
  protected Params taskParams() {
    return (Params) taskParams;
  }

  @Override
  public void run() {
    Universe universe = Universe.getOrBadRequest(taskParams().getUniverseUUID());
    NodeDetails node = universe.getNodeOrBadRequest(taskParams().nodeName);
    Cluster cluster = universe.getCluster(node.placementUuid);
    // Resolved per node: on a cluster that spans providers, userIntent.providerType is backfilled
    // from one arbitrary provider and so does not describe this node.
    CloudType providerCloud = cluster.getProviderCloudType(node);

    if (!NodeAgentClient.isCloudTypeSupported(providerCloud)) {
      // Federation is driven through node-agent; without it there is nothing to do here.
      log.warn(
          "Skipping cloud federation on {}: node-agent not supported for provider type {}",
          taskParams().nodeName,
          providerCloud);
      return;
    }

    NodeAgent nodeAgent = nodeAgentClient.getAndUpgradeOrThrow(node.cloudInfo.private_ip);

    if (!taskParams().enabled) {
      // Teardown drops the whole federation directory, so it needs no source or target: a node
      // configured for any cloud is cleaned up the same way.
      log.info("Tearing down cloud federation on {} using node-agent", taskParams().nodeName);
      nodeAgentClient.runConfigureCloudFederation(
          nodeAgent,
          nodeAgentRpcPayload.setupConfigureCloudFederationBits(
              universe, node, taskParams(), null, Collections.emptyList(), nodeAgent),
          NodeAgentRpcPayload.DEFAULT_CONFIGURE_USER);
      return;
    }

    // A cloud provider already names the cloud every node runs on. For on-prem it does
    // not, so the node's own metadata service is what decides.
    CloudType sourceCloud =
        providerCloud == CloudType.onprem
            ? detectAndPersistPhysicalCloud(universe, node)
            : providerCloud;
    Provider provider = Util.getProviderForNode(node, cluster);
    List<CrossCloudFederationTarget> targets =
        selectTargets(
            taskParams().nodeName,
            sourceCloud,
            providerCloud != CloudType.onprem,
            taskParams().targets);
    if (targets.isEmpty()) {
      // Nothing for this node to do: every cloud its provider configures is one it reaches
      // natively, or it is not a cloud VM at all. Skipping keeps a provider that carries a single
      // target usable by a universe whose nodes span several clouds.
      log.info(
          "Skipping cloud federation on {}: it runs on {} and none of what its provider"
              + " configures ({}) needs federation from there",
          taskParams().nodeName,
          sourceCloud,
          configuredTargetClouds(taskParams().targets));
      return;
    }
    failIfOciNodeHasNoIdentityDomain(
        taskParams().nodeName,
        provider.getName(),
        sourceCloud,
        targets,
        CloudInfoInterface.getOciIdentityDomainUrl(provider));
    for (CrossCloudFederationTarget target : targets) {
      failIfAwsNodeHasGcpTargetForOciNodes(
          taskParams().nodeName,
          sourceCloud,
          target,
          CloudInfoInterface.isGcpTargetForOciNodes(provider));
    }
    if ((sourceCloud == CloudType.oci || targets.size() > 1) && !nodeAgent.isOnYbaVersion()) {
      // An older node-agent ignores the OCI source, reporting success on credentials that fail,
      // and reads only a single target.
      throw new IllegalStateException(
          String.format(
              "Node agent %s is at version %s, not %s. Upgrade it before federating a node on OCI"
                  + " or one with more than one target.",
              nodeAgent.getIp(), nodeAgent.getVersion(), Util.getYbaVersion()));
    }

    log.info(
        "Configuring cloud federation on {} ({} node reaching {}) using node-agent",
        taskParams().nodeName,
        sourceCloud,
        configuredTargetClouds(targets));
    try {
      nodeAgentClient.runConfigureCloudFederation(
          nodeAgent,
          nodeAgentRpcPayload.setupConfigureCloudFederationBits(
              universe, node, taskParams(), sourceCloud, targets, nodeAgent),
          NodeAgentRpcPayload.DEFAULT_CONFIGURE_USER);
    } catch (RuntimeException e) {
      // Never swallow an abort, even a wrapped one.
      if (ExceptionUtils.indexOfType(e, CancellationException.class) >= 0
          || ExceptionUtils.indexOfType(e, InterruptedException.class) >= 0) {
        throw e;
      }
      throw new RuntimeException(
          String.format(
              "Cloud federation failed on node %s (a %s node reaching %s): %s",
              taskParams().nodeName, sourceCloud, configuredTargetClouds(targets), e.getMessage()),
          e);
    }
  }

  /**
   * An OCI node gets its credentials, for any target cloud, from a token its identity domain
   * issues, so it cannot be set up without that domain's URL. Failing here, not skipping, tells the
   * user at setup instead of at the first backup.
   */
  static void failIfOciNodeHasNoIdentityDomain(
      String nodeName,
      String providerName,
      @Nullable CloudType sourceCloud,
      List<CrossCloudFederationTarget> targets,
      @Nullable String identityDomainUrl) {
    if (sourceCloud == CloudType.oci && StringUtils.isBlank(identityDomainUrl)) {
      throw new IllegalStateException(
          String.format(
              "Cloud federation failed on node %s: it runs on OCI and provider %s has no OCI"
                  + " identity domain URL, which an OCI node needs to get the credentials for its"
                  + " targets (%s). Set the identity domain URL on the provider (if a universe"
                  + " using the provider is already federated, disable federated IAM on it first"
                  + " and enable it again afterwards), or put the OCI nodes under a provider of"
                  + " their own, then retry.",
              nodeName, providerName, configuredTargetClouds(targets)));
    }
  }

  /**
   * A gcp target for OCI nodes carries an OCI OIDC audience, which an AWS node cannot use; failing
   * beats writing credentials that cannot work.
   */
  static void failIfAwsNodeHasGcpTargetForOciNodes(
      String nodeName,
      CloudType sourceCloud,
      CrossCloudFederationTarget target,
      boolean gcpTargetIsForOciNodes) {
    if (sourceCloud == CloudType.aws
        && target.targetCloud == CloudType.gcp
        && gcpTargetIsForOciNodes) {
      throw new IllegalStateException(
          String.format(
              "Node %s runs on AWS, but its provider's gcp target is for OCI nodes (the provider"
                  + " has an OCI identity domain URL). Put AWS nodes under a separate provider.",
              nodeName));
    }
  }

  /**
   * The targets a node on {@code sourceCloud} needs, empty when it needs none.
   *
   * <p>Fails when the node's cloud could not be determined - configuring a guess would write
   * credentials that cannot work, and would hide a node that should have been federated. Also fails
   * when the provider names the node's cloud ({@code sourceFixedByProvider}) yet configures a
   * target that cloud cannot federate to. A node whose cloud is known but has no reachable foreign
   * target simply has nothing to do: it reaches every cloud its provider configures natively, or it
   * is not a cloud VM at all. Skipping it is what lets one provider carry a single target while its
   * universe spans several clouds.
   */
  static List<CrossCloudFederationTarget> selectTargets(
      String nodeName,
      @Nullable CloudType sourceCloud,
      boolean sourceFixedByProvider,
      @Nullable List<CrossCloudFederationTarget> targets) {
    if (sourceCloud == null) {
      throw new IllegalStateException(
          String.format(
              "Cannot configure federated IAM on %s: the cloud it runs on could not be determined,"
                  + " so any direction chosen for it would be a guess. Check that the node can"
                  + " reach its instance metadata service.",
              nodeName));
    }
    // Real hardware cannot present a cloud identity, so there is no federation to set up.
    if (!CrossCloudFederationDirections.isSource(sourceCloud)) {
      return Collections.emptyList();
    }
    // A node needs federation only for the clouds it is not running on; same-cloud access is
    // native and must not be replaced with federated credentials.
    List<CrossCloudFederationTarget> foreign =
        targets == null
            ? Collections.emptyList()
            : targets.stream()
                .filter(t -> t != null && t.isUsable() && t.targetCloud != sourceCloud)
                .collect(Collectors.toList());
    List<CrossCloudFederationTarget> reachable =
        foreign.stream()
            .filter(t -> CrossCloudFederationDirections.isSupported(sourceCloud, t.targetCloud))
            .collect(Collectors.toList());
    if (reachable.size() < foreign.size()) {
      List<String> unreachable =
          foreign.stream()
              .filter(t -> !reachable.contains(t))
              .map(t -> String.valueOf(t.targetCloud))
              .collect(Collectors.toList());
      // Saving a cloud provider refuses this; fail here for one that skipped that check.
      if (sourceFixedByProvider) {
        throw new IllegalStateException(
            String.format(
                "Node %s runs on %s and cannot federate to %s, yet its provider configures a"
                    + " federated target there. Remove that target from the provider.",
                nodeName, sourceCloud, unreachable));
      }
      // An on-prem provider spans clouds, so a target only some of its nodes reach is valid.
      log.warn(
          "Node {} runs on {} and cannot federate to {}; a backup from this node to a bucket"
              + " there will not work",
          nodeName,
          sourceCloud,
          unreachable);
    }
    if (reachable.stream().map(t -> t.targetCloud).distinct().count() < reachable.size()) {
      // Saving the provider refuses this; which of the two entries to use would be a guess.
      throw new IllegalStateException(
          String.format(
              "Node %s runs on %s and its provider has more than one federated target for a cloud"
                  + " (%s). Keep one per cloud.",
              nodeName, sourceCloud, configuredTargetClouds(reachable)));
    }
    return reachable;
  }

  private static String configuredTargetClouds(@Nullable List<CrossCloudFederationTarget> targets) {
    if (targets == null || targets.isEmpty()) {
      return "no cloud";
    }
    return targets.stream()
        .map(t -> String.valueOf(t.targetCloud))
        .collect(Collectors.joining(", "));
  }

  /**
   * Records which cloud this on-prem node physically runs on, and returns it. An on-prem provider
   * reports every node as "onprem", so the node's own metadata service is the only thing that says
   * whether it is an AWS, GCP or OCI VM - which is what a mixed on-prem universe needs to pick each
   * node's federation targets.
   *
   * <p>The value is always written, so a node whose underlying machine was replaced cannot keep a
   * stale one. A node that could not be probed is recorded as unknown, and {@link #selectTargets}
   * then fails the subtask rather than configuring a guess.
   */
  @Nullable
  private CloudType detectAndPersistPhysicalCloud(Universe universe, NodeDetails node) {
    CloudType detected =
        nodeCloudDetector.detect(
            universe,
            node,
            confGetter.getConfForScope(universe, UniverseConfKeys.nodeCloudDetectionTimeout));
    log.info("Physical cloud of node {} detected as {}", taskParams().nodeName, detected);
    String physicalCloud = detected == null ? null : detected.name();
    saveUniverseDetails(
        u -> {
          NodeDetails n = u.getNode(taskParams().nodeName);
          if (n != null && n.cloudInfo != null) {
            n.cloudInfo.physicalCloud = physicalCloud;
          }
        });
    return detected;
  }
}
