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
import java.sql.SQLException;
import java.sql.Statement;
import java.util.ArrayList;
import java.util.List;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.atomic.AtomicIntegerArray;
import java.util.concurrent.atomic.AtomicReference;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.yb.YBTestRunner;
import org.yb.client.TestUtils;
import org.yb.minicluster.MiniYBClusterBuilder;
import org.yb.pgsql.BasePgSQLTest;
import org.yb.pgsql.ConnectionEndpoint;
import org.yb.util.RequiresLinux;

@RequiresLinux
@RunWith(value = YBTestRunner.class)
public class TestConnLimitMultiRoutePool extends BaseYsqlConnMgr {
  private static final int POOL_TIMEOUT_MS = 10000;
  private static final int CLIENTS = 10;
  private static final int LIMIT = 4;
  private static final long LOAD_MS = 5000;

  @Override
  protected void customizeMiniClusterBuilder(MiniYBClusterBuilder builder) {
    super.customizeMiniClusterBuilder(builder);
    disableWarmupRandomMode(builder);
    builder.addCommonTServerFlag("ysql_conn_mgr_pool_timeout",
        Integer.toString(POOL_TIMEOUT_MS));
    builder.addCommonTServerFlag("ysql_conn_mgr_stats_interval",
        Integer.toString(BasePgSQLTest.CONNECTIONS_STATS_UPDATE_INTERVAL_SECS));
  }

  private void execDirect(String sql) throws Exception {
    try (Connection conn = getConnectionBuilder()
             .withTServer(TSERVER_IDX)
             .withConnectionEndpoint(ConnectionEndpoint.POSTGRES)
             .connect();
         Statement stmt = conn.createStatement()) {
      stmt.execute(sql);
    }
  }

  private List<Connection> connectAll(int n, String db, String user) throws Exception {
    List<Connection> conns = new ArrayList<>();
    for (int i = 0; i < n; ++i) {
      conns.add(getConnectionBuilder()
          .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
          .withDatabase(db)
          .withUser(user)
          .connect());
    }
    return conns;
  }

  // Each client starts 100 ms after the previous one, so the backends started first are up before
  // the rest arrive. Returns the transactions run on each connection.
  private int[] runLoad(List<Connection> conns) throws Exception {
    long deadline = System.currentTimeMillis() + LOAD_MS;
    AtomicIntegerArray txns = new AtomicIntegerArray(conns.size());
    AtomicReference<Exception> error = new AtomicReference<>();
    List<Thread> threads = new ArrayList<>();
    for (int i = 0; i < conns.size(); ++i) {
      final int idx = i;
      final Connection conn = conns.get(i);
      Thread t = new Thread(() -> {
        try (Statement stmt = conn.createStatement()) {
          while (System.currentTimeMillis() < deadline) {
            stmt.execute("SELECT pg_sleep(0.05)");
            txns.incrementAndGet(idx);
          }
        } catch (Exception e) {
          error.compareAndSet(null, e);
        }
      });
      t.start();
      threads.add(t);
      Thread.sleep(100);
    }
    for (Thread t : threads)
      t.join();
    if (error.get() != null)
      throw error.get();
    int[] result = new int[conns.size()];
    for (int i = 0; i < result.length; ++i)
      result[i] = txns.get(i);
    return result;
  }

  private static int sum(int[] values, int from, int to) {
    int total = 0;
    for (int i = from; i < to; ++i)
      total += values[i];
    return total;
  }

  private static void closeAll(List<Connection> conns) throws Exception {
    for (Connection conn : conns)
      conn.close();
  }

  // Each connection holds a transaction open until release is counted down.
  private static List<Thread> holdTransactions(List<Connection> conns, CountDownLatch release,
      AtomicReference<Exception> error) {
    List<Thread> threads = new ArrayList<>();
    for (Connection conn : conns) {
      Thread t = new Thread(() -> {
        try (Statement stmt = conn.createStatement()) {
          conn.setAutoCommit(false);
          stmt.execute("SELECT 1");
          release.await();
          conn.commit();
        } catch (Exception e) {
          error.compareAndSet(null, e);
        }
      });
      t.start();
      threads.add(t);
    }
    return threads;
  }

  private void waitForBackends(String db, String user, int count) throws Exception {
    TestUtils.waitFor(() -> {
      try {
        return getTotalPhysicalConnections(db, user, 0) == count;
      } catch (Throwable t) {
        return false;
      }
    }, POOL_TIMEOUT_MS);
  }

