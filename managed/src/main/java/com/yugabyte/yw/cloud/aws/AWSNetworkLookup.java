// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.cloud.aws;

import static play.mvc.Http.Status.BAD_REQUEST;
import static play.mvc.Http.Status.NOT_FOUND;

import com.google.inject.Inject;
import com.google.inject.Singleton;
import com.yugabyte.yw.cloud.CloudNetworkLookup;
import com.yugabyte.yw.common.PlatformServiceException;
import java.util.ArrayList;
import java.util.List;
import java.util.stream.Collectors;
import lombok.extern.slf4j.Slf4j;
import software.amazon.awssdk.awscore.exception.AwsServiceException;
import software.amazon.awssdk.core.exception.SdkException;
import software.amazon.awssdk.services.ec2.Ec2Client;
import software.amazon.awssdk.services.ec2.model.DescribeSecurityGroupsRequest;
import software.amazon.awssdk.services.ec2.model.DescribeSecurityGroupsResponse;
import software.amazon.awssdk.services.ec2.model.DescribeSubnetsRequest;
import software.amazon.awssdk.services.ec2.model.DescribeSubnetsResponse;
import software.amazon.awssdk.services.ec2.model.DescribeVpcsRequest;
import software.amazon.awssdk.services.ec2.model.DescribeVpcsResponse;
import software.amazon.awssdk.services.ec2.model.Filter;
import software.amazon.awssdk.services.ec2.model.Tag;
import software.amazon.awssdk.services.ec2.model.Vpc;
import software.amazon.awssdk.services.ec2.model.VpcCidrBlockStateCode;

/** Lists the VPCs, subnets and security groups of one AWS region with the YBA host identity. */
@Slf4j
@Singleton
public class AWSNetworkLookup implements CloudNetworkLookup {
  // The largest page that DescribeVpcs, DescribeSubnets and DescribeSecurityGroups accept.
  private static final int PAGE_SIZE = 1000;

  private final AWSCloudImpl awsCloudImpl;

  @Inject
  public AWSNetworkLookup(AWSCloudImpl awsCloudImpl) {
    this.awsCloudImpl = awsCloudImpl;
  }

  @Override
  public Page<Network> listNetworks(Scope scope) {
    String region = requireRegion(scope);
    try (Ec2Client ec2 = awsCloudImpl.getHostEC2Client(region)) {
      List<Network> networks = new ArrayList<>();
      String token = null;
      do {
        DescribeVpcsResponse resp =
            ec2.describeVpcs(
                DescribeVpcsRequest.builder().maxResults(PAGE_SIZE).nextToken(token).build());
        resp.vpcs().forEach(vpc -> networks.add(toNetwork(vpc, region)));
        token = resp.nextToken();
      } while (token != null && !CloudNetworkLookup.isFull(networks));
      return Page.of(networks, Network::getId);
    } catch (SdkException e) {
      throw cloudError("VPCs", e);
    }
  }

  @Override
  public Page<Subnet> listSubnets(Scope scope, String networkId) {
    String region = requireRegion(scope);
    try (Ec2Client ec2 = awsCloudImpl.getHostEC2Client(region)) {
      requireVpc(ec2, networkId);
      List<Subnet> subnets = new ArrayList<>();
      String token = null;
      do {
        DescribeSubnetsResponse resp =
            ec2.describeSubnets(
                DescribeSubnetsRequest.builder()
                    .filters(vpcFilter(networkId))
                    .maxResults(PAGE_SIZE)
                    .nextToken(token)
                    .build());
        resp.subnets()
            .forEach(
                s ->
                    subnets.add(
                        new Subnet(
                            s.subnetId(),
                            nameTag(s.tags()),
                            region,
                            s.availabilityZone(),
                            s.cidrBlock())));
        token = resp.nextToken();
      } while (token != null && !CloudNetworkLookup.isFull(subnets));
      return Page.of(subnets, Subnet::getId);
    } catch (SdkException e) {
      throw cloudError("subnets", e);
    }
  }

  @Override
  public Page<SecurityGroup> listSecurityGroups(Scope scope, String networkId) {
    String region = requireRegion(scope);
    try (Ec2Client ec2 = awsCloudImpl.getHostEC2Client(region)) {
      requireVpc(ec2, networkId);
      List<SecurityGroup> groups = new ArrayList<>();
      String token = null;
      do {
        DescribeSecurityGroupsResponse resp =
            ec2.describeSecurityGroups(
                DescribeSecurityGroupsRequest.builder()
                    .filters(vpcFilter(networkId))
                    .maxResults(PAGE_SIZE)
                    .nextToken(token)
                    .build());
        resp.securityGroups()
            .forEach(
                sg ->
                    groups.add(
                        new SecurityGroup(
                            sg.groupId(), sg.groupName(), sg.description(), region, null)));
        token = resp.nextToken();
      } while (token != null && !CloudNetworkLookup.isFull(groups));
      return Page.of(groups, SecurityGroup::getId);
    } catch (SdkException e) {
      throw cloudError("security groups", e);
    }
  }

  private static String requireRegion(Scope scope) {
    if (scope.getRegion() == null || scope.getRegion().isBlank()) {
      throw new PlatformServiceException(BAD_REQUEST, "region is required for AWS");
    }
    return scope.getRegion();
  }

  // DescribeSubnets and DescribeSecurityGroups return an empty list for a VPC that doesn't exist.
  private static void requireVpc(Ec2Client ec2, String vpcId) {
    try {
      ec2.describeVpcs(DescribeVpcsRequest.builder().vpcIds(vpcId).build());
    } catch (AwsServiceException e) {
      String code = e.awsErrorDetails() == null ? null : e.awsErrorDetails().errorCode();
      if ("InvalidVpcID.NotFound".equals(code) || "InvalidVpcID.Malformed".equals(code)) {
        throw new PlatformServiceException(NOT_FOUND, "VPC " + vpcId + " not found");
      }
      throw e;
    }
  }

  private static Filter vpcFilter(String vpcId) {
    return Filter.builder().name("vpc-id").values(vpcId).build();
  }

  private static Network toNetwork(Vpc vpc, String region) {
    List<String> cidrs =
        vpc.cidrBlockAssociationSet().stream()
            .filter(
                a ->
                    a.cidrBlockState() == null
                        || a.cidrBlockState().state() == VpcCidrBlockStateCode.ASSOCIATED)
            .map(a -> a.cidrBlock())
            .collect(Collectors.toList());
    if (cidrs.isEmpty() && vpc.cidrBlock() != null) {
      cidrs.add(vpc.cidrBlock());
    }
    return new Network(vpc.vpcId(), nameTag(vpc.tags()), cidrs, region, null);
  }

  private static String nameTag(List<Tag> tags) {
    return tags.stream()
        .filter(t -> "Name".equals(t.key()))
        .map(Tag::value)
        .findFirst()
        .orElse(null);
  }

  private static PlatformServiceException cloudError(String what, SdkException e) {
    log.warn("AWS lookup of {} failed", what, e);
    return CloudNetworkLookup.cloudError("AWS", what, e);
  }
}
