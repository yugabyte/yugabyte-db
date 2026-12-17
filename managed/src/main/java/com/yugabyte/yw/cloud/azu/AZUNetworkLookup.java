// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.cloud.azu;

import static play.mvc.Http.Status.BAD_REQUEST;
import static play.mvc.Http.Status.FORBIDDEN;
import static play.mvc.Http.Status.NOT_FOUND;

import com.azure.core.exception.HttpResponseException;
import com.azure.resourcemanager.AzureResourceManager;
import com.azure.resourcemanager.network.models.NetworkSecurityGroup;
import com.google.common.annotations.VisibleForTesting;
import com.google.inject.Inject;
import com.google.inject.Singleton;
import com.yugabyte.yw.cloud.CloudNetworkLookup;
import com.yugabyte.yw.common.PlatformServiceException;
import java.util.ArrayList;
import java.util.List;
import lombok.extern.slf4j.Slf4j;

/** Lists the VNets, subnets and NSGs of an Azure subscription with the YBA host identity. */
@Slf4j
@Singleton
public class AZUNetworkLookup implements CloudNetworkLookup {
  /**
   * Most VNets or NSGs read in one lookup. Azure can't filter a list by region, so a lookup in a
   * region stops here and is marked truncated.
   */
  static final int MAX_SCANNED = 5 * MAX_RESULTS;

  private final AZUClientFactory clientFactory;
  private final int maxScanned;

  @Inject
  public AZUNetworkLookup(AZUClientFactory clientFactory) {
    this(clientFactory, MAX_SCANNED);
  }

  @VisibleForTesting
  AZUNetworkLookup(AZUClientFactory clientFactory, int maxScanned) {
    this.clientFactory = clientFactory;
    this.maxScanned = maxScanned;
  }

  @Override
  public Page<Network> listNetworks(Scope scope) {
    AzureResourceManager azure = resourceManager(scope);
    try {
      List<Network> networks = new ArrayList<>();
      int scanned = 0;
      boolean stopped = false;
      for (com.azure.resourcemanager.network.models.Network vnet : vnets(azure, scope)) {
        if (++scanned > maxScanned) {
          stopped = true;
          break;
        }
        if (inRegion(vnet.regionName(), scope.getRegion())) {
          networks.add(toNetwork(vnet));
          if (CloudNetworkLookup.isFull(networks)) {
            break;
          }
        }
      }
      return Page.of(networks, n -> n.getResourceGroup() + "/" + n.getId(), stopped);
    } catch (PlatformServiceException e) {
      throw e;
    } catch (RuntimeException e) {
      // Besides AzureException, timeouts and connection errors come out of the SDK as plain
      // runtime exceptions.
      throw cloudError("VNets", e);
    }
  }

  /**
   * The subnets come with the VNet. NSGs aren't part of a VNet: this lists the NSGs in the region
   * of the VNet, or in the region asked for.
   */
  @Override
  public NetworkDetails getNetworkDetails(Scope scope, String networkId) {
    AzureResourceManager azure = resourceManager(scope);
    com.azure.resourcemanager.network.models.Network vnet;
    try {
      vnet = requireVnet(azure, scope, networkId);
    } catch (PlatformServiceException e) {
      throw e;
    } catch (RuntimeException e) {
      // Besides AzureException, timeouts and connection errors come out of the SDK as plain
      // runtime exceptions.
      throw cloudError("VNet", e);
    }
    List<Subnet> subnets = new ArrayList<>();
    if (inRegion(vnet.regionName(), scope.getRegion())) {
      for (com.azure.resourcemanager.network.models.Subnet s : vnet.subnets().values()) {
        subnets.add(new Subnet(s.name(), s.name(), vnet.regionName(), null, cidr(s)));
      }
    }
    String region = scope.getRegion() != null ? scope.getRegion() : vnet.regionName();
    Page<SecurityGroup> groups;
    try {
      groups = listSecurityGroups(azure, scope.getResourceGroup(), region, maxScanned);
    } catch (RuntimeException e) {
      ListError error = listError(e);
      if (error == null) {
        throw cloudError("NSGs", e);
      }
      groups = Page.failed(error);
    }
    return new NetworkDetails(
        toNetwork(vnet), Page.of(subnets, Subnet::getId), groups, Page.empty());
  }

