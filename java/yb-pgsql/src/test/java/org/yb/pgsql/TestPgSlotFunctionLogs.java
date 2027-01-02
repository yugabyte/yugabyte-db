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
import java.sql.Statement;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;
import java.util.Map;

import org.junit.Test;
import org.junit.runner.RunWith;
import org.yb.YBTestRunner;
import org.yb.client.TestUtils;
import org.yb.minicluster.LogErrorListener;
import org.yb.minicluster.MiniYBDaemon;

/** What calls of the logical replication slot functions leave in the server log. */
@RunWith(value = YBTestRunner.class)
public class TestPgSlotFunctionLogs extends BasePgSQLTest {
  private static final int CALLS = 20;

  @Override
  protected Map<String, String> getTServerFlags() {
    Map<String, String> flagMap = super.getTServerFlags();
    toggleDDLMode(flagMap, false /* useLegacy */);
    flagMap.put("ysql_yb_enable_advisory_locks", "true");
    flagMap.put("allowed_preview_flags_csv", "ysql_yb_enable_replication_slot_query_api");
    flagMap.put("ysql_yb_enable_replication_slot_query_api", "true");
    // DDL then sends no invalidation messages, so that a backend has to refresh its whole cache.
    flagMap.put("ysql_yb_max_num_invalidation_messages", "0");
    return flagMap;
  }

  @Override
  protected Map<String, String> getMasterFlags() {
    Map<String, String> flagMap = super.getMasterFlags();
    toggleDDLMode(flagMap, false /* useLegacy */);
    flagMap.put("ysql_yb_enable_advisory_locks", "true");
    return flagMap;
  }

  /** The full cache refreshes that a backend has logged. */
  private static long refreshes(List<String> lines, String pid) {
    synchronized (lines) {
      return lines.stream().filter(line -> line.contains("[" + pid + "]")).count();
    }
  }

  /** Each call resets the backend's catalog caches; only refreshes for other reasons log. */
  @Test
  public void testCallsLogNoCacheRefresh() throws Exception {
    List<String> lines = Collections.synchronizedList(new ArrayList<>());
    for (MiniYBDaemon tserver : miniCluster.getTabletServers().values()) {
      tserver.getLogPrinter().addErrorListener(new LogErrorListener() {
        @Override
        public void handleLine(String line) {
          if (line.contains("YbMaybeRefreshCache: full invalidation")) {
            lines.add(line);
          }
        }

        @Override
        public void reportErrorsAtEnd() {
          // Nothing: the lines are the result, not a failure.
        }
      });
    }

    try (Connection caller = getConnectionBuilder().connect();
         Statement stmt = caller.createStatement();
         Statement ddl = connection.createStatement()) {
      stmt.execute("CREATE TABLE t (id INT PRIMARY KEY)");
      stmt.execute("ALTER TABLE t REPLICA IDENTITY DEFAULT");
      stmt.execute("CREATE TABLE other (id INT PRIMARY KEY)");
      stmt.execute("CREATE PUBLICATION pub FOR TABLE t");
      stmt.execute("SELECT pg_create_logical_replication_slot('s', 'pgoutput')");
      stmt.execute("INSERT INTO t VALUES (1)");
      String pid = getSingleRow(stmt, "SELECT pg_backend_pid()::text").getString(0);

      long before = refreshes(lines, pid);
      for (int i = 0; i < CALLS; i++) {
        stmt.executeQuery("SELECT count(*) FROM pg_logical_slot_peek_binary_changes('s', NULL, "
                          + "NULL, 'proto_version', '1', 'publication_names', 'pub')").close();
      }

      // A transaction notices the DDL of another session at its next lock, and that is still
      // logged, after anything that the calls have logged.
      stmt.execute("BEGIN");
      ddl.execute("ALTER TABLE t ADD COLUMN val TEXT");
      TestUtils.waitFor(() -> {
        stmt.executeQuery("SELECT count(*) FROM other").close();
        stmt.executeQuery("SELECT count(*) FROM t").close();
        return refreshes(lines, pid) > before;
      }, 60000, 200);
      stmt.execute("COMMIT");
      assertEquals("refreshes logged for " + CALLS + " calls and one DDL", 1,
                   refreshes(lines, pid) - before);
    }
  }
}
