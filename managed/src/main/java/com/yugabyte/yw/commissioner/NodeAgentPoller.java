// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner;

import static com.google.common.base.Preconditions.checkState;

import com.google.common.annotations.VisibleForTesting;
import com.google.common.base.Stopwatch;
import com.google.common.collect.ImmutableList;
import com.google.common.util.concurrent.ThreadFactoryBuilder;
import com.yugabyte.yw.common.NodeAgentClient;
import com.yugabyte.yw.common.NodeAgentClient.NodeAgentUpgradeParam;
import com.yugabyte.yw.common.NodeAgentManager;
import com.yugabyte.yw.common.NodeAgentManager.CopyType;
import com.yugabyte.yw.common.NodeAgentManager.InstallerFiles;
import com.yugabyte.yw.common.PlatformExecutorFactory;
import com.yugabyte.yw.common.PlatformScheduler;
import com.yugabyte.yw.common.ShellProcessContext;
import com.yugabyte.yw.common.ShellResponse;
import com.yugabyte.yw.common.SwamperHelper;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.ha.PlatformReplicationManager;
import com.yugabyte.yw.controllers.handlers.NodeAgentHandler;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.HighAvailabilityConfig;
import com.yugabyte.yw.models.NodeAgent;
import com.yugabyte.yw.models.NodeAgent.DeployContext;
import com.yugabyte.yw.models.NodeAgent.DeployType;
import com.yugabyte.yw.models.NodeAgent.State;
import com.yugabyte.yw.models.NodeInstance;
import com.yugabyte.yw.models.helpers.KnownAlertLabels;
import com.yugabyte.yw.nodeagent.PingResponse;
import com.yugabyte.yw.nodeagent.ServerInfo;
import io.prometheus.metrics.core.metrics.Gauge;
import io.prometheus.metrics.model.registry.PrometheusRegistry;
import java.time.Duration;
import java.time.Instant;
import java.time.ZoneId;
import java.time.temporal.ChronoUnit;
import java.util.HashMap;
import java.util.HashSet;
import java.util.Iterator;
import java.util.List;
import java.util.Map;
import java.util.Map.Entry;
import java.util.Set;
import java.util.UUID;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Future;
import java.util.concurrent.RejectedExecutionException;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicReference;
import java.util.function.Function;
import java.util.stream.Collectors;
import javax.inject.Inject;
import javax.inject.Singleton;
import lombok.Builder;
import lombok.Getter;
import lombok.NonNull;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.lang3.StringUtils;

@Slf4j
@Singleton
public class NodeAgentPoller {
  public static final String RETENTION_DURATION_PROPERTY = "yb.node_agent.retention_duration";
  private static final Duration POLLER_INITIAL_DELAY = Duration.ofMinutes(2);
  private static final String LIVE_POLLER_POOL_NAME = "node_agent.live_node_poller";
  private static final String DEAD_POLLER_POOL_NAME = "node_agent.dead_node_poller";
  private static final String UPGRADER_POOL_NAME = "node_agent.upgrader";
  private static final int MAX_FAILED_CONN_COUNT = 10;
  private static final String NODE_AGENT_SERVICE = "yb-node-agent.service";
  private static final Duration DUPLICATE_UNIT_CHECK_TIMEOUT = Duration.ofSeconds(30);

  private static final String NODE_AGENT_VERSION_MISMATCH_NAME = "ybp_nodeagent_version_mismatch";
  private static final Gauge NODE_AGENT_VERSION_MISMATCH_GAUGE =
      Gauge.builder()
          .name(NODE_AGENT_VERSION_MISMATCH_NAME)
          .help("Has Node Agent version mismatched")
          .labelNames(
              KnownAlertLabels.CUSTOMER_UUID.labelName(),
              KnownAlertLabels.NODE_AGENT_UUID.labelName(),
              KnownAlertLabels.NODE_ADDRESS.labelName())
          .register(PrometheusRegistry.defaultRegistry);

  private static final String NODE_AGENT_SERVER_CERT_EXPIRING_NAME =
      "ybp_nodeagent_server_cert_expiring";
  private static final Gauge NODE_AGENT_SERVER_CERT_EXPIRING_GAUGE =
      Gauge.builder()
          .name(NODE_AGENT_SERVER_CERT_EXPIRING_NAME)
          .help("Node Agent server cert expiry time in unix seconds (0 if unknown)")
          .labelNames(
              KnownAlertLabels.CUSTOMER_UUID.labelName(),
              KnownAlertLabels.NODE_AGENT_UUID.labelName(),
              KnownAlertLabels.NODE_ADDRESS.labelName())
          .register(PrometheusRegistry.defaultRegistry);

