// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks.local;

import static com.yugabyte.yw.common.Util.YUGABYTE_DB;
import static org.hamcrest.CoreMatchers.anyOf;
import static org.hamcrest.CoreMatchers.containsString;
import static org.hamcrest.MatcherAssert.assertThat;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertTrue;
import static org.junit.Assert.fail;

import com.fasterxml.jackson.databind.JsonNode;
import com.fasterxml.jackson.databind.node.ArrayNode;
import com.fasterxml.jackson.databind.node.ObjectNode;
import com.google.common.collect.ImmutableSet;
import com.yugabyte.yw.commissioner.tasks.UniverseTaskBase.ServerType;
import com.yugabyte.yw.common.ShellResponse;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.NodeDetails;
import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.net.ServerSocket;
import java.net.URI;
import java.net.http.HttpClient;
import java.net.http.HttpRequest;
import java.net.http.HttpResponse;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.nio.file.StandardCopyOption;
import java.nio.file.attribute.PosixFilePermissions;
import java.security.KeyStore;
import java.security.cert.CertificateFactory;
import java.security.cert.X509Certificate;
import java.time.Duration;
import java.util.ArrayList;
import java.util.Comparator;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.UUID;
import java.util.concurrent.Callable;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.Future;
import java.util.concurrent.TimeUnit;
import java.util.function.Predicate;
import java.util.regex.Matcher;
import java.util.regex.Pattern;
import java.util.stream.Collectors;
import java.util.stream.Stream;
import javax.net.ssl.SSLContext;
import javax.net.ssl.TrustManagerFactory;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.io.FileUtils;
import org.junit.After;
import org.junit.AfterClass;
import org.junit.Before;
import org.junit.BeforeClass;
import org.junit.Test;
import play.libs.Json;

/**
 * Runs the drain-guard webhook (managed/drain-guard) against a real local universe: real masters,
 * tservers, yb-admin and YSQL lock table, with pods read from a test file instead of the Kubernetes
 * API (--test-pods-file). Admission requests are sent directly to /validate, so nothing is evicted;
 * the test takes servers down itself.
 *
 * <p>The test builds drain-guard itself with {@code make test-build}, which needs Go, since only a
 * binary built with -tags testpods has --test-pods-file. DRAIN_GUARD_BIN overrides it with such a
 * binary.
 *
 * <p>drain-guard needs DB 2024.2.8+, 2025.1.4+ or 2025.2+, newer than the local tests' default, so
 * the test downloads {@value #DG_DB_VERSION} and creates its universes on it. YB_PATH overrides it
 * with a DB build of a supported version. Run it with:
 *
 * <pre>
 * sbt "TestLocalProviderSuite / testOnly \
 *   com.yugabyte.yw.commissioner.tasks.local.DrainGuardLocalTest"
 * </pre>
 */
@Slf4j
public class DrainGuardLocalTest extends LocalProviderUniverseTestBase {
  private static final String DG_BIN_ENV = "DRAIN_GUARD_BIN";
  private static final String YB_PATH_ENV = "YB_PATH";
  private static final String DG_DB_VERSION = "2025.2.9.1-b3";
  private static final String DG_DB_VERSION_URL =
      "https://downloads.yugabyte.com/releases/2025.2.9.1/yugabyte-2025.2.9.1-b3-%s-%s.tar.gz";
  // Relative to managed/, where sbt runs the tests.
  private static final String DG_SOURCE_DIR = "drain-guard";
  private static final String DG_MIGRATIONS_DIR_ENV = "DRAIN_GUARD_MIGRATIONS_DIR";
  private static final String DEFAULT_MIGRATIONS_DIR = DG_SOURCE_DIR + "/migrations";
  private static final String BOOTSTRAP_SQL = "bootstrap.sql";
  private static final String DG_PASSWORD_VAR = ":'dg_password'";
  private static final Set<String> EXCLUDE_MIGRATIONS = ImmutableSet.of(BOOTSTRAP_SQL);
  // golang-migrate's file name: <version>_<title>.up.sql.
  private static final Pattern UP_MIGRATION_PATTERN = Pattern.compile("^(\\d+)_.+\\.up\\.sql$");

