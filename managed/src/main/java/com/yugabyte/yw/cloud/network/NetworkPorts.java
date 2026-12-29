// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.cloud.network;

import com.google.common.collect.ImmutableMap;
import java.util.Map;

/**
 * The ports a provider's universes use. The nodes reach each other on the database ports, and YBA
 * reaches the nodes on SSH, the node agent and the RPC ports.
 */
public record NetworkPorts(
    int ssh, int nodeAgent, int masterRpc, int tserverRpc, int ysql, int ycql) {

  public static final NetworkPorts DEFAULTS = new NetworkPorts(22, 9070, 7100, 9100, 5433, 9042);

  /** Ports that the nodes must be able to reach on each other, by their v2 spec name. */
  public Map<String, Integer> betweenNodes() {
    return ImmutableMap.of(
        "master_rpc", masterRpc, "tserver_rpc", tserverRpc, "ysql", ysql, "ycql", ycql);
  }

  /** Ports that YBA must be able to reach on the nodes, by their v2 spec name. */
  public Map<String, Integer> fromYba() {
    return ImmutableMap.of(
        "ssh", ssh, "node_agent", nodeAgent, "master_rpc", masterRpc, "tserver_rpc", tserverRpc);
  }
}
