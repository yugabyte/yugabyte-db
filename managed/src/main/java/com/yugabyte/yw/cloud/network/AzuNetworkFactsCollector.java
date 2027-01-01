// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.cloud.network;

import com.azure.resourcemanager.AzureResourceManager;
import com.azure.resourcemanager.network.models.Network;
import com.azure.resourcemanager.network.models.NetworkPeering;
import com.azure.resourcemanager.network.models.NetworkPeeringGatewayUse;
import com.azure.resourcemanager.network.models.NetworkSecurityGroup;
import com.azure.resourcemanager.network.models.NetworkSecurityRule;
import com.azure.resourcemanager.network.models.SecurityRuleAccess;
import com.azure.resourcemanager.network.models.SecurityRuleDirection;
import com.azure.resourcemanager.network.models.Subnet;
import com.azure.resourcemanager.network.models.VirtualNetworkPeeringState;
import com.fasterxml.jackson.databind.JsonNode;
import com.google.inject.Inject;
import com.google.inject.Singleton;
import com.yugabyte.yw.cloud.azu.AZUResourceGroupApiClient;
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
import com.yugabyte.yw.models.helpers.CloudInfoInterface;
import com.yugabyte.yw.models.helpers.provider.AzureCloudInfo;
import com.yugabyte.yw.models.helpers.provider.region.AzureRegionCloudInfo;
import java.util.ArrayList;
import java.util.EnumSet;
import java.util.HashSet;
import java.util.List;
import java.util.Locale;
import java.util.Optional;
import java.util.Set;
import javax.annotation.Nullable;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.lang3.StringUtils;

/**
 * Reads, for each region of an Azure provider, the CIDRs of the zones' subnets, the inbound rules
 * of the region's network security group and of each subnet's own NSG (traffic must pass both), and
 * whether the YBA host is in the VNet or in a VNet peered with it.
 *
 * <p>Routes through a VPN or ExpressRoute gateway and user-defined routes aren't evaluated: when
 * the host is in neither the VNet nor a peered VNet, but the VNet has a gateway subnet, the subnet
 * a route table, or a peering uses the remote VNet's gateway, whether the host has a route is
 * unknown.
 */
@Slf4j
@Singleton
public class AzuNetworkFactsCollector implements NetworkFactsCollector {

  // The address of Azure's platform services, which the AzureLoadBalancer service tag names.
  private static final Ipv4Cidr AZURE_PLATFORM = Ipv4Cidr.parse("168.63.129.16/32").get();

  // The name Azure requires for the subnet of a VNet's VPN or ExpressRoute gateway.
  private static final String GATEWAY_SUBNET = "GatewaySubnet";

  private final CloudQueryHelper cloudQueryHelper;

  @Inject
  public AzuNetworkFactsCollector(CloudQueryHelper cloudQueryHelper) {
    this.cloudQueryHelper = cloudQueryHelper;
  }

  @Override
  public NetworkFacts collect(Provider provider, @Nullable Ipv4Cidr hostIp) {
    AzureCloudInfo cloudInfo = CloudInfoInterface.get(provider);
    String subscription =
        StringUtils.defaultIfEmpty(
            cloudInfo.getAzuNetworkSubscriptionId(), cloudInfo.getAzuSubscriptionId());
    AzureCloudInfo networkInfo = cloudInfo.toBuilder().azuSubscriptionId(subscription).build();
    List<SubnetFact> subnets = new ArrayList<>();
    List<String> warnings = new ArrayList<>();
    AzureResourceManager azure;
    try {
      azure = resourceManager(networkInfo);
    } catch (RuntimeException e) {
      log.warn("Failed to connect to Azure subscription {}", subscription, e);
      warnings.add("network.subscription_id: could not read the network: " + e.getMessage());
      return new NetworkFacts(subnets, warnings, false);
    }
    String hostNetworkId = hostIp == null ? null : hostNetworkId(cloudInfo);
    for (int i = 0; i < provider.getRegions().size(); i++) {
      Region region = provider.getRegions().get(i);
      try {
        subnets.addAll(collectRegion(azure, cloudInfo, region, i, hostIp, hostNetworkId, warnings));
      } catch (RuntimeException e) {
        log.warn("Failed to read the network of Azure region {}", region.getCode(), e);
        warnings.add(
            String.format(
                "network.regions[%d]: could not read the VNet and network security groups of"
                    + " region %s: %s",
                i, region.getCode(), e.getMessage()));
      }
    }
    return new NetworkFacts(subnets, warnings, false);
  }

