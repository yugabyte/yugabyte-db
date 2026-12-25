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

import java.util.ArrayList;
import java.util.List;

import org.junit.Test;
import org.junit.runner.RunWith;
import org.yb.YBTestRunner;

/**
 * Buffered apply (yb_subscription_apply_buffer_writes): the writes of a remote transaction leave
 * together at its commit, so a conflict in them is raised there.  TestPgSubscriptionSkipTransaction
 * covers SKIP of such a transaction.
 */
@RunWith(value = YBTestRunner.class)
public class TestPgSubscriptionApplyBuffered extends BasePgSubscriptionApplyTest {

  private void createTable(String table) throws Exception {
    exec(pubConn, "CREATE TABLE " + table + " (id INT PRIMARY KEY, val TEXT)");
    exec(subConn, "CREATE TABLE " + table + " (id INT PRIMARY KEY, val TEXT)");
    exec(pubConn, "ALTER TABLE " + table + " REPLICA IDENTITY DEFAULT");
    exec(subConn, "ALTER TABLE " + table + " REPLICA IDENTITY DEFAULT");
  }

  /**
   * A remote transaction of many rows, one of which conflicts with a local row.  The conflict
   * fails that transaction at its commit: none of its rows land, the transaction before it is
   * applied, disable_on_error stops the subscription there and the error is counted once.
   */
  @Test
  public void testConflictFailsItsTransaction() throws Exception {
    createTable("t");
    createPubSubWith("copy_data = false, disable_on_error = true", "t");

    exec(subConn, "INSERT INTO t VALUES (10, 'local')");
    execOnPublisher("INSERT INTO t SELECT g, 'v' || g FROM generate_series(1, 5) g");
    execOnPublisher("INSERT INTO t SELECT g, 'v' || g FROM generate_series(6, 15) g");
    execOnPublisher("INSERT INTO t VALUES (16, 'v16')");

    waitForSubscriberValue(
        "SELECT subenabled FROM pg_subscription WHERE subname = '" + SUB_NAME + "'", "f");

    List<List<String>> expected = new ArrayList<>();
    for (int id = 1; id <= 5; id++) {
      expected.add(row(String.valueOf(id), "v" + id));
    }
    expected.add(row("10", "local"));
    waitForRows("SELECT id, val FROM t", expected);
    assertEquals("apply errors", 1L, applyErrorCount());
  }

  /** A transaction touching several tables, with updates and deletes, applies as a whole. */
  @Test
  public void testMixedTransactionApplies() throws Exception {
    createTable("a");
    createTable("b");
    // createPubSub() copies no data, so the rows are written once the subscription streams.
    createPubSub("a", "b");
    execOnPublisher("INSERT INTO a SELECT g, 'old' FROM generate_series(1, 100) g");
    waitForRowCount("a", 100);

    exec(pubConn, "BEGIN");
    exec(pubConn, "UPDATE a SET val = 'new' WHERE id <= 50");
    exec(pubConn, "DELETE FROM a WHERE id > 90");
    exec(pubConn, "INSERT INTO b SELECT g, 'b' FROM generate_series(1, 200) g");
    exec(pubConn, "UPDATE b SET val = 'b2' WHERE id % 2 = 0");
    exec(pubConn, "COMMIT");

    waitForSubscriberValue("SELECT count(*) FROM b WHERE val = 'b2'", "100");
    assertEquals("a after the transaction", "50 40",
                 scalar(subConn, "SELECT count(*) FILTER (WHERE val = 'new') || ' ' || "
                                 + "count(*) FILTER (WHERE val = 'old') FROM a"));
    assertEquals("b after the transaction", "200", scalar(subConn, "SELECT count(*) FROM b"));
  }
}
