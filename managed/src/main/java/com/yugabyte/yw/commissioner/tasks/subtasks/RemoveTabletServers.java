/*
 * Copyright 2026 YugabyteDB, Inc. and Contributors
 *
 * Licensed under the Polyform Free Trial License 1.0.0 (the "License"); you
 * may not use this file except in compliance with the License. You
 * may obtain a copy of the License at
 *
 *     https://github.com/YugaByte/yugabyte-db/blob/master/licenses/POLYFORM-FREE-TRIAL-LICENSE-1.0.0.txt
 */

package com.yugabyte.yw.commissioner.tasks.subtasks;

import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.commissioner.tasks.UniverseTaskBase;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.forms.UniverseTaskParams;
import com.yugabyte.yw.models.NodeInstance;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.NodeDetails;
import java.time.Duration;
import java.util.Collection;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.TreeMap;
import java.util.TreeSet;
import java.util.concurrent.CancellationException;
import javax.inject.Inject;
import lombok.extern.slf4j.Slf4j;
import org.yb.client.MasterErrorException;
import org.yb.client.YBClientApi;
import org.yb.master.MasterTypes.MasterErrorPB;
import org.yb.util.ServerInfo;

/**
 * Removes the tservers of nodes that are gone for good from the master's tserver registry. Without
 * this the master keeps a dead entry that every tserver keeps pinging. Runs before the nodes are
 * cleared from the server blacklist, which the master requires. It never fails the task: a node
 * whose tserver cannot be removed keeps its registry entry, as before. It logs instead of throwing
 * because even an ignoreErrors group fails the parent task once the other groups have run.
 */
@Slf4j
public class RemoveTabletServers extends UniverseTaskBase {

  // First builds whose master has the RemoveTabletServer RPC.
  private static final String MIN_VERSION_REMOVE_TSERVER_STABLE = "2025.1.0.0-b1";
  private static final String MIN_VERSION_REMOVE_TSERVER_PREVIEW = "2.25.0.0-b87";

  // Refusals that clear on their own without a heartbeat from the tserver. The master stops
  // treating it as live after tserver_unresponsive_timeout_ms (60 s by default). Masters that hold
  // xCluster-guarded leases release the lease after xcluster_guarded_lease_duration_ms (120 s by
  // default) plus twice the maximum clock skew.
  private static final List<String> RETRYABLE_REFUSALS =
      List.of("because it is live", "xCluster-guarded information lease");

  private static final Duration RETRY_INTERVAL = Duration.ofSeconds(5);

  @Inject
  protected RemoveTabletServers(BaseTaskDependencies baseTaskDependencies) {
    super(baseTaskDependencies);
  }

  public static class Params extends UniverseTaskParams {
    // The nodes whose tservers are gone for good.
    public Collection<NodeDetails> nodes;
  }

  @Override
  protected Params taskParams() {
    return (Params) taskParams;
  }

  public static boolean isSupported(String ybSoftwareVersion) {
    return Util.compareYBVersions(
            ybSoftwareVersion,
            MIN_VERSION_REMOVE_TSERVER_STABLE,
            MIN_VERSION_REMOVE_TSERVER_PREVIEW,
            true)
        >= 0;
  }

