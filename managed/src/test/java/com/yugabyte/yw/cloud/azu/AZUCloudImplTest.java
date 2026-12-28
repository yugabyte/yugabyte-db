package com.yugabyte.yw.cloud.azu;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertThrows;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.ArgumentMatchers.isNull;
import static org.mockito.Mockito.doReturn;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.spy;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.verifyNoInteractions;
import static org.mockito.Mockito.when;

import com.azure.core.http.rest.PagedIterable;
import com.azure.core.management.SubResource;
import com.azure.json.JsonProviders;
import com.azure.json.JsonReader;
import com.azure.resourcemanager.compute.fluent.models.ResourceSkuInner;
import com.azure.resourcemanager.compute.fluent.models.VirtualMachineInner;
import com.azure.resourcemanager.compute.models.HardwareProfile;
import com.azure.resourcemanager.compute.models.StorageProfile;
import com.azure.resourcemanager.compute.models.VirtualMachineSizeTypes;
import com.azure.resourcemanager.network.fluent.models.BackendAddressPoolInner;
import com.azure.resourcemanager.network.fluent.models.FrontendIpConfigurationInner;
import com.azure.resourcemanager.network.fluent.models.LoadBalancerInner;
import com.azure.resourcemanager.network.fluent.models.LoadBalancingRuleInner;
import com.azure.resourcemanager.network.fluent.models.ProbeInner;
import com.azure.resourcemanager.network.models.IpAllocationMethod;
import com.azure.resourcemanager.network.models.LoadBalancerBackendAddress;
import com.azure.resourcemanager.network.models.LoadBalancerSkuName;
import com.azure.resourcemanager.network.models.ProbeProtocol;
import com.azure.resourcemanager.network.models.TransportProtocol;
import com.yugabyte.yw.cloud.CloudAPI;
import com.yugabyte.yw.common.CloudUtil.Protocol;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.models.AvailabilityZone;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.InstanceType.BaselineDiskLimit;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.ProviderDetails;
import com.yugabyte.yw.models.ProviderDetails.CloudInfo;
import com.yugabyte.yw.models.Region;
import com.yugabyte.yw.models.helpers.CloudInfoInterface;
import com.yugabyte.yw.models.helpers.CloudSpecificInfo;
import com.yugabyte.yw.models.helpers.NLBHealthCheckConfiguration;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.NodeID;
import com.yugabyte.yw.models.helpers.provider.AzureCloudInfo;
import com.yugabyte.yw.models.helpers.provider.region.AzureRegionCloudInfo;
import java.io.IOException;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.List;
import java.util.Map;
import java.util.Set;
import org.junit.Before;
import org.junit.Test;
import org.mockito.ArgumentCaptor;
import org.mockito.Mock;

public class AZUCloudImplTest extends FakeDBApplication {

  private AZUCloudImpl azuCloudImpl;
  private Customer customer;
  private Provider defaultProvider;
  private Region defaultRegion;
  @Mock private AZUResourceGroupApiClient mockApiClient;

  @Before
  public void setup() throws Exception {
    azuCloudImpl = spy(new AZUCloudImpl());
    customer = ModelFactory.testCustomer();
    defaultProvider = ModelFactory.gcpProvider(customer);
    defaultRegion = new Region();
    defaultRegion.setProvider(defaultProvider);
    defaultRegion.setName("us-west1");
    defaultRegion.setCode("us-west1");
    AvailabilityZone az = new AvailabilityZone();
    az.setCode("us-west1-a");
    defaultRegion.setZones(Arrays.asList(az));
    defaultProvider.getRegions().add(defaultRegion);
    ProviderDetails providerDetails = new ProviderDetails();
    CloudInfo cloudInfo = new CloudInfo();
    providerDetails.setCloudInfo(cloudInfo);
    defaultProvider.setDetails(providerDetails);
    mockApiClient = mock(AZUResourceGroupApiClient.class);
  }

  @Test
  public void testCreateNewLbRuleSuccess() {
    List<SubResource> backendSubResources = Arrays.asList((new SubResource()).withId("backend1"));
    SubResource frontendIpConfigSubResource = (new SubResource()).withId("frontendIP");
    Integer port = 5433;
    LoadBalancingRuleInner lbRule =
        azuCloudImpl.createNewLoadBalancingRuleForPort(
            "TCP", port, backendSubResources, frontendIpConfigSubResource);
    assertEquals(port, lbRule.frontendPort());
    assertEquals(port, lbRule.backendPort());
    assertEquals(TransportProtocol.TCP, lbRule.protocol());
    assertEquals(backendSubResources, lbRule.backendAddressPools());
    assertEquals(frontendIpConfigSubResource, lbRule.frontendIpConfiguration());
  }

