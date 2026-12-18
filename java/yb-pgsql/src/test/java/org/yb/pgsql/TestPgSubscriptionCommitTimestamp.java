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

import java.util.Arrays;
import java.util.Collections;
import java.util.List;
import java.util.Map;

import org.junit.Test;
import org.junit.runner.RunWith;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;
import org.yb.YBParameterizedTestRunner;
import org.yb.client.TestUtils;

/**
 * Applying UPDATEs and DELETEs with track_commit_timestamp on.
 *
 * Before applying an UPDATE or DELETE to a row it found, the apply worker asks
 * GetTupleTransactionInfo for the origin of the transaction that wrote the
 * local row, and reports update_origin_differs or delete_origin_differs when it
 * is not the subscription's.  A DocDB row has no xmin: what reads as one is the
 * length header of the tuple the row was formed into, shifted left by two.
 * Looked up as a transaction, that finds whatever local transaction happens to
 * have that number.
 *
 * The test commits local transactions, which have no origin, up to a chosen
 * number T, and sizes the replicated rows so the tuple formed from each local
 * row reads as T.  The worker must not report a conflict for them.
 *
 * In a class of its own because the setting can only be changed at server
 * start.
 */
@RunWith(value = YBParameterizedTestRunner.class)
public class TestPgSubscriptionCommitTimestamp extends BasePgSubscriptionApplyTest {
  private static final Logger LOG =
      LoggerFactory.getLogger(TestPgSubscriptionCommitTimestamp.class);

  public TestPgSubscriptionCommitTimestamp(String replicaIdentity) {
    super(replicaIdentity);
  }

  /**
   * Smallest transaction number this test aims at: the tuple of an (int, text)
   * row whose text needs a 4-byte varlena header, that is longer than 126
   * bytes, is 24 bytes of header, 4 of int, 4 of varlena header and the text,
   * and 4 * (32 + 127) = 636.
   */
  private static final long MIN_TARGET_XID = 636;

  @Override
  protected Map<String, String> getTServerFlags() {
    Map<String, String> flagMap = super.getTServerFlags();
    appendToYsqlPgConf(flagMap, "track_commit_timestamp=on");
    return flagMap;
  }

  /**
   * Commits one local transaction and returns its number.  Only a transaction
   * that writes a temporary table gets a commit timestamp: a YB transaction
   * records none, though txid_current() gives it a number too.
   */
  private long burn() throws Exception {
    return Long.parseLong(scalar(subConn, "INSERT INTO burn VALUES (1) RETURNING txid_current()"));
  }

  /**
   * Covers the three places the worker asks: an UPDATE and a DELETE on a plain
   * table, and an UPDATE routed through a partitioned one.
   */
  @Test
  public void testNoOriginReportsForYbRows() throws Exception {
    assertEquals("on", scalar(subConn, "SHOW track_commit_timestamp"));

    // Commit local transactions up to the target, each in its own autocommit
    // statement, so the target has a commit timestamp and no origin.
    exec(subConn, "CREATE TEMP TABLE burn (i int)");
    long first = burn();
    long target = Math.max(MIN_TARGET_XID, (first / 4 + 1) * 4);
    for (long x = first; x <= target; ) {
      long next = burn();
      assertTrue("transaction numbers did not advance past " + x, next > x);
      x = next;
    }
    assertEquals("the target must be a committed local transaction, with no origin",
                 "0", scalar(subConn, "SELECT roident FROM pg_xact_commit_timestamp_origin('"
                                      + target + "'::xid) WHERE timestamp IS NOT NULL"));
    String text = "repeat('x', " + (target / 4 - 32) + ")";
    LOG.info("Rows sized to read as transaction {} (first was {})", target, first);

    // The subscriber-only indexes make the worker read the local row.  Without
    // an index, trigger or CHECK it writes the change unread, and checks a copy
    // of the replicated tuple instead of a stored row.
    exec(pubConn, "CREATE TABLE t (id INT PRIMARY KEY, val TEXT)");
    exec(subConn, "CREATE TABLE t (id INT PRIMARY KEY, val TEXT)");
    exec(subConn, "CREATE INDEX t_val ON t (val)");
    exec(pubConn, "ALTER TABLE t REPLICA IDENTITY " + replicaIdentity);
    exec(subConn, "ALTER TABLE t REPLICA IDENTITY " + replicaIdentity);

    exec(pubConn, "CREATE TABLE pt (a INT PRIMARY KEY, b TEXT)");
    exec(pubConn, "ALTER TABLE pt REPLICA IDENTITY " + replicaIdentity);
    exec(subConn, "CREATE TABLE pt (a INT NOT NULL, b TEXT, PRIMARY KEY (a)) "
                  + "PARTITION BY LIST (a)");
    exec(subConn, "CREATE TABLE pt_1 PARTITION OF pt DEFAULT");
    exec(subConn, "CREATE INDEX pt_b ON pt (b)");

    List<String> conflicts = collectPgLogLines("conflict=");
    List<String> sentinel = collectPgLogLines("commit-timestamp test sentinel");
    createPubSub("t", "pt");

    execOnPublisher("INSERT INTO t VALUES (1, " + text + "), (2, " + text + ")");
    execOnPublisher("INSERT INTO pt VALUES (1, " + text + ")");
    waitForRowCount("t", 2);
    waitForRowCount("pt", 1);

    execOnPublisher("UPDATE t SET val = 'a' WHERE id = 1");
    waitForRows("SELECT id, val FROM t ORDER BY id",
                Arrays.asList(row("1", "a"),
                              row("2", scalar(pubConn, "SELECT " + text))));

    execOnPublisher("DELETE FROM t WHERE id = 2");
    waitForRows("SELECT id, val FROM t ORDER BY id",
                Collections.singletonList(row("1", "a")));

    execOnPublisher("UPDATE pt SET b = 'b' WHERE a = 1");
    waitForRows("SELECT a, b FROM pt",
                Collections.singletonList(row("1", "b")));

    // A report is logged before its change is applied; once a line logged
    // after the last change has arrived, so has any report.
    exec(subConn, "DO $$BEGIN RAISE LOG 'commit-timestamp test sentinel'; END$$");
    TestUtils.waitFor(() -> !sentinel.isEmpty(), TIMEOUT_MS, POLL_INTERVAL_MS);
    synchronized (conflicts) {
      assertEquals("the apply worker must not report a conflict from a YB row's "
                   + "tuple length read as a transaction",
                   "[]", conflicts.toString());
    }
  }
}
