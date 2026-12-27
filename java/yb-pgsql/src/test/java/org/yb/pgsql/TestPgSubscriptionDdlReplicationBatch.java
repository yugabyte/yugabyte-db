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
 * DDL in a backlog the apply worker applies in batches.  A DDL never joins a batch of other
 * transactions, and the transactions around it are still batched.
 */
@RunWith(value = YBTestRunner.class)
public class TestPgSubscriptionDdlReplicationBatch extends BasePgSubscriptionDdlReplicationTest {

  /** The ids of t applied in the same local transaction as id. */
  private String idsAppliedWith(int id) throws Exception {
    return scalar(subConn, "SELECT string_agg(id::text, ',' ORDER BY id) FROM t "
                           + "WHERE applied_at = (SELECT applied_at FROM t WHERE id = " + id + ")");
  }

  @Test
  public void testDdlInBacklog() throws Exception {
    createBatchTable("t");
    createAllTablesPubSub("copy_data = false");

    disableSubscription();
    insertEach("t", 1, 40);
    // A DDL first in its transaction, one after a row of it, and one on its own.
    execInTransaction("ALTER TABLE t ADD COLUMN a INT", "INSERT INTO t VALUES (41, 'v41', 1)");
    insertEach("t", 42, 80);
    execInTransaction("INSERT INTO t VALUES (81, 'v81', 2)", "ALTER TABLE t ADD COLUMN b INT",
                      "INSERT INTO t VALUES (82, 'v82', 3, 4)");
    insertEach("t", 83, 120);
    execOnPublisher("CREATE INDEX t_val ON t (val)");
    insertEach("t", 121, 160);
    enableSubscription();
    waitForCatchup();

    waitForRowCount("t", 160);
    assertEquals("a", "41:1,81:2,82:3",
                 scalar(subConn, "SELECT string_agg(id || ':' || a, ',' ORDER BY id) FROM t "
                                 + "WHERE a IS NOT NULL"));
    assertEquals("b", "82:4",
                 scalar(subConn, "SELECT string_agg(id || ':' || b, ',') FROM t "
                                 + "WHERE b IS NOT NULL"));
    assertEquals("rows in the index", "160",
                 scalar(subConn, "/*+ IndexOnlyScan(t t_val) */ SELECT count(val) FROM t "
                                 + "WHERE val >= ''"));
    assertEquals("a DDL that starts its transaction is applied alone", "41", idsAppliedWith(41));
    assertTrue("a DDL ends the batch its transaction is in",
               idsAppliedWith(82).endsWith("81,82"));
    int localTxns = localTxnCount("t", "true");
    assertTrue("160 rows in " + localTxns + " local transactions", localTxns < 100);
    assertEquals("DDLs run", 3, replicatedDdlCount());
    assertEquals("apply errors", 0L, applyErrorCount());
  }

  /** Transactions before a failing DDL are applied once, and only the DDL counts as an error. */
  @Test
  public void testFailedDdlInBacklog() throws Exception {
    createBatchTable("t");
    createAllTablesPubSub("copy_data = false, disable_on_error = true");

    exec(subConn, "ALTER TABLE t ADD COLUMN a TEXT");
    disableSubscription();
    insertEach("t", 1, 20);
    execInTransaction("INSERT INTO t VALUES (21, 'v21')", "ALTER TABLE t ADD COLUMN a INT",
                      "INSERT INTO t VALUES (22, 'v22', 1)");
    insertEach("t", 23, 30);
    enableSubscription();

    waitForDisabled();
    List<List<String>> expected = new ArrayList<>();
    for (int id = 1; id <= 20; id++) {
      expected.add(row(String.valueOf(id)));
    }
    waitForRows("SELECT id FROM t", expected);
    assertEquals("apply errors", 1L, applyErrorCount());
    assertEquals("DDLs run", 0, replicatedDdlCount());

    exec(subConn, "ALTER TABLE t DROP COLUMN a");
    enableSubscription();
    waitForCatchup();
    waitForRowCount("t", 30);
    assertEquals("DDLs run", 1, replicatedDdlCount());
  }

  /**
   * An index built in the middle of a transaction, after a local session committed a row the
   * transaction's own reads do not see.
   */
  @Test
  public void testIndexHasRowsCommittedDuringItsTransaction() throws Exception {
    execOnBoth("CREATE TABLE t (id INT PRIMARY KEY, val TEXT)");
    createGate();
    // What the applying transaction sees of t goes into the row it inserts.  The apply worker runs
    // triggers with an empty search_path.
    exec(subConn, "CREATE FUNCTION t_seen() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN "
                  + "NEW.val := 'sees ' || (SELECT count(*) FROM public.t); RETURN NEW; END $$");
    exec(subConn, "CREATE TRIGGER t_seen BEFORE INSERT ON t FOR EACH ROW "
                  + "EXECUTE FUNCTION t_seen()");
    exec(subConn, "ALTER TABLE t ENABLE REPLICA TRIGGER t_seen");
    createAllTablesPubSub("copy_data = false");
    warmUp(4);

    try (Connection lockConn = getConnectionBuilder().withDatabase(SUB_DB).connect()) {
      exec(lockConn, "SELECT pg_advisory_lock(" + GATE_LOCK_KEY + ")");
      execInTransaction("INSERT INTO gate VALUES (1)", "INSERT INTO t VALUES (1, 'remote')",
                        "CREATE INDEX t_val ON t (val)");
      waitForGateHeld();
      exec(subConn, "INSERT INTO t VALUES (2, 'local')");
    }
    waitForCatchup();
    List<List<String>> rows = Arrays.asList(row("sees 0"), row("local"));
    waitForRows("/*+ SeqScan(t) */ SELECT val FROM t", rows);
    waitForRows("/*+ IndexOnlyScan(t t_val) */ SELECT val FROM t WHERE val >= ''", rows);
  }
}
