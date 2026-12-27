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
import java.sql.SQLException;
import java.util.Arrays;
import java.util.List;

import org.junit.Test;
import org.junit.runner.RunWith;
import org.yb.YBTestRunner;
import org.yb.client.TestUtils;

/** Replayed DDL under other subscription options and with more than two databases. */
@RunWith(value = YBTestRunner.class)
public class TestPgSubscriptionDdlReplicationSetups extends BasePgSubscriptionDdlReplicationTest {
  private static final String THIRD_DB = "sub_db2";
  private static final String OTHER_SUB = "other_sub";

  private void checkOptions(String withOptions) throws Exception {
    execOnBoth("CREATE TABLE t (id INT PRIMARY KEY)");
    createAllTablesPubSub("copy_data = false, " + withOptions);
    execInTransaction("INSERT INTO t VALUES (1)", "ALTER TABLE t ADD COLUMN a INT",
                      "INSERT INTO t VALUES (2, 20)");
    execOnPublisher("CREATE TYPE mood AS ENUM ('ok', 'bad')");
    execOnPublisher("CREATE TABLE n (id INT PRIMARY KEY, m mood)");
    execOnPublisher("INSERT INTO n VALUES (1, 'bad')");
    waitForCatchup();
    waitForRows("SELECT id, a FROM t", Arrays.asList(row("1", null), row("2", "20")));
    waitForRows("SELECT id, m FROM n", Arrays.asList(row("1", "bad")));
    assertEquals("DDLs run", 3, replicatedDdlCount());
  }

  @Test
  public void testBinary() throws Exception {
    checkOptions("binary = true");
  }

  @Test
  public void testRunAsOwner() throws Exception {
    checkOptions("run_as_owner = true");
  }

  @Test
  public void testStreamingOn() throws Exception {
    checkOptions("streaming = on");
  }

  /** The queue is a table of the extension, so the subscriber needs that before it subscribes. */
  @Test
  public void testExtensionMissingOnSubscriber() throws Exception {
    exec(subConn, "DROP EXTENSION yb_xcluster_ddl_replication");
    exec(pubConn, "CREATE PUBLICATION " + PUB_NAME + " FOR ALL TABLES");
    try {
      exec(subConn, createSubscriptionSql(SUB_NAME, PUB_NAME, "copy_data = false"));
      fail("CREATE SUBSCRIPTION succeeded without the extension");
    } catch (SQLException e) {
      assertTrue(e.getMessage(), e.getMessage().contains("yb_xcluster_ddl_replication"));
      assertTrue(e.getMessage(), e.getMessage().contains("does not exist"));
    }
  }

  /** The first subscriber publishes the queue rows it applies, so the second replays them too. */
  @Test
  public void testChain() throws Exception {
    execOnBoth("CREATE TABLE t (id INT PRIMARY KEY)");
    exec(subConn, "CREATE DATABASE " + THIRD_DB);
    try (Connection setup = getConnectionBuilder().withDatabase(THIRD_DB).connect()) {
      exec(setup, "CREATE EXTENSION yb_xcluster_ddl_replication");
      exec(setup, "ALTER DATABASE " + THIRD_DB + " SET yb_subscription_replicate_ddl = on");
      exec(setup, "CREATE TABLE marker (id INT PRIMARY KEY)");
      exec(setup, "CREATE TABLE t (id INT PRIMARY KEY)");
    }
    exec(subConn, "CREATE PUBLICATION " + PUB_NAME + " FOR ALL TABLES");
    createAllTablesPubSub("copy_data = false");
    try (Connection third = getConnectionBuilder().withDatabase(THIRD_DB).connect()) {
      exec(third, createSubscriptionSql(OTHER_SUB, PUB_NAME, "copy_data = false")
                      .replace("dbname=" + PUB_DB, "dbname=" + SUB_DB));
      try {
        execInTransaction("INSERT INTO t VALUES (1)", "ALTER TABLE t ADD COLUMN a INT",
                          "INSERT INTO t VALUES (2, 20)");
        execOnPublisher("CREATE TABLE n (id INT PRIMARY KEY)");
        execOnPublisher("INSERT INTO n VALUES (1)");
        waitForCatchup();
        TestUtils.waitFor(() -> "1".equals(scalar(third, "SELECT count(*) FROM marker")),
                          TIMEOUT_MS, POLL_INTERVAL_MS);
        String rows = "SELECT id, a FROM t";
        assertEquals("rows of t", fetchRows(pubConn, rows), fetchRows(third, rows));
        assertEquals("rows of n", "1", scalar(third, "SELECT count(*) FROM n"));
        assertEquals("DDLs run on the second subscriber", "2",
                     scalar(third, "SELECT count(*) FROM " + REPLICATED_DDLS));
        assertEquals("DDLs run on the first subscriber", 2, replicatedDdlCount());
      } finally {
        dropOtherSubscription(third);
      }
    }
  }

