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
import com.yugabyte.yw.forms.UniverseTaskParams;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.NodeDetails;
import java.util.Objects;
import java.util.concurrent.TimeUnit;
import javax.annotation.Nullable;
import javax.inject.Inject;
import lombok.extern.slf4j.Slf4j;
import org.yb.client.LeaderStepDownResponse;
import org.yb.client.YBClientApi;

@Slf4j
public class MasterLeaderStepdown extends UniverseTaskBase {

  private static final long WAIT_FOR_LEADER_STEPDOWN_TIMEOUT_MS = TimeUnit.MINUTES.toMillis(5);
  private static final long DELAY_BETWEEN_RETRIES = TimeUnit.SECONDS.toMillis(20);
  private static final long WAIT_FOR_MASTER_LEADER_TIMEOUT_MS = TimeUnit.MINUTES.toMillis(1);

  @Inject
  protected MasterLeaderStepdown(BaseTaskDependencies baseTaskDependencies) {
    super(baseTaskDependencies);
  }

  public static class Params extends UniverseTaskParams {
    // When set, step down only while the master on this node is the leader, and succeed once it is
    // not. When null, step down whichever master leads.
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
    // Get the master addresses.
    Universe universe = Universe.getOrBadRequest(taskParams().getUniverseUUID());
    String nodeName = taskParams().nodeName;

    try (YBClientApi client = ybService.getUniverseClient(universe)) {
      if (nodeName != null && !isMasterLeader(universe, client, nodeName)) {
        log.info("Master on {} is not the leader, no stepdown needed", nodeName);
        return;
      }
      String masterLeaderUUID = client.getLeaderMasterUUID();
      boolean result =
          doWithConstTimeout(
              DELAY_BETWEEN_RETRIES,
              WAIT_FOR_LEADER_STEPDOWN_TIMEOUT_MS,
              () -> {
                try {
                  // A retry may find that leadership has already moved off the node.
                  if (nodeName != null && !isMasterLeader(universe, client, nodeName)) {
                    return true;
                  }
                  LeaderStepDownResponse leaderStepDown = client.masterLeaderStepDown();
                  if (leaderStepDown.hasError()) {
                    log.error(
                        "Received {} message for leader stepdown", leaderStepDown.errorMessage());
                    return false;
                  }
                  client.waitForMasterLeader(WAIT_FOR_MASTER_LEADER_TIMEOUT_MS);
                  if (nodeName != null) {
                    return !isMasterLeader(universe, client, nodeName);
                  }
                  String newLeaderUUID = client.getLeaderMasterUUID();
                  return !Objects.equals(newLeaderUUID, masterLeaderUUID);
                } catch (Exception e) {
                  log.error("Received exception during stepdown", e);
                  return false;
                }
              });
      if (!result) {
        throw new PlatformServiceException(INTERNAL_SERVER_ERROR, "Failed to do leader stepdown");
      }
    } catch (Exception e) {
      Throwables.propagate(e);
    }
  }

  private static boolean isMasterLeader(Universe universe, YBClientApi client, String nodeName) {
    NodeDetails node = universe.getNode(nodeName);
    if (node == null || node.cloudInfo == null) {
      return false;
    }
    HostAndPort leader = client.getLeaderMasterHostAndPort();
    return leader != null && leader.getHost().equals(node.cloudInfo.private_ip);
  }
}
