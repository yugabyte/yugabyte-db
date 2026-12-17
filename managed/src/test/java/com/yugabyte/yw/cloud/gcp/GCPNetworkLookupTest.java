// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.cloud.gcp;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyLong;
import static org.mockito.ArgumentMatchers.anyString;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;

import com.google.api.client.googleapis.json.GoogleJsonError;
import com.google.api.client.googleapis.json.GoogleJsonResponseException;
import com.google.api.client.http.HttpHeaders;
import com.google.api.client.http.HttpResponseException;
import com.google.api.services.compute.Compute;
import com.google.api.services.compute.model.Firewall;
import com.google.api.services.compute.model.FirewallList;
import com.google.api.services.compute.model.Network;
import com.google.api.services.compute.model.NetworkList;
import com.google.api.services.compute.model.Subnetwork;
import com.google.api.services.compute.model.SubnetworkAggregatedList;
import com.google.api.services.compute.model.SubnetworkList;
import com.google.api.services.compute.model.SubnetworksScopedList;
import com.yugabyte.yw.cloud.CloudNetworkLookup;
import com.yugabyte.yw.cloud.CloudNetworkLookup.ListError;
import com.yugabyte.yw.cloud.CloudNetworkLookup.NetworkDetails;
import com.yugabyte.yw.cloud.CloudNetworkLookup.Page;
import com.yugabyte.yw.cloud.CloudNetworkLookup.Scope;
import com.yugabyte.yw.cloud.CloudNetworkLookup.Subnet;
import com.yugabyte.yw.common.PlatformServiceException;
import java.io.IOException;
import java.util.List;
import java.util.Map;
import org.junit.Before;
import org.junit.Test;
import org.mockito.ArgumentCaptor;

public class GCPNetworkLookupTest {
  private static final String PROJECT = "host-proj";
  private static final String NET_URL =
      "https://www.googleapis.com/compute/v1/projects/host-proj/global/networks/yb-net";
  private static final String OTHER_URL =
      "https://www.googleapis.com/compute/v1/projects/host-proj/global/networks/other";

  private Compute compute;
  private Compute.Networks networks;
  private Compute.Networks.List networksList;
  private Compute.Networks.Get networksGet;
  private Compute.Subnetworks subnetworks;
  private Compute.Firewalls.List firewallsList;
  private GCPNetworkLookup lookup;

  @Before
  public void setUp() throws IOException {
    compute = mock(Compute.class);
    networks = mock(Compute.Networks.class);
    networksList = mock(Compute.Networks.List.class);
    networksGet = mock(Compute.Networks.Get.class);
    subnetworks = mock(Compute.Subnetworks.class);
    when(compute.networks()).thenReturn(networks);
    when(compute.subnetworks()).thenReturn(subnetworks);
    when(networks.list(PROJECT)).thenReturn(networksList);
    when(networksList.setMaxResults(anyLong())).thenReturn(networksList);
    when(networksList.setPageToken(any())).thenReturn(networksList);
    when(networks.get(PROJECT, "yb-net")).thenReturn(networksGet);
    when(networksGet.execute()).thenReturn(new Network().setName("yb-net").setSelfLink(NET_URL));
    Compute.Firewalls firewalls = mock(Compute.Firewalls.class);
    firewallsList = mock(Compute.Firewalls.List.class);
    when(compute.firewalls()).thenReturn(firewalls);
    when(firewalls.list(PROJECT)).thenReturn(firewallsList);
    when(firewallsList.setFilter(anyString())).thenReturn(firewallsList);
    when(firewallsList.setMaxResults(anyLong())).thenReturn(firewallsList);
    when(firewallsList.setPageToken(any())).thenReturn(firewallsList);
    when(firewallsList.execute()).thenReturn(new FirewallList());
    // Reads the lists on the test thread.
    lookup =
        new GCPNetworkLookup(Runnable::run) {
          @Override
          protected Compute compute() {
            return compute;
          }
        };
  }

