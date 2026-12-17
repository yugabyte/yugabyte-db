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
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;

import org.junit.Test;
import org.junit.runner.RunWith;
import org.yb.YBTestRunner;

/**
 * Apply batching: remote transactions grouped into one local transaction, a failed batch applied
 * again in smaller ones, and the rows a batch's lookups missed.
 */
@RunWith(value = YBTestRunner.class)
public class TestPgSubscriptionApplyBatching extends BasePgSubscriptionApplyBatchTest {

  /** A backlog of single-row transactions is applied in far fewer local transactions. */
  @Test
  public void testBacklogIsGrouped() throws Exception {
    createBatchTable("t");
    createPubSub("t");

    disableSubscription();
    insertEach("t", 1, 100);
    enableSubscription();

    waitForRowCount("t", 100);
    int localTxns = localTxnCount("t", "true");
    assertTrue("100 remote transactions in " + localTxns + " local ones", localTxns < 50);
  }

  /**
   * A conflict inside a batch.  The batch fails at its commit, away from the change that caused
   * it, so the worker applies the transactions again in smaller batches until the failing one is
   * first after a restart and applied unbuffered.  Only that failure counts as an apply error and
   * disables the subscription; every transaction before it is applied once.
   */
  @Test
  public void testConflictInBatchDisablesAtTheFailingTransaction() throws Exception {
    exec(pubConn, "CREATE TABLE t (id INT PRIMARY KEY, val TEXT)");
    exec(subConn, "CREATE TABLE t (id INT PRIMARY KEY, val TEXT)");
    exec(pubConn, "ALTER TABLE t REPLICA IDENTITY DEFAULT");
    exec(subConn, "ALTER TABLE t REPLICA IDENTITY DEFAULT");
    createPubSubWith("copy_data = false, disable_on_error = true", "t");

    disableSubscription();
    exec(subConn, "INSERT INTO t VALUES (10, 'local')");
    insertEach("t", 1, 20);
    enableSubscription();

    waitForSubscriberValue(
        "SELECT subenabled FROM pg_subscription WHERE subname = '" + SUB_NAME + "'", "f");

    List<List<String>> expected = new ArrayList<>();
    for (int id = 1; id <= 9; id++) {
      expected.add(row(String.valueOf(id), "v" + id));
    }
    expected.add(row("10", "local"));
    waitForRows("SELECT id, val FROM t", expected);
    assertEquals("apply errors", 1L, applyErrorCount());
  }

  /**
   * A local session inserts a row after the batch's read point, and a later remote transaction
   * of the same batch updates it.  The batch's lookup misses the row; locking the missed key at
   * commit conflicts with the local insert, the batch is applied again, and the retry finds the
   * row.  The secondary index makes the UPDATE read its local row rather than write it blind.
   */
  @Test
  public void testRowInsertedAfterReadPointIsFound() throws Exception {
    exec(pubConn, "CREATE TABLE t (id INT PRIMARY KEY, val TEXT)");
    exec(subConn, "CREATE TABLE t (id INT PRIMARY KEY, val TEXT)");
    exec(subConn, "CREATE INDEX t_val ON t (val)");
    exec(pubConn, "ALTER TABLE t REPLICA IDENTITY DEFAULT");
    exec(subConn, "ALTER TABLE t REPLICA IDENTITY DEFAULT");
    // Before the subscription, so the subscriber does not have it.
    exec(pubConn, "INSERT INTO t VALUES (1, 'old')");
    createGate();
    createPubSub("t", "gate");
    warmUp(4);

    List<String> retried = collectPgLogLines("again, in batches from one transaction");
    try (Connection lockConn = holdGate(1)) {
      execOnPublisher("UPDATE t SET val = 'remote' WHERE id = 1");
      waitForGateHeld();
      exec(subConn, "INSERT INTO t VALUES (1, 'local')");
    }

    waitForRows("SELECT id, val FROM t", Arrays.asList(row("1", "remote")));
    waitForLogLine(retried, "the batch applied again after the missed row was written");
    assertEquals("apply errors", 0L, applyErrorCount());
  }

  /**
   * The same on a table without a primary key, where a missed row cannot be locked: the batch
   * ends after the transaction whose lookup missed, so the next remote transaction reads at a new
   * read point and finds its row.  The first miss stands, as it would for one unbatched
   * transaction at REPEATABLE READ whose snapshot predates the local insert.
   */
  @Test
  public void testMissWithoutPrimaryKeyEndsTheBatch() throws Exception {
    exec(pubConn, "CREATE TABLE u (id INT, val TEXT)");
    exec(subConn, "CREATE TABLE u (id INT, val TEXT)");
    exec(pubConn, "ALTER TABLE u REPLICA IDENTITY FULL");
    exec(subConn, "ALTER TABLE u REPLICA IDENTITY FULL");
    // Before the subscription, so the subscriber does not have them.
    exec(pubConn, "INSERT INTO u VALUES (1, 'old'), (2, 'old')");
    createGate();
    createPubSub("u", "gate");
    warmUp(4);

    try (Connection lockConn = holdGate(1)) {
      execOnPublisher("UPDATE u SET val = 'new' WHERE id = 1");
      execOnPublisher("UPDATE u SET val = 'new' WHERE id = 2");
      waitForGateHeld();
      // As the publisher had them, so that a REPLICA IDENTITY FULL lookup matches.
      exec(subConn, "INSERT INTO u VALUES (1, 'old'), (2, 'old')");
    }

    waitForRows("SELECT id, val FROM u", Arrays.asList(row("1", "old"), row("2", "new")));
    assertEquals("apply errors", 0L, applyErrorCount());
  }
}
