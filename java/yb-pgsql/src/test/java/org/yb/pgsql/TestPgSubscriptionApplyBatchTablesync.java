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

import org.junit.Test;
import org.junit.runner.RunWith;
import org.yb.YBTestRunner;

/**
 * No transaction is buffered while a table of the subscription is being synchronized.  A failed
 * buffered transaction exits the apply worker, which stops its tablesync workers, and an
 * interrupted copy is emptied and started again; without buffering, only a real apply error can
 * do that, as without batching.
 */
@RunWith(value = YBTestRunner.class)
public class TestPgSubscriptionApplyBatchTablesync extends BasePgSubscriptionApplyBatchTest {

  @Test
  public void testNoBatchingWhileATableSyncs() throws Exception {
    createBatchTable("r");
    createGate();
    createPubSub("r", "gate");
    warmUp(4);

    // s's copy is held in its 'slow' row for long enough to apply a backlog to r meanwhile.
    exec(pubConn, "CREATE TABLE s (id INT PRIMARY KEY, val TEXT)");
    exec(pubConn, "ALTER TABLE s REPLICA IDENTITY DEFAULT");
    exec(pubConn, "INSERT INTO s VALUES (1, 'a'), (2, 'slow'), (3, 'b')");
    exec(subConn, "CREATE TABLE s (id INT PRIMARY KEY, val TEXT)");
    exec(subConn, "ALTER TABLE s REPLICA IDENTITY DEFAULT");
    exec(subConn, "CREATE FUNCTION s_hold() RETURNS trigger LANGUAGE plpgsql AS $$ "
                  + "BEGIN PERFORM pg_sleep(15); RETURN NEW; END $$");
    exec(subConn, "CREATE TRIGGER s_hold BEFORE INSERT ON s FOR EACH ROW "
                  + "WHEN (NEW.val = 'slow') EXECUTE FUNCTION s_hold()");
    exec(subConn, "ALTER TABLE s ENABLE ALWAYS TRIGGER s_hold");
    exec(pubConn, "ALTER PUBLICATION " + PUB_NAME + " ADD TABLE s");
    exec(subConn, "ALTER SUBSCRIPTION " + SUB_NAME
                  + " REFRESH PUBLICATION WITH (copy_data = true)");
    waitForSubscriberValue(
        "SELECT count(*) FROM pg_stat_activity a JOIN pg_stat_subscription s ON a.pid = s.pid "
        + "WHERE s.subname = '" + SUB_NAME + "' AND s.relid IS NOT NULL "
        + "AND a.wait_event = 'PgSleep'", "1");

    try (Connection lockConn = holdGate(1)) {
      insertEach("r", 1, 20);
      waitForGateHeld();
    }
    waitForRowCount("r", 20);
    assertEquals("s is still being copied", "1", scalar(subConn,
        "SELECT count(*) FROM pg_subscription_rel WHERE srrelid = 's'::regclass "
        + "AND srsubstate <> 'r'"));
    assertEquals("local transactions while s syncs", 20, localTxnCount("r", "id <= 20"));

    waitForTablesReady(3);
    assertEquals("s copied once", "3", scalar(subConn, "SELECT count(*) FROM s"));

    try (Connection lockConn = holdGate(2)) {
      insertEach("r", 21, 40);
      waitForGateHeld();
    }
    waitForRowCount("r", 40);
    int localTxns = localTxnCount("r", "id > 20");
    assertTrue("20 remote transactions after s is ready in " + localTxns + " local ones",
               localTxns < 20);
    assertEquals("apply errors", 0L, applyErrorCount());
  }
}