  private static final String NODE_AGENT_ROOT_NODE_EXPORTER_NAME =
      "ybp_nodeagent_root_node_exporter";
  private static final Gauge NODE_AGENT_ROOT_NODE_EXPORTER_GAUGE =
      Gauge.builder()
          .name(NODE_AGENT_ROOT_NODE_EXPORTER_NAME)
          .help("Does the node run node_exporter from the root-level systemd unit")
          .labelNames(
              KnownAlertLabels.CUSTOMER_UUID.labelName(),
              KnownAlertLabels.NODE_AGENT_UUID.labelName(),
              KnownAlertLabels.NODE_ADDRESS.labelName(),
              KnownAlertLabels.NODE_NAME.labelName())
          .register(PrometheusRegistry.defaultRegistry);

  private static final String NODE_AGENT_CONNECTION_NAME = "ybp_nodeagent_connection";
  private static final Gauge NODE_AGENT_CONNECTION_GAUGE =
      Gauge.builder()
          .name(NODE_AGENT_CONNECTION_NAME)
          .help("Is Node Agent connection successful")
          .labelNames(
              KnownAlertLabels.CUSTOMER_UUID.labelName(),
              KnownAlertLabels.NODE_AGENT_UUID.labelName(),
              KnownAlertLabels.NODE_ADDRESS.labelName())
          .register(PrometheusRegistry.defaultRegistry);

  private final RuntimeConfGetter confGetter;
  private final PlatformExecutorFactory platformExecutorFactory;
  private final PlatformScheduler platformScheduler;
  private final NodeAgentClient nodeAgentClient;
  private final NodeAgentManager nodeAgentManager;
  private final SwamperHelper swamperHelper;
  private final com.google.inject.Provider<PlatformReplicationManager> replicationManagerProvider;

  private final Map<UUID, PollerTask> pollerTasks = new ConcurrentHashMap<>();

  // Poller with more threads allowing less queuing.
  private ExecutorService livePollerExecutor;
  // Poller with less threads allowing more queuing.
  private ExecutorService deadPollerExecutor;
  // Upgrade pool to not starve poller pools.
  private ExecutorService upgradeExecutor;

  @Inject
  public NodeAgentPoller(
      RuntimeConfGetter confGetter,
      PlatformExecutorFactory platformExecutorFactory,
      PlatformScheduler platformScheduler,
      NodeAgentManager nodeAgentManager,
      NodeAgentClient nodeAgentClient,
      SwamperHelper swamperHelper,
      com.google.inject.Provider<PlatformReplicationManager> replicationManagerProvider) {
    this.confGetter = confGetter;
    this.platformExecutorFactory = platformExecutorFactory;
    this.platformScheduler = platformScheduler;
    this.nodeAgentManager = nodeAgentManager;
    this.nodeAgentClient = nodeAgentClient;
    this.swamperHelper = swamperHelper;
    this.replicationManagerProvider = replicationManagerProvider;
  }

  enum PollerTaskState {
    IDLE,
    SCHEDULED,
    RUNNING,
  }

  @Builder
  @Getter
  static class PollerTaskParam {
    @NonNull private UUID nodeAgentUuid;
    @NonNull private Duration lifetime;
  }

  // PollerTask is created for each node agent.
  @VisibleForTesting
  class PollerTask implements Runnable {
    private final PollerTaskParam param;
    private final AtomicReference<PollerTaskState> stateRef = new AtomicReference<>();
    private final AtomicBoolean isUpgrading = new AtomicBoolean();
    private volatile int lastFailedCount;
    // Future for the upgrade task.
    private volatile Future<?> future;
    // Prometheus swamper target file status.
    private boolean isTargetFileWritten = false;

    private PollerTask(PollerTaskParam param) {
      this.param = param;
      this.stateRef.set(PollerTaskState.IDLE);
    }

    PollerTaskParam getParam() {
      return param;
    }

    @VisibleForTesting
    void setState(PollerTaskState state) {
      stateRef.set(state);
    }

    private void schedule(ExecutorService pollerExecutor) {
      if (stateRef.compareAndSet(PollerTaskState.IDLE, PollerTaskState.SCHEDULED)) {
        try {
          pollerExecutor.submit(this);
        } catch (RejectedExecutionException e) {
          stateRef.set(PollerTaskState.IDLE);
          log.warn(
              "Failed to schedule poller task for {} - {}. Will be retried later",
              param.getNodeAgentUuid(),
              e.getMessage());
        }
      }
    }

    private boolean isSchedulable() {
      return stateRef.get() == PollerTaskState.IDLE;
    }

