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

import java.sql.Connection;

import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.yb.YBTestRunner;

/** Replicated DDL of a role that is not a superuser. */
@RunWith(value = YBTestRunner.class)
public class TestPgSubscriptionDdlReplicationRoles extends BasePgSubscriptionDdlReplicationTest {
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
}
