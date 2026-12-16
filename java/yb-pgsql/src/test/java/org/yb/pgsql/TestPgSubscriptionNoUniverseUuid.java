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

import java.sql.Connection;
import java.sql.ResultSet;
import java.sql.SQLWarning;
import java.sql.Statement;
import java.util.Map;

import org.junit.Test;
import org.junit.runner.RunWith;
import org.yb.YBTestRunner;
import org.yb.client.TestUtils;
import org.yb.util.BuildTypeUtil;

/**
 * Tablesync slots are named after the universe UUID, which a cluster gets only
 * once the AutoFlag master_enable_universe_uuid_heartbeat_check is promoted,
 * for example after an upgrade.  Until then no table can sync, but DROP
 * SUBSCRIPTION must still work.  Promotion only changes the flag's default,
 * so setting it to false keeps the cluster without a UUID.
 */
@RunWith(value = YBTestRunner.class)
public class TestPgSubscriptionNoUniverseUuid extends BasePgSubscriptionLifecycleTest {
  private static final long TIMEOUT_MS = BuildTypeUtil.adjustTimeout(120000);

  @Override
  protected int getInitialNumTServers() {
    return 1;
  }

  @Override
  protected int getReplicationFactor() {
    return 1;
  }

  @Override
  protected Map<String, String> getMasterFlags() {
    Map<String, String> flagMap = super.getMasterFlags();
    flagMap.put("master_enable_universe_uuid_heartbeat_check", "false");
    return flagMap;
  }

  @Test
  public void testTablesyncWithoutUniverseUuid() throws Exception {
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("CREATE DATABASE " + PUB_DB);
      stmt.execute("CREATE DATABASE " + SUB_DB);
    }
    try (Connection pubConn = getConnectionBuilder().withDatabase(PUB_DB).connect();
         Connection subConn = getConnectionBuilder().withDatabase(SUB_DB).connect();
         Statement pub = pubConn.createStatement();
         Statement sub = subConn.createStatement()) {
      try (ResultSet rs = sub.executeQuery(
               "SELECT count(*) FROM yb_servers() WHERE universe_uuid <> ''")) {
        assertTrue(rs.next());
        assertEquals("the cluster must have no universe UUID", 0, rs.getInt(1));
      }

      pub.execute("CREATE TABLE t (id INT PRIMARY KEY, val TEXT)");
      pub.execute("ALTER TABLE t REPLICA IDENTITY FULL");
      pub.execute("INSERT INTO t VALUES (1, 'x')");
      pub.execute("CREATE PUBLICATION " + PUB_NAME + " FOR TABLE t");
      sub.execute("CREATE TABLE t (id INT PRIMARY KEY, val TEXT)");
      sub.execute(createSubscriptionSql(SUB_NAME, PUB_NAME, true));

      // The tablesync worker fails before it creates a slot.
      TestUtils.waitFor(() -> {
        try (Statement stmt = subConn.createStatement();
             ResultSet rs = stmt.executeQuery(
                 "SELECT sync_table_error_count FROM pg_stat_subscription_stats "
                 + "WHERE subname = '" + SUB_NAME + "'")) {
          return rs.next() && rs.getLong(1) > 0;
        }
      }, TIMEOUT_MS, POLL_INTERVAL_MS);
      try (ResultSet rs = sub.executeQuery(
               "SELECT srsubstate FROM pg_subscription_rel")) {
        assertTrue(rs.next());
        assertEquals("t must not have started its copy", "i", rs.getString(1));
      }

      sub.execute("ALTER SUBSCRIPTION " + SUB_NAME + " DISABLE");
      sub.execute("DROP SUBSCRIPTION " + SUB_NAME);
      StringBuilder warnings = new StringBuilder();
      for (SQLWarning w = sub.getWarnings(); w != null; w = w.getNextWarning()) {
        warnings.append(w.getMessage()).append('\n');
      }
      assertTrue("DROP must warn that it skipped the tablesync slot: " + warnings,
                 warnings.toString().contains(
                     "could not determine the name of the tablesync slot"));
    }
  }
}
