// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.api.v2;

import static com.yugabyte.yw.api.v2.CustomerRegistrationApiTest.registerOk;
import static com.yugabyte.yw.api.v2.CustomerRegistrationApiTest.registrationSpec;
import static com.yugabyte.yw.common.AssertHelper.assertAuditEntry;
import static com.yugabyte.yw.common.AssertHelper.assertPlatformException;
import static org.junit.Assert.assertEquals;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.verifyNoInteractions;
import static org.mockito.Mockito.when;
import static play.inject.Bindings.bind;
import static play.mvc.Http.Status.BAD_GATEWAY;
import static play.mvc.Http.Status.BAD_REQUEST;
import static play.mvc.Http.Status.NOT_FOUND;
import static play.mvc.Http.Status.OK;
import static play.mvc.Http.Status.UNAUTHORIZED;
import static play.test.Helpers.contentAsString;

import com.fasterxml.jackson.databind.JsonNode;
import com.yugabyte.yw.cloud.CloudNetworkLookup.ListError;
import com.yugabyte.yw.cloud.CloudNetworkLookup.Network;
import com.yugabyte.yw.cloud.CloudNetworkLookup.NetworkDetails;
import com.yugabyte.yw.cloud.CloudNetworkLookup.Page;
import com.yugabyte.yw.cloud.CloudNetworkLookup.Scope;
import com.yugabyte.yw.cloud.CloudNetworkLookup.SecurityGroup;
import com.yugabyte.yw.cloud.CloudNetworkLookup.Subnet;
import com.yugabyte.yw.cloud.aws.AWSNetworkLookup;
import com.yugabyte.yw.cloud.azu.AZUNetworkLookup;
import com.yugabyte.yw.cloud.gcp.GCPNetworkLookup;
import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.controllers.TokenAuthenticator;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.Users;
import java.util.List;
import java.util.Optional;
import java.util.UUID;
import org.junit.Before;
import org.junit.Test;
import org.mockito.ArgumentCaptor;
import play.Application;
import play.libs.Json;
import play.mvc.Result;
import play.test.Helpers;

public class CloudResourcesApiTest extends FakeDBApplication {

  private final AWSNetworkLookup awsLookup = mock(AWSNetworkLookup.class);
  private final GCPNetworkLookup gcpLookup = mock(GCPNetworkLookup.class);
  private final AZUNetworkLookup azuLookup = mock(AZUNetworkLookup.class);

  private UUID customerUuid;
  private String apiToken;

  @Override
  protected Application provideApplication() {
    return provideApplication(
        app ->
            app.overrides(bind(AWSNetworkLookup.class).toInstance(awsLookup))
                .overrides(bind(GCPNetworkLookup.class).toInstance(gcpLookup))
                .overrides(bind(AZUNetworkLookup.class).toInstance(azuLookup)));
  }

  @Before
  public void registerSuperAdmin() {
    JsonNode registration = registerOk(app, registrationSpec("admin@example.com"), null);
    customerUuid = UUID.fromString(registration.get("customer_uuid").asText());
    apiToken = registration.get("api_token").asText();
    when(mockHostCloudDetector.getHostCloud()).thenReturn(Optional.empty());
  }

  private Result get(String pathAndQuery, String token) {
    return Helpers.route(
        app,
        Helpers.fakeRequest(
                "GET", "/api/v2/customers/" + customerUuid + "/cloud-resources/" + pathAndQuery)
            .header(TokenAuthenticator.API_TOKEN_HEADER, token));
  }

  private JsonNode getOk(String pathAndQuery) {
    Result result = get(pathAndQuery, apiToken);
    assertEquals(contentAsString(result), OK, result.status());
    return Json.parse(contentAsString(result));
  }

  // Helpers.route rethrows a handler's PlatformServiceException; the error handler would answer
  // with its status.
  private int errorStatus(String pathAndQuery) {
    return assertPlatformException(() -> get(pathAndQuery, apiToken)).status();
  }

  @Test
  public void awsNetworks() {
    when(awsLookup.listNetworks(any()))
        .thenReturn(
            new Page<>(
                List.of(new Network("vpc-1", "prod", List.of("10.0.0.0/16"), "us-west-2", null)),
                false,
                null));

    JsonNode body = getOk("aws/networks?region=us-west-2");

    assertEquals(
        Json.parse(
            "{\"items\": [{\"id\": \"vpc-1\", \"name\": \"prod\", \"cidrs\": [\"10.0.0.0/16\"],"
                + " \"region\": \"us-west-2\"}], \"truncated\": false}"),
        body);
    ArgumentCaptor<Scope> scope = ArgumentCaptor.forClass(Scope.class);
    verify(awsLookup).listNetworks(scope.capture());
    assertEquals(Scope.builder().region("us-west-2").build(), scope.getValue());
    // Reads aren't audited.
    assertAuditEntry(1, customerUuid);
  }

