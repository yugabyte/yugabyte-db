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

import static org.yb.AssertionWrappers.*;
import static org.yb.pgsql.TxnSiteWireClient.firstError;
import static org.yb.pgsql.TxnSiteWireClient.ofType;

import com.yugabyte.PGConnection;
import com.yugabyte.copy.CopyManager;

import java.io.StringReader;
import java.sql.Connection;
import java.sql.SQLException;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.concurrent.Future;

import org.junit.Ignore;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;
import org.yb.YBTestRunner;
import org.yb.pgsql.TxnSiteWireClient.Msg;

/**
 * Transaction-site cases that need exact control of the extended protocol (pipelines, Flush vs
 * Sync, Describe before Bind), COPY FROM STDIN from a second session, a replication connection,
 * or a forced parallel scan. Default cluster flags apart from READ COMMITTED being enabled.
 */
@RunWith(value = YBTestRunner.class)
public class TestPgTxnSitePipeline extends TxnSiteTestBase {
  private static final Logger LOG = LoggerFactory.getLogger(TestPgTxnSitePipeline.class);

  private static List<Msg> finish(TxnSiteWireClient a, List<Msg> early) throws Exception {
    List<Msg> all = new ArrayList<>(early);
    if (ofType(early, 'Z').isEmpty()) {
      all.addAll(a.readUntilReady(90000));
    }
    return all;
  }

  /** Reads until a CommandComplete or ErrorResponse arrives. */
  private static List<Msg> readUntilDone(TxnSiteWireClient a, long timeoutMs) throws Exception {
    List<Msg> msgs = new ArrayList<>();
    long deadline = System.currentTimeMillis() + timeoutMs;
    while (System.currentTimeMillis() < deadline) {
      Msg m = a.read(deadline - System.currentTimeMillis());
      if (m == null) {
        break;
      }
      msgs.add(m);
      if (m.type == 'C' || m.type == 'E') {
        break;
      }
    }
    return msgs;
  }

  @Test
  public void testW24_1PipelinedSingleRowInsertsWithDuplicate() throws Exception {
    // case: id=W-24-1  YbIsBatchedExecution comes from peeking after Execute; if it missed the
    // pipeline the first single-row INSERT would commit alone on the fast path.
    Connection c = session();
    exec(c, "CREATE TABLE w241 (k int PRIMARY KEY, v int)", "INSERT INTO w241 VALUES (2, 0)");
    List<Msg> res;
    try (TxnSiteWireClient a = wire()) {
      a.extended("INSERT INTO w241 VALUES (1, 1)")
       .extended("INSERT INTO w241 VALUES (2, 1)")
       .sync().send();
      res = a.readUntilReady(60000);
    }
    long k1 = longValue(c, "SELECT count(*) FROM w241 WHERE k = 1");
    LOG.info("TXNSITE W-24-1 msgs=" + res + " k1_rows=" + k1);
    Msg err = firstError(res);
    assertNotNull("duplicate INSERT must fail", err);
    assertEquals("23505", err.sqlState());
    assertEquals("first INSERT of the failed pipeline must not persist", 0L, k1);
  }

  // known-failure: category=gh issue=#26934 family=W (write buffering) owner-to-decide
  @Ignore
  @Test
  public void testW24_2LaterPipelineStatementConflict() throws Exception {
    // case: id=W-24-2  Retry gate refuses a non-first statement of a batch (RET-5), while RC
    // promises the statement waits and succeeds (RC-3, PG17). Asserts PG17.
    Connection c = session();
    createKv(c, "w242", true, 1, 2);
    Connection b = session();
    exec(b, "BEGIN", "UPDATE w242 SET v = v + 100 WHERE k = 2");
    List<Msg> res;
    boolean waited;
    try (TxnSiteWireClient a = wire()) {
      a.extended("UPDATE w242 SET v = v + 1 WHERE k = 1")
       .extended("UPDATE w242 SET v = v + 1 WHERE k = 2")
       .sync().send();
      List<Msg> early = a.readFor(WAIT_PROBE_MS);
      waited = ofType(early, 'Z').isEmpty();
      exec(b, "COMMIT");
      res = finish(a, early);
    }
    List<String> rows = rows(c, "SELECT k, v FROM w242 ORDER BY k");
    LOG.info("TXNSITE W-24-2 waited=" + waited + " msgs=" + res + " rows=" + rows);
    assertTrue("second UPDATE must wait for the other writer", waited);
    // TODO(#26934; owner to decide RC-3 vs RET-5): YSQL returns 40001 here.
    assertNull("PG17: the later statement waits and succeeds", firstError(res));
    assertEquals(Arrays.asList("1,11", "2,121"), rows);
  }

