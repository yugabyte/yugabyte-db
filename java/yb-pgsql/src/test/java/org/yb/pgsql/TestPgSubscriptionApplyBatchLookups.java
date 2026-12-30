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
import java.util.Arrays;
import java.util.Collections;
import java.util.List;

import org.junit.Test;
import org.junit.runner.RunWith;
import org.yb.YBTestRunner;

/**
 * The batched row lookups of buffered transactions (yb_apply_prefetch.c).  The tables have
 * secondary indexes, so a stale cached row would leave a wrong index entry behind.
 */
@RunWith(value = YBTestRunner.class)
public class TestPgSubscriptionApplyBatchLookups extends BasePgSubscriptionApplyBatchTest {

  /**
   * A backlog of UPDATEs that hit the same rows across transactions, including a key change, a
   * key deleted and taken again, and DELETEs of rows the subscriber never had.  Afterwards the
   * subscriber holds the publisher's rows, and its indexes agree with them.
   */
  @Test
  public void testLookupsWithSecondaryIndexes() throws Exception {
    for (Connection conn : new Connection[] {pubConn, subConn}) {
      exec(conn, "CREATE TABLE t (id INT PRIMARY KEY, a INT, b TEXT, c INT)");
      exec(conn, "CREATE INDEX t_a ON t (a ASC)");
      exec(conn, "CREATE UNIQUE INDEX t_b ON t (b ASC)");
      exec(conn, "ALTER TABLE t REPLICA IDENTITY DEFAULT");
    }
    // Rows only the publisher has: their DELETEs miss on the subscriber.
    exec(pubConn, "INSERT INTO t SELECT g, g, 'b' || g, 0 FROM generate_series(1001, 1010) g");
    createPubSub("t");
    execOnPublisher("INSERT INTO t SELECT g, g % 20, 'b' || g, 0 FROM generate_series(1, 200) g");
    waitForRowCount("t", 200);

    disableSubscription();
    for (int round = 0; round < 5; round++) {
      execOnPublisher("UPDATE t SET a = a + 1, c = c + 1 WHERE id <= 200 AND id % 5 = " + round);
      for (int i = 0; i < 10; i++) {
        execOnPublisher("UPDATE t SET c = c + 1 WHERE id = " + (i % 3 + 1));
      }
    }
    execOnPublisher("UPDATE t SET id = 5000 WHERE id = 50");
    execOnPublisher("UPDATE t SET b = 'moved' WHERE id = 60");
    execOnPublisher("DELETE FROM t WHERE id = 61");
    // b61 was freed by the DELETE just before.
    execOnPublisher("UPDATE t SET b = 'b61' WHERE id = 62");
    execOnPublisher("INSERT INTO t VALUES (61, 61, 'b61-again', 0)");
    execOnPublisher("DELETE FROM t WHERE id BETWEEN 1001 AND 1010");
    execOnPublisher("DELETE FROM t WHERE id BETWEEN 190 AND 200");
    enableSubscription();

    String all = "SELECT id, a, b, c FROM t";
    waitForRows(all, fetchRows(pubConn, all));

    // yb_index_check() compares every index entry with its row, both ways, whatever plan a
    // query would take: the planner does not always honour an IndexOnlyScan hint here.
    for (String index : new String[] {"t_a", "t_b"}) {
      assertEquals("yb_index_check(" + index + ") on the subscriber",
                   Collections.emptyList(),
                   fetchRows(subConn, "SELECT error_category, ybctid::text, ybbasectid::text "
                                      + "FROM yb_index_check('" + index
                                      + "'::regclass, false, 10)"));
    }
  }

