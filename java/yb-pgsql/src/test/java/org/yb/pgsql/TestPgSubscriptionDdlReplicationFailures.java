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
import static org.yb.AssertionWrappers.assertFalse;
import static org.yb.AssertionWrappers.assertTrue;

import com.google.common.net.HostAndPort;

import java.sql.Connection;
import java.sql.SQLException;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.Random;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

import org.junit.Test;
import org.junit.runner.RunWith;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;
import org.yb.YBTestRunner;
import org.yb.client.TestUtils;

/**
 * A replicated DDL that fails, waits or is interrupted: its transaction is applied fully, once, or
 * not at all.
 */
@RunWith(value = YBTestRunner.class)
public class TestPgSubscriptionDdlReplicationFailures extends BasePgSubscriptionDdlReplicationTest {
  private static final Logger LOG =
      LoggerFactory.getLogger(TestPgSubscriptionDdlReplicationFailures.class);

  private static final Pattern FINISH_LSN = Pattern.compile("finished at ([0-9A-F]+/[0-9A-F]+)");

  private static final String PAUSE_COMMIT_FLAG = "TEST_pause_commit_of_pid";

  private int lastId = 0;

  /**
   * Runs the DDL between two rows of t in one transaction.  The subscriber must keep failing with
   * the error, with neither row applied, until the cause is fixed there, and then apply both.
   */
  private void checkFixedCause(String error, String cause, String ddl, String fix)
      throws Exception {
    List<String> lines = collectPgLogLines(error);
    exec(subConn, cause);
    int first = ++lastId;
    int second = ++lastId;
    int ddls = replicatedDdlCount();

    execInTransaction("INSERT INTO t (id) VALUES (" + first + ")", ddl,
                      "INSERT INTO t (id) VALUES (" + second + ")");
    waitForLogLine(lines, error);
    // It is retried by itself.
    TestUtils.waitFor(() -> lines.size() > 1, TIMEOUT_MS, POLL_INTERVAL_MS);
    assertEquals(error + ": rows applied", "0",
                 scalar(subConn, "SELECT count(*) FROM t WHERE id IN (" + first + "," + second
                                 + ")"));
    assertEquals(error + ": DDLs run", ddls, replicatedDdlCount());
    assertTrue(error + ": apply errors", applyErrorCount() > 0);

    exec(subConn, fix);
    waitForCatchup();
    assertEquals(error + ": rows applied", "2",
                 scalar(subConn, "SELECT count(*) FROM t WHERE id IN (" + first + "," + second
                                 + ")"));
    assertEquals(error + ": DDLs run", ddls + 1, replicatedDdlCount());
  }

  @Test
  public void testRetrySucceedsOnceTheCauseIsFixed() throws Exception {
    execOnBoth("CREATE TABLE t (id INT PRIMARY KEY, a INT)");
    execOnBoth("CREATE TYPE ty AS ENUM ('a')");
    execOnBoth("CREATE SCHEMA s");
    createAllTablesPubSub("copy_data = false");

    checkFixedCause("relation \"x\" already exists",
                    "CREATE TABLE x (other TEXT)", "CREATE TABLE x (id INT PRIMARY KEY)",
                    "DROP TABLE x");
    checkFixedCause("type \"ty\" does not exist",
                    "DROP TYPE ty", "CREATE TABLE u (id INT PRIMARY KEY, v ty)",
                    "CREATE TYPE ty AS ENUM ('a')");
    checkFixedCause("schema \"s\" does not exist",
                    "DROP SCHEMA s", "CREATE TABLE s.w (id INT PRIMARY KEY)", "CREATE SCHEMA s");
    checkFixedCause("check constraint \"t_c\" of relation \"t\" is violated",
                    "INSERT INTO t VALUES (-1, 1)",
                    "ALTER TABLE t ADD CONSTRAINT t_c CHECK (id > 0)",
                    "DELETE FROM t WHERE id = -1");
    checkFixedCause("because other objects depend on it",
                    "CREATE VIEW v AS SELECT a FROM t", "ALTER TABLE t DROP COLUMN a",
                    "DROP VIEW v");
  }

