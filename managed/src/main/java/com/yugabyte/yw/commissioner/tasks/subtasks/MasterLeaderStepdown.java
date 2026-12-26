/*
 * Copyright 2021 YugabyteDB, Inc. and Contributors
 *
 * Licensed under the Polyform Free Trial License 1.0.0 (the "License"); you
 * may not use this file except in compliance with the License. You
 * may obtain a copy of the License at
 *
 * http://github.com/YugaByte/yugabyte-db/blob/master/licenses/POLYFORM-FREE-TRIAL-LICENSE-1.0.0.txt
 */

package com.yugabyte.yw.commissioner.tasks.subtasks;

import static play.mvc.Http.Status.INTERNAL_SERVER_ERROR;

import com.google.api.client.util.Throwables;
import com.google.common.net.HostAndPort;
import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.commissioner.tasks.UniverseTaskBase;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.forms.UniverseTaskParams;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.NodeDetails;
import java.util.Objects;
import java.util.concurrent.TimeUnit;
import java.util.function.Supplier;
import javax.annotation.Nullable;
import javax.inject.Inject;
import lombok.extern.slf4j.Slf4j;
import org.yb.client.LeaderStepDownResponse;
import org.yb.client.YBClientApi;

@Slf4j
public class MasterLeaderStepdown extends UniverseTaskBase {

  private static final long WAIT_FOR_LEADER_STEPDOWN_TIMEOUT_MS = TimeUnit.MINUTES.toMillis(5);
  private static final long FIND_LEADER_TIMEOUT_MS = TimeUnit.MINUTES.toMillis(1);
  private static final long DELAY_BETWEEN_RETRIES = TimeUnit.SECONDS.toMillis(20);
  private static final long WAIT_FOR_MASTER_LEADER_TIMEOUT_MS = TimeUnit.MINUTES.toMillis(1);

  @Inject
  protected MasterLeaderStepdown(BaseTaskDependencies baseTaskDependencies) {
    super(baseTaskDependencies);
  }

  public static class Params extends UniverseTaskParams {
    // When set, step down only while the master on this node is the leader, and succeed once it is
    // not, or when no leader can be found. When null, step down whichever master leads.
    @Nullable public String nodeName;
  }

  @Override
  protected Params taskParams() {
    return (Params) taskParams;
  }

  @Override
  public String toString() {
    return getName();
  }

  @Override
  public void run() {
    Universe universe = Universe.getOrBadRequest(taskParams().getUniverseUUID());
    String nodeName = taskParams().nodeName;

    try (YBClientApi client = ybService.getUniverseClient(universe)) {
      if (nodeName != null && !findLeader(client)) {
        // There is no leader to step down, and restarting the node may be what brings one back.
        log.warn("No master leader found, continuing without a stepdown for {}", nodeName);
        return;
      }
      Supplier<Boolean> attempt =
          nodeName == null ? stepDownLeader(client) : stepDownLeaderOn(client, universe, nodeName);
      if (!doWithConstTimeout(
          DELAY_BETWEEN_RETRIES, WAIT_FOR_LEADER_STEPDOWN_TIMEOUT_MS, attempt)) {
        throw new PlatformServiceException(
            INTERNAL_SERVER_ERROR,
            nodeName == null
                ? "Failed to do leader stepdown"
                : String.format(
                    "Failed to move master leadership off node %s. To continue without moving it,"
                        + " set the runtime config %s to false for this universe and retry this"
                        + " operation.",
                    nodeName, UniverseConfKeys.ybUpgradeStepDownMasterLeader.getKey()));
      }
    } catch (Exception e) {
      Throwables.propagate(e);
    }
  }

  /** Waits long enough for an election to finish. */
  private boolean findLeader(YBClientApi client) {
    return doWithConstTimeout(
        DELAY_BETWEEN_RETRIES,
        FIND_LEADER_TIMEOUT_MS,
        () -> {
          try {
            return client.getLeaderMasterHostAndPort() != null;
          } catch (Exception e) {
            log.error("Received exception while looking for the master leader", e);
            return false;
          }
        });
  }

  /** Steps down whichever master leads, until the leader changes. */
  private Supplier<Boolean> stepDownLeader(YBClientApi client) throws Exception {
    String masterLeaderUUID = client.getLeaderMasterUUID();
    return () -> {
      try {
        if (!stepDown(client)) {
          return false;
        }
        return !Objects.equals(client.getLeaderMasterUUID(), masterLeaderUUID);
      } catch (Exception e) {
        log.error("Received exception during stepdown", e);
        return false;
      }
    };
  }

  /** Steps down while the master on the node leads, until a leader is seen elsewhere. */
  private Supplier<Boolean> stepDownLeaderOn(
      YBClientApi client, Universe universe, String nodeName) {
    NodeDetails node = universe.getNode(nodeName);
    if (node == null) {
      // Unexpected: pods are recorded as universe nodes before a roll. Without the node there is no
      // address to compare the leader with.
      log.warn("Node {} is not in the universe, continuing without a stepdown", nodeName);
      return () -> true;
    }
    // A null IP would match no leader and silently skip the stepdown.
    String targetIp =
        Objects.requireNonNull(node.cloudInfo.private_ip, "No private IP for node " + nodeName);
    return () -> {
      try {
        HostAndPort leader = client.getLeaderMasterHostAndPort();
        if (leader == null) {
          // An unknown leader may still be the node's master, so wait for one.
          log.warn("No master leader found, retrying");
          return false;
        }
        // A retry may find that leadership has already moved off the node.
        if (!leader.getHost().equals(targetIp)) {
          log.info("Master on {} is not the leader, no stepdown needed", nodeName);
          return true;
        }
        if (!stepDown(client)) {
          return false;
        }
        leader = client.getLeaderMasterHostAndPort();
        return leader != null && !leader.getHost().equals(targetIp);
      } catch (Exception e) {
        log.error("Received exception during stepdown", e);
        return false;
      }
    };
  }

  private boolean stepDown(YBClientApi client) throws Exception {
    LeaderStepDownResponse leaderStepDown = client.masterLeaderStepDown();
    if (leaderStepDown.hasError()) {
      log.error("Received {} message for leader stepdown", leaderStepDown.errorMessage());
      return false;
    }
    client.waitForMasterLeader(WAIT_FOR_MASTER_LEADER_TIMEOUT_MS);
    return true;
  }
}
