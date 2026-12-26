// Copyright (c) YugabyteDB, Inc.

package api.v2.handlers;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertNull;

import api.v2.models.AwsProviderNetworkRegion;
import api.v2.models.AwsProviderNetworkSpec;
import api.v2.models.AwsProviderNetworkZone;
import api.v2.models.AzuProviderNetworkSpec;
import api.v2.models.GcpProviderNetworkSpec;
import api.v2.models.ProviderNetworkCloud;
import com.google.common.collect.ImmutableMap;
import com.yugabyte.yw.cloud.network.ProviderNetworkFinding;
import com.yugabyte.yw.cloud.network.ProviderNetworkFinding.Check;
import com.yugabyte.yw.common.PlatformServiceException;
import java.util.List;
import org.junit.Test;
import play.libs.Json;

public class ProviderValidationErrorsTest {

  private static final AwsProviderNetworkSpec AWS =
      new AwsProviderNetworkSpec()
          .cloud(ProviderNetworkCloud.ProviderNetworkCloudAws)
          .regions(
              List.of(
                  new AwsProviderNetworkRegion().code("us-west-2"),
                  new AwsProviderNetworkRegion()
                      .code("us-east-1")
                      .zones(List.of(new AwsProviderNetworkZone().code("us-east-1a")))));
  private static final GcpProviderNetworkSpec GCP =
      new GcpProviderNetworkSpec().cloud(ProviderNetworkCloud.ProviderNetworkCloudGcp);
  private static final AzuProviderNetworkSpec AZU =
      new AzuProviderNetworkSpec().cloud(ProviderNetworkCloud.ProviderNetworkCloudAzu);

  @Test
  public void awsKeys() {
    assertEquals(
        "network.regions[1].vpc_id",
        ProviderValidationErrors.toV2Field("REGION.us-east-1.VPC", AWS));
    assertEquals(
        "network.regions[0].security_group_ids",
        ProviderValidationErrors.toV2Field("REGION.us-west-2.SECURITY_GROUP", AWS));
    assertEquals(
        "network.regions[1].zones",
        ProviderValidationErrors.toV2Field("REGION.us-east-1.SUBNETS", AWS));
    assertEquals(
        "network.regions[0]", ProviderValidationErrors.toV2Field("REGION.us-west-2.DRY_RUN", AWS));
    assertEquals("ports.ssh", ProviderValidationErrors.toV2Field("SSH_PORT", AWS));
    assertNull(ProviderValidationErrors.toV2Field("REGION.eu-west-1.VPC", AWS));
    assertNull(ProviderValidationErrors.toV2Field("IAM", AWS));
  }

  @Test
  public void jsonPaths() {
    assertEquals(
        "network.regions[2].subnet",
        ProviderValidationErrors.toV2Field("$.regions[2].zones[0].subnet", GCP));
    assertEquals(
        "network.regions[0].zones[1].subnet",
        ProviderValidationErrors.toV2Field("$.regions[0].zones[1].subnet", AZU));
    assertEquals(
        "network.regions[0].zones[1].secondary_subnet_id",
        ProviderValidationErrors.toV2Field("$.regions[0].zones[1].secondarySubnet", AWS));
    assertEquals(
        "network.regions[0].security_group",
        ProviderValidationErrors.toV2Field(
            "$.regions[0].details.cloudInfo.azu.securityGroupId", AZU));
    assertEquals(
        "network.regions[0].vnet",
        ProviderValidationErrors.toV2Field("$.regions[0].details.cloudInfo.azu.vnet", AZU));
    assertEquals(
        "network.network",
        ProviderValidationErrors.toV2Field("$.details.cloudInfo.gcp.destVpcId", GCP));
    assertEquals(
        "network.firewall_tags",
        ProviderValidationErrors.toV2Field("$.details.cloudInfo.gcp.ybFirewallTags", GCP));
    assertEquals(
        "network.resource_group",
        ProviderValidationErrors.toV2Field("$.details.cloudInfo.azu.azuRG", AZU));
  }

  @Test
  public void fieldErrorsOfAnException() {
    PlatformServiceException e =
        new PlatformServiceException(
            400,
            Json.toJson(
                ImmutableMap.of(
                    "errorSource", List.of("providerValidation"),
                    "REGION.us-west-2.VPC", List.of("Vpc details extraction failed"),
                    "NTP_SERVERS", List.of("bad server"))));
    List<ProviderNetworkFinding> findings = ProviderValidationErrors.fromV1(e, AWS);
    assertEquals(
        List.of(
            new ProviderNetworkFinding(
                "network.regions[0].vpc_id", Check.PROVIDER, "Vpc details extraction failed"),
            new ProviderNetworkFinding("", Check.PROVIDER, "NTP_SERVERS: bad server")),
        findings);
  }

  @Test
  public void fieldOfTheV1ProviderOnlyIsForTheWholeProvider() {
    // The spec has no client secret: YBA uses the host's identity.
    String key = "$.details.cloudInfo.azu.azuClientSecret";
    assertNull(ProviderValidationErrors.toV2Field(key, AZU));
    PlatformServiceException e =
        new PlatformServiceException(
            400, Json.toJson(ImmutableMap.of(key, List.of("Invalid client secret"))));
    assertEquals(
        List.of(new ProviderNetworkFinding("", Check.PROVIDER, key + ": Invalid client secret")),
        ProviderValidationErrors.fromV1(e, AZU));
  }

  @Test
  public void fieldOfAV1OnlyGcpFieldIsForTheWholeProvider() {
    String key = "$.details.cloudInfo.gcp.useHostCredentials";
    assertNull(ProviderValidationErrors.toV2Field(key, GCP));
    PlatformServiceException e =
        new PlatformServiceException(
            400, Json.toJson(ImmutableMap.of(key, List.of("Host credentials are not available"))));
    assertEquals(
        List.of(
            new ProviderNetworkFinding(
                "", Check.PROVIDER, key + ": Host credentials are not available")),
        ProviderValidationErrors.fromV1(e, GCP));
  }

  @Test
  public void plainMessage() {
    PlatformServiceException e =
        new PlatformServiceException(400, "Invalid GCP-SA Credentials [check logs for more info]");
    assertEquals(
        List.of(
            new ProviderNetworkFinding(
                "", Check.PROVIDER, "Invalid GCP-SA Credentials [check logs for more info]")),
        ProviderValidationErrors.fromV1(e, GCP));
  }
}
