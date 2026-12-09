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
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.NodeDetails;
import java.time.Duration;
import java.util.Collection;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Objects;
import java.util.Set;
import java.util.TreeMap;
import java.util.concurrent.CancellationException;
import java.util.function.Function;
import java.util.stream.Collectors;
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
 * whose tserver cannot be removed keeps its registry entry, as before.
 */
@Slf4j
public class RemoveTabletServers extends UniverseTaskBase {

  // First builds whose master has the RemoveTabletServer RPC.
  public static final String MIN_VERSION_REMOVE_TSERVER_STABLE = "2025.1.0.0-b1";
  public static final String MIN_VERSION_REMOVE_TSERVER_PREVIEW = "2.25.0.0-b87";

  // Refusals that clear on their own without a heartbeat from the tserver. The master stops
  // treating it as live after tserver_unresponsive_timeout_ms (60 s by default). Masters that hold
  // xCluster-guarded leases release the lease after xcluster_guarded_lease_duration_ms (120 s by
  // default) plus twice the maximum clock skew.
  private static final String LIVE_REFUSAL = "because it is live";
  private static final List<String> RETRYABLE_REFUSALS =
      List.of(LIVE_REFUSAL, "xCluster-guarded information lease");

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
    Map<String, Set<String>> pendingIps = mapNodesToIps(universe);
    if (pendingIps.isEmpty()) {
      return;
    }
    Duration timeout =
        confGetter.getConfForScope(universe, UniverseConfKeys.ybEditRemoveDeadTserversTimeout);
    // Per node, the master's last refusal and the last failed call, for the give-up warning.
    Map<String, String> lastRefusals = new HashMap<>();
    Map<String, String> lastFailures = new HashMap<>();
    try (YBClientApi client = ybService.getUniverseClient(universe)) {
      boolean done =
          doWithConstTimeout(
              RETRY_INTERVAL.toMillis(),
              timeout.toMillis(),
              () -> {
                try {
                  List<ServerInfo> servers = client.listTabletServers().getTabletServersList();
                  pendingIps
                      .entrySet()
                      .removeIf(
                          e ->
                              tryRemove(
                                  client,
                                  e.getKey(),
                                  e.getValue(),
                                  servers,
                                  lastRefusals,
                                  lastFailures));
                } catch (CancellationException e) {
                  throw e;
                } catch (Exception e) {
                  pendingIps
                      .keySet()
                      .forEach(nodeName -> lastFailures.put(nodeName, e.getMessage()));
                  log.debug("Failed to list tservers on the master, retrying: {}", e.getMessage());
                }
                return pendingIps.isEmpty();
              });
      if (!done) {
        Map<String, String> liveErrors = new TreeMap<>();
        Map<String, String> deadErrors = new TreeMap<>();
        Map<String, String> unreachedErrors = new TreeMap<>();
        for (String nodeName : pendingIps.keySet()) {
          String refusal = lastRefusals.get(nodeName);
          if (refusal == null) {
            unreachedErrors.put(nodeName, Objects.toString(lastFailures.get(nodeName), ""));
          } else {
            (refusal.contains(LIVE_REFUSAL) ? liveErrors : deadErrors).put(nodeName, refusal);
          }
        }
        if (!liveErrors.isEmpty()) {
          log.warn(
              "Gave up removing the tservers of nodes {} from the master after {}; the master"
                  + " still sees a tserver on them as live, so its process may still be"
                  + " running. Last refusals: {}",
              liveErrors.keySet(),
              timeout,
              liveErrors);
        }
        if (!deadErrors.isEmpty()) {
          log.warn(
              "Gave up removing the tservers of nodes {} from the master after {}; they stay"
                  + " registered as dead. Last refusals: {}",
              deadErrors.keySet(),
              timeout,
              deadErrors);
        }
        if (!unreachedErrors.isEmpty()) {
          log.warn(
              "Gave up removing the tservers of nodes {} from the master after {}; every call"
                  + " for them failed, so their tservers may stay registered. Last errors: {}",
              unreachedErrors.keySet(),
              timeout,
              unreachedErrors);
        }
      }
    } catch (CancellationException e) {
      throw e;
    } catch (Exception e) {
      log.warn(
          "Failed to remove the tservers of nodes {} from the master: {}",
          pendingIps.keySet(),
          e.getMessage());
    }
  }

  /**
   * Maps each node to its IPs, skipping nodes without one, nodes whose provider cannot be read, and
   * on-prem nodes whose instance is DECOMMISSIONED: their servers may still run, so they stay
   * blacklisted and registered. An IP that another node of the universe also has is left out, so
   * that node's registry entry is never touched.
   */
  private Map<String, Set<String>> mapNodesToIps(Universe universe) {
    Set<String> removedNames =
        taskParams().nodes.stream().map(NodeDetails::getNodeName).collect(Collectors.toSet());
    Set<String> otherIps =
        universe.getNodes().stream()
            .filter(n -> !removedNames.contains(n.getNodeName()))
            .flatMap(n -> Util.getNodeIps(n).stream())
            .collect(Collectors.toSet());
    Function<NodeDetails, Provider> providerGetter = Util.getProviderGetter(universe);
    Map<String, Set<String>> nodeIps = new HashMap<>();
    for (NodeDetails node : taskParams().nodes) {
      try {
        if (ModifyBlackList.isDecommissionedOnPrem(providerGetter, node)) {
          log.info("Skipping node {}: its on-prem instance is decommissioned", node.getNodeName());
          continue;
        }
      } catch (Exception e) {
        // The node's cluster or provider can no longer be read.
        log.warn(
            "Skipping node {}: failed to read its provider; its tserver stays registered as dead:"
                + " {}",
            node.getNodeName(),
            e.getMessage());
        continue;
      }
      Set<String> ips = new HashSet<>(Util.getNodeIps(node));
      if (ips.removeIf(otherIps::contains)) {
        log.info(
            "Not removing tservers on node {}'s IPs that another node of the universe also has",
            node.getNodeName());
      }
      if (!ips.isEmpty()) {
        nodeIps.put(node.getNodeName(), ips);
      }
    }
    return nodeIps;
  }

  /**
   * Tries to remove every registry entry that registered one of the node's IPs, as a broadcast or
   * private RPC address. An IP reused from an earlier tserver can match more than one entry.
   * Returns true when the node is finished: each entry was removed, was already gone, or was
   * refused for a reason that does not clear with time (logged; the entry stays). Returns false
   * when the node needs another try: the master refused an entry for a reason that clears with
   * time, or the call failed.
   */
  private boolean tryRemove(
      YBClientApi client,
      String nodeName,
      Set<String> ips,
      List<ServerInfo> servers,
      Map<String, String> lastRefusals,
      Map<String, String> lastFailures) {
    Set<String> uuids =
        servers.stream()
            .filter(s -> s.getRegisteredHosts().stream().anyMatch(ips::contains))
            .map(ServerInfo::getUuid)
            .collect(Collectors.toSet());
    boolean done = true;
    for (String uuid : uuids) {
      String refusal;
      try {
        refusal = removeTabletServer(client, uuid);
      } catch (Exception e) {
        lastFailures.put(nodeName, e.getMessage());
        log.debug(
            "Failed to remove tserver {} of node {}, retrying: {}", uuid, nodeName, e.getMessage());
        done = false;
        continue;
      }
      if (refusal == null) {
        log.info("Removed tserver {} of node {} from the master", uuid, nodeName);
      } else if (RETRYABLE_REFUSALS.stream().anyMatch(refusal::contains)) {
        lastRefusals.put(nodeName, refusal);
        log.debug(
            "Master refused to remove tserver {} of node {} yet: {}", uuid, nodeName, refusal);
        done = false;
      } else {
        log.warn(
            "Master refused to remove tserver {} of node {}; it stays registered as dead: {}",
            uuid,
            nodeName,
            refusal);
      }
    }
    return done;
  }

  // Returns null when the tserver is removed or already gone, else the master's refusal.
  private String removeTabletServer(YBClientApi client, String uuid) throws Exception {
    try {
      client.removeTabletServer(uuid);
      return null;
    } catch (MasterErrorException e) {
      if (e.error == null) {
        throw e;
      }
      if (e.error.getCode() == MasterErrorPB.Code.TABLET_SERVER_NOT_FOUND) {
        return null;
      }
      return e.error.getStatus().getMessage();
    }
  }
}
