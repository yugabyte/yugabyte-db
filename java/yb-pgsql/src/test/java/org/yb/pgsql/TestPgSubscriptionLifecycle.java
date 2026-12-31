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

import static org.yb.AssertionWrappers.assertEquals;
import static org.yb.AssertionWrappers.assertTrue;

import java.nio.file.Files;
import java.nio.file.Path;
import java.sql.Connection;
import java.sql.ResultSet;
import java.sql.Statement;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;
import java.util.Map;
import java.util.concurrent.ExecutionException;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.Future;
import java.util.concurrent.TimeUnit;

import org.junit.After;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;
import org.yb.YBTestRunner;
import org.yb.client.TestUtils;
import org.yb.util.BuildTypeUtil;

/**
 * Tests for the logical replication apply-worker / launcher lifecycle.
 *
 * Validates:
 *  - Launcher detects new/dropped subscriptions
 *  - Tablesync with copy_data up to SYNCDONE, and its retry after a failed
 *    initial copy, which rolled back (reusing the origin the failed attempt
 *    committed)
 *  - Tablesync slots named after the universe
 *  - Tables added with copy_data = false start READY
 *
 * These tests observe worker PIDs, table sync states, and replication slot
 * metadata.  They check no streamed changes, only the row counts of initial
 * copies (testTableSyncWithCopyData, testTableSyncRetriesAfterCopyFailure).
 */
@RunWith(value = YBTestRunner.class)
public class TestPgSubscriptionLifecycle extends BasePgSubscriptionLifecycleTest {
  private static final Logger LOG =
      LoggerFactory.getLogger(TestPgSubscriptionLifecycle.class);

  // Generous bound for worker, table-state and initial-copy waits.  An
  // unwoken launcher rescans pg_subscription within
  // yb_subscription_takeover_probe_interval_ms (10s, see the base class).
  // TestUtils.waitFor scales it by build type.
  private static final long LIFECYCLE_TIMEOUT_MS = 240000;

  private Connection pubConn;
  private Connection subConn;

  @Override
  protected int getInitialNumTServers() {
    return 1;
  }

  @Override
  protected int getReplicationFactor() {
    return 1;
  }

  // ---------------------------------------------------------------------------
  //  Setup / Teardown
  // ---------------------------------------------------------------------------

