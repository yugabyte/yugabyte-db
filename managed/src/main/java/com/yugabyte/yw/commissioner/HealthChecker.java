/*
 * Copyright 2019 YugabyteDB, Inc. and Contributors
 *
 * Licensed under the Polyform Free Trial License 1.0.0 (the "License"); you
 * may not use this file except in compliance with the License. You
 * may obtain a copy of the License at
 *
 *     https://github.com/YugaByte/yugabyte-db/blob/master/licenses/POLYFORM-FREE-TRIAL-LICENSE-1.0.0.txt
 */

package com.yugabyte.yw.commissioner;

import static com.yugabyte.yw.commissioner.HealthCheckMetrics.*;
import static com.yugabyte.yw.common.metrics.MetricService.STATUS_OK;
import static com.yugabyte.yw.common.metrics.MetricService.buildMetricTemplate;
import static play.mvc.Http.Status.BAD_REQUEST;

import com.fasterxml.jackson.annotation.JsonIgnore;
import com.fasterxml.jackson.databind.JsonNode;
import com.fasterxml.jackson.databind.node.ObjectNode;
import com.google.common.annotations.VisibleForTesting;
import com.google.common.base.Suppliers;
import com.google.common.collect.Sets;
import com.google.common.util.concurrent.ThreadFactoryBuilder;
import com.google.inject.Inject;
import com.google.inject.Singleton;
import com.typesafe.config.Config;
import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.commissioner.tasks.KubernetesTaskBase;
import com.yugabyte.yw.commissioner.tasks.UniverseTaskBase;
import com.yugabyte.yw.commissioner.tasks.subtasks.CheckClusterConsistency;
import com.yugabyte.yw.common.*;
import com.yugabyte.yw.common.ConfigHelper;
import com.yugabyte.yw.common.aeon.AeonMetricsExport;
import com.yugabyte.yw.common.alerts.MaintenanceService;
import com.yugabyte.yw.common.alerts.SmtpData;
import com.yugabyte.yw.common.audit.otel.OtelCollectorUtil;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.config.RuntimeConfigFactory;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.common.gflags.GFlagsUtil;
import com.yugabyte.yw.common.metrics.MetricService;
import com.yugabyte.yw.common.services.YBClientService;
import com.yugabyte.yw.common.utils.Pair;
import com.yugabyte.yw.forms.AlertingData;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.CustomerTask;
import com.yugabyte.yw.models.HealthCheck;
import com.yugabyte.yw.models.HealthCheck.Details;
import com.yugabyte.yw.models.HealthCheck.Details.NodeData;
import com.yugabyte.yw.models.HighAvailabilityConfig;
import com.yugabyte.yw.models.MaintenanceWindow;
import com.yugabyte.yw.models.Metric;
import com.yugabyte.yw.models.MetricKey;
import com.yugabyte.yw.models.MetricSourceKey;
import com.yugabyte.yw.models.NodeAgent;
import com.yugabyte.yw.models.NodeInstance;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.XClusterConfig;
import com.yugabyte.yw.models.XClusterConfig.ConfigType;
import com.yugabyte.yw.models.configs.CustomerConfig;
import com.yugabyte.yw.models.filters.MetricFilter;
import com.yugabyte.yw.models.helpers.CommonUtils;
import com.yugabyte.yw.models.helpers.DeviceInfo;
import com.yugabyte.yw.models.helpers.KnownAlertLabels;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.PlatformMetrics;
import com.yugabyte.yw.models.helpers.exporters.audit.AuditLogConfig;
import com.yugabyte.yw.models.helpers.exporters.metrics.MetricsExportConfig;
import com.yugabyte.yw.models.helpers.exporters.query.QueryLogConfig;
import com.yugabyte.yw.nodeagent.HealthCheckInput;
import com.yugabyte.yw.nodeagent.HealthCheckOutput;
import jakarta.mail.MessagingException;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.time.Duration;
import java.time.Instant;
import java.time.temporal.ChronoUnit;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collection;
import java.util.Collections;
import java.util.Comparator;
import java.util.Date;
import java.util.HashMap;
import java.util.HashSet;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.Objects;
import java.util.Optional;
import java.util.Set;
import java.util.UUID;
import java.util.concurrent.CancellationException;
import java.util.concurrent.CompletableFuture;
import java.util.concurrent.CompletionException;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.ThreadFactory;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicLong;
import java.util.function.Function;
import java.util.function.Supplier;
import java.util.stream.Collectors;
import java.util.stream.IntStream;
import lombok.AllArgsConstructor;
import lombok.Data;
import lombok.EqualsAndHashCode;
import lombok.Value;
import lombok.experimental.Accessors;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.codec.digest.DigestUtils;
import org.apache.commons.io.IOUtils;
import org.apache.commons.lang3.StringUtils;
import play.Environment;
import play.inject.ApplicationLifecycle;
import play.libs.Json;

@Singleton
@Slf4j
public class HealthChecker {

  private static final String PYTHON_WRAPPER_OUTPUT_PREFIX =
      "Using virtualenv python executable now.";

  private static final String YB_TSERVER_PROCESS = "yb-tserver";

  static final String SCRIPT_PERMISSIONS = "755";
  // Reported by node_health.py; the content hash of the scripts it was uploaded with.
  @VisibleForTesting static final String SCRIPT_FINGERPRINT_FIELD = "script_fingerprint";

  private static final String MAX_NUM_THREADS_KEY = "yb.health.max_num_parallel_checks";

  private static final String MAX_NUM_THREADS_NODE_CHECK_KEY =
      "yb.health.max_num_parallel_node_checks";

  private static final String DDL_ATOMICITY_CHECK_RELEASE = "2.18.4.0-b23";
  private static final String DDL_ATOMICITY_CHECK_PREVIEW_RELEASE = "2.19.1.0-b301";

  // Must outlast the "health check not running" alert. Removing the universe deletes it.
  private static final long HEALTH_CHECK_PROGRESS_METRIC_EXPIRY_SEC = TimeUnit.DAYS.toSeconds(365);

  private final Environment environment;

  private final Config config;

  // Last time we sent a status update email per customer.
  private final Map<UUID, Long> lastStatusUpdateTimeMap = new HashMap<>();

  // Last time we actually ran the health check script per customer.
  private final Map<UUID, Long> lastCheckTimeMap = new HashMap<>();

  private final PlatformScheduler platformScheduler;

  private final HealthCheckerReport healthCheckerReport;

  private final EmailHelper emailHelper;

  private final MetricService metricService;

  private final RuntimeConfigFactory runtimeConfigFactory;

  private final RuntimeConfGetter confGetter;

  // The thread pool executor for parallelized health checks for multiple universes.
  private final ExecutorService universeExecutor;
  // The thread pool executor for parallelized node checks for multiple universes.
  private final ExecutorService nodeExecutor;

  // A map of all running health checks.
  final Map<UUID, CompletableFuture<Void>> runningHealthChecks = new ConcurrentHashMap<>();

  // The scripts each node was last given. They are uploaded again when the generated content
  // changes or the node reports scripts other than these.
  private final Map<Pair<UUID, String>, UploadedScripts> uploadedScripts =
      new ConcurrentHashMap<>();
  private final AtomicLong uploadCounter = new AtomicLong();
  private final Supplier<String> collectMetricsTemplate =
      Suppliers.memoize(() -> readTemplate("metric/collect_metrics.sh.template"));
  private final Supplier<String> nodeHealthTemplate =
      Suppliers.memoize(() -> readTemplate("health/node_health.py.template"));
  private final Map<UUID, Instant> ddlAtomicitySuccessfulCheckTimestamp = new ConcurrentHashMap<>();

  // Names of the node health script metrics seen so far - what the next run cleans up before saving
  // fresh values. Seeded with the metrics of runtime-disableable checks, which stop republishing
  // their names once disabled.
  private final Set<String> healthScriptMetrics =
      Sets.newConcurrentHashSet(RUNTIME_DISABLEABLE_CHECK_METRICS);

  final ApplicationLifecycle lifecycle;

  private final NodeUniverseManager nodeUniverseManager;

  private final FileHelperService fileHelperService;

  private final MaintenanceService maintenanceService;

  private final ClusterConsistencyChecker clusterConsistencyChecker;

  private final ConnectivityChecker connectivityChecker;

  private final ConfigHelper configHelper;

  private final NodeAgentClient nodeAgentClient;
  private final AeonMetricsExport aeonMetricsExport;

  // Cached health check interval in milliseconds.
  private volatile long healthCheckIntervalMs = 0L;

  @Inject
  public HealthChecker(
      Environment environment,
      Config config,
      PlatformExecutorFactory platformExecutorFactory,
      PlatformScheduler platformScheduler,
      HealthCheckerReport healthCheckerReport,
      EmailHelper emailHelper,
      MetricService metricService,
      RuntimeConfigFactory runtimeConfigFactory,
      RuntimeConfGetter confGetter,
      ApplicationLifecycle lifecycle,
      NodeUniverseManager nodeUniverseManager,
      FileHelperService fileHelperService,
      MaintenanceService maintenanceService,
      YBClientService ybClientService,
      ConfigHelper configHelper,
      NodeAgentClient nodeAgentClient,
      AeonMetricsExport aeonMetricsExport) {
    this(
        environment,
        config,
        platformScheduler,
        healthCheckerReport,
        emailHelper,
        metricService,
        runtimeConfigFactory,
        confGetter,
        lifecycle,
        nodeUniverseManager,
        createUniverseExecutor(platformExecutorFactory, runtimeConfigFactory.globalRuntimeConf()),
        createNodeExecutor(platformExecutorFactory, runtimeConfigFactory.globalRuntimeConf()),
        createConsistencyCheckExecutor(platformExecutorFactory, confGetter),
        createConnectivityCheckExecutor(platformExecutorFactory, confGetter),
        fileHelperService,
        maintenanceService,
        ybClientService,
        configHelper,
        nodeAgentClient,
        aeonMetricsExport);
  }

