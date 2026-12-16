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

import org.yb.minicluster.LogErrorListener;
import org.yb.minicluster.MiniYBDaemon;

import org.junit.Before;
import org.yb.client.TestUtils;
import org.yb.util.BuildTypeUtil;

/**
 * Common cluster configuration and query helpers for the logical replication
 * apply-worker lifecycle tests.  Subclasses choose the cluster shape
 * (getInitialNumTServers / getReplicationFactor) and how they hold
 * connections.
 */
public abstract class BasePgSubscriptionLifecycleTest extends BasePgSQLTest {
  protected static final String PUB_DB = "pub_db";
  protected static final String SUB_DB = "sub_db";
  protected static final String SUB_NAME = "test_sub";
  protected static final String PUB_NAME = "test_pub";
  protected static final int POLL_INTERVAL_MS = 500;

  @Override
  public int getTestMethodTimeoutSec() {
    return 600;
  }

  /**
   * Whether the clusters run with yb_enable_read_committed_isolation.  It is off by default, but
   * yugabyted and YugabyteDB Anywhere turn it on.  With it off, the apply worker's READ COMMITTED
   * transactions run at REPEATABLE READ; the classes that override this keep that covered.
   */
  protected boolean enableReadCommitted() {
    return true;
  }

  @Override
  protected Map<String, String> getTServerFlags() {
    Map<String, String> flagMap = super.getTServerFlags();
    // Subscriptions assume transactional DDL and object locking, which debug
    // builds leave off by default.
    toggleDDLMode(flagMap, false /* useLegacy */);
    flagMap.put("ysql_yb_enable_pg_subscription", "true");
    // The production default (60s) only slows the takeover and restart waits
    // in the multi-node suite.
    appendToYsqlPgConf(flagMap,
                       "yb_subscription_takeover_probe_interval_ms=10000");
    flagMap.put("ysql_cdc_active_replication_slot_window_ms", "0");
    flagMap.put("cdc_send_null_before_image_if_not_exists", "true");
    flagMap.put("TEST_dcheck_for_missing_schema_packing", "false");
    // The apply worker takes a cluster-wide advisory lock to exclude workers
    // on other nodes, and refuses to start without one.
    flagMap.put("ysql_yb_enable_advisory_locks", "true");
    // DROP SUBSCRIPTION drops the slot with WAIT, which waits on the slot's
    // cluster-wide advisory lock.
    flagMap.put("allowed_preview_flags_csv",
                "ysql_yb_enable_replication_slot_exclusive_lock");
    flagMap.put("ysql_yb_enable_replication_slot_exclusive_lock", "true");
    flagMap.put("yb_enable_read_committed_isolation", Boolean.toString(enableReadCommitted()));
    return flagMap;
  }

  @Override
  protected Map<String, String> getMasterFlags() {
    Map<String, String> flagMap = super.getMasterFlags();
    toggleDDLMode(flagMap, false /* useLegacy */);
    flagMap.put("TEST_dcheck_for_missing_schema_packing", "false");
    flagMap.put("ysql_yb_enable_advisory_locks", "true");
    flagMap.put("yb_enable_read_committed_isolation", Boolean.toString(enableReadCommitted()));
    // The masters create the table the subscriber persists origin progress in.
    flagMap.put("ysql_yb_enable_pg_subscription", "true");
    return flagMap;
  }

  /**
   * The master creates the progress table in the background, and until it exists an apply worker's
   * commits fail and it retries, which a test would see as apply errors and restarts.
   */
  @Before
  public void waitForProgressTable() throws Exception {
    TestUtils.waitFor(() -> {
      try (Connection conn = getConnectionBuilder().withDatabase("yb_system").connect();
           Statement stmt = conn.createStatement()) {
        stmt.executeQuery("SELECT count(*) FROM pg_yb_replication_origin_progress").close();
        return true;
      } catch (SQLException e) {
        return false;
      }
    }, BuildTypeUtil.adjustTimeout(120000), POLL_INTERVAL_MS);
  }

  /** CREATE SUBSCRIPTION statement pointing at PUB_DB on tserver 0. */
  protected String createSubscriptionSql(String subName, String pubName,
                                         boolean copyData) {
    return createSubscriptionSql(subName, pubName,
                                 "copy_data = " + (copyData ? "true" : "false"));
  }

  /** Same, with a caller-supplied WITH (...) option list. */
  protected String createSubscriptionSql(String subName, String pubName,
                                         String withOptions) {
    return String.format(
        "CREATE SUBSCRIPTION %s CONNECTION 'host=%s port=%d dbname=%s user=%s' "
        + "PUBLICATION %s WITH (%s)",
        subName, getPgHost(0), getPgPort(0), PUB_DB, TEST_PG_USER, pubName,
        withOptions);
  }

  /**
   * Returns true if the node behind conn reports a running apply worker for
   * subName.  pg_stat_subscription is per-node, so the connection decides
   * which node is inspected.  relid IS NULL distinguishes the apply worker
   * from tablesync workers, which report the table they are copying.
   */
  protected static boolean workerAlive(Connection conn, String subName)
      throws Exception {
    try (Statement stmt = conn.createStatement();
         ResultSet rs = stmt.executeQuery(
             "SELECT pid FROM pg_stat_subscription "
             + "WHERE subname = '" + subName + "' AND pid IS NOT NULL "
             + "AND relid IS NULL")) {
      return rs.next();
    }
  }

