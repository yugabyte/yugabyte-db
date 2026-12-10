// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.cloud.aws;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.times;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;

import com.yugabyte.yw.cloud.CloudNetworkLookup;
import com.yugabyte.yw.cloud.CloudNetworkLookup.Network;
import com.yugabyte.yw.cloud.CloudNetworkLookup.Page;
import com.yugabyte.yw.cloud.CloudNetworkLookup.Scope;
import com.yugabyte.yw.cloud.CloudNetworkLookup.SecurityGroup;
import com.yugabyte.yw.cloud.CloudNetworkLookup.Subnet;
import com.yugabyte.yw.common.PlatformServiceException;
import java.util.ArrayList;
import java.util.List;
import org.junit.Before;
import org.junit.Test;
import org.mockito.ArgumentCaptor;
import software.amazon.awssdk.awscore.exception.AwsErrorDetails;
import software.amazon.awssdk.services.ec2.Ec2Client;
import software.amazon.awssdk.services.ec2.model.DescribeSecurityGroupsRequest;
import software.amazon.awssdk.services.ec2.model.DescribeSecurityGroupsResponse;
import software.amazon.awssdk.services.ec2.model.DescribeSubnetsRequest;
import software.amazon.awssdk.services.ec2.model.DescribeSubnetsResponse;
import software.amazon.awssdk.services.ec2.model.DescribeVpcsRequest;
import software.amazon.awssdk.services.ec2.model.DescribeVpcsResponse;
import software.amazon.awssdk.services.ec2.model.Ec2Exception;
import software.amazon.awssdk.services.ec2.model.Tag;
import software.amazon.awssdk.services.ec2.model.Vpc;
import software.amazon.awssdk.services.ec2.model.VpcCidrBlockAssociation;
import software.amazon.awssdk.services.ec2.model.VpcCidrBlockState;
import software.amazon.awssdk.services.ec2.model.VpcCidrBlockStateCode;

public class AWSNetworkLookupTest {
  private static final Scope SCOPE = Scope.builder().region("us-west-2").build();

  private AWSCloudImpl awsCloudImpl;
  private Ec2Client ec2;
  private AWSNetworkLookup lookup;

  @Before
  public void setUp() {
    awsCloudImpl = mock(AWSCloudImpl.class);
    ec2 = mock(Ec2Client.class);
    when(awsCloudImpl.getHostEC2Client("us-west-2")).thenReturn(ec2);
    lookup = new AWSNetworkLookup(awsCloudImpl);
  }

  private static Vpc vpc(String id, String name, String... cidrs) {
    List<VpcCidrBlockAssociation> assoc = new ArrayList<>();
    for (String cidr : cidrs) {
      assoc.add(
          VpcCidrBlockAssociation.builder()
              .cidrBlock(cidr)
              .cidrBlockState(
                  VpcCidrBlockState.builder().state(VpcCidrBlockStateCode.ASSOCIATED).build())
              .build());
    }
    Vpc.Builder b = Vpc.builder().vpcId(id).cidrBlockAssociationSet(assoc);
    if (name != null) {
      b.tags(Tag.builder().key("Name").value(name).build());
    }
    return b.build();
  }

  @Test
  public void listNetworksFollowsPagesAndMapsCidrs() {
    VpcCidrBlockAssociation disassociated =
        VpcCidrBlockAssociation.builder()
            .cidrBlock("10.9.0.0/16")
            .cidrBlockState(
                VpcCidrBlockState.builder().state(VpcCidrBlockStateCode.DISASSOCIATED).build())
            .build();
    Vpc prod = vpc("vpc-2", "prod", "10.1.0.0/16");
    Vpc second =
        prod.toBuilder()
            .cidrBlockAssociationSet(prod.cidrBlockAssociationSet().get(0), disassociated)
            .build();
    when(ec2.describeVpcs(any(DescribeVpcsRequest.class)))
        .thenReturn(
            DescribeVpcsResponse.builder()
                .vpcs(vpc("vpc-3", null, "10.2.0.0/16", "100.64.0.0/16"))
                .nextToken("t1")
                .build())
        .thenReturn(DescribeVpcsResponse.builder().vpcs(second).build());

    Page<Network> page = lookup.listNetworks(SCOPE);

    assertFalse(page.isTruncated());
    assertEquals(
        List.of(
            new Network("vpc-2", "prod", List.of("10.1.0.0/16"), "us-west-2", null),
            new Network("vpc-3", null, List.of("10.2.0.0/16", "100.64.0.0/16"), "us-west-2", null)),
        page.getItems());
    ArgumentCaptor<DescribeVpcsRequest> req = ArgumentCaptor.forClass(DescribeVpcsRequest.class);
    verify(ec2, times(2)).describeVpcs(req.capture());
    assertEquals("t1", req.getAllValues().get(1).nextToken());
    verify(ec2, times(1)).close();
  }

