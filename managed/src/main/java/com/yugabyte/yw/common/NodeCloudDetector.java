// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common;

import static com.yugabyte.yw.common.CloudMetadataEndpoints.AWS_IMDSV2_TOKEN_PATH;
import static com.yugabyte.yw.common.CloudMetadataEndpoints.AWS_IMDSV2_TOKEN_TTL_HEADER;
import static com.yugabyte.yw.common.CloudMetadataEndpoints.AWS_INSTANCE_ID_PATH;
import static com.yugabyte.yw.common.CloudMetadataEndpoints.GCP_INSTANCE_ID_PATH;
import static com.yugabyte.yw.common.CloudMetadataEndpoints.GCP_METADATA_FLAVOR;
import static com.yugabyte.yw.common.CloudMetadataEndpoints.GCP_METADATA_FLAVOR_HEADER;
import static com.yugabyte.yw.common.CloudMetadataEndpoints.GCP_METADATA_HOST;
import static com.yugabyte.yw.common.CloudMetadataEndpoints.METADATA_IP;

import com.google.common.collect.ImmutableList;
import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.NodeDetails;
import java.time.Duration;
import java.util.List;
import java.util.regex.Pattern;
import javax.inject.Inject;
import javax.inject.Singleton;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.lang3.StringUtils;

/**
 * Detects the cloud that an on-prem node physically runs on by probing the node's instance metadata
 * service.
 *
 * <p>An on-prem provider reports {@code cloudInfo.cloud = "onprem"} for every node, which says
 * nothing about the underlying infrastructure. Cross-cloud federated IAM does need to know it: an
 * on-prem universe can mix AWS, GCP and OCI VMs, and a node only needs federation for the cloud it
 * is <i>not</i> running on (an AWS or OCI node reaching GCS, a GCP node reaching S3).
 *
 * <p>Detection separates "this node is not a cloud VM" from "we could not find out", because the
 * two call for different handling: the first is a final answer, the second is worth retrying later.
 */
@Slf4j
@Singleton
public class NodeCloudDetector {

  // The timeout mirrors the one ybops uses.
  private static final String PROBE_TIMEOUT_SECS = "2";
  private static final String AWS_INSTANCE_ID_URL = "http://" + METADATA_IP + AWS_INSTANCE_ID_PATH;
  private static final String AWS_IMDSV2_TOKEN_URL =
      "http://" + METADATA_IP + AWS_IMDSV2_TOKEN_PATH;
  private static final Pattern IMDSV2_TOKEN_PATTERN = Pattern.compile("[A-Za-z0-9._~+/=-]+");
  private static final String OCI_INSTANCE_ID_URL = "http://" + METADATA_IP + "/opc/v2/instance/id";

  // GCE resolves metadata.google.internal; the link-local IP is the fallback for a node that
  // cannot resolve it.
  private static final List<String> GCP_PROBE_URLS =
      ImmutableList.of(
          "http://" + GCP_METADATA_HOST + GCP_INSTANCE_ID_PATH,
          "http://" + METADATA_IP + GCP_INSTANCE_ID_PATH);

  // The metadata services are link-local and must be reached directly. A node may well have a
  // proxy configured (YBA has ProxyConfig, and YNP exports NO_PROXY into the shell), so tell curl
  // explicitly rather than relying on the node's environment listing these hosts. An explicit list
  // is used instead of "*" because the bash wrapper would glob-expand that.
  private static final String NO_PROXY_HOSTS = METADATA_IP + "," + GCP_METADATA_HOST;

  // Shell exit code for a command that is not installed. curl is missing rather than the endpoint
  // being absent, so the probe told us nothing about the node's cloud.
  private static final int COMMAND_NOT_FOUND = 127;

  private final NodeUniverseManager nodeUniverseManager;

  @Inject
  public NodeCloudDetector(NodeUniverseManager nodeUniverseManager) {
    this.nodeUniverseManager = nodeUniverseManager;
  }