  @Test
  public void awsNetworkDetails() {
    when(awsLookup.getNetworkDetails(any(), eq("vpc-1")))
        .thenReturn(
            new NetworkDetails(
                new Network("vpc-1", "prod", List.of("10.0.0.0/16"), "us-west-2", null),
                new Page<>(
                    List.of(new Subnet("subnet-1", null, "us-west-2", "us-west-2a", "10.0.1.0/24")),
                    true,
                    null),
                new Page<>(
                    List.of(new SecurityGroup("sg-1", "yb", "YB", "us-west-2", null)), false, null),
                Page.empty()));

    assertEquals(
        Json.parse(
            "{\"network\": {\"id\": \"vpc-1\", \"name\": \"prod\", \"cidrs\":"
                + " [\"10.0.0.0/16\"], \"region\": \"us-west-2\"},"
                + " \"subnets\": {\"items\": [{\"id\": \"subnet-1\", \"region\": \"us-west-2\","
                + " \"zone\": \"us-west-2a\", \"cidr\": \"10.0.1.0/24\"}], \"truncated\": true},"
                + " \"security_groups\": {\"items\": [{\"id\": \"sg-1\", \"name\": \"yb\","
                + " \"description\": \"YB\", \"region\": \"us-west-2\"}], \"truncated\": false},"
                + " \"firewall_tags\": {\"items\": [], \"truncated\": false}}"),
        getOk("aws/networks/vpc-1?region=us-west-2"));
  }

  @Test
  public void listErrorIsReturnedWithTheOtherLists() {
    when(awsLookup.getNetworkDetails(any(), eq("vpc-1")))
        .thenReturn(
            new NetworkDetails(
                new Network("vpc-1", null, List.of("10.0.0.0/16"), "us-west-2", null),
                new Page<>(
                    List.of(new Subnet("subnet-1", null, "us-west-2", "us-west-2a", "10.0.1.0/24")),
                    false,
                    null),
                Page.failed(
                    new ListError(
                        ListError.PERMISSION_DENIED,
                        "not authorized to perform ec2:DescribeSecurityGroups")),
                Page.empty()));

    JsonNode body = getOk("aws/networks/vpc-1?region=us-west-2");

    assertEquals(1, body.get("subnets").get("items").size());
    assertEquals(
        Json.parse(
            "{\"items\": [], \"truncated\": false, \"error\": {\"code\": \"permission_denied\","
                + " \"message\": \"not authorized to perform ec2:DescribeSecurityGroups\"}}"),
        body.get("security_groups"));
  }

  @Test
  public void awsRequiresRegion() {
    assertEquals(BAD_REQUEST, errorStatus("aws/networks"));
    verifyNoInteractions(awsLookup);
  }

  @Test
  public void parametersOfOtherCloudsAreRejected() {
    assertEquals(BAD_REQUEST, errorStatus("aws/networks?region=us-west-2&project=p"));
    assertEquals(BAD_REQUEST, errorStatus("gcp/networks?project=p&subscription_id=s"));
    assertEquals(BAD_REQUEST, errorStatus("azu/networks?subscription_id=s&project=p"));
    verifyNoInteractions(awsLookup, gcpLookup, azuLookup);
  }

  @Test
  public void unknownCloudIsBadRequest() {
    assertEquals(BAD_REQUEST, errorStatus("oci/networks?region=r"));
  }

  @Test
  public void gcpProjectDefaultsToHostProject() {
    when(mockHostCloudDetector.getHostCloud()).thenReturn(Optional.of(CloudType.gcp));
    when(mockCloudQueryHelper.getCurrentHostInfo(CloudType.gcp))
        .thenReturn(Json.parse("{\"project\": \"host-proj\", \"region\": \"us-west1\"}"));
    when(gcpLookup.listNetworks(any())).thenReturn(Page.empty());

    getOk("gcp/networks?region=us-west1");

    ArgumentCaptor<Scope> scope = ArgumentCaptor.forClass(Scope.class);
    verify(gcpLookup).listNetworks(scope.capture());
    assertEquals(Scope.builder().project("host-proj").region("us-west1").build(), scope.getValue());
  }

