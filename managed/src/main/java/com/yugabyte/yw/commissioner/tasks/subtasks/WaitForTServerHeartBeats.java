/*
 * Copyright 2019 YugabyteDB, Inc. and Contributors
 *
 * Licensed under the Polyform Free Trial License 1.0.0 (the "License"); you
 * may not use this file except in compliance with the License. You
 * may obtain a copy of the License at
 *
 *     https://github.com/YugaByte/yugabyte-db/blob/master/licenses/POLYFORM-FREE-TRIAL-LICENSE-1.0.0.txt
 */

package com.yugabyte.yw.commissioner.tasks.subtasks;

import com.yugabyte.yw.commissioner.AbstractTaskBase;
import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.forms.UniverseTaskParams;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.NodeDetails;
import java.time.Duration;
import java.util.Set;
import java.util.concurrent.CancellationException;
import java.util.stream.Collectors;
import javax.inject.Inject;
import lombok.extern.slf4j.Slf4j;
import org.yb.client.ListTabletServersResponse;
import org.yb.client.YBClientApi;

// Waits until the master leader has a registry entry for every tserver of the universe, matched by
// the node's IPs against any address the entry registered (broadcast or private RPC), so that the
// next tasks, like creating a table, do not lack tserver resources. With
// yb.task.wait_for_tservers_by_address or yb.task.verify_cluster_state off, it waits only until the
// registry holds as many entries as the universe has tservers, dead entries included.
// An entry counts whether or not it is live, so a tserver that is down does not fail the wait.
// Known limits:
// - An earlier tserver's dead entry at the same IP satisfies the wait before the new tserver
//   registers, for example after Remove node and Add node on the same node.
// - A tserver none of whose registered addresses is an address YBA has for the node never matches.
// - After a master leader change on a DB without a persisted tserver registry, a tserver that is
//   down has an entry only if a tablet's Raft config still lists it, so the wait can fail.
@Slf4j
public class WaitForTServerHeartBeats extends AbstractTaskBase {

  // Timeout when the tservers have not heartbeaten to the master leader.
  private static final long TIMEOUT_SERVER_WAIT_MS = 120000;

  // Time to wait (in millisec) during each iteration of check.
  private static final int WAIT_EACH_ATTEMPT_MS = 250;

  @Inject
  protected WaitForTServerHeartBeats(BaseTaskDependencies baseTaskDependencies) {
    super(baseTaskDependencies);
  }

  // Parameters for tserver heartbeat wait task.
  public static class Params extends UniverseTaskParams {}

  @Override
  protected Params taskParams() {
    return (Params) taskParams;
  }

  @Override
  public String getName() {
    return super.getName() + "(" + taskParams().getUniverseUUID() + ")";
  }

  @Override
  public void run() {
    Universe universe = Universe.getOrBadRequest(taskParams().getUniverseUUID());
    Set<String> missing =
        universe.getTServers().stream().map(NodeDetails::getNodeName).collect(Collectors.toSet());
    log.info(
        "Running {}: masterAddresses={}, nodes={}.",
        getName(),
        universe.getMasterAddresses(),
        missing);
    if (missing.isEmpty()) {
      return;
    }
    // A universe that skips the cluster state check may have tserver addresses that differ from
    // its node IPs, so it keeps the count check.
    boolean byAddress =
        confGetter.getConfForScope(universe, UniverseConfKeys.waitForTserversByAddress)
            && confGetter.getConfForScope(universe, UniverseConfKeys.verifyClusterStateBeforeTask);
    int numTservers = missing.size();
    int numEntries = -1;
    String lastError = null;
    int numTries = 1;
    long start = System.currentTimeMillis();
    try (YBClientApi client = ybService.getUniverseClient(universe)) {
      while (true) {
        try {
          ListTabletServersResponse response = client.listTabletServers();
          lastError = null;
          if (byAddress) {
            Set<String> registeredHosts =
                response.getTabletServersList().stream()
                    .flatMap(server -> server.getRegisteredHosts().stream())
                    .collect(Collectors.toSet());
            missing.removeIf(name -> isRegistered(universe.getNode(name), registeredHosts));
          } else {
            numEntries = response.getTabletServersCount();
            if (numEntries >= numTservers) {
              missing.clear();
            }
          }
          if (missing.isEmpty()) {
            return;
          }
          log.info(
              "Waiting for {}; retrying after {}ms. Tried {} times.",
              describeWait(byAddress, missing, numTservers, numEntries),
              WAIT_EACH_ATTEMPT_MS,
              numTries);
        } catch (CancellationException e) {
          throw e;
        } catch (Exception e) {
          lastError = e.getMessage();
          log.warn("{}: ignoring error '{}'.", getName(), e.getMessage());
        }
        if (System.currentTimeMillis() >= start + TIMEOUT_SERVER_WAIT_MS) {
          throw new RuntimeException(
              getName()
                  + " timed out waiting for "
                  + describeWait(byAddress, missing, numTservers, numEntries)
                  + (lastError == null ? "" : "; last error: " + lastError));
        }
        waitFor(Duration.ofMillis(getSleepMultiplier() * WAIT_EACH_ATTEMPT_MS));
        numTries++;
      }
    } catch (RuntimeException e) {
      throw e;
    } catch (Exception e) {
      throw new RuntimeException(e);
    }
  }

  private static String describeWait(
      boolean byAddress, Set<String> missing, int numTservers, int numEntries) {
    if (byAddress) {
      return "the tservers on " + missing + " to register with the master leader";
    }
    return String.format(
        "%d tserver registry entries on the master leader (it has %s)",
        numTservers, numEntries < 0 ? "not answered" : String.valueOf(numEntries));
  }

  // Matches from the node's side: a host maps to every node with that IP, not only the first.
  private static boolean isRegistered(NodeDetails node, Set<String> registeredHosts) {
    return node != null && Util.getNodeIps(node).stream().anyMatch(registeredHosts::contains);
  }
}
