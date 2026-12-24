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

import com.google.gson.JsonArray;
import com.google.gson.JsonObject;
import java.sql.Connection;
import java.sql.ResultSet;
import java.sql.SQLException;
import java.sql.Statement;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.yb.YBTestRunner;
import org.yb.client.TestUtils;
import org.yb.minicluster.MiniYBClusterBuilder;
import org.yb.pgsql.ConnectionEndpoint;
import org.yb.util.RequiresLinux;

@RequiresLinux
@RunWith(value = YBTestRunner.class)
public class TestConnLimitStats extends BaseYsqlConnMgr {
  private static final long STATS_WAIT_MS = 30000;

  protected boolean useAuthBackend() {
    return false;
  }

  @Override
  protected void customizeMiniClusterBuilder(MiniYBClusterBuilder builder) {
    super.customizeMiniClusterBuilder(builder);
    disableWarmupRandomMode(builder);
    // testConnLimitLearnedAtAlter rolls back ALTERs, which needs DDL to run in the transaction
    // block. That is off by default in debug builds.
    toggleDDLMode(builder, /* useLegacy */ false);
    builder.addCommonFlag("ysql_yb_enable_ddl_savepoint_support", "true");
    builder.addCommonTServerFlag("ysql_conn_mgr_use_auth_backend",
        Boolean.toString(useAuthBackend()));
    builder.addCommonTServerFlag("ysql_conn_mgr_stats_interval", "1");
  }

  private void execDirect(int tserverIndex, String sql) throws Exception {
    try (Connection conn = getConnectionBuilder()
             .withTServer(tserverIndex)
             .withConnectionEndpoint(ConnectionEndpoint.POSTGRES)
             .connect();
         Statement stmt = conn.createStatement()) {
      stmt.execute(sql);
    }
  }

  private Connection connectViaConnMgr(String db, String user) throws Exception {
    return getConnectionBuilder()
        .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
        .withDatabase(db)
        .withUser(user)
        .connect();
  }

  private WireConn loginViaConnMgr(String db, String user) throws Exception {
    return rawConnBuilder().database(db).user(user).connect();
  }

  private long getOid(String kind, String name) throws Exception {
    String sql = kind.equals("role")
        ? "SELECT oid FROM pg_roles WHERE rolname = '" + name + "'"
        : "SELECT oid FROM pg_database WHERE datname = '" + name + "'";
    try (Connection conn = getConnectionBuilder()
             .withTServer(TSERVER_IDX)
             .withConnectionEndpoint(ConnectionEndpoint.POSTGRES)
             .connect();
         Statement stmt = conn.createStatement();
         ResultSet rs = stmt.executeQuery(sql)) {
      assertTrue(rs.next());
      return rs.getLong(1);
    }
  }

  private JsonObject getConnLimitRow(String kind, long oid) throws Exception {
    JsonObject stats = getConnectionStats();
    if (stats == null)
      return null;
    JsonArray rows = stats.getAsJsonArray("connection_limits");
    for (int i = 0; i < rows.size(); ++i) {
      JsonObject row = rows.get(i).getAsJsonObject();
      if (kind.equals(row.get("kind").getAsString()) && row.get("oid").getAsLong() == oid)
        return row;
    }
    return null;
  }

  private boolean hasConnLimit(String kind, String name, int connLimit) throws Exception {
    JsonObject row = getConnLimitRow(kind, getOid(kind, name));
    return row != null && row.get("connection_limit").getAsInt() == connLimit;
  }

  private void waitForConnLimit(String kind, String name, int connLimit, boolean superuser)
      throws Exception {
    long oid = getOid(kind, name);
    TestUtils.waitFor(() -> {
      JsonObject row = getConnLimitRow(kind, oid);
      return row != null &&
          row.get("connection_limit").getAsInt() == connLimit &&
          row.get("superuser").getAsBoolean() == superuser;
    }, STATS_WAIT_MS);
  }

  private void createRoleAndDb(String role, int roleConnLimit, String db, int dbConnLimit)
      throws Exception {
    execDirect(TSERVER_IDX, "CREATE ROLE " + role + " LOGIN CONNECTION LIMIT " + roleConnLimit);
    execDirect(TSERVER_IDX, "CREATE DATABASE " + db + " CONNECTION LIMIT " + dbConnLimit);
  }

