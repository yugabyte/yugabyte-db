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

import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.sql.Connection;
import java.sql.DriverManager;
import java.sql.ResultSet;
import java.sql.SQLException;
import java.sql.Statement;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Properties;
import java.util.Set;
import java.util.concurrent.TimeUnit;
import java.util.regex.Matcher;
import java.util.regex.Pattern;
import org.apache.commons.io.FileUtils;
import org.apache.commons.io.IOUtils;
import org.junit.After;
import org.junit.AfterClass;
import org.junit.Assume;
import org.junit.Before;
import org.junit.runners.Parameterized;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;
import org.yb.client.TestUtils;
import org.yb.minicluster.LogErrorListener;
import org.yb.minicluster.MiniYBDaemon;
import org.yb.util.BuildTypeUtil;

/**
 * Data-consistency matrix for the logical replication subscriber.  A subclass lists tables (a
 * shape, its column types, its indexes, the rows to preload and the DML to stream), and
 * runMatrix replicates them all through one subscription and checks, after the initial copy and
 * again after streaming:
 *  - every table reads the same on both sides, as row text in a fixed order;
 *  - every lsm index on the subscriber passes yb_index_check();
 *  - every probe query returns the same rows on the subscriber with its index forced (the plan
 *    is checked) as with a sequential scan, and as on the publisher.  The probes are what cover
 *    the indexes yb_index_check() does not take: ybgin and ybhnsw.
 *
 * Each test runs under every combination of the replica identity of the tables that do not pin
 * one and yb_subscription_apply_buffer_writes.  The identity is set on both sides; the GUC is a
 * tserver flag, so it relies on the cluster being recreated for every test method.
 *
 * The publisher is pub_db on the same cluster, or, where postgresPublisher() says so, a
 * PostgreSQL server the class starts (PostgresPublisher).  The table specs are written for
 * YugabyteDB; forPostgres rewrites what PostgreSQL does not take.
 */
public abstract class BasePgSubscriptionConsistencyTest extends BasePgSubscriptionLifecycleTest {
  private static final Logger LOG = LoggerFactory.getLogger(BasePgSubscriptionConsistencyTest.class);

  protected static final long TIMEOUT_MS = BuildTypeUtil.adjustTimeout(180000);

  /**
   * How long a table marked as a known failure gets to match.  Those are checked after the
   * others, by when the subscription has caught up.
   */
  private static final long KNOWN_FAILURE_TIMEOUT_MS = BuildTypeUtil.adjustTimeout(30000);

  /** Raised from the default 40 so that a top-k over the small vector tables is exact. */
  protected static final int HNSW_EF_SEARCH = 400;

  protected final String replicaIdentity;
  protected final boolean bufferWrites;

  protected Connection pubConn;
  protected Connection subConn;

  /** The extensions created on the publisher, which a table's needs are checked against. */
  private final Set<String> publisherExtensions = new HashSet<>();

  /** ERROR lines from the tserver log, for the failure message of a table that never matches. */
  private final List<String> errorLines = Collections.synchronizedList(new ArrayList<>());

  protected BasePgSubscriptionConsistencyTest(String replicaIdentity, boolean bufferWrites) {
    this.replicaIdentity = replicaIdentity;
    this.bufferWrites = bufferWrites;
  }

  @Parameterized.Parameters(name = "{0}_buffer_{1}")
  public static List<Object[]> modes() {
    List<Object[]> modes = new ArrayList<>();
    for (String identity : Arrays.asList("CHANGE", "DEFAULT", "FULL")) {
      modes.add(new Object[] {identity, true});
      modes.add(new Object[] {identity, false});
    }
    return modes;
  }

  /** The modes of a PostgreSQL publisher, which has no REPLICA IDENTITY CHANGE. */
  protected static List<Object[]> postgresModes() {
    List<Object[]> modes = new ArrayList<>();
    for (String identity : Arrays.asList("DEFAULT", "FULL")) {
      modes.add(new Object[] {identity, true});
      modes.add(new Object[] {identity, false});
    }
    return modes;
  }

