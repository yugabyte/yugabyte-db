// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.cloud.network;

import com.fasterxml.jackson.databind.JsonNode;
import com.google.api.services.compute.model.Firewall;
import com.google.api.services.compute.model.Network;
import com.google.api.services.compute.model.NetworkPeering;
import com.google.api.services.compute.model.Route;
import com.google.api.services.compute.model.Router;
import com.google.api.services.compute.model.Subnetwork;
import com.google.inject.Inject;
import com.google.inject.Singleton;
import com.yugabyte.yw.cloud.gcp.GCPProjectApiClient;
import com.yugabyte.yw.cloud.gcp.GCPProjectApiClientFactory;
import com.yugabyte.yw.cloud.network.IngressRule.PortRange;
import com.yugabyte.yw.cloud.network.IngressRule.Source;
import com.yugabyte.yw.cloud.network.NetworkFacts.HostRoute;
import com.yugabyte.yw.cloud.network.NetworkFacts.Reach;
import com.yugabyte.yw.cloud.network.NetworkFacts.RuleSet;
import com.yugabyte.yw.cloud.network.NetworkFacts.SubnetFact;
import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.common.CloudQueryHelper;
import com.yugabyte.yw.common.GCPUtil;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Region;
import com.yugabyte.yw.models.helpers.CloudInfoInterface;
import com.yugabyte.yw.models.helpers.provider.GCPCloudInfo;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.EnumSet;
import java.util.HashSet;
import java.util.List;
import java.util.Optional;
import java.util.Set;
import javax.annotation.Nullable;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.lang3.StringUtils;

/**
 * Reads, for a GCP provider, the CIDR of each region's subnet, the network's ingress firewall rules
 * that apply to the nodes (those with no target, or targeting a tag the nodes carry), and how the
 * YBA host's network reaches the provider's: the same network, an active peering, or a route.
 * Dynamic routes of a Cloud Router aren't read: when the network has a Cloud Router with BGP
 * sessions, a host found with no route is unknown.
 *
 * <p>A network firewall policy isn't evaluated: when the network has one, a port found closed is
 * only a warning. Hierarchical firewall policies of the organization aren't visible to the project
 * and aren't checked.
 */
@Slf4j
@Singleton
public class GcpNetworkFactsCollector implements NetworkFactsCollector {

  private final GCPProjectApiClientFactory clientFactory;
  private final CloudQueryHelper cloudQueryHelper;

  @Inject
  public GcpNetworkFactsCollector(
      GCPProjectApiClientFactory clientFactory, CloudQueryHelper cloudQueryHelper) {
    this.clientFactory = clientFactory;
    this.cloudQueryHelper = cloudQueryHelper;
  }

  @Override
  public NetworkFacts collect(Provider provider, @Nullable Ipv4Cidr hostIp) {
    GCPCloudInfo cloudInfo = CloudInfoInterface.get(provider);
    String network = GCPUtil.getVpcNetwork(cloudInfo);
    String project = GCPUtil.getVpcProject(cloudInfo);
    GCPProjectApiClient client = clientFactory.getClient(provider);
    List<String> warnings = new ArrayList<>();

    Set<String> nodeTags = nodeTags(cloudInfo.getYbFirewallTags());
    List<IngressRule> rules = new ArrayList<>();
    boolean firewallIncomplete = false;
    try {
      String filter =
          String.format(
              "(network eq %s)(direction eq INGRESS)(disabled eq false)",
              String.format(GCPUtil.NETWORK_SELFLINK, project, network));
      for (Firewall firewall : client.getFirewallRules(filter, project)) {
        rules.addAll(toRules(firewall, nodeTags));
      }
      if (client.getNetworkFirewallPolicy(network, project) != null) {
        firewallIncomplete = true;
        warnings.add(
            String.format(
                "network.network: network %s has a network firewall policy, which YBA doesn't"
                    + " evaluate: ports found closed are reported as warnings",
                network));
      }
    } catch (RuntimeException e) {
      log.warn("Failed to read the firewall rules of GCP network {}", network, e);
      warnings.add(
          String.format(
              "network.network: could not read the firewall rules of network %s: %s",
              network, e.getMessage()));
      firewallIncomplete = true;
    }
    RuleSet ruleSet =
        new RuleSet("network.firewall_tags", "The firewall rules of network " + network, rules);

    HostRoute hostRoute = hostIp == null ? null : hostRoute(client, project, network, hostIp);

    List<SubnetFact> subnets = new ArrayList<>();
    for (int i = 0; i < provider.getRegions().size(); i++) {
      Region region = provider.getRegions().get(i);
      String subnet = region.getZones().get(0).getSubnet();
      String field = String.format("network.regions[%d].subnet", i);
      Ipv4Cidr cidr = null;
      try {
        Subnetwork subnetwork = client.getSubnetwork(project, region.getCode(), subnet);
        cidr = Ipv4Cidr.parse(subnetwork.getIpCidrRange()).orElse(null);
      } catch (Exception e) {
        log.warn("Failed to read GCP subnet {} of region {}", subnet, region.getCode(), e);
        warnings.add(
            String.format("%s: could not read subnet %s: %s", field, subnet, e.getMessage()));
      }
      // Subnet names are unique only within a region (an auto mode network has a "default"
      // subnet in each region).
      subnets.add(
          new SubnetFact(
              field,
              region.getCode() + "/" + subnet,
              cidr,
              List.of(ruleSet),
              hostRoute,
              false,
              project + "/" + network,
              Set.of(),
              false));
    }
    return new NetworkFacts(subnets, warnings, firewallIncomplete);
  }