  HealthChecker(
      Environment environment,
      Config config,
      PlatformScheduler platformScheduler,
      HealthCheckerReport healthCheckerReport,
      EmailHelper emailHelper,
      MetricService metricService,
      RuntimeConfigFactory runtimeConfigFactory,
      RuntimeConfGetter confGetter,
      ApplicationLifecycle lifecycle,
      NodeUniverseManager nodeUniverseManager,
      ExecutorService universeExecutor,
      ExecutorService nodeExecutor,
      ExecutorService consistencyCheckExecutor,
      ExecutorService connectivityCheckExecutor,
      FileHelperService fileHelperService,
      MaintenanceService maintenanceService,
      YBClientService ybClientService,
      ConfigHelper configHelper,
      NodeAgentClient nodeAgentClient,
      AeonMetricsExport aeonMetricsExport) {
    this.environment = environment;
    this.config = config;
    this.platformScheduler = platformScheduler;
    this.healthCheckerReport = healthCheckerReport;
    this.emailHelper = emailHelper;
    this.metricService = metricService;
    this.runtimeConfigFactory = runtimeConfigFactory;
    this.confGetter = confGetter;
    this.lifecycle = lifecycle;
    this.universeExecutor = universeExecutor;
    this.nodeExecutor = nodeExecutor;
    this.nodeUniverseManager = nodeUniverseManager;
    this.fileHelperService = fileHelperService;
    this.maintenanceService = maintenanceService;
    this.clusterConsistencyChecker =
        new ClusterConsistencyChecker(consistencyCheckExecutor, confGetter, ybClientService);
    this.connectivityChecker =
        new ConnectivityChecker(
            connectivityCheckExecutor, confGetter, ybClientService, metricService);
    this.configHelper = configHelper;
    this.nodeAgentClient = nodeAgentClient;
    this.aeonMetricsExport = aeonMetricsExport;
  }

  public void initialize() {
    log.info("Scheduling health checker every {} ms", healthCheckIntervalMs());
    platformScheduler.schedule(
        getClass().getSimpleName(),
        Duration.ZERO /* initialDelay */,
        Duration.ofMillis(healthCheckIntervalMs()) /* interval */,
        this::scheduleRunner);
    platformScheduler.schedule(
        clusterConsistencyChecker.getClass().getSimpleName(),
        Duration.ZERO /* initialDelay */,
        Duration.ofMillis(healthCheckIntervalMs()) /* interval */,
        clusterConsistencyChecker::processAll);
    platformScheduler.schedule(
        connectivityChecker.getClass().getSimpleName(),
        Duration.ZERO /* initialDelay */,
        Duration.ofMillis(healthCheckIntervalMs()) /* interval */,
        connectivityChecker::processAll);
  }

  // The interval at which the checker will run.
  // Can be overridden per customer.
  private long healthCheckIntervalMs() {
    if (healthCheckIntervalMs != 0L) {
      return healthCheckIntervalMs;
    }
    healthCheckIntervalMs = config.getLong("yb.health.check_interval_ms");
    return healthCheckIntervalMs;
  }

  // The interval at which check result will be stored to DB
  // Can be overridden per customer.
  private long healthCheckStoreIntervalMs() {
    return config.getLong("yb.health.store_interval_ms");
  }

  // The interval at which to send a status update of all the current universes.
  // Can be overridden per customer.
  private long statusUpdateIntervalMs() {
    return config.getLong("yb.health.status_interval_ms");
  }

  /**
   * Process metrics received from the health-check script.
   *
   * @param c Customer.
   * @param u Universe.
   * @param report Health report.
   * @return true if success
   */
  private void processMetrics(Customer c, Universe u, Details report) {

    boolean hasErrors = false;
    try {
      List<Metric> metrics = new ArrayList<>();
      Map<PlatformMetrics, Integer> platformMetrics = new HashMap<>();
      Set<String> nodesWithError = new HashSet<>();
      boolean shouldCollectNodeMetrics = false;
      for (NodeData nodeData : report.getData()) {
        boolean isMaster = false;
        String node = nodeData.getNode();
        String checkName = nodeData.getMessage();
        boolean checkResult = nodeData.getHasError();
        if (checkResult) {
          nodesWithError.add(node);
        }
        hasErrors = (!nodeData.getMetricsOnly() && checkResult) || hasErrors;

        // First data node for master and tserver have process field with process type.
        if (StringUtils.isNotBlank(nodeData.getProcess())) {
          isMaster = !nodeData.getProcess().equals(YB_TSERVER_PROCESS);
        }
        // Add node metric value if it's present in data node
        List<Details.Metric> nodeMetrics = nodeData.getMetrics();
        List<Metric> nodeCustomMetrics =
            new ArrayList<>(getNodeMetrics(c, u, nodeData, nodeMetrics));
        if (checkName.equals(NODE_EXPORTER_CHECK)) {
          shouldCollectNodeMetrics =
              nodeCustomMetrics.stream()
                  .noneMatch(
                      metric ->
                          metric.getName().equals(CUSTOM_NODE_METRICS_COLLECTION_METRIC)
                              && metric.getValue().equals(STATUS_OK));
        }

        // Get per-check error nodes count metric name.
        PlatformMetrics countMetric = getCountMetricByCheckName(checkName, isMaster);

        if (countMetric != null) {
          // checkResult == true -> error -> 1
          int toAppend = checkResult ? 1 : 0;
          platformMetrics.compute(countMetric, (k, v) -> v != null ? v + toAppend : toAppend);
        }
        if (shouldCollectNodeMetrics
            || checkName.equals(OPENED_FILE_DESCRIPTORS_CHECK)
            || checkName.equals(UNEXPECTED_PROCESSES_CHECK)
            || checkName.equals(CLOCK_SYNC_CHECK)
            || checkName.equals(DDL_ATOMICITY_CHECK)
            || checkName.equals(YNP_VERSION_CHECK)
            || checkName.equals(BALLAST_CHECK)) {
          if (checkName.equals(DDL_ATOMICITY_CHECK) && !checkResult) {
            ddlAtomicitySuccessfulCheckTimestamp.put(
                u.getUniverseUUID(), report.getTimestampIso().toInstant());
          }
          // Used FD count metric is always collected through health check as it's not
          // calculated properly from inside the collect_metrics service - it gets service limit
          // instead of user limit for file descriptors
          metrics.addAll(nodeCustomMetrics);
        }

        Metric healthCheckStatusMetric =
            HealthCheckMetrics.buildLegacyNodeMetric(c, u, node, checkName, checkResult ? 1D : 0D);
        metrics.add(healthCheckStatusMetric);
      }

      healthScriptMetrics.addAll(
          metrics.stream()
              .map(Metric::getName)
              .filter(n -> !SKIP_CLEANUP_METRICS.contains(n))
              .toList());
      metrics.addAll(
          platformMetrics.entrySet().stream()
              .map(e -> buildMetricTemplate(e.getKey(), u).setValue(e.getValue().doubleValue()))
              .toList());
      // Clean all health check metrics for universe before saving current values
      // just in case list of nodes changed between runs.
      MetricFilter toClean =
          metricSourceKeysFilterWithHealthScriptMetrics(c, u, HEALTH_CHECK_METRICS_WITHOUT_STATUS);
      metricService.cleanAndSave(metrics, toClean);

      metricService.setMetric(
          buildMetricTemplate(PlatformMetrics.HEALTH_CHECK_NODES_WITH_ERRORS, u),
          nodesWithError.size());

      metricService.setOkStatusMetric(
          buildMetricTemplate(PlatformMetrics.HEALTH_CHECK_NODE_METRICS_STATUS, u));
    } catch (Exception e) {
      log.warn("Failed to convert health check response to prometheus metrics", e);
      metricService.setFailureStatusMetric(
          buildMetricTemplate(PlatformMetrics.HEALTH_CHECK_NODE_METRICS_STATUS, u));
    }
  }

  private boolean sendEmailReport(
      Customer c,
      Universe u,
      String emailDestinations,
      boolean sendMailAlways,
      boolean reportOnlyErrors,
      Details report) {
    SmtpData smtpData = emailHelper.getSmtpData(c.getUuid());
    if (!StringUtils.isEmpty(emailDestinations)
        && (smtpData != null)
        && (sendMailAlways || report.getHasError())) {
      String subject =
          String.format(
              "%s - <%s> %s", report.getHasError() ? "ERROR" : "OK", c.getTag(), u.getName());

      // LinkedHashMap saves values order.
      JsonNode reportJson = Json.toJson(report);
      Map<String, String> contentMap = new LinkedHashMap<>();
      contentMap.put(
          "text/plain; charset=\"us-ascii\"",
          healthCheckerReport.asPlainText(reportJson, reportOnlyErrors));
      contentMap.put(
          "text/html; charset=\"us-ascii\"",
          healthCheckerReport.asHtml(u, reportJson, reportOnlyErrors));

      try {
        emailHelper.sendEmail(c, subject, emailDestinations, smtpData, contentMap);
      } catch (MessagingException e) {
        log.warn("Health check had the following errors during mailing: " + e.getMessage());
        metricService.setFailureStatusMetric(
            buildMetricTemplate(PlatformMetrics.HEALTH_CHECK_NOTIFICATION_STATUS, u));
        return false;
      }
    }
    return true;
  }

