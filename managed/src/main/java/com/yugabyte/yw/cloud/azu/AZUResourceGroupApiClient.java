package com.yugabyte.yw.cloud.azu;

import static play.mvc.Http.Status.BAD_REQUEST;
import static play.mvc.Http.Status.INTERNAL_SERVER_ERROR;

import com.azure.core.credential.TokenCredential;
import com.azure.core.http.policy.ExponentialBackoffOptions;
import com.azure.core.http.policy.RetryOptions;
import com.azure.core.http.rest.PagedIterable;
import com.azure.core.management.AzureEnvironment;
import com.azure.core.management.SubResource;
import com.azure.core.management.exception.ManagementException;
import com.azure.core.management.profile.AzureProfile;
import com.azure.core.util.Context;
import com.azure.resourcemanager.AzureResourceManager;
import com.azure.resourcemanager.compute.fluent.ComputeManagementClient;
import com.azure.resourcemanager.compute.fluent.models.CapacityReservationGroupInner;
import com.azure.resourcemanager.compute.fluent.models.CapacityReservationInner;
import com.azure.resourcemanager.compute.fluent.models.DiskInner;
import com.azure.resourcemanager.compute.fluent.models.ResourceSkuInner;
import com.azure.resourcemanager.compute.fluent.models.VirtualMachineInner;
import com.azure.resourcemanager.compute.models.ApiErrorException;
import com.azure.resourcemanager.compute.models.CapacityReservationInstanceViewTypes;
import com.azure.resourcemanager.compute.models.CapacityReservationUpdate;
import com.azure.resourcemanager.compute.models.CapacityReservationUtilization;
import com.azure.resourcemanager.compute.models.Sku;
import com.azure.resourcemanager.compute.models.SubResourceReadOnly;
import com.azure.resourcemanager.compute.models.VirtualMachine;
import com.azure.resourcemanager.marketplaceordering.MarketplaceOrderingManager;
import com.azure.resourcemanager.network.NetworkManager;
import com.azure.resourcemanager.network.fluent.NetworkInterfacesClient;
import com.azure.resourcemanager.network.fluent.models.BackendAddressPoolInner;
import com.azure.resourcemanager.network.fluent.models.LoadBalancerInner;
import com.azure.resourcemanager.network.fluent.models.NetworkInterfaceInner;
import com.azure.resourcemanager.network.models.LoadBalancerBackendAddress;
import com.azure.resourcemanager.network.models.TagsObject;
import com.azure.resourcemanager.resources.fluentcore.arm.ResourceUtils;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.RetryTaskUntilCondition;
import com.yugabyte.yw.models.helpers.provider.AzureCloudInfo;
import java.util.ArrayList;
import java.util.Collections;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.concurrent.CancellationException;
import java.util.function.Supplier;
import java.util.stream.Collectors;
import lombok.Data;
import lombok.extern.slf4j.Slf4j;

@Slf4j
@Data
public class AZUResourceGroupApiClient {
  private static final String ERROR_202 = "Status code 202, (empty body)";
  private static final int GROUP_DELETE_WAIT_RETRIES = 5;
  private static final int GROUP_DELETE_WAIT_SECONDS = 60;
  // Azure network writes fail with these codes when the write can succeed later, usually because an
  // earlier operation on the resource, or on one it references, is still finishing. Leave out codes
  // that mean a newer write replaced this one: a retry would undo the newer write.
  private static final Set<String> RETRYABLE_ERROR_CODES =
      Set.of(
          "ConflictingConcurrentWriteNotAllowed",
          "AnotherOperationInProgress",
          "ReferencedResourceNotProvisioned",
          "RetryableError");
  private static final int RETRYABLE_ERROR_RETRIES = 3;
  private static final long RETRYABLE_ERROR_DELAY_MS = 5000;

  private AzureResourceManager azureResourceManager;
  private String resourceGroup;
  private MarketplaceOrderingManager azureMarketplaceOrderingManager;

  public AZUResourceGroupApiClient(AzureCloudInfo azureCloudInfo) {
    this.resourceGroup = azureCloudInfo.getAzuRG();
    this.azureResourceManager = getResourceManager(azureCloudInfo);
    this.azureMarketplaceOrderingManager = getAzureMarketplaceOrderingManager(azureCloudInfo);
  }