  /**
   * One remote UPDATE of 3000 8KB rows that changes a narrow column, so the local rows its
   * lookups read are many times the size of the stream that names them, and a window's rows,
   * about 24MB, pass the 16MB byte cap.  The cap bounds the batched read and the cache; the
   * transaction is applied by the same worker without an error.
   */
  @Test
  public void testWideRowsStayWithinTheByteCap() throws Exception {
    for (Connection conn : new Connection[] {pubConn, subConn}) {
      exec(conn, "CREATE TABLE wide (id INT PRIMARY KEY, small INT, pad TEXT)");
      exec(conn, "CREATE INDEX wide_small ON wide (small)");
      exec(conn, "ALTER TABLE wide REPLICA IDENTITY DEFAULT");
      // Written on both sides rather than replicated: only the UPDATE is under test.
      exec(conn, "INSERT INTO wide SELECT g, 0, repeat('x', 8192) "
                 + "FROM generate_series(1, 3000) g");
    }
    createGate();
    createPubSub("wide", "gate");
    // So that the UPDATE is buffered, which batched lookups need.
    warmUp(2);

    int pid = applyWorkerPid(subConn, SUB_NAME);
    assertTrue("the apply worker is running", pid > 0);
    execOnPublisher("UPDATE wide SET small = 1");

    waitForSubscriberValue("SELECT count(*) FROM wide WHERE small = 1", "3000");
    assertEquals("the same apply worker", pid, applyWorkerPid(subConn, SUB_NAME));
    assertEquals("apply errors", 0L, applyErrorCount());
    assertEquals("pad is kept", "3000",
                 scalar(subConn, "SELECT count(*) FROM wide WHERE length(pad) = 8192"));
  }


  /**
   * A trigger on one partition only, which the partitioned table's own triggers do not show,
   * inserts a row that a later UPDATE in the same lookup window has already read as absent.  The
   * window passes over the partitioned table, so routing the change to that partition must drop
   * the window's rows, and the UPDATE must find the row the trigger stored.
   */
  @Test
  public void testPartitionTriggerWritesARowTheWindowRead() throws Exception {
    for (Connection conn : new Connection[] {pubConn, subConn}) {
      exec(conn, "CREATE TABLE t (id INT PRIMARY KEY, v TEXT)");
      exec(conn, "CREATE INDEX t_v ON t (v)");
      exec(conn, "ALTER TABLE t REPLICA IDENTITY DEFAULT");
    }
    exec(pubConn, "CREATE TABLE p (id INT PRIMARY KEY, ref INT)");
    exec(pubConn, "ALTER TABLE p REPLICA IDENTITY DEFAULT");
    exec(subConn, "CREATE TABLE p (id INT PRIMARY KEY, ref INT) PARTITION BY RANGE (id)");
    exec(subConn, "CREATE TABLE p1 PARTITION OF p FOR VALUES FROM (1) TO (100)");
    exec(subConn, "CREATE TABLE p2 PARTITION OF p FOR VALUES FROM (100) TO (200)");
    exec(subConn, "CREATE FUNCTION p1_insert_t() RETURNS trigger LANGUAGE plpgsql AS $$ "
                  + "BEGIN INSERT INTO public.t VALUES (NEW.ref, 'from trigger'); "
                  + "RETURN NULL; END $$");
    exec(subConn, "CREATE TRIGGER p1_insert_t AFTER INSERT ON p1 "
                  + "FOR EACH ROW EXECUTE FUNCTION p1_insert_t()");
    exec(subConn, "ALTER TABLE p1 ENABLE ALWAYS TRIGGER p1_insert_t");
    createGate();
    createPubSub("t", "p", "gate");

    execOnPublisher("INSERT INTO t VALUES (1, 'a'), (2, 'a'), (3, 'a')");
    waitForRowCount("t", 3);
    // Row 2 is the publisher's only, until p1's trigger inserts it.
    exec(subConn, "DELETE FROM t WHERE id = 2");
    warmUp(4);

    // A window joins only tables the local transaction has applied a change to, so p (through
    // p2, which has no trigger) and t come first.  The window then starts at the UPDATE of row 3,
    // whose lookup reads rows 3 and 2, before the INSERT routed to p1 fires the trigger.
    try (Connection lockConn = holdGate(1)) {
      execOnPublisher("BEGIN; INSERT INTO p VALUES (100, 0); "
                      + "UPDATE t SET v = 'b' WHERE id = 1; "
                      + "UPDATE t SET v = 'c' WHERE id = 3; "
                      + "INSERT INTO p VALUES (1, 2); "
                      + "UPDATE t SET v = 'remote' WHERE id = 2; COMMIT");
      waitForGateHeld();
    }
    waitForRowCount("p", 2);
    assertEquals("the UPDATE of the row p1's trigger inserted", "remote",
                 scalar(subConn, "SELECT v FROM t WHERE id = 2"));
    assertEquals("apply errors", 0L, applyErrorCount());
  }

