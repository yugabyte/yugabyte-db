// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.cloud.network;

import com.fasterxml.jackson.databind.JsonNode;
import com.google.inject.Inject;
import com.google.inject.Singleton;
import com.yugabyte.yw.cloud.aws.AWSCloudImpl;
import com.yugabyte.yw.cloud.network.IngressRule.PortRange;
import com.yugabyte.yw.cloud.network.IngressRule.Source;
import com.yugabyte.yw.cloud.network.NetworkFacts.HostRoute;
import com.yugabyte.yw.cloud.network.NetworkFacts.Reach;
import com.yugabyte.yw.cloud.network.NetworkFacts.RuleSet;
import com.yugabyte.yw.cloud.network.NetworkFacts.SubnetFact;
import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.common.CloudQueryHelper;
import com.yugabyte.yw.models.AvailabilityZone;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Region;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.EnumSet;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Optional;
import java.util.Set;
import javax.annotation.Nullable;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.lang3.StringUtils;
import software.amazon.awssdk.services.ec2.Ec2Client;
import software.amazon.awssdk.services.ec2.model.DescribeRouteTablesRequest;
import software.amazon.awssdk.services.ec2.model.DescribeSecurityGroupsRequest;
import software.amazon.awssdk.services.ec2.model.DescribeSubnetsRequest;
import software.amazon.awssdk.services.ec2.model.Filter;
import software.amazon.awssdk.services.ec2.model.IpPermission;
import software.amazon.awssdk.services.ec2.model.Route;
import software.amazon.awssdk.services.ec2.model.RouteState;
import software.amazon.awssdk.services.ec2.model.RouteTable;
import software.amazon.awssdk.services.ec2.model.RouteTableAssociation;
import software.amazon.awssdk.services.ec2.model.SecurityGroup;
import software.amazon.awssdk.services.ec2.model.Subnet;

/**
 * Reads, for each region of an AWS provider, the CIDRs of its subnets, the inbound rules of its
 * security groups and the route tables of its subnets. A region whose resources can't be read is
 * left out with a warning: the AWS provider validator reports a missing VPC, security group or
 * subnet.
 */
@Slf4j
@Singleton
public class AwsNetworkFactsCollector implements NetworkFactsCollector {

  private final AWSCloudImpl awsCloudImpl;
  private final CloudQueryHelper cloudQueryHelper;

  @Inject
  public AwsNetworkFactsCollector(AWSCloudImpl awsCloudImpl, CloudQueryHelper cloudQueryHelper) {
    this.awsCloudImpl = awsCloudImpl;
    this.cloudQueryHelper = cloudQueryHelper;
  }

  @Override
  public NetworkFacts collect(Provider provider, @Nullable Ipv4Cidr hostIp) {
    List<SubnetFact> subnets = new ArrayList<>();
    List<String> warnings = new ArrayList<>();
    String hostVpc = hostIp == null ? null : hostVpc();
    for (int i = 0; i < provider.getRegions().size(); i++) {
      Region region = provider.getRegions().get(i);
      try {
        subnets.addAll(collectRegion(provider, region, i, hostIp, hostVpc));
      } catch (RuntimeException e) {
        log.warn("Failed to read the network of AWS region {}", region.getCode(), e);
        warnings.add(
            String.format(
                "network.regions[%d]: could not read the subnets, security groups and routes of"
                    + " region %s: %s",
                i, region.getCode(), e.getMessage()));
      }
    }
    return new NetworkFacts(subnets, warnings, false);
  }

  private List<SubnetFact> collectRegion(
      Provider provider,
      Region region,
      int regionIndex,
      @Nullable Ipv4Cidr hostIp,
      @Nullable String hostVpc) {
    boolean hostInVpc = hostVpc != null && hostVpc.equals(region.getVnetName());
    try (Ec2Client ec2 = awsCloudImpl.getEC2Client(provider, region.getCode())) {
      return collectRegion(ec2, region, regionIndex, hostIp, hostInVpc);
    }
  }

