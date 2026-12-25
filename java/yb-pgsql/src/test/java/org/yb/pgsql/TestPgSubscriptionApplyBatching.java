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

import java.util.ArrayList;
import java.util.List;

import org.junit.Test;
import org.junit.runner.RunWith;
import org.yb.YBTestRunner;

/**
 * Apply batching: remote transactions grouped into one local transaction, a failed batch applied
 * again in smaller ones, and deferred checks ending a batch.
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
   * A conflict inside a batch.  The batch fails at its commit, where no one remote transaction
   * can be named, so the worker exits and applies the transactions again in smaller batches until
   * the failing one is applied alone.  Only that failure counts as an apply error and disables the
   * subscription; every transaction before it is applied once.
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
   * A remote transaction that leaves deferred trigger events ends its batch, so its checks run at
   * its own commit as upstream runs them.
   */
  @Test
  public void testDeferredChecksEndTheBatch() throws Exception {
    assertEquals("local transactions", 20, applyBacklogWithDeferredTrigger());
  }
}