  /**
   * A domain whose CHECK fails unless it runs as the tables' owner.  With run_as_owner = false
   * apply decodes a change as the table owner, but a window decodes the changes after the one
   * being applied before any handler has switched user.  So a window decodes no column of dv's
   * domain, which is not part of its key, and does not read dk, whose key is of the domain.
   */
  @Test
  public void testWindowDecodesNoDomainAsTheSubscriptionOwner() throws Exception {
    exec(pubConn, "CREATE TABLE dv (id INT PRIMARY KEY, v INT)");
    exec(pubConn, "CREATE TABLE dk (id INT PRIMARY KEY, v INT)");
    exec(subConn, "CREATE ROLE regress_dom_owner");
    exec(subConn, "CREATE FUNCTION owner_check(INT) RETURNS BOOLEAN LANGUAGE plpgsql AS $$ "
                  + "BEGIN IF current_user <> 'regress_dom_owner' THEN "
                  + "RAISE EXCEPTION 'owner_check ran as %', current_user; END IF; "
                  + "RETURN true; END $$");
    exec(subConn, "CREATE DOMAIN owned_int AS INT CHECK (public.owner_check(VALUE))");
    exec(subConn, "CREATE TABLE dv (id INT PRIMARY KEY, v owned_int)");
    exec(subConn, "CREATE TABLE dk (id owned_int PRIMARY KEY, v INT)");
    for (Connection conn : new Connection[] {pubConn, subConn}) {
      exec(conn, "ALTER TABLE dv REPLICA IDENTITY DEFAULT");
      exec(conn, "ALTER TABLE dk REPLICA IDENTITY DEFAULT");
    }
    exec(subConn, "ALTER TABLE dv OWNER TO regress_dom_owner");
    exec(subConn, "ALTER TABLE dk OWNER TO regress_dom_owner");
    createGate();
    createPubSub("dv", "dk", "gate");
    // So that the transaction below is buffered, which windows need.
    warmUp(2);

    // A window opens at each change after a table's first in the transaction.
    execOnPublisher("BEGIN; INSERT INTO dv VALUES (1, 1), (2, 2); "
                    + "INSERT INTO dk VALUES (1, 1), (2, 2); "
                    + "UPDATE dv SET v = 3 WHERE id = 1; UPDATE dk SET v = 3 WHERE id = 1; "
                    + "DELETE FROM dv WHERE id = 2; DELETE FROM dk WHERE id = 2; COMMIT");
    waitForSubscriberValue("SELECT (SELECT string_agg(id || ':' || v, ',') FROM dv) || '/' "
                           + "|| (SELECT string_agg(id || ':' || v, ',') FROM dk)", "1:3/1:3");
    assertEquals("apply errors", 0L, applyErrorCount());
  }

  /**
   * A binary key too long for the subscriber's column.  A receive function raises a hard error, so
   * a window over the first transaction must not decode the second one's key: the error belongs to
   * the second, and disable_on_error must not stop the subscription before the first is applied.
   */
  @Test
  public void testTooLongBinaryKeyFailsItsOwnTransaction() throws Exception {
    exec(pubConn, "CREATE TABLE vk (id VARCHAR(20) PRIMARY KEY, v INT)");
    exec(subConn, "CREATE TABLE vk (id VARCHAR(10) PRIMARY KEY, v INT)");
    for (Connection conn : new Connection[] {pubConn, subConn}) {
      exec(conn, "ALTER TABLE vk REPLICA IDENTITY DEFAULT");
    }
    execOnPublisher("INSERT INTO vk VALUES ('longer than ten', 1)");
    createGate();
    createPubSubWith("copy_data = false, binary = true, disable_on_error = true", "vk", "gate");
    warmUp(2);

    try (Connection gate = holdGate(1)) {
      waitForGateHeld();
      execOnPublisher("BEGIN; INSERT INTO vk VALUES ('a', 1); INSERT INTO vk VALUES ('b', 1); "
                      + "COMMIT");
      execOnPublisher("UPDATE vk SET v = 2 WHERE id = 'longer than ten'");
    }

    waitForSubscriberValue(
        "SELECT subenabled FROM pg_subscription WHERE subname = '" + SUB_NAME + "'", "f");
    waitForRows("SELECT id, v FROM vk", Arrays.asList(row("a", "1"), row("b", "1")));
    assertEquals("apply errors", 1L, applyErrorCount());
  }

  /** The finish LSN of an apply error, from the worker's CONTEXT line. */
  private static final String FINISH_LSN =
      "in transaction \\d+, finished at ([0-9A-Fa-f]+/[0-9A-Fa-f]+)";