  // Leaves count idle backends of the role on the database, with its clients closed.
  private void leaveIdleBackends(String db, String user, int count) throws Exception {
    List<Connection> conns = connectAll(count, db, user);
    CountDownLatch release = new CountDownLatch(1);
    AtomicReference<Exception> error = new AtomicReference<>();
    List<Thread> threads = holdTransactions(conns, release, error);
    try {
      waitForBackends(db, user, count);
    } finally {
      release.countDown();
      for (Thread t : threads)
        t.join();
      closeAll(conns);
    }
    if (error.get() != null)
      throw error.get();
    // The role's login limit counts logical clients from these stats.
    BasePgSQLTest.waitForStatsToGetUpdated();
  }

  // Ten clients at a database limit of 4 share four backends, and no backend start is refused.
  @Test
  public void testSteadyLoadAtDatabaseLimit() throws Exception {
    execDirect("CREATE ROLE mrp_db_role LOGIN");
    execDirect("CREATE DATABASE mrp_db CONNECTION LIMIT " + LIMIT);
    ConnMgrLogTailer tailer = ConnMgrLogTailer.create(miniCluster, TSERVER_IDX);

    List<Connection> conns = connectAll(CLIENTS, "mrp_db", "mrp_db_role");
    try {
      int[] txns = runLoad(conns);
      LOG.info("database limit: {} transactions", sum(txns, 0, txns.length));
      assertGreaterThan(sum(txns, 0, txns.length), 0);
      assertLessThanOrEqualTo(getTotalPhysicalConnections("mrp_db", "mrp_db_role", 0), LIMIT);
    } finally {
      closeAll(conns);
    }
    tailer.assertNoMatch("FATAL 53300 too many connections for database \"mrp_db\"");
  }

  // Two roles share a database limit of 4. The first role takes every backend, then the second
  // role takes some over instead of starting backends that get refused.
  @Test
  public void testRoutesShareDatabaseLimit() throws Exception {
    execDirect("CREATE ROLE mrp_shared_role1 LOGIN");
    execDirect("CREATE ROLE mrp_shared_role2 LOGIN");
    execDirect("CREATE DATABASE mrp_shared_db CONNECTION LIMIT " + LIMIT);

    int half = CLIENTS / 2;
    List<Connection> conns = connectAll(half, "mrp_shared_db", "mrp_shared_role1");
    conns.addAll(connectAll(half, "mrp_shared_db", "mrp_shared_role2"));
    try {
      int[] txns = runLoad(conns);
      int role1Txns = sum(txns, 0, half);
      int role2Txns = sum(txns, half, CLIENTS);
      LOG.info("shared database limit: role1 {} transactions, role2 {}", role1Txns, role2Txns);
      assertGreaterThan(role1Txns, 0);
      assertGreaterThan(role2Txns, 0);
      assertLessThanOrEqualTo(
          getTotalPhysicalConnections("mrp_shared_db", "mrp_shared_role1", 0)
              + getTotalPhysicalConnections("mrp_shared_db", "mrp_shared_role2", 0),
          LIMIT);
    } finally {
      closeAll(conns);
    }
    // TODO(#41489): Assert that no backend start is refused with 53300 once routes reserve role
    // and database slots atomically. Today two routes can both see room for one more backend
    // and both start one; Postgres refuses the extra start and the client is retried.
  }

  // Clients waiting at a full limit start backends as soon as an ALTER through Connection Manager
  // raises it, although no backend is released and nobody logs in.
  @Test
  public void testRaisedLimitAdmitsWaitingClients() throws Exception {
    execDirect("CREATE ROLE mrp_raise_role LOGIN");
    execDirect("CREATE DATABASE mrp_raise_db CONNECTION LIMIT " + LIMIT);

    List<Connection> conns = connectAll(LIMIT, "mrp_raise_db", "mrp_raise_role");
    CountDownLatch release = new CountDownLatch(1);
    AtomicReference<Exception> error = new AtomicReference<>();
    List<Thread> threads = new ArrayList<>();
    try (Connection admin = getConnectionBuilder()
             .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
             .connect();
         Statement stmt = admin.createStatement()) {
      threads.addAll(holdTransactions(conns.subList(0, 1), release, error));
      waitForBackends("mrp_raise_db", "mrp_raise_role", 1);
      stmt.execute("ALTER DATABASE mrp_raise_db CONNECTION LIMIT 1");

      threads.addAll(holdTransactions(conns.subList(1, LIMIT), release, error));
      BasePgSQLTest.waitForStatsToGetUpdated();
      assertEquals(1, getTotalPhysicalConnections("mrp_raise_db", "mrp_raise_role", 0));

      stmt.execute("ALTER DATABASE mrp_raise_db CONNECTION LIMIT " + LIMIT);
      waitForBackends("mrp_raise_db", "mrp_raise_role", LIMIT);
    } finally {
      release.countDown();
      for (Thread t : threads)
        t.join();
      closeAll(conns);
    }
    if (error.get() != null)
      throw error.get();
  }

