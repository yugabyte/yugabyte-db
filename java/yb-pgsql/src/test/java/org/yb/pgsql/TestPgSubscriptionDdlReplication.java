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
import static org.yb.AssertionWrappers.assertNull;
import static org.yb.AssertionWrappers.assertTrue;

import java.util.Arrays;
import java.util.List;

import org.junit.Test;
import org.junit.runner.RunWith;
import org.yb.YBTestRunner;

/**
 * DDL on the publisher is replayed by the apply worker at its position among the row changes, in
 * the same transaction as them.
 */
@RunWith(value = YBTestRunner.class)
public class TestPgSubscriptionDdlReplication extends BasePgSubscriptionDdlReplicationTest {

  /** Rows of both shapes around an ALTER TABLE, in transactions of their own and in its own. */
  @Test
  public void testAlterTableBetweenRows() throws Exception {
    execOnBoth("CREATE TABLE t (id INT PRIMARY KEY, a TEXT)");
    createAllTablesPubSub("copy_data = false");

    execOnPublisher("INSERT INTO t VALUES (1, 'one')");
    execOnPublisher("ALTER TABLE t ADD COLUMN b INT DEFAULT 7");
    execOnPublisher("INSERT INTO t VALUES (2, 'two', 22)");
    execInTransaction("INSERT INTO t VALUES (3, 'three', 33)",
                      "ALTER TABLE t ADD COLUMN c TEXT",
                      "UPDATE t SET c = 'c1' WHERE id = 1",
                      "INSERT INTO t VALUES (4, 'four', 44, 'c4')");
    waitForCatchup();
    waitForRows("SELECT id, a, b, c FROM t",
                Arrays.asList(row("1", "one", "7", "c1"), row("2", "two", "22", null),
                              row("3", "three", "33", null), row("4", "four", "44", "c4")));

    execInTransaction("DELETE FROM t WHERE id = 2",
                      "ALTER TABLE t DROP COLUMN a",
                      "INSERT INTO t VALUES (5, 55, 'c5')");
    waitForCatchup();
    assertFalse("a is dropped", subscriberHasColumn("t", "a"));
    waitForRows("SELECT id, b, c FROM t",
                Arrays.asList(row("1", "7", "c1"), row("3", "33", null), row("4", "44", "c4"),
                              row("5", "55", "c5")));
    assertEquals("DDLs run", 3, replicatedDdlCount());
    assertEquals("apply errors", 0L, applyErrorCount());
  }

  /** Tables, indexes and other objects created and dropped, under the publisher's search_path. */
  @Test
  public void testCreateAndDropObjects() throws Exception {
    createAllTablesPubSub("copy_data = false");

    execOnPublisher("CREATE SCHEMA s");
    execOnPublisher("SET search_path = s");
    execInTransaction("CREATE TYPE mood AS ENUM ('sad', 'happy')",
                      "CREATE TABLE t (id INT PRIMARY KEY, m mood)",
                      "CREATE INDEX ON t (m)",
                      "INSERT INTO t VALUES (1, 'happy')");
    execOnPublisher("INSERT INTO t VALUES (2, 'sad')");
    execOnPublisher("RESET search_path");
    waitForCatchup();
    waitForRows("SELECT id, m FROM s.t", Arrays.asList(row("1", "happy"), row("2", "sad")));
    assertEquals("the index is valid and has the publisher's name", "t",
                 scalar(subConn, "SELECT indisvalid FROM pg_index "
                                 + "WHERE indexrelid = 's.t_m_idx'::regclass"));
    assertEquals("the table is subscribed", "r",
                 scalar(subConn, "SELECT srsubstate FROM pg_subscription_rel "
                                 + "WHERE srrelid = 's.t'::regclass"));

    execOnPublisher("DROP SCHEMA s CASCADE");
    waitForCatchup();
    assertNull("s is dropped", scalar(subConn, "SELECT to_regnamespace('s')"));
    assertEquals("subscribed tables that do not exist", "0",
                 scalar(subConn, "SELECT count(*) FROM pg_subscription_rel WHERE srrelid NOT IN "
                                 + "(SELECT oid FROM pg_class)"));
    assertEquals("apply errors", 0L, applyErrorCount());
  }

  /** TRUNCATE reaches the subscriber through the queue; the publisher has no message for it. */
  @Test
  public void testTruncate() throws Exception {
    execOnBoth("CREATE TABLE t (id INT PRIMARY KEY)");
    createAllTablesPubSub("copy_data = false");

    execOnPublisher("INSERT INTO t VALUES (1)");
    execOnPublisher("TRUNCATE t");
    execInTransaction("INSERT INTO t VALUES (2)", "TRUNCATE t", "INSERT INTO t VALUES (3)");
    execOnPublisher("INSERT INTO t VALUES (4)");
    waitForCatchup();
    waitForRows("SELECT id FROM t", Arrays.asList(row("3"), row("4")));
    assertEquals("apply errors", 0L, applyErrorCount());
  }