  /**
   * Whether the publisher is a PostgreSQL server rather than pub_db on the cluster.  A subclass
   * that says so also declares @Parameters modes() returning postgresModes(), hiding this one's.
   */
  protected boolean postgresPublisher() {
    return false;
  }

  @AfterClass
  public static void stopPostgresPublisher() throws Exception {
    PostgresPublisher.stop();
  }

  @Override
  protected int getInitialNumTServers() {
    return 1;
  }

  @Override
  protected int getReplicationFactor() {
    return 1;
  }

  @Override
  protected Map<String, String> getTServerFlags() {
    Map<String, String> flagMap = super.getTServerFlags();
    appendToYsqlPgConf(flagMap,
        "yb_subscription_apply_buffer_writes=" + (bufferWrites ? "on" : "off"));
    return flagMap;
  }

  /** Whether pub_db and sub_db are colocated databases. */
  protected boolean colocated() {
    return false;
  }

  /** Extensions created in both databases before any table. */
  protected List<String> extensions() {
    return Arrays.asList("citext", "hstore", "pg_trgm", "vector");
  }

  @Before
  public void initConsistencyDatabases() throws Exception {
    String with = colocated() ? " WITH COLOCATION = true" : "";
    try (Statement stmt = connection.createStatement()) {
      if (!postgresPublisher()) {
        stmt.execute("CREATE DATABASE " + PUB_DB + with);
      }
      stmt.execute("CREATE DATABASE " + SUB_DB + with);
    }
    pubConn = postgresPublisher() ? PostgresPublisher.get().recreateDatabase(PUB_DB)
                                  : getConnectionBuilder().withDatabase(PUB_DB).connect();
    subConn = getConnectionBuilder().withDatabase(SUB_DB).connect();
    Set<String> available = new HashSet<>(fetch(pubConn,
        "SELECT name FROM pg_available_extensions"));
    publisherExtensions.clear();
    for (String ext : extensions()) {
      if (available.contains(ext)) {
        exec(pubConn, "CREATE EXTENSION " + ext);
        publisherExtensions.add(ext);
      }
      exec(subConn, "CREATE EXTENSION " + ext);
    }
    errorLines.clear();
    for (MiniYBDaemon tserver : miniCluster.getTabletServers().values()) {
      tserver.getLogPrinter().addErrorListener(new LogErrorListener() {
        @Override
        public void handleLine(String line) {
          if (line.contains("ERROR:")) {
            errorLines.add(line);
          }
        }

        @Override
        public void reportErrorsAtEnd() {
        }
      });
    }
  }

  /** Frees the slots; the cluster is recreated for the next test method. */
  @After
  public void tearDownConsistency() throws Exception {
    if (pubConn == null || subConn == null) {
      return;
    }
    try {
      exec(subConn, "ALTER SUBSCRIPTION " + SUB_NAME + " DISABLE");
      exec(subConn, "ALTER SUBSCRIPTION " + SUB_NAME + " SET (slot_name = NONE)");
      exec(subConn, "DROP SUBSCRIPTION " + SUB_NAME);
      if (!postgresPublisher()) {
        exec(pubConn, "SELECT pg_drop_replication_slot(slot_name) FROM pg_replication_slots");
      }
    } catch (Exception e) {
      LOG.warn("Failed to drop the subscription during cleanup", e);
    }
    pubConn.close();
    subConn.close();
    if (postgresPublisher()) {
      // The server outlives the cluster, so its slots and pub_db have to go here.
      PostgresPublisher.get().dropDatabase(PUB_DB);
    }
  }

  /** Whether the publisher has the extension ext, created by initConsistencyDatabases. */
  protected boolean publisherHas(String ext) {
    return publisherExtensions.contains(ext);
  }

  // ---------------------------------------------------------------------------
  //  The matrix
  // ---------------------------------------------------------------------------

