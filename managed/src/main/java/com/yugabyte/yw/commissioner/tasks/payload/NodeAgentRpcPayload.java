// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks.payload;

import com.fasterxml.jackson.databind.JsonNode;
import com.google.common.annotations.VisibleForTesting;
import com.typesafe.config.Config;
import com.yugabyte.yw.cloud.PublicCloudConstants.Architecture;
import com.yugabyte.yw.cloud.gcp.GCPCloudImpl;
import com.yugabyte.yw.commissioner.Common;
import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.commissioner.tasks.UniverseTaskBase;
import com.yugabyte.yw.commissioner.tasks.UniverseTaskBase.ServerType;
import com.yugabyte.yw.commissioner.tasks.params.NodeTaskParams;
import com.yugabyte.yw.commissioner.tasks.subtasks.AnsibleClusterServerCtl;
import com.yugabyte.yw.commissioner.tasks.subtasks.AnsibleConfigureServers;
import com.yugabyte.yw.commissioner.tasks.subtasks.ChangeInstanceType;
import com.yugabyte.yw.commissioner.tasks.subtasks.ManageCloudFederation;
import com.yugabyte.yw.commissioner.tasks.subtasks.ManageOtelCollector;
import com.yugabyte.yw.common.FileHelperService;
import com.yugabyte.yw.common.NodeAgentClient;
import com.yugabyte.yw.common.NodeManager;
import com.yugabyte.yw.common.NodeUniverseManager;
import com.yugabyte.yw.common.RedactingService;
import com.yugabyte.yw.common.RedactingService.RedactionTarget;
import com.yugabyte.yw.common.ReleaseContainer;
import com.yugabyte.yw.common.ReleaseManager;
import com.yugabyte.yw.common.ShellProcessContext;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.audit.otel.OtelCollectorConfigGenerator;
import com.yugabyte.yw.common.audit.otel.OtelCollectorUtil;
import com.yugabyte.yw.common.certmgmt.CertificateHelper;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.ProviderConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.common.export.TelemetryConfig;
import com.yugabyte.yw.common.gflags.GFlagsUtil;
import com.yugabyte.yw.common.utils.FileUtils;
import com.yugabyte.yw.common.utils.Pair;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.forms.UpgradeTaskParams;
import com.yugabyte.yw.models.NodeAgent;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Region;
import com.yugabyte.yw.models.TelemetryProvider;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.CloudInfoInterface;
import com.yugabyte.yw.models.helpers.CrossCloudFederationDirections;
import com.yugabyte.yw.models.helpers.CrossCloudFederationTarget;
import com.yugabyte.yw.models.helpers.DeviceInfo;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.TelemetryProviderService;
import com.yugabyte.yw.models.helpers.exporters.audit.AuditLogConfig;
import com.yugabyte.yw.models.helpers.exporters.audit.YCQLAuditConfig;
import com.yugabyte.yw.models.helpers.exporters.query.QueryLogConfig;
import com.yugabyte.yw.models.helpers.telemetry.GCPCloudMonitoringConfig;
import com.yugabyte.yw.nodeagent.ConfigureCloudFederationInput;
import com.yugabyte.yw.nodeagent.ConfigureNodeExporterInput;
import com.yugabyte.yw.nodeagent.ConfigureServerInput;
import com.yugabyte.yw.nodeagent.DownloadSoftwareInput;
import com.yugabyte.yw.nodeagent.GcsConfig;
import com.yugabyte.yw.nodeagent.InstallOtelCollectorInput;
import com.yugabyte.yw.nodeagent.InstallSoftwareInput;
import com.yugabyte.yw.nodeagent.InstallYbcInput;
import com.yugabyte.yw.nodeagent.OciSourceConfig;
import com.yugabyte.yw.nodeagent.RefreshLogPurgeInput;
import com.yugabyte.yw.nodeagent.S3Config;
import com.yugabyte.yw.nodeagent.ServerControlInput;
import com.yugabyte.yw.nodeagent.ServerControlType;
import com.yugabyte.yw.nodeagent.ServerGFlagsInput;
import com.yugabyte.yw.nodeagent.SetupCGroupInput;
import java.io.File;
import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.Objects;
import java.util.UUID;
import java.util.stream.Collectors;
import java.util.stream.IntStream;
import java.util.stream.Stream;
import javax.annotation.Nullable;
import javax.inject.Inject;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.lang3.StringUtils;
import play.libs.Json;

@Slf4j
public class NodeAgentRpcPayload {
  public static final String DEFAULT_CONFIGURE_USER = "yugabyte";
  // Fixed AWS profile name written to ~/.aws/config and exported as AWS_PROFILE for S3-on-GCP
  // federation; internal to the node, so not user-configurable.
  public static final String YB_CROSS_CLOUD_FEDERATION_AWS_PROFILE = "yb-cross-cloud-federation";
  private final ReleaseManager releaseManager;
  private final Config appConfig;
  private final OtelCollectorConfigGenerator otelCollectorConfigGenerator;
  private final TelemetryProviderService telemetryProviderService;
  private final FileHelperService fileHelperService;
  private final RuntimeConfGetter confGetter;
  private final NodeAgentClient nodeAgentClient;
  private final NodeUniverseManager nodeUniverseManager;
  private final NodeManager nodeManager;

  @Inject
  public NodeAgentRpcPayload(
      ReleaseManager releaseManager,
      Config appConfig,
      RuntimeConfGetter confGetter,
      OtelCollectorConfigGenerator otelCollectorConfigGenerator,
      TelemetryProviderService telemetryProviderService,
      FileHelperService fileHelperService,
      NodeAgentClient nodeAgentClient,
      NodeUniverseManager nodeUniverseManager,
      NodeManager nodeManager) {
    this.releaseManager = releaseManager;
    this.appConfig = appConfig;
    this.otelCollectorConfigGenerator = otelCollectorConfigGenerator;
    this.telemetryProviderService = telemetryProviderService;
    this.fileHelperService = fileHelperService;
    this.confGetter = confGetter;
    this.nodeAgentClient = nodeAgentClient;
    this.nodeUniverseManager = nodeUniverseManager;
    this.nodeManager = nodeManager;
  }

  private static Map<String, String> filterCertsAndTlsGFlags(
      AnsibleConfigureServers.Params taskParam, Universe universe, List<String> flags) {
    Map<String, String> result =
        new HashMap<>(GFlagsUtil.getCertsAndTlsGFlags(taskParam, universe));
    result.keySet().retainAll(flags);
    return result;
  }

  private List<String> getMountPoints(DeviceInfo deviceInfo, CloudType cloudType) {
    Objects.requireNonNull(
        deviceInfo, () -> "DeviceInfo cannot be null for cloud type: " + cloudType);
    if (StringUtils.isNotBlank(deviceInfo.mountPoints)) {
      return Arrays.stream(deviceInfo.mountPoints.split("\\s*,\\s*"))
          .map(String::trim)
          .filter(s -> !s.isEmpty())
          .collect(Collectors.toList());
    }
    if (deviceInfo.numVolumes != null && cloudType != Common.CloudType.onprem) {
      return IntStream.range(0, deviceInfo.numVolumes)
          .mapToObj(i -> "/mnt/d" + i)
          .collect(Collectors.toList());
    }
    // Avoid silent failure if mount points cannot be determined.
    throw new IllegalArgumentException(
        "Mount points cannot be determined for cloud type: " + cloudType);
  }

