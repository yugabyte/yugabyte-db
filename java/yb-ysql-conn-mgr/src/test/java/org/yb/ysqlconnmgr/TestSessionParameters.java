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

import static org.yb.AssertionWrappers.assertTrue;
import static org.yb.AssertionWrappers.assertFalse;
import static org.yb.AssertionWrappers.assertEquals;
import static org.yb.AssertionWrappers.fail;
import static org.yb.AssertionWrappers.assertThrows;

import java.io.File;
import java.io.IOException;
import java.net.InetSocketAddress;
import java.sql.Connection;
import java.sql.ResultSet;
import java.sql.Statement;
import java.util.HashMap;
import java.util.Map;
import java.util.Set;
import java.util.HashSet;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.List;
import java.util.stream.Stream;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.yb.YBTestRunner;
import org.yb.util.Pair;
import org.yb.util.RequiresLinux;
import org.yb.client.TestUtils;
import org.yb.util.ProcessUtil;
import org.yb.minicluster.MiniYBClusterBuilder;
import org.yb.pgsql.ConnectionBuilder;
import org.yb.pgsql.ConnectionEndpoint;
import com.google.common.base.Strings;
import com.google.common.net.HostAndPort;
import com.yugabyte.PGConnection;

@RequiresLinux
@RunWith(value = YBTestRunner.class)
public class TestSessionParameters extends BaseYsqlConnMgr {

  @Override
  protected void customizeMiniClusterBuilder(MiniYBClusterBuilder builder) {
    super.customizeMiniClusterBuilder(builder);
    // Keep the pool size to 2 in order to test how GUC variables are set on
    // different physical connections. Keeping this limit does not affect the
    // rest of the test, and is only used to determinstically switch between
    // physical connections.
    Map<String, String> additionalTserverFlags = new HashMap<String, String>() {
      {
        put("ysql_conn_mgr_max_conns_per_db",
          Integer.toString(isTestRunningInWarmupRandomMode() ? 3 : 2));
        // TODO(#25284): Enable the feature eventually. We need to decide whether the multi route
        // pool feature needs to honor the ysql_conn_mgr_max_conns_per_db GFlag and update the test
        // accordingly.
        put("ysql_conn_mgr_enable_multi_route_pool", "false");
      }
    };

    builder.addCommonTServerFlags(additionalTserverFlags);
  }

  private class SessionParameter {
    public String parameterName;
    public String defaultValue;
    public String expectedValue;
    public String expectedInTransactionValue;
    public Set<ExceptionType> exceptionSet;

    public SessionParameter(String parameterName,
                            String defaultValue,
                            String expectedValue,
                            ExceptionType[] exceptionSet) {
      this.parameterName = parameterName;
      this.defaultValue = defaultValue;
      this.expectedValue = expectedValue;
      this.expectedInTransactionValue = expectedValue;
      this.exceptionSet = new HashSet<ExceptionType>();
      this.exceptionSet.addAll(Arrays.asList(exceptionSet));
    }

    // Some session variables are applicable only to transactions.
    public SessionParameter(String parameterName,
                            String defaultValue,
                            String expectedValue,
                            String expectedInTransactionValue,
                            ExceptionType[] exceptionSet) {
      this.parameterName = parameterName;
      this.defaultValue = defaultValue;
      this.expectedValue = expectedValue;
      this.expectedInTransactionValue = expectedInTransactionValue;
      this.exceptionSet = new HashSet<ExceptionType>();
      this.exceptionSet.addAll(Arrays.asList(exceptionSet));
    }
  }

  private static enum QueryType {
    SET,
    RESET,
    SET_LOCAL,
    SET_LOCAL_DEFAULT,
    RESET_ALL
  }

  private static enum ExceptionType {
    SET_UNIQUE,         // Cannot SET to the same value as it already was
    TRANSACTION_SKIP,   // Should be skipped for active transactions
    TRANSACTION_ONLY,   // Can only be modified within a transaction
    AUTH_PARAM,         // Auth-related parameters
    STICKY_PARAM,       // Parameters that need stickiness
    TIME_UNIT,          // Parameters with TIME_UNIT flag enabled
    APPLICATION_NAME,   // Overriden by JDBC driver
    EXTRA_FLOAT_DIGITS, // Overriden by JDBC driver
    YB_CACHE_MAPPING,   // YB stores (maps) certain parameters differently
    INVALID_STARTUP,    // Skip while testing startup parameters
    NO_RESET            // Parameters flagged GUC_NO_RESET, which RESET rejects outright
  }

  private final SessionParameter[] SessionParameters = {
    new SessionParameter("application_name", "", "test",
      new ExceptionType[] { ExceptionType.APPLICATION_NAME, ExceptionType.INVALID_STARTUP }),
    new SessionParameter("IntervalStyle", "postgres", "sql_standard",
      new ExceptionType[] {}),
    new SessionParameter("search_path", "\"$user\", public", "test",
      new ExceptionType[] {}),
    // Conn mgr stores a value inline up to 127 characters (128 bytes with the NUL) and
    // on the heap beyond, cover both sides of that boundary.
    new SessionParameter("search_path", "\"$user\", public", buildSearchPath(127),
      new ExceptionType[] {}),
    new SessionParameter("search_path", "\"$user\", public", buildSearchPath(128),
      new ExceptionType[] {}),
    new SessionParameter("search_path", "\"$user\", public", buildSearchPath(129),
      new ExceptionType[] {}),
    new SessionParameter("search_path", "\"$user\", public", buildSearchPath(1000),
      new ExceptionType[] {}),
    // JDBC sends TimeZone in the startup packet, and it can't be overridden using startup options
    new SessionParameter("TimeZone", "UTC", "EST",
      new ExceptionType[] { ExceptionType.INVALID_STARTUP }),
    new SessionParameter("default_transaction_isolation", "read committed", "serializable",
      new ExceptionType[] { ExceptionType.YB_CACHE_MAPPING }),
    new SessionParameter("transaction_isolation", "read committed",
      "read committed", "serializable",
      new ExceptionType[] { ExceptionType.YB_CACHE_MAPPING, ExceptionType.TRANSACTION_SKIP,
        ExceptionType.SET_UNIQUE, ExceptionType.INVALID_STARTUP, ExceptionType.NO_RESET }),
    new SessionParameter("geqo", "on", "off",
      new ExceptionType[] {}),
    new SessionParameter("statement_timeout", "0", "999",
      new ExceptionType[] { ExceptionType.TIME_UNIT }),
    new SessionParameter("lock_timeout", "0", "999",
      new ExceptionType[] { ExceptionType.TIME_UNIT }),
    new SessionParameter("idle_in_transaction_session_timeout", "0", "999",
      new ExceptionType[] { ExceptionType.TIME_UNIT }),
    // JDBC sets this to be default value of 2 in startup packet
    new SessionParameter("extra_float_digits", "2", "3",
      new ExceptionType[] { ExceptionType.EXTRA_FLOAT_DIGITS, ExceptionType.INVALID_STARTUP }),
    new SessionParameter("default_statistics_target", "100", "200",
      new ExceptionType[] {}),
    // A plain GUC_REPORT variable, in place of standard_conforming_strings, which PG19 only
    // allows to be on.
    new SessionParameter("scram_iterations", "4096", "1024",
      new ExceptionType[] {}),
    new SessionParameter("check_function_bodies", "on", "off",
      new ExceptionType[] {}),
    new SessionParameter("default_transaction_read_only", "off", "on",
      new ExceptionType[] {}),
    new SessionParameter("default_transaction_deferrable", "off", "on",
      new ExceptionType[] {}),
    new SessionParameter("transaction_read_only", "off", "off", "on",
      new ExceptionType[] { ExceptionType.TRANSACTION_ONLY, ExceptionType.NO_RESET }),
    new SessionParameter("default_tablespace", "", "pg_default",
      new ExceptionType[] {}),

    // Sticky GUC variables make the primary connection sticky, test at the end.

    new SessionParameter("session_authorization", "yugabyte", "test",
      new ExceptionType[] { ExceptionType.AUTH_PARAM, ExceptionType.INVALID_STARTUP,
        ExceptionType.STICKY_PARAM }),
    new SessionParameter("role", "none", "test2",
      new ExceptionType[] { ExceptionType.AUTH_PARAM, ExceptionType.INVALID_STARTUP,
        ExceptionType.STICKY_PARAM }),
    new SessionParameter("temp_tablespaces", "", "pg_default",
      new ExceptionType[] { ExceptionType.STICKY_PARAM }),
  };

  // Trim the leading millisecond unit from the fetched value, if not 0.
  private static String trimTimeUnitFromParam(String timeString) {
    if(!timeString.equals("0"))
      timeString = timeString.substring(0, timeString.length() - 2);
    return timeString;
  }

  private static String fetchParameterValue(Statement stmt, SessionParameter sp) {
    try (ResultSet rs = stmt.executeQuery(String.format("SHOW %s", sp.parameterName))) {
      assertTrue(String.format("expected one row while fetching %s",
          sp.parameterName), rs.next());
      String returnString = rs.getObject(1, String.class);

      if(sp.exceptionSet.contains(ExceptionType.TIME_UNIT))
        returnString = trimTimeUnitFromParam(returnString);

      return returnString;
    } catch (Exception e) {
      fail(String.format("error while fetching value of %s: %s",
          sp.parameterName, e.getMessage()));
      return "";
    }
  }

  private static void modifyParameterValue(Statement stmt, SessionParameter sp, QueryType qType) {
    String expectedValue = sp.expectedValue;
    String defaultValue = sp.defaultValue;
    final String expectedInTransactionValue = sp.expectedInTransactionValue;
    final String parameterName = sp.parameterName;

    // SET_UNIQUE variables cannot be SET to the same value as its
    // initial value, it is fine to change its value to any arbritrary, allowed
    // value.
    if (sp.exceptionSet.contains(ExceptionType.SET_UNIQUE)) {
      expectedValue = sp.expectedInTransactionValue;
    }

    if (defaultValue.isEmpty() || defaultValue.contains(" ")) {
      defaultValue = String.format("'%s'", defaultValue);
    }
    try {
      switch (qType) {
        case RESET_ALL:
          stmt.execute("RESET ALL");
          break;
        case RESET:
          stmt.execute(String.format("RESET %s", parameterName));
          break;
        case SET:
          stmt.execute(String.format("SET %s = %s", parameterName, expectedValue));
          break;
        case SET_LOCAL:
          stmt.execute(String.format("SET LOCAL %s = %s", parameterName,
              expectedInTransactionValue));
          break;
        case SET_LOCAL_DEFAULT:
          stmt.execute(String.format("SET LOCAL %s = %s", parameterName, defaultValue));
        default:
          break;
      }
    } catch (Exception e) {
      fail(String.format("unable to change value of %s: %s", parameterName, e.getMessage()));
    }
  }

