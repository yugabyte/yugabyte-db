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
import java.io.InputStreamReader;
import java.nio.charset.StandardCharsets;
import java.sql.Connection;
import java.sql.SQLException;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.List;
import java.util.Map;
import java.util.stream.Collectors;

import org.junit.After;
import org.junit.Before;
import org.junit.runners.Parameterized;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;
import org.yb.client.TestUtils;
import org.yb.util.BuildTypeUtil;

/**
 * Runs lists of DDL cases through yb_subscription_replicate_ddl and compares the two databases
 * after each: ysql_dump of the schema, the state and contents of the indexes, the rows of every
 * table, and that every queued DDL was dealt with.
 *
 * A case works in schema c, which is created and dropped around it through replication too.  Its
 * statements run one by one in one publisher session; BEGIN, COMMIT and SAVEPOINT are statements
 * like any other.  Afterwards the runner updates every row and deletes one row of each table, since
 * many replication bugs only show on the next change.  The subscription has disable_on_error, so a
 * case that stops the subscriber is seen at once.  Such a case, or one that fails, costs a new pair
 * of databases; the others share one.
 *
 * All cases of a test method run, and the failures are reported together at its end.
 *
 * With YB_SUB_DDL_ONLINE_INDEXES=1 in the environment, the subscriber builds indexes online.
 */
public abstract class BasePgSubscriptionDdlCasesTest extends BasePgSubscriptionDdlReplicationTest {
  private static final Logger LOG = LoggerFactory.getLogger(BasePgSubscriptionDdlCasesTest.class);

  /** Each publisher transaction is applied before the next one is made. */
  protected static final String LIVE = "live";
  /** The whole case is one backlog, applied in batches. */
  protected static final String BACKLOG = "backlog";
  /** The whole case is one backlog, applied one transaction at a time. */
  protected static final String BACKLOG_UNBATCHED = "backlogUnbatched";

  /** In front of a statement that must fail on the publisher. */
  protected static final String FAILS = "/* fails */ ";

  /** Longer than an apply worker restart, which a table synchronization can take. */
  private static final long CATCHUP_TIMEOUT_MS = BuildTypeUtil.adjustTimeout(45000);

  private static final boolean ONLINE_INDEXES =
      "1".equals(System.getenv("YB_SUB_DDL_ONLINE_INDEXES"));

  private static final String USER_SCHEMAS =
      "n.nspname NOT IN ('pg_catalog', 'information_schema', 'public', "
      + "'yb_xcluster_ddl_replication') AND n.nspname NOT LIKE 'pg\\_%'";

  protected final String mode;

  private List<String> logLines;
  private int databaseCount = 0;
  private int markerCount = 0;
  private int gateCount = 0;
  protected String pubDb;
  private String subDb;
  protected String subName;
  protected String subOptions = "copy_data = false, disable_on_error = true";
  /** The queue entries made before the subscription, which it never gets. */
  private List<String> ddlsBeforeSubscription = Collections.emptyList();

  /** A list of statements for the publisher and what they must lead to. */
  protected static class DdlCase {
    private final String name;
    private String publication = "FOR ALL TABLES";
    private String[] onBothFirst = {};
    private String[] setup = {};
    private String[] statements = {};
    private String[] cleanup = {};
    private String[] onSubscriber = {};
    private String error;
    private String[] byHand;
    private boolean ownDatabases = false;
    private boolean colocated = false;
    private boolean lagging = false;

    DdlCase(String name) {
      this.name = name;
    }

    /** Statements replicated and applied before the case starts. */
    DdlCase setup(String... sql) {
      setup = sql;
      return this;
    }

    /** Statements for the subscriber only, after the setup. */
    DdlCase onSubscriber(String... sql) {
      onSubscriber = sql;
      ownDatabases = true;
      return this;
    }

    DdlCase run(String... sql) {
      statements = sql;
      return this;
    }

