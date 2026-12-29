// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks.subtasks;

import com.fasterxml.jackson.annotation.JsonIgnore;
import com.fasterxml.jackson.annotation.JsonProperty;
import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.commissioner.Common;
import com.yugabyte.yw.commissioner.tasks.params.NodeTaskParams;
import com.yugabyte.yw.commissioner.tasks.payload.NodeAgentRpcPayload;
import com.yugabyte.yw.common.NodeAgentClient;
import com.yugabyte.yw.common.NodeManager.NodeCommandType;
import com.yugabyte.yw.common.NodeUniverseContext;
import com.yugabyte.yw.common.ShellProcessContext;
import com.yugabyte.yw.common.ShellResponse;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.export.TelemetryConfig;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.models.NodeAgent;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.exporters.audit.AuditLogConfig;
import com.yugabyte.yw.models.helpers.exporters.metrics.MetricsExportConfig;
import com.yugabyte.yw.models.helpers.exporters.query.QueryLogConfig;
import com.yugabyte.yw.models.helpers.exporters.server.MasterLogConfig;
import java.util.Arrays;
import java.util.Map;
import java.util.concurrent.CancellationException;
import javax.inject.Inject;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.lang3.exception.ExceptionUtils;

@Slf4j
public class ManageOtelCollector extends NodeTaskBase {

  // Version of the YugabyteDB unified otel collector build consumed from ybm-package-store. This
  // feeds the artifact filename built in NodeAgentRpcPayload#getOtelCollectorPackagePath, so it
  // must stay in step with the URLs in support/thirdparty-dependencies.txt and with the otelcol
  // version in node-agent/resources/ynp/manifest.yml.
  //
  // The -fips suffix selects the build made with GOFIPS140=v1.0.0, the FIPS 140-3 validated Go
  // Cryptographic Module (CMVP certificate #5247), which also defaults the binary to
  // GODEBUG=fips140=on. It is a separate artifact from the bare 0.165.1-1 rather than a
  // replacement, published from the same collector manifest by the unified-otelcol workflow in
  // yugabyte-cloud, so the suffix is part of the version string and not a build flag here.
  // The number after the dash is the YB rebuild count; published artifacts are immutable, so any
  // rebuild bumps it. 0.165.1-1 carries brotli v1.2.7 (CVE-2026-111497) and Prometheus 0.315.1.
  public static String OtelCollectorVersion = "0.165.1-1-fips";
  public static String OtelCollectorPlatform = "linux";

  private final NodeAgentRpcPayload nodeAgentRpcPayload;
  private ShellProcessContext shellContext =
      ShellProcessContext.builder().logCmdOutput(true).build();

  @Inject
  protected ManageOtelCollector(
      BaseTaskDependencies baseTaskDependencies, NodeAgentRpcPayload nodeAgentRpcPayload) {
    super(baseTaskDependencies);
    this.nodeAgentRpcPayload = nodeAgentRpcPayload;
  }

  public static class Params extends NodeTaskParams {
    public boolean installOtelCollector;
    // Single carrier for all telemetry export sections (audit/query/metrics/master). A new log
    // export type rides inside this object, so this Params (and the otel plumbing) needs no change.
    public TelemetryConfig telemetryConfig;
    public Map<String, String> gflags;
    public boolean useSudo = false;
    // Log instead of failing the task. Failover and sync only: can leave the collector stopped.
    public boolean ignoreErrors = false;
    // Node agent tears down a collector that fails to start on this node. Set only when no
    // export config is saved; other nodes of a failed task need the empty-config disable.
    public boolean undoOnStartFailure = false;

    @JsonIgnore
    public AuditLogConfig getAuditLogConfig() {
      return telemetryConfig != null ? telemetryConfig.getAuditLogConfig() : null;
    }

    @JsonIgnore
    public QueryLogConfig getQueryLogConfig() {
      return telemetryConfig != null ? telemetryConfig.getQueryLogConfig() : null;
    }

    @JsonIgnore
    public MetricsExportConfig getMetricsExportConfig() {
      return telemetryConfig != null ? telemetryConfig.getMetricsExportConfig() : null;
    }

    @JsonIgnore
    public MasterLogConfig getMasterLogConfig() {
      return telemetryConfig != null ? telemetryConfig.getMasterLogConfig() : null;
    }

    // Backward-compat: task_info rows created before the telemetryConfig migration stored these as
    // separate top-level fields. Fold them into telemetryConfig on deserialize (write-only) so a
    // pre-upgrade task retried after upgrade still carries its telemetry config. (master logs
    // post-date the migration, so old rows never have it.)
    private TelemetryConfig ensureTelemetryConfig() {
      if (telemetryConfig == null) {
        telemetryConfig = new TelemetryConfig();
      }
      return telemetryConfig;
    }

