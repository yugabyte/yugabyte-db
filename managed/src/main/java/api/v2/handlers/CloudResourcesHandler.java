// Copyright (c) YugabyteDB, Inc.

package api.v2.handlers;

import static play.mvc.Http.Status.BAD_REQUEST;

import api.v2.models.CloudFirewallTagList;
import api.v2.models.CloudNetwork;
import api.v2.models.CloudNetworkList;
import api.v2.models.CloudSecurityGroup;
import api.v2.models.CloudSecurityGroupList;
import api.v2.models.CloudSubnet;
import api.v2.models.CloudSubnetList;
import com.fasterxml.jackson.databind.JsonNode;
import com.google.inject.Inject;
import com.google.inject.Singleton;
import com.yugabyte.yw.cloud.CloudNetworkLookup;
import com.yugabyte.yw.cloud.CloudNetworkLookup.Page;
import com.yugabyte.yw.cloud.CloudNetworkLookup.Scope;
import com.yugabyte.yw.cloud.aws.AWSNetworkLookup;
import com.yugabyte.yw.cloud.azu.AZUNetworkLookup;
import com.yugabyte.yw.cloud.gcp.GCPNetworkLookup;
import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.common.CloudQueryHelper;
import com.yugabyte.yw.common.HostCloudDetector;
import com.yugabyte.yw.common.PlatformServiceException;
import java.util.Optional;
import java.util.stream.Collectors;
import org.apache.commons.lang3.StringUtils;

/**
 * Read-only lookups of cloud networks, subnets, security groups and firewall tags with the identity
 * of the YBA host. Checks which query parameters apply to the cloud, fills the GCP project and the
 * Azure subscription from the host metadata when they are not given, and maps the results.
 */
@Singleton
public class CloudResourcesHandler {
  private final AWSNetworkLookup awsLookup;
  private final GCPNetworkLookup gcpLookup;
  private final AZUNetworkLookup azuLookup;
  private final HostCloudDetector hostCloudDetector;
  private final CloudQueryHelper cloudQueryHelper;

  @Inject
  public CloudResourcesHandler(
      AWSNetworkLookup awsLookup,
      GCPNetworkLookup gcpLookup,
      AZUNetworkLookup azuLookup,
      HostCloudDetector hostCloudDetector,
      CloudQueryHelper cloudQueryHelper) {
    this.awsLookup = awsLookup;
    this.gcpLookup = gcpLookup;
    this.azuLookup = azuLookup;
    this.hostCloudDetector = hostCloudDetector;
    this.cloudQueryHelper = cloudQueryHelper;
  }

  public CloudNetworkList listNetworks(
      String cloud, String region, String project, String subscriptionId, String resourceGroup) {
    CloudType type = cloudType(cloud);
    Scope scope = scope(type, region, project, subscriptionId, resourceGroup);
    Page<CloudNetworkLookup.Network> page = lookup(type).listNetworks(scope);
    return new CloudNetworkList()
        .items(
            page.getItems().stream()
                .map(
                    n ->
                        new CloudNetwork()
                            .id(n.getId())
                            .name(n.getName())
                            .cidrs(n.getCidrs())
                            .region(n.getRegion())
                            .resourceGroup(n.getResourceGroup()))
                .collect(Collectors.toList()))
        .truncated(page.isTruncated());
  }

  public CloudSubnetList listSubnets(
      String cloud,
      String networkId,
      String region,
      String project,
      String subscriptionId,
      String resourceGroup) {
    CloudType type = cloudType(cloud);
    Scope scope = scope(type, region, project, subscriptionId, resourceGroup);
    Page<CloudNetworkLookup.Subnet> page = lookup(type).listSubnets(scope, networkId);
    return new CloudSubnetList()
        .items(
            page.getItems().stream()
                .map(
                    s ->
                        new CloudSubnet()
                            .id(s.getId())
                            .name(s.getName())
                            .region(s.getRegion())
                            .zone(s.getZone())
                            .cidr(s.getCidr()))
                .collect(Collectors.toList()))
        .truncated(page.isTruncated());
  }