  @Test
  public void testW24_3ExecuteThenSyncIsNotBatched() throws Exception {
    // case: id=W-24-3  Execute followed by Sync is a single statement; wrongly marking it batched
    // would disable the retry and the UPDATE would fail instead of waiting (CON-8).
    Connection c = session();
    createKv(c, "w243", true, 1);
    Connection b = session();
    exec(b, "BEGIN", "UPDATE w243 SET v = v + 100 WHERE k = 1");
    List<Msg> res;
    boolean waited;
    try (TxnSiteWireClient a = wire()) {
      a.extended("UPDATE w243 SET v = v + 1 WHERE k = 1").sync().send();
      List<Msg> early = a.readFor(WAIT_PROBE_MS);
      waited = ofType(early, 'Z').isEmpty();
      exec(b, "COMMIT");
      res = finish(a, early);
    }
    long v = longValue(c, "SELECT v FROM w243 WHERE k = 1");
    LOG.info("TXNSITE W-24-3 waited=" + waited + " msgs=" + res + " v=" + v);
    assertTrue("UPDATE must wait for the other writer", waited);
    assertNull("UPDATE must succeed on the committed row", firstError(res));
    assertEquals(111L, v);
  }

  @Test
  public void testW24_4ExecuteThenFlushFirstStatementRetried() throws Exception {
    // case: id=W-24-4  Peeking 'H' marks a batch early; only statements after the first may lose
    // the retry, so the first statement still waits and succeeds (PG17).
    Connection c = session();
    createKv(c, "w244", true, 1);
    Connection b = session();
    exec(b, "BEGIN", "UPDATE w244 SET v = v + 100 WHERE k = 1");
    List<Msg> res = new ArrayList<>();
    boolean waited;
    try (TxnSiteWireClient a = wire()) {
      a.extended("UPDATE w244 SET v = v + 1 WHERE k = 1").flush().send();
      List<Msg> early = a.readFor(WAIT_PROBE_MS);
      waited = ofType(early, 'C').isEmpty() && ofType(early, 'E').isEmpty();
      exec(b, "COMMIT");
      res.addAll(early);
      if (waited) {
        res.addAll(readUntilDone(a, 60000));
      }
      a.sync().send();
      res.addAll(a.readUntilReady(60000));
    }
    long v = longValue(c, "SELECT v FROM w244 WHERE k = 1");
    LOG.info("TXNSITE W-24-4 waited=" + waited + " msgs=" + res + " v=" + v);
    assertTrue("UPDATE must wait for the other writer", waited);
    assertNull("first statement of a batch is still retried", firstError(res));
    assertEquals(111L, v);
  }

