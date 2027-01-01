// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyList;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.doNothing;
import static org.mockito.Mockito.doThrow;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.spy;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;

import api.v2.models.AwsProviderNetworkRegion;
import api.v2.models.AwsProviderNetworkSpec;
import api.v2.models.AwsProviderNetworkZone;
import api.v2.models.AzuProviderNetworkRegion;
import api.v2.models.AzuProviderNetworkSpec;
import api.v2.models.AzuProviderNetworkZone;
import api.v2.models.GcpProviderNetworkRegion;
import api.v2.models.GcpProviderNetworkSpec;
import api.v2.models.ProviderNetworkCloud;
import api.v2.models.ProviderNetworkSpec;
import api.v2.models.ProviderValidationPorts;
import api.v2.models.ProviderValidationSpec;
import com.google.common.collect.ImmutableMap;
import com.yugabyte.yw.cloud.CloudAPI;
import com.yugabyte.yw.cloud.network.NetworkPorts;
import com.yugabyte.yw.cloud.network.ProviderNetworkFinding;
import com.yugabyte.yw.cloud.network.ProviderNetworkFinding.Check;
import com.yugabyte.yw.cloud.network.ProviderNetworkValidator;
import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.TaskExecutionException;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Region;
import com.yugabyte.yw.models.helpers.CloudInfoInterface;
import com.yugabyte.yw.models.helpers.provider.AzureCloudInfo;
import com.yugabyte.yw.models.helpers.provider.GCPCloudInfo;
import com.yugabyte.yw.models.helpers.provider.ProviderValidator;
import java.util.List;
import org.junit.Before;
import org.junit.Test;
import org.mockito.ArgumentCaptor;
import play.libs.Json;

public class ValidateProviderTest extends FakeDBApplication {

  private Customer customer;
  private ProviderValidator providerValidator;
  private ProviderNetworkValidator networkValidator;
  private CloudAPI cloudAPI;

  @Before
  public void setUp() {
    customer = ModelFactory.testCustomer();
    providerValidator = mock(ProviderValidator.class);
    networkValidator = mock(ProviderNetworkValidator.class);
    cloudAPI = mock(CloudAPI.class);
    when(cloudAPI.isValidCreds(any())).thenReturn(true);
  }

  private ValidateProvider task(ProviderValidationSpec spec) {
    CloudAPI.Factory factory = mock(CloudAPI.Factory.class);
    when(factory.get(any())).thenReturn(cloudAPI);
    ValidateProvider task =
        spy(
            new ValidateProvider(
                app.injector().instanceOf(BaseTaskDependencies.class),
                providerValidator,
                networkValidator,
                factory));
    // No running task to save the params through: they stay on the task's params object.
    doNothing().when(task).saveResult();
    ValidateProvider.Params params = new ValidateProvider.Params();
    params.customerUUID = customer.getUuid();
    params.spec = Json.toJson(spec);
    task.initialize(params);
    return task;
  }

  private static ProviderValidationSpec spec(ProviderNetworkSpec network) {
    return new ProviderValidationSpec().network(network);
  }

  private static AwsProviderNetworkSpec aws() {
    return new AwsProviderNetworkSpec()
        .cloud(ProviderNetworkCloud.ProviderNetworkCloudAws)
        .regions(
            List.of(
                new AwsProviderNetworkRegion()
                    .code("us-west-2")
                    .vpcId("vpc-1")
                    .securityGroupIds(List.of("sg-1", "sg-2"))
                    .zones(
                        List.of(
                            new AwsProviderNetworkZone().code("us-west-2a").subnetId("subnet-a"),
                            new AwsProviderNetworkZone()
                                .code("us-west-2b")
                                .subnetId("subnet-b")
                                .secondarySubnetId("subnet-s")))));
  }

  private Provider validatedProvider() {
    ArgumentCaptor<Provider> provider = ArgumentCaptor.forClass(Provider.class);
    verify(providerValidator).validate(provider.capture(), eq(null));
    return provider.getValue();
  }

  @Test
  public void passingChecks() {
    ValidateProvider task = task(spec(aws()).ports(new ProviderValidationPorts().ysql(5434)));
    task.run();
    assertTrue(task.params().result.errors.isEmpty());

    // The v1 provider that the v1 validators and the network checks get, not saved.
    Provider provider = validatedProvider();
    assertEquals("aws", provider.getCode());
    assertTrue(Provider.getAll(customer.getUuid()).isEmpty());
    Region region = provider.getRegions().get(0);
    assertEquals("vpc-1", region.getVnetName());
    assertEquals("sg-1,sg-2", region.getSecurityGroupId());
    assertEquals("subnet-b", region.getZones().get(1).getSubnet());
    assertEquals("subnet-s", region.getZones().get(1).getSecondarySubnet());
    ArgumentCaptor<NetworkPorts> ports = ArgumentCaptor.forClass(NetworkPorts.class);
    verify(networkValidator).validate(any(), ports.capture(), anyList());
    assertEquals(5434, ports.getValue().ysql());
    assertEquals(NetworkPorts.DEFAULTS.ssh(), ports.getValue().ssh());
    assertEquals(Integer.valueOf(22), provider.getDetails().getSshPort());
  }

