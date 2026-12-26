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

import java.math.BigInteger;
import java.sql.Connection;
import java.sql.SQLException;
import java.sql.Statement;
import java.util.ArrayList;
import java.util.List;

import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;
import org.yb.YBTestRunner;
import org.yb.client.TestUtils;

/**
 * A subscription to a YugabyteDB publisher uses HYBRID_TIME slots: every LSN is a commit hybrid
 * time, so a position means the same on every slot, and the subscriber persists its origin's
 * progress in yb_system.pg_yb_replication_origin_progress, in the transaction that applied it.
 * Exactly-once rests on two things these tests check from the outside: a restarted worker resumes
 * from that row, and the publisher is never told a transaction is confirmed before it commits
 * here.
 *
 * Unless a test needs a key, the subscriber's tables have no primary key, so a transaction
 * applied twice shows as extra rows instead of wedging the worker on a duplicate key.
 */
@RunWith(value = YBTestRunner.class)
public class TestPgSubscriptionHybridTime extends BasePgSubscriptionApplyTest {
  private static final Logger LOG = LoggerFactory.getLogger(TestPgSubscriptionHybridTime.class);

  private static final String PROGRESS_TABLE = "pg_yb_replication_origin_progress";
  // A hybrid time is far above 2^40; a SEQUENCE slot's counter is not.
  private static final BigInteger MIN_HYBRID_TIME_LSN = BigInteger.ONE.shiftLeft(40);

  // The master creates the progress table in the background, and until it exists a worker's
  // commits fail and it retries.  Wait for it so the tests don't run through those retries.
  @Before
  public void waitForProgressTable() throws Exception {
    TestUtils.waitFor(() -> {
      try (Connection conn = ybSystemConn()) {
        scalar(conn, "SELECT count(*) FROM " + PROGRESS_TABLE);
        return true;
      } catch (SQLException e) {
        return false;
      }
    }, TIMEOUT_MS, POLL_INTERVAL_MS);
  }

  // ---------------------------------------------------------------------------
  //  Helpers
  // ---------------------------------------------------------------------------

  private Connection ybSystemConn() throws Exception {
    return getConnectionBuilder().withDatabase("yb_system").connect();
  }

  /** Table t (id, val) keyed on the publisher and keyless on the subscriber, published. */
  private void createKeylessSubscriberTable() throws Exception {
    exec(pubConn, "CREATE TABLE t (id INT PRIMARY KEY, val TEXT)");
    exec(pubConn, "ALTER TABLE t REPLICA IDENTITY FULL");
    exec(subConn, "CREATE TABLE t (id INT, val TEXT)");
  }

  private void insertRows(int from, int to) throws Exception {
    execOnPublisher(String.format(
        "INSERT INTO t SELECT g, 'r' || g FROM generate_series(%d, %d) g", from, to));
  }

  /**
   * Waits until the subscriber's t holds ids 1..n, each exactly once.  Rows, distinct ids and
   * the largest id together say nothing was lost and nothing applied twice.
   */
  private void waitForExactlyOnce(int n) throws Exception {
    String want = n + "/" + n + "/" + n;
    String query = "SELECT count(*) || '/' || count(DISTINCT id) || '/' || coalesce(max(id), 0) "
                   + "FROM t";
    TestUtils.waitFor(() -> want.equals(scalar(subConn, query)), TIMEOUT_MS, POLL_INTERVAL_MS);
    assertEquals("rows/distinct ids/max id on the subscriber", want, scalar(subConn, query));
  }

  private String slotType(String slotName) throws Exception {
    return scalar(pubConn, "SELECT yb_lsn_type FROM pg_replication_slots "
                           + "WHERE slot_name = '" + slotName + "'");
  }

  /** The subscription slot's confirmed_flush_lsn, as a number, or null before any. */
  private BigInteger confirmedFlush() throws Exception {
    String v = scalar(pubConn, "SELECT confirmed_flush_lsn - '0/0' FROM pg_replication_slots "
                               + "WHERE slot_name = '" + SUB_NAME + "'");
    return v == null ? null : new BigInteger(v);
  }

