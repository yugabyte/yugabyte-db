// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.cloud.network;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertTrue;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.when;

import com.azure.resourcemanager.network.models.NetworkPeering;
import com.azure.resourcemanager.network.models.NetworkPeeringGatewayUse;
import com.azure.resourcemanager.network.models.NetworkSecurityRule;
import com.azure.resourcemanager.network.models.SecurityRuleAccess;
import com.azure.resourcemanager.network.models.SecurityRuleDirection;
import com.azure.resourcemanager.network.models.SecurityRuleProtocol;
import com.azure.resourcemanager.network.models.VirtualNetworkPeeringState;
import com.google.api.services.compute.model.Firewall;
import com.yugabyte.yw.cloud.network.IngressRule.PortRange;
import com.yugabyte.yw.cloud.network.IngressRule.Source;
import com.yugabyte.yw.cloud.network.NetworkFacts.HostRoute;
import com.yugabyte.yw.cloud.network.NetworkFacts.Reach;
import java.util.List;
import java.util.Optional;
import java.util.Set;
import org.junit.Test;
import software.amazon.awssdk.services.ec2.model.IpPermission;
import software.amazon.awssdk.services.ec2.model.IpRange;
import software.amazon.awssdk.services.ec2.model.Route;
import software.amazon.awssdk.services.ec2.model.RouteState;
import software.amazon.awssdk.services.ec2.model.RouteTable;
import software.amazon.awssdk.services.ec2.model.UserIdGroupPair;

/** The conversion of each cloud's rules and routes into the provider network check's model. */
public class CloudRuleConversionTest {

  private static final Ipv4Cidr HOST = Ipv4Cidr.parse("10.9.0.5").get();

  @Test
  public void awsSecurityGroupRules() {
    IngressRule tcp =
        AwsNetworkFactsCollector.toRule(
                "sg-1",
                IpPermission.builder()
                    .ipProtocol("tcp")
                    .fromPort(7000)
                    .toPort(7100)
                    .ipRanges(IpRange.builder().cidrIp("10.0.0.0/16").build())
                    .userIdGroupPairs(
                        UserIdGroupPair.builder().groupId("sg-1").build(),
                        UserIdGroupPair.builder().groupId("sg-other").build())
                    .build(),
                Set.of("sg-1"))
            .get();
    assertEquals(List.of(new PortRange(7000, 7100)), tcp.ports());
    assertEquals(List.of(Ipv4Cidr.parse("10.0.0.0/16").get()), tcp.sources());
    assertEquals(Set.of(Source.NODES, Source.UNRESOLVED), tcp.sourceTokens());
    assertTrue(tcp.allow());

    IngressRule all =
        AwsNetworkFactsCollector.toRule(
                "sg-1",
                IpPermission.builder()
                    .ipProtocol("-1")
                    .ipRanges(IpRange.builder().cidrIp("0.0.0.0/0").build())
                    .build(),
                Set.of())
            .get();
    assertTrue(all.ports().isEmpty());
    assertEquals(Set.of(Source.ANY), all.sourceTokens());

    assertFalse(
        AwsNetworkFactsCollector.toRule(
                "sg-1",
                IpPermission.builder()
                    .ipProtocol("udp")
                    .fromPort(53)
                    .toPort(53)
                    .ipRanges(IpRange.builder().cidrIp("0.0.0.0/0").build())
                    .build(),
                Set.of())
            .isPresent());
  }

