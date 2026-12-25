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
import java.util.Collections;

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
                                      + "FROM yb_index_check('" + index + "'::regclass, false, 10)"));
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
}