  /** An origin's persisted progress, as a number, or null without a row. */
  private BigInteger originProgress(String originName) throws Exception {
    try (Connection conn = ybSystemConn()) {
      // pg_replication_origin is shared, so yb_system sees the subscriber's origins.
      String v = scalar(conn, "SELECT p.remote_lsn - '0/0' FROM " + PROGRESS_TABLE + " p "
                              + "JOIN pg_replication_origin o USING (roident) "
                              + "WHERE o.roname = '" + originName + "'");
      return v == null ? null : new BigInteger(v);
    }
  }

  /** The apply worker's origin progress, as a number, or null without a row. */
  private BigInteger progressEndLsn() throws Exception {
    return originProgress("pg_" + scalar(subConn, "SELECT oid FROM pg_subscription "
                                                  + "WHERE subname = '" + SUB_NAME + "'"));
  }

  private void stopApplyWorker() throws Exception {
    exec(subConn, "ALTER SUBSCRIPTION " + SUB_NAME + " DISABLE");
    TestUtils.waitFor(() -> !workerAlive(subConn, SUB_NAME), TIMEOUT_MS, POLL_INTERVAL_MS);
  }

  private void startApplyWorker() throws Exception {
    exec(subConn, "ALTER SUBSCRIPTION " + SUB_NAME + " ENABLE");
    TestUtils.waitFor(() -> streamingWorkerAlive(subConn, SUB_NAME),
                      TIMEOUT_MS, POLL_INTERVAL_MS);
  }

  // ---------------------------------------------------------------------------
  //  Tests
  // ---------------------------------------------------------------------------

  /**
   * CREATE SUBSCRIPTION makes HYBRID_TIME slots on the publisher, for the subscription and for a
   * table sync, and what the subscriber confirms there is a hybrid time.  TAP 257 #1, #2, #5.
   */
  @Test
  public void testSlotsAreHybridTime() throws Exception {
    // The subscriber tells a YugabyteDB publisher from its server_version, which every server
    // reports on connect.
    String version = scalar(pubConn, "SHOW server_version");
    assertTrue("server_version " + version + " carries -YB-", version.contains("-YB-"));

    exec(pubConn, "CREATE TABLE t (id INT PRIMARY KEY, val TEXT)");
    exec(pubConn, "ALTER TABLE t REPLICA IDENTITY FULL");
    exec(pubConn, "INSERT INTO t VALUES (1, 'copied')");
    exec(subConn, "CREATE TABLE t (id INT, val TEXT)");
    // Holds the copy, so the tablesync slot is there to look at.  ENABLE ALWAYS because the
    // workers run with session_replication_role = replica.
    exec(subConn, "CREATE FUNCTION hold() RETURNS trigger LANGUAGE plpgsql AS $$ "
                  + "BEGIN PERFORM pg_sleep(15); RETURN NEW; END $$");
    exec(subConn, "CREATE TRIGGER t_hold BEFORE INSERT ON t FOR EACH ROW "
                  + "WHEN (NEW.val = 'copied') EXECUTE FUNCTION hold()");
    exec(subConn, "ALTER TABLE t ENABLE ALWAYS TRIGGER t_hold");
    exec(pubConn, "CREATE PUBLICATION " + PUB_NAME + " FOR TABLE t");
    exec(subConn, createSubscriptionSql(SUB_NAME, PUB_NAME, "copy_data = true"));

    assertEquals("the subscription slot", "HYBRID_TIME", slotType(SUB_NAME));
    String syncSlotTypes = "SELECT string_agg(DISTINCT yb_lsn_type, ',') "
                           + "FROM pg_replication_slots WHERE slot_name LIKE 'pg\\_%\\_sync\\_%'";
    TestUtils.waitFor(() -> scalar(pubConn, syncSlotTypes) != null,
                      TIMEOUT_MS, POLL_INTERVAL_MS);
    assertEquals("the tablesync slot", "HYBRID_TIME", scalar(pubConn, syncSlotTypes));

    waitForTablesReady(1);
    execOnPublisher("INSERT INTO t VALUES (2, 'streamed')");
    waitForExactlyOnce(2);
    TestUtils.waitFor(() -> {
      BigInteger flushed = confirmedFlush();
      return flushed != null && flushed.compareTo(MIN_HYBRID_TIME_LSN) > 0;
    }, TIMEOUT_MS, POLL_INTERVAL_MS);
  }

