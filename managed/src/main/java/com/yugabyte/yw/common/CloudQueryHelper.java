/*
 * Copyright 2019 YugabyteDB, Inc. and Contributors
 *
 * Licensed under the Polyform Free Trial License 1.0.0 (the "License"); you
 * may not use this file except in compliance with the License. You
 * may obtain a copy of the License at
 *
 *     https://github.com/YugaByte/yugabyte-db/blob/master/licenses/POLYFORM-FREE-TRIAL-LICENSE-1.0.0.txt
 */

package com.yugabyte.yw.common;

import static play.mvc.Http.Status.BAD_REQUEST;
import static play.mvc.Http.Status.INTERNAL_SERVER_ERROR;

import com.fasterxml.jackson.databind.JsonNode;
import com.fasterxml.jackson.databind.node.ArrayNode;
import com.google.common.annotations.VisibleForTesting;
import com.google.common.collect.ImmutableList;
import com.yugabyte.yw.commissioner.Common;
import com.yugabyte.yw.common.config.ProviderConfKeys;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Region;
import com.yugabyte.yw.models.helpers.CloudInfoInterface;
import com.yugabyte.yw.models.helpers.provider.GCPCloudInfo;
import java.time.Duration;
import java.util.ArrayList;
import java.util.List;
import java.util.Map;
import java.util.Optional;
import java.util.UUID;
import java.util.concurrent.ConcurrentHashMap;
import javax.annotation.Nullable;
import javax.inject.Inject;
import javax.inject.Singleton;
import org.apache.commons.lang3.StringUtils;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;
import play.libs.Json;

@Singleton
public class CloudQueryHelper extends DevopsBase {
  public static final Logger LOG = LoggerFactory.getLogger(CloudQueryHelper.class);
  private static final List<String> AWS_METADATA_TYPES =
      ImmutableList.of("instance-id", "vpc-id", "privateIp", "region");

  private static final String YB_CLOUD_COMMAND_TYPE = "query";
  private static final String DEFAULT_IMAGE_KEY = "default_image";
  public static final String ARCHITECTURE_KEY = "architecture";

  // A failed lookup is retried after this long, e.g. once the metadata service is reachable again.
  // Failures are cached too: each attempt can take tens of seconds (ybops' IMDSv2 token timeout).
  @VisibleForTesting Duration hostInfoFailureTtl = Duration.ofMinutes(5);

  private static class CachedHostInfo {
    private final JsonNode hostInfo;
    // System.nanoTime() after which the entry is stale; null for a successful lookup.
    private final Long expiresAtNanos;

    private CachedHostInfo(JsonNode hostInfo, Long expiresAtNanos) {
      this.hostInfo = hostInfo;
      this.expiresAtNanos = expiresAtNanos;
    }

    private boolean isFresh() {
      return expiresAtNanos == null || System.nanoTime() - expiresAtNanos < 0;
    }
  }

  private final Map<Common.CloudType, CachedHostInfo> cachedHostInfos = new ConcurrentHashMap<>();
  private final Map<Common.CloudType, Object> hostInfoLocks = new ConcurrentHashMap<>();

  @Inject HostCloudDetector hostCloudDetector;

  @Override
  protected String getCommandType() {
    return YB_CLOUD_COMMAND_TYPE;
  }

  /**
   * Returns the host's metadata from the cloud's metadata service. On failure, returns what ybops
   * does: a JSON string if YBA doesn't run on that cloud or its metadata service is unreachable, or
   * an {@code {"error": ...}} object if ybops itself failed.
   */
  public JsonNode getCurrentHostInfo(Common.CloudType cloudType) {
    if (!hostCloudDetector.isHostCloud(cloudType)) {
      // Running ybops would only wait out the metadata service timeouts to fail the same way.
      return Json.toJson(
          String.format(
              "Unable to auto-discover %s provider information", cloudType.name().toUpperCase()));
    }
    CachedHostInfo cached = cachedHostInfos.get(cloudType);
    if (cached != null && cached.isFresh()) {
      return cached.hostInfo;
    }
    // Concurrent callers wait for one ybops run instead of each starting one.
    synchronized (hostInfoLocks.computeIfAbsent(cloudType, ct -> new Object())) {
      cached = cachedHostInfos.get(cloudType);
      if (cached != null && cached.isFresh()) {
        return cached.hostInfo;
      }
      JsonNode hostInfo =
          currentHostInfo(cloudType, cloudType == Common.CloudType.aws ? AWS_METADATA_TYPES : null);
      boolean success = hostInfo.isObject() && !hostInfo.has("error");
      cachedHostInfos.put(
          cloudType,
          new CachedHostInfo(
              hostInfo, success ? null : System.nanoTime() + hostInfoFailureTtl.toNanos()));
      return hostInfo;
    }
  }

