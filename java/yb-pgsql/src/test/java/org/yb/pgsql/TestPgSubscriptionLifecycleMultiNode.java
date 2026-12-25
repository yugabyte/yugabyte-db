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

import static org.junit.Assume.assumeTrue;
import static org.yb.AssertionWrappers.assertEquals;
import static org.yb.AssertionWrappers.assertTrue;
import static org.yb.AssertionWrappers.fail;

import com.google.common.net.HostAndPort;

import java.sql.Connection;
import java.sql.ResultSet;
import java.sql.SQLException;
import java.sql.Statement;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;
import java.util.Map;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

import org.junit.After;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;
import org.yb.YBTestRunner;
import org.yb.client.TestUtils;
import org.yb.minicluster.LogErrorListener;
import org.yb.minicluster.MiniYBDaemon;
import org.yb.util.BuildTypeUtil;

/**
 * Multi-node lifecycle tests for logical replication apply workers.
 *
 * pg_subscription is cluster-wide, so every node's launcher sees every
 * subscription.  A launcher probes the subscription's cluster-wide advisory
 * lock before spending a worker slot (YbSubscriptionOwnedElsewhere in
 * launcher.c) and re-probes it on yb_subscription_takeover_probe_interval_ms
 * while another node owns it (10s here, see the base class); the worker's own
 * acquire (ApplyWorkerMain) stays the authoritative exclusion.  Subscription
 * DDL issued on another node reaches the worker as invalidation messages,
 * which it applies in its idle loop.  These tests cover all three.
 */