    private boolean isNodeAgentAlive() {
      return lastFailedCount < MAX_FAILED_CONN_COUNT;
    }

    @VisibleForTesting
    synchronized void waitForUpgrade() {
      while (isUpgrading.get()) {
        try {
          log.info("Waiting for ongoing upgrade on node agent {}", param.getNodeAgentUuid());
          wait();
        } catch (InterruptedException e) {
          throw new RuntimeException(e);
        }
      }
    }

    private synchronized void cancelUpgrade() {
      if (isUpgrading.get()) {
        Future<?> f = future;
        if (f != null) {
          f.cancel(true);
        }
        notifyAfterUpgrade();
      }
    }

    private synchronized void notifyAfterUpgrade() {
      isUpgrading.set(false);
      future = null;
      notifyAll();
    }

    @Override
    public void run() {
      if (stateRef.compareAndSet(PollerTaskState.SCHEDULED, PollerTaskState.RUNNING)) {
        try {
          NodeAgent.maybeGet(param.getNodeAgentUuid()).ifPresent(n -> poll(n));
        } catch (Throwable t) {
          log.error(
              "Error in polling for node {} - {}", param.getNodeAgentUuid(), t.getMessage(), t);
          if (t instanceof Error) {
            throw (Error) t;
          }
        } finally {
          stateRef.set(PollerTaskState.IDLE);
        }
      }
    }

    private ServerInfo waitForServerRestart(NodeAgent nodeAgent) {
      Stopwatch watch = Stopwatch.createStarted();
      while (true) {
        PingResponse pingResponse =
            nodeAgentClient.waitForServerReady(nodeAgent, Duration.ofMinutes(2));
        ServerInfo serverInfo = pingResponse.getServerInfo();
        if (serverInfo.getRestartNeeded()) {
          long elapsedMillis = watch.elapsed().toMillis();
          Duration waitTime =
              confGetter.getGlobalConf(GlobalConfKeys.nodeAgentUpgradeRestartWaitTime);
          if (elapsedMillis > waitTime.toMillis()) {
            log.warn(
                "Node agent {} has not restarted after waiting for {}ms", nodeAgent, elapsedMillis);
            return serverInfo;
          }
          try {
            Thread.sleep(300);
          } catch (InterruptedException e) {
            log.warn(
                "Interrupted while waiting for node agent {} to restart - {}",
                nodeAgent,
                e.getMessage());
            Thread.currentThread().interrupt();
          }
        } else {
          log.info("Restarted node agent {}", nodeAgent);
          return serverInfo;
        }
      }
    }

