// Copyright (c) YugabyteDB, Inc.

package api.v2.mappers;

import api.v2.models.AwsProviderNetworkRegion;
import api.v2.models.AwsProviderNetworkSpec;
import api.v2.models.AwsProviderNetworkZone;
import api.v2.models.AzuProviderNetworkRegion;
import api.v2.models.AzuProviderNetworkSpec;
import api.v2.models.AzuProviderNetworkZone;
import api.v2.models.GcpProviderNetworkRegion;
import api.v2.models.GcpProviderNetworkSpec;
import api.v2.models.ProviderNetworkSpec;
import api.v2.models.ProviderValidationCheck;
import api.v2.models.ProviderValidationError;
import api.v2.models.ProviderValidationPorts;
import com.fasterxml.jackson.databind.node.ArrayNode;
import com.fasterxml.jackson.databind.node.ObjectNode;
import com.yugabyte.yw.cloud.network.NetworkPorts;
import com.yugabyte.yw.cloud.network.ProviderNetworkFinding;
import com.yugabyte.yw.models.Provider;
import java.util.List;
import java.util.UUID;
import javax.annotation.Nullable;
import org.apache.commons.lang3.StringUtils;
import play.libs.Json;

/**
 * Converts the v2 provider validation types to and from the v1 ones. Hand-written rather than
 * MapStruct: the v1 {@link Provider} keeps the network fields in per-cloud cloudInfo maps of the
 * provider and its regions, so the provider is built as the v1 create request JSON, which is read
 * the way the v1 create endpoint reads it.
 */
public final class ProviderValidationMapper {

  /** Name of the provider built for a validation. It is never saved. */
  public static final String PROVIDER_NAME = "provider-validation";

  private ProviderValidationMapper() {}

  /**
   * The v1 provider, not saved, that the v1 provider validators check. Regions and zones keep the
   * order of the spec, so that v1 errors by index map back to the spec's fields. YBA reaches the
   * cloud with the YBA host's identity: no keys or secrets are set. A GCP region gets one zone,
   * named as the region, with the region's subnet: GCP providers use one subnet for all the zones
   * of a region.
   */
  public static Provider toV1Provider(UUID customerUUID, ProviderNetworkSpec network) {
    return toV1Provider(customerUUID, network, NetworkPorts.DEFAULTS.ssh());
  }