  AzureResourceManager resourceManager(AzureCloudInfo networkInfo) {
    return new AZUResourceGroupApiClient(networkInfo).getResourceManager(networkInfo, 3);
  }

  private List<SubnetFact> collectRegion(
      AzureResourceManager azure,
      AzureCloudInfo cloudInfo,
      Region region,
      int regionIndex,
      @Nullable Ipv4Cidr hostIp,
      @Nullable String hostNetworkId,
      List<String> warnings) {
    AzureRegionCloudInfo regionInfo = region.getDetails().getCloudInfo().getAzu();
    String resourceGroup =
        StringUtils.firstNonEmpty(
            regionInfo.getAzuNetworkRGOverride(),
            cloudInfo.getAzuNetworkRG(),
            cloudInfo.getAzuRG());
    Network network = azure.networks().getByResourceGroup(resourceGroup, regionInfo.getVnet());
    String nsgName = regionInfo.getSecurityGroupId();
    NetworkSecurityGroup nsg =
        nsgName.startsWith("/subscriptions/")
            ? azure.networkSecurityGroups().getById(nsgName)
            : azure.networkSecurityGroups().getByResourceGroup(resourceGroup, nsgName);
    List<NetworkPeering> peerings = new ArrayList<>();
    network.peerings().list().forEach(peerings::add);
    // The VNets that the VirtualNetwork service tag covers besides this one. A peering whose
    // access to the remote VNet is blocked leaves that VNet out of the tag.
    Set<String> peerNetworks = new HashSet<>();
    for (NetworkPeering peering : peerings) {
      if (peering.state() == VirtualNetworkPeeringState.CONNECTED
          && peering.checkAccessBetweenNetworks()
          && peering.remoteNetworkId() != null) {
        peerNetworks.add(peering.remoteNetworkId().toLowerCase(Locale.ROOT));
      }
    }
    HostRoute hostRoute =
        hostIp == null ? null : hostRoute(network.id(), network.name(), peerings, hostNetworkId);
    boolean gatewaySubnet = network.subnets().containsKey(GATEWAY_SUBNET);

    List<SubnetFact> facts = new ArrayList<>();
    for (int j = 0; j < region.getZones().size(); j++) {
      AvailabilityZone zone = region.getZones().get(j);
      String field = String.format("network.regions[%d].zones[%d].subnet", regionIndex, j);
      Subnet subnet = network.subnets().get(zone.getSubnet());
      Ipv4Cidr cidr = subnet == null ? null : firstCidr(subnet);
      if (cidr == null) {
        warnings.add(
            String.format(
                "%s: could not read the CIDR of subnet %s in VNet %s: the CIDR overlap check and"
                    + " the port checks from this subnet were skipped, and rules for a limited"
                    + " destination are undecided; its own network security group is not read if"
                    + " the subnet was not found",
                field, zone.getSubnet(), network.name()));
      }
      List<RuleSet> ruleSets = new ArrayList<>();
      ruleSets.add(
          new RuleSet(
              String.format("network.regions[%d].security_group", regionIndex),
              "Network security group " + nsg.name(),
              toRules(nsg, cidr)));
      if (subnet != null
          && StringUtils.isNotEmpty(subnet.networkSecurityGroupId())
          && !subnet.networkSecurityGroupId().equalsIgnoreCase(nsg.id())) {
        NetworkSecurityGroup subnetNsg =
            azure.networkSecurityGroups().getById(subnet.networkSecurityGroupId());
        ruleSets.add(
            new RuleSet(
                field,
                "Network security group " + subnetNsg.name() + " of subnet " + zone.getSubnet(),
                toRules(subnetNsg, cidr)));
      }
      String gatewayPath =
          gatewayPath(gatewaySubnet, subnet == null ? null : subnet.routeTableId(), peerings);
      facts.add(
          new SubnetFact(
              field,
              // VNet names are unique only within a resource group, and each region can have its
              // own; Azure names ignore case.
              (resourceGroup + "/" + network.name()).toLowerCase(Locale.ROOT)
                  + "/"
                  + zone.getSubnet(),
              cidr,
              ruleSets,
              hostRoute == null ? null : withGatewayPath(hostRoute, gatewayPath),
              false,
              network.id().toLowerCase(Locale.ROOT),
              peerNetworks,
              gatewayPath != null));
    }
    return facts;
  }