  @Test
  public void testCreateNewLbRuleFail() {
    List<SubResource> backendSubResources = Arrays.asList((new SubResource()).withId("backend1"));
    SubResource frontendIpConfigSubResource = (new SubResource()).withId("frontendIP");
    PlatformServiceException exception =
        assertThrows(
            PlatformServiceException.class,
            () ->
                azuCloudImpl.createNewLoadBalancingRuleForPort(
                    "HTTP", 5433, backendSubResources, frontendIpConfigSubResource));
    assert (exception.getMessage().contains("Only TCP protocol is supported"));
  }

  @Test
  public void testCreateNewProbeSuccess() {
    Integer port = 5433;
    ProbeInner probe = azuCloudImpl.createNewTCPProbeForPort(port);
    assertEquals(ProbeProtocol.TCP, probe.protocol());
    assertEquals(port, probe.port());
  }

  @Test
  public void testEnsureLbRules() {
    List<Integer> portsToCheck = Arrays.asList(5433);
    BackendAddressPoolInner backendAddressPool = new BackendAddressPoolInner();
    backendAddressPool = backendAddressPool.withId("Backend1");
    List<BackendAddressPoolInner> backends = Arrays.asList(backendAddressPool);
    FrontendIpConfigurationInner frontend = new FrontendIpConfigurationInner();
    frontend = frontend.withId("Fronted");
    List<LoadBalancingRuleInner> newLbRules =
        azuCloudImpl.ensureLoadBalancingRules("TCP", portsToCheck, null, backends, frontend);
    assertEquals(1, newLbRules.size());
  }

  @Test
  public void testEnsureBackendsDetachEmptiesExistingPool() {
    BackendAddressPoolInner existingPool =
        (new BackendAddressPoolInner())
            .withId("Backend1")
            .withLoadBalancerBackendAddresses(
                List.of(new LoadBalancerBackendAddress().withIpAddress("10.0.0.4")));
    List<BackendAddressPoolInner> backends = new ArrayList<>(Arrays.asList(existingPool));
    BackendAddressPoolInner emptiedPool = (new BackendAddressPoolInner()).withId("Backend1");
    when(mockApiClient.updateIPsInBackendPool(
            eq("lb-1"), eq(Collections.<String, String>emptyMap()), eq(existingPool), isNull()))
        .thenReturn(emptiedPool);
    List<BackendAddressPoolInner> result =
        azuCloudImpl.ensureBackends(mockApiClient, "lb-1", backends, new ArrayList<NodeID>());
    assertEquals(1, result.size());
    assertEquals(emptiedPool, result.get(0));
    verify(mockApiClient)
        .updateIPsInBackendPool(
            eq("lb-1"), eq(Collections.<String, String>emptyMap()), eq(existingPool), isNull());
  }

  @Test
  public void testEnsureBackendsDetachWithNoPools() {
    List<BackendAddressPoolInner> result =
        azuCloudImpl.ensureBackends(mockApiClient, "lb-1", null, new ArrayList<NodeID>());
    assertEquals(0, result.size());
    verifyNoInteractions(mockApiClient);
  }

  @Test
  public void testEnsureProbes() {
    List<Integer> ports = Arrays.asList(5433);
    NLBHealthCheckConfiguration healthCheckConfiguration =
        new NLBHealthCheckConfiguration(ports, Protocol.TCP, new ArrayList<>());
    List<ProbeInner> newProbes =
        azuCloudImpl.ensureProbesForPorts(healthCheckConfiguration, new ArrayList<ProbeInner>());
    assertEquals(1, newProbes.size());
  }

  private static final String LB_NAME = "lbi-h6uf6zcxc5cwfm74fsld6zvpuy-westus2";
  private static final String LB_REGION = "westus2";
  private Provider azuProvider;
  private List<AvailabilityZone> lbZones;

