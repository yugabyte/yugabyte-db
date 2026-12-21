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
import java.util.stream.Collectors;
import java.util.stream.IntStream;

import com.google.common.net.HostAndPort;

import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;

import org.yb.YBTestRunner;
import org.yb.client.TestUtils;

/**
 * A parallel scan must not use more memory the more parallel ranges it scans (#32010).
 *
 * For each parallel range, pggate creates read ops again: one per tablet for an unordered scan, one
 * for an ordered scan.  Those ops used to stay allocated until the statement ended, so peak memory
 * grew with the number of ranges.  With max_parallel_workers = 0 the leader scans every range
 * itself, so the statement's own peak memory shows the growth.  A smaller yb_parallel_range_size
 * gives more ranges over the same rows.
 */
@RunWith(value=YBTestRunner.class)
public class TestPgParallelRangeMemory extends BasePgSQLTest {
  private static final Logger LOG = LoggerFactory.getLogger(TestPgParallelRangeMemory.class);

  private static final int NUM_TABLETS = 100;
  private static final int NUM_ROWS = 100000;
  private static final String FEW_RANGES = "256kB";
  private static final String MANY_RANGES = "32kB";
  // 32kB has ~5x the ranges of 256kB here. Without the fix, the unordered scan peaks ~270 MB higher
  // and the ordered one ~3 MB higher; with it, both grow by well under 100 kB.
  private static final long MAX_GROWTH_KB = 1536;

  private static final String PEAK_MEM_FIELD = "Peak Memory Usage:";
  private static final String READ_REQUESTS_FIELD = "Storage Table Read Requests:";

  @Override
  protected int getReplicationFactor() {
    return 1;
  }

  @Override
  protected int getInitialNumTServers() {
    return 1;
  }

  @Before
  public void setUpTable() throws Exception {
    String splits = IntStream.range(1, NUM_TABLETS)
        .mapToObj(i -> "(" + (i * NUM_ROWS / NUM_TABLETS) + ")")
        .collect(Collectors.joining(", "));
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("CREATE TABLE pr (k int, v int, pad text, PRIMARY KEY (k ASC))"
                   + " SPLIT AT VALUES (" + splits + ")");
      stmt.execute(String.format(
          "INSERT INTO pr SELECT i, i, repeat('x', 100) FROM generate_series(1, %d) i",
          NUM_ROWS));
      stmt.execute("ANALYZE pr");
    }
    // Parallel ranges come from SST blocks; rows still in memtables give one range per tablet.
    for (HostAndPort hp : miniCluster.getTabletServers().keySet()) {
      runProcess(TestUtils.findBinary("yb-ts-cli"),
                 "--server_address", hp.toString(), "flush_all_tablets");
    }
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("SET yb_enable_cbo = on");
      stmt.execute("SET yb_parallel_range_rows = 1000");
      stmt.execute("SET max_parallel_workers = 0");
      stmt.execute("SET max_parallel_workers_per_gather = 2");
      stmt.execute("SET parallel_setup_cost = 0");
      stmt.execute("SET parallel_tuple_cost = 0");
      stmt.execute("SET min_parallel_table_scan_size = 0");
    }
  }

  @Test
  public void testPeakMemoryIndependentOfRangeCount() throws Exception {
    // A pushed-down IN list makes each per-tablet read op a few kB.
    String inList = IntStream.range(0, 500).mapToObj(i -> Integer.toString(1 + 3 * i))
        .collect(Collectors.joining(","));
    String query = "SELECT k FROM pr WHERE v IN (" + inList + ")";

    long[] few = scan(query, FEW_RANGES, "Parallel Seq Scan on pr");
    long[] many = scan(query, MANY_RANGES, "Parallel Seq Scan on pr");
    String summary = String.format(
        "%s: %d read requests, %d kB peak; %s: %d read requests, %d kB peak",
        FEW_RANGES, few[0], few[1], MANY_RANGES, many[0], many[1]);
    LOG.info(summary);

    assertGreaterThanOrEqualTo("Expected several times more parallel ranges: " + summary,
                               many[0], 3 * few[0]);
    assertLessThan("Peak memory grew with the number of parallel ranges: " + summary,
                   many[1] - few[1], MAX_GROWTH_KB);
  }

  @Test
  public void testOrderedScanPeakMemoryIndependentOfRangeCount() throws Exception {
    // An ordered scan (Gather Merge over a parallel primary key scan) takes the single-op path in
    // pggate rather than the per-tablet one, cloning one read op per parallel range.
    String inList = IntStream.range(0, 500).mapToObj(i -> Integer.toString(1 + 3 * i))
        .collect(Collectors.joining(","));
    String query = "SELECT k FROM pr WHERE v IN (" + inList + ") ORDER BY k";
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("SET enable_seqscan = off");
      stmt.execute("SET enable_sort = off");
    }

    long[] few = scan(query, FEW_RANGES, "Parallel Index Scan using pr_pkey on pr");
    long[] many = scan(query, MANY_RANGES, "Parallel Index Scan using pr_pkey on pr");
    String summary = String.format(
        "%s: %d read requests, %d kB peak; %s: %d read requests, %d kB peak",
        FEW_RANGES, few[0], few[1], MANY_RANGES, many[0], many[1]);
    LOG.info("Ordered scan: " + summary);

    assertGreaterThanOrEqualTo("Expected several times more parallel ranges: " + summary,
                               many[0], 3 * few[0]);
    assertLessThan("Peak memory grew with the number of parallel ranges: " + summary,
                   many[1] - few[1], MAX_GROWTH_KB);
  }

  /** Returns {read requests, peak memory kB} for the query at the given parallel range size. */
  private long[] scan(String query, String rangeSize, String planNode) throws Exception {
    try (Statement stmt = connection.createStatement()) {
      stmt.execute("SET yb_parallel_range_size = '" + rangeSize + "'");
    }
    // The reported peak occasionally reads 0, or wraps around to an absurd value.  Retry those.
    long readRequests = -1;
    long peak = -1;
    for (int attempt = 0; attempt < 5; attempt++) {
      List<String> plan = new ArrayList<>();
      try (Statement stmt = connection.createStatement();
           ResultSet rs = stmt.executeQuery(
               "EXPLAIN (ANALYZE, DIST, COSTS OFF, TIMING OFF, SUMMARY) " + query)) {
        while (rs.next()) {
          plan.add(rs.getString(1).trim());
        }
      }
      String planText = String.join("\n", plan);
      assertTrue("Expected " + planNode + ":\n" + planText, planText.contains(planNode));
      readRequests = firstNumber(plan, READ_REQUESTS_FIELD, planText);
      peak = firstNumber(plan, PEAK_MEM_FIELD, planText);
      if (peak > 0 && peak < 10L * 1000 * 1000)
        return new long[] {readRequests, peak};
      LOG.info("Discarding peak memory reading of " + peak + " kB");
    }
    fail("No plausible peak memory reading at range size " + rangeSize + ", last was " + peak);
    return null;
  }

  /** The first number after field on the first plan row that starts with it. */
  private static long firstNumber(List<String> plan, String field, String planText) {
    for (String row : plan) {
      if (row.startsWith(field)) {
        return Long.parseLong(row.substring(field.length()).trim().split(" ")[0]);
      }
    }
    fail("No '" + field + "' in plan:\n" + planText);
    return -1;
  }
}
