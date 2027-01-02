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
import com.yugabyte.PGNotification;
import com.yugabyte.copy.CopyManager;

import java.io.StringReader;
import java.sql.Connection;
import java.sql.SQLException;
import java.sql.Statement;
import java.util.ArrayList;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.concurrent.Future;

import org.junit.Ignore;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;
import org.yb.YBTestRunner;
import org.yb.pgsql.TxnSiteWireClient.Msg;

/**
 * Transaction-site cases that each need one tserver flag. The base class recreates the cluster
 * for every test method, so the flags are picked per method.
 */
@RunWith(value = YBTestRunner.class)
public class TestPgTxnSiteTServerFlags extends TxnSiteTestBase {
  private static final Logger LOG = LoggerFactory.getLogger(TestPgTxnSiteTServerFlags.class);

  @Override
  protected Map<String, String> getTServerFlags() {
    Map<String, String> flags = super.getTServerFlags();
    String method = getCurrentTestMethodName();
    if (method.startsWith("testG5_1")) {
      flags.put("ysql_output_buffer_size", "1024");
    } else if (method.startsWith("testW17_4")) {
      // The case asks for a small rpc_max_message_size; the byte limit in DoAdd is
      // rpc_max_message_size * max_buffer_size_to_rpc_limit_ratio, and shrinking the ratio
      // reaches the same branch without limiting every other RPC in the cluster.
      flags.put("max_buffer_size_to_rpc_limit_ratio", "0.001");
    } else if (method.startsWith("testW25_5")) {
      flags.put("ysql_sequence_cache_method", "server");
    } else if (method.startsWith("testF11_1")) {
      flags.put("force_single_shard_waiter_retry_ms", "1000");
    } else if (method.startsWith("testF16")) {
      flags.put("ysql_non_txn_copy", "true");
    } else if (method.startsWith("testR1_3")) {
      BasePgListenNotifyTest.addListenNotifyFlags(flags);
      flags.put("allowed_preview_flags_csv", "ysql_yb_enable_replication_slot_exclusive_lock");
      flags.put("ysql_yb_enable_replication_slot_exclusive_lock", "true");
    }
    return flags;
  }

  @Test
  public void testG5_1OutputFlushedBlocksRetry() throws Exception {
    // case: id=G-5-1  DataSentForCurrQuery blocks a retry that would resend rows: 40001 with the
    // output-buffer note, and the rows already sent are not repeated.
    Connection c = session();
    createKv(c, "g51t", true, 1);
    exec(c, "CREATE TABLE g51 (k int, pad text, PRIMARY KEY (k ASC))",
         "INSERT INTO g51 SELECT g, repeat('x', 100) FROM generate_series(1, 200) g",
         "CREATE FUNCTION g51_touch(k int) RETURNS int LANGUAGE plpgsql AS $$ BEGIN "
             + "IF k = 150 THEN UPDATE g51t SET v = v + 1 WHERE g51t.k = 1; END IF; "
             + "RETURN k; END $$");
    Connection b = session();
    exec(b, "BEGIN", "UPDATE g51t SET v = v + 10 WHERE k = 1");
    List<Msg> res = new ArrayList<>();
    boolean waited;
    try (TxnSiteWireClient a = wire()) {
      a.query("SELECT g51_touch(k), pad FROM g51 ORDER BY k").send();
      List<Msg> early = a.readFor(WAIT_PROBE_MS);
      waited = ofType(early, 'Z').isEmpty();
      exec(b, "COMMIT");
      res.addAll(early);
      if (waited) {
        res.addAll(a.readUntilReady(90000));
      }
    }
    List<String> keys = new ArrayList<>();
    for (Msg m : ofType(res, 'D')) {
      keys.add(m.row().get(0));
    }
    Msg err = firstError(res);
    LOG.info("TXNSITE G-5-1 waited=" + waited + " rows_received=" + keys.size() + " error="
             + err);
    assertTrue("the statement waits on the other writer", waited);
    assertNotNull("retry is impossible once rows were sent", err);
    assertEquals("40001", err.sqlState());
    assertTrue("error carries the output-buffer note",
               err.message().contains("ysql_output_buffer_size"));
    assertTrue("some rows were sent before the conflict", keys.size() > 0);
    assertEquals("rows already sent are not repeated", keys.size(),
                 new HashSet<>(keys).size());
  }