  private static Scope scope(String region) {
    return Scope.builder().project(PROJECT).region(region).build();
  }

  private static Subnetwork subnet(String name, String region, String network, String cidr) {
    return new Subnetwork()
        .setName(name)
        .setRegion("https://www.googleapis.com/compute/v1/projects/host-proj/regions/" + region)
        .setNetwork(network)
        .setIpCidrRange(cidr);
  }

  @Test
  public void listNetworksFiltersByRegionOfSubnets() throws IOException {
    when(networksList.execute())
        .thenReturn(
            new NetworkList()
                .setItems(
                    List.of(
                        new Network()
                            .setName("yb-net")
                            .setSubnetworks(
                                List.of(
                                    "https://www.googleapis.com/compute/v1/projects/host-proj"
                                        + "/regions/us-west1/subnetworks/a"))))
                .setNextPageToken("t1"))
        .thenReturn(
            new NetworkList()
                .setItems(
                    List.of(
                        new Network()
                            .setName("legacy")
                            .setIPv4Range("10.240.0.0/16")
                            .setSubnetworks(null),
                        new Network()
                            .setName("east-only")
                            .setSubnetworks(
                                List.of(
                                    "https://www.googleapis.com/compute/v1/projects/host-proj"
                                        + "/regions/us-east1/subnetworks/b")))));

    Page<CloudNetworkLookup.Network> page = lookup.listNetworks(scope("us-west1"));

    assertFalse(page.isTruncated());
    assertEquals(
        List.of(new CloudNetworkLookup.Network("yb-net", "yb-net", List.of(), null, null)),
        page.getItems());
    verify(networksList).setPageToken("t1");
  }

  @Test
  public void listNetworksWithoutRegionKeepsLegacyRange() throws IOException {
    when(networksList.execute())
        .thenReturn(
            new NetworkList()
                .setItems(List.of(new Network().setName("legacy").setIPv4Range("10.240.0.0/16"))));

    Page<CloudNetworkLookup.Network> page = lookup.listNetworks(scope(null));

    assertEquals(
        List.of(
            new CloudNetworkLookup.Network(
                "legacy", "legacy", List.of("10.240.0.0/16"), null, null)),
        page.getItems());
  }

  @Test
  public void projectIsRequired() {
    PlatformServiceException e =
        assertThrows(
            PlatformServiceException.class, () -> lookup.listNetworks(Scope.builder().build()));
    assertEquals(400, e.getHttpStatus());
    assertEquals("The GCP project of the YBA host could not be found: set project", e.getMessage());
  }

  @Test
  public void listSubnetsInRegion() throws IOException {
    Compute.Subnetworks.List list = mock(Compute.Subnetworks.List.class);
    when(subnetworks.list(PROJECT, "us-west1")).thenReturn(list);
    when(list.setFilter(anyString())).thenReturn(list);
    when(list.setMaxResults(anyLong())).thenReturn(list);
    when(list.setPageToken(any())).thenReturn(list);
    when(list.execute())
        .thenReturn(
            new SubnetworkList()
                .setItems(
                    List.of(
                        subnet("yb-west", "us-west1", NET_URL, "10.0.1.0/24"),
                        // A server that ignored the filter.
                        subnet("not-ours", "us-west1", OTHER_URL, "10.9.0.0/24"))));

    Page<Subnet> page = lookup.getNetworkDetails(scope("us-west1"), "yb-net").getSubnets();

    assertEquals(
        List.of(new Subnet("yb-west", "yb-west", "us-west1", null, "10.0.1.0/24")),
        page.getItems());
    ArgumentCaptor<String> filter = ArgumentCaptor.forClass(String.class);
    verify(list).setFilter(filter.capture());
    assertEquals("network = \"" + NET_URL + "\"", filter.getValue());
  }