    private void poll(NodeAgent nodeAgent) {
      if (!isTargetFileWritten) {
        // This method checks if the file already exists to ignore writing again.
        swamperHelper.writeNodeAgentTargetJson(nodeAgent);
        isTargetFileWritten = true;
      }
      PingResponse response;
      try {
        response = nodeAgentClient.waitForServerReady(nodeAgent, Duration.ofSeconds(2));
        publishMetric(nodeAgent, NODE_AGENT_CONNECTION_GAUGE, 1);
      } catch (RuntimeException e) {
        if (lastFailedCount < MAX_FAILED_CONN_COUNT) {
          lastFailedCount++;
        }
        if (lastFailedCount % 10 == 0) {
          log.warn(
              "Node agent {} has not been responding for count {}- {}",
              nodeAgent,
              lastFailedCount,
              e.getMessage());
        }
        publishMetric(nodeAgent, NODE_AGENT_CONNECTION_GAUGE, 0);
        Instant expiryDate =
            Instant.now().minus(param.getLifetime().toMinutes(), ChronoUnit.MINUTES);
        if (expiryDate.isAfter(nodeAgent.getUpdatedAt().toInstant())) {
          Customer customer = Customer.getOrBadRequest(nodeAgent.getCustomerUuid());
          Set<String> nodeIps =
              NodeInstance.listByCustomer(customer.getUuid()).stream()
                  .map(node -> node.getDetails().ip)
                  .collect(Collectors.toSet());
          customer.getUniverses().stream()
              .flatMap(u -> u.getNodes().stream())
              .filter(
                  n ->
                      n.cloudInfo != null
                          && n.cloudInfo.private_ip != null
                          && !nodeIps.contains(n.cloudInfo.private_ip))
              .map(n -> n.cloudInfo.private_ip)
              .forEach(nodeIps::add);
          if (!nodeIps.contains(nodeAgent.getIp())) {
            log.info(
                "Purging node agent {} because connection failed. Error: {}",
                nodeAgent,
                e.getMessage());
            // Purge the node agent record and its certs.
            nodeAgentManager.purge(nodeAgent);
          }
        }
        return;
      }
      nodeAgent.heartbeat();
      // Named after the node, so the alerts can list node names like other node alerts.
      NODE_AGENT_ROOT_NODE_EXPORTER_GAUGE
          .labelValues(
              nodeAgent.getCustomerUuid().toString(),
              nodeAgent.getUuid().toString(),
              String.format("%s:%s", nodeAgent.getIp(), nodeAgent.getPort()),
              nodeAgent.getName())
          .set(response.getServerInfo().getRootNodeExporterUnit() ? 1 : 0);
      boolean wasDead = !isNodeAgentAlive();
      lastFailedCount = 0;
      if (wasDead) {
        // Return to schedule on the live executor.
        return;
      }
      switch (nodeAgent.getState()) {
        case READY:
          if (maybeGetDeployType(nodeAgent) == null) {
            return;
          }
          // Fall-thru to complete in single cycle.
        case UPGRADE:
        case UPGRADED:
          if (!isUpgrading.compareAndSet(false, true)) {
            log.info("Node agent {} is being upgraded", nodeAgent);
            return;
          }
          // In a rare case, the node could have just been upgraded. It is ok because the node agent
          // state is refreshed after this exclusive access to check the state again before the
          // upgrade, preventing double upgrade.
          try {
            log.info("Submitting upgrade task for node agent {}", nodeAgent);
            // Submit to upgrade pool to not starve poller.
            future =
                upgradeExecutor.submit(
                    () -> {
                      try {
                        Util.doWithCorrelationId(
                            id -> {
                              DeployType deployType = maybeGetDeployType(nodeAgent);
                              if (deployType == null) {
                                log.trace("Node agent {} does not need an upgrade", nodeAgent);
                                return null;
                              }
                              log.info("Upgrading node agent {} via poller", nodeAgent);
                              upgradeNodeAgentLocked(
                                  nodeAgent,
                                  DeployContext.builder()
                                      .certificateUuid(nodeAgent.getCertificateUuid())
                                      .deployType(deployType)
                                      .build());
                              return null;
                            });
                      } finally {
                        notifyAfterUpgrade();
                      }
                    });
          } catch (Exception e) {
            notifyAfterUpgrade();
            log.warn(
                "Upgrade for node agent {} cannot be scheduled at the moment - {}",
                nodeAgent,
                e.getMessage());
          }
          break;
        default:
          log.trace("Unhandled state for node agent {}", nodeAgent);
      }
    }

    // This handles upgrade for the given node agent with exclusive access to prevent double
    // upgrade.
    private void upgradeNodeAgentLocked(NodeAgent nodeAgent, DeployContext deployContext) {
      if (HighAvailabilityConfig.isFollower()) {
        // Task may have already been submitted. This check ensures that submitted tasks are not
        // run.
        log.info("Skipping node agent upgrade for {} as it is a follower instance", nodeAgent);
        return;
      }
      nodeAgent.refresh();
      checkState(nodeAgent.isActive(), "Invalid state for node agent " + nodeAgent);
      if (nodeAgent.getState() != State.UPGRADED) {
        // Before new certs are generated. An UPGRADED agent must still be finalized.
        checkNoDuplicateServerUnit(nodeAgent);
      }
      if (nodeAgent.getState() == State.READY) {
        nodeAgent.saveState(State.UPGRADE);
      }
      log.debug("Deploying node agent with context {} for node agent {}", deployContext, nodeAgent);
      if (nodeAgent.getState() == State.UPGRADE) {
        log.info("Uploading upgrade files for node agent {}", nodeAgent);
        InstallerFiles installerFiles =
            nodeAgentManager.getInstallerFiles(nodeAgent, deployContext);
        // Upload the installer files including new cert and key to the remote node agent.
        uploadInstallerFiles(nodeAgent, installerFiles);
        log.info("Uploaded upgrade files for node agent {}", nodeAgent);
        NodeAgentUpgradeParam upgradeParam =
            NodeAgentUpgradeParam.builder()
                .certDir(installerFiles.getCertDir())
                .packagePath(installerFiles.getPackagePath())
                .build();
        log.info("Starting remote upgrade for node agent {}", nodeAgent);
        // Set up the config and symlink on the remote node agent.
        nodeAgentClient.startUpgrade(nodeAgent, upgradeParam);
        log.info("Completed remote upgrade for node agent {}", nodeAgent);
        // Point the node agent to the new cert and key locally.
        // At this point, the node agent is still with old cert and key.
        // So, this client has to trust both old and new certs.
        // The new key should also work on node agent.
        // Update the state atomically with the cert update.
        nodeAgentManager.replaceCerts(
            nodeAgent, installerFiles.getNewCertPath(), deployContext.getCertificateUuid());
        log.info("Rolled over to new certs for node agent {}", nodeAgent);
      }
      if (nodeAgent.getState() == State.UPGRADED) {
        log.info("Finalizing upgrade for node agent {}", nodeAgent);
        // Inform the node agent to restart and load the new cert and key on restart.
        String nodeAgentHome = nodeAgentClient.finalizeUpgrade(nodeAgent);
        ServerInfo serverInfo = waitForServerRestart(nodeAgent);
        if (serverInfo.getRestartNeeded()) {
          log.info("Server restart is still needed for node agent {}", nodeAgent);
        } else {
          // If the node has restarted and loaded the new cert and key,
          // delete the local merged certs.
          nodeAgentManager.postUpgrade(nodeAgent);
          nodeAgent.finalizeUpgrade(nodeAgentHome, serverInfo.getVersion());
          log.info("Node agent {} has been upgraded successfully", nodeAgent);
          replicationManagerProvider.get().coalesceOneOffSync();
        }
      }
    }
  }

