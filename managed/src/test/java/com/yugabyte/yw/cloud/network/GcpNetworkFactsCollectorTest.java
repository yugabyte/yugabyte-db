// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.cloud.network;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyString;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.when;

import api.v2.mappers.ProviderValidationMapper;
import api.v2.models.GcpProviderNetworkRegion;
import api.v2.models.GcpProviderNetworkSpec;
import api.v2.models.ProviderNetworkCloud;
import com.google.api.services.compute.model.Firewall;
import com.google.api.services.compute.model.Network;
import com.google.api.services.compute.model.NetworkPeering;
import com.google.api.services.compute.model.Route;
import com.google.api.services.compute.model.Router;
import com.google.api.services.compute.model.RouterBgpPeer;
import com.google.api.services.compute.model.Subnetwork;
import com.yugabyte.yw.cloud.gcp.GCPProjectApiClient;
import com.yugabyte.yw.cloud.gcp.GCPProjectApiClientFactory;
import com.yugabyte.yw.cloud.network.NetworkFacts.Reach;
import com.yugabyte.yw.cloud.network.NetworkFacts.SubnetFact;
import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.common.CloudQueryHelper;
import com.yugabyte.yw.models.Provider;
import java.util.List;
import java.util.Set;
import java.util.UUID;
import org.junit.Before;
import org.junit.Test;
import play.libs.Json;

/** How the YBA host's GCP network reaches the provider's network. */
public class GcpNetworkFactsCollectorTest {

  private static final Ipv4Cidr HOST = Ipv4Cidr.parse("10.9.0.5").get();

  private GCPProjectApiClient client;
  private CloudQueryHelper cloudQueryHelper;
  private GcpNetworkFactsCollector collector;

  @Before
  public void setUp() throws Exception {
    client = mock(GCPProjectApiClient.class);
    cloudQueryHelper = mock(CloudQueryHelper.class);
    collector =
        new GcpNetworkFactsCollector(mock(GCPProjectApiClientFactory.class), cloudQueryHelper);
    when(client.getNetwork(anyString(), anyString())).thenReturn(new Network().setName("db"));
    when(client.getRoutes(anyString(), anyString())).thenReturn(List.of());
  }

  private void hostIn(String project, String network) {
    when(cloudQueryHelper.getCurrentHostInfo(CloudType.gcp))
        .thenReturn(Json.newObject().put("project", project).put("network", network));
  }

  private Reach reach(String project, String network) {
    return collector.hostRoute(client, project, network, HOST).reach();
  }

  @Test
  public void sameNetworkOfTheSameProject() {
    hostIn("proj", "default");
    assertEquals(Reach.ROUTED, reach("proj", "default"));
    assertTrue(collector.hostRoute(client, "proj", "default", HOST).sameNetwork());
  }

  @Test
  public void networkOfTheSameNameInAnotherProjectIsUnknown() throws Exception {
    hostIn("yba-proj", "default");
    // The network's own subnet route and default route contain the host's address, as the other
    // network uses the same ranges, but don't reach it.
    when(client.getRoutes(anyString(), anyString()))
        .thenReturn(
            List.of(
                new Route()
                    .setName("default-route-subnet")
                    .setDestRange("10.9.0.0/20")
                    .setNextHopNetwork("projects/proj/global/networks/default"),
                new Route()
                    .setName("default-internet")
                    .setDestRange("0.0.0.0/0")
                    .setNextHopGateway("projects/proj/global/gateways/default-internet-gateway")));
    assertEquals(Reach.UNKNOWN, reach("proj", "default"));
  }

  @Test
  public void peerings() throws Exception {
    hostIn("yba-proj", "yba-net");
    String url = "https://www.googleapis.com/compute/v1/projects/%s/global/networks/yba-net";
    when(client.getNetwork(anyString(), anyString()))
        .thenReturn(
            new Network()
                .setPeerings(
                    List.of(
                        new NetworkPeering()
                            .setName("to-yba")
                            .setState("ACTIVE")
                            .setNetwork(String.format(url, "yba-proj")))));
    assertEquals(Reach.ROUTED, reach("proj", "db"));

    when(client.getNetwork(anyString(), anyString()))
        .thenReturn(
            new Network()
                .setPeerings(
                    List.of(
                        new NetworkPeering()
                            .setName("to-other")
                            .setState("ACTIVE")
                            .setNetwork(String.format(url, "other-proj")))));
    assertEquals(Reach.UNKNOWN, reach("proj", "db"));

    when(client.getNetwork(anyString(), anyString()))
        .thenReturn(
            new Network()
                .setPeerings(
                    List.of(
                        new NetworkPeering()
                            .setName("to-yba")
                            .setState("INACTIVE")
                            .setNetwork(String.format(url, "yba-proj")))));
    assertEquals(Reach.NOT_ROUTED, reach("proj", "db"));
  }

  @Test
  public void routeToTheHost() throws Exception {
    hostIn("yba-proj", "yba-net");
    when(client.getRoutes(anyString(), anyString()))
        .thenReturn(
            List.of(
                new Route()
                    .setName("default-internet")
                    .setDestRange("0.0.0.0/0")
                    .setNextHopGateway("default-internet-gateway"),
                new Route()
                    .setName("to-yba")
                    .setDestRange("10.9.0.0/16")
                    .setNextHopVpnTunnel("tunnel-1")));
    assertEquals(Reach.ROUTED, reach("proj", "db"));
  }