  /** The subscription's owner must be allowed to take the role that ran the DDL. */
  @Test
  public void testOwnerMayNotSetRole() throws Exception {
    exec(connection, "CREATE ROLE ddl_role");
    exec(connection, "CREATE ROLE sub_owner LOGIN");
    // The tables belong to the test user, whom a subscription's owner has to be able to become.
    exec(connection, "GRANT pg_create_subscription, " + TEST_PG_USER + " TO sub_owner");
    exec(subConn, "GRANT CREATE ON DATABASE " + SUB_DB + " TO sub_owner");
    execOnBoth("GRANT CREATE ON SCHEMA public TO ddl_role");
    createAllTablesPubSub("copy_data = false, password_required = false");
    exec(subConn, "ALTER SUBSCRIPTION " + SUB_NAME + " OWNER TO sub_owner");
    List<String> lines = collectPgLogLines("permission denied to set role \"ddl_role\"");

    execInTransaction("SET LOCAL ROLE ddl_role", "CREATE TABLE r (id INT PRIMARY KEY)");
    waitForLogLine(lines, "permission denied");
    assertEquals("DDLs run", 0, replicatedDdlCount());

    exec(connection, "GRANT ddl_role TO sub_owner");
    execOnPublisher("INSERT INTO r VALUES (1)");
    waitForCatchup();
    waitForRows("SELECT id FROM r", Arrays.asList(row("1")));
    assertEquals("owner of the table", "ddl_role",
                 scalar(subConn, "SELECT relowner::regrole FROM pg_class WHERE relname = 'r'"));
  }

  /** SKIP gets past a DDL, together with the rows of its transaction. */
  @Test
  public void testSkipTheTransaction() throws Exception {
    execOnBoth("CREATE TABLE t (id INT PRIMARY KEY)");
    createAllTablesPubSub("copy_data = false, disable_on_error = true");
    exec(subConn, "CREATE TABLE x (other TEXT)");
    List<String> lines = collectPgLogLines("finished at");

    execInTransaction("INSERT INTO t VALUES (1)", "CREATE TABLE x (id INT PRIMARY KEY)",
                      "INSERT INTO t VALUES (2)");
    execOnPublisher("INSERT INTO t VALUES (3)");
    waitForDisabled();
    waitForLogLine(lines, "the position of the failed transaction");
    Matcher m = FINISH_LSN.matcher(lines.get(lines.size() - 1));
    assertTrue(lines.toString(), m.find());
    exec(subConn, "ALTER SUBSCRIPTION " + SUB_NAME + " SKIP (lsn = '" + m.group(1) + "')");
    enableSubscription();
    waitForCatchup();
    waitForRows("SELECT id FROM t", Arrays.asList(row("3")));
    assertEquals("DDLs run", 0, replicatedDdlCount());
  }

  /** Entries no capture writes.  Each stops the subscriber and changes nothing. */
  @Test
  public void testMalformedQueueEntries() throws Exception {
    execOnBoth("CREATE TABLE t (id INT PRIMARY KEY)");
    createAllTablesPubSub("copy_data = false, disable_on_error = true");

    String[][] entries = {
        {"{\"version\": 2, \"query\": \"CREATE TABLE m (id INT)\"}", "unsupported format version"},
        {"{\"query\": \"CREATE TABLE m (id INT)\"}", "unsupported format version"},
        {"{\"version\": 1}", "replicated DDL has no query"},
        {"{\"version\": 1, \"query\": \"CREATE TABLE m (id INT); DROP TABLE t\"}",
         "not a single statement"},
        {"{\"version\": 1, \"query\": \"\"}", "not a single statement"},
        {"{\"version\": 1, \"query\": \"DELETE FROM public.t\"}",
         "cannot replay replicated statement"},
        {"{\"version\": 1, \"query\": \"SELECT pg_sleep(0)\"}",
         "cannot replay replicated statement"},
        {"{\"version\": 1, \"query\": \"CREATE TABLE (\"}", "syntax error"},
    };
    for (String[] entry : entries) {
      List<String> lines = collectPgLogLines(entry[1]);
      lastId++;
      execOnPublisher("INSERT INTO t VALUES (" + lastId + ")");
      execOnPublisher("INSERT INTO " + DDL_QUEUE + " VALUES ("
                      + "(extract(epoch FROM clock_timestamp()) * 1000000)::bigint, 1, '"
                      + entry[0] + "')");
      waitForDisabled();
      waitForLogLine(lines, entry[1] + " for " + entry[0]);
      recordNewestDdlAsDone();
      enableSubscription();
      waitForCatchup();
      assertEquals("rows after " + entry[0], Integer.toString(lastId),
                   scalar(subConn, "SELECT count(*) FROM t"));
      assertEquals("table m after " + entry[0], null,
                   scalar(subConn, "SELECT to_regclass('m')"));
    }
  }

