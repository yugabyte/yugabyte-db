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
import java.util.ArrayList;
import java.util.List;
import java.util.Map;
import java.util.concurrent.Callable;
import java.util.concurrent.ExecutionException;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.Future;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.TimeoutException;

import org.junit.After;

/**
 * Shared helpers for the TestPgTxnSite* classes: transaction cases derived from code sites
 * (read point, locking, write buffering, retry, fast path). Each test stages one case with two or
 * more sessions and asserts the PostgreSQL behaviour, or the documented YSQL rule where one exists.
 */
public abstract class TxnSiteTestBase extends BasePgSQLTest {
  /** How long a session must stay blocked before the test treats it as waiting. */
  protected static final long WAIT_PROBE_MS = 2000;

  protected final ExecutorService pool = Executors.newCachedThreadPool();
  private final List<Connection> opened = new ArrayList<>();

  @Override
  protected Map<String, String> getTServerFlags() {
    Map<String, String> flags = super.getTServerFlags();
    // Release builds map READ COMMITTED to REPEATABLE READ unless this is on.
    flags.put("yb_enable_read_committed_isolation", "true");
    flags.put("ysql_enable_auto_analyze", "false");
    return flags;
  }

  @Override
  protected int getInitialNumTServers() {
    return 1;
  }

  @Override
  protected int getReplicationFactor() {
    return 1;
  }

  @After
  public void closeTxnSiteConnections() throws Exception {
    pool.shutdownNow();
    for (Connection c : opened) {
      try {
        c.close();
      } catch (SQLException e) {
        // Already closed or broken by the test.
      }
    }
    opened.clear();
  }

  /** A session in autocommit mode with a statement timeout so no step waits forever. */
  protected Connection session() throws Exception {
    Connection c = getConnectionBuilder().connect();
    opened.add(c);
    try (Statement s = c.createStatement()) {
      s.execute("SET statement_timeout = '60s'");
    }
    return c;
  }

  protected TxnSiteWireClient wire() throws Exception {
    return new TxnSiteWireClient(getPgHost(0), getPgPort(0), TEST_PG_USER, DEFAULT_PG_DATABASE);
  }

  protected static void exec(Connection c, String... sqls) throws SQLException {
    try (Statement s = c.createStatement()) {
      for (String sql : sqls) {
        s.execute(sql);
      }
    }
  }

  protected static long longValue(Connection c, String sql) throws SQLException {
    try (Statement s = c.createStatement(); ResultSet rs = s.executeQuery(sql)) {
      assertTrue("no row from: " + sql, rs.next());
      return rs.getLong(1);
    }
  }

  protected static String stringValue(Connection c, String sql) throws SQLException {
    try (Statement s = c.createStatement(); ResultSet rs = s.executeQuery(sql)) {
      assertTrue("no row from: " + sql, rs.next());
      return rs.getString(1);
    }
  }

  /** All rows of a query as "c1,c2,..." strings, in result order. */
  protected static List<String> rows(Connection c, String sql) throws SQLException {
    List<String> res = new ArrayList<>();
    try (Statement s = c.createStatement(); ResultSet rs = s.executeQuery(sql)) {
      int n = rs.getMetaData().getColumnCount();
      while (rs.next()) {
        StringBuilder sb = new StringBuilder();
        for (int i = 1; i <= n; i++) {
          if (i > 1) {
            sb.append(',');
          }
          sb.append(rs.getString(i));
        }
        res.add(sb.toString());
      }
    }
    return res;
  }

  /** CREATE TABLE name (k int, v int, PRIMARY KEY (k ASC)) with rows (k, 10 * k) for k in keys. */
  protected static void createKv(Connection c, String name, boolean noopUpdateTrigger, int... keys)
      throws SQLException {
    exec(c, "DROP TABLE IF EXISTS " + name + " CASCADE",
         "CREATE TABLE " + name + " (k int, v int, PRIMARY KEY (k ASC))");
    for (int k : keys) {
      exec(c, "INSERT INTO " + name + " VALUES (" + k + ", " + (10 * k) + ")");
    }
    if (noopUpdateTrigger) {
      // A row trigger makes PG read the row before writing it, so a conflict with a concurrent
      // writer surfaces as a query-layer retry instead of being resolved inside DocDB.
      exec(c, "CREATE OR REPLACE FUNCTION txn_site_noop() RETURNS trigger LANGUAGE plpgsql AS "
              + "$$ BEGIN RETURN NEW; END $$",
           "CREATE TRIGGER " + name + "_noop BEFORE UPDATE ON " + name
              + " FOR EACH ROW EXECUTE FUNCTION txn_site_noop()");
    }
  }

  protected <T> Future<T> async(Callable<T> task) {
    return pool.submit(task);
  }

  /** True if the task has not finished after waitMs (the session is waiting). */
  protected static boolean stillRunning(Future<?> f, long waitMs) throws Exception {
    try {
      f.get(waitMs, TimeUnit.MILLISECONDS);
      return false;
    } catch (TimeoutException e) {
      return true;
    } catch (ExecutionException e) {
      return false;
    }
  }

  /** Result of a task, or the SQLException it threw. */
  protected static <T> Object outcome(Future<T> f) throws Exception {
    try {
      return f.get(90, TimeUnit.SECONDS);
    } catch (ExecutionException e) {
      return e.getCause();
    }
  }

  protected static String sqlState(Object outcome) {
    return outcome instanceof SQLException ? ((SQLException) outcome).getSQLState() : null;
  }

  protected static void assertNoError(String what, Object outcome) {
    if (outcome instanceof Throwable) {
      Throwable t = (Throwable) outcome;
      fail(what + ": unexpected error " + sqlState(outcome) + " " + t.getMessage());
    }
  }

  protected static void assertSqlState(String what, String expected, Object outcome) {
    assertTrue(what + ": expected SQLSTATE " + expected + ", got " + describe(outcome),
               outcome instanceof SQLException && expected.equals(sqlState(outcome)));
  }

  protected static String describe(Object outcome) {
    if (outcome instanceof SQLException) {
      return "error " + sqlState(outcome) + " " + ((SQLException) outcome).getMessage();
    }
    return "result " + outcome;
  }
}