  private void setupLbProvider() {
    azuProvider = ModelFactory.azuProvider(customer);
    AzureCloudInfo cloudInfo = CloudInfoInterface.get(azuProvider);
    cloudInfo.setAzuSubscriptionId("sub");
    cloudInfo.setAzuRG("yb-rg");
    cloudInfo.setAzuNetworkSubscriptionId("net-sub");
    cloudInfo.setAzuNetworkRG("provider-net-rg");
    Region region = Region.create(azuProvider, LB_REGION, LB_REGION, "yb-image");
    AzureRegionCloudInfo regionInfo = CloudInfoInterface.get(region);
    regionInfo.setVnet("yb-vnet");
    regionInfo.setAzuNetworkRGOverride("region-net-rg");
    lbZones =
        List.of(
            AvailabilityZone.createOrThrow(region, "westus2-1", "westus2-1", "subnet-1"),
            AvailabilityZone.createOrThrow(region, "westus2-2", "westus2-2", "subnet-2"));
    doReturn(mockApiClient).when(azuCloudImpl).getApiClient(any(), any());
  }

  private static LoadBalancerInner lb(String location, Map<String, String> tags) {
    return new LoadBalancerInner()
        .withLocation(location)
        .withTags(tags)
        .withFrontendIpConfigurations(
            List.of(new FrontendIpConfigurationInner().withPrivateIpAddress("10.0.0.5")));
  }

  private String ensureLb(Map<String, String> tags) {
    return azuCloudImpl.ensureManagedLoadBalancer(
        azuProvider, LB_REGION, LB_NAME, lbZones, List.of(5433, 9042), tags);
  }

  @Test
  public void testEnsureLbCreatesStandardLbInSubnetOfFirstZone() {
    setupLbProvider();
    when(mockApiClient.updateLoadBalancer(eq(LB_NAME), any())).thenReturn(lb(LB_REGION, Map.of()));

    assertEquals("10.0.0.5", ensureLb(Map.of("universe-name", "u1")));

    ArgumentCaptor<LoadBalancerInner> created = ArgumentCaptor.forClass(LoadBalancerInner.class);
    verify(mockApiClient).updateLoadBalancer(eq(LB_NAME), created.capture());
    assertEquals(LB_REGION, created.getValue().location());
    assertEquals(Map.of("universe-name", "u1"), created.getValue().tags());
    assertEquals(LoadBalancerSkuName.STANDARD, created.getValue().sku().name());
    FrontendIpConfigurationInner frontend = created.getValue().frontendIpConfigurations().get(0);
    assertEquals(IpAllocationMethod.DYNAMIC, frontend.privateIpAllocationMethod());
    // The region override wins over the provider network resource group, as for the VMs.
    assertEquals(
        "/subscriptions/net-sub/resourceGroups/region-net-rg/providers/Microsoft.Network"
            + "/virtualNetworks/yb-vnet/subnets/subnet-1",
        frontend.subnet().id());
  }

  @Test
  public void testEnsureLbReusesLbAndAddsTags() {
    setupLbProvider();
    when(mockApiClient.getLoadBalancerIfExists(LB_NAME))
        .thenReturn(lb(LB_REGION, Map.of("owner", "dba")));

    assertEquals("10.0.0.5", ensureLb(Map.of("universe-name", "u1")));

    verify(mockApiClient, never()).updateLoadBalancer(any(), any());
    verify(mockApiClient)
        .updateLoadBalancerTags(LB_NAME, Map.of("owner", "dba", "universe-name", "u1"));
  }

  @Test
  public void testDeleteLbSkipsMissingLb() {
    setupLbProvider();
    azuCloudImpl.deleteManagedLoadBalancer(azuProvider, LB_REGION, LB_NAME);
    verify(mockApiClient, never()).deleteLoadBalancer(any());

    when(mockApiClient.getLoadBalancerIfExists(LB_NAME)).thenReturn(lb(LB_REGION, Map.of()));
    azuCloudImpl.deleteManagedLoadBalancer(azuProvider, LB_REGION, LB_NAME);
    verify(mockApiClient).deleteLoadBalancer(LB_NAME);
  }

  @Test
  public void describeNodeDataDiskSpecIsInstanceOnlyWithoutDataDisks() {
    doReturn(mockApiClient).when(azuCloudImpl).getApiClient(any(), any());
    VirtualMachineInner vm =
        new VirtualMachineInner()
            .withStorageProfile(new StorageProfile())
            .withHardwareProfile(
                new HardwareProfile().withVmSize(VirtualMachineSizeTypes.STANDARD_D4S_V3));
    when(mockApiClient.getVirtulMachineDetailsByName("n1")).thenReturn(vm);
    NodeDetails node = new NodeDetails();
    node.nodeName = "n1";
    node.cloudInfo = new CloudSpecificInfo();
    node.cloudInfo.region = "us-west1";

    CloudAPI.NodeDiskSpec spec = azuCloudImpl.describeNodeDataDiskSpec(defaultProvider, node).get();
    assertFalse(spec.hasDataDisks());
    assertEquals(VirtualMachineSizeTypes.STANDARD_D4S_V3.toString(), spec.getInstanceType());
    verify(mockApiClient, never()).getDiskByName(any());
  }