  @Test
  public void listSubnetsInAllRegions() throws IOException {
    Compute.Subnetworks.AggregatedList list = mock(Compute.Subnetworks.AggregatedList.class);
    when(subnetworks.aggregatedList(PROJECT)).thenReturn(list);
    when(list.setFilter(anyString())).thenReturn(list);
    when(list.setMaxResults(anyLong())).thenReturn(list);
    when(list.setPageToken(any())).thenReturn(list);
    when(list.execute())
        .thenReturn(
            new SubnetworkAggregatedList()
                .setItems(
                    Map.of(
                        "regions/us-west1",
                        new SubnetworksScopedList()
                            .setSubnetworks(
                                List.of(subnet("yb-west", "us-west1", NET_URL, "10.0.1.0/24"))),
                        "regions/us-east1",
                        new SubnetworksScopedList()
                            .setSubnetworks(
                                List.of(subnet("yb-east", "us-east1", NET_URL, "10.0.2.0/24"))),
                        "regions/europe-west1",
                        new SubnetworksScopedList())));

    Page<Subnet> page = lookup.getNetworkDetails(scope(null), "yb-net").getSubnets();

    assertEquals(
        List.of(
            new Subnet("yb-east", "yb-east", "us-east1", null, "10.0.2.0/24"),
            new Subnet("yb-west", "yb-west", "us-west1", null, "10.0.1.0/24")),
        page.getItems());
  }

  @Test
  public void missingNetworkIsNotFound() throws IOException {
    when(networks.get(PROJECT, "nope")).thenReturn(networksGet);
    when(networksGet.execute())
        .thenThrow(
            new GoogleJsonResponseException(
                new HttpResponseException.Builder(404, "Not Found", new HttpHeaders()), null));

    PlatformServiceException e =
        assertThrows(
            PlatformServiceException.class,
            () -> lookup.getNetworkDetails(scope("us-west1"), "nope"));
    assertEquals(404, e.getHttpStatus());
    verify(subnetworks, never()).list(anyString(), anyString());
  }

  @Test
  public void permissionDeniedIsBadGateway() throws IOException {
    when(networksList.execute())
        .thenThrow(
            new GoogleJsonResponseException(
                new HttpResponseException.Builder(403, "Forbidden", new HttpHeaders()), null));

    PlatformServiceException e =
        assertThrows(PlatformServiceException.class, () -> lookup.listNetworks(scope(null)));
    assertEquals(502, e.getHttpStatus());
  }

  @Test
  public void networkDetailsHaveFirewallTagsAndNoSecurityGroups() throws IOException {
    Compute.Subnetworks.AggregatedList subnetList = mock(Compute.Subnetworks.AggregatedList.class);
    when(subnetworks.aggregatedList(PROJECT)).thenReturn(subnetList);
    when(subnetList.setFilter(anyString())).thenReturn(subnetList);
    when(subnetList.setMaxResults(anyLong())).thenReturn(subnetList);
    when(subnetList.setPageToken(any())).thenReturn(subnetList);
    when(subnetList.execute()).thenReturn(new SubnetworkAggregatedList());
    when(firewallsList.execute())
        .thenReturn(
            new FirewallList()
                .setItems(
                    List.of(
                        new Firewall().setNetwork(NET_URL).setTargetTags(List.of("yb-db", "ssh")),
                        new Firewall().setNetwork(NET_URL).setTargetTags(List.of("yb-db")),
                        new Firewall().setNetwork(NET_URL),
                        new Firewall()
                            .setNetwork(NET_URL)
                            .setDisabled(true)
                            .setTargetTags(List.of("disabled-only")),
                        new Firewall().setNetwork(OTHER_URL).setTargetTags(List.of("web")))));

    NetworkDetails details = lookup.getNetworkDetails(scope(null), "yb-net");

    assertEquals(
        new CloudNetworkLookup.Network("yb-net", "yb-net", List.of(), null, null),
        details.getNetwork());
    assertEquals(List.of("ssh", "yb-db"), details.getFirewallTags().getItems());
    assertFalse(details.getFirewallTags().isTruncated());
    assertEquals(Page.empty(), details.getSecurityGroups());
  }