  private static Page<SecurityGroup> listSecurityGroups(
      AzureResourceManager azure, String resourceGroup, String region, int maxScanned) {
    Iterable<NetworkSecurityGroup> all =
        resourceGroup != null
            ? azure.networkSecurityGroups().listByResourceGroup(resourceGroup)
            : azure.networkSecurityGroups().list();
    List<SecurityGroup> groups = new ArrayList<>();
    int scanned = 0;
    boolean stopped = false;
    for (NetworkSecurityGroup nsg : all) {
      if (++scanned > maxScanned) {
        stopped = true;
        break;
      }
      if (inRegion(nsg.regionName(), region)) {
        groups.add(
            new SecurityGroup(
                nsg.name(), nsg.name(), null, nsg.regionName(), nsg.resourceGroupName()));
        if (CloudNetworkLookup.isFull(groups)) {
          break;
        }
      }
    }
    return Page.of(groups, g -> g.getResourceGroup() + "/" + g.getId(), stopped);
  }

  /** A permission or not-found error of one list; null for the other failures. */
  private static ListError listError(RuntimeException e) {
    if (e instanceof HttpResponseException) {
      HttpResponseException he = (HttpResponseException) e;
      int status = he.getResponse() == null ? 0 : he.getResponse().getStatusCode();
      if (status == FORBIDDEN) {
        return new ListError(ListError.PERMISSION_DENIED, he.getMessage());
      }
      if (status == NOT_FOUND) {
        return new ListError(ListError.NOT_FOUND, he.getMessage());
      }
    }
    return null;
  }

  private AzureResourceManager resourceManager(Scope scope) {
    if (scope.getSubscriptionId() == null || scope.getSubscriptionId().isBlank()) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          "The Azure subscription of the YBA host could not be found: set subscription_id");
    }
    try {
      return clientFactory.getHostResourceManager(scope.getSubscriptionId());
    } catch (PlatformServiceException e) {
      throw e;
    } catch (RuntimeException e) {
      // Besides AzureException, timeouts and connection errors come out of the SDK as plain
      // runtime exceptions.
      throw cloudError("credentials", e);
    }
  }

  private static Iterable<com.azure.resourcemanager.network.models.Network> vnets(
      AzureResourceManager azure, Scope scope) {
    return scope.getResourceGroup() != null
        ? azure.networks().listByResourceGroup(scope.getResourceGroup())
        : azure.networks().list();
  }

  /**
   * Finds the VNet by name: in the resource group when given, otherwise in the subscription, where
   * the name must be unique (in the region, when given). A subscription with more than maxScanned
   * VNets needs the resource group.
   */
  private com.azure.resourcemanager.network.models.Network requireVnet(
      AzureResourceManager azure, Scope scope, String name) {
    if (scope.getResourceGroup() != null) {
      try {
        return azure.networks().getByResourceGroup(scope.getResourceGroup(), name);
      } catch (HttpResponseException e) {
        if (e.getResponse() != null && e.getResponse().getStatusCode() == NOT_FOUND) {
          throw notFound(name);
        }
        throw e;
      }
    }
    List<com.azure.resourcemanager.network.models.Network> matches = new ArrayList<>();
    int scanned = 0;
    for (com.azure.resourcemanager.network.models.Network vnet : azure.networks().list()) {
      if (++scanned > maxScanned) {
        throw new PlatformServiceException(
            BAD_REQUEST,
            "The subscription has more than "
                + maxScanned
                + " VNets: set resource_group to look up VNet "
                + name);
      }
      if (vnet.name().equalsIgnoreCase(name) && inRegion(vnet.regionName(), scope.getRegion())) {
        matches.add(vnet);
      }
    }
    if (matches.isEmpty()) {
      throw notFound(name);
    }
    if (matches.size() > 1) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          "Several VNets are named " + name + ": set resource_group to choose one of them");
    }
    return matches.get(0);
  }

  private static Network toNetwork(com.azure.resourcemanager.network.models.Network vnet) {
    return new Network(
        vnet.name(),
        vnet.name(),
        new ArrayList<>(vnet.addressSpaces()),
        vnet.regionName(),
        vnet.resourceGroupName());
  }

  // A subnet with several ranges sets only addressPrefixes; this returns the first one.
  private static String cidr(com.azure.resourcemanager.network.models.Subnet subnet) {
    if (subnet.addressPrefix() != null) {
      return subnet.addressPrefix();
    }
    List<String> prefixes =
        subnet.innerModel() == null ? null : subnet.innerModel().addressPrefixes();
    return prefixes == null || prefixes.isEmpty() ? null : prefixes.get(0);
  }

  private static PlatformServiceException notFound(String name) {
    return new PlatformServiceException(NOT_FOUND, "VNet " + name + " not found");
  }

  // Azure region names are compared without case or spaces: "East US" is "eastus".
  private static boolean inRegion(String actual, String wanted) {
    return wanted == null
        || (actual != null && actual.replace(" ", "").equalsIgnoreCase(wanted.replace(" ", "")));
  }

  private static PlatformServiceException cloudError(String what, RuntimeException e) {
    log.warn("Azure lookup of {} failed", what, e);
    return CloudNetworkLookup.cloudError("Azure", what, e);
  }
}