  // The SDK retry policy retries 408, 429 and 5xx responses, not these codes. A failed
  // long-running operation also reaches here as a ManagementException with the Azure code.
  static <T> T retryOnRetryableError(Supplier<T> write, long retryDelayMs) {
    for (int retry = 1; ; retry++) {
      try {
        return write.get();
      } catch (ManagementException e) {
        if (retry > RETRYABLE_ERROR_RETRIES
            || e.getValue() == null
            || !RETRYABLE_ERROR_CODES.contains(e.getValue().getCode())) {
          throw e;
        }
        log.warn(
            "Azure write failed with {}, retry {} of {}: {}",
            e.getValue().getCode(),
            retry,
            RETRYABLE_ERROR_RETRIES,
            e.getMessage());
        try {
          Thread.sleep(retryDelayMs);
        } catch (InterruptedException ie) {
          throw new CancellationException(ie.getMessage());
        }
      }
    }
  }

  private static <T> T retryOnRetryableError(Supplier<T> write) {
    return retryOnRetryableError(write, RETRYABLE_ERROR_DELAY_MS);
  }

  public BackendAddressPoolInner createBackendPool(String lbName, String poolName) {
    return retryOnRetryableError(
        () ->
            azureResourceManager
                .networks()
                .manager()
                .serviceClient()
                .getLoadBalancerBackendAddressPools()
                .createOrUpdate(
                    resourceGroup,
                    lbName,
                    poolName,
                    new BackendAddressPoolInner().withName(poolName)));
  }

  public BackendAddressPoolInner getBackendPool(String lbName, String poolName) {
    return azureResourceManager
        .networks()
        .manager()
        .serviceClient()
        .getLoadBalancerBackendAddressPools()
        .get(resourceGroup, lbName, poolName);
  }

  public BackendAddressPoolInner updateIPsInBackendPool(
      String lbName,
      Map<String, String> ipToVmName,
      BackendAddressPoolInner backendAddressPool,
      SubResource virtualNetwork) {
    List<LoadBalancerBackendAddress> loadBalancerAddresses =
        ipToVmName.entrySet().stream()
            .map(
                ipToName ->
                    (new LoadBalancerBackendAddress())
                        .withName(ipToName.getValue())
                        .withIpAddress(ipToName.getKey())
                        .withVirtualNetwork(virtualNetwork))
            .collect(Collectors.toList());
    BackendAddressPoolInner pool =
        backendAddressPool.withLoadBalancerBackendAddresses(loadBalancerAddresses);
    return retryOnRetryableError(
        () ->
            azureResourceManager
                .networks()
                .manager()
                .serviceClient()
                .getLoadBalancerBackendAddressPools()
                .createOrUpdate(resourceGroup, lbName, pool.name(), pool, Context.NONE));
  }

  public LoadBalancerInner updateLoadBalancer(String lbName, LoadBalancerInner loadBalancer) {
    return retryOnRetryableError(
        () ->
            azureResourceManager
                .networks()
                .manager()
                .serviceClient()
                .getLoadBalancers()
                .createOrUpdate(resourceGroup, lbName, loadBalancer));
  }

  public LoadBalancerInner getLoadBalancerByName(String lbName) {
    LoadBalancerInner loadBalancer =
        azureResourceManager
            .networks()
            .manager()
            .serviceClient()
            .getLoadBalancers()
            .getByResourceGroup(resourceGroup, lbName);
    if (loadBalancer == null) {
      throw new PlatformServiceException(
          BAD_REQUEST, "Cannot find Load Balancer with given name: " + lbName);
    }
    return loadBalancer;
  }

  /** Returns null when the load balancer does not exist. */
  public LoadBalancerInner getLoadBalancerIfExists(String lbName) {
    try {
      return azureResourceManager
          .networks()
          .manager()
          .serviceClient()
          .getLoadBalancers()
          .getByResourceGroup(resourceGroup, lbName);
    } catch (ManagementException e) {
      if (e.getResponse() != null && e.getResponse().getStatusCode() == 404) {
        return null;
      }
      throw e;
    }
  }

  /** Also deletes the pools, rules and probes of the load balancer. */
  public void deleteLoadBalancer(String lbName) {
    retryOnRetryableError(
        () -> {
          azureResourceManager
              .networks()
              .manager()
              .serviceClient()
              .getLoadBalancers()
              .delete(resourceGroup, lbName);
          return null;
        });
  }