  private List<SubnetFact> collectRegion(
      Ec2Client ec2, Region region, int regionIndex, @Nullable Ipv4Cidr hostIp, boolean hostInVpc) {
    List<AvailabilityZone> zones = region.getZones();
    List<String> subnetIds = new ArrayList<>();
    for (AvailabilityZone zone : zones) {
      subnetIds.add(zone.getSubnet());
      if (StringUtils.isNotEmpty(zone.getSecondarySubnet())) {
        subnetIds.add(zone.getSecondarySubnet());
      }
    }
    Map<String, Subnet> subnetsById = new HashMap<>();
    ec2.describeSubnets(DescribeSubnetsRequest.builder().subnetIds(subnetIds).build())
        .subnets()
        .forEach(s -> subnetsById.put(s.subnetId(), s));

    List<String> groupIds = securityGroupIds(region);
    // A security group can only reference groups of its own region.
    Set<String> regionGroups = new HashSet<>(groupIds);
    List<SecurityGroup> groups =
        ec2.describeSecurityGroups(
                DescribeSecurityGroupsRequest.builder().groupIds(groupIds).build())
            .securityGroups();
    List<IngressRule> rules = new ArrayList<>();
    for (SecurityGroup group : groups) {
      for (IpPermission permission : group.ipPermissions()) {
        toRule(group.groupId(), permission, regionGroups).ifPresent(rules::add);
      }
    }
    RuleSet ruleSet =
        new RuleSet(
            String.format("network.regions[%d].security_group_ids", regionIndex),
            "Security groups " + String.join(", ", groupIds),
            rules);

    Map<String, RouteTable> routeTables =
        hostIp == null ? Map.of() : routeTables(ec2, region.getVnetName(), subnetIds);

    List<SubnetFact> facts = new ArrayList<>();
    for (int j = 0; j < zones.size(); j++) {
      AvailabilityZone zone = zones.get(j);
      String zoneField = String.format("network.regions[%d].zones[%d]", regionIndex, j);
      facts.add(
          new SubnetFact(
              zoneField + ".subnet_id",
              zone.getSubnet(),
              cidrOf(subnetsById.get(zone.getSubnet())),
              List.of(ruleSet),
              hostIp == null
                  ? null
                  : inNetwork(
                      hostRoute(routeTables.get(zone.getSubnet()), hostIp, hostInVpc), hostInVpc),
              false,
              region.getVnetName(),
              Set.of(),
              false));
      if (StringUtils.isNotEmpty(zone.getSecondarySubnet())) {
        facts.add(
            new SubnetFact(
                zoneField + ".secondary_subnet_id",
                zone.getSecondarySubnet(),
                cidrOf(subnetsById.get(zone.getSecondarySubnet())),
                List.of(),
                null,
                true,
                region.getVnetName(),
                Set.of(),
                false));
      }
    }
    return facts;
  }

  static List<String> securityGroupIds(Region region) {
    String ids = region.getSecurityGroupId();
    return StringUtils.isBlank(ids)
        ? List.of()
        : Arrays.stream(ids.split("\\s*,\\s*")).filter(StringUtils::isNotBlank).toList();
  }

  @Nullable
  private static Ipv4Cidr cidrOf(@Nullable Subnet subnet) {
    return subnet == null ? null : Ipv4Cidr.parse(subnet.cidrBlock()).orElse(null);
  }

  /** The route table of each subnet: its own, or else the main table of the VPC. */
  private static Map<String, RouteTable> routeTables(
      Ec2Client ec2, String vpcId, List<String> subnetIds) {
    Map<String, RouteTable> bySubnet = new HashMap<>();
    List<RouteTable> associated =
        ec2.describeRouteTables(
                DescribeRouteTablesRequest.builder()
                    .filters(
                        Filter.builder().name("association.subnet-id").values(subnetIds).build())
                    .build())
            .routeTables();
    for (RouteTable table : associated) {
      for (RouteTableAssociation association : table.associations()) {
        if (association.subnetId() != null) {
          bySubnet.put(association.subnetId(), table);
        }
      }
    }
    if (!bySubnet.keySet().containsAll(subnetIds)) {
      List<RouteTable> main =
          ec2.describeRouteTables(
                  DescribeRouteTablesRequest.builder()
                      .filters(
                          Filter.builder().name("vpc-id").values(vpcId).build(),
                          Filter.builder().name("association.main").values("true").build())
                      .build())
              .routeTables();
      if (!main.isEmpty()) {
        subnetIds.forEach(id -> bySubnet.putIfAbsent(id, main.get(0)));
      }
    }
    return bySubnet;
  }