  @VisibleForTesting
  void scheduleRunner() {
    try {
      if (HighAvailabilityConfig.isFollower()) {
        log.debug("Skipping health check scheduler for follower platform");
        return;
      }
      metricService.setMetric(
          buildMetricTemplate(
              PlatformMetrics.HEALTH_CHECK_INTERVAL_SEC, HEALTH_CHECK_PROGRESS_METRIC_EXPIRY_SEC),
          TimeUnit.MILLISECONDS.toSeconds(healthCheckIntervalMs()));
      // Read the universes and alert configs of all customers at once, rather than querying them
      // for each customer. Only the universe identities are read here: each check loads its
      // universe when it runs, so the details of all universes are never in memory at once.
      Map<Long, List<Universe.Summary>> universesByCustomer =
          Universe.getSummaries().stream()
              .collect(Collectors.groupingBy(Universe.Summary::customerId));
      Map<UUID, CustomerConfig> alertConfigs =
          CustomerConfig.getAllAlertConfigs().stream()
              .collect(Collectors.toMap(CustomerConfig::getCustomerUUID, cfg -> cfg, (a, b) -> a));
      Supplier<List<MaintenanceWindow>> activeWindows =
          Suppliers.memoize(maintenanceService::listActiveWindows);
      for (Customer c : Customer.getAll()) {
        try {
          checkCustomer(
              c,
              alertConfigs.get(c.getUuid()),
              universesByCustomer.getOrDefault(c.getId(), Collections.emptyList()),
              activeWindows);
        } catch (Exception ex) {
          log.error("Error running health check scheduler for customer " + c.getUuid(), ex);
        }
      }
    } catch (Exception e) {
      log.error("Error running health check scheduler", e);
    }
  }

  public void checkCustomer(Customer c) {
    checkCustomer(
        c,
        CustomerConfig.getAlertConfig(c.getUuid()),
        Universe.getSummaries(c),
        Suppliers.memoize(maintenanceService::listActiveWindows));
  }

  private void checkCustomer(
      Customer c,
      CustomerConfig config,
      Collection<Universe.Summary> universes,
      Supplier<List<MaintenanceWindow>> activeWindows) {
    // We need an alerting config to do work.
    boolean shouldSendStatusUpdate = false;
    long storeIntervalMs = healthCheckStoreIntervalMs();
    AlertingData alertingData = null;
    long now = (new Date()).getTime();
    if (config != null && config.getData() != null) {
      alertingData = Json.fromJson(config.getData(), AlertingData.class);
      if (alertingData.checkIntervalMs > 0) {
        storeIntervalMs = alertingData.checkIntervalMs;
      }

      long statusUpdateIntervalMs =
          alertingData.statusUpdateIntervalMs <= 0
              ? statusUpdateIntervalMs()
              : alertingData.statusUpdateIntervalMs;
      shouldSendStatusUpdate =
          (now - statusUpdateIntervalMs) > lastStatusUpdateTimeMap.getOrDefault(c.getUuid(), 0L);
      if (shouldSendStatusUpdate) {
        lastStatusUpdateTimeMap.put(c.getUuid(), now);
      }
    }
    boolean onlyMetrics =
        !shouldSendStatusUpdate
            && ((now - storeIntervalMs) < lastCheckTimeMap.getOrDefault(c.getUuid(), 0L));

    if (!onlyMetrics) {
      lastCheckTimeMap.put(c.getUuid(), now);
    }
    checkAllUniverses(
        c, universes, alertingData, shouldSendStatusUpdate, onlyMetrics, activeWindows);
  }

  public CompletableFuture<Void> checkSingleUniverse(Customer c, Universe u) {
    if (!confGetter.getConfForScope(u, UniverseConfKeys.enableTriggerAPI)) {
      throw new PlatformServiceException(BAD_REQUEST, "Manual health check is disabled.");
    }
    // We hardcode the parameters here as this is currently a cloud-only feature
    CheckSingleUniverseParams params =
        new CheckSingleUniverseParams(
            u,
            c,
            false /*shouldSendStatusUpdate*/,
            false /*reportOnlyErrors*/,
            false /*onlyMetrics*/,
            null /*destinations*/,
            true /*runImmediately*/);

    return runHealthCheck(params, true /* ignoreLastCheck */);
  }

  @AllArgsConstructor
  static class CheckSingleUniverseParams {
    final Universe universe;
    final Customer customer;
    final boolean shouldSendStatusUpdate;
    final boolean reportOnlyErrors;
    final boolean onlyMetrics;
    final String emailDestinations;

    /** When true, bypass node-agent cached results and run a fresh check immediately. */
    final boolean runImmediately;
  }

  @VisibleForTesting
  Config getRuntimeConfig() {
    return this.runtimeConfigFactory.globalRuntimeConf();
  }

  private static int getThreadpoolParallelism(Config runtimeConfig) {
    return runtimeConfig.getInt(HealthChecker.MAX_NUM_THREADS_KEY);
  }

  @VisibleForTesting
  void checkAllUniverses(
      Customer c, AlertingData alertingData, boolean shouldSendStatusUpdate, boolean onlyMetrics) {
    checkAllUniverses(
        c,
        Universe.getSummaries(c),
        alertingData,
        shouldSendStatusUpdate,
        onlyMetrics,
        Suppliers.memoize(maintenanceService::listActiveWindows));
  }

  private void checkAllUniverses(
      Customer c,
      Collection<Universe.Summary> universes,
      AlertingData alertingData,
      boolean shouldSendStatusUpdate,
      boolean onlyMetrics,
      Supplier<List<MaintenanceWindow>> activeWindows) {
    if (universes.isEmpty()) {
      return;
    }

    boolean reportOnlyErrors =
        !shouldSendStatusUpdate && alertingData != null && alertingData.reportOnlyErrors;
    // The destinations are the same for all universes of the customer.
    List<String> customerDestinations = emailHelper.getDestinations(c.getUuid());

    for (Universe.Summary summary : universes) {
      // The universe is loaded by the check itself, so that only the universes being checked are
      // in memory, and their details are current when the check starts.
      scheduleHealthCheck(
          c,
          summary.universeUUID(),
          summary.name(),
          false /*ignoreLastCheck*/,
          () -> {
            Optional<Universe> maybeUniverse = Universe.maybeGet(summary.universeUUID());
            if (maybeUniverse.isEmpty()) {
              log.debug("Universe {} no longer exists", summary.name());
              return null;
            }
            Universe u = maybeUniverse.get();
            // Skip universes that were never successfully brought up. Running health checks on
            // them just produces noisy failures and misleading alerts for something that never
            // reached a healthy baseline. The UI surfaces a "Universe creation failed" state
            // for these so operators still see the problem. Null details are handled downstream
            // in checkSingleUniverse (which reports a failure metric), so let them through here.
            UniverseDefinitionTaskParams details = u.getUniverseDetails();
            if (details != null && !details.creationSucceeded) {
              log.debug(
                  "Skipping universe {} - universe creation has never successfully completed",
                  u.getName());
              return null;
            }
            return new CheckSingleUniverseParams(
                u,
                c,
                shouldSendStatusUpdate,
                reportOnlyErrors,
                onlyMetrics,
                getAlertDestinations(u, customerDestinations, activeWindows),
                false /*runImmediately*/);
          });
    }
  }

  public void cancelHealthCheck(UUID universeUUID) {
    CompletableFuture<Void> lastCheckForUUID = this.runningHealthChecks.get(universeUUID);
    if (lastCheckForUUID == null) {
      return;
    }

    lastCheckForUUID.cancel(true);
  }

  public void markUniverseForReUpload(UUID universeUUID) {
    List<Pair<UUID, String>> universeNodeInfos =
        uploadedScripts.keySet().stream()
            .filter(key -> key.getFirst().equals(universeUUID))
            .toList();
    universeNodeInfos.forEach(uploadedScripts::remove);
  }

  public void handleUniverseRemoval(UUID universeUUID) {
    cancelHealthCheck(universeUUID);
    runningHealthChecks.remove(universeUUID);
    List<Pair<UUID, String>> universeNodeInfos =
        uploadedScripts.keySet().stream()
            .filter(key -> key.getFirst().equals(universeUUID))
            .toList();
    universeNodeInfos.forEach(uploadedScripts::remove);
  }

  private boolean isShutdown() {
    return universeExecutor.isShutdown() || nodeExecutor.isShutdown();
  }

  private static ExecutorService createUniverseExecutor(
      PlatformExecutorFactory executorFactory, Config runtimeConfig) {
    // TODO: use YBThreadPoolExecutorFactory
    int numParallelism = getThreadpoolParallelism(runtimeConfig);

    // Initialize the health check thread pool.
    ThreadFactory namedThreadFactory =
        new ThreadFactoryBuilder().setNameFormat("Health-Check-Pool-%d").build();
    // Create an task pool which can handle an unbounded number of tasks, while using an initial
    // set of threads that get spawned up to TASK_THREADS limit.
    return executorFactory.createFixedExecutor(
        "Health-Check-Pool", numParallelism, namedThreadFactory);
  }

  private static ExecutorService createNodeExecutor(
      PlatformExecutorFactory executorFactory, Config runtimeConfig) {
    int numParallelism = runtimeConfig.getInt(HealthChecker.MAX_NUM_THREADS_NODE_CHECK_KEY);

    // Initialize the health check thread pool.
    ThreadFactory namedThreadFactory =
        new ThreadFactoryBuilder().setNameFormat("Health-Check-Node-Pool-%d").build();

    return executorFactory.createFixedExecutor(
        "Health-Check-Node-Pool", numParallelism, namedThreadFactory);
  }