  /** Replaces all the tags of the load balancer. */
  public void updateLoadBalancerTags(String lbName, Map<String, String> tags) {
    retryOnRetryableError(
        () ->
            azureResourceManager
                .networks()
                .manager()
                .serviceClient()
                .getLoadBalancers()
                .updateTags(resourceGroup, lbName, new TagsObject().withTags(tags)));
  }

  public String createCapacityReservationGroup(
      String groupName, String region, Set<String> zones, Map<String, String> tags) {
    ComputeManagementClient client = azureResourceManager.computeSkus().manager().serviceClient();
    CapacityReservationGroupInner parameters = new CapacityReservationGroupInner();
    parameters.withLocation(region).withZones(new ArrayList<>(zones)).withTags(tags);

    CapacityReservationGroupInner group =
        client.getCapacityReservationGroups().createOrUpdate(resourceGroup, groupName, parameters);
    return group.id();
  }

  public Set<String> listCapacityReservationGroups() {
    ComputeManagementClient client = azureResourceManager.computeSkus().manager().serviceClient();
    PagedIterable<CapacityReservationGroupInner> capacityReservationGroupInners =
        client.getCapacityReservationGroups().listByResourceGroup(resourceGroup);
    Set<String> result = new HashSet<>();
    for (CapacityReservationGroupInner capacityReservationGroupInner :
        capacityReservationGroupInners) {
      result.add(capacityReservationGroupInner.name());
    }
    return result;
  }

  public void deleteCapacityReservationGroup(String groupName) {
    ComputeManagementClient client = azureResourceManager.computeSkus().manager().serviceClient();
    try {
      client.getCapacityReservationGroups().delete(resourceGroup, groupName);
    } catch (Exception ex) {
      log.error("Failed to delete", ex);
      // Azure returns 202 but delete is successful
      if (ex instanceof ApiErrorException && ex.getLocalizedMessage().equals(ERROR_202)) {
        log.debug("Got 202, polling for result");
        RetryTaskUntilCondition<Set<String>> retry =
            new RetryTaskUntilCondition<>(
                this::listCapacityReservationGroups, (groups) -> !groups.contains(groupName));
        boolean deleted =
            retry.retryUntilCond(
                GROUP_DELETE_WAIT_SECONDS, GROUP_DELETE_WAIT_SECONDS * GROUP_DELETE_WAIT_RETRIES);
        if (deleted) {
          return;
        }
      }
      throw new PlatformServiceException(
          INTERNAL_SERVER_ERROR, "Failed to delete group: " + ex.getMessage());
    }
  }

  public Set<String> listCapacityReservations(String groupName) {
    ComputeManagementClient client = azureResourceManager.computeSkus().manager().serviceClient();
    PagedIterable<CapacityReservationInner> capacityReservationInners =
        client.getCapacityReservations().listByCapacityReservationGroup(resourceGroup, groupName);
    Set<String> result = new HashSet<>();
    for (CapacityReservationInner capacityReservationInner : capacityReservationInners) {
      result.add(capacityReservationInner.name());
    }
    return result;
  }

  public void deleteCapacityReservation(String groupName, String reservationName, Set<String> vms) {
    ComputeManagementClient client = azureResourceManager.computeSkus().manager().serviceClient();
    CapacityReservationInner reservation = getCapacityReservation(groupName, reservationName);
    logCapacityReservationState(groupName, reservation);
    if (reservation.sku().capacity() > 0
        && !reservation.provisioningState().equalsIgnoreCase("Failed")) {
      try {
        client
            .getCapacityReservations()
            .update(
                resourceGroup,
                groupName,
                reservationName,
                new CapacityReservationUpdate().withSku(new Sku().withCapacity(0L)));
      } catch (ManagementException e) {
        log.error("Failed to update reservation to 0", e);
        throw new RuntimeException(e.getValue().getMessage());
      }
    }
    for (String vm : vms) {
      try {
        VirtualMachine byId =
            azureResourceManager.virtualMachines().getByResourceGroup(resourceGroup, vm);
        if (byId.capacityReservationGroupId() != null) {
          byId.update().withCapacityReservationGroup(null).apply();
        }
      } catch (Exception e) {
        log.error("Failed to load vm " + vm, e);
      }
    }
    try {
      client.getCapacityReservations().delete(resourceGroup, groupName, reservationName);
    } catch (ManagementException e) {
      log.error("Failed to delete reservation", e);
      throw new RuntimeException(e.getValue().getMessage());
    }
  }

