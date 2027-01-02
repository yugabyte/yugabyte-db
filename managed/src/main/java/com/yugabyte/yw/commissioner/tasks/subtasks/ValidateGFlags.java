package com.yugabyte.yw.commissioner.tasks.subtasks;

import static com.yugabyte.yw.common.Util.isIpAddress;
import static play.mvc.Http.Status.BAD_REQUEST;
import static play.mvc.Http.Status.INTERNAL_SERVER_ERROR;

import com.google.common.net.HostAndPort;
import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.commissioner.tasks.UniverseDefinitionTaskBase;
import com.yugabyte.yw.common.NodeUniverseContext;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.RedactingService;
import com.yugabyte.yw.common.ShellProcessContext;
import com.yugabyte.yw.common.ShellResponse;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.gflags.GFlagDetails;
import com.yugabyte.yw.common.gflags.GFlagsUtil;
import com.yugabyte.yw.common.gflags.GFlagsValidation;
import com.yugabyte.yw.common.services.YBClientService;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.forms.UpgradeTaskParams;
import com.yugabyte.yw.forms.UpgradeTaskParams.UpgradeTaskType;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.CloudInfoInterface;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.provider.LocalCloudInfo;
import java.util.ArrayList;
import java.util.Collections;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.UUID;
import java.util.regex.Matcher;
import java.util.regex.Pattern;
import java.util.stream.Collectors;
import javax.inject.Inject;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.lang3.StringUtils;
import org.apache.commons.lang3.exception.ExceptionUtils;
import org.yb.client.YBClientApi;

@Slf4j
public class ValidateGFlags extends UniverseDefinitionTaskBase {

  // Start of a glog ERROR or FATAL line: severity letter, MMDD, then hh:mm:ss.uuuuuu (the same
  // prefix OtelCollectorConfigGenerator's glog parser matches). The DB's flag validators give their
  // reason on an ERROR line (e.g. "E0101 00:00:00.000000 12345 common_flags.cc:249] Invalid value
  // '11' for flag 'x': Must be at least 16") before gflags' own "ERROR: failed validation ..."
  // line, which names only the flag. The DB's own flag checks (preview flags, delayed validators)
  // abort with a FATAL ("F...") line.
  private static final Pattern GLOG_ERROR_OR_FATAL_LINE =
      Pattern.compile("^[EF]\\d{4} \\d{2}:\\d{2}:\\d{2}\\.\\d{6}");

  // Without node agent, run_node_action.py runs the binary over SSH and fails with a Python
  // traceback ending in ybops' "Remote command '<command>' failed with error code <N>: <stderr>"
  // (remote_shell.py), so the binary's first stderr line follows the whole command on one line.
  // N is the binary's exit code on the paramiko transport. With yb.security.ssh2_enabled, ssh.py
  // raises first, so N is 1 and the stderr starts with that exception's type.
  private static final Pattern REMOTE_COMMAND_FAILURE =
      Pattern.compile("Remote command '.*' failed with error code (-?\\d{1,9}): ", Pattern.DOTALL);

  private static final Pattern SSH2_STDERR_PREFIX =
      Pattern.compile("^(?:Custom exit code exception: )?Runtime error: ");

  // On Kubernetes, run_node_action.py runs the binary through kubectl exec (node_client_utils.py),
  // whose stderr (the binary's included) comes first, followed by a CalledProcessError traceback
  // ending in "Command '[<command>]' returned non-zero exit status <N>."
  private static final Pattern KUBECTL_EXEC_FAILURE =
      Pattern.compile(
          "Traceback \\(most recent call last\\):.*returned non-zero exit status (-?\\d{1,9})\\.",
          Pattern.DOTALL);

  private static final int MAX_BINARY_OUTPUT_IN_ERROR = 1000;

  private final YBClientService ybClientService;

  @Inject
  protected ValidateGFlags(
      BaseTaskDependencies baseTaskDependencies, YBClientService ybClientService) {
    super(baseTaskDependencies);
    this.ybClientService = ybClientService;
  }

  public static class Params extends UniverseDefinitionTaskParams {
    public List<UniverseDefinitionTaskParams.Cluster> newClusters;
    public String ybSoftwareVersion;
    public boolean useCLIBinary;
  }

  @Override
  protected Params taskParams() {
    return (Params) taskParams;
  }

