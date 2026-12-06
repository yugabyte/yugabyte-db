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
package org.yb.pgsql;

import static org.yb.AssertionWrappers.assertEquals;

import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.sql.Connection;
import java.sql.SQLException;
import java.sql.Statement;
import java.util.HashMap;
import java.util.Map;
import java.util.function.UnaryOperator;

import org.junit.Test;
import org.junit.runner.RunWith;
import org.yb.YBTestRunner;
import org.yb.client.TestUtils;
import org.yb.minicluster.MiniYBDaemon;

/**
 * yb_password_validity cases that need a value in the configuration file (ysql_pg_conf_csv). The
 * pg_regress test yb.orig.password_valid_until covers the rest; its cluster leaves the file value at
 * the default, 0.
 */
@RunWith(value = YBTestRunner.class)
public class TestPgPasswordValidity extends BasePgSQLTest {
  private static final int FILE_VALIDITY_DAYS = 50;

  @Override
  protected Map<String, String> getTServerFlags() {
    Map<String, String> flagMap = super.getTServerFlags();
    // The parameter is in minutes.
    appendToYsqlPgConf(flagMap, "yb_password_validity=" + FILE_VALIDITY_DAYS * 24 * 60);
    return flagMap;
  }

  /**
   * A role without a setting of its own gets the file's value, both from a session that has the
   * file's value and from a session whose own setting replaced it. A role exempted by its own
   * setting gets no expiry.
   */
  @Test
  public void testConfigFileValueForAnotherRole() throws Exception {
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("CREATE ROLE pv_admin LOGIN CREATEROLE");
      stmt.execute("ALTER ROLE pv_admin SET yb_password_validity = 0");
      stmt.execute("CREATE ROLE pv_target LOGIN");
      stmt.execute("GRANT pv_target TO pv_admin WITH ADMIN OPTION");
      stmt.execute("CREATE ROLE pv_exempt LOGIN VALID UNTIL 'infinity'");
      stmt.execute("ALTER ROLE pv_exempt SET yb_password_validity = 0");

      assertEquals(FILE_VALIDITY_DAYS + "d", showValidity(stmt));
      stmt.execute("ALTER ROLE pv_target PASSWORD 'secret'");
      stmt.execute("ALTER ROLE pv_exempt PASSWORD 'secret'");
      assertEquals(FILE_VALIDITY_DAYS + " days", expiry(stmt, "pv_target"));
      assertEquals("infinity", expiry(stmt, "pv_exempt"));
      stmt.execute("ALTER ROLE pv_target VALID UNTIL 'infinity'");
    }

    try (Connection admin = getConnectionBuilder().withUser("pv_admin").connect();
         Statement stmt = admin.createStatement()) {
      assertEquals("0", showValidity(stmt));
      stmt.execute("ALTER ROLE pv_target PASSWORD 'secret2'");
      stmt.execute("CREATE ROLE pv_created LOGIN PASSWORD 'secret'");
    }