  public String createCapacityReservation(
      String groupName,
      String region,
      String zone,
      String reservationName,
      String instanceType,
      Integer count,
      Map<String, String> tags) {
    ComputeManagementClient client = azureResourceManager.computeSkus().manager().serviceClient();
    CapacityReservationInner params =
        new CapacityReservationInner()
            .withLocation(region)
            .withZones(Collections.singletonList(zone))
            .withTags(tags)
            .withSku(new Sku().withCapacity(count.longValue()).withName(instanceType));
    try {
      client
          .getCapacityReservations()
          .createOrUpdate(resourceGroup, groupName, reservationName, params);
      CapacityReservationInner reservation = getCapacityReservation(groupName, reservationName);
      logCapacityReservationState(groupName, reservation);
      verifyCapacityReservationState(groupName, reservation, count);
    } catch (ManagementException e) {
      log.error("Failed to create reservation", e);
      if (e.getValue().getMessage().contains("Capacity Reservation is not supported")) {
        return null;
      }
      throw new RuntimeException(e.getValue().getMessage());
    }

    return reservationName;
  }

  private CapacityReservationInner getCapacityReservation(
      String groupName, String reservationName) {
    ComputeManagementClient client = azureResourceManager.computeSkus().manager().serviceClient();
    return client
        .getCapacityReservations()
        .getWithResponse(
            resourceGroup,
            groupName,
            reservationName,
            CapacityReservationInstanceViewTypes.INSTANCE_VIEW,
            Context.NONE)
        .getValue();
  }

  private void logCapacityReservationState(String groupName, CapacityReservationInner reservation) {
    String skuName = reservation.sku() == null ? null : reservation.sku().name();
    Long skuCapacity = reservation.sku() == null ? null : reservation.sku().capacity();
    List<String> allocated = new ArrayList<>();
    Integer currentCapacity = null;
    if (reservation.instanceView() != null
        && reservation.instanceView().utilizationInfo() != null) {
      CapacityReservationUtilization capacityReservationUtilization =
          reservation.instanceView().utilizationInfo();
      currentCapacity = capacityReservationUtilization.currentCapacity();
      if (capacityReservationUtilization.virtualMachinesAllocated() != null) {
        allocated =
            capacityReservationUtilization.virtualMachinesAllocated().stream()
                .map(SubResourceReadOnly::id)
                .map(AZUResourceGroupApiClient::resourceName)
                .collect(Collectors.toList());
      }
    }
    log.debug(
        "Capacity reservation {}/{} sku={} capacity={} zones={} provisioningState={}"
            + " currentCapacity={} allocated={}",
        groupName,
        reservation.name(),
        skuName,
        skuCapacity,
        reservation.zones(),
        reservation.provisioningState(),
        currentCapacity,
        allocated);
  }

  private static void verifyCapacityReservationState(
      String groupName, CapacityReservationInner reservation, Integer requestedCapacity) {
    String state = reservation.provisioningState();
    if (state == null || !state.equalsIgnoreCase("Succeeded")) {
      throw new RuntimeException(
          String.format(
              "Capacity reservation %s/%s provisioningState is %s",
              groupName, reservation.name(), state));
    }
    if (reservation.instanceView() != null
        && reservation.instanceView().utilizationInfo() != null) {
      CapacityReservationUtilization capacityReservationUtilization =
          reservation.instanceView().utilizationInfo();
      Integer currentCapacity = capacityReservationUtilization.currentCapacity();
      if (currentCapacity != null && currentCapacity < requestedCapacity) {
        throw new RuntimeException(
            String.format(
                "Capacity reservation %s/%s reserved %s of requested %s",
                groupName, reservation.name(), currentCapacity, requestedCapacity));
      }
    }
  }

  private static String resourceName(String resourceId) {
    if (resourceId == null) {
      return null;
    }
    int slash = resourceId.lastIndexOf('/');
    return slash < 0 ? resourceId : resourceId.substring(slash + 1);
  }