    /**
     * Runs the statements while the subscription is disabled, so that the publisher only decodes
     * them, and refreshes its list of tables, once all of them are done.
     */
    DdlCase lagging() {
      lagging = true;
      return this;
    }

    /** Uses two databases with colocated tables. */
    DdlCase colocated() {
      colocated = true;
      ownDatabases = true;
      return this;
    }

    /** Statements after the comparison that drop what the case made outside schema c. */
    DdlCase cleanup(String... sql) {
      cleanup = sql;
      return this;
    }

    /**
     * Uses a publication of its own over schema c, whose tables onBoth creates on both sides.  The
     * runner's own tables are added to a publication of single tables.
     */
    DdlCase publication(String clause, String... onBoth) {
      publication = clause;
      onBothFirst = onBoth;
      ownDatabases = true;
      return this;
    }

    /**
     * The subscriber must stop at a DDL of the case with an error that contains the text.  When
     * byHand is given, those statements run on the subscriber, the DDL is recorded as done and the
     * two sides must then end up the same.
     */
    DdlCase stops(String errorText, String... byHandSql) {
      error = errorText;
      byHand = byHandSql;
      ownDatabases = true;
      return this;
    }
  }

  protected static DdlCase ddl(String name) {
    return new DdlCase(name);
  }

  protected BasePgSubscriptionDdlCasesTest(String mode) {
    this.mode = mode;
  }

  @Parameterized.Parameters(name = "{0}")
  public static List<String> modes() {
    return Arrays.asList(LIVE, BACKLOG, BACKLOG_UNBATCHED);
  }

  @Override
  public int getTestMethodTimeoutSec() {
    return 2400;
  }

  @Override
  protected Map<String, String> getTServerFlags() {
    Map<String, String> flagMap = super.getTServerFlags();
    if (mode.equals(BACKLOG_UNBATCHED)) {
      appendToYsqlPgConf(flagMap, "yb_subscription_apply_batch_max_txns=1");
    }
    return flagMap;
  }

  // ---------------------------------------------------------------------------
  //  The databases
  // ---------------------------------------------------------------------------

  /** Nothing: runCases makes the databases. */
  @Before
  @Override
  public void initPubSubDatabases() throws Exception {
    logLines = watchLogsFor(".*(?:ERROR:|FATAL:|replaying replicated DDL).*");
  }

  @Before
  @Override
  public void initDdlReplication() throws Exception {
    // Roles are not replicated, and both databases are in one cluster.
    for (String role : Arrays.asList("owner1", "plain")) {
      if (scalar(connection, "SELECT 1 FROM pg_roles WHERE rolname = '" + role + "'") == null) {
        exec(connection, "CREATE ROLE " + role);
      }
    }
  }

  @After
  @Override
  public void tearDownSubscription() throws Exception {
    closeDatabases();
  }

  protected Connection connect(String db) throws Exception {
    return getConnectionBuilder().withDatabase(db).connect();
  }

