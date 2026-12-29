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

import java.sql.ResultSet;
import java.sql.Statement;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.Map;

import org.junit.Test;
import org.junit.runner.RunWith;
import org.yb.YBTestRunner;
import org.yb.client.TestUtils;

/**
 * pg_logical_slot_get_changes, pg_logical_slot_peek_changes and their binary variants, over the
 * output plugins, both kinds of slot positions and both limits, with
 * ysql_yb_enable_replication_slot_query_api_safe_time on and, as before an upgrade is finalized,
 * off.
 */
@RunWith(value = YBTestRunner.class)
public class TestPgSlotQueryFunctions extends BasePgSQLTest {
  private static final int TXNS = 6;

  private static class Row {
    final String lsn;
    final String data;

    Row(String lsn, String data) {
      this.lsn = lsn;
      this.data = data;
    }
  }

  @Override
  protected Map<String, String> getTServerFlags() {
    Map<String, String> flagMap = super.getTServerFlags();
    toggleDDLMode(flagMap, false /* useLegacy */);
    flagMap.put("ysql_yb_enable_advisory_locks", "true");
    flagMap.put("allowed_preview_flags_csv", "ysql_yb_enable_replication_slot_query_api");
    flagMap.put("ysql_yb_enable_replication_slot_query_api", "true");
    flagMap.put("ysql_cdc_active_replication_slot_window_ms", "0");
    return flagMap;
  }

  @Override
  protected Map<String, String> getMasterFlags() {
    Map<String, String> flagMap = super.getMasterFlags();
    toggleDDLMode(flagMap, false /* useLegacy */);
    flagMap.put("ysql_yb_enable_advisory_locks", "true");
    return flagMap;
  }

  private static String options(String plugin) {
    switch (plugin) {
      case "pgoutput":
        return ", 'proto_version', '1', 'publication_names', 'pub'";
      case "test_decoding":
        return ", 'include-xids', '0', 'skip-empty-xacts', '1'";
      default:
        return ", 'format-version', '2', 'include-transaction', 'true'";
    }
  }

  /** The rows of a call.  Binary data is returned as escaped text, so that ids can be found. */
  private List<Row> call(Statement stmt, String function, String plugin, String uptoLsn,
                         String uptoChanges) throws Exception {
    boolean binary = function.contains("binary");
    List<Row> rows = new ArrayList<>();
    try (ResultSet rs = stmt.executeQuery(
             "SELECT lsn::text, " + (binary ? "encode(data, 'escape')" : "data") + " FROM "
             + function + "('s', " + uptoLsn + ", " + uptoChanges + options(plugin) + ")")) {
      while (rs.next()) {
        rows.add(new Row(rs.getString(1), rs.getString(2)));
      }
    }
    return rows;
  }

  /** Which of the inserted values val1..valN rows holds, in order. */
  private static List<Integer> values(List<Row> rows) {
    List<Integer> values = new ArrayList<>();
    for (Row row : rows) {
      for (int i = 1; i <= TXNS; i++) {
        if (row.data.contains("val" + i + "x")) {
          values.add(i);
        }
      }
    }
    return values;
  }

  /** Repeats a call that can stop early, with the safe time off, until it returns enough. */
  private List<Integer> callUntil(Statement stmt, String function, String plugin, String uptoLsn,
                                  String uptoChanges, List<Integer> want) throws Exception {
    List<Integer> got = new ArrayList<>();
    boolean get = function.contains("_get_");
    TestUtils.waitFor(() -> {
      if (!get) {
        got.clear();
      }
      got.addAll(values(call(stmt, function, plugin, uptoLsn, uptoChanges)));
      return got.size() >= want.size();
    }, 60000, 200);
    return got;
  }