  @Test
  public void awsRouteTables() {
    RouteTable local =
        RouteTable.builder()
            .routeTableId("rtb-1")
            .routes(
                Route.builder()
                    .destinationCidrBlock("10.0.0.0/16")
                    .state(RouteState.ACTIVE)
                    .build(),
                Route.builder()
                    .destinationCidrBlock("10.9.0.0/16")
                    .state(RouteState.BLACKHOLE)
                    .build())
            .build();
    assertEquals(Reach.NOT_ROUTED, AwsNetworkFactsCollector.hostRoute(local, HOST, false).reach());

    RouteTable peered =
        RouteTable.builder()
            .routeTableId("rtb-2")
            .routes(
                Route.builder()
                    .destinationCidrBlock("10.9.0.0/16")
                    .state(RouteState.ACTIVE)
                    .build())
            .build();
    assertEquals(Reach.ROUTED, AwsNetworkFactsCollector.hostRoute(peered, HOST, false).reach());

    // The default route and another VPC's local route contain the host's address without
    // reaching it; the local route of the host's own VPC reaches it.
    RouteTable sameCidr =
        RouteTable.builder()
            .routeTableId("rtb-4")
            .routes(
                Route.builder()
                    .destinationCidrBlock("10.9.0.0/16")
                    .gatewayId("local")
                    .state(RouteState.ACTIVE)
                    .build(),
                Route.builder()
                    .destinationCidrBlock("0.0.0.0/0")
                    .gatewayId("igw-1")
                    .state(RouteState.ACTIVE)
                    .build())
            .build();
    assertEquals(
        Reach.NOT_ROUTED, AwsNetworkFactsCollector.hostRoute(sameCidr, HOST, false).reach());
    assertEquals(Reach.ROUTED, AwsNetworkFactsCollector.hostRoute(sameCidr, HOST, true).reach());

    // A default route to a transit gateway can reach the host; one to a NAT gateway can't.
    RouteTable transit =
        RouteTable.builder()
            .routeTableId("rtb-5")
            .routes(
                Route.builder()
                    .destinationCidrBlock("0.0.0.0/0")
                    .transitGatewayId("tgw-1")
                    .state(RouteState.ACTIVE)
                    .build())
            .build();
    assertEquals(Reach.ROUTED, AwsNetworkFactsCollector.hostRoute(transit, HOST, false).reach());
    RouteTable nat =
        RouteTable.builder()
            .routeTableId("rtb-6")
            .routes(
                Route.builder()
                    .destinationCidrBlock("0.0.0.0/0")
                    .natGatewayId("nat-1")
                    .state(RouteState.ACTIVE)
                    .build())
            .build();
    assertEquals(Reach.NOT_ROUTED, AwsNetworkFactsCollector.hostRoute(nat, HOST, false).reach());

    RouteTable prefixList =
        RouteTable.builder()
            .routeTableId("rtb-3")
            .routes(
                Route.builder().destinationPrefixListId("pl-1").state(RouteState.ACTIVE).build())
            .build();
    assertEquals(
        Reach.UNKNOWN, AwsNetworkFactsCollector.hostRoute(prefixList, HOST, false).reach());
    assertEquals(Reach.UNKNOWN, AwsNetworkFactsCollector.hostRoute(null, HOST, false).reach());

    // A gateway endpoint (S3, DynamoDB) reaches only its service, never the host.
    RouteTable endpoint =
        RouteTable.builder()
            .routeTableId("rtb-4")
            .routes(
                Route.builder()
                    .destinationPrefixListId("pl-1")
                    .gatewayId("vpce-1")
                    .state(RouteState.ACTIVE)
                    .build())
            .build();
    assertEquals(
        Reach.NOT_ROUTED, AwsNetworkFactsCollector.hostRoute(endpoint, HOST, false).reach());
  }

