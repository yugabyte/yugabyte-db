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

package org.yb.ysqlconnmgr;

import static org.yb.AssertionWrappers.assertEquals;
import static org.yb.AssertionWrappers.assertNotNull;

import java.io.BufferedReader;
import java.io.InputStreamReader;
import java.sql.Connection;
import java.sql.Statement;
import java.util.concurrent.TimeUnit;

import org.junit.Test;
import org.junit.runner.RunWith;
import org.yb.YBTestRunner;
import org.yb.client.TestUtils;
import org.yb.minicluster.MiniYBClusterBuilder;
import org.yb.util.BuildTypeUtil;
import org.yb.util.RequiresLinux;

/**
 * A runtime flag change makes the tserver send SIGHUP to Odyssey, even if it has only just started
 * the process. Odyssey must survive that and reload its config once it is up.
 */
@RequiresLinux
@RunWith(value = YBTestRunner.class)
public class TestConnMgrReloadDuringStartup extends BaseYsqlConnMgr {
  private static final int NUM_RESTARTS = 10;
  private static final long LOG_TIMEOUT_MS = BuildTypeUtil.adjustTimeout(30000);

  // getOdysseyPid() needs a single Odyssey process.
  @Override
  protected int getReplicationFactor() {
    return 1;
  }

  @Override
  protected void customizeMiniClusterBuilder(MiniYBClusterBuilder builder) {
    super.customizeMiniClusterBuilder(builder);
    builder.numTservers(1);
    builder.replicationFactor(1);
  }

  /**
   * Kills Odyssey and sends SIGHUP to its replacement as soon as that is visible. This is one shell
   * script because Odyssey takes only tens of milliseconds to block SIGHUP by itself.
   *
   * @return the pid of the replacement
   */
  private static int restartOdysseyWithEarlySighup() throws Exception {
    int oldPid = getOdysseyPid();
    // The pattern is anchored to the executable so that it doesn't match this script's subshells.
    String script =
        "kill -KILL $1; "
        + "for i in $(seq 1 3000); do "
        + "  pid=$(pgrep -f \"^[^ ]*odyssey.*$2\" | grep -vx $1 | head -1); "
        + "  if [ -n \"$pid\" ]; then kill -HUP $pid && echo $pid; exit; fi; "
        + "  sleep 0.002; "
        + "done; "
        + "exit 1";
    String tmpDirEre = TestUtils.getBaseTmpDir().replace("[", "\\[").replace("]", "\\]");
    Process process = new ProcessBuilder(
        "/bin/bash", "-c", script, "restart", String.valueOf(oldPid), tmpDirEre)
        .redirectErrorStream(true).start();
    try (BufferedReader reader =
             new BufferedReader(new InputStreamReader(process.getInputStream()))) {
      String line = reader.readLine();
      assertEquals("Could not signal the new Odyssey process: " + line, 0, process.waitFor());
      return Integer.parseInt(line.trim());
    }
  }

  @Test
  public void testSighupDuringStartup() throws Exception {
    ConnMgrLogTailer tailer = ConnMgrLogTailer.create(miniCluster, TSERVER_IDX);
    for (int i = 0; i < NUM_RESTARTS; i++) {
      tailer.skipToEnd();
      int pid = restartOdysseyWithEarlySighup();
      LOG.info("Restart {}: sent SIGHUP to new Odyssey process {}", i, pid);

      // The last line that a reload logs. Each line starts with the pid.
      assertNotNull("Odyssey process " + pid + " did not reload its config",
          tailer.waitForLogRegex("^" + pid + " .*routes created/deleted and scheduled for removal",
              LOG_TIMEOUT_MS, TimeUnit.MILLISECONDS));

      try (Connection conn = connectToConnMgr();
           Statement stmt = conn.createStatement()) {
        assertEquals(1, queryInt(stmt, "SELECT 1"));
      }
      assertEquals("Odyssey was restarted", pid, getOdysseyPid());
    }
  }
}
