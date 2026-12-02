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
import static org.yb.AssertionWrappers.assertFalse;
import static org.yb.AssertionWrappers.assertNotEquals;
import static org.yb.AssertionWrappers.assertTrue;
import static org.yb.AssertionWrappers.fail;

import com.google.common.base.Strings;
import com.google.common.net.HostAndPort;
import com.google.protobuf.ByteString;
import com.yugabyte.PGConnection;
import com.yugabyte.PGNotification;
import java.sql.Connection;
import java.sql.SQLException;
import java.sql.Statement;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicReference;
import org.json.JSONObject;
import org.yb.minicluster.LogErrorListener;
import org.yb.minicluster.Metrics;
import org.yb.minicluster.MiniYBDaemon;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;
import org.yb.CommonNet;
import org.yb.CommonNet.CloudInfoPB;
import org.yb.CommonTypes;
import org.yb.YBTestRunner;
import org.yb.client.GetLoadMovePercentResponse;
import org.yb.client.ListSnapshotSchedulesResponse;
import org.yb.client.ModifyMasterClusterConfigBlacklist;
import org.yb.client.ModifyClusterConfigLiveReplicas;
import org.yb.client.SnapshotInfo;
import org.yb.master.CatalogEntityInfo;
import org.yb.client.ModifyClusterConfigReadReplicas;
import org.yb.client.SnapshotScheduleInfo;
import org.yb.client.TestUtils;
import org.yb.client.YBClient;
import org.yb.util.ProcessUtil;
import org.yb.util.ThrowingRunnable;
import org.yb.util.Timeouts;
import org.yb.util.YBBackupUtil;

/**
 * Tests for LISTEN/NOTIFY functionality including error handling during
 * background worker startup and basic notification delivery.
 */
@RunWith(value = YBTestRunner.class)
public class TestPgListenNotify extends BasePgListenNotifyTest {
  private static final Logger LOG = LoggerFactory.getLogger(TestPgListenNotify.class);

  private static final int TSERVER_UNRESPONSIVE_TIMEOUT_MS = 10000;
  // remove_tablet_server requires the TServer to have definitely lost its xCluster-guarded
  // information lease; keep the lease well below the time the test waits before removing.
  private static final int XCLUSTER_GUARDED_LEASE_DURATION_MS = 5000;

  private static final String CHANNEL = "test_channel";
  private static final String PAYLOAD = "test_payload";
  private static final String LARGE_PAYLOAD;
  static {
    char[] chars = new char[7000];
    Arrays.fill(chars, 'x');
    LARGE_PAYLOAD = new String(chars);
  }
  private static final String SHORT_POLLER_NO_PROGRESS_TIMEOUT_MS = "5000";
  private static final String POLLER_RESTART_LOG = "notifications poller restarting after an error";
  // Notifies, then blocks on a row another session holds; see payloadsAfterRetriedUpdate.
  private static final String RETRIED_UPDATE =
      "UPDATE notify_kv SET v = (SELECT v + 1 FROM notify_kv WHERE k = 1) WHERE k = 1"
      + " AND pg_notify('" + CHANNEL + "', 'attempt_' || clock_timestamp()) IS NOT NULL";

  @Override
  protected Map<String, String> getMasterFlags() {
    Map<String, String> flagMap = super.getMasterFlags();
    // The snapshot schedule created by testListenNotifyWithDbClone forces a multi-second
    // sys_catalog flush on a loaded sanitizer build, which costs the master leader its lease and
    // aborts concurrent DDL. Double the sanitizer failure-detection window.
    flagMap.put("leader_failure_max_missed_heartbeat_periods", "20");
    flagMap.put("tserver_unresponsive_timeout_ms",
        String.valueOf(TSERVER_UNRESPONSIVE_TIMEOUT_MS));
    return flagMap;
  }

  private HostAndPort getRpcHostPortForTServer(int index) {
    String pgHost = getPgHost(index);
    for (HostAndPort hp : miniCluster.getTabletServers().keySet()) {
      if (hp.getHost().equals(pgHost)) {
        return hp;
      }
    }
    throw new IllegalStateException("No tserver RPC HostAndPort found for index " + index);
  }

  /**
   * LISTEN should fail when cdc_max_virtual_wal_per_tserver is 0 (no virtual
   * WAL can be created for the notifications poller). After resetting the flag,
   * LISTEN and NOTIFY should work normally.
   */
  @Test
  public void testListenFailsDueToVirtualWalLimit() throws Exception {
    setVirtualWalLimit("0");
    try {
      try (Connection conn = getConnectionBuilder().connect();
           Statement stmt = conn.createStatement()) {
        stmt.execute("LISTEN " + CHANNEL);
        fail("LISTEN should have failed with cdc_max_virtual_wal_per_tserver=0");
      }
    } catch (SQLException e) {
      LOG.info("Expected LISTEN failure: {}", e.getMessage());
      assertTrue("Error should mention initialization failure",
          e.getMessage().contains("failed to initialize"));
    }

    setVirtualWalLimit("5");
    verifyListenNotifyWorks();
  }

  /**
   * LISTEN should fail when the replication slot cannot be created because the
   * max_replication_slots limit on the master is already reached. After
   * increasing the limit, LISTEN and NOTIFY should work normally.
   */
  @Test
  public void testListenFailsDueToReplicationSlotLimit() throws Exception {
    setMaxReplicationSlots("1");

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("SELECT pg_create_logical_replication_slot('blocker_slot', 'pgoutput')");
    }

    try {
      try (Connection conn = getConnectionBuilder().connect();
           Statement stmt = conn.createStatement()) {
        stmt.execute("LISTEN " + CHANNEL);
        fail("LISTEN should have failed due to replication slot limit");
      }
    } catch (SQLException e) {
      LOG.info("Expected LISTEN failure: {}", e.getMessage());
      assertTrue("Error should mention replication slots",
          e.getMessage().contains("all replication slots are in use"));
    }

