// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.backuprestore.ybc;

import com.google.common.annotations.VisibleForTesting;
import com.google.common.collect.ImmutableList;
import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.common.ShellProcessContext;
import com.yugabyte.yw.common.ShellResponse;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.NodeDetails;
import java.util.Arrays;
import java.util.Collections;
import java.util.List;
import java.util.stream.Collectors;
import org.apache.commons.lang3.StringUtils;

/**
 * Shell commands that find and stop yb-controller-server processes on a DB node, and checks of
 * their output.
 *
 * <p>A supervisor's stop reaches only the processes it owns: systemctl stop the unit's cgroup (node
 * agent stops every server that way, cron universes included), yb-server-ctl.sh stop the PID-file
 * process. A second copy, from the cron start race, a manual start or a stop that did not finish,
 * keeps running and shares the YBC port with the next start, so backup polls reach a process that
 * does not have the task. These commands look for every yb-controller-server of the node's YB user
 * instead.
 *
 * <p>Each command is {@code bash -c <script>}: node agent and ssh.py join argv with spaces and wrap
 * an element that contains a space in single quotes, so only the script may contain spaces, and it
 * must not contain single quotes.
 */
public final class YbcProcessHelper {

  /**
   * A yb-controller-server survived the kill-all, or more than one runs: a stray YBC, as opposed to
   * a command that could not run on the node.
   */
  public static class ExtraYbcProcessException extends RuntimeException {
    public ExtraYbcProcessException(String message) {
      super(message);
    }
  }

  /** Enough for kill-all (10 s TERM + 5 s KILL) and the single-process wait (60 s). */
  public static final long COMMAND_TIMEOUT_SECS = 120;

  @VisibleForTesting static final String STOPPED_MARKER = "YBC_STOPPED:";
  @VisibleForTesting static final String LEFT_MARKER = "YBC_LEFT:";
  @VisibleForTesting static final String PIDS_MARKER = "YBC_PIDS:";

  private static final String PGREP_YBC =
      "pgrep -u \"$(id -u)\" -f \"^([^ ]*/)?yb-controller-server( |$)\"";

  // Fails the command on a pgrep error, then defines ybc_pids, which prints this user's
  // yb-controller-server PIDs. pgrep exits 1 when nothing matches; a higher exit (no pgrep, bad
  // usage) must not read as "no YBC running". Matches on argv[0] so it finds a controller wherever
  // it was started from, and skips the --only_bind run of yb-bind_check.
  private static final String LIST_PIDS_FUNCTION =
      PGREP_YBC
          + " >/dev/null 2>&1; rc=$?; if [ $rc -gt 1 ]; then echo \"pgrep failed with exit $rc\";"
          + " exit $rc; fi; "
          + "ybc_pids() { for p in $("
          + PGREP_YBC
          + " 2>/dev/null); do if [ -r /proc/$p/cmdline ] && ! tr \"\\000\" \" \""
          + " < /proc/$p/cmdline | grep -q -- --only_bind; then echo $p; fi; done; }; ";

  private YbcProcessHelper() {}

  private static List<String> bashCommand(String script) {
    return ImmutableList.of("bash", "-c", script);
  }

  /**
   * False for a local-provider node: its runCommand runs on the YBA host, where one user runs every
   * node's yb-controller-server, and returns no command output.
   */
  public static boolean canRunOnNode(Universe universe, NodeDetails node) {
    Cluster cluster = universe.getCluster(node.placementUuid);
    return cluster == null || cluster.getProviderCloudType(node) != CloudType.local;
  }

  public static ShellProcessContext shellContext() {
    return ShellProcessContext.builder()
        .logCmdOutput(true)
        .traceLogging(true)
        .timeoutSecs(COMMAND_TIMEOUT_SECS)
        .build();
  }

