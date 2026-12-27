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

/**
 * An apply worker killed while its COMMIT is in flight must exit as it does when killed anywhere
 * else: the kill is not an apply error, and does not disable a subscription with
 * disable_on_error.
 */
@RunWith(value = YBTestRunner.class)
public class TestPgSubscriptionWorkerKilledInCommit extends BasePgSubscriptionApplyTest {
  private static final String PAUSE_FLAG = "TEST_pause_commit_of_pid";

  @Test
  public void testKillDuringCommit() throws Exception {
    exec(pubConn, "CREATE TABLE t (k int PRIMARY KEY, v text)");
    exec(pubConn, "ALTER TABLE t REPLICA IDENTITY FULL");
    exec(subConn, "CREATE TABLE t (k int PRIMARY KEY, v text)");
    createPubSubWith("copy_data = false, disable_on_error = true", "t");
    execOnPublisher("INSERT INTO t VALUES (1, 'a')");
    waitForValue("a");

    int pid = applyWorkerPid(subConn, SUB_NAME);
    List<String> paused = collectPgLogLines("Pausing due to flag " + PAUSE_FLAG);
    List<String> killed = collectPgLogLines(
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

  private void waitForValue(String want) throws Exception {
    waitForSubscriberValue("SELECT v FROM t WHERE k = 1", want);
  }

  private void setPausedPid(int pid) throws Exception {
    for (HostAndPort tserver : miniCluster.getTabletServers().keySet()) {
      setServerFlag(tserver, PAUSE_FLAG, String.valueOf(pid));
    }
  }
}
