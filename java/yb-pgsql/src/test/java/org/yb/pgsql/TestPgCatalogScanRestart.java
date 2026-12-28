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

import static org.yb.AssertionWrappers.assertTrue;

import java.sql.Connection;
import java.sql.Statement;
import java.util.ArrayList;
import java.util.List;
import java.util.Map;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.Future;

import org.junit.Test;
import org.junit.runner.RunWith;
import org.yb.YBTestRunner;

/** Catalog cache lists whose scan starts over because an invalidation arrives meanwhile. */
@RunWith(value = YBTestRunner.class)
public class TestPgCatalogScanRestart extends BasePgSQLTest {
  private static final int CALLERS = 4;
  private static final int DDL_SESSIONS = 2;
  private static final int DURATION_MS = 30000;

  @Override
  protected Map<String, String> getTServerFlags() {
    Map<String, String> flagMap = super.getTServerFlags();
    toggleDDLMode(flagMap, false /* useLegacy */);
    flagMap.put("ysql_yb_enable_advisory_locks", "true");
    flagMap.put("allowed_preview_flags_csv", "ysql_yb_enable_replication_slot_query_api");
    flagMap.put("ysql_yb_enable_replication_slot_query_api", "true");
    return flagMap;
  }

  @Override
  protected Map<String, String> getMasterFlags() {
    Map<String, String> flagMap = super.getMasterFlags();
    toggleDDLMode(flagMap, false /* useLegacy */);
    flagMap.put("ysql_yb_enable_advisory_locks", "true");
    return flagMap;
  }

  /**
   * A slot function discards the session's catalog caches, so each call looks the function up in
   * the catalog again, while other sessions create and drop functions.
   */
  @Test
  public void testFunctionLookupDuringFunctionDdl() throws Exception {
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("CREATE TABLE t (id INT PRIMARY KEY, val TEXT)");
      stmt.execute("ALTER TABLE t REPLICA IDENTITY DEFAULT");
      stmt.execute("CREATE PUBLICATION pub FOR TABLE t");
      for (int i = 0; i < CALLERS; i++) {
        stmt.execute("SELECT pg_create_logical_replication_slot('s" + i
                     + "', 'pgoutput', false, false, false, 'HYBRID_TIME')");
      }
    }
    final long end = System.currentTimeMillis() + DURATION_MS;
    ExecutorService threads = Executors.newFixedThreadPool(CALLERS + DDL_SESSIONS);
    List<Future<Integer>> results = new ArrayList<>();
    for (int i = 0; i < CALLERS + DDL_SESSIONS; i++) {
      final int id = i;
      results.add(threads.submit(() -> {
        int rounds = 0;
        try (Connection conn = getConnectionBuilder().connect();
             Statement stmt = conn.createStatement()) {
          for (; System.currentTimeMillis() < end; rounds++) {
            if (id < CALLERS) {
              stmt.executeQuery("SELECT count(*) FROM pg_logical_slot_peek_binary_changes('s" + id
                                + "', NULL, 1, 'proto_version', '1', 'publication_names', 'pub')")
                  .close();
            } else {
              stmt.execute("CREATE FUNCTION f" + id + "() RETURNS INT LANGUAGE sql AS 'SELECT 1'");
              stmt.execute("DROP FUNCTION f" + id + "()");
            }
          }
        }
        return rounds;
      }));
    }
    threads.shutdown();
    for (Future<Integer> result : results) {
      assertTrue("a session did nothing", result.get() > 0);
    }
  }
}
