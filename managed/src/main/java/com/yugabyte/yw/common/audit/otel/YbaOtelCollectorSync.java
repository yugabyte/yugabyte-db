// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.audit.otel;

import static com.yugabyte.yw.common.metrics.MetricService.buildMetricTemplate;

import com.fasterxml.jackson.databind.ObjectMapper;
import com.fasterxml.jackson.databind.SerializationFeature;
import com.google.common.annotations.VisibleForTesting;
import com.typesafe.config.Config;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.aeon.AeonIntegrationService;
import com.yugabyte.yw.common.aeon.AeonMetricsExport;
import com.yugabyte.yw.common.audit.otel.OtelCollectorConfigGenerator.YbaAeonExport;
import com.yugabyte.yw.common.audit.otel.OtelCollectorConfigGenerator.YbaLogExport;
import com.yugabyte.yw.common.audit.otel.OtelCollectorConfigGenerator.YbaLogFile;
import com.yugabyte.yw.common.audit.otel.OtelCollectorConfigGenerator.YbaLogFormat;
import com.yugabyte.yw.common.audit.otel.OtelCollectorConfigGenerator.YbaPrometheusSource;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.metrics.MetricService;
import com.yugabyte.yw.metrics.MetricUrlProvider;
import com.yugabyte.yw.models.AeonIntegration;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.PlatformMetrics;
import com.yugabyte.yw.models.helpers.aeon.AeonIngestKey;
import java.io.IOException;
import java.io.UncheckedIOException;
import java.net.URI;
import java.nio.charset.StandardCharsets;
import java.nio.file.AtomicMoveNotSupportedException;
import java.nio.file.DirectoryStream;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.nio.file.StandardCopyOption;
import java.nio.file.attribute.PosixFilePermissions;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.HashSet;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.Set;
import java.util.TreeMap;
import java.util.TreeSet;
import java.util.UUID;
import java.util.stream.Collectors;
import javax.annotation.Nullable;
import javax.inject.Inject;
import javax.inject.Singleton;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.lang3.StringUtils;

/**
 * Keeps the OpenTelemetry collector that runs next to YBA in line with what YBA exports from its
 * own Prometheus: for each universe registered with an Aeon integration, YBA's own series about the
 * universe and, on K8s, the pod CPU, memory and volume series YBA's Prometheus scrapes from the
 * cluster. The DB nodes' own collectors cannot see either. It also exports the logs of YBA and the
 * services next to it where {@link #LOG_EXPORT_KEY} is on.
 *
 * <p>The collector runs as a service of its own (the yba-installer otel-collector service, or the
 * yugaware chart's otel-collector container), and everything it needs is in {@link
 * #CONFIG_DIR_KEY}, which YBA owns:
 *
 * <ul>
 *   <li>{@code config.yml}: a pipeline per integration and one for logs, which the collector
 *       reloads when it changes. Absent when there is nothing to export, which stops the collector.
 *   <li>{@code targets/<integration>.json}: what the integration's pipeline federates, one target
 *       per universe and selector, which the collector rereads when it changes.
 *   <li>{@code secrets/<integration>.token}, {@code secrets/prometheus.password} and {@code
 *       secrets/log_export.password}: the integration's ingest key and the basic auth passwords of
 *       Prometheus and the logs endpoint, readable by YBA's user only.
 *   <li>{@code storage}: the collector's own, for how far it read each log file and what it has yet
 *       to send.
 * </ul>
 *
 * <p>The PA sync loop calls {@link #sync} once a tick. Only the HA leader exports metrics: a
 * standby's Prometheus holds the same universes' series. Both export their own logs, with or
 * without a customer. Log export is static config because a standby's runtime config is the
 * leader's.
 *
 * <p>The collector serves its own metrics on loopback ({@link #METRICS_PORT_KEY}), which YBA's
 * Prometheus scrapes as the {@code yba-otel-collector} job, so an alert can tell when it is
 * expected to run but doesn't.
 */
@Singleton
@Slf4j
public class YbaOtelCollectorSync {

