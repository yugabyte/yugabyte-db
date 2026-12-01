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

import static org.yb.AssertionWrappers.assertNotNull;

import com.google.common.net.HostAndPort;

import java.sql.Connection;
import java.sql.Statement;
import java.util.concurrent.TimeUnit;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.yb.YBTestRunner;
import org.yb.minicluster.MiniYBClusterBuilder;
import org.yb.pgsql.ConnectionEndpoint;

@RunWith(value = YBTestRunner.class)
public class TestLogVerbosity extends BaseYsqlConnMgr {

  private static final int TSERVER_INDEX = 0;
  private static final int LOG_WAIT_SECS = 10;

  // frontend.c logs each packet at verbosity 3, router.c logs each attach at verbosity 2.
  private static final String PACKET_LINE = " debug .*\\(frontend\\.c:\\d+\\) client packet: ";
  private static final String ATTACH_LINE = " debug .*\\(router\\.c:\\d+\\) attaching to a server";

  private HostAndPort tserver;
  private ConnMgrLogTailer tailer;

  @Override
  protected void customizeMiniClusterBuilder(MiniYBClusterBuilder builder) {
    super.customizeMiniClusterBuilder(builder);
    builder.addCommonTServerFlag("ysql_conn_mgr_log_settings", "");
  }

  private void runQuery() throws Exception {
    try (Connection conn = getConnectionBuilder()
             .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
             .withTServer(TSERVER_INDEX)
             .connect();
         Statement stmt = conn.createStatement()) {
      stmt.execute("SELECT 1");
    }
  }

  // Sets the flag and waits until the connection manager has reloaded its config. Log lines are
  // written in order, so every line of the queries run before this call is in the buffer by then.
  private void setFlagAndWaitForReload(String flag, String value) throws Exception {
    setServerFlag(tserver, flag, value);
    assertNotNull("Expected a config reload after setting " + flag + " to '" + value + "'",
        tailer.waitForLogRegex("reconfigure rules", LOG_WAIT_SECS, TimeUnit.SECONDS));
  }

  private void assertLogged(String regex) throws Exception {
    assertNotNull("Expected a connection manager log line matching '" + regex + "'",
        tailer.waitForLogRegex(regex, LOG_WAIT_SECS, TimeUnit.SECONDS));
  }

  // Runs a query under each combination of ysql_conn_mgr_log_verbosity and
  // ysql_conn_mgr_log_vmodule, changing them at runtime.
  // Checks that only the source files whose verbosity is high enough log their lines.
  @Test
  public void testVerbosityAndVmodule() throws Exception {
    final String tserverHost = getPgHost(TSERVER_INDEX);
    tserver = miniCluster.getTabletServers().keySet().stream()
        .filter(hp -> hp.getHost().equals(tserverHost)).findFirst()
        .orElseThrow(() -> new IllegalStateException("No tserver found for host " + tserverHost));
    tailer = ConnMgrLogTailer.create(miniCluster, TSERVER_INDEX);

    // Defaults: nothing is logged.
    runQuery();
    setFlagAndWaitForReload("ysql_conn_mgr_log_vmodule", "frontend=3");
    tailer.assertNoMatch(PACKET_LINE);
    tailer.assertNoMatch(ATTACH_LINE);
    tailer.skipToEnd();

    // verbosity 0, frontend=3: only frontend.c logs.
    runQuery();
    assertLogged(PACKET_LINE);
    setFlagAndWaitForReload("ysql_conn_mgr_log_verbosity", "2");
    tailer.assertNoMatch(ATTACH_LINE);
    tailer.skipToEnd();

    // verbosity 2, frontend=3: both log.
    runQuery();
    assertLogged(PACKET_LINE);
    assertLogged(ATTACH_LINE);
    setFlagAndWaitForReload("ysql_conn_mgr_log_vmodule", "front*=0");
    tailer.skipToEnd();

    // verbosity 2, front*=0: the pattern turns frontend.c off.
    runQuery();
    assertLogged(ATTACH_LINE);
    setFlagAndWaitForReload("ysql_conn_mgr_log_vmodule", "");
    tailer.assertNoMatch(PACKET_LINE);
    tailer.skipToEnd();

    // verbosity 2, no vmodule: frontend.c is back to the global verbosity, below its 3.
    runQuery();
    assertLogged(ATTACH_LINE);
    setFlagAndWaitForReload("ysql_conn_mgr_log_verbosity", "0");
    tailer.assertNoMatch(PACKET_LINE);
    tailer.skipToEnd();

    // Back to the defaults: nothing is logged.
    runQuery();
    setFlagAndWaitForReload("ysql_conn_mgr_log_verbosity", "1");
    tailer.assertNoMatch(PACKET_LINE);
    tailer.assertNoMatch(ATTACH_LINE);
  }
}