  protected void createDatabases(DdlCase c) throws Exception {
    databaseCount++;
    pubDb = "pub_db" + databaseCount;
    subDb = "sub_db" + databaseCount;
    subName = "sub" + databaseCount;
    for (String db : Arrays.asList(pubDb, subDb)) {
      exec(connection, "CREATE DATABASE " + db + (c.colocated ? " WITH COLOCATION = true" : ""));
    }
    for (String db : Arrays.asList(subDb, pubDb)) {
      try (Connection conn = connect(db)) {
        exec(conn, "CREATE TABLE marker (id INT PRIMARY KEY)");
        exec(conn, "GRANT ALL ON marker TO PUBLIC");
        exec(conn, "CREATE TABLE gate (id INT PRIMARY KEY)");
        for (String sql : c.onBothFirst) {
          exec(conn, sql);
        }
        exec(conn, "CREATE EXTENSION yb_xcluster_ddl_replication");
      }
    }
    exec(connection, "ALTER DATABASE " + pubDb
                     + " SET yb_xcluster_ddl_replication.capture_for_logical_replication = on");
    exec(connection, "ALTER DATABASE " + subDb + " SET yb_subscription_replicate_ddl = on");
    exec(connection, "ALTER DATABASE " + subDb + " SET yb_subscription_online_index_builds = "
                     + (ONLINE_INDEXES ? "on" : "off"));
    pubConn = connect(pubDb);
    subConn = connect(subDb);
    createGateTrigger();
    exec(pubConn, "CREATE PUBLICATION pub " + c.publication
                  + (c.publication.startsWith("FOR TABLE ")
                         ? ", marker, gate, " + DDL_QUEUE : ""));
    ddlsBeforeSubscription = Collections.emptyList();
    ddlsBeforeSubscription = unrecordedDdls();
    exec(subConn, String.format(
        "CREATE SUBSCRIPTION %s CONNECTION 'host=%s port=%d dbname=%s user=%s' PUBLICATION pub "
        + "WITH (%s)", subName, getPgHost(0), getPgPort(0), pubDb, TEST_PG_USER, subOptions));
  }

  private void closeDatabases() {
    if (pubConn == null) {
      return;
    }
    try {
      // The case may have left it in a failed transaction.
      pubConn.close();
      exec(subConn, "ALTER SUBSCRIPTION " + subName + " DISABLE");
      try {
        exec(subConn, "DROP SUBSCRIPTION " + subName);
      } catch (SQLException e) {
        LOG.warn("Failed to drop subscription " + subName + " with its slot", e);
        exec(subConn, "ALTER SUBSCRIPTION " + subName + " SET (slot_name = NONE)");
        exec(subConn, "DROP SUBSCRIPTION " + subName);
      }
      subConn.close();
    } catch (Exception e) {
      LOG.warn("Failed to drop subscription " + subName, e);
    }
    pubConn = null;
    subConn = null;
  }

  // ---------------------------------------------------------------------------
  //  The runner
  // ---------------------------------------------------------------------------

  protected void runCases(DdlCase... cases) throws Exception {
    List<String> failures = new ArrayList<>();

    for (DdlCase c : cases) {
      long start = System.currentTimeMillis();
      String result;

      try {
        if (c.ownDatabases) {
          closeDatabases();
        }
        if (pubConn == null) {
          createDatabases(c);
        }
        logLines.clear();
        result = runCase(c);
      } catch (SQLException e) {
        result = "statement failed: " + e.getMessage();
      }
      if (result != null || c.ownDatabases) {
        closeDatabases();
      }
      LOG.info("DDL case [{}] {}: {} ({} ms)", mode, c.name, result == null ? "ok" : result,
               System.currentTimeMillis() - start);
      if (result != null) {
        failures.add(c.name + ": " + result);
      }
    }
    if (!failures.isEmpty()) {
      fail(failures.size() + " of " + cases.length + " cases failed:\n"
           + String.join("\n", failures));
    }
  }

  /** Returns what went wrong, or null. */
  private String runCase(DdlCase c) throws Exception {
    if (c.onBothFirst.length == 0) {
      exec(pubConn, "CREATE SCHEMA c");
    }
    exec(pubConn, "SET search_path = c, public");
    for (String sql : c.setup) {
      exec(pubConn, sql);
    }
    String stop = catchUp();
    if (stop != null) {
      return "in the setup: " + stop;
    }
    for (String sql : c.onSubscriber) {
      exec(subConn, sql);
    }

    if (c.lagging) {
      exec(subConn, "ALTER SUBSCRIPTION " + subName + " DISABLE");
      TestUtils.waitFor(() -> !workerAliveOnAnyNode(), TIMEOUT_MS, POLL_INTERVAL_MS);
      for (String sql : c.statements) {
        execOnPub(sql);
      }
      exec(subConn, "ALTER SUBSCRIPTION " + subName + " ENABLE");
    } else if (mode.equals(LIVE)) {
      boolean inTransaction = false;
      for (String sql : c.statements) {
        execOnPub(sql);
        inTransaction = sql.startsWith("BEGIN")
            || (inTransaction && !sql.equals("COMMIT") && !sql.equals("ROLLBACK"));
        if (!inTransaction && stop == null) {
          stop = catchUp();
        }
      }
    } else {
      try (Connection lockConn = connect(subDb)) {
        exec(lockConn, "SELECT pg_advisory_lock(" + GATE_LOCK_KEY + ")");
        exec(pubConn, "INSERT INTO public.gate VALUES (" + (++gateCount) + ")");
        waitForGateHeld();
        for (String sql : c.statements) {
          execOnPub(sql);
        }
      }
    }
    if (stop == null) {
      stop = catchUp();
    }
    if (c.error != null) {
      return checkStop(c, stop);
    }
    if (stop != null) {
      return stop;
    }
    return checkSame(c);
  }

