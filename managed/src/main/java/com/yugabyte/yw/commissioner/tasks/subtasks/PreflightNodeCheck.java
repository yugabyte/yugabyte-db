// Copyright (c) YugabyteDB, Inc.
package com.yugabyte.yw.commissioner.tasks.subtasks;

import static play.mvc.Http.Status.BAD_REQUEST;

import com.fasterxml.jackson.databind.node.ObjectNode;
import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.commissioner.tasks.params.NodeTaskParams;
import com.yugabyte.yw.commissioner.tasks.payload.YNPConfigGenerator;
import com.yugabyte.yw.common.ConfigHelper;
import com.yugabyte.yw.common.NodeAgentManager;
import com.yugabyte.yw.common.NodeManager;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.ShellResponse;
import com.yugabyte.yw.common.YnpProviderUtil;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.ProviderConfKeys;
import com.yugabyte.yw.models.NodeAgent;
import com.yugabyte.yw.models.NodeInstance;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.NodeConfigValidator;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.nodeagent.YnpPreflightCheckInput;
import com.yugabyte.yw.nodeagent.YnpPreflightCheckOutput;
import java.nio.file.Path;
import java.nio.file.Paths;
import javax.annotation.Nullable;
import javax.inject.Inject;
import lombok.extern.slf4j.Slf4j;

@Slf4j
public class PreflightNodeCheck extends NodeTaskBase {

  private final NodeConfigValidator nodeConfigValidator;
  private final YNPConfigGenerator ynpConfigGenerator;
  private final NodeAgentManager nodeAgentManager;

  @Inject
  protected PreflightNodeCheck(
      BaseTaskDependencies baseTaskDependencies,
      NodeConfigValidator nodeConfigValidator,
      YNPConfigGenerator ynpConfigGenerator,
      NodeAgentManager nodeAgentManager) {
    super(baseTaskDependencies);
    this.nodeConfigValidator = nodeConfigValidator;
    this.ynpConfigGenerator = ynpConfigGenerator;
    this.nodeAgentManager = nodeAgentManager;
  }

  // Parameters for precheck task.
  public static class Params extends NodeTaskParams {}

  @Override
  protected Params taskParams() {
    return (Params) taskParams;
  }

  private void runLegacyPreflightChecks() {
    ShellResponse response =
        getNodeManager().nodeCommand(NodeManager.NodeCommandType.Precheck, taskParams());
    try {
      PrecheckNodeDetached.processPreflightResponse(
          nodeConfigValidator,
          taskParams().getProvider(),
          taskParams().nodeUuid,
          taskParams().getNodeName(),
          false,
          response);
    } catch (RuntimeException e) {
      log.error(
          "Failed preflight checks for node {}:\n{}", taskParams().nodeName, response.message);
      throw e;
    }
  }

  private void runYnpPreflightChecks(
      Provider provider, NodeInstance instance, NodeAgent nodeAgent, @Nullable Universe universe) {
    Path nodeAgentHome = Paths.get(nodeAgent.getHome());
    NodeDetails node = universe == null ? null : universe.getNode(taskParams().nodeName);
    YNPConfigGenerator.ConfigParams configParams =
        YNPConfigGenerator.ConfigParams.builder()
            .nodeAgentHome(nodeAgentHome)
            .provider(provider)
            .nodeInstance(instance)
            .nodeDetails(node)
            .universe(universe)
            .build();
    ObjectNode rootNode = ynpConfigGenerator.generateConfig(configParams);
    if (confGetter.getGlobalConf(GlobalConfKeys.enableYnpVersionCheck)) {
      Object ynpVersion =
          configHelper.getConfig(ConfigHelper.ConfigType.YugawareMetadata).get("ynp_version");
      if (ynpVersion != null) {
        ((ObjectNode) rootNode.get("extra"))
            .put("expected_ynp_version", ynpVersion.toString().trim());
      }
    }
    String customTmpDirectory =
        confGetter.getConfForScope(provider, ProviderConfKeys.remoteTmpDirectory);
    YnpPreflightCheckInput checkParams =
        YnpPreflightCheckInput.newBuilder()
            .setConfigJson(rootNode.toString())
            .setRemoteTmp(customTmpDirectory)
            .build();
    YnpPreflightCheckOutput checkOutput =
        nodeAgentClient.runYnpPreflightCheck(nodeAgent, checkParams, null /* custom user */);
    if (checkOutput.getExitCode() != 0) {
      String errMsg =
          YnpProviderUtil.ynpPreflightFailureMessage(
              taskParams().nodeName, checkOutput.getExitCode(), checkOutput.getOutput());
      log.error(errMsg);
      throw new PlatformServiceException(BAD_REQUEST, errMsg);
    }
    log.info("YNP preflight check for universe node {} ran successfully", taskParams().nodeName);
  }

  // A universe already serving exporter TLS would lose it, so it only takes user-level nodes. The
  // node's layout is not recorded here: the node is saved to the universe only after the prechecks,
  // and the scheme decision re-reads manually provisioned nodes anyway.
  private void checkNodeExporterSystemdLevel(NodeAgent nodeAgent) {
    if (taskParams().getUniverseUUID() == null || !getUniverse().isNodeExporterHttps()) {
      return;
    }
    if (nodeAgentClient.detectNodeExporterSystemdLevel(nodeAgent).orElse(null)
        != NodeDetails.NodeExporterSystemdLevel.USER) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          String.format(
              "Node %s does not run the user-level node_exporter unit, which this universe needs"
                  + " because it serves node_exporter over TLS. Re-run node-agent-provision.sh on"
                  + " the node.",
              taskParams().nodeName));
    }
  }

  @Override
  public void run() {
    log.info("Running preflight checks for node {}.", taskParams().nodeName);
    Provider provider = taskParams().getProvider();
    NodeInstance instance = NodeInstance.getOrBadRequest(taskParams().nodeUuid);
    if (provider.isManualOnprem()) {
      // Node agent must already be present and running for onprem manual (non-sudo).
      NodeAgent nodeAgent = nodeAgentClient.getAndUpgradeOrThrow(instance.getDetails().ip);
      checkNodeExporterSystemdLevel(nodeAgent);
      if (confGetter.getGlobalConf(GlobalConfKeys.disableYnpNodePreflightCheck)) {
        // Run preflight_checks.sh.
        runLegacyPreflightChecks();
      } else {
        // Run the new YNP preflight checks implemented in node-agent.
        runYnpPreflightChecks(provider, instance, nodeAgent, getUniverse());
      }
    } else {
      provider.checkProvisioningSshUser();
      // Purge node agent to avoid interference with preflight checks.
      NodeAgent.maybeGetByIp(instance.getDetails().ip).ifPresent(n -> nodeAgentManager.purge(n));
      // Sudo access is available, and YNP is not set up yet.
      runLegacyPreflightChecks();
    }
  }
}