    try (Statement stmt = connection.createStatement()) {
      assertEquals(FILE_VALIDITY_DAYS + " days", expiry(stmt, "pv_target"));
      assertEquals(FILE_VALIDITY_DAYS + " days", expiry(stmt, "pv_created"));
    }
  }

  /** ALTER ROLE ALL SET comes before the file's value for a role without a setting of its own. */
  @Test
  public void testAllRolesValueBeforeConfigFile() throws Exception {
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("CREATE ROLE pv_all_target LOGIN");
      stmt.execute("ALTER ROLE ALL SET yb_password_validity = '30d'");
      try {
        stmt.execute("ALTER ROLE pv_all_target PASSWORD 'secret'");
        assertEquals("30 days", expiry(stmt, "pv_all_target"));
      } finally {
        stmt.execute("ALTER ROLE ALL RESET yb_password_validity");
      }
    }
  }

  /**
   * After a reload, a role without a setting of its own gets the reloaded file's value, also from a
   * session that was open during the reload. An invalid value keeps the last valid one, and a file
   * without the setting gives the default, 0.
   */
  @Test
  public void testConfigFileReload() throws Exception {
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("CREATE ROLE pv_reload_admin LOGIN CREATEROLE");
      stmt.execute("ALTER ROLE pv_reload_admin SET yb_password_validity = 0");
      stmt.execute("CREATE ROLE pv_reload_target LOGIN");
      stmt.execute("GRANT pv_reload_target TO pv_reload_admin WITH ADMIN OPTION");
    }

    Map<Path, byte[]> saved = rewriteConfigFiles(text -> text + "yb_password_validity = '20d'\n");
    // Bypass the connection manager: the session must stay on one backend across the reloads, or a
    // pooled backend that missed the first reload never sees its value.
    try (Connection admin = getConnectionBuilder().withUser("pv_reload_admin")
             .withConnectionEndpoint(ConnectionEndpoint.POSTGRES).connect();
         Statement adminStmt = admin.createStatement();
         Statement stmt = connection.createStatement()) {
      reloadConfigFiles();
      adminStmt.execute("ALTER ROLE pv_reload_target PASSWORD 'secret'");
      assertEquals("20 days", expiry(stmt, "pv_reload_target"));

      rewriteConfigFiles(text -> text + "yb_password_validity = -1\n");
      reloadConfigFiles();
      stmt.execute("ALTER ROLE pv_reload_target VALID UNTIL 'infinity'");
      adminStmt.execute("ALTER ROLE pv_reload_target PASSWORD 'secret2'");
      assertEquals("20 days", expiry(stmt, "pv_reload_target"));

      rewriteConfigFiles(text ->
          text.replaceAll("(?m)^[ \\t]*yb_password_validity[ \\t]*=.*\\n", ""));
      reloadConfigFiles();
      stmt.execute("ALTER ROLE pv_reload_target VALID UNTIL 'infinity'");
      adminStmt.execute("ALTER ROLE pv_reload_target PASSWORD 'secret3'");
      assertEquals("infinity", expiry(stmt, "pv_reload_target"));
    } finally {
      restoreConfigFiles(saved);
      reloadConfigFiles();
    }
  }

  /** Rewrites each tserver's ysql_pg.conf with edit, and returns the original contents. */
  private Map<Path, byte[]> rewriteConfigFiles(UnaryOperator<String> edit) throws Exception {
    Map<Path, byte[]> saved = new HashMap<>();
    for (MiniYBDaemon ts : miniCluster.getTabletServers().values()) {
      Path conf = Paths.get(ts.getDataDirPath(), "pg_data", "ysql_pg.conf");
      byte[] contents = Files.readAllBytes(conf);
      saved.put(conf, contents);
      Files.write(conf, edit.apply(new String(contents)).getBytes());
    }
    return saved;
  }

  private static void restoreConfigFiles(Map<Path, byte[]> saved) throws Exception {
    for (Map.Entry<Path, byte[]> entry : saved.entrySet()) {
      Files.write(entry.getKey(), entry.getValue());
    }
  }

  /**
   * Reloads ysql_pg.conf on each tserver, then waits until new sessions there have the reloaded
   * file: pg_conf_load_time() changes when a reload applies the file.
   */
  private void reloadConfigFiles() throws Exception {
    for (int i = 0; i < miniCluster.getTabletServers().size(); i++) {
      ConnectionBuilder builder = getConnectionBuilder().withTServer(i);
      String before;
      try (Connection conn = builder.connect(); Statement stmt = conn.createStatement()) {
        before = getSingleRow(stmt, "SELECT pg_conf_load_time()::text").getString(0);
        stmt.execute("SELECT pg_reload_conf()");
      }
      TestUtils.waitFor(() -> {
        try (Connection conn = builder.connect(); Statement stmt = conn.createStatement()) {
          return !before.equals(
              getSingleRow(stmt, "SELECT pg_conf_load_time()::text").getString(0));
        }
      }, 30000);
    }
  }

  private static String showValidity(Statement stmt) throws SQLException {
    return getSingleRow(stmt, "SHOW yb_password_validity").getString(0);
  }

  /**
   * Days until the role's password expires. The policy stamps the current time plus whole days,
   * so this rounds to that number.
   */
  private static String expiry(Statement stmt, String role) throws SQLException {
    return getSingleRow(stmt,
        "SELECT CASE WHEN rolvaliduntil IS NULL THEN 'none'" +
        " WHEN isfinite(rolvaliduntil)" +
        " THEN round(extract(epoch FROM rolvaliduntil - now()) / 86400) || ' days'" +
        " ELSE rolvaliduntil::text END" +
        " FROM pg_authid WHERE rolname = '" + role + "'").getString(0);
  }
}