  @Override
  public void run() {
    Universe universe = Universe.getOrBadRequest(taskParams().getUniverseUUID());
    List<UniverseDefinitionTaskParams.Cluster> clusters = universe.getUniverseDetails().clusters;

    if (clusters == null || clusters.isEmpty()) {
      log.info("No clusters found for validation, skipping validation");
      return;
    }

    GFlagsValidation.GFlagsValidationErrors gFlagsValidationErrors =
        new GFlagsValidation.GFlagsValidationErrors();

    // Get primary cluster's validator nodes (one master, one tserver)
    UniverseDefinitionTaskParams.Cluster primaryCluster =
        universe.getUniverseDetails().getPrimaryCluster();
    if (primaryCluster == null) {
      log.warn("No primary cluster found for validating gflags.");
      return;
    }
    List<NodeDetails> primaryNodes =
        universe.getNodes().stream()
            .filter(n -> n.placementUuid.equals(primaryCluster.uuid))
            .filter(n -> n.cloudInfo != null && n.cloudInfo.private_ip != null)
            .collect(Collectors.toList());
    if (primaryNodes.isEmpty()) {
      log.warn("No primary cluster nodes found for validating gflags.");
      return;
    }

    NodeDetails validatorMaster =
        primaryNodes.stream().filter(n -> n.isMaster).findFirst().orElse(null);

    NodeDetails validatorTserver = null;
    if (validatorMaster != null) {
      // Try to find tserver validator node in same AZ
      if (validatorMaster.azUuid != null) {
        validatorTserver =
            primaryNodes.stream()
                .filter(n -> n.isTserver && validatorMaster.azUuid.equals(n.azUuid))
                .findFirst()
                .orElse(null);
      }
      // Try to find tserver validator node in same region
      if (validatorTserver == null
          && validatorMaster.cloudInfo != null
          && validatorMaster.cloudInfo.region != null) {
        validatorTserver =
            primaryNodes.stream()
                .filter(
                    n ->
                        n.isTserver
                            && n.cloudInfo != null
                            && validatorMaster.cloudInfo.region.equals(n.cloudInfo.region))
                .findFirst()
                .orElse(null);
      }
    }
    // Fallback: Get any tserver validator node from primary cluster
    if (validatorTserver == null) {
      validatorTserver = primaryNodes.stream().filter(n -> n.isTserver).findFirst().orElse(null);
    }

    if (validatorMaster == null && validatorTserver == null) {
      throw new PlatformServiceException(
          INTERNAL_SERVER_ERROR, "Master or tserver node not found for dynamic gflag validation");
    }

    // Rejections and AZ failures are reported together after every cluster, so that an AZ that
    // can't be validated doesn't hide a flag another AZ or cluster rejected.
    List<String> clusterFailures = new ArrayList<>();
    for (UniverseDefinitionTaskParams.Cluster cluster : clusters) {
      List<NodeDetails> nodes =
          universe.getNodes().stream()
              .filter(n -> n.placementUuid.equals(cluster.uuid))
              .collect(Collectors.toList());

      if (nodes.isEmpty()) {
        log.debug("No nodes found for cluster {}, skipping validation", cluster.uuid);
        continue;
      }

      Map<UUID, List<NodeDetails>> nodesGroupedByAZs =
          nodes.stream().collect(Collectors.groupingBy(node -> node.azUuid));

      UniverseDefinitionTaskParams.Cluster newCluster = null;
      if (taskParams().newClusters != null) {
        newCluster =
            taskParams().newClusters.stream()
                .filter(c -> c.uuid.equals(cluster.uuid))
                .findFirst()
                .orElse(null);
      }
      String clusterFailure =
          validateClusterGFlags(
              cluster,
              newCluster,
              universe,
              nodesGroupedByAZs,
              validatorMaster,
              validatorTserver,
              gFlagsValidationErrors);
      if (clusterFailure != null) {
        clusterFailures.add(clusterFailure);
      }
    }
    List<String> errors = new ArrayList<>();
    boolean hasRejections =
        gFlagsValidationErrors.gFlagsValidationErrorsPerAZs.stream()
            .anyMatch(
                perAZ ->
                    !perAZ.masterGFlagsErrors.isEmpty() || !perAZ.tserverGFlagsErrors.isEmpty());
    if (hasRejections) {
      errors.add(String.format("GFlags validation failed %s", gFlagsValidationErrors.toString()));
    }
    errors.addAll(clusterFailures);
    if (!errors.isEmpty()) {
      onValidationFailure(hasRejections, String.join("; ", errors));
    }
  }

