// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.cloud.network;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertTrue;

import com.yugabyte.yw.cloud.network.IngressRule.PortRange;
import com.yugabyte.yw.cloud.network.IngressRule.Source;
import com.yugabyte.yw.cloud.network.NetworkFacts.HostRoute;
import com.yugabyte.yw.cloud.network.NetworkFacts.Reach;
import com.yugabyte.yw.cloud.network.NetworkFacts.RuleSet;
import com.yugabyte.yw.cloud.network.NetworkFacts.SubnetFact;
import com.yugabyte.yw.cloud.network.ProviderNetworkChecker.TrafficSource;
import com.yugabyte.yw.cloud.network.ProviderNetworkChecker.Verdict;
import com.yugabyte.yw.cloud.network.ProviderNetworkFinding.Check;
import java.util.ArrayList;
import java.util.EnumSet;
import java.util.List;
import java.util.Set;
import org.junit.Test;

public class ProviderNetworkCheckerTest {

  private static final Ipv4Cidr HOST = cidr("10.9.0.5");
  private static final HostRoute ROUTED = new HostRoute(Reach.ROUTED, false, "local");

  private static Ipv4Cidr cidr(String value) {
    return Ipv4Cidr.parse(value).get();
  }

  private static IngressRule allow(List<PortRange> ports, String... sources) {
    return rule(0, true, ports, Set.of(), sources);
  }

  private static IngressRule rule(
      int priority, boolean allow, List<PortRange> ports, Set<Source> tokens, String... sources) {
    List<Ipv4Cidr> cidrs = new ArrayList<>();
    for (String s : sources) {
      cidrs.add(cidr(s));
    }
    Set<Source> t = tokens.isEmpty() ? EnumSet.noneOf(Source.class) : EnumSet.copyOf(tokens);
    return new IngressRule(priority, allow, true, ports, cidrs, t, "rule");
  }

  private static RuleSet rules(IngressRule... rules) {
    return new RuleSet(
        "network.regions[0].security_group_ids", "Security groups sg-1", List.of(rules));
  }

  private static SubnetFact subnet(
      String field, String id, String cidr, RuleSet rules, HostRoute route) {
    return new SubnetFact(field, id, cidr(cidr), List.of(rules), route, false);
  }

  /** Rules that let everything in from the VPC and the YBA host. */
  private static RuleSet openRules() {
    return rules(allow(List.of(), "10.0.0.0/16", "10.9.0.0/16"));
  }

  private static List<ProviderNetworkFinding> check(
      List<SubnetFact> subnets, Ipv4Cidr host, List<String> warnings) {
    return ProviderNetworkChecker.check(
        new NetworkFacts(subnets, List.of(), false), NetworkPorts.DEFAULTS, host, warnings);
  }

  @Test
  public void cidrMath() {
    assertTrue(cidr("10.0.0.0/16").contains(cidr("10.0.3.0/24")));
    assertFalse(cidr("10.0.3.0/24").contains(cidr("10.0.0.0/16")));
    assertTrue(cidr("10.0.0.0/16").overlaps(cidr("10.0.3.0/24")));
    assertFalse(cidr("10.0.0.0/24").overlaps(cidr("10.0.1.0/24")));
    assertTrue(Ipv4Cidr.ANY.contains(cidr("192.168.1.1")));
    assertEquals("10.0.0.0/16", cidr("10.0.5.6/16").toString());
    assertTrue(Ipv4Cidr.parse("2600:1f14::/56").isEmpty());
    assertTrue(Ipv4Cidr.parse("300.0.0.0/8").isEmpty());
    assertTrue(Ipv4Cidr.parse("10.0.0.0/33").isEmpty());
  }

  @Test
  public void openNetworkPasses() {
    List<String> warnings = new ArrayList<>();
    List<ProviderNetworkFinding> findings =
        check(
            List.of(
                subnet(
                    "network.regions[0].zones[0].subnet_id",
                    "subnet-a",
                    "10.0.1.0/24",
                    openRules(),
                    ROUTED),
                subnet(
                    "network.regions[0].zones[1].subnet_id",
                    "subnet-b",
                    "10.0.2.0/24",
                    openRules(),
                    ROUTED)),
            HOST,
            warnings);
    assertEquals(List.of(), findings);
    assertEquals(List.of(), warnings);
  }