  /** Local transactions on the subscriber that hold the table, for longer than a DDL waits. */
  @Test
  public void testLocalTransactionHoldsTheTable() throws Exception {
    execOnBoth("CREATE TABLE t (id INT PRIMARY KEY)");
    createAllTablesPubSub("copy_data = false");

    try (Connection local = getConnectionBuilder().withDatabase(SUB_DB).connect()) {
      local.setAutoCommit(false);
      exec(local, "INSERT INTO t VALUES (100)");
      execInTransaction("INSERT INTO t VALUES (1)", "ALTER TABLE t ADD COLUMN a INT",
                        "INSERT INTO t VALUES (2, 20)");
      Thread.sleep(5000);
      try {
        exec(local, "INSERT INTO t VALUES (101)");
        local.commit();
      } catch (SQLException e) {
        // The DDL may win, which ends the local transaction.
        LOG.info("The local transaction failed: {}", e.getMessage());
        local.rollback();
      }
    }
    waitForCatchup();
    waitForRows("SELECT id, a FROM t WHERE id < 100",
                Arrays.asList(row("1", null), row("2", "20")));
    assertEquals("DDLs run", 1, replicatedDdlCount());
  }

  /** DISABLE, ENABLE and REFRESH while the stream holds DDLs that did not run yet. */
  @Test
  public void testDisableAndRefreshBeforeDdlIsReplayed() throws Exception {
    execOnBoth("CREATE TABLE t (id INT PRIMARY KEY)");
    createGate();
    createAllTablesPubSub("copy_data = false");

    try (Connection lockConn = holdGate(1)) {
      waitForGateHeld();
      execInTransaction("CREATE TABLE n (id INT PRIMARY KEY)", "INSERT INTO n VALUES (1)",
                        "ALTER TABLE t ADD COLUMN a INT", "INSERT INTO t VALUES (1, 10)");
      boolean refreshed = false;
      try {
        exec(subConn, "ALTER SUBSCRIPTION " + SUB_NAME + " REFRESH PUBLICATION");
        refreshed = true;
      } catch (SQLException e) {
        assertTrue(e.getMessage(), e.getMessage().contains("does not exist"));
      }
      assertFalse("REFRESH accepted a table that is not here yet", refreshed);
      exec(subConn, "ALTER SUBSCRIPTION " + SUB_NAME + " DISABLE");
    }
    disableSubscription();
    execInTransaction("INSERT INTO n VALUES (2)", "ALTER TABLE n ADD COLUMN b INT",
                      "INSERT INTO n VALUES (3, 30)");
    enableSubscription();
    waitForCatchup();
    exec(subConn, "ALTER SUBSCRIPTION " + SUB_NAME + " REFRESH PUBLICATION");
    execOnPublisher("INSERT INTO n VALUES (4, 40)");
    waitForCatchup();
    waitForRows("SELECT id, b FROM n",
                Arrays.asList(row("1", null), row("2", null), row("3", "30"), row("4", "40")));
    waitForRows("SELECT id, a FROM t", Arrays.asList(row("1", "10")));
    assertEquals("DDLs run", 3, replicatedDdlCount());
    waitForSubscriberValue("SELECT count(*) FROM pg_subscription_rel WHERE srsubstate <> 'r'", "0");
  }