  @Before
  public void initPubSubDatabases() throws Exception {
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("CREATE DATABASE " + PUB_DB);
      stmt.execute("CREATE DATABASE " + SUB_DB);
    }
    pubConn = getConnectionBuilder().withDatabase(PUB_DB).connect();
    subConn = getConnectionBuilder().withDatabase(SUB_DB).connect();
  }

  @After
  public void closeConnections() throws Exception {
    // The next test gets a new cluster, so only the connections need closing.
    pubConn.close();
    subConn.close();
  }

  // ---------------------------------------------------------------------------
  //  Helpers: table + publication setup
  // ---------------------------------------------------------------------------

  @FunctionalInterface
  private interface TableCreator {
    void create(Statement stmt) throws Exception;
  }

  /**
   * Creates identical tables on publisher and subscriber under YB's default
   * replica identity, CHANGE.  Does NOT create the publication or the
   * subscription: tests do that so they can control lifecycle timing.
   */
  private void createPublishedTable(String tableName,
                                    TableCreator creator) throws Exception {
    try (Statement pub = pubConn.createStatement();
         Statement sub = subConn.createStatement()) {
      creator.create(pub);
      creator.create(sub);
    }
  }

  private void createPublication(String... tableNames) throws Exception {
    StringBuilder sb = new StringBuilder("CREATE PUBLICATION " + PUB_NAME
                                         + " FOR TABLE ");
    for (int i = 0; i < tableNames.length; i++) {
      if (i > 0) sb.append(", ");
      sb.append(tableNames[i]);
    }
    try (Statement pub = pubConn.createStatement()) {
      pub.execute(sb.toString());
    }
  }

  private void createSubscription(boolean copyData) throws Exception {
    try (Statement sub = subConn.createStatement()) {
      sub.execute(createSubscriptionSql(SUB_NAME, PUB_NAME, copyData));
    }
  }

  private void dropSubscriptionCleanly() throws Exception {
    try (Statement sub = subConn.createStatement()) {
      sub.execute("ALTER SUBSCRIPTION " + SUB_NAME + " DISABLE");
      Thread.sleep(1000);
      sub.execute(
          "ALTER SUBSCRIPTION " + SUB_NAME + " SET (slot_name = NONE)");
      sub.execute("DROP SUBSCRIPTION " + SUB_NAME);
    }
    if (pubConn != null && !pubConn.isClosed()) {
      try (Statement pub = pubConn.createStatement()) {
        pub.execute(
            "SELECT pg_drop_replication_slot(slot_name) "
            + "FROM pg_replication_slots WHERE plugin IN ('pgoutput', 'yboutput')");
      } catch (Exception e) {
        LOG.warn("Failed to drop replication slots", e);
      }
    }
    Thread.sleep(1000);
  }

  /**
   * Runs DROP SUBSCRIPTION while another session's uncommitted ALTER
   * SUBSCRIPTION ... action holds the subscription's lock, and commits the
   * ALTER while DROP waits for that lock.  Returns DROP's error message, or
   * null if it succeeded.
   */
  private String dropWhileAlterCommits(String action) throws Exception {
    return runWhileAlterCommits(action, "DROP SUBSCRIPTION " + SUB_NAME);
  }

  /**
   * Same, for any statement sql that waits for the subscription's lock.  sql
   * must not contain quotes.
   */
  private String runWhileAlterCommits(String action, String sql)
      throws Exception {
    ExecutorService exec = Executors.newSingleThreadExecutor();
    try (Connection holder =
             getConnectionBuilder().withDatabase(SUB_DB).connect();
         Connection waiter =
             getConnectionBuilder().withDatabase(SUB_DB).connect();
         Statement h = holder.createStatement();
         Statement w = waiter.createStatement()) {
      holder.setAutoCommit(false);
      h.execute("ALTER SUBSCRIPTION " + SUB_NAME + " " + action);
      Future<?> waiting = exec.submit(() -> {
        w.execute(sql);
        return null;
      });
      TestUtils.waitFor(() -> {
        try (Statement s = subConn.createStatement();
             ResultSet rs = s.executeQuery(
                 "SELECT count(*) FROM pg_stat_activity WHERE state = 'active' "
                 + "AND query = '" + sql + "'")) {
          return rs.next() && rs.getInt(1) == 1;
        }
      }, LIFECYCLE_TIMEOUT_MS, POLL_INTERVAL_MS);
      // Still running well after it started: it is waiting for the lock.
      Thread.sleep(2000);
      assertTrue(sql + " should wait for the ALTER's lock", !waiting.isDone());
      holder.commit();
      try {
        waiting.get(BuildTypeUtil.adjustTimeout(LIFECYCLE_TIMEOUT_MS), TimeUnit.MILLISECONDS);
        return null;
      } catch (ExecutionException e) {
        return e.getCause().getMessage();
      }
    } finally {
      exec.shutdownNow();
    }
  }

  // ---------------------------------------------------------------------------
  //  Polling helpers
  // ---------------------------------------------------------------------------

  /**
   * Waits until pg_stat_subscription shows a worker with a non-null PID for
   * the given subscription name.
   */
  private void waitForWorkerPid(String subName) throws Exception {
    LOG.info("Waiting for apply worker PID for subscription '{}'", subName);
    TestUtils.waitFor(() -> workerAlive(subConn, subName),
                      LIFECYCLE_TIMEOUT_MS, POLL_INTERVAL_MS);
    LOG.info("Apply worker is running for subscription '{}'", subName);
  }

  /**
   * Waits until pg_stat_subscription shows no worker with a non-null PID for
   * the given subscription name.
   */
  private void waitForNoWorker(String subName) throws Exception {
    LOG.info("Waiting for apply worker to exit for subscription '{}'",
             subName);
    TestUtils.waitFor(() -> !workerAlive(subConn, subName),
                      LIFECYCLE_TIMEOUT_MS, POLL_INTERVAL_MS);
    LOG.info("Apply worker has exited for subscription '{}'", subName);
  }

  /**
   * Waits until pg_subscription_rel shows one of the given one-letter states
   * for the table in the named subscription.
   */
  private void waitForTableState(String subName, String tableName,
                                 String states) throws Exception {
    LOG.info("Waiting for table '{}' to reach a state in '{}' in subscription '{}'",
             tableName, states, subName);
    TestUtils.waitFor(() -> {
      try (Statement stmt = subConn.createStatement();
           ResultSet rs = stmt.executeQuery(
               "SELECT srsubstate FROM pg_subscription_rel sr "
               + "JOIN pg_subscription s ON sr.srsubid = s.oid "
               + "WHERE s.subname = '" + subName + "' "
               + "AND sr.srrelid = '" + tableName + "'::regclass")) {
        return rs.next() && states.contains(rs.getString(1));
      }
    }, LIFECYCLE_TIMEOUT_MS, POLL_INTERVAL_MS);
    LOG.info("Table '{}' reached a state in '{}' in subscription '{}'",
             tableName, states, subName);
  }

  /**
   * Waits until all tables in the subscription have reached 'r' (ready) state.
   */
  private void waitForAllTablesReady(String subName) throws Exception {
    LOG.info("Waiting for all tables to reach 'r' state in subscription '{}'",
             subName);
    TestUtils.waitFor(() -> {
      try (Statement stmt = subConn.createStatement();
           ResultSet rs = stmt.executeQuery(
               "SELECT count(*) FROM pg_subscription_rel sr "
               + "JOIN pg_subscription s ON sr.srsubid = s.oid "
               + "WHERE s.subname = '" + subName + "' "
               + "AND sr.srsubstate != 'r'")) {
        return rs.next() && rs.getInt(1) == 0;
      }
    }, LIFECYCLE_TIMEOUT_MS, POLL_INTERVAL_MS);
    LOG.info("All tables are ready in subscription '{}'", subName);
  }

  /** Failed tablesync attempts reported for the subscription. */
  private long syncErrorCount(String subName) throws Exception {
    try (Statement stmt = subConn.createStatement();
         ResultSet rs = stmt.executeQuery(
             "SELECT sync_table_error_count FROM pg_stat_subscription_stats "
             + "WHERE subname = '" + subName + "'")) {
      return rs.next() ? rs.getLong(1) : 0;
    }
  }

  /** Returns the count of replication slots on the publisher. */
  private int getReplicationSlotCount() throws Exception {
    try (Statement stmt = pubConn.createStatement();
         ResultSet rs = stmt.executeQuery(
             "SELECT count(*) FROM pg_replication_slots "
             + "WHERE plugin IN ('pgoutput', 'yboutput')")) {
      assertTrue(rs.next());
      return rs.getInt(1);
    }
  }

  /** Returns the count of tables tracked in pg_subscription_rel. */
  private int getSubscriptionRelCount(String subName) throws Exception {
    try (Statement stmt = subConn.createStatement();
         ResultSet rs = stmt.executeQuery(
             "SELECT count(*) FROM pg_subscription_rel sr "
             + "JOIN pg_subscription s ON sr.srsubid = s.oid "
             + "WHERE s.subname = '" + subName + "'")) {
      assertTrue(rs.next());
      return rs.getInt(1);
    }
  }

  private int rowCount(String table) throws Exception {
    try (Statement stmt = subConn.createStatement();
         ResultSet rs = stmt.executeQuery("SELECT count(*) FROM " + table)) {
      assertTrue(rs.next());
      return rs.getInt(1);
    }
  }

  /** srsubstate of table in SUB_NAME, or null if it is not in it. */
  private String tableState(String table) throws Exception {
    try (Statement stmt = subConn.createStatement();
         ResultSet rs = stmt.executeQuery(
             "SELECT sr.srsubstate FROM pg_subscription_rel sr "
             + "JOIN pg_subscription s ON sr.srsubid = s.oid "
             + "WHERE s.subname = '" + SUB_NAME + "' "
             + "AND sr.srrelid = '" + table + "'::regclass")) {
      return rs.next() ? rs.getString(1) : null;
    }
  }

  // ---------------------------------------------------------------------------
  //  Helpers: a copy that fails on its last row
  // ---------------------------------------------------------------------------

  private static final int COPY_ROWS = 100;
  private static final int COPY_BATCH_ROWS = 10;

  /**
   * Creates each table on the publisher with COPY_ROWS rows, the last with val
   * 'bad', and sets yb_default_copy_from_rows_per_transaction in subDb to
   * COPY_BATCH_ROWS, which a COPY there would commit in batches.  A subscriber
   * table that rejects 'bad' then fails its copy on the last row.
   * Range-sharded, so the copy reads the rows in id order.
   */
  private void createFailingCopySource(String subDb, String... tables)
      throws Exception {
    try (Statement pub = pubConn.createStatement();
         Statement sub = subConn.createStatement()) {
      sub.execute("ALTER DATABASE " + subDb
                  + " SET yb_default_copy_from_rows_per_transaction = "
                  + COPY_BATCH_ROWS);
      for (String t : tables) {
        pub.execute("CREATE TABLE " + t
                    + " (id INT, val TEXT, PRIMARY KEY (id ASC))");
        pub.execute("ALTER TABLE " + t + " REPLICA IDENTITY FULL");
        pub.execute("INSERT INTO " + t + " SELECT g, 'v' || g "
                    + "FROM generate_series(1, " + (COPY_ROWS - 1) + ") g");
        pub.execute("INSERT INTO " + t + " VALUES (" + COPY_ROWS + ", 'bad')");
      }
    }
  }

  private void fixBadRows(String... tables) throws Exception {
    try (Statement pub = pubConn.createStatement()) {
      for (String t : tables) {
        pub.execute("UPDATE " + t + " SET val = 'v' || id WHERE val = 'bad'");
      }
    }
  }

  private void assertCopiedOnce(String table) throws Exception {
    assertCopiedOnce(subConn, table);
  }

  private void assertCopiedOnce(Connection conn, String table)
      throws Exception {
    try (Statement stmt = conn.createStatement();
         ResultSet rs = stmt.executeQuery(
             "SELECT count(*), count(DISTINCT id), "
             + "count(*) FILTER (WHERE val = 'v' || id) FROM " + table)) {
      assertTrue(rs.next());
      assertEquals(table + ": each row must be copied once", COPY_ROWS,
                   rs.getInt(1));
      assertEquals(table + ": every row must be copied", COPY_ROWS,
                   rs.getInt(2));
      assertEquals(table + ": every row must have its fixed value", COPY_ROWS,
                   rs.getInt(3));
    }
  }

  // ---------------------------------------------------------------------------
  //  Helpers: the tablesync fast path
  // ---------------------------------------------------------------------------

  /**
   * Turns on yb_tablesync_fast_path for the sync workers of db, and for
   * conn, which runs the checks of CREATE SUBSCRIPTION and REFRESH
   * PUBLICATION.
   */
  private static void enableTablesyncFastPath(Connection conn, String db)
      throws Exception {
    try (Statement stmt = conn.createStatement()) {
      stmt.execute("ALTER DATABASE " + db
                   + " SET yb_tablesync_fast_path = on");
      stmt.execute("SET yb_tablesync_fast_path = on");
    }
  }

  /** Waits until each table holds every batch of the copy but the last. */
  private void waitForPartialCopy(Connection conn, String... tables)
      throws Exception {
    for (String t : tables) {
      TestUtils.waitFor(
          () -> rowCount(conn, t) == COPY_ROWS - COPY_BATCH_ROWS,
          LIFECYCLE_TIMEOUT_MS, POLL_INTERVAL_MS);
    }
  }

  private static int rowCount(Connection conn, String table) throws Exception {
    try (Statement stmt = conn.createStatement();
         ResultSet rs = stmt.executeQuery("SELECT count(*) FROM " + table)) {
      assertTrue(rs.next());
      return rs.getInt(1);
    }
  }

  /** The text of every warning the statement's last execution raised. */
  private static String warnings(Statement stmt) throws Exception {
    StringBuilder sb = new StringBuilder();
    for (java.sql.SQLWarning w = stmt.getWarnings(); w != null;
         w = w.getNextWarning()) {
      sb.append(w.getMessage()).append('\n');
    }
    return sb.toString();
  }

  /**
   * Restarts the cluster with extra ysql_pg_conf_csv settings and recreates
   * the databases.  The next test gets a new cluster with the class defaults.
   * The new cluster's master creates the progress table again, so this waits
   * for it as the @Before methods did for the old one.
   */
  private void restartWithPgConf(String... settings) throws Exception {
    pubConn.close();
    subConn.close();
    Map<String, String> tserverFlags = getTServerFlags();
    for (String setting : settings) {
      appendToYsqlPgConf(tserverFlags, setting);
    }
    markClusterNeedsRecreation();
    restartClusterWithFlags(Collections.<String, String>emptyMap(),
                            tserverFlags);
    waitForProgressTable();
    initPubSubDatabases();
  }

  // ===================================================================
  //  Tests
  // ===================================================================

  /**
   * Verifies that the launcher detects a newly created subscription and
   * starts an apply worker.
   */
  @Test
  public void testApplyWorkerLaunched() throws Exception {
    createPublishedTable("t", stmt ->
        stmt.execute("CREATE TABLE t (id INT PRIMARY KEY, val TEXT)"));
    createPublication("t");
    createSubscription(false /* copyData */);

    waitForWorkerPid(SUB_NAME);

    try (Statement stmt = subConn.createStatement();
         ResultSet rs = stmt.executeQuery(
             "SELECT pid FROM pg_stat_subscription "
             + "WHERE subname = '" + SUB_NAME + "' AND pid IS NOT NULL")) {
      assertTrue("Worker PID should be visible in pg_stat_subscription",
                 rs.next());
      int pid = rs.getInt(1);
      assertTrue("Worker PID should be positive", pid > 0);
      LOG.info("Apply worker PID: {}", pid);
    }
  }

  /**
   * Verifies that disabling a subscription causes the apply worker to exit.
   */
  @Test
  public void testApplyWorkerExitsOnDisable() throws Exception {
    createPublishedTable("t", stmt ->
        stmt.execute("CREATE TABLE t (id INT PRIMARY KEY, val TEXT)"));
    createPublication("t");
    createSubscription(false);

    waitForWorkerPid(SUB_NAME);

    try (Statement stmt = subConn.createStatement()) {
      stmt.execute("ALTER SUBSCRIPTION " + SUB_NAME + " DISABLE");
    }

    waitForNoWorker(SUB_NAME);
  }

  /**
   * Verifies that re-enabling a subscription starts a new apply worker.  The
   * worker holds a cluster-wide advisory lock on the subscription OID, so this
   * also covers the lock being released when the previous worker exited.
   */
  @Test
  public void testApplyWorkerRestartsAfterEnable() throws Exception {
    createPublishedTable("t", stmt ->
        stmt.execute("CREATE TABLE t (id INT PRIMARY KEY, val TEXT)"));
    createPublication("t");
    createSubscription(false);

    waitForWorkerPid(SUB_NAME);

    try (Statement stmt = subConn.createStatement()) {
      stmt.execute("ALTER SUBSCRIPTION " + SUB_NAME + " DISABLE");
    }
    waitForNoWorker(SUB_NAME);

    try (Statement stmt = subConn.createStatement()) {
      stmt.execute("ALTER SUBSCRIPTION " + SUB_NAME + " ENABLE");
    }
    waitForWorkerPid(SUB_NAME);
  }

  /**
   * Verifies that DROP SUBSCRIPTION requires a disabled subscription (its
   * workers may run on another node, which DROP cannot stop), and that after
   * DISABLE it stops the apply worker and removes the slot on the publisher.
   */
  @Test
  public void testApplyWorkerExitsOnDrop() throws Exception {
    createPublishedTable("t", stmt ->
        stmt.execute("CREATE TABLE t (id INT PRIMARY KEY, val TEXT)"));
    createPublication("t");
    createSubscription(false);

    waitForWorkerPid(SUB_NAME);
    assertEquals("Replication slot should exist", 1, getReplicationSlotCount());

    try (Statement stmt = subConn.createStatement()) {
      runInvalidQuery(stmt, "DROP SUBSCRIPTION " + SUB_NAME,
                      "while it is enabled");
      stmt.execute("ALTER SUBSCRIPTION " + SUB_NAME + " DISABLE");
      stmt.execute("DROP SUBSCRIPTION " + SUB_NAME);
    }

    waitForNoWorker(SUB_NAME);
    assertEquals("Replication slot should be removed after DROP SUBSCRIPTION",
                 0, getReplicationSlotCount());
  }

  /**
   * DROP SUBSCRIPTION judges the subscription by the state committed when it
   * gets the subscription's lock, not by the row it read before waiting.
   */
  @Test
  public void testDropSeesEnableAndDisableCommittedWhileWaiting()
      throws Exception {
    createPublishedTable("t", stmt ->
        stmt.execute("CREATE TABLE t (id INT PRIMARY KEY, val TEXT)"));
    createPublication("t");
    createSubscription(false);
    waitForWorkerPid(SUB_NAME);
    try (Statement stmt = subConn.createStatement()) {
      stmt.execute("ALTER SUBSCRIPTION " + SUB_NAME + " DISABLE");
    }
    waitForNoWorker(SUB_NAME);

    // Accepting this DROP would leave its slot drop waiting for the worker
    // the ENABLE starts.
    String err = dropWhileAlterCommits("ENABLE");
    assertTrue("DROP must refuse a subscription enabled while it waited, got: "
               + err, err != null && err.contains("while it is enabled"));
    waitForWorkerPid(SUB_NAME);

    err = dropWhileAlterCommits("DISABLE");
    assertTrue("DROP must accept a subscription disabled while it waited, got: "
               + err, err == null);
    waitForNoWorker(SUB_NAME);
    assertEquals("DROP should remove the slot", 0, getReplicationSlotCount());
  }

  /**
   * ALTER SUBSCRIPTION updates the row committed when it gets the
   * subscription's lock, not the row it read before waiting: it must not write
   * back the columns another ALTER changed meanwhile.  Workers' own writes to
   * the row (DisableSubscription and the like) rely on the same re-read.
   */
  @Test
  public void testAlterKeepsAlterCommittedWhileWaiting() throws Exception {
    createPublishedTable("t", stmt ->
        stmt.execute("CREATE TABLE t (id INT PRIMARY KEY, val TEXT)"));
    createPublication("t");
    createSubscription(false);
    waitForWorkerPid(SUB_NAME);

    String err = runWhileAlterCommits("SET (binary = true)",
        "ALTER SUBSCRIPTION " + SUB_NAME + " SET (disable_on_error = true)");
    assertTrue("the waiting ALTER should succeed, got: " + err, err == null);
    try (Statement stmt = subConn.createStatement();
         ResultSet rs = stmt.executeQuery(
             "SELECT subbinary, subdisableonerr FROM pg_subscription "
             + "WHERE subname = '" + SUB_NAME + "'")) {
      assertTrue(rs.next());
      assertTrue("the first ALTER's binary = true was written back",
                 rs.getBoolean(1));
      assertTrue(rs.getBoolean(2));
    }
  }

  /**
   * Verifies that a table subscribed with copy_data=false is READY.  CREATE
   * SUBSCRIPTION inserts it as READY directly; no tablesync worker runs.
   */
  @Test
  public void testTableSyncReachesReady() throws Exception {
    createPublishedTable("t", stmt ->
        stmt.execute("CREATE TABLE t (id INT PRIMARY KEY, val TEXT)"));
    createPublication("t");
    createSubscription(false);

    waitForWorkerPid(SUB_NAME);
    waitForTableState(SUB_NAME, "t", "r");
  }

  /**
   * Verifies that a tablesync worker copies the initial data and moves the
   * table to SYNCDONE or further with copy_data=true.
   */
  @Test
  public void testTableSyncWithCopyData() throws Exception {
    createPublishedTable("t", stmt ->
        stmt.execute("CREATE TABLE t (id INT PRIMARY KEY, val TEXT)"));
    try (Statement pub = pubConn.createStatement()) {
      pub.execute("INSERT INTO t VALUES (1, 'x'), (2, 'y')");
    }
    createPublication("t");
    long start = System.currentTimeMillis();
    createSubscription(true /* copyData */);

    waitForWorkerPid(SUB_NAME);

    /*
     * The apply worker moves the table from SYNCDONE to READY once its
     * position passes the table's.  With the publisher idle, only the
     * keepalives, which follow the virtual WAL's safe time, move it there.
     * The worker asks for them; unasked, the next one comes after half of
     * wal_sender_timeout.
     */
    waitForTableState(SUB_NAME, "t", "r");
    long elapsedMs = System.currentTimeMillis() - start;
    assertTrue("the table took " + elapsedMs + " ms to become READY",
               elapsedMs < BuildTypeUtil.adjustTimeout(25000));

    try (Statement stmt = subConn.createStatement();
         ResultSet rs = stmt.executeQuery("SELECT count(*) FROM t")) {
      assertTrue(rs.next());
      assertEquals("initial data should be copied", 2, rs.getInt(1));
    }
  }

  /**
   * The copy buffers its writes, as a client's COPY does.  A tablesync worker
   * runs CopyFrom() outside ProcessUtility, which is what turns buffering on
   * for a client, and without it every row is a write RPC of its own.
   */
  @Test
  public void testTableSyncCopyBuffersWrites() throws Exception {
    final int rows = 20000;
    final String writeRpcs = "handler_latency_yb_tserver_TabletServerService_Write";
    createPublishedTable("t", stmt ->
        stmt.execute("CREATE TABLE t (id INT PRIMARY KEY, val TEXT)"));
    try (Statement pub = pubConn.createStatement()) {
      pub.execute("INSERT INTO t SELECT g, 'v' || g FROM generate_series(1, " + rows
                  + ") g");
    }
    createPublication("t");

    long writesBefore = getTServerMetric(writeRpcs).count;
    createSubscription(true /* copyData */);
    waitForWorkerPid(SUB_NAME);
    waitForTableState(SUB_NAME, "t", "r");
    long writes = getTServerMetric(writeRpcs).count - writesBefore;

    try (Statement stmt = subConn.createStatement();
         ResultSet rs = stmt.executeQuery("SELECT count(*) FROM t")) {
      assertTrue(rs.next());
      assertEquals("initial data should be copied", rows, rs.getInt(1));
    }
    assertTrue("the copy took " + writes + " write RPCs for " + rows + " rows",
               writes < rows / 10);
  }

  /**
   * A buffered one-transaction copy that fails rolls back everything,
   * including the rows it has already flushed.  The duplicate is the last of
   * more rows than ysql_session_max_batch_size, so earlier buffers have been
   * flushed when the unique index rejects it at a flush.
   */
  @Test
  public void testTableSyncBufferedCopyRollsBack() throws Exception {
    final int rows = 10000;
    try (Statement pub = pubConn.createStatement()) {
      pub.execute("CREATE TABLE t (id INT, val TEXT, PRIMARY KEY (id ASC))");
      pub.execute("INSERT INTO t SELECT g, 'v' || g FROM generate_series(1, "
                  + (rows - 1) + ") g");
      pub.execute("INSERT INTO t VALUES (" + rows + ", 'v1')");
    }
    try (Statement sub = subConn.createStatement()) {
      sub.execute("CREATE TABLE t (id INT PRIMARY KEY, val TEXT)");
      sub.execute("CREATE UNIQUE INDEX t_val ON t (val)");
    }
    createPublication("t");
    createSubscription(true /* copyData */);

    waitForWorkerPid(SUB_NAME);
    TestUtils.waitFor(() -> syncErrorCount(SUB_NAME) >= 2,
                      LIFECYCLE_TIMEOUT_MS, POLL_INTERVAL_MS);
    assertEquals("a failed copy must leave no rows", 0, rowCount("t"));

    try (Statement pub = pubConn.createStatement()) {
      pub.execute("UPDATE t SET val = 'v' || id WHERE id = " + rows);
    }
    waitForAllTablesReady(SUB_NAME);
    try (Statement stmt = subConn.createStatement();
         ResultSet rs = stmt.executeQuery(
             "SELECT count(*), count(*) FILTER (WHERE val = 'v' || id) FROM t")) {
      assertTrue(rs.next());
      assertEquals("each row must be copied once", rows, rs.getInt(1));
      assertEquals("every row must have its fixed value", rows, rs.getInt(2));
    }
    try (Statement sub = subConn.createStatement()) {
      sub.execute("SELECT yb_index_check('t_val'::regclass::oid)");
    }
  }

  /**
   * A buffered copy that fails under disable_on_error disables the
   * subscription.  The worker writes pg_subscription after the failed copy,
   * which must not run under the copy's operations buffering.
   */
  @Test
  public void testTableSyncCopyFailureDisablesSubscription() throws Exception {
    final int rows = 10000;
    try (Statement pub = pubConn.createStatement()) {
      pub.execute("CREATE TABLE t (id INT, val TEXT, PRIMARY KEY (id ASC))");
      pub.execute("INSERT INTO t SELECT g, 'v' || g FROM generate_series(1, "
                  + (rows - 1) + ") g");
      pub.execute("INSERT INTO t VALUES (" + rows + ", 'v1')");
    }
    try (Statement sub = subConn.createStatement()) {
      sub.execute("CREATE TABLE t (id INT PRIMARY KEY, val TEXT)");
      sub.execute("CREATE UNIQUE INDEX t_val ON t (val)");
    }
    createPublication("t");
    try (Statement sub = subConn.createStatement()) {
      sub.execute(createSubscriptionSql(
          SUB_NAME, PUB_NAME, "copy_data = true, disable_on_error = true"));
    }

    TestUtils.waitFor(() -> {
      try (Statement stmt = subConn.createStatement();
           ResultSet rs = stmt.executeQuery(
               "SELECT subenabled FROM pg_subscription WHERE subname = '"
               + SUB_NAME + "'")) {
        return rs.next() && !rs.getBoolean(1);
      }
    }, LIFECYCLE_TIMEOUT_MS, POLL_INTERVAL_MS);
    assertEquals("a failed copy must leave no rows", 0, rowCount("t"));
    assertEquals("the table must stay in its sync state", "d", tableState("t"));
  }

  /**
   * A tablesync worker that fails mid-copy must be able to retry.  It commits
   * its replication origin before copying, so the retry must find and reuse
   * that origin, or every attempt fails with "replication origin already
   * exists" and the table never syncs.
   *
   * The copy runs in one transaction, whatever
   * yb_default_copy_from_rows_per_transaction says, so a failed attempt
   * leaves no rows behind.  The retry then copies into an empty table: each
   * row lands once, with or without a primary key, and the indexes match.
   *
   * While the sync retries, its slot is on the publisher, named after the
   * universe rather than the node.
   */
  @Test
  public void testTableSyncRetriesAfterCopyFailure() throws Exception {
    createFailingCopySource(SUB_DB, "t", "t_nopk");
    try (Statement sub = subConn.createStatement()) {
      sub.execute("CREATE TABLE t (id INT PRIMARY KEY, "
                  + "val TEXT CHECK (val <> 'bad'))");
      sub.execute("CREATE TABLE t_nopk (id INT, val TEXT CHECK (val <> 'bad'))");
      sub.execute("CREATE UNIQUE INDEX t_val ON t (val)");
      sub.execute("CREATE INDEX t_nopk_val ON t_nopk (val)");
    }
    createPublication("t", "t_nopk");
    createSubscription(true /* copyData */);

    waitForWorkerPid(SUB_NAME);
    // At least one table has failed twice, the second time after the first
    // attempt rolled back.
    TestUtils.waitFor(() -> syncErrorCount(SUB_NAME) >= 3,
                      LIFECYCLE_TIMEOUT_MS, POLL_INTERVAL_MS);
    assertEquals("a failed copy of t must leave no rows", 0, rowCount("t"));
    assertEquals("a failed copy of t_nopk must leave no rows", 0,
                 rowCount("t_nopk"));

    String expectedSlot = expectedTablesyncSlotName(subConn, SUB_NAME, "t_nopk");
    String prefix = tablesyncSlotPrefix(subConn, SUB_NAME, "t_nopk");
    // Each attempt drops the slot of the one before and creates its own.
    final List<List<String>> slots = new ArrayList<>();
    TestUtils.waitFor(() -> {
      slots.clear();
      slots.add(slotsWithPrefix(pubConn, prefix));
      return !slots.get(0).isEmpty();
    }, LIFECYCLE_TIMEOUT_MS, POLL_INTERVAL_MS);
    assertEquals("the tablesync slot must be named after the universe",
                 Collections.singletonList(expectedSlot), slots.get(0));

    // Fix the row at the source; a retry must now get all the way through.
    fixBadRows("t", "t_nopk");

    waitForAllTablesReady(SUB_NAME);
    assertCopiedOnce("t");
    assertCopiedOnce("t_nopk");
    try (Statement sub = subConn.createStatement()) {
      sub.execute("SELECT yb_index_check('t_val'::regclass::oid)");
      sub.execute("SELECT yb_index_check('t_nopk_val'::regclass::oid)");
    }
    assertEquals("the tablesync slots must be dropped", 0,
                 slotsWithPrefix(pubConn, prefix).size());
  }

  /**
   * With yb_tablesync_fast_path the copy commits every
   * yb_default_copy_from_rows_per_transaction rows, so a failed attempt leaves
   * its committed batches behind.  The retry must remove them first: otherwise
   * it hits the primary key of t on every attempt, and copies every row again
   * on top of t_nopk's.  The removal rebuilds the indexes, or the unique one on
   * t keeps the first attempt's entries, and works on a table the subscriber
   * itself publishes (t_nopk).
   */
  @Test
  public void testTableSyncFastPathRetriesAfterCopyFailure() throws Exception {
    enableTablesyncFastPath(subConn, SUB_DB);
    createFailingCopySource(SUB_DB, "t", "t_nopk");
    try (Statement sub = subConn.createStatement()) {
      sub.execute("CREATE TABLE t (id INT PRIMARY KEY, "
                  + "val TEXT CHECK (val <> 'bad'))");
      sub.execute("CREATE TABLE t_nopk (id INT, val TEXT CHECK (val <> 'bad'))");
      sub.execute("ALTER TABLE t REPLICA IDENTITY FULL");
      sub.execute("ALTER TABLE t_nopk REPLICA IDENTITY FULL");
      sub.execute("CREATE UNIQUE INDEX t_val ON t (val)");
      sub.execute("CREATE INDEX t_nopk_val ON t_nopk (val)");
      sub.execute("CREATE PUBLICATION local_pub FOR TABLE t_nopk");
    }
    createPublication("t", "t_nopk");
    createSubscription(true /* copyData */);

    waitForWorkerPid(SUB_NAME);
    waitForPartialCopy(subConn, "t", "t_nopk");
    assertEquals("t must still be in DATASYNC", "d", tableState("t"));

    // Fix the row at the source; a retry must now get all the way through.
    fixBadRows("t", "t_nopk");

    waitForAllTablesReady(SUB_NAME);
    assertCopiedOnce(subConn, "t");
    assertCopiedOnce(subConn, "t_nopk");
    try (Statement sub = subConn.createStatement()) {
      sub.execute("SELECT yb_index_check('t_val'::regclass::oid)");
      sub.execute("SELECT yb_index_check('t_nopk_val'::regclass::oid)");
      sub.execute("DROP PUBLICATION local_pub");
    }
  }

  /**
   * A retry empties a table that a foreign key references.  The referencing
   * rows came from their own table's sync and stay, so the removal must not
   * be a TRUNCATE, which refuses such a table.
   */
  @Test
  public void testTableSyncRetriesIntoReferencedTable() throws Exception {
    enableTablesyncFastPath(subConn, SUB_DB);
    createFailingCopySource(SUB_DB, "p");
    try (Statement pub = pubConn.createStatement();
         Statement sub = subConn.createStatement()) {
      pub.execute("CREATE TABLE c (id INT PRIMARY KEY, pid INT)");
      pub.execute("ALTER TABLE c REPLICA IDENTITY FULL");
      pub.execute("INSERT INTO c SELECT g, g FROM generate_series(1, "
                  + (COPY_ROWS - 1) + ") g");
      sub.execute("CREATE TABLE p (id INT PRIMARY KEY, "
                  + "val TEXT CHECK (val <> 'bad'))");
      sub.execute("CREATE TABLE c (id INT PRIMARY KEY, pid INT REFERENCES p)");
    }
    createPublication("p", "c");
    createSubscription(true /* copyData */);

    waitForPartialCopy(subConn, "p");
    waitForTableState(SUB_NAME, "c", "r");
    fixBadRows("p");

    waitForAllTablesReady(SUB_NAME);
    assertCopiedOnce(subConn, "p");
    assertEquals("the referencing rows must stay", COPY_ROWS - 1,
                 rowCount("c"));
  }

  /** A retry into a partitioned table empties every partition. */
  @Test
  public void testTableSyncRetriesIntoPartitionedTable() throws Exception {
    enableTablesyncFastPath(subConn, SUB_DB);
    createFailingCopySource(SUB_DB, "tp");
    try (Statement sub = subConn.createStatement()) {
      sub.execute("CREATE TABLE tp (id INT, val TEXT CHECK (val <> 'bad'), "
                  + "PRIMARY KEY (id)) PARTITION BY RANGE (id)");
      sub.execute("CREATE TABLE tp1 PARTITION OF tp "
                  + "FOR VALUES FROM (1) TO (51)");
      sub.execute("CREATE TABLE tp2 PARTITION OF tp "
                  + "FOR VALUES FROM (51) TO (" + (COPY_ROWS + 1) + ")");
    }
    createPublication("tp");
    createSubscription(true /* copyData */);

    waitForPartialCopy(subConn, "tp");
    fixBadRows("tp");

    waitForAllTablesReady(SUB_NAME);
    assertCopiedOnce(subConn, "tp");
  }

  /**
   * A retry into a colocated table: the removal rewrites the table into new
   * storage inside the database's shared colocation tablet.
   */
  @Test
  public void testTableSyncRetriesIntoColocatedTable() throws Exception {
    final String colocatedDb = "sub_colocated";
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("CREATE DATABASE " + colocatedDb + " WITH COLOCATION = true");
    }
    createFailingCopySource(colocatedDb, "t");
    try (Connection conn = getConnectionBuilder().withDatabase(colocatedDb)
                               .connect();
         Statement sub = conn.createStatement()) {
      enableTablesyncFastPath(conn, colocatedDb);
      sub.execute("CREATE TABLE t (id INT PRIMARY KEY, "
                  + "val TEXT CHECK (val <> 'bad'))");
      createPublication("t");
      sub.execute(createSubscriptionSql(SUB_NAME, PUB_NAME, true));
      try {
        waitForPartialCopy(conn, "t");
        fixBadRows("t");
        TestUtils.waitFor(() -> {
          try (Statement stmt = conn.createStatement();
               ResultSet rs = stmt.executeQuery(
                   "SELECT count(*) FROM pg_subscription_rel "
                   + "WHERE srsubstate <> 'r'")) {
            return rs.next() && rs.getInt(1) == 0;
          }
        }, LIFECYCLE_TIMEOUT_MS, POLL_INTERVAL_MS);
        assertCopiedOnce(conn, "t");
      } finally {
        sub.execute("ALTER SUBSCRIPTION " + SUB_NAME + " DISABLE");
        sub.execute("DROP SUBSCRIPTION " + SUB_NAME);
      }
    }
  }

  /**
   * DROP SUBSCRIPTION and REFRESH PUBLICATION warn when a table leaves with
   * the rows of an unfinished copy.  A long wal_retrieve_retry_interval keeps
   * the failed copy from being retried, so its rows stay.  They warn by the
   * sync worker's yb_tablesync_fast_path, not by the session's.
   */
  @Test
  public void testPartialCopyWarnings() throws Exception {
    restartWithPgConf("wal_retrieve_retry_interval=600s");
    enableTablesyncFastPath(subConn, SUB_DB);
    createFailingCopySource(SUB_DB, "t", "t_nopk");
    try (Statement sub = subConn.createStatement()) {
      sub.execute("CREATE TABLE t (id INT PRIMARY KEY, "
                  + "val TEXT CHECK (val <> 'bad'))");
      sub.execute("CREATE TABLE t_nopk (id INT, val TEXT CHECK (val <> 'bad'))");
    }
    createPublication("t", "t_nopk");
    createSubscription(true /* copyData */);
    waitForPartialCopy(subConn, "t", "t_nopk");

    try (Statement pub = pubConn.createStatement();
         Statement sub = subConn.createStatement()) {
      sub.execute("SET yb_tablesync_fast_path = off");
      pub.execute("ALTER PUBLICATION " + PUB_NAME + " DROP TABLE t");
      sub.execute("ALTER SUBSCRIPTION " + SUB_NAME + " REFRESH PUBLICATION");
      assertTrue("REFRESH must warn about t",
                 warnings(sub).contains("table \"public.t\" keeps the rows "
                                        + "of an unfinished initial copy"));
      sub.execute("ALTER SUBSCRIPTION " + SUB_NAME + " DISABLE");
      sub.execute("DROP SUBSCRIPTION " + SUB_NAME);
      assertTrue("DROP must warn about t_nopk",
                 warnings(sub).contains("table \"public.t_nopk\" keeps the "
                                        + "rows of an unfinished initial copy"));
    }
    assertEquals("the rows of the unfinished copy must stay",
                 COPY_ROWS - COPY_BATCH_ROWS, rowCount("t"));
  }

  /**
   * A retried copy removes every row of the table, so the initial copy must
   * start from an empty table.  CREATE SUBSCRIPTION and REFRESH PUBLICATION
   * refuse a table that holds rows with copy_data, and accept it without.
   * They refuse by the sync workers' yb_tablesync_fast_path, so they still
   * refuse from a session that has it off.
   */
  @Test
  public void testTableSyncRefusesNonEmptyTable() throws Exception {
    enableTablesyncFastPath(subConn, SUB_DB);
    createPublishedTable("t1", stmt ->
        stmt.execute("CREATE TABLE t1 (id INT PRIMARY KEY, val TEXT)"));
    createPublishedTable("t2", stmt ->
        stmt.execute("CREATE TABLE t2 (id INT PRIMARY KEY, val TEXT)"));
    try (Statement sub = subConn.createStatement()) {
      sub.execute("INSERT INTO t1 VALUES (1, 'local')");
      sub.execute("INSERT INTO t2 VALUES (1, 'local')");
    }
    createPublication("t1");

    try (Statement sub = subConn.createStatement()) {
      sub.execute("SET yb_tablesync_fast_path = off");
      runInvalidQuery(sub, createSubscriptionSql(SUB_NAME, PUB_NAME, true),
                      "cannot copy initial data into table \"public.t1\" "
                      + "because it is not empty");
    }
    createSubscription(false);
    waitForWorkerPid(SUB_NAME);
    waitForTableState(SUB_NAME, "t1", "r");

    try (Statement pub = pubConn.createStatement();
         Statement sub = subConn.createStatement()) {
      pub.execute("ALTER PUBLICATION " + PUB_NAME + " ADD TABLE t2");
      runInvalidQuery(sub, "ALTER SUBSCRIPTION " + SUB_NAME
                      + " REFRESH PUBLICATION WITH (copy_data = true)",
                      "cannot copy initial data into table \"public.t2\" "
                      + "because it is not empty");
      assertEquals("the failed REFRESH must not add t2", 1,
                   getSubscriptionRelCount(SUB_NAME));
      sub.execute("ALTER SUBSCRIPTION " + SUB_NAME
                  + " REFRESH PUBLICATION WITH (copy_data = false)");
    }
    waitForTableState(SUB_NAME, "t2", "r");
    assertEquals("the local rows must stay", 1, rowCount("t1"));
    assertEquals("the local rows must stay", 1, rowCount("t2"));
  }

  /**
   * A retried copy removes every row of the table, so no other subscription
   * may replicate into a table that is copied.  With copy_data a table that
   * another subscription replicates into is refused; without, only while the
   * other subscription is still copying it.
   */
  @Test
  public void testTableSyncRefusesSharedTable() throws Exception {
    enableTablesyncFastPath(subConn, SUB_DB);
    final String sub2 = "test_sub2";
    final String pub2 = "test_pub2";
    createFailingCopySource(SUB_DB, "t");
    try (Statement pub = pubConn.createStatement();
         Statement sub = subConn.createStatement()) {
      sub.execute("CREATE TABLE t (id INT PRIMARY KEY, "
                  + "val TEXT CHECK (val <> 'bad'))");
      sub.execute("ALTER TABLE t REPLICA IDENTITY FULL");
      pub.execute("CREATE PUBLICATION " + pub2 + " FOR TABLE t");
    }
    createPublication("t");
    createSubscription(true /* copyData */);
    waitForPartialCopy(subConn, "t");

    try (Statement sub = subConn.createStatement()) {
      runInvalidQuery(sub, createSubscriptionSql(sub2, pub2, true),
                      "cannot copy initial data into table \"public.t\" "
                      + "because subscription \"" + SUB_NAME
                      + "\" also replicates into it");
      runInvalidQuery(sub, createSubscriptionSql(sub2, pub2, false),
                      "cannot replicate into table \"public.t\" while "
                      + "subscription \"" + SUB_NAME
                      + "\" is copying its initial data");
    }

    fixBadRows("t");
    waitForAllTablesReady(SUB_NAME);
    try (Statement pub = pubConn.createStatement();
         Statement sub = subConn.createStatement()) {
      sub.execute(createSubscriptionSql(sub2, pub2, false));
      try {
        waitForTableState(sub2, "t", "r");
      } finally {
        sub.execute("ALTER SUBSCRIPTION " + sub2 + " DISABLE");
        sub.execute("DROP SUBSCRIPTION " + sub2);
        pub.execute("DROP PUBLICATION " + pub2);
      }
    }
    assertCopiedOnce(subConn, "t");
  }

  /**
   * Two publisher tables can map to a partitioned table and one of its
   * partitions on the subscriber.  The parent's copy then writes into the
   * partition, and a retry of it would remove the partition's own rows, so
   * one subscription is held to the same rule as two: with copy_data, neither
   * may join while the other is in the subscription.
   */
  @Test
  public void testTableSyncRefusesPartitionOfSyncedTable() throws Exception {
    enableTablesyncFastPath(subConn, SUB_DB);
    try (Statement pub = pubConn.createStatement();
         Statement sub = subConn.createStatement()) {
      for (String t : new String[] {"tp", "tp1"}) {
        pub.execute("CREATE TABLE " + t + " (id INT PRIMARY KEY, val TEXT)");
      }
      pub.execute("INSERT INTO tp1 SELECT g, 'v' || g "
                  + "FROM generate_series(1, 50) g");
      pub.execute("INSERT INTO tp SELECT g, 'v' || g "
                  + "FROM generate_series(51, 100) g");
      sub.execute("CREATE TABLE tp (id INT PRIMARY KEY, val TEXT) "
                  + "PARTITION BY RANGE (id)");
      sub.execute("CREATE TABLE tp1 PARTITION OF tp FOR VALUES FROM (1) TO (51)");
      sub.execute("CREATE TABLE tp2 PARTITION OF tp "
                  + "FOR VALUES FROM (51) TO (101)");
    }
    final String sharesRows = "because subscription \"" + SUB_NAME
                              + "\" also replicates into it";

    // Both in one CREATE SUBSCRIPTION.
    createPublication("tp", "tp1");
    try (Statement sub = subConn.createStatement()) {
      runInvalidQuery(sub, createSubscriptionSql(SUB_NAME, PUB_NAME, true),
                      sharesRows);
    }

    // The parent added once the partition is ready.
    try (Statement pub = pubConn.createStatement()) {
      pub.execute("ALTER PUBLICATION " + PUB_NAME + " DROP TABLE tp");
    }
    createSubscription(true /* copyData */);
    waitForTableState(SUB_NAME, "tp1", "r");
    try (Statement pub = pubConn.createStatement();
         Statement sub = subConn.createStatement()) {
      pub.execute("ALTER PUBLICATION " + PUB_NAME + " ADD TABLE tp");
      runInvalidQuery(sub, "ALTER SUBSCRIPTION " + SUB_NAME
                      + " REFRESH PUBLICATION WITH (copy_data = true)",
                      "cannot copy initial data into table \"public.tp\" "
                      + sharesRows);
      assertEquals("the failed REFRESH must not add tp", 1,
                   getSubscriptionRelCount(SUB_NAME));
      sub.execute("ALTER SUBSCRIPTION " + SUB_NAME
                  + " REFRESH PUBLICATION WITH (copy_data = false)");
    }
    waitForTableState(SUB_NAME, "tp", "r");
    assertEquals("the partition's rows must stay", 50, rowCount("tp1"));
    assertEquals("tp's rows were not copied", 0, rowCount("tp2"));
  }

  /**
   * REFRESH checks the tables it adds once it has removed the ones that left
   * the publication, so a partition replaced by its parent does not refuse
   * the parent's copy.
   */
  @Test
  public void testTableSyncRefreshReplacesPartitionWithParent() throws Exception {
    enableTablesyncFastPath(subConn, SUB_DB);
    try (Statement pub = pubConn.createStatement();
         Statement sub = subConn.createStatement()) {
      for (String t : new String[] {"tp", "tp1"}) {
        pub.execute("CREATE TABLE " + t + " (id INT PRIMARY KEY, val TEXT)");
      }
      pub.execute("INSERT INTO tp SELECT g, 'v' || g "
                  + "FROM generate_series(51, 100) g");
      sub.execute("CREATE TABLE tp (id INT PRIMARY KEY, val TEXT) "
                  + "PARTITION BY RANGE (id)");
      sub.execute("CREATE TABLE tp1 PARTITION OF tp FOR VALUES FROM (1) TO (51)");
      sub.execute("CREATE TABLE tp2 PARTITION OF tp "
                  + "FOR VALUES FROM (51) TO (101)");
    }
    createPublication("tp1");
    createSubscription(false /* copyData */);
    waitForTableState(SUB_NAME, "tp1", "r");

    try (Statement pub = pubConn.createStatement();
         Statement sub = subConn.createStatement()) {
      pub.execute("ALTER PUBLICATION " + PUB_NAME + " DROP TABLE tp1");
      pub.execute("ALTER PUBLICATION " + PUB_NAME + " ADD TABLE tp");
      sub.execute("ALTER SUBSCRIPTION " + SUB_NAME
                  + " REFRESH PUBLICATION WITH (copy_data = true)");
    }
    waitForTableState(SUB_NAME, "tp", "r");
    assertEquals("REFRESH must replace tp1 with tp", 1,
                 getSubscriptionRelCount(SUB_NAME));
    assertEquals("the copy must fill tp", 50, rowCount("tp"));
  }

  /**
   * The sync must not start its copy while a user's write into the table is
   * still open, or a retry would remove that row with the copy's.  A writer
   * into a partition locks only the partition, so the sync waits on each
   * partition too.
   */
  @Test
  public void testTableSyncWaitsForPartitionWriter() throws Exception {
    enableTablesyncFastPath(subConn, SUB_DB);
    try (Statement pub = pubConn.createStatement();
         Statement sub = subConn.createStatement()) {
      pub.execute("CREATE TABLE tp (id INT PRIMARY KEY, val TEXT)");
      pub.execute("INSERT INTO tp SELECT g, 'v' || g "
                  + "FROM generate_series(1, 100) g");
      sub.execute("CREATE TABLE tp (id INT PRIMARY KEY, val TEXT) "
                  + "PARTITION BY RANGE (id)");
      sub.execute("CREATE TABLE tp1 PARTITION OF tp FOR VALUES FROM (1) TO (51)");
      sub.execute("CREATE TABLE tp2 PARTITION OF tp "
                  + "FOR VALUES FROM (51) TO (101)");
    }
    createPublication("tp");

    try (Connection writer = getConnectionBuilder().withDatabase(SUB_DB).connect();
         Statement w = writer.createStatement()) {
      writer.setAutoCommit(false);
      w.execute("INSERT INTO tp1 VALUES (1, 'local')");

      createSubscription(true /* copyData */);
      TestUtils.waitFor(() -> tablesyncWorkerCount(subConn, SUB_NAME) > 0,
                        LIFECYCLE_TIMEOUT_MS, POLL_INTERVAL_MS);
      // Ample for an unblocked sync of 100 rows to reach DATASYNC.
      Thread.sleep(BuildTypeUtil.adjustTimeout(10000));
      assertEquals("the sync must wait for the open write into tp1", "i",
                   tableState("tp"));

      long errorsBefore = syncErrorCount(SUB_NAME);
      writer.commit();
      // The committed row now makes the table non-empty, which the sync
      // refuses.
      TestUtils.waitFor(() -> syncErrorCount(SUB_NAME) > errorsBefore,
                        LIFECYCLE_TIMEOUT_MS, POLL_INTERVAL_MS);
    }
    assertEquals("the sync must not have started its copy", "i",
                 tableState("tp"));
    assertEquals("only the user's row must be there", 1, rowCount("tp"));
  }

  /**
   * Verifies that a subscription can be dropped and recreated successfully,
   * with a new apply worker and slot.  With copy_data=false no tablesync
   * worker runs.
   */
  @Test
  public void testSubscriptionRecreation() throws Exception {
    createPublishedTable("t", stmt ->
        stmt.execute("CREATE TABLE t (id INT PRIMARY KEY, val TEXT)"));
    createPublication("t");

    // First creation.
    createSubscription(false);
    waitForWorkerPid(SUB_NAME);
    waitForTableState(SUB_NAME, "t", "r");

    // Drop cleanly.
    dropSubscriptionCleanly();
    waitForNoWorker(SUB_NAME);

    // Recreate under the same name.
    createSubscription(false);
    waitForWorkerPid(SUB_NAME);
    waitForTableState(SUB_NAME, "t", "r");
  }

  /**
   * Two sessions, such as the tablesync workers of two tables, create an
   * origin at the same time.  The second one reads the catalog before it waits
   * for the first one's lock, and must still see the ID the first one took.
   */
  @Test
  public void testConcurrentOriginCreation() throws Exception {
    ExecutorService exec = Executors.newSingleThreadExecutor();
    try (Connection holder =
             getConnectionBuilder().withDatabase(SUB_DB).connect();
         Connection waiter =
             getConnectionBuilder().withDatabase(SUB_DB).connect();
         Statement h = holder.createStatement();
         Statement w = waiter.createStatement()) {
      holder.setAutoCommit(false);
      h.execute("SELECT pg_replication_origin_create('origin_a')");
      Future<?> waiting = exec.submit(() -> {
        w.execute("SELECT pg_replication_origin_oid('origin_b'), "
                  + "pg_replication_origin_create('origin_b')");
        return null;
      });
      Thread.sleep(3000);
      assertTrue("the second creation should wait for the first one's lock",
                 !waiting.isDone());
      holder.commit();
      waiting.get(LIFECYCLE_TIMEOUT_MS, TimeUnit.MILLISECONDS);
    } finally {
      exec.shutdownNow();
    }
    try (Statement sub = subConn.createStatement();
         ResultSet rs = sub.executeQuery(
             "SELECT count(DISTINCT roident) FROM pg_replication_origin "
             + "WHERE roname IN ('origin_a', 'origin_b')")) {
      assertTrue(rs.next());
      assertEquals(2, rs.getInt(1));
    }
  }

  /**
   * A copy in progress must not hold pg_replication_origin: with object
   * locking, a lock taken in the copy transaction lasts until it commits, and
   * every origin creation conflicts with it.  tab_free's sync starts only once
   * tab_held's copy is held in a trigger, so it must create its origin while
   * that copy runs; so must CREATE SUBSCRIPTION in another database.
   */
  @Test
  public void testCopyDoesNotHoldOriginCatalog() throws Exception {
    for (String t : new String[] {"tab_held", "tab_free"}) {
      createPublishedTable(t, stmt ->
          stmt.execute("CREATE TABLE " + t + " (a INT PRIMARY KEY)"));
      try (Statement pub = pubConn.createStatement()) {
        pub.execute("INSERT INTO " + t + " SELECT generate_series(1, 3)");
      }
    }
    // The tserver runs on this host, so the trigger sees the gate file.
    Path gate = Files.createTempDirectory("origin_lock").resolve("release");
    try (Statement sub = subConn.createStatement()) {
      sub.execute("CREATE FUNCTION hold() RETURNS trigger LANGUAGE plpgsql AS $$ "
                  + "BEGIN FOR i IN 1..240 LOOP "
                  + "EXIT WHEN (pg_stat_file('" + gate + "', true)).size IS NOT NULL; "
                  + "PERFORM pg_sleep(0.5); END LOOP; RETURN NEW; END $$");
      sub.execute("CREATE TRIGGER t_hold BEFORE INSERT ON tab_held "
                  + "FOR EACH ROW EXECUTE FUNCTION hold()");
      sub.execute("ALTER TABLE tab_held ENABLE ALWAYS TRIGGER t_hold");
    }
    createPublication("tab_held");
    createSubscription(true /* copyData */);

    try {
      TestUtils.waitFor(() -> {
        try (Statement stmt = subConn.createStatement();
             ResultSet rs = stmt.executeQuery(
                 "SELECT count(*) FROM pg_stat_activity WHERE backend_type = "
                 + "'logical replication tablesync worker' "
                 + "AND wait_event = 'PgSleep'")) {
          return rs.next() && rs.getInt(1) == 1;
        }
      }, LIFECYCLE_TIMEOUT_MS, POLL_INTERVAL_MS);

      try (Statement pub = pubConn.createStatement();
           Statement sub = subConn.createStatement()) {
        pub.execute("ALTER PUBLICATION " + PUB_NAME + " ADD TABLE tab_free");
        sub.execute("ALTER SUBSCRIPTION " + SUB_NAME + " REFRESH PUBLICATION");
      }
      // Well inside the 120s the held copy waits for its gate.
      TestUtils.waitFor(() -> "r".equals(tableState("tab_free")),
                        BuildTypeUtil.adjustTimeout(60000), POLL_INTERVAL_MS);
      assertEquals("tab_held's copy must still be held", "d",
                   tableState("tab_held"));

      try (Statement stmt = connection.createStatement()) {
        stmt.execute("CREATE DATABASE other_db");
      }
      try (Connection other =
               getConnectionBuilder().withDatabase("other_db").connect();
           Statement stmt = other.createStatement()) {
        stmt.execute("SET statement_timeout = '30s'");
        stmt.execute("CREATE SUBSCRIPTION other_sub CONNECTION 'host="
                     + getPgHost(0) + " port=" + getPgPort(0) + " dbname="
                     + PUB_DB + "' PUBLICATION " + PUB_NAME
                     + " WITH (connect = false, slot_name = NONE)");
        stmt.execute("DROP SUBSCRIPTION other_sub");
      }
    } finally {
      Files.write(gate, new byte[] {1});
    }

    waitForAllTablesReady(SUB_NAME);
    assertEquals(3, rowCount("tab_held"));
    assertEquals(3, rowCount("tab_free"));
  }

  /**
   * Verifies that multiple tables subscribed with copy_data=false are all
   * READY and tracked in pg_subscription_rel.
   */
  @Test
  public void testMultipleTableSync() throws Exception {
    createPublishedTable("t1", stmt ->
        stmt.execute("CREATE TABLE t1 (id INT PRIMARY KEY, val TEXT)"));
    createPublishedTable("t2", stmt ->
        stmt.execute("CREATE TABLE t2 (id INT PRIMARY KEY, val TEXT)"));
    createPublishedTable("t3", stmt ->
        stmt.execute("CREATE TABLE t3 (id INT PRIMARY KEY, val TEXT)"));
    createPublication("t1", "t2", "t3");
    createSubscription(false);

    waitForWorkerPid(SUB_NAME);
    waitForAllTablesReady(SUB_NAME);

    assertEquals("All 3 tables should be tracked in pg_subscription_rel",
                 3, getSubscriptionRelCount(SUB_NAME));
  }

  /**
   * Verifies that ALTER SUBSCRIPTION ... REFRESH PUBLICATION with
   * copy_data=false adds a newly published table as READY.
   */
  @Test
  public void testAlterSubscriptionRefresh() throws Exception {
    createPublishedTable("t1", stmt ->
        stmt.execute("CREATE TABLE t1 (id INT PRIMARY KEY, val TEXT)"));
    createPublication("t1");
    createSubscription(false);

    waitForWorkerPid(SUB_NAME);
    waitForTableState(SUB_NAME, "t1", "r");

    // Add a second table to the publication.
    createPublishedTable("t2", stmt ->
        stmt.execute("CREATE TABLE t2 (id INT PRIMARY KEY, val TEXT)"));
    try (Statement pub = pubConn.createStatement()) {
      pub.execute("ALTER PUBLICATION " + PUB_NAME + " ADD TABLE t2");
    }

    // Refresh the subscription to pick up the new table.
    try (Statement sub = subConn.createStatement()) {
      sub.execute("ALTER SUBSCRIPTION " + SUB_NAME
                  + " REFRESH PUBLICATION WITH (copy_data = false)");
    }

    waitForTableState(SUB_NAME, "t2", "r");
    assertEquals("Both tables should be tracked", 2,
                 getSubscriptionRelCount(SUB_NAME));
  }

  /**
   * Verifies that a replication slot is created on the publisher when a
   * subscription is created.
   */
  @Test
  public void testReplicationSlotCreated() throws Exception {
    createPublishedTable("t", stmt ->
        stmt.execute("CREATE TABLE t (id INT PRIMARY KEY, val TEXT)"));
    createPublication("t");

    assertEquals("No replication slots before subscription creation",
                 0, getReplicationSlotCount());

    createSubscription(false);
    waitForWorkerPid(SUB_NAME);

    assertEquals("Replication slot should be created",
                 1, getReplicationSlotCount());

    // Verify the slot name contains the subscription name.
    try (Statement stmt = pubConn.createStatement();
         ResultSet rs = stmt.executeQuery(
             "SELECT slot_name FROM pg_replication_slots "
             + "WHERE plugin IN ('pgoutput', 'yboutput')")) {
      assertTrue(rs.next());
      String slotName = rs.getString(1);
      LOG.info("Replication slot name: {}", slotName);
      assertTrue("Slot name should contain subscription name",
                 slotName.contains(SUB_NAME));
    }
  }

  /** A subscription that never connects, so no worker or slot is involved. */
  private void createUnconnectedSubscription() throws Exception {
    try (Statement sub = subConn.createStatement()) {
      sub.execute(createSubscriptionSql(
          SUB_NAME, PUB_NAME,
          "connect = false, enabled = false, create_slot = false, "
          + "slot_name = NONE"));
    }
  }

  /**
   * A backend that falls behind on the invalidation queue while subscription
   * messages overflow it must not be reset unless it is a logical replication
   * worker: a reset flushes all its caches and can fail its transaction.
   */
  @Test
  @BypassConnMgr(reason = BasePgSQLTest.INCORRECT_CONN_STATE_BEHAVIOR)
  public void testSubscriptionInvalsDoNotResetOtherBackends() throws Exception {
    createUnconnectedSubscription();
    ExecutorService exec = Executors.newSingleThreadExecutor();
    try (Connection holder = getConnectionBuilder().connect();
         Connection lagging = getConnectionBuilder().connect();
         Statement h = holder.createStatement();
         Statement x = lagging.createStatement();
         Statement y = subConn.createStatement()) {
      List<String> laggingReset = watchLogsFor("resetState of " + backendPid(x) + "$");
      List<String> senderReset = watchLogsFor("resetState of " + backendPid(y) + "$");
      h.execute("SELECT pg_advisory_lock(4242)");

      // While it waits for the lock, the backend reads no invalidations.
      Future<?> blocked = exec.submit(() -> {
        x.executeQuery("SELECT pg_advisory_xact_lock(4242)").close();
        return null;
      });
      TestUtils.waitFor(() -> {
        try (ResultSet rs = h.executeQuery(
                 "SELECT count(*) FROM pg_stat_activity WHERE state = 'active' "
                 + "AND query LIKE 'SELECT pg_advisory_xact_lock%'")) {
          return rs.next() && rs.getInt(1) == 1;
        }
      }, LIFECYCLE_TIMEOUT_MS, POLL_INTERVAL_MS);

      // Each update queues subscription messages, as a worker's
      // pg_subscription_rel writes do; 5000 of them overflow the queue
      // (MAXNUMMESSAGES).  ALTER SUBSCRIPTION would too, but each one bumps
      // the catalog version and takes far longer.
      y.execute("SET yb_non_ddl_txn_for_sys_tables_allowed = on");
      y.execute("DO $$ BEGIN FOR i IN 1..5000 LOOP "
                + "UPDATE pg_subscription SET subsynccommit = "
                + "CASE WHEN i % 2 = 0 THEN 'on' ELSE 'off' END "
                + "WHERE subname = '" + SUB_NAME + "'; END LOOP; END $$");

      // The sender reads none of its own messages while it queues them, so the
      // overflow resets the sender itself.
      TestUtils.waitFor(() -> !senderReset.isEmpty(), LIFECYCLE_TIMEOUT_MS, POLL_INTERVAL_MS);
      h.execute("SELECT pg_advisory_unlock(4242)");
      blocked.get(BuildTypeUtil.adjustTimeout(LIFECYCLE_TIMEOUT_MS), TimeUnit.MILLISECONDS);
      assertTrue("the lagging backend must not be reset", laggingReset.isEmpty());
    } finally {
      exec.shutdownNow();
    }
  }

  private static int backendPid(Statement stmt) throws Exception {
    return getSingleRow(stmt, "SELECT pg_backend_pid()").getInt(0);
  }

  /**
   * ALTER SUBSCRIPTION ... RENAME TO and OWNER TO change no user table
   * metadata, so they must not be breaking catalog changes, which can abort
   * concurrent transactions.
   */
  @Test
  public void testSubscriptionRenameAndOwnerAreNotBreaking() throws Exception {
    createUnconnectedSubscription();
    try (Statement stmt = subConn.createStatement()) {
      stmt.execute("CREATE ROLE sub_owner SUPERUSER");
      String versions = "SELECT current_version, last_breaking_version "
          + "FROM pg_yb_catalog_version WHERE db_oid = "
          + "(SELECT oid FROM pg_database WHERE datname = '" + SUB_DB + "')";
      Row before = getSingleRow(stmt, versions);
      stmt.execute("ALTER SUBSCRIPTION " + SUB_NAME + " RENAME TO test_sub_renamed");
      stmt.execute("ALTER SUBSCRIPTION test_sub_renamed OWNER TO sub_owner");
      Row after = getSingleRow(stmt, versions);
      assertTrue("both must bump the catalog version: " + before + " -> " + after,
                 after.getLong(0) >= before.getLong(0) + 2);
      assertEquals("neither may be a breaking change",
                   before.getLong(1), after.getLong(1));
    }
  }

  /**
   * A subscription renamed while DROP or ALTER waited for its lock is no
   * longer the one the statement names, so neither may touch it.
   */
  @Test
  public void testDropAndAlterIgnoreRenamedSubscription() throws Exception {
    createUnconnectedSubscription();
    for (String sql : new String[] {
             "DROP SUBSCRIPTION " + SUB_NAME,
             "ALTER SUBSCRIPTION " + SUB_NAME + " SET (binary = true)"}) {
      String error = runWhileAlterCommits("RENAME TO test_sub_renamed", sql);
      assertTrue(sql + ": " + error,
                 error != null && error.contains(
                     "subscription \"" + SUB_NAME + "\" does not exist"));
      try (Statement stmt = subConn.createStatement()) {
        assertOneRow(stmt, "SELECT subname, subbinary FROM pg_subscription",
                     "test_sub_renamed", false);
        stmt.execute("ALTER SUBSCRIPTION test_sub_renamed RENAME TO " + SUB_NAME);
      }
    }
  }

  /**
   * On a slot with SEQUENCE LSNs, the default of
   * pg_create_logical_replication_slot, the apply worker cannot tell which
   * changes a table's initial copy already holds, so it must refuse the slot
   * rather than lose changes.
   */
  @Test
  public void testSequenceSlotIsRefused() throws Exception {
    createPublishedTable("t", stmt ->
        stmt.execute("CREATE TABLE t (id INT PRIMARY KEY, val TEXT)"));
    createPublication("t");
    try (Statement pub = pubConn.createStatement();
         Statement sub = subConn.createStatement()) {
      for (String type : new String[] {"SEQUENCE", "HYBRID_TIME"}) {
        pub.execute("SELECT pg_create_logical_replication_slot('" + type.toLowerCase()
                    + "_slot', 'yboutput', yb_lsn_type => '" + type + "')");
      }
      List<String> refused = watchLogsFor(
          "replication slot \"sequence_slot\" cannot be used by a subscription");
      sub.execute(createSubscriptionSql(SUB_NAME, PUB_NAME,
          "copy_data = false, create_slot = false, slot_name = 'sequence_slot'"));
      TestUtils.waitFor(() -> !refused.isEmpty(), LIFECYCLE_TIMEOUT_MS, POLL_INTERVAL_MS);

      sub.execute("ALTER SUBSCRIPTION " + SUB_NAME + " DISABLE");
      waitForNoWorker(SUB_NAME);
      sub.execute("ALTER SUBSCRIPTION " + SUB_NAME + " SET (slot_name = 'hybrid_time_slot')");
      sub.execute("ALTER SUBSCRIPTION " + SUB_NAME + " ENABLE");
      TestUtils.waitFor(() -> streamingWorkerAlive(subConn, SUB_NAME),
                        LIFECYCLE_TIMEOUT_MS, POLL_INTERVAL_MS);
    }
  }
}
