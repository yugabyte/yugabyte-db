// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.cloud.network;

import java.util.List;
import java.util.Set;

/**
 * An inbound rule of a security group, firewall or network security group, reduced to what the
 * provider network checks need. Rules are evaluated by priority, lowest number first; the first
 * rule that matches decides (AWS security group rules only allow, and have priority 0).
 *
 * @param priority evaluation order, lowest first
 * @param allow whether the rule allows (true) or denies the traffic
 * @param tcp whether the rule applies to TCP (its protocol is TCP or all protocols)
 * @param ports the TCP port ranges the rule applies to, inclusive; empty for all ports
 * @param sources the source CIDR blocks the rule applies to
 * @param sourceTokens the sources other than CIDR blocks, see {@link Source}
 * @param description the rule's name, for messages
 */
public record IngressRule(
    int priority,
    boolean allow,
    boolean tcp,
    List<PortRange> ports,
    List<Ipv4Cidr> sources,
    Set<Source> sourceTokens,
    String description) {

  /** Sources that are not CIDR blocks. */
  public enum Source {
    /** Every address, e.g. 0.0.0.0/0, * or Any. */
    ANY,
    /** The provider's nodes: a security group or network tag that the nodes carry. */
    NODES,
    /** The Azure VirtualNetwork service tag: the VNet and the networks peered with it. */
    VNET,
    /** A source YBA can't resolve, such as another security group or a service account. */
    UNRESOLVED
  }

  /** An inclusive range of ports. */
  public record PortRange(int from, int to) {
    public boolean contains(int port) {
      return from <= port && port <= to;
    }

    public static PortRange of(int port) {
      return new PortRange(port, port);
    }
  }

  public boolean appliesToPort(int port) {
    return tcp && (ports.isEmpty() || ports.stream().anyMatch(r -> r.contains(port)));
  }
}
