// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.cloud.network;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.Mockito.RETURNS_DEEP_STUBS;
import static org.mockito.Mockito.doAnswer;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.when;

import api.v2.mappers.ProviderValidationMapper;
import api.v2.models.AzuProviderNetworkRegion;
import api.v2.models.AzuProviderNetworkSpec;
import api.v2.models.AzuProviderNetworkZone;
import api.v2.models.ProviderNetworkCloud;
import com.azure.core.http.rest.PagedIterable;
import com.azure.resourcemanager.AzureResourceManager;
import com.azure.resourcemanager.network.models.Network;
import com.azure.resourcemanager.network.models.NetworkPeering;
import com.azure.resourcemanager.network.models.NetworkSecurityGroup;
import com.azure.resourcemanager.network.models.Subnet;
import com.azure.resourcemanager.network.models.VirtualNetworkPeeringState;
import com.yugabyte.yw.cloud.network.NetworkFacts.SubnetFact;
import com.yugabyte.yw.common.CloudQueryHelper;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.helpers.provider.AzureCloudInfo;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.UUID;
import java.util.function.Consumer;
import org.junit.Test;

/** The subnets of an Azure provider, with their VNets. */
public class AzuNetworkFactsCollectorTest {

  private static final String VNET_ID = vnetIdPrefix("rg");

  private static String vnetIdPrefix(String resourceGroup) {
    return "/subscriptions/s/resourceGroups/"
        + resourceGroup
        + "/providers/Microsoft.Network/virtualNetworks/";
  }

  private static Network network(String name, String cidr, NetworkPeering... peerings) {
    return network("rg", name, cidr, peerings);
  }

  @SuppressWarnings("unchecked")
  private static Network network(
      String resourceGroup, String name, String cidr, NetworkPeering... peerings) {
    Network network = mock(Network.class, RETURNS_DEEP_STUBS);
    when(network.id()).thenReturn(vnetIdPrefix(resourceGroup) + name);
    when(network.name()).thenReturn(name);
    Subnet subnet = mock(Subnet.class);
    when(subnet.addressPrefix()).thenReturn(cidr);
    when(network.subnets()).thenReturn(Map.of("default", subnet));
    PagedIterable<NetworkPeering> list = mock(PagedIterable.class);
    doAnswer(
            invocation -> {
              List.of(peerings).forEach(invocation.<Consumer<NetworkPeering>>getArgument(0));
              return null;
            })
        .when(list)
        .forEach(any());
    when(network.peerings().list()).thenReturn(list);
    return network;
  }

  @Test
  public void subnetsOfTheSameNameInTwoVnetsAreDistinct() {
    NetworkPeering toEast = mock(NetworkPeering.class);
    when(toEast.state()).thenReturn(VirtualNetworkPeeringState.CONNECTED);
    when(toEast.remoteNetworkId()).thenReturn((VNET_ID + "east").toUpperCase());
    when(toEast.checkAccessBetweenNetworks()).thenReturn(true);
    // A connected peering with remote VNet access blocked is not in the VirtualNetwork tag.
    NetworkPeering toBlocked = mock(NetworkPeering.class);
    when(toBlocked.state()).thenReturn(VirtualNetworkPeeringState.CONNECTED);
    when(toBlocked.remoteNetworkId()).thenReturn(VNET_ID + "blocked");
    when(toBlocked.checkAccessBetweenNetworks()).thenReturn(false);
    Network east = network("east", "10.0.1.0/24");
    Network west = network("west", "10.0.1.0/24", toEast, toBlocked);
    NetworkSecurityGroup nsg = mock(NetworkSecurityGroup.class);
    when(nsg.name()).thenReturn("nsg");
    when(nsg.id()).thenReturn("nsg-id");
    when(nsg.securityRules()).thenReturn(Map.of());
    when(nsg.defaultSecurityRules()).thenReturn(Map.of());
    AzureResourceManager azure = mock(AzureResourceManager.class, RETURNS_DEEP_STUBS);
    when(azure.networks().getByResourceGroup("rg", "east")).thenReturn(east);
    when(azure.networks().getByResourceGroup("rg", "west")).thenReturn(west);
    when(azure.networkSecurityGroups().getByResourceGroup("rg", "nsg")).thenReturn(nsg);
    AzuNetworkFactsCollector collector =
        new AzuNetworkFactsCollector(mock(CloudQueryHelper.class)) {
          @Override
          AzureResourceManager resourceManager(AzureCloudInfo networkInfo) {
            return azure;
          }
        };
    Provider provider =
        ProviderValidationMapper.toV1Provider(
            UUID.randomUUID(),
            new AzuProviderNetworkSpec()
                .cloud(ProviderNetworkCloud.ProviderNetworkCloudAzu)
                .subscriptionId("s")
                .resourceGroup("rg")
                .regions(
                    List.of(
                        new AzuProviderNetworkRegion()
                            .code("eastus")
                            .vnet("east")
                            .securityGroup("nsg")
                            .zones(
                                List.of(
                                    new AzuProviderNetworkZone().code("eastus-1").subnet("default"),
                                    new AzuProviderNetworkZone()
                                        .code("eastus-2")
                                        .subnet("default"))),
                        new AzuProviderNetworkRegion()
                            .code("westus")
                            .vnet("west")
                            .securityGroup("nsg")
                            .zones(
                                List.of(
                                    new AzuProviderNetworkZone()
                                        .code("westus-1")
                                        .subnet("default"))))));

    NetworkFacts facts = collector.collect(provider, null);
    assertEquals(List.of(), facts.warnings());
    assertEquals(
        List.of("rg/east/default", "rg/east/default", "rg/west/default"),
        facts.subnets().stream().map(SubnetFact::id).toList());
    SubnetFact westSubnet = facts.subnets().get(2);
    assertEquals((VNET_ID + "west").toLowerCase(), westSubnet.network());
    assertEquals(Set.of((VNET_ID + "east").toLowerCase()), westSubnet.peerNetworks());
    assertTrue(facts.subnets().get(0).peerNetworks().isEmpty());
    // No gateway subnet, route table or peering that uses the remote gateway.
    assertFalse(westSubnet.vnetBeyondPeerings());
    // The zones of a region share one subnet; the two VNets' subnets are both checked.
    assertEquals(1, ProviderNetworkChecker.checkOverlaps(facts.subnets()).size());
  }