  private String getYbPackage(ReleaseContainer release, Architecture arch, Region region) {
    Objects.requireNonNull(release, "Release container cannot be null");
    String ybServerPackage = null;
    if (arch != null) {
      ybServerPackage = release.getFilePath(arch);
    } else {
      ybServerPackage =
          release.getFilePath(Objects.requireNonNull(region, "Region cannot be null"));
    }
    return ybServerPackage;
  }

  private String getThirdpartyPackagePath() {
    String packagePath = appConfig.getString("yb.thirdparty.packagePath");
    if (packagePath != null && !packagePath.isEmpty()) {
      File thirdpartyPackagePath = new File(packagePath);
      if (thirdpartyPackagePath.exists() && thirdpartyPackagePath.isDirectory()) {
        return packagePath;
      }
    }

    return null;
  }

  /**
   * Name of the otel collector archive as it lands in the third-party package directory. The
   * dependency list is fetched with {@code wget -i}, which saves each file under its URL basename,
   * so this must track the archive names published to ybm-package-store. The executable inside is
   * named {@code otelcol-unified}; node-agent renames it to {@code otelcol-contrib} on extract to
   * keep the running process name stable.
   */
  private String getOtelCollectorPackagePath(Architecture arch) {
    String architecture = "";
    if (arch.equals(Architecture.x86_64)) {
      architecture = "amd64";
    } else {
      architecture = "arm64";
    }
    return String.format(
        "otelcol-unified_%s_%s_%s.tar.gz",
        ManageOtelCollector.OtelCollectorVersion,
        ManageOtelCollector.OtelCollectorPlatform,
        architecture);
  }

  private void setAwsCredentialsInBuilder(
      String accessKey, String secretKey, InstallOtelCollectorInput.Builder builder) {
    if (StringUtils.isNotEmpty(accessKey)) {
      builder.setOtelColAwsAccessKey(accessKey);
    }
    if (StringUtils.isNotEmpty(secretKey)) {
      builder.setOtelColAwsSecretKey(secretKey);
    }
  }

  private DownloadSoftwareInput.Builder fillYbReleaseMetadata(
      Universe universe,
      Provider provider,
      NodeDetails node,
      String ybSoftwareVersion,
      Region region,
      Architecture arch,
      DownloadSoftwareInput.Builder downloadSoftwareInputBuilder,
      NodeAgent nodeAgent,
      String customTmpDirectory) {
    Map<String, String> envConfig = CloudInfoInterface.fetchEnvVars(provider);
    ReleaseContainer release = releaseManager.getReleaseByVersion(ybSoftwareVersion);
    String ybServerPackage = getYbPackage(release, arch, region);
    downloadSoftwareInputBuilder.setYbPackage(ybServerPackage);
    if (release.isS3Download(ybServerPackage)) {
      downloadSoftwareInputBuilder.setS3RemoteDownload(true);
      String accessKey = envConfig.get("AWS_ACCESS_KEY_ID");
      if (StringUtils.isEmpty(accessKey)) {
        // TODO: This will be removed once iTest moves to new release API.
        accessKey = release.getAwsAccessKey(arch);
      }
      if (StringUtils.isEmpty(accessKey)) {
        accessKey = System.getenv("AWS_ACCESS_KEY_ID");
      }
      if (StringUtils.isNotBlank(accessKey)) {
        downloadSoftwareInputBuilder.setAwsAccessKey(accessKey);
      }
      String secretKey = envConfig.get("AWS_SECRET_ACCESS_KEY");
      if (StringUtils.isEmpty(secretKey)) {
        secretKey = release.getAwsSecretKey(arch);
      }
      if (StringUtils.isEmpty(secretKey)) {
        secretKey = System.getenv("AWS_SECRET_ACCESS_KEY");
      }
      if (StringUtils.isNotBlank(secretKey)) {
        downloadSoftwareInputBuilder.setAwsSecretKey(secretKey);
      }
    } else if (release.isGcsDownload(ybServerPackage)) {
      downloadSoftwareInputBuilder.setGcsRemoteDownload(true);
      // Upload the Credential json to the remote host.
      nodeAgentClient.uploadFile(
          nodeAgent,
          envConfig.get(GCPCloudImpl.GCE_PROJECT_PROPERTY),
          customTmpDirectory
              + "/"
              + Paths.get(envConfig.get(GCPCloudImpl.GCE_PROJECT_PROPERTY))
                  .getFileName()
                  .toString(),
          DEFAULT_CONFIGURE_USER,
          0,
          null);
      downloadSoftwareInputBuilder.setGcsCredentialsJson(
          customTmpDirectory
              + "/"
              + Paths.get(envConfig.get(GCPCloudImpl.GCE_PROJECT_PROPERTY))
                  .getFileName()
                  .toString());
    } else if (release.isHttpDownload(ybServerPackage)) {
      downloadSoftwareInputBuilder.setHttpRemoteDownload(true);
      if (StringUtils.isNotBlank(release.getHttpChecksum())) {
        downloadSoftwareInputBuilder.setHttpPackageChecksum(
            release.getHttpChecksum().toLowerCase());
      }
    } else if (release.hasLocalRelease()) {
      // Upload the release to the node.
      nodeAgentClient.uploadFile(
          nodeAgent,
          ybServerPackage,
          customTmpDirectory + "/" + Paths.get(ybServerPackage).getFileName().toString(),
          DEFAULT_CONFIGURE_USER,
          0,
          null);
      downloadSoftwareInputBuilder.setYbPackage(
          customTmpDirectory + "/" + Paths.get(ybServerPackage).getFileName().toString());
    }
    downloadSoftwareInputBuilder.setRemoteTmp(customTmpDirectory);
    downloadSoftwareInputBuilder.setYbHomeDir(provider.getYbHome());
    int numReleasesToKeep =
        confGetter.getConfForScope(universe, UniverseConfKeys.ybNumReleasesToKeepDefault);
    if (!appConfig.getBoolean("yb.cloud.enabled")) {
      numReleasesToKeep =
          confGetter.getConfForScope(universe, UniverseConfKeys.ybNumReleasesToKeepCloud);
    }
    downloadSoftwareInputBuilder.setNumReleasesToKeep(numReleasesToKeep);
    return downloadSoftwareInputBuilder;
  }