    setMaxReplicationSlots("5");
    verifyListenNotifyWorks();
  }

  /**
   * Verifies that LISTEN/NOTIFY and yb_read_time cannot coexist in a session.
   *
   * Scenario:
   *   1. LISTEN succeeds when yb_read_time is unset.
   *   2. LISTEN is rejected after yb_read_time is set in autocommit mode.
   *   3. yb_read_time cannot be set to a nonzero value while listening in autocommit mode.
   *   4. LISTEN is rejected when yb_read_time is set inside an open transaction.
   *   5. yb_read_time cannot be set when LISTEN is pending inside a transaction.
   *   6. SET yb_read_time TO 0 is allowed while listening.
   *   7. yb_read_time cannot be set when LISTEN was issued in a committed subtransaction.
   */
  @Test
  public void testDisallowListenWithYbReadTime() throws Exception {
    // Under Connection Manager, keep LISTEN sticky until disconnect. If UNLISTEN unsticks the
    // connection, a later backend switch replays yb_read_time together with the other session
    // GUCs in one multi-statement query, which runs in an implicit transaction block, and the
    // check against setting yb_read_time inside a transaction block rejects it (GH #35719).
    setConnMgrReversibleStickinessExclusions("listen");
    try {
      runDisallowListenWithYbReadTime();
    } finally {
      setConnMgrReversibleStickinessExclusions("");
    }
  }

  private void runDisallowListenWithYbReadTime() throws Exception {
    try (Connection conn = getConnectionBuilder().connect();
         Statement stmt = conn.createStatement()) {
      long t1 = getSingleRow(stmt,
          "SELECT ((EXTRACT (EPOCH FROM CURRENT_TIMESTAMP))*1000000)::bigint").getLong(0);

      // 1. LISTEN succeeds when yb_read_time is unset.
      stmt.execute("LISTEN " + CHANNEL);
      stmt.execute("UNLISTEN *");

      // 2. LISTEN is rejected after yb_read_time is set in autocommit mode.
      stmt.execute("SET yb_read_time TO " + t1);
      assertExecuteFails(stmt, "LISTEN " + CHANNEL,
          "LISTEN is not allowed in a time travel session");
      stmt.execute("SET yb_read_time TO 0");

      // 3. yb_read_time cannot be set to a nonzero value while listening in autocommit mode.
      stmt.execute("LISTEN " + CHANNEL);
      assertExecuteFails(stmt, "SET yb_read_time TO " + t1,
          "yb_read_time cannot be set while LISTEN is active");
      stmt.execute("UNLISTEN *");

      // 4. LISTEN is rejected inside a transaction when yb_read_time was set at the
      //    session level. yb_disable_catalog_version_check is set first so that the setting
      //    yb_read_time is allowed inside a transaction.
      stmt.execute("BEGIN");
      stmt.execute("SET yb_disable_catalog_version_check TO true");
      stmt.execute("SET yb_read_time TO " + t1);
      assertExecuteFails(stmt, "LISTEN " + CHANNEL,
          "LISTEN is not allowed in a time travel session");
      stmt.execute("ROLLBACK");
      stmt.execute("SET yb_read_time TO 0");

      // 5. yb_read_time cannot be set when LISTEN is pending inside a transaction.
      //    yb_disable_catalog_version_check is set first so that the setting yb_read_time is
      //    allowed inside a transaction.
      stmt.execute("BEGIN");
      stmt.execute("SET yb_disable_catalog_version_check TO true");
      stmt.execute("LISTEN " + CHANNEL);
      assertExecuteFails(stmt, "SET yb_read_time TO " + t1,
          "yb_read_time cannot be set while LISTEN is active");
      stmt.execute("ROLLBACK");

      // 6. SET yb_read_time TO 0 is allowed while listening.
      stmt.execute("LISTEN " + CHANNEL);
      stmt.execute("SET yb_read_time TO 0");
      stmt.execute("UNLISTEN *");

      // 7. yb_read_time cannot be set when LISTEN was issued in a committed subtransaction.
      //    yb_disable_catalog_version_check is set first so that the setting yb_read_time is
      //    allowed inside a transaction.
      stmt.execute("BEGIN");
      stmt.execute("SET yb_disable_catalog_version_check TO true");
      stmt.execute("SAVEPOINT sp1");
      stmt.execute("LISTEN " + CHANNEL);
      stmt.execute("RELEASE SAVEPOINT sp1");
      assertExecuteFails(stmt, "SET yb_read_time TO " + t1,
          "yb_read_time cannot be set while LISTEN is active");
      stmt.execute("ROLLBACK");
    }
  }

  /**
   * Validates that LISTEN/NOTIFY continues to work after the only listening backend is killed
   * with SIGKILL.
   *
   * Scenario:
   *   1. Session 1 starts listening on channel 'c', then is killed via SIGKILL.
   *   2. Session 2 starts listening on channel 'c'.
   *   3. Session 3 sends NOTIFY on channel 'c' with a payload.
   *   4. Session 2 receives the notification with the correct payload.
   */
  @Test
  public void testListenNotifyAfterSoloListenerCrash() throws Exception {
    final String channel = "c";
    final String payload = "some payload";

    // Session 1: start listening, then crash it.
    Connection conn1 = getConnectionBuilder().withTServer(0).connect();
    try (Statement stmt1 = conn1.createStatement()) {
      stmt1.execute("LISTEN " + channel);
    }
    int pid1 = getPgBackendPid(conn1);
    LOG.info("Session 1 backend PID: " + pid1);
    ProcessUtil.signalProcess(pid1, "KILL");
    LOG.info("Sent SIGKILL to session 1 (pid " + pid1 + ")");

    // Give the system a moment to clean up the crashed backend.
    Thread.sleep(Timeouts.adjustTimeoutSecForBuildType(2000));

    // Session 2: a new listener that should work despite the previous crash.
    try (Connection conn2 = getConnectionBuilder().withTServer(0).connect();
         Statement stmt2 = conn2.createStatement()) {
      stmt2.execute("LISTEN " + channel);
      LOG.info("Session 2 is now listening on channel '" + channel + "'");

      // Session 3: send a notification.
      try (Connection conn3 = getConnectionBuilder().connect();
           Statement stmt3 = conn3.createStatement()) {
        stmt3.execute("NOTIFY " + channel + ", '" + payload + "'");
        LOG.info("Session 3 sent NOTIFY on channel '" + channel + "'");
      }

      // Poll session 2 for notifications.
      waitForNotification(conn2, channel, payload);
      LOG.info("Session 2 received notification on channel '" + channel + "'");
    }
  }

  /**
   * Validates that LISTEN/NOTIFY continues to work for a surviving listener after another
   * listening backend on the same node is killed with SIGKILL.
   *
   * Scenario:
   *   1. Session 1 starts listening on channel 'c'.
   *   2. Session 2 starts listening on channel 'c' (same node), then is killed via SIGKILL.
   *   3. Session 3 starts listening on channel 'c' (same node).
   *   3. Session 4 sends NOTIFY on channel 'c' with a payload.
   *   4. Session 1 & 3 receives the notification with the correct payload.
   */
  @Test
  public void testListenNotifyAfterPeerListenerCrash() throws Exception {
    final String channel = "c";
    final String payload = "some payload";

    // Session 1: start listening (this session survives).
    try (Connection conn1 = getConnectionBuilder().withTServer(0).connect();
         Statement stmt1 = conn1.createStatement()) {
      stmt1.execute("LISTEN " + channel);
      LOG.info("Session 1 is now listening on channel '" + channel + "'");

      // Session 2: start listening on the same node, then crash it.
      Connection conn2 = getConnectionBuilder().withTServer(0).connect();
      try (Statement stmt2 = conn2.createStatement()) {
        stmt2.execute("LISTEN " + channel);
      }
      int pid2 = getPgBackendPid(conn2);
      LOG.info("Session 2 backend PID: " + pid2);
      ProcessUtil.signalProcess(pid2, "KILL");
      LOG.info("Sent SIGKILL to session 2 (pid " + pid2 + ")");

      // Give the system a moment to clean up the crashed backend.
      Thread.sleep(Timeouts.adjustTimeoutSecForBuildType(2000));

      // Session 3: start new listening session
      try (Connection conn3 = getConnectionBuilder().withTServer(0).connect();
           Statement stmt3 = conn3.createStatement()) {
        stmt3.execute("LISTEN " + channel);

        // Session 4: send a notification.
        try (Connection conn4 = getConnectionBuilder().connect();
            Statement stmt4 = conn4.createStatement()) {
          stmt4.execute("NOTIFY " + channel + ", '" + payload + "'");
          LOG.info("Session 3 sent NOTIFY on channel '" + channel + "'");
        }

        // Poll session 1 & 3 for notifications.
        waitForNotification(conn1, channel, payload);
        waitForNotification(conn3, channel, payload);
      }
    }
  }

  /**
   * Validates that the notifications poller correctly persists its streaming position
   * (restart_lsn) to the cdc_state table after processing each transaction. When the
   * poller is killed and restarts, it should resume from the persisted position and NOT
   * re-deliver notifications that were already consumed.
   *
   * Scenario:
   *   1. Listener starts LISTEN on a channel.
   *   2. Three notifications are sent and received by the listener.
   *   3. The notifications poller is killed with SIGTERM.
   *   4. The poller restarts automatically (bgw_restart_time = 1s).
   *   5. Verify no old notifications are re-delivered to the listener.
   *   6. Send a new notification and verify it is delivered.
   */
  @Test
  public void testPollerRestartDoesNotRedeliverNotifications() throws Exception {
    final String channel = "poller_restart";

    try (Connection listenerConn = getConnectionBuilder().withTServer(0).connect();
         Statement listenerStmt = listenerConn.createStatement()) {
      listenerStmt.execute("LISTEN " + channel);

      try (Connection notifierConn = getConnectionBuilder().connect();
           Statement notifierStmt = notifierConn.createStatement()) {
        notifierStmt.execute("NOTIFY " + channel + ", 'msg1'");
        notifierStmt.execute("NOTIFY " + channel + ", 'msg2'");
        notifierStmt.execute("NOTIFY " + channel + ", 'msg3'");
      }

      List<PGNotification> received = waitForNotification(listenerConn, channel, "msg3");
      assertEquals("Should receive all 3 notifications", 3, received.size());
      LOG.info("Received initial notifications: " + received);

      // Allow the poller to finish LSN persistence for the last transaction.
      // YBCCalculatePersistAndGetRestartLSN runs after adding to the queue,
      // so there's a small window between delivery and LSN flush.
      Thread.sleep(Timeouts.adjustTimeoutSecForBuildType(2000));

      int pollerPid = getPollerPid(listenerStmt);
      LOG.info("Notifications poller PID: " + pollerPid);

      // SIGTERM causes FATAL -> proc_exit(1). The postmaster treats exit code 1
      // as a non-crash exit, so only the bgworker is restarted (not all backends).
      ProcessUtil.signalProcess(pollerPid, "TERM");
      LOG.info("Sent SIGTERM to notifications poller (pid " + pollerPid + ")");

      int newPollerPid = waitForPollerRestart(listenerStmt, pollerPid);
      LOG.info("Notifications poller restarted with PID: " + newPollerPid);

      // Give the restarted poller time to re-stream. If LSN persistence is broken,
      // old notifications would be re-delivered during this window.
      waitAndAssertNoNotifications(listenerConn,
          "Old notifications should not be re-delivered after poller restart");

      // Verify that the restarted poller delivers new notifications.
      try (Connection notifierConn = getConnectionBuilder().connect();
           Statement notifierStmt = notifierConn.createStatement()) {
        notifierStmt.execute("NOTIFY " + channel + ", 'after_restart'");
      }

      waitForNotification(listenerConn, channel, "after_restart");
      LOG.info("New notification received after poller restart");
    }
  }

  /**
   * pg_cancel_backend() on the notifications poller must not stop notification delivery. The
   * poller ignores SIGINT: it has no query to cancel, and exiting with code 0 would make the
   * postmaster unregister it, leaving every listener on the node without notifications.
   */
  @Test
  public void testCancelPollerKeepsDeliveringNotifications() throws Exception {
    final String channel = "poller_cancel";

    try (Connection listenerConn = getConnectionBuilder().withTServer(0).connect();
         Statement listenerStmt = listenerConn.createStatement()) {
      listenerStmt.execute("LISTEN " + channel);

      int pollerPid = getPollerPid(listenerStmt);
      LOG.info("Notifications poller PID: " + pollerPid);

      Row cancelled = getSingleRow(listenerStmt,
          "SELECT pg_cancel_backend(" + pollerPid + ")");
      assertTrue("pg_cancel_backend should signal the poller", cancelled.getBoolean(0));

      // Give a poller that wrongly reacted to SIGINT time to exit.
      Thread.sleep(Timeouts.adjustTimeoutSecForBuildType(2000));
      List<Row> pollers = getRowList(listenerStmt,
          "SELECT pid FROM pg_stat_activity WHERE backend_type = 'notifications poller'");
      assertEquals("The poller should keep running after pg_cancel_backend",
          1, pollers.size());
      assertEquals("The poller should not have been restarted",
          pollerPid, pollers.get(0).getInt(0).intValue());

      try (Connection notifierConn = getConnectionBuilder().connect();
           Statement notifierStmt = notifierConn.createStatement()) {
        notifierStmt.execute("NOTIFY " + channel + ", 'after_cancel'");
      }

      waitForNotification(listenerConn, channel, "after_cancel");
    }
  }

  private int getPollerPid(Statement stmt) throws Exception {
    Row row = getSingleRow(stmt,
        "SELECT pid FROM pg_stat_activity WHERE backend_type = 'notifications poller'");
    return row.getInt(0);
  }

  /**
   * Polls pg_stat_activity until the notifications poller appears with a PID
   * different from {@code oldPid}, indicating it has restarted.
   */
  private int waitForPollerRestart(Statement stmt, int oldPid) throws Exception {
    for (int attempt = 0; attempt < 60; attempt++) {
      try {
        List<Row> rows = getRowList(stmt,
            "SELECT pid FROM pg_stat_activity WHERE backend_type = 'notifications poller'");
        if (!rows.isEmpty()) {
          int pid = rows.get(0).getInt(0);
          if (pid != oldPid)
            return pid;
        }
      } catch (Exception e) {
        // Poller might not be visible yet during restart.
      }
      Thread.sleep(500);
    }
    fail("Notifications poller did not restart within 30 seconds");
    return -1;
  }

  /**
   * A postmaster restart keeps the notifications poller registered, since it restarts after a
   * crash, but loses the shared memory that tracks it. The poller from before the restart must
   * exit instead of running alongside the one the next LISTEN starts, where it would take that
   * LISTEN's session down when its own replication slot is dropped.
   *
   * Scenario:
   *   1. Session 1 listens, which starts the poller.
   *   2. The poller is killed with SIGKILL, so the postmaster restarts all backends.
   *   3. Session 2 listens on the same node, which starts a new poller.
   *   4. Exactly one poller runs, and session 2 receives a notification and stays connected.
   */
  @Test
  public void testStalePollerExitsAfterPostmasterRestart() throws Exception {
    final String channel = "stale_poller";

    try (Connection listener1 = getConnectionBuilder().withTServer(0).connect()) {
      int pollerPid;
      try (Statement stmt = listener1.createStatement()) {
        stmt.execute("LISTEN " + channel);
        pollerPid = getPollerPid(stmt);
      }

      // Unlike SIGTERM, a bg worker killed by a signal restarts all backends.
      ProcessUtil.signalProcess(pollerPid, "KILL");
      LOG.info("Sent SIGKILL to notifications poller (pid " + pollerPid + ")");
      TestUtils.waitFor(() -> {
        try (Statement stmt = listener1.createStatement()) {
          stmt.execute("SELECT 1");
          return false;
        } catch (SQLException e) {
          return true;
        }
      }, Timeouts.adjustTimeoutSecForBuildType(30_000));
    }

    try (Connection listener2 = connectWithRetry(0);
         Statement stmt2 = listener2.createStatement()) {
      // Leave time for the old poller to be relaunched.
      Thread.sleep(Timeouts.adjustTimeoutSecForBuildType(3000));
      stmt2.execute("LISTEN " + channel);
      Thread.sleep(Timeouts.adjustTimeoutSecForBuildType(3000));

      List<Row> pollers = getRowList(stmt2,
          "SELECT pid FROM pg_stat_activity WHERE backend_type = 'notifications poller'");
      assertEquals("Expected exactly one notifications poller, got " + pollers,
          1, pollers.size());

      try (Connection notifier = getConnectionBuilder().connect();
           Statement notifierStmt = notifier.createStatement()) {
        notifierStmt.execute("NOTIFY " + channel + ", '" + PAYLOAD + "'");
      }
      waitForNotification(listener2, channel, PAYLOAD);

      // Also fails if session 2 was terminated in the meantime.
      waitAndAssertNoNotifications(listener2, "No further notifications expected");
    }
  }

  /**
   * A first LISTEN that fails while its notifications poller initializes must not leave that
   * poller running, and the poller must not complete the start of the next LISTEN's poller.
   *
   * Scenario:
   *   1. Poller initialization is delayed on tserver 0.
   *   2. Session 1 listens, and is cancelled while it waits for its poller to initialize.
   *   3. Session 2 listens on the same node, which starts a new poller.
   *   4. Exactly one poller runs, and session 2 receives a notification once.
   */
  @Test
  public void testCancelledFirstListenLeavesOnePoller() throws Exception {
    final String channel = "cancelled_listen";
    final String listenQuery = "LISTEN " + channel;

    setPollerInitDelay(0, Timeouts.adjustTimeoutSecForBuildType(8000));
    try {
      try (Connection listener1 = getConnectionBuilder().withTServer(0).connect();
           Statement stmt = listener1.createStatement();
           Connection canceller = getConnectionBuilder().withTServer(0).connect()) {
        AtomicReference<SQLException> listenError = new AtomicReference<>();
        Thread listenThread = startListen(stmt, listenQuery, listenError);
        waitForPollerStartedAfter(canceller, listenQuery);
        cancelListen(canceller, listenQuery);
        listenThread.join(Timeouts.adjustTimeoutSecForBuildType(60_000));
        assertErrorContains(listenError.get(), "canceling statement due to user request");
      }

      assertListenNotifyWorksOnTServer0(channel);
    } finally {
      setPollerInitDelay(0, 0);
    }
  }

  /**
   * A LISTEN that joins while the first listener on its node starts the notifications poller must
   * fail if the first LISTEN fails before the poller comes up, rather than commit and never
   * receive notifications.
   *
   * Scenario:
   *   1. Poller initialization is delayed on tserver 0.
   *   2. Session 1 listens and waits for its poller; session 2 listens on the same node.
   *   3. Session 1 is cancelled. Both LISTENs fail.
   *   4. A new LISTEN on the node starts a poller and receives notifications.
   */
  @Test
  public void testListenJoiningCancelledFirstListenFails() throws Exception {
    setPollerInitDelay(0, Timeouts.adjustTimeoutSecForBuildType(8000));
    try {
      SQLException[] errors =
          listenWhileFirstListenFails("joined_cancelled", /* cancelFirst */ true);
      assertErrorContains(errors[0], "canceling statement due to user request");
      assertErrorContains(errors[1], "that was starting it did not complete.");
    } finally {
      setPollerInitDelay(0, 0);
    }
    assertListenNotifyWorksOnTServer0("joined_cancelled");
  }

  /**
   * Like testListenJoiningCancelledFirstListenFails, but the first LISTEN fails because its
   * poller fails to initialize (no virtual WAL can be created).
   */
  @Test
  public void testListenJoiningFailedPollerInitFails() throws Exception {
    setPollerInitDelay(0, Timeouts.adjustTimeoutSecForBuildType(8000));
    setVirtualWalLimit("0");
    try {
      SQLException[] errors =
          listenWhileFirstListenFails("joined_init_failed", /* cancelFirst */ false);
      assertErrorContains(errors[0], "failed to initialize");
      assertErrorContains(errors[1], "failed to initialize");
    } finally {
      setVirtualWalLimit("5");
      setPollerInitDelay(0, 0);
    }
    assertListenNotifyWorksOnTServer0("joined_init_failed");
  }

  /**
   * A LISTEN fails, rather than hangs, when its poller exits before it initializes.
   */
  @Test
  public void testListenFailsWhenPollerExitsBeforeInit() throws Exception {
    final String channel = "poller_exits_before_init";

    final String guc = "yb_test_notifs_poller_error_before_init";
    HostAndPort ts0 = getRpcHostPortForTServer(0);
    String originalPgConf = appendToPgConf(ts0, guc + "=true");
    try {
      waitForPostmasterSetting(0, guc, "on");
      try (Connection conn = getConnectionBuilder().withTServer(0).connect();
           Statement stmt = conn.createStatement()) {
        // Bounds the test if the LISTEN waits instead of failing.
        stmt.setQueryTimeout((int) Timeouts.adjustTimeoutSecForBuildType(60));
        stmt.execute("LISTEN " + channel);
        fail("LISTEN should have failed as its poller exits before it initializes");
      } catch (SQLException e) {
        assertErrorContains(e, "exited before it initialized");
      }
    } finally {
      setServerFlag(ts0, "ysql_pg_conf_csv", originalPgConf);
      waitForPostmasterSetting(0, guc, "off");
    }

    assertListenNotifyWorksOnTServer0(channel);
  }

  /**
   * On tserver 0, runs "LISTEN <prefix>_1", and once it has started a poller, "LISTEN <prefix>_2".
   * Then cancels the first LISTEN if cancelFirst is set (otherwise the test's setup must make it
   * fail), and returns the errors of both LISTENs.
   */
  private SQLException[] listenWhileFirstListenFails(String prefix, boolean cancelFirst)
      throws Exception {
    final String firstQuery = "LISTEN " + prefix + "_1";
    final String joinQuery = "LISTEN " + prefix + "_2";
    final long timeoutMs = Timeouts.adjustTimeoutSecForBuildType(60_000);
    AtomicReference<SQLException> firstError = new AtomicReference<>();
    AtomicReference<SQLException> joinError = new AtomicReference<>();

    try (Connection first = getConnectionBuilder().withTServer(0).connect();
         Statement firstStmt = first.createStatement();
         Connection joiner = getConnectionBuilder().withTServer(0).connect();
         Statement joinStmt = joiner.createStatement();
         Connection admin = getConnectionBuilder().withTServer(0).connect()) {
      Thread firstThread = startListen(firstStmt, firstQuery, firstError);
      waitForPollerStartedAfter(admin, firstQuery);

      Thread joinThread = startListen(joinStmt, joinQuery, joinError);
      // Wait until the joining LISTEN has registered as a listener and waits for the poller.
      // Failed before then, the first LISTEN would leave an empty listener list, and the joining
      // LISTEN would start its own poller instead of joining.
      waitForCondition(admin, "SELECT (EXISTS (SELECT 1 FROM pg_stat_activity"
          + " WHERE query = '" + joinQuery + "' AND wait_event = 'BgWorkerStartup'))::int");

      if (cancelFirst)
        cancelListen(admin, firstQuery);
      firstThread.join(timeoutMs);
      joinThread.join(timeoutMs);
    }
    return new SQLException[] {firstError.get(), joinError.get()};
  }

  private static Thread startListen(Statement stmt, String query,
                                    AtomicReference<SQLException> error) {
    Thread thread = new Thread(() -> {
      try {
        stmt.execute(query);
      } catch (SQLException e) {
        error.set(e);
      }
    });
    thread.start();
    return thread;
  }

  /**
   * Waits until a notifications poller has started after the given running LISTEN began. The
   * LISTEN has published the poller's handle by then, so cancelling it exercises poller cleanup.
   */
  private static void waitForPollerStartedAfter(Connection conn, String listenQuery)
      throws Exception {
    waitForCondition(conn,
        "SELECT (EXISTS (SELECT 1 FROM pg_stat_activity l, pg_stat_activity p"
            + " WHERE l.query = '" + listenQuery + "' AND l.state = 'active'"
            + " AND p.backend_type = 'notifications poller'"
            + " AND p.backend_start > l.query_start))::int");
  }

  /**
   * Cancels a running LISTEN. It waits for its poller at commit, where statement_timeout no longer
   * applies.
   */
  private static void cancelListen(Connection conn, String listenQuery) throws Exception {
    try (Statement stmt = conn.createStatement()) {
      stmt.execute("SELECT pg_cancel_backend(pid) FROM pg_stat_activity"
          + " WHERE query = '" + listenQuery + "' AND state = 'active'");
    }
  }

  private static void assertErrorContains(SQLException error, String expected) {
    assertTrue("Expected an error containing '" + expected + "'", error != null);
    LOG.info("Expected LISTEN failure: {}", error.getMessage());
    assertTrue("Error should contain '" + expected + "' but was: " + error.getMessage(),
        error.getMessage().contains(expected));
  }

  /**
   * A LISTEN on tserver 0 runs with exactly one poller, and receives a notification once.
   */
  private void assertListenNotifyWorksOnTServer0(String channel) throws Exception {
    try (Connection listener = getConnectionBuilder().withTServer(0).connect();
         Statement stmt = listener.createStatement()) {
      stmt.execute("LISTEN " + channel);

      // A poller stopped by an earlier, failed LISTEN may still be exiting: terminating a bg
      // worker only signals it. A poller that never exits fails this wait.
      waitForCondition(listener, "SELECT (count(*) = 1)::int FROM pg_stat_activity"
          + " WHERE backend_type = 'notifications poller'");

      try (Connection notifier = getConnectionBuilder().connect();
           Statement notifierStmt = notifier.createStatement()) {
        notifierStmt.execute("NOTIFY " + channel + ", '" + PAYLOAD + "'");
      }
      waitForNotification(listener, channel, PAYLOAD);
      waitAndAssertNoNotifications(listener, "Expected the notification only once");
    }
  }

  /**
   * A LISTEN that fails before it starts a notifications poller must not terminate other bg
   * workers. The poller handle in shared memory is zeroed once a poller stops, and a zeroed handle
   * names bg worker slot 0, which holds a static worker: the YSQL webserver.
   *
   * Scenario:
   *   1. A session on tserver 0 listens and unlistens, which starts and stops a poller.
   *   2. With the replication slot limit reached, a LISTEN on tserver 0 fails to create its slot.
   *   3. The YSQL webserver of tserver 0 is still up.
   */
  @Test
  public void testFailedListenKeepsYsqlWebserver() throws Exception {
    final String channel = "failed_listen";
    MiniYBDaemon ts0 = miniCluster.getTabletServers().get(getRpcHostPortForTServer(0));

    // The replication slot limit and the slot below stay in place.
    markClusterNeedsRecreation();

    try (Connection conn = getConnectionBuilder().withTServer(0).connect();
         Statement stmt = conn.createStatement()) {
      stmt.execute("LISTEN " + channel);
      stmt.execute("UNLISTEN " + channel);
    }

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("SELECT pg_create_logical_replication_slot('webserver_slot', 'pgoutput')");
    }
    setMaxReplicationSlots("1");

    try (Connection conn = getConnectionBuilder().withTServer(0).connect();
         Statement stmt = conn.createStatement()) {
      stmt.execute("LISTEN " + channel);
      fail("LISTEN should have failed due to replication slot limit");
    } catch (SQLException e) {
      LOG.info("Expected LISTEN failure: {}", e.getMessage());
      assertTrue("Error should mention replication slots",
          e.getMessage().contains("all replication slots are in use"));
    }

    // A terminated webserver exits as soon as it sees the signal.
    Thread.sleep(Timeouts.adjustTimeoutSecForBuildType(3000));
    TestUtils.waitForServer(ts0.getLocalhostIP(), ts0.getPgsqlWebPort(), 5000);
  }

  /**
   * Sets the notifications poller initialization delay on the given tserver, and waits until its
   * postmaster has loaded it: pollers started before then would not wait.
   */
  private void setPollerInitDelay(int tserverIndex, long delayMs) throws Exception {
    setServerFlag(getRpcHostPortForTServer(tserverIndex),
        "ysql_yb_test_notifs_poller_init_delay_ms", String.valueOf(delayMs));
    waitForPostmasterSetting(tserverIndex, "yb_test_notifs_poller_init_delay_ms",
        String.valueOf(delayMs));
  }

  /**
   * Waits until a new backend on the given tserver shows the given setting for a GUC, i.e. once
   * its postmaster has reloaded the config: pollers started before then use the old value.
   */
  private void waitForPostmasterSetting(int tserverIndex, String guc, String setting)
      throws Exception {
    TestUtils.waitFor(() -> {
      try (Connection conn = getConnectionBuilder().withTServer(tserverIndex).connect();
           Statement stmt = conn.createStatement()) {
        return getSingleRow(stmt, "SELECT setting FROM pg_settings"
            + " WHERE name = '" + guc + "'").getString(0).equals(setting);
      }
    }, Timeouts.adjustTimeoutSecForBuildType(30_000));
  }

  /**
   * Connects to the given tserver, retrying while its postmaster restarts.
   */
  private Connection connectWithRetry(int tserverIndex) throws Exception {
    long deadline = System.currentTimeMillis() + Timeouts.adjustTimeoutSecForBuildType(60_000);
    while (true) {
      try {
        return getConnectionBuilder().withTServer(tserverIndex).connect();
      } catch (SQLException e) {
        if (System.currentTimeMillis() > deadline)
          throw e;
        Thread.sleep(500);
      }
    }
  }

  /**
   * Verifies that a connection receives its own notifications (self-notify).
   */
  @Test
  public void testSelfNotify() throws Exception {
    try (Connection conn = getConnectionBuilder().connect()) {
      try (Statement stmt = conn.createStatement()) {
        stmt.execute("LISTEN " + CHANNEL);
        stmt.execute("NOTIFY " + CHANNEL + ", 'self_notify'");
      }
      waitForNotification(conn, CHANNEL, "self_notify");
    }
  }

  /**
   * Verifies that LISTEN and NOTIFY issued within the same transaction
   * result in the notification being delivered after COMMIT, regardless
   * of the order of LISTEN and NOTIFY within the transaction.
   */
  @Test
  public void testListenAndNotifyInSameTransaction() throws Exception {
    // Case 1: LISTEN before NOTIFY.
    try (Connection conn = getConnectionBuilder().connect()) {
      try (Statement stmt = conn.createStatement()) {
        stmt.execute("BEGIN");
        stmt.execute("LISTEN " + CHANNEL);
        stmt.execute("NOTIFY " + CHANNEL + ", 'listen_first'");
        stmt.execute("COMMIT");
      }
      waitForNotification(conn, CHANNEL, "listen_first");
    }

    // Case 2: NOTIFY before LISTEN.
    try (Connection conn = getConnectionBuilder().connect()) {
      try (Statement stmt = conn.createStatement()) {
        stmt.execute("BEGIN");
        stmt.execute("NOTIFY " + CHANNEL + ", 'notify_first'");
        stmt.execute("LISTEN " + CHANNEL);
        stmt.execute("COMMIT");
      }
      waitForNotification(conn, CHANNEL, "notify_first");
    }
  }

  /**
   * Verifies LISTEN behavior inside subtransactions:
   *   - LISTEN inside a committed subtransaction (RELEASE SAVEPOINT) takes effect
   *     and the connection receives notifications after COMMIT.
   *   - LISTEN inside a rolled-back subtransaction (ROLLBACK TO SAVEPOINT) is
   *     cancelled and the connection does NOT receive notifications after COMMIT.
   */
  @Test
  public void testListenInSubtransaction() throws Exception {
    // Case 1: LISTEN in a committed subtransaction -- should receive notifications.
    try (Connection listenerConn = getConnectionBuilder().connect();
         Connection notifierConn = getConnectionBuilder().connect()) {
      try (Statement stmt = listenerConn.createStatement()) {
        stmt.execute("BEGIN");
        stmt.execute("SAVEPOINT sp1");
        stmt.execute("LISTEN " + CHANNEL);
        stmt.execute("RELEASE SAVEPOINT sp1");
        stmt.execute("COMMIT");
      }
      try (Statement stmt = notifierConn.createStatement()) {
        stmt.execute("NOTIFY " + CHANNEL + ", 'subtxn_listen_commit'");
      }
      waitForNotification(listenerConn, CHANNEL, "subtxn_listen_commit");
    }

    // Case 2: LISTEN in a rolled-back subtransaction -- should NOT receive notifications.
    try (Connection listenerConn = getConnectionBuilder().connect();
         Connection notifierConn = getConnectionBuilder().connect()) {
      try (Statement stmt = listenerConn.createStatement()) {
        stmt.execute("BEGIN");
        stmt.execute("SAVEPOINT sp2");
        stmt.execute("LISTEN " + CHANNEL);
        stmt.execute("ROLLBACK TO SAVEPOINT sp2");
        stmt.execute("COMMIT");
      }
      try (Statement stmt = notifierConn.createStatement()) {
        stmt.execute("NOTIFY " + CHANNEL + ", 'subtxn_listen_abort'");
      }

      waitAndAssertNoNotifications(listenerConn,
          "Should not receive notifications when LISTEN was in rolled-back subtransaction");
    }
  }

  /**
   * Verifies NOTIFY behavior inside subtransactions:
   *   - A notification sent inside a committed subtransaction (RELEASE SAVEPOINT)
   *     is delivered to the listener.
   *   - A notification sent inside a rolled-back subtransaction (ROLLBACK TO SAVEPOINT)
   *     is NOT delivered to the listener.
   */
  @Test
  public void testNotifyInSubtransaction() throws Exception {
    try (Connection listenerConn = getConnectionBuilder().connect();
         Connection notifierConn = getConnectionBuilder().connect()) {
      try (Statement stmt = listenerConn.createStatement()) {
        stmt.execute("LISTEN " + CHANNEL);
      }

      // Subtransaction that commits: notification should be delivered.
      try (Statement stmt = notifierConn.createStatement()) {
        stmt.execute("BEGIN");
        stmt.execute("SAVEPOINT sp1");
        stmt.execute("NOTIFY " + CHANNEL + ", 'subtxn_commit'");
        stmt.execute("RELEASE SAVEPOINT sp1");
        stmt.execute("COMMIT");
      }
      waitForNotification(listenerConn, CHANNEL, "subtxn_commit");

      // Subtransaction that aborts: notification should NOT be delivered.
      // A sentinel notification is sent after the rollback to confirm the delivery path.
      try (Statement stmt = notifierConn.createStatement()) {
        stmt.execute("BEGIN");
        stmt.execute("SAVEPOINT sp2");
        stmt.execute("NOTIFY " + CHANNEL + ", 'subtxn_abort'");
        stmt.execute("ROLLBACK TO SAVEPOINT sp2");
        stmt.execute("NOTIFY " + CHANNEL + ", 'sentinel'");
        stmt.execute("COMMIT");
      }

      List<PGNotification> received =
          waitForNotification(listenerConn, CHANNEL, "sentinel");
      for (PGNotification n : received) {
        assertTrue("Should not receive notification from rolled-back subtransaction, got: "
            + n.getParameter(), !n.getParameter().equals("subtxn_abort"));
      }
    }
  }

  /**
   * A NOTIFY from a statement that reads a table, outside a transaction block, succeeds and is
   * delivered once with both query protocols.
   */
  @Test
  public void testNotifyAfterTableReadDeliveredOnce() throws Exception {
    try (Connection listenerConn = getConnectionBuilder().connect();
         Statement listenerStmt = listenerConn.createStatement()) {
      listenerStmt.execute("CREATE TABLE notify_src (id INT PRIMARY KEY)");
      listenerStmt.execute("INSERT INTO notify_src VALUES (1)");
      listenerStmt.execute("LISTEN " + CHANNEL);

      for (String queryMode : Arrays.asList("simple", "extended")) {
        try (Connection notifierConn =
                 getConnectionBuilder().withPreferQueryMode(queryMode).connect();
             Statement stmt = notifierConn.createStatement()) {
          stmt.execute("SELECT pg_notify('" + CHANNEL + "', '" + queryMode + "') FROM notify_src");
          stmt.execute("NOTIFY " + CHANNEL + ", '" + queryMode + "_sentinel'");
        }
        assertEquals(Arrays.asList(queryMode, queryMode + "_sentinel"),
            payloadsOf(waitForNotification(listenerConn, CHANNEL, queryMode + "_sentinel")));
      }
    }
  }

  /**
   * Runs notifier while another session holds the row RETRIED_UPDATE needs, releases it once the
   * UPDATE is blocked so the UPDATE is retried, and returns the payloads delivered up to a sentinel
   * sent afterwards on notifierStmt.
   */
  private List<String> payloadsAfterRetriedUpdate(Statement notifierStmt,
      ThrowingRunnable notifier) throws Exception {
    try (Connection listenerConn = getConnectionBuilder().connect();
         Statement listenerStmt = listenerConn.createStatement();
         Connection holderConn = getConnectionBuilder().connect();
         Statement holderStmt = holderConn.createStatement()) {
      listenerStmt.execute("CREATE TABLE notify_kv (k INT PRIMARY KEY, v INT)");
      listenerStmt.execute("INSERT INTO notify_kv VALUES (1, 0)");
      listenerStmt.execute("LISTEN " + CHANNEL);
      holderStmt.execute("BEGIN");
      holderStmt.execute("UPDATE notify_kv SET v = v + 1 WHERE k = 1");

      AtomicReference<Exception> error = new AtomicReference<>();
      Thread thread = new Thread(() -> {
        try {
          notifier.run();
        } catch (Exception e) {
          error.set(e);
        }
      });
      thread.start();
      TestUtils.waitFor(() -> getSingleRow(listenerStmt,
          "SELECT EXISTS (SELECT 1 FROM pg_locks"
              + " WHERE NOT granted AND relation = 'notify_kv'::regclass)").getBoolean(0),
          Timeouts.adjustTimeoutSecForBuildType(30_000));
      holderStmt.execute("COMMIT");
      thread.join(Timeouts.adjustTimeoutSecForBuildType(60_000));
      assertFalse("Notifier still blocked", thread.isAlive());
      assertTrue("Notifier failed: " + error.get(), error.get() == null);

      notifierStmt.execute("NOTIFY " + CHANNEL + ", 'sentinel'");
      return payloadsOf(waitForNotification(listenerConn, CHANNEL, "sentinel"));
    }
  }

  /**
   * A statement retried after a conflict delivers only its last attempt's notifications and keeps
   * the ones queued earlier in its transaction. REPEATABLE READ, because READ COMMITTED retry
   * rolls back internal subtransaction and passes even without the fix.
   */
  @Test
  public void testNotifyFromRetriedStatementDeliveredOnce() throws Exception {
    try (Connection notifierConn =
             getConnectionBuilder().withIsolationLevel(IsolationLevel.REPEATABLE_READ).connect();
         Statement notifierStmt = notifierConn.createStatement()) {
      List<String> payloads = payloadsAfterRetriedUpdate(notifierStmt, () -> {
        notifierStmt.addBatch("NOTIFY " + CHANNEL + ", 'kept'");
        notifierStmt.addBatch(RETRIED_UPDATE);
        notifierStmt.executeBatch();
      });
      assertEquals("Notifications: " + payloads, 3, payloads.size());
      assertTrue("Notifications: " + payloads, payloads.contains("kept"));
    }
  }

  /**
   * In READ COMMITTED with the simple query protocol, retry automatically drops the failed
   * attempt's notification. This checks that rollback to the mark preserves the previous
   * statement's notification until the retry starts.
   */
  @Test
  public void testNotifyFromRetriedStatementInReadCommittedBlock() throws Exception {
    restartClusterWithFlags(Collections.emptyMap(),
        Collections.singletonMap("yb_enable_read_committed_isolation", "true"));
    waitForNotificationsTableReady(connection, getConnectionBuilder());

    try (Connection notifierConn = getConnectionBuilder().withPreferQueryMode("simple").connect();
         Statement notifierStmt = notifierConn.createStatement()) {
      List<String> payloads = payloadsAfterRetriedUpdate(notifierStmt, () -> {
        notifierStmt.execute("BEGIN");
        notifierStmt.execute("NOTIFY " + CHANNEL + ", 'kept'");
        notifierStmt.execute(RETRIED_UPDATE);
        notifierStmt.execute("COMMIT");
      });
      assertEquals("Notifications: " + payloads, 3, payloads.size());
      assertTrue("Notifications: " + payloads, payloads.contains("kept"));
    }
  }

  /**
   * Sends a large number of notifications in a single transaction and verifies
   * that all are delivered in order to the listener.
   */
  @Test
  public void testLargeNumberOfNotifiesInTransaction() throws Exception {
    final int numNotifications = 500;

    try (Connection listenerConn = getConnectionBuilder().connect();
         Connection notifierConn = getConnectionBuilder().connect()) {
      try (Statement stmt = listenerConn.createStatement()) {
        stmt.execute("LISTEN " + CHANNEL);
      }

      try (Statement stmt = notifierConn.createStatement()) {
        stmt.execute("BEGIN");
        for (int i = 0; i < numNotifications; i++) {
          stmt.addBatch("NOTIFY " + CHANNEL + ", 'msg_" + i + "'");
        }
        stmt.executeBatch();
        stmt.execute("COMMIT");
      }

      List<PGNotification> allNotifs = waitForNotification(
          listenerConn, CHANNEL, "msg_" + (numNotifications - 1));
      assertEquals("Expected all notifications to be delivered",
          numNotifications, allNotifs.size());
      for (int i = 0; i < numNotifications; i++) {
        assertEquals(CHANNEL, allNotifs.get(i).getName());
        assertEquals("msg_" + i, allNotifs.get(i).getParameter());
      }
    }
  }

  /**
   * Splits pg_yb_notifications into two tablets. The table is created with one tablet, so splitting
   * needs data: insert dummy rows (db_oid 0, so no listener receives them), flush, split, and
   * delete the rows again.
   */
  private void splitNotificationsTable() throws Exception {
    final String table = "pg_yb_notifications";
    try (Connection ybSystemConn = getConnectionBuilder().withDatabase("yb_system").connect();
         Statement stmt = ybSystemConn.createStatement()) {
      stmt.execute("INSERT INTO " + table
          + " (notif_uuid, sender_node_uuid, sender_pid, db_oid, is_listen, data)"
          + " SELECT gen_random_uuid(), gen_random_uuid(), 0, 0, false, '\\x00'"
          + " FROM generate_series(1, 1000)");

      runYbAdmin("flush_table", "ysql.yb_system", table);
      List<String> tablets = getTabletsForYsqlTable("yb_system", table);
      assertEquals(1, tablets.size());
      miniCluster.getClient().splitTablet(tablets.get(0));
      TestUtils.waitFor(() -> getTabletsForYsqlTable("yb_system", table).size() == 2,
          Timeouts.adjustTimeoutSecForBuildType(60 * 1000));

      stmt.execute("DELETE FROM " + table + " WHERE db_oid = 0");
    }
  }

  private static String notifySeriesSql(String prefix, int count) {
    return "SELECT pg_notify('" + CHANNEL + "', '" + prefix + "' || lpad(g::text, 5, '0'))"
        + " FROM generate_series(0, " + (count - 1) + ") g";
  }

  /** Waits for the last of count notifications with the given prefix and checks their order. */
  private static void assertNotificationsInOrder(
      Connection listenerConn, String prefix, int count) throws Exception {
    List<String> payloads = new ArrayList<>();
    for (PGNotification n : waitForNotification(
        listenerConn, CHANNEL, String.format("%s%05d", prefix, count - 1))) {
      if (n.getParameter().startsWith(prefix)) {
        payloads.add(n.getParameter());
      }
    }
    List<String> expected = new ArrayList<>();
    for (int i = 0; i < count; i++) {
      expected.add(String.format("%s%05d", prefix, i));
    }
    assertEquals(expected, payloads);
  }

  /**
   * The virtual WAL streams transactions that commit at the same hybrid time as one transaction.
   * Each transaction's notifications must still be delivered together and in send order (#38398).
   * Such commit times collide only across tservers' clocks, so the test makes the virtual WAL
   * treat commits within one window as simultaneous.
   *
   * A tablet streams transactions with equal commit times in DocDB transaction id order, so the
   * test commits in that order too; the virtual WAL rejects rows that arrive out of it.
   */
  @Test
  public void testNotifyOrderOfTransactionsWithSameCommitTime() throws Exception {
    final int n = 50;
    final long windowMs = 5000;
    setVirtualWalCommitTimeRoundUp(windowMs * 1000);

    try (Connection listenerConn = getConnectionBuilder().connect();
         Connection connA = getConnectionBuilder().connect();
         Connection connB = getConnectionBuilder().connect();
         Statement stmtA = connA.createStatement();
         Statement stmtB = connB.createStatement()) {
      try (Statement stmt = listenerConn.createStatement()) {
        stmt.execute("LISTEN " + CHANNEL);
      }

      // The notification rows are written at commit; the INSERT starts the DocDB transaction
      // earlier so that its id can be read.
      stmtA.execute("CREATE TABLE same_commit_time_t (v int)");
      String txnIdSql = "SELECT yb_get_current_transaction()::text";
      stmtA.execute("BEGIN");
      stmtA.execute("INSERT INTO same_commit_time_t VALUES (1)");
      stmtA.execute(notifySeriesSql("a_", n));
      String txnA = getSingleRow(stmtA, txnIdSql).getString(0);
      stmtB.execute("BEGIN");
      stmtB.execute("INSERT INTO same_commit_time_t VALUES (2)");
      stmtB.execute(notifySeriesSql("b_", n));
      String txnB = getSingleRow(stmtB, txnIdSql).getString(0);
      boolean aFirst = txnA.compareTo(txnB) < 0;

      // Commit both early in a window so that they don't straddle its end.
      Thread.sleep(windowMs - System.currentTimeMillis() % windowMs + windowMs / 10);
      (aFirst ? stmtA : stmtB).execute("COMMIT");
      (aFirst ? stmtB : stmtA).execute("COMMIT");

      List<String> payloads = new ArrayList<>();
      PGConnection pgConn = listenerConn.unwrap(PGConnection.class);
      try (Statement stmt = listenerConn.createStatement()) {
        long deadline = System.currentTimeMillis() + 60_000;
        while (payloads.size() < 2 * n && System.currentTimeMillis() < deadline) {
          stmt.execute("SELECT 1");
          PGNotification[] notifs = pgConn.getNotifications();
          if (notifs != null) {
            for (PGNotification notif : notifs) {
              payloads.add(notif.getParameter());
            }
          }
          Thread.sleep(200);
        }
      }

      List<String> expectedA = new ArrayList<>();
      List<String> expectedB = new ArrayList<>();
      for (int i = 0; i < n; i++) {
        expectedA.add(String.format("a_%05d", i));
        expectedB.add(String.format("b_%05d", i));
      }
      List<String> expected = new ArrayList<>(aFirst ? expectedA : expectedB);
      expected.addAll(aFirst ? expectedB : expectedA);
      assertEquals(expected, payloads);
    } finally {
      // The virtual WAL can ship a window before the clock reaches its end, moving its safe time
      // there. Keep rounding until the end of every window committed into, so that no later commit
      // falls below that safe time and gets dropped.
      Thread.sleep(windowMs - System.currentTimeMillis() % windowMs + windowMs / 10);
      setVirtualWalCommitTimeRoundUp(0);
    }
  }

  private void setVirtualWalCommitTimeRoundUp(long usec) throws Exception {
    for (HostAndPort tserver : miniCluster.getTabletServers().keySet()) {
      setServerFlag(tserver, "TEST_cdcsdk_vwal_round_up_commit_time_usec", String.valueOf(usec));
    }
  }

  /**
   * A transaction's notifications must be delivered in the order they were sent even when their
   * rows land on different tablets of pg_yb_notifications (#35444).
   */
  @Test
  public void testNotifyOrderAfterNotificationsTableSplit() throws Exception {
    final int n = 200;
    splitNotificationsTable();

    try (Connection listenerConn = getConnectionBuilder().connect();
         Connection notifierConn = getConnectionBuilder().connect()) {
      try (Statement stmt = listenerConn.createStatement()) {
        stmt.execute("LISTEN " + CHANNEL);
      }

      try (Statement stmt = notifierConn.createStatement()) {
        // One statement in a transaction block.
        stmt.execute("BEGIN");
        stmt.execute(notifySeriesSql("stmt_", n));
        stmt.execute("COMMIT");
        assertNotificationsInOrder(listenerConn, "stmt_", n);

        // Separate NOTIFY statements in a transaction block.
        stmt.execute("BEGIN");
        for (int i = 0; i < n; i++) {
          stmt.execute(String.format("NOTIFY %s, 'multi_%05d'", CHANNEL, i));
        }
        stmt.execute("COMMIT");
        assertNotificationsInOrder(listenerConn, "multi_", n);

        // One autocommit statement. Its notifications are written in one transaction too (#37444).
        stmt.execute(notifySeriesSql("auto_", n));
        assertNotificationsInOrder(listenerConn, "auto_", n);
      }
    }
  }

  /**
   * Verifies that a committed notification is still delivered to an active
   * listener even after the notifier's backend is killed with SIGKILL.
   */
  @Test
  public void testNotifyCommitAndNotifierCrash() throws Exception {
    try (Connection listenerConn = getConnectionBuilder().connect()) {
      try (Statement stmt = listenerConn.createStatement()) {
        stmt.execute("LISTEN " + CHANNEL);
      }

      Connection notifierConn = getConnectionBuilder().connect();
      int notifierPid = getPgBackendPid(notifierConn);
      try (Statement stmt = notifierConn.createStatement()) {
        stmt.execute("NOTIFY " + CHANNEL + ", 'survive_crash'");
      }
      ProcessUtil.signalProcess(notifierPid, "KILL");
      LOG.info("Crashed notifier backend PID: {}", notifierPid);

      waitForNotification(listenerConn, CHANNEL, "survive_crash");
    }
  }

  /**
   * Backs up the source database, sends notifications on it, restores to a new database,
   * then verifies that LISTEN/NOTIFY works on the restored database with no spurious
   * notifications from the source.
   */
  @Test
  public void testListenNotifyAfterBackupRestore() throws Exception {
    YBBackupUtil.setTSAddresses(miniCluster.getTabletServers());
    YBBackupUtil.setMasterAddresses(masterAddresses);
    YBBackupUtil.setPostgresContactPoint(miniCluster.getPostgresContactPoints().get(0));
    YBBackupUtil.maybeStartYbControllers(miniCluster);

    final String restoredDb = "restored_db";

    try (Statement stmt = connection.createStatement()) {
      stmt.execute("CREATE TABLE t (id INT PRIMARY KEY, val TEXT)");
      stmt.execute("INSERT INTO t VALUES (1, 'hello'), (2, 'world')");
    }

    // Send notifications on the source database before backup.
    try (Connection notifierConn = getConnectionBuilder().connect();
         Statement stmt = notifierConn.createStatement()) {
      stmt.execute("NOTIFY " + CHANNEL + ", 'before_backup'");
    }

    String backupDir = YBBackupUtil.getTempBackupDir();
    String output = YBBackupUtil.runYbBackupCreate("--backup_location", backupDir,
        "--keyspace", "ysql.yugabyte");
    if (!TestUtils.useYbController()) {
      backupDir = new JSONObject(output).getString("snapshot_url");
    }

    // Send more notifications after backup.
    try (Connection notifierConn = getConnectionBuilder().connect();
         Statement stmt = notifierConn.createStatement()) {
      stmt.execute("NOTIFY " + CHANNEL + ", 'after_backup'");
    }

    YBBackupUtil.runYbBackupRestore(backupDir, "--keyspace", "ysql." + restoredDb);

    // Verify data was restored.
    try (Connection restoredConn = getConnectionBuilder().withDatabase(restoredDb).connect();
         Statement stmt = restoredConn.createStatement()) {
      assertQuery(stmt, "SELECT * FROM t ORDER BY id",
          new Row(1, "hello"), new Row(2, "world"));
    }

    // LISTEN on the restored database -- no stale notifications should arrive.
    try (Connection listenerConn = getConnectionBuilder().withDatabase(restoredDb).connect()) {
      try (Statement stmt = listenerConn.createStatement()) {
        stmt.execute("LISTEN " + CHANNEL);
      }

      waitAndAssertNoNotifications(listenerConn,
          "Expected no spurious notifications after restore");

      // Send a new NOTIFY on the restored database and verify delivery.
      try (Connection notifierConn = getConnectionBuilder().withDatabase(restoredDb).connect();
           Statement stmt = notifierConn.createStatement()) {
        stmt.execute("NOTIFY " + CHANNEL + ", 'after_restore'");
      }

      waitForNotification(listenerConn, CHANNEL, "after_restore");
    }

    try (Statement stmt = connection.createStatement()) {
      if (isTestRunningWithConnectionManager())
        waitForStatsToGetUpdated();
      stmt.execute("DROP DATABASE " + restoredDb);
    }
  }

  /**
   * Tests LISTEN/NOTIFY isolation between a source database and its clone.
   * Verifies:
   *   - Fresh LISTEN/NOTIFY works on the cloned database.
   *   - Notifications sent on the clone are NOT received by source listeners.
   *   - Notifications sent on the source are NOT received by clone listeners.
   */
  @Test
  public void testListenNotifyWithDbClone() throws Exception {
    YBClient client = miniCluster.getClient();

    for (HostAndPort master : miniCluster.getMasters().keySet()) {
      client.setFlag(master, "enable_db_clone", "true");
    }

    // A snapshot schedule is required for cloning.
    client.createSnapshotSchedule(
        CommonTypes.YQLDatabase.YQL_DATABASE_PGSQL, "yugabyte",
        /* retentionInSecs */ 600, /* timeIntervalInSecs */ 10);

    // Wait for at least one snapshot to reach COMPLETE state.
    TestUtils.waitFor(() -> {
      ListSnapshotSchedulesResponse resp = client.listSnapshotSchedules(null);
      for (SnapshotScheduleInfo info : resp.getSnapshotScheduleInfoList()) {
        for (SnapshotInfo snap : info.getSnapshotInfoList()) {
          if (snap.getState()
              == CatalogEntityInfo.SysSnapshotEntryPB.State.COMPLETE) {
            return true;
          }
        }
      }
      return false;
    }, 60000);

    // The snapshot's timestamp is assigned as MaxGlobalNow, which can be ahead
    // of the physical clock. The clone's restore timestamp uses the physical
    // clock, so wait for it to exceed the snapshot's timestamp.
    Thread.sleep(2000);

    final String cloneDb = "clone_db";
    // A master leader election aborts the clone DDL, and the query layer cannot retry CREATE
    // DATABASE, so retry the whole statement here.
    for (int attempt = 0; attempt < 3; ++attempt) {
      try (Statement stmt = connection.createStatement()) {
        if (attempt > 0) {
          stmt.execute("DROP DATABASE IF EXISTS " + cloneDb);
        }
        stmt.execute("CREATE DATABASE " + cloneDb + " TEMPLATE yugabyte");
        break;
      } catch (SQLException e) {
        if (attempt == 2 || !e.getMessage().contains("expired or aborted")) {
          throw e;
        }
        LOG.info("Retrying the clone after a DDL abort: {}", e.getMessage());
        Thread.sleep(1000);
      }
    }

    // Set up listeners on both source and clone databases.
    try (Connection sourceListener = getConnectionBuilder().connect();
         Connection cloneListener = getConnectionBuilder().withDatabase(cloneDb).connect()) {
      try (Statement stmt = sourceListener.createStatement()) {
        stmt.execute("LISTEN " + CHANNEL);
      }
      try (Statement stmt = cloneListener.createStatement()) {
        stmt.execute("LISTEN " + CHANNEL);
      }

      // NOTIFY on clone: clone listener should receive, source should NOT.
      try (Connection cloneNotifier = getConnectionBuilder().withDatabase(cloneDb).connect();
           Statement stmt = cloneNotifier.createStatement()) {
        stmt.execute("NOTIFY " + CHANNEL + ", 'from_clone'");
      }
      waitForNotification(cloneListener, CHANNEL, "from_clone");

      // Use a sentinel to verify the source listener didn't get the clone's notification.
      try (Connection sourceNotifier = getConnectionBuilder().connect();
           Statement stmt = sourceNotifier.createStatement()) {
        stmt.execute("NOTIFY " + CHANNEL + ", 'source_sentinel'");
      }
      List<PGNotification> sourceNotifs =
          waitForNotification(sourceListener, CHANNEL, "source_sentinel");
      for (PGNotification n : sourceNotifs) {
        assertTrue("Source should not receive notifications from clone, got: "
            + n.getParameter(), !n.getParameter().equals("from_clone"));
      }

      // NOTIFY on source: source listener should receive, clone should NOT.
      try (Connection sourceNotifier = getConnectionBuilder().connect();
           Statement stmt = sourceNotifier.createStatement()) {
        stmt.execute("NOTIFY " + CHANNEL + ", 'from_source'");
      }
      waitForNotification(sourceListener, CHANNEL, "from_source");

      // Use a sentinel to verify the clone listener didn't get the source's notification.
      try (Connection cloneNotifier = getConnectionBuilder().withDatabase(cloneDb).connect();
           Statement stmt = cloneNotifier.createStatement()) {
        stmt.execute("NOTIFY " + CHANNEL + ", 'clone_sentinel'");
      }
      List<PGNotification> cloneNotifs =
          waitForNotification(cloneListener, CHANNEL, "clone_sentinel");
      for (PGNotification n : cloneNotifs) {
        assertTrue("Clone should not receive notifications from source, got: "
            + n.getParameter(), !n.getParameter().equals("from_source"));
      }
    }

    try (Statement stmt = connection.createStatement()) {
      if (isTestRunningWithConnectionManager())
        waitForStatsToGetUpdated();
      stmt.execute("DROP DATABASE " + cloneDb);
    }
  }

  /**
   * Tests LISTEN/NOTIFY with a read replica node:
   *   1. Both LISTEN and NOTIFY on the read replica node.
   *   2. LISTEN on read replica, NOTIFY on primary.
   *   3. LISTEN on primary, NOTIFY on read replica.
   */
  @Test
  public void testListenNotifyWithReadReplica() throws Exception {
    final String RR_UUID = "readcluster";
    final String CLOUD = "cloud1";
    final String REGION = "datacenter1";
    final String ZONE = "rack1";

    YBClient client = miniCluster.getClient();

    // Start a read replica tserver with LISTEN/NOTIFY enabled.
    Map<String, String> rrFlags = new HashMap<>(getTServerFlags());
    rrFlags.put("placement_cloud", CLOUD);
    rrFlags.put("placement_region", REGION);
    rrFlags.put("placement_zone", ZONE);
    rrFlags.put("placement_uuid", RR_UUID);
    int rrIndex = miniCluster.getNumTServers();
    miniCluster.startTServer(rrFlags);
    miniCluster.waitForTabletServers(rrIndex + 1);

    // Configure cluster: live placement (default UUID) + read replica placement.
    CloudInfoPB cloudInfo = CloudInfoPB.newBuilder()
        .setPlacementCloud(CLOUD)
        .setPlacementRegion(REGION)
        .setPlacementZone(ZONE)
        .build();
    CommonNet.PlacementBlockPB placementBlock = CommonNet.PlacementBlockPB.newBuilder()
        .setCloudInfo(cloudInfo)
        .setMinNumReplicas(1)
        .build();

    CommonNet.PlacementInfoPB livePlacement = CommonNet.PlacementInfoPB.newBuilder()
        .addPlacementBlocks(placementBlock)
        .setNumReplicas(3)
        .setPlacementUuid(ByteString.copyFromUtf8(""))
        .build();
    CommonNet.PlacementInfoPB rrPlacement = CommonNet.PlacementInfoPB.newBuilder()
        .addPlacementBlocks(placementBlock)
        .setNumReplicas(1)
        .setPlacementUuid(ByteString.copyFromUtf8(RR_UUID))
        .build();

    new ModifyClusterConfigLiveReplicas(client, livePlacement).doCall();
    new ModifyClusterConfigReadReplicas(client, Arrays.asList(rrPlacement)).doCall();

    final int LB_WAIT_TIME_MS = 120 * 1000;
    assertTrue("Load balancer did not become active",
        client.waitForLoadBalancerActive(LB_WAIT_TIME_MS));
    assertTrue("Load balancer did not become idle",
        client.waitForLoadBalancerIdle(LB_WAIT_TIME_MS));

    // Verify the RR tserver is actually a read replica.
    try (Connection rrConn = getConnectionBuilder().withTServer(rrIndex).connect();
         Statement stmt = rrConn.createStatement()) {
      String rrHost = miniCluster.getPostgresContactPoints().get(rrIndex).getHostName();
      getSingleRow(stmt,
          "SELECT 1 FROM yb_servers() WHERE host = '" + rrHost
          + "' AND node_type = 'read_replica'");
    }

    // Case 1: LISTEN and NOTIFY both on the read replica node.
    LOG.info("Case 1: LISTEN and NOTIFY both on read replica");
    try (Connection rrListener = getConnectionBuilder().withTServer(rrIndex).connect();
         Connection rrNotifier = getConnectionBuilder().withTServer(rrIndex).connect()) {
      try (Statement stmt = rrListener.createStatement()) {
        stmt.execute("LISTEN " + CHANNEL);
      }
      try (Statement stmt = rrNotifier.createStatement()) {
        stmt.execute("NOTIFY " + CHANNEL + ", 'rr_to_rr'");
      }
      waitForNotification(rrListener, CHANNEL, "rr_to_rr");
    }

    // Case 2: LISTEN on read replica, NOTIFY on primary.
    LOG.info("Case 2: LISTEN on read replica, NOTIFY on primary");
    try (Connection rrListener = getConnectionBuilder().withTServer(rrIndex).connect();
         Connection primaryNotifier = getConnectionBuilder().withTServer(0).connect()) {
      try (Statement stmt = rrListener.createStatement()) {
        stmt.execute("LISTEN " + CHANNEL);
      }
      try (Statement stmt = primaryNotifier.createStatement()) {
        stmt.execute("NOTIFY " + CHANNEL + ", 'primary_to_rr'");
      }
      waitForNotification(rrListener, CHANNEL, "primary_to_rr");
    }

    // Case 3: LISTEN on primary, NOTIFY on read replica.
    LOG.info("Case 3: LISTEN on primary, NOTIFY on read replica");
    try (Connection primaryListener = getConnectionBuilder().withTServer(0).connect();
         Connection rrNotifier = getConnectionBuilder().withTServer(rrIndex).connect()) {
      try (Statement stmt = primaryListener.createStatement()) {
        stmt.execute("LISTEN " + CHANNEL);
      }
      try (Statement stmt = rrNotifier.createStatement()) {
        stmt.execute("NOTIFY " + CHANNEL + ", 'rr_to_primary'");
      }
      waitForNotification(primaryListener, CHANNEL, "rr_to_primary");
    }
  }

  /**
   * Verifies that LISTEN succeeds, and that a NOTIFY sent from another
   * connection is delivered to the listener.
   */
  private void verifyListenNotifyWorks() throws Exception {
    try (Connection listenerConn = getConnectionBuilder().connect();
         Connection notifierConn = getConnectionBuilder().connect()) {
      try (Statement stmt = listenerConn.createStatement()) {
        stmt.execute("LISTEN " + CHANNEL);
      }

      try (Statement stmt = notifierConn.createStatement()) {
        stmt.execute("NOTIFY " + CHANNEL + ", '" + PAYLOAD + "'");
      }

      waitForNotification(listenerConn, CHANNEL, PAYLOAD);
    }
  }

  private void assertExecuteFails(Statement stmt, String sql, String expectedMessage)
      throws Exception {
    try {
      stmt.execute(sql);
      fail("Expected failure for: " + sql);
    } catch (SQLException e) {
      assertTrue("Error for '" + sql + "' should contain '" + expectedMessage + "' but was: "
          + e.getMessage(),
          e.getMessage().contains(expectedMessage));
    }
  }

  /**
   * Verifies that changing the empty-poll sleep duration at runtime
   * actually affects notification delivery latency.
   */
  @Test
  public void testNotificationPollSleepDuration() throws Exception {
    final String channel = "c";

    try {
      try (Connection listener = getConnectionBuilder().withTServer(0).connect();
           Statement listenerStmt = listener.createStatement()) {
        listenerStmt.execute("LISTEN " + channel);

        assertOneRow(listenerStmt, "SHOW yb_notifications_poll_sleep_duration_empty_ms", "100ms");
        setNotificationsPollSleepDurationEmpty("30000");
        Thread.sleep(5000);

        try (Connection notifier = getConnectionBuilder().connect();
             Statement notifierStmt = notifier.createStatement()) {
          notifierStmt.execute("NOTIFY " + channel + ", 'slow'");
        }

        waitAndAssertNoNotifications(listener,
            "Notification should not arrive within 5s with 30s poll interval");
      }

      try (Connection listener = getConnectionBuilder().connect();
           Statement listenerStmt = listener.createStatement()) {
        listenerStmt.execute("LISTEN " + channel);

        assertOneRow(listenerStmt, "SHOW yb_notifications_poll_sleep_duration_empty_ms", "30s");
        setNotificationsPollSleepDurationEmpty("100");
        Thread.sleep(5000);

        try (Connection notifier = getConnectionBuilder().connect();
             Statement notifierStmt = notifier.createStatement()) {
          notifierStmt.execute("NOTIFY " + channel + ", 'restored'");
        }
        waitForNotification(listener, channel, "restored");
      }
    } finally {
      setNotificationsPollSleepDurationEmpty("100");
    }
  }

  /**
   * When the notifications poller crashes after writing notifications to the queue but before
   * persisting the CDC ack, virtual WAL replays the same transaction when the poller process
   * restarts. Test that duplicate queue entries do not produce duplicate NOTIFY deliveries
   * (txn-begin markers suppress duplicates on read).
   */
  @Test
  public void testListenNotifyNoDuplicateAfterPollerCrashBeforeAck() throws Exception {
    final String channel = "chan";
    final String payload = "payload";

    try {
      setFatalAfterNotifsQueueWriteFlag(true);
      Thread.sleep(2000);

      try (Connection listenerConn = getConnectionBuilder().withTServer(0).connect();
           Connection notifierConn = getConnectionBuilder().withTServer(0).connect()) {

        try (Statement listenerStmt = listenerConn.createStatement()) {
          listenerStmt.execute("LISTEN " + channel);
        }

        try (Statement notifierStmt = notifierConn.createStatement()) {
          notifierStmt.execute("NOTIFY " + channel + ", '" + payload + "'");
        }

        List<PGNotification> received = waitForNotification(listenerConn, channel, payload);
        assertEquals(
            "Expected exactly one NOTIFY for duplicate txn-begin replay suppression",
            1,
            received.size());

        waitAndAssertNoNotifications(listenerConn,
            "Old notifications should not be re-delivered after poller restart");
      }
    } finally {
      setFatalAfterNotifsQueueWriteFlag(false);
    }

    verifyListenNotifyWorks();
  }

  /**
   * A replayed transaction is written at the queue head, not where the first write was, so the
   * filler entries that pad out a page fall at different positions. Duplicate detection must not
   * count them: here the first write fits on its page and a replay must cross a page, so a count
   * that included the replay's filler would deliver the notification twice.
   *
   * Queue layout with 1-char channels (see asyncQueueAddEntries): an entry takes
   * INTALIGN(19 + payload length) bytes on an 8192-byte page, and a txn-begin marker 32.
   */
  @Test
  public void testNoDuplicateWhenReplayCrossesPage() throws Exception {
    final String channel = "t";
    final String padChannel = "p";
    // 8020-byte entries. Three such transactions leave the head at offset 8020 of a page from
    // any starting position, since an entry this big never shares a page with an earlier one
    // unless it starts within 140 bytes of the page start.
    final String maxPayload = Strings.repeat("x", 7999);
    // A 220-byte entry does not fit after the next marker at 8020, so it starts a new page and
    // leaves the head at offset 220.
    final String alignPayload = Strings.repeat("a", 201);
    // A 4000-byte entry: the first write of BEGIN + n1 spans [220, 4252) and fits; the replay's
    // BEGIN lands at 4252, so n1 must cross to the next page behind a filler.
    final String payload = Strings.repeat("n", 3981);

    try (Connection listenerConn = getConnectionBuilder().withTServer(0).connect();
         Statement listenerStmt = listenerConn.createStatement();
         Connection notifierConn = getConnectionBuilder().withTServer(0).connect();
         Statement notifierStmt = notifierConn.createStatement()) {
      listenerStmt.execute("LISTEN " + channel);
      listenerStmt.execute("LISTEN " + padChannel);

      for (int i = 0; i < 3; i++) {
        notifierStmt.execute("NOTIFY " + padChannel + ", '" + maxPayload + "'");
      }
      notifierStmt.execute("NOTIFY " + padChannel + ", '" + alignPayload + "'");
      waitForNotification(listenerConn, padChannel, alignPayload);
      listenerStmt.execute("UNLISTEN " + padChannel);
      int pollerPid = getPollerPid(listenerStmt);

      List<PGNotification> received = new ArrayList<>();
      try {
        setFatalAfterNotifsQueueWriteFlag(true);
        Thread.sleep(Timeouts.adjustTimeoutSecForBuildType(2000));

        notifierStmt.execute("NOTIFY " + channel + ", '" + payload + "'");

        // The poller now dies after each write, before the CDC ack. Once two pollers after the
        // original have run, the first of them has written a replay. Each restarted poller may
        // wait out pg_client_session_expiration_ms (1 min) for the dead one's slot lock.
        Set<Integer> newPollerPids = new HashSet<>();
        PGConnection pgConn = listenerConn.unwrap(PGConnection.class);
        long deadline =
            System.currentTimeMillis() + Timeouts.adjustTimeoutSecForBuildType(180_000);
        while (newPollerPids.size() < 2 && System.currentTimeMillis() < deadline) {
          List<Row> rows = getRowList(listenerStmt,
              "SELECT pid FROM pg_stat_activity WHERE backend_type = 'notifications poller'");
          if (!rows.isEmpty() && rows.get(0).getInt(0) != pollerPid) {
            newPollerPids.add(rows.get(0).getInt(0));
          }
          PGNotification[] notifications = pgConn.getNotifications();
          if (notifications != null) {
            received.addAll(Arrays.asList(notifications));
          }
          Thread.sleep(100);
        }
        assertEquals("Poller restarts observed", 2, newPollerPids.size());
      } finally {
        setFatalAfterNotifsQueueWriteFlag(false);
      }

      Thread.sleep(5000);
      listenerStmt.execute("SELECT 1");
      PGNotification[] notifications =
          listenerConn.unwrap(PGConnection.class).getNotifications();
      if (notifications != null) {
        received.addAll(Arrays.asList(notifications));
      }
      assertEquals("Deliveries of the replayed notification", 1, received.size());
      assertEquals(payload, received.get(0).getParameter());
    }

    verifyListenNotifyWorks();
  }

  /**
   * When the node's only listener UNLISTENs, the poller and its replication slot are dropped, and
   * the next LISTEN creates a new slot whose virtual WAL numbers transactions from the start again.
   * The re-listening backend must not mistake the first transaction on the new slot for a replay
   * of the last transaction it saw on the old slot (same xid) and skip its notifications.
   */
  @Test
  public void testNotifyAfterSoloListenerRelistens() throws Exception {
    final String channel = "relisten";

    try (Connection listenerConn = getConnectionBuilder().withTServer(0).connect();
         Statement listenerStmt = listenerConn.createStatement();
         Connection notifierConn = getConnectionBuilder().withTServer(0).connect();
         Statement notifierStmt = notifierConn.createStatement()) {
      listenerStmt.execute("LISTEN " + channel);
      notifyInTransaction(notifierStmt, channel, "n1a", "n1b");
      assertEquals(Arrays.asList("n1a", "n1b"),
          payloadsOf(waitForNotification(listenerConn, channel, "n1b")));

      listenerStmt.execute("UNLISTEN " + channel);
      waitForPollerAndSlotCleanup(listenerConn);

      // Same backend, so it still remembers the last transaction it saw before UNLISTEN.
      listenerStmt.execute("LISTEN " + channel);
      notifyInTransaction(notifierStmt, channel, "n2a", "n2b");
      // An autocommit NOTIFY after the transaction marks the end of what must be delivered.
      notifierStmt.execute("NOTIFY " + channel + ", 'n3'");
      assertEquals("Notifications delivered after re-LISTEN",
          Arrays.asList("n2a", "n2b", "n3"),
          payloadsOf(waitForNotification(listenerConn, channel, "n3")));
    }
  }

  /**
   * Like testNotifyAfterSoloListenerRelistens, but another backend becomes the node's first
   * listener and recreates the slot, so the re-listening backend registers as a non-first
   * listener and must still reset its stale duplicate-detection state.
   */
  @Test
  public void testNotifyAfterRelistenOnSlotRecreatedByAnotherListener() throws Exception {
    final String channel = "relisten_other";

    try (Connection aConn = getConnectionBuilder().withTServer(0).connect();
         Statement aStmt = aConn.createStatement();
         Connection bConn = getConnectionBuilder().withTServer(0).connect();
         Statement bStmt = bConn.createStatement();
         Connection notifierConn = getConnectionBuilder().withTServer(0).connect();
         Statement notifierStmt = notifierConn.createStatement()) {
      aStmt.execute("LISTEN " + channel);
      notifyInTransaction(notifierStmt, channel, "n1a", "n1b");
      assertEquals(Arrays.asList("n1a", "n1b"),
          payloadsOf(waitForNotification(aConn, channel, "n1b")));

      aStmt.execute("UNLISTEN " + channel);
      waitForPollerAndSlotCleanup(aConn);

      // B is now the node's first listener and recreates the slot; A joins it.
      bStmt.execute("LISTEN " + channel);
      aStmt.execute("LISTEN " + channel);
      notifyInTransaction(notifierStmt, channel, "n2a", "n2b");
      notifierStmt.execute("NOTIFY " + channel + ", 'n3'");
      List<String> expected = Arrays.asList("n2a", "n2b", "n3");
      assertEquals("Re-listening backend", expected,
          payloadsOf(waitForNotification(aConn, channel, "n3")));
      assertEquals("Backend that recreated the slot", expected,
          payloadsOf(waitForNotification(bConn, channel, "n3")));
    }
  }

  /**
   * A backend that re-LISTENs while another backend keeps the node's poller alive must keep
   * suppressing that poller's replays of a transaction it received before UNLISTEN.
   */
  @Test
  public void testNoDuplicateAfterRelistenWithSamePoller() throws Exception {
    final String channel = "relisten_replay";

    try {
      // Keep A on one backend under Connection Manager; UNLISTEN would otherwise unstick it.
      setConnMgrReversibleStickinessExclusions("listen");
      // The poller now crashes after every queue write, before the CDC ack, so it keeps
      // replaying the same transaction.
      setFatalAfterNotifsQueueWriteFlag(true);
      Thread.sleep(2000);

      try (Connection aConn = getConnectionBuilder().withTServer(0).connect();
           Statement aStmt = aConn.createStatement();
           Connection bConn = getConnectionBuilder().withTServer(0).connect();
           Statement bStmt = bConn.createStatement();
           Connection notifierConn = getConnectionBuilder().withTServer(0).connect();
           Statement notifierStmt = notifierConn.createStatement()) {
        aStmt.execute("LISTEN " + channel);
        bStmt.execute("LISTEN " + channel);
        notifierStmt.execute("NOTIFY " + channel + ", 'x'");
        assertEquals(Arrays.asList("x"),
            payloadsOf(waitForNotification(aConn, channel, "x")));

        // B keeps the same poller and slot, so A must still recognize the replays of 'x'.
        aStmt.execute("UNLISTEN " + channel);
        aStmt.execute("LISTEN " + channel);
        waitAndAssertNoNotifications(aConn,
            "Replay of a transaction received before UNLISTEN was delivered again");
      }
    } finally {
      setFatalAfterNotifsQueueWriteFlag(false);
      setConnMgrReversibleStickinessExclusions("");
    }

    verifyListenNotifyWorks();
  }

  /**
   * The poller acks its slot at most every yb_notifications_poller_ack_interval_ms, so a restarted
   * poller replays every transaction read since the last ack. It must skip those it already queued
   * (by commit time), delivering nothing twice, and go on delivering new ones.
   */
  @Test
  public void testPollerRestartSkipsTransactionsQueuedSinceLastAck() throws Exception {
    final String channel = "deferred_ack";
    final int numTxns = 20;
    Map<HostAndPort, String> originalPgConf = new HashMap<>();

    try {
      appendToPgConfOnAllTServers(LONG_ACK_INTERVAL, originalPgConf);

      try (Connection listenerConn = getConnectionBuilder().withTServer(0).connect();
           Statement listenerStmt = listenerConn.createStatement();
           Connection notifierConn = getConnectionBuilder().withTServer(0).connect();
           Statement notifierStmt = notifierConn.createStatement()) {
        listenerStmt.execute("LISTEN " + channel);
        // A new poller acks its first transaction; the interval covers all later ones.
        notifierStmt.execute("NOTIFY " + channel + ", 'first'");
        waitForNotification(listenerConn, channel, "first");
        String restartLsn = getNotificationsSlotRestartLsn(listenerStmt);

        List<String> expected = new ArrayList<>();
        for (int i = 0; i < numTxns; i++) {
          notifyInTransaction(notifierStmt, channel, "t" + i + "_a", "t" + i + "_b");
          expected.add("t" + i + "_a");
          expected.add("t" + i + "_b");
        }
        String last = expected.get(expected.size() - 1);
        assertEquals(expected, payloadsOf(waitForNotification(listenerConn, channel, last)));
        assertEquals("Slot acked within the ack interval",
            restartLsn, getNotificationsSlotRestartLsn(listenerStmt));

        int pollerPid = getPollerPid(listenerStmt);
        ProcessUtil.signalProcess(pollerPid, "TERM");
        waitForPollerRestart(listenerStmt, pollerPid);

        // The restarted poller reads any replay before this, so receiving only this shows that
        // nothing was delivered again.
        notifierStmt.execute("NOTIFY " + channel + ", 'after_restart'");
        assertEquals("Delivered after the poller restart", Arrays.asList("after_restart"),
            payloadsOf(waitForNotification(listenerConn, channel, "after_restart")));
      }
    } finally {
      restorePgConfOnAllTServers(originalPgConf);
    }
  }

  /**
   * Like testPollerRestartSkipsTransactionsQueuedSinceLastAck, but the replay includes two
   * transactions that the virtual WAL merges into one as they have the same commit time (see
   * testNotifyOrderOfTransactionsWithSameCommitTime). The replay must merge them the same way, so
   * that the merged transaction is skipped as a whole and none of it is delivered again.
   */
  @Test
  public void testPollerRestartSkipsQueuedTransactionsWithSameCommitTime() throws Exception {
    final String channel = CHANNEL;
    final int n = 5;
    final long windowMs = 5000;
    Map<HostAndPort, String> originalPgConf = new HashMap<>();

    try {
      appendToPgConfOnAllTServers(LONG_ACK_INTERVAL, originalPgConf);
      setVirtualWalCommitTimeRoundUp(windowMs * 1000);

      try (Connection listenerConn = getConnectionBuilder().withTServer(0).connect();
           Statement listenerStmt = listenerConn.createStatement();
           Connection connA = getConnectionBuilder().withTServer(0).connect();
           Connection connB = getConnectionBuilder().withTServer(0).connect();
           Statement stmtA = connA.createStatement();
           Statement stmtB = connB.createStatement()) {
        listenerStmt.execute("LISTEN " + channel);
        stmtA.execute("NOTIFY " + channel + ", 'first'");
        waitForNotification(listenerConn, channel, "first");

        stmtA.execute("CREATE TABLE same_commit_time_replay_t (v int)");
        String txnIdSql = "SELECT yb_get_current_transaction()::text";
        stmtA.execute("BEGIN");
        stmtA.execute("INSERT INTO same_commit_time_replay_t VALUES (1)");
        stmtA.execute(notifySeriesSql("a_", n));
        String txnA = getSingleRow(stmtA, txnIdSql).getString(0);
        stmtB.execute("BEGIN");
        stmtB.execute("INSERT INTO same_commit_time_replay_t VALUES (2)");
        stmtB.execute(notifySeriesSql("b_", n));
        String txnB = getSingleRow(stmtB, txnIdSql).getString(0);
        boolean aFirst = txnA.compareTo(txnB) < 0;

        Thread.sleep(windowMs - System.currentTimeMillis() % windowMs + windowMs / 10);
        (aFirst ? stmtA : stmtB).execute("COMMIT");
        (aFirst ? stmtB : stmtA).execute("COMMIT");
        String last = String.format("%s_%05d", aFirst ? "b" : "a", n - 1);
        assertEquals(2 * n, waitForNotification(listenerConn, channel, last).size());

        int pollerPid = getPollerPid(listenerStmt);
        ProcessUtil.signalProcess(pollerPid, "TERM");
        waitForPollerRestart(listenerStmt, pollerPid);

        // Stop merging commits first, see testNotifyOrderOfTransactionsWithSameCommitTime.
        Thread.sleep(windowMs - System.currentTimeMillis() % windowMs + windowMs / 10);
        setVirtualWalCommitTimeRoundUp(0);
        stmtA.execute("NOTIFY " + channel + ", 'after_restart'");
        assertEquals("Delivered after the poller restart", Arrays.asList("after_restart"),
            payloadsOf(waitForNotification(listenerConn, channel, "after_restart")));
      }
    } finally {
      Thread.sleep(windowMs - System.currentTimeMillis() % windowMs + windowMs / 10);
      setVirtualWalCommitTimeRoundUp(0);
      restorePgConfOnAllTServers(originalPgConf);
    }
  }

  /**
   * A postmaster restart loses the poller's record of what it queued, along with the queue and
   * every listener. A new listener must still get no transaction committed before it listened,
   * although the old slot was last acked before them.
   */
  @Test
  public void testNoOldNotificationsAfterPostmasterRestartWithUnackedSlot() throws Exception {
    final String channel = "unacked_restart";
    Map<HostAndPort, String> originalPgConf = new HashMap<>();

    try {
      appendToPgConfOnAllTServers(LONG_ACK_INTERVAL, originalPgConf);

      try (Connection listener1 = getConnectionBuilder().withTServer(0).connect();
           Statement stmt1 = listener1.createStatement();
           Connection notifierConn = getConnectionBuilder().withTServer(1).connect();
           Statement notifierStmt = notifierConn.createStatement()) {
        stmt1.execute("LISTEN " + channel);
        for (int i = 0; i < 10; i++) {
          notifierStmt.execute("NOTIFY " + channel + ", 'old" + i + "'");
        }
        waitForNotification(listener1, channel, "old9");

        // Unlike SIGTERM, a bg worker killed by a signal restarts all backends.
        int pollerPid = getPollerPid(stmt1);
        ProcessUtil.signalProcess(pollerPid, "KILL");
        TestUtils.waitFor(() -> {
          try (Statement stmt = listener1.createStatement()) {
            stmt.execute("SELECT 1");
            return false;
          } catch (SQLException e) {
            return true;
          }
        }, Timeouts.adjustTimeoutSecForBuildType(30_000));

        try (Connection listener2 = connectWithRetry(0);
             Statement stmt2 = listener2.createStatement()) {
          stmt2.execute("LISTEN " + channel);
          notifierStmt.execute("NOTIFY " + channel + ", 'new'");
          assertEquals("Delivered to the new listener", Arrays.asList("new"),
              payloadsOf(waitForNotification(listener2, channel, "new")));
        }
      }
    } finally {
      restorePgConfOnAllTServers(originalPgConf);
    }
  }

  private static final String LONG_ACK_INTERVAL =
      "yb_notifications_poller_ack_interval_ms=3600000";

  private static String getNotificationsSlotRestartLsn(Statement stmt) throws Exception {
    return getSingleRow(stmt, "SELECT restart_lsn::text FROM pg_replication_slots"
        + " WHERE slot_name LIKE 'yb_notifications_%'").getString(0);
  }

  private static void notifyInTransaction(Statement stmt, String channel, String... payloads)
      throws Exception {
    stmt.execute("BEGIN");
    for (String payload : payloads) {
      stmt.execute("NOTIFY " + channel + ", '" + payload + "'");
    }
    stmt.execute("COMMIT");
  }

  private static List<String> payloadsOf(List<PGNotification> notifications) {
    List<String> payloads = new ArrayList<>();
    for (PGNotification n : notifications) {
      payloads.add(n.getParameter());
    }
    return payloads;
  }

  /**
   * When the NOTIFY queue fills up, verify that the slow listener is terminated.
   */
  @Test
  public void testQueueFullWithOneSlowListener() throws Exception {
    fillQueueAndAssertSlowListenersTerminated(1);
  }

  /**
   * When the NOTIFY queue fills up, verify that both the slow listeners are terminated.
   */
  @Test
  public void testQueueFullWithTwoSlowListeners() throws Exception {
    fillQueueAndAssertSlowListenersTerminated(2);
  }

  /**
   * When the NOTIFY queue fills up, verify that the slow listener is terminated and the fast
   * listener receives all the notifications even though a single transaction sends more
   * notifications than the queue capacity.
   */
  @Test
  public void testQueueFullWithLargeTransaction() throws Exception {
    try (Connection connFast = getConnectionBuilder().connect()) {
      try (Statement stmt = connFast.createStatement()) {
        stmt.execute("LISTEN ch1");
      }
      fillQueueAndAssertSlowListenersTerminated(1);
      waitForNotification(connFast, "ch1", LARGE_PAYLOAD);
    }
  }

  private Connection createSlowListener(String channel) throws Exception {
    Connection conn = getConnectionBuilder().connect();
    try (Statement stmt = conn.createStatement()) {
      stmt.execute("LISTEN " + channel);
      stmt.execute("BEGIN");
    }
    return conn;
  }

  private Connection fillQueue(String channel, int count) throws Exception {
    Connection conn = getConnectionBuilder().connect();
    try (Statement stmt = conn.createStatement()) {
      for (int i = 0; i < count; i++) {
        stmt.execute("NOTIFY " + channel + ", '" + LARGE_PAYLOAD + "'");
      }
    }
    return conn;
  }

  private void assertConnectionTerminated(Connection conn, String label) {
    try (Statement stmt = conn.createStatement()) {
      stmt.execute("SELECT 1");
      fail(label + " should have been terminated");
    } catch (SQLException e) {
      LOG.info("{} error (expected): {}", label, e.getMessage());
    }
  }

  /**
   * Uses yb_test_notify_queue_max_pages to artificially limit the queue so it fills up with a
   * handful of large-payload notifications.
   */
  private void fillQueueAndAssertSlowListenersTerminated(int numSlowListeners) throws Exception {
    setNotifyQueueMaxPages("2");
    try {
      Connection[] slowListeners = new Connection[numSlowListeners];
      for (int i = 0; i < numSlowListeners; i++) {
        slowListeners[i] = createSlowListener("ch1");
      }
      Connection connNotifier = fillQueue("ch1", 10);
      Thread.sleep(5000);
      for (int i = 0; i < numSlowListeners; i++) {
        assertConnectionTerminated(slowListeners[i], "Slow listener " + (i + 1));
      }
      connNotifier.close();
    } finally {
      setNotifyQueueMaxPages("0");
    }
  }

  /**
   * Triggers a CDC stream expiry by setting cdc_intent_retention_ms low (2s) and poller sleep
   * high (5s). The poller's first poll succeeds, on the next poll it receives a non-retryable
   * "stream expired" error.
   *
   */
  private void triggerCdcStreamExpiry() throws Exception {
    setCdcIntentRetentionMs("2000");
    setNotificationsPollSleepDurationEmpty("5000");
    Thread.sleep(Timeouts.adjustTimeoutSecForBuildType(15000));
  }

  private void waitForPollerAndSlotCleanup(Connection conn) throws Exception {
    waitForCondition(conn,
        "SELECT CASE WHEN NOT EXISTS ("
        + "SELECT 1 FROM pg_stat_activity"
        + " WHERE backend_type = 'notifications poller'"
        + ") THEN 1 ELSE 0 END");

    waitForCondition(conn,
        "SELECT CASE WHEN NOT EXISTS ("
        + "SELECT 1 FROM pg_replication_slots"
        + " WHERE slot_name LIKE 'yb_notifications_%'"
        + ") THEN 1 ELSE 0 END");
  }

  @FunctionalInterface
  private interface CdcRuntimeErrorTestBody {
    void run(Connection nonListener) throws Exception;
  }

  /**
   * Creates a nonListener on tserver 0, confirms the poller is running,
   * triggers a CDC stream expiry, runs the test body, then verifies cleanup and recovery.
   */
  private void withCdcRuntimeError(CdcRuntimeErrorTestBody body) throws Exception {
    Connection nonListener = getConnectionBuilder().withTServer(0).connect();
    try {
      try (Statement checkStmt = nonListener.createStatement()) {
        getPollerPid(checkStmt);
      }

      triggerCdcStreamExpiry();

      body.run(nonListener);

      waitForPollerAndSlotCleanup(nonListener);
    } finally {
      nonListener.close();
      setCdcIntentRetentionMs("28800000");
      setNotificationsPollSleepDurationEmpty("100");
    }

    verifyListenNotifyWorks();
  }

  /**
   * Validates that a non-retryable CDC runtime error (stream expiry) terminates all listening
   * backends with a meaningful error, while non-listening sessions survive. Also verifies that the
   * notifications poller is cleaned up, the replication slot is dropped, and recovery works.
   */
  @Test
  public void testCdcRuntimeErrorTerminatesListeners() throws Exception {
    Connection listener1 = getConnectionBuilder().withTServer(0).connect();
    listener1.createStatement().execute("LISTEN ch1");

    Connection listener2 = getConnectionBuilder().withTServer(0).connect();
    listener2.createStatement().execute("LISTEN ch2");

    withCdcRuntimeError(nonListener -> {
      assertConnectionDead(listener1, "listener1");
      assertConnectionDead(listener2, "listener2");
      nonListener.createStatement().execute("SELECT 1");
    });
  }

  /**
   * Validates that a new LISTEN fails when the notifications poller receives a non-retryable
   * error and the existing listeners are being cleaned up.
   */
  @Test
  public void testCdcRuntimeErrorBlocksNewListener() throws Exception {
    Connection listenerA = getConnectionBuilder().withTServer(0).connect();
    listenerA.createStatement().execute("LISTEN ch1");

    // Block listenerA's main loop with pg_sleep so it can't process the
    // FATAL from has_runtime_error. This keeps listenerA registered as a
    // listener, which keeps the poller alive in error state.
    Thread sleepThread = new Thread(() -> {
      try {
        listenerA.createStatement().execute("SELECT pg_sleep(60)");
      } catch (SQLException e) {
        LOG.info("listenerA pg_sleep interrupted (expected): {}", e.getMessage());
      }
    });
    sleepThread.start();
    Thread.sleep(1000);

    withCdcRuntimeError(nonListener -> {
      // A new LISTEN should fail because the poller is in error state.
      try (Connection listenerB = getConnectionBuilder().withTServer(0).connect();
           Statement stmtB = listenerB.createStatement()) {
        stmtB.execute("LISTEN ch2");
        fail("LISTEN should have failed because poller has a runtime error");
      } catch (SQLException e) {
        LOG.info("listenerB LISTEN failed (expected): {}", e.getMessage());
        assertTrue("Error should say the poller stopped",
            e.getMessage().contains("poller stopped after an error"));
      }

      sleepThread.join(Timeouts.adjustTimeoutSecForBuildType(120000));
      assertConnectionDead(listenerA, "listenerA");
    });
  }

  /**
   * An ERROR the poller raises while holding NotifyQueueLock must not leave it waiting on that
   * lock in its error handler. The error repeats on every restart, as each one replays the same
   * transaction, so once yb_notifications_poller_no_progress_timeout_ms passes the poller must
   * terminate the listeners and exit.
   */
  @Test
  public void testPollerErrorHoldingQueueLock() throws Exception {
    Map<HostAndPort, String> originalPgConf = new HashMap<>();
    Map<HostAndPort, String> timeoutConf =
        setPollerNoProgressTimeoutMs(SHORT_POLLER_NO_PROGRESS_TIMEOUT_MS);
    try (Connection listener = getConnectionBuilder().withTServer(0).connect();
         Connection nonListener = getConnectionBuilder().withTServer(0).connect();
         Statement stmt = nonListener.createStatement()) {
      listener.createStatement().execute("LISTEN ch1");
      getPollerPid(stmt);

      appendToPgConfAndWait(
          "yb_test_notifs_poller_error_holding_queue_lock", "true", "on", originalPgConf);

      stmt.execute("NOTIFY ch1, 'x'");

      waitForPollerAndSlotCleanup(nonListener);
      assertConnectionDead(listener, "listener");
    } finally {
      restorePgConfOnAllTServers(originalPgConf);
      restorePgConfOnAllTServers(timeoutConf);
    }

    verifyListenNotifyWorks();
  }

  /**
   * A transient poller error restarts the poller; the listener stays connected and gets the
   * notification once.
   */
  @Test
  public void testPollerRestartsAfterTransientError() throws Exception {
    final String channel = "transient_error";
    try (Connection listener = getConnectionBuilder().withTServer(0).connect();
         Connection nonListener = getConnectionBuilder().withTServer(0).connect();
         Statement stmt = nonListener.createStatement()) {
      listener.createStatement().execute("LISTEN " + channel);
      int pollerPid = getPollerPid(stmt);

      notifyWhilePollerFails(stmt, channel, "x");

      List<PGNotification> received = waitForNotification(listener, channel, "x");
      assertEquals("Expected the notification exactly once", 1, received.size());
      assertNotEquals("Expected the poller to have restarted", pollerPid, getPollerPid(stmt));
      waitAndAssertNoNotifications(listener, "The notification should not be re-delivered");
    }
  }

  /**
   * A restarted poller that fails to initialize keeps retrying without failing new LISTENs, and
   * once it initializes, old and new listeners both receive notifications.
   */
  @Test
  public void testRestartedPollerRecoversFromInitFailure() throws Exception {
    final String channel = "restart_init_failure";
    try (Connection listener = getConnectionBuilder().withTServer(0).connect();
         Statement listenerStmt = listener.createStatement()) {
      listenerStmt.execute("LISTEN " + channel);
      int pollerPid = getPollerPid(listenerStmt);

      try (Connection joiner = getConnectionBuilder().withTServer(0).connect();
           Statement joinerStmt = joiner.createStatement()) {
        failPollerInitAfterTerm(pollerPid, () -> joinerStmt.execute("LISTEN " + channel));

        try (Connection notifier = getConnectionBuilder().withTServer(0).connect();
             Statement notifierStmt = notifier.createStatement()) {
          notifierStmt.execute("NOTIFY " + channel + ", 'after_init'");
        }
        waitForNotification(listener, channel, "after_init");
        waitForNotification(joiner, channel, "after_init");
      }
    }
  }

  /**
   * The no-progress timeout counts from the poller's last progress, not from its first error: an
   * idle poller that keeps reading still restarts on an error long after an earlier one.
   */
  @Test
  public void testLaterErrorAfterProgressRestartsPoller() throws Exception {
    final String channel = "later_error";
    final long timeoutMs = Timeouts.adjustTimeoutSecForBuildType(10_000);
    Map<HostAndPort, String> timeoutConf = setPollerNoProgressTimeoutMs(String.valueOf(timeoutMs));
    try (Connection listener = getConnectionBuilder().withTServer(0).connect();
         Connection nonListener = getConnectionBuilder().withTServer(0).connect();
         Statement stmt = nonListener.createStatement()) {
      listener.createStatement().execute("LISTEN " + channel);

      notifyWhilePollerFails(stmt, channel, "a");
      waitForNotification(listener, channel, "a");

      Thread.sleep(timeoutMs + Timeouts.adjustTimeoutSecForBuildType(2000));
      int pollerPid = getPollerPid(stmt);
      notifyWhilePollerFails(stmt, channel, "b");

      List<PGNotification> received = waitForNotification(listener, channel, "b");
      assertEquals("Expected the notification exactly once", 1, received.size());
      assertNotEquals("Expected the poller to have restarted", pollerPid, getPollerPid(stmt));
    } finally {
      restorePgConfOnAllTServers(timeoutConf);
    }
  }

  /**
   * A restarted poller that keeps failing to initialize terminates the listeners once the failure
   * window passes, instead of leaving them receiving nothing.
   */
  @Test
  public void testRestartedPollerInitFailureTerminatesListeners() throws Exception {
    Map<HostAndPort, String> timeoutConf =
        setPollerNoProgressTimeoutMs(SHORT_POLLER_NO_PROGRESS_TIMEOUT_MS);
    try (Connection listener = getConnectionBuilder().withTServer(0).connect();
         Connection nonListener = getConnectionBuilder().withTServer(0).connect();
         Statement stmt = nonListener.createStatement()) {
      listener.createStatement().execute("LISTEN ch1");
      int pollerPid = getPollerPid(stmt);

      setVirtualWalLimit("0");
      ProcessUtil.signalProcess(pollerPid, "TERM");

      waitForPollerAndSlotCleanup(nonListener);
      assertConnectionDead(listener, "listener");
    } finally {
      setVirtualWalLimit("5");
      restorePgConfOnAllTServers(timeoutConf);
    }

    verifyListenNotifyWorks();
  }

  /**
   * Sends a NOTIFY while every poller queue write errors, and clears the error once the poller has
   * restarted after it.
   */
  private void notifyWhilePollerFails(Statement stmt, String channel, String payload)
      throws Exception {
    Map<HostAndPort, String> originalPgConf = new HashMap<>();
    try {
      appendToPgConfAndWait(
          "yb_test_notifs_poller_error_holding_queue_lock", "true", "on", originalPgConf);
      LogLineCounter restarts = countLogLines(POLLER_RESTART_LOG);
      stmt.execute("NOTIFY " + channel + ", '" + payload + "'");
      TestUtils.waitFor(
          () -> restarts.count() >= 1, Timeouts.adjustTimeoutSecForBuildType(30_000));
    } finally {
      restorePgConfOnAllTServers(originalPgConf);
    }
  }

  /**
   * Terminates the poller with init failing, waits for a restart to fail, runs whileFailing, then
   * lets init succeed again.
   */
  private void failPollerInitAfterTerm(int pollerPid, ThrowingRunnable whileFailing)
      throws Exception {
    LogLineCounter restarts = countLogLines(POLLER_RESTART_LOG);
    try {
      setVirtualWalLimit("0");
      ProcessUtil.signalProcess(pollerPid, "TERM");
      TestUtils.waitFor(
          () -> restarts.count() >= 1, Timeouts.adjustTimeoutSecForBuildType(30_000));
      whileFailing.run();
    } finally {
      setVirtualWalLimit("5");
    }
  }

  /** Counts tserver log lines containing a string, from now on. */
  private LogLineCounter countLogLines(String needle) {
    LogLineCounter counter = new LogLineCounter(needle);
    for (MiniYBDaemon tserver : miniCluster.getTabletServers().values()) {
      tserver.getLogPrinter().addErrorListener(counter);
    }
    return counter;
  }

  private static class LogLineCounter implements LogErrorListener {
    private final String needle;
    private final AtomicInteger count = new AtomicInteger();

    LogLineCounter(String needle) {
      this.needle = needle;
    }

    int count() {
      return count.get();
    }

    @Override
    public void handleLine(String line) {
      if (line.contains(needle)) {
        count.incrementAndGet();
      }
    }

    @Override
    public void reportErrorsAtEnd() {}
  }

  /** Returns the ysql_pg_conf_csv values to restore with restorePgConfOnAllTServers. */
  private Map<HostAndPort, String> setPollerNoProgressTimeoutMs(String value) throws Exception {
    Map<HostAndPort, String> original = new HashMap<>();
    appendToPgConfAndWait("yb_notifications_poller_no_progress_timeout_ms", value, value, original);
    return original;
  }

  /**
   * Appends guc=value to ysql_pg_conf_csv on every tserver, saving the prior values in original,
   * and waits until each postmaster shows the expected setting.
   */
  private void appendToPgConfAndWait(String guc, String value, String setting,
      Map<HostAndPort, String> original) throws Exception {
    appendToPgConfOnAllTServers(guc + "=" + value, original);
    for (int i = 0; i < miniCluster.getTabletServers().size(); i++) {
      waitForPostmasterSetting(i, guc, setting);
    }
  }

  private void setCdcIntentRetentionMs(String value) throws Exception {
    for (HostAndPort tserver : miniCluster.getTabletServers().keySet()) {
      miniCluster.getClient().setFlag(tserver, "cdc_intent_retention_ms", value);
    }
  }

  private void assertConnectionDead(Connection conn, String label) {
    try {
      conn.createStatement().execute("SELECT 1");
      fail(label + " should have been terminated by FATAL");
    } catch (SQLException e) {
      LOG.info("{} terminated (expected): {}", label, e.getMessage());
    }
  }

  /**
   * Verifies that LISTEN/NOTIFY works even after a non-INSERT/DELETE record (i.e., an UPDATE)
   * appears in the pg_yb_notifications CDC stream. The notifications poller consumes the CDC
   * stream for pg_yb_notifications; an UPDATE record is unexpected (users never UPDATE this
   * table) and must not break the poller.
   *
   * Scenario:
   *   1. Session starts LISTEN.
   *   2. NOTIFY is sent and received by the listener.
   *   3. A dummy row is INSERTed into pg_yb_notifications and then UPDATEd (producing a
   *      non-INSERT/DELETE CDC record).
   *   4. Another NOTIFY is sent and received by the listener, proving the poller survived.
   */
  @Test
  public void testNotifyWorksAfterUpdateOnNotificationsTable() throws Exception {
    final String channel = "update_test";

    try (Connection listenerConn = getConnectionBuilder().connect();
         Connection notifierConn = getConnectionBuilder().connect()) {
      try (Statement stmt = listenerConn.createStatement()) {
        stmt.execute("LISTEN " + channel);
      }

      // First NOTIFY: baseline check.
      try (Statement stmt = notifierConn.createStatement()) {
        stmt.execute("NOTIFY " + channel + ", 'before_update'");
      }
      waitForNotification(listenerConn, channel, "before_update");
      LOG.info("Received notification before UPDATE on pg_yb_notifications");

      // INSERT a dummy row into pg_yb_notifications and UPDATE it.
      try (Connection ybSystemConn =
               getConnectionBuilder().withDatabase("yb_system").connect();
           Statement stmt = ybSystemConn.createStatement()) {
        stmt.execute("INSERT INTO pg_yb_notifications"
            + " (notif_uuid, sender_node_uuid, sender_pid, db_oid, is_listen, data)"
            + " VALUES ('00000000-0000-0000-0000-000000000001',"
            + " '00000000-0000-0000-0000-000000000002', 0, 0, false, '\\x00')");
        stmt.execute("UPDATE pg_yb_notifications SET sender_pid = 1"
            + " WHERE notif_uuid = '00000000-0000-0000-0000-000000000001'");
        LOG.info("Inserted and updated dummy row in pg_yb_notifications");
      }

      // Second NOTIFY: must still work after the UPDATE record hit the CDC stream.
      try (Statement stmt = notifierConn.createStatement()) {
        stmt.execute("NOTIFY " + channel + ", 'after_update'");
      }
      waitForNotification(listenerConn, channel, "after_update");
      LOG.info("Received notification after UPDATE on pg_yb_notifications");
    }
  }

  /**
   * pg_yb_notifications also takes plain SQL writes. A malformed extra_options value must not
   * break the poller (an error there terminates every listener on the node). The data is a
   * well-formed empty channel and payload, so the poller gets as far as extra_options.
   */
  @Test
  public void testPollerToleratesMalformedExtraOptions() throws Exception {
    final String channel = "malformed_test";

    try (Connection listenerConn = getConnectionBuilder().connect();
         Connection notifierConn = getConnectionBuilder().connect()) {
      try (Statement stmt = listenerConn.createStatement()) {
        stmt.execute("LISTEN " + channel);
      }

      try (Connection ybSystemConn =
               getConnectionBuilder().withDatabase("yb_system").connect();
           Statement stmt = ybSystemConn.createStatement()) {
        for (String opts : Arrays.asList("'[1, 2]'", "'5'", "'{\"seq\": 1e30}'",
                                         "'{\"seq\": -1}'", "'{\"seq\": \"x\"}'")) {
          stmt.execute("INSERT INTO pg_yb_notifications"
              + " (notif_uuid, sender_node_uuid, sender_pid, db_oid, is_listen, data,"
              + " extra_options) VALUES (gen_random_uuid(), gen_random_uuid(), 0, 0, false,"
              + " '\\x0000', " + opts + ")");
        }
      }

      try (Statement stmt = notifierConn.createStatement()) {
        stmt.execute("NOTIFY " + channel + ", 'after_malformed'");
      }
      waitForNotification(listenerConn, channel, "after_malformed");
    }
  }

  private void setFatalAfterNotifsQueueWriteFlag(boolean value) throws Exception {
    String v = value ? "true" : "false";
    for (HostAndPort tserver : miniCluster.getTabletServers().keySet()) {
      setServerFlag(tserver, "ysql_yb_test_fatal_after_notifs_queue_write", v);
    }
  }

  /**
   * Appends an entry to ysql_pg_conf_csv on every tserver, first saving each prior value in
   * {@code original} for the caller to restore.
   */
  private void appendToPgConfOnAllTServers(String entry, Map<HostAndPort, String> original)
      throws Exception {
    for (HostAndPort tserver : miniCluster.getTabletServers().keySet()) {
      original.put(tserver, appendToPgConf(tserver, entry));
    }
  }

  private void restorePgConfOnAllTServers(Map<HostAndPort, String> original) throws Exception {
    for (Map.Entry<HostAndPort, String> e : original.entrySet()) {
      setServerFlag(e.getKey(), "ysql_pg_conf_csv", e.getValue());
    }
  }

  /**
   * Appends an entry to ysql_pg_conf_csv on the given tserver, and returns the prior value for the
   * caller to restore. The value is CSV with quoting, so it is only appended to, never split. A
   * change to the flag reloads postgresql.conf, so it reaches background workers such as the
   * poller.
   */
  private String appendToPgConf(HostAndPort tserver, String entry) throws Exception {
    String current = miniCluster.getClient().getFlag(tserver, "ysql_pg_conf_csv");
    setServerFlag(tserver, "ysql_pg_conf_csv", current.isEmpty() ? entry : current + "," + entry);
    return current;
  }

  private void setNotificationsPollSleepDurationEmpty(String valueMs) throws Exception {
    Set<HostAndPort> tservers = miniCluster.getTabletServers().keySet();
    for (HostAndPort tserver : tservers) {
      setServerFlag(tserver,
          "ysql_yb_notifications_poll_sleep_duration_empty_ms", valueMs);
    }
  }

  private void setVirtualWalLimit(String value) throws Exception {
    Set<HostAndPort> tservers = miniCluster.getTabletServers().keySet();
    for (HostAndPort tserver : tservers) {
      miniCluster.getClient().setFlag(tserver, "cdc_max_virtual_wal_per_tserver", value);
    }
  }

  private void setConnMgrReversibleStickinessExclusions(String value) throws Exception {
    if (!isTestRunningWithConnectionManager()) {
      return;
    }
    for (HostAndPort tserver : miniCluster.getTabletServers().keySet()) {
      setServerFlag(tserver, "ysql_yb_conn_mgr_reversible_stickiness_exclusions", value);
    }
    Set<String> expected = new HashSet<>();
    for (String token : value.split(",")) {
      if (!token.trim().isEmpty()) {
        expected.add("yb_conn_mgr_" + token.trim().toLowerCase() + "_permanent_sticky");
      }
    }
    try (Connection conn = getConnectionBuilder().connect();
         Statement stmt = conn.createStatement()) {
      TestUtils.waitFor(() -> {
        Set<String> on = new HashSet<>();
        for (Row row : getRowList(stmt, "SELECT name FROM pg_settings"
            + " WHERE name LIKE 'yb_conn_mgr_%_permanent_sticky' AND setting = 'on'")) {
          on.add(row.getString(0));
        }
        return on.equals(expected);
      }, 30000);
    }
  }

  private void setNotifyQueueMaxPages(String value) throws Exception {
    for (HostAndPort tserver : miniCluster.getTabletServers().keySet()) {
      setServerFlag(tserver, "ysql_yb_test_notify_queue_max_pages", value);
    }
  }

  private void setMaxReplicationSlots(String value) throws Exception {
    for (HostAndPort master : miniCluster.getMasters().keySet()) {
      assertTrue("Failed to set max_replication_slots",
          miniCluster.getClient().setFlag(master, "max_replication_slots", value,
                                          /* force = */ true));
    }
  }

  /**
   * Validates that when a tserver crashes and restarts, its stale notifications
   * replication slot is deleted by the master during re-registration.
   *
   * Scenario:
   *   1. LISTEN on tserver 0 -- creates replication slot yb_notifications_<uuid>.
   *   2. Verify the slot exists.
   *   3. Crash (SIGKILL) tserver 0 and restart it.
   *   4. Verify the old slot is gone.
   */
  @Test
  public void testSlotCleanupOnTServerRestart() throws Exception {
    final String channel = "restart_test";
    HostAndPort ts0RpcHostPort = getRpcHostPortForTServer(0);

    // Step 1: LISTEN to trigger replication slot creation.
    Connection listenConn = getConnectionBuilder().withTServer(0).connect();
    Statement listenStmt = listenConn.createStatement();
    listenStmt.execute("LISTEN " + channel);

    // Step 2: Verify the notifications replication slot exists.
    List<Row> slots = getRowList(listenStmt,
        "SELECT slot_name FROM pg_replication_slots"
        + " WHERE slot_name LIKE 'yb_notifications_%'");
    assertEquals("Expected one notifications replication slot", 1, slots.size());
    LOG.info("Notifications replication slot before crash: " + slots.get(0).getString(0));

    // Step 3: Crash tserver 0 and restart it.
    miniCluster.crashAndRestartTServer(ts0RpcHostPort);
    miniCluster.waitForTabletServers(miniCluster.getNumTServers());

    // Step 4: Poll a surviving tserver until the old slot is gone.
    try (Connection conn = getConnectionBuilder().withTServer(1).connect();
         Statement stmt = conn.createStatement()) {
      TestUtils.waitFor(() -> getRowList(stmt,
          "SELECT slot_name FROM pg_replication_slots"
          + " WHERE slot_name LIKE 'yb_notifications_%'").isEmpty(),
          Timeouts.adjustTimeoutSecForBuildType(30_000));
    }
  }

  /**
   * Validates that when a tserver is decommissioned via RemoveTabletServer,
   * its notifications replication slot is deleted by the master.
   *
   * Scenario:
   *   1. LISTEN on tserver 0 -- creates replication slot.
   *   2. Add a 4th tserver, blacklist tserver 0, and wait for load to move off.
   *   3. Kill tserver 0 and wait for it to become unresponsive.
   *   4. Call RemoveTabletServer for tserver 0.
   *   5. Verify the slot is gone.
   */
  @Test
  public void testSlotCleanupOnTServerDecommission() throws Exception {
    final String channel = "decommission_test";
    // Only this test needs the short lease. Set for the whole class, it expires on every TServer
    // whenever the master stalls longer, e.g. the multi-second snapshot flush in
    // testListenNotifyWithDbClone on sanitizer builds, and their OID allocations fail.
    restartClusterWithFlags(
        Collections.singletonMap("xcluster_guarded_lease_duration_ms",
            String.valueOf(XCLUSTER_GUARDED_LEASE_DURATION_MS)),
        Collections.emptyMap());
    waitForNotificationsTableReady(connection, getConnectionBuilder());
    YBClient client = miniCluster.getClient();

    markClusterNeedsRecreation();
    for (HostAndPort master : miniCluster.getMasters().keySet()) {
      client.setFlag(master, "tserver_unresponsive_timeout_ms",
          String.valueOf(TSERVER_UNRESPONSIVE_TIMEOUT_MS));
    }

    HostAndPort ts0RpcHostPort = getRpcHostPortForTServer(0);

    String ts0Uuid = null;
    for (org.yb.util.ServerInfo si : client.listTabletServers().getTabletServersList()) {
      if (si.getHost().equals(ts0RpcHostPort.getHost())) {
        ts0Uuid = si.getUuid();
        break;
      }
    }
    LOG.info("Tserver 0: rpc={}, uuid={}", ts0RpcHostPort, ts0Uuid);

    // Step 1: LISTEN to trigger replication slot creation.
    Connection listenConn = getConnectionBuilder().withTServer(0).connect();
    Statement listenStmt = listenConn.createStatement();
    listenStmt.execute("LISTEN " + channel);

    List<Row> slots = getRowList(listenStmt,
        "SELECT slot_name FROM pg_replication_slots"
        + " WHERE slot_name LIKE 'yb_notifications_%'");
    assertEquals("Expected one notifications replication slot", 1, slots.size());
    LOG.info("Notifications slot before decommission: " + slots.get(0).getString(0));

    // Step 2: Add a 4th tserver, blacklist tserver 0, and wait for load to move off.
    spawnTServerWithFlags(new HashMap<>());
    miniCluster.waitForTabletServers(4);

    List<CommonNet.HostPortPB> blacklistHosts = new ArrayList<>();
    blacklistHosts.add(CommonNet.HostPortPB.newBuilder()
        .setHost(ts0RpcHostPort.getHost())
        .setPort(ts0RpcHostPort.getPort())
        .build());
    new ModifyMasterClusterConfigBlacklist(client, blacklistHosts, true /* isAdd */).doCall();

    TestUtils.waitFor(() -> {
      GetLoadMovePercentResponse resp = client.getLoadMoveCompletion();
      return resp.getPercentCompleted() >= 100 && resp.getRemaining() == 0;
    }, Timeouts.adjustTimeoutSecForBuildType(120 * 1000));

    // Step 3: SIGKILL tserver 0 and wait for it to become unresponsive.
    miniCluster.getTabletServers().get(ts0RpcHostPort).getProcess().destroyForcibly().waitFor();
    miniCluster.killTabletServerOnHostPort(ts0RpcHostPort);
    Thread.sleep(TSERVER_UNRESPONSIVE_TIMEOUT_MS * 2);

    // Step 4: Call RemoveTabletServer via yb-admin.
    runProcess(TestUtils.findBinary("yb-admin"),
        "--master_addresses", miniCluster.getMasterAddresses(),
        "remove_tablet_server", ts0Uuid);
    LOG.info("RemoveTabletServer succeeded for tserver " + ts0Uuid);

    // Step 5: Verify the slot is gone.
    try (Connection conn = getConnectionBuilder().withTServer(1).connect();
         Statement stmt = conn.createStatement()) {
      List<Row> slotsAfter = getRowList(stmt,
          "SELECT slot_name FROM pg_replication_slots"
          + " WHERE slot_name LIKE 'yb_notifications_%'");
      assertTrue("Notifications replication slot should have been deleted after decommission,"
          + " but found: " + slotsAfter, slotsAfter.isEmpty());
      LOG.info("Notifications slot successfully cleaned up after decommission");
    }
  }

  /**
   * The notifications poller must not poll the sys catalog tablet on the master leader: otherwise
   * every LISTEN depends on the master leader being available (#36720).
   */
  @Test
  public void testPollerDoesNotPollMaster() throws Exception {
    try (Connection listenerConn = getConnectionBuilder().connect();
         Connection notifierConn = getConnectionBuilder().connect()) {
      try (Statement stmt = listenerConn.createStatement()) {
        stmt.execute("LISTEN " + CHANNEL);
      }
      try (Statement stmt = notifierConn.createStatement()) {
        stmt.execute("NOTIFY " + CHANNEL + ", '" + PAYLOAD + "'");
      }
      waitForNotification(listenerConn, CHANNEL, PAYLOAD);

      // An idle poller polls every yb_notifications_poll_sleep_duration_empty_ms (100ms).
      long before = getTotalMasterGetChangesCount();
      Thread.sleep(2000);
      long delta = getTotalMasterGetChangesCount() - before;
      assertEquals("GetChanges RPCs served by the masters while a listener idles", 0, delta);
    }
  }

  /**
   * Notifications slots use pub refresh instead of polling the catalog. Notifications must keep
   * flowing across pub refreshes.
   */
  @Test
  public void testNotificationsAcrossPubRefreshes() throws Exception {
    setPubRefreshIntervalSecs("1");
    try (Connection listenerConn = getConnectionBuilder().connect();
         Connection notifierConn = getConnectionBuilder().connect()) {
      // The interval is read only when the next refresh is scheduled, and the schedule lives with
      // the slot. A slot left by an earlier test would keep its next refresh ~900s away, so make
      // the LISTEN create a new slot.
      waitForPollerAndSlotCleanup(listenerConn);
      try (Statement stmt = listenerConn.createStatement()) {
        stmt.execute("LISTEN " + CHANNEL);
      }
      for (int i = 0; i < 3; i++) {
        String payload = "after_refresh_" + i;
        try (Statement stmt = notifierConn.createStatement()) {
          stmt.execute("NOTIFY " + CHANNEL + ", '" + payload + "'");
        }
        waitForNotification(listenerConn, CHANNEL, payload);
        Thread.sleep(1500);
      }
    } finally {
      setPubRefreshIntervalSecs("900");
    }
  }

  private long getTotalMasterGetChangesCount() throws Exception {
    long total = 0;
    for (MiniYBDaemon master : miniCluster.getMasters().values()) {
      total += new Metrics(master.getLocalhostIP(), master.getWebPort(), "server")
          .getHistogram("handler_latency_yb_cdc_CDCService_GetChanges").totalCount;
    }
    return total;
  }

  private void setPubRefreshIntervalSecs(String value) throws Exception {
    for (HostAndPort tserver : miniCluster.getTabletServers().keySet()) {
      setServerFlag(tserver, "cdcsdk_publication_list_refresh_interval_secs", value);
    }
  }

  private long getTotalWriteRpcCount() throws Exception {
    long total = 0;
    for (MiniYBDaemon ts : miniCluster.getTabletServers().values()) {
      total += new Metrics(ts.getLocalhostIP(), ts.getWebPort(), "server")
          .getHistogram("handler_latency_yb_tserver_TabletServerService_Write").totalCount;
    }
    return total;
  }

  /**
   * Test that NOTIFYs within a transaction are buffered and flushed in batches.
   */
  @Test
  public void testTxnNotifysAreBuffered() throws Exception {
    final int N = 10;
    final int tserverIndex = 0;

    try (Connection conn = getConnectionBuilder().withTServer(tserverIndex).connect();
         Statement stmt = conn.createStatement()) {
      stmt.execute("BEGIN");
      for (int i = 0; i < N; i++) {
        stmt.execute("NOTIFY " + CHANNEL + ", 'msg_" + i + "'");
      }

      long before = getTotalWriteRpcCount();
      stmt.execute("COMMIT");
      long delta = getTotalWriteRpcCount() - before;

      LOG.info("NOTIFY flush optimization: {} notifications, {} Write RPCs", N, delta);
      assertEquals("Write RPCs for " + N + " notifications", 2, delta);
    }
  }
}
