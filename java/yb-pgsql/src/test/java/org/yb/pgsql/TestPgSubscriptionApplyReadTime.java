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

import java.util.Arrays;
import java.util.List;

import com.google.common.net.HostAndPort;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.yb.YBTestRunner;

/**
 * The read time of an apply transaction must be after the commit of the worker's previous
 * transaction.
 *
 * If the tablet picks the read time, it uses its safe time, which can be earlier than that commit
 * while the tablet still has an operation in progress.
 * TEST_inject_sleep_before_applying_intents_ms creates this situation: it delays applying the first
 * transaction's intents, while the next transactions commit.  Without the fix, the third
 * transaction reads its row as of a time before the second one's commit, and then fails with a
 * serialization conflict or a read restart.
 *
 * This class runs under repeatable read, and TestPgSubscriptionApplyReadTimeReadCommitted under
 * read committed.  They are separate classes because yb_enable_read_committed_isolation can only be
 * set at server start.
 */
@RunWith(value = YBTestRunner.class)
public class TestPgSubscriptionApplyReadTime extends BasePgSubscriptionApplyTest {
  /** Long enough to cover the two transactions the worker applies after the first. */
  private static final int APPLY_SLEEP_MS = 3000;

  @Override
  protected boolean enableReadCommitted() {
    return false;
  }

  private void setApplySleep(int ms) throws Exception {
    for (HostAndPort tserver : miniCluster.getTabletServers().keySet()) {
      setServerFlag(tserver, "TEST_inject_sleep_before_applying_intents_ms", String.valueOf(ms));
    }
  }

  @Test
  public void testReadTimeNotBeforePreviousCommit() throws Exception {
    assertEquals(enableReadCommitted() ? "read committed" : "repeatable read",
                 scalar(subConn, "SELECT yb_get_effective_transaction_isolation_level()"));

    // The table has two tablets, keys below 100 and the rest; the unique index has its own.
    createReplicatedTable("t", stmt -> {
      stmt.execute("CREATE TABLE t (k INT, v INT, w INT, PRIMARY KEY (k ASC)) "
                   + "SPLIT AT VALUES ((100))");
      stmt.execute("CREATE UNIQUE INDEX t_v ON t (v)");
    });
    execOnPublisher("INSERT INTO t VALUES (1, 10, 0), (2, 20, 0), (150, 5, 0)");
    waitForRowCount("t", 3);

    // Queue the three transactions, so the worker applies them back to back once enabled.
    exec(subConn, "ALTER SUBSCRIPTION " + SUB_NAME + " DISABLE");
    waitForSubscriberValue("SELECT count(*) FROM pg_stat_subscription WHERE subname = '"
                           + SUB_NAME + "' AND pid IS NOT NULL", "0");
    // Writes the first tablet only, not the index: its APPLY there stays in flight.
    execOnPublisher("UPDATE t SET w = 1 WHERE k = 2");
    // Commits on the second tablet and the index while that APPLY is in flight, freeing v = 5.
    execOnPublisher("UPDATE t SET v = 6 WHERE k = 150");
    // Reads k = 1 on the first tablet, then takes v = 5 in the index.
    execOnPublisher("UPDATE t SET v = 5 WHERE k = 1");

    List<String> applyErrors = collectPgLogLines("processing remote data for replication origin");
    setApplySleep(APPLY_SLEEP_MS);
    try {
      exec(subConn, "ALTER SUBSCRIPTION " + SUB_NAME + " ENABLE");
      waitForRows("SELECT k, v, w FROM t",
                  Arrays.asList(row("1", "5", "0"), row("2", "20", "1"), row("150", "6", "0")));
    } finally {
      setApplySleep(0);
    }
    assertEquals("apply errors", Arrays.asList(), applyErrors);
    assertEquals("apply_error_count", 0L, applyErrorCount());
  }
}