  private void dropOtherSubscription(Connection connection) throws Exception {
    exec(connection, "ALTER SUBSCRIPTION " + OTHER_SUB + " DISABLE");
    exec(connection, "DROP SUBSCRIPTION " + OTHER_SUB);
  }

  /**
   * Two subscriptions of one database that both follow the queue: the one that comes second to a
   * DDL finds its queue row there and must stop, not run the DDL again or go on without it.
   */
  @Test
  public void testTwoSubscriptionsOfOneDatabase() throws Exception {
    execOnBoth("CREATE TABLE t (id INT PRIMARY KEY)");
    exec(pubConn, "CREATE PUBLICATION other_pub FOR TABLE " + DDL_QUEUE);
    createAllTablesPubSub("copy_data = false");
    List<String> lines = collectPgLogLines("ddl_queue_pkey");
    exec(subConn, createSubscriptionSql(OTHER_SUB, "other_pub",
                                        "copy_data = false, disable_on_error = true"));
    try {
      waitForSubscriberValue("SELECT count(*) FROM pg_stat_subscription WHERE pid IS NOT NULL",
                             "2");
      disableSubscription();
      execOnPublisher("ALTER TABLE t ADD COLUMN a INT");
      waitForSubscriberValue("SELECT count(*) FROM " + REPLICATED_DDLS, "1");
      enableSubscription();
      waitForLogLine(lines, "the second subscription to stop at the queue row");
      assertEquals("DDLs run", 1, replicatedDdlCount());
    } finally {
      dropOtherSubscription(subConn);
    }
  }

  /** Tables change while the subscription copies them. */
  @Test
  public void testDdlWhileTablesCopy() throws Exception {
    runDdlWhileTablesCopy();
  }

  @Test
  public void testDdlWhileTablesCopyOnFastPath() throws Exception {
    exec(subConn, "ALTER DATABASE " + SUB_DB + " SET yb_tablesync_fast_path = on");
    runDdlWhileTablesCopy();
  }

  private void runDdlWhileTablesCopy() throws Exception {
    final String[] ddls = {
        "ALTER TABLE %s ADD COLUMN c INT DEFAULT 7",
        "ALTER TABLE %s DROP COLUMN a",
        "ALTER TABLE %s RENAME COLUMN a TO z",
        "TRUNCATE %s",
        "DROP TABLE %s",
        "CREATE INDEX ON %s (a)"};
    for (int i = 0; i < ddls.length; i++) {
      execOnBoth("CREATE TABLE t" + i + " (id INT PRIMARY KEY, a INT, b TEXT)");
      execOnPublisher("INSERT INTO t" + i
                      + " SELECT g, g, repeat('x', 200) FROM generate_series(1, 20000) g");
    }
    exec(pubConn, "CREATE PUBLICATION " + PUB_NAME + " FOR ALL TABLES");
    exec(subConn, createSubscriptionSql(SUB_NAME, PUB_NAME, "copy_data = true"));
    for (int i = 0; i < ddls.length; i++) {
      String table = "t" + i;
      execInTransaction("INSERT INTO " + table + " (id, b) VALUES (-1, 'before')",
                        String.format(ddls[i], table));
      if (!ddls[i].startsWith("DROP TABLE")) {
        execOnPublisher("INSERT INTO " + table + " (id, b) VALUES (-2, 'after')");
        execOnPublisher("UPDATE " + table + " SET b = 'changed' WHERE id = 5");
      }
    }
    waitForSubscriberValue("SELECT count(*) FROM pg_subscription_rel WHERE srsubstate <> 'r'", "0");
    waitForCatchup();
    for (int i = 0; i < ddls.length; i++) {
      if (ddls[i].startsWith("DROP TABLE")) {
        waitForSubscriberValue("SELECT to_regclass('t" + i + "') IS NULL", "t");
        continue;
      }
      String rows = "SELECT x::text FROM t" + i + " x ORDER BY id";
      assertEquals("rows after " + ddls[i], fetchRows(pubConn, rows), fetchRows(subConn, rows));
    }
    assertEquals("DDLs run", ddls.length, replicatedDdlCount());
  }
}