  /**
   * A binary text key that textrecv rejects: the subscription owner's client_encoding in the
   * subscriber database is SJIS, so textrecv converts the UTF-8 bytes the publisher sends from
   * SJIS, and U+0101 (C4 81) ends in an incomplete SJIS character.  A window over the first
   * transaction of a batch must not decode the second transaction's key: the error must name the
   * second transaction, which SKIP then skips, after the first is applied.
   */
  @Test
  public void testInvalidBinaryTextKeyFailsItsOwnTransaction() throws Exception {
    for (Connection conn : new Connection[] {pubConn, subConn}) {
      exec(conn, "CREATE TABLE tk (id TEXT PRIMARY KEY, v INT)");
      exec(conn, "ALTER TABLE tk REPLICA IDENTITY DEFAULT");
    }
    // Read by the workers when they connect; this session's own setting comes from JDBC.
    exec(subConn, "ALTER ROLE CURRENT_USER IN DATABASE " + SUB_DB
                  + " SET client_encoding = 'SJIS'");
    createGate();
    createPubSubWith("copy_data = false, binary = true, disable_on_error = true", "tk", "gate");
    warmUp(2);
    List<String> contexts = watchLogsFor(FINISH_LSN);

    // The gate is inside the first transaction, after a change to tk, so the window opened at
    // its next change is in the batch's first transaction and covers the second one.
    try (Connection lockConn = getConnectionBuilder().withDatabase(SUB_DB).connect()) {
      exec(lockConn, "SELECT pg_advisory_lock(" + GATE_LOCK_KEY + ")");
      execOnPublisher("BEGIN; INSERT INTO tk VALUES ('a', 1); INSERT INTO gate VALUES (1); "
                      + "INSERT INTO tk VALUES ('b', 1); COMMIT");
      waitForGateHeld();
      execOnPublisher("INSERT INTO tk VALUES ('\u0101', 1)");
      // A window reads only what the worker has received.
      Thread.sleep(2000);
    }

    waitForSubscriberValue(
        "SELECT subenabled FROM pg_subscription WHERE subname = '" + SUB_NAME + "'", "f");
    waitForRows("SELECT id, v FROM tk", Arrays.asList(row("a", "1"), row("b", "1")));
    assertEquals("apply errors", 1L, applyErrorCount());

    waitForLogLine(contexts, "the failed transaction's finish LSN");
    String lsn = contexts.get(contexts.size() - 1);
    exec(subConn, "ALTER SUBSCRIPTION " + SUB_NAME + " SKIP (lsn = '" + lsn + "')");
    exec(subConn, "ALTER SUBSCRIPTION " + SUB_NAME + " ENABLE");
    execOnPublisher("INSERT INTO tk VALUES ('c', 1)");
    waitForRows("SELECT id, v FROM tk",
                Arrays.asList(row("a", "1"), row("b", "1"), row("c", "1")));
  }

  /**
   * With binary = true, text and integer keys that decode are still read through one window: the
   * second and later UPDATEs of each table here.
   */
  @Test
  public void testBinaryTextAndIntegerKeysReadThroughAWindow() throws Exception {
    for (Connection conn : new Connection[] {pubConn, subConn}) {
      exec(conn, "CREATE TABLE kt (id TEXT PRIMARY KEY, v INT)");
      exec(conn, "CREATE TABLE ki (id INT PRIMARY KEY, v INT)");
      exec(conn, "ALTER TABLE kt REPLICA IDENTITY DEFAULT");
      exec(conn, "ALTER TABLE ki REPLICA IDENTITY DEFAULT");
      // Written on both sides rather than replicated: only the UPDATEs are under test.
      exec(conn, "INSERT INTO kt SELECT 'k' || g, 0 FROM generate_series(1, 20) g");
      exec(conn, "INSERT INTO ki SELECT g, 0 FROM generate_series(1, 20) g");
    }
    // yb_window_read reports each batched read at DEBUG2.
    try (Statement stmt = subConn.createStatement()) {
      stmt.execute("ALTER DATABASE " + SUB_DB + " SET log_min_messages = 'debug2'");
    }
    createGate();
    createPubSubWith("copy_data = false, binary = true", "kt", "ki", "gate");
    warmUp(2);
    List<String> reads = watchLogsFor("batched lookup of .*");

    StringBuilder txn = new StringBuilder("BEGIN; ");
    for (int i = 1; i <= 20; i++) {
      txn.append("UPDATE kt SET v = 1 WHERE id = 'k").append(i).append("'; ");
      txn.append("UPDATE ki SET v = 1 WHERE id = ").append(i).append("; ");
    }
    execOnPublisher(txn.append("COMMIT").toString());

    waitForSubscriberValue("SELECT (SELECT sum(v) FROM kt) + (SELECT sum(v) FROM ki)", "40");
    assertEquals("apply errors", 0L, applyErrorCount());
    boolean bothTables = false;
    synchronized (reads) {
      for (String line : reads) {
        bothTables |= line.matches("batched lookup of [1-9][0-9]* rows of 2 tables.*");
      }
    }
    assertTrue("a window read rows of both tables: " + reads, bothTables);
  }