  /** Why a table fails in a mode, or null where it is expected to pass. */
  @FunctionalInterface
  protected interface KnownFailure {
    String reason(String identity, boolean bufferWrites, boolean postgresPublisher);
  }

  /** A query that has to read the same through an index as through a sequential scan. */
  protected static final class Probe {
    final String hint;
    final String sql;
    final String plan;
    final boolean ordered;
    final boolean vector;

    private Probe(String hint, String sql, String plan, boolean ordered, boolean vector) {
      this.hint = hint;
      this.sql = sql;
      this.plan = plan;
      this.ordered = ordered;
      this.vector = vector;
    }
  }

  /**
   * One replicated table.  ddl runs on both sides, and publisherDdl and subscriberDdl on one;
   * preload runs on the publisher before the subscription exists, stream after its tables are
   * ready.
   */
  protected static final class Table {
    final String name;
    final List<String> ddl = new ArrayList<>();
    final List<String> publisherDdl = new ArrayList<>();
    final List<String> subscriberDdl = new ArrayList<>();
    final List<String> identityTargets = new ArrayList<>();
    final List<String> preload = new ArrayList<>();
    final List<String> stream = new ArrayList<>();
    final List<Probe> probes = new ArrayList<>();
    final List<String> needs = new ArrayList<>();
    String pinnedIdentity;
    String orderBy = "k";
    KnownFailure knownFailure = (identity, buffer, postgres) -> null;

    protected Table(String name) {
      this.name = name;
      identityTargets.add(name);
    }

    protected Table ddl(String... statements) {
      ddl.addAll(Arrays.asList(statements));
      return this;
    }

    protected Table publisherDdl(String... statements) {
      publisherDdl.addAll(Arrays.asList(statements));
      return this;
    }

    protected Table subscriberDdl(String... statements) {
      subscriberDdl.addAll(Arrays.asList(statements));
      return this;
    }

    /** The replica identity is set on these relations too, such as partitions. */
    protected Table alsoIdentity(String... relations) {
      identityTargets.addAll(Arrays.asList(relations));
      return this;
    }

    /** Extensions the table needs; a publisher without one of them skips the table. */
    protected Table needs(String... extensions) {
      needs.addAll(Arrays.asList(extensions));
      return this;
    }

    /** Pins the replica identity rather than taking the test's. */
    protected Table identity(String identity) {
      pinnedIdentity = identity;
      return this;
    }

    protected Table orderBy(String orderBy) {
      this.orderBy = orderBy;
      return this;
    }

    protected Table preload(String... statements) {
      preload.addAll(Arrays.asList(statements));
      return this;
    }

    protected Table stream(String... statements) {
      stream.addAll(Arrays.asList(statements));
      return this;
    }

    /**
     * A probe whose forced plan names index, with an IndexScan hint naming it unless the table
     * is partitioned, where only enable_seqscan = off forces the index.
     */
    protected Table probe(String index, String sql) {
      return probe("IndexScan", index, sql);
    }

    protected Table probeIndexOnly(String index, String sql) {
      return probe("IndexOnlyScan", index, sql);
    }

    private Table probe(String scan, String index, String sql) {
      String hint = index == null ? "" : "/*+" + scan + "(" + name + " " + index + ")*/ ";
      String plan = index == null ? "Index"
          : (scan.equals("IndexOnlyScan") ? "Index Only Scan using " : "Index Scan using ")
            + index;
      probes.add(new Probe(hint, sql, plan, false, false));
      return this;
    }

    /** An ordered top-k over a ybhnsw index. */
    protected Table probeTopK(String index, String sql) {
      probes.add(new Probe("/*+IndexScan(" + name + " " + index + ")*/ ", sql,
                           "Index Scan using " + index, true, true));
      return this;
    }

    /**
     * Marks the table as failing for a known product bug, in the modes where reason returns
     * one.  A known failure that passes fails the test, so the marker goes once the bug is fixed.
     */
    protected Table knownFailure(KnownFailure reason) {
      knownFailure = reason;
      return this;
    }
  }