  /**
   * A DDL that fails on the subscriber fails its whole transaction.  Once the operator makes the
   * change by hand and records it, that transaction and the ones after it apply.
   */
  @Test
  public void testFailedDdlStopsUntilResumedByHand() throws Exception {
    execOnBoth("CREATE TABLE t (id INT PRIMARY KEY)");
    createAllTablesPubSub("copy_data = false, disable_on_error = true");
    List<String> contexts = collectPgLogLines("replaying replicated DDL");

    // The subscriber already has the column, with another type.
    exec(subConn, "ALTER TABLE t ADD COLUMN a TEXT");
    execOnPublisher("INSERT INTO t VALUES (1)");
    execInTransaction("INSERT INTO t VALUES (2)", "ALTER TABLE t ADD COLUMN a INT",
                      "INSERT INTO t VALUES (3, 30)");
    waitForDisabled();
    waitForRows("SELECT id FROM t", Arrays.asList(row("1")));
    assertEquals("apply errors", 1L, applyErrorCount());
    assertEquals("DDLs run", 0, replicatedDdlCount());
    // The operator needs the key to record the DDL.
    waitForLogLine(contexts, "the DDL");
    String expected = scalar(pubConn,
        "SELECT format('(ddl_end_time %s, query_id %s): ALTER TABLE t ADD COLUMN a INT', "
        + "ddl_end_time, query_id) FROM " + DDL_QUEUE + " ORDER BY ddl_end_time DESC LIMIT 1");
    assertTrue(expected + " in " + contexts, contexts.get(0).contains(expected));

    exec(subConn, "ALTER TABLE t DROP COLUMN a");
    exec(subConn, "ALTER TABLE t ADD COLUMN a INT");
    recordNewestDdlAsDone();
    enableSubscription();
    waitForCatchup();
    waitForRows("SELECT id, a FROM t",
                Arrays.asList(row("1", null), row("2", null), row("3", "30")));
    assertEquals("apply errors", 1L, applyErrorCount());
  }

  /** A DDL is undone with its transaction, and runs again when that is retried. */
  @Test
  public void testDdlRollsBackWithItsTransaction() throws Exception {
    execOnBoth("CREATE TABLE t (id INT PRIMARY KEY)");
    createAllTablesPubSub("copy_data = false, disable_on_error = true");

    exec(subConn, "INSERT INTO t VALUES (1)");
    execInTransaction("ALTER TABLE t ADD COLUMN a INT", "INSERT INTO t VALUES (1, 10)");
    waitForDisabled();
    assertFalse("the column is gone", subscriberHasColumn("t", "a"));
    assertEquals("DDLs run", 0, replicatedDdlCount());

    exec(subConn, "DELETE FROM t");
    enableSubscription();
    waitForCatchup();
    waitForRows("SELECT id, a FROM t", Arrays.asList(row("1", "10")));
    assertEquals("DDLs run", 1, replicatedDdlCount());
  }

  /** With the setting off, the queue is a table like any other. */
  @Test
  public void testSettingOff() throws Exception {
    setReplicateDdl(false);
    execOnBoth("CREATE TABLE t (id INT PRIMARY KEY)");
    createAllTablesPubSub("copy_data = false");

    execOnPublisher("CREATE INDEX t_id_desc ON t (id DESC)");
    waitForCatchup();
    assertNull("no index", scalar(subConn, "SELECT to_regclass('t_id_desc')"));
    assertEquals("DDLs run", 0, replicatedDdlCount());
    assertTrue("the queue row is applied",
               "1".equals(scalar(subConn, "SELECT count(*) FROM " + DDL_QUEUE)));
  }

  /** DDLs from before either setting was turned on are not run later. */
  @Test
  public void testSettingsTurnedOnLater() throws Exception {
    exec(pubConn, "SET yb_xcluster_ddl_replication.capture_for_logical_replication = off");
    setReplicateDdl(false);
    execOnBoth("CREATE TABLE t (id INT PRIMARY KEY)");
    createAllTablesPubSub("copy_data = false");

    // Not captured, so it is up to the user.
    execOnBoth("ALTER TABLE t ADD COLUMN a INT");
    execOnPublisher("INSERT INTO t VALUES (1, 10)");
    waitForCatchup();

    // Captured, but arrives as a row.
    exec(pubConn, "SET yb_xcluster_ddl_replication.capture_for_logical_replication = on");
    exec(subConn, "ALTER TABLE t ADD COLUMN b INT");
    exec(pubConn, "ALTER TABLE t ADD COLUMN b INT");
    execOnPublisher("INSERT INTO t VALUES (2, 20, 200)");
    waitForCatchup();
    assertEquals("DDLs run", 0, replicatedDdlCount());

    disableSubscription();
    setReplicateDdl(true);
    execInTransaction("ALTER TABLE t ADD COLUMN c INT", "INSERT INTO t VALUES (3, 30, 300, 3000)");
    enableSubscription();
    waitForCatchup();
    waitForRows("SELECT id, a, b, c FROM t",
                Arrays.asList(row("1", "10", null, null), row("2", "20", "200", null),
                              row("3", "30", "300", "3000")));
    assertEquals("DDLs run", 1, replicatedDdlCount());
  }
}
