// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks.subtasks.check;

import com.google.common.collect.ImmutableList;
import com.google.inject.Inject;
import com.google.inject.Singleton;
import com.typesafe.config.Config;
import com.yugabyte.yw.cloud.PublicCloudConstants.Architecture;
import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.commissioner.tasks.UniverseTaskBase.ServerType;
import com.yugabyte.yw.commissioner.tasks.payload.NodeAgentRpcPayload;
import com.yugabyte.yw.commissioner.tasks.subtasks.AnsibleConfigureServers;
import com.yugabyte.yw.common.KubernetesManagerFactory;
import com.yugabyte.yw.common.KubernetesUtil;
import com.yugabyte.yw.common.LocalNodeManager;
import com.yugabyte.yw.common.NodeAgentClient;
import com.yugabyte.yw.common.NodeManager;
import com.yugabyte.yw.common.NodeManager.NodeCommandType;
import com.yugabyte.yw.common.NodeUniverseContext;
import com.yugabyte.yw.common.NodeUniverseManager;
import com.yugabyte.yw.common.ReleaseContainer;
import com.yugabyte.yw.common.ReleaseManager;
import com.yugabyte.yw.common.ShellProcessContext;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.concurrent.KeyLock;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.forms.UpgradeTaskParams.UpgradeTaskSubType;
import com.yugabyte.yw.forms.UpgradeTaskParams.UpgradeTaskType;
import com.yugabyte.yw.models.NodeAgent;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.NodeDetails;
import java.util.List;
import java.util.Map;
import java.util.function.Consumer;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.lang3.StringUtils;

/**
 * Puts a DB release on a node or pod for a precheck that runs one of its binaries, and removes it
 * afterwards.
 */
@Slf4j
@Singleton
public class TemporarySoftwareInstaller {

  private static final String TSERVER_CONTAINER = "yb-tserver";
  private static final String USABLE = "usable";
  private static final String NOT_USABLE = "not-usable";

  // "Run prechecks" runs all prechecks in parallel, and every install of a version on a node uses
  // the same directory, which the download and the cleanup delete. So the lock is held for the
  // whole time a check uses the software.
  private final KeyLock<String> nodeLock = new KeyLock<>();

  private final Config config;
  private final KubernetesManagerFactory kubernetesManagerFactory;
  private final LocalNodeManager localNodeManager;
  private final NodeAgentClient nodeAgentClient;
  private final NodeAgentRpcPayload nodeAgentRpcPayload;
  private final NodeManager nodeManager;
  private final NodeUniverseManager nodeUniverseManager;
  private final ReleaseManager releaseManager;

  @Inject
  public TemporarySoftwareInstaller(
      Config config,
      KubernetesManagerFactory kubernetesManagerFactory,
      LocalNodeManager localNodeManager,
      NodeAgentClient nodeAgentClient,
      NodeAgentRpcPayload nodeAgentRpcPayload,
      NodeManager nodeManager,
      NodeUniverseManager nodeUniverseManager,
      ReleaseManager releaseManager) {
    this.config = config;
    this.kubernetesManagerFactory = kubernetesManagerFactory;
    this.localNodeManager = localNodeManager;
    this.nodeAgentClient = nodeAgentClient;
    this.nodeAgentRpcPayload = nodeAgentRpcPayload;
    this.nodeManager = nodeManager;
    this.nodeUniverseManager = nodeUniverseManager;
    this.releaseManager = releaseManager;
  }

