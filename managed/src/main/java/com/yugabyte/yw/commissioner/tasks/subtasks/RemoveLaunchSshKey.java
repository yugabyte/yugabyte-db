// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks.subtasks;

import com.fasterxml.jackson.databind.JsonNode;
import com.google.common.annotations.VisibleForTesting;
import com.google.common.collect.ImmutableList;
import com.yugabyte.yw.cloud.aws.AWSCloudImpl;
import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.commissioner.tasks.params.NodeTaskParams;
import com.yugabyte.yw.common.ShellResponse;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.config.ProviderConfKeys;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.models.AccessKey;
import com.yugabyte.yw.models.NodeAgent;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.nodeagent.RotateSshKeyInput;
import java.time.Duration;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Optional;
import java.util.Set;
import javax.inject.Inject;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.lang3.StringUtils;
import play.libs.Json;

/**
 * Removes the key a node was launched with from authorized_keys when it is no longer the universe's
 * access key.
 *
 * <p>On the first boot after a root volume swap, cloud-init sees a new instance and adds the launch
 * key again (AWS KeyName, Azure osProfile key). Neither can be changed after launch, so a key that
 * rotation removed would work again. Keys that are not the launch key, such as ones baked into the
 * image, are kept.
 */
@Slf4j
public class RemoveLaunchSshKey extends NodeTaskBase {

  // Works whether the instance requires IMDSv2 or also allows IMDSv1.
  @VisibleForTesting
  static final String AWS_IMDS_SCRIPT =
      "T=$(curl -sf -m 5 -X PUT http://169.254.169.254/latest/api/token"
          + " -H 'X-aws-ec2-metadata-token-ttl-seconds: 60') && curl -sf -m 5"
          + " -H \"X-aws-ec2-metadata-token: $T\""
          + " http://169.254.169.254/latest/meta-data/public-keys/0/openssh-key";

  @VisibleForTesting
  static final String AZURE_IMDS_SCRIPT =
      "curl -sf -m 5 -H Metadata:true"
          + " 'http://169.254.169.254/metadata/instance/compute/publicKeys?api-version=2021-02-01'";

  // A node that just booted can briefly fail IMDS requests.
  private static final int IMDS_ATTEMPTS = 3;

  @VisibleForTesting Duration imdsRetryDelay = Duration.ofSeconds(2);

  private final AWSCloudImpl awsCloudImpl;

  @Inject
  protected RemoveLaunchSshKey(
      BaseTaskDependencies baseTaskDependencies, AWSCloudImpl awsCloudImpl) {
    super(baseTaskDependencies);
    this.awsCloudImpl = awsCloudImpl;
  }

  public static class Params extends NodeTaskParams {}

  @Override
  protected Params taskParams() {
    return (Params) taskParams;
  }

  @Override
  public void run() {
    Universe universe = Universe.getOrBadRequest(taskParams().getUniverseUUID());
    NodeDetails node = universe.getNodeOrBadRequest(taskParams().nodeName);
    Cluster cluster = universe.getCluster(node.placementUuid);
    // A cluster can span providers, each with its own access key.
    Provider provider = Provider.getOrBadRequest(cluster.getProviderUUIDForNode(node));
    Optional<NodeAgent> nodeAgent = nodeAgentClient.maybeGetAndUpgrade(node.cloudInfo.private_ip);
    if (nodeAgent.isEmpty()) {
      log.warn("No node agent on {}; not checking for a stale launch key", node.nodeName);
      return;
    }
    AccessKey accessKey =
        AccessKey.getOrBadRequest(
            provider.getUuid(), cluster.userIntent.getAccessKeyCodeForProvider(provider.getUuid()));
    // YBA keeps only the private key of an uploaded key. Rotation reads the public key of both the
    // old and the new key, so a universe on such a key was never rotated, and its launch key is
    // that key.
    if (StringUtils.isBlank(accessKey.getKeyInfo().publicKey)) {
      log.info(
          "Access key {} has no public key, so {} still has its launch key; nothing to remove",
          accessKey.getKeyCode(),
          node.nodeName);
      return;
    }
    String currentKey = accessKey.getPublicKeyContent();
    // Otherwise every launch key, even the current one, would compare as stale.
    if (keyTypeAndBody(currentKey) == null) {
      throw new RuntimeException(
          "Public key of access key "
              + accessKey.getKeyCode()
              + " is not an OpenSSH public key; not removing any key from "
              + node.nodeName);
    }
    List<String> staleKeys = new ArrayList<>();
    for (String launchKey : getLaunchKeys(provider, node, nodeAgent.get())) {
      if (!isSameKey(launchKey, currentKey)) {
        staleKeys.add(launchKey);
      }
    }
    if (staleKeys.isEmpty()) {
      log.info("Launch key of {} is the current access key", node.nodeName);
      return;
    }
    String remoteTmp = confGetter.getConfForScope(provider, ProviderConfKeys.remoteTmpDirectory);
    Set<String> users = new LinkedHashSet<>();
    // The target image's user, persisted on the node before provisioning, else the image default.
    users.add(
        StringUtils.isNotBlank(node.sshUserOverride)
            ? node.sshUserOverride
            : imageBundleUtil.findEffectiveSshUser(provider, universe, cluster.userIntent, node));
    // YNP copies the sudo user's authorized_keys to the yugabyte user.
    users.add(Util.DEFAULT_YB_SSH_USER);
    for (String staleKey : staleKeys) {
      for (String user : users) {
        log.info("Removing the launch key from {} on {}", user, node.nodeName);
        nodeAgentClient.runRotateSshKey(
            nodeAgent.get(),
            RotateSshKeyInput.newBuilder()
                .setRemoteTmp(remoteTmp)
                .setSshUser(user)
                .setOldPublicKeyContent(staleKey)
                .build(),
            user);
      }
    }
  }