  @Test
  public void defaultRouteToAVpnTunnelIsARouteToTheHost() throws Exception {
    hostIn("yba-proj", "yba-net");
    when(client.getRoutes(anyString(), anyString()))
        .thenReturn(
            List.of(
                new Route()
                    .setName("all-to-onprem")
                    .setDestRange("0.0.0.0/0")
                    .setNextHopVpnTunnel("tunnel-1")));
    assertEquals(Reach.ROUTED, reach("proj", "db"));
  }

  @Test
  public void defaultRouteToTheInternetGatewayIsNotARouteToTheHost() throws Exception {
    hostIn("yba-proj", "yba-net");
    when(client.getRoutes(anyString(), anyString()))
        .thenReturn(
            List.of(
                new Route()
                    .setName("default-internet")
                    .setDestRange("0.0.0.0/0")
                    .setNextHopGateway("default-internet-gateway")));
    assertEquals(Reach.NOT_ROUTED, reach("proj", "db"));
  }

  @Test
  public void defaultNodeTagOnlyWithoutCustomTags() {
    assertEquals(Set.of("cluster-server"), GcpNetworkFactsCollector.nodeTags(null));
    assertEquals(Set.of("cluster-server"), GcpNetworkFactsCollector.nodeTags(" , "));
    assertEquals(Set.of("yb", "db"), GcpNetworkFactsCollector.nodeTags("yb, db"));
    // A rule for cluster-server only doesn't apply to nodes that have custom tags.
    Firewall defaultOnly =
        new Firewall()
            .setName("allow-default")
            .setTargetTags(List.of("cluster-server"))
            .setSourceRanges(List.of("10.9.0.0/16"))
            .setAllowed(List.of(new Firewall.Allowed().setIPProtocol("all")));
    assertTrue(
        GcpNetworkFactsCollector.toRules(defaultOnly, GcpNetworkFactsCollector.nodeTags("yb"))
            .isEmpty());
    assertEquals(
        1,
        GcpNetworkFactsCollector.toRules(defaultOnly, GcpNetworkFactsCollector.nodeTags(null))
            .size());
  }

  @Test
  public void cloudRouterWithBgpSessionsMakesAMissingRouteUnknown() throws Exception {
    hostIn("yba-proj", "yba-net");
    String networkUrl = "https://www.googleapis.com/compute/v1/projects/proj/global/networks/%s";
    // A Cloud Router for Cloud NAT only, and one with BGP sessions in another network.
    when(client.getRouters(anyString()))
        .thenReturn(
            List.of(
                new Router().setName("nat").setNetwork(String.format(networkUrl, "db")),
                new Router()
                    .setName("vpn")
                    .setNetwork(String.format(networkUrl, "other"))
                    .setBgpPeers(List.of(new RouterBgpPeer().setName("peer")))));
    assertEquals(Reach.NOT_ROUTED, reach("proj", "db"));

    when(client.getRouters(anyString()))
        .thenReturn(
            List.of(
                new Router()
                    .setName("vpn")
                    .setNetwork(String.format(networkUrl, "db"))
                    .setBgpPeers(List.of(new RouterBgpPeer().setName("peer")))));
    assertEquals(Reach.UNKNOWN, reach("proj", "db"));
  }

  @Test
  public void subnetsOfTheSameNameInTwoRegionsAreDistinct() throws Exception {
    GCPProjectApiClientFactory factory = mock(GCPProjectApiClientFactory.class);
    when(factory.getClient(any())).thenReturn(client);
    when(client.getSubnetwork(anyString(), eq("us-west1"), eq("default")))
        .thenReturn(new Subnetwork().setIpCidrRange("10.138.0.0/20"));
    when(client.getSubnetwork(anyString(), eq("us-east1"), eq("default")))
        .thenReturn(new Subnetwork().setIpCidrRange("10.142.0.0/20"));
    Provider provider =
        ProviderValidationMapper.toV1Provider(
            UUID.randomUUID(),
            new GcpProviderNetworkSpec()
                .cloud(ProviderNetworkCloud.ProviderNetworkCloudGcp)
                .project("proj")
                .network("auto")
                .regions(
                    List.of(
                        new GcpProviderNetworkRegion().code("us-west1").subnet("default"),
                        new GcpProviderNetworkRegion().code("us-east1").subnet("default"))));
    NetworkFacts facts =
        new GcpNetworkFactsCollector(factory, cloudQueryHelper).collect(provider, null);
    assertEquals(
        List.of("us-west1/default", "us-east1/default"),
        facts.subnets().stream().map(SubnetFact::id).toList());
    // One network: the nodes' tags cover the nodes of every region.
    assertEquals(facts.subnets().get(0).network(), facts.subnets().get(1).network());
  }

  @Test
  public void failedReadIsUnknown() throws Exception {
    hostIn("yba-proj", "yba-net");
    when(client.getNetwork(anyString(), anyString())).thenThrow(new java.io.IOException("403"));
    assertEquals(Reach.UNKNOWN, reach("proj", "db"));
    assertFalse(collector.hostRoute(client, "proj", "db", HOST).sameNetwork());
    // A host network of the same name, in another project or not, may be the provider's.
    hostIn("yba-proj", "db");
    assertTrue(collector.hostRoute(client, "proj", "db", HOST).sameNetwork());
  }
}
