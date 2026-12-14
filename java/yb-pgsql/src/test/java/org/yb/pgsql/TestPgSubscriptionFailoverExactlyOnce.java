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
import static org.yb.AssertionWrappers.assertTrue;

import com.google.common.net.HostAndPort;

import java.net.InetSocketAddress;
import java.sql.Connection;
import java.sql.ResultSet;
import java.sql.SQLException;
import java.sql.Statement;
import java.util.ArrayList;
import java.util.List;
import java.util.Map;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicInteger;

import org.junit.After;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;
import org.yb.YBTestRunner;
import org.yb.client.TestUtils;
import org.yb.util.BuildTypeUtil;

/**
 * Exactly-once across a failover: the node running the apply worker is killed while the
 * publisher takes a steady stream of commits, another node's worker takes the subscription over,
 * and afterwards the subscriber holds exactly the publisher's rows.  The new worker resumes from
 * the progress row the dead one committed with each transaction, so what the publisher resends
 * past its confirmed position is not applied again.
 *
 * The subscriber's table has no primary key, so a row applied twice is an extra row rather than a
 * duplicate-key error.  The subscription's connection lists every node, so whichever node runs
 * the worker reaches a live walsender.
 */
@RunWith(value = YBTestRunner.class)
public class TestPgSubscriptionFailoverExactlyOnce extends BasePgSubscriptionLifecycleTest {
  private static final Logger LOG =
      LoggerFactory.getLogger(TestPgSubscriptionFailoverExactlyOnce.class);

  private static final int NUM_NODES = 3;
  private static final long TIMEOUT_MS = BuildTypeUtil.adjustTimeout(120000);
  // As in TestPgSubscriptionLifecycleMultiNode: dominated by how long the dead node's session
  // takes to release the subscription's advisory lock.
  private static final long FAILOVER_TIMEOUT_MS = BuildTypeUtil.adjustTimeout(240000);
  private static final long WRITE_BEFORE_KILL_MS = 3000;
  private static final long WRITE_AFTER_FAILOVER_MS = 5000;
  private static final int ROWS_PER_TXN = 3;

  private Connection pubConn;
  private Connection subConn;

  @Override
  protected int getInitialNumTServers() {
    return NUM_NODES;
  }

  @Override
  protected int getReplicationFactor() {
    return NUM_NODES;
  }

  @Override
  protected Map<String, String> getMasterFlags() {
    Map<String, String> flagMap = super.getMasterFlags();
    flagMap.put("ysql_yb_enable_pg_subscription", "true");
    flagMap.put("ysql_yb_allow_replication_slot_lsn_types", "true");
    return flagMap;
  }

  @Override
  protected Map<String, String> getTServerFlags() {
    Map<String, String> flagMap = super.getTServerFlags();
    flagMap.put("ysql_yb_enable_pg_subscription", "true");
    flagMap.put("ysql_yb_use_commit_time_ht_in_replication", "true");
    flagMap.put("ysql_yb_allow_replication_slot_lsn_types", "true");
    return flagMap;
  }