  private Map<String, String> populateTLSRotateFlags(
      Universe universe,
      AnsibleConfigureServers.Params taskParams,
      String taskSubType,
      Map<String, String> gflags) {
    // Populate gFlags based on the rotation round.
    final List<String> tlsGflagsToReplace =
        Arrays.asList(
            GFlagsUtil.USE_NODE_TO_NODE_ENCRYPTION,
            GFlagsUtil.USE_CLIENT_TO_SERVER_ENCRYPTION,
            GFlagsUtil.ALLOW_INSECURE_CONNECTIONS,
            GFlagsUtil.CERTS_DIR,
            GFlagsUtil.CERTS_FOR_CLIENT_DIR);
    if (UpgradeTaskParams.UpgradeTaskSubType.Round1GFlagsUpdate.name().equals(taskSubType)) {
      if (taskParams.nodeToNodeChange > 0) {
        gflags.putAll(filterCertsAndTlsGFlags(taskParams, universe, tlsGflagsToReplace));
        gflags.put(GFlagsUtil.ALLOW_INSECURE_CONNECTIONS, "true");
      } else if (taskParams.nodeToNodeChange < 0) {
        gflags.put(GFlagsUtil.ALLOW_INSECURE_CONNECTIONS, "true");
      } else {
        gflags.putAll(filterCertsAndTlsGFlags(taskParams, universe, tlsGflagsToReplace));
      }
    } else if (UpgradeTaskParams.UpgradeTaskSubType.Round2GFlagsUpdate.name().equals(taskSubType)) {
      if (taskParams.nodeToNodeChange > 0) {
        gflags.putAll(
            filterCertsAndTlsGFlags(
                taskParams,
                universe,
                Collections.singletonList(GFlagsUtil.ALLOW_INSECURE_CONNECTIONS)));
      } else if (taskParams.nodeToNodeChange < 0) {
        gflags.putAll(filterCertsAndTlsGFlags(taskParams, universe, tlsGflagsToReplace));
      } else {
        log.warn("Round2 upgrade not required when there is no change in node-to-node");
      }
    }
    return gflags;
  }

  public InstallSoftwareInput setupInstallSoftwareBits(
      Universe universe, NodeDetails nodeDetails, NodeTaskParams taskParams, NodeAgent nodeAgent) {
    InstallSoftwareInput.Builder installSoftwareInputBuilder = InstallSoftwareInput.newBuilder();
    String ybSoftwareVersion = "";
    if (taskParams instanceof AnsibleConfigureServers.Params) {
      AnsibleConfigureServers.Params params = (AnsibleConfigureServers.Params) taskParams;
      ybSoftwareVersion = params.ybSoftwareVersion;
    }
    Cluster cluster = universe.getCluster(nodeDetails.placementUuid);
    Provider provider = Util.getProviderForNode(nodeDetails, cluster);
    String customTmpDirectory =
        confGetter.getConfForScope(provider, ProviderConfKeys.remoteTmpDirectory);
    ReleaseContainer release = releaseManager.getReleaseByVersion(ybSoftwareVersion);
    String ybServerPackage =
        getYbPackage(release, universe.getUniverseDetails().arch, taskParams.getRegion());
    installSoftwareInputBuilder.setYbPackage(ybServerPackage);
    if (!nodeDetails.isInPlacement(universe.getUniverseDetails().getPrimaryCluster().uuid)) {
      // For RR we don't setup master
      installSoftwareInputBuilder.addSymLinkFolders("tserver");
    } else {
      String processType = taskParams.getProperty("processType");
      if (processType == null || processType.isEmpty()) {
        installSoftwareInputBuilder.addSymLinkFolders("tserver");
        installSoftwareInputBuilder.addSymLinkFolders("master");
      } else {
        // This is needed for software upgrades flow, where-in we update
        // the symlinks one after the other for master & t-servers.
        installSoftwareInputBuilder.addSymLinkFolders(processType.toLowerCase());
      }
    }
    installSoftwareInputBuilder.setRemoteTmp(customTmpDirectory);
    installSoftwareInputBuilder.setYbHomeDir(provider.getYbHome());

    return installSoftwareInputBuilder.build();
  }

  public DownloadSoftwareInput setupDownloadSoftwareBits(
      Universe universe, NodeDetails nodeDetails, NodeTaskParams taskParams, NodeAgent nodeAgent) {
    DownloadSoftwareInput.Builder downloadSoftwareInputBuilder = DownloadSoftwareInput.newBuilder();
    String ybSoftwareVersion = "";
    if (taskParams instanceof AnsibleConfigureServers.Params) {
      AnsibleConfigureServers.Params params = (AnsibleConfigureServers.Params) taskParams;
      ybSoftwareVersion = params.ybSoftwareVersion;
    }
    Cluster cluster = universe.getCluster(nodeDetails.placementUuid);
    Provider provider = Util.getProviderForNode(nodeDetails, cluster);
    String customTmpDirectory =
        confGetter.getConfForScope(provider, ProviderConfKeys.remoteTmpDirectory);
    downloadSoftwareInputBuilder =
        fillYbReleaseMetadata(
            universe,
            provider,
            nodeDetails,
            ybSoftwareVersion,
            taskParams.getRegion(),
            universe.getUniverseDetails().arch,
            downloadSoftwareInputBuilder,
            nodeAgent,
            customTmpDirectory);
    return downloadSoftwareInputBuilder.build();
  }

  public InstallYbcInput setupInstallYbcSoftwareBits(
      Universe universe, NodeDetails nodeDetails, NodeTaskParams taskParams, NodeAgent nodeAgent) {
    InstallYbcInput.Builder installYbcInputBuilder = InstallYbcInput.newBuilder();
    String ybSoftwareVersion = "";
    if (taskParams instanceof AnsibleConfigureServers.Params) {
      AnsibleConfigureServers.Params params = (AnsibleConfigureServers.Params) taskParams;
      ybSoftwareVersion = params.ybSoftwareVersion;
    }
    ReleaseContainer release = releaseManager.getReleaseByVersion(ybSoftwareVersion);
    String ybServerPackage =
        getYbPackage(release, universe.getUniverseDetails().arch, taskParams.getRegion());
    Cluster cluster = universe.getCluster(nodeDetails.placementUuid);
    Provider provider = Util.getProviderForNode(nodeDetails, cluster);
    String customTmpDirectory =
        confGetter.getConfForScope(provider, ProviderConfKeys.remoteTmpDirectory);
    String ybcPackage = null;
    Pair<String, String> ybcPackageDetails =
        Util.getYbcPackageDetailsFromYbServerPackage(ybServerPackage);
    String stableYbc = confGetter.getGlobalConf(GlobalConfKeys.ybcStableVersion);
    ReleaseManager.ReleaseMetadata releaseMetadata =
        releaseManager.getYbcReleaseByVersion(
            stableYbc, ybcPackageDetails.getFirst(), ybcPackageDetails.getSecond());
    if (releaseMetadata == null) {
      throw new RuntimeException(
          String.format("Ybc package metadata: %s cannot be empty with ybc enabled", stableYbc));
    }
    if (universe.getUniverseDetails().arch != null) {
      ybcPackage = releaseMetadata.getFilePath(universe.getUniverseDetails().arch);
    } else {
      // Fallback to region in case arch is not present
      ybcPackage = releaseMetadata.getFilePath(taskParams.getRegion());
    }
    if (StringUtils.isBlank(ybcPackage)) {
      throw new RuntimeException("Ybc package cannot be empty with ybc enabled");
    }
    installYbcInputBuilder.setYbcPackage(ybcPackage);
    nodeAgentClient.uploadFile(
        nodeAgent,
        ybcPackage,
        customTmpDirectory + "/" + Paths.get(ybcPackage).getFileName().toString(),
        DEFAULT_CONFIGURE_USER,
        0,
        null);
    installYbcInputBuilder.setRemoteTmp(customTmpDirectory);
    installYbcInputBuilder.setYbHomeDir(provider.getYbHome());
    installYbcInputBuilder.addAllMountPoints(
        getMountPoints(taskParams.deviceInfo, provider.getCloudCode()));
    return installYbcInputBuilder.build();
  }