  /**
   * Command that stops every yb-controller-server of the user: SIGTERM, up to 10 s, then SIGKILL
   * and up to 5 s. Run it only after the supervisor's own stop, when no YBC should be running. Like
   * that stop, it ends any backup task a YBC on the node was serving.
   *
   * <p>It first deletes yb-server-ctl.sh's controller PID file, as that script's own stop does. A
   * node with a yb-server-ctl.sh older than its systemd guard may have the {@code cron-check ||
   * start} crontab entry; once the PID file names a dead process, cron-check fails and the entry
   * starts a YBC next to systemd's. With no PID file, cron-check passes.
   */
  public static List<String> killAllCommand(String ybHomeDir) {
    if (ybHomeDir == null || StringUtils.containsAny(ybHomeDir, "'\"$`\\")) {
      throw new IllegalArgumentException("Unsupported yb home directory: " + ybHomeDir);
    }
    return bashCommand(
        LIST_PIDS_FUNCTION
            + "rm -f \""
            + ybHomeDir
            + "/controller/logs/yb-controller.pid\"; "
            + "P=$(ybc_pids | xargs); "
            + "if [ -n \"$P\" ]; then "
            + "kill -TERM $P 2>/dev/null; "
            + "for i in $(seq 1 10); do [ -z \"$(ybc_pids)\" ] && break; sleep 1; done; "
            + "L=$(ybc_pids | xargs); "
            + "if [ -n \"$L\" ]; then "
            + "kill -KILL $L 2>/dev/null; "
            + "for i in 1 2 3 4 5; do [ -z \"$(ybc_pids)\" ] && break; sleep 1; done; "
            + "fi; fi; "
            + "echo \""
            + STOPPED_MARKER
            + "$P\"; echo \""
            + LEFT_MARKER
            + "$(ybc_pids | xargs)\"");
  }

  /**
   * Command that waits up to 60 s for the yb-controller-server count to settle, then prints the
   * PIDs and, for diagnosis, their start times and command lines. With {@code exactlyOne} it waits
   * for exactly one process (just after a start); otherwise for at most one. The wait lets a
   * starting YBC come up, and lets a second one that lost the port bind give up and exit.
   */
  public static List<String> waitForSingleCommand(boolean exactlyOne) {
    String settled = exactlyOne ? "[ \"$N\" -eq 1 ]" : "[ \"$N\" -le 1 ]";
    return bashCommand(
        LIST_PIDS_FUNCTION
            + "for i in $(seq 1 12); do "
            + "P=$(ybc_pids | xargs); N=$(echo $P | wc -w); "
            + "if "
            + settled
            + "; then break; fi; sleep 5; done; "
            + "echo \""
            + PIDS_MARKER
            + "$P\"; "
            + "if [ -n \"$P\" ]; then ps -o pid=,lstart=,args= -p $(echo $P | tr \" \" \",\"); fi; "
            + "true");
  }

  /** Throws if any yb-controller-server is still running after {@link #killAllCommand}. */
  public static void checkKillAll(NodeDetails node, ShellResponse response) {
    String output =
        response
            .processErrors("Failed to stop yb-controller-server processes on " + node.nodeName)
            .extractRunCommandOutput();
    List<String> left = pidsAfter(output, LEFT_MARKER);
    if (!left.isEmpty()) {
      throw new ExtraYbcProcessException(
          String.format(
              "yb-controller-server is still running on node %s after SIGKILL (PIDs %s). Stop"
                  + " these processes on the node, then retry the task.",
              node.nodeName, String.join(", ", left)));
    }
  }

  /** Throws unless {@link #waitForSingleCommand(boolean)} found the expected process count. */
  public static void checkSingle(NodeDetails node, ShellResponse response, boolean exactlyOne) {
    String output =
        response
            .processErrors("Failed to list yb-controller-server processes on " + node.nodeName)
            .extractRunCommandOutput();
    List<String> pids = pidsAfter(output, PIDS_MARKER);
    if (exactlyOne ? pids.size() == 1 : pids.size() <= 1) {
      return;
    }
    String message =
        String.format(
            "Expected %s yb-controller-server on node %s, found %d. Processes:%n%s",
            exactlyOne ? "exactly one" : "at most one", node.nodeName, pids.size(), output);
    if (pids.size() > 1) {
      // A retried CreateBackup or RestoreBackup skips the YBC upgrade, and this check with it.
      throw new ExtraYbcProcessException(
          message
              + "\nStop the extra yb-controller-server processes on the node, then retry the"
              + " task.");
    }
    throw new RuntimeException(message);
  }

  @VisibleForTesting
  static List<String> pidsAfter(String output, String marker) {
    for (String line : output.split("\n")) {
      String trimmed = line.trim();
      if (trimmed.startsWith(marker)) {
        String pids = trimmed.substring(marker.length()).trim();
        if (StringUtils.isBlank(pids)) {
          return Collections.emptyList();
        }
        return Arrays.stream(pids.split("\\s+")).collect(Collectors.toList());
      }
    }
    throw new RuntimeException("No " + marker + " line in command output: " + output);
  }
}