    @JsonProperty("auditLogConfig")
    public void setLegacyAuditLogConfig(AuditLogConfig auditLogConfig) {
      ensureTelemetryConfig().setAuditLogConfig(auditLogConfig);
    }

    @JsonProperty("queryLogConfig")
    public void setLegacyQueryLogConfig(QueryLogConfig queryLogConfig) {
      ensureTelemetryConfig().setQueryLogConfig(queryLogConfig);
    }

    @JsonProperty("metricsExportConfig")
    public void setLegacyMetricsExportConfig(MetricsExportConfig metricsExportConfig) {
      ensureTelemetryConfig().setMetricsExportConfig(metricsExportConfig);
    }
  }

  @Override
  protected Params taskParams() {
    return (Params) taskParams;
  }

  @Override
  public void run() {
    try {
      manageOtelCollector();
    } catch (RuntimeException e) {
      // Never swallow an abort, even a wrapped one.
      if (!taskParams().ignoreErrors
          || ExceptionUtils.indexOfType(e, CancellationException.class) >= 0
          || ExceptionUtils.indexOfType(e, InterruptedException.class) >= 0) {
        throw e;
      }
      log.warn(
          "Ignoring failure to manage the OpenTelemetry collector on {}", taskParams().nodeName, e);
    }
  }

  private void manageOtelCollector() {
    Universe universe = Universe.getOrBadRequest(taskParams().getUniverseUUID());
    NodeDetails node = universe.getNodeOrBadRequest(taskParams().nodeName);
    Cluster nodeCluster = universe.getCluster(node.placementUuid);
    Common.CloudType providerType = nodeCluster.getProviderCloudType(node);
    taskParams().useSudo =
        taskParams().installOtelCollector && isYbServerServiceSystemLevel(universe, node);

    log.info(
        "Managing OpenTelemetry collector on instance {} with useSudo set to {}",
        taskParams().nodeName,
        taskParams().useSudo);
    boolean isNodeAgentSupported = NodeAgentClient.isCloudTypeSupported(providerType);
    if (isNodeAgentSupported) {
      NodeAgent nodeAgent = nodeAgentClient.getAndUpgradeOrThrow(node.cloudInfo.private_ip);
      log.info("Configuring otel-collector using node-agent");
      // Always invoke the InstallOtelCollector RPC so that audit-log setting
      // changes always reach the node - specifically the on-node
      // zip_purge_yb_logs.sh script and its otel-collector/log_cleanup_env
      // sidecar. When otel-collector isn't being (re)installed the payload
      // builder switches to a refresh-only mode that skips the heavy install
      // steps (see NodeAgentRpcPayload.setupInstallOtelCollectorBits).
      nodeAgentClient.runInstallOtelCollector(
          nodeAgent,
          nodeAgentRpcPayload.setupInstallOtelCollectorBits(
              universe, node, taskParams(), nodeAgent),
          NodeAgentRpcPayload.DEFAULT_CONFIGURE_USER);
    } else {
      log.info("Configuring otel-collector using legacy mode without node-agent");
      getNodeManager()
          .nodeCommand(NodeCommandType.Manage_Otel_Collector, taskParams())
          .processErrors();
    }
  }

  private boolean isYbServerServiceSystemLevel(Universe universe, NodeDetails node) {
    Provider provider = Util.getProviderForNode(node, universe);
    String ybHomeDir = provider.getYbHome();
    // Probe the systemd unit for the YB process this node actually runs: yb-tserver when the node
    // has a tserver (co-located or dedicated tserver), otherwise yb-master (a dedicated master
    // node has no yb-tserver.service, so checking for it would always look "system-level").
    String serviceName = node.isTserver ? "yb-tserver.service" : "yb-master.service";
    log.debug("Using ybHomeDir {} to check for the {} unit file", ybHomeDir, serviceName);
    String serviceFilePath = String.format("%s/.config/systemd/user/%s", ybHomeDir, serviceName);
    // Build a command that always exits 0 upon successful execution and prints either
    // present or absent.
    String checkCmd =
        String.format("if [ -f \"%s\" ]; then echo present; else echo absent; fi", serviceFilePath);
    ShellResponse result =
        nodeUniverseManager.runCommand(
            NodeUniverseContext.of(universe, node, shellContext),
            Arrays.asList("bash", "-c", checkCmd));
    // result.isSuccess() means the command executed, not the file exists.
    if (!result.isSuccess()) {
      throw new RuntimeException(
          String.format(
              "Failed to check for service file %s. Error: %s",
              serviceFilePath, result.getMessage()));
    }
    String output = result.getMessage() == null ? "" : result.getMessage().trim();
    return "absent".equalsIgnoreCase(output);
  }
}