  @Nullable
  private static Ipv4Cidr firstCidr(Subnet subnet) {
    if (StringUtils.isNotEmpty(subnet.addressPrefix())) {
      return Ipv4Cidr.parse(subnet.addressPrefix()).orElse(null);
    }
    return Optional.ofNullable(subnet.addressPrefixes()).orElse(List.of()).stream()
        .map(Ipv4Cidr::parse)
        .flatMap(Optional::stream)
        .findFirst()
        .orElse(null);
  }

  /**
   * The resource ID of the YBA host's VNet: the network of its VM's primary network interface, read
   * with the VM's resource ID from the instance metadata. Null when it can't be read.
   */
  @Nullable
  String hostNetworkId(AzureCloudInfo cloudInfo) {
    try {
      JsonNode compute = cloudQueryHelper.getCurrentHostInfo(CloudType.azu).path("compute");
      String vmId = compute.path("resourceId").asText(null);
      String subscription = compute.path("subscriptionId").asText(null);
      if (vmId == null || subscription == null) {
        return null;
      }
      AzureCloudInfo hostInfo = cloudInfo.toBuilder().azuSubscriptionId(subscription).build();
      return resourceManager(hostInfo)
          .virtualMachines()
          .getById(vmId)
          .getPrimaryNetworkInterface()
          .primaryIPConfiguration()
          .networkId();
    } catch (RuntimeException e) {
      log.warn("Failed to read the VNet of the YBA host", e);
      return null;
    }
  }

  /**
   * Whether the YBA host is in the VNet, or in a VNet connected to it by peering, by VNet ID: VNets
   * that aren't connected can use the same address space.
   */
  static HostRoute hostRoute(
      String networkId,
      String networkName,
      Iterable<NetworkPeering> peerings,
      @Nullable String hostNetworkId) {
    if (hostNetworkId == null) {
      return new HostRoute(Reach.UNKNOWN, false, "YBA could not read the VNet of the YBA host");
    }
    if (hostNetworkId.equalsIgnoreCase(networkId)) {
      return new HostRoute(Reach.ROUTED, true, "the YBA host is in VNet " + networkName);
    }
    for (NetworkPeering peering : peerings) {
      if (peering.state() == VirtualNetworkPeeringState.CONNECTED
          && hostNetworkId.equalsIgnoreCase(peering.remoteNetworkId())) {
        if (!peering.checkAccessBetweenNetworks()) {
          // The route exists, but the VirtualNetwork tag leaves the host's VNet out: only rules for
          // the host's address can let it in.
          return new HostRoute(
              Reach.ROUTED,
              false,
              "VNet peering " + peering.name() + " is connected with remote VNet access blocked");
        }
        return new HostRoute(
            Reach.ROUTED, true, "VNet peering " + peering.name() + " is connected");
      }
    }
    return new HostRoute(
        Reach.NOT_ROUTED,
        false,
        String.format(
            "the YBA host is neither in VNet %s nor in a VNet connected to it by peering",
            networkName));
  }

  /**
   * A route that YBA found missing becomes unknown when the subnet may reach the host by a path
   * that YBA doesn't read: a VPN or ExpressRoute gateway of the VNet (it has a gateway subnet), a
   * route table of the subnet (user-defined routes, as to a hub's network virtual appliance), or a
   * peering that uses the remote VNet's gateway.
   */
  static HostRoute withGatewayPath(HostRoute route, @Nullable String path) {
    if (route.reach() != Reach.NOT_ROUTED || path == null) {
      return route;
    }
    return new HostRoute(
        Reach.UNKNOWN, false, route.detail() + ", but " + path + ", whose routes YBA doesn't read");
  }

  /**
   * A path by which the subnet may reach, and the VirtualNetwork tag cover, addresses beyond the
   * VNet and its peers, which YBA doesn't read; null when there is none.
   */
  @Nullable
  static String gatewayPath(
      boolean gatewaySubnet, @Nullable String routeTableId, Iterable<NetworkPeering> peerings) {
    if (gatewaySubnet) {
      return "the VNet has a gateway subnet for a VPN or ExpressRoute gateway";
    }
    if (StringUtils.isNotEmpty(routeTableId)) {
      return "the subnet has route table " + StringUtils.substringAfterLast(routeTableId, "/");
    }
    for (NetworkPeering peering : peerings) {
      if (peering.state() == VirtualNetworkPeeringState.CONNECTED
          && peering.gatewayUse() == NetworkPeeringGatewayUse.BY_REMOTE_NETWORK) {
        return "VNet peering " + peering.name() + " uses the remote VNet's gateway";
      }
    }
    return null;
  }