  @Test
  public void gcpFirewallRules() {
    Set<String> nodeTags = Set.of("yb-nodes", "cluster-server");
    Firewall nodes =
        new Firewall()
            .setName("allow-db")
            .setPriority(900)
            .setTargetTags(List.of("yb-nodes"))
            .setSourceTags(List.of("yb-nodes"))
            .setAllowed(
                List.of(
                    new Firewall.Allowed()
                        .setIPProtocol("tcp")
                        .setPorts(List.of("5433", "7000-7100")),
                    new Firewall.Allowed().setIPProtocol("udp")));
    List<IngressRule> rules = GcpNetworkFactsCollector.toRules(nodes, nodeTags);
    assertEquals(1, rules.size());
    assertEquals(900, rules.get(0).priority());
    assertEquals(List.of(PortRange.of(5433), new PortRange(7000, 7100)), rules.get(0).ports());
    assertEquals(Set.of(Source.NODES), rules.get(0).sourceTokens());

    Firewall otherTarget =
        new Firewall()
            .setName("web")
            .setTargetTags(List.of("web"))
            .setSourceRanges(List.of("0.0.0.0/0"))
            .setAllowed(List.of(new Firewall.Allowed().setIPProtocol("all")));
    assertTrue(GcpNetworkFactsCollector.toRules(otherTarget, nodeTags).isEmpty());

    Firewall deny =
        new Firewall()
            .setName("deny")
            .setPriority(100)
            .setSourceRanges(List.of("10.9.0.0/16"))
            .setDenied(List.of(new Firewall.Denied().setIPProtocol("tcp").setPorts(List.of("22"))));
    // A rule for a service account may or may not apply to the nodes.
    Firewall serviceAccount =
        new Firewall()
            .setName("sa")
            .setTargetServiceAccounts(List.of("nodes@proj.iam.gserviceaccount.com"))
            .setSourceRanges(List.of("10.0.0.0/8"))
            .setAllowed(List.of(new Firewall.Allowed().setIPProtocol("tcp")));
    // A rule with destination ranges applies only to the nodes in them: its decision is unknown.
    Firewall limited =
        new Firewall()
            .setName("limited")
            .setDestinationRanges(List.of("10.1.0.0/24"))
            .setSourceRanges(List.of("10.0.0.0/8"))
            .setAllowed(List.of(new Firewall.Allowed().setIPProtocol("tcp")));
    IngressRule limitedRule = GcpNetworkFactsCollector.toRules(limited, nodeTags).get(0);
    assertEquals(Set.of(Source.UNRESOLVED), limitedRule.sourceTokens());
    limited.setDestinationRanges(List.of("0.0.0.0/0"));
    assertEquals(
        Set.of(),
        GcpNetworkFactsCollector.toRules(limited, nodeTags).get(0).sourceTokens().stream()
            .filter(s -> s == Source.UNRESOLVED)
            .collect(java.util.stream.Collectors.toSet()));
    IngressRule saRule = GcpNetworkFactsCollector.toRules(serviceAccount, nodeTags).get(0);
    assertEquals(Set.of(Source.UNRESOLVED), saRule.sourceTokens());
    assertTrue(saRule.sources().isEmpty());
    assertEquals(
        ProviderNetworkChecker.Verdict.UNKNOWN,
        ProviderNetworkChecker.evaluate(
            List.of(saRule),
            5433,
            new ProviderNetworkChecker.TrafficSource(
                Ipv4Cidr.parse("10.0.1.0/24").get(), true, true)));

    IngressRule denyRule = GcpNetworkFactsCollector.toRules(deny, nodeTags).get(0);
    assertFalse(denyRule.allow());
    assertEquals(List.of(Ipv4Cidr.parse("10.9.0.0/16").get()), denyRule.sources());
  }

  private static NetworkSecurityRule azureRule(
      int priority,
      SecurityRuleAccess access,
      SecurityRuleProtocol protocol,
      String source,
      String destination,
      String ports) {
    NetworkSecurityRule rule = mock(NetworkSecurityRule.class);
    when(rule.name()).thenReturn("rule-" + priority);
    when(rule.direction()).thenReturn(SecurityRuleDirection.INBOUND);
    when(rule.access()).thenReturn(access);
    when(rule.protocol()).thenReturn(protocol);
    when(rule.priority()).thenReturn(priority);
    when(rule.sourceAddressPrefix()).thenReturn(source);
    when(rule.destinationAddressPrefix()).thenReturn(destination);
    when(rule.destinationPortRange()).thenReturn(ports);
    return rule;
  }

