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
import java.sql.SQLException;
import java.util.Arrays;
import java.util.List;

import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.yb.YBTestRunner;
import org.yb.client.TestUtils;

/** yb_subscription_online_index_builds: a replicated CREATE INDEX that is built online. */
@RunWith(value = YBTestRunner.class)
public class TestPgSubscriptionDdlOnlineIndex extends BasePgSubscriptionDdlReplicationTest {
  private static final String BUILD_LOG = "builds the index of a replicated DDL online";

  private static final String OTHER_DB = "other_pub_db";
  private static final String OTHER_SUB = "other_sub";

  /** The index of a build that has not been renamed yet. */
  private static final String UNNAMED =
      " FROM pg_index WHERE indexrelid::regclass::text LIKE 'yb_ddl_index_%'";

  /** As documented, to find what a build left that no subscription will finish. */
  private static final String FIND_LEFTOVERS =
      "SELECT indexrelid::regclass, indisvalid FROM pg_index"
      + " WHERE indexrelid::regclass::text LIKE '%yb\\_ddl\\_index\\_%'";

  private static final String FINISH_LSN = "finished at ([0-9A-F]+/[0-9A-F]+)";

  private List<String> builds;

  @Before
  public void initTable() throws Exception {
    exec(subConn, "ALTER DATABASE " + SUB_DB + " SET yb_subscription_online_index_builds = on");
    execOnBoth("CREATE TABLE t (id INT PRIMARY KEY, v INT)");
    builds = watchLogsFor(BUILD_LOG);
  }

  /** How long a build waits, twice, before it goes on.  Takes effect when the worker starts. */
  private void setBuildDelay(int ms) throws Exception {
    exec(subConn, "ALTER DATABASE " + SUB_DB + " SET yb_index_state_flags_update_delay = " + ms);
  }

  private String indexOid(String name) throws Exception {
    return scalar(subConn, "SELECT to_regclass('" + name + "')::oid");
  }

  private void waitForBuildStarted() throws Exception {
    waitForSubscriberValue("SELECT count(*)" + UNNAMED, "1");
  }

  private void killWorker() throws Exception {
    int pid = applyWorkerPid(subConn, SUB_NAME);
    exec(subConn, "SELECT pg_terminate_backend(" + pid + ")");
    TestUtils.waitFor(() -> applyWorkerPid(subConn, SUB_NAME) != pid,
                      TIMEOUT_MS, POLL_INTERVAL_MS);
  }

  /** The same valid indexes on both sides, nothing left of a build, and the number of builds. */
  private void checkIndexes(int expectedBuilds) throws Exception {
    waitForCatchup();
    String indexes = "SELECT pg_get_indexdef(indexrelid), indisvalid,"
        + " (SELECT relowner::regrole FROM pg_class WHERE oid = indexrelid)"
        + " FROM pg_index JOIN pg_class c ON c.oid = indrelid"
        + " WHERE relnamespace = 'public'::regnamespace ORDER BY 1";
    assertEquals("indexes", fetchRows(pubConn, indexes), fetchRows(subConn, indexes));
    assertEquals("unnamed indexes", "0", scalar(subConn, "SELECT count(*)" + UNNAMED));
    assertEquals("online builds: " + builds, expectedBuilds, builds.size());
  }

  /** Rows as the index has them. */
  private void checkIndexedRows(String expected) throws Exception {
    assertEquals("rows in the index", expected,
                 scalar(subConn, "/*+ IndexScan(t) */ SELECT count(*) FROM t WHERE v > 0"));
  }

  /**
   * Any online build can fail a write when the index changes state.  Writes then keep failing until
   * the master has finished the change, so an immediate retry does not help.
   */
  private void writeLocally(String sql) throws Exception {
    long deadline = System.currentTimeMillis() + 10000;
    while (true) {
      try {
        exec(subConn, sql);
        return;
      } catch (SQLException e) {
        if (System.currentTimeMillis() > deadline
            || !e.getMessage().contains("schema version mismatch")) {
          throw e;
        }
      }
      Thread.sleep(100);
    }
  }

