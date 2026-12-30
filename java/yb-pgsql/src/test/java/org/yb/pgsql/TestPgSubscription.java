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

import static org.yb.AssertionWrappers.assertTrue;

import java.sql.Connection;
import java.sql.Statement;
import java.util.Arrays;

import org.junit.Test;
import org.junit.runner.RunWith;
import org.yb.YBParameterizedTestRunner;

/**
 * End-to-end tests for YugabyteDB logical replication (pg_subscription).
 *
 * Tests the YB-native DML execution path in the apply worker:
 *   - YBCExecuteInsert
 *   - YBCExecuteUpdate (with an empty ModifyTable plan, yb_repl_mt_plan)
 *   - YBCExecuteDelete
 *
 * Index maintenance lives in {@link TestPgSubscriptionSecondaryIndex} and the
 * cases that turn on the shape of the target relation in
 * {@link TestPgSubscriptionApplyChecks}; every test method here recreates the
 * mini-cluster, so one class holding all of them would exceed the per-class
 * fork timeout.
 */
@RunWith(value = YBParameterizedTestRunner.class)
public class TestPgSubscription extends BasePgSubscriptionApplyTest {
  public TestPgSubscription(String replicaIdentity) {
    super(replicaIdentity);
  }

  /**
   * Under REPLICA IDENTITY DEFAULT a DELETE carries only the key columns, and
   * an UPDATE that leaves the key alone comes without an old tuple, so the
   * apply worker binds columns from the changed-column bitmap that
   * apply_handle_update builds.  That bitmap is indexed from the relation's own
   * attribute base; updating the columns of a wide table one at a time catches
   * an off-by-one, which would write a neighbour and leave the intended column
   * stale.
   */
  @Test
  public void testBasicDml() throws Exception {
    createReplicatedTable("t", stmt -> {
      stmt.execute("CREATE TABLE t (id INT PRIMARY KEY, "
                   + "a TEXT, b TEXT, c TEXT, d TEXT NOT NULL)");
    });

    execOnPublisher("INSERT INTO t VALUES (1, 'a0', 'b0', 'c0', 'd0')");
    execOnPublisher("INSERT INTO t VALUES (2, 'a', 'b', 'c', 'd')");
    waitForRows("SELECT * FROM t",
                Arrays.asList(row("1", "a0", "b0", "c0", "d0"), row("2", "a", "b", "c", "d")));

    // One column at a time, then two, then all of them.
    updateRow1("a = 'a1'", "a1", "b0", "c0", "d0");
    updateRow1("c = 'c1'", "a1", "b0", "c1", "d0");
    updateRow1("d = 'd1'", "a1", "b0", "c1", "d1");
    updateRow1("b = 'b2', d = 'd2'", "a1", "b2", "c1", "d2");
    updateRow1("a = 'a3', b = 'b3', c = 'c3', d = 'd3'", "a3", "b3", "c3", "d3");
    // To NULL and back.
    updateRow1("a = NULL", null, "b3", "c3", "d3");
    updateRow1("a = 'a4'", "a4", "b3", "c3", "d3");

    execOnPublisher("DELETE FROM t WHERE id = 1");
    waitForRows("SELECT * FROM t", Arrays.asList(row("2", "a", "b", "c", "d")));

    // Back to back, without waiting for each to be applied.  Row 5 goes through all three.
    execOnPublisher("INSERT INTO t SELECT g, 'a', 'b', 'c', 'd' FROM generate_series(3, 5) g");
    execOnPublisher("UPDATE t SET a = 'A' WHERE id IN (4, 5)");
    execOnPublisher("DELETE FROM t WHERE id = 5");
    waitForRows("SELECT * FROM t",
                Arrays.asList(row("2", "a", "b", "c", "d"), row("3", "a", "b", "c", "d"),
                              row("4", "A", "b", "c", "d")));

    // Many rows in one transaction.
    execOnPublisher("INSERT INTO t SELECT g, 'a', 'b', 'c', 'd' FROM generate_series(101, 600) g");
    waitForRowCount("t", 503);
  }

  /** Updates row 1 of t on the publisher and waits for its a, b, c and d on the subscriber. */
  private void updateRow1(String set, String a, String b, String c, String d) throws Exception {
    execOnPublisher("UPDATE t SET " + set + " WHERE id = 1");
    waitForRows("SELECT * FROM t WHERE id = 1", Arrays.asList(row("1", a, b, c, d)));
  }

  /**
   * Tables without a primary key cannot be addressed by a ybctid derived from
   * the replicated tuple; the apply worker finds the row with a sequential
   * scan (RelationFindReplTupleSeq) and uses the storage ybctid it returns.
   * Under DEFAULT such a table has no replica identity, so the publisher
   * refuses UPDATE and DELETE, as on PG.
   */
  @Test
  public void testTableWithoutPrimaryKey() throws Exception {
    createReplicatedTable("t", stmt -> {
      stmt.execute("CREATE TABLE t (a INT, b TEXT)");
    });

    execOnPublisher(
        "INSERT INTO t VALUES (1, 'x'), (2, 'y'), (3, 'y'), (4, 'w'), (5, 'v')");
    waitForRowCount("t", 5);

    if (replicaIdentity.equals("DEFAULT")) {
      try (Statement stmt = pubConn.createStatement()) {
        runInvalidQuery(stmt, "UPDATE t SET b = 'z' WHERE a = 2",
                        "does not have a replica identity and publishes updates");
        runInvalidQuery(stmt, "DELETE FROM t WHERE a = 1",
                        "does not have a replica identity and publishes deletes");
      }
      return;
    }

    // Several changes in a row, each needing its own lookup: every one restarts
    // the underlying DocDB scan, and a scan that instead resumed where the
    // previous one stopped would fail to find the later targets.  Duplicate
    // values in b keep the match dependent on comparing the whole tuple.
    execOnPublisher("UPDATE t SET b = 'z' WHERE a = 2");
    waitForRows("SELECT a, b FROM t ORDER BY a",
                Arrays.asList(row("1", "x"), row("2", "z"), row("3", "y"),
                              row("4", "w"), row("5", "v")));

    execOnPublisher("UPDATE t SET b = 'V' WHERE a = 5");
    waitForRows("SELECT a, b FROM t ORDER BY a",
                Arrays.asList(row("1", "x"), row("2", "z"), row("3", "y"),
                              row("4", "w"), row("5", "V")));

    execOnPublisher("DELETE FROM t WHERE a = 1");
    execOnPublisher("DELETE FROM t WHERE a = 4");
    waitForRows("SELECT a, b FROM t ORDER BY a",
                Arrays.asList(row("2", "z"), row("3", "y"), row("5", "V")));
  }