  public static final String CONFIG_DIR_KEY = "yb.yba_otel_collector.config_dir";
  public static final String METRICS_PORT_KEY = "yb.yba_otel_collector.metrics_port";
  public static final String LOG_EXPORT_KEY = "yb.yba_otel_collector.log_export";

  static final String CONFIG_FILE = "config.yml";
  static final String TARGETS_DIR = "targets";
  static final String SECRETS_DIR = "secrets";
  static final String TOKEN_SUFFIX = ".token";
  static final String TARGETS_SUFFIX = ".json";
  static final String PROMETHEUS_PASSWORD_FILE = "prometheus.password";
  static final String LOG_EXPORT_PASSWORD_FILE = "log_export.password";
  static final String STORAGE_DIR = "storage";

  /** Matches the service name of managed YBAs' logs in Datadog. */
  static final String YBA_SERVICE = "yugaware";

  /** Written by EXPORT_FILE in logback.xml. */
  static final String YBA_LOG_FILES = "yba-export.json*";

  /** YBA's own series about the universe. xCluster's per-table status is not needed in Aeon. */
  static final String YBA_SERIES =
      "__name__=~\"ybp_.+|yb_node_.+\",__name__!=\"ybp_xcluster_table_status\"";

  /** The cAdvisor series YBA's Prometheus keeps, which carry the pod they are about. */
  static final String CADVISOR_SERIES = "__name__=~\"container_.+\"";

  /** The kubelet volume series YBA's Prometheus keeps, which carry the volume claim only. */
  static final String KUBELET_VOLUME_SERIES = "__name__=~\"kubelet_volume_stats_.+\"";

  private static final ObjectMapper TARGETS_MAPPER =
      new ObjectMapper().enable(SerializationFeature.INDENT_OUTPUT);

  private final Config config;
  private final RuntimeConfGetter confGetter;
  private final MetricUrlProvider metricUrlProvider;
  private final OtelCollectorConfigGenerator configGenerator;
  private final AeonIntegrationService aeonIntegrationService;
  private final AeonMetricsExport aeonMetricsExport;
  private final MetricService metricService;

  @Inject
  public YbaOtelCollectorSync(
      Config config,
      RuntimeConfGetter confGetter,
      MetricUrlProvider metricUrlProvider,
      OtelCollectorConfigGenerator configGenerator,
      AeonIntegrationService aeonIntegrationService,
      AeonMetricsExport aeonMetricsExport,
      MetricService metricService) {
    this.config = config;
    this.confGetter = confGetter;
    this.metricUrlProvider = metricUrlProvider;
    this.configGenerator = configGenerator;
    this.aeonIntegrationService = aeonIntegrationService;
    this.aeonMetricsExport = aeonMetricsExport;
    this.metricService = metricService;
  }

  /**
   * Writes what changed since the last call, and reports for each customer whether the collector is
   * expected to run for it. Where no collector runs next to YBA, such as a YBA run from source, the
   * config dir is unset: nothing is written and nothing is expected.
   */
  public void sync(boolean isFollower) {
    String dir = config.getString(CONFIG_DIR_KEY);
    Map<AeonIntegration, List<Universe>> exports =
        StringUtils.isBlank(dir) || isFollower ? Map.of() : exports();
    Config logExport = config.getConfig(LOG_EXPORT_KEY);
    boolean exportLogs = StringUtils.isNotBlank(dir) && logExport.getBoolean("enabled");
    if (exportLogs && StringUtils.isBlank(logExport.getString("endpoint"))) {
      log.error("{} is enabled without an endpoint; not exporting logs", LOG_EXPORT_KEY);
      exportLogs = false;
    }
    reportExpected(exports, exportLogs);
    if (StringUtils.isBlank(dir)) {
      return;
    }
    try {
      write(Paths.get(dir), exports, exportLogs ? logExport : null);
    } catch (IOException e) {
      throw new UncheckedIOException("Failed to write the YBA collector config in " + dir, e);
    }
  }