  private static final String NAMESPACE = "dg-local";
  private static final String DG_DB = "yb_drain_guard";
  // Letters and digits only, as the migrations README requires.
  private static final String DG_DB_PASSWORD = "DrainGuardLocalTest1";
  // Well above SETTLE_RETRY, so an eviction the settle tests see allowed was released by
  // detecting the restart, not by the lock expiring. Must not be below --lock-ttl (45s).
  private static final String SETTLE_TIMEOUT = "300s";
  // How long the settle tests wait for the next eviction after a restart.
  private static final Duration SETTLE_RETRY = Duration.ofSeconds(120);
  // How long after the allow the tserver settle test restarts the tserver: above the default
  // --uptime-report-lag (6s) plus a tserver heartbeat, with a margin.
  private static final Duration TSERVER_RESTART_DELAY = Duration.ofSeconds(15);
  private static final Duration STARTUP_TIMEOUT = Duration.ofSeconds(30);

  private static final String MSG_UNSAFE = "Eviction unsafe";
  private static final String MSG_IN_PROGRESS = "Validation in progress";
  private static final String MSG_LOCKED_BY_OTHER = "Already locked by other eviction";
  private static final String MSG_LOCKED_BY_YBA = "Locked by YBA task";
  private static final String MSG_WAITING = "Waiting for the previously evicted server";
  private static final String MSG_NOT_READY = "is not ready";

  /** Outcome of one admission request. */
  record EvictResult(boolean allowed, int code, String message) {
    boolean inProgress() {
      return !allowed && message != null && message.contains(MSG_IN_PROGRESS);
    }
  }

  /** State of a pod in the test pods file. */
  enum PodState {
    READY,
    NOT_READY,
    TERMINATING
  }

  /** A guarded pod and the node it stands for. */
  record TestPod(String name, ServerType type, NodeDetails node) {}

  private Universe universe;
  private Map<String, TestPod> pods;
  private Path workDir;
  private int serverPort;
  private HttpClient https;
  private Process drainGuard;

  private static String drainGuardBin;
  // The directory the test built the binary into, deleted after the class. Null when
  // DRAIN_GUARD_BIN supplies the binary.
  private static Path binDir;

  /** Builds the drain-guard test binary once for the class, unless DRAIN_GUARD_BIN is set. */
  @BeforeClass
  public static void buildDrainGuard() throws Exception {
    String bin = System.getenv(DG_BIN_ENV);
    if (bin != null && !bin.isEmpty()) {
      drainGuardBin = bin;
      return;
    }
    binDir = Files.createTempDirectory("drain-guard-bin-");
    Process make =
        new ProcessBuilder(
                "make", "-C", DG_SOURCE_DIR, "test-build", "BIN_DIR=" + binDir.toAbsolutePath())
            .redirectErrorStream(true)
            .start();
    String output = new String(make.getInputStream().readAllBytes(), StandardCharsets.UTF_8);
    // The output ends when make exits, so this doesn't block past the build.
    if (make.waitFor() != 0) {
      fail("make test-build failed:\n" + output);
    }
    drainGuardBin = binDir.resolve("drain-guard-test").toString();
  }

  @Before
  public void setUpDrainGuard() throws Exception {
    if (System.getenv(YB_PATH_ENV) == null) {
      useDBVersion(DG_DB_VERSION, DG_DB_VERSION_URL);
    }
    universe = createUniverse(getDefaultUserIntent(null, true /* disableTls */, 3, 3));
    pods = constructTestPods(universe);
    workDir = Files.createTempDirectory("drain-guard-local-");
    applyDrainGuardSchema(universe);
    writePodsFile(Map.of());
    generateSelfSignedCert(workDir);
    https = newHttpsClient();
    serverPort = freePort();
    drainGuard = startDrainGuard(drainGuardBin, universe);
  }

  @After
  public void stopDrainGuard() throws Exception {
    try {
      if (drainGuard != null) {
        drainGuard.destroy();
        if (!drainGuard.waitFor(50, TimeUnit.SECONDS)) {
          drainGuard.destroyForcibly();
        }
        log.info("Drain-guard log:\n{}", readLog(workDir.resolve("drain-guard.log").toFile()));
      }
    } finally {
      // The work dir holds the certs, the DB password file and the log, which is logged above.
      if (workDir != null) {
        FileUtils.deleteDirectory(workDir.toFile());
      }
    }
  }