  /** The v1 provider, with the SSH port that the v1 validators check. */
  public static Provider toV1Provider(UUID customerUUID, ProviderNetworkSpec network, int sshPort) {
    ObjectNode json = Json.newObject();
    json.put("name", PROVIDER_NAME);
    ObjectNode details = json.putObject("details");
    details.put("sshPort", sshPort);
    ObjectNode cloudInfo = details.putObject("cloudInfo");
    ArrayNode regions = json.putArray("regions");
    json.putArray("imageBundles");
    if (network instanceof AwsProviderNetworkSpec aws) {
      json.put("code", "aws");
      cloudInfo.putObject("aws");
      for (AwsProviderNetworkRegion region : aws.getRegions()) {
        ObjectNode r = region(regions, region.getCode(), "aws");
        ObjectNode info = (ObjectNode) r.get("details").get("cloudInfo").get("aws");
        info.put("vnet", region.getVpcId());
        info.put("securityGroupId", String.join(",", region.getSecurityGroupIds()));
        ArrayNode zones = r.putArray("zones");
        for (AwsProviderNetworkZone zone : region.getZones()) {
          ObjectNode z = zone(zones, zone.getCode(), zone.getSubnetId());
          if (StringUtils.isNotEmpty(zone.getSecondarySubnetId())) {
            z.put("secondarySubnet", zone.getSecondarySubnetId());
          }
        }
      }
    } else if (network instanceof GcpProviderNetworkSpec gcp) {
      json.put("code", "gcp");
      ObjectNode info = cloudInfo.putObject("gcp");
      info.put("gceProject", gcp.getProject());
      putIfNotEmpty(info, "sharedVPCProject", gcp.getSharedVpcProject());
      info.put("destVpcId", gcp.getNetwork());
      if (gcp.getFirewallTags() != null && !gcp.getFirewallTags().isEmpty()) {
        info.put("ybFirewallTags", String.join(",", gcp.getFirewallTags()));
      }
      info.put("useHostCredentials", true);
      for (GcpProviderNetworkRegion region : gcp.getRegions()) {
        ObjectNode r = region(regions, region.getCode(), "gcp");
        zone(r.putArray("zones"), region.getCode(), region.getSubnet());
      }
    } else if (network instanceof AzuProviderNetworkSpec azu) {
      json.put("code", "azu");
      ObjectNode info = cloudInfo.putObject("azu");
      putIfNotEmpty(info, "azuTenantId", azu.getTenantId());
      putIfNotEmpty(info, "azuClientId", azu.getClientId());
      info.put("azuSubscriptionId", azu.getSubscriptionId());
      info.put("azuRG", azu.getResourceGroup());
      putIfNotEmpty(info, "azuNetworkSubscriptionId", azu.getNetworkSubscriptionId());
      putIfNotEmpty(info, "azuNetworkRG", azu.getNetworkResourceGroup());
      for (AzuProviderNetworkRegion region : azu.getRegions()) {
        ObjectNode r = region(regions, region.getCode(), "azu");
        ObjectNode regionInfo = (ObjectNode) r.get("details").get("cloudInfo").get("azu");
        regionInfo.put("vnet", region.getVnet());
        regionInfo.put("securityGroupId", region.getSecurityGroup());
        putIfNotEmpty(regionInfo, "azuNetworkRGOverride", region.getNetworkResourceGroup());
        ArrayNode zones = r.putArray("zones");
        for (AzuProviderNetworkZone zone : region.getZones()) {
          zone(zones, zone.getCode(), zone.getSubnet());
        }
      }
    } else {
      throw new IllegalArgumentException("Unknown provider network " + network);
    }
    Provider provider = Json.fromJson(json, Provider.class);
    provider.setCustomerUUID(customerUUID);
    return provider;
  }

  private static ObjectNode region(ArrayNode regions, String code, String cloud) {
    ObjectNode region = regions.addObject();
    region.put("code", code);
    region.put("name", code);
    region.putObject("details").putObject("cloudInfo").putObject(cloud);
    return region;
  }

  private static ObjectNode zone(ArrayNode zones, String code, String subnet) {
    ObjectNode zone = zones.addObject();
    zone.put("code", code);
    zone.put("name", code);
    zone.put("subnet", subnet);
    return zone;
  }

  private static void putIfNotEmpty(ObjectNode node, String field, @Nullable String value) {
    if (StringUtils.isNotEmpty(value)) {
      node.put(field, value);
    }
  }

  /** The ports to check: the spec's, each defaulting to the YugabyteDB default. */
  public static NetworkPorts toNetworkPorts(@Nullable ProviderValidationPorts ports) {
    NetworkPorts d = NetworkPorts.DEFAULTS;
    if (ports == null) {
      return d;
    }
    return new NetworkPorts(
        orDefault(ports.getSsh(), d.ssh()),
        orDefault(ports.getNodeAgent(), d.nodeAgent()),
        orDefault(ports.getMasterRpc(), d.masterRpc()),
        orDefault(ports.getTserverRpc(), d.tserverRpc()),
        orDefault(ports.getYsql(), d.ysql()),
        orDefault(ports.getYcql(), d.ycql()));
  }

  private static int orDefault(@Nullable Integer value, int defaultValue) {
    return value == null ? defaultValue : value;
  }

  public static ProviderValidationError toV2Error(ProviderNetworkFinding finding) {
    return new ProviderValidationError()
        .field(finding.field())
        .check(ProviderValidationCheck.fromValue(finding.check().name()))
        .message(finding.message());
  }

  public static List<ProviderValidationError> toV2Errors(List<ProviderNetworkFinding> findings) {
    return findings.stream().map(ProviderValidationMapper::toV2Error).toList();
  }
}
