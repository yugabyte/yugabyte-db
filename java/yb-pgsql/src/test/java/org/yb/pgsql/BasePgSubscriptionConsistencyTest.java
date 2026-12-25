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
import java.sql.Connection;
import java.sql.SQLException;
import java.sql.Statement;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.regex.Matcher;
import java.util.regex.Pattern;
import org.junit.After;
import org.junit.AfterClass;
import org.junit.Assume;
import org.junit.Before;
import org.junit.runners.Parameterized;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;

/**
 * Data-consistency checks for the subscriber: a test runs a workload on the publisher, and the
 * subscriber must end up holding exactly the publisher's rows, with sound indexes.  The publisher
 * is the oracle, so a test states only the workload, never the expected rows.
 *
 * Every test runs under each publisher replica identity, with the apply worker's write buffering
 * (yb_subscription_apply_buffer_writes) on and off.  applyPgConf() holds the apply worker's
 * settings for a test; they are tserver flags, so they rely on the cluster being recreated for
 * every test method.
 *
 * The publisher is the cluster's own pub_db, or, in the *PgPublisher subclasses, a stock
 * PostgreSQL server (PgSubscriptionPostgresPublisher) started once per class.  Those run DEFAULT
 * and FULL only, since CHANGE is YugabyteDB's, and are skipped when no PostgreSQL is found.  Tests
 * reach the publisher only through pubConn, execOnPublisher(), newPublisherConnection() and
 * createSubscriptionSql(), and write their DDL for YugabyteDB: forPostgres() rewrites it.
 *
 * BasePgSubscriptionTxnConsistencyTest and BasePgSubscriptionSchemaConsistencyTest build the two
 * kinds of test on this: transaction workloads checked at fences, and a matrix of table shapes,
 * types and indexes.
 */
public abstract class BasePgSubscriptionConsistencyTest extends BasePgSubscriptionApplyTest {
  private static final Logger LOG =
      LoggerFactory.getLogger(BasePgSubscriptionConsistencyTest.class);

  /** yb_subscription_apply_buffer_writes on. */
  protected static final String BUFFERED = "buffered";
  /** yb_subscription_apply_buffer_writes off. */
  protected static final String UNBUFFERED = "unbuffered";

  private static final int MAX_DIFF_ROWS = 10;
  private static final int MAX_DIFF_ROW_CHARS = 300;

  protected final String applyMode;

  /** Publish from a stock PostgreSQL server rather than from the cluster. */
  protected final boolean pgPublisher;

  /** The PostgreSQL publisher of the class running, started by its first test. */
  private static PgSubscriptionPostgresPublisher pgServer;

  /** Expected failures that were hit, reported at the end of the test. */
  private final List<String> expectedFailuresHit = new ArrayList<>();

  /** The tolerated apply errors logged so far. */
  private long applyErrorsLogged = 0;

  private static final long TOLERATED_LOG_WAIT_MS = 10000;

  protected BasePgSubscriptionConsistencyTest(String replicaIdentity, String applyMode) {
    this(false, replicaIdentity, applyMode);
  }

  protected BasePgSubscriptionConsistencyTest(boolean pgPublisher, String replicaIdentity,
                                              String applyMode) {
    super(replicaIdentity);
    this.pgPublisher = pgPublisher;
    this.applyMode = applyMode;
  }

  @Parameterized.Parameters(name = "{0}_{1}")
  public static List<Object[]> consistencyParameters() {
    List<Object[]> params = new ArrayList<>();
    for (String ri : Arrays.asList("CHANGE", "DEFAULT", "FULL")) {
      for (String mode : Arrays.asList(BUFFERED, UNBUFFERED)) {
        params.add(new Object[] {ri, mode});
      }
    }
    return params;
  }

  /**
   * The parameters with a PostgreSQL publisher, which has no REPLICA IDENTITY CHANGE.  A
   * *PgPublisher subclass returns these from its own consistencyParameters(), hiding the above.
   */
  public static List<Object[]> pgPublisherParameters() {
    List<Object[]> params = new ArrayList<>();
    for (String ri : Arrays.asList("DEFAULT", "FULL")) {
      for (String mode : Arrays.asList(BUFFERED, UNBUFFERED)) {
        params.add(new Object[] {ri, mode});
      }
    }
    return params;
  }

