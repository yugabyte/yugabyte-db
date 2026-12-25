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

import java.sql.Connection;
import java.sql.ResultSet;
import java.sql.Statement;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.HashSet;
import java.util.List;
import java.util.Set;
import java.util.regex.Pattern;
import org.junit.Before;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;
import org.yb.client.TestUtils;
import org.yb.minicluster.LogErrorListener;
import org.yb.minicluster.MiniYBDaemon;
import org.yb.util.BuildTypeUtil;

/**
 * Data-consistency matrix over table shapes, column types and index types.  A subclass lists
 * tables (a shape, its column types, its indexes, the rows to preload and the DML to stream), and
 * runMatrix replicates them all through one subscription and checks, after the initial copy and
 * again after streaming:
 *  - every table reads the same on both sides;
 *  - every lsm index on the subscriber agrees with its table (checkIndexes);
 *  - every probe query returns the same rows on the subscriber with its index forced (the plan
 *    is checked) as with a sequential scan, and as on the publisher.  The probes are what cover
 *    the indexes checkIndexes does not take: ybgin and ybhnsw.
 *
 * The replica identity applies to the tables that do not pin one.
 */
public abstract class BasePgSubscriptionSchemaConsistencyTest
    extends BasePgSubscriptionConsistencyTest {
  private static final Logger LOG =
      LoggerFactory.getLogger(BasePgSubscriptionSchemaConsistencyTest.class);

  /** How long the subscriber gets to match after the copy, and after the DML. */
  private static final long MATRIX_TIMEOUT_MS = BuildTypeUtil.adjustTimeout(180000);

  /**
   * How long a table marked as a known failure gets to match.  Those are checked after the
   * others, by when the subscription has caught up.
   */
  private static final long KNOWN_FAILURE_TIMEOUT_MS = BuildTypeUtil.adjustTimeout(30000);

  /** Raised from the default 40 so that a top-k over the small vector tables is exact. */
  protected static final int HNSW_EF_SEARCH = 400;

  /** The extensions created on the publisher, which a table's needs are checked against. */
  private final Set<String> publisherExtensions = new HashSet<>();

  /** ERROR lines from the tserver log, for the failure message of a table that never matches. */
  private final List<String> errorLines = Collections.synchronizedList(new ArrayList<>());

  protected BasePgSubscriptionSchemaConsistencyTest(String replicaIdentity, String applyMode) {
    super(replicaIdentity, applyMode);
  }

  protected BasePgSubscriptionSchemaConsistencyTest(boolean pgPublisher, String replicaIdentity,
                                                    String applyMode) {
    super(pgPublisher, replicaIdentity, applyMode);
  }

  /** Extensions created in both databases before any table. */
  protected List<String> extensions() {
    return Arrays.asList("citext", "hstore", "pg_trgm", "vector");
  }

  /**
   * Creates the extensions, those the publisher has on it, and collects the tserver's ERROR
   * lines.  Runs after the base class has created the databases.
   */
  @Before
  public void initSchemaConsistency() throws Exception {
    Set<String> available = new HashSet<>(textColumn(fetchRows(pubConn,
        "SELECT name FROM pg_available_extensions")));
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

  /** Whether the publisher has the extension ext, created by initSchemaConsistency. */
  protected boolean publisherHas(String ext) {
    return publisherExtensions.contains(ext);
  }

  // ---------------------------------------------------------------------------
  //  The matrix
  // ---------------------------------------------------------------------------

  /** Why a table fails in a mode, or null where it is expected to pass. */
  @FunctionalInterface
  protected interface KnownFailure {
    String reason(String identity, boolean buffered, boolean pgPublisher);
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
    KnownFailure knownFailure = (identity, buffered, pgPublisher) -> null;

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
    exec(subConn, createSubscriptionSql(SUB_NAME, PUB_NAME, "copy_data = true"));
    // A partitioned table is published as its partitions, so the count comes from the publisher.
    String published = scalar(pubConn, "SELECT count(*) FROM pg_publication_tables "
                                       + "WHERE pubname = '" + PUB_NAME + "'");
    TestUtils.waitFor(() -> published.equals(scalar(subConn,
        "SELECT count(*) FROM pg_subscription_rel sr "
        + "JOIN pg_subscription s ON sr.srsubid = s.oid "
        + "WHERE s.subname = '" + SUB_NAME + "' AND sr.srsubstate = 'r'")),
        MATRIX_TIMEOUT_MS, POLL_INTERVAL_MS);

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

    LOG.info("Matrix {} publisher {} {} took {} ms", replicaIdentity,
             isPgPublisher() ? "PostgreSQL" : "YugabyteDB", applyMode,
             System.currentTimeMillis() - start);
    if (!failures.isEmpty()) {
      fail(String.join("\n", failures));
    }
  }

  /**
   * Checks every table, those marked as known failures last and through expectFailure, and adds
   * what is wrong with the others to failures.
   */
  private void checkAll(List<Table> tables, String phase, List<String> failures)
      throws Exception {
    long start = System.currentTimeMillis();
    List<Table> marked = new ArrayList<>();
    for (Table t : tables) {
      if (knownFailure(t) != null) {
        marked.add(t);
        continue;
      }
      String problem = checkTable(t, phase, MATRIX_TIMEOUT_MS);
      if (problem != null) {
        failures.add(problem);
      }
    }
    for (Table t : marked) {
      expectFailure(knownFailure(t), () -> {
        String problem = checkTable(t, phase, KNOWN_FAILURE_TIMEOUT_MS);
        if (problem != null) {
          fail(problem);
        }
      });
    }
    LOG.info("Checked the {} phase in {} ms", phase, System.currentTimeMillis() - start);
  }

  private String knownFailure(Table t) {
    return t.knownFailure.reason(replicaIdentity, isBuffered(), isPgPublisher());
  }

  /** Returns what is wrong with the table, or null. */
  private String checkTable(Table t, String phase, long timeoutMs) throws Exception {
    String where = t.name + " (" + phase + ")";
    try {
      TestUtils.waitFor(() -> rowsAsText(pubConn, t.name).equals(rowsAsText(subConn, t.name)),
                        timeoutMs, POLL_INTERVAL_MS);
    } catch (Exception e) {
      return where + ": the subscriber does not match the publisher: "
             + describeDiff(rowsAsText(pubConn, t.name), rowsAsText(subConn, t.name))
             + "; apply_error_count " + applyErrorCount() + "; last errors " + lastErrors();
    }
    try {
      checkIndexes(where, t.name);
    } catch (AssertionError e) {
      return e.getMessage();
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
    // A whole-name match: gin_j must not match gin_jp.
    boolean usesIndex = Pattern.compile(Pattern.quote(p.plan) + "\\b").matcher(planText).find();
    if (!usesIndex || planText.contains("Seq Scan")) {
      return "the forced plan of [" + p.sql + "] does not use " + p.plan + ":\n" + planText;
    }
    List<String> idxRows = withSettings(subConn, indexForced(), efSearch, p.hint + p.sql,
                                        p.ordered);
    if (!seqRows.equals(pubRows)) {
      return "[" + p.sql + "] by seq scan differs from the publisher: "
             + describeDiff(pubRows, seqRows);
    }
    if (!idxRows.equals(seqRows)) {
      return "[" + p.sql + "] by " + p.plan + " differs from a seq scan: "
             + describeDiff(seqRows, idxRows).replace("publisher", "seq scan")
                 .replace("subscriber", "index scan")
             + (p.ordered ? " (in order: " + seqRows + " vs " + idxRows + ")" : "");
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

  // ---------------------------------------------------------------------------
  //  SQL helpers
  // ---------------------------------------------------------------------------

  /** sql with its generate_series(%d, %d) over from to to. */
  protected static String series(String sql, int from, int to) {
    return sql.replace("generate_series(%d, %d)", "generate_series(" + from + ", " + to + ")");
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
}
