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

import java.sql.Connection;
import java.sql.ResultSet;
import java.sql.SQLException;
import java.sql.Statement;
import java.util.Collections;
import java.util.HashSet;
import java.util.Set;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.yb.YBTestRunner;
import org.yb.client.TestUtils;
import org.yb.pgsql.ConnectionEndpoint;
import org.yb.util.RequiresLinux;

@RequiresLinux
@RunWith(value = YBTestRunner.class)
public class TestSusetGucStickiness extends BaseYsqlConnMgr {
  private static final String INSUFFICIENT_PRIVILEGE = "42501";

  private Connection connectAsSuperuser() throws Exception {
    return getConnectionBuilder()
        .withConnectionEndpoint(ConnectionEndpoint.POSTGRES)
        .connect();
  }

  private Connection connectViaConnMgr(String user) throws Exception {
    return getConnectionBuilder()
        .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
        .withUser(user)
        .connect();
  }

  private void assertValueOnEveryBackend(Statement stmt, String guc, String expected,
                                         boolean expectedSticky) throws Exception {
    Set<Integer> pids = new HashSet<>();
    for (int i = 0; expectedSticky ? i < 10 : (pids.size() < 2 && i < 200); i++) {
      ResultSet rs = stmt.executeQuery(
          "SELECT pg_backend_pid(), current_setting('" + guc + "')");
      assertTrue(rs.next());
      pids.add(rs.getInt(1));
      assertEquals(expected, rs.getString(2));
    }
    if (expectedSticky)
      assertEquals(1, pids.size());
    else
      assertTrue(pids.size() > 1);
  }

  @Test
  public void testSecurityDefinerSetIsSticky() throws Exception {
    try (Connection suConn = connectAsSuperuser();
         Statement suStmt = suConn.createStatement()) {
      suStmt.execute("CREATE ROLE secdef_user LOGIN");
      suStmt.execute(
          "CREATE FUNCTION set_log_min_duration() RETURNS void LANGUAGE plpgsql " +
          "SECURITY DEFINER AS $$ BEGIN SET log_min_duration_statement = 1000; END $$");
    }

    try (Connection conn = connectViaConnMgr("secdef_user");
         Statement stmt = conn.createStatement()) {
      assertConnectionStickyState(stmt, false);
      stmt.execute("SELECT set_log_min_duration()");
      assertValueOnEveryBackend(stmt, "log_min_duration_statement", "1s", true);
    }

    try (Connection conn = connectViaConnMgr("yugabyte");
         Statement stmt = conn.createStatement()) {
      stmt.execute("SELECT set_log_min_duration()");
      assertValueOnEveryBackend(stmt, "log_min_duration_statement", "1s", false);
    }
  }

  @Test
  public void testYbDbAdminSetIsNotSticky() throws Exception {
    try (Connection suConn = connectAsSuperuser();
         Statement suStmt = suConn.createStatement()) {
      suStmt.execute("CREATE ROLE db_admin_user LOGIN");
      suStmt.execute("GRANT yb_db_admin TO db_admin_user");
    }

    try (Connection conn = connectViaConnMgr("db_admin_user");
         Statement stmt = conn.createStatement()) {
      stmt.execute("SET session_replication_role = replica");
      assertValueOnEveryBackend(stmt, "session_replication_role", "replica", false);
    }
  }

  private boolean isSetDenied(Statement stmt, String setStmt) throws Exception {
    try {
      stmt.execute(setStmt);
      return false;
    } catch (SQLException e) {
      assertEquals(INSUFFICIENT_PRIVILEGE, e.getSQLState());
      return true;
    }
  }

  private void waitUntilSetDenied(Statement stmt, String setStmt) throws Exception {
    TestUtils.waitFor(() -> isSetDenied(stmt, setStmt), 60000);
  }

  // As on a direct PG connection, a value set by a superuser outlives the role's superuser
  // privilege, but the role can't set it any more.
  @Test
  public void testValuesReplayAfterLosingSuperuser() throws Exception {
    try (Connection adminConn = connectAsSuperuser();
         Statement adminStmt = adminConn.createStatement()) {
      adminStmt.execute("CREATE ROLE demoted_user LOGIN SUPERUSER");

      try (Connection conn = getConnectionBuilder()
               .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
               .withUser("demoted_user")
               .withOptions("-c log_min_messages=error")
               .connect();
           Statement stmt = conn.createStatement()) {
        stmt.execute("SET log_min_duration_statement = 1000");
        assertValueOnEveryBackend(stmt, "log_min_duration_statement", "1s", false);
        assertValueOnEveryBackend(stmt, "log_min_messages", "error", false);

        adminStmt.execute("ALTER ROLE demoted_user NOSUPERUSER");
        waitUntilSetDenied(stmt, "SET LOCAL log_min_duration_statement = 2000");

        assertValueOnEveryBackend(stmt, "log_min_duration_statement", "1s", false);
        assertValueOnEveryBackend(stmt, "log_min_messages", "error", false);

        // The values stay with this session, and grant nothing to the role's other sessions.
        try (Connection otherConn = connectViaConnMgr("demoted_user");
             Statement otherStmt = otherConn.createStatement()) {
          assertValueOnEveryBackend(otherStmt, "log_min_duration_statement", "-1", false);
          assertTrue(isSetDenied(otherStmt, "SET log_min_duration_statement = 2000"));
        }
      }
    }
  }