  /**
   * Creates the tables on both sides, preloads them, subscribes with copy_data = true, checks,
   * streams the DML, and checks again.
   */
  protected void runMatrix(List<Table> allTables) throws Exception {
    long start = System.currentTimeMillis();
    List<Table> tables = new ArrayList<>();
    for (Table t : allTables) {
      if (publisherExtensions.containsAll(t.needs)) {
        tables.add(t);
      } else {
        LOG.warn("Skipping {}: the publisher lacks one of the extensions {}", t.name, t.needs);
      }
    }
    List<String> names = new ArrayList<>();
    for (Table t : tables) {
      String identity = t.pinnedIdentity != null ? t.pinnedIdentity : replicaIdentity;
      for (String sql : t.ddl) {
        execOnPublisher(sql);
        exec(subConn, sql);
      }
      for (String rel : t.identityTargets) {
        execOnPublisher("ALTER TABLE " + rel + " REPLICA IDENTITY " + identity);
        exec(subConn, "ALTER TABLE " + rel + " REPLICA IDENTITY " + identity);
      }
      for (String sql : t.publisherDdl) {
        execOnPublisher(sql);
      }
      for (String sql : t.subscriberDdl) {
        exec(subConn, sql);
      }
      for (String sql : t.preload) {
        execOnPublisher(sql);
      }
      names.add(t.name);
    }
    LOG.info("Created and preloaded {} in {} ms", names, System.currentTimeMillis() - start);

    exec(pubConn, "CREATE PUBLICATION " + PUB_NAME + " FOR TABLE " + String.join(", ", names));
    exec(subConn, postgresPublisher()
        ? PostgresPublisher.get().subscriptionSql(SUB_NAME, PUB_DB, PUB_NAME, "copy_data = true")
        : createSubscriptionSql(SUB_NAME, PUB_NAME, "copy_data = true"));
    String published = scalar(pubConn, "SELECT count(*) FROM pg_publication_tables "
                                       + "WHERE pubname = '" + PUB_NAME + "'");
    TestUtils.waitFor(() -> published.equals(scalar(subConn,
        "SELECT count(*) FROM pg_subscription_rel sr "
        + "JOIN pg_subscription s ON sr.srsubid = s.oid "
        + "WHERE s.subname = '" + SUB_NAME + "' AND sr.srsubstate = 'r'")),
        TIMEOUT_MS, POLL_INTERVAL_MS);

    List<String> failures = new ArrayList<>();
    checkAll(tables, "copy", failures);

    long streamStart = System.currentTimeMillis();
    for (Table t : tables) {
      for (String sql : t.stream) {
        execOnPublisher(sql);
      }
    }
    LOG.info("Streamed the DML in {} ms", System.currentTimeMillis() - streamStart);
    checkAll(tables, "stream", failures);

    LOG.info("Matrix {} publisher {} buffer_writes={} took {} ms", replicaIdentity,
             postgresPublisher() ? "PostgreSQL" : "YugabyteDB", bufferWrites,
             System.currentTimeMillis() - start);
    if (!failures.isEmpty()) {
      fail(String.join("\n", failures));
    }
  }

  private void checkAll(List<Table> tables, String phase, List<String> failures)
      throws Exception {
    long start = System.currentTimeMillis();
    List<Table> ordered = new ArrayList<>();
    for (boolean marked : new boolean[] {false, true}) {
      for (Table t : tables) {
        if ((t.knownFailure.reason(replicaIdentity, bufferWrites, postgresPublisher()) != null)
            == marked) {
          ordered.add(t);
        }
      }
    }
    for (Table t : ordered) {
      String known = t.knownFailure.reason(replicaIdentity, bufferWrites, postgresPublisher());
      String problem = checkTable(t, phase, known == null ? TIMEOUT_MS : KNOWN_FAILURE_TIMEOUT_MS);
      if (known == null && problem != null) {
        failures.add(problem);
      } else if (known != null && problem == null) {
        failures.add(t.name + " (" + phase + "): passes but is marked as a known failure: "
                     + known);
      } else if (known != null) {
        LOG.info("Known failure, {}: {}", known, problem);
      }
    }
    LOG.info("Checked the {} phase in {} ms", phase, System.currentTimeMillis() - start);
  }

