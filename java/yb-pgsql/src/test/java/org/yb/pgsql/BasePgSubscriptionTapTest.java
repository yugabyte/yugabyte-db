// Copyright (c) YugabyteDB, Inc.
//
// Licensed under the Apache License, Version 2.0 (the "License"); you may not use this file except
// in compliance with the License.  You may obtain a copy of the License at
//
// http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software distributed under the License
// is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express
// or implied.  See the License for the specific language governing permissions and limitations
// under the License.
//
package org.yb.pgsql;

import static org.yb.AssertionWrappers.fail;

import java.io.BufferedReader;
import java.io.File;
import java.io.IOException;
import java.io.InputStreamReader;
import java.net.InetSocketAddress;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.sql.Connection;
import java.sql.ResultSet;
import java.sql.Statement;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;
import java.util.Map;
import java.util.TreeMap;
import java.util.TreeSet;
import java.util.concurrent.TimeUnit;
import java.util.function.Predicate;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

import org.apache.commons.io.FileUtils;
import org.junit.AfterClass;
import org.junit.Assume;
import org.junit.Before;
import org.junit.BeforeClass;
import org.junit.Rule;
import org.junit.Test;
import org.junit.rules.TestRule;
import org.junit.rules.TestWatcher;
import org.junit.runner.Description;
import org.junit.runners.Parameterized;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;
import org.yb.client.IsInitDbDoneResponse;
import org.yb.client.TestUtils;
import org.yb.minicluster.MiniYBCluster;
import org.yb.minicluster.MiniYBClusterBuilder;
import org.yb.util.EnvAndSysPropertyUtil;
import org.yb.util.ProcessUtil;
import org.yb.util.Timeouts;

/**
 * Runs the logical replication subscriber TAP tests (src/postgres/src/test/subscription/t, with
 * the harness in src/postgres/src/test/yb_subscription) as JUnit tests, one per .pl file, between
 * two YugabyteDB clusters.  A port, yb.port.NAME.pl, runs in place of upstream's NAME.pl;
 * yb.orig.*.pl are YugabyteDB's own.
 *
 * The harness (YbSubscriptionCommon.pm) needs two separate clusters rather than two databases of
 * one: both nodes use the database 'postgres', and the publisher and subscriber each get reset
 * as a whole between tests.  The base class's miniCluster is the subscriber; the publisher is a
 * second MiniYBCluster that lives for the whole class.  Both are kept across tests, since the
 * harness resets them itself, and recreated only after a failure so one broken test does not
 * leave state for the next.
 *
 * Both clusters get BasePgSubscriptionLifecycleTest's subscription flags, which
 * start_yb_clusters.sh copies, plus the few the TAP tests need on top.  The two flag sets are
 * the same apart from the replica identity, so either cluster can publish and subscribe:
 * 030_origin and 100_bugs put nodes that do both on each of them.
 */
public abstract class BasePgSubscriptionTapTest extends BasePgSubscriptionLifecycleTest {
  private static final Logger LOG = LoggerFactory.getLogger(BasePgSubscriptionTapTest.class);

  protected static final File YB_TAP_DIR =
      new File(TestUtils.findYbRootDir(), "src/postgres/src/test/yb_subscription");
  protected static final File PG_TAP_DIR =
      new File(TestUtils.findYbRootDir(), "src/postgres/src/test/subscription");

  // The publisher, started after the subscriber and torn down with it.
  protected static MiniYBCluster publisherCluster;

  // False from the start of a test until it passes or skips, so cleanUpAfter can tell a failed
  // (or timed out) test and recreate both clusters.
  private static boolean lastTestSucceeded = true;

  // A rule, not an @Before: rules wrap every @Before, superclass ones included, so a setup
  // failure in any of them also counts as a failed test.
  @Rule
  public final TestRule markTestStarted = new TestWatcher() {
    @Override
    protected void starting(Description description) {
      lastTestSucceeded = false;
    }
  };