  @Test
  public void testW17_4ByteLimitBeforeCountLimit() throws Exception {
    // case: id=W-17-4  Batches split by the byte limit (not the count limit) must give the same
    // answer as the count-limit case: wait, re-run, each row updated once.
    Connection c = session();
    exec(c, "CREATE TABLE w174 (k int, v int, pad text, PRIMARY KEY (k ASC))",
         "INSERT INTO w174 SELECT g, 0, '' FROM generate_series(1, 30) g");
    Connection b = session();
    exec(b, "BEGIN", "UPDATE w174 SET v = v + 10 WHERE k = 25");
    Connection a = session();
    Future<Integer> upd = async(() -> {
      try (Statement s = a.createStatement()) {
        return s.executeUpdate("UPDATE w174 SET v = v + 1, pad = repeat('y', 40000)");
      }
    });
    boolean waited = stillRunning(upd, WAIT_PROBE_MS);
    exec(b, "COMMIT");
    Object out = outcome(upd);
    long ones = longValue(c, "SELECT count(*) FROM w174 WHERE k <> 25 AND v = 1");
    long k25 = longValue(c, "SELECT v FROM w174 WHERE k = 25");
    long padded = longValue(c, "SELECT count(*) FROM w174 WHERE length(pad) = 40000");
    LOG.info("TXNSITE W-17-4 waited=" + waited + " update=" + describe(out) + " ones=" + ones
             + " k25=" + k25 + " padded=" + padded);
    assertTrue("the UPDATE waits on the other writer", waited);
    assertNoError("UPDATE", out);
    assertEquals(30, out);
    assertEquals("each row updated once", 29L, ones);
    assertEquals(11L, k25);
    assertEquals(30L, padded);
  }

  @Test
  public void testW25_5ServerSequenceCache() throws Exception {
    // case: id=W-25-5  ysql_sequence_cache_method=server shares one cache per node; two sessions
    // on that node must never get the same value.
    Connection c = session();
    exec(c, "CREATE SEQUENCE s255");
    Connection a = session();
    Connection b = session();
    List<Long> values = new ArrayList<>();
    for (int i = 0; i < 5; i++) {
      values.add(longValue(a, "SELECT nextval('s255')"));
      values.add(longValue(b, "SELECT nextval('s255')"));
    }
    LOG.info("TXNSITE W-25-5 values=" + values);
    assertEquals("no duplicates across sessions", values.size(), new HashSet<>(values).size());
    for (int i = 1; i < values.size(); i++) {
      assertTrue("node-shared cache hands values out in call order: " + values,
                 values.get(i) > values.get(i - 1));
    }
  }

  @Test
  public void testF11_1SingleShardWaitLongerThanRedrive() throws Exception {
    // case: id=F-11-1  kRetrySingleShardOp is a TimedOut status; a fast-path waiter re-driven
    // every second must keep waiting and apply after the commit, not show a timeout.
    Connection c = session();
    createKv(c, "f111", false, 1);
    Connection b = session();
    exec(b, "BEGIN", "UPDATE f111 SET v = v + 10 WHERE k = 1");
    Connection a = session();
    Future<Integer> upd = async(() -> {
      try (Statement s = a.createStatement()) {
        return s.executeUpdate("UPDATE f111 SET v = v + 1 WHERE k = 1");
      }
    });
    boolean waited = stillRunning(upd, 4000);
    exec(b, "COMMIT");
    Object out = outcome(upd);
    long v = longValue(c, "SELECT v FROM f111 WHERE k = 1");
    LOG.info("TXNSITE F-11-1 waited=" + waited + " update=" + describe(out) + " v=" + v);
    assertTrue("still waiting after several re-drives", waited);
    assertNoError("fast-path UPDATE", out);
    assertEquals(21L, v);
  }

  @Test
  public void testF16_1NonTxnCopyInsideBlock() throws Exception {
    // case: id=F-16-1  YBIsNonTxnCopyEnabled applies even inside BEGIN, so rows persist after
    // ROLLBACK (DEV-12).
    Connection c = session();
    exec(c, "CREATE TABLE f161 (k int PRIMARY KEY, v int)");
    Connection a = session();
    exec(a, "BEGIN");
    CopyManager cm = a.unwrap(PGConnection.class).getCopyAPI();
    cm.copyIn("COPY f161 FROM STDIN", new StringReader("1\t1\n2\t2\n3\t3\n"));
    exec(a, "ROLLBACK");
    long n = longValue(c, "SELECT count(*) FROM f161");
    LOG.info("TXNSITE F-16-1 rows_after_rollback=" + n);
    assertEquals("rows persist (DEV-12)", 3L, n);
  }

