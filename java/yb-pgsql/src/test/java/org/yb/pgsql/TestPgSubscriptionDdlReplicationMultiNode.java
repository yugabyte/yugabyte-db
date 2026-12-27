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
import static org.yb.AssertionWrappers.assertTrue;

import com.google.common.net.HostAndPort;
import java.net.InetSocketAddress;
import java.sql.Connection;
import java.sql.SQLException;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicInteger;
import org.junit.After;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;
import org.yb.YBTestRunner;
import org.yb.client.TestUtils;
import org.yb.util.BuildTypeUtil;

/** DDL replication on three nodes, some of which fail while DDLs are replayed. */
@RunWith(value = YBTestRunner.class)
public class TestPgSubscriptionDdlReplicationMultiNode
    extends BasePgSubscriptionDdlReplicationTest {
  private static final Logger LOG =
      LoggerFactory.getLogger(TestPgSubscriptionDdlReplicationMultiNode.class);

  private static final int NUM_NODES = 3;
  private static final int TRANSACTIONS = 24;
  // As in TestPgSubscriptionFailoverExactlyOnce: dominated by how long the dead node's session
  // takes to release the subscription's advisory lock.
  private static final long FAILOVER_TIMEOUT_MS = BuildTypeUtil.adjustTimeout(240000);

  /** Something that goes wrong in the middle of the DDLs. */
  @FunctionalInterface
  private interface Fault {
    void run() throws Exception;
  }

  @Override
  protected int getInitialNumTServers() {
    return NUM_NODES;
  }

  @Override
  protected int getReplicationFactor() {
    return NUM_NODES;
  }

  /** The shared connection may be to a killed node, and closing it later would then throw. */
  @After
  public void closeSharedConnection() throws Exception {
    try {
      connection.close();
    } catch (Exception e) {
      LOG.info("closing the shared connection: {}", e.getMessage());
    }
    connection = null;
  }

  private List<String> liveHosts() {
    List<String> hosts = new ArrayList<>();
    for (InetSocketAddress p : miniCluster.getPostgresContactPoints()) {
      hosts.add(p.getHostName());
    }
    return hosts;
  }

  private Connection hostConn(String host, String db) throws Exception {
    return getConnectionBuilder().withTServer(liveHosts().indexOf(host)).withDatabase(db)
        .connect();
  }

  /** Host of the node whose apply worker has connected to the publisher, or null. */
  private String streamingHost() throws Exception {
    for (String host : liveHosts()) {
      try (Connection conn = hostConn(host, SUB_DB)) {
        if (streamingWorkerAlive(conn, SUB_NAME)) {
          return host;
        }
      } catch (SQLException e) {
        LOG.info("{} not reachable while polling: {}", host, e.getMessage());
      }
    }
    return null;
  }

  /** A subscription whose worker finds a live walsender whichever node is down. */
  private void subscribeThroughAllNodes() throws Exception {
    List<String> hosts = new ArrayList<>();
    List<String> ports = new ArrayList<>();
    for (InetSocketAddress p : miniCluster.getPostgresContactPoints()) {
      hosts.add(p.getHostName());
      ports.add(String.valueOf(p.getPort()));
    }
    exec(pubConn, "CREATE PUBLICATION " + PUB_NAME + " FOR ALL TABLES");
    exec(subConn, String.format(
        "CREATE SUBSCRIPTION %s CONNECTION 'host=%s port=%s dbname=%s user=%s' "
        + "PUBLICATION %s WITH (copy_data = false)",
        SUB_NAME, String.join(",", hosts), String.join(",", ports), PUB_DB, TEST_PG_USER,
        PUB_NAME));
    waitForTablesReady(Integer.parseInt(scalar(pubConn,
        "SELECT count(*) FROM pg_publication_tables WHERE pubname = '" + PUB_NAME + "'")));
    TestUtils.waitFor(() -> streamingHost() != null, TIMEOUT_MS, POLL_INTERVAL_MS);
  }

  /** Reconnects to a node other than host. */
  private void moveConnectionsAwayFrom(String host) throws Exception {
    for (String other : liveHosts()) {
      if (!other.equals(host)) {
        pubConn.close();
        subConn.close();
        pubConn = hostConn(other, PUB_DB);
        subConn = hostConn(other, SUB_DB);
        return;
      }
    }
    throw new IllegalStateException("no other node");
  }

  /** Adds column c{i} between two rows, again if a fault made an earlier attempt fail. */
  private void addColumnAndRows(int i) throws Exception {
    TestUtils.waitFor(() -> {
      try {
        if (scalar(pubConn, "SELECT 1 FROM t WHERE id = " + (2 * i)) == null) {
          execInTransaction("INSERT INTO t (id) VALUES (" + (2 * i - 1) + ")",
                            "ALTER TABLE t ADD COLUMN c" + i + " INT",
                            "INSERT INTO t (id, c" + i + ") VALUES (" + (2 * i) + ", " + i + ")");
        }
        return true;
      } catch (SQLException e) {
        LOG.info("transaction {} failed: {}", i, e.getMessage());
        if (pubConn.isClosed()) {
          pubConn = getConnectionBuilder().withDatabase(PUB_DB).connect();
        }
        return false;
      }
    }, TIMEOUT_MS, 500);
  }

  /** Runs transactions with a DDL each, with the fault after a third of them. */
  private void runWithFault(Fault fault) throws Exception {
    for (int i = 1; i <= TRANSACTIONS; i++) {
      addColumnAndRows(i);
      if (i == TRANSACTIONS / 3) {
        fault.run();
      }
    }
  }

  private void checkAllReplayedOnce() throws Exception {
    waitForCatchup();
    String rows = "SELECT t::text FROM t ORDER BY id";
    assertEquals("rows", fetchRows(pubConn, rows), fetchRows(subConn, rows));
    assertEquals("rows", String.valueOf(2 * TRANSACTIONS),
                 scalar(subConn, "SELECT count(*) FROM t"));
    assertEquals("DDLs run", TRANSACTIONS, replicatedDdlCount());
  }

  /** Sessions that are open on every subscriber node while the DDL is replayed on one. */
  @Test
  public void testEveryNodeSeesTheSchema() throws Exception {
    execOnBoth("CREATE TABLE t (id INT PRIMARY KEY, old INT)");
    subscribeThroughAllNodes();
    List<Connection> sessions = new ArrayList<>();
    try {
      for (String host : liveHosts()) {
        Connection conn = hostConn(host, SUB_DB);
        sessions.add(conn);
        assertEquals("rows", "0", scalar(conn, "SELECT count(old) FROM t"));
      }
      execInTransaction("ALTER TABLE t RENAME COLUMN old TO new",
                        "ALTER TABLE t ADD COLUMN a INT DEFAULT 5",
                        "CREATE TABLE n (id INT PRIMARY KEY, v TEXT)",
                        "CREATE INDEX n_v ON n (v)",
                        "INSERT INTO t (id, new) VALUES (1, 10)",
                        "INSERT INTO n VALUES (1, 'one')");
      waitForCatchup();
      for (Connection conn : sessions) {
        // The other nodes learn of the new catalog version with the next heartbeat.
        TestUtils.waitFor(() -> {
          try {
            return "10,5,1".equals(scalar(conn,
                "SELECT t.new || ',' || t.a || ',' || n.id FROM t, n WHERE n.v = 'one'"));
          } catch (SQLException e) {
            LOG.info("not there yet: {}", e.getMessage());
            return false;
          }
        }, 30000, POLL_INTERVAL_MS);
        assertEquals("index", "1", scalar(conn, "SELECT count(*) FROM pg_index "
                                                + "WHERE indexrelid = 'n_v'::regclass"));
      }
    } finally {
      for (Connection conn : sessions) {
        conn.close();
      }
    }
  }

  /** The node that runs the apply worker dies, and another one takes over. */
  @Test
  public void testWorkerNodeKilled() throws Exception {
    execOnBoth("CREATE TABLE t (id INT PRIMARY KEY)");
    subscribeThroughAllNodes();
    String victim = streamingHost();
    moveConnectionsAwayFrom(victim);
    runWithFault(() -> {
      for (HostAndPort hp : new ArrayList<>(miniCluster.getTabletServers().keySet())) {
        if (hp.getHost().equals(victim)) {
          miniCluster.killTabletServerOnHostPort(hp);
        }
      }
    });
    TestUtils.waitFor(() -> {
      String host = streamingHost();
      return host != null && !host.equals(victim);
    }, FAILOVER_TIMEOUT_MS, POLL_INTERVAL_MS);
    checkAllReplayedOnce();
  }

  @Test
  public void testMasterLeaderKilled() throws Exception {
    execOnBoth("CREATE TABLE t (id INT PRIMARY KEY)");
    subscribeThroughAllNodes();
    runWithFault(() -> miniCluster.killMasterOnHostPort(getMasterLeaderAddress()));
    checkAllReplayedOnce();
  }

  /** The walsender dies again and again while it sends transactions with a DDL. */
  @Test
  public void testWalsenderKilled() throws Exception {
    execOnBoth("CREATE TABLE t (id INT PRIMARY KEY)");
    subscribeThroughAllNodes();
    AtomicInteger kills = new AtomicInteger();
    AtomicBoolean done = new AtomicBoolean();
    List<Throwable> errors = new ArrayList<>();
    Thread killer = new Thread(() -> {
      try {
        while (!done.get()) {
          Thread.sleep(1500);
          for (String host : liveHosts()) {
            try (Connection conn = hostConn(host, PUB_DB)) {
              kills.addAndGet(Integer.parseInt(scalar(conn,
                  "SELECT count(pg_terminate_backend(pid)) FROM pg_stat_activity "
                  + "WHERE backend_type = 'walsender'")));
            }
          }
        }
      } catch (Throwable e) {
        errors.add(e);
      }
    });
    killer.start();
    try {
      runWithFault(() -> {});
    } finally {
      done.set(true);
      killer.join();
    }
    assertTrue("the killer failed: " + errors, errors.isEmpty());
    assertTrue("no walsender was killed", kills.get() > 0);
    checkAllReplayedOnce();
  }

  /** Host of the node that sends the changes, or null. */
  private String walsenderHost() throws Exception {
    for (String host : liveHosts()) {
      try (Connection conn = hostConn(host, PUB_DB)) {
        if (scalar(conn, "SELECT 1 FROM pg_stat_activity WHERE backend_type = 'walsender' "
                         + "AND datname = '" + PUB_DB + "' LIMIT 1") != null) {
          return host;
        }
      } catch (SQLException e) {
        LOG.info("{} not reachable while polling: {}", host, e.getMessage());
      }
    }
    return null;
  }

  /** The node that sends the changes dies, and the worker on another node connects elsewhere. */
  @Test
  public void testPublisherNodeKilled() throws Exception {
    execOnBoth("CREATE TABLE t (id INT PRIMARY KEY)");
    subscribeThroughAllNodes();
    List<InetSocketAddress> nodes = new ArrayList<>(miniCluster.getPostgresContactPoints());
    // The worker takes the first host that answers, and may move when the connection changes.
    for (int i = 0; i < 10 && streamingHost().equals(walsenderHost()); i++) {
      Collections.rotate(nodes, 1);
      List<String> hosts = new ArrayList<>();
      List<String> ports = new ArrayList<>();
      for (InetSocketAddress p : nodes) {
        hosts.add(p.getHostName());
        ports.add(String.valueOf(p.getPort()));
      }
      exec(subConn, String.format(
          "ALTER SUBSCRIPTION %s CONNECTION 'host=%s port=%s dbname=%s user=%s'", SUB_NAME,
          String.join(",", hosts), String.join(",", ports), PUB_DB, TEST_PG_USER));
      waitForCatchup();
      TestUtils.waitFor(() -> streamingHost() != null && walsenderHost() != null, TIMEOUT_MS,
                        POLL_INTERVAL_MS);
    }
    String victim = walsenderHost();
    assertNotEquals("the walsender is on the worker's node", streamingHost(), victim);
    moveConnectionsAwayFrom(victim);
    runWithFault(() -> {
      for (HostAndPort hp : new ArrayList<>(miniCluster.getTabletServers().keySet())) {
        if (hp.getHost().equals(victim)) {
          miniCluster.killTabletServerOnHostPort(hp);
        }
      }
    });
    TestUtils.waitFor(() -> {
      String host = walsenderHost();
      return host != null && !host.equals(victim);
    }, FAILOVER_TIMEOUT_MS, POLL_INTERVAL_MS);
    checkAllReplayedOnce();
  }
}