  public ConfigureNodeExporterInput setUpConfigureNodeExporterBits(
      Universe universe, NodeDetails nodeDetails, boolean tlsEnabled) {
    String ybHome =
        Util.getProviderForNode(nodeDetails, universe.getCluster(nodeDetails.placementUuid))
            .getYbHome();
    ConfigureNodeExporterInput.Builder input =
        ConfigureNodeExporterInput.newBuilder()
            .setYbHomeDir(ybHome)
            .setNodeExporterPort(nodeDetails.nodeExporterPort)
            .setTlsEnabled(tlsEnabled);
    if (tlsEnabled) {
      // cloud.py names the files after the address node-agent connects to, the private IP.
      String certPrefix =
          CertificateHelper.getCertsNodeDir(ybHome) + "/node." + nodeDetails.cloudInfo.private_ip;
      input.setCertFile(certPrefix + ".crt").setKeyFile(certPrefix + ".key");
    }
    return input.build();
  }

  public ConfigureServerInput setUpConfigureServerBits(
      Universe universe,
      NodeDetails nodeDetails,
      NodeTaskParams taskParams,
      NodeAgent nodeAgent,
      @Nullable Boolean configureCgroupOverride) {
    ConfigureServerInput.Builder configureServerInputBuilder = ConfigureServerInput.newBuilder();
    Cluster cluster = universe.getCluster(nodeDetails.placementUuid);
    Provider provider = Util.getProviderForNode(nodeDetails, cluster);
    String customTmpDirectory =
        confGetter.getConfForScope(provider, ProviderConfKeys.remoteTmpDirectory);

    configureServerInputBuilder.setRemoteTmp(customTmpDirectory);
    configureServerInputBuilder.setYbHomeDir(provider.getYbHome());
    configureServerInputBuilder.addAllMountPoints(
        getMountPoints(taskParams.deviceInfo, provider.getCloudCode()));
    if (!nodeDetails.isInPlacement(universe.getUniverseDetails().getPrimaryCluster().uuid)) {
      // For RR we don't setup master
      configureServerInputBuilder.addProcesses("tserver");
    } else {
      // For dedicated nodes, both are set up.
      configureServerInputBuilder.addProcesses("master");
      configureServerInputBuilder.addProcesses("tserver");
    }

    Integer num_cores_to_keep =
        confGetter.getConfForScope(universe, UniverseConfKeys.numCoresToKeep);
    configureServerInputBuilder.setNumCoresToKeep(num_cores_to_keep);
    boolean configureCgroup =
        configureCgroupOverride != null
            ? configureCgroupOverride
            : Util.configureCgroup(cluster.userIntent, provider, false, confGetter);
    configureServerInputBuilder.setConfigureCgroup(configureCgroup);

    // Bake YBA clock-sync runtime config into clock-sync.sh.
    // See NodeManager.getInlineWaitForClockSyncCommandArgs for more details.
    boolean clockSkewWaitEnabled =
        confGetter.getGlobalConf(GlobalConfKeys.acceptableClockSkewWaitEnabled);
    configureServerInputBuilder.setAcceptableClockSkewWaitEnabled(clockSkewWaitEnabled);
    if (clockSkewWaitEnabled) {
      configureServerInputBuilder.setAcceptableClockSkewSec(
          confGetter.getGlobalConf(GlobalConfKeys.waitForClockSyncMaxAcceptableClockSkew).toNanos()
              / Math.pow(10, 9));
      configureServerInputBuilder.setAcceptableClockSkewMaxTries(
          (int) confGetter.getGlobalConf(GlobalConfKeys.waitForClockSyncTimeout).toSeconds());
    }
    NodeDetails node = universe.getNode(taskParams.nodeName);
    if (node != null && cluster != null && provider.getCloudCode().isPublicCloud()) {
      configureServerInputBuilder.setCheckDataVolumes(true);
    }
    return configureServerInputBuilder.build();
  }

  /** The telemetry inputs of the subtasks that configure the collector and the purge script. */
  private record OtelTaskInputs(
      TelemetryConfig telemetryConfig, Map<String, String> gflags, boolean otelCollectorEnabled) {}

  private OtelTaskInputs getOtelTaskInputs(
      Universe universe, Cluster cluster, NodeTaskParams taskParams) {
    if (taskParams instanceof ManageOtelCollector.Params) {
      ManageOtelCollector.Params params = (ManageOtelCollector.Params) taskParams;
      return new OtelTaskInputs(params.telemetryConfig, params.gflags, params.otelCollectorEnabled);
    }
    if (taskParams instanceof AnsibleConfigureServers.Params) {
      AnsibleConfigureServers.Params params = (AnsibleConfigureServers.Params) taskParams;
      Map<String, String> gflags =
          GFlagsUtil.getGFlagsForAZ(
              taskParams.azUuid,
              UniverseTaskBase.ServerType.TSERVER,
              cluster,
              universe.getUniverseDetails().clusters);
      return new OtelTaskInputs(params.telemetryConfig, gflags, params.otelCollectorEnabled);
    }
    // Without the telemetry config, the refresh would turn audit-log retention off.
    throw new IllegalArgumentException(
        "No telemetry inputs in " + taskParams.getClass().getSimpleName());
  }

  /** Builds the input that rewrites zip_purge_yb_logs.sh and its log_cleanup_env. */
  @VisibleForTesting
  RefreshLogPurgeInput setupRefreshLogPurgeBits(
      Universe universe, NodeDetails nodeDetails, NodeTaskParams taskParams) {
    Cluster cluster = universe.getCluster(nodeDetails.placementUuid);
    return setupRefreshLogPurgeBits(
        nodeDetails, cluster, getOtelTaskInputs(universe, cluster, taskParams));
  }

