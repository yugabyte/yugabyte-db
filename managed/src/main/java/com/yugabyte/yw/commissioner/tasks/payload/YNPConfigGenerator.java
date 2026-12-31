// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks.payload;

import com.fasterxml.jackson.databind.node.ArrayNode;
import com.fasterxml.jackson.databind.node.ObjectNode;
import com.yugabyte.yw.commissioner.Common;
import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.common.CloudQueryHelper;
import com.yugabyte.yw.common.FileHelperService;
import com.yugabyte.yw.common.ImageBundleUtil;
import com.yugabyte.yw.common.NodeAgentClient;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.config.CustomerConfKeys;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.ProviderConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.forms.AdditionalServicesStateData;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.forms.UniverseTaskParams;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.ImageBundle;
import com.yugabyte.yw.models.InstanceType;
import com.yugabyte.yw.models.NodeInstance;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.CommonUtils;
import com.yugabyte.yw.models.helpers.DeviceInfo;
import com.yugabyte.yw.models.helpers.NodeDetails;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.nio.file.StandardOpenOption;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Objects;
import java.util.Set;
import java.util.UUID;
import java.util.regex.Pattern;
import java.util.stream.Collectors;
import javax.inject.Inject;
import lombok.Builder;
import lombok.Getter;
import lombok.NonNull;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.collections4.CollectionUtils;
import org.apache.commons.collections4.MapUtils;
import org.apache.commons.lang3.StringUtils;

/**
 * This class generates the configuration file for YugaByte Node Agent based on the provided
 * parameters and the data fetched from the database. It constructs a JSON configuration that YNP
 * can consume to perform operations on the node.
 */
@Slf4j
public class YNPConfigGenerator {
  private static final Pattern SAFE_MOUNT_PATH = Pattern.compile("^/[A-Za-z0-9._/-]+$");
  private static final Set<String> PROTECTED_MOUNT_PATHS =
      Set.of(
          "/",
          "/bin",
          "/boot",
          "/dev",
          "/etc",
          "/home",
          "/lib",
          "/lib64",
          "/mnt",
          "/mnt/resource",
          "/proc",
          "/root",
          "/run",
          "/sbin",
          "/sys",
          "/tmp",
          "/usr",
          "/var");
  private static final Set<String> PROTECTED_MOUNT_PATH_PREFIXES =
      Set.of(
          "/bin",
          "/boot",
          "/dev",
          "/etc",
          "/lib",
          "/lib64",
          "/mnt/resource",
          "/proc",
          "/root",
          "/run",
          "/sbin",
          "/sys",
          "/tmp",
          "/usr");

  private final RuntimeConfGetter confGetter;
  private final CloudQueryHelper queryHelper;
  private final ImageBundleUtil imageBundleUtil;
  private final FileHelperService fileHelperService;

  /** Generator input parameters. Some fields are optional. */
  @Builder(toBuilder = true)
  @Getter
  public static class ConfigParams {
    @NonNull private Path nodeAgentHome;
    @NonNull private Provider provider;
    private NodeInstance nodeInstance;
    private NodeDetails nodeDetails;
    private Universe universe;
    private boolean isYbPrebuiltImage;
    private UserIntent userIntent;
    // True if DB software is already present on the node.
    private boolean isSoftwarePresent;
    // True if DB data is already present on the node.
    private boolean isDataPresent;

    // Returns true if the node is a blank node (new node - no software and no data present).
    private boolean isBlankNode() {
      return !isSoftwarePresent && !isDataPresent;
    }

    // Mount path -> disk UUID mapping captured from /etc/fstab (e.g. before OS/root-volume
    // upgrade). When set, mount_ephemeral_drives remounts by these UUIDs instead of rediscovering
    // devices.
    private Map<String, String> pathToUUIDMapping;
  }

  @Inject
  public YNPConfigGenerator(
      RuntimeConfGetter confGetter,
      CloudQueryHelper queryHelper,
      ImageBundleUtil imageBundleUtil,
      FileHelperService fileHelperService) {
    this.confGetter = confGetter;
    this.queryHelper = queryHelper;
    this.imageBundleUtil = imageBundleUtil;
    this.fileHelperService = fileHelperService;
  }

