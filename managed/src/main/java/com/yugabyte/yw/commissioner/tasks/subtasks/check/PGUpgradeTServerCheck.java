// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks.subtasks.check;

import com.fasterxml.jackson.databind.ObjectMapper;
import com.fasterxml.jackson.databind.SerializationFeature;
import com.fasterxml.jackson.databind.node.ObjectNode;
import com.google.common.collect.ImmutableList;
import com.google.inject.Inject;
import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.commissioner.tasks.params.ServerSubTaskParams;
import com.yugabyte.yw.commissioner.tasks.subtasks.ServerSubTaskBase;
import com.yugabyte.yw.common.KubernetesManagerFactory;
import com.yugabyte.yw.common.KubernetesUtil;
import com.yugabyte.yw.common.LocalNodeManager;
import com.yugabyte.yw.common.NodeUniverseContext;
import com.yugabyte.yw.common.ShellProcessContext;
import com.yugabyte.yw.common.ShellResponse;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.audit.AuditService;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.common.gflags.GFlagsUtil;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.NodeDetails;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.regex.Matcher;
import java.util.regex.Pattern;
import lombok.extern.slf4j.Slf4j;

@Slf4j
public class PGUpgradeTServerCheck extends ServerSubTaskBase {

  private final KubernetesManagerFactory kubernetesManagerFactory;
  private final LocalNodeManager localNodeManager;
  private final AuditService auditService;
  private final TemporarySoftwareInstaller temporarySoftwareInstaller;

  private static final String PG_UPGRADE_CHECK_LOG_FILE = "pg_upgrade_check.log";

  public static class Params extends ServerSubTaskParams {
    public String ybSoftwareVersion;
  }

  @Override
  protected Params taskParams() {
    return (Params) taskParams;
  }

  @Inject
  protected PGUpgradeTServerCheck(
      BaseTaskDependencies baseTaskDependencies,
      KubernetesManagerFactory kubernetesManagerFactory,
      LocalNodeManager localNodeManager,
      AuditService auditService,
      TemporarySoftwareInstaller temporarySoftwareInstaller) {
    super(baseTaskDependencies);
    this.kubernetesManagerFactory = kubernetesManagerFactory;
    this.localNodeManager = localNodeManager;
    this.auditService = auditService;
    this.temporarySoftwareInstaller = temporarySoftwareInstaller;
  }

  @Override
  public void run() {
    Universe universe = Universe.getOrBadRequest(taskParams().getUniverseUUID());
    boolean isK8sUniverse = Util.isKubernetesBasedUniverse(universe);
    boolean isDedicatedNodeUniverse =
        universe.getUniverseDetails().getPrimaryCluster().userIntent.dedicatedNodes;
    // For K8s and dedicated node universe, we can run the check on any node in the primary cluster.
    // For other universe types, we run the check on the master leader node as pg_catalog is present
    // on the master leader node.
    NodeDetails node =
        isK8sUniverse || isDedicatedNodeUniverse
            ? universe.getLiveTServersInPrimaryCluster().stream().findAny().get()
            : universe.getMasterLeaderNode();

    if (node == null && !isK8sUniverse && !isDedicatedNodeUniverse) {
      node = universe.getLiveTServersInPrimaryCluster().stream().findAny().get();
    }

    NodeDetails checkNode = node;
    temporarySoftwareInstaller.runWithSoftware(
        universe,
        checkNode,
        taskParams().ybSoftwareVersion,
        0 /* minPodFreeSpaceMb */,
        installDir -> {
          if (isK8sUniverse) {
            runCheckOnPod(universe, checkNode, installDir);
            return;
          }
          cleanUpCheckLog(universe, checkNode);
          try {
            runCheckOnNode(universe, checkNode, installDir);
          } finally {
            cleanUpCheckLog(universe, checkNode);
          }
        });
  }

  private void cleanUpCheckLog(Universe universe, NodeDetails node) {
    nodeUniverseManager
        .runCommand(
            NodeUniverseContext.of(
                universe, node, ShellProcessContext.builder().logCmdOutput(true).build()),
            ImmutableList.of(
                "rm",
                "-rf",
                nodeUniverseManager.getRemoteTmpDir(node, universe)
                    + "/"
                    + PG_UPGRADE_CHECK_LOG_FILE))
        .processErrors();
  }

  // Newest socket directory holding a live socket for this port; an empty stale dir never matches.
  static String getSocketDirExpression(String tmpDirectory, String port) {
    return String.format(
        "$(dirname \"$(ls -t %s/.yb.*:%s/.s.PGSQL.%s 2>/dev/null | head -1)\")",
        tmpDirectory, port, port);
  }

