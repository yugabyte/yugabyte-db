// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.audit.otel;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertTrue;
import static org.junit.Assert.fail;

import com.sun.net.httpserver.HttpServer;
import com.typesafe.config.ConfigFactory;
import com.yugabyte.yw.cloud.PublicCloudConstants.Architecture;
import com.yugabyte.yw.commissioner.tasks.payload.NodeAgentRpcPayload;
import com.yugabyte.yw.commissioner.tasks.subtasks.ManageOtelCollector;
import com.yugabyte.yw.common.TestUtils;
import java.io.File;
import java.io.IOException;
import java.net.InetSocketAddress;
import java.net.ServerSocket;
import java.net.URI;
import java.net.URISyntaxException;
import java.net.http.HttpClient;
import java.net.http.HttpRequest;
import java.net.http.HttpResponse;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.time.Duration;
import java.util.ArrayList;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.TreeMap;
import java.util.TreeSet;
import java.util.concurrent.TimeUnit;
import java.util.regex.Matcher;
import java.util.regex.Pattern;
import java.util.stream.Collectors;
import java.util.stream.Stream;
import org.junit.Assume;
import org.junit.BeforeClass;
import org.junit.ClassRule;
import org.junit.Test;
import org.junit.rules.TemporaryFolder;

/**
 * Runs the bundled collector binary against the golden configs, which
 * OtelCollectorConfigGeneratorTest pins to the generator output. Collector upgrades have broken YBA
 * configs before (loki exporter, service::telemetry::metrics::address), and the golden tests alone
 * cannot see that.
 *
 * <p>The binary comes from YB_OTELCOL_BINARY, or else from the Linux archive for
 * ManageOtelCollector.OtelCollectorVersion that sbt downloadThirdPartyDeps puts in
 * yb.thirdparty.packagePath, and its --version must report that version (--version does not show
 * -fips). Without a binary, the tests fail on Linux CI and skip elsewhere.
 *
 * <p>The K8s sidecar config is checked against this VM collector version only. The sidecar image
 * comes from the DB Helm chart, so a pass says nothing about the collector in that image.
 */
public class OtelCollectorBinaryValidationTest {

  private static final String BINARY_ENV = "YB_OTELCOL_BINARY";
  private static final String GOLDEN_DIR = "audit";
  private static final Pattern ENV_REF =
      Pattern.compile("\\$\\{(?:env:)?([A-Za-z_][A-Za-z0-9_]*)}");
  private static final Pattern STORAGE_DIR = Pattern.compile("directory: (/[^,}\\s]+)");
  private static final Pattern OTELCOL_METRIC = Pattern.compile("otelcol_[a-z_]+");
  // Matches the ysql audit receiver in loki_config.yml, which uses log_line_prefix "%t | %u%d : ".
  private static final String YSQL_AUDIT_LINE =
      "2026-01-01 00:00:00 UTC | yugabyteyugabyte : LOG:  AUDIT: SESSION,1,1,READ,SELECT,,,"
          + "select 1;\n";

  private static final String LOGS_CONFIG = "logs_runtime.yml";
  private static final String METRICS_CONFIG = "metrics_runtime.yml";

  @ClassRule public static final TemporaryFolder TMP = new TemporaryFolder();

  private static Path workDir;
  private static String binary;

  @BeforeClass
  public static void findBinary() throws Exception {
    workDir = TMP.getRoot().toPath();
    String explicit = System.getenv(BINARY_ENV);
    if (explicit != null && !explicit.isEmpty()) {
      binary = explicit;
      assertBinaryVersion();
      return;
    }
    Architecture arch = hostArch();
    if (!System.getProperty("os.name").startsWith("Linux") || arch == null) {
      return;
    }
    String packageDir = ConfigFactory.defaultReference().getString("yb.thirdparty.packagePath");
    File archive = new File(packageDir, NodeAgentRpcPayload.getOtelCollectorPackagePath(arch));
    if (!archive.isFile()) {
      return;
    }
    Result untar =
        run(
            List.of("tar", "-xzf", archive.getPath(), "-C", workDir.toString(), "otelcol-unified"),
            Map.of());
    assertEquals("extracting " + archive + ":\n" + untar.output(), 0, untar.exitCode());
    binary = workDir.resolve("otelcol-unified").toString();
    assertBinaryVersion();
  }

  /** A binary of another version would validate the configs against the wrong collector. */
  private static void assertBinaryVersion() throws Exception {
    String expected = expectedReportedVersion();
    Result version = run(List.of(binary, "--version"), Map.of());
    assertEquals(binary + " --version failed:\n" + version.output(), 0, version.exitCode());
    assertTrue(
        binary
            + " is not collector "
            + expected
            + " (ManageOtelCollector.OtelCollectorVersion): "
            + version.output(),
        reportsVersion(version.output(), expected));
  }

