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

  // Ten clients at a database limit of 4 share four backends, and no backend start is refused.
  @Test
  public void testSteadyLoadAtDatabaseLimit() throws Exception {
    execDirect("CREATE ROLE mrp_db_role LOGIN");
    execDirect("CREATE DATABASE mrp_db CONNECTION LIMIT " + LIMIT);
    ConnMgrLogTailer tailer = ConnMgrLogTailer.create(miniCluster, TSERVER_IDX);

    List<Connection> conns = connectAll(CLIENTS, "mrp_db", "mrp_db_role");
    int[] txns = runLoad(conns);
    LOG.info("database limit: {} transactions", sum(txns, 0, txns.length));
    assertGreaterThan(sum(txns, 0, txns.length), 0);
    assertLessThanOrEqualTo(getTotalPhysicalConnections("mrp_db", "mrp_db_role", 0), LIMIT);
    closeAll(conns);
    tailer.assertNoMatch("FATAL 53300 too many connections for database \"mrp_db\"");
  }

  // Two roles share a database limit of 4. The first role takes every backend, then the second
  // role takes some over instead of starting backends that get refused.
  @Test
  public void testRoutesShareDatabaseLimit() throws Exception {
    execDirect("CREATE ROLE mrp_shared_role1 LOGIN");
    execDirect("CREATE ROLE mrp_shared_role2 LOGIN");
    execDirect("CREATE DATABASE mrp_shared_db CONNECTION LIMIT " + LIMIT);
    ConnMgrLogTailer tailer = ConnMgrLogTailer.create(miniCluster, TSERVER_IDX);

    int half = CLIENTS / 2;
    List<Connection> conns = connectAll(half, "mrp_shared_db", "mrp_shared_role1");
    conns.addAll(connectAll(half, "mrp_shared_db", "mrp_shared_role2"));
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
    closeAll(conns);
    tailer.assertNoMatch("FATAL 53300 too many connections for database \"mrp_shared_db\"");
  }

  // Superuser clients leave four idle backends in a database with a limit of 4. A normal role's
  // clients then take those backends over instead of starting backends that get refused.
  @Test
  public void testTakesIdleSuperuserBackends() throws Exception {
    execDirect("CREATE ROLE mrp_take_su SUPERUSER LOGIN");
    execDirect("CREATE ROLE mrp_take_role LOGIN");
    execDirect("CREATE DATABASE mrp_take_db CONNECTION LIMIT " + LIMIT);
    ConnMgrLogTailer tailer = ConnMgrLogTailer.create(miniCluster, TSERVER_IDX);

    List<Connection> suConns = connectAll(LIMIT, "mrp_take_db", "mrp_take_su");
    runLoad(suConns);
    closeAll(suConns);
    assertEquals(LIMIT, getTotalPhysicalConnections("mrp_take_db", "mrp_take_su", 0));

    List<Connection> conns = connectAll(CLIENTS, "mrp_take_db", "mrp_take_role");
    int[] txns = runLoad(conns);
    LOG.info("idle superuser backends: {} transactions", sum(txns, 0, txns.length));
    assertGreaterThan(sum(txns, 0, txns.length), 0);
    closeAll(conns);
    tailer.assertNoMatch("FATAL 53300 too many connections for database \"mrp_take_db\"");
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
    TestUtils.waitFor(() -> {
      try {
        return getTotalPhysicalConnections("mrp_su_db", "mrp_su_role", 0) == CLIENTS;
      } catch (Throwable t) {
        return false;
      }
    }, POOL_TIMEOUT_MS);
    release.countDown();
    for (Thread t : threads)
      t.join();
    if (error.get() != null)
      throw error.get();
    closeAll(conns);
  }
}