  /**
   * Sets {@code ybp_yba_otel_collector_expected_up} for every customer: 1 where the collector has
   * something to send for it. Logs count for every customer. The YBA OTel Collector Down alert
   * fires while it is 1 and YBA's Prometheus can't scrape the collector.
   */
  private void reportExpected(Map<AeonIntegration, List<Universe>> exports, boolean exportLogs) {
    Set<UUID> expected =
        exports.keySet().stream().map(AeonIntegration::getCustomerUUID).collect(Collectors.toSet());
    for (Customer customer : Customer.getAll()) {
      metricService.setMetric(
          buildMetricTemplate(PlatformMetrics.YBA_OTEL_COLLECTOR_EXPECTED_UP, customer),
          exportLogs || expected.contains(customer.getUuid()) ? 1 : 0);
    }
  }

  /** The universes each Aeon integration gets YBA's series for, by integration. */
  @VisibleForTesting
  Map<AeonIntegration, List<Universe>> exports() {
    Map<AeonIntegration, List<Universe>> exports = new LinkedHashMap<>();
    // enablePaOnlineMode is not checked: it gates setting up connected mode, and cannot be turned
    // off while an Aeon integration exists (EnablePaOnlineModeValidator).
    for (Customer customer : Customer.getAll()) {
      for (AeonIntegration integration : AeonIntegration.list(customer.getUuid())) {
        // Without a key, the pipeline could not send anything.
        if (integration.isDeleting() || integration.currentKey().isEmpty()) {
          continue;
        }
        // As the DB nodes do, unless YBA collects nothing from the universe. Unlike them, this
        // needs nothing from the universe's chart.
        List<Universe> universes =
            aeonIntegrationService.universesUsing(integration).stream()
                .filter(u -> !aeonMetricsExport.collectionLevel(u).isDisableCollection())
                .toList();
        if (!universes.isEmpty()) {
          exports.put(integration, universes);
        }
      }
    }
    return exports;
  }

  private void write(
      Path dir, Map<AeonIntegration, List<Universe>> exports, @Nullable Config logExport)
      throws IOException {
    Path configFile = dir.resolve(CONFIG_FILE);
    Path targetsDir = dir.resolve(TARGETS_DIR);
    Path secretsDir = dir.resolve(SECRETS_DIR);
    if (exports.isEmpty() && logExport == null) {
      // Stops the collector. Keeps its storage: without the read positions, turning log export back
      // on would send old logs again.
      if (Files.deleteIfExists(configFile)) {
        log.info("Nothing to export; removed {}", configFile);
      }
      removeAllBut(targetsDir, Set.of());
      removeAllBut(secretsDir, Set.of());
      return;
    }
    Files.createDirectories(targetsDir);
    createPrivateDirectory(secretsDir);

    YbaPrometheusSource source = exports.isEmpty() ? null : prometheusSource(secretsDir);
    List<YbaAeonExport> pipelines = new ArrayList<>();
    Set<String> targetFiles = new HashSet<>();
    Set<String> secretFiles = new HashSet<>();
    if (source != null && source.passwordFile() != null) {
      secretFiles.add(PROMETHEUS_PASSWORD_FILE);
    }
    for (Map.Entry<AeonIntegration, List<Universe>> export : exports.entrySet()) {
      AeonIntegration integration = export.getKey();
      String id = integration.getUuid().toString();
      Path tokenFile = secretsDir.resolve(id + TOKEN_SUFFIX);
      Path targetsFile = targetsDir.resolve(id + TARGETS_SUFFIX);
      // The key and targets before the config that refers to them.
      writeIfChanged(
          tokenFile, integration.currentKey().map(AeonIngestKey::getToken).orElseThrow(), true);
      writeIfChanged(
          targetsFile,
          TARGETS_MAPPER.writeValueAsString(
              targets(source, integration.getMetricsScrapeIntervalSec(), export.getValue())),
          false);
      secretFiles.add(tokenFile.getFileName().toString());
      targetFiles.add(targetsFile.getFileName().toString());
      pipelines.add(new YbaAeonExport(integration, targetsFile.toString(), tokenFile.toString()));
    }
    YbaLogExport logs = null;
    if (logExport != null) {
      Path password = secretsDir.resolve(LOG_EXPORT_PASSWORD_FILE);
      writeIfChanged(password, logExport.getString("password"), true);
      secretFiles.add(LOG_EXPORT_PASSWORD_FILE);
      logs = logExport(logExport, password, dir.resolve(STORAGE_DIR));
    }
    if (writeIfChanged(
        configFile,
        configGenerator.generateYbaCollectorConfig(
            source, config.getInt(METRICS_PORT_KEY), pipelines, logs),
        false)) {
      log.info(
          "Wrote {} to export YBA's series to Aeon integrations {} and the logs of {}",
          configFile,
          exports.keySet().stream().map(AeonIntegration::getUuid).toList(),
          logs == null ? List.of() : logs.files().stream().map(YbaLogFile::service).toList());
    }
    removeAllBut(targetsDir, targetFiles);
    removeAllBut(secretsDir, secretFiles);
  }