  // A login alone carries the limits. pgjdbc runs a query on connect, which would start a backend
  // that reports them too, so log in over a raw connection that sends no query.
  @Test
  public void testConnLimitLearnedAtLogin() throws Exception {
    createRoleAndDb("login_role", 7, "login_db", 9);
    execDirect(TSERVER_IDX, "CREATE ROLE login_su SUPERUSER LOGIN CONNECTION LIMIT 2");

    try (WireConn conn = loginViaConnMgr("login_db", "login_role")) {
      waitForConnLimit("role", "login_role", 7, false);
      waitForConnLimit("database", "login_db", 9, false);
      assertEquals(0, getTotalPhysicalConnections("login_db", "login_role", 0));
    }
    try (WireConn conn = loginViaConnMgr("login_db", "login_su")) {
      waitForConnLimit("role", "login_su", 2, true);
      assertEquals(0, getTotalPhysicalConnections("login_db", "login_su", 0));
    }
  }

  // The limits are lowered behind Connection Manager's back after the logins. The first query
  // starts a backend for the route, so a second client holds it in a transaction to make the next
  // query start a new one, which is the only way the new values can arrive.
  @Test
  public void testConnLimitLearnedAtSpawn() throws Exception {
    createRoleAndDb("spawn_role", 7, "spawn_db", 9);

    try (Connection holder = connectViaConnMgr("spawn_db", "spawn_role");
         Connection conn = connectViaConnMgr("spawn_db", "spawn_role");
         Statement holderStmt = holder.createStatement();
         Statement stmt = conn.createStatement()) {
      waitForConnLimit("role", "spawn_role", 7, false);
      holder.setAutoCommit(false);
      holderStmt.execute("SELECT 1");
      execDirect(TSERVER_IDX, "ALTER ROLE spawn_role CONNECTION LIMIT 5");
      execDirect(TSERVER_IDX, "ALTER DATABASE spawn_db CONNECTION LIMIT 6");
      stmt.execute("SELECT 1");
      waitForConnLimit("role", "spawn_role", 5, false);
      waitForConnLimit("database", "spawn_db", 6, false);
    }
  }

  // The ALTERs run on another node, so this node learns them only from the next login.
  @Test
  public void testConnLimitLearnedAfterAlterAndNewLogin() throws Exception {
    createRoleAndDb("alter_role", 7, "alter_db", 9);

    try (Connection conn = connectViaConnMgr("alter_db", "alter_role")) {
      waitForConnLimit("role", "alter_role", 7, false);
      waitForConnLimit("database", "alter_db", 9, false);
    }

    execDirect(1, "ALTER ROLE alter_role CONNECTION LIMIT 3");
    execDirect(1, "ALTER DATABASE alter_db CONNECTION LIMIT 4");

    TestUtils.waitFor(() -> {
      try (Connection conn = connectViaConnMgr("alter_db", "alter_role")) {
        Thread.sleep(2000);
        return hasConnLimit("role", "alter_role", 3) && hasConnLimit("database", "alter_db", 4);
      }
    }, STATS_WAIT_MS * 2);
  }

  private void assertConnLimitStays(String kind, String name, int connLimit) throws Exception {
    Thread.sleep(3000);
    JsonObject row = getConnLimitRow(kind, getOid(kind, name));
    assertTrue("Expected " + kind + " limit " + connLimit + ", got " + row,
        hasConnLimit(kind, name, connLimit));
  }

  // An ALTER run through Connection Manager reports the new limit when it commits. The raw login
  // keeps the route and sends no query, and nobody else logs in, so nothing else can report it.
  @Test
  public void testConnLimitLearnedAtAlter() throws Exception {
    createRoleAndDb("at_alter_role", 7, "at_alter_db", 9);

    try (Connection admin = getConnectionBuilder()
             .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
             .connect();
         Statement stmt = admin.createStatement();
         WireConn conn = loginViaConnMgr("at_alter_db", "at_alter_role")) {
      waitForConnLimit("role", "at_alter_role", 7, false);
      waitForConnLimit("database", "at_alter_db", 9, false);

      stmt.execute("ALTER ROLE at_alter_role CONNECTION LIMIT 3");
      waitForConnLimit("role", "at_alter_role", 3, false);
      stmt.execute("ALTER DATABASE at_alter_db CONNECTION LIMIT 4");
      waitForConnLimit("database", "at_alter_db", 4, false);
      stmt.execute("ALTER ROLE at_alter_role SUPERUSER");
      waitForConnLimit("role", "at_alter_role", 3, true);
      stmt.execute("ALTER ROLE at_alter_role NOSUPERUSER");
      waitForConnLimit("role", "at_alter_role", 3, false);

      // Reported at commit, not before, and not at all after a rollback.
      admin.setAutoCommit(false);
      stmt.execute("ALTER ROLE at_alter_role CONNECTION LIMIT 5");
      stmt.execute("ALTER DATABASE at_alter_db CONNECTION LIMIT 6");
      assertConnLimitStays("role", "at_alter_role", 3);
      assertConnLimitStays("database", "at_alter_db", 4);
      admin.rollback();
      assertConnLimitStays("role", "at_alter_role", 3);
      assertConnLimitStays("database", "at_alter_db", 4);

      stmt.execute("ALTER ROLE at_alter_role CONNECTION LIMIT 5");
      stmt.execute("ALTER DATABASE at_alter_db CONNECTION LIMIT 6");
      admin.commit();
      waitForConnLimit("role", "at_alter_role", 5, false);
      waitForConnLimit("database", "at_alter_db", 6, false);

      // The part rolled back to the savepoint isn't reported.
      stmt.execute("ALTER ROLE at_alter_role CONNECTION LIMIT 8");
      stmt.execute("SAVEPOINT s");
      stmt.execute("ALTER ROLE at_alter_role CONNECTION LIMIT 2");
      stmt.execute("ROLLBACK TO SAVEPOINT s");
      admin.commit();
      waitForConnLimit("role", "at_alter_role", 8, false);
    }
  }

