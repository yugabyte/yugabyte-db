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

import java.sql.Connection;
import java.sql.Statement;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.Future;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.TimeoutException;

import org.junit.Test;
import org.junit.runner.RunWith;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;
import org.yb.YBParameterizedTestRunner;
import org.yb.client.TestUtils;

/**
 * CREATE INDEX on a subscribed table while a worker writes it inside a
 * transaction.  The worker's table lock orders the two, so every row the
 * worker writes gets index entries, whether it commits before or after the
 * index build.
 */
@RunWith(value = YBParameterizedTestRunner.class)
public class TestPgSubscriptionIndexBuild extends BasePgSubscriptionApplyTest {
  private static final Logger LOG = LoggerFactory.getLogger(TestPgSubscriptionIndexBuild.class);
  private static final int NUM_ROWS = 100;
  private static final int LOCK_KEY = 4242;

  private interface Action {
    void run() throws Exception;
  }

  public TestPgSubscriptionIndexBuild(String replicaIdentity) {
    super(replicaIdentity);
  }

  /**
   * Apply worker, held before its first write to t: its table definition
   * predates the index, but the write itself carries the new schema version.
   */
  @Test
  public void testCreateIndexBeforeApplyWrites() throws Exception {
    createReplicatedTable("t", stmt -> {
      stmt.execute("CREATE TABLE t (id INT PRIMARY KEY, val INT)");
    });
    createHoldTrigger("BEFORE", 1);
    createIndexWhileWorkerHeld(() -> execOnPublisher(
        "INSERT INTO t SELECT g, g FROM generate_series(1, " + NUM_ROWS + ") g"));
    checkIndexComplete();
  }

  /**
   * Apply worker, held after writing every row and before committing: the
   * backfill must not read before the commit.
   */
  @Test
  public void testCreateIndexAfterApplyWrites() throws Exception {
    createReplicatedTable("t", stmt -> {
      stmt.execute("CREATE TABLE t (id INT PRIMARY KEY, val INT)");
    });
    createHoldTrigger("AFTER", NUM_ROWS);
    createIndexWhileWorkerHeld(() -> execOnPublisher(
        "INSERT INTO t SELECT g, g FROM generate_series(1, " + NUM_ROWS + ") g"));
    checkIndexComplete();
  }

  /** Tablesync worker, held after copying every row and before committing. */
  @Test
  public void testCreateIndexAfterCopyWrites() throws Exception {
    try (Statement pub = pubConn.createStatement();
         Statement sub = subConn.createStatement()) {
      for (Statement stmt : new Statement[] {pub, sub}) {
        stmt.execute("CREATE TABLE t (id INT PRIMARY KEY, val INT)");
        stmt.execute("ALTER TABLE t REPLICA IDENTITY FULL");
      }
      pub.execute("INSERT INTO t SELECT g, g FROM generate_series(1, " + NUM_ROWS + ") g");
    }
    createHoldTrigger("AFTER", NUM_ROWS);
    exec(pubConn, "CREATE PUBLICATION " + PUB_NAME + " FOR TABLE t");
    createIndexWhileWorkerHeld(() -> exec(subConn,
        createSubscriptionSql(SUB_NAME, PUB_NAME, "copy_data = true")));
    waitForTablesReady(1);
    checkIndexComplete();
  }

  /**
   * Tablesync worker started before CREATE INDEX, copying after it.  Its
   * catalog predates the index; the lock it takes on t for the copy accepts
   * invalidation messages, which with object locking bring the catalog up to
   * the node's version, so the copy writes the index entries.  A session
   * holding SHARE on t keeps the worker at that lock while it creates the
   * index; CREATE SUBSCRIPTION's ACCESS SHARE gets past it.
   */
  @Test
  public void testCopyAfterCreateIndex() throws Exception {
    try (Statement pub = pubConn.createStatement();
         Statement sub = subConn.createStatement()) {
      for (Statement stmt : new Statement[] {pub, sub}) {
        stmt.execute("CREATE TABLE t (id INT PRIMARY KEY, val INT)");
        stmt.execute("ALTER TABLE t REPLICA IDENTITY " + replicaIdentity);
      }
      pub.execute("INSERT INTO t SELECT g, g FROM generate_series(1, " + NUM_ROWS + ") g");
    }
    exec(pubConn, "CREATE PUBLICATION " + PUB_NAME + " FOR TABLE t");
    try (Connection lockConn = getConnectionBuilder().withDatabase(SUB_DB).connect()) {
      lockConn.setAutoCommit(false);
      exec(lockConn, "LOCK TABLE t IN SHARE MODE");
      exec(subConn, createSubscriptionSql(SUB_NAME, PUB_NAME, "copy_data = true"));
      TestUtils.waitFor(() -> "1".equals(scalar(subConn,
          "SELECT count(*) FROM pg_stat_subscription WHERE subname = '" + SUB_NAME
          + "' AND relid = 't'::regclass")), TIMEOUT_MS, POLL_INTERVAL_MS);
      assertEquals("the copy must wait for the lock", "0", scalar(subConn,
          "SELECT count(*) FROM t"));
      exec(lockConn, "CREATE INDEX NONCONCURRENTLY t_val_idx ON t (val)");
      lockConn.commit();
    }
    waitForTablesReady(1);
    checkIndexComplete();
  }