  private YbaLogExport logExport(Config logExport, Path passwordFile, Path storageDir) {
    List<YbaLogFile> files = new ArrayList<>();
    files.add(
        new YbaLogFile(
            YBA_SERVICE,
            Paths.get(config.getString("log.override.path"), YBA_LOG_FILES).toString(),
            YbaLogFormat.JSON));
    for (Config file : logExport.getConfigList("files")) {
      files.add(
          new YbaLogFile(
              file.getString("service"),
              file.getString("path"),
              YbaLogFormat.valueOf(file.getString("format").toUpperCase(Locale.ROOT))));
    }
    return new YbaLogExport(
        logExport.getString("endpoint"),
        logExport.getString("username"),
        passwordFile.toString(),
        storageDir.toString(),
        strings(logExport.getConfig("resource_attributes")),
        strings(logExport.getConfig("tags")),
        files);
  }

  /** Unwraps the root because keys may contain dots. Sorted, so the config file is stable. */
  private static Map<String, String> strings(Config settings) {
    Map<String, String> strings = new TreeMap<>();
    settings.root().unwrapped().forEach((key, value) -> strings.put(key, String.valueOf(value)));
    return strings;
  }

  /** YBA's Prometheus, and the file its basic auth password is written to if it takes one. */
  private YbaPrometheusSource prometheusSource(Path secretsDir) throws IOException {
    URI uri = URI.create(metricUrlProvider.getMetricsInternalUrl());
    String path = StringUtils.removeEnd(StringUtils.defaultString(uri.getPath()), "/");
    String address = uri.getHost() + ":" + (uri.getPort() > 0 ? uri.getPort() : 9090);
    String username = null;
    String passwordFile = null;
    if (confGetter.getGlobalConf(GlobalConfKeys.metricsAuth)) {
      username = confGetter.getGlobalConf(GlobalConfKeys.metricsAuthUsername);
      Path password = secretsDir.resolve(PROMETHEUS_PASSWORD_FILE);
      writeIfChanged(password, confGetter.getGlobalConf(GlobalConfKeys.metricsAuthPassword), true);
      passwordFile = password.toString();
    }
    return new YbaPrometheusSource(
        uri.getScheme(), address, path + "/federate", username, passwordFile);
  }

  /**
   * One file_sd target per universe and selector. Prometheus takes a target's {@code match[]}
   * parameter, scrape interval and timeout from its labels; the {@code universe_uuid} label is
   * added to the series that lack it, the K8s ones.
   */
  @VisibleForTesting
  static List<Map<String, Object>> targets(
      YbaPrometheusSource source, int intervalSec, List<Universe> universes) {
    List<Map<String, Object>> targets = new ArrayList<>();
    for (Universe universe : universes) {
      for (String selector : selectors(universe)) {
        Map<String, String> labels = new TreeMap<>();
        labels.put("__param_match[]", selector);
        labels.put("__scrape_interval__", intervalSec + "s");
        labels.put("__scrape_timeout__", intervalSec + "s");
        labels.put("universe_uuid", universe.getUniverseUUID().toString());
        Map<String, Object> target = new LinkedHashMap<>();
        target.put("targets", List.of(source.address()));
        target.put("labels", labels);
        targets.add(target);
      }
    }
    return targets;
  }