  @Test
  public void overlappingSubnetsAreReported() {
    List<ProviderNetworkFinding> findings =
        check(
            List.of(
                subnet(
                    "network.regions[0].zones[0].subnet_id",
                    "subnet-a",
                    "10.0.0.0/16",
                    openRules(),
                    ROUTED),
                subnet(
                    "network.regions[1].zones[0].subnet_id",
                    "subnet-b",
                    "10.0.2.0/24",
                    openRules(),
                    ROUTED),
                // The same subnet named twice, as the zones of a GCP region, doesn't overlap
                // itself.
                subnet(
                    "network.regions[1].zones[1].subnet_id",
                    "subnet-b",
                    "10.0.2.0/24",
                    openRules(),
                    ROUTED)),
            HOST,
            new ArrayList<>());
    assertEquals(1, findings.size());
    assertEquals(Check.CIDR_OVERLAP, findings.get(0).check());
    assertEquals("network.regions[1].zones[0].subnet_id", findings.get(0).field());
    assertTrue(findings.get(0).message(), findings.get(0).message().contains("subnet-a"));
  }

  @Test
  public void secondarySubnetIsCheckedOnlyForOverlap() {
    SubnetFact secondary =
        new SubnetFact(
            "network.regions[0].zones[0].secondary_subnet_id",
            "subnet-s",
            cidr("10.0.1.128/25"),
            List.of(),
            null,
            true);
    List<String> warnings = new ArrayList<>();
    List<ProviderNetworkFinding> findings =
        check(
            List.of(
                subnet(
                    "network.regions[0].zones[0].subnet_id",
                    "subnet-a",
                    "10.0.1.0/24",
                    openRules(),
                    ROUTED),
                secondary),
            HOST,
            warnings);
    assertEquals(1, findings.size());
    assertEquals(Check.CIDR_OVERLAP, findings.get(0).check());
    assertEquals(List.of(), warnings);
  }

  @Test
  public void closedDatabasePortIsReportedOnTheSecurityGroups() {
    // SSH and the node agent from the YBA host, but only the RPC ports between the nodes.
    RuleSet rules =
        rules(
            allow(
                List.of(PortRange.of(22), PortRange.of(9070), new PortRange(7100, 9100)),
                "10.9.0.5/32"),
            allow(List.of(new PortRange(7100, 7100), new PortRange(9100, 9100)), "10.0.0.0/16"));
    List<ProviderNetworkFinding> findings =
        check(
            List.of(
                subnet(
                    "network.regions[0].zones[0].subnet_id",
                    "subnet-a",
                    "10.0.1.0/24",
                    rules,
                    ROUTED)),
            HOST,
            new ArrayList<>());
    assertEquals(2, findings.size());
    for (ProviderNetworkFinding finding : findings) {
      assertEquals(Check.PORT, finding.check());
      assertEquals("network.regions[0].security_group_ids", finding.field());
    }
    assertTrue(findings.get(0).message(), findings.get(0).message().contains("5433 (ysql)"));
    assertTrue(findings.get(1).message(), findings.get(1).message().contains("9042 (ycql)"));
  }

  @Test
  public void nodeTokenCoversNodeTrafficButNotTheHost() {
    RuleSet rules = rules(rule(0, true, List.of(), Set.of(Source.NODES)));
    List<ProviderNetworkFinding> findings =
        check(
            List.of(
                subnet(
                    "network.regions[0].zones[0].subnet_id",
                    "subnet-a",
                    "10.0.1.0/24",
                    rules,
                    ROUTED)),
            HOST,
            new ArrayList<>());
    assertEquals(1, findings.size());
    assertEquals(Check.YBA_CONNECTION, findings.get(0).check());
    assertTrue(findings.get(0).message(), findings.get(0).message().contains("22 (ssh)"));
    assertTrue(findings.get(0).message(), findings.get(0).message().contains("9070 (node_agent)"));
  }

  private static SubnetFact inNetwork(
      String field, String id, String cidr, RuleSet rules, String network, String... peers) {
    return new SubnetFact(
        field, id, cidr(cidr), List.of(rules), ROUTED, false, network, Set.of(peers), false);
  }

  /** An Azure subnet whose VNet may reach other VNets through a gateway or user-defined routes. */
  private static SubnetFact behindGateway(String field, String id, String cidr, RuleSet rules) {
    return new SubnetFact(field, id, cidr(cidr), List.of(rules), ROUTED, false, id, Set.of(), true);
  }