  private String getExpectedValueOnNewConnection (SessionParameter sp) {
    String expectedValue = sp.defaultValue;
    if (sp.exceptionSet.contains(ExceptionType.APPLICATION_NAME))
      expectedValue = "PostgreSQL JDBC Driver"; // JDBC higher precedence
    else if (sp.exceptionSet.contains(ExceptionType.YB_CACHE_MAPPING))
      expectedValue = "read committed";
    else if (sp.exceptionSet.contains(ExceptionType.EXTRA_FLOAT_DIGITS))
      expectedValue = "3"; // JDBC higher precedence
    return expectedValue;
  }

  // Checker function to verify that the values being set do not "leak"
  // onto other logical connections multiplexing on a physical
  // connection.
  private void checkValueOnNewLogicalConnection(SessionParameter sp) {
    final String expectedValue = getExpectedValueOnNewConnection(sp);
    try (Connection conn = getConnectionBuilder()
        .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
        .connect();
        Statement stmt = conn.createStatement()) {
      String actualValue = fetchParameterValue(stmt, sp);
      assertTrue(String.format("expected default value %s does not match actual param value %s",
          expectedValue, actualValue), expectedValue.equals(actualValue));
    } catch (Exception e) {
      fail(String.format("unable to read value of %s: %s", sp.parameterName,
          e.getMessage()));
    }
  }

  // Checker function to verify that values set on one logical connection
  // are correctly set when the same logical connection attaches onto a new
  // physical connection.
  private void checkValueOnNewPhysicalConnection(Statement stmt, SessionParameter sp,
                                                String expectedValue) {
    final String parameterName = sp.parameterName;
    String actualValue;
    ResultSet rs;

    try (Connection newConn1 = getConnectionBuilder()
            .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
            .connect();
        Connection newConn2 = getConnectionBuilder()
            .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
            .connect();
        Connection newConn3 = isTestRunningInWarmupRandomMode() ?
            getConnectionBuilder()
            .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
            .connect() :
            null;
        Statement newStmt1 = newConn1.createStatement();
        Statement newStmt2 = newConn2.createStatement();
        Statement newStmt3 = isTestRunningInWarmupRandomMode() ?
            newConn3.createStatement() :
            null;) {

      int backendPID = -1;

      // Create new physical connections, but only for non-sticky GUC variables.

      // Just ensure connection is stuck for sticky GUC variables.
      if (sp.exceptionSet.contains(ExceptionType.STICKY_PARAM)) {
        rs = stmt.executeQuery("SELECT pg_backend_pid()");
        assertTrue("backend pid should be non-null", rs.next());
        backendPID = rs.getInt(1);

        // Backend pid on different logical connection should be different.
        rs = newStmt1.executeQuery("SELECT pg_backend_pid()");
        assertTrue("backend pid should be non-null", rs.next());
        assertFalse(String.format(
            "new logical connection should have attached onto new physical connection for %s",
            parameterName), backendPID == rs.getInt(1));
        return;
      }

      // newStmt1 will latch onto the physical conenction the test uses.
      newStmt1.execute("BEGIN");
      newStmt1.execute("SELECT 1");

      // newStmt2 will create a new physical connection.
      newStmt2.execute("BEGIN");
      newStmt2.execute("SELECT 1");

      if (isTestRunningInWarmupRandomMode()) {
      // newStmt3 will create a new physical connection.
        newStmt3.execute("BEGIN");
        newStmt3.execute("SELECT 1");
      }

      // Detach newStmt1 from its physical connection.
      newStmt1.execute("COMMIT");

      // Find the backend PID of the physical connection the test uses.
      rs = stmt.executeQuery("SELECT pg_backend_pid()");
      assertTrue("backend pid should be non-null", rs.next());
      backendPID = rs.getInt(1);

      // Ensure that the variables' state is preserved correctly on the first
      // physical connection.
      actualValue = fetchParameterValue(stmt, sp);
      assertTrue(String.format("expected %s, got %s on new physical connection for %s",
          expectedValue, actualValue, parameterName), expectedValue.equals(actualValue));

      // Lock the first physical connection, and unlock the second one.
      newStmt1.execute("BEGIN");
      newStmt1.execute("SELECT 1");
      newStmt2.execute("COMMIT");

      // Ensure that we are on a new physical connection.
      rs = stmt.executeQuery("SELECT pg_backend_pid()");
      assertTrue("backend pid should be non-null", rs.next());
      assertFalse(String.format(
          "primary connection should have attached onto new physical connection %s",
          parameterName), backendPID == rs.getInt(1));

      // Ensure that the value is correctly set on a different physical
      // connection.
      actualValue = fetchParameterValue(stmt, sp);
      assertTrue(String.format("expected %s, got %s on new physical connection for %s",
          expectedValue, actualValue, parameterName), expectedValue.equals(actualValue));

      // We have established that it does not matter which physical
      // connection the logical connection latches on to; we do not
      // have to strictly ensure that our primary connection sticks to
      // its original physical connection.
      newStmt1.execute("COMMIT");
      if (isTestRunningInWarmupRandomMode())
      {
        newStmt3.execute("COMMIT");
        newConn3.close();
      }
    } catch (Exception e) {
      fail(String.format("failed to check value of %s: %s", parameterName, e.getMessage()));
    }
  }

  private void checkDefaultValues(Statement stmt, SessionParameter sp) {
    final String expectedValue = sp.defaultValue;
    final String fetchedValue = fetchParameterValue(stmt, sp);
    final String parameterName = sp.parameterName;

    assertTrue(String.format("expected %s, but got %s for default value check of %s",
        expectedValue, fetchedValue, parameterName), expectedValue.equals(fetchedValue));
  }

  private void checkSetStatements(Statement stmt, SessionParameter sp) {
    final String expectedValue = sp.expectedValue;
    final String parameterName = sp.parameterName;

    modifyParameterValue(stmt, sp, QueryType.SET);
    String fetchedValue = fetchParameterValue(stmt, sp);
    assertTrue(String.format("expected %s, but got %s for SET value check of %s",
        expectedValue, fetchedValue, parameterName), expectedValue.equals(fetchedValue));

    checkValueOnNewLogicalConnection(sp);
    checkValueOnNewPhysicalConnection(stmt, sp, expectedValue);
  }

  private void checkResetStatements(Statement stmt, SessionParameter sp) {
    final String expectedValue = sp.defaultValue;
    final String parameterName = sp.parameterName;

    if (sp.exceptionSet.contains(ExceptionType.NO_RESET)) {
      // RESET must be rejected and leave the value alone.
      final String valueBefore = fetchParameterValue(stmt, sp);
      try {
        stmt.execute(String.format("RESET %s", parameterName));
        fail(String.format("RESET of %s unexpectedly succeeded", parameterName));
      } catch (Exception e) {
        assertTrue(String.format("unexpected error for RESET of %s: %s", parameterName,
            e.getMessage()), e.getMessage().contains("cannot be reset"));
      }
      assertEquals(String.format("RESET of %s changed its value", parameterName),
          valueBefore, fetchParameterValue(stmt, sp));
      return;
    }

    modifyParameterValue(stmt, sp, QueryType.RESET);
    final String fetchedValue = fetchParameterValue(stmt, sp);
    assertTrue(String.format("expected %s, but got %s for RESET value check of %s",
        expectedValue, fetchedValue, parameterName), expectedValue.equals(fetchedValue));
  }

  private void checkAbortedTxns(Statement stmt, SessionParameter sp) {
    String expectedValue;
    String fetchedValue;
    final String parameterName = sp.parameterName;

    // GH #21118: Transactions are created as subtransactions, so we cannot test
    // the behaviour of TRANSACTION_SKIP variables in a transactional context.
    if (sp.exceptionSet.contains(ExceptionType.TRANSACTION_SKIP))
      return;

    try {

      // For TRANSACATION_ONLY variables, we can stick to the "expectedValue"
      // during this test.
      if (sp.exceptionSet.contains(ExceptionType.TRANSACTION_ONLY))
        expectedValue = sp.expectedValue;
      else
        expectedValue = sp.expectedInTransactionValue;

      stmt.execute("BEGIN");
      modifyParameterValue(stmt, sp, QueryType.SET);
      fetchedValue = fetchParameterValue(stmt, sp);
      assertTrue(String.format("expected %s, but got %s for in-txn value check of %s",
          expectedValue, fetchedValue, parameterName), expectedValue.equals(fetchedValue));

      stmt.execute("ROLLBACK");
      expectedValue = sp.defaultValue;
      fetchedValue = fetchParameterValue(stmt, sp);
      assertTrue(String.format("expected %s, but got %s for aborted txn value check of %s",
          expectedValue, fetchedValue, parameterName), expectedValue.equals(fetchedValue));
    } catch (Exception e) {
      fail(String.format("an error occured while checking aborted txns value for %s: %s",
          parameterName, e.getMessage()));
    }
  }

  private void checkSetLocalStatements(Statement stmt, SessionParameter sp) {
    String expectedValue;
    String fetchedValue;
    final String parameterName = sp.parameterName;

    // GH #21118: Transactions are created as subtransactions, so we cannot test
    // the behaviour of TRANSACTION_SKIP variables in a transactional context.
    if (sp.exceptionSet.contains(ExceptionType.TRANSACTION_SKIP))
      return;

    try {
      stmt.execute("BEGIN");
      expectedValue = sp.expectedInTransactionValue;
      modifyParameterValue(stmt, sp, QueryType.SET_LOCAL);
      fetchedValue = fetchParameterValue(stmt, sp);
      assertTrue(String.format("expected %s, but got %s for SET LOCAL value check of %s",
          expectedValue, fetchedValue, parameterName), expectedValue.equals(fetchedValue));
      stmt.execute("COMMIT");

      // Expect the variable to go back to default value, previously tested
      // scenario which affected variable state was a RESET.
      expectedValue = sp.defaultValue;
      fetchedValue = fetchParameterValue(stmt, sp);
      assertTrue(String.format(
          "expected %s, but got %s for SET LOCAL->COMMIT value check of %s",
          expectedValue, fetchedValue, parameterName), expectedValue.equals(fetchedValue));

      // Check non-default SET LOCAL statements. Only verify the final result
      // since we already verified the ability to use SET LOCAL statements.
      expectedValue = sp.expectedValue;

      modifyParameterValue(stmt, sp, QueryType.SET);
      stmt.execute("BEGIN");
      modifyParameterValue(stmt, sp, QueryType.SET_LOCAL_DEFAULT);
      stmt.execute("COMMIT");

      fetchedValue = fetchParameterValue(stmt, sp);
      assertTrue(String.format(
        "expected %s, but got %s for SET LOCAL DEFAULT->COMMIT value check of %s",
        expectedValue, fetchedValue, parameterName), expectedValue.equals(fetchedValue));

      stmt.execute("BEGIN");
      modifyParameterValue(stmt, sp, QueryType.SET_LOCAL_DEFAULT);
      stmt.execute("ROLLBACK");

      fetchedValue = fetchParameterValue(stmt, sp);
      assertTrue(String.format(
        "expected %s, but got %s for SET LOCAL DEFAULT->ROLLBACK value check of %s",
        expectedValue, fetchedValue, parameterName), expectedValue.equals(fetchedValue));
    } catch (Exception e) {
      fail(String.format("an error occured while checking SET LOCAL value for %s: %s",
          parameterName, e.getMessage()));
    }
  }