  @Test
  public void testLocalWritersAreNotBlocked() throws Exception {
    setBuildDelay(5000);
    createAllTablesPubSub("copy_data = false");
    execOnPublisher("INSERT INTO t SELECT i, i FROM generate_series(1, 100) i");
    // The publisher chooses the name.
    execOnPublisher("CREATE INDEX ON t (v)");
    execOnPublisher("INSERT INTO t VALUES (101, 101)");
    waitForBuildStarted();
    exec(subConn, "SET lock_timeout = '1s'");
    for (int i = 1; "1".equals(scalar(subConn, "SELECT count(*)" + UNNAMED)); i++) {
      writeLocally("INSERT INTO t VALUES (" + (1000 + i) + ", -1)");
      writeLocally("UPDATE t SET v = v WHERE id = " + i);
    }
    exec(subConn, "RESET lock_timeout");
    assertTrue("no local row was written during the build",
               Integer.parseInt(scalar(subConn, "SELECT count(*) FROM t WHERE v = -1")) > 1);
    checkIndexes(1);
    checkIndexedRows("101");
    assertEquals("apply errors", 0L, applyErrorCount());
  }

  /** A local transaction that is open while the finished index gets its name can go on. */
  @Test
  public void testLocalTransactionAcrossTheRename() throws Exception {
    setBuildDelay(3000);
    createAllTablesPubSub("copy_data = false");
    execOnPublisher("CREATE INDEX i ON t (v)");
    waitForBuildStarted();
    try (Connection gate = getConnectionBuilder().withDatabase(SUB_DB).connect();
         Connection local = getConnectionBuilder().withDatabase(SUB_DB).connect()) {
      gate.setAutoCommit(false);
      exec(gate, "LOCK TABLE " + REPLICATED_DDLS + " IN ACCESS EXCLUSIVE MODE");
      waitForSubscriberValue("SELECT count(*)" + UNNAMED + " AND indisvalid", "1");
      local.setAutoCommit(false);
      exec(local, "INSERT INTO t VALUES (1, 1)");
      gate.rollback();
      waitForSubscriberValue("SELECT count(*) FROM pg_class WHERE relname = 'i'", "1");
      exec(local, "INSERT INTO t VALUES (2, 2)");
      local.commit();
    }
    checkIndexes(1);
    checkIndexedRows("2");
  }

  @Test
  public void testKindsOfIndexes() throws Exception {
    exec(connection, "CREATE ROLE index_role");
    execOnBoth("CREATE TABLE p (id INT PRIMARY KEY, v INT) PARTITION BY RANGE (id)");
    execOnBoth("CREATE TABLE p1 PARTITION OF p FOR VALUES FROM (0) TO (100)");
    execOnBoth("CREATE MATERIALIZED VIEW mv AS SELECT * FROM t");
    execOnBoth("CREATE TABLE owned (id INT PRIMARY KEY, v INT)");
    execOnBoth("GRANT CREATE ON SCHEMA public TO index_role");
    execOnBoth("ALTER TABLE owned OWNER TO index_role");
    createAllTablesPubSub("copy_data = false");

    execOnPublisher("CREATE UNIQUE INDEX u ON t (v)");
    execOnPublisher("CREATE INDEX CONCURRENTLY c ON t (v DESC)");
    execOnPublisher("CREATE INDEX IF NOT EXISTS \"Expr\" ON t ((v + 1)) INCLUDE (id) WHERE v > 5");
    execOnPublisher("CREATE INDEX m ON mv (v)");
    exec(pubConn, "SET ROLE index_role");
    execOnPublisher("CREATE INDEX o ON owned (v)");
    exec(pubConn, "RESET ROLE");
    checkIndexes(5);
    // An index on a partitioned table is never built online.
    execOnPublisher("CREATE INDEX parts ON p (v)");
    checkIndexes(5);
  }

  @Test
  public void testBatchedBacklog() throws Exception {
    createAllTablesPubSub("copy_data = false");
    waitForCatchup();
    disableSubscription();
    for (int i = 1; i <= 50; i++) {
      execOnPublisher("INSERT INTO t VALUES (" + i + ", " + i + ")");
    }
    execOnPublisher("CREATE UNIQUE INDEX i ON t (v)");
    for (int i = 51; i <= 100; i++) {
      execOnPublisher("INSERT INTO t VALUES (" + i + ", " + i + ")");
    }
    enableSubscription();
    checkIndexes(1);
    checkIndexedRows("100");
  }