  private void assertRefusedSpawnReportsConnLimit(String db, String role, String alterSql,
      String kind, String name) throws Exception {
    try (Connection holder = connectViaConnMgr(db, role);
         Connection conn = connectViaConnMgr(db, role);
         Statement holderStmt = holder.createStatement();
         Statement stmt = conn.createStatement()) {
      holder.setAutoCommit(false);
      holderStmt.execute("SELECT 1");
      execDirect(TSERVER_IDX, alterSql);
      try {
        stmt.execute("SELECT 1");
        fail("Expected the backend start to be refused");
      } catch (SQLException e) {
        assertEquals("53300", e.getSQLState());
      }
      waitForConnLimit(kind, name, 0, false);
    }
  }

  // A backend start refused by a limit lowered behind Connection Manager's back still carries the
  // limit that refused it. As in testConnLimitLearnedAtSpawn, a held transaction forces a new
  // start.
  @Test
  public void testConnLimitLearnedFromRefusedSpawn() throws Exception {
    createRoleAndDb("refused_role", 7, "refused_db", 9);

    assertRefusedSpawnReportsConnLimit("refused_db", "refused_role",
        "ALTER ROLE refused_role CONNECTION LIMIT 0", "role", "refused_role");

    execDirect(TSERVER_IDX, "ALTER ROLE refused_role CONNECTION LIMIT -1");
    assertRefusedSpawnReportsConnLimit("refused_db", "refused_role",
        "ALTER DATABASE refused_db CONNECTION LIMIT 0", "database", "refused_db");
  }

  private void assertRefusedLoginReportsConnLimit(String db, String role, String alterSql,
      String kind, String name, int oldConnLimit, String sqlState) throws Exception {
    try (Connection holder = connectViaConnMgr(db, role);
         Statement holderStmt = holder.createStatement()) {
      waitForConnLimit(kind, name, oldConnLimit, false);
      holder.setAutoCommit(false);
      holderStmt.execute("SELECT 1");
      execDirect(TSERVER_IDX, alterSql);
      try (Connection conn = connectViaConnMgr(db, role)) {
        fail("Expected the login to be refused");
      } catch (SQLException e) {
        assertEquals(sqlState, e.getSQLState());
      }
      waitForConnLimit(kind, name, 0, false);
    }
  }

  // A login refused by a limit lowered behind Connection Manager's back is never routed, but the
  // limit that refused it still updates the entry the holder's route keeps. The held transaction
  // keeps the login from authenticating on the holder's backend. Auth passthrough checks the role
  // limit on the control backend, which reports the refusal as a rejected authentication.
  @Test
  public void testConnLimitLearnedFromRefusedLogin() throws Exception {
    createRoleAndDb("refused_login_role", 7, "refused_login_db", 9);

    assertRefusedLoginReportsConnLimit("refused_login_db", "refused_login_role",
        "ALTER ROLE refused_login_role CONNECTION LIMIT 0", "role", "refused_login_role", 7,
        useAuthBackend() ? "53300" : "28000");

    execDirect(TSERVER_IDX, "ALTER ROLE refused_login_role CONNECTION LIMIT -1");
    assertRefusedLoginReportsConnLimit("refused_login_db", "refused_login_role",
        "ALTER DATABASE refused_login_db CONNECTION LIMIT 0", "database", "refused_login_db", 9,
        "53300");
  }
}