  @AfterClass
  public static void deleteDrainGuardBin() throws IOException {
    if (binDir != null) {
      FileUtils.deleteDirectory(binDir.toFile());
    }
  }

  @Test
  public void testSafeEvictionAllowed() throws Exception {
    assertAllowed(evictUntilDecided("yb-tserver-0"));
  }

  @Test
  public void testUnsafeWhenAnotherTServerDown() throws Exception {
    killProcessOnNode(
        universe.getUniverseUUID(), pods.get("yb-tserver-1").node().nodeName, ServerType.TSERVER);
    // The master marks the stopped tserver not ALIVE only after its heartbeats time out, so
    // retry until the check sees it down.
    EvictResult result =
        retryUntil(
            () -> evictUntilDecided("yb-tserver-0"),
            r -> !r.allowed(),
            Duration.ofSeconds(120),
            "eviction of yb-tserver-0 denied with yb-tserver-1 down");
    assertDenied(result, MSG_UNSAFE);
  }

  @Test
  public void testTServerSettleReleasesAfterRestart() throws Exception {
    assertAllowed(evictUntilDecided("yb-tserver-0"));
    long allowedAt = System.nanoTime();
    // The master still reports tserver-0 healthy: the next eviction waits for it to go down.
    assertDenied(evict("yb-tserver-1"), MSG_WAITING);

    // Before 2026.2 a tserver restart is seen only through its reported uptime, which needs
    // the restart to come more than --uptime-report-lag plus a heartbeat after the allow. A
    // pod's graceful shutdown takes that long; killing the process right away does not.
    long waitNanos = TSERVER_RESTART_DELAY.toNanos() - (System.nanoTime() - allowedAt);
    if (waitNanos > 0) {
      TimeUnit.NANOSECONDS.sleep(waitNanos);
    }
    restart(pods.get("yb-tserver-0"));
    // Allowed once the master sees the restart and the replicas have caught up. SETTLE_RETRY
    // ends well before --eviction-settle-timeout, which would release the lock regardless.
    long start = System.nanoTime();
    assertAllowed(
        retryUntil(
            () -> evictUntilDecided("yb-tserver-1"),
            EvictResult::allowed,
            SETTLE_RETRY,
            "eviction of yb-tserver-1 after yb-tserver-0 restarted"));
    log.info(
        "yb-tserver-1 allowed {}s after yb-tserver-0 restarted",
        TimeUnit.NANOSECONDS.toSeconds(System.nanoTime() - start));
  }

  @Test
  public void testMasterSettleReleasesAfterRestart() throws Exception {
    assertAllowed(evictUntilDecided("yb-master-0"));
    assertDenied(evict("yb-master-1"), MSG_WAITING);

    // A master restart is a change of its instance_seqno.
    restart(pods.get("yb-master-0"));
    assertAllowed(
        retryUntil(
            () -> evictUntilDecided("yb-master-1"),
            EvictResult::allowed,
            SETTLE_RETRY,
            "eviction of yb-master-1 after yb-master-0 restarted"));
  }

  @Test
  public void testConcurrentEvictionsSerialized() throws Exception {
    ExecutorService pool = Executors.newFixedThreadPool(2);
    try {
      Future<EvictResult> a = pool.submit(() -> evictUntilDecided("yb-tserver-0"));
      Future<EvictResult> b = pool.submit(() -> evictUntilDecided("yb-tserver-1"));
      EvictResult ra = a.get(90, TimeUnit.SECONDS);
      EvictResult rb = b.get(90, TimeUnit.SECONDS);
      assertTrue("exactly one allowed: " + ra + ", " + rb, ra.allowed() ^ rb.allowed());
      EvictResult loser = ra.allowed() ? rb : ra;
      // Denied while the winner validates, or after it passed and holds the lock.
      assertThat(
          loser.message(), anyOf(containsString(MSG_LOCKED_BY_OTHER), containsString(MSG_WAITING)));
    } finally {
      pool.shutdownNow();
    }
  }

  @Test
  public void testOtherPodNotReadyDenies() throws Exception {
    writePodsFile(Map.of("yb-tserver-2", PodState.NOT_READY));
    assertDenied(evictUntilDecided("yb-tserver-0"), MSG_NOT_READY);
  }