  private JsonNode currentHostInfo(
      Common.CloudType cloudType, @Nullable List<String> metadataTypes) {
    List<String> commandArgs = new ArrayList<>();
    if (metadataTypes != null) {
      commandArgs.add("--metadata_types");
      commandArgs.addAll(metadataTypes);
    }
    return execAndParseShellResponse(
        DevopsCommand.builder()
            .cloudType(cloudType)
            .command("current-host")
            .commandArgs(commandArgs)
            .build());
  }

  /**
   * Returns the client and tenant IDs ({@code client_id}, {@code tenant_id}) of the managed
   * identity of the Azure VM YBA runs on. On failure, returns what {@link #getCurrentHostInfo}
   * does.
   */
  public JsonNode getAzureHostIdentity() {
    if (!hostCloudDetector.isHostCloud(Common.CloudType.azu)) {
      return Json.toJson("Unable to auto-discover AZU provider information");
    }
    return execAndParseShellResponse(
        DevopsCommand.builder()
            .cloudType(Common.CloudType.azu)
            .command("host-identity")
            .commandArgs(new ArrayList<>())
            .build());
  }

  /**
   * The SSH user for a GCP provider, or an image bundle of one, that is created without an SSH
   * user: the OS Login POSIX username of the YBA host's service account if the provider uses host
   * credentials and has {@code yb.gcp.use_os_login_ssh_user} on, and empty otherwise.
   */
  public Optional<String> getOsLoginSshUser(Provider provider) {
    if (provider.getCloudCode() != Common.CloudType.gcp) {
      return Optional.empty();
    }
    GCPCloudInfo cloudInfo = CloudInfoInterface.get(provider);
    if (!Boolean.TRUE.equals(cloudInfo.getUseHostCredentials())
        || !Boolean.TRUE.equals(
            confGetter.getConfForScope(provider, ProviderConfKeys.gcpUseOsLoginSshUser))) {
      return Optional.empty();
    }
    return Optional.of(getGcpOsLoginUser(provider));
  }