  /**
   * Holds the worker inside its transaction at the row with the given id until
   * the test releases an advisory lock.  An AFTER hold first reads t, which
   * flushes the rows buffered so far, so they are all written; a BEFORE hold
   * must not, or the worker would have t's old schema before the index.
   * ALWAYS, since workers run as session_replication_role = replica.
   */
  private void createHoldTrigger(String when, int holdId) throws Exception {
    exec(subConn, "CREATE FUNCTION t_hold() RETURNS trigger LANGUAGE plpgsql AS $$ "
                  + "BEGIN IF NEW.id = " + holdId + " THEN "
                  + (when.equals("AFTER") ? "PERFORM count(*) FROM public.t; " : "")
                  + "PERFORM pg_advisory_xact_lock(" + LOCK_KEY + "); "
                  + "END IF; RETURN NEW; END $$");
    exec(subConn, "CREATE TRIGGER t_hold " + when + " INSERT ON t "
                  + "FOR EACH ROW EXECUTE FUNCTION t_hold()");
    exec(subConn, "ALTER TABLE t ENABLE ALWAYS TRIGGER t_hold");
  }

  private void createIndexWhileWorkerHeld(Action startWrites) throws Exception {
    ExecutorService ddlThread = Executors.newSingleThreadExecutor();
    try (Connection lockConn = getConnectionBuilder().withDatabase(SUB_DB).connect();
         Connection ddlConn = getConnectionBuilder().withDatabase(SUB_DB).connect()) {
      exec(lockConn, "SELECT pg_advisory_lock(" + LOCK_KEY + ")");
      startWrites.run();
      // The worker has its transaction open once it waits on the lock.  A
      // worker error would only restart it, so fail on one rather than wait.
      TestUtils.waitFor(() -> {
        assertEquals("0", scalar(subConn,
            "SELECT coalesce(sum(apply_error_count + sync_table_error_count), 0) "
            + "FROM pg_stat_subscription_stats WHERE subname = '" + SUB_NAME + "'"));
        return "1".equals(scalar(subConn,
            "SELECT count(*) FROM pg_locks WHERE locktype = 'advisory' AND NOT granted"));
      }, TIMEOUT_MS, POLL_INTERVAL_MS);

      // CREATE INDEX waits for the worker's table lock, so it runs on another
      // thread while this one releases the advisory lock.
      Future<?> createIndex = ddlThread.submit(() -> {
        exec(ddlConn, "CREATE INDEX t_val_idx ON t (val)");
        return null;
      });
      try {
        createIndex.get(10, TimeUnit.SECONDS);
        LOG.info("CREATE INDEX finished while the worker's transaction was open");
      } catch (TimeoutException e) {
        LOG.info("CREATE INDEX is waiting for the worker's transaction");
      }
      exec(lockConn, "SELECT pg_advisory_unlock(" + LOCK_KEY + ")");
      createIndex.get(TIMEOUT_MS, TimeUnit.MILLISECONDS);
    } finally {
      ddlThread.shutdownNow();
    }
  }

  private void checkIndexComplete() throws Exception {
    waitForRowCount("t", NUM_ROWS);

    exec(subConn, "SET enable_seqscan = off");
    exec(subConn, "SET enable_bitmapscan = off");
    String plan = String.join("\n", fetchRows(subConn,
        "EXPLAIN SELECT count(*) FROM t WHERE val > 0").stream()
        .map(r -> r.get(0)).toArray(String[]::new));
    assertTrue(plan, plan.contains("Index Only Scan using t_val_idx"));
    assertEquals(String.valueOf(NUM_ROWS),
                 scalar(subConn, "SELECT count(*) FROM t WHERE val > 0"));
  }
}