  private RefreshLogPurgeInput setupRefreshLogPurgeBits(
      NodeDetails nodeDetails, Cluster cluster, OtelTaskInputs inputs) {
    Provider provider = Util.getProviderForNode(nodeDetails, cluster);
    TelemetryConfig telemetryConfig = inputs.telemetryConfig();
    AuditLogConfig config = telemetryConfig != null ? telemetryConfig.getAuditLogConfig() : null;
    QueryLogConfig queryLogConfig =
        telemetryConfig != null ? telemetryConfig.getQueryLogConfig() : null;
    RefreshLogPurgeInput.Builder builder = RefreshLogPurgeInput.newBuilder();
    builder.setYbHomeDir(provider.getYbHome());
    // The purge script groups multi-line YSQL audit records with this pattern. Recompute it from
    // current gflags on every run, so a log_line_prefix change reaches the node.
    builder.setYsqlAuditLineStartRegex(
        otelCollectorConfigGenerator.generateAuditLineStartEre(
            GFlagsUtil.getLogLinePrefix(
                queryLogConfig, inputs.gflags().get(GFlagsUtil.YSQL_PG_CONF_CSV))));
    String ycqlAuditLogLevel = "NONE";
    if (config != null && config.getYcqlAuditConfig() != null) {
      YCQLAuditConfig.YCQLAuditLogLevel logLevel =
          config.getYcqlAuditConfig().getLogLevel() != null
              ? config.getYcqlAuditConfig().getLogLevel()
              : YCQLAuditConfig.YCQLAuditLogLevel.ERROR;
      ycqlAuditLogLevel = logLevel.name();
    }
    builder.setYcqlAuditLogLevel(ycqlAuditLogLevel);
    if (config != null) {
      if (config.getYsqlAuditConfig() != null
          && config.getYsqlAuditConfig().getLogRetentionDays() != null
          && config.getYsqlAuditConfig().getLogRetentionDays() > 0) {
        builder.setYsqlAuditLogRetentionDays(config.getYsqlAuditConfig().getLogRetentionDays());
      }
      if (config.getYcqlAuditConfig() != null
          && config.getYcqlAuditConfig().getLogRetentionDays() != null
          && config.getYcqlAuditConfig().getLogRetentionDays() > 0) {
        builder.setYcqlAuditLogRetentionDays(config.getYcqlAuditConfig().getLogRetentionDays());
      }
    }
    return builder.build();
  }

  /** Runs the collector task, if any, then the purge refresh last, so it cannot block a disable. */
  public void runOtelCollectorAndLogPurge(
      NodeAgent nodeAgent, Universe universe, NodeDetails nodeDetails, NodeTaskParams taskParams) {
    Cluster cluster = universe.getCluster(nodeDetails.placementUuid);
    OtelTaskInputs inputs = getOtelTaskInputs(universe, cluster, taskParams);
    if (inputs.otelCollectorEnabled()) {
      nodeAgentClient.runInstallOtelCollector(
          nodeAgent,
          setupInstallOtelCollectorBits(universe, nodeDetails, taskParams, nodeAgent, inputs),
          DEFAULT_CONFIGURE_USER);
    }
    runRefreshLogPurge(nodeAgent, nodeDetails, cluster, inputs);
  }

  /** An agent not on the YBA version may lack RefreshLogPurge, so it refreshes in the install. */
  @VisibleForTesting
  void runRefreshLogPurge(
      NodeAgent nodeAgent, Universe universe, NodeDetails nodeDetails, NodeTaskParams taskParams) {
    Cluster cluster = universe.getCluster(nodeDetails.placementUuid);
    runRefreshLogPurge(
        nodeAgent, nodeDetails, cluster, getOtelTaskInputs(universe, cluster, taskParams));
  }

  private void runRefreshLogPurge(
      NodeAgent nodeAgent, NodeDetails nodeDetails, Cluster cluster, OtelTaskInputs inputs) {
    RefreshLogPurgeInput input = setupRefreshLogPurgeBits(nodeDetails, cluster, inputs);
    if (nodeAgent.isOnYbaVersion()) {
      nodeAgentClient.runRefreshLogPurge(nodeAgent, input, DEFAULT_CONFIGURE_USER);
      return;
    }
    if (inputs.otelCollectorEnabled()) {
      // An agent built before refreshScriptOnly would read that call as a full install.
      log.info("Node agent {} refreshed the purge script in the install", nodeAgent);
      return;
    }
    log.info("Node agent {} is not on the YBA version; refreshing the purge script", nodeAgent);
    nodeAgentClient.runInstallOtelCollector(
        nodeAgent,
        setLogPurgeFields(InstallOtelCollectorInput.newBuilder(), input)
            .setRefreshScriptOnly(true)
            .setYbHomeDir(input.getYbHomeDir())
            .build(),
        DEFAULT_CONFIGURE_USER);
  }

  private static InstallOtelCollectorInput.Builder setLogPurgeFields(
      InstallOtelCollectorInput.Builder builder, RefreshLogPurgeInput input) {
    return builder
        .setYcqlAuditLogLevel(input.getYcqlAuditLogLevel())
        .setYsqlAuditLogRetentionDays(input.getYsqlAuditLogRetentionDays())
        .setYcqlAuditLogRetentionDays(input.getYcqlAuditLogRetentionDays())
        .setYsqlAuditLineStartRegex(input.getYsqlAuditLineStartRegex());
  }

  /** Does not refresh the purge script for a current node agent; see runRefreshLogPurge. */
  public InstallOtelCollectorInput setupInstallOtelCollectorBits(
      Universe universe, NodeDetails nodeDetails, NodeTaskParams taskParams, NodeAgent nodeAgent) {
    Cluster cluster = universe.getCluster(nodeDetails.placementUuid);
    OtelTaskInputs inputs = getOtelTaskInputs(universe, cluster, taskParams);
    if (!inputs.otelCollectorEnabled()) {
      throw new IllegalArgumentException(
          "The collector install needs otelCollectorEnabled; use runOtelCollectorAndLogPurge");
    }
    return setupInstallOtelCollectorBits(universe, nodeDetails, taskParams, nodeAgent, inputs);
  }