  @Test
  public void listNetworksIsBounded() {
    List<Vpc> many = new ArrayList<>();
    for (int i = 0; i < 600; i++) {
      many.add(vpc(String.format("vpc-%04d", i), null, "10.0.0.0/16"));
    }
    when(ec2.describeVpcs(any(DescribeVpcsRequest.class)))
        .thenReturn(DescribeVpcsResponse.builder().vpcs(many).nextToken("t1").build())
        .thenReturn(DescribeVpcsResponse.builder().vpcs(many).nextToken("t2").build())
        .thenThrow(new AssertionError("read past the bound"));

    Page<Network> page = lookup.listNetworks(SCOPE);

    assertTrue(page.isTruncated());
    assertEquals(CloudNetworkLookup.MAX_RESULTS, page.getItems().size());
  }

  @Test
  public void regionIsRequired() {
    PlatformServiceException e =
        assertThrows(
            PlatformServiceException.class, () -> lookup.listNetworks(Scope.builder().build()));
    assertEquals(400, e.getHttpStatus());
    verify(awsCloudImpl, never()).getHostEC2Client(any());
  }

  @Test
  public void listSubnetsOfVpc() {
    when(ec2.describeVpcs(any(DescribeVpcsRequest.class)))
        .thenReturn(DescribeVpcsResponse.builder().vpcs(vpc("vpc-1", null)).build());
    when(ec2.describeSubnets(any(DescribeSubnetsRequest.class)))
        .thenReturn(
            DescribeSubnetsResponse.builder()
                .subnets(
                    software.amazon.awssdk.services.ec2.model.Subnet.builder()
                        .subnetId("subnet-b")
                        .availabilityZone("us-west-2b")
                        .cidrBlock("10.0.2.0/24")
                        .build(),
                    software.amazon.awssdk.services.ec2.model.Subnet.builder()
                        .subnetId("subnet-a")
                        .availabilityZone("us-west-2a")
                        .cidrBlock("10.0.1.0/24")
                        .tags(Tag.builder().key("Name").value("private-a").build())
                        .build())
                .build());

    Page<Subnet> page = lookup.listSubnets(SCOPE, "vpc-1");

    assertEquals(
        List.of(
            new Subnet("subnet-a", "private-a", "us-west-2", "us-west-2a", "10.0.1.0/24"),
            new Subnet("subnet-b", null, "us-west-2", "us-west-2b", "10.0.2.0/24")),
        page.getItems());
    ArgumentCaptor<DescribeSubnetsRequest> req =
        ArgumentCaptor.forClass(DescribeSubnetsRequest.class);
    verify(ec2).describeSubnets(req.capture());
    assertEquals("vpc-id", req.getValue().filters().get(0).name());
    assertEquals(List.of("vpc-1"), req.getValue().filters().get(0).values());
  }

  @Test
  public void missingVpcIsNotFound() {
    when(ec2.describeVpcs(any(DescribeVpcsRequest.class)))
        .thenThrow(
            Ec2Exception.builder()
                .awsErrorDetails(
                    AwsErrorDetails.builder().errorCode("InvalidVpcID.NotFound").build())
                .statusCode(400)
                .build());

    PlatformServiceException e =
        assertThrows(PlatformServiceException.class, () -> lookup.listSubnets(SCOPE, "vpc-x"));
    assertEquals(404, e.getHttpStatus());
    verify(ec2, never()).describeSubnets(any(DescribeSubnetsRequest.class));
  }

  @Test
  public void listSecurityGroupsOfVpc() {
    when(ec2.describeVpcs(any(DescribeVpcsRequest.class)))
        .thenReturn(DescribeVpcsResponse.builder().vpcs(vpc("vpc-1", null)).build());
    when(ec2.describeSecurityGroups(any(DescribeSecurityGroupsRequest.class)))
        .thenReturn(
            DescribeSecurityGroupsResponse.builder()
                .securityGroups(
                    software.amazon.awssdk.services.ec2.model.SecurityGroup.builder()
                        .groupId("sg-1")
                        .groupName("yb-db")
                        .description("YB nodes")
                        .build())
                .build());

    Page<SecurityGroup> page = lookup.listSecurityGroups(SCOPE, "vpc-1");

    assertEquals(
        List.of(new SecurityGroup("sg-1", "yb-db", "YB nodes", "us-west-2", null)),
        page.getItems());
  }

  @Test
  public void accessDeniedIsBadGateway() {
    when(ec2.describeVpcs(any(DescribeVpcsRequest.class)))
        .thenThrow(
            Ec2Exception.builder()
                .awsErrorDetails(
                    AwsErrorDetails.builder()
                        .errorCode("UnauthorizedOperation")
                        .errorMessage("not authorized to perform ec2:DescribeVpcs")
                        .build())
                .statusCode(403)
                .build());

    PlatformServiceException e =
        assertThrows(PlatformServiceException.class, () -> lookup.listNetworks(SCOPE));
    assertEquals(502, e.getHttpStatus());
  }
}