  private void checkResetAllStatements(Statement stmt, SessionParameter sp) {
    String expectedValue;
    String fetchedValue;
    final String parameterName = sp.parameterName;

    modifyParameterValue(stmt, sp, QueryType.SET);
    modifyParameterValue(stmt, sp, QueryType.RESET_ALL);

    // AUTH_PARAM parameters do not RESET with RESET ALL.
    if (sp.exceptionSet.contains(ExceptionType.AUTH_PARAM))
      expectedValue = sp.expectedValue;
    else
      expectedValue = sp.defaultValue;
    fetchedValue = fetchParameterValue(stmt, sp);
    assertTrue(String.format("expected %s, but got %s for RESET ALL value check of %s",
        expectedValue, fetchedValue, parameterName), expectedValue.equals(fetchedValue));
  }

  @Test
  public void testSessionParameters() throws Exception {
    try (Connection conn = getConnectionBuilder()
        .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
        .connect();
        Statement stmt = conn.createStatement()) {
      for (int i = 0; i < SessionParameters.length; i++) {
        SessionParameter sp = SessionParameters[i];

        // Set up a role for AUTH_PARAM parameters.
        if (sp.exceptionSet.contains(ExceptionType.AUTH_PARAM))
          stmt.execute(String.format("CREATE ROLE %s", sp.expectedValue));

        // PG JDBC Driver sets an application name,
        // reset to default value for this test.
        if (sp.exceptionSet.contains(ExceptionType.APPLICATION_NAME))
          modifyParameterValue(stmt, sp, QueryType.RESET);

        checkDefaultValues(stmt, sp);
        checkSetStatements(stmt, sp);
        checkResetStatements(stmt, sp);
        checkAbortedTxns(stmt, sp);
        checkSetLocalStatements(stmt, sp);
        checkResetAllStatements(stmt, sp);

        // Reset from the role created to test AUTH_PARAM parameters.
        if (sp.exceptionSet.contains(ExceptionType.AUTH_PARAM)) {
          modifyParameterValue(stmt, sp, QueryType.RESET);
        }
      }
    } catch (Exception e) {
      fail(String.format("Something went wrong: %s", e));
    }
  }

  @Test
  public void testStartupParameters() throws Exception {
    for (int i = 0; i < SessionParameters.length; i++) {
      SessionParameter sp = SessionParameters[i];
      String parameterName = sp.parameterName;
      String expectedValue = sp.expectedValue;

      String valueWithEscapedSpaces = expectedValue.replace(" ", "\\ ");

      if (sp.exceptionSet.contains(ExceptionType.INVALID_STARTUP))
        continue;

      try (Connection conn = getConnectionBuilder()
          .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
          .withOptions(String.format("-c %s=%s", parameterName, valueWithEscapedSpaces))
          .connect();
          Statement stmt = conn.createStatement()) {
        String fetchedValue = fetchParameterValue(stmt, sp);
        assertTrue(String.format("expected value %s for %s, but fetched %s instead",
            expectedValue, parameterName, fetchedValue),
            expectedValue.equals(fetchedValue));
      }
    }
  }

  @Test
  public void testTimeZoneSetting() throws Exception {
    try (Connection conn = getConnectionBuilder()
                               .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
                               .connect();
         Statement stmt = conn.createStatement()) {
      stmt.execute("SET TimeZone = 'Asia/Kolkata'");
      PGConnection pgConn = (PGConnection) conn;
      Map<String, String> params = new HashMap<>(pgConn.getParameterStatuses());

      // Get the timezone directly
      String backendTimeZone = params.get("TimeZone");
      assertTrue("Backend timezone should be set correctly from SET command",
          backendTimeZone.equals("Asia/Kolkata"));
    }

    try (Connection conn = getConnectionBuilder()
                               .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
                               .connect();
         Statement stmt = conn.createStatement()) {
      stmt.execute("SET timezone = 'Asia/Kolkata'");
      PGConnection pgConn = (PGConnection) conn;
      Map<String, String> params = new HashMap<>(pgConn.getParameterStatuses());

      // Get the timezone directly
      String backendTimeZone = params.get("TimeZone");
      assertTrue("Backend timezone should be set correctly from SET command",
          backendTimeZone.equals("Asia/Kolkata"));
    }
  }

  @Test
  public void testSetLocalEmitsParameterStatus() throws Exception {
    // --- Commit path ---
    try (Connection conn = getConnectionBuilder()
        .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
        .connect()) {
      conn.setAutoCommit(false);
      PGConnection pgConn = (PGConnection) conn;
      String initialAppName = pgConn.getParameterStatus("application_name");

      try (Statement stmt = conn.createStatement()) {
        stmt.executeUpdate("SET application_name = 'connmgr_set_local_test_txn'");
        assertEquals(
            "regular SET should propagate via ParameterStatus to pgjdbc cache",
            "connmgr_set_local_test_txn",
            pgConn.getParameterStatus("application_name"));

        stmt.executeUpdate("SET LOCAL application_name = 'connmgr_set_local_test_local'");
        assertEquals(
            "SET LOCAL should propagate via ParameterStatus to pgjdbc cache",
            "connmgr_set_local_test_local",
            pgConn.getParameterStatus("application_name"));
      }
      conn.commit();

      // After COMMIT the SET LOCAL value is unwound; the post-COMMIT
      // ParameterStatus from AtEOXact_GUC should restore the value set by the
      // surrounding plain SET.
      assertEquals(
          "After COMMIT, SET LOCAL should be unwound and the surrounding SET value should remain",
          "connmgr_set_local_test_txn",
          pgConn.getParameterStatus("application_name"));

      // A new logical connection through ConnMgr must not observe either the
      // SET LOCAL value or any leaked persistent state -- it should see the
      // connect-time default that the original connection saw.
      try (Connection freshConn = getConnectionBuilder()
          .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
          .connect()) {
        PGConnection freshPg = (PGConnection) freshConn;
        assertEquals(
            "A fresh ConnMgr connection must not inherit the prior session's SET LOCAL value",
            initialAppName,
            freshPg.getParameterStatus("application_name"));
      }
    }

    // --- Rollback path ---
    try (Connection conn = getConnectionBuilder()
        .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
        .connect()) {
      conn.setAutoCommit(false);
      PGConnection pgConn = (PGConnection) conn;
      String initialAppName = pgConn.getParameterStatus("application_name");

      try (Statement stmt = conn.createStatement()) {
        stmt.executeUpdate("SET application_name = 'connmgr_set_local_test_txn'");
        stmt.executeUpdate("SET LOCAL application_name = 'connmgr_set_local_test_local'");
        assertEquals(
            "SET LOCAL should propagate via ParameterStatus to pgjdbc cache (rollback path)",
            "connmgr_set_local_test_local",
            pgConn.getParameterStatus("application_name"));
      }
      conn.rollback();

      // ROLLBACK unwinds both the plain SET and the SET LOCAL; the cache
      // should converge back to the connect-time default.
      assertEquals(
          "After ROLLBACK, both SET and SET LOCAL should be unwound to the connect-time default",
          initialAppName,
          pgConn.getParameterStatus("application_name"));
    }
  }

  @Test
  public void testStartupParameterReportedOnce() throws Exception {
    // A GUC_REPORT variable set in the StartupMessage is reported exactly once during startup.
    final String appName = "startup_report_check";
    try (WireConn conn = rawConnBuilder().startupParam("application_name", appName).connect()) {
      assertEquals(Arrays.asList(appName), conn.startupParameterValues("application_name"));
    }
  }

  @Test
  public void testStartupParameterPrecedence() throws Exception {
    // Test the precedence between guc setting specified through "options" key and one specified
    // directly in the startup packet. pgJDBC driver only allows us to use the former method.
    // See getParametersForStartup() function in pgJDBC driver code.
    //
    // To still test for the precedence, we try to set "client_encoding" through "options". The
    // driver internally adds a (client_encoding, UTF8) pair to the startup packet and we test that
    // that setting has a higher precedence
    //
    // Note: We don't test that setting an option through "options" field works, that is
    // accomplished in testStartupParameters() above

    SessionParameter sp =
        new SessionParameter("client_encoding", "SQL_ASCII", "UTF8", new ExceptionType[] {});
    String parameterName = sp.parameterName;
    String expectedValue = sp.expectedValue;

    try (Connection conn = getConnectionBuilder()
                               .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
                               .withOptions("-c client_encoding=SQL_ASCII")
                               .connect();
         Statement stmt = conn.createStatement()) {
      String fetchedValue = fetchParameterValue(stmt, sp);
      assertTrue(String.format("expected value %s for %s, but fetched %s instead", expectedValue,
                     parameterName, fetchedValue),
          expectedValue.equals(fetchedValue));
    }
  }

  @Test
  public void testStartupParameterCaseInsensitivity() throws Exception {
    // Test that sending a startup parameter in a different case than what Postgres sends in
    // ParameterStatus works correctly.
    // This mainly tests that whatever state the connection manager stores is case-insensitive:
    // either by lowercasing all GUC names in case of auth passthrough or forwarding the startup
    // packet to auth backend and using the name in returned ParameterStatus packet.
    SessionParameter sp =
        new SessionParameter("default_transaction_read_only", "off", "on", new ExceptionType[] {});
    String parameterName = sp.parameterName;
    String expectedValue = sp.expectedValue;

    try (Connection conn = getConnectionBuilder()
                               .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
                               .withOptions("-c DEFAULT_TRANSACTION_READ_ONLY=on")
                               .connect();
         Statement stmt = conn.createStatement()) {
      String fetchedValue = fetchParameterValue(stmt, sp);

      assertTrue(String.format("expected value %s for %s, but fetched %s instead", expectedValue,
                     parameterName, fetchedValue),
          expectedValue.equals(fetchedValue));
    }
  }

