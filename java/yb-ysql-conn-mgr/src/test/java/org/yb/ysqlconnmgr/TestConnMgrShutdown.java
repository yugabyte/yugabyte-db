// Copyright (c) YugabyteDB, Inc.
//
// Licensed under the Apache License, Version 2.0 (the "License"); you may not use this file except
// in compliance with the License. You may obtain a copy of the License at
//
// http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software distributed under the License
// is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express
// or implied. See the License for the specific language governing permissions and limitations
// under the License.
//

package org.yb.ysqlconnmgr;

import static org.yb.AssertionWrappers.assertEquals;
import static org.yb.AssertionWrappers.assertNotEquals;
import static org.yb.AssertionWrappers.assertNotNull;
import static org.yb.AssertionWrappers.assertTrue;
import static org.yb.AssertionWrappers.fail;

import com.google.gson.JsonObject;
import java.nio.file.Files;
import java.nio.file.Paths;
import java.sql.Connection;
import java.sql.ResultSet;
import java.sql.Statement;
import java.util.concurrent.CompletableFuture;
import java.util.concurrent.TimeUnit;

import org.junit.Test;
import org.junit.runner.RunWith;
import org.yb.YBTestRunner;
import org.yb.client.TestUtils;
import org.yb.minicluster.LogErrorListener;
import org.yb.minicluster.MiniYBClusterBuilder;
import org.yb.minicluster.MiniYBDaemon;
import org.yb.pgsql.ConnectionEndpoint;
import org.yb.util.BuildTypeUtil;
import org.yb.util.RequiresLinux;

@RequiresLinux
@RunWith(value = YBTestRunner.class)
public class TestConnMgrShutdown extends BaseYsqlConnMgr {
  private static final long SHUTDOWN_DELAY_MS = BuildTypeUtil.adjustTimeout(10000);
  private static final int WORKER_EXIT_WAIT_MS = 3000;
  private static final long EXIT_WAIT_MS = SHUTDOWN_DELAY_MS + 30000;
  private static final long STATS_WAIT_MS = 30000;
  private static final String DB_AND_USER = "yugabyte";

  @Override
  protected void customizeMiniClusterBuilder(MiniYBClusterBuilder builder) {
    super.customizeMiniClusterBuilder(builder);
    disableWarmupRandomMode(builder);
    builder.addCommonTServerFlag("TEST_ysql_conn_mgr_shutdown_delay_ms",
        String.valueOf(SHUTDOWN_DELAY_MS));
  }

  @Override
  protected Connection connectToConnMgr() throws Exception {
    return getConnectionBuilder()
        .withTServer(TSERVER_IDX)
        .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
        .connect();
  }

  private void runSelectOne() throws Exception {
    try (Connection conn = connectToConnMgr();
        Statement stmt = conn.createStatement();
        ResultSet rs = stmt.executeQuery("SELECT 1")) {
      assertTrue(rs.next());
      assertEquals(1, rs.getInt(1));
    }
  }

  private static boolean isProcessRunning(int pid) throws Exception {
    String stat;
    try {
      stat = new String(Files.readAllBytes(Paths.get("/proc/" + pid + "/stat")));
    } catch (java.nio.file.NoSuchFileException e) {
      return false;
    }
    String state = stat.substring(stat.lastIndexOf(')') + 2).split(" ")[0];
    return !state.equals("Z") && !state.equals("X");
  }

  private static class ConnMgrExitListener implements LogErrorListener {
    private final CompletableFuture<String> exitLine = new CompletableFuture<>();

    @Override
    public void handleLine(String line) {
      if (line.contains("Ysql Connection Manager exited normally")
          || line.contains("Ysql Connection Manager server returned with code")) {
        exitLine.complete(line);
      }
    }

    @Override
    public void reportErrorsAtEnd() {
    }

    String waitForExit(long timeoutMs) throws Exception {
      return exitLine.get(timeoutMs, TimeUnit.MILLISECONDS);
    }
  }

  private int numLogicalConnections() throws Exception {
    JsonObject pool = getPool(DB_AND_USER, DB_AND_USER);
    if (pool == null) {
      return 0;
    }
    return pool.get("active_logical_connections").getAsInt()
        + pool.get("queued_logical_connections").getAsInt()
        + pool.get("waiting_logical_connections").getAsInt();
  }

  private MiniYBDaemon getTServerDaemon(String host) {
    return miniCluster.getTabletServers().values().stream()
        .filter(daemon -> host.equals(daemon.getLocalhostIP())).findFirst()
        .orElseThrow(() -> new IllegalStateException("No tserver found for host " + host));
  }

  @Test
  public void testConnectAfterShutdownSignal() throws Exception {
    testShutdownSignal("INT");
  }

  @Test
  public void testRestartAfterTermSignal() throws Exception {
    testShutdownSignal("TERM");
  }

  private void testShutdownSignal(String signal) throws Exception {
    final String host = getPgHost(TSERVER_IDX);
    final int odysseyPid = getOdysseyPidForHost(host);

    runSelectOne();

    ConnMgrExitListener exitListener = new ConnMgrExitListener();
    getTServerDaemon(host).getLogPrinter().addErrorListener(exitListener);

    // Leave a client in the stats of the process that is about to be shut down.
    Connection clientOfOldConnMgr = connectToConnMgr();
    TestUtils.waitFor(() -> numLogicalConnections() == 1, STATS_WAIT_MS);

    Process kill = new ProcessBuilder("kill", "-" + signal, String.valueOf(odysseyPid)).start();
    assertEquals(0, kill.waitFor());

    Thread.sleep(WORKER_EXIT_WAIT_MS);

    try {
      runSelectOne();
    } catch (Exception e) {
      LOG.error("Connection during conn mgr shutdown failed", e);
      fail("Connection during conn mgr shutdown failed: " + e
          + "; conn mgr running: " + isProcessRunning(odysseyPid));
    }
    assertTrue("Conn mgr exited before the shutdown delay elapsed",
        isProcessRunning(odysseyPid));

    String exitLine = exitListener.waitForExit(EXIT_WAIT_MS);
    assertNotNull(exitLine);
    assertTrue("Conn mgr did not exit cleanly: " + exitLine,
        exitLine.contains("exited normally"));
    try {
      clientOfOldConnMgr.close();
    } catch (Exception e) {
      LOG.info("Closing the client of the stopped conn mgr failed, as expected", e);
    }

    // The tserver starts a new conn mgr, which has to find the stats segment still in place.
    final int restartedPid = getOdysseyPidForHost(host);
    assertNotEquals("Conn mgr was not restarted", odysseyPid, restartedPid);
    assertEquals("Restarted conn mgr reports a client of the process it replaced",
        0, numLogicalConnections());

    try (Connection conn = connectToConnMgr();
        Statement stmt = conn.createStatement()) {
      stmt.execute("SELECT 1");
      TestUtils.waitFor(() -> numLogicalConnections() == 1, STATS_WAIT_MS);
    }
    assertEquals("Conn mgr did not stay up after the restart",
        restartedPid, getOdysseyPidForHost(host));
  }
}