  private void runCheckOnPod(Universe universe, NodeDetails node, String installDir) {
    String tmpDirectory = nodeUniverseManager.getRemoteTmpDir(node, universe);
    Map<String, String> podConfig = KubernetesUtil.getKubernetesConfigPerPod(universe, node);
    String dataDirectory = Util.getDataDirectoryPath(universe, node, this.config);

    String namespace = node.cloudInfo.kubernetesNamespace;
    String podName = node.cloudInfo.kubernetesPodName;
    UniverseDefinitionTaskParams.Cluster primaryCluster =
        universe.getUniverseDetails().getPrimaryCluster();
    String pgUpgradeBinaryLocation = installDir + "/postgres/bin/pg_upgrade";
    String oldPort =
        primaryCluster.userIntent.enableConnectionPooling
            ? String.valueOf(node.internalYsqlServerRpcPort)
            : String.valueOf(node.ysqlServerRpcPort);
    String oldHost =
        primaryCluster.userIntent.enableYSQLAuth
            ? getSocketDirExpression(tmpDirectory, oldPort)
            : podName;

    String upgradeCheckCommand =
        String.format(
            "cd %s;  %s -d %s/pg_data --old-host %s --old-port %s --username yugabyte --check",
            dataDirectory, pgUpgradeBinaryLocation, dataDirectory, oldHost, oldPort);
    List<String> pgUpgradeCheckCommand = ImmutableList.of("/bin/bash", "-c", upgradeCheckCommand);
    kubernetesManagerFactory
        .getManager()
        .executeCommandInPodContainer(
            podConfig, namespace, podName, "yb-tserver", pgUpgradeCheckCommand);
  }

  private void runCheckOnNode(Universe universe, NodeDetails node, String installDir) {
    boolean localProviderTest =
        universe
            .getUniverseDetails()
            .getPrimaryCluster()
            .userIntent
            .providerType
            .equals(CloudType.local);
    List<String> command = new ArrayList<>();
    String customTmpDirectory = nodeUniverseManager.getRemoteTmpDir(node, universe);
    UniverseDefinitionTaskParams.Cluster primaryCluster =
        universe.getUniverseDetails().getPrimaryCluster();
    command.add(installDir + "/postgres/bin/pg_upgrade");
    command.add("-d");
    String pgDataDir = Util.getDataDirectoryPath(universe, node, config) + "/pg_data";
    if (localProviderTest) {
      pgDataDir =
          localNodeManager.getNodeFSRoot(
                  primaryCluster.userIntent, localNodeManager.getNodeInfo(node))
              + "/pg_data";
    }
    command.add(pgDataDir);
    String oldPort =
        primaryCluster.userIntent.enableConnectionPooling
            ? String.valueOf(node.internalYsqlServerRpcPort)
            : String.valueOf(node.ysqlServerRpcPort);
    command.add("--old-host");
    boolean authEnabled = GFlagsUtil.isYsqlAuthEnabled(universe, node);
    if (authEnabled) {
      command.add("'" + getSocketDirExpression(customTmpDirectory, oldPort) + "'");
    } else {
      command.add(node.cloudInfo.private_ip);
    }
    command.add("--old-port");
    command.add(oldPort);
    command.add("--username");
    command.add("\"yugabyte\"");
    command.add("--check");
    command.add(">");
    command.add(String.format("%s/%s", customTmpDirectory, PG_UPGRADE_CHECK_LOG_FILE));
    command.add("2>&1");

    ShellProcessContext context =
        ShellProcessContext.builder()
            .logCmdOutput(true)
            .timeoutSecs(
                confGetter.getConfForScope(universe, UniverseConfKeys.pgUpgradeCheckTimeoutSec))
            .build();

    log.info("Running PG15 upgrade check on node: {} with command: {}", node.nodeName, command);
    nodeUniverseManager.runCommand(NodeUniverseContext.of(universe, node, context), command);
    List<String> readLogsCommand = new ArrayList<>();
    readLogsCommand.add("cat");
    readLogsCommand.add(String.format("%s/%s", customTmpDirectory, PG_UPGRADE_CHECK_LOG_FILE));
    log.info(
        "Reading PG15 upgrade check logs on node: {} with command: {}", node.nodeName, command);
    ShellResponse readLogsResponse =
        nodeUniverseManager
            .runCommand(NodeUniverseContext.of(universe, node, context), readLogsCommand)
            .processErrors();
    ObjectNode output = parsePGUpgradeOutput(readLogsResponse.extractRunCommandOutput());
    log.info("PG upgrade check output on node: {} is: {}", node.nodeName, output);
    appendAuditDetails(output);
    if (output != null
        && output.has("overallStatus")
        && output.get("overallStatus").asText().equals("Failure, exiting")) {
      log.info("PG upgrade check failed on node: {} with error: {}", node.nodeName, output);
      throw new RuntimeException(
          "PG15 upgrade check failed on node: " + node.nodeName + "with error:" + output);
    } else {
      log.info("PG upgrade check passed on node: {}", node.nodeName);
    }
  }