  private void execOnPub(String sql) throws SQLException {
    try {
      pubConn.createStatement().execute(sql);
    } catch (SQLException e) {
      if (sql.startsWith(FAILS)) {
        return;
      }
      throw new SQLException(sql + ": " + e.getMessage(), e);
    }
    if (sql.startsWith(FAILS)) {
      throw new SQLException("did not fail: " + sql);
    }
  }

  protected boolean workerAliveOnAnyNode() throws Exception {
    for (int i = 0; i < miniCluster.getPostgresContactPoints().size(); i++) {
      try (Connection conn = getConnectionBuilder().withTServer(i).withDatabase(subDb).connect()) {
        if (workerAlive(conn, subName)) {
          return true;
        }
      }
    }
    return false;
  }

  private String checkStop(DdlCase c, String stop) throws Exception {
    if (stop == null) {
      String difference = compare();
      return "expected the error \"" + c.error + "\", but the subscriber went on"
             + (difference == null ? " and ended up the same" : ": " + difference);
    }
    if (!stop.contains(c.error)) {
      return "expected the error \"" + c.error + "\": " + stop;
    }
    if (c.byHand.length == 0) {
      return null;
    }
    List<String> missing = unrecordedDdls();
    if (missing.isEmpty()) {
      return "stopped, but every DDL is recorded as done: " + stop;
    }
    exec(subConn, "SET search_path = c, public");
    for (String sql : c.byHand) {
      exec(subConn, sql);
    }
    exec(subConn, "RESET search_path");
    exec(subConn, "INSERT INTO " + REPLICATED_DDLS + " VALUES (" + missing.get(0)
                  + ", '{\"query\": \"run by hand\"}')");
    logLines.clear();
    exec(subConn, "ALTER SUBSCRIPTION " + subName + " ENABLE");
    stop = catchUp();
    return stop != null ? "after resuming by hand: " + stop : checkSame(c);
  }

  private String checkSame(DdlCase c) throws Exception {
    String difference = compare();
    if (difference != null) {
      return difference;
    }
    touchEveryTable();
    String stop = catchUp();
    if (stop != null) {
      return "at UPDATE and DELETE after the case: " + stop;
    }
    difference = compare();
    if (difference != null) {
      return "after UPDATE and DELETE: " + difference;
    }

    exec(pubConn, "RESET ALL");
    for (String sql : c.cleanup) {
      exec(pubConn, sql);
    }
    exec(pubConn, "DROP SCHEMA IF EXISTS c CASCADE");
    stop = catchUp();
    if (stop != null) {
      return "in the cleanup: " + stop;
    }
    difference = compare();
    return difference == null ? null : "after the cleanup: " + difference;
  }