  private static NetworkPeering peering(String remote, VirtualNetworkPeeringState state) {
    return peering(remote, state, true);
  }

  private static NetworkPeering peering(
      String remote, VirtualNetworkPeeringState state, boolean vnetAccess) {
    NetworkPeering peering = mock(NetworkPeering.class);
    when(peering.name()).thenReturn("to-yba");
    when(peering.remoteNetworkId()).thenReturn(remote);
    when(peering.state()).thenReturn(state);
    when(peering.checkAccessBetweenNetworks()).thenReturn(vnetAccess);
    return peering;
  }

  @Test
  public void azureHostVnet() {
    String vnet =
        "/subscriptions/s/resourceGroups/rg/providers/Microsoft.Network/virtualNetworks/db";
    String ybaVnet =
        "/subscriptions/s/resourceGroups/yba/providers/Microsoft.Network/virtualNetworks/yba";
    assertEquals(
        Reach.ROUTED,
        AzuNetworkFactsCollector.hostRoute(vnet, "db", List.of(), vnet.toUpperCase()).reach());
    assertTrue(AzuNetworkFactsCollector.hostRoute(vnet, "db", List.of(), vnet).inVnet());
    assertEquals(
        Reach.ROUTED,
        AzuNetworkFactsCollector.hostRoute(
                vnet,
                "db",
                List.of(peering(ybaVnet, VirtualNetworkPeeringState.CONNECTED)),
                ybaVnet)
            .reach());
    // Another VNet, unconnected, whatever its address space.
    assertEquals(
        Reach.NOT_ROUTED,
        AzuNetworkFactsCollector.hostRoute(
                vnet,
                "db",
                List.of(peering(ybaVnet, VirtualNetworkPeeringState.DISCONNECTED)),
                ybaVnet)
            .reach());
    // A connected peering with remote VNet access blocked: routed, but the VirtualNetwork tag
    // leaves the host's VNet out.
    HostRoute blocked =
        AzuNetworkFactsCollector.hostRoute(
            vnet,
            "db",
            List.of(peering(ybaVnet, VirtualNetworkPeeringState.CONNECTED, false)),
            ybaVnet);
    assertEquals(Reach.ROUTED, blocked.reach());
    assertFalse(blocked.inVnet());
    HostRoute unknown = AzuNetworkFactsCollector.hostRoute(vnet, "db", List.of(), null);
    assertEquals(Reach.UNKNOWN, unknown.reach());
    assertFalse(unknown.inVnet());
  }

  private static HostRoute withGatewayPaths(
      HostRoute route, boolean gatewaySubnet, String routeTableId, List<NetworkPeering> peerings) {
    return AzuNetworkFactsCollector.withGatewayPath(
        route, AzuNetworkFactsCollector.gatewayPath(gatewaySubnet, routeTableId, peerings));
  }

  @Test
  public void azureGatewayPathsMakeAMissingRouteUnknown() {
    HostRoute notRouted = new HostRoute(Reach.NOT_ROUTED, false, "not in VNet db");
    assertEquals(Reach.NOT_ROUTED, withGatewayPaths(notRouted, false, null, List.of()).reach());
    // A VPN or ExpressRoute gateway.
    assertEquals(Reach.UNKNOWN, withGatewayPaths(notRouted, true, null, List.of()).reach());
    // User-defined routes.
    assertEquals(
        Reach.UNKNOWN,
        withGatewayPaths(notRouted, false, "/subscriptions/s/routeTables/to-hub", List.of())
            .reach());
    // A spoke that uses the hub's gateway.
    NetworkPeering toHub = peering("/hub", VirtualNetworkPeeringState.CONNECTED);
    when(toHub.gatewayUse()).thenReturn(NetworkPeeringGatewayUse.BY_REMOTE_NETWORK);
    assertEquals(Reach.UNKNOWN, withGatewayPaths(notRouted, false, null, List.of(toHub)).reach());
    NetworkPeering plain = peering("/other", VirtualNetworkPeeringState.CONNECTED);
    when(plain.gatewayUse()).thenReturn(NetworkPeeringGatewayUse.NONE);
    assertEquals(
        Reach.NOT_ROUTED, withGatewayPaths(notRouted, false, null, List.of(plain)).reach());
    // A route found stays.
    HostRoute routed = new HostRoute(Reach.ROUTED, true, "in VNet db");
    assertEquals(routed, withGatewayPaths(routed, true, null, List.of()));
  }

