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
import static org.yb.AssertionWrappers.assertNotEquals;
import static org.yb.AssertionWrappers.fail;

import java.sql.Connection;
import java.sql.ResultSet;
import java.sql.Statement;
import java.util.ArrayList;
import java.util.List;
import java.util.Map;
import java.util.Random;

import org.junit.Test;
import org.junit.Assume;
import org.junit.runner.RunWith;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;
import org.yb.client.TestUtils;
import org.yb.util.ProcessUtil;
import org.yb.YBTestRunner;

import com.yugabyte.util.PSQLException;

@RunWith(value = YBTestRunner.class)
public class TestPgConnection extends BasePgSQLTest {

  private static final Logger LOG = LoggerFactory.getLogger(TestPgSequences.class);
  private static final int MAX_CONNECTIONS = 15;

  @Override
  protected Map<String, String> getTServerFlags() {
    Map<String, String> flagMap = super.getTServerFlags();
    flagMap.put("ysql_max_connections", String.valueOf(MAX_CONNECTIONS));
    // By default 15 connections are reserved for direct PG connections when
    // conn mgr is enabled. Although below tests are disabled for conn mgr,
    // but initial setup before test starts, creates connections to conn mgr
    // which causes tests to fail. Therefore, we disable reservation of internal
    // connections for this test suite.
    if (isTestRunningWithConnectionManager()) {
      flagMap.put("ysql_conn_mgr_reserve_internal_conns", "0");
    }
    // Disable auto analyze for this test suite because auto analyze sets up
    // PG connections to fetch unknown reltuples causing tests' flakyness.
    flagMap.put("ysql_enable_auto_analyze", "false");
    return flagMap;
  }

  @Override
  protected int getReplicationFactor() {
    return 1;
  }

  @Override
  protected int getInitialNumMasters() {
    return 1;
  }

  @Override
  protected int getInitialNumTServers() {
    return 1;
  }

  private void assertAlreadyAtMaxConnections() throws Exception {
    try {
      createConnection();
      fail("Expected connection to fail because we have exceeded the maximum");
    } catch (PSQLException e) {
      assertEquals( "FATAL: sorry, too many clients already", e.getMessage());
    }
  }

  /**
   * Waits until the base class's connection is the only client backend left. Backends of closed
   * connections (e.g. the master's LISTEN/NOTIFY bootstrap) hold slots until they finish exiting.
   */
  private void waitForOtherClientBackendsToExit() throws Exception {
    try (Statement stmt = connection.createStatement()) {
      TestUtils.waitFor(() -> {
        ResultSet rs = stmt.executeQuery("SELECT COUNT(*) FROM pg_stat_activity" +
            " WHERE backend_type = 'client backend' AND pid <> pg_backend_pid()");
        rs.next();
        return rs.getLong(1) == 0;
      }, 60000);
    }
  }

  // Callers must first call waitForOtherClientBackendsToExit(); this only counts. It uses the
  // long-lived connection so that no new connection's backend is left exiting afterwards.
  private int getRemainingAvailableConnections() throws Exception {
    try (Statement stmt = connection.createStatement();
         // Only client backends occupy a ysql_max_connections slot. Auxiliary processes
         // (checkpointer, the ASH collector, the io workers) show up in pg_stat_activity
         // but are sized separately, so counting them here would undershoot the limit.
         ResultSet result = stmt.executeQuery(
             "SELECT COUNT(*) FROM pg_stat_activity WHERE backend_type = 'client backend'")) {
      result.next();
      int count = result.getInt("count");
      return MAX_CONNECTIONS - count;
    }
  }

  private Connection createConnection() throws Exception {
    ConnectionBuilder b = getConnectionBuilder();
    b.withTServer(0);
    return b.connect();
  }

  private Connection[] createConnections(int numConnections) throws Exception {
    final Connection[] connections = new Connection[numConnections];
    for (int i = 0; i < numConnections; ++i) {
      connections[i] = createConnection();
    }
    return connections;
  }

  private List<Integer> getConnectionPids(Connection[] connections) throws Exception {
    List<Integer> backendPids = new ArrayList<>();
    for (Connection connection : connections) {
      try (Statement stmt = connection.createStatement()) {
        ResultSet result = stmt.executeQuery("SELECT pg_backend_pid()");
        while (result.next()) {
          backendPids.add(Integer.parseInt(result.getString("pg_backend_pid")));
        }
      }
    }
    return backendPids;
  }

  @Test
  // This test reaches the MAX_CONNECTIONS limit on physical Postgres connections, which conn-mgr
  // would interfere with (its pooled/worker connections consume backends). Bypassing builds the
  // cluster with no connection manager, so all connections go straight to the Postgres port.
  @BypassConnMgr(reason = BasePgSQLTest.LESSER_PHYSICAL_CONNS)
  public void testConnectionKills() throws Exception {
    // Fills ysql_max_connections exactly, so the bootstrap's transient backend must be gone.
    waitForListenNotifyBootstrap();
    waitForOtherClientBackendsToExit();
    final int NUM_CONNECTIONS = getRemainingAvailableConnections();

    final Connection[] connections = createConnections(NUM_CONNECTIONS);
    final List<Integer> backendPids = getConnectionPids(connections);

    assertAlreadyAtMaxConnections();

    // Pick a random postgres connection and issue a SIGKILL to it
    final Random random = new Random(System.currentTimeMillis());
    final int killedPidIdx = random.nextInt(NUM_CONNECTIONS);
    final Integer killedPid = backendPids.get(killedPidIdx);
    ProcessUtil.signalProcess(killedPid, "KILL");

    // Check for liveness of all the postgres connections except the one
    // that is killed.
    for (int i = 0; i < NUM_CONNECTIONS; ++i) {
      try (Statement stmt = connections[i].createStatement()) {
        stmt.execute(String.format("SELECT %d AS text", i));
        assertNotEquals(backendPids.get(i), killedPid);
      } catch (PSQLException e) {
        assertEquals(backendPids.get(i), killedPid);
      }
    }

    // Addding new connections also work
    final Connection newConnection = createConnection();
    try (Statement stmt = newConnection.createStatement()) {
      ResultSet result = stmt.executeQuery("SELECT pg_backend_pid()");
      while (result.next()) {
        LOG.info("add new connection pg_backend_pid: " +
            Integer.parseInt(result.getString("pg_backend_pid")));
      }
    }
  }

  @Test
  @BypassConnMgr(reason = BasePgSQLTest.LESSER_PHYSICAL_CONNS)
  public void testConnectionKillsAndRestarts() throws Exception {
    // Fills ysql_max_connections exactly, so the bootstrap's transient backend must be gone.
    waitForListenNotifyBootstrap();
    waitForOtherClientBackendsToExit();
    final int NUM_CONNECTIONS = getRemainingAvailableConnections();

    // Create N connections, kill them all. Repeat this process a few times
    // to verify that we don't eventually run out
    for (int repetition = 0; repetition < 3; ++repetition) {
      final Connection[] connections = createConnections(NUM_CONNECTIONS);
      final List<Integer> backendPids = getConnectionPids(connections);

      assertAlreadyAtMaxConnections();

      // Force kill all processes
      for (int pid : backendPids) {
        ProcessUtil.signalProcess(pid, "KILL");
      }

      // Verify that all the connections are invalid
      for (int i = 0; i < NUM_CONNECTIONS; ++i) {
        try (Statement stmt = connections[i].createStatement()) {
          stmt.execute(String.format("SELECT %d AS text", i));
          fail("Expected statement to fail because the connection is invalid");
        } catch (PSQLException e) {
        }
      }
    }
  }
}