  private static ExecutorService createConsistencyCheckExecutor(
      PlatformExecutorFactory executorFactory, RuntimeConfGetter confGetter) {
    int numParallelism =
        confGetter.getGlobalConf(GlobalConfKeys.clusterConsistencyCheckParallelism);

    // Initialize the health check thread pool.
    ThreadFactory namedThreadFactory =
        new ThreadFactoryBuilder()
            .setNameFormat("Health-Check-Cluster-Consistency-Pool-%d")
            .build();

    return executorFactory.createFixedExecutor(
        "Health-Check-Cluster-Consistency-Pool", numParallelism, namedThreadFactory);
  }

  private static ExecutorService createConnectivityCheckExecutor(
      PlatformExecutorFactory executorFactory, RuntimeConfGetter confGetter) {
    int numParallelism = confGetter.getGlobalConf(GlobalConfKeys.connectivityCheckParallelism);

    ThreadFactory namedThreadFactory =
        new ThreadFactoryBuilder().setNameFormat("Health-Check-Connectivity-Pool-%d").build();

    return executorFactory.createFixedExecutor(
        "Health-Check-Connectivity-Pool", numParallelism, namedThreadFactory);
  }

  public CompletableFuture<Void> runHealthCheck(
      CheckSingleUniverseParams params, boolean ignoreLastCheck) {
    return scheduleHealthCheck(
        params.customer,
        params.universe.getUniverseUUID(),
        params.universe.getName(),
        ignoreLastCheck,
        () -> params);
  }

  /**
   * Schedules a health check of the universe, unless its previous check is still running and
   * ignoreLastCheck is false.
   *
   * @param paramsSupplier called by the check when it starts; returns the check parameters, or null
   *     to skip the check
   */
  private CompletableFuture<Void> scheduleHealthCheck(
      Customer customer,
      UUID universeUuid,
      String universeName,
      boolean ignoreLastCheck,
      Supplier<CheckSingleUniverseParams> paramsSupplier) {
    CompletableFuture<Void> lastCheck = this.runningHealthChecks.get(universeUuid);
    // Only schedule a task if the previous one for the given universe has completed.
    if (!ignoreLastCheck && lastCheck != null && !lastCheck.isDone()) {
      log.info("Health check for universe {} is still running. Skipping...", universeName);
      return lastCheck;
    }

    log.debug("Scheduling health check for universe: {}", universeName);
    // Started on queueing, not when the check begins: a check can wait behind hung ones forever.
    Metric queuedClock = lastCompletedTimeMetric(customer, universeUuid, universeName);
    if (metricService.get(MetricKey.from(queuedClock)) == null) {
      metricService.setMetric(queuedClock, Instant.now().getEpochSecond());
    }
    long scheduled = System.currentTimeMillis();
    CompletableFuture<Void> task =
        CompletableFuture.runAsync(
            () -> {
              long diff = System.currentTimeMillis() - scheduled;
              log.debug(
                  "Health check for universe {} was queued for [ {} ms ]", universeName, diff);
              CheckSingleUniverseParams params = null;
              try {
                params = paramsSupplier.get();
                if (params == null) {
                  // Not checked, so not expected to complete either.
                  metricService.delete(
                      MetricFilter.builder().keys(List.of(MetricKey.from(queuedClock))).build());
                  return;
                }
                log.info("Running health check for universe: {}", universeName);
                checkSingleUniverse(params);
              } catch (CancellationException | CompletionException e) {
                log.info(
                    "Health check for universe {} cancelled due to another task started",
                    universeName);
              } catch (Exception e) {
                log.error("Error running health check for universe: {}", universeName, e);
                if (params != null) {
                  setHealthCheckFailedMetric(params.customer, params.universe);
                }
              } finally {
                runningHealthChecks.remove(universeUuid);
                // Not after the universe is removed, which deletes its metrics. A check that threw
                // counts as completed: HEALTH_CHECK_ERROR reports it.
                if (params != null && Universe.maybeGet(universeUuid).isPresent()) {
                  metricService.setMetric(
                      lastCompletedTimeMetric(params), Instant.now().getEpochSecond());
                }
              }
            },
            this.universeExecutor);

    // Add the task to the map of running tasks.
    this.runningHealthChecks.put(universeUuid, task);

    return task;
  }

  private String getAlertDestinations(
      Universe u, List<String> destinations, Supplier<List<MaintenanceWindow>> activeWindows) {
    if (destinations.isEmpty()) {
      return null;
    }

    // Earlier we used to use "Universe.DISABLE_ALERTS_UNTIL" to check whether or not to silence
    // health check notifications via the "configureUniverseAlerts" API.
    // But now we unsnoozed all those notifications and instead recommend to use the maintenance
    // window APIs to manage health check notifications along with normal alerts.

    // Check if there is an active maintenance window for this universe which is supposed to
    // suppress health check alerts.
    boolean maintenanceWindowActiveForUniverse =
        MaintenanceService.isHealthCheckNotificationSuppressedForUniverse(u, activeWindows.get());

    return (maintenanceWindowActiveForUniverse) ? null : String.join(",", destinations);
  }