  /** The inbound rules of the NSG, its default rules included, that apply to the subnet. */
  static List<IngressRule> toRules(NetworkSecurityGroup nsg, @Nullable Ipv4Cidr target) {
    List<IngressRule> rules = new ArrayList<>();
    List<NetworkSecurityRule> all = new ArrayList<>(nsg.securityRules().values());
    all.addAll(nsg.defaultSecurityRules().values());
    for (NetworkSecurityRule rule : all) {
      toRule(rule, target).ifPresent(rules::add);
    }
    return rules;
  }

  static Optional<IngressRule> toRule(NetworkSecurityRule rule, @Nullable Ipv4Cidr target) {
    if (!SecurityRuleDirection.INBOUND.equals(rule.direction())) {
      return Optional.empty();
    }
    String protocol = rule.protocol() == null ? "*" : rule.protocol().toString();
    if (!"*".equals(protocol) && !"tcp".equalsIgnoreCase(protocol)) {
      return Optional.empty();
    }
    Set<Source> tokens = EnumSet.noneOf(Source.class);
    List<String> destinations =
        prefixes(rule.destinationAddressPrefix(), rule.destinationAddressPrefixes());
    // An empty destination is an application security group, which YBA can't tell the nodes are
    // in: the rule may or may not apply to them, whatever its sources. So is a destination limited
    // to prefixes when the subnet's CIDR is unknown.
    boolean unresolvedDestination =
        destinations.isEmpty()
            || (target == null
                && destinations.stream()
                    .noneMatch(d -> Set.of("*", "Any", "VirtualNetwork").contains(d)));
    if (!unresolvedDestination
        && target != null
        && destinations.stream().noneMatch(d -> destinationMatches(d, target))) {
      return Optional.empty();
    }
    List<PortRange> ports = new ArrayList<>();
    for (String range : prefixes(rule.destinationPortRange(), rule.destinationPortRanges())) {
      if ("*".equals(range)) {
        ports.clear();
        break;
      }
      GcpNetworkFactsCollector.parsePortRange(range).ifPresent(ports::add);
    }
    if (unresolvedDestination) {
      return Optional.of(
          new IngressRule(
              rule.priority(),
              SecurityRuleAccess.ALLOW.equals(rule.access()),
              true,
              ports,
              List.of(),
              EnumSet.of(Source.UNRESOLVED),
              rule.name()));
    }
    List<Ipv4Cidr> sources = new ArrayList<>();
    List<String> sourcePrefixes =
        prefixes(rule.sourceAddressPrefix(), rule.sourceAddressPrefixes());
    if (sourcePrefixes.isEmpty()) {
      // The source is an application security group.
      tokens.add(Source.UNRESOLVED);
    }
    for (String source : sourcePrefixes) {
      switch (source) {
        case "*", "Any" -> tokens.add(Source.ANY);
        case "VirtualNetwork" -> tokens.add(Source.VNET);
        case "AzureLoadBalancer" -> sources.add(AZURE_PLATFORM);
          // Public addresses outside the VNet, never a node or the YBA host's private address.
        case "Internet" -> {}
        default -> {
          Optional<Ipv4Cidr> cidr = Ipv4Cidr.parse(source);
          if (cidr.isPresent()) {
            AwsNetworkFactsCollector.addSource(cidr.get(), sources, tokens);
          } else {
            tokens.add(Source.UNRESOLVED);
          }
        }
      }
    }
    if (sources.isEmpty() && tokens.isEmpty()) {
      return Optional.empty();
    }
    return Optional.of(
        new IngressRule(
            rule.priority(),
            SecurityRuleAccess.ALLOW.equals(rule.access()),
            true,
            ports,
            sources,
            tokens,
            rule.name()));
  }

  private static boolean destinationMatches(String destination, Ipv4Cidr target) {
    if ("*".equals(destination)
        || "Any".equals(destination)
        || "VirtualNetwork".equals(destination)) {
      return true;
    }
    return Ipv4Cidr.parse(destination).map(c -> c.overlaps(target)).orElse(false);
  }

  private static List<String> prefixes(@Nullable String single, @Nullable List<String> list) {
    List<String> prefixes = new ArrayList<>();
    if (StringUtils.isNotEmpty(single)) {
      prefixes.add(single);
    }
    if (list != null) {
      list.stream().filter(StringUtils::isNotEmpty).forEach(prefixes::add);
    }
    return prefixes;
  }
}
