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

import static org.yb.AssertionWrappers.*;

import com.google.gson.JsonObject;
import com.yugabyte.PGConnection;
import com.yugabyte.PGProperty;
import com.yugabyte.replication.PGReplicationConnection;
import java.sql.Connection;
import java.sql.ResultSet;
import java.sql.SQLException;
import java.sql.Statement;
import java.util.HashMap;
import java.util.Map;
import java.util.Properties;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.yb.YBTestRunner;
import org.yb.util.RequiresLinux;
import org.yb.minicluster.MiniYBClusterBuilder;
import org.yb.pgsql.ConnectionEndpoint;

@RequiresLinux
@RunWith(value = YBTestRunner.class)
public class TestReplicationConn extends BaseYsqlConnMgr {
  private static final int YSQ_MAX_CONNECTIONS = 14;
  private static final int MAX_REPLICATION_SLOTS = 50;
  private static final int MAX_WAL_SENDERS = 50;
  private static final String PHYSICAL_REP_ROLE = "physical_rep_role";
  private static final String PHYSICAL_REP_PASSWORD = "physical_rep_password";

  private static Map<String, String> createTserverFlags(
      boolean isInit, boolean enable_auth_backend) {
    Map<String, String> flags = new HashMap<String, String>();
    flags.put("ysql_max_connections", String.valueOf(YSQ_MAX_CONNECTIONS));
    flags.put("ysql_pg_conf_csv", "max_wal_senders=" + String.valueOf(MAX_WAL_SENDERS));
    flags.put("ysql_conn_mgr_stats_interval", Integer.toString(STATS_UPDATE_INTERVAL));

    // Need to do this weird hack as flags set in CustomizeMiniClusterBuilder are not overridden by
    // restartClusterWithFlags for some reason.
    if (!isInit)
      flags.put("ysql_conn_mgr_use_auth_backend", enable_auth_backend ? "true" : "false");

    return flags;
  }

  private static Map<String, String> createMasterFlags() {
    Map<String, String> flags = new HashMap<String, String>();
    flags.put("max_replication_slots", String.valueOf(MAX_REPLICATION_SLOTS));

    return flags;
  }

  @Override
  protected void customizeMiniClusterBuilder(MiniYBClusterBuilder builder) {
    super.customizeMiniClusterBuilder(builder);

    builder.addCommonTServerFlags(createTserverFlags(true, false));
    builder.addMasterFlags(createMasterFlags());
  }

  private void createRole() throws Exception {
    try (Connection conn = getConnectionBuilder()
             .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
             .withUser("yugabyte")
             .withPassword("yugabyte")
             .connect();) {
      Statement stmt = conn.createStatement();
      stmt.execute("CREATE ROLE replicator WITH LOGIN REPLICATION"
          + " PASSWORD 'your_secure_password';");
    } catch (Exception e) {
      LOG.error("Got an unexpected error while creating a database and role: ", e);
      fail("database and role creation failed");
    }
  }

  @Test
  public void testReplicationConnAuthBackend() throws Exception {
    Map<String, String> tserverFlags = createTserverFlags(false, true);
    tserverFlags.put("ysql_cdc_active_replication_slot_window_ms", "0");
    restartClusterWithFlags(createMasterFlags(), tserverFlags);
    runReplicationConnTest(true);
  };

  @Test
  public void testReplicationConnAuthPassthrough() throws Exception {
    Map<String, String> tserverFlags = createTserverFlags(false, false);
    tserverFlags.put("ysql_cdc_active_replication_slot_window_ms", "0");
    restartClusterWithFlags(createMasterFlags(), tserverFlags);
    runReplicationConnTest(false);
  };

  /*
   * YugabyteDB does not support physical replication, so the connection manager rejects a
   * replication=true client before authentication, whether or not the pool of its user and
   * database exists. The regular clients of that pool keep working.
   */
  @Test
  public void testPhysicalReplicationConnRejected() throws Exception {
    try (Connection conn = getConnectionBuilder()
             .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
             .withUser("yugabyte")
             .withPassword("yugabyte")
             .connect();
         Statement stmt = conn.createStatement()) {
      stmt.execute("CREATE ROLE " + PHYSICAL_REP_ROLE + " WITH LOGIN REPLICATION PASSWORD '"
          + PHYSICAL_REP_PASSWORD + "'");
    }

    // The role has no pool yet, so the replication client would be the first client of it.
    assertPhysicalReplicationConnRejected();

    try (Connection conn = getConnectionBuilder()
             .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
             .withUser(PHYSICAL_REP_ROLE)
             .withPassword(PHYSICAL_REP_PASSWORD)
             .connect();
         Statement stmt = conn.createStatement()) {
      assertOneRow(stmt);

      // The pool of the role exists now.
      assertPhysicalReplicationConnRejected();
      assertOneRow(stmt);
    }
  }

