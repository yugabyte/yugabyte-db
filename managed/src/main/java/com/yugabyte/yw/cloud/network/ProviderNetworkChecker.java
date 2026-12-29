// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.cloud.network;

import com.yugabyte.yw.cloud.network.IngressRule.Source;
import com.yugabyte.yw.cloud.network.NetworkFacts.HostRoute;
import com.yugabyte.yw.cloud.network.NetworkFacts.Reach;
import com.yugabyte.yw.cloud.network.NetworkFacts.RuleSet;
import com.yugabyte.yw.cloud.network.NetworkFacts.SubnetFact;
import com.yugabyte.yw.cloud.network.ProviderNetworkFinding.Check;
import java.util.ArrayList;
import java.util.Comparator;
import java.util.HashSet;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.Set;
import javax.annotation.Nullable;

/**
 * The provider network checks that the v1 provider validators don't do, on the facts that a {@link
 * NetworkFactsCollector} read from the cloud. It makes no cloud calls.
 *
 * <ul>
 *   <li>CIDR_OVERLAP: no two subnets of the provider have overlapping CIDRs.
 *   <li>PORT: the inbound rules of each subnet's nodes let the nodes of every subnet in on the
 *       database ports (master and tserver RPC, YSQL, YCQL).
 *   <li>YBA_CONNECTION: the YBA host has a route to each subnet, and the rules let it in on SSH,
 *       the node agent port and the RPC ports.
 * </ul>
 *
 * A rule whose source YBA can't resolve (another security group, a service account) makes the
 * result a warning rather than an error, as does a check on a cloud whose firewall the rules
 * describe only in part ({@link NetworkFacts#firewallIncomplete()}).
 */
public final class ProviderNetworkChecker {

  // Most pairs of subnets listed in one message.
  private static final int MAX_PAIRS_IN_MESSAGE = 5;

  // Why a rule may or may not apply, for warnings: the sources and targets YBA can't resolve.
  private static final String UNRESOLVED_REASON =
      "a rule's source or target is one YBA can't resolve (another security group, a prefix"
          + " list, a service tag, a service account or an application security group)";

  private ProviderNetworkChecker() {}

  /** The result of the rules for a traffic source. */
  enum Verdict {
    ALLOW,
    DENY,
    UNKNOWN
  }

  /**
   * Traffic to check against inbound rules.
   *
   * @param cidr the source addresses
   * @param node whether the source is one of the provider's nodes in the target's network
   * @param inVnet whether the source is in the target's Azure VNet or a VNet peered with it
   * @param maybeNode whether the source, not known to be a node, may carry the nodes' security
   *     group or network tag: a rule for the nodes then neither covers nor misses it
   * @param vnetUnknown whether YBA doesn't know if the Azure VirtualNetwork tag covers the source:
   *     a rule for the tag then neither covers nor misses it
   */
  record TrafficSource(
      Ipv4Cidr cidr, boolean node, boolean inVnet, boolean maybeNode, boolean vnetUnknown) {

    TrafficSource(Ipv4Cidr cidr, boolean node, boolean inVnet) {
      this(cidr, node, inVnet, false, false);
    }
  }

  /** Runs the checks; adds what it couldn't decide to {@code warnings}. */
  public static List<ProviderNetworkFinding> check(
      NetworkFacts facts, NetworkPorts ports, @Nullable Ipv4Cidr hostIp, List<String> warnings) {
    List<ProviderNetworkFinding> findings = new ArrayList<>();
    warnings.addAll(facts.warnings());
    findings.addAll(checkOverlaps(facts.subnets()));
    List<SubnetFact> nodeSubnets = facts.subnets().stream().filter(s -> !s.overlapOnly()).toList();
    List<ProviderNetworkFinding> firewall = new ArrayList<>();
    firewall.addAll(checkNodePorts(nodeSubnets, ports, warnings));
    if (hostIp != null) {
      findings.addAll(checkHostRoutes(nodeSubnets, hostIp, warnings));
      firewall.addAll(checkHostPorts(nodeSubnets, ports, hostIp, warnings));
    }
    if (facts.firewallIncomplete()) {
      firewall.forEach(f -> warnings.add(f.field() + ": " + f.message()));
    } else {
      findings.addAll(firewall);
    }
    return findings;
  }

