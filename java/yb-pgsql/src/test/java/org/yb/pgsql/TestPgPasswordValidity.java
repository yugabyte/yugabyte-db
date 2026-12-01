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
   * If the file's errors may hide its value, setting the password of a role without a setting of
   * its own fails and writes nothing, instead of using a value the file may not hold.
   */
  @Test
  public void testConfigFileError() throws Exception {
    String before;
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("CREATE ROLE pv_err_admin LOGIN CREATEROLE");
      stmt.execute("ALTER ROLE pv_err_admin SET yb_password_validity = 0");
      stmt.execute("CREATE ROLE pv_err_target LOGIN PASSWORD 'secret'");
      before = passwordAndExpiry(stmt, "pv_err_target");
    }

    // An unknown parameter makes the file unreadable.
    Map<Path, byte[]> saved = rewriteConfigFiles(text -> text + "yb_no_such_parameter = 1\n");
    try (Connection admin = getConnectionBuilder().withUser("pv_err_admin").connect();
         Statement stmt = admin.createStatement()) {
      runInvalidQuery(stmt, "ALTER ROLE pv_err_target PASSWORD 'secret2'",
          "could not read parameter \"yb_password_validity\"");
    } finally {
      restoreConfigFiles(saved);
    }

    // The parameter's own line is invalid. The error names the parameter and its line.
    saved = rewriteConfigFiles(text -> text + "yb_password_validity = -1\n");
    try (Connection admin = getConnectionBuilder().withUser("pv_err_admin").connect();
         Statement stmt = admin.createStatement()) {
      runInvalidQuery(stmt, "ALTER ROLE pv_err_target PASSWORD 'secret2'", true,
          "could not read parameter \"yb_password_validity\"",
          "parameter \"yb_password_validity\" in file",
          "setting could not be applied");
    } finally {
      restoreConfigFiles(saved);
    }

    try (Statement stmt = connection.createStatement()) {
      assertEquals(before, passwordAndExpiry(stmt, "pv_err_target"));
    }
  }

  /**
   * An invalid value for another parameter can't hide this one's line, so a file without a line for
   * it gives the default, no expiry.
   */
  @Test
  public void testConfigFileErrorInAnotherParameter() throws Exception {
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("CREATE ROLE pv_other_admin LOGIN CREATEROLE");
      stmt.execute("ALTER ROLE pv_other_admin SET yb_password_validity = '10d'");
      stmt.execute("CREATE ROLE pv_other_target LOGIN");
    }

    // Drop the file's yb_password_validity line, and name a tablespace that doesn't exist: the
    // server starts with it, but the check inside a transaction rejects it.
    Map<Path, byte[]> saved = rewriteConfigFiles(text ->
        text.replaceAll("(?m)^yb_password_validity.*\n", "")
            + "default_tablespace = 'pv_no_such_tablespace'\n");
    try (Connection admin = getConnectionBuilder().withUser("pv_other_admin").connect();
         Statement stmt = admin.createStatement()) {
      stmt.execute("ALTER ROLE pv_other_target PASSWORD 'secret'");
    } finally {
      restoreConfigFiles(saved);
    }

    try (Statement stmt = connection.createStatement()) {
      assertEquals("none", expiry(stmt, "pv_other_target"));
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

  private static String passwordAndExpiry(Statement stmt, String role) throws SQLException {
    return getSingleRow(stmt,
        "SELECT rolpassword || ' ' || coalesce(rolvaliduntil::text, 'none')" +
        " FROM pg_authid WHERE rolname = '" + role + "'").getString(0);
  }
}