  // known-failure: category=gh issue=#3606 family=F (single-shard fast path)
  @Ignore
  @Test
  public void testF16_2NonTxnCopyWithForeignKey() throws Exception {
    // case: id=F-16-2  The hint says triggers fall back to transactional COPY, but FK (AFTER row)
    // triggers keep CIM_MULTI; a bad FK row must leave no rows.
    Connection c = session();
    exec(c, "CREATE TABLE f16p (k int PRIMARY KEY)", "INSERT INTO f16p VALUES (1)",
         "CREATE TABLE f16c (k int PRIMARY KEY, pk int REFERENCES f16p)");
    Connection a = session();
    Object out;
    try {
      CopyManager cm = a.unwrap(PGConnection.class).getCopyAPI();
      out = cm.copyIn("COPY f16c FROM STDIN", new StringReader("1\t1\n2\t99\n3\t1\n"));
    } catch (SQLException e) {
      out = e;
    }
    long n = longValue(c, "SELECT count(*) FROM f16c");
    LOG.info("TXNSITE F-16-2 copy=" + describe(out) + " rows=" + n + " "
             + rows(c, "SELECT k, pk FROM f16c ORDER BY k"));
    assertSqlState("COPY with a bad FK row", "23503", out);
    // TODO(new; #3606 related): with ysql_non_txn_copy every row persists, including the
    // orphan (2, 99) that failed the FK check.
    assertEquals("a failed COPY leaves no rows", 0L, n);
  }

  @Test
  public void testR1_3PendingNotifyRolledBackOnRetry() throws Exception {
    // case: id=R-1-3  YbRollbackPendingNotifiesTo drops the NOTIFY queued by the failed attempt;
    // if it were skipped the retried statement would send its NOTIFY twice.
    BasePgListenNotifyTest.waitForNotificationsTableReady(connection, getConnectionBuilder());
    Connection c = session();
    exec(c, "CREATE TABLE tn (k int PRIMARY KEY, v int)", "INSERT INTO tn VALUES (1, 10)",
         "CREATE SEQUENCE sn",
         "CREATE FUNCTION tn_trig() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN "
             + "PERFORM pg_notify('ch', 'n' || nextval('sn')); RETURN NEW; END $$",
         "CREATE TRIGGER tn_b BEFORE UPDATE ON tn FOR EACH ROW EXECUTE FUNCTION tn_trig()");
    Connection l = session();
    exec(l, "LISTEN ch");
    Connection b = session();
    exec(b, "BEGIN", "UPDATE tn SET v = v + 10 WHERE k = 1");
    Connection a = session();
    long aPid = longValue(a, "SELECT pg_backend_pid()");
    long bPid = longValue(b, "SELECT pg_backend_pid()");
    exec(a, "BEGIN ISOLATION LEVEL READ COMMITTED", "SELECT 1");
    Future<Integer> upd = async(() -> {
      try (Statement s = a.createStatement()) {
        return s.executeUpdate("UPDATE tn SET v = v + 1 WHERE k = 1");
      }
    });
    boolean waited = stillRunning(upd, WAIT_PROBE_MS);
    exec(b, "COMMIT");
    Object out = outcome(upd);
    exec(a, "COMMIT");

    List<String> fromA = new ArrayList<>();
    List<String> fromB = new ArrayList<>();
    PGConnection pg = l.unwrap(PGConnection.class);
    long deadline = System.currentTimeMillis() + 30000;
    long settleUntil = Long.MAX_VALUE;
    while (System.currentTimeMillis() < Math.min(deadline, settleUntil)) {
      exec(l, "SELECT 1");
      PGNotification[] ns = pg.getNotifications();
      if (ns != null) {
        for (PGNotification n : ns) {
          if (n.getPID() == aPid) {
            fromA.add(n.getParameter());
          } else if (n.getPID() == bPid) {
            fromB.add(n.getParameter());
          }
        }
      }
      if (!fromA.isEmpty() && !fromB.isEmpty() && settleUntil == Long.MAX_VALUE) {
        settleUntil = System.currentTimeMillis() + 5000;
      }
      Thread.sleep(200);
    }
    long v = longValue(c, "SELECT v FROM tn WHERE k = 1");
    LOG.info("TXNSITE R-1-3 waited=" + waited + " update=" + describe(out) + " from_a=" + fromA
             + " from_b=" + fromB + " v=" + v);
    assertTrue("the UPDATE waits on the other writer", waited);
    assertNoError("UPDATE", out);
    assertEquals(21L, v);
    assertEquals("listener gets exactly one notification from our transaction", 1,
                 fromA.size());
  }
}