  /** Returns what is wrong with the table, or null. */
  private String checkTable(Table t, String phase, long timeoutMs) throws Exception {
    String where = t.name + " (" + phase + ")";
    // Sorted again here: text keys sort by each side's collation, which may differ.
    String rowsSql = "SELECT t::text FROM " + t.name + " t ORDER BY " + t.orderBy;
    try {
      TestUtils.waitFor(() -> sorted(fetch(pubConn, rowsSql)).equals(
                                  sorted(fetch(subConn, rowsSql))),
                        timeoutMs, POLL_INTERVAL_MS);
    } catch (Exception e) {
      return where + ": the subscriber does not match the publisher: "
             + firstDifference(sorted(fetch(pubConn, rowsSql)), sorted(fetch(subConn, rowsSql)))
             + "; apply_error_count " + scalar(subConn,
                 "SELECT apply_error_count FROM pg_stat_subscription_stats "
                 + "WHERE subname = '" + SUB_NAME + "'")
             + "; last errors " + lastErrors();
    }

    List<String> indexes = fetch(subConn,
        "SELECT c.relname FROM pg_index i JOIN pg_class c ON c.oid = i.indexrelid "
        + "JOIN pg_am a ON a.oid = c.relam "
        + "WHERE i.indrelid IN (SELECT relid FROM pg_partition_tree('" + t.name + "')) "
        + "AND NOT i.indisprimary AND a.amname = 'lsm' AND c.relkind = 'i' ORDER BY 1");
    for (String index : indexes) {
      try {
        String bad = scalar(subConn, "SELECT count(*) FROM yb_index_check('" + index
                                     + "'::regclass)");
        if (!"0".equals(bad)) {
          return where + ": yb_index_check(" + index + ") returned " + bad + " rows";
        }
      } catch (SQLException e) {
        return where + ": yb_index_check(" + index + "): " + e.getMessage();
      }
    }

    for (Probe p : t.probes) {
      String problem = checkProbe(p);
      if (problem != null) {
        return where + ": " + problem;
      }
    }
    return null;
  }

  private String checkProbe(Probe p) throws Exception {
    String efSearch = p.vector ? "SET hnsw.ef_search = " + HNSW_EF_SEARCH : null;
    List<String> pubRows = withSettings(pubConn, seqScanOnly(), efSearch, p.sql, p.ordered);
    List<String> seqRows = withSettings(subConn, seqScanOnly(), efSearch, p.sql, p.ordered);
    List<String> plan = withSettings(subConn, indexForced(), efSearch,
                                     p.hint + "EXPLAIN (COSTS OFF) " + p.sql, true);
    String planText = String.join("\n", plan);
    if (!planText.contains(p.plan) || planText.contains("Seq Scan")) {
      return "the forced plan of [" + p.sql + "] does not use " + p.plan + ":\n" + planText;
    }
    List<String> idxRows = withSettings(subConn, indexForced(), efSearch, p.hint + p.sql,
                                        p.ordered);
    if (!seqRows.equals(pubRows)) {
      return "[" + p.sql + "] by seq scan differs from the publisher: "
             + firstDifference(pubRows, seqRows);
    }
    if (!idxRows.equals(seqRows)) {
      return "[" + p.sql + "] by " + p.plan + " differs from a seq scan: "
             + firstDifference(seqRows, idxRows);
    }
    if (seqRows.isEmpty()) {
      return "[" + p.sql + "] returns no rows, so it checks nothing";
    }
    return null;
  }

  private static String seqScanOnly() {
    return "SET enable_seqscan = on; SET enable_indexscan = off; "
           + "SET enable_indexonlyscan = off; SET enable_bitmapscan = off";
  }

