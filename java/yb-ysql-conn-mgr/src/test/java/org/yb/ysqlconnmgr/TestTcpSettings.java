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
import static org.yb.AssertionWrappers.assertNotNull;
import static org.yb.AssertionWrappers.assertTrue;

import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Paths;
import java.sql.Connection;
import java.sql.ResultSet;
import java.sql.SQLException;
import java.sql.Statement;
import java.util.Collections;
import java.util.HashMap;
import java.util.Map;
import java.util.concurrent.TimeUnit;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.yb.YBTestRunner;
import org.yb.client.TestUtils;
import org.yb.minicluster.MiniYBClusterBuilder;
import org.yb.pgsql.ConnectionBuilder;
import org.yb.pgsql.ConnectionEndpoint;
import org.yb.util.RequiresLinux;

/**
 * Connection Manager applies tcp_keepalives_* and tcp_user_timeout to the client's socket, with the
 * values Postgres resolves for the client. The ysql_conn_mgr_tcp_keepalive* flags are only their
 * defaults.
 */
@RequiresLinux
@RunWith(value = YBTestRunner.class)
public class TestTcpSettings extends BaseYsqlConnMgr {

  private static final String ROLE = "tcp_role";
  private static final String DB = "tcp_db";

  // Idle times in seconds, far enough apart that a keepalive timer identifies its source.
  private static final int FLAG_IDLE = 1000;
  private static final int CONF_IDLE = 2000;
  private static final int DB_IDLE = 3000;
  private static final int ROLE_IDLE = 4000;
  private static final int STARTUP_IDLE = 5000;
  private static final int SESSION_IDLE = 6000;
  private static final int INTERNAL_USER_IDLE = 8000;

  private static final int TIMER_TOLERANCE_SEC = 120;

  // Values in /proc/net/tcp
  private static final String TCP_ESTABLISHED = "01";
  private static final String KEEPALIVE_TIMER = "02";
  private static final String NO_TIMER = "00";
  private static final int TICKS_PER_SEC = 100;

  // The harness waits for this many tservers, whatever the builder says.
  @Override
  protected int getInitialNumTServers() {
    return 1;
  }

  @Override
  protected void customizeMiniClusterBuilder(MiniYBClusterBuilder builder) {
    super.customizeMiniClusterBuilder(builder);
    disableWarmupRandomMode(builder);
    builder.replicationFactor(1);
    builder.numTservers(1);
    builder.addCommonTServerFlag("ysql_conn_mgr_tcp_keepalive", Integer.toString(FLAG_IDLE));
    builder.addCommonTServerFlag("ysql_conn_mgr_log_settings", "log_debug");
  }

  private void restartWithFlag(String name, String value) throws Exception {
    restartClusterWithAdditionalFlags(Collections.emptyMap(),
        Collections.singletonMap(name, value));
  }