  private InstallOtelCollectorInput setupInstallOtelCollectorBits(
      Universe universe,
      NodeDetails nodeDetails,
      NodeTaskParams taskParams,
      NodeAgent nodeAgent,
      OtelTaskInputs inputs) {
    InstallOtelCollectorInput.Builder installOtelCollectorInputBuilder =
        InstallOtelCollectorInput.newBuilder();
    Cluster cluster = universe.getCluster(nodeDetails.placementUuid);
    Provider provider = Util.getProviderForNode(nodeDetails, cluster);
    String customTmpDirectory =
        confGetter.getConfForScope(provider, ProviderConfKeys.remoteTmpDirectory);
    TelemetryConfig telemetryConfig = inputs.telemetryConfig();
    Map<String, String> gflags = inputs.gflags();
    QueryLogConfig queryLogConfig =
        telemetryConfig != null ? telemetryConfig.getQueryLogConfig() : null;
    // The Aeon pipeline alone also needs the collector. With none needed, skip the package so a
    // broken one cannot block the disable. An older agent fails the install before any change;
    // the retry upgrades it first.
    boolean installsConfig = otelCollectorConfigGenerator.needsCollector(universe, telemetryConfig);
    boolean disableCollector =
        taskParams instanceof ManageOtelCollector.Params
            && !installsConfig
            && confGetter.getConfForScope(universe, UniverseConfKeys.otelCollectorFastDisable);
    List<TelemetryProvider> exporters =
        installsConfig ? getVmExporters(telemetryConfig) : List.of();
    if (installsConfig) {
      // Checked before any upload, so a failure leaves nothing on the node.
      Map<String, String> secretEnv = new HashMap<>();
      exporters.forEach(e -> secretEnv.putAll(OtelCollectorConfigGenerator.getCredentialEnv(e)));
      secretEnv.putAll(otelCollectorConfigGenerator.aeonSecretEnv(universe));
      checkNodeAgentReadsSecretEnv(nodeAgent, secretEnv);
      installOtelCollectorInputBuilder.putAllOtelColSecretEnv(secretEnv);
    }

    installOtelCollectorInputBuilder.setRemoteTmp(customTmpDirectory);
    installOtelCollectorInputBuilder.setYbHomeDir(provider.getYbHome());
    // Only an older agent refreshes from these; a current one gets RefreshLogPurge.
    if (!nodeAgent.isOnYbaVersion()) {
      setLogPurgeFields(
          installOtelCollectorInputBuilder, setupRefreshLogPurgeBits(nodeDetails, cluster, inputs));
    }
    installOtelCollectorInputBuilder.setDisableCollector(disableCollector);
    // The kill switch for the root-unit stop. It applies to every call, not only to the disable.
    installOtelCollectorInputBuilder.setStopRootCollector(
        confGetter.getConfForScope(universe, UniverseConfKeys.otelCollectorStopRootUnit));

    // Set memory limit for OTel collector
    int otelColMaxMemory =
        confGetter.getConfForScope(universe, UniverseConfKeys.otelCollectorMaxMemory);
    if (otelColMaxMemory > 0) {
      installOtelCollectorInputBuilder.setOtelColMaxMemory(otelColMaxMemory);
    }

    // The disable mode skips the package: node-agent returns before it reads these bits.
    if (!disableCollector) {
      String otelCollectorPackagePath =
          getThirdpartyPackagePath()
              + "/"
              + getOtelCollectorPackagePath(universe.getUniverseDetails().arch);
      nodeAgentClient.uploadFile(
          nodeAgent,
          otelCollectorPackagePath,
          customTmpDirectory
              + "/"
              + getOtelCollectorPackagePath(universe.getUniverseDetails().arch),
          DEFAULT_CONFIGURE_USER,
          0,
          null);
      installOtelCollectorInputBuilder.setOtelColPackagePath(
          getOtelCollectorPackagePath(universe.getUniverseDetails().arch));
    }
    installOtelCollectorInputBuilder.addAllMountPoints(
        getMountPoints(taskParams.deviceInfo, provider.getCloudCode()));

    if (installsConfig) {
      String otelCollectorConfigFile =
          otelCollectorConfigGenerator
              .generateConfigFile(
                  taskParams,
                  provider,
                  universe.getUniverseDetails().getPrimaryCluster().userIntent,
                  telemetryConfig,
                  GFlagsUtil.getLogLinePrefix(
                      queryLogConfig, gflags.get(GFlagsUtil.YSQL_PG_CONF_CSV)),
                  NodeManager.getOtelColMetricsPort(taskParams),
                  nodeAgent,
                  true /* withAeonPipeline */)
              .toAbsolutePath()
              .toString();
      nodeAgentClient.uploadFile(
          nodeAgent,
          otelCollectorConfigFile,
          customTmpDirectory + "/" + Paths.get(otelCollectorConfigFile).getFileName().toString(),
          DEFAULT_CONFIGURE_USER,
          0,
          null);
      installOtelCollectorInputBuilder.setOtelColConfigFile(
          customTmpDirectory + "/" + Paths.get(otelCollectorConfigFile).getFileName().toString());

      for (TelemetryProvider exporter : exporters) {
        installOtelCollectorInputBuilder =
            setupInstallOtelCollectorBitsEnv(
                installOtelCollectorInputBuilder,
                nodeAgent,
                customTmpDirectory,
                exporter,
                taskParams.getUniverseUUID(),
                taskParams.nodeUuid);
      }
    }

    return installOtelCollectorInputBuilder.build();
  }

  @VisibleForTesting
  List<TelemetryProvider> getVmExporters(TelemetryConfig telemetryConfig) {
    List<TelemetryProvider> exporters = new ArrayList<>();
    for (UUID exporterUUID : OtelCollectorUtil.getVmConfigExporterUuids(telemetryConfig)) {
      exporters.add(telemetryProviderService.getOrBadRequest(exporterUUID));
    }
    return exporters;
  }

  /** An old node-agent would drop otelColSecretEnv but install the config that uses it. */
  @VisibleForTesting
  static void checkNodeAgentReadsSecretEnv(NodeAgent nodeAgent, Map<String, String> secretEnv) {
    if (!secretEnv.isEmpty() && !nodeAgent.isOnYbaVersion()) {
      throw new IllegalStateException(
          String.format(
              "Node agent %s is at version %s, not %s. Retry after its upgrade completes.",
              nodeAgent.getIp(), nodeAgent.getVersion(), Util.getYbaVersion()));
    }
  }