  /**
   * Runs {@code check} with the release installed on the node, passing it the install directory. An
   * install that already works is used as it is and kept: on a retried upgrade, the node's own
   * master or tserver may be running from it.
   */
  public void runWithSoftware(
      Universe universe, NodeDetails node, String ybSoftwareVersion, Consumer<String> check) {
    if (getCloudType(universe, node) == CloudType.local) {
      check.accept(
          StringUtils.removeEnd(localNodeManager.getVersionBinPath(ybSoftwareVersion), "/bin"));
      return;
    }
    String key = universe.getUniverseUUID() + "/" + node.nodeName;
    nodeLock.acquireLock(key);
    try {
      ReleaseContainer release = releaseManager.getReleaseByVersion(ybSoftwareVersion);
      if (release == null) {
        throw new RuntimeException("No release found for DB version " + ybSoftwareVersion);
      }
      String ybServerPackage =
          release.getFilePath(
              isKubernetes(universe, node)
                  ? getPodArchitecture(universe, node)
                  : universe.getUniverseDetails().arch);
      String parentDir =
          isKubernetes(universe, node)
              ? Util.getDataDirectoryPath(universe, node, config) + "/yw-data"
              : nodeUniverseManager.getYbHomeDir(node, universe) + "/yb-software";
      String packageName = ybServerPackage.substring(ybServerPackage.lastIndexOf('/') + 1);
      String packagePath = parentDir + "/" + packageName;
      String installDir = parentDir + "/" + packageName.replace(".tar.gz", "");

      if (isUsable(universe, node, installDir)) {
        log.info("Using DB version {} already on node {}", ybSoftwareVersion, node.nodeName);
        check.accept(installDir);
        return;
      }
      try {
        remove(universe, node, packagePath, installDir);
        if (isKubernetes(universe, node)) {
          downloadToPod(universe, node, release, ybServerPackage, packagePath, installDir);
        } else {
          downloadToNode(universe, node, ybSoftwareVersion);
        }
        check.accept(installDir);
      } finally {
        removeQuietly(universe, node, packagePath, installDir);
      }
    } finally {
      nodeLock.releaseLock(key);
    }
  }

  /**
   * Whether the release is on the node and complete enough to run, not a partial download. Throws
   * if the node can't tell: taking that as "not there" would let the caller delete an install that
   * is in use.
   */
  private boolean isUsable(Universe universe, NodeDetails node, String installDir) {
    String script =
        String.format(
            "if %s/bin/yb-tserver --version >/dev/null 2>&1; then echo %s; else echo %s; fi",
            installDir, USABLE, NOT_USABLE);
    String output =
        nodeUniverseManager
            .runCommand(
                NodeUniverseContext.of(
                    universe,
                    node,
                    ShellProcessContext.builder().logCmdOutput(true).timeoutSecs(60).build()),
                ImmutableList.of("bash", "-c", script),
                false /* use bash */)
            .processErrors("Could not look for DB software on node " + node.nodeName)
            .extractRunCommandOutput();
    if (!output.equals(USABLE) && !output.equals(NOT_USABLE)) {
      throw new RuntimeException(
          String.format(
              "Unexpected output looking for DB software on node %s: %s", node.nodeName, output));
    }
    return output.equals(USABLE);
  }

  private void remove(Universe universe, NodeDetails node, String packagePath, String installDir) {
    if (isKubernetes(universe, node)) {
      runInPod(universe, node, String.format("rm -rf %s %s;", packagePath, installDir));
      return;
    }
    nodeUniverseManager
        .runCommand(
            NodeUniverseContext.of(
                universe, node, ShellProcessContext.builder().logCmdOutput(true).build()),
            ImmutableList.of("rm", "-rf", packagePath, installDir))
        .processErrors();
  }

  // A leftover package only takes disk space, and the upgrade's own download replaces it. So a
  // failed cleanup neither fails the precheck nor hides the check's own error.
  private void removeQuietly(
      Universe universe, NodeDetails node, String packagePath, String installDir) {
    try {
      remove(universe, node, packagePath, installDir);
    } catch (RuntimeException e) {
      log.warn("Could not remove {} from node {} after the check", installDir, node.nodeName, e);
    }
  }