  /**
   * --version does not show the -fips suffix, so this check cannot tell a FIPS build from a
   * non-FIPS build of the same version.
   */
  static String expectedReportedVersion() {
    return ManageOtelCollector.OtelCollectorVersion.replaceFirst("-fips$", "");
  }

  /** True if the last token of the first line of --version output is exactly the version. */
  static boolean reportsVersion(String output, String version) {
    String[] fields = output.strip().split("\n", 2)[0].split("\\s+");
    return fields[fields.length - 1].equals(version);
  }

  @Test
  public void goldenConfigsPassValidate() throws Exception {
    assumeBinary();
    List<String> names = goldenConfigNames();
    assertFalse("no golden configs found under " + GOLDEN_DIR, names.isEmpty());
    List<String> failures = new ArrayList<>();
    for (String name : names) {
      String config = TestUtils.readResource(GOLDEN_DIR + "/" + name);
      if (name.startsWith("k8s_")) {
        // kubelet collapses "$$" to "$" in the OTEL_CONFIG env value before the collector reads it.
        config = config.replace("$$", "$");
      }
      Path file = writeRunnableConfig(name, config);
      Result result = run(command("validate", file), placeholderEnv(config));
      if (result.exitCode() != 0) {
        failures.add(name + ":\n" + result.output());
      }
    }
    assertTrue(
        "collector " + binary + " rejected generated configs:\n" + String.join("\n", failures),
        failures.isEmpty());
  }

  /**
   * A config can pass validate and still break YBA's alerts and metrics pages, which match exact
   * otelcol_* names on the self-telemetry endpoint (port 8889 on a node).
   */
  @Test
  public void selfTelemetryServesTheMetricNamesYbaQueries() throws Exception {
    assumeBinary();
    Set<String> wanted = new TreeSet<>();
    for (String resource :
        List.of("alert/alert_templates.yml", "metric/metrics.yml", "metric/Dashboard.json")) {
      Matcher m = OTELCOL_METRIC.matcher(TestUtils.readResource(resource));
      while (m.find()) {
        wanted.add(m.group());
      }
    }
    assertFalse("no otelcol_* metrics referenced by YBA", wanted.isEmpty());

    // A permanent (4xx) export error counts send_failed at once; a refused connection is retried.
    HttpServer sink = HttpServer.create(new InetSocketAddress("127.0.0.1", 0), 0);
    sink.createContext(
        "/",
        exchange -> {
          exchange.getRequestBody().readAllBytes();
          exchange.sendResponseHeaders(400, -1);
          exchange.close();
        });
    sink.start();
    String sinkUrl = "http://127.0.0.1:" + sink.getAddress().getPort();
    List<Process> collectors = new ArrayList<>();
    try {
      int logsPort = freePort();
      collectors.add(startLogsCollector(sinkUrl, logsPort));
      int metricsPort = freePort();
      collectors.add(startMetricsCollector(sinkUrl, metricsPort));

      // Metric-point names come from the metrics pipeline; the rest are logs-pipeline names.
      Map<Integer, Set<String>> missing =
          Map.of(
              logsPort,
              wanted.stream()
                  .filter(n -> !n.endsWith("_metric_points"))
                  .collect(Collectors.toCollection(TreeSet::new)),
              metricsPort,
              wanted.stream()
                  .filter(n -> n.endsWith("_metric_points"))
                  .collect(Collectors.toCollection(TreeSet::new)));
      long deadline = System.nanoTime() + TimeUnit.SECONDS.toNanos(90);
      while (missing.values().stream().anyMatch(m -> !m.isEmpty())
          && System.nanoTime() < deadline) {
        for (Map.Entry<Integer, Set<String>> e : missing.entrySet()) {
          e.getValue().removeAll(scrape(e.getKey()));
        }
        for (Process collector : collectors) {
          assertTrue("collector exited early:\n" + collectorOutput(), collector.isAlive());
        }
        Thread.sleep(1000);
      }
      assertEquals(
          "otelcol_* metrics that YBA queries but the logs collector does not serve:\n"
              + collectorOutput(),
          Set.of(),
          missing.get(logsPort));
      assertEquals(
          "otelcol_* metrics that YBA queries but the metrics collector does not serve:\n"
              + collectorOutput(),
          Set.of(),
          missing.get(metricsPort));
    } finally {
      try {
        stopAll(collectors);
      } finally {
        sink.stop(0);
      }
    }
  }

