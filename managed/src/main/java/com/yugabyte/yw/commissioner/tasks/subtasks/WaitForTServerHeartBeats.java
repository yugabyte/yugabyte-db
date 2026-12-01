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

import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.commissioner.tasks.UniverseTaskBase;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.forms.UniverseTaskParams;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.NodeDetails;
import java.time.Duration;
import java.util.HashSet;
import java.util.Set;
import java.util.concurrent.CancellationException;
import java.util.stream.Collectors;
import javax.inject.Inject;
import lombok.extern.slf4j.Slf4j;
import org.yb.client.ListLiveTabletServersResponse;
import org.yb.client.YBClientApi;

// Waits for tservers to heartbeat to the master leader, so that the next tasks, like creating a
// table, do not lack tserver resources. Given node names, it waits until the master reports each of
// those tservers as live. Without them, it waits until the master has registered at least as many
// tservers as the universe has.
@Slf4j
public class WaitForTServerHeartBeats extends UniverseTaskBase {

  // Timeout when the tservers have not heartbeaten to the master leader.
  private static final long TIMEOUT_SERVER_WAIT_MS = 120000;

  // Time to wait (in millisec) during each iteration of check.
  private static final int WAIT_EACH_ATTEMPT_MS = 250;

  @Inject
  protected WaitForTServerHeartBeats(BaseTaskDependencies baseTaskDependencies) {
    super(baseTaskDependencies);
  }

  // Parameters for tserver heartbeat wait task.
  public static class Params extends UniverseTaskParams {
    // Names of the nodes whose tservers must be live; null compares the registered tserver count.
    public Set<String> nodeNames;
  }

  @Override
  protected Params taskParams() {
    return (Params) taskParams;
  }

  @Override
  public void run() {
    Universe universe = Universe.getOrBadRequest(taskParams().getUniverseUUID());
    if (taskParams().nodeNames == null) {
      waitForTserverCount(universe);
    } else {
      waitForLiveNodes(universe, taskParams().nodeNames);
    }
  }

  private void waitForTserverCount(Universe universe) {
    int numTservers = universe.getTServers().size();
    try (YBClientApi client = ybService.getUniverseClient(universe)) {
      log.info(
          "Running {}: masterAddresses={}, numTservers={}.",
          getName(),
          universe.getMasterAddresses(),
          numTservers);
      int numTries = 1;
      long start = System.currentTimeMillis();
      boolean timedOut = false;
      do {
        try {
          int currentNumTservers = client.listTabletServers().getTabletServersCount();

          log.info("{} tservers heartbeating to master leader.", currentNumTservers);

          if (currentNumTservers >= numTservers) {
            break;
          }

          log.info(
              "Waiting to make sure {} tservers are heartbeating to master leader; retrying "
                  + "after {}ms. Tried {} times.",
              numTservers,
              WAIT_EACH_ATTEMPT_MS,
              numTries);
        } catch (CancellationException e) {
          throw e;
        } catch (Exception e) {
          log.warn("{}: ignoring error '{}'.", getName(), e.getMessage());
        }
        timedOut = System.currentTimeMillis() >= start + TIMEOUT_SERVER_WAIT_MS;
        if (!timedOut) {
          waitFor(Duration.ofMillis(getSleepMultiplier() * WAIT_EACH_ATTEMPT_MS));
          numTries++;
        }
      } while (!timedOut);
      if (timedOut) {
        throw new RuntimeException(getName() + " timed out.");
      }
    } catch (RuntimeException e) {
      throw e;
    } catch (Exception e) {
      throw new RuntimeException(e);
    }
  }

  private void waitForLiveNodes(Universe universe, Set<String> nodeNames) {
    log.info(
        "Running {}: masterAddresses={}, nodes={}.",
        getName(),
        universe.getMasterAddresses(),
        nodeNames);
    if (nodeNames.isEmpty()) {
      return;
    }
    Set<String> missing = new HashSet<>(nodeNames);
    String lastError = null;
    int numTries = 1;
    long start = System.currentTimeMillis();
    try (YBClientApi client = ybService.getUniverseClient(universe)) {
      while (true) {
        try {
          ListLiveTabletServersResponse response = client.listLiveTabletServers();
          if (response.hasError()) {
            // An error response comes with an empty list.
            throw new RuntimeException(response.errorMessage());
          }
          Set<String> liveHosts =
              response.getTabletServers().stream()
                  .map(server -> server.getPrivateAddress().getHost())
                  .collect(Collectors.toSet());
          missing.removeIf(name -> isLive(universe.getNode(name), liveHosts));
          if (missing.isEmpty()) {
            return;
          }
          log.info(
              "Waiting for the tservers on {} to heartbeat to master leader; retrying after {}ms."
                  + " Tried {} times.",
              missing,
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
                  + " timed out waiting for the tservers on "
                  + missing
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

  // Matches from the node's side: a live host maps to every node with that IP, not only the first.
  private static boolean isLive(NodeDetails node, Set<String> liveHosts) {
    return node != null && Util.getNodeIps(node).stream().anyMatch(liveHosts::contains);
  }
}