  private ConnectionBuilder connMgr() {
    return getConnectionBuilder().withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR);
  }

  private static void execute(Connection conn, String... statements) throws SQLException {
    try (Statement stmt = conn.createStatement()) {
      for (String statement : statements) {
        stmt.execute(statement);
      }
    }
  }

  private static int queryInt(Connection conn, String query) throws SQLException {
    try (Statement stmt = conn.createStatement(); ResultSet rs = stmt.executeQuery(query)) {
      assertTrue(rs.next());
      return rs.getInt(1);
    }
  }

  // The timer of Connection Manager's end of the client's connection, as "<type>:<ticks left>".
  private String getClientSocketTimer(int clientPort) throws Exception {
    int connMgrPort =
        miniCluster.getYsqlConnMgrContactPoints().get(TSERVER_IDX).getPort();
    String local = String.format(":%04X", connMgrPort);
    String remote = String.format(":%04X", clientPort);
    for (String line : new String(Files.readAllBytes(Paths.get("/proc/net/tcp")),
                                  StandardCharsets.US_ASCII).split("\n")) {
      String[] fields = line.trim().split("\\s+");
      if (fields[1].endsWith(local) && fields[2].endsWith(remote) &&
          fields[3].equals(TCP_ESTABLISHED)) {
        return fields[5];
      }
    }
    throw new IllegalStateException("No connection from port " + clientPort);
  }

  // Waits for the timer type, because a retransmit timer can briefly hide the keepalive one.
  private void assertKeepaliveIdle(Connection conn, int expectedSec) throws Exception {
    int clientPort = queryInt(conn, "SELECT inet_client_port()");
    TestUtils.waitFor(() -> getClientSocketTimer(clientPort).startsWith(KEEPALIVE_TIMER), 10000);
    long remainingSec =
        Long.parseLong(getClientSocketTimer(clientPort).split(":")[1], 16) / TICKS_PER_SEC;
    LOG.info("Keepalive timer of client port {}: {} s", clientPort, remainingSec);
    assertTrue("Expected a keepalive idle time of " + expectedSec + " s, the timer has "
            + remainingSec + " s left",
        remainingSec <= expectedSec + 1 && remainingSec > expectedSec - TIMER_TOLERANCE_SEC);
  }

  private void assertKeepaliveOff(Connection conn) throws Exception {
    int clientPort = queryInt(conn, "SELECT inet_client_port()");
    TestUtils.waitFor(() -> getClientSocketTimer(clientPort).startsWith(NO_TIMER), 10000);
  }

  private void createRoleAndDatabase() throws Exception {
    try (Connection conn = getConnectionBuilder()
             .withConnectionEndpoint(ConnectionEndpoint.POSTGRES).connect()) {
      execute(conn,
          "CREATE ROLE " + ROLE + " LOGIN",
          "CREATE DATABASE " + DB,
          "ALTER DATABASE " + DB + " SET tcp_keepalives_idle = " + DB_IDLE,
          "ALTER ROLE " + ROLE + " SET tcp_keepalives_idle = " + ROLE_IDLE);
    }
  }

  // At login the most specific source wins: startup packet, role, database, then the flag. A RESET
  // or rollback restores the login value.
  private void checkLoginValues() throws Exception {
    createRoleAndDatabase();
    try (Connection flagClient = connMgr().connect();
         Connection dbClient = connMgr().withDatabase(DB).connect();
         Connection roleClient = connMgr().withDatabase(DB).withUser(ROLE).connect();
         Connection startupClient = connMgr().withDatabase(DB).withUser(ROLE)
             .withOptions("-c tcp_keepalives_idle=" + STARTUP_IDLE).connect()) {
      Map<Connection, Integer> loginValues = new HashMap<>();
      loginValues.put(flagClient, FLAG_IDLE);
      loginValues.put(dbClient, DB_IDLE);
      loginValues.put(roleClient, ROLE_IDLE);
      loginValues.put(startupClient, STARTUP_IDLE);

      for (Map.Entry<Connection, Integer> entry : loginValues.entrySet()) {
        Connection conn = entry.getKey();
        int loginValue = entry.getValue();
        assertKeepaliveIdle(conn, loginValue);

        execute(conn, "SET tcp_keepalives_idle = " + SESSION_IDLE);
        assertKeepaliveIdle(conn, SESSION_IDLE);
        execute(conn, "RESET tcp_keepalives_idle");
        assertKeepaliveIdle(conn, loginValue);

        execute(conn, "BEGIN", "SET tcp_keepalives_idle = " + SESSION_IDLE, "ROLLBACK");
        assertKeepaliveIdle(conn, loginValue);
      }
    }
  }

  @Test
  public void testLoginValuesWithAuthPassthrough() throws Exception {
    checkLoginValues();
  }

  @Test
  public void testLoginValuesWithAuthBackend() throws Exception {
    restartWithFlag("ysql_conn_mgr_use_auth_backend", "true");
    checkLoginValues();
  }

  // In auth passthrough, a control backend logs in as the internal user (yugabyte) and then
  // authenticates clients of every role. Its own role's settings are not theirs.
  @Test
  public void testInternalUserSettingsDoNotReachOtherClients() throws Exception {
    final String plainRole = "tcp_plain_role";
    // A cluster of its own, because the test changes the default user.
    restartClusterWithAdditionalFlags(Collections.emptyMap(), Collections.emptyMap());
    createRoleAndDatabase();
    try (Connection conn = getConnectionBuilder()
             .withConnectionEndpoint(ConnectionEndpoint.POSTGRES).connect()) {
      execute(conn,
          "CREATE ROLE " + plainRole + " LOGIN",
          "ALTER ROLE yugabyte SET tcp_keepalives_idle = " + INTERNAL_USER_IDLE,
          // The next login starts a control backend, after the setting was added.
          "SELECT pg_terminate_backend(pid, 60000) FROM pg_stat_activity "
              + "WHERE backend_type = 'yb-conn-mgr control connection'");
    }
    try (Connection plainClient = connMgr().withUser(plainRole).connect();
         Connection dbClient = connMgr().withDatabase(DB).withUser(plainRole).connect();
         Connection internalUserClient = connMgr().connect()) {
      assertKeepaliveIdle(plainClient, FLAG_IDLE);
      assertKeepaliveIdle(dbClient, DB_IDLE);
      assertKeepaliveIdle(internalUserClient, INTERNAL_USER_IDLE);
    }
  }

  // The user's ysql_pg.conf settings override the flags, also for direct connections to Postgres.
  @Test
  public void testPgConfOverridesFlag() throws Exception {
    try (Connection direct = getConnectionBuilder()
             .withConnectionEndpoint(ConnectionEndpoint.POSTGRES).connect()) {
      assertEquals(FLAG_IDLE, queryInt(direct, "SHOW tcp_keepalives_idle"));
    }

    restartWithFlag("ysql_pg_conf_csv", "tcp_keepalives_idle=" + CONF_IDLE);
    try (Connection direct = getConnectionBuilder()
             .withConnectionEndpoint(ConnectionEndpoint.POSTGRES).connect();
         Connection client = connMgr().connect()) {
      assertEquals(CONF_IDLE, queryInt(direct, "SHOW tcp_keepalives_idle"));
      assertKeepaliveIdle(client, CONF_IDLE);
    }
  }

  // The settings belong to the client's socket, so clients that share a backend keep their own.
  @Test
  public void testClientsSharingBackendKeepTheirOwn() throws Exception {
    restartClusterWithAdditionalFlags(Collections.emptyMap(), SINGLE_BACKEND_FLAGS);
    try (Connection client1 = connMgr().connect(); Connection client2 = connMgr().connect()) {
      execute(client1, "SET tcp_keepalives_idle = " + SESSION_IDLE);
      assertEquals(queryInt(client1, "SELECT pg_backend_pid()"),
          queryInt(client2, "SELECT pg_backend_pid()"));
      assertKeepaliveIdle(client2, FLAG_IDLE);
      assertKeepaliveIdle(client1, SESSION_IDLE);
    }
  }

  // The keepalive timer shows only the idle time, so check the other settings in the log.
  @Test
  public void testOtherSettings() throws Exception {
    ConnMgrLogTailer tailer = ConnMgrLogTailer.create(miniCluster, TSERVER_IDX);
    try (Connection conn = connMgr().connect()) {
      Map<String, Integer> settings = new HashMap<>();
      settings.put("tcp_keepalives_interval", 31);
      settings.put("tcp_keepalives_count", 7);
      settings.put("tcp_user_timeout", 91000);
      for (Map.Entry<String, Integer> setting : settings.entrySet()) {
        tailer.skipToEnd();
        execute(conn, "SET " + setting.getKey() + " = " + setting.getValue());
        assertNotNull(setting.getKey() + " was not applied", tailer.waitForLogRegex(
            "set " + setting.getKey() + " to " + setting.getValue() + "$",
            10, TimeUnit.SECONDS));
      }

      // The kernel's limit is 127. The error leaves the connection usable.
      tailer.skipToEnd();
      execute(conn, "SET tcp_keepalives_count = 1000");
      assertNotNull("The rejected value was not logged", tailer.waitForLogRegex(
          "failed to set tcp_keepalives_count to 1000", 10, TimeUnit.SECONDS));
      assertEquals(1, queryInt(conn, "SELECT 1"));
    }
  }

  // As in Postgres, 0 means the operating system's default, not the flag's value.
  @Test
  public void testZeroIsSystemDefault() throws Exception {
    // Not readAllBytes: a /proc/sys file returns its value to the first read only, however short.
    int systemDefault = Integer.parseInt(Files.readAllLines(
        Paths.get("/proc/sys/net/ipv4/tcp_keepalive_time"), StandardCharsets.US_ASCII).get(0));
    try (Connection conn = connMgr().connect()) {
      execute(conn, "SET tcp_keepalives_idle = 0");
      assertKeepaliveIdle(conn, systemDefault);
    }
  }

  // The kernel rejects an interval of 0, which must not keep the flags after it from being applied.
  @Test
  public void testRejectedFlagDoesNotBlockOthers() throws Exception {
    restartWithFlag("ysql_conn_mgr_tcp_keepalive_keep_interval", "0");
    ConnMgrLogTailer tailer = ConnMgrLogTailer.create(miniCluster, TSERVER_IDX);
    try (Connection conn = connMgr().connect()) {
      assertNotNull("tcp_keepalives_count was not applied", tailer.waitForLogRegex(
          "set tcp_keepalives_count to 4$", 10, TimeUnit.SECONDS));
      assertKeepaliveIdle(conn, FLAG_IDLE);
    }
  }

  // With the flag at 0, keepalive is on only while a setting has a value.
  @Test
  public void testKeepaliveDisabledByFlag() throws Exception {
    restartWithFlag("ysql_conn_mgr_tcp_keepalive", "0");
    try (Connection conn = connMgr().connect()) {
      assertKeepaliveOff(conn);
      // A value the kernel rejects doesn't count.
      execute(conn, "SET tcp_keepalives_count = 1000");
      assertKeepaliveOff(conn);
      execute(conn, "SET tcp_keepalives_idle = " + SESSION_IDLE);
      assertKeepaliveIdle(conn, SESSION_IDLE);
      execute(conn, "RESET tcp_keepalives_idle");
      assertKeepaliveOff(conn);
    }
  }
}