  @Test
  public void versionMustMatchExactly() {
    assertTrue(reportsVersion("otelcol-unified version 0.165.1-1\n", "0.165.1-1"));
    assertTrue(reportsVersion("otelcol-unified version 0.165.1-1\nnotice\n", "0.165.1-1"));
    assertFalse(reportsVersion("otelcol-unified version 0.165.1-10", "0.165.1-1"));
    assertFalse(reportsVersion("otelcol-unified version 0.165.1-1-fips", "0.165.1-1"));
    assertFalse(reportsVersion("otelcol-unified version 0.165.1", "0.165.1-1"));
    assertFalse(reportsVersion("", "0.165.1-1"));
    assertFalse(expectedReportedVersion().endsWith("-fips"));
  }

  @Test
  public void missingBinaryFailsOnlyOnLinuxCi() {
    Map<String, String> jenkins = Map.of("JOB_NAME", "yba-test", "USER", "jenkins");
    assertTrue(mustFailWithoutBinary(jenkins, "Linux"));
    assertTrue(mustFailWithoutBinary(Map.of("JENKINS_URL", "https://ci/"), "Linux"));
    assertTrue(mustFailWithoutBinary(Map.of("BUILD_ID", "300"), "Linux"));
    assertFalse(mustFailWithoutBinary(jenkins, "Mac OS X"));
    assertFalse(mustFailWithoutBinary(Map.of("BUILD_ID", "300"), "Mac OS X"));
    assertFalse(mustFailWithoutBinary(Map.of("USER", "jenkins"), "Linux"));
    assertFalse(mustFailWithoutBinary(Map.of("JOB_NAME", "yba-test", "USER", "dev"), "Linux"));
    assertFalse(mustFailWithoutBinary(Map.of("JENKINS_URL", "", "BUILD_ID", ""), "Linux"));
    assertFalse(mustFailWithoutBinary(Map.of(), "Linux"));
  }

  /** Loki logs config reading one ysql audit line. */
  private static Process startLogsCollector(String sinkUrl, int port) throws IOException {
    Path logDir = Files.createDirectories(workDir.resolve("tserver-logs"));
    Files.writeString(logDir.resolve("postgresql-1.log"), YSQL_AUDIT_LINE);
    String logs = TestUtils.readResource(GOLDEN_DIR + "/loki_config.yml");
    logs = mustReplace(logs, "/home/yugabyte/tserver/logs", logDir.toString());
    logs = mustReplace(logs, "http://loki:3100/otlp/v1/logs", sinkUrl + "/v1/logs");
    logs = mustReplace(logs, "port: 8889", "port: " + port);
    return start(LOGS_CONFIG, logs);
  }

  /** OTLP metrics config, with a 1s scrape so the export counters appear quickly. */
  private static Process startMetricsCollector(String sinkUrl, int port) throws IOException {
    String metrics = TestUtils.readResource(GOLDEN_DIR + "/metrics_otlp_config.yml");
    metrics = mustReplace(metrics, "http://otlp:3000/metrics", sinkUrl + "/v1/metrics");
    metrics = mustReplace(metrics, "port: 8889", "port: " + port);
    // The otel-collector scrape job reads the collector's own endpoint.
    metrics = mustReplace(metrics, "127.0.0.1:8889", "127.0.0.1:" + port);
    metrics =
        mustReplace(
            metrics,
            "{scrape_interval: 15s, scrape_timeout: 10s}",
            "{scrape_interval: 1s, scrape_timeout: 1s}");
    return start(METRICS_CONFIG, metrics);
  }

  private static void assumeBinary() {
    if (binary != null) {
      return;
    }
    String fix =
        "no otel collector binary: run sbt downloadThirdPartyDeps before the tests, or set "
            + BINARY_ENV;
    if (mustFailWithoutBinary(System.getenv(), System.getProperty("os.name"))) {
      fail(fix + ". On Linux CI a missing binary would hide every collector break.");
    }
    Assume.assumeTrue(fix, false);
  }

  /**
   * is_jenkins in build-support/common-build-env.sh, plus JENKINS_URL and BUILD_ID, which a Jenkins
   * agent in Docker sets even when it does not set USER.
   */
  static boolean mustFailWithoutBinary(Map<String, String> env, String osName) {
    boolean isJenkins = isSet(env, "JOB_NAME") && "jenkins".equals(env.get("USER"));
    return osName.startsWith("Linux")
        && (isJenkins || isSet(env, "JENKINS_URL") || isSet(env, "BUILD_ID"));
  }

  private static boolean isSet(Map<String, String> env, String name) {
    String value = env.get(name);
    return value != null && !value.isEmpty();
  }

  private static Architecture hostArch() {
    switch (System.getProperty("os.arch")) {
      case "amd64":
      case "x86_64":
        return Architecture.x86_64;
      case "aarch64":
      case "arm64":
        return Architecture.aarch64;
      default:
        return null;
    }
  }