  public void checkSingleUniverse(CheckSingleUniverseParams params) {
    // Validate universe data and make sure nothing is in progress.
    UniverseDefinitionTaskParams details = params.universe.getUniverseDetails();
    if (details == null) {
      log.warn(
          "Skipping universe " + params.universe.getName() + " due to invalid details json...");
      setHealthCheckFailedMetric(params.customer, params.universe);
      return;
    }
    if (details.universePaused) {
      log.warn(
          "Skipping universe " + params.universe.getName() + " as it is in the paused state...");
      return;
    }
    boolean universeBusyByTask = details.isUniverseBusyByTask();
    if (universeBusyByTask) {
      log.debug(
          "Universe {} is busy by task; will only refresh node health scripts and skip the health"
              + " check run.",
          params.universe.getName());
    }
    Date startTime = new Date();
    List<NodeInfo> nodeMetadata = new ArrayList<>();
    int masterIndex = 0;
    int tserverIndex = 0;
    CustomerTask lastTask = CustomerTask.getLastTaskByTargetUuid(params.universe.getUniverseUUID());
    Long potentialStartTime = null;
    if (lastTask != null && lastTask.getCompletionTime() != null) {
      potentialStartTime = lastTask.getCompletionTime().getTime();
    }
    boolean isUniverseTxnXClusterTarget =
        XClusterConfig.getByTargetUniverseUUID(params.universe.getUniverseUUID()).stream()
            .anyMatch(x -> (x.getType() == ConfigType.Txn));
    boolean testReadWrite =
        confGetter.getConfForScope(params.universe, UniverseConfKeys.dbReadWriteTest)
            && !isUniverseTxnXClusterTarget;
    boolean testYsqlshConnectivity =
        confGetter.getConfForScope(params.universe, UniverseConfKeys.ysqlshConnectivityTest);
    boolean testCqlshConnectivity =
        confGetter.getConfForScope(params.universe, UniverseConfKeys.cqlshConnectivityTest);
    for (UniverseDefinitionTaskParams.Cluster cluster : details.clusters) {
      UserIntent userIntent = cluster.userIntent;
      List<NodeDetails> activeNodes =
          details.getNodesInCluster(cluster.uuid).stream().filter(NodeDetails::isActive).toList();
      for (NodeDetails nd : activeNodes) {
        if (nd.cloudInfo.private_ip == null) {
          log.warn(
              String.format(
                  "Universe %s has active unprovisioned node %s.",
                  params.universe.getName(), nd.nodeName));
          // Do not raise a health-check-failed metric while a task is in progress: a node may be
          // transiently unprovisioned (e.g. being added) and that is expected, not a failure.
          if (!universeBusyByTask) {
            setHealthCheckFailedMetric(params.customer, params.universe);
          }
          return;
        }
      }
      List<NodeDetails> sortedDetails =
          activeNodes.stream().sorted(Comparator.comparing(NodeDetails::getNodeName)).toList();
      Set<UUID> nodeUuids =
          sortedDetails.stream()
              .map(NodeDetails::getNodeUuid)
              .filter(Objects::nonNull)
              .collect(Collectors.toSet());
      Map<UUID, NodeInstance> nodeInstanceMap =
          NodeInstance.listByUuids(nodeUuids).stream()
              .collect(Collectors.toMap(NodeInstance::getNodeUuid, Function.identity()));
      boolean earlyoomEnabled =
          details.additionalServicesStateData != null
              && details.additionalServicesStateData.isEarlyoomEnabled();
      int topKOtherProcesses =
          confGetter.getConfForScope(
              params.universe, UniverseConfKeys.healthCollectTopKOtherProcessesCount);
      boolean checkTHP =
          confGetter.getConfForScope(params.universe, UniverseConfKeys.healthCheckTHPSettings);
      int topKMemThresholdPercent =
          confGetter.getConfForScope(
              params.universe, UniverseConfKeys.healthCollectTopKOtherProcessesMemThreshold);
      int postgresPssCollectionIntervalSecs =
          confGetter.getConfForScope(
              params.universe, UniverseConfKeys.healthPostgresPssCollectionIntervalSecs);
      Function<NodeDetails, Provider> providerGetter = Util.getProviderGetter(params.universe);
      for (NodeDetails nodeDetails : sortedDetails) {
        Provider provider = providerGetter.apply(nodeDetails);
        if (provider == null) {
          log.warn(
              "Skipping universe "
                  + params.universe.getName()
                  + " due to invalid provider for node "
                  + nodeDetails.nodeName);
          if (!universeBusyByTask) {
            setHealthCheckFailedMetric(params.customer, params.universe);
          }

          return;
        }
        NodeInstance nodeInstance = nodeInstanceMap.get(nodeDetails.getNodeUuid());
        String nodeIdentifier = StringUtils.EMPTY;
        if (nodeInstance != null && nodeInstance.getDetails().instanceName != null) {
          nodeIdentifier = nodeInstance.getDetails().instanceName;
        }
        NodeInfo nodeInfo =
            new NodeInfo()
                .setNodeHost(nodeDetails.cloudInfo.private_ip)
                .setNodeName(nodeDetails.nodeName)
                .setNodeUuid(nodeDetails.nodeUuid)
                .setNodeIdentifier(nodeIdentifier)
                .setYbSoftwareVersion(userIntent.ybSoftwareVersion)
                .setEnableYSQL(userIntent.enableYSQL)
                .setEnableConnectionPooling(userIntent.enableConnectionPooling)
                .setEnableYCQL(userIntent.enableYCQL)
                .setEnableYEDIS(userIntent.enableYEDIS)
                .setEnableTls(userIntent.enableNodeToNodeEncrypt)
                .setEnableTlsClient(userIntent.enableClientToNodeEncrypt)
                .setRootAndClientRootCASame(details.rootAndClientRootCASame)
                .setEnableYSQLAuth(userIntent.isYSQLAuthEnabled())
                .setYbHomeDir(provider.getYbHome())
                .setNodeStartTime(potentialStartTime)
                .setTestReadWrite(testReadWrite)
                .setTestYsqlshConnectivity(testYsqlshConnectivity)
                .setTestCqlshConnectivity(testCqlshConnectivity)
                .setUniverseUuid(params.universe.getUniverseUUID())
                .setEarlyoomEnabled(earlyoomEnabled)
                .setTopKOtherProcesses(topKOtherProcesses)
                .setTopKMemThresholdPercent(topKMemThresholdPercent)
                .setPostgresPssCollectionIntervalSecs(postgresPssCollectionIntervalSecs)
                .setCheckTHP(checkTHP)
                .setNodeDetails(nodeDetails);
        if (nodeDetails.isMaster) {
          nodeInfo
              .setMasterIndex(masterIndex++)
              .setMasterHttpPort(nodeDetails.masterHttpPort)
              .setMasterRpcPort(nodeDetails.masterRpcPort);
        }
        if (nodeDetails.isTserver) {
          nodeInfo
              .setTserverIndex(tserverIndex++)
              .setTserverHttpPort(nodeDetails.tserverHttpPort)
              .setTserverRpcPort(nodeDetails.tserverRpcPort);
        }
        if (provider.getCloudCode() == Common.CloudType.kubernetes) {
          nodeInfo.setK8s(true);
        } else {
          nodeInfo.setDataMountPoints(
              getDataMountPoints(userIntent, nodeDetails, provider.getCloudCode()));
        }
        Map<String, String> tserverGflags =
            GFlagsUtil.getGFlagsForNode(
                nodeDetails, UniverseTaskBase.ServerType.TSERVER, cluster, details.clusters);
        if (tserverGflags.containsKey("ssl_protocols")) {
          nodeInfo.setSslProtocol(tserverGflags.get("ssl_protocols"));
        }
        if (nodeInfo.enableYSQL && nodeDetails.isYsqlServer) {
          nodeInfo.setYsqlPort(nodeDetails.ysqlServerRpcPort);
          nodeInfo.setYsqlServerHttpPort(nodeDetails.ysqlServerHttpPort);
          if (nodeInfo.enableConnectionPooling) {
            nodeInfo.setInternalYsqlPort(nodeDetails.internalYsqlServerRpcPort);
          }
        }
        if (nodeInfo.enableYCQL && nodeDetails.isYqlServer) {
          nodeInfo.setYcqlPort(nodeDetails.yqlServerRpcPort);
        }
        if (nodeInfo.enableYEDIS && nodeDetails.isRedisServer) {
          nodeInfo.setRedisPort(nodeDetails.redisServerRpcPort);
        }

        // Skip clock check for k8s.
        if (!provider.getCode().equals(CloudType.kubernetes.toString())) {
          nodeInfo.setCheckClock(true);
        }
        // Clock drift config values. Clock drift health checks are only run for non-k8s universes
        // and if they are enabled.
        if (!provider.getCode().equals(CloudType.kubernetes.toString())
            && confGetter.getConfForScope(params.universe, UniverseConfKeys.healthCheckTimeDrift)) {
          nodeInfo.setCheckTimeDrift(true);
          nodeInfo.setTimeDriftWrnThreshold(
              confGetter.getConfForScope(
                  params.universe, UniverseConfKeys.healthCheckTimeDriftWrnThreshold));
          nodeInfo.setTimeDriftErrThreshold(
              confGetter.getConfForScope(
                  params.universe, UniverseConfKeys.healthCheckTimeDriftErrThreshold));
          nodeInfo.setClockSyncServiceRequired(
              confGetter.getConfForScope(
                  params.universe, UniverseConfKeys.healthCheckClockSyncServiceRequired));
        } else {
          nodeInfo.setClockSyncServiceRequired(false);
          nodeInfo.setCheckTimeDrift(false);
        }
        if (params.universe.isYbcEnabled()) {
          nodeInfo
              .setEnableYbc(true)
              .setYbcPort(
                  params.universe.getUniverseDetails().communicationPorts.ybControllerrRpcPort)
              .setYbcDir(
                  nodeInfo.isK8s()
                      ? String.format(
                          CommonUtils.DEFAULT_YBC_DIR,
                          GFlagsUtil.getCustomTmpDirectory(
                              confGetter, nodeDetails, params.universe))
                      : nodeInfo.getYbHomeDir());
        }
        // Check if any export is currently enabled in the universe, or the Aeon pipeline, which
        // only VM collectors run so far.
        if (params.universe.getUniverseDetails().otelCollectorEnabled) {
          AuditLogConfig auditLogConfig = cluster.userIntent.auditLogConfig;
          QueryLogConfig queryLogConfig = cluster.userIntent.queryLogConfig;
          MetricsExportConfig metricsExportConfig = cluster.userIntent.metricsExportConfig;
          if (OtelCollectorUtil.isAuditLogExportEnabledInUniverse(auditLogConfig)
              || OtelCollectorUtil.isQueryLogExportEnabledInUniverse(queryLogConfig)
              || OtelCollectorUtil.isMetricsExportEnabledInUniverse(metricsExportConfig)
              || (!nodeInfo.isK8s() && aeonMetricsExport.isOn(params.universe))) {
            nodeInfo.setOtelCollectorEnabled(true);
            nodeInfo.setOtelCollectorInstalled(
                nodeInfo.isK8s()
                    ? nodeDetails.isTserver
                    : nodeDetails.isMaster || nodeDetails.isTserver);
          }
        }
        nodeInfo.setClockboundEnabled(
            params.universe.getUniverseDetails().getPrimaryCluster().userIntent.isUseClockbound());
        nodeInfo.setYbdbInbuiltYbc(
            params
                .universe
                .getUniverseDetails()
                .getPrimaryCluster()
                .userIntent
                .isUseYbdbInbuiltYbc());
        nodeMetadata.add(nodeInfo);
      }
    }

    if (!isShutdown()) {
      uploadHealthScriptsToNodes(params.universe, nodeMetadata);
    }

    // If last check had errors, set the flag to send an email. If this check will have an error,
    // we would send an email anyway, but if this check shows a healthy universe, let's send an
    // email about it.
    HealthCheck lastCheck = HealthCheck.getLatest(params.universe.getUniverseUUID());
    boolean lastCheckHadErrors = lastCheck != null && lastCheck.hasError();

    // Exit without calling script if the universe is in the "updating" state.
    // Doing the check before the Python script is executed.
    if (!canHealthCheckUniverse(params.universe.getUniverseUUID()) || isShutdown()) {
      return;
    }

    List<NodeData> nodeReports = checkNodes(params, nodeMetadata);
    addUnexpectedServersChecks(nodeReports, nodeMetadata, params);

    Details fullReport =
        new Details()
            .setTimestampIso(startTime)
            .setYbVersion(details.getPrimaryCluster().userIntent.ybSoftwareVersion)
            .setData(nodeReports)
            .setHasError(nodeReports.stream().anyMatch(NodeData::getHasError))
            .setHasWarning(nodeReports.stream().anyMatch(NodeData::getHasWarning));
    Details healthCheckReport = removeMetricOnlyChecks(fullReport);

    // Checking the interruption necessity after the Python script finished.
    // It is not needed to analyze results if the universe has the "update in
    // progress" state.
    if (!canHealthCheckUniverse(params.universe.getUniverseUUID()) || isShutdown()) {
      return;
    }

    long durationMs = System.currentTimeMillis() - startTime.getTime();
    boolean sendMailAlways = (params.shouldSendStatusUpdate || lastCheckHadErrors);

    processMetrics(params.customer, params.universe, fullReport);

    log.info(
        "Health check for universe {} reported {}. [ {} ms ]",
        params.universe.getName(),
        (healthCheckReport.getHasError() ? "errors" : "success"),
        durationMs);
    if (healthCheckReport.getHasError()) {
      List<NodeData> failedChecks =
          healthCheckReport.getData().stream().filter(NodeData::getHasError).toList();
      log.warn(
          "Following checks failed for universe {}:\n{}",
          params.universe.getName(),
          failedChecks.stream()
              .map(NodeData::toHumanReadableString)
              .collect(Collectors.joining("\n")));
    }

    if (!params.onlyMetrics) {
      if (sendEmailReport(
          params.customer,
          params.universe,
          params.emailDestinations,
          sendMailAlways,
          params.reportOnlyErrors,
          healthCheckReport)) {
        metricService.setOkStatusMetric(
            buildMetricTemplate(PlatformMetrics.HEALTH_CHECK_NOTIFICATION_STATUS, params.universe));
      }

      HealthCheck.addAndPrune(
          params.universe.getUniverseUUID(), params.universe.getCustomerId(), healthCheckReport);
    }

    metricService.setOkStatusMetric(
        buildMetricTemplate(PlatformMetrics.HEALTH_CHECK_STATUS, params.universe));
  }