  /**
   * Returns the POSIX username that OS Login gives the service account of a GCP provider, the only
   * user it can SSH in as on a VM with OS Login on.
   */
  private String getGcpOsLoginUser(Provider provider) {
    JsonNode response =
        execAndParseShellResponse(
            DevopsCommand.builder()
                .cloudType(Common.CloudType.gcp)
                .command("os-login-user")
                .envVars(CloudInfoInterface.fetchEnvVars(provider))
                .commandArgs(new ArrayList<>())
                .build());
    String username = response.path("username").asText();
    if (StringUtils.isBlank(username)) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          "Could not read the OS Login POSIX username of the provider's service account: "
              + response.path("error").asText(response.toString()));
    }
    return username;
  }

  public List<String> getDeviceNames(
      Provider provider,
      Common.CloudType cloudType,
      String numVolumes,
      String volumeType,
      String regionName,
      String instanceType) {
    List<String> commandArgs = new ArrayList<>();
    Map<String, String> envVars = CloudInfoInterface.fetchEnvVars(provider);

    commandArgs.add("--num_volumes");
    commandArgs.add(numVolumes);
    if (volumeType != null) {
      commandArgs.add("--volume_type");
      commandArgs.add(volumeType);
    }
    if (cloudType == Common.CloudType.aws) {
      commandArgs.add("--region");
      commandArgs.add(regionName);
    }
    commandArgs.add("--instance_type");
    commandArgs.add(instanceType);
    JsonNode deviceNames =
        execAndParseShellResponse(
            DevopsCommand.builder()
                .cloudType(cloudType)
                .command("device_names")
                .envVars(envVars)
                .commandArgs(commandArgs)
                .build());
    List<String> deviceNamesList = ImmutableList.of();
    if (deviceNames instanceof ArrayNode) {
      deviceNamesList = Json.fromJson(deviceNames, List.class);
    }
    return deviceNamesList;
  }

  public List<String> getRegionCodes(Provider p) {
    List<String> commandArgs = new ArrayList<>();
    if (p.getCode().equals("gcp")) {
      // TODO: ideally we shouldn't have this hardcoded string present in multiple
      // places.
      GCPCloudInfo gcpCloudInfo = CloudInfoInterface.get(p);
      String potentialGcpNetwork = gcpCloudInfo.getDestVpcId();
      if (potentialGcpNetwork != null && !potentialGcpNetwork.isEmpty()) {
        commandArgs.add("--network");
        commandArgs.add(potentialGcpNetwork);
      }
    }
    JsonNode regionInfo =
        execAndParseShellResponse(
            DevopsCommand.builder()
                .providerUUID(p.getUuid())
                .command("regions")
                .commandArgs(commandArgs)
                .build());
    List<String> regionCodes = ImmutableList.of();
    if (regionInfo instanceof ArrayNode) {
      regionCodes = Json.fromJson(regionInfo, List.class);
    }
    return regionCodes;
  }

  public JsonNode getZones(UUID regionUUID) {
    return getZones(regionUUID, null);
  }

  public JsonNode getZones(UUID regionUUID, String destVpcId) {
    return getZones(regionUUID, destVpcId, null);
  }

  public JsonNode getZones(UUID regionUUID, String destVpcId, String customPayload) {
    Region region = Region.get(regionUUID);
    List<String> commandArgs = new ArrayList<>();
    if (destVpcId != null && !destVpcId.isEmpty()) {
      commandArgs.add("--dest_vpc_id");
      commandArgs.add(destVpcId);
    }
    if (customPayload != null && !customPayload.isEmpty()) {
      commandArgs.add("--custom_payload");
      commandArgs.add(customPayload);
    }
    return execAndParseShellResponse(
        DevopsCommand.builder()
            .regionUUID(region.getUuid())
            .command("zones")
            .commandArgs(commandArgs)
            .build());
  }

  /*
   * Example return from GCP:
   * {
   * "n1-standard-32": {
   * "prices": {
   * "us-west1": [
   * {
   * "price": 1.52,
   * "os": "Linux"
   * }
   * ],
   * "us-east1": [
   * {
   * "price": 1.52,
   * "os": "Linux"
   * }
   * ]
   * },
   * "numCores": 32,
   * "description": "32 vCPUs, 120 GB RAM",
   * "memSizeGb": 120,
   * "isShared": false
   * },
   * ...
   * }
   */
  public JsonNode getInstanceTypes(List<Region> regionList, String customPayload) {
    List<String> commandArgs = new ArrayList<>();
    commandArgs.add("--regions");
    regionList.forEach(region -> commandArgs.add(region.getCode()));
    if (customPayload != null && !customPayload.isEmpty()) {
      commandArgs.add("--custom_payload");
      commandArgs.add(customPayload);
    }
    return execAndParseShellResponse(
        DevopsCommand.builder()
            .regionUUID(regionList.get(0).getUuid())
            .command("instance_types")
            .commandArgs(commandArgs)
            .build());
  }

  public JsonNode getMachineImages(UUID providerUUID, Region region) {
    List<String> commandArgs = new ArrayList<>();
    commandArgs.add("--regions");
    commandArgs.add(region.getCode());
    return execAndParseShellResponse(
        DevopsCommand.builder()
            .providerUUID(providerUUID)
            .command("ami")
            .commandArgs(commandArgs)
            .build());
  }

  public JsonNode queryVpcs(UUID regionUUID, String arch) {
    List<String> commandArgs = new ArrayList<>();
    if (arch != null) {
      commandArgs.add("--architecture");
      commandArgs.add(arch);
    }
    return execAndParseShellResponse(
        DevopsCommand.builder()
            .regionUUID(regionUUID)
            .command("vpc")
            .commandArgs(commandArgs)
            .build());
  }

  public String getDefaultImage(Region region, String architecture) {
    String defaultImage = null;
    JsonNode result = queryVpcs(region.getUuid(), architecture);

    JsonNode regionInfo = result.get(region.getCode());
    if (regionInfo != null) {
      JsonNode defaultImageJson = regionInfo.get(DEFAULT_IMAGE_KEY);
      if (defaultImageJson != null) {
        defaultImage = defaultImageJson.asText();
      }
    }
    return defaultImage;
  }

  public JsonNode queryImage(UUID regionUUID, String ybImage) {
    List<String> commandArgs = new ArrayList<>();
    commandArgs.add("--machine_image");
    commandArgs.add(ybImage);
    return execAndParseShellResponse(
        DevopsCommand.builder()
            .regionUUID(regionUUID)
            .command("image")
            .commandArgs(commandArgs)
            .build());
  }

  public String getImageArchitecture(Region region) {

    if (StringUtils.isBlank(region.getYbImage())) {
      throw new PlatformServiceException(
          INTERNAL_SERVER_ERROR, "ybImage not set for region " + region.getCode());
    }
    JsonNode result = queryImage(region.getUuid(), region.getYbImage());

    if (result.has("error")) {
      throw new PlatformServiceException(
          INTERNAL_SERVER_ERROR, "Error querying image architecture " + result.get("error"));
    }

    String arch = null;
    JsonNode archJson = result.get(ARCHITECTURE_KEY);
    if (archJson != null) {
      arch = archJson.asText();
    }
    return arch;
  }

  public JsonNode queryVnet(UUID regionUUID) {
    List<String> commandArgs = new ArrayList<>();
    return execAndParseShellResponse(
        DevopsCommand.builder()
            .regionUUID(regionUUID)
            .command("vnet")
            .commandArgs(commandArgs)
            .build());
  }

  public String getVnetOrFail(Region region) {
    JsonNode result = queryVnet(region.getUuid());

    JsonNode regionVnet = result.get(region.getCode());
    if (regionVnet == null) {
      throw new PlatformServiceException(
          INTERNAL_SERVER_ERROR, "Could not get vnet for region: " + region.getCode());
    }
    return regionVnet.asText();
  }
}