  private String getLogLevel() {
    int requestLogLevel = confGetter.getGlobalConf(GlobalConfKeys.nodeAgentServerRequestLogLevel);
    // This mapping is same as in node-agent server config.
    switch (requestLogLevel) {
      case 0:
        return "DEBUG";
      case 1:
        return "INFO";
      case 2:
        return "WARN";
      case 3:
        return "ERROR";
      default:
        // Default log level
        return "INFO";
    }
  }

  private static void setCommunicationPorts(
      ObjectNode ynpNode, UniverseTaskParams.CommunicationPorts ports) {
    ynpNode.put("master_http_port", String.valueOf(ports.masterHttpPort));
    ynpNode.put("master_rpc_port", String.valueOf(ports.masterRpcPort));
    ynpNode.put("tserver_http_port", String.valueOf(ports.tserverHttpPort));
    ynpNode.put("tserver_rpc_port", String.valueOf(ports.tserverRpcPort));
    ynpNode.put("yb_controller_http_port", String.valueOf(ports.ybControllerHttpPort));
    ynpNode.put("yb_controller_rpc_port", String.valueOf(ports.ybControllerrRpcPort));
    ynpNode.put("ycql_server_http_port", String.valueOf(ports.yqlServerHttpPort));
    ynpNode.put("ycql_server_rpc_port", String.valueOf(ports.yqlServerRpcPort));
    ynpNode.put("ysql_server_http_port", String.valueOf(ports.ysqlServerHttpPort));
    ynpNode.put("ysql_server_rpc_port", String.valueOf(ports.ysqlServerRpcPort));
    ynpNode.put("node_exporter_port", String.valueOf(ports.nodeExporterPort));
  }

  private static String getValidatedAzureLunIndexes(NodeDetails node, DeviceInfo deviceInfo) {
    Integer expectedLunCount =
        Objects.requireNonNull(
            deviceInfo.numVolumes, "Number of volumes is required for Azure LUN metadata");
    Integer[] lunIndexes =
        Objects.requireNonNull(node.cloudInfo, "Cloud info is required for Azure nodes")
            .lun_indexes;
    Set<Integer> uniqueLunIndexes = new HashSet<>();
    if (lunIndexes == null || lunIndexes.length != expectedLunCount) {
      throw new IllegalStateException(
          String.format(
              "Invalid Azure LUN metadata for node %s: expected %d LUNs, found %s",
              node.nodeName, expectedLunCount, Arrays.toString(lunIndexes)));
    }
    for (Integer lunIndex : lunIndexes) {
      if (lunIndex == null || lunIndex < 0 || !uniqueLunIndexes.add(lunIndex)) {
        throw new IllegalStateException(
            String.format(
                "Invalid Azure LUN metadata for node %s: LUNs must be unique, non-negative"
                    + " integers, found %s",
                node.nodeName, Arrays.toString(lunIndexes)));
      }
    }
    return Arrays.stream(lunIndexes).map(String::valueOf).collect(Collectors.joining(" "));
  }