  @Test
  public void azureRuleLimitedToAnotherSubnetIsUndecidedWithoutACidr() {
    NetworkSecurityRule other =
        azureRule(
            100,
            SecurityRuleAccess.DENY,
            SecurityRuleProtocol.TCP,
            "VirtualNetwork",
            "10.2.0.0/24",
            "5433");
    IngressRule unknownCidr = AzuNetworkFactsCollector.toRule(other, null).get();
    assertEquals(Set.of(Source.UNRESOLVED), unknownCidr.sourceTokens());
    // With the CIDR known, a rule for another subnet doesn't apply.
    assertTrue(
        AzuNetworkFactsCollector.toRule(other, Ipv4Cidr.parse("10.1.1.0/24").get()).isEmpty());
  }

  @Test
  public void azureSecurityRules() {
    Ipv4Cidr subnet = Ipv4Cidr.parse("10.1.1.0/24").get();
    IngressRule vnet =
        AzuNetworkFactsCollector.toRule(
                azureRule(
                    65000,
                    SecurityRuleAccess.ALLOW,
                    SecurityRuleProtocol.ASTERISK,
                    "VirtualNetwork",
                    "VirtualNetwork",
                    "*"),
                subnet)
            .get();
    assertEquals(Set.of(Source.VNET), vnet.sourceTokens());
    assertTrue(vnet.ports().isEmpty());

    IngressRule deny =
        AzuNetworkFactsCollector.toRule(
                azureRule(
                    100, SecurityRuleAccess.DENY, SecurityRuleProtocol.TCP, "*", "*", "5433-5434"),
                subnet)
            .get();
    assertFalse(deny.allow());
    assertEquals(List.of(new PortRange(5433, 5434)), deny.ports());
    assertEquals(Set.of(Source.ANY), deny.sourceTokens());

    // For another subnet.
    assertEquals(
        Optional.empty(),
        AzuNetworkFactsCollector.toRule(
            azureRule(
                110, SecurityRuleAccess.ALLOW, SecurityRuleProtocol.TCP, "*", "10.1.2.0/24", "*"),
            subnet));
    // To an application security group: whether the nodes are in it is unknown, so the rule's
    // sources don't let them in.
    IngressRule asg =
        AzuNetworkFactsCollector.toRule(
                azureRule(
                    130,
                    SecurityRuleAccess.ALLOW,
                    SecurityRuleProtocol.TCP,
                    "VirtualNetwork",
                    null,
                    "*"),
                subnet)
            .get();
    assertEquals(Set.of(Source.UNRESOLVED), asg.sourceTokens());
    assertTrue(asg.sources().isEmpty());
    assertEquals(
        ProviderNetworkChecker.Verdict.UNKNOWN,
        ProviderNetworkChecker.evaluate(
            List.of(asg), 5433, new ProviderNetworkChecker.TrafficSource(subnet, true, true)));
    // A service tag YBA can't resolve.
    assertEquals(
        Set.of(Source.UNRESOLVED),
        AzuNetworkFactsCollector.toRule(
                azureRule(
                    120, SecurityRuleAccess.ALLOW, SecurityRuleProtocol.TCP, "Storage", "*", "22"),
                subnet)
            .get()
            .sourceTokens());
  }
}