  /**
   * A catalog version change while a window's changes are applied, after the window has passed
   * the next BEGIN.  The batch's catalog caches are refreshed only when a local transaction starts,
   * so that BEGIN must close the batch: the second transaction is applied in a local transaction
   * of its own, and the rows come out right.  The worker stops in the middle of the window on a
   * subscriber-only generated column, which unlike a trigger does not end the window.
   */
  @Test
  public void testCatalogChangeInAWindowClosesTheBatchAtTheNextBegin() throws Exception {
    final int blockKey = GATE_LOCK_KEY + 1;
    exec(pubConn, "CREATE TABLE t (id INT PRIMARY KEY, v INT)");
    exec(subConn, "CREATE FUNCTION block_at(id INT) RETURNS INT LANGUAGE plpgsql IMMUTABLE AS $$ "
                  + "BEGIN IF id = 3 THEN PERFORM pg_advisory_xact_lock(" + blockKey + "); "
                  + "END IF; RETURN 0; END $$");
    exec(subConn, "CREATE TABLE t (id INT PRIMARY KEY, v INT, "
                  + "g INT GENERATED ALWAYS AS (public.block_at(id)) STORED, "
                  + "applied_at TIMESTAMPTZ DEFAULT now())");
    exec(subConn, "CREATE TABLE unrelated (id INT)");
    for (Connection conn : new Connection[] {pubConn, subConn}) {
      exec(conn, "ALTER TABLE t REPLICA IDENTITY DEFAULT");
      exec(conn, "INSERT INTO t (id, v) VALUES (100, 0), (101, 0)");
    }
    createGate();
    createPubSub("t", "gate");
    // So that the gate's transaction and the next two can share a batch.
    warmUp(3);
    int pid = applyWorkerPid(subConn, SUB_NAME);

    try (Connection gate = holdGate(1);
         Connection block = getConnectionBuilder().withDatabase(SUB_DB).connect()) {
      exec(block, "SELECT pg_advisory_lock(" + blockKey + ")");
      waitForGateHeld();
      // The window opened at INSERT 2 reads rows 100 and 101 at the UPDATE, and covers the
      // second transaction's BEGIN; the worker then waits at INSERT 3.
      execOnPublisher("BEGIN; INSERT INTO t (id, v) VALUES (1, 1); "
                      + "INSERT INTO t (id, v) VALUES (2, 1); UPDATE t SET v = 1 WHERE id = 101; "
                      + "INSERT INTO t (id, v) VALUES (3, 1); COMMIT");
      execOnPublisher("BEGIN; UPDATE t SET v = 2 WHERE id = 100; "
                      + "INSERT INTO t (id, v) VALUES (4, 2); COMMIT");
      // A window reads only what the worker has received.
      Thread.sleep(2000);
      gate.close();
      waitForSubscriberValue("SELECT count(*) FROM pg_locks WHERE locktype = 'advisory' "
                             + "AND NOT granted AND objid = " + blockKey, "1");

      String before = scalar(subConn, "SELECT max(current_version) FROM pg_yb_catalog_version");
      exec(subConn, "ANALYZE unrelated");
      assertTrue("ANALYZE changed the catalog version",
                 Long.parseLong(scalar(subConn, "SELECT max(current_version) "
                                                + "FROM pg_yb_catalog_version"))
                 > Long.parseLong(before));
    }

    String all = "SELECT id, v FROM t";
    waitForRows(all, fetchRows(pubConn, all));
    assertEquals("the same apply worker", pid, applyWorkerPid(subConn, SUB_NAME));
    assertEquals("apply errors", 0L, applyErrorCount());
    assertEquals("the first transaction's rows in one local transaction", 1,
                 localTxnCount("t", "id IN (1, 2, 3)"));
    assertEquals("the second transaction in another", 2,
                 localTxnCount("t", "id IN (1, 4)"));
  }
}
