// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.cloud.azu;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;

import com.azure.core.http.HttpResponse;
import com.azure.core.http.rest.PagedIterable;
import com.azure.core.management.exception.ManagementError;
import com.azure.core.management.exception.ManagementException;
import com.azure.resourcemanager.AzureResourceManager;
import com.azure.resourcemanager.network.fluent.models.SubnetInner;
import com.azure.resourcemanager.network.models.Network;
import com.azure.resourcemanager.network.models.NetworkSecurityGroup;
import com.azure.resourcemanager.network.models.NetworkSecurityGroups;
import com.azure.resourcemanager.network.models.Networks;
import com.azure.resourcemanager.network.models.Subnet;
import com.yugabyte.yw.cloud.CloudNetworkLookup;
import com.yugabyte.yw.cloud.CloudNetworkLookup.ListError;
import com.yugabyte.yw.cloud.CloudNetworkLookup.NetworkDetails;
import com.yugabyte.yw.cloud.CloudNetworkLookup.Page;
import com.yugabyte.yw.cloud.CloudNetworkLookup.Scope;
import com.yugabyte.yw.cloud.CloudNetworkLookup.SecurityGroup;
import com.yugabyte.yw.common.PlatformServiceException;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import org.junit.Before;
import org.junit.Test;

public class AZUNetworkLookupTest {
  private static final String SUB = "sub-1";

  private AZUClientFactory factory;
  private AzureResourceManager azure;
  private Networks networks;
  private NetworkSecurityGroups nsgs;
  private AZUNetworkLookup lookup;

  @Before
  public void setUp() {
    factory = mock(AZUClientFactory.class);
    azure = mock(AzureResourceManager.class);
    networks = mock(Networks.class);
    nsgs = mock(NetworkSecurityGroups.class);
    when(factory.getHostResourceManager(SUB)).thenReturn(azure);
    when(azure.networks()).thenReturn(networks);
    when(azure.networkSecurityGroups()).thenReturn(nsgs);
    PagedIterable<NetworkSecurityGroup> noNsgs = paged(List.of());
    when(nsgs.list()).thenReturn(noNsgs);
    PagedIterable<NetworkSecurityGroup> noNsgsInRg = paged(List.of());
    when(nsgs.listByResourceGroup(org.mockito.ArgumentMatchers.anyString())).thenReturn(noNsgsInRg);
    lookup = new AZUNetworkLookup(factory);
  }

  @SuppressWarnings("unchecked")
  private static <T> PagedIterable<T> paged(List<T> items) {
    PagedIterable<T> paged = mock(PagedIterable.class);
    when(paged.iterator()).thenAnswer(inv -> items.iterator());
    return paged;
  }

  private static Network vnet(String name, String region, String rg, Map<String, Subnet> subnets) {
    Network vnet = mock(Network.class);
    when(vnet.name()).thenReturn(name);
    when(vnet.regionName()).thenReturn(region);
    when(vnet.resourceGroupName()).thenReturn(rg);
    when(vnet.addressSpaces()).thenReturn(List.of("10.0.0.0/16"));
    when(vnet.subnets()).thenReturn(subnets);
    return vnet;
  }

  private static Subnet subnet(String name, String cidr) {
    Subnet s = mock(Subnet.class);
    when(s.name()).thenReturn(name);
    when(s.addressPrefix()).thenReturn(cidr);
    return s;
  }

  private static NetworkSecurityGroup nsg(String name, String region, String rg) {
    NetworkSecurityGroup nsg = mock(NetworkSecurityGroup.class);
    when(nsg.name()).thenReturn(name);
    when(nsg.regionName()).thenReturn(region);
    when(nsg.resourceGroupName()).thenReturn(rg);
    return nsg;
  }

  private static Scope scope(String region, String rg) {
    return Scope.builder().subscriptionId(SUB).region(region).resourceGroup(rg).build();
  }

  @Test
  public void listNetworksInRegion() {
    Network east = vnet("yb-vnet", "eastus", "net-rg", Map.of());
    Network west = vnet("west-vnet", "westus2", "net-rg", Map.of());
    PagedIterable<Network> all = paged(List.of(west, east));
    when(networks.list()).thenReturn(all);

    // Region names are compared without case or spaces.
    Page<CloudNetworkLookup.Network> page = lookup.listNetworks(scope("East US", null));

    assertEquals(
        List.of(
            new CloudNetworkLookup.Network(
                "yb-vnet", "yb-vnet", List.of("10.0.0.0/16"), "eastus", "net-rg")),
        page.getItems());
  }

  @Test
  public void listNetworksOfResourceGroup() {
    Network east = vnet("yb-vnet", "eastus", "net-rg", Map.of());
    PagedIterable<Network> inRg = paged(List.of(east));
    when(networks.listByResourceGroup("net-rg")).thenReturn(inRg);

    Page<CloudNetworkLookup.Network> page = lookup.listNetworks(scope(null, "net-rg"));

    assertEquals(1, page.getItems().size());
    verify(networks, never()).list();
  }

