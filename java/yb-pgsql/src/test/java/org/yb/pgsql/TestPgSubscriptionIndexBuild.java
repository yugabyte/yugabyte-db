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
import static org.yb.AssertionWrappers.fail;

import java.sql.Connection;
import java.sql.Statement;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.Future;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.TimeoutException;

import org.junit.Test;
import org.junit.runner.RunWith;
import org.yb.YBParameterizedTestRunner;
import org.yb.client.TestUtils;
import org.yb.util.BuildTypeUtil;

/**
 * CREATE INDEX on a subscribed table while a worker has a transaction open on
 * it.  Every row the worker writes must be in the index.
 */
@RunWith(value = YBParameterizedTestRunner.class)
public class TestPgSubscriptionIndexBuild extends BasePgSubscriptionApplyTest {
  private static final int NUM_ROWS = 100;
  private static final int LOCK_KEY = 4242;

  private interface Action {
    void run() throws Exception;
  }

  public TestPgSubscriptionIndexBuild(String replicaIdentity) {
    super(replicaIdentity);
  }

  /**
   * The apply worker opens t before the index exists, and writes its rows after
   * CREATE INDEX has started.
   */
  @Test
  public void testCreateIndexBeforeApplyWrites() throws Exception {
    createReplicatedTable("t", stmt -> {
      stmt.execute("CREATE TABLE t (id INT, val INT, PRIMARY KEY (id ASC))");
    });
    createHoldTrigger("BEFORE", 1);
    createIndexWhileWorkerHeld(() -> execOnPublisher(
        "INSERT INTO t SELECT g, g FROM generate_series(1, " + NUM_ROWS + ") g"));
    checkIndexComplete();
  }

  /**
   * The apply worker has written all its rows but not committed them.  The
   * index backfill must wait for the commit, or it would miss them.
   */
  @Test
  public void testCreateIndexAfterApplyWrites() throws Exception {
    createReplicatedTable("t", stmt -> {
      stmt.execute("CREATE TABLE t (id INT, val INT, PRIMARY KEY (id ASC))");
    });
    createHoldTrigger("AFTER", NUM_ROWS);
    createIndexWhileWorkerHeld(() -> execOnPublisher(
        "INSERT INTO t SELECT g, g FROM generate_series(1, " + NUM_ROWS + ") g"));
    checkIndexComplete();
  }

  /** As above, for a tablesync worker that has copied all its rows. */
  @Test
  public void testCreateIndexAfterCopyWrites() throws Exception {
    runForOneReplicaIdentity();
    try (Statement pub = pubConn.createStatement();
         Statement sub = subConn.createStatement()) {
      for (Statement stmt : new Statement[] {pub, sub}) {
        stmt.execute("CREATE TABLE t (id INT, val INT, PRIMARY KEY (id ASC))");
        stmt.execute("ALTER TABLE t REPLICA IDENTITY " + replicaIdentity);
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
   * The tablesync worker starts before CREATE INDEX and copies after it.  It
   * must see the new index once it gets its lock on t.  The test holds a SHARE
   * lock on t, which makes the worker wait but not CREATE SUBSCRIPTION.
   */
  @Test
  public void testCopyAfterCreateIndex() throws Exception {
    try (Statement pub = pubConn.createStatement();
         Statement sub = subConn.createStatement()) {
      for (Statement stmt : new Statement[] {pub, sub}) {
        stmt.execute("CREATE TABLE t (id INT, val INT, PRIMARY KEY (id ASC))");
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
          "SELECT count(*) FROM pg_locks WHERE NOT granted AND relation = 't'::regclass")),
          TIMEOUT_MS, POLL_INTERVAL_MS);
      assertEquals("the copy must wait for the lock", "0", scalar(subConn,
          "SELECT count(*) FROM t"));
      exec(lockConn, "CREATE INDEX NONCONCURRENTLY t_val_idx ON t (val)");
      lockConn.commit();
    }
    waitForTablesReady(1);
    checkIndexComplete();
  }

  /**
   * Creates a trigger that makes the worker wait for an advisory lock at the
   * row with the given id.  The key of t is ASC, so that the worker gets the
   * rows in the order of their ids.  The AFTER trigger reads t first, to flush
   * the buffered rows.  The trigger is ENABLE ALWAYS because workers run with
   * session_replication_role = replica.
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
      // Wait until the worker waits for the advisory lock.
      TestUtils.waitFor(() -> {
        assertNoWorkerErrors();
        return "1".equals(scalar(subConn,
            "SELECT count(*) FROM pg_locks WHERE locktype = 'advisory' AND NOT granted"));
      }, TIMEOUT_MS, POLL_INTERVAL_MS);

      // CREATE INDEX must wait for the worker's transaction, so run it on
      // another thread.
      Future<?> createIndex = ddlThread.submit(() -> {
        exec(ddlConn, "CREATE INDEX t_val_idx ON t (val)");
        return null;
      });
      try {
        createIndex.get(10, TimeUnit.SECONDS);
        fail("CREATE INDEX must not finish while the worker's transaction is open");
      } catch (TimeoutException e) {
        // Expected.
      }
      exec(lockConn, "SELECT pg_advisory_unlock(" + LOCK_KEY + ")");
      createIndex.get(BuildTypeUtil.adjustTimeout(TIMEOUT_MS), TimeUnit.MILLISECONDS);
    } finally {
      ddlThread.shutdownNow();
    }
  }

  /** A worker restarts after an error, and that could hide the case under test. */
  private void assertNoWorkerErrors() throws Exception {
    assertEquals("worker errors", "0", scalar(subConn,
        "SELECT coalesce(sum(apply_error_count + sync_table_error_count), 0) "
        + "FROM pg_stat_subscription_stats WHERE subname = '" + SUB_NAME + "'"));
  }

  private void checkIndexComplete() throws Exception {
    waitForRowCount("t", NUM_ROWS);
    assertNoWorkerErrors();
    checkIndexes("t_val_idx");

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