  @Test
  public void sshPortOfTheSpecIsTheV1ProvidersSshPort() {
    ValidateProvider task = task(spec(aws()).ports(new ProviderValidationPorts().ssh(2222)));
    task.run();
    // The v1 validators check the SSH port of the provider's details.
    assertEquals(Integer.valueOf(2222), validatedProvider().getDetails().getSshPort());
  }

  @Test
  public void gcpAndAzureProviders() {
    task(spec(
            new GcpProviderNetworkSpec()
                .cloud(ProviderNetworkCloud.ProviderNetworkCloudGcp)
                .project("proj")
                .network("net")
                .firewallTags(List.of("yb", "db"))
                .regions(
                    List.of(new GcpProviderNetworkRegion().code("us-central1").subnet("sub")))))
        .run();
    Provider gcp = validatedProvider();
    GCPCloudInfo gcpInfo = CloudInfoInterface.get(gcp);
    assertEquals("proj", gcpInfo.getGceProject());
    assertEquals("net", gcpInfo.getDestVpcId());
    assertEquals("yb,db", gcpInfo.getYbFirewallTags());
    assertTrue(gcpInfo.getUseHostCredentials());
    assertEquals("sub", gcp.getRegions().get(0).getZones().get(0).getSubnet());

    providerValidator = mock(ProviderValidator.class);
    task(spec(
            new AzuProviderNetworkSpec()
                .cloud(ProviderNetworkCloud.ProviderNetworkCloudAzu)
                .subscriptionId("sub-1")
                .resourceGroup("rg")
                .networkResourceGroup("net-rg")
                .regions(
                    List.of(
                        new AzuProviderNetworkRegion()
                            .code("westus2")
                            .vnet("vnet")
                            .securityGroup("nsg")
                            .zones(
                                List.of(
                                    new AzuProviderNetworkZone()
                                        .code("westus2-1")
                                        .subnet("subnet")))))))
        .run();
    Provider azu = validatedProvider();
    AzureCloudInfo azuInfo = CloudInfoInterface.get(azu);
    assertEquals("sub-1", azuInfo.getAzuSubscriptionId());
    assertEquals("net-rg", azuInfo.getAzuNetworkRG());
    assertEquals("vnet", azu.getRegions().get(0).getVnetName());
    assertEquals("nsg", azu.getRegions().get(0).getSecurityGroupId());
  }

  @Test
  public void v1AndNetworkErrorsFailTheTask() {
    doThrow(
            new PlatformServiceException(
                400,
                Json.toJson(
                    ImmutableMap.of(
                        "REGION.us-west-2.VPC", List.of("Vpc details extraction failed")))))
        .when(providerValidator)
        .validate(any(Provider.class), eq(null));
    when(networkValidator.validate(any(), any(), anyList()))
        .thenReturn(
            List.of(
                new ProviderNetworkFinding(
                    "network.regions[0].zones[0].subnet_id", Check.CIDR_OVERLAP, "overlaps")));
    ValidateProvider task = task(spec(aws()));
    TaskExecutionException e = assertThrows(TaskExecutionException.class, task::run);
    assertTrue(e.getMessage(), e.getMessage().startsWith("PROVIDER_VALIDATION_FAILED: 2 check(s)"));
    assertEquals(
        List.of(
            new ProviderNetworkFinding(
                "network.regions[0].vpc_id", Check.PROVIDER, "Vpc details extraction failed"),
            new ProviderNetworkFinding(
                "network.regions[0].zones[0].subnet_id", Check.CIDR_OVERLAP, "overlaps")),
        task.params().result.errors);
    verify(task).saveResult();
  }

  @Test
  public void invalidCredentialsStopTheChecks() {
    when(cloudAPI.isValidCreds(any())).thenReturn(false);
    ValidateProvider task = task(spec(aws()));
    assertThrows(TaskExecutionException.class, task::run);
    assertEquals(1, task.params().result.errors.size());
    assertEquals("", task.params().result.errors.get(0).field());
    verify(providerValidator, never()).validate(any(Provider.class), any());
    verify(networkValidator, never()).validate(any(), any(), anyList());
  }

  @Test
  public void unexpectedFailureIsAnInternalError() {
    when(networkValidator.validate(any(), any(), anyList()))
        .thenThrow(new IllegalStateException("boom"));
    ValidateProvider task = task(spec(aws()));
    assertThrows(TaskExecutionException.class, task::run);
    assertEquals(Check.INTERNAL, task.params().result.errors.get(0).check());
  }

  @Test
  public void resultSurvivesTheParamsJson() {
    when(networkValidator.validate(any(), any(), anyList()))
        .thenAnswer(
            invocation -> {
              List<String> warnings = invocation.getArgument(2);
              warnings.add("skipped");
              return List.of(new ProviderNetworkFinding("ports.ssh", Check.PORT, "closed"));
            });
    ValidateProvider task = task(spec(aws()));
    assertThrows(TaskExecutionException.class, task::run);
    ValidateProvider.Params read =
        Json.fromJson(Json.toJson(task.params()), ValidateProvider.Params.class);
    assertEquals(task.params().result.errors, read.result.errors);
    assertEquals(List.of("skipped"), read.result.warnings);
  }
}