  /**
   * Waits until everything committed on the publisher is applied.  Returns the errors logged if the
   * subscription is disabled or does not get there.
   */
  protected String catchUp() throws Exception {
    int id = ++markerCount;
    exec(pubConn, "INSERT INTO public.marker VALUES (" + id + ")");
    long deadline = System.currentTimeMillis() + CATCHUP_TIMEOUT_MS;
    while (System.currentTimeMillis() < deadline) {
      if (scalar(subConn, "SELECT 1 FROM public.marker WHERE id = " + id) != null) {
        return null;
      }
      if ("f".equals(scalar(subConn, "SELECT subenabled FROM pg_subscription WHERE subname = '"
                                     + subName + "'"))) {
        // The disabled state can be seen before the log line.
        Thread.sleep(500);
        return "the subscriber stopped: " + loggedErrors();
      }
      Thread.sleep(100);
    }
    return "the subscriber did not catch up: " + loggedErrors();
  }

  private String loggedErrors() {
    List<String> lines;
    synchronized (logLines) {
      lines = new ArrayList<>(logLines);
    }
    return lines.stream()
        .map(line -> line.replaceFirst("^.*?(ERROR:|FATAL:|CONTEXT:)", "$1"))
        .distinct().limit(8).collect(Collectors.joining(" | "));
  }

  /** The publisher's DDLs the subscriber has not dealt with, oldest first, as "time, id". */
  private List<String> unrecordedDdls() throws Exception {
    List<String> keys = new ArrayList<>();
    for (List<String> row : fetchRows(pubConn, "SELECT ddl_end_time || ', ' || query_id FROM "
                                               + DDL_QUEUE + " ORDER BY ddl_end_time")) {
      keys.add(row.get(0));
    }
    for (List<String> row : fetchRows(subConn, "SELECT ddl_end_time || ', ' || query_id FROM "
                                               + REPLICATED_DDLS)) {
      keys.remove(row.get(0));
    }
    keys.removeAll(ddlsBeforeSubscription);
    return keys;
  }

  private void touchEveryTable() throws Exception {
    for (List<String> row : fetchRows(pubConn,
        "SELECT format('%I.%I', n.nspname, c.relname), "
        + "(SELECT quote_ident(a.attname) FROM pg_attribute a WHERE a.attrelid = c.oid "
        + " AND a.attnum > 0 AND NOT a.attisdropped AND a.attgenerated = '' "
        + " AND a.attidentity <> 'a' "
        + " ORDER BY a.attnum = ANY (SELECT unnest(i.indkey) FROM pg_index i "
        + "   WHERE i.indrelid = c.oid AND i.indisprimary), a.attnum LIMIT 1) "
        + "FROM pg_class c JOIN pg_namespace n ON n.oid = c.relnamespace "
        + "WHERE c.relkind = 'r' AND c.relpersistence <> 't' AND " + USER_SCHEMAS)) {
      String table = row.get(0);
      for (String sql : Arrays.asList(
          "UPDATE " + table + " SET " + row.get(1) + " = " + row.get(1),
          "DELETE FROM " + table + " WHERE ybctid = (SELECT ybctid FROM " + table + " LIMIT 1)")) {
        try {
          exec(pubConn, sql);
        } catch (SQLException e) {
          // The publisher may refuse: no replica identity, a foreign key, a policy.
          LOG.info("{}: {}", sql, e.getMessage());
        }
      }
    }
  }

  // ---------------------------------------------------------------------------
  //  The comparison
  // ---------------------------------------------------------------------------

