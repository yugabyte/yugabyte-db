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
import static org.yb.AssertionWrappers.assertNotNull;

import java.sql.Connection;
import java.util.Map;

import org.junit.Test;
import org.junit.runner.RunWith;
import org.yb.YBTestRunner;
import org.yb.client.TestUtils;

/**
 * The apply worker confirms to the publisher while it drains a backlog, between transactions and
 * inside one.  The walsender sends the backlog and then asks for a reply, which the worker reaches
 * only after applying everything before it, so a drain longer than wal_sender_timeout would lose
 * the connection.
 */
@RunWith(value = YBTestRunner.class)
public class TestPgSubscriptionDrainFeedback extends BasePgSubscriptionApplyTest {
  // The worker confirms at most once per wal_receiver_status_interval, so the timeout must exceed
  // it.
  private static final int STATUS_INTERVAL_S = 1;
  private static final int SENDER_TIMEOUT_S = STATUS_INTERVAL_S + 2;
  // At 0.5 s a row, a drain of about three times the timeout.
  private static final int ROWS = 6 * SENDER_TIMEOUT_S;

  @Override
  protected Map<String, String> getTServerFlags() {
    Map<String, String> flagMap = super.getTServerFlags();
    appendToYsqlPgConf(flagMap, "wal_receiver_status_interval=" + STATUS_INTERVAL_S + "s");
    return flagMap;
  }

  @Test
  public void testDrainKeepsTheConnection() throws Exception {
    runDrain(false /* oneTransaction */);
  }

  @Test
  public void testLongTransactionKeepsTheConnection() throws Exception {
    runDrain(true /* oneTransaction */);
  }

  private void runDrain(boolean oneTransaction) throws Exception {
    for (Connection conn : new Connection[] {pubConn, subConn}) {
      exec(conn, "CREATE TABLE t (a INT PRIMARY KEY)");
    }
    // The drain is made slow with a trigger rather than with volume, so its length does not
    // depend on how fast apply is.
    exec(subConn, "CREATE FUNCTION t_slow() RETURNS trigger LANGUAGE plpgsql AS "
                  + "$$ BEGIN PERFORM pg_sleep(0.5); RETURN NEW; END $$");
    exec(subConn,
         "CREATE TRIGGER t_slow BEFORE INSERT ON t FOR EACH ROW EXECUTE FUNCTION t_slow()");
    exec(subConn, "ALTER TABLE t ENABLE ALWAYS TRIGGER t_slow");
    // A walsender takes its database's setting when it connects.
    exec(pubConn, "ALTER DATABASE " + PUB_DB + " SET wal_sender_timeout = '"
                  + SENDER_TIMEOUT_S + "s'");
    createPubSubWith("copy_data = false, enabled = false", "t");

    if (oneTransaction) {
      execOnPublisher("INSERT INTO t SELECT generate_series(1, " + ROWS + ")");
    } else {
      for (int i = 1; i <= ROWS; i++) {
        execOnPublisher("INSERT INTO t VALUES (" + i + ")");
      }
    }
    exec(subConn, "ALTER SUBSCRIPTION " + SUB_NAME + " ENABLE");

    String walsenderPid = "SELECT pid FROM pg_stat_activity WHERE backend_type = 'walsender' "
                          + "AND application_name = '" + SUB_NAME + "'";
    TestUtils.waitFor(() -> scalar(pubConn, walsenderPid) != null, TIMEOUT_MS, POLL_INTERVAL_MS);
    String pid = scalar(pubConn, walsenderPid);
    assertNotNull(pid);

    waitForRowCount("t", ROWS);
    assertEquals("the walsender that sent the backlog", pid, scalar(pubConn, walsenderPid));
    assertEquals(0L, applyErrorCount());
  }
}