  private void check(boolean safeTime, String... plugins) throws Exception {
    for (HostAndPort tserver : miniCluster.getTabletServers().keySet()) {
      setServerFlag(tserver, "ysql_yb_enable_replication_slot_query_api_safe_time",
                    String.valueOf(safeTime));
    }
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("CREATE TABLE t (id INT PRIMARY KEY, val TEXT)");
      stmt.execute("ALTER TABLE t REPLICA IDENTITY DEFAULT");
      stmt.execute("CREATE PUBLICATION pub FOR TABLE t");
      for (String plugin : plugins) {
        for (String lsnType : new String[] {"SEQUENCE", "HYBRID_TIME"}) {
          for (String suffix : new String[] {"changes", "binary_changes"}) {
            if (plugin.equals("pgoutput") && suffix.equals("changes")) {
              continue;  // Binary output only.
            }
            checkSlot(stmt, plugin, lsnType, suffix, safeTime);
          }
        }
      }
    }
  }

  private void checkSlot(Statement stmt, String plugin, String lsnType, String suffix,
                         boolean safeTime) throws Exception {
    String what = plugin + " " + lsnType + " " + suffix + " safe time " + safeTime;
    String peek = "pg_logical_slot_peek_" + suffix;
    String get = "pg_logical_slot_get_" + suffix;
    List<Integer> all = Arrays.asList(1, 2, 3, 4, 5, 6);

    stmt.execute("SELECT * FROM pg_create_logical_replication_slot('s', '" + plugin
                 + "', false, false, false, '" + lsnType + "')");
    // A new slot starts max_clock_skew_usec (500 ms) in the future, and the call can return before
    // that.  The slot never returns what commits in between.
    Thread.sleep(600);
    for (int i = 1; i <= TXNS; i++) {
      stmt.execute("INSERT INTO t VALUES (" + i + ", 'val" + i + "x')");
    }

    assertEquals(what, all, callUntil(stmt, peek, plugin, "NULL", "NULL", all));
    List<Row> rows = call(stmt, peek, plugin, "NULL", "NULL");
    if (safeTime) {
      assertEquals(what + ": a peek changed the slot", all, values(rows));
    }

    // One row more than nothing: the first transaction, whole.
    assertEquals(what + ": upto_nchanges", Arrays.asList(1),
                 callUntil(stmt, peek, plugin, "NULL", "1", Arrays.asList(1)));
    assertEquals(what + ": upto_nchanges", Arrays.asList(1),
                 callUntil(stmt, get, plugin, "NULL", "1", Arrays.asList(1)));

    // The last row before the fourth transaction's first is the third one's COMMIT.
    rows = new ArrayList<>();
    List<Row> found = rows;
    TestUtils.waitFor(() -> {
      found.clear();
      found.addAll(call(stmt, peek, plugin, "NULL", "NULL"));
      return values(found).size() == TXNS - 1;
    }, 60000, 200);
    String endOfThird = null;
    for (Row row : rows) {
      if (row.data.contains("val4x")) {
        break;
      }
      if (row.data.startsWith("COMMIT") || row.data.contains("\"action\":\"C\"")
          || (plugin.equals("pgoutput") && row.data.startsWith("C"))) {
        endOfThird = row.lsn;
      }
    }
    assertTrue(what + ": no COMMIT row", endOfThird != null);
    String upto = "'" + endOfThird + "'";
    // The limit that is reached first counts.
    assertEquals(what + ": both limits", Arrays.asList(2),
                 callUntil(stmt, peek, plugin, upto, "1", Arrays.asList(2)));
    assertEquals(what + ": both limits", Arrays.asList(2, 3),
                 callUntil(stmt, peek, plugin, upto, "1000", Arrays.asList(2, 3)));
    assertEquals(what + ": upto_lsn", Arrays.asList(2, 3),
                 callUntil(stmt, get, plugin, upto, "NULL", Arrays.asList(2, 3)));

    assertEquals(what + ": the rest", Arrays.asList(4, 5, 6),
                 callUntil(stmt, get, plugin, "NULL", "NULL", Arrays.asList(4, 5, 6)));
    assertEquals(what + ": after everything", Arrays.asList(),
                 values(call(stmt, get, plugin, "NULL", "NULL")));

    stmt.execute("SELECT pg_drop_replication_slot('s')");
    stmt.execute("DELETE FROM t");
  }

  @Test
  public void testWithSafeTime() throws Exception {
    check(true, "test_decoding", "pgoutput");
  }

  @Test
  public void testWithoutSafeTime() throws Exception {
    check(false, "test_decoding", "pgoutput");
  }

  @Test
  public void testWal2JsonWithSafeTime() throws Exception {
    check(true, "wal2json");
  }

  @Test
  public void testWal2JsonWithoutSafeTime() throws Exception {
    check(false, "wal2json");
  }
}
