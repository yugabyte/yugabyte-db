// Copyright (c) YugabyteDB, Inc.

package api.v2.handlers;

import api.v2.models.AwsProviderNetworkSpec;
import api.v2.models.GcpProviderNetworkSpec;
import api.v2.models.ProviderNetworkSpec;
import com.fasterxml.jackson.databind.JsonNode;
import com.google.common.collect.ImmutableMap;
import com.yugabyte.yw.cloud.network.ProviderNetworkFinding;
import com.yugabyte.yw.cloud.network.ProviderNetworkFinding.Check;
import com.yugabyte.yw.common.PlatformServiceException;
import java.util.ArrayList;
import java.util.Iterator;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.regex.Matcher;
import java.util.regex.Pattern;
import org.apache.commons.lang3.StringUtils;

/**
 * Turns the errors of the v1 provider validators into errors for the fields of the v2
 * ProviderValidationSpec. The v1 validators key their errors by the JSON path of the v1 provider
 * field (GCP, Azure), such as $.regions[0].zones[1].subnet, or by a name of their own (AWS), such
 * as REGION.us-west-2.VPC. The v1 provider is built from the spec with its regions and zones in the
 * same order, so an index in a path is the index in the spec. An error of an unknown field is
 * reported for the whole provider (field ""), with its v1 key in the message.
 */
public final class ProviderValidationErrors {

  // Set by the v1 validators next to the field errors.
  private static final String ERROR_SOURCE = "errorSource";

  private static final Pattern ZONE_SUBNET =
      Pattern.compile("^\\$\\.regions\\[(\\d+)\\]\\.zones\\[(\\d+)\\]\\.(subnet|secondarySubnet)$");
  private static final Pattern REGION_CLOUD_INFO =
      Pattern.compile("^\\$\\.regions\\[(\\d+)\\]\\.details\\.cloudInfo\\.\\w+\\.(\\w+)$");
  private static final Pattern PROVIDER_CLOUD_INFO =
      Pattern.compile("^\\$\\.details\\.cloudInfo\\.\\w+\\.(\\w+)$");
  private static final Pattern AWS_REGION = Pattern.compile("^REGION\\.(.+)\\.([A-Z_]+)$");

  private static final Map<String, String> PROVIDER_FIELDS =
      ImmutableMap.<String, String>builder()
          .put("gceProject", "network.project")
          .put("sharedVPCProject", "network.shared_vpc_project")
          .put("destVpcId", "network.network")
          .put("ybFirewallTags", "network.firewall_tags")
          .put("azuTenantId", "network.tenant_id")
          .put("azuClientId", "network.client_id")
          .put("azuSubscriptionId", "network.subscription_id")
          .put("azuRG", "network.resource_group")
          .put("azuNetworkSubscriptionId", "network.network_subscription_id")
          .put("azuNetworkRG", "network.network_resource_group")
          .build();

  // v1 provider fields that the spec doesn't have: their errors are for the whole provider.
  private static final Set<String> V1_ONLY_PROVIDER_FIELDS = Set.of("azuClientSecret");

  private static final Map<String, String> AWS_REGION_FIELDS =
      ImmutableMap.of(
          "VPC", "vpc_id",
          "SECURITY_GROUP", "security_group_ids",
          "SUBNETS", "zones");

  private ProviderValidationErrors() {}

  /** The errors of a v1 validator's exception, by field of the spec. */
  public static List<ProviderNetworkFinding> fromV1(
      PlatformServiceException e, ProviderNetworkSpec network) {
    List<ProviderNetworkFinding> findings = new ArrayList<>();
    JsonNode content = e.getContentJson();
    JsonNode error = content == null ? null : content.get("error");
    if (error == null || !error.isObject()) {
      findings.add(new ProviderNetworkFinding("", Check.PROVIDER, e.getUserVisibleMessage()));
      return findings;
    }
    Iterator<Map.Entry<String, JsonNode>> fields = error.fields();
    while (fields.hasNext()) {
      Map.Entry<String, JsonNode> entry = fields.next();
      if (ERROR_SOURCE.equals(entry.getKey())) {
        continue;
      }
      String field = toV2Field(entry.getKey(), network);
      List<String> messages = new ArrayList<>();
      if (entry.getValue().isArray()) {
        entry.getValue().forEach(m -> messages.add(m.asText()));
      } else {
        messages.add(entry.getValue().asText());
      }
      for (String message : messages) {
        if (field == null) {
          findings.add(
              new ProviderNetworkFinding(
                  "",
                  Check.PROVIDER,
                  StringUtils.isEmpty(entry.getKey()) ? message : entry.getKey() + ": " + message));
        } else {
          findings.add(new ProviderNetworkFinding(field, Check.PROVIDER, message));
        }
      }
    }
    return findings;
  }

  /** The spec field of a v1 error key, or null when unknown. */
  static String toV2Field(String key, ProviderNetworkSpec network) {
    Matcher m = ZONE_SUBNET.matcher(key);
    if (m.matches()) {
      String region = "network.regions[" + m.group(1) + "]";
      if (network instanceof GcpProviderNetworkSpec) {
        return region + ".subnet";
      }
      String zone = region + ".zones[" + m.group(2) + "]";
      if (network instanceof AwsProviderNetworkSpec) {
        return zone + ("subnet".equals(m.group(3)) ? ".subnet_id" : ".secondary_subnet_id");
      }
      return zone + ".subnet";
    }
    m = REGION_CLOUD_INFO.matcher(key);
    if (m.matches()) {
      String region = "network.regions[" + m.group(1) + "]";
      boolean aws = network instanceof AwsProviderNetworkSpec;
      switch (m.group(2)) {
        case "vnet":
          return region + (aws ? ".vpc_id" : ".vnet");
        case "securityGroupId":
          return region + (aws ? ".security_group_ids" : ".security_group");
        case "azuNetworkRGOverride":
          return region + ".network_resource_group";
        default:
          return region;
      }
    }
    m = PROVIDER_CLOUD_INFO.matcher(key);
    if (m.matches()) {
      if (V1_ONLY_PROVIDER_FIELDS.contains(m.group(1))) {
        return null;
      }
      return PROVIDER_FIELDS.getOrDefault(m.group(1), "network");
    }
    if ("$.details.sshPort".equals(key) || "SSH_PORT".equals(key)) {
      return "ports.ssh";
    }
    m = AWS_REGION.matcher(key);
    if (m.matches() && network instanceof AwsProviderNetworkSpec aws) {
      for (int i = 0; i < aws.getRegions().size(); i++) {
        if (aws.getRegions().get(i).getCode().equals(m.group(1))) {
          String region = "network.regions[" + i + "]";
          String field = AWS_REGION_FIELDS.get(m.group(2));
          return field == null ? region : region + "." + field;
        }
      }
    }
    return null;
  }
}