  /**
   * Builds the node-agent input for cross-cloud federated IAM on a node, filling the audience (and,
   * for S3-on-GCP, the role ARN) for the given direction. Only static config is passed; credentials
   * are minted in-process on the node.
   *
   * <p>The direction is decided by the caller rather than derived from the provider type here: an
   * on-prem provider serves both, and only the node's detected physical cloud says which one this
   * node needs.
   */
  public ConfigureCloudFederationInput setupConfigureCloudFederationBits(
      Universe universe,
      NodeDetails nodeDetails,
      NodeTaskParams taskParams,
      @Nullable CloudType sourceCloud,
      @Nullable CrossCloudFederationTarget target,
      NodeAgent nodeAgent) {
    ConfigureCloudFederationInput.Builder builder = ConfigureCloudFederationInput.newBuilder();
    Cluster cluster = universe.getCluster(nodeDetails.placementUuid);
    Provider provider = Util.getProviderForNode(nodeDetails, cluster);
    builder.setYbHomeDir(provider.getYbHome());
    if (provider.getDetails() != null) {
      builder.setIsAirgap(provider.getDetails().airGapInstall);
    }
    builder.setRemoteTmp(confGetter.getConfForScope(provider, ProviderConfKeys.remoteTmpDirectory));

    boolean enabled = true;
    if (taskParams instanceof ManageCloudFederation.Params) {
      enabled = ((ManageCloudFederation.Params) taskParams).enabled;
    }
    builder.setEnabled(enabled);
    if (!enabled) {
      // Teardown removes every federation artifact, so it needs neither cloud nor settings.
      return builder.build();
    }
    if (sourceCloud == null || target == null || target.targetCloud == null) {
      throw new RuntimeException(
          "Source and target cloud are required to configure cross-cloud federation");
    }
    if (!CrossCloudFederationDirections.isSupported(sourceCloud, target.targetCloud)) {
      throw new RuntimeException(
          String.format(
              "Cross-cloud federation from %s to %s is not supported",
              sourceCloud, target.targetCloud));
    }
    builder.setSourceCloud(toProto(sourceCloud));
    builder.setTargetCloud(toProto(target.targetCloud));
    if (sourceCloud == CloudType.oci) {
      builder.setOciSource(ociSource(provider));
    }

    // Provider-audience mode: YBA passes only static config, never a minted credential. Reaching
    // GCS renders the external_account JSON from the audience; reaching S3 renders the
    // AssumeRoleWithWebIdentity credential_process from role ARN + audience.
    switch (target.targetCloud) {
      case gcp:
        if (StringUtils.isBlank(target.audience)) {
          throw new RuntimeException("GCP workload-identity audience is required to reach GCS");
        }
        builder.setGcs(GcsConfig.newBuilder().setAudience(target.audience).build());
        break;
      case aws:
        if (StringUtils.isBlank(target.roleArn) || StringUtils.isBlank(target.audience)) {
          throw new RuntimeException("AWS role ARN and audience are required to reach S3");
        }
        builder.setS3(
            S3Config.newBuilder()
                .setRoleArn(target.roleArn)
                .setAudience(target.audience)
                .setProfileName(YB_CROSS_CLOUD_FEDERATION_AWS_PROFILE)
                .build());
        break;
      default:
        throw new RuntimeException(
            "Cross-cloud federation does not support storage cloud " + target.targetCloud);
    }
    return builder.build();
  }

  /** The identity domain where a node on OCI exchanges its instance principal for a JWT. */
  @VisibleForTesting
  static OciSourceConfig ociSource(Provider provider) {
    String identityDomainUrl = CloudInfoInterface.getOciIdentityDomainUrl(provider);
    if (identityDomainUrl == null) {
      throw new RuntimeException(
          "An OCI identity domain URL must be set on the provider to configure federated IAM on a"
              + " node running on OCI");
    }
    return OciSourceConfig.newBuilder().setIdentityDomainUrl(identityDomainUrl).build();
  }

  private static ConfigureCloudFederationInput.CloudProvider toProto(CloudType cloud) {
    switch (cloud) {
      case aws:
        return ConfigureCloudFederationInput.CloudProvider.AWS;
      case gcp:
        return ConfigureCloudFederationInput.CloudProvider.GCP;
      case oci:
        return ConfigureCloudFederationInput.CloudProvider.OCI;
      default:
        throw new RuntimeException("Cross-cloud federation does not support cloud " + cloud);
    }
  }

  private InstallOtelCollectorInput.Builder setupInstallOtelCollectorBitsEnv(
      InstallOtelCollectorInput.Builder installOtelCollectorInputBuilder,
      NodeAgent nodeAgent,
      String customTmpDirectory,
      TelemetryProvider telemetryProvider,
      UUID universeUUID,
      UUID nodeUUID) {
    UUID exporterUUID = telemetryProvider.getUuid();
    Pair<String, String> awsKeys = OtelCollectorConfigGenerator.getAwsKeys(telemetryProvider);
    if (awsKeys != null) {
      log.info("Setting AWS credentials in builder for exporter UUID: {}", exporterUUID);
      setAwsCredentialsInBuilder(
          awsKeys.getFirst(), awsKeys.getSecond(), installOtelCollectorInputBuilder);
    }
    switch (telemetryProvider.getConfig().getType()) {
      case GCP_CLOUD_MONITORING -> {
        log.info("Setting GCP credentials in builder for exporter UUID: {}", exporterUUID);
        GCPCloudMonitoringConfig gcpCloudMonitoringConfig =
            (GCPCloudMonitoringConfig) telemetryProvider.getConfig();
        if (gcpCloudMonitoringConfig.getGcmCredentials() != null) {
          Path path =
              fileHelperService.createTempFile(
                  "otel_collector_gcp_creds_" + universeUUID + "_" + nodeUUID, ".json");
          String filePath = path.toAbsolutePath().toString();
          FileUtils.writeJsonFile(filePath, gcpCloudMonitoringConfig.getGcmCredentials());
          nodeAgentClient.uploadFile(
              nodeAgent,
              filePath,
              customTmpDirectory + "/" + Paths.get(filePath).getFileName().toString(),
              DEFAULT_CONFIGURE_USER,
              0,
              null);
          installOtelCollectorInputBuilder.setOtelColGcpCredsFile(
              customTmpDirectory + "/" + Paths.get(filePath).getFileName().toString());
        }
      }
    }

    return installOtelCollectorInputBuilder;
  }

  public ServerControlInput setupServerControlBits(
      Universe universe, NodeDetails nodeDetails, NodeTaskParams nodeTaskParams) {
    AnsibleClusterServerCtl.Params taskParams = null;
    if (nodeTaskParams instanceof AnsibleClusterServerCtl.Params) {
      taskParams = (AnsibleClusterServerCtl.Params) nodeTaskParams;
    } else {
      throw new RuntimeException(
          "Expected AnsibleClusterServerCtl.Params for setupServerControlBits, but found "
              + nodeTaskParams.getClass());
    }
    String serverName = "yb-" + taskParams.process;
    String serverHome =
        Paths.get(nodeUniverseManager.getYbHomeDir(nodeDetails, universe), taskParams.process)
            .toString();
    ServerControlType controlType =
        taskParams.command.equals("start") ? ServerControlType.START : ServerControlType.STOP;
    ServerControlInput.Builder serverControlInputBuilder =
        ServerControlInput.newBuilder()
            .setControlType(controlType)
            .setServerName(serverName)
            .setServerHome(serverHome)
            .setDeconfigure(taskParams.deconfigure);
    // Mount paths / volume count are only needed for cloud START so the node can
    // wait on attached data volumes. On-prem paths are plain directories.
    if (taskParams.shouldCheckVolumeAttached()) {
      NodeDetails node = universe.getNode(taskParams.nodeName);
      if (node != null) {
        DeviceInfo deviceInfo = null;
        UniverseDefinitionTaskParams.Cluster cluster =
            Objects.requireNonNull(universe.getCluster(node.placementUuid));
        CloudType cloudType = Util.getProviderForNode(nodeDetails, cluster).getCloudCode();

        UserIntent userIntent = taskParams.userIntent;
        if (userIntent == null) {
          log.debug("Picking user intent from database");
          userIntent = cluster.userIntent;
        }
        if (cloudType != CloudType.onprem
            && (deviceInfo = userIntent.evaluateDeviceInfoForNode(node)) != null) {
          serverControlInputBuilder.addAllMountPoints(getMountPoints(deviceInfo, cloudType));
          serverControlInputBuilder.setCheckDataVolumes(true);
        }
      }
    }
    return serverControlInputBuilder.build();
  }