  /**
   * Returns the cloud the node physically runs on:
   *
   * <ul>
   *   <li>{@link CloudType#aws}, {@link CloudType#gcp} or {@link CloudType#oci} - that metadata
   *       service answered. On AWS an issued IMDSv2 token is enough: GCP has already been ruled
   *       out, and the token endpoint is AWS-specific.
   *   <li>{@link CloudType#onprem} - every probe ran and none answered, so the node is not an AWS,
   *       GCP or OCI VM.
   *   <li>{@code null} - at least one probe could not be run (the node was unreachable, or {@code
   *       curl} is missing), so nothing was learned.
   * </ul>
   *
   * <p>GCP is checked first because GCE requires the {@code Metadata-Flavor} header, so an answer
   * there identifies GCP unambiguously; AWS IMDS replies 404 to the GCP path and vice versa, so
   * neither probe can produce a false positive on the other cloud. OCI is probed last, only after
   * both have declined.
   */
  public CloudType detect(Universe universe, NodeDetails node, Duration probeTimeout) {
    ShellProcessContext context =
        ShellProcessContext.builder()
            .logCmdOutput(true)
            .timeoutSecs(probeTimeout.getSeconds())
            .build();
    boolean allProbesRan = true;

    for (String url : GCP_PROBE_URLS) {
      ShellResponse response =
          runProbe(
              universe,
              node,
              context,
              curl("-H", GCP_METADATA_FLAVOR_HEADER + ":" + GCP_METADATA_FLAVOR, url));
      if (response == null) {
        allProbesRan = false;
      } else if (response.isSuccess()) {
        return CloudType.gcp;
      }
    }

    // IMDSv2 requires a token first; fall back to IMDSv1 for instances that still allow it.
    ShellResponse tokenResponse =
        runProbe(
            universe,
            node,
            context,
            curl("-X", "PUT", AWS_IMDSV2_TOKEN_URL, "-H", AWS_IMDSV2_TOKEN_TTL_HEADER + ":60"));
    if (tokenResponse == null) {
      allProbesRan = false;
    } else if (tokenResponse.isSuccess()) {
      String token = extractImdsV2Token(tokenResponse);
      if (token != null) {
        ShellResponse response =
            runProbe(
                universe,
                node,
                context,
                curl("-H", "X-aws-ec2-metadata-token:" + token, AWS_INSTANCE_ID_URL));
        if (response != null && response.isSuccess()) {
          return CloudType.aws;
        }
      }
      // Only AWS issues this token, so the node is on AWS even though the token did not get its
      // instance ID. Federation needs only the cloud, and calling the node onprem would silently
      // skip it.
      log.warn(
          "Node's AWS metadata service issued a token, but the instance ID could not be read with"
              + " it; detecting the node as AWS anyway");
      return CloudType.aws;
    }

    ShellResponse imdsV1Response = runProbe(universe, node, context, curl(AWS_INSTANCE_ID_URL));
    if (imdsV1Response == null) {
      allProbesRan = false;
    } else if (imdsV1Response.isSuccess()) {
      return CloudType.aws;
    }

    // OCI's metadata service requires this fixed bearer header, so no other cloud answers it.
    ShellResponse ociResponse =
        runProbe(
            universe,
            node,
            context,
            curl("-H", "Authorization:Bearer Oracle", OCI_INSTANCE_ID_URL));
    if (ociResponse == null) {
      allProbesRan = false;
    } else if (ociResponse.isSuccess()) {
      return CloudType.oci;
    }

    if (!allProbesRan) {
      log.warn("Could not probe the node's metadata services; its cloud stays unknown");
      return null;
    }
    log.info("Node answered no metadata service; recording it as a physical node");
    return CloudType.onprem;
  }

  /** Returns the IMDSv2 token, or null when the endpoint refused or returned something unusable. */
  private static String extractImdsV2Token(ShellResponse response) {
    if (!response.isSuccess() || StringUtils.isBlank(response.message)) {
      return null;
    }
    // A successful response starts with the "Command output:" prefix, which is not part of it.
    String token = response.extractRunCommandOutput();
    if (token.isEmpty()) {
      return null;
    }
    // The token is passed back inside a command line that reaches the node's shell, and the
    // transports quote an argument only if it holds a space. Accept only the characters a token is
    // made of, so nothing in it can be taken as shell syntax.
    if (!IMDSV2_TOKEN_PATTERN.matcher(token).matches()) {
      log.warn("Ignoring malformed IMDSv2 token from the node");
      return null;
    }
    return token;
  }

  /**
   * Builds a curl invocation. No token carries quotes: the node-agent bash wrapper single-quotes
   * any argument that contains a space without escaping it (see {@code
   * NodeAgentClient.getBashCommand}), which suits OCI's header and breaks a quoted one.
   */
  private static List<String> curl(String... args) {
    return ImmutableList.<String>builder()
        .add("curl", "-sf", "-m", PROBE_TIMEOUT_SECS, "--noproxy", NO_PROXY_HOSTS)
        .add(args)
        .build();
  }

  /**
   * Runs one probe. Returns the response when the probe executed - its exit code then says whether
   * the endpoint answered - or null when the probe could not be run at all.
   */
  private ShellResponse runProbe(
      Universe universe, NodeDetails node, ShellProcessContext context, List<String> command) {
    ShellResponse response;
    try {
      response =
          nodeUniverseManager.runCommand(NodeUniverseContext.of(universe, node, context), command);
    } catch (Exception e) {
      log.warn("Cloud detection probe {} could not be run: {}", command, e.getMessage());
      return null;
    }
    if (response == null || response.code == COMMAND_NOT_FOUND) {
      log.warn("Cloud detection probe {} could not be run: curl is missing on the node", command);
      return null;
    }
    if (!response.isSuccess()) {
      log.debug("Cloud detection probe {} exited {}: {}", command, response.code, response.message);
    }
    return response;
  }
}