  /** Only an index that starts its publisher transaction is built online. */
  @Test
  public void testNotAloneInItsTransaction() throws Exception {
    createAllTablesPubSub("copy_data = false");
    execInTransaction("INSERT INTO t VALUES (1, 1)", "CREATE INDEX a ON t (v)");
    checkIndexes(0);
    execInTransaction("CREATE TABLE n (id INT PRIMARY KEY, v INT)", "CREATE INDEX b ON n (v)",
                      "INSERT INTO n VALUES (1, 1)");
    checkIndexes(0);
    execInTransaction("CREATE INDEX c ON t (v DESC)", "INSERT INTO t VALUES (2, 2)",
                      "CREATE INDEX d ON t (v, id)", "INSERT INTO t VALUES (3, 3)");
    checkIndexes(1);
    checkIndexedRows("3");
    assertEquals("DDLs run", 5, replicatedDdlCount());
  }

  @Test
  public void testOffByDefault() throws Exception {
    exec(subConn, "ALTER DATABASE " + SUB_DB + " RESET yb_subscription_online_index_builds");
    createAllTablesPubSub("copy_data = false");
    execOnPublisher("CREATE INDEX a ON t (v)");
    execOnPublisher("CREATE INDEX CONCURRENTLY b ON t (v DESC)");
    checkIndexes(0);
  }

  /** The index is there, invalid: it is dropped and built again. */
  @Test
  public void testWorkerKilledDuringBuild() throws Exception {
    setBuildDelay(10000);
    createAllTablesPubSub("copy_data = false");
    execOnPublisher("INSERT INTO t SELECT i, i FROM generate_series(1, 100) i");
    execOnPublisher("CREATE UNIQUE INDEX i ON t (v)");
    waitForBuildStarted();
    String interrupted = scalar(subConn, "SELECT indexrelid" + UNNAMED);
    setBuildDelay(0);
    killWorker();
    checkIndexes(2);
    assertTrue("the interrupted build was kept", !interrupted.equals(indexOid("i")));
    checkIndexedRows("100");
  }

  /** The build was interrupted, and the setting is off when the worker is back. */
  @Test
  public void testTurnedOffAfterInterruptedBuild() throws Exception {
    setBuildDelay(10000);
    createAllTablesPubSub("copy_data = false");
    execOnPublisher("CREATE INDEX i ON t (v)");
    waitForBuildStarted();
    setBuildDelay(0);
    exec(subConn, "ALTER DATABASE " + SUB_DB + " RESET yb_subscription_online_index_builds");
    killWorker();
    checkIndexes(1);
  }

  /** The index is there, valid, but its entry is not recorded: it only gets its name. */
  @Test
  public void testWorkerKilledBetweenBuildAndRecord() throws Exception {
    setBuildDelay(3000);
    createAllTablesPubSub("copy_data = false");
    execOnPublisher("INSERT INTO t SELECT i, i FROM generate_series(1, 100) i");
    execOnPublisher("CREATE UNIQUE INDEX i ON t (v)");
    waitForBuildStarted();
    String built = scalar(subConn, "SELECT indexrelid" + UNNAMED);
    try (Connection local = getConnectionBuilder().withDatabase(SUB_DB).connect()) {
      local.setAutoCommit(false);
      exec(local, "LOCK TABLE " + REPLICATED_DDLS + " IN ACCESS EXCLUSIVE MODE");
      waitForSubscriberValue("SELECT count(*)" + UNNAMED + " AND indisvalid", "1");
      killWorker();
      assertEquals("DDLs run", 0, replicatedDdlCountIn(local));
      local.rollback();
    }
    checkIndexes(1);
    assertEquals("the index", built, indexOid("i"));
    checkIndexedRows("100");
  }

  /** Read by the session that has the table locked. */
  private int replicatedDdlCountIn(Connection conn) throws Exception {
    return Integer.parseInt(scalar(conn, "SELECT count(*) FROM " + REPLICATED_DDLS));
  }

