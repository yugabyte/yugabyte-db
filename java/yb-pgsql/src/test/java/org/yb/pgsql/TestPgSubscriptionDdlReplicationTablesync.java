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
import java.util.List;

import org.junit.Test;
import org.junit.runner.RunWith;
import org.yb.YBTestRunner;
import org.yb.client.TestUtils;
import org.yb.util.BuildTypeUtil;

/**
 * Replayed DDL and initial table synchronization.  yb.orig.251_ddl_replication_tablesync.pl covers
 * a DDL on either side of a copy's snapshot.
 */
@RunWith(value = YBTestRunner.class)
public class TestPgSubscriptionDdlReplicationTablesync
    extends BasePgSubscriptionDdlReplicationTest {

  /**
   * A copy waits until the apply worker has passed its snapshot, and the table's catch-up and its
   * switch to READY wait for a position too.  An idle publisher has to be asked for each.
   */
  @Test
  public void testCopyFromIdlePublisher() throws Exception {
    execOnBoth("CREATE TABLE s (id INT PRIMARY KEY)");
    execOnPublisher("INSERT INTO s VALUES (1), (2)");
    long start = System.currentTimeMillis();
    createAllTablesPubSub("copy_data = true");
    long elapsedMs = System.currentTimeMillis() - start;
    waitForRows("SELECT id FROM s", Arrays.asList(row("1"), row("2")));
    // Less than wal_sender_timeout / 2, when a keepalive would tell the position anyway.
    assertTrue("the copy took " + elapsedMs + " ms",
               elapsedMs < BuildTypeUtil.adjustTimeout(25000));
  }

  /**
   * The apply worker is killed while a DDL waits for a copy.  The copy ends with it and starts over
   * from a later snapshot, on whichever side of the DDL that falls.
   */
  @Test
  public void testApplyWorkerRestartsWhileDdlWaitsForCopy() throws Exception {
    execOnBoth("CREATE TABLE s (id INT PRIMARY KEY, val TEXT)");
    execOnPublisher("INSERT INTO s VALUES (1, 'a'), (2, 'slow'), (3, 'b')");
    exec(subConn, "CREATE FUNCTION s_hold() RETURNS trigger LANGUAGE plpgsql AS $$ "
                  + "BEGIN PERFORM pg_advisory_xact_lock(" + GATE_LOCK_KEY + "); "
                  + "RETURN NEW; END $$");
    exec(subConn, "CREATE TRIGGER s_hold BEFORE INSERT ON s FOR EACH ROW "
                  + "WHEN (NEW.val = 'slow') EXECUTE FUNCTION s_hold()");
    exec(subConn, "ALTER TABLE s ENABLE ALWAYS TRIGGER s_hold");
    List<String> waits =
        collectPgLogLines("waits for table synchronization before a replicated DDL");

    exec(subConn, "SELECT pg_advisory_lock(" + GATE_LOCK_KEY + ")");
    exec(pubConn, "CREATE PUBLICATION " + PUB_NAME + " FOR ALL TABLES");
    exec(subConn, createSubscriptionSql(SUB_NAME, PUB_NAME, "copy_data = true"));
    waitForGateHeld();

    // Not on s: the publisher's DDL would wait for the transaction s is copied in.
    execInTransaction("INSERT INTO s VALUES (4, 'before')", "CREATE TABLE n (id INT PRIMARY KEY)",
                      "INSERT INTO n VALUES (1)", "INSERT INTO s VALUES (5, 'after')");
    execOnPublisher("INSERT INTO s VALUES (6, 'later')");
    waitForLogLine(waits, "the DDL to wait for the copy");

    int pid = applyWorkerPid(subConn, SUB_NAME);
    assertTrue("an apply worker runs", pid > 0);
    exec(subConn, "SELECT pg_terminate_backend(" + pid + ")");
    TestUtils.waitFor(() -> {
      int newPid = applyWorkerPid(subConn, SUB_NAME);
      return newPid > 0 && newPid != pid;
    }, TIMEOUT_MS, POLL_INTERVAL_MS);
    exec(subConn, "SELECT pg_advisory_unlock(" + GATE_LOCK_KEY + ")");

    waitForCatchup();
    waitForRows("SELECT id, val FROM s",
                Arrays.asList(row("1", "a"), row("2", "slow"), row("3", "b"), row("4", "before"),
                              row("5", "after"), row("6", "later")));
    waitForRows("SELECT id FROM n", Arrays.asList(row("1")));
    assertEquals("DDLs run", 1, replicatedDdlCount());
    waitForSubscriberValue("SELECT count(*) FROM pg_subscription_rel WHERE srsubstate <> 'r'", "0");
  }
}