  private static List<String> getValidatedMountPaths(DeviceInfo deviceInfo, boolean isCloud) {
    Integer expectedMountCount = deviceInfo.numVolumes;
    List<String> mountPaths = new ArrayList<>();
    if (StringUtils.isNotBlank(deviceInfo.mountPoints)) {
      mountPaths.addAll(
          Arrays.stream(deviceInfo.mountPoints.split("\\s*,\\s*"))
              .map(String::trim)
              .filter(s -> !s.isEmpty())
              .collect(Collectors.toList()));
    } else {
      Objects.requireNonNull(
          deviceInfo.numVolumes, "Number of volumes is required to generate mount paths");
      for (int i = 0; i < expectedMountCount; i++) {
        mountPaths.add("/mnt/d" + i);
      }
    }
    if (expectedMountCount == null) {
      if (isCloud) {
        throw new IllegalStateException("Number of volumes is required for cloud mount paths");
      }
      expectedMountCount = mountPaths.size();
    }
    if (expectedMountCount < 0) {
      throw new IllegalStateException("Number of volumes cannot be negative");
    }
    if (mountPaths.size() != expectedMountCount) {
      throw new IllegalStateException(
          String.format(
              "Expected %d unique mount paths, found %s", expectedMountCount, mountPaths));
    }

    Set<String> uniqueMountPaths = new HashSet<>();
    for (String mountPath : mountPaths) {
      if (uniqueMountPaths.contains(mountPath)) {
        throw new IllegalStateException("Duplicate mount path: " + mountPath);
      }
      if (!isCloud) {
        uniqueMountPaths.add(mountPath);
        continue;
      }
      Path normalizedPath;
      try {
        normalizedPath = Paths.get(mountPath).normalize();
      } catch (RuntimeException e) {
        throw new IllegalStateException("Invalid mount path: " + mountPath, e);
      }
      boolean protectedPrefix =
          PROTECTED_MOUNT_PATH_PREFIXES.stream()
              .anyMatch(prefix -> mountPath.equals(prefix) || mountPath.startsWith(prefix + "/"));
      boolean approvedCloudRoot =
          mountPath.equals("/data")
              || mountPath.startsWith("/data/")
              || mountPath.startsWith("/mnt/");
      if (!SAFE_MOUNT_PATH.matcher(mountPath).matches()
          || !normalizedPath.isAbsolute()
          || !normalizedPath.toString().equals(mountPath)
          || !approvedCloudRoot
          || PROTECTED_MOUNT_PATHS.contains(mountPath)
          || protectedPrefix) {
        throw new IllegalStateException("Unsafe mount path: " + mountPath);
      }
      for (String existingMountPath : uniqueMountPaths) {
        if (mountPath.startsWith(existingMountPath + "/")
            || existingMountPath.startsWith(mountPath + "/")) {
          throw new IllegalStateException(
              String.format(
                  "Overlapping mount paths are not allowed: %s and %s",
                  existingMountPath, mountPath));
        }
      }
      uniqueMountPaths.add(mountPath);
    }
    return mountPaths;
  }

  private void populateFromProvider(ConfigParams params, ObjectNode rootNode) {
    Provider provider = Objects.requireNonNull(params.getProvider());
    ObjectNode ynpNode = (ObjectNode) rootNode.get("ynp");
    ObjectNode extraNode = (ObjectNode) rootNode.get("extra");
    ynpNode.put(
        "tmp_directory", confGetter.getConfForScope(provider, ProviderConfKeys.remoteTmpDirectory));
    if (!provider.getYbHome().isEmpty()) {
      ynpNode.put("yb_home_dir", provider.getYbHome());
    }
    if (confGetter.getConfForScope(provider, ProviderConfKeys.useSystemLevelSystemd)) {
      ynpNode.put("use_system_level_systemd", true);
    }
    ynpNode.put("is_airgap", provider.getDetails().airGapInstall);
    // Skip available_ports checks for CSPs because it sometimes fails.
    ynpNode.put("check_available_ports", params.isBlankNode() && provider.isManualOnprem());
    // Skip clean_dirs checks for CSPs because it sometimes fails.
    ynpNode.put("check_clean_dirs", params.isBlankNode() && provider.isManualOnprem());

    ynpNode.put(
        "min_home_dir_space_gb",
        params.isSoftwarePresent
            ? "0"
            : String.valueOf(
                confGetter.getConfForScope(provider, ProviderConfKeys.minHomeDirSpaceGb)));
    ynpNode.put(
        "min_mount_point_dir_space_gb",
        String.valueOf(
            params.isDataPresent
                ? "0"
                : confGetter.getConfForScope(provider, ProviderConfKeys.minMountPointDirSpaceGb)));
    ynpNode.put(
        "min_tmp_dir_space_gb",
        params.isSoftwarePresent
            ? "0"
            : String.valueOf(
                confGetter.getConfForScope(provider, ProviderConfKeys.minTempDirSpaceGb)));
    ynpNode.put(
        "min_prometheus_space_gb",
        params.isSoftwarePresent
            ? "0"
            : String.valueOf(
                confGetter.getConfForScope(provider, ProviderConfKeys.minPrometheusSpaceGb)));
    extraNode.put("is_cloud", !provider.isManualOnprem());
    extraNode.put("cloud_type", provider.getCode());
    ynpNode.put("configure_cgroup", Util.configureCgroup(provider, true, confGetter));
    // Set package path
    extraNode.put("package_path", params.getNodeAgentHome().resolve("thirdparty").toString());
    if (CollectionUtils.isNotEmpty(params.getProvider().getDetails().getNtpServers())) {
      ArrayNode arrayNode = Util.OBJECT_MAPPER.createArrayNode();
      params.getProvider().getDetails().getNtpServers().forEach(s -> arrayNode.add(s));
      ynpNode.set("chrony_servers", arrayNode);
    }
  }