  /**
   * Fails if both the system-level and the user-level yb-node-agent units start a server on the
   * node. The second server can write its stale config back over the upgrade and serve the old cert
   * (PLAT-24106). This runs through executeCommand, which every node agent version supports, so it
   * also covers agents older than the server lock. The check is skipped only on hosts without
   * systemd. Any other failure to check also fails the upgrade.
   */
  private void checkNoDuplicateServerUnit(NodeAgent nodeAgent) {
    // A system-level unit can run as root, so the user-level unit is looked up in the home of the
    // user that owns the node agent home, passed as $1.
    String script =
        "set -eo pipefail; "
            // No systemd on the host, so no units.
            + "if ! command -v systemctl >/dev/null || [ ! -d /run/systemd/system ]; then"
            + " exit 0; fi; "
            + "systemctl show "
            + NODE_AGENT_SERVICE
            + " -p LoadState -p UnitFileState -p ActiveState; "
            + "home=$(getent passwd \"$(stat -c %u \"$1\")\" | cut -d: -f6); "
            + "[ -n \"$home\" ]; "
            + "if ls \"$home\"/.config/systemd/user/*.wants/"
            + NODE_AGENT_SERVICE
            + " >/dev/null 2>&1; then echo UserUnitEnabled=yes; fi";
    ShellResponse response;
    try {
      response =
          nodeAgentClient.executeCommand(
              nodeAgent,
              ImmutableList.of("bash", "-c", script, "bash", nodeAgent.getHome()),
              ShellProcessContext.DEFAULT.toBuilder()
                  .useDefaultUser(false)
                  .timeoutSecs(DUPLICATE_UNIT_CHECK_TIMEOUT.getSeconds())
                  .build());
    } catch (RuntimeException e) {
      throw failUpgrade(
          String.format(
              "Unable to check for duplicate units of node agent %s - %s",
              nodeAgent, e.getMessage()),
          e);
    }
    if (response.code != 0) {
      throw failUpgrade(
          String.format(
              "Unable to check for duplicate units of node agent %s - %s",
              nodeAgent, response.message));
    }
    Map<String, String> values = new HashMap<>();
    for (String line : StringUtils.split(StringUtils.defaultString(response.message), '\n')) {
      String[] parts = StringUtils.split(line.trim(), "=", 2);
      if (parts.length == 2) {
        values.put(parts[0], parts[1]);
      }
    }
    String activeState = values.getOrDefault("ActiveState", "");
    boolean systemUnitStarts =
        "loaded".equals(values.get("LoadState"))
            && (values.getOrDefault("UnitFileState", "").startsWith("enabled")
                || !(activeState.isEmpty()
                    || activeState.equals("inactive")
                    || activeState.equals("failed")));
    if (systemUnitStarts && "yes".equals(values.get("UserUnitEnabled"))) {
      throw failUpgrade(
          String.format(
              "Cannot upgrade node agent %s because both the system-level and the user-level %s"
                  + " units start a server on the node. Disable and remove the system-level unit"
                  + " to allow the upgrade.",
              nodeAgent, NODE_AGENT_SERVICE));
    }
  }

  // The poller does not read the result of its upgrade, so the error is logged too.
  private static IllegalStateException failUpgrade(String message) {
    return failUpgrade(message, null);
  }

  private static IllegalStateException failUpgrade(String message, Throwable cause) {
    log.error(message, cause);
    return new IllegalStateException(message, cause);
  }

