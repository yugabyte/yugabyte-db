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

import static org.yb.AssertionWrappers.assertEquals;

import java.sql.Connection;
import java.sql.Statement;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.yb.YBTestRunner;
import org.yb.minicluster.MiniYBClusterBuilder;
import org.yb.util.RequiresLinux;

@RequiresLinux
@RunWith(value = YBTestRunner.class)
public class TestStatsDisabled extends BaseYsqlConnMgr {
  @Override
  protected void customizeMiniClusterBuilder(MiniYBClusterBuilder builder) {
    super.customizeMiniClusterBuilder(builder);
    builder.addCommonTServerFlag("enable_ysql_conn_mgr_stats", "false");
    builder.addCommonTServerFlag("ysql_conn_mgr_stats_interval",
        Integer.toString(STATS_UPDATE_INTERVAL));
  }

  // The stats cron runs even when no stats segment is attached.
  @Test
  public void testConnMgrSurvivesStatsTicks() throws Exception {
    try (Connection conn = connectToConnMgr();
         Statement stmt = conn.createStatement()) {
      assertEquals(1, queryInt(stmt, "SELECT 1"));

      Thread.sleep(3 * STATS_UPDATE_INTERVAL * 1000);

      // The tserver restarts a crashed connection manager, but the clients it had are lost.
      assertEquals(2, queryInt(stmt, "SELECT 2"));
      try (Connection newConn = connectToConnMgr();
           Statement newStmt = newConn.createStatement()) {
        assertEquals(3, queryInt(newStmt, "SELECT 3"));
      }
    }
  }
}