  /**
   * A slot attached with create_slot = false must be HYBRID_TIME, which is not the publisher's
   * default.  A missing slot still gets the walsender's error.
   */
  @Test
  public void testSequenceSlotRefused() throws Exception {
    List<String> refused = collectPgLogLines(
        "slot \"seq_slot\" cannot be used by a subscription because its LSN type is not HYBRID_TIME");
    List<String> hints = collectPgLogLines("create it with yb_lsn_type => 'HYBRID_TIME'");
    List<String> missing = collectPgLogLines("slot \"no_such_slot\" does not exist");
    createKeylessSubscriberTable();
    execOnPublisher("SELECT pg_create_logical_replication_slot('seq_slot', 'yboutput')");
    assertEquals("the default type", "SEQUENCE", slotType("seq_slot"));
    createPubSubWith("copy_data = false, create_slot = false, slot_name = 'seq_slot'", "t");
    waitForLogLine(refused, "the refusal of the SEQUENCE slot");
    waitForLogLine(hints, "the hint naming yb_lsn_type");

    exec(subConn, "ALTER SUBSCRIPTION " + SUB_NAME + " SET (slot_name = 'no_such_slot')");
    waitForLogLine(missing, "the missing slot error");

    execOnPublisher("SELECT pg_create_logical_replication_slot('ht_slot', 'yboutput', "
                    + "yb_lsn_type => 'HYBRID_TIME')");
    exec(subConn, "ALTER SUBSCRIPTION " + SUB_NAME + " SET (slot_name = 'ht_slot')");
    insertRows(1, 5);
    waitForExactlyOnce(5);
  }

  /**
   * A restarted worker resumes from its progress row, not from what the publisher was told.
   * The worker withholds feedback, so before each restart the slot's confirmed position is behind
   * what was applied, and only the progress row keeps those rows from being applied twice.  The
   * row's position moves forward with each apply.  The slot does move without feedback: the
   * walsender acknowledges the transactions it filters because the worker started past them
   * (AckFilteredOrSkippedTransactions), but never past what was applied.  TAP 206.
   */
  @Test
  public void testRestartResumesFromProgressRow() throws Exception {
    exec(subConn, "ALTER DATABASE " + SUB_DB + " SET yb_test_subscription_skip_feedback = on");
    createKeylessSubscriberTable();
    createPubSub("t");

    insertRows(1, 5);
    waitForExactlyOnce(5);
    BigInteger afterFirst = progressEndLsn();
    assertTrue("progress is recorded with the apply", afterFirst != null);
    assertTrue("the progress row holds a hybrid time: " + afterFirst,
               afterFirst.compareTo(MIN_HYBRID_TIME_LSN) > 0);
    assertTrue("the publisher does not know rows 1..5 were applied",
               confirmedFlush().compareTo(afterFirst) < 0);

    stopApplyWorker();
    insertRows(6, 10);
    startApplyWorker();
    waitForExactlyOnce(10);
    BigInteger afterRestart = progressEndLsn();
    assertTrue("the progress row moves forward: " + afterFirst + " -> " + afterRestart,
               afterRestart.compareTo(afterFirst) > 0);
    assertTrue("the publisher does not know rows 6..10 were applied",
               confirmedFlush().compareTo(afterRestart) < 0);

    stopApplyWorker();
    startApplyWorker();
    insertRows(11, 12);
    waitForExactlyOnce(12);
    BigInteger afterSecond = progressEndLsn();
    assertTrue("progress moves past the second restart",
               afterSecond.compareTo(afterRestart) > 0);
    assertTrue("the slot is never confirmed past what was applied",
               confirmedFlush().compareTo(afterSecond) <= 0);
  }