  private void addUnexpectedServersChecks(
      List<NodeData> nodeReports, List<NodeInfo> nodeMetadata, CheckSingleUniverseParams params) {
    Set<String> checkedNodeIps =
        nodeMetadata.stream().map(n -> n.nodeHost).collect(Collectors.toSet());
    CheckClusterConsistency.CheckResult checkResult =
        clusterConsistencyChecker.getUniverseCheckResult(params.universe.getUniverseUUID());
    log.debug("Found check result: {}", checkResult);
    if (checkResult != null) {
      if (checkResult.getCheckTimestamp() + healthCheckIntervalMs() * 2
          < System.currentTimeMillis()) {
        log.error(
            "Consistency check is too old ({}), ignoring",
            new Date(checkResult.getCheckTimestamp()));
        return;
      }
      for (String ip :
          Sets.union(checkResult.getUnknownMasterIps(), checkResult.getUnknownTserverIps())) {
        NodeDetails nodeDetails = params.universe.getNodeByAnyIP(ip);
        if (nodeDetails != null && checkedNodeIps.contains(nodeDetails.cloudInfo.private_ip)) {
          continue;
        }
        log.debug("Found ip with master/tserver running: {} node {}", ip, nodeDetails);
        NodeData nodeData =
            new NodeData()
                .setHasError(true)
                .setHasWarning(false)
                .setMetricsOnly(false)
                .setMessage(UNEXPECTED_PROCESSES_CHECK)
                .setNode(nodeDetails != null ? nodeDetails.cloudInfo.private_ip : ip);
        if (nodeDetails != null) {
          nodeData.setNodeName(nodeDetails.getNodeName());
          List<NodeInstance> nodeInstances =
              NodeInstance.listByUuids(Collections.singletonList(nodeDetails.azUuid));
          if (nodeInstances.size() > 0) {
            nodeData.setNodeIdentifier(nodeInstances.get(0).getDetails().instanceName);
          } else {
            nodeData.setNodeIdentifier(StringUtils.EMPTY);
          }
        } else {
          nodeData.setNodeName(ip);
        }
        List<String> details = new ArrayList<>();
        List<Details.Metric> metrics = new ArrayList<>();
        if (checkResult.getUnknownTserverIps().contains(ip)) {
          metrics.add(unexpectedProcessRunning(false, params.universe));
          details.add("Tserver heartbeating to master");
        }
        if (checkResult.getUnknownMasterIps().contains(ip)) {
          metrics.add(unexpectedProcessRunning(true, params.universe));
          details.add("Master in raft group");
        }
        nodeData.setMetrics(metrics);
        nodeData.setDetails(details);
        nodeReports.add(nodeData);
      }
    }
  }

  private Details.Metric unexpectedProcessRunning(boolean master, Universe universe) {
    String processName = master ? "Master" : "Tserver";
    return new Details.Metric()
        .setName(String.format("yb_node_unexpected_%s_running", processName.toLowerCase()))
        .setHelp(String.format("%s is running on node (but should not)", processName))
        .setValues(
            Collections.singletonList(
                new Details.MetricValue()
                    .setValue(1d)
                    .setLabels(
                        Collections.singletonList(
                            new Details.MetricLabel()
                                .setName("universe_uuid")
                                .setValue(universe.getUniverseUUID().toString())))));
  }

  private List<NodeData> checkNodes(CheckSingleUniverseParams params, List<NodeInfo> nodes) {
    // Check if it should log the output of the command.
    Universe universe = params.universe;
    boolean shouldLogOutput =
        confGetter.getConfForScope(universe, UniverseConfKeys.healthLogOutput);
    int nodeCheckTimeoutSec =
        confGetter.getConfForScope(universe, UniverseConfKeys.nodeCheckTimeoutSec);

    boolean ddlAtomicityCheckEnabled =
        confGetter.getConfForScope(universe, UniverseConfKeys.ddlAtomicityCheckEnabled);
    String nodeToRunDdlAtomicityCheck = null;
    String masterLeaderUrl = null;

    UserIntent userIntent = universe.getUniverseDetails().getPrimaryCluster().userIntent;
    if (ddlAtomicityCheckEnabled && userIntent.enableYSQL) {
      int ddlAtomicityIntervalSec =
          confGetter.getConfForScope(universe, UniverseConfKeys.ddlAtomicityIntervalSec);
      nodeCheckTimeoutSec =
          confGetter.getConfForScope(universe, UniverseConfKeys.nodeCheckTimeoutDdlSec);

      Instant lastDdlAtomicitySuccessfulCheckTimestamp =
          ddlAtomicitySuccessfulCheckTimestamp.get(universe.getUniverseUUID());
      String ybDbRelease = userIntent.ybSoftwareVersion;
      boolean ddlAtomicityCheckSupported =
          CommonUtils.isReleaseBetween(DDL_ATOMICITY_CHECK_RELEASE, "2.19.0.0-b0", ybDbRelease)
              || CommonUtils.isReleaseEqualOrAfter(
                  DDL_ATOMICITY_CHECK_PREVIEW_RELEASE, ybDbRelease);
      if (ddlAtomicityCheckSupported
          && !params.onlyMetrics
          && (lastDdlAtomicitySuccessfulCheckTimestamp == null
              || lastDdlAtomicitySuccessfulCheckTimestamp
                  .plus(ddlAtomicityIntervalSec, ChronoUnit.SECONDS)
                  .isBefore(Instant.now()))) {
        // We should schedule DDL atomicity check.
        NodeDetails masterLeader = universe.getMasterLeaderNode();
        if (masterLeader != null) {
          NodeDetails nodeToRun = CommonUtils.getServerToRunYsqlQuery(universe);
          boolean isK8s =
              nodes.stream()
                  .filter(ni -> ni.getNodeName().equals(masterLeader.getNodeName()))
                  .map(NodeInfo::isK8s)
                  .findFirst()
                  .orElse(false);
          // For now we don't enable HTTPS for K8S DB nodes.
          // Fix that once we start doing that.
          boolean httpsEnabledUI =
              !isK8s
                  && universe
                      .getConfig()
                      .getOrDefault(Universe.HTTPS_ENABLED_UI, "false")
                      .equals("true");
          masterLeaderUrl =
              (httpsEnabledUI ? "https" : "http")
                  + "://"
                  + masterLeader.cloudInfo.private_ip
                  + ":"
                  + masterLeader.masterHttpPort;
          nodeToRunDdlAtomicityCheck = nodeToRun.getNodeName();
        }
      }
    }
    boolean disableNodeAgentHealthChecker =
        confGetter.getGlobalConf(GlobalConfKeys.nodeAgentHealthCheckerDisabled);
    int scheduleIntervalSecs = (int) (healthCheckIntervalMs() / 1000);
    int idleScheduleTimeoutSecs = 2 * scheduleIntervalSecs;
    // Shared floor for this cycle so every node returns a result from the same window
    // (cycle start minus one schedule interval) or waits for its next tick.
    long minResultEpochSecs = Math.max(1L, Instant.now().getEpochSecond() - scheduleIntervalSecs);
    Map<String, CompletableFuture<Details>> nodeChecks = new HashMap<>();
    for (NodeInfo nodeInfo : nodes) {
      NodeCheckContext context =
          new NodeCheckContext().setLogOutput(shouldLogOutput).setTimeoutSec(nodeCheckTimeoutSec);
      context.setDisableNodeAgentHealthChecker(disableNodeAgentHealthChecker);
      context.setNodeAgentCheckerScheduleIntervalSecs(scheduleIntervalSecs);
      context.setNodeAgentCheckerIdleTimeoutSecs(idleScheduleTimeoutSecs);
      context.setNodeAgentCheckerMinResultEpochSecs(minResultEpochSecs);
      context.setRunImmediately(params.runImmediately);
      if (nodeInfo.getNodeName().equals(nodeToRunDdlAtomicityCheck)) {
        context.setDdlAtomicityCheck(true);
        context.setMasterLeaderUrl(masterLeaderUrl);
      }
      nodeChecks.put(
          nodeInfo.getNodeName(),
          CompletableFuture.supplyAsync(
              () -> checkNode(universe, nodeInfo, context), nodeExecutor));
    }

    List<NodeData> result = new ArrayList<>();

    for (NodeInfo nodeInfo : nodes) {
      NodeData nodeStatus =
          new NodeData()
              .setNode(nodeInfo.nodeHost)
              .setNodeName(nodeInfo.nodeName)
              .setNodeIdentifier(nodeInfo.nodeIdentifier)
              .setMessage("Node")
              .setTimestampIso(new Date());
      try {
        CompletableFuture<Details> future = nodeChecks.get(nodeInfo.getNodeName());
        result.addAll(future.get().getData());
        result.add(
            nodeStatus
                .setDetails(Collections.singletonList("Node check succeeded"))
                // We do not want this check to be displayed, unless node check fails.
                .setMetricsOnly(true)
                .setHasError(false));
      } catch (Exception e) {
        // In case error comes from python script - we're getting python wrapper output.
        // Let's remove it for readability
        String message = e.getMessage();
        if (StringUtils.isNotBlank(message) && message.contains(PYTHON_WRAPPER_OUTPUT_PREFIX)) {
          message =
              message
                  .substring(
                      message.lastIndexOf(PYTHON_WRAPPER_OUTPUT_PREFIX)
                          + PYTHON_WRAPPER_OUTPUT_PREFIX.length())
                  .trim();
        }
        log.warn(
            "Error occurred while performing health check for node "
                + nodeInfo.getNodeName()
                + ":"
                + message);
        result.add(
            nodeStatus
                .setDetails(Collections.singletonList("Node check failed: " + message))
                .setHasError(true));
      }
    }

    return result;
  }