  @Test
  public void testOtherPodTerminatingDenies() throws Exception {
    writePodsFile(Map.of("yb-tserver-2", PodState.TERMINATING));
    assertDenied(evictUntilDecided("yb-tserver-0"), "is terminating");
  }

  @Test
  public void testYbaTaskLeaseDenies() throws Exception {
    // Until YBA takes the lease itself, hold it by hand, as migrations/README.md describes.
    runDrainGuardSql(
        String.format(
            "INSERT INTO drain_lock (universe_id, owner_type, phase, owner_uid, created_at,"
                + " updated_at, expires_at) VALUES ('%s', 'yba', 'yba_task', '%s', now(), now(),"
                + " now() + make_interval(secs => 300))",
            universe.getUniverseUUID(), UUID.randomUUID()));
    assertDenied(evict("yb-tserver-0"), MSG_LOCKED_BY_YBA);
  }

  /** One yb-tserver-N pod per tserver node and one yb-master-N pod per master node. */
  private static Map<String, TestPod> constructTestPods(Universe universe) {
    List<NodeDetails> nodes =
        universe.getNodes().stream()
            .sorted(Comparator.comparingInt(n -> n.nodeIdx))
            .collect(Collectors.toList());
    Map<String, TestPod> pods = new LinkedHashMap<>();
    int tserverIdx = 0;
    int masterIdx = 0;
    for (NodeDetails n : nodes) {
      if (n.isTserver) {
        String name = "yb-tserver-" + tserverIdx++;
        pods.put(name, new TestPod(name, ServerType.TSERVER, n));
      }
      if (n.isMaster) {
        String name = "yb-master-" + masterIdx++;
        pods.put(name, new TestPod(name, ServerType.MASTER, n));
      }
    }
    return pods;
  }

  private void applyDrainGuardSchema(Universe universe) throws IOException {
    String dir = System.getenv(DG_MIGRATIONS_DIR_ENV);
    Path migrations = Paths.get(dir != null ? dir : DEFAULT_MIGRATIONS_DIR);

    // YBA feeds bootstrap.sql to ysqlsh after \set dg_password. runYsql sends each statement
    // with -c, which doesn't expand psql variables, so put the quoted password in its place.
    String bootstrap = Files.readString(migrations.resolve(BOOTSTRAP_SQL), StandardCharsets.UTF_8);
    assertTrue(
        BOOTSTRAP_SQL + " no longer uses " + DG_PASSWORD_VAR, bootstrap.contains(DG_PASSWORD_VAR));
    bootstrap = bootstrap.replace(DG_PASSWORD_VAR, "'" + DG_DB_PASSWORD.replace("'", "''") + "'");
    for (String statement : sqlStatements(bootstrap)) {
      runYsql(YUGABYTE_DB, statement);
    }

    for (Path path : sortMigrations(migrations)) {
      for (String statement : sqlStatements(Files.readString(path, StandardCharsets.UTF_8))) {
        runYsql(DG_DB, statement);
      }
    }
  }

  // Sort the migrations in the order of application.
  private static List<Path> sortMigrations(Path dir) throws IOException {
    assertTrue("missing migrations dir " + dir.toAbsolutePath(), Files.isDirectory(dir));
    Map<Long, Path> byVersion = new LinkedHashMap<>();
    try (Stream<Path> files = Files.list(dir)) {
      for (Path path : (Iterable<Path>) files::iterator) {
        String name = path.getFileName().toString();
        if (!name.endsWith(".sql") || EXCLUDE_MIGRATIONS.contains(name)) {
          continue;
        }
        Matcher m = UP_MIGRATION_PATTERN.matcher(name);
        assertTrue("Not an up migration: " + name, m.matches());
        Path prev = byVersion.put(Long.parseLong(m.group(1)), path);
        assertTrue("Two migrations with one version: " + prev + ", " + path, prev == null);
      }
    }
    assertFalse("No migrations in " + dir.toAbsolutePath(), byVersion.isEmpty());
    return byVersion.entrySet().stream()
        .sorted(Map.Entry.comparingByKey())
        .map(Map.Entry::getValue)
        .collect(Collectors.toList());
  }