  @Test
  public void testR1_1ExtendedExecuteRetried() throws Exception {
    // case: id=R-1-1  Execute goes through yb_exec_execute_message; if it were not wrapped the
    // client would see 40001 under RC instead of the statement re-running.
    Connection c = session();
    createKv(c, "r11", true, 1);
    Connection b = session();
    exec(b, "BEGIN", "UPDATE r11 SET v = v + 10 WHERE k = 1");
    List<Msg> res;
    boolean waited;
    try (TxnSiteWireClient a = wire()) {
      assertNull(firstError(a.simple("BEGIN ISOLATION LEVEL READ COMMITTED")));
      assertNull(firstError(a.simple("SELECT 1")));
      a.parse("", "UPDATE r11 SET v = v + $1 WHERE k = $2").bind("", "", "1", "1")
       .execute("", 0).sync().send();
      List<Msg> early = a.readFor(WAIT_PROBE_MS);
      waited = ofType(early, 'Z').isEmpty();
      exec(b, "COMMIT");
      res = finish(a, early);
      a.simple("COMMIT");
    }
    long v = longValue(c, "SELECT v FROM r11 WHERE k = 1");
    LOG.info("TXNSITE R-1-1 waited=" + waited + " msgs=" + res + " v=" + v);
    assertTrue("UPDATE must wait for the other writer", waited);
    assertNull("RC statement re-runs, no error", firstError(res));
    assertEquals(21L, v);
  }

  // known-failure: category=gh issue=#33921 family=R (retry)
  @Ignore
  @Test
  public void testR4_1RestartKeepsUserSavepointInPipeline() throws Exception {
    // case: id=R-4-1  In a pipeline nothing is flushed, so a transaction restart can run after a
    // user SAVEPOINT; it rolls back all subtransactions and the later ROLLBACK TO s fails.
    Connection c = session();
    createKv(c, "r41", true, 1);
    Connection b = session();
    exec(b, "BEGIN", "UPDATE r41 SET v = v + 10 WHERE k = 1");
    List<Msg> res;
    try (TxnSiteWireClient a = wire()) {
      a.extended("BEGIN ISOLATION LEVEL REPEATABLE READ")
       .extended("SAVEPOINT s")
       .extended("UPDATE r41 SET v = v + 1 WHERE k = 1")
       .extended("ROLLBACK TO SAVEPOINT s")
       .extended("SELECT v FROM r41 WHERE k = 1")
       .extended("COMMIT")
       .sync().send();
      List<Msg> early = a.readFor(WAIT_PROBE_MS);
      exec(b, "COMMIT");
      res = finish(a, early);
      a.simple("ROLLBACK");
    }
    long v = longValue(c, "SELECT v FROM r41 WHERE k = 1");
    LOG.info("TXNSITE R-4-1 msgs=" + res + " v=" + v);
    Msg err = firstError(res);
    if (err != null && "40001".equals(err.sqlState())
        && TxnSiteWireClient.tags(res).indexOf("SAVEPOINT") >= 0
        && !TxnSiteWireClient.tags(res).contains("UPDATE 1")) {
      // PG17 behaviour (no transparent restart): the branch under test was not reached.
      LOG.info("TXNSITE R-4-1 not-staged: UPDATE failed with 40001, no restart");
      return;
    }
    // TODO(#33921, #36679): the restart drops savepoint s (3B001 at ROLLBACK TO).
    assertNull("ROLLBACK TO s after the retried UPDATE must work", err);
    List<Msg> dataRows = ofType(res, 'D');
    assertEquals(1, dataRows.size());
    assertEquals("20", dataRows.get(0).row().get(0));
    assertEquals(20L, v);
  }