  @VisibleForTesting
  PollerTask createPollerTask(PollerTaskParam param) {
    return new PollerTask(param);
  }

  /** Starts background tasks. */
  public void init() {
    Duration pollerInterval = confGetter.getGlobalConf(GlobalConfKeys.nodeAgentPollerInterval);
    if (pollerInterval.isZero() || pollerInterval.isNegative()) {
      throw new IllegalArgumentException(
          String.format(
              "%s must be greater than 0", GlobalConfKeys.nodeAgentPollerInterval.getKey()));
    }
    // Sync once on startup because the in-memory tracker can lose some UUIDs on restart.
    syncNodeAgentTargetJsons();
    livePollerExecutor =
        platformExecutorFactory.createExecutor(
            LIVE_POLLER_POOL_NAME,
            new ThreadFactoryBuilder().setNameFormat("NodeAgentLivePoller-%d").build());
    deadPollerExecutor =
        platformExecutorFactory.createExecutor(
            DEAD_POLLER_POOL_NAME,
            new ThreadFactoryBuilder().setNameFormat("NodeAgentDeadPoller-%d").build());
    upgradeExecutor =
        platformExecutorFactory.createExecutor(
            UPGRADER_POOL_NAME,
            new ThreadFactoryBuilder().setNameFormat("NodeAgentUpgrader-%d").build());
    log.info("Scheduling poller service");
    platformScheduler.schedule(
        NodeAgentHandler.class.getSimpleName() + "Poller",
        POLLER_INITIAL_DELAY,
        pollerInterval,
        this::pollerService);
  }

  private static void publishMetric(NodeAgent nodeAgent, Gauge guage, double value) {
    guage
        .labelValues(
            nodeAgent.getCustomerUuid().toString(),
            nodeAgent.getUuid().toString(),
            String.format("%s:%s", nodeAgent.getIp(), nodeAgent.getPort()))
        .set(value);
  }

  // Labels: customer_uuid, node_agent_uuid, node_address.
  private static void removeMetrics(UUID nodeAgentUuid) {
    String uuid = nodeAgentUuid.toString();
    Function<List<String>, Boolean> matches =
        labels -> labels.size() > 1 && uuid.equals(labels.get(1));
    NODE_AGENT_VERSION_MISMATCH_GAUGE.removeIf(matches);
    NODE_AGENT_SERVER_CERT_EXPIRING_GAUGE.removeIf(matches);
    NODE_AGENT_CONNECTION_GAUGE.removeIf(matches);
    NODE_AGENT_ROOT_NODE_EXPORTER_GAUGE.removeIf(matches);
  }

  @VisibleForTesting
  void setUpgradeExecutor(ExecutorService upgradeExecutor) {
    this.upgradeExecutor = upgradeExecutor;
  }

  private void uploadInstallerFiles(NodeAgent nodeAgent, InstallerFiles installerFiles) {
    Set<String> dirs =
        installerFiles.getCreateDirs().stream()
            .map(dir -> dir.toString())
            .collect(Collectors.toSet());
    if (dirs.size() > 0) {
      log.info("Creating directories {} on node agent {}", dirs, nodeAgent);
      List<String> command =
          ImmutableList.<String>builder().add("mkdir", "-p").addAll(dirs).build();
      nodeAgentClient.executeCommand(nodeAgent, command).processErrors();
    }
    try {
      installerFiles.getCopyFileInfos().stream()
          .forEach(
              f -> {
                int perm = 0;
                if (StringUtils.isNotBlank(f.getPermission())) {
                  try {
                    perm = Integer.parseInt(f.getPermission().trim(), 8);
                  } catch (NumberFormatException e) {
                    log.warn(
                        "Invalid permission {} for file {} - {}. Using default",
                        f.getPermission(),
                        f.getSourcePath(),
                        e.getMessage());
                  }
                }
                if (f.getCopyType() == CopyType.UPLOAD) {
                  log.info(
                      "Uploading file {} to {} on node agent {}",
                      f.getSourcePath(),
                      f.getTargetPath(),
                      nodeAgent);
                  nodeAgentClient.uploadFile(
                      nodeAgent,
                      f.getSourcePath().toString(),
                      f.getTargetPath().toString(),
                      null /*user*/,
                      perm,
                      null /*timeout*/);
                } else if (f.getCopyType() == CopyType.REMOTE_COPY) {
                  log.info(
                      "Remote copying file {} to {} on node agent {}",
                      f.getSourcePath(),
                      f.getTargetPath(),
                      nodeAgent);
                  // Copy on the same remote node.
                  List<String> cmd =
                      ImmutableList.of(
                          "cp", "-f", f.getSourcePath().toString(), f.getTargetPath().toString());
                  nodeAgentClient
                      .executeCommand(nodeAgent, cmd)
                      .processErrors(
                          () ->
                              String.format(
                                  "Failed to remote copy file %s to %s on node agent %s",
                                  f.getSourcePath(), f.getTargetPath(), nodeAgent));
                  cmd =
                      ImmutableList.of(
                          "chmod", String.format("%o", perm), f.getTargetPath().toString());
                  nodeAgentClient
                      .executeCommand(nodeAgent, cmd)
                      .processErrors(
                          () ->
                              String.format(
                                  "Failed to set permission for file %s on node agent %s",
                                  f.getTargetPath(), nodeAgent));
                } else {
                  throw new IllegalArgumentException(
                      "Unknown copy type " + f.getCopyType() + " for file " + f.getSourcePath());
                }
              });
    } finally {
      installerFiles.cleanupCopiedFiles();
    }
  }