  /** The VPC of the YBA host, from its instance metadata, or null when unknown. */
  @Nullable
  private String hostVpc() {
    try {
      JsonNode vpc = cloudQueryHelper.getCurrentHostInfo(CloudType.aws).path("vpc-id");
      return vpc.isTextual() ? vpc.asText() : null;
    } catch (RuntimeException e) {
      log.warn("Failed to read the VPC of the YBA host", e);
      return null;
    }
  }

  /**
   * Whether the route table has a route that reaches the YBA host. A route to an internet, NAT or
   * carrier gateway (such as the default route 0.0.0.0/0) never does, and the VPC's local route
   * only when the host is in the same VPC: another VPC can use the same CIDR (every default VPC is
   * 172.31.0.0/16). A default route to a transit gateway, VPN gateway or peering can.
   */
  static HostRoute hostRoute(@Nullable RouteTable table, Ipv4Cidr hostIp, boolean hostInVpc) {
    if (table == null) {
      return new HostRoute(Reach.UNKNOWN, false, "the subnet's route table was not found");
    }
    boolean prefixList = false;
    for (Route route : table.routes()) {
      if (route.state() == RouteState.BLACKHOLE) {
        continue;
      }
      // A gateway endpoint (S3, DynamoDB) adds a prefix-list route that reaches only its service.
      if (route.destinationPrefixListId() != null
          && !toInternet(route)
          && !StringUtils.startsWith(route.gatewayId(), "vpce-")) {
        prefixList = true;
      }
      Optional<Ipv4Cidr> destination = Ipv4Cidr.parse(route.destinationCidrBlock());
      if (destination.isEmpty()
          || toInternet(route)
          || ("local".equals(route.gatewayId()) && !hostInVpc)) {
        continue;
      }
      if (destination.get().contains(hostIp)) {
        return new HostRoute(
            Reach.ROUTED,
            false,
            String.format("route %s in %s", route.destinationCidrBlock(), table.routeTableId()));
      }
    }
    if (prefixList) {
      return new HostRoute(
          Reach.UNKNOWN,
          false,
          String.format(
              "route table %s has routes to prefix lists, which YBA doesn't read",
              table.routeTableId()));
    }
    return new HostRoute(
        Reach.NOT_ROUTED,
        false,
        String.format("route table %s has no active route that covers it", table.routeTableId()));
  }

  /** The route, marked with whether the YBA host is in the subnet's VPC. */
  private static HostRoute inNetwork(HostRoute route, boolean hostInVpc) {
    return new HostRoute(route.reach(), route.inVnet(), route.detail(), hostInVpc);
  }

  /** Whether the route's target leads out to the internet, which has no private addresses. */
  private static boolean toInternet(Route route) {
    return StringUtils.startsWith(route.gatewayId(), "igw-")
        || route.natGatewayId() != null
        || route.carrierGatewayId() != null;
  }

  static Optional<IngressRule> toRule(
      String groupId, IpPermission permission, Set<String> providerGroups) {
    String protocol = permission.ipProtocol();
    boolean all = "-1".equals(protocol);
    if (!all && !"tcp".equalsIgnoreCase(protocol) && !"6".equals(protocol)) {
      return Optional.empty();
    }
    List<PortRange> ports = new ArrayList<>();
    Integer from = permission.fromPort();
    Integer to = permission.toPort();
    if (!all && from != null && to != null && from >= 0 && to >= 0) {
      ports.add(new PortRange(from, to));
    }
    List<Ipv4Cidr> sources = new ArrayList<>();
    Set<Source> tokens = EnumSet.noneOf(Source.class);
    permission
        .ipRanges()
        .forEach(r -> Ipv4Cidr.parse(r.cidrIp()).ifPresent(c -> addSource(c, sources, tokens)));
    permission
        .userIdGroupPairs()
        .forEach(
            p ->
                tokens.add(
                    providerGroups.contains(p.groupId()) ? Source.NODES : Source.UNRESOLVED));
    if (!permission.prefixListIds().isEmpty()) {
      tokens.add(Source.UNRESOLVED);
    }
    if (sources.isEmpty() && tokens.isEmpty()) {
      return Optional.empty();
    }
    return Optional.of(new IngressRule(0, true, true, ports, sources, tokens, groupId));
  }

  static void addSource(Ipv4Cidr cidr, List<Ipv4Cidr> sources, Set<Source> tokens) {
    if (cidr.equals(Ipv4Cidr.ANY)) {
      tokens.add(Source.ANY);
    } else {
      sources.add(cidr);
    }
  }
}
