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

import static org.yb.AssertionWrappers.*;

import java.sql.ResultSet;
import java.sql.Statement;
import java.util.ArrayList;
import java.util.List;

import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;

import org.yb.YBTestRunner;

/**
 * An index scan must not keep the rows that YB recheck rejects (#41060).
 *
 * The index leads with a hash column that the queries don't constrain, so DocDB can't apply the
 * condition on ts: every row comes back and is rechecked.  Without the fix, each rejected row kept
 * its fetched values until the scan returned a row, so a scan that matches nothing kept them all.
 */
@RunWith(value=YBTestRunner.class)
public class TestPgIndexRecheckMemory extends BasePgSQLTest {
  private static final Logger LOG = LoggerFactory.getLogger(TestPgIndexRecheckMemory.class);

  private static final int NUM_ROWS = 200000;
  // Rows are 10 ms apart from this time, so the last row is at 00:33:20.
  private static final String TS_ORIGIN = "2026-01-01 00:00";
  // Without the fix, rejecting all 200k rows of ~300 bytes peaks near 100 MB.
  private static final long MAX_PEAK_KB = 10 * 1024;

  private static final String PEAK_MEM_FIELD = "Peak Memory Usage:";
  private static final String RECHECK_FIELD = "Rows Removed by Index Recheck:";

  @Before
  public void setUpTable() throws Exception {
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("CREATE TABLE t1 (id bigint PRIMARY KEY, ts timestamp, v text)");
      stmt.execute("CREATE INDEX t1_bucket_ts ON t1 ((yb_hash_code(id) % 16) HASH, ts DESC)");
      stmt.execute(String.format(
          "INSERT INTO t1 SELECT i, timestamp '%s' + i * interval '10 ms', repeat('x', 300)"
          + " FROM generate_series(1, %d) i", TS_ORIGIN, NUM_ROWS));
      stmt.execute("SET max_parallel_workers_per_gather = 0");
    }
  }

  @Test
  public void testRejectedRowsDoNotAccumulate() throws Exception {
    String query = String.format(
        "SELECT id, ts, v FROM t1 WHERE ts >= timestamp '%s' + interval '1 hour'", TS_ORIGIN);
    List<String> plan = explainIndexScan(query);
    String planText = String.join("\n", plan);
    assertEquals("Expected every row to be rejected:\n" + planText,
                 NUM_ROWS, fieldValue(plan, RECHECK_FIELD, planText));
    long peak = fieldValue(plan, PEAK_MEM_FIELD, planText);
    LOG.info("Peak memory rejecting " + NUM_ROWS + " rows: " + peak + " kB");
    assertLessThan("Peak memory kept rejected rows:\n" + planText, peak, MAX_PEAK_KB);
  }

  /** Rows returned after a run of rejected rows are copied out; they must be intact. */
  @Test
  public void testRowsAfterRejectionsAreIntact() throws Exception {
    String where = String.format("ts >= timestamp '%s' + interval '30 minutes'", TS_ORIGIN);
    String agg = "SELECT count(*), sum(id), sum(length(v)), max(ts)::text FROM t1 WHERE " + where;

    List<String> plan = explainIndexScan("SELECT id, ts, v FROM t1 WHERE " + where);
    String planText = String.join("\n", plan);
    assertGreaterThan("Expected rejected rows:\n" + planText,
                      fieldValue(plan, RECHECK_FIELD, planText), 0L);

    String viaIndex = aggregate(agg, "SET enable_seqscan = off");
    String viaSeqScan = aggregate(agg, "SET enable_indexscan = off; SET enable_bitmapscan = off");
    assertEquals(viaSeqScan, viaIndex);
  }

  private List<String> explainIndexScan(String query) throws Exception {
    List<String> plan = new ArrayList<>();
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("SET enable_seqscan = off");
      try (ResultSet rs = stmt.executeQuery(
               "EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY) " + query)) {
        while (rs.next()) {
          plan.add(rs.getString(1).trim());
        }
      }
      stmt.execute("RESET enable_seqscan");
    }
    String planText = String.join("\n", plan);
    assertTrue("Expected an Index Scan on t1_bucket_ts:\n" + planText,
               plan.get(0).startsWith("Index Scan using t1_bucket_ts on t1"));
    return plan;
  }

  private String aggregate(String query, String settings) throws Exception {
    try (Statement stmt = connection.createStatement()) {
      stmt.execute(settings);
      try (ResultSet rs = stmt.executeQuery(query)) {
        assertTrue(rs.next());
        String row = String.format("%d %d %d %s", rs.getLong(1), rs.getLong(2), rs.getLong(3),
                                   rs.getString(4));
        stmt.execute("RESET ALL");
        stmt.execute("SET max_parallel_workers_per_gather = 0");
        return row;
      }
    }
  }

  /** The first number after field on the plan row that starts with it. */
  private static long fieldValue(List<String> plan, String field, String planText) {
    for (String row : plan) {
      if (row.startsWith(field)) {
        return Long.parseLong(row.substring(field.length()).trim().split(" ")[0]);
      }
    }
    fail("No '" + field + "' in plan:\n" + planText);
    return -1;
  }
}