  /** The apply worker is killed at random points of a run of transactions with DDL. */
  @Test
  public void testWorkerKilledWhileReplaying() throws Exception {
    final int transactions = 30;
    long seed = System.nanoTime();
    LOG.info("Random seed: {}", seed);
    Random random = new Random(seed);
    execOnBoth("CREATE TABLE t (id INT PRIMARY KEY)");
    createAllTablesPubSub("copy_data = false");

    List<Exception> failures = new ArrayList<>();
    Thread killer = new Thread(() -> {
      try (Connection conn = getConnectionBuilder().withDatabase(SUB_DB).connect()) {
        while (!Thread.currentThread().isInterrupted()) {
          Thread.sleep(200 + random.nextInt(1500));
          int pid = applyWorkerPid(conn, SUB_NAME);
          if (pid > 0) {
            exec(conn, "SELECT pg_terminate_backend(" + pid + ")");
          }
        }
      } catch (InterruptedException e) {
        // The end of the test.
      } catch (Exception e) {
        failures.add(e);
      }
    });
    killer.start();
    for (int i = 1; i <= transactions; i++) {
      execInTransaction("INSERT INTO t (id) VALUES (" + (2 * i - 1) + ")",
                        "ALTER TABLE t ADD COLUMN c" + i + " INT",
                        "INSERT INTO t (id, c" + i + ") VALUES (" + (2 * i) + ", " + i + ")");
    }
    Thread.sleep(20000);
    killer.interrupt();
    killer.join();
    assertTrue("the killer failed: " + failures, failures.isEmpty());

    waitForCatchup();
    String rows = "SELECT t::text FROM t ORDER BY id";
    assertEquals("rows", fetchRows(pubConn, rows), fetchRows(subConn, rows));
    assertEquals("DDLs run", transactions, replicatedDdlCount());
  }

  /** With lock_timeout set, a DDL that waits too long fails and is retried. */
  @Test
  public void testLockTimeout() throws Exception {
    execOnBoth("CREATE TABLE t (id INT PRIMARY KEY)");
    exec(subConn, "ALTER DATABASE " + SUB_DB + " SET lock_timeout = '2s'");
    createAllTablesPubSub("copy_data = false");
    List<String> timeouts = collectPgLogLines("canceling statement due to lock timeout");

    try (Connection local = getConnectionBuilder().withDatabase(SUB_DB).connect()) {
      local.setAutoCommit(false);
      exec(local, "LOCK TABLE t IN ACCESS EXCLUSIVE MODE");
      execInTransaction("ALTER TABLE t ADD COLUMN a INT", "INSERT INTO t VALUES (1, 10)");
      waitForLogLine(timeouts, "the DDL to give up on the lock");
      TestUtils.waitFor(() -> timeouts.size() > 1, TIMEOUT_MS, POLL_INTERVAL_MS);
      local.rollback();
    }
    waitForCatchup();
    waitForRows("SELECT id, a FROM t", Arrays.asList(row("1", "10")));
    assertEquals("DDLs run", 1, replicatedDdlCount());
  }

  /** A local transaction and a replicated one take the same two tables in opposite orders. */
  @Test
  public void testDeadlockWithLocalTransaction() throws Exception {
    execOnBoth("CREATE TABLE t1 (id INT PRIMARY KEY)");
    execOnBoth("CREATE TABLE t2 (id INT PRIMARY KEY)");
    createGate();
    createAllTablesPubSub("copy_data = false");

    try (Connection local = getConnectionBuilder().withDatabase(SUB_DB).connect()) {
      local.setAutoCommit(false);
      exec(local, "LOCK TABLE t2 IN ACCESS EXCLUSIVE MODE");
      try (Connection lockConn = holdGate(1)) {
        waitForGateHeld();
        execInTransaction("ALTER TABLE t1 ADD COLUMN a INT", "ALTER TABLE t2 ADD COLUMN a INT",
                          "INSERT INTO t1 VALUES (1, 10)", "INSERT INTO t2 VALUES (1, 10)");
      }
      Thread.sleep(5000);
      try {
        exec(local, "LOCK TABLE t1 IN ACCESS EXCLUSIVE MODE");
        LOG.info("The replicated transaction lost");
      } catch (SQLException e) {
        LOG.info("The local transaction lost: {}", e.getMessage());
      }
      local.rollback();
    }
    waitForCatchup();
    waitForRows("SELECT t1.a, t2.a FROM t1, t2", Arrays.asList(row("10", "10")));
    assertEquals("DDLs run", 2, replicatedDdlCount());
  }