  // Files skipped whole, because they fail with a YugabyteDB publisher and subscriber.  Set
  // YB_TAP_RUN_KNOWN_FAILURES=1 to run them.  030 and 100 die before they can report the rest of
  // their results; the others are to become TODO blocks in ports, once a run shows which of
  // their assertions fail.
  private static final Map<String, String> KNOWN_FAILURES = new TreeMap<>();
  static {
    KNOWN_FAILURES.put("003_constraints", "a column trigger on the subscriber");
    KNOWN_FAILURES.put("013_partition", "a replica trigger records INSERT for an UPDATE");
    KNOWN_FAILURES.put("030_origin",
        "a YugabyteDB publisher ignores origin = none (yb_decode.c never calls FilterByOrigin), "
        + "so A <-> B sends each row back to where it came from");
    KNOWN_FAILURES.put("031_column_list", "column lists on partitions");
    KNOWN_FAILURES.put("037_except", "the slot query API is off");
    KNOWN_FAILURES.put("100_bugs",
        "UNLOGGED tables are logged, so FOR ALL TABLES checks their replica identity, then "
        + "REPLICA IDENTITY USING INDEX, which YugabyteDB does not support; it also attaches a "
        + "SEQUENCE slot, which the apply worker refuses");
  }

  private static final Pattern PLAN_RE =
      Pattern.compile("^1\\.\\.(\\d+)(?:\\s*#\\s*(?i:skip)\\s*(.*))?$");
  private static final Pattern NOT_OK_RE = Pattern.compile("^not ok \\d+.*");
  private static final Pattern TODO_RE = Pattern.compile("#\\s*TODO\\b", Pattern.CASE_INSENSITIVE);
  private static final Pattern OK_TODO_RE = Pattern.compile("^ok \\d+.*#\\s*TODO\\b",
      Pattern.CASE_INSENSITIVE);

  @Override
  public int getTestMethodTimeoutSec() {
    // 270 alone holds connections quiet for longer than wal_sender_timeout several times.
    return 1800;
  }

  @Override
  protected int getReplicationFactor() {
    return 1;
  }

  @Override
  protected int getInitialNumMasters() {
    return 1;
  }

  // One tserver: 206 builds connection strings for other nodes by swapping only the host, which
  // reaches nothing in a MiniCluster where every tserver has its own port too.  206 then skips.
  @Override
  protected int getInitialNumTServers() {
    return 1;
  }

  // JUnit's timeout also covers @Before and @After, and when it fires the next test starts while
  // this one's cleanUpAfter may still be running.  So a TAP file gets the test's budget less this
  // much, and is stopped as an ordinary failure before JUnit's timeout.
  private static final long TEARDOWN_MARGIN_MS = TimeUnit.MINUTES.toMillis(2);

  private final String tapTest;

  // JUnit creates the test object just before the timeout starts.
  private final long createdAtMs = System.currentTimeMillis();

  protected BasePgSubscriptionTapTest(String tapTest) {
    this.tapTest = tapTest;
  }

  @Parameterized.Parameters(name = "{0}")
  public static List<Object[]> parameters() {
    return discoverTapTests(name -> !isApplyBatchTest(name));
  }

  /**
   * The apply batching files: every yb.orig file with "apply" in its name.  They run in the
   * TestPgSubscriptionTapBatch classes, since with them one class runs past surefire's per-class
   * fork timeout.
   */
  protected static boolean isApplyBatchTest(String name) {
    return name.startsWith("yb.orig.") && name.contains("apply");
  }

  @Test
  public void testTap() throws Exception {
    runTapTest(tapTest);
  }

  /**
   * The replica identity the publisher's new tables get, which is the variable under test: each
   * subclass runs every file under one of them.  The subscriber's tables stay DEFAULT; their
   * replica identity does not affect apply.
   */
  protected abstract String publisherReplicaIdentity();