  /**
   * All subnets of a GCP network route to each other, and so do networks peered with it. The
   * network has one route table for all regions, so the result is the same for each subnet.
   */
  HostRoute hostRoute(GCPProjectApiClient client, String project, String network, Ipv4Cidr hostIp) {
    String hostNetwork = null;
    try {
      JsonNode hostInfo = cloudQueryHelper.getCurrentHostInfo(CloudType.gcp);
      // The metadata gives the host network's name, and the host's project; a shared VPC host
      // network's project is known only by number. A name alone can match a network of another
      // project (every project's auto network is "default"): such a match is unknown, not routed.
      hostNetwork = hostInfo.path("network").asText(null);
      String hostProject = hostInfo.path("project").asText(null);
      boolean nameOnlyMatch = false;
      if (network.equals(hostNetwork)) {
        if (project.equals(hostProject)) {
          return new HostRoute(Reach.ROUTED, false, "the YBA host is in network " + network, true);
        }
        nameOnlyMatch = true;
      }
      Network gcpNetwork = client.getNetwork(project, network);
      List<NetworkPeering> peerings =
          Optional.ofNullable(gcpNetwork.getPeerings()).orElse(Collections.emptyList());
      for (NetworkPeering peering : peerings) {
        // .../projects/<project>/global/networks/<name>
        String peerUrl = StringUtils.defaultString(peering.getNetwork());
        if (hostNetwork == null
            || !"ACTIVE".equals(peering.getState())
            || !StringUtils.substringAfterLast(peerUrl, "/").equals(hostNetwork)) {
          continue;
        }
        String peerProject = StringUtils.substringBetween(peerUrl, "/projects/", "/");
        if (peerProject != null && peerProject.equals(hostProject)) {
          return new HostRoute(
              Reach.ROUTED, false, "network peering " + peering.getName() + " is active");
        }
        nameOnlyMatch = true;
      }
      String filter =
          String.format("network eq %s", String.format(GCPUtil.NETWORK_SELFLINK, project, network));
      for (Route route : client.getRoutes(filter, project)) {
        // A subnet route of this network (next hop: the network) or the route to the internet
        // gateway doesn't leave the network: its range can contain the host's address only
        // because another network uses the same range.
        if (route.getNextHopNetwork() != null || route.getNextHopGateway() != null) {
          continue;
        }
        Optional<Ipv4Cidr> destination = Ipv4Cidr.parse(route.getDestRange());
        if (destination.isPresent() && destination.get().contains(hostIp)) {
          return new HostRoute(Reach.ROUTED, false, "route " + route.getName());
        }
      }
      if (nameOnlyMatch) {
        // The host may be in the network, with the nodes' tags.
        return new HostRoute(
            Reach.UNKNOWN,
            false,
            String.format(
                "the YBA host's network is named %s, but YBA could not tell whether it is in"
                    + " project %s or peered with network %s",
                hostNetwork, project, network),
            true);
      }
      String detail =
          String.format(
              "network %s is not the YBA host's network (%s), has no active peering with it, and"
                  + " has no static route to the host",
              network, hostNetwork);
      // Dynamic routes, learned over a Cloud VPN or Interconnect BGP session, aren't in the route
      // list.
      for (Router router : client.getRouters(project)) {
        if (StringUtils.substringAfterLast(StringUtils.defaultString(router.getNetwork()), "/")
                .equals(network)
            && !isEmpty(router.getBgpPeers())) {
          return new HostRoute(
              Reach.UNKNOWN,
              false,
              String.format(
                  "%s, but Cloud Router %s has BGP sessions, whose dynamic routes YBA doesn't"
                      + " read",
                  detail, router.getName()));
        }
      }
      return new HostRoute(Reach.NOT_ROUTED, false, detail);
    } catch (Exception e) {
      log.warn("Failed to read the routes of GCP network {}", network, e);
      // A host network of the same name may be the provider's network.
      return new HostRoute(Reach.UNKNOWN, false, e.getMessage(), network.equals(hostNetwork));
    }
  }

