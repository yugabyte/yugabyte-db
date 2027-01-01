// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.cloud.network;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyString;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;

import api.v2.mappers.ProviderValidationMapper;
import api.v2.models.AwsProviderNetworkRegion;
import api.v2.models.AwsProviderNetworkSpec;
import api.v2.models.AwsProviderNetworkZone;
import api.v2.models.ProviderNetworkCloud;
import com.yugabyte.yw.cloud.aws.AWSCloudImpl;
import com.yugabyte.yw.cloud.network.NetworkFacts.Reach;
import com.yugabyte.yw.cloud.network.NetworkFacts.SubnetFact;
import com.yugabyte.yw.cloud.network.ProviderNetworkFinding.Check;
import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.common.CloudQueryHelper;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.models.Provider;
import java.util.ArrayList;
import java.util.List;
import java.util.UUID;
import org.junit.Before;
import org.junit.Test;
import play.libs.Json;
import software.amazon.awssdk.services.ec2.Ec2Client;
import software.amazon.awssdk.services.ec2.model.DescribeRouteTablesRequest;
import software.amazon.awssdk.services.ec2.model.DescribeRouteTablesResponse;
import software.amazon.awssdk.services.ec2.model.DescribeSecurityGroupsRequest;
import software.amazon.awssdk.services.ec2.model.DescribeSecurityGroupsResponse;
import software.amazon.awssdk.services.ec2.model.DescribeSubnetsRequest;
import software.amazon.awssdk.services.ec2.model.DescribeSubnetsResponse;
import software.amazon.awssdk.services.ec2.model.Ec2Exception;
import software.amazon.awssdk.services.ec2.model.IpPermission;
import software.amazon.awssdk.services.ec2.model.IpRange;
import software.amazon.awssdk.services.ec2.model.Route;
import software.amazon.awssdk.services.ec2.model.RouteState;
import software.amazon.awssdk.services.ec2.model.RouteTable;
import software.amazon.awssdk.services.ec2.model.RouteTableAssociation;
import software.amazon.awssdk.services.ec2.model.SecurityGroup;
import software.amazon.awssdk.services.ec2.model.Subnet;
import software.amazon.awssdk.services.ec2.model.UserIdGroupPair;

public class AwsNetworkFactsCollectorTest extends FakeDBApplication {

  private static final Ipv4Cidr HOST = Ipv4Cidr.parse("10.9.0.5").get();

  private AWSCloudImpl awsCloudImpl;
  private CloudQueryHelper cloudQueryHelper;
  private Ec2Client ec2;
  private Provider provider;