  /**
   * The series to federate for the universe: YBA's own, by the universe's label, and on K8s the pod
   * and volume series of its pods, namespace by namespace.
   */
  @VisibleForTesting
  static List<String> selectors(Universe universe) {
    List<String> selectors = new ArrayList<>();
    selectors.add("{" + YBA_SERIES + ",universe_uuid=\"" + universe.getUniverseUUID() + "\"}");
    if (!Util.isKubernetesBasedUniverse(universe)) {
      return selectors;
    }
    Map<String, Set<String>> podsByNamespace = new TreeMap<>();
    for (NodeDetails node : universe.getNodes()) {
      String namespace = node.getK8sNamespace();
      String pod = node.getK8sPodName();
      if (StringUtils.isNotEmpty(namespace) && StringUtils.isNotEmpty(pod)) {
        podsByNamespace.computeIfAbsent(namespace, k -> new TreeSet<>()).add(pod);
      }
    }
    for (Map.Entry<String, Set<String>> namespace : podsByNamespace.entrySet()) {
      String pods =
          namespace.getValue().stream()
              .map(YbaOtelCollectorSync::literal)
              .collect(Collectors.joining("|"));
      String inNamespace = "namespace=\"" + namespace.getKey() + "\"";
      selectors.add("{" + CADVISOR_SERIES + "," + inNamespace + ",pod_name=~\"" + pods + "\"}");
      // The chart names a pod's volume claims [<release>-]datadir<n>-<pod>.
      selectors.add(
          "{"
              + KUBELET_VOLUME_SERIES
              + ","
              + inNamespace
              + ",persistentvolumeclaim=~\"(.+-)?datadir[0-9]+-("
              + pods
              + ")\"}");
    }
    return selectors;
  }

  /**
   * A pod name as a regex matching it alone. Pod names are DNS names: their only character a regex
   * reads specially is the dot, written as a class so the selector needs no escapes.
   */
  private static String literal(String podName) {
    return podName.replace(".", "[.]");
  }

  /** Replaces the file whole if its content differs, so a reader never sees half of it. */
  @VisibleForTesting
  static boolean writeIfChanged(Path file, String content, boolean secret) throws IOException {
    byte[] bytes = content.getBytes(StandardCharsets.UTF_8);
    if (Files.exists(file) && Arrays.equals(Files.readAllBytes(file), bytes)) {
      return false;
    }
    Path temp =
        secret
            ? Files.createTempFile(
                file.getParent(),
                "." + file.getFileName(),
                ".tmp",
                PosixFilePermissions.asFileAttribute(PosixFilePermissions.fromString("rw-------")))
            : Files.createTempFile(file.getParent(), "." + file.getFileName(), ".tmp");
    try {
      Files.write(temp, bytes);
      try {
        Files.move(temp, file, StandardCopyOption.ATOMIC_MOVE, StandardCopyOption.REPLACE_EXISTING);
      } catch (AtomicMoveNotSupportedException e) {
        Files.move(temp, file, StandardCopyOption.REPLACE_EXISTING);
      }
    } finally {
      Files.deleteIfExists(temp);
    }
    return true;
  }

  private static void createPrivateDirectory(Path dir) throws IOException {
    if (!Files.isDirectory(dir)) {
      Files.createDirectories(
          dir, PosixFilePermissions.asFileAttribute(PosixFilePermissions.fromString("rwx------")));
    }
  }

  /** Removes the directory's files but those named in {@code keep}. */
  private static void removeAllBut(Path dir, Set<String> keep) throws IOException {
    if (!Files.isDirectory(dir)) {
      return;
    }
    try (DirectoryStream<Path> files = Files.newDirectoryStream(dir)) {
      for (Path file : files) {
        if (!keep.contains(file.getFileName().toString()) && Files.isRegularFile(file)) {
          Files.delete(file);
        }
      }
    }
  }
}