  // Without IPC::Run every file fails with "no TAP plan"; say what is missing once instead.
  @BeforeClass
  public static void checkPerl() throws Exception {
    Process p = new ProcessBuilder(perl(), "-MIPC::Run", "-e1").redirectErrorStream(true).start();
    if (!p.waitFor(60, TimeUnit.SECONDS) || p.exitValue() != 0) {
      fail("The subscriber TAP tests need perl's IPC::Run: install it (dnf install perl-IPC-Run) "
           + "or point YB_TAP_PERL at a perl that has it");
    }
  }

  private static String perl() {
    String perl = System.getenv("YB_TAP_PERL");
    return perl == null || perl.isEmpty() ? "perl" : perl;
  }

  /** Extra ysql_pg_conf_csv settings for the subscriber only. */
  protected List<String> extraSubscriberPgConf() {
    return Collections.emptyList();
  }

  @Override
  protected Map<String, String> getMasterFlags() {
    Map<String, String> flagMap = super.getMasterFlags();
    // The DDL replication files stream yb_xcluster_ddl_replication.ddl_queue, which masters and
    // tservers must agree to publish.
    flagMap.put("ysql_yb_publish_ddl_queue", "true");
    return flagMap;
  }

  @Override
  protected Map<String, String> getTServerFlags() {
    return tserverFlags("subscriber", "DEFAULT", extraSubscriberPgConf());
  }

  private Map<String, String> tserverFlags(String role, String replicaIdentity,
                                           List<String> extraPgConf) {
    Map<String, String> flagMap = super.getTServerFlags();
    // The gflag, not only the GUC: the master builds a stream's replica identities from the
    // DocDB schema, which follows the gflag, while pg_class follows the GUC.
    flagMap.put("ysql_yb_default_replica_identity", replicaIdentity);
    appendToYsqlPgConf(flagMap, "yb_default_replica_identity=" + replicaIdentity);
    flagMap.put("ysql_yb_publish_ddl_queue", "true");
    // The tests drop and recreate their databases, and DROP DATABASE waits on a
    // ProcSignalBarrier that an auto-analyze backend connecting to it never absorbs.
    flagMap.put("ysql_enable_auto_analyze", "false");
    // 015_stream and 016_stream_subxact update rows their own transaction inserted.
    flagMap.put("cdc_enable_intra_transactional_before_image", "true");
    // yugabyted's planner, which the suite is characterised under.
    appendToYsqlPgConf(flagMap, "yb_enable_cbo=on");
    // 010_truncate asks for 6 with append_conf, which cannot change a running server.
    appendToYsqlPgConf(flagMap, "max_logical_replication_workers=6");
    // Tests drop and recreate subscriptions often; a walsender whose subscriber went away
    // holds its slot until this runs out.
    appendToYsqlPgConf(flagMap, "wal_sender_timeout=6s");
    // wait_for_catchup waits for the subscription slot's restart time, which moves once per
    // this interval (60s by default).
    flagMap.put("cdcsdk_update_restart_time_interval_secs", "1");
    // Tests read the servers' logs through pg_current_logfile(), which is empty unless the
    // logging collector is on.  The tserver turns it on only when it logs to files itself, and
    // MiniCluster's --logtostderr comes last on the command line, so turn it on here instead.
    // Postgres output then goes to this directory rather than to the test log.
    File logDir = new File(TestUtils.getBaseTmpDir(),
        "pg_subscription_tap_logs/" + role + "-" + System.nanoTime());
    logDir.mkdirs();
    appendToYsqlPgConf(flagMap, "logging_collector=on");
    appendToYsqlPgConf(flagMap, "log_directory='" + logDir.getPath() + "'");
    for (String conf : extraPgConf) {
      appendToYsqlPgConf(flagMap, conf);
    }
    return flagMap;
  }

