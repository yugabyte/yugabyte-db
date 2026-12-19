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

import java.sql.Connection;
import java.sql.ResultSet;
import java.sql.SQLException;
import java.sql.Statement;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;
import java.util.Map;

import org.junit.After;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.yb.YBTestRunner;
import org.yb.client.TestUtils;
import org.yb.minicluster.MiniYBClusterBuilder;
import org.yb.util.BuildTypeUtil;

/**
 * Replication origins on a cluster whose masters have created the progress table, with
 * subscriptions disabled on one tserver.  ysql_yb_enable_pg_subscription is per node, so a cluster
 * being switched over to subscriptions passes through this state.
 */
@RunWith(value = YBTestRunner.class)
public class TestPgSubscriptionOriginProgressMixedNodes extends BasePgSubscriptionLifecycleTest {
  private static final int NUM_NODES = 3;
  private static final int ENABLED_NODE = 0;
  private static final int DISABLED_NODE = 1;
  private static final long TIMEOUT_MS = BuildTypeUtil.adjustTimeout(60000);

  @Override
  protected int getInitialNumTServers() {
    return NUM_NODES;
  }

  @Override
  protected void customizeMiniClusterBuilder(MiniYBClusterBuilder builder) {
    super.customizeMiniClusterBuilder(builder);
    List<Map<String, String>> perTServerFlags = new ArrayList<>();
    for (int i = 0; i < NUM_NODES; i++) {
      perTServerFlags.add(i == DISABLED_NODE
          ? Collections.singletonMap("ysql_yb_enable_pg_subscription", "false")
          : Collections.emptyMap());
    }
    builder.numTservers(NUM_NODES);
    builder.perTServerFlags(perTServerFlags);
  }

  private Connection nodeConn(int tserverIdx) throws Exception {
    return getConnectionBuilder().withTServer(tserverIdx).connect();
  }

  private static String scalar(Statement stmt, String sql) throws SQLException {
    try (ResultSet rs = stmt.executeQuery(sql)) {
      rs.next();
      return rs.getString(1);
    }
  }

  @Before
  public void waitForProgressTable() throws Exception {
    TestUtils.waitFor(() -> {
      try (Connection conn = getConnectionBuilder().withTServer(ENABLED_NODE)
                                 .withDatabase("yb_system").connect();
           Statement stmt = conn.createStatement()) {
        scalar(stmt, "SELECT count(*) FROM pg_yb_replication_origin_progress");
        return true;
      } catch (SQLException e) {
        return false;
      }
    }, TIMEOUT_MS, POLL_INTERVAL_MS);
  }

  /** Origins are cluster-wide, so one a failed test leaves behind would change the next's IDs. */
  @After
  public void dropOrigins() throws Exception {
    try (Connection conn = nodeConn(ENABLED_NODE); Statement stmt = conn.createStatement()) {
      stmt.execute("SELECT pg_replication_origin_drop(roname) FROM pg_replication_origin");
    }
  }

  /**
   * With subscriptions disabled, a node keeps origin progress in memory only, as PG does without
   * a checkpoint: setting up a session must keep what pg_replication_origin_advance() set, even
   * though the table exists.
   */
  @Test
  public void testSessionSetupKeepsProgressWhenDisabled() throws Exception {
    try (Connection conn = nodeConn(DISABLED_NODE); Statement stmt = conn.createStatement()) {
      stmt.execute("SELECT pg_replication_origin_create('o')");
      stmt.execute("SELECT pg_replication_origin_advance('o', '1000/0')");
      stmt.execute("SELECT pg_replication_origin_session_setup('o')");
      assertEquals("progress after session setup is 1000/0", "t", scalar(stmt,
          "SELECT pg_replication_origin_session_progress(false) = '1000/0'::pg_lsn"));
      stmt.execute("SELECT pg_replication_origin_session_reset()");
    }
  }

  private long progressRows(String roident) throws Exception {
    try (Connection conn = getConnectionBuilder().withTServer(ENABLED_NODE)
                               .withDatabase("yb_system").connect();
         Statement stmt = conn.createStatement()) {
      return Long.parseLong(scalar(stmt,
          "SELECT count(*) FROM pg_yb_replication_origin_progress WHERE roident = " + roident));
    }
  }

  /**
   * A drop on a node with subscriptions disabled still deletes the origin's progress row.  Origin
   * IDs are reused, so otherwise a node with subscriptions enabled would load the dropped origin's
   * progress as the next origin's, and a subscription using it would skip transactions.
   */
  @Test
  public void testDropWhenDisabledDeletesProgress() throws Exception {
    try (Connection enabled = nodeConn(ENABLED_NODE);
         Statement enabledStmt = enabled.createStatement();
         Connection disabled = nodeConn(DISABLED_NODE);
         Statement disabledStmt = disabled.createStatement()) {
      String id = scalar(enabledStmt, "SELECT pg_replication_origin_create('o1')");
      enabledStmt.execute("SELECT pg_replication_origin_advance('o1', '1000/0')");
      assertEquals("rows after the advance", 1L, progressRows(id));

      // The disabled node may need a moment to see o1 in the catalog.
      TestUtils.waitFor(() -> {
        try {
          disabledStmt.execute("SELECT pg_replication_origin_drop('o1')");
          return true;
        } catch (SQLException e) {
          return false;
        }
      }, TIMEOUT_MS, POLL_INTERVAL_MS);
      assertEquals("rows after the drop", 0L, progressRows(id));

      // The enabled node's memory still holds o1's progress under the same ID.
      assertEquals("the new origin reuses the dropped origin's ID", id,
                   scalar(enabledStmt, "SELECT pg_replication_origin_create('o2')"));
      enabledStmt.execute("SELECT pg_replication_origin_session_setup('o2')");
      assertEquals("o2's progress", null,
                   scalar(enabledStmt, "SELECT pg_replication_origin_session_progress(false)"));
      enabledStmt.execute("SELECT pg_replication_origin_session_reset()");
    }
  }

  /**
   * Creating an origin deletes a progress row left under its ID, so the new origin starts with no
   * progress even if the drop that freed the ID did not delete the row.
   */
  @Test
  public void testCreateDeletesLeftoverProgress() throws Exception {
    try (Connection conn = nodeConn(DISABLED_NODE); Statement stmt = conn.createStatement()) {
      String id = scalar(stmt, "SELECT pg_replication_origin_create('o1')");
      stmt.execute("SELECT pg_replication_origin_drop('o1')");
      try (Connection sys = getConnectionBuilder().withTServer(ENABLED_NODE)
                                .withDatabase("yb_system").connect();
           Statement sysStmt = sys.createStatement()) {
        sysStmt.execute("INSERT INTO pg_yb_replication_origin_progress VALUES ("
                        + id + ", '1000/0')");
      }
      assertEquals("the new origin reuses the dropped origin's ID", id,
                   scalar(stmt, "SELECT pg_replication_origin_create('o2')"));
      assertEquals("rows after the create", 0L, progressRows(id));
    }
  }
}