  private void populateFromNodeInstance(ConfigParams params, ObjectNode rootNode) {
    Provider provider = Objects.requireNonNull(params.getProvider());
    NodeInstance nodeInstance = Objects.requireNonNull(params.getNodeInstance());
    ObjectNode ynpNode = (ObjectNode) rootNode.get("ynp");
    ObjectNode extraNode = (ObjectNode) rootNode.get("extra");
    InstanceType instanceType =
        InstanceType.get(provider.getUuid(), nodeInstance.getInstanceTypeCode());
    ynpNode.put("node_ip", nodeInstance.getDetails().ip);
    String mountPaths =
        instanceType.getInstanceTypeDetails().volumeDetailsList.stream()
            .map(vd -> vd.mountPath)
            .filter(Objects::nonNull)
            .filter(s -> !s.isBlank())
            .map(String::trim)
            .collect(Collectors.joining(" "));
    extraNode.put("mount_paths", mountPaths);
    extraNode.put(
        "volume_size", instanceType.getInstanceTypeDetails().volumeDetailsList.get(0).volumeSizeGB);
  }

  private void populateFromNodeDetails(ConfigParams params, ObjectNode rootNode) {
    Provider provider = Objects.requireNonNull(params.getProvider());
    NodeDetails node = Objects.requireNonNull(params.getNodeDetails());
    ObjectNode ynpNode = (ObjectNode) rootNode.get("ynp");
    ObjectNode extraNode = (ObjectNode) rootNode.get("extra");
    Universe universe =
        Objects.requireNonNull(
            params.getUniverse(), "Universe must be provided if node details are provided");
    UserIntent userIntent = params.userIntent;
    if (userIntent == null) {
      userIntent =
          Objects.requireNonNull(
              universe.getCluster(node.placementUuid).userIntent, "User intent must be available");
    }
    if (node.cloudInfo.private_ip != null) {
      ynpNode.put("node_ip", node.cloudInfo.private_ip);
    }
    // Task-aware configure_cgroup, read from the fresh universe cluster (same source as
    // ConfigureServer in NodeAgentRpcPayload) so the systemd ExecStart gate and the wrapper copy
    // agree. Re-provisioning an existing node honors the persisted isCpuCgroupConfigured flag only
    // (falling back to the provider default would enable cgroup for a legacy universe and reference
    // a wrapper that was never shipped); brand-new provisioning falls back to the provider default
    // since the flag isn't frozen yet.
    // TODO(vivek): revisit this flag. isCpuCgroupConfigured lives in UserIntent (the user spec) but
    // records what was configured; it should be a separate persisted universe attribute.
    UserIntent persistedUserIntent = universe.getCluster(node.placementUuid).userIntent;
    // No software and no data means this is a brand-new node.
    ynpNode.put(
        "configure_cgroup",
        Util.configureCgroup(persistedUserIntent, provider, params.isBlankNode(), confGetter));
    DeviceInfo deviceInfo = userIntent.evaluateDeviceInfoForNode(node);
    List<String> mountPaths =
        getValidatedMountPaths(deviceInfo, provider.getCloudCode() != CloudType.onprem);
    // DeviceInfo stores custom mount points as CSV, while YNP consumes a shell word list.
    extraNode.put("mount_paths", String.join(" ", mountPaths));
    if (provider.getCloudCode() == Common.CloudType.azu) {
      extraNode.put("disk_lun_indexes", getValidatedAzureLunIndexes(node, deviceInfo));
    }
    if (provider.getCloudCode() != CloudType.onprem) {
      // Set device paths for cloud providers
      String storageType = null;
      if (deviceInfo.storageType != null) {
        storageType = deviceInfo.storageType.toString().toLowerCase();
      }
      List<String> devicePaths =
          this.queryHelper.getDeviceNames(
              provider,
              provider.getCloudCode(),
              Integer.toString(deviceInfo.numVolumes),
              storageType,
              node.cloudInfo.region,
              node.cloudInfo.instance_type);
      extraNode.put("device_paths", String.join(" ", devicePaths));
    }
    if (provider.getCloudCode() != CloudType.onprem) {
      if (node.sshPortOverride != null && node.sshPortOverride != 22) {
        extraNode.put("custom_ssh_port", node.sshPortOverride);
      } else if (node.sshPortOverride == null) {
        UUID imageBundleUUID =
            Util.retreiveImageBundleUUID(universe.getUniverseDetails().arch, userIntent, provider);
        if (imageBundleUUID != null) {
          ImageBundle.NodeProperties overwriteProperties =
              imageBundleUtil.getNodePropertiesOrFail(
                  imageBundleUUID, node.getRegion(), provider.getCloudCode().toString());
          if (overwriteProperties.getSshPort() != 22) {
            extraNode.put("custom_ssh_port", overwriteProperties.getSshPort());
          }
        }
      }
    }
  }

