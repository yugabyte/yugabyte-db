// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.cloud.network;

import com.azure.resourcemanager.AzureResourceManager;
import com.azure.resourcemanager.network.models.Network;
import com.azure.resourcemanager.network.models.NetworkPeering;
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
import java.util.List;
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
 * <p>Routes through a VPN or ExpressRoute gateway and user-defined routes aren't evaluated: a host
 * reached that way is reported as not routed.
 */
@Slf4j
@Singleton
public class AzuNetworkFactsCollector implements NetworkFactsCollector {

  // The address of Azure's platform services, which the AzureLoadBalancer service tag names.
  private static final Ipv4Cidr AZURE_PLATFORM = Ipv4Cidr.parse("168.63.129.16/32").get();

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
        subnets.addAll(collectRegion(azure, cloudInfo, region, i, hostIp, hostNetworkId));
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
      @Nullable String hostNetworkId) {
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
    HostRoute hostRoute =
        hostIp == null
            ? null
            : hostRoute(network.id(), network.name(), network.peerings().list(), hostNetworkId);

    List<SubnetFact> facts = new ArrayList<>();
    for (int j = 0; j < region.getZones().size(); j++) {
      AvailabilityZone zone = region.getZones().get(j);
      String field = String.format("network.regions[%d].zones[%d].subnet", regionIndex, j);
      Subnet subnet = network.subnets().get(zone.getSubnet());
      Ipv4Cidr cidr = subnet == null ? null : firstCidr(subnet);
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
      facts.add(new SubnetFact(field, zone.getSubnet(), cidr, ruleSets, hostRoute, false));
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
    if (destinations.isEmpty()) {
      // The destination is an application security group.
      tokens.add(Source.UNRESOLVED);
    } else if (target != null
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