  @Test
  public void nodeTokenCoversOnlyTheNodesOfTheSameNetwork() {
    // AWS: each region's security group references only itself.
    RuleSet nodes = rules(rule(0, true, List.of(), Set.of(Source.NODES)));
    List<ProviderNetworkFinding> findings =
        check(
            List.of(
                inNetwork(
                    "network.regions[0].zones[0].subnet_id",
                    "subnet-a",
                    "10.0.1.0/24",
                    nodes,
                    "vpc-1"),
                inNetwork(
                    "network.regions[0].zones[1].subnet_id",
                    "subnet-b",
                    "10.0.2.0/24",
                    nodes,
                    "vpc-1")),
            null,
            new ArrayList<>());
    assertEquals(List.of(), findings);

    findings =
        check(
            List.of(
                inNetwork(
                    "network.regions[0].zones[0].subnet_id",
                    "subnet-a",
                    "10.0.1.0/24",
                    nodes,
                    "vpc-1"),
                inNetwork(
                    "network.regions[1].zones[0].subnet_id",
                    "subnet-c",
                    "10.1.1.0/24",
                    nodes,
                    "vpc-2")),
            null,
            new ArrayList<>());
    assertFalse(findings.isEmpty());
    assertTrue(findings.stream().allMatch(f -> f.check() == Check.PORT));
    assertTrue(
        findings.get(0).message(),
        findings
            .get(0)
            .message()
            .contains("from subnet subnet-c (10.1.1.0/24) to subnet subnet-a"));
  }

  @Test
  public void vnetTokenCoversOnlyTheVnetAndItsPeers() {
    RuleSet vnet = rules(rule(65000, true, List.of(), Set.of(Source.VNET)));
    List<ProviderNetworkFinding> findings =
        check(
            List.of(
                inNetwork(
                    "network.regions[0].zones[0].subnet",
                    "east/default",
                    "10.0.1.0/24",
                    vnet,
                    "east"),
                inNetwork(
                    "network.regions[1].zones[0].subnet",
                    "west/default",
                    "10.1.1.0/24",
                    vnet,
                    "west")),
            null,
            new ArrayList<>());
    assertFalse(findings.isEmpty());

    findings =
        check(
            List.of(
                inNetwork(
                    "network.regions[0].zones[0].subnet",
                    "east/default",
                    "10.0.1.0/24",
                    vnet,
                    "east",
                    "west"),
                inNetwork(
                    "network.regions[1].zones[0].subnet",
                    "west/default",
                    "10.1.1.0/24",
                    vnet,
                    "west",
                    "east")),
            null,
            new ArrayList<>());
    assertEquals(List.of(), findings);
  }

  @Test
  public void vnetRuleIsUnknownForVnetsJoinedByAGateway() {
    // The default rules of an NSG, in two VNets that aren't peered.
    RuleSet defaults =
        rules(
            rule(65000, true, List.of(), Set.of(Source.VNET)),
            rule(65500, false, List.of(), Set.of(Source.ANY)));
    // Spokes of a hub: the VirtualNetwork tag may cover the other VNet.
    List<String> warnings = new ArrayList<>();
    List<ProviderNetworkFinding> findings =
        check(
            List.of(
                behindGateway(
                    "network.regions[0].zones[0].subnet", "east", "10.0.1.0/24", defaults),
                behindGateway(
                    "network.regions[1].zones[0].subnet", "west", "10.1.1.0/24", defaults)),
            null,
            warnings);
    assertEquals(List.of(), findings);
    assertTrue(
        warnings.toString(), warnings.stream().anyMatch(w -> w.contains("from subnet west")));

    // Without a gateway or user-defined routes, the default rules deny the other VNet.
    findings =
        check(
            List.of(
                inNetwork(
                    "network.regions[0].zones[0].subnet",
                    "east/default",
                    "10.0.1.0/24",
                    defaults,
                    "east"),
                inNetwork(
                    "network.regions[1].zones[0].subnet",
                    "west/default",
                    "10.1.1.0/24",
                    defaults,
                    "west")),
            null,
            new ArrayList<>());
    assertFalse(findings.isEmpty());
    assertTrue(findings.stream().allMatch(f -> f.check() == Check.PORT));
  }