  private void assertPhysicalReplicationConnRejected() throws Exception {
    Properties props = new Properties();
    PGProperty.ASSUME_MIN_SERVER_VERSION.set(props, "110200");
    PGProperty.REPLICATION.set(props, "true");
    PGProperty.PREFER_QUERY_MODE.set(props, "simple");
    try (Connection conn = getConnectionBuilder()
             .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
             .withUser(PHYSICAL_REP_ROLE)
             .withPassword(PHYSICAL_REP_PASSWORD)
             .connect(props)) {
      fail("Physical replication connection should have been rejected");
    } catch (SQLException e) {
      assertEquals("Unexpected error: " + e.getMessage(), "0A000", e.getSQLState());
      assertTrue("Unexpected error: " + e.getMessage(),
          e.getMessage().contains("physical replication is not supported"));
    }
  }

  private static void assertOneRow(Statement stmt) throws Exception {
    try (ResultSet rs = stmt.executeQuery("SELECT 1")) {
      assertTrue(rs.next());
      assertEquals(1, rs.getInt(1));
    }
  }

  private void runReplicationConnTest(boolean isAuthBackend) throws Exception {
    createRole();
    // Create a list to store replication connection threads
    Connection[] replicationConnections = new Connection[MAX_WAL_SENDERS];
    int walsender_created_count = 0;

    for (int i = 0; i < MAX_WAL_SENDERS; i++) {
      try {
        replicationConnections[i] = getConnectionBuilder()
                                        .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
                                        .withUser("replicator")
                                        .withPassword("your_secure_password")
                                        .replicationConnect();

        PGReplicationConnection replConnection =
            replicationConnections[i].unwrap(PGConnection.class).getReplicationAPI();

        try {
          String replSlot = "test_slot_" + i;
          replConnection.createReplicationSlot()
              .logical()
              .withSlotName(replSlot)
              .withOutputPlugin("pgoutput")
              .make();
          walsender_created_count++;
          LOG.info("Replication connection " + i + " created slot: " + replSlot);
          replConnection.dropReplicationSlot(replSlot);
        } catch (Exception e) {
          if (i >= MAX_WAL_SENDERS - 1 - (isAuthBackend ? 0 : 1)) {
            // #GH: 28962 Race condition while freeing the replication connections.
            // But test very well checks ysql connections are independent of replication
            // connections. If except for 50th replication slot rest are created,
            // when ysql max connection limit is 14 only, test should get passed.
            // Reduce 1 from limit for Auth Passthrough as repl control connection occupies 1 slot.
            LOG.info("The last replication connection is expected to fail"
                    + "sometimes.",
                e);
          } else {
            LOG.error("Replication connection " + i + " failed to create slot: ", e);
            fail("Replication connection " + i + " failed to create slot");
          }
        }
      } catch (Exception e) {
        LOG.error("Replication connection " + i + " failed: ", e);
        fail("Replication connection " + i + " failed");
      }
    }

    Thread.sleep((2 + STATS_UPDATE_INTERVAL) * 1000);

    JsonObject pool_stats = getRepPool("yugabyte", "replicator");
    assertNotNull(pool_stats);
    assertEquals(walsender_created_count, pool_stats.get("active_logical_connections").getAsInt());
    assertEquals(walsender_created_count, pool_stats.get("active_physical_connections").getAsInt());
    assertTrue(pool_stats.get("logical_rep").getAsBoolean());
    assertEquals(walsender_created_count, pool_stats.get("sticky_connections").getAsInt());
    // All concurrent active connections count is greater than YSQ_MAX_CONNECTIONS.
    // Which confirm replication connections created by conn mgr are independent of
    // ysql connections.

    if (!isAuthBackend) {
      // Auth Passthrough - we expect 1 control backend to be alive after all auths have finished
      JsonObject control_pool = getRepPool("control_connection", "control_connection");
      assertNotNull(control_pool);
      assertTrue("Should be a logical repl pool", control_pool.get("logical_rep").getAsBoolean());
      assertEquals("Control backend should not have been killed", 1,
          control_pool.get("idle_physical_connections").getAsInt());
    }

    for (int i = 0; i < MAX_WAL_SENDERS; i++) {
      if (replicationConnections[i] != null) {
        replicationConnections[i].close();
      }
    }
  }
}