  /**
   * @param hasRejections true if the DB rejected the flags in some AZ, false if they could not be
   *     validated.
   */
  protected void onValidationFailure(boolean hasRejections, String errorMsg) {
    log.error(errorMsg);
    throw new PlatformServiceException(BAD_REQUEST, errorMsg);
  }

  /** Returns the cluster's AZ failures as one message, or null if every AZ was validated. */
  private String validateClusterGFlags(
      UniverseDefinitionTaskParams.Cluster cluster,
      UniverseDefinitionTaskParams.Cluster newCluster,
      Universe universe,
      Map<UUID, List<NodeDetails>> nodesGroupedByAZs,
      NodeDetails validatorMaster,
      NodeDetails validatorTserver,
      GFlagsValidation.GFlagsValidationErrors gFlagsValidationErrors) {

    // Load metadata once per server type for the whole cluster - it only depends on
    // ybSoftwareVersion and serverType, not on AZ or node, so there is no reason to
    // re-fetch it inside every per-AZ call to validateGFlagsWithYBServerBinary.
    Map<String, GFlagDetails> masterGflagMeta = Collections.emptyMap();
    Map<String, GFlagDetails> tserverGflagMeta = Collections.emptyMap();
    // We only needed GFlags metadata for CLI binary approach to check if flag is bool
    if (taskParams().useCLIBinary) {
      masterGflagMeta = loadGflagMeta(ServerType.MASTER);
      tserverGflagMeta = loadGflagMeta(ServerType.TSERVER);
    }

    List<String> azFailures = new ArrayList<>();

    for (Map.Entry<UUID, List<NodeDetails>> nodesMappedWithAZ : nodesGroupedByAZs.entrySet()) {
      UUID azUuid = nodesMappedWithAZ.getKey();
      List<NodeDetails> nodesInAZ = nodesMappedWithAZ.getValue();

      try {
        validateGFlagsForAZ(
            azUuid,
            nodesInAZ,
            cluster,
            newCluster,
            universe,
            validatorMaster,
            validatorTserver,
            gFlagsValidationErrors,
            masterGflagMeta,
            tserverGflagMeta);
        log.info("Completed gflags validation for AZ {}", azUuid);
      } catch (Exception e) {
        log.warn("Failed to validate gflags in AZ {} (going to next AZ)", azUuid, e);
        // Not every path below redacts its message (e.g. the RPC path and CSV parse errors), and
        // this one ends up in the persisted task error.
        azFailures.add(
            String.format(
                "AZ %s: %s",
                azUuid,
                RedactingService.redactSensitiveInfoInString(
                    e.getMessage(), taskParams().ybSoftwareVersion, gFlagsValidation)));
      }
    }

    if (!azFailures.isEmpty()) {
      return String.format(
          "Failed to validate gflags in one or more AZs in cluster %s: %s",
          cluster.uuid, String.join("; ", azFailures));
    }

    log.info(String.format("Completed gflags validation for all AZs in cluster %s", cluster.uuid));
    return null;
  }