  /** Splits a migration into statements, dropping -- comments. */
  private static List<String> sqlStatements(String sql) {
    String noComments =
        sql.lines()
            .map(
                line -> {
                  int i = line.indexOf("--");
                  return i >= 0 ? line.substring(0, i) : line;
                })
            .collect(Collectors.joining("\n"));
    List<String> out = new ArrayList<>();
    for (String s : noComments.split(";")) {
      if (!s.isBlank()) {
        out.add(s.trim());
      }
    }
    return out;
  }

  private void runDrainGuardSql(String sql) {
    runYsql(DG_DB, sql);
  }

  private void runYsql(String db, String sql) {
    // Pick a pod to run.
    NodeDetails node = pods.get("yb-tserver-0").node();
    ShellResponse response = localNodeUniverseManager.runYsqlCommand(node, universe, db, sql, 30);
    assertTrue("YSQL failed: " + sql + "\n" + response.getMessage(), response.isSuccess());
  }

  private void restart(TestPod pod) throws Exception {
    killProcessOnNode(universe.getUniverseUUID(), pod.node().nodeName, pod.type());
    startProcessesOnNode(universe.getUniverseUUID(), pod.node(), pod.type());
  }

  // ---- drain-guard process ----

  /** Writes the pods file; pods not in states are Ready. drain-guard re-reads it per call. */
  private void writePodsFile(Map<String, PodState> states) throws IOException {
    ObjectNode root = Json.newObject().put("namespace", NAMESPACE);
    ArrayNode list = root.putArray("pods");
    for (TestPod pod : pods.values()) {
      PodState state = states.getOrDefault(pod.name(), PodState.READY);
      list.addObject()
          .put("name", pod.name())
          .put("uid", "uid-" + pod.name())
          .put("host", pod.node().cloudInfo.private_ip)
          .put("ready", state == PodState.READY)
          .put("terminating", state == PodState.TERMINATING);
    }
    // Replace atomically so drain-guard never reads a partly written file.
    Path tmp = workDir.resolve("pods.json.tmp");
    Files.writeString(tmp, Json.prettyPrint(root), StandardCharsets.UTF_8);
    Files.move(
        tmp,
        workDir.resolve("pods.json"),
        StandardCopyOption.REPLACE_EXISTING,
        StandardCopyOption.ATOMIC_MOVE);
  }

  /**
   * Starts the drain-guard binary against the local universe: real masters, yb-admin and YSQL, with
   * pods read from the test pods file instead of the Kubernetes API.
   */
  private Process startDrainGuard(String bin, Universe universe) throws Exception {
    List<NodeDetails> masters =
        pods.values().stream()
            .filter(p -> p.type() == ServerType.MASTER)
            .map(TestPod::node)
            .collect(Collectors.toList());
    NodeDetails ysqlNode = pods.get("yb-tserver-0").node();

    String masterHttp =
        masters.stream()
            .map(n -> n.cloudInfo.private_ip + ":" + n.masterHttpPort)
            .collect(Collectors.joining(","));
    String masterRpc =
        masters.stream()
            .map(n -> n.cloudInfo.private_ip + ":" + n.masterRpcPort)
            .collect(Collectors.joining(","));

    Path passwordFile = workDir.resolve("db-password");
    Files.writeString(passwordFile, DG_DB_PASSWORD, StandardCharsets.UTF_8);
    Files.setPosixFilePermissions(passwordFile, PosixFilePermissions.fromString("rw-------"));

    List<String> cmd = new ArrayList<>();
    cmd.add(bin);
    cmd.add("start");
    addFlag(cmd, "listen", "127.0.0.1:" + serverPort);
    addFlag(cmd, "tls-cert", workDir.resolve("tls.crt").toString());
    addFlag(cmd, "tls-key", workDir.resolve("tls.key").toString());
    addFlag(cmd, "universe-id", universe.getUniverseUUID().toString());
    addFlag(cmd, "cluster", "local");
    addFlag(cmd, "test-pods-file", workDir.resolve("pods.json").toString());
    addFlag(cmd, "guarded-pod-name-regex", "^yb-(master|tserver)-[0-9]+$");
    addFlag(cmd, "master-http-addresses", masterHttp);
    addFlag(cmd, "master-rpc-addresses", masterRpc);
    addFlag(cmd, "yb-admin", new File(ybBinPath, "yb-admin").getAbsolutePath());
    addFlag(cmd, "db-hosts", ysqlNode.cloudInfo.private_ip + ":" + ysqlNode.ysqlServerRpcPort);
    addFlag(cmd, "db-sslmode", "disable"); // local universe has no client-to-node TLS
    addFlag(cmd, "db-password-file", passwordFile.toString());
    addFlag(cmd, "eviction-settle-timeout", SETTLE_TIMEOUT);

    File logFile = workDir.resolve("drain-guard.log").toFile();
    ProcessBuilder pb =
        new ProcessBuilder(cmd)
            .directory(workDir.toFile())
            .redirectErrorStream(true)
            .redirectOutput(ProcessBuilder.Redirect.appendTo(logFile));
    // Keep any DG_* variables from the environment running the tests out of the flags.
    pb.environment().keySet().removeIf(k -> k.startsWith("DG_"));

    log.info("Starting drain-guard: {}", String.join(" ", cmd));
    Process p = pb.start();
    waitForHealthz(p, logFile);
    return p;
  }