  // A placeholder GUC keeps, on each backend, the spelling that created it there. Conn mgr replays
  // names unquoted, so "g3.Tenant" is created as g3.tenant on a second backend, which then reports
  // the client's SET under that spelling. Conn mgr must match the two spellings as one variable,
  // as PG does, or it replays the old value kept under the first spelling over the new one.
  @Test
  public void testMixedCaseCustomGucName() throws Exception {
    SessionParameter sp = new SessionParameter("g3.Tenant", "", "b", new ExceptionType[] {});
    String actualValue;
    ResultSet rs;

    try (Connection conn = getConnectionBuilder()
            .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
            .connect();
        Connection newConn1 = getConnectionBuilder()
            .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
            .connect();
        Connection newConn2 = getConnectionBuilder()
            .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
            .connect();
        Connection newConn3 = isTestRunningInWarmupRandomMode() ?
            getConnectionBuilder()
            .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
            .connect() :
            null;
        Statement stmt = conn.createStatement();
        Statement newStmt1 = newConn1.createStatement();
        Statement newStmt2 = newConn2.createStatement();
        Statement newStmt3 = isTestRunningInWarmupRandomMode() ?
            newConn3.createStatement() :
            null;) {

      // Latch onto every physical connection in the pool.
      newStmt1.execute("BEGIN");
      newStmt1.execute("SELECT 1");
      newStmt2.execute("BEGIN");
      newStmt2.execute("SELECT 1");
      if (isTestRunningInWarmupRandomMode()) {
        newStmt3.execute("BEGIN");
        newStmt3.execute("SELECT 1");
      }

      // Detach newStmt1, so that the test's connection creates the placeholder as g3.Tenant on
      // the first physical connection.
      newStmt1.execute("COMMIT");
      stmt.execute("SET \"g3.Tenant\" = 'a'");
      rs = stmt.executeQuery("SELECT pg_backend_pid()");
      assertTrue("backend pid should be non-null", rs.next());
      int backendPID = rs.getInt(1);

      // Lock the first physical connection, and unlock the second one. Replaying 'a' there creates
      // the placeholder as g3.tenant, so the SET of 'b' is reported under that spelling.
      newStmt1.execute("BEGIN");
      newStmt1.execute("SELECT 1");
      newStmt2.execute("COMMIT");
      stmt.execute("SET \"g3.Tenant\" = 'b'");

      // Read the value first: only this reattach replays the stale 'a' alone. Once it has, the
      // backend no longer matches g3.tenant = 'b', so later deploys replay both values.
      actualValue = fetchParameterValue(stmt, sp);
      assertEquals("value on the second physical connection", sp.expectedValue, actualValue);
      rs = stmt.executeQuery("SELECT pg_backend_pid()");
      assertTrue("backend pid should be non-null", rs.next());
      assertFalse("primary connection should have attached onto the second physical connection",
          backendPID == rs.getInt(1));

      // Lock the second physical connection, and unlock the first one.
      newStmt2.execute("BEGIN");
      newStmt2.execute("SELECT 1");
      newStmt1.execute("COMMIT");
      actualValue = fetchParameterValue(stmt, sp);
      assertEquals("value on the first physical connection", sp.expectedValue, actualValue);
      rs = stmt.executeQuery("SELECT pg_backend_pid()");
      assertTrue("backend pid should be non-null", rs.next());
      assertEquals("primary connection should have attached onto the first physical connection",
          backendPID, rs.getInt(1));

      newStmt2.execute("COMMIT");
      if (isTestRunningInWarmupRandomMode())
        newStmt3.execute("COMMIT");
    }
  }

  // When an extension's library loads, its GUC replaces a placeholder of the same name, and PG
  // then reports the value under the extension's spelling. Conn mgr must match that spelling to
  // the placeholder's, or a RESET removes only the extension's spelling, and the next physical
  // connection is replayed the old value kept under the placeholder's spelling.
  @Test
  public void testMixedCaseExtensionGucName() throws Exception {
    SessionParameter sp = new SessionParameter("pg_trgm.similarity_threshold", "0.3", "0.5",
        new ExceptionType[] {});
    String actualValue;
    ResultSet rs;

    try (Connection conn = getConnectionBuilder()
            .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
            .connect();
        Connection newConn1 = getConnectionBuilder()
            .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
            .connect();
        Connection newConn2 = getConnectionBuilder()
            .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
            .connect();
        Connection newConn3 = isTestRunningInWarmupRandomMode() ?
            getConnectionBuilder()
            .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
            .connect() :
            null;
        Statement stmt = conn.createStatement();
        Statement newStmt1 = newConn1.createStatement();
        Statement newStmt2 = newConn2.createStatement();
        Statement newStmt3 = isTestRunningInWarmupRandomMode() ?
            newConn3.createStatement() :
            null;) {

      // Latch onto every physical connection in the pool.
      newStmt1.execute("BEGIN");
      newStmt1.execute("SELECT 1");
      newStmt2.execute("BEGIN");
      newStmt2.execute("SELECT 1");
      if (isTestRunningInWarmupRandomMode()) {
        newStmt3.execute("BEGIN");
        newStmt3.execute("SELECT 1");
      }

      // Detach newStmt2, so that pg_trgm's library is loaded only on the second physical
      // connection.
      newStmt2.execute("COMMIT");
      stmt.execute("CREATE EXTENSION IF NOT EXISTS pg_trgm");
      stmt.execute("SELECT similarity('a', 'b')");
      newStmt2.execute("BEGIN");
      newStmt2.execute("SELECT 1");

      // Detach newStmt1. The library isn't loaded on the first physical connection, so the SET
      // creates a placeholder spelled Pg_Trgm.Similarity_Threshold. Calling similarity() then loads
      // the library, which reports the value as pg_trgm.similarity_threshold.
      newStmt1.execute("COMMIT");
      stmt.execute("SET \"Pg_Trgm.Similarity_Threshold\" = '0.5'");
      stmt.execute("SELECT similarity('a', 'b')");
      actualValue = fetchParameterValue(stmt, sp);
      assertEquals("value after the library loads", sp.expectedValue, actualValue);
      stmt.execute("RESET pg_trgm.similarity_threshold");
      rs = stmt.executeQuery("SELECT pg_backend_pid()");
      assertTrue("backend pid should be non-null", rs.next());
      int backendPID = rs.getInt(1);

      // Lock the first physical connection, and unlock the second one.
      newStmt1.execute("BEGIN");
      newStmt1.execute("SELECT 1");
      newStmt2.execute("COMMIT");
      actualValue = fetchParameterValue(stmt, sp);
      assertEquals("value on the second physical connection after the RESET", sp.defaultValue,
          actualValue);
      rs = stmt.executeQuery("SELECT pg_backend_pid()");
      assertTrue("backend pid should be non-null", rs.next());
      assertFalse("primary connection should have attached onto the second physical connection",
          backendPID == rs.getInt(1));

      newStmt1.execute("COMMIT");
      if (isTestRunningInWarmupRandomMode())
        newStmt3.execute("COMMIT");
    }
  }

  // Builds a search_path of exactly `length` characters. Each identifier is kept well under
  // NAMEDATALEN since conn mgr replays search_path unquoted, and PG truncates longer identifiers.
  private static String buildSearchPath(int length) {
    final int maxIdentLen = 40;
    final String separator = ", ";
    StringBuilder sb = new StringBuilder();
    while (sb.length() < length) {
      if (sb.length() > 0)
        sb.append(separator);
      int remaining = length - sb.length();
      int identLen = maxIdentLen;
      if (remaining <= maxIdentLen)
        identLen = remaining;
      else if (remaining - maxIdentLen <= separator.length())
        identLen = remaining - separator.length() - 1;
      sb.append('s').append(Strings.repeat("x", identLen - 1));
    }
    return sb.toString();
  }

  // Long search_path values set via SET are covered through SessionParameters. This covers the
  // paths that list can't: custom GUCs, and replay of long values received in the startup packet.
  @Test
  public void testLongParameterValues() throws Exception {
    try (Connection conn = getConnectionBuilder()
                               .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
                               .connect();
         Statement stmt = conn.createStatement()) {
      // Quoted, since checkSetStatements() sends values unquoted and PG would truncate them.
      final String customValue = Strings.repeat("v", 1000);
      SessionParameter customSp = new SessionParameter("test_conn_mgr.long_value", "",
          customValue, new ExceptionType[] {});
      stmt.execute(String.format("SET %s = '%s'", customSp.parameterName, customValue));
      assertEquals("custom GUC value mismatch after SET", customValue,
          fetchParameterValue(stmt, customSp));
      checkValueOnNewPhysicalConnection(stmt, customSp, customValue);

      try (Connection otherConn = getConnectionBuilder()
                                      .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
                                      .connect();
           Statement otherStmt = otherConn.createStatement();
           ResultSet rs = otherStmt.executeQuery(String.format(
               "SELECT current_setting('%s', true)", customSp.parameterName))) {
        assertTrue("expected one row for current_setting", rs.next());
        String leaked = rs.getString(1);
        assertTrue(String.format("custom GUC leaked to another logical connection: %s", leaked),
            leaked == null || leaked.isEmpty());
      }
    }

    // Set via the startup packet's options parameter. testStartupParameters() only checks the
    // value on the first backend, check that it is also replayed on another one.
    for (SessionParameter sp : SessionParameters) {
      if (!sp.parameterName.equals("search_path") || sp.expectedValue.length() < 127)
        continue;
      try (Connection conn = getConnectionBuilder()
                                 .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
                                 .withOptions(String.format("-c search_path=%s",
                                     sp.expectedValue.replace(" ", "\\ ")))
                                 .connect();
           Statement stmt = conn.createStatement()) {
        assertEquals(String.format("search_path of length %d from startup options",
            sp.expectedValue.length()),
            sp.expectedValue, fetchParameterValue(stmt, sp));
        checkValueOnNewLogicalConnection(sp);
        checkValueOnNewPhysicalConnection(stmt, sp, sp.expectedValue);
      }
    }

    // Set as a startup packet parameter. PG truncates application_name to NAMEDATALEN - 1.
    final String applicationName = Strings.repeat("a", 200);
    final String expectedApplicationName = applicationName.substring(0, 63);
    SessionParameter appNameSp = new SessionParameter("application_name", "",
        expectedApplicationName, new ExceptionType[] {});
    try (Connection conn = getConnectionBuilder()
                               .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
                               .withApplicationName(applicationName)
                               .connect();
         Statement stmt = conn.createStatement()) {
      assertEquals("application_name from startup packet", expectedApplicationName,
          fetchParameterValue(stmt, appNameSp));
      checkValueOnNewPhysicalConnection(stmt, appNameSp, expectedApplicationName);
    }
  }