  private static ResourceSkuInner sku(String resourceType, String name, String... capabilities)
      throws IOException {
    StringBuilder caps = new StringBuilder();
    for (int i = 0; i < capabilities.length; i += 2) {
      if (caps.length() > 0) {
        caps.append(',');
      }
      caps.append(
          String.format(
              "{\"name\": \"%s\", \"value\": \"%s\"}", capabilities[i], capabilities[i + 1]));
    }
    String json =
        String.format(
            "{\"resourceType\": \"%s\", \"name\": \"%s\", \"capabilities\": [%s]}",
            resourceType, name, caps);
    try (JsonReader reader = JsonProviders.createReader(json)) {
      return ResourceSkuInner.fromJson(reader);
    }
  }

  private static BaselineDiskLimit limit(Double throughputMBps, Integer iops) {
    BaselineDiskLimit limit = new BaselineDiskLimit();
    limit.throughputMBps = throughputMBps;
    limit.iops = iops;
    return limit;
  }

  @Test
  @SuppressWarnings("unchecked")
  public void testGetInstanceTypeDiskLimitsFromSkus() throws IOException {
    List<ResourceSkuInner> skus =
        List.of(
            sku(
                "virtualMachines",
                "Standard_D4s_v3",
                "vCPUs",
                "4",
                "UncachedDiskBytesPerSecond",
                "100663296",
                "UncachedDiskIOPS",
                "6400"),
            sku("virtualMachines", "Standard_E4s_v3", "UncachedDiskIOPS", "6400"),
            sku("virtualMachines", "Standard_F4s_v2", "vCPUs", "4"),
            sku(
                "virtualMachines",
                "Standard_L8s_v3",
                "UncachedDiskBytesPerSecond",
                "abc",
                "UncachedDiskIOPS",
                "0"),
            sku("virtualMachines", "Standard_D8s_v3", "UncachedDiskIOPS", "12800"),
            sku("disks", "Standard_D4s_v3", "UncachedDiskIOPS", "1"));
    doReturn(mockApiClient).when(azuCloudImpl).getApiClient(any(), any());
    PagedIterable<ResourceSkuInner> paged = mock(PagedIterable.class);
    when(paged.iterator()).thenReturn(skus.iterator());
    when(mockApiClient.listResourceSkus("westus2")).thenReturn(paged);

    Map<String, BaselineDiskLimit> limits =
        azuCloudImpl.getInstanceTypeDiskLimits(
            defaultProvider,
            "westus2",
            Set.of("Standard_D4s_v3", "Standard_E4s_v3", "Standard_F4s_v2", "Standard_L8s_v3"));

    assertEquals(
        Map.of(
            "Standard_D4s_v3", limit(100.663296, 6400),
            "Standard_E4s_v3", limit(null, 6400)),
        limits);
  }

  @Test
  @SuppressWarnings("unchecked")
  public void testGetInstanceTypeDiskLimitsListsSkusOfRegion() throws IOException {
    doReturn(mockApiClient).when(azuCloudImpl).getApiClient(any(), any());
    PagedIterable<ResourceSkuInner> paged = mock(PagedIterable.class);
    when(paged.iterator())
        .thenReturn(
            List.of(sku("virtualMachines", "Standard_D4s_v3", "UncachedDiskIOPS", "6400"))
                .iterator());
    when(mockApiClient.listResourceSkus("westus2")).thenReturn(paged);

    Map<String, BaselineDiskLimit> limits =
        azuCloudImpl.getInstanceTypeDiskLimits(
            defaultProvider, "westus2", Set.of("Standard_D4s_v3"));

    assertEquals(Map.of("Standard_D4s_v3", limit(null, 6400)), limits);
    verify(azuCloudImpl).getApiClient(defaultProvider, "westus2");
  }

  @Test
  public void testGetInstanceTypeDiskLimitsSkipsCallForNoTypes() {
    assertEquals(
        Collections.emptyMap(),
        azuCloudImpl.getInstanceTypeDiskLimits(defaultProvider, "westus2", Set.of()));
    verify(azuCloudImpl, never()).getApiClient(any(), any());
  }
}