  protected boolean isBuffered() {
    return BUFFERED.equals(applyMode);
  }

  @Override
  protected Map<String, String> getTServerFlags() {
    Map<String, String> flagMap = super.getTServerFlags();
    for (String conf : applyPgConf()) {
      appendToYsqlPgConf(flagMap, conf);
    }
    for (String conf : extraPgConf()) {
      appendToYsqlPgConf(flagMap, conf);
    }
    return flagMap;
  }

  /**
   * The apply worker's ysql_pg_conf_csv entries for a test; a PostgreSQL publisher never gets
   * them.
   */
  protected List<String> applyPgConf() {
    return Collections.singletonList(
        "yb_subscription_apply_buffer_writes=" + (isBuffered() ? "on" : "off"));
  }

  /**
   * Extra ysql_pg_conf_csv entries for a class; the publisher and subscriber share them.  A
   * PostgreSQL publisher gets those without the yb_ prefix.
   */
  protected List<String> extraPgConf() {
    return Collections.emptyList();
  }

  /** Whether pub_db and sub_db are colocated databases; only sub_db on a PostgreSQL publisher. */
  protected boolean colocated() {
    return false;
  }

  /**
   * Replaces BasePgSubscriptionApplyTest's: the databases may be colocated, and pubConn may point
   * at a fresh pub_db on the PostgreSQL publisher, which is started here by the class's first test.
   */
  @Before
  @Override
  public void initPubSubDatabases() throws Exception {
    if (pgPublisher) {
      File bindir = PgSubscriptionPostgresPublisher.bindir();
      Assume.assumeTrue("No PostgreSQL to publish from: set YB_SUBSCRIPTION_PG_BINDIR, or put "
                        + "pg_ctl and initdb on PATH", bindir != null);
      if (pgServer == null) {
        List<String> conf = new ArrayList<>();
        for (String entry : extraPgConf()) {
          if (!entry.startsWith("yb_")) {
            conf.add(entry);
          }
        }
        pgServer = PgSubscriptionPostgresPublisher.start(bindir, conf);
      }
    }
    String with = colocated() ? " WITH COLOCATION = true" : "";
    try (Statement stmt = connection.createStatement()) {
      if (!pgPublisher) {
        stmt.execute("CREATE DATABASE " + PUB_DB + with);
      }
      stmt.execute("CREATE DATABASE " + SUB_DB + with);
    }
    if (pgPublisher) {
      pgServer.recreateDatabase(PUB_DB);
      pubConn = pgServer.connect(PUB_DB);
    } else {
      pubConn = getConnectionBuilder().withDatabase(PUB_DB).connect();
    }
    subConn = getConnectionBuilder().withDatabase(SUB_DB).connect();
  }

  /** Each expected failure the test hit, with how often, so a log reader need not search. */
  @After
  public void reportExpectedFailures() {
    if (expectedFailuresHit.isEmpty()) {
      return;
    }
    Map<String, Integer> counts = new LinkedHashMap<>();
    for (String reason : expectedFailuresHit) {
      counts.merge(reason, 1, Integer::sum);
    }
    LOG.info("Expected failures hit by this test (reason=times): {}", counts);
  }

  @AfterClass
  public static void stopPostgresPublisher() {
    if (pgServer != null) {
      pgServer.stop();
      pgServer = null;
    }
  }

  protected boolean isPgPublisher() {
    return pgPublisher;
  }

  /** Another session on the publisher, for workloads with concurrent writers. */
  protected Connection newPublisherConnection() throws Exception {
    return pgPublisher ? pgServer.connect(PUB_DB)
                       : getConnectionBuilder().withDatabase(PUB_DB).connect();
  }