  @Test
  public void subnetsOfTheSameNameInTwoRegionsAreBothChecked() {
    // GCP: an auto mode network has a "default" subnet in each region.
    List<ProviderNetworkFinding> findings =
        ProviderNetworkChecker.checkOverlaps(
            List.of(
                subnet(
                    "network.regions[0].subnet",
                    "us-west1/default",
                    "10.138.0.0/20",
                    openRules(),
                    ROUTED),
                subnet(
                    "network.regions[1].subnet",
                    "us-east1/default",
                    "10.138.8.0/21",
                    openRules(),
                    ROUTED)));
    assertEquals(1, findings.size());
    assertEquals("network.regions[1].subnet", findings.get(0).field());
  }

  @Test
  public void hostInTheNodesNetworkMayCarryTheirGroup() {
    // The YBA host is in the nodes' VPC, and may carry the nodes' security group.
    RuleSet rules = rules(rule(0, true, List.of(), Set.of(Source.NODES)));
    List<String> warnings = new ArrayList<>();
    List<ProviderNetworkFinding> findings =
        check(
            List.of(
                subnet(
                    "network.regions[0].zones[0].subnet_id",
                    "subnet-a",
                    "10.0.1.0/24",
                    rules,
                    new HostRoute(Reach.ROUTED, false, "local", true))),
            HOST,
            warnings);
    assertEquals(List.of(), findings);
    assertTrue(warnings.toString(), warnings.stream().anyMatch(w -> w.contains("22 (ssh)")));
  }

  @Test
  public void unknownAzureHostRouteMakesTheVnetRuleUnknown() {
    // The default rules of an NSG: whether the VirtualNetwork tag covers the host is unknown.
    RuleSet rules =
        rules(
            rule(65000, true, List.of(), Set.of(Source.VNET)),
            rule(65500, false, List.of(), Set.of(Source.ANY)));
    List<String> warnings = new ArrayList<>();
    List<ProviderNetworkFinding> findings =
        check(
            List.of(
                subnet(
                    "network.regions[0].zones[0].subnet",
                    "db/default",
                    "10.0.1.0/24",
                    rules,
                    new HostRoute(Reach.UNKNOWN, false, "the VNet has a gateway subnet"))),
            HOST,
            warnings);
    assertEquals(List.of(), findings);
    assertTrue(warnings.toString(), warnings.stream().anyMatch(w -> w.contains("9070")));

    // Outside the VNet and its peers, with no other path: the default rules deny the host.
    findings =
        check(
            List.of(
                subnet(
                    "network.regions[0].zones[0].subnet",
                    "db/default",
                    "10.0.1.0/24",
                    rules,
                    new HostRoute(Reach.NOT_ROUTED, false, "not in VNet db"))),
            HOST,
            new ArrayList<>());
    assertTrue(findings.stream().anyMatch(f -> f.message().contains("9070 (node_agent)")));
  }

  @Test
  public void hostWithoutRouteIsReportedOnTheSubnet() {
    HostRoute notRouted = new HostRoute(Reach.NOT_ROUTED, false, "route table rtb-1 has no route");
    List<ProviderNetworkFinding> findings =
        check(
            List.of(
                subnet(
                    "network.regions[0].zones[0].subnet_id",
                    "subnet-a",
                    "10.0.1.0/24",
                    openRules(),
                    notRouted)),
            HOST,
            new ArrayList<>());
    assertEquals(1, findings.size());
    assertEquals(Check.YBA_CONNECTION, findings.get(0).check());
    assertEquals("network.regions[0].zones[0].subnet_id", findings.get(0).field());
  }

  @Test
  public void unknownHostSkipsTheHostChecks() {
    RuleSet nodesOnly = rules(allow(List.of(), "10.0.0.0/16"));
    HostRoute notRouted = new HostRoute(Reach.NOT_ROUTED, false, "no route");
    List<String> warnings = new ArrayList<>();
    List<ProviderNetworkFinding> findings =
        check(
            List.of(
                subnet(
                    "network.regions[0].zones[0].subnet_id",
                    "subnet-a",
                    "10.0.1.0/24",
                    nodesOnly,
                    notRouted)),
            null,
            warnings);
    assertEquals(List.of(), findings);
  }