  // known-failure: category=new issue=new family=R (retry)
  @Ignore
  @Test
  public void testR5_2DescribeBeforeBindKeepsEarlierWrite() throws Exception {
    // case: id=R-5-2  A statement whose xact command is started by Describe skips the RC internal
    // savepoint; a retry then rolls back to the previous statement's savepoint and loses its write.
    Connection c = session();
    createKv(c, "r52", true, 1, 2);
    Connection b = session();
    exec(b, "BEGIN", "UPDATE r52 SET v = v + 100 WHERE k = 1");
    List<Msg> res;
    boolean waited;
    try (TxnSiteWireClient a = wire()) {
      assertNull(firstError(a.simple("BEGIN ISOLATION LEVEL READ COMMITTED")));
      a.parse("r52s", "UPDATE r52 SET v = v + 1 WHERE k = 1").sync().send();
      assertNull(firstError(a.readUntilReady(60000)));
      a.extended("UPDATE r52 SET v = v + 1 WHERE k = 2").sync().send();
      assertNull(firstError(a.readUntilReady(60000)));
      a.describeStatement("r52s").bind("", "r52s").execute("", 0).sync().send();
      List<Msg> early = a.readFor(WAIT_PROBE_MS);
      waited = ofType(early, 'Z').isEmpty();
      exec(b, "COMMIT");
      res = finish(a, early);
      List<Msg> commit = a.simple("COMMIT");
      res.addAll(commit);
    }
    List<String> rows = rows(c, "SELECT k, v FROM r52 ORDER BY k");
    LOG.info("TXNSITE R-5-2 waited=" + waited + " msgs=" + res + " rows=" + rows);
    assertTrue("UPDATE must wait for the other writer", waited);
    assertNull(firstError(res));
    // The earlier statement's write (k = 2) must survive the retry of the later one.
    // TODO(new): YSQL loses it (k = 2 stays 20) and the transaction commits.
    assertEquals(Arrays.asList("1,111", "2,21"), rows);
  }

  // known-failure: category=gh issue=#21607 family=G (retry gates)
  @Ignore
  @Test
  public void testG6_2ReadOnlyFirstStatementInPipeline() throws Exception {
    // case: id=G-6-2  A read-only first statement does not advance the command id, so RR may
    // restart after its rows are buffered; the SELECT and the UPDATE must still see one snapshot.
    Connection c = session();
    createKv(c, "g62", true, 1);
    Connection b = session();
    exec(b, "BEGIN", "UPDATE g62 SET v = v + 10 WHERE k = 1");
    List<Msg> res;
    try (TxnSiteWireClient a = wire()) {
      a.extended("BEGIN ISOLATION LEVEL REPEATABLE READ")
       .extended("SELECT v FROM g62 WHERE k = 1")
       .extended("UPDATE g62 SET v = v + 1 WHERE k = 1 RETURNING v")
       .extended("COMMIT")
       .sync().send();
      List<Msg> early = a.readFor(WAIT_PROBE_MS);
      exec(b, "COMMIT");
      res = finish(a, early);
      a.simple("ROLLBACK");
    }
    long v = longValue(c, "SELECT v FROM g62 WHERE k = 1");
    LOG.info("TXNSITE G-6-2 msgs=" + res + " v=" + v);
    Msg err = firstError(res);
    if (err != null) {
      assertEquals("only a serialization failure is acceptable", "40001", err.sqlState());
      assertEquals(20L, v);
      return;
    }
    List<Msg> dataRows = ofType(res, 'D');
    assertEquals("one SELECT row and one RETURNING row", 2, dataRows.size());
    long selected = Long.parseLong(dataRows.get(0).row().get(0));
    long updated = Long.parseLong(dataRows.get(1).row().get(0));
    // TODO(#21607 similar, #36367 related): the restart re-runs only the UPDATE, so the
    // SELECT row (old snapshot) and the RETURNING row (new snapshot) disagree.
    assertEquals("SELECT and UPDATE must read the same snapshot", selected + 1, updated);
    assertEquals(updated, v);
  }

  @Test
  public void testW9_7CopyBatchingOffInPipeline() throws Exception {
    // case: id=W-9-7  ROWS_PER_TRANSACTION is turned off in an extended-protocol batch; a batch
    // commit would split the pipeline's implicit transaction and keep rows after the error.
    Connection c = session();
    exec(c, "CREATE TABLE w97 (k int PRIMARY KEY)");
    List<Msg> res;
    try (TxnSiteWireClient a = wire()) {
      a.extended("COPY w97 FROM PROGRAM 'seq 1 10' WITH (ROWS_PER_TRANSACTION 2)")
       .extended("SELECT 1 / 0")
       .sync().send();
      res = a.readUntilReady(60000);
    }
    long n = longValue(c, "SELECT count(*) FROM w97");
    LOG.info("TXNSITE W-9-7 msgs=" + res + " rows=" + n);
    boolean warned = false;
    for (Msg m : ofType(res, 'N')) {
      warned |= m.message() != null && m.message().contains("batch of commands");
    }
    Msg err = firstError(res);
    assertNotNull(err);
    assertEquals("COPY must run; the error comes from the next statement", "22012",
                 err.sqlState());
    assertTrue("WARNING about ROWS_PER_TRANSACTION in a batch of commands", warned);
    assertEquals("no COPY row persists after the pipeline fails", 0L, n);
  }