  /** Returns the first difference between the two databases, or null. */
  protected String compare() throws Exception {
    List<String> missing = unrecordedDdls();
    if (!missing.isEmpty()) {
      return missing.size() + " DDLs are not recorded on the subscriber";
    }
    // ALTER PUBLICATION ... ADD TABLE leaves a table to copy.
    long deadline = System.currentTimeMillis() + CATCHUP_TIMEOUT_MS;
    String unready;
    while ((unready = scalar(subConn,
                "SELECT string_agg(srrelid::regclass || ' ' || srsubstate::text, ', ') "
                + "FROM pg_subscription_rel WHERE srsubstate <> 'r'")) != null) {
      if (System.currentTimeMillis() > deadline) {
        return "tables not READY: " + unready + " " + loggedErrors();
      }
      Thread.sleep(100);
    }
    String difference = firstDifference("schema", dumpSchema(pubDb), dumpSchema(subDb));
    if (difference != null) {
      return difference;
    }
    String indexes = "SELECT n.nspname || '.' || c.relname || ' ' || i.indisvalid "
        + "FROM pg_index i JOIN pg_class c ON c.oid = i.indexrelid "
        + "JOIN pg_namespace n ON n.oid = c.relnamespace WHERE " + USER_SCHEMAS + " ORDER BY 1";
    difference = firstDifference("indexes", lines(pubConn, indexes), lines(subConn, indexes));
    if (difference != null) {
      return difference;
    }
    for (String table : lines(pubConn,
        "SELECT format('%I.%I', n.nspname, c.relname) FROM pg_class c "
        + "JOIN pg_namespace n ON n.oid = c.relnamespace WHERE c.relkind IN ('r', 'm') "
        + "AND c.relpersistence <> 't' AND c.relispopulated AND " + USER_SCHEMAS)) {
      String rows = "SELECT t::text FROM " + table + " t ORDER BY 1";
      difference = firstDifference("rows of " + table, lines(pubConn, rows), lines(subConn, rows));
      if (difference != null) {
        return difference;
      }
    }
    for (String index : lines(subConn,
        "SELECT format('%I.%I', n.nspname, c.relname) FROM pg_index i "
        + "JOIN pg_class c ON c.oid = i.indexrelid JOIN pg_namespace n ON n.oid = c.relnamespace "
        + "JOIN pg_am am ON am.oid = c.relam WHERE c.relkind = 'i' AND am.amname = 'lsm' "
        + "AND i.indisvalid AND NOT i.indisprimary AND " + USER_SCHEMAS)) {
      try {
        exec(subConn, "SELECT yb_index_check('" + index.replace("'", "''") + "'::regclass)");
      } catch (SQLException e) {
        return "index " + index + " does not match its table: " + e.getMessage();
      }
    }
    return null;
  }

  private List<String> lines(Connection conn, String query) throws Exception {
    return fetchRows(conn, query).stream().map(row -> String.valueOf(row.get(0)))
        .collect(Collectors.toList());
  }

  private static String firstDifference(String what, List<String> pub, List<String> sub) {
    if (pub.equals(sub)) {
      return null;
    }
    List<String> onlyPub = new ArrayList<>(pub);
    List<String> onlySub = new ArrayList<>(sub);
    sub.forEach(onlyPub::remove);
    pub.forEach(onlySub::remove);
    return what + " differ: publisher " + abbreviate(onlyPub) + ", subscriber "
           + abbreviate(onlySub);
  }

  private static String abbreviate(List<String> lines) {
    return lines.size() + " " + lines.stream().limit(6).collect(Collectors.toList());
  }

  private List<String> dumpSchema(String db) throws Exception {
    List<String> args = new ArrayList<>(Arrays.asList(
        new File(pgBinDir, "ysql_dump").getPath(), "-h", getPgHost(0),
        "-p", Integer.toString(getPgPort(0)), "-U", TEST_PG_USER, "-d", db, "--schema-only",
        "--no-publications", "--no-subscriptions", "-N", "public",
        "-N", "yb_xcluster_ddl_replication"));
    Process process = new ProcessBuilder(args).redirectErrorStream(true).start();
    List<String> dump = new ArrayList<>();
    try (BufferedReader reader = new BufferedReader(
             new InputStreamReader(process.getInputStream(), StandardCharsets.UTF_8))) {
      String line;
      while ((line = reader.readLine()) != null) {
        if (!line.isEmpty() && !line.startsWith("--") && !line.startsWith("\\")
            && !line.startsWith("SET ")) {
          dump.add(line);
        }
      }
    }
    if (process.waitFor() != 0) {
      dump.add("ysql_dump of " + db + " failed");
    }
    return dump;
  }
}