  /**
   * Local DDL while DDLs are replayed: in the first round on the replicated table, then on others.
   * One round, because a DDL and a replayed ALTER TABLE of the same table can wait for each other
   * until one is aborted, after 30 seconds.
   */
  @Test
  public void testLocalDdlAtTheSameTime() throws Exception {
    final int transactions = 20;
    execOnBoth("CREATE TABLE t (id INT PRIMARY KEY)");
    createAllTablesPubSub("copy_data = false");

    AtomicBoolean done = new AtomicBoolean();
    CountDownLatch firstRoundDone = new CountDownLatch(1);
    AtomicInteger localDdls = new AtomicInteger();
    List<Exception> failures = new ArrayList<>();
    Thread localDdl = new Thread(() -> {
      try (Connection conn = getConnectionBuilder().withDatabase(SUB_DB).connect()) {
        for (int i = 1; !done.get(); i++) {
          for (String sql : Arrays.asList(
              "CREATE TABLE local" + i + " (id INT PRIMARY KEY)",
              "CREATE INDEX local_i" + i + " ON " + (i == 1 ? "t" : "local" + i) + " (id DESC)",
              "DROP INDEX local_i" + i)) {
            try {
              exec(conn, sql);
              localDdls.incrementAndGet();
            } catch (SQLException e) {
              // The apply worker may win.
              LOG.info("{}: {}", sql, e.getMessage());
            }
          }
          firstRoundDone.countDown();
        }
      } catch (Exception e) {
        failures.add(e);
      } finally {
        firstRoundDone.countDown();
      }
    });
    localDdl.start();
    try {
      for (int i = 1; i <= transactions; i++) {
        execInTransaction("INSERT INTO t (id) VALUES (" + (2 * i - 1) + ")",
                          "ALTER TABLE t ADD COLUMN c" + i + " INT",
                          "INSERT INTO t (id, c" + i + ") VALUES (" + (2 * i) + ", " + i + ")");
      }
      firstRoundDone.await();
      waitForCatchup();
    } finally {
      done.set(true);
      localDdl.join();
    }
    assertTrue("the local session failed: " + failures, failures.isEmpty());
    assertTrue("no local DDL succeeded", localDdls.get() > 0);
    String rows = "SELECT t::text FROM t ORDER BY id";
    assertEquals("rows", fetchRows(pubConn, rows), fetchRows(subConn, rows));
    assertEquals("DDLs run", transactions, replicatedDdlCount());
  }

  /** The apply worker is killed while the COMMIT of a transaction with a DDL is in flight. */
  @Test
  public void testWorkerKilledDuringCommit() throws Exception {
    killWorkerDuringCommit("copy_data = false");
  }

  @Test
  public void testWorkerKilledDuringCommitWithDisableOnError() throws Exception {
    killWorkerDuringCommit("copy_data = false, disable_on_error = true");
  }

  private void killWorkerDuringCommit(String options) throws Exception {
    execOnBoth("CREATE TABLE t (id INT PRIMARY KEY)");
    createAllTablesPubSub(options);
    waitForCatchup();

    int pid = applyWorkerPid(subConn, SUB_NAME);
    List<String> paused = collectPgLogLines("Pausing due to flag " + PAUSE_COMMIT_FLAG);
    setPausedPid(pid);
    try {
      execInTransaction("INSERT INTO t VALUES (1)", "ALTER TABLE t ADD COLUMN a INT",
                        "INSERT INTO t VALUES (2, 20)");
      waitForLogLine(paused, "the worker's commit to pause");
      exec(subConn, "SELECT pg_terminate_backend(" + pid + ")");
      TestUtils.waitFor(() -> applyWorkerPid(subConn, SUB_NAME) != pid,
                        TIMEOUT_MS, POLL_INTERVAL_MS);
    } finally {
      setPausedPid(0);
    }
    waitForCatchup();
    waitForRows("SELECT id, a FROM t", Arrays.asList(row("1", null), row("2", "20")));
    assertEquals("DDLs run", 1, replicatedDdlCount());
    assertEquals("apply errors", 0L, applyErrorCount());
  }

  private void setPausedPid(int pid) throws Exception {
    for (HostAndPort tserver : miniCluster.getTabletServers().keySet()) {
      setServerFlag(tserver, PAUSE_COMMIT_FLAG, String.valueOf(pid));
    }
  }
}