  static List<ProviderNetworkFinding> checkOverlaps(List<SubnetFact> subnets) {
    List<ProviderNetworkFinding> findings = new ArrayList<>();
    // The same subnet can be named by several fields, such as the zones of a GCP region.
    Map<String, SubnetFact> byId = new LinkedHashMap<>();
    for (SubnetFact subnet : subnets) {
      if (subnet.cidr() != null) {
        byId.putIfAbsent(subnet.id(), subnet);
      }
    }
    List<SubnetFact> distinct = new ArrayList<>(byId.values());
    for (int i = 0; i < distinct.size(); i++) {
      for (int j = 0; j < i; j++) {
        SubnetFact a = distinct.get(j);
        SubnetFact b = distinct.get(i);
        if (a.cidr().overlaps(b.cidr())) {
          findings.add(
              new ProviderNetworkFinding(
                  b.field(),
                  Check.CIDR_OVERLAP,
                  String.format(
                      "The CIDR %s of subnet %s overlaps the CIDR %s of subnet %s (%s)",
                      b.cidr(), b.id(), a.cidr(), a.id(), a.field())));
        }
      }
    }
    return findings;
  }

  private static List<ProviderNetworkFinding> checkNodePorts(
      List<SubnetFact> subnets, NetworkPorts ports, List<String> warnings) {
    List<SubnetFact> sources = subnets.stream().filter(s -> s.cidr() != null).toList();
    // Failing (source, target) pairs, by the rule set field and port that block them.
    Map<String, List<String>> denied = new LinkedHashMap<>();
    Set<String> seenTargets = new HashSet<>();
    for (SubnetFact target : subnets) {
      if (!seenTargets.add(target.id())) {
        continue;
      }
      for (Map.Entry<String, Integer> port : ports.betweenNodes().entrySet()) {
        for (SubnetFact source : distinctById(sources)) {
          // A security group or network tag of the nodes covers only the nodes of its own
          // network, and the VirtualNetwork tag the VNet and the VNets peered with it, and
          // maybe networks reached through a gateway or user-defined routes.
          boolean sameNetwork = source.network().equals(target.network());
          boolean inVnet = sameNetwork || target.peerNetworks().contains(source.network());
          TrafficSource traffic =
              new TrafficSource(
                  source.cidr(),
                  sameNetwork,
                  inVnet,
                  false,
                  !inVnet && target.vnetBeyondPeerings());
          for (RuleSet rules : target.ruleSets()) {
            Verdict verdict = evaluate(rules.rules(), port.getValue(), traffic);
            String key = rules.field() + "\n" + rules.name() + "\n" + port.getKey();
            String pair =
                String.format(
                    "from subnet %s (%s) to subnet %s", source.id(), source.cidr(), target.id());
            if (verdict == Verdict.DENY) {
              denied.computeIfAbsent(key, k -> new ArrayList<>()).add(pair);
            } else if (verdict == Verdict.UNKNOWN) {
              warnings.add(
                  String.format(
                      "%s: could not tell whether %s lets TCP port %d (%s) in %s, as %s",
                      rules.field(),
                      rules.name(),
                      port.getValue(),
                      port.getKey(),
                      pair,
                      UNRESOLVED_REASON));
            }
          }
        }
      }
    }
    List<ProviderNetworkFinding> findings = new ArrayList<>();
    for (Map.Entry<String, List<String>> entry : denied.entrySet()) {
      String[] key = entry.getKey().split("\n", 3);
      int portNumber = portNumber(ports, key[2]);
      findings.add(
          new ProviderNetworkFinding(
              key[0],
              Check.PORT,
              String.format(
                  "%s does not let the nodes in on TCP port %d (%s) %s",
                  key[1], portNumber, key[2], joinPairs(entry.getValue()))));
    }
    return findings;
  }

  private static List<ProviderNetworkFinding> checkHostRoutes(
      List<SubnetFact> subnets, Ipv4Cidr hostIp, List<String> warnings) {
    List<ProviderNetworkFinding> findings = new ArrayList<>();
    for (SubnetFact subnet : subnets) {
      if (subnet.hostRoute() == null || subnet.hostRoute().reach() == Reach.UNKNOWN) {
        warnings.add(
            String.format(
                "%s: could not tell whether the YBA host %s has a route to subnet %s%s",
                subnet.field(),
                hostIp,
                subnet.id(),
                subnet.hostRoute() == null ? "" : ": " + subnet.hostRoute().detail()));
      } else if (subnet.hostRoute().reach() == Reach.NOT_ROUTED) {
        findings.add(
            new ProviderNetworkFinding(
                subnet.field(),
                Check.YBA_CONNECTION,
                String.format(
                    "The YBA host %s has no route to subnet %s: %s",
                    hostIp, subnet.id(), subnet.hostRoute().detail())));
      }
    }
    return findings;
  }