  public CloudSecurityGroupList listSecurityGroups(
      String cloud, String networkId, String region, String subscriptionId, String resourceGroup) {
    CloudType type = cloudType(cloud);
    if (type == CloudType.gcp) {
      throw new PlatformServiceException(
          BAD_REQUEST, "GCP has no security groups: use the firewall-tags lookup");
    }
    Scope scope = scope(type, region, null, subscriptionId, resourceGroup);
    Page<CloudNetworkLookup.SecurityGroup> page = lookup(type).listSecurityGroups(scope, networkId);
    return new CloudSecurityGroupList()
        .items(
            page.getItems().stream()
                .map(
                    g ->
                        new CloudSecurityGroup()
                            .id(g.getId())
                            .name(g.getName())
                            .description(g.getDescription())
                            .region(g.getRegion())
                            .resourceGroup(g.getResourceGroup()))
                .collect(Collectors.toList()))
        .truncated(page.isTruncated());
  }

  public CloudFirewallTagList listFirewallTags(String cloud, String networkId, String project) {
    CloudType type = cloudType(cloud);
    if (type != CloudType.gcp) {
      throw new PlatformServiceException(BAD_REQUEST, "Firewall tags are a GCP lookup only");
    }
    Scope scope = scope(type, null, project, null, null);
    Page<String> page = gcpLookup.listFirewallTags(scope, networkId);
    return new CloudFirewallTagList().tags(page.getItems()).truncated(page.isTruncated());
  }

  private static CloudType cloudType(String cloud) {
    if (cloud != null) {
      switch (cloud) {
        case "aws":
          return CloudType.aws;
        case "gcp":
          return CloudType.gcp;
        case "azu":
          return CloudType.azu;
        default:
      }
    }
    throw new PlatformServiceException(BAD_REQUEST, "cloud must be aws, gcp or azu: " + cloud);
  }

  private CloudNetworkLookup lookup(CloudType type) {
    switch (type) {
      case aws:
        return awsLookup;
      case gcp:
        return gcpLookup;
      default:
        return azuLookup;
    }
  }

  /** Rejects parameters of other clouds, and fills the defaults from the YBA host. */
  private Scope scope(
      CloudType type, String region, String project, String subscriptionId, String resourceGroup) {
    if (type != CloudType.gcp && StringUtils.isNotBlank(project)) {
      throw new PlatformServiceException(BAD_REQUEST, "project applies to GCP only");
    }
    if (type != CloudType.azu
        && (StringUtils.isNotBlank(subscriptionId) || StringUtils.isNotBlank(resourceGroup))) {
      throw new PlatformServiceException(
          BAD_REQUEST, "subscription_id and resource_group apply to Azure only");
    }
    if (type == CloudType.aws && StringUtils.isBlank(region)) {
      throw new PlatformServiceException(BAD_REQUEST, "region is required for AWS");
    }
    if (type == CloudType.gcp && StringUtils.isBlank(project)) {
      project = hostMetadata(type).map(info -> text(info, "project")).orElse(null);
    }
    if (type == CloudType.azu && StringUtils.isBlank(subscriptionId)) {
      subscriptionId =
          hostMetadata(type).map(info -> text(info.path("compute"), "subscriptionId")).orElse(null);
    }
    return Scope.builder()
        .region(StringUtils.trimToNull(region))
        .project(StringUtils.trimToNull(project))
        .subscriptionId(StringUtils.trimToNull(subscriptionId))
        .resourceGroup(StringUtils.trimToNull(resourceGroup))
        .build();
  }

  /** The instance metadata of the YBA host, when it runs on the given cloud. */
  private Optional<JsonNode> hostMetadata(CloudType type) {
    if (!hostCloudDetector.getHostCloud().map(type::equals).orElse(false)) {
      return Optional.empty();
    }
    JsonNode info = cloudQueryHelper.getCurrentHostInfo(type);
    return info != null && info.isObject() && !info.has("error")
        ? Optional.of(info)
        : Optional.empty();
  }

  private static String text(JsonNode node, String field) {
    JsonNode value = node.path(field);
    return value.isValueNode() && !value.isNull() ? value.asText() : null;
  }
}