  @Before
  public void setUp() {
    awsCloudImpl = mock(AWSCloudImpl.class);
    cloudQueryHelper = mock(CloudQueryHelper.class);
    when(cloudQueryHelper.getCurrentHostInfo(CloudType.aws))
        .thenReturn(Json.newObject().put("vpc-id", "vpc-yba").put("privateIp", "10.9.0.5"));
    ec2 = mock(Ec2Client.class);
    when(awsCloudImpl.getEC2Client(any(), anyString())).thenReturn(ec2);
    provider =
        ProviderValidationMapper.toV1Provider(
            UUID.randomUUID(),
            new AwsProviderNetworkSpec()
                .cloud(ProviderNetworkCloud.ProviderNetworkCloudAws)
                .regions(
                    List.of(
                        new AwsProviderNetworkRegion()
                            .code("us-west-2")
                            .vpcId("vpc-1")
                            .securityGroupIds(List.of("sg-1"))
                            .zones(
                                List.of(
                                    new AwsProviderNetworkZone()
                                        .code("us-west-2a")
                                        .subnetId("subnet-a"),
                                    new AwsProviderNetworkZone()
                                        .code("us-west-2b")
                                        .subnetId("subnet-b"))))));
    when(ec2.describeSubnets(any(DescribeSubnetsRequest.class)))
        .thenReturn(
            DescribeSubnetsResponse.builder()
                .subnets(
                    Subnet.builder().subnetId("subnet-a").cidrBlock("10.0.1.0/24").build(),
                    Subnet.builder().subnetId("subnet-b").cidrBlock("10.0.2.0/24").build())
                .build());
    // The nodes reach each other through the group itself; the YBA host gets SSH and the node
    // agent only.
    when(ec2.describeSecurityGroups(any(DescribeSecurityGroupsRequest.class)))
        .thenReturn(
            DescribeSecurityGroupsResponse.builder()
                .securityGroups(
                    SecurityGroup.builder()
                        .groupId("sg-1")
                        .ipPermissions(
                            IpPermission.builder()
                                .ipProtocol("-1")
                                .userIdGroupPairs(UserIdGroupPair.builder().groupId("sg-1").build())
                                .build(),
                            IpPermission.builder()
                                .ipProtocol("tcp")
                                .fromPort(22)
                                .toPort(22)
                                .ipRanges(IpRange.builder().cidrIp("10.9.0.0/16").build())
                                .build(),
                            IpPermission.builder()
                                .ipProtocol("tcp")
                                .fromPort(9070)
                                .toPort(9070)
                                .ipRanges(IpRange.builder().cidrIp("10.9.0.0/16").build())
                                .build())
                        .build())
                .build());
    // subnet-a has a table with a peering route to the YBA host; subnet-b uses the main table.
    RouteTable peered =
        RouteTable.builder()
            .routeTableId("rtb-a")
            .associations(RouteTableAssociation.builder().subnetId("subnet-a").build())
            .routes(
                Route.builder()
                    .destinationCidrBlock("10.0.0.0/16")
                    .state(RouteState.ACTIVE)
                    .build(),
                Route.builder()
                    .destinationCidrBlock("10.9.0.0/16")
                    .vpcPeeringConnectionId("pcx-1")
                    .state(RouteState.ACTIVE)
                    .build())
            .build();
    RouteTable main =
        RouteTable.builder()
            .routeTableId("rtb-main")
            .associations(RouteTableAssociation.builder().main(true).build())
            .routes(
                Route.builder()
                    .destinationCidrBlock("10.0.0.0/16")
                    .gatewayId("local")
                    .state(RouteState.ACTIVE)
                    .build(),
                // The default route contains every address but doesn't reach the YBA host.
                Route.builder()
                    .destinationCidrBlock("0.0.0.0/0")
                    .gatewayId("igw-1")
                    .state(RouteState.ACTIVE)
                    .build())
            .build();
    when(ec2.describeRouteTables(any(DescribeRouteTablesRequest.class)))
        .thenAnswer(
            invocation -> {
              DescribeRouteTablesRequest request = invocation.getArgument(0);
              boolean byVpc = request.filters().stream().anyMatch(f -> f.name().equals("vpc-id"));
              return DescribeRouteTablesResponse.builder()
                  .routeTables(byVpc ? main : peered)
                  .build();
            });
  }

  @Test
  public void collectsSubnetsRulesAndRoutes() {
    NetworkFacts facts =
        new AwsNetworkFactsCollector(awsCloudImpl, cloudQueryHelper).collect(provider, HOST);
    assertEquals(List.of(), facts.warnings());
    assertEquals(2, facts.subnets().size());
    SubnetFact a = facts.subnets().get(0);
    assertEquals("network.regions[0].zones[0].subnet_id", a.field());
    assertEquals(Ipv4Cidr.parse("10.0.1.0/24").get(), a.cidr());
    assertEquals("vpc-1", a.network());
    // The YBA host is in another VPC.
    assertFalse(a.hostRoute().sameNetwork());
    verify(ec2).close();
    assertEquals(Reach.ROUTED, a.hostRoute().reach());
    assertEquals(Reach.NOT_ROUTED, facts.subnets().get(1).hostRoute().reach());

    List<String> warnings = new ArrayList<>();
    List<ProviderNetworkFinding> findings =
        ProviderNetworkChecker.check(facts, NetworkPorts.DEFAULTS, HOST, warnings);
    // The RPC ports aren't open to the YBA host on either subnet, and subnet-b has no route to it.
    assertEquals(3, findings.size());
    assertEquals(Check.YBA_CONNECTION, findings.get(0).check());
    assertEquals("network.regions[0].zones[1].subnet_id", findings.get(0).field());
    assertEquals("network.regions[0].security_group_ids", findings.get(1).field());
    assertTrue(findings.get(1).message(), findings.get(1).message().contains("7100 (master_rpc)"));
  }

  @Test
  public void withoutTheHostThereAreNoRoutes() {
    NetworkFacts facts =
        new AwsNetworkFactsCollector(awsCloudImpl, cloudQueryHelper).collect(provider, null);
    assertNull(facts.subnets().get(0).hostRoute());
  }

  @Test
  public void unreadableRegionIsAWarning() {
    when(ec2.describeSubnets(any(DescribeSubnetsRequest.class)))
        .thenThrow(Ec2Exception.builder().message("InvalidSubnetID.NotFound").build());
    NetworkFacts facts =
        new AwsNetworkFactsCollector(awsCloudImpl, cloudQueryHelper).collect(provider, HOST);
    assertTrue(facts.subnets().isEmpty());
    assertEquals(1, facts.warnings().size());
    assertTrue(facts.warnings().get(0), facts.warnings().get(0).startsWith("network.regions[0]"));
  }
}