  private List<String> getLaunchKeys(Provider provider, NodeDetails node, NodeAgent nodeAgent) {
    CloudType cloudType = provider.getCloudCode();
    if (cloudType == CloudType.aws) {
      ShellResponse response = runImdsScript(nodeAgent, AWS_IMDS_SCRIPT);
      if (response.code == 0) {
        return parseKeyLines(response.message);
      }
      // IMDS is turned off on the instance.
      log.info("IMDS is not reachable on {}; reading its key pair from EC2", node.nodeName);
      String keyPairName = awsCloudImpl.getLaunchKeyPairName(provider, node);
      if (StringUtils.isBlank(keyPairName)) {
        return List.of();
      }
      // YBA names the AWS key pairs it creates after their access key code.
      Optional<AccessKey> launchKey =
          AccessKey.getAll(provider.getUuid()).stream()
              .filter(k -> keyPairName.equals(k.getKeyInfo().keyPairName))
              .findFirst();
      if (launchKey.isEmpty()) {
        log.warn(
            "Key pair {} of {} is not a YBA access key; leaving it in place",
            keyPairName,
            node.nodeName);
        return List.of();
      }
      return List.of(launchKey.get().getPublicKeyContent());
    }
    if (cloudType == CloudType.azu) {
      ShellResponse response = runImdsScript(nodeAgent, AZURE_IMDS_SCRIPT);
      if (response.code != 0) {
        throw new RuntimeException(
            "Could not read the launch key of "
                + node.nodeName
                + " from IMDS: "
                + response.message);
      }
      return parseAzurePublicKeys(response.message);
    }
    return List.of();
  }

  private ShellResponse runImdsScript(NodeAgent nodeAgent, String script) {
    ShellResponse response = null;
    for (int attempt = 1; attempt <= IMDS_ATTEMPTS; attempt++) {
      response = nodeAgentClient.executeCommand(nodeAgent, ImmutableList.of("bash", "-c", script));
      if (response.code == 0) {
        break;
      }
      if (attempt < IMDS_ATTEMPTS && !imdsRetryDelay.isZero()) {
        waitFor(imdsRetryDelay);
      }
    }
    return response;
  }

  @VisibleForTesting
  static List<String> parseKeyLines(String output) {
    List<String> keys = new ArrayList<>();
    if (output == null) {
      return keys;
    }
    for (String line : output.split("\\R")) {
      if (keyTypeAndBody(line) != null) {
        keys.add(line.trim());
      }
    }
    return keys;
  }

  @VisibleForTesting
  static List<String> parseAzurePublicKeys(String output) {
    List<String> keys = new ArrayList<>();
    JsonNode json = Json.parse(output.trim());
    for (JsonNode entry : json) {
      String keyData = entry.path("keyData").asText("");
      keys.addAll(parseKeyLines(keyData));
    }
    return keys;
  }

  // Compares key type and body, ignoring the comment.
  @VisibleForTesting
  static boolean isSameKey(String key1, String key2) {
    List<String> k1 = keyTypeAndBody(key1);
    return k1 != null && k1.equals(keyTypeAndBody(key2));
  }

  private static List<String> keyTypeAndBody(String key) {
    if (key == null) {
      return null;
    }
    String[] parts = key.trim().split("\\s+");
    if (parts.length < 2
        || !(parts[0].startsWith("ssh-")
            || parts[0].startsWith("ecdsa-")
            || parts[0].startsWith("sk-"))) {
      return null;
    }
    return Arrays.asList(parts[0], parts[1]);
  }
}