  @Override
  public void run() {
    Universe universe = getUniverse();
    Map<String, Set<String>> pendingIps = mapNodesToIps();
    if (pendingIps.isEmpty()) {
      return;
    }
    Duration timeout =
        confGetter.getConfForScope(universe, UniverseConfKeys.ybEditRemoveDeadTserversTimeout);
    // Per node, the last refusal or failed call, for the give-up warning.
    Map<String, String> lastError = new HashMap<>();
    // Node -> the UUID of its registry entry, filled by the first successful listing.
    Map<String, String> pendingUuids = new HashMap<>();
    try (YBClientApi client = ybService.getUniverseClient(universe)) {
      boolean done =
          doWithConstTimeout(
              RETRY_INTERVAL.toMillis(),
              timeout.toMillis(),
              () -> {
                if (!pendingIps.isEmpty()) {
                  // The master lists at most one entry per address. Matched once: a tserver that
                  // registers later on a node's address is a new tserver, not the node's.
                  try {
                    List<ServerInfo> servers = client.listTabletServers().getTabletServersList();
                    pendingIps.forEach(
                        (nodeName, ips) ->
                            servers.stream()
                                .filter(s -> Util.isTServerOnIps(s, ips))
                                .findFirst()
                                .ifPresent(s -> pendingUuids.put(nodeName, s.getUuid())));
                    pendingIps.clear();
                  } catch (Exception e) {
                    pendingIps.keySet().forEach(n -> lastError.put(n, "failed: " + e.getMessage()));
                    log.debug(
                        "Failed to list tservers on the master, retrying: {}", e.getMessage());
                    return false;
                  }
                }
                pendingUuids
                    .entrySet()
                    .removeIf(e -> tryRemove(client, e.getKey(), e.getValue(), lastError));
                return pendingUuids.isEmpty();
              });
      if (!done) {
        Map<String, String> pendingErrors = new TreeMap<>();
        pendingNodes(pendingIps, pendingUuids)
            .forEach(n -> pendingErrors.put(n, lastError.getOrDefault(n, "")));
        log.warn(
            "Gave up removing the tservers of nodes {} from the master after {}: {}",
            pendingErrors.keySet(),
            timeout,
            pendingErrors);
      }
    } catch (CancellationException e) {
      throw e;
    } catch (Exception e) {
      log.warn(
          "Master client failed while removing dead tservers; nodes still pending: {}",
          pendingNodes(pendingIps, pendingUuids),
          e);
    }
  }

  private static Set<String> pendingNodes(
      Map<String, Set<String>> pendingIps, Map<String, String> pendingUuids) {
    Set<String> nodes = new TreeSet<>(pendingIps.keySet());
    nodes.addAll(pendingUuids.keySet());
    return nodes;
  }

  /**
   * Maps each node to its IPs, skipping nodes without one and on-prem nodes whose instance is
   * DECOMMISSIONED: their servers may still run, so they stay blacklisted and registered.
   */
  private Map<String, Set<String>> mapNodesToIps() {
    Map<String, Set<String>> nodeIps = new HashMap<>();
    for (NodeDetails node : taskParams().nodes) {
      Set<String> ips = Util.getNodeIps(node);
      if (ips.isEmpty()) {
        continue;
      }
      if (isDecommissioned(node)) {
        log.info("Skipping node {}: its on-prem instance is decommissioned", node.getNodeName());
        continue;
      }
      nodeIps.put(node.getNodeName(), ips);
    }
    return nodeIps;
  }

  // Only on-prem nodes have a NodeInstance; older cloud nodes have no node UUID.
  private static boolean isDecommissioned(NodeDetails node) {
    return node.nodeUuid != null
        && NodeInstance.maybeGet(node.nodeUuid)
            .map(i -> i.getState() == NodeInstance.State.DECOMMISSIONED)
            .orElse(false);
  }

  /**
   * Tries to remove the node's registry entry. Returns true when the node is finished: its entry
   * was removed, was already gone, or was refused for a reason that does not clear with time
   * (logged; the entry stays). Returns false when the node needs another try: the master refused
   * the entry for a reason that clears with time, or the call failed.
   */
  private boolean tryRemove(
      YBClientApi client, String nodeName, String uuid, Map<String, String> lastError) {
    try {
      client.removeTabletServer(uuid);
    } catch (MasterErrorException e) {
      if (e.error.getCode() == MasterErrorPB.Code.TABLET_SERVER_NOT_FOUND) {
        log.info("Tserver {} of node {} is already gone from the master", uuid, nodeName);
        return true;
      }
      String refusal = e.error.getStatus().getMessage();
      if (RETRYABLE_REFUSALS.stream().anyMatch(refusal::contains)) {
        lastError.put(nodeName, "refused: " + refusal);
        log.debug(
            "Master refused to remove tserver {} of node {} yet: {}", uuid, nodeName, refusal);
        return false;
      }
      log.warn(
          "Master refused to remove tserver {} of node {}; it stays registered as dead: {}",
          uuid,
          nodeName,
          refusal);
      return true;
    } catch (Exception e) {
      lastError.put(nodeName, "failed: " + e.getMessage());
      log.debug(
          "Failed to remove tserver {} of node {}, retrying: {}", uuid, nodeName, e.getMessage());
      return false;
    }
    log.info("Removed tserver {} of node {} from the master", uuid, nodeName);
    return true;
  }
}
