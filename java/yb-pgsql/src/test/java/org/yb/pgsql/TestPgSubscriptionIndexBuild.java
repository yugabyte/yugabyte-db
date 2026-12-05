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
import java.util.Map;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.Future;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.TimeoutException;

import org.junit.Test;
import org.junit.runner.RunWith;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;
import org.yb.YBTestRunner;
import org.yb.client.TestUtils;

/**
 * CREATE INDEX on a subscribed table while a worker writes it inside a
 * transaction.  Without object locking, CREATE INDEX waits for backends on an
 * older catalog version before it backfills; the worker must be among them, or
 * rows it writes with a table definition from before the index lack index
 * entries.  With object locking the table lock orders the two, so it is forced
 * off here (debug and release builds default differently).
 */
@RunWith(value = YBTestRunner.class)
public class TestPgSubscriptionIndexBuild extends BasePgSubscriptionApplyTest {
  private static final Logger LOG = LoggerFactory.getLogger(TestPgSubscriptionIndexBuild.class);
  private static final int NUM_ROWS = 100;
  private static final int LOCK_KEY = 4242;

  private static void disableObjectLocking(Map<String, String> flagMap) {
    flagMap.put("ysql_yb_ddl_transaction_block_enabled", "false");
    flagMap.put("enable_object_locking_for_table_locks", "false");
    flagMap.put("ysql_enable_concurrent_ddl", "false");
    flagMap.put("ysql_yb_enable_ddl_savepoint_support", "false");
  }

  @Override
  protected Map<String, String> getTServerFlags() {
    Map<String, String> flagMap = super.getTServerFlags();
    disableObjectLocking(flagMap);
    return flagMap;
  }

  @Override
  protected Map<String, String> getMasterFlags() {
    Map<String, String> flagMap = super.getMasterFlags();
    disableObjectLocking(flagMap);
    return flagMap;
  }

  private interface Action {
    void run() throws Exception;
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

      // With the worker counted, CREATE INDEX waits for its transaction, so it
      // runs on another thread while this one releases the lock.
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