  private void appendAuditDetails(ObjectNode output) {
    log.debug("Adding PG upgrade check output to the software upgrade task audit: {}", output);
    auditService.mergeAdditionalDetails(getUserTaskUUID(), output);
  }

  /***
   * Parses the output of the PG upgrade check command and returns a JSON representation.
   *
   * This method processes the output of the PG upgrade check command, extracting relevant
   * information such as the title, checks, and overall status. It organizes this information into
   *  a structured JSON format for easier consumption.
   *
   * example input:
   *    "Performing Consistency Checks on Old Live Server
   *      ------------------------------------------------
   *      Checking cluster versions                                   ok
   *      Checking attributes of the 'yugabyte' user                  ok
   *      Checking for all 3 system databases                         ok
   *      Checking database connection settings                       ok
   *      Checking for system-defined composite types in user tables  ok
   *      Checking for reg* data types in user tables                 fatal
   *
   *      In database: yugabyte
   *        public.tbl2.b
   *
   *      Your installation contains one of the reg* data types in user tables.
   *      These data types reference system OIDs that are not preserved by
   *      pg_upgrade, so this cluster cannot currently be upgraded.  You can
   *      drop the problem columns and restart the upgrade.
   *      A list of the problem columns is printed above and in the file:
   *          /mnt/d0/pg_data/pg_upgrade_output.d/20250416T195704.864/tables_using_reg.txt
   *
   *      Checking for removed "abstime" data type in user tables     ok
   *      Checking for removed "reltime" data type in user tables     ok
   *      Checking for removed "tinterval" data type in user tables   ok
   *      Checking for user-defined postfix operators                 ok
   *      Checking for incompatible polymorphic functions             ok
   *      Checking for invalid "sql_identifier" user columns          ok
   *      Checking installed extensions                               ok
   *
   *
   *      Failure, exiting"
   *
   */
  public static ObjectNode parsePGUpgradeOutput(String input) {
    Map<String, Object> result = new HashMap<>();
    String[] lines = input.split("\n");
    String title = lines[0].trim();
    result.put("title", title);

    List<Map<String, Object>> checks = new ArrayList<>();
    result.put("checks", checks);

    // Pattern to match check lines (name and status). This relies on pg_upgrade separating the
    // check name from its result by at least two spaces, which prep_status() in
    // src/postgres/src/bin/pg_upgrade/util.c guarantees even for names too long for the column.
    Pattern checkPattern = Pattern.compile("^(Checking.+?)\\s{2,}(\\w+)$");

    Map<String, Object> currentCheck = null;
    StringBuilder detailsBuilder = new StringBuilder();

    for (int i = 2; i < lines.length; i++) { // Skip title and separator line
      String line = lines[i].trim();

      if (line.isEmpty()) continue;

      // Check if this is the overall status (last line)
      if (i == lines.length - 1 && !line.matches("^Checking.+")) {
        result.put("overallStatus", line);
        continue;
      }

      // Try to match as a check line
      Matcher matcher = checkPattern.matcher(line);
      if (matcher.find()) {
        // If we have a previous check with details, add those details
        if (currentCheck != null && detailsBuilder.length() > 0) {
          currentCheck.put("details", detailsBuilder.toString().trim());
          detailsBuilder.setLength(0); // Clear the builder
        }

        // Create a new check
        currentCheck = new HashMap<>();
        currentCheck.put("name", matcher.group(1).trim());
        currentCheck.put("status", matcher.group(2).trim());
        currentCheck.put("details", null); // Default to null
        checks.add(currentCheck);
      } else if (currentCheck != null) {
        // This line is part of the details for the current check
        if (detailsBuilder.length() > 0) {
          detailsBuilder.append(" ");
        }
        detailsBuilder.append(line);
      }
    }

    // Handle any remaining details
    if (currentCheck != null && detailsBuilder.length() > 0) {
      currentCheck.put("details", detailsBuilder.toString().trim());
    }

    ObjectMapper mapper = new ObjectMapper();
    mapper.enable(SerializationFeature.INDENT_OUTPUT);
    return mapper.valueToTree(result);
  }
}