  // Superusers aren't held to a database limit, as in Postgres: ten superuser clients holding
  // transactions open at a limit of 4 get ten backends.
  @Test
  public void testSuperuserNotLimited() throws Exception {
    execDirect("CREATE ROLE mrp_su_role SUPERUSER LOGIN");
    execDirect("CREATE DATABASE mrp_su_db CONNECTION LIMIT " + LIMIT);

    List<Connection> conns = connectAll(CLIENTS, "mrp_su_db", "mrp_su_role");
    CountDownLatch release = new CountDownLatch(1);
    AtomicReference<Exception> error = new AtomicReference<>();
    List<Thread> threads = holdTransactions(conns, release, error);
    try {
      waitForBackends("mrp_su_db", "mrp_su_role", CLIENTS);
    } finally {
      release.countDown();
      for (Thread t : threads)
        t.join();
      closeAll(conns);
    }
    if (error.get() != null)
      throw error.get();
  }

  // A role at its limit across two databases: its clients on the second database take over the
  // role's idle backends on the first instead of starting backends that get refused.
  @Test
  public void testRoutesShareRoleLimit() throws Exception {
    execDirect("CREATE ROLE mrp_role LOGIN CONNECTION LIMIT " + LIMIT);
    execDirect("CREATE DATABASE mrp_role_db1");
    execDirect("CREATE DATABASE mrp_role_db2");
    ConnMgrLogTailer tailer = ConnMgrLogTailer.create(miniCluster, TSERVER_IDX);

    leaveIdleBackends("mrp_role_db1", "mrp_role", LIMIT);
    List<Connection> conns = connectAll(LIMIT, "mrp_role_db2", "mrp_role");
    try {
      int[] txns = runLoad(conns);
      LOG.info("shared role limit: {} transactions on the second database",
          sum(txns, 0, txns.length));
      assertGreaterThan(sum(txns, 0, txns.length), 0);
      assertLessThanOrEqualTo(
          getTotalPhysicalConnections("mrp_role_db1", "mrp_role", 0)
              + getTotalPhysicalConnections("mrp_role_db2", "mrp_role", 0),
          LIMIT);
    } finally {
      closeAll(conns);
    }
    tailer.assertNoMatch("FATAL 53300 too many connections for role \"mrp_role\"");
  }

  // With the role and database limits both full, no backend can be taken over: the client waits
  // without starting one, then gets the role's limit error.
  @Test
  public void testRoleAndDatabaseLimitsFull() throws Exception {
    int limit = 2;
    execDirect("CREATE ROLE mrp_both_role LOGIN CONNECTION LIMIT " + limit);
    execDirect("CREATE ROLE mrp_both_other_role LOGIN");
    execDirect("CREATE DATABASE mrp_both_db CONNECTION LIMIT " + limit);
    execDirect("CREATE DATABASE mrp_both_other_db");
    ConnMgrLogTailer tailer = ConnMgrLogTailer.create(miniCluster, TSERVER_IDX);

    leaveIdleBackends("mrp_both_other_db", "mrp_both_role", limit);
    List<Connection> holders = connectAll(limit, "mrp_both_db", "mrp_both_other_role");
    CountDownLatch release = new CountDownLatch(1);
    AtomicReference<Exception> error = new AtomicReference<>();
    List<Thread> threads = holdTransactions(holders, release, error);
    try {
      waitForBackends("mrp_both_db", "mrp_both_other_role", limit);
      try (Connection conn = getConnectionBuilder()
               .withConnectionEndpoint(ConnectionEndpoint.YSQL_CONN_MGR)
               .withDatabase("mrp_both_db")
               .withUser("mrp_both_role")
               .connect();
           Statement stmt = conn.createStatement()) {
        stmt.execute("SELECT 1");
        fail("Expected the wait at full role and database limits to time out");
      } catch (SQLException e) {
        assertTrue(e.getMessage(),
            e.getMessage().contains("too many connections for role \"mrp_both_role\""));
      }
    } finally {
      release.countDown();
      for (Thread t : threads)
        t.join();
      closeAll(holders);
    }
    if (error.get() != null)
      throw error.get();
    tailer.assertNoMatch("FATAL 53300 too many connections");
  }
}
