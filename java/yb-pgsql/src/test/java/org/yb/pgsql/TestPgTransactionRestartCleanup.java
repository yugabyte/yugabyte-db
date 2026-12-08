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

import static org.yb.AssertionWrappers.*;

import java.sql.Connection;
import java.sql.ResultSet;
import java.sql.SQLException;
import java.sql.Statement;
import java.util.Map;

import org.junit.Test;
import org.junit.runner.RunWith;
import org.yb.YBTestRunner;

/**
 * Tests to validate how a query-layer transaction restart treats protocol portals that pgjdbc
 * leaves open in a pipeline. The other restart cases are in the regress tests in
 * TestPgRegressTransactionRestart. psql cannot create the named portals required by the tests in
 * this file.
 *
 * The statement under test calls a function that raises a retryable error on its first call only,
 * counted with a sequence, so it needs at most one transaction restart.
 */
@RunWith(value = YBTestRunner.class)
public class TestPgTransactionRestartCleanup extends BasePgSQLTest {
  private static final String PORTAL_REFUSAL =
      "a portal or cursor opened by an earlier statement would not survive the transaction restart";

  @Override
  protected Map<String, String> getTServerFlags() {
    Map<String, String> flags = super.getTServerFlags();
    appendToYsqlPgConf(flags, "yb_debug_log_internal_restarts=true");
    return flags;
  }

  private void createTableAndFailingFunction() throws Exception {
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("CREATE TABLE t (k INT PRIMARY KEY, v INT)");
      stmt.execute("INSERT INTO t VALUES (1, 1)");
      stmt.execute("CREATE SEQUENCE first_call");
      // The function is marked stable because a volatile one would advance the command id, and a
      // pipelined statement after that is not retried at all.
      stmt.execute("CREATE FUNCTION fail_first_call() RETURNS int LANGUAGE plpgsql STABLE AS $$ "
          + "BEGIN "
          + "IF nextval('first_call') = 1 THEN "
          + "RAISE EXCEPTION 'injected kAborted' USING ERRCODE = 'YB001'; "
          + "END IF; "
          + "RETURN 1; END $$");
    }
  }

  private Connection connectRepeatableRead() throws Exception {
    return getConnectionBuilder()
        .withIsolationLevel(IsolationLevel.REPEATABLE_READ)
        .withAutoCommit(AutoCommit.DISABLED)
        .connect();
  }

  /**
   * Test to validate that a SELECT's portal still counts as open after it has been read to the end.
   * Running such a portal again returns no rows rather than failing, so a later statement in the
   * same pipeline that needs a transaction restart is refused.
   */
  @Test
  @BypassConnMgr(reason = UNIQUE_PHYSICAL_CONNS_NEEDED)
  public void testFullyReadPortalRefusesRestart() throws Exception {
    createTableAndFailingFunction();
    try (Connection conn = connectRepeatableRead();
         Statement stmt = conn.createStatement()) {
      // With a fetch size and autocommit off, JDBC runs the SELECT on a named portal.
      // It sends BEGIN, both the SELECT and UPDATE statements, and a single Sync together.
      // The SELECT returns fewer rows than the fetch size, so its portal is read to the end when
      // the UPDATE fails.
      stmt.setFetchSize(10);
      try {
        stmt.execute("SELECT k FROM t; UPDATE t SET v = v + fail_first_call() WHERE k = 1");
        fail("the UPDATE should fail instead of restarting the transaction");
      } catch (SQLException e) {
        assertTrue("unexpected error: " + e.getMessage(),
            e.getMessage().contains(PORTAL_REFUSAL));
      }
      conn.rollback();

      // Called once: the failure was not retried.
      assertOneRow(stmt, "SELECT currval('first_call')", 1L);
      assertOneRow(stmt, "SELECT v FROM t WHERE k = 1", 1);
      conn.commit();
    }
  }

  /**
   * Test to validate that a finished portal does not block a transaction restart.
   * JDBC sends BEGIN on the unnamed portal together with the first query, which runs on a named
   * portal. When that query needs a transaction restart, the finished BEGIN portal is dropped, and
   * COMMIT, which replaces the unnamed portal, succeeds.
   */
  @Test
  @BypassConnMgr(reason = UNIQUE_PHYSICAL_CONNS_NEEDED)
  public void testFinishedPortalAllowsRestart() throws Exception {
    createTableAndFailingFunction();
    try (Connection conn = connectRepeatableRead();
         Statement stmt = conn.createStatement()) {
      // A fetch size with autocommit off makes pgjdbc run the query on a named portal.
      stmt.setFetchSize(10);
      try (ResultSet rs = stmt.executeQuery("SELECT v + fail_first_call() FROM t WHERE k = 1")) {
        assertTrue(rs.next());
        assertEquals(2, rs.getInt(1));
      }
      conn.commit();

      // Called twice: the failure was retried by a transaction restart.
      assertOneRow(stmt, "SELECT currval('first_call')", 2L);
      conn.commit();
    }
  }
}