  private static void addFlag(List<String> cmd, String name, String value) {
    cmd.add("--" + name);
    cmd.add(value);
  }

  /** Waits until /healthz answers, failing early with the log if the process exits. */
  private void waitForHealthz(Process p, File logFile) throws Exception {
    HttpRequest req =
        HttpRequest.newBuilder(URI.create("https://127.0.0.1:" + serverPort + "/healthz"))
            .timeout(Duration.ofSeconds(2))
            .GET()
            .build();
    long deadline = System.nanoTime() + STARTUP_TIMEOUT.toNanos();
    while (System.nanoTime() < deadline) {
      if (!p.isAlive()) {
        fail("drain-guard exited with " + p.exitValue() + ":\n" + readLog(logFile));
      }
      try {
        if (https.send(req, HttpResponse.BodyHandlers.ofString()).statusCode() == 200) {
          return;
        }
      } catch (IOException e) {
        // Not listening yet.
      }
      Thread.sleep(500);
    }
    p.destroyForcibly();
    fail("drain-guard not healthy within " + STARTUP_TIMEOUT + ":\n" + readLog(logFile));
  }

  private static String readLog(File logFile) {
    try {
      return Files.readString(logFile.toPath(), StandardCharsets.UTF_8);
    } catch (IOException e) {
      return "<no log: " + e.getMessage() + ">";
    }
  }

  private static int freePort() throws IOException {
    try (ServerSocket s = new ServerSocket(0)) {
      s.setReuseAddress(true);
      return s.getLocalPort();
    }
  }

  /** Self-signed certificate with 127.0.0.1 as an IP SAN, which HttpClient verifies. */
  private static void generateSelfSignedCert(Path dir) throws Exception {
    Process p =
        new ProcessBuilder(
                "openssl",
                "req",
                "-x509",
                "-newkey",
                "rsa:2048",
                "-nodes",
                "-days",
                "1",
                "-subj",
                "/CN=drain-guard",
                "-addext",
                "subjectAltName=IP:127.0.0.1",
                "-keyout",
                dir.resolve("tls.key").toString(),
                "-out",
                dir.resolve("tls.crt").toString())
            .redirectErrorStream(true)
            .start();
    String out = new String(p.getInputStream().readAllBytes(), StandardCharsets.UTF_8);
    assertTrue("openssl timed out", p.waitFor(30, TimeUnit.SECONDS));
    assertEquals("openssl failed: " + out, 0, p.exitValue());
  }

  /** Client that trusts only the test's self-signed drain-guard certificate. */
  private HttpClient newHttpsClient() throws Exception {
    X509Certificate cert;
    try (InputStream in = Files.newInputStream(workDir.resolve("tls.crt"))) {
      cert = (X509Certificate) CertificateFactory.getInstance("X.509").generateCertificate(in);
    }
    KeyStore trust = KeyStore.getInstance(KeyStore.getDefaultType());
    trust.load(null, null);
    trust.setCertificateEntry("drain-guard", cert);
    TrustManagerFactory tmf =
        TrustManagerFactory.getInstance(TrustManagerFactory.getDefaultAlgorithm());
    tmf.init(trust);
    SSLContext ssl = SSLContext.getInstance("TLS");
    ssl.init(null, tmf.getTrustManagers(), null);
    return HttpClient.newBuilder().sslContext(ssl).connectTimeout(Duration.ofSeconds(5)).build();
  }