  private void validateGFlagsForAZ(
      UUID azUuid,
      List<NodeDetails> nodesInAZ,
      UniverseDefinitionTaskParams.Cluster cluster,
      UniverseDefinitionTaskParams.Cluster newCluster,
      Universe universe,
      NodeDetails validatorMaster,
      NodeDetails validatorTserver,
      GFlagsValidation.GFlagsValidationErrors gFlagsValidationErrors,
      Map<String, GFlagDetails> masterGflagMeta,
      Map<String, GFlagDetails> tserverGflagMeta) {

    Map<String, String> masterGFlagsForAZ = new HashMap<>();
    Map<String, String> tserverGFlagsForAZ = new HashMap<>();
    GFlagsValidation.GFlagsValidationErrorsPerAZ gFlagsValidationErrorsPerAZ =
        new GFlagsValidation.GFlagsValidationErrorsPerAZ();
    gFlagsValidationErrorsPerAZ.azUuid = azUuid;
    gFlagsValidationErrorsPerAZ.clusterUuid = cluster.uuid;
    // Added before validating, so a rejection is kept when a later step in this AZ throws.
    gFlagsValidationErrors.gFlagsValidationErrorsPerAZs.add(gFlagsValidationErrorsPerAZ);
    Map<String, String> masterGFlagsValidationErrors =
        gFlagsValidationErrorsPerAZ.masterGFlagsErrors;
    Map<String, String> tserverGFlagsValidationErrors =
        gFlagsValidationErrorsPerAZ.tserverGFlagsErrors;

    // Used for building gflags
    NodeDetails masterNode =
        nodesInAZ.stream()
            .filter(node -> node.isMaster)
            .filter(node -> node.cloudInfo != null && node.cloudInfo.private_ip != null)
            .findFirst()
            .orElse(null);
    NodeDetails tserverNode =
        nodesInAZ.stream()
            .filter(node -> node.isTserver)
            .filter(node -> node.cloudInfo != null && node.cloudInfo.private_ip != null)
            .findFirst()
            .orElse(null);

    if (masterNode != null) {
      try {
        masterGFlagsForAZ =
            buildGFlagsForValidation(
                masterNode, cluster, newCluster, universe, ServerType.MASTER, azUuid);
      } catch (Exception e) {
        log.error(
            "Error in collecting master gflags from node {} in AZ {}",
            masterNode.nodeName,
            azUuid,
            e);
        throw new PlatformServiceException(
            BAD_REQUEST,
            String.format(
                "Failed to collect master gflags from node '%s' in AZ '%s': %s",
                masterNode.nodeName, azUuid, e.getMessage()));
      }
    }

    if (tserverNode != null) {
      try {
        tserverGFlagsForAZ =
            buildGFlagsForValidation(
                tserverNode, cluster, newCluster, universe, ServerType.TSERVER, azUuid);
      } catch (Exception e) {
        log.error(
            "Error in collecting tserver gflags from node {} in AZ {}",
            tserverNode.nodeName,
            azUuid,
            e);
        throw new PlatformServiceException(
            BAD_REQUEST,
            String.format(
                "Failed to collect tserver gflags from node '%s' in AZ '%s': %s",
                tserverNode.nodeName, azUuid, e.getMessage()));
      }
    }

    masterGFlagsForAZ = filterUndefokFlags(masterGFlagsForAZ);
    tserverGFlagsForAZ = filterUndefokFlags(tserverGFlagsForAZ);

    if (taskParams().useCLIBinary) {
      if (!masterGFlagsForAZ.isEmpty()) {
        masterGFlagsValidationErrors.putAll(
            validateGFlagsWithYBServerBinary(
                masterGFlagsForAZ, universe, ServerType.MASTER, masterNode, masterGflagMeta));
      }
      if (!tserverGFlagsForAZ.isEmpty()) {
        tserverGFlagsValidationErrors.putAll(
            validateGFlagsWithYBServerBinary(
                tserverGFlagsForAZ, universe, ServerType.TSERVER, tserverNode, tserverGflagMeta));
      }
    } else {
      if (!masterGFlagsForAZ.isEmpty()) {
        masterGFlagsValidationErrors.putAll(
            validateGFlagsWithYBClient(
                masterGFlagsForAZ, universe, ServerType.MASTER, validatorMaster));
        log.info(
            "Completed validation for all master gflags for AZ {}: {}",
            azUuid,
            masterGFlagsForAZ.keySet());
      }

      if (!tserverGFlagsForAZ.isEmpty()) {
        tserverGFlagsValidationErrors.putAll(
            validateGFlagsWithYBClient(
                tserverGFlagsForAZ, universe, ServerType.TSERVER, validatorTserver));
        log.info(
            "Completed validation for all tserver gflags for AZ {}: {}",
            azUuid,
            tserverGFlagsForAZ.keySet());
      }
    }

    if (masterGFlagsForAZ.isEmpty() && tserverGFlagsForAZ.isEmpty()) {
      log.warn("No gflags collected from any nodes in AZ {}", azUuid);
    }
  }