  void syncNodeAgentTargetJsons() {
    Set<UUID> nodeUuids =
        NodeAgent.getAll().stream().map(NodeAgent::getUuid).collect(Collectors.toSet());
    swamperHelper.getTargetNodeAgentUuids().stream()
        .filter(uuid -> !nodeUuids.contains(uuid))
        .forEach(uuid -> swamperHelper.removeNodeAgentTargetJson(uuid));
  }

  private PollerTask getOrCreatePollerTask(UUID nodeAgentUuid, Duration lifetime) {
    return pollerTasks.computeIfAbsent(
        nodeAgentUuid,
        k ->
            createPollerTask(
                PollerTaskParam.builder().nodeAgentUuid(nodeAgentUuid).lifetime(lifetime).build()));
  }

  /**
   * This method is run in interval. Some node agents may not be responding at the moment. Once they
   * come up, they may recover from their states and change to LIVE. Then, they are notified to
   * upgrade. After that, this method becomes idle. It can be improved to do in batches.
   */
  @VisibleForTesting
  void pollerService() {
    try {
      Duration lifetime = confGetter.getGlobalConf(GlobalConfKeys.deadNodeAgentRetention);
      Set<UUID> nodeUuids = new HashSet<>();
      NodeAgent.getAll().stream()
          .filter(n -> n.isActive())
          .peek(n -> nodeUuids.add(n.getUuid()))
          .map(n -> getOrCreatePollerTask(n.getUuid(), lifetime))
          .filter(PollerTask::isSchedulable)
          .forEach(p -> p.schedule(p.isNodeAgentAlive() ? livePollerExecutor : deadPollerExecutor));
      Iterator<Entry<UUID, PollerTask>> iter = pollerTasks.entrySet().iterator();
      while (iter.hasNext()) {
        Entry<UUID, PollerTask> entry = iter.next();
        if (!nodeUuids.contains(entry.getKey())) {
          entry.getValue().cancelUpgrade();
          swamperHelper.removeNodeAgentTargetJson(entry.getKey());
          removeMetrics(entry.getKey());
          iter.remove();
        }
      }
      nodeAgentClient.cleanupCachedClients();
    } catch (Exception e) {
      log.error("Error in pollerService - " + e.getMessage(), e);
    }
  }

  public boolean versionMatched(NodeAgent nodeAgent) {
    String ybaVersion = Util.getYbaVersion();
    boolean versionMatched = Util.areYbVersionsEqual(ybaVersion, nodeAgent.getVersion(), true);
    publishMetric(nodeAgent, NODE_AGENT_VERSION_MISMATCH_GAUGE, versionMatched ? 0 : 1);
    if (!versionMatched) {
      log.debug("YBA version is {}. Version mismatched for node agent {}", ybaVersion, nodeAgent);
    }
    return versionMatched;
  }

  private boolean certExpiring(NodeAgent nodeAgent) {
    long expiresAt = nodeAgent.getServerCertExpirySecs();
    if (expiresAt > 0) {
      publishMetric(nodeAgent, NODE_AGENT_SERVER_CERT_EXPIRING_GAUGE, expiresAt);
      Duration duration = confGetter.getGlobalConf(GlobalConfKeys.nodeAgentServerCertExpiryNotice);
      if (expiresAt < Instant.now().plus(duration).getEpochSecond()) {
        log.debug(
            "Node agent server cert is expiring soon on {}",
            Instant.ofEpochSecond(expiresAt).atZone(ZoneId.systemDefault()));
        return true;
      }
    }
    return false;
  }