  @Override
  protected String createSubscriptionSql(String subName, String pubName, String withOptions) {
    if (!pgPublisher) {
      return super.createSubscriptionSql(subName, pubName, withOptions);
    }
    return String.format("CREATE SUBSCRIPTION %s CONNECTION '%s' PUBLICATION %s WITH (%s)",
                         subName, pgServer.connstr(PUB_DB), pubName, withOptions);
  }

  /** Runs sql on the publisher, rewritten by forPostgres() if that is PostgreSQL. */
  @Override
  protected void execOnPublisher(String sql) throws Exception {
    exec(pubConn, pgPublisher ? forPostgres(sql) : sql);
  }

  private static final Pattern HASH_GROUP = Pattern.compile("\\(([^()]*)\\) HASH(?=[,)])");
  private static final Pattern PRIMARY_KEY = Pattern.compile("PRIMARY KEY \\(([^()]*)\\)");

  /**
   * The YugabyteDB statement sql as PostgreSQL takes it: no HASH columns or ASC/DESC in a primary
   * key (YugabyteDB uses them to choose hash or range sharding), no SPLIT or colocation clause,
   * gin and hnsw for ybgin and ybhnsw, and ctid for ybctid.
   */
  protected static String forPostgres(String sql) {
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
          "PRIMARY KEY (" + m.group(1).replaceAll("\\s+(ASC|DESC)\\b", "") + ")"));
    }
    m.appendTail(out);
    return out.toString();
  }

  // ---------------------------------------------------------------------------
  //  Checks
  // ---------------------------------------------------------------------------

  /**
   * The rows of table as text, sorted, so the comparison is independent of scan order and of
   * each side's collation.
   */
  protected static List<String> rowsAsText(Connection conn, String table) throws Exception {
    List<String> rows = textColumn(fetchRowsStatic(conn, "SELECT t::text FROM " + table + " t"));
    Collections.sort(rows);
    return rows;
  }

  /** Fails with the rows only one side has, if the two sides differ. */
  protected void checkSameRows(String what, String table) throws Exception {
    List<String> pub = rowsAsText(pubConn, table);
    List<String> sub = rowsAsText(subConn, table);
    if (!pub.equals(sub)) {
      fail(what + ": " + table + " differs (" + pub.size() + " rows on the publisher, "
           + sub.size() + " on the subscriber); " + describeDiff(pub, sub));
    }
  }

  /**
   * Rows only on the publisher and rows only on the subscriber, as multisets, truncated; and,
   * when both sides have one, where the first of each starts to differ.
   */
  protected static String describeDiff(List<String> pub, List<String> sub) {
    List<String> onlyPub = new ArrayList<>(pub);
    List<String> onlySub = new ArrayList<>(sub);
    for (String r : sub) {
      onlyPub.remove(r);
    }
    for (String r : pub) {
      onlySub.remove(r);
    }
    String diff = "only on the publisher: " + truncate(onlyPub) + "; only on the subscriber: "
                  + truncate(onlySub);
    if (!onlyPub.isEmpty() && !onlySub.isEmpty()) {
      String p = onlyPub.get(0);
      String s = onlySub.get(0);
      int pos = 0;
      while (pos < Math.min(p.length(), s.length()) && p.charAt(pos) == s.charAt(pos)) {
        pos++;
      }
      diff += "; the first of each differ from character " + pos + ": " + around(p, pos)
              + " vs " + around(s, pos);
    }
    return diff;
  }

  private static String truncate(List<String> rows) {
    List<String> shown = new ArrayList<>();
    for (String r : rows.subList(0, Math.min(rows.size(), MAX_DIFF_ROWS))) {
      shown.add(r.length() <= MAX_DIFF_ROW_CHARS ? r
                : r.substring(0, MAX_DIFF_ROW_CHARS) + "...(" + r.length() + " chars)");
    }
    return rows.size() <= MAX_DIFF_ROWS ? shown.toString()
           : shown + " and " + (rows.size() - MAX_DIFF_ROWS) + " more";
  }

  private static String around(String s, int pos) {
    int from = Math.max(0, pos - 60);
    int to = Math.min(s.length(), pos + 60);
    return (from > 0 ? "..." : "") + s.substring(from, to) + (to < s.length() ? "..." : "");
  }

  /**
   * Checks each secondary lsm index of table, or of its partitions, on the subscriber two ways:
   * yb_index_check() must report nothing, and a scan forced through the index must return the
   * same rows as a sequential scan.  The forced scan is a full scan in index order (ORDER BY the
   * index's first key, in its direction), which a range index can serve with no condition; it
   * misses no row, NULLs included.  A partial index is compared with the rows its predicate
   * selects.  A hash index cannot be scanned in full, so it gets yb_index_check() only; ybgin and
   * ybhnsw take neither check and are left to queries that use them.
   */
  protected void checkIndexes(String what, String table) throws Exception {
    List<List<String>> indexes = fetchRows(subConn,
        "SELECT c.relname, i.indexrelid::oid, a.amname, i.indrelid::regclass::text, "
        + "pg_get_indexdef(i.indexrelid, 1, true), (i.indoption[0] & 1) = 1, "
        + "pg_get_expr(i.indpred, i.indrelid), pg_get_indexdef(i.indexrelid) "
        + "FROM pg_index i JOIN pg_class c ON c.oid = i.indexrelid "
        + "JOIN pg_am a ON a.oid = c.relam "
        // pg_partition_tree() returns no rows for a table that is not partitioned.  relkind 'i'
        // leaves out a partitioned table's own indexes, which hold no rows.
        + "WHERE i.indrelid IN (SELECT '" + table + "'::regclass "
        + "                     UNION ALL SELECT relid FROM pg_partition_tree('" + table + "')) "
        + "AND c.relkind = 'i' AND NOT i.indisprimary ORDER BY c.relname");
    List<String> checked = new ArrayList<>();
    for (List<String> index : indexes) {
      String name = index.get(0);
      String oid = index.get(1);
      String am = index.get(2);
      String relation = index.get(3);
      String firstKey = index.get(4);
      boolean desc = "t".equals(index.get(5));
      String where = index.get(6) == null ? "" : " WHERE " + index.get(6);
      if (!"lsm".equals(am)) {
        LOG.info("{}: {} is a {} index; left to the queries that use it", what, name, am);
        continue;
      }

      List<List<String>> problems = fetchRows(subConn,
          "SELECT error_category, ybctid::text, ybbasectid::text "
          + "FROM yb_index_check(" + oid + ", false, 10)");
      if (!problems.isEmpty()) {
        fail(what + ": yb_index_check(" + name + ") on the subscriber reports " + problems);
      }
      if (index.get(7).contains(" HASH")) {
        LOG.info("{}: {} is a hash index; checked with yb_index_check only", what, name);
        continue;
      }

      String scan = "SELECT t::text FROM " + relation + " t" + where;
      String indexScan = "/*+ IndexScan(t " + name + ") */ " + scan
                         + " ORDER BY " + firstKey + (desc ? " DESC" : "");
      String plan = explain(subConn, indexScan);
      if (!plan.contains(name)) {
        fail(what + ": could not force a scan through " + name + "; plan: " + plan);
      }
      List<String> viaIndex = textColumn(fetchRows(subConn, indexScan));
      List<String> viaTable = textColumn(fetchRows(subConn, "/*+ SeqScan(t) */ " + scan));
      Collections.sort(viaIndex);
      Collections.sort(viaTable);
      if (!viaIndex.equals(viaTable)) {
        fail(what + ": " + name + " disagrees with " + relation + " on the subscriber; "
             + describeDiff(viaTable, viaIndex).replace("publisher", "table")
                 .replace("subscriber", "index"));
      }
      checked.add(name + " (" + viaIndex.size() + " rows)");
    }
    if (!checked.isEmpty()) {
      LOG.info("{}: indexes of {} agree with it: {}", what, table, String.join(", ", checked));
    }
  }

  /**
   * Fails if the subscription has recorded an apply error that toleratedApplyErrors() does not
   * account for.  A tolerated one is logged and recorded as an expected failure.
   */
  protected void checkNoApplyErrors(String what) throws Exception {
    long errors = applyErrorCount();
    if (errors > toleratedApplyErrors() && toleratedApplyErrorReason() != null) {
      // The count can move before the log line that accounts for it reaches the test.
      long deadline = System.currentTimeMillis() + TOLERATED_LOG_WAIT_MS;
      while (errors > toleratedApplyErrors() && System.currentTimeMillis() < deadline) {
        Thread.sleep(POLL_INTERVAL_MS);
        errors = applyErrorCount();
      }
    }
    long tolerated = toleratedApplyErrors();
    if (errors > tolerated) {
      fail(what + ": the apply worker hit " + errors + " apply error(s)"
           + (tolerated > 0 ? ", " + tolerated + " of them tolerated" : ""));
    }
    for (; applyErrorsLogged < errors; applyErrorsLogged++) {
      LOG.info("Expected failure ({}): {}: an apply error", toleratedApplyErrorReason(), what);
      expectedFailuresHit.add(toleratedApplyErrorReason());
    }
  }

  /** How many apply errors the test accepts so far; see toleratedApplyErrorReason(). */
  protected long toleratedApplyErrors() {
    return 0;
  }

  /** Why toleratedApplyErrors() accepts some, or null when it accepts none. */
  protected String toleratedApplyErrorReason() {
    return null;
  }

  /**
   * Runs check, which is known to fail for reason.  A failure is logged and recorded rather than
   * failing the test, and every check after it still runs.  A pass fails the test, so that the
   * mark goes once the bug is fixed.
   */
  protected void expectFailure(String reason, CheckedRunnable check) throws Exception {
    try {
      check.run();
    } catch (AssertionError e) {
      LOG.info("Expected failure ({}): {}", reason, e.getMessage());
      expectedFailuresHit.add(reason);
      return;
    }
    fail("Passes but is marked as an expected failure, so remove the mark: " + reason);
  }

  @FunctionalInterface
  protected interface CheckedRunnable {
    void run() throws Exception;
  }

  // ---------------------------------------------------------------------------
  //  Small helpers
  // ---------------------------------------------------------------------------

  /** As BasePgSubscriptionApplyTest's, with the statement in the message of an error. */
  protected static void exec(Connection conn, String sql) throws Exception {
    try (Statement stmt = conn.createStatement()) {
      stmt.execute(sql);
    } catch (SQLException e) {
      throw new SQLException(e.getMessage() + "\nin: " + sql, e.getSQLState(), e);
    }
  }

  protected static String explain(Connection conn, String query) throws Exception {
    StringBuilder sb = new StringBuilder();
    for (List<String> line : fetchRowsStatic(conn, "EXPLAIN (COSTS OFF) " + query)) {
      sb.append(line.get(0)).append('\n');
    }
    return sb.toString();
  }

  protected static List<String> textColumn(List<List<String>> rows) {
    List<String> out = new ArrayList<>();
    for (List<String> r : rows) {
      out.add(r.get(0));
    }
    return out;
  }

  protected static List<List<String>> fetchRowsStatic(Connection conn, String query)
      throws Exception {
    List<List<String>> rows = new ArrayList<>();
    try (Statement stmt = conn.createStatement();
         java.sql.ResultSet rs = stmt.executeQuery(query)) {
      int cols = rs.getMetaData().getColumnCount();
      while (rs.next()) {
        List<String> row = new ArrayList<>();
        for (int i = 1; i <= cols; i++) {
          row.add(rs.getString(i));
        }
        rows.add(row);
      }
    }
    return rows;
  }

  /** True if e, or a cause, is a server error with this SQLSTATE. */
  protected static boolean hasSqlState(Throwable e, String sqlState) {
    for (Throwable t = e; t != null; t = t.getCause()) {
      if (t instanceof SQLException && sqlState.equals(((SQLException) t).getSQLState())) {
        return true;
      }
    }
    return false;
  }
}