  private void downloadToNode(Universe universe, NodeDetails node, String ybSoftwareVersion) {
    AnsibleConfigureServers.Params params = getDownloadParams(universe, node, ybSoftwareVersion);
    if (NodeAgentClient.isCloudTypeSupported(getCloudType(universe, node))) {
      NodeAgent nodeAgent = nodeAgentClient.getAndUpgradeOrThrow(node.cloudInfo.private_ip);
      nodeAgentClient.runDownloadSoftware(
          nodeAgent,
          nodeAgentRpcPayload.setupDownloadSoftwareBits(universe, node, params, nodeAgent),
          NodeAgentRpcPayload.DEFAULT_CONFIGURE_USER);
    } else {
      nodeManager.nodeCommand(NodeCommandType.Configure, params).processErrors();
    }
  }

  private void downloadToPod(
      Universe universe,
      NodeDetails node,
      ReleaseContainer release,
      String ybServerPackage,
      String packagePath,
      String installDir) {
    if (release.isHttpDownload(ybServerPackage)) {
      runInPod(universe, node, "curl -o " + packagePath + " " + ybServerPackage);
    } else {
      kubernetesManagerFactory
          .getManager()
          .copyFileToPod(
              KubernetesUtil.getKubernetesConfigPerPod(universe, node),
              node.cloudInfo.kubernetesNamespace,
              node.cloudInfo.kubernetesPodName,
              TSERVER_CONTAINER,
              ybServerPackage,
              packagePath.substring(0, packagePath.lastIndexOf('/')));
    }
    runInPod(
        universe,
        node,
        String.format(
            "mkdir -p %s; tar -xvzf %s -C %s --strip-components=1",
            installDir, packagePath, installDir));
  }

  private Architecture getPodArchitecture(Universe universe, NodeDetails node) {
    return Architecture.valueOf(
        kubernetesManagerFactory
            .getManager()
            .executeCommandInPodContainer(
                KubernetesUtil.getKubernetesConfigPerPod(universe, node),
                node.cloudInfo.kubernetesNamespace,
                node.cloudInfo.kubernetesPodName,
                TSERVER_CONTAINER,
                ImmutableList.of("uname", "-m"))
            .trim());
  }

  private void runInPod(Universe universe, NodeDetails node, String command) {
    List<String> bashCommand = ImmutableList.of("/bin/bash", "-c", command);
    Map<String, String> podConfig = KubernetesUtil.getKubernetesConfigPerPod(universe, node);
    kubernetesManagerFactory
        .getManager()
        .executeCommandInPodContainer(
            podConfig,
            node.cloudInfo.kubernetesNamespace,
            node.cloudInfo.kubernetesPodName,
            TSERVER_CONTAINER,
            bashCommand);
  }

  private static CloudType getCloudType(Universe universe, NodeDetails node) {
    return universe
        .getUniverseDetails()
        .getClusterByUuid(node.placementUuid)
        .getProviderCloudType(node);
  }

  private static boolean isKubernetes(Universe universe, NodeDetails node) {
    return getCloudType(universe, node) == CloudType.kubernetes;
  }

  private static AnsibleConfigureServers.Params getDownloadParams(
      Universe universe, NodeDetails node, String ybSoftwareVersion) {
    AnsibleConfigureServers.Params params = new AnsibleConfigureServers.Params();
    UserIntent userIntent = universe.getCluster(node.placementUuid).userIntent;
    params.setUniverseUUID(universe.getUniverseUUID());
    params.deviceInfo = userIntent.evaluateDeviceInfoForNode(node);
    params.instanceType = node.cloudInfo.instance_type;
    params.nodeName = node.nodeName;
    params.azUuid = node.azUuid;
    params.placementUuid = node.placementUuid;
    params.type = UpgradeTaskType.Software;
    params.setProperty("processType", ServerType.TSERVER.toString());
    params.setProperty("taskSubType", UpgradeTaskSubType.Download.toString());
    params.ybSoftwareVersion = ybSoftwareVersion;
    params.setYbcSoftwareVersion(universe.getUniverseDetails().getYbcSoftwareVersion());
    if (!StringUtils.isEmpty(params.getYbcSoftwareVersion())) {
      params.setEnableYbc(true);
    }
    return params;
  }
}