  @Test
  public void testValueReplaysAfterRevokeSet() throws Exception {
    try (Connection adminConn = connectAsSuperuser();
         Statement adminStmt = adminConn.createStatement()) {
      adminStmt.execute("CREATE ROLE granted_user LOGIN");
      adminStmt.execute(
          "GRANT SET ON PARAMETER log_min_duration_statement TO granted_user");

      try (Connection conn = connectViaConnMgr("granted_user");
           Statement stmt = conn.createStatement()) {
        stmt.execute("SET log_min_duration_statement = 1000");
        assertValueOnEveryBackend(stmt, "log_min_duration_statement", "1s", false);

        adminStmt.execute(
            "REVOKE SET ON PARAMETER log_min_duration_statement FROM granted_user");
        waitUntilSetDenied(stmt, "SET LOCAL log_min_duration_statement = 2000");
        assertValueOnEveryBackend(stmt, "log_min_duration_statement", "1s", false);
      }
    }
  }

  // plpgsql.variable_conflict is superuser-only, but until the backend loads plpgsql it is a
  // placeholder that anyone can set. Client B sets it on the only backend, then client A makes that
  // backend load plpgsql, so B's next query replays it as a superuser-only GUC.
  private void setPlaceholderThenLoadExtension(Statement stmtB, Statement stmtA) throws Exception {
    stmtB.execute("SET plpgsql.variable_conflict = 'use_column'");
    ResultSet rs = stmtB.executeQuery(
        "SELECT count(*) FROM pg_settings WHERE name = 'plpgsql.variable_conflict'");
    assertTrue(rs.next());
    assertEquals("plpgsql is already loaded", 0, rs.getInt(1));
    stmtA.execute("DO $$ BEGIN END $$");
  }

  private String getVariableConflict(Statement stmt) throws Exception {
    ResultSet rs = stmt.executeQuery("SELECT current_setting('plpgsql.variable_conflict')");
    assertTrue(rs.next());
    return rs.getString(1);
  }

  @Test
  public void testSuperuserPlaceholderReplaysAfterExtensionLoad() throws Exception {
    restartClusterWithAdditionalFlags(Collections.emptyMap(), SINGLE_BACKEND_FLAGS);
    try (Connection connB = connectViaConnMgr("yugabyte");
         Statement stmtB = connB.createStatement();
         Connection connA = connectViaConnMgr("yugabyte");
         Statement stmtA = connA.createStatement()) {
      setPlaceholderThenLoadExtension(stmtB, stmtA);
      assertEquals("use_column", getVariableConflict(stmtB));
    }
  }

  // Replaying the value with superuser privileges would let any user set a superuser-only GUC.
  @Test
  public void testUserPlaceholderIsRefusedAfterExtensionLoad() throws Exception {
    restartClusterWithAdditionalFlags(Collections.emptyMap(), SINGLE_BACKEND_FLAGS);
    try (Connection adminConn = connectAsSuperuser();
         Statement adminStmt = adminConn.createStatement()) {
      adminStmt.execute("CREATE ROLE placeholder_user LOGIN");
    }
    try (Connection connB = connectViaConnMgr("placeholder_user");
         Statement stmtB = connB.createStatement();
         Connection connA = connectViaConnMgr("placeholder_user");
         Statement stmtA = connA.createStatement()) {
      setPlaceholderThenLoadExtension(stmtB, stmtA);
      try {
        fail("Replayed as " + getVariableConflict(stmtB));
      } catch (SQLException e) {
        assertEquals(INSUFFICIENT_PRIVILEGE, e.getSQLState());
      }
    }
  }

  // The backend turns this GUC off itself after one DDL, outside of the usual GUC reporting.
  @Test
  public void testOneShotDdlGucReplaysAfterUse() throws Exception {
    try (Connection conn = connectViaConnMgr("yugabyte");
         Statement stmt = conn.createStatement()) {
      stmt.execute("SET yb_make_next_ddl_statement_nonbreaking = on");
      assertValueOnEveryBackend(stmt, "yb_make_next_ddl_statement_nonbreaking", "on", false);
      stmt.execute("CREATE TABLE one_shot_ddl (a int)");
      assertValueOnEveryBackend(stmt, "yb_make_next_ddl_statement_nonbreaking", "off", false);
      stmt.execute("DROP TABLE one_shot_ddl");
    }
  }

  // The mode's functions leave OIDs in the backend that replaying GUCs doesn't restore.
  @Test
  public void testBinaryRestoreIsSticky() throws Exception {
    try (Connection conn = connectViaConnMgr("yugabyte");
         Statement stmt = conn.createStatement()) {
      assertConnectionStickyState(stmt, false);
      stmt.execute("SET yb_binary_restore = on");
      assertValueOnEveryBackend(stmt, "yb_binary_restore", "on", true);
    }
  }
}