  @Test
  public void deniedFirewallRulesKeepTheSubnets() throws IOException {
    Compute.Subnetworks.List subnetList = mock(Compute.Subnetworks.List.class);
    when(subnetworks.list(PROJECT, "us-west1")).thenReturn(subnetList);
    when(subnetList.setFilter(anyString())).thenReturn(subnetList);
    when(subnetList.setMaxResults(anyLong())).thenReturn(subnetList);
    when(subnetList.setPageToken(any())).thenReturn(subnetList);
    when(subnetList.execute())
        .thenReturn(
            new SubnetworkList()
                .setItems(List.of(subnet("yb-west", "us-west1", NET_URL, "10.0.1.0/24"))));
    when(firewallsList.execute())
        .thenThrow(
            new GoogleJsonResponseException(
                new HttpResponseException.Builder(403, "Forbidden", new HttpHeaders()), null));

    NetworkDetails details = lookup.getNetworkDetails(scope("us-west1"), "yb-net");

    assertEquals(1, details.getSubnets().getItems().size());
    assertEquals(0, details.getFirewallTags().getItems().size());
    assertEquals(ListError.PERMISSION_DENIED, details.getFirewallTags().getError().getCode());
  }

  private static GoogleJsonResponseException forbidden(String reason) {
    GoogleJsonError.ErrorInfo info = new GoogleJsonError.ErrorInfo();
    info.setReason(reason);
    GoogleJsonError details = new GoogleJsonError();
    details.setCode(403);
    details.setMessage(reason);
    details.setErrors(List.of(info));
    return new GoogleJsonResponseException(
        new HttpResponseException.Builder(403, "Forbidden", new HttpHeaders()), details);
  }

  private void stubNoSubnets() throws IOException {
    Compute.Subnetworks.List subnetList = mock(Compute.Subnetworks.List.class);
    when(subnetworks.list(PROJECT, "us-west1")).thenReturn(subnetList);
    when(subnetList.setFilter(anyString())).thenReturn(subnetList);
    when(subnetList.setMaxResults(anyLong())).thenReturn(subnetList);
    when(subnetList.setPageToken(any())).thenReturn(subnetList);
    when(subnetList.execute()).thenReturn(new SubnetworkList());
  }

  @Test
  public void insufficientPermissionsIsListError() throws IOException {
    stubNoSubnets();
    when(firewallsList.execute()).thenThrow(forbidden("insufficientPermissions"));

    NetworkDetails details = lookup.getNetworkDetails(scope("us-west1"), "yb-net");

    assertEquals(ListError.PERMISSION_DENIED, details.getFirewallTags().getError().getCode());
    assertEquals("insufficientPermissions", details.getFirewallTags().getError().getMessage());
  }

  @Test
  public void rateLimitIsBadGateway() throws IOException {
    stubNoSubnets();
    when(firewallsList.execute()).thenThrow(forbidden("rateLimitExceeded"));

    PlatformServiceException e =
        assertThrows(
            PlatformServiceException.class,
            () -> lookup.getNetworkDetails(scope("us-west1"), "yb-net"));
    assertEquals(502, e.getHttpStatus());
    assertTrue(e.getMessage(), e.getMessage().startsWith("GCP lookup of firewall rules failed"));
  }

  @Test
  public void otherListFailureIsBadGateway() throws IOException {
    Compute.Subnetworks.List subnetList = mock(Compute.Subnetworks.List.class);
    when(subnetworks.list(PROJECT, "us-west1")).thenReturn(subnetList);
    when(subnetList.setFilter(anyString())).thenReturn(subnetList);
    when(subnetList.setMaxResults(anyLong())).thenReturn(subnetList);
    when(subnetList.setPageToken(any())).thenReturn(subnetList);
    when(subnetList.execute()).thenThrow(new java.net.SocketTimeoutException("read timed out"));

    PlatformServiceException e =
        assertThrows(
            PlatformServiceException.class,
            () -> lookup.getNetworkDetails(scope("us-west1"), "yb-net"));
    assertEquals(502, e.getHttpStatus());
  }
}