  /**
   * The publisher is never told a transaction is confirmed before it commits here.  Every record
   * of a transaction from a HYBRID_TIME slot carries the transaction's commit LSN, so confirming
   * one received record would confirm all of it.  The worker is held near the end of a
   * transaction large enough to arrive over many reads, between which it sends feedback; a
   * kill there then must resend the transaction, and it is applied once.  TAP 257 #6, #7.
   */
  @Test
  public void testFeedbackNotPastTransactionBeingReceived() throws Exception {
    final int bigRows = 20000;
    createKeylessSubscriberTable();
    exec(subConn, "CREATE FUNCTION hold() RETURNS trigger LANGUAGE plpgsql AS $$ "
                  + "BEGIN PERFORM pg_sleep(20); RETURN NEW; END $$");
    exec(subConn, "CREATE TRIGGER t_hold BEFORE INSERT ON t FOR EACH ROW "
                  + "WHEN (NEW.id = " + (bigRows - 10) + ") EXECUTE FUNCTION hold()");
    exec(subConn, "ALTER TABLE t DISABLE TRIGGER t_hold");
    createPubSub("t");

    insertRows(bigRows + 1, bigRows + 5);
    TestUtils.waitFor(() -> "5".equals(scalar(subConn, "SELECT count(*) FROM t")),
                      TIMEOUT_MS, POLL_INTERVAL_MS);
    BigInteger progressBefore = progressEndLsn();

    exec(subConn, "ALTER TABLE t ENABLE ALWAYS TRIGGER t_hold");
    insertRows(1, bigRows);
    TestUtils.waitFor(() -> "1".equals(scalar(subConn,
        "SELECT count(*) FROM pg_stat_activity WHERE backend_type = "
        + "'logical replication apply worker' AND wait_event = 'PgSleep'")),
        TIMEOUT_MS, POLL_INTERVAL_MS);
    // Feedback is processed while the worker is held; stay below wal_sender_timeout.  Until the
    // transaction arrived, the slot may have been confirmed up to a keepalive's position, so the
    // check is against the transaction's own commit position, known once it is applied.
    BigInteger heldFlush = BigInteger.ZERO;
    for (int i = 0; i < 6; i++) {
      Thread.sleep(1000);
      heldFlush = heldFlush.max(confirmedFlush());
      assertEquals("nothing of the held transaction is applied",
                   progressBefore, progressEndLsn());
    }

    // Kill first: a DISABLE TRIGGER could wait on the held transaction's lock.  A restarted
    // worker that reaches the trigger first only waits out the hold once more.
    int pid = applyWorkerPid(subConn, SUB_NAME);
    exec(subConn, "SELECT pg_terminate_backend(" + pid + ")");
    exec(subConn, "ALTER TABLE t DISABLE TRIGGER t_hold");
    String counts = "SELECT count(*) || '/' || count(DISTINCT id) FROM t";
    String want = (bigRows + 5) + "/" + (bigRows + 5);
    TestUtils.waitFor(() -> want.equals(scalar(subConn, counts)), TIMEOUT_MS, POLL_INTERVAL_MS);
    assertEquals("the transaction is resent after the kill and applied once",
                 want, scalar(subConn, counts));

    // The progress row ends one past the commit hybrid time; a confirmed position at the commit
    // already acknowledges the transaction.
    BigInteger bigCommit = progressEndLsn().subtract(BigInteger.ONE);
    LOG.info("before {}, confirmed while held {}, held transaction's commit {}",
             progressBefore, heldFlush, bigCommit);
    assertTrue("confirmed " + heldFlush + " while the transaction committing at " + bigCommit
               + " was held", heldFlush.compareTo(bigCommit) < 0);
  }

  /**
   * With feedback on and a steady stream of commits, the slot's confirmed position never passes
   * the subscriber's progress row.  The confirmed position is read before the progress row, and
   * both only grow, so a pair read this way can only understate the progress.  TAP 257.
   */
  @Test
  public void testConfirmedFlushNeverPassesProgress() throws Exception {
    createKeylessSubscriberTable();
    createPubSub("t");

    BigInteger slotStart = confirmedFlush();
    List<String> violations = new ArrayList<>();
    int next = 1;
    long deadline = System.currentTimeMillis() + 30000;
    int samples = 0;
    while (System.currentTimeMillis() < deadline) {
      insertRows(next, next + 9);
      next += 10;
      BigInteger flushed = confirmedFlush();
      BigInteger progress = progressEndLsn();
      samples++;
      // Before the first apply the slot is still at its creation position.
      if (progress == null ? !flushed.equals(slotStart) : flushed.compareTo(progress) > 0)
        violations.add("confirmed " + flushed + " > progress " + progress);
    }
    waitForExactlyOnce(next - 1);
    // And once the stream is idle.
    for (int i = 0; i < 10; i++) {
      Thread.sleep(1000);
      BigInteger flushed = confirmedFlush();
      BigInteger progress = progressEndLsn();
      samples++;
      if (flushed.compareTo(progress) > 0)
        violations.add("idle: confirmed " + flushed + " > progress " + progress);
    }
    LOG.info("{} samples, {} violations", samples, violations.size());
    assertTrue("confirmed_flush_lsn passed the progress row: " + violations,
               violations.isEmpty());
  }