  private static String indexForced() {
    return "SET enable_seqscan = off; SET enable_indexscan = on; "
           + "SET enable_indexonlyscan = on; SET enable_bitmapscan = off";
  }

  private List<String> withSettings(Connection conn, String settings, String extra, String sql,
                                    boolean ordered) throws Exception {
    try {
      exec(conn, settings);
      if (extra != null) {
        exec(conn, extra);
      }
      List<String> rows = fetchRowText(conn, sql);
      if (!ordered) {
        Collections.sort(rows);
      }
      return rows;
    } finally {
      exec(conn, "RESET ALL");
    }
  }

  private String lastErrors() {
    synchronized (errorLines) {
      int from = Math.max(0, errorLines.size() - 3);
      return errorLines.subList(from, errorLines.size()).toString();
    }
  }

  /** The first row that differs, as the text around the first character that does. */
  private static String firstDifference(List<String> want, List<String> got) {
    for (int i = 0; i < Math.min(want.size(), got.size()); i++) {
      String w = want.get(i);
      String g = got.get(i);
      if (!w.equals(g)) {
        int pos = 0;
        while (pos < Math.min(w.length(), g.length()) && w.charAt(pos) == g.charAt(pos)) {
          pos++;
        }
        return "row " + i + " from character " + pos + ": want " + around(w, pos) + ", got "
               + around(g, pos);
      }
    }
    return "want " + want.size() + " rows, got " + got.size();
  }

  private static String around(String s, int pos) {
    int from = Math.max(0, pos - 60);
    int to = Math.min(s.length(), pos + 60);
    return (from > 0 ? "..." : "") + s.substring(from, to) + (to < s.length() ? "..." : "")
           + " (" + s.length() + " chars)";
  }

  // ---------------------------------------------------------------------------
  //  SQL helpers
  // ---------------------------------------------------------------------------

  private static List<String> sorted(List<String> rows) {
    List<String> copy = new ArrayList<>(rows);
    Collections.sort(copy);
    return copy;
  }

  /** Runs sql on the publisher, rewritten for PostgreSQL if that is the publisher. */
  protected void execOnPublisher(String sql) throws Exception {
    exec(pubConn, postgresPublisher() ? forPostgres(sql) : sql);
  }

  private static final Pattern HASH_GROUP = Pattern.compile("\\(([^()]*)\\) HASH(?=[,)])");
  private static final Pattern PRIMARY_KEY = Pattern.compile("PRIMARY KEY \\(([^()]*)\\)");

  /**
   * The YugabyteDB statement sql as PostgreSQL takes it: no HASH columns or ASC/DESC in a
   * primary key, no SPLIT or colocation clause, gin and hnsw for ybgin and ybhnsw, and ctid for
   * ybctid.
   */
  static String forPostgres(String sql) {
    String s = sql.replace("USING ybgin", "USING gin")
        .replace("USING ybhnsw", "USING hnsw")
        .replace("ybctid", "ctid")
        .replace(" WITH (colocation = false)", "")
        .replaceAll(" SPLIT INTO \\d+ TABLETS", "")
        .replaceAll(" SPLIT AT VALUES \\(.*\\)$", "");
    // A HASH column, not PARTITION BY HASH.
    s = HASH_GROUP.matcher(s).replaceAll("$1").replaceAll(" HASH(?=[,)])", "");
    Matcher m = PRIMARY_KEY.matcher(s);
    StringBuffer out = new StringBuffer();
    while (m.find()) {
      m.appendReplacement(out, Matcher.quoteReplacement(
          "PRIMARY KEY (" + m.group(1).replaceAll(" (ASC|DESC)", "") + ")"));
    }
    m.appendTail(out);
    return out.toString();
  }

  /**
   * A PostgreSQL server for a class to publish from, started on first use and stopped with the
   * class.  The binaries come from YB_SUBSCRIPTION_PG_BINDIR, else from the pg_ctl on PATH that
   * is not YugabyteDB's own; with neither, the tests that want one are skipped.  initdb runs into
   * the test's tmp dir, with trust authentication and the C locale.
   */
  static final class PostgresPublisher {
    private static final String USER = "postgres";
    private static PostgresPublisher instance;
    private static String unavailable;