  // ---- Admission requests ----

  /**
   * Sends drain-guard the AdmissionReview the API server would send for an eviction of pod. Nothing
   * is evicted: the test controls what happens to the server afterwards.
   */
  private EvictResult evict(String pod) throws Exception {
    ObjectNode gvkEviction =
        Json.newObject().put("group", "policy").put("version", "v1").put("kind", "Eviction");
    ObjectNode gvrPods =
        Json.newObject().put("group", "").put("version", "v1").put("resource", "pods");

    ObjectNode eviction = Json.newObject().put("apiVersion", "policy/v1").put("kind", "Eviction");
    eviction.putObject("metadata").put("name", pod).put("namespace", NAMESPACE);

    ObjectNode request =
        Json.newObject()
            .put("uid", UUID.randomUUID().toString()) // admission request UID, not the pod's
            .put("subResource", "eviction")
            .put("requestSubResource", "eviction")
            .put("name", pod)
            .put("namespace", NAMESPACE)
            .put("operation", "CREATE")
            .put("dryRun", false);
    request.set("kind", gvkEviction);
    request.set("requestKind", gvkEviction);
    request.set("resource", gvrPods);
    request.set("requestResource", gvrPods);
    request.putObject("userInfo").put("username", "drain-guard-local-test");
    request.set("object", eviction);

    ObjectNode review =
        Json.newObject().put("apiVersion", "admission.k8s.io/v1").put("kind", "AdmissionReview");
    review.set("request", request);

    HttpRequest httpReq =
        HttpRequest.newBuilder(URI.create("https://127.0.0.1:" + serverPort + "/validate"))
            .header("Content-Type", "application/json")
            // Above --request-deadline (25s), which drain-guard answers within.
            .timeout(Duration.ofSeconds(30))
            .POST(HttpRequest.BodyPublishers.ofString(Json.stringify(review)))
            .build();
    HttpResponse<String> httpResp = https.send(httpReq, HttpResponse.BodyHandlers.ofString());
    assertEquals("HTTP status from /validate: " + httpResp.body(), 200, httpResp.statusCode());

    // A denial is still HTTP 200; the decision is in response.allowed and response.status.
    JsonNode response = Json.parse(httpResp.body()).path("response");
    assertEquals(request.get("uid").asText(), response.path("uid").asText());
    EvictResult result =
        new EvictResult(
            response.path("allowed").asBoolean(),
            response.path("status").path("code").asInt(0),
            response.path("status").path("message").asText(null));
    log.info("Evict {}: {}", pod, result);
    return result;
  }

  /** Retries while the check runs past --validation-wait; the retry gets the recorded result. */
  private EvictResult evictUntilDecided(String pod) throws Exception {
    long deadline = System.nanoTime() + Duration.ofSeconds(60).toNanos();
    EvictResult result = evict(pod);
    while (result.inProgress() && System.nanoTime() < deadline) {
      Thread.sleep(2000);
      result = evict(pod);
      log.info("Got eviction in-progress: {}", result.inProgress());
    }
    return result;
  }

  private static EvictResult retryUntil(
      Callable<EvictResult> call, Predicate<EvictResult> done, Duration timeout, String what)
      throws Exception {
    long deadline = System.nanoTime() + timeout.toNanos();
    EvictResult result = call.call();
    while (!done.test(result)) {
      if (System.nanoTime() >= deadline) {
        fail("Timed out after " + timeout + " waiting for " + what + "; last: " + result);
      }
      Thread.sleep(3000);
      result = call.call();
    }
    return result;
  }

  private static void assertAllowed(EvictResult r) {
    assertTrue("expected allowed, got " + r, r.allowed());
  }

  private static void assertDenied(EvictResult r, String messagePart) {
    assertFalse("expected denied, got " + r, r.allowed());
    assertEquals("status code of " + r, 429, r.code());
    assertThat(r.message(), containsString(messagePart));
  }
}
