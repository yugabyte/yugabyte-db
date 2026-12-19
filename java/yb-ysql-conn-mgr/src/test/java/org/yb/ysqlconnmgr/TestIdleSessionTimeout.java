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
import static org.yb.AssertionWrappers.assertTrue;
import static org.yb.AssertionWrappers.fail;

import java.sql.Connection;
import java.sql.ResultSet;
import java.sql.SQLException;
import java.sql.Statement;
import java.util.Collections;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.yb.YBTestRunner;
import org.yb.minicluster.MiniYBClusterBuilder;
import org.yb.pgsql.ConnectionBuilder;
import org.yb.pgsql.ConnectionEndpoint;
import org.yb.util.RequiresLinux;

/**
 * idle_session_timeout is a client setting: Connection Manager must close the idle logical client
 * and must not let the setting reach the pooled backend, which would then exit while unused in the
 * pool.
 */
@RequiresLinux
@RunWith(value = YBTestRunner.class)
public class TestIdleSessionTimeout extends BaseYsqlConnMgr {

  private static final String ROLE = "idle_timeout_user";

  // A role with idle_session_timeout set by ALTER ROLE, which Connection Manager does not see.
  private static final String ROLE_WITH_DEFAULT = "idle_timeout_default_user";

  // Conn mgr checks a client's idle time when its loop wakes, at least once a minute.
  private static final long CHECK_INTERVAL_MS = 60_000L;

  // Margin on top of the check interval, for a loaded machine.
  private static final long CHECK_MARGIN_MS = 10_000L;

  // Wait out the longest delay before conn mgr acts on a timeout. An assertion that a client was
  // not closed means nothing before this has passed.
  private static void waitForIdleSessionCheck() throws InterruptedException {
    Thread.sleep(CHECK_INTERVAL_MS + CHECK_MARGIN_MS);
  }

  @Override
  protected void customizeMiniClusterBuilder(MiniYBClusterBuilder builder) {
    super.customizeMiniClusterBuilder(builder);
    builder.replicationFactor(1);
  }

  private Connection connectAs(String user, String options) throws Exception {
    ConnectionBuilder builder = getConnectionBuilder()
        .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
        .withUser(user);
    if (options != null) {
      builder = builder.withOptions(options);
    }
    return builder.connect();
  }

  private Connection connectAsRole(String options) throws Exception {
    return connectAs(ROLE, options);
  }

  private Connection connectAsRole() throws Exception {
    return connectAsRole(null);
  }

  private static int selectOne(Connection conn) throws SQLException {
    try (Statement stmt = conn.createStatement();
         ResultSet rs = stmt.executeQuery("SELECT 1")) {
      assertTrue(rs.next());
      return rs.getInt(1);
    }
  }

  private static int backendPid(Connection conn) throws SQLException {
    try (Statement stmt = conn.createStatement();
         ResultSet rs = stmt.executeQuery("SELECT pg_backend_pid()")) {
      assertTrue(rs.next());
      return rs.getInt(1);
    }
  }

  private void restartWithSingleBackend() throws Exception {
    restartClusterWithAdditionalFlags(Collections.emptyMap(), SINGLE_BACKEND_FLAGS);
    try (Connection conn = getConnectionBuilder()
             .withConnectionEndpoint(ConnectionEndpoint.POSTGRES).connect();
         Statement stmt = conn.createStatement()) {
      stmt.execute("CREATE ROLE " + ROLE + " LOGIN");
    }
  }

  private static void assertClosedByIdleSessionTimeout(Connection conn) {
    try {
      selectOne(conn);
    } catch (SQLException e) {
      LOG.info("The idle client got the expected error", e);
      assertTrue("Expected the idle-session timeout error, got: " + e.getMessage(),
          "57P05".equals(e.getSQLState()) || e.getMessage().contains("idle-session timeout"));
      return;
    }
    fail("The idle client was not closed after its idle_session_timeout");
  }