  private Details checkNode(
      Universe universe, NodeInfo nodeInfo, NodeCheckContext nodeCheckContext) {
    ShellProcessContext context =
        ShellProcessContext.builder()
            .logCmdOutput(nodeCheckContext.isLogOutput())
            .traceLogging(true)
            .timeoutSecs(nodeCheckContext.getTimeoutSec())
            .build();
    // Ensure the node has the up-to-date metrics/health scripts before running the check. This is
    // idempotent with the pre-check upload done in checkSingleUniverse (a cache hit here is a
    // no-op).
    maybeUploadNodeScripts(universe, nodeInfo, context);
    String scriptPath = getNodeHealthScriptPath(nodeInfo);
    List<String> commandToRun = new ArrayList<>();
    commandToRun.add(scriptPath);
    if (nodeCheckContext.ddlAtomicityCheck) {
      commandToRun.add("--ddl_atomicity_check=true");
      commandToRun.add("--master_leader_url=" + nodeCheckContext.getMasterLeaderUrl());
    }
    if (!universe.getUniverseDetails().getPrimaryCluster().userIntent.useSystemd) {
      commandToRun.add("--cronbased");
    }

    // --yba_ynp_version doubles as the on switch for the node's YNP version check - the script
    // skips the check without it. That has to be all-or-nothing rather than skew-only, because the
    // check also publishes yb_node_ynp_version == 0 for a node with no version file, and the
    // YNP_VERSION_SKEW alert fires on that independently of any skew.
    String ybaYnpVersion = null;
    if (!nodeInfo.isK8s() && confGetter.getGlobalConf(GlobalConfKeys.enableYnpVersionCheck)) {
      Object ynpVersion =
          configHelper.getConfig(ConfigHelper.ConfigType.YugawareMetadata).get("ynp_version");
      if (ynpVersion != null) {
        ybaYnpVersion = ynpVersion.toString();
      } else {
        log.warn("YNP version not found in YugawareMetadata, skipping YNP version check");
      }
    }
    if (ybaYnpVersion != null) {
      commandToRun.add("--yba_ynp_version=" + ybaYnpVersion);
    }
    if (nodeInfo.isK8s() || nodeCheckContext.isDisableNodeAgentHealthChecker()) {
      ShellResponse response =
          nodeUniverseManager
              .runCommand(
                  NodeUniverseContext.of(universe, nodeInfo.getNodeDetails(), context),
                  commandToRun)
              .processErrors();

      return parseNodeReport(universe, nodeInfo, response.extractRunCommandOutput());
    } else {
      HealthCheckInput.Builder healthCheckInputBldr = HealthCheckInput.newBuilder();
      healthCheckInputBldr.setYbHomeDir(nodeInfo.getYbHomeDir());
      healthCheckInputBldr.setRunTimeoutSec(nodeCheckContext.getTimeoutSec());
      healthCheckInputBldr.setScheduleIntervalSec(
          nodeCheckContext.getNodeAgentCheckerScheduleIntervalSecs());
      healthCheckInputBldr.setIdleTimeoutSec(nodeCheckContext.getNodeAgentCheckerIdleTimeoutSecs());
      healthCheckInputBldr.setMinResultEpochSecs(
          nodeCheckContext.getNodeAgentCheckerMinResultEpochSecs());
      healthCheckInputBldr.setDdlAtomicityCheck(nodeCheckContext.ddlAtomicityCheck);
      if (!StringUtils.isBlank(nodeCheckContext.getMasterLeaderUrl())) {
        healthCheckInputBldr.setMasterLeaderUrl(nodeCheckContext.getMasterLeaderUrl());
      }
      if (ybaYnpVersion != null) {
        healthCheckInputBldr.setYbaYnpVersion(ybaYnpVersion);
      }
      healthCheckInputBldr.setGenerationId(
          generateGenerationId(universe, nodeInfo, nodeCheckContext));
      NodeAgent nodeAgent = nodeAgentClient.getAndUpgradeOrThrow(nodeInfo.getNodeHost());
      HealthCheckOutput healthCheckOutput =
          nodeAgentClient.runOrGetHealthCheck(
              nodeAgent,
              healthCheckInputBldr.build(),
              Util.DEFAULT_YB_SSH_USER,
              Duration.ofSeconds(nodeCheckContext.getTimeoutSec()));
      if (healthCheckOutput.hasError()) {
        throw new RuntimeException(
            "Health check failed for node "
                + nodeInfo.getNodeName()
                + ": "
                + healthCheckOutput.getError().getMessage());
      }
      return parseNodeReport(universe, nodeInfo, healthCheckOutput.getReportJson());
    }
  }

  private Details parseNodeReport(Universe universe, NodeInfo nodeInfo, String reportJson) {
    JsonNode report = Json.parse(reportJson);
    JsonNode fingerprint = report.path(SCRIPT_FINGERPRINT_FIELD);
    if (report instanceof ObjectNode) {
      ((ObjectNode) report).remove(SCRIPT_FINGERPRINT_FIELD);
    }
    Pair<UUID, String> nodeKey = new Pair<>(universe.getUniverseUUID(), nodeInfo.getNodeName());
    UploadedScripts uploaded = uploadedScripts.get(nodeKey);
    // Scripts from a YBA without fingerprints don't report one; they were replaced when this YBA
    // started.
    if (uploaded != null
        && fingerprint.isTextual()
        && !fingerprint.asText().equals(uploaded.getFingerprint())) {
      log.warn(
          "Node {} of universe {} runs health scripts other than the ones uploaded, uploading"
              + " them again",
          nodeInfo.getNodeName(),
          universe.getUniverseUUID());
      uploadedScripts.remove(nodeKey, uploaded);
    }
    return Json.fromJson(report, Details.class);
  }

  // Stable generation from schedule-relevant params. A change forces reschedule;
  // identical params reuse the running schedule and its cache. On-demand trigger uses a
  // fresh generation so the agent cannot return a previously cached report. Each upload
  // changes it too, since the agent runs a copy of the script made when it reschedules.
  private String generateGenerationId(
      Universe universe, NodeInfo nodeInfo, NodeCheckContext nodeCheckContext) {
    if (nodeCheckContext.isRunImmediately()) {
      return UUID.randomUUID().toString();
    }
    return Integer.toString(
        Objects.hash(
            uploadedScripts.get(new Pair<>(universe.getUniverseUUID(), nodeInfo.getNodeName())),
            nodeInfo.hashCode(),
            nodeCheckContext.getTimeoutSec(),
            nodeCheckContext.getNodeAgentCheckerScheduleIntervalSecs(),
            nodeCheckContext.getNodeAgentCheckerIdleTimeoutSecs(),
            nodeCheckContext.ddlAtomicityCheck));
  }

  private String getNodeHealthScriptPath(NodeInfo nodeInfo) {
    return Paths.get(
            (nodeInfo.isK8s() ? KubernetesTaskBase.K8S_NODE_YW_DATA_DIR : nodeInfo.getYbHomeDir()),
            "/bin/node_health.py")
        .toString();
  }

  private void maybeUploadNodeScripts(
      Universe universe, NodeInfo nodeInfo, ShellProcessContext context) {
    Pair<UUID, String> nodeKey = new Pair<>(universe.getUniverseUUID(), nodeInfo.getNodeName());
    // Skip the metrics-collection script for k8s as no one will call it on a k8s pod.
    String collectMetricsScript =
        nodeInfo.isK8s()
            ? ""
            : collectMetricsTemplate.get().replace("{{YB_HOME_DIR}}", nodeInfo.ybHomeDir);
    String nodeHealthScript =
        nodeHealthTemplate
            .get()
            .replace("{{NODE_INFO}}", Json.toJson(nodeInfo).toString())
            .replace(
                "{{TMP_DIR}}",
                GFlagsUtil.getCustomTmpDirectory(confGetter, nodeInfo.nodeDetails, universe));
    String fingerprint = DigestUtils.sha256Hex(collectMetricsScript + nodeHealthScript);
    UploadedScripts uploaded = uploadedScripts.get(nodeKey);
    if (uploaded != null && uploaded.getFingerprint().equals(fingerprint)) {
      return;
    }
    // A changed NodeInfo can also mean the node IP changed (node name reused for a fresh
    // underlying node).
    if (!nodeInfo.isK8s()) {
      log.info("Uploading metrics collection script to node {}", nodeInfo.getNodeName());
      nodeUniverseManager.uploadFileToNode(
          NodeUniverseContext.of(universe, nodeInfo.nodeDetails, context),
          writeScript(
              "collect_metrics_" + universe.getUniverseUUID() + "_" + nodeInfo.nodeUuid,
              ".sh",
              collectMetricsScript),
          nodeInfo.getYbHomeDir() + "/bin/collect_metrics.sh",
          SCRIPT_PERMISSIONS);
    }

    log.info("Uploading health check script to node {}", nodeInfo.getNodeName());
    nodeUniverseManager.uploadFileToNode(
        NodeUniverseContext.of(universe, nodeInfo.nodeDetails, context),
        writeScript(
            "node_health_" + universe.getUniverseUUID() + "_" + nodeInfo.nodeUuid,
            ".py",
            nodeHealthScript.replace("{{SCRIPT_FINGERPRINT}}", fingerprint)),
        getNodeHealthScriptPath(nodeInfo),
        SCRIPT_PERMISSIONS);

    // Only record the node as up to date after both uploads succeeded, so a failed upload is
    // retried on the next cycle.
    uploadedScripts.put(nodeKey, new UploadedScripts(fingerprint, uploadCounter.incrementAndGet()));
  }