  private static List<String> goldenConfigNames() throws IOException, URISyntaxException {
    Path dir = Paths.get(TestUtils.class.getClassLoader().getResource(GOLDEN_DIR).toURI());
    try (Stream<Path> files = Files.list(dir)) {
      return files
          .map(p -> p.getFileName().toString())
          .filter(n -> n.endsWith("_config.yml"))
          .sorted()
          .collect(Collectors.toList());
    }
  }

  /** Points the node-local paths a collector checks or writes at a scratch directory. */
  private static Path writeRunnableConfig(String name, String config) throws IOException {
    Path root = Files.createDirectories(workDir.resolve(name + ".d"));
    Matcher m = STORAGE_DIR.matcher(config);
    Set<String> dirs = new TreeSet<>();
    while (m.find()) {
      dirs.add(m.group(1));
    }
    for (String dir : dirs) {
      Path local = Files.createDirectories(root.resolve(dir.substring(1)));
      config = config.replace("directory: " + dir, "directory: " + local);
    }
    Path collectorLogs = Files.createDirectories(root.resolve("collector-logs"));
    config = config.replace("/home/yugabyte/otel-collector/logs", collectorLogs.toString());
    Path file = workDir.resolve(name);
    Files.writeString(file, config);
    return file;
  }

  /** Secrets reach the collector as env vars; validate needs them set, not real. */
  private static Map<String, String> placeholderEnv(String config) {
    Map<String, String> env = new TreeMap<>();
    Matcher m = ENV_REF.matcher(config);
    while (m.find()) {
      env.put(m.group(1), "placeholder");
    }
    return env;
  }

  private static String mustReplace(String config, String from, String to) {
    assertTrue("golden config no longer contains '" + from + "'", config.contains(from));
    return config.replace(from, to);
  }

  private static List<String> command(String subcommand, Path config) {
    List<String> cmd = new ArrayList<>();
    cmd.add(binary);
    if (subcommand != null) {
      cmd.add(subcommand);
    }
    cmd.add("--config=file:" + config);
    return cmd;
  }

  private static Process start(String name, String config) throws IOException {
    Path file = writeRunnableConfig(name, config);
    ProcessBuilder pb = new ProcessBuilder(command(null, file));
    pb.environment().putAll(placeholderEnv(config));
    pb.redirectErrorStream(true);
    pb.redirectOutput(workDir.resolve(name + ".out").toFile());
    return pb.start();
  }

  /** Kills every process before waiting, so an interrupt cannot leave one running. */
  private static void stopAll(List<Process> processes) {
    processes.forEach(Process::destroyForcibly);
    boolean interrupted = false;
    for (Process process : processes) {
      try {
        process.waitFor(10, TimeUnit.SECONDS);
      } catch (InterruptedException e) {
        interrupted = true;
      }
    }
    if (interrupted) {
      Thread.currentThread().interrupt();
    }
  }

  private static String collectorOutput() throws IOException {
    return Files.readString(workDir.resolve(LOGS_CONFIG + ".out"))
        + Files.readString(workDir.resolve(METRICS_CONFIG + ".out"));
  }

  private static Set<String> scrape(int port) throws InterruptedException {
    HttpClient client = HttpClient.newBuilder().connectTimeout(Duration.ofSeconds(2)).build();
    HttpRequest request =
        HttpRequest.newBuilder(URI.create("http://127.0.0.1:" + port + "/metrics"))
            .timeout(Duration.ofSeconds(5))
            .build();
    Set<String> names = new TreeSet<>();
    try {
      String body = client.send(request, HttpResponse.BodyHandlers.ofString()).body();
      for (String line : body.split("\n")) {
        Matcher m = OTELCOL_METRIC.matcher(line);
        if (!line.startsWith("#") && m.lookingAt()) {
          names.add(m.group());
        }
      }
    } catch (IOException e) {
      // Not listening yet.
    }
    return names;
  }

  private static int freePort() throws IOException {
    try (ServerSocket socket = new ServerSocket(0)) {
      return socket.getLocalPort();
    }
  }

  private static Result run(List<String> cmd, Map<String, String> env) throws Exception {
    File out = Files.createTempFile(workDir, "cmd", ".out").toFile();
    ProcessBuilder pb = new ProcessBuilder(cmd).redirectErrorStream(true).redirectOutput(out);
    pb.environment().putAll(env);
    Process process = pb.start();
    boolean exited;
    try {
      exited = process.waitFor(60, TimeUnit.SECONDS);
    } finally {
      // Runs on timeout and on interrupt; stopAll re-sets the interrupt flag.
      if (process.isAlive()) {
        stopAll(List.of(process));
      }
    }
    String output = Files.readString(out.toPath());
    return exited ? new Result(process.exitValue(), output) : new Result(-1, output + "timed out");
  }

  private record Result(int exitCode, String output) {}
}