  private Map<String, String> buildGFlagsForValidation(
      NodeDetails node,
      UniverseDefinitionTaskParams.Cluster cluster,
      UniverseDefinitionTaskParams.Cluster newCluster,
      Universe universe,
      ServerType serverType,
      UUID azUuid) {

    UniverseDefinitionTaskParams.Cluster targetCluster = newCluster != null ? newCluster : cluster;
    UserIntent userIntent = targetCluster.userIntent;

    boolean useHostname =
        universe.getUniverseDetails().getPrimaryCluster().userIntent.useHostname
            || (node.cloudInfo != null
                && node.cloudInfo.private_ip != null
                && !isIpAddress(node.cloudInfo.private_ip));

    // GFlags set by platform
    Map<String, String> gflags =
        new HashMap<>(
            GFlagsUtil.getAllDefaultGFlags(
                getAnsibleConfigureServerParams(
                    node,
                    serverType,
                    UpgradeTaskType.GFlags,
                    UpgradeTaskParams.UpgradeTaskSubType.None),
                universe,
                userIntent,
                useHostname,
                confGetter));

    // GFlags set by user previously
    if (userIntent.specificGFlags == null) {
      Map<String, String> oldUserSetGFlags =
          GFlagsUtil.getGFlagsForNode(
              node, serverType, targetCluster, universe.getUniverseDetails().clusters);
      if (oldUserSetGFlags != null && !oldUserSetGFlags.isEmpty()) {
        gflags.putAll(oldUserSetGFlags);
      }
    }

    // GFlags to be set for this AZ
    if (userIntent.specificGFlags != null) {
      Map<String, String> newGFlagsForAZ = userIntent.specificGFlags.getGFlags(azUuid, serverType);
      if (newGFlagsForAZ != null && !newGFlagsForAZ.isEmpty()) {
        gflags.putAll(newGFlagsForAZ);
      }
    }

    try {
      nodeManager.processGFlags(
          config,
          universe,
          node,
          getAnsibleConfigureServerParams(
              node, serverType, UpgradeTaskType.GFlags, UpgradeTaskParams.UpgradeTaskSubType.None),
          gflags,
          useHostname);
    } catch (Exception e) {
      // At this point - already caught an exception, now checking if CSV related.
      if (e.getMessage() != null && e.getMessage().contains("CSV")) {
        List<String> csvGflags =
            gflags.keySet().stream()
                .filter(key -> key.endsWith("_csv"))
                .collect(Collectors.toList());

        if (!csvGflags.isEmpty()) {
          Map<String, String> redactedGFlags =
              RedactingService.redactGFlags(
                  gflags, taskParams().ybSoftwareVersion, gFlagsValidation);
          String csvGflagDetails =
              csvGflags.stream()
                  .map(key -> key + "='" + redactedGFlags.get(key) + "'")
                  .collect(Collectors.joining(", "));

          log.error(
              "Failed to process CSV gflag(s) for {} on node {} in AZ {}. CSV gflags: [{}]",
              serverType,
              node.nodeName,
              azUuid,
              csvGflagDetails,
              e);
          throw new PlatformServiceException(
              BAD_REQUEST,
              String.format(
                  "Failed to process CSV gflag(s) for %s on node '%s': %s. CSV gflag(s) present:"
                      + " [%s]. Please check for malformed CSV values (e.g., unclosed quotes,"
                      + " invalid format).",
                  serverType, node.nodeName, e.getMessage(), csvGflagDetails));
        }
      }
      log.error(
          "Failed to process gflags for {} on node {} in AZ {}",
          serverType,
          node.nodeName,
          azUuid,
          e);
      throw e;
    }

    log.info(
        "Combined gflags for server type {} on node {} in AZ {}: {}",
        serverType,
        node.nodeName,
        azUuid,
        RedactingService.redactGFlags(gflags, taskParams().ybSoftwareVersion, gFlagsValidation));

    return gflags;
  }

  /** Drops flags listed in undefok, as the running version may not know them. */
  protected Map<String, String> filterUndefokFlags(Map<String, String> gflags) {
    Set<String> undefokFlags = GFlagsUtil.extractUndefokFlags(gflags);

    if (undefokFlags.isEmpty()) {
      return gflags;
    }

    Map<String, String> filteredGFlags = new HashMap<>(gflags);
    for (String undefokFlag : undefokFlags) {
      if (filteredGFlags.containsKey(undefokFlag)) {
        filteredGFlags.remove(undefokFlag);
      }
    }

    return filteredGFlags;
  }

  private Map<String, GFlagDetails> loadGflagMeta(ServerType serverType) {
    Map<String, GFlagDetails> meta = new HashMap<>();
    try {
      for (GFlagDetails d :
          gFlagsValidation.extractGFlags(
              taskParams().ybSoftwareVersion, serverType.name(), false)) {
        meta.put(d.name, d);
      }
    } catch (Exception e) {
      log.error(
          "Got error while fetching gflags metadata {} {}: {}",
          serverType,
          taskParams().ybSoftwareVersion,
          e);
      throw new PlatformServiceException(
          INTERNAL_SERVER_ERROR,
          String.format(
              "Failed to fetch gflags metadata for %s %s: %s",
              serverType, taskParams().ybSoftwareVersion, e.getMessage()));
    }
    return meta;
  }