  @Test
  public void unknownRouteIsAWarning() {
    HostRoute unknown = new HostRoute(Reach.UNKNOWN, false, "prefix lists");
    List<String> warnings = new ArrayList<>();
    List<ProviderNetworkFinding> findings =
        check(
            List.of(
                subnet(
                    "network.regions[0].zones[0].subnet_id",
                    "subnet-a",
                    "10.0.1.0/24",
                    openRules(),
                    unknown)),
            HOST,
            warnings);
    assertEquals(List.of(), findings);
    assertEquals(1, warnings.size());
  }

  @Test
  public void incompleteFirewallTurnsPortFindingsIntoWarnings() {
    RuleSet closed = rules();
    List<String> warnings = new ArrayList<>();
    List<ProviderNetworkFinding> findings =
        ProviderNetworkChecker.check(
            new NetworkFacts(
                List.of(subnet("network.regions[0].subnet", "sub", "10.0.1.0/24", closed, ROUTED)),
                List.of("policy not evaluated"),
                true),
            NetworkPorts.DEFAULTS,
            HOST,
            warnings);
    assertEquals(List.of(), findings);
    assertEquals("policy not evaluated", warnings.get(0));
    assertTrue(warnings.size() > 1);
  }

  @Test
  public void evaluateFollowsPriorityAndDenies() {
    TrafficSource source = new TrafficSource(cidr("10.0.1.0/24"), true, true);
    // A deny of part of the subnet, before an allow of all of it.
    assertEquals(
        Verdict.DENY,
        ProviderNetworkChecker.evaluate(
            List.of(
                rule(200, true, List.of(), Set.of(), "10.0.0.0/16"),
                rule(100, false, List.of(PortRange.of(5433)), Set.of(), "10.0.1.0/25")),
            5433,
            source));
    // The deny is for another port.
    assertEquals(
        Verdict.ALLOW,
        ProviderNetworkChecker.evaluate(
            List.of(
                rule(200, true, List.of(), Set.of(), "10.0.0.0/16"),
                rule(100, false, List.of(PortRange.of(22)), Set.of(), "10.0.1.0/25")),
            5433,
            source));
    // An allow of part of the subnet doesn't let it in.
    assertEquals(
        Verdict.DENY,
        ProviderNetworkChecker.evaluate(
            List.of(rule(100, true, List.of(), Set.of(), "10.0.1.0/25")), 5433, source));
    // At equal priority, the deny wins.
    assertEquals(
        Verdict.DENY,
        ProviderNetworkChecker.evaluate(
            List.of(
                rule(100, true, List.of(), Set.of(Source.ANY)),
                rule(100, false, List.of(), Set.of(Source.ANY))),
            5433,
            source));
    // The Azure VirtualNetwork tag.
    assertEquals(
        Verdict.ALLOW,
        ProviderNetworkChecker.evaluate(
            List.of(rule(65000, true, List.of(), Set.of(Source.VNET))), 5433, source));
  }

  @Test
  public void unresolvedSourcesMakeTheVerdictUnknown() {
    TrafficSource source = new TrafficSource(cidr("10.0.1.0/24"), true, true);
    // Only a rule for another security group could let the traffic in.
    assertEquals(
        Verdict.UNKNOWN,
        ProviderNetworkChecker.evaluate(
            List.of(rule(0, true, List.of(), Set.of(Source.UNRESOLVED))), 5433, source));
    // A CIDR allow decides, whatever the other rule.
    assertEquals(
        Verdict.ALLOW,
        ProviderNetworkChecker.evaluate(
            List.of(
                rule(0, true, List.of(), Set.of(Source.UNRESOLVED)),
                rule(0, true, List.of(), Set.of(), "10.0.0.0/16")),
            5433,
            source));

    List<String> warnings = new ArrayList<>();
    List<ProviderNetworkFinding> findings =
        check(
            List.of(
                subnet(
                    "network.regions[0].zones[0].subnet_id",
                    "subnet-a",
                    "10.0.1.0/24",
                    rules(rule(0, true, List.of(), Set.of(Source.UNRESOLVED))),
                    ROUTED)),
            HOST,
            warnings);
    assertEquals(List.of(), findings);
    assertFalse(warnings.isEmpty());
    assertTrue(
        warnings.get(0),
        warnings.get(0).contains("a service account or an application security group"));
  }
}