@RunWith(value = YBTestRunner.class)
public class TestPgSubscriptionLifecycleMultiNode
    extends BasePgSubscriptionLifecycleTest {
  private static final Logger LOG =
      LoggerFactory.getLogger(TestPgSubscriptionLifecycleMultiNode.class);

  private static final int NUM_NODES = 3;
  // Must comfortably exceed the test's
  // yb_subscription_takeover_probe_interval_ms (10s).
  private static final long CROSS_NODE_TIMEOUT_MS =
      BuildTypeUtil.adjustTimeout(60000);
  // Time for another node's subscription DDL to reach the worker as
  // invalidation messages: well under the takeover probe interval.
  private static final long INVAL_TIMEOUT_MS =
      BuildTypeUtil.adjustTimeout(5000);
  // Time allowed for a woken launcher to finish its scan, probe the
  // subscription's advisory lock, and decide not to start a worker.
  private static final long LOCK_LOSER_SETTLE_MS = 10000;
  // Initial copy of three tables is slower than a state-change wait.
  private static final long COPY_TIMEOUT_MS =
      BuildTypeUtil.adjustTimeout(180000);
  // Dominated by how long the dead node's session takes to release the
  // advisory lock; the survivors' launchers re-probe it every
  // yb_subscription_takeover_probe_interval_ms (10s here).
  private static final long FAILOVER_TIMEOUT_MS =
      BuildTypeUtil.adjustTimeout(240000);
  // Five subscriptions must launch, take their locks, and connect; launches
  // are paced by wal_retrieve_retry_interval and probe cycles.
  private static final long SLOT_PRESSURE_TIMEOUT_MS =
      BuildTypeUtil.adjustTimeout(240000);
  // A failed worker is restarted only after wal_retrieve_retry_interval,
  // which testSkipLsnClearReachesOtherNodes sets to a minute.
  private static final long SKIP_TIMEOUT_MS =
      BuildTypeUtil.adjustTimeout(180000);
  // The apply worker reports a failed transaction's finish LSN only in its
  // error CONTEXT.
  private static final Pattern FINISH_LSN = Pattern.compile(
      "for replication target relation \"public\\.t\" in transaction \\d+, "
      + "finished at ([0-9A-Fa-f]+/[0-9A-Fa-f]+)");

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

  // ---------------------------------------------------------------------------
  //  Setup / teardown
  // ---------------------------------------------------------------------------

  @Before
  public void setUpPublisherAndSubscriber() throws Exception {
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("CREATE DATABASE " + PUB_DB);
      stmt.execute("CREATE DATABASE " + SUB_DB);
    }
    pubConn = nodeConn(0, PUB_DB);
    subConn = nodeConn(0, SUB_DB);
  }

  @After
  public void tearDownSubscription() throws Exception {
    if (subConn != null && !subConn.isClosed()) {
      // Drop every subscription in SUB_DB (some tests create several), so the
      // base class can drop the database afterwards.
      try (Statement stmt = subConn.createStatement()) {
        java.util.List<String> subs = new java.util.ArrayList<>();
        try (ResultSet rs = stmt.executeQuery(
                 "SELECT subname FROM pg_subscription "
                 + "WHERE subdbid = (SELECT oid FROM pg_database "
                 + "WHERE datname = current_database())")) {
          while (rs.next()) subs.add(rs.getString(1));
        }
        for (String s : subs) {
          try {
            stmt.execute("ALTER SUBSCRIPTION " + s + " DISABLE");
            stmt.execute("ALTER SUBSCRIPTION " + s + " SET (slot_name = NONE)");
            stmt.execute("DROP SUBSCRIPTION IF EXISTS " + s);
          } catch (Exception e) {
            LOG.warn("cleanup of subscription {} failed", s, e);
          }
        }
      } catch (Exception e) {
        LOG.warn("subscription cleanup failed", e);
      }
      subConn.close();
    }
    if (pubConn != null && !pubConn.isClosed()) {
      try (Statement stmt = pubConn.createStatement()) {
        stmt.execute("SELECT pg_drop_replication_slot(slot_name) "
                     + "FROM pg_replication_slots WHERE plugin IN ('pgoutput', 'yboutput')");
      } catch (Exception e) {
        LOG.warn("slot cleanup failed", e);
      }
      pubConn.close();
    }
  }

  // ---------------------------------------------------------------------------
  //  Helpers
  // ---------------------------------------------------------------------------

  private Connection nodeConn(int tserverIdx, String db) throws Exception {
    return getConnectionBuilder().withTServer(tserverIdx).withDatabase(db)
        .connect();
  }

  private static String scalar(Statement stmt, String sql) throws SQLException {
    try (ResultSet rs = stmt.executeQuery(sql)) {
      rs.next();
      return rs.getString(1);
    }
  }

  private boolean workerAliveOnNode(int tserverIdx) throws Exception {
    try (Connection conn = nodeConn(tserverIdx, SUB_DB)) {
      return workerAlive(conn, SUB_NAME);
    }
  }

  /** Number of nodes currently running an apply worker for SUB_NAME. */
  private int nodesRunningApplyWorker() throws Exception {
    return nodesRunningApplyWorkerFor(SUB_NAME);
  }

  /** Same, for an arbitrary subscription name. */
  private int nodesRunningApplyWorkerFor(String subName) throws Exception {
    int count = 0;
    for (int node = 0; node < NUM_NODES; node++) {
      try (Connection conn = nodeConn(node, SUB_DB)) {
        if (workerAlive(conn, subName)) {
          count++;
        }
      }
    }
    return count;
  }

  /**
   * Like nodesRunningApplyWorker, but only over nodes still in the cluster and
   * tolerating connection failures.  killTabletServerOnHostPort removes the
   * dead node from the PG contact points, so the surviving nodes are exactly
   * the current contact point indexes.
   */
  private int reachableNodesRunningApplyWorker() throws Exception {
    int count = 0;
    int nodes = miniCluster.getPostgresContactPoints().size();
    for (int node = 0; node < nodes; node++) {
      try {
        if (workerAliveOnNode(node)) {
          count++;
        }
      } catch (Exception e) {
        LOG.info("node {} not reachable while polling: {}", node, e.getMessage());
      }
    }
    return count;
  }

  /** Number of nodes whose apply worker has connected to the publisher. */
  private int nodesStreamingForSubscription() throws Exception {
    return nodesStreamingFor(SUB_NAME);
  }

  /** Same, for an arbitrary subscription name. */
  private int nodesStreamingFor(String subName) throws Exception {
    int count = 0;
    for (int node = 0; node < NUM_NODES; node++) {
      try (Connection conn = nodeConn(node, SUB_DB)) {
        if (streamingWorkerAlive(conn, subName)) {
          count++;
        }
      }
    }
    return count;
  }

  /** Index of the node running the apply worker, or -1. */
  private int findApplyWorkerNode() throws Exception {
    for (int node = 0; node < NUM_NODES; node++) {
      if (workerAliveOnNode(node)) {
        return node;
      }
    }
    return -1;
  }

  /**
   * Maps a PG contact point index to the tserver's RPC HostAndPort.  Both are
   * keyed by the tserver bind address, which is unique per node.
   */
  private HostAndPort tserverHostPortForNode(int tserverIdx) {
    String host =
        miniCluster.getPostgresContactPoints().get(tserverIdx).getHostName();
    for (HostAndPort hp : miniCluster.getTabletServers().keySet()) {
      if (hp.getHost().equals(host)) {
        return hp;
      }
    }
    throw new IllegalStateException("no tserver found for host " + host);
  }

  /**
   * Forces node tserverIdx's launcher to scan pg_subscription now rather than
   * at its next timed rescan, up to yb_subscription_takeover_probe_interval_ms
   * away (DEFAULT_NAPTIME_PER_CYCLE, 180s, at most).  ENABLE on an enabled
   * subscription calls ApplyLauncherWakeupAtCommit and leaves it enabled; it
   * still rewrites the pg_subscription row and bumps the catalog version.
   */
  private void wakeLauncherOnNode(int tserverIdx) throws Exception {
    try (Connection conn = nodeConn(tserverIdx, SUB_DB);
         Statement stmt = conn.createStatement()) {
      stmt.execute("ALTER SUBSCRIPTION " + SUB_NAME + " ENABLE");
    }
  }

  /**
   * Restarts the cluster with extra ysql_pg_conf_csv settings, then recreates
   * what setUpPublisherAndSubscriber made.  The next test gets a new cluster
   * with the class defaults.
   */
  private void restartWithPgConf(String... settings) throws Exception {
    pubConn.close();
    subConn.close();
    Map<String, String> tserverFlags = getTServerFlags();
    for (String setting : settings) {
      appendToYsqlPgConf(tserverFlags, setting);
    }
    markClusterNeedsRecreation();
    restartClusterWithFlags(Collections.<String, String>emptyMap(), tserverFlags);
    setUpPublisherAndSubscriber();
  }

  private void createPublishedTable(String table) throws Exception {
    try (Statement pub = pubConn.createStatement();
         Statement sub = subConn.createStatement()) {
      pub.execute("CREATE TABLE " + table + " (id INT PRIMARY KEY, val TEXT)");
      sub.execute("CREATE TABLE " + table + " (id INT PRIMARY KEY, val TEXT)");
    }
  }

  /** Creates table t, a publication for it, and the subscription on node 0. */
  private void createSingleTableSubscription(boolean copyData)
      throws Exception {
    createPublishedTable("t");
    try (Statement pub = pubConn.createStatement()) {
      pub.execute("CREATE PUBLICATION " + PUB_NAME + " FOR TABLE t");
    }
    try (Statement sub = subConn.createStatement()) {
      sub.execute(createSubscriptionSql(SUB_NAME, PUB_NAME, copyData));
    }
  }

  // ---------------------------------------------------------------------------
  //  Tests
  // ---------------------------------------------------------------------------

  /**
   * Exactly one node may run the apply worker.  Every node's launcher sees the
   * subscription in the cluster-wide pg_subscription, so the others must lose
   * the advisory lock and exit instead of double-applying the stream.
   */
  @Test
  public void testOnlyOneApplyWorkerAcrossNodes() throws Exception {
    createSingleTableSubscription(false /* copyData */);

    TestUtils.waitFor(() -> nodesStreamingForSubscription() == 1,
                      CROSS_NODE_TIMEOUT_MS, POLL_INTERVAL_MS);

    // Make the other nodes' launchers scan right now instead of napping.
    for (int node = 1; node < NUM_NODES; node++) {
      LOG.info("Waking launcher on node {}", node);
      wakeLauncherOnNode(node);
    }
    Thread.sleep(LOCK_LOSER_SETTLE_MS);

    /*
     * Only one worker may exist at all: the other nodes' launchers probe the
     * subscription's advisory lock, see it held, and never spend a worker
     * slot on it.  A losing worker can appear only when two nodes race for a
     * free lock, which cannot happen while the owner streams, so the raw
     * worker count must hold steady at one.
     */
    for (int i = 0; i < 5; i++) {
      assertEquals("exactly one node may stream for the subscription",
                   1, nodesStreamingForSubscription());
      assertEquals("no other node may run an apply worker at all",
                   1, nodesRunningApplyWorker());
      Thread.sleep(2000);
    }
  }

  /**
   * The advisory lock must not gate tablesync workers: they are per-table
   * children of the apply worker, and locking them would stall initial copy.
   */
  @Test
  public void testTablesyncWorkersNotBlockedByLock() throws Exception {
    createPublishedTable("t1");
    createPublishedTable("t2");
    createPublishedTable("t3");
    try (Statement pub = pubConn.createStatement()) {
      for (String t : new String[] {"t1", "t2", "t3"}) {
        pub.execute("INSERT INTO " + t + " SELECT g, 'v' || g "
                    + "FROM generate_series(1, 2000) g");
      }
      pub.execute("CREATE PUBLICATION " + PUB_NAME
                  + " FOR TABLE t1, t2, t3");
    }
    try (Statement sub = subConn.createStatement()) {
      sub.execute(createSubscriptionSql(SUB_NAME, PUB_NAME, true /* copyData */));
    }

    TestUtils.waitFor(() -> nodesRunningApplyWorker() == 1,
                      CROSS_NODE_TIMEOUT_MS, POLL_INTERVAL_MS);

    // Track how many tablesync workers we ever see at once, purely as
    // information: the number is capped by max_sync_workers_per_subscription
    // and depends on timing, so it is logged rather than asserted.
    final int[] maxSeen = {0};
    TestUtils.waitFor(() -> {
      try (Connection conn = nodeConn(0, SUB_DB)) {
        maxSeen[0] = Math.max(maxSeen[0], tablesyncWorkerCount(conn, SUB_NAME));
      }
      return allTablesCopied();
    }, COPY_TIMEOUT_MS, POLL_INTERVAL_MS);
    LOG.info("Peak concurrent tablesync workers observed: {}", maxSeen[0]);

    // The real regression guard: every table finished its initial copy, which
    // cannot happen if tablesync workers exit on the advisory lock.
    for (String t : new String[] {"t1", "t2", "t3"}) {
      try (Statement stmt = subConn.createStatement();
           ResultSet rs = stmt.executeQuery("SELECT count(*) FROM " + t)) {
        assertTrue(rs.next());
        assertEquals("initial copy must complete for " + t, 2000, rs.getInt(1));
      }
    }
  }

  /** True once all three tables have left the initial 'i'/'d' states. */
  private boolean allTablesCopied() throws Exception {
    try (Statement stmt = subConn.createStatement();
         ResultSet rs = stmt.executeQuery(
             "SELECT count(*) FROM pg_subscription_rel sr "
             + "JOIN pg_subscription s ON sr.srsubid = s.oid "
             + "WHERE s.subname = '" + SUB_NAME + "' "
             + "AND sr.srsubstate NOT IN ('s', 'r')")) {
      return rs.next() && rs.getInt(1) == 0;
    }
  }

  /**
   * A worker killed abnormally must release the subscription advisory lock, so
   * some node can run the subscription again.  Complements the clean-exit case
   * (DISABLE then ENABLE) in the single-node suite.
   */
  @Test
  public void testApplyWorkerRestartsAfterTerminate() throws Exception {
    createSingleTableSubscription(false /* copyData */);
    TestUtils.waitFor(() -> nodesRunningApplyWorker() == 1,
                      CROSS_NODE_TIMEOUT_MS, POLL_INTERVAL_MS);

    int ownerNode = -1;
    int oldPid = -1;
    for (int node = 0; node < NUM_NODES && ownerNode < 0; node++) {
      try (Connection conn = nodeConn(node, SUB_DB)) {
        int pid = applyWorkerPid(conn, SUB_NAME);
        if (pid > 0) {
          ownerNode = node;
          oldPid = pid;
        }
      }
    }
    assertTrue("an apply worker must be running somewhere", ownerNode >= 0);
    LOG.info("Terminating apply worker pid {} on node {}", oldPid, ownerNode);

    try (Connection conn = nodeConn(ownerNode, SUB_DB);
         Statement stmt = conn.createStatement()) {
      stmt.execute("SELECT pg_terminate_backend(" + oldPid + ")");
    }

    // A new worker must appear; if the lock leaked with the dead process, no
    // node would ever be able to start one again.
    final int deadPid = oldPid;
    TestUtils.waitFor(() -> {
      for (int node = 0; node < NUM_NODES; node++) {
        try (Connection conn = nodeConn(node, SUB_DB)) {
          int pid = applyWorkerPid(conn, SUB_NAME);
          if (pid > 0 && pid != deadPid) {
            return true;
          }
        }
      }
      return false;
    }, CROSS_NODE_TIMEOUT_MS, POLL_INTERVAL_MS);

    TestUtils.waitFor(() -> nodesStreamingForSubscription() == 1,
                      CROSS_NODE_TIMEOUT_MS, POLL_INTERVAL_MS);
  }

  /**
   * Killing the node that runs the apply worker must hand the subscription to a
   * surviving node.  The advisory lock is session-scoped, so it dies with that
   * node's PG process and another launcher can claim it; a lock that outlived
   * the node would strand the subscription until the node returned.
   */
  @Test
  public void testApplyWorkerFailsOverAfterNodeKill() throws Exception {
    // The publisher must outlive the victim, which may be node 0: list every
    // node, and libpq connects to the first one that answers.
    createPublishedTable("t");
    try (Statement pub = pubConn.createStatement()) {
      pub.execute("CREATE PUBLICATION " + PUB_NAME + " FOR TABLE t");
    }
    StringBuilder hosts = new StringBuilder();
    StringBuilder ports = new StringBuilder();
    for (int node = 0; node < NUM_NODES; node++) {
      hosts.append(node == 0 ? "" : ",").append(getPgHost(node));
      ports.append(node == 0 ? "" : ",").append(getPgPort(node));
    }
    try (Statement sub = subConn.createStatement()) {
      sub.execute(String.format(
          "CREATE SUBSCRIPTION %s CONNECTION 'host=%s port=%s dbname=%s user=%s' "
          + "PUBLICATION %s WITH (copy_data = false)",
          SUB_NAME, hosts, ports, PUB_DB, TEST_PG_USER, PUB_NAME));
    }
    TestUtils.waitFor(() -> nodesRunningApplyWorker() == 1,
                      CROSS_NODE_TIMEOUT_MS, POLL_INTERVAL_MS);

    // A new cluster creates some system tablets (transactions,
    // pg_advisory_locks) while only two tservers are up and adds the third
    // replica moments later.  Killing a node before that leaves those tablets
    // without a quorum, and the survivors' advisory lock probes hang.
    assertTrue("load balancer did not finish",
               miniCluster.getClient().waitForLoadBalance(
                   CROSS_NODE_TIMEOUT_MS, NUM_NODES));
    assertTrue("load balancer did not go idle",
               miniCluster.getClient().waitForLoadBalancerIdle(
                   CROSS_NODE_TIMEOUT_MS));

    int ownerNode = findApplyWorkerNode();
    assertTrue("an apply worker must be running somewhere", ownerNode >= 0);
    HostAndPort victim = tserverHostPortForNode(ownerNode);
    LOG.info("Killing tserver {} (node {}), which runs the apply worker",
             victim, ownerNode);

    miniCluster.killTabletServerOnHostPort(victim);

    // No launcher nudge needed: every launcher rescans pg_subscription and
    // re-probes the advisory lock at least every
    // yb_subscription_takeover_probe_interval_ms, even one that has not seen
    // the subscription yet.
    LOG.info("Waiting for a surviving node to take over the subscription");
    TestUtils.waitFor(() -> reachableNodesRunningApplyWorker() == 1,
                      FAILOVER_TIMEOUT_MS, POLL_INTERVAL_MS);
    LOG.info("Subscription failed over to a surviving node");

    // Leave a healthy cluster behind: the remaining tests expect NUM_NODES.
    // The connections to the killed node can no longer be closed cleanly.
    closeQuietly(pubConn);
    closeQuietly(subConn);
    closeQuietly(connection);
    connection = null;
    restartClusterWithFlags(Collections.<String, String>emptyMap(),
                            Collections.<String, String>emptyMap());
    setUpPublisherAndSubscriber();
  }

  private static void closeQuietly(Connection conn) {
    try {
      if (conn != null) {
        conn.close();
      }
    } catch (SQLException e) {
      LOG.info("ignoring close failure: {}", e.getMessage());
    }
  }

  /**
   * DISABLE issued on a different node than the apply worker's must still stop
   * the worker: the idle loop applies the DDL's invalidation messages.
   */
  @Test
  public void testCrossNodeDisableStopsWorker() throws Exception {
    createSingleTableSubscription(false /* copyData */);

    LOG.info("Waiting for the apply worker to start");
    TestUtils.waitFor(() -> workerAliveOnNode(0),
                      CROSS_NODE_TIMEOUT_MS, POLL_INTERVAL_MS);

    // Let the worker settle into its idle loop.
    Thread.sleep(3000);

    LOG.info("Issuing DISABLE from node 1");
    try (Connection other = nodeConn(1, SUB_DB);
         Statement stmt = other.createStatement()) {
      stmt.execute("ALTER SUBSCRIPTION " + SUB_NAME + " DISABLE");
    }

    LOG.info("Waiting for the worker to exit");
    TestUtils.waitFor(() -> nodesRunningApplyWorker() == 0,
                      INVAL_TIMEOUT_MS, POLL_INTERVAL_MS);
  }

  /**
   * DISABLE then DROP (with slot_name = NONE) issued on a different node: the
   * worker exits on the DISABLE, and DROP leaves no worker behind.
   */
  @Test
  public void testCrossNodeDropStopsWorker() throws Exception {
    createSingleTableSubscription(false /* copyData */);
    TestUtils.waitFor(() -> nodesRunningApplyWorker() == 1,
                      CROSS_NODE_TIMEOUT_MS, POLL_INTERVAL_MS);
    Thread.sleep(3000);

    LOG.info("Issuing DROP SUBSCRIPTION from node 2");
    try (Connection other = nodeConn(2, SUB_DB);
         Statement stmt = other.createStatement()) {
      stmt.execute("ALTER SUBSCRIPTION " + SUB_NAME + " DISABLE");
      stmt.execute("ALTER SUBSCRIPTION " + SUB_NAME + " SET (slot_name = NONE)");
      stmt.execute("DROP SUBSCRIPTION " + SUB_NAME);
    }

    TestUtils.waitFor(() -> nodesRunningApplyWorker() == 0,
                      CROSS_NODE_TIMEOUT_MS, POLL_INTERVAL_MS);

    // The subscription is gone, so the @After cleanup has nothing to do.
    try (Statement stmt = subConn.createStatement();
         ResultSet rs = stmt.executeQuery(
             "SELECT count(*) FROM pg_subscription WHERE subname = '"
             + SUB_NAME + "'")) {
      assertTrue(rs.next());
      assertEquals("subscription row must be gone", 0, rs.getInt(1));
    }
  }

  /**
   * A launcher that found the subscription owned elsewhere must probe again
   * when the subscription is re-enabled on its node.  The owner's worker
   * exited on DISABLE and freed the lock, but the launcher never ran while
   * the subscription was disabled, so it still remembers the old probe.  The
   * probe interval here is longer than the test, and the old owner's launcher
   * naps 180s after its worker exits, so only that re-probe starts a worker in
   * time.
   */
  @Test
  public void testReenableAfterDisableStartsWorker() throws Exception {
    restartWithPgConf("yb_subscription_takeover_probe_interval_ms=3600000");
    createSingleTableSubscription(false /* copyData */);
    TestUtils.waitFor(() -> nodesStreamingForSubscription() == 1,
                      CROSS_NODE_TIMEOUT_MS, POLL_INTERVAL_MS);
    int ownerNode = findApplyWorkerNode();
    int enableNode = otherNode(ownerNode);

    // enableNode's launcher probes and remembers the subscription as owned.
    wakeLauncherOnNode(enableNode);
    Thread.sleep(LOCK_LOSER_SETTLE_MS);
    assertEquals(1, nodesRunningApplyWorker());

    // DISABLE on the owner's node, so its worker exits on the local sinval.
    try (Connection conn = nodeConn(ownerNode, SUB_DB);
         Statement stmt = conn.createStatement()) {
      stmt.execute("ALTER SUBSCRIPTION " + SUB_NAME + " DISABLE");
    }
    TestUtils.waitFor(() -> nodesRunningApplyWorker() == 0,
                      CROSS_NODE_TIMEOUT_MS, POLL_INTERVAL_MS);

    LOG.info("Re-enabling the subscription on node {}", enableNode);
    try (Connection conn = nodeConn(enableNode, SUB_DB);
         Statement stmt = conn.createStatement()) {
      stmt.execute("ALTER SUBSCRIPTION " + SUB_NAME + " ENABLE");
    }
    TestUtils.waitFor(() -> nodesStreamingForSubscription() == 1,
                      CROSS_NODE_TIMEOUT_MS, POLL_INTERVAL_MS);
  }

  /** Whether pg_subscription reports SUB_NAME enabled, read via a node. */
  private boolean subscriptionEnabledOnNode(int tserverIdx) throws Exception {
    try (Connection conn = nodeConn(tserverIdx, SUB_DB);
         Statement stmt = conn.createStatement();
         ResultSet rs = stmt.executeQuery(
             "SELECT subenabled FROM pg_subscription WHERE subname = '"
             + SUB_NAME + "'")) {
      return rs.next() && rs.getBoolean(1);
    }
  }

  /**
   * A worker that hits an apply error under disable_on_error disables the
   * subscription itself - a catalog write made by a worker, not by DDL.
   * Launchers must then stop launching for it even though its advisory lock
   * is now free; they scan pg_subscription, so they see the disable anyway.
   * A session on another node that has the row cached sees it only through
   * the catalog version bump DisableSubscription makes, so DROP SUBSCRIPTION's
   * "must be disabled" check, which reads the cached row, covers that.
   */
  @Test
  public void testDisableOnErrorSeenByAllNodes() throws Exception {
    createPublishedTable("t");
    try (Statement pub = pubConn.createStatement()) {
      pub.execute("CREATE PUBLICATION " + PUB_NAME + " FOR TABLE t");
    }
    try (Statement sub = subConn.createStatement()) {
      sub.execute(createSubscriptionSql(
          SUB_NAME, PUB_NAME, "copy_data = false, disable_on_error = true"));
    }

    TestUtils.waitFor(() -> nodesRunningApplyWorker() == 1,
                      CROSS_NODE_TIMEOUT_MS, POLL_INTERVAL_MS);

    // Drop the target table, then publish a row for it: the apply fails in
    // logicalrep_rel_open, before any DML executes, which keeps the error
    // independent of how far this branch's apply path goes.
    try (Statement sub = subConn.createStatement()) {
      sub.execute("DROP TABLE t");
    }

    // Cache the enabled row in a session on a node other than the worker's.
    // Wait out the DROP TABLE
    // version bump first, so that its refresh comes before the row is cached.
    int cacheNode = (findApplyWorkerNode() + 1) % NUM_NODES;
    Thread.sleep(3000);
    try (Connection cached = nodeConn(cacheNode, SUB_DB);
         Statement cachedStmt = cached.createStatement()) {
      cachedStmt.execute("SELECT 1");
      try {
        cachedStmt.execute("DROP SUBSCRIPTION " + SUB_NAME);
        fail("DROP SUBSCRIPTION of an enabled subscription must fail");
      } catch (SQLException e) {
        assertTrue(e.getMessage(), e.getMessage().contains("while it is enabled"));
      }

      try (Statement pub = pubConn.createStatement()) {
        pub.execute("INSERT INTO t VALUES (1, 'v1')");
      }

      // The worker errors, disables the subscription, and exits; every node
      // must observe the disable.
      for (int node = 0; node < NUM_NODES; node++) {
        final int n = node;
        LOG.info("Waiting for node {} to see the subscription disabled", n);
        TestUtils.waitFor(() -> !subscriptionEnabledOnNode(n),
                          CROSS_NODE_TIMEOUT_MS, POLL_INTERVAL_MS);
      }

      // No launcher may start a worker for a disabled subscription, even
      // though its advisory lock is free now.
      Thread.sleep(LOCK_LOSER_SETTLE_MS);
      assertEquals("no worker may run for a disabled subscription",
                   0, nodesRunningApplyWorker());

      // Fails "while it is enabled" if the cached row was never refreshed.
      cachedStmt.execute("DROP SUBSCRIPTION " + SUB_NAME);
    }
  }

  /**
   * Without invalidation messages, subscription DDL run on another node would
   * never reach the worker, so CREATE SUBSCRIPTION refuses and no apply worker
   * may start.
   */
  @Test
  public void testNoWorkerWithoutInvalidationMessages() throws Exception {
    // Off for the workers only: CREATE SUBSCRIPTION refuses to run without
    // invalidation messages, and this session was opened before the change.
    // The tserver gflag must stay on with object locking.
    try (Statement stmt = subConn.createStatement()) {
      stmt.execute("ALTER DATABASE " + SUB_DB
                   + " SET yb_enable_invalidation_messages = false");
    }
    // A session opened after the change has them off, and is refused.
    try (Connection conn = nodeConn(0, SUB_DB);
         Statement stmt = conn.createStatement()) {
      runInvalidQuery(stmt,
                      "CREATE SUBSCRIPTION refused_sub CONNECTION 'host=127.0.0.1 "
                      + "dbname=" + PUB_DB + "' PUBLICATION " + PUB_NAME
                      + " WITH (connect = false)",
                      "CREATE SUBSCRIPTION is unavailable");
    }
    createSingleTableSubscription(false /* copyData */);

    // Launchers keep starting workers (every wal_retrieve_retry_interval,
    // 5s), each of which must exit at once.  A worker that runs shows the
    // same pid in two samples.  received_lsn cannot tell it apart: an idle
    // worker first reports it on a walsender keepalive, which can come
    // after these samples.
    Thread.sleep(LOCK_LOSER_SETTLE_MS);
    int[] first = new int[NUM_NODES];
    for (int node = 0; node < NUM_NODES; node++) {
      try (Connection conn = nodeConn(node, SUB_DB)) {
        first[node] = applyWorkerPid(conn, SUB_NAME);
      }
    }
    Thread.sleep(3000);
    for (int node = 0; node < NUM_NODES; node++) {
      try (Connection conn = nodeConn(node, SUB_DB)) {
        int pid = applyWorkerPid(conn, SUB_NAME);
        assertTrue("no apply worker may keep running without invalidation "
                   + "messages; node " + node + " pid " + pid,
                   pid == -1 || pid != first[node]);
      }
    }
    assertTrue(subscriptionEnabledOnNode(0));
  }

  /**
   * REFRESH removing a table whose tablesync origin does not exist must not
   * lock pg_replication_origin.  A YB object lock carries no lock tag type,
   * so locking origin 0 would be an AccessExclusiveLock on the catalog
   * itself, which waits for every RowExclusiveLock on it: a tablesync worker
   * creating or advancing its origin holds one until commit.
   */
  @Test
  public void testRefreshDropsMissingOriginWithoutLock() throws Exception {
    // No tablesync worker starts, so the tables stay in INIT with no origin.
    restartWithPgConf("max_sync_workers_per_subscription=0");
    createPublishedTable("t1");
    createPublishedTable("t2");
    try (Statement pub = pubConn.createStatement();
         Statement sub = subConn.createStatement()) {
      pub.execute("CREATE PUBLICATION " + PUB_NAME + " FOR TABLE t1, t2");
      sub.execute(createSubscriptionSql(SUB_NAME, PUB_NAME, true /* copyData */));
    }
    TestUtils.waitFor(() -> nodesStreamingForSubscription() == 1,
                      CROSS_NODE_TIMEOUT_MS, POLL_INTERVAL_MS);
    assertEquals("i", relState("t1"));

    // The REFRESH runs on the owner: elsewhere it refuses to remove a table
    // that is not yet synchronized.
    int owner = findApplyWorkerNode();
    try (Statement pub = pubConn.createStatement();
         Connection holder = nodeConn(owner, SUB_DB);
         Statement holderStmt = holder.createStatement();
         Connection ownerConn = nodeConn(owner, SUB_DB);
         Statement ownerStmt = ownerConn.createStatement()) {
      pub.execute("ALTER PUBLICATION " + PUB_NAME + " DROP TABLE t1");

      holder.setAutoCommit(false);
      holderStmt.execute(
          "LOCK TABLE pg_replication_origin IN ROW EXCLUSIVE MODE");

      ownerStmt.execute("SET statement_timeout = '10s'");
      ownerStmt.execute("ALTER SUBSCRIPTION " + SUB_NAME
                        + " REFRESH PUBLICATION");
      holder.rollback();
    }
    assertEquals("t1 must be removed", null, relState("t1"));
  }

  /** Whether the worker with this pid on node waits for a lock. */
  private boolean waitingForLock(int tserverIdx, int pid) throws Exception {
    try (Connection conn = nodeConn(tserverIdx, SUB_DB);
         Statement stmt = conn.createStatement();
         ResultSet rs = stmt.executeQuery(
             "SELECT 1 FROM pg_stat_activity WHERE pid = " + pid
             + " AND wait_event_type = 'Lock'")) {
      return rs.next();
    }
  }

  /**
   * A worker that disables its subscription on an apply error rewrites the
   * whole pg_subscription row.  An ALTER SUBSCRIPTION on another node that is
   * still open when the worker gets there must survive: the worker has to
   * read the row only after the ALTER commits.  Under object locking only
   * the subscription's object lock orders the two writes, so the worker must
   * take it before reading the row (YbLockSubscriptionForUpdate).
   */
  @Test
  public void testDisableOnErrorKeepsConcurrentAlter() throws Exception {
    createPublishedTable("t");
    try (Statement pub = pubConn.createStatement()) {
      pub.execute("CREATE PUBLICATION " + PUB_NAME + " FOR TABLE t");
    }
    try (Statement sub = subConn.createStatement()) {
      sub.execute(createSubscriptionSql(
          SUB_NAME, PUB_NAME, "copy_data = false, disable_on_error = true"));
    }
    TestUtils.waitFor(() -> nodesStreamingForSubscription() == 1,
                      CROSS_NODE_TIMEOUT_MS, POLL_INTERVAL_MS);
    int owner = findApplyWorkerNode();
    int other = otherNode(owner);
    int pid;
    try (Connection conn = nodeConn(owner, SUB_DB)) {
      pid = applyWorkerPid(conn, SUB_NAME);
    }
    LOG.info("Apply worker {} on node {}, ALTER from node {}", pid, owner,
             other);

    // The apply of the next row fails in logicalrep_rel_open, as in
    // testDisableOnErrorSeenByAllNodes.
    try (Statement sub = subConn.createStatement()) {
      sub.execute("DROP TABLE t");
    }

    try (Connection alterConn = nodeConn(other, SUB_DB);
         Statement alterStmt = alterConn.createStatement()) {
      alterConn.setAutoCommit(false);
      alterStmt.execute("ALTER SUBSCRIPTION " + SUB_NAME
                        + " SET (synchronous_commit = 'local')");

      try (Statement pub = pubConn.createStatement()) {
        pub.execute("INSERT INTO t VALUES (1, 'v1')");
      }

      // The worker now waits in DisableSubscription for the subscription
      // lock the open ALTER holds.  If this node does not report the wait,
      // a fixed settle works too: the worker stays blocked until COMMIT.
      try {
        TestUtils.waitFor(() -> waitingForLock(owner, pid),
                          BuildTypeUtil.adjustTimeout(15000), POLL_INTERVAL_MS);
      } catch (Exception e) {
        LOG.info("No lock wait reported for worker {}; continuing", pid);
      }

      alterConn.commit();
    }

    TestUtils.waitFor(() -> !subscriptionEnabledOnNode(other),
                      CROSS_NODE_TIMEOUT_MS, POLL_INTERVAL_MS);
    try (Connection conn = nodeConn(other, SUB_DB);
         Statement stmt = conn.createStatement();
         ResultSet rs = stmt.executeQuery(
             "SELECT subsynccommit FROM pg_subscription WHERE subname = '"
             + SUB_NAME + "'")) {
      assertTrue(rs.next());
      assertEquals("disabling the subscription on error must not undo an "
                   + "ALTER that committed while the worker waited for it",
                   "local", rs.getString(1));
    }
  }

  /**
   * The apply worker clears subskiplsn once it has skipped the transaction,
   * and bumps the catalog version doing so.  Without the bump, a session on
   * another node that has the row cached writes the old subskiplsn back with
   * its next ALTER SUBSCRIPTION.
   *
   * Any other version bump between that session caching the row and its
   * ALTER would refresh the row by itself.  So the session runs SKIP while
   * the worker is down between retries, then caches the row with a statement
   * that reads it and fails; only after that does the worker restart and
   * clear subskiplsn.
   */
  @Test
  public void testSkipLsnClearReachesOtherNodes() throws Exception {
    // A failed worker restarts a minute later, on its own node: the other
    // launchers probe once, find the subscription owned, and leave it.
    restartWithPgConf("yb_subscription_takeover_probe_interval_ms=3600000",
                      "wal_retrieve_retry_interval=60s");
    List<String> finished = collectFinishLsnLines();
    createSingleTableSubscription(false /* copyData */);
    TestUtils.waitFor(() -> nodesStreamingForSubscription() == 1,
                      CROSS_NODE_TIMEOUT_MS, POLL_INTERVAL_MS);
    int owner = findApplyWorkerNode();
    int other = otherNode(owner);
    for (int node = 0; node < NUM_NODES; node++) {
      if (node != owner) {
        wakeLauncherOnNode(node);
      }
    }
    Thread.sleep(LOCK_LOSER_SETTLE_MS);
    assertEquals(1, nodesRunningApplyWorker());

    // The publisher's transaction fails on the subscriber's row 1.  Row 2
    // shows whether the whole transaction was skipped.
    try (Statement sub = subConn.createStatement()) {
      sub.execute("INSERT INTO t VALUES (1, 'local')");
    }
    pubConn.setAutoCommit(false);
    try (Statement pub = pubConn.createStatement()) {
      pub.execute("INSERT INTO t VALUES (1, 'from-pub')");
      pub.execute("INSERT INTO t VALUES (2, 'collateral')");
    }
    pubConn.commit();
    pubConn.setAutoCommit(true);
    TestUtils.waitFor(() -> finishLsn(finished) != null, CROSS_NODE_TIMEOUT_MS,
                      POLL_INTERVAL_MS);
    String lsn = finishLsn(finished);
    LOG.info("Skipping {} from node {}; the worker runs on node {}", lsn, other,
             owner);

    try (Connection cached = nodeConn(other, SUB_DB);
         Statement cachedStmt = cached.createStatement()) {
      cachedStmt.execute("ALTER SUBSCRIPTION " + SUB_NAME + " SKIP (lsn = '"
                         + lsn + "')");
      try {
        cachedStmt.execute("DROP SUBSCRIPTION " + SUB_NAME);
        fail("DROP SUBSCRIPTION of an enabled subscription must fail");
      } catch (SQLException e) {
        assertTrue(e.getMessage(), e.getMessage().contains("while it is enabled"));
      }
      assertEquals("the worker must clear subskiplsn only after the row is "
                   + "cached", lsn, subskiplsn(cached));

      TestUtils.waitFor(() -> "0/0".equals(subskiplsn(subConn)),
                        SKIP_TIMEOUT_MS, POLL_INTERVAL_MS);
      assertEquals("the worker must have stayed on its node", owner,
                   findApplyWorkerNode());

      cachedStmt.execute("ALTER SUBSCRIPTION " + SUB_NAME
                         + " SET (synchronous_commit = 'local')");
    }
    assertEquals("an ALTER on another node must not write back the cleared "
                 + "subskiplsn", "0/0", subskiplsn(subConn));

    try (Statement pub = pubConn.createStatement()) {
      pub.execute("INSERT INTO t VALUES (3, 'after-skip')");
    }
    TestUtils.waitFor(() -> "1=local 3=after-skip".equals(subscriberRows()),
                      CROSS_NODE_TIMEOUT_MS, POLL_INTERVAL_MS);
  }

  /** The subscriber's rows of t as "id=val ...". */
  private String subscriberRows() throws Exception {
    try (Statement sub = subConn.createStatement();
         ResultSet rs = sub.executeQuery(
             "SELECT string_agg(id || '=' || val, ' ' ORDER BY id) FROM t")) {
      return rs.next() ? rs.getString(1) : null;
    }
  }

  /** Collects the apply worker's finish-LSN CONTEXT lines from every node. */
  private List<String> collectFinishLsnLines() {
    List<String> lines = Collections.synchronizedList(new ArrayList<>());
    for (MiniYBDaemon tserver : miniCluster.getTabletServers().values()) {
      tserver.getLogPrinter().addErrorListener(new LogErrorListener() {
        @Override
        public void handleLine(String line) {
          if (FINISH_LSN.matcher(line).find()) {
            lines.add(line);
          }
        }

        @Override
        public void reportErrorsAtEnd() {
        }
      });
    }
    return lines;
  }

  /** The finish LSN in the first collected line, or null. */
  private static String finishLsn(List<String> lines) {
    synchronized (lines) {
      for (String line : lines) {
        Matcher m = FINISH_LSN.matcher(line);
        if (m.find()) {
          return m.group(1);
        }
      }
    }
    return null;
  }

  /** subskiplsn of SUB_NAME as conn reads it from pg_subscription. */
  private static String subskiplsn(Connection conn) throws Exception {
    try (Statement stmt = conn.createStatement();
         ResultSet rs = stmt.executeQuery(
             "SELECT CASE WHEN subskiplsn = '0/0'::pg_lsn THEN '0/0' "
             + "ELSE subskiplsn::text END FROM pg_subscription "
             + "WHERE subname = '" + SUB_NAME + "'")) {
      assertTrue(rs.next());
      return rs.getString(1);
    }
  }

  /**
   * With more subscriptions than max_logical_replication_workers (default 4),
   * every subscription must still end up with exactly one apply worker.
   *
   * Before the launcher probed the advisory lock, every node launched a
   * worker for every subscription and the losers parked while holding their
   * worker slots.  With subscriptions >= slots that pinned every slot on
   * every node, so at least one subscription could never start and no
   * tablesync worker could ever run - a permanent stall, not a slowdown.
   * With the probe, a node spends slots only on subscriptions it owns, and a
   * subscription that found one node's slots full stays unlocked until
   * another node's probe picks it up.
   */
  @Test
  public void testMoreSubscriptionsThanWorkerSlots() throws Exception {
    final int numSubs = 5;  // > max_logical_replication_workers (4)

    for (int i = 1; i <= numSubs; i++) {
      createPublishedTable("t" + i);
      try (Statement pub = pubConn.createStatement()) {
        pub.execute("CREATE PUBLICATION " + PUB_NAME + "_" + i
                    + " FOR TABLE t" + i);
      }
    }
    for (int i = 1; i <= numSubs; i++) {
      try (Statement sub = subConn.createStatement()) {
        sub.execute(createSubscriptionSql(SUB_NAME + "_" + i,
                                          PUB_NAME + "_" + i,
                                          false /* copyData */));
      }
    }

    // CREATE SUBSCRIPTION wakes only node 0's launcher; nudge the others so
    // whichever subscription node 0 has no slot for is claimed without
    // waiting for their next timed rescan (a no-op ENABLE wakes the local
    // launcher).
    for (int node = 1; node < NUM_NODES; node++) {
      try (Connection conn = nodeConn(node, SUB_DB);
           Statement stmt = conn.createStatement()) {
        stmt.execute("ALTER SUBSCRIPTION " + SUB_NAME + "_1 ENABLE");
      }
    }

    /*
     * Every subscription must end up claimed by exactly one node.  The pid
     * check (workerAlive) is the readiness signal: received_lsn
     * (streamingWorkerAlive) is first set by a walsender keepalive, which
     * has been observed to lag by minutes when several idle walsenders
     * share a node.
     */
    for (int i = 1; i <= numSubs; i++) {
      final String name = SUB_NAME + "_" + i;
      LOG.info("Waiting for a worker to claim {}", name);
      TestUtils.waitFor(() -> nodesRunningApplyWorkerFor(name) == 1,
                        SLOT_PRESSURE_TIMEOUT_MS, POLL_INTERVAL_MS);
    }

    // And it must hold: exactly one worker per subscription.
    for (int round = 0; round < 3; round++) {
      for (int i = 1; i <= numSubs; i++) {
        assertEquals("exactly one node may run a worker for subscription " + i,
                     1, nodesRunningApplyWorkerFor(SUB_NAME + "_" + i));
      }
      Thread.sleep(2000);
    }
  }

  // ---------------------------------------------------------------------------
  //  Tablesync workers stay with their apply worker; cross-node DROP / REFRESH
  // ---------------------------------------------------------------------------

  /** Some node other than ownerNode. */
  private static int otherNode(int ownerNode) {
    return (ownerNode + 1) % NUM_NODES;
  }

  /** srsubstate of table for SUB_NAME, or null if it is not in the subscription. */
  private String relState(String table) throws Exception {
    try (Statement stmt = subConn.createStatement();
         ResultSet rs = stmt.executeQuery(
             "SELECT sr.srsubstate FROM pg_subscription_rel sr "
             + "JOIN pg_subscription s ON sr.srsubid = s.oid "
             + "WHERE s.subname = '" + SUB_NAME + "' "
             + "AND sr.srrelid = '" + table + "'::regclass")) {
      return rs.next() ? rs.getString(1) : null;
    }
  }

  /** Whether the publisher still has a replication slot named slotName. */
  private boolean publisherHasSlot(String slotName) throws Exception {
    try (Statement stmt = pubConn.createStatement();
         ResultSet rs = stmt.executeQuery(
             "SELECT count(*) FROM pg_replication_slots WHERE slot_name = '"
             + slotName + "'")) {
      return rs.next() && rs.getInt(1) > 0;
    }
  }

  /**
   * {apply workers, tablesync workers} running for SUB_NAME on a node.  One
   * query, so both counts come from the same read of that node's worker slots.
   */
  private int[] workerCountsOnNode(int tserverIdx) throws Exception {
    try (Connection conn = nodeConn(tserverIdx, SUB_DB);
         Statement stmt = conn.createStatement();
         ResultSet rs = stmt.executeQuery(
             "SELECT count(*) FILTER (WHERE relid IS NULL), "
             + "count(*) FILTER (WHERE relid IS NOT NULL) "
             + "FROM pg_stat_subscription WHERE subname = '" + SUB_NAME + "' "
             + "AND pid IS NOT NULL")) {
      assertTrue(rs.next());
      return new int[] {rs.getInt(1), rs.getInt(2)};
    }
  }

  /** Tablesync workers may run only next to an apply worker, on one node. */
  private void assertTablesyncOnlyWithApplyWorker() throws Exception {
    int nodesWithTablesync = 0;
    for (int node = 0; node < NUM_NODES; node++) {
      int[] counts = workerCountsOnNode(node);
      if (counts[1] > 0) {
        nodesWithTablesync++;
        assertTrue("node " + node + " runs a tablesync worker without an "
                   + "apply worker", counts[0] > 0);
      }
    }
    assertTrue("tablesync workers run on " + nodesWithTablesync + " nodes",
               nodesWithTablesync <= 1);
  }

  /**
   * A tablesync worker must not outlive its apply worker.  The SYNCWAIT /
   * CATCHUP handoff is in the owner node's shared memory, and once the apply
   * worker's lock is free another node can take over and start a second
   * tablesync worker for the same table.  The apply worker's exit hook stops
   * its tablesync workers before it releases the lock.
   *
   * An ALWAYS row trigger that sleeps keeps the initial COPY running long
   * enough to kill the apply worker in the middle of it.  A table with a
   * trigger also makes YB COPY use one transaction, so the interrupted COPY
   * rolls back and the retry starts from an empty table.
   */
  @Test
  public void testApplyExitStopsTablesyncWorkers() throws Exception {
    final int numRows = 3000;
    createPublishedTable("t");
    try (Statement pub = pubConn.createStatement();
         Statement sub = subConn.createStatement()) {
      pub.execute("INSERT INTO t SELECT g, 'v' || g "
                  + "FROM generate_series(1, " + numRows + ") g");
      pub.execute("CREATE PUBLICATION " + PUB_NAME + " FOR TABLE t");
      sub.execute("CREATE FUNCTION slow_row() RETURNS trigger LANGUAGE plpgsql "
                  + "AS $$ BEGIN PERFORM pg_sleep(0.01); RETURN NEW; END $$");
      sub.execute("CREATE TRIGGER slow_copy BEFORE INSERT ON t "
                  + "FOR EACH ROW EXECUTE FUNCTION slow_row()");
      sub.execute("ALTER TABLE t ENABLE ALWAYS TRIGGER slow_copy");
      sub.execute(createSubscriptionSql(SUB_NAME, PUB_NAME, true /* copyData */));
    }

    // Wait for the COPY to be under way on the owner node.
    final int[] owner = {-1};
    TestUtils.waitFor(() -> {
      for (int node = 0; node < NUM_NODES; node++) {
        int[] counts = workerCountsOnNode(node);
        if (counts[0] > 0 && counts[1] > 0) {
          owner[0] = node;
          return true;
        }
      }
      return false;
    }, CROSS_NODE_TIMEOUT_MS, POLL_INTERVAL_MS);

    int applyPid;
    int syncPid;
    try (Connection conn = nodeConn(owner[0], SUB_DB);
         Statement stmt = conn.createStatement();
         ResultSet rs = stmt.executeQuery(
             "SELECT pid FROM pg_stat_subscription WHERE subname = '" + SUB_NAME
             + "' AND pid IS NOT NULL AND relid IS NOT NULL")) {
      assertTrue(rs.next());
      syncPid = rs.getInt(1);
      applyPid = applyWorkerPid(conn, SUB_NAME);
    }
    LOG.info("Terminating apply worker pid {} on node {} while tablesync "
             + "worker pid {} copies", applyPid, owner[0], syncPid);
    try (Connection conn = nodeConn(owner[0], SUB_DB);
         Statement stmt = conn.createStatement()) {
      stmt.execute("SELECT pg_terminate_backend(" + applyPid + ")");
    }

    // The tablesync worker goes with it, long before its COPY could finish.
    final int deadSyncPid = syncPid;
    TestUtils.waitFor(() -> {
      try (Connection conn = nodeConn(owner[0], SUB_DB);
           Statement stmt = conn.createStatement();
           ResultSet rs = stmt.executeQuery(
               "SELECT count(*) FROM pg_stat_subscription WHERE pid = "
               + deadSyncPid)) {
        return rs.next() && rs.getInt(1) == 0;
      }
    }, CROSS_NODE_TIMEOUT_MS, POLL_INTERVAL_MS);
    String state = relState("t");
    assertTrue("the COPY must have been interrupted, state " + state,
               "i".equals(state) || "d".equals(state));

    // Through the restart, possibly on another node, the copy completes and
    // tablesync workers only ever run next to an apply worker.
    //
    // TODO(#32959): wait for 's' or 'r' again.  Catch-up compares the apply
    // slot's LSN with the tablesync slot's, and with catalog transactions
    // taking LSNs (ysql_yb_enable_replication_slot_transactional_ddl) the
    // restarted apply worker stays ahead on this idle publisher.
    TestUtils.waitFor(() -> {
      assertTablesyncOnlyWithApplyWorker();
      String s = relState("t");
      return "f".equals(s) || "s".equals(s) || "r".equals(s);
    }, COPY_TIMEOUT_MS, POLL_INTERVAL_MS);

    try (Statement stmt = subConn.createStatement();
         ResultSet rs = stmt.executeQuery("SELECT count(*) FROM t")) {
      assertTrue(rs.next());
      assertEquals("the retried COPY must load every row once",
                   numRows, rs.getInt(1));
    }
  }

  /**
   * DROP SUBSCRIPTION stops workers only on its own node and then drops the
   * slot with WAIT.  An apply worker on another node exits only once it sees
   * the DROP committed, so that WAIT used to hang.  DROP of an enabled
   * subscription therefore fails on every node.  Right after DISABLE, DROP
   * from another node must succeed: the owner exits on its own once it sees
   * the DISABLE, and the WAIT waits only for that.
   */
  @Test
  public void testDropRequiresDisable() throws Exception {
    createSingleTableSubscription(false /* copyData */);
    TestUtils.waitFor(() -> nodesRunningApplyWorker() == 1,
                      CROSS_NODE_TIMEOUT_MS, POLL_INTERVAL_MS);
    int owner = findApplyWorkerNode();
    int other = otherNode(owner);

    for (int node : new int[] {owner, other}) {
      try (Connection conn = nodeConn(node, SUB_DB);
           Statement stmt = conn.createStatement()) {
        runInvalidQuery(stmt, "DROP SUBSCRIPTION " + SUB_NAME,
                        "while it is enabled");
      }
    }
    assertEquals("the failed DROPs must leave the worker running",
                 1, nodesRunningApplyWorker());

    try (Connection conn = nodeConn(other, SUB_DB);
         Statement stmt = conn.createStatement()) {
      stmt.execute("ALTER SUBSCRIPTION " + SUB_NAME + " DISABLE");
      long start = System.currentTimeMillis();
      stmt.execute("DROP SUBSCRIPTION " + SUB_NAME);
      LOG.info("DROP on node {} right after DISABLE took {} ms (owner node {})",
               other, System.currentTimeMillis() - start, owner);
    }

    assertTrue("DROP must drop the slot on the publisher",
               !publisherHasSlot(SUB_NAME));
    Thread.sleep(LOCK_LOSER_SETTLE_MS);
    assertEquals("no node may run a worker for a dropped subscription",
                 0, nodesRunningApplyWorker());
  }

  /**
   * Every node must compute the same name for a tablesync slot, because the
   * slot is looked up by name from whichever node resumes the sync or drops
   * the subscription.  Named after a node's system identifier, a DROP from
   * another node missed the slot and left it on the publisher.
   *
   * A slow ALWAYS trigger keeps the copy running, so the slot, which the
   * tablesync worker creates before it copies, is there when the
   * subscription is disabled; only the next attempt would drop it.
   */
  @Test
  public void testCrossNodeDropDropsTablesyncSlot() throws Exception {
    crossNodeDropDropsTablesyncSlot(false /* hideLocalUuid */);
  }

  /**
   * The same, from a node whose tserver has no universe UUID yet, as each
   * does until a heartbeat delivers the one the master assigned.  Naming the
   * slot after the local UUID, that node's DROP missed the slot.
   */
  @Test
  public void testCrossNodeDropWithoutLocalUniverseUuid() throws Exception {
    crossNodeDropDropsTablesyncSlot(true /* hideLocalUuid */);
  }

  private void crossNodeDropDropsTablesyncSlot(boolean hideLocalUuid)
      throws Exception {
    // About a minute of copy: the DISABLE must reach the owner well before the
    // copy could finish.
    final int numRows = 6000;
    createPublishedTable("t");
    try (Statement pub = pubConn.createStatement();
         Statement sub = subConn.createStatement()) {
      pub.execute("INSERT INTO t SELECT g, 'v' || g "
                  + "FROM generate_series(1, " + numRows + ") g");
      pub.execute("CREATE PUBLICATION " + PUB_NAME + " FOR TABLE t");
      sub.execute("CREATE FUNCTION slow_row() RETURNS trigger LANGUAGE plpgsql "
                  + "AS $$ BEGIN PERFORM pg_sleep(0.01); RETURN NEW; END $$");
      sub.execute("CREATE TRIGGER slow_copy BEFORE INSERT ON t "
                  + "FOR EACH ROW EXECUTE FUNCTION slow_row()");
      sub.execute("ALTER TABLE t ENABLE ALWAYS TRIGGER slow_copy");
      sub.execute(createSubscriptionSql(SUB_NAME, PUB_NAME, true /* copyData */));
    }

    String prefix = tablesyncSlotPrefix(subConn, SUB_NAME, "t");
    String expectedSlot = expectedTablesyncSlotName(subConn, SUB_NAME, "t");
    TestUtils.waitFor(() -> !slotsWithPrefix(pubConn, prefix).isEmpty(),
                      CROSS_NODE_TIMEOUT_MS, POLL_INTERVAL_MS);
    assertEquals("the tablesync slot must be named after the universe",
                 Collections.singletonList(expectedSlot),
                 slotsWithPrefix(pubConn, prefix));

    int owner = findApplyWorkerNode();
    assertTrue("no node runs the apply worker", owner >= 0);
    int other = otherNode(owner);
    try (Connection conn = nodeConn(other, SUB_DB);
         Statement stmt = conn.createStatement()) {
      stmt.execute("ALTER SUBSCRIPTION " + SUB_NAME + " DISABLE");
    }
    TestUtils.waitFor(() -> {
      for (int node = 0; node < NUM_NODES; node++) {
        int[] counts = workerCountsOnNode(node);
        if (counts[0] + counts[1] > 0) {
          return false;
        }
      }
      return true;
    }, CROSS_NODE_TIMEOUT_MS, POLL_INTERVAL_MS);
    assertEquals("the copy must have been interrupted", "d", relState("t"));
    assertTrue("the interrupted sync must leave its slot",
               publisherHasSlot(expectedSlot));

    HostAndPort otherTserver = tserverHostPortForNode(other);
    if (hideLocalUuid) {
      setServerFlag(otherTserver, "TEST_ysql_hide_universe_uuid", "true");
    }
    try (Connection conn = nodeConn(other, SUB_DB);
         Statement stmt = conn.createStatement()) {
      if (hideLocalUuid) {
        assertEquals("node " + other + " must report no universe UUID", "0",
                     scalar(stmt, "SELECT count(*) FROM yb_servers() "
                            + "WHERE universe_uuid <> ''"));
      }
      stmt.execute("DROP SUBSCRIPTION " + SUB_NAME);
    } finally {
      if (hideLocalUuid) {
        setServerFlag(otherTserver, "TEST_ysql_hide_universe_uuid", "false");
      }
    }
    assertEquals("DROP on node " + other + " must drop the tablesync slot "
                 + "created on node " + owner,
                 Collections.emptyList(), slotsWithPrefix(pubConn, prefix));
  }

  /**
   * REFRESH that removes a table still syncing stops its tablesync worker,
   * which works only on the owner node, so elsewhere it must fail fast.
   * Removing a table that finished syncing touches no worker and works from
   * any node, even one whose failed REFRESH saw the table still syncing.
   */
  @Test
  public void testCrossNodeRefreshRemovingTables() throws Exception {
    // Trips the relcache in-progress assertion of #39366 in assert builds.
    assumeTrue("fails in non-release builds until #39366 is fixed",
               TestUtils.isReleaseBuild());
    createPublishedTable("t1");
    createPublishedTable("t2");
    createPublishedTable("t3");
    try (Statement pub = pubConn.createStatement();
         Statement sub = subConn.createStatement()) {
      for (String t : new String[] {"t1", "t2", "t3"}) {
        pub.execute("INSERT INTO " + t + " SELECT g, 'v' || g "
                    + "FROM generate_series(1, 100) g");
      }
      pub.execute("CREATE PUBLICATION " + PUB_NAME + " FOR TABLE t1, t2, t3");
      // The COPYs of t2 and t3 fail these subscriber-only CHECKs and retry
      // forever, so both stay in DATASYNC.
      for (String t : new String[] {"t2", "t3"}) {
        pub.execute("UPDATE " + t + " SET val = 'bad' WHERE id = 1");
        sub.execute("ALTER TABLE " + t + " ADD CONSTRAINT " + t
                    + "_not_bad CHECK (val <> 'bad')");
      }
      sub.execute(createSubscriptionSql(SUB_NAME, PUB_NAME, true /* copyData */));
    }
    TestUtils.waitFor(() -> nodesRunningApplyWorker() == 1,
                      CROSS_NODE_TIMEOUT_MS, POLL_INTERVAL_MS);
    TestUtils.waitFor(() -> {
      String s = relState("t1");
      return "s".equals(s) || "r".equals(s);
    }, COPY_TIMEOUT_MS, POLL_INTERVAL_MS);
    for (String t : new String[] {"t2", "t3"}) {
      String state = relState(t);
      assertTrue(t + " must still be syncing, state " + state,
                 "i".equals(state) || "d".equals(state));
    }

    int owner = findApplyWorkerNode();
    int other = otherNode(owner);
    String refresh = "ALTER SUBSCRIPTION " + SUB_NAME + " REFRESH PUBLICATION";

    try (Statement pub = pubConn.createStatement();
         Statement sub = subConn.createStatement();
         Connection otherConn = nodeConn(other, SUB_DB);
         Statement otherStmt = otherConn.createStatement()) {
      pub.execute("ALTER PUBLICATION " + PUB_NAME + " DROP TABLE t1");
      otherStmt.execute(refresh);
      assertEquals("t1 must be removed", null, relState("t1"));

      pub.execute("ALTER PUBLICATION " + PUB_NAME + " DROP TABLE t2");
      runInvalidQuery(otherStmt, refresh, "while the table is being synchronized");
      assertTrue("the failed REFRESH must keep t2", relState("t2") != null);

      // That REFRESH read t2's state on the other node while t2 was syncing.
      // Once t2 finishes, removing it from there must see the new state.
      pub.execute("ALTER PUBLICATION " + PUB_NAME + " ADD TABLE t2");
      sub.execute("ALTER TABLE t2 DROP CONSTRAINT t2_not_bad");
      TestUtils.waitFor(() -> {
        String s = relState("t2");
        return "s".equals(s) || "r".equals(s);
      }, COPY_TIMEOUT_MS, POLL_INTERVAL_MS);
      pub.execute("ALTER PUBLICATION " + PUB_NAME + " DROP TABLE t2");
      otherStmt.execute(refresh);
      assertEquals("t2 must be removed", null, relState("t2"));

      pub.execute("ALTER PUBLICATION " + PUB_NAME + " DROP TABLE t3");
      runInvalidQuery(otherStmt, refresh, "while the table is being synchronized");
      assertTrue("the failed REFRESH must keep t3", relState("t3") != null);
    }

    try (Connection ownerConn = nodeConn(owner, SUB_DB);
         Statement ownerStmt = ownerConn.createStatement()) {
      ownerStmt.execute(refresh);
    }
    assertEquals("t3 must be removed", null, relState("t3"));
  }

  /**
   * A session that sets up an origin loads its persisted progress, replacing what this node's
   * memory holds.  A drop clears the memory only on the node that runs it, and origin IDs are
   * reused, so another node can still hold a dropped origin's progress under the new origin's ID.
   * Without the load, a new subscription there would start from another publisher's position.
   */
  @Test
  public void testOriginSetupReplacesStaleProgress() throws Exception {
    try (Connection nodeA = nodeConn(0, SUB_DB);
         Statement stmtA = nodeA.createStatement();
         Connection nodeB = nodeConn(1, SUB_DB);
         Statement stmtB = nodeB.createStatement()) {
      String oldId = scalar(stmtA, "SELECT pg_replication_origin_create('o1')");
      // The master creates the progress table in the background, and persisting fails until then.
      TestUtils.waitFor(() -> {
        try {
          stmtA.execute("SELECT pg_replication_origin_advance('o1', '1000/0')");
          return true;
        } catch (SQLException e) {
          LOG.info("could not persist o1's progress yet: {}", e.getMessage());
          return false;
        }
      }, CROSS_NODE_TIMEOUT_MS, POLL_INTERVAL_MS);
      stmtB.execute("SELECT pg_replication_origin_drop('o1')");
      assertEquals("the new origin reuses the dropped origin's ID", oldId,
                   scalar(stmtB, "SELECT pg_replication_origin_create('o2')"));

      // Node A may need a moment to see o2 in the catalog.
      TestUtils.waitFor(() -> {
        try {
          stmtA.execute("SELECT pg_replication_origin_session_setup('o2')");
          return true;
        } catch (SQLException e) {
          LOG.info("o2 not visible on node A yet: {}", e.getMessage());
          return false;
        }
      }, CROSS_NODE_TIMEOUT_MS, POLL_INTERVAL_MS);
      assertEquals("o2's progress on node A", null,
                   scalar(stmtA, "SELECT pg_replication_origin_session_progress(false)"));
      stmtA.execute("SELECT pg_replication_origin_session_reset()");
      stmtA.execute("SELECT pg_replication_origin_drop('o2')");
    }
  }
}