  /** Rows only the subscriber has break a unique index that the publisher has. */
  @Test
  public void testUniqueViolationByLocalRows() throws Exception {
    createAllTablesPubSub("copy_data = false, disable_on_error = true");
    execOnPublisher("INSERT INTO t VALUES (1, 1), (2, 2)");
    waitForCatchup();
    exec(subConn, "INSERT INTO t VALUES (100, 1)");
    List<String> errors = watchLogsFor("duplicate key value violates unique constraint");

    execOnPublisher("CREATE UNIQUE INDEX i ON t (v)");
    execOnPublisher("INSERT INTO t VALUES (3, 3)");
    waitForDisabled();
    waitForLogLine(errors, "the build to fail");
    assertEquals("DDLs run", 0, replicatedDdlCount());
    assertEquals("rows after the DDL", "0", scalar(subConn, "SELECT count(*) FROM t WHERE id = 3"));
    exec(subConn, "DELETE FROM t WHERE id = 100");
    enableSubscription();
    checkIndexes(2);
    checkIndexedRows("3");

    // The operator builds the next one by hand, which leaves the failed build to clean up.
    execOnPublisher("DROP INDEX i");
    waitForCatchup();
    exec(subConn, "INSERT INTO t VALUES (101, 1)");
    execOnPublisher("CREATE UNIQUE INDEX j ON t (v DESC)");
    waitForDisabled();
    assertEquals("unnamed indexes", "1", scalar(subConn, "SELECT count(*)" + UNNAMED));
    exec(subConn, "DELETE FROM t WHERE id = 101");
    exec(subConn, "CREATE UNIQUE INDEX j ON t (v DESC)");
    String byHand = indexOid("j");
    recordNewestDdlAsDone();
    enableSubscription();
    checkIndexes(3);
    assertEquals("the operator's index", byHand, indexOid("j"));
  }

  /** Drops the one invalid index of an abandoned build, as documented. */
  private void dropLeftoverByHand() throws Exception {
    List<List<String>> leftovers = fetchRows(subConn, FIND_LEFTOVERS);
    assertEquals("leftovers: " + leftovers, 1, leftovers.size());
    assertEquals("valid", "f", leftovers.get(0).get(1));
    exec(subConn, "DROP INDEX " + leftovers.get(0).get(0));
    assertEquals("leftovers", 0, fetchRows(subConn, FIND_LEFTOVERS).size());
    // Nothing is left that maintains or checks the index.
    exec(subConn, "INSERT INTO t VALUES (201, 7), (202, 7)");
    exec(subConn, "UPDATE t SET v = 8 WHERE id IN (201, 202)");
    exec(subConn, "DELETE FROM t WHERE id IN (201, 202)");
  }

  @Test
  public void testLeftoverAfterSkip() throws Exception {
    createAllTablesPubSub("copy_data = false, disable_on_error = true");
    execOnPublisher("INSERT INTO t VALUES (1, 1)");
    waitForCatchup();
    exec(subConn, "INSERT INTO t VALUES (100, 1)");
    List<String> lines = watchLogsFor(FINISH_LSN);
    execOnPublisher("CREATE UNIQUE INDEX i ON t (v)");
    waitForDisabled();
    waitForLogLine(lines, "the position of the failed transaction");
    String lsn = lines.get(lines.size() - 1);
    exec(subConn, "ALTER SUBSCRIPTION " + SUB_NAME + " SKIP (lsn = '" + lsn + "')");
    enableSubscription();
    waitForCatchup();
    assertEquals("DDLs run", 0, replicatedDdlCount());

    dropLeftoverByHand();
    exec(subConn, "DELETE FROM t WHERE id = 100");
    execOnPublisher("DROP INDEX i");
    execOnPublisher("CREATE UNIQUE INDEX i ON t (v)");
    execOnPublisher("INSERT INTO t VALUES (2, 2)");
    checkIndexes(2);
    checkIndexedRows("2");
  }

  @Test
  public void testLeftoverAfterDropSubscription() throws Exception {
    setBuildDelay(10000);
    createAllTablesPubSub("copy_data = false");
    execOnPublisher("INSERT INTO t VALUES (1, 1)");
    execOnPublisher("CREATE UNIQUE INDEX i ON t (v)");
    waitForBuildStarted();
    exec(subConn, "ALTER SUBSCRIPTION " + SUB_NAME + " DISABLE");
    exec(subConn, "DROP SUBSCRIPTION " + SUB_NAME);
    setBuildDelay(0);

    dropLeftoverByHand();
    execOnPublisher("DROP INDEX i");
    exec(subConn, createSubscriptionSql(SUB_NAME, PUB_NAME, "copy_data = false"));
    waitForTablesReady(Integer.parseInt(scalar(pubConn,
        "SELECT count(*) FROM pg_publication_tables WHERE pubname = '" + PUB_NAME + "'")));
    execOnPublisher("CREATE UNIQUE INDEX i ON t (v)");
    execOnPublisher("INSERT INTO t VALUES (2, 2)");
    checkIndexes(2);
    checkIndexedRows("2");
  }