  /**
   * Without a primary key, a REPLICA IDENTITY FULL change is located through
   * a usable secondary index when there is one, and a NULL in its column has
   * to be searched as IS NULL.
   */
  @Test
  public void testFullIdentityLookupBySecondaryIndexWithNull() throws Exception {
    createReplicatedTable("t", "FULL", stmt -> {
      stmt.execute("CREATE TABLE t (a INT, b TEXT)");
      stmt.execute("CREATE INDEX t_a ON t (a)");
    });

    execOnPublisher("INSERT INTO t VALUES (NULL, 'x'), (1, 'y')");
    waitForRowCount("t", 2);

    // A sequential scan finds the same rows, since tuples_equal matches NULLs,
    // so the rows alone can't tell the index was used: its idx_scan must move.
    // Keep this session's own reads off the index so only the worker counts.
    exec(subConn, "SET enable_indexscan = off");
    exec(subConn, "SET enable_indexonlyscan = off");
    exec(subConn, "SET enable_bitmapscan = off");
    long scans = indexScans("t_a");

    execOnPublisher("UPDATE t SET b = 'x2' WHERE a IS NULL");
    waitForRows("SELECT a, b FROM t ORDER BY b",
                Arrays.asList(row(null, "x2"), row("1", "y")));
    scans = waitForIndexScansAbove("t_a", scans, "the UPDATE");

    execOnPublisher("DELETE FROM t WHERE a IS NULL");
    waitForRows("SELECT a, b FROM t ORDER BY b", Arrays.asList(row("1", "y")));
    waitForIndexScansAbove("t_a", scans, "the DELETE");
  }

  private long indexScans(String index) throws Exception {
    return Long.parseLong(scalar(subConn, "SELECT idx_scan FROM pg_stat_user_indexes "
                                          + "WHERE indexrelname = '" + index + "'"));
  }

  /**
   * Waits for the apply worker's scans of index to exceed before, and returns
   * the new count.  The worker flushes its stats when it goes idle, about a
   * second after the change.
   */
  private long waitForIndexScansAbove(String index, long before, String change)
      throws Exception {
    long deadline = System.currentTimeMillis() + 30000;
    long after = indexScans(index);
    while (after <= before && System.currentTimeMillis() < deadline) {
      Thread.sleep(POLL_INTERVAL_MS);
      after = indexScans(index);
    }
    assertTrue("the apply worker must look up the row of " + change + " through "
               + index + ": idx_scan stayed at " + before, after > before);
    return after;
  }

  @Test
  public void testCompositeKeyAndDataTypes() throws Exception {
    for (Connection conn : new Connection[] {pubConn, subConn}) {
      exec(conn, "CREATE TABLE t_key (a INT, b INT, val TEXT, PRIMARY KEY (a, b))");
      exec(conn, "CREATE TABLE t_types (id INT PRIMARY KEY, col_bigint BIGINT, col_text TEXT, "
                 + "col_bool BOOLEAN, col_numeric NUMERIC(10,2), col_bytea BYTEA)");
      exec(conn, "ALTER TABLE t_key REPLICA IDENTITY " + replicaIdentity);
      exec(conn, "ALTER TABLE t_types REPLICA IDENTITY " + replicaIdentity);
    }
    createPubSub("t_key", "t_types");

    execOnPublisher("INSERT INTO t_key VALUES (1, 10, 'x'), (1, 20, 'y'), (2, 10, 'z')");
    waitForRowCount("t_key", 3);
    execOnPublisher("UPDATE t_key SET val = 'X' WHERE a = 1 AND b = 10");
    execOnPublisher("DELETE FROM t_key WHERE a = 1 AND b = 20");
    waitForRows("SELECT * FROM t_key", Arrays.asList(row("1", "10", "X"), row("2", "10", "z")));

    String types = "SELECT id, col_bigint, col_text, col_bool, col_numeric, "
                   + "encode(col_bytea, 'hex') FROM t_types";
    execOnPublisher("INSERT INTO t_types VALUES "
                    + "(1, 9999999999, 'hello world', true, 123.45, '\\xDEADBEEF')");
    waitForRows(types, Arrays.asList(
        row("1", "9999999999", "hello world", "t", "123.45", "deadbeef")));
    execOnPublisher("UPDATE t_types SET col_text = 'updated', col_bool = false WHERE id = 1");
    waitForRows(types, Arrays.asList(
        row("1", "9999999999", "updated", "f", "123.45", "deadbeef")));
    execOnPublisher("DELETE FROM t_types WHERE id = 1");
    waitForRowCount("t_types", 0);
  }
}