  @Test
  public void subscriptionIsRequired() {
    PlatformServiceException e =
        assertThrows(
            PlatformServiceException.class, () -> lookup.listNetworks(Scope.builder().build()));
    assertEquals(400, e.getHttpStatus());
    assertEquals(
        "The Azure subscription of the YBA host could not be found: set subscription_id",
        e.getMessage());
  }

  @Test
  public void regionScanStopsAtBoundAndIsTruncated() {
    AZUNetworkLookup bounded = new AZUNetworkLookup(factory, 2);
    PagedIterable<Network> all =
        paged(
            List.of(
                vnet("w1", "westus2", "rg", Map.of()),
                vnet("w2", "westus2", "rg", Map.of()),
                vnet("yb-vnet", "eastus", "rg", Map.of())));
    when(networks.list()).thenReturn(all);

    Page<CloudNetworkLookup.Network> page = bounded.listNetworks(scope("eastus", null));

    assertEquals(0, page.getItems().size());
    assertTrue(page.isTruncated());
  }

  @Test
  public void scanWithinBoundIsNotTruncated() {
    AZUNetworkLookup bounded = new AZUNetworkLookup(factory, 2);
    PagedIterable<Network> all =
        paged(List.of(vnet("w1", "westus2", "rg", Map.of()), vnet("e1", "eastus", "rg", Map.of())));
    when(networks.list()).thenReturn(all);

    Page<CloudNetworkLookup.Network> page = bounded.listNetworks(scope("eastus", null));

    assertEquals(1, page.getItems().size());
    assertFalse(page.isTruncated());
  }

  @Test
  public void nsgsComeFromTheVnetResourceGroup() {
    Network vnet = vnet("yb-vnet", "eastus", "net-rg", Map.of());
    PagedIterable<Network> all = paged(List.of(vnet));
    when(networks.list()).thenReturn(all);
    PagedIterable<NetworkSecurityGroup> inRg = paged(List.of(nsg("yb-nsg", "eastus", "net-rg")));
    when(nsgs.listByResourceGroup("net-rg")).thenReturn(inRg);

    // No resource_group: the VNet is found in the subscription, its NSGs in its group.
    NetworkDetails details = lookup.getNetworkDetails(scope(null, null), "yb-vnet");

    assertEquals(
        List.of(new SecurityGroup("yb-nsg", "yb-nsg", null, "eastus", "net-rg")),
        details.getSecurityGroups().getItems());
    verify(nsgs, never()).list();
  }

  @Test
  public void vnetSearchPastBoundNeedsResourceGroup() {
    AZUNetworkLookup bounded = new AZUNetworkLookup(factory, 2);
    PagedIterable<Network> all =
        paged(
            List.of(
                vnet("a", "eastus", "rg", Map.of()),
                vnet("b", "eastus", "rg", Map.of()),
                vnet("yb-vnet", "eastus", "rg", Map.of())));
    when(networks.list()).thenReturn(all);

    PlatformServiceException e =
        assertThrows(
            PlatformServiceException.class,
            () -> bounded.getNetworkDetails(scope(null, null), "yb-vnet"));
    assertEquals(400, e.getHttpStatus());
    assertEquals(
        "The subscription has more than 2 VNets: set resource_group to look up VNet yb-vnet",
        e.getMessage());
  }

  @Test
  public void listSubnetsOfVnetFoundInSubscription() {
    Map<String, Subnet> subnets = new LinkedHashMap<>();
    subnets.put("b", subnet("b", "10.0.2.0/24"));
    subnets.put("a", subnet("a", "10.0.1.0/24"));
    Network vnet = vnet("yb-vnet", "eastus", "net-rg", subnets);
    Network other = vnet("other", "eastus", "net-rg", Map.of());
    PagedIterable<Network> all = paged(List.of(other, vnet));
    when(networks.list()).thenReturn(all);

    Page<CloudNetworkLookup.Subnet> page =
        lookup.getNetworkDetails(scope(null, null), "yb-vnet").getSubnets();

    assertEquals(
        List.of(
            new CloudNetworkLookup.Subnet("a", "a", "eastus", null, "10.0.1.0/24"),
            new CloudNetworkLookup.Subnet("b", "b", "eastus", null, "10.0.2.0/24")),
        page.getItems());
  }

  @Test
  public void subnetWithSeveralRangesUsesTheFirst() {
    Subnet multi = mock(Subnet.class);
    when(multi.name()).thenReturn("multi");
    when(multi.addressPrefix()).thenReturn(null);
    when(multi.innerModel())
        .thenReturn(new SubnetInner().withAddressPrefixes(List.of("10.0.4.0/24", "10.0.5.0/24")));
    Network vnet = vnet("yb-vnet", "eastus", "net-rg", Map.of("multi", multi));
    when(networks.getByResourceGroup("net-rg", "yb-vnet")).thenReturn(vnet);

    Page<CloudNetworkLookup.Subnet> page =
        lookup.getNetworkDetails(scope(null, "net-rg"), "yb-vnet").getSubnets();

    assertEquals(
        List.of(new CloudNetworkLookup.Subnet("multi", "multi", "eastus", null, "10.0.4.0/24")),
        page.getItems());
  }