  /** An index of the subscriber's own that has the name is never touched. */
  @Test
  public void testNameHeldByLocalIndex() throws Exception {
    execOnBoth("CREATE TABLE other (id INT PRIMARY KEY, v INT)");
    setBuildDelay(5000);
    createAllTablesPubSub("copy_data = false");
    List<String> errors = watchLogsFor("already exists");

    // From before the build, which then does not start.
    exec(subConn, "CREATE INDEX i ON t (id DESC)");
    String local = indexOid("i");
    execOnPublisher("CREATE INDEX i ON t (v)");
    waitForLogLine(errors, "relation \"i\" to be refused");
    TestUtils.waitFor(() -> errors.size() > 1, TIMEOUT_MS, POLL_INTERVAL_MS);
    assertEquals("the local index", local, indexOid("i"));
    assertEquals("online builds: " + builds, 0, builds.size());
    exec(subConn, "DROP INDEX i");
    checkIndexes(1);

    // Created during the build, which is then kept until the name is free.
    int before = errors.size();
    execOnPublisher("CREATE INDEX j ON t (v DESC)");
    waitForBuildStarted();
    String built = scalar(subConn, "SELECT indexrelid" + UNNAMED);
    exec(subConn, "CREATE INDEX j ON other (v)");
    local = indexOid("j");
    TestUtils.waitFor(() -> errors.size() > before + 1, TIMEOUT_MS, POLL_INTERVAL_MS);
    assertEquals("the local index", local, indexOid("j"));
    exec(subConn, "DROP INDEX j");
    checkIndexes(2);
    assertEquals("the index", built, indexOid("j"));
  }

  private void dropOtherSubscription() throws Exception {
    exec(subConn, "ALTER SUBSCRIPTION " + OTHER_SUB + " DISABLE");
    exec(subConn, "DROP SUBSCRIPTION " + OTHER_SUB);
  }

  /** Subscriptions to two publishers build indexes at the same time, also on the same table. */
  @Test
  public void testTwoPublishersAtTheSameTime() throws Exception {
    setBuildDelay(5000);
    exec(subConn, "CREATE TABLE only_other (id INT PRIMARY KEY, v INT)");
    exec(subConn, "CREATE DATABASE " + OTHER_DB);
    try (Connection setup = getConnectionBuilder().withDatabase(OTHER_DB).connect()) {
      exec(setup, "CREATE EXTENSION yb_xcluster_ddl_replication");
      exec(setup, "ALTER DATABASE " + OTHER_DB
                  + " SET yb_xcluster_ddl_replication.capture_for_logical_replication = on");
      exec(setup, "CREATE TABLE only_other (id INT PRIMARY KEY, v INT)");
      exec(setup, "CREATE TABLE t (id INT PRIMARY KEY, v INT)");
      exec(setup, "CREATE PUBLICATION " + PUB_NAME + " FOR ALL TABLES");
    }
    createAllTablesPubSub("copy_data = false");
    exec(subConn, createSubscriptionSql(OTHER_SUB, PUB_NAME, "copy_data = false")
                      .replace("dbname=" + PUB_DB, "dbname=" + OTHER_DB));
    try (Connection other = getConnectionBuilder().withDatabase(OTHER_DB).connect()) {
      waitForSubscriberValue("SELECT count(*) FROM pg_stat_subscription WHERE pid IS NOT NULL",
                             "2");
      execOnPublisher("INSERT INTO t VALUES (1, 1)");
      exec(other, "INSERT INTO t VALUES (2, 2)");
      exec(other, "INSERT INTO only_other VALUES (1, 1)");
      int ddls = 0;
      for (String table : Arrays.asList("only_other", "t")) {
        execOnPublisher("CREATE INDEX ON t (v" + (ddls == 0 ? "" : ", id") + ")");
        exec(other, "CREATE INDEX of_" + table + " ON " + table + " (v DESC)");
        if (ddls == 0) {
          // Builds on the same table take turns.
          waitForSubscriberValue("SELECT count(*)" + UNNAMED, "2");
        }
        ddls += 2;
        waitForSubscriberValue("SELECT count(*) FROM " + REPLICATED_DDLS, "" + ddls);
      }
      waitForSubscriberValue(
          "SELECT string_agg(indexrelid::regclass::text, ',' ORDER BY indexrelid::regclass::text)"
          + " FROM pg_index WHERE NOT indisprimary AND indisvalid"
          + " AND indrelid IN ('t'::regclass, 'only_other'::regclass)",
          "of_only_other,of_t,t_v_id_idx,t_v_idx");
      assertEquals("unnamed indexes", "0", scalar(subConn, "SELECT count(*)" + UNNAMED));
      checkIndexedRows("2");
    } finally {
      dropOtherSubscription();
    }
  }

