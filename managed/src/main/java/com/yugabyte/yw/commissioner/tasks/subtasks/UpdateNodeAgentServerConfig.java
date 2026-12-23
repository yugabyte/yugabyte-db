// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks.subtasks;

import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.commissioner.tasks.params.NodeTaskParams;
import com.yugabyte.yw.common.NodeAgentClient;
import com.yugabyte.yw.models.NodeAgent;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.NodeDetails;
import java.util.List;
import javax.inject.Inject;
import lombok.extern.slf4j.Slf4j;

/**
 * Sends the server settings that YBA owns, such as {@code yb.node_agent.server.tls_cipher_suites},
 * to the node agent on a node. The node agent saves them and applies them when it restarts, so this
 * runs before the node agent upgrade, which restarts it. Sending the same settings again changes
 * nothing, so the task can be retried. A node agent from before the settings has no RPC for them
 * and is skipped: it gets them from the next upgrade.
 */
@Slf4j
public class UpdateNodeAgentServerConfig extends NodeTaskBase {

  @Inject
  protected UpdateNodeAgentServerConfig(BaseTaskDependencies baseTaskDependencies) {
    super(baseTaskDependencies);
  }

  @Override
  protected NodeTaskParams taskParams() {
    return (NodeTaskParams) taskParams;
  }

  @Override
  public void run() {
    Universe universe = Universe.getOrBadRequest(taskParams().getUniverseUUID());
    NodeDetails node = universe.getNodeOrBadRequest(taskParams().nodeName);
    List<String> ciphers = NodeAgentClient.getAllowedTlsCiphers(confGetter);
    NodeAgent nodeAgent = nodeAgentClient.getAndUpgradeOrThrow(node.cloudInfo.private_ip);
    List<String> result = nodeAgentClient.updateServerConfig(nodeAgent, ciphers);
    log.info("Set TLS cipher suites on node agent {} to {}", nodeAgent, result);
  }
}