  @Before
  public void startPublisherBefore() throws Exception {
    if (publisherCluster != null) {
      return;
    }
    LOG.info("Starting the publisher cluster");
    publisherCluster = new MiniYBClusterBuilder()
        .numMasters(1)
        .numTservers(1)
        .replicationFactor(1)
        .numShardsPerTServer(getNumShardsPerTServer())
        .defaultTimeoutMs(DEFAULT_SLEEP)
        .testClassName(getClass().getName() + "-publisher")
        .masterFlags(getMasterFlags())
        .commonTServerFlags(
            tserverFlags("publisher", publisherReplicaIdentity(), Collections.emptyList()))
        .enableYsql(true)
        .build();
    if (!publisherCluster.waitForTabletServers(1)) {
      fail("The publisher's tablet server never registered");
    }
    TestUtils.waitFor(() -> {
      IsInitDbDoneResponse resp = publisherCluster.getClient().getIsInitDbDone();
      String error = resp.getInitDbError();
      if (resp.hasError() || (error != null && !error.isEmpty())) {
        throw new RuntimeException("publisher initdb failed: " + error);
      }
      return resp.isDone();
    }, 600000);
    TestUtils.waitFor(() -> runYsqlsh(publisherConnstr(), "SELECT 1") == 0, 120000);
  }

  // initPostgresBefore creates the test role before every test, and the cluster outlives a test.
  @Override
  protected Connection createTestRole() throws Exception {
    try (Connection conn = getConnectionBuilder().withUser(DEFAULT_PG_USER).connect();
         Statement stmt = conn.createStatement();
         ResultSet rs = stmt.executeQuery(
             "SELECT 1 FROM pg_roles WHERE rolname = '" + TEST_PG_USER + "'")) {
      if (rs.next()) {
        return getConnectionBuilder().connect();
      }
    }
    return super.createTestRole();
  }

  @Override
  public void cleanUpAfter() throws Exception {
    // Unlike BasePgSQLTest, keep the clusters for the next test unless this one failed.
    if (!lastTestSucceeded) {
      LOG.info("Recreating both clusters after a failed test");
      markClusterNeedsRecreation();
      destroyPublisher();
    }
  }

  @AfterClass
  public static void destroyPublisherAfterClass() throws Exception {
    destroyPublisher();
  }

  private static void destroyPublisher() throws Exception {
    if (publisherCluster != null) {
      publisherCluster.shutdown();
      publisherCluster = null;
    }
  }

  /**
   * The TAP tests the shell runner would run that include accepts: upstream files, a port in
   * place of its file.
   */
  protected static List<Object[]> discoverTapTests(Predicate<String> include) {
    TreeSet<String> names = new TreeSet<>();
    File dir = new File(PG_TAP_DIR, "t");
    File[] files = dir.listFiles((d, n) -> n.endsWith(".pl"));
    if (files == null) {
      throw new IllegalStateException("No TAP tests found in " + dir);
    }
    // A port goes by its upstream file's name, with or without that file beside it.
    for (File f : files) {
      String name = f.getName().replaceFirst("^yb\\.port\\.", "").replaceFirst("\\.pl$", "");
      if (include.test(name)) {
        names.add(name);
      }
    }
    List<Object[]> params = new ArrayList<>();
    for (String name : names) {
      params.add(new Object[] {name});
    }
    return params;
  }

  private static File resolveTapFile(String name) {
    File port = new File(PG_TAP_DIR, "t/yb.port." + name + ".pl");
    return port.exists() ? port : new File(PG_TAP_DIR, "t/" + name + ".pl");
  }

  private static String connstr(MiniYBCluster cluster) {
    InetSocketAddress addr = cluster.getPostgresContactPoints().get(0);
    return String.format("host=%s port=%d user=%s", addr.getHostString(), addr.getPort(),
                         DEFAULT_PG_USER);
  }

  protected String publisherConnstr() {
    return connstr(publisherCluster);
  }

  protected String subscriberConnstr() {
    return connstr(miniCluster) + " dbname=yugabyte";
  }

  private File ysqlsh() {
    return new File(pgBinDir, "ysqlsh");
  }