  /**
   * Two subscriptions that follow the same queue build the index of the same entry.  The first to
   * finish replays the entry; the other then stops at the queue row, as it does for any DDL, and
   * neither touches the index of the other.
   */
  @Test
  public void testSameEntryInTwoSubscriptions() throws Exception {
    setBuildDelay(5000);
    exec(pubConn, "CREATE PUBLICATION other_pub FOR TABLE " + DDL_QUEUE);
    createAllTablesPubSub("copy_data = false, disable_on_error = true");
    exec(subConn, createSubscriptionSql(OTHER_SUB, "other_pub",
                                        "copy_data = false, disable_on_error = true"));
    try {
      waitForSubscriberValue("SELECT count(*) FROM pg_stat_subscription WHERE pid IS NOT NULL",
                             "2");
      List<String> stops = watchLogsFor("ddl_queue_pkey");
      execOnPublisher("INSERT INTO t VALUES (1, 1)");
      execOnPublisher("CREATE UNIQUE INDEX i ON t (v)");
      TestUtils.waitFor(() -> builds.size() == 2, TIMEOUT_MS, POLL_INTERVAL_MS);
      waitForBuildStarted();
      String first = scalar(subConn, "SELECT indexrelid" + UNNAMED);
      waitForLogLine(stops, "the slower subscription to stop at the queue row");
      waitForSubscriberValue("SELECT count(*) FROM pg_subscription WHERE subenabled", "1");
      assertEquals("DDLs run", 1, replicatedDdlCount());
      assertEquals("the index of the faster one", first, indexOid("i"));
      assertEquals("online builds: " + builds, 2, builds.size());
      // The slower one's index is left to drop by hand.
      assertEquals("unnamed indexes", "1", scalar(subConn, "SELECT count(*)" + UNNAMED));
      assertEquals("the slower one's index", "1", scalar(subConn,
          "SELECT count(*) FROM pg_index, pg_subscription WHERE indisvalid AND NOT subenabled"
          + " AND indexrelid::regclass::text LIKE 'yb_ddl_index_' || pg_subscription.oid || '_%'"));
    } finally {
      dropOtherSubscription();
    }
  }

  /** The worker is not connected during the build, so nothing times out or disables it. */
  @Test
  public void testBuildLongerThanWalSenderTimeout() throws Exception {
    exec(pubConn, "ALTER DATABASE " + PUB_DB + " SET wal_sender_timeout = '3s'");
    setBuildDelay(8000);
    createAllTablesPubSub("copy_data = false, disable_on_error = true");
    execOnPublisher("INSERT INTO t VALUES (1, 1)");
    execOnPublisher("CREATE INDEX i ON t (v)");
    execOnPublisher("INSERT INTO t VALUES (2, 2)");
    waitForBuildStarted();
    long start = System.currentTimeMillis();
    waitForSubscriberValue("SELECT count(*)" + UNNAMED, "0");
    long buildMs = System.currentTimeMillis() - start;
    assertTrue("the build took only " + buildMs + " ms", buildMs > 6000);
    checkIndexes(1);
    assertEquals("apply errors", 0L, applyErrorCount());
    waitForRows("SELECT id, v FROM t", Arrays.asList(row("1", "1"), row("2", "2")));
    assertEquals("DDLs run", 1, replicatedDdlCount());
  }
}