  private void populateFromUniverse(ConfigParams params, ObjectNode rootNode) {
    Universe universe = Objects.requireNonNull(params.getUniverse());
    ObjectNode ynpNode = (ObjectNode) rootNode.get("ynp");
    UniverseTaskParams.CommunicationPorts ports = universe.getUniverseDetails().communicationPorts;
    if (params.getNodeDetails() != null) {
      // The universe's saved ports are still the old ones while an Edit Universe that changes
      // them is running (they are only persisted at the end of the task). The node carries the
      // ports it is being provisioned with, and the node agent checks node_exporter on the node's
      // port, so every port YNP configures or prechecks must come from the node.
      ports =
          UniverseTaskParams.CommunicationPorts.exportToCommunicationPorts(
              new UniverseTaskParams.CommunicationPorts(), params.getNodeDetails());
    }
    setCommunicationPorts(ynpNode, ports);
    ynpNode.put("is_ybcontroller_disabled", !universe.getUniverseDetails().isEnableYbc());
    ynpNode.put(
        "is_configure_clockbound",
        universe.getUniverseDetails().getPrimaryCluster().userIntent.isUseClockbound());
    // Drives the ConfigureFips module, which puts the node's kernel and crypto policy into FIPS
    // mode. Same flag that turns on openssl_require_fips for the database itself.
    ynpNode.put("is_fips_enabled", universe.getUniverseDetails().fipsEnabled);
    Customer customer = Customer.getOrBadRequest(params.getProvider().getCustomerUUID());
    boolean enableEarlyoomFeature =
        confGetter.getConfForScope(customer, CustomerConfKeys.enableEarlyoomFeature);
    if (enableEarlyoomFeature) {
      AdditionalServicesStateData data = universe.getUniverseDetails().additionalServicesStateData;
      if (data != null) {
        ObjectNode earlyoomNode = Util.OBJECT_MAPPER.createObjectNode();
        if (data.isEarlyoomEnabled()) {
          earlyoomNode.put("earlyoom_enable", true);
          earlyoomNode.put(
              "earlyoom_args", AdditionalServicesStateData.toArgs(data.getEarlyoomConfig()));
        }
        ynpNode.set("earlyoom", earlyoomNode);
      }
    }
  }

