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
import static org.yb.AssertionWrappers.assertFalse;

import java.sql.Connection;
import java.sql.Statement;
import java.util.Collections;
import java.util.List;

import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.yb.YBTestRunner;

/** Replicated DDL of a role that is not a superuser, and what the subscriber logs of a DDL. */
@RunWith(value = YBTestRunner.class)
public class TestPgSubscriptionDdlReplicationRoles extends BasePgSubscriptionDdlReplicationTest {
  private static final String MANUAL = "yb_xcluster_ddl_replication.enable_manual_ddl_replication";

  @Before
  public void createRole() throws Exception {
    exec(connection, "CREATE ROLE ddl_role LOGIN");
    execOnBoth("GRANT CREATE ON SCHEMA public TO ddl_role");
  }

  /** A session of ddl_role, which cannot become another role. */
  private Connection connectAsDdlRole() throws Exception {
    return getConnectionBuilder().withDatabase(PUB_DB).withUser("ddl_role").connect();
  }

  /** A function that a DDL calls runs as the DDL's role on the subscriber too, whatever it does. */
  @Test
  public void testFunctionStaysInTheRole() throws Exception {
    createAllTablesPubSub("copy_data = false");

    try (Connection conn = connectAsDdlRole()) {
      exec(conn, "CREATE TABLE r (id INT PRIMARY KEY)");
      exec(conn, "INSERT INTO r VALUES (1)");
      exec(conn, "CREATE FUNCTION stays(INT) RETURNS BOOLEAN LANGUAGE plpgsql AS $$ BEGIN"
                 + " BEGIN PERFORM set_config('role', 'none', false);"
                 + " EXCEPTION WHEN OTHERS THEN NULL; END;"
                 + " IF current_user <> 'ddl_role' THEN"
                 + " RAISE EXCEPTION 'the role is now %', current_user; END IF;"
                 + " RETURN true; END $$");
      exec(conn, "ALTER TABLE r ADD CONSTRAINT r_stays CHECK (stays(id))");
      exec(conn, "INSERT INTO r VALUES (2)");
    }
    waitForCatchup();
    assertEquals("constraints", "1",
                 scalar(subConn, "SELECT count(*) FROM pg_constraint WHERE conname = 'r_stays'"));
    assertEquals("rows", "2", scalar(subConn, "SELECT count(*) FROM r"));
    assertEquals("owner of the table", "ddl_role",
                 scalar(subConn, "SELECT relowner::regrole FROM pg_class WHERE relname = 'r'"));
  }

  /** Only a superuser may run a DDL that the subscriber leaves to the operator. */
  @Test
  public void testManualReplicationNeedsSuperuser() throws Exception {
    createAllTablesPubSub("copy_data = false");

    try (Connection conn = connectAsDdlRole(); Statement stmt = conn.createStatement()) {
      exec(conn, "SET " + MANUAL + " = on");
      runInvalidQuery(stmt, "CREATE TABLE r (id INT PRIMARY KEY)", "permission denied to run DDL");
      runInvalidQuery(stmt, "REASSIGN OWNED BY ddl_role TO ddl_role",
                      "permission denied to run DDL");
      exec(conn, "SET " + MANUAL + " = off");
      exec(conn, "CREATE TABLE r (id INT PRIMARY KEY)");
    }
    waitForCatchup();
    assertEquals("table r", "r", scalar(subConn, "SELECT to_regclass('r')"));

    List<String> lines = watchLogsFor("marked for manual replication");
    exec(pubConn, "SET " + MANUAL + " = on");
    exec(pubConn, "SET ROLE ddl_role");
    exec(pubConn, "ALTER TABLE r ADD COLUMN by_hand INT");
    exec(pubConn, "RESET ROLE");
    waitForLogLine(lines, "the DDL that did not run");
    lines.clear();
    // Fires no event trigger.
    exec(pubConn, "REASSIGN OWNED BY ddl_role TO ddl_role");
    waitForLogLine(lines, "the REASSIGN OWNED that did not run");
    exec(pubConn, "RESET " + MANUAL);
    waitForCatchup();
    assertFalse("the DDL ran", subscriberHasColumn("r", "by_hand"));
  }

  /** Neither a replayed DDL nor a failing one puts its foreign-data options in the log. */
  @Test
  public void testForeignDataOptionsAreNotLogged() throws Exception {
    execOnBoth("CREATE EXTENSION IF NOT EXISTS postgres_fdw");
    createAllTablesPubSub("copy_data = false");
    List<String> kinds = watchLogsFor("CREATE USER MAPPING \\(statement not shown");
    List<String> options = watchLogsFor(".*not_for_the_log.*");

    exec(pubConn, "CREATE SERVER sv FOREIGN DATA WRAPPER postgres_fdw OPTIONS (host 'localhost')");
    exec(pubConn, "CREATE USER MAPPING FOR ddl_role SERVER sv"
                  + " OPTIONS (user 'u', password 'not_for_the_log')");
    waitForLogLine(kinds, "the replayed DDL");
    waitForCatchup();
    assertEquals("user mappings", "1", scalar(subConn, "SELECT count(*) FROM pg_user_mapping"));

    kinds.clear();
    exec(subConn, "CREATE USER MAPPING FOR CURRENT_USER SERVER sv");
    exec(pubConn, "CREATE USER MAPPING FOR CURRENT_USER SERVER sv"
                  + " OPTIONS (user 'u', password 'not_for_the_log')");
    waitForLogLine(kinds, "the failing DDL");
    exec(subConn, "DROP USER MAPPING FOR CURRENT_USER SERVER sv");
    waitForCatchup();
    assertEquals("user mappings", "2", scalar(subConn, "SELECT count(*) FROM pg_user_mapping"));
    assertEquals("lines with an option", Collections.emptyList(), options);
  }
}