    private final File bindir;
    private final File dataDir;
    private final int port;

    private PostgresPublisher(File bindir, File dataDir, int port) {
      this.bindir = bindir;
      this.dataDir = dataDir;
      this.port = port;
    }

    static synchronized PostgresPublisher get() throws Exception {
      if (instance == null && unavailable == null) {
        File bindir = findBindir();
        if (bindir == null) {
          unavailable = "no PostgreSQL to publish from: set YB_SUBSCRIPTION_PG_BINDIR to the bin "
                        + "directory of a PostgreSQL install, or put its pg_ctl on PATH";
        } else {
          instance = start(bindir);
        }
      }
      Assume.assumeTrue(unavailable, unavailable == null);
      return instance;
    }

    static synchronized void stop() throws Exception {
      if (instance == null) {
        return;
      }
      PostgresPublisher pg = instance;
      instance = null;
      pg.run(60, new File(pg.bindir, "pg_ctl").getPath(), "-D", pg.dataDir.getPath(),
             "-m", "fast", "-w", "stop");
      FileUtils.deleteDirectory(pg.dataDir);
    }

    private static File findBindir() throws Exception {
      String env = System.getenv("YB_SUBSCRIPTION_PG_BINDIR");
      List<String> dirs = env != null && !env.isEmpty()
          ? Collections.singletonList(env)
          : Arrays.asList(System.getenv("PATH").split(File.pathSeparator));
      for (String dir : dirs) {
        File pgCtl = new File(dir, "pg_ctl");
        if (!pgCtl.canExecute() || !new File(dir, "initdb").canExecute()
            || !new File(dir, "postgres").canExecute()) {
          continue;
        }
        Process p = new ProcessBuilder(pgCtl.getPath(), "--version")
            .redirectErrorStream(true).start();
        String version = IOUtils.toString(p.getInputStream(), StandardCharsets.UTF_8);
        p.waitFor();
        if (!version.contains("-YB-")) {
          LOG.info("PostgreSQL publisher from {}: {}", dir, version.trim());
          return new File(dir);
        }
      }
      return null;
    }

    private static PostgresPublisher start(File bindir) throws Exception {
      int port = TestUtils.findFreePort("127.0.0.1");
      File dataDir = new File(TestUtils.getBaseTmpDir(), "pg_publisher_" + port);
      PostgresPublisher pg = new PostgresPublisher(bindir, dataDir, port);
      pg.run(120, new File(bindir, "initdb").getPath(), "-D", dataDir.getPath(), "-U", USER,
             "-A", "trust", "-E", "UTF8", "--locale=C", "--no-sync");
      Files.write(new File(dataDir, "postgresql.conf").toPath(), String.join("\n",
          "port = " + port,
          "listen_addresses = '127.0.0.1'",
          "unix_socket_directories = ''",
          "wal_level = logical",
          "max_replication_slots = 20",
          "max_wal_senders = 20",
          "fsync = off",
          "").getBytes(StandardCharsets.UTF_8), java.nio.file.StandardOpenOption.APPEND);
      pg.run(120, new File(bindir, "pg_ctl").getPath(), "-D", dataDir.getPath(),
             "-l", new File(dataDir, "postgresql.log").getPath(), "-w", "-t", "60", "start");
      Runtime.getRuntime().addShutdownHook(new Thread(() -> {
        try {
          stop();
        } catch (Exception e) {
          LOG.warn("Failed to stop the PostgreSQL publisher", e);
        }
      }));
      return pg;
    }