  /**
   * This method generates the YNP config as a JSON object based on the provided parameters.
   *
   * @param params the input config params.
   * @return the generated config as an ObjectNode.
   */
  public ObjectNode generateConfig(ConfigParams params) {
    // Create the required JSON nodes.
    ObjectNode rootNode = Util.OBJECT_MAPPER.createObjectNode();
    ObjectNode ynpNode = Util.OBJECT_MAPPER.createObjectNode();
    ObjectNode extraNode = Util.OBJECT_MAPPER.createObjectNode();
    ObjectNode loggingNode = Util.OBJECT_MAPPER.createObjectNode();
    // Field 'ynp' inserts key-value pairs inside 'ynp'section in the config.
    rootNode.set("ynp", ynpNode);
    // Field 'extra' inserts key-value pairs at the top-level in the config.
    rootNode.set("extra", extraNode);
    // Field 'logging' inserts key-value pairs inside 'logging' in the config.
    rootNode.set("logging", loggingNode);
    // Set up the common independent fields.
    ynpNode.put("is_install_node_agent", false);
    ynpNode.put("yb_user_id", "1994");
    ynpNode.put("is_yb_prebuilt_image", params.isYbPrebuiltImage());
    // A FIPS enabled YBA only allows FIPS enabled universes, so a node checked without a universe
    // (adding it to an on-prem provider) is held to the same requirement. Overridden by the
    // universe's own flag below when there is one.
    ynpNode.put("is_fips_enabled", confGetter.getStaticConf().getBoolean(CommonUtils.FIPS_ENABLED));

    // TLS 1.2 cipher suites the node agent accepts, passed to its installer. Empty means the
    // default; the flag is then left out and the install resets the list saved on the node.
    ArrayNode tlsCiphers = ynpNode.putArray("node_agent_tls_cipher_suites");
    NodeAgentClient.getAllowedTlsCiphers(confGetter).forEach(tlsCiphers::add);
    // Propagate the YNP version check flag so the YNP (Go) code respects it uniformly when
    // comparing versions across all provisioning and precheck paths.
    extraNode.put(
        "enable_ynp_version_check", confGetter.getGlobalConf(GlobalConfKeys.enableYnpVersionCheck));
    // Set the logging level based on the global config.
    loggingNode.put("level", getLogLevel());
    loggingNode.put("directory", params.getNodeAgentHome().resolve("logs").toString());
    String ybUserHomeOverride =
        confGetter
            .getConfForScope(params.getProvider(), ProviderConfKeys.ybUserHomeOverride)
            .trim();
    if (StringUtils.isNotEmpty(ybUserHomeOverride)) {
      log.info("Using yb_user_home override value from provider config: {}", ybUserHomeOverride);
      ynpNode.put("yb_user_home", ybUserHomeOverride);
    }
    // Set up provider specific fields.
    populateFromProvider(params, rootNode);
    if (params.getNodeInstance() != null) {
      // Set up node instance specific fields.
      populateFromNodeInstance(params, rootNode);
    }
    if (params.getNodeDetails() != null) {
      // Set up node details specific fields.
      populateFromNodeDetails(params, rootNode);
    }
    if (params.getUniverse() != null) {
      // Set up node universe specific fields.
      populateFromUniverse(params, rootNode);
    }
    if (MapUtils.isNotEmpty(params.getPathToUUIDMapping())) {
      // Encoded as "path=uuid path2=uuid2".
      // Consumed by mount_ephemeral_drives when remounting preserved disks.
      ((ObjectNode) rootNode.get("extra"))
          .put("path_to_uuid_mapping", encodePathToUuidMapping(params.getPathToUUIDMapping()));
    }
    return rootNode;
  }

  static String encodePathToUuidMapping(Map<String, String> pathToUUIDMapping) {
    return pathToUUIDMapping.entrySet().stream()
        .map(e -> e.getKey() + "=" + e.getValue())
        .collect(Collectors.joining(" "));
  }

  /**
   * This generates the YNP config file and writes it to a temporary location.
   *
   * @param params the input config params.
   * @return the path to the generated config file.
   */
  public Path generateConfigFile(ConfigParams params) {
    ObjectNode rootNode = generateConfig(params);
    ObjectNode ynpNode = (ObjectNode) rootNode.get("ynp");
    try {
      Path tmpConfigFilepath =
          fileHelperService.createTempFile(ynpNode.get("node_ip").asText() + "-", ".json");
      // Convert to JSON string
      String jsonString =
          Util.OBJECT_MAPPER.writerWithDefaultPrettyPrinter().writeValueAsString(rootNode);
      // Log JSON for debugging
      log.debug("Generated JSON:\n{}", jsonString);
      // Write to file with proper truncation
      Files.write(
          tmpConfigFilepath,
          jsonString.getBytes(StandardCharsets.UTF_8),
          StandardOpenOption.CREATE,
          StandardOpenOption.TRUNCATE_EXISTING);
      return tmpConfigFilepath;
    } catch (IOException e) {
      log.error("Failed generating JSON file: ", e);
      throw new RuntimeException(e);
    }
  }
}