  /** The network tags of the nodes: like ybops, the default tag only when no tags are given. */
  static Set<String> nodeTags(@Nullable String ybFirewallTags) {
    Set<String> tags = new HashSet<>();
    if (StringUtils.isNotEmpty(ybFirewallTags)) {
      Arrays.stream(ybFirewallTags.split("\\s*,\\s*"))
          .filter(StringUtils::isNotBlank)
          .forEach(tags::add);
    }
    if (tags.isEmpty()) {
      tags.addAll(GCPUtil.YB_DEFAULT_INSTANCE_TAGS);
    }
    return tags;
  }

  static List<IngressRule> toRules(Firewall firewall, Set<String> nodeTags) {
    boolean anyTarget =
        isEmpty(firewall.getTargetTags()) && isEmpty(firewall.getTargetServiceAccounts());
    boolean nodeTarget =
        !isEmpty(firewall.getTargetTags())
            && firewall.getTargetTags().stream().anyMatch(nodeTags::contains);
    // YBA doesn't know which service account the nodes run as.
    boolean serviceAccountTarget =
        !anyTarget && !nodeTarget && !isEmpty(firewall.getTargetServiceAccounts());
    if (!anyTarget && !nodeTarget && !serviceAccountTarget) {
      return List.of();
    }
    List<Ipv4Cidr> sources = new ArrayList<>();
    Set<Source> tokens = EnumSet.noneOf(Source.class);
    // A rule with destination ranges applies only to the nodes in them: YBA doesn't match them.
    boolean limitedDestination =
        !isEmpty(firewall.getDestinationRanges())
            && !firewall.getDestinationRanges().contains(Ipv4Cidr.ANY.toString());
    if (serviceAccountTarget || limitedDestination) {
      // The rule may or may not apply to the nodes: its decision is unknown.
      tokens.add(Source.UNRESOLVED);
    } else {
      addSources(firewall, nodeTags, sources, tokens);
    }
    int priority = firewall.getPriority() == null ? 1000 : firewall.getPriority();
    List<IngressRule> rules = new ArrayList<>();
    if (firewall.getAllowed() != null) {
      for (Firewall.Allowed allowed : firewall.getAllowed()) {
        toRule(
                firewall.getName(),
                priority,
                true,
                allowed.getIPProtocol(),
                allowed.getPorts(),
                sources,
                tokens)
            .ifPresent(rules::add);
      }
    }
    if (firewall.getDenied() != null) {
      for (Firewall.Denied denied : firewall.getDenied()) {
        toRule(
                firewall.getName(),
                priority,
                false,
                denied.getIPProtocol(),
                denied.getPorts(),
                sources,
                tokens)
            .ifPresent(rules::add);
      }
    }
    return rules;
  }

  private static void addSources(
      Firewall firewall, Set<String> nodeTags, List<Ipv4Cidr> sources, Set<Source> tokens) {
    Optional.ofNullable(firewall.getSourceRanges())
        .orElse(Collections.emptyList())
        .forEach(
            r ->
                Ipv4Cidr.parse(r)
                    .ifPresent(c -> AwsNetworkFactsCollector.addSource(c, sources, tokens)));
    if (!isEmpty(firewall.getSourceTags())) {
      tokens.add(
          firewall.getSourceTags().stream().anyMatch(nodeTags::contains)
              ? Source.NODES
              : Source.UNRESOLVED);
    }
    if (!isEmpty(firewall.getSourceServiceAccounts())) {
      tokens.add(Source.UNRESOLVED);
    }
  }

  private static Optional<IngressRule> toRule(
      String name,
      int priority,
      boolean allow,
      String protocol,
      @Nullable List<String> ports,
      List<Ipv4Cidr> sources,
      Set<Source> tokens) {
    if (!"all".equalsIgnoreCase(protocol)
        && !"tcp".equalsIgnoreCase(protocol)
        && !"6".equals(protocol)) {
      return Optional.empty();
    }
    List<PortRange> ranges = new ArrayList<>();
    if (ports != null) {
      for (String port : ports) {
        parsePortRange(port).ifPresent(ranges::add);
      }
      if (!ports.isEmpty() && ranges.isEmpty()) {
        // An empty list would mean all ports.
        return Optional.empty();
      }
    }
    return Optional.of(new IngressRule(priority, allow, true, ranges, sources, tokens, name));
  }

  /** A port or a range of ports, as "22" or "7000-7100". */
  static Optional<PortRange> parsePortRange(String value) {
    try {
      String[] parts = value.trim().split("-", 2);
      int from = Integer.parseInt(parts[0].trim());
      int to = parts.length == 2 ? Integer.parseInt(parts[1].trim()) : from;
      return Optional.of(new PortRange(from, to));
    } catch (NumberFormatException e) {
      return Optional.empty();
    }
  }

  private static boolean isEmpty(@Nullable List<?> list) {
    return list == null || list.isEmpty();
  }
}