  @Before
  public void setUpPublisherAndSubscriber() throws Exception {
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("CREATE DATABASE " + PUB_DB);
      stmt.execute("CREATE DATABASE " + SUB_DB);
    }
    pubConn = nodeConn(0, PUB_DB);
    subConn = nodeConn(0, SUB_DB);
    // The progress table is created by the master in the background; a worker that starts
    // before it exists records nothing.
    TestUtils.waitFor(() -> {
      try (Connection conn = nodeConn(0, "yb_system");
           Statement stmt = conn.createStatement()) {
        stmt.executeQuery("SELECT count(*) FROM pg_yb_subscription_progress").close();
        return true;
      } catch (SQLException e) {
        return false;
      }
    }, TIMEOUT_MS, POLL_INTERVAL_MS);
  }

  /** Best effort: node 0 may be the one killed, and the cluster is recreated anyway. */
  @After
  public void tearDownSubscription() throws Exception {
    for (Connection c : new Connection[] {pubConn, subConn}) {
      try {
        c.close();
      } catch (Exception e) {
        // Its node may be dead.
      }
    }
    try (Connection sub = nodeConn(0, SUB_DB); Statement stmt = sub.createStatement()) {
      stmt.execute("ALTER SUBSCRIPTION " + SUB_NAME + " DISABLE");
      stmt.execute("ALTER SUBSCRIPTION " + SUB_NAME + " SET (slot_name = NONE)");
      stmt.execute("DROP SUBSCRIPTION " + SUB_NAME);
    } catch (Exception e) {
      LOG.warn("subscription cleanup failed", e);
    }
    try (Connection pub = nodeConn(0, PUB_DB); Statement stmt = pub.createStatement()) {
      stmt.execute("SELECT pg_drop_replication_slot(slot_name) FROM pg_replication_slots");
    } catch (Exception e) {
      LOG.warn("slot cleanup failed", e);
    }
    // The shared connection may point at the killed node, and closing it then throws in the
    // cluster recreation and class teardown that follow.
    try {
      connection.close();
    } catch (Exception e) {
      LOG.info("closing the shared connection: {}", e.getMessage());
    }
    connection = null;
  }

  // ---------------------------------------------------------------------------
  //  Helpers
  // ---------------------------------------------------------------------------

  /** Connects through the idx-th live node; indexes shift when a node is killed. */
  private Connection nodeConn(int idx, String db) throws Exception {
    return getConnectionBuilder().withTServer(idx).withDatabase(db).connect();
  }

  private Connection hostConn(String host, String db) throws Exception {
    List<InetSocketAddress> points = miniCluster.getPostgresContactPoints();
    for (int i = 0; i < points.size(); i++) {
      if (points.get(i).getHostName().equals(host)) {
        return nodeConn(i, db);
      }
    }
    throw new IllegalStateException("no live node at " + host);
  }

  private List<String> liveHosts() {
    List<String> hosts = new ArrayList<>();
    for (InetSocketAddress p : miniCluster.getPostgresContactPoints()) {
      hosts.add(p.getHostName());
    }
    return hosts;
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

  private HostAndPort tserverForHost(String host) {
    for (HostAndPort hp : miniCluster.getTabletServers().keySet()) {
      if (hp.getHost().equals(host)) {
        return hp;
      }
    }
    throw new IllegalStateException("no tserver at " + host);
  }

  /** A connection string naming every node, so a worker on any node finds a live walsender. */
  private String allNodesConninfo() {
    List<String> hosts = new ArrayList<>();
    List<String> ports = new ArrayList<>();
    for (InetSocketAddress p : miniCluster.getPostgresContactPoints()) {
      hosts.add(p.getHostName());
      ports.add(String.valueOf(p.getPort()));
    }
    return String.format("host=%s port=%s dbname=%s user=%s",
                         String.join(",", hosts), String.join(",", ports), PUB_DB,
                         TEST_PG_USER);
  }

  private static String scalar(Connection conn, String sql) throws Exception {
    try (Statement stmt = conn.createStatement(); ResultSet rs = stmt.executeQuery(sql)) {
      return rs.next() ? rs.getString(1) : null;
    }
  }

  private static List<String> rows(Connection conn) throws Exception {
    List<String> rows = new ArrayList<>();
    try (Statement stmt = conn.createStatement();
         ResultSet rs = stmt.executeQuery("SELECT id, val FROM t ORDER BY id, val")) {
      while (rs.next()) {
        rows.add(rs.getInt(1) + ":" + rs.getString(2));
      }
    }
    return rows;
  }

  /**
   * Commits ROWS_PER_TXN rows at a time to the publisher through one node until stopped.  A
   * statement that fails while the cluster loses a node is retried with the same ids; a
   * duplicate key then means the earlier attempt committed.  The publisher's table is the
   * reference afterwards, so an attempt whose outcome was unknown needs no bookkeeping here.
   */
  private static final class Writer implements Runnable {
    private final TestPgSubscriptionFailoverExactlyOnce test;
    private final String host;
    final AtomicBoolean stop = new AtomicBoolean();
    final AtomicInteger committedTxns = new AtomicInteger();
    volatile Exception failure;

    Writer(TestPgSubscriptionFailoverExactlyOnce test, String host) {
      this.test = test;
      this.host = host;
    }

    @Override
    public void run() {
      Connection conn = null;
      int next = 1;
      try {
        while (!stop.get()) {
          String sql = String.format(
              "INSERT INTO t SELECT g, 'v' || g FROM generate_series(%d, %d) g",
              next, next + ROWS_PER_TXN - 1);
          try {
            if (conn == null || conn.isClosed()) {
              conn = test.hostConn(host, PUB_DB);
            }
            try (Statement stmt = conn.createStatement()) {
              stmt.execute(sql);
            }
          } catch (SQLException e) {
            if (!"23505".equals(e.getSQLState())) {
              LOG.info("writer retrying ids from {}: {}", next, e.getMessage());
              try {
                conn.close();
              } catch (Exception ignored) {
                // Reconnect on the next attempt.
              }
              conn = null;
              Thread.sleep(200);
              continue;
            }
          }
          next += ROWS_PER_TXN;
          committedTxns.incrementAndGet();
          Thread.sleep(20);
        }
      } catch (Exception e) {
        failure = e;
      } finally {
        try {
          if (conn != null) conn.close();
        } catch (Exception ignored) {
          // Nothing to do.
        }
      }
    }
  }

  private void runFailover() throws Exception {
    exec("CREATE TABLE t (id INT PRIMARY KEY, val TEXT)", pubConn);
    exec("ALTER TABLE t REPLICA IDENTITY FULL", pubConn);
    exec("CREATE TABLE t (id INT, val TEXT)", subConn);
    exec("CREATE PUBLICATION " + PUB_NAME + " FOR TABLE t", pubConn);
    exec(String.format(
        "CREATE SUBSCRIPTION %s CONNECTION '%s' PUBLICATION %s WITH (copy_data = false)",
        SUB_NAME, allNodesConninfo(), PUB_NAME), subConn);
    TestUtils.waitFor(() -> streamingHost() != null, TIMEOUT_MS, POLL_INTERVAL_MS);

    String victim = streamingHost();
    String writerHost = null;
    for (String host : liveHosts()) {
      if (!host.equals(victim)) {
        writerHost = host;
        break;
      }
    }
    Writer writer = new Writer(this, writerHost);
    Thread writerThread = new Thread(writer, "publisher-writer");
    writerThread.start();
    try {
      Thread.sleep(WRITE_BEFORE_KILL_MS);
      LOG.info("Killing {}, which runs the apply worker; {} txns committed so far",
               victim, writer.committedTxns.get());
      miniCluster.killTabletServerOnHostPort(tserverForHost(victim));

      TestUtils.waitFor(() -> {
        String host = streamingHost();
        return host != null && !host.equals(victim);
      }, FAILOVER_TIMEOUT_MS, POLL_INTERVAL_MS);
      LOG.info("Subscription failed over to {}", streamingHost());
      Thread.sleep(WRITE_AFTER_FAILOVER_MS);
    } finally {
      writer.stop.set(true);
      writerThread.join();
    }
    if (writer.failure != null) {
      throw writer.failure;
    }
    LOG.info("Writer committed {} txns", writer.committedTxns.get());

    try (Connection pub = hostConn(writerHost, PUB_DB);
         Connection sub = hostConn(writerHost, SUB_DB)) {
      List<String> expected = rows(pub);
      assertTrue("the writer committed before and after the kill",
                 expected.size() > 10 * ROWS_PER_TXN);
      TestUtils.waitFor(() -> expected.equals(rows(sub)), TIMEOUT_MS, POLL_INTERVAL_MS);
      List<String> actual = rows(sub);
      String counts = scalar(sub, "SELECT count(*) || '/' || count(DISTINCT id) FROM t");
      assertEquals("rows/distinct ids on the subscriber",
                   expected.size() + "/" + expected.size(), counts);
      assertEquals("the subscriber holds exactly the publisher's rows", expected, actual);
    }
  }

  private static void exec(String sql, Connection conn) throws Exception {
    try (Statement stmt = conn.createStatement()) {
      stmt.execute(sql);
    }
  }

  // ---------------------------------------------------------------------------
  //  Tests
  // ---------------------------------------------------------------------------

  /** With feedback on, the resend is whatever the dead worker had not confirmed yet. */
  @Test
  public void testNoRowLostOrDuplicatedOnFailover() throws Exception {
    runFailover();
  }

  /**
   * Feedback withheld: the publisher resends everything since the slot was created, so the new
   * worker skips the whole stream the dead one applied, by its progress row alone.
   */
  @Test
  public void testNoRowLostOrDuplicatedOnFailoverWithoutFeedback() throws Exception {
    exec("ALTER DATABASE " + SUB_DB + " SET yb_test_subscription_skip_feedback = on", subConn);
    runFailover();
  }
}