  @Test
  public void testInvalidStartupParameter() throws Exception {
    // Test that setting an invalid parameter in startup packet fails at the time of database
    // connection. We use ysqlsh here since we don't want to execute ANY query after connecting,
    // whereas JDBC tries to execute some SET statements after connecting. With JDBC, we try to
    // deploy the state to a transactional backend which fails and we're not able to distinguish
    // it from connection failure.

    // Sleep for some time to wait for the cluster to come up. We have to do this since this
    // driver doesn't have any retry mechanism
    Thread.sleep(5000);

    File pgBinDir = new File(TestUtils.getBuildRootDir(), "postgres/bin");
    File ysqlshExec = new File(pgBinDir, "ysqlsh");
    final InetSocketAddress postgresAddress = miniCluster.getYsqlConnMgrContactPoints().get(0);

    List<String> args = Arrays.asList(
      ysqlshExec.toString(),
      "-h", postgresAddress.getHostName(),
      "-p", Integer.toString(postgresAddress.getPort()),
      "-U", "yugabyte",
      "-v", "ON_ERROR_STOP=1",
      "-c", "\\q"
    );


    Map<String, String> invalidEnv = new HashMap<String, String>();
    invalidEnv.put("PGOPTIONS", "-c geqo=abc");
    assertThrows(
        IOException.class, () -> { ProcessUtil.runProcess(args, Integer.MAX_VALUE, invalidEnv); });

    Map<String, String> validEnv = new HashMap<String, String>();
    invalidEnv.put("PGOPTIONS", "-c geqo=off");
    ProcessUtil.runProcess(args, Integer.MAX_VALUE, validEnv);
  }