  @Test
  public void gcpExplicitProjectSkipsHostMetadata() {
    when(gcpLookup.getNetworkDetails(any(), eq("yb-net")))
        .thenReturn(
            new NetworkDetails(
                new Network("yb-net", "yb-net", List.of(), null, null),
                Page.empty(),
                Page.empty(),
                new Page<>(List.of("yb-db"), false, null)));

    JsonNode body = getOk("gcp/networks/yb-net?project=shared-host");

    assertEquals(
        Json.parse("{\"items\": [\"yb-db\"], \"truncated\": false}"), body.get("firewall_tags"));
    ArgumentCaptor<Scope> scope = ArgumentCaptor.forClass(Scope.class);
    verify(gcpLookup).getNetworkDetails(scope.capture(), eq("yb-net"));
    assertEquals(Scope.builder().project("shared-host").build(), scope.getValue());
    verify(mockCloudQueryHelper, never()).getCurrentHostInfo(any());
  }

  @Test
  public void removedListPathsAreNotRouted() {
    assertEquals(NOT_FOUND, get("aws/networks/vpc-1/subnets?region=us-west-2", apiToken).status());
    verifyNoInteractions(awsLookup);
  }

  @Test
  public void azureSubscriptionDefaultsToHostSubscription() {
    when(mockHostCloudDetector.getHostCloud()).thenReturn(Optional.of(CloudType.azu));
    when(mockCloudQueryHelper.getCurrentHostInfo(CloudType.azu))
        .thenReturn(
            Json.parse("{\"compute\": {\"subscriptionId\": \"sub-1\", \"location\": \"eastus\"}}"));
    when(azuLookup.getNetworkDetails(any(), eq("yb-vnet")))
        .thenReturn(
            new NetworkDetails(
                new Network("yb-vnet", "yb-vnet", List.of("10.0.0.0/16"), "eastus", "rg"),
                Page.empty(),
                new Page<>(
                    List.of(new SecurityGroup("nsg", "nsg", null, "eastus", "rg")), false, null),
                Page.empty()));

    JsonNode body = getOk("azu/networks/yb-vnet?resource_group=rg");

    assertEquals(
        Json.parse(
            "{\"items\": [{\"id\": \"nsg\", \"name\": \"nsg\", \"region\": \"eastus\","
                + " \"resource_group\": \"rg\"}], \"truncated\": false}"),
        body.get("security_groups"));
    ArgumentCaptor<Scope> scope = ArgumentCaptor.forClass(Scope.class);
    verify(azuLookup).getNetworkDetails(scope.capture(), eq("yb-vnet"));
    assertEquals(
        Scope.builder().subscriptionId("sub-1").resourceGroup("rg").build(), scope.getValue());
  }

  @Test
  public void lookupErrorsKeepTheirStatus() {
    when(azuLookup.getNetworkDetails(any(), eq("nope")))
        .thenThrow(new PlatformServiceException(NOT_FOUND, "VNet nope not found"));
    when(azuLookup.listNetworks(any()))
        .thenThrow(new PlatformServiceException(BAD_GATEWAY, "Azure lookup of VNets failed"));

    assertEquals(NOT_FOUND, errorStatus("azu/networks/nope?subscription_id=s"));
    assertEquals(BAD_GATEWAY, errorStatus("azu/networks?subscription_id=s"));
  }

  @Test
  public void noTokenIsUnauthorized() {
    Result result =
        Helpers.route(
            app,
            Helpers.fakeRequest(
                "GET",
                "/api/v2/customers/" + customerUuid + "/cloud-resources/aws/networks?region=r"));

    assertEquals(contentAsString(result), UNAUTHORIZED, result.status());
  }

  @Test
  public void readOnlyUserIsUnauthorized() {
    Users readOnly =
        ModelFactory.testUser(
            Customer.getOrBadRequest(customerUuid), "ro@example.com", Users.Role.ReadOnly);

    // The lookups use the host identity in any project or subscription it reaches, so they need
    // the permission to create a provider. The authorization layer answers its absence with 401.
    Result result = get("aws/networks?region=us-west-2", readOnly.upsertApiToken());

    assertEquals(contentAsString(result), UNAUTHORIZED, result.status());
    verifyNoInteractions(awsLookup);
  }

  @Test
  public void connectOnlyUserIsUnauthorized() {
    Users connectOnly =
        ModelFactory.testUser(
            Customer.getOrBadRequest(customerUuid), "co@example.com", Users.Role.ConnectOnly);

    Result result = get("aws/networks?region=us-west-2", connectOnly.upsertApiToken());

    assertEquals(contentAsString(result), UNAUTHORIZED, result.status());
    verifyNoInteractions(awsLookup);
  }
}
