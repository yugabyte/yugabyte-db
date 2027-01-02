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
import static org.yb.AssertionWrappers.assertNotEquals;

import com.google.common.net.HostAndPort;

import java.util.List;

import org.junit.Test;
import org.junit.runner.RunWith;
import org.yb.YBTestRunner;
import org.yb.client.TestUtils;

/** Kills the apply worker at points where the kill must not lose or repeat changes. */
@RunWith(value = YBTestRunner.class)
public class TestPgSubscriptionWorkerKilled extends BasePgSubscriptionApplyTest {
  private static final String PAUSE_FLAG = "TEST_pause_commit_of_pid";

  /**
   * A worker killed while its COMMIT is in flight must exit as it does when killed anywhere else:
   * the kill is not an apply error, and does not disable a subscription with disable_on_error.
   */
  @Test
  public void testKillDuringCommit() throws Exception {
    exec(pubConn, "CREATE TABLE t (k int PRIMARY KEY, v text)");
    exec(pubConn, "ALTER TABLE t REPLICA IDENTITY FULL");
    exec(subConn, "CREATE TABLE t (k int PRIMARY KEY, v text)");
    createPubSubWith("copy_data = false, disable_on_error = true", "t");
    execOnPublisher("INSERT INTO t VALUES (1, 'a')");
    waitForValue("a");

    int pid = applyWorkerPid(subConn, SUB_NAME);
    List<String> paused = watchLogsFor("Pausing due to flag " + PAUSE_FLAG);
    List<String> killed = watchLogsFor(
        "FATAL:  terminating logical replication worker due to administrator command");
    setPausedPid(pid);
    try {
      // An UPDATE, so that applying it again is harmless if the paused commit goes through.
      execOnPublisher("UPDATE t SET v = 'b' WHERE k = 1");
      waitForLogLine(paused, "the worker's commit to pause");
      scalar(subConn, "SELECT pg_terminate_backend(" + pid + ")");
      TestUtils.waitFor(() -> applyWorkerPid(subConn, SUB_NAME) != pid,
                        TIMEOUT_MS, POLL_INTERVAL_MS);
    } finally {
      setPausedPid(0);
    }

    waitForValue("b");
    // The new worker keeps applying.
    execOnPublisher("UPDATE t SET v = 'c' WHERE k = 1");
    waitForValue("c");
    assertNotEquals("a new worker must have taken over",
                    pid, applyWorkerPid(subConn, SUB_NAME));
    waitForLogLine(killed, "the killed worker's FATAL");
    assertEquals("the kill must not count as an apply error", 0L, applyErrorCount());
    assertEquals("the kill must not disable the subscription", "true",
                 scalar(subConn, "SELECT subenabled::text FROM pg_subscription WHERE subname = '"
                                 + SUB_NAME + "'"));
  }

  /**
   * A worker killed in the middle of a transaction must receive all of it again, even if it has
   * reported its position to the publisher since the transaction started.
   *
   * To make it report, the first hold stops the worker for more than half of wal_sender_timeout,
   * while the publisher still has most of the 20 MB to send.  So the publisher puts a keepalive
   * that asks for a reply between two of the rows.  The second hold is where the worker is killed.
   */
  @Test
  public void testKillMidTransaction() throws Exception {
    final int rows = 20000;
    final int killRow = rows - 10;
    exec(pubConn, "ALTER DATABASE " + PUB_DB + " SET wal_sender_timeout = '20s'");
    exec(pubConn, "CREATE TABLE t (k int, v text, PRIMARY KEY (k ASC))");
    exec(pubConn, "ALTER TABLE t REPLICA IDENTITY DEFAULT");
    // No primary key, so that a row that is applied twice shows in the count.
    exec(subConn, "CREATE TABLE t (k int, v text)");
    exec(subConn, "CREATE TABLE hold (k int PRIMARY KEY, seconds int)");
    exec(subConn, "INSERT INTO hold VALUES (100, 14), (" + killRow + ", 300)");
    exec(subConn, "CREATE FUNCTION t_hold() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN "
                  + "RAISE LOG 'worker held at row %', NEW.k; "
                  + "PERFORM pg_sleep(seconds) FROM public.hold WHERE k = NEW.k; "
                  + "RETURN NEW; END $$");
    exec(subConn, "CREATE TRIGGER t_hold BEFORE INSERT ON t FOR EACH ROW "
                  + "WHEN (NEW.k IN (100, " + killRow + ")) EXECUTE FUNCTION t_hold()");
    exec(subConn, "ALTER TABLE t ENABLE ALWAYS TRIGGER t_hold");
    createPubSub("t");

    List<String> held = watchLogsFor("worker held at row " + killRow);
    execOnPublisher("INSERT INTO t SELECT g, repeat('x', 1000) FROM generate_series(1, " + rows
                    + ") g");
    waitForLogLine(held, "the worker to reach row " + killRow);
    int pid = applyWorkerPid(subConn, SUB_NAME);
    // Only the next worker's transaction sees this.
    exec(subConn, "DELETE FROM hold");
    scalar(subConn, "SELECT pg_terminate_backend(" + pid + ")");
    TestUtils.waitFor(() -> applyWorkerPid(subConn, SUB_NAME) != pid,
                      TIMEOUT_MS, POLL_INTERVAL_MS);
    waitForRowCount("t", rows);
  }

  private void waitForValue(String want) throws Exception {
    waitForSubscriberValue("SELECT v FROM t WHERE k = 1", want);
  }

  private void setPausedPid(int pid) throws Exception {
    for (HostAndPort tserver : miniCluster.getTabletServers().keySet()) {
      setServerFlag(tserver, PAUSE_FLAG, String.valueOf(pid));
    }
  }
}
