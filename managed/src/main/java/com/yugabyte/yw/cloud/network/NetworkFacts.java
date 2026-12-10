// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.cloud.network;

import java.util.List;
import javax.annotation.Nullable;

/**
 * What a provider network check needs to know about the provider's subnets, read from the cloud by
 * a {@link NetworkFactsCollector}.
 *
 * @param subnets the provider's subnets, each once per field that names it
 * @param warnings checks the collector couldn't do, e.g. because a cloud call failed
 * @param firewallIncomplete whether the cloud has firewall settings that the rules leave out (a GCP
 *     network firewall policy), so that a port found closed is only a warning
 */
public record NetworkFacts(
    List<SubnetFact> subnets, List<String> warnings, boolean firewallIncomplete) {

  /**
   * A subnet of the provider.
   *
   * @param field path of the spec field that names the subnet
   * @param id the subnet's ID or name in the cloud
   * @param cidr the subnet's IPv4 CIDR, or null when unknown
   * @param ruleSets the inbound rules that apply to the provider's nodes in the subnet. Traffic
   *     must pass each set, as with an Azure subnet NSG and the nodes' NSG.
   * @param hostRoute whether the YBA host and the subnet have a route to each other, or null when
   *     the YBA host's address is unknown
   * @param overlapOnly whether only the CIDR overlap check applies, as to the subnet of the nodes'
   *     secondary network interface, which the database traffic doesn't use
   */
  public record SubnetFact(
      String field,
      String id,
      @Nullable Ipv4Cidr cidr,
      List<RuleSet> ruleSets,
      @Nullable HostRoute hostRoute,
      boolean overlapOnly) {}

  /**
   * The inbound rules of a security group (or several AWS security groups, whose rules add up), of
   * the firewall rules of a GCP network that apply to the nodes, or of an Azure network security
   * group.
   *
   * @param field path of the spec field that names the rules' group, e.g. the security groups
   * @param name the group's name for messages
   */
  public record RuleSet(String field, String name, List<IngressRule> rules) {}

  /** How the YBA host reaches a subnet. */
  public enum Reach {
    ROUTED,
    NOT_ROUTED,
    UNKNOWN
  }

  /**
   * @param reach whether there is a route
   * @param inVnet whether the YBA host is in the subnet's Azure VNet or a network peered with it,
   *     which the VirtualNetwork service tag covers
   * @param detail why, for messages
   */
  public record HostRoute(Reach reach, boolean inVnet, String detail) {}
}