  private Map<String, String> validateGFlagsWithYBClient(
      Map<String, String> gflags, Universe universe, ServerType serverType, NodeDetails node) {
    try (YBClientApi client = ybClientService.getUniverseClient(universe)) {
      int rpcPort = serverType == ServerType.TSERVER ? node.tserverRpcPort : node.masterRpcPort;
      HostAndPort hp = HostAndPort.fromParts(node.cloudInfo.private_ip, rpcPort);
      log.info(
          "Validating {} gflags via RPC against {} ({}:{})",
          serverType,
          node.nodeName,
          node.cloudInfo.private_ip,
          rpcPort);
      return gFlagsValidation.validateGFlagsViaRpc(client, hp, gflags, serverType);
    } catch (Exception e) {
      log.error("Error in validating gflags with YBClient", e);
      throw new PlatformServiceException(
          BAD_REQUEST,
          String.format("Failed to validate gflags with YBClient: %s", e.getMessage()));
    }
  }

  protected Map<String, String> validateGFlagsWithYBServerBinary(
      Map<String, String> gflags,
      Universe universe,
      ServerType serverType,
      NodeDetails node,
      Map<String, GFlagDetails> gflagMeta) {
    Map<String, String> serverGFlagsValidationErrors = new HashMap<>();

    String cliPath = getYbServerBinaryPath(universe, serverType, node);

    ShellProcessContext shellContext =
        ShellProcessContext.builder()
            .logCmdOutput(false)
            .traceLogging(true)
            .timeoutSecs(120)
            .build();

    List<String> command = new ArrayList<>();
    command.add(cliPath);
    command.add("--version");

    for (Map.Entry<String, String> gflag : gflags.entrySet()) {
      appendGflagCliArg(command, gflag.getKey(), gflag.getValue(), gflagMeta.get(gflag.getKey()));
    }

    log.debug(
        "About to run command: {} using yb-server binary.",
        RedactingService.redactGFlagCommand(
            command, taskParams().ybSoftwareVersion, gFlagsValidation));

    ShellResponse response;
    try {
      // Not using bash since some gflag values may have complicated escaping needed for bash case
      response =
          nodeUniverseManager.runCommand(
              NodeUniverseContext.of(universe, node, shellContext), command, false /* use bash */);
    } catch (Exception e) {
      String fullExceptionString = ExceptionUtils.getStackTrace(e);
      String redactedFullException =
          RedactingService.redactSensitiveInfoInString(
              fullExceptionString, taskParams().ybSoftwareVersion, gFlagsValidation);

      log.warn(
          "Error while validating gflags on node {} using yb-server CLI:\n{}",
          node.nodeName,
          redactedFullException);
      throw new PlatformServiceException(
          INTERNAL_SERVER_ERROR,
          "Error validating flags on node '"
              + node.nodeName
              + "': "
              + RedactingService.redactSensitiveInfoInString(
                  e.getMessage(), taskParams().ybSoftwareVersion, gFlagsValidation));
    }
    if (response.code != 0) {
      String message = StringUtils.defaultString(response.message);
      String fullOutput =
          RedactingService.redactSensitiveInfoInString(
              message, taskParams().ybSoftwareVersion, gFlagsValidation);
      // Over SSH or kubectl, classify and report only the binary's stderr: the command around
      // it can run past the summary's length cap, and response.code is run_node_action.py's
      // exit code.
      String binaryOutput = null;
      int exitCode = response.code;
      Matcher remoteFailure = REMOTE_COMMAND_FAILURE.matcher(message);
      Matcher kubectlFailure = KUBECTL_EXEC_FAILURE.matcher(message);
      if (remoteFailure.find()) {
        exitCode = Integer.parseInt(remoteFailure.group(1));
        binaryOutput =
            SSH2_STDERR_PREFIX.matcher(message.substring(remoteFailure.end())).replaceFirst("");
      } else if (kubectlFailure.find()) {
        exitCode = Integer.parseInt(kubectlFailure.group(1));
        binaryOutput = message.substring(0, kubectlFailure.start());
      }
      String output =
          binaryOutput == null
              ? fullOutput
              : RedactingService.redactSensitiveInfoInString(
                  binaryOutput, taskParams().ybSoftwareVersion, gFlagsValidation);
      String summary = summarizeBinaryOutput(output);
      log.warn(
          "{} --version on node {} exited with code {}: {}\nFull output:\n{}",
          cliPath,
          node.nodeName,
          exitCode,
          summary,
          fullOutput);
      if (isFlagRejection(output)) {
        serverGFlagsValidationErrors.put(
            serverType.toString(),
            String.format("Invalid gflags detected on node '%s': %s", node.nodeName, summary));
      } else {
        throw new PlatformServiceException(
            INTERNAL_SERVER_ERROR,
            String.format(
                "Failed to run %s --version on node '%s' (exit code %d): %s",
                cliPath, node.nodeName, exitCode, summary));
      }
    }
    return serverGFlagsValidationErrors;
  }

