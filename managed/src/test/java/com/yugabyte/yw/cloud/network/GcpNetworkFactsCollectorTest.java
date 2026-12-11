// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.cloud.network;

import static org.junit.Assert.assertEquals;
import static org.mockito.ArgumentMatchers.anyString;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.when;

import com.google.api.services.compute.model.Network;
import com.google.api.services.compute.model.NetworkPeering;
import com.google.api.services.compute.model.Route;
import com.yugabyte.yw.cloud.gcp.GCPProjectApiClient;
import com.yugabyte.yw.cloud.gcp.GCPProjectApiClientFactory;
import com.yugabyte.yw.cloud.network.NetworkFacts.Reach;
import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.common.CloudQueryHelper;
import java.util.List;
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
                new Route().setName("default-internet").setDestRange("0.0.0.0/0"),
                new Route()
                    .setName("to-yba")
                    .setDestRange("10.9.0.0/16")
                    .setNextHopVpnTunnel("tunnel-1")));
    assertEquals(Reach.ROUTED, reach("proj", "db"));
  }

  @Test
  public void failedReadIsUnknown() throws Exception {
    hostIn("yba-proj", "yba-net");
    when(client.getNetwork(anyString(), anyString())).thenThrow(new java.io.IOException("403"));
    assertEquals(Reach.UNKNOWN, reach("proj", "db"));
  }
}