  /** Lists the compute SKUs (VM sizes, disks and others) offered in the region. */
  public PagedIterable<ResourceSkuInner> listResourceSkus(String regionCode) {
    ComputeManagementClient client = azureResourceManager.computeSkus().manager().serviceClient();
    return client.getResourceSkus().list("location eq '" + regionCode + "'", null, Context.NONE);
  }

  public VirtualMachineInner getVirtulMachineDetailsByName(String vmName) {
    VirtualMachineInner vm =
        azureResourceManager
            .virtualMachines()
            .manager()
            .serviceClient()
            .getVirtualMachines()
            .getByResourceGroup(resourceGroup, vmName);
    if (vm == null) {
      throw new PlatformServiceException(
          INTERNAL_SERVER_ERROR, "Cannot find VM with name: " + vmName);
    }
    return vm;
  }

  public DiskInner getDiskByName(String diskName) {
    DiskInner disk =
        azureResourceManager
            .disks()
            .manager()
            .serviceClient()
            .getDisks()
            .getByResourceGroup(resourceGroup, diskName);
    if (disk == null) {
      throw new PlatformServiceException(INTERNAL_SERVER_ERROR, "Cannot find disk: " + diskName);
    }
    return disk;
  }

  public NetworkInterfaceInner getNetworkInterface(String id) {
    NetworkInterfaceInner networkInterface =
        networkInterfaces(id)
            .getByResourceGroup(
                ResourceUtils.groupFromResourceId(id), ResourceUtils.nameFromResourceId(id));
    if (networkInterface == null) {
      throw new PlatformServiceException(
          INTERNAL_SERVER_ERROR, "Cannot find network interface: " + id);
    }
    return networkInterface;
  }

  public void updateNetworkInterface(NetworkInterfaceInner networkInterface) {
    retryOnRetryableError(
        () ->
            networkInterfaces(networkInterface.id())
                .createOrUpdate(
                    ResourceUtils.groupFromResourceId(networkInterface.id()),
                    networkInterface.name(),
                    networkInterface));
  }

  // Devops creates the interfaces in the network subscription and resource group, which can differ
  // from this client's, so each call goes where the ID says.
  private NetworkInterfacesClient networkInterfaces(String id) {
    NetworkManager network = azureResourceManager.networks().manager();
    String subscription = ResourceUtils.subscriptionFromResourceId(id);
    if (!network.subscriptionId().equalsIgnoreCase(subscription)) {
      network =
          NetworkManager.authenticate(
              network.httpPipeline(),
              new AzureProfile(
                  azureResourceManager.tenantId(), subscription, network.environment()));
    }
    return network.serviceClient().getNetworkInterfaces();
  }

  private AzureResourceManager getResourceManager(AzureCloudInfo azCloudInfo) {
    // azure sdk generally has a retry count of 3 so keeping that default
    return getResourceManager(azCloudInfo, 3);
  }

  public AzureResourceManager getResourceManager(AzureCloudInfo azCloudInfo, int retryCount) {
    AzureProfile azureProfile =
        new AzureProfile(
            azCloudInfo.getAzuTenantId(),
            azCloudInfo.getAzuSubscriptionId(),
            AzureEnvironment.AZURE);
    TokenCredential credential = AZUCloudImpl.getCredsOrFallbackToDefault(azCloudInfo);
    AzureResourceManager.Authenticated authenticated =
        AzureResourceManager.configure()
            .withRetryOptions(
                new RetryOptions(new ExponentialBackoffOptions().setMaxRetries(retryCount)))
            .authenticate(credential, azureProfile);
    AzureResourceManager azure = authenticated.withSubscription(azCloudInfo.getAzuSubscriptionId());
    return azure;
  }

  private MarketplaceOrderingManager getAzureMarketplaceOrderingManager(
      AzureCloudInfo azCloudInfo) {
    AzureProfile azureProfile =
        new AzureProfile(
            azCloudInfo.getAzuTenantId(),
            azCloudInfo.getAzuSubscriptionId(),
            AzureEnvironment.AZURE);
    TokenCredential credential = AZUCloudImpl.getCredsOrFallbackToDefault(azCloudInfo);
    MarketplaceOrderingManager manager =
        MarketplaceOrderingManager.authenticate(credential, azureProfile);
    return manager;
  }
}