  /** Apply worker PID on the node behind conn, or -1 if none is running. */
  protected static int applyWorkerPid(Connection conn, String subName)
      throws Exception {
    try (Statement stmt = conn.createStatement();
         ResultSet rs = stmt.executeQuery(
             "SELECT pid FROM pg_stat_subscription "
             + "WHERE subname = '" + subName + "' AND pid IS NOT NULL "
             + "AND relid IS NULL")) {
      return rs.next() ? rs.getInt(1) : -1;
    }
  }

  /**
   * True if the node behind conn has an apply worker that has connected to the
   * publisher.  A worker that lost the subscription advisory lock exits before
   * walrcv_connect, so it never reports received_lsn: this distinguishes the
   * one real worker from a transient loser that raced another node for a
   * freshly freed lock.  An idle worker first reports received_lsn on a
   * walsender keepalive, which can lag the connect, so poll this with a
   * timeout rather than sampling it once.
   */
  protected static boolean streamingWorkerAlive(Connection conn, String subName)
      throws Exception {
    try (Statement stmt = conn.createStatement();
         ResultSet rs = stmt.executeQuery(
             "SELECT pid FROM pg_stat_subscription "
             + "WHERE subname = '" + subName + "' AND pid IS NOT NULL "
             + "AND relid IS NULL AND received_lsn IS NOT NULL")) {
      return rs.next();
    }
  }

  /** Number of tablesync workers currently running on the node behind conn. */
  protected static int tablesyncWorkerCount(Connection conn, String subName)
      throws Exception {
    try (Statement stmt = conn.createStatement();
         ResultSet rs = stmt.executeQuery(
             "SELECT count(*) FROM pg_stat_subscription "
             + "WHERE subname = '" + subName + "' AND pid IS NOT NULL "
             + "AND relid IS NOT NULL")) {
      return rs.next() ? rs.getInt(1) : 0;
    }
  }

  /**
   * Returns a list that collects what regex matches in the lines any node logs
   * from now on: its first group, or the whole match if it has none.  A cluster
   * restart ends the watch.
   */
  protected static List<String> watchLogsFor(String regex) {
    List<String> matches = Collections.synchronizedList(new ArrayList<>());
    for (MiniYBDaemon tserver : miniCluster.getTabletServers().values()) {
      watchLogFor(tserver, regex, matches);
    }
    return matches;
  }

  /** Same, for one node's log, adding to matches. */
  protected static void watchLogFor(MiniYBDaemon tserver, String regex, List<String> matches) {
    Pattern pattern = Pattern.compile(regex);
    tserver.getLogPrinter().addErrorListener(new LogErrorListener() {
      @Override
      public void handleLine(String line) {
        Matcher m = pattern.matcher(line);
        if (m.find()) {
          matches.add(m.group(m.groupCount() > 0 ? 1 : 0));
        }
      }

      @Override
      public void reportErrorsAtEnd() {}
    });
  }

  /**
   * Prefix of the name of the tablesync slot for table in subName, before its
   * cluster suffix: pg_{subscription oid}_sync_{table oid}_.
   */
  protected static String tablesyncSlotPrefix(Connection subConn,
                                              String subName, String table)
      throws Exception {
    try (Statement stmt = subConn.createStatement();
         ResultSet rs = stmt.executeQuery(
             "SELECT 'pg_' || s.oid || '_sync_' || '" + table
             + "'::regclass::oid || '_' FROM pg_subscription s "
             + "WHERE s.subname = '" + subName + "'")) {
      if (!rs.next()) {
        throw new IllegalStateException("no subscription " + subName);
      }
      return rs.getString(1);
    }
  }

  /**
   * The tablesync slot name every node of the subscriber computes: the prefix
   * followed by the universe UUID without its dashes.
   */
  protected static String expectedTablesyncSlotName(Connection subConn,
                                                    String subName,
                                                    String table)
      throws Exception {
    try (Statement stmt = subConn.createStatement();
         ResultSet rs = stmt.executeQuery(
             "SELECT replace(universe_uuid, '-', '') FROM yb_servers() "
             + "LIMIT 1")) {
      if (!rs.next()) {
        throw new IllegalStateException("yb_servers() returned no row");
      }
      return tablesyncSlotPrefix(subConn, subName, table) + rs.getString(1);
    }
  }

  /** Names of the publisher's slots that start with prefix. */
  protected static java.util.List<String> slotsWithPrefix(Connection pubConn,
                                                          String prefix)
      throws Exception {
    java.util.List<String> slots = new java.util.ArrayList<>();
    try (Statement stmt = pubConn.createStatement();
         ResultSet rs = stmt.executeQuery(
             "SELECT slot_name FROM pg_replication_slots "
             + "WHERE starts_with(slot_name, '" + prefix + "')")) {
      while (rs.next()) {
        slots.add(rs.getString(1));
      }
    }
    return slots;
  }
}
