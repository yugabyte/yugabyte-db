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
import com.yugabyte.yw.common.audit.otel.OtelCollectorConfigGenerator.YbaLogsExport;
import com.yugabyte.yw.common.audit.otel.OtelCollectorConfigGenerator.YbaPrometheusSource;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.export.YbaLogSource;
import com.yugabyte.yw.common.export.YbaLogsExportConfig;
import com.yugabyte.yw.common.metrics.MetricService;
import com.yugabyte.yw.metrics.MetricUrlProvider;
import com.yugabyte.yw.models.AeonIntegration;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.TelemetryProvider;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.YbaTelemetryConfig;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.PlatformMetrics;
import com.yugabyte.yw.models.helpers.TelemetryProviderService;
import com.yugabyte.yw.models.helpers.aeon.AeonIngestKey;
import com.yugabyte.yw.models.helpers.exporters.UniverseExporterConfig;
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
import java.util.EnumMap;
import java.util.HashSet;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.Optional;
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
 * cluster. The DB nodes' own collectors cannot see either. It also exports the logs {@link
 * YbaTelemetryConfig} names.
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
 *   <li>{@code secrets/<integration>.token} and {@code secrets/prometheus.password}: the
 *       integration's ingest key and Prometheus's basic auth password, readable by YBA's user only.
 *   <li>{@code secrets/collector.env}: the credentials of the telemetry providers that logs are
 *       exported to, as the environment variables they are on a DB node. The collector restarts
 *       when it changes.
 *   <li>{@code storage}: the collector's own, for how far it read each log file and the few logs it
 *       read but has not sent.
 * </ul>
 *
 * <p>The PA sync loop calls {@link #sync} once a tick. Only the HA leader exports metrics: a
 * standby's Prometheus holds the same universes' series. Both export their own logs: a standby gets
 * the config with the leader's database.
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
  public static final String LOG_FILES_KEY = "yb.yba_otel_collector.log_files";

  static final String CONFIG_FILE = "config.yml";
  static final String TARGETS_DIR = "targets";
  static final String SECRETS_DIR = "secrets";
  static final String TOKEN_SUFFIX = ".token";
  static final String TARGETS_SUFFIX = ".json";
  static final String PROMETHEUS_PASSWORD_FILE = "prometheus.password";
  static final String ENV_FILE = "collector.env";
  static final String STORAGE_DIR = "storage";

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
  private final TelemetryProviderService telemetryProviderService;

  @Inject
  public YbaOtelCollectorSync(
      Config config,
      RuntimeConfGetter confGetter,
      MetricUrlProvider metricUrlProvider,
      OtelCollectorConfigGenerator configGenerator,
      AeonIntegrationService aeonIntegrationService,
      AeonMetricsExport aeonMetricsExport,
      MetricService metricService,
      TelemetryProviderService telemetryProviderService) {
    this.config = config;
    this.confGetter = confGetter;
    this.metricUrlProvider = metricUrlProvider;
    this.configGenerator = configGenerator;
    this.aeonIntegrationService = aeonIntegrationService;
    this.aeonMetricsExport = aeonMetricsExport;
    this.metricService = metricService;
    this.telemetryProviderService = telemetryProviderService;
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
    YbaLogsExport logsExport = StringUtils.isBlank(dir) ? null : logsExport(Paths.get(dir));
    reportExpected(exports, logsExport != null);
    if (StringUtils.isBlank(dir)) {
      return;
    }
    try {
      write(Paths.get(dir), exports, logsExport);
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
      Path dir, Map<AeonIntegration, List<Universe>> exports, @Nullable YbaLogsExport logsExport)
      throws IOException {
    Path configFile = dir.resolve(CONFIG_FILE);
    Path targetsDir = dir.resolve(TARGETS_DIR);
    Path secretsDir = dir.resolve(SECRETS_DIR);
    if (exports.isEmpty() && logsExport == null) {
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
    if (logsExport != null) {
      writeIfChanged(
          secretsDir.resolve(ENV_FILE), env(logsExport.additionalTagsByProvider().keySet()), true);
      secretFiles.add(ENV_FILE);
    }
    if (writeIfChanged(
        configFile,
        configGenerator.generateYbaCollectorConfig(
            source, config.getInt(METRICS_PORT_KEY), pipelines, logsExport),
        false)) {
      log.info(
          "Wrote {} to export YBA's series to Aeon integrations {} and the logs of {}",
          configFile,
          exports.keySet().stream().map(AeonIntegration::getUuid).toList(),
          logsExport == null ? List.of() : logsExport.files().keySet());
    }
    removeAllBut(targetsDir, targetFiles);
    removeAllBut(secretsDir, secretFiles);
  }

  /** The path of the source's log, if the collector can read it. */
  public Optional<String> logFile(YbaLogSource source) {
    return Optional.of(config.getString(LOG_FILES_KEY + "." + source))
        .filter(StringUtils::isNotBlank);
  }

  /** Null when there is nothing to export. */
  @Nullable
  private YbaLogsExport logsExport(Path dir) {
    YbaLogsExportConfig logs = YbaTelemetryConfig.get().getLogsExportConfig();
    if (logs == null) {
      return null;
    }
    Map<YbaLogSource, String> files = new EnumMap<>(YbaLogSource.class);
    for (YbaLogSource source : logs.getSources()) {
      logFile(source).ifPresent(path -> files.put(source, path));
    }
    Map<TelemetryProvider, Map<String, String>> tagsByProvider = new LinkedHashMap<>();
    for (UniverseExporterConfig exporter : logs.getExporters()) {
      // Deleting a customer deletes its providers.
      TelemetryProvider provider = telemetryProviderService.get(exporter.getExporterUuid());
      if (provider != null) {
        tagsByProvider.put(provider, exporter.getAdditionalTags());
      }
    }
    return files.isEmpty() || tagsByProvider.isEmpty()
        ? null
        : new YbaLogsExport(
            files, tagsByProvider, dir.resolve(STORAGE_DIR).toString(), Util.getYwHostnameOrIP());
  }

  /** A shell script, which run_otel_collector.sh sources. */
  private static String env(Set<TelemetryProvider> providers) {
    StringBuilder env = new StringBuilder();
    for (TelemetryProvider provider : providers) {
      OtelCollectorConfigGenerator.getCredentialEnv(provider)
          .forEach(
              (name, value) ->
                  env.append(name).append("='").append(value.replace("'", "'\\''")).append("'\n"));
    }
    return env.toString();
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