  // Finds the deploy type for the given node agent for auto upgrade.
  // Returns null if the node agent does not need an upgrade.
  private DeployType maybeGetDeployType(NodeAgent nodeAgent) {
    DeployType deployType = null;
    if (nodeAgent.isUpgrading() || !versionMatched(nodeAgent)) {
      deployType = DeployType.BINARY_ONLY;
    }
    if (certExpiring(nodeAgent)) {
      if (nodeAgent.getCertificateUuid() == null) {
        // This handles the rare case where YBA has never been upgraded close to a year.
        // There is a chance that while an ongoing API call is made, upgrade starts kicking in, but
        // it is very rare because this happens if YBA has not been upgraded for almost a year and
        // every API call first checks if node agent needs an upgrade and waits if an upgrade is
        // currently running.

        // Update to full deploy if binary upgrade is already needed. Else, update to certs only.
        deployType = deployType == null ? DeployType.CERTS_ONLY : DeployType.FULL;
      } else {
        log.warn(
            "Node agent {} has a server cert expiring soon, but it is not managed by node agent."
                + " Please run the node agent cert update task",
            nodeAgent);
      }
    }
    return deployType;
  }

  /**
   * Upgrades the given node agent if it needs an upgrade. This is invoked by tasks or other
   * consumers like health-checks.
   *
   * @param nodeAgentUuid the given node agent UUID.
   * @return true if there was an upgrade else false.
   */
  public boolean upgradeNodeAgent(UUID nodeAgentUuid) {
    NodeAgent nodeAgent = NodeAgent.getOrBadRequest(nodeAgentUuid);
    if (maybeGetDeployType(nodeAgent) == null) {
      log.trace("Node agent {} does not need an upgrade", nodeAgent);
      return false;
    }
    log.info("Node agent {} needs an upgrade", nodeAgent);
    try {
      nodeAgentClient.waitForServerReady(nodeAgent, Duration.ofSeconds(2));
    } catch (RuntimeException e) {
      return false;
    }
    return upgradeNodeAgent(
        nodeAgentUuid,
        true /* waitForInFlightUpgrade */,
        n -> {
          DeployType deployType = maybeGetDeployType(nodeAgent);
          return deployType == null
              ? null
              : DeployContext.builder()
                  .certificateUuid(n.getCertificateUuid())
                  .deployType(deployType)
                  .build();
        });
  }

  /**
   * Upgrades the node agent on request. This can be invoked directly via API or by tasks. If an
   * upgrade is already running, it waits for the upgrade to finish.
   *
   * @param nodeAgentUuid the given node agent UUID.
   * @param waitForInFlightUpgrade if true, waits for the in-flight upgrade to finish else throws
   * @param deployContextFn the function to create the deploy context for the node agent after the
   *     upgrade lock is held.
   * @return true if there was an upgrade else false.
   */
  public boolean upgradeNodeAgent(
      UUID nodeAgentUuid,
      boolean waitForInFlightUpgrade,
      Function<NodeAgent, DeployContext> deployContextFn) {
    NodeAgent nodeAgent = NodeAgent.getOrBadRequest(nodeAgentUuid);
    checkState(nodeAgent.isActive(), "Invalid state for node agent " + nodeAgent);
    Duration lifetime = confGetter.getGlobalConf(GlobalConfKeys.deadNodeAgentRetention);
    PollerTask pollerTask = getOrCreatePollerTask(nodeAgentUuid, lifetime);
    if (!pollerTask.isUpgrading.compareAndSet(false, true)) {
      if (waitForInFlightUpgrade) {
        log.info("Upgrade is already running for node agent {}", nodeAgent);
        pollerTask.waitForUpgrade();
      } else {
        throw new IllegalStateException("Upgrade is already running for node agent " + nodeAgent);
      }
    } else {
      try {
        nodeAgent.refresh();
        DeployContext deployContext = deployContextFn.apply(nodeAgent);
        if (deployContext == null) {
          log.info("Node agent {} does not need an upgrade", nodeAgent);
          return false;
        }
        log.info("Starting explicit upgrade on node agent {}", nodeAgent);
        pollerTask.upgradeNodeAgentLocked(nodeAgent, deployContext);
      } catch (RuntimeException e) {
        log.error("Explicit upgrade failed for node agent {}", nodeAgent, e);
        throw e;
      } finally {
        pollerTask.notifyAfterUpgrade();
      }
    }
    nodeAgent.refresh();
    if (maybeGetDeployType(nodeAgent) != null) {
      throw new RuntimeException(
          String.format("Node agent %s still needs upgrade after an upgrade", nodeAgent));
    }
    return true;
  }
}