  // known-failure: category=new issue=BUG-4 family=W (write buffering)
  @Ignore
  @Test
  public void testW9_5CopyBatchWaitsOnConcurrentInsert() throws Exception {
    // case: id=W-9-5  An autocommit COPY with batch commits waits on another session's
    // uncommitted insert of a key it also inserts: 23505 once that commits, earlier batch kept.
    Connection c = session();
    exec(c, "CREATE TABLE w95 (k int PRIMARY KEY)");
    Connection b = session();
    exec(b, "BEGIN", "INSERT INTO w95 VALUES (3)");
    Connection a = session();
    Future<Long> copy = async(() -> {
      CopyManager cm = a.unwrap(PGConnection.class).getCopyAPI();
      return cm.copyIn("COPY w95 FROM STDIN WITH (ROWS_PER_TRANSACTION 2)",
                       new StringReader("1\n2\n3\n4\n"));
    });
    boolean waited = stillRunning(copy, WAIT_PROBE_MS);
    exec(b, "COMMIT");
    Object out = outcome(copy);
    List<String> rows = rows(c, "SELECT k FROM w95 ORDER BY k");
    LOG.info("TXNSITE W-9-5 waited=" + waited + " outcome=" + describe(out) + " rows=" + rows);
    assertTrue("batch 2 must wait for the other insert", waited);
    // TODO(BUG-4): YSQL returns 40001 (no retry for COPY) instead of 23505.
    assertSqlState("COPY", "23505", out);
    assertEquals("batch 1 stays committed, batch 2 does not", Arrays.asList("1", "2", "3"), rows);
  }

  // known-failure: category=new issue=new family=L (locks)
  @Ignore
  @Test
  public void testL13_7NonTransactionalParentInsertFkCache() throws Exception {
    // case: id=L-13-7  YBCApplyInsertRow caches non-transactional inserts as FK references with no
    // lock, so another session can delete the parent and the cached hit leaves an orphan child.
    Connection c = session();
    exec(c, "CREATE TABLE p137 (id int PRIMARY KEY)",
         "CREATE TABLE c137 (id int PRIMARY KEY, pid int REFERENCES p137)");
    Connection a = session();
    exec(a, "SET yb_disable_transactional_writes = on", "BEGIN ISOLATION LEVEL READ COMMITTED",
         "INSERT INTO p137 VALUES (9)");
    Connection b = session();
    Future<Integer> del = async(() -> {
      try (java.sql.Statement s = b.createStatement()) {
        return s.executeUpdate("DELETE FROM p137 WHERE id = 9");
      }
    });
    boolean delWaited = stillRunning(del, WAIT_PROBE_MS);
    Object childIns = null;
    try {
      exec(a, "INSERT INTO c137 VALUES (1, 9)");
    } catch (SQLException e) {
      childIns = e;
    }
    try {
      exec(a, "COMMIT");
    } catch (SQLException e) {
      LOG.info("TXNSITE L-13-7 commit error " + e.getSQLState());
    }
    Object delOut = outcome(del);
    long orphans = longValue(c,
        "SELECT count(*) FROM c137 WHERE NOT EXISTS (SELECT 1 FROM p137 WHERE p137.id = c137.pid)");
    LOG.info("TXNSITE L-13-7 delete_waited=" + delWaited + " delete=" + describe(delOut)
             + " child_insert=" + describe(childIns) + " orphans=" + orphans);
    if (!delWaited) {
      // TODO(new): YSQL accepts the child insert from the FK cache (orphan child(9) commits).
      assertSqlState("child insert after the parent was deleted", "23503", childIns);
    }
    assertEquals("no orphan child may commit", 0L, orphans);
  }