  @Test
  public void sameVnetNameInTwoResourceGroupsIsChecked() {
    Network first = network("rg1", "yb-vnet", "10.0.0.0/24");
    Network second = network("RG2", "yb-vnet", "10.0.0.0/24");
    NetworkSecurityGroup nsg = mock(NetworkSecurityGroup.class);
    when(nsg.name()).thenReturn("nsg");
    when(nsg.id()).thenReturn("nsg-id");
    when(nsg.securityRules()).thenReturn(Map.of());
    when(nsg.defaultSecurityRules()).thenReturn(Map.of());
    AzureResourceManager azure = mock(AzureResourceManager.class, RETURNS_DEEP_STUBS);
    when(azure.networks().getByResourceGroup("rg1", "yb-vnet")).thenReturn(first);
    when(azure.networks().getByResourceGroup("RG2", "yb-vnet")).thenReturn(second);
    when(azure.networkSecurityGroups().getByResourceGroup(any(), any())).thenReturn(nsg);
    AzuNetworkFactsCollector collector =
        new AzuNetworkFactsCollector(mock(CloudQueryHelper.class)) {
          @Override
          AzureResourceManager resourceManager(AzureCloudInfo networkInfo) {
            return azure;
          }
        };
    Provider provider =
        ProviderValidationMapper.toV1Provider(
            UUID.randomUUID(),
            new AzuProviderNetworkSpec()
                .cloud(ProviderNetworkCloud.ProviderNetworkCloudAzu)
                .subscriptionId("s")
                .resourceGroup("rg")
                .regions(
                    List.of(
                        new AzuProviderNetworkRegion()
                            .code("eastus")
                            .networkResourceGroup("rg1")
                            .vnet("yb-vnet")
                            .securityGroup("nsg")
                            .zones(
                                List.of(
                                    new AzuProviderNetworkZone()
                                        .code("eastus-1")
                                        .subnet("default"))),
                        new AzuProviderNetworkRegion()
                            .code("westus")
                            .networkResourceGroup("RG2")
                            .vnet("yb-vnet")
                            .securityGroup("nsg")
                            .zones(
                                List.of(
                                    new AzuProviderNetworkZone()
                                        .code("westus-1")
                                        .subnet("default"))))));

    NetworkFacts facts = collector.collect(provider, null);
    // The resource group is part of the ID, so the second region is not dropped as a duplicate.
    assertEquals(
        List.of("rg1/yb-vnet/default", "rg2/yb-vnet/default"),
        facts.subnets().stream().map(SubnetFact::id).toList());
    assertEquals(1, ProviderNetworkChecker.checkOverlaps(facts.subnets()).size());
  }

  @Test
  public void subnetGivenAsResourceIdIsAWarning() {
    Network vnet = network("rg", "yb-vnet", "10.0.0.0/24");
    when(vnet.name()).thenReturn("yb-vnet");
    NetworkSecurityGroup nsg = mock(NetworkSecurityGroup.class);
    when(nsg.name()).thenReturn("nsg");
    when(nsg.id()).thenReturn("nsg-id");
    when(nsg.securityRules()).thenReturn(Map.of());
    when(nsg.defaultSecurityRules()).thenReturn(Map.of());
    AzureResourceManager azure = mock(AzureResourceManager.class, RETURNS_DEEP_STUBS);
    when(azure.networks().getByResourceGroup("rg", "yb-vnet")).thenReturn(vnet);
    when(azure.networkSecurityGroups().getByResourceGroup(any(), any())).thenReturn(nsg);
    AzuNetworkFactsCollector collector =
        new AzuNetworkFactsCollector(mock(CloudQueryHelper.class)) {
          @Override
          AzureResourceManager resourceManager(AzureCloudInfo networkInfo) {
            return azure;
          }
        };
    Provider provider =
        ProviderValidationMapper.toV1Provider(
            UUID.randomUUID(),
            new AzuProviderNetworkSpec()
                .cloud(ProviderNetworkCloud.ProviderNetworkCloudAzu)
                .subscriptionId("s")
                .resourceGroup("rg")
                .regions(
                    List.of(
                        new AzuProviderNetworkRegion()
                            .code("eastus")
                            .networkResourceGroup("rg")
                            .vnet("yb-vnet")
                            .securityGroup("nsg")
                            .zones(
                                List.of(
                                    new AzuProviderNetworkZone()
                                        .code("eastus-1")
                                        .subnet("/subscriptions/s/subnets/default"))))));

    NetworkFacts facts = collector.collect(provider, null);
    assertEquals(1, facts.warnings().size());
    assertTrue(
        facts
            .warnings()
            .get(0)
            .startsWith(
                "network.regions[0].zones[0].subnet: could not read the CIDR of subnet"
                    + " /subscriptions/s/subnets/default in VNet yb-vnet"));
  }
}