  @Test
  public void testSettingOverrideVariableInStartupPacket() throws Exception {
    // Startup parameters are set with the source PGC_S_CLIENT while SET statements are set
    // with the source PGC_S_SESSION. There can be settings with PGC_S_OVERRIDE which would
    // not be overridden with startup options but would get overriden with SET statements.
    // We test this fact with the GUC session_authorization.

    final String roleName = "test_user_session_auth";

    // Connect as yugabyte user to yugabyte db
    try (
        Connection conn =
            getConnectionBuilder().withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
                .withUser("yugabyte").withDatabase("yugabyte").connect();
        Statement stmt = conn.createStatement()) {
      stmt.execute(String.format("CREATE ROLE %s WITH login", roleName));
    }

    // Connect as test user to yugabyte db
    try (
        Connection connTestUser =
            getConnectionBuilder().withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
                .withUser(roleName).withDatabase("yugabyte").connect();
        Statement stmtTestUser = connTestUser.createStatement()) {
      try (ResultSet rs = stmtTestUser.executeQuery("SELECT 1")) {
        assertTrue("SELECT 1 should return a row", rs.next());
      }
    }

    // Execute a global DDL as a workaround for role not applying when startup packet is processed
    try (
        Connection conn =
            getConnectionBuilder().withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
                .withUser("yugabyte").withDatabase("yugabyte").connect();
        Statement stmt = conn.createStatement()) {
      stmt.execute(
          "create role tmp1; grant tmp1 to yugabyte; revoke tmp1 from yugabyte; drop role tmp1;");
    }

    // Try to set session authorization in startup packet
    String sessionAuthOption = String.format("-c session_authorization=%s", roleName);

    try (
        Connection conn = getConnectionBuilder()
            .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR).withUser("yugabyte")
            .withDatabase("yugabyte").withOptions(sessionAuthOption).connect();
        Statement stmt = conn.createStatement()) {

      try (ResultSet rs = stmt.executeQuery("SHOW SESSION AUTHORIZATION")) {
        assertTrue("SHOW SESSION AUTHORIZATION should return a row", rs.next());
        String actualSessionAuth = rs.getString(1);
        assertEquals("yugabyte", actualSessionAuth);
      }
    }
  }

  @Test
  public void testExecutingResetWithinATransaction() throws Exception {
    // Test geqo parameter behavior with startup packet, transaction, SET, RESET, and rollback
    try (Connection conn = getConnectionBuilder()
        .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
        .withOptions("-c geqo=off")
        .connect();
        Statement stmt = conn.createStatement()) {

      // Check that geqo is off from startup packet
      try (ResultSet rs = stmt.executeQuery("SHOW geqo")) {
        assertTrue("SHOW geqo should return a row", rs.next());
        String geqoValue = rs.getString(1);
        assertEquals("geqo should be off from startup packet", "off", geqoValue);
      }

      // Start a transaction
      stmt.execute("BEGIN");

      // Set geqo to on within the transaction
      stmt.execute("SET geqo = on");

      // Check that geqo is now on
      try (ResultSet rs = stmt.executeQuery("SHOW geqo")) {
        assertTrue("SHOW geqo should return a row", rs.next());
        String geqoValue = rs.getString(1);
        assertEquals("geqo should be on after SET", "on", geqoValue);
      }

      // Reset geqo within the transaction
      stmt.execute("RESET geqo");

      // Check that geqo is back to startup value (off)
      try (ResultSet rs = stmt.executeQuery("SHOW geqo")) {
        assertTrue("SHOW geqo should return a row", rs.next());
        String geqoValue = rs.getString(1);
        assertEquals("geqo should be off after RESET", "off", geqoValue);
      }

      // Set geqo to on again to test rollback behavior
      stmt.execute("SET geqo = on");

      // Verify it's on before rollback
      try (ResultSet rs = stmt.executeQuery("SHOW geqo")) {
        assertTrue("SHOW geqo should return a row", rs.next());
        String geqoValue = rs.getString(1);
        assertEquals("geqo should be on before rollback", "on", geqoValue);
      }

      // Rollback the transaction
      stmt.execute("ROLLBACK");

      // Check that geqo is back to startup value (off) after rollback
      try (ResultSet rs = stmt.executeQuery("SHOW geqo")) {
        assertTrue("SHOW geqo should return a row", rs.next());
        String geqoValue = rs.getString(1);
        assertEquals("geqo should be off after rollback", "off", geqoValue);
      }
    }
  }

  @Test
  public void testSettingBackendContextVariable() throws Exception {
    try (Connection conn = getConnectionBuilder()
        .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
        .withOptions("-c ignore_system_indexes=true")
        .connect();
        Statement stmt = conn.createStatement()) {

      // Verify the startup option works correctly on all backends in the pool
      for (int i = 0; i < 5; i++) {
        try (ResultSet rs = stmt.executeQuery("SHOW ignore_system_indexes")) {
          assertTrue("SHOW ignore_system_indexes should return a row", rs.next());
          String value = rs.getString(1);
          assertEquals("ignore_system_indexes should be on", "on", value);
        }
      }

      // PGC_BACKEND parameters cannot be set after connection start
      try {
        stmt.execute("SET ignore_system_indexes = on");
        fail("SET ignore_system_indexes should have failed");
      } catch (Exception e) {
        assertTrue("Expected error about parameter cannot be set after connection start",
            e.getMessage().contains("cannot be set after connection start"));
      }
    }
  }

  // With a single backend, a PGC_BACKEND startup parameter of A must be undone when the backend
  // is reset for B, and reapplied when A is deployed again.
  @Test
  public void testBackendContextStartupParameterDoesNotLeak() throws Exception {
    restartClusterWithAdditionalFlags(Collections.emptyMap(), SINGLE_BACKEND_FLAGS);

    try (Connection connA = getConnectionBuilder()
            .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
            .withOptions("-c ignore_system_indexes=on")
            .connect();
         Connection connB = getConnectionBuilder()
            .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
            .connect();
         Statement stmtA = connA.createStatement();
         Statement stmtB = connB.createStatement()) {
      for (int i = 0; i < 3; i++) {
        try (ResultSet rs = stmtA.executeQuery("SHOW ignore_system_indexes")) {
          assertTrue("SHOW ignore_system_indexes should return a row", rs.next());
          assertEquals("A's startup value should be applied", "on", rs.getString(1));
        }
        try (ResultSet rs = stmtB.executeQuery("SHOW ignore_system_indexes")) {
          assertTrue("SHOW ignore_system_indexes should return a row", rs.next());
          assertEquals("A's startup value should not leak to B", "off", rs.getString(1));
        }
      }
    }
  }

  @Test
  public void testUpdatingRuntimeFlagPGCSession() throws Exception {
    try (
        Connection conn =
            getConnectionBuilder().withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
                .withUser("yugabyte").withDatabase("yugabyte").connect();
        Statement stmt = conn.createStatement()) {
      try (ResultSet rs = stmt.executeQuery("SHOW yb_ash_sample_size")) {
        assertTrue("expected one row for yb_ash_sample_size", rs.next());
        int value = rs.getInt(1);
        assertEquals("yb_ash_sample_size should be 500", 500, value);
      }

      for (HostAndPort tServer : miniCluster.getTabletServers().keySet()) {
        setServerFlag(tServer, "ysql_yb_ash_sample_size", "600");
      }

      try (ResultSet rs = stmt.executeQuery("SHOW yb_ash_sample_size")) {
        assertTrue("expected one row for yb_ash_sample_size", rs.next());
        int value = rs.getInt(1);
        assertEquals("yb_ash_sample_size should be 600", 600, value);
      }
    }
  }

  private void updateRuntimeFlagPGCBackend() throws Exception {
    try (
        Connection conn =
            getConnectionBuilder().withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
                .withUser("yugabyte").withDatabase("yugabyte").connect();
        Statement stmt = conn.createStatement()) {
      try (ResultSet rs = stmt.executeQuery("SHOW ignore_system_indexes")) {
        assertTrue("expected one row for ignore_system_indexes", rs.next());
        boolean value = rs.getBoolean(1);
        assertFalse("ignore_system_indexes should be false", value);
      }

      for (HostAndPort tServer : miniCluster.getTabletServers().keySet()) {
        setServerFlag(tServer, "ysql_pg_conf_csv", "ignore_system_indexes=true");
      }

      try (ResultSet rs = stmt.executeQuery("SHOW ignore_system_indexes")) {
        assertTrue("expected one row for ignore_system_indexes", rs.next());
        boolean value = rs.getBoolean(1);
        assertFalse("ignore_system_indexes should be false in the same session even after SIGHUP",
            value);
      }

      try (
          Connection newConn =
              getConnectionBuilder().withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
                  .withUser("yugabyte").withDatabase("yugabyte").connect();
          Statement newStmt = newConn.createStatement()) {
        try (ResultSet rs = newStmt.executeQuery("SHOW ignore_system_indexes")) {
          assertTrue("expected one row for ignore_system_indexes", rs.next());
          boolean value = rs.getBoolean(1);
          assertTrue("ignore_system_indexes should be true in the new session", value);
        }
      }

      try (ResultSet rs = stmt.executeQuery("SHOW ignore_system_indexes")) {
        assertTrue("expected one row for ignore_system_indexes", rs.next());
        boolean value = rs.getBoolean(1);
        assertFalse("ignore_system_indexes should be false in the same session even after SIGHUP",
            value);
      }
    }
  }

  @Test
  public void testUpdatingRuntimeFlagPGCBackendAuthBackend() throws Exception {
    Map<String, String> tserverFlags = new HashMap<>();
    tserverFlags.put("ysql_conn_mgr_alter_guc_adoption_strategy", "connection_static");
    tserverFlags.put("ysql_conn_mgr_alter_guc_stale_backend_ttl_ms", Integer.toString(-1));
    tserverFlags.put("ysql_conn_mgr_max_conns_per_db", "6");
    tserverFlags.put("ysql_conn_mgr_use_auth_backend", "true");
    restartClusterWithAdditionalFlags(java.util.Collections.emptyMap(), tserverFlags);

    updateRuntimeFlagPGCBackend();
  }

  @Test
  public void testUpdatingRuntimeFlagPGCBackendAuthPassthrough() throws Exception {
    Map<String, String> tserverFlags = new HashMap<>();
    tserverFlags.put("ysql_conn_mgr_alter_guc_adoption_strategy", "connection_static");
    tserverFlags.put("ysql_conn_mgr_alter_guc_stale_backend_ttl_ms", Integer.toString(-1));
    tserverFlags.put("ysql_conn_mgr_max_conns_per_db", "6");
    tserverFlags.put("ysql_conn_mgr_use_auth_backend", "false");
    restartClusterWithAdditionalFlags(java.util.Collections.emptyMap(), tserverFlags);

    updateRuntimeFlagPGCBackend();
  }

  private List<Double> fetchRandomValues(Statement stmt, int count) throws Exception {
    List<Double> values = new ArrayList<>();
    for (int i = 0; i < count; i++) {
      ResultSet rs = stmt.executeQuery("SELECT random()");
      assertTrue(rs.next());
      values.add(rs.getDouble(1));
    }
    return values;
  }

  @Test
  public void testSeedMakesConnectionSticky() throws Exception {
    for (String setSeed : Arrays.asList("SET seed = 0.5", "SELECT setseed(0.5)")) {
      try (Connection conn = getConnectionBuilder()
              .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
              .connect();
           Statement stmt = conn.createStatement()) {
        stmt.execute(setSeed);
        List<Double> first = fetchRandomValues(stmt, 5);
        assertConnectionStickyState(stmt, true);

        stmt.execute(setSeed);
        assertEquals(first, fetchRandomValues(stmt, 5));

        // PG16+ rejects RESET seed (GUC_NO_RESET); DISCARD ALL still runs.
        stmt.execute("DISCARD ALL");
        assertConnectionStickyState(stmt, true);
      }
    }

    // Setting seed through startup packet doesn't do anything in vanilla PG
    // since its check hook only allows interactive sets (>= PGC_S_INTERACTIVE).
    // So we don't make the connection sticky with ConnMgr.
    try (Connection conn = getConnectionBuilder()
            .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
            .withOptions("-c seed=0.5")
            .connect();
         Statement stmt = conn.createStatement()) {
      assertConnectionStickyState(stmt, false);
    }
  }

  @Test
  public void testTextSearchConfigMakesConnectionSticky() throws Exception {
    restartClusterWithAdditionalFlags(Collections.emptyMap(), SINGLE_BACKEND_FLAGS);
    for (boolean startupPacket : new boolean[] {false, true}) {
      for (boolean rename : new boolean[] {false, true}) {
        String cfg = "cm_ts_cfg_" + (startupPacket ? "startup" : "set") +
            (rename ? "_rename" : "_drop");
        checkStickyAfterObjectChange("default_text_search_config", "public." + cfg,
            startupPacket,
            "CREATE TEXT SEARCH CONFIGURATION public." + cfg + " (COPY = english)",
            rename ?
                "ALTER TEXT SEARCH CONFIGURATION public." + cfg + " RENAME TO " + cfg + "_new" :
                "DROP TEXT SEARCH CONFIGURATION public." + cfg,
            "DROP TEXT SEARCH CONFIGURATION IF EXISTS public." + cfg,
            "DROP TEXT SEARCH CONFIGURATION IF EXISTS public." + cfg + "_new");
      }
    }
  }

  // The client sets default_table_access_method by SET or in the startup packet, then another
  // session drops the access method. The client doesn't hold the only backend, so a second client
  // takes it. The client's next query replays the value on that backend, and only CREATE TABLE
  // fails, as in Postgres.
  @Test
  public void testTableAccessMethodReplaysAfterDrop() throws Exception {
    restartClusterWithAdditionalFlags(Collections.emptyMap(), SINGLE_BACKEND_FLAGS);
    try (Connection pg = connectToPostgres();
         Statement pgStmt = pg.createStatement()) {
      for (boolean startupPacket : new boolean[] {false, true}) {
        String am = "cm_am_" + (startupPacket ? "startup" : "set");
        pgStmt.execute("CREATE ACCESS METHOD " + am + " TYPE TABLE HANDLER heap_tableam_handler");
        try {
          ConnectionBuilder builder = getConnectionBuilder()
              .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR);
          if (startupPacket) {
            builder = builder.withOptions("-c default_table_access_method=" + am);
          }
          try (Connection conn = builder.connect();
               Statement stmt = conn.createStatement()) {
            if (!startupPacket) {
              stmt.execute("SET default_table_access_method = '" + am + "'");
            }
            pgStmt.execute("DROP ACCESS METHOD " + am);

            startQueuedClient().assertServed();
            assertSettingValues(stmt, new String[] {"default_table_access_method", am});
            try {
              stmt.execute("CREATE TABLE cm_am_tbl (a int)");
              fail("CREATE TABLE should have failed");
            } catch (Exception e) {
              assertTrue(e.getMessage(),
                  e.getMessage().contains("access method \"" + am + "\" does not exist"));
            }
          }
        } finally {
          pgStmt.execute("DROP ACCESS METHOD IF EXISTS " + am);
        }
      }
    }
  }

  // The client sets default_tablespace by SET or in the startup packet, then another session
  // drops the tablespace. A second client takes the only backend, then the client's next query
  // replays the value on it. As in Postgres, CREATE TABLE then uses the database's tablespace.
  @Test
  public void testDefaultTablespaceReplaysAfterDrop() throws Exception {
    restartClusterWithAdditionalFlags(Collections.emptyMap(), SINGLE_BACKEND_FLAGS);
    try (Connection pg = connectToPostgres();
         Statement pgStmt = pg.createStatement()) {
      for (boolean startupPacket : new boolean[] {false, true}) {
        String ts = "cm_ts_" + (startupPacket ? "startup" : "set");
        String table = ts + "_tbl";
        pgStmt.execute("CREATE TABLESPACE " + ts + " LOCATION '/invalid'");
        try {
          ConnectionBuilder builder = getConnectionBuilder()
              .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR);
          if (startupPacket) {
            builder = builder.withOptions("-c default_tablespace=" + ts);
          }
          try (Connection conn = builder.connect();
               Statement stmt = conn.createStatement()) {
            if (!startupPacket) {
              stmt.execute("SET default_tablespace = '" + ts + "'");
            }
            pgStmt.execute("DROP TABLESPACE " + ts);

            startQueuedClient().assertServed();
            assertSettingValues(stmt, new String[] {"default_tablespace", ts});
            stmt.execute("CREATE TABLE " + table + " (a int)");
            ResultSet rs = stmt.executeQuery(
                "SELECT reltablespace FROM pg_class WHERE relname = '" + table + "'");
            assertTrue(rs.next());
            assertEquals(0L, rs.getLong(1));
          }
        } finally {
          pgStmt.execute("DROP TABLE IF EXISTS " + table);
          pgStmt.execute("DROP TABLESPACE IF EXISTS " + ts);
        }
      }
    }
  }

  // The client sets yb_read_time and another setting, so its next deploy carries more than one
  // value. A second client takes the only backend, then the client's next query replays both on
  // it, and both must come back. yb_read_time's check hook, which rejects a transaction block, is
  // skipped on replay, so this doesn't show that the replay runs outside one.
  @Test
  public void testReadTimeReplaysWithOtherSettings() throws Exception {
    restartClusterWithAdditionalFlags(Collections.emptyMap(), SINGLE_BACKEND_FLAGS);
    try (Connection conn = getConnectionBuilder()
             .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
             .connect();
         Statement stmt = conn.createStatement()) {
      ResultSet rs = stmt.executeQuery(
          "SELECT (extract(epoch from now()) * 1000000)::bigint::text");
      assertTrue(rs.next());
      String readTime = rs.getString(1);
      stmt.execute("SET TimeZone = 'Asia/Kolkata'");
      stmt.execute("SET yb_read_time = '" + readTime + "'");

      startQueuedClient().assertServed();
      assertSettingValues(stmt,
          new String[] {"TimeZone", "Asia/Kolkata"},
          new String[] {"yb_read_time", readTime});
    }
  }

  // Client B sets temp_buffers. Client A then writes to a temp table on the only backend and rolls
  // back, so the backend keeps its local buffers but A isn't sticky. B's next query replays
  // temp_buffers on that backend and must still succeed.
  @Test
  public void testTempBuffersReplayAfterRolledBackTempTable() throws Exception {
    restartClusterWithAdditionalFlags(Collections.emptyMap(), SINGLE_BACKEND_FLAGS);
    ConnectionBuilder builder = getConnectionBuilder()
        .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR);
    try (Connection connB = builder.connect();
         Statement stmtB = connB.createStatement();
         Connection connA = builder.connect();
         Statement stmtA = connA.createStatement()) {
      stmtB.execute("SET temp_buffers = 2000");

      stmtA.execute("BEGIN");
      stmtA.execute("CREATE TEMP TABLE cm_temp_buffers_tbl (a int)");
      stmtA.execute("INSERT INTO cm_temp_buffers_tbl VALUES (1)");
      stmtA.execute("ROLLBACK");

      assertSettingValues(stmtB, new String[] {"temp_buffers", "16000kB"});
    }
  }

  // Client B sets plpgsql GUCs before the only backend has loaded plpgsql. Client A then runs a
  // DO block, which loads plpgsql there. B's next query replays the values on that backend and
  // must get them back.
  @Test
  public void testPlaceholderReplayAfterExtensionLoad() throws Exception {
    restartClusterWithAdditionalFlags(Collections.emptyMap(), SINGLE_BACKEND_FLAGS);
    ConnectionBuilder builder = getConnectionBuilder()
        .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR);
    try (Connection connB = builder.connect();
         Statement stmtB = connB.createStatement();
         Connection connA = builder.connect();
         Statement stmtA = connA.createStatement()) {
      stmtB.execute("SET plpgsql.extra_warnings = 'all'");
      stmtB.execute("SET plpgsql.extra_errors = 'shadowed_variables'");

      stmtA.execute("DO $$ BEGIN END $$");

      assertSettingValues(stmtB,
          new String[] {"plpgsql.extra_warnings", "all"},
          new String[] {"plpgsql.extra_errors", "shadowed_variables"});
    }
  }

  // The client sets values that SQL would need to quote or escape. A second client takes the only
  // backend, then the client's next query replays them on it. They must come back unchanged.
  @Test
  public void testSessionValuesNeedingQuotesReplay() throws Exception {
    restartClusterWithAdditionalFlags(Collections.emptyMap(), SINGLE_BACKEND_FLAGS);
    String[][] settings = {
        {"application_name", "it's a \\ test; SET work_mem = 1"},
        {"search_path", "\"a,b\", \"it's\", \"x;y\", public"},
        {"cm_test.value", "quote ' backslash \\ semicolon ; E'x'"},
        {"DateStyle", "ISO, DMY"},
    };
    try (Connection conn = getConnectionBuilder()
             .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
             .connect();
         Statement stmt = conn.createStatement()) {
      for (String[] setting : settings) {
        ResultSet rs = stmt.executeQuery(
            "SELECT set_config('" + setting[0] + "', " +
            "'" + setting[1].replace("'", "''") + "', false)");
        assertTrue(rs.next());
      }
      assertSettingValues(stmt, settings);

      startQueuedClient().assertServed();
      assertSettingValues(stmt, settings);
    }
  }

  // The client sets custom settings whose names SQL would need to quote: a reserved word as the
  // second part. A second client takes the only backend, then the client's next query replays
  // them on it. The client must stay connected and get them back.
  @Test
  public void testCustomSettingNamesNeedingQuotesReplay() throws Exception {
    restartClusterWithAdditionalFlags(Collections.emptyMap(), SINGLE_BACKEND_FLAGS);
    String[][] settings = {
        {"app.user", "alice"},
        {"app.select", "s"},
        {"app.table", "t"},
        {"app.from", "f"}
    };
    try (Connection conn = getConnectionBuilder()
             .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
             .connect();
         Statement stmt = conn.createStatement()) {
      for (String[] setting : settings) {
        stmt.execute("SET \"" + setting[0] + "\" = '" + setting[1] + "'");
      }
      assertCustomSettingValues(stmt, settings);

      startQueuedClient().assertServed();
      assertCustomSettingValues(stmt, settings);
    }
  }

  private static void assertCustomSettingValues(Statement stmt, String[]... settings)
      throws Exception {
    for (String[] setting : settings) {
      ResultSet rs = stmt.executeQuery("SELECT current_setting('" + setting[0] + "')");
      assertTrue(rs.next());
      assertEquals(setting[0], setting[1], rs.getString(1));
    }
  }

  // A SET of these GUCs makes the connection sticky. A value from ALTER ROLE/DATABASE ... SET or
  // from the config file (ysql_pg_conf_csv), at startup or on SIGHUP, is applied by every backend
  // of the pool, so it must not.
  private static final String[][] STICKY_ON_SET_SETTINGS = {
      {"temp_tablespaces", "pg_default"},
      {"yb_read_after_commit_visibility", "relaxed"},
  };

  // Not in STICKY_ON_SET_SETTINGS: a role override applied by every backend of the pool would
  // change how the DDL in those tests is handled.
  private static final String[][] XCLUSTER_STICKY_ON_SET_SETTINGS = {
      {"yb_xcluster_ddl_replication.enable_manual_ddl_replication", "on"},
      {"yb_xcluster_ddl_replication.TEST_replication_role_override", "SOURCE"},
  };

  private static final String[][] ALL_STICKY_ON_SET_SETTINGS =
      Stream.concat(Arrays.stream(STICKY_ON_SET_SETTINGS),
                    Arrays.stream(XCLUSTER_STICKY_ON_SET_SETTINGS))
          .toArray(String[][]::new);

  // Each case uses a new role or database, so its pool starts a backend after the ALTER.
  @Test
  public void testRoleAndDatabaseSettingsDontMakeConnectionSticky() throws Exception {
    restartClusterWithAdditionalFlags(Collections.emptyMap(), SINGLE_BACKEND_FLAGS);
    try (Connection pg = connectToPostgres();
         Statement pgStmt = pg.createStatement()) {
      pgStmt.execute("CREATE ROLE cm_settings_role LOGIN");
      pgStmt.execute("CREATE DATABASE cm_settings_db");
      try {
        checkAlterSettingsDontMakeConnectionSticky(pgStmt, "ROLE cm_settings_role",
            getConnectionBuilder()
                .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
                .withUser("cm_settings_role"));
        checkAlterSettingsDontMakeConnectionSticky(pgStmt, "DATABASE cm_settings_db",
            getConnectionBuilder()
                .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
                .withDatabase("cm_settings_db"));
      } finally {
        pgStmt.execute("DROP DATABASE IF EXISTS cm_settings_db");
        pgStmt.execute("DROP ROLE IF EXISTS cm_settings_role");
      }
    }
  }

  private void checkAlterSettingsDontMakeConnectionSticky(Statement pgStmt, String target,
      ConnectionBuilder builder) throws Exception {
    for (String[] setting : STICKY_ON_SET_SETTINGS) {
      pgStmt.execute("ALTER " + target + " SET " + setting[0] + " = '" + setting[1] + "'");
    }
    try (Connection conn = builder.connect();
         Statement stmt = conn.createStatement()) {
      assertSettingValues(stmt, STICKY_ON_SET_SETTINGS);
      // Both clients connect after the ALTERs, so they get the same LCV and can share the backend.
      startQueuedClient(builder).assertServed();
    }
    assertSetMakesConnectionSticky(builder);
  }

  // The backend applies a reloaded ysql_pg_conf_csv while serving the client, so the check hooks
  // run on a Connection Manager backend.
  @Test
  public void testSighupSettingsDontMakeConnectionSticky() throws Exception {
    restartClusterWithAdditionalFlags(Collections.emptyMap(), SINGLE_BACKEND_FLAGS);
    ConnectionBuilder builder = getConnectionBuilder()
        .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR);
    List<String> confEntries = new ArrayList<>();
    for (String[] setting : STICKY_ON_SET_SETTINGS) {
      confEntries.add(setting[0] + "=" + setting[1]);
    }
    try (Connection conn = builder.connect();
         Statement stmt = conn.createStatement()) {
      int pid = queryInt(stmt, "SELECT pg_backend_pid()");
      for (HostAndPort tServer : miniCluster.getTabletServers().keySet()) {
        setServerFlag(tServer, "ysql_pg_conf_csv", String.join(",", confEntries));
      }
      TestUtils.waitFor(() -> {
        ResultSet rs = stmt.executeQuery("SHOW " + STICKY_ON_SET_SETTINGS[0][0]);
        return rs.next() && rs.getString(1).equals(STICKY_ON_SET_SETTINGS[0][1]);
      }, 30000);
      assertEquals(pid, queryInt(stmt, "SELECT pg_backend_pid()"));
      assertSettingValues(stmt, STICKY_ON_SET_SETTINGS);
      // The reload doesn't bump the LCV, since only PGC_BACKEND GUCs do, so the second client can
      // share the client's backend. With a single backend, it is served only if the client isn't
      // sticky.
      startQueuedClient(builder).assertServed();
    }
    assertSetMakesConnectionSticky(builder);
  }

  // A startup-packet value is replayed by Connection Manager on any backend the client moves to,
  // like a SET, so it makes the connection sticky.
  @Test
  public void testStartupSettingsMakeConnectionSticky() throws Exception {
    restartClusterWithAdditionalFlags(Collections.emptyMap(), SINGLE_BACKEND_FLAGS);
    for (String[] setting : ALL_STICKY_ON_SET_SETTINGS) {
      QueuedClient queued;
      try (Connection conn = getConnectionBuilder()
               .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
               .withOptions("-c " + setting[0] + "=" + setting[1])
               .connect();
           Statement stmt = conn.createStatement()) {
        assertSettingValues(stmt, setting);
        queued = startQueuedClient();
        queued.assertBlocked();
      }
      queued.assertServed();
    }
  }

  // SET LOCAL, a function's SET clause and RESET leave nothing for Connection Manager to replay on
  // another backend, so they don't make the connection sticky. Neither does the end-of-transaction
  // restore of a SET LOCAL.
  @Test
  public void testScopedSettingsAndResetDontMakeConnectionSticky() throws Exception {
    restartClusterWithAdditionalFlags(Collections.emptyMap(), SINGLE_BACKEND_FLAGS);
    try (Connection pg = connectToPostgres();
         Statement pgStmt = pg.createStatement()) {
      for (String[] setting : ALL_STICKY_ON_SET_SETTINGS) {
        // The check hook of yb_read_after_commit_visibility rejects SET LOCAL.
        if (!setting[0].equals("yb_read_after_commit_visibility")) {
          for (String end : new String[] {"COMMIT", "ROLLBACK"}) {
            assertNotSticky(stmt -> {
              stmt.execute("BEGIN");
              stmt.execute("SET LOCAL " + setting[0] + " = '" + setting[1] + "'");
              assertSettingValues(stmt, setting);
              stmt.execute(end);
            });
          }
        }

        pgStmt.execute("CREATE FUNCTION cm_scoped_setting_fn() RETURNS text LANGUAGE sql " +
            "SET " + setting[0] + " = '" + setting[1] + "' " +
            "AS $$ SELECT current_setting('" + setting[0] + "') $$");
        try {
          assertNotSticky(stmt -> {
            ResultSet rs = stmt.executeQuery("SELECT cm_scoped_setting_fn()");
            assertTrue(rs.next());
            assertEquals(setting[1], rs.getString(1));
          });
        } finally {
          pgStmt.execute("DROP FUNCTION cm_scoped_setting_fn()");
        }

        assertNotSticky(stmt -> stmt.execute("RESET " + setting[0]));
      }
    }
  }

  private interface StatementAction {
    void run(Statement stmt) throws Exception;
  }

  // With a single backend per pool, a second client is served while the first one stays connected
  // only if the first one isn't sticky.
  private void assertNotSticky(StatementAction action) throws Exception {
    ConnectionBuilder builder = getConnectionBuilder()
        .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR);
    try (Connection conn = builder.connect();
         Statement stmt = conn.createStatement()) {
      action.run(stmt);
      startQueuedClient(builder).assertServed();
    }
  }

  private void assertSettingValues(Statement stmt, String[]... settings) throws Exception {
    for (String[] setting : settings) {
      ResultSet rs = stmt.executeQuery("SHOW " + setting[0]);
      assertTrue(rs.next());
      assertEquals(setting[1], rs.getString(1));
    }
  }

  // With a single backend per pool, a second client is queued while the first one is sticky.
  private void assertSetMakesConnectionSticky(ConnectionBuilder builder) throws Exception {
    for (String[] setting : STICKY_ON_SET_SETTINGS) {
      QueuedClient queued;
      try (Connection conn = builder.connect();
           Statement stmt = conn.createStatement()) {
        stmt.execute("SET " + setting[0] + " = '" + setting[1] + "'");
        queued = startQueuedClient(builder);
        queued.assertBlocked();
      }
      queued.assertServed();
    }
  }

  // The client sets guc to value, then another session changes the object it names. With a single
  // backend, a second client is queued behind the client. If the client were not sticky, the
  // second client would take the backend, and the client's next query would replay value on it
  // and fail, since the name no longer resolves.
  private void checkStickyAfterObjectChange(String guc, String value, boolean startupPacket,
      String createSql, String changeSql, String... cleanupSqls) throws Exception {
    try (Connection pg = connectToPostgres();
         Statement pgStmt = pg.createStatement()) {
      pgStmt.execute(createSql);
      try {
        ConnectionBuilder builder = getConnectionBuilder()
            .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR);
        if (startupPacket) {
          builder = builder.withOptions("-c " + guc + "=" + value);
        }
        QueuedClient queued;
        try (Connection conn = builder.connect();
             Statement stmt = conn.createStatement()) {
          if (!startupPacket) {
            stmt.execute("SET " + guc + " = '" + value + "'");
          }
          int pid = queryInt(stmt, "SELECT pg_backend_pid()");
          pgStmt.execute(changeSql);

          queued = startQueuedClient();
          queued.assertBlocked();
          assertEquals(pid, queryInt(stmt, "SELECT pg_backend_pid()"));
          ResultSet rs = stmt.executeQuery("SHOW " + guc);
          assertTrue(rs.next());
          assertEquals(value, rs.getString(1));
        }
        queued.assertServed();
      } finally {
        for (String sql : cleanupSqls) {
          pgStmt.execute(sql);
        }
      }
    }
  }

  // With a single backend, B's query resets the backend to defaults, so A's next query has to
  // replay both its startup parameter ('G' packet) and its SET on it. Postgres reports those
  // GUC_REPORT variables again, but A already knows their values and must not be sent a
  // ParameterStatus for them. A SET issued by A afterwards must still be reported.
  @Test
  public void testNoParameterStatusDuringDeploy() throws Exception {
    restartClusterWithAdditionalFlags(Collections.emptyMap(), SINGLE_BACKEND_FLAGS);

    try (WireConn a = rawConnBuilder().startupParam("application_name", "deploy_a").connect();
         WireConn b = rawConnBuilder().connect()) {
      PipelineResult r = a.createPipeline()
          .query("SET TimeZone = 'America/Sao_Paulo'")
          .run();
      assertEquals(Arrays.asList(new Pair<>("TimeZone", "America/Sao_Paulo")),
          r.parameterStatuses());

      r = b.createPipeline()
          .query("SHOW TimeZone").rowCount(1)
          .run();
      assertEquals(Collections.emptyList(), r.parameterStatuses());

      r = a.createPipeline()
          .query("SHOW application_name").row("deploy_a")
          .query("SHOW TimeZone").row("America/Sao_Paulo")
          .run();
      assertEquals(Collections.emptyList(), r.parameterStatuses());

      r = b.createPipeline()
          .query("SHOW TimeZone").rowCount(1)
          .run();
      assertEquals(Collections.emptyList(), r.parameterStatuses());

      r = a.createPipeline()
          .query("SET TimeZone = 'America/Sao_Paulo'")
          .query("SET application_name = 'deploy_a'")
          .run();
      assertEquals(Collections.emptyList(), r.parameterStatuses());

      r = a.createPipeline()
          .query("SET TimeZone = 'UTC'")
          .run();
      assertEquals(Arrays.asList(new Pair<>("TimeZone", "UTC")), r.parameterStatuses());
    }
  }

  // The transaction priority bounds check each other on SET, but replay skips that check. A's upper
  // bound starts at 0.5 from a startup parameter, and A then sets lower 0.1, upper 0.8, lower 0.6.
  // B's query resets the only backend to defaults, so A's next query replays its bounds onto a
  // backend whose upper bound is the startup 0.5 again. Lower = 0.6 is above that, and both bounds
  // must still come back.
  @Test
  public void testTxnPriorityBoundsDeploy() throws Exception {
    restartClusterWithAdditionalFlags(Collections.emptyMap(), SINGLE_BACKEND_FLAGS);

    try (WireConn a = rawConnBuilder()
             .startupParam("yb_transaction_priority_upper_bound", "0.5").connect();
         WireConn b = rawConnBuilder().connect()) {
      a.createPipeline()
          .query("SET yb_transaction_priority_lower_bound = 0.1")
          .query("SET yb_transaction_priority_upper_bound = 0.8")
          .query("SET yb_transaction_priority_lower_bound = 0.6")
          .run();

      // B must see the reset backend, or A's next query would not have to replay its bounds.
      b.createPipeline()
          .query("SHOW yb_transaction_priority_upper_bound").row("1")
          .run();

      a.createPipeline()
          .query("SHOW yb_transaction_priority_lower_bound").row("0.6")
          .query("SHOW yb_transaction_priority_upper_bound").row("0.8")
          .run();
    }
  }

  // The client passes both transaction priority bounds as startup options, and its role's default
  // upper bound is below the startup lower bound. The startup options must win, as in Postgres,
  // instead of the lower bound failing its check against the role's upper bound (#39445).
  @Test
  public void testStartupTxnPriorityBoundsOverrideRoleDefault() throws Exception {
    restartClusterWithAdditionalFlags(Collections.emptyMap(), SINGLE_BACKEND_FLAGS);
    String role = "cm_txn_priority_role";
    try (Connection pgConn = getConnectionBuilder()
             .withConnectionEndpoint(ConnectionEndpoint.POSTGRES)
             .connect();
         Statement pgStmt = pgConn.createStatement()) {
      pgStmt.execute("CREATE ROLE " + role + " LOGIN");
      pgStmt.execute("ALTER ROLE " + role + " SET yb_transaction_priority_upper_bound = 0.5");
    }

    for (ConnectionEndpoint endpoint :
         Arrays.asList(ConnectionEndpoint.POSTGRES, ConnectionEndpoint.YSQL_CONN_MGR)) {
      try (Connection conn = getConnectionBuilder()
               .withConnectionEndpoint(endpoint)
               .withUser(role)
               .withOptions("-c yb_transaction_priority_lower_bound=0.8" +
                            " -c yb_transaction_priority_upper_bound=0.9")
               .connect();
           Statement stmt = conn.createStatement()) {
        assertSettingValues(stmt,
            new String[] {"yb_transaction_priority_lower_bound", "0.8"},
            new String[] {"yb_transaction_priority_upper_bound", "0.9"});
      }
    }
  }

  // Like Postgres, a ParameterStatus is sent only when a GUC_REPORT value differs from the one the
  // client last received, including the value it received at startup.
  @Test
  public void testNoParameterStatusForUnchangedValueAuthPassthrough() throws Exception {
    noParameterStatusForUnchangedValue(false);
  }

  @Test
  public void testNoParameterStatusForUnchangedValueAuthBackend() throws Exception {
    noParameterStatusForUnchangedValue(true);
  }

  private void noParameterStatusForUnchangedValue(boolean useAuthBackend) throws Exception {
    restartClusterWithAdditionalFlags(Collections.emptyMap(),
        Collections.singletonMap("ysql_conn_mgr_use_auth_backend",
            Boolean.toString(useAuthBackend)));

    try (WireConn a = rawConnBuilder().startupParam("application_name", "dedup_a").connect()) {
      PipelineResult r = a.createPipeline()
          .query("SET application_name = 'dedup_a'")
          .run();
      assertEquals(Collections.emptyList(), r.parameterStatuses());

      r = a.createPipeline()
          .query("SET TimeZone = 'America/Sao_Paulo'")
          .query("SET TimeZone = 'America/Sao_Paulo'")
          .run();
      assertEquals(Arrays.asList(new Pair<>("TimeZone", "America/Sao_Paulo")),
          r.parameterStatuses());

      r = a.createPipeline()
          .query("SET TimeZone = 'America/Sao_Paulo'")
          .query("SET application_name = 'dedup_a'")
          .run();
      assertEquals(Collections.emptyList(), r.parameterStatuses());
    }
  }

  // Values reverted by COMMIT of a SET LOCAL, by ROLLBACK and by RESET differ from the last
  // reported value, so they are still reported, exactly as Postgres reports them.
  @Test
  public void testParameterStatusForRevertedValue() throws Exception {
    List<List<Pair<String, String>>> connMgr =
        revertedValueStatuses(ConnectionEndpoint.YSQL_CONN_MGR);
    List<List<Pair<String, String>>> postgres =
        revertedValueStatuses(ConnectionEndpoint.POSTGRES);
    assertEquals(postgres, connMgr);

    assertEquals(Arrays.asList(new Pair<>("TimeZone", "America/Sao_Paulo")), connMgr.get(0));
    assertEquals(Arrays.asList(new Pair<>("TimeZone", "Asia/Kolkata"),
                               new Pair<>("TimeZone", "America/Sao_Paulo")),
        connMgr.get(1));
    assertEquals(Arrays.asList(new Pair<>("TimeZone", "Asia/Tokyo"),
                               new Pair<>("TimeZone", "America/Sao_Paulo")),
        connMgr.get(2));
    assertEquals(1, connMgr.get(3).size());
    assertEquals(Collections.emptyList(), connMgr.get(4));
  }

  private List<List<Pair<String, String>>> revertedValueStatuses(ConnectionEndpoint endpoint)
      throws Exception {
    List<List<Pair<String, String>>> statuses = new ArrayList<>();
    try (WireConn c = rawConnBuilder().endpoint(endpoint).connect()) {
      statuses.add(c.createPipeline()
          .query("SET TimeZone = 'America/Sao_Paulo'")
          .run().parameterStatuses());
      statuses.add(c.createPipeline()
          .query("BEGIN")
          .query("SET LOCAL TimeZone = 'Asia/Kolkata'")
          .query("COMMIT")
          .run().parameterStatuses());
      statuses.add(c.createPipeline()
          .query("BEGIN")
          .query("SET TimeZone = 'Asia/Tokyo'")
          .query("ROLLBACK")
          .run().parameterStatuses());
      statuses.add(c.createPipeline()
          .query("RESET TimeZone")
          .run().parameterStatuses());
      statuses.add(c.createPipeline()
          .query("RESET TimeZone")
          .run().parameterStatuses());
    }
    return statuses;
  }
}