  private static List<ProviderNetworkFinding> checkHostPorts(
      List<SubnetFact> subnets, NetworkPorts ports, Ipv4Cidr hostIp, List<String> warnings) {
    Map<String, List<String>> denied = new LinkedHashMap<>();
    for (SubnetFact subnet : distinctById(subnets)) {
      HostRoute route = subnet.hostRoute();
      // A host whose route is unknown may be in the VNet, or reached through a gateway or
      // user-defined routes, whose address spaces the VirtualNetwork tag covers too.
      TrafficSource traffic =
          new TrafficSource(
              hostIp,
              false,
              route != null && route.inVnet(),
              route != null && route.sameNetwork(),
              route == null || route.reach() == Reach.UNKNOWN);
      for (Map.Entry<String, Integer> port : ports.fromYba().entrySet()) {
        for (RuleSet rules : subnet.ruleSets()) {
          Verdict verdict = evaluate(rules.rules(), port.getValue(), traffic);
          if (verdict == Verdict.DENY) {
            denied
                .computeIfAbsent(
                    rules.field() + "\n" + rules.name() + "\n" + subnet.id(),
                    k -> new ArrayList<>())
                .add(port.getValue() + " (" + port.getKey() + ")");
          } else if (verdict == Verdict.UNKNOWN) {
            warnings.add(
                String.format(
                    "%s: could not tell whether %s lets the YBA host %s in on TCP port %d (%s),"
                        + " as %s, or a rule for the nodes' own security group or tag, or for the"
                        + " VirtualNetwork tag, may include the host",
                    rules.field(),
                    rules.name(),
                    hostIp,
                    port.getValue(),
                    port.getKey(),
                    UNRESOLVED_REASON));
          }
        }
      }
    }
    List<ProviderNetworkFinding> findings = new ArrayList<>();
    for (Map.Entry<String, List<String>> entry : denied.entrySet()) {
      String[] key = entry.getKey().split("\n", 3);
      findings.add(
          new ProviderNetworkFinding(
              key[0],
              Check.YBA_CONNECTION,
              String.format(
                  "%s does not let the YBA host %s in on TCP port(s) %s of the nodes in subnet %s",
                  key[1], hostIp, String.join(", ", entry.getValue()), key[2])));
    }
    return findings;
  }

  /**
   * Evaluates inbound rules for TCP traffic to {@code port} from {@code source}, by priority: the
   * first rule that matches decides. A deny rule matches when its sources overlap the traffic's, an
   * allow rule only when its sources cover all of it. No matching rule denies.
   */
  static Verdict evaluate(List<IngressRule> rules, int port, TrafficSource source) {
    // A rule with a source YBA can't resolve may or may not match: it makes the decision of a
    // later rule, or the default deny, unknown.
    boolean unresolvedAllow = false;
    boolean unresolvedDeny = false;
    List<IngressRule> sorted =
        rules.stream()
            .sorted(
                Comparator.comparingInt(IngressRule::priority)
                    // GCP: at equal priority, deny rules win.
                    .thenComparing(IngressRule::allow))
            .toList();
    for (IngressRule rule : sorted) {
      if (!rule.appliesToPort(port)) {
        continue;
      }
      Set<Source> tokens = rule.sourceTokens();
      boolean unresolved =
          tokens.contains(Source.UNRESOLVED)
              || (source.maybeNode() && tokens.contains(Source.NODES))
              || (source.vnetUnknown() && tokens.contains(Source.VNET));
      if (rule.allow()) {
        if (covers(rule, source)) {
          return unresolvedDeny ? Verdict.UNKNOWN : Verdict.ALLOW;
        }
        unresolvedAllow |= unresolved;
      } else {
        if (covers(rule, source)
            || rule.sources().stream().anyMatch(c -> c.overlaps(source.cidr()))) {
          return unresolvedAllow ? Verdict.UNKNOWN : Verdict.DENY;
        }
        unresolvedDeny |= unresolved;
      }
    }
    return unresolvedAllow ? Verdict.UNKNOWN : Verdict.DENY;
  }

  private static boolean covers(IngressRule rule, TrafficSource source) {
    Set<Source> tokens = rule.sourceTokens();
    return tokens.contains(Source.ANY)
        || (source.node() && tokens.contains(Source.NODES))
        || (source.inVnet() && tokens.contains(Source.VNET))
        || rule.sources().stream().anyMatch(c -> c.contains(source.cidr()));
  }

  private static List<SubnetFact> distinctById(List<SubnetFact> subnets) {
    Map<String, SubnetFact> byId = new LinkedHashMap<>();
    subnets.forEach(s -> byId.putIfAbsent(s.id(), s));
    return new ArrayList<>(byId.values());
  }

  private static int portNumber(NetworkPorts ports, String name) {
    return ports.betweenNodes().get(name);
  }

  private static String joinPairs(List<String> pairs) {
    if (pairs.size() <= MAX_PAIRS_IN_MESSAGE) {
      return String.join(", ", pairs);
    }
    return String.join(", ", pairs.subList(0, MAX_PAIRS_IN_MESSAGE))
        + String.format(" and %d more", pairs.size() - MAX_PAIRS_IN_MESSAGE);
  }
}
