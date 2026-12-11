// Copyright (c) YugabyteDB, Inc.

package api.v2.handlers;

import static play.mvc.Http.Status.BAD_REQUEST;

import api.v2.models.CloudFirewallTagList;
import api.v2.models.CloudLookupError;
import api.v2.models.CloudLookupErrorCode;
import api.v2.models.CloudNetwork;
import api.v2.models.CloudNetworkDetails;
import api.v2.models.CloudNetworkList;
import api.v2.models.CloudSecurityGroup;
import api.v2.models.CloudSecurityGroupList;
import api.v2.models.CloudSubnet;
import api.v2.models.CloudSubnetList;
import com.fasterxml.jackson.databind.JsonNode;
import com.google.inject.Inject;
import com.google.inject.Singleton;
import com.yugabyte.yw.cloud.CloudNetworkLookup;
import com.yugabyte.yw.cloud.CloudNetworkLookup.ListError;
import com.yugabyte.yw.cloud.CloudNetworkLookup.NetworkDetails;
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
                .map(CloudResourcesHandler::toCloudNetwork)
                .collect(Collectors.toList()))
        .truncated(page.isTruncated());
  }

  public CloudNetworkDetails getNetworkDetails(
      String cloud,
      String networkId,
      String region,
      String project,
      String subscriptionId,
      String resourceGroup) {
    CloudType type = cloudType(cloud);
    Scope scope = scope(type, region, project, subscriptionId, resourceGroup);
    NetworkDetails details = lookup(type).getNetworkDetails(scope, networkId);
    Page<CloudNetworkLookup.Subnet> subnets = details.getSubnets();
    Page<CloudNetworkLookup.SecurityGroup> groups = details.getSecurityGroups();
    Page<String> tags = details.getFirewallTags();
    return new CloudNetworkDetails()
        .network(toCloudNetwork(details.getNetwork()))
        .subnets(
            new CloudSubnetList()
                .items(
                    subnets.getItems().stream()
                        .map(
                            s ->
                                new CloudSubnet()
                                    .id(s.getId())
                                    .name(s.getName())
                                    .region(s.getRegion())
                                    .zone(s.getZone())
                                    .cidr(s.getCidr()))
                        .collect(Collectors.toList()))
                .truncated(subnets.isTruncated())
                .error(toCloudLookupError(subnets.getError())))
        .securityGroups(
            new CloudSecurityGroupList()
                .items(
                    groups.getItems().stream()
                        .map(
                            g ->
                                new CloudSecurityGroup()
                                    .id(g.getId())
                                    .name(g.getName())
                                    .description(g.getDescription())
                                    .region(g.getRegion())
                                    .resourceGroup(g.getResourceGroup()))
                        .collect(Collectors.toList()))
                .truncated(groups.isTruncated())
                .error(toCloudLookupError(groups.getError())))
        .firewallTags(
            new CloudFirewallTagList()
                .items(tags.getItems())
                .truncated(tags.isTruncated())
                .error(toCloudLookupError(tags.getError())));
  }

  private static CloudNetwork toCloudNetwork(CloudNetworkLookup.Network n) {
    return new CloudNetwork()
        .id(n.getId())
        .name(n.getName())
        .cidrs(n.getCidrs())
        .region(n.getRegion())
        .resourceGroup(n.getResourceGroup());
  }

  private static CloudLookupError toCloudLookupError(ListError error) {
    if (error == null) {
      return null;
    }
    return new CloudLookupError()
        .code(CloudLookupErrorCode.fromValue(error.getCode()))
        .message(error.getMessage());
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