  public void runServerGFlagsWithNodeAgent(
      NodeAgent nodeAgent, Universe universe, NodeDetails nodeDetails, NodeTaskParams taskParams) {
    String processType = taskParams.getProperty("processType");
    if (!processType.equals(ServerType.CONTROLLER.toString())
        && !processType.equals(ServerType.MASTER.toString())
        && !processType.equals(ServerType.TSERVER.toString())) {
      throw new RuntimeException("Invalid processType: " + processType);
    }
    runServerGFlagsWithNodeAgent(nodeAgent, universe, nodeDetails, processType, taskParams);
  }

  public void runServerGFlagsWithNodeAgent(
      NodeAgent nodeAgent,
      Universe universe,
      NodeDetails nodeDetails,
      String processType,
      NodeTaskParams nodeTaskParams) {
    String serverName = processType.toLowerCase();
    String serverHome =
        Paths.get(nodeUniverseManager.getYbHomeDir(nodeDetails, universe), serverName).toString();
    boolean useHostname =
        universe.getUniverseDetails().getPrimaryCluster().userIntent.useHostname
            || !Util.isIpAddress(nodeDetails.cloudInfo.private_ip);
    AnsibleConfigureServers.Params taskParams = null;
    if (nodeTaskParams instanceof AnsibleConfigureServers.Params) {
      taskParams = (AnsibleConfigureServers.Params) nodeTaskParams;
    } else {
      throw new RuntimeException(
          "Expected AnsibleConfigureServers.Params, but found " + nodeTaskParams.getClass());
    }
    String taskSubType = taskParams.getProperty("taskSubType");
    UserIntent userIntent = nodeManager.getUserIntentFromParams(universe, taskParams);
    ServerGFlagsInput.Builder builder =
        ServerGFlagsInput.newBuilder().setServerHome(serverHome).setServerName(serverName);

    Map<String, String> gflags = new HashMap<>();
    if (processType.equals(ServerType.CONTROLLER.toString())) {
      // TODO Is the check taskParam.isEnableYbc() required here?
      gflags.putAll(
          GFlagsUtil.getYbcFlags(
              universe, taskParams, confGetter, appConfig, taskParams.ybcGflags));
    } else if (processType.equals(ServerType.MASTER.toString())
        || processType.equals(ServerType.TSERVER.toString())) {
      gflags.putAll(
          GFlagsUtil.getAllDefaultGFlags(
              taskParams, universe, userIntent, useHostname, confGetter));
      // Override for existing keys as this has higher precedence.
      gflags.putAll(taskParams.gflags);
      nodeManager.processGFlags(appConfig, universe, nodeDetails, taskParams, gflags, useHostname);
      if (!appConfig.getBoolean("yb.cloud.enabled")) {
        if (gflags.containsKey(GFlagsUtil.YSQL_HBA_CONF_CSV)) {
          String hbaConfValue = gflags.get(GFlagsUtil.YSQL_HBA_CONF_CSV);
          if (hbaConfValue.contains(GFlagsUtil.JWT_AUTH)) {
            Path tmpDirectoryPath =
                FileUtils.getOrCreateTmpDirectory(
                    confGetter.getGlobalConf(GlobalConfKeys.ybTmpDirectoryPath));
            Path localGflagDirPath = tmpDirectoryPath.resolve(nodeDetails.getNodeUuid().toString());
            // Validate directory exists
            if (Files.isDirectory(localGflagDirPath)) {
              String remoteGFlagPath =
                  GFlagsUtil.getRemoteGFlagFilesPath(
                      Util.getProviderForNode(nodeDetails, universe));

              // Ensure remote directory exists
              try {
                // Delete the directory in case it exists.
                nodeAgentClient.executeCommand(
                    nodeAgent,
                    Arrays.asList("rm", "-rf", remoteGFlagPath),
                    ShellProcessContext.DEFAULT,
                    true);
                // Create the gflags_dir.
                nodeAgentClient.executeCommand(
                    nodeAgent,
                    Arrays.asList(
                        "umask", "022", "&&", "mkdir", "-m", "755", "-p", remoteGFlagPath),
                    ShellProcessContext.DEFAULT,
                    true);
                log.info("Ensured remote directory exists: {}", remoteGFlagPath);
              } catch (Exception e) {
                throw new RuntimeException(
                    "Failed to create remote directory: " + remoteGFlagPath, e);
              }

              // Upload all regular files
              try (Stream<Path> paths = Files.list(localGflagDirPath)) {
                paths
                    .filter(Files::isRegularFile)
                    .forEach(
                        filePath -> {
                          String remoteFilePath = remoteGFlagPath + filePath.getFileName();
                          try {
                            nodeAgentClient.uploadFile(
                                nodeAgent,
                                filePath.toString(),
                                remoteFilePath,
                                DEFAULT_CONFIGURE_USER,
                                0,
                                null);
                            log.info(
                                "Uploaded file {} to {}", filePath.getFileName(), remoteFilePath);
                          } catch (Exception e) {
                            throw new RuntimeException("Failed to upload file: " + filePath, e);
                          }
                        });
              } catch (IOException e) {
                throw new RuntimeException(
                    "Failed to list local GFlag directory: " + localGflagDirPath, e);
              }
            } else {
              log.warn(
                  "GFlag directory {} does not exist or is not a directory", localGflagDirPath);
            }
          }
        }
      }
      if (taskParams.resetMasterState) {
        builder.setResetMasterState(true);
      }
    }
    gflags = populateTLSRotateFlags(universe, taskParams, taskSubType, gflags);
    ServerGFlagsInput input = builder.putAllGflags(gflags).build();
    JsonNode redactedParams =
        RedactingService.filterSecretFields(
            Json.toJson(input.getGflagsMap()), RedactionTarget.LOGS);
    log.debug("Setting gflags using node agent: {}", redactedParams);
    nodeAgentClient.runServerGFlags(nodeAgent, input, DEFAULT_CONFIGURE_USER);
  }

  public SetupCGroupInput setupSetupCGroupBits(
      Universe universe, NodeDetails nodeDetails, NodeTaskParams taskParams, NodeAgent nodeAgent) {
    SetupCGroupInput.Builder setupSetupCGroupBuilder = SetupCGroupInput.newBuilder();
    Provider provider = Util.getProviderForNode(nodeDetails, universe);

    setupSetupCGroupBuilder.setYbHomeDir(provider.getYbHome());
    if (taskParams instanceof AnsibleConfigureServers.Params) {
      AnsibleConfigureServers.Params params = (AnsibleConfigureServers.Params) taskParams;
      setupSetupCGroupBuilder.setPgMaxMemMb(params.cgroupSize);
    } else if (taskParams instanceof ChangeInstanceType.Params) {
      ChangeInstanceType.Params params = (ChangeInstanceType.Params) taskParams;
      setupSetupCGroupBuilder.setPgMaxMemMb(params.cgroupSize);
    }

    return setupSetupCGroupBuilder.build();
  }
}
