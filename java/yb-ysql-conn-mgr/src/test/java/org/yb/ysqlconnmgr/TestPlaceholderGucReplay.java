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
import static org.yb.AssertionWrappers.assertNull;
import static org.yb.AssertionWrappers.assertTrue;

import java.sql.Connection;
import java.sql.ResultSet;
import java.sql.Statement;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.yb.YBTestRunner;
import org.yb.minicluster.MiniYBClusterBuilder;
import org.yb.pgsql.ConnectionBuilder;
import org.yb.pgsql.ConnectionEndpoint;
import org.yb.util.RequiresLinux;

/**
 * A logical client can set an extension's variable while the extension isn't loaded on its
 * backend, as a placeholder that accepts any text. Where the extension is loaded, a value the
 * variable rejects must be dropped with a WARNING, as PostgreSQL does when the extension loads in
 * the session, and not fail the replay. Once dropped in the client's own session, the value must
 * not come back on another backend.
 *
 * Each test connects as its own role, so its pool starts with no backends, and holds backends in
 * open transactions to choose the one the client's next transaction lands on.
 */
@RequiresLinux
@RunWith(value = YBTestRunner.class)
public class TestPlaceholderGucReplay extends BaseYsqlConnMgr {
  private static final String LOAD_PLPGSQL = "DO $$ BEGIN NULL; END $$";

  @Override
  protected void customizeMiniClusterBuilder(MiniYBClusterBuilder builder) {
    super.customizeMiniClusterBuilder(builder);
    disableWarmupRandomMode(builder);
  }

  private void createRole(String role) throws Exception {
    try (Connection conn = connectToPostgres();
         Statement stmt = conn.createStatement()) {
      stmt.execute("CREATE ROLE " + role + " LOGIN");
    }
  }

  private Connection connectAs(String role, String options) throws Exception {
    ConnectionBuilder builder = getConnectionBuilder()
        .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
        .withUser(role);
    if (options != null) {
      builder = builder.withOptions(options);
    }
    return builder.connect();
  }

  private static int backendPid(Statement stmt) throws Exception {
    try (ResultSet rs = stmt.executeQuery("SELECT pg_backend_pid()")) {
      assertTrue(rs.next());
      return rs.getInt(1);
    }
  }

  /** Starts a transaction that keeps its backend busy, and returns the backend's pid. */
  private static int holdBackend(Statement stmt) throws Exception {
    stmt.execute("BEGIN");
    return backendPid(stmt);
  }

  private static class PidAndSetting {
    final int pid;
    final String setting;

    PidAndSetting(int pid, String setting) {
      this.pid = pid;
      this.setting = setting;
    }
  }

  /** Runs one transaction that returns the backend's pid and the variable's value. */
  private static PidAndSetting pidAndSetting(Statement stmt, String name) throws Exception {
    try (ResultSet rs = stmt.executeQuery(
             "SELECT pg_backend_pid(), current_setting('" + name + "', true)")) {
      assertTrue(rs.next());
      return new PidAndSetting(rs.getInt(1), rs.getString(2));
    }
  }

  /**
   * Has the client set name = value on a backend without plpgsql, then runs its next transaction
   * on another backend that has plpgsql loaded. Returns that transaction's view of the variable.
   */
  private String replayOnLoadedBackend(String role, String name, String value)
      throws Exception {
    createRole(role);
    try (Connection loader = connectAs(role, null);
         Statement loaderStmt = loader.createStatement();
         Connection client = connectAs(role, null);
         Statement clientStmt = client.createStatement();
         Connection holder = connectAs(role, null);
         Statement holderStmt = holder.createStatement()) {
      int loadedPid = holdBackend(loaderStmt);
      loaderStmt.execute(LOAD_PLPGSQL);

      clientStmt.execute("SET " + name + " = '" + value + "'");

      int unloadedPid = holdBackend(holderStmt);
      assertNotEquals(loadedPid, unloadedPid);
      loaderStmt.execute("COMMIT");

      PidAndSetting result = pidAndSetting(clientStmt, name);
      assertEquals(loadedPid, result.pid);
      holderStmt.execute("COMMIT");
      return result.setting;
    }
  }

  /**
   * Has the client set name = value and load plpgsql on the same backend, then runs its next
   * transaction on a new backend without plpgsql. Returns that transaction's view of the variable.
   */
  private String loadThenSwitch(String role, String name, String value) throws Exception {
    createRole(role);
    try (Connection client = connectAs(role, null);
         Statement clientStmt = client.createStatement();
         Connection holder = connectAs(role, null);
         Statement holderStmt = holder.createStatement()) {
      clientStmt.execute("SET " + name + " = '" + value + "'");
      clientStmt.execute(LOAD_PLPGSQL);

      int loadedPid = holdBackend(holderStmt);
      PidAndSetting result = pidAndSetting(clientStmt, name);
      assertNotEquals(loadedPid, result.pid);
      holderStmt.execute("COMMIT");
      return result.setting;
    }
  }

  @Test
  public void testValidValueReplayedOnLoadedBackend() throws Exception {
    assertEquals("off",
        replayOnLoadedBackend("replay_valid", "plpgsql.check_asserts", "off"));
  }

  @Test
  public void testRejectedValueReplayedOnLoadedBackend() throws Exception {
    assertEquals("on",
        replayOnLoadedBackend("replay_bad_value", "plpgsql.check_asserts", "not_a_bool"));
  }

  @Test
  public void testMisspelledNameReplayedOnLoadedBackend() throws Exception {
    assertNull(replayOnLoadedBackend("replay_bad_name", "plpgsql.check_assert", "on"));
  }

  @Test
  public void testRejectedStartupOptionOnLoadedBackend() throws Exception {
    String role = "startup_bad_value";
    createRole(role);
    int loadedPid;
    try (Connection loader = connectAs(role, null);
         Statement stmt = loader.createStatement()) {
      loadedPid = holdBackend(stmt);
      stmt.execute(LOAD_PLPGSQL);
      stmt.execute("COMMIT");
    }

    try (Connection client = connectAs(role, "-c plpgsql.check_asserts=not_a_bool");
         Statement stmt = client.createStatement()) {
      PidAndSetting result = pidAndSetting(stmt, "plpgsql.check_asserts");
      assertEquals(loadedPid, result.pid);
      assertEquals("on", result.setting);
    }
  }

  @Test
  public void testValidValueKeptAfterLoad() throws Exception {
    assertEquals("off", loadThenSwitch("load_valid", "plpgsql.check_asserts", "off"));
  }

  @Test
  public void testRejectedValueDroppedAtLoad() throws Exception {
    assertNull(loadThenSwitch("load_bad_value", "plpgsql.check_asserts", "not_a_bool"));
  }

  @Test
  public void testMisspelledNameDroppedAtLoad() throws Exception {
    assertNull(loadThenSwitch("load_bad_name", "plpgsql.check_assert", "on"));
  }
}
