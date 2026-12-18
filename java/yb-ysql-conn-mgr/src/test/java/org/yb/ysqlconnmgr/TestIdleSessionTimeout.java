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
import org.yb.pgsql.ConnectionEndpoint;
import org.yb.util.RequiresLinux;

/**
 * idle_session_timeout is a client setting: Connection Manager must close the idle logical client
 * and must not let the setting reach the pooled backend, which would then exit while unused in the
 * pool and take the next client down with it.
 */
@RequiresLinux
@RunWith(value = YBTestRunner.class)
public class TestIdleSessionTimeout extends BaseYsqlConnMgr {

  private static final String ROLE = "idle_timeout_user";

  // Conn mgr checks a client's idle time when its loop wakes, at least once a minute.
  private static final long CHECK_INTERVAL_MS = 60_000L;

  @Override
  protected void customizeMiniClusterBuilder(MiniYBClusterBuilder builder) {
    super.customizeMiniClusterBuilder(builder);
    builder.replicationFactor(1);
  }

  private Connection connectAsRole() throws Exception {
    return getConnectionBuilder()
        .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
        .withUser(ROLE)
        .connect();
  }

  private static int selectOne(Connection conn) throws SQLException {
    try (Statement stmt = conn.createStatement();
         ResultSet rs = stmt.executeQuery("SELECT 1")) {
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

  // With a single backend, the second client gets the backend the first client set the timeout on.
  // The backend must survive the timeout, and only the client that set it must be closed.
  @Test
  public void testIdleClientClosedAndBackendSurvives() throws Exception {
    restartWithSingleBackend();

    try (Connection idleClient = connectAsRole(); Connection otherClient = connectAsRole()) {
      try (Statement stmt = idleClient.createStatement()) {
        stmt.execute("SET idle_session_timeout = '1s'");
      }

      // Longer than the timeout, so that a backend carrying the setting would have exited.
      Thread.sleep(3000);
      assertEquals(1, selectOne(otherClient));

      Thread.sleep(CHECK_INTERVAL_MS + 10_000L);

      try {
        selectOne(idleClient);
        fail("The idle client was not closed after its idle_session_timeout");
      } catch (SQLException e) {
        LOG.info("The idle client got the expected error", e);
      }

      assertEquals(1, selectOne(otherClient));
    }
  }

  // A client with a timeout that is never idle must not be closed.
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