  // The pooled backend must not exit because of a client's idle_session_timeout. With a single
  // backend, a backend that exited is replaced by a new process, which shows as a new PID. The
  // second client's attach replaces a dead backend, so checking that client's query alone would
  // not notice the exit.
  @Test
  public void testBackendDoesNotExitOnClientTimeout() throws Exception {
    restartWithSingleBackend();

    try (Connection timeoutClient = connectAsRole(); Connection otherClient = connectAsRole()) {
      int pid = backendPid(timeoutClient);
      try (Statement stmt = timeoutClient.createStatement()) {
        stmt.execute("SET idle_session_timeout = '1s'");
      }

      // Longer than the timeout, so that a backend carrying the setting would have exited.
      Thread.sleep(3000);
      assertEquals("The pooled backend was replaced", pid, backendPid(otherClient));
    }
  }

  // The client that set a timeout, by SET or in its startup packet, is closed once idle for
  // longer than that, while a client without a timeout is not.
  @Test
  public void testIdleClientIsClosed() throws Exception {
    restartWithSingleBackend();

    try (Connection setClient = connectAsRole();
         Connection startupClient = connectAsRole("-c idle_session_timeout=1s");
         Connection plainClient = connectAsRole()) {
      try (Statement stmt = setClient.createStatement()) {
        stmt.execute("SET idle_session_timeout = '1s'");
      }
      assertEquals(1, selectOne(startupClient));
      assertEquals(1, selectOne(plainClient));

      waitForIdleSessionCheck();

      assertClosedByIdleSessionTimeout(setClient);
      assertClosedByIdleSessionTimeout(startupClient);
      assertEquals(1, selectOne(plainClient));
    }
  }

  // After a RESET, the value Postgres restores is the client's only if its startup packet set it.
  // One restored from the role's default is not enforced on the client, and must not expire the
  // backend either.
  @Test
  public void testResetRestoresOnlyStartupValue() throws Exception {
    restartWithSingleBackend();
    try (Connection conn = getConnectionBuilder()
             .withConnectionEndpoint(ConnectionEndpoint.POSTGRES).connect();
         Statement stmt = conn.createStatement()) {
      stmt.execute("CREATE ROLE " + ROLE_WITH_DEFAULT + " LOGIN");
      stmt.execute("ALTER ROLE " + ROLE_WITH_DEFAULT + " SET idle_session_timeout = '1s'");
    }

    try (Connection startupClient = connectAsRole("-c idle_session_timeout=1s");
         Connection defaultClient = connectAs(ROLE_WITH_DEFAULT, null)) {
      int defaultClientPid = backendPid(defaultClient);
      for (Connection client : new Connection[] {startupClient, defaultClient}) {
        try (Statement stmt = client.createStatement()) {
          stmt.execute("SET idle_session_timeout = '30min'");
          stmt.execute("RESET idle_session_timeout");
        }
      }

      waitForIdleSessionCheck();

      assertClosedByIdleSessionTimeout(startupClient);
      assertEquals(1, selectOne(defaultClient));
      assertEquals("The pooled backend was replaced", defaultClientPid, backendPid(defaultClient));
    }
  }

  // A rolled back SET restores the startup value, and a RESET with no startup value restores the
  // default, which is no timeout.
  @Test
  public void testRollbackAndResetWithoutStartupValue() throws Exception {
    restartWithSingleBackend();

    try (Connection rollbackClient = connectAsRole("-c idle_session_timeout=1s");
         Connection resetClient = connectAsRole()) {
      try (Statement stmt = rollbackClient.createStatement()) {
        stmt.execute("BEGIN");
        stmt.execute("SET idle_session_timeout = '30min'");
        stmt.execute("ROLLBACK");
      }
      try (Statement stmt = resetClient.createStatement()) {
        stmt.execute("SET idle_session_timeout = '1s'");
        stmt.execute("RESET idle_session_timeout");
      }

      waitForIdleSessionCheck();

      assertClosedByIdleSessionTimeout(rollbackClient);
      assertEquals(1, selectOne(resetClient));
    }
  }

  // A client with a timeout that is never idle for that long must not be closed.
  @Test
  public void testActiveClientIsNotClosed() throws Exception {
    restartWithSingleBackend();

    try (Connection conn = connectAsRole()) {
      try (Statement stmt = conn.createStatement()) {
        stmt.execute("SET idle_session_timeout = '5s'");
      }
      for (int i = 0; i < 4; ++i) {
        Thread.sleep(2000);
        assertEquals(1, selectOne(conn));
      }
    }
  }
}