  @Test
  public void testT8_13UseSnapshotReadTime() throws Exception {
    // case: id=T-8-13  CREATE_REPLICATION_SLOT ... USE_SNAPSHOT pins the transaction read time;
    // if a later SetupReadTimeOptions branch overrode it the reader would see newer data.
    Connection c = session();
    exec(c, "CREATE TABLE t813 (k int PRIMARY KEY, v int)", "INSERT INTO t813 VALUES (1, 0)");
    try (Connection r = getConnectionBuilder().replicationConnect();
         java.sql.Statement rs = r.createStatement()) {
      rs.execute("BEGIN TRANSACTION ISOLATION LEVEL REPEATABLE READ");
      rs.executeQuery("CREATE_REPLICATION_SLOT t813_slot LOGICAL yboutput USE_SNAPSHOT").close();
      exec(c, "UPDATE t813 SET v = 1 WHERE k = 1");
      String v = stringValue(r, "SELECT v FROM t813 WHERE k = 1");
      rs.execute("COMMIT");
      LOG.info("TXNSITE T-8-13 v=" + v);
      assertEquals("reads as of the slot's snapshot", "0", v);
    }
  }

  @Test
  public void testT18_1ParallelWorkersShareReadPoint() throws Exception {
    // case: id=T-18-1  Parallel workers must restore the leader's read point; a worker picking its
    // own time would return new values for ranges read after a concurrent commit.
    Connection c = session();
    exec(c, "CREATE DATABASE t181db WITH colocation = true");
    try (Connection setup = getConnectionBuilder().withDatabase("t181db").connect()) {
      exec(setup, "CREATE TABLE p (k int PRIMARY KEY, v int)",
           "INSERT INTO p SELECT g, 0 FROM generate_series(1, 5000) g", "ANALYZE p",
           "CREATE FUNCTION slow(k int) RETURNS bool LANGUAGE plpgsql VOLATILE PARALLEL SAFE AS "
               + "$$ BEGIN IF k % 50 = 0 THEN PERFORM pg_sleep(0.1); END IF; RETURN true; END $$");
    }
    Connection a = getConnectionBuilder().withDatabase("t181db").connect();
    Connection b = getConnectionBuilder().withDatabase("t181db").connect();
    try {
      exec(a, "SET yb_enable_base_scans_cost_model TO true", "SET yb_parallel_range_rows TO 1",
           "SET parallel_setup_cost TO 0", "SET parallel_tuple_cost TO 0",
           "SET max_parallel_workers_per_gather TO 2");
      final String q = "SELECT count(*) FILTER (WHERE v = 0) || ',' || count(*) FILTER "
          + "(WHERE v <> 0) FROM p WHERE slow(k)";
      String plan = String.join("\n", rows(a, "EXPLAIN (COSTS OFF) " + q));
      LOG.info("TXNSITE T-18-1 plan:\n" + plan);
      exec(a, "BEGIN ISOLATION LEVEL READ COMMITTED");
      long start = System.currentTimeMillis();
      Future<String> scan = async(() -> stringValue(a, q));
      Thread.sleep(300);
      exec(b, "UPDATE p SET v = 1");
      long updateDone = System.currentTimeMillis() - start;
      Object out = outcome(scan);
      long scanDone = System.currentTimeMillis() - start;
      exec(a, "COMMIT");
      LOG.info("TXNSITE T-18-1 result=" + describe(out) + " update_committed_ms=" + updateDone
               + " scan_done_ms=" + scanDone);
      assertTrue("plan must be parallel", plan.contains("Gather"));
      assertTrue("the commit must land while the scan runs (not staged otherwise)",
                 updateDone < scanDone);
      assertNoError("parallel scan", out);
      assertEquals("every row read at one read time: all old values", "5000,0", out);
    } finally {
      a.close();
      b.close();
    }
  }
}