  private int runYsqlsh(String connstr, String sql) throws Exception {
    Process p = new ProcessBuilder(ysqlsh().getPath(), connstr + " dbname=yugabyte", "-XAtq",
                                   "-c", sql)
        .redirectErrorStream(true).redirectOutput(new File("/dev/null")).start();
    return p.waitFor(60, TimeUnit.SECONDS) ? p.exitValue() : -1;
  }

  /**
   * A configure setting from the PostgreSQL build, as the PostgreSQL makefiles would export it:
   * the upstream tests read some from the environment and die if they are unset.
   */
  private static String pgConfigureVar(String name, String dflt) throws Exception {
    File makefile = new File(TestUtils.getBuildRootDir(), "postgres_build/src/Makefile.global");
    if (makefile.exists()) {
      Pattern re = Pattern.compile("^" + name + "\\s*=\\s*(\\S*)");
      for (String line : Files.readAllLines(makefile.toPath(), StandardCharsets.UTF_8)) {
        Matcher m = re.matcher(line);
        if (m.find() && !m.group(1).isEmpty()) {
          return m.group(1);
        }
      }
    }
    return dflt;
  }

  private static String publisherTserverRpcAddr() {
    return publisherCluster.getTabletServers().keySet().iterator().next().toString();
  }

  /**
   * Runs one TAP file to completion and turns its result into a JUnit one: pass, skip (a
   * skip_all plan) or fail.  Like prove, a failing test marked # TODO counts as passing.
   */
  protected void runTapTest(String name) throws Exception {
    if (KNOWN_FAILURES.containsKey(name) &&
        !EnvAndSysPropertyUtil.isEnvVarOrSystemPropertyTrue("YB_TAP_RUN_KNOWN_FAILURES")) {
      lastTestSucceeded = true;
      Assume.assumeTrue(name + ": known failure: " + KNOWN_FAILURES.get(name)
          + " (set YB_TAP_RUN_KNOWN_FAILURES=1 to run it)", false);
    }

    File tapFile = resolveTapFile(name);
    File testDir = new File(TestUtils.getBaseTmpDir(), "pg_subscription_tap/" + name);
    FileUtils.deleteQuietly(testDir);
    new File(testDir, "tmp_check").mkdirs();
    new File(testDir, "log").mkdirs();

    List<String> cmd = new ArrayList<>();
    cmd.add(perl());
    cmd.add("-I" + new File(PG_TAP_DIR.getParentFile(), "perl"));
    cmd.add("-I" + YB_TAP_DIR);
    // -M runs before the script body, so Cluster->new() is patched before the test calls it.
    cmd.add("-MYbSubscriptionCommon");
    cmd.add(tapFile.getPath());

    ProcessBuilder pb = new ProcessBuilder(cmd).directory(YB_TAP_DIR).redirectErrorStream(true);
    Map<String, String> env = pb.environment();
    env.put("PATH", pgBinDir + File.pathSeparator + env.getOrDefault("PATH", ""));
    env.put("PG_PUBLISHER_CONNSTR", publisherConnstr());
    env.put("PG_PUBLISHER_PSQL_PATH", ysqlsh().getPath());
    env.put("YB_SUBSCRIBER_CONNSTR", subscriberConnstr());
    env.put("YB_YSQLSH_PATH", ysqlsh().getPath());
    env.put("YB_PUBLISHER_TSERVER_RPC_ADDR", publisherTserverRpcAddr());
    // For connection strings a test builds itself from host and port (100_bugs).
    env.put("PGUSER", "yugabyte");
    // The server is handed paths under these, so they must be absolute.
    env.put("TESTDIR", testDir.getPath());
    env.put("TESTDATADIR", new File(testDir, "tmp_check").getPath());
    env.put("TESTLOGDIR", new File(testDir, "log").getPath());
    env.put("with_icu", pgConfigureVar("with_icu", "no"));
    env.put("enable_injection_points", pgConfigureVar("enable_injection_points", "no"));

    LOG.info("Running TAP test {}: {}", name, String.join(" ", cmd));
    long start = System.currentTimeMillis();
    Process proc = pb.start();
    int pid = ProcessUtil.pidOfProcess(proc);
    // Read on another thread: a read from a pipe ignores interrupts, so reading on this one would
    // keep a hung test from ever reaching the timeout below.
    List<String> output = Collections.synchronizedList(new ArrayList<>());
    Thread reader = new Thread(() -> {
      try (BufferedReader in = new BufferedReader(
               new InputStreamReader(proc.getInputStream(), StandardCharsets.UTF_8))) {
        String line;
        while ((line = in.readLine()) != null) {
          LOG.info("tap|{}| {}", name, line);
          output.add(line);
        }
      } catch (IOException e) {
        LOG.warn("Reading the output of TAP test {} failed", name, e);
      }
    }, "tap-" + name);
    reader.setDaemon(true);
    reader.start();
    long budgetMs = TimeUnit.SECONDS.toMillis(TestUtils.finalizeTestTimeoutSec(
        Timeouts.adjustTimeoutSecForBuildType(getTestMethodTimeoutSec())));
    long waitMs = Math.max(0, createdAtMs + budgetMs - TEARDOWN_MARGIN_MS
                              - System.currentTimeMillis());
    boolean exited = false;
    try {
      exited = proc.waitFor(waitMs, TimeUnit.MILLISECONDS);
    } finally {
      // Also reached when JUnit's timeout interrupts the wait.  Kill the psql children first, as
      // they would outlive perl.
      if (!exited) {
        try {
          new ProcessBuilder("pkill", "-KILL", "-P", Integer.toString(pid)).start().waitFor();
        } catch (IOException e) {
          LOG.warn("Could not run pkill; the psql children of TAP test {} may outlive it", name, e);
        }
        proc.destroyForcibly().waitFor();
      }
    }
    // The pipe closes once perl and its children are gone; a grandchild that kept it open must
    // not hold the test.
    reader.join(TimeUnit.SECONDS.toMillis(30));
    long elapsedSec = (System.currentTimeMillis() - start) / 1000;
    if (!exited) {
      fail("TAP test " + name + " (" + tapFile + ") killed after " + elapsedSec + " s, "
           + TEARDOWN_MARGIN_MS / 1000 + " s before the test's timeout");
    }
    int exitCode = proc.exitValue();
    LOG.info("TAP test {} exited with {} after {} s", name, exitCode, elapsedSec);

    List<String> failures = new ArrayList<>();
    List<String> todoPasses = new ArrayList<>();
    String plan = null;
    String skipReason = null;
    boolean bailedOut = false;
    synchronized (output) {
      for (String line : output) {
        Matcher planMatcher = PLAN_RE.matcher(line);
        if (planMatcher.matches()) {
          plan = planMatcher.group(1);
          skipReason = planMatcher.group(2);
        } else if (NOT_OK_RE.matcher(line).matches() && !TODO_RE.matcher(line).find()) {
          failures.add(line);
        } else if (OK_TODO_RE.matcher(line).find()) {
          todoPasses.add(line);
        } else if (line.startsWith("Bail out!")) {
          bailedOut = true;
        }
      }
    }
    if (!todoPasses.isEmpty()) {
      LOG.info("TAP test {}: TODO tests that now pass: {}", name, todoPasses);
    }

    if (exitCode == 0 && "0".equals(plan)) {
      lastTestSucceeded = true;
      Assume.assumeTrue(name + " skipped itself: " + skipReason, false);
    }
    List<String> problems = new ArrayList<>();
    if (exitCode != 0) {
      problems.add("exit code " + exitCode);
    }
    if (bailedOut) {
      problems.add("bailed out");
    }
    if (plan == null) {
      problems.add("no TAP plan");
    }
    if (!failures.isEmpty()) {
      problems.add("failed: " + failures);
    }
    if (!problems.isEmpty()) {
      fail("TAP test " + name + " (" + tapFile + "): " + String.join("; ", problems));
    }
    lastTestSucceeded = true;
  }
}