  /**
   * A table copied with copy_data reaches READY while nothing is written to the publisher: the
   * apply worker can only move it past its sync point on a position the publisher sends with no
   * transaction to carry it.  Then streaming applies each row once.
   */
  @Test
  public void testTableReadyWithIdlePublisher() throws Exception {
    createKeylessSubscriberTable();
    insertRows(1, 100);
    createPubSubWith("copy_data = true", "t");
    waitForExactlyOnce(100);

    insertRows(101, 110);
    waitForExactlyOnce(110);
  }

  /**
   * A table sync that fails after its copy resumes from FINISHEDCOPY at the copy's position, which
   * its origin persisted before the copy: S + 1 for a snapshot at hybrid time S, where a
   * transaction committed at S ends.  Starting from 0 instead, the resumed
   * sync could finish at or below S and leave the apply worker a transaction the copy already
   * holds.  A transaction exactly at S cannot be arranged from here, so this checks the recorded
   * position and that the resumed sync loses and duplicates nothing.
   */
  @Test
  public void testTableSyncResumesFromCopyPosition() throws Exception {
    exec(pubConn, "CREATE TABLE t (id INT PRIMARY KEY, val TEXT)");
    exec(pubConn, "ALTER TABLE t REPLICA IDENTITY FULL");
    exec(pubConn, "INSERT INTO t VALUES (1, 'copied')");
    // Keyless, with a unique val: the blocker fails the catch-up after the copy.
    exec(subConn, "CREATE TABLE t (id INT, val TEXT UNIQUE)");
    exec(subConn, "INSERT INTO t VALUES (0, 'blocker')");
    // Holds the copy so a commit can land after its snapshot.  ENABLE ALWAYS because the workers
    // run with session_replication_role = replica.
    exec(subConn, "CREATE FUNCTION hold() RETURNS trigger LANGUAGE plpgsql AS $$ "
                  + "BEGIN PERFORM pg_sleep(10); RETURN NEW; END $$");
    exec(subConn, "CREATE TRIGGER t_hold BEFORE INSERT ON t FOR EACH ROW "
                  + "WHEN (NEW.val = 'copied') EXECUTE FUNCTION hold()");
    exec(subConn, "ALTER TABLE t ENABLE ALWAYS TRIGGER t_hold");
    exec(pubConn, "CREATE PUBLICATION " + PUB_NAME + " FOR TABLE t");
    exec(subConn, createSubscriptionSql(SUB_NAME, PUB_NAME, "copy_data = true"));

    // The copy is held in the trigger, so its snapshot is fixed: this commits after it.  (The
    // sync slot shows in pg_replication_slots before its snapshot is taken.)
    TestUtils.waitFor(() -> "1".equals(scalar(subConn, "SELECT count(*) FROM pg_stat_activity "
                                                       + "WHERE backend_type = 'logical "
                                                       + "replication tablesync worker' "
                                                       + "AND wait_event = 'PgSleep'")),
                      TIMEOUT_MS, POLL_INTERVAL_MS);
    execOnPublisher("INSERT INTO t VALUES (2, 'blocker')");

    // The copy commits, then the catch-up fails on the blocker, again on every retry.
    TestUtils.waitFor(() -> {
      String errors = scalar(subConn, "SELECT sync_table_error_count "
                                      + "FROM pg_stat_subscription_stats "
                                      + "WHERE subname = '" + SUB_NAME + "'");
      return "f".equals(scalar(subConn, "SELECT srsubstate FROM pg_subscription_rel"))
          && errors != null && Long.parseLong(errors) > 0;
    }, TIMEOUT_MS, POLL_INTERVAL_MS);
    String relid = scalar(subConn, "SELECT 't'::regclass::oid");
    String subid = scalar(subConn, "SELECT oid FROM pg_subscription "
                                   + "WHERE subname = '" + SUB_NAME + "'");
    BigInteger copyEnd = originProgress("pg_" + subid + "_" + relid);
    assertTrue("the copy records its position: " + copyEnd,
               copyEnd != null && copyEnd.compareTo(MIN_HYBRID_TIME_LSN) > 0);

    exec(subConn, "DELETE FROM t WHERE id = 0");
    waitForTablesReady(1);
    execOnPublisher("INSERT INTO t VALUES (3, 'streamed')");
    waitForExactlyOnce(3);
  }
}