  protected String getYbServerBinaryPath(
      Universe universe, ServerType serverType, NodeDetails node) {
    String binary = serverType == ServerType.MASTER ? "yb-master" : "yb-tserver";
    Provider provider = Util.getProviderForNode(node, universe);
    if (provider.getCloudCode() == CloudType.local) {
      LocalCloudInfo localCloudInfo = CloudInfoInterface.get(provider);
      return localCloudInfo.getYugabyteBinDir() + "/" + binary;
    }
    String processDir = serverType == ServerType.MASTER ? "/master" : "/tserver";
    return nodeUniverseManager.getYbHomeDir(node, universe) + processDir + "/bin/" + binary;
  }

  // gflags prints its errors at the start of a line ("ERROR: failed validation ..."). Anywhere
  // else, "ERROR" is a Python log level ("... ERROR: Failed to establish SSH connection") or part
  // of a flag value in a command line, not a rejection.
  private static boolean isDiagnosticLine(String line) {
    String trimmed = line.trim();
    return trimmed.startsWith("ERROR") || GLOG_ERROR_OR_FATAL_LINE.matcher(trimmed).find();
  }

  /** True if the yb-server binary ran and rejected the flags, as opposed to failing to run. */
  static boolean isFlagRejection(String output) {
    return StringUtils.isNotEmpty(output)
        && output.lines().anyMatch(ValidateGFlags::isDiagnosticLine);
  }

  /**
   * The binary's ERROR/FATAL lines, or the whole output if it has none, kept short enough for a
   * task error. The whole output is cut from the front: a script that failed before the binary ran,
   * such as run_node_action.py when SSH fails, gives its reason last.
   */
  static String summarizeBinaryOutput(String output) {
    String summary =
        StringUtils.defaultString(output)
            .lines()
            .map(String::trim)
            .filter(ValidateGFlags::isDiagnosticLine)
            .collect(Collectors.joining(" "));
    if (!summary.isEmpty()) {
      return StringUtils.abbreviate(summary, MAX_BINARY_OUTPUT_IN_ERROR);
    }
    summary = StringUtils.defaultIfEmpty(StringUtils.normalizeSpace(output), "(no output)");
    if (summary.length() <= MAX_BINARY_OUTPUT_IN_ERROR) {
      return summary;
    }
    return "..." + summary.substring(summary.length() - MAX_BINARY_OUTPUT_IN_ERROR + 3);
  }

  /**
   * Non-bool: {@code --name=value}. Bool: {@code --name} / {@code --noname} or else {@code
   * --name=value}.
   */
  static void appendGflagCliArg(
      List<String> command, String name, String value, GFlagDetails meta) {
    boolean isBool = meta != null && meta.type != null && "bool".equalsIgnoreCase(meta.type.trim());
    // All incoming flags (YBA-set and user-set) are merged upstream in buildGFlagsForValidation
    // and every entry reaches this point.
    if (!isBool) {
      command.add("--" + name + "=" + StringUtils.defaultString(value));
      return;
    }
    String v = StringUtils.trimToEmpty(value);
    if (v.isEmpty() || v.equalsIgnoreCase("false") || v.equals("0")) {
      command.add("--no" + name);
    } else if (v.equalsIgnoreCase("true") || v.equals("1")) {
      command.add("--" + name);
    } else {
      command.add("--" + name + "=" + v);
    }
  }
}