  @Test
  public void ambiguousVnetNameIsBadRequest() {
    Network one = vnet("yb-vnet", "eastus", "rg-1", Map.of());
    Network two = vnet("yb-vnet", "eastus", "rg-2", Map.of());
    PagedIterable<Network> all = paged(List.of(one, two));
    when(networks.list()).thenReturn(all);

    PlatformServiceException e =
        assertThrows(
            PlatformServiceException.class,
            () -> lookup.getNetworkDetails(scope(null, null), "yb-vnet"));
    assertEquals(400, e.getHttpStatus());
  }

  @Test
  public void missingVnetInResourceGroupIsNotFound() {
    HttpResponse response = mock(HttpResponse.class);
    when(response.getStatusCode()).thenReturn(404);
    when(networks.getByResourceGroup("net-rg", "nope"))
        .thenThrow(
            new ManagementException(
                "not found", response, new ManagementError("ResourceNotFound", "not found")));

    PlatformServiceException e =
        assertThrows(
            PlatformServiceException.class,
            () -> lookup.getNetworkDetails(scope(null, "net-rg"), "nope"));
    assertEquals(404, e.getHttpStatus());
  }

  @Test
  public void authorizationFailureIsBadGateway() {
    HttpResponse response = mock(HttpResponse.class);
    when(response.getStatusCode()).thenReturn(403);
    when(networks.list())
        .thenThrow(
            new ManagementException(
                "denied", response, new ManagementError("AuthorizationFailed", "denied")));

    PlatformServiceException e =
        assertThrows(PlatformServiceException.class, () -> lookup.listNetworks(scope(null, null)));
    assertEquals(502, e.getHttpStatus());
  }

  @Test
  public void timeoutIsBadGateway() {
    when(networks.list())
        .thenThrow(new RuntimeException(new java.util.concurrent.TimeoutException("20 s")));

    PlatformServiceException e =
        assertThrows(PlatformServiceException.class, () -> lookup.listNetworks(scope(null, null)));
    assertEquals(502, e.getHttpStatus());
  }

  @Test
  public void listSecurityGroupsInVnetRegion() {
    Network vnet = vnet("yb-vnet", "eastus", "net-rg", Map.of());
    when(networks.getByResourceGroup("net-rg", "yb-vnet")).thenReturn(vnet);
    PagedIterable<NetworkSecurityGroup> inRg =
        paged(List.of(nsg("yb-nsg", "eastus", "net-rg"), nsg("west-nsg", "westus2", "net-rg")));
    when(nsgs.listByResourceGroup("net-rg")).thenReturn(inRg);

    NetworkDetails details = lookup.getNetworkDetails(scope(null, "net-rg"), "yb-vnet");

    assertEquals(
        new CloudNetworkLookup.Network(
            "yb-vnet", "yb-vnet", List.of("10.0.0.0/16"), "eastus", "net-rg"),
        details.getNetwork());
    assertEquals(
        List.of(new SecurityGroup("yb-nsg", "yb-nsg", null, "eastus", "net-rg")),
        details.getSecurityGroups().getItems());
    assertEquals(Page.empty(), details.getFirewallTags());
  }

  @Test
  public void deniedNsgsKeepTheSubnets() {
    Network vnet = vnet("yb-vnet", "eastus", "net-rg", Map.of("a", subnet("a", "10.0.1.0/24")));
    when(networks.getByResourceGroup("net-rg", "yb-vnet")).thenReturn(vnet);
    HttpResponse response = mock(HttpResponse.class);
    when(response.getStatusCode()).thenReturn(403);
    when(nsgs.listByResourceGroup("net-rg"))
        .thenThrow(
            new ManagementException(
                "denied", response, new ManagementError("AuthorizationFailed", "denied")));

    NetworkDetails details = lookup.getNetworkDetails(scope(null, "net-rg"), "yb-vnet");

    assertEquals(1, details.getSubnets().getItems().size());
    assertEquals(ListError.PERMISSION_DENIED, details.getSecurityGroups().getError().getCode());
    assertEquals(0, details.getSecurityGroups().getItems().size());
  }

  @Test
  public void nsgTimeoutIsBadGateway() {
    Network vnet = vnet("yb-vnet", "eastus", "net-rg", Map.of());
    when(networks.getByResourceGroup("net-rg", "yb-vnet")).thenReturn(vnet);
    when(nsgs.listByResourceGroup("net-rg"))
        .thenThrow(new RuntimeException(new java.util.concurrent.TimeoutException("20 s")));

    PlatformServiceException e =
        assertThrows(
            PlatformServiceException.class,
            () -> lookup.getNetworkDetails(scope(null, "net-rg"), "yb-vnet"));
    assertEquals(502, e.getHttpStatus());
  }
}