  /**
   * Refreshes the health/metrics scripts on all given nodes in parallel, isolating per-node
   * failures so one unreachable node does not block the others. Intended to run every health-check
   * cycle regardless of whether the universe is busy with a task.
   */
  private void uploadHealthScriptsToNodes(Universe universe, List<NodeInfo> nodes) {
    boolean shouldLogOutput =
        confGetter.getConfForScope(universe, UniverseConfKeys.healthLogOutput);
    int nodeCheckTimeoutSec =
        confGetter.getConfForScope(universe, UniverseConfKeys.nodeCheckTimeoutSec);
    ShellProcessContext context =
        ShellProcessContext.builder()
            .logCmdOutput(shouldLogOutput)
            .traceLogging(true)
            .timeoutSecs(nodeCheckTimeoutSec)
            .build();
    List<CompletableFuture<Void>> uploads = new ArrayList<>();
    for (NodeInfo nodeInfo : nodes) {
      uploads.add(
          CompletableFuture.runAsync(
              () -> {
                try {
                  maybeUploadNodeScripts(universe, nodeInfo, context);
                } catch (Exception e) {
                  log.warn(
                      "Failed to refresh health scripts on node {} of universe {}: {}",
                      nodeInfo.getNodeName(),
                      universe.getUniverseUUID(),
                      e.getMessage());
                }
              },
              nodeExecutor));
    }
    for (CompletableFuture<Void> upload : uploads) {
      try {
        upload.get();
      } catch (Exception e) {
        // Individual node failures are already logged above; nothing else to do here.
      }
    }
  }

  private static Metric lastCompletedTimeMetric(CheckSingleUniverseParams params) {
    return buildMetricTemplate(
        PlatformMetrics.HEALTH_CHECK_LAST_COMPLETED_TIME_SEC,
        params.customer,
        params.universe,
        HEALTH_CHECK_PROGRESS_METRIC_EXPIRY_SEC);
  }

  // The same key as above, from what is known before the universe is loaded; a completed check
  // replaces the labels with the full set.
  private static Metric lastCompletedTimeMetric(
      Customer customer, UUID universeUuid, String universeName) {
    return buildMetricTemplate(
            PlatformMetrics.HEALTH_CHECK_LAST_COMPLETED_TIME_SEC,
            customer,
            HEALTH_CHECK_PROGRESS_METRIC_EXPIRY_SEC)
        .setSourceUuid(universeUuid)
        .setLabel(KnownAlertLabels.UNIVERSE_UUID, universeUuid.toString())
        .setLabel(KnownAlertLabels.UNIVERSE_NAME, universeName)
        .setLabel(KnownAlertLabels.SOURCE_UUID, universeUuid.toString())
        .setLabel(KnownAlertLabels.SOURCE_NAME, universeName)
        .setLabel(KnownAlertLabels.SOURCE_TYPE, "universe");
  }

  private void setHealthCheckFailedMetric(Customer customer, Universe universe) {
    // Remove old metrics and create only health check failed.
    MetricFilter toClean =
        metricSourceKeysFilterWithHealthScriptMetrics(customer, universe, HEALTH_CHECK_METRICS);
    Metric healthCheckFailed =
        buildMetricTemplate(PlatformMetrics.HEALTH_CHECK_STATUS, universe).setValue(0.0);
    metricService.cleanAndSave(Collections.singletonList(healthCheckFailed), toClean);
  }

  private String readTemplate(String resource) {
    try (InputStream templateStream = environment.resourceAsStream(resource)) {
      return IOUtils.toString(templateStream, StandardCharsets.UTF_8);
    } catch (IOException e) {
      throw new RuntimeException("Failed to read " + resource, e);
    }
  }

  private String writeScript(String prefix, String suffix, String content) {
    try {
      Path path = fileHelperService.createTempFile(prefix, suffix);
      Files.writeString(path, content);
      return path.toString();
    } catch (IOException e) {
      throw new RuntimeException("Failed to write " + prefix + suffix, e);
    }
  }

  /** The upload ID tells uploads of the same content apart, so each one reschedules the agent. */
  @Value
  private static class UploadedScripts {
    String fingerprint;
    long uploadId;
  }

  private MetricFilter metricSourceKeysFilterWithHealthScriptMetrics(
      Customer customer, Universe universe, List<PlatformMetrics> metrics) {
    Set<String> allMetricNames = new HashSet<>(healthScriptMetrics);
    allMetricNames.addAll(metrics.stream().map(PlatformMetrics::getMetricName).toList());
    List<MetricSourceKey> metricSourceKeys =
        allMetricNames.stream()
            .map(
                metricName ->
                    MetricSourceKey.builder()
                        .customerUuid(customer.getUuid())
                        .name(metricName)
                        .sourceUuid(universe.getUniverseUUID())
                        .build())
            .toList();
    return MetricFilter.builder().sourceKeys(metricSourceKeys).build();
  }

  @VisibleForTesting
  static boolean canHealthCheckUniverse(UUID universeUUID) {
    // Read the current state from the database, since a task may have started since the check
    // loaded the universe. Only the fields that tell whether it is busy are read.
    Optional<Boolean> busyByTask = Universe.isUniverseBusyByTask(universeUUID);
    if (busyByTask.isEmpty()) {
      log.warn(
          "Cancelling universe "
              + universeUUID
              + " health-check, the universe not found or empty universe details.");
      return false;
    }

    if (busyByTask.get()) {
      log.warn("Cancelling universe " + universeUUID + " health-check, some task is in progress.");
      return false;
    }
    return true;
  }

  @Data
  @Accessors(chain = true)
  public static class NodeInfo {
    private int masterIndex = -1;
    private int tserverIndex = -1;
    private boolean isK8s = false;
    private String ybHomeDir;
    private String ybcDir = "";
    private String nodeHost;
    private String nodeName;
    private UUID nodeUuid;
    private String nodeIdentifier = "";
    private String ybSoftwareVersion = null;
    private boolean enableTls = false;
    private boolean enableTlsClient = false;
    private boolean rootAndClientRootCASame = true;
    private String sslProtocol = "";
    private boolean enableYSQL = false;
    private boolean enableConnectionPooling = false;
    private boolean enableYCQL = false;
    private boolean enableYSQLAuth = false;
    private int ysqlPort = 5433;
    private int internalYsqlPort = 6433;
    private int ycqlPort = 9042;
    private boolean enableYEDIS = false;
    private int redisPort = 6379;
    private int masterHttpPort = 7000;
    private int tserverHttpPort = 9000;
    private int masterRpcPort = 7100;
    private int tserverRpcPort = 9100;
    private int ysqlServerHttpPort = 13000;

    // Clock and drift check values will get overridden.
    private boolean checkClock = false;
    private boolean checkTimeDrift = true;
    private int timeDriftWrnThreshold = 200;
    private int timeDriftErrThreshold = 400;

    private Long nodeStartTime = null;
    private boolean testReadWrite = true;
    private boolean testYsqlshConnectivity = true;
    private boolean testCqlshConnectivity = true;
    private boolean enableYbc = false;
    private int ybcPort = 18018;
    private UUID universeUuid;
    private boolean otelCollectorEnabled = false;
    private boolean otelCollectorInstalled = false;
    private boolean clockSyncServiceRequired = true;
    private boolean clockboundEnabled = false;

    private int topKOtherProcesses;
    private int topKMemThresholdPercent;
    private int postgresPssCollectionIntervalSecs;
    private boolean checkTHP;
    private boolean ybdbInbuiltYbc = false;
    @JsonIgnore @EqualsAndHashCode.Exclude private NodeDetails nodeDetails;
    private boolean earlyoomEnabled = false;
    private List<String> dataMountPoints = new ArrayList<>();
  }

  @Data
  @Accessors(chain = true)
  private static class NodeCheckContext {
    private boolean logOutput;
    private int timeoutSec;
    private boolean ddlAtomicityCheck;
    private String masterLeaderUrl;
    private boolean disableNodeAgentHealthChecker;
    private int nodeAgentCheckerScheduleIntervalSecs;
    private int nodeAgentCheckerIdleTimeoutSecs;
    private long nodeAgentCheckerMinResultEpochSecs;
    private boolean runImmediately;
  }

  // Parses like NodeAgentRpcPayload.getMountPoints: a blank or untrimmed entry would be read as a
  // relative path on the node, and its ballast reported as missing.
  @VisibleForTesting
  static List<String> getDataMountPoints(
      UserIntent userIntent, NodeDetails node, CloudType cloudType) {
    DeviceInfo deviceInfo = userIntent.evaluateDeviceInfoForNode(node);
    if (deviceInfo == null) {
      return Collections.emptyList();
    }
    if (StringUtils.isNotBlank(deviceInfo.mountPoints)) {
      return Arrays.stream(deviceInfo.mountPoints.split(","))
          .map(String::trim)
          .filter(s -> !s.isEmpty())
          .collect(Collectors.toList());
    }
    // On-prem disks are wherever the provider says, so there is nothing to guess from a count.
    if (deviceInfo.numVolumes == null || cloudType == CloudType.onprem) {
      return Collections.emptyList();
    }
    return IntStream.range(0, deviceInfo.numVolumes)
        .mapToObj(i -> "/mnt/d" + i)
        .collect(Collectors.toList());
  }

  private Details removeMetricOnlyChecks(Details details) {
    List<NodeData> nodeReports =
        details.getData().stream().filter(data -> !data.getMetricsOnly()).toList();
    return new Details()
        .setTimestampIso(details.getTimestampIso())
        .setYbVersion(details.getYbVersion())
        .setData(nodeReports)
        .setHasError(nodeReports.stream().anyMatch(NodeData::getHasError))
        .setHasWarning(nodeReports.stream().anyMatch(NodeData::getHasWarning));
  }
}