    /** Runs a command to completion; its output goes to a file, which a daemon cannot hold. */
    private void run(int timeoutSec, String... command) throws Exception {
      File log = File.createTempFile("pg_publisher_cmd", ".log");
      try {
        Process p = new ProcessBuilder(command).redirectErrorStream(true)
            .redirectOutput(log).start();
        if (!p.waitFor(timeoutSec, TimeUnit.SECONDS)) {
          p.destroyForcibly();
          throw new IOException(String.join(" ", command) + " timed out");
        }
        if (p.exitValue() != 0) {
          throw new IOException(String.join(" ", command) + " exited with " + p.exitValue()
              + ": " + new String(Files.readAllBytes(log.toPath()), StandardCharsets.UTF_8));
        }
      } finally {
        log.delete();
      }
    }

    Connection connect(String db) throws Exception {
      Properties props = new Properties();
      props.setProperty("user", USER);
      return DriverManager.getConnection(
          "jdbc:yugabytedb://127.0.0.1:" + port + "/" + db, props);
    }

    /** Drops db, after the replication slots, which would hold it. */
    void dropDatabase(String db) throws Exception {
      try (Connection admin = connect("postgres")) {
        String active = "SELECT count(*) FROM pg_replication_slots WHERE active";
        try {
          TestUtils.waitFor(() -> "0".equals(scalar(admin, active)), 30000);
        } catch (Exception e) {
          exec(admin, "SELECT pg_terminate_backend(active_pid) FROM pg_replication_slots "
                      + "WHERE active");
          TestUtils.waitFor(() -> "0".equals(scalar(admin, active)), 30000);
        }
        exec(admin, "SELECT pg_drop_replication_slot(slot_name) FROM pg_replication_slots");
        exec(admin, "DROP DATABASE IF EXISTS " + db + " WITH (FORCE)");
      }
    }

    Connection recreateDatabase(String db) throws Exception {
      dropDatabase(db);
      try (Connection admin = connect("postgres")) {
        exec(admin, "CREATE DATABASE " + db);
      }
      return connect(db);
    }

    String subscriptionSql(String subName, String db, String pubName, String withOptions) {
      return String.format(
          "CREATE SUBSCRIPTION %s CONNECTION 'host=127.0.0.1 port=%d dbname=%s user=%s' "
          + "PUBLICATION %s WITH (%s)", subName, port, db, USER, pubName, withOptions);
    }
  }

  /** sql with its generate_series(%d, %d) over from to to. */
  protected static String series(String sql, int from, int to) {
    return sql.replace("generate_series(%d, %d)", "generate_series(" + from + ", " + to + ")");
  }

  /** The first column of every row, as text. */
  protected static List<String> fetch(Connection conn, String sql) throws Exception {
    List<String> rows = new ArrayList<>();
    try (Statement stmt = conn.createStatement();
         ResultSet rs = stmt.executeQuery(sql)) {
      while (rs.next()) {
        rows.add(rs.getString(1));
      }
    }
    return rows;
  }

  /** Every column of every row, joined with '|', NULL as \N. */
  private static List<String> fetchRowText(Connection conn, String sql) throws Exception {
    List<String> rows = new ArrayList<>();
    try (Statement stmt = conn.createStatement();
         ResultSet rs = stmt.executeQuery(sql)) {
      int cols = rs.getMetaData().getColumnCount();
      while (rs.next()) {
        StringBuilder row = new StringBuilder();
        for (int i = 1; i <= cols; i++) {
          String v = rs.getString(i);
          row.append(i > 1 ? "|" : "").append(v == null ? "\\N" : v);
        }
        rows.add(row.toString());
      }
    }
    return rows;
  }

  protected static void exec(Connection conn, String sql) throws Exception {
    try (Statement stmt = conn.createStatement()) {
      stmt.execute(sql);
    } catch (SQLException e) {
      throw new SQLException(e.getMessage() + "\nin: " + sql, e.getSQLState(), e);
    }
  }

  protected static String scalar(Connection conn, String sql) throws Exception {
    try (Statement stmt = conn.createStatement();
         ResultSet rs = stmt.executeQuery(sql)) {
      return rs.next() ? rs.getString(1) : null;
    }
  }
}
